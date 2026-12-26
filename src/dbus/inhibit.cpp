#include "dbus/inhibit.h"

#include "dbus/frontend.h"
#include "dbus/request.h"
#include "loop/loop.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <sdbus-c++/Types.h>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xdpu {
  namespace {
    constexpr auto kInterface = "org.freedesktop.impl.portal.Inhibit";
    constexpr auto kLogin1Interface = "org.freedesktop.login1.Manager";
    constexpr auto kSessionInterface = "org.freedesktop.impl.portal.Session";
    constexpr auto kScreenSaverInterface = "org.freedesktop.ScreenSaver";
    constexpr std::string_view kRequestPrefix = "/org/freedesktop/portal/desktop/request/";
    constexpr std::string_view kSessionPrefix = "/org/freedesktop/portal/desktop/session/";
    constexpr auto kLogin1Path = "/org/freedesktop/login1";
    constexpr auto kScreenSaverPath = "/org/freedesktop/ScreenSaver";
    constexpr auto kLogin1ServiceName = "org.freedesktop.login1";
    constexpr size_t kRequestLimit = 64;
    constexpr size_t kSessionLimit = 64;
    constexpr uint32_t kSessionRunning = 1;
    constexpr uint32_t kInhibitSuspend = 4;
    constexpr uint32_t kInhibitIdle = 8;
    constexpr uint32_t kSupportedFlags = kInhibitSuspend | kInhibitIdle;
    constexpr std::chrono::seconds kCallTimeout{2};
    constexpr std::chrono::seconds kAsyncTimeout{25};

    sdbus::Error failure(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.Failed"}, message};
    }

    bool validPath(std::string_view path, std::string_view prefix) {
      return path.starts_with(prefix) && path.size() > prefix.size() && path.size() <= 4096;
    }

    template <typename T> std::optional<T> optionValue(const PortalResults& options, const std::string& key) {
      const auto it = options.find(key);
      if (it == options.end() || !it->second.containsValueOfType<T>()) {
        return std::nullopt;
      }
      try {
        return it->second.get<T>();
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }

    std::string login1What(uint32_t flags) {
      std::string what;
      if ((flags & kInhibitSuspend) != 0) {
        what = "sleep";
      }
      if ((flags & kInhibitIdle) != 0) {
        what += what.empty() ? "idle" : ":idle";
      }
      return what;
    }

    void unInhibit(sdbus::IConnection& connection, const std::string& owner, uint32_t cookie) {
      try {
        auto proxy = sdbus::createProxy(connection, sdbus::ServiceName{owner}, sdbus::ObjectPath{kScreenSaverPath});
        proxy->callMethod("UnInhibit").onInterface(kScreenSaverInterface).withArguments(cookie).dontExpectReply();
      } catch (const sdbus::Error&) {
      }
    }

  } // namespace

  struct InhibitPortal::Impl {

    struct Inhibition {
      sdbus::IConnection& connection;
      uint32_t flags = 0;
      std::string who;
      std::string reason;
      sdbus::UnixFd inhibitorFd;
      std::optional<uint32_t> screenSaverCookie;
      std::string cookieOwner;
      uint64_t callId = 0;
      std::unique_ptr<Request> request;

      Inhibition(sdbus::IConnection& connection, std::string who, std::string reason)
          : connection(connection), who(std::move(who)), reason(std::move(reason)) {}
      Inhibition(const Inhibition&) = delete;
      Inhibition& operator=(const Inhibition&) = delete;
      ~Inhibition() { releaseCookie(); }

      void releaseCookie() {
        if (screenSaverCookie) {
          unInhibit(connection, cookieOwner, *screenSaverCookie);
          screenSaverCookie.reset();
        }
      }
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    Frontend frontend;
    sdbus::Slot registration;

    std::vector<std::function<void()>> deferred;
    int deferredTimer = 0;
    std::unique_ptr<sdbus::IConnection> systemConnection;
    std::unique_ptr<sdbus::IProxy> screenSaver;
    std::map<std::string, std::unique_ptr<Inhibition>> requests;
    std::map<std::string, std::unique_ptr<sdbus::IObject>> monitors;
    std::optional<bool> lastActive;
    uint64_t lastCallId = 0;

    Impl(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object)
        : loop(loop), connection(connection), object(object),
          frontend(connection, [this](const std::string& name, const std::string& owner, bool changed) {
            if (changed) {
              closeAll();
            }
            if (name == kScreenSaverInterface) {
              screenSaverOwnerChanged(owner);
            }
          }) {
      setupScreenSaver();
      registerInterface();
    }
    ~Impl() {
      registration.reset();
      closeAll();
      loop.removeTimer(deferredTimer);
      deferred.clear();
    }

    void defer(std::function<void()> callback) {
      deferred.push_back(std::move(callback));
      if (deferredTimer == 0) {
        deferredTimer = loop.addTimer(0, [this] {
          deferredTimer = 0;
          auto callbacks = std::exchange(deferred, {});
          for (const auto& callback : callbacks) {
            callback();
          }
        });
      }
    }

    void closeAll() {
      requests.clear();
      for (const auto& [path, session] : std::exchange(monitors, {})) {
        try {
          session->emitSignal("Closed").onInterface(kSessionInterface).withArguments();
        } catch (const sdbus::Error&) {
        }
      }
    }

    void requireFrontend() const { frontend.require("inhibit"); }

    void setupScreenSaver() {
      screenSaver = sdbus::createProxy(
          connection, sdbus::ServiceName{kScreenSaverInterface}, sdbus::ObjectPath{kScreenSaverPath}
      );
      screenSaver->uponSignal("ActiveChanged").onInterface(kScreenSaverInterface).call([this](bool active) {
        lastActive = active;
        for (const auto& [path, session] : monitors) {
          emitStateChanged(path, active);
        }
      });
    }

    sdbus::MethodCall screenSaverInhibitCall(const Inhibition& inhibition) const {
      auto call =
          screenSaver->createMethodCall(sdbus::InterfaceName{kScreenSaverInterface}, sdbus::MethodName{"Inhibit"});
      call << inhibition.who << inhibition.reason;
      return call;
    }

    void requestScreenSaver(const std::string& handle, Inhibition& inhibition, bool wait = false) {
      const uint64_t id = ++lastCallId;
      inhibition.callId = id;
      if (wait) {
        auto reply = screenSaver->callMethod(screenSaverInhibitCall(inhibition), kCallTimeout);
        uint32_t cookie = 0;
        reply >> cookie;
        inhibition.cookieOwner = reply.getSender();
        inhibition.screenSaverCookie = cookie;
        return;
      }
      try {
        screenSaver->callMethodAsync(
            screenSaverInhibitCall(inhibition),
            [this, handle, id](sdbus::MethodReply reply, const std::optional<sdbus::Error>& error) {
              if (error) {
                return;
              }
              uint32_t cookie = 0;
              reply >> cookie;
              const std::string owner = reply.getSender();
              const auto it = requests.find(handle);
              if (it == requests.end() || it->second->callId != id) {
                unInhibit(connection, owner, cookie);
                return;
              }
              it->second->releaseCookie();
              it->second->cookieOwner = owner;
              it->second->screenSaverCookie = cookie;
            },
            kAsyncTimeout
        );
      } catch (const sdbus::Error& error) {
        std::println(stderr, "dbus: screensaver inhibit failed for {}: {}", inhibition.who, error.what());
      }
    }

    void screenSaverOwnerChanged(const std::string& owner) {
      lastActive.reset();
      for (const auto& [handle, inhibition] : requests) {
        if ((inhibition->flags & kInhibitIdle) == 0
            || (inhibition->screenSaverCookie && inhibition->cookieOwner == owner)) {
          continue;
        }
        inhibition->releaseCookie();
        if (!owner.empty()) {
          requestScreenSaver(handle, *inhibition);
        }
      }
    }

    void sendInitialState(const std::string& path) {
      try {
        screenSaver->callMethodAsync("GetActive")
            .onInterface(kScreenSaverInterface)
            .withTimeout(kCallTimeout)
            // NOLINTNEXTLINE(performance-unnecessary-value-param): sdbus-c++ 2.1 needs it by value
            .uponReplyInvoke([this, path](std::optional<sdbus::Error> error, bool active) {
              if (monitors.contains(path)) {
                emitStateChanged(path, error ? lastActive : std::optional<bool>{active});
              }
            });
      } catch (const sdbus::Error&) {
        emitStateChanged(path, lastActive);
      }
    }

    void emitStateChanged(const std::string& path, std::optional<bool> active) {
      PortalResults state;
      if (active) {
        state.emplace("screensaver-active", sdbus::Variant{*active});
      }
      state.emplace("session-state", sdbus::Variant{kSessionRunning});
      object.emitSignal("StateChanged").onInterface(kInterface).withArguments(sdbus::ObjectPath{path}, state);
    }

    sdbus::IConnection& systemBus() {
      if (!systemConnection) {
        try {
          systemConnection = sdbus::createSystemBusConnection();
        } catch (const sdbus::Error& error) {
          throw failure(std::format("Unable to connect to system bus: {}", error.what()).c_str());
        }
      }
      return *systemConnection;
    }

    sdbus::UnixFd inhibitLogin1(uint32_t flags, const std::string& who, const std::string& reason) {
      sdbus::UnixFd fd;
      try {
        auto proxy =
            sdbus::createProxy(systemBus(), sdbus::ServiceName{kLogin1ServiceName}, sdbus::ObjectPath{kLogin1Path});
        proxy->callMethod("Inhibit")
            .onInterface(kLogin1Interface)
            .withTimeout(kCallTimeout)
            .withArguments(login1What(flags), who, reason, std::string{"block"})
            .storeResultsTo(fd);
      } catch (const sdbus::Error& error) {
        throw failure(std::format("Unable to acquire login1 inhibit lock: {}", error.what()).c_str());
      }
      if (!fd.isValid()) {
        throw failure("login1 returned an invalid inhibitor fd");
      }
      return fd;
    }

    void inhibit(
        const sdbus::ObjectPath& handle, const std::string& appId, const std::string&, uint32_t flags,
        const PortalResults& options
    ) {
      if (!validPath(handle, kRequestPrefix)) {
        throw failure("Invalid inhibit request handle");
      }
      if ((flags & kSupportedFlags) == 0) {
        throw failure(std::format("Unsupported inhibit flags: {}", flags).c_str());
      }
      if (requests.contains(handle)) {
        throw failure("Duplicate inhibit request handle");
      }
      if (requests.size() >= kRequestLimit) {
        throw failure("Inhibit request limit reached");
      }

      const uint32_t activeFlags = flags & kSupportedFlags;
      const std::string who = appId.empty() ? "xdg-desktop-portal-umbriel" : appId;
      auto reason = optionValue<std::string>(options, "reason").value_or(std::string{});
      if (reason.empty()) {
        reason = "Inhibited by application";
      }

      auto inhibition = std::make_unique<Inhibition>(connection, who, reason);
      inhibition->flags = activeFlags;
      const bool idle = (activeFlags & kInhibitIdle) != 0;
      bool askScreenSaver = idle;

      try {
        inhibition->inhibitorFd = inhibitLogin1(activeFlags, who, reason);
      } catch (const sdbus::Error&) {
        if (activeFlags != kInhibitIdle) {
          throw;
        }
        try {
          requestScreenSaver(handle, *inhibition, true);
        } catch (const sdbus::Error&) {
          throw failure("Unable to inhibit idle through logind or the screensaver");
        }
        askScreenSaver = false;
      }

      inhibition->request = std::make_unique<Request>(connection, frontend, handle, [this, key = std::string(handle)] {
        defer([this, key] { requests.erase(key); });
      });
      const auto [it, _] = requests.emplace(handle, std::move(inhibition));
      if (askScreenSaver) {
        requestScreenSaver(it->first, *it->second);
      }
    }

    uint32_t createMonitor(const sdbus::ObjectPath& handle, const sdbus::ObjectPath& sessionHandle) {
      if (!validPath(handle, kRequestPrefix)
          || !validPath(sessionHandle, kSessionPrefix)
          || monitors.contains(sessionHandle)
          || monitors.size() >= kSessionLimit) {
        return uint32_t{2};
      }

      try {
        auto session = sdbus::createObject(connection, sessionHandle);
        session
            ->addVTable(
                sdbus::registerMethod("Close").implementedAs([this, path = std::string(sessionHandle)] {
                  requireFrontend();
                  defer([this, path] { monitors.erase(path); });
                }),
                sdbus::registerSignal("Closed").withParameters(),
                sdbus::registerProperty("version").withGetter([] { return uint32_t{1}; })
            )
            .forInterface(kSessionInterface);
        monitors.emplace(sessionHandle, std::move(session));
      } catch (const sdbus::Error&) {
        return uint32_t{2};
      }
      return uint32_t{0};
    }

    void queryEndResponse(const sdbus::ObjectPath& sessionHandle) {
      if (!monitors.contains(sessionHandle)) {
        throw failure("Invalid inhibit monitor session");
      }
    }

    void registerInterface() {
      registration =
          object
              .addVTable(
                  sdbus::registerMethod("Inhibit")
                      .implementedAs([this](
                                         const sdbus::ObjectPath& handle, const std::string& appId,
                                         const std::string& window, uint32_t flags, const PortalResults& options
                                     ) {
                        requireFrontend();
                        inhibit(handle, appId, window, flags, options);
                      })
                      .withInputParamNames("handle", "app_id", "window", "flags", "options"),
                  sdbus::registerMethod("CreateMonitor")
                      .implementedAs([this](
                                         sdbus::Result<uint32_t>&& response, const sdbus::ObjectPath& handle,
                                         const sdbus::ObjectPath& sessionHandle, const std::string&, const std::string&
                                     ) {
                        requireFrontend();
                        const uint32_t code = createMonitor(handle, sessionHandle);
                        response.returnResults(code);
                        // The frontend only knows the session once it has the reply.
                        if (code == 0) {
                          sendInitialState(sessionHandle);
                        }
                      })
                      .withInputParamNames("handle", "session_handle", "app_id", "window")
                      .withOutputParamNames("response"),
                  sdbus::registerMethod("QueryEndResponse")
                      .implementedAs([this](const sdbus::ObjectPath& sessionHandle) {
                        requireFrontend();
                        queryEndResponse(sessionHandle);
                      })
                      .withInputParamNames("session_handle"),
                  sdbus::registerSignal("StateChanged").withParameters<sdbus::ObjectPath, PortalResults>()
              )
              .forInterface(kInterface, sdbus::return_slot);
    }
  };

  InhibitPortal::InhibitPortal(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object)
      : m_impl(std::make_unique<Impl>(loop, connection, object)) {}
  InhibitPortal::~InhibitPortal() = default;
} // namespace xdpu

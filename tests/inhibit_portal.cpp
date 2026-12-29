#include "dbus/inhibit.h"
#include "dbus/request.h"
#include "loop/loop.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

  using namespace std::chrono_literals;

  constexpr auto kPortalBusName = "org.freedesktop.impl.portal.desktop.umbriel";
  constexpr auto kFrontendBusName = "org.freedesktop.portal.Desktop";
  constexpr auto kDesktopPath = "/org/freedesktop/portal/desktop";
  constexpr auto kScreenSaverBusName = "org.freedesktop.ScreenSaver";
  constexpr auto kScreenSaverPath = "/org/freedesktop/ScreenSaver";
  constexpr auto kLogin1BusName = "org.freedesktop.login1";
  constexpr auto kLogin1Path = "/org/freedesktop/login1";
  constexpr auto kInhibitInterface = "org.freedesktop.impl.portal.Inhibit";
  constexpr auto kRequestInterface = "org.freedesktop.impl.portal.Request";
  constexpr auto kScreenSaverInterface = "org.freedesktop.ScreenSaver";
  constexpr auto kLogin1Interface = "org.freedesktop.login1.Manager";

  constexpr uint32_t kLogout = 1;
  constexpr uint32_t kUserSwitch = 2;
  constexpr uint32_t kSuspend = 4;
  constexpr uint32_t kIdle = 8;

  void check(bool condition, std::string_view message) {
    if (!condition) {
      throw std::runtime_error(std::string(message));
    }
  }

  template <typename Predicate> void waitFor(Predicate predicate, std::string_view message) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
      if (predicate()) {
        return;
      }
      std::this_thread::sleep_for(2ms);
    }
    check(predicate(), message);
  }

  template <typename Callback> void expectDbusError(Callback callback, std::string_view message) {
    bool failed = false;
    try {
      callback();
    } catch (const sdbus::Error&) {
      failed = true;
    }
    check(failed, message);
  }

  sdbus::Error dbusFailure(const char* message) {
    return sdbus::Error{sdbus::Error::Name{"org.freedesktop.DBus.Error.Failed"}, message};
  }

  class ScreenSaverMock {
  public:
    ScreenSaverMock() { start(); }

    // Each start uses a new connection, so it has a new unique name and reissues cookies, like a restarted service.
    void start() {
      {
        std::scoped_lock lock(m_mutex);
        m_cookie = 100;
        m_inhibitCalls = 0;
        m_uninhibited.clear();
        m_active = false;
      }
      m_connection = sdbus::createSessionBusConnection();
      m_object = sdbus::createObject(*m_connection, sdbus::ObjectPath{kScreenSaverPath});
      m_object
          ->addVTable(
              sdbus::registerMethod("Inhibit")
                  .implementedAs([this](sdbus::Result<uint32_t>&& result, const std::string&, const std::string&) {
                    uint32_t cookie = 0;
                    {
                      std::scoped_lock lock(m_mutex);
                      if (!m_failInhibit) {
                        ++m_inhibitCalls;
                        cookie = ++m_cookie;
                        if (m_holdReplies) {
                          m_held.emplace_back(std::move(result), cookie);
                          return;
                        }
                      }
                    }
                    if (cookie == 0) {
                      result.returnError(dbusFailure("screensaver inhibition unavailable"));
                    } else {
                      result.returnResults(cookie);
                    }
                  })
                  .withInputParamNames("application", "reason")
                  .withOutputParamNames("cookie"),
              sdbus::registerMethod("UnInhibit")
                  .implementedAs([this](uint32_t cookie) {
                    {
                      std::scoped_lock lock(m_mutex);
                      m_uninhibited.push_back(cookie);
                    }
                  })
                  .withInputParamNames("cookie"),
              sdbus::registerMethod("GetActive")
                  .implementedAs([this] -> bool {
                    std::scoped_lock lock(m_mutex);
                    if (m_failGetActive) {
                      throw dbusFailure("screensaver state unavailable");
                    }
                    return m_active;
                  })
                  .withOutputParamNames("active"),
              sdbus::registerMethod("SetActive")
                  .implementedAs([this](bool active) {
                    {
                      std::scoped_lock lock(m_mutex);
                      m_active = active;
                    }
                    m_object->emitSignal("ActiveChanged").onInterface(kScreenSaverInterface).withArguments(active);
                  })
                  .withInputParamNames("active"),
              sdbus::registerSignal("ActiveChanged").withParameters<bool>()
          )
          .forInterface(kScreenSaverInterface);
      m_connection->requestName(sdbus::ServiceName{kScreenSaverBusName});
      m_connection->enterEventLoopAsync();
    }

    void stop() {
      if (!m_connection) {
        return;
      }
      m_connection->releaseName(sdbus::ServiceName{kScreenSaverBusName});
      m_connection->leaveEventLoop();
      {
        std::scoped_lock lock(m_mutex);
        m_held.clear();
      }
      m_object.reset();
      m_connection.reset();
    }

    ~ScreenSaverMock() { stop(); }

    void failInhibit(bool value) {
      std::scoped_lock lock(m_mutex);
      m_failInhibit = value;
    }

    void holdReplies(bool value) {
      std::scoped_lock lock(m_mutex);
      m_holdReplies = value;
    }

    void sendHeldReplies() {
      std::vector<std::pair<sdbus::Result<uint32_t>, uint32_t>> held;
      {
        std::scoped_lock lock(m_mutex);
        held.swap(m_held);
      }
      for (auto& [result, cookie] : held) {
        result.returnResults(cookie);
      }
    }

    void failGetActive(bool value) {
      std::scoped_lock lock(m_mutex);
      m_failGetActive = value;
    }

    uint32_t inhibitCalls() const {
      std::scoped_lock lock(m_mutex);
      return m_inhibitCalls;
    }

    std::vector<uint32_t> uninhibited() const {
      std::scoped_lock lock(m_mutex);
      return m_uninhibited;
    }

    void setActive(bool active) {
      auto controlConnection = sdbus::createSessionBusConnection();
      auto proxy = sdbus::createProxy(
          *controlConnection, sdbus::ServiceName{kScreenSaverBusName}, sdbus::ObjectPath{kScreenSaverPath}
      );
      proxy->callMethod("SetActive").onInterface(kScreenSaverInterface).withArguments(active);
    }

  private:
    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_object;
    mutable std::mutex m_mutex;
    bool m_active = false;
    bool m_failInhibit = false;
    bool m_failGetActive = false;
    bool m_holdReplies = false;
    std::vector<std::pair<sdbus::Result<uint32_t>, uint32_t>> m_held;
    uint32_t m_cookie = 100;
    uint32_t m_inhibitCalls = 0;
    std::vector<uint32_t> m_uninhibited;
  };

  class Login1Mock {
  public:
    struct Call {
      std::string what;
      std::string who;
      std::string why;
      std::string mode;
    };

    Login1Mock()
        : m_connection(sdbus::createSessionBusConnection(sdbus::ServiceName{kLogin1BusName})),
          m_object(sdbus::createObject(*m_connection, sdbus::ObjectPath{kLogin1Path})) {
      m_object
          ->addVTable(
              sdbus::registerMethod("Inhibit")
                  .implementedAs(
                      [this](
                          const std::string& what, const std::string& who, const std::string& why,
                          const std::string& mode
                      ) -> sdbus::UnixFd {
                        {
                          std::scoped_lock lock(m_mutex);
                          m_calls.push_back({what, who, why, mode});
                          if (m_failInhibit) {
                            throw dbusFailure("login1 inhibition unavailable");
                          }
                        }
                        int fds[2] = {-1, -1};
                        if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) {
                          throw dbusFailure("pipe2 failed in login1 mock");
                        }
                        sdbus::UnixFd inhibitorFd{fds[0]};
                        ::close(fds[0]);
                        {
                          std::scoped_lock lock(m_mutex);
                          m_writeFds.push_back(fds[1]);
                        }
                        return inhibitorFd;
                      }
                  )
                  .withInputParamNames("what", "who", "why", "mode")
                  .withOutputParamNames("fd")
          )
          .forInterface(kLogin1Interface);
      m_connection->enterEventLoopAsync();
    }

    ~Login1Mock() {
      m_connection->leaveEventLoop();
      for (const int fd : m_writeFds) {
        ::close(fd);
      }
    }

    void failInhibit(bool value) {
      std::scoped_lock lock(m_mutex);
      m_failInhibit = value;
    }

    std::vector<Call> calls() const {
      std::scoped_lock lock(m_mutex);
      return m_calls;
    }

    bool allLocksReleased() const {
      std::scoped_lock lock(m_mutex);
      return countReleasedLocks() == m_writeFds.size();
    }

    size_t releasedLockCount() const {
      std::scoped_lock lock(m_mutex);
      return countReleasedLocks();
    }

  private:
    size_t countReleasedLocks() const {
      size_t released = 0;
      for (const int fd : m_writeFds) {
        pollfd descriptor{fd, POLLOUT, 0};
        if (::poll(&descriptor, 1, 0) >= 0 && (descriptor.revents & POLLERR) != 0) {
          ++released;
        }
      }
      return released;
    }

    std::unique_ptr<sdbus::IConnection> m_connection;
    std::unique_ptr<sdbus::IObject> m_object;
    mutable std::mutex m_mutex;
    bool m_failInhibit = false;
    std::vector<Call> m_calls;
    std::vector<int> m_writeFds;
  };

  class Fixture {
  public:
    Fixture()
        : m_frontend(sdbus::createSessionBusConnection(sdbus::ServiceName{kFrontendBusName})),
          m_backend(sdbus::createSessionBusConnection(sdbus::ServiceName{kPortalBusName})),
          m_other(sdbus::createSessionBusConnection()),
          m_desktopObject(sdbus::createObject(*m_backend, sdbus::ObjectPath{kDesktopPath})),
          m_portal(std::make_unique<xdpu::InhibitPortal>(m_loop, *m_backend, *m_desktopObject)),
          m_frontendProxy(
              sdbus::createProxy(*m_frontend, sdbus::ServiceName{kPortalBusName}, sdbus::ObjectPath{kDesktopPath})
          ) {
      m_backend->enterEventLoopAsync();
      m_frontend->enterEventLoopAsync();
      m_other->enterEventLoopAsync();
    }

    ~Fixture() {
      stopBackendLoop();
      m_frontend->leaveEventLoop();
      m_other->leaveEventLoop();
      m_portal.reset();
    }

    void inhibit(const std::string& token, uint32_t flags) {
      inhibitHandle("/org/freedesktop/portal/desktop/request/test/" + token, flags);
    }

    void inhibitHandle(const std::string& handle, uint32_t flags) {
      xdpu::PortalResults options;
      options.emplace("reason", sdbus::Variant{std::string{"Inhibit portal integration test"}});
      m_frontendProxy->callMethod("Inhibit")
          .onInterface(kInhibitInterface)
          .withArguments(
              sdbus::ObjectPath{handle}, std::string{"org.example.InhibitTest"}, std::string{}, flags, options
          );
    }

    uint32_t createMonitor(const std::string& token) {
      return createMonitorPaths(
          "/org/freedesktop/portal/desktop/request/test/monitor_" + token,
          "/org/freedesktop/portal/desktop/session/test/" + token
      );
    }

    uint32_t createMonitorPaths(const std::string& handle, const std::string& sessionHandle) {
      uint32_t response = 99;
      m_frontendProxy->callMethod("CreateMonitor")
          .onInterface(kInhibitInterface)
          .withArguments(
              sdbus::ObjectPath{handle}, sdbus::ObjectPath{sessionHandle}, std::string{"org.example.InhibitTest"},
              std::string{}
          )
          .storeResultsTo(response);
      return response;
    }

    void queryEndResponse(const std::string& token) {
      m_frontendProxy->callMethod("QueryEndResponse")
          .onInterface(kInhibitInterface)
          .withArguments(sdbus::ObjectPath{"/org/freedesktop/portal/desktop/session/test/" + token});
    }

    std::unique_ptr<sdbus::IProxy> monitorProxy(const std::string& token) {
      return sdbus::createProxy(
          *m_frontend, sdbus::ServiceName{kPortalBusName},
          sdbus::ObjectPath{"/org/freedesktop/portal/desktop/session/test/" + token}
      );
    }

    void closeRequest(const std::string& token) {
      auto request = sdbus::createProxy(
          *m_frontend, sdbus::ServiceName{kPortalBusName},
          sdbus::ObjectPath{"/org/freedesktop/portal/desktop/request/test/" + token}
      );
      request->callMethod("Close").onInterface(kRequestInterface).withArguments();
    }

    void closeMonitor(const std::string& token) {
      auto session = monitorProxy(token);
      session->callMethod("Close").onInterface("org.freedesktop.impl.portal.Session").withArguments();
    }

    void destroyPortal() {
      stopBackendLoop();
      m_portal.reset();
    }

    void pumpLoop() {
      m_loop.addTimer(50, [this] { m_loop.quit(); });
      m_loop.run();
    }

    sdbus::IConnection& otherConnection() { return *m_other; }
    sdbus::IProxy& desktopProxy() { return *m_frontendProxy; }

    ScreenSaverMock screensaver;
    Login1Mock login1;

  private:
    // Both session and system bus connections use dbus-run-session's private bus in this test.
    xdpu::Loop m_loop;
    std::unique_ptr<sdbus::IConnection> m_frontend;
    std::unique_ptr<sdbus::IConnection> m_backend;
    std::unique_ptr<sdbus::IConnection> m_other;
    std::unique_ptr<sdbus::IObject> m_desktopObject;
    std::unique_ptr<xdpu::InhibitPortal> m_portal;
    std::unique_ptr<sdbus::IProxy> m_frontendProxy;
    bool m_backendLoopRunning = true;

    void stopBackendLoop() {
      if (m_backendLoopRunning) {
        m_backend->leaveEventLoop();
        m_backendLoopRunning = false;
      }
    }
  };

  void testUnsupportedFlagsAreRejected() {
    Fixture fixture;
    for (const uint32_t flag : std::array{kLogout, kUserSwitch, uint32_t{0}}) {
      bool rejected = false;
      try {
        fixture.inhibit("unsupported_" + std::to_string(flag), flag);
      } catch (const sdbus::Error&) {
        rejected = true;
      }
      check(rejected, "unsupported-only or empty inhibition flags must be rejected");
    }
    check(fixture.login1.calls().empty(), "unsupported-only requests must not call logind");
    check(fixture.screensaver.inhibitCalls() == 0, "unsupported-only requests must not inhibit the screensaver");
  }

  void testBestEffortMixedFlagsAndSuspend() {
    Fixture fixture;
    fixture.inhibit("logout_suspend", kLogout | kSuspend);
    fixture.inhibit("switch_suspend", kUserSwitch | kSuspend);
    const auto calls = fixture.login1.calls();
    check(calls.size() == 2, "mixed unsupported/supported requests must acquire the supported inhibitor");
    check(calls[0].what == "sleep" && calls[1].what == "sleep", "Suspend must map to the logind sleep inhibitor");
    check(calls[0].mode == "block" && calls[1].mode == "block", "logind inhibitors must use block mode");
    fixture.closeRequest("logout_suspend");
    fixture.pumpLoop();
    waitFor(
        [&] { return fixture.login1.releasedLockCount() == 1; },
        "closing one request must release only its own inhibitor fd"
    );
    fixture.destroyPortal();
    waitFor(
        [&] { return fixture.login1.allLocksReleased(); }, "logind inhibitor FDs must close with the portal requests"
    );
  }

  void testInvalidAndDuplicateRequestHandles() {
    Fixture fixture;
    expectDbusError(
        [&] { fixture.inhibitHandle("/org/example/request/invalid", kSuspend); },
        "an inhibit request outside the request namespace must be rejected"
    );

    fixture.inhibit("duplicate", kIdle);
    expectDbusError(
        [&] { fixture.inhibit("duplicate", kSuspend); }, "a duplicate inhibit request handle must be rejected"
    );
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "idle must inhibit the screensaver once");
    check(fixture.login1.calls().size() == 1, "duplicate request must not acquire another logind inhibitor");
    fixture.closeRequest("duplicate");
    fixture.pumpLoop();
    waitFor(
        [&] { return fixture.screensaver.uninhibited().size() == 1; },
        "closing a request must release its screensaver cookie"
    );
  }

  void testOnlyFrontendCanControlPortal() {
    Fixture fixture;
    auto otherProxy = sdbus::createProxy(
        fixture.otherConnection(), sdbus::ServiceName{kPortalBusName}, sdbus::ObjectPath{kDesktopPath}
    );
    xdpu::PortalResults options;
    expectDbusError(
        [&] {
          otherProxy->callMethod("Inhibit")
              .onInterface(kInhibitInterface)
              .withArguments(
                  sdbus::ObjectPath{"/org/freedesktop/portal/desktop/request/test/untrusted"},
                  std::string{"org.example.Untrusted"}, std::string{}, kSuspend, options
              );
        },
        "only the registered desktop portal frontend may create inhibit requests"
    );
    check(fixture.login1.calls().empty(), "unauthorized request must not acquire a logind inhibitor");

    check(fixture.createMonitor("untrusted_close") == 0, "authorized frontend should create a monitor");
    auto session = sdbus::createProxy(
        fixture.otherConnection(), sdbus::ServiceName{kPortalBusName},
        sdbus::ObjectPath{"/org/freedesktop/portal/desktop/session/test/untrusted_close"}
    );
    expectDbusError(
        [&] { session->callMethod("Close").onInterface("org.freedesktop.impl.portal.Session").withArguments(); },
        "only the registered desktop portal frontend may close monitor sessions"
    );
    // The failed Close must leave the session open for the authorized frontend.
    fixture.queryEndResponse("untrusted_close");
  }

  void testLogin1Failure() {
    Fixture fixture;
    fixture.login1.failInhibit(true);

    expectDbusError(
        [&] { fixture.inhibit("suspend_without_logind", kSuspend); }, "suspend alone must fail without logind"
    );
    check(fixture.screensaver.inhibitCalls() == 0, "suspend alone must not reach the screensaver");

    fixture.inhibit("combined_without_logind", kSuspend | kIdle);
    check(fixture.screensaver.inhibitCalls() == 1, "combined flags must fall back to the screensaver");

    fixture.inhibit("idle_without_logind", kIdle);
    check(fixture.screensaver.inhibitCalls() == 2, "idle must work through the screensaver alone");

    fixture.screensaver.failInhibit(true);
    expectDbusError([&] { fixture.inhibit("nothing", kIdle); }, "idle must fail when both services fail");
  }

  void testIdleUsesBoth() {
    Fixture fixture;
    fixture.inhibit("idle", kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "idle must inhibit the screensaver");
    check(fixture.login1.calls().size() == 1 && fixture.login1.calls().front().what == "idle", "idle must take a lock");

    fixture.screensaver.failInhibit(true);
    fixture.inhibit("logind_only", kIdle);
    check(fixture.login1.calls().size() == 2, "a screensaver failure must leave the logind lock");
    fixture.closeRequest("idle");
    fixture.pumpLoop();
    fixture.closeRequest("logind_only");
    fixture.pumpLoop();
    waitFor([&] { return fixture.screensaver.uninhibited().size() == 1; }, "cookies must be released");
    waitFor([&] { return fixture.login1.allLocksReleased(); }, "logind FDs must close");
  }

  void testCombinedFlags() {
    Fixture fixture;
    fixture.inhibit("combined", kSuspend | kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "combined must inhibit the screensaver");
    const auto calls = fixture.login1.calls();
    check(calls.size() == 1 && calls.front().what == "sleep:idle", "combined flags must take one sleep:idle lock");
    fixture.closeRequest("combined");
    fixture.pumpLoop();
    waitFor([&] { return fixture.screensaver.uninhibited().size() == 1; }, "combined must release its cookie");
    waitFor([&] { return fixture.login1.allLocksReleased(); }, "combined request must release its logind FD");
  }

  void testSlowScreenSaver() {
    Fixture fixture;
    fixture.screensaver.holdReplies(true);
    fixture.inhibit("closed_early", kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "the call must be pending");
    fixture.closeRequest("closed_early");
    fixture.pumpLoop();
    fixture.screensaver.sendHeldReplies();
    waitFor(
        [&] { return fixture.screensaver.uninhibited() == std::vector<uint32_t>{101}; },
        "a reply for a closed request must be released"
    );

    // The same handle again, while the first call is still pending.
    fixture.inhibit("reused", kIdle);
    fixture.closeRequest("reused");
    fixture.pumpLoop();
    fixture.inhibit("reused", kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 3; }, "both calls must be pending");
    fixture.screensaver.sendHeldReplies();
    waitFor(
        [&] { return fixture.screensaver.uninhibited() == std::vector<uint32_t>{101, 102}; },
        "only the superseded cookie must be released"
    );
  }

  void testScreenSaverRestart() {
    Fixture fixture;
    fixture.inhibit("before_restart", kSuspend | kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "idle must inhibit the screensaver");

    fixture.screensaver.stop();
    fixture.screensaver.start();
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 1; }, "a restarted screensaver must be re-inhibited");
    check(fixture.login1.calls().size() == 1, "a restart must not touch logind");
    check(fixture.login1.releasedLockCount() == 0, "the logind lock must survive a restart");

    fixture.inhibit("after_restart", kIdle);
    waitFor([&] { return fixture.screensaver.inhibitCalls() == 2; }, "the second request must inhibit");
    fixture.closeRequest("before_restart");
    fixture.pumpLoop();
    waitFor(
        [&] { return fixture.screensaver.uninhibited() == std::vector<uint32_t>{101}; },
        "closing a request must release only its own cookie after a restart"
    );
  }

  void testMonitorStateAndUnknownState() {
    Fixture fixture;
    std::mutex mutex;
    std::vector<std::pair<std::string, xdpu::PortalResults>> states;
    fixture.desktopProxy()
        .uponSignal("StateChanged")
        .onInterface(kInhibitInterface)
        .call([&](const sdbus::ObjectPath& path, const xdpu::PortalResults& state) {
          {
            std::scoped_lock lock(mutex);
            states.emplace_back(static_cast<std::string>(path), state);
          }
        });

    fixture.screensaver.failGetActive(true);
    check(fixture.createMonitor("never_known") == 0, "CreateMonitor must succeed without GetActive");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return states.size() == 1;
        },
        "CreateMonitor must emit its initial state"
    );
    {
      std::scoped_lock lock(mutex);
      check(!states.back().second.contains("screensaver-active"), "a never observed state must be omitted");
      states.clear();
    }
    fixture.closeMonitor("never_known");
    fixture.pumpLoop();
    fixture.screensaver.failGetActive(false);

    check(fixture.createMonitor("active") == 0, "CreateMonitor must succeed");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return !states.empty();
        },
        "CreateMonitor must emit its initial state"
    );
    {
      std::scoped_lock lock(mutex);
      const auto& state = states.front().second;
      const auto it = state.find("screensaver-active");
      check(it != state.end() && !it->second.get<bool>(), "known inactive state must be reported as false");
      check(state.at("session-state").get<uint32_t>() == 1, "monitor state must report a running session");
    }
    // QueryEndResponse succeeds while the monitor session is active.
    fixture.queryEndResponse("active");

    fixture.screensaver.setActive(true);
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return states.size() >= 2;
        },
        "ActiveChanged must be forwarded as StateChanged"
    );
    {
      std::scoped_lock lock(mutex);
      const auto& state = states.back().second;
      const auto it = state.find("screensaver-active");
      check(it != state.end() && it->second.get<bool>(), "active screensaver changes must report true");
    }

    fixture.screensaver.failGetActive(true);
    check(fixture.createMonitor("cached") == 0, "CreateMonitor must still succeed when GetActive fails");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return states.back().first.ends_with("/cached");
        },
        "monitor must emit its initial state"
    );
    {
      std::scoped_lock lock(mutex);
      const auto& state = states.back().second;
      check(
          state.contains("screensaver-active") && state.at("screensaver-active").get<bool>(),
          "the last ActiveChanged value must be used when GetActive fails"
      );
    }

    fixture.screensaver.stop();
    fixture.screensaver.start();
    check(fixture.createMonitor("unknown") == 0, "CreateMonitor must succeed after a screensaver restart");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return states.back().first.ends_with("/unknown");
        },
        "monitor must emit its initial state"
    );
    {
      std::scoped_lock lock(mutex);
      const auto& state = states.back().second;
      check(!state.contains("screensaver-active"), "a restart must discard the cached screensaver state");
      check(state.at("session-state").get<uint32_t>() == 1, "session-state must remain available");
    }
    fixture.queryEndResponse("unknown");
    fixture.destroyPortal();
  }

  void testMonitorValidationAndClose() {
    Fixture fixture;
    std::mutex mutex;
    std::vector<std::string> statePaths;
    fixture.desktopProxy()
        .uponSignal("StateChanged")
        .onInterface(kInhibitInterface)
        .call([&](const sdbus::ObjectPath& path, const xdpu::PortalResults&) {
          std::scoped_lock lock(mutex);
          statePaths.emplace_back(static_cast<std::string>(path));
        });

    check(
        fixture.createMonitorPaths(
            "/org/freedesktop/portal/desktop/request/test/invalid", "/org/example/session/invalid"
        ) == 2,
        "CreateMonitor must reject a session outside the session namespace"
    );
    check(fixture.createMonitor("duplicate") == 0, "first monitor creation must succeed");
    check(fixture.createMonitor("duplicate") == 2, "duplicate monitor session must be rejected");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return std::ranges::count(statePaths, "/org/freedesktop/portal/desktop/session/test/duplicate") == 1;
        },
        "CreateMonitor must emit one initial state for the accepted session"
    );
    // A valid session accepts QueryEndResponse before it is closed.
    fixture.queryEndResponse("duplicate");
    fixture.closeMonitor("duplicate");
    fixture.pumpLoop();
    expectDbusError(
        [&] { fixture.queryEndResponse("duplicate"); }, "a closed monitor must no longer accept QueryEndResponse"
    );

    fixture.screensaver.setActive(true);
    check(fixture.createMonitor("after_close") == 0, "a new monitor must work after closing an earlier session");
    waitFor(
        [&] {
          std::scoped_lock lock(mutex);
          return std::ranges::count(statePaths, "/org/freedesktop/portal/desktop/session/test/after_close") == 1;
        },
        "the new monitor must receive its initial state"
    );
    {
      std::scoped_lock lock(mutex);
      check(
          std::ranges::count(statePaths, "/org/freedesktop/portal/desktop/session/test/duplicate") == 1,
          "screensaver changes must not be forwarded to a closed monitor"
      );
    }
  }

  void testRequestLimit() {
    Fixture fixture;
    for (uint32_t index = 0; index < 64; ++index) {
      fixture.inhibit("limit_" + std::to_string(index), kSuspend);
    }
    expectDbusError(
        [&] { fixture.inhibit("limit_overflow", kSuspend); }, "inhibit requests must stop at the request limit"
    );
    check(fixture.login1.calls().size() == 64, "the rejected request must not acquire a logind inhibitor");
    fixture.destroyPortal();
    waitFor([&] { return fixture.login1.allLocksReleased(); }, "destroying the portal must release all request locks");
  }

  void testMonitorLimit() {
    Fixture fixture;
    for (uint32_t index = 0; index < 64; ++index) {
      check(fixture.createMonitor("limit_" + std::to_string(index)) == 0, "monitor below limit must succeed");
    }
    check(fixture.createMonitor("limit_overflow") == 2, "monitor creation must stop at the session limit");
    fixture.destroyPortal();
  }

} // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);
  try {
    const char* sessionBusAddress = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    check(sessionBusAddress != nullptr, "dbus-run-session must provide a session bus address");
    check(
        ::setenv("DBUS_SYSTEM_BUS_ADDRESS", sessionBusAddress, 1) == 0,
        "unable to route the test system bus connection to the private session bus"
    );
    testUnsupportedFlagsAreRejected();
    testBestEffortMixedFlagsAndSuspend();
    testInvalidAndDuplicateRequestHandles();
    testOnlyFrontendCanControlPortal();
    testLogin1Failure();
    testIdleUsesBoth();
    testCombinedFlags();
    testSlowScreenSaver();
    testScreenSaverRestart();
    testMonitorStateAndUnknownState();
    testMonitorValidationAndClose();
    testRequestLimit();
    testMonitorLimit();
  } catch (const std::exception& error) {
    std::println(stderr, "inhibit portal test failed: {}", error.what());
    return EXIT_FAILURE;
  }
  std::println("inhibit portal tests passed");
  return EXIT_SUCCESS;
}

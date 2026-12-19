#include "dbus/clipboard.h"

#include "dbus/frontend.h"
#include "dbus/request.h"
#include "loop/loop.h"
#include "wayland/wayland.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <ext-data-control-v1-client-protocol.h>
#include <fcntl.h>
#include <map>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>

namespace xdpu {

  namespace {
    constexpr char kInterface[] = "org.freedesktop.impl.portal.Clipboard";
    constexpr std::string_view kSessionPrefix = "/org/freedesktop/portal/desktop/session/";
    constexpr int kTransferTimeoutMs = 5000;
    constexpr size_t kTransferLimit = 64;
    constexpr size_t kRequestedLimit = 128;

    sdbus::Error failure(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.Failed"}, message};
    }

    template <typename T> std::optional<T> option(const PortalResults& options, const char* key) {
      const auto found = options.find(key);
      if (found == options.end() || !found->second.containsValueOfType<T>()) {
        return std::nullopt;
      }
      return found->second.get<T>();
    }
  } // namespace

  struct ClipboardPortal::Impl {
    struct PendingOffer {
      std::vector<std::string> mimeTypes;
    };

    struct PendingTransfer {
      std::string sessionPath;
      int fd = -1;
      int timerId = 0;
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    WaylandContext& wayland;
    Frontend frontend;

    wl_registry* registry = nullptr;
    wl_seat* seat = nullptr;
    uint32_t seatName = 0;
    ext_data_control_manager_v1* manager = nullptr;
    uint32_t managerName = 0;
    ext_data_control_device_v1* device = nullptr;

    ext_data_control_offer_v1* currentOffer = nullptr;
    std::vector<std::string> currentMimeTypes;
    std::map<ext_data_control_offer_v1*, PendingOffer> pendingOffers;

    ext_data_control_source_v1* currentSource = nullptr;
    std::string ownerSession;

    std::set<std::string> requestedSessions;
    std::set<std::string> enabledSessions;

    std::map<uint32_t, PendingTransfer> pendingTransfers;
    uint32_t nextSerial = 1;

    Impl(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland)
        : loop(loop), connection(connection), object(object), wayland(wayland),
          frontend(connection, [this](const std::string&, const std::string&, bool changed) {
            if (changed) {
              closeAllSessions();
            }
          }) {
      registry = wl_display_get_registry(wayland.display());
      static constexpr wl_registry_listener listener{.global = onGlobal, .global_remove = onGlobalRemove};
      wl_registry_add_listener(registry, &listener, this);
      wayland.roundtrip();
      ensureDevice();
      registerInterface();
    }

    ~Impl() {
      closeAllSessions();
      destroyCurrentOffer();
      for (auto& [offer, pending] : pendingOffers) {
        (void)pending;
        ext_data_control_offer_v1_destroy(offer);
      }
      pendingOffers.clear();
      destroyCurrentSource();
      if (device != nullptr) {
        ext_data_control_device_v1_destroy(device);
        device = nullptr;
      }
      if (manager != nullptr) {
        ext_data_control_manager_v1_destroy(manager);
        manager = nullptr;
      }
      if (seat != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
          wl_seat_release(seat);
        } else {
          wl_seat_destroy(seat);
        }
        seat = nullptr;
      }
      if (registry != nullptr) {
        wl_registry_destroy(registry);
        registry = nullptr;
      }
      wayland.flush();
    }

    bool isAvailable() const { return manager != nullptr && device != nullptr && wayland.connected(); }

    void ensureDevice() {
      if (device != nullptr || manager == nullptr || seat == nullptr) {
        return;
      }
      device = ext_data_control_manager_v1_get_data_device(manager, seat);
      if (device != nullptr) {
        static constexpr ext_data_control_device_v1_listener listener{
            .data_offer = onDataOffer,
            .selection = onSelection,
            .finished = onDeviceFinished,
            .primary_selection = onPrimarySelection,
        };
        ext_data_control_device_v1_add_listener(device, &listener, this);
        wayland.flush();
      }
    }

    void destroyCurrentOffer() {
      if (currentOffer != nullptr) {
        ext_data_control_offer_v1_destroy(currentOffer);
        currentOffer = nullptr;
      }
      currentMimeTypes.clear();
    }

    void destroyCurrentSource() {
      if (currentSource != nullptr) {
        ext_data_control_source_v1_destroy(currentSource);
        currentSource = nullptr;
      }
      ownerSession.clear();
    }

    void closeTransfer(uint32_t serial) {
      const auto found = pendingTransfers.find(serial);
      if (found == pendingTransfers.end()) {
        return;
      }
      if (found->second.timerId != 0) {
        loop.removeTimer(found->second.timerId);
      }
      if (found->second.fd >= 0) {
        ::close(found->second.fd);
      }
      pendingTransfers.erase(found);
    }

    void closeTransfersForSession(const std::string& sessionPath) {
      std::vector<uint32_t> toClose;
      for (const auto& [serial, transfer] : pendingTransfers) {
        if (transfer.sessionPath == sessionPath) {
          toClose.push_back(serial);
        }
      }
      for (const uint32_t serial : toClose) {
        closeTransfer(serial);
      }
    }

    void closeAllSessions() {
      requestedSessions.clear();
      enabledSessions.clear();
      std::vector<uint32_t> all;
      all.reserve(pendingTransfers.size());
      for (const auto& [serial, transfer] : pendingTransfers) {
        (void)transfer;
        all.push_back(serial);
      }
      for (const uint32_t serial : all) {
        closeTransfer(serial);
      }
      destroyCurrentSource();
    }

    void emitOwnerChanged(const std::string& sessionPath) {
      const bool isOwner = !ownerSession.empty() && ownerSession == sessionPath;
      PortalResults options;
      options.emplace("mime_types", sdbus::Variant{currentMimeTypes});
      options.emplace("session_is_owner", sdbus::Variant{isOwner});
      try {
        object.emitSignal("SelectionOwnerChanged")
            .onInterface(kInterface)
            .withArguments(sdbus::ObjectPath{sessionPath}, options);
      } catch (const sdbus::Error&) {
      }
    }

    void broadcastOwnerChanged() {
      for (const auto& sessionPath : enabledSessions) {
        emitOwnerChanged(sessionPath);
      }
    }

    void requireEnabled(const std::string& sessionPath) const {
      frontend.require("clipboard");
      if (!enabledSessions.contains(sessionPath)) {
        throw failure("Clipboard access is not enabled for this session");
      }
    }

    bool enableForSession(const std::string& sessionPath) {
      if (requestedSessions.erase(sessionPath) == 0 || !isAvailable()) {
        return false;
      }
      enabledSessions.insert(sessionPath);
      if (currentOffer != nullptr || !currentMimeTypes.empty()) {
        emitOwnerChanged(sessionPath);
      }
      return true;
    }

    void closeSession(const std::string& sessionPath) {
      requestedSessions.erase(sessionPath);
      enabledSessions.erase(sessionPath);
      closeTransfersForSession(sessionPath);
      if (ownerSession == sessionPath) {
        destroyCurrentSource();
        if (device != nullptr) {
          ext_data_control_device_v1_set_selection(device, nullptr);
          wayland.flush();
        }
      }
    }

    static void onOfferMimeType(void* data, ext_data_control_offer_v1* offer, const char* mimeType) {
      auto& impl = *static_cast<Impl*>(data);
      if (mimeType == nullptr) {
        return;
      }
      if (const auto found = impl.pendingOffers.find(offer); found != impl.pendingOffers.end()) {
        found->second.mimeTypes.emplace_back(mimeType);
      }
    }

    static void onDataOffer(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      impl.pendingOffers.emplace(offer, PendingOffer{});
      static constexpr ext_data_control_offer_v1_listener listener{.offer = onOfferMimeType};
      ext_data_control_offer_v1_add_listener(offer, &listener, data);
    }

    static void onSelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      impl.destroyCurrentOffer();
      if (offer != nullptr) {
        if (const auto found = impl.pendingOffers.find(offer); found != impl.pendingOffers.end()) {
          impl.currentMimeTypes = std::move(found->second.mimeTypes);
          impl.pendingOffers.erase(found);
        }
        impl.currentOffer = offer;
      }
      impl.broadcastOwnerChanged();
    }

    static void onPrimarySelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      if (offer != nullptr) {
        impl.pendingOffers.erase(offer);
        ext_data_control_offer_v1_destroy(offer);
      }
    }

    static void onDeviceFinished(void* data, ext_data_control_device_v1*) {
      auto& impl = *static_cast<Impl*>(data);
      impl.destroyCurrentOffer();
      if (impl.device != nullptr) {
        ext_data_control_device_v1_destroy(impl.device);
        impl.device = nullptr;
      }
      impl.closeAllSessions();
    }

    static void onSourceSend(void* data, ext_data_control_source_v1* source, const char* mimeType, int32_t fd) {
      auto& impl = *static_cast<Impl*>(data);
      if (source != impl.currentSource
          || impl.ownerSession.empty()
          || !impl.enabledSessions.contains(impl.ownerSession)
          || impl.pendingTransfers.size() >= kTransferLimit) {
        ::close(fd);
        return;
      }
      uint32_t serial = impl.nextSerial++;
      if (serial == 0U) {
        serial = impl.nextSerial++;
      }
      while (impl.pendingTransfers.contains(serial)) {
        serial = impl.nextSerial++;
      }
      const std::string sessionPath = impl.ownerSession;
      const int timerId = impl.loop.addTimer(kTransferTimeoutMs, [&impl, serial] {
        if (const auto found = impl.pendingTransfers.find(serial); found != impl.pendingTransfers.end()) {
          found->second.timerId = 0;
        }
        impl.closeTransfer(serial);
      });
      impl.pendingTransfers.emplace(serial, PendingTransfer{.sessionPath = sessionPath, .fd = fd, .timerId = timerId});
      try {
        impl.object.emitSignal("SelectionTransfer")
            .onInterface(kInterface)
            .withArguments(sdbus::ObjectPath{sessionPath}, std::string{mimeType != nullptr ? mimeType : ""}, serial);
      } catch (const sdbus::Error&) {
        impl.closeTransfer(serial);
      }
    }

    static void onSourceCancelled(void* data, ext_data_control_source_v1* source) {
      auto& impl = *static_cast<Impl*>(data);
      if (source == impl.currentSource) {
        const std::string prevOwner = impl.ownerSession;
        impl.destroyCurrentSource();
        if (!prevOwner.empty()) {
          impl.closeTransfersForSession(prevOwner);
        }
      } else {
        ext_data_control_source_v1_destroy(source);
      }
    }

    static void onGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
      auto& impl = *static_cast<Impl*>(data);
      const std::string_view iface{interface};
      if (iface == ext_data_control_manager_v1_interface.name && impl.manager == nullptr) {
        impl.manager = static_cast<ext_data_control_manager_v1*>(
            wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1)
        );
        impl.managerName = name;
        impl.ensureDevice();
      } else if (iface == wl_seat_interface.name && impl.seat == nullptr) {
        impl.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5U)));
        impl.seatName = name;
        impl.ensureDevice();
      }
    }

    static void onGlobalRemove(void* data, wl_registry*, uint32_t name) {
      auto& impl = *static_cast<Impl*>(data);
      if (name == impl.managerName && impl.manager != nullptr) {
        impl.destroyCurrentOffer();
        impl.destroyCurrentSource();
        if (impl.device != nullptr) {
          ext_data_control_device_v1_destroy(impl.device);
          impl.device = nullptr;
        }
        ext_data_control_manager_v1_destroy(impl.manager);
        impl.manager = nullptr;
        impl.managerName = 0;
        impl.closeAllSessions();
      } else if (name == impl.seatName && impl.seat != nullptr) {
        if (impl.device != nullptr) {
          ext_data_control_device_v1_destroy(impl.device);
          impl.device = nullptr;
        }
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(impl.seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
          wl_seat_release(impl.seat);
        } else {
          wl_seat_destroy(impl.seat);
        }
        impl.seat = nullptr;
        impl.seatName = 0;
      }
    }

    void registerInterface() {
      object
          .addVTable(
              sdbus::registerMethod("RequestClipboard")
                  .withInputParamNames("session_handle", "options")
                  .implementedAs([this](const sdbus::ObjectPath& sessionHandle, const PortalResults&) {
                    frontend.require("clipboard");
                    const std::string& path = sessionHandle;
                    if (!path.starts_with(kSessionPrefix) || requestedSessions.size() >= kRequestedLimit) {
                      throw failure("Invalid clipboard session handle");
                    }
                    requestedSessions.insert(path);
                  }),
              sdbus::registerMethod("SetSelection")
                  .withInputParamNames("session_handle", "options")
                  .implementedAs([this](const sdbus::ObjectPath& sessionHandle, const PortalResults& options) {
                    const std::string& path = sessionHandle;
                    requireEnabled(path);
                    if (!isAvailable()) {
                      throw failure("The compositor does not support clipboard control");
                    }
                    const auto mimeTypes =
                        option<std::vector<std::string>>(options, "mime_types").value_or(std::vector<std::string>{});
                    if (mimeTypes.empty()) {
                      if (ownerSession == path) {
                        destroyCurrentSource();
                        ext_data_control_device_v1_set_selection(device, nullptr);
                        wayland.flush();
                      }
                      return;
                    }
                    if (!ownerSession.empty()) {
                      closeTransfersForSession(ownerSession);
                    }
                    destroyCurrentSource();
                    currentSource = ext_data_control_manager_v1_create_data_source(manager);
                    if (currentSource == nullptr) {
                      throw failure("Failed to create clipboard data source");
                    }
                    static constexpr ext_data_control_source_v1_listener listener{
                        .send = onSourceSend,
                        .cancelled = onSourceCancelled,
                    };
                    ext_data_control_source_v1_add_listener(currentSource, &listener, this);
                    for (const auto& mime : mimeTypes) {
                      ext_data_control_source_v1_offer(currentSource, mime.c_str());
                    }
                    ownerSession = path;
                    ext_data_control_device_v1_set_selection(device, currentSource);
                    wayland.flush();
                  }),
              sdbus::registerMethod("SelectionWrite")
                  .withInputParamNames("session_handle", "serial")
                  .withOutputParamNames("fd")
                  .implementedAs([this](const sdbus::ObjectPath& sessionHandle, uint32_t serial) {
                    const std::string& path = sessionHandle;
                    requireEnabled(path);
                    const auto found = pendingTransfers.find(serial);
                    if (found == pendingTransfers.end() || found->second.sessionPath != path || found->second.fd < 0) {
                      throw failure("Invalid or already claimed clipboard transfer serial");
                    }
                    const int fd = std::exchange(found->second.fd, -1);
                    return sdbus::UnixFd{fd, sdbus::adopt_fd};
                  }),
              sdbus::registerMethod("SelectionWriteDone")
                  .withInputParamNames("session_handle", "serial", "success")
                  .implementedAs([this](const sdbus::ObjectPath& sessionHandle, uint32_t serial, bool) {
                    const std::string& path = sessionHandle;
                    requireEnabled(path);
                    const auto found = pendingTransfers.find(serial);
                    if (found != pendingTransfers.end() && found->second.sessionPath == path) {
                      closeTransfer(serial);
                    }
                  }),
              sdbus::registerMethod("SelectionRead")
                  .withInputParamNames("session_handle", "mime_type")
                  .withOutputParamNames("fd")
                  .implementedAs([this](const sdbus::ObjectPath& sessionHandle, const std::string& mimeType) {
                    const std::string& path = sessionHandle;
                    requireEnabled(path);
                    if (currentOffer == nullptr) {
                      throw failure("No clipboard selection is currently available");
                    }
                    std::array<int, 2> fds{-1, -1};
                    if (pipe2(fds.data(), O_CLOEXEC) != 0) {
                      throw failure("Failed to create pipe for clipboard transfer");
                    }
                    ext_data_control_offer_v1_receive(currentOffer, mimeType.c_str(), fds[1]);
                    ::close(fds[1]);
                    wayland.flush();
                    return sdbus::UnixFd{fds[0], sdbus::adopt_fd};
                  }),
              sdbus::registerSignal("SelectionOwnerChanged")
                  .withParameters<sdbus::ObjectPath, PortalResults>("session_handle", "options"),
              sdbus::registerSignal("SelectionTransfer")
                  .withParameters<sdbus::ObjectPath, std::string, uint32_t>("session_handle", "mime_type", "serial"),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{1U}; })
          )
          .forInterface(kInterface);
    }
  };

  ClipboardPortal::ClipboardPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland
  )
      : m_impl(std::make_unique<Impl>(loop, connection, object, wayland)) {}

  ClipboardPortal::~ClipboardPortal() = default;

  bool ClipboardPortal::isAvailable() const { return m_impl->isAvailable(); }

  bool ClipboardPortal::enableForSession(const std::string& sessionPath) {
    return m_impl->enableForSession(sessionPath);
  }

  void ClipboardPortal::closeSession(const std::string& sessionPath) { m_impl->closeSession(sessionPath); }

} // namespace xdpu

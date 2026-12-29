#include "wayland/data_control.h"

#include "wayland/wayland.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ext-data-control-v1-client-protocol.h>
#include <fcntl.h>
#include <map>
#include <print>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>

namespace xdpu {

  struct DataControl::Impl {
    WaylandContext& wayland;
    wl_registry* registry = nullptr;
    wl_seat* seat = nullptr;
    uint32_t seatName = 0;
    ext_data_control_manager_v1* manager = nullptr;
    uint32_t managerName = 0;
    ext_data_control_device_v1* device = nullptr;
    // Offers announced by data_offer, before selection or primary_selection names them.
    std::map<ext_data_control_offer_v1*, std::vector<std::string>> offers;
    ext_data_control_offer_v1* selection = nullptr;
    std::vector<std::string> mimeTypes;
    ext_data_control_source_v1* source = nullptr;
    SendHandler send;
    std::function<void()> changed;

    explicit Impl(WaylandContext& wayland) : wayland(wayland) {
      registry = wl_display_get_registry(wayland.display());
      static constexpr wl_registry_listener listener{.global = onGlobal, .global_remove = onGlobalRemove};
      wl_registry_add_listener(registry, &listener, this);
      wayland.roundtrip();
      createDevice();
    }

    ~Impl() {
      destroyDevice();
      if (manager != nullptr) {
        ext_data_control_manager_v1_destroy(manager);
      }
      if (seat != nullptr) {
        wl_seat_destroy(seat);
      }
      if (registry != nullptr) {
        wl_registry_destroy(registry);
      }
      wayland.flush();
    }

    void createDevice() {
      if (device != nullptr || manager == nullptr || seat == nullptr) {
        return;
      }
      device = ext_data_control_manager_v1_get_data_device(manager, seat);
      static constexpr ext_data_control_device_v1_listener listener{
          .data_offer = onDataOffer,
          .selection = onSelection,
          .finished = onFinished,
          .primary_selection = onPrimarySelection,
      };
      ext_data_control_device_v1_add_listener(device, &listener, this);
      wayland.flush();
    }

    void destroyDevice() {
      destroySource();
      for (auto& [offer, types] : offers) {
        (void)types;
        ext_data_control_offer_v1_destroy(offer);
      }
      offers.clear();
      const bool hadSelection = !mimeTypes.empty();
      dropSelection();
      if (device != nullptr) {
        ext_data_control_device_v1_destroy(device);
        device = nullptr;
      }
      if (hadSelection && changed) {
        changed();
      }
    }

    // Forgets the mirrored selection, not the owned source.
    void dropSelection() {
      if (selection != nullptr) {
        ext_data_control_offer_v1_destroy(selection);
        selection = nullptr;
      }
      mimeTypes.clear();
    }

    void destroySource() {
      if (source != nullptr) {
        ext_data_control_source_v1_destroy(source);
        source = nullptr;
      }
      send = nullptr;
    }

    static void onGlobal(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
      auto& impl = *static_cast<Impl*>(data);
      const std::string_view iface{interface};
      if (iface == ext_data_control_manager_v1_interface.name && impl.manager == nullptr) {
        impl.manager = static_cast<ext_data_control_manager_v1*>(
            wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, 1)
        );
        impl.managerName = name;
        impl.createDevice();
      } else if (iface == wl_seat_interface.name && impl.seat == nullptr) {
        impl.seat = static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, 1));
        impl.seatName = name;
        impl.createDevice();
      }
    }

    static void onGlobalRemove(void* data, wl_registry*, uint32_t name) {
      auto& impl = *static_cast<Impl*>(data);
      if (name == impl.managerName) {
        impl.destroyDevice();
        ext_data_control_manager_v1_destroy(impl.manager);
        impl.manager = nullptr;
        impl.managerName = 0;
      } else if (name == impl.seatName) {
        impl.destroyDevice();
        wl_seat_destroy(impl.seat);
        impl.seat = nullptr;
        impl.seatName = 0;
      }
    }

    static void onOffer(void* data, ext_data_control_offer_v1* offer, const char* mimeType) {
      auto& impl = *static_cast<Impl*>(data);
      const auto found = impl.offers.find(offer);
      if (found != impl.offers.end()
          && found->second.size() < kMimeTypeLimit
          && validMimeType(mimeType)
          && !std::ranges::contains(found->second, std::string_view{mimeType})) {
        found->second.emplace_back(mimeType);
      }
    }

    static void onDataOffer(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      static constexpr ext_data_control_offer_v1_listener listener{.offer = onOffer};
      ext_data_control_offer_v1_add_listener(offer, &listener, &impl);
      impl.offers.emplace(offer, std::vector<std::string>{});
    }

    static void onSelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      impl.dropSelection();
      if (offer != nullptr) {
        const auto found = impl.offers.find(offer);
        if (found != impl.offers.end()) {
          impl.mimeTypes = std::move(found->second);
          impl.offers.erase(found);
        }
        impl.selection = offer;
      }
      if (impl.changed) {
        impl.changed();
      }
    }

    static void onPrimarySelection(void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* offer) {
      auto& impl = *static_cast<Impl*>(data);
      if (offer == nullptr || offer == impl.selection) {
        return;
      }
      const auto found = impl.offers.find(offer);
      if (found != impl.offers.end()) {
        impl.offers.erase(found);
        ext_data_control_offer_v1_destroy(offer);
      }
    }

    static void onFinished(void* data, ext_data_control_device_v1*) {
      std::println(stderr, "clipboard: the compositor finished the data-control device");
      static_cast<Impl*>(data)->destroyDevice();
    }

    static void onSend(void* data, ext_data_control_source_v1* source, const char* mimeType, int32_t fd) {
      auto& impl = *static_cast<Impl*>(data);
      if (source != impl.source || !impl.send) {
        ::close(fd);
        return;
      }
      impl.send(mimeType, fd);
    }

    static void onCancelled(void* data, ext_data_control_source_v1* source) {
      auto& impl = *static_cast<Impl*>(data);
      // Replaced sources are destroyed at once, so only the current one can be cancelled.
      if (source == impl.source) {
        impl.destroySource();
      }
    }
  };

  DataControl::DataControl(WaylandContext& wayland) : m_impl(std::make_unique<Impl>(wayland)) {}

  DataControl::~DataControl() = default;

  bool DataControl::available() const { return m_impl->device != nullptr && m_impl->wayland.connected(); }

  const std::vector<std::string>& DataControl::mimeTypes() const { return m_impl->mimeTypes; }

  bool DataControl::owned() const { return m_impl->source != nullptr; }

  int DataControl::receive(const std::string& mimeType) {
    if (!available() || m_impl->selection == nullptr || !std::ranges::contains(m_impl->mimeTypes, mimeType)) {
      return -1;
    }
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) {
      std::println(stderr, "clipboard: pipe2 failed: {}", std::strerror(errno));
      return -1;
    }
    // libwayland duplicates the descriptor while marshalling, so the write end can close right away.
    ext_data_control_offer_v1_receive(m_impl->selection, mimeType.c_str(), fds[1]);
    m_impl->wayland.flush();
    ::close(fds[1]);
    return fds[0];
  }

  void DataControl::setSelection(std::span<const std::string> mimeTypes, SendHandler send) {
    if (!available()) {
      return;
    }
    auto* previous = std::exchange(m_impl->source, nullptr);
    m_impl->send = nullptr;
    if (!mimeTypes.empty()) {
      m_impl->source = ext_data_control_manager_v1_create_data_source(m_impl->manager);
      static constexpr ext_data_control_source_v1_listener listener{
          .send = Impl::onSend,
          .cancelled = Impl::onCancelled,
      };
      ext_data_control_source_v1_add_listener(m_impl->source, &listener, m_impl.get());
      for (const auto& mimeType : mimeTypes) {
        ext_data_control_source_v1_offer(m_impl->source, mimeType.c_str());
      }
      m_impl->send = std::move(send);
    }
    ext_data_control_device_v1_set_selection(m_impl->device, m_impl->source);
    // The compositor announces the new selection; until then a read must not return the replaced one.
    m_impl->dropSelection();
    // Destroying the current selection's source first would announce an empty clipboard in between.
    if (previous != nullptr) {
      ext_data_control_source_v1_destroy(previous);
    }
    m_impl->wayland.flush();
  }

  void DataControl::clearSelection() {
    if (!owned()) {
      return;
    }
    m_impl->dropSelection();
    m_impl->destroySource();
    m_impl->wayland.flush();
  }

  void DataControl::setChangedHandler(std::function<void()> changed) { m_impl->changed = std::move(changed); }

} // namespace xdpu

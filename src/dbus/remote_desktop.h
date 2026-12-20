#pragma once

#include <memory>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class ClipboardPortal;
  class Loop;
  class WaylandContext;

  // RemoteDesktop v2 portal backed by wlr-virtual-pointer-unstable-v1 and
  // virtual-keyboard-unstable-v1. Exposes both ConnectToEIS (libeis) and the
  // direct Notify* D-Bus methods.
  class RemoteDesktopPortal {
  public:
    RemoteDesktopPortal(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland,
        ClipboardPortal& clipboard
    );
    ~RemoteDesktopPortal();

    RemoteDesktopPortal(const RemoteDesktopPortal&) = delete;
    RemoteDesktopPortal& operator=(const RemoteDesktopPortal&) = delete;

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

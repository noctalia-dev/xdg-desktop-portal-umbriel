#pragma once

#include <memory>
#include <string>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class Loop;
  class WaylandContext;

  // Clipboard portal (org.freedesktop.impl.portal.Clipboard v1) backed by
  // ext-data-control-v1. Shared by RemoteDesktopPortal and InputCapturePortal
  // sessions that called RequestClipboard before Start.
  class ClipboardPortal {
  public:
    ClipboardPortal(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, WaylandContext& wayland);
    ~ClipboardPortal();

    ClipboardPortal(const ClipboardPortal&) = delete;
    ClipboardPortal& operator=(const ClipboardPortal&) = delete;

    bool isAvailable() const;
    bool enableForSession(const std::string& sessionPath);
    void closeSession(const std::string& sessionPath);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

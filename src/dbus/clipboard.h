#pragma once

#include <memory>
#include <string>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class DataControl;
  class Loop;

  // org.freedesktop.impl.portal.Clipboard for sessions of other portals. The owning portal reports the steps of each
  // session: add, endRequests, enable, announce, remove. It enables the clipboard only when the user approved it.
  // Access is not limited further here: the frontend decides when an enabled session may call SetSelection and
  // SelectionRead.
  class ClipboardPortal {
  public:
    ClipboardPortal(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DataControl& dataControl);
    ~ClipboardPortal();

    ClipboardPortal(const ClipboardPortal&) = delete;
    ClipboardPortal& operator=(const ClipboardPortal&) = delete;

    // Makes a created session known, so RequestClipboard accepts it.
    void add(const std::string& session);
    // Refuses RequestClipboard from here on and returns whether Start should ask for the clipboard. Call it when Start
    // begins, so the consent covers what was requested.
    [[nodiscard]] bool endRequests(const std::string& session);
    // Enables the clipboard for a started session that requested it. Call it only when the consent included it. Returns
    // whether the session has it.
    [[nodiscard]] bool enable(const std::string& session);
    // Sends an enabled session the current selection, as SelectionOwnerChanged does on a change. Call it once the
    // frontend has the Start response, so the session knows what was copied before it started.
    void announce(const std::string& session);
    // Forgets the session, ends its transfers and drops the selection it owns.
    void remove(const std::string& session);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

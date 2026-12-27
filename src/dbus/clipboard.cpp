#include "dbus/clipboard.h"

#include "dbus/frontend.h"
#include "dbus/request.h"
#include "loop/loop.h"
#include "wayland/data_control.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace xdpu {

  namespace {
    constexpr char kInterface[] = "org.freedesktop.impl.portal.Clipboard";
    constexpr size_t kTransferLimit = 64;
    constexpr size_t kMimeTypeLimit = 128;
    constexpr size_t kMimeTypeLength = 4096;
    // How long a session may take from SelectionTransfer to SelectionWriteDone before the reader gets EOF.
    constexpr int kTransferTimeoutMs = 30000;

    sdbus::Error failure(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.Failed"}, message};
    }

    bool validMimeType(std::string_view mimeType) {
      return !mimeType.empty() && mimeType.size() <= kMimeTypeLength && !mimeType.contains('\0');
    }
  } // namespace

  struct ClipboardPortal::Impl {
    struct Session {
      bool acceptsRequest = true;
      bool requested = false;
      bool enabled = false;
    };

    struct Transfer {
      std::string session;
      sdbus::UnixFd fd;
      int timer = 0;
    };

    Loop& loop;
    sdbus::IObject& object;
    DataControl& dataControl;
    Frontend frontend;
    std::map<std::string, Session> sessions;
    // The session whose SetSelection made the current source.
    std::string owner;
    std::map<uint32_t, Transfer> transfers;
    uint32_t nextSerial = 0;

    Impl(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DataControl& dataControl)
        : loop(loop), object(object), dataControl(dataControl), frontend(connection) {
      dataControl.setChangedHandler([this] { selectionChanged(); });
      registerInterface();
    }

    ~Impl() {
      dataControl.setChangedHandler(nullptr);
      for (auto& [serial, transfer] : transfers) {
        (void)serial;
        if (transfer.timer != 0) {
          loop.removeTimer(transfer.timer);
        }
      }
    }

    bool enabled(const std::string& session) const {
      const auto found = sessions.find(session);
      return found != sessions.end() && found->second.enabled;
    }

    void requireEnabled(const sdbus::ObjectPath& session) const {
      frontend.require("the clipboard");
      if (!enabled(session) || !dataControl.available()) {
        throw failure("Clipboard not enabled for this session");
      }
    }

    void endTransfer(uint32_t serial) {
      const auto found = transfers.find(serial);
      if (found == transfers.end()) {
        return;
      }
      if (found->second.timer != 0) {
        loop.removeTimer(found->second.timer);
      }
      transfers.erase(found);
    }

    void startTransfer(const std::string& session, const std::string& mimeType, int fd) {
      if (!enabled(session) || transfers.size() >= kTransferLimit) {
        ::close(fd);
        return;
      }
      do {
        ++nextSerial;
      } while (nextSerial == 0 || transfers.contains(nextSerial));
      const uint32_t serial = nextSerial;
      Transfer transfer{.session = session, .fd = sdbus::UnixFd{fd, sdbus::adopt_fd}};
      transfer.timer = loop.addTimer(kTransferTimeoutMs, [this, serial] {
        const auto found = transfers.find(serial);
        if (found != transfers.end()) {
          found->second.timer = 0;
          transfers.erase(found);
        }
      });
      transfers.emplace(serial, std::move(transfer));
      try {
        object.emitSignal("SelectionTransfer")
            .onInterface(kInterface)
            .withArguments(sdbus::ObjectPath{session}, mimeType, serial);
      } catch (const sdbus::Error&) {
        endTransfer(serial);
      }
    }

    void ownerChanged(const std::string& session) {
      const PortalResults options{
          {"mime_types", sdbus::Variant{dataControl.mimeTypes()}},
          {"session_is_owner", sdbus::Variant{!owner.empty() && owner == session}},
      };
      try {
        object.emitSignal("SelectionOwnerChanged")
            .onInterface(kInterface)
            .withArguments(sdbus::ObjectPath{session}, options);
      } catch (const sdbus::Error&) {
      }
    }

    void selectionChanged() {
      if (!dataControl.owned()) {
        owner.clear();
      }
      for (const auto& [path, session] : sessions) {
        if (session.enabled) {
          ownerChanged(path);
        }
      }
    }

    void setSelection(const sdbus::ObjectPath& session, const PortalResults& options) {
      requireEnabled(session);
      std::vector<std::string> mimeTypes;
      if (const auto found = options.find("mime_types"); found != options.end()) {
        if (!found->second.containsValueOfType<std::vector<std::string>>()) {
          throw failure("mime_types must be a string array");
        }
        mimeTypes = found->second.get<std::vector<std::string>>();
      }
      if (mimeTypes.size() > kMimeTypeLimit || !std::ranges::all_of(mimeTypes, validMimeType)) {
        throw failure("Invalid mime_types");
      }
      std::ranges::sort(mimeTypes);
      const auto [first, last] = std::ranges::unique(mimeTypes);
      mimeTypes.erase(first, last);
      owner = mimeTypes.empty() ? std::string{} : std::string{session};
      dataControl.setSelection(mimeTypes, [this, path = std::string{session}](const std::string& mimeType, int fd) {
        startTransfer(path, mimeType, fd);
      });
    }

    sdbus::UnixFd selectionWrite(const sdbus::ObjectPath& session, uint32_t serial) {
      requireEnabled(session);
      const auto found = transfers.find(serial);
      if (found == transfers.end() || found->second.session != session || !found->second.fd.isValid()) {
        throw failure("Unknown clipboard transfer");
      }
      // Hand the only copy over, so the reader sees EOF as soon as the session closes its end.
      return std::exchange(found->second.fd, sdbus::UnixFd{});
    }

    void selectionWriteDone(const sdbus::ObjectPath& session, uint32_t serial) {
      requireEnabled(session);
      const auto found = transfers.find(serial);
      if (found != transfers.end() && found->second.session == session) {
        endTransfer(serial);
      }
    }

    sdbus::UnixFd selectionRead(const sdbus::ObjectPath& session, const std::string& mimeType) {
      requireEnabled(session);
      if (!validMimeType(mimeType)) {
        throw failure("Invalid mime type");
      }
      const int fd = dataControl.receive(mimeType);
      if (fd < 0) {
        throw failure("The clipboard has no content of this mime type");
      }
      return sdbus::UnixFd{fd, sdbus::adopt_fd};
    }

    void registerInterface() {
      object
          .addVTable(
              sdbus::registerMethod("RequestClipboard")
                  .implementedAs([this](const sdbus::ObjectPath& session, const PortalResults&) {
                    frontend.require("the clipboard");
                    const auto found = sessions.find(session);
                    if (found == sessions.end() || !found->second.acceptsRequest || !dataControl.available()) {
                      throw failure("Clipboard is unavailable for this session");
                    }
                    found->second.requested = true;
                  })
                  .withInputParamNames("session_handle", "options"),
              sdbus::registerMethod("SetSelection")
                  .implementedAs([this](const sdbus::ObjectPath& session, const PortalResults& options) {
                    setSelection(session, options);
                  })
                  .withInputParamNames("session_handle", "options"),
              sdbus::registerMethod("SelectionWrite")
                  .implementedAs([this](const sdbus::ObjectPath& session, uint32_t serial) {
                    return selectionWrite(session, serial);
                  })
                  .withInputParamNames("session_handle", "serial")
                  .withOutputParamNames("fd"),
              sdbus::registerMethod("SelectionWriteDone")
                  .implementedAs([this](const sdbus::ObjectPath& session, uint32_t serial, bool) {
                    selectionWriteDone(session, serial);
                  })
                  .withInputParamNames("session_handle", "serial", "success"),
              sdbus::registerMethod("SelectionRead")
                  .implementedAs([this](const sdbus::ObjectPath& session, const std::string& mimeType) {
                    return selectionRead(session, mimeType);
                  })
                  .withInputParamNames("session_handle", "mime_type")
                  .withOutputParamNames("fd"),
              sdbus::registerSignal("SelectionOwnerChanged").withParameters<sdbus::ObjectPath, PortalResults>(),
              sdbus::registerSignal("SelectionTransfer").withParameters<sdbus::ObjectPath, std::string, uint32_t>(),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{1}; })
          )
          .forInterface(kInterface);
    }
  };

  ClipboardPortal::ClipboardPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DataControl& dataControl
  )
      : m_impl(std::make_unique<Impl>(loop, connection, object, dataControl)) {}

  ClipboardPortal::~ClipboardPortal() = default;

  void ClipboardPortal::add(const std::string& session) { m_impl->sessions.try_emplace(session); }

  void ClipboardPortal::endRequests(const std::string& session) {
    if (const auto found = m_impl->sessions.find(session); found != m_impl->sessions.end()) {
      found->second.acceptsRequest = false;
    }
  }

  bool ClipboardPortal::enable(const std::string& session) {
    const auto found = m_impl->sessions.find(session);
    if (found == m_impl->sessions.end() || !found->second.requested || !m_impl->dataControl.available()) {
      return false;
    }
    found->second.acceptsRequest = false;
    found->second.enabled = true;
    return true;
  }

  void ClipboardPortal::announce(const std::string& session) {
    if (m_impl->enabled(session) && !m_impl->dataControl.mimeTypes().empty()) {
      m_impl->ownerChanged(session);
    }
  }

  void ClipboardPortal::remove(const std::string& session) {
    if (m_impl->sessions.erase(session) == 0) {
      return;
    }
    std::vector<uint32_t> ended;
    for (const auto& [serial, transfer] : m_impl->transfers) {
      if (transfer.session == session) {
        ended.push_back(serial);
      }
    }
    for (const uint32_t serial : ended) {
      m_impl->endTransfer(serial);
    }
    if (m_impl->owner == session) {
      m_impl->owner.clear();
      m_impl->dataControl.clearSelection();
    }
  }

} // namespace xdpu

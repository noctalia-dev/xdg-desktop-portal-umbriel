#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xdpu {

  class WaylandContext;

  constexpr size_t kMimeTypeLimit = 128;
  // A longer string overflows libwayland's 4096-byte message limit, which closes the connection.
  constexpr size_t kMimeTypeLength = 4083;

  inline bool validMimeType(std::string_view mimeType) {
    return !mimeType.empty() && mimeType.size() <= kMimeTypeLength && !mimeType.contains('\0');
  }

  // The seat's regular clipboard through ext-data-control-v1. One instance serves every portal session: it
  // mirrors the current selection's MIME types and can own the selection with a source of its own.
  class DataControl {
  public:
    // Receives the write end of a transfer for one MIME type of the owned selection and takes ownership of fd.
    using SendHandler = std::function<void(const std::string& mimeType, int fd)>;

    explicit DataControl(WaylandContext& wayland);
    ~DataControl();

    DataControl(const DataControl&) = delete;
    DataControl& operator=(const DataControl&) = delete;

    bool available() const;
    // MIME types of the current selection; empty when the clipboard is empty, and after setSelection or clearSelection
    // until the compositor announces the result.
    const std::vector<std::string>& mimeTypes() const;
    // True from setSelection until another client replaces the selection or it is cleared.
    bool owned() const;

    // Starts reading the current selection as mimeType and returns the read end, or -1.
    [[nodiscard]] int receive(const std::string& mimeType);
    // Makes a new source offering mimeTypes the selection, or clears the selection when mimeTypes is empty.
    void setSelection(std::span<const std::string> mimeTypes, SendHandler send);
    // Drops the owned source, which empties the clipboard if it is still the selection.
    void clearSelection();
    // Called after every selection change, including one made by setSelection.
    void setChangedHandler(std::function<void()> changed);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

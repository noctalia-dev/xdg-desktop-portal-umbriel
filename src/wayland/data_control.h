#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace xdpu {

  class WaylandContext;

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
    // MIME types of the current selection; empty when the clipboard is empty.
    const std::vector<std::string>& mimeTypes() const;
    // True while the current selection is the source set through setSelection.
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

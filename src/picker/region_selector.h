#pragma once

#include "wayland/wayland_extension.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class WaylandConnection;
struct KeyboardEvent;
struct PointerEvent;
struct zwlr_layer_shell_v1;

namespace xdpu::picker {

  // A rectangle of one output, in that output's logical coordinates.
  struct OutputRegion {
    std::string output;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    bool operator==(const OutputRegion&) const = default;
  };

  // Binds zwlr_layer_shell_v1, which WaylandConnection does not bind itself.
  class LayerShell final : public WaylandExtension {
  public:
    explicit LayerShell(WaylandConnection& connection);
    ~LayerShell() override = default;

    void
    onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) override;
    void onGlobalRemove(std::uint32_t name) override;
    void releaseGlobals() override;

    zwlr_layer_shell_v1* shell() const noexcept { return m_shell; }

  private:
    zwlr_layer_shell_v1* m_shell = nullptr;
    std::uint32_t m_global = 0;
  };

  // Overlays on every output for drawing a rectangle on one of them, then moving or resizing it. The owner forwards
  // the connection's input and destroys the selector once finished() turns true.
  class RegionSelector {
  public:
    // Shows overlays on the named outputs only, starting from `initial` when it names one of them. Throws when no
    // overlay can be shown.
    RegionSelector(
        WaylandConnection& connection, const std::vector<std::string>& outputs,
        const std::optional<OutputRegion>& initial
    );
    ~RegionSelector();
    RegionSelector(const RegionSelector&) = delete;
    RegionSelector& operator=(const RegionSelector&) = delete;

    static bool available(WaylandConnection& connection);

    void pointer(const PointerEvent& event);
    void keyboard(const KeyboardEvent& event);

    bool finished() const noexcept;
    // The confirmed rectangle, or nullopt when the user backed out. Valid once finished.
    const std::optional<OutputRegion>& result() const noexcept;

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu::picker

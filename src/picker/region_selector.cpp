#include "picker/region_selector.h"

#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "cursor-shape-v1-client-protocol.h"
#include "render/core/color.h"
#include "ui/palette.h"
#include "wayland/wayland_connection.h"
#include "wayland/wayland_seat.h"

// The generated header names a parameter `namespace`, which is a C++ keyword.
#define namespace layer_namespace
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace

#include <algorithm>
#include <array>
#include <cairo.h>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <linux/input-event-codes.h>
#include <numbers>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>

namespace xdpu::picker {

  namespace {
    constexpr double kDimAlpha = 0.45;
    constexpr int kEdgeGrab = 8;
    constexpr double kHandleSize = 10.0;
    constexpr double kBorderWidth = 2.0;
    // A stray click keeps the current rectangle.
    constexpr int kDragThreshold = 4;
    constexpr std::uint32_t kDoubleClickMs = 400;
    constexpr double kFontSize = 13.0;
    constexpr double kPillPaddingH = 9.0;
    constexpr double kPillPaddingV = 5.0;
    constexpr double kLabelGap = 8.0;
    constexpr double kHintMargin = 32.0;

    constexpr std::uint8_t kEdgeLeft = 1U;
    constexpr std::uint8_t kEdgeRight = 2U;
    constexpr std::uint8_t kEdgeTop = 4U;
    constexpr std::uint8_t kEdgeBottom = 8U;

    // Edges are exclusive: the rectangle covers [left, right) by [top, bottom).
    struct Box {
      int left = 0;
      int top = 0;
      int right = 0;
      int bottom = 0;

      int width() const noexcept { return right - left; }
      int height() const noexcept { return bottom - top; }
      bool operator==(const Box&) const = default;
    };

    void setSource(cairo_t* cr, const Color& color, float alpha = 1.0F) {
      cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a * alpha);
    }

    void roundedRectangle(cairo_t* cr, double x, double y, double width, double height, double radius) {
      radius = std::min({radius, width / 2.0, height / 2.0});
      cairo_new_sub_path(cr);
      cairo_arc(cr, x + width - radius, y + radius, radius, -std::numbers::pi / 2.0, 0.0);
      cairo_arc(cr, x + width - radius, y + height - radius, radius, 0.0, std::numbers::pi / 2.0);
      cairo_arc(cr, x + radius, y + height - radius, radius, std::numbers::pi / 2.0, std::numbers::pi);
      cairo_arc(cr, x + radius, y + radius, radius, std::numbers::pi, 3.0 * std::numbers::pi / 2.0);
      cairo_close_path(cr);
    }

    struct PillSize {
      double width = 0.0;
      double height = 0.0;
    };

    PillSize measurePill(cairo_t* cr, const std::string& text) {
      cairo_text_extents_t extents{};
      cairo_text_extents(cr, text.c_str(), &extents);
      return {.width = extents.x_advance + 2.0 * kPillPaddingH, .height = kFontSize + 2.0 * kPillPaddingV};
    }

    void drawPill(cairo_t* cr, double x, double y, const std::string& text, const Color& fill, const Color& ink) {
      const PillSize size = measurePill(cr, text);
      roundedRectangle(cr, x, y, size.width, size.height, size.height / 2.0);
      setSource(cr, fill, 0.92F);
      cairo_fill(cr);
      cairo_font_extents_t font{};
      cairo_font_extents(cr, &font);
      cairo_move_to(cr, x + kPillPaddingH, y + size.height / 2.0 + (font.ascent - font.descent) / 2.0);
      setSource(cr, ink);
      cairo_show_text(cr, text.c_str());
    }

    std::uint32_t cursorForEdges(std::uint8_t edges) {
      switch (edges) {
      case kEdgeLeft:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
      case kEdgeRight:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
      case kEdgeTop:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
      case kEdgeBottom:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
      case kEdgeLeft | kEdgeTop:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
      case kEdgeRight | kEdgeTop:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
      case kEdgeLeft | kEdgeBottom:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
      case kEdgeRight | kEdgeBottom:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
      default:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
      }
    }
  } // namespace

  LayerShell::LayerShell(WaylandConnection& /*connection*/) {}

  void
  LayerShell::onGlobal(wl_registry* registry, std::uint32_t name, std::string_view interface, std::uint32_t version) {
    if (interface == zwlr_layer_shell_v1_interface.name && m_shell == nullptr) {
      m_shell = static_cast<zwlr_layer_shell_v1*>(
          wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, std::min(version, 4U))
      );
      m_global = name;
    }
  }

  void LayerShell::onGlobalRemove(std::uint32_t name) {
    if (name == m_global && m_shell != nullptr) {
      zwlr_layer_shell_v1_destroy(m_shell);
      m_shell = nullptr;
      m_global = 0;
    }
  }

  void LayerShell::releaseGlobals() {
    if (m_shell != nullptr) {
      zwlr_layer_shell_v1_destroy(m_shell);
      m_shell = nullptr;
    }
    m_global = 0;
  }

  struct RegionSelector::Impl {
    struct Overlay;

    struct ShmBuffer {
      Overlay* owner = nullptr;
      wl_buffer* buffer = nullptr;
      void* data = MAP_FAILED;
      std::size_t size = 0;
      int width = 0;
      int height = 0;
      bool busy = false;

      ShmBuffer() = default;
      ShmBuffer(const ShmBuffer&) = delete;
      ShmBuffer& operator=(const ShmBuffer&) = delete;
      ~ShmBuffer() {
        if (buffer != nullptr) {
          wl_buffer_destroy(buffer);
        }
        if (data != MAP_FAILED) {
          munmap(data, size);
        }
      }
    };

    struct Overlay {
      Impl* impl = nullptr;
      std::string name;
      int scale = 1;
      wl_surface* surface = nullptr;
      zwlr_layer_surface_v1* layer = nullptr;
      wl_callback* frame = nullptr;
      std::array<std::unique_ptr<ShmBuffer>, 2> buffers;
      int width = 0;
      int height = 0;
      bool configured = false;
      bool closed = false;
      bool dirty = true;

      Overlay() = default;
      Overlay(const Overlay&) = delete;
      Overlay& operator=(const Overlay&) = delete;
      ~Overlay() {
        if (frame != nullptr) {
          wl_callback_destroy(frame);
        }
        if (layer != nullptr) {
          zwlr_layer_surface_v1_destroy(layer);
        }
        if (surface != nullptr) {
          wl_surface_destroy(surface);
        }
      }
    };

    enum class DragMode : std::uint8_t { None, Create, Move, Resize };

    struct Drag {
      DragMode mode = DragMode::None;
      std::size_t overlay = 0;
      double startX = 0.0;
      double startY = 0.0;
      Box startBox;
      std::uint8_t edges = 0;
      bool started = false;
    };

    struct Hit {
      std::uint8_t edges = 0;
      bool inside = false;
    };

    explicit Impl(WaylandConnection& connection) : connection(connection) {}

    WaylandConnection& connection;
    std::vector<std::unique_ptr<Overlay>> overlays;
    std::optional<std::size_t> boxOverlay;
    Box box;
    Drag drag;
    std::optional<std::size_t> pointerOverlay;
    double pointerX = 0.0;
    double pointerY = 0.0;
    // Release time of a click inside the rectangle, for double clicks.
    std::optional<std::uint32_t> lastClick;
    bool finished = false;
    std::optional<OutputRegion> result;

    static const wl_buffer_listener kBufferListener;
    static const wl_callback_listener kFrameListener;
    static const zwlr_layer_surface_v1_listener kLayerListener;

    std::optional<std::size_t> overlayFor(wl_surface* surface) const {
      for (std::size_t index = 0; index < overlays.size(); ++index) {
        if (overlays[index]->surface == surface && !overlays[index]->closed) {
          return index;
        }
      }
      return std::nullopt;
    }

    void finish(std::optional<OutputRegion> value) {
      if (finished) {
        return;
      }
      finished = true;
      result = std::move(value);
    }

    void confirm() {
      if (!boxOverlay || box.width() <= 0 || box.height() <= 0) {
        return;
      }
      finish(
          OutputRegion{
              .output = overlays[*boxOverlay]->name,
              .x = box.left,
              .y = box.top,
              .width = box.width(),
              .height = box.height(),
          }
      );
    }

    Hit hitTest(std::size_t overlay, double x, double y) const {
      if (!boxOverlay || *boxOverlay != overlay) {
        return {};
      }
      // Edges grab up to a third of the rectangle inside, so a small one can still be moved.
      const auto edgesOnAxis = [](double pos, int low, int high, std::uint8_t lowEdge, std::uint8_t highEdge) {
        const double inner = std::min<double>(kEdgeGrab, (high - low) / 3.0);
        const bool nearLow = pos >= low - kEdgeGrab && pos <= low + inner;
        const bool nearHigh = pos >= high - inner && pos <= high + kEdgeGrab;
        if (nearLow && nearHigh) {
          return pos - low <= high - pos ? lowEdge : highEdge;
        }
        if (nearLow) {
          return lowEdge;
        }
        return nearHigh ? highEdge : std::uint8_t{0};
      };
      Hit hit;
      if (y >= box.top - kEdgeGrab && y <= box.bottom + kEdgeGrab) {
        hit.edges |= edgesOnAxis(x, box.left, box.right, kEdgeLeft, kEdgeRight);
      }
      if (x >= box.left - kEdgeGrab && x <= box.right + kEdgeGrab) {
        hit.edges |= edgesOnAxis(y, box.top, box.bottom, kEdgeTop, kEdgeBottom);
      }
      hit.inside = hit.edges == 0 && x >= box.left && x < box.right && y >= box.top && y < box.bottom;
      return hit;
    }

    void updateCursor() {
      if (!pointerOverlay) {
        return;
      }
      std::uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
      switch (drag.mode) {
      case DragMode::Create:
        break;
      case DragMode::Move:
        shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
        break;
      case DragMode::Resize:
        shape = cursorForEdges(drag.edges);
        break;
      case DragMode::None: {
        const Hit hit = hitTest(*pointerOverlay, pointerX, pointerY);
        if (hit.edges != 0) {
          shape = cursorForEdges(hit.edges);
        } else if (hit.inside) {
          shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE;
        }
        break;
      }
      }
      connection.setCursorShape(0, shape);
    }

    void press(std::size_t overlay, double x, double y, std::uint32_t time) {
      // Before its configure, an overlay has no size to clamp the rectangle to.
      if (!overlays[overlay]->configured) {
        return;
      }
      const Hit hit = hitTest(overlay, x, y);
      if (hit.inside && lastClick && time - *lastClick <= kDoubleClickMs) {
        confirm();
        return;
      }
      drag = Drag{.mode = DragMode::Create, .overlay = overlay, .startX = x, .startY = y, .startBox = box};
      if (hit.edges != 0) {
        drag.mode = DragMode::Resize;
        drag.edges = hit.edges;
      } else if (hit.inside) {
        drag.mode = DragMode::Move;
      }
      updateCursor();
    }

    void motion(double x, double y) {
      if (drag.mode == DragMode::None || drag.overlay >= overlays.size()) {
        return;
      }
      const Overlay& overlay = *overlays[drag.overlay];
      const int dx = static_cast<int>(std::lround(x - drag.startX));
      const int dy = static_cast<int>(std::lround(y - drag.startY));
      const auto clampX = [&](double value) {
        return std::clamp(static_cast<int>(std::lround(value)), 0, overlay.width);
      };
      const auto clampY = [&](double value) {
        return std::clamp(static_cast<int>(std::lround(value)), 0, overlay.height);
      };
      Box next = box;
      switch (drag.mode) {
      case DragMode::Create: {
        if (!drag.started && std::max(std::abs(dx), std::abs(dy)) < kDragThreshold) {
          return;
        }
        drag.started = true;
        const int x0 = clampX(drag.startX);
        const int y0 = clampY(drag.startY);
        const int x1 = clampX(x);
        const int y1 = clampY(y);
        next = {
            .left = std::min(x0, x1),
            .top = std::min(y0, y1),
            .right = std::max({x0, x1, std::min(x0, x1) + 1}),
            .bottom = std::max({y0, y1, std::min(y0, y1) + 1}),
        };
        break;
      }
      case DragMode::Move: {
        const Box& from = drag.startBox;
        const int left = std::clamp(from.left + dx, 0, std::max(0, overlay.width - from.width()));
        const int top = std::clamp(from.top + dy, 0, std::max(0, overlay.height - from.height()));
        next = {.left = left, .top = top, .right = left + from.width(), .bottom = top + from.height()};
        break;
      }
      case DragMode::Resize: {
        const Box& from = drag.startBox;
        int left = (drag.edges & kEdgeLeft) != 0 ? clampX(from.left + dx) : from.left;
        int right = (drag.edges & kEdgeRight) != 0 ? clampX(from.right + dx) : from.right;
        int top = (drag.edges & kEdgeTop) != 0 ? clampY(from.top + dy) : from.top;
        int bottom = (drag.edges & kEdgeBottom) != 0 ? clampY(from.bottom + dy) : from.bottom;
        if (left > right) {
          std::swap(left, right);
        }
        if (top > bottom) {
          std::swap(top, bottom);
        }
        next = {
            .left = left,
            .top = top,
            .right = std::max(right, left + 1),
            .bottom = std::max(bottom, top + 1),
        };
        break;
      }
      case DragMode::None:
        return;
      }
      setBox(drag.overlay, next);
    }

    void release(std::uint32_t time) {
      const Drag ended = drag;
      drag = {};
      lastClick.reset();
      if (ended.mode == DragMode::Move && box == ended.startBox) {
        lastClick = time;
      }
      updateCursor();
    }

    void setBox(std::size_t overlay, Box next) {
      const int width = std::max(1, overlays[overlay]->width);
      const int height = std::max(1, overlays[overlay]->height);
      next.left = std::clamp(next.left, 0, width - 1);
      next.top = std::clamp(next.top, 0, height - 1);
      next.right = std::clamp(next.right, next.left + 1, width);
      next.bottom = std::clamp(next.bottom, next.top + 1, height);
      const std::optional<std::size_t> previous = boxOverlay;
      if (previous == overlay && box == next) {
        return;
      }
      boxOverlay = overlay;
      box = next;
      if (previous && *previous != overlay) {
        redraw(*overlays[*previous]);
      }
      redraw(*overlays[overlay]);
    }

    void nudge(int dx, int dy) {
      if (!boxOverlay || !overlays[*boxOverlay]->configured) {
        return;
      }
      const Overlay& overlay = *overlays[*boxOverlay];
      const int left = std::clamp(box.left + dx, 0, std::max(0, overlay.width - box.width()));
      const int top = std::clamp(box.top + dy, 0, std::max(0, overlay.height - box.height()));
      setBox(*boxOverlay, {.left = left, .top = top, .right = left + box.width(), .bottom = top + box.height()});
    }

    void redraw(Overlay& overlay) {
      overlay.dirty = true;
      if (!overlay.configured || overlay.closed || overlay.frame != nullptr) {
        return;
      }
      ShmBuffer* buffer = freeBuffer(overlay);
      if (buffer == nullptr) {
        // A release brings the overlay back here.
        return;
      }
      overlay.dirty = false;
      paint(overlay, *buffer);

      wl_surface_set_buffer_scale(overlay.surface, overlay.scale);
      wl_surface_attach(overlay.surface, buffer->buffer, 0, 0);
      wl_surface_damage_buffer(
          overlay.surface, 0, 0, std::numeric_limits<std::int32_t>::max(), std::numeric_limits<std::int32_t>::max()
      );
      overlay.frame = wl_surface_frame(overlay.surface);
      wl_callback_add_listener(overlay.frame, &kFrameListener, &overlay);
      wl_surface_commit(overlay.surface);
      buffer->busy = true;
    }

    ShmBuffer* freeBuffer(Overlay& overlay) {
      const int width = overlay.width * overlay.scale;
      const int height = overlay.height * overlay.scale;
      for (auto& slot : overlay.buffers) {
        if (slot && slot->busy) {
          continue;
        }
        if (!slot || slot->width != width || slot->height != height) {
          slot = createBuffer(overlay, width, height);
        }
        if (slot) {
          return slot.get();
        }
      }
      return nullptr;
    }

    std::unique_ptr<ShmBuffer> createBuffer(Overlay& overlay, int width, int height) const {
      if (width <= 0 || height <= 0) {
        return nullptr;
      }
      const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, width);
      auto buffer = std::make_unique<ShmBuffer>();
      buffer->owner = &overlay;
      buffer->width = width;
      buffer->height = height;
      buffer->size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
      const int fd = memfd_create("umbriel-share-region", MFD_CLOEXEC);
      if (fd < 0) {
        return nullptr;
      }
      if (ftruncate(fd, static_cast<off_t>(buffer->size)) < 0) {
        close(fd);
        return nullptr;
      }
      buffer->data = mmap(nullptr, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (buffer->data == MAP_FAILED) {
        close(fd);
        return nullptr;
      }
      wl_shm_pool* pool = wl_shm_create_pool(connection.shm(), fd, static_cast<std::int32_t>(buffer->size));
      buffer->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
      wl_shm_pool_destroy(pool);
      close(fd);
      wl_buffer_add_listener(buffer->buffer, &kBufferListener, buffer.get());
      return buffer;
    }

    void paint(const Overlay& overlay, ShmBuffer& buffer) const {
      const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, buffer.width);
      cairo_surface_t* target = cairo_image_surface_create_for_data(
          static_cast<unsigned char*>(buffer.data), CAIRO_FORMAT_ARGB32, buffer.width, buffer.height, stride
      );
      cairo_t* cr = cairo_create(target);
      cairo_scale(cr, overlay.scale, overlay.scale);
      cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
      cairo_set_font_size(cr, kFontSize);

      const Color& primary = colorForRole(ColorRole::Primary);
      const Color& onPrimary = colorForRole(ColorRole::OnPrimary);
      const Color& surface = colorForRole(ColorRole::Surface);
      const Color& onSurface = colorForRole(ColorRole::OnSurface);

      cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
      cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, kDimAlpha);
      cairo_paint(cr);

      const bool hasBox = boxOverlay && overlays[*boxOverlay].get() == &overlay;
      if (hasBox) {
        const double left = box.left;
        const double top = box.top;
        const double width = box.width();
        const double height = box.height();
        cairo_rectangle(cr, left, top, width, height);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
        cairo_fill(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

        // The border sits just outside the rectangle, so it never covers what is shared.
        cairo_set_line_width(cr, kBorderWidth);
        cairo_rectangle(
            cr, left - kBorderWidth / 2.0, top - kBorderWidth / 2.0, width + kBorderWidth, height + kBorderWidth
        );
        setSource(cr, primary);
        cairo_stroke(cr);

        std::vector<std::pair<double, double>> handles{
            {left, top},
            {left + width, top},
            {left, top + height},
            {left + width, top + height},
        };
        if (width >= 3.0 * kHandleSize) {
          handles.emplace_back(left + width / 2.0, top);
          handles.emplace_back(left + width / 2.0, top + height);
        }
        if (height >= 3.0 * kHandleSize) {
          handles.emplace_back(left, top + height / 2.0);
          handles.emplace_back(left + width, top + height / 2.0);
        }
        cairo_set_line_width(cr, 1.0);
        for (const auto& [cx, cy] : handles) {
          cairo_rectangle(cr, cx - kHandleSize / 2.0, cy - kHandleSize / 2.0, kHandleSize, kHandleSize);
          setSource(cr, primary);
          cairo_fill_preserve(cr);
          setSource(cr, onPrimary);
          cairo_stroke(cr);
        }

        const std::string size = std::format("{} × {}", box.width(), box.height());
        const PillSize pill = measurePill(cr, size);
        double labelX = std::clamp(left, 0.0, std::max(0.0, overlay.width - pill.width));
        double labelY = top + height + kLabelGap;
        if (labelY + pill.height > overlay.height) {
          labelY = top - kLabelGap - pill.height;
        }
        if (labelY < 0.0) {
          labelX = left + kLabelGap;
          labelY = top + kLabelGap;
        }
        drawPill(cr, labelX, labelY, size, surface, onSurface);
      }
      cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

      const std::string hint = boxOverlay ? "Drag inside to move · Drag an edge or corner to resize · Enter or "
                                            "double-click to use this area · Esc to go back"
                                          : "Drag to select an area · Esc to go back";
      const PillSize hintSize = measurePill(cr, hint);
      double hintY = overlay.height - kHintMargin - hintSize.height;
      // Keep the hint off the rectangle when it reaches the bottom of the screen.
      if (hasBox && box.bottom > hintY - kLabelGap && box.top > kHintMargin + hintSize.height + kLabelGap) {
        hintY = kHintMargin;
      }
      drawPill(cr, (overlay.width - hintSize.width) / 2.0, hintY, hint, surface, onSurface);

      cairo_destroy(cr);
      cairo_surface_flush(target);
      cairo_surface_destroy(target);
    }

    void configure(Overlay& overlay, std::uint32_t serial, std::uint32_t width, std::uint32_t height) {
      zwlr_layer_surface_v1_ack_configure(overlay.layer, serial);
      overlay.width = static_cast<int>(width);
      overlay.height = static_cast<int>(height);
      overlay.configured = width > 0 && height > 0;
      redraw(overlay);
    }

    void closed(Overlay& overlay) {
      overlay.closed = true;
      const auto index = static_cast<std::size_t>(
          std::ranges::find_if(overlays, [&](const auto& item) { return item.get() == &overlay; }) - overlays.begin()
      );
      if (boxOverlay == index) {
        boxOverlay.reset();
      }
      if (drag.overlay == index) {
        drag = {};
      }
      if (std::ranges::all_of(overlays, [](const auto& item) { return item->closed; })) {
        finish(std::nullopt);
      }
    }
  };

  const wl_buffer_listener RegionSelector::Impl::kBufferListener = {
      .release = [](void* data, wl_buffer* /*buffer*/) {
        auto* buffer = static_cast<ShmBuffer*>(data);
        buffer->busy = false;
        if (buffer->owner->dirty) {
          buffer->owner->impl->redraw(*buffer->owner);
        }
      },
  };

  const wl_callback_listener RegionSelector::Impl::kFrameListener = {
      .done = [](void* data, wl_callback* callback, std::uint32_t /*time*/) {
        auto* overlay = static_cast<Overlay*>(data);
        wl_callback_destroy(callback);
        overlay->frame = nullptr;
        if (overlay->dirty) {
          overlay->impl->redraw(*overlay);
        }
      },
  };

  const zwlr_layer_surface_v1_listener RegionSelector::Impl::kLayerListener = {
      .configure =
          [](void* data, zwlr_layer_surface_v1* /*layer*/, std::uint32_t serial, std::uint32_t width,
             std::uint32_t height) {
            auto* overlay = static_cast<Overlay*>(data);
            overlay->impl->configure(*overlay, serial, width, height);
          },
      .closed =
          [](void* data, zwlr_layer_surface_v1* /*layer*/) {
            auto* overlay = static_cast<Overlay*>(data);
            overlay->impl->closed(*overlay);
          },
  };

  bool RegionSelector::available(WaylandConnection& connection) {
    return connection.extension<LayerShell>().shell() != nullptr
        && connection.compositor() != nullptr
        && connection.shm() != nullptr;
  }

  RegionSelector::RegionSelector(
      WaylandConnection& connection, const std::vector<std::string>& outputs, const std::optional<OutputRegion>& initial
  )
      : m_impl(std::make_unique<Impl>(connection)) {
    if (!available(connection)) {
      throw std::runtime_error("region selection needs zwlr_layer_shell_v1 and wl_shm");
    }
    zwlr_layer_shell_v1* shell = connection.extension<LayerShell>().shell();
    for (const WaylandOutput& output : connection.outputs()) {
      if (output.output == nullptr
          || !output.hasUsableGeometry()
          || output.connectorName.empty()
          || !std::ranges::contains(outputs, output.connectorName)) {
        continue;
      }
      auto overlay = std::make_unique<Impl::Overlay>();
      overlay->impl = m_impl.get();
      overlay->name = output.connectorName;
      overlay->scale = std::max(1, output.scale);
      overlay->surface = wl_compositor_create_surface(connection.compositor());
      overlay->layer = zwlr_layer_shell_v1_get_layer_surface(
          shell, overlay->surface, output.output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "umbriel-share-region"
      );
      zwlr_layer_surface_v1_set_anchor(
          overlay->layer,
          ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
              | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
              | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
              | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT
      );
      zwlr_layer_surface_v1_set_exclusive_zone(overlay->layer, -1);
      zwlr_layer_surface_v1_set_keyboard_interactivity(
          overlay->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
      );
      zwlr_layer_surface_v1_add_listener(overlay->layer, &Impl::kLayerListener, overlay.get());
      wl_surface_commit(overlay->surface);

      if (initial && initial->output == output.connectorName) {
        const int width = output.effectiveLogicalWidth();
        const int height = output.effectiveLogicalHeight();
        const int left = std::clamp(initial->x, 0, width - 1);
        const int top = std::clamp(initial->y, 0, height - 1);
        m_impl->boxOverlay = m_impl->overlays.size();
        m_impl->box = {
            .left = left,
            .top = top,
            .right = std::clamp(initial->x + initial->width, left + 1, width),
            .bottom = std::clamp(initial->y + initial->height, top + 1, height),
        };
      }
      m_impl->overlays.push_back(std::move(overlay));
    }
    if (m_impl->overlays.empty()) {
      throw std::runtime_error("no output to select a region on");
    }
    wl_display_flush(connection.display());
  }

  RegionSelector::~RegionSelector() {
    m_impl->overlays.clear();
    wl_display_flush(m_impl->connection.display());
  }

  void RegionSelector::pointer(const PointerEvent& event) {
    Impl& impl = *m_impl;
    if (impl.finished) {
      return;
    }
    const std::optional<std::size_t> overlay = impl.overlayFor(event.surface);
    switch (event.type) {
    case PointerEvent::Type::Enter:
      impl.pointerOverlay = overlay;
      impl.pointerX = event.sx;
      impl.pointerY = event.sy;
      impl.updateCursor();
      break;
    case PointerEvent::Type::Leave:
      if (impl.pointerOverlay == overlay) {
        impl.pointerOverlay.reset();
      }
      break;
    case PointerEvent::Type::Motion:
      // While a button is held, the pressed overlay keeps the pointer even past its output's edge.
      if (overlay) {
        impl.pointerOverlay = overlay;
      }
      impl.pointerX = event.sx;
      impl.pointerY = event.sy;
      impl.motion(event.sx, event.sy);
      if (impl.drag.mode == Impl::DragMode::None) {
        impl.updateCursor();
      }
      break;
    case PointerEvent::Type::Button:
      if (event.button != BTN_LEFT) {
        break;
      }
      if (event.pressed && overlay) {
        impl.press(*overlay, event.sx, event.sy, event.time);
      } else if (!event.pressed && impl.drag.mode != Impl::DragMode::None) {
        impl.release(event.time);
      }
      break;
    case PointerEvent::Type::Axis:
      break;
    }
    wl_display_flush(impl.connection.display());
  }

  void RegionSelector::keyboard(const KeyboardEvent& event) {
    Impl& impl = *m_impl;
    if (impl.finished || !event.pressed || event.preedit) {
      return;
    }
    if (KeySymbol::isEscape(event.sym) && !event.repeat) {
      impl.finish(std::nullopt);
      return;
    }
    if (KeySymbol::isEnter(event.sym) && !event.repeat) {
      impl.confirm();
      return;
    }
    const int step = (event.modifiers & KeyMod::Shift) != 0 ? 10 : 1;
    if (KeySymbol::isLeft(event.sym)) {
      impl.nudge(-step, 0);
    } else if (KeySymbol::isRight(event.sym)) {
      impl.nudge(step, 0);
    } else if (KeySymbol::isUp(event.sym)) {
      impl.nudge(0, -step);
    } else if (KeySymbol::isDown(event.sym)) {
      impl.nudge(0, step);
    }
    wl_display_flush(impl.connection.display());
  }

  bool RegionSelector::finished() const noexcept { return m_impl->finished; }

  const std::optional<OutputRegion>& RegionSelector::result() const noexcept { return m_impl->result; }

} // namespace xdpu::picker

#pragma once

#include "wayland/capture_transform.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

struct wl_buffer;
struct wl_display;
struct wl_output;
struct ext_image_capture_source_v1;
struct ext_image_copy_capture_session_v1;
struct ext_image_copy_capture_frame_v1;

struct ext_image_copy_capture_cursor_session_v1;
namespace xdpu {

  class Loop;

  struct OutputInfo {
    std::string name;
    std::string description;
    // Current mode size in buffer pixels, and the wl_output.geometry position
    // (wlroots compositors always report 0,0).
    int32_t width = 0;
    int32_t height = 0;
    int32_t x = 0;
    int32_t y = 0;
    // Layout position and size in logical coordinates, from xdg-output; zero
    // until the compositor reports them.
    int32_t logicalX = 0;
    int32_t logicalY = 0;
    int32_t logicalWidth = 0;
    int32_t logicalHeight = 0;
  };

  // A rectangle in an output's logical coordinates, with its origin at the output's top-left corner.
  struct CaptureRegion {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
  };

  struct ToplevelInfo {
    std::string identifier;
    std::string appId;
    std::string title;
  };

  struct CaptureBuffer {
    struct wl_buffer* wlBuffer = nullptr;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t transform = 0;
    void* data = nullptr;
    size_t size = 0;
  };

  struct DmabufPlane {
    int fd = -1;
    uint32_t stride = 0;
    uint32_t offset = 0;
  };

  struct CaptureConstraints {
    uint32_t bufferWidth = 0;
    uint32_t bufferHeight = 0;
    uint32_t transform = 0;           // wl_output.transform of the raw capture buffer
    std::vector<uint32_t> shmFormats; // DRM fourcc, converted from wl_shm.format on receipt
    dev_t dmabufDevice = 0;

    struct DmabufFormat {
      uint32_t format = 0;
      uint64_t modifier = 0;

      bool operator==(const DmabufFormat&) const = default;
    };

    std::vector<DmabufFormat> dmabufFormats;

    bool operator==(const CaptureConstraints&) const = default;
  };

  enum class ChooserPurpose { ScreenCast, Screenshot };

  enum class CaptureCursorMode {
    Hidden,
    Embedded,
    Metadata,
  };

  struct CursorMetadata {
    bool visible = false;
    int32_t x = 0;
    int32_t y = 0;
    int32_t hotspotX = 0;
    int32_t hotspotY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
    std::vector<uint8_t> pixels;
  };

  using ConstraintsCallback = std::function<void(const CaptureConstraints&)>;
  using FrameReadyCallback =
      std::function<void(CaptureBuffer& buf, uint64_t presentationTimeSec, uint32_t presentationTimeNsec)>;
  enum class CaptureFailureReason {
    Retry,
    ConstraintsChanged,
    Stopped,
  };

  using FrameFailedCallback = std::function<void(CaptureFailureReason reason)>;
  using CaptureStoppedCallback = std::function<void()>;

  class WaylandContext {
  public:
    explicit WaylandContext(Loop& loop);
    ~WaylandContext();

    WaylandContext(const WaylandContext&) = delete;
    WaylandContext& operator=(const WaylandContext&) = delete;

    wl_display* display() const;
    bool connected() const;
    const std::vector<OutputInfo>& outputs() const;
    const std::vector<ToplevelInfo>& toplevels() const;
    // Compositor-reported focused output, marked `"focused": true` in the chooser request.
    void setFocusedOutput(std::optional<std::string> name);

    std::string buildChooserJson(
        uint32_t sourceTypes, bool multiple, ChooserPurpose purpose,
        const std::vector<std::string>& defaultMonitors = {}
    ) const;

    struct Impl;
    struct CursorCapture;
    struct CaptureSession {
      CaptureSession(
          Impl& impl, ext_image_capture_source_v1* source, ext_image_copy_capture_session_v1* session,
          ConstraintsCallback constraintsCb
      );
      ~CaptureSession();

      bool hasCursorMetadata() const;
      const CursorMetadata* cursorMetadata() const;

      Impl& impl;
      std::shared_ptr<char> frameLifetime = std::make_shared<char>();
      uint64_t transformRevision = 0;
      ext_image_capture_source_v1* source = nullptr;
      struct wl_output* output = nullptr; // observed only while registered with impl
      ext_image_copy_capture_session_v1* session = nullptr;
      std::unique_ptr<CursorCapture> cursor;
      CaptureConstraints constraints;
      CaptureConstraints pendingConstraints;
      ConstraintsCallback constraintsCb;
      CaptureStoppedCallback stoppedCb;
      bool stopped = false;
    };
    [[nodiscard]] std::unique_ptr<CaptureSession>
    createOutputCapture(const std::string& outputName, CaptureCursorMode cursorMode, ConstraintsCallback constraintsCb);
    // Captures one rectangle of an output through umbriel-output-region-capture-v1.
    [[nodiscard]] std::unique_ptr<CaptureSession> createOutputRegionCapture(
        const std::string& outputName, const CaptureRegion& region, CaptureCursorMode cursorMode,
        ConstraintsCallback constraintsCb
    );
    [[nodiscard]] std::unique_ptr<CaptureSession> createToplevelCapture(
        const std::string& identifier, CaptureCursorMode cursorMode, ConstraintsCallback constraintsCb
    );
    struct CaptureFrame {
      ext_image_copy_capture_frame_v1* frame = nullptr;
      CaptureBuffer buffer;
      CaptureSession* owner = nullptr;
      std::weak_ptr<char> ownerLifetime;
      uint64_t transformRevision = 0;
      FrameReadyCallback onReady;
      FrameFailedCallback onFailed;
      uint64_t presentationSec = 0;
      uint32_t presentationNsec = 0;

      CaptureFrame() = default;
      ~CaptureFrame();
      CaptureFrame(const CaptureFrame&) = delete;
      CaptureFrame& operator=(const CaptureFrame&) = delete;
    };

    // Returns an owning frame handle.  Destroy it to cancel a pending capture.
    // Callbacks fire at most once; after that the frame proxy is already destroyed.
    // damageBuffer forces a full-buffer copy; false waits for new content.
    [[nodiscard]] std::unique_ptr<CaptureFrame> captureFrame(
        CaptureSession& session, struct wl_buffer* buffer, bool damageBuffer, FrameReadyCallback onReady,
        FrameFailedCallback onFailed
    );
    void requestCursorFrame(CaptureSession& session);

    struct ScreenshotResult {
      std::vector<uint8_t> pixels;
      uint32_t width = 0;
      uint32_t height = 0;
      uint32_t stride = 0;
      uint32_t format = 0;
      uint32_t transform = 0; // wl_output.transform of the captured content
    };

    struct wl_buffer* createDmabufBuffer(
        uint32_t width, uint32_t height, uint32_t format, uint64_t modifier, const std::vector<DmabufPlane>& planes
    );
    // `format` is a DRM fourcc; the wl_shm.format value is derived internally.
    struct wl_buffer*
    createShmBuffer(uint32_t width, uint32_t height, uint32_t format, uint32_t stride, int fd, size_t size);

    void roundtrip();
    void flush();

    static WaylandContext* defaultContext();
    static uint32_t preferredShmFormat(const std::vector<uint32_t>& formats);

  private:
    std::unique_ptr<Impl> m_impl;
  };

  std::string buildChooserRequestJson(
      const std::vector<OutputInfo>& outputs, const std::vector<ToplevelInfo>& toplevels,
      const std::optional<std::string>& focusedOutput, const std::vector<std::string>& defaultMonitors,
      uint32_t sourceTypes, bool multiple, ChooserPurpose purpose, bool regionSupported
  );

} // namespace xdpu

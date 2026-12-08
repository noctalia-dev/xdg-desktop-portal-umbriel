#pragma once

#include "dbus/request.h"
#include "wayland/wayland.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace xdpu {

  class Loop;
  class PipeWireStream;

  enum class RestoreDataVersion : uint32_t {
    // Windows stored as app_id, which names an application that may have multiple windows.
    AppIdOnly = 1,
    // Windows stored with the ext-foreign-toplevel identifier.
    Identifier = 2,
  };

  inline constexpr RestoreDataVersion kRestoreDataVersion = RestoreDataVersion::Identifier;

  constexpr std::optional<RestoreDataVersion> restoreDataVersionFromWire(uint32_t wire) {
    switch (static_cast<RestoreDataVersion>(wire)) {
    case RestoreDataVersion::AppIdOnly:
    case RestoreDataVersion::Identifier:
      return static_cast<RestoreDataVersion>(wire);
    }
    return std::nullopt;
  }

  class Session {
  public:
    enum class DynamicMode : uint8_t {
      Static,
      Manual,
      FollowWindow,
      FollowOutput,
    };

    enum class SourceKind : uint32_t {
      Monitor = 1,
      Window = 2,
    };

    struct Selection {
      SourceKind kind = SourceKind::Monitor;
      std::string output;
      std::string identifier;
      std::string appId;
      std::string title;
      int32_t x = 0;
      int32_t y = 0;
      int32_t width = 0;
      int32_t height = 0;
      // A monitor selection limited to this rectangle of its output. x, y, width, and height above then give
      // the rectangle in layout coordinates.
      std::optional<CaptureRegion> region;
    };

    struct StreamResult {
      uint32_t nodeId = 0;
      uint32_t sourceType = 1;
      int32_t x = 0;
      int32_t y = 0;
      int32_t width = 0;
      int32_t height = 0;
      std::string mappingId;
    };

    using ClosedHandler = std::function<void()>;

    Session(
        sdbus::IConnection& connection, const Frontend& frontend, std::string path, std::string appId,
        ClosedHandler closedHandler
    );
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    const std::string& path() const;
    const std::string& appId() const;
    bool closed() const;

    void setSelectionOptions(
        uint32_t sourceTypes, bool multiple, uint32_t cursorMode, uint32_t persistMode,
        std::vector<Selection> restoreSelections, bool restoreDynamic
    );
    uint32_t sourceTypes() const;
    bool multiple() const;
    uint32_t cursorMode() const;
    uint32_t persistMode() const;
    const std::vector<Selection>& restoreSelections() const;
    bool restoreDynamic() const;

    void setSelections(std::vector<Selection> selections);
    const std::vector<Selection>& selections() const;

    [[nodiscard]] bool addStream(
        Loop& loop, WaylandContext& wayland, std::unique_ptr<WaylandContext::CaptureSession> capture,
        std::unique_ptr<PipeWireStream> stream, const CaptureConstraints& constraints, const Selection& selection,
        CaptureCursorMode cursorMode, uint32_t maxFps, DynamicMode dynamicMode, ClosedHandler backendClosedHandler
    );
    std::vector<StreamResult> streamResults() const;
    bool streamsReady() const;
    bool streamsFailed() const;
    void setDynamicTarget(const std::optional<Selection>& target);
    void setDynamicMode(DynamicMode mode);
    void setFollowTarget(DynamicMode mode, const std::optional<Selection>& target);
    bool hasDynamicStreams() const;
    std::optional<DynamicMode> dynamicMode() const;

    sdbus::Variant restoreDataVariant(const std::string& token) const;

    void clearStreams();
    void close();
    void closeByBackend();

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

#pragma once

#include "config/config.h"
#include "dbus/session.h"
#include "wayland/wayland.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class Loop;
  class PipeWireContext;
  struct ScreenCastCommand;

  std::optional<Session::Selection> resolveAutoMonitorSelection(
      const Config::Screencast& config, const std::vector<OutputInfo>& outputs, uint32_t sourceTypes
  );

  class ScreenCastPortal {
  public:
    ScreenCastPortal(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, const Config& config,
        WaylandContext& wayland, PipeWireContext& pipewire
    );
    ~ScreenCastPortal();

    ScreenCastPortal(const ScreenCastPortal&) = delete;
    ScreenCastPortal& operator=(const ScreenCastPortal&) = delete;
    ScreenCastPortal(ScreenCastPortal&&) = delete;
    ScreenCastPortal& operator=(ScreenCastPortal&&) = delete;

    void onConfigChanged(const Config& oldCfg, const Config& newCfg);
    void onScreenCastCommand(const ScreenCastCommand& command);
    void onFocusedWindowChanged(const std::optional<std::string>& identifier);
    void onFocusedOutputChanged(const std::optional<std::string>& output);
    void setActiveChangedHandler(std::function<void(bool)> handler);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

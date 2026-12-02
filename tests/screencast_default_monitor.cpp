#include "config/config.h"
#include "dbus/screencast.h"
#include "wayland/wayland.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {
  void require(bool condition, const char* message) {
    if (!condition) {
      std::println(stderr, "{}", message);
      std::exit(EXIT_FAILURE);
    }
  }

  struct TempConfigHome {
    std::filesystem::path root;
    std::optional<std::string> previousXdgConfigHome;

    TempConfigHome() {
      if (const char* existing = std::getenv("XDG_CONFIG_HOME")) {
        previousXdgConfigHome = existing;
      }
      std::array<char, 48> pattern{};
      std::string_view("/tmp/xdpu-config-test-XXXXXX").copy(pattern.data(), pattern.size());
      const char* created = mkdtemp(pattern.data());
      require(created != nullptr, "mkdtemp failed");
      root = created;
      require(setenv("XDG_CONFIG_HOME", root.c_str(), 1) == 0, "setenv XDG_CONFIG_HOME failed");
    }

    ~TempConfigHome() {
      if (previousXdgConfigHome) {
        setenv("XDG_CONFIG_HOME", previousXdgConfigHome->c_str(), 1);
      } else {
        unsetenv("XDG_CONFIG_HOME");
      }
      std::error_code error;
      std::filesystem::remove_all(root, error);
    }

    TempConfigHome(const TempConfigHome&) = delete;
    TempConfigHome& operator=(const TempConfigHome&) = delete;

    void writeConfig(std::string_view contents) const {
      const auto dir = root / "xdg-desktop-portal-umbriel";
      std::filesystem::create_directories(dir);
      std::ofstream out(dir / "config.toml", std::ios::trunc);
      require(out.good(), "unable to write test config.toml");
      out << contents;
      out.close();
      require(out.good(), "unable to flush test config.toml");
    }
  };

  void testConfigLoading() {
    TempConfigHome env;

    const xdpu::Config missing = xdpu::loadConfig();
    require(missing.screencast.defaultMonitor.empty(), "default_monitor should default to empty");
    require(missing.screencast.alwaysAsk, "always_ask should default to true");

    env.writeConfig(R"(
[screencast]
default_monitor = "DP-1"
always_ask = false
max_fps = 60
)");
    const xdpu::Config loaded = xdpu::loadConfig();
    require(loaded.screencast.defaultMonitor == "DP-1", "default_monitor was not loaded");
    require(!loaded.screencast.alwaysAsk, "always_ask = false was not loaded");
    require(loaded.screencast.maxFps == 60, "max_fps was not loaded");

    env.writeConfig(R"(
[screencast]
default_monitor = 42
always_ask = "false"
)");
    const xdpu::Config wrongTypes = xdpu::loadConfig();
    require(wrongTypes.screencast.defaultMonitor.empty(), "non-string default_monitor should be ignored");
    require(wrongTypes.screencast.alwaysAsk, "non-boolean always_ask should be ignored");

    env.writeConfig("[screencast\nbroken = true\n");
    const xdpu::Config fallback = xdpu::loadConfig(loaded);
    require(fallback == loaded, "invalid TOML should return onParseError");
  }

  void testChooserJsonAndAutoSelection() {
    const std::vector<xdpu::OutputInfo> outputs{
        {.name = "DP-1",
         .description = "Primary",
         .width = 2560,
         .height = 1440,
         .x = 0,
         .y = 0,
         .logicalX = 100,
         .logicalY = 200,
         .logicalWidth = 1280,
         .logicalHeight = 720},
        {.name = "HDMI-A-1",
         .description = "Secondary",
         .width = 1920,
         .height = 1080,
         .x = 2560,
         .y = 0,
         .logicalX = 0,
         .logicalY = 0,
         .logicalWidth = 0,
         .logicalHeight = 0},
    };
    const std::vector<xdpu::ToplevelInfo> toplevels{
        {.identifier = "win-1", .appId = "org.example.App", .title = "Example"},
    };

    const auto jsonText =
        xdpu::buildChooserRequestJson(outputs, toplevels, std::optional<std::string>{"HDMI-A-1"}, "DP-1", 3U, false);
    const auto parsed = nlohmann::json::parse(jsonText);
    require(parsed["outputs"].size() == 2, "expected two outputs in chooser JSON");
    require(parsed["outputs"][0]["name"] == "DP-1", "unexpected first output");
    require(!parsed["outputs"][0]["focused"].get<bool>(), "DP-1 should not be focused");
    require(parsed["outputs"][0]["default"].get<bool>(), "DP-1 should be marked default");
    require(parsed["outputs"][1]["focused"].get<bool>(), "HDMI-A-1 should remain focused");
    require(!parsed["outputs"][1]["default"].get<bool>(), "HDMI-A-1 should not be marked default");

    xdpu::Config::Screencast cfg;
    cfg.defaultMonitor = "DP-1";
    cfg.alwaysAsk = true;
    require(!xdpu::resolveAutoMonitorSelection(cfg, outputs, 1U).has_value(), "always_ask = true must not auto-select");

    cfg.alwaysAsk = false;
    require(
        !xdpu::resolveAutoMonitorSelection(cfg, outputs, 2U).has_value(), "window-only request must not auto-select"
    );

    const auto autoDp1 = xdpu::resolveAutoMonitorSelection(cfg, outputs, 3U);
    require(autoDp1.has_value(), "expected auto-selection for DP-1");
    require(autoDp1->kind == xdpu::Session::SourceKind::Monitor, "auto-selection must be monitor");
    require(autoDp1->output == "DP-1", "auto-selection output mismatch");
    require(autoDp1->x == 100 && autoDp1->y == 200, "auto-selection should use logical position");
    require(autoDp1->width == 1280 && autoDp1->height == 720, "auto-selection should use logical size");

    cfg.defaultMonitor = "HDMI-A-1";
    const auto autoHdmi = xdpu::resolveAutoMonitorSelection(cfg, outputs, 1U);
    require(autoHdmi.has_value(), "expected auto-selection for HDMI-A-1");
    require(autoHdmi->x == 2560 && autoHdmi->width == 1920 && autoHdmi->height == 1080, "expected wl_output fallback");

    cfg.defaultMonitor = "DP-9";
    require(
        !xdpu::resolveAutoMonitorSelection(cfg, outputs, 1U).has_value(),
        "disconnected default_monitor must fall back to chooser"
    );

    cfg.defaultMonitor.clear();
    require(
        !xdpu::resolveAutoMonitorSelection(cfg, outputs, 1U).has_value(),
        "empty default_monitor must fall back to chooser"
    );
  }
} // namespace

int main() {
  testConfigLoading();
  testChooserJsonAndAutoSelection();
  return EXIT_SUCCESS;
}

#include "config/config.h"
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
    require(missing.screencast.defaultMonitors.empty(), "default_monitor should default to empty");

    env.writeConfig(R"(
[screencast]
default_monitor = "DP-1"
max_fps = 60
)");
    const xdpu::Config loadedSingle = xdpu::loadConfig();
    require(
        loadedSingle.screencast.defaultMonitors == std::vector<std::string>{"DP-1"},
        "string default_monitor was not loaded"
    );
    require(loadedSingle.screencast.maxFps == 60, "max_fps was not loaded");

    env.writeConfig(R"(
[screencast]
default_monitor = ["DP-2", "", "DP-4", 99]
)");
    const xdpu::Config loadedList = xdpu::loadConfig();
    require(
        loadedList.screencast.defaultMonitors == (std::vector<std::string>{"DP-2", "DP-4"}),
        "array default_monitor was not loaded"
    );

    env.writeConfig(R"(
[screencast]
default_monitor = ""
)");
    const xdpu::Config emptyString = xdpu::loadConfig();
    require(emptyString.screencast.defaultMonitors.empty(), "empty default_monitor should produce an empty list");

    env.writeConfig(R"(
[screencast]
default_monitor = 42
)");
    const xdpu::Config wrongTypes = xdpu::loadConfig();
    require(wrongTypes.screencast.defaultMonitors.empty(), "non-string default_monitor should be ignored");

    env.writeConfig("[screencast\nbroken = true\n");
    const xdpu::Config fallback = xdpu::loadConfig(loadedList);
    require(fallback == loadedList, "invalid TOML should return onParseError");
  }

  void testChooserJsonDefaultFlag() {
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

    const auto jsonText = xdpu::buildChooserRequestJson(
        outputs, toplevels, std::optional<std::string>{"HDMI-A-1"}, {"DP-2", "DP-1"}, 3U, false
    );
    const auto parsed = nlohmann::json::parse(jsonText);
    require(parsed["outputs"].size() == 2, "expected two outputs in chooser JSON");
    require(parsed["outputs"][0]["name"] == "DP-1", "unexpected first output");
    require(!parsed["outputs"][0]["focused"].get<bool>(), "DP-1 should not be focused");
    require(parsed["outputs"][0]["default"].get<bool>(), "DP-1 fallback should be marked default");
    require(parsed["outputs"][1]["focused"].get<bool>(), "HDMI-A-1 should remain focused");
    require(!parsed["outputs"][1]["default"].get<bool>(), "HDMI-A-1 should not be marked default");

    const auto firstMatchWins = xdpu::buildChooserRequestJson(
        outputs, toplevels, std::optional<std::string>{"HDMI-A-1"}, {"HDMI-A-1", "DP-1"}, 1U, false
    );
    const auto parsedFirstWins = nlohmann::json::parse(firstMatchWins);
    require(!parsedFirstWins["outputs"][0]["default"].get<bool>(), "second match must not be marked default");
    require(parsedFirstWins["outputs"][1]["default"].get<bool>(), "first connected match must be marked default");

    const auto noDefaultJson =
        xdpu::buildChooserRequestJson(outputs, toplevels, std::optional<std::string>{"HDMI-A-1"}, {"DP-9"}, 1U, false);
    const auto parsedNoDefault = nlohmann::json::parse(noDefaultJson);
    require(!parsedNoDefault["outputs"][0]["default"].get<bool>(), "DP-1 should not be marked default when unmatched");
    require(
        !parsedNoDefault["outputs"][1]["default"].get<bool>(), "HDMI-A-1 should not be marked default when unmatched"
    );
  }
} // namespace

int main() {
  testConfigLoading();
  testChooserJsonDefaultFlag();
  return EXIT_SUCCESS;
}

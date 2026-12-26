#include "dbus/output_selection.h"

#include <array>
#include <cstdlib>
#include <print>

namespace {
  void require(bool condition, const char* message) {
    if (!condition) {
      std::println(stderr, "{}", message);
      std::exit(EXIT_FAILURE);
    }
  }
} // namespace

int main() {
  const std::array outputs{xdpu::OutputInfo{
      .name = "DP-1",
      .description = "Test",
      .width = 2560,
      .height = 1600,
      .logicalX = -1280,
      .logicalY = 100,
      .logicalWidth = 1280,
      .logicalHeight = 800,
  }};
  const auto parse = [&](const nlohmann::json& value) {
    return xdpu::parseScreenshotSelection({{"selections", nlohmann::json::array({value})}}, outputs);
  };
  require(!xdpu::parseScreenshotSelection({{"selections", nlohmann::json::array()}}, outputs), "cancelled screenshot");
  const auto monitor = parse({{"kind", "monitor"}, {"output", "DP-1"}});
  require(monitor && !monitor->region && monitor->output.name == "DP-1", "whole monitor selection");

  const nlohmann::json value = {
      {"kind", "region"}, {"output", "DP-1"}, {"x", 310}, {"y", 235}, {"width", 480}, {"height", 255},
  };
  require(!xdpu::parseScreenshotSelection({{"selections", {value, value}}}, outputs), "multiple screenshot targets");
  const auto target = parse(value);
  require(
      target
          && target->region
          && target->region->x == 310
          && target->region->y == 235
          && target->region->width == 480
          && target->region->height == 255,
      "region uses local logical coordinates"
  );

  auto clipped = value;
  clipped["x"] = -10;
  clipped["y"] = 700;
  const auto edge = parse(clipped);
  require(
      edge && edge->region && edge->region->x == 0 && edge->region->width == 470 && edge->region->height == 100,
      "clip to logical bounds"
  );

  for (const char* key : {"output", "x", "y", "width", "height"}) {
    auto incomplete = value;
    incomplete.erase(key);
    require(!parse(incomplete), "incomplete region");
  }
  for (const auto& change : nlohmann::json::array({
           {{"output", "gone"}},
           {{"kind", "window"}},
           {{"width", 0}},
           {{"height", -1}},
           {{"x", 1280}},
           {{"y", -255}},
           {{"x", 0.5}},
           {{"width", 4294967297ULL}},
           {{"x", -4294967296LL}},
       })) {
    auto invalid = value;
    invalid.update(change);
    require(!parse(invalid), "invalid rectangle must not select a monitor");
  }
}

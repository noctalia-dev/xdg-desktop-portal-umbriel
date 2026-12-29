#pragma once

#include "wayland/wayland.h"

#include <algorithm>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <utility>

namespace xdpu {

  struct OutputSelection {
    const OutputInfo& output;
    std::optional<CaptureRegion> region;
  };

  // Both portal interfaces receive rectangles in output-local logical coordinates.
  // An invalid region must never become permission to capture the whole output.
  inline std::optional<OutputSelection>
  parseOutputSelection(const nlohmann::json& value, std::span<const OutputInfo> outputs) {
    if (!value.is_object()) {
      return std::nullopt;
    }
    const auto name = value.value("output", "");
    const auto output = std::ranges::find(outputs, name, &OutputInfo::name);
    if (name.empty() || output == outputs.end()) {
      return std::nullopt;
    }
    const auto kind = value.value("kind", "");
    if (kind == "monitor") {
      return OutputSelection{*output, std::nullopt};
    }
    if (kind != "region" || output->logicalWidth <= 0 || output->logicalHeight <= 0) {
      return std::nullopt;
    }

    for (const char* key : {"x", "y", "width", "height"}) {
      const auto it = value.find(key);
      if (it == value.end() || !it->is_number_integer()) {
        return std::nullopt;
      }
      const bool fits = it->is_number_unsigned() ? std::in_range<int32_t>(it->get<uint64_t>())
                                                 : std::in_range<int32_t>(it->get<int64_t>());
      if (!fits) {
        return std::nullopt;
      }
    }
    const auto x = value.at("x").get<int32_t>();
    const auto y = value.at("y").get<int32_t>();
    const auto width = value.at("width").get<int32_t>();
    const auto height = value.at("height").get<int32_t>();
    if (width <= 0 || height <= 0) {
      return std::nullopt;
    }
    const int32_t left = std::max(x, 0);
    const int32_t top = std::max(y, 0);
    const auto right = static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(x) + width, output->logicalWidth));
    const auto bottom =
        static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(y) + height, output->logicalHeight));
    if (right <= left || bottom <= top) {
      return std::nullopt;
    }
    return OutputSelection{*output, CaptureRegion{.x = left, .y = top, .width = right - left, .height = bottom - top}};
  }

  inline std::optional<OutputSelection>
  parseScreenshotSelection(const nlohmann::json& reply, std::span<const OutputInfo> outputs) {
    const auto selections = reply.find("selections");
    if (selections == reply.end() || !selections->is_array() || selections->size() != 1) {
      return std::nullopt;
    }
    return parseOutputSelection(selections->front(), outputs);
  }

} // namespace xdpu

#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace xdpu::shortcuts {
  // The local compositor is the sole owner of shortcut state and approval.
  nlohmann::json request(const std::string& command, const std::vector<std::string>& args = {});
} // namespace xdpu::shortcuts

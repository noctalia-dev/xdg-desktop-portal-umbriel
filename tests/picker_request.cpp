#include "picker/request.h"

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
  using namespace xdpu::picker;

  const auto withDefault = parseRequest(R"({
    "multiple": false,
    "types": ["monitor", "window"],
    "outputs": [
      {"name": "DP-1", "focused": true, "default": false},
      {"name": "HDMI-A-1", "focused": false, "default": true}
    ],
    "windows": []
  })");
  require(withDefault.outputs.size() == 2, "expected two parsed outputs");
  require(!withDefault.outputs[0].isDefault && withDefault.outputs[0].focused, "focused flag mismatch");
  require(withDefault.outputs[1].isDefault && !withDefault.outputs[1].focused, "default flag mismatch");
  require(initialSelectedOutput(withDefault) == 1U, "default monitor should win over an earlier focused output");

  const auto defaultFirst = parseRequest(R"({
    "types": ["monitor"],
    "outputs": [{"name": "DP-1", "default": true}, {"name": "HDMI-A-1", "focused": true}]
  })");
  require(initialSelectedOutput(defaultFirst) == 0U, "a later focused output must not override the default");

  const auto focusedOnly = parseRequest(R"({
    "multiple": false,
    "types": ["monitor"],
    "outputs": [
      {"name": "DP-1", "focused": false},
      {"name": "HDMI-A-1", "focused": true}
    ],
    "windows": []
  })");
  require(initialSelectedOutput(focusedOnly) == 1U, "focused output should be selected when no default is set");

  const auto singleUnfocused = parseRequest(R"({
    "multiple": false,
    "types": ["monitor"],
    "outputs": [{"name": "DP-1", "focused": false}],
    "windows": []
  })");
  require(initialSelectedOutput(singleUnfocused) == 0U, "lone output should be selected when focus is unknown");

  const auto ambiguous = parseRequest(R"({
    "multiple": false,
    "types": ["monitor"],
    "outputs": [{"name": "DP-1"}, {"name": "HDMI-A-1"}],
    "windows": []
  })");
  require(!initialSelectedOutput(ambiguous).has_value(), "ambiguous outputs should not preselect");

  auto multi = withDefault;
  multi.multiple = true;
  require(!initialSelectedOutput(multi).has_value(), "multi-select must start empty");

  auto windowsOnly = withDefault;
  windowsOnly.showMonitors = false;
  require(!initialSelectedOutput(windowsOnly).has_value(), "window-only request must not select an output");

  return EXIT_SUCCESS;
}

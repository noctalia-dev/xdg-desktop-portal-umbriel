#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace xdpu {

  struct PreviewSource {
    bool monitor;
    std::string identifier;
  };

  // Tightly packed RGBA8, `width * 4` bytes per row.
  struct Thumbnail {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
  };

  // A rectangle of an output in its logical coordinates.
  struct PreviewCrop {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };

  struct PreviewResult {
    size_t index;
    // nullopt means capture was unavailable.
    std::optional<Thumbnail> thumbnail;
    // Set for a requestCrop() result: the ID that call returned.
    std::optional<std::uint64_t> cropRequest;
  };

  // One snapshot per requested source, captured sequentially on a private Wayland connection.
  // Full-size buffers are released before the next capture; only thumbnails survive.
  class Previews {
  public:
    // Invoked on the worker thread once a result is queued: post takeResults() to the UI thread.
    using ResultsReadyCallback = std::function<void()>;

    Previews(std::vector<PreviewSource> sources, ResultsReadyCallback onResultsReady);
    ~Previews();
    // Replace pending work with the currently visible indices. Already captured or
    // in-flight sources are ignored; hidden sources never open capture sessions.
    void request(const std::vector<size_t>& indices);
    // Captures the monitor at `index` again and keeps only `crop`, sampled from the full-size frame. It runs before
    // pending request() work; a newer crop replaces one that has not started. Returns the ID its result carries, or
    // nullopt when `index` is not a monitor.
    std::optional<std::uint64_t> requestCrop(size_t index, PreviewCrop crop);
    void stop();
    std::vector<PreviewResult> takeResults();

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

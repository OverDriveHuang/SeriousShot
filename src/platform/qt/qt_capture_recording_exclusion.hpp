#pragma once

#include "platform/hotkey_clock.hpp"

#include <QScopeGuard>

#include <cstddef>
#include <functional>
#include <optional>
#include <utility>

namespace hdrshot {

// All entry checks and terminal export callbacks run on the UI thread.
class QtCaptureRecordingExclusion {
 public:
  using IsBusy = std::function<bool(std::optional<HotkeyClock::time_point>)>;

  QtCaptureRecordingExclusion(IsBusy capture_active, IsBusy recording_active)
      : capture_active_(std::move(capture_active)),
        recording_active_(std::move(recording_active)) {}

  [[nodiscard]] bool blocks_capture(std::optional<HotkeyClock::time_point> pressed = {}) const {
    return recording_active_(pressed);
  }
  [[nodiscard]] bool blocks_recording(std::optional<HotkeyClock::time_point> pressed = {}) const {
    return screenshot_exports_ != 0 || capture_active_(pressed) ||
        (pressed && *pressed < screenshot_released_at_);
  }

  void screenshot_released() { screenshot_released_at_ = HotkeyClock::now(); }

  // The host drains submitted exports before destroying this gate. Completion
  // runs after publication, including clipboard work on the UI thread.
  template <typename Completed>
  auto track_screenshot_export(Completed completed) {
    ++screenshot_exports_;
    return [this, completed = std::move(completed)](auto result) mutable {
      const auto release = qScopeGuard([this] {
        if (--screenshot_exports_ == 0) screenshot_released();
      });
      completed(std::move(result));
    };
  }

 private:
  IsBusy capture_active_;
  IsBusy recording_active_;
  HotkeyClock::time_point screenshot_released_at_{};
  std::size_t screenshot_exports_{};
};

}  // namespace hdrshot

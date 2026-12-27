#pragma once

#include <cstdint>

namespace hdrshot {

// Protected by the presenter's delivery mutex. A target change or a later
// request supersedes both GPU work and notifications already in Qt's queue.
// Only the GUI can retire an outstanding error, after accepting a completed
// frame. A successful enqueue alone must never hide the error.
class WindowsFrameFeedback {
 public:
  [[nodiscard]] std::uint64_t begin() { return ++latest_; }
  void invalidate() { ++latest_; }
  void rejected() {
    ++latest_;
    pending_ = true;
  }
  [[nodiscard]] bool finish(std::uint64_t frame, bool success) {
    if (!frame || frame != latest_) return false;
    finished_ = frame;
    succeeded_ = success;
    if (!success) pending_ = true;
    return pending_;
  }
  [[nodiscard]] bool accept(std::uint64_t frame, bool success) {
    if (!pending_ || !frame || frame != latest_ || frame != finished_ || success != succeeded_)
      return false;
    finished_ = 0;
    if (success) pending_ = false;
    return true;
  }

 private:
  std::uint64_t latest_{}, finished_{};
  bool pending_{}, succeeded_{};
};

}  // namespace hdrshot

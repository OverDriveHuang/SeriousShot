#pragma once

#include "platform/windows/windows_cast_queue.hpp"
#include "ui/qt/cast_player.hpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <mutex>
#include <utility>
#include <windows.h>

namespace hdrshot::windows_cast {

inline constexpr auto moonlight_playout_lead = std::chrono::milliseconds(80);
inline constexpr auto moonlight_catch_up_window = std::chrono::milliseconds(40);

inline bool supports_moonlight_playout(const CastMedia& media) {
  const auto width = media.size.width();
  const auto height = media.size.height();
  return media.moonlight && media.dynamic && media.audio_capable && media.chroma == 420 &&
         width > 0 && height > 0 && width <= 8192 && height <= 8192 && !((width | height) & 1) &&
         ((media.color == "709" && media.bits == 8) || (media.color == "pq" && media.bits == 10));
}

// State mutations precede signaling this auto-reset event. A wake between
// releasing the model lock and entering the native wait stays signaled.
class PlayoutWake {
 public:
  explicit PlayoutWake(bool enabled)
      : event_(enabled ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr) {}
  ~PlayoutWake() { if (event_) CloseHandle(event_); }
  PlayoutWake(const PlayoutWake&) = delete;
  PlayoutWake& operator=(const PlayoutWake&) = delete;
  void notify() const { if (event_) SetEvent(event_); }

  // Owned and armed by the render worker only. Unsupported high-resolution
  // timers and native wait failures leave the stop-aware CV path available.
  class Timer {
   public:
    explicit Timer(const PlayoutWake& wake)
        : event_(wake.event_), timer_(event_ ? CreateWaitableTimerExW(
              nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
              TIMER_MODIFY_STATE | SYNCHRONIZE) : nullptr) {}
    ~Timer() { if (timer_) CloseHandle(timer_); }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;

    bool wait_until(std::unique_lock<std::mutex>& lock, VideoQueue::Clock::time_point deadline) {
      if (!timer_ || failed_) return false;
      const auto now = VideoQueue::Clock::now();
      if (now >= deadline) return true;
      using Tick = std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>;
      LARGE_INTEGER due{};
      due.QuadPart = -std::chrono::ceil<Tick>(deadline - now).count();
      if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
        failed_ = true;
        return false;
      }
      lock.unlock();
      const HANDLE handles[]{event_, timer_};
      const auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      lock.lock();
      failed_ = result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1;
      return !failed_;
    }

   private:
    HANDLE event_{}, timer_{};
    bool failed_{};
  };

 private:
  HANDLE event_{};
};

// Both workers share this lane under the playback lock. Move removed
// surfaces to the caller so their native references are released unlocked.
template<class Frame>
class MoonlightFrames {
 public:
  using Clock = VideoQueue::Clock;
  static constexpr std::size_t capacity = 3;
  struct Scheduled {
    Frame frame;
    Clock::time_point due{};
  };
  using Storage = std::array<Scheduled, capacity>;

  [[nodiscard]] bool empty() const { return size_ == 0; }
  [[nodiscard]] bool full() const { return size_ == capacity; }
  [[nodiscard]] Clock::time_point due() const { return frames_[0].due; }
  void push(Frame frame, Clock::time_point due) {
    assert(!full() && (empty() || frames_[size_ - 1].due < due));
    frames_[size_++] = {std::move(frame), due};
  }
  Storage clear() {
    size_ = 0;
    return std::exchange(frames_, Storage{});
  }

  Frame select(Clock::time_point now, Storage& skipped, std::size_t& count) {
    if (empty() || now < due()) return {};
    // Due times in a lane share the same anchor and strictly ordered PTS.
    // A successor reaching its slot is the evidence that the head missed
    // a full slot, including on sources with variable refresh cadence.
    prune(now, skipped, count);
    return pop().frame;
  }

  void prune(Clock::time_point now, Storage& skipped, std::size_t& count) {
    while (size_ > 1 && frames_[1].due <= now) skipped[count++] = pop();
  }

 private:
  Scheduled pop() {
    auto value = std::move(frames_[0]);
    for (std::size_t index = 1; index < size_; ++index)
      frames_[index - 1] = std::move(frames_[index]);
    frames_[--size_] = {};
    return value;
  }

  Storage frames_{};
  std::size_t size_{};
};

}  // namespace hdrshot::windows_cast

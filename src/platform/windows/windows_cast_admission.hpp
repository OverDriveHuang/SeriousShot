#pragma once

#include "ports/cast.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace hdrshot::windows_cast {

inline bool moonlight_continuity(const CastVideoPlan& plan) noexcept {
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
  return plan.moonlight && !plan.suspended && !plan.probe;
#else
  (void)plan;
  return false;
#endif
}

// Equality and ordering are different when WGC leads QPC. Keep exact
// outstanding leads across pool drains and admission changes. Only bounded
// times order samples. An untrackable lead must not displace a known one.
class CaptureOrder {
 public:
  using Point = std::chrono::steady_clock::time_point;
  enum class Input { all, picked };
  explicit CaptureOrder(Input input = Input::all) noexcept : input_(input) {}

  [[nodiscard]] bool accepts(Point original, Point received) const noexcept {
    if (original <= trusted_ || original < effective_ || received < effective_) return false;
    // The worker may never see the normal sample that opened the queue's
    // recovery slots if a later lead won the same poll.
    const auto limit = input_ == Input::picked ? leads_.size() : capacity_;
    bool space = original <= received || count_ < limit;
    for (std::size_t i = 0; i < count_; ++i) {
      if (leads_[i] == original) return false;
      if (leads_[i] < received) space = true;
    }
    return space;
  }

  // Caller first checks accepts() against the same queue state.
  void commit(Point original, Point received) noexcept {
    effective_ = original < received ? original : received;
    std::size_t keep{};
    for (std::size_t i = 0; i < count_; ++i) {
      if (leads_[i] >= effective_) leads_[keep++] = leads_[i];
    }
    count_ = keep;
    if (original <= received) {
      trusted_ = original;
      // A run of extreme values cannot consume the recovery slots before
      // the clock returns to normal. Normal samples never require a slot.
      capacity_ = count_ >= normal_slots ? leads_.size() : normal_slots;
    } else {
      leads_[count_++] = original;
    }
  }

 private:
  static constexpr std::size_t normal_slots = 64;
  Input input_;
  Point trusted_{}, effective_{};
  std::array<Point, 2 * normal_slots> leads_{};
  std::size_t count_{}, capacity_{normal_slots};
};

// Preserve WGC's raw QPC reading even when it leads the callback. Only the
// locally bounded instant can enter the media timeline or prove a source floor.
class CaptureEvidence {
 public:
  using Point = std::chrono::steady_clock::time_point;
  [[nodiscard]] Point original() const noexcept { return original_; }
  [[nodiscard]] Point received() const noexcept { return received_; }
  [[nodiscard]] bool ahead() const noexcept { return original_ > received_; }
  [[nodiscard]] Point effective() const noexcept { return ahead() ? received_ : original_; }
  [[nodiscard]] std::uint64_t sequence() const noexcept { return sequence_; }

  [[nodiscard]] bool matches(const CastVideoPlan& plan) const noexcept {
    return !plan.suspended && !plan.probe && plan.generation == generation_ &&
           plan.admission_revision == revision_ && effective() >= floor_;
  }
  [[nodiscard]] bool matches(const CastVideoPlan& plan, Point original, Point received, Point floor) const noexcept {
    return matches(plan) && original_ == original && received_ == received && floor_ == floor;
  }

 private:
  friend class CaptureAdmission;
  CaptureEvidence(std::uint64_t generation, std::uint64_t revision, Point original, Point received, Point floor,
                  std::uint64_t sequence)
      : generation_(generation), revision_(revision), sequence_(sequence),
        original_(original), received_(received), floor_(floor) {}
  std::uint64_t generation_, revision_, sequence_;
  Point original_, received_, floor_;
};

class CaptureAdmission {
 public:
  using Point = CaptureEvidence::Point;

  template<class Clock>
  [[nodiscard]] bool observe(const CastVideoPlan& plan, Clock read_clock, CastTrace* trace = nullptr) {
    if (!plan.revision || !plan.generation || plan.admission_revision > plan.revision ||
        plan.revision < revision_ || plan.generation < generation_ || (plan.probe && !plan.suspended)) return false;
    if (plan.suspended) {
      revision_ = plan.revision;
      generation_ = plan.generation;
      inactive_ = true;
      return true;
    }
    const auto marker = plan.admission_revision;
    const bool same_source = !inactive_ && generation_ == plan.generation;
    if (marker < marker_ || (generation_ && !same_source && marker == marker_)) return false;
    const bool shared = moonlight_continuity(plan);
    if (marker != marker_) {
      const auto observed = read_clock();
      if (observed <= Point{} || observed < observed_) return false;
      // Preflight pixels, a changed source, resume and legacy admissions all
      // need a new source. A shared stream keeps its original source boundary.
      if (!(same_source && marker_ && shared_ && shared)) {
        floor_ = observed;
        // Invalidate old pixels, but the WGC clock is still the same.
        // A replay of a preflight lead must not gain a new generation.
        original_ = received_ = {};
      }
      observed_ = observed;
      marker_ = marker;
      if (trace) trace->add(CastMetric::win_floor_changes);
    }
    generation_ = plan.generation;
    revision_ = plan.revision;
    inactive_ = false;
    shared_ = shared;
    return true;
  }

  [[nodiscard]] Point floor() const noexcept { return floor_; }
  [[nodiscard]] Point observed() const noexcept { return observed_; }

  [[nodiscard]] bool fresh(Point original, Point received, Point now) {
    return verify(original, received, now).has_value();
  }

  [[nodiscard]] std::optional<CaptureEvidence> verify(
      Point original, Point received, Point now, std::uint64_t sequence = 0) {
    if (!generation_ || inactive_ || !order_.accepts(original, received) || original < floor_ ||
        received <= Point{} || received < floor_ || received < received_ || received > now || now < observed_ ||
        (sequence && sequence <= sequence_)) return {};
    order_.commit(original, received);
    original_ = original;
    received_ = received;
    sequence_ = sequence ? sequence : sequence_ + 1;
    return CaptureEvidence{generation_, marker_, original, received, floor_, sequence_};
  }

  // The caller also checks the still-live source, selection and idle queues.
  // Never advance capture time or make an old accepted backup the latest ROI.
  [[nodiscard]] std::optional<CaptureEvidence> renewal(
      const CastVideoPlan& plan, const CaptureEvidence& previous) const noexcept {
    if (inactive_ || plan.suspended || plan.probe || generation_ != plan.generation ||
        marker_ != plan.admission_revision || previous.generation_ != generation_ ||
        previous.floor_ != floor_ || previous.sequence_ != sequence_ ||
        previous.original_ != original_ || previous.received_ != received_) return {};
    if (previous.revision_ == marker_) return previous;
    if (!shared_ || !moonlight_continuity(plan) || !previous.revision_ || previous.revision_ > marker_) return {};
    return CaptureEvidence{generation_, marker_, original_, received_, floor_, sequence_};
  }

  [[nodiscard]] bool valid_pts(std::chrono::nanoseconds origin, std::chrono::nanoseconds pts) const {
    using namespace std::chrono;
    if (origin < nanoseconds::zero() || pts < nanoseconds::zero()) return false;
    return duration_cast<microseconds>(pts) >= ceil<microseconds>(observed_.time_since_epoch() - origin);
  }

  // A fallback without renewed evidence keeps its old tag.
  template<class Reusable>
  [[nodiscard]] std::optional<std::uint64_t> repeat(
      std::optional<std::uint64_t> retained, Reusable reusable) const {
    if (inactive_ || !retained || *retained > marker_) return {};
    if (*retained == marker_ || (*retained && reusable(generation_, *retained))) return retained;
    return {};
  }

 private:
  std::uint64_t generation_{}, revision_{}, marker_{}, sequence_{};
  Point floor_{}, observed_{}, original_{}, received_{};
  CaptureOrder order_{CaptureOrder::Input::picked};
  bool inactive_{}, shared_{};
};

}  // namespace hdrshot::windows_cast

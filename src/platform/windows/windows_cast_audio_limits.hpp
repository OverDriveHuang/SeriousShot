#pragma once

#include "platform/windows/windows_cast_audio.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <optional>

namespace hdrshot::windows_cast::audio_detail {

// A callback has one owner. The buffer remains reversible until the last
// permission check. A bit denotes a real stereo frame, including digital zero.
struct Delivery {
  std::bitset<48000> copied{};
  qint64 first{};
  std::uint64_t serial{};
};

class Limits {
 public:
  using Clock = Audio::Clock;
  using Time = Clock::time_point;
  using Us = std::chrono::microseconds;
  static constexpr qint64 max_pts = (1LL << 53) - 1;

  void reset() { *this = {}; }

  // Includes submitted packets. PTS + ceil(duration) is deliberately not
  // computed from the rounded ring index, which could round a microsecond away.
  bool accept(qint64 pts, unsigned frames) {
    const auto duration = (frames * 1'000'000LL + 47999) / 48000;
    if (pts < floor_ || !frames || pts > max_pts - duration) return false;
    end_ = std::max<qint64>(end_, pts + duration);
    return true;
  }

  // Switching a mix advances the time watermark, never endpoint freshness.
  bool observe(Time now, bool known) {
    if (!known || now < watermark_) trustworthy_ = false;
    watermark_ = now;
    observed_ = now;
    return trustworthy_;
  }

  bool retain(qint64 cut, qint64 group, Time due, Time now, bool before_first_pull = false) {
    using namespace std::chrono;
    if (!trustworthy_ || (!before_first_pull && !observed_) || due < Time{} || now < watermark_ ||
        (observed_ && now - *observed_ > 300ms) ||
        group < 0 || end_ <= group || cut < end_ || cut <= floor_ || cut > max_pts ||
        size_ == limits_.size()) return false;
    const auto distance = end_ - group;
    // Bound the conversion before adding an untrusted media delta to a
    // steady_clock timestamp. Compare on the original, settled video clock.
    if (distance > duration_cast<Us>(Time::max() - due).count()) return false;
    const auto deadline = due + Us(distance);
    if (deadline <= now || deadline - now > 300ms) return false;
    // end <= cut and the deadline is within 300 ms, so the earliest
    // ceiling is precisely this end. A later switch cannot extend it.
    limits_[size_++] = {cut / 1'000'000 * 48000 + (cut % 1'000'000 * 48000 + 500000) / 1'000'000,
                        deadline};
    watermark_ = now;
    floor_ = cut;
    return true;
  }

  // The split viewer can settle its initial A/V anchor after retaining a
  // valid cut. No media has reached the endpoint while the anchor can move.
  void delay_before_first_pull(Time from, Time to) {
    if (to <= from) return;
    const auto delay = to - from;
    for (std::size_t i = 0; i < size_; ++i)
      if (limits_[i].deadline <= Time::max() - delay) limits_[i].deadline += delay;
  }

  unsigned check(const Delivery& batch, char* output, unsigned frames, unsigned count,
                 Time audible, bool known) {
    // Inspect the current limits, including any switch after the initial
    // pull. Never mute the new part of a callback that straddles a cut.
    std::size_t segment{};
    for (unsigned i = 0; i < frames && segment < size_; ++i) {
      while (segment < size_ && batch.first + i >= limits_[segment].until) ++segment;
      if (segment == size_ || !batch.copied[i]) continue;
      const auto delay = std::chrono::nanoseconds((i * 1'000'000'000LL + 47999) / 48000);
      const auto deadline = limits_[segment].deadline;
      if (!known || !trustworthy_ || audible >= deadline || delay >= deadline - audible) {
        std::fill_n(output + 4 * i, 4, char{});
        --count;
      }
    }
    // The ring cursor cannot move backwards. Keep a fence for a lagging
    // cursor even if its wall deadline has already expired.
    std::size_t consumed{};
    while (consumed < size_ && batch.first + frames >= limits_[consumed].until) ++consumed;
    if (consumed) {
      for (auto i = consumed; i < size_; ++i) limits_[i - consumed] = limits_[i];
      size_ -= consumed;
    }
    return count;
  }

 private:
  struct Limit {
    qint64 until;
    Time deadline;
  };
  std::array<Limit, 8> limits_{};
  std::size_t size_{};
  qint64 floor_{}, end_{};
  std::optional<Time> observed_;
  Time watermark_{};
  bool trustworthy_{true};
};

}  // namespace hdrshot::windows_cast::audio_detail

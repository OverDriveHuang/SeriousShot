#pragma once

#include "platform/windows/windows_recording_audio.hpp"

#include <algorithm>

namespace hdrshot::windows_recording {

// Native interruption can precede the corresponding queued GUI stop. Poll
// the authoritative boundary even when the command version has not changed.
inline recording_media::Time limited_cutoff(recording_media::Time cutoff,
                                           const std::shared_ptr<RecordingScopeGate>& gate) {
  if (gate) {
    if (auto earlier = gate->cutoff()) {
      const auto at = std::chrono::duration_cast<recording_media::Time>(earlier->time_since_epoch());
      return std::min(cutoff, at);
    }
  }
  return cutoff;
}

// Silent spans take no disk space but their sample indices are irrevocable,
// just like a PCM batch. A pause can have been requested while pump() was
// advancing the cursor. Only charge samples belonging to the open interval.
inline void commit_silence(const recording_media::Timeline& timeline, recording_media::Time through,
                           recording_media::FrameIndex cursor, recording_media::Time& committed) {
  const auto begin = timeline.recording_begin();
  if (!begin || through <= *begin || !cursor) return;
  using recording_media::Time;
  const auto preceding = timeline.elapsed(*begin);
  const auto grid_end = std::chrono::seconds(cursor / audio_sample_rate) +
      Time{static_cast<Time::rep>(cursor % audio_sample_rate * 1'000'000'000 / audio_sample_rate)};
  if (grid_end > preceding)
    committed = std::max(committed, std::min(through, *begin + (Time{grid_end} - preceding)));
}

}  // namespace hdrshot::windows_recording

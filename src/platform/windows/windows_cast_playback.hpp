#pragma once

#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_queue.hpp"
#include "ui/qt/cast_player.hpp"

#include <algorithm>

namespace hdrshot::windows_cast {

// State changes and packets enter on the GUI thread. The decoder takes a copy
// of generation before leaving the lock and checks it on every return.
struct Playback {
  explicit Playback(const CastMedia& media, std::optional<std::chrono::milliseconds> split_lead = {},
                    std::shared_ptr<CastTrace> diagnostics = {})
      : dynamic(media.dynamic), capable(media.dynamic ? media.audio_capable : media.audio),
        split_lead(split_lead), trace(std::move(diagnostics)), queue(capable, split_lead, trace) {
    if (!dynamic) state.audio = media.audio;
  }

  enum class Change { invalid, none, mix, generation };
  // Called under the media lock. Decide and seal the previous mix under
  // Audio's lock before changing the queue's evidence or admitting new PCM.
  Change apply(const CastPlaybackState& next, Audio* audio = nullptr) {
    if (!dynamic || !next.generation || next.generation < state.generation ||
        next.audio_revision < state.audio_revision || next.audio_pts_us < state.audio_pts_us ||
        next.audio_pts_us > VideoQueue::max_pts || (next.audio && (!capable || !next.audio_revision)))
      return Change::invalid;
    if (next == state) return Change::none;
    const bool reset = state.generation != next.generation;
    // Video can resync independently. The same audio revision always refers
    // to exactly one mix and effective timestamp, even across generations.
    if (next.audio_revision == state.audio_revision &&
        (next.audio != state.audio || next.audio_pts_us != state.audio_pts_us)) return Change::invalid;
    if (!reset && next.suspended != state.suspended) return Change::invalid;
    bool retained = false;
    if (audio) {
      // The sender skips a revision when no source spans the cut. A
      // contiguous transition still needs the local audio clock's approval.
      const bool continuous = !reset && !state.suspended && !next.suspended &&
                              state.audio && next.audio && state.audio_revision > 0 &&
                              next.audio_revision - state.audio_revision == 1 &&
                              next.audio_pts_us > state.audio_pts_us && queue.clock_pts() >= 0;
      if (continuous)
        retained = audio->switch_mix(next.audio_pts_us);  // Also clears on refusal.
      else
        audio->clear_mix(reset);
    }
    if (reset) {
      if (trace && !queue.empty()) trace->add(CastMetric::rx_evict, queue.pending());
      queue = VideoQueue(capable, split_lead, trace);
      stats = CastPlaybackStats{next.generation};
      start_pts = -1;
      renew_sync();
    } else if (!retained) {
      queue.reset_audio();
    }
    state = next;
    return reset ? Change::generation : Change::mix;
  }

  bool active(quint64 generation) const {
    return (!dynamic || generation) && !state.suspended && state.generation == generation;
  }
  bool can_present(quint64 generation) const {
    return active(generation) && queue.synced() && stats.selected_pts_us >= queue.sync_pts();
  }
  struct Ticket {
    quint64 generation{}, revision{};
    qint64 sync_pts{-1};
    friend bool operator==(const Ticket&, const Ticket&) = default;
  };
  Ticket ticket() const { return {state.generation, sync_revision, queue.sync_pts()}; }
  bool current(Ticket value) const {
    return value.sync_pts >= 0 && active(value.generation) && ticket() == value;
  }
  bool can_present(Ticket value) const {
    return current(value) && selected_in_sync >= value.sync_pts;
  }
  bool mark_decoded(Ticket value, qint64 pts) {
    if (!current(value) || pts < value.sync_pts || pts <= decoded_in_sync || pts > stats.received_pts_us)
      return false;
    decoded_in_sync = pts;
    stats.decoded_pts_us = std::max(stats.decoded_pts_us, pts);
    return true;
  }
  void mark_selected(qint64 pts) {
    selected_in_sync = pts;
    stats.selected_pts_us = std::max(stats.selected_pts_us, pts);
  }
  bool video(qint64 pts, bool key, QByteArray bytes, VideoQueue::Clock::time_point now) {
    if (!active(state.generation) || (dynamic && (pts <= last_video_pts || (!key && start_pts < 0) ||
        bytes.size() > VideoQueue::max_access_unit - 16))) {
      if (trace) trace->add(CastMetric::rx_reject);
      return false;
    }
    const auto previous_sync = queue.sync_pts();
    if (!queue.push(pts, key, std::move(bytes), now)) return false;
    if (split_lead && previous_sync != queue.sync_pts()) renew_sync();
    if (start_pts < 0) start_pts = pts;
    last_video_pts = pts;
    stats.received_pts_us = pts;
    return true;
  }
  void lose_reference(bool retain_clock = false) {
    queue.lose_reference(retain_clock);
    renew_sync();
  }
  bool allow_audio(qint64 pts, qsizetype bytes) const {
    return active(state.generation) && state.audio && pts >= state.audio_pts_us &&
           pts <= VideoQueue::max_pts && bytes > 0 && bytes % 4 == 0 &&
           (!dynamic || (start_pts >= 0 && pts >= start_pts && bytes <= 3840));
  }
  CastPlaybackStats snapshot() const {
    auto value = stats;
    value.pending = queue.pending();
    value.resyncs = queue.resyncs();
    return value;
  }

  const bool dynamic, capable;
  const std::optional<std::chrono::milliseconds> split_lead;
  const std::shared_ptr<CastTrace> trace;
  CastPlaybackState state;
  CastPlaybackStats stats;
  VideoQueue queue;

 private:
  void renew_sync() {
    ++sync_revision;
    decoded_in_sync = selected_in_sync = -1;
  }

  quint64 sync_revision{};
  qint64 decoded_in_sync{-1}, selected_in_sync{-1};
  qint64 start_pts{-1};       // First IDR of this generation.
  qint64 last_video_pts{-1};  // Monotonic for the entire connection.
};

}  // namespace hdrshot::windows_cast

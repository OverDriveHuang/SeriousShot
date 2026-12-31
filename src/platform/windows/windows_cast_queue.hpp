#pragma once

#include "ports/cast_trace.hpp"

#include <QByteArray>
#include <chrono>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

namespace hdrshot::windows_cast {

// Protected by the player's lock. Never discard a reference frame and then
// continue with its dependants. A fresh random access point restores playback.
class VideoQueue {
 public:
  using Clock = std::chrono::steady_clock;
  struct Packet {
    qint64 pts;
    bool key;
    QByteArray bytes;
    Clock::time_point due;
  };
  static constexpr qsizetype max_access_unit = 16 * 1024 * 1024 - 9;  // Worker frame minus kind + PTS.
  static constexpr qsizetype max_buffer = 64 * 1024 * 1024;
  static constexpr std::size_t max_frames = 96;  // 120 Hz x 0.75 s plus spare slots
  static constexpr qint64 max_pts = std::numeric_limits<qint64>::max() / 10;
  static constexpr auto max_start = std::chrono::milliseconds(1250);
  static constexpr auto max_late = std::chrono::milliseconds(150);

  explicit VideoQueue(bool audio = false, std::optional<std::chrono::milliseconds> split_lead = {},
                      std::shared_ptr<CastTrace> trace = {})
      : trace_(std::move(trace)), lead_(audio ? split_lead.value_or(std::chrono::milliseconds(250))
                    : std::chrono::milliseconds(0)), split_(split_lead.has_value()) {}

  // Called only for validated PCM. Ignore stale or implausibly distant data:
  // neither a live network connection nor a running silence fill proves that
  // the source's original media clock is still progressing.
  void audio_received(qint64 pts, qsizetype frames, Clock::time_point now) {
    if (clock_pts_ < 0 || pts < clock_pts_ || pts > max_pts || frames <= 0 || frames > 12000) return;
    const auto delta = std::chrono::microseconds(pts - clock_pts_ + frames * 1000000LL / 48000);
    if (delta > std::chrono::duration_cast<std::chrono::microseconds>(now - anchor_) +
                    std::chrono::seconds(2)) return;
    const auto until = anchor_ + delta;
    if (until > now && (!audio_until_ || until > *audio_until_)) audio_until_ = until;
  }

  bool push(qint64 pts, bool key, QByteArray bytes, Clock::time_point now) {
    if (pts <= last_ || pts > max_pts || bytes.isEmpty() || bytes.size() > max_access_unit) {
      if (trace_) trace_->add(CastMetric::rx_reject);
      return false;
    }
    last_ = pts;
    // A slow first output can leave more than 750 ms in flight when a
    // stationary source switches back to 120 Hz. Keep the same byte limit.
    const bool delayed = clock_pts_ >= 0 && anchor_ - arrival_ > std::chrono::milliseconds(500);
    const auto frame_capacity = delayed ? 2 * max_frames : max_frames;
    const auto span_us = delayed ? 1500000 : 750000;
    // If the head is already far too late, take an available IDR now rather
    // than overflowing one packet after it and losing another complete GOP.
    const bool catch_up = key && !waiting_ && !packets_.empty() &&
                          packets_.front().due + max_late < now;
    if (catch_up || packets_.size() >= frame_capacity || bytes_ + bytes.size() > max_buffer ||
        (!packets_.empty() && pts - packets_.front().pts > span_us)) {
      drop_video();
    }
    if (!synced() && !key) {
      if (trace_) trace_->add(CastMetric::rx_reject);
      return true;
    }
    // A decoder can retain two 500 ms refresh frames. Its output delay must
    // never be mistaken for a jump in incoming timestamps. Check the input
    // timeline against the first arrival, independent of the playout anchor.
    const bool audio_current = audio_until_ && *audio_until_ > now;
    // A cold sparse stream may have needed an extra second at startup.
    // Reclaim that delay at the next recovery IDR if no PCM depends on it.
    bool rebase = clock_pts_ < 0 || rebase_on_key_ ||
                  (!synced() && !retain_clock_ && (waiting_ || (delayed && !audio_current)));
    if (!rebase) {
      // Compare in microseconds before converting untrusted PTS to clock ticks.
      const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - arrival_);
      const auto ahead = std::chrono::microseconds(pts - clock_pts_) - elapsed + lead_;
      rebase = ahead > std::chrono::milliseconds(750);
      // Let a burst of delayed frames catch up on the established timeline.
      // Restart only after sustained lateness without corresponding audio.
      if (ahead < -max_late) {
        if (!late_since_) late_since_ = now;
        rebase = !audio_current && now - *late_since_ >= std::chrono::milliseconds(250);
      } else {
        late_since_.reset();
      }
    }
    if (rebase) {
      // Restart the split decoder on a native IDR. A timestamp jump can
      // arrive on a P frame and is not a new random access point.
      if (split_) {
        drop_video();
        if (!key) {
          rebase_on_key_ = true;
          if (trace_) trace_->add(CastMetric::rx_reject);
          return true;
        }
      }
      rebase_on_key_ = false;
      clock_pts_ = pts;
      arrival_ = now;
      anchor_ = now + lead_;
      waiting_ = true;
      late_since_.reset();
      audio_until_.reset();
    }
    if (rebase || !synced()) sync_pts_ = pts;
    retain_clock_ = false;
    const auto due = anchor_ + std::chrono::microseconds(pts - clock_pts_);
    bytes_ += bytes.size();
    packets_.push_back(Packet{pts, key, std::move(bytes), due});
    if (trace_) trace_->batch({{CastMetric::rx_queue},
                               {CastMetric::pending_max, packets_.size(), CastOp::peak}});
    return true;
  }

  // Video reference validity and the common playout clock are independent.
  [[nodiscard]] bool synced() const { return sync_pts_ >= 0; }
  [[nodiscard]] qint64 sync_pts() const { return sync_pts_; }
  [[nodiscard]] qint64 clock_pts() const { return clock_pts_; }
  [[nodiscard]] Clock::time_point anchor() const { return anchor_; }
  [[nodiscard]] bool awaiting_decode() const { return waiting_; }
  // The transform can report an older frame when processing the next input.
  // Use its output PTS. If opening the decoder was slow, move both starts.
  std::optional<Clock::time_point> decoded_due(qint64 decoded, Clock::time_point now) {
    if (!synced() || decoded < sync_pts_ || decoded > last_) return std::nullopt;
    const auto offset = std::chrono::microseconds(decoded - clock_pts_);
    const auto lag = now - (anchor_ + offset);
    constexpr auto split_max_start_shift = std::chrono::milliseconds(40);
    const bool can_shift = !split_ || (lag <= split_max_start_shift &&
                          (packets_.empty() || packets_.front().due > now));
    if (waiting_ && lag > Clock::duration::zero() && can_shift) {
      const auto latest = arrival_ + max_start;
      const auto adjusted = now - offset < latest ? now - offset : latest;
      if (split_ && audio_until_) *audio_until_ += adjusted - anchor_;
      anchor_ = adjusted;
      for (auto& packet : packets_) {
        if (packet.pts >= sync_pts_)
          packet.due = anchor_ + std::chrono::microseconds(packet.pts - clock_pts_);
      }
    }
    const bool first = std::exchange(waiting_, false);
    const auto due = anchor_ + offset;
    if (split_ && due < now - max_late && audio_until_ && *audio_until_ > now) {
      // Preserve A/V sync during a recoverable backlog. If the decoder
      // stays slow, make occasional visual progress on the original clock
      // within the bounded recovery window, while still rejecting a stale
      // first picture and never replaying a burst of older surfaces.
      if (!late_output_since_) late_output_since_ = now;
      if (first || now - *late_output_since_ < std::chrono::milliseconds(250) ||
          (last_late_output_ && now - *last_late_output_ < std::chrono::milliseconds(250)) ||
          now - due > std::chrono::milliseconds(750)) {
        if (trace_) trace_->add(CastMetric::late_drop);
        return std::nullopt;
      }
      last_late_output_ = now;
    } else if (split_) {
      late_output_since_.reset();
      last_late_output_.reset();
    }
    // Discard stale pictures, keeping decoder reference state for newer ones.
    if (!split_ && due < now - max_late) {
      // The video lane can remain behind a healthy audio lane even with no
      // decoder backlog. Waiting for a punctual frame would freeze forever.
      // Use only the newest available picture and never retime the audio.
      if (late_since_ && now - *late_since_ >= std::chrono::milliseconds(250) &&
          packets_.empty() && audio_until_ && *audio_until_ > now &&
          now - due <= std::chrono::milliseconds(750)) return now;
      if (trace_) trace_->add(CastMetric::late_drop);
      return std::nullopt;
    }
    return due;
  }
  [[nodiscard]] bool empty() const { return packets_.empty(); }
  [[nodiscard]] int pending() const { return static_cast<int>(packets_.size()); }
  [[nodiscard]] int resyncs() const { return resyncs_; }
  void lose_reference(bool retain_clock = false) {
    drop_video();
    retain_clock_ = retain_clock;
  }
  void reset_audio() { audio_until_.reset(); }
  [[nodiscard]] Clock::time_point due() const { return packets_.front().due; }
  Packet pop() {
    auto value = std::move(packets_.front());
    packets_.pop_front();
    bytes_ -= value.bytes.size();
    return value;
  }
  void reset() {
    drop_video();
    clock_pts_ = -1;
    audio_until_.reset();
    late_since_.reset();
    waiting_ = false;
    rebase_on_key_ = false;
    retain_clock_ = false;
  }

 private:
  void drop_video() {
    if (synced() && resyncs_ < std::numeric_limits<int>::max()) ++resyncs_;
    if (trace_ && !packets_.empty()) trace_->add(CastMetric::rx_evict, packets_.size());
    packets_.clear();
    bytes_ = 0;
    sync_pts_ = -1;
    late_output_since_.reset();
    last_late_output_.reset();
  }

  std::shared_ptr<CastTrace> trace_;
  std::chrono::milliseconds lead_;
  bool split_{}, rebase_on_key_{}, retain_clock_{};
  int resyncs_{};
  bool waiting_{};
  std::deque<Packet> packets_;
  qsizetype bytes_{};
  qint64 last_{-1}, sync_pts_{-1}, clock_pts_{-1};
  Clock::time_point arrival_{}, anchor_{};
  std::optional<Clock::time_point> audio_until_, late_since_, late_output_since_, last_late_output_;
};

}  // namespace hdrshot::windows_cast

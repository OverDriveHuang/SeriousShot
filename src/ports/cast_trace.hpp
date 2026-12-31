#pragma once

#include <cstdint>
#include <initializer_list>

namespace hdrshot {

// Video only. Capture and encoder counts are per source. Host fan-out is
// measured separately, after the local pipe. Never pass content or identities.
enum class CastMetric {
  capture, complete, idle, no_image, capture_other, capture_queue, replaced, capture_reject,
  picked, refresh, convert, convert_us, convert_max_us, submit, submitted, encoder_drop,
  encoder_error, inflight_max, encoded, encoded_bytes, idr, probe, encoded_pts_us, output_reject,
  deferred, capture_age_max_us, snapshot, vt_wait, vt_wait_us, vt_wait_max_us, vt_callback,
  await_key, submit_max_us, encode_max_us, stale, retimed,
  sink_in, queue_in, queue_bytes, queue_probe, queue_reject, queue_evict, queue_out,
  queue_depth, queue_peak, queue_wait_max_us, pipe_write, pipe_peak_bytes, pipe_reject,
  plan_fps, target_bps, revision, generation, suspended, probing, rebuild, plan_changes,
  applied_fps, applied_bps, applied_revision, applied_generation, apply_status, applied_changes,
  width, height, bits, rebind, rebound, retained,
  // First failed macOS enqueue check per original rejection. Retries count only as stale.
  mac_reject_pts_nonnumeric, mac_reject_boundary, mac_reject_scope, mac_reject_lower_invalid,
  mac_reject_now_invalid, mac_reject_obtained_invalid, mac_reject_obtained_after_now,
  mac_reject_source_invalid, mac_reject_source_before_lower, mac_reject_source_after_obtained,
  mac_reject_displayed_invalid, mac_reject_displayed_before_lower, mac_reject_displayed_after_obtained,
  mac_reject_startup_accepted, mac_reject_startup_pending, mac_reject_snapshot_pending,
  mac_reject_snapshot_expired, mac_reject_pending_pts, mac_reject_display_floor, mac_reject_no_bound,
  // Source skew at first observation, independent of rejection. Round up once
  // into disjoint, upper-inclusive buckets. Shot and mac_both_ahead are subsets.
  source_ahead_le1ms, source_ahead_le5ms, source_ahead_le17ms, source_ahead_le34ms, source_ahead_le100ms,
  source_ahead_gt100ms, source_ahead_max_us, source_ahead_invalid,
  // macOS capture, deferral and submission. Display skew can overlap source skew.
  mac_display_ahead_le1ms, mac_display_ahead_le5ms, mac_display_ahead_le17ms, mac_display_ahead_le34ms,
  mac_display_ahead_le100ms, mac_display_ahead_gt100ms, mac_display_ahead_max_us, mac_both_ahead,
  mac_shot_reject, mac_shot_ahead, mac_replace_pending, mac_replace_defer, mac_replace_newer,
  mac_stale_retry, mac_stale_pending, mac_stale_source, mac_stale_start, mac_stale_timeline, mac_stale_plan,
  mac_stale_context, mac_stale_order, mac_stale_display, mac_stale_snapshot, mac_stale_approval,
  mac_stale_refresh, mac_stale_pace, mac_stale_pixel, mac_stale_pts_floor, mac_stale_gate,
  mac_stale_defer_plan, mac_stale_defer_input, mac_stale_defer_bound, mac_hold_plan, mac_hold_proof,
  mac_hold_pace, mac_hold_admission, mac_hold_reconfigure, mac_pre_cutoff, mac_approval_fallback,
  mac_floor_early_max_us, mac_retime_max_us, mac_display_ahead_invalid,
  // Windows capture, one-shot subset, conversion and submission.
  win_shot_capture, win_shot_queue, win_shot_picked, win_shot_reject, win_shot_convert, win_shot_ahead,
  win_queue_full, win_coalesced, win_reject_closed, win_reject_expired, win_reject_enqueue,
  win_reject_clear, win_reject_suspended, win_reject_superseded, win_reject_bad_time, win_reject_ahead,
  win_reject_floor, win_reject_order, win_reject_stamp, win_reject_geometry, win_reject_texture,
  win_reject_profile, win_reject_newer, win_reject_gate, win_reject_history, win_reject_conversion,
  win_reject_unconsumed, win_reject_cancel, win_reject_clock, win_floor_changes, win_floor_early_max_us,
  win_pick_evidence, win_pick_scope, win_pick_start, win_pick_timeline, win_pick_resolution, win_pick_slot,
  win_slot_early_max_us, win_pick_pts_floor, win_retime_max_us, win_tick_trunc, win_pre_plan, win_pre_gate,
  win_pre_tag, win_convert_error, win_post_shot, win_apply_block, win_post_plan, win_post_gate,
  win_cadence_pts, win_cadence_wall, win_cadence_both, win_pts_early_max_us, win_wall_early_max_us,
  win_stage_race, win_stage_error, win_protection, win_repeat_try, win_repeat_block, win_retry_try,
  win_retry_submit,
  // Of the original source-ahead frames, count first enqueue and first encoder
  // acceptance once each, even if deferred, retried or repeated in a later second.
  source_ahead_queue, source_ahead_submit,
  // Receiving boundary and native player. A successful submission is not a
  // physical display measurement. Repaints of a frame are counted separately.
  received, received_bytes, received_pts_us, rx_queue, rx_reject, rx_evict,
  decode, decoded, hardware, software, decode_error, decoded_pts_us, selected,
  selected_pts_us, late_drop, presented, redraw, busy, occluded, render_error,
  gate_drop, pending_max, render_submit, render_complete,
  count
};

// Durations only, in positive microseconds rounded up by the native caller.
// Missing / invalid samples are not observations in the first bucket.
inline constexpr CastMetric cast_source_ahead_bucket(std::uint64_t us) noexcept {
  if (!us) return CastMetric::source_ahead_invalid;
  if (us <= 1'000) return CastMetric::source_ahead_le1ms;
  if (us <= 5'000) return CastMetric::source_ahead_le5ms;
  if (us <= 17'000) return CastMetric::source_ahead_le17ms;
  if (us <= 34'000) return CastMetric::source_ahead_le34ms;
  if (us <= 100'000) return CastMetric::source_ahead_le100ms;
  return CastMetric::source_ahead_gt100ms;
}

inline constexpr CastMetric cast_display_ahead_bucket(std::uint64_t us) noexcept {
  if (!us) return CastMetric::mac_display_ahead_invalid;
  if (us <= 1'000) return CastMetric::mac_display_ahead_le1ms;
  if (us <= 5'000) return CastMetric::mac_display_ahead_le5ms;
  if (us <= 17'000) return CastMetric::mac_display_ahead_le17ms;
  if (us <= 34'000) return CastMetric::mac_display_ahead_le34ms;
  if (us <= 100'000) return CastMetric::mac_display_ahead_le100ms;
  return CastMetric::mac_display_ahead_gt100ms;
}

enum class CastOp { add, peak, last };
struct CastPoint {
  CastMetric metric;
  std::uint64_t value{1};
  CastOp op{CastOp::add};
};

// Optional per attempt. The production implementation samples the clock and
// logging generation once for a whole observation, even across worker threads.
// Media paths never perform logging I/O or wait for the diagnostics sink.
class CastTrace {
 public:
  virtual ~CastTrace() = default;
  [[nodiscard]] virtual bool active() const noexcept = 0;
  virtual void add(CastMetric, std::uint64_t value = 1) noexcept = 0;
  virtual void peak(CastMetric, std::uint64_t value) noexcept = 0;
  virtual void last(CastMetric, std::uint64_t value) noexcept = 0;
  // Called at the original media gate, which can close off the GUI thread.
  // Freeze counters only. Polling and the last delivery belong to the owner.
  virtual void seal() noexcept {}
  virtual void batch(std::initializer_list<CastPoint> values) noexcept {
    for (auto point : values) {
      switch (point.op) {
        case CastOp::add: add(point.metric, point.value); break;
        case CastOp::peak: peak(point.metric, point.value); break;
        case CastOp::last: last(point.metric, point.value); break;
      }
    }
  }
};

}  // namespace hdrshot

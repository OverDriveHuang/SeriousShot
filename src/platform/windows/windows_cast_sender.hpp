#pragma once

#include "windows_cast_admission.hpp"
#include "windows_cast_sender_hevc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace hdrshot::windows_cast {

inline constexpr std::uint64_t early_by_us(std::int64_t due_ns, std::int64_t actual_ns) noexcept {
  if (due_ns <= actual_ns) return 0;
  const auto gap = static_cast<std::uint64_t>(due_ns) - static_cast<std::uint64_t>(actual_ns);
  return gap / 1000 + (gap % 1000 != 0);
}

// One actual call to accept_frame, after the worker has a picture or a
// repeat due. A repeat never contributes to the picked-picture breakdown.
class FrameTiming {
 public:
  FrameTiming(CastTrace* trace, bool repeat) noexcept : trace_(trace), repeat_(repeat) {
    if (trace_ && repeat_) trace_->add(CastMetric::win_repeat_try);
  }

  void blocked(CastMetric reason) const noexcept {
    if (trace_) trace_->add(repeat_ ? CastMetric::win_repeat_block : reason);
  }

  void before_slot(std::chrono::nanoseconds due, std::chrono::nanoseconds pts) const noexcept {
    if (!trace_) return;
    if (repeat_) return blocked(CastMetric::win_pick_slot);
    trace_->batch({{CastMetric::win_pick_slot},
                   {CastMetric::win_slot_early_max_us, early_by_us(due.count(), pts.count()), CastOp::peak}});
  }

  void submitting(std::chrono::nanoseconds pts) const noexcept {
    if (trace_ && pts.count() % 100) trace_->add(CastMetric::win_tick_trunc);
  }

 private:
  CastTrace* trace_;
  bool repeat_;
};

// Only the recording worker schedules live frames. Select before consuming
// the WGC queue; neither conversion time nor an old source PTS can veto the
// chosen slot. The encoder's 100 ns timebase sets the rounding grid.
struct LiveCadence {
  using Point = std::chrono::steady_clock::time_point;
  Point next{}, refresh{}, last_commit{};

  void configure(int fps, Point now, bool reset = false) {
    if (reset) *this = {};
    if (fps == fps_) return;
    if (fps != 15 && fps != 30 && fps != 60) throw std::logic_error("Invalid live cadence");
    if (anchor_) {
      // A rate change takes effect at the next available boundary. A
      // faster plan need not wait out the old, longer frame period.
      next = std::min(next, std::max(now, last_pick_ + period(1, fps)));
      anchor_.reset();
    }
    fps_ = fps;
  }

  [[nodiscard]] bool ready(Point now) const { return now >= next; }

  static std::chrono::nanoseconds after_approval(std::chrono::nanoseconds pts,
                                                 std::chrono::nanoseconds boundary) {
    using namespace std::chrono;
    return std::max(pts, duration_cast<nanoseconds>(ceil<microseconds>(boundary)));
  }

  [[nodiscard]] Point refresh_due(const CastVideoPlan& plan, bool waiting_for_capture) const {
    return waiting_for_capture && !moonlight_continuity(plan)
        ? std::max(refresh, last_commit + std::chrono::milliseconds(500)) : refresh;
  }
  void committed(Point selected, Point finished) {
    using namespace std::chrono;
    if (!anchor_) anchor_ = selected;
    // Compute the first slot strictly after selection from the original
    // anchor. Skip empty slots in O(1), without accumulating integer drift.
    const auto elapsed = selected - *anchor_;
    const auto whole = duration_cast<seconds>(elapsed);
    const auto ticks = duration_cast<Tick>(elapsed - whole).count();
    const auto slot = ((ticks + 1) * fps_ + ticks_per_second - 1) / ticks_per_second;
    next = *anchor_ + whole + period(slot, fps_);
    last_pick_ = selected;
    last_commit = finished;
    refresh = finished + milliseconds(250);
  }
  [[nodiscard]] Point presentation(Point source, CastTrace* trace = nullptr) const {
    const auto at = std::max(next, source);
    if (trace && at != source) {
      const auto delta = early_by_us(at.time_since_epoch().count(), source.time_since_epoch().count());
      trace->batch({{CastMetric::retimed}, {CastMetric::win_retime_max_us, delta, CastOp::peak}});
    }
    return at;
  }

 private:
  static constexpr std::int64_t ticks_per_second = 10'000'000;
  using Tick = std::chrono::duration<std::int64_t, std::ratio<1, ticks_per_second>>;
  static constexpr Tick period(std::int64_t slot, int fps) {
    return Tick{slot * ticks_per_second / fps};
  }
  int fps_{};
  std::optional<Point> anchor_;
  Point last_pick_{};
};

// Capture, encoding, plan receipts and PCM run on the recording worker.
// Stop, protection loss, pause and audio revocation can cross threads.
// Never hold the submission lock across GPU work, conversion or device I/O.
class Sender {
 public:
  explicit Sender(std::shared_ptr<CastSink> sink)
      : sink_(std::move(sink)), trace_(sink_ ? sink_->trace() : nullptr), audio_control_(sink_) {}
  ~Sender() {
    close();
    // A live stop does not drain delayed frames or send retirement receipts.
    if (trace_ && !pending_.empty()) trace_->add(CastMetric::encoder_drop, pending_.size());
  }

  [[nodiscard]] const std::shared_ptr<CastTrace>& trace() const noexcept { return trace_; }

  void set_protection_probe(std::function<bool()> probe) { probe_ = std::move(probe); }

  [[nodiscard]] bool active() const {
    std::lock_guard lock(mutex_);
    return bool(sink_);
  }

  void require_protection() {
    std::unique_lock lock(mutex_);
    require_protection_locked(lock);
  }

  void close() noexcept {
    std::unique_lock lock(mutex_);
    close_locked(lock);
  }

  void lose_protection() noexcept {
    std::unique_lock lock(mutex_);
    close_locked(lock, true);
  }

  void pause() {
    std::lock_guard lock(mutex_);
    paused_ = true;
    ready_generation_ = 0;
  }

  void resume(std::int64_t pts_us) {
    std::lock_guard lock(mutex_);
    floor_us_ = pts_us;
    paused_ = false;
    next_idr_ = 0;
  }

  [[nodiscard]] std::optional<LiveCadence::Point> first_idr_at() const {
    std::lock_guard lock(mutex_);
    return first_idr_;
  }

  [[nodiscard]] CastVideoPlan configure(int w, int h, CastPreference preference, CastFrameRate rate) {
    std::unique_lock lock(mutex_);
    require_protection_locked(lock);
    if (ceiling_ || !sink_ || !sink_->configure_video(w, h, preference, rate))
      throw std::runtime_error("Cast configuration unavailable");
    ceiling_ = static_cast<int>(rate);
    const auto initial = plan_locked();
    if (initial.revision != 1 || initial.generation != 1 || initial.admission_revision ||
        initial.suspended || initial.rebuild ||
        !initial.request_idr || initial.fps != ceiling_ || initial.target_bps != initial.peak_bps)
      throw std::runtime_error("Invalid initial cast plan");
    return initial;
  }

  [[nodiscard]] std::optional<CastVideoPlan> freeze(bool resuming = false) {
    std::unique_lock lock(mutex_);
    if (!sink_ || (paused_ && !resuming)) return {};
    require_protection_locked(lock);
    return plan_locked();
  }

  // SSC2 may submit a surface using the exact approval it satisfied while
  // another viewer joins. Legacy, source changes and probes keep their fences.
  [[nodiscard]] bool eligible(const CastVideoPlan& frozen, const CaptureEvidence* evidence = nullptr) {
    std::unique_lock lock(mutex_);
    if (!sink_ || paused_) return false;
    require_protection_locked(lock);
    return eligible_locked(frozen, evidence);
  }

  [[nodiscard]] bool accepted_capture(std::uint64_t generation, std::uint64_t capture_revision) const {
    std::lock_guard lock(mutex_);
    return capture_revision && capture_revision == accepted_capture_ && generation &&
           generation == source_generation_locked();
  }

  // Capture worker only, just like stage_input and video. A delayed
  // encoder can still promote this surface when another input arrives.
  [[nodiscard]] bool pending_capture(std::uint64_t generation, std::uint64_t capture_revision) const {
    return capture_revision && std::ranges::any_of(pending_, [&](const auto& input) {
      return input.plan.generation == generation && input.capture_revision == capture_revision;
    });
  }

  // Capture worker only. Repeating the newest independently verified input
  // can advance a delayed encoder without letting an older origin follow it.
  [[nodiscard]] bool reusable_capture(const CastVideoPlan& plan, std::uint64_t capture_revision) const {
    std::lock_guard lock(mutex_);
    return capture_revision && sink_ && !paused_ && !plan.suspended && !plan.probe && eligible_locked(plan) &&
           reusable_capture_locked(plan) == capture_revision;
  }

  // The encoder has been drained and destroyed. A new instance must provide
  // its own complete parameter sets and start on a fresh IDR.
  void retired() {
    discard_pending();
    access_ = HevcAccessUnits{cast_max_video_bytes};
    next_idr_ = 0;
    std::lock_guard lock(mutex_);
    ready_generation_ = 0;
  }

  void report(const CastVideoPlan& plan, CastVideoStatus status) {
    std::lock_guard lock(mutex_);
    if (!sink_) return;
    if (status != CastVideoStatus::dropped) ready_generation_ = 0;
    sink_->video_applied({plan.revision, plan.generation, 0, 0, 0, -1, status});
  }

  // A driver (notably oneVPL) can return an older packet while accepting a
  // new input. The entire plan and the settings used travel with the PTS.
  [[nodiscard]] std::optional<bool> stage_input(std::int64_t ticks, const CastVideoPlan& frozen,
                                                std::uint32_t target, std::uint32_t peak,
                                                std::uint64_t capture_revision,
                                                const CaptureEvidence* evidence = nullptr) {
    std::unique_lock lock(mutex_);
    if (!sink_ || paused_) return {};
    require_protection_locked(lock);
    // A stop or plan change can race the last surface check. Use one
    // snapshot to distinguish expiry from an invalid encoder submission.
    if (!eligible_locked(frozen, capture_revision == frozen.admission_revision ? evidence : nullptr)) return {};
    const auto reusable_tag = reusable_capture_locked(frozen);
    const bool reusable = capture_revision && capture_revision == reusable_tag;
    if (pending_.size() >= 8 || (!pending_.empty() && pending_.back().ticks >= ticks))
      throw std::runtime_error("Invalid HEVC input order or excessive latency");
    if (target != frozen.target_bps || peak != frozen.peak_bps ||
        (capture_revision != frozen.admission_revision &&
         (capture_revision > frozen.admission_revision || !reusable)))
      throw std::runtime_error("Unverified HEVC settings or capture revision");
    if (moonlight_continuity(frozen) && capture_revision &&
        (capture_revision < reusable_tag || (evidence && !evidence->matches(frozen)) || (!reusable && !evidence)))
      throw std::runtime_error("Unverified HEVC capture source");
    bool force = ticks >= next_idr_ || frozen.request_idr;
    if (moonlight_continuity(frozen)) {
      force = force || ready_generation_ != frozen.generation;
    } else {
      // The original path retries its fresh-picture IDR request until a
      // new surface is accepted under that admission revision.
      force = force || capture_revision != frozen.admission_revision || last_input_tag_ != capture_revision ||
              (capture_revision && !reusable);
    }
    pending_.push_back({ticks, frozen, target, peak, force, capture_revision});
    if (trace_) trace_->peak(CastMetric::inflight_max, pending_.size());
    last_input_tag_ = capture_revision;
    if (force) next_idr_ = ticks + 10'000'000;
    return force;
  }

  void video(std::int64_t ticks, View encoded, const SpsValidator& validate_sps = {}) {
    const auto pts = ticks / 10;
    if (ticks < 0 || pts <= last_us_ || (last_us_ < 0 && ticks != 0) ||
        pending_.empty() || ticks != pending_.front().ticks)
      throw std::runtime_error("Unexpected HEVC timestamp");
    const auto input = pending_.front();
    auto unit = moonlight_continuity(input.plan) ? access_.push(encoded, validate_sps, true) : access_.push(encoded);
    if (input.force && !unit.idr) throw std::runtime_error("Missing requested HEVC IDR");
    pending_.pop_front();
    last_us_ = pts;
    const auto& plan = input.plan;
    if (trace_) {
      const CastPoint bytes{CastMetric::encoded_bytes, unit.bytes.size()};
      const CastPoint stamp{CastMetric::encoded_pts_us, static_cast<std::uint64_t>(pts), CastOp::last};
      if (plan.probe && unit.idr)
        trace_->batch({{CastMetric::encoded}, bytes, stamp, {CastMetric::idr}, {CastMetric::probe}});
      else if (plan.probe || unit.idr)
        trace_->batch({{CastMetric::encoded}, bytes, stamp, {plan.probe ? CastMetric::probe : CastMetric::idr}});
      else
        trace_->batch({{CastMetric::encoded}, bytes, stamp});
    }
    // Include protection failures. Once video() is entered the sink owns rejection accounting.
    struct OutputGate {
      CastTrace* trace;
      ~OutputGate() { if (trace) trace->add(CastMetric::output_reject); }
    } gate{trace_.get()};
    std::unique_lock lock(mutex_);
    if (!sink_ || paused_ || pts < floor_us_) return;
    require_protection_locked(lock);
    const auto current = sink_->video_plan();
    if (plan.generation != current.generation || moonlight_continuity(plan) != moonlight_continuity(current))
      return;
    const bool shared = moonlight_continuity(plan);
    if (shared && !unit.idr && (ready_generation_ != plan.generation || recovering_generation_ == plan.generation))
      return;
    // The shared queue validates this acknowledgement against its first
    // accepted output for the revision. A rejected AU proves nothing, and
    // a probe is accepted for local accounting only.
    if (plan.generation == ready_generation_ && input.capture_revision < accepted_capture_) {
      // QSV can return a fallback after a newer picture was accepted.
      // Discard it and never depend on its concealed reference chain.
      lose_reference(plan);
      return;
    }
    if (shared && input.capture_revision != plan.admission_revision &&
        (ready_generation_ != plan.generation || input.capture_revision != accepted_capture_)) {
      // A repeat of an in-flight origin depends on that origin's earlier
      // admission. If it failed, this later plan cannot certify its pixels.
      lose_reference(plan);
      return;
    }
    gate.trace = nullptr;
    const bool accepted = sink_->video(plan, pts, unit.idr, unit.bytes, input.capture_revision);
    if (accepted && reported_ != plan.revision) {
      sink_->video_applied({plan.revision, plan.generation, input.target, input.peak, plan.fps, pts,
                            CastVideoStatus::applied});
      reported_ = plan.revision;
    }
    if (!accepted || plan.suspended || plan.probe) {
      if (!accepted && !plan.probe) lose_reference(plan);
      return;
    }
    if (unit.idr) {
      if (!first_idr_) first_idr_ = std::chrono::steady_clock::now();
      // Only the first accepted IDR of a new source epoch is a barrier.
      // Late audio for a periodic IDR in the same epoch is still playable.
      if (ready_generation_ != plan.generation) floor_us_ = std::max(floor_us_, pts);
      ready_generation_ = plan.generation;
      if (shared) {
        recovering_generation_ = 0;
        next_idr_ = std::max(next_idr_, ticks + 10'000'000);
      }
    }
    if (unit.idr || shared) accepted_capture_ = input.capture_revision;
  }

  [[nodiscard]] std::uint64_t source_generation() const {
    std::lock_guard lock(mutex_);
    return source_generation_locked();
  }

  [[nodiscard]] bool can_send_audio() const { return source_generation() != 0; }

  [[nodiscard]] bool revoke_audio(std::uint64_t through) noexcept {
    // Revocation must not queue behind a video packet scan/copy or a
    // protection probe. The queue rechecks its own watermark under its
    // admission lock even if an audio callback already read the old value.
    auto previous = revoked_.load();
    while (previous < through && !revoked_.compare_exchange_weak(previous, through)) {}
    auto control = audio_control_.load();
    if (control && control->revoke_audio(std::max(previous, through))) return true;
    close();
    return false;
  }

  void audio_state(std::uint64_t revision, std::int64_t pts_us, std::uint8_t mask) {
    std::unique_lock lock(mutex_);
    if (!sink_ || revision <= revoked_ || revision <= mix_revision_) return;
    if (mask > 3 || pts_us < 0) throw std::runtime_error("Invalid mix state");
    require_protection_locked(lock);
    mix_revision_ = revision;
    enabled_ = mask != 0;
    sink_->audio_state(revision, pts_us, mask);
  }

  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts_us,
             std::int64_t capture_floor_us, std::span<const std::int16_t> stereo) {
    if (stereo.empty() || stereo.size() % 2 || stereo.size() > cast_max_audio_frames * 2 ||
        capture_floor_us < 0 || capture_floor_us > pts_us)
      throw std::runtime_error("Invalid PCM batch");
    std::unique_lock lock(mutex_);
    if (!generation || revision <= revoked_ || revision != mix_revision_ || !enabled_ ||
        pts_us < floor_us_ || generation != source_generation_locked()) return;
    require_protection_locked(lock);
    sink_->audio(generation, revision, pts_us, capture_floor_us, stereo);
  }

 private:
  struct Input {
    std::int64_t ticks;
    CastVideoPlan plan;
    std::uint32_t target, peak;
    bool force;
    std::uint64_t capture_revision;
  };

  // Caller owns the worker's pending queue. An older-tag repeat submitted
  // under a later plan can never serve as fresh evidence for that tag.
  std::uint64_t reusable_capture_locked(const CastVideoPlan& plan) const {
    auto newest = ready_generation_ == plan.generation ? accepted_capture_ : 0;
    if (moonlight_continuity(plan)) {
      for (const auto& input : pending_) {
        if (input.plan.generation == plan.generation && input.ticks / 10 >= floor_us_ &&
            input.capture_revision == input.plan.admission_revision)
          newest = std::max(newest, input.capture_revision);
      }
    }
    return newest;
  }

  void lose_reference(const CastVideoPlan& plan) {
    next_idr_ = 0;
    if (moonlight_continuity(plan)) recovering_generation_ = plan.generation;
  }

  void discard_pending() {
    while (!pending_.empty()) {
      report(pending_.front().plan, CastVideoStatus::dropped);
      pending_.pop_front();
      if (trace_) trace_->add(CastMetric::encoder_drop);
    }
  }

  bool eligible_locked(const CastVideoPlan& frozen, const CaptureEvidence* evidence = nullptr) const {
    auto current = plan_locked();
    if (current.revision == frozen.revision) {
      current.request_idr = frozen.request_idr;
      return current == frozen;
    }
    if (current.suspended || frozen.suspended || current.revision <= frozen.revision ||
        current.generation != frozen.generation || moonlight_continuity(current) != moonlight_continuity(frozen))
      return false;
    if (current.admission_revision == frozen.admission_revision) return true;
    return evidence && moonlight_continuity(frozen) && ready_generation_ == frozen.generation &&
           frozen.admission_revision && frozen.admission_revision < current.admission_revision &&
           evidence->matches(frozen) && frozen.admission_revision >= accepted_capture_;
  }

  CastVideoPlan plan_locked() const {
    const auto p = sink_->video_plan();
    const bool idle = p.suspended && !p.probe;
    if (!p.revision || !p.generation || p.admission_revision > p.revision || (p.probe && !p.suspended) ||
        (idle && (p.fps || p.target_bps || p.peak_bps || p.rebuild)) ||
        (!idle && ((p.fps != 15 && p.fps != 30 && p.fps != 60) || p.fps > ceiling_ ||
                   !p.target_bps || p.target_bps > p.peak_bps || p.target_bps % 1000 || p.peak_bps % 1000)))
      throw std::runtime_error("Invalid cast rate plan");
    return p;
  }

  std::uint64_t source_generation_locked() const {
    if (!sink_ || paused_ || !ready_generation_) return 0;
    const auto plan = sink_->video_plan();
    return !plan.suspended && !plan.probe && plan.generation == ready_generation_ ? plan.generation : 0;
  }

  void require_protection_locked(std::unique_lock<std::mutex>& lock) {
    try {
      if (probe_ && probe_()) return;
    } catch (...) {
      // Invalidations and native query failures both latch the gate closed.
    }
    close_locked(lock, true);
    throw std::runtime_error("Window capture exclusion unavailable");
  }

  void close_locked(std::unique_lock<std::mutex>& lock, bool protection_lost = false) noexcept {
    auto sink = std::move(sink_);
    if (!sink) return;
    if (protection_lost && trace_) trace_->add(CastMetric::win_protection);
    // Keep the independent audio revocation route live until the transport
    // has latched shutdown. A concurrent close must also wait for that latch.
    try {
      sink->close();
    } catch (...) {
      // Ingress stays closed even if the transport failed during shutdown.
    }
    audio_control_.store(nullptr);
    lock.unlock();
  }

  mutable std::mutex mutex_;
  std::function<bool()> probe_ = [] { return true; };
  std::shared_ptr<CastSink> sink_;
  const std::shared_ptr<CastTrace> trace_;
  std::atomic<std::shared_ptr<CastSink>> audio_control_;
  std::atomic<std::uint64_t> revoked_{};
  std::optional<LiveCadence::Point> first_idr_;
  bool paused_{}, enabled_{};
  std::uint64_t ready_generation_{}, recovering_generation_{}, accepted_capture_{}, last_input_tag_{}, reported_{},
      mix_revision_{};
  int ceiling_{};
  std::int64_t floor_us_{}, last_us_{-1}, next_idr_{};
  std::deque<Input> pending_;
  HevcAccessUnits access_{cast_max_video_bytes};
};

}  // namespace hdrshot::windows_cast

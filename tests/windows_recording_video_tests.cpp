#include "platform/windows/windows_recording_video.hpp"
#include "platform/windows/windows_recording_video_detail.hpp"
#include "platform/windows/windows_recording_video_refresh.hpp"
#include "platform/windows/windows_recording_video_amf_vui.hpp"

#include "platform/windows/windows_recording_wake.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

using namespace hdrshot::windows_recording_video_detail;
using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* name) {
  if (condition) return;
  std::cerr << name << '\n';
  std::exit(1);
}

struct SyntheticPool {
  std::int64_t ticks;
  struct Frame {
    std::int64_t ticks;
    explicit operator bool() const noexcept { return true; }
    auto SystemRelativeTime() const noexcept {
      return std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>{ticks};
    }
  };
  Frame TryGetNextFrame() const noexcept { return {ticks}; }
};

using LiveQueue = CaptureQueue<SyntheticPool::Frame>;

bool receive_at(LiveQueue& queue, std::int64_t ticks, CaptureTime received, std::optional<CaptureTime> expires = {}) {
  return queue.receive(SyntheticPool{ticks}, expires, [=] { return received; });
}

void check_capture_metrics() {
  using namespace hdrshot;
  struct Trace final : CastTrace {
    int batches{};  // Only actual acquisition batches.
    std::uint64_t counts[static_cast<std::size_t>(CastMetric::count)]{};
    std::uint64_t& operator[](CastMetric m) noexcept { return counts[static_cast<std::size_t>(m)]; }
    bool active() const noexcept override { return true; }
    void add(CastMetric m, std::uint64_t n) noexcept override { (*this)[m] += n; }
    void peak(CastMetric m, std::uint64_t n) noexcept override {
      if (n > (*this)[m]) (*this)[m] = n;
    }
    void last(CastMetric, std::uint64_t) noexcept override {}
    void batch(std::initializer_list<CastPoint> points) noexcept override {
      using M = CastMetric;
      std::uint64_t batch_counts[static_cast<std::size_t>(M::count)]{};
      auto value = [&](M key) -> std::uint64_t& { return batch_counts[static_cast<std::size_t>(key)]; };
      std::uint64_t reasons{}, buckets{};
      for (auto p : points) {
        require(p.metric >= M::capture && p.metric < M::count && p.value && !value(p.metric),
                "no placeholder, duplicate or zero observations");
        value(p.metric) = p.value;
        if (p.metric >= M::win_reject_closed && p.metric <= M::win_reject_clock) reasons += p.value;
        if (p.metric >= M::source_ahead_le1ms && p.metric <= M::source_ahead_gt100ms) buckets += p.value;
      }
      require(value(M::capture_reject) == reasons &&
              value(M::replaced) == value(M::win_queue_full) + value(M::win_coalesced),
              "one cause per rejection or replacement in this exact batch");
      require(!value(M::win_reject_ahead) && !!buckets == !!value(M::source_ahead_max_us) &&
              !!value(M::win_reject_floor) == !!value(M::win_floor_early_max_us) &&
              value(M::source_ahead_queue) == (value(M::capture_queue) ? buckets : 0) &&
              value(M::win_shot_ahead) == (value(M::win_shot_capture) ? buckets : 0),
              "measure skew once on read, independently of the actual rejection");
      if (value(M::capture)) {
        ++batches;
        require(value(M::capture) == 1 &&
                value(M::complete) + value(M::no_image) + value(M::capture_other) == 1 &&
                value(M::complete) == value(M::capture_queue) + reasons &&
                value(M::win_shot_queue) == (value(M::win_shot_capture) ? value(M::capture_queue) : 0) &&
                value(M::win_shot_reject) == (value(M::win_shot_capture) ? reasons : 0),
                "read and outcome including one-shot subset form one batch");
      }
      CastTrace::batch(points);
    }
  };
  struct Pool {
    int frame;
    int TryGetNextFrame() const {
      if (frame < 0) throw 1;
      return frame;
    }
  };
  CaptureQueue<int> main, shot;
  main.trace = shot.trace = std::make_shared<Trace>();
  auto& m = static_cast<Trace&>(*main.trace);
  require(!main.receive(Pool{0}) && !shot.receive(Pool{1}, RecordingClock::now()), "empty vs expired");
  for (int i = 1; i <= 4; ++i) require(main.receive(Pool{i}), "capture entry");
  require(!main.idle_after_discard([](const auto& sample) { return sample.frame <= 3; }), "discard stale");
  const auto expires = RecordingClock::now() + 60s;
  require(shot.receive(Pool{5}, expires) && !shot.receive(Pool{6}, expires), "one-shot trace");
  require(main.receive(Pool{-1}) && !main.receive(Pool{7}), "fault then closed");
  main.close();
  shot.close();
  require(m.batches == 7 && m[CastMetric::capture] == 7 && m[CastMetric::complete] == 5 &&
          m[CastMetric::no_image] == 1 && m[CastMetric::capture_other] == 1, "one result per actual read");
  require(m[CastMetric::capture_queue] == 5 && m[CastMetric::replaced] == 1 &&
          m[CastMetric::capture_reject] == 4, "replacement, stale and close discard");
  using M = CastMetric;
  require(m[M::win_queue_full] == 1 && !m[M::win_coalesced] &&
          m[M::win_reject_superseded] == 2 && m[M::win_reject_clear] == 2 &&
          m[M::win_shot_capture] == 1 && m[M::win_shot_queue] == 1 && m[M::win_shot_reject] == 1,
          "one-shot close identified even after acquisition completed");
  struct BadMove {
    BadMove() = default;
    BadMove(BadMove&&) { throw 2; }
    explicit operator bool() const noexcept { return true; }
  };
  struct BrokenPool {
    BadMove TryGetNextFrame() const { return {}; }
  };
  CaptureQueue<BadMove> broken;
  broken.trace = main.trace;
  require(broken.receive(BrokenPool{}) && broken.pending.empty() && m.batches == 8 &&
          m[CastMetric::capture] == 8 && m[CastMetric::complete] == 6 &&
          m[CastMetric::capture_queue] == 5 && m[CastMetric::capture_other] == 1 &&
          m[CastMetric::capture_reject] == 5, "push failure after a successful acquisition");
  CaptureQueue<BadMove> full;
  full.trace = main.trace;
  full.pending.resize(3);
  require(full.receive(BrokenPool{}) && full.pending.size() == 3 && m.batches == 9 &&
          m[M::win_reject_enqueue] == 2 && m[M::replaced] == 1 && m[M::win_queue_full] == 1 &&
          m[M::capture_reject] == 6, "a failed move cannot evict a usable sample");
  CaptureQueue<int> closing;
  struct ClosingPool {
    CaptureQueue<int>& queue;
    int TryGetNextFrame() const { queue.closed = true; return 9; }
  };
  closing.trace = main.trace;
  require(!closing.receive(ClosingPool{closing}, expires) && m.batches == 10 &&
          m[M::win_reject_closed] == 1 && m[M::win_shot_reject] == 2 && m[M::win_shot_capture] == 2,
          "close during fetch is a rejected complete shot");
  require(arrival_rejection(true, expires, expires).reason == M::win_reject_closed &&
          arrival_rejection(false, expires, expires).reason == M::win_reject_expired &&
          !arrival_rejection(false, expires - 1ns, expires), "close before expiry, exclusive deadline");

  CaptureQueue<int> primary;
  primary.trace = main.trace;
  primary.pending.push_back({-1, CaptureTime{1ms}});
  primary.pending.push_back({1, CaptureTime{1ms}});
  primary.pending.push_back({10'001, CaptureTime{1ms}});
  require(!primary.idle_after_discard([](const auto& sample) {
            return primary_discard(sample.frame, 0, sample.received, CaptureTime{1ms});
          }) && m[M::win_reject_superseded] == 3 && !m[M::win_reject_ahead] &&
          m[M::win_reject_floor] == 1 && m[M::win_floor_early_max_us] == 1'000,
          "valid leading primary preempts supplemental capture");
  primary.pending.resize(2);
  primary.discard(M::win_reject_suspended);
  require(m[M::win_reject_suspended] == 2 && m[M::win_shot_reject] == 2, "suspended primary discard");
  const CaptureTime at{1s};
  for (auto ticks : {10'000, 10'001, 50'000, 50'001, 170'000, 170'001,
                     340'000, 340'001, 1'000'000, 1'000'001}) {
    LiveQueue one;
    one.live = true;
    one.trace = primary.trace;
    require(receive_at(one, 10'000'000 + ticks, at, at + 500ms), "first shot can lead callback QPC");
  }
  require(m[M::source_ahead_le1ms] == 1 && m[M::source_ahead_le5ms] == 2 &&
          m[M::source_ahead_le17ms] == 2 && m[M::source_ahead_le34ms] == 2 &&
          m[M::source_ahead_le100ms] == 2 && m[M::source_ahead_gt100ms] == 1 &&
          m[M::source_ahead_max_us] == 100'001 && m[M::win_shot_ahead] == 10 &&
          m[M::source_ahead_queue] == 10 && m[M::win_shot_reject] == 2 && !m[M::win_reject_ahead],
          "upper-inclusive observations and queued shot subset");
  LiveQueue skew;
  skew.live = true;
  skew.trace = primary.trace;
  skew.floor = at + 1ns;
  require(!receive_at(skew, 10'048'240, at) && receive_at(skew, 10'048'240, at + 1ns) &&
          !receive_at(skew, 10'048'240, at + 2ns) && !receive_at(skew, INT64_MAX, at + 3ns),
          "real floor and order rejections can overlap positive skew");
  skew.close();
  require(m[M::source_ahead_le5ms] == 5 && m[M::source_ahead_queue] == 11 &&
          m[M::win_reject_floor] == 2 && m[M::win_reject_order] == 1 && m[M::win_reject_bad_time] == 1 &&
          m[M::win_shot_ahead] == 10, "post-queue discard does not double count skew");
  primary.reject_shot({M::win_reject_conversion, ShotConversion::Stage::prepare});
  primary.reject_shot({M::win_reject_conversion, ShotConversion::Stage::run});
  primary.reject_shot({M::win_reject_history, ShotConversion::Stage::converted});
  primary.reject_shot({M::win_reject_conversion, ShotConversion::Stage::converted});
  require(m[M::win_shot_reject] == 6 && m[M::win_reject_conversion] == 3 &&
          m[M::win_convert_error] == 1 && m[M::win_reject_history] == 1 && m[M::win_post_shot] == 2,
          "separate staging, failed run and post-conversion veto");
}

void check_live_timestamps() {
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime first{100s};
  const auto start = media_ticks(first.time_since_epoch());
  hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
  for (const auto skew : {0, 1, 10'000, 48'240, 50'000}) {
    LiveQueue queue;
    queue.live = true;
    CaptureAdmission admission;
    require(admission.observe(plan, [] { return CaptureTime{}; }), "unnegotiated startup has no viewer gate");
    for (std::int64_t i = 0; i < 300; ++i) {
      const auto ticks = start + i * 10'000'000 / 30;
      const auto at = capture_point(ticks);
      require(receive_at(queue, ticks + skew, at), "leading WGC frame enters the same primary path");
      const auto& sample = queue.pending.front();
      const auto proof = admission.verify(capture_point(sample.ticks), sample.received, at, sample.sequence);
      require(proof && proof->matches(plan) && proof->original() == capture_point(ticks + skew) &&
              proof->effective() == at && sample.effective() == at && proof->ahead() == (skew != 0) &&
              proof->sequence() == static_cast<std::uint64_t>(i + 1), "bounded clock and untouched original");
      if (i == 0) {
        require(admission.renewal(plan, *proof).has_value(), "a lone cold-start picture can retry unchanged");
        require(capture_gap_us(proof->original(), proof->received()) == (skew + 9) / 10u,
                "ceil 100 ns ticks including the measured 4.824 ms lead");
      }
      queue.pending.clear();
    }
  }

  for (auto delay : {55ms, 200ms}) {
    LiveQueue queue;
    queue.live = true;
    require(receive_at(queue, start, first), "first valid primary");
    for (int i = 1; i <= 3; ++i)
      require(receive_at(queue, start + i * 160'000 + 48'240, first + i * 16ms), "later primary is ahead");
    require(queue.pending.size() == 3 && queue.pending.back().sequence == 4, "bounded before delayed poll");
    const auto latest = queue.pending.back();
    require(!receive_at(queue, INT64_MAX, first + 49ms) &&
            !receive_at(queue, INT64_MAX / 100 + 1, first + 50ms) &&
            !receive_at(queue, start - 1, first + 51ms) &&
            !receive_at(queue, latest.ticks, first + 52ms) &&
            queue.pending.front().sequence == 2 && queue.pending.back().sequence == 4,
            "invalid, reordered and duplicate timestamps cannot evict a good candidate");
    CaptureAdmission admission;
    require(admission.observe(plan, [] { return CaptureTime{}; }), "observe preflight");
    const auto proof = admission.verify(capture_point(latest.ticks), latest.received, first + delay, latest.sequence);
    require(proof && proof->effective() == first + 48ms && proof->ahead(), "poll sees the last change, not frame 1");
    require(receive_at(queue, INT64_MAX / 100, first + delay) &&
            !receive_at(queue, start + 540'000, first + delay + 1ms) &&
            receive_at(queue, media_ticks((first + delay + 1ms).time_since_epoch()), first + delay + 1ms),
            "a future sample fences older images at its callback, never beyond it");
    const auto& normal = queue.pending.back();
    require(admission.verify(capture_point(normal.ticks), normal.received, normal.received, normal.sequence) &&
            !admission.renewal(plan, *proof) && !receive_at(queue, normal.ticks - 1, normal.received + 1ms),
            "recovered trusted watermark blocks late replay and invalidates the older backup");
  }
  LiveQueue movie;
  require(receive_at(movie, INT64_MAX, first) && movie.pending.front().ticks == 0 &&
          movie.pending.front().sequence == 0, "movie callbacks leave WGC timestamps to the movie worker");
}

void check_primary_shot_order() {
  const CaptureTime floor{3s};
  const auto ticks = media_ticks(floor.time_since_epoch());
  LiveQueue main, shot;
  main.live = shot.live = true;
  main.floor = shot.floor = floor;
  shot.sequence = main.sequence;
  require(receive_at(shot, ticks + 100, floor + 10us, floor + 500ms) &&
          receive_at(main, ticks + 90, floor + 11us), "late older primary arrives while validating the shot");
  const auto candidate = shot.pending.front();
  require(main.select_shot(candidate.ticks, candidate.received, floor) && main.idle() &&
          !receive_at(main, ticks + 95, floor + 12us) && !receive_at(main, ticks + 100, floor + 12us),
          "a committed trusted shot rejects stale callbacks even during conversion");
  require(receive_at(main, ticks + 110, floor + 12us) && main.pending.front().sequence > candidate.sequence &&
          !main.select_shot(ticks + 105, floor + 12us, floor) && !main.idle(),
          "a newer primary preempts a shot using one local observation sequence");
  auto reason = hdrshot::CastMetric::count;
  require(!main.select_shot(ticks + 500, floor + 13us, floor, &reason) && !main.idle() &&
          reason == hdrshot::CastMetric::win_reject_newer,
          "future shot cannot supersede any valid primary");
  main.pending.clear();
  require(main.select_shot(ticks + 500, floor + 13us, floor) &&
          !receive_at(main, ticks + 120, floor + 14us) &&
          receive_at(main, ticks + 140, floor + 14us) &&
          !receive_at(main, ticks + 500, floor + 15us) &&
          !receive_at(main, ticks + 500, floor + 51us),
          "shot blocks older images and exact replay, including after a normal primary and QPC catch-up");
  main.pending.clear();
  require(!main.select_shot(ticks + 600, floor + 62us, floor + 1ns) &&
          receive_at(main, ticks + 550, floor + 63us),
          "mismatched request cannot advance the primary floor");
}

void check_replay_after_generation() {
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime received{100ms}, boundary{101ms}, returned{105ms};
  const auto original = received + 4824us;
  const auto stamp = media_ticks(original.time_since_epoch());
  for (bool from_shot : {false, true}) {
    LiveQueue main;
    main.live = true;
    CaptureAdmission gate;
    hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
    if (from_shot) plan.admission_revision = plan.revision;
    require(gate.observe(plan, [] { return CaptureTime{90ms}; }), "observe initial stream");
    main.floor = gate.floor();
    require(from_shot ? main.select_shot(stamp, received, main.floor) : receive_at(main, stamp, received),
            "the original lead is known before the boundary");
    const auto old = gate.verify(original, received, received, 1);
    main.pending.clear();
    plan.revision = plan.admission_revision = plan.generation = 2;
    plan.moonlight = true;
    require(old && gate.observe(plan, [&] { return boundary; }), "move to a real source boundary");
    main.floor = gate.floor();
    require(!receive_at(main, stamp, returned) && main.idle() &&
            !gate.verify(original, returned, returned, 2) && !gate.renewal(plan, *old),
            "a primary replay after QPC catches up cannot become new generation proof");
    RefreshRequest request;
    LiveQueue shot;
    shot.live = true;
    shot.sequence = main.sequence;
    require(request.claim(plan, gate.floor(), boundary), "new shot has its own deadline");
    shot.floor = request.lower;
    require(receive_at(shot, stamp, returned, request.expires) &&
            !main.select_shot(shot.pending.front().ticks, shot.pending.front().received, request.source_floor),
            "a fresh shot session cannot re-certify the known old sample");
    require(receive_at(main, stamp + 1, returned) && gate.verify(original + 100ns, returned, returned, 3),
            "a distinct post-boundary original remains available");
  }
}

void check_effective_order() {
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime initial{100ms}, received{130ms}, delayed{140ms};
  const auto leading = received + 4824us;
  const CaptureTime stale{110ms};
  LiveQueue main;
  main.live = true;
  main.floor = initial;
  hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
  plan.admission_revision = 1;
  plan.moonlight = true;
  CaptureAdmission gate;
  require(gate.observe(plan, [&] { return initial; }) &&
          receive_at(main, 1'000'000, initial) && gate.verify(initial, initial, initial, 1) &&
          receive_at(main, 1'348'240, received), "normal primary followed by a measured 4.824 ms lead");
  const auto latest = gate.verify(leading, received, received, 2);
  require(latest && !receive_at(main, 1'100'000, delayed) && main.pending.size() == 2 &&
          main.pending.back().effective() == received && !gate.verify(stale, delayed, delayed, 3),
          "a late older primary cannot overwrite the newer bounded time");
  main.pending.clear();
  require(!main.select_shot(1'100'000, delayed, initial), "a late older shot cannot bypass the primary watermark");
  plan.revision = plan.admission_revision = 2;
  require(gate.observe(plan, [&] { return delayed; }), "later viewer admission");
  if (hdrshot::windows_cast::moonlight_continuity(plan)) {
    const auto renewed = gate.renewal(plan, *latest);
    require(renewed && renewed->original() == leading && renewed->effective() == received,
            "a new viewer can receive only the most recent valid ROI");
  }
  require(receive_at(main, 1'310'000, delayed), "the future raw timestamp is not the lower bound");
}

void check_deferred_replay() {
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime initial{100ms};
  {
    LiveQueue queue;
    queue.live = true;
    CaptureAdmission gate;
    hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
    constexpr auto extreme = INT64_MAX / 100;
    require(gate.observe(plan, [] { return CaptureTime{}; }) && receive_at(queue, extreme, initial) &&
            gate.verify(capture_point(extreme), initial, initial, 1), "pick a single extreme lead");
    queue.pending.clear();
    const auto normal = initial + 16ms;
    const auto stamp = media_ticks(normal.time_since_epoch());
    require(receive_at(queue, stamp, normal) && !receive_at(queue, extreme, normal + 1ms) &&
            queue.pending.size() == 1 && queue.pending.front().ticks == stamp,
            "an extreme replay must never displace the only recovered image");
    const auto& last = queue.pending.front();
    require(gate.verify(capture_point(last.ticks), last.received, normal + 1s, last.sequence).has_value() &&
            !gate.verify(capture_point(extreme), normal + 1s, normal + 1s, 3),
            "the recovered image remains eligible after idle, its predecessor stays retired");
  }
  for (auto skew : {4824us, 104824us}) {
    LiveQueue queue;
    queue.live = true;
    CaptureAdmission gate;
    hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 15, false, true, 1};
    const auto stamp = media_ticks(initial.time_since_epoch() + skew);
    require(gate.observe(plan, [] { return CaptureTime{}; }) && receive_at(queue, stamp, initial) &&
            gate.verify(capture_point(stamp), initial, initial, queue.pending.front().sequence),
            "pick the initial leading image at 15 fps");
    queue.pending.clear();
    for (auto offset : {8ms, 16ms, 24ms, 32ms, 40ms}) {
      const auto at = initial + offset;
      require(receive_at(queue, media_ticks(at.time_since_epoch() + 4824us), at),
              "multiple valid callbacks before the next 15 fps poll");
    }
    require(!receive_at(queue, stamp, initial + 48ms) && queue.pending.size() == 3 &&
            queue.pending.back().sequence == 6 && queue.pending.back().effective() == initial + 40ms,
            "replay after five intervening callbacks cannot evict the latest update");
    const auto& last = queue.pending.back();
    require(gate.verify(capture_point(last.ticks), last.received, initial + 67ms, last.sequence).has_value(),
            "queue and worker agree on the newest distinct sample");
  }

  LiveQueue queue;
  queue.live = true;
  CaptureAdmission gate;
  hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 60, false, true, 1};
  require(gate.observe(plan, [] { return CaptureTime{}; }), "60 fps preflight");
  for (auto offset : {0ms, 17ms, 34ms, 51ms, 68ms, 85ms}) {
    const auto at = initial + offset;
    const auto stamp = media_ticks(at.time_since_epoch() + (offset == 0ms ? 104824us : 4824us));
    require(receive_at(queue, stamp, at) && gate.verify(capture_point(stamp), at, at, queue.pending.front().sequence),
            "each preflight frame is picked");
    queue.pending.clear();
  }
  plan.revision = plan.generation = plan.admission_revision = 2;
  require(gate.observe(plan, [] { return CaptureTime{186ms}; }), "first real viewer changes generation");
  queue.floor = gate.floor();
  const CaptureTime returned{205ms};
  require(!receive_at(queue, 2'048'240, returned) && !queue.select_shot(2'048'240, returned, queue.floor) &&
          !gate.verify(CaptureTime{204824us}, returned, returned, 7),
          "long preflight lead cannot be laundered by five picks and a new generation");
}

void check_lead_capacity() {
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime initial{100ms};
  LiveQueue queue;
  queue.live = true;
  CaptureAdmission gate;
  hdrshot::CastVideoPlan plan{1, 4'000'000, 4'000'000, 60, false, true, 1};
  require(gate.observe(plan, [] { return CaptureTime{}; }), "continuous leads during preflight");
  const auto accept = [&](std::int64_t stamp, CaptureTime at) {
    if (!receive_at(queue, stamp, at)) return false;
    const auto proof = gate.verify(capture_point(stamp), at, at, queue.pending.front().sequence);
    queue.pending.clear();
    return proof.has_value();
  };
  for (auto offset : {0ms, 17ms, 34ms, 51ms, 68ms, 85ms}) {
    const auto at = initial + offset;
    require(accept(media_ticks(at.time_since_epoch() + 104824us), at), "six persistent leads are all picked");
  }
  plan.revision = plan.generation = plan.admission_revision = 2;
  require(gate.observe(plan, [] { return CaptureTime{186ms}; }), "admit viewer with all leads outstanding");
  queue.floor = gate.floor();
  const CaptureTime returned{205ms};
  require(!receive_at(queue, 2'048'240, returned) && !queue.select_shot(2'048'240, returned, queue.floor) &&
          !gate.verify(CaptureTime{204824us}, returned, returned, 7), "oldest unexpired lead was not evicted");

  const CaptureTime later{1s};
  constexpr auto last_tick = INT64_MAX / 100;
  for (int i = 0; i < 64; ++i)
    require(accept(last_tick - i, later + i * 1ms), "bounded outstanding leads");
  const auto full = later + 64ms;
  auto reason = hdrshot::CastMetric::count;
  require(!receive_at(queue, last_tick - 64, full) &&
          !queue.select_shot(last_tick - 64, full, queue.floor, &reason) &&
          reason == hdrshot::CastMetric::win_reject_order &&
          !receive_at(queue, last_tick, full) && !gate.verify(capture_point(last_tick), full, full),
          "refuse an untrackable lead and preserve replay protection");
  const auto next = full + 1ms;
  require(receive_at(queue, media_ticks(full.time_since_epoch()), full) &&
          receive_at(queue, media_ticks(next.time_since_epoch() + 4824us), next) && queue.pending.size() == 2,
          "a normal callback opens the reserve before the next leading callback");
  const auto& picked = queue.pending.back();
  const auto recovered = gate.verify(capture_point(picked.ticks), picked.received, next, picked.sequence);
  require(recovered && recovered->ahead() && recovered->effective() == next,
          "the worker sees only the coalesced lead and still recovers");
  queue.pending.clear();
  for (std::int64_t i = 1; i <= 300; ++i) {
    const auto at = full + std::chrono::nanoseconds{i * 1'000'000'000 / 120};
    require(accept(media_ticks(at.time_since_epoch() + 300ms), at),
            "120 Hz acquisition with a 300 ms lead recycles only overtaken observations");
  }
}

void check_shot_failure_recovery() {
  struct FailedPool {
    SyntheticPool::Frame TryGetNextFrame() const { throw 1; }
  };
  using hdrshot::windows_cast::CaptureAdmission;
  const CaptureTime start{2s};
  hdrshot::CastVideoPlan plan{2, 4'000'000, 4'000'000, 30, false, true, 2};
  plan.admission_revision = 2;
  CaptureAdmission gate;
  RefreshRequest request;
  LiveQueue main, first;
  main.live = first.live = true;
  first.sequence = main.sequence;
  require(gate.observe(plan, [&] { return start; }) && request.claim(plan, gate.floor(), start),
          "first request belongs to the new source");
  main.floor = gate.floor();
  first.floor = request.lower;
  require(first.receive(FailedPool{}, request.expires, [&] { return start + 1ms; }) && first.closed &&
          first.pending.empty() && first.take_failure().has_value() && main.idle(),
          "first shot fails in TryGetNextFrame without closing the primary");
  first.close();
  ++plan.revision;
  require(!request.claim(plan, gate.floor(), start + 499ms), "a setup failure is rate-limited across hot changes");
  const auto retry_at = start + 24h;
  require(request.claim(plan, gate.floor(), retry_at) && request.current(plan, retry_at),
          "same admission can retry after long idle");
  LiveQueue retry;
  retry.live = true;
  retry.sequence = main.sequence;
  retry.floor = request.lower;
  const auto received = retry_at + 1ms;
  const auto ticks = media_ticks(received.time_since_epoch()) + 1;
  require(!receive_at(first, ticks, received, request.expires) &&
          receive_at(retry, ticks, received, request.expires), "only the new pool can answer");
  const auto& sample = retry.pending.front();
  require(main.select_shot(sample.ticks, sample.received, request.source_floor),
          "new supplemental sample survives comparison with the idle primary");
  const auto proof = gate.verify(capture_point(sample.ticks), sample.received, received, sample.sequence);
  require(proof && proof->ahead() && request.accepts(plan, *proof, ticks, received, received) &&
          !request.accepts(plan, *proof, ticks, received, request.expires) && main.floor == start,
          "replacement shot has original source proof and a new bounded lifetime");
}

void check_source_admissions() {
  using namespace hdrshot::windows_cast;
  using hdrshot::CastVideoPlan;
  const CaptureTime start{2s};
  for (auto age : {100ms, 200ms, 400ms}) {
    CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
    CaptureAdmission gate;
    require(gate.observe(plan, [] { return CaptureTime{}; }), "preflight active");
    const auto cold = gate.verify(start + 1ms, start - 1ms, start - 1ms, 1);
    require(cold && cold->matches(plan), "preflight can start from one leading frame");
    plan.moonlight = true;
    plan.generation = plan.revision = plan.admission_revision = 2;
    require(gate.observe(plan, [&] { return start; }) && !gate.renewal(plan, *cold) &&
            !gate.verify(start + 1ms, start - 1ns, start, 2), "a future source cannot cross the real source gate");
    const auto observed = start + 1s + 100ns;
    const auto received = observed - age;
    const auto original = received + 4824us;
    const auto proof = gate.verify(original, received, received, 3);
    require(proof && proof->matches(plan), "first approved capture");
    const auto previous = plan;
    plan.revision = plan.admission_revision = 3;
    require(gate.observe(plan, [&] { return observed; }) && gate.observed() == observed &&
            !gate.valid_pts(start.time_since_epoch(), 1s + 999ns) &&
            gate.valid_pts(start.time_since_epoch(), 1s + 1us), "round marker observation up before encoding");
    const auto renewed = gate.renewal(plan, *proof);
    if (moonlight_continuity(plan)) {
      require(gate.floor() == start && renewed && renewed->matches(plan, original, received, start) &&
              renewed->sequence() == proof->sequence() && proof->matches(previous) && !proof->matches(plan) &&
              !gate.verify(original, received, observed, 3), "a static shared ROI keeps its acquisition and old proof");
      const auto newer = gate.verify(received + 1ms, received + 1ms, observed, 4);
      require(newer && newer->matches(plan) && !gate.renewal(plan, *renewed),
              "newer pre-approval primary supersedes the old ROI even after a leading timestamp");
    } else {
      require(gate.floor() == observed && !renewed && !gate.verify(original, received, observed, 4),
              "legacy approvals retain a new source floor");
    }
    plan.suspended = plan.probe = true;
    ++plan.revision;
    require(gate.observe(plan, [&] { return observed; }) && !gate.renewal(plan, *proof) &&
            !gate.verify(observed, observed, observed, 5), "no approval or capture in local probe");
    plan.suspended = plan.probe = false;
    ++plan.generation;
    plan.admission_revision = ++plan.revision;
    const auto resumed = observed + 1ms;
    require(gate.observe(plan, [&] { return resumed; }) && gate.floor() == resumed &&
            !gate.renewal(plan, *proof) && !gate.verify(observed, observed, resumed, 6),
            "a new generation cannot inherit approvals or static pixels");
  }
}

void check_capture_failures() {
  using hdrshot::RecordingClock;
  using hdrshot::ErrorCode;
  struct Pool {
    int frame{};
    int TryGetNextFrame() const {
      if (!frame) winrt::check_hresult(E_ACCESSDENIED);
      return frame;
    }
  };
  for (int drain : {0, 1, 3}) {
    CaptureQueue<int> queue;
    for (int i = 1; i <= 3; ++i) require(queue.receive(Pool{i}), "accepted before fault");
    const auto before = RecordingClock::now();
    require(queue.receive(Pool{}), "failed arrival wakes media worker");
    const auto after = RecordingClock::now();
    require(!queue.target_closed(after + 1ms), "later close cannot replace first failure");
    require(!queue.receive(Pool{4}), "no new frames after a fault");
    for (int i = 0; i < drain; ++i) {
      require(queue.pending.front().frame == i + 1, "accepted frames preserved through failure");
      queue.pending.pop_front();
    }
    queue.close(); // paused, interrupted mid-drain or all three slots drained
    const auto error = queue.take_failure();
    require(error && error->code == ErrorCode::capture_failed &&
            error->safe_context.at("reason") == "capture_arrival", "unpolled failure survives close");
    const auto ticks = std::stoll(error->safe_context.at("observedTicks"));
    require(ticks >= before.time_since_epoch().count() && ticks <= after.time_since_epoch().count(),
            "callback timestamp is independent of final drain");
    require(error->safe_context.at("nativeCode") == std::to_string(E_ACCESSDENIED) &&
            error->safe_context.at("hresult") == std::to_string(static_cast<std::uint32_t>(E_ACCESSDENIED)),
            "retain signed native code and original HRESULT bits");
    require(!queue.take_failure(), "finalization consumes at most one failure");
  }
  CaptureQueue<int> polled;
  const auto earlier = RecordingClock::now() - 100ms;
  require(polled.receive(Pool{}) && polled.target_closed(earlier), "earlier observation wins across callbacks");
  const auto error = polled.take_failure();
  require(error && error->code == ErrorCode::display_configuration_changed &&
          error->safe_context.at("reason") == "capture_target_closed" &&
          error->safe_context.at("observedTicks") == std::to_string(earlier.time_since_epoch().count()) &&
          !error->safe_context.contains("hresult") && !error->safe_context.contains("nativeCode"),
          "target close retains its own timestamp without a manufactured HRESULT");
  polled.close();
  require(!polled.take_failure(), "finish does not report a polled error again");

  CaptureQueue<int> stopped;
  stopped.closed.store(true);
  require(!stopped.receive(Pool{}) && stopped.target_closed(), "real close while draining remains visible");
  stopped.close();
  require(stopped.take_failure().has_value(), "stop does not discard closure");
  CaptureQueue<int> released;
  released.close();
  require(!released.target_closed() && !released.take_failure(), "teardown callback is not a fault");
}

void check_refresh_inbox() {
  using hdrshot::RecordingClock;
  struct Pool {
    int& reads;
    int TryGetNextFrame() const { return ++reads; }
  };
  int reads{};
  const Pool source{reads};
  CaptureQueue<int> main, shot;
  const auto before = RecordingClock::now();
  require(!shot.receive(source, before) && !reads, "expired request never fetches a frame");
  const auto expires = before + 60s;
  require(shot.receive(source, expires) && !shot.idle(), "one-shot records the first callback");
  const auto& first = shot.pending.front();
  require(first.received >= before && first.received <= RecordingClock::now() && first.frame == 1,
          "capture observation stays with that exact frame");
  shot.pending.clear();
  require(!shot.receive(source, expires) && reads == 1, "consumed one-shot cannot refill");
  require(main.receive(source) && !main.idle(), "new primary frame preempts a cached image");
  require(!main.idle_after_discard([](const auto&) -> bool { throw 1; }) && !main.idle(),
          "unreadable primary stays queued for normal error handling");
  main.pending.front().frame = 19;
  const auto older = [](const auto& sample) { return sample.frame <= 20; };
  require(main.idle_after_discard(older) && main.idle(),
          "primary 19 arriving during validation cannot displace refresh 20");
  main.pending.push_back({19, before});
  main.pending.push_back({21, before});
  require(!main.idle_after_discard(older) && main.pending.front().frame == 21,
          "newer primary keeps priority over the refresh");
  main.pending.clear();
  require(main.target_closed() && !main.idle(), "an unhandled primary error forbids a refresh");
  struct Handle {
    CaptureQueue<int>& inbox;
    int& order;
    int expected;
    explicit operator bool() const { return true; }
    void Close() {
      require(inbox.closed && ++order == expected, "close callback gate before sessions and pools");
      if (expected == 1) throw 1;
    }
  };
  int order{};
  Handle session{shot, order, 1}, pool{shot, order, 2};
  retire_refresh(shot, session, pool);
  require(order == 2 && !shot.receive(source) && reads == 2,
          "session close failure still retires the pool and rejects late callbacks");
}

void check_refresh_profile() {
  struct Session {
    bool border{true}, cursor{true}, fixed_border{}, fixed_cursor{}, unreadable{};
    int writes{};
    bool IsBorderRequired() const { if (unreadable) throw 1; return border; }
    bool IsCursorCaptureEnabled() const { return cursor; }
    void IsBorderRequired(bool value) { ++writes; if (!fixed_border) border = value; }
    void IsCursorCaptureEnabled(bool value) { ++writes; if (!fixed_cursor) cursor = value; }
  };
  Session plain;
  require(copy_profile(plain, {true, true}, false) && !plain.writes, "same capture defaults need no mutation");
  require(!copy_profile(plain, {false, true}, false) && !plain.writes, "no borderless permission grant");
  require(copy_profile(plain, {false, false}, true) && plain.writes == 2, "copy both settings and read back");
  Session fixed, cursor, unknown;
  fixed.fixed_border = cursor.fixed_cursor = unknown.unreadable = true;
  require(!copy_profile(fixed, {false, true}, true) && !copy_profile(cursor, {true, false}, true) &&
              !copy_profile(unknown, {true, true}, true) && !unknown.writes,
          "unreadable or substituted settings forbid one-shot startup");
  hdrshot::WindowsDisplayInfo source{};
  source.monitor = 3;
  source.snapshot.id = hdrshot::DisplayId{3};
  source.snapshot.display_identity = "synthetic";
  source.snapshot.capture_size_px = {1920, 1080};
  constexpr hdrshot::PixelRect roi{40, 42, 1280, 720};
  auto changed = source;
  require(same_refresh_display(source, changed, roi), "same target and selection");
  auto selected = source.snapshot;
  require(matches_selected_display(selected, source, true), "original selection authorizes the same target");
  selected.display_identity = "another monitor";
  require(!matches_selected_display(selected, source, false) && !matches_selected_display(selected, source, true),
          "a recycled handle is not the user's original target");
  selected.display_identity.clear();
  require(matches_selected_display(selected, source, false) && !matches_selected_display(selected, source, true),
          "unknown original identity must not enable optional refresh");
  ++changed.target_id;
  require(!same_refresh_display(source, changed, roi), "same size cannot substitute another display target");
  changed = source;
  changed.snapshot.display_identity.clear();
  require(!same_refresh_display(source, changed, roi) && !same_refresh_display(changed, changed, roi),
          "unknown display identity cannot prove continuity");
  require(!same_refresh_display(source, source, {40, 42, 1920, 1080}), "refresh must preserve a valid crop");
  source.snapshot.dynamic_range = hdrshot::DisplayDynamicRange::hdr;
  source.advanced_color_mode = 2;
  source.sdr_white_level = 2000;
  source.source_white = {true, 160};
  changed = source;
  require(same_refresh_display(source, changed, roi), "unchanged HDR target permits refresh");
  changed.sdr_white_level = 4000;
  changed.source_white = {true, 320};
  require(!same_refresh_display(source, changed, roi), "same display with a different white forbids refresh");
}

void check_refresh_fences() {
  hdrshot::CastVideoPlan plan{};
  plan.generation = 2;
  plan.revision = plan.admission_revision = 3;
  const CaptureTime floor{3s};
  RefreshRequest request;
  using M = hdrshot::CastMetric;
  require(request.rejection(0, floor, floor).reason == M::win_reject_gate,
          "no revision vetoes before inspecting the clock");
  require(!request.claim(plan, floor, floor - 1ns) && request.claim(plan, floor, floor),
          "only start after reading the new admission clock");
  require(!valid_capture_time(29'999'999, floor + 1ms, floor) &&
              valid_capture_time(30'000'001, floor) && !valid_capture_time(INT64_MAX, floor),
          "source floor and overflow remain checked, a one-tick lead is valid");
  require(request.accepts(30'000'000, floor, floor) &&
              !request.accepts(29'999'999, floor, floor) &&
              !request.accepts(30'000'000, floor + 1ns, floor) &&
              !request.accepts(30'000'000, floor + 1ms, request.expires),
          "both timestamps and the one-shot deadline are mandatory");
  require(request.rejection(0, floor + 1ns, floor).reason == M::win_reject_bad_time &&
          request.rejection(30'000'001, floor, floor - 1ns).reason == M::win_reject_clock &&
          request.rejection(29'999'999, floor, floor - 1ns).reason == M::win_reject_floor &&
          request.rejection(30'000'000, request.expires + 1ns, request.expires).reason == M::win_reject_clock &&
          request.rejection(30'000'000, floor, request.expires).reason == M::win_reject_expired,
          "first failing shot fence keeps its original priority");
  require(capture_time_rejection(INT64_MIN, CaptureTime::min()).reason == M::win_reject_bad_time &&
          capture_time_rejection(INT64_MAX, CaptureTime::min()).reason == M::win_reject_bad_time &&
          capture_time_rejection(INT64_MAX / 100 + 1, floor).reason == M::win_reject_bad_time &&
          !capture_time_rejection(INT64_MAX / 100, floor) &&
          capture_time_rejection(10, CaptureTime{-1ns}).reason == M::win_reject_clock &&
          capture_gap_us(capture_point(11), CaptureTime{99ns}) == 2 &&
          capture_gap_us(capture_point(1), CaptureTime{99ns}) == 1 &&
          capture_gap_us(capture_point(1), CaptureTime{100ns}) == 0 &&
          capture_time_rejection(1, CaptureTime{100ns}, CaptureTime{101ns}).us == 1,
          "100 ns gates, exact ceiling in microseconds and extreme ticks without overflow");
  ++plan.revision;
  require(request.current(plan, floor + 10ms) && !request.claim(plan, floor, floor + 499ms) &&
          request.expires == floor + 500ms, "hot adjustment cannot reset an active shot");
  auto retry = request;
  require(!retry.current(plan, floor + 24h) && retry.claim(plan, floor, floor + 24h) &&
          !retry.claim(plan, floor, floor + 24h + 499ms) && retry.source_floor == floor &&
          retry.lower == floor + 24h && retry.expires == retry.lower + 500ms &&
          !retry.accepts(30'000'000, floor, retry.lower) &&
          retry.accepts(media_ticks(retry.lower.time_since_epoch()) + 1, retry.lower, retry.lower),
          "after a failed shot even an indefinitely static request may recover with new proof");
  const auto primary = media_ticks((retry.lower - 1ms).time_since_epoch());
  require(!primary_discard(primary, 0, retry.lower, retry.source_floor) &&
          !retry.accepts(primary, retry.lower, retry.lower), "shot lower bound does not retire a valid primary");
  plan.admission_revision = 4;
  require(!request.current(plan, floor + 20ms) && request.claim(plan, floor + 15ms, floor + 20ms),
          "new approval retires its predecessor");
  ++plan.generation;
  require(!request.current(plan, floor + 21ms), "a new source cannot inherit a pending shot");
  plan.revision = plan.admission_revision = 5;
  plan.suspended = plan.probe = true;
  require(!request.claim(plan, floor, floor + 1s), "a local probe never captures a new image");
  plan.suspended = plan.probe = false;
  RetainedSurface surface{plan.generation, 4};
  require(surface.lookup(plan.generation, true) == 4 && !surface.lookup(plan.generation, false) &&
              !surface.lookup(plan.generation + 1, true), "pending pixels and changed sources forbid repeats");
  require(!surface.matches(plan, 5, true) && !surface.matches(plan, 4, false) && surface.matches(plan, 4, true),
          "an old surface must retain an accepted tag");
  surface = {plan.generation, 5};
  require(!surface.matches(plan, 4, true) && surface.matches(plan, 5, false),
          "new conversion is never attributed to a previous surface even when cadence skipped it");
  surface = {plan.generation, 0};
  require(!surface.matches(plan, 0, true), "preflight pixels cannot satisfy a real viewer");
}

void check_protected_history() {
  struct Sender {
    std::uint64_t accepted{};
    std::vector<std::uint64_t> pending;
    bool accepted_capture(std::uint64_t gen, std::uint64_t tag) const {
      return gen == 1 && tag && tag == accepted;
    }
    bool pending_capture(std::uint64_t gen, std::uint64_t tag) const {
      return gen == 1 && std::find(pending.begin(), pending.end(), tag) != pending.end();
    }
    bool reusable_capture(const hdrshot::CastVideoPlan& plan, std::uint64_t tag) const {
      return accepted_capture(plan.generation, tag);
    }
  };
  using Store = ProtectedHistory<int>;
  const auto plan = [](RetainedSurface desired) {
    hdrshot::CastVideoPlan result;
    result.generation = desired.generation;
    result.admission_revision = desired.revision;
    return result;
  };
  const RetainedSurface a{1, 2}, b{1, 3}, c{1, 4};
  for (bool asynchronous : {false, true}) {
    Sender sender{2, {}};
    Store history;
    int copies{};
    require(history.preserve(sender, a, a, [&] { return ++copies; }) && !copies,
            "no hot copy on consecutive frames of the same origin");
    require(!history.preserve(sender, a, b, [] { return 0; }),
            "allocation failure must leave the accepted image in place");
    require(history.preserve(sender, a, b, [&] { ++copies; return 202; }), "archive accepted origin 2");
    require(history.select(sender, b, plan(b), true) == 3, "refresh the newest eligible image after cadence skip");
    if (asynchronous) sender.pending.push_back(3);
    require(!history.select(sender, b, plan(c), false), "no fallback over a newer queued frame");
    require(history.select(sender, b, plan(c), true) == 2 && history.restore(sender, plan(c), a) == 202,
            "a third arrival may not strand an existing viewer on unaccepted 3");
    require(history.preserve(sender, b, a, [&] { ++copies; return 303; }) &&
                copies == (asynchronous ? 2 : 1) && !history.restore(sender, plan(c), b),
            "back up an outstanding QSV image without presenting it as accepted");
    if (asynchronous) {
      sender.accepted = 3;
      sender.pending.clear();
      require(history.select(sender, a, plan(c), true) == 3 && history.restore(sender, plan(c), b) == 303 &&
                  !history.restore(sender, plan(c), a), "delayed acceptance advances the only legal fallback to 3");
    } else {
      require(history.select(sender, c, plan(c), true) == 4 && history.restore(sender, plan(c), a) == 202,
              "unaccepted input cannot overwrite the accepted backup");
    }
    sender.accepted = 4;
    require(history.select(sender, c, plan({1, 5}), true) == 4 && !history.restore(sender, plan(c), a) &&
                !history.restore(sender, plan(c), b),
            "superseded origins are retired permanently");
    require(history.preserve(sender, c, {1, 5}, [] { return 404; }) &&
                !history.select(sender, c, plan({2, 6}), true) && !history.restore(sender, plan({2, 6}), c),
            "a new generation inherits no backup");
  }
  Sender delayed{2, {3, 4, 5, 6, 7, 8, 9, 10}};
  Store outstanding;
  for (std::uint64_t mark = 2; mark <= 10; ++mark)
    require(outstanding.preserve(delayed, {1, mark}, {1, mark+1},
                                 [mark] { return static_cast<int>(mark); }), "bounded in-flight copies");
  delayed.pending.push_back(11);
  require(!outstanding.preserve(delayed, {1, 11}, {1, 12}, [] { return 11; }) &&
              outstanding.restore(delayed, plan({1, 12}), a) == 2, "overflow cannot evict the one proven image");
  delayed.pending.clear();
  delayed.accepted = 7;
  require(outstanding.select(delayed, {1, 11}, plan({1, 12}), true) == 7 &&
              outstanding.restore(delayed, plan({1, 12}), {1, 7}) == 7,
          "late acceptance promotes only its own image");
}

void check_target_policy() {
  using namespace hdrshot;
  RecordingQuery query{};
  query.format = {RecordingRange::hdr, RecordingSdrGamut::display_p3,
                  RecordingChromaPreference::prefer_444, RecordingFrameRate::fps_120, RecordingQuality::high};
  const auto movie = video_policy(query);
  require(!capability_sink(movie.target), "movie probe uses the file encoder");
  require(valid_video_policy(movie) && movie.format == query.format && movie.chroma == RecordingChroma::yuv444,
          "movie keeps the recording preferences");
  query.target = RecordingTarget::cast;
  require(!valid_video_policy(video_policy(query)), "cast requires independent settings");
  for (auto fps : {CastFrameRate::fps_30, CastFrameRate::fps_60}) {
    for (auto preference : {CastPreference::quality, CastPreference::smooth}) {
      query.cast_settings = RecordingCastSettings{preference, fps};
      auto cast = video_policy(query);
      const auto private_sink = capability_sink(cast.target);
      require(private_sink && private_sink->configure_video(1920, 1080, preference, fps),
              "cast probe uses its own rate-controlled encoder");
      const auto plan = private_sink->video_plan();
      const unsigned rate = preference == CastPreference::smooth ? 4000000 : 8000000;
      require(plan.target_bps == rate && plan.peak_bps == rate && plan.fps == static_cast<int>(fps) &&
              plan.request_idr && plan.generation == 1, "cast probe uses initial shared settings");
      require(valid_video_policy(cast) && cast.chroma == RecordingChroma::yuv420 &&
                  cast.format.range == RecordingRange::hdr && cast.format.sdr_gamut == RecordingSdrGamut::bt709 &&
                  static_cast<int>(cast.format.frame_rate) == static_cast<int>(fps) &&
                  cast.cast_settings == query.cast_settings, "cast honors its own settings and common range");
      cast.chroma = RecordingChroma::yuv444;
      require(!valid_video_policy(cast), "recheck rejects a substituted chroma");
      cast = video_policy(query);
      cast.format.frame_rate = RecordingFrameRate::fps_120;
      require(!valid_video_policy(cast), "recheck rejects a substituted rate");
    }
  }
  query.target = RecordingTarget::movie;
  require(!valid_video_policy(video_policy(query)), "movie cannot consume a live rate plan");
}

void check_reference_white() {
  using namespace hdrshot;
  using White = PqDiffuseWhite;
  require(RecordingFormat{}.hdr_reference_white == White::nits_203 &&
              RecordingCastSettings{}.hdr_reference_white == White::nits_203,
          "movie and cast independently default to 203 nits");

  // An empty ROI keeps even a regression away from the device. The diagnostic
  // distinguishes rejection before cast_format from ordinary crop validation.
  const auto reject_query = [](const RecordingQuery& query) {
    const auto result = WindowsRecordingVideo::resolve(query);
    require(!result && result.error().code == ErrorCode::invalid_input &&
                result.error().safe_context.at("reason") == "cast_settings",
            "reject inconsistent reference white before normalization");
  };
  for (auto target : {RecordingTarget::movie, RecordingTarget::cast}) {
    for (auto range : {RecordingRange::hdr, RecordingRange::sdr}) {
      for (auto white : {White::nits_203, White::nits_100}) {
        RecordingQuery query{};
        query.target = target;
        query.format.range = range;
        query.format.hdr_reference_white = white;
        if (target == RecordingTarget::cast) query.cast_settings.emplace().hdr_reference_white = white;
        const auto frozen = video_policy(query);
        require(valid_video_white(target, white, query.cast_settings) && valid_video_policy(frozen) &&
                    frozen.format == query.format && frozen.cast_settings == query.cast_settings,
                "both ranges retain the selected white and default format");
        const auto other = white == White::nits_203 ? White::nits_100 : White::nits_203;
        query.format.hdr_reference_white = other;
        if (query.cast_settings) {
          reject_query(query);
          auto changed = frozen;
          changed.format.hdr_reference_white = other;
          require(!valid_video_policy(changed), "reject substituted resolved white");
          query.cast_settings->hdr_reference_white = other;
          changed = frozen;
          changed.cast_settings->hdr_reference_white = other;
          require(!valid_video_policy(changed), "reject substituted cast white");
        }
        require(valid_video_policy(frozen) && frozen.format.hdr_reference_white == white &&
                    video_policy(query).format.hdr_reference_white == other,
                "the next query cannot change a frozen session");

        for (auto invalid : {static_cast<White>(0), static_cast<White>(204)}) {
          auto bad = query;
          bad.format.hdr_reference_white = invalid;
          reject_query(bad);
          if (bad.cast_settings) {
            bad.cast_settings->hdr_reference_white = invalid;
            reject_query(bad);
          }
          require(!valid_video_policy(video_policy(bad)), "even matching invalid whites fail on open");
        }
      }
    }
  }
  RecordingQuery mixed{};
  mixed.cast_settings.emplace();
  reject_query(mixed);
  mixed.cast_settings.reset();
  mixed.target = RecordingTarget::cast;
  reject_query(mixed);
}

void check_recording_range() {
  using Range = hdrshot::RecordingRange;
  using Display = hdrshot::DisplayDynamicRange;
  require(incompatible_range(Range::hdr, Display::sdr), "revalidate SDR on resolve and start");
  require(!incompatible_range(Range::hdr, Display::unknown), "unknown does not ban HDR");
  require(!incompatible_range(Range::hdr, Display::hdr), "HDR target accepts HDR");
  for (auto display : {Display::sdr, Display::hdr, Display::unknown})
    require(!incompatible_range(Range::sdr, display), "any target accepts SDR");
}

void check_border_policy() {
  using Access = hdrshot::WindowsBorderlessAccess;
  using Source = Access::Source;
  using Fact = hdrshot::RecordingDiagnostic;
  struct Session {
    std::string calls;
    bool set_error{}, get_error{}, still_on{}, start_error{};
    void IsBorderRequired(bool value) {
      require(!value, "recording never requests a border");
      calls += 'w';
      if (set_error) winrt::check_hresult(E_ACCESSDENIED);
    }
    bool IsBorderRequired() {
      calls += 'r';
      if (get_error) winrt::check_hresult(E_NOTIMPL);
      return still_on;
    }
    void StartCapture() {
      calls += 's';
      if (start_error) winrt::check_hresult(E_FAIL);
    }
  };
  const auto fallback = [](Source source, std::uint32_t code, const char* reason) {
    Session capture;
    Fact diagnostic;
    start_session(capture, {false, code, "bordered_fallback", {}, source}, &diagnostic);
    require(capture.calls == "s", "no property access without permission");
    require(diagnostic.kind == Fact::Kind::summary && diagnostic.phase == "startup" &&
            diagnostic.reason == reason, "distinct optional fallback");
    if (source == Source::hresult)
      require(diagnostic.hresult == code, "access failure preserves HRESULT");
    else require(!diagnostic.hresult, "status cannot become HRESULT");
    if (source == Source::capability || source == Source::async_status)
      require(diagnostic.observed == code, "enum preserved");
    else require(!diagnostic.observed, "no invented permission code");
  };
  fallback(Source::unmatched, 0, "wgc_unmatched");
  fallback(Source::unavailable, 0, "wgc_unavailable");
  fallback(Source::capability, 0, "wgc_denied");
  fallback(Source::capability, 2, "wgc_denied");
  fallback(Source::async_status, 2, "wgc_async");
  fallback(Source::timeout, WAIT_TIMEOUT, "wgc_timeout");
  fallback(Source::exception, 0, "wgc_access_error");
  fallback(Source::hresult, static_cast<std::uint32_t>(E_ACCESSDENIED), "wgc_access_error");

  const Access allowed{true, 4, "available", {}, Source::capability};
  for (const bool bordered : {false, true}) {
    Session capture;
    capture.still_on = bordered;
    Fact diagnostic;
    start_session(capture, allowed, &diagnostic);
    require(capture.calls == "wrs", "write and read exactly once before startup");
    require(diagnostic.reason == (bordered ? "wgc_border_on" : "wgc_border_off") &&
            diagnostic.observed == 4 && !diagnostic.hresult, "actual readback with permission code");
  }
  for (const bool set_failure : {false, true}) {
    Session capture;
    capture.set_error = set_failure;
    capture.get_error = !set_failure;
    Fact diagnostic;
    start_session(capture, allowed, &diagnostic);
    require(capture.calls == (set_failure ? "ws" : "wrs"), "property failure still starts once");
    require(diagnostic.reason == (set_failure ? "wgc_set_error" : "wgc_read_error") &&
            diagnostic.hresult == static_cast<std::uint32_t>(set_failure ? E_ACCESSDENIED : E_NOTIMPL)
            && diagnostic.origin && diagnostic.observed == 4, "property error keeps native provenance");
  }
  Session failed;
  failed.start_error = true;
  try {
    start_session(failed, allowed, nullptr);
    require(false, "StartCapture failure must escape the optional boundary");
  } catch (const winrt::hresult_error& failure) {
    require(failed.calls == "wrs" && failure.code() == E_FAIL, "no second capture on startup failure");
  }
}

void check_wake_signal() {
  using hdrshot::RecordingClock;
  using hdrshot::windows_recording::WakeSignal;

  WakeSignal worker;
  {
    const auto callback = worker;
    callback.notify();
    callback.notify();
  }
  const auto deadline = RecordingClock::now() + 2s;
  worker.wait(deadline);
  require(RecordingClock::now() < deadline, "notification before wait survives callback destruction");

  const auto timeout = RecordingClock::now() + 20ms;
  worker.wait(timeout);
  require(RecordingClock::now() >= timeout, "coalesced notifications reset after one wake");

  const auto stale_callback = worker;
  worker = WakeSignal{};
  stale_callback.notify();
  const auto next_attempt = RecordingClock::now() + 20ms;
  worker.wait(next_attempt);
  require(RecordingClock::now() >= next_attempt, "late callback cannot wake next attempt");

  for (bool timed : {true, false}) {
    std::atomic_bool stop{false};
    const auto limit = RecordingClock::now() + 2s;
    std::jthread command([worker, &stop] {
      std::this_thread::sleep_for(20ms);
      stop.store(true);
      worker.notify();
    });
    worker.wait(timed ? std::optional{limit} : std::nullopt);
    require(stop.load() && RecordingClock::now() < limit,
            timed ? "stop interrupts deadline wait" : "stop interrupts indefinite wait");
  }
}
}  // namespace

int main() {
  check_capture_metrics();
  check_live_timestamps();
  check_source_admissions();
  check_primary_shot_order();
  check_replay_after_generation();
  check_effective_order();
  check_deferred_replay();
  check_lead_capacity();
  check_shot_failure_recovery();
  check_capture_failures();
  check_refresh_inbox();
  check_refresh_profile();
  check_refresh_fences();
  check_protected_history();
  check_target_policy();
  check_reference_white();
  check_recording_range();
  check_border_policy();
  check_wake_signal();
  constexpr hdrshot::PixelSize screen{1920, 1080};
  require(contains_roi(screen, {0, 0, 1920, 1080}), "full screen");
  require(contains_roi(screen, {19, 17, 1901, 1063}), "bottom right");
  require(!contains_roi(screen, {0, 0, 0, 1}), "zero width");
  require(!contains_roi(screen, {-1, 0, 20, 20}), "negative offset");
  require(!contains_roi(screen, {1, 0, 1920, 1080}), "right overflow");
  require(!contains_roi(screen, {0, 1, 1920, 1080}), "bottom overflow");
  require(!contains_roi(screen, {INT32_MAX, 0, 3, 8}), "coordinate overflow");
  require(!contains_roi(screen, {4, 8, INT32_MAX, 3}), "size overflow");
  require(media_ticks(0ns) == 0, "zero epoch");
  require(media_ticks(33333333ns) == 333333, "100ns timebase");
  require(media_ticks(24h + 199ns) == 864000000001LL, "long duration");
  require(intermediate_end(0, 812345) == 812345, "single held frame");
  require(intermediate_end(123, 123) == 124, "stop exactly at sample");
  require(intermediate_end(123, 44) == 124, "late earlier cutoff");
  require(!intermediate_end(-1, 10), "empty recording");
  require(!intermediate_end(0, -1), "negative duration");
  require(!intermediate_end(INT64_MAX, 12), "duration overflow");

  // 512x256 Main, AMF 1.4.26, 709/sRGB/709. Include the following
  // start code and payload to guard against rewriting picture bytes.
  const std::vector<std::uint8_t> amf{
      0, 0, 0, 1, 0x42, 1, 1, 1, 0x60, 0, 0, 3, 0, 0xb0, 0, 0, 3, 0,
      0, 3, 0, 0xba, 0xa0, 4, 2, 1, 1, 0x72, 0xe4, 0x90, 0xa5, 0x64,
      0xb8, 0xff, 0xc0, 0, 0x40, 0, 0x5a, 0x80, 0x86, 0x80,
      0x82, 0, 0, 3, 0, 2, 0, 0, 3, 0, 0x3d, 0x88, 0, 0, 0, 1, 0x28, 1, 0xaf};
  std::vector<std::uint8_t> expected(amf.begin(), amf.begin() + 42);
  expected.insert(expected.end(), {0xd2, 8, 0, 0, 3, 0, 8, 0, 0, 3, 0, 0xf6, 0x20,
                                   0, 0, 0, 1, 0x28, 1, 0xaf});
  require(center_amf_headers(amf, 1, 13, 1) == expected, "AMF centered chroma");
  require(center_amf_headers(expected, 1, 13, 1) == expected, "AMF idempotent conversion");
  try {
    center_amf_headers(amf, 9, 16, 9);
    require(false, "AMF mismatched color contract");
  } catch (const std::runtime_error&) {
  }
}

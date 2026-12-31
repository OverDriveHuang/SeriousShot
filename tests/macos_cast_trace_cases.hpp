#pragma once

// Included after the native pacing fixtures. Only the clock and images
// are scripted; use the production enqueue, proof, coalescing and VT paths.
namespace trace_cases {
using M = CastMetric;

void clocks() {
  const auto trace = std::make_shared<test::TraceTotals>();
  auto& counts = *trace;
  const auto sink = std::make_shared<Sink>();
  sink->observer = trace;
  NoFiles files;
  Capture c(RecordingRequest{.attempt={1}, .resolved=test_mode(), .output_directory={}, .cast=sink},
            [](auto, auto){}, files);
  OwnedPixel pixel(synthetic(c.request.resolved, 80), CVPixelBufferRelease);
  const auto obtained = CMTimeMake(3, 3);
  const SourceClock clock(obtained);
  const auto at = [](std::int64_t ns) { return CMTimeMake(1'000'000'000 + ns, 1'000'000'000); };
  constexpr M sources[]{M::source_ahead_le1ms, M::source_ahead_le5ms, M::source_ahead_le17ms,
                        M::source_ahead_le34ms, M::source_ahead_le100ms, M::source_ahead_gt100ms};
  constexpr M displays[]{M::mac_display_ahead_le1ms, M::mac_display_ahead_le5ms, M::mac_display_ahead_le17ms,
                         M::mac_display_ahead_le34ms, M::mac_display_ahead_le100ms, M::mac_display_ahead_gt100ms};
  auto check = [&](int index, std::int64_t ns) {
    const auto s = counts[sources[index]], d = counts[displays[index]], n = counts[M::mac_both_ahead];
    const auto expected = static_cast<std::uint64_t>((ns + 999) / 1000);
    c.enqueue(pixel.get(), at(ns), 0, obtained, at(ns));
    HDRSHOT_CHECK(!counts[M::capture_reject] && counts[M::mac_both_ahead] == n + 1 &&
                  counts[M::source_ahead_queue] == n + 1 &&
                  counts[sources[index]] == s + 1 && counts[displays[index]] == d + 1 &&
                  counts[M::source_ahead_max_us] == expected && counts[M::mac_display_ahead_max_us] == expected);
  };
  check(0, 1);
  int i = 0;
  for (auto ms : {1, 5, 17, 34, 100}) {
    check(i, ms * 1000000 - 1);
    check(i, ms * 1000000);
    check(++i, ms * 1000000 + 1);
  }
  const auto clear = [&] {
    HDRSHOT_CHECK(c.pending.size() == 1);
    CFRelease(c.pending.front().pixel);
    c.pending.clear();
  };
  clear();
  const CastSnapshot shot{.requested=obtained, .primary=c.primary_sequence};
  c.enqueue(pixel.get(), at(1), 0, obtained, at(100000001), shot);
  clear();
  c.enqueue(pixel.get(), at(1), 0, obtained, kCMTimeInvalid);
  c.enqueue(pixel.get(), obtained, 1, obtained, at(1000001));
  clear();
  c.enqueue(pixel.get(), at(-1), 0, obtained, at(2), shot);  // earlier cause wins
  HDRSHOT_CHECK(counts[M::mac_shot_reject] == 1 && counts[M::mac_shot_ahead] == 1 &&
                counts[M::mac_both_ahead] == 17 && !counts[M::mac_reject_displayed_after_obtained] &&
                counts[M::mac_reject_source_before_lower] == 1 && counts[M::mac_display_ahead_gt100ms] == 2);
  const auto huge = CMTimeMake(20'000'000'000'000LL, 1);
  c.enqueue(pixel.get(), huge, 0, obtained, huge);
  HDRSHOT_CHECK(counts[M::source_ahead_invalid] == 1 && counts[M::mac_display_ahead_invalid] == 1 &&
                counts[M::source_ahead_max_us] == 100001 && counts[M::mac_display_ahead_max_us] == 100001);
  // Near the largest timestamps a floating-point subtraction loses this tick.
  auto late = CMTimeMake(std::numeric_limits<std::int64_t>::max(), 2'000'000'000);
  auto early = late;
  --early.value;
  HDRSHOT_CHECK(mac_cast::positive_us(late, early) == 1 && mac_cast::positive_us(early, late) == 0 &&
                mac_cast::positive_us(late, late) == 0 && mac_cast::positive_us(kCMTimeInvalid, early) == 0);
  counts.enabled = false;
  c.enqueue(pixel.get(), huge, 0, obtained, huge);
  HDRSHOT_CHECK(c.pending.size() == 1 && counts[M::capture_reject] == 2 && !counts.mismatched_batches);
  counts.enabled = true;
  c.enqueue(pixel.get(), obtained, 0, obtained, obtained);
  HDRSHOT_CHECK(c.pending.size() == 1 && counts[M::capture_queue] == 20 && counts[M::capture_reject] == 2 &&
                counts[M::source_ahead_queue] == 18 && !counts[M::mac_reject_source_after_obtained]);
  CFRelease(c.pending.front().pixel);
  c.pending.clear();
}

void submission() {
  const auto sink = std::make_shared<Sink>();
  const auto trace = std::make_shared<test::TraceTotals>();
  sink->observer = trace;
  auto& counts = *trace;
  cast_pacing::Trial t(30, sink);
  auto& c = t.owner;
  OwnedPixel image(synthetic(c.request.resolved, 122), CVPixelBufferRelease);
  const SourceClock clock(t.time(105ms));
  const auto reject = [&](M reason, Pending frame) {
    const auto n = counts[M::stale], prior = counts[reason];
    frame.pixel = CVPixelBufferRetain(image.get());
    HDRSHOT_CHECK(c.submit(frame, t.converter, t.base + 105ms));
    HDRSHOT_CHECK(counts[M::stale] == n + 1 && counts[reason] == prior + 1 && c.pending.empty());
  };
  reject(M::mac_stale_source, {.source=kCMTimeInvalid});
  c.audio.emplace(1, recording_audio_rate, audio_limits);
  reject(M::mac_stale_start, {.source=c.source_time(c.host_snapshot - 1ns)});
  c.audio.reset();
  c.failed_plan = c.encoder_plan.revision;
  reject(M::mac_stale_plan, {.source=t.time(0ms)});
  c.failed_plan = 0;
  auto* stream = c.active_stream;
  c.active_stream = nil;
  reject(M::mac_stale_gate, {.source=t.time(0ms)});
  c.active_stream = stream;
  c.cast_encoder_time = media_time(t.time(0ms));  // a synchronous VT drop consumed this PTS
  reject(M::mac_stale_pace, {.source=t.time(0ms)});
  c.cast_encoder_time.reset();
  reject(M::mac_stale_defer_input, {.source=t.time(-1ns)});
  reject(M::mac_stale_defer_bound, {.source=t.time(-1ns), .received=t.base,
      .cast_source=CastSource{2, c.protection_generation().value_or(0)}});
  HDRSHOT_CHECK(counts[M::mac_hold_proof] == 2 && counts[M::mac_floor_early_max_us] == 1);
  t.input(0ms, 0ms, 125);
  t.send(0ms);
  reject(M::mac_stale_timeline, {.source=t.time(-1ns)});
  reject(M::mac_stale_order, {.source=t.time(0ms)});
  reject(M::mac_stale_display, {.source=t.time(40ms), .displayed=t.time(-1ns)});
  reject(M::mac_stale_context, {.source=t.time(40ms), .cast_source=CastSource{1, 1}});
  reject(M::mac_stale_snapshot, {.source=t.time(40ms), .cast_snapshot=CastSnapshot{}});
  reject(M::mac_stale_refresh, {.source=t.time(40ms), .cast_refresh=true});
  reject(M::mac_stale_approval, {.source=t.time(40ms), .obtained=t.time(106ms)});
  struct BadPixel {
    CVPixelBufferRef convert(CVPixelBufferRef) { return nullptr; }
  } bad;
  HDRSHOT_CHECK(c.submit({CVPixelBufferRetain(image.get()), t.time(40ms), true}, bad, t.base + 105ms));
  HDRSHOT_CHECK(counts[M::mac_stale_pixel] == 1);
  auto plan = sink->video_plan();
  plan.revision = plan.admission_revision = 3;
  sink->update(plan);
  t.prepare(100ms + 1ns);
  HDRSHOT_CHECK(c.admission.latest().minimum(c.timeline) == media_time(t.time(100ms + 1us)));
  t.input(104ms, 105ms, 144, 90ms);
  // Park a newer approval at the callback boundary. Repeated scheduling
  // checks do not count attempts. A real pop defers the new proof.
  int token{};
  ++plan.revision;
  ++plan.admission_revision;
  sink->update(plan);
  t.prepare(105ms);
  c.in_flight.emplace(&token, Submission{t.time(101ms), false, t.base + 101ms, plan, 3,
                                         c.protection_generation().value_or(0)});
  HDRSHOT_CHECK(t.work(105ms).blocked && t.work(105ms).blocked && !counts[M::mac_approval_fallback]);
  t.submit_at(105ms, t.converter);
  HDRSHOT_CHECK(counts[M::mac_hold_admission] == 1 && !counts[M::mac_approval_fallback]);
  c.in_flight.erase(&token);
  t.send(106ms);
  HDRSHOT_CHECK(sink->frames.size() == 2 && sink->frames.back().capture == 4 && !c.admission.waiting());
  HDRSHOT_CHECK(!counts[M::mac_approval_fallback] && counts[M::mac_floor_early_max_us] == 1 &&
                !counts.mismatched_batches);
  // The in-memory observer intentionally remains active after the test sink
  // closes, so we can distinguish pre-submit cutoff from the stale branches.
  struct Closing {
    Capture& owner;
    CVPixelBufferRef convert(CVPixelBufferRef raw) {
      owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
      return CVPixelBufferRetain(raw);
    }
  } close{c};
  const auto stale = counts[M::stale];
  t.input(150ms, 151ms, 156);
  t.submit_at(151ms, close);
  HDRSHOT_CHECK(counts[M::mac_pre_cutoff] == 1 && counts[M::stale] == stale && counts[M::submit] == 2);
}

void popped() {
  struct ObservePop final : test::TraceTotals {
    Capture* owner{};
    void add(M metric, std::uint64_t n) noexcept override {
      TraceTotals::add(metric, n);
      if (metric == M::stale && n && !owner->boundary)
        owner->stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
    }
  };
  enum class Case { equal, older, obsolete_snapshot };
  for (const auto scenario : {Case::equal, Case::older, Case::obsolete_snapshot}) {
    auto sink = std::make_shared<Sink>();
    auto trace = std::make_shared<ObservePop>();
    sink->observer = trace;
    Stream t(30, true, sink);
    auto& c = t.owner;
    trace->owner = &c;
    const auto pts = c.source_time(t.base);
    const SourceClock clock(pts);
    OwnedPixel pixel(synthetic(c.request.resolved, 120), CVPixelBufferRelease);
    const bool obsolete = scenario == Case::obsolete_snapshot;
    c.enqueue(pixel.get(), pts, obsolete ? 123 : 0);
    HDRSHOT_CHECK(c.pending.size() == 1);
    c.submitted_order.trusted = c.source_time(t.base + (scenario == Case::equal ? 0ns : 1ns));
    c.process_pending(t.converter);
    HDRSHOT_CHECK((*trace)[M::mac_stale_pending] == obsolete && (*trace)[M::mac_stale_order] == !obsolete &&
                  !(*trace)[M::picked] && c.pending.empty());
    // A frame already popped at the moment of stop may race the plan check.
    HDRSHOT_CHECK(c.submit({CVPixelBufferRetain(pixel.get()), pts}, t.converter, t.base));
    HDRSHOT_CHECK((*trace)[M::mac_hold_plan] == 1 && (*trace)[M::mac_stale_defer_plan] == 1 &&
                  (*trace)[M::stale] == 2 && !trace->mismatched_batches);
  }
}

void deferral() {
  for (bool enabled : {false, true}) for (bool newer : {false, true}) {
    const auto sink = std::make_shared<Sink>();
    const auto trace = std::make_shared<test::TraceTotals>();
    sink->observer = trace;
    auto& counts = *trace;
    counts.enabled = enabled;
    cast_pacing::Trial t(30, sink);
    auto& c = t.owner;
    t.feed(0);
    t.input(2ms, 3ms, 101);
    t.submit_at(3ms, t.converter);
    cast_pacing::check_retry(t, 2ms, 3ms);
    t.input(3ms, 11ms, 105);
    t.send(40ms);
    auto next = sink->video_plan();
    ++next.revision;
    next.target_bps = next.peak_bps = 800000;
    t.input(80ms, 81ms, 145);
    cast_pacing::ChangeDuringConversion change{t, next, [&] {
      scripted_host = t.time(84ms);
      if (newer) t.input(82ms, 83ms, 155);
      else {
        OwnedPixel stale(synthetic(c.request.resolved, 155), CVPixelBufferRelease);
        c.enqueue(stale.get(), t.time(79ms), 0, t.time(83ms));
        HDRSHOT_CHECK(c.pending.empty());
      }
    }};
    t.submit_at(81ms, change);
    cast_pacing::check_retry(t, newer ? 82ms : 80ms, newer ? 83ms : 81ms);
    t.prepare(85ms);
    t.send(90ms);
    HDRSHOT_CHECK(sink->frames.size() == 3 && sink->frames[1].stamp == 33333 &&
                  sink->frames[2].stamp == (newer ? 82000 : 80000) && !counts.mismatched_batches);
    HDRSHOT_CHECK(counts[M::mac_hold_pace] == enabled && counts[M::mac_hold_reconfigure] == enabled &&
                  counts[M::mac_replace_pending] == enabled && counts[M::mac_replace_newer] == (enabled && newer) &&
                  counts[M::mac_reject_pending_pts] == (enabled && !newer) && counts[M::replaced] == (1 + newer) * enabled &&
                  counts[M::deferred] == (2 - newer) * enabled && !counts[M::stale] &&
                  counts[M::mac_retime_max_us] == 30334 * enabled && counts[M::retimed] == enabled);
  }
}

}  // namespace trace_cases

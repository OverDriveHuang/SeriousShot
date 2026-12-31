#pragma once

// Included after the admission fixtures in macos_cast_tests.mm. The callback
// clock is scripted, but each admitted surface goes through the real VT codec.
namespace cast_pacing {

struct Trial : Stream {
  explicit Trial(int fps = 30, std::shared_ptr<Sink> destination = std::make_shared<Sink>())
      : Stream(fps, true, std::move(destination)) { install_synthetic_stream(owner); }

  CMTime time(MediaTime delta) const { return owner.source_time(base + delta); }

  void input(MediaTime source, MediaTime arrival, int code, std::optional<MediaTime> displayed = {}) {
    const SourceClock clock(time(arrival));
    auto pixel = synthetic(owner.request.resolved, code);
    owner.enqueue(pixel, time(source), 0, time(arrival), time(displayed.value_or(source)));
    CVPixelBufferRelease(pixel);
    HDRSHOT_CHECK(owner.pending.size() == 1 && !CMTimeCompare(owner.pending.front().source, time(source)));
    // enqueue samples steady_clock directly. Put the receipt in the same
    // synthetic epoch as the callback, exactly once, before any retry.
    owner.pending.front().received = base + arrival;
  }

  auto work(MediaTime at) {
    const SourceClock clock(time(at));
    return owner.cast_work(base + at, *media_time(time(at)));
  }

  template<class Converter>
  void submit_at(MediaTime at, Converter& transform) {
    const SourceClock clock(time(at));
    HDRSHOT_CHECK(owner.pending.size() == 1);
    const auto frame = owner.pending.front();
    owner.pending.pop_front();
    HDRSHOT_CHECK(owner.submit(frame, transform, base + at));
  }

  void send(MediaTime at) {
    const auto choice = work(at);
    HDRSHOT_CHECK(!choice.blocked && !choice.refresh && !choice.drain);
    const auto count = sink->frames.size();
    submit_at(at, converter);
    drain_cast(*this);
    HDRSHOT_CHECK(sink->frames.size() == count + 1 && owner.pending.empty());
  }

  void prepare(MediaTime at) {
    const SourceClock clock(time(at));
    HDRSHOT_CHECK(owner.prepare_cast(sink->video_plan()));
  }
};

void video_counters() {
  using M = CastMetric;
  auto sink = std::make_shared<Sink>();
  const auto host = std::make_shared<test::TraceTotals>();
  sink->observer = host;
  Trial trial(30, sink);
  auto& c = trial.owner;
  auto& sent = *host;
  auto* observer = [[HdrShotRecordingSource alloc] initWithCapture:&c];
  // The delegate takes a non-null sender but never messages it. Use an
  // inert identity, as in the admission fixtures, without creating a stream.
  auto* source = (SCStream*)[NSObject new];
  const auto callback = [&](SCFrameStatus status, MediaTime at) {
    const SourceClock clock(trial.time(3ms));
    auto pixel = synthetic(c.request.resolved, 125);
    CMVideoFormatDescriptionRef format{};
    HDRSHOT_CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(nullptr, pixel, &format));
    const CMSampleTimingInfo time{kCMTimeInvalid, trial.time(at), kCMTimeInvalid};
    CMSampleBufferRef sample{};
    HDRSHOT_CHECK(!CMSampleBufferCreateReadyWithImageBuffer(nullptr, pixel, format, &time, &sample));
    NSMutableDictionary* info = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, true) firstObject];
    info[SCStreamFrameInfoStatus] = @(status);
    [observer stream:source didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
    CFRelease(sample);
    CFRelease(format);
    CFRelease(pixel);
  };
  callback(SCFrameStatusIdle, 0ms);
  callback(SCFrameStatusStarted, 0ms);
  callback(SCFrameStatusComplete, 0ms);
  callback(SCFrameStatusComplete, 2ms);  // replace
  callback(SCFrameStatusComplete, 1ms);  // reject
  trial.submit_at(3ms, trial.converter);
  HDRSHOT_CHECK(!c.complete_frames(kCMTimeInvalid) && c.encoded_samples.size() == 1);
  // A compressed sample carries no image buffer. Audio callbacks never count.
  auto sample = c.encoded_samples.front().sample;
  HDRSHOT_CHECK(sample);
  [observer stream:source didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
  [observer stream:source didOutputSampleBuffer:sample ofType:SCStreamOutputTypeAudio];
  [observer detach];
  c.process_encoded();
  HDRSHOT_CHECK(sent[M::capture] == 6 && sent[M::complete] == 3 && sent[M::idle] == 1 &&
                sent[M::no_image] == 1 && sent[M::capture_other] == 1);
  HDRSHOT_CHECK(sent[M::capture_queue] == 2 && sent[M::replaced] == 1 && sent[M::capture_reject] == 1);
  HDRSHOT_CHECK(c.first_sync && sent[M::vt_wait] == 1 && sent[M::encoded] == 1 && sent[M::idr] == 1);
  trial.input(4ms, 5ms, 105);
  trial.submit_at(5ms, trial.converter);  // too early, retain the same source
  HDRSHOT_CHECK(sent[M::deferred] == 1 && sent[M::picked] == 2 && sent[M::submit] == 1);
  trial.send(40ms);
  HDRSHOT_CHECK(sent[M::capture_queue] == 3 && sent[M::picked] == 3 && sent[M::retimed] == 1 &&
                sent[M::capture_age_max_us] >= 35000 && sent[M::stale] == 0);
  HDRSHOT_CHECK(refresh_at(trial, 1010) && sink->frames.size() == 3);
  HDRSHOT_CHECK(sent[M::refresh] == 1 && sent[M::convert] == 2 && sent[M::submit] == 3 &&
                sent[M::submitted] == 3 && sent[M::vt_callback] == 3 && sent[M::inflight_max] == 1);
  std::uint64_t bytes{};
  for (const auto& frame : sink->frames) bytes += frame.bytes.size();
  HDRSHOT_CHECK(sent[M::encoded] == 3 && sent[M::idr] == 2 && sent[M::encoded_bytes] == bytes &&
                sent[M::encoded_pts_us] == static_cast<std::uint64_t>(sink->last));
  drop_count = 1;
  trial.feed(1100);
  HDRSHOT_CHECK(sent[M::submit] == 4 && sent[M::submitted] == 3 && sent[M::encoder_drop] == 1 &&
                sent[M::vt_callback] == 3 && sent[M::encoder_error] == 0);
  sink->reject = true;
  trial.feed(1150);
  HDRSHOT_CHECK(sent[M::encoded] == 4 && sent[M::output_reject] == 0 && sink->frames.size() == 3);
  trial.feed(1200, false);
  auto plan = sink->video_plan();
  ++plan.revision;
  ++plan.generation;
  sink->update(plan);
  c.process_encoded();
  HDRSHOT_CHECK(sent[M::output_reject] == 1 && sent[M::encoded] == 4 && sink->frames.size() == 3);

  const auto viewer = std::make_shared<test::TraceTotals>();
  auto& received = *viewer;
  mac_cast::VideoQueue video({{320, 180}, 8, 420, "709", false}, viewer);
  video.push(0, false, sink->frames[1].bytes);
  video.push(1, true, sink->frames[0].bytes);
  video.push(33334, false, sink->frames[1].bytes);
  const auto timeout = RecordingClock::now() + 2s;
  while (video.snapshot().decoded_pts_us != 33334 && !video.failed() && RecordingClock::now() < timeout)
    std::this_thread::sleep_for(1ms);
  mac_cast::Image selected;
  HDRSHOT_CHECK(video.poll(33334, selected) && selected && video.poll(33334, selected));
  HDRSHOT_CHECK(received[M::rx_queue] == 2 && received[M::rx_reject] == 1 && received[M::await_key] == 1);
  HDRSHOT_CHECK(received[M::decode] == 2 && received[M::decoded] == 2 && received[M::decoded_pts_us] == 33334 &&
                received[M::selected] == 1 && received[M::selected_pts_us] == 33334 && received[M::late_drop] == 1);
  HDRSHOT_CHECK(received[M::hardware] == 0 && received[M::software] == 0 && received[M::render_submit] == 0);
  // Simulate command notifications only. No window, drawable or display.
  mac_cast::GpuGeneration gpu(viewer);
  gpu.new_image = true;
  gpu.committed();
  gpu.completed(true);
  gpu.committed();
  gpu.completed(true);
  gpu.active.store(false);
  gpu.completed(true);
  gpu.completed(false);
  HDRSHOT_CHECK(received[M::render_submit] == 1 && received[M::redraw] == 1 &&
                received[M::render_complete] == 2 && received[M::render_error] == 0 && !received[M::presented]);

  // Observe publication order synchronously inside add(), without racing a GUI timer.
  struct ErrorOrder final : CastTrace {
    const std::atomic<bool>* failed{};
    std::uint64_t errors{};
    bool published{};
    bool active() const noexcept override { return true; }
    void add(CastMetric metric, std::uint64_t n) noexcept override {
      if (metric != M::render_error) return;
      published = failed->load();
      errors += n;
    }
    void peak(CastMetric, std::uint64_t) noexcept override {}
    void last(CastMetric, std::uint64_t) noexcept override {}
  };
  auto order = std::make_shared<ErrorOrder>();
  mac_cast::GpuGeneration failing(order);
  order->failed = &failing.failed;
  failing.completed(false);
  HDRSHOT_CHECK(order->errors == 1 && !order->published && failing.failed.load());
  failing.active.store(false);
  failing.completed(false);
  HDRSHOT_CHECK(order->errors == 1 && !order->published);
}

void check_luma(mac_cast::Decoder& decoder, const Sink::Video& frame, int code) {
  const auto image = decoder.decode(frame.stamp, frame.key, frame.bytes);
  HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  const auto y = *static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
  CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
  HDRSHOT_CHECK_NEAR(y, code, 3);
}

// Source and callback jitter are independent. At 15 Hz two 32 ms callbacks
// arrive per slot, with only the most recent surface eligible for encoding.
void slot_trace(int fps, MediaTime step, bool source_jitter = false, bool arrival_jitter = false) {
  Trial test(fps);
  const auto period = std::chrono::duration_cast<MediaTime>(1s) / fps;
  const int stride = fps == 15 ? 2 : 1;
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  int input = 0;
  for (int slot = 0; slot <= 6; ++slot) {
    const auto due = slot * period + 3ms;
    while (input <= slot * stride) {
      const auto jitter = input % 2 ? 2ms : 0ms;
      const auto source = input * step - (source_jitter ? jitter : 0ms);
      const auto arrival = source + 3ms - (arrival_jitter ? jitter : 0ms);
      HDRSHOT_CHECK(arrival <= due);
      test.input(source, arrival, 56 + input * 12);
      if (arrival < due) {
        const auto waiting = test.work(arrival);
        HDRSHOT_CHECK(waiting.blocked && waiting.wake == test.base + due);
      }
      ++input;
    }
    const auto original = test.owner.pending.front().source;
    test.send(due);
    const auto& frame = test.sink->frames.back();
    HDRSHOT_CHECK(frame.plan.fps == fps && frame.key == (slot == 0) && frame.capture == 2);
    HDRSHOT_CHECK(frame.stamp == (period * slot) / 1us && !CMTimeCompare(test.owner.last_submitted, original));
    check_luma(decoder, frame, 56 + slot * stride * 12);
  }
  HDRSHOT_CHECK(test.sink->reports.size() == 1 && test.sink->reports.front().fps == fps);

  // No accumulated credit after a long gap. Keep the final update even
  // though it is early by almost a whole frame on both clocks.
  test.input(620ms, 620ms, 77);
  test.send(620ms);
  test.input(621ms, 622ms, 181);
  const auto waiting = test.work(622ms);
  HDRSHOT_CHECK(waiting.blocked && waiting.wake == test.base + 620ms + period);
  test.send(620ms + period);
  HDRSHOT_CHECK(test.sink->frames.back().stamp == (620ms + period) / 1us);
  check_luma(decoder, test.sink->frames[7], 77);
  check_luma(decoder, test.sink->frames[8], 181);
}

void deadlines() {
  for (const int fps : {15, 30, 60}) {
    Trial test(fps);
    test.feed(0);
    const auto delay = fps == 60 ? 40ms : 70ms;
    auto& c = test.owner;
    int tokens[3]{};
    const auto period = std::chrono::duration_cast<MediaTime>(1s) / fps;
    const auto full_at = 100ms + (fps == 60 ? 2 : 1) * period;
    const auto add = [&](int n) {
      c.in_flight.emplace(&tokens[n], Submission{test.time(100ms + n * period), false,
          test.base + 100ms + n * period, test.sink->video_plan(), 2});
    };
    add(0);
    const auto idle = test.work(100ms + delay - 1ns);
    HDRSHOT_CHECK(!idle.drain && idle.wake == test.base + 100ms + delay);
    const auto timed = test.work(100ms + delay);
    HDRSHOT_CHECK(timed.drain && !CMTimeCompare(timed.through, test.time(100ms)));
    add(1);
    if (fps == 60) add(2);
    HDRSHOT_CHECK(!test.work(full_at).drain);
    test.input(full_at + 1ms, full_at + 1ms, 135);
    const auto full = test.work(full_at + 1ms);
    HDRSHOT_CHECK(full.drain && !CMTimeCompare(full.through, test.time(100ms)));
    c.in_flight.erase(&tokens[0]);
    HDRSHOT_CHECK(!test.work(full_at + 2ms).drain);
  }
}

struct ChangeDuringConversion {
  Trial& test;
  CastVideoPlan next;
  std::function<void()> after_change{};
  CVPixelBufferRef convert(CVPixelBufferRef) {
    test.sink->update(next);
    if (after_change) after_change();
    // The obsolete conversion must not become the new plan's input.
    return synthetic(test.owner.request.resolved, 28);
  }
};

void check_retry(const Trial& test, MediaTime source, MediaTime arrival, std::uint64_t generation = 2) {
  HDRSHOT_CHECK(test.owner.pending.size() == 1);
  const auto& retry = test.owner.pending.front();
  HDRSHOT_CHECK(!retry.cast_snapshot && !retry.snapshot && !retry.cast_refresh);
  HDRSHOT_CHECK(retry.received == test.base + arrival && !CMTimeCompare(retry.source, test.time(source)) &&
                retry.displayed && !CMTimeCompare(*retry.displayed, test.time(source)) &&
                !CMTimeCompare(retry.obtained, test.time(arrival)));
  HDRSHOT_CHECK(retry.cast_source && retry.cast_source->generation == generation &&
                retry.cast_source->protection == test.owner.protected_windows->generation);
}

void change_after_selection() {
  Trial test;
  test.feed(0);
  // A slightly late source advances the encoder PTS, but does not shift the
  // wall cadence. There is only one deadline, even if the PTS advanced.
  test.input(38ms, 38ms, 110);
  test.send(38ms);
  test.input(65ms, 66ms, 170);
  const auto early = test.work(66ms);
  HDRSHOT_CHECK(early.blocked && early.wake == test.base + 66666666ns);
  HDRSHOT_CHECK(!test.work(67ms).blocked);
  HDRSHOT_CHECK(!test.work(72ms).blocked);
  auto plan = test.sink->video_plan();
  plan.revision = plan.admission_revision = 3;
  plan.fps = 15;
  test.sink->update(plan);
  test.submit_at(72ms, test.converter);
  check_retry(test, 65ms, 66ms);
  const auto due = 33333333ns + 66666666ns;
  const auto waiting = test.work(73ms);
  HDRSHOT_CHECK(waiting.blocked && waiting.wake == test.base + due);
  test.send(due);
  const auto& frame = test.sink->frames.back();
  HDRSHOT_CHECK(frame.plan == plan && frame.capture == 3 && frame.stamp == 104666 &&
                !frame.key && !test.owner.admission.waiting());
  HDRSHOT_CHECK(test.sink->reports.size() == 2 && test.sink->reports.back().first_pts_us == frame.stamp);
  // An updated live input can predate both a still refresh and approval.
  HDRSHOT_CHECK(refresh_at(test, 1000));
  auto later = plan;
  later.revision = later.admission_revision = 4;
  test.sink->update(later);
  test.prepare(1010ms);
  test.input(990ms, 1015ms, 190);
  test.send(1s + 66666666ns);
  HDRSHOT_CHECK(test.sink->frames.back().stamp == 1066666 && test.sink->frames.back().capture == 4 &&
                !CMTimeCompare(test.owner.last_submitted, test.time(990ms)));
  test.feed(1140);
  HDRSHOT_CHECK(test.sink->frames.back().capture == 4 && !test.owner.admission.waiting());
}

void reconfigure(bool newer) {
  Trial test;
  test.feed(0);
  auto plan = test.sink->video_plan();
  plan.revision = 3;
  plan.target_bps = plan.peak_bps = 800000;
  test.input(40ms, 41ms, 170);
  ChangeDuringConversion change{test, plan, [&] {
    if (newer) {
      scripted_host = test.time(43ms);  // Advance the worker past the new callback.
      test.input(42ms, 43ms, 211);
    }
  }};
  test.submit_at(41ms, change);
  HDRSHOT_CHECK(test.owner.next_submission == 1 && test.sink->reports.size() == 1);
  check_retry(test, newer ? 42ms : 40ms, newer ? 43ms : 41ms);
  test.prepare(44ms);
  test.send(44ms);
  HDRSHOT_CHECK(!refresh_at(test, 999) && refresh_at(test, 1000));
  const auto& sink = *test.sink;
  HDRSHOT_CHECK(sink.frames.size() == 3 && !sink.frames[1].key && sink.frames[2].key);
  HDRSHOT_CHECK(sink.frames[1].stamp == (newer ? 42000 : 40000) && sink.frames[2].stamp == 1000000);
  HDRSHOT_CHECK(sink.reports.size() == 2 && sink.reports.back().revision == 3 &&
                sink.reports.back().first_pts_us == sink.frames[1].stamp);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  check_luma(decoder, sink.frames[0], 95);
  check_luma(decoder, sink.frames[1], newer ? 211 : 170);
  check_luma(decoder, sink.frames[2], newer ? 211 : 170);
}

void cancel_during_change() {
  enum class Cut { stop, scope, protection, generation };
  for (auto cut : {Cut::stop, Cut::scope, Cut::protection, Cut::generation}) {
    Trial test;
    test.feed(0);
    auto& c = test.owner;
    auto plan = test.sink->video_plan();
    plan.revision = 3;
    plan.target_bps = plan.peak_bps = 800000;
    if (cut == Cut::generation) {
      plan.generation = plan.admission_revision = 3;
      plan.request_idr = true;
    }
    test.input(40ms, 41ms, 170);
    ChangeDuringConversion change{test, plan, [&] {
      if (cut == Cut::stop) c.stop({{1}, RecordingStopReason::user, test.base + 42ms, 1});
      if (cut == Cut::scope) c.request.scope_gate->interrupt(test.base + 42ms);
      if (cut == Cut::protection) c.active_stream = nil;
    }};
    test.submit_at(41ms, change);
    drain_cast(test);
    HDRSHOT_CHECK(c.pending.empty() && c.next_submission == 1 && test.sink->frames.size() == 1 &&
                  test.sink->reports.size() == 1 && test.sink->stops == (cut == Cut::stop));
    if (cut == Cut::generation) {
      test.prepare(45ms);
      HDRSHOT_CHECK(!c.admission.accepted && !c.last_surface && !c.accepted_surface);
      test.feed(90);
      const auto& fresh = test.sink->frames.back();
      HDRSHOT_CHECK(fresh.plan.generation == 3 && fresh.key && fresh.capture == 3 && fresh.stamp == 90000);
    }
  }
}

// VT has drained. Park the first real result back at its callback boundary
// so the other events below are deterministic, including the flush deadline.
auto hold_first_callback(Trial& test) {
  auto& c = test.owner;
  HDRSHOT_CHECK(!c.encoded_samples.empty() && c.encoded_samples.front().sample && c.in_flight.empty());
  auto held = c.encoded_samples.front();
  c.encoded_samples.pop_front();
  const std::shared_ptr<std::remove_pointer_t<CMSampleBufferRef>> sample(held.sample, CFRelease);
  HDRSHOT_CHECK(!CMTimeCompare(held.submission.expected_pts, test.time(40ms)));
  held.submission.submitted = test.base + 40ms;
  c.in_flight.emplace(held.token, held.submission);
  return [&c, held, sample] { Capture::encoded(&c, held.token, held.status, held.flags, sample.get()); };
}

void reversed_callbacks() {
  Trial test;
  auto& c = test.owner;
  test.feed(0);
  test.feed(40, false);
  test.feed(80, false);
  HDRSHOT_CHECK(c.encoded_samples.size() == 2);
  const auto deliver_first = hold_first_callback(test);
  c.process_encoded();  // P2 alone must not advance the reference chain.
  HDRSHOT_CHECK(test.sink->frames.size() == 1 && c.encoded_samples.size() == 1);
  const auto waiting = test.work(90ms);
  HDRSHOT_CHECK(!waiting.drain && waiting.wake == test.base + 110ms);
  const auto due = test.work(110ms);
  HDRSHOT_CHECK(due.drain && !CMTimeCompare(due.through, test.time(40ms)));
  deliver_first();
  drain_cast(test);
  HDRSHOT_CHECK(test.sink->frames.size() == 3 && test.sink->reports.size() == 1 && !c.cast_needs_sync);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  for (int i = 0; i < 3; ++i) {
    const auto& frame = test.sink->frames[i];
    HDRSHOT_CHECK(frame.stamp == i * 40000 && frame.key == (i == 0) && frame.capture == 2);
    check_luma(decoder, frame, 95 + (40 * i) % 64);
  }
}

// Both B surfaces have the same approval marker. An idle worker iteration
// while B1 is still in VT must not make B1 the permanent still after B2.
void latest_approved_surface(bool drop_second) {
  Trial test;
  auto& c = test.owner;
  auto& sink = *test.sink;
  test.feed(0);
  auto b = sink.video_plan();
  b.revision = b.admission_revision = 3;
  sink.update(b);
  test.prepare(10ms);
  test.feed(40, false);
  const auto deliver_first = hold_first_callback(test);
  if (drop_second) drop_count = 1;
  test.feed(80, false);
  HDRSHOT_CHECK(!drop_count && c.in_flight.size() == 1);
  c.process_encoded();
  test.prepare(85ms);
  HDRSHOT_CHECK(c.admission.accepted == 2 && sink.frames.size() == 1 &&
                c.encoded_samples.size() == (drop_second ? 0u : 1u));
  deliver_first();
  drain_cast(test);
  HDRSHOT_CHECK(c.admission.accepted == 3 && !c.admission.waiting() &&
                sink.frames.size() == (drop_second ? 2u : 3u));
  HDRSHOT_CHECK(sink.reports.size() == (drop_second ? 3u : 2u) &&
                sink.reports.back().status == CastVideoStatus::applied &&
                sink.reports.back().revision == 3 && sink.reports.back().first_pts_us == 40000);
  if (drop_second) {
    HDRSHOT_CHECK(sink.reports[1].status == CastVideoStatus::dropped && sink.reports[1].first_pts_us == -1);
    // C joins after the drop. The latest protected pixels must win over B1.
    b.revision = b.admission_revision = 4;
    sink.update(b);
    test.prepare(100ms);
  }
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  const auto check = [&](const Sink::Video& frame, int ms, bool key, std::uint64_t revision, int code) {
    HDRSHOT_CHECK(frame.stamp == ms * 1000LL && frame.key == key && frame.plan.generation == 2 &&
                  frame.plan.revision == revision && frame.plan.admission_revision == revision &&
                  frame.capture == revision);
    check_luma(decoder, frame, code);
  };
  check(sink.frames[0], 0, true, 2, 95);
  check(sink.frames[1], 40, false, 3, 135);
  if (!drop_second) check(sink.frames[2], 80, false, 3, 111);
  for (int ms : {1000, 2000}) {
    HDRSHOT_CHECK(!refresh_at(test, ms - 1) && refresh_at(test, ms));
    check(sink.frames.back(), ms, true, b.revision, 111);
    HDRSHOT_CHECK(c.admission.accepted == b.revision && !c.admission.waiting());
  }
  if (drop_second) {
    test.feed(2050);
    HDRSHOT_CHECK(sink.frames.back().capture == 4 && !c.admission.waiting());
  }
}

// Keep the newest ordered input behind a prior admission in flight. The
// observed approval time is an output floor even for an older last image.
enum class Race { restart, during_retry, after_retry };
void newer_behind_first_proof(bool stale_display, Race race = Race::restart) {
  const bool restart = race == Race::restart;
  const bool after = race == Race::after_retry;
  const auto x_received = restart ? 76ms : 91ms;
  const auto pop = restart ? 80ms : 92ms;
  const auto y_source = restart ? 78ms : 92ms;
  const auto y_received = restart ? 81ms : (after ? 95ms : 93ms);
  const auto approved = restart ? 83ms : 94ms;
  const auto shown = stale_display ? 5ms : y_source;
  Trial test;
  auto& c = test.owner;
  auto& sink = *test.sink;
  test.feed(0);
  auto plan = sink.video_plan();
  HDRSHOT_CHECK(sink.frames.size() == 1 && sink.frames.front().capture == 2 && sink.frames.front().key &&
                plan.generation == 2 && !plan.request_idr);
  plan.revision = plan.admission_revision = 3;
  if (restart) {
    plan.generation = 3;
    plan.request_idr = true;
  }
  sink.update(plan);
  test.prepare(10ms);
  test.feed(40, false);
  const auto deliver_first = hold_first_callback(test);
  const auto b = c.admission;
  test.input(75ms, x_received, 61);  // X leaves the worker slot.
  const auto work = test.work(pop);
  const auto previous = restart ? 0u : 2u;
  HDRSHOT_CHECK(!work.blocked && !work.drain && !work.refresh && c.admission.accepted == previous);
  auto x = c.pending.front();
  c.pending.pop_front();
  const mac_cast::Image original(x.pixel, CVPixelBufferRelease);
  // B1 had no display attachment. In both callback orders Y predates C.
  // An older display time can violate the source floor or regress behind X.
  const auto enqueue_y = [&] {
    const auto received = test.time(y_received);
    const SourceClock clock(received);
    HDRSHOT_CHECK(!c.submitted_order.displayed && !CMTimeCompare(b.lower, test.time(10ms)));
    HDRSHOT_CHECK(b.allows(x.source, x.displayed, x.obtained));
    HDRSHOT_CHECK(b.allows(test.time(y_source), test.time(shown), received) == !(restart && stale_display));
    if (!restart) {
      HDRSHOT_CHECK(!CMTimeCompare(b.accepted_lower, test.time(0ms)));
      HDRSHOT_CHECK(mac_cast::captured_between(test.time(y_source), test.time(shown), received,
                                             b.accepted_lower, received));
    }
    if (stale_display) {
      // X may be in flight or deferred. Both cases protect the last valid
      // display watermark without consulting any viewer's approval time.
      auto pixel = synthetic(c.request.resolved, 192);
      c.enqueue(pixel, test.time(y_source), 0, received, test.time(shown));
      CVPixelBufferRelease(pixel);
      HDRSHOT_CHECK(c.pending.size() == (after ? 1u : 0u));
      return;
    }
    test.input(y_source, y_received, 192, shown);
    const auto& y = c.pending.front();
    HDRSHOT_CHECK(y.displayed && !CMTimeCompare(*y.displayed, test.time(shown)) &&
                  !CMTimeCompare(y.source, test.time(y_source)) && !CMTimeCompare(y.obtained, received));
  };
  if (!after) enqueue_y();
  plan.revision = plan.admission_revision = 4;
  sink.update(plan);
  {
    const SourceClock clock(test.time(approved));
    x.pixel = CVPixelBufferRetain(original.get());
    HDRSHOT_CHECK(c.submit(x, test.converter, test.base + pop));
  }
  HDRSHOT_CHECK(c.admission.accepted == previous && c.admission.revision == 4 &&
                !CMTimeCompare(c.admission.lower, test.time(approved)) && c.next_submission == 2);
  if (after) {
    check_retry(test, 75ms, x_received, plan.generation);
    enqueue_y();
  }
  const auto chosen = stale_display ? 75ms : y_source;
  check_retry(test, chosen, stale_display ? x_received : y_received, plan.generation);
  if (!restart) {
    const auto waiting = test.work(95ms);
    HDRSHOT_CHECK(waiting.blocked && !waiting.drain && waiting.wake == test.base + 110ms);
  }
  {
    const SourceClock clock(test.time(restart ? 85ms : 96ms));
    deliver_first();
    drain_cast(test);
  }
  HDRSHOT_CHECK(sink.frames.size() == 2 && sink.frames.back().capture == 3 && sink.frames.back().key == restart &&
                sink.frames.back().plan.generation == plan.generation && sink.frames.back().plan.revision == 3 &&
                sink.frames.back().stamp == 40000 && sink.reports.size() == 1 && c.admission.accepted == 3 &&
                !CMTimeCompare(c.admission.accepted_lower, test.time(10ms)));
  // CastQueue::video clears the refresh request on an earlier same-settings
  // IDR. Sink only does so on the current revision. Match the production gate.
  if (restart) {
    std::lock_guard lock(sink.mutex);
    sink.plan.request_idr = false;
  }
  test.prepare(restart ? 86ms : 97ms);
  test.send(restart ? 90ms : 100ms);
  HDRSHOT_CHECK(sink.frames.back().stamp == approved / 1us && !sink.frames.back().key &&
                sink.frames.back().capture == 4 && sink.frames.back().plan.admission_revision == 4);
  HDRSHOT_CHECK(sink.reports.size() == 2 && sink.reports.back().revision == 4 &&
                sink.reports.back().status == CastVideoStatus::applied && sink.reports.back().first_pts_us == approved / 1us);
  const int idr = restart ? 1040 : 1000;
  HDRSHOT_CHECK(!refresh_at(test, idr - 1) && refresh_at(test, idr));
  HDRSHOT_CHECK(sink.frames.size() == 4 && sink.frames.back().key && sink.frames.back().capture == 4 &&
                sink.frames.back().stamp == idr * 1000LL && sink.frames.back().plan.admission_revision == 4 &&
                sink.reports.size() == 2 && c.admission.accepted == 4 && !c.admission.waiting());
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  if (!restart) check_luma(decoder, sink.frames[0], 95);
  check_luma(decoder, sink.frames[1], 135);
  check_luma(decoder, sink.frames[2], stale_display ? 61 : 192);
  check_luma(decoder, sink.frames[3], stale_display ? 61 : 192);
}

// Y can prove C whether it replaces a deferred X or enters an empty slot.
// Z must preserve source and display order even when B's IDR drops.
enum class FirstInput { retry, direct, consecutive };
void first_proof_replaced_twice(bool fresh_z, bool y_has_display = true, FirstInput path = FirstInput::retry) {
  Trial test;
  auto& c = test.owner;
  auto& sink = *test.sink;
  test.feed(0);
  auto plan = sink.video_plan();
  plan.generation = plan.revision = plan.admission_revision = 3;
  plan.request_idr = true;
  sink.update(plan);
  test.prepare(10ms);
  test.feed(40, false);
  [[maybe_unused]] const auto held = hold_first_callback(test);
  HDRSHOT_CHECK(c.in_flight.size() == 1 && !c.admission.accepted);
  const auto& [token, b] = *c.in_flight.begin();
  HDRSHOT_CHECK(b.require_idr && b.capture_revision == 3 && !CMTimeCompare(b.capture_lower, test.time(10ms)));
  const auto held_token = token;
  plan.revision = plan.admission_revision = 4;
  if (path == FirstInput::retry) {
    test.input(58ms, 73500us, 61);
    const auto ready = test.work(74ms);
    HDRSHOT_CHECK(!ready.blocked && !ready.drain && !ready.refresh);
    const auto x = c.pending.front();
    c.pending.pop_front();
    sink.update(plan);
    const SourceClock clock(test.time(75ms));
    HDRSHOT_CHECK(c.submit(x, test.converter, test.base + 74ms));
    check_retry(test, 58ms, 73500us, 3);
  } else {
    sink.update(plan);
    test.prepare(75ms);
    HDRSHOT_CHECK(c.pending.empty() && c.in_flight.size() == 1 && !c.admission.accepted);
  }
  HDRSHOT_CHECK(c.admission.revision == 4 && !CMTimeCompare(c.admission.lower, test.time(75ms)));
  {
    const SourceClock clock(test.time(77ms));
    const auto shown = y_has_display ? std::optional{test.time(76ms)} : std::nullopt;
    auto y = synthetic(c.request.resolved, 183);
    c.enqueue(y, test.time(76ms), 0, test.time(77ms), shown);
    CVPixelBufferRelease(y);
    HDRSHOT_CHECK(c.pending.size() == 1);
    auto& queued = c.pending.front();
    HDRSHOT_CHECK(!CMTimeCompare(queued.source, test.time(76ms)) && !CMTimeCompare(queued.obtained, test.time(77ms)) &&
                  queued.displayed.has_value() == y_has_display &&
                  (!shown || !CMTimeCompare(*shown, *queued.displayed)));
    HDRSHOT_CHECK(c.admission.allows(queued.source, queued.displayed, queued.obtained));
    queued.received = test.base + 77ms;
  }
  // Consecutive callbacks can both arrive before the worker examines Y.
  if (path != FirstInput::consecutive) {
    const auto waiting = test.work(78ms);
    HDRSHOT_CHECK(waiting.blocked && !waiting.drain && waiting.wake == test.base + 110ms);
  }
  {
    const SourceClock clock(test.time(95ms));
    const auto shown = test.time(fresh_z ? 94ms : y_has_display ? 62ms : 9ms);
    const bool within_source = fresh_z || y_has_display;
    HDRSHOT_CHECK(mac_cast::captured_between(test.time(94ms), shown, test.time(95ms), b.capture_lower,
                                             test.time(95ms)) == within_source);
    HDRSHOT_CHECK(c.admission.allows(test.time(94ms), shown, test.time(95ms)) == within_source);
    auto z = synthetic(c.request.resolved, 121);
    c.enqueue(z, test.time(94ms), 0, test.time(95ms), shown);
    CVPixelBufferRelease(z);
    HDRSHOT_CHECK(c.pending.size() == 1);
    if (!CMTimeCompare(c.pending.front().source, test.time(94ms))) c.pending.front().received = test.base + 95ms;
  }
  {
    const SourceClock clock(test.time(96ms));
    Capture::encoded(&c, held_token, noErr, kVTEncodeInfo_FrameDropped, nullptr);
    HDRSHOT_CHECK(c.in_flight.empty() && c.encoded_samples.size() == 1);
    c.process_encoded();
  }
  HDRSHOT_CHECK(!c.admission.accepted && c.next_submission == 2 && sink.frames.size() == 1 && sink.reports.size() == 1);
  test.prepare(97ms);
  test.send(100ms);
  const auto& first = sink.frames.back();
  HDRSHOT_CHECK(first.key && first.stamp == (fresh_z ? 94000 : 76000) && first.plan == plan && first.capture == 4);
  HDRSHOT_CHECK(c.admission.accepted == 4 && !c.admission.waiting() && sink.reports.size() == 2 &&
                sink.reports.back().status == CastVideoStatus::applied && sink.reports.back().revision == 4 &&
                sink.reports.back().generation == 3 && sink.reports.back().first_pts_us == first.stamp);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  check_luma(decoder, first, fresh_z ? 121 : 183);
}

// Hold B's first real AU at the callback boundary while C is approved and
// changes the bitrate during conversion of X. X was captured after B, before C.
void overlapping_approvals(bool accept_b) {
  Trial test;
  auto& c = test.owner;
  auto& sink = *test.sink;
  test.feed(0);  // A
  const auto a = sink.video_plan();
  auto b = a;
  b.revision = b.admission_revision = 3;
  sink.update(b);
  test.prepare(10ms);
  test.feed(40, false);
  HDRSHOT_CHECK(c.encoded_samples.size() == 1 && c.encoded_samples.front().submission.capture_revision == 3 &&
                c.encoded_samples.front().submission.plan == b);
  const auto deliver_b = hold_first_callback(test);

  auto next = b;
  next.revision = next.admission_revision = 4;
  next.target_bps = next.peak_bps = 800000;
  test.input(80ms, 81ms, 191);
  ChangeDuringConversion change{test, next};
  test.submit_at(81ms, change);
  check_retry(test, 80ms, 81ms);
  test.prepare(85ms);
  HDRSHOT_CHECK(c.admission.accepted == 2 && c.admission.revision == 4 &&
                !CMTimeCompare(c.admission.lower, test.time(85ms)));
  const auto waiting = test.work(86ms);
  HDRSHOT_CHECK(waiting.blocked && !waiting.drain && waiting.wake == test.base + 110ms);
  HDRSHOT_CHECK(c.next_submission == 2 && sink.frames.size() == 1 && sink.reports.size() == 1);

  // A callback can move from in_flight to encoded_samples after the worker
  // has selected a surface. The final submit check must cover that case too.
  deliver_b();
  HDRSHOT_CHECK(c.in_flight.empty() && c.encoded_samples.size() == 1);
  test.submit_at(87ms, test.converter);
  HDRSHOT_CHECK(c.next_submission == 2);
  check_retry(test, 80ms, 81ms);
  sink.reject = !accept_b;
  c.process_encoded();
  sink.reject = false;
  const auto authorized = accept_b ? 3u : 2u;
  HDRSHOT_CHECK(c.admission.accepted == authorized && c.admission.waiting() && sink.reports.size() == 1);
  HDRSHOT_CHECK(c.cast_needs_sync == !accept_b && sink.frames.size() == (accept_b ? 2u : 1u));
  test.send(90ms);
  const auto& x = sink.frames.back();
  HDRSHOT_CHECK(x.plan == next && x.stamp == 85000 && x.capture == 4 && x.key == !accept_b);
  HDRSHOT_CHECK(c.admission.accepted == 4 && !c.admission.waiting() && !c.cast_needs_sync);
  HDRSHOT_CHECK(sink.reports.size() == 2 && sink.reports.front().revision == 2);
  const auto& applied = sink.reports.back();
  HDRSHOT_CHECK(applied.status == CastVideoStatus::applied && applied.first_pts_us == x.stamp &&
                applied.revision == 4 && applied.generation == 2 && applied.fps == 30 &&
                applied.target_bps == 800000 && applied.peak_bps == 800000);

  // C receives the retained X only on a subsequent shared IDR.
  const int idr = accept_b ? 1000 : 1085;
  HDRSHOT_CHECK(!refresh_at(test, idr - 1) && refresh_at(test, idr));
  HDRSHOT_CHECK(sink.frames.back().capture == 4 && !c.admission.waiting());
  test.feed(idr + 50);
  HDRSHOT_CHECK(!c.admission.waiting() && c.admission.accepted == 4);
  HDRSHOT_CHECK(!refresh_at(test, idr + 999) && refresh_at(test, idr + 1000));
  HDRSHOT_CHECK(sink.reports.size() == 2 && !sink.bad_reports && !sink.late && !c.failure);

  // Sink deliberately accepts more than CastQueue::video. Check the issued
  // plan and the production queue's capture bounds on every delivered AU.
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  std::size_t n = 0;
  std::uint64_t previous = 0;
  const auto check = [&](CastVideoPlan issued, int ms, bool key, std::uint64_t marker, int code) {
    HDRSHOT_CHECK(n < sink.frames.size());
    const auto& frame = sink.frames[n++];
    issued.request_idr = frame.plan.request_idr;
    HDRSHOT_CHECK(frame.plan == issued && frame.stamp == ms * 1000LL && frame.key == key);
    HDRSHOT_CHECK(frame.capture == marker && frame.capture >= previous && frame.capture <= issued.admission_revision &&
                  (frame.capture == issued.admission_revision || (previous && frame.capture == previous)));
    previous = frame.capture;
    check_luma(decoder, frame, code);
  };
  check(a, 0, true, 2, 95);
  if (accept_b) check(b, 40, false, 3, 135);
  check(next, 85, !accept_b, 4, 191);
  check(next, idr, true, 4, 191);
  const int fresh = 95 + (idr + 50) % 64;
  check(next, idr + 50, false, 4, fresh);
  check(next, idr + 1000, true, 4, fresh);
  HDRSHOT_CHECK(n == sink.frames.size());
}


void answer_snapshot(SnapshotReply completion, CMTime pts) {
  CVPixelBufferRef raw{};
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, shot_config.width, shot_config.height,
                                    shot_config.pixelFormat, nullptr, &raw));
  CMVideoFormatDescriptionRef format{};
  HDRSHOT_CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(nullptr, raw, &format));
  const CMSampleTimingInfo timing{kCMTimeInvalid, pts, kCMTimeInvalid};
  CMSampleBufferRef sample{};
  HDRSHOT_CHECK(!CMSampleBufferCreateReadyWithImageBuffer(nullptr, raw, format, &timing, &sample));
  completion(sample, nil);
  CFRelease(sample);
  CFRelease(format);
  CFRelease(raw);
}

// Use the delegate, startup audio timeline and worker loop with CastQueue's
// initial locally configured (non-Moonlight, marker zero) plan.
void cold_start(bool fallback) {
  auto sink = std::make_shared<Sink>();
  const auto trace = std::make_shared<test::TraceTotals>();
  sink->observer = trace;
  Stream t(0, false, sink);
  auto& c = t.owner;
  c.audio.emplace(c.request.attempt.value, recording_audio_rate, audio_limits);
  HDRSHOT_CHECK(!c.encoder_plan.moonlight && !c.admission.revision);
  auto* observer = [[HdrShotRecordingSource alloc] initWithCapture:&c];
  const auto at = [&](MediaTime offset) { return c.source_time(c.host_snapshot + offset); };
  std::this_thread::sleep_until(c.host_snapshot + 12ms);
  auto* stream = (SCStream*)[NSObject new];
  const auto callback = [&](SCFrameStatus status, MediaTime at_source, MediaTime obtained, int code) {
    SourceClock now(at(obtained));
    OwnedPixel pixel(synthetic(c.request.resolved, code), CVPixelBufferRelease);
    CMVideoFormatDescriptionRef format{};
    HDRSHOT_CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(nullptr, pixel.get(), &format));
    CMSampleBufferRef sample{};
    const CMSampleTimingInfo time{kCMTimeInvalid, at(at_source), kCMTimeInvalid};
    HDRSHOT_CHECK(!CMSampleBufferCreateReadyWithImageBuffer(nullptr, pixel.get(), format, &time, &sample));
    NSMutableDictionary* info = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, true) firstObject];
    info[SCStreamFrameInfoStatus] = @(status);
    if (at_source > 0ns) info[SCStreamFrameInfoDisplayTime] = @(CMClockConvertHostTimeToSystemUnits(at(at_source)));
    [observer stream:stream didOutputSampleBuffer:sample ofType:SCStreamOutputTypeScreen];
    CFRelease(sample);
    CFRelease(format);
  };
  if (!fallback) callback(SCFrameStatusComplete, 15521us, 10ms, 173);
  callback(SCFrameStatusComplete, -1ms, 11ms, 40);  // cannot evict the only valid first frame
  callback(SCFrameStatusIdle, 12ms, 12ms, 80);
  [observer detach];
  if (fallback) {
    HDRSHOT_CHECK(c.pending.empty() && c.needs_startup_snapshot(0ns));
    c.request.resolved.selection.display.id = {mac_cast::fake_display};
    install_synthetic_stream(c);
  } else {
    HDRSHOT_CHECK(c.pending.size() == 1 && !CMTimeCompare(c.pending.front().source, at(15521us)));
  }
  std::exception_ptr error;
  std::thread worker([&] { @autoreleasepool {
    try {
      if (fallback) {
        // The only Complete failed. Let the worker itself request a
        // screenshot, then exercise the system completion and startup VT.
        on_snapshot = [](SnapshotReply reply) {
          answer_snapshot(reply, CMTimeAdd(mac_cast::host_time(), CMTimeMake(1, 1)));
        };
        struct Convert {
          ResolvedRecording mode;
          CVPixelBufferRef convert(CVPixelBufferRef image) {
            HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_64RGBAHalf);
            return synthetic(mode, 173);
          }
        } convert{c.request.resolved};
        c.process_pending(convert);
      } else c.process_pending(t.converter);
    } catch (...) { error = std::current_exception(); }
  } });
  const auto deadline = RecordingClock::now() + 2s;
  while (RecordingClock::now() < deadline) {
    {
      std::lock_guard lock(c.mutex);
      if (c.first_sync || c.failure) break;
    }
    std::this_thread::sleep_for(1ms);
  }
  c.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  worker.join();
  if (error) std::rethrow_exception(error);
  HDRSHOT_CHECK(c.first_sync && !c.failure && !c.active_snapshot);
  HDRSHOT_CHECK(c.timeline.origin() == media_time(fallback ? c.surface_image.sample.obtained : at(10ms)));
  HDRSHOT_CHECK(sink->frames.size() == 1 && !sink->frames[0].capture &&
                sink->frames[0].stamp == 0 && sink->frames[0].key);
  HDRSHOT_CHECK((*trace)[CastMetric::source_ahead_queue] == 1 &&
                (*trace)[CastMetric::source_ahead_submit] == 1 &&
                (*trace)[CastMetric::mac_both_ahead] == !fallback &&
                (*trace)[CastMetric::snapshot] == fallback &&
                (*trace)[CastMetric::capture_reject] == 1 && (*trace)[CastMetric::idle] == 1);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  check_luma(decoder, sink->frames.front(), 173);
}

// If a newer SCK callback arrives during every conversion, the selected
// primary still owns its slot. Check both an actual restart and a new viewer.
void continuous_input() {
  for (bool restart : {false, true}) {
    Trial t(60);
    t.feed(0);
    auto plan = t.sink->video_plan();
    plan.revision = plan.admission_revision = 3;
    if (restart) {
      plan.generation = 3;
      plan.request_idr = true;
    }
    t.sink->update(plan);
    t.prepare(20ms);
    t.input(40ms, 40ms, 80);
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    if (!restart) check_luma(decoder, t.sink->frames.front(), 95);
    for (int i = 0; i < 6; ++i) {
      const auto at = 40ms + i * 16666667ns;
      struct Compete {
        Trial& t;
        MediaTime next;
        int code;
        CVPixelBufferRef convert(CVPixelBufferRef input) {
          scripted_host = t.time(next);
          t.input(next, next, code);
          return CVPixelBufferRetain(input);
        }
      } compete{t, at + 16666667ns, 90 + i * 10};
      HDRSHOT_CHECK(!t.work(at).blocked);
      t.submit_at(at, compete);
      drain_cast(t);
      HDRSHOT_CHECK(t.sink->frames.size() == 2u + i && t.owner.pending.size() == 1);
      const auto& delivered = t.sink->frames.back();
      HDRSHOT_CHECK(delivered.capture == 3 && delivered.key == (restart && !i) &&
                    delivered.plan.generation == plan.generation && delivered.stamp == at / 1us);
      check_luma(decoder, delivered, 80 + i * 10);
    }
    t.send(140ms + 2ns);
    check_luma(decoder, t.sink->frames.back(), 140);
  }
}

void idr_approval_race() {
  Trial t;
  t.feed(0);
  auto plan = t.sink->video_plan();
  ++plan.revision;
  plan.request_idr = true;
  t.sink->update(plan);
  t.prepare(40ms);
  t.input(45ms, 46ms, 187);
  ++plan.revision;
  plan.admission_revision = plan.revision;
  ChangeDuringConversion change{t, plan};
  t.submit_at(46ms, change);
  HDRSHOT_CHECK(t.sink->frames.size() == 1 && t.owner.next_submission == 1);
  check_retry(t, 45ms, 46ms);
  t.prepare(50ms);
  t.send(50ms);
  const auto& key = t.sink->frames.back();
  HDRSHOT_CHECK(key.key && key.capture == 4 && key.stamp == 50000 && key.plan == plan);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  check_luma(decoder, key, 187);
  HDRSHOT_CHECK(refresh_at(t, 1050));
  check_luma(decoder, t.sink->frames.back(), 187);
}

// X is future-dated, Y is the final newer acquisition. Duplicate X must
// not evict Y, even if X has since crossed into the local clock's past.
void repeated_lead() {
  using M = CastMetric;
  enum class Scenario { queued, caught_up, submitted, restart, wrapped };
  for (const auto scenario : {Scenario::queued, Scenario::caught_up, Scenario::submitted,
                              Scenario::restart, Scenario::wrapped}) {
    auto sink = std::make_shared<Sink>();
    const auto trace = std::make_shared<test::TraceTotals>();
    sink->observer = trace;
    Trial t(30, sink);
    auto& c = t.owner;
    const bool submitted = scenario == Scenario::submitted || scenario == Scenario::wrapped;
    const bool restart = scenario == Scenario::restart;
    const auto x = submitted ? CMTimeMake(std::numeric_limits<std::int64_t>::max(), 1) : t.time(15521us);
    OwnedPixel first(synthetic(c.request.resolved, 60), CVPixelBufferRelease);
    const auto original = [&](MediaTime at) {
      SourceClock now(t.time(at));
      c.enqueue(first.get(), x, 0, t.time(at), x);
    };
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    original(submitted ? 0ms : 10ms);
    if (submitted) {
      t.send(0ms);
      check_luma(decoder, sink->frames.back(), 60);
      if (scenario == Scenario::wrapped) {
        for (int i = 1; i <= 20; ++i) t.input(i * 100us + 3ms, i * 100us, 81);
      }
    } else if (restart) {
      auto next = sink->video_plan();
      next.generation = next.revision = next.admission_revision = 3;
      next.request_idr = true;
      sink->update(next);
      t.prepare(10500us);
      HDRSHOT_CHECK(c.pending.empty() && !c.last_surface && !c.admission.accepted);
    }
    const auto y = submitted ? 10ms : 11ms;
    t.input(y, y, 185);
    const auto acquired = c.pending.front().acquisition;
    original(scenario == Scenario::caught_up ? 16ms : y + 1ms);
    HDRSHOT_CHECK(c.pending.size() == 1 && c.pending.front().acquisition == acquired &&
                  !CMTimeCompare(c.pending.front().source, t.time(y)) && (*trace)[M::mac_reject_pending_pts] == 1);
    t.send(40ms);
    HDRSHOT_CHECK(sink->frames.back().capture == (restart ? 3u : 2u));
    check_luma(decoder, sink->frames.back(), 185);
    HDRSHOT_CHECK(refresh_at(t, 1100));
    check_luma(decoder, sink->frames.back(), 185);
    // The original extreme stamp is not a watermark. Another distinct
    // positive lead remains admissible after recovery in every scenario.
    t.input(1155ms, 1150ms, 135);
    t.send(1150ms);
    check_luma(decoder, sink->frames.back(), 135);
    HDRSHOT_CHECK((*trace)[M::capture_reject] == 1 && !trace->mismatched_batches);
  }
}

void clock_recovery() {
  using M = CastMetric;
  for (const auto delay : {55ms, 200ms}) {
    auto sink = std::make_shared<Sink>();
    const auto trace = std::make_shared<test::TraceTotals>();
    sink->observer = trace;
    Trial t(30, sink);
    auto& c = t.owner;
    t.input(0ms, 0ms, 61);
    for (int i = 1; i <= 3; ++i) t.input(i * 16ms + 5521us, i * 16ms, 61 + i * 30);
    t.send(delay);
    HDRSHOT_CHECK((*trace)[M::source_ahead_max_us] == 5521 && (*trace)[M::mac_both_ahead] == 3 &&
        (*trace)[M::source_ahead_queue] == 3 && (*trace)[M::source_ahead_submit] == 1 &&
        (*trace)[M::replaced] == 3 && !(*trace)[M::capture_reject]);
    HDRSHOT_CHECK(!CMTimeCompare(c.last_submitted, t.time(48ms)) && !c.submitted_order.displayed);
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    check_luma(decoder, sink->frames.front(), 151);
    // Recover from a future first timestamp. A later legitimate callback
    // can still begin just before the clamped origin.
    t.input(46ms, delay + 40ms, 71);
    t.send(delay + 40ms);
    check_luma(decoder, sink->frames.back(), 71);
    t.input(47ms, delay + 80ms, 81);
    t.send(delay + 80ms);
    check_luma(decoder, sink->frames.back(), 81);
    OwnedPixel image(synthetic(c.request.resolved, 122), CVPixelBufferRelease);
    const auto huge = CMTimeMake(std::numeric_limits<std::int64_t>::max(), 1);
    const SourceClock clock(t.time(500ms));
    c.enqueue(image.get(), huge, 0, t.time(320ms), huge);
    t.send(320ms);
    HDRSHOT_CHECK(!CMTimeCompare(c.last_submitted, t.time(320ms)));
    check_luma(decoder, sink->frames.back(), 122);
    c.enqueue(image.get(), huge, 0, t.time(321ms), huge);  // duplicate
    c.enqueue(image.get(), t.time(46ms), 0, t.time(322ms));  // old
    HDRSHOT_CHECK(c.pending.empty() && (*trace)[M::mac_reject_pending_pts] == 2);
    t.input(319ms, 360ms, 170);
    t.send(360ms);
    check_luma(decoder, sink->frames.back(), 170);
    HDRSHOT_CHECK(sink->frames.size() == 5 && (*trace)[M::source_ahead_queue] == 4 &&
                  (*trace)[M::source_ahead_submit] == 2 && !trace->mismatched_batches);
  }
}

void clock_series() {
  using M = CastMetric;
  struct Clocks { MediaTime pts, display; };
  for (auto [pts, display] : {Clocks{0ns,0ns}, {1ns,0ns}, {1ms,1ms}, {5ms,5ms}, {0ms,5521us}, {5521us,5521us}}) {
    auto sink = std::make_shared<Sink>();
    const auto trace = std::make_shared<test::TraceTotals>();
    sink->observer = trace;
    Trial t(30, sink);
    for (int i = 0; i < 300; ++i) {
      @autoreleasepool {
        const auto at = i * 1'000'000'000ns / 30;
        t.input(at + pts, at, 64 + i % 128, at + display);
        t.send(at);
        HDRSHOT_CHECK(sink->frames.back().stamp == at / 1us &&
                      !CMTimeCompare(t.owner.last_submitted, t.time(at)));
      }
    }
    const auto& n = *trace;
    HDRSHOT_CHECK(n[M::capture_queue] == 300 && n[M::submitted] == 300 &&
                  n[M::encoded] == 300 && !n[M::refresh] && !n[M::replaced] &&
                  !n[M::stale] && !n[M::capture_reject] && !n.mismatched_batches);
    HDRSHOT_CHECK(n[M::source_ahead_queue] == (pts > 0ns ? 300u : 0u) &&
                  n[M::source_ahead_submit] == n[M::source_ahead_queue] &&
                  n[M::mac_both_ahead] == (pts > 0ns && display > 0ns ? 300u : 0u));
  }
}

void still_approval() {
  for (const auto lag : {100ms, 200ms, 400ms}) {
    auto sink = std::make_shared<Sink>();
    const auto trace = std::make_shared<test::TraceTotals>();
    sink->observer = trace;
    Trial t(30, sink);
    auto& c = t.owner;
    t.feed(0);
    t.input(505ms, 500ms, 191);
    if (lag == 400ms) drop_count = 1;
    t.submit_at(500ms, t.converter);
    drain_cast(t);
    const auto evidence = c.surface_image.sample;
    auto next = sink->video_plan();
    next.revision = next.admission_revision = 3;
    sink->update(next);
    t.prepare(500ms + lag);
    HDRSHOT_CHECK(c.admission.waiting() && !c.admission.source_lower.epoch &&
                  !CMTimeCompare(c.admission.source_lower, t.time(0ns)));
    HDRSHOT_CHECK(!refresh_at(t, 999) && refresh_at(t, 1000));
    auto& idr = sink->frames.back();
    HDRSHOT_CHECK(idr.key && idr.stamp == 1000000 && idr.capture == 3 &&
                  !CMTimeCompare(c.surface_image.sample.obtained, t.time(500ms)) &&
                  !CMTimeCompare(c.surface_image.sample.source, t.time(505ms)) &&
                  c.surface_image.sample.sequence == evidence.sequence);
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    check_luma(decoder, idr, 191);
    HDRSHOT_CHECK(refresh_at(t, 2000) && (*trace)[CastMetric::source_ahead_queue] == 1 &&
                  (*trace)[CastMetric::source_ahead_submit] == 1);
    next.revision = next.admission_revision = 4;
    sink->update(next);
    t.prepare(2200ms);
    c.active_rect.origin.x += 1;
    HDRSHOT_CHECK(!refresh_at(t, 3000));
  }
}

void approval_quantization() {
  Trial t;
  t.feed(0);
  auto& c = t.owner;
  const auto origin = *c.timeline.origin();
  HDRSHOT_CHECK(c.timeline.pause(origin + 10ms, origin + 10ms));
  HDRSHOT_CHECK(c.timeline.resume(origin + 15ms, origin + 20ms));
  auto next = t.sink->video_plan();
  next.revision = next.admission_revision = 3;
  t.sink->update(next);
  t.prepare(100ms + 100ns);
  t.input(90ms, 102ms, 118);
  t.send(102ms);
  HDRSHOT_CHECK(t.sink->frames.back().capture == 3 && t.sink->frames.back().stamp == 90001);
  HDRSHOT_CHECK(c.surface_image.sample.sequence && !CMTimeCompare(c.surface_image.sample.source, t.time(90ms)));
  const auto proof = c.admission.retained();
  HDRSHOT_CHECK(proof.minimum(c.timeline) == origin + 90001us);
}

// No OS capture. Use the production screenshot ticket, completion, SCK
// evidence, coalescing and submission code; only the native reply is scripted.
void screenshot_recovery() {
  Stream t;
  auto& c = t.owner;
  c.request.scope_gate = std::make_shared<RecordingScopeGate>(41);
  c.request.resolved.selection.display.id = {mac_cast::fake_display};
  MacRecordingWindowExclusions windows;
  HDRSHOT_CHECK(windows.prepare({1}, {mac_cast::fake_display}, {}).has_value());
  c.protected_windows = windows.protection({1});
  HDRSHOT_CHECK(c.protected_windows->mark_ready(41));
  install_synthetic_stream(c);
  const auto at = [&](MediaTime offset) { return c.source_time(t.base + offset); };
  const auto request = [&](MediaTime offset) {
    SourceClock clock(at(offset));
    c.request_cast_frame(t.base + offset);
    return std::exchange(snapshot_reply, nil);
  };
  const auto reply = [&](SnapshotReply completion, MediaTime offset) {
    SourceClock now(at(offset));
    answer_snapshot(completion, at(offset + 5ms));
  };
  t.feed(0);
  HDRSHOT_CHECK(!t.sink->frames.front().capture && !c.encoder_plan.moonlight && c.last_surface);
  {
    const SourceClock now(at(20ms));
    OwnedPixel preflight(synthetic(c.request.resolved, 41), CVPixelBufferRelease);
    c.enqueue(preflight.get(), at(19ms));
    t.sink->update({2, 1000000, 1000000, 30, false, true, 2, false, false, 2, true});
    HDRSHOT_CHECK(c.prepare_cast(t.sink->video_plan()) && !c.last_surface && c.pending.empty());
  }
  auto failed = request(500ms);
  HDRSHOT_CHECK(failed && c.active_snapshot);
  failed(nullptr, nil);
  HDRSHOT_CHECK(!c.active_snapshot && !request(999ms));
  auto late = request(1s);
  HDRSHOT_CHECK(late && !request(1500ms));
  const auto first = c.active_snapshot;
  auto retry = request(2s);
  HDRSHOT_CHECK(retry && c.active_snapshot && c.active_snapshot != first);
  const auto second = c.active_snapshot;
  reply(late, 2010ms);
  HDRSHOT_CHECK(c.active_snapshot == second && c.pending.empty());
  reply(retry, 2050ms);
  HDRSHOT_CHECK(!c.active_snapshot && c.pending.size() == 1 && c.pending.front().cast_snapshot);
  auto shot = c.pending.front();
  c.pending.pop_front();
  struct Convert {
    ResolvedRecording mode;
    CVPixelBufferRef convert(CVPixelBufferRef image) {
      HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_64RGBAHalf);
      return synthetic(mode, 175);
    }
  } converter{c.request.resolved};
  {
    SourceClock now(at(2050ms));
    HDRSHOT_CHECK(c.submit(shot, converter, t.base + 2050ms));
    drain_cast(t);
  }
  HDRSHOT_CHECK(t.sink->frames.size() == 2 && t.sink->frames.back().key &&
                t.sink->frames.back().capture == 2 && t.sink->frames.back().stamp == 2050000);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  check_luma(decoder, t.sink->frames.back(), 175);
  // A later live receipt can carry a PTS preceding a one-shot. It remains
  // eligible because screenshots never push the primary order forward.
  {
    SourceClock now(at(2100ms));
    OwnedPixel live(synthetic(c.request.resolved, 135), CVPixelBufferRelease);
    c.enqueue(live.get(), at(2049ms));
    HDRSHOT_CHECK(c.pending.size() == 1);
    auto frame = c.pending.front();
    c.pending.clear();
    HDRSHOT_CHECK(c.submit(frame, t.converter, t.base + 2100ms));
    drain_cast(t);
  }
  check_luma(decoder, t.sink->frames.back(), 135);
  auto b = t.sink->video_plan();
  b.revision = b.admission_revision = 3;
  t.sink->update(b);
  {
    SourceClock now(at(4s));
    HDRSHOT_CHECK(c.prepare_cast(b));
  }
  // Outstanding calls remain bounded even if the system never calls back.
  auto old = request(4400ms);
  auto newer = request(5500ms);
  HDRSHOT_CHECK(old && newer && !request(6600ms) && !request(7700ms));
  old(nullptr, nil);
  auto latest = request(8s);
  HDRSHOT_CHECK(latest);
  newer(nullptr, nil);
  HDRSHOT_CHECK(c.active_snapshot);
  // A live input reached VT and left the queue before the snapshot reply.
  // Its image must still win, even if the reply has a newer PTS.
  {
    SourceClock now(at(8050ms));
    OwnedPixel live(synthetic(c.request.resolved, 114), CVPixelBufferRelease);
    c.enqueue(live.get(), at(8050ms));
    HDRSHOT_CHECK(c.pending.size() == 1);
    auto frame = c.pending.front();
    c.pending.clear();
    HDRSHOT_CHECK(c.submit(frame, t.converter, t.base + 8050ms));
  }
  reply(latest, 8100ms);
  HDRSHOT_CHECK(c.pending.empty() && !c.active_snapshot);
  drain_cast(t);
  HDRSHOT_CHECK(t.sink->frames.back().key && t.sink->frames.back().capture == 3);
  check_luma(decoder, t.sink->frames.back(), 114);
}

void startup_fallback() {
  Stream t;
  auto& c = t.owner;
  c.audio.emplace(1, recording_audio_rate, audio_limits);
  OwnedPixel frame(synthetic(c.request.resolved, 124), CVPixelBufferRelease);
  c.enqueue(frame.get(), c.source_time(c.host_snapshot - 1ms));
  HDRSHOT_CHECK(c.pending.empty() && c.needs_startup_snapshot(0ns));
  c.enqueue(frame.get(), c.host_pts, 0, mac_cast::host_time(), c.source_time(c.host_snapshot - 1ms));
  HDRSHOT_CHECK(c.pending.size() == 1);
}

void preflight_retry() {
  auto sink = std::make_shared<Sink>();
  const auto trace = std::make_shared<test::TraceTotals>();
  sink->observer = trace;
  Stream t(0, false, sink);
  auto& c = t.owner;
  t.feed(0);
  const auto at = [&](MediaTime offset) { return c.source_time(t.base + offset); };
  SourceClock now(at(2ms));
  OwnedPixel live(synthetic(c.request.resolved, 178), CVPixelBufferRelease);
  c.enqueue(live.get(), at(7ms));
  HDRSHOT_CHECK(c.pending.size() == 1);
  auto frame = c.pending.front();
  c.pending.clear();
  frame.received = t.base + 2ms;
  HDRSHOT_CHECK(c.submit(frame, t.converter, t.base + 2ms));
  HDRSHOT_CHECK(c.pending.size() == 1 && c.pending.front().acquisition == frame.acquisition &&
                c.pending.front().received == frame.received && c.pending.front().traced_ahead);
  auto retry = c.pending.front();
  c.pending.clear();
  scripted_host = at(100ms);
  HDRSHOT_CHECK(c.submit(retry, t.converter, t.base + 100ms));
  drain_cast(t);
  HDRSHOT_CHECK(sink->frames.size() == 2 && (*trace)[CastMetric::source_ahead_queue] == 1 &&
                (*trace)[CastMetric::source_ahead_submit] == 1 && (*trace)[CastMetric::deferred] == 1);
}
}  // namespace cast_pacing

#pragma once

// Included inside the private namespace of macos_cast_tests.mm.
void drain_cast(Stream& stream) {
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(stream.owner.encoder, kCMTimeInvalid));
  stream.owner.process_encoded();
  HDRSHOT_CHECK(!stream.owner.failure && !stream.sink->bad_reports && !stream.sink->late);
}

void new_viewer(Stream& stream, int ms, std::uint64_t revision, bool requested = true) {
  auto& c = stream.owner;
  const auto clock = SourceClock(c.source_time(stream.base + ms * 1ms));
  auto plan = stream.sink->video_plan();
  plan.revision = revision;
  plan.request_idr = requested;
  plan.admission_revision = requested ? revision : plan.admission_revision;
  plan.target_bps = revision % 2 ? 900000 : 1000000;
  stream.sink->update(plan);
  HDRSHOT_CHECK(c.prepare_cast(plan));
}

bool refresh_at(Stream& stream, int ms) {
  auto& c = stream.owner;
  const auto at = stream.base + ms * 1ms;
  const auto source = c.source_time(at);
  const SourceClock clock(source);
  HDRSHOT_CHECK(c.prepare_cast(stream.sink->video_plan()));
  if (!c.cast_work(at, *media_time(source)).refresh) return false;
  const auto last = c.next_submission;
  HDRSHOT_CHECK(c.submit({.pixel=CVPixelBufferRetain(c.last_surface.get()), .source=source, .cast_refresh=true},
                         stream.converter, at));
  HDRSHOT_CHECK(c.next_submission == last + 1);
  drain_cast(stream);
  return true;
}

void admission_clocks() {
  Stream stream(60);
  auto& c = stream.owner;
  const auto time = [&](MediaTime delta) { return c.source_time(stream.base + delta); };
  const auto old = time(-1ns), start = time(0ns), now = time(500ms);
  const SourceClock clock(now);
  auto wrong_epoch = start;
  wrong_epoch.epoch = 2;
  HDRSHOT_CHECK(!c.admission.allows(old, {}, now) && !c.admission.allows(start, old, now));
  HDRSHOT_CHECK(c.admission.allows(now, {}, time(500ms - 1ns)));
  HDRSHOT_CHECK(!c.admission.allows(now, {}, time(500ms + 1ns)));
  HDRSHOT_CHECK(!c.admission.allows(start, kCMTimeInvalid, now));
  HDRSHOT_CHECK(!c.admission.allows(wrong_epoch, {}, now) && !c.admission.allows(start, {}, wrong_epoch));
  HDRSHOT_CHECK(c.admission.allows(start, start, now));
  HDRSHOT_CHECK(c.admission.can_request(time(12s - 1ns)) && !c.admission.can_request(time(12s)));
  auto latched = c.admission;
  HDRSHOT_CHECK(latched.observe({3, 0, 0, 0, true, false, 3}));
  HDRSHOT_CHECK(!latched.observe({4, 1, 1, 60, false, true, 4, false, false, 2}));
  {
    const SourceClock earlier(old);
    HDRSHOT_CHECK(!latched.observe({4, 1, 1, 60, false, true, 4, false, false, 4}));
  }
  HDRSHOT_CHECK(!c.admission.covers(*media_time(old), *media_time(start)));
  HDRSHOT_CHECK(c.admission.covers(*media_time(old), *media_time(time(999ns))));
  HDRSHOT_CHECK(c.admission.covers(*media_time(start), *media_time(start)));
  HDRSHOT_CHECK(!c.admission.observe({1, 1, 1, 60, false, true, 2, false, false, 1}));
  HDRSHOT_CHECK(!c.admission.observe({3, 1, 1, 60, false, true, 2, false, false, 4}));
  HDRSHOT_CHECK(!c.admission.observe({4, 0, 0, 0, true, false, 3, false, false, 4}));
  HDRSHOT_CHECK(!mac_cast::host_stamp(*mac_cast::display_time(@{SCStreamFrameInfoDisplayTime:@(-1)})));
  for (const auto source : {old, kCMTimeInvalid, wrong_epoch})
    HDRSHOT_CHECK(c.submit({synthetic(c.request.resolved, 128), source}, stream.converter, stream.base));
  HDRSHOT_CHECK(!c.next_submission && !c.timeline.origin() && !c.failure);
  stream.feed(0);
  HDRSHOT_CHECK(stream.sink->frames.front().stamp == 0 && stream.sink->frames.front().capture == 2);
  new_viewer(stream, 120, 3);
  const auto lower = c.admission.lower;
  new_viewer(stream, 160, 4, false);
  HDRSHOT_CHECK(c.admission.revision == 3 && CMTimeCompare(c.admission.lower, lower) == 0);
  stream.feed(119, true, 165);
  HDRSHOT_CHECK(c.submit({.pixel=synthetic(c.request.resolved, 244), .source=time(180ms),
                          .obtained=time(180ms), .displayed=time(115ms)}, stream.converter, stream.base + 180ms));
  HDRSHOT_CHECK(c.next_submission == 1 && c.sync_generation == 2);
  stream.feed(190);
  HDRSHOT_CHECK(stream.sink->frames.back().capture == 3 && stream.sink->frames.back().key);
  stream.feed(188, true, 240);
  HDRSHOT_CHECK(c.next_submission == 2);
  auto plan = stream.sink->video_plan();
  mac_cast::Rates bits;
  plan.peak_bps = plan.target_bps = 6666664;
  HDRSHOT_CHECK(bits.set(c.encoder, plan) == kVTParameterErr);
  plan.target_bps = 6666000;
  HDRSHOT_CHECK(bits.set(c.encoder, plan) == kVTParameterErr);
  plan.peak_bps = 0;
  HDRSHOT_CHECK(bits.set(c.encoder, plan) == kVTParameterErr);
  plan.peak_bps = 6666000;
  HDRSHOT_CHECK(!bits.set(c.encoder, plan) && !bits.read(c.encoder, plan) && bits.matches(plan));
  plan.peak_bps = plan.target_bps = 6666664;
  HDRSHOT_CHECK(!bits.matches(plan) && bits.read(c.encoder, plan));
}

void admitted_still(int fps) {
  Stream stream(fps);
  auto& c = stream.owner;
  auto& sink = *stream.sink;
  stream.feed(0);
  const auto origin = *c.timeline.origin();
  c.audio.emplace(c.request.attempt.value, recording_audio_rate, audio_limits);
  c.change_audio(Source::microphone, 1, true, stream.base);
  for (int ms = 0; ms < 13000; ms += 10) {
    if (ms == 100) new_viewer(stream, ms, 3);
    if (ms == 200) new_viewer(stream, ms, 4, false);
    if (ms == 300) stream.feed(90, true, ms);
    if (ms == 8300) new_viewer(stream, ms, 5, false);
    const auto at = stream.base + (ms + 10) * 1ms;
    c.stage_audio(Source::microphone, {.at=at, .packet=NativeAudioPacket{origin + ms * 1ms, 48000, {}, 1,
                   std::vector<float>(480, .25f)}, .generation=1});
    c.drain_audio_ingress({});
    const auto end = origin + (ms + 10) * 1ms;
    HDRSHOT_CHECK(c.service_audio(end, end));
    HDRSHOT_CHECK(refresh_at(stream, ms + 10) == ((ms + 10) % 500 == 0));
  }
  HDRSHOT_CHECK(c.admission.waiting() && c.admission.accepted == 2 && c.sync_start == 0);
  HDRSHOT_CHECK(sink.frames.size() == 27 && sink.pcm.size() == 2 * 624000 &&
                sink.stamps.size() == 1300 && sink.floors == sink.stamps);
  for (std::size_t n = 0; n != sink.frames.size(); ++n) {
    const auto& packet = sink.frames[n];
    HDRSHOT_CHECK(packet.capture == 2 && packet.key && packet.stamp == qint64(n) * 500000);
  }
  for (std::size_t n = 0; n != sink.stamps.size(); ++n)
    HDRSHOT_CHECK(sink.stamps[n] == qint64(n) * 10000);
  HDRSHOT_CHECK(std::ranges::all_of(sink.pcm, [](auto sample) { return sample == 8192; }));
  new_viewer(stream, 13010, 6);
  // A refresh or a rate change must never consume the next real IDR.
  new_viewer(stream, 13020, 7, false);
  stream.feed(13100);
  const auto& fresh = sink.frames.back();
  HDRSHOT_CHECK(fresh.stamp == 13100000 && fresh.capture == 6 && fresh.plan.revision == 7 && fresh.key &&
                c.admission.accepted == 6 && !c.admission.waiting() && c.sync_start == 0);
  std::cout << fps << " Hz waiting: 26 old refreshes, 624000 PCM frames, fresh IDR " << fresh.stamp << '\n';
}

void successive_approvals() {
  for (bool accepted : {false, true}) {
    Stream stream(60);
    auto& c = stream.owner;
    auto& sink = *stream.sink;
    stream.feed(0);
    auto original = std::weak_ptr(c.accepted_surface);
    new_viewer(stream, 100, 3);
    stream.feed(120, false);
    HDRSHOT_CHECK(c.encoded_samples.size() == 1 && c.encoded_samples.front().submission.capture_revision == 3);
    HDRSHOT_CHECK(c.surface_revision == 3 && c.admission.accepted == 2 && !original.expired());
    if (accepted) {
      // The queue has committed B, but a new rate/approval has already
      // replaced its plan when video() returns to the native worker.
      sink.change_before_return = CastVideoPlan{4, 1000000, 1000000, 60, false, true, 2, false, false, 4};
      c.process_encoded();
      const SourceClock time(c.source_time(stream.base + 130ms));
      HDRSHOT_CHECK(c.prepare_cast(sink.video_plan()));
    } else {
      new_viewer(stream, 130, 4);
      sink.reject = true;
      c.process_encoded();
      sink.reject = false;
    }
    const auto expected = accepted ? 3u : 2u;
    HDRSHOT_CHECK(c.admission.accepted == expected && c.surface_revision == expected &&
                  original.expired() == accepted && c.admission.waiting());
    HDRSHOT_CHECK(!refresh_at(stream, 619) && refresh_at(stream, 620));
    const auto& previous = sink.frames.back();
    HDRSHOT_CHECK(previous.capture == expected && previous.plan.revision == 4 && previous.key);
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    auto image = decoder.decode(previous.stamp, previous.key, previous.bytes);
    HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
    const auto luma = *static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
    CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
    HDRSHOT_CHECK_NEAR(luma, accepted ? 151 : 95, 3);
    stream.feed(690);
    HDRSHOT_CHECK(sink.frames.back().key && sink.frames.back().capture == 4 && c.admission.accepted == 4 &&
                  original.expired() && c.surface_revision == 4 && !sink.bad_reports);
    const auto fallback = std::weak_ptr(c.accepted_surface);
    sink.update({5, 0, 0, 0, true, false, 3});
    HDRSHOT_CHECK(!c.prepare_cast(sink.video_plan()) && !c.admission.accepted && fallback.expired());
  }
}

void install_synthetic_stream(Capture& c) {
  auto* display = [AdmissionDisplay new];
  display.displayID = mac_cast::fake_display;
  c.active_display = (SCDisplay*)display;
  c.active_filter = (SCContentFilter*)[NSObject new];
  c.active_stream = (SCStream*)[NSObject new];
  c.active_rect = CGRectMake(9, 21, 160, 90);
}

void protection_lost_in_flight() {
  Stream stream(60);
  auto& c = stream.owner;
  install_synthetic_stream(c);
  stream.feed(0);
  new_viewer(stream, 100, 3);
  const auto at = stream.base + 550ms;
  const SourceClock clock(c.source_time(at));
  HDRSHOT_CHECK(c.submit({.pixel=CVPixelBufferRetain(c.last_surface.get()),
                          .source=c.source_time(at), .cast_refresh=true}, stream.converter, at));
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(c.encoder, kCMTimeInvalid));
  HDRSHOT_CHECK(c.encoded_samples.size() == 1 && c.encoded_samples.front().submission.capture_revision == 2);
  mac_cast::display_valid = false;
  c.process_encoded();
  HDRSHOT_CHECK(c.boundary && c.cast_closed && c.interruption && stream.sink->stops == 1 &&
                stream.sink->frames.size() == 1 && stream.sink->reports.size() == 1 && !stream.sink->late);
}

void protected_snapshot() {
  Stream stream(60);
  auto& c = stream.owner;
  auto& sink = *stream.sink;
  install_synthetic_stream(c);
  stream.feed(0);
  new_viewer(stream, 100, 3);
  const auto time = [&](int ms) { return c.source_time(stream.base + ms * 1ms); };
  const auto request = [&](int ms) {
    const SourceClock clock(time(ms));
    c.request_cast_frame(stream.base + ms * 1ms);
    HDRSHOT_CHECK(snapshot_reply && shot_filter == c.active_filter && !shot_config.capturesAudio &&
                  shot_config.width == 320 && shot_config.height == 180 &&
                  CGRectEqualToRect(shot_config.sourceRect, c.active_rect) && c.active_snapshot);
  };
  const auto reply = [&](int ms, int sampled, int width = 320, int displayed = 0) {
    auto callback = snapshot_reply;
    snapshot_reply = nil;
    const SourceClock clock(time(ms));
    CVPixelBufferRef raw{};
    HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, width, 180, shot_config.pixelFormat, nullptr, &raw));
    CMVideoFormatDescriptionRef description{};
    HDRSHOT_CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(nullptr, raw, &description));
    const CMSampleTimingInfo timing{kCMTimeInvalid, time(sampled), kCMTimeInvalid};
    CMSampleBufferRef sample{};
    HDRSHOT_CHECK(!CMSampleBufferCreateReadyWithImageBuffer(nullptr, raw, description, &timing, &sample));
    if (displayed) {
      NSMutableDictionary* attachment = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, true) firstObject];
      attachment[SCStreamFrameInfoDisplayTime] = @(CMClockConvertHostTimeToSystemUnits(time(displayed)));
    }
    callback(sample, nil);
    CFRelease(sample);
    CFRelease(description);
    CFRelease(raw);
    HDRSHOT_CHECK(!c.active_snapshot);
  };
  request(500);
  const auto first = c.active_snapshot;
  request(1100);
  HDRSHOT_CHECK(first == c.active_snapshot);
  reply(1510, 1490);
  HDRSHOT_CHECK(c.pending.empty());
  request(1600);
  reply(1650, 1599);
  HDRSHOT_CHECK(c.pending.empty());
  request(2200);
  reply(2250, 2251);
  HDRSHOT_CHECK(c.pending.size() == 1 && c.pending.front().cast_snapshot &&
                !CMTimeCompare(c.pending.front().sample().effective(), time(2250)));
  CFRelease(c.pending.front().pixel);
  c.pending.clear();
  request(2800);
  reply(2850, 2830, 318);
  HDRSHOT_CHECK(c.pending.empty());
  request(3400);
  reply(3450, 3430, 320, 3000);
  HDRSHOT_CHECK(c.pending.empty());
  request(4000);
  new_viewer(stream, 4010, 4);
  reply(4050, 4040);
  HDRSHOT_CHECK(c.pending.empty());
  request(4600);
  {
    const SourceClock clock(time(4640));
    auto image = synthetic(c.request.resolved, 107);
    c.enqueue(image, time(4640));
    CFRelease(image);
  }
  reply(4650, 4630);
  HDRSHOT_CHECK(c.pending.size() == 1 && !c.pending.front().cast_snapshot);
  CFRelease(c.pending.front().pixel);
  c.pending.clear();
  request(5200);
  reply(5250, 5230);
  HDRSHOT_CHECK(c.pending.size() == 1 && c.pending.front().cast_snapshot);
  auto frame = c.pending.front();
  c.pending.clear();
  auto ticket = *frame.cast_snapshot;
  const SourceClock now(time(5260));
  HDRSHOT_CHECK(c.snapshot_current(ticket, sink.video_plan()));
  const auto reject = [&](auto mutate) {
    auto copy = ticket;
    mutate(copy);
    HDRSHOT_CHECK(!c.snapshot_current(copy, sink.video_plan()));
  };
  reject([](auto& t) { ++t.sequence; });
  reject([](auto& t) { ++t.filter; });
  reject([](auto& t) { ++t.display; });
  reject([](auto& t) { ++t.scope; });
  reject([](auto& t) { ++t.protection; });
  reject([](auto& t) { ++t.attempt.value; });
  reject([](auto& t) { ++t.rect.origin.x; });
  struct Convert {
    ResolvedRecording mode;
    CVPixelBufferRef convert(CVPixelBufferRef raw) {
      HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(raw) == kCVPixelFormatType_64RGBAHalf);
      return synthetic(mode, 183);
    }
  } converter{c.request.resolved};
  HDRSHOT_CHECK(c.submit(frame, converter, stream.base + 5260ms));
  drain_cast(stream);
  HDRSHOT_CHECK(sink.frames.size() == 2 && sink.frames.back().capture == 4 && sink.frames.back().key &&
                sink.frames.back().stamp == 5230000 && !c.admission.waiting());
  new_viewer(stream, 5300, 5);
  request(6000);
  c.request.scope_gate->interrupt(stream.base + 6001ms);
  reply(6030, 6020);
  HDRSHOT_CHECK(c.pending.empty() && !c.refresh_allowed(sink.video_plan(), stream.base + 6500ms));
  c.select_cast_surface();
  HDRSHOT_CHECK(!c.accepted_surface && !c.last_surface && !c.admission.accepted);
}

#pragma once

// Uses the real hardware encoder. Only the source timestamps, screenshot
// callback and sink are controlled by the test.
std::vector<std::pair<qint64, bool>> moonlight_approval_trace(bool approvals) {
  Stream stream(60, true);
  auto& c = stream.owner;
  auto& sink = *stream.sink;
  install_synthetic_stream(c);
  stream.feed(0);
  const auto time = [&](int ms) { return c.source_time(stream.base + ms * 1ms); };
  const auto change = [&](int ms, std::uint64_t revision, bool approval, std::uint32_t bits = 1000000) {
    const SourceClock clock(time(ms));
    auto plan = sink.video_plan();
    plan.revision = revision;
    if (approval) plan.admission_revision = revision;
    plan.request_idr = false;
    plan.target_bps = plan.peak_bps = bits;
    sink.update(plan);
    HDRSHOT_CHECK(c.prepare_cast(plan));
  };

  if (approvals) {
    struct ApproveDuringConversion {
      Sink& sink;
      CVPixelBufferRef convert(CVPixelBufferRef input) {
        auto plan = sink.video_plan();
        plan.revision = plan.admission_revision = 3;
        sink.update(plan);
        return CVPixelBufferRetain(input);
      }
    } converter{sink};
    const SourceClock converting(time(100));
    HDRSHOT_CHECK(c.submit({synthetic(c.request.resolved, 131), time(100)}, converter, stream.base + 100ms));
    drain_cast(stream);
    HDRSHOT_CHECK(sink.frames.size() == 2 && sink.frames.back().capture == 2 && !sink.frames.back().key);
    HDRSHOT_CHECK(sink.frames.back().plan.revision == 2 && c.admission.accepted == 2);
    {
      const SourceClock observe(time(130));
      HDRSHOT_CHECK(c.prepare_cast(sink.video_plan()));
    }
    HDRSHOT_CHECK(c.admission.waiting() && CMTimeCompare(c.admission.lower, time(130)) == 0);
  } else stream.feed(100);

  // B can use the latest protected display event. Its first new marker
  // still cannot have a media stamp before the observed approval.
  for (const int ms : {150, 180}) {
    const SourceClock received(time(ms));
    HDRSHOT_CHECK(c.submit({.pixel=synthetic(c.request.resolved, 135), .source=time(ms - 25),
                           .obtained=time(ms), .displayed=time(125)}, stream.converter, stream.base + ms * 1ms));
    drain_cast(stream);
    HDRSHOT_CHECK(sink.frames.back().capture == (approvals ? 3u : 2u) && !sink.frames.back().key);
  }

  stream.feed(240, false);
  HDRSHOT_CHECK(c.encoded_samples.size() == 1);
  auto late = c.encoded_samples.front();
  CFRetain(late.sample);
  if (approvals) {
    change(300, 4, true);
    HDRSHOT_CHECK(c.admission.accepted == 3 && c.admission.waiting());
  }
  drain_cast(stream);
  const auto b = approvals ? 3u : 2u;
  HDRSHOT_CHECK(sink.frames.back().capture == b && !sink.frames.back().key &&
                c.admission.accepted == b && c.sync_generation == 2 && c.sync_start == 0);

  // A real setting change must not pull the next IDR earlier merely to
  // return configuration feedback.
  change(500, 5, false, 900000);
  HDRSHOT_CHECK(!refresh_at(stream, 600) && !refresh_at(stream, 999));
  const SourceClock before(time(999));
  const auto before_idr = c.cast_work(stream.base + 999ms, *media_time(time(999)));
  HDRSHOT_CHECK(before_idr.wake == stream.base + 1000ms && refresh_at(stream, 1000));
  HDRSHOT_CHECK(sink.frames.back().stamp == 1000000 && sink.frames.back().key &&
                sink.frames.back().capture == (approvals ? 4u : 2u) && !c.admission.waiting());
  HDRSHOT_CHECK(sink.reports.back().revision == 5 && sink.reports.back().first_pts_us == 1000000);
  {
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
    const auto& idr = sink.frames.back();
    auto image = decoder.decode(idr.stamp, idr.key, idr.bytes);
    HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
    const auto* luma = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
    HDRSHOT_CHECK_NEAR(*luma, 95 + 240 % 64, 3);
    CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
  }

  if (approvals) {
    // No Idle callback for over a full IDR interval: verify the image
    // with a protected one-shot, even though we repeated it at 1000 ms.
    change(1250, 6, true, 900000);
    const auto capture_snapshot = [&] {
      {
        const SourceClock start(time(1400));
        c.request_cast_frame(stream.base + 1400ms);
      }
      HDRSHOT_CHECK(snapshot_reply && shot_filter == c.active_filter);
      auto callback = snapshot_reply;
      snapshot_reply = nil;
      const SourceClock complete(time(1480));
      CVPixelBufferRef pixel{};
      HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, shot_config.width, shot_config.height,
                                        shot_config.pixelFormat, nullptr, &pixel));
      CMVideoFormatDescriptionRef description{};
      HDRSHOT_CHECK(!CMVideoFormatDescriptionCreateForImageBuffer(nullptr, pixel, &description));
      const CMSampleTimingInfo timing{kCMTimeInvalid, time(1480), kCMTimeInvalid};
      CMSampleBufferRef sample{};
      HDRSHOT_CHECK(!CMSampleBufferCreateReadyWithImageBuffer(nullptr, pixel, description, &timing, &sample));
      callback(sample, nil);
      CFRelease(sample);
      CFRelease(description);
      CFRelease(pixel);
    };
    capture_snapshot();
    HDRSHOT_CHECK(c.pending.size() == 1 && c.pending.front().cast_snapshot);
    auto frame = c.pending.front();
    c.pending.clear();
    struct SnapshotConvert {
      ResolvedRecording mode;
      CVPixelBufferRef convert(CVPixelBufferRef input) {
        HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(input) == kCVPixelFormatType_64RGBAHalf);
        return synthetic(mode, 182);
      }
    } converter{c.request.resolved};
    auto hot = sink.video_plan();
    hot.revision = 7;
    hot.target_bps = hot.peak_bps = 850000;
    sink.change_before_return = hot;
    {
      const SourceClock submit(time(1480));
      HDRSHOT_CHECK(c.submit(frame, converter, stream.base + 1480ms));
      drain_cast(stream);
    }
    HDRSHOT_CHECK(sink.frames.back().capture == 6 && !sink.frames.back().key &&
                  c.admission.accepted == 6 && !c.admission.waiting() && c.sync_start == 0);
    HDRSHOT_CHECK(sink.reports.back().revision == 5 && sink.reports.back().first_pts_us == 1000000);
  } else {
    stream.feed(1480);
    change(1480, 7, false, 850000);
  }

  stream.feed(1600);
  HDRSHOT_CHECK(!sink.frames.back().key && sink.reports.back().revision == 7 &&
                sink.reports.back().first_pts_us == 1600000);
  c.encoded_samples.push_back(late);
  const auto delivered = sink.frames.size();
  drain_cast(stream);
  HDRSHOT_CHECK(sink.frames.size() == delivered && c.admission.accepted == (approvals ? 6u : 2u));
  HDRSHOT_CHECK(!refresh_at(stream, 1999) && refresh_at(stream, 2000));
  HDRSHOT_CHECK(sink.frames.back().key && sink.frames.back().capture == (approvals ? 6u : 2u));

  std::vector<std::pair<qint64, bool>> output;
  for (const auto& frame : sink.frames) {
    HDRSHOT_CHECK(frame.plan.generation == 2);
    output.emplace_back(frame.stamp, frame.key);
  }
  return output;
}

void moonlight_admissions() {
  std::vector<std::pair<qint64, bool>> expected{
      {0, true}, {100000, false}, {125000, false}, {155000, false}, {240000, false},
      {1000000, true}, {1480000, false}, {1600000, false}, {2000000, true}};
  HDRSHOT_CHECK(moonlight_approval_trace(false) == expected);
  expected[2].first = 130000;  // 125 ms pixels, 130 ms approval.
  HDRSHOT_CHECK(moonlight_approval_trace(true) == expected);
}

void moonlight_recovers_and_revokes() {
  Stream stream(60, true);
  auto& c = stream.owner;
  auto& sink = *stream.sink;
  stream.feed(0);
  sink.reject = true;
  stream.feed(50, false);
  stream.feed(100, false);
  // Reject the first in-flight reference. Delivering its dependent P
  // afterward would break the decoder even if the sink is writable again.
  auto dependent = c.encoded_samples.back();
  c.encoded_samples.pop_back();
  drain_cast(stream);
  sink.reject = false;
  c.encoded_samples.push_back(dependent);
  drain_cast(stream);
  HDRSHOT_CHECK(c.cast_needs_sync && sink.frames.size() == 1);
  stream.feed(150);
  HDRSHOT_CHECK(!c.cast_needs_sync && sink.frames.size() == 2 &&
                sink.frames.back().key && sink.frames.back().stamp == 150000);
  stream.feed(200, false);
  c.request.scope_gate->interrupt(stream.base + 201ms);
  drain_cast(stream);
  HDRSHOT_CHECK(sink.frames.size() == 2);
  c.select_cast_surface();
  HDRSHOT_CHECK(!c.last_surface && !c.accepted_surface && !c.admission.accepted);
}

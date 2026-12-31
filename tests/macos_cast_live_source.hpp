#pragma once

namespace hdrshot {
namespace {
using Access = CastTransportTestAccess;

// Only the toolbar experiment uses the production CastHost pump. Observe the
// exact bytes it accepts, without dequeuing or restamping a second queue.
struct AudienceTap final : CastSink {
  explicit AudienceTap(CastHostTestAccess& ui) : ui(ui) {}
  CastHostTestAccess& ui;
  int video_count{}, audio_count{};
  CastVideoPlan video_plan() const override { return ui.host.source->video_plan(); }
  void video_applied(const CastVideoApplied& value) override { ui.host.source->video_applied(value); }
  void close() override { ui.host.source->close(); }
  void add(char kind, qint64 pts, const void* data, std::size_t size) {
    char header[9]{kind};
    qToBigEndian(pts, header + 1);
    const QByteArrayView bytes(static_cast<const char*>(data), qsizetype(size));
    if (pts < 6'000'000) ui.first.add(kind, QByteArrayView(header, 9), bytes);
    if (pts >= 4'000'000) ui.second.add(kind, QByteArrayView(header, 9), bytes);
  }
  bool video(const CastVideoPlan& plan, std::int64_t pts, bool key,
             std::span<const std::uint8_t> data, std::uint64_t capture_revision) override {
    if (!ui.host.source->video(plan, pts, key, data, capture_revision)) return false;
    add(key ? 'I' : 'V', pts, data.data(), data.size());
    ++video_count;
    return true;
  }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
             std::int64_t floor, std::span<const std::int16_t> data) override {
    ui.host.source->audio(generation, revision, pts, floor, data);
    add('A', pts, data.data(), data.size_bytes());
    ++audio_count;
  }
};

// A narrow, content-free diagnostic around late admission. Each counter has
// one writer and is read only after both producer and capture threads exit.
// The real queue performs every permission check, copy and generation switch.
struct AdmissionTrace final : CastSink {
  explicit AdmissionTrace(CastQueue& q) : queue(q) {}
  CastQueue& queue;
  std::array<std::array<int, 5>, 16> slots_{};  // [3.45,3.61), 10ms bins
  void count(qint64 pts, qsizetype frames, int field) {
    const auto begin = (pts * 48 + 500) / 1000;
    if (begin < 344 * 480 || begin >= 361 * 480) return;
    for (int i = 0; i < int(slots_.size()); ++i) {
      qint64 left = (345 + i) * 480;
      slots_[i][field] += int(std::max<qint64>(0, std::min(begin + frames, left + 480) - std::max(left, begin)));
    }
  }
  QJsonArray report() const {
    QJsonArray rows;
    for (int i = 0; i < int(slots_.size()); ++i) {
      const auto& row = slots_[i];
      rows.append(QJsonArray{(345 + i) * 10000, row[0], row[1], row[2], row[3], row[4]});
    }
    return rows;
  }
  CastVideoPlan video_plan() const override { return queue.video_plan(); }
  void video_applied(const CastVideoApplied& result) override { queue.video_applied(result); }
  bool video(const CastVideoPlan& plan, std::int64_t stamp, bool key, std::span<const std::uint8_t> data,
             std::uint64_t capture_revision) override {
    return queue.video(plan, stamp, key, data, capture_revision);
  }
  bool revoke_audio(std::uint64_t through) noexcept override { return queue.revoke_audio(through); }
  void audio_state(std::uint64_t revision, std::int64_t pts, std::uint8_t mask) override {
    queue.audio_state(revision, pts, mask);
  }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
             std::int64_t floor, std::span<const std::int16_t> samples) override {
    count(pts, samples.size() / 2, 2);
    queue.audio(generation, revision, pts, floor, samples);
    if (Access::accepted(queue, pts)) count(pts, samples.size() / 2, 3);
  }
  void close() override { queue.close(); }
};

// A synthetic callback producer with a fixed 48 kHz sample clock. Only the
// capture worker consumes input, mixes sound and submits dynamic frames.
struct LiveSource {
  explicit LiveSource(const Trial& options) : opts(options), mode(opts.mode()) {}
  ~LiveSource() { stop(); }
  const Trial& opts;
  const ResolvedRecording mode;
  NoDisk files;
  std::shared_ptr<CastQueue> queue = std::make_shared<CastQueue>();
  std::shared_ptr<AudienceTap> tap;
  std::shared_ptr<AdmissionTrace> trace;
  std::unique_ptr<Capture> capture;
  int still_slots{}, late_samples{};
  std::thread producer;
  std::atomic<bool> done{}, failed{}, cancel{};
  std::atomic<int> block{}, allowed{1};
  int skipped{}, submitted{};
  qint64 generate_ns{}, encode_ns{};
  QJsonObject options;
  QFile gate;

  std::unique_ptr<Capture> owner(std::shared_ptr<CastSink> sink) {
    auto gate = std::make_shared<RecordingScopeGate>(1);
    if (!gate->bind_cast(sink)) return {};
    return std::make_unique<Capture>(RecordingRequest{.attempt={1}, .resolved=mode,
        .output_directory={}, .cast=std::move(sink), .audio_scope=1, .scope_gate=std::move(gate)},
        [](auto, auto){}, files);
  }
  bool open(Capture& c) const {
    return !make_encoder(mode, Capture::encoded, &c, &c.encoder, true) && !c.configure_encoder();
  }
  static void retire(Capture& c) {
    c.retire_encoder();
    for (const auto& p : c.pending) CFRelease(p.pixel);
    c.pending.clear();
  }
  static bool first(Capture& c, CVPixelBufferRef image, RecordingClock::time_point base) {
    Identity direct;
    if (!image || !c.submit({.pixel=CVPixelBufferRetain(image), .source=c.source_time(base),
                             .obtained=mac_cast::host_time()}, direct, base) ||
        !c.encoder || VTCompressionSessionCompleteFrames(c.encoder, kCMTimeInvalid)) return false;
    c.process_encoded();
    return c.first_sync && !c.failure && c.last_cast_pts == 0;
  }

  bool preflight(CastHostTestAccess* ui) {
    if (ui) {
      queue = ui->host.source;
      tap = std::make_shared<AudienceTap>(*ui);
    }
    const auto& settings = *mode.cast_settings;
    const auto size = opts.media.size;
    if (!queue->configure_video(size.width(), size.height(), settings.preference, settings.frame_rate))
      return false;
    // Both warm and live take their own source-clock sample before generating
    // the image, then record actual retrieval time after the chart is complete.
    auto bootstrap = std::make_shared<CastQueue>();
    auto warm = owner(bootstrap);
    if (!warm) return false;
    if (opts.media.color == "p3") {
      // P3 remains an explicitly local decoder fixture, never an SSC2 invitation.
      if (!opts.local() || !bootstrap->configure_video(size.width(), size.height(),
            settings.preference, settings.frame_rate)) return false;
      warm->encoder_plan = bootstrap->video_plan();
    } else if (!warm->configure_cast()) return false;
    const bool opened = open(*warm);
    const auto start = RecordingClock::now();
    mac_cast::Image preview(chart(mode, 0), CVPixelBufferRelease);
    generate_ns = std::chrono::duration_cast<MediaTime>(RecordingClock::now() - start).count();
    const bool ok = opened && first(*warm, preview.get(), start);
    retire(*warm);
    warm.reset();
    if (!ok) return false;
    if (opts.media.color == "p3") {
      bootstrap->close();
      options = Access::legacy_chart(*queue);
    } else {
      options = Access::handoff(*bootstrap, *queue, opts.media, mode, ui != nullptr);
      gate.setFileName(options["gate"].toString());
      if (options.isEmpty() || !gate.open(QIODevice::ReadOnly) || !marked(0)) return false;
    }
    if (options.isEmpty() || !queue->take_local().isEmpty()) return false;
    if (opts.media.audio) queue->audio_state(1, 0, 1);
    return true;
  }

  bool marked(int value) {
    return gate.isOpen() && gate.seek(0) && gate.read(1) == QByteArray(1, char(value));
  }
  bool begin() {
    const auto plan = queue->video_plan();
    if (plan.generation < 2 || plan.revision < 2 || !plan.admission_revision ||
        plan.suspended || !plan.request_idr || capture) return false;
    std::shared_ptr<CastSink> target = queue;
    if (tap) target = tap;
    if (opts.local() && opts.dynamic) target = trace = std::make_shared<AdmissionTrace>(*queue);
    capture = owner(std::move(target));
    if (!capture) return false;
    capture->encoder_plan = plan;
    if (opts.dynamic) capture->audio.emplace(1, recording_audio_rate, audio_limits);
    producer = std::thread([this] { @autoreleasepool {
      auto& c = *capture;
      // Opening the real encoder observes a nonzero admission marker first.
      // Generate a new surface under that clock, never reuse preflight input.
      if (!open(c)) { failed = true; done = true; return; }
      const auto base = RecordingClock::now();
      mac_cast::Image anchor(chart(mode, 0), CVPixelBufferRelease);
      generate_ns += std::chrono::duration_cast<MediaTime>(RecordingClock::now() - base).count();
      if (!first(c, anchor.get(), base)) failed = true;
      else if (opts.dynamic) dynamic(c, base);
      else if (!fixed(c, base)) failed = true;
      done = true;
    }});
    return true;
  }
  void stop() {
    cancel = true;
    if (producer.joinable()) producer.join();
    if (capture) {
      capture->stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
      retire(*capture);
      if (capture->failure) failed = true;
      capture.reset();
    }
    queue->close();
  }

  bool fixed(Capture& c, RecordingClock::time_point base) {
    Identity direct;
    const auto deadline = RecordingClock::now();
    const auto origin = *c.timeline.origin();
    const bool segmented = tap || opts.blocks;
    // Q/R is an exact transport vector. The fixture requests one IDR per
    // second, independently of the production 500 ms still refresh cadence.
    c.next_cast_idr = origin + (opts.gop == 60 ? 1000ms : 500ms);
    submitted = 1;
    for (int tick = 0; tick < opts.seconds * sample_ticks && !cancel; ++tick) {
      @autoreleasepool {
        if (tick % 5 && tick % 3) continue;
        // Three exact 2s blocks start at 0/4/8s. Keep two real seconds
        // between them for approval and removal. A slow decision fails the
        // trial instead of relabelling a new picture with an earlier PTS.
        const int real_tick = tick + (segmented ? (tick / 600) * 600 : 0);
        const MediaTime offset{real_tick * 1'000'000'000LL / sample_ticks};
        if (segmented && tick && tick % 600 == 0) {
          ++block;
          while (!cancel && allowed <= block && RecordingClock::now() < base + offset)
            std::this_thread::sleep_for(2ms);
          const auto plan = queue->video_plan();
          if (cancel || allowed <= block || !c.prepare_cast(plan) || RecordingClock::now() >= base + offset)
            return false;
        }
        auto next = deadline + offset;
        if (opts.stalled) next -= 1500ms;
        std::this_thread::sleep_until(next);
        if (cancel || queue->closed()) return false;
        if (tick && tick % 5 == 0) {
          const auto n = tick / 5;
          const auto plan = queue->video_plan();
          if (plan.suspended || plan.fps != fps) return false;
          std::this_thread::sleep_until(c.cast_cadence.due(plan.fps));
          auto at = RecordingClock::now();
          auto* image = chart(mode, n);
          const auto submit_at = RecordingClock::now();
          generate_ns += std::chrono::duration_cast<MediaTime>(submit_at - at).count();
          if (!image || !c.submit({.pixel=image, .source=c.source_time(base + offset),
                                   .obtained=mac_cast::host_time()}, direct, submit_at) ||
              !c.encoder || VTCompressionSessionCompleteFrames(c.encoder, kCMTimeInvalid)) return false;
          c.process_encoded();
          if (c.failure || c.last_cast_pts != real_tick * 1'000'000LL / sample_ticks) return false;
          ++submitted;
          if (n % opts.gop == 0)
            c.next_cast_idr = origin + offset + (opts.gop == 60 ? 1000ms : 500ms);
          encode_ns += std::chrono::duration_cast<MediaTime>(RecordingClock::now() - submit_at).count();
        }
        if (opts.media.audio && tick % 3 == 0) {
          std::array<std::int16_t, 960> pcm{};
          if (tick % 150 == 0)
            for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = i % 2 ? -pulse : pulse;
          // This fixed vector is one complete 10 ms native block per call.
          const auto at = real_tick * 1'000'000LL / sample_ticks;
          c.request.cast->audio(c.request.cast->video_plan().generation, 1, at, at, pcm);
        }
      }
    }
    if (segmented) ++block;
    return !cancel;
  }

  static unsigned mask(int n) {
    return n < 100 ? 0 : n < 300 ? 2 : n < 500 ? 3 : n < 700 ? 1 : n < 900 ? 0 : 3;
  }
  static NativeAudioPacket tone(MediaTime at, int n, unsigned lane) {
    const auto channels = lane ? 1u : 2u;
    NativeAudioPacket packet{at, 48000, {}, channels, {}};
    packet.interleaved.reserve(480 * channels);
    for (int i = 0; i < 480; ++i) {
      const auto phase = (n % 100 * 480 + i) * (lane ? 880. : 440.) / 48000.;
      const float value = n % 100 < 10 ? 0.f : float(.125 * std::sin(2 * std::numbers::pi * phase));
      packet.interleaved.push_back(value);
      if (!lane) packet.interleaved.push_back(value);
    }
    return packet;
  }
  void dynamic(Capture& c, RecordingClock::time_point base) {
    std::thread worker([&c] { @autoreleasepool {
      Identity direct;
      c.process_pending(direct);
    }});
    const auto origin = *media_time(c.source_time(base));
    std::array<std::uint64_t, 2> ids{};
    std::uint64_t next_id{};
    int n = 0;
    submitted = 1;
    int picture = 1;
    mac_cast::Image delayed;
    CMTime earlier{};
    // Announce a new interval before advancing past a silent boundary. When
    // replacing an active mix, allow its final completed block to leave the
    // real queue first. The effective time remains the exact sample cut.
    for (int ms = 0; ms <= opts.seconds * 1000 + 45 && !cancel; ++ms) {
      const auto at = base + ms * 1ms;
      std::this_thread::sleep_until(at);
      if (queue->closed()) { failed = true; break; }
      if (picture < opts.seconds * opts.rate && picture * 1000 <= ms * opts.rate) {
        const auto stamp = base + MediaTime{picture * 1'000'000'000LL / opts.rate};
        if (opts.still && ms >= 3300 && ms < opts.resume_ms()) {
          ++still_slots;
          // Keep one genuine earlier callback, then deliver it after approval
          // with its original timestamp. No fresh source is available yet.
          if (!delayed && !late_samples) {
            delayed = mac_cast::Image(chart(mode, picture), CVPixelBufferRelease);
            earlier = c.source_time(stamp);
            if (!delayed) { failed = true; break; }
          } else if (delayed && ms >= 3750) {
            c.enqueue(delayed.get(), earlier);
            ++late_samples;
            delayed.reset();
          }
        } else if (RecordingClock::now() >= stamp + MediaTime{1'000'000'000LL / opts.rate}) ++skipped;
        else {
          const auto before = RecordingClock::now();
          mac_cast::Image image(chart(mode, picture), CVPixelBufferRelease);
          generate_ns += std::chrono::duration_cast<MediaTime>(RecordingClock::now() - before).count();
          if (!image) { failed = true; break; }
          c.enqueue(image.get(), c.source_time(stamp));
          ++submitted;
        }
        ++picture;
      }
      if (n == opts.seconds * 100) continue;
      const auto current = mask(n);
      const auto previous = n ? mask(n - 1) : 0;
      for (int edge : {100, 300, 500, 700, 900}) {
        const auto before = mask(edge - 1), after = mask(edge);
        if (ms != edge * 10 + (before ? 15 : -30)) continue;
        for (unsigned i = 0; i < 2; ++i) {
          if (!((before ^ after) & (1u << i))) continue;
          const auto lane = audio_sources[i];
          const bool enable = after & (1u << i);
          if (enable) ids[i] = ++next_id;
          c.change_audio(lane, ids[i], enable, base + edge * 10ms);
          if (!enable) ids[i] = 0;
        }
      }
      // Synthetic native callbacks deliver completed samples, not a promise
      // of future data. Force neither the mix nor the packet boundaries.
      if (ms >= (n + 1) * 10 + (previous && previous != current ? 7 : 2)) {
        for (unsigned i = 0; i < 2; ++i) if (ids[i] && (current & (1u << i))) {
          // A controlled counterexample uses real 20 ms input blocks staggered
          // by one 10 ms grid interval, while the production mixer still emits
          // 480 frames. The first nominally eligible output can then contain
          // sound whose earliest contribution predates B's first picture.
          const int shift = n - int(i);
          const bool pair = opts.crossing && shift >= 340 && shift < 460;
          if (pair && !(shift % 2)) continue;
          const int begin = n - int(pair);
          auto packet = tone(origin + begin * 10ms, begin, i);
          if (pair) {
            const auto tail = tone(origin + n * 10ms, n, i);
            packet.interleaved.insert(packet.interleaved.end(), tail.interleaved.begin(), tail.interleaved.end());
          }
          c.stage_audio(audio_sources[i], {.packet=std::move(packet), .generation=ids[i]});
          if (trace) {
            trace->count(begin * 10000LL, 480, int(i));
            if (pair) trace->count(n * 10000LL, 480, int(i));
          }
        }
        ++n;
      }
    }
    done = true;
    while (!cancel && !queue->closed()) std::this_thread::sleep_for(2ms);
    c.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
    worker.join();
  }
};
}  // namespace
}  // namespace hdrshot

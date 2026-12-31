#pragma once

namespace hdrshot {
namespace {

// Each sum spans exactly 22 or 44 periods. Ignore the 100 ms quiet lead-in
// and transition edges. Retain no samples across calls, only counters.
struct ToneMeter {
  struct Bin {
    qint64 frames{}, quiet{}, windows{};
    int peak{}, quiet_peak{};
    std::array<int, 2> level{};
  };
  explicit ToneMeter(int seconds) : bins(seconds) {}
  std::vector<Bin> bins;
  bool outside{};
  std::array<double, 2> sine{}, cosine{};
  int count{};
  qint64 previous{-2}, unequal{}, frames{};

  void measure(qint64 pts, const QByteArray& pcm) {
    const auto first = (pts * 48 + 500) / 1000;
    for (qsizetype i = 0; i < pcm.size() / 4; ++i) {
      const auto index = first + i;
      const int left = qFromLittleEndian<qint16>(pcm.constData() + i * 4);
      const int right = qFromLittleEndian<qint16>(pcm.constData() + i * 4 + 2);
      if (index < 0 || index / 48000 >= qint64(bins.size())) {
        outside = true;
        continue;
      }
      auto& bin = bins[index / 48000];
      ++frames;
      ++bin.frames;
      unequal += left != right;
      const auto sample = index % 48000;
      const int peak = std::max(std::abs(left), std::abs(right));
      bin.peak = std::max(bin.peak, peak);
      if (sample >= 20 * 48 && sample < 80 * 48) {
        ++bin.quiet;
        bin.quiet_peak = std::max(bin.quiet_peak, peak);
      }
      if (sample < 150 * 48 || sample >= 950 * 48) continue;
      if (index != previous + 1) count = 0;
      previous = index;
      if (!count) sine = cosine = {};
      for (int lane = 0; lane < 2; ++lane) {
        const double phase = 2 * std::numbers::pi * (440 << lane) * count / 48000.;
        sine[lane] += left * std::sin(phase);
        cosine[lane] += left * std::cos(phase);
      }
      if (++count == 2400) {
        ++bin.windows;
        for (int lane = 0; lane < 2; ++lane)
          bin.level[lane] = std::max(bin.level[lane],
              int(std::lround(std::hypot(sine[lane], cosine[lane]) / 1200.)));
        count = 0;
      }
    }
  }

  bool valid(bool a, bool output, const Trial& options) const {
    if (outside || unequal || !frames || bins.size() != std::size_t(options.seconds)) return false;
    for (int s = 0; s < options.seconds; ++s) {
      const auto& row = bins[s];
      // A suspended source has no samples. Keep the empty seconds in the
      // receipt and evaluate coverage against the sender's actual state.
      const bool needed = !a && options.retry ? s >= options.resume_ms() / 1000 + 2 :
          (s >= 11 && (!options.hold || s < 13)) || (a && (s == 1 || (!output && (s == 3 || s == 5)))) ||
          ((!a || !output) && ((s == 6 && (a || !options.timeout)) || s == 9 || s == 10));
      // B's second dial can legitimately cross the sixth-second measurement
      // window. Its first picture is still required before the all-off edge.
      if (!a && options.timeout && s >= 9 && row.windows != 16) return false;
      if (row.quiet_peak || ((s == 0 || s == 7 || s == 8) && row.frames) ||
          (needed && !row.windows)) return false;
      if (!row.windows) continue;
      if ((s >= 3 ? row.level[0] < 500 : row.level[0] >= 100) ||
          (s == 5 || s == 6 ? row.level[1] >= 100 : row.level[1] < 500)) return false;
    }
    return true;
  }
  QJsonArray report() const {
    QJsonArray rows;
    for (int s = 0; s < int(bins.size()); ++s) {
      const auto& r = bins[s];
      rows.append(QJsonObject{{"s", s}, {"frames", r.frames}, {"quiet", r.quiet},
          {"peak", r.peak}, {"quiet_peak", r.quiet_peak}, {"windows", r.windows},
          {"hz440", r.level[0]}, {"hz880", r.level[1]}});
    }
    return rows;
  }
};

struct SlowDecoder {
  std::atomic<qint64> frames{}, stall_ms{}, stall_at{-1};
  qint64 prior{-1}, interval{16667};
  void operator()(qint64 pts) {
    if (prior >= 0 && pts - prior >= 15000 && pts - prior <= 35000) interval = pts - prior;
    prior = pts;
    if (pts >= 5'000'000 && pts < 7'000'000) {
      ++frames;
      std::this_thread::sleep_for(std::chrono::microseconds(2 * interval));
    } else if (pts >= 9'500'000 && pts < 10'000'000 && stall_at < 0) {
      stall_at = pts;
      const auto begin = RecordingClock::now();
      std::this_thread::sleep_for(650ms);
      stall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(RecordingClock::now() - begin).count();
    }
  }
};

bool can_unmute(char kind, qint64 pts) { return kind == 'A' && pts >= 10'000'000; }

struct Viewer {
  explicit Viewer(const Trial& opts, QString name)
      : opts(opts), name(std::move(name)), input(opts.dynamic ? opts.seconds : 0),
        output(opts.dynamic ? opts.seconds : 0) {
    if (opts.blocks) track.block_offset = this->name == "B" ? 1 : 0;
    transport.event_received = [this](const QJsonObject& event) { on_event(event); };
    transport.packet_received = [this](CastPacket p) { on_packet(std::move(p)); };
    feedback.setTimerType(Qt::PreciseTimer);
    QObject::connect(&feedback, &QTimer::timeout, &transport, [this] { progress(); });
  }

  const Trial& opts;
  QString name, protocol, error;
  CastTransport transport;
  QElapsedTimer clock;
  QTimer feedback;
  TimelineReceipt track;
  AdmissionProof admission;
  bool expect_timeout{};
  qint64 expired_ms{-1}, filtered_frames{};
  ToneMeter input, output;
  std::shared_ptr<SlowDecoder> delay;
  std::unique_ptr<mac_cast::Decoder> exact;
  std::unique_ptr<CastPlayer> player;
  mac_cast::MemoryPlaybackStats stats{};
  std::atomic<bool> released{};
  bool waiting{}, approved{}, ended{}, retiring{}, muted{}, saw_frame{};
  int exit_code{-1}, decoded{}, mix_events{}, pauses{}, resumes{};
  qint64 initialized{-1}, dial{-1}, mute_at{-1}, unmute_at{-1}, decode_ns{}, leaked{};
  QJsonArray trace;

  void fail(QString reason) { if (error.isEmpty()) error = std::move(reason); }
  void inject(QJsonObject event) {
    Access::inject(transport, QJsonDocument(event).toJson(QJsonDocument::Compact));
  }
  void local(const CastPlaybackState& mix) {
    clock.start();
    Access::setup(transport, opts.description());
    inject({{"op", "waiting"}, {"protocol", "offline"}});
    inject({{"op", "approved"}, {"protocol", "offline"}, {"media", opts.description()},
            {"generation", 1}, {"revision", qint64(mix.audio_revision)}, {"pts", mix.audio_pts_us},
            {"enabled", mix.audio}, {"suspended", mix.suspended}});
    // A local viewer starts no process and has no worker exit code.
  }
  bool join(const QString& ticket, const lan::Local& local) {
    clock.start();
    auto* child = Access::process(transport);
    QObject::connect(child, &QProcess::finished, qApp, [this](int code, QProcess::ExitStatus status) {
      exit_code = status == QProcess::NormalExit ? code : -2;
      if (exit_code != 0) fail("viewer_worker_exit");
    });
    QObject::connect(child, &QProcess::readyReadStandardOutput, &transport, [this] {
      if (initialized < 0 && Access::initialized(transport)) initialized = clock.elapsed();
    });
    return Access::start(transport, opts,
        {{"op", "join"}, {"version", 2}, {"name", "synthetic"}, {"invite", ticket}}, local);
  }

  void on_event(const QJsonObject& event) {
    const auto op = event["op"].toString();
    if (op == "end") {
      if (expect_timeout) {
        expired_ms = clock.elapsed();
        if (!approved || expired_ms < 11990 || event["reason"] != "lost" || track.video || track.audio ||
            saw_frame || input.frames || output.frames || trace.size() < 44) fail("early_or_leaking");
      } else if (opts.blocks) {
        if (!approved || event["reason"] != (name == "A" ? "removed" : "stopped")) fail("block_end");
      } else if (!approved || (event["reason"] != "stopped" && !(name == "B" && event["reason"] == "removed")))
        fail("viewer_end");
      feedback.stop();
      ended = true;
      return;
    }
    if (op == "waiting") {
      waiting = true;
      const auto candidate = event["protocol"].toString();
      if ((opts.local() ? candidate != "offline" : candidate != "tcp" && candidate != "quic") ||
          (opts.timeout && candidate != "quic")) return fail("dial_protocol");
      protocol = candidate;
      dial = clock.elapsed() - std::max<qint64>(0, initialized);
      return;
    }
    if (op == "pending" || op == "deferred") return;
    const auto state = transport.playback_state();
    if (op == "approved") {
      if (approved || !waiting || !transport.dynamic() || event["protocol"] != protocol ||
          event["media"].toObject() != opts.description() || state.generation != 1)
        return fail("approval");
      approved = true;
      track.elapsed.start();
      if (!opts.dynamic) {
        if (!opts.no_decode) exact = std::make_unique<mac_cast::Decoder>(opts.media);
      } else {
        CastPlaybackEvents events;
        events.first_frame_generation = [this](quint64 generation) {
          if (!retiring && generation == track.state.generation) saw_frame = true;
        };
        events.failed_generation = [this](quint64 generation) {
          if (!retiring && generation == track.state.generation) fail("native_playback");
        };
        std::function<void(qint64)> before;
        if (opts.slow && name == "B") {
          delay = std::make_shared<SlowDecoder>();
          before = [hook=delay](qint64 pts) { (*hook)(pts); };
        }
        auto media = opts.media;
        media.moonlight = transport.moonlight();
        player = mac_cast::make_cast_memory_player(media, std::move(events),
            [this](qint64 pts, const QByteArray& pcm) {
              if (muted || retiring) ++leaked;
              output.measure(pts, pcm);
            }, std::move(before));
        if (!player) return fail("memory_player");
        feedback.start(250);
      }
    } else if (op == "audio") ++mix_events;
    else if (op == "paused") ++pauses;
    else if (op == "resumed") ++resumes;
    else return fail("viewer_control");
    if (!approved || !track.change(op, state) || (player && !player->set_playback_state(state)))
      fail("viewer_state");
  }

  bool check_image(const mac_cast::Image& image, qint64 number) const {
    if (!image) return false;
    // Windows uses its own chart. Decoder::decode has checked dimensions,
    // bit depth, range, chroma and all three negotiated VUI properties.
    if (!opts.local() && opts.media.size.width() != 320) return true;
    auto pixel = image.get();
    if (CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly)) return false;
    const auto base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, 0));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0);
    const auto y = [&](int x, int row) {
      return int(base[row * stride + (opts.media.bits == 10 ? 2 * x + 1 : x)]);
    };
    bool ok = true;
    if (opts.media.size.width() == 320) {
      int mark = 0;
      for (int i = 0; i < 8; ++i) mark |= int(y(20 + 40 * i, 20) > 128) << i;
      ok = mark == std::min(int(number % (2 * fps)), fps);
    } else {
      const auto row = opts.media.size.height() * 3 / 4, x = opts.media.size.width() / 4;
      ok = y(x * 3, row) - y(x, row) > 55;
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
    return ok;
  }

  void on_packet(CastPacket packet) {
    if (!approved || ended || retiring || !track.add(opts, record(packet))) return fail("viewer_packet");
    const auto pts = packet.pts_us;
    if (!opts.dynamic) {
      if (packet.kind != 'A' && exact) {
        const auto start = RecordingClock::now();
        if (!check_image(exact->decode(pts, packet.kind == 'I', packet.data), decoded))
          return fail("fixed_decode");
        ++decoded;
        decode_ns += std::chrono::duration_cast<MediaTime>(RecordingClock::now() - start).count();
      }
      return;
    }
    if (!player) return fail("player_missing");
    if (name == "A") {
      if (mute_at < 0 && pts >= 2'000'000) {
        mute_at = pts;
        player->mute(muted = true);
      }
      // The video lane can cross 10 s while older PCM is still in flight.
      if (unmute_at < 0 && can_unmute(packet.kind, pts)) {
        unmute_at = pts;
        player->mute(muted = false);
      }
    }
    if (packet.kind == 'A') {
      input.measure(pts, packet.data);
      player->audio(pts, std::move(packet.data));
    } else player->video(pts, packet.kind == 'I', std::move(packet.data));
  }

  void progress() {
    if (retiring || ended || !player) return;
    const auto s = player->playback_stats();
    const auto prior = Access::sent(transport);
    transport.playback(s);
    if (Access::sent(transport) == prior) return;
    const bool late = s.pending > std::max(8, opts.rate / 2) ||
        s.received_pts_us - std::max(track.start, s.decoded_pts_us) > 500000 ||
        s.received_pts_us - std::max(track.start, s.selected_pts_us) > 750000;
    trace.append(QJsonArray{clock.elapsed(), qint64(s.generation), s.received_pts_us,
        s.decoded_pts_us, s.selected_pts_us, s.pending, s.resyncs, int(late)});
  }

  void retire() {
    if (std::exchange(retiring, true)) return;
    feedback.stop();
    transport.stop();
    if (!player) { released = true; return; }
    stats = mac_cast::memory_playback_stats(player.get());
    player->retire([this] { released = true; });
  }

  bool verify() const {
    if (!error.isEmpty() || !approved || !ended || !released || (!opts.local() && exit_code) || !track.complete(opts))
      return false;
    if (opts.timeout && (dial < 2990 || protocol != "quic" || initialized < 0 ||
        (name == "B" && track.first >= 7'000'000))) return false;
    if (!opts.dynamic) return opts.no_decode || decoded == track.video;
    if (!track.uninterrupted(opts, filtered_frames) || !saw_frame || stats.selected <= 0 ||
        stats.decoded < stats.selected ||
        stats.decoded > track.video || stats.audio_frames != track.frames || input.frames != track.frames ||
        stats.played_frames != output.frames || stats.muted_copies || leaked || trace.isEmpty() ||
        !input.valid(name == "A", false, opts) || !output.valid(name == "A", true, opts)) return false;
    if (name == "A" && opts.paused) {
      int suspended = 0;
      for (const auto& entry : trace) {
        const auto row = entry.toArray();
        if (row[1].toInteger() != 1) continue;
        if (row[2] != -1 || row[3] != -1 || row[4] != -1 || row[5] != 0) return false;
        ++suspended;
      }
      if (!resumes || track.state.generation < 2 || suspended < 45) return false;
    }
    if (name == "A") return mute_at >= 2'000'000 && mute_at < 3'000'000 && stats.muted_input > 0 &&
                          unmute_at >= 10'000'000 && unmute_at < 11'000'000;
    if (opts.still && (track.first < opts.resume_ms() * 1000LL ||
        track.first > (opts.resume_ms() + 1200) * 1000LL)) return false;
    if (opts.crossing && filtered_frames != 480) return false;
    return track.first >= late_join_us && mute_at == -1 && unmute_at == -1 && !stats.muted_input &&
           (!delay || (delay->frames > 0 && delay->stall_ms >= 640));
  }

  QJsonObject report() const {
    auto result = opts.dynamic ? QJsonObject{} : track.fixed();
    result["listener"] = name;
    result["media"] = opts.description();
    result["protocol"] = protocol;
    if (!opts.local()) result["worker_exit"] = exit_code;
    result["ssc2"] = track.report(opts.dynamic);
    if (!opts.local()) {
      result["initialized_ms"] = initialized;
      result["dial_ms"] = dial;
    }
    if (!opts.dynamic) {
      result["decoded"] = decoded;
      result["decode_check_ms"] = decode_ns / 1e6;
    } else {
      result["feedback"] = trace.size();
      result["feedback_ms_generation_rx_dec_sel_pending_resyncs_late"] = trace;
      result["native"] = QJsonObject{
          {"generation", qint64(track.state.generation)}, {"video", track.video}, {"keys", track.keys},
          {"audio", track.audio}, {"audio_frames", stats.audio_frames}, {"decoded", stats.decoded},
          {"selected", stats.selected}, {"first_pts_us", track.first}, {"last_pts_us", track.last},
          {"first_decoded_pts_us", stats.first_decoded_us}, {"decoded_pts_us", stats.decoded_pts_us},
          {"first_selected_pts_us", stats.first_selected_us}, {"selected_pts_us", stats.selected_pts_us},
          {"peak_pending", stats.peak_pending}, {"max_gap_ms", stats.max_gap_us / 1000},
          {"stale_outputs", stats.stale_outputs}, {"resyncs", stats.resyncs},
          {"mix_events", mix_events}, {"pauses", pauses}, {"resumes", resumes},
          {"mute_at", mute_at}, {"unmute_at", unmute_at}, {"muted_input", stats.muted_input},
          {"muted_copies", stats.muted_copies + leaked}, {"copied", stats.played_frames},
          {"late_observation_frames", stats.late_observation_frames},
          {"max_observation_lag_us", stats.max_observation_lag_us},
          {"drained", stats.flushed_frames}, {"starts", stats.starts},
          {"slow_frames", delay ? delay->frames.load() : 0}, {"stall_ms", delay ? delay->stall_ms.load() : 0},
          {"stall_at_us", delay ? delay->stall_at.load() : -1},
          {"unequal_input", input.unequal}, {"unequal_output", output.unequal},
          {"input", input.report()}, {"played", output.report()}};
    }
    return result;
  }
};
}  // namespace
}  // namespace hdrshot

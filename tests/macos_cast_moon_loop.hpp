#pragma once

#include "macos_cast_moon_source.hpp"

namespace hdrshot {
namespace {

struct MoonPoint {
  qint64 pts, at;
};

QJsonObject moon_timing(const std::vector<MoonPoint>& points) {
  qint64 max_gap = 0, max_idr_gap = 0, max_pts_gap = 0;
  int idrs = 0;
  for (std::size_t i = 0; i < points.size(); ++i) {
    const auto& point = points[i];
    const bool idr = point.pts % 1'000'000 == 0;
    if (idr) ++idrs;
    if (!i) continue;
    const auto gap = point.at - points[i - 1].at;
    max_gap = std::max(max_gap, gap);
    max_pts_gap = std::max(max_pts_gap, point.pts - points[i - 1].pts);
    if (idr) max_idr_gap = std::max(max_idr_gap, gap);
  }
  if (points.empty()) return {{"observations", 0}};
  return {{"observations", qint64(points.size())}, {"idrs", idrs},
          {"first_pts_us", points.front().pts}, {"last_pts_us", points.back().pts},
          {"first_observed_us", points.front().at}, {"last_observed_us", points.back().at},
          {"max_gap_us", max_gap}, {"max_idr_gap_us", max_idr_gap}, {"max_pts_gap_us", max_pts_gap}};
}

struct MoonViewer {
  CastTransport channel;
  std::unique_ptr<CastPlayer> player;
  std::vector<MoonPoint> received, decode, select;
  mac_cast::MemoryPlaybackStats stats;
  QCryptographicHash digest{QCryptographicHash::Sha256};
  std::shared_ptr<std::atomic<int>> released = std::make_shared<std::atomic<int>>(0);
  qint64 last_feedback{}, ready_at{-1}, closed_at{-1}, payload_bytes{}, peak_pending{};
  int process_exit{-1}, first_frames{}, audio{};
  QString protocol, end, id;
  bool waiting{}, approved{}, joined{}, retired{};

  void sample(qint64 now) {
    if (!player || retired) return;
    const auto s = player->playback_stats();
    const auto append = [now](auto& events, qint64 pts) {
      if (pts >= 0 && (events.empty() || events.back().pts != pts)) events.push_back({pts, now});
    };
    append(decode, s.decoded_pts_us);
    append(select, s.selected_pts_us);
    peak_pending = std::max(peak_pending, qint64(s.pending));
    if (now - last_feedback >= 250'000) {
      channel.playback(s);
      last_feedback = now;
    }
  }

  void close(qint64 now) {
    if (std::exchange(retired, true)) return;
    closed_at = now;
    if (player) {
      stats = mac_cast::memory_playback_stats(player.get());
      player->retire([done = released] { ++*done; });
    } else ++*released;
    channel.stop();
  }

  QJsonObject receipt(qint64 origin, const MoonSource& source) const {
    QJsonArray timeline, seconds;
    const auto observed = [](const auto& stage, qint64 pts) {
      const auto found = std::ranges::lower_bound(stage, pts, {}, &MoonPoint::pts);
      return found != stage.end() && found->pts == pts ? found->at : -1;
    };
    for (const auto& packet : received) {
      const auto* au = source.at(packet.pts);
      const auto d = observed(decode, packet.pts);
      const auto s = observed(select, packet.pts);
      timeline.append(QJsonArray{packet.pts, au->submitted - origin, packet.at - origin,
                                 d < 0 ? -1 : d - origin, s < 0 ? -1 : s - origin});
    }
    for (int second = 0; second < source.opts.seconds; ++second) {
      const auto count = [second](const auto& stage) {
        return std::count_if(stage.begin(), stage.end(), [second](const MoonPoint& point) {
          return point.pts / 1'000'000 == second;
        });
      };
      seconds.append(QJsonArray{second, qint64(count(received)), qint64(count(decode)), qint64(count(select))});
    }
    return {{"protocol", protocol}, {"received", moon_timing(received)}, {"decoded_observed", moon_timing(decode)},
            {"selected_observed", moon_timing(select)}, {"decoded", stats.decoded}, {"selected", stats.selected},
            {"sha256", QString::fromLatin1(digest.result().toHex())}, {"payload_bytes", payload_bytes},
            {"first_frame_events", first_frames}, {"audio_events", audio}, {"release_callbacks", released->load()},
            {"resyncs", stats.resyncs}, {"stale_outputs", stats.stale_outputs}, {"max_actual_selection_gap_us", stats.max_gap_us},
            {"peak_pending", std::max(peak_pending, stats.peak_pending)}, {"closed_at_us", closed_at},
            {"end", end}, {"process_exit", process_exit}, {"per_source_second", seconds},
            {"frame_times_us", timeline}};
  }
};

class MoonLoop {
 public:
  bool start(QStringView fixture, const QString& directory, bool both) {
    both_ = both;
    if (!source_.load(fixture, directory)) return false;
    source_.opts.role = "moon-loop";
    source_.opts.peer = Access::loop_local().ip;
    auto initial = source_.prime();
    if (initial.isEmpty()) return false;
    clock_.start();
    watch(host_, host_exit_);
    host_.event_received = [this](const QJsonObject& item) { host_event(item); };
    if (!Access::loop_host(host_, source_.opts, std::move(initial), source_.queue)) return false;
    QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { @autoreleasepool { tick(); } });
    timer_.setTimerType(Qt::PreciseTimer);
    timer_.start(2);
    return true;
  }

 private:
  qint64 now() const { return clock_.nsecsElapsed() / 1000; }

  void watch(CastTransport& channel, int& status) {
    QObject::connect(Access::process(channel), &QProcess::finished, &timer_,
                     [&status](int code, QProcess::ExitStatus exit) {
      status = exit == QProcess::NormalExit ? code : -2;
    });
  }

  void join(MoonViewer& viewer) {
    watch(viewer.channel, viewer.process_exit);
    viewer.channel.event_received = [this, &viewer](const QJsonObject& item) { viewer_event(viewer, item); };
    viewer.channel.packet_received = [this, &viewer](CastPacket packet) { receive(viewer, std::move(packet)); };
    if (!Access::loop_join(viewer.channel, source_.opts, invite_)) stop("viewer_launch");
  }

  void host_event(const QJsonObject& item) {
    const auto op = item["op"].toString();
    if (closing_ >= 0) return;
    if (op == "ready" && invite_.isEmpty()) {
      invite_ = item["invite"].toString();
      return join(primary_);
    }
    if (op == "end") {
      host_end_ = item["reason"].toString();
      return stop("host_end");
    }
    const auto id = item["id"].toString();
    if (op == "request") {
      const auto protocol = item["protocol"].toString();
      auto& viewer = primary_.id.isEmpty() ? primary_ : late_;
      if ((!late_started_ && &viewer == &late_) || !viewer.id.isEmpty() ||
          item["ip"] != "127.0.0.1" || item["name"] != "synthetic" ||
          (protocol != "tcp" && protocol != "quic") ||
          !QRegularExpression("^[0-9a-f]{32}$").match(id).hasMatch() || id == primary_.id)
        return stop("host_request");
      viewer.id = id;
      host_.send({{"op", "allow"}, {"id", id}});
      return;
    }
    auto* viewer = id == primary_.id ? &primary_ : id == late_.id && late_started_ ? &late_ : nullptr;
    if (!viewer || id.isEmpty()) return stop("host_event");
    if (op == "joined" && !viewer->joined) viewer->joined = true;
    else if (op == "loop_path_ready" && viewer->joined && viewer->ready_at < 0) viewer->ready_at = now();
    else if (op == "left" && viewer == &late_ && remove_at_ >= 0) late_left_ = true;
    else stop("host_transition");
  }

  void viewer_event(MoonViewer& viewer, const QJsonObject& item) {
    if (closing_ >= 0) return;
    const auto op = item["op"].toString();
    if (op == "end") {
      viewer.end = item["reason"].toString();
      if (&viewer != &late_ || remove_at_ < 0 || viewer.end != "removed") return stop("viewer_end");
      return viewer.close(now());
    }
    if (op == "waiting" && !viewer.waiting) {
      viewer.waiting = true;
      viewer.protocol = item["protocol"].toString();
      if (viewer.protocol != "tcp" && viewer.protocol != "quic") stop("viewer_protocol");
      return;
    }
    if (op == "pending" && viewer.waiting && !viewer.approved) return;
    const auto state = viewer.channel.playback_state();
    if (op != "approved" || viewer.approved || !viewer.waiting || item["protocol"] != viewer.protocol ||
        !viewer.channel.dynamic() || !viewer.channel.moonlight() ||
        item["media"].toObject() != source_.opts.description() || state.generation != 1 ||
        state.audio || state.suspended) return stop("viewer_approval");
    viewer.approved = true;
    auto media = source_.opts.media;
    media.moonlight = viewer.channel.moonlight();
    CastPlaybackEvents events;
    events.first_frame_generation = [this, &viewer](quint64 generation) {
      if (viewer.retired || generation != 1 || ++viewer.first_frames != 1) stop("viewer_first_frame");
    };
    events.failed_generation = [this](quint64) { stop("viewer_decode"); };
    viewer.player = mac_cast::make_cast_memory_player(media, std::move(events),
        [this, &viewer](qint64, const QByteArray&) { ++viewer.audio; stop("viewer_audio_output"); });
    if (!viewer.player || !viewer.player->set_playback_state(state)) return stop("viewer_player");
    viewer.player->mute(true);
  }

  void receive(MoonViewer& viewer, CastPacket packet) {
    if (closing_ >= 0 || viewer.retired || !viewer.player) return stop("packet_after_close");
    const auto* au = source_.at(packet.pts_us);
    if (!au || au->submitted < 0 || packet.kind != (au->key ? 'I' : 'V') || packet.generation != 1 ||
        packet.audio_revision || packet.data != au->bytes) return stop("viewer_packet_integrity");
    const auto index = static_cast<std::size_t>(au - source_.units.data());
    if (viewer.received.empty()) {
      if (!au->key || (&viewer == &primary_ ? index != 0 : index < std::size_t(2 * source_.opts.rate)))
        return stop("viewer_first_packet");
    } else if (au != source_.at(viewer.received.back().pts) + 1) {
      return stop("viewer_packet_gap");
    }
    viewer.payload_bytes += packet.data.size();
    viewer.digest.addData(packet.data);
    viewer.received.push_back({packet.pts_us, now()});
    viewer.player->video(packet.pts_us, au->key, std::move(packet.data));
  }

  void stop(QString reason = {}) {
    if (!reason.isEmpty() && error_.isEmpty()) error_ = std::move(reason);
    if (closing_ >= 0) return;
    closing_ = now();
    // Seal the native outputs before taking down the worker connections.
    primary_.close(closing_);
    if (late_started_) late_.close(closing_);
    host_.stop();
    invite_.clear();
  }

  void tick() {
    const auto time = now();
    if (closing_ >= 0) {
      if (!cast_busy() && primary_.released->load() && (!late_started_ || late_.released->load()))
        return finish();
      if (time - closing_ > 3'000'000) {
        if (error_.isEmpty()) error_ = "teardown_timeout";
        finish();
      }
      return;
    }
    if (time > 20'000'000) return stop("loop_timeout");
    primary_.sample(time);
    late_.sample(time);
    if (origin_ < 0) {
      if (primary_.approved && primary_.ready_at >= 0) origin_ = time;
      else return;
    }
    if (source_.cursor < source_.units.size()) {
      const auto& next = source_.units[source_.cursor];
      if (time < origin_ + next.pts) return;
      // One producer and one AU per timer firing. A stalled sender must
      // fail this fixture, rather than submit a group of late source frames.
      if (time - origin_ - next.pts >= 1'000'000 / source_.opts.rate) return stop("source_timer_late");
      const auto plan = source_.queue->video_plan();
      if (plan.revision != source_.reported_revision) {
        plans_.append(QJsonArray{next.pts, qint64(plan.revision), qint64(plan.generation),
                                 qint64(plan.admission_revision), plan.fps, qint64(plan.target_bps), plan.request_idr});
      }
      if (!source_.submit(time)) return stop("source_queue");
      if (both_ && next.pts >= 1'250'000 && !late_started_) {
        late_started_ = true;
        return join(late_);
      }
      if (both_ && next.pts >= 3'250'000 && remove_at_ < 0) {
        if (!late_.first_frames || late_.retired) return stop("late_viewer_never_started");
        remove_at_ = time;
        host_.send({{"op", "remove"}, {"id", late_.id}});
      }
      return;
    }
    const auto final_pts = source_.units.back().pts;
    if (!primary_.select.empty() && primary_.select.back().pts == final_pts &&
        (!both_ || (late_.retired && late_left_))) return stop();
    if (time > origin_ + final_pts + 2'000'000) stop("playback_drain");
  }

  void finish() {
    timer_.stop();
    const auto finish_error = [this](bool ok, QString reason) {
      if (!ok && error_.isEmpty()) error_ = std::move(reason);
    };
    const auto& a = primary_;
    finish_error(source_.cursor == source_.units.size() && a.received.size() == source_.units.size() &&
                 a.stats.decoded == qint64(source_.units.size()) && a.stats.selected > 0 &&
                 a.stats.selected_pts_us == source_.units.back().pts && a.first_frames == 1 &&
                 !a.audio && a.released->load() == 1 && a.process_exit == 0 && host_exit_ == 0,
                 "primary_counts");
    if (both_) {
      const auto& b = late_;
      finish_error(b.first_frames == 1 && b.end == "removed" && b.process_exit == 0 && late_left_ &&
                   !b.audio && b.released->load() == 1 && !b.received.empty() &&
                   b.received.back().pts < source_.units.back().pts, "late_counts");
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    std::vector<MoonPoint> submitted;
    for (const auto& au : source_.units) {
      if (au.submitted < 0) break;
      digest.addData(au.bytes);
      submitted.push_back({au.pts, au.submitted});
    }
    QJsonObject report{
      {"fps", source_.opts.rate}, {"color", source_.opts.media.color}, {"source_generation", qint64(source_.generation)},
      {"source_bps", source_.bytes * 8 / source_.opts.seconds}, {"source", moon_timing(submitted)},
      {"source_sha256", QString::fromLatin1(digest.result().toHex())}, {"host_exit", host_exit_}, {"host_end", host_end_},
      {"source_origin_us", origin_}, {"closed_at_us", closing_}, {"finished_at_us", now()},
      {"plan_fields", QJsonArray{"first_pts", "revision", "generation", "admission_revision", "fps", "target_bps", "request_idr"}},
      {"plans", plans_},
      {"frame_fields", QJsonArray{"pts", "native_queue_submit", "viewer_ipc_delivery", "decode_observed", "select_observed"}},
      {"per_second_fields", QJsonArray{"source_second", "received", "decode_observed", "select_observed"}},
      {"A", primary_.receipt(origin_, source_)}
    };
    if (late_started_) report["B"] = late_.receipt(origin_, source_);
    if (!error_.isEmpty()) report["error"] = error_;
    std::puts(QJsonDocument(report).toJson(QJsonDocument::Compact).constData());
    QCoreApplication::exit(error_.isEmpty() ? 0 : 1);
  }

  MoonSource source_;
  CastTransport host_;
  MoonViewer primary_, late_;
  QTimer timer_;
  QElapsedTimer clock_;
  QString invite_, error_, host_end_;
  QJsonArray plans_;
  qint64 origin_{-1}, closing_{-1}, remove_at_{-1};
  int host_exit_{-1};
  bool both_{}, late_started_{}, late_left_{};
};

int run_moon_loop(QCoreApplication& app) {
  const auto args = app.arguments();
  auto loop = std::make_unique<MoonLoop>();
  if ((args.size() != 4 && (args.size() != 5 || args[4] != "both")) ||
      !loop->start(args[2], args[3], args.size() == 5)) {
    std::fputs("Invalid loopback fixture, runtime, or disabled Sunshine profile. See --help.\n", stderr);
    return 2;
  }
  return app.exec();
}

}  // namespace
}  // namespace hdrshot

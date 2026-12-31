#pragma once

// Test-only options and measurements shared by the source and each viewer.
// No room, ticket, peer address, process output or media goes into a receipt.
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <map>
#include <numbers>

namespace hdrshot {
namespace {
constexpr int ssc2_header = cast_media_header_bytes;
constexpr qint64 late_join_us = 3'500'000;

struct Trial {
  QString role, peer, package, adapter, listener{"A"}, preference{"smooth"};
  QString trace_recovery, trace_output;
  CastMedia media{{3840, 2160}, 10, 420, "pq", true, true, true};
  int seconds{6}, rate{60}, gop{60};
  bool dynamic{}, slow{}, timeout{}, hold{}, stalled{}, no_decode{}, silent{}, select_color{}, paused{};
  bool legacy{}, switch_source{}, still{}, retry{}, delayed{}, crossing{}, blocks{}, overload{};
  int resume_ms() const { return retry ? 16250 : 4350; }
  bool local() const { return role == "check"; }
  bool sending() const { return role != "join"; }

  bool valid_trace() const {
    // These paths are consumed by Python, so Qt resource paths cannot be used.
    if (role != "host" || !dynamic || seconds != 48 || timeout || hold || !adapter.isEmpty() ||
        !trace_recovery.startsWith('/') || !trace_output.startsWith('/')) return false;
    const QFileInfo script(trace_recovery), output(trace_output);
    const QFileInfo parent(output.path());
    if (script.fileName() != "recovery_trace.py" || !script.isFile() || !trace_output.endsWith(".json") ||
        output.exists() || output.isSymLink() || !parent.isDir() || !parent.isWritable()) return false;
    // Leave all application bundles intact, even through a directory symlink.
    const auto directory = parent.canonicalFilePath();
    const QRegularExpression bundle("(?i)\\.app(/|$)");
    return !directory.isEmpty() && !output.path().contains(bundle) && !directory.contains(bundle);
  }

  bool parse(QStringList args) {
    if (args.size() < 2) return false;
    role = args.at(1);
    args.remove(0, 2);
    QSet<QString> flags;
    QStringList position;
    int height = 0;
    for (auto it = args.begin(); it != args.end(); ++it) {
      const auto key = *it;
      if (!key.startsWith("--")) { position.append(key); continue; }
      if (flags.contains(key)) return false;
      flags.insert(key);
      if (key == "--dynamic") dynamic = true;
      else if (key == "--slow") slow = true;
      else if (key == "--tcp-timeout") timeout = true;
      else if (key == "--pause") paused = true;
      else if (key == "--switch-source") switch_source = true;
      else if (key == "--still") still = true;
      else if (key == "--blocks") blocks = true;
      else if (key == "--overload") overload = true;
      else if (key == "--retry") retry = true;
      else if (key == "--late-proof") delayed = true;
      else if (key == "--crossing") crossing = true;
      else if (++it == args.end()) return false;
      else if (key == "--peer") peer = *it;
      else if (key == "--package") package = *it;
      else if (key == "--quiet-first") adapter = *it;
      else if (key == "--hold-receipts") { hold = true; adapter = *it; }
      else if (key == "--trace-recovery") trace_recovery = *it;
      else if (key == "--trace-output") trace_output = *it;
      else if (key == "--listener") listener = *it;
      else if (key == "--color") media.color = *it;
      else if (key == "--seconds") seconds = it->toInt();
      else if (key == "--fps") rate = it->toInt();
      else if (key == "--preference") preference = *it;
      else if (key == "--av-height" && (*it == "1080" || *it == "2160")) height = it->toInt();
      else if (key == "--size" && *it == "1536x864") height = 864;
      else return false;
    }
    if (flags.contains("--size") && (!dynamic || flags.contains("--av-height"))) return false;
    if (dynamic && !flags.contains("--seconds")) seconds = retry ? 20 : 16;
    if ((flags.contains("--trace-recovery") || flags.contains("--trace-output")) &&
        (flags.contains("--quiet-first") || !valid_trace())) return false;
    if (blocks) {
      if (!local() || !position.isEmpty() || flags.size() != 1) return false;
      height = 180;
      listener = "both";
    } else if (role == "audience") {
      if (position.size() != 1 || flags != QSet<QString>{"--package"} || package.isEmpty()) return false;
      peer = position.front();
      height = 180;
    } else if (role.contains('-') || role == "offline" || !position.empty()) {
      legacy = true;
      if (!QStringList{"host", "join", "host-av", "host-paced", "host-chart", "join-av", "join-chart",
                       "offline", "offline-chart", "offline-av", "encode-av", "encode-paced", "stalled-av"}
               .contains(role)) return false;
      auto extra = flags;
      for (auto k : {"--package", "--tcp-timeout", "--quiet-first"}) extra.remove(k);
      if (!extra.empty()) return false;
      const bool av = role.endsWith("-av") || role.endsWith("-paced");
      silent = role.endsWith("-chart");
      no_decode = role == "encode-av" || role == "encode-paced" || role == "stalled-av";
      stalled = role == "stalled-av";
      if (role.contains('-') && !av && !silent) return false;
      role = no_decode ? "offline" : role.section('-', 0, 0);
      if (role == "offline") role = "check";
      if (!local()) {
        if (position.empty()) return false;
        peer = position.takeFirst();
      }
      if (role == "join") select_color = true;
      else {
        if (position.size() < 2) return false;
        media.color = position.takeFirst();
        seconds = position.takeFirst().toInt();
      }
      if (av || (silent && local() && !position.empty())) {
        if (position.size() != 1) return false;
        height = position.takeFirst().toInt();
        if (height != 1080 && height != 2160 && !(silent && height == 720)) return false;
      } else height = silent ? 720 : 180;
      if (!position.empty() || (!local() && (av || silent) && (seconds < 4 || seconds > 8)) ||
          seconds < 1 || seconds > 3600) return false;
    } else {
      if (!height || (!local() && package.isEmpty()) ||
          (dynamic ? seconds < 16 || seconds > 180 : seconds != 6)) return false;
    }
    if (role != "host" && role != "join" && role != "audience" && !local()) return false;
    if (media.color != "pq" && media.color != "709" && !(local() && legacy && media.color == "p3"))
      return false;
    if ((preference != "smooth" && preference != "quality") || (rate != 30 && rate != 60) ||
        (!dynamic && (rate != 60 || preference != "smooth")) ||
        (listener != "A" && listener != "B" && listener != "both") ||
        (listener != "A" && !blocks && (!dynamic || role == "host")) ||
        (slow && (!dynamic || listener == "A" || role == "host")) ||
        (paused && (!local() || !dynamic || listener == "B")) ||
        ((switch_source || still || delayed || crossing) && (!local() || !dynamic || listener != "both")) ||
        (retry && (!still || seconds < 20)) || (overload && !still) ||
        (switch_source && (still || delayed || crossing)) ||
        (still && (slow || crossing || delayed)) ||
        (flags.contains("--listener") && (!dynamic || role == "host")) ||
        (timeout && (role != "join" || adapter.isEmpty() || package.isEmpty() || slow || hold ||
                     !flags.contains("--quiet-first") || (dynamic && (listener != "both" || seconds != 16)))) ||
        (hold && (!dynamic || role != "join" || listener != "both" || seconds != 48 || slow ||
                  timeout || adapter.isEmpty() || flags.contains("--quiet-first"))) ||
        (!timeout && !hold && !adapter.isEmpty())) return false;
    if (local()) {
      if (!peer.isEmpty() || !package.isEmpty()) return false;
    } else if (peer.isEmpty() || (!package.isEmpty() &&
               (!QDir::isAbsolutePath(package) || !package.endsWith(".app"))) ||
               (!adapter.isEmpty() && !QDir::isAbsolutePath(adapter)) ||
               !pipe_fd(role == "join" ? STDIN_FILENO : STDOUT_FILENO)) return false;
    media.bits = media.color == "pq" ? 10 : 8;
    media.size = QSize(height * 16 / 9, height);
    media.audio = !dynamic && !silent;
    gop = height == 180 || silent ? 30 : fps;
    return true;
  }

  ResolvedRecording mode() const {
    ResolvedRecording result{};
    result.selection.local_pixels = {0, 0, media.size.width(), media.size.height()};
    result.target = RecordingTarget::cast;
    result.chroma = RecordingChroma::yuv420;
    result.cast_settings = RecordingCastSettings{
        preference == "smooth" ? CastPreference::smooth : CastPreference::quality,
        rate == 30 ? CastFrameRate::fps_30 : CastFrameRate::fps_60};
    result.format = cast_format(media.bits == 10 ? RecordingRange::hdr : RecordingRange::sdr,
                                *result.cast_settings);
    if (media.color == "p3") result.format.sdr_gamut = RecordingSdrGamut::display_p3;
    result.audio = {media.audio, false};
    return result;
  }

  QJsonObject description() const {
    return {{"width", media.size.width()}, {"height", media.size.height()}, {"bits", media.bits},
            {"chroma", 420}, {"color", media.color}, {"audio", true}};
  }

  // First use the program's parser for the complete ticket, then compare all
  // public capabilities with this trial, before starting an outbound worker.
  bool invitation(const QString& raw, const QString& ip) {
    const auto [invite, address] = parse_cast_invitation(raw);
    if (address != ip || address.isEmpty() || invite != raw) return false;
    const auto parts = invite.section(' ', -1).split('-');
    if (parts.size() != 12 || parts[0] != "SSC2" || parts[1] != ip ||
        (timeout && (!parts[2].toInt() || !parts[3].toInt())) ||
        parts[4] != QString("%1x%2").arg(media.size.width()).arg(media.size.height()) ||
        parts[6] != "420" || parts[8] != "1") return false;
    if (select_color) {
      media.color = parts[7];
      media.bits = media.color == "pq" ? 10 : 8;
    }
    return parts[5].toInt() == media.bits && parts[7] == media.color;
  }
};

// Keep exactly the bytes dequeued for Host separate from the wire view.
// Never infer missing evidence from a presentation timestamp or current plan.
struct SourceRecord {
  QByteArray wire;
  qint64 evidence{-1}, pts{-1};
  quint64 generation{};
  bool audio() const { return wire.front() == 'A'; }
  bool parse(const QByteArray& local) {
    if (local.size() <= ssc2_header || local.size() > 16 * 1024 * 1024) return false;
    if (local.front() == 'a') {
      if (local.size() <= 9 + ssc2_header || local[9] != 'A' ||
          local.size() > 9 + ssc2_header + qsizetype(4 * cast_max_audio_frames) ||
          (local.size() - 9 - ssc2_header) % 4) return false;
      evidence = qFromBigEndian<qint64>(local.constData() + 1);
      wire = local.sliced(9);
    } else if (local.front() == 'i' || local.front() == 'v') {
      evidence = qFromBigEndian<qint64>(local.constData() + 17);
      wire = local;
      wire[0] = local.front() == 'i' ? 'I' : 'V';
      qToBigEndian<quint64>(0, wire.data() + 17);
    } else return false;
    pts = qFromBigEndian<qint64>(wire.constData() + 1);
    generation = qFromBigEndian<quint64>(wire.constData() + 9);
    return pts >= 0 && generation && evidence >= 0 &&
           (audio() ? evidence <= pts && qFromBigEndian<quint64>(wire.constData() + 17) : evidence > 0);
  }
};

// Local, one-use analogue of D's per-viewer admission. First and true
// generation changes need a fresh surface. A same-generation join also
// needs actual applied evidence for this request or a later hot adjustment.
struct AdmissionProof {
  quint64 revision{}, generation{};
  qint64 after{-1}, minimum{-1}, start{-1};
  bool request(const CastVideoPlan& plan, qint64 last, bool switched) {
    if (revision || !plan.admission_revision || plan.admission_revision != plan.revision ||
        plan.suspended || plan.probe || !plan.generation) return false;
    revision = plan.admission_revision;
    generation = plan.generation;
    after = last;
    if (switched) minimum = 0;
    return true;
  }
  void confirm(const QJsonObject& item, const CastVideoPlan& current) {
    const auto first = item["first_pts_us"].toInteger(-1);
    if (revision && minimum < 0 && item["op"] == "video_applied" && item["status"] == "applied" &&
        !current.probe && !current.suspended && current.revision >= revision &&
        current.generation == generation && item["generation"].toInteger() == qint64(generation) &&
        item["revision"].toInteger() == qint64(current.revision) && current.fps > 0 &&
        current.target_bps && current.peak_bps && item["fps"].toInt() == current.fps &&
        item["target_bps"].toInteger() == current.target_bps &&
        item["peak_bps"].toInteger() == current.peak_bps && first > after) minimum = first;
  }
  bool allows(const SourceRecord& data) {
    if (!revision || minimum < 0 || data.generation != generation || data.pts <= after ||
        data.pts < minimum || data.pts < start) return false;
    if (data.audio()) return start >= 0 && data.evidence >= start;
    if (data.evidence < qint64(revision) || (start < 0 && data.wire.front() != 'I')) return false;
    if (start < 0) start = data.pts;
    return true;
  }
};

QByteArray record(const CastPacket& packet) {
  QByteArray raw(ssc2_header, Qt::Uninitialized);
  raw[0] = packet.kind;
  qToBigEndian(packet.pts_us, raw.data() + 1);
  qToBigEndian(packet.generation, raw.data() + 9);
  qToBigEndian(packet.audio_revision, raw.data() + 17);
  return raw.append(packet.data);
}

struct Digest {
  QCryptographicHash full{QCryptographicHash::Sha256}, comparable{QCryptographicHash::Sha256};
  std::map<int, QCryptographicHash> seconds;

  void add(const QByteArray& data, int second, bool dynamic) {
    full.addData(data);
    const auto accumulate = [&](QCryptographicHash& hash) {
      hash.addData(QByteArrayView(data).first(9));
      hash.addData(QByteArrayView(data).sliced(ssc2_header));
    };
    accumulate(comparable);
    if (dynamic) accumulate(seconds.try_emplace(second, QCryptographicHash::Sha256).first->second);
  }
  QJsonObject buckets() const {
    QJsonObject result;
    for (const auto& [second, hash] : seconds)
      result[QString::number(second)] = QString::fromLatin1(hash.result().toHex());
    return result;
  }
};

struct TimelineReceipt {
  struct Span { quint64 generation, revision; qint64 first, end; };
  CastPlaybackState state{};
  int block_offset{-1};  // -1 all three, 0 first two, 1 last two
  QJsonArray states;
  std::map<int, std::array<qint64, 4>> seconds;
  std::vector<Span> spans;
  Digest video_hash, audio_hash;
  qint64 video{}, keys{}, audio{}, frames{}, bytes{}, hevc{}, start{-1}, first{-1}, last{-1}, sound{-1};
  QElapsedTimer elapsed;
  std::vector<qint64> intervals;
  qint64 first_ns{}, last_ns{};

  bool change(const QString& op, CastPlaybackState next) {
    if (!next.generation || next.generation < state.generation ||
        next.audio_revision < state.audio_revision || next.audio_pts_us < state.audio_pts_us ||
        (op == "audio") != (next.generation == state.generation) ||
        (!next.audio_revision && (next.audio || next.audio_pts_us)) ||
        (next.audio_revision == state.audio_revision &&
          (next.audio != state.audio || next.audio_pts_us != state.audio_pts_us))) return false;
    if (next.generation != state.generation) start = -1;
    state = next;
    states.append(QJsonArray{op, qint64(next.generation), qint64(next.audio_revision),
                             next.audio_pts_us, next.audio});
    return true;
  }

  qint64 expected_stamp(const Trial& opts, qint64 n, int rate) const {
    const qint64 gap = opts.blocks ? 2 * (n / (2 * rate)) + 4 * std::max(0, block_offset) : 0;
    return gap * 1'000'000 + n * 1'000'000 / rate;
  }
  bool add(const Trial& opts, const QByteArray& raw) {
    if (raw.size() <= ssc2_header || raw.size() > 16 * 1024 * 1024) return false;
    const auto kind = raw[0];
    const auto pts = qFromBigEndian<qint64>(raw.constData() + 1);
    const auto generation = qFromBigEndian<quint64>(raw.constData() + 9);
    const auto revision = qFromBigEndian<quint64>(raw.constData() + 17);
    const auto limit = 1'000'000LL * (opts.blocks ? 10 : opts.seconds);
    if (pts < 0 || pts >= limit || !generation ||
        state.suspended || generation != state.generation) return false;
    const int second = int(pts / 1'000'000);
    auto& counts = seconds[second];
    const auto payload = QByteArrayView(raw).sliced(ssc2_header);
    if (kind == 'A') {
      if (!state.audio || start < 0 || pts < start || pts <= sound || pts < state.audio_pts_us ||
          !revision || revision != state.audio_revision || payload.size() % 4 ||
          payload.size() > qsizetype(cast_max_audio_frames * 4)) return false;
      if (!opts.dynamic) {
        if (opts.silent || pts != expected_stamp(opts, audio, 100) || payload.size() != 1920) return false;
        for (int i = 0; i < 960; ++i) {
          const auto expected = audio % 50 ? 0 : i % 2 ? -pulse : pulse;
          if (qFromLittleEndian<qint16>(payload.data() + i * 2) != expected) return false;
        }
      }
      const auto begin = (pts * 48 + 500) / 1000, end = begin + payload.size() / 4;
      if (end > limit * 48 / 1000 || (!spans.empty() && begin < spans.back().end)) return false;
      if (opts.dynamic && (begin < 48000 || (end > 7 * 48000 && begin < 9 * 48000))) return false;
      if (spans.empty() || spans.back().generation != generation ||
          spans.back().revision != revision || spans.back().end != begin)
        spans.push_back({generation, revision, begin, end});
      else spans.back().end = end;
      frames += end - begin;
      sound = pts;
      ++audio;
      ++counts[2];
      counts[3] += raw.size();
      audio_hash.add(raw, second, opts.dynamic);
    } else {
      if ((kind != 'I' && kind != 'V') || revision || pts <= last || (start < 0 && kind != 'I')) return false;
      if (!opts.dynamic && (pts != expected_stamp(opts, video, fps) || kind != (video % opts.gop ? 'V' : 'I')))
        return false;
      if (start < 0) start = pts;
      if (first < 0) first = pts;
      if (!elapsed.isValid()) elapsed.start();
      const auto now = elapsed.nsecsElapsed();
      if (!video) first_ns = now;
      else intervals.push_back(now - last_ns);
      last_ns = now;
      last = pts;
      ++video;
      keys += kind == 'I';
      ++counts[0];
      counts[1] += raw.size();
      hevc += payload.size();
      video_hash.add(raw, second, opts.dynamic);
    }
    bytes += raw.size();
    return true;
  }

  // No overlap or out-of-window samples can pass add(). For a normal
  // local run each remaining 10 ms input must be accounted for exactly.
  bool uninterrupted(const Trial& opts, qint64 filtered_frames = 0) const {
    if (!opts.local() || !opts.dynamic) return true;
    const qint64 begin = (first + 9999) / 10000;
    const auto blocks = [&](int low, int high) {
      return std::max<qint64>(0, high - std::max<qint64>(low, begin));
    };
    return frames + filtered_frames == 480 * (blocks(100, 700) + blocks(900, opts.seconds * 100));
  }

  bool complete(const Trial& opts) const {
    if (opts.dynamic) return video && keys && audio && frames;
    const auto duration = opts.blocks && block_offset >= 0 ? 4 : opts.seconds;
    return video == duration * fps && keys == video / opts.gop &&
           audio == (opts.silent ? 0 : duration * 100) && frames == audio * 480;
  }

  QJsonObject report(bool dynamic) const {
    QJsonArray segments;
    for (const auto& s : spans)
      segments.append(QJsonObject{{"generation", qint64(s.generation)}, {"revision", qint64(s.revision)},
                                  {"first_frame", s.first}, {"end_frame", s.end}});
    QJsonObject bins;
    for (const auto& [sec, counts] : seconds)
      bins[QString::number(sec)] = QJsonArray{counts[0], counts[1], counts[2], counts[3]};
    QJsonObject result{{"video", video}, {"audio", audio}, {"keys", keys}, {"audio_frames", frames},
        {"bytes", bytes}, {"audio_spans", segments}, {"states", states},
        {"video_sha256", QString::fromLatin1(video_hash.full.result().toHex())},
        {"audio_sha256", QString::fromLatin1(audio_hash.full.result().toHex())},
        {"last_video_us", last}, {"last_audio_us", sound},
        {"per_second_video_count_bytes_audio_count_bytes", bins}};
    if (dynamic) {
      result["video_seconds_sha256"] = video_hash.buckets();
      result["audio_seconds_sha256"] = audio_hash.buckets();
    }
    return result;
  }
  QJsonObject fixed() const {
    auto deltas = intervals;
    std::ranges::sort(deltas);
    return {{"video", video}, {"keys", keys}, {"audio", audio}, {"hevc_bytes", hevc},
            {"video_sha256", QString::fromLatin1(video_hash.comparable.result().toHex())},
            {"audio_sha256", QString::fromLatin1(audio_hash.comparable.result().toHex())},
            {"first_idr_ms", first_ns / 1e6}, {"span_ms", (last_ns - first_ns) / 1e6},
            {"p95_ms", deltas.empty() ? 0. : deltas[deltas.size() * 95 / 100] / 1e6},
            {"max_interval_ms", deltas.empty() ? 0. : deltas.back() / 1e6}};
  }
};
}  // namespace
}  // namespace hdrshot

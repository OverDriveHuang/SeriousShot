#pragma once
#include "platform/qt/cast_lan.hpp"
#include <QThreadPool>

namespace hdrshot {

// The production API intentionally cannot submit a second PTS zero. Like
// windows_cast_source.hpp, use two independent queues and transfer only
// the unused gate associated with the successfully encoded bootstrap IDR.
struct CastTransportTestAccess {
  static QJsonObject handoff(CastQueue& warm, CastQueue& live, const CastMedia& media,
                             const ResolvedRecording& encoded, bool toolbar) {
    // Both queues are exclusively held here. The temporary encoder is gone
    // and the actual producer cannot start until after approval.
    const auto area = encoded.selection.local_pixels;
    const auto settings = encoded.cast_settings;
    auto plan_needed = warm.plan_;
    plan_needed.request_idr = true;
    if (!settings || encoded.target != RecordingTarget::cast || encoded.chroma != RecordingChroma::yuv420 ||
        QSize(area.width, area.height) != media.size || encoded.audio != RecordingAudioSelection{media.audio, false} ||
        encoded.format != cast_format(media.bits == 10 ? RecordingRange::hdr : RecordingRange::sdr, *settings) ||
        settings->preference != warm.preference_ || int(settings->frame_rate) != warm.ceiling_fps_ ||
        !warm.first_key_ || warm.attached_ || warm.closed_ || warm.key_taken_ || warm.queue_.size() != 1 ||
        warm.queue_.front().data[0] != 'I' || warm.last_video_pts_ != 0 || warm.last_audio_pts_ != -1 ||
        warm.plan_.revision != 1 || warm.plan_.generation != 1 || warm.mix_.revision || warm.mix_.through ||
        live.plan_ != plan_needed || live.first_key_ || live.attached_ || live.gate_ || live.gate_ready_ ||
        live.closed_ || live.last_video_pts_ != -1 || live.last_audio_pts_ != -1 || !live.queue_.empty() ||
        live.mix_.revision || live.mix_.through || live.size_ != warm.size_ || live.preference_ != warm.preference_ ||
        live.ceiling_fps_ != warm.ceiling_fps_ || !live.need_key_ || live.key_taken_) return {};
    warm.prepare_gate();
    auto options = warm.host_options(media).value_or(QJsonObject{});
    if (options.isEmpty()) return {};
    auto plan = options["plan"].toObject();
    plan["request_idr"] = true;
    options["plan"] = plan;
    live.gate_ = std::move(warm.gate_);
    live.gate_ready_ = true;
    // audience.py requires the first approved media PTS to be exactly zero.
    // The real offscreen CastHost prepares its own options a second time.
    // Transfer proof of preflight there only. The actual queue still needs
    // a fresh IDR, and all media clocks, grants and counters remain pristine.
    if (toolbar) live.first_key_ = std::exchange(warm.first_key_, false);
    warm.close();
    return options;
  }
  // The old P3 chart is only a local codec test. It cannot produce host
  // options, an invitation, a network worker or an SSC2 capability.
  static QJsonObject legacy_chart(CastQueue& q) {
    q.prepare_gate();
    if (!q.gate_) return {};
    const auto p = q.video_plan();
    return {{"reference_bps", int(q.reference_bps_)}, {"floor_bps", int(q.floor_bps_)},
            {"plan", QJsonObject{{"target_bps", int(p.target_bps)}, {"peak_bps", int(p.peak_bps)},
                 {"fps", p.fps}, {"suspended", false}, {"request_idr", true},
                 {"rebuild", false}, {"probe", false}}}};
  }
  static bool change(CastQueue& q, const QJsonObject& item, bool moonlight = false) {
    return q.change_plan(item, moonlight);
  }
  static bool profile(const CastTransport& t) { return t.profile_selected_; }
  static void ack(CastQueue& q, const QJsonObject& item) {
    q.acknowledge(item, CastQueue::Clock::now());
  }
  static auto controls(CastQueue& q) { return q.controls(CastQueue::Clock::now()); }
  static bool accepted(CastQueue& q, qint64 pts) {
    std::lock_guard lock(q.lock_);
    return q.last_audio_pts_ == pts;
  }
  static bool safe(CastQueue& q) {
    std::lock_guard lock(q.lock_);
    return !q.unsafe_audio_ && !q.unavailable_ && !q.closed_;
  }
  static bool sealed(CastQueue& q) {
    std::lock_guard lock(q.lock_);
    return !q.seal_revision_ && !q.awaiting_mix_ && !q.publish_mix_ && !q.unsafe_audio_;
  }

  static void setup(CastTransport& t, const QJsonObject& description) {
    t.used_ = t.running_ = t.dynamic_ = true;
    t.expected_media_ = description;
  }
  // Both local and LAN viewers pass through the real generation, control,
  // packet and feedback validation. A local attempt never starts a process.
  static void inject(CastTransport& t, QByteArray data) { t.receive(std::move(data)); }
  static qint64 sent(const CastTransport& t) { return t.sequence_; }
  static QString binding(const CastTransport& t) { return t.session_; }
  static void write(CastTransport& t, const QByteArray& data) { t.write_packet(data); }
  static void send(CastTransport& t, const QJsonObject& item) { t.command(item); }
  static bool initialized(CastTransport& t) { return t.pending_init_.isEmpty(); }
  static QProcess* process(CastTransport& t) { return t.process_; }

  // A test can select an already verified, absolute candidate bundle.
  // Never copy a script into it or modify the application's launch path.
  static qint64 size_on_pipe(const QJsonObject& command) {
    return 4 + QJsonDocument(command).toJson(QJsonDocument::Compact).size();
  }
  static bool runtime_for(const Trial& opts, QDir& runtime, QStringList& args) {
    const QDir bundled(QDir(QCoreApplication::applicationDirPath()).absoluteFilePath("../Resources/cast"));
    runtime = QDir(opts.package.isEmpty() ? bundled.absolutePath() :
        QDir(opts.package).absoluteFilePath("Contents/Resources/cast"));
    if (!opts.package.isEmpty() && (!QDir::isAbsolutePath(opts.package) ||
        !opts.package.endsWith(".app") || !QFileInfo(opts.package).isDir())) return false;
    const auto executable = runtime.filePath("bin/python3.14");
    QFile expected(bundled.filePath("worker.py")), selected(runtime.filePath("worker.py"));
    if (!QFileInfo(executable).isExecutable() ||
        !expected.open(QIODevice::ReadOnly) || !selected.open(QIODevice::ReadOnly) ||
        !expected.size() || expected.size() != selected.size()) return false;
    const auto worker = selected.readAll();
    if (worker != expected.readAll() ||
        QCryptographicHash::hash(worker, QCryptographicHash::Sha256).toHex() !=
            "a84fc2e9c7fa90b9a0fc3a6450b68a8b628637b268c88d04fdde75c19c8808b7") return false;
    const QString setupCode = "import sys,runpy,os;sys.path[:0]=[os.getcwd(),os.path.abspath('packages')];";
    args = QStringList{"-I", "-B", "-u", "-c"};
    if (!opts.trace_recovery.isEmpty() || !opts.trace_output.isEmpty()) {
      QFile trace(opts.trace_recovery);
      if (!opts.valid_trace() || !trace.open(QIODevice::ReadOnly) ||
          QCryptographicHash::hash(trace.readAll(), QCryptographicHash::Sha256).toHex() !=
              "196457c8b466b8a5f52fbce16e1ea8c31b0adf6a75e5411e1bd1be525767f659") return false;
      args << setupCode + "import worker;sys.modules['network_worker']=worker;"
                          "runpy.run_path(sys.argv.pop(1),run_name='__main__')"
           << opts.trace_recovery << opts.trace_output;
    } else if (opts.timeout || opts.hold) {
      QFile adapter(opts.adapter);
      const auto digest = opts.timeout ? "ef69e369ac97a5dd113557e23fd60d9da2d8b4cc89bee88066da94a91ddf1932"
                                      : "1638803ef7f6470eeb20768935bfc84cc22bd88b72225d6dc7fa00dfa3c663a7";
      if (opts.role != "join" || !QDir::isAbsolutePath(opts.adapter) || !adapter.open(QIODevice::ReadOnly) ||
          QCryptographicHash::hash(adapter.readAll(), QCryptographicHash::Sha256).toHex() != digest) return false;
      args << setupCode + "import worker;sys.modules['network_worker']=worker;"
                          "runpy.run_path(sys.argv[1],run_name='__main__')" << opts.adapter;
    } else args << setupCode + "runpy.run_path('worker.py',run_name='__main__')";
    return true;
  }
  static bool start(CastTransport& t, const Trial& opts, QJsonObject initial, const lan::Local& local,
                    qint64* opening = nullptr, bool loopback = false) {
    QDir runtime;
    QStringList args;
    if (local.ip.isEmpty() || !runtime_for(opts, runtime, args)) return false;
    const auto executable = runtime.filePath("bin/python3.14");

    setup(t, opts.description());
    t.peer_ = opts.peer;
    t.local_ = local.ip;
    t.prefix_ = local.prefix;
    t.index_ = local.index;
    initial["ip"] = local.ip;
    initial["prefix"] = local.prefix;
    initial["session"] = t.session_;
    const auto prepare = t.prepare_command();
    if (loopback) {
      if (local != loop_local() || opts.role != "moon-loop" || !opts.package.isEmpty() ||
          prepare["video_profile"] != "sunshine-hevc-1") return false;
      // Private test processes only. Keep every socket on the same explicit
      // loopback address and leave the worker's profile/library loader intact.
      args.back() = QString::fromLatin1(R"PY(
import asyncio, ipaddress, os, sys
sys.path[:0] = [os.getcwd(), os.path.abspath('packages')]
import worker
def unicast(ip):
    worker.require(ip == '127.0.0.1')
    return ipaddress.IPv4Address(ip)
worker.unicast = unicast
worker.Interface.accepts = lambda self, ip: self.ip == ip == '127.0.0.1'
ready = worker.Member.video_ready
def note_ready(self, item, now):
    path = self.video_path
    established = path is not None and path.endpoint is not None
    ready(self, item, now)
    if path is not None and self.video_path is path and not established and path.endpoint is not None:
        worker.emit('loop_path_ready', id=self.ticket)
worker.Member.video_ready = note_ready
asyncio.run(worker.main())
)PY");
    }
    if (opening) *opening = size_on_pipe(prepare) + size_on_pipe(initial);
    t.pending_init_ = std::move(initial);
    QProcess* child = t.process_;
    QProcessEnvironment env;
    env.insert("OPENSSL_CONF", runtime.filePath("ssl/openssl.cnf"));
    child->setProcessEnvironment(env);
    child->setWorkingDirectory(runtime.absolutePath());
    child->setStandardErrorFile(QProcess::nullDevice());
    QObject::connect(child, &QProcess::started, &t, [&t, prepare] { t.command(prepare); });
    t.deadline_.start(30000);
    if (!loopback) t.monitor_.start(1500);
    child->start(executable, args);
    return true;
  }

  static lan::Local loop_local() { return {"127.0.0.1", 8, 0}; }

  // A normal Qt invitation rejects 127/8. Substitute only the host's ready
  // boundary in this test. The normal pump, profile, plan and viewer
  // validation handle everything after the loopback endpoint is selected.
  static bool loop_host(CastTransport& t, const Trial& opts, QJsonObject options,
                        std::shared_ptr<CastQueue> queue) {
    if (!queue || opts.peer != loop_local().ip) return false;
    t.source_ = std::move(queue);
    host_reader(t, [&t](QJsonObject item) {
      const auto op = item["op"].toString();
      if (op == "loop_path_ready") {
        if (!t.ready_ || !t.profile_selected_) return t.finish("failed");
        if (t.event_received) t.event_received(std::move(item));
        return;
      }
      if (op != "ready") return t.receive(QJsonDocument(item).toJson(QJsonDocument::Compact));
      const auto invite = item["invite"].toString();
      if (t.ready_ || t.source_->closed() || !t.profile_selected_ || item["session"] != t.session_ ||
          !invite.startsWith("SeriousShot  127.0.0.1  SSC2-127.0.0.1-")) return t.finish("failed");
      t.ready_ = true;
      t.pump_.start(5);
      t.pump();
      if (t.running_ && t.event_received) t.event_received(std::move(item));
    });
    return start(t, opts, std::move(options), loop_local(), nullptr, true);
  }

  static bool loop_join(CastTransport& t, const Trial& opts, const QString& invite) {
    if (opts.peer != loop_local().ip ||
        !invite.startsWith("SeriousShot  127.0.0.1  SSC2-127.0.0.1-")) return false;
    return start(t, opts, {{"op", "join"}, {"version", 2}, {"name", "synthetic"}, {"invite", invite}},
                 loop_local(), nullptr, true);
  }

  // The native toolbar still owns the queue, event handling, approval,
  // ongoing pump and cleanup. Only select a checked runtime at startup.
  static bool select_toolbar(CastTransport& t, const Trial& opts, const lan::Local& local) {
    if (opts.role != "audience" || opts.package.isEmpty() || t.used_ ||
        !QObject::disconnect(&t.pump_, &QTimer::timeout, &t, &CastTransport::pump)) return false;
    QObject::connect(&t.pump_, &QTimer::timeout, &t, [&t, opts, local] {
      if (!t.running_ || !t.source_) return;
      if (!t.preparing_) return t.pump();
      auto initial = t.source_->host_options(t.host_media_);
      if (!initial) return;
      t.preparing_ = false;
      t.pump_.stop();
      if (initial->isEmpty() || initial->value("media").toObject() != opts.description() ||
          !start(t, opts, std::move(*initial), local)) t.finish("failed");
    });
    return true;
  }

  // A sender has to observe exactly what leaves CastQueue, after fences and
  // trimming. Reuse the production frame reader, startup and LAN monitor.
  // Handle ready/plan/ACK in the test, otherwise the production pump could
  // remove records before we can hash them. No peer value is trusted here.
  static void host_reader(CastTransport& t, std::function<void(QJsonObject)> handle) {
    auto* child = t.process_.data();
    QObject::disconnect(child, &QProcess::readyReadStandardOutput, &t, &CastTransport::consume);
    auto read = [&t, child, handle = std::move(handle)] {
      while (t.running_ && child->bytesAvailable()) {
        if (child->bytesAvailable() < 4) return;
        const auto prefix = child->peek(4);
        if (prefix.size() != 4) return t.finish("failed");
        const auto n = qFromBigEndian<quint32>(prefix.constData());
        if (!n || n > 4096) return t.finish("failed");
        if (child->bytesAvailable() < 4 + n) return;
        child->read(4);
        auto raw = child->read(n);
        if (!t.pending_init_.isEmpty()) {
          t.receive(std::move(raw));
          continue;
        }
        auto item = QJsonDocument::fromJson(raw).object();
        if (item["op"] == "ready") t.deadline_.stop();
        handle(item);
      }
    };
    QObject::connect(child, &QProcess::readyReadStandardOutput, &t, read);
  }
};
}  // namespace hdrshot

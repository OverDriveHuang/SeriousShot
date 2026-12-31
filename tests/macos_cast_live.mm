// Opt-in synthetic SSC2 peer of tests/windows_cast_chart.py. Network roles
// use tests/cast/seal.py, with a one-use invitation on a private pipe.
// No capture, microphone, speaker, visible UI, or media files. See --help.
#include "platform/macos/macos_recording_port.mm"
#include "platform/macos/macos_cast_decoder.hpp"
#include "platform/qt/cast_transport.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "macos_cast_audience.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QtEndian>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <sys/stat.h>
#include <thread>

namespace hdrshot {
namespace {
constexpr int fps = 60;
constexpr int sample_ticks = 300;
constexpr int pulse = 1200;

struct NoDisk final : FileStorePort {
  Result<bool, Error> prepare_directory(const std::string&) override {
    return Result<bool, Error>::success(false);
  }
  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    return Result<FileReceipt, Error>::failure(recording_error(ErrorCode::path_not_writable, "no_disk"));
  }
};

struct Identity {
  CVPixelBufferRef convert(CVPixelBufferRef pixel) { return CVPixelBufferRetain(pixel); }
};

bool pipe_fd(int fd) {
  struct stat st{};
  return !fstat(fd, &st) && S_ISFIFO(st.st_mode);
}

CVPixelBufferRef chart(const ResolvedRecording& mode, int index) {
  CVPixelBufferRef pixel{};
  const auto area = mode.selection.local_pixels;
  if (CVPixelBufferCreate(nullptr, area.width, area.height, output_format(mode),
      (__bridge CFDictionaryRef)surface_attributes(mode), &pixel)) return nullptr;
  if (CVPixelBufferLockBaseAddress(pixel, 0)) {
    CFRelease(pixel);
    return nullptr;
  }
  int marker = std::min(index % (fps * 2), fps);
  const int cursor = int(area.width * (.5 - .42 * std::cos(index * 6.283185307179586 / (fps * 2))));
  for (std::size_t plane = 0; plane < 2; ++plane) {
    const auto height = CVPixelBufferGetHeightOfPlane(pixel, plane);
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    auto* base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
    for (std::size_t y = 0; y < height; ++y) {
      auto* row = base + stride * y;
      if (area.width != 320) {
        // Smooth, low-luminance chart. A narrow moving cursor marks time.
        if (y && y != height / 2 && y != height * 9 / 10) {
          std::memcpy(row, row - stride, area.width * (hdr(mode) ? 2 : 1));
          continue;
        }
        for (int x = 0; x < area.width; ++x) {
          const int v = plane ? (y >= height / 2 ? 128 :
              ((x % 2) ? 160 - 64 * x / area.width : 96 + 64 * x / area.width)) :
              y < height / 2 ? 60 + 55 * x / area.width :
              y < height * 9 / 10 ? 20 + 134 * x / area.width :
              (std::abs(x - cursor) * 160 < area.width ? 158 : 45);
          if (hdr(mode)) reinterpret_cast<std::uint16_t*>(row)[x] = static_cast<std::uint16_t>(v << 8);
          else row[x] = static_cast<std::uint8_t>(v);
        }
        continue;
      }
      for (int x = 0; x < 320; ++x) {
        const auto value = plane ? 96 + x / 40 * 8 :
            y < 40 ? ((marker >> (x / 40)) & 1 ? 220 : 32) : 36 + (x + 320 - marker * 4) % 320 / 2;
        if (hdr(mode)) reinterpret_cast<std::uint16_t*>(row)[x] = static_cast<std::uint16_t>(value << 8);
        else row[x] = static_cast<std::uint8_t>(value);
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  CVBufferSetAttachment(pixel, kCVImageBufferColorPrimariesKey, primaries(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferTransferFunctionKey, transfer(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferYCbCrMatrixKey, matrix(mode), kCVAttachmentMode_ShouldPropagate);
  return pixel;
}

}  // namespace
}  // namespace hdrshot

#include "macos_cast_live_trial.hpp"
#include "macos_cast_live_transport.hpp"
#include "macos_cast_live_source.hpp"
#include "macos_cast_live_viewer.hpp"
#include "macos_cast_live_checks.hpp"
#include "macos_cast_moon_loop.hpp"

namespace hdrshot {
namespace {
constexpr auto usage = R"(hdrshot_macos_cast_live check|host|join --av-height 1080|2160 [--color pq|709]
  check is offline. Fixed vectors contain 6s at 60 fps with 600 pulse PCM packets.
  --self-test runs deterministic negative controls without hardware or networking.
  Optionally append --package APP --quiet-first FILE --hold-receipts FILE to check
  both test adapters and candidate selection, with stdin/stdout connected to pipes.
  Append the host trace pair below to this check to validate it without writing a file.
  --dynamic [--seconds 16..180] [--fps 30|60] [--preference smooth|quality]
  Dynamic may use --size 1536x864 instead of --av-height.
  Dynamic check/join [--listener A|B|both] [--slow] (B decoder only).
  Dynamic check --pause adds a >12s pre-roll suspension before the first frame.
  Dynamic check starts a healthy A before B, including a B-only receipt.
  --listener both accepts --still [--retry], --crossing, --late-proof or
  --switch-source (negative control). --still --retry defaults to 20 seconds.
  --still --overload tests 15 fps under a normal 30/60 fps ceiling.
  check --blocks exercises the exact 0s/4s/8s toolbar timeline without UI.
  host/join require --peer IPv4 --package /absolute/candidate.app.
  Only use test invitations, via tests/cast/seal.py. No credentials in argv.
  Fixed join or 16s dynamic dual join:
     --tcp-timeout --quiet-first /absolute/tests/cast/quiet_first.py
  Dynamic join --listener both --seconds 48 --hold-receipts /absolute/tests/cast/hold_receipts.py
  host --dynamic --seconds 48 only, without other adapters:
     --trace-recovery /absolute/tests/cast/recovery_trace.py --trace-output /absolute/new.json
  Choose an unused JSON path in a writable directory outside application bundles.
  Legacy host-paced PEER pq 6 2160 and join-av PEER 2160 accept optional --package.
  Local offline-av pq 6 2160, offline-chart pq 2 [720|1080|2160], encode-paced pq 6 2160,
  encode-av and stalled-av remain available.
  audience PEER --package /absolute/candidate.app uses the offscreen toolbar.
  moon-loop s30|p60 /absolute/fixture-directory [both] uses fixed 4K synthetic HEVC and isolated local workers.
)";

class Live {
 public:
  bool start(const QStringList& args) {
    if (!opts_.parse(args)) return false;
    if (!opts_.local()) {
      if (opts_.role == "join") {
        char line[1100]{};
        if (!std::fgets(line, sizeof(line), stdin) || !std::strchr(line, '\n')) return false;
        ticket_ = QString::fromUtf8(line).trimmed();
        if (!opts_.invitation(ticket_, opts_.peer)) return false;
      }
      local_ = lan::choose(opts_.peer);
      if (local_.ip.isEmpty()) return false;
    }
    QObject::connect(&timer_, &QTimer::timeout, &host_, [this] { @autoreleasepool { tick(); } });
    timer_.setTimerType(Qt::PreciseTimer);
    clock_.start();
    timer_.start(2);
    if (!opts_.sending()) return add_viewer(opts_.listener == "both" ? "A" : opts_.listener);
    if (opts_.role == "audience") {
      if (QApplication::platformName() != "offscreen") return false;
      toolbar_ = std::make_unique<CastHostTestAccess>();
      toolbar_->peer = opts_.peer;
      auto& transport = toolbar_->transport();
      if (!Access::select_toolbar(transport, opts_, local_)) return false;
      QObject::connect(Access::process(transport), &QProcess::finished, &timer_,
          [this](int code, QProcess::ExitStatus status) {
            exit_code_ = status == QProcess::NormalExit ? code : -2;
          });
      toolbar_->end = [this](QString reason) { finish(reason); };
      toolbar_->resume = [this] {
        if (!admitted_) admit();
        else ++source_->allowed;
      };
    }
    source_ = std::make_unique<LiveSource>(opts_);
    if (!source_->preflight(toolbar_.get())) { finish("preflight"); return true; }
    if (toolbar_) toolbar_->start(source_->mode);
    else if (!opts_.local()) {
      host_.event_received = [this](const QJsonObject&) { finish("worker_failure"); };
      Access::host_reader(host_, [this](const QJsonObject& item) { command(item); });
      auto* worker = Access::process(host_);
      QObject::connect(worker, &QProcess::finished, &timer_, [this](int code, QProcess::ExitStatus status) {
        exit_code_ = status == QProcess::NormalExit ? code : -2;
      });
      QObject::connect(worker, &QProcess::bytesWritten, &timer_, [this](qint64 n) { written_ += n; });
      if (!Access::start(host_, opts_, source_->options, local_, &control_bytes_)) return false;
    }
    return true;
  }

 private:
  bool add_viewer(const QString& listener, bool switched = true) {
    auto who = std::make_unique<Viewer>(opts_, listener);
    if (opts_.local()) {
      const auto plan = source_->queue->video_plan();
      if (!plan.suspended && !who->admission.request(plan, sent_.last, switched)) return false;
      who->expect_timeout = listener == "B" && opts_.retry && !expired_;
      audience_.append(QJsonArray{listener, "approved", qint64(plan.generation), qint64(plan.admission_revision),
                                  sent_.last});
      who->local(sent_.state);
    } else if (!who->join(ticket_, local_)) return false;
    viewers_.push_back(std::move(who));
    return true;
  }

  void admit() {
    admitted_ = true;
    admission_at_ = clock_.elapsed();
  }

  void request(const QJsonObject& item) {
    control_bytes_ += Access::size_on_pipe(item);
    Access::send(host_, item);
  }

  void command(const QJsonObject& item) {
    if (done_) return;
    const auto op = item["op"].toString();
    if (op == "end") {
      if (!closing_ || item["reason"] != "stopped") return finish("host_end");
      return finish({});
    }
    if (op == "ready") {
      const auto invite = item["invite"].toString();
      if (ready_ || item["session"] != Access::binding(host_) || !opts_.invitation(invite, local_.ip))
        return finish("ready");
      ready_ = true;
      // Private stdout is connected to seal.py only. No invitation in a
      // QProcess argument, receipt, diagnostic or local file.
      std::puts(invite.toLatin1().constData());
      std::fflush(stdout);
      return;
    }
    if (!ready_) return finish("not_ready");
    if (op == "video_plan" || op == "audio_ack" || op == "sealed") {
      if (item["session"] != Access::binding(host_)) return finish("session");
      if (closing_) return;
      if (op == "video_plan") apply(item);
      else Access::ack(*source_->queue, item);
      return;
    }
    const auto id = item["id"].toString();
    static const QRegularExpression key("^[0-9a-f]{32}$");
    if (!key.match(id).hasMatch()) return finish("bad_ticket");
    if (op == "request") {
      const auto protocol = item["protocol"].toString();
      if (closing_ || ids_.contains(id) || item["name"] != "synthetic" || item["ip"] != opts_.peer ||
          ids_.size() >= (opts_.dynamic ? 2 : 1) || (protocol != "tcp" && protocol != "quic")) {
        request({{"op", "deny"}, {"id", id}});
        return finish("unexpected_guest");
      }
      ids_.append(id);
      protocols_.append(protocol);
    } else {
      const auto old = state_.value(id);
      if (old.isEmpty()) return finish("unknown_guest");
      const bool pending = old == "request" || old == "pending";
      const bool active = old == "joined" || old == "resumed";
      if (op == "joined" && pending) {
        if (!admitted_) admit();
      } else if (!((op == "deferred" && pending) || (op == "pending" && old == "deferred") ||
                   (op == "paused" && active) || (op == "resumed" && (active || old == "paused")) ||
                   (op == "left" && closing_ && (active || old == "paused"))))
        return finish("guest_transition");
    }
    state_[id] = op;
    audience_.append(QJsonArray{ids_.indexOf(id) + 1, op});
    if (op == "request" || op == "pending")
      request({{"op", "allow"}, {"id", id}});
  }

  void apply(const QJsonObject& plan) {
    const auto previous = source_->queue->video_plan();
    if (!Access::change(*source_->queue, plan, Access::profile(host_))) return finish("video_plan");
    const auto next = source_->queue->video_plan();
    if (next.revision <= previous.revision) return;
    // Preserve the actual controller request. Queue-local reference recovery
    // can set request_idr independently of the controller.
    plans_.append(QJsonArray{qint64(next.revision), qint64(next.generation), qint64(next.target_bps), next.fps,
                             plan["request_idr"], plan["suspended"], plan["probe"], audience_.size()});
    if (next.generation != previous.generation) {
      markers_.clear();
      last_marker_ = 0;
      auto s = sent_.state;
      s.generation = next.generation;
      s.suspended = next.suspended;
      if (!sent_.change(next.suspended ? "paused" : "resumed", s)) return finish("source_generation");
      for (auto& viewer : viewers_) {
        viewer->admission = {};
        if (!next.suspended && !viewer->admission.request(next, sent_.last, true))
          return finish("invalid_admission");
      }
    }
    if (next.admission_revision) markers_.insert(next.admission_revision);
  }

  void local_plan(bool suspend = false, bool late = false) {
    auto value = source_->options["plan"].toObject();
    const auto prior = source_->queue->video_plan();
    value["revision"] = qint64(prior.revision + 1);
    const bool switched = !late || opts_.switch_source;
    value["generation"] = qint64(prior.generation + int(switched));
    if (opts_.overload) value["fps"] = 15;
    if (suspend) {
      value["suspended"] = true;
      value["request_idr"] = false;
      value["fps"] = value["target_bps"] = value["peak_bps"] = 0;
    }
    if (late && (!value["request_idr"].toBool() || viewers_.empty() ||
                 viewers_.front()->admission.start < 0)) return finish("missing_idr_request");
    apply(value);
    if (late && !done_ && !add_viewer("B", switched)) finish("late_join");
  }

  void relay_state(const QString& op) {
    const auto& state = sent_.state;
    for (const auto& view : viewers_) {
      const auto generation = view->track.state.generation + int(op != "audio");
      QJsonObject event{{"op", op}, {"generation", qint64(generation)}};
      if (op != "paused") {
        event["revision"] = qint64(state.audio_revision);
        event["enabled"] = state.audio;
        event["pts"] = state.audio_pts_us;
      }
      view->inject(event);
    }
  }

  void controls() {
    auto& queue = *source_->queue;
    if (!sent_.state.generation) sent_.state.generation = queue.video_plan().generation;
    for (auto item : Access::controls(queue)) {
      const auto op = item["op"].toString();
      if (op == "audio_state") {
        auto state = sent_.state;
        state.audio_revision = quint64(item["revision"].toInteger());
        state.audio = item["enabled"].toBool();
        state.audio_pts_us = item["pts"].toInteger();
        if (!sent_.change("audio", state)) return finish("source_mix");
        if (opts_.local()) {
          item["op"] = "audio_ack";
          Access::ack(queue, item);
          relay_state("audio");
        }
      } else if (op == "revoke" && opts_.local()) {
        item["op"] = "sealed";
        Access::ack(queue, item);
      } else if (op == "video_applied") {
        applied_.append(item);
        const auto current = queue.video_plan();
        for (const auto& v : viewers_) {
          if (v->name == "B" && opts_.delayed && missed_idr_ < 0) held_ = item;
          else v->admission.confirm(item, current);
        }
        if (item["status"] == "suspended") suspension_ack_ = true;
      }
      if (!opts_.local()) {
        item["session"] = Access::binding(host_);
        request(item);
      }
    }
    if (!Access::safe(queue)) finish("source_closed");
  }

  void offline_media(const SourceRecord& packet) {
    if (opts_.blocks) {
      const auto raw = QByteArrayView(packet.wire);
      const auto add = [&](auto& track) {
        track.add(packet.wire.front(), raw.first(9), raw.sliced(ssc2_header));
      };
      if (packet.pts < 6'000'000) add(removed_);
      if (packet.pts >= 4'000'000) add(continued_);
    }
    for (auto& v : viewers_) {
      auto& proof = v->admission;
      if (v->ended) continue;
      if (v->name == "B" && opts_.delayed && missed_idr_ < 0 && packet.wire.front() == 'I' &&
          packet.evidence >= qint64(proof.revision)) {
        missed_idr_ = packet.pts;
        audience_.append(QJsonArray{"B", "before_proof", missed_idr_});
        if (!held_.isEmpty()) {
          proof.confirm(held_, source_->queue->video_plan());
          held_ = {};
        }
        continue;  // Never replay the key which arrived before the proof.
      }
      const bool first = proof.start < 0;
      if (!proof.allows(packet)) {
        if (v->name == "A") return finish("primary_gap");
        if (packet.audio() && proof.start >= 0 && packet.pts >= proof.start && packet.evidence < proof.start) {
          v->filtered_frames += (packet.wire.size() - ssc2_header) / 4;
          audience_.append(QJsonArray{"B", "old_floor", packet.pts, packet.evidence, proof.start});
        } else if (opts_.still && packet.wire.front() == 'I' && packet.evidence < qint64(proof.revision)) {
          if (still_at_ >= 0 && packet.pts < still_at_ + 500000) return finish("fast_static_refresh");
          still_at_ = packet.pts;
          ++still_keys_;
          audience_.append(QJsonArray{"B", "old_surface", packet.pts, packet.evidence});
        }
        continue;
      }
      if (first) audience_.append(QJsonArray{v->name, "start", packet.pts, packet.evidence, proof.minimum});
      auto data = packet.wire;
      qToBigEndian(v->track.state.generation, data.data() + 9);
      Access::inject(v->transport, std::move(data));
    }
    if (!opts_.blocks && viewers_.size() == 1 && opts_.listener != "A" && packet.pts >= late_join_us)
      local_plan(false, true);
    if (opts_.still && !adjusted_ && packet.pts >= 4'000'000) {
      // A real hot adjustment must keep the pending image boundary.
      const auto prior = source_->queue->video_plan();
      auto value = source_->options["plan"].toObject();
      value["revision"] = qint64(prior.revision + 1);
      value["generation"] = qint64(prior.generation);
      value["request_idr"] = false;
      value["fps"] = prior.fps;
      value["target_bps"] = value["peak_bps"] = qint64(prior.target_bps - 1000);
      apply(value);
      if (source_->queue->video_plan().admission_revision != prior.admission_revision)
        return finish("lost_admission");
      adjusted_ = true;
    }
  }

  bool pump() {
    auto& q = *source_->queue;
    controls();
    if (done_) return false;
    int batch = 0;
    while (!done_ && (opts_.local() || Access::process(host_)->bytesToWrite() < 1024 * 1024)) {
      const auto local = q.take_local();
      if (local.isEmpty()) break;
      SourceRecord packet;
      if (!packet.parse(local)) return finish("missing_evidence"), false;
      if (!admitted_ || !started_ || (!sent_.video && (packet.wire.front() != 'I' || packet.pts != 0)))
        return finish("early_media"), false;
      if (!packet.audio()) {
        if (!markers_.contains(quint64(packet.evidence)) || packet.evidence < last_marker_ ||
            (packet.evidence > last_marker_ && packet.wire.front() != 'I' && !q.video_plan().moonlight)) return finish("video_evidence"), false;
        last_marker_ = packet.evidence;
        ++batch;
      }
      if (!sent_.add(opts_, packet.wire)) return finish("source_packet"), false;
      if (packet.audio() && source_->trace)
        source_->trace->count(sent_.sound, (packet.wire.size() - ssc2_header) / 4, 4);
      media_bytes_ += 4 + local.size();
      if (opts_.local()) offline_media(packet);
      else Access::write(host_, local);
    }
    max_batch_ = std::max(max_batch_, batch);
    return !done_;
  }

  void tick() {
    const auto now = clock_.elapsed();
    if (done_) return collect();
    if (now > (opts_.seconds + (opts_.local() ? 55 : 230)) * 1000LL) return finish("trial_timeout");
    if (source_ && source_->failed) return finish("capture_failure");
    for (const auto& v : viewers_) if (!v->error.isEmpty()) return finish(v->error);
    if (opts_.retry && viewers_.size() == 2 && viewers_.back()->expect_timeout && viewers_.back()->ended) {
      expired_ = std::move(viewers_.back());
      viewers_.pop_back();
      expired_->retire();
      audience_.append(QJsonArray{"B", "expired", expired_->expired_ms, expired_->track.video,
                                  expired_->track.audio, expired_->trace.size()});
      local_plan(false, true);
      if (done_) return;
      if (viewers_.back()->admission.revision <= expired_->admission.revision)
        return finish("reused_approval");
    }
    if (!opts_.sending()) {
      if (opts_.listener == "both" && viewers_.size() == 1 &&
          std::max(viewers_[0]->track.last, viewers_[0]->track.sound) >= late_join_us &&
          !add_viewer("B")) return finish("late_join");
      if (std::ranges::all_of(viewers_, [](const auto& v) { return v->ended; })) finish({});
      return;
    }
    if (toolbar_) {
      if (source_->block > blocks_) {
        ++blocks_;
        QTimer::singleShot(350, &host_, [this] { if (!done_) toolbar_->next_block(); });
      }
    } else {
      if (opts_.blocks && source_->block > blocks_) {
        ++blocks_;
        if (blocks_ < 3) QTimer::singleShot(350, &host_, [this, n=blocks_] {
          if (done_) return;
          if (sent_.video != n * 120 || sent_.audio != n * 200) return finish("block_gap");
          if (n == 1) local_plan(false, true);
          else {
            auto& removed = *viewers_.front();
            removed.inject({{"op", "end"}, {"reason", "removed"}});
            removed.retire();
            audience_.append(QJsonArray{"A", "removed", sent_.last});
          }
          ++source_->allowed;
        });
      }
      if (opts_.local() && !ready_) {
        // A deliberately cold ready must not start the 2s grant timer early.
        if (!opts_.dynamic && now < 2100) return;
        ready_ = true;
        if (!pump()) return;
        local_plan(opts_.paused);
        if (!add_viewer("A")) return finish("local_join");
        admit();
      }
      if (!opts_.local() && initialized_ < 0 && Access::initialized(host_)) initialized_ = now;
      if (closing_) {
        if (now - closing_at_ > 3000) finish("host_exit_timeout");
        return;
      }
      if (!ready_) return;
      if (drained_at_ >= 0) {
        if (now - drained_at_ < 750) return;
        if (!Access::sealed(*source_->queue)) return finish("unconfirmed_mix");
        // Compare actual OS pipe writes, including prepare and every control,
        // before the stop packet. Control bytes cannot hide omitted media.
        drained_bytes_ = written_;
        if (!opts_.local() && (Access::process(host_)->bytesToWrite() ||
            drained_bytes_ != media_bytes_ + control_bytes_)) return finish("incomplete_write");
        closing_ = true;
        closing_at_ = now;
        source_->stop();
        if (opts_.local()) {
          for (auto& v : viewers_) if (!v->ended) v->inject({{"op", "end"}, {"reason", "stopped"}});
          finish({});
        } else Access::send(host_, {{"op", "stop"}});
        return;
      }
      const bool complete = source_->done;
      if (!pump()) return;
      if (complete && (opts_.local() || !Access::process(host_)->bytesToWrite())) {
        drained_at_ = now;
        return;
      }
    }
    if (!admitted_ || started_) return;
    auto plan = source_->queue->video_plan();
    if (plan.generation < 2 || plan.revision < 2) return;
    if (plan.suspended) {
      if (plan.probe) return finish("early_probe");
      if (paused_revision_ != plan.revision) {
        source_->queue->video_applied({plan.revision, plan.generation, 0, 0, 0, -1, CastVideoStatus::suspended});
        paused_revision_ = plan.revision;
      }
      if (opts_.paused && now - admission_at_ >= 12500 && suspension_ack_) {
        local_plan();
        relay_state("resumed");
      }
      return;
    }
    sent_.elapsed.start();
    if (!source_->begin()) return finish("source_start");
    started_ = true;
  }

  void finish(const QString& reason) {
    if (std::exchange(done_, true)) return;
    error_ = reason;
    if (toolbar_) {
      toolbar_->poll.stop();
      toolbar_->host.shutdown();
    }
    if (source_) source_->stop();
    host_.stop();
    for (auto& v : viewers_) v->retire();
  }

  void collect() {
    if (cast_busy() || (expired_ && !expired_->released.load()) ||
        std::ranges::any_of(viewers_, [](const auto& v) { return !v->released.load(); }))
      return;
    timer_.stop();
    QJsonObject receipt;
    const auto check = [&](bool ok, QString code) { if (!ok && error_.isEmpty()) error_ = code; };
    if (toolbar_) {
      const auto& tap = *source_->tap;
      check(tap.video_count == 360 && tap.audio_count == 600 && blocks_ == 3, "toolbar_total");
      check(exit_code_ == 0, "toolbar_worker_exit");
      receipt = {{"role", "audience"}, {"protocol", toolbar_->protocol}, {"blocks", blocks_},
                 {"worker_exit", exit_code_},
                 {"video", tap.video_count}, {"audio", tap.audio_count},
                 {"removed", toolbar_->first.receipt()}, {"continued", toolbar_->second.receipt()}};
    } else {
      if (source_) {
        check(!source_->failed && source_->queue->closed() &&
              (opts_.media.color == "p3" || source_->marked(2)), "gate_release");
        check(sent_.complete(opts_) && sent_.first == 0 && !applied_.isEmpty(), "source_totals");
        check(sent_.uninterrupted(opts_), "source_audio_gap");
        if (opts_.local() && opts_.listener != "A") {
          check(viewers_.size() == 2 && viewers_.back()->admission.start >= late_join_us,
                "unproven_late_key");
          if (opts_.delayed) check(missed_idr_ >= late_join_us &&
              viewers_.back()->admission.start > missed_idr_, "replayed_early_idr");
          if (opts_.still) check(source_->late_samples == 1 && adjusted_ && still_keys_ >= (opts_.retry ? 23 : 1),
                                 "missing_static_refresh");
          if (opts_.retry) check(expired_ && expired_->expired_ms >= 11990 &&
              !expired_->track.video && !expired_->track.audio && !expired_->stats.decoded &&
              !expired_->stats.played_frames, "retry_not_isolated");
        }
        if (!opts_.local()) check(exit_code_ == 0, "host_worker_exit");
        if (!opts_.local()) {
          check(!protocols_.isEmpty() && std::ranges::all_of(state_, [](const QString& s) { return s == "left"; }),
                "guest_exit");
        }
        if (!opts_.dynamic) receipt = sent_.fixed();
        if (opts_.blocks) {
          check(blocks_ == 3, "missing_block");
          receipt["blocks"] = blocks_;
          receipt["removed"] = removed_.receipt();
          receipt["continued"] = continued_.receipt();
        }
        receipt["media"] = opts_.description();
        receipt["ssc2"] = sent_.report(opts_.dynamic);
        if (!opts_.local()) receipt["worker_exit"] = exit_code_;
        if (source_->trace) receipt["input"] = source_->trace->report();
        receipt["source_inputs"] = source_->submitted;
        receipt["source_skipped"] = source_->skipped;
        receipt["capture_worker"] = true;
        receipt["generate_ms"] = source_->generate_ns / 1e6;
        if (!opts_.dynamic) receipt["encode_ms"] = source_->encode_ns / 1e6;
        receipt["reference_bps"] = source_->options["reference_bps"];
        receipt["floor_bps"] = source_->options["floor_bps"];
        if (source_->gate.isOpen()) receipt["gate_closed"] = source_->marked(2);
        receipt["max_video_batch"] = max_batch_;
        receipt["applied"] = applied_;
        receipt["plans"] = plans_;
        receipt["audience"] = audience_;
        receipt["protocols"] = protocols_;
        receipt["protocol"] = protocols_.isEmpty() ? QJsonValue("offline") : protocols_.first();
        if (!opts_.local()) {
          receipt["initialized_ms"] = initialized_;
          receipt["expected_pipe_bytes"] = media_bytes_ + control_bytes_;
          receipt["written_pipe_bytes"] = drained_bytes_;
        }
        if (opts_.no_decode) {
          receipt["stalled"] = opts_.stalled;
          receipt["queued_video"] = sent_.video;
          receipt["queued_audio"] = sent_.audio;
        }
      }
      if (!viewers_.empty()) {
        QJsonObject report;
        check(viewers_.size() == (opts_.listener == "both" || (opts_.local() && opts_.listener == "B")
                                  ? 2u : 1u), "viewer_count");
        for (auto& v : viewers_) {
          check(v->verify(), "viewer_checks");
          if (opts_.local() && opts_.listener == "B" && v->name == "A") continue;
          auto result = v->report();
          if (opts_.blocks) {
            const auto expected = (v->name == "A" ? removed_ : continued_).receipt();
            for (auto key : {"video_sha256", "audio_sha256"})
              check(result.value(key) == expected.value(key), "block_hash");
          }
          if (opts_.listener == "both") report[v->name] = result;
          else report = std::move(result);
        }
        if (opts_.local()) {
          report["sender"] = receipt;
          if (opts_.no_decode)
            for (auto key : {"stalled", "queued_video", "queued_audio", "max_video_batch", "capture_worker",
                             "generate_ms", "encode_ms", "source_inputs"}) report[key] = receipt[key];
        }
        receipt = std::move(report);
      }
    }
    if (!error_.isEmpty()) receipt["error"] = error_;
    auto encoded = QJsonDocument(receipt).toJson(QJsonDocument::Compact);
    if (encoded.size() >= 256 * 1024) {
      error_ = "receipt_size";
      encoded = R"({"error":"receipt_size"})";
    }
    std::puts(encoded.constData());
    std::fflush(stdout);
    QCoreApplication::exit(error_.isEmpty() ? 0 : 1);
  }

  Trial opts_;
  std::unique_ptr<CastHostTestAccess> toolbar_;
  std::unique_ptr<LiveSource> source_;
  CastTransport host_;
  QString ticket_, error_;
  QStringList ids_;
  QHash<QString, QString> state_;
  lan::Local local_;
  QTimer timer_;
  QElapsedTimer clock_;
  QJsonArray protocols_, plans_, applied_, audience_;
  TimelineReceipt sent_;
  CastHostTestAccess::Track removed_, continued_;
  std::vector<std::unique_ptr<Viewer>> viewers_;
  int exit_code_{-1}, blocks_{}, max_batch_{};
  std::unique_ptr<Viewer> expired_;
  QJsonObject held_;
  QSet<quint64> markers_;
  qint64 last_marker_{}, missed_idr_{-1}, still_at_{-1};
  int still_keys_{};
  bool admitted_{}, started_{}, ready_{}, adjusted_{}, suspension_ack_{}, closing_{}, done_{};
  qint64 initialized_{-1}, admission_at_{}, drained_at_{-1}, closing_at_{}, media_bytes_{}, written_{};
  qint64 control_bytes_{}, drained_bytes_{};
  quint64 paused_revision_{};
};
}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  @autoreleasepool {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
      std::puts(hdrshot::usage);
      return 0;
    }
    const bool audience = argc >= 2 && std::string_view(argv[1]) == "audience";
    QStringList original;
    int bootstrap_argc = 1;
    char* bootstrap_argv[]{argv[0], nullptr};
    std::unique_ptr<QCoreApplication> app;
    if (audience) {
      // Do not let user Qt flags, environment plugins or platform settings
      // replace the mandatory offscreen bootstrap. Parse the original argv
      // separately, including the absolute candidate path.
      for (int i = 0; i < argc; ++i) original.append(QString::fromLocal8Bit(argv[i]));
      if (!hdrshot::Trial{}.parse(original) || !qputenv("QT_QPA_PLATFORM", "offscreen")) return 2;
      qunsetenv("QT_QPA_PLATFORM_PLUGIN_PATH");
      qunsetenv("QT_PLUGIN_PATH");
      qunsetenv("QT_QPA_PLATFORMTHEME");
      qunsetenv("QT_QPA_GENERIC_PLUGINS");
      qunsetenv("QT_STYLE_OVERRIDE");
      app = std::make_unique<QApplication>(bootstrap_argc, bootstrap_argv);
      if (QApplication::platformName() != "offscreen") return 2;
      QApplication::setQuitOnLastWindowClosed(false);
    } else app = std::make_unique<QCoreApplication>(argc, argv);
    if (argc >= 2 && std::string_view(argv[1]) == "--self-test") return hdrshot::check_controls(app->arguments());
    if (argc >= 2 && std::string_view(argv[1]) == "moon-loop")
      return hdrshot::run_moon_loop(*app);
    hdrshot::QtUiLanguageRuntime language;
    if (audience && !language.initialize(*app, hdrshot::UiLanguage::simplified_chinese,
          [] { return hdrshot::UiLanguage::simplified_chinese; })) return 2;
    hdrshot::Live live;
    if (!live.start(audience ? original : app->arguments())) {
      std::fputs("Invalid synthetic trial or runtime. See --help.\n", stderr);
      return 2;
    }
    return app->exec();
  }
}

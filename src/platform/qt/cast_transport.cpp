#include "platform/qt/cast_transport.hpp"
#include "platform/qt/cast_trace_session.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QUuid>
#include <QtEndian>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <ranges>
#include <utility>

namespace hdrshot {
namespace {
using namespace std::chrono_literals;
constexpr qsizetype max_frame = 16 * 1024 * 1024;
constexpr qsizetype header = cast_media_header_bytes;
constexpr qsizetype max_control = 4096;
constexpr int binding_timeout_ms = 12000;
constexpr std::size_t max_previous_plans = 32;
constexpr qint64 max_number = 9007199254740991LL;
constexpr auto video_profile = "sunshine-hevc-1";
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
constexpr bool moonlight_enabled = true;
#else
constexpr bool moonlight_enabled = false;
#endif
int active_processes = 0;

// JSON numbers must survive an exact round trip through both runtimes.
qint64 number(const QJsonValue& value) {
  const auto n = value.toInteger(-1);
  return n >= 0 && n <= max_number ? n : -1;
}
bool profile_matches(const QJsonObject& message, bool expected) {
  return expected ? message["video_profile"] == video_profile : !message.contains("video_profile");
}
bool same_video_settings(const CastVideoPlan& first, const CastVideoPlan& second) {
  return first.target_bps == second.target_bps && first.peak_bps == second.peak_bps && first.fps == second.fps;
}
bool valid_size(int width, int height) {
  return width >= 2 && width <= 16384 && height >= 2 && height <= 16384 && !((width | height) & 1);
}
bool valid_format(const CastMedia& m) {
  return m.chroma == 420 && ((m.bits == 8 && m.color == "709") || (m.bits == 10 && m.color == "pq")) &&
      valid_size(m.size.width(), m.size.height());
}
QJsonObject describe(const CastMedia& m) {
  return {{"width", m.size.width()}, {"height", m.size.height()}, {"bits", m.bits},
          {"chroma", m.chroma}, {"color", m.color}, {"audio", m.audio}};
}
struct Invitation {
  QString text, ip;
  QJsonObject media;
  bool dynamic{};
};
Invitation parse(const QString& text) {
  if (text.size() > 1024) return {};
  const auto words = text.simplified().split(' ');
  if (words.size() != 1 && (words.size() != 3 || words.first() != "SeriousShot")) return {};
  static const QRegularExpression key(
      R"(^SSC([12])-([0-9.]{7,15})-(0|[1-9][0-9]{3,4})-(0|[1-9][0-9]{3,4})-([1-9][0-9]{0,4})x([1-9][0-9]{0,4})-(8|10)-(420|444)-(pq|p3|709)-([01])-[0-9a-f]{32}-[0-9a-f]{64}-[0-9a-f]{64}$)");
  const auto match = key.match(words.last());
  if (!match.hasMatch()) return {};
  const bool dynamic = match.captured(1) == "2";
  const auto ip = match.captured(2);
  const QHostAddress address(ip);
  if (address.toString() != ip || !lan::unicast(address) || (words.size() == 3 && words[1] != ip)) return {};
  const int tcp = match.captured(3).toInt(), udp = match.captured(4).toInt();
  const auto port = [](int n) { return !n || (n >= 1024 && n <= 65535); };
  const CastMedia media{{match.captured(5).toInt(), match.captured(6).toInt()}, match.captured(7).toInt(),
                        match.captured(8).toInt(), match.captured(9), match.captured(10) == "1"};
  if (!port(tcp) || !port(udp) || (!tcp && !udp) || media.size.width() > 16384 ||
      media.size.height() > 16384 || (media.color == "pq" && media.bits != 10) ||
      (dynamic && (!media.audio || !valid_format(media)))) return {};
  return {QStringLiteral("SeriousShot  %1  %2").arg(ip, words.last()), ip, describe(media), dynamic};
}

QJsonObject describe(const CastVideoPlan& plan) {
  return {{"revision", qint64(plan.revision)}, {"generation", qint64(plan.generation)},
          {"target_bps", qint64(plan.target_bps)}, {"peak_bps", qint64(plan.peak_bps)},
          {"fps", plan.fps}, {"suspended", plan.suspended}, {"request_idr", plan.request_idr},
          {"rebuild", plan.rebuild}, {"probe", plan.probe}};
}
QString status_name(CastVideoStatus status) {
  switch (status) {
    case CastVideoStatus::applied: return QStringLiteral("applied");
    case CastVideoStatus::suspended: return QStringLiteral("suspended");
    case CastVideoStatus::configuration_failed: return QStringLiteral("configuration_failed");
    case CastVideoStatus::encoder_failed: return QStringLiteral("encoder_failed");
    case CastVideoStatus::dropped: return QStringLiteral("dropped");
  }
  return QStringLiteral("encoder_failed");
}

// Check the actual access unit before satisfying a refresh. Both platforms
// emit Annex B, with either three or four bytes per start code.
bool valid_annex_b(std::span<const std::uint8_t> bytes, bool key) {
  const auto start = [&](std::size_t i) -> std::size_t {
    if (i + 3 > bytes.size() || bytes[i] || bytes[i+1]) return 0;
    if (bytes[i+2] == 1) return 3;
    return !bytes[i+2] && i + 4 <= bytes.size() && bytes[i+3] == 1 ? 4 : 0;
  };
  std::size_t offset = 0;
  unsigned parameters = 0;
  bool picture = false;
  while (offset < bytes.size()) {
    const auto prefix = start(offset);
    if (!prefix) return false;
    offset += prefix;
    if (offset + 3 > bytes.size() || (bytes[offset] & 128) || !(bytes[offset+1] & 7)) return false;
    const auto type = (bytes[offset] >> 1) & 63;
    if (type >= 32 && type <= 34) parameters |= 1u << (type - 32);
    if (type < 32) {
      const bool idr = type == 19 || type == 20;
      if (idr != key || (idr && parameters != 7)) return false;
      picture = true;
    }
    offset += 2;
    const auto payload = offset;
    while (offset < bytes.size() && !start(offset)) ++offset;
    if (offset == payload) return false;
  }
  return picture;
}

QByteArray packet(char kind, qint64 pts, quint64 generation, quint64 revision, const void* data,
                  std::size_t n) {
  QByteArray result(header + qsizetype(n), Qt::Uninitialized);
  result[0] = kind;
  qToBigEndian<qint64>(pts, result.data() + 1);
  qToBigEndian<quint64>(generation, result.data() + 9);
  qToBigEndian<quint64>(revision, result.data() + 17);
  std::memcpy(result.data() + header, data, n);
  return result;
}
qint64 timestamp(const QByteArray& data) { return qFromBigEndian<qint64>(data.constData() + 1); }
bool is_audio(const QByteArray& data) { return data.front() == 'A'; }
}  // namespace

bool cast_busy() { return active_processes != 0; }

std::pair<QString, QString> parse_cast_invitation(const QString& text) {
  const auto invite = parse(text);
  return {invite.text, invite.ip};
}

// Only the parent writes. A child which observes 2 must latch it forever.
// Keep the file and mapping alive until the worker has actually exited.
struct CastQueue::Gate {
  QTemporaryDir directory;
  QFile file;
  uchar* byte{};
  QString path;
  Gate() {
    if (directory.isValid()) {
      path = directory.filePath(QStringLiteral("gate"));
      file.setFileName(path);
      if (file.open(QIODevice::NewOnly | QIODevice::ReadWrite, QFileDevice::ReadOwner | QFileDevice::WriteOwner)
          && file.resize(1)) byte = file.map(0, 1);
      if (byte) set(0);
    }
    file.moveToThread(nullptr);
  }
  ~Gate() {
    file.moveToThread(QThread::currentThread());
    if (byte) file.unmap(byte);
  }
  void set(uchar value) noexcept {
    static_assert(std::atomic_ref<uchar>::is_always_lock_free);
    std::atomic_ref<uchar>(*byte).store(value, std::memory_order_release);
  }
};

void CastQueue::prepare_gate() {
  auto gate = std::shared_ptr<Gate>(new Gate, [](Gate* p) {
    QThreadPool::globalInstance()->start([p] { delete p; });
  });
  std::scoped_lock guard(lock_);
  if (!closed_ && !gate_ready_ && gate->byte) gate_ = std::move(gate);
  gate_ready_ = true;
}

std::optional<QJsonObject> CastQueue::host_options(const CastMedia& media) {
  std::scoped_lock guard(lock_);
  if (!gate_ready_ && !closed_) return std::nullopt;
  if (closed_ || !gate_ || !first_key_ || size_ != media.size || !valid_format(media)) return QJsonObject{};
  auto description = describe(media);
  description["audio"] = true;  // Fixed capability, never the host's current source selection.
  return QJsonObject{{"op", "host"}, {"version", 2}, {"gate", gate_->path}, {"media", description},
                     {"preference", preference_ == CastPreference::smooth ? "smooth" : "quality"},
                     {"ceiling_fps", ceiling_fps_}, {"reference_bps", qint64(reference_bps_)},
                     {"floor_bps", qint64(floor_bps_)}, {"plan", describe(plan_)}};
}

bool CastQueue::configure_video(int w, int h, CastPreference preference, CastFrameRate fps) {
  if (!valid_size(w, h) || !valid_cast_preference(preference) || !valid_cast_frame_rate(fps)) return false;
  const auto area = qint64(w) * h;
  // Quantize the individual hardware budgets, never the measured byte counts.
  // Keep the square exact before division, including at whole-kilobit boundaries.
  const auto base_kbps = std::clamp(quint32(std::sqrt(double(area * 4000 * 4000) / 2073600)), 1000u, 8000u);
  std::scoped_lock guard(lock_);
  if (closed_ || plan_.revision) return false;
  size_ = {w, h};
  preference_ = preference;
  ceiling_fps_ = int(fps);
  reference_bps_ = base_kbps * (preference == CastPreference::quality ? 2000u : 1000u);
  floor_bps_ = std::max({500u, base_kbps / 4u, std::min(2500u, quint32(area * 2500 / 8294400))}) * 1000u;
  plan_ = {1, reference_bps_, reference_bps_, ceiling_fps_, false, true, 1};
  counters_.start = counters_.last_report = Clock::now();
  trace_plan(false);
  return true;
}

void CastQueue::trace_plan(bool changed) const noexcept {
  if (!trace_) return;
  trace_->batch({{CastMetric::width, std::uint64_t(size_.width()), CastOp::last},
                 {CastMetric::height, std::uint64_t(size_.height()), CastOp::last},
                 {CastMetric::plan_fps, std::uint64_t(plan_.fps), CastOp::last},
                 {CastMetric::target_bps, plan_.target_bps, CastOp::last},
                 {CastMetric::revision, plan_.revision, CastOp::last},
                 {CastMetric::generation, plan_.generation, CastOp::last},
                 {CastMetric::suspended, plan_.suspended, CastOp::last},
                 {CastMetric::probing, plan_.probe, CastOp::last},
                 {CastMetric::rebuild, plan_.rebuild, CastOp::last},
                 {CastMetric::queue_depth, video_depth_, CastOp::last},
                 {CastMetric::plan_changes, changed}});
}

CastVideoPlan CastQueue::video_plan() const {
  std::scoped_lock guard(lock_);
  return plan_;
}

bool CastQueue::change_plan(const QJsonObject& message, bool moonlight) {
  const auto revision = number(message["revision"]), generation = number(message["generation"]);
  const auto target = number(message["target_bps"]), peak = number(message["peak_bps"]);
  const auto fps = number(message["fps"]);
  const auto marker = number(message["admission_revision"]);
  if (moonlight ? marker < 0 : message.contains("admission_revision")) return false;
  for (auto field : {"suspended", "request_idr", "probe", "rebuild"})
    if (!message[field].isBool()) return false;
  if (revision < 1 || generation < 1) return false;
  const bool suspended = message["suspended"].toBool(), requested = message["request_idr"].toBool();
  const bool probe = message["probe"].toBool(), rebuild = message["rebuild"].toBool();
  std::scoped_lock guard(lock_);
  if (closed_ || !plan_.revision || (plan_.moonlight && !moonlight)) return false;
  if (quint64(revision) <= plan_.revision) return true;  // Never roll back an accepted plan.
  const bool changed = quint64(generation) > plan_.generation;
  if (quint64(generation) < plan_.generation || (probe && !suspended) ||
      (!changed && (rebuild || suspended != plan_.suspended || probe != plan_.probe))) return false;
  if (moonlight) {
    if (requested && !changed) return false;
    const auto expected = suspended ? 0 : revision;
    if (marker != expected && (suspended || changed || marker != qint64(plan_.admission_revision))) return false;
  }
  if (suspended && !probe) {
    if (target || peak || fps || rebuild || requested) return false;
  } else if (target < floor_bps_ || target > reference_bps_ || peak < target || peak > 2 * reference_bps_ ||
             target % 1000 || peak % 1000 || (fps != 15 && fps != 30 && fps != 60) ||
             fps > ceiling_fps_ || (changed && !requested)) return false;
  if (changed) {
    queue_.clear();
    evict_video(video_depth_);
    bytes_ = 0;
    key_taken_ = false;
    need_key_ = true;
    first_video_pts_ = -1;
    previous_plans_.clear();
    accepted_revision_ = capture_revision_ = 0;
  } else {
    previous_plans_.push_back(plan_);
    if (previous_plans_.size() > max_previous_plans) previous_plans_.pop_front();
  }
  // New-path approval can issue a capture marker without interrupting the source.
  // Legacy admission still follows the controller's explicit refresh request.
  const auto admission = moonlight ? quint64(marker) :
      suspended ? 0 : requested ? quint64(revision) : plan_.admission_revision;
  const bool refresh = (!suspended || probe) && (requested || need_key_ || plan_.request_idr);
  plan_ = {quint64(revision), quint32(target), quint32(peak), int(fps), suspended, refresh,
           quint64(generation), rebuild, probe, admission, moonlight};
  applied_.reset();
  first_accepted_pts_ = -1;
  counters_ = {};
  counters_.start = counters_.last_report = Clock::now();
  trace_plan(true);
  return true;
}

void CastQueue::video_applied(const CastVideoApplied& result) {
  std::scoped_lock guard(lock_);
  if (closed_ || !plan_.revision || result.revision != plan_.revision || result.generation != plan_.generation)
    return;
  if (result.status == CastVideoStatus::dropped) {
    ++counters_.dropped;
    counters_.peak = std::max(counters_.peak, ++counters_.consecutive);
    return;
  }
  if (result.first_pts_us < -1 || result.first_pts_us > max_number || result.fps < 0 ||
      result.fps > ceiling_fps_ || (result.status == CastVideoStatus::applied &&
      (first_accepted_pts_ < 0 || result.first_pts_us != first_accepted_pts_ ||
       result.target_bps != plan_.target_bps || result.peak_bps != plan_.peak_bps || result.fps != plan_.fps)) ||
      (result.status == CastVideoStatus::suspended && (!plan_.suspended || plan_.probe))) return;
  // An older successful callback can cross an explicit failure in the same
  // polling interval. Preserve the failure until the controller has seen it.
  if (applied_ && (applied_->status == CastVideoStatus::configuration_failed ||
                   applied_->status == CastVideoStatus::encoder_failed)) return;
  applied_ = result;
  if (trace_) {
    // controls() consumes applied_. A repeated receipt is not another change,
    // and a new request must not overwrite the last actual encoder settings.
    const bool changed = !last_reported_ || result.revision != last_reported_->revision ||
        result.generation != last_reported_->generation || result.status != last_reported_->status ||
        result.target_bps != last_reported_->target_bps || result.fps != last_reported_->fps ||
        result.peak_bps != last_reported_->peak_bps;
    last_reported_ = result;
    trace_->batch({{CastMetric::applied_fps, std::uint64_t(result.fps), CastOp::last},
                   {CastMetric::applied_bps, result.target_bps, CastOp::last},
                   {CastMetric::applied_revision, result.revision, CastOp::last},
                   {CastMetric::applied_generation, result.generation, CastOp::last},
                   {CastMetric::apply_status, std::uint64_t(result.status) + 1, CastOp::last},
                   {CastMetric::applied_changes, changed}});
  }
}

void CastQueue::evict_video(std::size_t count) noexcept {
  if (!count) return;
  video_depth_ -= count;
  if (trace_) trace_->batch({{CastMetric::queue_evict, count},
                             {CastMetric::queue_depth, video_depth_, CastOp::last},
                             {CastMetric::queue_peak, video_depth_ + count, CastOp::peak}});
}

// Called under lock after validating and copying the access unit. Only drop a
// prefix if the next video packet is independently decodable.
bool CastQueue::push(QByteArray packet, quint64 evidence) {
  Frame incoming{std::move(packet), Clock::now(), evidence};
  const auto kind = incoming.data.front();
  const auto pts = timestamp(incoming.data);
  const bool audio = incoming.audio();
  if (need_key_ && kind != 'I' && !(audio && key_taken_)) return false;
  const auto full = [&] { return queue_.size() >= 96 || bytes_ + incoming.size() > max_frame; };
  if (full() && !audio) {
    std::size_t evicted{};
    const auto tail = std::ranges::find_if(queue_ | std::views::reverse, &Frame::audio);
    const auto newest = tail == queue_.rend() ? pts : std::max(pts, timestamp(tail->data));
    trim_audio({}, newest);
    if (full() && kind == 'V') {
      const auto key = std::find_if(queue_.rbegin(), queue_.rend(),
          [](const Frame& item) { return item.data.front() == 'I'; });
      if (key != queue_.rend()) {
        const auto begin = std::prev(key.base());
        const auto end = std::remove_if(queue_.begin(), begin, [&](const Frame& item) {
          if (key_taken_ && item.audio()) return false;
          if (!item.audio()) ++evicted;
          bytes_ -= item.size();
          return true;
        });
        queue_.erase(end, begin);
      }
    }
    if (full()) {
      std::erase_if(queue_, [&](const Frame& item) {
        if (key_taken_ && item.audio()) return false;
        if (!item.audio()) ++evicted;
        need_key_ = true;
        bytes_ -= item.size();
        return true;
      });
    }
    evict_video(evicted);
    if (need_key_ && kind != 'I') return false;
  }
  // PCM never evicts a decodable video chain.
  while (full()) {
    const auto oldest = std::ranges::find_if(queue_, &Frame::audio);
    if (oldest == queue_.end()) return false;
    bytes_ -= oldest->size();
    queue_.erase(oldest);
  }
  if (kind == 'I') need_key_ = false;
  bytes_ += incoming.size();
  queue_.push_back(std::move(incoming));
  if (!audio) {
    ++video_depth_;
    if (trace_) trace_->batch({{CastMetric::queue_in},
                               {CastMetric::queue_bytes, std::uint64_t(queue_.back().data.size() - header)},
                               {CastMetric::queue_depth, video_depth_, CastOp::last},
                               {CastMetric::queue_peak, video_depth_, CastOp::peak}});
  }
  return true;
}

bool CastQueue::video(const CastVideoPlan& submitted, std::int64_t pts, bool key,
                      std::span<const std::uint8_t> data, std::uint64_t capture_revision) {
  if (trace_) trace_->add(CastMetric::sink_in);
  const auto reject = [this] {
    if (trace_) trace_->add(CastMetric::queue_reject);
    return false;
  };
  if (!submitted.revision || !submitted.generation || (submitted.suspended && !submitted.probe)) return reject();
  const bool valid = pts >= 0 && pts <= max_number && data.size() <= cast_max_video_bytes &&
                     valid_annex_b(data, key);
  // Never make an audio revocation wait for a large allocation, scan or copy.
  QByteArray frame;
  if (valid && !submitted.probe)
    frame = packet(key ? 'I' : 'V', pts, submitted.generation, 0, data.data(), data.size());
  std::scoped_lock guard(lock_);
  if (closed_ || submitted.generation != plan_.generation || submitted.revision > plan_.revision ||
      submitted.moonlight != plan_.moonlight || (!plan_.moonlight && submitted.revision < accepted_revision_) ||
      capture_revision < capture_revision_ || (plan_.suspended && !plan_.probe)) return reject();
  const bool current = submitted.revision == plan_.revision;
  auto issued = plan_;
  if (!current) {
    const auto earlier = std::ranges::find(previous_plans_, submitted.revision, &CastVideoPlan::revision);
    if (earlier == previous_plans_.end()) {
      // We can no longer certify a frame that outlived our bounded history.
      if (!plan_.moonlight && !previous_plans_.empty() && submitted.revision < previous_plans_.front().revision)
        need_key_ = plan_.request_idr = true;
      return reject();
    }
    issued = *earlier;
    if (submitted.revision < accepted_revision_) {
      // An approval-only revision may overtake older captures. An older
      // encoding configuration cannot overtake the one already in use.
      const auto accepted = std::ranges::find(previous_plans_, accepted_revision_, &CastVideoPlan::revision);
      const auto* settings = accepted_revision_ == plan_.revision ? &plan_ :
          accepted != previous_plans_.end() ? &*accepted : nullptr;
      if (!settings || !same_video_settings(issued, *settings)) return reject();
    }
  }
  issued.request_idr = submitted.request_idr;  // Dynamic within the same revision.
  if (submitted != issued || (!capture_revision && plan_.admission_revision) ||
      (plan_.moonlight && capture_revision > issued.admission_revision) ||
      (capture_revision != issued.admission_revision && (!capture_revision_ || capture_revision != capture_revision_)))
    return reject();
  if (plan_.moonlight && !current && pts <= last_video_pts_) return reject();
  if (!valid || pts <= last_video_pts_) {
    need_key_ = plan_.request_idr = true;
    return reject();
  }
  // Count actual encoded output, even when the local queue is saturated.
  if (current) {
    ++counters_.frames;
    counters_.bytes += qint64(data.size());
    counters_.consecutive = 0;
  }
  if (!plan_.moonlight && capture_revision > capture_revision_ && !key) {
    need_key_ = plan_.request_idr = true;
    return reject();
  }
  if (plan_.probe) {
    if (need_key_ && !key) return reject();
    if (key) need_key_ = false;
    if (trace_) trace_->add(CastMetric::queue_probe);
  } else if (!push(std::move(frame), capture_revision)) {
    need_key_ = plan_.request_idr = true;
    return reject();
  }
  last_video_pts_ = pts;
  accepted_revision_ = std::max(accepted_revision_, submitted.revision);
  capture_revision_ = capture_revision;
  if (current && first_accepted_pts_ < 0) first_accepted_pts_ = pts;
  if (key) {
    if (!plan_.probe) first_key_ = true;
    // The new-path refresh clears on a decodable AU for these settings.
    // Its original marker still controls admission separately in the worker.
    if (plan_.moonlight ? same_video_settings(issued, plan_) :
        current && capture_revision == plan_.admission_revision) plan_.request_idr = false;
    if (current) counters_.idr_pts = pts;
  }
  return true;
}

void CastQueue::trim_audio(Clock::time_point before, qint64 newest_pts) {
  std::erase_if(queue_, [&](const Frame& item) {
    if (!item.audio() || (item.queued >= before && newest_pts - timestamp(item.data) <= 250000))
      return false;
    bytes_ -= item.size();
    return true;
  });
}

void CastQueue::revoke_locked(quint64 through, Clock::time_point now) {
  if (through <= mix_.through) return;
  if (permitted_) {
    gate_->set(0);
    permitted_ = false;
    seal_revision_ = mix_.revision;
    seal_deadline_ = now + 1s;
  }
  mix_.through = through;
  awaiting_mix_ = publish_mix_ = false;
  publish_revoke_ = true;
  trim_audio(Clock::time_point::max(), 0);
}

bool CastQueue::revoke_audio(std::uint64_t through) noexcept {
  std::scoped_lock guard(lock_);
  if (closed_) return false;
  if (through > max_number) {
    unsafe_audio_ = true;
    close_locked();
    return false;
  }
  if (through >= mix_.revision) revoke_locked(through, Clock::now());
  return true;
}

void CastQueue::audio_state(std::uint64_t revision, std::int64_t pts, std::uint8_t mask) {
  std::scoped_lock guard(lock_);
  if (closed_ || revision < mix_.revision || (revision && revision <= mix_.through)) return;
  if (mask > 3 || revision > max_number || pts < mix_.pts || pts > max_number ||
      (revision == mix_.revision && (mask != mix_.mask || pts != mix_.pts))) {
    unsafe_audio_ = true;
    return close_locked();
  }
  if (revision == mix_.revision) return;
  // Adding a source also invalidates the previous mix, even if nobody closed.
  revoke_locked(revision - 1, Clock::now());
  awaiting_mix_ = false;
  mix_.revision = revision;
  mix_.pts = pts;
  mix_.mask = mask;
  publish_mix_ = true;
}

void CastQueue::audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
                      std::int64_t capture_floor_us, std::span<const std::int16_t> samples) {
  if (!revision || !generation || capture_floor_us < 0 || capture_floor_us > pts || pts > max_number ||
      samples.empty() || samples.size() % 2 ||
      samples.size() > cast_max_audio_frames * 2) return;
  auto frame = packet('A', pts, generation, revision, samples.data(), samples.size_bytes());
  std::scoped_lock guard(lock_);
  if (closed_ || (!permitted_ && !awaiting_mix_ && !publish_mix_) || plan_.suspended ||
      generation != plan_.generation ||
      revision != mix_.revision || revision <= mix_.through || !mix_.mask ||
      pts < mix_.pts || pts <= last_audio_pts_ || pts < first_video_pts_) return;
  if (!permitted_) trim_audio(Clock::now() - 250ms, pts);
  if (push(std::move(frame), quint64(capture_floor_us))) last_audio_pts_ = pts;
}

QByteArray CastQueue::take() { return take_view(false); }
QByteArray CastQueue::take_local() { return take_view(true); }

QByteArray CastQueue::take_view(bool local) {
  std::scoped_lock guard(lock_);
  while (!queue_.empty()) {
    // An outstanding voice acknowledgement must not block reference video.
    auto next = permitted_ ? queue_.begin() : std::ranges::find_if_not(queue_, &Frame::audio);
    if (next == queue_.end()) break;
    bytes_ -= next->size();
    const auto queued = next->queued;
    const auto evidence = next->evidence;
    auto result = std::move(next->data);
    queue_.erase(next);
    if (result.front() == 'I' && !key_taken_) {
      key_taken_ = true;
      first_video_pts_ = timestamp(result);
    }
    if (is_audio(result)) {
      if (!permitted_ || !key_taken_ || timestamp(result) < first_video_pts_) continue;
      if (local) {
        char prefix[9] = {'a'};
        qToBigEndian<quint64>(evidence, prefix + 1);
        result.prepend(prefix, 9);
      }
    } else {
      --video_depth_;
      if (trace_ && trace_->active()) {
        const auto wait = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - queued);
        trace_->batch({{CastMetric::queue_out},
                       {CastMetric::queue_depth, video_depth_, CastOp::last},
                       {CastMetric::queue_peak, video_depth_ + 1, CastOp::peak},
                       {CastMetric::queue_wait_max_us, std::uint64_t(wait.count()), CastOp::peak}});
      } else if (trace_) {
        trace_->last(CastMetric::queue_depth, video_depth_);
      }
      if (local) {
        result[0] = result.front() == 'I' ? 'i' : 'v';
        qToBigEndian<quint64>(evidence, result.data() + 17);
      }
    }
    return result;
  }
  return {};
}

bool CastQueue::closed() const {
  std::scoped_lock guard(lock_);
  return closed_;
}

void CastQueue::close_locked() {
  if (gate_) gate_->set(2);
  closed_ = true;
  permitted_ = awaiting_mix_ = publish_mix_ = publish_revoke_ = false;
  seal_revision_ = 0;
  plan_ = {};
  plan_.suspended = true;
  queue_.clear();
  evict_video(video_depth_);
  if (trace_) trace_->seal();
  bytes_ = 0;
}

void CastQueue::close() {
  std::scoped_lock guard(lock_);
  close_locked();
}

void CastQueue::check_deadlines(Clock::time_point now) {
  if (seal_revision_ && now >= seal_deadline_) {
    unsafe_audio_ = true;
    return close_locked();
  }
  if (awaiting_mix_ && now >= mix_deadline_) {
    awaiting_mix_ = false;
    if (mix_.mask) {
      unavailable_ = true;
      // The worker may already have registered the proposal whose reply
      // was lost. Retire it there too. Only a newer version can recover.
      revoke_locked(mix_.revision, now);
    }
  } else if (awaiting_mix_ || publish_mix_) {
    trim_audio(now - 250ms, last_audio_pts_);
  }
}

void CastQueue::acknowledge(const QJsonObject& message, Clock::time_point now) {
  std::scoped_lock guard(lock_);
  check_deadlines(now);
  if (closed_ || !gate_) return;
  const auto through = number(message["through"]);
  if (message["op"] == "sealed") {
    // Passive 1→0 observation names the last grant. An explicit reply may
    // name a larger published watermark, never an old grant or initial zero.
    if (seal_revision_ && (through == qint64(seal_revision_) ||
        (sent_through_ >= seal_revision_ && through == qint64(sent_through_)))) seal_revision_ = 0;
    return;
  }
  if (message["op"] != "audio_ack" || !awaiting_mix_ || through != qint64(mix_.through) ||
      number(message["revision"]) != qint64(mix_.revision) || number(message["pts"]) != mix_.pts ||
      !message["enabled"].isBool() || message["enabled"].toBool() != bool(mix_.mask)) return;
  // A matching acknowledgement also certifies all previously granted versions
  // through this watermark have been drained by the sole writer.
  if (seal_revision_ && mix_.through < seal_revision_) return;
  seal_revision_ = 0;
  awaiting_mix_ = false;
  if (mix_.mask && mix_.revision > mix_.through) {
    gate_->set(1);
    permitted_ = true;
    unavailable_ = false;
  }
}

QList<QJsonObject> CastQueue::controls(Clock::time_point now) {
  std::scoped_lock guard(lock_);
  check_deadlines(now);
  QList<QJsonObject> result;
  if (closed_ || !gate_) return result;
  if (publish_revoke_) {
    result.append({{"op", "revoke"}, {"through", qint64(mix_.through)}});
    sent_through_ = mix_.through;
    publish_revoke_ = false;
  }
  if (publish_mix_) {
    result.append({{"op", "audio_state"}, {"revision", qint64(mix_.revision)},
                   {"through", qint64(mix_.through)}, {"pts", mix_.pts}, {"enabled", bool(mix_.mask)}});
    publish_mix_ = false;
    awaiting_mix_ = true;
    mix_deadline_ = now + 2s;
  }
  if (applied_) {
    const auto& r = *applied_;
    result.append({{"op", "video_applied"}, {"revision", qint64(r.revision)},
                   {"generation", qint64(r.generation)}, {"target_bps", qint64(r.target_bps)},
                   {"peak_bps", qint64(r.peak_bps)}, {"fps", r.fps},
                   {"first_pts_us", qint64(r.first_pts_us)}, {"status", status_name(r.status)}});
    applied_.reset();
  }
  if (plan_.revision && now - counters_.last_report >= 250ms) {
    auto& c = counters_;
    result.append({{"op", "video_stats"}, {"revision", qint64(plan_.revision)},
                   {"generation", qint64(plan_.generation)},
                   {"elapsed_us", qint64(std::chrono::duration_cast<std::chrono::microseconds>(now - c.start).count())},
                   {"bytes", c.bytes}, {"frames", c.frames}, {"dropped", c.dropped},
                   {"drop_streak", c.peak}, {"idr_pts_us", c.idr_pts}});
    c.last_report = now;
    c.peak = c.consecutive;
  }
  return result;
}

CastTransport::CastTransport(QObject* parent) : QObject(parent), process_(new QProcess(this)) {
  session_ = QUuid::createUuid().toString(QUuid::Id128);
  pump_.setTimerType(Qt::PreciseTimer);
  deadline_.setTimerType(Qt::PreciseTimer);
  deadline_.setSingleShot(true);
  connect(&deadline_, &QTimer::timeout, this, [this] {
    if (ready_ && source_ && source_->closed()) return pump();
    finish_worker_failure(ready_ ? "lost" : "failed");
  });
  connect(process_, &QProcess::readyReadStandardOutput, this, &CastTransport::consume);
  connect(process_, &QProcess::finished, this, [this] {
    if (running_) consume();
    finish_worker_failure(ready_ ? "lost" : "failed");
  });
  connect(process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    // A crashed worker still emits finished. Drain any final control record there.
    if (error == QProcess::Crashed && preparing_local_profile()) return;
    finish_worker_failure(ready_ ? "lost" : "failed");
  });
  // The application-wide restart guard outlives a detached attempt. Failed
  // startup can return to NotRunning without emitting finished.
  connect(process_, &QProcess::stateChanged, process_, [](QProcess::ProcessState state) {
    if (state == QProcess::Starting) ++active_processes;
    if (state == QProcess::NotRunning) --active_processes;
  });
  connect(&pump_, &QTimer::timeout, this, &CastTransport::pump);
  connect(&monitor_, &QTimer::timeout, this, [this] {
    if (running_ && !pending_init_.contains("index") && rebinding_.isEmpty())
      check_network(lan::inspect(peer_, local_));
  });
}
CastTransport::~CastTransport() { stop(); }

void CastTransport::set_diagnostics(std::weak_ptr<DiagnosticsPort> port,
                                    const std::shared_ptr<CastQueue>& source) {
  if (used_ || trace_) return;
  trace_ = CastTraceSession::create(std::move(port), bool(source));
  if (!trace_) return;
  if (source) {
    // The handle is read from native threads without a lock after start.
    std::scoped_lock lock(source->lock_);
    if (source->trace_ || source->attached_ || source->closed_ || source->plan_.revision) {
      trace_.reset();
      return;
    }
    source->trace_ = trace_;
  }
  connect(&trace_timer_, &QTimer::timeout, this, &CastTransport::poll_trace);
  trace_timer_.start(125);
}

std::shared_ptr<CastTrace> CastTransport::trace() const { return trace_; }

void CastTransport::poll_trace() {
  if (!trace_) return;
  trace_->tick();
  if (!running_ || !ready_ || !source_ || source_->closed() ||
      process_->state() != QProcess::Running) return;
  const auto request = trace_->request(session_, process_->bytesToWrite() < 64 * 1024);
  if (!request.isEmpty()) command(request);
}

void CastTransport::host(CastMedia media, std::shared_ptr<CastQueue> source) {
  if (used_) return;
  used_ = running_ = dynamic_ = true;
  if (source) {
    std::scoped_lock lock(source->lock_);
    if (!source->attached_ && !source->closed_) {
      source->attached_ = true;
      source_ = std::move(source);
    }
  }
  if (!source_ || !valid_format(media)) {
    QTimer::singleShot(0, this, [this] { finish("failed"); });
    return;
  }
  host_media_ = std::move(media);
  if (trace_) trace_->last(CastMetric::bits, std::uint64_t(host_media_.bits));
  preparing_ = true;
  deadline_.start(30000);
  QThreadPool::globalInstance()->start([queue = source_] { queue->prepare_gate(); });
  pump_.start(5);
}

void CastTransport::join(QString invite, QString name) {
  if (used_) return;
  used_ = running_ = true;
  const auto parsed = parse(invite);
  peer_ = parsed.ip;
  if (peer_.isEmpty()) {
    QTimer::singleShot(0, this, [this] { finish("failed"); });
    return;
  }
  dynamic_ = parsed.dynamic;
  expected_media_ = parsed.media;
  start({{"op", "join"}, {"version", dynamic_ ? 2 : 1}, {"invite", parsed.text}, {"name", name}});
}

bool CastTransport::requests_moonlight() const { return moonlight_enabled && dynamic_; }

QJsonObject CastTransport::prepare_command() const {
  QJsonObject result{{"op", "prepare"}, {"version", 2}};
  if (requests_moonlight()) result["video_profile"] = video_profile;
  return result;
}

void CastTransport::pin_route(QJsonObject& init, const lan::Local& local) {
  local_ = local.ip;
  prefix_ = local.prefix;
  index_ = local.index;
  init["ip"] = local_;
  init["prefix"] = prefix_;
  init["index"] = qint64(index_);
}

bool CastTransport::invitation_current() {
  return running_ && ready_ && source_ && !source_->closed() && rebinding_.isEmpty()
      && check_network(lan::inspect({}, local_));
}

bool CastTransport::check_network(const lan::Snapshot& network) {
  if (!running_ || !rebinding_.isEmpty()) return false;
  const bool bound = network.bound.ip == local_ && !local_.isEmpty();
  if (!source_) {
    // A priority change need not break this viewer's established connection.
    // Before applying, the worker still validates the route to the exact peer.
    if (!bound) finish(ready_ ? "lost" : "failed");
    return false;
  }
  if (!ready_) {
    if (!lan::unicast(QHostAddress(local_)) || (!bound && network.selected.ip.isEmpty()))
      finish("failed");
    return false;
  }
  if (source_->closed()) return false;
  // Keep the last working listener if the system cannot make a unique choice.
  // Never sign a new invitation based on adapter enumeration order.
  const auto& target = network.selected.ip.isEmpty() ? network.bound : network.selected;
  if (target.ip.isEmpty()) {
    finish("lost");
    return false;
  }
  if (target == lan::Local{local_, prefix_, index_}) return true;
  // A failed listener only cools down that exact IP, prefix and interface.
  // A third route may already be usable, even after the old IP disappears.
  const auto now = std::chrono::steady_clock::now();
  route_retries_.removeIf([now](const RouteRetry& retry) { return retry.after <= now; });
  if (std::ranges::find(route_retries_, target, &RouteRetry::target) != route_retries_.end()) {
    if (!bound) finish("lost");
    return false;
  }
  // The worker keeps old authenticated connections separate from admission.
  // Do not publish the proposed IP or alter the old invitation in place.
  rebinding_ = {{"op", "rebind"}, {"session", session_}, {"serial", ++route_serial_},
                {"ip", target.ip}, {"prefix", target.prefix}, {"index", qint64(target.index)}};
  // The initial host deadline was disarmed by ready. Without a reply the
  // worker may already have switched, so stop on expiry rather than resubmit.
  deadline_.start(binding_timeout_ms);
  if (trace_) trace_->add(CastMetric::rebind);
  command(rebinding_);
  return false;
}

void CastTransport::route_reply(const QJsonObject& reply) {
  const auto serial = number(reply["serial"]);
  if (reply["session"] != session_ || serial < 1 || serial != route_serial_ ||
      rebinding_.isEmpty() || source_->closed()) return;
  deadline_.stop();
  const lan::Local target{rebinding_["ip"].toString(), rebinding_["prefix"].toInt(),
                          unsigned(rebinding_["index"].toInteger())};
  if (reply["op"] == "retained") {
    rebinding_ = {};
    route_retries_.append(RouteRetry{target, std::chrono::steady_clock::now() + 5s});
    if (trace_) trace_->add(CastMetric::retained);
    return;
  }
  const auto invitation = parse(reply["invite"].toString());
  if (!invitation.dynamic || invitation.ip != target.ip ||
      invitation.media != expected_media_) return finish("failed");
  local_ = invitation.ip;
  prefix_ = target.prefix;
  index_ = target.index;
  rebinding_ = {};
  if (trace_) trace_->add(CastMetric::rebound);
  if (event_received) event_received({{"op","invitation"}, {"invite",invitation.text}});
}

void CastTransport::start(QJsonObject init) {
  pin_route(init, select_route_(peer_));
  init["session"] = session_;
  const QDir app(QCoreApplication::applicationDirPath());
#ifdef Q_OS_MACOS
  const QDir runtime(app.absoluteFilePath("../Resources/cast"));
  const auto exe = runtime.filePath("bin/python3.14");
#else
  const QDir runtime(app.absoluteFilePath("cast"));
  const auto exe = QCoreApplication::applicationFilePath();
#endif
  if (local_.isEmpty()) {
    QTimer::singleShot(0, this, [this] { finish("failed"); });
    return;
  }
  if (!QFileInfo::exists(exe) || !runtime.exists("worker.py")) {
    QTimer::singleShot(0, this, [this] { finish(requests_moonlight() ? "incompatible" : "failed"); });
    return;
  }
  // No invitation in argv, environment, error messages or files. Ignore user site packages.
  QProcessEnvironment env;
#ifdef Q_OS_WIN
  for (auto key : {"SystemRoot", "TEMP", "TMP"}) env.insert(key, qEnvironmentVariable(key));
#else
  env.insert("OPENSSL_CONF", runtime.filePath("ssl/openssl.cnf"));
#endif
  process_->setProcessEnvironment(env);
  process_->setWorkingDirectory(runtime.absolutePath());
  process_->setStandardErrorFile(QProcess::nullDevice());
  // Creating the process does not mean its native libraries have loaded yet.
  // Keep the invitation here until the worker is ready. A cancelled cold start
  // must never get as far as a listener or an application to the host.
  pending_init_ = std::move(init);
  connect(process_, &QProcess::started, this, [this] { command(prepare_command()); });
  if (!deadline_.isActive()) deadline_.start(30000);
  monitor_.start(1500);
#ifdef Q_OS_WIN
  process_->start(exe, {"--cast-worker"});
#else
  process_->start(exe, {"-I", "-B", "-u", "-c",
      "import sys,runpy,os;sys.path[:0]=[os.getcwd(),os.path.abspath('packages')];"
      "runpy.run_path('worker.py',run_name='__main__')"});
#endif
}

void CastTransport::write_packet(const QByteArray& data) {
  char prefix[4];
  qToBigEndian<quint32>(quint32(data.size()), prefix);
  const bool written = process_->write(prefix, 4) == 4 && process_->write(data) == data.size();
  if (trace_ && !data.isEmpty() && (data.front() == 'i' || data.front() == 'v')) {
    trace_->batch({{written ? CastMetric::pipe_write : CastMetric::pipe_reject},
                   {CastMetric::pipe_peak_bytes, std::uint64_t(process_->bytesToWrite()), CastOp::peak}});
  }
  if (!written) finish_worker_failure("lost");
}

void CastTransport::command(const QJsonObject& message) {
  if (!running_ || process_->state() != QProcess::Running) return;
  const auto data = QJsonDocument(message).toJson(QJsonDocument::Compact);
  if (data.size() > max_control) return finish("failed");
  // Do not let periodic telemetry build an unbounded backlog in a hung pipe.
  if (process_->bytesToWrite() > max_frame + 1024 * 1024 + 64 * 1024) return finish("lost");
  write_packet(data);
}

void CastTransport::send(const QJsonObject& message) {
  const auto op = message["op"].toString();
  if (!source_ || !ready_ || source_->closed() ||
      (op != "allow" && op != "deny" && op != "remove")) return;
  static const QRegularExpression ticket(QStringLiteral("^[0-9a-f]{32}$"));
  const auto id = message["id"].toString();
  if (ticket.match(id).hasMatch()) command({{"op", op}, {"id", id}});
}

void CastTransport::playback(const CastPlaybackStats& stats) {
  if (!running_ || source_ || !ready_ || !dynamic_ || stats.generation != playback_.generation ||
      stats.pending < 0 || stats.pending > 4096 || stats.resyncs < 0 ||
      stats.received_pts_us > last_video_pts_ || stats.decoded_pts_us > stats.received_pts_us ||
      stats.selected_pts_us > stats.decoded_pts_us || stats.selected_pts_us < -1) return;
  for (const auto pts : {stats.received_pts_us, stats.decoded_pts_us, stats.selected_pts_us})
    if (pts != -1 && (start_pts_ < 0 || pts < start_pts_)) return;
  if (stats.generation == previous_.generation && (stats.received_pts_us < previous_.received_pts_us ||
      stats.decoded_pts_us < previous_.decoded_pts_us || stats.selected_pts_us < previous_.selected_pts_us ||
      stats.resyncs < previous_.resyncs)) return;
  const auto now = std::chrono::steady_clock::now();
  if (sequence_ && now - last_feedback_ < 100ms) return;
  if (sequence_ == max_number) return finish("failed");
  last_feedback_ = now;
  previous_ = stats;
  command({{"op", "playback"}, {"session", session_}, {"seq", ++sequence_},
           {"generation", qint64(stats.generation)}, {"received_pts_us", stats.received_pts_us},
           {"decoded_pts_us", stats.decoded_pts_us}, {"selected_pts_us", stats.selected_pts_us},
           {"pending", stats.pending}, {"resyncs", stats.resyncs}});
}

void CastTransport::pump() {
  if (!running_ || !source_) return;
  if (preparing_) {
    auto options = source_->host_options(host_media_);
    if (!options) return;
    if (options->isEmpty()) return finish("failed");
    preparing_ = false;
    pump_.stop();
    expected_media_ = (*options)["media"].toObject();
    return start(std::move(*options));
  }
  if (!ready_) return;
  auto controls = source_->controls(std::chrono::steady_clock::now());
  bool closed, unsafe, unavailable;
  {
    std::scoped_lock lock(source_->lock_);
    closed = source_->closed_;
    unsafe = source_->unsafe_audio_;
    unavailable = source_->unavailable_;
  }
  if (closed) {
    if (unsafe) return finish("unsafe_audio");
    return stop();
  }
  for (auto& item : controls) {
    item["session"] = session_;
    command(item);
  }
  if (unavailable != audio_unavailable_) {
    audio_unavailable_ = unavailable;
    if (event_received) event_received({{"op", unavailable ? "audio_unavailable" : "audio_available"}});
  }
  while (running_ && process_->bytesToWrite() < 1024 * 1024) {
    const auto data = source_->take_local();
    if (data.isEmpty()) break;
    write_packet(data);
  }
  // A blocked pipe can go an entire second without accepting another AU.
  if (running_ && trace_ && trace_->active())
    trace_->peak(CastMetric::pipe_peak_bytes, std::uint64_t(process_->bytesToWrite()));
}

void CastTransport::consume() {
  // Limit the application accumulator to one complete record, even for a
  // burst of independent control and video records in a single readyRead.
  while (running_ && process_->bytesAvailable()) {
    qsizetype target = 4;
    if (input_.size() >= 4) {
      const auto size = qFromBigEndian<quint32>(input_.constData());
      if (!size || size > max_frame) return finish_worker_failure("failed");
      target += size;
    }
    const auto next = process_->read(target - input_.size());
    if (next.isEmpty()) break;
    input_.append(next);
    if (input_.size() == 4) {
      const auto size = qFromBigEndian<quint32>(input_.constData());
      if (!size || size > max_frame) return finish_worker_failure("failed");
    } else if (input_.size() == target) {
      auto payload = std::move(input_);
      input_.clear();
      payload.remove(0, 4);
      receive(std::move(payload));
    }
  }
}

void CastTransport::receive(QByteArray payload) {
  if (!running_) return;
  if (payload.isEmpty() || payload.size() > max_frame) return finish_worker_failure("failed");
  if (payload.front() != '{') {
    if (preparing_local_profile() || !deliver(std::move(payload))) finish_worker_failure("failed");
    return;
  }
  if (payload.size() > max_control) return finish_worker_failure("failed");
  const auto obj = QJsonDocument::fromJson(payload).object();
  const auto op = obj["op"].toString();
  if (op == "trace" && source_) {
    if (ready_ && trace_) trace_->receive(session_, obj);
    return;
  }
  if (op == "end") {
    auto reason = obj["reason"].toString();
    const bool before_application = !source_ && dynamic_ && !waiting_ && !ready_;
    // A worker that ends during prepare has not received any network command.
    // Older workers can report failed for the extra prepare field.
    if ((preparing_local_profile() && reason != "stopped") ||
        (before_application && reason == "unsupported")) reason = "incompatible";
    return finish(std::move(reason));
  }
  if (!pending_init_.isEmpty()) {
    if (op != "initialized" || number(obj["version"]) != 2)
      return finish_worker_failure("failed");
    if (source_ && source_->closed()) return finish("failed");
    const bool requested_profile = requests_moonlight();
    if (!profile_matches(obj, requested_profile)) return finish("incompatible");
    profile_selected_ = requested_profile;
    // The local runtime can take seconds to load. No socket has been opened
    // yet, so select the actual route again immediately before first bind.
    if (pending_init_.contains("index")) {
      const auto local = select_route_(peer_);
      if (local.ip.isEmpty()) return finish("failed");
      pin_route(pending_init_, local);
    }
    // The worker still enforces the separate 3 s per attempt / 6 s total dialing budget.
    deadline_.start(binding_timeout_ms);
    command(std::exchange(pending_init_, {}));
    return;
  }
  if (op.isEmpty() || op == "initialized") return finish("failed");
  if (op == "neighbor" && !source_ && !waiting_ && !ready_ && !peer_.isEmpty()) {
    const auto result = lan::neighbor({local_, prefix_, index_}, lan::choose(peer_));
    return command({{"op","neighbor"}, {"changed", result.changed}, {"resolved", result.resolved}});
  }
  if (!source_) {
    if (op == "approved" && !profile_matches(obj, profile_selected_)) return finish("incompatible");
    if (!viewer_event(obj)) return finish("failed");
    return;
  }
  if (op == "ready") {
    const auto invitation = parse(obj["invite"].toString());
    if (ready_ || source_->closed() || obj["session"] != session_ || !invitation.dynamic ||
        invitation.ip != local_ || invitation.media != expected_media_) return finish("failed");
    deadline_.stop();
    ready_ = true;
    if (trace_) {
      trace_->ready(obj["trace_v"]);
      poll_trace();
      if (!running_) return;
    }
    pump_.start(5);
    pump();
  } else if (!ready_) {
    return finish("failed");
  } else if (op == "rebound" || op == "retained") {
    return route_reply(obj);
  } else if (op == "audio_ack" || op == "sealed" || op == "video_plan") {
    if (obj["session"] != session_) return;
    if (op == "video_plan") {
      if (!profile_matches(obj, profile_selected_)) return finish("incompatible");
      if (!source_->change_plan(obj, profile_selected_)) return finish("failed");
    } else {
      source_->acknowledge(obj, std::chrono::steady_clock::now());
      pump();
    }
    return;
  } else if (op != "request" && op != "joined" && op != "left" && op != "pending" &&
             op != "deferred" && op != "paused" && op != "resumed") {
    return finish("failed");
  }
  if (running_ && event_received) event_received(obj);
}

bool CastTransport::viewer_event(const QJsonObject& message) {
  const auto op = message["op"].toString();
  if (op == "waiting") {
    if (waiting_ || ready_) return false;
    waiting_ = true;
    deadline_.start(50000);
  } else if (op == "pending" || op == "deferred") {
    if (!waiting_ || ready_ || !dynamic_) return false;
  } else if (op == "approved" || op == "audio" || op == "paused" || op == "resumed") {
    const bool approved = op == "approved";
    if (approved) {
      if (!waiting_ || ready_ || message["media"].toObject() != expected_media_) return false;
    } else if (!ready_) return false;
    if (!dynamic_) {
      if (approved) {
        playback_.audio = expected_media_["audio"].toBool();
      } else if (op == "audio" && message["enabled"].isBool() &&
                 (!message["enabled"].toBool() || expected_media_["audio"].toBool())) {
        playback_.audio = message["enabled"].toBool();
      } else return false;
    } else {
      const auto gen = number(message["generation"]);
      if (gen < 1) return false;
      if (gen < qint64(playback_.generation)) return true;
      const bool changed = gen > qint64(playback_.generation);
      if (!changed && op != "audio") return true;
      if (op == "paused") {
        playback_.suspended = true;
      } else {
        if ((op == "audio" && changed) || (approved && !message["suspended"].isBool())) return false;
        const auto revision = number(message["revision"]), pts = number(message["pts"]);
        if (revision < 0 || pts < 0 || !message["enabled"].isBool()) return false;
        const auto enabled = message["enabled"].toBool();
        if (revision == 0 && (enabled || pts)) return false;
        if (revision < qint64(playback_.audio_revision)) return op == "audio";
        if (pts < playback_.audio_pts_us) return false;
        if (revision == qint64(playback_.audio_revision)) {
          if (pts != playback_.audio_pts_us || enabled != playback_.audio) return false;
          if (!changed) return true;
        }
        playback_.audio_revision = quint64(revision);
        playback_.audio_pts_us = pts;
        playback_.audio = enabled;
        if (changed) playback_.suspended = approved && message["suspended"].toBool();
      }
      if (changed) {
        playback_.generation = quint64(gen);
        start_pts_ = -1;
      }
    }
    if (approved) {
      ready_ = true;
      waiting_ = false;
    }
    if (op != "audio") {
      if (playback_.suspended) deadline_.stop();
      else deadline_.start(12000);
      if (trace_) {
        trace_->batch({{CastMetric::width, std::uint64_t(expected_media_["width"].toInt()), CastOp::last},
                       {CastMetric::height, std::uint64_t(expected_media_["height"].toInt()), CastOp::last},
                       {CastMetric::bits, std::uint64_t(expected_media_["bits"].toInt()), CastOp::last},
                       {CastMetric::generation, playback_.generation, CastOp::last},
                       {CastMetric::suspended, playback_.suspended, CastOp::last}});
      }
    }
  } else return false;
  if (event_received) event_received(message);
  return true;
}

bool CastTransport::deliver(QByteArray payload) {
  if (!ready_ || source_ || !packet_received) return false;
  const auto kind = payload.front();
  const auto offset = dynamic_ ? header : 9;
  if (payload.size() <= offset || (kind != 'A' && kind != 'I' && kind != 'V')) return false;
  const auto pts = timestamp(payload);
  if (pts < 0 || (dynamic_ && pts > max_number)) return false;
  const auto generation = dynamic_ ? qFromBigEndian<quint64>(payload.constData() + 9) : 0;
  const auto revision = dynamic_ ? qFromBigEndian<quint64>(payload.constData() + 17) : 0;
  // Source ownership is local only. Even discarded network video must keep
  // its reserved field zero, including during a pause or after a generation change.
  if (dynamic_ && (!generation || generation > max_number || revision > max_number ||
                   (kind != 'A' && revision))) return false;
  if (generation < playback_.generation) return true;
  if (generation > playback_.generation) return false;
  if (playback_.suspended) return true;
  payload.remove(0, offset);
  if (kind == 'A') {
    if (payload.size() % 4 || (dynamic_ && (!revision || payload.size() > qsizetype(cast_max_audio_frames * 4))))
      return false;
    if (revision < playback_.audio_revision) return true;
    if (revision > playback_.audio_revision) return false;
    if (!playback_.audio || (dynamic_ && (start_pts_ < 0 || pts < start_pts_ || pts < playback_.audio_pts_us)))
      return true;
    if (pts < last_audio_pts_ || (dynamic_ && pts == last_audio_pts_)) return false;
    last_audio_pts_ = pts;
  } else {
    if (pts <= last_video_pts_ || (start_pts_ < 0 && kind != 'I')) return false;
    if (dynamic_ && !valid_annex_b({reinterpret_cast<const std::uint8_t*>(payload.constData()),
                                    std::size_t(payload.size())}, kind == 'I')) return false;
    if (start_pts_ < 0) start_pts_ = pts;
    last_video_pts_ = pts;
    deadline_.start(12000);
    if (trace_) trace_->batch({{CastMetric::received},
                               {CastMetric::received_bytes, std::uint64_t(payload.size())},
                               {CastMetric::received_pts_us, std::uint64_t(pts), CastOp::last}});
  }
  packet_received({kind, pts, generation, revision, std::move(payload)});
  return true;
}

bool CastTransport::preparing_local_profile() const {
  return !pending_init_.isEmpty() && requests_moonlight();
}

void CastTransport::finish_worker_failure(QString reason) {
  if (preparing_local_profile()) reason = "incompatible";
  finish(std::move(reason));
}

void CastTransport::finish(QString reason) {
  if (!running_) return;
  if (source_) {
    std::scoped_lock lock(source_->lock_);
    if (source_->unsafe_audio_ || source_->seal_revision_) {
      source_->unsafe_audio_ = true;
      reason = "unsafe_audio";
    }
  }
  stop();
  if (event_received) event_received({{"op","end"},{"reason",reason}});
}
void CastTransport::stop() {
  trace_timer_.stop();
  if (!running_) {
    if (trace_) trace_->close();  // Includes an attempt that failed before host().
    return;
  }
  running_ = false;
  pending_init_ = {};
  rebinding_ = {};
  input_.clear();
  std::shared_ptr<CastQueue::Gate> gate;
  bool hard_stop = false;
  if (source_) {
    std::scoped_lock lock(source_->lock_);
    source_->close_locked();
    hard_stop = source_->unsafe_audio_;
    gate = std::move(source_->gate_);
  }
  if (trace_) trace_->close();  // Never wait for a last worker sample at the stop gate.
  deadline_.stop();
  pump_.stop();
  monitor_.stop();
  auto* p = process_.data();
  p->disconnect(this);
  if (p->state() == QProcess::NotRunning) return;
  p->setParent(qApp);
  connect(p, &QProcess::stateChanged, p, [p, hold = std::move(gate)](QProcess::ProcessState state) mutable {
    if (state == QProcess::NotRunning) {
      hold.reset();
      p->deleteLater();
    }
  });
  if (hard_stop) {
    p->kill();
    return;
  }
  const QByteArray stop = R"({"op":"stop"})";
  char prefix[4];
  qToBigEndian<quint32>(quint32(stop.size()), prefix);
  p->write(prefix, 4);
  p->write(stop);
  p->closeWriteChannel();
  QTimer::singleShot(900, p, [p] { if (p->state() != QProcess::NotRunning) p->kill(); });
}

}  // namespace hdrshot

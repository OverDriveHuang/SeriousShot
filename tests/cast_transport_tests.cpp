// Synthetic units and a second read-only view of the actual revocation mapping.
// No network, GUI, audio devices or user configuration.
#include "platform/qt/cast_transport.hpp"
#include "platform/qt/cast_lan.hpp"
#include "test_support.hpp"
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFile>
#include <QEventLoop>
#include <QJsonDocument>
#include <QTemporaryFile>
#include <QThreadPool>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <thread>
#include <tuple>
#include <array>
#include <cstring>
#include <vector>
#ifdef Q_OS_WIN
#include <fcntl.h>
#include <io.h>
#endif

namespace hdrshot {
struct CastTransportTestAccess {
  using Clock = std::chrono::steady_clock;
  static void observe(CastQueue& q, const std::shared_ptr<CastTrace>& trace) { q.trace_ = trace; }
  static void age_front(CastQueue& q, Clock::duration age) { q.queue_.front().queued -= age; }
  static void prepare(CastQueue& q) { q.prepare_gate(); }
  static QJsonObject options(CastQueue& q, const CastMedia& media) {
    return q.host_options(media).value_or(QJsonObject{});
  }
  static bool change(CastQueue& q, const QJsonObject& control, bool moonlight = false) {
    return q.change_plan(control, moonlight);
  }
  static auto controls(CastQueue& q, Clock::time_point now = Clock::now()) { return q.controls(now); }
  static void ack(CastQueue& q, const QJsonObject& control, Clock::time_point now = Clock::now()) {
    q.acknowledge(control, now);
  }
  static auto seal_deadline(CastQueue& q) { return q.seal_deadline_; }
  static bool unsafe(CastQueue& q) { return q.unsafe_audio_; }
  static bool unavailable(CastQueue& q) { return q.unavailable_; }
  static bool permitted(CastQueue& q) { return q.permitted_; }
  static qsizetype queued_bytes(const CastQueue& q) { return q.bytes_; }
  static auto history(const CastQueue& q) { return q.previous_plans_.size(); }
  static void viewer(CastTransport& t, bool dynamic, QJsonObject media) {
    t.used_ = t.running_ = true;
    t.dynamic_ = dynamic;
    t.expected_media_ = std::move(media);
  }
  static void host(CastTransport& t, std::shared_ptr<CastQueue> q, bool ready = true) {
    t.used_ = t.running_ = t.dynamic_ = true;
    t.ready_ = ready;
    t.source_ = std::move(q);
  }
  static void inject(CastTransport& t, QByteArray record) { t.receive(std::move(record)); }
  static void event(CastTransport& t, const QJsonObject& msg) {
    inject(t, QJsonDocument(msg).toJson(QJsonDocument::Compact));
  }
  static void pending(CastTransport& t, const QString& op = "join") { t.pending_init_ = {{"op", op}}; }
  static void preparing_route(CastTransport& t, const lan::Local& first, const QString& peer,
                              std::function<lan::Local(const QString&)> lookup) {
    pending(t, peer.isEmpty() ? "host" : "join");
    t.peer_ = peer;
    t.pending_init_["session"] = t.session_;
    t.pin_route(t.pending_init_, first);
    t.select_route_ = std::move(lookup);
    t.deadline_.start(30000);
  }
  static QJsonObject prepare(const CastTransport& t) { return t.prepare_command(); }
  static void send_prepare(CastTransport& t) { t.command(t.prepare_command()); }
  static bool initializing(const CastTransport& t) { return !t.pending_init_.isEmpty(); }
  static void pump(CastTransport& t) { t.pump(); }
  static void recovering(CastTransport& t) { t.audio_unavailable_ = true; }
  static void start_pump(CastTransport& t) { t.pump_.start(5); }
  static auto session(CastTransport& t) { return t.session_; }
  static bool check(CastTransport& t, const lan::Snapshot& route) { return t.check_network(route); }
  static QJsonObject bind(CastTransport& t, const lan::Local& address, const QJsonObject& media) {
    t.expected_media_ = media;
    QJsonObject result;
    t.pin_route(result, address);
    return result;
  }
  static auto inflight(CastTransport& t) { return t.rebinding_; }
  static void lifted(CastTransport& t) {
    for (auto& retry : t.route_retries_) retry.after = Clock::now();
  }
  static auto address(CastTransport& t) { return lan::Local{t.local_, t.prefix_, t.index_}; }
  static auto sequence(CastTransport& t) { return t.sequence_; }
  static void shorten(CastTransport& t) { t.deadline_.start(10); }
  static void change_route(CastTransport& t) {
    t.local_ = "invalid";
    t.monitor_.start(0);
  }
  static auto remaining(CastTransport& t) { return t.deadline_.remainingTime(); }
  static auto* worker(CastTransport& t) { return t.process_.data(); }
};
}  // namespace hdrshot

namespace {
using namespace hdrshot;
using namespace std::chrono_literals;
using Access = CastTransportTestAccess;
constexpr qsizetype header = cast_media_header_bytes;
const QString sunshine = QStringLiteral("sunshine-hevc-1");
constexpr std::array<std::uint8_t, 28> idr{
    0,0,0,1,0x40,1,0x80, 0,0,0,1,0x42,1,0x80,
    0,0,0,1,0x44,1,0x80, 0,0,0,1,0x26,1,0x80};
constexpr std::array<std::uint8_t, 7> picture{0,0,0,1,2,1,0x80};
const CastMedia mode{{1920,1080},8,420,"709",false,true,true};
const QJsonObject description{{"width",1920},{"height",1080},{"bits",8},{"chroma",420},{"color","709"},{"audio",true}};

QJsonObject find(const QList<QJsonObject>& controls, const QString& op) {
  for (const auto& object : controls)
    if (object["op"] == op) return object;
  return {};
}

QJsonObject reply(QJsonObject request) {
  HDRSHOT_CHECK(request["op"] == "audio_state");
  request["op"] = "audio_ack";
  return request;
}

void configure(CastQueue& q, bool active = true) {
  HDRSHOT_CHECK(q.configure_video(1920, 1080, CastPreference::smooth, CastFrameRate::fps_60));
  Access::prepare(q);
  if (active) {
    q.audio_state(1, 0, 1);
    Access::ack(q, reply(find(Access::controls(q), "audio_state")));
    HDRSHOT_CHECK(Access::permitted(q));
  }
}

std::span<const std::uint8_t> unit(bool key) {
  if (key) return idr;
  return picture;
}

bool submit(CastQueue& q, qint64 pts, bool key) {
  // These synthetic units are freshly generated under the sampled plan.
  const auto frozen = q.video_plan();
  return q.video(frozen, pts, key, unit(key), frozen.admission_revision);
}

std::vector<std::uint8_t> padded(bool key, std::size_t n) {
  std::vector<std::uint8_t> bytes(n, 42);
  const auto prefix = unit(key);
  std::copy(prefix.begin(), prefix.end(), bytes.begin());
  return bytes;
}
constexpr std::size_t maximum = 16 * 1024 * 1024;
// The pressure tests reuse this short marker captured at the test origin.
// Vary only the playout stamp, never its input time.
constexpr std::array<std::int16_t, 4> pcm{13, 21, 34, 55};
constexpr std::int64_t marker_capture_us = 0;

void take(CastQueue& queue, char kind, qint64 pts, std::size_t size = 0, quint64 generation = 1, quint64 revision = 1) {
  const auto frame = queue.take();
  HDRSHOT_CHECK(!frame.isEmpty() && frame.front() == kind);
  HDRSHOT_CHECK(qFromBigEndian<qint64>(frame.constData() + 1) == pts);
  HDRSHOT_CHECK(qFromBigEndian<quint64>(frame.constData() + 9) == generation);
  HDRSHOT_CHECK(qFromBigEndian<quint64>(frame.constData() + 17) == (kind == 'A' ? revision : 0));
  const auto n = size ? size : kind == 'A' ? sizeof(pcm) : unit(kind == 'I').size();
  HDRSHOT_CHECK(frame.size() == qsizetype(n) + header);
  if (size) HDRSHOT_CHECK(frame.back() == 42);
  else if (kind == 'A') HDRSHOT_CHECK(!std::memcmp(frame.constData() + header, pcm.data(), n));
  else HDRSHOT_CHECK(!std::memcmp(frame.constData() + header, unit(kind == 'I').data(), n));
}

void initial(CastQueue& queue) {
  queue.audio(1, 1, 0, marker_capture_us, pcm);
  submit(queue, 1, false);
  HDRSHOT_CHECK(queue.take().isEmpty());
  submit(queue, 2, true);
  take(queue, 'I', 2);
}

void no_start() {
  CastQueue queue;
  configure(queue);
  submit(queue, 0, true);
  for (int i = 1; i < 96; ++i) submit(queue, i, false);
  submit(queue, 96, false);
  queue.audio(1, 1, 97, marker_capture_us, pcm);
  submit(queue, 98, false);
  HDRSHOT_CHECK(queue.take().isEmpty());
  submit(queue, 99, true);
  queue.audio(1, 1, 100, marker_capture_us, pcm);
  take(queue, 'I', 99);
  take(queue, 'A', 100);
  queue.close();
  submit(queue, 101, true);
  queue.audio(1, 1, 102, marker_capture_us, pcm);
  HDRSHOT_CHECK(queue.closed() && queue.take().isEmpty());
}

void audio_survives() {
  CastQueue queue;
  configure(queue);
  initial(queue);
  for (int i = 0; i < 90; ++i) submit(queue, 100 + i, false);
  queue.audio(1, 1, 300, marker_capture_us, pcm);  // Already stale at the time of recovery.
  for (int i = 0; i < 5; ++i) queue.audio(1, 1, 300000 + i * 10000, marker_capture_us, pcm);
  submit(queue, 350000, false);  // One stale PCM can be evicted.
  submit(queue, 355000, false);  // All audio is recent, no more room.
  queue.audio(1, 1, 350000, marker_capture_us, pcm);
  submit(queue, 360000, false);
  queue.audio(1, 1, 360000, marker_capture_us, pcm);
  submit(queue, 500000, true);
  submit(queue, 516667, false);
  for (int i = 0; i < 7; ++i) take(queue, 'A', 300000 + i * 10000);
  take(queue, 'I', 500000);
  take(queue, 'V', 516667);
  HDRSHOT_CHECK(queue.take().isEmpty());
}

void audio_pressure() {
  CastQueue queue;
  configure(queue);
  submit(queue, 0, true);
  for (int i = 1; i <= 96; ++i) queue.audio(1, 1, i * 10000, marker_capture_us, pcm);
  take(queue, 'I', 0);
  for (int i = 2; i <= 96; ++i) take(queue, 'A', i * 10000);
  submit(queue, 970000, false);
  take(queue, 'V', 970000);
  for (int i = 0; i < 97; ++i) queue.audio(1, 1, 1000000 + i * 10000, marker_capture_us, pcm);
  for (int i = 1; i <= 96; ++i) take(queue, 'A', 1000000 + i * 10000);
  HDRSHOT_CHECK(queue.take().isEmpty());
}

void recent_key() {
  for (bool started : {false, true}) {
    CastQueue queue;
    configure(queue);
    if (started) initial(queue);
    else submit(queue, 0, true);
    for (int i = 1; i <= 95; ++i) queue.audio(1, 1, i * 10000, marker_capture_us, pcm);
    if (started) submit(queue, 960000, true);
    submit(queue, 977000, false);
    if (!started) take(queue, 'I', 0);
    for (int i = 73; i <= 95; ++i) take(queue, 'A', i * 10000);
    if (started) take(queue, 'I', 960000);
    take(queue, 'V', 977000);
    HDRSHOT_CHECK(queue.take().isEmpty());
  }
}

void newest_group() {
  CastQueue queue;
  configure(queue);
  for (int i = 0; i <= 96; ++i) submit(queue, i * 16667LL, i % 30 == 0);
  for (int i = 90; i <= 96; ++i) take(queue, i == 90 ? 'I' : 'V', i * 16667LL);
  HDRSHOT_CHECK(queue.take().isEmpty());
  const auto chunk = padded(true, maximum / 2 - header);
  HDRSHOT_CHECK(queue.video(queue.video_plan(), 2000000, true, chunk,0));
  HDRSHOT_CHECK(queue.video(queue.video_plan(), 2100000, true, chunk,0));
  submit(queue, 2200000, false);
  take(queue, 'I', 2100000, chunk.size());
  take(queue, 'V', 2200000);
  HDRSHOT_CHECK(queue.take().isEmpty());
}

void bytes_and_reference() {
  CastQueue queue;
  configure(queue);
  const auto full = padded(true, maximum - header);
  HDRSHOT_CHECK(queue.video(queue.video_plan(), 0, true, full,0));
  queue.audio(1, 1, 10, marker_capture_us, pcm);  // Even the header would exceed the limit.
  take(queue, 'I', 0, full.size());
  HDRSHOT_CHECK(queue.take().isEmpty());
  HDRSHOT_CHECK(queue.video(queue.video_plan(), 30, false, padded(false, full.size()),0));
  submit(queue, 40, false);
  queue.audio(1, 1, 50, marker_capture_us, pcm);
  submit(queue, 60, false);
  take(queue, 'A', 50);
  HDRSHOT_CHECK(queue.take().isEmpty());
  queue.audio(1, 1, 70, marker_capture_us, pcm);
  HDRSHOT_CHECK(queue.video(queue.video_plan(), 80, true, full,0));
  take(queue, 'I', 80, full.size());
  submit(queue, 90, false);
  take(queue, 'V', 90);
  HDRSHOT_CHECK(queue.take().isEmpty());
}

void invalid_video() {
  CastQueue queue;
  configure(queue);
  initial(queue);
  submit(queue, 3, false);
  HDRSHOT_CHECK(!queue.video(queue.video_plan(), 4, false, {},0));
  submit(queue, 5, false);
  queue.audio(1, 1, 6, marker_capture_us, pcm);
  take(queue, 'V', 3);
  take(queue, 'A', 6);
  const auto large = padded(true, maximum - header + 1);
  HDRSHOT_CHECK(!queue.video(queue.video_plan(), 7, true, large,0));
  submit(queue, 8, false);
  HDRSHOT_CHECK(queue.take().isEmpty());
  submit(queue, 9, true);
  take(queue, 'I', 9);
  HDRSHOT_CHECK(!queue.video(queue.video_plan(), 10, false, large,0));
  submit(queue, 11, false);
  HDRSHOT_CHECK(queue.take().isEmpty());
  queue.audio(1, 1, 12, marker_capture_us, pcm);
  submit(queue, 13, true);
  queue.close();
  HDRSHOT_CHECK(queue.take().isEmpty());
}
QJsonObject plan(int revision, int generation, int rate = 2000000, int fps = 30, bool refresh = false,
                 bool suspended = false, bool rebuild = false, bool probe = false) {
  return {{"op","video_plan"},{"revision",revision},{"generation",generation},{"target_bps",rate},
          {"peak_bps",rate},{"fps",fps},{"request_idr",refresh},{"suspended",suspended},
          {"rebuild",rebuild},{"probe",probe}};
}

QJsonObject for_profile(QJsonObject object, const QJsonValue& profile) {
  if (!profile.isUndefined()) object["video_profile"] = profile;
  return object;
}

QJsonObject moon_plan(QJsonObject object, int marker) {
  object["admission_revision"] = marker;
  return for_profile(std::move(object), sunshine);
}

void moonlight_admission_sequences() {
  CastQueue q;
  configure(q, false);
  const auto preflight = q.video_plan();
  HDRSHOT_CHECK(!preflight.moonlight && q.video(preflight, 0, true, idr, 0));
  take(q, 'I', 0);
  const auto take_local = [&](char kind, qint64 pts, quint64 marker, quint64 generation = 2) {
    const auto record = q.take_local();
    HDRSHOT_CHECK(record.size() > header && record.front() == kind);
    HDRSHOT_CHECK(qFromBigEndian<qint64>(record.constData()+1) == pts);
    HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData()+9) == generation);
    HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData()+17) == marker);
  };
  const auto start = plan(2,2,2000000,30,true);
  HDRSHOT_CHECK(!Access::change(q, start, true));
  HDRSHOT_CHECK(!Access::change(q, moon_plan(start, 1), true));
  HDRSHOT_CHECK(Access::change(q, moon_plan(start, 2), true));
  const auto a = q.video_plan();
  HDRSHOT_CHECK(a.moonlight && a.request_idr && a.admission_revision == 2);
  HDRSHOT_CHECK(!q.video(a, 100, false, picture, 2));
  HDRSHOT_CHECK(q.video(a, 101, true, idr, 2) && !q.video_plan().request_idr);
  take_local('i', 101, 2);

  HDRSHOT_CHECK(!Access::change(q, moon_plan(plan(3,2,2000000,30,true), 3), true));
  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(3,2), 3), true));
  const auto b = q.video_plan();
  HDRSHOT_CHECK(!b.request_idr && b.admission_revision == 3);
  HDRSHOT_CHECK(q.video(a, 102, false, picture, 2));
  take_local('v', 102, 2);

  HDRSHOT_CHECK(!Access::change(q, moon_plan(plan(4,2), 2), true));
  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(4,2), 4), true));
  const auto c = q.video_plan();
  HDRSHOT_CHECK(!c.request_idr && c.admission_revision == 4);
  HDRSHOT_CHECK(q.video(c, 103, false, picture, 2));
  HDRSHOT_CHECK(!q.video(b, 104, false, picture, 4));  // Cannot restamp B's frozen work.
  HDRSHOT_CHECK(q.video(b, 104, false, picture, 3));   // Actual B capture arrived after C's plan.
  HDRSHOT_CHECK(!q.video(b, 104, false, picture, 3));  // Late duplicate must not force an IDR.
  HDRSHOT_CHECK(!q.video(a, 105, false, picture, 2));  // B's accepted marker cannot regress.
  take_local('v', 103, 2);
  take_local('v', 104, 3);
  HDRSHOT_CHECK(!q.video_plan().request_idr);
  q.video_applied({3,2,2000000,2000000,30,104,CastVideoStatus::applied});
  q.video_applied({4,2,2000000,2000000,30,104,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q), "video_applied").isEmpty());
  q.video_applied({4,2,2000000,2000000,30,103,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q), "video_applied")["first_pts_us"] == 103);
  HDRSHOT_CHECK(q.video(c, 1000101, true, idr, 3));  // At the original deadline, B's static image stays B's.
  take_local('i', 1000101, 3);
  HDRSHOT_CHECK(q.video(c, 1000102, false, picture, 4));
  take_local('v', 1000102, 4);
  HDRSHOT_CHECK(!q.video(b, 1000103, false, picture, 4));  // B cannot use C's proof retrospectively.

  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(5,2,2500000,60), 4), true));
  const auto hot = q.video_plan();
  HDRSHOT_CHECK(!hot.request_idr && hot.admission_revision == 4);
  HDRSHOT_CHECK(q.video(c, 1000103, false, picture, 4));  // Before the new settings produce output.
  q.video_applied({5,2,2500000,2500000,60,1000103,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q), "video_applied").isEmpty());
  HDRSHOT_CHECK(q.video(hot, 1000104, false, picture, 4));
  HDRSHOT_CHECK(!q.video(c, 1000105, false, picture, 4));  // Hot settings already applied.
  q.video_applied({5,2,2500000,2500000,60,1000104,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q), "video_applied")["first_pts_us"] == 1000104);
  take_local('v', 1000103, 4);
  take_local('v', 1000104, 4);

  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(6,2,2500000,60), 6), true));
  const auto joining = q.video_plan();
  HDRSHOT_CHECK(!q.video(joining, 1000105, false, {}, 4) && q.video_plan().request_idr);
  HDRSHOT_CHECK(!q.video(joining, 1000106, false, picture, 4));
  HDRSHOT_CHECK(q.video(joining, 1000107, true, idr, 4) && !q.video_plan().request_idr);
  take_local('i', 1000107, 4);
  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(7,3,0,0,false,true), 0), true));
  HDRSHOT_CHECK(q.video_plan().suspended && !q.video(joining, 1000107, true, idr, 4));
  HDRSHOT_CHECK(Access::change(q, moon_plan(plan(8,4,2000000,30,true), 8), true));
  const auto resumed = q.video_plan();
  HDRSHOT_CHECK(!q.video(resumed, 1000108, true, idr, 4));
  HDRSHOT_CHECK(!q.video(resumed, 1000108, false, picture, 8));
  HDRSHOT_CHECK(q.video(resumed, 1000109, true, idr, 8));
  take_local('i', 1000109, 8, 4);
  q.close();
  HDRSHOT_CHECK(!q.video(resumed, 1000110, false, picture, 8) && q.take_local().isEmpty());
}

void unaligned_rates() {
  CastQueue q;
  HDRSHOT_CHECK(q.configure_video(3840,2160,CastPreference::quality,CastFrameRate::fps_60));
  Access::prepare(q);
  HDRSHOT_CHECK(!Access::change(q,plan(2,2,6666664,30,true)));
  auto wrong_peak = plan(2,2,6666000,30,true);
  wrong_peak["peak_bps"] = 6666664;
  HDRSHOT_CHECK(!Access::change(q,wrong_peak));
  HDRSHOT_CHECK(Access::change(q,plan(2,2,6666000,30,true)) && submit(q,0,true));
  for (const auto& [target,peak] : {std::pair{6666664u,6666664u}, {6666000u,6666664u}, {6666000u,0u}}) {
    q.video_applied({2,2,target,peak,30,0,CastVideoStatus::applied});
    HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  }
  q.video_applied({2,2,6666000,6666000,15,0,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  q.video_applied({2,2,6666000,6666000,30,0,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["first_pts_us"] == 0);
}

void forged_snapshot() {
  CastQueue q;
  configure(q,false);
  auto bad = q.video_plan();
  bad.target_bps -= 1000;
  HDRSHOT_CHECK(!q.video(bad,1000,true,idr,0));
  HDRSHOT_CHECK(q.video_plan().request_idr && submit(q,1,true));
  HDRSHOT_CHECK(Access::change(q,plan(3,1)));
  auto missing = q.video_plan();
  missing.revision = 2;  // Never issued.
  HDRSHOT_CHECK(!q.video(missing,2000,true,idr,0));
  auto wrong = q.video_plan();
  wrong.admission_revision = wrong.revision;
  HDRSHOT_CHECK(!q.video(wrong,2001,true,idr,wrong.admission_revision));
  wrong = q.video_plan();
  wrong.fps = 60;
  HDRSHOT_CHECK(!q.video(wrong,2002,true,idr,0));
  wrong = q.video_plan();
  wrong.peak_bps += 1000;
  HDRSHOT_CHECK(!q.video(wrong,2003,true,idr,0));
  wrong = q.video_plan();
  wrong.rebuild = true;
  HDRSHOT_CHECK(!q.video(wrong,2004,true,idr,0));
  wrong = q.video_plan();
  ++wrong.revision;
  HDRSHOT_CHECK(!q.video(wrong,2005,true,idr,0));
  HDRSHOT_CHECK(submit(q,2,true));
}

void late_revision() {
  CastQueue q;
  configure(q,false);
  HDRSHOT_CHECK(Access::change(q,plan(2,2,2000000,30,true)) && submit(q,1,true));
  const auto second = q.video_plan();
  HDRSHOT_CHECK(Access::change(q,plan(3,2,2000000,30,true)));
  const auto third = q.video_plan();
  HDRSHOT_CHECK(Access::change(q,plan(4,2,2000000,30,true)));
  HDRSHOT_CHECK(q.video(second,100,true,idr,2));
  HDRSHOT_CHECK(q.video(third,200,true,idr,3));  // In flight ahead of version 4.
  HDRSHOT_CHECK(!q.video(second,1000000,true,idr,2));
  HDRSHOT_CHECK(!q.video(third,1000001,true,idr,2));
  HDRSHOT_CHECK(q.video_plan().request_idr && submit(q,300,true));
  for (int pts : {1,100,200,300}) take(q,'I',pts,0,2);
  HDRSHOT_CHECK(q.take().isEmpty());
}

void first_success() {
  CastQueue q;
  configure(q,false);
  HDRSHOT_CHECK(submit(q,100,true) && submit(q,300,false));
  for (const auto pts : {200,300,99,301}) {
    q.video_applied({1,1,4000000,4000000,60,pts,CastVideoStatus::applied});
    HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  }
  for (int report = 0; report < 2; ++report) {
    q.video_applied({1,1,4000000,4000000,60,100,CastVideoStatus::applied});
    HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["first_pts_us"] == 100);
  }
}

void failed_first(bool count_limit) {
  CastQueue q;
  configure(q,false);
  if (count_limit) {
    for (int pts = 0; pts < 96; ++pts) HDRSHOT_CHECK(submit(q,pts,pts == 0));
  } else {
    HDRSHOT_CHECK(q.video(q.video_plan(),0,true,padded(true,maximum-header),0));
  }
  HDRSHOT_CHECK(Access::change(q,plan(2,1)));
  HDRSHOT_CHECK(!submit(q,1000000,false));  // A valid encode, but not enqueued.
  q.video_applied({2,1,2000000,2000000,30,1000000,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  HDRSHOT_CHECK(q.video_plan().request_idr && submit(q,100,true));
  q.video_applied({2,1,2000000,2000000,30,100,CastVideoStatus::applied});
  auto report = Access::controls(q,Access::Clock::now()+1s);
  HDRSHOT_CHECK(find(report,"video_applied")["first_pts_us"] == 100);
  const auto stats = find(report,"video_stats");
  HDRSHOT_CHECK(stats["frames"] == 2 && stats["bytes"] == int(picture.size()+idr.size()));
  take(q,'I',100);
}

void eviction_after_success() {
  CastQueue q;
  configure(q,false);
  HDRSHOT_CHECK(Access::change(q,plan(2,2,2000000,30,true)));
  for (int pts = 0; pts < 96; ++pts) HDRSHOT_CHECK(submit(q,pts,pts == 0));
  HDRSHOT_CHECK(!submit(q,96,false) && q.take_local().isEmpty());
  HDRSHOT_CHECK(q.video_plan().request_idr && q.video_plan().admission_revision == 2);
  HDRSHOT_CHECK(submit(q,97,true));
  q.video_applied({2,2,2000000,2000000,30,97,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  q.video_applied({2,2,2000000,2000000,30,0,CastVideoStatus::applied});
  const auto report = Access::controls(q,Access::Clock::now()+1s);
  HDRSHOT_CHECK(find(report,"video_applied")["first_pts_us"] == 0);
  HDRSHOT_CHECK(find(report,"video_stats")["frames"] == 98);
  take(q,'I',97,0,2);
}

void local_image(CastQueue& q, char kind, qint64 pts, quint64 generation, quint64 capture) {
  const auto record = q.take_local();
  const auto bytes = unit(kind == 'i');
  HDRSHOT_CHECK(record.size() == header + qsizetype(bytes.size()) && record.front() == kind);
  HDRSHOT_CHECK(qFromBigEndian<qint64>(record.constData()+1) == pts);
  HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData()+9) == generation);
  HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData()+17) == capture);
  HDRSHOT_CHECK(!std::memcmp(record.constData()+header,bytes.data(),bytes.size()));
}

// Mirror the worker's synthetic admission times. The native sender has
// already revalidated the static surface and rounded the output time up.
// The queue must keep each submission's own marker and audio evidence.
void moonlight_static_approval() {
  for (const qint64 delay : {100'000, 200'000}) {
    CastQueue q;
    configure(q);
    constexpr qint64 source = 500'000;
    const qint64 first = source + delay + 1;
    HDRSHOT_CHECK(Access::change(q, moon_plan(plan(2,2,2000000,30,true), 2), true));
    const auto a = q.video_plan();
    HDRSHOT_CHECK(q.video(a, source, true, idr, 2));
    local_image(q, 'i', source, 2, 2);

    HDRSHOT_CHECK(Access::change(q, moon_plan(plan(3,2), 3), true));
    const auto b = q.video_plan();
    HDRSHOT_CHECK(!q.video(a, first - 1, true, idr, 3));
    HDRSHOT_CHECK(q.video(a, first - 1, true, idr, 2));  // Queued before C.
    HDRSHOT_CHECK(Access::change(q, moon_plan(plan(4,2), 4), true));
    const auto c = q.video_plan();
    HDRSHOT_CHECK(!q.video(b, first, true, idr, 4));
    HDRSHOT_CHECK(q.video(b, first, true, idr, 3));  // In flight when C joined.
    HDRSHOT_CHECK(!q.video(a, first + 1, true, idr, 2));
    local_image(q, 'i', first - 1, 2, 2);
    local_image(q, 'i', first, 2, 3);

    const std::array<std::int16_t, 960> silence{};
    for (const auto floor : {first - 1, first}) {
      const auto pts = first + (floor < first ? 10'000 : 20'000);
      q.audio(2, 1, pts, floor, silence);
      const auto record = q.take_local();
      HDRSHOT_CHECK(record.size() == 9 + header + qsizetype(sizeof(silence)));
      HDRSHOT_CHECK(record.front() == 'a' && record[9] == 'A');
      HDRSHOT_CHECK(qFromBigEndian<qint64>(record.constData() + 1) == floor);
      HDRSHOT_CHECK(qFromBigEndian<qint64>(record.constData() + 10) == pts);
      HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData() + 18) == 2);
      HDRSHOT_CHECK(qFromBigEndian<quint64>(record.constData() + 26) == 1);
    }
    HDRSHOT_CHECK(q.video(c, first + 33'333, false, picture, 4));
    HDRSHOT_CHECK(q.video(c, first + 66'667, true, idr, 4));
    local_image(q, 'v', first + 33'333, 2, 4);
    local_image(q, 'i', first + 66'667, 2, 4);
    HDRSHOT_CHECK(q.take_local().isEmpty());
  }
}

struct QueueTrace final : CastTrace {
  bool enabled{true};
  std::array<std::uint64_t, std::size_t(CastMetric::count)> values{};

  bool active() const noexcept override { return enabled; }
  void add(CastMetric key, std::uint64_t value) noexcept override {
    if (enabled) values[std::size_t(key)] += value;
  }
  void peak(CastMetric key, std::uint64_t value) noexcept override {
    if (enabled) values[std::size_t(key)] = std::max((*this)[key], value);
  }
  void last(CastMetric key, std::uint64_t value) noexcept override { values[std::size_t(key)] = value; }
  std::uint64_t operator[](CastMetric key) const noexcept { return values[std::size_t(key)]; }
};

void trace_queue_pressure() {
  using M = CastMetric;
  CastQueue q;
  HDRSHOT_CHECK(!q.trace());
  auto trace = std::make_shared<QueueTrace>();
  Access::observe(q, trace);
  const auto& stats = *trace;
  configure(q);
  const auto before = q.video_plan();
  HDRSHOT_CHECK(q.trace() == trace && !submit(q, 0, false));
  HDRSHOT_CHECK(submit(q, 1, true));
  q.audio(1, 1, 2, marker_capture_us, pcm);
  for (int pts = 3; pts <= 96; ++pts) HDRSHOT_CHECK(submit(q, pts, pts == 70));
  HDRSHOT_CHECK(stats[M::queue_depth] == 95 && stats[M::queue_peak] == 95);
  // The oldest 69 packets include one PCM record and 68 video frames.
  HDRSHOT_CHECK(submit(q, 97, false));
  HDRSHOT_CHECK(stats[M::queue_in] == 96 && stats[M::queue_evict] == 68 && stats[M::queue_depth] == 28);
  HDRSHOT_CHECK(stats[M::queue_bytes] == 2 * idr.size() + 94 * picture.size());
  Access::age_front(q, 500ms);
  local_image(q, 'i', 70, 1, 0);
  HDRSHOT_CHECK(stats[M::queue_wait_max_us] >= 500000 && stats[M::queue_depth] == 27);
  q.audio(1, 1, 98, marker_capture_us, pcm);
  HDRSHOT_CHECK(Access::change(q, plan(2, 2, 2000000, 30, true, true, true, true)));
  HDRSHOT_CHECK(stats[M::queue_evict] == 95 && stats[M::queue_depth] == 0);
  HDRSHOT_CHECK(stats[M::probing] && stats[M::suspended] && stats[M::rebuild]);
  HDRSHOT_CHECK(submit(q, 99, true) && q.take_local().isEmpty());
  HDRSHOT_CHECK(!q.video(before, 100, true, idr, 0));
  HDRSHOT_CHECK(Access::change(q, plan(3, 3, 2000000, 30, true)));
  HDRSHOT_CHECK(submit(q, 101, true));
  q.audio(3, 1, 102, marker_capture_us, pcm);
  q.close();
  q.close();
  HDRSHOT_CHECK(stats[M::sink_in] == 100 && stats[M::queue_reject] == 2 && stats[M::queue_probe] == 1);
  HDRSHOT_CHECK(stats[M::queue_in] == 97 && stats[M::queue_out] == 1 && stats[M::queue_evict] == 96);
  HDRSHOT_CHECK(stats[M::queue_depth] == 0 && stats[M::queue_peak] == 95);
  HDRSHOT_CHECK(stats[M::queue_bytes] == 3 * idr.size() + 94 * picture.size());

  CastQueue no_restart;
  auto blocked = std::make_shared<QueueTrace>();
  Access::observe(no_restart, blocked);
  configure(no_restart, false);
  for (int i = 0; i < 96; ++i) HDRSHOT_CHECK(submit(no_restart, i, i == 0));
  HDRSHOT_CHECK(!submit(no_restart, 96, false) && no_restart.take().isEmpty());
  HDRSHOT_CHECK((*blocked)[M::queue_evict] == 96 && (*blocked)[M::queue_reject] == 1);
  HDRSHOT_CHECK((*blocked)[M::queue_depth] == 0 && (*blocked)[M::queue_peak] == 96);
}

void trace_plan_feedback() {
  using M = CastMetric;
  CastQueue q;
  auto trace = std::make_shared<QueueTrace>();
  Access::observe(q, trace);
  const auto& stats = *trace;
  trace->enabled = false;
  configure(q, false);
  HDRSHOT_CHECK(stats[M::width] == 1920 && stats[M::height] == 1080 && stats[M::revision] == 1);
  HDRSHOT_CHECK(stats[M::generation] == 1 && stats[M::plan_fps] == 60 && stats[M::target_bps] == 4000000);
  const CastVideoApplied initial{1, 1, 4000000, 4000000, 60, 0, CastVideoStatus::applied};
  q.video_applied(initial);  // No accepted frame yet.
  HDRSHOT_CHECK(stats[M::apply_status] == 0 && submit(q, 0, true) && stats[M::queue_depth] == 1);
  q.video_applied(initial);
  take(q, 'I', 0);
  HDRSHOT_CHECK(stats[M::queue_depth] == 0 && !stats[M::queue_in] && !stats[M::queue_out]);
  HDRSHOT_CHECK(stats[M::applied_fps] == 60 && stats[M::applied_bps] == 4000000 && !stats[M::applied_changes]);
  trace->enabled = true;
  HDRSHOT_CHECK(Access::change(q, plan(2, 1)) && Access::change(q, plan(2, 1)));
  HDRSHOT_CHECK(!Access::change(q, plan(3, 1, 123)));
  q.video_applied(initial);  // Old receipt after the new request.
  HDRSHOT_CHECK(stats[M::revision] == 2 && stats[M::plan_changes] == 1 && stats[M::target_bps] == 2000000);
  HDRSHOT_CHECK(stats[M::applied_revision] == 1 && stats[M::applied_bps] == 4000000);
  HDRSHOT_CHECK(submit(q, 1, false));
  const CastVideoApplied hot{2, 1, 2000000, 2000000, 30, 1, CastVideoStatus::applied};
  for (int i = 0; i < 2; ++i) {
    q.video_applied(hot);
    HDRSHOT_CHECK(find(Access::controls(q), "video_applied")["first_pts_us"] == 1);
  }
  HDRSHOT_CHECK(stats[M::applied_changes] == 1 && stats[M::applied_revision] == 2);
  HDRSHOT_CHECK(stats[M::apply_status] == 1 && stats[M::applied_generation] == 1);
  q.video_applied({2, 1, 1500000, 1500000, 15, -1, CastVideoStatus::configuration_failed});
  q.video_applied(hot);  // The failure must survive until controls() consumes it.
  q.video_applied({2, 1, 0, 0, 0, -1, CastVideoStatus::dropped});
  const auto controls = Access::controls(q, Access::Clock::now() + 1s);
  HDRSHOT_CHECK(find(controls, "video_applied")["status"] == "configuration_failed");
  HDRSHOT_CHECK(find(controls, "video_stats")["dropped"] == 1);
  HDRSHOT_CHECK(stats[M::applied_changes] == 2 && stats[M::apply_status] == 3);
  HDRSHOT_CHECK(stats[M::applied_bps] == 1500000 && stats[M::applied_fps] == 15);
  HDRSHOT_CHECK(stats[M::sink_in] == 1 && stats[M::queue_in] == 1 && stats[M::queue_bytes] == picture.size());
}

void admission_history() {
  CastQueue q;
  configure(q,false);
  const auto preflight = q.video_plan();
  HDRSHOT_CHECK(!preflight.admission_revision && submit(q,0,true));
  HDRSHOT_CHECK(!Access::options(q,mode)["plan"].toObject().contains("admission_revision"));
  local_image(q,'i',0,1,0);
  HDRSHOT_CHECK(Access::change(q,plan(2,2,2000000,60,true)));
  const auto a = q.video_plan();
  HDRSHOT_CHECK(a.admission_revision == 2 && !q.video(a,1000,true,idr,0));
  HDRSHOT_CHECK(submit(q,10,true));
  HDRSHOT_CHECK(!q.video(preflight,9999,true,idr,0) && !q.video_plan().request_idr);
  local_image(q,'i',10,2,2);
  for (int revision = 3; revision <= 40; ++revision) {
    HDRSHOT_CHECK(Access::change(q,plan(revision,2)));
    HDRSHOT_CHECK(q.video_plan().admission_revision == 2 && !q.video_plan().request_idr);
  }
  HDRSHOT_CHECK(Access::history(q) == 32);
  HDRSHOT_CHECK(!q.video(a,2000,true,idr,2) && q.video_plan().request_idr);
  HDRSHOT_CHECK(q.video_plan().admission_revision == 2);
  HDRSHOT_CHECK(Access::change(q,plan(41,2,2000000,30,true)));
  const auto b = q.video_plan();
  HDRSHOT_CHECK(b.admission_revision == 41);
  HDRSHOT_CHECK(Access::change(q,plan(42,2,1500000,15)));
  HDRSHOT_CHECK(q.video_plan().admission_revision == 41 && q.video_plan().request_idr);
  HDRSHOT_CHECK(q.video(q.video_plan(),20,true,idr,2));  // A outlived its plan history.
  HDRSHOT_CHECK(q.video_plan().request_idr);
  local_image(q,'i',20,2,2);
  q.video_applied({42,2,1500000,1500000,15,20,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["first_pts_us"] == 20);
  HDRSHOT_CHECK(Access::change(q,plan(43,2,1500000,15,true)));
  const auto c = q.video_plan();
  HDRSHOT_CHECK(c.admission_revision == 43 && !q.video(c,2001,true,idr,41));  // B never proved a surface.
  HDRSHOT_CHECK(!q.video(b,2002,true,idr,41));  // Version 42 already succeeded.
  HDRSHOT_CHECK(q.video(c,30,true,idr,2) && q.video_plan().request_idr);
  HDRSHOT_CHECK(!q.video(c,2003,false,picture,43));  // New surface needs an IDR.
  HDRSHOT_CHECK(q.video(c,40,true,idr,43) && !q.video_plan().request_idr);
  HDRSHOT_CHECK(!q.video(c,2004,true,idr,2) && !q.video(c,2005,true,idr,41));
  HDRSHOT_CHECK(q.video(c,50,false,picture,43));  // Snapshot still had the dynamic IDR bit set.
  local_image(q,'i',30,2,2);
  local_image(q,'i',40,2,43);
  local_image(q,'v',50,2,43);
  HDRSHOT_CHECK(q.take_local().isEmpty());
  const auto stats = find(Access::controls(q,Access::Clock::now()+1s),"video_stats");
  HDRSHOT_CHECK(stats["frames"] == 4 && stats["idr_pts_us"] == 40);
  HDRSHOT_CHECK(Access::change(q,plan(44,3,0,0,false,true)) && !q.video_plan().admission_revision);
  HDRSHOT_CHECK(Access::change(q,plan(45,4,1500000,15,true,true,true,true)));
  const auto probe = q.video_plan();
  HDRSHOT_CHECK(!probe.admission_revision && !q.video(probe,6000,true,idr,43));
  HDRSHOT_CHECK(!submit(q,50,true) && submit(q,60,true) && q.take_local().isEmpty());
  q.video_applied({45,4,1500000,1500000,15,61,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied").isEmpty());
  q.video_applied({45,4,1500000,1500000,15,60,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["first_pts_us"] == 60);
  HDRSHOT_CHECK(Access::change(q,plan(46,5,2000000,30,true)));
  const auto resumed = q.video_plan();
  HDRSHOT_CHECK(resumed.admission_revision == 46 && !Access::history(q));
  HDRSHOT_CHECK(!q.video(c,6001,true,idr,43) && !q.video(resumed,6002,true,idr,43));
  HDRSHOT_CHECK(!q.video(probe,6003,true,idr,0) && !q.video(resumed,6004,true,idr,0));
  HDRSHOT_CHECK(!submit(q,60,true) && submit(q,70,true));
  local_image(q,'i',70,5,46);
}

// Synthetic source and presentation clocks only. Distinct 10 ms stereo blocks
// at 48 kHz let us verify every sample, including both sides of admission.
void still_continuity() {
  for (const int fps : {15,30,60}) {
    CastQueue q;
    configure(q);
    HDRSHOT_CHECK(Access::change(q,plan(2,2,2000000,fps,true)));
    int audio_frames = 0, refreshes = 0;
    for (int tick = 0; tick < 1600; ++tick) {
      const qint64 pts = tick * 10000LL;
      if (tick == 350) HDRSHOT_CHECK(Access::change(q,plan(3,2,2000000,fps,true)));
      if (tick == 400) HDRSHOT_CHECK(Access::change(q,plan(4,2,1500000,fps)));
      const auto frozen = q.video_plan();
      HDRSHOT_CHECK(frozen.admission_revision == (tick < 350 ? 2u : 3u));
      if (tick % 50 == 0) {
        HDRSHOT_CHECK(q.video(frozen,pts,true,idr,2));  // Original protected surface only.
        if (tick == 350 || tick == 400) {
          q.video_applied({frozen.revision,2,frozen.target_bps,frozen.peak_bps,fps,pts,CastVideoStatus::applied});
          HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["first_pts_us"].toInteger() == pts);
        }
        local_image(q,'i',pts,2,2);
        ++refreshes;
      }
      HDRSHOT_CHECK(q.video_plan().request_idr == (tick >= 350));
      if ((tick >= 100 && tick < 700) || tick >= 900) {
        std::array<std::int16_t,960> block{};
        for (int sample = 0; sample < 480; ++sample) {
          block[std::size_t(2*sample)] = std::int16_t(tick);
          block[std::size_t(2*sample+1)] = std::int16_t(sample);
        }
        q.audio(2,1,pts,pts,block);
        const auto sound = q.take_local();
        HDRSHOT_CHECK(sound.size() == 9 + header + qsizetype(sizeof(block)));
        HDRSHOT_CHECK(sound.front() == 'a' && sound[9] == 'A');
        HDRSHOT_CHECK(qFromBigEndian<qint64>(sound.constData()+1) == pts);
        HDRSHOT_CHECK(qFromBigEndian<qint64>(sound.constData()+10) == pts);
        HDRSHOT_CHECK(qFromBigEndian<quint64>(sound.constData()+18) == 2);
        HDRSHOT_CHECK(qFromBigEndian<quint64>(sound.constData()+26) == 1);
        HDRSHOT_CHECK(!std::memcmp(sound.constData()+9+header,block.data(),sizeof(block)));
        audio_frames += 480;
      }
      HDRSHOT_CHECK(!Access::queued_bytes(q));
    }
    HDRSHOT_CHECK(audio_frames == 624000 && refreshes == 32);
    // Even after 12.5 s of waiting the first fresh image needs its own IDR.
    HDRSHOT_CHECK(submit(q,16000000,true) && !q.video_plan().request_idr);
    local_image(q,'i',16000000,2,3);
    HDRSHOT_CHECK(!q.video(q.video_plan(),19000000,true,idr,2));
    HDRSHOT_CHECK(submit(q,16100000,false));
    local_image(q,'v',16100000,2,3);
    HDRSHOT_CHECK(Access::change(q,plan(5,2,1500000,fps,true)));
    HDRSHOT_CHECK(q.video(q.video_plan(),16500000,true,idr,3));
    q.close();  // A scope interruption retires queued stills as well.
    HDRSHOT_CHECK(!submit(q,17000000,true) && q.take_local().isEmpty());
  }
}

void local_accounting() {
  constexpr auto sound_size = 9 + header + qsizetype(sizeof(pcm));
  for (const qsizetype excess : {0,1}) {
    CastQueue q;
    configure(q);
    const auto bytes = padded(true,maximum - header - std::size_t(sound_size - excess));
    HDRSHOT_CHECK(q.video(q.video_plan(),0,true,bytes,0));
    q.audio(1,1,3,2,pcm);
    HDRSHOT_CHECK(Access::queued_bytes(q) == qsizetype(maximum) - (excess ? sound_size - excess : 0));
    const auto image = q.take_local();
    HDRSHOT_CHECK(image.front() == 'i' && image.size() == qsizetype(bytes.size()) + header);
    const auto sound = q.take_local();
    HDRSHOT_CHECK(sound.size() == (excess ? 0 : sound_size) && !Access::queued_bytes(q));
  }
  CastQueue q;
  configure(q);
  auto active = plan(2,2,2000000,30,true);
  constexpr qint64 wide = 0x010203040506LL;
  active["revision"] = wide;
  HDRSHOT_CHECK(Access::change(q,active) && submit(q,0,true));
  local_image(q,'i',0,2,wide);
  q.audio(2,1,wide+1,-1,pcm);
  q.audio(2,1,wide+1,wide+2,pcm);
  HDRSHOT_CHECK(q.take_local().isEmpty() && !Access::queued_bytes(q));
  std::array<std::int16_t,1920> block{};
  q.audio(2,1,wide+1,wide,block);
  HDRSHOT_CHECK(Access::queued_bytes(q) == 3874);
  const auto local = q.take_local();
  HDRSHOT_CHECK(local.size() == 3874 && local.startsWith(QByteArray::fromHex("61000001020304050641")));
  HDRSHOT_CHECK(!Access::queued_bytes(q));
  q.audio(2,1,wide+2,wide,block);
  const auto measured = q.take();
  HDRSHOT_CHECK(measured.front() == 'A' && measured.size() == 3865 && !Access::queued_bytes(q));
  q.audio(2,1,wide+3,wide,block);
  HDRSHOT_CHECK(q.revoke_audio(1) && !Access::queued_bytes(q) && q.take_local().isEmpty());
}

void rates_and_startup() {
  struct Sample { int w, h, reference, floor; };
  for (const auto size : {Sample{1920,1080,4000000,1000000}, {3840,2160,8000000,2500000},
                          {1574,866,3243000,810000}, {320,180,1000000,500000}, {16384,16384,8000000,2500000}}) {
    for (auto rate : {CastFrameRate::fps_30, CastFrameRate::fps_60}) {
      for (auto pref : {CastPreference::smooth, CastPreference::quality}) {
        CastQueue q;
        HDRSHOT_CHECK(q.configure_video(size.w, size.h, pref, rate));
        HDRSHOT_CHECK(!q.configure_video(size.w, size.h, pref, rate));
        const auto first = q.video_plan();
        const auto expected = size.reference * (pref == CastPreference::quality ? 2 : 1);
        HDRSHOT_CHECK(first.revision == 1 && first.generation == 1 && first.request_idr);
        HDRSHOT_CHECK(!first.suspended && !first.rebuild && !first.probe && first.fps == int(rate));
        HDRSHOT_CHECK(first.target_bps == quint32(expected) && first.peak_bps == first.target_bps);
        auto media = mode;
        media.size = {size.w, size.h};
        Access::prepare(q);
        HDRSHOT_CHECK(Access::options(q, media).isEmpty());
        HDRSHOT_CHECK(submit(q, 0, true));
        const auto options = Access::options(q, media);
        HDRSHOT_CHECK(options["reference_bps"] == expected && options["floor_bps"] == size.floor);
        HDRSHOT_CHECK(options["media"].toObject()["audio"].toBool());
        HDRSHOT_CHECK(options["ceiling_fps"] == int(rate));
        HDRSHOT_CHECK(options["preference"] == (pref == CastPreference::quality ? "quality" : "smooth"));
        HDRSHOT_CHECK(options["version"] == 2 && !options.contains("stop_file"));
        media.chroma = 444;
        HDRSHOT_CHECK(Access::options(q, media).isEmpty());
        if (rate == CastFrameRate::fps_30) HDRSHOT_CHECK(!Access::change(q, plan(2, 1, size.floor, 60)));
        HDRSHOT_CHECK(!Access::change(q, plan(2, 1, size.floor - 8)));
        HDRSHOT_CHECK(Access::change(q, plan(2, 1, size.floor, 15)));
      }
    }
  }
  CastQueue q;
  for (auto w : {0,1,3,1919,16386})
    HDRSHOT_CHECK(!q.configure_video(w, 1080, CastPreference::smooth, CastFrameRate::fps_60));
  HDRSHOT_CHECK(!q.configure_video(1920,1080,CastPreference::quality,CastFrameRate(120)));
  HDRSHOT_CHECK(!q.configure_video(1920,1080,CastPreference(9),CastFrameRate::fps_30));
  q.close();
  HDRSHOT_CHECK(!q.configure_video(1920,1080,CastPreference::smooth,CastFrameRate::fps_30));
}

void plan_and_feedback() {
  CastQueue q;
  configure(q);
  const auto startup = q.video_plan();
  HDRSHOT_CHECK(submit(q, 0, true));
  take(q, 'I', 0);
  HDRSHOT_CHECK(!q.video_plan().request_idr);
  auto bad = plan(2, 1);
  for (const auto& value : {QJsonValue(0), QJsonValue(1.25), QJsonValue(true), QJsonValue(9007199254740992.)}) {
    bad["revision"] = value;
    HDRSHOT_CHECK(!Access::change(q, bad));
  }
  HDRSHOT_CHECK(!Access::change(q, plan(2,1,2000001)));
  HDRSHOT_CHECK(!Access::change(q, plan(2,2)));
  HDRSHOT_CHECK(!Access::change(q, plan(2,1,2000000,30,true,false,true)));
  HDRSHOT_CHECK(Access::change(q, plan(2,1,3000000,60)));
  const auto hot = q.video_plan();
  HDRSHOT_CHECK(!hot.request_idr && !hot.rebuild && !hot.suspended);
  // Same reference chain survives a hot rate change. Its old output cannot
  // be reported as the first successful result for the new plan.
  HDRSHOT_CHECK(q.video(startup, 1, false, picture,0));
  take(q, 'V', 1);
  q.video_applied({1,1,4000000,4000000,60,1,CastVideoStatus::applied});
  q.video_applied({2,1,3000000,3000000,60,1,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q), "video_applied").isEmpty());
  HDRSHOT_CHECK(submit(q,2,false));
  q.video_applied({2,1,3000000,3000000,60,2,CastVideoStatus::applied});
  q.video_applied({2,1,0,0,0,-1,CastVideoStatus::dropped});
  q.video_applied({2,1,0,0,0,-1,CastVideoStatus::dropped});
  HDRSHOT_CHECK(submit(q,3,false));
  const auto now = Access::Clock::now();
  auto report = Access::controls(q, now + 260ms);
  auto stats = find(report, "video_stats");
  const auto applied = find(report, "video_applied");
  HDRSHOT_CHECK(applied["status"] == "applied" && applied["first_pts_us"] == 2 && applied["revision"] == 2);
  HDRSHOT_CHECK(stats["generation"] == 1 && stats["revision"] == 2 && stats["frames"] == 2);
  HDRSHOT_CHECK(stats["bytes"] == int(2 * picture.size()) && stats["drop_streak"] == 2);
  HDRSHOT_CHECK(stats["dropped"] == 2 && stats["idr_pts_us"] == -1);
  HDRSHOT_CHECK(find(Access::controls(q,now + 499ms),"video_stats").isEmpty());
  q.audio(1,1,4,marker_capture_us,pcm);
  HDRSHOT_CHECK(Access::change(q, plan(3,2,2000000,30,true,false,true)));
  const auto rebuild = q.video_plan();
  HDRSHOT_CHECK(rebuild.request_idr && rebuild.rebuild && rebuild.generation == 2);
  HDRSHOT_CHECK(q.take().isEmpty());
  HDRSHOT_CHECK(!q.video(hot,4,true,idr,0));
  q.audio(1,1,5,marker_capture_us,pcm);
  HDRSHOT_CHECK(!submit(q,5,false) && q.take().isEmpty());
  HDRSHOT_CHECK(Access::change(q,plan(4,2)));
  HDRSHOT_CHECK(q.video_plan().request_idr);
  HDRSHOT_CHECK(q.video(rebuild,6,true,idr,3) && q.video_plan().request_idr);
  HDRSHOT_CHECK(submit(q,7,true) && !q.video_plan().request_idr);
  take(q,'I',6,0,2);
  take(q,'I',7,0,2);
  q.audio(1,1,8,marker_capture_us,pcm);
  q.audio(2,1,5,marker_capture_us,pcm);
  HDRSHOT_CHECK(q.take().isEmpty());
  q.audio(2,1,8,marker_capture_us,pcm);
  take(q,'A',8,0,2);
  HDRSHOT_CHECK(Access::change(q,plan(3,1)));
  HDRSHOT_CHECK(q.video_plan().revision == 4 && q.video_plan().generation == 2);
  HDRSHOT_CHECK(!Access::change(q,plan(5,1)));
  HDRSHOT_CHECK(Access::change(q,plan(5,3,0,0,false,true)));
  HDRSHOT_CHECK(q.video_plan().suspended && !submit(q,9,true));
  q.video_applied({5,3,0,0,0,-1,CastVideoStatus::suspended});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["status"] == "suspended");
  HDRSHOT_CHECK(Access::change(q,plan(6,4,1000000,15,true,true,true,true)));
  const auto probe = q.video_plan();
  HDRSHOT_CHECK(probe.suspended && probe.probe && submit(q,10,true));
  q.audio(4,1,11,marker_capture_us,pcm);
  HDRSHOT_CHECK(q.take().isEmpty());
  stats = find(Access::controls(q, Access::Clock::now() + 1s), "video_stats");
  HDRSHOT_CHECK(stats["frames"] == 1 && stats["bytes"] == int(idr.size()) && stats["idr_pts_us"] == 10);
  HDRSHOT_CHECK(Access::change(q,plan(7,5,1000000,15,true)));
  HDRSHOT_CHECK(!q.video(probe,11,true,idr,0));
  HDRSHOT_CHECK(!submit(q,12,false) && submit(q,13,true));
  take(q,'I',13,0,5);
  q.video_applied({7,5,0,0,0,-1,CastVideoStatus::configuration_failed});
  q.video_applied({7,5,1000000,1000000,15,13,CastVideoStatus::applied});
  HDRSHOT_CHECK(find(Access::controls(q),"video_applied")["status"] == "configuration_failed");
}

QByteArray framed(QByteArray payload) {
  QByteArray bytes(4,Qt::Uninitialized);
  qToBigEndian<quint32>(quint32(payload.size()),bytes.data());
  return bytes.append(payload);
}

const auto image_vector = QByteArray::fromHex(
    "000000354900000000000000010000000000000002000000000000000000000001400180000000014201800000000144018000000001260180");
const auto delta_vector = QByteArray::fromHex("000000205600000000000000020000000000000002000000000000000000000001020180");
const auto audio_vector = QByteArray::fromHex("0000001d410000000000000003000000000000000200000000000000040100ffff");
// Independently specified local framing. Source generation 2, capture
// revision 2 and an audio block that begins before its presentation time.
const auto local_image_vector = QByteArray::fromHex(
    "000000356900000000000000010000000000000002000000000000000200000001400180000000014201800000000144018000000001260180");
const auto local_delta_vector = QByteArray::fromHex("000000207600000000000000020000000000000002000000000000000200000001020180");
const auto local_audio_vector = QByteArray::fromHex(
    "00000026610000000000000002410000000000000003000000000000000200000000000000040100ffff");

int host_pipe_reader(bool control_first) {
#ifdef Q_OS_WIN
  _setmode(_fileno(stdin),_O_BINARY);
#endif
  QByteArray order;
  for (int record_count = 0; record_count < 10; ++record_count) {
    char prefix[4];
    const auto n = std::fread(prefix,1,4,stdin);
    if (n == 0 && std::feof(stdin)) return order == (control_first ? "Civa" : "ivaC") ? 0 : 1;
    if (n != 4) return 2;
    const auto size = qFromBigEndian<quint32>(prefix);
    if (!size || size > 4096) return 3;
    QByteArray data(qsizetype(size),Qt::Uninitialized);
    if (std::fread(data.data(),1,size,stdin) != size) return 4;
    if (data.front() == '{') {
      const auto o = QJsonDocument::fromJson(data).object();
      if (o["session"].toString().size() != 32) return 5;
      if (o["op"] == "video_stats") continue;
      if (o["op"] != "video_applied" || o["status"] != "applied" || o["first_pts_us"] != 1 ||
          o["generation"] != 2 || o["revision"] != 2 || o["fps"] != 30 ||
          o["target_bps"] != 2000000 || o["peak_bps"] != 2000000) return 6;
      order += 'C';
    } else {
      const auto bytes = framed(data);
      if (bytes != local_image_vector && bytes != local_delta_vector && bytes != local_audio_vector) return 7;
      order += data.front();
    }
  }
  return 8;
}

void real_host_pipe(bool control_first) {
  auto q = std::make_shared<CastQueue>();
  configure(*q,false);
  HDRSHOT_CHECK(Access::change(*q,plan(2,2,2000000,30,true)));
  q->audio_state(4,3,3);
  Access::ack(*q,reply(find(Access::controls(*q),"audio_state")));
  CastTransport host;
  Access::host(host,q);
  auto* child = Access::worker(host);
  child->start(QCoreApplication::applicationFilePath(),{"--host-reader",control_first ? "first" : "last"});
  HDRSHOT_CHECK(child->waitForStarted(3000));
  auto encode = [&] {
    HDRSHOT_CHECK(submit(*q,1,true) && submit(*q,2,false));
    const std::array<std::int16_t,2> samples{1,-1};
    q->audio(2,4,3,2,samples);
    q->video_applied({2,2,2000000,2000000,30,1,CastVideoStatus::applied});
  };
  if (control_first) {
    encode();
  } else {
    // This synchronous callback runs inside the real pump after its controls
    // snapshot and before its first media dequeue. No wall-clock race.
    Access::recovering(host);
    host.event_received = [&](const auto& event) {
      if (event["op"] == "audio_available") encode();
    };
  }
  Access::pump(host);
  Access::pump(host);
  child->closeWriteChannel();
  HDRSHOT_CHECK(child->waitForFinished(3000));
  HDRSHOT_CHECK(child->exitStatus() == QProcess::NormalExit && child->exitCode() == 0);
  HDRSHOT_CHECK(!host.process_running() && !cast_busy());
}

void wire_vectors() {
  CastQueue q;
  configure(q,false);
  HDRSHOT_CHECK(Access::change(q,plan(2,2,2000000,30,true)));
  q.audio_state(4,3,3);
  const auto state = find(Access::controls(q),"audio_state");
  HDRSHOT_CHECK(!state.contains("mask") && state["enabled"] == true && state["through"] == 3);
  Access::ack(q,reply(state));
  HDRSHOT_CHECK(submit(q,1,true));
  HDRSHOT_CHECK(submit(q,2,false));
  std::array<std::int16_t,2> sample{1,-1};
  q.audio(2,4,3,2,sample);
  sample.fill(0);
  HDRSHOT_CHECK(framed(q.take()) == image_vector);
  HDRSHOT_CHECK(framed(q.take()) == delta_vector);
  HDRSHOT_CHECK(framed(q.take()) == audio_vector);
  const std::array<std::int16_t,1> mono{9};
  q.audio(2,4,4,2,mono);
  q.audio(2,4,4,2,std::vector<std::int16_t>(1922,0));
  HDRSHOT_CHECK(q.take().isEmpty());
  q.audio(2,4,4,2,std::vector<std::int16_t>(1920,0));
  HDRSHOT_CHECK(q.take().size() == 3840 + header);
}

void random_access_validation() {
  CastQueue q;
  configure(q,false);
  for (int i : {4,11,18,25}) {
    auto malformed = idr;
    malformed[std::size_t(i)] = 0x2a;  // CRA is not an IDR.
    HDRSHOT_CHECK(!q.video(q.video_plan(),0,true,malformed,0));
  }
  HDRSHOT_CHECK(!q.video(q.video_plan(),0,true,picture,0));
  HDRSHOT_CHECK(!q.video(q.video_plan(),0,false,idr,0));
  HDRSHOT_CHECK(q.video_plan().request_idr && q.take().isEmpty());
  auto idr20 = idr;
  idr20[25] = 0x28;
  HDRSHOT_CHECK(q.video(q.video_plan(),0,true,idr20,0));
  HDRSHOT_CHECK(!q.video_plan().request_idr);
  HDRSHOT_CHECK(q.take().back() == char(0x80));
  const auto short_prefix = QByteArray::fromHex("000001400180000001420180000001440180000001260180");
  HDRSHOT_CHECK(q.video(q.video_plan(),1,true,{reinterpret_cast<const std::uint8_t*>(short_prefix.constData()),
                                              std::size_t(short_prefix.size())},0));
  HDRSHOT_CHECK(q.take().mid(header) == short_prefix);
}
constexpr int blocker_size = 8 * 1024 * 1024;

// The second process deliberately stops reading stdin after seeing 1. It must
// still observe 0 before draining the oversized record and finally an irrevocable 2.
int gate_reader(const QString& path) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly) || file.size() != 1) return 2;
  auto* mapped = file.map(0,1);
  if (!mapped) return 3;
  auto observe = [mapped](uchar expected) {
    const auto deadline = Access::Clock::now() + 4s;
    while (std::atomic_ref<uchar>(*mapped).load(std::memory_order_acquire) != expected) {
      if (Access::Clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return std::putchar('0' + expected) != EOF && !std::fflush(stdout);
  };
  if (!observe(0) || !observe(1) || !observe(0)) return 4;
  std::array<char,4096> block{};
  for (int n = 0; n < blocker_size; n += int(block.size()))
    if (std::fread(block.data(),1,block.size(),stdin) != block.size()) return 5;
  if (!observe(1) || !observe(2)) return 6;
  return file.unmap(mapped) ? 0 : 7;
}

void mapping_and_pressure() {
  QString path;
  {
    CastQueue q;
    configure(q,false);
    HDRSHOT_CHECK(submit(q,0,true));
    path = Access::options(q,mode)["gate"].toString();
    HDRSHOT_CHECK(!path.isEmpty() && QFile::exists(path));
#ifndef Q_OS_WIN
    const auto shared = QFileDevice::ReadGroup | QFileDevice::WriteGroup |
                        QFileDevice::ReadOther | QFileDevice::WriteOther;
    HDRSHOT_CHECK(!(QFile::permissions(path) & shared));
#endif
    QProcess worker;
    worker.start(QCoreApplication::applicationFilePath(),{"--gate-reader",path});
    HDRSHOT_CHECK(worker.waitForStarted(3000));
    auto read = [&](char expected) {
      HDRSHOT_CHECK(worker.bytesAvailable() || worker.waitForReadyRead(3000));
      HDRSHOT_CHECK(worker.read(1) == QByteArray(1,expected));
    };
    read('0');
    q.audio_state(1,0,1);
    const auto first = reply(find(Access::controls(q),"audio_state"));
    Access::ack(q, first);
    read('1');
    // A Windows overlapped write can stay incomplete until the reader resumes.
    // Verify delivery separately, then check for outstanding bytes under pressure.
    HDRSHOT_CHECK(worker.write("v",1) == 1);
    HDRSHOT_CHECK(!worker.bytesToWrite() || worker.waitForBytesWritten(1000));
    HDRSHOT_CHECK(worker.write(QByteArray(blocker_size - 1,'v')) == blocker_size - 1);
    worker.waitForBytesWritten(50);
    HDRSHOT_CHECK(worker.bytesToWrite() > 0);
    HDRSHOT_CHECK(q.revoke_audio(1));
    read('0');
    // No newer state or acknowledgement was needed to observe revocation.
    HDRSHOT_CHECK(!Access::permitted(q));
    q.audio_state(2,10000,2);
    const auto second = reply(find(Access::controls(q),"audio_state"));
    Access::ack(q,first);
    HDRSHOT_CHECK(!Access::permitted(q));
    Access::ack(q,second);
    read('1');
    q.close();
    Access::ack(q,second);
    q.audio_state(3,20000,1);
    HDRSHOT_CHECK(!Access::permitted(q) && !q.revoke_audio(3));
    read('2');
    HDRSHOT_CHECK(worker.state() == QProcess::NotRunning || worker.waitForFinished(3000));
    HDRSHOT_CHECK(worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 0);
    HDRSHOT_CHECK(worker.readAllStandardError().isEmpty());
  }
  HDRSHOT_CHECK(QThreadPool::globalInstance()->waitForDone(3000));
  HDRSHOT_CHECK(!QFile::exists(path));
}

void exact_acknowledgement() {
  CastQueue q;
  configure(q,false);
  HDRSHOT_CHECK(q.revoke_audio(0) && q.revoke_audio(0));
  const auto initial = find(Access::controls(q),"audio_state");
  HDRSHOT_CHECK(initial["revision"] == 0 && initial["through"] == 0 && initial["enabled"] == false);
  q.audio_state(1,0,1);
  const auto stale = reply(find(Access::controls(q),"audio_state"));
  HDRSHOT_CHECK(q.revoke_audio(1));
  Access::ack(q,stale);
  q.audio_state(1,0,1);
  HDRSHOT_CHECK(!Access::permitted(q));
  q.audio_state(2,0,2);
  const auto next = reply(find(Access::controls(q),"audio_state"));
  HDRSHOT_CHECK(next["revision"] == 2 && next["through"] == 1 && next["pts"] == 0);
  for (const auto field : {"pts","revision","through","enabled"}) {
    auto wrong = next;
    wrong[field] = 99;
    Access::ack(q,wrong);
    HDRSHOT_CHECK(!Access::permitted(q));
  }
  Access::ack(q,stale);
  Access::ack(q,reply(initial));
  HDRSHOT_CHECK(!Access::permitted(q));
  q.audio(1,2,0,marker_capture_us,pcm);  // No protected sync point yet.
  HDRSHOT_CHECK(submit(q,1,true));
  q.audio(1,2,2,marker_capture_us,pcm);
  HDRSHOT_CHECK(submit(q,3,false));
  take(q,'I',1);
  take(q,'V',3);
  HDRSHOT_CHECK(q.take().isEmpty());
  Access::ack(q,next);
  take(q,'A',2,0,1,2);
  q.audio(1,2,4,marker_capture_us,pcm);
  q.audio_state(3,5,3);  // Adding the second source must close the old mix too.
  HDRSHOT_CHECK(!Access::permitted(q) && q.take().isEmpty());
  const auto both = reply(find(Access::controls(q),"audio_state"));
  HDRSHOT_CHECK(both["enabled"] == true && both["through"] == 2 && !both.contains("mask"));
  Access::ack(q,both);
  HDRSHOT_CHECK(Access::permitted(q) && q.revoke_audio(1) && Access::permitted(q));
  q.audio(1,3,4,marker_capture_us,pcm);  // Before effective point.
  q.audio(1,2,7,marker_capture_us,pcm);  // Late conversion from the previous revision.
  HDRSHOT_CHECK(q.take().isEmpty());
  q.audio(1,3,5,marker_capture_us,pcm);
  take(q,'A',5,0,1,3);
  HDRSHOT_CHECK(q.revoke_audio(3));
  q.audio_state(4,7,0);
  const auto off = reply(find(Access::controls(q),"audio_state"));
  HDRSHOT_CHECK(off["enabled"] == false && off["through"] == 3);
  Access::ack(q,off);
  q.audio(1,4,8,marker_capture_us,pcm);
  HDRSHOT_CHECK(!Access::permitted(q) && q.take().isEmpty());
  q.audio_state(5,10,1);
  auto on = reply(find(Access::controls(q),"audio_state"));
  q.audio(1,5,10,marker_capture_us,pcm);
  Access::ack(q,on,Access::Clock::now() + 300ms);
  HDRSHOT_CHECK(Access::permitted(q) && q.take().isEmpty());  // No stale startup tail.
}

void revoke_race() {
  CastQueue q;
  configure(q);
  HDRSHOT_CHECK(submit(q,0,true));
  take(q,'I',0);
  std::promise<void> converted, resume;
  auto future = resume.get_future();
  auto delayed = std::async(std::launch::async, [&] {
    auto copy = pcm;
    converted.set_value();
    future.wait();
    q.audio(1,1,1000000,marker_capture_us,copy);
  });
  converted.get_future().wait();
  const bool revoked = q.revoke_audio(1);
  q.audio_state(2,10000,2);
  const auto active = find(Access::controls(q),"audio_state");
  if (!active.isEmpty()) Access::ack(q,reply(active));
  resume.set_value();
  delayed.get();
  HDRSHOT_CHECK(revoked && Access::permitted(q) && q.take().isEmpty());
  for (int i = 2; i < 130; ++i) {
    q.audio(1,quint64(i),i*10000,marker_capture_us,pcm);
    HDRSHOT_CHECK(q.revoke_audio(quint64(i)) && q.take().isEmpty());
    q.audio_state(quint64(i+1),(i+1)*10000,std::uint8_t((i%2)+1));
    auto ack = reply(find(Access::controls(q),"audio_state"));
    auto old = ack;
    old["revision"] = i;
    Access::ack(q,old);
    HDRSHOT_CHECK(!Access::permitted(q));
    Access::ack(q,ack);
    HDRSHOT_CHECK(Access::permitted(q));
    q.audio(1,quint64(i),(i+1)*10000,marker_capture_us,pcm);
    HDRSHOT_CHECK(q.take().isEmpty());
    q.audio(1,quint64(i+1),(i+1)*10000,marker_capture_us,pcm);
    take(q,'A',(i+1)*10000,0,1,quint64(i+1));
  }
}

void seal_and_timeout() {
  {
    CastQueue q;
    configure(q);
    q.audio_state(2,10,2);
    Access::ack(q,reply(find(Access::controls(q),"audio_state")));
    HDRSHOT_CHECK(Access::permitted(q) && q.revoke_audio(2));
    Access::ack(q,{{"op","sealed"},{"through",1}});  // Old positive receipt.
    Access::controls(q,Access::seal_deadline(q));
    HDRSHOT_CHECK(q.closed() && Access::unsafe(q));
  }
  {
    CastQueue q;
    configure(q);
    HDRSHOT_CHECK(q.revoke_audio(1));
    const auto deadline = Access::seal_deadline(q);
    Access::ack(q,{{"op","sealed"},{"through",1}},deadline-1ms);
    Access::controls(q,deadline+1s);
    HDRSHOT_CHECK(!q.closed() && !Access::permitted(q));
  }
  {
    auto q = std::make_shared<CastQueue>();
    configure(*q);
    CastTransport host;
    Access::host(host,q);
    QStringList events;
    host.event_received = [&](const auto& o) { events << o["reason"].toString(); };
    HDRSHOT_CHECK(q->revoke_audio(1));
    const auto deadline = Access::seal_deadline(*q);
    Access::ack(*q,{{"op","sealed"},{"through",0}});
    Access::ack(*q,{{"op","sealed"},{"through",2}});
    q->audio_state(2,1000,1);
    const auto prior = reply(find(Access::controls(*q),"audio_state"));
    HDRSHOT_CHECK(q->revoke_audio(2));
    q->audio_state(3,2000,2);
    const auto latest = reply(find(Access::controls(*q),"audio_state"));
    HDRSHOT_CHECK(Access::seal_deadline(*q) == deadline);
    Access::ack(*q,prior,deadline-1ms);
    HDRSHOT_CHECK(!Access::permitted(*q));
    Access::ack(*q,latest,deadline);
    HDRSHOT_CHECK(Access::unsafe(*q) && q->closed() && !Access::permitted(*q));
    Access::pump(host);
    HDRSHOT_CHECK(events == QStringList{"unsafe_audio"});
  }
  {
    auto q = std::make_shared<CastQueue>();
    configure(*q,false);
    CastTransport host;
    Access::host(host,q);
    QStringList events;
    host.event_received = [&](const auto& o) { events << o["op"].toString(); };
    const auto start = Access::Clock::now();
    q->audio_state(1,0,1);
    auto ack = reply(find(Access::controls(*q,start),"audio_state"));
    Access::ack(*q,ack,start+2s);
    HDRSHOT_CHECK(find(Access::controls(*q),"revoke")["through"] == 1);
    Access::pump(host);
    HDRSHOT_CHECK(events == QStringList{"audio_unavailable"});
    HDRSHOT_CHECK(!q->closed() && Access::unavailable(*q) && !Access::permitted(*q));
    q->audio_state(2,10,1);
    auto current = reply(find(Access::controls(*q),"audio_state"));
    current["session"] = "wrong";
    Access::event(host,current);
    HDRSHOT_CHECK(!Access::permitted(*q));
    current["session"] = Access::session(host);
    Access::event(host,current);
    HDRSHOT_CHECK(Access::permitted(*q) && events.size() == 2 && events.last() == "audio_available");
    host.stop();
    Access::event(host,current);
    HDRSHOT_CHECK(q->closed() && !Access::permitted(*q));
  }
}
QJsonObject approval(bool suspended = false) {
  return {{"op","approved"},{"media",description},{"protocol","tcp"},{"generation",2},
          {"revision",4},{"pts",3},{"enabled",true},{"suspended",suspended}};
}
QByteArray record(const QByteArray& fixture, quint64 generation, qint64 pts, quint64 revision = 0) {
  auto output = fixture.mid(4);
  qToBigEndian<qint64>(pts, output.data()+1);
  qToBigEndian<quint64>(generation, output.data()+9);
  qToBigEndian<quint64>(revision, output.data()+17);
  return output;
}

QNetworkAddressEntry ipv4(const QString& ip, int prefix = 24) {
  QNetworkAddressEntry result;
  result.setIp(QHostAddress(ip));
  result.setPrefixLength(prefix);
  return result;
}

lan::Adapter adapter(const QString& ip, int index, QNetworkInterface::InterfaceType type) {
  using I = QNetworkInterface;
  return {"en" + QString::number(index), "LAN", type, I::IsUp | I::IsRunning | I::CanBroadcast,
          true, {ipv4(ip)}, index};
}

void unicast_routes() {
  const auto wifi = adapter("10.43.1.8", 3, QNetworkInterface::Wifi);
  const auto wired = adapter("10.43.2.9", 7, QNetworkInterface::Ethernet);
  const lan::Local wireless{"10.43.1.8",24,3}, ethernet{"10.43.2.9",24,7};
  const auto absent = [](const QHostAddress&) {
    HDRSHOT_CHECK(false); // No peer to route when hosting.
    return QHostAddress{};
  };
  // Neither enumeration order nor the link technology conveys priority.
  for (const auto& list : {QList<lan::Adapter>{wired,wifi}, QList<lan::Adapter>{wifi,wired}}) {
    HDRSHOT_CHECK(lan::chooseFrom(list, {}, absent).ip.isEmpty());
    HDRSHOT_CHECK(lan::chooseFrom(list, {}, absent, {lan::namedPrimary(list, wired.name)}) == ethernet);
    HDRSHOT_CHECK(lan::chooseFrom(list, {}, absent, {lan::namedPrimary(list, wifi.name)}) == wireless);
  }
  HDRSHOT_CHECK(lan::chooseFrom({wired,adapter("10.43.3.7", 8, wired.type)}, {}, absent).ip.isEmpty());
  auto linkLocal = adapter("169.254.2.3", 3, QNetworkInterface::Wifi);
  linkLocal.addresses.front().setPrefixLength(16);
  HDRSHOT_CHECK(lan::chooseFrom({linkLocal}, {}, absent).ip == "169.254.2.3");
  HDRSHOT_CHECK(lan::chooseFrom({linkLocal,wired}, {}, absent) == ethernet);
  HDRSHOT_CHECK(lan::chooseFrom({wired,linkLocal}, {}, absent) == ethernet);
  linkLocal.addresses.append(ipv4(wireless.ip));
  HDRSHOT_CHECK(lan::chooseFrom({linkLocal}, {}, absent) == wireless);
  linkLocal.addresses.swapItemsAt(0,1);
  HDRSHOT_CHECK(lan::chooseFrom({linkLocal}, {}, absent) == wireless);

  for (const QString peer : {"10.43.99.6", "172.20.4.7", "192.168.67.12", "10.43.2.33",
                             "203.0.113.8", "100.64.0.2", "169.254.2.3", "223.255.255.254"}) {
    int queries = 0;
    const auto result = lan::chooseFrom({wifi,wired}, peer, [&](const QHostAddress& destination) {
      ++queries;
      HDRSHOT_CHECK(destination.toString() == peer);
      return QHostAddress(ethernet.ip);
    });
    HDRSHOT_CHECK(queries == 1 && result == ethernet);
  }
  const auto viaWifi = [&](const QHostAddress&) { return QHostAddress(wireless.ip); };
  HDRSHOT_CHECK(lan::chooseFrom({wired,wifi}, "10.43.1.12", viaWifi) == wireless);
  HDRSHOT_CHECK(lan::chooseFrom({wired,wifi}, "10.43.2.12", viaWifi) == wireless);
  HDRSHOT_CHECK(lan::chooseFrom({wired}, "10.43.2.12", viaWifi).ip.isEmpty());
  for (const QString source : {"", "0.0.0.0", "203.0.113.2", "10.43.8.8", "fd00::1"}) {
    const auto invalid = [&](const QHostAddress&) { return QHostAddress(source); };
    HDRSHOT_CHECK(lan::chooseFrom({wired,wifi}, "10.43.1.12", invalid).ip.isEmpty());
  }

  auto duplicate = adapter(wireless.ip, 6, wired.type);
  HDRSHOT_CHECK(lan::chooseFrom({wifi,duplicate}, "10.43.99.6", viaWifi).ip.isEmpty());
  duplicate.physicalLink = false;
  duplicate.label = "Virtual Ethernet";
  duplicate.flags = QNetworkInterface::IsUp | QNetworkInterface::IsRunning | QNetworkInterface::IsPointToPoint;
  HDRSHOT_CHECK(lan::chooseFrom({wifi,duplicate}, "10.43.99.6", viaWifi).ip.isEmpty());
  HDRSHOT_CHECK(lan::chooseFrom({wired,duplicate}, "10.43.99.6", viaWifi).index == 6);
  HDRSHOT_CHECK(lan::chooseFrom({wired,duplicate}, {}, absent) == ethernet);
  for (auto flag : {QNetworkInterface::IsUp, QNetworkInterface::IsRunning, QNetworkInterface::IsLoopBack}) {
    auto inactive = duplicate;
    inactive.flags.setFlag(flag, flag == QNetworkInterface::IsLoopBack);
    HDRSHOT_CHECK(lan::chooseFrom({inactive}, "10.43.99.6", viaWifi).ip.isEmpty());
    HDRSHOT_CHECK(lan::chooseFrom({inactive,wifi}, "10.43.99.6", viaWifi) == wireless);
  }
  duplicate.addresses.front().setPrefixLength(0);
  HDRSHOT_CHECK(lan::chooseFrom({duplicate,wifi}, "10.43.99.6", viaWifi).ip.isEmpty());
}

void primary_routes() {
  using I = QNetworkInterface;
  const auto wifi = adapter("10.43.1.8", 3, I::Wifi);
  const auto wired = adapter("10.43.1.9", 7, I::Ethernet);
  const lan::Local a{"10.43.1.8",24,3}, b{"10.43.1.9",24,7};
  const QList<lan::Adapter> both{wifi, wired};
  const auto host = [&](const QList<lan::DefaultRoute>& routes) {
    return lan::inspectFrom(both, {}, a.ip, routes);
  };
  // Two defaults on one NIC, a stale index, crossed costs, ties and a
  // 32-bit addition that would wrap to 2 and select the wrong interface.
  for (const auto& routes : {QList<lan::DefaultRoute>{{3,1,40},{7,10,20},{7,21,20},{9,1,1}},
                             QList<lan::DefaultRoute>{{7,21,20},{7,10,20},{3,1,40},{9,1,1}},
                             QList<lan::DefaultRoute>{{7,10,20},{3,0xffffffffu,3}}}) {
    const auto snapshot = host(routes);
    HDRSHOT_CHECK(snapshot.selected == b && snapshot.bound == a);
  }
  HDRSHOT_CHECK(host({{3,1,4},{7,0,20}}).selected == a);
  HDRSHOT_CHECK(host({{3,20,4},{7,4,20}}).selected.ip.isEmpty());
  HDRSHOT_CHECK(host({{3,20,4},{7,4,20}}).bound == a);
  HDRSHOT_CHECK(host({}).selected.ip.isEmpty() && host({}).bound == a);
  HDRSHOT_CHECK(host({lan::namedPrimary(both, "utun1")}).selected.ip.isEmpty());
  HDRSHOT_CHECK(host({lan::namedPrimary(both, wired.name)}).selected == b);

  auto other = wired;
  other.name = wifi.name;
  HDRSHOT_CHECK(!lan::namedPrimary({wifi,other}, wifi.name).index);
  HDRSHOT_CHECK(!lan::inspectFrom({wifi,other}, {}, {}, {{3}}).selected.index);
  other = wired;
  other.index = wifi.index;
  HDRSHOT_CHECK(!lan::inspectFrom({wifi,other}, {}, {}, {{3}}).selected.index);
  other = wired;
  other.addresses.append(ipv4("192.168.16.81"));
  const QList<lan::Adapter> aliases{wifi,other};
  const auto primary = [&](const QString& address) {
    return lan::inspectFrom(aliases, {}, b.ip, {lan::namedPrimary(aliases, other.name, address)});
  };
  HDRSHOT_CHECK(!primary({}).selected.index && primary({}).bound == b);
  HDRSHOT_CHECK(primary(a.ip).selected.ip.isEmpty());
  HDRSHOT_CHECK(primary(b.ip).selected == b);
  HDRSHOT_CHECK(primary("192.168.16.81").selected.ip == "192.168.16.81");
  HDRSHOT_CHECK(!lan::inspectFrom(aliases, {}, {}, {{7,0,1},{3,10,1}}).selected.index);
  HDRSHOT_CHECK(!lan::inspectFrom(aliases, {}, {}, {{7,1,2,b.ip},{7,1,2,"192.168.16.81"}}).selected.index);
  other.addresses.swapItemsAt(0,1);
  HDRSHOT_CHECK(lan::inspectFrom({other}, {}, {}, {{7,0,0,b.ip}}).selected == b);
  HDRSHOT_CHECK(!lan::inspectFrom({other}, {}, {}).selected.index);
}

void local_continuity() {
  using I = QNetworkInterface;
  const auto wifi = adapter("10.43.1.8", 3, I::Wifi);
  const auto wired = adapter("10.43.2.9", 7, I::Ethernet);
  const lan::Local a{"10.43.1.8",24,3}, b{"10.43.2.9",24,7};
  const auto bound = [&](const lan::Adapter& other) {
    return lan::inspectFrom({wifi,other}, {}, a.ip, {{7}});
  };
  auto other = wired;
  other.addresses = {ipv4(a.ip)};
  HDRSHOT_CHECK(!bound(other).selected.index && !bound(other).bound.index);
  other.physicalLink = false;
  other.addresses.front().setPrefixLength(0);
  HDRSHOT_CHECK(!bound(other).selected.index && !bound(other).bound.index);
  other.flags.setFlag(I::IsRunning, false);
  HDRSHOT_CHECK(bound(other).selected == a && bound(other).bound == a);
  other = wired;
  other.label = "Virtual Network";
  HDRSHOT_CHECK(bound(other).selected == a);
  other = wired;
  other.unavailable.append(QHostAddress(b.ip));
  HDRSHOT_CHECK(bound(other).selected == a);
  HDRSHOT_CHECK(!lan::inspectFrom({other}, {}, b.ip).bound.index);
  other = wired;
  other.addresses.front().setAddressLifetime(QDeadlineTimer(0), QDeadlineTimer(0));
  HDRSHOT_CHECK(bound(other).selected == a);
  other = wired;
  other.addresses.front().setPrefixLength(0);
  HDRSHOT_CHECK(bound(other).selected == a);
  for (const QString bad : {"10.43.2.255", "10.43.2.0", "127.0.0.1", "0.0.0.0", "ff02::1"})
    HDRSHOT_CHECK(bound(adapter(bad, 7, I::Ethernet)).selected == a);

  auto changed = adapter(a.ip, 9, I::Ethernet);
  changed.addresses.front().setPrefixLength(23);
  const lan::Local renewed{a.ip,23,9};
  const auto moved = lan::inspectFrom({changed,wired}, {}, a.ip, {{7}});
  HDRSHOT_CHECK(moved.selected == b && moved.bound == renewed);
  HDRSHOT_CHECK(lan::neighbor(a, moved.bound).changed); // Dial still checks the full tuple.
  const auto lost = lan::inspectFrom({wired}, {}, a.ip);
  HDRSHOT_CHECK(lost.selected == b && !lost.bound.index);
  const auto apipa = adapter("169.254.1.8", 9, I::Wifi);
  auto normal = lan::inspectFrom({wired,apipa}, {}, "169.254.1.8", {{9}});
  HDRSHOT_CHECK(normal.selected == b && normal.bound.index == 9);

  // A viewer can have an explicit route through a tunnel. An established
  // connection checks its own source and peer, never the new host default.
  const QString remote = "198.51.100.7";
  changed.physicalLink = false;
  changed.flags = I::IsUp | I::IsRunning | I::IsPointToPoint;
  const auto view = lan::inspectFrom({changed,wired}, remote, a.ip, {{7}});
  HDRSHOT_CHECK(!view.selected.index && view.bound == renewed);
  HDRSHOT_CHECK(!lan::inspectFrom({changed,wired}, {}, a.ip, {{7}}).bound.index);
  for (const QString& invalid : {b.ip, a.ip, QString("10.43.0.0"), QString("10.43.1.255"),
                                QString("10.43.2.255"), QString("127.0.0.1")})
    HDRSHOT_CHECK(!lan::inspectFrom({changed,wired}, invalid, a.ip).bound.index);
  HDRSHOT_CHECK(!lan::inspectFrom({changed,wifi}, remote, a.ip).bound.index);
  HDRSHOT_CHECK(!lan::inspectFrom({wired}, remote, a.ip).bound.index);
}

void endpoint_prefixes() {
  for (const QString ip : {"203.0.113.8", "100.64.0.2", "169.254.2.3"}) {
    const auto nic = adapter(ip, 3, QNetworkInterface::Wifi);
    const auto lookup = [&](const QHostAddress&) { return QHostAddress(ip); };
    HDRSHOT_CHECK(lan::chooseFrom({nic}, {}, lookup).ip == ip);
    HDRSHOT_CHECK(lan::chooseFrom({nic}, "198.51.100.1", lookup).ip == ip);
  }
  for (const int prefix : {31, 32}) {
    auto nic = adapter("203.0.113.8", 7, QNetworkInterface::Ethernet);
    nic.addresses = {ipv4("203.0.113.8", prefix)};
    nic.addresses.front().setBroadcast(QHostAddress("203.0.113.9"));
    const auto lookup = [](const QHostAddress&) { return QHostAddress("203.0.113.8"); };
    const lan::Local expected{"203.0.113.8",prefix,7};
    HDRSHOT_CHECK(lan::chooseFrom({nic}, {}, lookup) == expected);
    HDRSHOT_CHECK(lan::chooseFrom({nic}, "203.0.113.9", lookup) == expected);
    HDRSHOT_CHECK(lan::chooseFrom({nic}, "203.0.113.8", lookup).ip.isEmpty());
  }
}

void reject_non_peers() {
  auto nic = adapter("10.43.1.8", 3, QNetworkInterface::Wifi);
  auto other = adapter("10.43.2.9", 7, QNetworkInterface::Ethernet);
  other.physicalLink = false;
  other.addresses.append(ipv4("10.43.4.7", 23));
  nic.addresses.append(ipv4("10.43.8.129", 25));
  int queries = 0;
  const auto lookup = [&](const QHostAddress&) { ++queries; return QHostAddress("10.43.1.8"); };
  for (const QString peer : {"10.43.1.8", "10.43.8.129", "10.43.2.9", "10.43.4.7",
                             "10.43.1.0", "10.43.1.255", "10.43.8.128", "10.43.8.255",
                             "10.43.4.0", "10.43.5.255", "127.0.0.1", "127.42.3.8",
                             "0.0.0.0", "0.4.3.2", "224.0.0.1", "240.1.2.3",
                             "255.255.255.255", "fd00::1", "::ffff:10.43.99.6", "10.5", "example.test"})
    HDRSHOT_CHECK(lan::chooseFrom({nic,other}, peer, lookup).ip.isEmpty());
  HDRSHOT_CHECK(queries == 0);
  // This is a host in the known /23, not its directed broadcast.
  HDRSHOT_CHECK(lan::chooseFrom({nic,other}, "10.43.4.255", lookup).index == 3);
  HDRSHOT_CHECK(queries == 1);
}

QString route_invite(const lan::Local& target) {
  return QStringLiteral("SSC2-%1-15000-16000-1920x1080-8-420-709-1-").arg(target.ip) +
         QString(32,'a') + '-' + QString(64,'b') + '-' + QString(64,'c');
}

void route_after_prepare() {
  const lan::Local a{"10.20.30.4",24,3}, b{"172.16.1.8",23,7};
  for (bool host : {false,true}) for (bool available : {false,true}) {
    auto q = std::make_shared<CastQueue>();
    CastTransport t;
    if (host) {
      Access::host(t,q,false);
      Access::bind(t,a,description);
    } else Access::viewer(t,true,description);
    const QString peer = host ? QString{} : QStringLiteral("192.168.7.31");
    QStringList lookups, events;
    Access::preparing_route(t,a,peer,[&](const QString& destination) {
      lookups.append(destination);
      return available ? b : lan::Local{};
    });
    t.event_received = [&](const auto& event) {
      events << (event["op"] == "end" ? event["reason"] : event["op"]).toString();
    };
    HDRSHOT_CHECK(Access::address(t) == a && Access::remaining(t) > 29000);
    auto initialized = Access::prepare(t);
    initialized["op"] = "initialized";
    Access::event(t,initialized);
    HDRSHOT_CHECK(lookups == QStringList{peer} && !Access::initializing(t) && Access::inflight(t).isEmpty());
    if (!available) {
      HDRSHOT_CHECK(events == QStringList{"failed"} && Access::remaining(t) == -1);
      HDRSHOT_CHECK(!host || q->closed());
      Access::event(t,initialized);
      HDRSHOT_CHECK(lookups.size() == 1 && events.size() == 1);
      continue;
    }
    HDRSHOT_CHECK(events.isEmpty() && Access::address(t) == b);
    HDRSHOT_CHECK(Access::remaining(t) > 11000 && Access::remaining(t) <= 12000);
    if (host) {
      Access::event(t,{{"op","ready"},{"session",Access::session(t)},{"invite",route_invite(b)}});
      HDRSHOT_CHECK(events == QStringList{"ready"} && Access::remaining(t) == -1 && !q->closed());
    } else {
      Access::event(t,{{"op","waiting"},{"protocol","tcp"}});
      HDRSHOT_CHECK(events == QStringList{"waiting"} && Access::remaining(t) > 49000);
    }
    t.stop();
    HDRSHOT_CHECK(Access::remaining(t) == -1 && lookups.size() == 1);
  }
}

void host_route_changes() {
  const lan::Local a{"10.20.30.4", 24, 3}, b{"10.20.30.5", 24, 7}, c{"172.16.1.8", 24, 4};
  const lan::Local refreshed{a.ip, 25, 5};
  auto source = std::make_shared<CastQueue>();
  CastTransport t;
  Access::host(t, source);
  const auto start = Access::bind(t, a, description);
  HDRSHOT_CHECK(start["ip"] == a.ip && start["prefix"] == 24 && start["index"] == 3);
  QStringList delivered;
  t.event_received = [&](const auto& event) {
    delivered.append(event["op"] == "invitation"
        ? parse_cast_invitation(event["invite"].toString()).second
        : event["reason"].toString());
  };
  auto reply = [&](qint64 serial, const lan::Local& target) {
    return QJsonObject{{"op","rebound"}, {"session", Access::session(t)}, {"serial",serial},
        {"invite", route_invite(target)}};
  };
  HDRSHOT_CHECK(Access::check(t, {a,a}) && Access::check(t, {{},a}));
  HDRSHOT_CHECK(!Access::check(t, {b,a}));
  HDRSHOT_CHECK(Access::remaining(t) > 11000 && Access::remaining(t) <= 12000);
  const auto first = Access::inflight(t);
  HDRSHOT_CHECK(first["op"] == "rebind" && first["session"] == Access::session(t) &&
                first["serial"] == 1 && first["ip"] == b.ip && first["prefix"] == 24 &&
                first["index"] == 7 && Access::address(t) == a);
  // Rapid changes, duplicates and out-of-session responses cannot publish or
  // replace the in-flight address. The last successful binding stays current.
  HDRSHOT_CHECK(!Access::check(t, {c,a}) && !t.invitation_current());
  auto foreign = reply(1,b);
  foreign["session"] = QString(32,'f');
  Access::event(t,foreign);
  Access::event(t,reply(2,c));
  HDRSHOT_CHECK(delivered.isEmpty() && Access::inflight(t) == first && Access::remaining(t) > 11000);
  Access::event(t,reply(1,b));
  Access::event(t,reply(1,b));
  HDRSHOT_CHECK(delivered == QStringList{b.ip} && Access::address(t) == b && Access::remaining(t) == -1);
  HDRSHOT_CHECK(!Access::check(t,{a,b}));
  Access::event(t,reply(1,b));
  Access::event(t,{{"op","retained"},{"session",Access::session(t)},{"serial",2}});
  HDRSHOT_CHECK(Access::address(t) == b && Access::inflight(t).isEmpty() && Access::remaining(t) == -1);
  HDRSHOT_CHECK(!Access::check(t,{a,b}) && Access::inflight(t).isEmpty());
  HDRSHOT_CHECK(Access::check(t,{b,b}));
  Access::lifted(t);
  HDRSHOT_CHECK(!Access::check(t,{a,b}));
  Access::event(t,reply(3,a));
  HDRSHOT_CHECK(Access::check(t,{a,a}));
  HDRSHOT_CHECK(!Access::check(t,{refreshed,refreshed}));
  Access::event(t,reply(4,refreshed));
  HDRSHOT_CHECK(Access::address(t) == refreshed && Access::check(t,{refreshed,refreshed}));
  HDRSHOT_CHECK(!Access::check(t,{c,{}}));
  Access::event(t,reply(5,c));
  HDRSHOT_CHECK(!source->closed() && delivered == QStringList({b.ip, a.ip, a.ip, c.ip}));
  HDRSHOT_CHECK(!Access::check(t,{{},{}}) && source->closed() && delivered.last() == "lost");
  Access::event(t, reply(5,c));
  HDRSHOT_CHECK(delivered.size() == 5 && Access::inflight(t).isEmpty());

  for (const bool wrong_address : {false,true}) {
    auto q = std::make_shared<CastQueue>();
    CastTransport invalid;
    Access::host(invalid,q);
    Access::bind(invalid,a,description);
    HDRSHOT_CHECK(!Access::check(invalid,{b,a}));
    auto item = reply(1,wrong_address ? a : b);
    item["session"] = Access::session(invalid);
    if (!wrong_address) item["invite"] = item["invite"].toString().replace("1920x1080","1280x720");
    Access::event(invalid,item);
    HDRSHOT_CHECK(q->closed() && Access::inflight(invalid).isEmpty());
  }
  CastTransport viewer;
  Access::viewer(viewer,true,description);
  Access::bind(viewer,a,description);
  QString end;
  viewer.event_received = [&](const auto& event) { end = event["reason"].toString(); };
  Access::check(viewer,{b,refreshed});
  HDRSHOT_CHECK(end.isEmpty() && Access::inflight(viewer).isEmpty());
  Access::check(viewer,{b,{}});
  HDRSHOT_CHECK(end == "failed");
}

void host_route_retries() {
  const lan::Local a{"10.20.30.4",24,3}, b{"10.20.30.5",24,7}, c{"172.16.1.8",24,4};
  for (const auto& bound : {a,lan::Local{}}) {
    auto source = std::make_shared<CastQueue>();
    CastTransport t;
    Access::host(t,source);
    Access::bind(t,a,description);
    QStringList events;
    t.event_received = [&](const auto& event) { events << event["op"].toString(); };
    HDRSHOT_CHECK(!Access::check(t,{b,a}));
    Access::event(t,{{"op","retained"},{"session",Access::session(t)},{"serial",1}});
    HDRSHOT_CHECK(!Access::check(t,{b,a}) && Access::inflight(t).isEmpty());
    HDRSHOT_CHECK(!Access::check(t,{c,bound}));
    const auto next = Access::inflight(t);
    HDRSHOT_CHECK(next["ip"] == c.ip && next["serial"] == 2 && !source->closed());
    if (bound.ip.isEmpty()) {
      Access::event(t,{{"op","rebound"},{"session",Access::session(t)},{"serial",2},{"invite",route_invite(c)}});
      HDRSHOT_CHECK(events == QStringList{"invitation"} && Access::check(t,{c,c}));
    } else {
      // Alternating two failing candidates cannot bypass either cooldown.
      Access::event(t,{{"op","retained"},{"session",Access::session(t)},{"serial",2}});
      HDRSHOT_CHECK(!Access::check(t,{b,a}) && !Access::check(t,{c,a}) && Access::inflight(t).isEmpty());
      const lan::Local revised{b.ip,25,9};
      HDRSHOT_CHECK(!Access::check(t,{revised,a}) && Access::inflight(t)["serial"] == 3);
      Access::event(t,{{"op","rebound"},{"session",Access::session(t)},{"serial",3},{"invite",route_invite(revised)}});
      HDRSHOT_CHECK(events == QStringList{"invitation"} && Access::check(t,{revised,revised}));
    }
    HDRSHOT_CHECK(!source->closed() && Access::remaining(t) == -1);
  }
}

void host_route_timeout() {
  const lan::Local a{"10.20.30.4",24,3}, b{"10.20.30.5",24,7};
  enum class End { timeout, stop, closed };
  for (auto end : {End::timeout, End::stop, End::closed}) {
    auto source = std::make_shared<CastQueue>();
    CastTransport t;
    Access::host(t,source);
    Access::bind(t,a,description);
    QStringList events;
    t.event_received = [&](const auto& event) { events << event["reason"].toString(); };
    HDRSHOT_CHECK(!Access::check(t,{b,a}) && Access::remaining(t) > 11000);
    Access::shorten(t);
    Access::event(t,{{"op","retained"},{"session",Access::session(t)},{"serial",2}});
    HDRSHOT_CHECK(!Access::check(t,{b,a}) && Access::inflight(t)["serial"] == 1);
    if (end == End::stop) t.stop();
    if (end == End::closed) source->close();
    QEventLoop loop;
    QTimer::singleShot(40,Qt::PreciseTimer,&loop,&QEventLoop::quit);
    loop.exec();
    HDRSHOT_CHECK(Access::remaining(t) == -1 && Access::inflight(t).isEmpty() && source->closed());
    Access::event(t,{{"op","rebound"},{"session",Access::session(t)},{"serial",1},{"invite",route_invite(b)}});
    HDRSHOT_CHECK(!Access::check(t,{b,a}) && Access::inflight(t).isEmpty() && Access::address(t) == a);
    HDRSHOT_CHECK(events == (end == End::timeout ? QStringList{"lost"} : QStringList{}));
  }
}

void neighbor_routes() {
  const lan::Local pinned{"10.43.1.8",24,3};
  const auto stable = lan::neighbor(pinned, pinned);
  HDRSHOT_CHECK(!stable.changed && !stable.resolved);
  for (const auto& current : {lan::Local{}, lan::Local{pinned.ip,24,7},
                              lan::Local{pinned.ip,23,3}, lan::Local{"10.43.1.7",24,3}}) {
    const auto changed = lan::neighbor(pinned, current);
    HDRSHOT_CHECK(changed.changed && !changed.resolved);
  }
}

void invitations() {
  const auto tail = "-" + QString(32,'a') + "-" + QString(64,'b') + "-" + QString(64,'c');
  const auto modern = "SSC2-192.168.0.1-1024-65535-1920x1080-8-420-709-1" + tail;
  const auto legacy = "SSC1-10.0.0.1-0-1234-1920x1080-8-444-p3-0" + tail;
  HDRSHOT_CHECK(parse_cast_invitation(modern).second == "192.168.0.1");
  HDRSHOT_CHECK(parse_cast_invitation("SeriousShot  10.0.0.1  " + legacy).second == "10.0.0.1");
  auto hdr = modern;
  hdr.replace("8-420-709","10-420-pq");
  HDRSHOT_CHECK(!parse_cast_invitation(hdr).first.isEmpty());
  const auto invalid = [&](const QString& from, const QString& to) {
    auto value = modern;
    value.replace(from,to);
    HDRSHOT_CHECK(parse_cast_invitation(value).second.isEmpty());
  };
  invalid("SSC2","SSC3");
  invalid("420","444");
  invalid("709-1","709-0");
  invalid("709","p3");
  invalid("709","pq");
  invalid("1920x","1919x");
  invalid("1080","16386");
  invalid("1024","1023");
  invalid("65535","65536");
  invalid("1024-65535","0-0");
  for (const QString ip : {"0.9.8.7", "127.0.0.1", "224.0.0.1", "255.255.255.255",
                           "192.168.00.1", "192.168.0.256", "fd00::1"})
    invalid("192.168.0.1",ip);
  for (const QString ip : {"203.0.113.8", "100.64.0.2", "169.254.2.3", "223.255.255.254"}) {
    auto value = modern;
    value.replace("192.168.0.1",ip);
    HDRSHOT_CHECK(parse_cast_invitation(value).second == ip);
  }
  HDRSHOT_CHECK(parse_cast_invitation("SeriousShot  10.0.0.1  " + modern).first.isEmpty());
}

void invitations_and_legacy() {
  invitations();
  CastTransport viewer;
  auto media = description;
  media["chroma"] = 444;
  media["color"] = "p3";
  Access::viewer(viewer,false,media);
  QList<CastPacket> packets;
  viewer.packet_received = [&](auto p) { packets.append(p); };
  Access::event(viewer,{{"op","waiting"},{"protocol","tcp"}});
  Access::event(viewer,{{"op","approved"},{"media",media},{"protocol","tcp"}});
  auto key = image_vector.mid(4);
  key.remove(9,16);
  Access::inject(viewer,key);
  auto sound = audio_vector.mid(4);
  sound.remove(9,16);
  Access::inject(viewer,sound);
  HDRSHOT_CHECK(packets.size() == 2 && !viewer.dynamic());
  HDRSHOT_CHECK(!packets[0].generation && !packets[1].audio_revision && packets[1].data.size() == 4);
  Access::event(viewer,{{"op","audio"},{"enabled",false}});
  Access::inject(viewer,sound);
  HDRSHOT_CHECK(packets.size() == 2 && !viewer.playback_state().audio);
  viewer.playback({0,1,1,1,0,0});
  HDRSHOT_CHECK(!Access::sequence(viewer));
}

void viewer_generations() {
  CastTransport viewer;
  Access::viewer(viewer,true,description);
  QList<CastPacket> packets;
  QStringList events;
  viewer.packet_received = [&](auto p) { packets.append(p); };
  viewer.event_received = [&](const auto& obj) { events << obj["op"].toString(); };
  Access::event(viewer,{{"op","waiting"},{"protocol","tcp"}});
  const auto expiry = Access::remaining(viewer);
  HDRSHOT_CHECK(expiry > 49000 && expiry <= 50000);
  Access::event(viewer,{{"op","deferred"}});
  Access::event(viewer,{{"op","pending"}});
  HDRSHOT_CHECK(Access::remaining(viewer) <= expiry);
  Access::event(viewer,approval());
  HDRSHOT_CHECK(viewer.dynamic() && viewer.playback_state().audio && viewer.playback_state().generation == 2);
  Access::inject(viewer,audio_vector.mid(4));  // Still awaiting this viewer's first IDR.
  Access::inject(viewer,image_vector.mid(4));
  Access::inject(viewer,delta_vector.mid(4));
  Access::inject(viewer,audio_vector.mid(4));
  HDRSHOT_CHECK(packets.size() == 3 && packets[2].kind == 'A' && packets[2].audio_revision == 4);
  HDRSHOT_CHECK(packets[0].generation == 2 && packets[0].pts_us == 1 && packets[1].pts_us == 2);
  viewer.playback({1,2,1,1,0,0});
  viewer.playback({2,3,1,1,0,0});
  viewer.playback({2,2,1,2,0,0});
  viewer.playback({2,2,2,2,4097,0});
  HDRSHOT_CHECK(!Access::sequence(viewer));
  viewer.playback({2,2,1,1,1,0});
  viewer.playback({2,2,2,2,0,0});
  HDRSHOT_CHECK(Access::sequence(viewer) == 1);
  Access::event(viewer,{{"op","audio"},{"generation",2},{"revision",5},{"pts",5},{"enabled",false}});
  Access::inject(viewer,record(audio_vector,2,6,4));
  HDRSHOT_CHECK(!viewer.playback_state().audio && packets.size() == 3);
  Access::event(viewer,{{"op","audio"},{"generation",2},{"revision",6},{"pts",7},{"enabled",true}});
  Access::event(viewer,{{"op","audio"},{"generation",2},{"revision",5},{"pts",5},{"enabled",false}});
  Access::inject(viewer,record(audio_vector,2,6,6));
  Access::inject(viewer,record(audio_vector,2,7,6));
  HDRSHOT_CHECK(packets.size() == 4 && packets.last().audio_revision == 6);
  Access::event(viewer,{{"op","paused"},{"generation",3},{"reason","bandwidth"}});
  HDRSHOT_CHECK(viewer.playback_state().suspended && Access::remaining(viewer) < 0);
  Access::inject(viewer,record(image_vector,2,100));
  Access::inject(viewer,record(audio_vector,3,101,6));
  HDRSHOT_CHECK(packets.size() == 4 && Access::remaining(viewer) < 0);
  Access::event(viewer,{{"op","resumed"},{"generation",4},{"revision",6},{"pts",7},{"enabled",true}});
  HDRSHOT_CHECK(!viewer.playback_state().suspended && Access::remaining(viewer) > 11000);
  Access::event(viewer,{{"op","paused"},{"generation",3},{"reason","decoder"}});
  Access::inject(viewer,record(image_vector,2,102));
  Access::inject(viewer,record(audio_vector,4,9,6));
  Access::inject(viewer,record(image_vector,4,10));
  Access::inject(viewer,record(audio_vector,4,9,6));
  Access::inject(viewer,record(audio_vector,4,10,6));
  HDRSHOT_CHECK(packets.size() == 6 && packets[4].kind == 'I' && packets[5].pts_us == 10);
  HDRSHOT_CHECK(events == QStringList({"waiting","deferred","pending","approved","audio","audio","paused","resumed"}));
}

void profile_negotiation() {
  const QJsonValue absent(QJsonValue::Undefined);
  const std::array variants{absent, QJsonValue(sunshine), QJsonValue("unknown"), QJsonValue(true),
                            QJsonValue(QJsonValue::Null)};
  const QJsonObject initialized{{"op", "initialized"}, {"version", 2}};
  for (bool dynamic : {true, false}) {
    for (const auto& declaration : variants) {
      CastTransport viewer;
      Access::viewer(viewer, dynamic, description);
      const auto prepare = Access::prepare(viewer);
      const bool selected = prepare.contains("video_profile");
      HDRSHOT_CHECK(prepare == for_profile({{"op", "prepare"}, {"version", 2}},
                                          selected ? QJsonValue(sunshine) : absent));
      HDRSHOT_CHECK(dynamic || !selected);
      QString reason;
      viewer.event_received = [&](const auto& event) {
        if (event["op"] == "end") reason = event["reason"].toString();
      };
      Access::pending(viewer);
      Access::event(viewer, for_profile(initialized, declaration));
      const bool matches = selected ? declaration == sunshine : declaration.isUndefined();
      HDRSHOT_CHECK(!Access::initializing(viewer) && !viewer.moonlight());
      HDRSHOT_CHECK(matches ? reason.isEmpty() : reason == "incompatible");
    }
    for (const auto& declaration : variants) {
      CastTransport viewer;
      Access::viewer(viewer, dynamic, description);
      Access::pending(viewer);
      const bool selected = Access::prepare(viewer).contains("video_profile");
      Access::event(viewer, for_profile(initialized, selected ? QJsonValue(sunshine) : absent));
      QStringList events;
      viewer.event_received = [&](const auto& event) {
        events << (event["op"] == "end" ? event["reason"] : event["op"]).toString();
      };
      Access::event(viewer, {{"op", "waiting"}});
      Access::event(viewer, for_profile(approval(), declaration));
      const bool matches = selected ? declaration == sunshine : declaration.isUndefined();
      HDRSHOT_CHECK(events == QStringList({"waiting", matches ? "approved" : "incompatible"}));
      HDRSHOT_CHECK(viewer.moonlight() == (matches && selected));
      if (matches) {
        Access::event(viewer, {{"op", "end"}, {"reason", "unsupported"}});
        HDRSHOT_CHECK(events.back() == "unsupported" && !viewer.moonlight());
      }
    }
  }
  for (const auto& declaration : variants) {
    auto queue = std::make_shared<CastQueue>();
    configure(*queue, false);
    CastTransport host;
    Access::host(host, queue);
    Access::pending(host);
    const bool selected = Access::prepare(host).contains("video_profile");
    Access::event(host, for_profile(initialized, selected ? QJsonValue(sunshine) : absent));
    QString reason;
    host.event_received = [&](const auto& event) {
      if (event["op"] == "end") reason = event["reason"].toString();
    };
    auto changed = for_profile(plan(2,2,2000000,30,true), declaration);
    changed["session"] = Access::session(host);
    if (selected) changed["admission_revision"] = 2;
    Access::event(host, changed);
    const bool matches = selected ? declaration == sunshine : declaration.isUndefined();
    HDRSHOT_CHECK(matches ? reason.isEmpty() : reason == "incompatible");
    HDRSHOT_CHECK(queue->closed() == !matches);
    HDRSHOT_CHECK(queue->video_plan().moonlight == (matches && selected));
  }
  for (const bool startup : {true, false}) {
    auto queue = std::make_shared<CastQueue>();
    CastTransport host;
    Access::host(host, queue);
    if (startup) Access::pending(host);
    const bool selected = Access::prepare(host).contains("video_profile");
    QString reason;
    host.event_received = [&](const auto& event) { reason = event["reason"].toString(); };
    Access::event(host, {{"op", "end"}, {"reason", "unsupported"}});
    HDRSHOT_CHECK(reason == (startup && selected ? "incompatible" : "unsupported"));
  }
  for (const auto& [dynamic, waiting, expected] : {
      std::tuple{true, false, "incompatible"}, {true, true, "unsupported"}, {false, false, "unsupported"}}) {
    CastTransport viewer;
    Access::viewer(viewer, dynamic, description);
    if (waiting) Access::event(viewer, {{"op", "waiting"}});
    QString reason;
    viewer.event_received = [&](const auto& event) { reason = event["reason"].toString(); };
    Access::event(viewer, {{"op", "end"}, {"reason", "unsupported"}});
    HDRSHOT_CHECK(reason == expected);
  }
}

void viewer_rejections() {
  for (int failure = 0; failure < 16; ++failure) {
    CastTransport viewer;
    Access::viewer(viewer,true,description);
    QString reason;
    int delivered = 0;
    viewer.event_received = [&](const auto& item) {
      if (item["op"] == "end") reason = item["reason"].toString();
    };
    viewer.packet_received = [&](auto) { ++delivered; };
    if (failure == 0) {
      Access::pending(viewer);
      Access::event(viewer,{{"op","initialized"},{"version",1}});
    } else if (failure == 1) {
      Access::inject(viewer,image_vector.mid(4));
    } else {
      Access::event(viewer,{{"op","waiting"},{"protocol","tcp"}});
      auto state = approval();
      if (failure == 2) state["media"] = QJsonObject{{"color","p3"}};
      if (failure == 3) state["revision"] = 0;
      if (failure == 4) state["generation"] = 9007199254740992.;
      Access::event(viewer,state);
      if (failure == 5) Access::inject(viewer,delta_vector.mid(4));
      if (failure == 6) Access::inject(viewer,record(image_vector,2,1,1));
      if (failure == 7) Access::inject(viewer,record(image_vector,3,1));
      if (failure == 8) Access::inject(viewer,audio_vector.mid(4).chopped(1));
      if (failure == 9) Access::inject(viewer,record(audio_vector,2,1,5));
      if (failure == 10) Access::inject(viewer,QByteArray(4097,'{'));
      if (failure == 11) Access::inject(viewer,local_image_vector.mid(4));
      if (failure == 12) Access::inject(viewer,local_delta_vector.mid(4));
      if (failure == 13) Access::inject(viewer,local_audio_vector.mid(4));
      if (failure == 14) Access::inject(viewer,record(image_vector,1,1,1));
      if (failure == 15) {
        Access::event(viewer,{{"op","paused"},{"generation",3},{"reason","bandwidth"}});
        Access::inject(viewer,record(image_vector,3,1,3));
      }
    }
    const bool local_profile_error = failure == 0 && Access::prepare(viewer).contains("video_profile");
    const QString expected = local_profile_error ? "incompatible" : "failed";
    HDRSHOT_CHECK(delivered == 0 && reason == expected && Access::remaining(viewer) < 0);
  }
}

void deadline_check(bool realtime) {
  CastTransport viewer;
  Access::viewer(viewer,true,description);
  QString reason;
  QEventLoop loop;
  viewer.event_received = [&](const auto& item) {
    if (item["op"] == "end") {
      reason = item["reason"].toString();
      loop.quit();
    }
  };
  viewer.packet_received = [](auto) {};
  Access::event(viewer,{{"op","waiting"},{"protocol","tcp"}});
  Access::event(viewer,approval(true));  // Suspended before even the first frame.
  HDRSHOT_CHECK(Access::remaining(viewer) == -1);
  const auto begin = Access::Clock::now();
  QTimer::singleShot(realtime ? 12250 : 10,Qt::PreciseTimer,&loop,&QEventLoop::quit);
  loop.exec();
  const auto elapsed = Access::Clock::now() - begin;
  HDRSHOT_CHECK(reason.isEmpty() && viewer.playback_state().suspended);
  Access::event(viewer,{{"op","resumed"},{"generation",3},{"revision",4},{"pts",3},{"enabled",true}});
  const auto resumed = Access::Clock::now();
  HDRSHOT_CHECK(Access::remaining(viewer) > 11000 && Access::remaining(viewer) <= 12000);
  if (!realtime) Access::shorten(viewer);
  Access::inject(viewer,image_vector.mid(4));  // Discarded old generation cannot refresh timer.
  QTimer::singleShot(realtime ? 15000 : 200,Qt::PreciseTimer,&loop,&QEventLoop::quit);
  loop.exec();
  const auto wait = Access::Clock::now() - resumed;
  HDRSHOT_CHECK(reason == "lost" && Access::remaining(viewer) == -1);
  if (realtime) {
    const auto paused = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    const auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(wait).count();
    std::cout << "paused_ms=" << paused << ", resumed_without_video_ms=" << timeout << '\n';
    HDRSHOT_CHECK(paused >= 12000 && timeout >= 11990 && timeout < 15000);
  }
}
// P1's encoder probe records row lengths next to the byte stream. This optional
// replay exercises real VT parameter sets, IDRs, slices and timing without
// initializing the encoder or depending on external fixtures in normal CTest.
void replay_vt(const QString& dir) {
  QFile rows(dir+"/frames.csv"), stream(dir+"/stream.hevc");
  HDRSHOT_CHECK(rows.open(QIODevice::ReadOnly) && stream.open(QIODevice::ReadOnly));
  HDRSHOT_CHECK(rows.readLine().startsWith("index,marker,phase,"));
  CastQueue q;
  HDRSHOT_CHECK(q.configure_video(3840,2160,CastPreference::smooth,CastFrameRate::fps_60));
  int total = 0, keys = 0;
  while (!rows.atEnd()) {
    const auto fields = rows.readLine().trimmed().split(',');
    HDRSHOT_CHECK(fields.size() == 16);
    if (!fields[15].toInt()) continue;
    const auto size = fields[13].toInt();
    const auto pts = fields[9].toLongLong() * 1000000LL / 120;
    const bool key = fields[6].toInt() != 0;
    HDRSHOT_CHECK(size > 0 && size <= int(cast_max_video_bytes));
    const auto bytes = stream.read(size);
    HDRSHOT_CHECK(bytes.size() == size);
    HDRSHOT_CHECK(q.video(q.video_plan(),pts,key,{reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                                                   std::size_t(bytes.size())},0));
    const auto output = q.take();
    HDRSHOT_CHECK(output.size() == header + size && output.front() == (key ? 'I' : 'V'));
    HDRSHOT_CHECK(output.mid(header) == bytes && qFromBigEndian<qint64>(output.constData()+1) == pts);
    ++total;
    if (key) ++keys;
  }
  HDRSHOT_CHECK(total && keys && stream.atEnd());
  std::cout << dir.section('/',-1).toStdString() << " frames=" << total << " IDRs=" << keys
            << " bytes=" << stream.size() << '\n';
}

int pipe_writer(bool moonlight, bool old_worker, bool host, bool fail_after_prepare) {
#ifdef Q_OS_WIN
  _setmode(_fileno(stdin),_O_BINARY);
  _setmode(_fileno(stdout),_O_BINARY);
#endif
  auto write = [](QByteArray bytes) {
    for (auto b : bytes)
      if (std::putchar(static_cast<unsigned char>(b)) == EOF || std::fflush(stdout)) return false;
    return true;
  };
  auto control = [](const QJsonObject& obj) { return framed(QJsonDocument(obj).toJson(QJsonDocument::Compact)); };
  const auto expect = [&](const QJsonObject& message) {
    for (const char c : control(message))
      if (std::getchar() != static_cast<unsigned char>(c)) return false;
    return true;
  };
  const auto profile = moonlight ? QJsonValue(sunshine) : QJsonValue(QJsonValue::Undefined);
  if (!expect(for_profile({{"op","prepare"},{"version",2}}, profile))) return 1;
  const QJsonObject failed{{"op", "end"}, {"reason", "failed"}};
  if (old_worker && moonlight) {
    // The old worker rejects the extra field while parsing prepare. The next
    // message may only be the local stop, never host or join.
    if (!write(control(failed)) || !expect({{"op", "stop"}})) return 2;
    return 0;
  }
  if (!write(control(for_profile({{"op","initialized"},{"version",2}}, profile)))) return 1;
  if (!expect({{"op", host ? "host" : "join"}})) return 2;
  if (old_worker || fail_after_prepare) {
    if (!write(control(failed)) || !expect({{"op", "stop"}})) return 3;
    return 0;
  }
  if (!write(control({{"op","waiting"},{"protocol","tcp"}}) + control(for_profile(approval(), profile)) +
             image_vector + delta_vector + audio_vector + control({{"op","end"},{"reason","stopped"}})))
    return 3;
  return 0;
}

void replay_pipe() {
  CastTransport viewer;
  Access::viewer(viewer,true,description);
  Access::pending(viewer);
  QStringList events;
  QByteArray kinds;
  viewer.packet_received = [&](const auto& packet) { kinds += packet.kind; };
  viewer.event_received = [&](const auto& obj) {
    events << (obj["op"] == "end" ? obj["reason"] : obj["op"]).toString();
  };
  auto* child = Access::worker(viewer);
  QStringList args{"--pipe-writer"};
  if (Access::prepare(viewer).contains("video_profile")) args << "--moonlight";
  QObject::connect(child, &QProcess::started, &viewer, [&] { Access::send_prepare(viewer); });
  child->start(QCoreApplication::applicationFilePath(), args);
  HDRSHOT_CHECK(child->waitForStarted(3000) && child->waitForFinished(4000));
  HDRSHOT_CHECK(child->exitStatus() == QProcess::NormalExit && child->exitCode() == 0);
  HDRSHOT_CHECK(kinds == "IVA");
  HDRSHOT_CHECK(events == QStringList({"waiting","approved","stopped"}));
  HDRSHOT_CHECK(!viewer.process_running() && !cast_busy());
}

using WorkerMode = std::pair<bool, bool>;  // host, dynamic
constexpr std::array worker_modes{WorkerMode{true, true}, WorkerMode{false, true},
                                  WorkerMode{false, false}};

void pending_worker(CastTransport& transport, bool host, bool dynamic) {
  if (host) Access::host(transport, std::make_shared<CastQueue>(), false);
  else Access::viewer(transport, dynamic, description);
  Access::pending(transport, host ? "host" : "join");
}

void prepare_pipe_outcomes() {
  for (const auto& [host, dynamic] : worker_modes) {
    for (const bool old_worker : {true, false}) {
      CastTransport transport;
      pending_worker(transport, host, dynamic);
      const bool profiled = Access::prepare(transport).contains("video_profile");
      HDRSHOT_CHECK(dynamic || !profiled);
      QStringList events;
      transport.event_received = [&](const auto& event) {
        events << (event["op"] == "end" ? event["reason"] : event["op"]).toString();
      };
      auto* child = Access::worker(transport);
      QStringList args{"--pipe-writer", old_worker ? "--old-worker" : "--fail-after-prepare"};
      if (host) args << "--host";
      if (profiled) args << "--moonlight";
      QObject::connect(child, &QProcess::started, &transport, [&] { Access::send_prepare(transport); });
      child->start(QCoreApplication::applicationFilePath(), args);
      HDRSHOT_CHECK(child->waitForStarted(3000) && child->waitForFinished(4000));
      HDRSHOT_CHECK(child->exitStatus() == QProcess::NormalExit && child->exitCode() == 0);
      HDRSHOT_CHECK(events == QStringList({old_worker && profiled ? "incompatible" : "failed"}));
      HDRSHOT_CHECK(!Access::initializing(transport) && !transport.process_running() && !cast_busy());
    }
  }
}

void local_prepare_failures() {
  // On Unix this existing file also lacks its execute bit. Windows rejects the
  // non-executable contents when QProcess reaches the platform loader.
  QTemporaryFile blocked;
  const QByteArray marker = "not executable";
  HDRSHOT_CHECK(blocked.open() && blocked.write(marker) == marker.size());
  blocked.close();
  HDRSHOT_CHECK(blocked.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner));

  for (const auto& [host, dynamic] : worker_modes) {
    const auto check = [&](auto action, const QString& original = "failed", bool component = true) {
      CastTransport transport;
      pending_worker(transport, host, dynamic);
      const bool profiled = Access::prepare(transport).contains("video_profile");
      QStringList events;
      QEventLoop loop;
      transport.event_received = [&](const auto& event) {
        events << (event["op"] == "end" ? event["reason"] : event["op"]).toString();
        loop.quit();
      };
      action(transport, loop);
      const QString expected = profiled && component ? "incompatible" : original;
      HDRSHOT_CHECK(events == (expected.isEmpty() ? QStringList{} : QStringList{expected}));
      HDRSHOT_CHECK(!Access::initializing(transport) && !transport.process_running() && !cast_busy());
    };
    check([&](CastTransport& transport, QEventLoop&) {
      auto* child = Access::worker(transport);
      child->start(blocked.fileName(), QStringList{});
      HDRSHOT_CHECK(!child->waitForStarted(3000) && child->error() == QProcess::FailedToStart);
    });
    check([](CastTransport& transport, QEventLoop&) {
      auto* child = Access::worker(transport);
      child->start(QCoreApplication::applicationFilePath(), {"--quiet-startup-exit"});
      HDRSHOT_CHECK(child->waitForStarted(3000) && child->waitForFinished(3000));
      HDRSHOT_CHECK(child->exitStatus() == QProcess::NormalExit && child->exitCode() == 7);
    });
    check([](CastTransport& transport, QEventLoop&) {
      Access::inject(transport, "{");
    });
    check([](CastTransport& transport, QEventLoop&) {
      Access::event(transport, {{"op", "initialized"}, {"version", 1}});
    });
    check([](CastTransport& transport, QEventLoop& loop) {
      Access::shorten(transport);
      QTimer::singleShot(1000, &loop, &QEventLoop::quit);
      loop.exec();
    });
    check([](CastTransport& transport, QEventLoop& loop) {
      Access::change_route(transport);
      QTimer::singleShot(1000, &loop, &QEventLoop::quit);
      loop.exec();
    }, "failed", false);
    check([](CastTransport& transport, QEventLoop&) { transport.stop(); }, {}, false);
  }
}

void independent_retirement() {
  CastTransport host, viewer;
  Access::host(host,std::make_shared<CastQueue>());
  Access::viewer(viewer,true,description);
  HDRSHOT_CHECK(!host.process_running() && !viewer.process_running() && !cast_busy());
  auto start = [](CastTransport& transport) {
    auto* worker = Access::worker(transport);
    bool starting = false;
    const auto observation = QObject::connect(worker,&QProcess::stateChanged,&transport,
        [&](QProcess::ProcessState state) {
          if (state == QProcess::Starting) starting = transport.process_running() && cast_busy();
        });
    worker->start(QCoreApplication::applicationFilePath(),{"--withhold-seal"});
    QObject::disconnect(observation);
    HDRSHOT_CHECK(starting && worker->waitForStarted(3000) && transport.process_running());
  };
  auto retire = [](CastTransport& transport) {
    auto* worker = Access::worker(transport);
    transport.stop();
    transport.stop();
    HDRSHOT_CHECK(transport.process_running() && worker->parent() == qApp && cast_busy());
    HDRSHOT_CHECK(worker->waitForFinished(3000) && worker->exitCode() == 0);
    HDRSHOT_CHECK(!transport.process_running());
    QCoreApplication::sendPostedEvents(worker,QEvent::DeferredDelete);
    HDRSHOT_CHECK(!Access::worker(transport) && !transport.process_running());
    transport.stop();
    HDRSHOT_CHECK(!transport.process_running());
  };
  start(host);
  start(viewer);
  retire(host);
  HDRSHOT_CHECK(!host.process_running() && viewer.process_running() && cast_busy());
  retire(viewer);
  HDRSHOT_CHECK(!host.process_running() && !viewer.process_running() && !cast_busy());
}
void unresponsive_writer() {
  auto q = std::make_shared<CastQueue>();
  configure(*q);
  HDRSHOT_CHECK(submit(*q,0,true));
  take(*q,'I',0);
  const auto path = Access::options(*q,mode)["gate"].toString();
  HDRSHOT_CHECK(QFile::exists(path));

  CastTransport host;
  Access::host(host,q);
  QEventLoop loop;
  QString reason;
  bool finished = false;
  auto* worker = Access::worker(host);
  QObject::connect(worker,&QProcess::finished,&loop,[&] {
    finished = true;
    loop.quit();
  });
  host.event_received = [&](const auto& event) {
    if (event["op"] == "end") reason = event["reason"].toString();
  };
  worker->start(QCoreApplication::applicationFilePath(),{"--withhold-seal"});
  HDRSHOT_CHECK(worker->waitForStarted(3000) && host.process_running() && cast_busy());
  const auto begin = Access::Clock::now();
  HDRSHOT_CHECK(q->revoke_audio(1));
  Access::start_pump(host);
  QTimer::singleShot(3000,Qt::PreciseTimer,&loop,&QEventLoop::quit);
  loop.exec();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Access::Clock::now()-begin).count();
  HDRSHOT_CHECK(finished && reason == "unsafe_audio" && q->closed() && !Access::permitted(*q));
  HDRSHOT_CHECK(!host.process_running() && !cast_busy());
  QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
  HDRSHOT_CHECK(!Access::worker(host) && !host.process_running());
  HDRSHOT_CHECK(elapsed >= 995 && elapsed < 3000);
  HDRSHOT_CHECK(QThreadPool::globalInstance()->waitForDone(3000));
  HDRSHOT_CHECK(!QFile::exists(path));  // q remains alive, but the child has exited.
  std::cout << "unconfirmed_seal_to_exit_ms=" << elapsed << '\n';
}

void cancel_before_preparation() {
  auto q = std::make_shared<CastQueue>();
  HDRSHOT_CHECK(q->configure_video(1920,1080,CastPreference::smooth,CastFrameRate::fps_60));
  HDRSHOT_CHECK(submit(*q,0,true));
  CastTransport first, second;
  first.host(mode,q);
  second.host(mode,q);
  HDRSHOT_CHECK(!first.process_running() && !second.process_running());
  // No event processing or call to start(): cancellation precedes any LAN probe.
  second.stop();
  HDRSHOT_CHECK(!q->closed() && !cast_busy());
  first.stop();
  HDRSHOT_CHECK(!first.process_running() && !second.process_running());
  HDRSHOT_CHECK(q->closed() && q->take().isEmpty() && !cast_busy());
  HDRSHOT_CHECK(QThreadPool::globalInstance()->waitForDone(3000));
}
}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  if (app.arguments().size() == 3 && app.arguments()[1] == "--host-reader")
    return host_pipe_reader(app.arguments()[2] == "first");
  if (app.arguments().size() == 3 && app.arguments()[1] == "--gate-reader") return gate_reader(app.arguments()[2]);
  if (app.arguments().contains("--withhold-seal")) {
    while (std::getchar() != EOF) {}
    return 0;
  }
  if (app.arguments().contains("--quiet-startup-exit")) return 7;
  if (app.arguments().contains("--pipe-writer"))
    return pipe_writer(app.arguments().contains("--moonlight"), app.arguments().contains("--old-worker"),
                       app.arguments().contains("--host"), app.arguments().contains("--fail-after-prepare"));
  if (app.arguments().size() >= 3 && app.arguments()[1] == "--vt-fixture")
    return hdrshot::test::run({{"P1 VT Annex B replay", [&] {
      for (const auto& dir : app.arguments().mid(2)) replay_vt(dir);
    }}});
  if (app.arguments().contains("--realtime-deadline"))
    return hdrshot::test::run({{"production 12 s deadlines", [] { deadline_check(true); }}});
  if (app.arguments().contains("--connectivity-only"))
    return hdrshot::test::run({
        {"IPv4 unicast, unique active route source and single host address", unicast_routes},
        {"primary interface, route and interface costs, source aliases and ties", primary_routes},
        {"bound source continuity and invalidation independent of host preference", local_continuity},
        {"public, shared and link-local sources, /31 and /32", endpoint_prefixes},
        {"aliases, known subnet boundaries and invalid peers", reject_non_peers},
        {"rechecked interface, source and prefix without ARP", neighbor_routes},
        {"host and viewer reselect the source after worker initialization", route_after_prepare},
        {"live host admission changes are acknowledged and scoped", host_route_changes},
        {"failed admission cooldowns are specific to each target", host_route_retries},
        {"missing route reply, late response and shutdown", host_route_timeout},
        {"canonical SSC1 and SSC2 invitations", invitations},
    });
  return hdrshot::test::run({
      {"no media after initial IDR eviction or close", no_start},
      {"audio survives video recovery interval", audio_survives},
      {"audio pressure cannot break video references", audio_pressure},
      {"old audio does not evict the latest IDR", recent_key},
      {"last complete GOP survives packet and byte pressure", newest_group},
      {"packet overhead, byte limit and recovery", bytes_and_reference},
      {"invalid video breaks dependencies", invalid_video},
      {"integer kilobit floor, plan and hardware readback", unaligned_rates},
      {"forged or never-issued frozen video settings", forged_snapshot},
      {"in-flight old plan before and after successful newer output", late_revision},
      {"the first accepted PTS is exact and repeatable", first_success},
      {"a rejected first frame at 96 packets is not proof", [] { failed_first(true); }},
      {"a rejected first frame at 16 MiB is not proof", [] { failed_first(false); }},
      {"eviction preserves real first-success time and encoded counters", eviction_after_success},
      {"video-only queue counters survive pressure, probes, resets and close", trace_queue_pressure},
      {"actual encoder receipts and plan snapshots survive logging changes", trace_plan_feedback},
      {"bounded plan history, persistent source ownership, hot changes and probes", admission_history},
      {"protected stills over 12 s and 624000 uninterrupted sample frames at 15/30/60", still_continuity},
      {"local record sizing, wide evidence, invalid audio floors and revocation", local_accounting},
      {"aligned source rates, ceilings and startup guard", rates_and_startup},
      {"hot update, IDR barrier, local probes and measured output", plan_and_feedback},
      {"Moonlight late approvals, static markers, hot changes and restart", moonlight_admission_sequences},
      {"Moonlight same-source still, queued and in-flight IDRs, exact older audio floor", moonlight_static_approval},
      {"independent SSC2 byte vectors and stereo alignment", wire_vectors},
      {"host pipe sends proof before local i/v/a records", [] { real_host_pipe(true); }},
      {"host pipe sends proof after records arriving inside a pump", [] { real_host_pipe(false); }},
      {"HEVC parameter sets, types 19/20 and stale taps", random_access_validation},
      {"read-only child mapping during real pipe pressure and cleanup", mapping_and_pressure},
      {"mix changes need a precise current acknowledgement", exact_acknowledgement},
      {"late conversions, 128 rapid reopen cycles and no stale data", revoke_race},
      {"seal deadline, terminal failure and reopen after initial timeout", seal_and_timeout},
      {"IPv4 unicast, unique active route source and single host address", unicast_routes},
      {"primary interface, route and interface costs, source aliases and ties", primary_routes},
      {"bound source continuity and invalidation independent of host preference", local_continuity},
      {"public, shared and link-local sources, /31 and /32", endpoint_prefixes},
      {"aliases, known subnet boundaries and invalid peers", reject_non_peers},
      {"rechecked interface, source and prefix without ARP", neighbor_routes},
      {"host and viewer reselect the source after worker initialization", route_after_prepare},
      {"live host admission changes are acknowledged and scoped", host_route_changes},
      {"failed admission cooldowns are specific to each target", host_route_retries},
      {"missing route reply, late response and shutdown", host_route_timeout},
      {"strict SSC2 and explicit SSC1 P3/444 compatibility", invitations_and_legacy},
      {"per-viewer generations, lossless restart, dynamic mix and feedback", viewer_generations},
      {"wrong handshake, preapproval media, invalid generations, lengths and PCM", viewer_rejections},
      {"explicit worker profile in prepare, approval and host plans", profile_negotiation},
      {"viewer timeout disarmed during pause and renewed on resume", [] { deadline_check(false); }},
      {"real IPC length prefixes, handshake and media dispatch", replay_pipe},
      {"worker errors before prepare and after host or join remain distinct", prepare_pipe_outcomes},
      {"local worker launch, exit, malformed prepare, deadline, route and cancellation", local_prepare_failures},
      {"per-attempt retirement while a second worker remains active", independent_retirement},
      {"real process withholding seal must stop before reuse", unresponsive_writer},
      {"a single owner, cancellation before network startup", cancel_before_preparation},
  });
}

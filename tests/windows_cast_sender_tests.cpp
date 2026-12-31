#include "platform/windows/windows_cast_sender.hpp"
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
#include "platform/windows/windows_cast_sender_format.hpp"
#endif
#include "platform/windows/windows_cast_admission.hpp"
#include "platform/windows/windows_cast_mix.hpp"
#include "platform/windows/windows_recording_recovery.hpp"
#include "platform/windows/windows_recording_video_refresh.hpp"
#include "platform/qt/cast_transport.hpp"

#include <QCoreApplication>
#include <QThreadPool>
#include <QtEndian>
#include <chrono>
#include <deque>
#include <future>
#include <iostream>
#include <limits>
#include <source_location>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace hdrshot {
// Exercise the real local grant queue without starting a worker or transport.
struct CastTransportTestAccess {
  static void prepare(CastQueue& q) { q.prepare_gate(); }
  static auto controls(CastQueue& q) { return q.controls(std::chrono::steady_clock::now()); }
  static void ack(CastQueue& q, const QJsonObject& message) {
    q.acknowledge(message, std::chrono::steady_clock::now());
  }
  static bool permitted(const CastQueue& q) { return q.permitted_; }
  static auto sealing(const CastQueue& q) { return q.seal_revision_; }
  static auto queued(const CastQueue& q) { return q.queue_.size(); }
};
}  // namespace hdrshot

namespace {
using namespace hdrshot;
using namespace hdrshot::windows_cast;
using namespace hdrshot::recording_media;
using namespace std::chrono_literals;

void check(bool ok, std::source_location where = std::source_location::current()) {
  if (!ok) throw std::logic_error("unexpected cast sender output at line " + std::to_string(where.line()));
}

template <class Fn>
void reject(Fn fn) {
  try {
    fn();
  } catch (const std::runtime_error&) {
    return;
  }
  throw std::logic_error("invalid sender packet accepted");
}

const Bytes vps{64, 1, 0xdd}, sps{66, 1, 0xe3}, pps{68, 1, 0x95};
const Bytes aud{70, 1, 0x60}, pre{78, 1, 0x60, 0, 0, 3, 1}, post{80, 1, 0x80};
const Bytes idr{38, 1, 0xa0}, idr2{40, 1, 0xa4}, part{38, 1, 0x18};
const Bytes predicted{2, 1, 0xc0}, cra{42, 1, 0xc0};

Bytes packet(std::initializer_list<Bytes> units) {
  Bytes result;
  for (auto& unit : units) {
    result.insert(result.end(), {0, 0, 0, 1});
    result.insert(result.end(), unit.begin(), unit.end());
  }
  return result;
}

const auto initial = packet({vps, sps, pps, idr});

void annex_b() {
  HevcAccessUnits stream(4096);
  auto ingest = [&](std::initializer_list<Bytes> nals) { return stream.push(packet(nals)); };
  reject([&] { ingest({predicted}); });
  reject([&] { ingest({vps, sps, pps, cra}); });
  reject([&] { ingest({sps, pps, idr}); });
  reject([&] { ingest({vps, pps, idr}); });
  reject([&] { ingest({vps, sps, idr}); });
  reject([&] { ingest({vps, sps, pps}); });
  reject([&] { ingest({idr}); });
  auto mixed = initial;
  mixed.erase(mixed.begin() + 7);
  mixed.insert(mixed.begin(), 0);
  check(stream.push(mixed).bytes == initial);
  check(ingest({idr2}).bytes == packet({vps, sps, pps, idr2}));
  check(ingest({sps, idr}).bytes == initial);
  check(ingest({aud, pre, idr, part, post}).bytes == packet({aud, vps, sps, pps, pre, idr, part, post}));
  check(!ingest({cra}).idr && ingest({idr}).idr);
  for (const auto type : {16u, 17u, 18u, 21u}) {
    const auto access = packet({Bytes{static_cast<std::uint8_t>(type * 2), 1, 0x80}});
    check(!stream.push(access).idr);
    reject([&] { stream.push(access, {}, true); });
  }
  check(stream.push(packet({idr2}), {}, true).idr);
  check(!stream.push(packet({predicted}), {}, true).idr);
  check(ingest({predicted}).bytes == packet({predicted}));
  reject([&] { ingest({Bytes{64, 1, 8}, idr}); });
  reject([&] { ingest({vps, vps, idr}); });
  reject([&] { ingest({part}); });
  reject([&] { ingest({predicted, predicted}); });
  reject([&] { ingest({idr, predicted}); });
  reject([&] { ingest({idr, sps}); });
  reject([&] { ingest({idr, post, part}); });
  reject([&] { ingest({idr, aud}); });
  reject([&] { ingest({Bytes{2, 0, 128}}); });
  reject([&] { ingest({Bytes{2, 9, 128}}); });
  reject([&] { ingest({Bytes{2, 1}}); });
  reject([&] { stream.push(Bytes{0, 0, 0, 1}); });
  reject([&] { stream.push(Bytes{42, 0, 0, 1, 2, 1, 0xc0}); });
  reject([&] { stream.push(Bytes{0, 0, 1, 0, 0, 1, 2, 1, 0x80}); });
  check(ingest({idr}).bytes == initial);
  HevcAccessUnits other(initial.size());
  reject([&] { other.push(packet({idr})); });
  other.push(initial);
  reject([&] { other.push(packet({aud, idr})); });
}

struct Sink final : CastSink {
  std::shared_ptr<CastTrace> diagnostics;
  std::shared_ptr<CastTrace> trace() const noexcept override { return diagnostics; }
  int closed{};
  CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
  bool accept{true}, revoke_ok{true};
  std::vector<CastVideoApplied> replies;
  std::vector<CastVideoPlan> frozen;
  std::vector<std::int64_t> video_pts, audio_pts;
  std::vector<bool> keys;
  std::vector<std::uint64_t> tags;
  std::vector<std::int64_t> floors;
  std::vector<std::int16_t> pcm;
  std::function<void()> closing;
  std::atomic_bool sealed{};
  void close() override {
    if (closing) closing();
    ++closed;
  }
  bool configure_video(int w, int h, CastPreference p, CastFrameRate f) override {
    return w == 1920 && h == 1080 && p == CastPreference::smooth && static_cast<int>(f) == plan.fps;
  }
  CastVideoPlan video_plan() const override { return plan; }
  std::int64_t last_accepted{-1};
  std::function<void()> copying;
  std::function<void(std::uint64_t, bool)> admitted;
  void video_applied(const CastVideoApplied& ack) override {
    if (ack.status == CastVideoStatus::applied) {
      check(last_accepted >= 0 && ack.first_pts_us == last_accepted);
      check(frozen.back().revision == ack.revision && frozen.back().generation == ack.generation);
    }
    replies.push_back(ack);
  }
  bool video(const CastVideoPlan& sent, std::int64_t pts, bool key, View data, std::uint64_t tag) override {
    tags.push_back(tag);
    frozen.push_back(sent);
    if (copying) copying();
    check(!closed && (!key || std::ranges::equal(data, initial)));
    if (!accept) return false;
    last_accepted = pts;
    if (sent.probe) return true;
    if (key) plan.request_idr = false;
    video_pts.push_back(pts);
    keys.push_back(key);
    if (admitted) admitted(tag, key);
    return true;
  }
  bool revoke_audio(std::uint64_t) noexcept override {
    if (revoke_ok) sealed = true;
    return revoke_ok;
  }
  void audio_state(std::uint64_t, std::int64_t, std::uint8_t) override { check(!closed); }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
             std::int64_t floor, std::span<const std::int16_t> samples) override {
    floors.push_back(floor);
    check(!closed && generation == plan.generation && revision);
    audio_pts.push_back(pts);
    pcm.assign(samples.begin(), samples.end());
  }
};

struct Fixture : Sender {
  explicit Fixture(const std::shared_ptr<Sink>& sink) : Sender(sink) {
    (void)configure(1920, 1080, CastPreference::smooth, static_cast<CastFrameRate>(sink->plan.fps));
    audio_state(1, 0, 3);
  }
  bool input(std::int64_t pts) {
    auto frozen = freeze().value();
    return stage_input(pts, frozen, frozen.target_bps, frozen.peak_bps, frozen.admission_revision).value();
  }
  bool input(std::int64_t pts, std::uint64_t tag) {
    const auto frozen = freeze().value();
    return stage_input(pts, frozen, frozen.target_bps, frozen.peak_bps, tag).value();
  }
  bool input(std::int64_t pts, const CaptureEvidence& evidence) {
    const auto frozen = freeze().value();
    return stage_input(pts, frozen, frozen.target_bps, frozen.peak_bps, frozen.admission_revision, &evidence).value();
  }
  void frame(std::int64_t pts, View bytes) {
    input(pts);
    video(pts, bytes);
  }
  // Adapt the legacy fixed-layout recording fixture to the three slots
  // supplied by dynamic Audio. Only Mix goes to the production converter.
  void mix(Batch batch, std::span<const Track> tracks) {
    check(!tracks.empty() && tracks[0].is_default);
    if (tracks[0].channels == 1) {
      auto mono = std::move(batch.interleaved.front());
      for (const auto x : mono) batch.interleaved.front().insert(batch.interleaved.front().end(), {x, x});
    }
    batch.interleaved.resize(3);
    const auto generation = source_generation();
    Mix::Packet packet;
    Mix::convert(batch, packet);
    const auto pts = static_cast<std::int64_t>(batch.first_frame * 1000000 / 48000);
    audio(generation, 1, pts, pts, {packet.pcm.data(), packet.samples});
  }
};

void original_clock() {
  CaptureAdmission admission;
  using Point = LiveCadence::Point;
  const auto origin = Point{100s};
  const auto cutoff = origin + 1000ms + 1ns;
  int observations = 0;
  auto read = [&] { return cutoff + observations++ * 1s; };
  CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
  check(admission.observe(plan, read) && observations == 0);
  check(admission.fresh(origin, origin, origin));
  plan.revision = plan.generation = plan.admission_revision = 2;
  check(admission.observe(plan, read) && observations == 1 && admission.floor() == cutoff);
  check(!admission.repeat(0, [](auto, auto) { return true; }));
  check(!admission.fresh(cutoff - 1ns, cutoff + 5s, cutoff + 5s)); // backlog
  check(!admission.fresh(cutoff, cutoff - 1ns, cutoff));
  check(!admission.fresh(cutoff, cutoff + 2s, cutoff + 1s));
  check(!admission.fresh(Point::min(), cutoff, cutoff));
  const auto lead = admission.verify(Point::max(), cutoff, cutoff);
  check(lead && lead->ahead() && lead->effective() == cutoff);
  check(!admission.fresh(cutoff, {}, cutoff));
  check(admission.fresh(cutoff, cutoff + 1ms, cutoff + 2ms));
  check(!admission.fresh(cutoff, cutoff + 3ms, cutoff + 4ms)); // replay
  check(!admission.valid_pts(origin.time_since_epoch(), 1s + 999ns));
  check(admission.valid_pts(origin.time_since_epoch(), 1s + 1us));
  check(admission.valid_pts(cutoff.time_since_epoch(), 0ns));
  plan.revision = 3;
  check(admission.observe(plan, read) && observations == 1); // hot or local IDR
  plan.revision = plan.admission_revision = 4;
  check(admission.observe(plan, read) && observations == 2);
  plan.revision = plan.admission_revision = 5;
  check(admission.observe(plan, read) && observations == 3);
  check(!admission.fresh(cutoff + 1500ms, cutoff + 3s, cutoff + 3s));
  check(!admission.repeat(4, [](auto, auto) { return false; }));
  check(admission.repeat(2, [](auto generation, auto tag) { return generation == 2 && tag == 2; }) == 2);
  check(!admission.repeat(6, [](auto, auto) { return true; }));
  check(admission.repeat(5, [](auto, auto) { return false; }) == 5);
  plan.admission_revision = 4;
  check(!admission.observe(plan, read));
  plan = {6, 0, 0, 0, true, false, 3};
  check(admission.observe(plan, read) && !admission.repeat(2, [](auto, auto) { return true; }));
  plan = {7, 1'000'000, 1'000'000, 15, true, true, 4, true, true};
  check(admission.observe(plan, read) && !admission.fresh(cutoff + 5s, cutoff + 5s, cutoff + 5s));
  plan = {8, 1'000'000, 1'000'000, 15, false, true, 5, false, false, 5};
  check(!admission.observe(plan, read)); // reusing the former approval
  plan.admission_revision = 8;
  check(admission.observe(plan, read) && observations == 4);
  check(!admission.fresh(cutoff + 2500ms, cutoff + 4s, cutoff + 4s));
}

void waiting_for_original() {
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  sender.frame(0, initial); // preflight
  check(!sender.accepted_capture(1, 0));
  sink->plan = {2, 4'000'000, 4'000'000, 30, false, true, 2, false, false, 2};
  sender.frame(100'000, packet({idr}));
  check(sender.accepted_capture(2, 2));
  const auto a = sink->plan;
  check(!sender.input(500'000));
  sink->plan = {3, 4'000'000, 4'000'000, 30, false, true, 2, false, false, 3};
  check(!sender.eligible(a));
  sender.video(500'000, packet({predicted})); // delayed older output in the same generation
  check(sink->tags.back() == 2 && sink->frozen.back() == a);
  const auto waiting = sink->plan;
  const std::array<std::int16_t, 2> pcm{320, -320};
  LiveCadence cadence;
  const auto start = LiveCadence::Point{12s};
  cadence.configure(30, start);
  cadence.committed(start, start);
  for (int i = 1; i <= 26; ++i) {
    const auto now = start + i * 500ms;
    check(cadence.refresh_due(sink->plan, true) == now && cadence.refresh_due(sink->plan, false) == now - 250ms);
    if (i == 3) {
      sink->plan.revision = 4;
      sink->plan.target_bps = 2'500'000;
      check(sender.eligible(waiting));
    }
    if (i == 20) { // a subsequent viewer supersedes the pending request
      sink->plan.revision = sink->plan.admission_revision = 5;
      sink->plan.request_idr = true;
      check(!sender.eligible(waiting));
    }
    const auto frozen = *sender.freeze();
    const auto ticks = 500'000LL + i * 5'000'000LL;
    const auto force = sender.stage_input(ticks, frozen, frozen.target_bps, frozen.peak_bps, 2).value();
    check(force && sender.pending_capture(2, 2));
    sender.video(ticks, packet({force ? idr : predicted}));
    cadence.committed(now, now);
    check(sink->tags.back() == 2 && sender.accepted_capture(2, 2));
    sender.audio(2, 1, ticks / 10 - 10'000, ticks / 10 - 25'000, pcm);
    check(sink->floors.back() == ticks / 10 - 25'000);
  }
  check(sink->audio_pts.size() == 26 && sink->tags.size() == 29);
  const auto plan = sink->plan;
  check(!plan.request_idr);
  reject([&] { (void)sender.stage_input(131'000'000, plan, plan.target_bps, plan.peak_bps, 3); });
  reject([&] { (void)sender.stage_input(131'000'000, plan, plan.target_bps, plan.peak_bps, 0); });
  reject([&] { (void)sender.stage_input(131'000'000, plan, plan.target_bps, plan.peak_bps, 6); });
  check(sender.input(131'000'000)); // genuine image requires its own IDR
  sink->accept = false;
  sender.video(131'000'000, packet({idr}));
  check(sender.accepted_capture(2, 2) && !sender.accepted_capture(2, 5));
  sink->accept = true;
  check(sender.input(131'500'000));
  sender.video(131'500'000, packet({idr}));
  check(sender.accepted_capture(2, 5) && !sender.accepted_capture(2, 2));
  reject([&] { (void)sender.stage_input(132'000'000, plan, plan.target_bps, plan.peak_bps, 2); });
  sender.audio(2, 1, 13'140'000, 13'130'000, pcm);
  check(sink->audio_pts.back() == 13'140'000); // still eligible for A
  reject([&] { sender.audio(2, 1, 13'160'000, -1, pcm); });
  reject([&] { sender.audio(2, 1, 13'160'000, 13'160'001, pcm); });
  sink->plan = {6, 0, 0, 0, true, false, 3};
  check(!sender.accepted_capture(2, 5) && !sender.eligible(plan));
  check(!sender.stage_input(132'000'000, plan, plan.target_bps, plan.peak_bps, 5).has_value());
  check(sender.active() && !sender.pending_capture(2, 5));
  sink->plan = {7, 6'666'000, 6'666'000, 30, false, true, 4, false, false, 7};
  const auto exact = *sender.freeze();
  reject([&] { (void)sender.stage_input(132'000'000, exact, 6'665'000, 6'666'000, 7); });
  reject([&] { (void)sender.stage_input(132'000'000, exact, 6'666'000, 6'666'000, 5); });
  sink->plan.peak_bps = 6'666'664;
  reject([&] { (void)sender.freeze(); });
  sink->plan = exact;
  sender.set_protection_probe([] { return false; });
  reject([&] { (void)sender.eligible(exact); });
  check(!sender.active() && sink->closed == 1);
}

void static_approval_cadence() {
  auto plan = CastVideoPlan{3, 4'000'000, 4'000'000, 30, false, false, 2, false, false, 3};
  LiveCadence cadence;
  const auto start = LiveCadence::Point{10s};
  cadence.configure(30, start);
  cadence.committed(start + 750ms, start + 750ms);
  check(cadence.refresh_due(plan, false) == start + 1s);
  check(cadence.refresh_due(plan, true) == start + 1250ms);
  plan.moonlight = true;
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
  check(cadence.refresh_due(plan, true) == start + 1s);
#else
  check(cadence.refresh_due(plan, true) == start + 1250ms);
#endif
}

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
void moonlight_shared_idr_cadence() {
  using Point = LiveCadence::Point;
  auto sink = std::make_shared<Sink>();
  sink->plan.moonlight = true;
  sink->plan.fps = 60;
  Fixture sender(sink);
  CaptureAdmission admission;
  LiveCadence cadence;
  const std::array rates{60, 15, 30};
  const auto start = Point{10s};
  for (std::size_t second = 0; second < rates.size(); ++second) {
    const auto fps = rates[second];
    if (second) {
      ++sink->plan.revision;
      sink->plan.fps = fps;
    }
    for (int frame = 0; frame < fps; ++frame) {
      const auto pts = static_cast<std::int64_t>(second) * 10'000'000 + frame * 10'000'000LL / fps;
      const auto now = start + std::chrono::nanoseconds{pts * 100};
      const bool joining = second < 2 && frame == fps / 2;
      if (joining) sink->plan.admission_revision = ++sink->plan.revision;
      const auto frozen = *sender.freeze();
      cadence.configure(fps, now);
      check(cadence.ready(now) && admission.observe(frozen, [&] { return now; }));
      const auto evidence = joining ? admission.verify(now, now, now) : std::nullopt;
      const auto force = sender.stage_input(pts, frozen, frozen.target_bps, frozen.peak_bps,
                                            frozen.admission_revision, evidence ? &*evidence : nullptr);
      check(force == (frame == 0));
      sender.video(pts, !second && !frame ? initial : packet({*force ? idr : predicted}));
      cadence.committed(now, now);
    }
  }
  check(sink->video_pts.size() == 105 && std::ranges::count(sink->keys, true) == 3);
  check(sink->keys[0] && !sink->keys[30] && sink->keys[60] && sink->keys[75]);
}

void moonlight_encoder_sequence() {
  // SPS payloads from the synthetic 96x72 709 and PQ fixtures. The negative
  // 709 payloads vary only the VUI position fields or the range flag.
  const auto sdr = QByteArray::fromHex(
      "0101600000030090000003000003001ea0308147cb96e92930b9a808680d2080000003008000001e04");
  const auto pq = QByteArray::fromHex(
      "0102200000030090000003000003001ea0308147cad96e92930b9a848804d208000003000800000301e040");
  const auto left = QByteArray::fromHex(
      "0101600000030090000003000003001ea0308147cb96e92930b9a808680f08000003000800000301e040");
  const auto missing = QByteArray::fromHex(
      "0101600000030090000003000003001ea0308147cb96e92930b9a80868082000000300200000078100");
  const auto full = QByteArray::fromHex(
      "0101600000030090000003000003001ea0308147cb96e92930b9b808680d2080000003008000001e04");
  const auto payload = [](const QByteArray& bytes) {
    return View{reinterpret_cast<const std::uint8_t*>(bytes.data()), static_cast<std::size_t>(bytes.size())};
  };
  const auto sdr_check = sunshine_sps_validator(96, 72, false, false, false);
  const auto pq_check = sunshine_sps_validator(96, 72, true, false, false);
  sdr_check(payload(sdr));
  pq_check(payload(pq));
  reject([&] { sdr_check(payload(left)); });
  reject([&] { sdr_check(payload(missing)); });
  reject([&] { sdr_check(payload(full)); });
  reject([&] { pq_check(payload(sdr)); });
  reject([&] { sdr_check(payload(pq)); });
  reject([&] { sunshine_sps_validator(96, 72, false, true, false)(payload(sdr)); });
  reject([&] { sunshine_sps_validator(96, 72, false, false, true)(payload(sdr)); });

  auto sequence = Bytes{66, 1};
  const auto as_bytes = payload(sdr);
  sequence.insert(sequence.end(), as_bytes.begin(), as_bytes.end());
  HevcAccessUnits access(cast_max_video_bytes);
  const auto key = packet({vps, sequence, pps, idr});
  int checked = 0;
  const auto observed = [&](View bytes) {
    ++checked;
    sdr_check(bytes);
  };
  check(access.push(key, observed).idr);
  check(!access.push(packet({predicted}), observed).idr && checked == 1);
  check(!access.push(packet({sequence, predicted}), observed).idr && checked == 2);
  check(access.push(packet({idr}), observed).bytes == access.push(key).bytes && checked == 3);
}

void moonlight_approval_continuity() {
  using namespace hdrshot::windows_recording_video_detail;
  using Point = LiveCadence::Point;
  auto sink = std::make_shared<Sink>();
  sink->plan.moonlight = true;
  Fixture sender(sink);
  sender.frame(0, initial);

  struct Viewer {
    std::uint64_t floor{};
    bool started{}, blocked{};
    int frames{};
  };
  std::array<Viewer, 3> viewers;
  sink->admitted = [&](std::uint64_t tag, bool key) {
    for (auto& viewer : viewers) {
      if (!viewer.floor || tag < viewer.floor || viewer.blocked || (!viewer.started && !key)) continue;
      viewer.started = true;
      ++viewer.frames;
    }
  };
  const auto approve = [&](std::size_t viewer, std::uint64_t tag) {
    viewers[viewer] = {tag};
    sink->plan.revision = sink->plan.admission_revision = tag;
  };
  sink->plan.generation = 2;
  approve(0, 2);
  CaptureAdmission admission;
  check(admission.observe(sink->plan, [] { return Point{1s}; }));
  const auto first = admission.verify(Point{1s}, Point{1s}, Point{1s});
  check(first && sender.input(333'333, *first));
  sender.video(333'333, packet({idr}));
  check(sender.accepted_capture(2, 2) && viewers[0].frames == 1);
  const auto first_idr = sender.first_idr_at();

  approve(1, 3);
  check(admission.observe(sink->plan, [] { return Point{2s}; }));
  check(admission.fresh(Point{1999ms}, Point{2s}, Point{2s}));
  const auto fresh_b = admission.verify(Point{2s}, Point{2s}, Point{2s});
  const RetainedSurface a{2, 2}, b{2, 3}, candidate_c{2, 4};
  ProtectedHistory<int> history;
  check(history.preserve(sender, a, b, [] { return 200; }));
  check(fresh_b && !sender.input(1'000'000, *fresh_b) && sender.pending_capture(2, 3));
  approve(2, 4);
  check(admission.observe(sink->plan, [] { return Point{3s}; }));
  check(!admission.fresh(Point{2s}, Point{3s}, Point{3s}));
  const auto c_plan = *sender.freeze();
  check(sender.accepted_capture(2, 2) && !sender.accepted_capture(2, 3));
  check(!history.select(sender, b, c_plan, false));
  check(history.select(sender, b, c_plan, true) == 3);
  check(history.preserve(sender, b, candidate_c, [] { return 300; }));
  check(history.restore(sender, c_plan, b) == 300 && !history.restore(sender, c_plan, a));
  reject([&] { sender.input(1'500'000, 2); });  // A must never follow B in the encoder.
  reject([&] { sender.input(1'500'000, 5); });  // No unapproved tag.
  const auto repeat = admission.repeat(3, [&](auto, auto tag) { return sender.reusable_capture(c_plan, tag); });
  check(repeat == 3 && !sender.input(1'500'000, *repeat));
  sender.video(1'000'000, packet({predicted})); // OneVPL returns B under its original plan.
  check(sender.accepted_capture(2, 3) && !sender.accepted_capture(2, 2));
  sender.video(1'500'000, packet({predicted})); // C's plan cannot make this a C surface.
  check(viewers[0].frames == 3 && !viewers[1].frames && !viewers[2].frames);
  check(sink->tags.back() == 3 && sink->frozen.back().admission_revision == 4);
  check(sender.first_idr_at() == first_idr && sender.source_generation() == 2);

  const std::array<std::int16_t, 2> pcm{42, -42};
  sender.audio(2, 1, 50'000, 50'000, pcm); // Same-generation P did not reset the audio floor.
  check(sink->audio_pts == std::vector<std::int64_t>{50'000});
  check(!sender.input(10'333'332, 3));
  sender.video(10'333'332, packet({predicted}));
  check(sender.input(10'333'342, 3));
  sender.video(10'333'342, packet({idr}));
  check(viewers[0].frames == 5 && viewers[1].frames == 1 && !viewers[2].frames);

  viewers[1].blocked = true;
  check(!sender.input(11'000'000, 3));
  sender.video(11'000'000, packet({predicted}));
  check(viewers[0].frames == 6 && viewers[1].frames == 1);
  viewers[1] = {}; // Remove and require a new admission before reentry.
  check(!sender.input(12'000'000, 3));
  sender.video(12'000'000, packet({predicted}));
  approve(1, 5);
  check(!sender.input(13'000'000, 3));
  sender.video(13'000'000, packet({predicted}));
  check(admission.observe(sink->plan, [] { return Point{4s}; }));
  const auto reentry = admission.verify(Point{4s}, Point{4s}, Point{4s});
  check(reentry && !sender.input(14'000'000, *reentry));
  sender.video(14'000'000, packet({predicted}));
  check(viewers[0].frames == 9 && !viewers[1].frames && !viewers[2].frames);
  check(sender.input(20'333'342));
  sender.video(20'333'342, packet({idr}));
  check(viewers[0].frames == 10 && viewers[1].frames == 1 && viewers[2].frames == 1);
}

void moonlight_frozen_static_capture() {
  using namespace hdrshot::windows_recording_video_detail;
  using Point = LiveCadence::Point;
  auto sink = std::make_shared<Sink>();
  sink->plan.moonlight = true;
  Fixture sender(sink);
  sender.frame(0, initial);
  sink->plan.revision = sink->plan.generation = sink->plan.admission_revision = 2;
  CaptureAdmission admission;
  check(admission.observe(sink->plan, [] { return Point{1s}; }));
  const auto older = admission.verify(Point{1s}, Point{1s}, Point{1s});
  check(older && sender.input(333'333, *older));
  sender.video(333'333, packet({idr}));
  sink->plan.revision = sink->plan.admission_revision = 3;
  const auto b = *sender.freeze();
  check(admission.observe(b, [] { return Point{2s}; }));
  const auto proof = admission.verify(Point{2s}, Point{2001ms}, Point{2002ms});
  check(proof && proof->matches(b));
  reject([&] { sender.input(7'500'000); });
  reject([&] { sender.input(7'500'000, *older); });
  const RetainedSurface roi{2, 3};
  const FrozenSurfaceCapture converted{b, *proof, 7'500'000};
  RefreshRequest shot;
  check(shot.claim(b, admission.floor(), Point{2s}));
  check(shot.accepts(20'000'000, Point{2001ms}, Point{2002ms}));

  // C arrives while B's ROI has been converted, before an encoder input.
  sink->plan.revision = sink->plan.admission_revision = 4;
  const auto c = *sender.freeze();
  check(admission.observe(c, [] { return Point{2020ms}; }));
  const auto renewal = admission.renewal(c, *proof);
  check(renewal && renewal->matches(c) && !proof->matches(c) && renewal->original() == proof->original());
  check(!admission.verify(Point{1999ms}, Point{2020ms}, Point{2020ms}));
  check(!sender.pending_capture(2, 3) && !sender.accepted_capture(2, 3));
  check(converted.matches(roi, c) && !converted.matches({2, 4}, c));
  check(!sender.eligible(b) && !sender.eligible(b, &*older) && sender.eligible(b, &converted.evidence));
  check(!shot.claim(b, Point{2s}, Point{2021ms})); // B's old proof cannot start another session.
  check(!shot.current(c, Point{2021ms}) && shot.accepts(b, *proof, 20'000'000, Point{2001ms}, Point{2021ms}));
  check(!shot.accepts(b, *proof, 20'000'001, Point{2001ms}, Point{2021ms}));
  check(!shot.accepts(b, *older, 20'000'000, Point{2001ms}, Point{2021ms}));
  check(!shot.accepts(b, *proof, 20'000'000, Point{2001ms}, Point{2500ms}));
  check(!sender.stage_input(7'500'000, b, b.target_bps, b.peak_bps, 3));
  check(!sender.stage_input(7'500'000, b, b.target_bps, b.peak_bps, 3, &*older));

  LiveCadence cadence;
  const auto start = Point{10s};
  cadence.configure(30, start);
  cadence.committed(start + 750ms, start + 750ms);
  check(cadence.refresh_due(c, true) == start + 1s);
  check(sender.stage_input(10'333'333, converted.plan, b.target_bps, b.peak_bps, roi.revision,
                           &converted.evidence) == true);
  sender.video(10'333'333, packet({idr}));
  check(sink->keys.back() && sink->tags.back() == 3 && sink->frozen.back() == b);
  check(sender.accepted_capture(2, 3) && !sender.accepted_capture(2, 4));
  sink->plan.generation = 3;
  check(!converted.matches(roi, sink->plan) && !sender.eligible(b, &converted.evidence));
}

void moonlight_reference_recovery() {
  using Point = LiveCadence::Point;
  auto sink = std::make_shared<Sink>();
  sink->plan.moonlight = true;
  Fixture sender(sink);
  CaptureAdmission admission;
  const auto input_source = [&](std::int64_t pts, Point original) {
    check(admission.observe(sink->plan, [&] { return original; }));
    const auto proof = admission.verify(original, original, original);
    check(proof.has_value());
    return sender.input(pts, *proof);
  };
  sender.frame(0, initial);
  sink->plan.revision = sink->plan.generation = sink->plan.admission_revision = 2;
  check(input_source(333'333, Point{1s}));
  sender.video(333'333, packet({idr}));
  sink->plan.revision = sink->plan.admission_revision = 3;
  check(!input_source(666'666, Point{2s}));
  sink->plan.revision = sink->plan.admission_revision = 4;
  check(!sender.input(1'000'000, 3));
  sink->accept = false;
  sender.video(666'666, packet({predicted}));
  check(sender.accepted_capture(2, 2) && !sender.reusable_capture(*sender.freeze(), 3));
  check(sender.input(1'333'333, 2));
  sink->accept = true;
  const auto submitted = sink->tags.size();
  sender.video(1'000'000, packet({predicted}));  // This B repeat has no accepted provenance.
  check(sink->tags.size() == submitted);
  sender.video(1'333'333, packet({idr}));  // Recover on A's previously accepted ROI.
  check(sender.accepted_capture(2, 2));
  check(!input_source(1'666'666, Point{3s}));
  sender.video(1'666'666, packet({predicted}));
  check(sender.accepted_capture(2, 4));

  check(!sender.input(2'000'000));
  sink->plan.generation = 3;
  sink->plan.revision = sink->plan.admission_revision = 5;
  check(!sender.source_generation() && !sender.accepted_capture(2, 4));
  sender.video(2'000'000, packet({predicted}));  // Old callback after reconnect.
  check(sink->tags.back() == 4 && sink->video_pts.back() == 166'666);
  check(input_source(2'333'333, Point{4s}) && !sender.can_send_audio());
  sender.video(2'333'333, packet({idr}));
  check(sender.accepted_capture(3, 5) && sender.source_generation() == 3);
}
#endif

struct SenderTrace final : CastTrace {
  bool enabled{};
  int batches{};
  std::size_t batch_width{};
  std::uint64_t values[static_cast<std::size_t>(CastMetric::count)]{};
  std::uint64_t& operator[](CastMetric m) noexcept { return values[static_cast<std::size_t>(m)]; }
  bool active() const noexcept override { return enabled; }
  void add(CastMetric m, std::uint64_t n) noexcept override { if (enabled) (*this)[m] += n; }
  void peak(CastMetric m, std::uint64_t n) noexcept override {
    if (enabled) (*this)[m] = std::max((*this)[m], n);
  }
  void last(CastMetric m, std::uint64_t n) noexcept override { if (enabled) (*this)[m] = n; }
  void batch(std::initializer_list<CastPoint> points) noexcept override {
    if (enabled) {
      ++batches;
      batch_width = points.size();
    }
    CastTrace::batch(points);
  }
};

void sender_metrics() {
  auto sink = std::make_shared<Sink>();
  auto trace = std::make_shared<SenderTrace>();
  sink->diagnostics = trace;
  auto& m = *trace;
  std::uint64_t at_close{};
  {
    Fixture sender(sink);
    sink->diagnostics.reset();  // Captured once, independently of sink lifetime.
    sender.frame(0, initial);
    check(!m.batches && !m[CastMetric::encoded] && !m[CastMetric::inflight_max]);
    trace->enabled = true;
    sender.input(333333);
    sender.input(666666);
    check(m[CastMetric::inflight_max] == 2 && !m[CastMetric::submit] && !m[CastMetric::submitted]);
    sink->accept = false;
    auto delta = packet({predicted});
    sender.video(333333, delta);
    check(m.batches == 1 && m[CastMetric::encoded_pts_us] == 33333 && !m[CastMetric::output_reject]);
    sink->plan = {2, 0, 0, 0, true, false, 2};
    sender.video(666666, delta);
    check(m[CastMetric::output_reject] == 1 && m[CastMetric::encoded_pts_us] == 66666);
    sender.retired();
    sink->accept = true;
    sink->plan = {3, 1'000'000, 1'000'000, 15, true, true, 3, true, true};
    sender.frame(1'000'000, initial);
    check(m.batches == 3 && m[CastMetric::encoded] == 3 && m[CastMetric::encoded_pts_us] == 100000);
    check(m[CastMetric::encoded_bytes] == 2 * delta.size() + initial.size() &&
          m[CastMetric::probe] == 1 && m[CastMetric::idr] == 1 && m[CastMetric::output_reject] == 1);
    sender.input(2'000'000);
    reject([&] { sender.video(2'000'000, delta); });
    sender.retired();
    check(m[CastMetric::encoder_drop] == 1 && m[CastMetric::encoded] == 3 && !m[CastMetric::encoder_error]);
    sender.input(3'000'000);
    sender.set_protection_probe([] { return false; });
    sink->closing = [&] { at_close = m[CastMetric::win_protection]; };
    reject([&] { sender.video(3'000'000, initial); });
    sender.lose_protection();
    check(at_close == 1 && m[CastMetric::win_protection] == 1 && sink->closed == 1);
    check(m[CastMetric::output_reject] == 2 && m[CastMetric::encoded] == 4);
  }
  check(m[CastMetric::encoder_drop] == 1);
}

void frame_timing_metrics() {
  using M = CastMetric;
  using Point = LiveCadence::Point;
  SenderTrace trace;
  trace.enabled = true;
  CaptureAdmission admission;
  CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
  int reads{};
  auto observe = [&](Point at) { return admission.observe(plan, [&] { ++reads; return at; }, &trace); };
  check(observe(Point{}) && reads == 0);
  plan.admission_revision = ++plan.revision;
  check(!observe(Point{}) && reads == 1 && !trace[M::win_floor_changes]);
  check(observe(Point{1s}) && reads == 2 && trace[M::win_floor_changes] == 1);
  ++plan.revision;
  check(observe(Point{2s}) && reads == 2 && trace[M::win_floor_changes] == 1);
  plan.admission_revision = ++plan.revision;
  check(!observe(Point{999ms}) && reads == 3 && trace[M::win_floor_changes] == 1);
  check(observe(Point{1s}) && reads == 4 && trace[M::win_floor_changes] == 2);

  LiveCadence cadence;
  cadence.next = Point{2s};
  check(cadence.presentation(Point{2s}, &trace) == Point{2s} && !trace.batches);
  check(cadence.presentation(Point{2s - 1001ns}, &trace) == Point{2s});
  check(trace.batches == 1 && trace.batch_width == 2 && trace[M::retimed] == 1 &&
        trace[M::win_retime_max_us] == 2);
  FrameTiming{&trace, false}.before_slot(20ms, 20ms - 1001ns);
  FrameTiming{&trace, false}.before_slot(20ms, 20ms - 1ns);
  check(trace.batches == 3 && trace.batch_width == 2 && trace[M::win_pick_slot] == 2 &&
        trace[M::win_slot_early_max_us] == 2);
  FrameTiming{&trace, false}.blocked(M::win_pick_pts_floor);
  FrameTiming{&trace, true}.before_slot(20ms, 1ms);
  FrameTiming{&trace, true}.blocked(M::win_pick_pts_floor);
  FrameTiming{&trace, true}.submitting(100ns);
  check(!trace[M::win_tick_trunc] && trace[M::win_repeat_try] == 3 && trace[M::win_repeat_block] == 2 &&
        trace[M::win_pick_pts_floor] == 1 && trace[M::win_pick_slot] == 2 && trace[M::win_slot_early_max_us] == 2);
  FrameTiming{&trace, false}.submitting(101ns);
  check(trace[M::win_tick_trunc] == 1);
  trace.enabled = false;
  FrameTiming{&trace, true}.submitting(99ns);
  check(trace[M::win_repeat_try] == 3 && trace[M::win_tick_trunc] == 1);
}

void delayed_first_idr() {
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  // MFX_ERR_MORE_DATA admits input without staging an output packet.
  check(sender.input(0));
  check(!sender.first_idr_at() && !sender.can_send_audio());
  check(sender.input(2500000));  // IDR still requested until acceptance.
  check(!sender.first_idr_at() && sink->video_pts.empty());
  const auto before = std::chrono::steady_clock::now();
  sender.video(0, initial);
  const auto first = sender.first_idr_at();
  check(first && *first >= before && sender.can_send_audio());
  sender.video(2500000, packet({idr}));
  check(sender.first_idr_at() == first);
  Fixture lost(std::make_shared<Sink>());
  check(lost.input(0));
  lost.set_protection_probe([] { return false; });
  reject([&] { lost.video(0, initial); });
  check(!lost.first_idr_at() && !lost.can_send_audio());
}

void plans_and_barriers() {
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  reject([&] { (void)sender.configure(1920, 1080, CastPreference::smooth, CastFrameRate::fps_30); });
  sink->accept = false;
  sender.frame(0, initial);
  check(!sender.first_idr_at() && !sender.source_generation() && sink->video_pts.empty());
  check(sink->replies.empty());
  sink->accept = true;
  check(sender.input(333333));
  sink->plan = {2, 2'000'000, 2'500'000, 30, false, false, 1};
  sender.video(333333, packet({idr}));
  check(sender.first_idr_at() && sink->frozen.back().revision == 1);
  check(sink->replies.size() == 1 && sink->replies.back().first_pts_us == 33333);
  sender.frame(666666, packet({predicted}));
  check(sink->replies.size() == 2 && sink->replies.back().revision == 2 &&
        sink->replies.back().target_bps == 2'000'000 && sink->replies.back().first_pts_us == 66666);
  const std::array<std::int16_t, 2> pcm{100, -100};
  const auto old = sender.source_generation();
  check(old == 1);
  sender.input(1'000'000);
  sink->plan = {3, 0, 0, 0, true, false, 2};
  sender.video(1'000'000, packet({predicted}));
  check(!sender.source_generation() && sink->frozen.size() == 3);
  sender.audio(old, 1, 100000, 100000, pcm);
  sink->plan = {4, 1'000'000, 1'000'000, 15, true, true, 3, true, true};
  sender.retired();
  sender.frame(1'666'666, initial);
  check(sink->replies.back().revision == 4 && sink->replies.back().first_pts_us == 166666);
  check(!sender.source_generation() && sink->frozen.back().probe && sink->video_pts.size() == 2);
  sink->plan = {5, 1'000'000, 1'000'000, 15, false, true, 4, false, false, 5};
  sender.frame(2'333'333, packet({idr}));
  check(sink->replies.back().revision == 5 && sink->replies.back().first_pts_us == 233333);
  check(sender.source_generation() == 4);
  sender.audio(old, 1, 233333, 233333, pcm);
  sender.audio(4, 1, 220000, 220000, pcm);  // Delayed PCM from the suspended interval.
  check(sink->audio_pts.empty());
  sender.frame(2'666'666, packet({idr}));
  sender.audio(4, 1, 240000, 240000, pcm);  // Periodic sync must not truncate valid PCM.
  check(sink->audio_pts == std::vector<std::int64_t>{240000});
  check(sender.revoke_audio(1));
  sender.audio(4, 1, 243333, 243333, pcm);
  sender.audio_state(1, 253333, 3);
  sender.audio(4, 1, 253333, 253333, pcm);
  sender.audio_state(2, 263333, 3);
  sender.audio(4, 2, 263333, 263333, pcm);
  check((sink->audio_pts == std::vector<std::int64_t>{240000, 263333}));
  sender.input(3'000'000);
  sender.retired();
  check(sink->replies.back().status == CastVideoStatus::dropped && sink->replies.back().revision == 5);
  reject([&] { sender.frame(3'666'666, packet({idr})); });  // No cached SPS after retirement.
  sink->revoke_ok = false;
  check(!sender.revoke_audio(2) && sink->closed == 1 && !sender.active());
}

void revoke_during_video() {
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  std::promise<void> inside, leave;
  auto done = leave.get_future();
  sink->copying = [&] {
    inside.set_value();
    done.wait_for(3s);
  };
  auto video = std::async(std::launch::async, [&] { sender.frame(0, initial); });
  check(inside.get_future().wait_for(2s) == std::future_status::ready);
  auto revoke = std::async(std::launch::async, [&] { return sender.revoke_audio(1); });
  const auto result = revoke.wait_for(1s);
  leave.set_value();
  video.get();
  check(result == std::future_status::ready && revoke.get());
  const std::array<std::int16_t, 2> pcm{1200, -1200};
  sender.audio(1, 1, 10000, 10000, pcm);
  check(sink->audio_pts.empty());
  sink->sealed = false;
  std::promise<void> entered, release;
  auto resume = release.get_future();
  sink->closing = [&] {
    entered.set_value();
    resume.wait_for(3s);
  };
  auto closing = std::async(std::launch::async, [&] { sender.close(); });
  check(entered.get_future().wait_for(2s) == std::future_status::ready);
  auto last = std::async(std::launch::async, [&] { return sender.revoke_audio(2); });
  const auto sealed = last.wait_for(1s) == std::future_status::ready && sink->sealed;
  release.set_value();
  closing.get();
  check(sealed && last.get() && sink->closed == 1);
}

using Access = CastTransportTestAccess;

QJsonObject mix_ack(CastQueue& queue, qint64 revision, qint64 pts, bool enabled = true) {
  QJsonObject reply;
  bool revoked = false;
  for (const auto& event : Access::controls(queue)) {
    if (event["op"] == "revoke") {
      check(!revoked && reply.isEmpty() && event["through"].toInteger(-1) == revision - 1);
      revoked = true;
    } else if (event["op"] == "audio_state") {
      check(reply.isEmpty() && event["revision"].toInteger(-1) == revision);
      check(event["through"].toInteger(-1) == revision - 1 && event["pts"].toInteger(-1) == pts);
      check(event["enabled"].isBool() && event["enabled"].toBool() == enabled);
      reply = event;
      reply["op"] = "audio_ack";
    }
  }
  check(!reply.isEmpty() && revoked == (revision > 1) && !Access::permitted(queue));
  return reply;
}

void mix_continuity() {
  auto queue = std::make_shared<CastQueue>();
  Sender sender(queue);
  const auto plan = sender.configure(1920, 1080, CastPreference::smooth, CastFrameRate::fps_30);
  Access::prepare(*queue);
  check(sender.stage_input(0, plan, plan.target_bps, plan.peak_bps, 0).value());
  sender.video(0, initial);
  check(queue->take().startsWith('I'));
  Mix mix;
  mix.update(sender, 0, {}, 0ns);
  mix.update(sender, 2, {0, 1}, 0ns);
  const auto first = mix_ack(*queue, 1, 0);
  Access::ack(*queue, first);
  check(Access::permitted(*queue));
  const auto old = mix.freeze(sender);
  Batch batch{480, 1, 10ms, {{.25f, .25f}, {}, {.25f}}};
  batch.active_mask = 2;
  batch.source_generation = old.ids;
  Mix::Packet pending;
  check(mix.begin(sender, old, batch, 10'000, pending));
  Mix::convert(batch, pending);
  mix.commit(sender, pending);
  check(Access::queued(*queue) == 1);

  // The capture worker missed mic off/on (or an intervening system
  // open/close). Several revocations cannot stand in for published snapshots.
  mix.revoke(sender);
  mix.revoke(sender);
  check(!mix.freeze(sender).revision && !Access::permitted(*queue) && !Access::queued(*queue));
  mix.update(sender, 2, {0, 3}, 20ms);
  const auto next = mix_ack(*queue, 3, 20'000);
  Access::ack(*queue, first);
  Access::ack(*queue, {{"op", "sealed"}, {"through", 0}});
  check(Access::sealing(*queue) == 1 && !Access::permitted(*queue));
  Access::ack(*queue, {{"op", "sealed"}, {"through", 2}});
  check(!Access::sealing(*queue) && !Access::permitted(*queue));
  Access::ack(*queue, next);
  check(Access::permitted(*queue));
  mix.commit(sender, pending);
  const std::array<std::int16_t, 2> pcm{7, 7};
  for (const auto stale : {1u, 2u}) queue->audio(1, stale, 100'000, 100'000, pcm);
  check(queue->take().isEmpty());
  batch.first_frame = 960;
  check(!mix.begin(sender, old, batch, 20'000, pending));
  const auto current = mix.freeze(sender);
  check(!mix.begin(sender, current, batch, 20'000, pending));
  batch.source_generation = current.ids;
  check(mix.begin(sender, current, batch, 20'000, pending));
  Mix::convert(batch, pending);
  mix.commit(sender, pending);
  const auto sound = queue->take();
  check(sound.size() == 29 && sound.front() == 'A' && qFromBigEndian<quint64>(sound.constData() + 17) == 3);

  auto change = [&](std::uint8_t mask, Mix::Generations ids, qint64 revision) {
    mix.revoke(sender);
    const auto elapsed = revision * 10ms;
    mix.update(sender, mask, ids, elapsed);
    Access::ack(*queue, mix_ack(*queue, revision, revision * 10'000, mask != 0));
    check(Access::permitted(*queue) == (mask != 0));
    mix.update(sender, mask, ids, elapsed + 1ms); // No change in source ownership.
    for (const auto& event : Access::controls(*queue))
      check(event["op"] != "audio_state" && event["op"] != "revoke");
  };
  change(1, {3, 0}, 5); // Same number on a different lane.
  change(3, {3, 5}, 6);
  change(3, {3, 7}, 7); // System uninterrupted.
  change(3, {5, 7}, 8); // Mic uninterrupted.
  change(3, {7, 9}, 10); // Both replaced.
  change(2, {0, 9}, 11);
  change(0, {}, 12);
  change(2, {0, 11}, 13);
  // Explicit off and on coalesced by the queue must still skip a revision.
  mix.revoke(sender);
  mix.update(sender, 0, {}, 140ms);
  mix.revoke(sender);
  mix.update(sender, 2, {0, 13}, 150ms);
  const auto reopened = mix_ack(*queue, 15, 150'000);
  Access::ack(*queue, next);
  Access::ack(*queue, {{"op", "sealed"}, {"through", 2}});
  check(!Access::permitted(*queue) && Access::sealing(*queue) == 13);
  Access::ack(*queue, reopened);
  check(Access::permitted(*queue) && mix.freeze(sender).revision == 15);
  // An invalid or skipped intermediate state cannot supply a continuity anchor.
  mix.revoke(sender);
  reject([&] { mix.update(sender, 1, {11, 13}, 160ms); });
  check(!mix.freeze(sender).revision);
  mix.update(sender, 1, {11, 0}, 170ms);
  Access::ack(*queue, mix_ack(*queue, 17, 170'000));
  check(Access::permitted(*queue) && mix.freeze(sender).revision == 17);
}

void mix_limit() {
  constexpr std::uint64_t limit = 9'007'199'254'740'991ULL;
  for (const auto remaining : {0u, 1u, 2u}) {
    auto queue = std::make_shared<CastQueue>();
    Sender sender(queue);
    Access::prepare(*queue);
    Mix mix;
    // The first field of this standard-layout type is revision_. Seed it
    // only here, without a production override or trillions of transitions.
    static_assert(std::is_standard_layout_v<Mix>);
    auto& counter = *reinterpret_cast<std::uint64_t*>(&mix);
    counter = limit - remaining - 1;
    mix.update(sender, 1, {1, 0}, 0ns);
    Access::ack(*queue, mix_ack(*queue, qint64(limit - remaining), 0));
    if (remaining == 2) {
      mix.update(sender, 1, {3, 0}, 1ms);
      Access::ack(*queue, mix_ack(*queue, qint64(limit), 1'000));
    }
    const auto before = counter;
    check(Access::permitted(*queue));
    if (remaining == 1) reject([&] { mix.update(sender, 2, {0, 1}, 2ms); });
    else reject([&] { mix.update(sender, 0, {}, 2ms); });
    check(counter == before && !sender.active() && queue->closed() && !Access::permitted(*queue));
    check(!mix.freeze(sender).revision);
    reject([&] { mix.update(sender, 1, {5, 0}, 3ms); });
  }
}

void fractional_and_variable_refresh() {
  using Point = LiveCadence::Point;
  const auto start = Point{20s};
  for (int fps : {30, 60}) {
    LiveCadence cadence;
    cadence.configure(fps, start);
    for (int n = 0; n < fps * 10; ++n) {
      // 30000/1001 and 60000/1001. No accumulated encoder-cost penalty.
      const auto at = start + n * 1'001'000'000ns / fps;
      check(cadence.ready(at) && cadence.presentation(at) == at);
      cadence.committed(at, at + (n % 2 ? 7ms : 2ms));
      // A 59.94 Hz source can slip almost 10 ms against the 60 Hz
      // grid in ten seconds. Conversion can then finish after the slot.
      const auto due = start + ((n + 1) * 10'000'000LL / fps) * 100ns;
      check(cadence.next == due && !cadence.ready(due - 1ns) && cadence.ready(due));
    }
    check(cadence.next == start + 10s);
  }
  // The last arrival before each deadline wins. Alternate 120/60 Hz,
  // then switch output rate while the source is still running.
  LiveCadence clock;
  Point pending{}, last{};
  int count{};
  for (int n = 0; n < 1200; ++n) {
    const auto at = start + n * 1'000'000'000ns / 120;
    const int fps = n < 600 ? 60 : 30;
    clock.configure(fps, at);
    if ((n / 120) % 2 == 0 || n % 2 == 0) pending = at;
    if (!clock.ready(at)) continue;
    check(pending == at && pending > last && clock.presentation(pending) == at);
    last = pending;
    clock.committed(at, at + (count++ % 2 ? 2ms : 7ms));
  }
  check(count == 450 && clock.next == start + 10s);
  // A final frame arriving just before the next slot is still available
  // after a rate change without requiring another source notification.
  pending = clock.next - 1ms;
  clock.configure(15, pending);
  check(!clock.ready(pending) && clock.ready(start + 10s));
  check(clock.presentation(pending) == start + 10s);
}

void scheduled_inputs() {
  using Point = LiveCadence::Point;
  const auto start = Point{10s};
  for (int rate : {15, 30, 60}) {
    LiveCadence cadence;
    int submitted{};
    for (int n = 0; n < 1200; ++n) {
      const auto now = start + n * 1'000'000'000ns / 120;
      cadence.configure(rate, now);
      check(cadence.ready(now) == (n % (120 / rate) == 0));
      if (!cadence.ready(now)) continue;
      cadence.committed(now, now + (submitted % 2 ? 2ms : 7ms));
      ++submitted;
    }
    check(submitted == 10 * rate && cadence.next == start + 10s);
    // An idle source and a blocked converter cannot accumulate slot credits.
    const auto late = start + 15s + 1ms;
    check(cadence.ready(late));
    cadence.committed(late, late + 2ms);
    check(!cadence.ready(late + 3ms) && cadence.next > late);
    cadence.configure(rate, late + 4ms);
    check(!cadence.ready(late + 4ms));
  }

  for (const auto skew : {0ns, 100ns, 1'000'000ns, 4'824'000ns, 5'000'000ns}) {
    for (int phase : {0, 1}) {
      LiveCadence clock;
      CaptureAdmission admission;
      CastVideoPlan plan{1, 4'000'000, 4'000'000, 30, false, true, 1};
      check(admission.observe(plan, [&] { return start; }));
      for (int n = 0; n < 300; ++n) {
        const auto obtained = start + n * 1'000'000'000ns / 30;
        clock.configure(plan.fps, obtained);
        check(clock.ready(obtained));
        const auto proof = admission.verify(obtained + skew, obtained, obtained, n + 1);
        check(proof && proof->original() == obtained + skew && proof->effective() == obtained);
        check(clock.presentation(proof->effective()) == obtained);
        clock.committed(obtained, obtained + ((n + phase) % 2 ? 7ms : 2ms));
      }
      check(clock.next == start + 10s);
    }
  }
  for (const auto offset : {0ns, 1ns, 99ns, 100ns, 999ns, 1000ns, 1001ns}) {
    const auto floor = 2s + offset;
    const auto applied = LiveCadence::after_approval(1800ms, floor);
    check(applied == std::chrono::ceil<std::chrono::microseconds>(floor));
    check(applied / 100ns / 10 * 1us >= floor);
    check(LiveCadence::after_approval(3s, floor) == 3s);
  }
  static_assert(early_by_us(std::numeric_limits<std::int64_t>::max(), std::numeric_limits<std::int64_t>::min())
                == 18'446'744'073'709'552ULL);
}

void cadence() {
  // A final scene change can arrive while a repeat is in flight. It becomes
  // eligible on the next slot even if WGC sends no further notifications.
  LiveCadence schedule;
  const auto start = LiveCadence::Point{10s};
  schedule.configure(30, start);
  schedule.committed(start, start + 2ms);
  check(schedule.refresh == start + 252ms);
  const auto repeated = schedule.refresh;
  schedule.committed(repeated, repeated + 3ms);
  check(schedule.presentation(repeated - 2ms) == start + 266666600ns);
  check(schedule.presentation(repeated + 21ms) == repeated + 21ms);
  check(schedule.next < schedule.refresh);
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  check(!sender.can_send_audio() && sender.input(0));
  sender.video(0, initial);
  check(sender.can_send_audio() && !sender.input(333333));
  sender.video(333333, packet({predicted}));
  check(sender.input(10000000));
  sender.video(10000000, packet({idr}));
  check(!sender.input(10333333));
  check(!sender.input(10666666));
  sender.pause();
  check(!sender.can_send_audio());
  sender.video(10333333, packet({predicted}));
  sender.resume(1100000);
  check(sender.input(11000000));
  // QSV may emit an older input on a later submission.
  sender.video(10666666, packet({predicted}));
  check(!sender.can_send_audio());
  sender.video(11000000, packet({idr}));
  check(sender.can_send_audio());
  reject([&] { sender.video(11000001, packet({predicted})); });
  sender.input(11333333);
  sender.close();
  sender.video(11333333, packet({predicted}));
  sender.close();
  check(sink->closed == 1 && !sender.can_send_audio());
  check(sink->video_pts == std::vector<std::int64_t>{0, 33333, 1000000, 1100000});
  check(sink->keys == std::vector<bool>{true, false, true, true});
  Fixture missing(std::make_shared<Sink>());
  missing.frame(0, initial);
  check(missing.input(10000000));
  reject([&] { missing.video(10000000, packet({predicted})); });
}

void protection() {
  for (const bool normal_close : {false, true}) {
    auto sink = std::make_shared<Sink>();
    auto trace = std::make_shared<SenderTrace>();
    trace->enabled = true;
    sink->diagnostics = trace;
    Fixture sender(sink);
    if (normal_close) sender.close();
    sender.lose_protection();
    sender.lose_protection();
    check(sink->closed == 1 && (*trace)[CastMetric::win_protection] == (normal_close ? 0u : 1u));
  }
  const Batch batch{0, 1, 0ns, {{.5f, .25f}}};
  const std::array tracks{Track{TrackKind::system, "System", 2, true, false}};
  for (const auto audio_first : {false, true}) {
    auto sink = std::make_shared<Sink>();
    Fixture sender(sink);
    bool protected_now = true;
    sender.set_protection_probe([&] { return protected_now; });
    sender.frame(0, initial);
    sender.mix(batch, tracks);
    sender.input(333333);
    sender.input(666666);
    protected_now = false;
    if (audio_first) reject([&] { sender.mix(batch, tracks); });
    else reject([&] { sender.video(333333, packet({predicted})); });
    check(sink->closed == 1 && !sender.can_send_audio());
    protected_now = true;
    if (audio_first) sender.video(333333, packet({predicted}));
    sender.video(666666, packet({predicted}));
    sender.mix(batch, tracks);
    check(sink->video_pts.size() == 1 && sink->audio_pts.size() == 1 && sink->closed == 1);
  }
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  sender.input(0);
  sender.set_protection_probe({});
  reject([&] { sender.video(0, initial); });
  check(sink->closed == 1 && sink->video_pts.empty());
}

void mic_outage(bool live, bool disconnected) {
  using namespace hdrshot::windows_recording;
  using Point = RecordingClock::time_point;
  struct Ingress {
    std::deque<AudioInputEvent> system, mic;
    auto& lane(Source source) { return source == Source::system ? system : mic; }
    std::size_t buffered(Source source) { return lane(source).size(); }
    std::optional<AudioInputEvent> take(Source source) {
      auto& fifo = lane(source);
      if (fifo.empty()) return {};
      auto event = std::move(fifo.front());
      fifo.pop_front();
      return event;
    }
    void consume(Source) {}
  } in;
  Timeline line;
  check(line.start(10s));
  Audio mix(1, {true, true}, 48000, {48000, 64});
  unsigned faults{};
  RecordingInputs inputs(1, mix, line, [&](const RecordingDiagnostic& fact) {
    check(disconnected && !faults && fact.kind == RecordingDiagnostic::Kind::fault &&
          fact.source == RecordingAudioSource::microphone && fact.reason == "wasapi" &&
          fact.at == Point{10020ms});
    ++faults;
  });
  in.system.push_back({Point{10140ms}, PcmBlock{{10s, 10140ms}, std::vector<float>(6720 * 2, .25f)}});
  in.mic.push_back({Point{10020ms}, PcmBlock{{10s, 10020ms}, std::vector<float>(960, .125f)}});
  if (disconnected) {
    in.mic.push_back({Point{10020ms}, {}, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault,
        .source = RecordingAudioSource::microphone, .reason = "wasapi", .at = Point{10020ms}},
        SourceState::disconnected});
  }
  inputs.pump(in, Point{10140ms}, 10140ms, false, live);
  check(faults == (disconnected ? 1u : 0u));
  const auto microphone = mix.take_level(Source::microphone);
  check(microphone.state == (disconnected ? SourceState::disconnected : SourceState::available));
  check(microphone.peak == (disconnected ? 0.f : .125f));
  const auto system_meter = mix.take_level(Source::system);
  check(system_meter.state == SourceState::available && system_meter.peak == .25f);
  auto first = mix.pull(line, 10140ms, 960);
  check(first && first->frame_count == 960 && first->gaps.empty());
  if (!live || !disconnected) {
    // Healthy scheduling jitter and file recording still get the full grace interval.
    check(!mix.pull(line, 10140ms, 960));
    return;
  }
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  sender.frame(0, initial);
  sender.mix(*first, mix.tracks());
  check(sink->pcm.front() == 12288);
  for (int i = 1; i <= 2; ++i) {
    auto next = mix.pull(line, 10140ms, 960);
    check(next && next->frame_count == 960 && next->gaps.size() == 1);
    check(next->gaps.front().source == Source::microphone);
    sender.mix(*next, mix.tracks());
    check(sink->pcm == std::vector<std::int16_t>(1920, 8192));
  }
  sender.frame(1400000, packet({predicted}));
  check(sink->audio_pts == std::vector<std::int64_t>{0, 20000, 40000});
  check(!sink->closed && sink->video_pts.size() == 2 && mix.level(Source::microphone).state == SourceState::disconnected);
}

void audio(Selection selection, std::int16_t left, std::int16_t right) {
  auto sink = std::make_shared<Sink>();
  Fixture sender(sink);
  Timeline line;
  check(line.start(10s));
  Audio mix(1, selection, 48000, {48000, 64});
  if (selection.system) {
    std::vector<float> data(1920 * 2);
    for (std::size_t i = 0; i < data.size(); i += 2) {
      data[i] = .5f;
      data[i + 1] = -.5f;
    }
    check(mix.push(1, Source::system, line, {{10s, 10040ms}, std::move(data)}) == PushResult::accepted);
    check(mix.settle(1, Source::system, 10040ms));
  }
  if (selection.microphone) {
    check(mix.push(1, Source::microphone, line, {{10s, 10040ms}, std::vector<float>(1920, .25f)}) ==
          PushResult::accepted);
    check(mix.settle(1, Source::microphone, 10040ms));
  }
  auto batch = mix.pull(line, 10040ms, 960);
  check(batch && batch->frame_count == 960);
  sender.mix(*batch, mix.tracks());
  check(sink->pcm.empty());
  sender.frame(0, initial);
  sender.mix(*batch, mix.tracks());
  check(sink->pcm.size() == 1920 && sink->pcm[0] == left && sink->pcm[1] == right);
  batch = mix.pull(line, 10040ms, 960);
  check(batch && batch->frame_count == 960);
  sender.mix(*batch, mix.tracks());
  check(sink->audio_pts == std::vector<std::int64_t>{0, 20000});
  batch->interleaved.front()[0] = std::numeric_limits<float>::quiet_NaN();
  reject([&] { sender.mix(*batch, mix.tracks()); });
  batch->interleaved.front()[0] = 1.5f;
  sender.pause();
  sender.mix(*batch, mix.tracks());
  sender.close();
  sender.mix(*batch, mix.tracks());
  check(sink->audio_pts.size() == 2);
}
}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  try {
    annex_b();
    original_clock();
    waiting_for_original();
    static_approval_cadence();
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    moonlight_shared_idr_cadence();
    moonlight_encoder_sequence();
    moonlight_approval_continuity();
    moonlight_frozen_static_capture();
    moonlight_reference_recovery();
#endif
    sender_metrics();
    frame_timing_metrics();
    delayed_first_idr();
    plans_and_barriers();
    revoke_during_video();
    mix_continuity();
    mix_limit();
    check(QThreadPool::globalInstance()->waitForDone(3000));
    fractional_and_variable_refresh();
    scheduled_inputs();
    cadence();
    protection();
    mic_outage(true, true);
    mic_outage(true, false);
    mic_outage(false, true);
    audio({true, true}, 24576, -8192);
    audio({true, false}, 16384, -16384);
    audio({false, true}, 8192, 8192);
    std::cout << "PASS original clock, 13s static admission, PCM floors, HEVC headers, periodic IDR, delayed output, pause/close, 48k stereo Mix/System/Mic, mix continuity and revision limits\n";
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}

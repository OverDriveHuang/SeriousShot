// Synthetic only. Message-only HWND, injected video and an in-memory PCM endpoint.
#include "platform/windows/windows_cast_player_impl.hpp"

#include <QApplication>
#include <QCoreApplication>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <optional>
#include <semaphore>
#include <vector>

namespace {
using namespace hdrshot;
using namespace hdrshot::windows_cast;
using namespace std::chrono_literals;
using Clock = VideoQueue::Clock;

[[noreturn]] void fail(int line, const char* reason) {
  std::fprintf(stderr, "Moonlight playback failed at %d: %s\n", line, reason);
  std::fflush(stderr);
  std::_Exit(1);
}
#define CHECK(condition) do { if (!(condition)) fail(__LINE__, #condition); } while (false)

CastMedia media() { return {{3840, 2160}, 10, 420, "pq", false, true, true, true}; }

template<class Predicate>
void wait_until(Predicate ready, bool dispatch = false) {
  const auto deadline = Clock::now() + 4s;
  while (!ready()) {
    CHECK(Clock::now() < deadline);
    if (dispatch) QCoreApplication::processEvents();
    std::this_thread::sleep_for(1ms);
  }
}

using M = CastMetric;
struct Counters final : CastTrace {
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(M::count)> values{};
  std::atomic<bool> enabled{true};
  bool active() const noexcept override { return enabled; }
  auto& slot(M metric) { return values[static_cast<std::size_t>(metric)]; }
  std::uint64_t operator[](M metric) { return slot(metric).load(); }
  void add(M metric, std::uint64_t n) noexcept override {
    if (active()) slot(metric) += n;
  }
  void peak(M metric, std::uint64_t n) noexcept override {
    if (!active()) return;
    auto& value = slot(metric);
    auto previous = value.load();
    while (previous < n && !value.compare_exchange_weak(previous, n)) {}
  }
  void last(M metric, std::uint64_t n) noexcept override {
    if (active()) slot(metric) = n;
  }
};

void queue_counts() {
  const auto trace = std::make_shared<Counters>();
  auto& counts = *trace;
  Playback p(media(), 80ms, trace);
  const auto now = Clock::now();
  CHECK(!p.video(0, true, "inactive", now));
  CHECK(p.apply({1, 0, 0, false, false}) == Playback::Change::generation);
  CHECK(!p.video(0, false, "before IDR", now));
  CHECK(!p.video(0, true, {}, now));
  CHECK(p.video(0, true, "key", now) && p.video(1, false, "delta", now));
  CHECK(counts[M::rx_reject] == 3 && counts[M::rx_queue] == 2 && counts[M::pending_max] == 2);
  CHECK(p.apply({2, 0, 0, false, false}) == Playback::Change::generation);
  CHECK(counts[M::rx_evict] == 2 && p.queue.empty());
  CHECK(p.video(2, true, "key", now));
  CHECK(p.video(2'000'000, false, "jump", now));
  CHECK(p.video(2'000'001, false, "waiting", now));
  CHECK(p.queue.empty() && counts[M::rx_reject] == 5 && counts[M::rx_evict] == 3);
  CHECK(p.video(2'000'002, true, "IDR", now) && p.queue.pop().key);
  CHECK(counts[M::rx_queue] == 4 && counts[M::pending_max] == 2);
  p.queue.audio_received(2'400'000, 480, now + 400ms);
  CHECK(!p.queue.decoded_due(2, now + 400ms) && counts[M::late_drop] == 0);
  CHECK(!p.queue.decoded_due(2'000'002, now + 400ms) && counts[M::late_drop] == 1);
  counts.enabled = false;
  CHECK(p.video(2'000'003, false, "delta", now + 400ms));
  CHECK(p.queue.pending() == 1 && counts[M::rx_queue] == 4);
}

void frame_slots() {
  CHECK(supports_moonlight_playout(media()));
  auto tag = media();
  tag.audio = true;
  CHECK(supports_moonlight_playout(tag));
  tag.audio_capable = false;
  CHECK(!supports_moonlight_playout(tag));
  tag = media();
  tag.dynamic = false;
  CHECK(!supports_moonlight_playout(tag));
  tag = media();
  tag.chroma = 444;
  CHECK(!supports_moonlight_playout(tag));
  tag = media();
  tag.bits = 8;
  CHECK(!supports_moonlight_playout(tag));
  tag.color = "709";
  CHECK(supports_moonlight_playout(tag));
  tag.color = "p3";
  CHECK(!supports_moonlight_playout(tag));
  tag.color = "709";
  tag.moonlight = false;
  CHECK(!supports_moonlight_playout(tag));

  const auto now = Clock::now();
  using Frames = MoonlightFrames<std::shared_ptr<int>>;
  Frames frames;
  Frames::Storage skipped;
  std::size_t count{};
  frames.push(std::make_shared<int>(0), now);
  CHECK(!frames.select(now - 1ms, skipped, count));
  CHECK(*frames.select(now + 36ms, skipped, count) == 0 && count == 0);
  frames.push(std::make_shared<int>(1), now + 50ms);
  frames.push(std::make_shared<int>(2), now + 66ms);
  frames.push(std::make_shared<int>(3), now + 90ms);
  CHECK(frames.full());
  CHECK(*frames.select(now + 65ms, skipped, count) == 1 && count == 0);
  CHECK(*frames.select(now + 90ms, skipped, count) == 3 && count == 1);
  CHECK(*skipped[0].frame == 2 && frames.empty());

  Playback split(media(), moonlight_playout_lead);
  CHECK(split.apply({1, 0, 0, false, false}) == Playback::Change::generation);
  CHECK(split.video(0, true, "start", now));
  const auto first = split.ticket();
  CHECK(split.current(first) && split.queue.pop().key);
  CHECK(split.queue.decoded_due(0, now) == now + 80ms);
  CHECK(split.mark_decoded(first, 0));
  split.mark_selected(0);
  CHECK(split.can_present(first));
  // A leap in PTS on a P frame does not create a false random access point.
  CHECK(split.video(2'000'000, false, "jump", now + 10ms));
  CHECK(!split.current(first) && !split.queue.synced() && split.queue.empty());
  CHECK(split.snapshot().decoded_pts_us == 0 && split.snapshot().selected_pts_us == 0);
  CHECK(split.video(2'016'666, false, "orphan", now + 20ms) && split.queue.empty());
  CHECK(split.video(2'033'333, true, "new IDR", now + 30ms));
  const auto second = split.ticket();
  CHECK(second.generation == first.generation && second.revision != first.revision);
  CHECK(split.current(second) && split.queue.clock_pts() == 2'033'333);
  CHECK(!split.can_present(second) && !split.mark_decoded(first, 0));
  CHECK(split.queue.pop().due == now + 110ms);
  CHECK(split.mark_decoded(second, 2'033'333));
  split.mark_selected(2'033'333);
  split.lose_reference();
  CHECK(!split.can_present(second));
  CHECK(split.snapshot().decoded_pts_us == 2'033'333 && split.snapshot().selected_pts_us == 2'033'333);
  CHECK(split.apply({2, 0, 0, false, true}) == Playback::Change::generation);
  CHECK(split.snapshot().received_pts_us == -1 && split.snapshot().decoded_pts_us == -1 &&
        split.snapshot().selected_pts_us == -1);

  Playback overflow(media(), 80ms);
  CHECK(overflow.apply({1, 0, 0, false, false}) == Playback::Change::generation);
  CHECK(overflow.video(0, true, "start", now) && overflow.queue.pop().key);
  const auto overflow_ticket = overflow.ticket();
  CHECK(overflow.mark_decoded(overflow_ticket, 0));
  overflow.mark_selected(0);
  for (int index = 1; index <= static_cast<int>(VideoQueue::max_frames) + 1; ++index)
    CHECK(overflow.video(index * 5000, false, "delta", now + index * 5ms));
  const auto overflow_stats = overflow.snapshot();
  CHECK(overflow_stats.resyncs == 1 && overflow_stats.pending == 0 &&
        overflow_stats.decoded_pts_us == 0 && overflow_stats.selected_pts_us == 0);
  CHECK(!overflow.can_present(overflow_ticket));

  VideoQueue late_audio(true, 80ms);
  CHECK(late_audio.push(0, true, "key", now) && late_audio.pop().key);
  late_audio.audio_received(1'500'000, 480, now + 1550ms);
  CHECK(!late_audio.decoded_due(0, now + 1550ms) && late_audio.anchor() == now + 80ms);
  VideoQueue slow(true, 80ms);
  for (int index = 0; index < 12; ++index) {
    const auto pts = index * 33'333;
    const auto decoded_at = now + std::chrono::microseconds(pts) + 400ms;
    CHECK(slow.push(pts, index == 0, "slow", now + std::chrono::microseconds(pts)));
    CHECK(slow.pop().pts == pts);
    slow.audio_received(pts + 330'000, 480, decoded_at);
    const auto due = slow.decoded_due(pts, decoded_at);
    CHECK((index == 8) == due.has_value());
    if (due) CHECK(*due == now + 80ms + std::chrono::microseconds(pts));
  }
  VideoQueue sparse(true, 80ms);
  CHECK(sparse.push(0, true, "key", now) && sparse.pop().key);
  CHECK(sparse.decoded_due(0, now + 1550ms) == now + 80ms);

  Playback legacy(media());
  CHECK(legacy.apply({1, 0, 0, false, false}) == Playback::Change::generation);
  CHECK(legacy.video(0, true, "legacy", now) && legacy.queue.anchor() == now + 250ms);
}

struct MemoryAudio {
  Audio::Clock::time_point now{Clock::time_point{} + 1h};
  std::array<std::promise<Audio::Submit>, 2> callbacks;
  std::atomic<std::size_t> starts{};
  Audio audio{[this](void* stop, const Audio::Submit& submit) {
                const auto index = starts++;
                CHECK(index < callbacks.size());
                callbacks[index].set_value(submit);
                return WaitForSingleObject(stop, 3000) == WAIT_OBJECT_0;
              }, [this] { return now; }};

  ~MemoryAudio() {
    auto worker = audio.retire();
    if (worker.joinable()) worker.join();
  }
  Audio::Submit endpoint(std::size_t index) {
    auto ready = callbacks.at(index).get_future();
    CHECK(ready.wait_for(2s) == std::future_status::ready);
    return ready.get();
  }
  Audio::Pull driver(std::size_t index) {
    return [submit = endpoint(index)](void* out, unsigned samples) {
      return submit(out, samples, 0, 0us, {});
    };
  }
  void expect(const Audio::Pull& pull, char mark) {
    QByteArray bytes(1920, '?');
    CHECK(pull(bytes.data(), 480) == (mark ? 480u : 0u));
    CHECK(bytes == QByteArray(1920, mark));
  }
};

void audio_clock(std::chrono::milliseconds lead, bool audible_from_start) {
  MemoryAudio output;
  auto& audio = output.audio;
  Playback playback(media(), lead);
  auto revision = audible_from_start ? 1u : 0u;
  const auto change = [&](qint64 cut, bool enabled) {
    const auto ticket = playback.ticket();
    const auto clock = playback.queue.anchor();
    CHECK(playback.apply({1, ++revision, cut, enabled, false}, &audio) == Playback::Change::mix);
    CHECK(playback.ticket() == ticket && playback.queue.anchor() == clock);
  };
  const auto send = [&](qint64 pts, char marker) {
    CHECK(playback.allow_audio(pts, 1920) && audio.push(pts, QByteArray(1920, marker)));
    playback.queue.audio_received(pts, 480, output.now);
  };

  const auto start = output.now;
  CHECK(playback.apply({1, revision, 0, audible_from_start, false}, &audio) == Playback::Change::generation);
  CHECK(playback.video(0, true, "key", start));
  CHECK(playback.queue.pop().due == start + lead);
  audio.schedule(0, playback.queue.anchor(), true);
  if (audible_from_start) send(0, 'a');
  // The actual first decoded output arrives after the selected prebuffer.
  // Both choices must move the PCM and video anchor by the same 30 ms.
  const auto anchor = start + lead + 30ms;
  Audio::Pull pull;
  if (audible_from_start) {
    pull = output.driver(0);
    output.now = anchor - 1ms;
    output.expect(pull, 0);  // Opening the endpoint cannot play ahead of the decoder.
  } else {
    CHECK(!playback.allow_audio(0, 1920) && output.starts == 0);
  }
  output.now = anchor;
  CHECK(playback.queue.decoded_due(0, output.now) == anchor);
  audio.decoded(0, playback.queue.anchor());
  if (audible_from_start) output.expect(pull, 'a');
  else CHECK(output.starts == 0);  // Negotiated audio without PCM has no endpoint.

  output.now = anchor + 200ms;
  if (!audible_from_start) {
    change(100'000, true);
    send(100'000, 'x');  // Authorized but too late for the common playout cursor.
    CHECK(output.starts == 0);
    send(210'000, 'b');
    pull = output.driver(0);
  }
  output.expect(pull, 0);
  if (audible_from_start) send(210'000, 'b');
  change(220'000, true);
  send(220'000, 'c');
  change(230'000, true);
  CHECK(!playback.allow_audio(229'999, 1920));
  send(230'000, 'd');
  CHECK(output.starts == 1);
  for (char marker : {'b', 'c', 'd'}) {
    output.now += 10ms;
    output.expect(pull, marker);
  }
  change(240'000, false);
  CHECK(!playback.allow_audio(240'000, 1920));
  output.expect(pull, 0);
  change(250'000, true);
  send(250'000, 'e');
  const auto next = output.driver(1);
  output.now = anchor + 250ms;
  output.expect(pull, 0);
  output.expect(next, 'e');
  audio.mute(true);
  output.expect(next, 0);
}

void trim_late_audio(bool padded) {
  MemoryAudio output;
  auto& audio = output.audio;
  const auto due = output.now + 80ms;
  audio.schedule(0, due, true);
  CHECK(audio.push(0, QByteArray(1920, 'a')));
  const auto submit = output.endpoint(0);
  const Audio::Pull pull = [&submit](void* out, unsigned samples) {
    return submit(out, samples, 0, 0us, {});
  };
  output.expect(pull, 0);
  audio.decoded(0, due);
  output.now = due;
  output.expect(pull, 'a');
  output.now = due + (padded ? 35ms : 40ms);
  CHECK(audio.push(10'000, QByteArray(1920, 'x')));  // The cursor is still at 10 ms.
  CHECK(audio.push(35'000, QByteArray(1920, 'b')));  // Keep only the half crossing the deadline.
  QByteArray buffer(480 * 4, '?');
  CHECK(submit(buffer.data(), 480, padded ? 240u : 0u, 0us, {}) == 240);
  CHECK(buffer == QByteArray(240 * 4, 'b') + QByteArray(240 * 4, 0));

  output.now = due + 50ms;
  CHECK(audio.push(50'000, QByteArray(1920, 'c')));
  CHECK(audio.switch_mix(60'000));
  CHECK(audio.push(60'000, QByteArray(1920, 'd')));
  output.expect(pull, 'c');
  output.now = due + 60ms;
  output.expect(pull, 'd');
  CHECK(audio.push(70'000, QByteArray(1920, 'e')));
  CHECK(audio.push(80'000, QByteArray(1920, 'f')));
  output.now = due + 71ms;
  output.expect(pull, 'e');  // Mild jitter does not make a hole in the PCM.
  output.now = due + 79ms;
  output.expect(pull, 'f');  // An early callback cannot rewind a consumed sample.
  audio.mute(true);
  output.expect(pull, 0);
}

void continuous_mix_before_first_pull(bool decoded_already) {
  MemoryAudio output;
  auto& audio = output.audio;
  Playback playback(media(), 80ms);
  CHECK(playback.apply({1, 1, 0, true, false}, &audio) == Playback::Change::generation);
  CHECK(playback.video(0, true, "key", output.now) && playback.queue.pop().key);
  const auto due = playback.queue.anchor();
  audio.schedule(0, due, true);
  CHECK(audio.push(0, QByteArray(1920, 'a')));
  const auto pull = output.driver(0);  // Opened but has not pulled any samples.
  if (decoded_already) {
    CHECK(playback.queue.decoded_due(0, output.now) == due);
    audio.decoded(0, due);
  }
  CHECK(playback.apply({1, 2, 10'000, true, false}, &audio) == Playback::Change::mix);
  CHECK(!playback.allow_audio(9'999, 1920));
  CHECK(audio.push(10'000, QByteArray(1920, 'b')));
  CHECK(playback.apply({1, 3, 20'000, true, false}, &audio) == Playback::Change::mix);
  CHECK(!playback.allow_audio(19'999, 1920));
  CHECK(audio.push(20'000, QByteArray(1920, 'c')));
  output.now = due + (decoded_already ? 0ms : 25ms);
  if (!decoded_already) {
    CHECK(playback.queue.decoded_due(0, output.now) == output.now);
    audio.decoded(0, playback.queue.anchor());
  }
  QByteArray buffer(3 * 1920, '?');
  CHECK(output.starts == 1 && pull(buffer.data(), 1440) == 1440);
  CHECK(buffer == QByteArray(1920, 'a') + QByteArray(1920, 'b') + QByteArray(1920, 'c'));
}

enum class EarlyCut { cancel, generation, skipped_revision, crossing_packet, muted, expired, legacy };
void reject_mix_before_first_pull(EarlyCut cut) {
  MemoryAudio output;
  auto& audio = output.audio;
  const bool legacy = cut == EarlyCut::legacy;
  Playback playback(media(), legacy ? std::nullopt : std::optional{80ms});
  CHECK(playback.apply({1, 1, 0, true, false}, &audio) == Playback::Change::generation);
  CHECK(playback.video(0, true, "key", output.now) && playback.queue.pop().key);
  const auto due = playback.queue.anchor();
  audio.schedule(0, due, !legacy);
  CHECK(audio.push(0, QByteArray(cut == EarlyCut::crossing_packet ? 3840 : 1920, 'a')));
  const auto pull = output.driver(0);
  if (cut == EarlyCut::muted) audio.mute(true);
  if (cut == EarlyCut::expired) output.now = due + 20ms;
  const bool new_generation = cut == EarlyCut::generation;
  const bool enabled = cut != EarlyCut::cancel;
  const auto revision = cut == EarlyCut::skipped_revision ? 3u : 2u;
  CHECK(playback.apply({new_generation ? 2u : 1u, revision, 10'000, enabled, false}, &audio) ==
      (new_generation ? Playback::Change::generation : Playback::Change::mix));
  output.now = std::max(output.now, due);
  audio.decoded(0, due);
  output.expect(pull, 0);
  if (cut == EarlyCut::crossing_packet) {
    CHECK(playback.allow_audio(10'000, 1920) && audio.push(10'000, QByteArray(1920, 'b')));
    const auto next = output.driver(1);
    output.now = due + 10ms;
    output.expect(next, 'b');
  }
}

#include "windows_cast_layout_cases.hpp"

enum class Point { none, decode, draw, submit };
enum class Response { normal, busy, occluded, replace_busy, redraw, error };
struct Probe {
  explicit Probe(Point position) : point(position) {}
  const Point point;
  const DWORD gui = GetCurrentThreadId();
  std::binary_semaphore resume{0};
  std::atomic<bool> blocked{};
  std::atomic<int> decoded{}, resets{}, submitted{}, created{}, destroyed{}, first{}, failures{}, released{};
  std::atomic<qint64> last_submitted{-1};
  std::atomic<Response> response{Response::normal};
  layout_cases::Probe layout;

  void hold(Point here) {
    if (point == here && !blocked.exchange(true)) CHECK(resume.try_acquire_for(3s));
  }
};

struct MemoryVideo {
  struct Frame { qint64 pts_us; bool hardware; };
  using FramePtr = std::shared_ptr<const Frame>;
  enum class DecodeStatus { ok, need_key, fatal };
  enum class PresentStatus { idle, busy, occluded, rejected, submitted };
  struct DecodeResult { DecodeStatus status; std::vector<FramePtr> frames; };
  static inline std::shared_ptr<Probe> next;
  const std::shared_ptr<Probe> probe = next;
  const DWORD owner = GetCurrentThreadId();
  const HWND hwnd;
  layout_cases::Layer layer;
  FramePtr staged;
  PresentStatus status{PresentStatus::idle};
  std::atomic<bool> lost{};
  std::uint64_t count{};

  MemoryVideo(HWND target, const CastMedia& tag) : hwnd(target), layer{probe->layout, tag.size} {
    CHECK(owner != probe->gui && IsWindow(hwnd) && supports_moonlight_playout(tag));
    ++probe->created;
  }
  ~MemoryVideo() {
    CHECK(owner == GetCurrentThreadId() && IsWindow(hwnd));
    ++probe->destroyed;
  }
  bool moonlight() const { return true; }
  bool device_lost() const { return lost; }
  DecodeResult decode_frame(qint64 pts, bool, const QByteArray& bytes) {
    CHECK(owner != GetCurrentThreadId() && probe->gui != GetCurrentThreadId());
    probe->hold(Point::decode);
    ++probe->decoded;
    if (bytes == "device lost") {
      lost = true;
      return {DecodeStatus::fatal, {}};
    }
    if (bytes == "need key") return {DecodeStatus::need_key, {}};
    if (bytes == "empty") {
      ++probe->layout.empty;
      return {DecodeStatus::ok, {}};
    }
    if (bytes == "fatal") return {DecodeStatus::fatal, {}};
    return {DecodeStatus::ok, {std::make_shared<Frame>(Frame{pts, bytes != "software"})}};
  }
  void reset_decode() {
    CHECK(owner != GetCurrentThreadId());
    ++probe->resets;
  }
  bool stage_frame(const FramePtr& frame) {
    CHECK(owner == GetCurrentThreadId());
    staged = frame;
    return true;
  }
  bool stage(qint64, bool, const QByteArray&) { fail(__LINE__, "serial stage"); }
  qint64 decoded_pts() const { fail(__LINE__, "serial output"); }
  void discard_staged() { staged.reset(); }
  bool refresh(bool, const PresentationGate& gate) {
    CHECK(owner == GetCurrentThreadId());
    ++probe->layout.refreshes;
    status = PresentStatus::idle;
    if (!staged) return true;
    const auto response = probe->response.load();
    if (response == Response::error) return false;
    if (response == Response::busy || (response == Response::replace_busy && staged->pts_us == 0)) {
      status = PresentStatus::busy;
      return true;
    }
    if (response == Response::occluded) {
      status = PresentStatus::occluded;
      return true;
    }
    if (!gate.draw_and_present([&] { probe->hold(Point::draw); }, [&](auto admission) {
          CHECK(admission.owns_lock());
          admission.unlock();
          probe->hold(Point::submit);
          layer.submitted();
          probe->last_submitted = staged->pts_us;
          ++probe->submitted;
          ++count;
        })) status = PresentStatus::rejected;
    else status = PresentStatus::submitted;
    if (response != Response::redraw) staged.reset();
    return true;
  }
  bool compose(const CastViewLayout& requested, const PresentationGate& gate, CastViewLayout& applied) {
    return layer.compose(requested, gate, applied);
  }
  bool conceal() { return layer.conceal(); }
  PresentStatus last_present_status() const { return status; }
  bool can_map() const { return false; }
  std::uint64_t presented() const { return count; }
};

void check_layout(layout_cases::Case which) {
  const auto p = std::make_shared<Probe>(Point::none);
  MemoryVideo::next = p;
  layout_cases::run<MemoryVideo>(p, media(), which);
  MemoryVideo::next.reset();
}

void trace_presentation(Response initial, Point block = Point::none) {
  const auto probe = std::make_shared<Probe>(block);
  probe->response = initial;
  MemoryVideo::next = probe;
  QWidget surface;
  const auto hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
  CHECK(IsWindow(hwnd) && !surface.isVisible());
  const auto trace = std::make_shared<Counters>();
  auto& counts = *trace;
  CastPlaybackEvents events;
  events.trace = trace;
  events.failed_generation = [probe](quint64) { ++probe->failures; };
  const Audio::Driver muted = [](void*, const Audio::Pull&) -> bool {
    fail(__LINE__, "silent audio endpoint opened");
  };
  Player<MemoryVideo> player(&surface, hwnd, media(), events, muted, 0ms);
  CHECK(player.set_playback_state({1, 0, 0, false, false}));
  player.video(0, true, block == Point::decode ? "fatal" : "key");
  if (block != Point::none) {
    wait_until([&] { return probe->blocked.load(); });
    // A new generation invalidates both a pending success and a fatal decode.
    CHECK(player.set_playback_state({2, 0, 0, false, false}));
    player.video(1, true, "software");
    probe->resume.release();
    wait_until([&] { return counts[M::presented] == 1; });
    CHECK(probe->last_submitted == 1 && counts[M::software] == 1);
    CHECK(counts[M::decode_error] == 0 && counts[M::redraw] == 0);
  } else if (initial == Response::error) {
    wait_until([&] { return probe->failures == 1; }, true);
    CHECK(counts[M::render_error] == 1 && counts[M::presented] == 0);
  } else if (initial == Response::normal) {
    wait_until([&] { return counts[M::presented] == 1 && player.applied_view_layout().valid(); });
    probe->response = Response::busy;
    player.video(1, false, "pending");
    wait_until([&] { return counts[M::busy] > 0; });
    const auto zoom = layout_cases::zoom(media().size, 1);
    player.set_view_layout(zoom);
    wait_until([&] { return player.applied_view_layout() == zoom; });
    CHECK(probe->last_submitted == 0 && counts[M::presented] == 1 && counts[M::redraw] == 0);
    probe->response = Response::occluded;
    wait_until([&] { return counts[M::occluded] > 0; });
    const auto pan = layout_cases::zoom(media().size, 2);
    player.set_view_layout(pan);
    wait_until([&] { return player.applied_view_layout() == pan; });
    CHECK(probe->submitted == 1 && counts[M::selected] == 2);
    // Neither change may consume the dirty image. A normal poll must retry it.
    probe->response = Response::normal;
    wait_until([&] { return counts[M::presented] == 2; });
    CHECK(probe->last_submitted == 1 && counts[M::selected] == 2 && counts[M::redraw] == 0);
  } else {
    wait_until([&] { return counts[M::busy] > 0; });
    CHECK(counts[M::presented] == 0 && counts[M::hardware] == 1);
    if (initial == Response::replace_busy) {
      player.video(1, false, "empty");
      player.video(2, false, "software");
      wait_until([&] { return counts[M::presented] == 1; });
      CHECK(counts[M::decode] == 3 && counts[M::decoded] == 2 && counts[M::software] == 1);
      CHECK(counts[M::selected] == 2 && counts[M::selected_pts_us] == 2 &&
            counts[M::decoded_pts_us] == 2 && probe->last_submitted == 2);
    } else {
      const auto zoom = layout_cases::zoom(media().size, 1);
      player.set_view_layout(zoom);
      probe->response = Response::occluded;
      player.mapping(false);
      wait_until([&] { return counts[M::occluded] > 0; });
      CHECK(counts[M::presented] == 0 && !player.applied_view_layout().valid());
      CHECK(!probe->layout.commits);
      probe->response = Response::redraw;
      player.mapping(true);
      wait_until([&] { return counts[M::presented] == 1 && player.applied_view_layout() == zoom; });
      player.mapping(false);
      wait_until([&] { return counts[M::redraw] > 0; });
      CHECK(counts[M::presented] == 1 && counts[M::selected] == 1);
    }
  }
  player.retire([probe] { ++probe->released; });
  wait_until([&] { return probe->released == 1; });
  CHECK(DestroyWindow(hwnd) && !surface.isVisible());
  MemoryVideo::next.reset();
}

enum class Scenario { stop_decode, stop_wait, stop_draw, stop_submit, recover, replace, cold, device_rebuild };
void run(Scenario scenario) {
  Point point = Point::none;
  if (scenario == Scenario::stop_decode || scenario == Scenario::recover || scenario == Scenario::cold)
    point = Point::decode;
  if (scenario == Scenario::stop_draw || scenario == Scenario::replace) point = Point::draw;
  if (scenario == Scenario::stop_submit) point = Point::submit;
  const auto probe = std::make_shared<Probe>(point);
  MemoryVideo::next = probe;
  QWidget surface;
  const auto hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                   GetModuleHandleW(nullptr), nullptr);
  CHECK(IsWindow(hwnd) && !surface.isVisible());
  CastPlaybackEvents events;
  const auto trace = std::make_shared<Counters>();
  auto& counts = *trace;
  events.trace = trace;
  events.first_frame_generation = [probe](quint64 generation) {
    CHECK(generation > 0 && GetCurrentThreadId() == probe->gui);
    ++probe->first;
  };
  events.failed_generation = [probe, scenario](quint64 generation) {
    CHECK(scenario == Scenario::device_rebuild && generation == 1 && ++probe->failures == 1);
  };
  const Audio::Driver muted = [](void*, const Audio::Pull&) -> bool {
    fail(__LINE__, "silent audio endpoint opened");
  };
  auto player = std::make_unique<Player<MemoryVideo>>(&surface, hwnd, media(), events, muted,
      scenario == Scenario::stop_wait ? 800ms : moonlight_playout_lead);
  CHECK(player->set_playback_state({1, 0, 0, false, false}));
  wait_until([&] { return probe->created == 1; });  // Approval warms the owner before its first IDR.
  const auto started = Clock::now();
  player->video(0, true, "key");
  if (scenario == Scenario::stop_wait) {
    wait_until([&] { return player->playback_stats().decoded_pts_us == 0; });
    CHECK(probe->submitted == 0);
  } else if (scenario != Scenario::device_rebuild) {
    wait_until([&] { return probe->blocked.load(); });
  }
  if (scenario == Scenario::recover) {
    for (int index = 1; index <= static_cast<int>(VideoQueue::max_frames) + 1; ++index)
      player->video(index * 5000, false, "overflow");
    CHECK(player->playback_stats().resyncs == 1 && player->playback_stats().pending == 0);
    player->video(500'000, true, "recover");
    probe->resume.release();
    wait_until([&] { return probe->first == 1; }, true);
    CHECK(probe->last_submitted == 500'000 && probe->resets == 1 && probe->submitted == 1);
    player->video(510'000, false, "need key");
    wait_until([&] {
      const auto stats = player->playback_stats();
      return stats.resyncs == 2 && stats.decoded_pts_us == 500'000 && stats.selected_pts_us == 500'000;
    });
    player->video(520'000, false, "orphan");
    player->video(530'000, true, "recover again");
    wait_until([&] { return probe->submitted == 2; });
    CHECK(probe->last_submitted == 530'000 && probe->resets == 2 && probe->first == 1);
  } else if (scenario == Scenario::cold) {
    constexpr qint64 interval = 16'667;
    for (int index = 1; index <= 33; ++index) player->video(index * interval, false, "cold");
    std::this_thread::sleep_until(started + 520ms);
    probe->resume.release();
    wait_until([&] { return probe->first == 1; }, true);
    CHECK(probe->last_submitted >= 400'000);
    wait_until([&] { return probe->last_submitted == 33 * interval; });
    CHECK(Clock::now() - started < 950ms && probe->submitted <= 11 && probe->decoded == 34);
  } else if (scenario == Scenario::device_rebuild) {
    wait_until([&] { return probe->first == 1; }, true);
    player->video(16'667, false, "device lost");
    wait_until([&] {
      const auto stats = player->playback_stats();
      return probe->created == 2 && probe->destroyed == 1 && stats.resyncs == 1 &&
             stats.decoded_pts_us == 0 && stats.selected_pts_us == 0;
    });
    player->video(33'334, false, "orphan");
    player->video(50'000, true, "recovery IDR");
    wait_until([&] { return probe->last_submitted == 50'000; });
    CHECK(probe->submitted == 2);
    player->video(66'667, false, "device lost");
    wait_until([&] { return probe->failures == 1; }, true);
    CHECK(probe->created == 2);
  } else if (scenario == Scenario::replace) {
    CHECK(player->set_playback_state({2, 0, 0, false, true}));
    CHECK(player->set_playback_state({3, 0, 0, false, false}));
    player->video(16'667, true, "resume");
    probe->resume.release();
    wait_until([&] { return probe->first == 1; }, true);
    CHECK(probe->last_submitted == 16'667 && probe->submitted == 1 && probe->destroyed == 1);
  } else if (scenario == Scenario::stop_submit) {
    for (int index = 1; index <= 12; ++index) player->video(index * 16667, false, "delta");
    // Driver backpressure doesn't block decoder progress or let it run beyond
    // the three pending surfaces. The frame in Present already left the lane.
    wait_until([&] { return probe->decoded == 4 && player->playback_stats().pending == 9; });
  }
  const auto before = Clock::now();
  player->retire([probe] { ++probe->released; });
  player->retire([] { fail(__LINE__, "duplicate release"); });
  CHECK(Clock::now() - before < 250ms && IsWindow(hwnd));
  if (scenario == Scenario::stop_decode || scenario == Scenario::stop_draw ||
      scenario == Scenario::stop_submit) {
    CHECK(probe->released == 0);
    probe->resume.release();
  }
  wait_until([&] { return probe->released == 1; });
  player.reset();
  QCoreApplication::processEvents();
  CHECK(probe->destroyed == probe->created);
  if (scenario == Scenario::stop_submit || scenario == Scenario::stop_draw ||
      scenario == Scenario::stop_decode || scenario == Scenario::stop_wait)
    CHECK(counts[M::presented] == 0 && counts[M::redraw] == 0 && counts[M::gate_drop] == 0);
  if (scenario == Scenario::stop_decode) CHECK(counts[M::decode] == 1 && counts[M::decoded] == 0);
  if (scenario == Scenario::recover)
    CHECK(counts[M::decode_error] == 0 && counts[M::decoded] == 2 &&
          counts[M::rx_evict] == VideoQueue::max_frames && counts[M::rx_reject] == 2);
  if (scenario == Scenario::device_rebuild) CHECK(counts[M::decode_error] == 2);
  if (scenario == Scenario::cold)
    CHECK(counts[M::late_drop] > 0 && counts[M::late_drop] + counts[M::selected] == 34);
  if (scenario != Scenario::cold) {
    const bool first = scenario == Scenario::recover || scenario == Scenario::replace ||
                       scenario == Scenario::device_rebuild;
    CHECK(probe->first == static_cast<int>(first));
    CHECK(probe->submitted == (scenario == Scenario::recover || scenario == Scenario::device_rebuild ? 2 :
        (scenario == Scenario::stop_submit || scenario == Scenario::replace) ? 1 : 0));
  }
  CHECK(DestroyWindow(hwnd) && !surface.isVisible());
  MemoryVideo::next.reset();
}
}  // namespace

int main(int argc, char** argv) {
  const bool view_only = argc == 2 && QByteArray(argv[1]) == "--view-layout";
  CHECK((argc == 1 || view_only) && qputenv("QT_QPA_PLATFORM", "offscreen"));
  QApplication app(argc, argv);
  CHECK(app.platformName() == "offscreen");
  if (!view_only) {
    queue_counts();
    frame_slots();
  }
  trace_presentation(Response::busy);
  trace_presentation(Response::replace_busy);
  trace_presentation(Response::error);
  trace_presentation(Response::normal);
  trace_presentation(Response::normal, Point::decode);
  trace_presentation(Response::normal, Point::submit);
  using layout_cases::Case;
  for (const auto which : {Case::delayed, Case::future, Case::future_reset,
                           Case::lost, Case::reconnect, Case::resync})
    check_layout(which);
  if (!view_only) {
    trim_late_audio(false);
    trim_late_audio(true);
    continuous_mix_before_first_pull(false);
    continuous_mix_before_first_pull(true);
    for (const auto cut : {EarlyCut::cancel, EarlyCut::generation, EarlyCut::skipped_revision,
                           EarlyCut::crossing_packet, EarlyCut::muted, EarlyCut::expired, EarlyCut::legacy})
      reject_mix_before_first_pull(cut);
    for (const auto lead : {moonlight_playout_lead, 250ms})
      for (bool active : {false, true}) audio_clock(lead, active);
  }
  for (const auto scenario : {Scenario::stop_decode, Scenario::stop_wait, Scenario::stop_draw,
                              Scenario::stop_submit, Scenario::recover, Scenario::replace,
                              Scenario::cold, Scenario::device_rebuild})
    run(scenario);
}

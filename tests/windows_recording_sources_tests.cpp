#include "platform/windows/windows_recording_sources.hpp"

#include <windows.h>
#include <audioclient.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

using namespace hdrshot;
using namespace hdrshot::recording_media;
using namespace hdrshot::windows_recording;
using namespace std::chrono_literals;

namespace {
using Point = RecordingClock::time_point;
using Phase = RecordingSourcePhase;
using Fault = RecordingSourceError;
using Identity = std::shared_ptr<const RecordingSourceIdentity>;

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

Point grid_now() {
  const auto ticks = RecordingClock::now().time_since_epoch().count();
  return Point{Time{ticks / 100 * 100}};
}

struct Packet {
  Point at;
  float value;
  HRESULT result{S_OK};
  std::shared_future<void> gate{};
  HRESULT release{S_OK};
};

// Always supplied, including in negative cases. No real endpoint discovery,
// activation, render support, or playback exists in this test harness.
class Device final : public IAudioCaptureClient {
 public:
  void add(Packet packet) {
    std::lock_guard lock(mutex_);
    packets_.push_back(std::move(packet));
  }

  IAudioCaptureClient* open() {
    ++opens;
    if (++in_use != 1) overlap = true;
    owner_ = GetCurrentThreadId();
    position_ = 0;
    if (opening.valid()) opening.wait_for(2s);
    return this;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++in_use; }
  ULONG STDMETHODCALLTYPE Release() override {
    if (owner_ != GetCurrentThreadId()) crossed = true;
    return --in_use;
  }
  HRESULT STDMETHODCALLTYPE GetNextPacketSize(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** data, UINT32* frames, DWORD* flags,
                                      UINT64* position, UINT64* stamp) override {
    if (owner_ != GetCurrentThreadId()) crossed = true;
    Packet packet{};
    {
      std::lock_guard lock(mutex_);
      if (packets_.empty()) return AUDCLNT_S_BUFFER_EMPTY;
      packet = std::move(packets_.front());
      packets_.pop_front();
    }
    ++reads;
    if (packet.gate.valid()) packet.gate.wait_for(2s);
    if (FAILED(packet.result)) return packet.result;
    values_.fill(packet.value);
    *data = reinterpret_cast<BYTE*>(values_.data());
    *frames = 480;
    *flags = packet.value == 0.f ? AUDCLNT_BUFFERFLAGS_SILENT : 0;
    *position = position_;
    release_ = packet.release;
    *stamp = packet.at.time_since_epoch().count() / 100;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 frames) override {
    if (owner_ != GetCurrentThreadId() || frames != 480) crossed = true;
    if (SUCCEEDED(release_)) position_ += frames;
    ++buffers;
    return release_;
  }

  std::atomic<unsigned> opens{}, reads{}, buffers{};
  std::atomic<ULONG> in_use{};
  std::atomic<bool> overlap{}, crossed{};
  std::shared_future<void> opening{};

 private:
  DWORD owner_{};
  UINT64 position_{};
  HRESULT release_{S_OK};
  std::array<float, 960> values_{};
  std::mutex mutex_;
  std::deque<Packet> packets_;
};

class Harness {
 public:
  static constexpr SessionId id{17};
  static constexpr RecordingAudioScope scope{19};
  std::shared_ptr<RecordingScopeGate> gate = std::make_shared<RecordingScopeGate>(scope);
  std::array<Device, 2> device;
  std::mutex mutex;
  std::deque<std::function<void()>> gui;
  std::array<std::uint64_t, 2> generation{};
  DisplaySnapshot display{};
  std::array<RecordingSourceUpdate, 2> status{};
  std::vector<RecordingSourceUpdate> updates;
  std::vector<RecordingDiagnostic> diagnostics;
  std::atomic<unsigned> wakes{}, revokes{};
  std::optional<SessionId> attempt;
  Timeline timeline;
  Audio audio;
  AudioSources inputs;

  explicit Harness(QueueLimits limits = {48000, 512})
      : audio(id.value, 48000, limits),
        inputs(scope, [this](std::function<void()> fn) {
          std::lock_guard lock(mutex);
          gui.push_back(std::move(fn));
        }, [this](Source source) { return device[static_cast<std::size_t>(source)].open(); }) {}

  void deliver() {
    std::deque<std::function<void()>> ready;
    {
      std::lock_guard lock(mutex);
      ready.swap(gui);
    }
    for (auto& fn : ready) fn();
  }

  void wait(const auto& condition, const char* message, bool service_gui = true) {
    const auto deadline = RecordingClock::now() + 1500ms;
    for (;;) {
      if (service_gui) deliver();
      if (condition()) return;
      check(RecordingClock::now() < deadline, message);
      std::this_thread::sleep_for(1ms);
    }
  }

  void set(std::size_t i, bool enabled, bool retry = false, Identity token = {}) {
    RecordingSourceCommand cmd{scope, static_cast<RecordingAudioSource>(i), ++generation[i], attempt,
        enabled, RecordingClock::now(), display, gate, retry, std::move(token)};
    check(inputs.set(cmd, [this, i](RecordingSourceUpdate update) {
      auto& previous = status[i];
      check(update.source == static_cast<RecordingAudioSource>(i) && update.scope == scope, "source/scope");
      check(update.attempt == attempt && update.generation == generation[i], "stale UI update");
      if (previous.generation == update.generation && previous.attempt == update.attempt)
        check(update.sequence > previous.sequence && update.at >= previous.at, "event order");
      previous = update;
      updates.push_back(std::move(update));
    }), "command refused");
  }

  RecordingRequest request() const {
    RecordingRequest req{};
    req.attempt = id;
    req.scope_gate = gate;
    req.audio_scope = scope;
    req.resolved.selection.display = display;
    req.source_generation = generation;
    return req;
  }

  void bind() {
    const auto req = request();
    check(inputs.bind(req, [this] { ++revokes; }, [this] { ++wakes; }), "bind");
    attempt = id;
    check(!inputs.bind(req), "attempt rebound");
  }

  void pump(Point through = RecordingClock::now(), bool finishing = false) {
    inputs.pump(audio, timeline, RecordingClock::now(), through.time_since_epoch(), finishing,
        [this](RecordingEvent event) { diagnostics.push_back(std::get<RecordingDiagnostic>(std::move(event))); });
    deliver();
  }

  void ready(std::size_t i) {
    wait([&] {
      if (attempt) pump();
      return status[i].phase == Phase::active && status[i].generation == generation[i] &&
             status[i].attempt == attempt;
    }, "device did not activate without a first packet");
  }

  std::uint8_t mask() {
    std::uint8_t result = 0;
    check(inputs.snapshot([&](auto value, auto ids, auto at) {
      result = value;
      check(at <= RecordingClock::now(), "unexpected future boundary");
      for (unsigned i = 0; i < 2; ++i)
        check(ids[i] == ((value & (1 << i)) ? generation[i] : 0), "generation snapshot");
    }), "missing snapshot");
    return result;
  }

  void released() {
    unsigned count = 0;
    inputs.close([&] { ++count; });
    inputs.close([&] { ++count; });
    wait([&] { return count == 2; }, "release not delivered");
    for (const auto& d : device)
      check(!d.in_use && !d.overlap && !d.crossed, "early release, duplicate owner or wrong thread");
  }
};

void preview_and_promotion() {
  Harness h;
  auto& system = h.device[0];
  auto& mic = h.device[1];
  check(!system.opens && !mic.opens, "implicit device activation");
  h.set(0, true);
  h.ready(0);
  check(!mic.opens, "system-only request opened microphone");
  const auto preview_at = grid_now() - 30ms;
  system.add({preview_at, -.875f});
  system.add({preview_at + 10ms, .125f});
  h.wait([&] { return h.status[0].peak == .875f; }, "preview did not retain interval peak");
  h.wait([&] { return h.status[0].peak == 0; }, "idle preview retained previous peak");
  h.set(1, true);
  h.ready(1);

  // Hold GetBuffer across promotion. Its timestamp is deliberately newer
  // than the first valid recording packet. Reusing this clock will fail.
  std::promise<void> preview;
  mic.add({grid_now() + 125ms, .9375f, S_OK, preview.get_future().share()});
  h.wait([&] { return mic.reads == 1; }, "held preview did not enter");
  auto stale = h.request();
  ++stale.source_generation[1];
  check(!h.inputs.bind(stale), "promoted a different generation");
  h.bind();
  preview.set_value();
  h.ready(0);
  h.ready(1);
  check(h.mask() == 3 && h.status[0].sequence == 1 && h.status[1].sequence == 1 &&
        h.status[0].peak == 0.f && h.status[1].peak == 0.f, "bad attempt snapshot");
  check(system.opens == 1 && mic.opens == 1, "promotion reopened a device");
  const auto origin = grid_now() + 10ms;
  check(h.timeline.start(origin.time_since_epoch()), "start");
  for (unsigned i = 0; i != 4; ++i) {
    system.add({origin - 5ms + i * 10ms, .25f});
    mic.add({origin - 5ms + i * 10ms, .125f});
  }
  h.wait([&] {
    h.pump(origin + 25ms);
    return h.audio.queued_blocks(Source::system) == 3 && h.audio.queued_blocks(Source::microphone) == 3;
  }, "promotion lost usable packets");
  auto batch = h.audio.pull(h.timeline, (origin + 25ms).time_since_epoch(), 4096);
  check(batch && batch->frame_count == 1200 && batch->active_mask == 3, "first-frame clip");
  check(!batch->capture_floor && !cast_capture_floor_us(h.timeline, *batch),
        "clipped input acquired a new capture time");
  for (std::size_t i = 0; i != 3; ++i) {
    constexpr float expected[] = {.375f, .25f, .125f};
    check(std::ranges::all_of(batch->interleaved[i], [&](float value) { return value == expected[i]; }),
          "preview leaked or wrong mix");
  }
  h.wait([&] {
    h.pump();
    return h.status[0].peak == .25f && h.status[1].peak == .125f;
  }, "actual independent peaks");
  unsigned called = 0;
  check(h.inputs.submit(*batch, [&] { ++called; }), "fresh stereo rejected");
  auto wrong = *batch;
  wrong.active_mask = 1;
  check(!h.inputs.submit(wrong, [&] { ++called; }), "mismatched mask accepted");
  const auto before = h.revokes.load();
  mic.add({grid_now(), 0, AUDCLNT_E_DEVICE_INVALIDATED});
  h.wait([&] { return h.status[1].phase == Phase::failed; }, "device invalidation");
  check(h.mask() == 1 && h.revokes > before && h.status[1].peak == 0 &&
        h.status[1].error == Fault::disconnected, "terminal fault did not revoke only microphone");
  check(!h.inputs.submit(*batch, [&] { ++called; }) && called == 1, "stale mix admitted");
  h.pump();
  check(h.diagnostics.size() == 1 && h.diagnostics[0].source_generation == 1 &&
        h.diagnostics[0].generation.has_value(), "terminal diagnostics missing");
  h.set(0, false);
  check(!h.mask(), "all-off not immediate");
  h.set(1, true);
  h.ready(1);
  check(h.mask() == 2 && mic.opens == 2, "explicit retry");
  h.gate->interrupt(RecordingClock::now());
  check(!h.inputs.snapshot([](auto, auto, auto) {}), "interruption left gate open");
  h.released();
}

void slow_open_and_stale_commands() {
  Harness h;
  std::promise<void> allow;
  auto& mic = h.device[1];
  mic.opening = allow.get_future().share();
  h.set(1, true);
  h.wait([&] { return mic.opens == 1; }, "mic opening");
  h.bind();
  h.set(0, true);
  h.ready(0);
  check(h.mask() == 1, "one stalled device blocked the other");
  h.set(1, false);
  h.set(1, true);
  h.set(1, false);
  h.set(1, true);
  check(mic.opens == 1 && h.mask() == 1, "second activation overtook teardown");
  allow.set_value();
  h.ready(1);
  check(mic.opens == 2 && h.mask() == 3, "stale or intermediate request reopened");
  RecordingSourceCommand stale{h.scope, RecordingAudioSource::microphone, 4, h.id,
      false, grid_now(), {}, h.gate};
  check(!h.inputs.set(stale, {}) && h.mask() == 3, "old generation closed current device");
  stale.generation = 6;
  stale.attempt.reset();
  check(!h.inputs.set(stale, {}), "preview command after promotion");
  stale.attempt = h.id;
  stale.scope_gate = std::make_shared<RecordingScopeGate>(h.scope);
  check(!h.inputs.set(stale, {}), "unrelated scope token");
  const auto revokes = h.revokes.load();
  h.set(1, false);
  check(h.revokes > revokes && h.mask() == 1, "disable did not revoke before returning");
  h.released();
}

void unchanged_mix_while_opening() {
  Harness h;
  h.bind();
  h.set(0, true);
  h.ready(0);
  const auto before = h.revokes.load();
  Point began{};
  check(h.inputs.snapshot([&](auto, auto, Point at) { began = at; }), "initial mix");
  Batch pending{};
  pending.active_mask = 1;
  pending.source_generation = {h.generation[0], 0};
  auto unchanged = [&] {
    check(h.inputs.snapshot([&](auto mask, auto ids, Point at) {
      check(mask == 1 && pending.source_generation == ids && at == began, "request moved mix boundary");
    }), "missing healthy mix");
    check(h.revokes == before && h.inputs.submit(pending, [] {}), "pending input cut the healthy mix");
  };

  std::promise<void> allow;
  auto& mic = h.device[1];
  mic.opening = allow.get_future().share();
  h.set(1, true);
  h.wait([&] { return mic.in_use == 1; }, "pending open");
  unchanged();
  h.set(1, false);
  unchanged();
  allow.set_value();
  h.wait([&] { return !mic.in_use; }, "cancelled owner");
  unchanged();
  // A rejected device identity and a failed retry have no effective interval.
  h.set(1, true, true, h.status[0].identity);
  h.wait([&] { return h.status[1].phase == Phase::failed; }, "retry identity failure");
  unchanged();
  h.set(1, true, true);
  unchanged();
  h.set(1, true);
  h.ready(1);
  check(h.mask() == 3 && h.revokes == before + 1 && !h.inputs.submit(pending, [] {}),
        "new active lane did not revoke old mix exactly once");
  h.set(1, false);
  check(h.mask() == 1 && h.revokes == before + 2, "active switch-off missed revocation");
  h.released();
  check(h.revokes == before + 3, "duplicate or missing scope revocation");
}

void mixed_capture_time() {
  Harness h;
  h.bind();
  for (std::size_t i = 0; i < 2; ++i) {
    h.set(i, true);
    h.ready(i);
  }
  const auto start = grid_now() + 1ms;
  const auto end = start + 30ms;
  check(h.timeline.start(start.time_since_epoch()), "capture origin");
  // Deliver both lanes late. The first silent microphone packet ends one
  // QPC tick after 10 ms, so only one output tap of batch two uses it.
  std::this_thread::sleep_until(end);
  for (int i = 0; i <= 3; ++i) {
    h.device[0].add({start + i * 10ms, .25f});
    h.device[1].add({start + i * 10ms + (i == 1 ? 100ns : 0ns), i ? .125f : 0.f});
  }
  h.wait([&] {
    h.pump(end);
    return h.audio.queued_blocks(Source::system) == 3 && h.audio.queued_blocks(Source::microphone) == 3;
  }, "missing capture anchors");
  auto pull = [&] {
    auto batch = h.audio.pull(h.timeline, end.time_since_epoch(), 480);
    check(batch && batch->frame_count == 480 && batch->active_mask == 3 && batch->gaps.empty(),
          "missing dual-source samples");
    return std::move(*batch);
  };
  const auto first = pull();
  const auto crossing = pull();
  const auto fresh = pull();
  check(cast_capture_floor_us(h.timeline, first) == 0 &&
        cast_capture_floor_us(h.timeline, crossing) == 0 &&
        cast_capture_floor_us(h.timeline, fresh) == 20000, "incorrect mixed capture floor");
  check(crossing.first_frame == 480 && crossing.interleaved[0][0] == .25f &&
        crossing.interleaved[0][2] == .375f && crossing.interleaved[2][0] == 0.f &&
        crossing.interleaved[2][1] == .125f, "single silent tap did not cross the batch boundary");
  h.released();
}

void transient_buffer_failure(bool on_release) {
  Harness h;
  h.bind();
  h.set(0, true);
  h.set(1, true);
  h.ready(0);
  h.ready(1);
  const auto before = h.revokes.load();
  const auto start = grid_now() + 1ms;
  const auto end = start + 30ms;
  check(h.timeline.start(start.time_since_epoch()), "recovery origin");
  for (int i = 0; i < 4; ++i) h.device[0].add({start + i * 10ms, .125f});
  auto& mic = h.device[1];
  mic.add({start, .875f});
  if (on_release) mic.add({start + 10ms, .9375f, S_OK, {}, AUDCLNT_E_BUFFER_ERROR});
  else mic.add({start + 10ms, .9375f, AUDCLNT_E_BUFFER_ERROR});
  // Same device position and QPC as the failed buffer. Only the successful
  // retry can anchor a new run. The preceding packet has no valid endpoint.
  mic.add({start + 10ms, .25f});
  mic.add({start + 20ms, .5f});
  mic.add({end, 0.f});
  h.wait([&] {
    h.pump(end);
    return h.audio.queued_blocks(Source::microphone) == 2 && h.audio.queued_blocks(Source::system) == 3;
  }, "temporary buffer error did not recover");
  check(mic.opens == 1 && h.mask() == 3 && h.revokes == before && h.status[1].identity->retry_valid(),
        "buffer error changed device or mix");
  check(std::ranges::any_of(h.diagnostics, [&](const RecordingDiagnostic& d) {
    return d.kind == RecordingDiagnostic::Kind::fault && d.source == RecordingAudioSource::microphone &&
           d.source_generation == 1 && d.generation && d.hresult == std::uint32_t(AUDCLNT_E_BUFFER_ERROR) &&
           d.api == (on_release ? "capture_release_buffer" : "capture_get_buffer");
  }), "temporary error lost its original diagnostic");
  h.gate->interrupt(end);
  h.released();
  h.pump(end, true);
  const auto batch = h.audio.pull(h.timeline, end.time_since_epoch(), 1440);
  check(batch && batch->frame_count == 1440 && batch->gaps.size() == 1 &&
        batch->gaps[0].source == Source::microphone && batch->gaps[0].end_frame == 480, "gap timing");
  for (std::size_t i = 0; i < 1440; ++i) {
    const float expected = i < 480 ? 0.f : i < 960 ? .25f : .5f;
    check(batch->interleaved[2][i] == expected && batch->interleaved[1][2 * i] == .125f &&
          batch->interleaved[0][2 * i] == expected + .125f, "stretched input or healthy lane lost");
  }
}

void late_release_error() {
  Harness h;
  h.bind();
  h.set(1, true);
  h.ready(1);
  std::promise<void> release;
  auto& mic = h.device[1];
  mic.add({grid_now(), .25f, S_OK, release.get_future().share(), E_FAIL});
  h.wait([&] { return mic.reads == 1; }, "no borrowed buffer");
  h.gate->interrupt(RecordingClock::now());
  bool retired = false;
  h.inputs.close([&] { retired = true; });
  release.set_value();
  h.wait([&] { return retired; }, "device did not retire");
  const auto facts = h.inputs.finish_media();
  check(facts.size() == 1 && facts[0].kind == RecordingDiagnostic::Kind::cleanup &&
        facts[0].api == "capture_release_buffer" && facts[0].hresult == std::uint32_t(E_FAIL) &&
        facts[0].phase == "finish" && facts[0].source == RecordingAudioSource::microphone &&
        facts[0].source_generation == 1 && facts[0].generation, "late cleanup error lost or relabeled");
  check(h.inputs.finish_media().empty() && !h.inputs.pending(), "cleanup replayed");
}

void identity_and_denial() {
  Identity token;
  {
    Harness h;
    h.set(1, true);
    h.ready(1);
    token = h.status[1].identity;
    check(bool(token), "no identity");
    h.released();
  }
  Harness h;
  h.set(0, true, true, token);
  h.wait([&] { return h.status[0].phase == Phase::failed; }, "mismatched retry not rejected");
  check(!h.device[0].opens && h.status[0].error == Fault::disconnected, "wrong device opened");
  h.set(1, true, true);
  h.wait([&] { return h.status[1].phase == Phase::failed; }, "missing retry identity");
  check(!h.device[1].opens, "automatically selected a different microphone");
  h.set(1, true, true, token);
  h.ready(1);
  const auto current = h.status[1].identity;
  check(current && token->retry_valid() && current != token, "retry reused the old owner");
  h.device[1].add({grid_now(), 0, E_ACCESSDENIED});
  h.wait([&] { return h.status[1].phase == Phase::failed; }, "permission loss");
  check(h.status[1].error == Fault::permission_denied && !h.status[1].identity, "denial attribution");
  check(!current->retry_valid() && token->retry_valid(), "permission loss tagged the wrong owner");
  h.bind();
  check(h.mask() == 0 && h.device[1].opens == 1, "failed source reopened on bind");
  h.released();
}

void retry_after_promotion() {
  Identity healthy;
  {
    Harness h;
    h.set(1, true);
    h.ready(1);
    healthy = h.status[1].identity;
    h.bind();
    h.ready(1);
    check(healthy && h.status[1].identity == healthy && h.device[1].opens == 1,
          "preview promotion did not keep the selected owner");
    h.gate->close(RecordingClock::now());
    (void)h.inputs.finish_media();
    h.released();
    check(healthy->retry_valid(), "normal scope retirement invalidated a healthy device");
  }
  Harness next;
  next.set(1, true, true, healthy);
  next.ready(1);
  const auto reopened = next.status[1].identity;
  check(reopened && reopened != healthy && reopened->retry_valid(), "missing fresh owner token");
  next.set(1, false);
  check(!reopened->retry_valid() && healthy->retry_valid(), "explicit disable left a retry selection");
  next.released();
}

void cancellation_racing_failure(bool after_media) {
  Harness h;
  h.set(1, true);
  h.ready(1);
  const auto token = h.status[1].identity;
  h.bind();
  h.ready(1);
  auto& mic = h.device[1];
  std::promise<void> release;
  mic.add({grid_now(), 0, AUDCLNT_E_DEVICE_INVALIDATED, release.get_future().share()});
  h.wait([&] { return mic.reads == 1; }, "no pending read during startup");
  if (!after_media) {
    // The GUI still sees 'active'. Invalidate its queued failure by closing
    // the scope before the GUI processes any more messages.
    release.set_value();
    h.wait([&] { return !mic.in_use; }, "failure not queued", false);
    check(!token->retry_valid(), "retry stayed live until GUI delivery");
  }
  h.gate->close(RecordingClock::now());
  const auto facts = h.inputs.finish_media();
  if (after_media) {
    check(mic.in_use == 1 && token->retry_valid(), "abandoned input was released early");
    release.set_value();
  } else {
    check(std::ranges::any_of(facts, [](const RecordingDiagnostic& fact) {
      return fact.hresult == std::uint32_t(AUDCLNT_E_DEVICE_INVALIDATED) && fact.source_generation == 1;
    }), "lost terminal fact at cancellation");
  }
  h.released();
  check(h.status[1].phase == Phase::active && h.status[1].identity == token && !token->retry_valid(),
        "late failure replayed to GUI or left stale retry enabled");
  Harness next;
  next.set(1, true, true, token);
  next.wait([&] { return next.status[1].phase == Phase::failed; }, "invalid retry admitted");
  check(!next.device[1].opens && next.status[1].error == Fault::disconnected,
        "cancelled stale retry opened the device");
  next.released();
}

void bounded_tail(bool interrupt) {
  Harness h;
  std::promise<void> release;
  h.set(1, true);
  h.ready(1);
  h.bind();
  h.ready(1);
  const auto at = grid_now() + 1ms;
  check(h.timeline.start(at.time_since_epoch()), "tail timeline");
  auto& mic = h.device[1];
  mic.add({at, .625f});
  mic.add({at + 10ms, 0.f, S_OK, release.get_future().share()});
  h.wait([&] { return mic.reads == 2; }, "tail not held");
  const auto cut = at + 5ms;
  check(h.timeline.stop(cut.time_since_epoch()), "stop");
  if (interrupt) h.gate->interrupt(cut);
  else h.gate->close(cut);
  bool retired = false;
  h.inputs.close([&] { retired = true; });
  h.pump(cut, true);
  check(!retired && h.inputs.pending() != interrupt, "tail or release barrier");
  release.set_value();
  h.wait([&] { return retired; }, "driver still held");
  h.pump(cut, true);
  check(!h.inputs.pending(), "tail did not end");
  auto block = h.audio.pull(h.timeline, cut.time_since_epoch(), 480);
  check(block && block->frame_count == 240, "movie tail sample count");
  check(std::ranges::all_of(block->interleaved[2], [&](float v) { return v == (interrupt ? 0.f : .625f); }),
        "late anchor escaped cutoff or crossed interruption");
  h.released();
}

void backpressure() {
  Harness h({480, 1});
  h.bind();
  check(!h.mask() && !h.device[0].opens && !h.device[1].opens, "default not silent");
  h.set(1, true);
  h.ready(1);
  const auto at = grid_now() + 1ms;
  check(h.timeline.start(at.time_since_epoch()), "origin");
  for (unsigned i = 0; i != 6; ++i)
    h.device[1].add({at + i * 10ms, float(i) / 8.f});
  h.wait([&] { return h.device[1].buffers == 6; }, "fixture packets");
  const auto through = at + 50ms;
  unsigned index = 0;
  h.wait([&] {
    h.pump(through);
    if (auto batch = h.audio.pull(h.timeline, through.time_since_epoch(), 960)) {
      check(batch->frame_count == 480 && batch->interleaved[2].front() == float(index) / 8.f,
            "backpressure changed samples");
      ++index;
    }
    return index == 5;
  }, "full media queue did not recover");
  check(!h.inputs.pending() && h.audio.used_through(h.timeline, through.time_since_epoch()).microphone,
        "active silence or charged input lost");
  h.released();
}

void paused_activation() {
  Harness h;
  h.bind();
  const auto at = grid_now();
  check(h.timeline.start((at - 10ms).time_since_epoch()) &&
        h.timeline.pause(at.time_since_epoch(), at.time_since_epoch()), "pause");
  h.set(0, true);
  h.ready(0);
  h.set(0, false);
  h.pump();
  const auto now = grid_now() + 1ms;
  check(h.timeline.resume(now.time_since_epoch(), now.time_since_epoch()), "resume");
  h.audio.refresh_levels(h.timeline);
  const auto through = (now + 10ms).time_since_epoch();
  check(h.audio.used_through(h.timeline, through) == Selection{} &&
        h.audio.target_frames(h.timeline, through) == 0, "pause-only activity created a track");
  h.released();
}

void move_selection() {
  Harness h;
  h.display.id = DisplayId{12};
  h.set(0, true);
  h.ready(0);
  auto other = h.request();
  other.resolved.selection.display.id = DisplayId{19};
  check(!h.inputs.bind(other), "live preview changed display without closing");
  h.set(0, false);
  h.display.id = DisplayId{19};
  h.set(1, true);
  h.ready(1);
  h.display.point_pixel_scale = 1.5;
  h.bind();
  h.ready(1);
  check(h.mask() == 2 && h.device[0].opens == 1, "target move reopened closed input");
  h.released();

  Harness silent;
  silent.set(1, true);
  silent.ready(1);
  silent.set(1, false);
  silent.display.id = DisplayId{23};
  ++silent.generation[0];  // Simulate a request refused by preflight.
  silent.bind();
  check(!silent.mask() && !silent.device[0].opens, "failed preview blocked a silent movie");
  silent.released();
}

void stuck_driver() {
  Harness h;
  std::promise<void> release;
  h.bind();
  h.set(1, true);
  h.ready(1);
  const auto start = grid_now() + 1ms;
  check(h.timeline.start(start.time_since_epoch()), "stalled driver timeline");
  auto& mic = h.device[1];
  mic.add({start, .75f, S_OK, release.get_future().share()});
  h.wait([&] { return mic.reads == 1; }, "read not held");
  const auto end = start + 10ms;
  h.gate->close(end);
  check(h.timeline.stop(end.time_since_epoch()), "stalled driver cutoff");
  bool retired = false;
  const auto before = RecordingClock::now();
  h.inputs.close([&] { retired = true; });
  check(RecordingClock::now() - before < 200ms, "GUI waited for capture");
  h.wait([&] {
    h.pump(end, true);
    return !h.inputs.pending();
  }, "driver prevented finalization");
  check(!retired && mic.in_use == 1, "outstanding COM owner prematurely retired");
  h.pump(end, true);
  auto batch = h.audio.pull(h.timeline, end.time_since_epoch(), 480);
  check(batch && batch->frame_count == 480 && batch->gaps.size() == 1 &&
        batch->gaps[0].reason == GapReason::final, "stalled endpoint prevented bounded zero-fill");
  release.set_value();
  h.wait([&] { return retired; }, "driver release lost");
  check(!h.inputs.pending(), "late data accepted beyond grace period");
  h.released();
}

void abandoned_media() {
  Harness h;
  std::promise<void> release;
  h.bind();
  h.set(0, true);
  h.ready(0);
  const auto at = grid_now();
  auto& device = h.device[0];
  device.add({at, .25f});
  device.add({at + 10ms, .5f});
  device.add({at + 20ms, 0.f, S_OK, release.get_future().share()});
  h.wait([&] { return device.reads == 3; }, "held final call");
  check(h.inputs.pending(), "no residual input");
  h.gate->close(at + 15ms);
  const auto facts = h.inputs.finish_media();
  check(facts.size() == 1 && facts[0].kind == RecordingDiagnostic::Kind::cleanup &&
        facts[0].reason == "source_timeout" && facts[0].source == RecordingAudioSource::system &&
        facts[0].phase == "finish" && facts[0].source_generation == 1 && facts[0].generation &&
        facts[0].limit == Time(30ms).count(), "pending cleanup not reported");
  check(!h.inputs.pending() && device.in_use == 1, "abandonment retained input or waited on the owner");
  release.set_value();
  h.released();
  check(!h.inputs.pending(), "finalized input revived by a late anchor");
}
}  // namespace

int main() {
  try {
    preview_and_promotion();
    slow_open_and_stale_commands();
    unchanged_mix_while_opening();
    mixed_capture_time();
    transient_buffer_failure(false);
    transient_buffer_failure(true);
    late_release_error();
    identity_and_denial();
    retry_after_promotion();
    cancellation_racing_failure(false);
    cancellation_racing_failure(true);
    bounded_tail(false);
    bounded_tail(true);
    backpressure();
    paused_activation();
    move_selection();
    stuck_driver();
    abandoned_media();
    std::cout << "Windows dynamic recording sources passed (in-memory only)\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

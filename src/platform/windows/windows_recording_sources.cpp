#include "platform/windows/windows_recording_sources.hpp"
#include "platform/windows/windows_recording_sources_device.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace hdrshot::windows_recording {
namespace {
using namespace recording_media;
using namespace std::chrono_literals;
using Point = RecordingClock::time_point;
using Mode = source_device::Mode;
using Phase = RecordingSourcePhase;
using Fault = RecordingSourceError;
using Fact = RecordingDiagnostic;
using Identity = std::shared_ptr<const RecordingSourceIdentity>;
constexpr std::size_t max_packets = 2048;
constexpr auto tail_grace = 500ms;
constexpr auto cleanup_grace = 30ms;
constexpr auto report_period = 100ms;
std::atomic<std::uint64_t> endpoint_instances{};

RecordingAudioSource external(Source source) {
  return source == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone;
}

// A new native owner is allocated even on an explicit retry with the same
// physical device. It remains charged until every COM interface is released.
struct Owner {
  const std::uint64_t generation;
  const std::uint64_t instance;
};

struct Boundary {
  Source source;
  std::uint64_t generation;
  Point at;
  bool enabled;
  std::function<void()> notify;
};

struct Input {
  explicit Input(Source which) : source(which) {}
  const Source source;
  std::uint64_t generation{}, sequence{};
  std::optional<Owner> owner;
  RecordingPort::SourceHandler handler;
  // Invalidate queued preview/peak calls without retaining the scope.
  std::shared_ptr<std::atomic_bool> ticket;
  Phase phase{};
  Fault error{};
  Identity identity;
  Point requested{}, report_at{};
  float peak{};

  Time last_anchor{};
  std::deque<PcmBlock> queue;
  std::size_t bytes{}, packets{}, max_bytes{};
  std::optional<Fact> overflow;
  std::jthread thread;
};

struct Consumption {
  // Serial media thread only, never read on an endpoint or GUI thread.
  std::uint64_t active{};
  Time last_end{};
  bool gap{};
};

std::uint8_t active_mask(const std::array<std::uint64_t, 2>& ids) {
  return static_cast<std::uint8_t>((ids[0] ? 1 : 0) | (ids[1] ? 2 : 0));
}
}  // namespace

struct AudioSources::Impl {
  Impl(RecordingAudioScope id, Dispatch gui, AudioCapture::ClientFactory make)
      : scope(id), dispatch(std::move(gui)), factory(std::move(make)) {}

  const RecordingAudioScope scope;
  const Dispatch dispatch;
  const AudioCapture::ClientFactory factory;
  std::mutex mutex;
  std::condition_variable changed;
  std::shared_ptr<RecordingScopeGate> gate;
  std::optional<DisplaySnapshot> display;
  std::optional<SessionId> attempt;
  bool closed{}, live{}, media_done{}, diagnostics_done{};
  Point effective{};
  Revoke revoke;
  std::function<void()> wake;
  std::vector<RecordingPort::SourceReleased> releases;
  std::size_t workers{};
  std::deque<Boundary> boundaries;
  std::deque<Fact> diagnostics;
  std::array<Consumption, 2> consumed{};
  std::array<Input, 2> inputs{Input(Source::system), Input(Source::microphone)};

  bool open() const { return !closed && gate && gate->open(); }

  bool matches(const std::shared_ptr<RecordingScopeGate>& token) const {
    return !closed && token && token->scope == scope && token->open() && (!gate || token == gate);
  }

  bool same_target(const DisplaySnapshot& screen) const {
    if (!display || (display->id == screen.id && display->display_identity == screen.display_identity))
      return true;
    // The selection can move after the session closes both previews. An
    // old endpoint may still be retiring, but no activation can follow it.
    return !attempt && std::ranges::none_of(inputs, [](const Input& lane) {
      return lane.phase == Phase::opening || lane.phase == Phase::active;
    });
  }

  std::array<std::uint64_t, 2> active() const {
    return {inputs[0].phase == Phase::active ? inputs[0].generation : 0,
            inputs[1].phase == Phase::active ? inputs[1].generation : 0};
  }

  void signal() {
    changed.notify_all();
    if (wake) wake();
  }

  void released() {
    if (!closed || workers) return;
    for (auto& release : releases) dispatch(std::move(release));
    releases.clear();
  }

  std::function<void()> notice(Input& lane, Point at, bool meter = false) const {
    if (!lane.handler) return {};
    if (!lane.ticket) lane.ticket = std::make_shared<std::atomic_bool>(false);
    auto update = RecordingSourceUpdate{scope, external(lane.source), lane.generation, attempt,
        ++lane.sequence, lane.phase, at, meter ? std::exchange(lane.peak, 0.f) : 0.f, lane.error,
        lane.phase == Phase::active ? lane.identity : Identity{}};
    return [handler = lane.handler, update = std::move(update), weak = std::weak_ptr(lane.ticket),
            token = gate, meter]() {
      auto ticket = weak.lock();
      if (!ticket || !token->open()) return;
      if (meter) ticket->store(false);
      handler(update);
    };
  }

  void report(Input& lane, Point now, float peak) {
    lane.peak = std::max(lane.peak, peak);
    if (now < lane.report_at || lane.ticket->exchange(true)) return;
    lane.report_at = now + report_period;
    dispatch(notice(lane, now, true));
  }

  void deactivate(Input& lane, Point at) {
    // Only active owns this generation's token. An opening retry carries
    // the previous healthy token solely for comparing device identities.
    if (lane.phase == Phase::active && lane.identity) lane.identity->invalidate_retry();
    // A pending open (including its failure or cancellation) never joined
    // the mix. It must not cut off the other input or move its media floor.
    if (attempt && lane.phase == Phase::active) {
      effective = at;
      boundaries.push_back({lane.source, lane.generation, at, false, {}});
      if (revoke) revoke();
    }
    lane.peak = 0;
    lane.ticket.reset();
    lane.phase = Phase::off;
  }

  void status(Input& lane, Point at) {
    auto call = notice(lane, at);
    if (attempt && lane.phase == Phase::active) {
      effective = at;
      boundaries.push_back({lane.source, lane.generation, at, true, std::move(call)});
    } else if (call) {
      dispatch(std::move(call));
    }
  }

  // Only a normal movie stop may finish a bounded, already-open device
  // interval. Explicit switch-off, invalidation and interruption do not drain.
  std::optional<Time> tail(const Input& lane, Point now) const {
    if (media_done || live || !attempt || lane.phase != Phase::active || !lane.owner || !gate || gate->interrupted())
      return {};
    const auto cutoff = gate->cutoff();
    if (!cutoff || now - *cutoff >= tail_grace || lane.last_anchor >= cutoff->time_since_epoch())
      return {};
    return cutoff->time_since_epoch();
  }

  Mode mode(const Input& lane, Owner id) const {
    if (!lane.owner || lane.owner->instance != id.instance || lane.generation != id.generation ||
        (lane.phase != Phase::opening && lane.phase != Phase::active)) return Mode::stop;
    if (!open()) return tail(lane, RecordingClock::now()) ? Mode::drain : Mode::stop;
    return attempt ? Mode::recording : Mode::preview;
  }

  bool start(Input& lane, Owner id, Identity identity, unsigned rate) {
    std::lock_guard lock(mutex);
    if (mode(lane, id) == Mode::stop || lane.phase != Phase::opening) return false;
    if (revoke) revoke();
    lane.phase = Phase::active;
    lane.identity = std::move(identity);
    lane.last_anchor = {};
    lane.max_bytes = 2ULL * rate * sizeof(float) * (lane.source == Source::system ? 2 : 1);
    const auto at = std::max(lane.requested, RecordingClock::now());
    lane.report_at = at + report_period;
    status(lane, at);
    signal();
    return true;
  }

  void admit(Input& lane, Owner id, PcmBlock&& block) {
    std::lock_guard lock(mutex);
    const auto stage = mode(lane, id);
    if (stage != Mode::recording && stage != Mode::drain) return;
    lane.last_anchor = block.source_time.end;
    if (stage == Mode::drain && block.source_time.begin >= gate->cutoff()->time_since_epoch()) return;
    const auto bytes = block.interleaved.size() * sizeof(float);
    if (lane.packets >= max_packets || lane.bytes + bytes > lane.max_bytes) {
      if (!lane.overflow) {
        lane.overflow = Fact{.kind = Fact::Kind::fault, .source = external(lane.source),
            .reason = "ingress_full", .count = 0, .generation = id.instance,
            .queued_packets = lane.packets, .max_packets = max_packets,
            .source_generation = id.generation};
      }
      ++*lane.overflow->count;
      return;
    }
    block.generation = id.generation;
    lane.queue.push_back(std::move(block));
    lane.bytes += bytes;
    ++lane.packets;
  }

  void problem(Input& lane, Owner id, Fact fact, Fault error) {
    std::lock_guard lock(mutex);
    // Preserve cleanup facts from the old owner. Never retag them as a
    // fault in the next activation.
    const bool current = mode(lane, id) != Mode::stop;
    if (!current && (error != Fault::none || fact.api == "capture_release_buffer"))
      fact.kind = Fact::Kind::cleanup;
    if (attempt && !diagnostics_done && (current || fact.kind == Fact::Kind::cleanup)) {
      fact.source_generation = id.generation;
      fact.generation = id.instance;
      if (!open()) fact.phase = "finish";
      if (diagnostics.size() < max_packets || error != Fault::none ||
          (closed && fact.kind == Fact::Kind::cleanup))
        diagnostics.push_back(std::move(fact));
    }
    if (!current || error == Fault::none || !open()) return;
    const auto now = RecordingClock::now();
    deactivate(lane, now);
    lane.phase = Phase::failed;
    lane.error = error;
    lane.identity.reset();
    status(lane, now);
    signal();
  }

  void worker(Input& lane) {
    std::unique_lock lock(mutex);
    for (;;) {
      changed.wait(lock, [&] { return closed || (open() && lane.phase == Phase::opening); });
      if (closed) break;
      const auto id = Owner{lane.generation, ++endpoint_instances};
      lane.owner.emplace(id);
      const auto expected = lane.identity;
      lock.unlock();
      source_device::run(lane.source, factory, expected, {
          [&] {
            std::lock_guard guard(mutex);
            return mode(lane, id);
          },
          [&](Identity identity, unsigned rate) { return start(lane, id, std::move(identity), rate); },
          [&](float peak) {
            std::lock_guard guard(mutex);
            if (mode(lane, id) == Mode::preview) report(lane, RecordingClock::now(), peak);
          },
          [&](PcmBlock&& block) { admit(lane, id, std::move(block)); },
          [&](Fact fact, Fault fault) { problem(lane, id, std::move(fact), fault); },
          [&](std::chrono::milliseconds interval) {
            std::unique_lock guard(mutex);
            if (mode(lane, id) != Mode::stop) changed.wait_for(guard, interval);
          }});
      lock.lock();
      lane.owner.reset();
      if (wake) wake();
    }
    --workers;
    changed.notify_all();
    released();
  }

  void enqueue(Input& lane) {
    if (lane.thread.joinable()) return;
    lane.thread = std::jthread([this, &lane] { worker(lane); });
    ++workers;
  }
};

AudioSources::AudioSources(RecordingAudioScope scope, Dispatch dispatch, AudioCapture::ClientFactory factory)
    : impl_(std::make_unique<Impl>(scope, std::move(dispatch), std::move(factory))) {}

AudioSources::~AudioSources() {
  close();
  for (auto& lane : impl_->inputs)
    if (lane.thread.joinable()) lane.thread.join();
}

bool AudioSources::set(RecordingSourceCommand command, RecordingPort::SourceHandler handler) {
  auto& state = *impl_;
  const auto i = static_cast<std::size_t>(command.source);
  std::lock_guard lock(state.mutex);
  if (i >= state.inputs.size() || command.scope != state.scope || !state.scope ||
      !state.matches(command.scope_gate) || command.attempt != state.attempt ||
      (command.enabled && (!handler || !state.same_target(command.display))))
    return false;
  auto& lane = state.inputs[i];
  if (command.generation <= lane.generation) return false;
  state.gate = std::move(command.scope_gate);
  if (command.enabled) state.display = std::move(command.display);
  const auto at = RecordingClock::now();
  state.deactivate(lane, at);
  lane.generation = command.generation;
  lane.sequence = 0;
  lane.requested = std::max(at, command.at);
  lane.identity = command.retry ? std::move(command.identity) : nullptr;
  lane.handler = std::move(handler);
  lane.error = Fault::none;
  if (command.enabled) {
    lane.phase = Phase::opening;
    if (command.retry && (!lane.identity || !lane.identity->retry_valid())) {
      lane.phase = Phase::failed;
      lane.error = Fault::disconnected;
    } else if (state.boundaries.size() >= max_packets) {
      // Always reserve termination. Reject a fresh open rather than lose
      // an already effective interval when the recorder is stalled.
      lane.phase = Phase::failed;
      lane.error = Fault::unavailable;
    } else {
      try {
        state.enqueue(lane);
      } catch (const std::system_error&) {
        lane.phase = Phase::failed;
        lane.error = Fault::unavailable;
      }
    }
  }
  state.status(lane, at);
  state.signal();
  return true;
}

bool AudioSources::bind(const RecordingRequest& request, Revoke revoke, std::function<void()> wake) {
  auto& state = *impl_;
  std::lock_guard lock(state.mutex);
  const auto& display = request.resolved.selection.display;
  if (!state.scope || state.attempt || !request.attempt.value || state.scope != request.audio_scope ||
      !state.matches(request.scope_gate) || !state.same_target(display)) return false;
  for (std::size_t i = 0; i != 2; ++i) {
    const auto& lane = state.inputs[i];
    if (request.source_generation[i] == lane.generation) continue;
    // The port can refuse a preview before it reaches us (for instance,
    // display validation failed). A never-admitted request owns no device
    // and may not prevent a silent movie or a healthy second input.
    if (request.source_generation[i] < lane.generation || request.resolved.audio.includes(external(lane.source)) ||
        lane.phase == Phase::opening || lane.phase == Phase::active) return false;
  }
  state.attempt = request.attempt;
  state.gate = request.scope_gate;
  state.display = display;
  state.live = bool(request.cast);
  state.revoke = std::move(revoke);
  state.wake = std::move(wake);
  state.effective = RecordingClock::now();
  for (auto& lane : state.inputs) {
    const auto generation = request.source_generation[static_cast<std::size_t>(lane.source)];
    if (generation != lane.generation) {
      lane.generation = generation;
      lane.phase = Phase::off;
      lane.handler = {};
      lane.identity.reset();
    }
    lane.peak = 0;
    lane.sequence = 0;
    lane.ticket.reset();
    lane.last_anchor = {};
    lane.report_at = state.effective + report_period;
    state.status(lane, state.effective);
  }
  state.signal();
  return true;
}

void AudioSources::close(RecordingPort::SourceReleased released) {
  auto& state = *impl_;
  std::lock_guard lock(state.mutex);
  if (!state.closed) {
    state.closed = true;
    for (auto& lane : state.inputs) {
      lane.ticket.reset();
      lane.peak = 0;
      lane.handler = {};
    }
    if (state.revoke) state.revoke();
    state.revoke = {};
    state.signal();
  }
  if (released) state.releases.push_back(std::move(released));
  state.released();
}

bool AudioSources::pending() const {
  auto& state = *impl_;
  std::lock_guard lock(state.mutex);
  if (!state.boundaries.empty()) return true;
  const auto now = RecordingClock::now();
  for (const auto& lane : state.inputs)
    if (lane.packets || (!state.open() && state.tail(lane, now))) return true;
  return false;
}

std::vector<RecordingDiagnostic> AudioSources::finish_media() {
  close();
  auto& state = *impl_;
  std::unique_lock lock(state.mutex);
  if (state.media_done) return {};
  state.media_done = true;
  for (auto& lane : state.inputs) {
    lane.queue.clear();
    lane.packets = lane.bytes = 0;
    if (lane.overflow) state.diagnostics.push_back(std::move(*lane.overflow));
    lane.overflow.reset();
    lane.identity.reset();
  }
  state.boundaries.clear();
  state.wake = {};
  state.changed.notify_all();
  // Stop() and an in-flight ReleaseBuffer may report after the last pump.
  // Bound this wait on the recorder thread only. A blocked owner continues
  // to hold the real retirement barrier even after diagnostics are sealed.
  const auto began = RecordingClock::now();
  if (!state.changed.wait_for(lock, cleanup_grace, [&] { return !state.workers; })) {
    const auto now = RecordingClock::now();
    for (const auto& lane : state.inputs) {
      if (!lane.owner) continue;
      state.diagnostics.push_back(Fact{.kind = Fact::Kind::cleanup, .source = external(lane.source),
          .reason = "source_timeout", .at = now, .observed = Time(now - began).count(),
          .limit = Time(cleanup_grace).count(), .phase = "finish", .generation = lane.owner->instance,
          .source_generation = lane.owner->generation});
    }
  }
  state.diagnostics_done = true;
  std::vector<Fact> result;
  result.reserve(state.diagnostics.size());
  for (auto& fact : state.diagnostics) result.push_back(std::move(fact));
  state.diagnostics.clear();
  return result;
}

bool AudioSources::snapshot(const Snapshot& callback) const {
  auto& state = *impl_;
  std::lock_guard lock(state.mutex);
  if (!state.open() || !state.attempt) return false;
  const auto ids = state.active();
  callback(active_mask(ids), ids, state.effective);
  return true;
}

bool AudioSources::submit(const Batch& batch, const std::function<void()>& call) const {
  auto& state = *impl_;
  std::lock_guard lock(state.mutex);
  if (!state.open() || !state.attempt || !batch.active_mask ||
      batch.source_generation != state.active() || batch.active_mask != active_mask(batch.source_generation))
    return false;
  call();
  return true;
}

void AudioSources::pump(Audio& audio, const Timeline& timeline, Point now, Time closed,
                        bool finishing, Post post) {
  auto& state = *impl_;
  std::uint64_t attempt{};
  std::array<std::size_t, 2> left{};
  std::deque<Boundary> boundaries;
  std::deque<Fact> diagnostics;
  {
    std::lock_guard lock(state.mutex);
    if (!state.attempt) return;
    attempt = state.attempt->value;
    boundaries.swap(state.boundaries);
    diagnostics.swap(state.diagnostics);
    for (std::size_t i = 0; i != 2; ++i) {
      auto& lane = state.inputs[i];
      left[i] = lane.packets;
      if (lane.overflow) {
        diagnostics.push_back(std::move(*lane.overflow));
        lane.overflow.reset();
      }
    }
  }

  // Install every control before delivering any snapshots or draining the
  // bounded ingress. Old packets keep their activation, even across a reopen.
  for (auto& boundary : boundaries) {
    const auto at = boundary.at.time_since_epoch();
    auto& lane = state.consumed[static_cast<std::size_t>(boundary.source)];
    const bool installed = boundary.enabled
        ? audio.activate(attempt, boundary.source, boundary.generation, at)
        : audio.close(attempt, boundary.source, boundary.generation, at);
    if (!installed) throw std::logic_error("Invalid recording source boundary");
    lane = {boundary.enabled ? boundary.generation : 0, at};
    if (boundary.notify) state.dispatch(std::move(boundary.notify));
  }
  for (auto& fact : diagnostics) post(std::move(fact));
  if (!timeline.origin()) return;

  // Take a finite snapshot, alternate endpoints, and keep each reservation
  // charged while Audio owns the decision to accept or retry the packet.
  std::optional<Time> capacity;
  while (left[0] || left[1]) {
    for (std::size_t i = 0; i != 2; ++i) {
      if (!left[i]) continue;
      --left[i];
      auto& lane = state.inputs[i];
      auto& consumed = state.consumed[i];
      auto block = [&] {
        std::lock_guard lock(state.mutex);
        auto next = std::move(lane.queue.front());
        lane.queue.pop_front();
        return next;
      }();
      const auto size = block.interleaved.size();
      const auto frames = size / (i ? 1 : 2);
      const auto gen = block.generation;
      const auto end = block.source_time.end;
      bool native{};
      const auto result = audio.push_recovering(attempt, lane.source, timeline, std::move(block), &native, true);
      if (result == PushResult::full) {
        if (const auto free = audio.release_through(lane.source, frames)) {
          capacity = std::min(capacity.value_or(*free), *free);
          std::lock_guard lock(state.mutex);
          lane.queue.push_front(std::move(block));
          left[i] = 0;
          continue;
        }
      }
      {
        std::lock_guard lock(state.mutex);
        --lane.packets;
        lane.bytes -= size * sizeof(float);
      }
      if (result == PushResult::accepted && native && consumed.active == gen) {
        consumed.last_end = std::max(consumed.last_end, end);
        if (consumed.gap && end > (now - tail_grace).time_since_epoch()) {
          consumed.gap = false;
          post(Fact{.kind = Fact::Kind::recovered, .source = external(lane.source),
                    .reason = "source_resumed", .at = now, .source_generation = gen});
        }
      } else if (result == PushResult::invalid || result == PushResult::full ||
                 result == PushResult::not_selected || result == PushResult::overlap) {
        post(Fact{.kind = Fact::Kind::fault, .source = external(lane.source),
                  .reason = result == PushResult::full ? "ingress_full" : "pcm_rejected",
                  .at = now, .source_generation = gen});
      }
    }
  }

  for (std::size_t i = 0; i != 2; ++i) {
    auto& lane = state.inputs[i];
    auto& consumed = state.consumed[i];
    const auto grace = state.live ? (consumed.gap ? 80ms : 180ms) : tail_grace;
    // During the bounded stop drain no ordinary playback timeout may
    // consume the last samples before their final anchor arrives.
    auto until = finishing ? Time::min() : std::min(closed, (now - grace).time_since_epoch());
    auto reason = GapReason::expired;
    {
      std::lock_guard lock(state.mutex);
      if (finishing && !lane.packets && !state.tail(lane, now)) {
        reason = GapReason::final;
        until = closed;
      } else if (capacity) {
        reason = GapReason::capacity;
        until = std::min(*capacity, closed);
      }
      if (lane.packets) until = std::min(until, lane.queue.front().source_time.begin);
    }
    // A later packet alone cannot prove a hole before it. Advance only
    // contiguous coverage and expire real gaps on the common host clock.
    const bool gap = audio.advance_gaps(attempt, lane.source, timeline, closed, until, reason);
    if (gap && !finishing && consumed.active && !consumed.gap && consumed.last_end <= until) {
      consumed.gap = true;
      post(Fact{.kind = Fact::Kind::fault, .source = external(lane.source),
                .reason = reason == GapReason::capacity ? "gap_capacity" : "source_timeout",
                .at = now, .source_generation = consumed.active});
    }
    if (!finishing && timeline.recording()) {
      std::lock_guard lock(state.mutex);
      if (state.open() && lane.phase == Phase::active && lane.generation == consumed.active &&
          now >= lane.report_at && !lane.ticket->load())
        state.report(lane, now, audio.take_level(lane.source).peak);
    }
  }
}

}  // namespace hdrshot::windows_recording

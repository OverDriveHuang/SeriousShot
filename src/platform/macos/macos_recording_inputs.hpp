#pragma once

// Private implementation of the Mac recording port. One Inputs object owns
// one selection, including the handoff to a movie or a share.
#include "platform/macos/macos_cast_sender.hpp"
#include "platform/macos/macos_recording_audio.hpp"

#import <AppKit/AppKit.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

namespace hdrshot::mac_inputs {
using Source = recording_media::Source;
using Phase = RecordingSourcePhase;
using Failure = RecordingSourceError;
using Clock = RecordingClock;
using Detail = RecordingSourceDetail;
using Stage = RecordingSourceStage;
using Api = RecordingSourceApi;
using Fact = RecordingSourceFact;

// A token is comparison-only. Never retain a device object, live permission,
// sample, or user-readable device name in it.
struct Endpoint final : RecordingSourceIdentity {
  Endpoint(Source source, std::string key) : source(source), key(std::move(key)) {}
  const Source source;
  const std::string key;
};

struct Device {
  virtual ~Device() = default;
  virtual Failure health() = 0;
};

struct Callbacks {
  std::function<bool()> valid;
  std::function<std::optional<SessionId>()> stamp;
  std::function<void(SessionId, std::optional<NativeAudioPacket>, AudioIssue)> sample;
  std::function<void(Failure)> failed;
  std::function<void(Failure, Detail, Clock::time_point)> structured_failure{};
  std::function<void(std::uint64_t, std::optional<NativeAudioPacket>, AudioIssue,
                     Clock::time_point)> admitted_sample{};
};

struct Open {
  Source source{};
  CGDirectDisplayID display{};
  bool exclude_application{};
  std::string endpoint;
  Callbacks callbacks;
  AudioDeviceID microphone_id{};
  // The real-time producer only loads this value. Zero means closed. Each
  // native instance owns its own token, changed in place on preview handoff.
  std::shared_ptr<std::atomic_uint64_t> admission{};
};

struct Backend {
  std::function<bool(CGDirectDisplayID)> safe;
  std::function<RecordingAudioStatus(Source)> permission;
  std::function<void(Source, std::function<bool()>, std::function<void(bool)>)> request;
  std::function<std::string(Source, CGDirectDisplayID)> endpoint;
  std::function<std::unique_ptr<Device>(Open)> open;
  std::function<std::string(AudioDeviceID, Detail&)> microphone_endpoint{};
  std::function<AudioDeviceID(Detail&)> read_default{};
  using Cancel = std::function<void()>;
  std::function<Cancel(dispatch_queue_t, std::function<void()>, Detail&)> observe_default{};
};

// A callback from a device carries its native instance in addition to the
// generation. Switching to an application-excluding stream changes only that
// instance. No callback from the old stream may be re-labelled.
struct Ticket {
  Source source;
  std::uint64_t generation, instance;
  CGDirectDisplayID display;
  bool exclude_application;
  AudioDeviceID microphone_id{};
};

struct Media {
  std::function<void(Source, std::uint64_t, bool, Clock::time_point, Failure, std::optional<Fact>)> boundary;
  std::function<void(Source, std::uint64_t, std::optional<NativeAudioPacket>, AudioIssue)> sample;
  std::function<void(Clock::time_point)> interrupted;
};

class Inputs final : public std::enable_shared_from_this<Inputs> {
 public:
  Inputs(std::shared_ptr<RecordingScopeGate> gate, Backend backend)
      : gate_(std::move(gate)), backend_(std::move(backend)) {}

  [[nodiscard]] RecordingAudioScope scope() const { return gate_->scope; }

  // Called once before the first command, on the GUI channel. The app-level
  // interrupt route separately handles screen removal, sleep and GUI dismissal.
  void observe() {
    const auto weak = weak_from_this();
    if (backend_.observe_default) {
      auto owner = shared_from_this();
      dispatch_group_async(retired_, defaults_, ^{ owner->watch_default(); });
    }
    lock_listener_ = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"com.apple.screenIsLocked" object:nil queue:nil usingBlock:^(NSNotification*) {
          if (auto current = weak.lock()) current->interrupt(Clock::now());
        }];
    timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
        dispatch_queue_create("dev.hdrshot.input.health", DISPATCH_QUEUE_SERIAL));
    dispatch_source_set_timer(timer_, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                              100 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(timer_, ^{
      @autoreleasepool { if (auto current = weak.lock()) current->poll(); }
    });
    dispatch_resume(timer_);
  }

  bool command(RecordingSourceCommand command, RecordingPort::SourceHandler handler) {
    const auto index = static_cast<std::size_t>(command.source);
    std::lock_guard lock(mutex_);
    if (index >= lanes_.size() || closed_ || command.scope != scope() ||
        command.scope_gate != gate_ || command.attempt != attempt_ || !gate_->open()) return false;
    auto& lane = lanes_[index];
    if (command.generation <= lane.generation) return false;
    revoke_locked(lane);
    if (lane.phase == Phase::active && attempt_)
      media_.boundary(lane.source, lane.generation, false, command.at, Failure::none, {});
    lane.phase = Phase::off;
    ++lane.instance;
    lane.generation = command.generation;
    lane.fault.reset();
    lane.activated = {};
    lane.first_packet.reset();
    lane.preview_render_reported = false;
    lane.fact_sequence = 0;
    lane.checking = false;
    lane.microphone_id = kAudioObjectUnknown;
    lane.sequence = 0;
    lane.peak = 0;
    lane.handler = std::move(handler);
    lane.identity.reset();
    lane.previous = std::move(command.identity);
    lane.retry = command.retry;
    lane.pending_permission = false;
    lane.error = Failure::none;
    lane.requested = command.at;
    if (command.enabled) {
      if (!command.display.id.value || command.display.id.value > UINT32_MAX ||
          (attempt_ && command.display.id != display_)) {
        lane.phase = Phase::failed;
        lane.error = Failure::unavailable;
        lane.fault = fact_locked(lane, command.at, lane.error, {Stage::command});
      } else {
        lane.display = static_cast<CGDirectDisplayID>(command.display.id.value);
        lane.phase = Phase::waiting_permission;
        if (lane.source == Source::microphone && backend_.observe_default)
          verify_default_locked(lane);
      }
    }
    notify_locked(lane, command.at, 0, lane.fault);
    schedule_locked(lane);
    return true;
  }

  // This is the single admission point for the preview -> attempt transition.
  // Callbacks hold this same short lock. Preview PCM has never entered Media.
  bool bind(const RecordingRequest& request, Media media) {
    std::lock_guard lock(mutex_);
    if (closed_ || attempt_ || request.audio_scope != scope() || request.scope_gate != gate_ ||
        !gate_->open() || !request.attempt.value) return false;
    for (const auto& lane : lanes_) {
      const auto generation = request.source_generation[static_cast<unsigned>(lane.source)];
      if (desired(lane) && lane.display != request.resolved.selection.display.id.value) return false;
      // A synchronously refused command never acquired a native owner. Only
      // advance an empty lane, never steal an open or still-retiring device.
      if (generation != lane.generation && (generation < lane.generation ||
          request.resolved.audio.includes(public_audio_source(lane.source)) || desired(lane) ||
          lane.pending_permission || lane.scheduled || lane.checking)) return false;
    }
    attempt_ = request.attempt;
    display_ = request.resolved.selection.display.id;
    casting_ = bool(request.cast);
    media_ = std::move(media);
    const auto now = promoted_ = Clock::now();
    for (auto& lane : lanes_) {
      const auto generation = request.source_generation[static_cast<unsigned>(lane.source)];
      if (generation != lane.generation) {
        lane.generation = generation;
        lane.phase = Phase::off;
        lane.handler = {};
        lane.identity.reset();
        lane.previous.reset();
        lane.fault.reset();
      }
      lane.sequence = 0;
      lane.peak = 0;
      if (!lane.generation) continue;
      if (casting_ && lane.source == Source::system && desired(lane) && !lane.pending_permission) {
        // A worker can already own an unprotected ticket during permission
        // or endpoint lookup, before publishing its opening phase. A pending
        // prompt owns no device and will schedule a fresh protected ticket.
        ++lane.instance;
        lane.first_packet.reset();
        if (lane.phase == Phase::active) lane.phase = Phase::opening;
        schedule_locked(lane);
      }
      if (lane.phase == Phase::active) {
        media_.boundary(lane.source, lane.generation, true, now, Failure::none, {});
        if (lane.admission) lane.admission->store(2);
      } else {
        notify_locked(lane, now, 0, lane.fault);
      }
    }
    return true;
  }

  // Media thread, after installing the boundary or reading the current peak.
  void level(Source source, std::uint64_t generation, Clock::time_point at, float peak) {
    std::lock_guard lock(mutex_);
    auto& lane = get(source);
    if (attempt_ && !closed_ && gate_->open() && lane.phase == Phase::active &&
        lane.generation == generation) notify_locked(lane, at, peak);
  }

  void interrupt(Clock::time_point at) {
    gate_->interrupt(at);
    std::lock_guard lock(mutex_);
    interrupt_locked(at);
  }

  // A normal movie stop can still prove audio before the frozen cutoff.
  // Keep only already-active taps until the bounded drain on the worker.
  void close(RecordingPort::SourceReleased done) {
    std::lock_guard lock(mutex_);
    closed_ = true;
    if (retiring_) return notify_retired(std::move(done));
    if (done) released_.push_back(std::move(done));
    if (attempt_ && !casting_ && !gate_->interrupted() && gate_->cutoff()) {
      for (auto& lane : lanes_) if (lane.phase != Phase::active) schedule_locked(lane);
      return;
    }
    retire_locked();
  }

  void stop_producer() {
    std::lock_guard lock(mutex_);
    retire_locked();
  }

  void wait_for_retirement() const {
    dispatch_group_wait(retired_, DISPATCH_TIME_FOREVER);
  }

 private:
  struct Lane {
    explicit Lane(Source source) : source(source) {}
    const Source source;
    dispatch_queue_t queue{dispatch_queue_create("dev.hdrshot.input.control", DISPATCH_QUEUE_SERIAL)};
    std::uint64_t generation{}, instance{}, sequence{};
    CGDirectDisplayID display{};
    Clock::time_point requested{}, activated{};
    Phase phase{};
    Failure error{};
    RecordingPort::SourceHandler handler;
    std::shared_ptr<const Endpoint> identity;
    std::shared_ptr<const RecordingSourceIdentity> previous;
    float peak{};
    bool retry{}, pending_permission{}, scheduled{}, dirty{}, checking{};
    AudioDeviceID microphone_id{};
    std::shared_ptr<std::atomic_uint64_t> admission;
    std::optional<Fact> fault, first_packet;
    bool preview_render_reported{};
    std::uint64_t fact_sequence{};
    // Only the lane's own serial queue touches the following two fields.
    std::unique_ptr<Device> device;
    std::uint64_t running{};
  };

  Lane& get(Source source) { return lanes_[static_cast<std::size_t>(source)]; }
  static bool desired(const Lane& lane) {
    return lane.phase != Phase::off && lane.phase != Phase::failed;
  }

  static void revoke_locked(Lane& lane) {
    if (lane.admission) lane.admission->store(0);
  }

  Fact fact_locked(Lane& lane, Clock::time_point at, Failure error, Detail detail) {
    return {scope(), public_audio_source(lane.source), lane.generation,
            at < promoted_ ? std::nullopt : attempt_, lane.instance, ++lane.fact_sequence, at, error, detail};
  }

  void notify_locked(Lane& lane, Clock::time_point at, float peak = 0, std::optional<Fact> fact = {}) {
    if (!lane.handler || !gate_->open() || closed_) return;
    auto handler = lane.handler;
    RecordingSourceUpdate update{scope(), public_audio_source(lane.source), lane.generation,
        attempt_, ++lane.sequence, lane.phase, at, peak, lane.error, lane.identity, fact};
    dispatch_async(dispatch_get_main_queue(), ^{ handler(update); });
  }

  void notify_retired(RecordingPort::SourceReleased done) {
    if (!done) return;
    dispatch_group_notify(retired_, dispatch_get_main_queue(), ^{ done(); });
  }

  void retire_locked() {
    if (retiring_) return;
    closed_ = retiring_ = true;
    if (timer_) dispatch_source_cancel(std::exchange(timer_, nullptr));
    if (backend_.observe_default) {
      auto owner = shared_from_this();
      dispatch_group_async(retired_, defaults_, ^{
        if (auto cancel = std::exchange(owner->cancel_default_, {})) cancel();
      });
    }
    if (id listener = std::exchange(lock_listener_, nil))
      dispatch_group_async(retired_, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [NSDistributedNotificationCenter.defaultCenter removeObserver:listener];
      });
    for (auto& lane : lanes_) {
      revoke_locked(lane);
      lane.peak = 0;
      lane.handler = {};
      schedule_locked(lane);
    }
    media_ = {};
    for (auto& done : released_) notify_retired(std::move(done));
    released_.clear();
  }

  void interrupt_locked(Clock::time_point at) {
    if (!retiring_ && attempt_) media_.interrupted(at);
    retire_locked();
  }

  void poll() {
    std::lock_guard lock(mutex_);
    if (retiring_) return;
    if (gate_->interrupted()) return interrupt_locked(gate_->cutoff().value_or(Clock::now()));
    if (closed_ || !gate_->open()) return;
    for (auto& lane : lanes_) {
      if (lane.phase != Phase::active) continue;
      if (!attempt_) notify_locked(lane, Clock::now(), std::exchange(lane.peak, 0.f));
      schedule_locked(lane);
    }
  }

  void schedule_locked(Lane& lane) {
    lane.dirty = true;
    if (std::exchange(lane.scheduled, true)) return;
    auto owner = shared_from_this();
    const auto source = lane.source;
    // One in flight plus a single coalesced latest intention per lane. Enter
    // the retirement group BEFORE native open, not after a successful start.
    dispatch_group_async(retired_, lane.queue, ^{
      for (;;) {
        @autoreleasepool { owner->reconcile(source); }
        std::lock_guard lock(owner->mutex_);
        auto& current = owner->get(source);
        if (!current.dirty) {
          current.scheduled = false;
          return;
        }
      }
    });
  }

  bool matches_locked(const Lane& lane, const Ticket& ticket) const {
    return desired(lane) && lane.generation == ticket.generation && lane.instance == ticket.instance;
  }

  bool valid(Ticket ticket) {
    std::lock_guard lock(mutex_);
    return !closed_ && gate_->open() && matches_locked(get(ticket.source), ticket);
  }

  bool sampling_locked(const Lane& lane, const Ticket& ticket) const {
    if (retiring_ || lane.phase != Phase::active || !matches_locked(lane, ticket)) return false;
    if (!closed_ && gate_->open()) return true;
    return attempt_ && !casting_ && !gate_->interrupted() && gate_->cutoff().has_value();
  }

  std::optional<SessionId> stamp(Ticket ticket) {
    std::lock_guard lock(mutex_);
    auto& lane = get(ticket.source);
    if (!sampling_locked(lane, ticket)) return {};
    return attempt_.value_or(SessionId{});
  }

  static std::optional<float> packet_peak(Source source, const NativeAudioPacket& pcm) {
    const auto channels = source == Source::microphone ? 1U : 2U;
    if (pcm.channels != channels || pcm.interleaved.size() % channels ||
        pcm.sample_rate < 8000 || pcm.sample_rate > 384000 ||
        pcm.first_device_frame.value_or(0) > INT64_MAX || pcm.start.count() < 0 ||
        !pcm.capture_floor || pcm.capture_floor->count() < 0 || *pcm.capture_floor > pcm.start) return {};
    const auto frames = pcm.interleaved.size() / channels;
    if (!frames || frames > 16384) return {};
    const auto duration = static_cast<std::int64_t>(frames * 1000000000ULL / pcm.sample_rate);
    if (pcm.start.count() > INT64_MAX - duration) return {};
    return recording_media::peak_for(pcm.interleaved);
  }

  void sample(Ticket ticket, SessionId stamp, std::optional<NativeAudioPacket> packet, AudioIssue issue,
              Clock::time_point at, std::uint64_t admission = 0) {
    std::lock_guard lock(mutex_);
    auto& lane = get(ticket.source);
    if (!sampling_locked(lane, ticket)) return;
    if (admission) {
      if (!lane.admission || lane.admission->load() != admission || at < lane.activated ||
          (attempt_ && at < promoted_)) return;
    } else if (stamp != attempt_.value_or(SessionId{})) {
      return;
    }
    // During preview there is no media worker to report a render gap. A
    // failed read is an observation, not a change in device health.
    if (!attempt_ && !packet && lane.source == Source::microphone && !lane.preview_render_reported &&
        issue.reason && std::string_view{issue.reason} == "audio_render" && issue.native_code &&
        *issue.native_code && std::in_range<std::int32_t>(*issue.native_code)) {
      lane.preview_render_reported = true;
      const auto fact = fact_locked(lane, at, Failure::unavailable,
          {Stage::callback, Api::audio_render, static_cast<std::int32_t>(*issue.native_code)});
      notify_locked(lane, Clock::now(), lane.peak, fact);
    }
    if (packet && (!attempt_ || !lane.first_packet) && !closed_ && gate_->open()) {
      if (auto peak = packet_peak(lane.source, *packet)) {
        if (!attempt_) lane.peak = std::max(lane.peak, *peak);
        if (!lane.first_packet) {
          lane.first_packet = fact_locked(lane, at, Failure::none,
              {.stage = Stage::first_packet, .format_valid = true});
          notify_locked(lane, Clock::now(), 0, lane.first_packet);
        }
      }
    }
    if (attempt_) media_.sample(lane.source, lane.generation, std::move(packet), issue);
  }

  void failure(Ticket ticket, Failure reason, Detail detail, Clock::time_point at = Clock::now()) {
    std::lock_guard lock(mutex_);
    failure_locked(ticket, reason, detail, at);
  }

  void failure_locked(Ticket ticket, Failure reason, Detail detail, Clock::time_point at) {
    auto& lane = get(ticket.source);
    if (!matches_locked(lane, ticket)) return;
    revoke_locked(lane);
    // A real loss racing a normal stop invalidates this exact retry token.
    if (lane.identity) lane.identity->invalidate_retry();
    if (retiring_) return;
    lane.pending_permission = lane.checking = false;
    lane.fault = fact_locked(lane, at, reason, detail);
    if (attempt_ && lane.phase == Phase::active && !closed_ && gate_->open())
      media_.boundary(lane.source, lane.generation, false, at, reason, lane.fault);
    lane.phase = Phase::failed;
    lane.error = reason;
    lane.peak = 0;
    notify_locked(lane, at, 0, lane.fault);
    schedule_locked(lane);
  }

  // This queue observes only the default-input property. The routing lock
  // protects the cached ID and revision, never a HAL call. Device teardown
  // may be blocked indefinitely on the independent microphone lane.
  void watch_default() {
    Detail detail{Stage::listener, Api::core_audio};
    const auto weak = weak_from_this();
    cancel_default_ = backend_.observe_default(defaults_, [weak] {
      if (auto owner = weak.lock()) owner->default_changed(Clock::now());
    }, detail);
    const auto id = cancel_default_ ? backend_.read_default(detail) : kAudioObjectUnknown;
    std::lock_guard lock(mutex_);
    default_id_ = id;
    default_detail_ = detail;
  }

  void default_changed(Clock::time_point at) {
    {
      std::lock_guard lock(mutex_);
      if (retiring_) return;
      // Invalidate before querying the new value. Even a return to A cannot
      // revive a command whose default was known to have changed.
      default_id_ = kAudioObjectUnknown;
      ++default_revision_;
      auto& lane = get(Source::microphone);
      if (desired(lane)) {
        failure_locked({lane.source, lane.generation, lane.instance, lane.display, false},
            Failure::disconnected, {Stage::default_input, Api::core_audio}, at);
      }
    }
    Detail detail{Stage::default_input, Api::core_audio};
    const auto id = backend_.read_default(detail);
    std::lock_guard lock(mutex_);
    default_id_ = id;
    default_detail_ = detail;
  }

  void verify_default_locked(Lane& lane) {
    lane.microphone_id = default_id_;
    lane.checking = true;
    const Ticket ticket{lane.source, lane.generation, lane.instance, lane.display, false, default_id_};
    const auto revision = default_revision_;
    const auto detail = default_detail_;
    auto owner = shared_from_this();
    dispatch_group_async(retired_, defaults_, ^{
      if (!owner->valid(ticket)) return;
      if (!owner->cancel_default_) owner->watch_default();
      Detail fresh{Stage::default_input, Api::core_audio};
      const auto id = owner->cancel_default_ ? owner->backend_.read_default(fresh) : kAudioObjectUnknown;
      const auto at = Clock::now();
      std::lock_guard lock(owner->mutex_);
      auto& current = owner->get(ticket.source);
      if (owner->closed_ || !owner->gate_->open() || !owner->matches_locked(current, ticket)) return;
      current.checking = false;
      if (id != owner->default_id_) {
        owner->default_id_ = id;
        owner->default_detail_ = fresh;
        ++owner->default_revision_;
      }
      if (!ticket.microphone_id || ticket.microphone_id != id || revision != owner->default_revision_) {
        return owner->failure_locked(ticket, Failure::disconnected,
            ticket.microphone_id ? fresh : detail, at);
      }
      owner->schedule_locked(current);
    });
  }

  void authorized(Ticket ticket, bool granted) {
    const auto at = Clock::now();
    std::lock_guard lock(mutex_);
    auto& lane = get(ticket.source);
    if (closed_ || !gate_->open() || !matches_locked(lane, ticket) || !lane.pending_permission) return;
    lane.pending_permission = false;
    if (!granted) return failure_locked(ticket, Failure::permission_denied,
        {.stage = Stage::permission, .api = lane.source == Source::microphone ? Api::av_capture : Api::none,
         .authorized = false}, at);
    lane.phase = Phase::opening;
    notify_locked(lane, Clock::now());
    schedule_locked(lane);
  }

  void reconcile(Source source);
  const std::shared_ptr<RecordingScopeGate> gate_;
  const Backend backend_;
  std::mutex mutex_;
  std::array<Lane, 2> lanes_{Lane{Source::system}, Lane{Source::microphone}};
  std::optional<SessionId> attempt_;
  Clock::time_point promoted_{};
  dispatch_queue_t defaults_{dispatch_queue_create("dev.hdrshot.input.default", DISPATCH_QUEUE_SERIAL)};
  Backend::Cancel cancel_default_;  // defaults_ queue only
  AudioDeviceID default_id_{};
  std::uint64_t default_revision_{};
  Detail default_detail_{Stage::default_input, Api::core_audio};
  DisplayId display_{};
  Media media_;
  bool casting_{}, closed_{}, retiring_{};
  dispatch_group_t retired_{dispatch_group_create()};
  id lock_listener_{};
  dispatch_source_t timer_{};
  std::vector<RecordingPort::SourceReleased> released_;
};

inline void Inputs::reconcile(Source source) {
  auto& lane = get(source);
  Ticket ticket{};
  std::shared_ptr<const RecordingSourceIdentity> previous;
  bool retry{};
  {
    std::lock_guard lock(mutex_);
    lane.dirty = false;
    if (!retiring_ && desired(lane) && !lane.checking && !gate_->interrupted() &&
        ((!closed_ && gate_->open()) || (attempt_ && !casting_ && lane.phase == Phase::active))) {
      ticket = {source, lane.generation, lane.instance, lane.display,
                casting_ && source == Source::system, lane.microphone_id};
      previous = lane.previous;
      retry = lane.retry;
    }
  }
  if (lane.device && lane.running != ticket.instance) lane.device.reset();
  if (!ticket.generation || !valid(ticket)) return;
  if (!backend_.safe(ticket.display)) return interrupt(Clock::now());
  if (lane.device) {
    const auto result = lane.device->health();
    if (result != Failure::none) failure(ticket, result, {Stage::health});
    return;
  }
  const auto weak = weak_from_this();
  const auto current = [weak, ticket] {
    auto owner = weak.lock();
    return owner && owner->valid(ticket);
  };
  const bool microphone = source == Source::microphone;
  if (microphone && backend_.read_default) {
    Detail detail{Stage::default_input, Api::core_audio};
    const auto id = backend_.read_default(detail);
    if (!ticket.microphone_id || ticket.microphone_id != id) {
      const auto at = Clock::now();
      std::lock_guard lock(mutex_);
      if (!matches_locked(lane, ticket)) return;
      // A delayed system notification must not cost another click. This
      // observation is only eligible for the next explicit command.
      default_id_ = id;
      default_detail_ = detail;
      ++default_revision_;
      return failure_locked(ticket, Failure::disconnected, detail, at);
    }
  }
  const auto permission_api = microphone ? Api::av_capture : Api::none;
  RecordingAudioStatus permission{};
  @try { permission = backend_.permission(source); }
  @catch (NSException*) {
    return failure(ticket, Failure::unavailable, {.stage = Stage::permission,
        .api = permission_api, .exception = true});
  }
  const auto denied = [&] {
    failure(ticket, Failure::permission_denied, {.stage = Stage::permission,
        .api = permission_api, .authorized = false});
  };
  if (permission == RecordingAudioStatus::unavailable)
    return failure(ticket, Failure::unavailable, {Stage::permission, permission_api});
  if (permission == RecordingAudioStatus::permission_required) {
    // A retained choice is only permission to compare a known healthy
    // endpoint. Only an explicit source click may prompt for new access.
    if (retry) return denied();
    bool ask{};
    {
      std::lock_guard lock(mutex_);
      if (closed_ || !gate_->open() || !matches_locked(lane, ticket) || lane.pending_permission) return;
      if (lane.phase == Phase::waiting_permission) ask = lane.pending_permission = true;
    }
    if (!ask) return denied();
    // The prompt owns only weak callbacks. It must never hold up dismissal.
    @try {
      backend_.request(source, current, [weak, ticket](bool granted) {
        if (auto owner = weak.lock()) owner->authorized(ticket, granted);
      });
    } @catch (NSException*) {
      failure(ticket, Failure::unavailable, {.stage = Stage::permission, .api = permission_api, .exception = true});
    }
    return;
  }
  if (permission != RecordingAudioStatus::available) return denied();
  Detail identity{Stage::identity};
  const auto endpoint = microphone && backend_.microphone_endpoint ?
      backend_.microphone_endpoint(ticket.microphone_id, identity) : backend_.endpoint(source, ticket.display);
  const auto original = std::dynamic_pointer_cast<const Endpoint>(previous);
  const auto same = [&] {
    return !retry || (original && original->retry_valid() &&
                      original->source == source && original->key == endpoint);
  };
  if (endpoint.empty()) return failure(ticket, Failure::disconnected, identity);
  if (!same()) return failure(ticket, Failure::disconnected, {.stage = Stage::identity, .device_match = false});
  std::shared_ptr<std::atomic_uint64_t> admission;
  bool matches_endpoint{};
  {
    std::lock_guard lock(mutex_);
    if (closed_ || !gate_->open() || !matches_locked(lane, ticket)) return;
    if (!lane.identity) lane.identity = std::make_shared<Endpoint>(source, endpoint);
    matches_endpoint = lane.identity->key == endpoint;
    if (microphone) admission = lane.admission = std::make_shared<std::atomic_uint64_t>(0);
    if (lane.phase != Phase::opening) {
      lane.phase = Phase::opening;
      notify_locked(lane, Clock::now());
    }
  }
  if (!matches_endpoint) return failure(ticket, Failure::disconnected, {Stage::identity});
  auto device = backend_.open({source, ticket.display, ticket.exclude_application, endpoint, {
      current,
      [weak, ticket]() -> std::optional<SessionId> {
        if (auto owner = weak.lock()) return owner->stamp(ticket);
        return {};
      },
      [weak, ticket](SessionId stamp, auto packet, AudioIssue issue) {
        if (auto owner = weak.lock()) owner->sample(ticket, stamp, std::move(packet), issue, Clock::now());
      },
      [weak, ticket](Failure error) {
        if (auto owner = weak.lock()) owner->failure(ticket, error, {Stage::running});
      },
      [weak, ticket](Failure error, Detail detail, Clock::time_point at) {
        if (auto owner = weak.lock()) owner->failure(ticket, error, detail, at);
      },
      [weak, ticket](std::uint64_t token, auto packet, AudioIssue issue, Clock::time_point at) {
        if (!token) return;
        if (auto owner = weak.lock()) owner->sample(ticket, {}, std::move(packet), issue, at, token);
      }}, ticket.microphone_id, admission});
  if (!device) return failure(ticket, Failure::unavailable, {Stage::start});
  if (!current()) return;
  if (!same()) return failure(ticket, Failure::disconnected, {Stage::identity});
  if (auto health = device->health(); health != Failure::none) return failure(ticket, health, {Stage::health});
  if (!backend_.safe(ticket.display)) return interrupt(Clock::now());
  std::lock_guard lock(mutex_);
  if (closed_ || !gate_->open() || !matches_locked(lane, ticket)) return;
  lane.device = std::move(device);
  lane.running = ticket.instance;
  lane.phase = Phase::active;
  const auto at = lane.activated = std::max(Clock::now(), lane.requested);
  const auto activation = fact_locked(lane, at, Failure::none, {Stage::active});
  if (attempt_) media_.boundary(source, lane.generation, true, at, Failure::none, activation);
  // Post the verified activation before the first sample can be admitted,
  // even when the media worker has not installed its first level yet.
  notify_locked(lane, at, 0, activation);
  if (admission) admission->store(attempt_ ? 2 : 1);
}

template <typename Value>
inline Value property(AudioObjectID device, AudioObjectPropertySelector selector) {
  const AudioObjectPropertyAddress address{selector, kAudioObjectPropertyScopeGlobal,
                                           kAudioObjectPropertyElementMain};
  UInt32 size = sizeof(Value);
  Value result{};
  if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &result) ||
      size != sizeof(Value)) return {};
  return result;
}

inline std::string display_key(CGDirectDisplayID display) {
  // SCK captures system audio for the selected display filter, independently
  // of the current hardware output. Never redirect a retry to another screen.
  auto identifier = CGDisplayCreateUUIDFromDisplayID(display);
  if (!identifier) return {};
  NSString* key = CFBridgingRelease(CFUUIDCreateString(nullptr, identifier));
  CFRelease(identifier);
  return key.UTF8String ? key.UTF8String : "";
}

// stamp() acquires the routing lock. Its delay cannot advance the earliest
// observed time of an already delivered packet, even with a fast device clock.
inline void microphone_sample(const Callbacks& route, AVAudioPCMBuffer* buffer, AVAudioTime* timestamp) {
  const auto received = mac_cast::host_time();
  const auto stamp = route.stamp();
  if (!stamp) return;
  AudioIssue issue;
  auto packet = read_microphone_audio(buffer, timestamp, &issue, received);
  route.sample(*stamp, std::move(packet), issue);
}

}  // namespace hdrshot::mac_inputs

#include "platform/macos/macos_microphone.hpp"

@interface HdrShotSystemAudio : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithCallbacks:(const hdrshot::mac_inputs::Callbacks&)callbacks;
@end

@implementation HdrShotSystemAudio {
  hdrshot::mac_inputs::Callbacks _callbacks;
}
- (instancetype)initWithCallbacks:(const hdrshot::mac_inputs::Callbacks&)callbacks {
  self = [super init];
  if (self) _callbacks = callbacks;
  return self;
}
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeAudio) return;
  const auto received = hdrshot::mac_cast::host_time();
  const auto stamp = _callbacks.stamp();
  if (!stamp) return;
  hdrshot::AudioIssue issue;
  auto packet = hdrshot::read_system_audio(sample, &issue, received);
  _callbacks.sample(*stamp, std::move(packet), issue);
}
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  _callbacks.failed(hdrshot::RecordingSourceError::interrupted);
}
@end

namespace hdrshot::mac_inputs {

inline SCStreamConfiguration* system_configuration(bool exclude_application) {
  auto* config = [SCStreamConfiguration new];
  config.capturesAudio = YES;
  config.excludesCurrentProcessAudio = exclude_application;
  config.sampleRate = recording_audio_rate;
  config.channelCount = 2;
  return config;
}

class SystemAudio final : public Device {
 public:
  ~SystemAudio() override {
    // Only this lane's control queue can wait for capture retirement. A slow
    // driver never blocks the movie worker, another source, or the GUI.
    if (started_) {
      auto done = dispatch_semaphore_create(0);
      [stream_ stopCaptureWithCompletionHandler:^(NSError*) { dispatch_semaphore_signal(done); }];
      dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    }
    if (attached_) [stream_ removeStreamOutput:observer_ type:SCStreamOutputTypeAudio error:nil];
    dispatch_sync(samples_, ^{});
  }

  bool start(Open request) {
    endpoint_ = std::move(request.endpoint);
    display_ = request.display;
    if (!request.callbacks.valid() || !mac_cast::can_capture(display_)) return false;
    __block SCShareableContent* content = nil;
    const auto ready = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent* result, NSError*) {
          content = result;
          dispatch_semaphore_signal(ready);
        }];
    if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC))) return false;
    SCDisplay* selected = nil;
    for (SCDisplay* display in content.displays) if (display.displayID == display_) selected = display;
    if (!selected || !request.callbacks.valid() || endpoint_ != display_key(display_)) return false;
    auto* filter = request.exclude_application ? mac_cast::protected_filter(selected, content) :
        [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:@[]];
    if (!filter) return false;
    observer_ = [[HdrShotSystemAudio alloc] initWithCallbacks:request.callbacks];
    stream_ = [[SCStream alloc] initWithFilter:filter
        configuration:system_configuration(request.exclude_application) delegate:observer_];
    NSError* issue = nil;
    if (![stream_ addStreamOutput:observer_ type:SCStreamOutputTypeAudio
        sampleHandlerQueue:samples_ error:&issue]) return false;
    attached_ = true;
    if (!request.callbacks.valid() || !mac_cast::can_capture(display_)) return false;
    const auto started = dispatch_semaphore_create(0);
    __block bool success = false;
    [stream_ startCaptureWithCompletionHandler:^(NSError* error) {
      success = !error;
      dispatch_semaphore_signal(started);
    }];
    // Timeout reports failure immediately. Hold this lane until a late start
    // has really retired, even after its owner has already cancelled it.
    if (dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC))) {
      request.callbacks.failed(Failure::unavailable);
      dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
    }
    started_ = success;
    return success;
  }

  Failure health() override {
    if (!CGPreflightScreenCaptureAccess()) return Failure::permission_denied;
    return started_ && endpoint_ == display_key(display_) ? Failure::none : Failure::disconnected;
  }

 private:
  std::string endpoint_;
  CGDirectDisplayID display_{};
  dispatch_queue_t samples_{dispatch_queue_create("dev.hdrshot.system-audio", DISPATCH_QUEUE_SERIAL)};
  HdrShotSystemAudio* observer_{};
  SCStream* stream_{};
  bool attached_{}, started_{};
};

inline Backend native_backend() {
  return {
    mac_cast::safe_display,
    [](Source source) {
      if (source == Source::microphone) return microphone_authorization();
      return CGPreflightScreenCaptureAccess() ? RecordingAudioStatus::available :
                                                RecordingAudioStatus::permission_required;
    },
    [](Source source, auto valid, auto reply) {
      if (!valid()) return;
      if (source == Source::microphone) {
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) {
          reply(bool(granted));
        }];
      } else {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          if (valid()) reply(CGRequestScreenCaptureAccess());
        });
      }
    },
    [](Source source, CGDirectDisplayID display) {
      return source == Source::system ? display_key(display) : std::string{};
    },
    [](Open request) -> std::unique_ptr<Device> {
      if (request.source == Source::microphone) {
        auto device = std::make_unique<Microphone>();
        if (device->start(std::move(request))) return device;
      } else {
        auto device = std::make_unique<SystemAudio>();
        if (device->start(std::move(request))) return device;
      }
      return {};
    },
    microphone_identity,
    [](Detail& detail) -> AudioDeviceID {
      detail = {Stage::default_input, Api::core_audio};
      const AudioObjectPropertyAddress address{kAudioHardwarePropertyDefaultInputDevice,
          kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      AudioDeviceID device{};
      UInt32 size = sizeof(device);
      const auto status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address,
          0, nullptr, &size, &device);
      if (status) detail.os_status = status;
      return !status && size == sizeof(device) ? device : kAudioObjectUnknown;
    },
    [](dispatch_queue_t queue, std::function<void()> changed, Detail& detail) -> Backend::Cancel {
      const AudioObjectPropertyAddress address{kAudioHardwarePropertyDefaultInputDevice,
          kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      AudioObjectPropertyListenerBlock listener = ^(UInt32 count, const AudioObjectPropertyAddress* changes) {
        for (UInt32 i = 0; i < count; ++i) {
          if (changes[i].mSelector == kAudioHardwarePropertyDefaultInputDevice) return changed();
        }
      };
      const auto status = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &address, queue, listener);
      if (status) {
        detail.os_status = status;
        return {};
      }
      return [address, queue, listener] {
        AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &address, queue, listener);
      };
    }
  };
}
}  // namespace hdrshot::mac_inputs

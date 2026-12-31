#pragma once

#include "macos_microphone_identity.hpp"
#include "macos_microphone_queue.hpp"

namespace hdrshot::mac_inputs::microphone {

// Keep the system calls together so the real setup, identity checks, input
// callback and retirement can be exercised without a device or TCC prompt.
struct AudioHardware : Properties {
  AudioUnit unit{};

  bool authorized() const { return microphone_authorization() == RecordingAudioStatus::available; }
  OSStatus watch(const Property& p, dispatch_queue_t queue, AudioObjectPropertyListenerBlock listener) {
    return AudioObjectAddPropertyListenerBlock(p.object, &p.address, queue, listener);
  }
  void unwatch(const Property& p, dispatch_queue_t queue, AudioObjectPropertyListenerBlock listener) {
    AudioObjectRemovePropertyListenerBlock(p.object, &p.address, queue, listener);
  }
  bool create(Detail& fact) {
    const AudioComponentDescription spec{kAudioUnitType_Output, kAudioUnitSubType_HALOutput,
                                         kAudioUnitManufacturer_Apple, 0, 0};
    auto component = AudioComponentFindNext(nullptr, &spec);
    return component && ok(AudioComponentInstanceNew(component, &unit), fact) && unit;
  }
  template <typename T>
  OSStatus set(AudioUnitPropertyID key, AudioUnitScope scope, UInt32 bus, const T& value) {
    return AudioUnitSetProperty(unit, key, scope, bus, &value, sizeof(T));
  }
  template <typename T>
  bool get(AudioUnitPropertyID key, AudioUnitScope scope, UInt32 bus, T& value, Detail& fact) const {
    UInt32 bytes = sizeof(T);
    return ok(AudioUnitGetProperty(unit, key, scope, bus, &value, &bytes), fact) && bytes == sizeof(T);
  }
  OSStatus initialize() { return AudioUnitInitialize(unit); }
  OSStatus start() { return AudioOutputUnitStart(unit); }
  OSStatus render(AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp, UInt32 bus,
                  UInt32 frames, AudioBufferList* list) noexcept {
    return AudioUnitRender(unit, flags, timestamp, bus, frames, list);
  }
  void stop() { AudioOutputUnitStop(unit); }
  void uninitialize() { AudioUnitUninitialize(unit); }
  void dispose() { AudioComponentInstanceDispose(unit); }
};

// A late property change is tied to this instance and has no reference to
// the AudioUnit or owning device. Never dispose the AU from a notification.
struct Notice {
  enum class State { open, changed, retired };
  struct Edge {
    Clock::time_point at{};
    Stage stage{};
    State state{};
  };
  static_assert(std::atomic<Edge>::is_always_lock_free && std::has_unique_object_representations_v<Edge>);
  std::atomic<Edge> first{};
  std::atomic_bool closed{};
  std::shared_ptr<std::atomic_uint64_t> admission;
  Callbacks route;
  std::mutex reporting;

  // Invoked directly by the HAL, possibly during AudioUnitRender. The first
  // edge and its time are inseparable. No dispatch, locks or calls into HAL.
  void change(Stage stage) noexcept {
    Edge open{};
    if (!first.compare_exchange_strong(open, {Clock::now(), stage, State::changed})) return;
    closed.store(true);
    // Also reject a packet that has already entered the routing callback.
    // This token is private to one native instance, even across retries.
    admission->store(0);
  }

  // Only on a non-I/O queue. The consumer timer handles even an idle mic.
  // Startup, health and retirement can help deliver the same pending edge
  // before returning a less specific failure or disposing of the device.
  void finish(Failure problem = Failure::none, Detail detail = {}) {
    auto at = Clock::now();
    std::lock_guard lock(reporting);
    const auto prior = first.exchange({{}, {}, State::retired});
    closed.store(true);
    if (prior.state == State::retired) return;
    if (prior.state == State::changed) {
      problem = Failure::disconnected;
      detail = {prior.stage, Api::core_audio};
      at = prior.at;
    }
    if (problem == Failure::none) return;
    if (route.structured_failure) route.structured_failure(problem, detail, at);
    else if (route.failed) route.failed(problem);
  }
};

template <typename Hal>
class Capture final : public Device {
 public:
  explicit Capture(Hal hal = {}) : hal_(std::move(hal)) {}
  ~Capture() override {
    notice_->finish();
    for (const auto& property : watching_) hal_.unwatch(property, nullptr, listener_);
    // The control queue alone may wait. No route/application lock is held.
    if (timer_) {
      dispatch_source_cancel(timer_);
      dispatch_semaphore_wait(drained_, DISPATCH_TIME_FOREVER);
    }
    if (started_) hal_.stop();
    if (initialized_) hal_.uninitialize();
    if (created_) hal_.dispose();
  }

  bool start(Open request) {
    notice_->route = std::move(request.callbacks);
    selected_ = request.microphone_id;
    notice_->admission = std::move(request.admission);
    endpoint_ = std::move(request.endpoint);
    Detail fact;
    @try {
      if (!notice_->route.valid() || !notice_->admission || !notice_->route.admitted_sample) return false;
      if (configure(fact) && !notice_->closed.load()) return true;
    } @catch (NSException*) { fact.exception = true; }
    if (notice_->route.valid()) notice_->finish(problem(fact), fact);
    return false;
  }

  Failure health() override {
    if (notice_->closed.load()) {
      notice_->finish();
      return Failure::disconnected;
    }
    Detail fact;
    @try {
      if (healthy(fact)) return Failure::none;
    } @catch (NSException*) { fact.exception = true; }
    const auto reason = problem(fact);
    notice_->finish(reason, fact);
    return reason;
  }

 private:
  static constexpr auto global = kAudioUnitScope_Global;
  static constexpr auto input = kAudioUnitScope_Input;
  static constexpr auto output = kAudioUnitScope_Output;

  static Failure problem(const Detail& fact) {
    if (fact.stage == Stage::permission) return Failure::permission_denied;
    if (fact.stage == Stage::device_alive || fact.stage == Stage::default_input ||
        fact.stage == Stage::identity || fact.stage == Stage::health ||
        fact.device_match == false) return Failure::disconnected;
    return Failure::unavailable;
  }

  bool identity(Detail& fact, bool observe = false) {
    fact.stage = Stage::permission;
    fact.api = Api::av_capture;
    fact.authorized = hal_.authorized();
    if (!*fact.authorized) return false;
    auto state = IdentityReader(hal_, fact, observe).identify(selected_);
    if (!selected_ || state.token.empty() || state.token != endpoint_) {
      if (!state.token.empty()) fact.device_match = false;
      return false;
    }
    if (!observe) return true;
    channels_ = state.channels;
    rate_ = state.rate;
    fact.stage = Stage::listener;
    const auto latch = notice_;
    listener_ = ^(UInt32 count, const AudioObjectPropertyAddress* addresses) {
      for (UInt32 i = 0; i < count; ++i) {
        const auto& address = addresses[i];
        // HAL can coalesce unrelated addresses. Some devices also report
        // stream activity/format on start. Recheck those in healthy() before
        // delivery. Membership, source and default edges revoke even on ABA.
        if (address.mScope == kAudioObjectPropertyScopeOutput) continue;
        const auto key = address.mSelector;
        if (key != kAudioHardwarePropertyDefaultInputDevice && key != kAudioDevicePropertyDeviceIsAlive &&
            key != kAudioDevicePropertyStreams && key != kAudioDevicePropertyDataSource &&
            key != kAudioAggregateDevicePropertyFullSubDeviceList &&
            key != kAudioAggregateDevicePropertyActiveSubDeviceList &&
            key != kAudioStreamPropertyStartingChannel) continue;
        const auto stage = key == kAudioHardwarePropertyDefaultInputDevice ? Stage::default_input :
            key == kAudioDevicePropertyDeviceIsAlive ? Stage::device_alive : Stage::identity;
        return latch->change(stage);
      }
    };
    for (const auto& property : state.watches) {
      if (!ok(hal_.watch(property, nullptr, listener_), fact)) return false;
      watching_.push_back(property);
    }
    return true;
  }

  bool check_binding(Detail& fact) {
    fact.stage = Stage::bind;
    fact.api = Api::audio_unit;
    AudioDeviceID actual{};
    UInt32 enabled{}, playback{};
    if (!hal_.get(kAudioOutputUnitProperty_CurrentDevice, global, 0, actual, fact)) return false;
    fact.device_match = actual == selected_;
    return *fact.device_match && hal_.get(kAudioOutputUnitProperty_EnableIO, input, 1, enabled, fact) &&
        enabled == 1 && hal_.get(kAudioOutputUnitProperty_EnableIO, output, 0, playback, fact) && !playback;
  }

  bool formats(Detail& fact, bool configure) {
    fact.api = Api::audio_unit;
    fact.stage = Stage::hardware_format;
    AudioStreamBasicDescription native{};
    if (!hal_.get(kAudioUnitProperty_StreamFormat, input, 1, native, fact)) return false;
    fact.format_valid = native.mFormatID == kAudioFormatLinearPCM &&
        native.mSampleRate == rate_ && native.mChannelsPerFrame == channels_;
    if (!*fact.format_valid) return false;
    // TN2091: request simple PCM conversion on bus 1's client side only.
    // Equal channel counts preserve the selected device's flattened order.
    fact.stage = Stage::client_format;
    const auto stride = static_cast<UInt32>(channels_ * sizeof(float));
    const AudioStreamBasicDescription wanted{rate_, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked,
                                              stride, 1, stride, channels_, 32, 0};
    if (configure && !ok(hal_.set(kAudioUnitProperty_StreamFormat, output, 1, wanted), fact)) return false;
    AudioStreamBasicDescription client{};
    if (!hal_.get(kAudioUnitProperty_StreamFormat, output, 1, client, fact)) return false;
    // Non-mixable is a policy flag. A single channel also has the same
    // layout with or without the planar bit. Enforce the remaining PCM ABI.
    const UInt32 equivalent = kAudioFormatFlagIsNonMixable |
        (channels_ == 1 ? UInt32{kAudioFormatFlagIsNonInterleaved} : UInt32{0});
    fact.format_valid = client.mSampleRate == rate_ && client.mChannelsPerFrame == channels_ &&
        client.mFormatID == wanted.mFormatID && (client.mFormatFlags & ~equivalent) == wanted.mFormatFlags &&
        client.mBytesPerFrame == stride && client.mBytesPerPacket == stride &&
        client.mFramesPerPacket == 1 && client.mBitsPerChannel == 32;
    if (!*fact.format_valid) return false;
    if (!configure) return true;
    UInt32 maximum{};
    if (!hal_.get(kAudioUnitProperty_MaximumFramesPerSlice, global, 0, maximum, fact)) return false;
    return queue_.prepare(hal_, *notice_->admission, notice_->closed, wanted, maximum);
  }

  bool current() const { return !notice_->closed.load() && notice_->route.valid(); }

  bool configure(Detail& fact) {
    if (!identity(fact, true) || !current()) return false;
    fact.stage = Stage::bind;
    fact.api = Api::audio_unit;
    if (!(created_ = hal_.create(fact)) ||
        !ok(hal_.set(kAudioOutputUnitProperty_EnableIO, input, 1, UInt32{1}), fact) ||
        !ok(hal_.set(kAudioOutputUnitProperty_EnableIO, output, 0, UInt32{0}), fact) ||
        !ok(hal_.set(kAudioOutputUnitProperty_CurrentDevice, global, 0, selected_), fact) ||
        !check_binding(fact) || !formats(fact, true)) return false;
    fact.stage = Stage::callback;
    const AURenderCallbackStruct proc{&InputQueue<Hal>::capture, &queue_};
    if (!ok(hal_.set(kAudioOutputUnitProperty_SetInputCallback, global, 0, proc), fact)) return false;
    fact.stage = Stage::initialize;
    if (!current() || !ok(hal_.initialize(), fact)) return false;
    initialized_ = true;
    if (!identity(fact) || !check_binding(fact) || !formats(fact, false) || !current()) return false;
    fact.stage = Stage::start;
    if (!ok(hal_.start(), fact)) return false;
    started_ = true;
    if (!current() || !healthy(fact)) return false;
    // Wake only the consumer, never dispatch work from the I/O thread.
    auto serial = dispatch_queue_create("dev.hdrshot.microphone.consume", DISPATCH_QUEUE_SERIAL);
    timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, serial);
    if (!timer_) return false;
    const auto retired = drained_;
    dispatch_source_set_cancel_handler(timer_, ^{ dispatch_semaphore_signal(retired); });
    dispatch_source_set_event_handler(timer_, ^{
      @autoreleasepool {
        @try {
          if (notice_->closed.load()) notice_->finish();
          else queue_.drain(notice_->route, [this] { return health() == Failure::none; });
        }
        @catch (NSException*) {
          notice_->finish(Failure::unavailable, {.stage = Stage::callback, .api = Api::audio_render, .exception = true});
        }
      }
    });
    dispatch_source_set_timer(timer_, DISPATCH_TIME_NOW, 4 * NSEC_PER_MSEC, NSEC_PER_MSEC);
    dispatch_resume(timer_);
    return true;
  }

  bool healthy(Detail& fact) {
    if (!identity(fact) || !check_binding(fact) || !formats(fact, false)) return false;
    fact.stage = Stage::health;
    UInt32 running{};
    return hal_.get(kAudioOutputUnitProperty_IsRunning, global, 0, running, fact) &&
        running && !notice_->closed.load();
  }

  Hal hal_;
  std::shared_ptr<Notice> notice_{std::make_shared<Notice>()};
  AudioDeviceID selected_{};
  std::string endpoint_;
  UInt32 channels_{};
  double rate_{};
  std::vector<Property> watching_;
  AudioObjectPropertyListenerBlock listener_{};
  dispatch_source_t timer_{};
  dispatch_semaphore_t drained_{dispatch_semaphore_create(0)};
  InputQueue<Hal> queue_;
  bool created_{}, initialized_{}, started_{};
};
}  // namespace hdrshot::mac_inputs::microphone

namespace hdrshot::mac_inputs {
using Microphone = microphone::Capture<microphone::AudioHardware>;
}  // namespace hdrshot::mac_inputs

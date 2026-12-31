#pragma once

#include "platform/macos/macos_recording_inputs.hpp"
#include "test_support.hpp"

#include <map>
#include <tuple>

namespace hdrshot::mac_inputs {
namespace {
using microphone::Property;
constexpr AudioDeviceID a = 32, b = 17, wrapper = 96;
constexpr UInt32 input = kAudioObjectPropertyScopeInput;
constexpr OSStatus injected = -65536;

AudioStreamBasicDescription format(UInt32 channels = 1) {
  const auto stride = static_cast<UInt32>(channels * sizeof(float));
  return {44100, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked,
          stride, 1, stride, channels, 32, 0};
}

AudioTimeStamp stamp() {
  AudioTimeStamp value{};
  value.mFlags = kAudioTimeStampHostTimeValid | kAudioTimeStampSampleTimeValid;
  value.mHostTime = mach_absolute_time();
  value.mSampleTime = 441;
  return value;
}

thread_local bool in_hal{};

struct State {
  using Key = std::tuple<UInt32, UInt32, UInt32, UInt32>;
  static Key key(const Property& p) {
    return {p.object, p.address.mSelector, p.address.mScope, p.address.mElement};
  }
  std::map<Key, std::vector<UInt32>> values;
  std::map<UInt32, NSString*> uids;
  NSArray* members{};
  AudioObjectPropertyListenerBlock listener{};
  AURenderCallbackStruct proc{};
  bool permitted{true}, enabled{}, playback{true}, running{}, ignore_bind{}, rebind_after_start{};
  Stage fault{Stage::command};
  UInt32 extra_flags{}, attached{}, disposed{}, bound{wrapper}, binds{}, renders{}, stops{};
  AudioStreamBasicDescription native{format()}, client{};
  OSStatus render_error{};
  bool silence{}, short_render{}, nonfinite{}, indirect{}, changed_on_start{};
  UInt32 transient{};
  void notify(const AudioObjectPropertyAddress& address) {
    in_hal = true;
    listener(1, &address);
    in_hal = false;
  }
  std::atomic_uint64_t* promote{};

  State() {
    device(a, @"uid-a");
    device(b, @"uid-b");
    select(a);
  }
  void select(UInt32 id) { values[key({kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice})] = {id}; }
  void device(UInt32 id, NSString* uid, UInt32 width = 1) {
    uids[id] = uid;
    values[key({id, kAudioDevicePropertyDeviceIsAlive})] = {1};
    values[key({id, kAudioObjectPropertyClass})] = {kAudioDeviceClassID};
    values[key({id, kAudioDevicePropertyStreams, input})] = {id + 100};
    values[key({id + 100, kAudioStreamPropertyDirection})] = {1};
    values[key({id + 100, kAudioStreamPropertyIsActive})] = {1};
    values[key({id + 100, kAudioStreamPropertyStartingChannel})] = {1};
    auto& words = values[key({id + 100, kAudioStreamPropertyVirtualFormat})];
    words.resize(sizeof(AudioStreamBasicDescription) / sizeof(UInt32));
    const auto pcm = format(width);
    std::memcpy(words.data(), &pcm, sizeof(pcm));
  }
  void aggregate() {
    device(wrapper, @"uid-g", 2);
    members = @[@"uid-a", @"uid-b"];
    values[key({wrapper, kAudioObjectPropertyClass})] = {kAudioAggregateDeviceClassID};
    // Member proxies carry the UID but have no streams of their own.
    uids[512] = uids[a];
    uids[513] = uids[b];
    values[key({wrapper, kAudioAggregateDevicePropertyActiveSubDeviceList})] = {512, 513};
    native = format(2);
    select(wrapper);
  }
  void tick() const {
    AudioUnitRenderActionFlags flags{};
    const auto time = stamp();
    HDRSHOT_CHECK(proc.inputProc && !proc.inputProc(proc.inputProcRefCon, &flags, &time, 1, 4, nullptr));
  }
};

struct Hal {
  std::shared_ptr<State> s{std::make_shared<State>()};
  bool authorized() const { return s->permitted; }
  OSStatus resolve(CFStringRef uid, AudioDeviceID& device) const {
    for (const auto& [id, label] : s->uids) {
      if (id < 512 && [label isEqual:(__bridge NSString*)uid]) {
        device = id;
        return noErr;
      }
    }
    device = 0;
    return noErr;
  }
  bool has(const Property& p) const { return s->values.contains(State::key(p)); }
  OSStatus size(const Property& p, UInt32& bytes) const {
    if (!has(p)) return injected;
    bytes = static_cast<UInt32>(s->values.at(State::key(p)).size() * sizeof(UInt32));
    return noErr;
  }
  OSStatus read(const Property& p, UInt32& bytes, void* data) const {
    if (p.address.mSelector == kAudioDevicePropertyDeviceUID && s->uids.contains(p.object)) {
      *static_cast<CFStringRef*>(data) = (__bridge_retained CFStringRef)s->uids.at(p.object);
    } else if (p.address.mSelector == kAudioAggregateDevicePropertyFullSubDeviceList) {
      *static_cast<CFArrayRef*>(data) = (__bridge_retained CFArrayRef)s->members;
    } else {
      if (p.address.mSelector == kAudioDevicePropertyDataSource && s->fault == Stage::identity)
        return injected;
      UInt32 count{};
      if (size(p, count) || count != bytes) return injected;
      std::memcpy(data, s->values.at(State::key(p)).data(), bytes);
    }
    return noErr;
  }
  OSStatus watch(Property, dispatch_queue_t queue, AudioObjectPropertyListenerBlock block) {
    if (queue) s->indirect = true;
    if (s->fault == Stage::listener && s->attached == 1) return injected;
    ++s->attached;
    s->listener = block;
    return noErr;
  }
  void unwatch(Property, dispatch_queue_t queue, AudioObjectPropertyListenerBlock) {
    if (queue) s->indirect = true;
    --s->attached;
  }
  bool create(Detail&) { return true; }

  OSStatus set(UInt32 key, UInt32 scope, UInt32 bus, UInt32 value) {
    if (key == kAudioOutputUnitProperty_EnableIO && scope == kAudioUnitScope_Input && bus == 1) {
      s->enabled = value == 1;
    } else if (key == kAudioOutputUnitProperty_EnableIO && scope == kAudioUnitScope_Output && !bus) {
      s->playback = value != 0;
    } else if (key == kAudioOutputUnitProperty_CurrentDevice && !scope && !bus &&
               s->enabled && !s->playback) {
      ++s->binds;
      if (s->fault == Stage::bind) return injected;
      if (!s->ignore_bind) s->bound = value;
    } else return injected;
    return noErr;
  }
  OSStatus set(UInt32 key, UInt32 scope, UInt32 bus, const AudioStreamBasicDescription& value) {
    if (key != kAudioUnitProperty_StreamFormat || scope != kAudioUnitScope_Output || bus != 1 ||
        value.mSampleRate != s->native.mSampleRate || s->fault == Stage::client_format) return injected;
    s->client = value;
    s->client.mFormatFlags |= s->extra_flags;
    return noErr;
  }
  OSStatus set(UInt32 key, UInt32 scope, UInt32 bus, AURenderCallbackStruct proc) {
    if (key != kAudioOutputUnitProperty_SetInputCallback || scope || bus || s->fault == Stage::callback)
      return injected;
    s->proc = proc;
    return noErr;
  }
  bool get(UInt32 key, UInt32 scope, UInt32 bus, UInt32& value, Detail&) const {
    if (key == kAudioOutputUnitProperty_EnableIO) {
      if (scope == kAudioUnitScope_Input && bus == 1) value = s->enabled;
      else if (scope == kAudioUnitScope_Output && bus == 0) value = s->playback;
      else return false;
    } else if (scope || bus) return false;
    else if (key == kAudioOutputUnitProperty_CurrentDevice) value = s->bound;
    else if (key == kAudioUnitProperty_MaximumFramesPerSlice) value = 1024;
    else if (key == kAudioOutputUnitProperty_IsRunning) value = s->running;
    else return false;
    return true;
  }
  bool get(UInt32 key, UInt32 scope, UInt32 bus, AudioStreamBasicDescription& value, Detail&) const {
    if (key != kAudioUnitProperty_StreamFormat || bus != 1) return false;
    value = scope == kAudioUnitScope_Input ? s->native : s->client;
    return true;
  }
  OSStatus initialize() { return s->fault == Stage::initialize ? injected : noErr; }
  OSStatus start() {
    if (s->changed_on_start) {
      s->notify({kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, 0});
      return injected;
    }
    if (s->fault == Stage::start) return injected;
    s->running = s->fault != Stage::health;
    if (s->rebind_after_start) s->bound = b;
    return noErr;
  }
  OSStatus render(AudioUnitRenderActionFlags* flags, const AudioTimeStamp* timestamp, UInt32 bus,
                  UInt32 frames, AudioBufferList* list) {
    ++s->renders;
    if (bus != 1 || timestamp->mSampleTime != 441 || list->mNumberBuffers != 1) return injected;
    auto& buffer = list->mBuffers[0];
    auto* pcm = static_cast<float*>(buffer.mData);
    for (UInt32 i = 0; i < frames * buffer.mNumberChannels; ++i)
      pcm[i] = s->bound == b ? .9f : i % buffer.mNumberChannels ? .5f : .25f;
    if (s->transient) {
      const bool member = s->transient == kAudioAggregateDevicePropertyActiveSubDeviceList;
      const Property property{s->bound, s->transient, member ? kAudioObjectPropertyScopeGlobal : input};
      auto& selected = s->values.at(State::key(property)).front();
      const auto original = std::exchange(selected, member ? 514U : 99U);
      pcm[0] = .9f;  // A sample from an unselected source.
      s->notify(property.address);
      selected = original;
      s->notify(property.address);
    }
    if (s->short_render) --buffer.mDataByteSize;
    if (s->nonfinite) pcm[0] = NAN;
    if (s->silence) *flags |= kAudioUnitRenderAction_OutputIsSilence;
    if (s->promote) s->promote->store(2);
    return s->render_error;
  }
  void stop() { ++s->stops; s->running = false; }
  void uninitialize() {}
  void dispose() { ++s->disposed; }
};

struct Route {
  Hal hal;
  State& state{*hal.s};
  std::shared_ptr<std::atomic_uint64_t> admission{std::make_shared<std::atomic_uint64_t>(0)};
  dispatch_semaphore_t received{dispatch_semaphore_create(0)};
  std::vector<Detail> failures;
  std::vector<std::uint64_t> tickets;
  std::vector<std::optional<NativeAudioPacket>> packets;
  std::vector<AudioIssue> issues;
  Clock::time_point last{};
  bool reported_inside_hal{};

  std::string identity(UInt32 selected, Detail& detail) {
    return microphone::IdentityReader(hal, detail).identify(selected).token;
  }
  Open request(UInt32 selected = a) {
    Detail detail;
    Open open;
    open.source = Source::microphone;
    open.microphone_id = selected;
    open.endpoint = identity(selected, detail);
    open.admission = admission;
    open.callbacks.valid = [] { return true; };
    open.callbacks.structured_failure = [this](Failure, Detail value, Clock::time_point at) {
      reported_inside_hal = in_hal;
      failures.push_back(value);
      last = at;
      dispatch_semaphore_signal(received);
    };
    open.callbacks.admitted_sample = [this](auto token, auto packet, auto issue, Clock::time_point at) {
      tickets.push_back(token);
      packets.push_back(std::move(packet));
      issues.push_back(issue);
      last = at;
      dispatch_semaphore_signal(received);
    };
    return open;
  }
  void wait() { HDRSHOT_CHECK(!dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC))); }
};

}  // namespace
}  // namespace hdrshot::mac_inputs

#pragma once

#include <mach/mach_time.h>

#include <array>
#include <atomic>
#include <cstring>

namespace hdrshot::mac_inputs::microphone {

// One producer (this AUHAL's input I/O proc) and one serial consumer.
// Even a lost burst leaves an ordered gap in a reserved slot. Only the
// producer writes produced_, and a slot is not recycled until delivery ends.
template <typename Hal>
class InputQueue {
  static constexpr std::size_t capacity = 8;
  static_assert(std::atomic_uint64_t::is_always_lock_free);
  static_assert(std::atomic_bool::is_always_lock_free);

  struct Slot {
    std::uint64_t admission{}, received{};
    Clock::time_point at{};
    AudioTimeStamp timestamp{};
    UInt32 frames{};
    AudioIssue issue{};
    std::vector<float> samples;
  };

 public:
  bool prepare(Hal& hal, std::atomic_uint64_t& admission, std::atomic_bool& closed,
               const AudioStreamBasicDescription& client, UInt32 maximum) {
    if (!maximum || maximum > 16384 || !client.mChannelsPerFrame || client.mChannelsPerFrame > 32)
      return false;
    hal_ = &hal;
    admission_ = &admission;
    closed_ = &closed;
    maximum_ = maximum;
    channels_ = client.mChannelsPerFrame;
    for (auto& slot : slots_) slot.samples.resize(static_cast<std::size_t>(maximum_) * channels_);
    AVAudioFormat* format = [[AVAudioFormat alloc] initWithStreamDescription:&client];
    if (!format || format.channelCount != channels_) return false;
    pcm_ = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:maximum_];
    return pcm_ && pcm_.mutableAudioBufferList->mNumberBuffers == 1;
  }

  // No allocation, Objective-C, application locks, HAL lookups, dispatch
  // or logging on this path. ioData is null for an AUHAL input callback.
  static OSStatus capture(void* context, AudioUnitRenderActionFlags* flags,
                          const AudioTimeStamp* timestamp, UInt32 bus, UInt32 frames,
                          AudioBufferList*) noexcept {
    auto& queue = *static_cast<InputQueue*>(context);
    const auto ticket = queue.admission_->load(std::memory_order_acquire);
    const auto received = mach_absolute_time();
    const auto at = Clock::now();
    if (!ticket || queue.closed_->load(std::memory_order_acquire)) return noErr;
    const auto write = queue.produced_.load(std::memory_order_relaxed);
    const auto pending = write - queue.consumed_.load(std::memory_order_acquire);
    if (pending > capacity) return noErr;
    auto& slot = queue.slots_[write % queue.slots_.size()];
    slot.admission = ticket;
    slot.received = received;
    slot.at = at;
    slot.frames = 0;
    if (pending == capacity) {
      slot.issue = {.reason = "ingress_full", .observed = capacity, .limit = capacity};
    } else {
      queue.render(slot, flags, timestamp, bus, frames);
    }
    queue.produced_.store(write + 1, std::memory_order_release);
    return noErr;
  }

  template <typename Check>
  void drain(const Callbacks& route, Check check) {
    auto index = consumed_.load(std::memory_order_relaxed);
    const auto end = produced_.load(std::memory_order_acquire);
    if (index == end || closed_->load() || !check()) return;
    while (index != end && !closed_->load()) {
      auto& slot = slots_[index % slots_.size()];
      if (admission_->load() == slot.admission) {
        auto issue = slot.issue;
        auto packet = decode(slot, issue);
        if (!closed_->load() && admission_->load() == slot.admission)
          route.admitted_sample(slot.admission, std::move(packet), issue, slot.at);
      }
      consumed_.store(++index, std::memory_order_release);
    }
  }

 private:
  void render(Slot& slot, AudioUnitRenderActionFlags* flags,
              const AudioTimeStamp* stamp, UInt32 bus, UInt32 frames) noexcept {
    constexpr auto required = kAudioTimeStampHostTimeValid | kAudioTimeStampSampleTimeValid;
    if (!flags || bus != 1 || !frames || frames > maximum_) {
      slot.issue = {.reason = "packet_format", .observed = frames, .limit = maximum_};
      return;
    }
    if (!stamp || (stamp->mFlags & required) != required || !stamp->mHostTime ||
        stamp->mHostTime > INT64_MAX || !std::isfinite(stamp->mSampleTime) ||
        stamp->mSampleTime < 0 || stamp->mSampleTime > 0x1p53 - frames ||
        std::floor(stamp->mSampleTime) != stamp->mSampleTime) {
      slot.issue = {"packet_time"};
      return;
    }
    const auto bytes = static_cast<UInt32>(frames * channels_ * sizeof(float));
    auto* const data = slot.samples.data();
    AudioBufferList list{1, {{channels_, bytes, data}}};
    // Even a broken driver reporting success with an unwritten tail cannot
    // expose samples from a prior occupant of the slot.
    std::memset(data, 0, bytes);
    const auto status = hal_->render(flags, stamp, bus, frames, &list);
    if (status) {
      slot.issue = {.reason = "audio_render", .native_code = status};
      return;
    }
    if (list.mNumberBuffers != 1 || list.mBuffers[0].mData != data ||
        list.mBuffers[0].mDataByteSize != bytes || list.mBuffers[0].mNumberChannels != channels_) {
      slot.issue = {"packet_format"};
      return;
    }
    if (*flags & kAudioUnitRenderAction_OutputIsSilence) std::memset(data, 0, bytes);
    slot.timestamp = *stamp;
    slot.frames = frames;
  }

  std::optional<NativeAudioPacket> decode(const Slot& slot, AudioIssue& issue) {
    if (!slot.frames) return {};
    pcm_.frameLength = slot.frames;
    const auto& output = pcm_.mutableAudioBufferList->mBuffers[0];
    const auto bytes = slot.frames * channels_ * sizeof(float);
    if (output.mDataByteSize != bytes || !output.mData) {
      issue = {"packet_format"};
      return {};
    }
    std::memcpy(output.mData, slot.samples.data(), bytes);
    auto stamp = [AVAudioTime timeWithAudioTimeStamp:&slot.timestamp sampleRate:pcm_.format.sampleRate];
    auto packet = read_microphone_audio(pcm_, stamp, &issue, CMClockMakeHostTimeFromSystemUnits(slot.received));
    if (packet && !packet->capture_floor) {
      issue = {"packet_time"};
      return {};
    }
    if (packet && !std::ranges::all_of(packet->interleaved, [](float x) { return std::isfinite(x); })) {
      issue = {"nonfinite"};
      return {};
    }
    return packet;
  }

  Hal* hal_{};
  std::atomic_uint64_t* admission_{};
  std::atomic_bool* closed_{};
  std::atomic_uint64_t produced_{}, consumed_{};
  UInt32 maximum_{}, channels_{};
  std::array<Slot, capacity + 1> slots_;
  AVAudioPCMBuffer* pcm_{};
};

}  // namespace hdrshot::mac_inputs::microphone

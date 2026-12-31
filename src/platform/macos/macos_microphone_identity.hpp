#pragma once

// Private to macos_recording_inputs.hpp. Only the comparison token contains
// hardware identifiers. Never put the token or a property value in an event.
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace hdrshot::mac_inputs::microphone {
using Detail = RecordingSourceDetail;
using Stage = RecordingSourceStage;
using Api = RecordingSourceApi;

struct Property {
  AudioObjectID object;
  AudioObjectPropertyAddress address;
  Property(AudioObjectID object, AudioObjectPropertySelector selector,
           AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal, UInt32 element = 0)
      : object(object), address{selector, scope, element} {}
};

struct Properties {
  bool has(const Property& p) const { return AudioObjectHasProperty(p.object, &p.address); }
  OSStatus resolve(CFStringRef uid, AudioDeviceID& device) const {
    const Property lookup{kAudioObjectSystemObject, kAudioHardwarePropertyTranslateUIDToDevice};
    UInt32 bytes = sizeof(device);
    return AudioObjectGetPropertyData(lookup.object, &lookup.address, sizeof(uid), &uid, &bytes, &device);
  }
  OSStatus size(const Property& p, UInt32& bytes) const {
    return AudioObjectGetPropertyDataSize(p.object, &p.address, 0, nullptr, &bytes);
  }
  OSStatus read(const Property& p, UInt32& bytes, void* result) const {
    return AudioObjectGetPropertyData(p.object, &p.address, 0, nullptr, &bytes, result);
  }
};

inline bool ok(OSStatus result, Detail& fact) {
  if (result) fact.os_status = result;
  return !result;
}

inline bool supported_rate(double rate) {
  return std::isfinite(rate) && rate >= 8000 && rate <= 384000 && std::floor(rate) == rate;
}

struct Identity {
  std::string token;
  UInt32 channels{};
  double rate{};
  std::vector<Property> watches;
};

// Record ordered input streams, their active channel ranges and data-source
// selections (which can be per channel). No output or device enumeration.
// A failed read must never compare equal to an unsupported optional property.
template <typename Hal>
class IdentityReader {
 public:
  IdentityReader(Hal& hal, Detail& detail, bool observe = false)
      : hal_(hal), detail_(detail), observe_(observe) {}

  Identity identify(AudioDeviceID selected) {
    detail_.api = Api::core_audio;
    detail_.stage = Stage::default_input;
    AudioDeviceID device{};
    if (!get({kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice}, device) || !device)
      return {};
    detail_.device_match = !selected || selected == device;
    if (!*detail_.device_match) return {};
    detail_.stage = Stage::device_alive;
    UInt32 alive{};
    if (!get({device, kAudioDevicePropertyDeviceIsAlive}, alive) || !alive) return {};
    detail_.stage = Stage::identity;
    AudioClassID kind{};
    if (!get({device, kAudioObjectPropertyClass}, kind, false)) return {};
    const bool aggregate = kind == kAudioAggregateDeviceClassID;
    detail_.aggregate = aggregate;
    std::string uid;
    if (!read_uid(device, uid)) return {};
    append(device);
    append(kind);
    append_uid(uid);
    if (!streams(device, result_.channels, result_.rate) || !result_.channels) return {};
    if (aggregate && !members(device)) return {};
    return std::move(result_);
  }

 private:
  template <typename T>
  bool get(Property p, T& data, bool watch = true) {
    UInt32 bytes = sizeof(T);
    if (!ok(hal_.read(p, bytes, &data), detail_) || bytes != sizeof(T)) return false;
    if (observe_ && watch) result_.watches.push_back(p);
    return true;
  }

  bool array(Property p, std::vector<UInt32>& data) {
    UInt32 bytes{};
    if (!ok(hal_.size(p, bytes), detail_) || bytes % sizeof(UInt32) || bytes > 256 * sizeof(UInt32))
      return false;
    data.resize(bytes / sizeof(UInt32));
    if (bytes && (!ok(hal_.read(p, bytes, data.data()), detail_) || bytes != data.size() * sizeof(UInt32)))
      return false;
    if (observe_) result_.watches.push_back(p);
    return true;
  }

  template <typename T> void append(T value) {
    result_.token.append(reinterpret_cast<const char*>(&value), sizeof(T));
  }
  void append_uid(const std::string& uid) {
    append(uid.size());
    result_.token.append(uid);
  }
  static std::string text(NSString* value) {
    if (![value isKindOfClass:NSString.class] || !value.length) return {};
    const auto* data = value.UTF8String;
    return data ? std::string(data, [value lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) : std::string{};
  }
  bool read_uid(AudioDeviceID device, std::string& uid) {
    CFStringRef ref{};
    if (!get({device, kAudioDevicePropertyDeviceUID}, ref, false)) return false;
    uid = text(CFBridgingRelease(ref));
    return !uid.empty();
  }

  bool streams(AudioDeviceID device, UInt32& channels, double& rate) {
    constexpr auto input = kAudioObjectPropertyScopeInput;
    std::vector<UInt32> ids;
    if (!array({device, kAudioDevicePropertyStreams, input}, ids)) return false;
    append(ids.size());
    for (const auto id : ids) {
      UInt32 direction{}, first{}, active{};
      AudioStreamBasicDescription format{};
      if (!id || !get({id, kAudioStreamPropertyDirection}, direction, false) || direction != 1 ||
          !get({id, kAudioStreamPropertyIsActive}, active) || !active ||
          !get({id, kAudioStreamPropertyStartingChannel}, first) || first != channels + 1 ||
          !get({id, kAudioStreamPropertyVirtualFormat}, format)) return false;
      if (!format.mChannelsPerFrame || format.mChannelsPerFrame > 32 - channels ||
          !supported_rate(format.mSampleRate) || (rate != 0. && rate != format.mSampleRate)) {
        detail_.stage = Stage::hardware_format;
        detail_.format_valid = false;
        return false;
      }
      channels += format.mChannelsPerFrame;
      rate = format.mSampleRate;
      append(id);
      append(first);
      append(active);
      append(format.mChannelsPerFrame);
      append(format.mSampleRate);
      append(format.mFormatID);
      append(format.mFormatFlags);
    }
    if (!channels) return true;
    for (UInt32 element = 0; element <= channels; ++element) {
      const Property source{device, kAudioDevicePropertyDataSource, input, element};
      std::vector<UInt32> current;
      if (hal_.has(source) && (!array(source, current) || current.empty())) return false;
      append(current.size());
      for (const auto value : current) append(value);
    }
    return true;
  }

  bool members(AudioDeviceID device) {
    CFArrayRef raw{};
    if (!get({device, kAudioAggregateDevicePropertyFullSubDeviceList}, raw)) return false;
    NSArray* ordered = CFBridgingRelease(raw);
    if (![ordered isKindOfClass:NSArray.class] || !ordered.count || ordered.count > 256) return false;
    std::vector<UInt32> active;
    if (!array({device, kAudioAggregateDevicePropertyActiveSubDeviceList}, active) || active.empty()) return false;
    std::vector<std::string> uids(active.size());
    for (std::size_t i = 0; i < active.size(); ++i)
      if (!active[i] || active[i] == device || !read_uid(active[i], uids[i])) return false;
    // The full list defines stream order. The active list alone does not.
    // Every live input range must be accounted for once, including when the
    // aggregate also has output-only members.
    append(ordered.count);
    UInt32 mapped{};
    for (NSString* value in ordered) {
      const auto uid = text(value);
      if (uid.empty()) return false;
      append_uid(uid);
      const auto member = std::find(uids.begin(), uids.end(), uid);
      const auto index = static_cast<std::size_t>(member - uids.begin());
      append(index);
      if (member == uids.end()) continue;
      member->clear();
      // An active AudioSubDevice is a proxy without an IO path or
      // streams (AudioHardware.h). Resolve the ordered UID to the real
      // device before checking the stream ranges and selected data sources.
      append(active[index]);
      AudioDeviceID id{};
      std::string actual;
      if (!ok(hal_.resolve((__bridge CFStringRef)value, id), detail_) || !id || id == device ||
          !read_uid(id, actual) || actual != uid) return false;
      append(id);
      UInt32 count{};
      double rate{};
      if (!streams(id, count, rate) || count > result_.channels - mapped) return false;
      if (count) {
        UInt32 alive{};
        if (!get({id, kAudioDevicePropertyDeviceIsAlive}, alive) || !alive) return false;
      }
      mapped += count;
    }
    return mapped == result_.channels && std::ranges::all_of(uids, [](const auto& uid) { return uid.empty(); });
  }

  Hal& hal_;
  Detail& detail_;
  const bool observe_;
  Identity result_;
};
}  // namespace hdrshot::mac_inputs::microphone

namespace hdrshot::mac_inputs {
inline std::string microphone_identity(AudioDeviceID device, RecordingSourceDetail& detail) {
  @try {
    microphone::Properties properties;
    return microphone::IdentityReader(properties, detail).identify(device).token;
  } @catch (NSException*) {
    detail.exception = true;
    return {};
  }
}

inline std::string microphone_key(AudioDeviceID actual = kAudioObjectUnknown) {
  RecordingSourceDetail detail;
  return microphone_identity(actual, detail);
}
}  // namespace hdrshot::mac_inputs

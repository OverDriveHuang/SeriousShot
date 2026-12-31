#pragma once

#include "platform/macos/macos_recording_audio.hpp"
#include "ports/cast_trace.hpp"

#import <IOKit/IOKitLib.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>

namespace hdrshot::mac_cast {

// The unlocked marker can be missing. Require both the current login and
// the unique active console session, and reject a lock reported by either.
inline bool active_session(NSArray* users, NSDictionary* current) {
  const auto active = [](NSDictionary* session) {
    return session && session[(__bridge NSString*)kCGSessionOnConsoleKey] == (__bridge id)kCFBooleanTrue &&
        session[(__bridge NSString*)kCGSessionLoginDoneKey] == (__bridge id)kCFBooleanTrue &&
        (!session[@"CGSSessionScreenIsLocked"] || session[@"CGSSessionScreenIsLocked"] == (__bridge id)kCFBooleanFalse);
  };
  if (![users isKindOfClass:NSArray.class] || !active(current)) return false;
  bool found = false;
  for (NSDictionary* user in users) {
    if (![user isKindOfClass:NSDictionary.class]) return false;
    if (user[(__bridge NSString*)kCGSessionOnConsoleKey] == (__bridge id)kCFBooleanFalse) continue;
    if (found || !active(user)) return false;
    found = true;
  }
  return found;
}

// A microphone-only preview and the initial screen-permission request both
// need a safe console, independently of the screen capture permission.
inline bool safe_display(CGDirectDisplayID display) {
  if (!display || !CGDisplayIsOnline(display) || !CGDisplayIsActive(display) ||
      CGDisplayIsAsleep(display)) return false;
  const auto root = IORegistryGetRootEntry(kIOMainPortDefault);
  if (!root) return false;
  NSArray* users = CFBridgingRelease(IORegistryEntryCreateCFProperty(root, CFSTR("IOConsoleUsers"), nullptr, 0));
  IOObjectRelease(root);
  return active_session(users, CFBridgingRelease(CGSessionCopyCurrentDictionary()));
}

inline bool can_capture(CGDirectDisplayID display) {
  return safe_display(display) && CGPreflightScreenCaptureAccess();
}

inline CMTime host_time() { return CMClockGetTime(CMClockGetHostTimeClock()); }

inline bool host_stamp(CMTime at) {
  return CMTIME_IS_NUMERIC(at) && !at.epoch && at.value >= 0 && at.timescale > 0;
}

// Diagnostics only. Subtract before rounding, including for unlike timebases.
// A nonnegative int64 value times an int32 scale times 10^6 fits in 114 bits.
// Zero denotes an invalid / unrepresentable positive difference, never a bin.
inline std::uint64_t positive_us(CMTime later, CMTime earlier) noexcept {
  if (!host_stamp(later) || !host_stamp(earlier)) return 0;
  using Wide = __int128;
  const auto delta = Wide{later.value} * earlier.timescale - Wide{earlier.value} * later.timescale;
  if (delta <= 0) return 0;
  const auto scale = Wide{later.timescale} * earlier.timescale;
  const auto us = (delta * 1'000'000 + scale - 1) / scale;
  return us <= std::numeric_limits<std::uint64_t>::max() ? static_cast<std::uint64_t>(us) : 0;
}

// Future PTS means zero measurable age, not a future capture. Keep the
// original stamps for diagnostics, equality and verifiable source order.
struct SampleTime {
  CMTime source{kCMTimeInvalid};
  std::optional<CMTime> displayed{};
  CMTime obtained{kCMTimeInvalid};
  std::uint64_t sequence{};

  bool ahead(CMTime stamp) const {
    return host_stamp(stamp) && host_stamp(obtained) && CMTimeCompare(stamp, obtained) > 0;
  }
  CMTime effective() const { return ahead(source) ? obtained : source; }

  // Observe each original exactly once. Reject reasons are a separate
  // partition, even if a malformed attachment accompanies a positive skew.
  bool observe(CastTrace& trace, bool shot) const {
    if (!trace.active()) return false;
    using M = CastMetric;
    const bool pts = ahead(source);
    const bool display = displayed && ahead(*displayed);
    if (!pts && !display) return false;
    const auto us = pts ? positive_us(source, obtained) : 0;
    const auto other = display ? positive_us(*displayed, obtained) : 0;
    trace.batch({{cast_source_ahead_bucket(us), pts}, {M::source_ahead_max_us, us, CastOp::peak},
                 {M::mac_shot_ahead, shot && pts}, {M::mac_both_ahead, pts && display},
                 {cast_display_ahead_bucket(other), display}, {M::mac_display_ahead_max_us, other, CastOp::peak}});
    return pts;
  }
};

// When present the WindowServer timestamp is independent evidence. Never
// discard a malformed attachment as if no display event had been supplied.
inline std::optional<CMTime> display_time(NSDictionary* attachment) {
  NSNumber* ticks = attachment[SCStreamFrameInfoDisplayTime];
  if (!ticks) return {};
  if (![ticks isKindOfClass:NSNumber.class] || ticks.longLongValue <= 0) return kCMTimeInvalid;
  return CMClockMakeHostTimeFromSystemUnits(ticks.unsignedLongLongValue);
}

inline std::optional<CastMetric> capture_rejection(CMTime source, std::optional<CMTime> displayed,
                                                   CMTime obtained, CMTime lower, CMTime now) {
  if (!host_stamp(lower)) return CastMetric::mac_reject_lower_invalid;
  if (!host_stamp(now)) return CastMetric::mac_reject_now_invalid;
  if (!host_stamp(obtained)) return CastMetric::mac_reject_obtained_invalid;
  if (CMTimeCompare(obtained, now) > 0) return CastMetric::mac_reject_obtained_after_now;
  if (!host_stamp(source)) return CastMetric::mac_reject_source_invalid;
  if (CMTimeCompare(source, lower) < 0 || CMTimeCompare(obtained, lower) < 0) return CastMetric::mac_reject_source_before_lower;
  if (displayed) {
    if (!host_stamp(*displayed)) return CastMetric::mac_reject_displayed_invalid;
    if (CMTimeCompare(*displayed, lower) < 0) return CastMetric::mac_reject_displayed_before_lower;
  }
  return {};
}

inline bool captured_between(CMTime source, std::optional<CMTime> displayed,
                             CMTime obtained, CMTime lower, CMTime now,
                             std::optional<CastMetric>* first = nullptr) {
  const auto reason = capture_rejection(source, displayed, obtained, lower, now);
  if (first) *first = reason;
  return !reason;
}

// These are the only mid-conversion changes that preserve the submitted
// encoding settings and reference chain. Keep the earlier frozen proof.
inline bool pure_approval(const CastVideoPlan& submitted, const CastVideoPlan& current) {
  if (!submitted.moonlight || submitted.request_idr || current.rebuild ||
      submitted.suspended || submitted.probe || current.revision <= submitted.revision ||
      current.admission_revision <= submitted.admission_revision) return false;
  auto expected = submitted;
  expected.rebuild = false;
  expected.revision = current.revision;
  expected.admission_revision = current.admission_revision;
  return expected == current;
}

struct CaptureProof {
  std::uint64_t revision{};
  CMTime lower{kCMTimeZero};

  // Convert approval to the active media clock, rounding outward at both
  // precision changes. A paused interval does not consume presentation time.
  std::optional<recording_media::Time> minimum(const recording_media::Timeline& timeline) const {
    using namespace std::chrono;
    const auto at = media_time(CMTimeConvertScale(lower, 1000000000, kCMTimeRoundingMethod_RoundTowardPositiveInfinity));
    const auto origin = timeline.origin();
    if (!at || !origin || !host_stamp(lower)) return {};
    const auto delta = ceil<microseconds>(timeline.elapsed(*at));
    if (delta > duration_cast<microseconds>(recording_media::Time::max() - *origin)) return {};
    return *origin + delta;
  }

  // With no prior media, the first picture sets the origin and emits zero.
  bool covers(recording_media::Time origin, recording_media::Time presentation) const {
    if (!revision) return true;
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(presentation - origin);
    return CMTimeCompare(CMTimeAdd(core_media_time(origin), CMTimeMake(stamp.count(), 1000000)), lower) >= 0;
  }
};

// Worker-owned. This boundary uses the same clock as SCK, sampled *after*
// observing the plan. A local request for another IDR is not an admission.
struct Admission {
  std::uint64_t generation{}, revision{}, accepted{}, last_marker{};
  // Only a source transition invalidates pixels for Moonlight. Each new
  // viewer still has a separate lower bound on the outgoing media timestamp.
  CMTime source_lower{kCMTimeZero}, lower{kCMTimeZero}, accepted_lower{kCMTimeZero};

  bool observe(const CastVideoPlan& plan) {
    const bool changed = generation != plan.generation;
    const auto marker = plan.admission_revision;
    if (!plan.revision || !plan.generation || plan.generation < generation || marker > plan.revision ||
        (!changed && marker < revision) || (plan.suspended && marker)) return false;
    if (!changed && marker == revision) return true;
    if (marker) {
      const auto at = host_time();
      if (marker <= last_marker || !host_stamp(at) || CMTimeCompare(at, lower) < 0) return false;
      if (changed || !revision || !plan.moonlight) source_lower = at;
      lower = at;
      last_marker = marker;
    }
    if (changed) clear_accepted();
    generation = plan.generation;
    revision = marker;
    return true;
  }

  bool waiting() const { return revision > accepted; }

  bool can_request(CMTime now) const {
    // Match the existing first-picture window. If the viewer has already
    // timed out, keep serving existing viewers without polling for screenshots.
    return waiting() && host_stamp(now) && CMTimeCompare(now, lower) >= 0 &&
        CMTimeCompare(CMTimeSubtract(now, lower), CMTimeMake(12, 1)) < 0;
  }

  bool allows(CMTime source, std::optional<CMTime> displayed, CMTime obtained,
              std::optional<CastMetric>* first = nullptr) const {
    return captured_between(source, displayed, obtained, source_lower, host_time(), first);
  }

  CaptureProof latest() const { return {revision, lower}; }
  CaptureProof retained() const { return {accepted, accepted_lower}; }

  void accept(CaptureProof proof) {
    if (proof.revision < accepted) return;
    accepted = proof.revision;
    accepted_lower = proof.lower;
  }

  void clear_accepted() {
    accepted = 0;
    accepted_lower = kCMTimeZero;
  }

  bool covers(recording_media::Time origin, recording_media::Time presentation) const {
    return latest().covers(origin, presentation);
  }
};

inline SCContentFilter* protected_filter(SCDisplay* display, SCShareableContent* content) {
  // An application-wide exclusion covers later approval windows, menus and
  // credentials as well as the original selection. Never fall back to a list.
  @try {
    for (SCRunningApplication* app in content.applications) {
      if (app.processID == NSProcessInfo.processInfo.processIdentifier)
        return [[SCContentFilter alloc] initWithDisplay:display excludingApplications:@[app] exceptingWindows:@[]];
    }
  } @catch (NSException*) {}
  return nil;
}

// VT writes length-prefixed HEVC. Prefix every IDR with its parameter sets,
// including after a still period. A CRA without references is not assumed.
inline std::vector<std::uint8_t> annex_b(CMSampleBufferRef sample, bool key) {
  constexpr std::size_t limit = cast_max_video_bytes;
  auto format = CMSampleBufferGetFormatDescription(sample);
  auto data = CMSampleBufferGetDataBuffer(sample);
  if (!format || !data || CMSampleBufferGetNumSamples(sample) != 1) return {};
  const auto size = CMBlockBufferGetDataLength(data);
  if (!size || size > limit) return {};
  std::vector<std::uint8_t> bytes;
  if (key) {
    std::size_t count{};
    int length_size{};
    unsigned seen = 0;
    if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, nullptr, nullptr,
        &count, &length_size) || length_size != 4 || count > 64) return {};
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint8_t* nal{};
      std::size_t length{};
      if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &nal, &length, nullptr, nullptr) ||
          length < 2 || length > 65535) return {};
      const auto type = (nal[0] >> 1) & 63;
      if (type >= 32 && type <= 34) seen |= 1u << (type - 32);
      bytes.insert(bytes.end(), {0, 0, 0, 1});
      bytes.insert(bytes.end(), nal, nal + length);
    }
    if (seen != 7 || bytes.size() + size > limit) return {};
  }
  auto offset = bytes.size();
  bytes.resize(offset + size);
  if (CMBlockBufferCopyDataBytes(data, 0, size, bytes.data() + offset)) return {};
  bool idr = false;
  while (offset < bytes.size()) {
    if (bytes.size() - offset < 6) return {};
    auto* p = bytes.data() + offset;
    const std::size_t length = (std::size_t{p[0]} << 24) | (std::size_t{p[1]} << 16) |
                               (std::size_t{p[2]} << 8) | p[3];
    if (length < 2 || length > bytes.size() - offset - 4) return {};
    const auto type = (p[4] >> 1) & 63;
    idr |= type == 19 || type == 20;
    p[0] = p[1] = p[2] = 0;
    p[3] = 1;
    offset += 4 + length;
  }
  if (key != idr) return {};
  return bytes;
}

// No frames are submitted between the setters. Write the average first on a
// downshift so it never exceeds the peak, and the peak first on an upshift.
// Return actual values even when the driver only accepted a partial update.
struct Rates {
  std::uint32_t target{}, peak{};
  int fps{};

  bool matches(const CastVideoPlan& plan) const {
    return target == plan.target_bps && peak == plan.peak_bps && fps == plan.fps;
  }

  OSStatus set(VTCompressionSessionRef session, const CastVideoPlan& plan) const {
    if (!session || !plan.target_bps || plan.target_bps > plan.peak_bps ||
        plan.target_bps % 1000 || plan.peak_bps % 1000 ||
        (plan.fps != 15 && plan.fps != 30 && plan.fps != 60)) return kVTParameterErr;
    const auto write = [&](CFStringRef key, id value) {
      return VTSessionSetProperty(session, key, (__bridge CFTypeRef)value);
    };
    const auto average = [&] { return write(kVTCompressionPropertyKey_AverageBitRate, @(plan.target_bps)); };
    const auto limit = [&] { return write(kVTCompressionPropertyKey_DataRateLimits, @[@(plan.peak_bps / 8), @1]); };
    const bool down = !target || plan.target_bps < target;
    auto status = down ? average() : limit();
    if (!status) status = down ? limit() : average();
    if (!status) status = write(kVTCompressionPropertyKey_ExpectedFrameRate, @(plan.fps));
    return status;
  }

  OSStatus read(VTCompressionSessionRef session, const CastVideoPlan& plan) {
    if (!session) return kVTParameterErr;
    OSStatus status = noErr;
    const auto value = [&](CFStringRef key) -> id {
      CFTypeRef result = nullptr;
      const auto error = VTSessionCopyProperty(session, key, nullptr, &result);
      if (!status) status = error;
      return CFBridgingRelease(result);
    };
    target = [value(kVTCompressionPropertyKey_AverageBitRate) unsignedIntValue];
    NSArray* limits = value(kVTCompressionPropertyKey_DataRateLimits);
    peak = limits.count == 2 && [limits[1] doubleValue] == 1.0 ? [limits[0] unsignedIntValue] * 8u : 0u;
    fps = [value(kVTCompressionPropertyKey_ExpectedFrameRate) intValue];
    if (status) return status;
    return matches(plan) ? noErr : static_cast<OSStatus>(kVTPropertyNotSupportedErr);
  }
};

// Only the monotonic slot decides when to select an input. Source timestamps
// still determine presentation time. Late wakeups never accumulate
// a backlog of ticks to replay. Small timer jitter stays on the original grid.
struct Cadence {
  using Time = std::chrono::nanoseconds;
  using Point = RecordingClock::time_point;
  std::optional<Point> last_slot;
  static Time period(int fps) { return Time{1'000'000'000 / fps}; }
  Point due(int fps) const { return last_slot ? *last_slot + period(fps) : Point::min(); }
  void commit(Point at, int fps) {
    const auto slot = due(fps);
    last_slot = !last_slot || at - slot > period(fps) / 4 ? at : slot;
  }
};

}  // namespace hdrshot::mac_cast

#pragma once

#import <CoreMedia/CoreMedia.h>

// This header is confined to the two synthetic targets which compile the
// capture adapter inline. All non-scripted tests read the real host clock.
namespace {
thread_local CMTime scripted_host{kCMTimeInvalid};

CMTime host_for_test(CMClockRef clock) {
  return CMTIME_IS_NUMERIC(scripted_host) && clock == CMClockGetHostTimeClock()
      ? scripted_host : CMClockGetTime(clock);
}

struct SourceClock {
  CMTime prior{scripted_host};
  explicit SourceClock(CMTime now) { scripted_host = now; }
  ~SourceClock() { scripted_host = prior; }
};
}  // namespace

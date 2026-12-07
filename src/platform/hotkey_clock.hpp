#pragma once

#include <chrono>

#ifdef __APPLE__
#include <time.h>
#endif

namespace hdrshot {

// Carbon timestamps use awake uptime. Keep exclusion boundaries in this
// clock because the recording timeline's steady clock also advances in sleep.
struct HotkeyClock {
  using duration = std::chrono::nanoseconds;
  using time_point = std::chrono::time_point<HotkeyClock, duration>;

  static time_point now() {
#ifdef __APPLE__
    return time_point{duration{clock_gettime_nsec_np(CLOCK_UPTIME_RAW)}};
#else
    return time_point{std::chrono::duration_cast<duration>(
        std::chrono::steady_clock::now().time_since_epoch())};
#endif
  }
};

}  // namespace hdrshot

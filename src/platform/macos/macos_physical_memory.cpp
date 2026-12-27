#include "platform/physical_memory.hpp"

#include <sys/sysctl.h>

namespace hdrshot {

std::uint64_t physical_memory_bytes() noexcept {
  std::uint64_t total{};
  size_t bytes = sizeof(total);
  return sysctlbyname("hw.memsize", &total, &bytes, nullptr, 0) == 0 ? total : 0;
}

std::uint32_t native_window_bytes_per_pixel(bool analyzer) noexcept {
  // Metal presenters bind the original texture. Analysis keeps a work
  // texture and up to two detailed projections in addition to that source.
  return analyzer ? 16U + 24U : 0U;
}

}  // namespace hdrshot

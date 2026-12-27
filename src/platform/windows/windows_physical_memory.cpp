#include "platform/physical_memory.hpp"

#include <windows.h>

namespace hdrshot {

std::uint64_t physical_memory_bytes() noexcept {
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  return GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys : 0;
}

std::uint32_t native_window_bytes_per_pixel(bool analyzer) noexcept {
  // Analysis upload + work + presenter upload, detailed projections and
  // the presenter's two false-color blur surfaces. A pin has up to three
  // source uploads (main, thumbnail and preview).
  return analyzer ? 3U * 16U + 24U + 2U * 16U : 3U * 16U;
}

}  // namespace hdrshot

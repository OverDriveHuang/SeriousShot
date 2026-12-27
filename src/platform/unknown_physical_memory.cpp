#include "platform/physical_memory.hpp"

namespace hdrshot {
std::uint64_t physical_memory_bytes() noexcept { return 0; }
std::uint32_t native_window_bytes_per_pixel(bool analyzer) noexcept { return analyzer ? 32U : 16U; }
}  // namespace hdrshot

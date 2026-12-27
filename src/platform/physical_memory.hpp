#pragma once

#include <cstdint>

namespace hdrshot {

// Zero means that the platform could not provide its physical memory size.
[[nodiscard]] std::uint64_t physical_memory_bytes() noexcept;

// Resident image-sized resources in addition to the shared frozen original.
// This is an admission estimate, not a driver allocation limit.
[[nodiscard]] std::uint32_t native_window_bytes_per_pixel(bool analyzer) noexcept;

}  // namespace hdrshot

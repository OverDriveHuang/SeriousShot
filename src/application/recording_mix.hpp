#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace hdrshot::recording_media::detail {

// The macOS recovery spool reproduces Mix from the two aligned source tracks.
// Keep the operation sample-local so any prefix can be replayed in arbitrary batches.
inline std::array<float, 2> mix(std::array<float, 2> system, float microphone) {
  const auto left = static_cast<double>(system[0]) + microphone;
  const auto right = static_cast<double>(system[1]) + microphone;
  const auto peak = std::max({1.0, std::abs(left), std::abs(right)});
  return {static_cast<float>(left / peak), static_cast<float>(right / peak)};
}

}  // namespace hdrshot::recording_media::detail

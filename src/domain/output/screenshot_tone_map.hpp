#pragma once

#include "domain/color/extended_p3_mapper.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace hdrshot {

// Linear Display P3-D65, 1 = 203 nit. The GPU renderers consume the same
// histogram weights. Positive binary16 codes are already sorted by value.
inline constexpr std::uint16_t kWhiteHalf = 0x3c00;
inline constexpr std::size_t kScreenshotBins = 0x7c00 - kWhiteHalf;

inline const auto& screenshot_weights() {
  static const auto table = [] {
    std::array<float, kScreenshotBins> weights{};
    for (std::size_t i = 1; i < weights.size(); ++i) {
      const auto x = ExtendedP3Mapper::decode_binary16(
          static_cast<std::uint16_t>(kWhiteHalf + i)).value();
      const auto s = std::log2(x);
      weights[i] = 0.76F * s * s / (s * s + 3.05F);
    }
    return weights;
  }();
  return table;
}

inline float screenshot_reserve(float mean, float peak_limit) {
  // Six extra percentage points fade in over 1..4% of output white.
  const float t = std::clamp((mean - 0.01F) / 0.03F, 0.0F, 1.0F);
  return std::min(peak_limit, mean + 0.06F * t * t * (3.0F - 2.0F * t));
}

inline float screenshot_gain(float x, float peak, float c) {
  const float w = 1.0F - c;
  if (x <= 1.0F) return w + 0.6F * c * (1.0F - x) / (1.0F + 5.0F * x);
  if (c <= 0.0F || x >= peak) return 1.0F / x;
  // Invert the quadratic shoulder in z = 2 (sqrt(x) - 1).
  const float u = 0.45F * c / (w - 0.1F * c);
  const float v = 2.0F * (peak - 1.0F) / (std::sqrt(peak) + 1.0F) - 2.0F * u;
  const float z = 2.0F * (x - 1.0F) / (std::sqrt(x) + 1.0F);
  const float t = z / (u + std::sqrt(std::max(0.0F, u * u + v * z)));
  return (w + c * t * (0.9F + 0.1F * t)) / x;
}

// Portable reference for callers without a GPU-provided base. Reject invalid
// samples before indexing tables. Alpha is padding, ignored on input.
inline std::vector<std::uint8_t> screenshot_sdr_base(std::span<const std::uint16_t> rgba) {
  if (rgba.empty() || rgba.size() % 4 != 0) return {};
  std::array<std::uint32_t, kScreenshotBins> bins{};
  std::uint16_t high = kWhiteHalf;
  for (std::size_t i = 0; i < rgba.size(); i += 4) {
    std::uint16_t m = 0;
    for (unsigned j = 0; j < 3; ++j) {
      const auto bits = rgba[i + j];
      if (bits >= 0x7c00 && bits != 0x8000) return {};
      if (bits != 0x8000) m = std::max(m, bits);
    }
    high = std::max(high, m);
    if (m > kWhiteHalf) ++bins[m - kWhiteHalf];
  }
  const auto& table = screenshot_weights();
  const auto count = (rgba.size() / 4 + 99) / 100;
  auto remaining = count;
  double sum = 0;
  for (std::size_t i = high - kWhiteHalf; i && remaining; --i) {
    const auto take = std::min<std::size_t>(bins[i], remaining);
    sum += static_cast<double>(take) * table[i];
    remaining -= take;
  }
  const auto c = screenshot_reserve(static_cast<float>(sum / static_cast<double>(count)),
                                    table[high - kWhiteHalf]);
  const float peak = ExtendedP3Mapper::decode_binary16(high).value();
  std::vector<std::uint8_t> out(rgba.size());
  for (std::size_t i = 0; i < rgba.size(); i += 4) {
    float rgb[3];
    for (unsigned j = 0; j < 3; ++j)
      rgb[j] = ExtendedP3Mapper::decode_binary16(rgba[i + j]).value();
    const auto gain = screenshot_gain(std::max({rgb[0], rgb[1], rgb[2]}), peak, c);
    for (unsigned j = 0; j < 3; ++j) {
      const float linear = std::clamp(rgb[j] * gain, 0.0F, 1.0F);
      out[i + j] = static_cast<std::uint8_t>(std::lround(
          255.0F * ExtendedP3Mapper::encode_extended_srgb(linear)));
    }
    out[i + 3] = 255;
  }
  return out;
}

}  // namespace hdrshot

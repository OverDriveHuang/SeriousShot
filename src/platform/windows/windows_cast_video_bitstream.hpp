#pragma once

#include "ui/qt/cast_player.hpp"
#include <algorithm>
#include <optional>
#include <cstdint>
#include <span>
#include <source_location>
#include <stdexcept>
#include <string>
#include <vector>

namespace hdrshot::windows_cast::video_detail {

inline void require(bool condition, std::source_location at = std::source_location::current()) {
  if (!condition) throw std::runtime_error(std::string("Unsupported or inconsistent cast video at ") +
                                          at.function_name() + "/" + std::to_string(at.line()));
}

struct Format {
  unsigned width, height;
  bool ten, full_chroma, pq, p3;

  explicit Format(const CastMedia& media)
      : width(static_cast<unsigned>(media.size.width())),
        height(static_cast<unsigned>(media.size.height())),
        ten(media.bits == 10), full_chroma(media.chroma == 444),
        pq(media.color == QStringLiteral("pq")), p3(media.color == QStringLiteral("p3")) {
    require(width && height && width <= 8192 && height <= 8192 &&
            width * height <= 8192 * 4320 &&
            (full_chroma || !((width | height) & 1u)) &&
            (full_chroma || media.chroma == 420) && (ten || media.bits == 8) &&
            (pq || p3 || media.color == QStringLiteral("709")) && (!pq || ten));
  }
};

// A decoder may omit VUI fields on its output type, or offer conversions to
// lower chroma/bit depths. Check every sequence header *before* feeding it.
// This is the read-only subset used by our encoders, not an SPS rewriter.
class Sequence {
  std::vector<std::uint8_t> bytes_;
  size_t at_{};

  unsigned read(unsigned count = 1) {
    require(count <= 32 && count <= 8 * bytes_.size() - at_);
    unsigned value{};
    while (count--) {
      value = (value << 1) | ((bytes_[at_ / 8] >> (7 - at_ % 8)) & 1);
      ++at_;
    }
    return value;
  }
  void skip(unsigned count) {
    require(count <= 8 * bytes_.size() - at_);
    at_ += count;
  }
  unsigned ue() {
    unsigned n{};
    while (!read()) require(++n <= 24);
    return (1u << n) - 1 + read(n);
  }
  void codes(unsigned n) { while (n--) ue(); }

  void references() {
    const auto sets = ue();
    require(sets <= 64);
    std::vector<int> previous;
    for (unsigned i = 0; i < sets; ++i) {
      std::vector<int> deltas;
      if (i && read()) {
        const int sign = read() ? -1 : 1;
        const unsigned distance = ue();
        require(distance <= 32767);
        const int shift = sign * static_cast<int>(distance + 1);
        for (size_t j = 0; j <= previous.size(); ++j) {
          if (!read() && !read()) continue;
          const int delta = shift + (j < previous.size() ? previous[j] : 0);
          if (delta) deltas.push_back(delta);
        }
        std::sort(deltas.begin(), deltas.end(), [](int a, int b) {
          if ((a < 0) != (b < 0)) return a < 0;
          return a < 0 ? a > b : a < b;
        });
      } else {
        const unsigned negative = ue(), positive = ue();
        require(negative + positive <= 16);
        int delta{};
        for (unsigned j = 0; j < negative + positive; ++j) {
          if (j == negative) delta = 0;
          const unsigned distance = ue();
          require(distance <= 32767);
          delta += (j < negative ? -1 : 1) * static_cast<int>(distance + 1);
          deltas.push_back(delta);
          skip(1);
        }
      }
      require(deltas.size() <= 16);
      previous.swap(deltas);
    }
  }

 public:
  explicit Sequence(std::span<const std::uint8_t> payload) {
    require(!payload.empty() && payload.size() < 65536);
    bytes_.reserve(payload.size());
    unsigned zeros = 0;
    for (auto b : payload) {
      if (zeros == 2 && b == 3) {
        zeros = 0;
        continue;
      }
      bytes_.push_back(b);
      zeros = b == 0 ? zeros + 1 : 0;
    }
  }

  bool check(const Format& f) {
    skip(4);
    const auto layers = read(3);
    require(layers <= 6);
    skip(1 + 96);  // temporal nesting, general profile/tier/level
    if (layers) {
      unsigned extra{};
      for (unsigned n = 0; n < layers; ++n) {
        if (read()) extra += 88;
        if (read()) extra += 8;
      }
      skip(2 * (8 - layers) + extra);
    }
    require(ue() <= 15 && ue() == (f.full_chroma ? 3u : 1u));
    if (f.full_chroma) require(!read());  // no separate colour planes
    const auto w = ue(), h = ue();
    unsigned right{}, bottom{};
    if (read()) {
      require(!ue());
      right = ue();
      require(!ue());
      bottom = ue();
    }
    const auto step = f.full_chroma ? 1u : 2u;
    require(w == f.width + step * right && h == f.height + step * bottom &&
            w <= f.width + 127 && h <= f.height + 127);
    const auto extra_bits = f.ten ? 2u : 0u;
    require(ue() == extra_bits && ue() == extra_bits);
    const unsigned poc = ue() + 4;
    require(poc <= 16);
    const unsigned ordering = read() ? layers + 1 : 1;
    codes(3 * ordering + 6);
    if (read()) require(!read());  // no custom scaling lists
    skip(2);
    if (read()) {
      skip(8);
      codes(2);
      skip(1);
    }
    references();
    if (read()) {
      const auto count = ue();
      require(count <= 32);
      skip(count * (poc + 1));
    }
    skip(2);
    require(read());  // VUI
    if (read() && read(8) == 255) skip(32);
    if (read()) skip(1);
    require(read());  // video signal type
    skip(3);
    require(!read() && read());  // limited range, colour description present
    require(read(8) == (f.pq ? 9u : f.p3 ? 12u : 1u) &&
            read(8) == (f.pq ? 16u : 13u) && read(8) == (f.pq ? 9u : 1u));
    if (f.full_chroma || !read()) return false;  // 420 default location is left.
    const auto top = ue(), bottom_location = ue();
    require(top <= 1 && top == bottom_location);
    return top == 1;
  }
};

inline std::optional<bool> validate_access_unit(std::span<const std::uint8_t> bytes, const Format& f,
                                 bool first, bool key) {
  require(!bytes.empty() && bytes.size() <= 32 * 1024 * 1024);
  const auto start = [bytes](size_t at) {
    for (; at + 2 < bytes.size(); ++at)
      if (!bytes[at] && !bytes[at + 1] && bytes[at + 2] == 1) return at;
    return bytes.size();
  };
  auto i = start(0);
  require(i <= 1 && (i == 0 || bytes[0] == 0));
  bool vps{}, sps{}, pps{};
  std::optional<bool> centered;
  int picture = -1;
  unsigned count{};
  while (i < bytes.size()) {
    const auto end = start(i + 3);
    require(++count <= 1024 && end > i + 5 && !(bytes[i + 3] & 0x81) &&
            !(bytes[i + 4] & 0xf8) && (bytes[i + 4] & 7));
    const int type = bytes[i + 3] >> 1;
    if (type < 32) {
      const bool first_slice = (bytes[i + 5] & 0x80) != 0;
      require(type <= 9 || (type >= 16 && type <= 21));
      require(picture < 0 ? first_slice : !first_slice && picture == type);
      picture = type;
    } else if (type >= 32 && type <= 34) {
      require(picture < 0 && end - i - 5 <= 65535);
      if (type == 32) vps = true;
      if (type == 33) {
        const bool location = Sequence(bytes.subspan(i + 5, end - i - 5)).check(f);
        require(!centered || *centered == location);
        centered = location;
        sps = true;
      }
      if (type == 34) pps = true;
    }
    i = end;
  }
  const bool idr = picture == 19 || picture == 20;
  require(picture >= 0 && key == idr && (!first || idr) && (!idr || (vps && sps && pps)));
  return centered;
}

}  // namespace hdrshot::windows_cast::video_detail

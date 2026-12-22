#pragma once
#include "core/geometry.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace hdrshot {
// All geometry is display-local physical source pixels. The destination is in
// the same coordinates, so the native surface needs no second image allocation.
struct MagnifierPreview {
  bool visible{};
  PixelPoint center{};
  PixelRect viewport{};
  int zoom{8};
  std::uint64_t revision{};
  friend bool operator==(const MagnifierPreview &,
                         const MagnifierPreview &) = default;
};
inline bool valid_magnifier_preview(const MagnifierPreview &m, PixelSize size) {
  if (!m.visible)
    return true;
  return (m.zoom == 4 || m.zoom == 8 || m.zoom == 12 || m.zoom == 16) &&
         m.viewport.x >= 0 && m.viewport.y >= 0 && !m.viewport.empty() &&
         std::int64_t(m.viewport.x) + m.viewport.width <= size.width &&
         std::int64_t(m.viewport.y) + m.viewport.height <= size.height &&
         m.viewport.width % m.zoom == 0 && m.viewport.height % m.zoom == 0 &&
         (m.viewport.width / m.zoom) % 2 == 1 &&
         (m.viewport.height / m.zoom) % 2 == 1 && m.center.x >= 0 &&
         m.center.y >= 0 && m.center.x < size.width && m.center.y < size.height;
}
struct MagnifierSourceHit {
  PixelPoint point{}; // Clamped for callers that deliberately sample an edge.
  bool inside{};
};

inline MagnifierSourceHit magnifier_source_hit(double x, double y, double scale,
                                               PixelSize size) {
  // A physical integer can return just below its boundary after division
  // by DPR and addition/subtraction of the desktop origin. Only repair this
  // numerical noise, in physical pixels. Real subpixel input still floors.
  const auto index = [scale](double logical) {
    const double px = logical * scale;
    const double upper = std::ceil(px);
    return px >= 0 && upper - px <= 1e-9 ? upper : std::floor(px);
  };
  const double column = index(x), row = index(y);
  if (!(scale > 0) || !std::isfinite(column) || !std::isfinite(row) ||
      size.width <= 0 || size.height <= 0)
    return {};
  return {{int(std::clamp(column, 0., double(size.width - 1))),
           int(std::clamp(row, 0., double(size.height - 1)))},
          column >= 0 && column < size.width && row >= 0 && row < size.height};
}
inline PixelPoint magnifier_source_point(double x, double y, double scale,
                                         PixelSize size) {
  return magnifier_source_hit(x, y, scale, size).point;
}
inline int magnifier_odd_pixels(int width, int zoom) {
  return std::max(1, ((width / zoom - 1) / 2) * 2 + 1);
}
inline PixelPoint magnifier_texel(const MagnifierPreview &m,
                                  PixelPoint destination) {
  return {m.center.x + (destination.x - m.viewport.x) / m.zoom -
              m.viewport.width / m.zoom / 2,
          m.center.y + (destination.y - m.viewport.y) / m.zoom -
              m.viewport.height / m.zoom / 2};
}
} // namespace hdrshot

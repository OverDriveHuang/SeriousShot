#pragma once

#include <QElapsedTimer>
#include <algorithm>
#include <cmath>
#include <optional>

namespace hdrshot {

// All distances are logical pixels relative to the centered image. Keep at
// least half the shorter span visible at rest, and some below the toolbar.
struct PinnedPanRange {
  double low, high, extra_low, extra_high;

  static PinnedPanRange for_view(double viewport, double image, double inset = 0.) {
    const double half = std::max(viewport, image) / 2.;
    const double reach = (viewport + image) / 2.;
    const double visible = std::min({8., image / 2., (viewport - inset) / 2.});
    const double low = std::max(-half, inset + visible - reach);
    const double extra = std::min(64., std::min(viewport, image) / 4.);
    return {low, half, std::min(extra, (reach + low - inset) / 2.), extra};
  }

  double nearest(double position) const { return std::clamp(position, low, high); }
};

// Each axis returns independently so the other can continue to coast.
struct PinnedPanAxis {
  std::optional<double> edge;
  QElapsedTimer elapsed;
  double start{};
  bool stopped{};

  bool returning() const { return elapsed.isValid(); }
  bool needs_return() const { return edge && !returning(); }

  double move(double position, double delta, PinnedPanRange range, bool momentum) {
    if (delta == 0. || (momentum && stopped)) return 0.;
    elapsed.invalidate();
    const double next = position + delta;
    const double limit = range.nearest(next);
    if (next == limit) {
      edge.reset();
      return delta;
    }
    edge = limit;
    const double direction = next > limit ? 1. : -1.;
    const double cap = direction > 0. ? range.extra_high : range.extra_low;
    const double before = std::max(0., direction * (position - limit));
    const double after = direction * (next - limit);
    // Compress only additional outward travel, without storing any hidden
    // distance to wind back through when the fingers reverse direction.
    const double stretch = after > before && before < cap
        ? cap - (cap - before) * std::exp(-(after - before) / cap)
        : std::min(after, cap);
    return (limit + direction * stretch) - position;
  }

  double release(double position, bool immediate) {
    if (!needs_return()) return 0.;
    stopped = true;
    start = position;
    if (!immediate) {
      elapsed.start();
      return 0.;
    }
    return finish(position);
  }

  double advance(double position) {
    if (!returning()) return 0.;
    constexpr qint64 duration_ms = 200;
    const auto ms = elapsed.elapsed();
    if (ms >= duration_ms) return finish(position);
    const double left = 1. - double(ms) / duration_ms;
    return (*edge + (start - *edge) * left * left * left) - position;
  }

private:
  double finish(double position) {
    const double delta = *edge - position;
    edge.reset();
    elapsed.invalidate();
    return delta;
  }
};

} // namespace hdrshot

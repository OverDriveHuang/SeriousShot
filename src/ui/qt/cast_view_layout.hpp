#pragma once

#include "ui/qt/pinned_pan_axis.hpp"

#include <QRectF>
#include <algorithm>
#include <cmath>

namespace hdrshot {

// A single GUI-produced snapshot for both output backends. Viewport and target
// use physical pixels with a top-left origin. The target is never cropped.
// Keep fractional pan in logical pixels across consecutive drags.
struct CastViewLayout {
  QSize source, viewport;
  QRectF target;
  QPointF pan;
  double dpr{1.}, pixel_scale{};
  quint64 instance{}, revision{};
  bool fitted{};

  friend bool operator==(const CastViewLayout&, const CastViewLayout&) = default;

  [[nodiscard]] bool valid() const {
    return !source.isEmpty() && !viewport.isEmpty() && !target.isEmpty() &&
           std::isfinite(dpr) && dpr > 0. && std::isfinite(pixel_scale) && pixel_scale > 0. &&
           std::isfinite(target.left()) && std::isfinite(target.top()) &&
           std::isfinite(target.right()) && std::isfinite(target.bottom());
  }

  [[nodiscard]] bool contained() const {
    // Allow roundoff from dividing and then multiplying by the source size.
    constexpr double epsilon = 1e-7;
    return valid() && target.left() >= -epsilon && target.top() >= -epsilon &&
           target.right() <= viewport.width() + epsilon && target.bottom() <= viewport.height() + epsilon;
  }

  static CastViewLayout resolve(QSize source, QSize viewport, double dpr, bool fit_mode,
                                double scale, QPointF pan, quint64 instance, quint64 revision) {
    if (source.isEmpty() || viewport.isEmpty() || !std::isfinite(dpr) || dpr <= 0.) return {};
    if (fit_mode) {
      scale = std::min(double(viewport.width()) / source.width(), double(viewport.height()) / source.height());
      pan = {};
    } else if (std::abs(scale - 1.) < 1e-6) {
      scale = 1.;  // Keep the 1:1 indicator and physical sampling in sync.
    }
    if (!std::isfinite(scale) || scale <= 0. || !std::isfinite(pan.x()) || !std::isfinite(pan.y()))
      return {};
    const auto size = extent(source, scale);
    const auto origin = [dpr, scale](double span, double image, qreal& offset) {
      offset = PinnedPanRange::for_view(span / dpr, image / dpr).nearest(offset);
      const double x = (span - image) * .5 + offset * dpr;
      // Snap actual pixels, and give even an extremely thin thumbnail a
      // fragment centre. Do not feed this rounding back into accumulated pan.
      // Fractional DPR can leave a nominal half-pixel tie a few ulps below
      // the midpoint after the inverse anchor transform.
      if (image == 1. || scale == 1.) {
        const double snapped = std::floor(x + .5 + 1e-9);
        return image == 1. ? std::clamp(snapped, 0., span - 1.) : snapped;
      }
      return x;
    };
    const auto x = origin(viewport.width(), size.width(), pan.rx());
    const auto y = origin(viewport.height(), size.height(), pan.ry());
    return {source, viewport, QRectF(QPointF(x, y), size), pan, dpr, scale, instance, revision, fit_mode};
  }

  static CastViewLayout fit(QSize source, QSize viewport) {
    return resolve(source, viewport, 1., true, 1., {}, 0, 0);
  }

  [[nodiscard]] bool matches(QSize pixels) const {
    return valid() && !pixels.isEmpty() && std::abs(viewport.width() - pixels.width()) <= 1 &&
           std::abs(viewport.height() - pixels.height()) <= 1;
  }

  [[nodiscard]] CastViewLayout for_viewport(QSize pixels) const {
    if (!matches(pixels)) return {};
    if (pixels == viewport) return *this;
    return resolve(source, pixels, dpr, fitted, pixel_scale, pan, instance, revision);
  }

  // Invert the previous event's resolved rectangle, including its 1:1 snap.
  // The renderer can trail the event stream and is never the input reference.
  [[nodiscard]] QPointF anchored_pan(QPointF anchor, double new_pixel_scale) const {
    if (!valid() || !std::isfinite(new_pixel_scale) || new_pixel_scale <= 0.) return pan;
    if (std::abs(new_pixel_scale - 1.) < 1e-6) new_pixel_scale = 1.;
    const auto size = extent(source, new_pixel_scale);
    const auto a = anchor * dpr;
    const auto offset = a - target.topLeft();
    const QPointF origin(a.x() - offset.x() * size.width() / target.width(),
                         a.y() - offset.y() * size.height() / target.height());
    return (origin - QPointF((viewport.width() - size.width()) * .5,
                             (viewport.height() - size.height()) * .5)) / dpr;
  }

 private:
  static QSizeF extent(QSize source, double scale) {
    return {std::max(1., source.width() * scale), std::max(1., source.height() * scale)};
  }
};

}  // namespace hdrshot

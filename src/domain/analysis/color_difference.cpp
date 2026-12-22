#include "domain/analysis/color_difference.hpp"
#include "domain/analysis/math.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace hdrshot::analysis {
namespace {
constexpr double rad = std::numbers::pi / 180.0;

bool finite3(const std::array<double, 3> &v) {
  return std::all_of(v.begin(), v.end(), [](double x) { return std::isfinite(x); });
}

double hue_angle(double x, double y) {
  return x == 0.0 && y == 0.0 ? 0.0 : analysis_math_double::hue_degrees(x, y);
}

struct HueArc {
  double degrees;
  bool wrapped;
};

HueArc short_arc(double delta, const std::array<double, 3> &a,
                 const std::array<double, 3> &b) {
  // Opposite vectors can yield 180 + one ulp after atan2 and subtraction.
  // The common a* correction preserves collinearity, so test the inputs
  // directly. The CIEDE2000 mean angle needs the same branch as Δh′.
  if (a[1] * b[2] == a[2] * b[1] && a[1] * b[1] + a[2] * b[2] < 0.0)
    return {std::copysign(180.0, delta), false};
  if (std::abs(delta) > 180.0)
    return {delta - std::copysign(360.0, delta), true};
  return {delta, false};
}

std::optional<ColorDifference> checked_difference(
    double total, double lightness_or_intensity, double hue, double chroma,
    double angle, double min_radius, WorkingSpace space) {
  if (!std::isfinite(total) || !std::isfinite(lightness_or_intensity) ||
      !std::isfinite(hue) || !std::isfinite(chroma) || !std::isfinite(angle))
    return std::nullopt;
  // As for individual samples, the threshold depends only on SDR vs HDR.
  const bool angle_defined = analysis_math_double::hue_defined(
      min_radius, static_cast<unsigned>(space));
  return ColorDifference{total, lightness_or_intensity, hue, chroma,
                         angle_defined ? std::optional{angle} : std::nullopt};
}
} // namespace

std::optional<ColorDifference> color_difference_itp(
    const std::array<double, 3> &a, const std::array<double, 3> &b) {
  if (!finite3(a) || !finite3(b))
    return std::nullopt;
  constexpr double scale = 720.0;
  const double di = b[0] - a[0];
  const double dt = b[1] - a[1];
  const double dp = b[2] - a[2];
  const double total = scale * std::sqrt(di * di + dt * dt + dp * dp);
  const double r1 = std::hypot(a[1], a[2]);
  const double r2 = std::hypot(b[1], b[2]);
  const auto arc = short_arc(hue_angle(b[1], b[2]) - hue_angle(a[1], a[2]), a, b);
  const double hue = 2.0 * scale * std::sqrt(r1 * r2) *
                     std::sin(arc.degrees * rad * .5);
  return checked_difference(total, scale * di, hue, scale * (r2 - r1),
                            arc.degrees, std::min(r1, r2),
                            WorkingSpace::display_p3_pq);
}

std::optional<ColorDifference> color_difference_2000(
    const std::array<double, 3> &a, const std::array<double, 3> &b) {
  if (!finite3(a) || !finite3(b))
    return std::nullopt;
  // Sharma, Wu and Dalal, "The CIEDE2000 Color-Difference Formula:
  // Implementation Notes, Supplementary Test Data, and Mathematical
  // Observations", Color Research and Application 30(1), 2005. This is the
  // standard formula, with the three parametric factors fixed to one.
  const double l1 = a[0], aa1 = a[1], bb1 = a[2];
  const double l2 = b[0], aa2 = b[1], bb2 = b[2];
  const double c1 = std::hypot(aa1, bb1);
  const double c2 = std::hypot(aa2, bb2);
  const double cbar = (c1 + c2) * .5;
  const double cbar7 = std::pow(cbar, 7.0);
  const double twentyFive7 = std::pow(25.0, 7.0);
  const double g = .5 * (1.0 - std::sqrt(cbar7 / (cbar7 + twentyFive7)));
  const double ap1 = (1.0 + g) * aa1;
  const double ap2 = (1.0 + g) * aa2;
  const double cp1 = std::hypot(ap1, bb1);
  const double cp2 = std::hypot(ap2, bb2);
  const double hp1 = hue_angle(ap1, bb1);
  const double hp2 = hue_angle(ap2, bb2);
  const double d_l = l2 - l1;
  const double d_c = cp2 - cp1;
  const bool neutral = cp1 == 0.0 || cp2 == 0.0;
  const auto arc = neutral ? HueArc{0.0, false} : short_arc(hp2 - hp1, a, b);
  const double d_hp = 2.0 * std::sqrt(cp1 * cp2) * std::sin(arc.degrees * rad * .5);
  const double lbar = (l1 + l2) * .5;
  const double cbarp = (cp1 + cp2) * .5;
  double hbarp;
  if (neutral)
    hbarp = hp1 + hp2;
  else if (!arc.wrapped)
    hbarp = (hp1 + hp2) * .5;
  else if (hp1 + hp2 < 360.0)
    hbarp = (hp1 + hp2 + 360.0) * .5;
  else
    hbarp = (hp1 + hp2 - 360.0) * .5;
  const double t = 1.0 - .17 * std::cos((hbarp - 30.0) * rad) +
                   .24 * std::cos(2.0 * hbarp * rad) +
                   .32 * std::cos((3.0 * hbarp + 6.0) * rad) -
                   .20 * std::cos((4.0 * hbarp - 63.0) * rad);
  const double dtheta = 30.0 * std::exp(-std::pow((hbarp - 275.0) / 25.0, 2.0));
  const double rc = 2.0 * std::sqrt(std::pow(cbarp, 7.0) /
                                     (std::pow(cbarp, 7.0) + twentyFive7));
  const double sl = 1.0 + .015 * std::pow(lbar - 50.0, 2.0) /
                              std::sqrt(20.0 + std::pow(lbar - 50.0, 2.0));
  const double sc = 1.0 + .045 * cbarp;
  const double sh = 1.0 + .015 * cbarp * t;
  const double rt = -std::sin(2.0 * dtheta * rad) * rc;
  const double lightness = d_l / sl;
  const double chroma = d_c / sc;
  const double hue = d_hp / sh;
  const double total = std::sqrt(lightness * lightness + chroma * chroma +
                                 hue * hue + rt * chroma * hue);
  // Angle visibility follows the single-swatch threshold on uncorrected C*ab.
  return checked_difference(total, lightness, hue, chroma, arc.degrees,
                            std::min(c1, c2), WorkingSpace::display_p3_sdr);
}

std::optional<double> delta_e_itp(const std::array<double, 3> &a,
                                  const std::array<double, 3> &b) {
  const auto diff = color_difference_itp(a, b);
  return diff ? std::optional{diff->total} : std::nullopt;
}

std::optional<double> delta_e_2000(const std::array<double, 3> &a,
                                   const std::array<double, 3> &b) {
  const auto diff = color_difference_2000(a, b);
  return diff ? std::optional{diff->total} : std::nullopt;
}
} // namespace hdrshot::analysis

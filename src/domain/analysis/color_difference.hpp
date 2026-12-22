#pragma once

#include <array>
#include <optional>

namespace hdrshot::analysis {

// Lengths use the scale of total. The three components are signed (b minus
// a). Near the neutral axis only the angle is omitted, never the hue term.
struct ColorDifference {
  double total{};
  double lightness_or_intensity{};
  double hue{};
  double chroma{};
  std::optional<double> hue_degrees;
};

// The project stores HDR ITP as [I, T, P], where T is already Ct/2 and I is
// the normalized PQ intensity component. The BT.2124 scaling is intentionally
// kept here, at the shared domain boundary, rather than in a UI formatter.
std::optional<ColorDifference> color_difference_itp(
    const std::array<double, 3> &a, const std::array<double, 3> &b);
std::optional<double> delta_e_itp(const std::array<double, 3> &a,
                                  const std::array<double, 3> &b);

// CIEDE2000 on D65 Lab (kL=kC=kH=1), with no chromatic adaptation or implicit
// rescaling. Components include the weights, hue_degrees is corrected Δh′,
// and total includes the rotation term. Both metrics return nullopt for
// non-finite input or non-finite arithmetic.
std::optional<ColorDifference> color_difference_2000(
    const std::array<double, 3> &a, const std::array<double, 3> &b);
std::optional<double> delta_e_2000(const std::array<double, 3> &a,
                                   const std::array<double, 3> &b);

} // namespace hdrshot::analysis

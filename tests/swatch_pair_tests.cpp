#include "domain/analysis/color_difference.hpp"
#include "domain/analysis/swatch_pairs.hpp"
#include "test_support.hpp"

#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <numbers>

namespace {
using namespace hdrshot::analysis;

void difference_contracts() {
  HDRSHOT_CHECK_NEAR(*delta_e_itp({0, 0, 0}, {1, 0, 0}), 720, 1e-12);
  HDRSHOT_CHECK_NEAR(*delta_e_itp({0, 0, 0}, {0, -1, 0}), 720, 1e-12);
  HDRSHOT_CHECK_NEAR(*delta_e_itp({0, 0, 0}, {0, 0, -1}), 720, 1e-12);
  HDRSHOT_CHECK_NEAR(*delta_e_2000({50, 2.6772, -79.7751},
                                  {50, 0, -82.7485}),
                    2.0425, 5.1e-5);
  HDRSHOT_CHECK_NEAR(*delta_e_2000({50, 3.1571, -77.2803},
                                  {50, 0, -82.7485}),
                    2.8615, 5.1e-5);
  HDRSHOT_CHECK(!delta_e_itp({NAN, 0, 0}, {0, 0, 0}));
  HDRSHOT_CHECK(!delta_e_itp({0, INFINITY, 0}, {0, 0, 0}));
  HDRSHOT_CHECK(!delta_e_2000({50, -INFINITY, 0}, {0, 0, 0}));
  HDRSHOT_CHECK(!delta_e_2000({50, 0, 0}, {50, 0, NAN}));
  HDRSHOT_CHECK(!color_difference_itp({NAN, 0, 0}, {0, 0, 0}));
  HDRSHOT_CHECK(!color_difference_2000({50, 0, 0}, {50, 0, INFINITY}));
  const double maximum = std::numeric_limits<double>::max();
  HDRSHOT_CHECK(!color_difference_itp({0, maximum, 0}, {0, -maximum, 0}));
  HDRSHOT_CHECK(!color_difference_2000({50, maximum, 0}, {50, 1, 0}));
}

using Coordinates = std::array<double, 3>;

Coordinates polar(double first, double radius, double degrees) {
  const double angle = degrees * std::numbers::pi / 180.0;
  return {first, radius * std::cos(angle), radius * std::sin(angle)};
}

void check_both_directions(auto metric, const Coordinates &a,
                           const Coordinates &b, const ColorDifference &expected) {
  for (double sign : {1.0, -1.0}) {
    const auto diff = sign > 0 ? metric(a, b) : metric(b, a);
    HDRSHOT_CHECK(diff.has_value());
    HDRSHOT_CHECK(diff->total >= 0.0);
    auto check = [](double actual, double reference) {
      HDRSHOT_CHECK(std::isfinite(actual));
      HDRSHOT_CHECK_NEAR(actual, reference, 1e-9);
    };
    check(diff->total, expected.total);
    check(diff->lightness_or_intensity, sign * expected.lightness_or_intensity);
    check(diff->hue, sign * expected.hue);
    check(diff->chroma, sign * expected.chroma);
    HDRSHOT_CHECK(diff->hue_degrees.has_value() == expected.hue_degrees.has_value());
    if (expected.hue_degrees)
      check(*diff->hue_degrees, sign * *expected.hue_degrees);
  }
}

void signed_itp_components() {
  // T already equals Ct/2. A radial shift changes chroma only, while the
  // chord between orthogonal vectors of equal radius changes hue only.
  const Coordinates a{.5, .005, 0};
  check_both_directions(color_difference_itp, a, {.5, .006, 0},
                        {.72, 0, 0, .72, 0});
  const double chord = 3.6 * std::sqrt(2.0);
  check_both_directions(color_difference_itp, a, {.5, 0, .005},
                        {chord, 0, chord, 0, 90});
  // Independent references from the Cartesian distance and Blue Book 8.4(d)
  // (subtract squared radius change from squared planar distance).
  check_both_directions(color_difference_itp, a, polar(.501, .006, 40),
                        {2.883358049433, .72, 2.697582925737, .72, 40});
  check_both_directions(color_difference_itp, polar(.5, .005, 350),
                        polar(.5, .005, 10),
                        {1.250266879202, 0, 1.250266879202, 0, 20});
  check_both_directions(color_difference_itp, a, {.5, -.005, 0},
                        {7.2, 0, 7.2, 0, 180});
}

void weighted_lab_components() {
  // Independent polar references use arg(z2 / z1) for Δh′ and the corrected
  // Cartesian distance minus radial change in quadrature for |ΔH′|.
  check_both_directions(color_difference_2000, polar(50, 15, 30),
                        polar(50, 15, 40),
                        {2.348143431652, 0, 2.292157907717, -.509695695195,
                         8.462605123871});
  check_both_directions(color_difference_2000, polar(50, 40, 358),
                        polar(50, 44, 2),
                        {2.113010814903, 0, 1.593913983292, 1.387174436675,
                         3.974227560277});
  // Sharma pair 1: the rotation term adds 1.58584507247 to squared ΔE00.
  // Changing only L2 in the second case additionally exercises S_L != 1.
  const Coordinates a{50, 2.6772, -79.7751};
  check_both_directions(color_difference_2000, a, {50, 0, -82.7485},
                        {2.042459680157, 0, -1.480032940248, .628728055979,
                         -1.922212382691});
  check_both_directions(color_difference_2000, a, {70, 0, -82.7485},
                        {17.709397375592, 17.591222636916, -1.480032940248,
                         .628728055979, -1.922212382691});
  check_both_directions(color_difference_2000, {50, .1, 0}, {50, 0, .1},
                        {.179988864757, 0, .172985204336, -.049720322981,
                         std::nullopt});
  // At precisely 180°, mean h′ = 236.235343°. Taking the other half turn
  // gives 56.235343° and an incorrect total of 38.342122.
  check_both_directions(color_difference_2000, {50, -15, 13}, {50, 15, -13},
                        {30.167900048059, 0, 30.167900048059, 0, 180});
}

void angle_boundaries() {
  for (auto metric : {color_difference_itp, color_difference_2000}) {
    const double limit = metric == color_difference_itp ? 1.0 / 720.0 : 1.0;
    const Coordinates b{.5, 0, 2 * limit};
    const Coordinates edge{.5, limit, 0};
    // Even for Lab where the corrected C′ is above the threshold, the raw
    // radius controls the angle, and only a true neutral zeroes the hue term.
    for (const auto &diff : {metric(edge, b).value(), metric(b, edge).value()}) {
      HDRSHOT_CHECK(!diff.hue_degrees);
      HDRSHOT_CHECK(std::abs(diff.hue) > 0);
    }
    const auto above = metric({.5, std::nextafter(limit, 2.0), 0}, b).value();
    HDRSHOT_CHECK_NEAR(above.hue_degrees.value(), 90, 1e-12);
    const auto neutral = metric({.5, 0, 0}, b).value();
    HDRSHOT_CHECK(!neutral.hue_degrees && neutral.hue == 0);
    HDRSHOT_CHECK(neutral.chroma > 0);
    HDRSHOT_CHECK_NEAR(neutral.total, neutral.chroma, 1e-12);

    // The half turn keeps the sign of the raw angle difference, even off
    // the axes. Just beyond it the shorter route changes direction.
    const Coordinates a{.5, -2, 1}, opposite{.5, 2, -1};
    const auto forward = metric(a, opposite).value();
    const auto reverse = metric(opposite, a).value();
    HDRSHOT_CHECK(forward.hue_degrees == 180 && forward.hue > 0);
    HDRSHOT_CHECK(reverse.hue_degrees == -180 && reverse.hue < 0);
    HDRSHOT_CHECK_NEAR(forward.hue, -reverse.hue, 1e-12);
    const auto before = metric(a, {.5, 2, -1.000001}).value();
    HDRSHOT_CHECK(before.hue_degrees.value() > 0 &&
                  before.hue_degrees.value() < 180 && before.hue > 0);
    const auto beyond = metric(a, {.5, 2, -.999999}).value();
    HDRSHOT_CHECK(beyond.hue_degrees.value() > -180 &&
                  beyond.hue_degrees.value() < 0 && beyond.hue < 0);
  }
}

void sharma_supplementary_vectors() {
  // G. Sharma, W. Wu, E. N. Dalal, supplementary CIEDE2000 test data,
  // University of Rochester plain-text source (34 rows):
  // https://hajim.rochester.edu/ece/sites/gsharma/ciede2000/dataNprograms/ciede2000testdata.txt
  // Published ΔE values are rounded to four decimals.
  constexpr double v[][7] = {
      {50,2.6772,-79.7751,50,0,-82.7485,2.0425},
      {50,3.1571,-77.2803,50,0,-82.7485,2.8615},
      {50,2.8361,-74.02,50,0,-82.7485,3.4412},
      {50,-1.3802,-84.2814,50,0,-82.7485,1.0},
      {50,-1.1848,-84.8006,50,0,-82.7485,1.0},
      {50,-0.9009,-85.5211,50,0,-82.7485,1.0},
      {50,0,0,50,-1,2,2.3669},
      {50,-1,2,50,0,0,2.3669},
      {50,2.49,-0.001,50,-2.49,0.0009,7.1792},
      {50,2.49,-0.001,50,-2.49,0.001,7.1792},
      {50,2.49,-0.001,50,-2.49,0.0011,7.2195},
      {50,2.49,-0.001,50,-2.49,0.0012,7.2195},
      {50,-0.001,2.49,50,0.0009,-2.49,4.8045},
      {50,-0.001,2.49,50,0.001,-2.49,4.8045},
      {50,-0.001,2.49,50,0.0011,-2.49,4.7461},
      {50,2.5,0,50,0,-2.5,4.3065},
      {50,2.5,0,73,25,-18,27.1492},
      {50,2.5,0,61,-5,29,22.8977},
      {50,2.5,0,56,-27,-3,31.903},
      {50,2.5,0,58,24,15,19.4535},
      {50,2.5,0,50,3.1736,0.5854,1.0},
      {50,2.5,0,50,3.2972,0,1.0},
      {50,2.5,0,50,1.8634,0.5757,1.0},
      {50,2.5,0,50,3.2592,0.335,1.0},
      {60.2574,-34.0099,36.2677,60.4626,-34.1751,39.4387,1.2644},
      {63.0109,-31.0961,-5.8663,62.8187,-29.7946,-4.0864,1.263},
      {61.2901,3.7196,-5.3901,61.4292,2.248,-4.962,1.8731},
      {35.0831,-44.1164,3.7933,35.0232,-40.0716,1.5901,1.8645},
      {22.7233,20.0904,-46.694,23.0331,14.973,-42.5619,2.0373},
      {36.4612,47.858,18.3852,36.2715,50.5065,21.2231,1.4146},
      {90.8027,-2.0831,1.441,91.1528,-1.6435,0.0447,1.4441},
      {90.9257,-0.5406,-0.9208,88.6381,-0.8985,-0.7239,1.5381},
      {6.7747,-0.2908,-2.4247,5.8714,-0.0985,-2.2286,0.6377},
      {2.0776,0.0795,-1.135,0.9033,-0.0636,-0.5514,0.9082},
  };
  static_assert(std::size(v) == 34);
  for (const auto &row : v) {
    const std::array<double, 3> a{row[0], row[1], row[2]};
    const std::array<double, 3> b{row[3], row[4], row[5]};
    HDRSHOT_CHECK_NEAR(*delta_e_2000(a, b), row[6], 5.1e-5);
    HDRSHOT_CHECK_NEAR(*delta_e_2000(b, a), row[6], 5.1e-5);
  }
}

void pair_lifecycle_and_deduplication() {
  std::vector<SampleRequest> samples{{1, 2, 3, 1, false},
                                     {2, 4, 5, 3, false},
                                     {3, 6, 7, 5, false}};
  SwatchPairModel model;
  HDRSHOT_CHECK(model.add_pair(1, 2, samples) == PairAddResult::added);
  HDRSHOT_CHECK(model.add_pair(2, 1, samples) == PairAddResult::already_exists);
  HDRSHOT_CHECK(model.add_pair(1, 1, samples) == PairAddResult::invalid);
  HDRSHOT_CHECK(model.add_pair(1, 0, samples) == PairAddResult::invalid);
  HDRSHOT_CHECK(model.add_pair(1, 9, samples) == PairAddResult::invalid);
  HDRSHOT_CHECK(model.add_pair(1, 3, samples) == PairAddResult::added);
  HDRSHOT_CHECK(model.add_pair(2, 3, samples) == PairAddResult::added);
  HDRSHOT_CHECK(model.pairs().size() == 3);
  HDRSHOT_CHECK(model.remove_pair(2, 1));
  HDRSHOT_CHECK(model.pairs().size() == 2);
  HDRSHOT_CHECK(!model.remove_pair(2, 1));
  model.remove_swatch(3);
  HDRSHOT_CHECK(model.pairs().empty());
}

void pair_snapshot_identity_and_states() {
  Request request;
  request.settings.working_space = WorkingSpace::display_p3_pq;
  request.samples = {{1, 2, 3, 1, false}, {2, 4, 5, 1, false}};
  SwatchPairModel model;
  HDRSHOT_CHECK(model.add_pair(1, 2, request.samples) == PairAddResult::added);
  HDRSHOT_CHECK(model.evaluate(request, {}).front().state == PairState::pending);
  auto result = std::make_shared<ResultData>();
  result->settings = request.settings;
  for (const auto &sample : request.samples) {
    SampleResult value;
    value.request = sample;
    value.mean.valid_count = 4;
    value.mean.perceptual = sample.id == 1 ? std::array<double, 3>{.5, .1, -.2}
                                          : std::array<double, 3>{.6, .1, -.2};
    value.mean.display_rgb = {0.2f, 0.3f, 0.4f};
    result->samples.push_back(value);
  }
  auto ready = model.evaluate(request, result);
  HDRSHOT_CHECK(ready.front().state == PairState::ready);
  HDRSHOT_CHECK(ready.front().value && *ready.front().value > 0);
  HDRSHOT_CHECK(ready.front().metric == PairMetric::itp);
  HDRSHOT_CHECK_NEAR(ready.front().components.value().lightness_or_intensity,
                    72, 1e-12);
  HDRSHOT_CHECK(ready.front().components->total == *ready.front().value);
  const auto check_empty = [&](PairState expected) {
    const auto evaluation = model.evaluate(request, result).front();
    HDRSHOT_CHECK(evaluation.state == expected);
    HDRSHOT_CHECK(!evaluation.value && !evaluation.components);
    HDRSHOT_CHECK(!evaluation.source_color && !evaluation.target_color);
  };
  result->settings.working_space = WorkingSpace::display_p3_sdr;
  HDRSHOT_CHECK(model.evaluate(request, result).front().state == PairState::pending);
  check_empty(PairState::pending);
  result->settings = request.settings;
  result->samples.front().mean.valid_count = 0;
  HDRSHOT_CHECK(model.evaluate(request, result).front().state == PairState::unavailable);
  result->samples.front().mean.valid_count = 4;
  result->samples.front().request.x += 1;
  HDRSHOT_CHECK(model.evaluate(request, result).front().state == PairState::pending);
  check_empty(PairState::pending);
  result->samples.front().request = request.samples.front();
  auto &target = result->samples.back();
  target.request.y += 1;
  check_empty(PairState::pending);
  target.request = request.samples.back();
  target.request.side = 3;
  check_empty(PairState::pending);
  target.request = request.samples.back();
  target.request.respect_mask = true;
  check_empty(PairState::pending);
  target.request = request.samples.back();
  target.mean.display_rgb[1] = std::numeric_limits<float>::infinity();
  check_empty(PairState::unavailable);
  target.mean.display_rgb[1] = .3f;
  target.mean.perceptual[2] = std::numeric_limits<double>::max();
  check_empty(PairState::unavailable);
  target.mean.perceptual[2] = -.2;
  result->samples.front().mean.perceptual[0] =
      std::numeric_limits<double>::quiet_NaN();
  HDRSHOT_CHECK(model.evaluate(request, result).front().state == PairState::unavailable);
  check_empty(PairState::unavailable);
}

void first_pair_direction() {
  Request request;
  request.settings.working_space = WorkingSpace::display_p3_sdr;
  request.samples = {{1, 0, 0, 1, false}, {2, 1, 0, 1, false}};
  auto result = std::make_shared<ResultData>();
  result->settings = request.settings;
  for (const auto &sample : request.samples) {
    SampleResult value;
    value.request = sample;
    value.mean.valid_count = 1;
    value.mean.perceptual = sample.id == 1 ? polar(50, 15, 40) : polar(50, 15, 30);
    value.mean.display_rgb[0] = sample.id == 1 ? .1f : .2f;
    result->samples.push_back(value);
  }
  SwatchPairModel model;
  HDRSHOT_CHECK(model.add_pair(2, 1, request.samples) == PairAddResult::added);
  HDRSHOT_CHECK(model.add_pair(1, 2, request.samples) == PairAddResult::already_exists);
  const auto forward = model.evaluate(request, result).front();
  HDRSHOT_CHECK(forward.pair.source_id == 2 && forward.pair.target_id == 1);
  HDRSHOT_CHECK(forward.state == PairState::ready &&
                forward.metric == PairMetric::lab_d65);
  HDRSHOT_CHECK(forward.source_color.value()[0] == .2f &&
                forward.target_color.value()[0] == .1f);
  HDRSHOT_CHECK_NEAR(forward.value.value(), 2.348143431652, 1e-9);
  HDRSHOT_CHECK(forward.components.value().total == *forward.value);
  HDRSHOT_CHECK_NEAR(forward.components->hue, 2.292157907717, 1e-9);
  HDRSHOT_CHECK(model.remove_pair(1, 2));
  HDRSHOT_CHECK(model.add_pair(1, 2, request.samples) == PairAddResult::added);
  const auto reverse = model.evaluate(request, result).front();
  HDRSHOT_CHECK(reverse.value == forward.value);
  HDRSHOT_CHECK_NEAR(reverse.components.value().hue, -forward.components->hue, 1e-9);
  HDRSHOT_CHECK_NEAR(reverse.components->hue_degrees.value(), -8.462605123871, 1e-9);
  HDRSHOT_CHECK_NEAR(reverse.components->chroma, .509695695195, 1e-9);
}
} // namespace

int main() {
  return hdrshot::test::run({
      {"shared difference contracts", difference_contracts},
      {"signed ITP distances and short arc", signed_itp_components},
      {"weighted CIEDE2000 components and rotation", weighted_lab_components},
      {"neutral and half-turn angle boundaries", angle_boundaries},
      {"Sharma supplementary 34-vector CIEDE2000 data", sharma_supplementary_vectors},
      {"pair lifecycle and unordered deduplication", pair_lifecycle_and_deduplication},
      {"snapshot identity and pending/unavailable states", pair_snapshot_identity_and_states},
      {"first pair direction and reversed re-pairing", first_pair_direction},
  });
}

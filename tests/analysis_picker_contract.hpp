#pragma once

#include "domain/analysis/engine.hpp"
#include "domain/analysis/swatch_pairs.hpp"
#include "platform/cpu/cpu_analysis_port.hpp"
#include "ports/analysis_port.hpp"
#include "test_support.hpp"

namespace hdrshot::test {

inline LinearSourceRef picker_cpu_source(PixelSize size, const analysis::FloatImage &data) {
  auto source = make_cpu_analysis_source(size, data);
  HDRSHOT_CHECK(source.has_value());
  return source.value();
}

// Identical input, sequence and oracles for the CPU, Metal and D3D.
// Metal uses its own texture-backed source.
inline void check_moving_picker(AnalysisPort &port,
                                decltype(&picker_cpu_source) make_source = picker_cpu_source) {
  using namespace analysis;
  const Rgb a{.5, .125, .0625}, b{.125, .5, .25}, c{.0625, .25, .625};
  FloatImage pixels;
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 8; ++x) {
      const auto &rgb = y >= 4 ? c : x < 4 ? a : b;
      pixels.push_back({float(rgb[0]), float(rgb[1]), float(rgb[2]), 1.f});
    }
  const Input input{make_source(PixelSize{8, 8}, pixels), 1, true};
  Request request;
  request.scopes.wave_width = request.scopes.wave_height = 32;
  request.scopes.vector_width = request.scopes.vector_height = 32;
  request.scopes.histogram_bins = 128;
  request.mask = {true, MaskShape::rectangle, {2, 0, 4, 4}};
  request.samples = {{1, 0, 0, 1, false}, {2, 2, 1, 3, false}, {0, 2, 1, 3, true}};
  SwatchPairModel pairs;
  HDRSHOT_CHECK(pairs.add_pair(1, 2, request.samples) == PairAddResult::added);
  const auto run = [&] {
    ++request.revision;
    auto result = port.analyze(input, request);
    HDRSHOT_CHECK(result.has_value());
    const auto &snapshot = *result.value();
    HDRSHOT_CHECK(snapshot.samples.size() == 3 && snapshot.settings == request.settings);
    for (std::size_t i = 0; i < request.samples.size(); ++i) {
      const auto &actual = snapshot.samples[i].request;
      const auto &wanted = request.samples[i];
      HDRSHOT_CHECK(actual.id == wanted.id && actual.x == wanted.x && actual.y == wanted.y &&
                    actual.side == wanted.side && actual.respect_mask == wanted.respect_mask);
    }
    HDRSHOT_CHECK(snapshot.samples[0].mean.source_rgb_edr == a);
    HDRSHOT_CHECK(snapshot.mask_mean.valid_count == 16);
    // Eight pixels of each upper color. Encoding before averaging gives a
    // different result. Neither the lower color nor the hover affects this.
    const Rgb mean{.3125, .3125, .15625};
    const auto expected = make_readout(mean, mean, 16, 0, request.settings);
    for (std::size_t i = 0; i < 3; ++i) {
      HDRSHOT_CHECK(std::isfinite(snapshot.mask_mean.source_rgb_edr[i]));
      HDRSHOT_CHECK_NEAR(snapshot.mask_mean.source_rgb_edr[i], mean[i], 1e-6);
      HDRSHOT_CHECK(std::isfinite(snapshot.mask_mean.signal_rgb[i]));
      HDRSHOT_CHECK_NEAR(snapshot.mask_mean.signal_rgb[i], expected.signal_rgb[i], 1e-5);
    }
    return result.value();
  };
  const auto start = run();
  HDRSHOT_CHECK(start->samples[1].mean.source_rgb_edr == a);
  HDRSHOT_CHECK(start->samples[1].mean.valid_count == 9);
  HDRSHOT_CHECK(start->samples[2].mean.valid_count == 6);
  const SwatchPair pair{1, 2};
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, start).value == 0.);

  request.samples[1].x = request.samples[2].x = 5;
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, start).state == PairState::pending);
  const auto right = run();
  HDRSHOT_CHECK(right->samples[1].mean.source_rgb_edr == b);
  HDRSHOT_CHECK(right->samples[1].mean.valid_count == 9);
  HDRSHOT_CHECK(right->samples[2].mean.valid_count == 6);
  const auto difference = pairs.evaluate_pair(pair, request, right);
  HDRSHOT_CHECK(difference.components && difference.components->total > 0.);
  HDRSHOT_CHECK(right->histograms[0].counts.shares_storage_with(start->histograms[0].counts));

  request.samples[1].y = request.samples[2].y = 5;
  const auto below = run();
  HDRSHOT_CHECK(below->samples[1].mean.source_rgb_edr == c);
  HDRSHOT_CHECK(below->samples[2].mean.valid_count == 0);
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, below).state == PairState::ready);
  request.samples[1] = {2, 0, 0, 3, false};
  const auto edge = run();
  HDRSHOT_CHECK(edge->samples[1].mean.valid_count == 4);
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, edge).value == 0.);

  request.settings = {WorkingSpace::display_p3_sdr, 100., 0.};
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, edge).state == PairState::pending);
  const auto sdr = run();
  HDRSHOT_CHECK(std::isfinite(sdr->samples[1].mean.work_rgb_nits[0]));
  HDRSHOT_CHECK_NEAR(sdr->samples[1].mean.work_rgb_nits[0], 50., 1e-5);
  HDRSHOT_CHECK(pairs.evaluate_pair(pair, request, sdr).metric == PairMetric::lab_d65);
}

} // namespace hdrshot::test

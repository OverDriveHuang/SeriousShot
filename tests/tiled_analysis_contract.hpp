#pragma once

#include "platform/cpu/cpu_analysis_port.hpp"
#include "test_support.hpp"
#include <functional>

namespace hdrshot::test {

inline SelectionRoiView tiled_test_roi(const LinearSourceRef &source) {
  SelectionRoiView roi;
  roi.size_px = source->size_px();
  roi.source_rect_px = {0, 0, roi.size_px.width, roi.size_px.height};
  roi.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
  roi.display_dynamic_range = DisplayDynamicRange::hdr;
  roi.row_stride_samples = std::size_t(roi.size_px.width) * 4;
  roi.linear_source = source;
  return roi;
}

inline AnnotationPixelPlan tiled_test_plan(PixelSize size) {
  AnnotationPixelPlan plan{0, size, {}, {}};
  for (int y = 0; y < size.height; ++y) plan.source_visible_spans.push_back({y, 0, size.width});
  return plan;
}

// A 3x3 sample straddles the single-texture boundary. Check independent
// source values, not just agreement between two users of the same sampler.
inline LinearSourceRef check_tiled_analysis(AnalysisPort &backend) {
  LinearSourceRef report;
  for (bool vertical : {false, true}) {
    const PixelSize size = vertical ? PixelSize{4, 18048} : PixelSize{18048, 4};
    const auto count = std::size_t(size.width) * std::size_t(size.height);
    analysis::FloatImage pixels(count);
    for (int y = 0; y < size.height; ++y) {
      for (int x = 0; x < size.width; ++x) {
        const float v = (vertical ? y : x) >= 16384 ? 3.f : .25f;
        pixels[std::size_t(y) * std::size_t(size.width) + std::size_t(x)] = {v, v, v, 1};
      }
    }
    auto source = make_cpu_analysis_source(size, std::move(pixels));
    HDRSHOT_CHECK(source.has_value());
    auto prepared = backend.prepare(tiled_test_roi(source.value()), tiled_test_plan(size));
    HDRSHOT_CHECK(prepared.has_value() && prepared.value()->size_px() == size);
    analysis::Input input{prepared.value(), 7, true};
    analysis::Request request;
    request.revision = 1;
    request.scopes.wave_width = 8;
    request.scopes.wave_height = 32;
    request.scopes.vector_width = request.scopes.vector_height = 32;
    request.samples = {{1, size.width - 1, size.height - 1, 1, false},
                       {0, vertical ? 1 : 16384, vertical ? 16384 : 1, 3, true}};
    auto stats = backend.analyze(input, request);
    HDRSHOT_CHECK(stats.has_value() && stats.value()->valid_count == count);
    std::uint64_t histogram_count{};
    for (const auto value : stats.value()->histograms[0].counts) histogram_count += value;
    HDRSHOT_CHECK(histogram_count == count && stats.value()->samples.size() == 2);
    const auto &samples = stats.value()->samples;
    HDRSHOT_CHECK(samples[0].mean.valid_count == 1 && samples[1].mean.valid_count == 9);
    HDRSHOT_CHECK(std::isfinite(samples[0].mean.source_rgb_edr[0]) &&
                  std::isfinite(samples[1].mean.source_rgb_edr[0]));
    HDRSHOT_CHECK_NEAR(samples[0].mean.source_rgb_edr[0], 3., 1e-6);
    HDRSHOT_CHECK_NEAR(samples[1].mean.source_rgb_edr[0], 6.25 / 3., 1e-6);
    request.samples[1] = {0, 0, 0, 1, true};
    ++request.revision;
    auto moved = backend.analyze(input, request);
    HDRSHOT_CHECK(moved.has_value() && moved.value()->samples.size() == 2);
    HDRSHOT_CHECK(moved.value()->histograms[0].counts.shares_storage_with(stats.value()->histograms[0].counts));
    HDRSHOT_CHECK_NEAR(moved.value()->samples[1].mean.source_rgb_edr[0], .25, 1e-6);
    HDRSHOT_CHECK_NEAR(moved.value()->samples[0].mean.source_rgb_edr[0], 3., 1e-6);

    analysis::ReportPlan plan;
    plan.source_rect = {0, 0, 4, 4};
    plan.source_view.target_size = plan.underlay.size = plan.overlay.size = {4, 4};
    (vertical ? plan.source_view.offset_y : plan.source_view.offset_x) = -16382;
    plan.underlay.rgba.resize(64);
    plan.overlay.rgba.resize(64);
    auto composed = backend.compose_report(input, plan);
    HDRSHOT_CHECK(composed.has_value());
    report = composed.value();
    auto actual = report->read_region({0, 0, 4, 4});
    HDRSHOT_CHECK(actual.has_value() && actual.value().size() == 64);
    for (std::size_t i = 0; i < 16; ++i) {
      const auto axis = vertical ? i / 4 : i % 4;
      HDRSHOT_CHECK(std::isfinite(actual.value()[i * 4]));
      HDRSHOT_CHECK_NEAR(actual.value()[i * 4], axis < 2 ? .25 : 3., 1e-6);
    }
  }
  return report;
}

// A virtual three-screen source makes any attempted full-frame native upload
// an explicit test failure without needing a 932 MiB fixture or three monitors.
class TiledViewportFixture final : public LinearSource {
public:
  PixelSize size_px() const override { return {18048, 3384}; }
  std::size_t byte_count() const override { return 18048ULL * 3384 * 16; }
  Result<bool, Error> wait_until_ready() const override { return Result<bool, Error>::success(true); }
  Result<LinearFloatPixels, Error> read_region(PixelRect rect) const override {
    using Out = Result<LinearFloatPixels, Error>;
    if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 ||
        rect.right() > size_px().width || rect.bottom() > size_px().height ||
        (rect.width == size_px().width && rect.height == size_px().height))
      return Out::failure(analysis::analysis_error("unexpected_viewport_readback"));
    LinearFloatPixels pixels(std::size_t(rect.width) * std::size_t(rect.height) * 4, 1.f);
    std::size_t offset{};
    for (int y = rect.y; y < rect.bottom(); ++y)
      for (int x = rect.x; x < rect.right(); ++x, offset += 4)
        pixels[offset] = pixels[offset + 1] = pixels[offset + 2] = x >= 16384 ? 3.f : .25f;
    return Out::success(std::move(pixels));
  }
};

using TiledViewportDraw = std::function<Result<LinearSourceRef, Error>(
    const analysis::Input &, const analysis::SourceView &)>;
enum class TiledMarks { native_composited, pending_native_pass };
inline void check_tiled_viewport(const TiledViewportDraw &draw,
                                 TiledMarks mark_stage = TiledMarks::native_composited) {
  const analysis::Input input{std::make_shared<TiledViewportFixture>(), 2, true};
  analysis::SourceView view;
  view.target_size = {4, 2};
  view.offset_x = -16382;
  view.offset_y = -1024;
  view.mask = {true, analysis::MaskShape::rectangle, {16384, 1024, 2, 2}};
  auto marks = std::make_shared<analysis::UiImage>();
  marks->size = view.target_size;
  marks->rgba.resize(32);
  marks->rgba[0] = marks->rgba[3] = 255;
  view.operation_overlay = marks;
  for (bool false_color : {false, true}) {
    view.false_color = false_color;
    auto output = draw(input, view);
    HDRSHOT_CHECK(output.has_value() && output.value()->size_px() == view.target_size);
    auto actual = output.value()->read_region({0, 0, 4, 2});
    HDRSHOT_CHECK(actual.has_value() && actual.value().size() == 32);
    for (std::size_t i = 0; i < 8; ++i) {
      const bool masked = i % 4 < 2;
      const float v = masked ? .25f : 3.f;
      auto expected = false_color ? analysis_math::false_color_rgb(v) : analysis_math::a3(v, v, v);
      if (masked) expected = analysis_math::scale3(expected, .25f);
      if (!i && mark_stage == TiledMarks::native_composited)
        expected = analysis_math::ui_rgb_to_linear_p3(0xff0000);
      for (std::size_t c = 0; c < 3; ++c)
        HDRSHOT_CHECK(std::isfinite(actual.value()[i * 4 + c]));
      HDRSHOT_CHECK_NEAR(actual.value()[i * 4], expected.x, 3e-5);
      HDRSHOT_CHECK_NEAR(actual.value()[i * 4 + 1], expected.y, 3e-5);
      HDRSHOT_CHECK_NEAR(actual.value()[i * 4 + 2], expected.z, 3e-5);
    }
  }
  // A zoomed pin can straddle the old texture limit at a fractional origin.
  // The target center lands halfway between source columns 16383 and 16384.
  view = {};
  view.target_size = {1, 1};
  view.offset_x = .5 - 16384;
  auto seam = draw(input, view);
  HDRSHOT_CHECK(seam.has_value());
  auto interpolated = seam.value()->read_region({0, 0, 1, 1});
  HDRSHOT_CHECK(interpolated.has_value() && interpolated.value().size() == 4);
  HDRSHOT_CHECK(std::isfinite(interpolated.value()[0]));
  HDRSHOT_CHECK_NEAR(interpolated.value()[0], 1.625, 1e-6);

  // Fit the whole source in a thumbnail. At this scale each center falls
  // strictly outside the two-column transition, so no edge rounding is needed.
  view = {};
  view.target_size = {1536, 288};
  view.scale = 1. / 11.75;
  auto fit = draw(input, view);
  HDRSHOT_CHECK(fit.has_value() && fit.value()->size_px() == view.target_size);
  auto image = fit.value()->read_region({0, 0, 1536, 288});
  HDRSHOT_CHECK(image.has_value() && image.value().size() == 1536 * 288 * 4);
  for (std::size_t i = 0; i < image.value().size(); i += 4) {
    const double column = (double((i / 4) % 1536) + .5) * 11.75;
    HDRSHOT_CHECK(std::isfinite(image.value()[i]));
    HDRSHOT_CHECK_NEAR(image.value()[i], column < 16384 ? .25 : 3., 1e-6);
  }
}
} // namespace hdrshot::test

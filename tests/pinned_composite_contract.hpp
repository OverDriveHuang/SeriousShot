#pragma once

#include "application/analysis_workflow.hpp"
#include "test_support.hpp"

#include <cmath>

namespace hdrshot::test {

// Use an SDR display beside an HDR display. Only the first pixel of the
// second display can be a highlight, and an AA edge may own that pixel.
inline ExportSnapshot pinned_desktop(int width, float sdr, float peak, bool covered) {
  auto desktop = std::make_shared<FrozenDesktop>();
  desktop->frame_id = {71};
  desktop->display_generation = 43;
  desktop->desktop_bounds_points = {0, 0, double(width), 16};
  for (bool right : {false, true}) {
    CanonicalFrameSegment segment;
    segment.display_id = right ? DisplayId{2} : DisplayId{1};
    segment.desktop_frame_points = {right ? width / 2. : 0., 0, width / 2., 16};
    segment.size_px = {width / 2, 16};
    segment.pixel_format = PixelFormat::rgba32_float;
    segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
    segment.display_dynamic_range = right ? DisplayDynamicRange::hdr : DisplayDynamicRange::sdr;
    segment.capture_frozen_sdr = !right;
    segment.rgba_float.resize(std::size_t(width / 2) * 16U * 4U);
    for (std::size_t i = 0; i < segment.rgba_float.size(); i += 4) {
      segment.rgba_float[i] = right ? (i ? .25F : peak) : sdr;
      segment.rgba_float[i + 1] = segment.rgba_float[i + 2] = .125F;
      segment.rgba_float[i + 3] = 1;
    }
    desktop->canonical_segments.push_back(std::move(segment));
  }
  ExportSnapshot snapshot;
  snapshot.operation_id = {11};
  snapshot.frozen_desktop = desktop;
  snapshot.target_display_id = {1};
  auto plan = DesktopLayout::from(*desktop).value().select({0, 0}, {double(width), 16}, 19);
  HDRSHOT_CHECK(plan.has_value());
  snapshot.selection_plan = std::make_shared<SelectionPlan>(plan.value());
  snapshot.selection = {19, plan.value().canvas()};
  snapshot.annotations.revision = 27;
  if (covered) {
    AnnotationCoverageLayer ink;
    ink.object_id = {4};
    ink.spans.push_back({0, width / 2, {128}});
    snapshot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(
        27, PixelSize{width, 16}, std::vector<AnnotationCoverageLayer>{ink},
        snapshot.selection.desktop_rect, AnnotationScale::from(1).value());
  }
  return snapshot;
}

template<class Pin>
void check_pinned_composite(Pin pin, AnalysisPort& analyzer, SourceRangeProbePort* range) {
  struct Case { float sdr, peak; bool covered, hdr; };
  for (int width : {40, 18048}) {
    for (const auto c : {Case{.5F, .5F, false, false}, Case{1.01F, .5F, false, false},
                         Case{.5F, 4.F, true, false}, Case{.5F, 4.F, false, true}}) {
      auto shot = pinned_desktop(width, c.sdr, c.peak, c.covered);
      auto direct = ExportWorkflow::prepare(shot);
      HDRSHOT_CHECK(direct && direct.value().output_encoding.transfer ==
                                  (c.hdr ? TransferFunction::pq : TransferFunction::srgb));
      HDRSHOT_CHECK(ExportWorkflow::reserve(shot, true, 1ULL << 32).has_value());
      auto reopened = [&] {
        auto pinned = pin(shot);
        HDRSHOT_CHECK(pinned.input.is_hdr == c.hdr && pinned.original.composed_hdr == c.hdr);
        pinned.original.operation_id = {12};
        auto next = AnalysisWorkflow::prepare(pinned.original, analyzer, range);
        HDRSHOT_CHECK(next.has_value());
        HDRSHOT_CHECK(next.value().input.is_hdr == c.hdr && next.value().original.composed_hdr == c.hdr);
        HDRSHOT_CHECK(next.value().input.source == pinned.input.source);
        HDRSHOT_CHECK(next.value().original.frozen_desktop == pinned.original.frozen_desktop);
        HDRSHOT_CHECK(next.value().input.revision == 12);
        if (width == 40 && c.covered) {
          // The pin entry point must also leave the compact original intact.
          auto repinned = pin(pinned.original);
          HDRSHOT_CHECK(repinned.original.frozen_desktop == pinned.original.frozen_desktop);
          HDRSHOT_CHECK(repinned.input.source == pinned.input.source && !repinned.input.is_hdr);
        }
        return std::move(next.value());
      }();
      // Only the analysis window survives. Exercise the new port after the
      // capture and original pin have both released their resources.
      shot = {};
      analysis::Request request;
      request.revision = 1;
      request.scopes.wave_width = 8;
      request.scopes.wave_height = request.scopes.vector_width = request.scopes.vector_height = 32;
      request.samples = {{1, width / 2 - 1, 0, 1, false}, {2, width / 2, 0, 1, false}};
      auto result = analyzer.analyze(reopened.input, request);
      HDRSHOT_CHECK(result && result.value()->samples.size() == 2);
      for (const auto& sample : result.value()->samples) {
        HDRSHOT_CHECK(sample.mean.valid_count == 1 && sample.mean.invalid_count == 0);
        for (double channel : sample.mean.source_rgb_edr)
          HDRSHOT_CHECK(std::isfinite(channel));
      }
      HDRSHOT_CHECK_NEAR(result.value()->samples[0].mean.source_rgb_edr[0], c.sdr, 1e-5);
      HDRSHOT_CHECK_NEAR(result.value()->samples[1].mean.source_rgb_edr[0],
                         c.covered ? c.peak * (127. / 255.) : c.peak, 1e-5);
      auto output = ExportWorkflow::prepare(reopened.original);
      HDRSHOT_CHECK(output && output.value().artifact.bytes == direct.value().artifact.bytes);
    }
  }
}

}  // namespace hdrshot::test

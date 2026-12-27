#include "application/analysis_workflow.hpp"
#include "application/desktop_composite.hpp"
#include "domain/annotation/annotation_pixel_plan_validator.hpp"
#include "domain/output/output_classifier.hpp"
#include <algorithm>

namespace hdrshot {
namespace {
Error failure(const char *reason) {
  return {ErrorCode::state_inconsistent,
          "AnalysisWorkflow",
          Retryability::never,
          {{"reason", reason}}};
}
ExportSnapshot compact_snapshot(const ExportSnapshot &original,
                                LinearSourceRef source,
                                std::vector<AnnotationOwnedSpan> owned = {},
                                bool preserve_capture_provenance = true) {
  const auto size = source->size_px();
  const PixelRect rect{0, 0, size.width, size.height};
  auto desktop = std::make_shared<FrozenDesktop>();
  desktop->frame_id = original.frozen_desktop->frame_id;
  desktop->display_generation = original.frozen_desktop->display_generation;
  desktop->desktop_bounds_points = {0, 0, static_cast<double>(size.width),
                                    static_cast<double>(size.height)};
  CanonicalFrameSegment segment;
  segment.display_id = original.target_display_id;
  if (segment.display_id.value == 0)
    segment.display_id = DisplayId{1};
  segment.desktop_frame_points = desktop->desktop_bounds_points;
  segment.point_pixel_scale = 1;
  segment.size_px = size;
  segment.pixel_format = PixelFormat::rgba32_float;
  segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear,
                      AlphaMode::opaque, 0.0};
  segment.linear_source = std::move(source);
  const auto& segments = original.frozen_desktop->canonical_segments;
  const auto provenance = std::find_if(segments.begin(), segments.end(),
      [&](const auto& candidate) {
        return candidate.display_id == original.target_display_id ||
            (original.target_display_id.value == 0 && segments.size() == 1);
      });
  // The original retains its frozen display mode. Composed reports classify their own pixels.
  if (preserve_capture_provenance && provenance != segments.end()) {
    segment.display_dynamic_range = provenance->display_dynamic_range;
    segment.capture_sdr_tolerance = provenance->capture_sdr_tolerance;
  } else {
    segment.display_dynamic_range = DisplayDynamicRange::hdr;
  }
  desktop->canonical_segments.push_back(std::move(segment));
  auto result = original;
  result.frozen_desktop = desktop;
  result.selection_plan.reset();
  result.composed_hdr.reset();
  result.memory_reservation.reset();
  result.target_display_id = desktop->canonical_segments.front().display_id;
  result.selection = {original.selection.revision, rect};
  result.annotations.objects.clear();
  result.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(
      AnnotationRenderPlan{result.annotations.revision,
                           size,
                           {},
                           rect,
                           AnnotationScale::from(1).value()});
  auto clean = std::make_shared<CleanContentSnapshot>();
  clean->source = desktop;
  clean->display_id = result.target_display_id;
  clean->content_revision = original.annotations.revision;
  clean->owned = std::move(owned);
  result.clean_content = std::move(clean);
  result.clean_document_revision = result.annotations.revision;
  return result;
}
} // namespace

Result<PreparedAnalysis, Error>
AnalysisWorkflow::prepare(const ExportSnapshot &snapshot,
                          AnalysisPort &executor,
                          SourceRangeProbePort *range_probe) try {
  if (!snapshot.frozen_desktop || snapshot.selection.desktop_rect.empty())
    return Result<PreparedAnalysis, Error>::failure(
        failure("missing_selection_source"));
  if (snapshot.composed_hdr.has_value()) {
    using Out = Result<PreparedAnalysis, Error>;
    auto source = DesktopComposite::compact_source(snapshot);
    if (!source) return Out::failure(source.error());
    auto budget = CompositeOriginalBudget::claim(snapshot);
    if (!budget) return Out::failure(budget.error());
    // A pin already owns the final pixels. Scanning them as one display
    // loses both the SDR display boundaries and AA ownership.
    auto original = budget.value().retain(source.value());
    // A previously unreserved compact source now has a charged owner.
    // Ordinary pin reopens keep the exact same frozen desktop and source.
    const bool new_owner = original.owner_before(source.value()) || source.value().owner_before(original);
    PreparedAnalysis result{{std::move(budget.value()).for_window(original),
                             snapshot.operation_id.value, *snapshot.composed_hdr},
                            new_owner ? compact_snapshot(snapshot, original, {}, false) : snapshot};
    result.original.composed_hdr = snapshot.composed_hdr;
    result.original.memory_reservation.reset();
    return Out::success(std::move(result));
  }
  if (snapshot.selection_plan) {
    using Out = Result<PreparedAnalysis, Error>;
    auto budget = CompositeOriginalBudget::claim(snapshot);
    if (!budget) return Out::failure(budget.error());
    auto composite = DesktopComposite::open(snapshot);
    if (!composite) return Out::failure(composite.error());
    CompositeStatistics statistics;
    auto source = composite.value().freeze(statistics);
    if (!source) return Out::failure(source.error());
    auto classified = OutputClassifier::classify({statistics.fit});
    if (!classified) return Out::failure(classified.error());
    const bool hdr = classified.value().output_class == OutputClass::hdr;

    // The CPU bands contain the final AA samples. The native executor only
    // uploads them or retains them for a tiled viewport; it must not blend again.
    auto compact = compact_snapshot(snapshot, source.value(), {}, false);
    auto view = FrameCropper::view(*compact.frozen_desktop, compact.selection);
    if (!view) return Out::failure(view.error());
    auto prepared = executor.prepare(view.value(), DesktopComposite::passthrough(composite.value().size()));
    if (!prepared) return Out::failure(prepared.error());
    if (!prepared.value() || prepared.value()->size_px() != composite.value().size())
      return Out::failure(failure("prepared_source_shape_mismatch"));
    PreparedAnalysis result;
    auto original = budget.value().retain(std::move(prepared.value()));
    result.input = {std::move(budget.value()).for_window(original), snapshot.operation_id.value, hdr};
    result.original = compact_snapshot(snapshot, std::move(original), {}, false);
    result.original.composed_hdr = hdr;
    return Out::success(std::move(result));
  }
  auto view =
      snapshot.target_display_id.value == 0
          ? FrameCropper::view(*snapshot.frozen_desktop, snapshot.selection)
          : FrameCropper::view_display(*snapshot.frozen_desktop,
                                       snapshot.target_display_id,
                                       snapshot.selection);
  if (!view)
    return Result<PreparedAnalysis, Error>::failure(view.error());
  if (!snapshot.annotation_render_plan || snapshot.annotation_render_plan->preview_owned ||
      snapshot.annotation_render_plan->source_document_revision !=
          snapshot.annotations.revision ||
      snapshot.annotation_render_plan->source_selection_rect_px !=
          snapshot.selection.desktop_rect)
    return Result<PreparedAnalysis, Error>::failure(
        failure("stale_annotation_render_plan"));
  if (snapshot.clean_content &&
      (snapshot.clean_content->source != snapshot.frozen_desktop ||
       snapshot.clean_content->display_id != snapshot.target_display_id ||
       snapshot.clean_document_revision != snapshot.annotations.revision))
    return Result<PreparedAnalysis, Error>::failure(
        failure("stale_clean_content"));
  auto plan =
      snapshot.clean_content
          ? snapshot.clean_content->roi_plan(snapshot.selection.desktop_rect,
                                             snapshot.annotations.revision)
          : AnnotationRenderPlanner::build_pixel_plan(
                *snapshot.annotation_render_plan);
  if (!plan)
    return Result<PreparedAnalysis, Error>::failure(plan.error());
  if (!AnnotationPixelPlanValidator::valid(plan.value()))
    return Result<PreparedAnalysis, Error>::failure(
        failure("invalid_annotation_pixel_plan"));
  // Production Overlay supplies already-clean sparse replacements. Keeping them
  // preserves annotation ownership for original-output classification, without
  // retaining a full display or compositing partially-covered edges twice.
  if (std::any_of(plan.value().annotation_owned_spans.begin(),
                  plan.value().annotation_owned_spans.end(),
                  [](const auto &span) { return !span.clean_composited && !span.edge_samples.empty(); }))
    return Result<PreparedAnalysis, Error>::failure(
        failure("clean_annotations_required"));
  const RangeProbeOptimization optimization{
      view.value().display_dynamic_range == DisplayDynamicRange::sdr};
  std::optional<RangeProbeReadback> readback;
  auto fit =
      range_probe
          ? range_probe->probe_with_readback(view.value(), plan.value(), optimization, readback)
          : SourceRangeProbe::probe(view.value(), plan.value(), optimization);
  if (!fit)
    return Result<PreparedAnalysis, Error>::failure(fit.error());
  auto classified = OutputClassifier::classify({fit.value()});
  if (!classified)
    return Result<PreparedAnalysis, Error>::failure(classified.error());
  if (readback && !readback->matches(view.value()))
    return Result<PreparedAnalysis, Error>::failure(failure("mismatched_range_readback"));
  auto clean = executor.prepare(readback ? FrameCropper::view(readback->frame) : view.value(),
                                plan.value());
  readback.reset();
  if (!clean)
    return Result<PreparedAnalysis, Error>::failure(clean.error());
  if (!clean.value() || clean.value()->size_px() != view.value().size_px)
    return Result<PreparedAnalysis, Error>::failure(
        failure("prepared_source_shape_mismatch"));
  PreparedAnalysis result;
  result.input = {clean.value(), snapshot.operation_id.value,
                  classified.value().output_class == OutputClass::hdr};
  result.original = compact_snapshot(
      snapshot, clean.value(), std::move(plan.value().annotation_owned_spans));
  return Result<PreparedAnalysis, Error>::success(std::move(result));
} catch (const std::bad_alloc&) {
  return Result<PreparedAnalysis, Error>::failure(failure("image_memory_budget"));
}

Result<ExportSnapshot, Error>
AnalysisWorkflow::report_snapshot(const ExportSnapshot &original,
                                  LinearSourceRef composed) {
  if (!original.frozen_desktop || !composed || composed->size_px().width <= 0 ||
      composed->size_px().height <= 0)
    return Result<ExportSnapshot, Error>::failure(
        failure("invalid_composed_report"));
  // A generated report is newly composed linear content, not capture pixels.
  return Result<ExportSnapshot, Error>::success(
      compact_snapshot(original, std::move(composed), {}, false));
}
} // namespace hdrshot

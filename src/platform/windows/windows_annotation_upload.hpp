#pragma once

#include "domain/annotation/annotation_compositing.hpp"

namespace hdrshot {

// D3D requires a valid SRV even when the uniform shader branch skips all
// annotation reads. Never infer presence from the size (a 1x1 ROI is valid).
inline AnnotationGpuUpload windows_empty_annotation_upload() {
  return {{0U}, {{0, 0, 0, 0}}};
}

inline Result<AnnotationGpuUpload, Error> prepare_windows_annotation_upload(
    const AnnotationPixelPlan& plan) {
  if (!plan.annotation_owned_spans.empty()) return prepare_annotation_gpu_upload(plan);
  using Out = Result<AnnotationGpuUpload, Error>;
  if (!AnnotationPixelPlanValidator::valid(plan)) {
    return Out::failure({ErrorCode::state_inconsistent, "AnnotationGpuUpload", Retryability::never,
                         {{"reason", "invalid_pixel_plan"}}});
  }
  return Out::success(windows_empty_annotation_upload());
}

// The preview shader uses the otherwise-zero fourth channel of an already
// composited sample to restore the signed part of unmarked source pixels.
// The original clean samples and the export upload never change.
inline Result<AnnotationGpuUpload, Error> prepare_windows_preview_upload(
    const AnnotationPixelPlan& plan) {
  auto prepared = prepare_windows_annotation_upload(plan);
  if (!prepared) return prepared;
  auto& upload = prepared.value();
  for (const auto& span : plan.annotation_owned_spans) {
    if (!span.edge_samples.empty() && !span.clean_composited)
      return Result<AnnotationGpuUpload, Error>::failure({
          ErrorCode::state_inconsistent, "WindowsD3DPreview", Retryability::never,
          {{"reason", "uncomposed_clean_samples"}}});
    if (span.preview_unmarked_weights.empty()) continue;
    const auto start = std::size_t(span.y) * std::size_t(plan.output_size_px.width) +
                       std::size_t(span.x);
    // Each edge has its own (one-based) index, while palette colors share one.
    for (std::size_t i = 0; i < span.preview_unmarked_weights.size(); ++i)
      upload.samples[upload.indices[start + i] - 1][3] = span.preview_unmarked_weights[i];
  }
  return prepared;
}

}  // namespace hdrshot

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

}  // namespace hdrshot

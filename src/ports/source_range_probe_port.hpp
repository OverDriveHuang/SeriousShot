#pragma once
#include "domain/output/source_range_probe.hpp"

#include <optional>

namespace hdrshot {
// Owned only by the operation that requested the classification. The cropped
// CPU view borrows pixels from this object, never from a persistent source cache.
struct RangeProbeReadback {
  LinearSourceRef source;
  std::size_t offset{}, stride{};
  CanonicalFrameView frame;

  [[nodiscard]] bool matches(const SelectionRoiView& roi) const noexcept {
    return source && source == roi.linear_source && roi.valid_storage() &&
        offset == roi.first_sample_offset && stride == roi.row_stride_samples &&
        frame.source_frame_id == roi.source_frame_id &&
        frame.display_generation == roi.display_generation &&
        frame.selection_revision == roi.selection_revision &&
        frame.source_rect_px == roi.source_rect_px && frame.size_px == roi.size_px &&
        frame.point_pixel_scale == roi.point_pixel_scale && frame.encoding == roi.encoding &&
        frame.display_dynamic_range == roi.display_dynamic_range &&
        frame.capture_sdr_tolerance == roi.capture_sdr_tolerance &&
        frame.rgba_half.empty() && frame.rgba_float.size() ==
            static_cast<std::size_t>(roi.size_px.width) * roi.size_px.height * 4U;
  }
};

class SourceRangeProbePort {
 public:
  virtual ~SourceRangeProbePort() = default;
  // Interpret native pixels in target P3 EDR units. No OS value reaches D7.
  virtual Result<RangeFitResult, Error> probe(
      const SelectionRoiView& source, const AnnotationPixelPlan& plan,
      RangeProbeOptimization optimization) = 0;

  // Backends that already read the native ROI may return it for the next
  // synchronous consumer. The default preserves native-only pipelines.
  virtual Result<RangeFitResult, Error> probe_with_readback(
      const SelectionRoiView& source, const AnnotationPixelPlan& plan,
      RangeProbeOptimization optimization, std::optional<RangeProbeReadback>& readback) {
    readback.reset();
    return probe(source, plan, optimization);
  }
};
}  // namespace hdrshot

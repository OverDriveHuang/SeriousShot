#pragma once

#include "core/error.hpp"
#include "core/geometry.hpp"
#include "core/ids.hpp"
#include "core/linear_source.hpp"
#include "core/result.hpp"
#include "domain/annotation/annotation_coverage.hpp"
#include "domain/annotation/annotation_document.hpp"
#include "ports/text_rasterizer_port.hpp"

#include <cstdint>
#include <array>
#include <cmath>
#include <string>
#include <vector>

namespace hdrshot {

enum class PreviewIntent { create, replace };
struct ObjectPreview {
  PreviewIntent intent;
  AnnotationObject object;
  std::optional<ReusableAnnotationLayer> origin;
};
using AnnotationPreviewRequest = std::variant<ObjectPreview, BrushPreview>;

struct AnnotationOwnedSpan;

struct AnnotationRenderPlan {
  DocumentRevision source_document_revision{};
  PixelSize output_size_px{};
  std::vector<AnnotationCoverageLayer> ordered_layers;
  PixelRect source_selection_rect_px{};
  AnnotationScale scale;
  // Only for a desktop preview where several output pixels share one
  // display pixel. Colors have already been layered, but the frozen source
  // has not been applied. Display-local coordinates survive ROI rebases.
  // Mutually exclusive with ordered_layers.
  std::shared_ptr<const std::vector<AnnotationOwnedSpan>> preview_owned;

  AnnotationRenderPlan(DocumentRevision revision, PixelSize output,
                       std::vector<AnnotationCoverageLayer> layers,
                       PixelRect selection, AnnotationScale scale)
      : source_document_revision(revision), output_size_px(output),
        ordered_layers(std::move(layers)), source_selection_rect_px(selection),
        scale(scale) {}
  [[nodiscard]] bool same_coverage(const AnnotationRenderPlan&) const;
  friend bool operator==(const AnnotationRenderPlan &a,
                         const AnnotationRenderPlan &b) {
    return a.source_document_revision == b.source_document_revision &&
           a.output_size_px == b.output_size_px &&
           a.same_coverage(b) &&
           a.source_selection_rect_px == b.source_selection_rect_px &&
           a.scale == b.scale;
  }

private:
  struct Provenance;
  std::shared_ptr<const Provenance> provenance_;
  void bind_source(const AnnotationDocumentSnapshot &);
  bool matches_source(const AnnotationDocumentSnapshot &) const;
  friend class AnnotationRenderPlanner;
  friend class AnnotationPlanUpdater;
};

struct SourceVisibleSpan {
  std::int32_t y{};
  std::int32_t x{};
  std::int32_t length{};

  friend bool operator==(const SourceVisibleSpan&, const SourceVisibleSpan&) = default;
};

struct AnnotationOwnedSpan {
  std::int32_t y{};
  std::int32_t x{};
  std::int32_t length{};
  ObjectId object_id{};
  std::uint32_t color_srgb_rgb{};
  // Empty: fully covered constant color. Otherwise one sample per pixel:
  // premultiplied Linear Display P3 RGB, then remaining source weight.
  std::vector<std::array<float, 4>> edge_samples{};
  // Already composed clean Linear P3, potentially HDR. Requires weight=0;
  // remains annotation-owned for ADR-013 classification.
  bool clean_composited{};
  // Optional immutable native sparse sample buffer. Mutually exclusive with
  // edge_samples; coordinates and ownership are still shared-domain values.
  LinearSampleRef native_samples{};
  std::size_t native_sample_offset{};

  // Reduced preview edges only. Unmarked positions keep signed source RGB.
  // Keep this fraction separate from the residual source weight, which also
  // includes partially covered positions and is consumed by clean composition.
  std::vector<float> preview_unmarked_weights{};

  [[nodiscard]] bool valid_preview_weights() const {
    if (preview_unmarked_weights.empty()) return true;
    const auto count = std::size_t(length);
    if (preview_unmarked_weights.size() != count ||
        (native_samples ? !clean_composited || !edge_samples.empty() : edge_samples.size() != count))
      return false;
    for (std::size_t i = 0; i < preview_unmarked_weights.size(); ++i) {
      const float weight = preview_unmarked_weights[i];
      if (!std::isfinite(weight) || weight < 0.F || weight >= 1.F ||
          (!clean_composited && weight > edge_samples[i][3])) return false;
    }
    return true;
  }

  friend bool operator==(const AnnotationOwnedSpan&, const AnnotationOwnedSpan&) = default;
};

// The same linear source-over operation is used at each output position
// before either export or reduction to a lower-density display.
inline void apply_annotation_coverage(std::array<float, 4>& sample,
                                      const std::array<float, 3>& ink, float alpha) {
  const auto remaining = 1.F - alpha;
  for (std::size_t c = 0; c < 3; ++c) sample[c] = alpha * ink[c] + remaining * sample[c];
  sample[3] *= remaining;
}

// Resolves layer ordering into mutually exclusive pixel spans.
// Every output pixel belongs to exactly one source-visible or annotation-owned
// span. Coverage samples remain in AnnotationRenderPlan for geometry/preview;
// Fully covered pixels skip hidden source. Partial edges retain its contribution.
struct AnnotationPixelPlan {
  DocumentRevision source_document_revision{};
  PixelSize output_size_px{};
  std::vector<SourceVisibleSpan> source_visible_spans;
  std::vector<AnnotationOwnedSpan> annotation_owned_spans;

  // Use after projecting sorted, disjoint owned spans into this ROI.
  void fill_source_gaps();

  friend bool operator==(const AnnotationPixelPlan&, const AnnotationPixelPlan&) = default;
};

// Capture/editor-owned, bounded cache of coverage for integer translations.
// It stores no platform resources and must only be used on its owner's thread.
class AnnotationCoverageCache {
 public:
   [[nodiscard]] Result<AnnotationCoverageLayer, Error>
   get(const AnnotationObject &object, PixelSize output, AnnotationScale scale);
   void clear() { entries_.clear(); }

 private:
  struct Entry {
    AnnotationObject key;
    PixelRect clip;
    AnnotationCoverageLayer layer;
    int x{}, y{};
    AnnotationScale scale;
  };
  std::vector<Entry> entries_;
};

class AnnotationRenderPlanner {
 public:
   [[nodiscard]] static Result<AnnotationRenderPlan, Error>
   build(const AnnotationDocumentSnapshot &annotations,
         PixelRect selection_rect_px, double capture_pixels_per_dip,
         TextRasterizerPort *text_rasterizer = nullptr,
         AnnotationCoverageCache *coverage_cache = nullptr);

   [[nodiscard]] static Result<AnnotationRenderPlan, Error>
   rebase(const AnnotationRenderPlan &render_plan, PixelRect selection_rect_px);

   [[nodiscard]] static Result<AnnotationCoverageLayer, Error>
   rasterize_shape(const AnnotationObject &object, PixelSize output_size_px,
                   AnnotationScale scale);

   [[nodiscard]] static Result<AnnotationPixelPlan, Error>
   build_pixel_plan(const AnnotationRenderPlan &render_plan);
};

}  // namespace hdrshot

namespace hdrshot {
bool brush_clip_changed(const AnnotationObject &, PixelRect old_roi,
                        PixelRect new_roi, AnnotationScale);
Result<AnnotationRenderPlan, Error> update_annotation_render_plan(
    const AnnotationDocumentSnapshot &, const AnnotationDocumentSnapshot &,
    const AnnotationRenderPlan *, PixelRect, AnnotationScale,
    TextRasterizerPort *, AnnotationCoverageCache *,
    const ReusableAnnotationLayer * = nullptr);
Result<AnnotationRenderPlan, Error> prepare_annotation_preview_plan(
    const AnnotationDocumentSnapshot &, const AnnotationRenderPlan *,
    const AnnotationPreviewRequest &, PixelRect, AnnotationScale,
    TextRasterizerPort *, AnnotationCoverageCache *);
} // namespace hdrshot

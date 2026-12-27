#pragma once

#include "application/export_workflow.hpp"
#include "domain/output/content_light_statistics.hpp"
#include "domain/output/range_fit.hpp"

namespace hdrshot {

struct CompositeStatistics {
  RangeFitResult fit{true, 0, 0, 0, "per_display_source_visible"};
  double visible_peak{};
  std::size_t background_pixels{};
  ContentLightStatistics light{};
};

// Claim the original's share once before allocating the bands. Failure drops
// it here, success transfers it to the executor's native or tiled output.
class CompositeOriginalBudget {
 public:
  [[nodiscard]] static Result<CompositeOriginalBudget, Error> claim(const ExportSnapshot& snapshot);
  CompositeOriginalBudget(CompositeOriginalBudget&&) noexcept = default;
  [[nodiscard]] LinearSourceRef retain(LinearSourceRef source);
  // Native caches can outlive their widget while a worker is stopping. Only
  // the analysis input retains their ticket. Re-exports keep the original.
  [[nodiscard]] LinearSourceRef for_window(LinearSourceRef original) &&;

 private:
  CompositeOriginalBudget() = default;
  std::shared_ptr<void> owner_;
  std::shared_ptr<void> window_;
};

// The same sampler feeds both encoder paths and the independent analysis ROI.
// No native resources are required for the full desktop or the output canvas.
class DesktopComposite {
 public:
  [[nodiscard]] static Result<DesktopComposite, Error> open(
      const ExportSnapshot& snapshot, TextRasterizerPort* rasterizer = nullptr);
  // Reopen a previously composed original without reading or reclassifying pixels.
  [[nodiscard]] static Result<LinearSourceRef, Error> compact_source(const ExportSnapshot& snapshot);
  [[nodiscard]] PixelSize size() const { return plan_.size_px; }
  [[nodiscard]] Result<CanonicalFrameView, Error> band(
      int first_y, CompositeStatistics* statistics = nullptr, double white_nits = 0) const;
  [[nodiscard]] Result<LinearSourceRef, Error> freeze(CompositeStatistics& statistics) const;
  [[nodiscard]] Result<LinearDisplayP3HalfImage, Error> jpeg() const;
  [[nodiscard]] static AnnotationPixelPlan passthrough(PixelSize size);

 private:
  FrozenDesktopRef desktop_;
  DesktopLayout layout_;
  SelectionPlan plan_;
  AnnotationPixelPlan annotations_;
  std::optional<bool> composed_hdr_;
};

}  // namespace hdrshot

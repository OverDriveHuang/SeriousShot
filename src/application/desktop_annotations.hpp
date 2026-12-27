#pragma once
#include "domain/annotation/annotation_document.hpp"
#include "domain/annotation/annotation_render_plan.hpp"
#include "domain/geometry/desktop_layout.hpp"
#include "ports/text_rasterizer_port.hpp"

namespace hdrshot {
// Selection changes do not mutate the document's undo history. Each original
// object is projected directly into the requested grid, never via the last view.
// Only marks visible at the start of a resize retain ordinary edge clipping.
Result<bool,Error> project_desktop_annotations(AnnotationDocument&, AnnotationGrid,
                                 PixelRect clip, std::vector<PixelRect> allowed,
                                 double ui_scale, TextRasterizerPort*, std::vector<ObjectId> preserved = {});
// Preview only. No visible marks => nullptr. At native density the plan
// shares clipped coverage views. Otherwise preview_owned holds sparse
// display-local samples. The export retains the original canvas coverage.
std::shared_ptr<const AnnotationRenderPlan> desktop_preview_coverage(
    const SelectionPlan&,const DesktopDisplay&,const AnnotationRenderPlan&);
}  // namespace hdrshot

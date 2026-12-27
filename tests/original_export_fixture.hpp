#pragma once

#include "pinned_composite_contract.hpp"
#include "platform/cpu/cpu_analysis_port.hpp"

namespace hdrshot::test {

inline PreparedAnalysis compact_original(int width, bool hdr) {
  // Crop an odd-width selection from two even-sized displays.
  auto shot = pinned_desktop(24580, .5F, hdr ? 4.F : .5F, false);
  auto plan = DesktopLayout::from(*shot.frozen_desktop).value().select(
      {0, 0}, {double(width), 16}, shot.selection.revision);
  HDRSHOT_CHECK(plan && plan.value().canvas().width == width);
  shot.selection_plan = std::make_shared<SelectionPlan>(plan.value());
  shot.selection.desktop_rect = plan.value().canvas();
  auto image = AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port());
  HDRSHOT_CHECK(image && image.value().original.composed_hdr == hdr);
  HDRSHOT_CHECK(!image.value().original.memory_reservation);
  return std::move(image.value());
}

}  // namespace hdrshot::test

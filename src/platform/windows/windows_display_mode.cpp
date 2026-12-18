#include "platform/windows/windows_display_mode.hpp"

namespace hdrshot {

WindowsModeChoice windows_choose_display_mode(const WindowsModeEvidence& evidence) {
  WindowsModeChoice choice{};
  choice.info2_status = evidence.info2_status;
  choice.info2_active_mode = evidence.info2_active_mode;
  choice.info2_flags = evidence.info2_flags;
  if (evidence.info2_status == 0 && evidence.info2_active_mode <= 2) {
    choice.detected_mode = evidence.info2_active_mode;
    choice.effective_mode = evidence.info2_active_mode;
    choice.source = "info2";
    choice.reason = "confirmed";
  } else if (evidence.info2_status != 0 && evidence.target_dxgi_hdr) {
    choice.detected_mode = 2;
    choice.effective_mode = 2;
    choice.source = "dxgi_hdr";
    choice.reason = "info2_unavailable";
  }
  return choice;
}

DisplayDynamicRange windows_recording_range(const std::uint32_t detected_mode) {
  switch (detected_mode) {
    case 0:
    case 1: return DisplayDynamicRange::sdr;
    case 2: return DisplayDynamicRange::hdr;
    default: return DisplayDynamicRange::unknown;
  }
}

WindowsTargetMatch windows_match_target(const std::uint32_t adapter_low,
    const std::int32_t adapter_high, const std::string& gdi_source_name,
    const std::vector<WindowsTargetPath>& paths) {
  WindowsTargetMatch match{};
  for (std::size_t i = 0; i < paths.size(); ++i) {
    const auto& path = paths[i];
    if (path.adapter_low != adapter_low || path.adapter_high != adapter_high ||
        path.gdi_source_name != gdi_source_name) continue;
    if (match.status == WindowsTargetMatchStatus::missing) {
      match.status = WindowsTargetMatchStatus::exact;
      match.index = i;
    } else if (path.target_id != paths[match.index].target_id ||
               path.target_adapter_low != paths[match.index].target_adapter_low ||
               path.target_adapter_high != paths[match.index].target_adapter_high) {
      match.status = WindowsTargetMatchStatus::ambiguous;
      return match;
    }
  }
  return match;
}

WindowsTargetMatch windows_match_recording_target(const std::string& name,
    const std::vector<WindowsTargetPath>& paths) {
  if (name.empty()) return {};
  const WindowsTargetPath* source = nullptr;
  for (const auto& path : paths) {
    if (path.gdi_source_name.empty()) return {};
    if (path.gdi_source_name != name) continue;
    if (source && (source->adapter_low != path.adapter_low ||
        source->adapter_high != path.adapter_high || source->source_id != path.source_id))
      return {WindowsTargetMatchStatus::ambiguous};
    source = &path;
  }
  if (!source) return {};
  return windows_match_target(source->adapter_low, source->adapter_high, name, paths);
}

WindowsCaptureCapabilityPlan windows_plan_capture_capabilities(
    const bool cursor_property_present, const bool border_property_present,
    const bool border_access_method_present) {
  return {cursor_property_present,
      border_property_present && border_access_method_present};
}

}  // namespace hdrshot

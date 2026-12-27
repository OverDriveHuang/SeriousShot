#include "platform/windows/windows_window_catalog.hpp"

#include <algorithm>
#include <cmath>

namespace hdrshot {
namespace {
std::optional<PixelRect> local_window_bounds(WindowRectF window,
                                             const DisplaySnapshot &capture,
                                             const WindowsDisplayInfo &display) {
  const auto size = capture.capture_size_px;
  if (size.width <= 0 || size.height <= 0) return std::nullopt;
  const double x = window.x - display.physical_x;
  const double y = window.y - display.physical_y;
  if (capture.desktop_origin_in_pixels) {
    // DWM and a frozen screenshot use physical pixels. Passing an integral
    // edge through DIP or a normalized fraction can add a column on ceil.
    if (!std::isfinite(x + window.width) || !std::isfinite(y + window.height))
      return std::nullopt;
    const auto clip = [](double edge, int extent) {
      return static_cast<std::int32_t>(std::clamp(edge, 0., double(extent)));
    };
    const auto left = clip(std::floor(x), size.width);
    const auto top = clip(std::floor(y), size.height);
    const auto right = clip(std::ceil(x + window.width), size.width);
    const auto bottom = clip(std::ceil(y + window.height), size.height);
    if (right <= left || bottom <= top) return std::nullopt;
    return PixelRect{left, top, right - left, bottom - top};
  }

  // The recording picker describes an independent Qt logical frame.
  const auto frame = capture.desktop_frame_points;
  const double scale_x = static_cast<double>(size.width) / frame.width;
  const double scale_y = static_cast<double>(size.height) / frame.height;
  if (!std::isfinite(scale_x) || !std::isfinite(scale_y) || scale_x <= 0 || scale_y <= 0)
    return std::nullopt;
  return map_window_bounds(
      {frame.x + x / scale_x, frame.y + y / scale_y,
       window.width / scale_x, window.height / scale_y},
      {frame.x, frame.y, frame.width, frame.height}, size);
}
} // namespace

WindowsWindowRole classify_windows_window(const WindowsWindowRecord &r,
                                          std::uint32_t own_pid, std::optional<std::uint64_t> settings_token) {
  if (!r.token || (r.process_id == own_pid && (!settings_token || r.token != *settings_token)) || !r.visible || r.cloaked ||
      r.minimized || r.bounds_physical.width <= 0 ||
      r.bounds_physical.height <= 0 || !std::isfinite(r.bounds_physical.x) ||
      !std::isfinite(r.bounds_physical.y) ||
      !std::isfinite(r.bounds_physical.width) ||
      !std::isfinite(r.bounds_physical.height))
    return WindowsWindowRole::ignored;
  return r.topmost || r.tool_window || r.no_activate
             ? WindowsWindowRole::blocker
             : WindowsWindowRole::selectable;
}
WindowSnapshot
map_windows_window_records(const SnapshotWindowsRequest &request,
                           const std::vector<WindowsWindowRecord> &records,
                           const std::vector<WindowsDisplayInfo> &displays,
                           std::uint32_t own_pid, std::optional<std::uint64_t> settings_token) {
  WindowSnapshot result{request.session_id,
                        request.operation_id,
                        request.displays.generation,
                        {}};
  for (std::size_t index = 0; index < records.size(); ++index) {
    const auto &record = records[index];
    const auto role = classify_windows_window(record, own_pid, settings_token);
    if (role == WindowsWindowRole::ignored)
      continue;
    for (const auto &display : displays) {
      const auto found = std::find_if(request.displays.displays.begin(),
                                      request.displays.displays.end(),
                                      [&](const DisplaySnapshot &d) {
                                        return d.id == display.snapshot.id;
                                      });
      if (found == request.displays.displays.end())
        continue;
      const auto rect = local_window_bounds(record.bounds_physical, *found, display);
      if (rect)
        result.candidates.push_back(
            {record.token, found->id, *rect, static_cast<std::uint32_t>(index),
             role == WindowsWindowRole::blocker ? WindowHitRole::blocker
                                                : WindowHitRole::selectable});
    }
  }
  return result;
}

} // namespace hdrshot

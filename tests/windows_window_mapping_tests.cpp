#include "platform/windows/windows_window_catalog.hpp"
#include "test_support.hpp"

#include <limits>

using namespace hdrshot;
namespace {
WindowsDisplayInfo monitor(std::uint64_t id, int x, int y, PixelSize size, double scale) {
  WindowsDisplayInfo display;
  display.physical_x = x;
  display.physical_y = y;
  display.snapshot = {{id}, {double(x), double(y), size.width / scale, size.height / scale},
                      scale, size, DisplayDynamicRange::hdr, true};
  return display;
}

void native_edges_survive_negative_origins_and_fractional_scaling() {
  for (double scale : {1., 1.25, 1.5, 1.75, 2.}) {
    const auto display = monitor(1, -3840, -2160, {3840, 2160}, scale);
    const SnapshotWindowsRequest snapshot{{1}, {2}, {3, {display.snapshot}}};
    std::vector<WindowsWindowRecord> windows;
    for (int x = 0; x <= 3840 - 300; ++x)
      windows.push_back({std::uint64_t(x + 1), 99, {x - 3840., x % 1961 - 2160., 300, 200}, true});
    const auto mapped = map_windows_window_records(snapshot, windows, {display}, 10);
    HDRSHOT_CHECK(mapped.candidates.size() == windows.size());
    for (std::size_t i = 0; i < windows.size(); ++i) {
      const auto x = static_cast<int>(i);
      HDRSHOT_CHECK(mapped.candidates[i].bounds_px == (PixelRect{x, x % 1961, 300, 200}));
    }
  }
}

void clipped_candidates_share_a_seam_without_overlap() {
  const auto left = monitor(1, -1920, -173, {1920, 1080}, 1.5);
  const auto right = monitor(2, 0, 0, {2560, 1440}, 1.25);
  const SnapshotWindowsRequest snapshot{{1}, {2}, {3, {left.snapshot, right.snapshot}}};
  const std::vector<WindowsWindowRecord> windows{
      {1, 10, {-400, 0, 800, 600}, true},
      {2, 99, {-37, 22, 72, 101}, true, false, false, true},
      {3, 99, {-301, -5, 500, 500}, true},
      {4, 99, {-128, 10, 128, 30}, true},
      {5, 99, {2560, 10, 10, 10}, true},
      {6, 99, {5, 5, std::numeric_limits<double>::infinity(), 4}, true}};
  const auto mapped = map_windows_window_records(snapshot, windows, {left, right}, 10);
  HDRSHOT_CHECK(mapped.candidates.size() == 5);
  HDRSHOT_CHECK(!window_at(mapped, {1}, {1919, 195}));
  HDRSHOT_CHECK(!window_at(mapped, {2}, {0, 22}));
  HDRSHOT_CHECK(window_at(mapped, {1}, {1919, 194}) == (PixelRect{1619, 168, 301, 500}));
  HDRSHOT_CHECK(window_at(mapped, {2}, {0, 21}) == (PixelRect{0, 0, 199, 495}));
  HDRSHOT_CHECK(!window_at(mapped, {2}, {199, 21}));
  HDRSHOT_CHECK(mapped.candidates.back().bounds_px == (PixelRect{1792, 183, 128, 30}));
}

void a_single_visible_row_or_column_still_blocks() {
  for (double scale : {1., 1.25, 1.5, 1.75, 2.}) for (bool stacked : {false, true}) {
    const auto first = monitor(1, stacked ? 0 : -800, stacked ? -800 : 0, {800, 800}, scale);
    const auto next = monitor(2, 0, 0, {800, 800}, 1.25);
    const SnapshotWindowsRequest snapshot{{1}, {2}, {3, {first.snapshot, next.snapshot}}};
    const auto rect = [stacked](double x, double y, double w, double h) {
      return stacked ? WindowRectF{y,x,h,w} : WindowRectF{x,y,w,h};
    };
    const auto point = [stacked](int x, int y) {
      return stacked ? PixelPoint{y,x} : PixelPoint{x,y};
    };
    for (int start : {-1, -71}) {
      const auto mapped = map_windows_window_records(snapshot,
          {{1, 99, rect(start, 20, 72, 100), true, false, false, true},
           {2, 99, rect(-301, 10, 500, 500), true}}, {first, next}, 10);
      HDRSHOT_CHECK(!window_at(mapped, {1}, point(799, 20)));
      HDRSHOT_CHECK(!window_at(mapped, {2}, point(0, 20)));
      HDRSHOT_CHECK(window_at(mapped, {1}, point(800 + start - 1, 20)).has_value());
      HDRSHOT_CHECK(window_at(mapped, {2}, point(start + 72, 20)).has_value());
    }
  }
}
void recording_uses_its_own_logical_frame() {
  for (double scale : {1., 1.25, 1.5, 1.75, 2.}) {
    const auto display = monitor(1, -1920, 0, {1920, 1080}, scale);
    auto logical = display.snapshot;
    logical.desktop_origin_in_pixels = false;
    logical.desktop_frame_points.x = -1920. / scale;
    const SnapshotWindowsRequest snapshot{{1}, {2}, {3, {logical}}};
    const auto frame = logical.desktop_frame_points;
    const auto sx = 1920. / frame.width, sy = 1080. / frame.height;
    for (int x : {0, 123, 128, 1620, 1918}) {
      const auto mapped = map_windows_window_records(snapshot,
          {{11, 99, {x - 1920., 10, 300, 200}, true}}, {display}, 10);
      const auto prior = map_window_bounds({frame.x + x / sx, 10 / sy, 300 / sx, 200 / sy},
          {frame.x, frame.y, frame.width, frame.height}, logical.capture_size_px);
      HDRSHOT_CHECK(prior && mapped.candidates.size() == 1);
      HDRSHOT_CHECK(mapped.candidates.front().bounds_px == *prior);
    }
  }
}
} // namespace

int main() {
  return test::run({
      {"physical screenshot edges are exact", native_edges_survive_negative_origins_and_fractional_scaling},
      {"seam clipping and frontmost blockers", clipped_candidates_share_a_seam_without_overlap},
      {"thin occlusion at horizontal and vertical seams", a_single_visible_row_or_column_still_blocks},
      {"recording retains its logical projection", recording_uses_its_own_logical_frame},
  });
}

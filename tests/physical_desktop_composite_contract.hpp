#pragma once

#include "application/desktop_composite.hpp"
#include "test_support.hpp"

namespace hdrshot::test {

// Match Windows capture metadata: physical origins, logical extents, and
// independent per-display pixel buffers. Grey scRGB and linear P3 agree at
// unity gain, so the very same oracle also checks the D3D staging path.
template<class Store>
void check_physical_desktop_crop(Store store) {
  auto desktop = std::make_shared<FrozenDesktop>();
  desktop->frame_id = {71};
  desktop->display_generation = 43;
  const auto sample = [](bool right, int x, int y) {
    // A peak on the SDR screen never chooses the format. The HDR peak at
    // the seam is the very first pixel on that screen in the second band.
    if ((!right && x == 42 && y == 11) || (right && x == 0 && y == 134)) return 2.F;
    if (!right && x == 42 && y == 137) return -.125F;
    return (right ? .5F : 0.F) + float((7 * x + y) % 246 + 1) / 512.F;
  };
  for (bool right : {true, false}) {
    auto& s = desktop->canonical_segments.emplace_back();
    s.display_id = right ? DisplayId{7} : DisplayId{41};
    s.size_px = right ? PixelSize{39, 195} : PixelSize{43, 200};
    s.desktop_origin_in_pixels = true;
    s.point_pixel_scale = right ? 1. : 1.75;
    s.desktop_frame_points = {right ? 0. : -43., right ? 0. : -4.,
                              s.size_px.width / s.point_pixel_scale,
                              s.size_px.height / s.point_pixel_scale};
    s.pixel_format = PixelFormat::rgba32_float;
    s.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
    s.display_dynamic_range = right ? DisplayDynamicRange::hdr : DisplayDynamicRange::sdr;
    s.capture_frozen_sdr = !right;
    s.capture_sdr_tolerance = right;
    for (int y = 0; y < s.size_px.height; ++y)
      for (int x = 0; x < s.size_px.width; ++x) {
        const float v = sample(right, x, y);
        s.rgba_float.insert(s.rgba_float.end(), {v, v, v, 1.F});
      }
    store(s);
  }
  const auto layout = DesktopLayout::from(*desktop);
  HDRSHOT_CHECK(layout.has_value());
  for (int height : {128, 163}) {
    const auto plan = layout.value().select({18., 6. + height}, {-31., 6.}, 19);
    HDRSHOT_CHECK(plan && plan.value().pieces.size() == 2);
    HDRSHOT_CHECK((plan.value().canvas() == PixelRect{0, 0, 49, height}));
    ExportSnapshot snapshot;
    snapshot.frozen_desktop = desktop;
    snapshot.target_display_id = {41};
    snapshot.selection_plan = std::make_shared<SelectionPlan>(plan.value());
    snapshot.selection = {19, plan.value().canvas()};
    snapshot.annotations.revision = 27;
    const auto composite = DesktopComposite::open(snapshot);
    HDRSHOT_CHECK(composite.has_value());
    CompositeStatistics stats;
    const auto frozen = composite.value().freeze(stats);
    HDRSHOT_CHECK(frozen && stats.background_pixels == 0);
    HDRSHOT_CHECK(stats.fit.fits_sdr == (height == 128));
    HDRSHOT_CHECK(stats.fit.scanned_component_count == 18U * 3U * std::size_t(height));
    auto crop = frozen.value()->read_region(plan.value().canvas());
    HDRSHOT_CHECK(crop && crop.value().size() == 49U * std::size_t(height) * 4U);
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < 49; ++x) {
        const auto i = std::size_t(y * 49 + x) * 4U;
        const auto expected = x < 31 ? sample(false, x + 12, y + 10) : sample(true, x - 31, y + 6);
        for (std::size_t c = 0; c < 3; ++c) {
          HDRSHOT_CHECK(std::isfinite(crop.value()[i + c]));
          HDRSHOT_CHECK_NEAR(crop.value()[i + c], expected, 1e-6);
        }
        HDRSHOT_CHECK(crop.value()[i + 3] == 1.F);
      }
  }
}

}  // namespace hdrshot::test

#include "domain/geometry/desktop_layout.hpp"
#include "test_support.hpp"

#include <limits>

namespace {
using namespace hdrshot;

CanonicalFrameSegment display(std::uint64_t id, LogicalRect bounds, int scale, double windows_ui = 0) {
  CanonicalFrameSegment d;
  d.display_id = DisplayId{id};
  d.desktop_frame_points = bounds;
  d.point_pixel_scale = windows_ui > 0 ? windows_ui : double(scale);
  d.size_px = {int(bounds.width * scale), int(bounds.height * scale)};
  if (windows_ui > 0) {
    d.desktop_origin_in_pixels = true;
    d.desktop_frame_points.width /= windows_ui;
    d.desktop_frame_points.height /= windows_ui;
  }
  return d;
}

DesktopLayout paired(int left, int right, bool vertical) {
  FrozenDesktop desktop;
  desktop.canonical_segments = {display(2, {0, 0, 20, 20}, right),
      display(1, vertical ? LogicalRect{0, -20, 20, 20} : LogicalRect{-20, 0, 20, 20}, left)};
  return DesktopLayout::from(desktop).value();
}

void eighth_point_seams() {
  // Independent integer oracle. In eighths of pixels the first center is at
  // 4 and each following one is 8 units farther along the drag.
  int valid_count = 0;
  for (bool vertical : {false, true}) for (int l : {1, 2}) for (int r : {1, 2}) {
    const auto layout = paired(l, r, vertical);
    for (int a = 1; a <= 32; ++a) for (int b = 1; b <= 32; ++b) {
      auto start = DesktopPoint{-a / 8., 0}, end = DesktopPoint{b / 8., 5};
      if (vertical) {
        std::swap(start.x, start.y);
        std::swap(end.x, end.y);
      }
      auto plan = layout.select(start, end, 15);
      auto reverse = layout.select(end, start, 15);
      int scale = std::max(l, r);
      int nleft = 0, nright = 0;
      for (int c = 4; c < (a + b) * scale; c += 8) (c < a * scale ? nleft : nright)++;
      if (nleft && !nright && l < scale) {
        scale = l;
        nleft = (a * l + 3) / 8;
      } else if (nright && !nleft && r < scale) {
        scale = r;
        nright = (b * r + 3) / 8;
      }
      HDRSHOT_CHECK(plan.has_value() == (nleft + nright >= 2));
      HDRSHOT_CHECK(reverse.has_value() == plan.has_value());
      if (!plan) continue;
      ++valid_count;
      const auto& grid = plan.value();
      HDRSHOT_CHECK(grid == reverse.value());
      HDRSHOT_CHECK(grid.scale == scale && grid.revision == 15);
      HDRSHOT_CHECK((vertical ? grid.size_px.height : grid.size_px.width) == nleft + nright);
      std::vector<DesktopClip> clips;
      for (const auto& p : grid.pieces) {
        clips.push_back({p.display_id, p.bounds});
        const auto dst = p.destination_px;
        const bool first = p.display_id == DisplayId{1};
        HDRSHOT_CHECK((vertical ? dst.y : dst.x) == (first ? 0 : nleft));
        HDRSHOT_CHECK((vertical ? dst.height : dst.width) == (first ? nleft : nright));
        HDRSHOT_CHECK(dst.width >= p.source_px.width && dst.height >= p.source_px.height);
      }
      auto replay = layout.restore(clips, grid.bounds, 15);
      HDRSHOT_CHECK(replay.has_value() && replay.value() == grid);
      HDRSHOT_CHECK(grid.edge_connected());
      if (grid.pieces.size() == 2) {
        const auto end_grown = vertical ? DesktopPoint{5, 6} : DesktopPoint{6, 5};
        const auto grown = layout.select(start, end_grown, 16).value();
        const auto resized = layout.resize(grid, grown.bounds, 16);
        HDRSHOT_CHECK(resized && resized.value() == grown);
      }
    }
  }
  HDRSHOT_CHECK(valid_count == 7918);
}

void resize_masked_vertical_selection() {
  const auto layout = paired(1, 2, true);
  const auto base = layout.restore({{{1}, {1, -8, 12, 8}}, {{2}, {4, 0, 12, 9}}}, {}, 5).value();
  HDRSHOT_CHECK(base.edge_connected());
  const auto adjusted = layout.resize(base, {0, -5, 16, 14}, 6).value();
  HDRSHOT_CHECK(adjusted.find({1})->bounds == (LogicalRect{0, -5, 13, 5}));
  HDRSHOT_CHECK(adjusted.find({2})->bounds == base.find({2})->bounds);
  HDRSHOT_CHECK(adjusted.find({2})->destination_px == (PixelRect{8, 10, 24, 18}));
  const auto in_one = layout.resize(base, {1, 1, 15, 8}, 7).value();
  HDRSHOT_CHECK(in_one.pieces.size() == 1 && in_one.edge_connected());
  HDRSHOT_CHECK(in_one.pieces.front().bounds == (LogicalRect{4, 1, 12, 8}));
  HDRSHOT_CHECK(layout.resize(base, base.bounds, 5).value() == base);
}

void resize_omitted_display_and_bridge() {
  FrozenDesktop desktop;
  desktop.canonical_segments = {display(1, {0, 0, 100, 100}, 1),
                                display(2, {100, 50, 100, 100}, 1),
                                display(3, {100, -50, 100, 100}, 2)};
  const auto layout = DesktopLayout::from(desktop).value();
  // The newly attached screen covers a half-point strip above the second
  // display. Resizing horizontally must not promote the old frame to 2x.
  const LogicalRect frame{20, 49.5, 140, 40.5};
  const auto base = layout.restore({{{1}, frame}, {{2}, frame}}, frame, 1).value();
  for (double width : {130., 145.}) {
    const auto next = layout.resize(base, {20, 49.5, width, 40.5}, 2).value();
    HDRSHOT_CHECK(next.scale == 1 && next.pieces.size() == 2 && !next.find({3}));
  }
  const auto taller = layout.resize(base, {20, 39.5, 140, 50.5}, 3).value();
  HDRSHOT_CHECK(taller.scale == 1 && !taller.find({3}));
  HDRSHOT_CHECK(taller.find({1})->bounds.y == 39.5);
  desktop.canonical_segments[2] = display(3, {100, -50, 100, 100}, 1);
  desktop.canonical_segments.push_back(display(4, {-100, 0, 100, 100}, 2));
  const auto four = DesktopLayout::from(desktop).value();
  const auto original = four.restore({{{1}, frame}, {{2}, frame}}, frame, 1).value();
  const auto new_phase = four.resize(original, {20, 39, 140, 51}, 3).value();
  HDRSHOT_CHECK(new_phase.scale == 1 && !new_phase.find({3}));
  const auto denser = four.resize(original, {-10, 39.5, 170, 50.5}, 4).value();
  HDRSHOT_CHECK(denser.scale == 2 && !denser.find({3}) && denser.find({4}));
  desktop.canonical_segments.pop_back();
  desktop.canonical_segments[2] = display(3, {200, 0, 100, 100}, 1);
  const auto chain = DesktopLayout::from(desktop).value();
  const auto connected = chain.select({10, 20}, {280, 80}).value();
  HDRSHOT_CHECK(connected.edge_connected());
  HDRSHOT_CHECK(!chain.resize(connected, {10, 20, 270, 25}));
  const auto partial = chain.resize(connected, {10, 20, 270, 31});
  HDRSHOT_CHECK(partial && partial.value().edge_connected());
  HDRSHOT_CHECK(chain.select({10, 20}, {280, 45}).has_value());  // New drags are unchanged.
}

void mixed_density_and_phase() {
  FrozenDesktop desktop;
  desktop.canonical_segments = {display(1, {-254, -1440, 2560, 1440}, 1),
                                display(2, {0, 0, 2056, 1329}, 2)};
  auto layout = DesktopLayout::from(desktop).value();
  for (double x : {528., 628., 928., 1328.}) {
    auto plan = layout.select({x, -100}, {x + 200.5, 100}).value();
    HDRSHOT_CHECK(plan.size_px == (PixelSize{401, 400}));
    HDRSHOT_CHECK(plan.find({1})->destination_px == (PixelRect{0, 0, 401, 200}));
    HDRSHOT_CHECK(plan.find({2})->destination_px == (PixelRect{0, 200, 401, 200}));
    for (int c = 0; c < 401; ++c) {
      HDRSHOT_CHECK(plan.sample(*layout.find({1}), {c, 0}).x == int(x) + 254 + c / 2);
      HDRSHOT_CHECK(plan.sample(*layout.find({2}), {c, 200}).x == int(x) * 2 + c);
    }
  }
  auto tail = layout.select({1, -5.5}, {8, .125}).value();
  HDRSHOT_CHECK(tail.size_px == (PixelSize{7, 5}) && tail.scale == 1);
  auto contact = layout.select({928, -100.25}, {1128, 100}).value();
  HDRSHOT_CHECK(contact.find({2})->destination_px.y == 200);
  HDRSHOT_CHECK(!contact.find({1})->bottom && !contact.find({2})->top);
  HDRSHOT_CHECK(!layout.select({928, -1}, {929, .125}));
  auto mask = layout.restore({{{2}, {1, 1, 1, 1}}}, std::nullopt);
  HDRSHOT_CHECK(mask.has_value() && mask.value().size_px == (PixelSize{2, 2}));
  HDRSHOT_CHECK(!layout.restore({{{1}, {1, -1, 1, 1}}}, std::nullopt));
}

void fractional_density_keeps_every_source_cell() {
  // Exact rational oracle. 8-point monitors with N captured pixels have
  // density N/8. A column centre j is (8*j+4)/max(L,R) from the crop origin.
  for (bool stacked : {false,true}) for (int left=8;left<=32;++left)
    for (int right=8;right<=32;++right) {
      const auto point=[&](double x,double y) {
        return stacked ? DesktopPoint{y,x} : DesktopPoint{x,y};
      };
      FrozenDesktop desktop;
      for (int side : {0,1}) {
        const auto origin=point(side ? 0. : -8.,0.);
        const int count=side ? right : left;
        auto d=display(std::uint64_t(side+1),{origin.x,origin.y,8,8},1);
        d.size_px={count,count};
        d.point_pixel_scale=count/8.;
        desktop.canonical_segments.push_back(d);
      }
      const auto layout=DesktopLayout::from(desktop).value();
      for (int a=8;a<=64;++a) {
        const auto plan=layout.select(point(-a/8.,.33),point(6.25,6.32)).value();
        HDRSHOT_CHECK(plan.pieces.size()==2);
        const auto m=std::max(left,right);
        for (const auto& piece:plan.pieces) {
          const bool first=piece.display_id==DisplayId{1};
          const auto& monitor=*layout.find(piece.display_id);
          const auto& dst=piece.destination_px;
          const auto begin=stacked ? dst.y : dst.x;
          const auto end=stacked ? dst.bottom() : dst.right();
          const int density=first ? left : right;
          int previous=-1;
          for (int j=begin;j<end;++j) {
            const int numerator=((first ? 64 : 0)-a)*m+64*j+32;
            const auto expected=numerator*density/(64*m);
            const auto pixel=plan.sample(monitor,stacked ? PixelPoint{0,j} : PixelPoint{j,0});
            const int actual=stacked ? pixel.y : pixel.x;
            HDRSHOT_CHECK(actual==expected);
            if (j>begin) {
              HDRSHOT_CHECK(actual==previous+1 || (density<m && actual==previous));
            }
            previous=actual;
          }
        }
      }
    }
}

void native_windows_distance() {
  FrozenDesktop desktop;
  desktop.canonical_segments = {display(1, {-3840, 0, 3840, 2160}, 1, 1.5),
                                display(2, {0, 0, 2560, 1440}, 1, 1.25)};
  auto layout = DesktopLayout::from(desktop).value();
  auto plan = layout.select({-300, 200}, {250, 300}).value();
  HDRSHOT_CHECK(plan.size_px == (PixelSize{550, 100}));
  HDRSHOT_CHECK(plan.find({1})->source_px == (PixelRect{3540, 200, 300, 100}));
  HDRSHOT_CHECK(layout.hit({0, 0})->display_id == DisplayId{2});
  auto dip = layout.distance_dip({-5, 200}, {5, 204});
  HDRSHOT_CHECK_NEAR(dip, std::hypot(10., 4.) * (.5 / 1.5 + .5 / 1.25), 1e-9);
  HDRSHOT_CHECK(dip < 8 && dip == layout.distance_dip({5, 204}, {-5, 200}));
  HDRSHOT_CHECK(layout.distance_dip({-5, 200}, {5, 205}) >= 8);
  HDRSHOT_CHECK(!layout.select({0, 0}, {std::numeric_limits<double>::infinity(), 2}));
  HDRSHOT_CHECK(!layout.select({0, 0}, {4294967296., 2}));
  desktop.canonical_segments[1].desktop_frame_points.x = -1;
  HDRSHOT_CHECK(!DesktopLayout::from(desktop));
}

}  // namespace

int main() {
  return hdrshot::test::run({
      {"T92 8192 eighth-point seams in both directions, T93 exact replay", eighth_point_seams},
      {"T93 masked vertical selection and mixed inward/outward resize", resize_masked_vertical_selection},
      {"T93 omit unsampled screens and preserve connecting pieces", resize_omitted_display_and_bridge},
      {"T92 fractional last source pixel and density re-selection", mixed_density_and_phase},
      {"T92 native cells and fractional seam centres use one sampling phase", fractional_density_keeps_every_source_cell},
      {"T92 native desktop pixels and bidirectional DIP threshold", native_windows_distance}});
}

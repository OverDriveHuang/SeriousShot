#include "application/desktop_annotations.hpp"
#include "application/desktop_composite.hpp"
#include "domain/annotation/annotation_compositing.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace {
using namespace hdrshot;

ExportSnapshot selection(double scale = 2., DesktopPoint first = {-8, 0},
                         DesktopPoint last = {8, 8}, float red = 4.F) {
  auto desktop = std::make_shared<FrozenDesktop>();
  desktop->frame_id = {71};
  desktop->display_generation = 43;
  for (int i : {0, 1}) {
    CanonicalFrameSegment segment;
    segment.display_id = {std::uint64_t(i + 1)};
    segment.desktop_frame_points = {i == 0 ? -8. : 0., 0, 8, 8};
    segment.point_pixel_scale = i == 0 ? 1 : scale;
    const int side = int(8 * segment.point_pixel_scale);
    segment.size_px = {side, side};
    segment.pixel_format = PixelFormat::rgba32_float;
    segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
    segment.display_dynamic_range = DisplayDynamicRange::hdr;
    for (int y = 0; y < side; ++y)
      for (int x = 0; x < side; ++x)
        segment.rgba_float.insert(segment.rgba_float.end(), {red, float(x) / 8.F, float(y) / 8.F, 1.F});
    desktop->canonical_segments.push_back(std::move(segment));
  }
  auto selected = DesktopLayout::from(*desktop).value().select(first, last, 19);
  HDRSHOT_CHECK(selected.has_value());
  ExportSnapshot snapshot;
  snapshot.frozen_desktop = desktop;
  snapshot.selection = {19, selected.value().canvas()};
  snapshot.selection_plan = std::make_shared<SelectionPlan>(selected.value());
  snapshot.target_display_id = {1};
  snapshot.annotations.revision = 27;
  return snapshot;
}

AnnotationCoverageLayer ink(std::uint64_t id, std::uint32_t rgb, std::vector<CoverageSpan> spans) {
  return {{id}, AnnotationKind::brush, {}, rgb, std::move(spans), {}};
}

void marks(ExportSnapshot& snapshot, std::vector<AnnotationCoverageLayer> layers) {
  const auto& plan = *snapshot.selection_plan;
  snapshot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(
      snapshot.annotations.revision, plan.size_px, std::move(layers), plan.canvas(),
      AnnotationScale::from(plan.scale).value());
}

auto preview(const ExportSnapshot& snapshot, DisplayId id = {1}) {
  auto layout = DesktopLayout::from(*snapshot.frozen_desktop).value();
  return desktop_preview_coverage(*snapshot.selection_plan, *layout.find(id),
                                  *snapshot.annotation_render_plan);
}

// Independent reference for these small fixtures: render the actual export,
// then average all output positions that sampled each physical pixel.
CleanContentRef compare_to_export(const ExportSnapshot& snapshot, DisplayId id, CleanContentCache& cache) {
  const auto layout = DesktopLayout::from(*snapshot.frozen_desktop).value();
  const auto& display = *layout.find(id);
  const auto& plan = *snapshot.selection_plan;
  const auto& piece = *plan.find(id);
  const auto src = piece.source_px, dst = piece.destination_px;
  const auto width = std::size_t(display.size_px.width);
  const auto index = [width](int x, int y) { return std::size_t(y) * width + std::size_t(x); };
  const auto& pixels = snapshot.frozen_desktop->canonical_segments[std::size_t(id.value - 1)].rgba_float;
  auto observed = pixels;
  std::vector<std::array<double, 3>> sums(pixels.size() / 4);
  std::vector<int> counts(sums.size());
  auto composite = DesktopComposite::open(snapshot);
  HDRSHOT_CHECK(composite.has_value());
  auto band = composite.value().band(0);
  HDRSHOT_CHECK(band && band.value().size_px == plan.size_px);
  for (int y = dst.y; y < dst.bottom(); ++y) {
    for (int x = dst.x; x < dst.right(); ++x) {
      const auto sample = plan.sample(display, {x, y});
      const auto to = index(sample.x, sample.y);
      const auto from = std::size_t(y * plan.size_px.width + x) * 4;
      for (std::size_t c = 0; c < 3; ++c) sums[to][c] += band.value().rgba_float[from + c];
      ++counts[to];
    }
  }

  const auto local = preview(snapshot, id);
  HDRSHOT_CHECK(local && local->source_selection_rect_px == src);
  auto content = cache.get(snapshot.frozen_desktop, id, local);
  HDRSHOT_CHECK(content.has_value());
  const auto before = AnnotationRenderPlanner::build_pixel_plan(*local);
  const auto after = content.value()->roi_plan(src, snapshot.annotations.revision);
  HDRSHOT_CHECK(before && after && AnnotationPixelPlanValidator::valid(before.value()) &&
                AnnotationPixelPlanValidator::valid(after.value()));
  HDRSHOT_CHECK(before.value().source_visible_spans == after.value().source_visible_spans);
  for (const auto& span : after.value().annotation_owned_spans) {
    for (int i = 0; i < span.length; ++i) {
      const auto offset = index(src.x + span.x + i, src.y + span.y) * 4;
      const auto clean = annotation_linear_sample(span, std::size_t(i));
      HDRSHOT_CHECK(clean[3] == 0 && clean[0] >= 0 && clean[1] >= 0 && clean[2] >= 0);
      const auto rgb = annotation_preview_linear_sample(
          span, std::size_t(i), {pixels[offset], pixels[offset + 1], pixels[offset + 2]});
      std::copy(rgb.begin(), rgb.end(), observed.data() + offset);
    }
  }
  for (int y = src.y; y < src.bottom(); ++y) {
    for (int x = src.x; x < src.right(); ++x) {
      const auto at = index(x, y);
      HDRSHOT_CHECK(counts[at] > 0);
      for (std::size_t c = 0; c < 3; ++c) {
        HDRSHOT_CHECK(std::isfinite(observed[at * 4 + c]));
        HDRSHOT_CHECK_NEAR(observed[at * 4 + c], sums[at][c] / counts[at], 1e-6);
      }
    }
  }
  return content.value();
}

void overlapping_and_adjacent() {
  auto snapshot = selection();
  CleanContentCache cache;
  CleanContentRef previous;
  for (bool overlap : {true, false, true}) {
    const int x = overlap ? 0 : 1;
    marks(snapshot, {ink(1, 0, {{0, 0, {255}}, {1, 0, {255}}}),
                     ink(2, 0, {{0, x, {255}}, {1, x, {255}}})});
    const auto local = preview(snapshot);
    HDRSHOT_CHECK(local != nullptr);
    auto content = cache.get(snapshot.frozen_desktop, {1}, local);
    HDRSHOT_CHECK(content && content.value() != previous);
    HDRSHOT_CHECK(content.value()->owned.size() == 1);
    const auto red = annotation_linear_sample(content.value()->owned.front(), 0)[0];
    HDRSHOT_CHECK_NEAR(red, overlap ? 2. : 0., 0.);
    auto band = DesktopComposite::open(snapshot).value().band(0).value();
    HDRSHOT_CHECK_NEAR(red, (band.rgba_float[0] + band.rgba_float[4]) * .5F, 0.);
    auto same = cache.get(snapshot.frozen_desktop, {1}, preview(snapshot));
    HDRSHOT_CHECK(same && same.value() == content.value());
    previous = content.value();
  }
  HDRSHOT_CHECK(cache.counters().content_builds == 3 && cache.counters().cache_hits == 3);
}

void fractional_grid_and_order() {
  auto snapshot = selection(1.5, {-6.45, 1.5}, {4.1, 7.7});
  const auto& plan = *snapshot.selection_plan;
  const auto piece = *plan.find({1});
  HDRSHOT_CHECK(piece.source_px.x > 0 && piece.source_px.y > 0);
  HDRSHOT_CHECK(piece.destination_px.width > piece.source_px.width &&
                piece.destination_px.height > piece.source_px.height);
  auto red = ink(4, 0xFF0000, {}), blue = ink(2, 0x0000FF, {});
  const auto right = piece.destination_px.right();
  for (int y = 0; y < plan.size_px.height; ++y) {
    red.spans.push_back({y, 0, {255, 0, 128, 17, 127, 0, 0, 255, 19, 228, 96, 254}});
    if (y % 2 == 0) blue.spans.push_back(CoverageSpan::opaque(y, 0, 2));
    blue.spans.push_back({y, right - 3, {0, 19, 124, 255, 1}});
  }
  CleanContentCache low, high;
  marks(snapshot, {red, blue});
  const auto blue_top = compare_to_export(snapshot, {1}, low);
  compare_to_export(snapshot, {2}, high);
  marks(snapshot, {blue, red});
  const auto red_top = compare_to_export(snapshot, {1}, low);
  compare_to_export(snapshot, {2}, high);
  HDRSHOT_CHECK(red_top != blue_top);
  HDRSHOT_CHECK(annotation_linear_sample(red_top->owned.front(), 0)[0] >
                annotation_linear_sample(blue_top->owned.front(), 0)[0]);
}

void fractional_native_phase() {
  // The first center on the right display lands precisely on its left edge.
  auto snapshot = selection(1.875, {-4, .33}, {2.72, 6.32});
  const auto piece = *snapshot.selection_plan->find({2});
  HDRSHOT_CHECK(piece.destination_px.x == 7 && piece.destination_px.width == 6);
  const auto layout = DesktopLayout::from(*snapshot.frozen_desktop).value();
  for (int x = 0; x < 6; ++x)
    HDRSHOT_CHECK(snapshot.selection_plan->sample(*layout.find({2}), {7 + x, 0}).x == x);
  marks(snapshot, {ink(1, 0, {{0, 7, {1, 35, 77, 154, 201, 255}}})});
  CleanContentCache cache;
  compare_to_export(snapshot, {2}, cache);
}

void row_grouping_and_partial_cells() {
  auto snapshot = selection();
  // Three sparse rows, zero samples and a 1/255 edge on one of four positions.
  marks(snapshot, {ink(4, 0, {{1, 0, {1, 0, 0, 0, 128}},
                              CoverageSpan::opaque(2, 4, 4), CoverageSpan::opaque(3, 4, 4),
                              {7, 0, {0, 255}}}),
                   ink(8, 0x00FFFF, {{1, 4, {128}}, {7, 0, {64}}})});
  CleanContentCache cache;
  const auto content = compare_to_export(snapshot, {1}, cache);
  const auto& spans = content->owned;
  HDRSHOT_CHECK(spans.size() == 4 && spans.front().y == 0 && spans.back().y == 3);
  HDRSHOT_CHECK(spans[2].x == 2 && spans[2].length == 2 && spans[2].edge_samples.empty());
  HDRSHOT_CHECK_NEAR(annotation_linear_sample(spans.front(), 0)[0], 4. * (1. - 1. / (4. * 255.)), 1e-6);
  HDRSHOT_CHECK(cache.counters().opaque_span_count == 1 && cache.counters().last_sample_count == 3);
}

void rebase_empty_and_native() {
  auto snapshot = selection(2., {-6, 2}, {6, 7});
  marks(snapshot, {ink(7, 0x00FF00, {{0, 0, {255}}, {2, 11, {43, 56, 190}},
                                      CoverageSpan::opaque(4, 14, 5)})});
  const auto low = preview(snapshot);
  const auto high = preview(snapshot, {2});
  HDRSHOT_CHECK(low && high && low->preview_owned && !high->preview_owned);
  HDRSHOT_CHECK(high->ordered_layers.size() == 1 && high->ordered_layers.front().spans.size() == 2);
  const auto& native = high->ordered_layers.front().spans;
  HDRSHOT_CHECK(native[0].x == 0 && native[0].length() == 2 && native[0].coverage_at(0) == 56);
  HDRSHOT_CHECK(native[0].coverage_u8.shares_storage(
      snapshot.annotation_render_plan->ordered_layers.front().spans[1].coverage_u8));
  HDRSHOT_CHECK(native[1].is_opaque() && native[1].length() == 5);

  CleanContentCache cache;
  const auto original = compare_to_export(snapshot, {1}, cache);
  const auto enlarged = AnnotationRenderPlanner::rebase(*low, {0, 0, 8, 8});
  HDRSHOT_CHECK(enlarged && enlarged.value().preview_owned == low->preview_owned);
  HDRSHOT_CHECK(cache.get(snapshot.frozen_desktop, {1}, enlarged.value()).value() == original);
  const auto pixels = AnnotationRenderPlanner::build_pixel_plan(enlarged.value());
  HDRSHOT_CHECK(pixels && pixels.value().annotation_owned_spans.front().x == 2 &&
                pixels.value().annotation_owned_spans.front().y == 2);
  HDRSHOT_CHECK(!AnnotationRenderPlanner::rebase(*low, {3, 2, 5, 5}));
  auto malformed = *low;
  malformed.ordered_layers = high->ordered_layers;
  HDRSHOT_CHECK(!AnnotationRenderPlanner::build_pixel_plan(malformed));
  HDRSHOT_CHECK(!cache.get(snapshot.frozen_desktop, {1}, malformed));
  for (float weight : {-1.F, 1.F, std::numeric_limits<float>::quiet_NaN()}) {
    malformed = *low;
    auto invalid = *low->preview_owned;
    invalid.front().edge_samples.front()[3] = weight;
    malformed.preview_owned = std::make_shared<const std::vector<AnnotationOwnedSpan>>(std::move(invalid));
    HDRSHOT_CHECK(!AnnotationRenderPlanner::build_pixel_plan(malformed));
    HDRSHOT_CHECK(!cache.get(snapshot.frozen_desktop, {1}, malformed));
  }
  HDRSHOT_CHECK(cache.get(snapshot.frozen_desktop, {1}, low).value() == original);
  HDRSHOT_CHECK(cache.counters().content_builds == 1);
  AnnotationRenderPlan empty{27, {}, {}, {}, low->scale};
  const auto cleared = cache.get(snapshot.frozen_desktop, {1}, empty);
  HDRSHOT_CHECK(cleared && cleared.value()->owned.empty());
  HDRSHOT_CHECK(cache.get(snapshot.frozen_desktop, {1}, low).value()->owned == original->owned);
  marks(snapshot, {ink(1, 0, {{0, 0, {0, 0}}, CoverageSpan::opaque(2, 14, 5)})});
  HDRSHOT_CHECK(!preview(snapshot) && preview(snapshot, {2}));
  marks(snapshot, {ink(1, 0, {{0, 11, {10, 0, 0}}})});
  HDRSHOT_CHECK(preview(snapshot) && !preview(snapshot, {2}));
  marks(snapshot, {});
  HDRSHOT_CHECK(!preview(snapshot) && !preview(snapshot, {2}));
}

void sparse_large_selection() {
  DesktopLayout layout;
  layout.displays = {{{1}, {-6144, 0, 6144, 3456}, {6144, 3456}, 1, 1, 1},
                     {{2}, {0, 0, 6144, 3456}, {12288, 6912}, 2, 2, 2}};
  const auto plan = layout.select({-6144, 0}, {6144, 3456}).value();
  HDRSHOT_CHECK(plan.size_px.width == 24576 && plan.size_px.height == 6912);
  const AnnotationRenderPlan render{27, plan.size_px,
      {ink(1, 0, {{0, 0, {255}}, {6911, 12287, {255, 255}}})},
      plan.canvas(), AnnotationScale::from(2).value()};
  const auto low = desktop_preview_coverage(plan, *layout.find({1}), render);
  HDRSHOT_CHECK(low && low->preview_owned && low->preview_owned->size() == 2);
  const auto& last = low->preview_owned->back();
  HDRSHOT_CHECK(last.x == 6143 && last.y == 3455 && last.length == 1);
  HDRSHOT_CHECK(annotation_linear_sample(last, 0)[3] == .75F);
  HDRSHOT_CHECK(last.preview_unmarked_weights == std::vector<float>{.75F});
  HDRSHOT_CHECK(low->preview_owned->front().preview_unmarked_weights == std::vector<float>{.75F});
  const auto pixels = AnnotationRenderPlanner::build_pixel_plan(*low);
  HDRSHOT_CHECK(pixels && AnnotationPixelPlanValidator::valid(pixels.value()));
}

void signed_source_and_owned_edges() {
  auto snapshot = selection(2., {-8, 0}, {8, 8}, -1.F);
  marks(snapshot, {ink(1, 0, {{0, 0, {10, 80}}, {1, 0, {131, 254}}})});
  CleanContentCache cache;
  const auto content = compare_to_export(snapshot, {1}, cache);
  HDRSHOT_CHECK(content->owned.size() == 1);
  HDRSHOT_CHECK(annotation_linear_sample(content->owned.front(), 0)[0] == 0.F);
  HDRSHOT_CHECK(snapshot.frozen_desktop->canonical_segments.front().rgba_float.front() == -1.F);
}

void partial_signed_source() {
  auto snapshot = selection(2., {-8, 0}, {8, 8}, -.125F);
  marks(snapshot, {ink(1, 0xffffff, {{0, 0, {255}}})});
  CleanContentCache cache;
  const auto content = compare_to_export(snapshot, {1}, cache);
  const auto& span = content->owned.front();
  HDRSHOT_CHECK(annotation_linear_sample(span, 0)[0] == .25F);
  HDRSHOT_CHECK(annotation_preview_linear_sample(span, 0, {-.125F, 0, 0})[0] == .15625F);
  HDRSHOT_CHECK(cache.counters().retained_sample_bytes == 5 * sizeof(float));

  // Repeated hits on one output position count once. Exercise fractional
  // footprints at the seam, unmarked output and three signed components.
  snapshot = selection(1.5, {-6.45, 1.5}, {4.1, 7.7}, -.125F);
  auto desktop = std::make_shared<FrozenDesktop>(*snapshot.frozen_desktop);
  for (auto& segment : desktop->canonical_segments)
    for (std::size_t i = 0; i < segment.rgba_float.size(); i += 4) {
      segment.rgba_float[i + 1] = -.25F;
      segment.rgba_float[i + 2] = -.5F;
    }
  snapshot.frozen_desktop = desktop;
  const auto seam = snapshot.selection_plan->find({1})->destination_px.right();
  marks(snapshot, {ink(1, 0xff0000, {{0, 0, {32, 0, 200}}, {1, seam - 2, {128, 0, 66}}}),
                   ink(2, 0x0000ff, {{0, 0, {128, 0, 64}}, {1, seam - 2, {32, 255, 127}}})});
  compare_to_export(snapshot, {1}, cache);
  const auto native = compare_to_export(snapshot, {2}, cache);
  for (const auto& edge : native->owned) HDRSHOT_CHECK(edge.preview_unmarked_weights.empty());
}

void equal_residual_different_unmarked() {
  auto snapshot = selection(2., {-8, 0}, {8, 8}, -.125F);
  // Same object, black ink and 255/1020 total coverage in every cell.
  // Distribute it over one, two, three and four positions, then reverse.
  marks(snapshot, {ink(1, 0, {{0, 0, {255, 0, 127, 128, 85, 85, 63, 64}},
                              {1, 0, {0, 0, 0, 0, 85, 0, 64, 64}}})});
  const auto original = preview(snapshot);
  HDRSHOT_CHECK(original && original->preview_owned && original->preview_owned->size() == 1);
  const auto& raw = original->preview_owned->front();
  HDRSHOT_CHECK(raw.length == 4 && raw.edge_samples.size() == 4);
  for (const auto& sample : raw.edge_samples) HDRSHOT_CHECK(sample[3] == .75F);
  const std::vector<float> expected{.75F, .5F, .25F, 0.F};
  HDRSHOT_CHECK(raw.preview_unmarked_weights == expected);
  CleanContentCache cache;
  const auto content = compare_to_export(snapshot, {1}, cache);
  const auto roi = content->roi_plan({1, 0, 2, 1}, 27);
  HDRSHOT_CHECK(roi && AnnotationPixelPlanValidator::valid(roi.value()));
  const auto& middle = roi.value().annotation_owned_spans.front();
  HDRSHOT_CHECK(middle.x == 0 && middle.length == 2);
  HDRSHOT_CHECK((middle.preview_unmarked_weights == std::vector<float>{.5F, .25F}));
  HDRSHOT_CHECK(annotation_preview_linear_sample(middle, 1, {-.125F, 0, 0})[0] == -.03125F);
  marks(snapshot, {ink(1, 0, {{0, 0, {63, 64, 85, 85, 127, 128, 255, 0}},
                              {1, 0, {64, 64, 85, 0, 0, 0, 0, 0}}})});
  const auto reversed = preview(snapshot);
  HDRSHOT_CHECK(reversed && reversed->preview_owned->front().edge_samples == raw.edge_samples);
  HDRSHOT_CHECK(!original->same_coverage(*reversed));
  const auto changed = compare_to_export(snapshot, {1}, cache);
  HDRSHOT_CHECK(changed != content && changed->content_revision != content->content_revision);
  HDRSHOT_CHECK(cache.get(snapshot.frozen_desktop, {1}, reversed).value() == changed);
  HDRSHOT_CHECK(cache.counters().content_builds == 2 && cache.counters().cache_hits == 1);

  for (auto weights : std::vector<std::vector<float>>{
           {}, {.75F}, {.75F, .5F, .25F, 0.F, 0.F}, {-.01F, 0, 0, 0}, {.76F, 0, 0, 0},
           {0, std::numeric_limits<float>::infinity(), 0, 0},
           {0, 0, std::numeric_limits<float>::quiet_NaN(), 0}}) {
    auto malformed = *original;
    auto invalid = *original->preview_owned;
    invalid.front().preview_unmarked_weights = std::move(weights);
    malformed.preview_owned = std::make_shared<const std::vector<AnnotationOwnedSpan>>(std::move(invalid));
    HDRSHOT_CHECK(!AnnotationRenderPlanner::build_pixel_plan(malformed));
    HDRSHOT_CHECK(!cache.get(snapshot.frozen_desktop, {1}, malformed));
  }
  HDRSHOT_CHECK(cache.get(snapshot.frozen_desktop, {1}, reversed).value() == changed);
}
}  // namespace

int main() {
  return hdrshot::test::run({
      {"overlapping and adjacent half cells in the same cache", overlapping_and_adjacent},
      {"fractional grid, seam, AA and reversed colors", fractional_grid_and_order},
      {"fractional phase on an equal-width piece", fractional_native_phase},
      {"multiple output rows, sub-byte coverage and constant interiors", row_grouping_and_partial_cells},
      {"rebase, cache clearing, invalid mixtures and native slices", rebase_empty_and_native},
      {"two sparse marks on a 24576 by 6912 canvas", sparse_large_selection},
      {"signed passthrough and non-negative annotation composition", signed_source_and_owned_edges},
      {"signed partial cells, overlapping marks and native edges", partial_signed_source},
      {"equal source weights, distinct unmarked fractions and ROI clipping", equal_residual_different_unmarked},
  });
}

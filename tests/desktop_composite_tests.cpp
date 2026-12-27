#include "adapters/shared/libultrahdr_encoder.hpp"
#include "application/analysis_workflow.hpp"
#include "application/desktop_composite.hpp"
#include "platform/cpu/cpu_analysis_port.hpp"
#include "physical_desktop_composite_contract.hpp"
#include "pinned_composite_contract.hpp"
#include "software_metadata_test_support.hpp"
#include "test_support.hpp"

#include <ultrahdr_api.h>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <thread>
extern "C" {
#include <jpeglib.h>
}

namespace {
using namespace hdrshot;

class PatternSource final : public LinearSource {
 public:
  PixelSize dimensions;
  float value{};
  bool fail{};
  bool first_only{};
  int coordinate_id{};
  mutable std::vector<PixelRect> reads;
  PixelSize size_px() const override { return dimensions; }
  std::size_t byte_count() const override {
    return std::size_t(dimensions.width) * std::size_t(dimensions.height) * 16U;
  }
  Result<bool, Error> wait_until_ready() const override { return Result<bool, Error>::success(true); }
  Result<LinearFloatPixels, Error> read_region(PixelRect roi) const override {
    reads.push_back(roi);
    HDRSHOT_CHECK(roi.x >= 0 && roi.right() <= dimensions.width);
    HDRSHOT_CHECK(roi.y >= 0 && roi.bottom() <= dimensions.height);
    HDRSHOT_CHECK(roi.height <= 128);
    if (fail) return Result<LinearFloatPixels, Error>::failure(
        {ErrorCode::capture_failed, "PatternSource", Retryability::never, {}});
    LinearFloatPixels pixels(std::size_t(roi.width) * std::size_t(roi.height) * 4U);
    for (std::size_t i = 0; i < pixels.size(); i += 4U) {
      pixels[i] = (!first_only || (roi.x == 0 && roi.y == 0 && i == 0)) ? value : .25F;
      pixels[i + 1] = pixels[i + 2] = .125F;
      if (coordinate_id) {
        const int x = roi.x + int(i / 4U % std::size_t(roi.width));
        const int y = roi.y + int(i / 4U / std::size_t(roi.width));
        pixels[i] = float(x) / 256;
        pixels[i + 1] = float(y) / 512;
        pixels[i + 2] = float(coordinate_id) * .5F;
      }
      pixels[i + 3] = 1;
    }
    return Result<LinearFloatPixels, Error>::success(std::move(pixels));
  }
};

struct Fixture {
  std::shared_ptr<FrozenDesktop> desktop = std::make_shared<FrozenDesktop>();
  std::shared_ptr<PatternSource> add(LogicalRect bounds, int scale, float value,
                                     DisplayDynamicRange range = DisplayDynamicRange::hdr,
                                     bool tolerance = false) {
    auto pixels = std::make_shared<PatternSource>();
    pixels->value = value;
    pixels->dimensions = {int(bounds.width * scale), int(bounds.height * scale)};
    CanonicalFrameSegment seg;
    seg.display_id = DisplayId{desktop->canonical_segments.size() + 1};
    seg.desktop_frame_points = bounds;
    seg.point_pixel_scale = scale;
    seg.size_px = pixels->dimensions;
    seg.pixel_format = PixelFormat::rgba32_float;
    seg.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
    seg.display_dynamic_range = range;
    seg.capture_sdr_tolerance = tolerance;
    seg.capture_frozen_sdr = range == DisplayDynamicRange::sdr;
    seg.linear_source = pixels;
    desktop->canonical_segments.push_back(std::move(seg));
    return pixels;
  }
  ExportSnapshot select(DesktopPoint a, DesktopPoint b) {
    desktop->frame_id = {71};
    desktop->display_generation = 43;
    auto plan = DesktopLayout::from(*desktop).value().select(a, b, 19);
    HDRSHOT_CHECK(plan.has_value());
    ExportSnapshot snapshot;
    snapshot.frozen_desktop = desktop;
    snapshot.selection = {19, plan.value().canvas()};
    snapshot.target_display_id = {1};
    snapshot.selection_plan = std::make_shared<SelectionPlan>(plan.value());
    snapshot.annotations.revision = 27;
    return snapshot;
  }
};

void verify_jpeg(const ExportSnapshot& original, bool hdr) {
  auto snapshot = original;
  snapshot.save_format = SaveFormat::ultra_hdr_jpeg;
  LibUltraHdrEncoder codec;
  auto prepared = ExportWorkflow::prepare(snapshot, nullptr, nullptr, nullptr, &codec);
  HDRSHOT_CHECK(prepared.has_value());
  HDRSHOT_CHECK(prepared.value().output_encoding.transfer ==
                (hdr ? TransferFunction::pq : TransferFunction::srgb));
  auto& bytes = prepared.value().artifact.bytes;
  HDRSHOT_CHECK((is_uhdr_image(bytes.data(), int(bytes.size())) != 0) == hdr);
  const auto rect = snapshot.selection.desktop_rect;
  if (hdr) {
    std::unique_ptr<uhdr_codec_private_t, decltype(&uhdr_release_decoder)>
        decoder(uhdr_create_decoder(), uhdr_release_decoder);
    uhdr_compressed_image_t image{};
    image.data = bytes.data();
    image.capacity = image.data_sz = bytes.size();
    auto* d = decoder.get();
    HDRSHOT_CHECK(d && uhdr_dec_set_image(d, &image).error_code == UHDR_CODEC_OK);
    HDRSHOT_CHECK(uhdr_dec_set_out_img_format(d, UHDR_IMG_FMT_64bppRGBAHalfFloat).error_code == UHDR_CODEC_OK);
    HDRSHOT_CHECK(uhdr_dec_set_out_color_transfer(d, UHDR_CT_LINEAR).error_code == UHDR_CODEC_OK);
    HDRSHOT_CHECK(uhdr_decode(d).error_code == UHDR_CODEC_OK);
    auto* output = uhdr_get_decoded_image(d);
    HDRSHOT_CHECK(output && output->w == unsigned(rect.width) && output->h == unsigned(rect.height));
  } else {
    jpeg_decompress_struct jpeg{};
    jpeg_error_mgr errors{};
    jpeg.err = jpeg_std_error(&errors);
    jpeg_create_decompress(&jpeg);
    jpeg_mem_src(&jpeg, bytes.data(), static_cast<unsigned long>(bytes.size()));
    HDRSHOT_CHECK(jpeg_read_header(&jpeg, TRUE) == JPEG_HEADER_OK);
    HDRSHOT_CHECK(jpeg_start_decompress(&jpeg));
    HDRSHOT_CHECK(jpeg.output_width == unsigned(rect.width) && jpeg.output_height == unsigned(rect.height));
    std::vector<JSAMPLE> row(std::size_t(rect.width) * std::size_t(jpeg.output_components));
    JSAMPROW ptr = row.data();
    while (jpeg.output_scanline < jpeg.output_height) HDRSHOT_CHECK(jpeg_read_scanlines(&jpeg, &ptr, 1) == 1);
    HDRSHOT_CHECK(jpeg_finish_decompress(&jpeg));
    jpeg_destroy_decompress(&jpeg);
  }
}

void ownership_and_ranges() {
  Fixture f;
  auto left = f.add({-16, 0, 16, 32}, 1, 4.F);
  left->first_only = true;
  f.add({0, 0, 16, 32}, 2, 1.002F, DisplayDynamicRange::unknown, true);
  f.add({16, 0, 16, 32}, 1, 5.F, DisplayDynamicRange::sdr);
  auto snapshot = f.select({-16, 0}, {32, 32});
  snapshot.target_display_id = {3};
  for (bool covered : {false, true}) {
    AnnotationCoverageLayer ink;
    ink.object_id = {4};
    ink.spans.push_back({0, 0, covered ? CoverageSamples{128, 128} : CoverageSamples{128}});
    if (covered) ink.spans.push_back({1, 0, {128, 128}});
    snapshot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(27,
        PixelSize{96, 64}, std::vector<AnnotationCoverageLayer>{ink},
        snapshot.selection.desktop_rect, AnnotationScale::from(2.).value());
    auto composite = DesktopComposite::open(snapshot);
    HDRSHOT_CHECK(composite.has_value());
    CompositeStatistics stats;
    auto image = composite.value().freeze(stats);
    HDRSHOT_CHECK(image.has_value());
    auto samples = image.value()->read_region({0, 0, 2, 2}).value();
    HDRSHOT_CHECK_NEAR(samples[0], 4 * (1 - 128./255.), 1e-5);
    HDRSHOT_CHECK(stats.fit.fits_sdr == covered);
    HDRSHOT_CHECK(stats.fit.skipped_annotation_pixel_count == (covered ? 4U : 1U));
    HDRSHOT_CHECK(stats.visible_peak == 5);
    auto png = ExportWorkflow::prepare(snapshot);
    HDRSHOT_CHECK(png.has_value());
    HDRSHOT_CHECK(png.value().output_encoding.transfer ==
                  (covered ? TransferFunction::srgb : TransferFunction::pq));
    verify_jpeg(snapshot, !covered);
    auto analysis = AnalysisWorkflow::prepare(snapshot, *make_cpu_analysis_port());
    HDRSHOT_CHECK(analysis.has_value() && analysis.value().input.is_hdr == !covered);
    auto& original = analysis.value().original;
    HDRSHOT_CHECK(original.composed_hdr == !covered && !original.selection_plan);
    HDRSHOT_CHECK(ExportWorkflow::prepare(original).value().artifact.bytes == png.value().artifact.bytes);
    verify_jpeg(original, !covered);
    auto report = AnalysisWorkflow::report_snapshot(original, analysis.value().input.source);
    HDRSHOT_CHECK(report.has_value() && !report.value().composed_hdr);
    HDRSHOT_CHECK(ExportWorkflow::prepare(report.value()).value().output_encoding.transfer == TransferFunction::pq);
  }
}

void pinned_reanalysis() {
  test::check_pinned_composite([](const ExportSnapshot& shot) {
    auto pin = AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port());
    HDRSHOT_CHECK(pin.has_value());
    return std::move(pin.value());
  }, *make_cpu_analysis_port(), nullptr);
}

class UnexpectedPreparation : public AnalysisPort, public SourceRangeProbePort {
 public:
  Result<RangeFitResult, Error> probe(const SelectionRoiView&, const AnnotationPixelPlan&,
                                      RangeProbeOptimization) override {
    test::fail("repeated range probe");
  }
  Result<LinearSourceRef, Error> prepare(const SelectionRoiView&, const AnnotationPixelPlan&) override {
    test::fail("repeated source preparation");
  }
  Result<analysis::ResultRef, Error> analyze(const analysis::Input&, const analysis::Request&) override {
    test::fail("unexpected analysis");
  }
  Result<LinearSourceRef, Error> compose_report(const analysis::Input&, const analysis::ReportPlan&) override {
    test::fail("unexpected report");
  }
};

void pinned_original_contract() {
  UnexpectedPreparation guard;
  for (bool covered : {true, false}) {
    auto shot = test::pinned_desktop(40, .5F, 4.F, covered);
    auto pin = AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port());
    HDRSHOT_CHECK(pin.has_value());
    auto next = AnalysisWorkflow::prepare(pin.value().original, guard, &guard);
    HDRSHOT_CHECK(next && next.value().input.is_hdr == !covered);
    verify_jpeg(next.value().original, !covered);
    const float red = covered ? 2.F : .25F;
    auto image = make_cpu_analysis_source({4, 4}, analysis::FloatImage(16, {red, .25F, .25F, 1}));
    HDRSHOT_CHECK(image.has_value());
    auto report = AnalysisWorkflow::report_snapshot(next.value().original, image.value());
    HDRSHOT_CHECK(report && !report.value().composed_hdr.has_value());
    auto encoded = ExportWorkflow::prepare(report.value());
    HDRSHOT_CHECK(encoded && encoded.value().output_encoding.transfer ==
                                 (covered ? TransferFunction::pq : TransferFunction::srgb));
  }
}

void reject_display_preview() {
  auto shot = test::pinned_desktop(40, .5F, 4.F, false);
  auto pin = AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port());
  HDRSHOT_CHECK(pin.has_value());
  for (auto snapshot : {shot, pin.value().original}) {
    auto render = std::make_shared<AnnotationRenderPlan>(
        snapshot.annotations.revision, PixelSize{40, 16}, std::vector<AnnotationCoverageLayer>{},
        snapshot.selection.desktop_rect, AnnotationScale::from(1).value());
    snapshot.annotation_render_plan = render;
    HDRSHOT_CHECK(DesktopComposite::open(snapshot).has_value());
    // A legitimate display-local preview can happen to have the same
    // dimensions, selection and revision as the full original.
    AnnotationOwnedSpan preview{0, 20, 1, {4}, 0, {{.25F, 0, 0, .5F}}};
    preview.preview_unmarked_weights = {.25F};
    render->preview_owned = std::make_shared<const std::vector<AnnotationOwnedSpan>>(
        std::vector<AnnotationOwnedSpan>{std::move(preview)});
    HDRSHOT_CHECK(AnnotationRenderPlanner::build_pixel_plan(*render).has_value());
    HDRSHOT_CHECK(!DesktopComposite::open(snapshot));
    HDRSHOT_CHECK(!AnalysisWorkflow::prepare(snapshot, *make_cpu_analysis_port()));
    HDRSHOT_CHECK(!ExportWorkflow::prepare(snapshot));
  }
}

void stale_pinned_original() {
  auto shot = test::pinned_desktop(40, 1.01F, .5F, false);
  auto pin = AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port());
  HDRSHOT_CHECK(pin.has_value());
  auto reject = [&](auto mutate) {
    auto invalid = pin.value().original;
    mutate(invalid);
    HDRSHOT_CHECK(!AnalysisWorkflow::prepare(invalid, *make_cpu_analysis_port()));
    HDRSHOT_CHECK(!ExportWorkflow::prepare(invalid));
  };
  reject([&](auto& s) { s.selection_plan = shot.selection_plan; });
  reject([](auto& s) { s.target_display_id = {2}; });
  reject([](auto& s) { --s.selection.desktop_rect.width; });
  reject([](auto& s) { ++s.annotations.revision; });
  reject([](auto& s) { ++s.clean_document_revision; });
  reject([](auto& s) { s.annotation_render_plan.reset(); });
  auto reject_render = [&](auto mutate) {
    reject([&](auto& s) {
      auto plan = std::make_shared<AnnotationRenderPlan>(*s.annotation_render_plan);
      mutate(*plan);
      s.annotation_render_plan = plan;
    });
  };
  reject_render([](auto& plan) { ++plan.source_document_revision; });
  reject_render([](auto& plan) { ++plan.source_selection_rect_px.x; });
  reject_render([](auto& plan) { --plan.output_size_px.width; });
  reject_render([](auto& plan) { plan.ordered_layers.emplace_back(); });
  reject([](auto& s) { s.clean_content.reset(); });
  auto reject_clean = [&](auto mutate) {
    reject([&](auto& s) {
      auto clean = std::make_shared<CleanContentSnapshot>(*s.clean_content);
      mutate(*clean);
      s.clean_content = clean;
    });
  };
  reject_clean([](auto& clean) { ++clean.content_revision; });
  reject_clean([](auto& clean) { clean.display_id = {2}; });
  reject_clean([](auto& clean) { clean.owned.emplace_back(); });
  reject([](auto& s) { s.frozen_desktop = std::make_shared<FrozenDesktop>(*s.frozen_desktop); });
  auto reject_segment = [&](auto mutate) {
    reject([&](auto& s) {
      auto desktop = std::make_shared<FrozenDesktop>(*s.frozen_desktop);
      mutate(desktop->canonical_segments.front());
      auto clean = std::make_shared<CleanContentSnapshot>(*s.clean_content);
      clean->source = s.frozen_desktop = desktop;
      s.clean_content = clean;
    });
  };
  reject_segment([](auto& segment) { segment.linear_source.reset(); });
  reject_segment([](auto& segment) { segment.rgba_half.push_back(0); });
  reject_segment([](auto& segment) { segment.encoding.transfer = TransferFunction::srgb; });
  reject_segment([](auto& segment) { segment.desktop_frame_points.x = 1; });
  reject_segment([](auto& segment) {
    segment.linear_source = make_cpu_analysis_source({4, 4}, analysis::FloatImage(16)).value();
  });
}

void holes_and_read_failures() {
  Fixture f;
  auto left = f.add({-8, 0, 8, 16}, 1, .5F);
  auto hidden = f.add({0, 0, 8, 16}, 1, 8.F);
  hidden->fail = true;
  auto right = f.add({8, 0, 8, 16}, 1, 2.F);
  auto snapshot = f.select({-8, 0}, {16, 16});
  HDRSHOT_CHECK(!ExportWorkflow::prepare(snapshot));
  hidden->reads.clear();
  auto plan = DesktopLayout::from(*f.desktop).value().restore(
      {{{1}, {-8, 0, 8, 16}}, {{3}, {8, 0, 8, 16}}}, std::nullopt, 19);
  snapshot.selection_plan = std::make_shared<SelectionPlan>(plan.value());
  auto composite = DesktopComposite::open(snapshot);
  CompositeStatistics stats;
  auto frame = composite.value().band(0, &stats, 203);
  HDRSHOT_CHECK(frame.has_value() && stats.background_pixels == 128);
  HDRSHOT_CHECK(stats.fit.source_visible_pixel_count == 256 && stats.light.pixel_count == 384);
  HDRSHOT_CHECK(stats.light.max_cll_x10000 == 4060000);
  HDRSHOT_CHECK(stats.light.luminance_sum_x10000 == (4060000ULL + 1015000ULL) * 128ULL);
  const auto& pixels = frame.value().rgba_float;
  HDRSHOT_CHECK(pixels[7 * 4] == .5F && pixels[16 * 4] == 2.F);
  HDRSHOT_CHECK(pixels[8 * 4] == 0 && pixels[8 * 4 + 3] == 1);
  auto png = ExportWorkflow::prepare(snapshot);
  HDRSHOT_CHECK(png.has_value() && hidden->reads.empty());
  auto& bytes = png.value().artifact.bytes;
  constexpr std::string_view id{"cLLI"};
  auto chunk = std::search(bytes.begin(), bytes.end(), id.begin(), id.end());
  HDRSHOT_CHECK(chunk != bytes.end());
  const auto start = std::size_t(chunk - bytes.begin()) + 4U;
  HDRSHOT_CHECK(test::metadata_u32(bytes, start) == 4060000);
  HDRSHOT_CHECK(test::metadata_u32(bytes, start + 4) == 1691667);
  HDRSHOT_CHECK(left->reads.size() >= 2 && right->reads.size() >= 2);
  ++snapshot.selection.revision;
  HDRSHOT_CHECK(!ExportWorkflow::prepare(snapshot));
}

void coordinate_oracle() {
  Fixture f;
  auto left = f.add({-40, 0, 40, 280}, 1, 0);
  auto upper = f.add({0, 0, 60, 95}, 2, 0);
  auto lower = f.add({0, 95, 60, 185}, 1, 0);
  left->coordinate_id = 1;
  upper->coordinate_id = 2;
  lower->coordinate_id = 3;
  auto shot = f.select({-37.25, 1.125}, {53.25, 274.625});
  const PixelRect canvas{0, 0, 181, 547};
  HDRSHOT_CHECK(shot.selection.desktop_rect == canvas);
  AnnotationCoverageLayer ink;
  ink.object_id = {1};
  constexpr std::array<int, 11> marked{0, 127, 128, 187, 188, 255, 256, 383, 384, 511, 512};
  for (int y : marked) ink.spans.push_back({y, 72, {64, 128, 255, 192}});
  shot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(27,
      shot.selection_plan->size_px, std::vector<AnnotationCoverageLayer>{ink},
      canvas, AnnotationScale::from(2.).value());
  auto composite = DesktopComposite::open(shot);
  HDRSHOT_CHECK(composite.has_value());
  CompositeStatistics stats;
  auto frozen = composite.value().freeze(stats);
  HDRSHOT_CHECK(frozen.has_value());
  HDRSHOT_CHECK(left->reads.size() == 5 && upper->reads.size() == 2 && lower->reads.size() == 4);
  HDRSHOT_CHECK(left->reads.back().height < 64);
  auto samples = frozen.value()->read_region(canvas);
  HDRSHOT_CHECK(samples.has_value());
  LinearFloatPixels reference;
  // Integer eighths of a system point, independent of the layout mapper.
  // Column 74 lies exactly on the vertical seam and belongs to the right.
  for (int y = 0; y < canvas.height; ++y) for (int x = 0; x < canvas.width; ++x) {
    const int px = -296 + 4 * x, py = 11 + 4 * y;
    const int id = px < 0 ? 1 : py < 95 * 8 ? 2 : 3;
    const int sx = id == 1 ? (px + 320) / 8 : id == 2 ? px / 4 : px / 8;
    const int sy = id == 1 ? py / 8 : id == 2 ? py / 4 : (py - 760) / 8;
    const bool annotated = x >= 72 && x < 76 &&
        std::find(marked.begin(), marked.end(), y) != marked.end();
    const int alpha = annotated ? std::array<int, 4>{64, 128, 255, 192}[std::size_t(x - 72)] : 0;
    const float weight = 1.F - float(alpha) / 255.F;
    for (float expected : {float(sx) / 256 * weight, float(sy) / 512 * weight,
                           float(id) * .5F * weight, 1.F}) {
      HDRSHOT_CHECK_NEAR(samples.value()[reference.size()], expected, 1e-7);
      reference.push_back(expected);
    }
  }
  // Compare the entire encoded stream to a single-display CPU reference,
  // which also checks the second PNG pass and the short final band.
  auto flat = std::make_shared<FrozenDesktop>();
  flat->canonical_segments.emplace_back();
  auto& seg = flat->canonical_segments.back();
  seg.display_id = {1};
  seg.size_px = {canvas.width, canvas.height};
  seg.display_dynamic_range = DisplayDynamicRange::hdr;
  seg.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
  seg.pixel_format = PixelFormat::rgba32_float;
  seg.rgba_float = std::move(reference);
  auto oracle = shot;
  oracle.frozen_desktop = flat;
  oracle.selection_plan.reset();
  oracle.annotation_render_plan.reset();
  auto expected = ExportWorkflow::prepare(oracle);
  auto actual = ExportWorkflow::prepare(shot);
  HDRSHOT_CHECK(expected.has_value() && actual.has_value());
  HDRSHOT_CHECK(expected.value().artifact.bytes == actual.value().artifact.bytes);
}

void stroke_over_desktop_gap() {
  Fixture f;
  f.add({0, 0, 10, 12}, 1, .75F);
  f.add({10, 8, 10, 12}, 1, 2.F);
  auto shot = f.select({0, 0}, {20, 20});
  AnnotationCoverageLayer ink;
  ink.object_id = {1};
  ink.spans = {{4, 9, {128, 128, 255}}, {8, 9, {255, 255, 128}}, {13, 9, {255, 128, 255}}};
  shot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(27,
      PixelSize{20, 20}, std::vector<AnnotationCoverageLayer>{ink},
      shot.selection.desktop_rect, AnnotationScale::from(1.).value());
  CompositeStatistics stats;
  auto frame = DesktopComposite::open(shot).value().band(0, &stats);
  HDRSHOT_CHECK(frame.has_value());
  const auto& samples = frame.value().rgba_float;
  HDRSHOT_CHECK_NEAR(samples[(4 * 20 + 9) * 4], .75 * 127 / 255, 1e-6);
  HDRSHOT_CHECK(samples[(4 * 20 + 10) * 4] == 0 && samples[(4 * 20 + 10) * 4 + 3] == 1);
  HDRSHOT_CHECK_NEAR(samples[(13 * 20 + 10) * 4], 2. * 127 / 255, 1e-6);
  HDRSHOT_CHECK(stats.background_pixels == 160);
  HDRSHOT_CHECK(stats.fit.skipped_annotation_pixel_count == 6);
  HDRSHOT_CHECK(stats.fit.source_visible_pixel_count == 234);
  HDRSHOT_CHECK(ExportWorkflow::prepare(shot).has_value());
  HDRSHOT_CHECK(AnalysisWorkflow::prepare(shot, *make_cpu_analysis_port()).has_value());
  verify_jpeg(shot, true);
}

void limits_and_budget() {
  for (bool vertical : {false, true}) {
    Fixture f;
    f.add(vertical ? LogicalRect{0, 0, 16, 12288} : LogicalRect{0, 0, 12288, 16}, 1, .5F);
    auto other = f.add(vertical ? LogicalRect{0, 12288, 16, 12289} : LogicalRect{12288, 0, 12289, 16}, 1, 2.F);
    auto snapshot = f.select({0, 0}, vertical ? DesktopPoint{16, 24576} : DesktopPoint{24576, 16});
    verify_jpeg(snapshot, true);
    other->value = 1;
    verify_jpeg(snapshot, false);
    auto over = f.select({0, 0}, vertical ? DesktopPoint{16, 24577} : DesktopPoint{24577, 16});
    over.save_format = SaveFormat::ultra_hdr_jpeg;
    const auto reads = other->reads.size();
    HDRSHOT_CHECK(!ExportWorkflow::reserve(over, false, 1ULL << 35));
    HDRSHOT_CHECK(!ExportWorkflow::prepare(over));
    HDRSHOT_CHECK(reads == other->reads.size());
    over.save_format = SaveFormat::png_display_p3_dual_range;
    auto out = ExportWorkflow::prepare(over);
    HDRSHOT_CHECK(out.has_value());
    HDRSHOT_CHECK(test::metadata_u32(out.value().artifact.bytes, vertical ? 20U : 16U) == 24577);
    HDRSHOT_CHECK(!ExportWorkflow::reserve(over, false, 1024));
    auto prior = over;
    auto ticket = ExportWorkflow::reserve(over, false, 1ULL << 35);
    HDRSHOT_CHECK(ticket.has_value());
    {
      auto retained = over;
      over.memory_reservation.reset();
      HDRSHOT_CHECK(!ExportWorkflow::reserve(prior, false, ticket.value()));
    }
    HDRSHOT_CHECK(ExportWorkflow::reserve(prior, false, ticket.value()).has_value());
  }
}

// Probe the actual process-wide counter through admission, including the
// one-byte boundary. Never rely on the estimate of a ticket already held.
void expect_held(ExportSnapshot fresh, std::uint64_t peak, std::uint64_t held) {
  HDRSHOT_CHECK(!fresh.memory_reservation);
  HDRSHOT_CHECK(!ExportWorkflow::reserve(fresh, true, peak + held - 1));
  HDRSHOT_CHECK(!fresh.memory_reservation);
  auto admitted = ExportWorkflow::reserve(fresh, true, peak + held);
  HDRSHOT_CHECK(admitted && admitted.value() == peak);
}

void retained_original_lifetime() {
  for (int width : {40, 18048}) {
    auto fresh = test::pinned_desktop(width, .5F, 4.F, false);
    const auto pixels = std::uint64_t(width) * 16U;
    const auto retained = pixels * 16U;
    // Both fixtures fit in one band, only the second requires tiled analysis.
    const auto peak = retained + pixels * (48U + (width == 40 ? 96U : 32U)) +
                      std::uint64_t(width) * 192U;
    expect_held(fresh, peak, 0);
    auto task = fresh;
    HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, peak).has_value());
    auto worker = task;
    auto pin = AnalysisWorkflow::prepare(worker, *make_cpu_analysis_port());
    HDRSHOT_CHECK(pin && !pin.value().original.memory_reservation);
    task = {};
    expect_held(fresh, peak, peak);
    worker = {};
    expect_held(fresh, peak, retained);

    UnexpectedPreparation guard;
    auto original = std::move(pin.value().original);
    std::weak_ptr<const LinearSource> owner = pin.value().input.source;
    pin.value().input = {};
    for (int i = 0; i < 3; ++i) {
      auto next = AnalysisWorkflow::prepare(original, guard, &guard);
      HDRSHOT_CHECK(next && !next.value().original.memory_reservation);
      const auto& source = next.value().input.source;
      HDRSHOT_CHECK(source == owner.lock());
      HDRSHOT_CHECK(!source.owner_before(owner) && !owner.owner_before(source));
      original = std::move(next.value().original);
      expect_held(fresh, peak, retained);
    }
    auto last = owner.lock();
    original = {};
    expect_held(fresh, peak, retained);
    HDRSHOT_CHECK(last && last->read_region({width / 2, 0, 1, 1}).value()[0] == 4.F);
    last.reset();
    HDRSHOT_CHECK(owner.expired());
    expect_held(fresh, peak, 0);
  }
}

class PreparedSourcePort final : public UnexpectedPreparation {
 public:
  LinearSourceRef output;
  bool fail_allocation{};
  Result<LinearSourceRef, Error> prepare(const SelectionRoiView&,
                                         const AnnotationPixelPlan&) override {
    if (fail_allocation) throw std::bad_alloc();
    return Result<LinearSourceRef, Error>::success(std::move(output));
  }
};

void retained_original_exports() {
  constexpr std::uint64_t pixels = 40U * 16U, retained = 16U * pixels;
  auto task = test::pinned_desktop(40, .5F, .5F, false);
  auto unreserved = AnalysisWorkflow::prepare(task, *make_cpu_analysis_port());
  HDRSHOT_CHECK(unreserved && unreserved.value().original.composed_hdr == false);
  HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, 1U << 20).has_value());
  PreparedSourcePort executor;
  auto native = std::make_shared<PatternSource>();
  native->dimensions = {40, 16};
  native->value = .5F;
  std::weak_ptr<const PatternSource> resource = native;
  const auto* identity = native.get();
  executor.output = std::move(native);
  auto pin = AnalysisWorkflow::prepare(task, executor);
  HDRSHOT_CHECK(pin && pin.value().original.composed_hdr == false);
  task = {};
  // Native pipelines cast the final executor resource back to its concrete type.
  auto source = std::dynamic_pointer_cast<const PatternSource>(pin.value().input.source);
  HDRSHOT_CHECK(source && source.get() == identity);
  HDRSHOT_CHECK(source == DesktopComposite::compact_source(pin.value().original).value());
  for (auto format : {SaveFormat::png_display_p3_dual_range, SaveFormat::ultra_hdr_jpeg}) {
    const auto extra = pixels * (48U + (format == SaveFormat::ultra_hdr_jpeg ? 48U : 32U)) +
                       40U * 192U;
    auto save = pin.value().original;
    save.save_format = format;
    HDRSHOT_CHECK(!ExportWorkflow::reserve(save, false, retained + extra - 1));
    auto ticket = ExportWorkflow::reserve(save, false, retained + extra);
    HDRSHOT_CHECK(ticket && ticket.value() == extra);
    if (format == SaveFormat::ultra_hdr_jpeg) verify_jpeg(save, false);
    else HDRSHOT_CHECK(ExportWorkflow::prepare(save).has_value());
    auto second = pin.value().original;
    second.save_format = format;
    HDRSHOT_CHECK(!ExportWorkflow::reserve(second, false, retained + extra));
    save = {};
    HDRSHOT_CHECK(ExportWorkflow::reserve(second, false, retained + extra).has_value());
    second = {};

    auto require_full = [&](ExportSnapshot copy) {
      copy.save_format = format;
      HDRSHOT_CHECK(!ExportWorkflow::reserve(copy, false, retained + extra));
      auto full = ExportWorkflow::reserve(copy, false, 2 * retained + extra);
      HDRSHOT_CHECK(full && full.value() == retained + extra);
    };
    require_full(unreserved.value().original);
    // Same control block with a different pointer must not prove ownership.
    auto swapped = pin.value().original;
    auto desktop = std::make_shared<FrozenDesktop>(*swapped.frozen_desktop);
    desktop->canonical_segments.front().linear_source = LinearSourceRef(
        source, unreserved.value().input.source.get());
    auto clean = std::make_shared<CleanContentSnapshot>(*swapped.clean_content);
    clean->source = swapped.frozen_desktop = desktop;
    swapped.clean_content = clean;
    require_full(swapped);
    auto report = AnalysisWorkflow::report_snapshot(pin.value().original, source);
    HDRSHOT_CHECK(report && !report.value().composed_hdr && !report.value().memory_reservation);
    require_full(report.value());
  }
  std::weak_ptr<const LinearSource> alias = source;
  pin.value() = {};
  HDRSHOT_CHECK(!resource.expired());
  source.reset();
  HDRSHOT_CHECK(alias.expired() && resource.expired());
}

void independent_window_budgets() {
  for (int width : {40, 18048}) {
    const bool tiled = width > 16384;
    const auto fresh = test::pinned_desktop(width, .5F, 4.F, false);
    const auto pixels = std::uint64_t(width) * 16U;
    const auto original = pixels * 16U;
    const auto peak = original + pixels * (48U + (tiled ? 32U : 96U)) +
                      std::uint64_t(width) * 192U;
    constexpr std::uint64_t viewport = 800U * 600U;
    const ImageWindowFootprint pin_cost{48, viewport, false};
    const ImageWindowFootprint analysis_cost{104, viewport, true};
    const auto pinned = tiled ? viewport * 32U : pixels * 48U;
    constexpr auto grids = sizeof(analysis::ResultData) + (512U * 256U + 384U * 384U) * 16U +
                           512U * 4U + 1024U * 20U;
    const auto analyzer = grids + (tiled ? viewport * 32U + pixels * 48U : pixels * 104U);
    const auto first_peak = peak + (pinned > (tiled ? 16U : 80U) * pixels
        ? pinned - (tiled ? 16U : 80U) * pixels : 0);
    auto task = fresh;
    HDRSHOT_CHECK(!ExportWorkflow::reserve(task, true, first_peak - 1, pin_cost));
    HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, first_peak, pin_cost).has_value());
    auto pin = AnalysisWorkflow::prepare(task, *make_cpu_analysis_port());
    HDRSHOT_CHECK(pin.has_value());
    expect_held(fresh, peak, first_peak);
    task = {};
    expect_held(fresh, peak, original + pinned);
    auto shot = pin.value().original;
    HDRSHOT_CHECK(!shot.memory_reservation);
    const auto shared = DesktopComposite::compact_source(shot);
    HDRSHOT_CHECK(shared && shared.value() == pin.value().input.source);
    HDRSHOT_CHECK(shared.value().owner_before(pin.value().input.source) ||
                  pin.value().input.source.owner_before(shared.value()));
    // A second window uses the same original but not the first window's
    // caches. No JPEG limit or re-upload applies to a compact original.
    shot.save_format = SaveFormat::ultra_hdr_jpeg;
    const auto two = original + pinned + analyzer;
    HDRSHOT_CHECK(!ExportWorkflow::reserve(shot, true, two - 1, analysis_cost));
    auto reservation = ExportWorkflow::reserve(shot, true, two, analysis_cost);
    HDRSHOT_CHECK(reservation && reservation.value() == analyzer);
    UnexpectedPreparation guard;
    auto second = AnalysisWorkflow::prepare(shot, guard, &guard);
    HDRSHOT_CHECK(second && !second.value().original.memory_reservation);
    HDRSHOT_CHECK(second.value().input.source == shared.value());
    HDRSHOT_CHECK(!AnalysisWorkflow::prepare(shot, guard, &guard));
    shot = {};
    expect_held(fresh, peak, two);

    std::array<ExportSnapshot, 4> requests;
    requests.fill(second.value().original);
    std::array<std::thread, 4> workers;
    std::barrier start(4);
    for (std::size_t i = 0; i < workers.size(); ++i) {
      workers[i] = std::thread([&, i] {
        start.arrive_and_wait();
        (void)ExportWorkflow::reserve(requests[i], true, two + analyzer, analysis_cost);
      });
    }
    for (auto& worker : workers) worker.join();
    HDRSHOT_CHECK(std::count_if(requests.begin(), requests.end(),
        [](const auto& request) { return bool(request.memory_reservation); }) == 1);
    expect_held(fresh, peak, two + analyzer);
    requests = {};
    auto active_frame = second.value().input;
    auto saved = second.value().original;
    pin.value() = {};
    second.value() = {};
    // The worker can finish after both windows have closed.
    expect_held(fresh, peak, original + analyzer);
    HDRSHOT_CHECK(active_frame.source->read_region({width / 2, 0, 1, 1}).value()[0] == 4.F);
    active_frame = {};
    expect_held(fresh, peak, original);
    saved.save_format = SaveFormat::png_display_p3_dual_range;
    HDRSHOT_CHECK(ExportWorkflow::prepare(saved).has_value());
  }
}

void uncharged_original_takes_its_first_ticket() {
  auto fresh = test::pinned_desktop(40, .5F, 4.F, false);
  auto uncharged = AnalysisWorkflow::prepare(fresh, *make_cpu_analysis_port());
  HDRSHOT_CHECK(uncharged.has_value());
  auto shot = uncharged.value().original;
  constexpr std::uint64_t pixels = 40U * 16U;
  constexpr std::uint64_t retained = pixels * 16U;
  constexpr std::uint64_t peak = pixels * (16U + 96U + 48U) + 40U * 192U;
  HDRSHOT_CHECK(ExportWorkflow::reserve(shot, true, pixels * 64U, ImageWindowFootprint{48, 0, false}).has_value());
  UnexpectedPreparation guard;
  auto pin = AnalysisWorkflow::prepare(shot, guard, &guard);
  HDRSHOT_CHECK(pin && pin.value().input.source == uncharged.value().input.source);
  shot = {};
  expect_held(fresh, peak, pixels * 64U);
  pin.value().input = {};
  expect_held(fresh, peak, retained);
  HDRSHOT_CHECK(ExportWorkflow::prepare(pin.value().original).has_value());
  pin.value() = {};
  expect_held(fresh, peak, 0);
}

void a_changed_format_needs_its_own_estimate() {
  auto shot = test::pinned_desktop(40, .5F, 4.F, false);
  shot.save_format = SaveFormat::png_display_p3_dual_range;
  auto size = ExportWorkflow::reserve(shot, false, 1U << 20);
  HDRSHOT_CHECK(size.has_value());
  auto jpeg = shot;
  jpeg.save_format = SaveFormat::ultra_hdr_jpeg;
  auto small = jpeg;
  HDRSHOT_CHECK(!ExportWorkflow::reserve(small, false, size.value() - 1));
  HDRSHOT_CHECK(!small.memory_reservation && jpeg.memory_reservation);
  auto oversized = jpeg;
  oversized.selection_plan.reset();
  oversized.selection.desktop_rect.width = 24577;
  HDRSHOT_CHECK(!ExportWorkflow::reserve(oversized, false, 1U << 30));
  HDRSHOT_CHECK(!oversized.memory_reservation);
  const auto combined = 2 * size.value() + 40U * 16U * (48U - 16U);
  HDRSHOT_CHECK(!ExportWorkflow::reserve(jpeg, false, combined - 1));
  HDRSHOT_CHECK(!jpeg.memory_reservation && shot.memory_reservation);
  auto revised = ExportWorkflow::reserve(jpeg, false, combined);
  HDRSHOT_CHECK(revised && revised.value() == combined - size.value());
  HDRSHOT_CHECK(jpeg.memory_reservation != shot.memory_reservation);
}

void retained_budget_failure_and_concurrency() {
  auto fresh = test::pinned_desktop(40, .5F, 4.F, false);
  constexpr std::uint64_t peak = 40U * 16U * (16U + 96U + 48U) + 40U * 192U;
  constexpr std::uint64_t retained = 40U * 16U * 16U;
  PreparedSourcePort executor;
  for (bool throw_allocation : {false, true}) {
    auto task = fresh;
    HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, peak).has_value());
    executor.fail_allocation = throw_allocation;
    HDRSHOT_CHECK(!AnalysisWorkflow::prepare(task, executor));
    expect_held(fresh, peak, peak - retained);
    HDRSHOT_CHECK(!ExportWorkflow::reserve(task, true, peak - 1));
    HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, peak).has_value());
    auto retry = AnalysisWorkflow::prepare(task, *make_cpu_analysis_port());
    HDRSHOT_CHECK(retry.has_value());
    task = {};
    expect_held(fresh, peak, retained);
    retry.value() = {};
    expect_held(fresh, peak, 0);
  }
  auto task = fresh;
  HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, peak).has_value());
  auto pin = AnalysisWorkflow::prepare(task, *make_cpu_analysis_port());
  HDRSHOT_CHECK(pin.has_value());
  // A duplicate of the input task must not produce two independently
  // allocated originals against the same reservation.
  HDRSHOT_CHECK(!AnalysisWorkflow::prepare(task, *make_cpu_analysis_port()));
  task = {};
  std::array<ExportSnapshot, 4> requests;
  requests.fill(fresh);
  std::barrier start(4);
  std::array<std::thread, 4> workers;
  for (std::size_t i = 0; i < workers.size(); ++i) {
    workers[i] = std::thread([&, i] {
      start.arrive_and_wait();
      (void)ExportWorkflow::reserve(requests[i], true, retained + 2 * peak - 1);
    });
  }
  for (auto& worker : workers) worker.join();
  HDRSHOT_CHECK(std::count_if(requests.begin(), requests.end(),
      [](const auto& r) { return bool(r.memory_reservation); }) == 1);
  expect_held(fresh, peak, retained + peak);
  requests = {};
  expect_held(fresh, peak, retained);
  // A second independent pin fits exactly. A third needs one more
  // original's worth of capacity, even after both workers have finished.
  task = fresh;
  HDRSHOT_CHECK(ExportWorkflow::reserve(task, true, retained + peak).has_value());
  auto second = AnalysisWorkflow::prepare(task, *make_cpu_analysis_port());
  HDRSHOT_CHECK(second && second.value().input.source != pin.value().input.source);
  task = {};
  expect_held(fresh, peak, 2 * retained);
  pin.value() = {};
  expect_held(fresh, peak, retained);
  second.value() = {};
  expect_held(fresh, peak, 0);
}

// Opt-in full-size test. Input displays are procedural so RSS measures the
// composite, codec or analysis working set independently of GPU capture storage.
void three_6k_displays(std::string_view route) {
  using Clock = std::chrono::steady_clock;
  auto start = Clock::now();
  auto checkpoint = [&](const char* stage) {
    std::cout << "18048x3384 " << stage << " "
              << std::chrono::duration<double>(Clock::now() - start).count() << "s" << std::endl;
    start = Clock::now();
  };
  Fixture f;
  f.add({-6016, 0, 6016, 3384}, 1, .25F);
  f.add({0, 0, 6016, 3384}, 1, 1.F, DisplayDynamicRange::sdr);
  f.add({6016, 0, 6016, 3384}, 1, 3.F);
  auto snapshot = f.select({-6016, 0}, {12032, 3384});
  HDRSHOT_CHECK(snapshot.selection_plan->size_px == (PixelSize{18048, 3384}));
  if (route == "--large-jpeg") {
    verify_jpeg(snapshot, true);
    checkpoint("Ultra_HDR_roundtrip");
    return;
  }
  if (route == "--large-png") {
    auto png = ExportWorkflow::prepare(snapshot);
    HDRSHOT_CHECK(png.has_value() && png.value().output_encoding.transfer == TransferFunction::pq);
    HDRSHOT_CHECK(test::metadata_u32(png.value().artifact.bytes, 16) == 18048);
    HDRSHOT_CHECK(test::metadata_u32(png.value().artifact.bytes, 20) == 3384);
    checkpoint("HDR_PNG");
    return;
  }
  auto backend = make_cpu_analysis_port();
  auto prepared = AnalysisWorkflow::prepare(snapshot, *backend);
  HDRSHOT_CHECK(prepared.has_value() && prepared.value().input.is_hdr);
  const auto& input = prepared.value().input;
  auto read = input.source->read_region({12031, 28, 2, 3});
  HDRSHOT_CHECK(read.has_value() && read.value()[0] == 1 && read.value()[20] == 3);
  checkpoint("compose");
  analysis::SourceView view;
  view.target_size = {1805, 339};
  view.scale = .1;
  auto thumbnail = render_tiled_viewport(input, view);
  HDRSHOT_CHECK(thumbnail.has_value());
  auto last = thumbnail.value().input.source->read_region({1803, 337, 1, 1});
  HDRSHOT_CHECK(last.has_value() && last.value()[0] == 3);
  checkpoint("viewport");
  analysis::Request request;
  request.revision = 1;
  request.samples = {{1, 12032, 29, 3, false}};
  auto result = backend->analyze(input, request);
  HDRSHOT_CHECK(result.has_value() && result.value()->valid_count == 18048ULL * 3384);
  HDRSHOT_CHECK_NEAR(result.value()->samples[0].mean.source_rgb_edr[0], 7./3, 1e-6);
  HDRSHOT_CHECK_NEAR(result.value()->mask_mean.source_rgb_edr[0], 4.25/3, 1e-6);
  checkpoint("statistics");
  request.samples[0].x = 0;
  ++request.revision;
  result = backend->analyze(input, request);
  HDRSHOT_CHECK(result.has_value() && result.value()->samples[0].mean.source_rgb_edr[0] == .25);
  checkpoint("move_sample");
  auto png = ExportWorkflow::prepare(prepared.value().original);
  HDRSHOT_CHECK(png.has_value() && png.value().output_encoding.transfer == TransferFunction::pq);
  HDRSHOT_CHECK(test::metadata_u32(png.value().artifact.bytes, 16) == 18048);
  checkpoint("original_PNG");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2) return hdrshot::test::run({{"T92 full-size three 6K displays", [argv] {
    three_6k_displays(argv[1]);
  }}});
  return hdrshot::test::run({
      {"T92 physical desktop offsets and an HDR peak at a band boundary", [] {
        test::check_physical_desktop_crop([](CanonicalFrameSegment&) {});
      }},
      {"T92 per-display HDR, replicated samples, AA, PNG, JPEG, analyzer and original", ownership_and_ranges},
      {"T92 pinned desktop reopens on a new analysis port", pinned_reanalysis},
      {"T92 pinned original skips probe and prepare, reports reclassify", pinned_original_contract},
      {"T92 stale pinned originals fail analysis and export", stale_pinned_original},
      {"T92 display-local previews cannot enter analysis or export", reject_display_preview},
      {"T92 three-screen coordinate oracle over five bands, fractional origin and AA", coordinate_oracle},
      {"T92 ink across real desktop gaps clips to source coverage", stroke_over_desktop_gap},
      {"T92 holes, read failure, cLLI and stale plans", holes_and_read_failures},
      {"T92 original budget follows the last source, including tiled reopens", retained_original_lifetime},
      {"T92 native source identity and charged versus uncharged exports", retained_original_exports},
      {"T92 independent window budgets share only the original", independent_window_budgets},
      {"T92 uncharged compact images retain their first reservation", uncharged_original_takes_its_first_ticket},
      {"T92 changed image formats cannot reuse a smaller ticket", a_changed_format_needs_its_own_estimate},
      {"T92 retained budget failure, retry and concurrent admission", retained_budget_failure_and_concurrency},
      {"T92 JPEG boundary round trips, PNG independence and memory queue", limits_and_budget}});
}

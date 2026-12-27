#include "application/desktop_composite.hpp"

#include "domain/annotation/annotation_compositing.hpp"
#include "domain/output/ultra_hdr_input_renderer.hpp"
#include "ports/analysis_port.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

namespace hdrshot {
namespace {
constexpr std::uint64_t kBandPixels = 512U * 1024U;
constexpr int kBandRows = 128;
constexpr std::uint64_t kOriginalPixelBytes = 16;
// A tiny source still opens a full vectorscope, waveform and histogram.
// Use their default grids as an estimate; zoom-dependent refinement, the
// driver's allocator and subsequent window resizes are not hard-limited.
constexpr std::uint64_t analyzer_grid_bytes() {
  constexpr analysis::ScopeOptions options{};
  constexpr auto density_cells = std::uint64_t(options.wave_width) * options.wave_height +
      std::uint64_t(options.vector_width) * options.vector_height;
  return sizeof(analysis::ResultData) + density_cells * (sizeof(std::uint32_t) + 3 * sizeof(float)) +
      options.wave_width * sizeof(float) + options.histogram_bins * (sizeof(std::uint64_t) + 3 * sizeof(float));
}
std::atomic<std::uint64_t> reserved_bytes{};

// Keep the budget and the executor's real source in the alias control block.
// The deleter runs at the last strong reference even if weak observers survive.
struct RetainedOriginal {
  std::uint64_t bytes{};
  LinearSourceRef source;
  void operator()(std::nullptr_t) noexcept {
    source.reset();
    reserved_bytes.fetch_sub(bytes);
  }
};

// Distinct deleter type: a workspace alone never proves that the shared
// original has already been charged.
struct RetainedWindow : RetainedOriginal {};

bool original_already_charged(const ExportSnapshot& snapshot) {
  if (!snapshot.composed_hdr.has_value()) return false;
  const auto source = DesktopComposite::compact_source(snapshot);
  if (!source) return false;
  // A composed flag alone says nothing about accounting. Verify the alias's
  // owner, its actual pointer and the exact charge before credit.
  const auto* held = std::get_deleter<RetainedOriginal>(source.value());
  const auto size = source.value()->size_px();
  return held && held->source == source.value() &&
         held->bytes / kOriginalPixelBytes == std::uint64_t(size.width) * std::uint64_t(size.height);
}

Error invalid(const char* reason, std::source_location origin = std::source_location::current()) {
  return {ErrorCode::invalid_input, "DesktopComposite", Retryability::after_user_action,
          {{"reason", reason}}, origin};
}

int band_height(int width) {
  return std::clamp(int(kBandPixels) / width, 1, kBandRows);
}

// The compact ROI owns only already-composited pixels. Neither the source
// displays nor a reference to the original annotation document survive it.
class BandedSource final : public LinearSource {
 public:
  explicit BandedSource(PixelSize dimensions) : size_(dimensions) {}
  PixelSize size_px() const override { return size_; }
  std::size_t byte_count() const override {
    return std::size_t(size_.width) * std::size_t(size_.height) * 16U;
  }
  Result<bool, Error> wait_until_ready() const override { return Result<bool, Error>::success(true); }
  Result<LinearFloatPixels, Error> read_region(PixelRect rect) const override try {
    using Out = Result<LinearFloatPixels, Error>;
    if (rect.empty() || rect.x < 0 || rect.y < 0 || rect.x > size_.width - rect.width ||
        rect.y > size_.height - rect.height) return Out::failure(invalid("invalid_band_region"));
    const auto stride = std::size_t(rect.width) * 4U;
    LinearFloatPixels result(stride * std::size_t(rect.height));
    const int rows = band_height(size_.width);
    for (int y = rect.y; y < rect.bottom(); ++y) {
      const auto& pixels = bands[std::size_t(y / rows)];
      const auto first = (std::size_t(y % rows) * std::size_t(size_.width) + std::size_t(rect.x)) * 4U;
      std::copy_n(pixels.data() + first, stride, result.data() + std::size_t(y - rect.y) * stride);
    }
    return Out::success(std::move(result));
  } catch (const std::bad_alloc&) {
    return Result<LinearFloatPixels, Error>::failure(invalid("image_memory_budget"));
  }

  std::vector<LinearFloatPixels> bands;

 private:
  PixelSize size_;
};

}  // namespace

struct ImageMemoryReservation {
  std::uint64_t bytes{};
  std::uint64_t original_bytes{};
  std::uint64_t window_bytes{};
  bool window_job{};
  mutable std::atomic<bool> claimed{};
  ~ImageMemoryReservation() {
    reserved_bytes.fetch_sub(bytes - (claimed.load() ? original_bytes + window_bytes : 0));
  }
};

Result<std::uint64_t, Error> ExportWorkflow::reserve(
    ExportSnapshot& snapshot, bool analysis_or_pin, std::uint64_t budget_bytes,
    std::optional<ImageWindowFootprint> window) try {
  using Out = Result<std::uint64_t, Error>;
  // Failed preflight must not keep a previous operation's ticket alive.
  // Other copies of that operation continue to own their original charge.
  auto prior = std::move(snapshot.memory_reservation);
  auto rejected = [] { return Out::failure(invalid("image_memory_budget")); };
  const auto rect = snapshot.selection.desktop_rect;
  if (!snapshot.frozen_desktop || rect.empty() ||
      (snapshot.selection_plan && snapshot.composed_hdr.has_value()) ||
      (snapshot.selection_plan && snapshot.selection_plan->canvas() != rect))
    return Out::failure(invalid("invalid_selection"));
  const bool jpeg = !analysis_or_pin && snapshot.save_format == SaveFormat::ultra_hdr_jpeg;
  if (jpeg && (rect.width > kUltraHdrMaximumDimension || rect.height > kUltraHdrMaximumDimension))
    return Out::failure(invalid("jpeg_dimension_limit"));
  if (prior && prior->claimed.load()) prior.reset();

  // Peak estimate includes the frozen batch, sampled band + native readback,
  // annotation materialization, and output retained while publication finishes.
  // Analysis allows for FP32 originals, staging, upload and working surfaces.
  // JPEG includes half input, SDR intent, gain map and codec/compressed buffers.
  const auto pixels = std::uint64_t(rect.width) * std::uint64_t(rect.height);
  std::uint64_t estimate = 0;
  auto add = [&](std::uint64_t count, std::uint64_t bytes) {
    if (count > (budget_bytes - estimate) / bytes) return false;
    estimate += count * bytes;
    return true;
  };
  const bool charged = original_already_charged(snapshot);
  if (!charged) {
    for (const auto& segment : snapshot.frozen_desktop->canonical_segments) {
      if (segment.size_px.width <= 0 || segment.size_px.height <= 0 ||
          !add(std::uint64_t(segment.size_px.width) * std::uint64_t(segment.size_px.height),
               segment.pixel_format == PixelFormat::rgba32_float ? kOriginalPixelBytes : 8U))
        return rejected();
    }
  }
  const bool tiled = needs_tiled_analysis({rect.width, rect.height});
  const bool reopening = analysis_or_pin && snapshot.composed_hdr.has_value();
  const bool window_job = analysis_or_pin && (snapshot.selection_plan || reopening);
  const auto before_window = estimate;
  if (window_job && window) {
    if (window->analyzer && !add(1, analyzer_grid_bytes())) return rejected();
    if (tiled) {
      // FP32 viewport + upload. Analysis also needs the CPU work band
      // (engine.cpp) including a 3-sigma halo for sigma <= 8 on each side.
      if (!add(window->viewport_pixels, 32U)) return rejected();
      if (window->analyzer) {
        const auto rows = std::min(rect.height, std::clamp(1048576 / rect.width, 1, 256) + 48);
        if (!add(std::uint64_t(rows) * std::uint64_t(rect.width), 48U)) return rejected();
      }
    } else if (window->native_bytes_per_pixel && !add(pixels, window->native_bytes_per_pixel)) {
      return rejected();
    }
  }
  const auto window_bytes = estimate - before_window;
  std::uint64_t original_bytes = 0;
  if (reopening) {
    if (!charged) {
      // A caller may supply a compact original produced outside a UI job.
      // Transfer its existing FP32 charge from the frozen segment, once.
      if (!DesktopComposite::compact_source(snapshot) || pixels > before_window / kOriginalPixelBytes)
        return Out::failure(invalid("invalid_compact_original"));
      original_bytes = pixels * kOriginalPixelBytes;
    }
  } else {
    // The old peak includes the working surfaces. Count the larger of that
    // allowance and the executor's retained footprint, never add them twice.
    const auto stride = analysis_or_pin ? (tiled ? 32U : 96U)
                                       : jpeg ? 48U : snapshot.selection_plan ? 16U : 32U;
    if (pixels > (budget_bytes - before_window) / stride) return rejected();
    if (analysis_or_pin && snapshot.selection_plan) original_bytes = pixels * kOriginalPixelBytes;
    if (original_bytes > budget_bytes - estimate) return rejected();
    estimate = std::max(estimate + original_bytes, before_window + pixels * stride);
    if (!add(std::uint64_t(rect.width), 192U) ||
        !add(std::uint64_t(rect.width) * std::uint64_t(std::min(rect.height, band_height(rect.width))), 48U))
      return rejected();
  }
  if (snapshot.annotation_render_plan) {
    for (const auto& layer : snapshot.annotation_render_plan->ordered_layers) {
      if (!add(layer.spans.size(), sizeof(CoverageSpan) + sizeof(AnnotationOwnedSpan))) return rejected();
      for (const auto& span : layer.spans)
        if (!add(span.coverage_u8.size(), 17U)) return rejected();
    }
  }
  if (prior) {
    if (prior->bytes == estimate && prior->original_bytes == original_bytes &&
        prior->window_bytes == window_bytes && prior->window_job == window_job) {
      snapshot.memory_reservation = std::move(prior);
      return Out::success(estimate);
    }
    // Changing format or destination on a copied snapshot cannot silently
    // reuse a smaller estimate. Any still-live copy keeps its own charge.
    prior.reset();
  }
  auto ticket = std::make_shared<ImageMemoryReservation>();
  auto used = reserved_bytes.load();
  do {
    if (used > budget_bytes - estimate) return rejected();
  } while (!reserved_bytes.compare_exchange_weak(used, used + estimate));
  ticket->bytes = estimate;
  ticket->original_bytes = original_bytes;
  ticket->window_bytes = window_bytes;
  ticket->window_job = window_job;
  snapshot.memory_reservation = std::move(ticket);
  return Out::success(estimate);
} catch (const std::bad_alloc&) {
  return Result<std::uint64_t, Error>::failure(invalid("image_memory_budget"));
}

Result<CompositeOriginalBudget, Error> CompositeOriginalBudget::claim(const ExportSnapshot& snapshot) {
  using Out = Result<CompositeOriginalBudget, Error>;
  CompositeOriginalBudget budget;
  const auto& ticket = snapshot.memory_reservation;
  if (!ticket) return Out::success(std::move(budget));
  const auto rect = snapshot.selection.desktop_rect;
  const bool needs_original = snapshot.selection_plan || !original_already_charged(snapshot);
  if (rect.empty() || !ticket->window_job ||
      (needs_original ? !ticket->original_bytes || ticket->original_bytes / kOriginalPixelBytes !=
           std::uint64_t(rect.width) * std::uint64_t(rect.height) : ticket->original_bytes != 0))
    return Out::failure(invalid("invalid_original_reservation"));
  // Allocate both owners before transferring any charge. An exception or a
  // concurrent duplicate leaves the original reservation intact.
  if (ticket->original_bytes) budget.owner_ = std::shared_ptr<void>(nullptr, RetainedOriginal{});
  if (ticket->window_bytes) budget.window_ = std::shared_ptr<void>(nullptr, RetainedWindow{});
  if (ticket->claimed.exchange(true))
    return Out::failure(invalid("invalid_original_reservation"));
  if (auto* held = std::get_deleter<RetainedOriginal>(budget.owner_)) held->bytes = ticket->original_bytes;
  if (auto* held = std::get_deleter<RetainedWindow>(budget.window_)) held->bytes = ticket->window_bytes;
  return Out::success(std::move(budget));
}

LinearSourceRef CompositeOriginalBudget::retain(LinearSourceRef source) {
  auto* held = std::get_deleter<RetainedOriginal>(owner_);
  if (!held) return source;
  held->source = std::move(source);
  return LinearSourceRef(std::move(owner_), held->source.get());
}

LinearSourceRef CompositeOriginalBudget::for_window(LinearSourceRef original) && {
  auto* held = std::get_deleter<RetainedWindow>(window_);
  if (!held) return original;
  held->source = std::move(original);
  return LinearSourceRef(std::move(window_), held->source.get());
}

AnnotationPixelPlan DesktopComposite::passthrough(PixelSize size) {
  AnnotationPixelPlan plan{0, size, {}, {}};
  plan.source_visible_spans.reserve(std::size_t(size.height));
  for (int y = 0; y < size.height; ++y) plan.source_visible_spans.push_back({y, 0, size.width});
  return plan;
}

Result<LinearSourceRef, Error> DesktopComposite::compact_source(const ExportSnapshot& snapshot) {
  using Out = Result<LinearSourceRef, Error>;
  const auto& desktop = snapshot.frozen_desktop;
  const auto rect = snapshot.selection.desktop_rect;
  const PixelSize size{rect.width, rect.height};
  const LogicalRect bounds{0, 0, double(rect.width), double(rect.height)};
  if (!snapshot.composed_hdr.has_value() || snapshot.selection_plan || !desktop ||
      desktop->canonical_segments.size() != 1 || desktop->desktop_bounds_points != bounds ||
      rect.x != 0 || rect.y != 0 || rect.width < 2 || rect.height < 2)
    return Out::failure(invalid("invalid_compact_original"));

  const auto& segment = desktop->canonical_segments.front();
  if (!segment.display_id.value || segment.display_id != snapshot.target_display_id ||
      segment.desktop_frame_points != bounds || segment.point_pixel_scale != 1 ||
      segment.size_px != size || segment.pixel_format != PixelFormat::rgba32_float ||
      segment.encoding.alpha != AlphaMode::opaque || !segment.linear_source ||
      segment.linear_source->size_px() != size)
    return Out::failure(invalid("invalid_compact_source"));
  auto view = FrameCropper::view(*desktop, snapshot.selection);
  if (!view || !view.value().valid_storage()) return Out::failure(invalid("invalid_compact_storage"));

  // Annotations are already in the FP32 samples. A stale layer or owned
  // span would apply coverage twice and invalidate the per-display decision.
  const auto revision = snapshot.annotations.revision;
  const auto& render = snapshot.annotation_render_plan;
  if (!snapshot.annotations.objects.empty() || !render || !render->ordered_layers.empty() || render->preview_owned ||
      render->source_document_revision != revision || render->source_selection_rect_px != rect ||
      render->output_size_px != size || render->scale.value() != 1)
    return Out::failure(invalid("stale_annotation_render_plan"));
  const auto& clean = snapshot.clean_content;
  if (!clean || clean->source != desktop || clean->display_id != segment.display_id ||
      !clean->owned.empty() || clean->content_revision != revision ||
      snapshot.clean_document_revision != revision)
    return Out::failure(invalid("stale_clean_content"));
  return Out::success(segment.linear_source);
}

Result<DesktopComposite, Error> DesktopComposite::open(
    const ExportSnapshot& snapshot, TextRasterizerPort* rasterizer) {
  using Out = Result<DesktopComposite, Error>;
  DesktopComposite composite;
  composite.desktop_ = snapshot.frozen_desktop;
  if (!composite.desktop_) return Out::failure(invalid("missing_frozen_desktop"));
  auto layout = DesktopLayout::from(*composite.desktop_);
  if (!layout) return Out::failure(layout.error());
  composite.layout_ = std::move(layout.value());
  const auto rect = snapshot.selection.desktop_rect;
  if (snapshot.composed_hdr.has_value()) {
    auto source = compact_source(snapshot);
    if (!source) return Out::failure(source.error());
    auto plan = composite.layout_.select({0, 0}, {double(rect.width), double(rect.height)},
                                         snapshot.selection.revision);
    if (!plan) return Out::failure(plan.error());
    composite.plan_ = std::move(plan.value());
    composite.composed_hdr_ = snapshot.composed_hdr;
    composite.annotations_ = passthrough(composite.size());
    return Out::success(std::move(composite));
  }
  if (!snapshot.selection_plan || snapshot.clean_content ||
      snapshot.selection_plan->revision != snapshot.selection.revision ||
      snapshot.selection_plan->canvas() != rect)
    return Out::failure(invalid("invalid_desktop_snapshot"));
  const auto& proposed = *snapshot.selection_plan;
  std::vector<DesktopClip> clips;
  for (const auto& piece : proposed.pieces) clips.push_back({piece.display_id, piece.bounds});
  auto plan = composite.layout_.restore(clips, proposed.bounds, proposed.revision);
  if (!plan || plan.value() != proposed) return Out::failure(invalid("stale_selection_plan"));
  composite.plan_ = std::move(plan.value());
  auto render = snapshot.annotation_render_plan;
  if (!render) {
    auto built = AnnotationRenderPlanner::build(snapshot.annotations, rect, proposed.scale, rasterizer);
    if (!built) return Out::failure(built.error());
    render = std::make_shared<AnnotationRenderPlan>(std::move(built.value()));
  }
  if (render->preview_owned || render->source_document_revision != snapshot.annotations.revision ||
      render->source_selection_rect_px != rect || render->output_size_px != composite.size())
    return Out::failure(invalid("stale_annotation_render_plan"));
  auto annotations = AnnotationRenderPlanner::build_pixel_plan(*render);
  if (!annotations) return Out::failure(annotations.error());
  if (!AnnotationPixelPlanValidator::valid(annotations.value()))
    return Out::failure(invalid("invalid_pixel_ownership"));
  composite.annotations_ = std::move(annotations.value());
  return Out::success(std::move(composite));
}

Result<CanonicalFrameView, Error> DesktopComposite::band(
    int first_y, CompositeStatistics* statistics, double white_nits) const {
  using Out = Result<CanonicalFrameView, Error>;
  if (first_y < 0 || first_y >= size().height) return Out::failure(invalid("invalid_band"));
  const int width = size().width;
  const int rows = std::min(band_height(width), size().height - first_y);
  const int end_y = first_y + rows;
  const auto count = std::size_t(width) * std::size_t(rows);
  CanonicalFrameView out{plan_.frame_id, plan_.display_generation, plan_.revision,
                        {0, first_y, width, rows}, {width, rows}, plan_.scale,
                        {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0},
                        DisplayDynamicRange::unknown, {}, LinearFloatPixels(count * 4U)};
  auto offset = [&](int x, int y) {
    return std::size_t(y - first_y) * std::size_t(width) + std::size_t(x);
  };

  // A positive AA coverage is annotation-owned even if the underlying
  // highlight remains partly visible. Background holes are a third owner.
  enum class Owner : std::uint8_t { background, source, ink, edge, resolved };
  std::vector<Owner> owners(count, Owner::background);
  const auto& spans = annotations_.annotation_owned_spans;
  auto first_span = std::lower_bound(spans.begin(), spans.end(), first_y,
      [](const auto& span, int y) { return span.y < y; });
  for (auto it = first_span; it != spans.end() && it->y < end_y; ++it) {
    for (int x = 0; x < it->length; ++x) {
      const auto index = offset(it->x + x, it->y);
      owners[index] = !it->edge_samples.empty() && it->edge_samples[std::size_t(x)][3] > 0
          ? Owner::edge : Owner::ink;
    }
  }

  for (const auto& piece : plan_.pieces) {
    const auto& dst = piece.destination_px;
    const int top = std::max(first_y, dst.y), bottom = std::min(end_y, dst.bottom());
    if (top >= bottom) continue;
    const auto& display = *layout_.find(piece.display_id);
    const auto first = plan_.sample(display, {dst.x, top});
    const auto last = plan_.sample(display, {dst.right() - 1, bottom - 1});
    const PixelRect source_rect{first.x, first.y, last.x - first.x + 1, last.y - first.y + 1};
    auto view = FrameCropper::view_display(*desktop_, piece.display_id, {plan_.revision, source_rect});
    if (!view) return Out::failure(view.error());
    const auto encoding = view.value().encoding;
    if (encoding.primaries != ColorPrimaries::display_p3 ||
        (encoding.transfer != TransferFunction::linear && encoding.transfer != TransferFunction::extended_srgb) ||
        encoding.source_reference_white_nits != 0)
      return Out::failure(invalid("unsupported_source_encoding"));
    auto region = FrameCropper::read_cpu_region(view.value());
    if (!region) return Out::failure(region.error());
    const auto sampled = FrameCropper::view(region.value());
    const bool probe = statistics && !composed_hdr_ &&
        sampled.display_dynamic_range != DisplayDynamicRange::sdr;
    std::vector<std::size_t> columns(std::size_t(dst.width), 0);
    for (int x = dst.x; x < dst.right(); ++x)
      columns[std::size_t(x - dst.x)] = std::size_t(plan_.sample(display, {x, top}).x - first.x) * 4U;
    for (int y = top; y < bottom; ++y) {
      const auto row = std::size_t(plan_.sample(display, {dst.x, y}).y - first.y) * sampled.row_stride_samples;
      for (int x = dst.x; x < dst.right(); ++x) {
        const auto index = offset(x, y);
        auto& owner = owners[index];
        if (owner == Owner::ink) {
          owner = Owner::resolved;
          continue;
        }
        const auto from = row + columns[std::size_t(x - dst.x)];
        auto* target = out.rgba_float.data() + index * 4U;
        if (!sampled.rgba_float.empty()) {
          std::copy_n(sampled.rgba_float.data() + from, 3, target);
          if (!std::isfinite(target[0]) || !std::isfinite(target[1]) || !std::isfinite(target[2]))
            return Out::failure(invalid("non_finite_source"));
        } else {
          for (std::size_t c = 0; c < 3; ++c) {
            auto value = sampled.sample(from + c);
            if (!value) return Out::failure(value.error());
            target[c] = ExtendedP3Mapper::source_linear(value.value(), encoding.transfer);
          }
        }
        if (owner == Owner::edge) {
          owner = Owner::resolved;
          continue;
        }
        owner = Owner::source;
        if (!statistics) continue;
        ++statistics->fit.source_visible_pixel_count;
        const float peak = std::max({0.F, target[0], target[1], target[2]});
        statistics->visible_peak = std::max(statistics->visible_peak, double(peak));
        if (probe) {
          statistics->fit.scanned_component_count += 3;
          if (source_requires_hdr(peak, sampled.capture_sdr_tolerance)) statistics->fit.fits_sdr = false;
        }
      }
    }
  }
  for (auto it = first_span; it != spans.end() && it->y < end_y; ++it) {
    for (int x = 0; x < it->length; ++x) {
      const auto index = offset(it->x + x, it->y);
      // A stroke may cross a real gap or a hole in the restored mask. Ink
      // there has no display backing. Clip it to the same mask as the source.
      if (owners[index] != Owner::resolved) {
        owners[index] = Owner::background;
        continue;
      }
      const auto ink = annotation_linear_sample(*it, std::size_t(x));
      auto* pixel = out.rgba_float.data() + index * 4U;
      for (std::size_t c = 0; c < 3; ++c)
        pixel[c] = ink[c] + ink[3] * std::max(0.F, pixel[c]);
      if (statistics) ++statistics->fit.skipped_annotation_pixel_count;
    }
  }
  if (statistics && composed_hdr_) statistics->fit.fits_sdr = !*composed_hdr_;
  for (std::size_t i = 0; i < count; ++i) {
    auto* pixel = out.rgba_float.data() + i * 4U;
    pixel[3] = 1;
    if (!statistics) continue;
    if (owners[i] == Owner::background) ++statistics->background_pixels;
    if (white_nits > 0)
      accumulate_content_light(statistics->light,
          std::min(10000.F, std::max({0.F, pixel[0], pixel[1], pixel[2]}) * float(white_nits)));
  }
  return Out::success(std::move(out));
}

Result<LinearSourceRef, Error> DesktopComposite::freeze(CompositeStatistics& statistics) const {
  using Out = Result<LinearSourceRef, Error>;
  auto result = std::make_shared<BandedSource>(size());
  for (int y = 0; y < size().height;) {
    auto section = band(y, &statistics);
    if (!section) return Out::failure(section.error());
    y += section.value().size_px.height;
    result->bands.emplace_back(std::move(section.value().rgba_float));
  }
  return Out::success(std::move(result));
}

Result<LinearDisplayP3HalfImage, Error> DesktopComposite::jpeg() const {
  using Out = Result<LinearDisplayP3HalfImage, Error>;
  if (size().width > kUltraHdrMaximumDimension || size().height > kUltraHdrMaximumDimension)
    return Out::failure(invalid("jpeg_dimension_limit"));
  LinearDisplayP3HalfImage input;
  input.size_px = size();
  input.rgba_half.reserve(std::size_t(size().width) * std::size_t(size().height) * 4U);
  CompositeStatistics statistics;
  CpuUltraHdrInputRenderer renderer;
  for (int y = 0; y < size().height;) {
    auto section = band(y, &statistics);
    if (!section) return Out::failure(section.error());
    const auto view = FrameCropper::view(section.value());
    const auto plan = passthrough(view.size_px);
    auto half = renderer.render({&view, &plan, kUltraHdrReferenceWhiteNits});
    if (!half) return Out::failure(half.error());
    input.rgba_half.insert(input.rgba_half.end(), half.value().rgba_half.begin(), half.value().rgba_half.end());
    input.maximum_linear_component = std::max(input.maximum_linear_component, half.value().maximum_linear_component);
    y += view.size_px.height;
  }
  input.source_visible_maximum_linear_component = std::min(statistics.visible_peak, input.maximum_linear_component);
  input.composed_hdr = !statistics.fit.fits_sdr;
  return Out::success(std::move(input));
}

}  // namespace hdrshot

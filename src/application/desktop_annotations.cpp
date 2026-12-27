#include "application/desktop_annotations.hpp"
#include "domain/annotation/annotation_geometry.hpp"
#include "domain/annotation/annotation_render_plan.hpp"
#include "domain/color/extended_p3_mapper.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace hdrshot {
namespace {
bool contains(PixelRect r, PixelRect a) {
  return a.x>=r.x && a.y>=r.y && a.right()<=r.right() && a.bottom()<=r.bottom();
}

bool transform(AnnotationObject& o, AnnotationGrid grid) {
  if (o.grid == grid) return true;
  const double ratio = grid.scale/o.grid.scale;
  const double dx = (o.grid.x-grid.x)*grid.scale;
  const double dy = (o.grid.y-grid.y)*grid.scale;
  bool valid = true;
  auto point = [&](PixelPoint p) -> PixelPoint {
    const auto x = p.x*ratio+dx, y = p.y*ratio+dy;
    if (std::abs(x)>std::numeric_limits<int>::max()/2 ||
        std::abs(y)>std::numeric_limits<int>::max()/2) {
      valid = false;
      return {};
    }
    return {int(std::lround(x)), int(std::lround(y))};
  };
  const auto b = o.bounds;
  auto start = point({b.x,b.y}), end = point({b.right(),b.bottom()});
  if (!valid) return false;
  o.bounds = {start.x,start.y,std::max(1,end.x-start.x),std::max(1,end.y-start.y)};
  if (auto& arrow = o.arrow_geometry) {
    arrow->start = point(arrow->start);
    arrow->end = point(arrow->end);
  }
  if (auto& brush = o.brush_geometry) {
    brush->origin_x = brush->origin_x*ratio+dx;
    brush->origin_y = brush->origin_y*ratio+dy;
    brush->scale_x *= ratio;
    brush->scale_y *= ratio;
    auto bounds = brush_geometry_bounds(*brush);
    if (!bounds) return false;
    o.bounds = bounds.value();
  }
  if (is_rotatable(o)) {
    auto rebase = [ratio](double coord,double delta,int extent,int& origin) {
      const double local=coord*ratio+delta-extent*.5;
      origin=int(std::floor(local));
      return local-origin;
    };
    o.transform.offset_x=rebase(b.x+b.width*.5+o.transform.offset_x,dx,o.bounds.width,o.bounds.x);
    o.transform.offset_y=rebase(b.y+b.height*.5+o.transform.offset_y,dy,o.bounds.height,o.bounds.y);
  }
  o.grid = grid;
  return valid && valid_geometry(o);
}

// Check actual coverage, not the bounding box of an oblique arrow crossing
// a desktop corner. The extra margin lets the rasterizer expose clipped tips.
Result<bool,Error> fits(const AnnotationObject& o, PixelRect clip, const std::vector<PixelRect>& allowed,
          double ui_scale, TextRasterizerPort* text, bool preserve) {
  using Check=Result<bool,Error>;
  const auto shape = is_rotatable(o) ? shape_pixel_bounds(o) : o.bounds;
  // Only a previously visible stroke may keep its clipped end caps.
  if (o.brush_geometry) {
    if (!brush_centerline_inside(*o.brush_geometry,clip)) return Check::success(false);
  } else if (!contains(clip,shape)) return Check::success(false);
  if (preserve) return Check::success(true);
  const auto density = o.fixed_pixels_per_dip>0 ? o.fixed_pixels_per_dip : ui_scale;
  const auto scale = AnnotationScale::from(density);
  if (!scale) return Check::failure(scale.error());
  const auto padding = o.kind==AnnotationKind::text ? 0 :
      int(std::ceil(stroke_margin(o,scale.value())))+2;
  if (clip.width > std::numeric_limits<int>::max()-2*padding ||
      clip.height > std::numeric_limits<int>::max()-2*padding) return Check::success(false);
  const PixelRect expanded{clip.x-padding,clip.y-padding,
                           clip.width+2*padding,clip.height+2*padding};
  auto plan = AnnotationRenderPlanner::build({0,{o},{},false,false},expanded,density,text);
  if (!plan) return Check::failure(plan.error());
  for (const auto& layer : plan.value().ordered_layers) {
    for (const auto& span : layer.spans) {
      int x = span.x+expanded.x, y = span.y+expanded.y;
      const auto end = x+int(span.length());
      while (x<end) {
        auto tile = std::find_if(allowed.begin(),allowed.end(),[&](PixelRect r){
          return x>=r.x && x<r.right() && y>=r.y && y<r.bottom();
        });
        if (tile!=allowed.end()) x=std::min(end,tile->right());
        else if (span.coverage_at(std::size_t(x++-expanded.x-span.x))) return Check::success(false);
      }
    }
  }
  return Check::success(true);
}
}  // namespace

Result<bool,Error> project_desktop_annotations(AnnotationDocument& document, AnnotationGrid grid,
                                 PixelRect clip, std::vector<PixelRect> allowed,
                                 double ui_scale, TextRasterizerPort* text, std::vector<ObjectId> preserved) {
  return document.set_grid(grid,[grid,clip,allowed=std::move(allowed),ui_scale,text,
                                 preserved=std::move(preserved)](AnnotationObject& object){
    // Objects authored in this grid use ordinary clipping (including brush
    // end caps). Let the real render transaction report any raster failure.
    if (object.grid==grid) return Result<bool,Error>::success(true);
    if (!transform(object,grid)) return Result<bool,Error>::success(false);
    const bool preserve=std::find(preserved.begin(),preserved.end(),object.id)!=preserved.end();
    return fits(object,clip,allowed,ui_scale,text,preserve);
  });
}

namespace {
bool native_grid(const SelectionPlan& plan, const DesktopDisplay& display,
                 const SelectionPiece& piece) {
  const auto src = piece.source_px, dst = piece.destination_px;
  if (src.width != dst.width || src.height != dst.height) return false;
  // At equal density SelectionPlan::sample applies a constant integer offset.
  if (display.scale_x == plan.scale && display.scale_y == plan.scale) return true;
  // A short piece at another density may still have equal extents. Check
  // both axes independently without building a pixel grid.
  for (int x = 0; x < dst.width; ++x)
    if (plan.sample(display, {dst.x + x, dst.y}).x != src.x + x) return false;
  for (int y = 0; y < dst.height; ++y)
    if (plan.sample(display, {dst.x, dst.y + y}).y != src.y + y) return false;
  return true;
}

struct PreviewRun {
  const CoverageSpan* span;
  std::size_t layer;
  int left, right;
};

struct PreviewSample {
  std::array<float, 4> rgba{0, 0, 0, 1};  // premultiplied RGB and residual source weight
  std::size_t owner{};  // One-based layer index. Zero means untouched.
  bool opaque{};
};

struct DisplayCell {
  std::array<double, 4> sum{};
  std::uint64_t hits{};
  std::size_t owner{};
  bool solid{true};

  void add(const PreviewSample& sample) {
    solid = solid && sample.opaque && (!owner || owner == sample.owner);
    owner = std::max(owner, sample.owner);
    ++hits;
    for (std::size_t c = 0; c < 4; ++c) sum[c] += sample.rgba[c];
  }

  void append(std::vector<AnnotationOwnedSpan>& owned, int x, int y,
              std::uint64_t total, const AnnotationCoverageLayer& layer) const {
    // Unmarked output positions contribute a whole source sample. Do not
    // round this average back to 8-bit coverage or blend the source here.
    const bool constant = solid && hits == total;
    if (owned.empty() || owned.back().y != y || owned.back().x + owned.back().length != x ||
        owned.back().object_id != layer.object_id || owned.back().color_srgb_rgb != layer.color_srgb_rgb ||
        owned.back().edge_samples.empty() != constant)
      owned.push_back({y, x, 0, layer.object_id, layer.color_srgb_rgb});
    auto& out = owned.back();
    ++out.length;
    if (!constant) {
      const auto count = double(total);
      out.edge_samples.push_back({float(sum[0] / count), float(sum[1] / count),
          float(sum[2] / count), float((sum[3] + double(total - hits)) / count)});
      out.preview_unmarked_weights.push_back(float(double(total - hits) / count));
    }
  }
};

std::vector<AnnotationOwnedSpan> reduce_preview(
    const SelectionPlan& plan, const DesktopDisplay& display,
    const SelectionPiece& piece, const AnnotationRenderPlan& render) {
  const auto src = piece.source_px, dst = piece.destination_px;
  // Keep only references to the intersecting spans, in document order.
  // The intermediate linear colors occupy one output row and one source row.
  std::vector<std::vector<PreviewRun>> rows(std::size_t(dst.height));
  std::vector<std::array<float, 3>> colors;
  for (const auto& layer : render.ordered_layers) {
    colors.push_back(ExtendedP3Mapper::annotation_linear_display_p3(layer.color_srgb_rgb));
    for (const auto& span : layer.spans) {
      if (span.y < dst.y || span.y >= dst.bottom()) continue;
      const int left = std::max(span.x, dst.x);
      const int right = std::min(span.x + int(span.length()), dst.right());
      if (left < right)
        rows[std::size_t(span.y - dst.y)].push_back({&span, colors.size() - 1, left, right});
    }
  }

  std::vector<int> columns(std::size_t(dst.width)), counts(std::size_t(src.width));
  for (int x = dst.x; x < dst.right(); ++x) {
    const int local = plan.sample(display, {x, dst.y}).x - src.x;
    columns[std::size_t(x - dst.x)] = local;
    ++counts[std::size_t(local)];
  }
  std::vector<PreviewSample> line(std::size_t(dst.width));
  std::vector<DisplayCell> cells(std::size_t(src.width));
  std::vector<std::size_t> touched;
  std::vector<AnnotationOwnedSpan> owned;
  for (int y = dst.y; y < dst.bottom();) {
    const int source_y = plan.sample(display, {dst.x, y}).y;
    const int first = y;
    int start = src.width, end = 0;
    do {
      for (const auto& run : rows[std::size_t(y - dst.y)]) {
        for (int x = run.left; x < run.right; ++x) {
          const auto coverage = run.span->coverage_at(std::size_t(x - run.span->x));
          if (!coverage) continue;
          const auto index = std::size_t(x - dst.x);
          auto& sample = line[index];
          if (!sample.owner) touched.push_back(index);
          apply_annotation_coverage(sample.rgba, colors[run.layer], float(coverage) / 255.F);
          sample.owner = run.layer + 1;
          sample.opaque = coverage == 255;
        }
      }
      for (auto index : touched) {
        const int column = columns[index];
        cells[std::size_t(column)].add(line[index]);
        start = std::min(start, column);
        end = std::max(end, column + 1);
        line[index] = {};
      }
      touched.clear();
      ++y;
    } while (y < dst.bottom() && plan.sample(display, {dst.x, y}).y == source_y);

    for (int x = start; x < end; ++x) {
      auto& cell = cells[std::size_t(x)];
      if (!cell.hits) continue;
      const auto total = std::uint64_t(y - first) * std::uint64_t(counts[std::size_t(x)]);
      cell.append(owned, src.x + x, source_y, total, render.ordered_layers[cell.owner - 1]);
      cell = {};
    }
  }
  return owned;
}
}  // namespace

std::shared_ptr<const AnnotationRenderPlan> desktop_preview_coverage(
    const SelectionPlan& plan,const DesktopDisplay& display,const AnnotationRenderPlan& render) {
  const auto* piece=plan.find(display.display_id);
  if (!piece || render.ordered_layers.empty()) return {};
  const auto src=piece->source_px, dst=piece->destination_px;
  auto result=std::make_shared<AnnotationRenderPlan>(
      render.source_document_revision,PixelSize{src.width,src.height},
      std::vector<AnnotationCoverageLayer>{},src,render.scale);
  if (!native_grid(plan, display, *piece)) {
    auto owned = reduce_preview(plan, display, *piece, render);
    if (owned.empty()) return {};
    result->preview_owned = std::make_shared<const std::vector<AnnotationOwnedSpan>>(std::move(owned));
    return result;
  }

  // At native density, clipping retains opaque intervals and shared AA storage.
  for (const auto& layer:render.ordered_layers) {
    AnnotationCoverageLayer out{layer.object_id,layer.kind,{},layer.color_srgb_rgb,{},layer.raster_identity};
    for (const auto& span:layer.spans) {
      if (span.y<dst.y || span.y>=dst.bottom()) continue;
      const auto left=std::max(span.x,dst.x),right=std::min(span.x+int(span.length()),dst.right());
      if (left>=right) continue;
      auto clipped=span.slice(std::size_t(left-span.x),std::size_t(right-left));
      if (!clipped.is_opaque() && std::none_of(clipped.coverage_u8.begin(), clipped.coverage_u8.end(),
                                             [](auto alpha) { return alpha != 0; })) continue;
      clipped.x-=dst.x;
      clipped.y-=dst.y;
      out.spans.push_back(std::move(clipped));
    }
    if (out.spans.empty()) continue;
    int left=src.width,right=0;
    for (const auto& span:out.spans) {
      left=std::min(left,span.x);
      right=std::max(right,span.x+int(span.length()));
    }
    out.bounds_px={left,out.spans.front().y,right-left,out.spans.back().y-out.spans.front().y+1};
    result->ordered_layers.push_back(std::move(out));
  }
  if (result->ordered_layers.empty()) return {};
  return result;
}
}  // namespace hdrshot

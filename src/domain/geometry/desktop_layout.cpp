#include "domain/geometry/desktop_layout.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace hdrshot {
namespace {

Error invalid(const char* reason, std::source_location origin = std::source_location::current()) {
  return {ErrorCode::invalid_input, "DesktopLayout", Retryability::never, {{"reason", reason}}, origin};
}

double right(const LogicalRect& r) { return r.x + r.width; }
double bottom(const LogicalRect& r) { return r.y + r.height; }

bool valid(const LogicalRect& r) {
  return std::isfinite(r.x) && std::isfinite(r.y) &&
      std::isfinite(right(r)) && std::isfinite(bottom(r)) &&
      right(r) > r.x && bottom(r) > r.y;
}

LogicalRect intersect(const LogicalRect& a, const LogicalRect& b) {
  const double x = std::max(a.x, b.x), y = std::max(a.y, b.y);
  return {x, y, std::min(right(a), right(b)) - x, std::min(bottom(a), bottom(b)) - y};
}

LogicalRect unite(const LogicalRect& a, const LogicalRect& b) {
  const double x = std::min(a.x, b.x), y = std::min(a.y, b.y);
  return {x, y, std::max(right(a), right(b)) - x, std::max(bottom(a), bottom(b)) - y};
}

bool coincident(int a, int b, int) { return a == b; }

bool coincident(double a, double b, double span) {
  // Reconstructing x + width can lose precision across a signed desktop
  // origin. Include the span in the error bound even near a seam at zero.
  const double magnitude = std::max({1., std::abs(a), std::abs(b), span});
  return std::abs(a - b) <= 8 * std::numeric_limits<double>::epsilon() * magnitude;
}

template<class Rect>
bool shares_edge(const Rect& a, const Rect& b) {
  return ((coincident(a.x + a.width, b.x, a.width) || coincident(b.x + b.width, a.x, b.width)) &&
          std::max(a.y, b.y) < std::min(a.y + a.height, b.y + b.height)) ||
         ((coincident(a.y + a.height, b.y, a.height) || coincident(b.y + b.height, a.y, b.height)) &&
          std::max(a.x, b.x) < std::min(a.x + a.width, b.x + b.width));
}

// The first pixel center on or after an edge belongs to its right/bottom.
std::optional<int> edge(double value) {
  const double index = std::ceil(value - 0.5);
  if (!std::isfinite(index) || index < 0 || index > std::numeric_limits<int>::max()) return {};
  return static_cast<int>(index);
}

template<class T>
const T* by_id(const std::vector<T>& items, DisplayId id) {
  const auto found = std::find_if(items.begin(), items.end(),
      [id](const auto& item) { return item.display_id == id; });
  return found == items.end() ? nullptr : &*found;
}

}  // namespace

DesktopPoint DesktopDisplay::to_desktop(DesktopPoint pt) const {
  return {bounds.x + pt.x / scale_x, bounds.y + pt.y / scale_y};
}

DesktopPoint DesktopDisplay::to_local(DesktopPoint pt) const {
  return {(pt.x - bounds.x) * scale_x, (pt.y - bounds.y) * scale_y};
}

const SelectionPiece* SelectionPlan::find(DisplayId id) const { return by_id(pieces, id); }

bool SelectionPlan::edge_connected() const {
  if (pieces.size() < 2) return !pieces.empty();
  std::vector<bool> seen(pieces.size());
  std::vector<std::size_t> reached{0};
  seen[0] = true;
  for (std::size_t i = 0; i < reached.size(); ++i) {
    const auto& a = pieces[reached[i]];
    for (std::size_t j = 0; j < pieces.size(); ++j) {
      const auto& b = pieces[j];
      if (seen[j] || !shares_edge(a.bounds, b.bounds) ||
          !shares_edge(a.destination_px, b.destination_px)) continue;
      seen[j] = true;
      reached.push_back(j);
    }
  }
  return reached.size() == pieces.size();
}

DesktopPoint SelectionPlan::to_canvas(DesktopPoint pt) const {
  return {(pt.x - bounds.x) * scale, (pt.y - bounds.y) * scale};
}

DesktopPoint SelectionPlan::to_desktop(DesktopPoint pt) const {
  return {bounds.x + pt.x / scale, bounds.y + pt.y / scale};
}

PixelPoint SelectionPlan::sample(const DesktopDisplay& display, PixelPoint pt) const {
  // Keep the display origin in output pixels. At equal density the offset
  // is constant: dividing each centre by e.g. 1.875 and multiplying it back
  // can duplicate one source column and skip the next at an integer edge.
  auto axis = [&](double start, double origin, int index, double density, int count) {
    const double offset = (start - origin) * scale;
    const double cell = density == scale
        ? std::floor(offset + 0.5) + index
        : std::floor((offset + (index + 0.5)) * density / scale);
    return static_cast<int>(std::clamp(cell, 0.0, static_cast<double>(count - 1)));
  };
  return {axis(bounds.x, display.bounds.x, pt.x, display.scale_x, display.size_px.width),
          axis(bounds.y, display.bounds.y, pt.y, display.scale_y, display.size_px.height)};
}

Result<DesktopLayout, Error> DesktopLayout::from(const FrozenDesktop& desktop) {
  using Output = Result<DesktopLayout, Error>;
  if (desktop.canonical_segments.empty()) return Output::failure(invalid("empty_desktop"));
  DesktopLayout layout{desktop.frame_id, desktop.display_generation, {},
                       desktop.canonical_segments.front().desktop_origin_in_pixels};
  for (const auto& segment : desktop.canonical_segments) {
    auto bounds = segment.desktop_frame_points;
    const auto size = segment.size_px;
    if (layout.desktop_origin_in_pixels) {
      bounds.width = size.width;
      bounds.height = size.height;
    }
    if (!valid(bounds) || size.width <= 0 || size.height <= 0 ||
        !(segment.point_pixel_scale > 0) || !std::isfinite(segment.point_pixel_scale) ||
        segment.desktop_origin_in_pixels != layout.desktop_origin_in_pixels ||
        !segment.display_id.value || layout.find(segment.display_id))
      return Output::failure(invalid("invalid_display"));
    for (const auto& prior : layout.displays)
      if (valid(intersect(prior.bounds, bounds)))
        return Output::failure(invalid("ambiguous_display_overlap"));
    const double sx = size.width / bounds.width, sy = size.height / bounds.height;
    if (!std::isfinite(sx) || !std::isfinite(sy) || sx <= 0 || sy <= 0)
      return Output::failure(invalid("invalid_display_density"));
    layout.displays.push_back({segment.display_id, bounds, size, sx, sy,
                               segment.point_pixel_scale, segment.display_identity});
  }
  std::sort(layout.displays.begin(), layout.displays.end(),
            [](const auto& a, const auto& b) { return a.display_id < b.display_id; });
  return Output::success(std::move(layout));
}

const DesktopDisplay* DesktopLayout::find(DisplayId id) const { return by_id(displays, id); }

const DesktopDisplay* DesktopLayout::hit(DesktopPoint pt) const {
  for (const auto& display : displays) {
    const auto& r = display.bounds;
    if (pt.x >= r.x && pt.x < right(r) && pt.y >= r.y && pt.y < bottom(r)) return &display;
  }
  return nullptr;
}

double DesktopLayout::distance_dip(DesktopPoint a, DesktopPoint b) const {
  if (std::tie(a.x, a.y) > std::tie(b.x, b.y)) std::swap(a, b);
  const double dx = b.x - a.x, dy = b.y - a.y;
  const double length = std::hypot(dx, dy);
  if (!desktop_origin_in_pixels || length == 0) return length;
  std::vector<double> cuts{0, 1};
  auto cut = [&](double pos, double start, double delta) {
    if (delta == 0) return;
    const double t = (pos - start) / delta;
    if (t > 0 && t < 1) cuts.push_back(t);
  };
  for (const auto& d : displays) {
    cut(d.bounds.x, a.x, dx);
    cut(right(d.bounds), a.x, dx);
    cut(d.bounds.y, a.y, dy);
    cut(bottom(d.bounds), a.y, dy);
  }
  std::sort(cuts.begin(), cuts.end());
  const auto* start = hit(a);
  const auto* end = hit(b);
  const double gap_scale = std::max(start ? start->ui_scale : 1., end ? end->ui_scale : 1.);
  double fraction = 0;
  for (std::size_t i = 1; i < cuts.size(); ++i) {
    const double mid = (cuts[i - 1] + cuts[i]) * 0.5;
    const auto* d = hit({a.x + dx * mid, a.y + dy * mid});
    fraction += (cuts[i] - cuts[i - 1]) / (d ? d->ui_scale : gap_scale);
  }
  return length * fraction;
}

Result<SelectionPlan, Error> DesktopLayout::select(
    DesktopPoint a, DesktopPoint b, SelectionRevision revision) const {
  LogicalRect requested{std::min(a.x, b.x), std::min(a.y, b.y),
                        std::abs(b.x - a.x), std::abs(b.y - a.y)};
  std::vector<DesktopClip> clips;
  for (const auto& display : displays) clips.push_back({display.display_id, display.bounds});
  return restore(clips, requested, revision);
}

Result<SelectionPlan, Error> DesktopLayout::resize(
    const SelectionPlan& base, LogicalRect requested, SelectionRevision revision) const {
  using Output = Result<SelectionPlan, Error>;
  if (base.frame_id != frame_id || base.display_generation != display_generation || base.pieces.empty())
    return Output::failure(invalid("invalid_resize_base"));
  if (requested == base.bounds) {
    auto original = base;
    original.revision = revision;
    return Output::success(std::move(original));
  }
  std::vector<DesktopClip> clips;
  for (const auto& display : displays) {
    const auto previous = intersect(base.bounds, display.bounds);
    auto allowed = display.bounds;
    if (const auto* piece = base.find(display.display_id)) {
      // Moving an outer edge may extend its incident pieces. Edges inside
      // the old frame delimit masked content, even when dragging outwards.
      const auto& r = piece->bounds;
      const double x = coincident(r.x, previous.x, previous.width) ? allowed.x : r.x;
      const double y = coincident(r.y, previous.y, previous.height) ? allowed.y : r.y;
      const double x1 = coincident(right(r), right(previous), previous.width) ? right(allowed) : right(r);
      const double y1 = coincident(bottom(r), bottom(previous), previous.height) ? bottom(allowed) : bottom(r);
      allowed = {x, y, x1 - x, y1 - y};
    } else if (valid(previous)) {
      // An omitted screen intersecting the old frame is masked, even if the
      // old sampling phase happened to put no centers in that intersection.
      continue;
    }
    clips.push_back({display.display_id, allowed});
  }
  auto resized = restore(clips, requested, revision);
  if (resized && !resized.value().edge_connected())
    return Output::failure(invalid("disconnected_resize"));
  return resized;
}

Result<SelectionPlan, Error> DesktopLayout::restore(
    const std::vector<DesktopClip>& clips, std::optional<LogicalRect> requested,
    SelectionRevision revision) const {
  using Output = Result<SelectionPlan, Error>;
  if (requested && !valid(*requested)) return Output::failure(invalid("invalid_selection"));
  std::vector<DesktopClip> hits;
  for (const auto& clip : clips) {
    const auto* display = find(clip.display_id);
    if (!display || !valid(clip.bounds)) continue;
    auto rect = intersect(clip.bounds, display->bounds);
    if (requested) rect = intersect(rect, *requested);
    if (!valid(rect)) continue;
    if (by_id(hits, clip.display_id)) return Output::failure(invalid("duplicate_selection_piece"));
    hits.push_back({clip.display_id, rect});
  }
  auto max_density = [&](const auto& parts) {
    double scale = 0;
    for (const auto& part : parts) {
      const auto* display = find(part.display_id);
      scale = std::max({scale, display->scale_x, display->scale_y});
    }
    return scale;
  };
  while (!hits.empty()) {
    auto frame = hits.front().bounds;
    for (const auto& hit : hits) frame = unite(frame, hit.bounds);
    if (requested) frame = *requested;
    const double scale = max_density(hits);
    const auto w = edge(frame.width * scale), h = edge(frame.height * scale);
    if (!w || !h || *w < 2 || *h < 2 ||
        static_cast<std::uint64_t>(*w) * static_cast<std::uint64_t>(*h) >
            std::numeric_limits<std::size_t>::max() / 16U)
      return Output::failure(invalid("invalid_canvas_size"));
    SelectionPlan plan{frame_id, display_generation, revision, frame, scale, {*w, *h}, {}};
    std::vector<DesktopClip> kept;
    for (const auto& part : hits) {
      const auto& r = part.bounds;
      const auto x0 = edge((r.x - frame.x) * scale), y0 = edge((r.y - frame.y) * scale);
      // A common translation can move the reconstructed far edge to either
      // side of a half pixel. Reuse the frame's phase for coincident ends.
      const auto x1 = coincident(right(r), right(frame), frame.width)
          ? w : edge((right(r) - frame.x) * scale);
      const auto y1 = coincident(bottom(r), bottom(frame), frame.height)
          ? h : edge((bottom(r) - frame.y) * scale);
      if (!x0 || !y0 || !x1 || !y1 || *x1 > *w || *y1 > *h)
        return Output::failure(invalid("invalid_piece_bounds"));
      if (*x0 >= *x1 || *y0 >= *y1) continue;
      const auto* display = find(part.display_id);
      const auto first = plan.sample(*display, {*x0, *y0});
      const auto last = plan.sample(*display, {*x1 - 1, *y1 - 1});
      plan.pieces.push_back({
          part.display_id, r,
          {first.x, first.y, last.x - first.x + 1, last.y - first.y + 1},
          {*x0, *y0, *x1 - *x0, *y1 - *y0}, *x0 == 0, *y0 == 0, *x1 == *w, *y1 == *h});
      kept.push_back(part);
    }
    if (kept.size() == hits.size()) return Output::success(std::move(plan));
    // A high-density sliver with no output centers must not change scale or
    // leave a spurious last column when the remaining grid becomes coarser.
    if (max_density(kept) < scale) requested.reset();
    hits = std::move(kept);
  }
  return Output::failure(invalid("no_visible_display_pixels"));
}

}  // namespace hdrshot

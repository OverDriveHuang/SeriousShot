#include "platform/cpu/cpu_analysis_port.hpp"

#include <algorithm>
#include <cmath>

namespace hdrshot {
namespace {
// Destination spans whose source footprint fits in one bounded tile. The
// inverse map always uses the original viewport, including fractional pans.
struct AxisSpan {
  int first{}, last{}, low{}, high{};
};
std::vector<AxisSpan> spans(int count, int extent, float origin, float scale, int limit) {
  std::vector<AxisSpan> result;
  for (int p = 0; p < count; ++p) {
    const float source = (float(p) + .5F - origin) / scale;
    if (source < 0 || source >= float(extent)) continue;
    const int sample = int(source);
    if (result.empty() || sample - result.back().low >= limit)
      result.push_back({p, p, sample, sample});
    result.back().last = p + 1;
    result.back().high = sample;
  }
  return result;
}
} // namespace

Result<TiledViewport, Error> render_tiled_viewport(
    const analysis::Input& input, const analysis::SourceView& view) try {
  using namespace analysis;
  using namespace analysis_math;
  using Out = Result<TiledViewport, Error>;
  if (!input.source || !valid_source_view(view))
    return Out::failure(analysis_error("invalid_source_view"));
  const auto size = input.source->size_px(), target = view.target_size;
  if (size.width <= 0 || size.height <= 0)
    return Out::failure(analysis_error("invalid_source_dimensions"));
  const auto columns = spans(target.width, size.width, float(view.offset_x), float(view.scale), 1024);
  const auto rows = spans(target.height, size.height, float(view.offset_y), float(view.scale), 256);
  constexpr float surround = .005700625F;
  FloatImage output(std::size_t(target.width) * std::size_t(target.height),
                    {surround, surround, surround, 1.F});
  for (auto row : rows) for (auto column : columns) {
    const int halo = view.false_color ? 0 : 1;
    const int left = std::max(0, column.low - halo), top = std::max(0, row.low - halo);
    const PixelRect roi{left, top,
        std::min(size.width - 1, column.high + halo) - left + 1,
        std::min(size.height - 1, row.high + halo) - top + 1};
    LinearFloatPixels source;
    FloatImage work;
    if (view.false_color) {
      auto tile = read_work_tile(*input.source, roi, view.settings);
      if (!tile) return Out::failure(tile.error());
      work = std::move(tile.value().work);
    } else {
      auto read = input.source->read_region(roi);
      if (!read) return Out::failure(read.error());
      if (read.value().size() != std::size_t(roi.width) * std::size_t(roi.height) * 4U)
        return Out::failure(analysis_error("invalid_tile_storage"));
      source = std::move(read.value());
    }
    auto index = [&](int x, int y) {
      return std::size_t(y - roi.y) * std::size_t(roi.width) + std::size_t(x - roi.x);
    };
    auto pixel = [&](int x, int y) {
      x = std::clamp(x, 0, size.width - 1);
      y = std::clamp(y, 0, size.height - 1);
      const float* p = source.data() + index(x, y) * 4U;
      auto color = a3(p[0], p[1], p[2]);
      if (!finite3(color)) return a3(.35F, 0, .35F);
      return is_hdr(view.settings.working_space) ? color : clip3(color, 1);
    };
    auto mix = [](A3 a, A3 b, float t) { return add3(scale3(a, 1 - t), scale3(b, t)); };
    for (int y = row.first; y < row.last; ++y) {
      const float py = (float(y) + .5F - float(view.offset_y)) / float(view.scale);
      for (int x = column.first; x < column.last; ++x) {
        const float px = (float(x) + .5F - float(view.offset_x)) / float(view.scale);
        A3 color;
        if (view.false_color) {
          const auto& w = work[index(int(px), int(py))];
          color = w[3] > 0 ? false_color_rgb(dot3(
              y_coefficients(working_gamut(unsigned(view.settings.working_space))),
              a3(w[0], w[1], w[2]))) : a3(.35F, 0, .35F);
        } else {
          const int lx = int(std::floor(px - .5F)), ly = int(std::floor(py - .5F));
          const float fx = px - .5F - float(lx), fy = py - .5F - float(ly);
          color = mix(mix(pixel(lx, ly), pixel(lx + 1, ly), fx),
                      mix(pixel(lx, ly + 1), pixel(lx + 1, ly + 1), fx), fy);
        }
        if (!contains(view.mask, px, py)) color = scale3(color, float(view.mask_outside_factor));
        output[std::size_t(y) * std::size_t(target.width) + std::size_t(x)] = {color.x, color.y, color.z, 1};
      }
    }
  }
  auto source = make_cpu_analysis_source(target, std::move(output));
  if (!source) return Out::failure(source.error());
  auto result = TiledViewport{input, view};
  result.input.source = std::move(source.value());
  result.view.offset_x = result.view.offset_y = 0;
  result.view.scale = 1;
  result.view.false_color = false;
  result.view.mask = {};
  return Out::success(std::move(result));
} catch (const std::bad_alloc&) {
  return Result<TiledViewport, Error>::failure(analysis::analysis_error("viewport_allocation_failed"));
}
} // namespace hdrshot

#pragma once
#include "domain/analysis/engine.hpp"
#include "ports/analysis_port.hpp"
namespace hdrshot {
struct TiledViewport {
  analysis::Input input;
  analysis::SourceView view;
};
// Resolves only the viewport in Linear P3. The native presenter still owns
// the operation overlay and the target display's output transformation.
[[nodiscard]] Result<TiledViewport, Error> render_tiled_viewport(
    const analysis::Input& input, const analysis::SourceView& view);

std::shared_ptr<AnalysisPort> make_cpu_analysis_port();
Result<LinearSourceRef, Error>
make_cpu_analysis_source(PixelSize size, analysis::FloatImage pixels);
} // namespace hdrshot

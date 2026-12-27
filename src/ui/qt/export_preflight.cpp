#include "ui/qt/export_preflight.hpp"

#include "application/export_workflow.hpp"
#include "platform/physical_memory.hpp"
#include "ports/analysis_port.hpp"
#include "ports/diagnostics_port.hpp"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QScreen>
#include <algorithm>

namespace hdrshot {

std::optional<QString> export_preflight_error(
    ExportSnapshot& snapshot, UiCommand command, DiagnosticsPort* diagnostics,
    const char* subsystem) {
  const auto total = physical_memory_bytes();
  const auto budget = total ? total / 2 : (2ULL << 30);
  const bool analyzer = command == UiCommand::analyze;
  const bool analysis_or_pin = analyzer || command == UiCommand::pin_screenshot;
  const auto size = snapshot.selection.desktop_rect;
  std::optional<ImageWindowFootprint> window;
  if (analysis_or_pin && (snapshot.selection_plan || snapshot.composed_hdr.has_value())) {
    window = ImageWindowFootprint{native_window_bytes_per_pixel(analyzer), 0, analyzer};
    if (needs_tiled_analysis({size.width, size.height})) {
      // The window can move to any monitor. Budget a viewport on the
      // largest target, without charging an entire multi-monitor canvas.
      for (const auto* screen : QGuiApplication::screens()) {
        const QSize pixels = screen->size() * screen->devicePixelRatio();
        if (!pixels.isEmpty())
          window->viewport_pixels = std::max(window->viewport_pixels,
              std::uint64_t(pixels.width()) * std::uint64_t(pixels.height()));
      }
      if (!window->viewport_pixels) window->viewport_pixels = 1280U * 720U;
    }
  }
  const auto check = ExportWorkflow::reserve(snapshot, analysis_or_pin, budget, window);
  if (check) return std::nullopt;
  record_diagnostic_failure(diagnostics, subsystem, check.error());
  if (!analysis_or_pin && snapshot.save_format == SaveFormat::ultra_hdr_jpeg &&
      std::max(size.width, size.height) > kUltraHdrMaximumDimension) {
    //% "Image %1 × %2 exceeds the JPEG limit of %3 px per side. Reduce the selection or use PNG."
    return qtTrId("capture.export.jpeg_limit").arg(size.width).arg(size.height).arg(kUltraHdrMaximumDimension);
  }
  //% "Insufficient memory for %1 × %2. Wait for other saves to finish or reduce the selection."
  return qtTrId("capture.export.memory_limit").arg(size.width).arg(size.height);
}

}  // namespace hdrshot

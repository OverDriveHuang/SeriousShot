#pragma once
#include "ports/export_pixel_processor_port.hpp"
#include "ports/ultra_hdr_ports.hpp"
#include "ports/clean_composition_port.hpp"
#include <cstdint>
#include <memory>
struct ID3D11Device;
namespace hdrshot {
std::shared_ptr<CleanCompositionPort> windows_clean_composition();
class WindowsD3DExportPixelProcessor final : public ExportPixelProcessorPort, public UltraHdrInputRendererPort {
 public:
  static Result<std::unique_ptr<WindowsD3DExportPixelProcessor>,Error> create();
  ~WindowsD3DExportPixelProcessor() override;
  // Cumulative D3D index uploads, including the four-byte empty binding.
  std::uint64_t annotation_index_bytes() const;
  Result<ExportPixelProcessResult,Error> process(const ExportPixelProcessRequest& request) override;
  Result<LinearDisplayP3HalfImage,Error> render(const UltraHdrInputRenderRequest& request) override;
 private:
  // Only the export tests can install a per-processor fault probe.
  friend struct WindowsD3DExportTestAccess;
  using DeviceProbe = std::int32_t (*)(void*, ID3D11Device*, bool creating);
  void set_probe_for_testing(void* context, DeviceProbe probe);
  static bool device_lost(std::int32_t failure, std::int32_t removed_reason) noexcept;
  struct Impl;
  explicit WindowsD3DExportPixelProcessor(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
}  // namespace hdrshot

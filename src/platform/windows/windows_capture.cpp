#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_capture_diagnostics.hpp"
#include "platform/windows/windows_capture_operations.hpp"
#include "platform/windows/windows_display_mode.hpp"
#include "platform/windows/windows_gpu_source.hpp"
#include "platform/windows/windows_icc_transform.hpp"
#include "ports/diagnostics_port.hpp"
#include "ports/export_ports.hpp"

#include <windows.h>
#include <winternl.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <shellscalingapi.h>
#include <icm.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include "application/capture_inflight_diagnostics.hpp"
#include "platform/windows/windows_capture_native_calls.hpp"
#include <filesystem>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace hdrshot {
namespace {
namespace capture = winrt::Windows::Graphics::Capture;
namespace directx = winrt::Windows::Graphics::DirectX;
namespace metadata = winrt::Windows::Foundation::Metadata;
// Projected static methods and get_activation_factory<Class, Interface>() cache
// agile factories beyond a worker's final CoUninitialize. Obtain an owned local
// factory instead, and release it inside the apartment that made the call.
template<class Class, class Interface>
auto windows_uncached_capture_factory() {
  winrt::hresult_error error;
  auto factory=winrt::try_get_activation_factory<Class,Interface>(error);
  if(!factory) throw error;
  return factory;
}
Error capture_error(const char* reason, std::optional<HRESULT> hr = {},
    std::source_location origin = std::source_location::current()) {
  return windows_capture_error(reason, hr, origin);
}
std::string utf8(const wchar_t* s) { return winrt::to_string(s); }
using Apartment = WindowsCaptureApartment;
using OperationKey = std::pair<std::uint64_t, std::uint64_t>;
using BorderlessAccess = WindowsBorderlessAccess;
using AccessSource = BorderlessAccess::Source;
BorderlessAccess borderless_capture_access() {
  // The optional access prompt is made once per process only when the method
  // exists. A denial or absent API never blocks capture.
  static const BorderlessAccess result=[] {
    try {
      const auto factory=windows_capture_call("GraphicsCaptureAccess.GetActivationFactory", [] {
        return windows_uncached_capture_factory<capture::GraphicsCaptureAccess,capture::IGraphicsCaptureAccessStatics>(); });
      auto access=windows_capture_call("GraphicsCaptureAccess.RequestAccessAsync", [&] {
        return factory.RequestAccessAsync(capture::GraphicsCaptureAccessKind::Borderless); });
      const auto status=windows_capture_call("GraphicsCaptureAccess.wait_for", [&] {
        return access.wait_for(std::chrono::seconds(30)); });
      if(status==winrt::Windows::Foundation::AsyncStatus::Error) {
        // GetResults rethrows the operation's real error; Error is not timeout.
        (void)windows_capture_call("GraphicsCaptureAccess.GetResults", [&] { return access.GetResults(); });
        return BorderlessAccess{false, static_cast<std::uint32_t>(status), "bordered_fallback",
            {}, AccessSource::async_status};
      }
      if(status!=winrt::Windows::Foundation::AsyncStatus::Completed) {
        if(status==winrt::Windows::Foundation::AsyncStatus::Started) {
          windows_capture_call("GraphicsCaptureAccess.Cancel", [&] { access.Cancel(); });
          return BorderlessAccess{false, WAIT_TIMEOUT, "bordered_fallback", {}, AccessSource::timeout};
        }
        return BorderlessAccess{false, static_cast<std::uint32_t>(status), "bordered_fallback",
            {}, AccessSource::async_status};
      }
      const auto permission=windows_capture_call("GraphicsCaptureAccess.GetResults", [&] { return access.GetResults(); });
      const bool granted=permission==winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus::Allowed;
      return BorderlessAccess{granted, static_cast<std::uint32_t>(permission),
          granted ? "available" : "bordered_fallback", {}, AccessSource::capability};
    } catch(const WindowsCaptureCallFailure& e) {
      return BorderlessAccess{false, static_cast<std::uint32_t>(e.native_code), "bordered_fallback",
          e.error, FAILED(e.native_code) ? AccessSource::hresult : AccessSource::exception};
    }
  }();
  return result;
}
const char* mode_name(const std::uint32_t value) {
  switch (value) {
    case 0: return "legacy";
    case 1: return "sdr_acm";
    case 2: return "hdr";
    default: return "unknown";
  }
}
std::string target_token(const WindowsDisplayInfo& display) {
  std::ostringstream out;
  out << std::hex << std::setfill('0') << std::setw(8)
      << static_cast<std::uint32_t>(display.target_adapter_high)
      << std::setw(8) << display.target_adapter_low << "_t" << std::dec << display.target_id;
  return out.str();
}
void record_mode_facts(DiagnosticsPort* diagnostics, const WindowsDisplayInfo& display) {
  const auto id = std::to_string(display.snapshot.id.value);
  const auto code = std::to_string(display.mode_query_code);
  record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.mode_detected", "success",
      {{"displayId", id}, {"api", display.mode_query_source}, {"nativeCode", code},
       {"returnedSpace", mode_name(display.detected_mode)}});
  record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.mode_effective", "success",
      {{"displayId", id}, {"api", display.mode_query_source}, {"nativeCode", code},
       {"returnedSpace", mode_name(display.advanced_color_mode)},
       {"reason", display.mode_fallback_reason}});
  record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.identity", "success",
      {{"displayId", id}, {"source", target_token(display)}});
  record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.info2_flags", "success",
      {{"displayId", id}, {"nativeCode", std::to_string(display.mode_query_flags)},
       {"returnedSpace", std::to_string(display.mode_raw_active)}});
}
}

std::uint32_t windows_build_number() {
  using RtlVersion = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
  const auto fn = reinterpret_cast<RtlVersion>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
  RTL_OSVERSIONINFOW version{};
  version.dwOSVersionInfoSize = sizeof(version);
  return fn && fn(&version) == 0 ? version.dwBuildNumber : 0;
}

Result<WindowsCaptureCapabilityPlan, Error> windows_check_capture_runtime_capabilities(
    DiagnosticsPort* diagnostics) {
  using Out = Result<WindowsCaptureCapabilityPlan, Error>;
  // CoInitializeEx returns RPC_E_CHANGED_MODE on an existing STA, in which
  // case this helper uses that apartment without balancing an unowned init.
  Apartment apartment;
  if (FAILED(apartment.hr) && apartment.hr != RPC_E_CHANGED_MODE) {
    auto error = capture_error("wgc_apartment_unavailable", apartment.hr, apartment.origin);
    error.safe_context["api"] = "CoInitializeEx";
    record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
        "failure", {}, &error, true);
    return Out::failure(error);
  }
  try {
    const auto pool_name = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
    const auto session_factory=windows_capture_call("GraphicsCaptureSession.GetActivationFactory", [] {
      return windows_uncached_capture_factory<capture::GraphicsCaptureSession,capture::IGraphicsCaptureSessionStatics>(); });
    metadata::IApiInformationStatics metadata_factory{nullptr};
    const auto has_free_threaded_pool=[&] {
      metadata_factory=windows_capture_call("ApiInformation.GetActivationFactory", [] {
        return windows_uncached_capture_factory<metadata::ApiInformation,metadata::IApiInformationStatics>(); });
      return windows_capture_call("ApiInformation.IsMethodPresent", [&] {
        return metadata_factory.IsMethodPresent(pool_name,L"CreateFreeThreaded"); });
    };
    if (!windows_capture_call("GraphicsCaptureSession.IsSupported", [&] {
          return session_factory.IsSupported(); }) || !has_free_threaded_pool()) {
      const auto error = capture_error("wgc_unsupported");
      record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
          "failure", {{"api", "wgc_free_threaded"}}, &error, true);
      return Out::failure(error);
    }
    const auto session_name = L"Windows.Graphics.Capture.GraphicsCaptureSession";
    const bool cursor_present = windows_capture_call("ApiInformation.IsPropertyPresent", [&] {
      return metadata_factory.IsPropertyPresent(session_name, L"IsCursorCaptureEnabled"); });
    const bool border_present = windows_capture_call("ApiInformation.IsPropertyPresent", [&] {
      return metadata_factory.IsPropertyPresent(session_name, L"IsBorderRequired"); });
    const bool border_access_present = windows_capture_call("ApiInformation.IsTypePresent", [&] {
      return metadata_factory.IsTypePresent(L"Windows.Graphics.Capture.GraphicsCaptureAccess"); }) &&
        windows_capture_call("ApiInformation.IsMethodPresent", [&] {
          return metadata_factory.IsMethodPresent(
              L"Windows.Graphics.Capture.GraphicsCaptureAccess", L"RequestAccessAsync"); });
    const auto plan = windows_plan_capture_capabilities(
        cursor_present, border_present, border_access_present);
    if (!plan.can_exclude_cursor) {
      const auto error = capture_error("cursor_exclusion_unavailable");
      record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
          "failure", {{"api", "wgc_cursor"}}, &error, true);
      return Out::failure(error);
    }
    record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
        "success", {{"api", "wgc_free_threaded"}, {"reason", "available"},
        {"cursor", "exclusion_available"},
        {"osVersion", std::to_string(windows_build_number())}});
    record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
        "success", {{"api", "wgc_border"},
        {"reason", plan.may_request_borderless ? "optional_available" : "bordered_fallback"}});
    return Out::success(plan);
  } catch (const WindowsCaptureCallFailure& e) {
    const auto& error = e.error;
    record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.capability",
        "failure", {}, &error, true);
    return Out::failure(error);
  }
}

namespace {
Result<std::string, Error> configured_icc_path(const std::string& device_name) {
  using Out = Result<std::string, Error>;
  const auto name = winrt::to_hstring(device_name);
  DISPLAY_DEVICEW monitor{};
  monitor.cb = sizeof(monitor);
  // WCS identifies a monitor by its device key, not the GDI source name.
  if (!EnumDisplayDevicesW(name.c_str(), 0, &monitor, EDD_GET_DEVICE_INTERFACE_NAME)) {
    auto error = capture_error("legacy_profile_device_missing");
    error.safe_context["api"] = "EnumDisplayDevicesW";
    return Out::failure(std::move(error));
  }
  const auto failed = [](const char* api, DWORD code,
      std::source_location origin = std::source_location::current()) {
    auto error = capture_error("legacy_profile_unavailable", HRESULT_FROM_WIN32(code), origin);
    error.safe_context["api"] = api;
    error.safe_context["nativeCode"] = std::to_string(code);
    return Out::failure(std::move(error));
  };
  BOOL per_user = FALSE;
  if (!WcsGetUsePerUserProfiles(monitor.DeviceKey, CLASS_MONITOR, &per_user))
    return failed("WcsGetUsePerUserProfiles", GetLastError());
  const auto scope = per_user ? WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER
                             : WCS_PROFILE_MANAGEMENT_SCOPE_SYSTEM_WIDE;
  DWORD bytes = 0;
  // This is a device default, not the device-independent RGB working space.
  if (!WcsGetDefaultColorProfileSize(scope, monitor.DeviceKey, CPT_ICC,
      CPST_NONE, 0, &bytes))
    return failed("WcsGetDefaultColorProfileSize", GetLastError());
  if (bytes < sizeof(wchar_t) || bytes > 1024 * 1024 || bytes % sizeof(wchar_t))
    return Out::failure(capture_error("legacy_profile_name_invalid"));
  std::vector<wchar_t> profile(bytes / sizeof(wchar_t) + 1);
  if (!WcsGetDefaultColorProfile(scope, monitor.DeviceKey, CPT_ICC,
      CPST_NONE, 0, bytes, profile.data()))
    return failed("WcsGetDefaultColorProfile", GetLastError());
  std::filesystem::path path(profile.data());
  if (path.is_relative()) {
    DWORD directory_bytes = 32768 * sizeof(wchar_t);
    std::vector<wchar_t> directory(directory_bytes / sizeof(wchar_t));
    if (!GetColorDirectoryW(nullptr, directory.data(), &directory_bytes))
      return failed("GetColorDirectoryW", GetLastError());
    path = std::filesystem::path(directory.data()) / path;
  }
  return Out::success(utf8(path.c_str()));
}

Result<std::string, Error> dc_default_icc_path(const std::string& device_name) {
  using Out = Result<std::string, Error>;
  const auto failed = [](const char* api, DWORD code,
      std::source_location origin = std::source_location::current()) {
    auto error = capture_error("legacy_profile_unavailable",
        code ? std::optional<HRESULT>{HRESULT_FROM_WIN32(code)} : std::nullopt, origin);
    error.safe_context["api"] = api;
    if (code) error.safe_context["nativeCode"] = std::to_string(code);
    return Out::failure(std::move(error));
  };
  const auto name = winrt::to_hstring(device_name);
  const auto dc = CreateDCW(L"DISPLAY", name.c_str(), nullptr, nullptr);
  if (!dc) {
    // CreateDCW does not promise an extended error code.
    auto error = capture_error("legacy_profile_dc_unavailable");
    error.safe_context["api"] = "CreateDCW";
    return Out::failure(std::move(error));
  }
  struct DcOwner { HDC value; ~DcOwner() { DeleteDC(value); } } owner{dc};
  DWORD characters = 0;
  if (!GetICMProfileW(dc, &characters, nullptr)) {
    const auto code = GetLastError();
    if (code != ERROR_INSUFFICIENT_BUFFER) return failed("GetICMProfileW.size", code);
  }
  if (characters < 2 || characters > 1024 * 1024)
    return Out::failure(capture_error("legacy_profile_name_invalid"));
  std::vector<wchar_t> profile(characters + 1);
  if (!GetICMProfileW(dc, &characters, profile.data()))
    return failed("GetICMProfileW", GetLastError());
  if (!profile.front()) return Out::failure(capture_error("legacy_profile_name_invalid"));
  return Out::success(utf8(profile.data()));
}

using ActivePaths = Result<std::vector<WindowsTargetPath>, Error>;
ActivePaths active_target_paths(DiagnosticsPort* diagnostics) {
  UINT32 path_count = 0, mode_count = 0;
  LONG config_result = ERROR_INSUFFICIENT_BUFFER;
  std::optional<Error> config_error;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  for (int attempt = 0; attempt < 3 && config_result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
    const auto sizes = windows_capture_status("GetDisplayConfigBufferSizes", [&] {
      return GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count); });
    config_result = sizes.value;
    if (config_result != ERROR_SUCCESS) {
      config_error = sizes.error("query_display_config", HRESULT_FROM_WIN32(config_result));
      break;
    }
    paths.resize(path_count); modes.resize(mode_count);
    const auto queried = windows_capture_status("QueryDisplayConfig", [&] {
      return QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr); });
    config_result = queried.value;
    if (config_result != ERROR_SUCCESS)
      config_error = queried.error("query_display_config", HRESULT_FROM_WIN32(config_result));
  }
  if (config_result != ERROR_SUCCESS) {
    return ActivePaths::failure(config_error.value_or(capture_error("query_display_config")));
  }
  paths.resize(path_count);
  std::vector<WindowsTargetPath> target_paths;
  target_paths.reserve(paths.size());
  for (const auto& path : paths) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
        path.sourceInfo.adapterId, path.sourceInfo.id};
    const auto source_result = windows_capture_status("DisplayConfigGetDeviceInfo.SOURCE_NAME", [&] {
      return DisplayConfigGetDeviceInfo(&source.header); });
    if (source_result.value != ERROR_SUCCESS) {
      auto error = source_result.error("display_source_name", HRESULT_FROM_WIN32(source_result.value));
      record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "display.source_name", "failure", {}, &error, true);
    }
    target_paths.push_back({path.sourceInfo.adapterId.LowPart,
        path.sourceInfo.adapterId.HighPart, path.sourceInfo.id, path.targetInfo.id,
        source_result.value == ERROR_SUCCESS ? utf8(source.viewGdiDeviceName) : std::string{},
        path.targetInfo.adapterId.LowPart, path.targetInfo.adapterId.HighPart});
  }
  return ActivePaths::success(std::move(target_paths));
}

WindowsModeChoice read_target_mode(const WindowsTargetPath& path, bool target_dxgi_hdr) {
  DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 color{};
  color.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2, sizeof(color),
      {path.target_adapter_low, path.target_adapter_high}, path.target_id};
  const auto status = DisplayConfigGetDeviceInfo(&color.header);
  return windows_choose_display_mode({static_cast<std::uint32_t>(status),
      static_cast<std::uint32_t>(color.activeColorMode), color.value, target_dxgi_hdr});
}

Result<std::vector<WindowsDisplayInfo>, Error> enumerate_display_state(
    DiagnosticsPort* diagnostics, std::uintptr_t only_monitor, bool recording = false) {
  try {
    winrt::com_ptr<IDXGIFactory1> factory;
    windows_capture_call("CreateDXGIFactory1", [&] {
      winrt::check_hresult(CreateDXGIFactory1(winrt::guid_of<IDXGIFactory1>(), factory.put_void())); });
    std::vector<WindowsDisplayInfo> displays;
    for (UINT a = 0;; ++a) {
      winrt::com_ptr<IDXGIAdapter1> adapter;
      const auto adapter_hr = windows_capture_call("IDXGIFactory.EnumAdapters1", [&] {
        const auto hr = factory->EnumAdapters1(a, adapter.put());
        if (hr != DXGI_ERROR_NOT_FOUND) winrt::check_hresult(hr);
        return hr;
      });
      if (adapter_hr == DXGI_ERROR_NOT_FOUND) break;
      DXGI_ADAPTER_DESC1 gpu{};
      windows_capture_call("IDXGIAdapter.GetDesc1", [&] { winrt::check_hresult(adapter->GetDesc1(&gpu)); });
      for (UINT o = 0;; ++o) {
        winrt::com_ptr<IDXGIOutput> output;
        const auto output_hr = windows_capture_call("IDXGIAdapter.EnumOutputs", [&] {
          const auto hr = adapter->EnumOutputs(o, output.put());
          if (hr != DXGI_ERROR_NOT_FOUND) winrt::check_hresult(hr);
          return hr;
        });
        if (output_hr == DXGI_ERROR_NOT_FOUND) break;
        const auto advanced = windows_capture_call("IDXGIOutput.QueryInterface", [&] { return output.as<IDXGIOutput6>(); });
        DXGI_OUTPUT_DESC1 desc{};
        windows_capture_call("IDXGIOutput6.GetDesc1", [&] { winrt::check_hresult(advanced->GetDesc1(&desc)); });
        if (!desc.AttachedToDesktop) continue;
        if (only_monitor && reinterpret_cast<std::uintptr_t>(desc.Monitor) != only_monitor) continue;
        WindowsDisplayInfo info;
        info.monitor = reinterpret_cast<std::uintptr_t>(desc.Monitor);
        info.snapshot.id = DisplayId{static_cast<std::uint64_t>(info.monitor)};
        info.snapshot.desktop_origin_in_pixels = true;
        info.physical_x = desc.DesktopCoordinates.left;
        info.physical_y = desc.DesktopCoordinates.top;
        info.snapshot.capture_size_px = {desc.DesktopCoordinates.right - desc.DesktopCoordinates.left,
                                         desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top};
        UINT dpi_x = 96, dpi_y = 96;
        const auto dpi_result = windows_capture_status("GetDpiForMonitor", [&] {
          return GetDpiForMonitor(desc.Monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y); });
        if (FAILED(dpi_result.value)) {
          auto error = dpi_result.error("display_dpi", dpi_result.value);
          error.safe_context["displayId"] = std::to_string(info.snapshot.id.value);
          return Result<std::vector<WindowsDisplayInfo>, Error>::failure(std::move(error));
        }
        info.snapshot.point_pixel_scale = static_cast<double>(dpi_x) / 96.0;
        // Qt's Windows screen islands preserve physical origins and scale each
        // screen's extent. The composition root checks the native screen match.
        info.snapshot.desktop_frame_points = {static_cast<double>(info.physical_x),
            static_cast<double>(info.physical_y), info.snapshot.capture_size_px.width / info.snapshot.point_pixel_scale,
            info.snapshot.capture_size_px.height / info.snapshot.point_pixel_scale};
        info.device_name = utf8(desc.DeviceName);
        info.gpu_name = utf8(gpu.Description);
        info.dxgi_adapter_low = gpu.AdapterLuid.LowPart;
        info.dxgi_adapter_high = gpu.AdapterLuid.HighPart;
        info.color_space = static_cast<std::uint32_t>(desc.ColorSpace);
        info.bits_per_color = desc.BitsPerColor;
        info.min_nits = desc.MinLuminance;
        info.max_nits = desc.MaxLuminance;
        info.max_full_frame_nits = desc.MaxFullFrameLuminance;
        // Output6 reports a precise HDR fallback only. It is not evidence for
        // SDR ACM, and mode zero is not silently asserted before INFO_2.
        info.detected_mode = windows_mode_unknown;
        displays.push_back(std::move(info));
      }
    }
    auto paths = active_target_paths(diagnostics);
    if (!paths && !recording)
      return Result<std::vector<WindowsDisplayInfo>, Error>::failure(paths.error());
    for (auto& info : displays) {
      WindowsTargetMatch match;
      if (paths) {
        match = recording ? windows_match_recording_target(info.device_name, paths.value())
            : windows_match_target(info.dxgi_adapter_low, info.dxgi_adapter_high,
                                   info.device_name, paths.value());
        if (recording && match.status == WindowsTargetMatchStatus::exact) {
          const auto& source = paths.value()[match.index];
          if (source.adapter_low != info.dxgi_adapter_low || source.adapter_high != info.dxgi_adapter_high)
            match = {};
        }
      }
      if (!recording && match.status == WindowsTargetMatchStatus::missing)
        return Result<std::vector<WindowsDisplayInfo>, Error>::failure(capture_error("display_path_not_found"));
      if (!recording && match.status == WindowsTargetMatchStatus::ambiguous)
        return Result<std::vector<WindowsDisplayInfo>, Error>::failure(capture_error("display_target_ambiguous"));
      if (match.status == WindowsTargetMatchStatus::exact) {
        const auto& path = paths.value()[match.index];
        info.target_adapter_low = path.target_adapter_low;
        info.target_adapter_high = path.target_adapter_high;
        info.target_id = path.target_id;
        const LUID adapter{path.target_adapter_low, path.target_adapter_high};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), adapter, path.target_id};
        if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS) {
          info.friendly_name = utf8(target.monitorFriendlyDeviceName);
          if (target.monitorDevicePath[0])
            info.snapshot.display_identity = "win:" + utf8(target.monitorDevicePath);
        }
        const auto selected = read_target_mode(path, info.color_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        info.detected_mode = selected.detected_mode;
        info.advanced_color_mode = selected.effective_mode;
        info.mode_query_source = selected.source;
        info.mode_fallback_reason = selected.reason;
        info.mode_query_code = selected.info2_status;
        info.mode_query_flags = selected.info2_flags;
        info.mode_raw_active = selected.info2_active_mode;
        info.source_white.hdr_active = selected.effective_mode == 2;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), adapter, path.target_id};
        const auto white_result = windows_capture_status("DisplayConfigGetDeviceInfo.SDR_WHITE_LEVEL", [&] {
          return DisplayConfigGetDeviceInfo(&white.header); });
        if (white_result.value == ERROR_SUCCESS) {
          info.sdr_white_level = white.SDRWhiteLevel;
          info.source_white.sdr_white_nits = white.SDRWhiteLevel * 80.0 / 1000.0;
        }
        else if (info.source_white.hdr_active) {
          auto error = white_result.error("sdr_white_unavailable", HRESULT_FROM_WIN32(white_result.value));
          error.safe_context["displayId"] = std::to_string(info.snapshot.id.value);
          return Result<std::vector<WindowsDisplayInfo>, Error>::failure(std::move(error));
        }
      }
      record_mode_facts(diagnostics, info);
      info.snapshot.dynamic_range = recording ? windows_recording_range(info.detected_mode)
          : info.source_white.hdr_active ? DisplayDynamicRange::hdr : DisplayDynamicRange::sdr;
      const auto scale = WindowsColor::scrgb_to_edr_scale(info.source_white);
      if (!scale) return Result<std::vector<WindowsDisplayInfo>, Error>::failure(scale.error());
      if (info.advanced_color_mode == 2) {
        record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.white", "success",
            {{"displayId", std::to_string(info.snapshot.id.value)},
             {"diffuseWhite", std::to_string(info.source_white.sdr_white_nits)},
             {"scale", std::to_string(scale.value())}});
      } else if (info.advanced_color_mode == 1) {
        record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.white", "success",
            {{"displayId", std::to_string(info.snapshot.id.value)}, {"scale", "1"}});
      }
      if (info.advanced_color_mode == 0) {
        windows_resolve_display_icc(info, diagnostics);
      }
    }
    if (displays.empty()) return Result<std::vector<WindowsDisplayInfo>, Error>::failure(capture_error("no_displays"));
    std::sort(displays.begin(), displays.end(), [](const auto& a, const auto& b) { return a.snapshot.id < b.snapshot.id; });
    return Result<std::vector<WindowsDisplayInfo>, Error>::success(std::move(displays));
  } catch (const WindowsCaptureCallFailure& e) {
    return Result<std::vector<WindowsDisplayInfo>, Error>::failure(e.error);
  } catch (const winrt::hresult_error& e) {
    // Only non-native conversion code should reach this fallback.
    return Result<std::vector<WindowsDisplayInfo>, Error>::failure(capture_error("enumerate_displays", e.code()));
  }
}
}  // namespace

Result<std::string, Error> windows_effective_icc_path(const std::string& device_name,
    const WindowsIccPathQuery& configured_query, const WindowsIccPathQuery& dc_default_query) {
  auto configured = configured_query(device_name);
  if (configured) return configured;
  const auto& context = configured.error().safe_context;
  const auto api = context.find("api");
  const auto code = context.find("nativeCode");
  // Only these two WCS calls use ERROR_FILE_NOT_FOUND to report that no
  // explicit profile is configured. Never hide scope, access or I/O failures.
  if (api == context.end() || code == context.end() || code->second != "2" ||
      (api->second != "WcsGetDefaultColorProfileSize" && api->second != "WcsGetDefaultColorProfile"))
    return configured;
  return dc_default_query(device_name);
}

Result<std::string, Error> windows_effective_icc_path(
    const std::string& device_name, DiagnosticsPort* diagnostics) {
  return windows_effective_icc_path(device_name, configured_icc_path,
      [diagnostics](const std::string& name) {
        auto result = dc_default_icc_path(name);
        if (result) record_diagnostic_stage(diagnostics, {}, {}, "windows.color",
            "capture.profile_default", "success", {{"api", "GetICMProfileW"},
            {"nativeCode", "2"}, {"reason", "no_explicit_profile"}});
        return result;
      });
}

void windows_resolve_display_icc(WindowsDisplayInfo& display,
    DiagnosticsPort* diagnostics, const WindowsIccPathQuery& query,
    const WindowsIccProfileLoader& loader) {
  auto path = query ? query(display.device_name) :
      windows_effective_icc_path(display.device_name, diagnostics);
  display.icc_path = path ? path.value() : std::string{};
  auto profile = path ? (loader ? loader(display.icc_path) :
      windows_load_icc_profile(display.icc_path)) :
      Result<std::shared_ptr<const WindowsIccProfile>, Error>::failure(path.error());
  display.icc_profile_assumed_srgb = !profile;
  display.icc_profile = profile ? std::move(profile.value()) : windows_srgb_icc_profile();
  record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.profile",
      profile ? "success" : "fallback",
      {{"displayId", std::to_string(display.snapshot.id.value)},
       {"source", profile ? display.icc_profile->sha256 : "assumed_srgb"}},
      profile ? nullptr : &profile.error(), true);
}

Result<std::vector<WindowsDisplayInfo>, Error> windows_enumerate_displays(DiagnosticsPort* diagnostics) {
  return enumerate_display_state(diagnostics, 0);
}

Result<WindowsDisplayInfo, Error> windows_query_display_state(
    std::uintptr_t monitor, DiagnosticsPort* diagnostics) {
  using Out = Result<WindowsDisplayInfo, Error>;
  if (!monitor) return Out::failure(capture_error("invalid_display_monitor"));
  auto displays = enumerate_display_state(diagnostics, monitor);
  if (!displays) return Out::failure(displays.error());
  return Out::success(std::move(displays.value().front()));
}

std::map<std::string, DisplayDynamicRange> windows_recording_display_ranges() {
  std::map<std::string, DisplayDynamicRange> ranges;
  try {
    const auto paths = active_target_paths(nullptr);
    if (!paths) return {};
    for (const auto& path : paths.value()) {
      const auto& name = path.gdi_source_name;
      if (name.empty() || ranges.contains(name)) continue;
      const auto match = windows_match_recording_target(name, paths.value());
      if (match.status == WindowsTargetMatchStatus::exact)
        ranges.emplace(name, windows_recording_range(
            read_target_mode(paths.value()[match.index], false).detected_mode));
    }
  } catch (const winrt::hresult_error&) {
    return {};
  }
  return ranges;
}

Result<WindowsDisplayInfo, Error> windows_query_recording_display(std::uintptr_t monitor) {
  using Out = Result<WindowsDisplayInfo, Error>;
  if (!monitor) return Out::failure(capture_error("invalid_display_monitor"));
  auto displays = enumerate_display_state(nullptr, monitor, true);
  if (!displays) return Out::failure(displays.error());
  return Out::success(std::move(displays.value().front()));
}

WindowsBorderlessAccess windows_prepare_borderless_access() {
  WindowsCaptureCallScope optional(nullptr);
  Apartment apartment;
  const auto capability=windows_check_capture_runtime_capabilities();
  if (!capability) {
    const auto& facts = capability.error().safe_context;
    if (const auto hr = facts.find("hresult"); hr != facts.end()) {
      const auto& value = hr->second;
      std::uint32_t code{};
      const auto end = value.data() + value.size();
      const auto parsed = std::from_chars(value.data(), end, code);
      if (parsed.ec == std::errc{} && parsed.ptr == end)
        return {false, code, "bordered_fallback", capability.error(), AccessSource::hresult};
    }
    return {false, 0, "bordered_fallback", capability.error(), AccessSource::exception};
  }
  if (!capability.value().may_request_borderless)
    return {false, 0, "bordered_fallback", {}, AccessSource::unavailable};
  return borderless_capture_access();
}
void windows_submit_capture_work(std::function<void()> task) {
  auto owned=std::make_unique<std::function<void()>>(std::move(task));
  if(!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
    CallbackMayRunLong(instance);
    std::unique_ptr<std::function<void()>> work(static_cast<std::function<void()>*>(context));
    try { (*work)(); } catch (...) {} // ABI boundary; task owns result/drain guards.
  }, owned.get(), nullptr)) {
    const auto code=GetLastError();
    auto error=capture_error("capture_submit_failed",HRESULT_FROM_WIN32(code));
    error.safe_context["api"]="TrySubmitThreadpoolCallback";
    throw WindowsCaptureCallFailure{std::move(error),HRESULT_FROM_WIN32(code)};
  }
  (void)owned.release();
}

Result<WindowsRawCapture, Error> windows_capture_display(
    const WindowsDisplayInfo& display, const std::atomic_bool* cancelled,
    const std::uint32_t timeout_ms, DiagnosticsPort* diagnostics, const WindowsCaptureHooks* hooks) {
  const auto stop=[&] { return (cancelled && cancelled->load()) || (hooks && hooks->observer && hooks->observer->stop_requested()); };
  const auto failure=[&](const Error& error) {
    if(hooks && hooks->failed) hooks->failed(error);
  };
  WindowsCaptureCallHooks calls;
  calls.failed=failure;
  calls.boundary=[&](const char* api,bool enter) {
    if(enter && std::string_view(api)!="CoUninitialize" && stop()) throw WindowsCaptureCallFailure{Error{ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}},S_OK};
    if(hooks && hooks->facts) hooks->facts->stage(display.snapshot.id,api,enter?"call_enter":"call_return");
    if(hooks && hooks->native && hooks->native->boundary) hooks->native->boundary(api,enter);
  };
  WindowsCaptureCallScope call_scope(hooks?&calls:nullptr);
  const auto capability = windows_check_capture_runtime_capabilities(diagnostics);
  if (!capability) {
    auto error = capability.error();
    error.safe_context["displayId"] = std::to_string(display.snapshot.id.value);
    return Result<WindowsRawCapture, Error>::failure(std::move(error));
  }
  Apartment apartment;
  if (FAILED(apartment.hr) && apartment.hr != RPC_E_CHANGED_MODE) {
    auto error = capture_error("wgc_apartment_unavailable", apartment.hr, apartment.origin);
    error.safe_context["api"] = "CoInitializeEx";
    error.safe_context["displayId"] = std::to_string(display.snapshot.id.value);
    return Result<WindowsRawCapture, Error>::failure(std::move(error));
  }
  capture::Direct3D11CaptureFramePool pool{nullptr};
  capture::GraphicsCaptureSession session{nullptr};
  capture::Direct3D11CaptureFrame frame{nullptr};
  capture::Direct3D11CaptureFramePool::FrameArrived_revoker token{};
  struct ValidatedFrame {
    capture::Direct3D11CaptureFrame frame{nullptr};
    directx::Direct3D11::IDirect3DSurface surface{nullptr};
    winrt::com_ptr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC desc{};
    winrt::Windows::Graphics::SizeInt32 size{};
  };
  using FrameState = WindowsCaptureFrameState<std::shared_ptr<ValidatedFrame>>;
  std::shared_ptr<FrameState> state;
  const auto perform = [&]() -> Result<WindowsRawCapture, Error> {
  try {
    const auto interop = windows_capture_call("GraphicsCaptureItem.GetActivationFactory", [] {
      return windows_uncached_capture_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>(); });
    capture::GraphicsCaptureItem item{nullptr};
    windows_capture_call("CreateForMonitor", [&] {
      winrt::check_hresult(interop->CreateForMonitor(reinterpret_cast<HMONITOR>(display.monitor),
          winrt::guid_of<capture::GraphicsCaptureItem>(), winrt::put_abi(item))); });
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    constexpr D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    windows_capture_call("D3D11CreateDevice", [&] {
      winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, device.put(), nullptr, context.put())); });
    winrt::com_ptr<IInspectable> inspectable;
    const auto dxgi_device = windows_capture_call("ID3D11Device.QueryInterface", [&] { return device.as<IDXGIDevice>(); });
    windows_capture_call("CreateDirect3D11DeviceFromDXGIDevice", [&] {
      winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.get(), inspectable.put())); });
    const auto rt_device = windows_capture_call("IDirect3DDevice.QueryInterface", [&] {
      return inspectable.as<directx::Direct3D11::IDirect3DDevice>(); });
    const auto item_size = windows_capture_call("GraphicsCaptureItem.Size", [&] { return item.Size(); });
    const auto pool_factory=windows_capture_call("Direct3D11CaptureFramePool.GetActivationFactory", [] {
      return windows_uncached_capture_factory<capture::Direct3D11CaptureFramePool,capture::IDirect3D11CaptureFramePoolStatics2>(); });
    pool = windows_capture_call("Direct3D11CaptureFramePool.CreateFreeThreaded", [&] {
      return pool_factory.CreateFreeThreaded(rt_device,
          directx::DirectXPixelFormat::R16G16B16A16Float, 2, item_size); });
    session = windows_capture_call("CreateCaptureSession", [&] { return pool.CreateCaptureSession(item); });
    const auto session_name = L"Windows.Graphics.Capture.GraphicsCaptureSession";
    const auto metadata_factory=windows_capture_call("ApiInformation.GetActivationFactory", [] {
      return windows_uncached_capture_factory<metadata::ApiInformation,metadata::IApiInformationStatics>(); });
    const bool border_present = windows_capture_call("ApiInformation.IsPropertyPresent", [&] {
      return metadata_factory.IsPropertyPresent(session_name, L"IsBorderRequired"); });
    try {
      windows_capture_call("IsCursorCaptureEnabled.set", [&] { session.IsCursorCaptureEnabled(false); });
    } catch (const WindowsCaptureCallFailure& e) {
      auto error = e.error;
      error.safe_context["reason"] = "cursor_exclusion_failed";
      return Result<WindowsRawCapture, Error>::failure(std::move(error));
    }
    BorderlessAccess border_access{};
    if(hooks && hooks->borderless) border_access=*hooks->borderless;
    else if (capability.value().may_request_borderless) { WindowsCaptureCallScope optional(nullptr); border_access = borderless_capture_access(); }
    if (border_access.error)
      record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.border_optional", "fallback",
          {{"displayId", std::to_string(display.snapshot.id.value)}}, &*border_access.error, true);
    if (border_present && border_access.allowed) {
      try { WindowsCaptureCallScope optional(nullptr); windows_capture_call("IsBorderRequired.set", [&] { session.IsBorderRequired(false); }); }
      catch (const WindowsCaptureCallFailure& e) {
        border_access = {false, static_cast<std::uint32_t>(e.native_code), "bordered_fallback", {}};
        record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.border_optional", "fallback", {}, &e.error, true);
      }
    }
    bool border_observed = false;
    bool border_required = true;
    if (border_present) {
      try {
        WindowsCaptureCallScope optional(nullptr);
        border_required = windows_capture_call("IsBorderRequired.get", [&] { return session.IsBorderRequired(); });
        border_observed = true;
      } catch (const WindowsCaptureCallFailure& e) {
        border_access = {false, static_cast<std::uint32_t>(e.native_code), "bordered_fallback", {}};
        record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.border_optional", "fallback", {}, &e.error, true);
      }
    }
    record_diagnostic_stage(diagnostics, {}, {}, "windows.color", "capture.border", "success",
        {{"displayId", std::to_string(display.snapshot.id.value)}, {"api", "wgc_border"},
         {"osVersion", std::to_string(windows_build_number())},
         {"nativeCode", std::to_string(border_access.native_code)},
         {"reason", border_observed && !border_required ? "available" : "bordered_fallback"}});
    state = std::make_shared<FrameState>();
    const auto owned_hooks=hooks?*hooks:WindowsCaptureHooks{};
    state->failed=owned_hooks.failed;
    state->accepted=[owned_hooks] {
      if(owned_hooks.observer) owned_hooks.observer->native_event({owned_hooks.key,owned_hooks.display,CaptureNativeEventKind::image_received,{}});
      if(owned_hooks.facts) owned_hooks.facts->image_received(owned_hooks.display);
    };
    // Callback captures only value-owned hooks and frozen display metadata.
    const auto callback_hooks=hooks?*hooks:WindowsCaptureHooks{};
    const auto expected=display.snapshot.capture_size_px;
    if(hooks && hooks->work) hooks->work->registration_open();
    token = windows_capture_call("Direct3D11CaptureFramePool.FrameArrived", [&] {
      return pool.FrameArrived(winrt::auto_revoke, [state,callback_hooks,expected](const auto& sender, const auto&) {
        WindowsCallbackTicket callback_ticket(callback_hooks.work);
        if(!callback_ticket.admitted) return;
        if(callback_hooks.observer && callback_hooks.observer->stop_requested()) return;
        WindowsCaptureCallHooks callback_calls;
        callback_calls.failed=[state](const Error& error){state->report_failure(error);};
        // Successful validation must not perform diagnostic IO before image_received.
        callback_calls.boundary=[&](const char* api,bool enter) {
          if(enter && callback_hooks.observer && callback_hooks.observer->stop_requested())
            throw WindowsCaptureCallFailure{Error{ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}},S_OK};
          if(callback_hooks.observe_call)callback_hooks.observe_call(api,enter);
          if(callback_hooks.native && callback_hooks.native->boundary) callback_hooks.native->boundary(api,enter);
        };
        windows_receive_capture_frame(callback_ticket,*state,callback_calls,
          [&]{return callback_hooks.native && callback_hooks.native->fetch ? callback_hooks.native->fetch(sender) : sender.TryGetNextFrame();},
          [&](capture::Direct3D11CaptureFrame fetched) -> std::shared_ptr<ValidatedFrame> {
          auto value=std::make_shared<ValidatedFrame>(); value->frame=std::move(fetched);
          value->size=windows_capture_call("Direct3D11CaptureFrame.ContentSize",[&]{return value->frame.ContentSize();});
          value->surface=windows_capture_call("Direct3D11CaptureFrame.Surface",[&]{return value->frame.Surface();});
          const auto access=windows_capture_call("IDirect3DDxgiInterfaceAccess.QueryInterface",[&]{return value->surface.as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();});
          windows_capture_call("IDirect3DDxgiInterfaceAccess.GetInterface",[&]{winrt::check_hresult(access->GetInterface(winrt::guid_of<ID3D11Texture2D>(),value->texture.put_void()));});
          windows_capture_call("ID3D11Texture2D.GetDesc",[&]{value->texture->GetDesc(&value->desc);});
          const auto& size=value->size; const auto& desc=value->desc;
          windows_validate_capture_extent(desc.Format,DXGI_FORMAT_R16G16B16A16_FLOAT,size.Width,size.Height,
              expected.width,expected.height,desc.Width,desc.Height);
          return value;
        });
      }); });
    windows_capture_call("StartCapture", [&] { session.StartCapture(); });
    auto received = state->wait(cancelled, hooks?hooks->frame_timeout:std::optional<std::uint32_t>{timeout_ms});
    if (!received) { failure(received.error()); return Result<WindowsRawCapture, Error>::failure(received.error()); }
    auto validated=std::move(received.value());
    frame=validated->frame;
    auto texture=validated->texture;
    auto desc=validated->desc;
    const auto size=validated->size;
    if(stop()) return Result<WindowsRawCapture,Error>::failure({ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}});
    WindowsRawCapture result{display.snapshot.id, {size.Width, size.Height},
        windows_capture_call("Direct3D11CaptureFrame.SystemRelativeTime", [&] {
          return frame.SystemRelativeTime().count(); }), static_cast<std::uint32_t>(desc.Format), {}};
    desc.Width = static_cast<UINT>(size.Width); desc.Height = static_cast<UINT>(size.Height);
    desc.MipLevels = 1; desc.ArraySize = 1;
    desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0; desc.Usage = D3D11_USAGE_STAGING;
    winrt::com_ptr<ID3D11Texture2D> staging;
    windows_capture_call("ID3D11Device.CreateTexture2D", [&] {
      winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, staging.put())); });
    const D3D11_BOX box{0, 0, 0, desc.Width, desc.Height, 1};
    windows_capture_call("ID3D11DeviceContext.CopySubresourceRegion",[&]{context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, texture.get(), 0, &box);});
    const auto row_samples = static_cast<std::size_t>(size.Width) * 4U;
    result.rgba_scrgb.resize(row_samples * static_cast<std::size_t>(size.Height));
    D3D11_MAPPED_SUBRESOURCE mapped{};
    windows_copy_capture_rows(static_cast<std::size_t>(size.Height),stop,
      [&]{winrt::check_hresult(context->Map(staging.get(),0,D3D11_MAP_READ,0,&mapped));},
      [&](std::size_t y){
        std::memcpy(result.rgba_scrgb.data()+y*row_samples,
            static_cast<const char*>(mapped.pData)+y*mapped.RowPitch,row_samples*sizeof(std::uint16_t));
      },[&]{context->Unmap(staging.get(),0);});
    texture = nullptr;
    return Result<WindowsRawCapture, Error>::success(std::move(result));
  } catch (const WindowsCaptureCallFailure& e) {
    return Result<WindowsRawCapture, Error>::failure(e.error);
  } catch (const std::exception&) {
    return Result<WindowsRawCapture, Error>::failure(capture_error("capture_resource_failure"));
  } catch (...) {
    return Result<WindowsRawCapture, Error>::failure(capture_error("capture_worker_failure"));
  }
  };
  auto result = perform();
  if(!result) failure(result.error());
  WindowsCaptureCallHooks cleanup_calls;
  cleanup_calls.failed=[&](const Error& error) { if(result) failure(error); else if(hooks && hooks->facts) hooks->facts->failure(display.snapshot.id,error,"cleanup_failure"); };
  cleanup_calls.boundary=[&](const char* api,bool enter) { if(hooks && hooks->facts) hooks->facts->stage(display.snapshot.id,api,enter?"cleanup_enter":"cleanup_return"); if(hooks && hooks->native && hooks->native->boundary) hooks->native->boundary(api,enter); };
  WindowsCaptureCallScope cleanup_scope(hooks?&cleanup_calls:nullptr);
  if (state) state->close();
  WindowsCaptureCleanup cleanup;
  cleanup.attempt("FrameArrived.revoke", [&] { token.revoke(); });
  if(hooks && hooks->work) hooks->work->registration_closed();
  if (frame) cleanup.attempt("Direct3D11CaptureFrame.Close", [&] { frame.Close(); });
  if (session) cleanup.attempt("GraphicsCaptureSession.Close", [&] { session.Close(); });
  if (pool) cleanup.attempt("Direct3D11CaptureFramePool.Close", [&] { pool.Close(); });
  if (cleanup.failed() && !result) {
    try {
      auto error = cleanup.error();
      error.safe_context["displayId"] = std::to_string(display.snapshot.id.value);
      record_diagnostic_stage(diagnostics, {}, {}, "capture", "cleanup", "failure", {}, &error, true);
    } catch (...) { /* Secondary diagnostic allocation cannot replace primary. */ }
  }
  result = cleanup.complete(std::move(result));
  if (!result) {
    try {
      auto error = result.error();
      error.safe_context["displayId"] = std::to_string(display.snapshot.id.value);
      return Result<WindowsRawCapture, Error>::failure(std::move(error));
    } catch (...) { return result; } // Keep primary even if annotation cannot allocate.
  }
  return result;
}

void WindowsDisplayCatalogPort::snapshot_displays(const SnapshotDisplaysRequest&, Completion completion) {
  const auto native = displays_ ? Result<std::vector<WindowsDisplayInfo>,Error>::success(*displays_) : windows_enumerate_displays();
  if (!native) { completion(Result<DisplaySnapshotSet, Error>::failure(native.error())); return; }
  static std::atomic_uint64_t generation{0};
  DisplaySnapshotSet set{++generation, {}};
  for (const auto& display : native.value()) set.displays.push_back(display.snapshot);
  completion(Result<DisplaySnapshotSet, Error>::success(std::move(set)));
}


struct WindowsCapturePort::Impl : std::enable_shared_from_this<Impl> {
  struct Batch {
    CaptureBatchRequest request;
    std::atomic_bool cancelled{};
    Completion completion;
    std::vector<std::optional<NativeCaptureFrame>> frames;
    std::vector<bool> results;
    std::size_t remaining{}, draining{};
    bool completed{};
    std::shared_ptr<CaptureInFlightDiagnostics> facts;
    struct Call {std::string api;bool entered{};std::chrono::steady_clock::time_point since;};
    std::map<DisplayId,Call> callback_calls;
  };
  std::shared_ptr<const std::vector<WindowsDisplayInfo>> displays;
  std::shared_ptr<DiagnosticsPort> diagnostics;
  WindowsCaptureOptions options{};
  WindowsBorderlessAccess borderless;
  mutable std::mutex mutex;
  bool closed{};
  std::shared_ptr<Batch> active;
  HotkeyClock::time_point released_at{};
  WindowsNativeSubmit submit{windows_submit_capture_work};
  CaptureDisplay capture_display;
  std::shared_ptr<WindowsCaptureNativeCalls> native;
  void finish(const std::shared_ptr<Batch>& batch, std::size_t index, Result<NativeCaptureFrame,Error> result) {
    Completion done;
    std::vector<std::optional<NativeCaptureFrame>> discarded;
    std::optional<Result<NativeFrameBatch,Error>> output;
    {
      std::lock_guard lock(mutex);
      if(batch->results[index]) return;
      batch->results[index]=true; --batch->remaining;
      if(!result && !batch->completed) {
        batch->completed=true; batch->cancelled.store(true);discarded.swap(batch->frames);
        done=std::move(batch->completion); output=Result<NativeFrameBatch,Error>::failure(result.error());
      } else if(result && !batch->completed && !batch->cancelled.load()) {
        batch->frames[index]=std::move(result.value());
        if(!batch->remaining) {
          NativeFrameBatch value{batch->request.session_id,batch->request.operation_id,batch->request.display_generation,{}};
          for(auto& frame:batch->frames) value.frames.push_back(std::move(*frame));
          batch->completed=true; done=std::move(batch->completion); output=Result<NativeFrameBatch,Error>::success(std::move(value));
        }
      }
    }
    discarded.clear();
    if(done && output) { try {done(std::move(*output));} catch (...) {} }
  }
  void drained(const std::shared_ptr<Batch>& batch) {
    std::shared_ptr<Batch> released;
    std::lock_guard lock(mutex);
    if (--batch->draining == 0 && active == batch) {
      released = std::move(active);
      released_at = HotkeyClock::now();
    }
  }
};
WindowsCapturePort::WindowsCapturePort(std::shared_ptr<const std::vector<WindowsDisplayInfo>> displays,
    double gain, std::shared_ptr<DiagnosticsPort> diagnostics) : impl_(std::make_shared<Impl>()) {
  impl_->displays=std::move(displays); impl_->diagnostics=std::move(diagnostics);
  if(valid_windows_scrgb_gain(gain)) impl_->options={true,false,gain};
}
WindowsCapturePort::WindowsCapturePort(std::shared_ptr<const std::vector<WindowsDisplayInfo>> displays,
    WindowsCaptureOptions options, std::shared_ptr<DiagnosticsPort> diagnostics) : impl_(std::make_shared<Impl>()) {
  impl_->displays=std::move(displays); impl_->diagnostics=std::move(diagnostics);
  if(valid_windows_scrgb_gain(options.gain)) impl_->options=options;
}
WindowsCapturePort::~WindowsCapturePort(){shutdown();}
void WindowsCapturePort::set_gain(double gain) { if(!valid_windows_scrgb_gain(gain)) return; std::lock_guard lock(impl_->mutex); impl_->options.gain=gain;impl_->options.gain_enabled=true; }
void WindowsCapturePort::set_capture_options(WindowsCaptureOptions options) { if(!valid_windows_scrgb_gain(options.gain))return;std::lock_guard lock(impl_->mutex);impl_->options=options; }
bool WindowsCapturePort::busy(std::optional<HotkeyClock::time_point> pressed) const {
  std::lock_guard lock(impl_->mutex);
  return impl_->active || (pressed && *pressed < impl_->released_at);
}
void WindowsCapturePort::set_displays(std::shared_ptr<const std::vector<WindowsDisplayInfo>> displays,WindowsBorderlessAccess access) {
  std::lock_guard lock(impl_->mutex); if(!impl_->active){impl_->displays=std::move(displays);impl_->borderless=std::move(access);}
}
void WindowsCapturePort::set_test_seams(WindowsNativeSubmit submit,CaptureDisplay capture,std::shared_ptr<WindowsCaptureNativeCalls> native) {
  std::lock_guard lock(impl_->mutex);if(!impl_->active){impl_->submit=submit?std::move(submit):WindowsNativeSubmit{windows_submit_capture_work};impl_->capture_display=std::move(capture);impl_->native=std::move(native);}
}
void WindowsCapturePort::diagnostic_snapshot(){
  std::shared_ptr<CaptureInFlightDiagnostics> facts;std::vector<DiagnosticEvent> events;
  {std::lock_guard lock(impl_->mutex);if(impl_->active){
    const auto batch=impl_->active;facts=batch->facts;
    for(const auto& [display,call]:batch->callback_calls){DiagnosticEvent event{};event.session_id=batch->request.session_id;event.operation_id=batch->request.operation_id;
      event.subsystem="capture";event.stage="inflight_snapshot";event.outcome=call.entered?"call_enter":"call_return";event.detail_only=true;
      event.safe_context={{"displayId",std::to_string(display.value)},{"api",call.api},{"generation",std::to_string(batch->request.display_generation)},
        {"elapsedMs",std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-call.since).count())}};events.push_back(std::move(event));}
  }}
  if(facts)facts->snapshot();if(impl_->diagnostics)for(const auto& event:events)(void)impl_->diagnostics->record(event);
}
void WindowsCapturePort::shutdown(){ std::vector<std::optional<NativeCaptureFrame>> frames;Completion discarded;{std::lock_guard lock(impl_->mutex);impl_->closed=true;if(impl_->active){impl_->active->cancelled=true;frames.swap(impl_->active->frames);discarded=std::move(impl_->active->completion);}} }
void WindowsCapturePort::cancel(SessionId session,OperationId operation){
  std::vector<std::optional<NativeCaptureFrame>> frames;Completion discarded;std::shared_ptr<CaptureInFlightDiagnostics> facts;
  {std::lock_guard lock(impl_->mutex);auto batch=impl_->active;if(batch && batch->request.session_id==session && batch->request.operation_id==operation){batch->cancelled=true;frames.swap(batch->frames);discarded=std::move(batch->completion);facts=batch->facts;}}
  if(facts)facts->stage({},"capture","cancel_requested");
}
void WindowsCapturePort::capture(const CaptureBatchRequest& request, Completion completion) {
  if(request.targets.empty() || !request.display_generation || request.desired_format!=PixelFormat::rgba16_float ||
      std::set<DisplayId>(request.targets.begin(),request.targets.end()).size()!=request.targets.size()) {
    completion(Result<NativeFrameBatch,Error>::failure(capture_error("invalid_capture_request")));return;
  }
  const auto owner=impl_;
  auto batch=std::make_shared<Impl::Batch>();batch->request=request;batch->completion=std::move(completion);
  batch->frames.resize(request.targets.size());batch->results.resize(request.targets.size());batch->remaining=batch->draining=request.targets.size();
  const CaptureOperationKey key{request.session_id,request.operation_id,request.display_generation};
  batch->facts=std::make_shared<CaptureInFlightDiagnostics>(key,owner->diagnostics,request.targets);
  std::shared_ptr<const std::vector<WindowsDisplayInfo>> displays;WindowsCaptureOptions options;WindowsBorderlessAccess borderless;
  WindowsNativeSubmit submit;CaptureDisplay capture;std::shared_ptr<WindowsCaptureNativeCalls> native;
  {std::unique_lock lock(owner->mutex);
    if(owner->closed || owner->active){lock.unlock();batch->completion(Result<NativeFrameBatch,Error>::failure(capture_error("capture_draining")));return;}
    displays=owner->displays;options=owner->options;borderless=owner->borderless;submit=owner->submit;capture=owner->capture_display;native=owner->native;
    owner->active=batch;
  }
  for(std::size_t index=0;index<request.targets.size();++index) {
    auto work=std::make_shared<WindowsCaptureWork>([owner,batch]{owner->drained(batch);});
    const auto target=request.targets[index];
    WindowsCaptureHooks hooks;hooks.key=key;hooks.display=target;hooks.observer=request.progress;hooks.facts=batch->facts;hooks.work=work;hooks.native=native;
    // Only GUI's observer-backed batches remove the legacy finite wait.
    hooks.frame_timeout=request.progress?std::nullopt:std::optional<std::uint32_t>{5000};
    if(request.progress)hooks.borderless=borderless;
    hooks.observe_call=[owner,batch,target](const char* api,bool enter){std::lock_guard lock(owner->mutex);auto& call=batch->callback_calls[target];if(enter){call.api=api;call.since=std::chrono::steady_clock::now();}call.entered=enter;};
    hooks.failed=[owner,batch,index,key,target](const Error& error){
      if(error.code==ErrorCode::operation_cancelled)return;
      if(batch->request.progress)batch->request.progress->native_event({key,target,CaptureNativeEventKind::failed,error});
      owner->finish(batch,index,Result<NativeCaptureFrame,Error>::failure(error));
      batch->facts->failure(target,error,"native_failure");
    };
    auto task=[owner,batch,index,target,displays,options,hooks,capture,work]() mutable {
      struct Tail {std::shared_ptr<WindowsCaptureWork> work;~Tail(){work->resources_released();work->result_finished();work->outer_returned();}} tail{work};
      auto perform=[&]() -> Result<NativeCaptureFrame,Error> {
        const auto stopped=[&]{return batch->cancelled.load() || (hooks.observer && hooks.observer->stop_requested());};
        if(stopped())return Result<NativeCaptureFrame,Error>::failure({ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}});
        WindowsCaptureCallHooks task_calls;
        task_calls.failed=hooks.failed;
        task_calls.boundary=[&](const char* api,bool enter){if(hooks.native && hooks.native->boundary)hooks.native->boundary(api,enter);};
        WindowsCaptureCallScope task_scope(&task_calls);
        Apartment apartment;
        if(FAILED(apartment.hr) && apartment.hr!=RPC_E_CHANGED_MODE)return Result<NativeCaptureFrame,Error>::failure(capture_error("wgc_apartment_unavailable",apartment.hr,apartment.origin));
        auto available=displays?Result<std::vector<WindowsDisplayInfo>,Error>::success(*displays):windows_enumerate_displays(owner->diagnostics.get());
        if(!available)return Result<NativeCaptureFrame,Error>::failure(available.error());
        const auto found=std::find_if(available.value().begin(),available.value().end(),[&](const auto& display){return display.snapshot.id==target;});
        if(found==available.value().end())return Result<NativeCaptureFrame,Error>::failure(capture_error("target_display_missing"));
        const auto& display=*found;
        if(display.advanced_color_mode==0 && !display.icc_profile)return Result<NativeCaptureFrame,Error>::failure(capture_error("legacy_profile_unavailable"));
        auto raw=capture?capture(display,&batch->cancelled,hooks):windows_capture_display(display,&batch->cancelled,5000,owner->diagnostics.get(),&hooks);
        if(!raw)return Result<NativeCaptureFrame,Error>::failure(raw.error());
        if(stopped())return Result<NativeCaptureFrame,Error>::failure({ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}});
        const auto scale=WindowsColor::scrgb_to_edr_scale(display.source_white);
        if(!scale)return Result<NativeCaptureFrame,Error>::failure(scale.error());
        const auto adjustment=resolve_capture_adjustment(options,display.source_white.hdr_active,scale.value());
        if(!adjustment)return Result<NativeCaptureFrame,Error>::failure(adjustment.error());
        record_capture_adjustment_diagnostics(owner->diagnostics.get(),hooks.key.session_id,hooks.key.operation_id,display.snapshot.id.value,options,adjustment.value(),display.source_white.sdr_white_nits,scale.value(),display.source_white.hdr_active);
        if(stopped())return Result<NativeCaptureFrame,Error>::failure({ErrorCode::operation_cancelled,"WindowsCapture",Retryability::never,{}});
        auto linear=windows_normalize_scrgb_source(raw.value().size_px,std::move(raw.value().rgba_scrgb),adjustment.value().white_scale,adjustment.value().effective_gain,display.advanced_color_mode==0?display.icc_profile:nullptr);
        if(!linear)return Result<NativeCaptureFrame,Error>::failure(linear.error());
        NativeCaptureFrame frame{};frame.display_id=target;frame.size_px=raw.value().size_px;frame.pixel_format=PixelFormat::rgba32_float;
        frame.encoding=WindowsColor::linear_p3_encoding();frame.linear_source=std::move(linear.value());frame.capture_sdr_tolerance=display.source_white.hdr_active;frame.capture_frozen_sdr=!display.source_white.hdr_active;
        return Result<NativeCaptureFrame,Error>::success(std::move(frame));
      };
      try {auto result=perform();if(!result && result.error().code!=ErrorCode::operation_cancelled)hooks.failed(result.error());owner->finish(batch,index,std::move(result));}
      catch(const WindowsCaptureCallFailure& failure){hooks.failed(failure.error);}
      catch(...){hooks.failed(capture_error("capture_worker_failure"));}
    };
    try{submit(std::move(task));}
    catch(const WindowsCaptureCallFailure& failure){hooks.failed(failure.error);work->resources_released();work->result_finished();work->outer_returned();}
    catch(...){hooks.failed(capture_error("capture_submit_failed"));work->resources_released();work->result_finished();work->outer_returned();}
  }
}
} // namespace hdrshot

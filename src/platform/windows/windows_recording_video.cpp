#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "windows_recording_video.hpp"
#include "windows_cast_sender.hpp"
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
#include "windows_cast_sender_format.hpp"
#endif
#include "platform/qt/cast_transport.hpp"
#include "windows_recording_video_detail.hpp"
#include "windows_recording_video_refresh.hpp"
#include "windows_recording_video_amf_vui.hpp"
#include "windows_recording_qsv.hpp"
#include "windows_capture.hpp"
#include "windows_icc_transform.hpp"

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <thread>
#include <deque>
#include <mutex>
#include <system_error>
#include <cstddef>
#include <cstring>

#pragma warning(push, 0)
#include "windows_recording_nvencode_api.hpp"
#include "windows_recording_amf/core/Factory.h"
#include "windows_recording_amf/core/Buffer.h"
#include "windows_recording_amf/components/VideoEncoderHEVC.h"
#include "windows_recording_amf/components/ComponentCaps.h"
#pragma warning(pop)

namespace hdrshot {
namespace windows_recording {
namespace {
[[noreturn]] void wake_failure(const char* operation) {
  const auto code = GetLastError();
  throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}
}  // namespace

struct WakeSignal::State {
  winrt::handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  winrt::handle timer;

  State() {
    if (!event) wake_failure("CreateEventW");
    timer.attach(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE));
    if (!timer) wake_failure("CreateWaitableTimerExW");
  }
};

WakeSignal::WakeSignal() : state_(std::make_shared<State>()) {}

void WakeSignal::notify() const noexcept {
  SetEvent(state_->event.get());
}

void WakeSignal::wait(std::optional<RecordingClock::time_point> deadline) const {
  const HANDLE handles[]{state_->event.get(), state_->timer.get()};
  for (;;) {
    if (deadline) {
      const auto now = RecordingClock::now();
      if (now >= *deadline) return;
      // Relative due times are negative, in 100 ns units. Rearming resets
      // only the timer, never a notification that raced the empty check.
      using Tick = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>;
      LARGE_INTEGER due{};
      due.QuadPart = -std::chrono::ceil<Tick>(*deadline - now).count();
      if (!SetWaitableTimer(handles[1], &due, 0, nullptr, nullptr, FALSE))
        wake_failure("SetWaitableTimer");
    }
    const auto result = WaitForMultipleObjects(deadline ? 2 : 1, handles, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) return;
    if (result != WAIT_OBJECT_0 + 1) wake_failure("WaitForMultipleObjects");
    // A timer may fire slightly early relative to RecordingClock.
  }
}
}  // namespace windows_recording

namespace {
using winrt::check_hresult;
using winrt::com_ptr;
using namespace windows_recording_video_detail;
namespace capture = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;
using namespace std::chrono_literals;
using Ticks = std::int64_t;

Error failure(ErrorCode code, std::string reason, std::string detail = {}) {
  return {code,
          "windows.recording.video",
          Retryability::after_recreate,
          {{"reason", std::move(reason)}, {"detail", std::move(detail)}}};
}
Error caught(ErrorCode code, const char* stage) {
  try {
    throw;
  } catch (const Error& e) {
    return e;
  } catch (const winrt::hresult_error& e) {
    auto err = failure(code, stage, winrt::to_string(e.message()));
    set_hresult(err, e.code().value);
    return err;
  } catch (const std::exception& e) {
    return failure(code, stage, e.what());
  } catch (...) {
    return failure(code, stage);
  }
}

struct Driver {
  HMODULE dll{};
  void open(const wchar_t* name) {
    dll = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll)
      throw failure(ErrorCode::unsupported_encoding, "hardware_hevc_unavailable",
                    winrt::to_string(name) + " " + std::to_string(GetLastError()));
  }
  template <class F>
  F symbol(const char* name) {
    auto proc = GetProcAddress(dll, name);
    if (!proc) throw std::runtime_error(name);
    static_assert(sizeof(F) == sizeof(proc));
    F f;
    std::memcpy(&f, &proc, sizeof(f));
    return f;
  }
  ~Driver() {
    if (dll) FreeLibrary(dll);
  }
};

void fallback_to_420(ResolvedRecording& mode, Error reason) {
  mode.fallback = std::move(reason);
  mode.chroma = RecordingChroma::yuv420;
}

struct Format {
  UINT w, h, fps;
  bool hdr, p3, full;
  PqDiffuseWhite hdr_reference_white;
  int quality;
  explicit Format(const ResolvedRecording& mode)
      : w(static_cast<UINT>(mode.selection.local_pixels.width)),
        h(static_cast<UINT>(mode.selection.local_pixels.height)),
        fps(static_cast<UINT>(mode.format.frame_rate)),
        hdr(mode.format.range == RecordingRange::hdr),
        p3(!hdr && mode.format.sdr_gamut == RecordingSdrGamut::display_p3),
        full(mode.chroma == RecordingChroma::yuv444),
        hdr_reference_white(mode.format.hdr_reference_white),
        quality(mode.format.quality == RecordingQuality::low    ? 0
                : mode.format.quality == RecordingQuality::high ? 2
                                                                : 1) {}
  bool planar() const { return hdr && full; }
  int primaries() const { return hdr ? 9 : p3 ? 12 : 1; }
  int transfer() const { return hdr ? 16 : 13; }
  int matrix() const { return hdr ? 9 : 1; }
  DXGI_FORMAT texture() const {
    return full ? DXGI_FORMAT_AYUV : hdr ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
  }
};

// Hold exactly one compressed access unit until its successor establishes
// the real duration. The first PTS is already zero on the session timeline.
struct Writer {
  windows_cast::Sender* live{};
  windows_cast::SpsValidator validate_sps;
  bool force_idr{};
  com_ptr<IMFSinkWriter> writer;
  DWORD track{};
  com_ptr<IMFSample> pending;
  Ticks last = -1;
  std::size_t samples{};
  RecordingClock::time_point accepted_at{};
  std::uint64_t ahead_input{}, last_ahead{};
  void accepted() noexcept {
    accepted_at = RecordingClock::now();
    if (live && live->trace()) {
      // A backup may predate the acceptance of its front texture under a
      // new marker. Count the shared observation once even after restoration.
      if (ahead_input > last_ahead) {
        last_ahead = ahead_input;
        live->trace()->batch({{CastMetric::submitted}, {CastMetric::source_ahead_submit}});
      } else live->trace()->add(CastMetric::submitted);
    }
  }
  void open(const std::filesystem::path& path, const Format& fmt) {
    com_ptr<IMFAttributes> attr;
    check_hresult(MFCreateAttributes(attr.put(), 2));
    check_hresult(attr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE));
    check_hresult(attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE));
    check_hresult(attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4));
    check_hresult(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr.get(), writer.put()));
    com_ptr<IMFMediaType> mt;
    check_hresult(MFCreateMediaType(mt.put()));
    check_hresult(mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    check_hresult(mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC));
    check_hresult(MFSetAttributeSize(mt.get(), MF_MT_FRAME_SIZE, fmt.w, fmt.h));
    check_hresult(MFSetAttributeRatio(mt.get(), MF_MT_FRAME_RATE, fmt.fps, 1));
    check_hresult(MFSetAttributeRatio(mt.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    check_hresult(mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    check_hresult(mt->SetUINT32(MF_MT_VIDEO_PRIMARIES, fmt.hdr  ? MFVideoPrimaries_BT2020
                                                       : fmt.p3 ? MFVideoPrimaries_Display_P3
                                                                : MFVideoPrimaries_BT709));
    check_hresult(
        mt->SetUINT32(MF_MT_TRANSFER_FUNCTION, fmt.hdr ? MFVideoTransFunc_2084 : MFVideoTransFunc_sRGB));
    check_hresult(mt->SetUINT32(
        MF_MT_YUV_MATRIX, fmt.hdr ? MFVideoTransferMatrix_BT2020_10 : MFVideoTransferMatrix_BT709));
    check_hresult(mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
    check_hresult(writer->AddStream(mt.get(), &track));
    check_hresult(writer->SetInputMediaType(track, mt.get(), nullptr));
    check_hresult(writer->BeginWriting());
  }
  void write(Ticks end) {
    if (!pending) return;
    check_hresult(pending->SetSampleDuration(end - last));
    check_hresult(writer->WriteSample(track, pending.get()));
    pending = nullptr;
  }
  void stage(void* data, size_t size, Ticks pts, bool clean) {
    if (!data || !size || size > MAXDWORD || pts <= last || (last < 0 && pts != 0))
      throw std::runtime_error("Invalid HEVC output");
    if (live) {
      live->video(pts, {static_cast<const std::uint8_t*>(data), size}, validate_sps);
      last = pts;
      ++samples;
      return;
    }
    try {
      write(pts);
      com_ptr<IMFMediaBuffer> bytes;
      check_hresult(MFCreateMemoryBuffer(static_cast<DWORD>(size), bytes.put()));
      BYTE* dest;
      check_hresult(bytes->Lock(&dest, nullptr, nullptr));
      std::memcpy(dest, data, size);
      check_hresult(bytes->Unlock());
      check_hresult(bytes->SetCurrentLength(static_cast<DWORD>(size)));
      check_hresult(MFCreateSample(pending.put()));
      check_hresult(pending->AddBuffer(bytes.get()));
      check_hresult(pending->SetSampleTime(pts));
      if (clean) check_hresult(pending->SetUINT32(MFSampleExtension_CleanPoint, TRUE));
      last = pts;
      ++samples;
    } catch (...) {
      throw caught(ErrorCode::path_not_writable, "video_write");
    }
  }
  void finish(Ticks requested) {
    auto end = intermediate_end(last, requested);
    if (!end) throw failure(ErrorCode::capture_failed, "video_no_samples");
    write(*end);
    check_hresult(writer->Finalize());
    writer = nullptr;
  }
};

// All arithmetic up to the output transfer is linear. Legacy WGC on
// Windows 11 returns sRGB-decoded device values, so undo that decoding
// before applying the selected display's matrix/TRC profile.
constexpr char shader_source[] = R"hlsl(
Texture2D<float4> src : register(t0);
#ifdef PLANAR
RWByteAddressBuffer planes : register(u0);
#elif defined(AYUV)
RWTexture2D<uint> packed : register(u0);
#else
RWTexture2D<uint> luma : register(u0);
RWTexture2D<uint2> chroma : register(u1);
#endif
cbuffer C : register(b0) {
  uint2 origin, size;
  float scale;
  uint pitch;
  float legacy_gain;
};
float enc(float c) {
  return c <= 0.0031308 ? 12.92*c : 1.055*pow(c,1.0/2.4)-0.055;
}
float pq(float n) {
  float a=pow(saturate(n/10000),2610.0/16384);
  return pow((3424.0/4096+2413.0/128*a)/(1+2392.0/128*a),2523.0/32);
}
float3 convert(uint2 xy) {
#ifdef PAD_EDGES
  xy=min(xy,size-1u);
#endif
  float3 x=src.Load(int3(xy+origin,0)).rgb;
#ifdef LEGACY
  x*=legacy_gain;
  float3 p3=windows_icc_device_to_p3(float3(enc(x.r),enc(x.g),enc(x.b)));
#ifdef P3
  x=p3;
#else
  x=mul(float3x3(1.22494018,-.22494018,0,-.04205695,1.04205695,0,
                 -.01963755,-.07863605,1.09827360),p3);
#endif
#elif defined(P3)
  x=mul(float3x3(.82246197,.17753803,0,.0331942,.9668058,0,
                 .01708263,.07239744,.91051993),x);
#endif
#ifdef HDR
  x=mul(float3x3(.6274039,.3292830,.0433131,.0690973,.9195404,.0113623,
                 .0163914,.0880133,.8955953),x)*scale;
  float3 e=float3(pq(x.r),pq(x.g),pq(x.b));
  float kr=.2627,kb=.0593;
#else
  x=saturate(x*scale);
  float3 e=float3(enc(x.r),enc(x.g),enc(x.b));
  float kr=.2126,kb=.0722;
#endif
  float y=dot(e,float3(kr,1-kr-kb,kb));
  return float3(y,(e.b-y)/(2*(1-kb)),(e.r-y)/(2*(1-kr)));
}
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
  uint2 p=id.xy;
#ifndef PAD_EDGES
  if(any(p>=size))return;
#endif
#ifdef PLANAR
  if(p.x&1u)return;
  uint3 v0=uint3(round(float3(64,512,512)+float3(876,896,896)*convert(p)))<<6;
  uint3 v1=uint3(round(float3(64,512,512)+float3(876,896,896)*convert(p+uint2(1,0))))<<6;
  uint3 pair=v0|(v1<<16);
  uint off=p.y*pitch+p.x*2;
  planes.Store(off,pair.x);
  planes.Store(off+size.y*pitch,pair.y);
  planes.Store(off+2*size.y*pitch,pair.z);
#elif defined(AYUV)
  uint3 q=(uint3)round(float3(16,128,128)+float3(219,224,224)*convert(p));
  packed[p]=(255u<<24)|(q.x<<16)|(q.y<<8)|q.z;
#else
  float3 c=convert(p);
#ifdef HDR
  luma[p]=uint(round(64+876*c.x))<<6;
#else
  luma[p]=uint(round(16+219*c.x));
#endif
  if(all((p&1u)==0)) {
    float2 uv=c.yz+convert(p+uint2(1,0)).yz+convert(p+uint2(0,1)).yz+convert(p+1u).yz;
#ifdef HDR
    chroma[p/2]=uint2(round(512+224*uv))<<6;
#else
    chroma[p/2]=uint2(round(128+56*uv));
#endif
  }
#endif
}
)hlsl";

struct Converter {
  com_ptr<ID3D11ComputeShader> shader;
  com_ptr<ID3D11Buffer> constants, planes;
  com_ptr<ID3D11Texture2D> texture, copy;
  com_ptr<ID3D11UnorderedAccessView> views[2];
  std::shared_ptr<const WindowsIccGpuTransform> icc;
  UINT pitch{};
  bool pad_edges{};
  void create(ID3D11Device* d, const Format& f, const WindowsDisplayInfo& display, PixelRect roi,
              bool align_for_qsv = false, WindowsCaptureOptions options = {}) {
    pad_edges = align_for_qsv;
    const bool legacy = display.advanced_color_mode == 0;
    if (legacy) {
      auto uploaded = WindowsIccGpuTransform::create(d, display.icc_profile);
      if (!uploaded) throw uploaded.error();
      icc = uploaded.value();
    }
    auto white = WindowsColor::scrgb_to_edr_scale(display.source_white);
    if (!white) throw white.error();
    const auto adjustment = resolve_capture_adjustment(options, display.source_white.hdr_active, white.value());
    if (!adjustment) throw adjustment.error();
    // Legacy gain precedes the device OETF and ICC lookup. Linear modes fold it into scale.
    const float gain = static_cast<float>(adjustment.value().effective_gain);
    float scale = adjustment.value().white_scale * (legacy ? 1.0F : gain);
    if (f.hdr) scale *= static_cast<float>(pq_diffuse_white_nits(f.hdr_reference_white));
    pitch = (f.w * 2 + 255) & ~255u;
    struct Constants {
      int x, y, w, h;
      float scale;
      UINT pitch;
      float legacy_gain;
      UINT padding;
    } values{roi.x, roi.y, roi.width, roi.height, scale, pitch, legacy ? gain : 1.0F, 0};
    static_assert(sizeof(Constants) == 32 && offsetof(Constants, pitch) == 20 &&
                  offsetof(Constants, legacy_gain) == 24);
    D3D11_BUFFER_DESC b{};
    b.ByteWidth = sizeof(values);
    b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    b.Usage = D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA initial{&values};
    check_hresult(d->CreateBuffer(&b, &initial, constants.put()));
    D3D_SHADER_MACRO opts[] = {{f.hdr ? "HDR" : "SDR", "1"},
                               {legacy ? "LEGACY" : "LINEAR", "1"},
                               {f.p3 ? "P3" : "OTHER", "1"},
                               {f.planar() ? "PLANAR"
                                : f.full   ? "AYUV"
                                           : "BIPLANAR",
                                "1"},
                               {nullptr, nullptr}};
    std::string source = legacy ? std::string(WindowsIccGpuTransform::hlsl_source()) : "";
    if (pad_edges) source += "\n#define PAD_EDGES 1\n";
    source += shader_source;
    com_ptr<ID3DBlob> code, messages;
    auto hr = D3DCompile(source.data(), source.size(), nullptr, opts, nullptr, "main", "cs_5_0", 0, 0,
                         code.put(), messages.put());
    if (FAILED(hr) && messages)
      throw std::runtime_error(static_cast<const char*>(messages->GetBufferPointer()));
    check_hresult(hr);
    check_hresult(
        d->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, shader.put()));
    if (f.planar()) {
      D3D11_BUFFER_DESC bd{};
      bd.ByteWidth = pitch * f.h * 3;
      bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
      bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
      check_hresult(d->CreateBuffer(&bd, nullptr, planes.put()));
      D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
      view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
      view.Format = DXGI_FORMAT_R32_TYPELESS;
      view.Buffer.NumElements = bd.ByteWidth / 4;
      view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
      check_hresult(d->CreateUnorderedAccessView(planes.get(), &view, views[0].put()));
    } else {
      D3D11_TEXTURE2D_DESC td{};
      td.Width = pad_edges ? qsv::surface_extent(f.w) : f.w;
      td.Height = pad_edges ? qsv::surface_extent(f.h) : f.h;
      td.ArraySize = td.MipLevels = 1;
      td.SampleDesc.Count = 1;
      td.Format = f.texture();
      td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
      check_hresult(d->CreateTexture2D(&td, nullptr, texture.put()));
      for (int i = 0; i < (f.full ? 1 : 2); i++) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
        vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        vd.Format = f.full  ? DXGI_FORMAT_R32_UINT
                    : f.hdr ? (i ? DXGI_FORMAT_R16G16_UINT : DXGI_FORMAT_R16_UINT)
                            : (i ? DXGI_FORMAT_R8G8_UINT : DXGI_FORMAT_R8_UINT);
        check_hresult(d->CreateUnorderedAccessView(texture.get(), &vd, views[i].put()));
      }
    }
  }
  // Live 4:2:0 only. Preserve the texture registered with the hardware
  // encoder. An optional shot can be discarded right up to its commit.
  Converter candidate_surface(ID3D11Device* device) const {
    if (!texture || !views[0] || !views[1]) throw std::logic_error("Invalid cast surface");
    Converter candidate = *this;
    candidate.copy = nullptr;
    candidate.texture = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    check_hresult(device->CreateTexture2D(&desc, nullptr, candidate.texture.put()));
    for (auto& view : candidate.views) {
      D3D11_UNORDERED_ACCESS_VIEW_DESC vd{};
      view->GetDesc(&vd);
      view = nullptr;
      check_hresult(device->CreateUnorderedAccessView(candidate.texture.get(), &vd, view.put()));
    }
    return candidate;
  }

  com_ptr<ID3D11Texture2D> backup_surface(ID3D11Device* device, ID3D11DeviceContext* context) const {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.BindFlags = 0;
    com_ptr<ID3D11Texture2D> backup;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, backup.put()))) return {};
    context->CopyResource(backup.get(), texture.get());
    return backup;
  }

  void replace_surface(ID3D11DeviceContext* context, ID3D11Texture2D* next) {
    context->CopyResource(texture.get(), next);
    if (!pad_edges) context->Flush();
  }

  void run(ID3D11Device* d, ID3D11DeviceContext* c, ID3D11Texture2D* raw, const Format& f) {
    com_ptr<ID3D11ShaderResourceView> srv;
    if (FAILED(d->CreateShaderResourceView(raw, nullptr, srv.put()))) {
      if (!copy) {
        D3D11_TEXTURE2D_DESC td;
        raw->GetDesc(&td);
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = 0;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        check_hresult(d->CreateTexture2D(&td, nullptr, copy.put()));
      }
      c->CopyResource(copy.get(), raw);
      check_hresult(d->CreateShaderResourceView(copy.get(), nullptr, srv.put()));
    }
    auto sv = srv.get();
    ID3D11UnorderedAccessView* uv[] = {views[0].get(), views[1].get()};
    auto cb = constants.get();
    if (icc) icc->bind_cs(c);
    c->CSSetShader(shader.get(), nullptr, 0);
    c->CSSetConstantBuffers(0, 1, &cb);
    c->CSSetShaderResources(0, 1, &sv);
    c->CSSetUnorderedAccessViews(0, 2, uv, nullptr);
    // QSV consumes a 16-aligned surface. Fill beyond the crop by replicating
    // the last selected pixel, never by reading an adjacent desktop pixel.
    c->Dispatch(pad_edges ? qsv::surface_extent(f.w) / 8 : (f.w + 7) / 8,
                pad_edges ? qsv::surface_extent(f.h) / 8 : (f.h + 7) / 8, 1);
    sv = nullptr;
    uv[0] = uv[1] = nullptr;
    c->CSSetShaderResources(0, 1, &sv);
    c->CSSetUnorderedAccessViews(0, 2, uv, nullptr);
    if (!pad_edges) c->Flush();  // QSV flushes after the same-device surface copy.
  }
};

struct CudaBuffer {
  Driver driver;
  void* context = nullptr;
  void* interop = nullptr;
  using Pair = int(WINAPI*)(unsigned, void**, void*);
  using Release = int(WINAPI*)(void*);
  Pair acquire = nullptr, release = nullptr;
  Release destroy = nullptr, unregister = nullptr;
  bool mapped = false;
  static void check(int status, const char* op) {
    if (status) throw std::runtime_error(std::string(op) + " CUDA=" + std::to_string(status));
  }
  void open(ID3D11Device* dx, ID3D11Buffer* buffer) {
    driver.open(L"nvcuda.dll");
    check(driver.symbol<int(WINAPI*)(unsigned)>("cuInit")(0), "cuInit");
    com_ptr<IDXGIDevice> d;
    check_hresult(dx->QueryInterface(__uuidof(IDXGIDevice), d.put_void()));
    com_ptr<IDXGIAdapter> a;
    check_hresult(d->GetAdapter(a.put()));
    int device = -1;
    check(driver.symbol<int(WINAPI*)(int*, IDXGIAdapter*)>("cuD3D11GetDevice")(&device, a.get()),
          "cuD3D11GetDevice");
    destroy = driver.symbol<Release>("cuCtxDestroy_v2");
    unregister = driver.symbol<Release>("cuGraphicsUnregisterResource");
    check(driver.symbol<int(WINAPI*)(void**, unsigned, int)>("cuCtxCreate_v2")(&context, 0, device),
          "cuCtxCreate");
    acquire = driver.symbol<Pair>("cuGraphicsMapResources");
    release = driver.symbol<Pair>("cuGraphicsUnmapResources");
    check(driver.symbol<int(WINAPI*)(void**, ID3D11Resource*, unsigned)>(
              "cuGraphicsD3D11RegisterResource")(&interop, buffer, 0),
          "cuGraphicsD3D11RegisterResource");
  }
  void* map(size_t minimum) {
    check(acquire(1, &interop, nullptr), "cuGraphicsMapResources");
    mapped = true;
    unsigned long long ptr = 0;
    size_t bytes = 0;
    check(driver.symbol<int(WINAPI*)(unsigned long long*, size_t*, void*)>(
              "cuGraphicsResourceGetMappedPointer_v2")(&ptr, &bytes, interop),
          "cuGraphicsResourceGetMappedPointer");
    if (bytes < minimum) throw std::runtime_error("undersized mapped planes");
    return reinterpret_cast<void*>(ptr);
  }
  void unmap() {
    check(release(1, &interop, nullptr), "cuGraphicsUnmapResources");
    mapped = false;
  }
  ~CudaBuffer() {
    if (mapped) release(1, &interop, nullptr);
    if (interop) unregister(interop);
    if (context) destroy(context);
  }
};

struct Nvidia {
  NV_ENC_INITIALIZE_PARAMS initial{};
  NV_ENC_CONFIG config{};
  int dynamic_rate{};

  static void limits(NV_ENC_CONFIG& cfg, const CastVideoPlan& plan) {
    auto& rc = cfg.rcParams;
    rc.targetQuality = rc.targetQualityLSB = 0;
    rc.averageBitRate = plan.target_bps;
    rc.maxBitRate = plan.peak_bps;
    rc.vbvBufferSize = plan.target_bps / 5;
    rc.vbvInitialDelay = 0;
  }
  void change(const CastVideoPlan& plan) {
    if (!dynamic_rate || !api.nvEncReconfigureEncoder || mapped || locked)
      throw std::runtime_error("NVENC dynamic bitrate unavailable");
    auto next = config;
    limits(next, plan);
    NV_ENC_RECONFIGURE_PARAMS args{NV_ENC_RECONFIGURE_PARAMS_VER};
    args.reInitEncodeParams = initial;
    args.reInitEncodeParams.encodeConfig = &next;
    args.forceIDR = !windows_cast::moonlight_continuity(plan);
    check(api.nvEncReconfigureEncoder(enc, &args), "reconfigure");
    config = next;
  }
  Driver driver;
  CudaBuffer cuda;
  NV_ENCODE_API_FUNCTION_LIST api{NV_ENCODE_API_FUNCTION_LIST_VER};
  void* enc = nullptr;
  NV_ENC_REGISTERED_PTR reg = nullptr;
  NV_ENC_OUTPUT_PTR buffer = nullptr;
  NV_ENC_INPUT_PTR mapped = nullptr;
  bool locked = false;
  UINT index = 0;
  static void check(NVENCSTATUS s, const char* where) {
    if (s != NV_ENC_SUCCESS)
      throw std::runtime_error(std::string(where) + " NVENC=" + std::to_string(s));
  }
  void bind(const Format& f, void* resource, UINT pitch) {
    NV_ENC_REGISTER_RESOURCE rr{NV_ENC_REGISTER_RESOURCE_VER};
    rr.resourceType =
        f.planar() ? NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR : NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    rr.width = f.w;
    rr.height = f.h;
    rr.pitch = pitch;
    rr.resourceToRegister = resource;
    rr.bufferFormat = f.planar() ? NV_ENC_BUFFER_FORMAT_YUV444_10BIT
                      : f.full   ? NV_ENC_BUFFER_FORMAT_AYUV
                      : f.hdr    ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT
                                 : NV_ENC_BUFFER_FORMAT_NV12;
    check(api.nvEncRegisterResource(enc, &rr), "register");
    reg = rr.registeredResource;
  }
  void create(ID3D11Device* d, const Format& f, Converter& converter,
              const CastVideoPlan* plan = nullptr) {
    driver.open(L"nvEncodeAPI64.dll");
    auto create_api =
        driver.symbol<NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*)>("NvEncodeAPICreateInstance");
    check(create_api(&api), "create API");
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open{NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
    open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open.device = d;
    open.apiVersion = NVENCAPI_VERSION;
    if (f.planar()) {
      cuda.open(d, converter.planes.get());
      open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
      open.device = cuda.context;
    }
    auto status = api.nvEncOpenEncodeSessionEx(&open, &enc);
    if (status == NV_ENC_ERR_NO_ENCODE_DEVICE || status == NV_ENC_ERR_UNSUPPORTED_DEVICE)
      throw failure(ErrorCode::unsupported_encoding, "hardware_hevc_unavailable",
                    "NVENC=" + std::to_string(status));
    check(status, "open");
    NV_ENC_PRESET_CONFIG pre{NV_ENC_PRESET_CONFIG_VER};
    pre.presetCfg.version = NV_ENC_CONFIG_VER;
    check(api.nvEncGetEncodePresetConfigEx(enc, NV_ENC_CODEC_HEVC_GUID, NV_ENC_PRESET_P4_GUID,
                                           NV_ENC_TUNING_INFO_LOW_LATENCY, &pre),
          "HEVC preset");
    auto cfg = pre.presetCfg;
    cfg.profileGUID = f.full  ? NV_ENC_HEVC_PROFILE_FREXT_GUID
                      : f.hdr ? NV_ENC_HEVC_PROFILE_MAIN10_GUID
                              : NV_ENC_HEVC_PROFILE_MAIN_GUID;
    cfg.frameIntervalP = 1;
    const bool manual_gop = plan && windows_cast::moonlight_continuity(*plan);
    cfg.gopLength = manual_gop ? NVENC_INFINITE_GOPLENGTH : 30;
    cfg.rcParams.enableLookahead = 0;
    cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
    cfg.rcParams.targetQuality = static_cast<uint8_t>(36 - 10 * f.quality);
    cfg.rcParams.averageBitRate = 0;
    cfg.rcParams.maxBitRate = 0;
    auto& he = cfg.encodeCodecConfig.hevcConfig;
    if (manual_gop) he.idrPeriod = NVENC_INFINITE_GOPLENGTH;
    he.chromaFormatIDC = f.full ? 3 : 1;
    he.inputBitDepth = he.outputBitDepth = f.hdr ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
    he.repeatSPSPPS = 1;
    auto& v = he.hevcVUIParameters;
    v.videoSignalTypePresentFlag = v.colourDescriptionPresentFlag = 1;
    v.videoFullRangeFlag = 0;
    if (!f.full) v.chromaSampleLocationFlag = v.chromaSampleLocationTop = v.chromaSampleLocationBot = 1;
    v.colourPrimaries = static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(f.primaries());
    v.transferCharacteristics = static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(f.transfer());
    v.colourMatrix = static_cast<NV_ENC_VUI_MATRIX_COEFFS>(f.matrix());
    NV_ENC_INITIALIZE_PARAMS init{NV_ENC_INITIALIZE_PARAMS_VER};
    init.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
    init.presetGUID = NV_ENC_PRESET_P4_GUID;
    init.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
    init.encodeWidth = init.darWidth = f.w;
    init.encodeHeight = init.darHeight = f.h;
    init.frameRateNum = f.fps;
    init.frameRateDen = 1;
    init.enablePTD = 1;
    init.encodeConfig = &cfg;
    if (plan) {
      NV_ENC_CAPS_PARAM caps{NV_ENC_CAPS_PARAM_VER};
      caps.capsToQuery = NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE;
      check(api.nvEncGetEncodeCaps(enc, init.encodeGUID, &caps, &dynamic_rate), "dynamic bitrate");
      limits(cfg, *plan);
      initial = init;
      config = cfg;
      initial.encodeConfig = &config;
    }
    check(api.nvEncInitializeEncoder(enc, plan ? &initial : &init), "initialize");
    if (!f.planar()) bind(f, converter.texture.get(), 0);
    NV_ENC_CREATE_BITSTREAM_BUFFER bb{NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
    check(api.nvEncCreateBitstreamBuffer(enc, &bb), "bitstream");
    buffer = bb.bitstreamBuffer;
  }
  void send(const Format& f, Converter& converter, Ticks pts, Writer& sink) {
    // A CUDA mapping is valid only until unmap. Register each mapped address.
    if (f.planar()) bind(f, cuda.map(converter.pitch * f.h * 3), converter.pitch);
    NV_ENC_MAP_INPUT_RESOURCE map{NV_ENC_MAP_INPUT_RESOURCE_VER};
    map.registeredResource = reg;
    check(api.nvEncMapInputResource(enc, &map), "map");
    mapped = map.mappedResource;
    NV_ENC_PIC_PARAMS pic{NV_ENC_PIC_PARAMS_VER};
    pic.inputWidth = f.w;
    pic.inputHeight = f.h;
    pic.inputBuffer = mapped;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = pts;
    pic.outputBitstream = buffer;
    pic.frameIdx = index++;
    if (sink.force_idr) pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    const auto sent = api.nvEncEncodePicture(enc, &pic);
    if (sent != NV_ENC_SUCCESS && sink.live && sink.live->trace())
      sink.live->trace()->add(CastMetric::encoder_error);
    check(sent, "send");
    sink.accepted();
    NV_ENC_LOCK_BITSTREAM lock{NV_ENC_LOCK_BITSTREAM_VER};
    lock.outputBitstream = buffer;
    check(api.nvEncLockBitstream(enc, &lock), "lock");
    locked = true;
    if (lock.outputTimeStamp != static_cast<uint64_t>(pts))
      throw std::runtime_error("NVENC changed PTS");
    sink.stage(lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes, pts,
               lock.pictureType == NV_ENC_PIC_TYPE_IDR);
    check(api.nvEncUnlockBitstream(enc, buffer), "unlock");
    locked = false;
    check(api.nvEncUnmapInputResource(enc, mapped), "unmap");
    mapped = nullptr;
    if (f.planar()) {
      check(api.nvEncUnregisterResource(enc, reg), "unregister CUDA pointer");
      reg = nullptr;
      cuda.unmap();
    }
  }
  void finish() {
    NV_ENC_PIC_PARAMS end{NV_ENC_PIC_PARAMS_VER};
    end.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
    check(api.nvEncEncodePicture(enc, &end), "EOS");
  }
  ~Nvidia() {
    if (!enc) return;
    if (locked) api.nvEncUnlockBitstream(enc, buffer);
    if (mapped) api.nvEncUnmapInputResource(enc, mapped);
    if (buffer) api.nvEncDestroyBitstreamBuffer(enc, buffer);
    if (reg) api.nvEncUnregisterResource(enc, reg);
    api.nvEncDestroyEncoder(enc);
  }
};

struct Amd {
  Driver driver;
  amf::AMFContextPtr context;
  amf::AMFComponentPtr encoder;
  bool manual_gop{};
  static void check(AMF_RESULT r, const char* where) {
    if (r != AMF_OK) throw std::runtime_error(std::string(where) + " AMF=" + std::to_string(r));
  }
  void confirm(const CastVideoPlan& plan) {
    amf_int64 method{}, target{}, peak{};
    check(encoder->GetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, &method), "method readback");
    check(encoder->GetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, &target), "target readback");
    check(encoder->GetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, &peak), "peak readback");
    if (method != AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR ||
        target != plan.target_bps || peak != plan.peak_bps)
      throw std::runtime_error("AMF rate readback mismatch");
  }
  void change(const CastVideoPlan& plan, unsigned previous_target) {
    const auto target = [&] {
      check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, amf_int64(plan.target_bps)), "target");
    };
    const auto peak = [&] {
      check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, amf_int64(plan.peak_bps)), "peak");
    };
    if (plan.target_bps < previous_target) {
      target();
      peak();
    } else {
      peak();
      target();
    }
    confirm(plan);
  }
  void create(ID3D11Device* device, const Format& f, const CastVideoPlan* plan = nullptr) {
    using namespace amf;
    if (f.full) throw std::runtime_error("AMF HEVC 4:4:4 unavailable");
    manual_gop = plan && windows_cast::moonlight_continuity(*plan);
    driver.open(L"amfrt64.dll");
    amf_uint64 version{};
    check(driver.symbol<AMFQueryVersion_Fn>("AMFQueryVersion")(&version), "version");
    AMFFactory* factory{};
    check(driver.symbol<AMFInit_Fn>("AMFInit")(version, &factory), "init");
    check(factory->CreateContext(&context), "context");
    check(context->InitDX11(device), "DX11");
    auto status = factory->CreateComponent(context, AMFVideoEncoder_HEVC, &encoder);
    if (status != AMF_OK)
      throw failure(ErrorCode::unsupported_encoding, "hardware_hevc_unavailable",
                    "AMF=" + std::to_string(status));
    AMFCapsPtr caps;
    check(encoder->GetCaps(&caps), "caps");
    if (caps->GetAccelerationType() != AMF_ACCEL_HARDWARE)
      throw failure(ErrorCode::unsupported_encoding, "hardware_hevc_unavailable", "AMF acceleration");
    auto set = [&](const wchar_t* key, amf_int64 value) {
      check(encoder->SetProperty(key, value), winrt::to_string(key).c_str());
    };
    set(AMF_VIDEO_ENCODER_HEVC_USAGE, 0);
    set(AMF_VIDEO_ENCODER_HEVC_PROFILE, f.hdr ? 2 : 1);
    set(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, f.hdr ? 10 : 8);
    set(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, manual_gop ? AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED
                                                               : AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_GOP_ALIGNED);
    set(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, 5);
    set(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, manual_gop ? 0 : 30);
    if (manual_gop) set(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, 0);
    if (plan) {
      set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
          AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR);
      set(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, plan->target_bps / 5);
      set(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, plan->peak_bps);
      set(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, plan->target_bps);
      check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false), "filler data");
      check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false), "frame skip");
    } else {
      set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, 0);
    }
    check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true), "low latency");
    set(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE, f.hdr ? 2 : 1);
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, f.hdr ? 2 : 1);
    set(AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC, f.transfer());
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, f.transfer());
    set(AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES, f.primaries());
    set(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, f.primaries());
    check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(f.w, f.h)), "size");
    check(encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(f.fps, 1)), "fps");
    check(encoder->Init(f.hdr ? AMF_SURFACE_P010 : AMF_SURFACE_NV12, f.w, f.h), "init HEVC");
    if (manual_gop) {
      AMFVariant size, idrs;
      check(encoder->GetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<AMFVariantStruct*>(&size)),
            "GOP size readback");
      check(encoder->GetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR, static_cast<AMFVariantStruct*>(&idrs)),
            "GOPs per IDR readback");
      const auto size_type = AMFVariantGetType(&size);
      const auto idrs_type = AMFVariantGetType(&idrs);
      if (size_type != AMF_VARIANT_INT64 || idrs_type != AMF_VARIANT_INT64)
        throw std::runtime_error("AMF SSC2 GOP readbacks must be INT64. GOP size type " + std::to_string(size_type) +
                                 ", GOPs per IDR type " + std::to_string(idrs_type));
      const auto gop_size = AMFVariantGetInt64(&size);
      const auto gops_per_idr = AMFVariantGetInt64(&idrs);
      if (gop_size != 0 || gops_per_idr != 0)
        throw std::runtime_error("AMF changed SSC2 GOP size to " + std::to_string(gop_size) +
                                 " and GOPs per IDR to " + std::to_string(gops_per_idr));
    }
    if (plan) return confirm(*plan);
    set(AMF_VIDEO_ENCODER_HEVC_QP_I, 34 - 10 * f.quality);
    set(AMF_VIDEO_ENCODER_HEVC_QP_P, 34 - 10 * f.quality);
  }
  void send(const Format& f, Converter& converter, Ticks pts, Writer& sink) {
    using namespace amf;
    AMFSurfacePtr surface;
    check(context->CreateSurfaceFromDX11Native(converter.texture.get(), &surface, nullptr), "surface");
    surface->SetPts(pts);
    surface->SetDuration(10000000 / f.fps);
    if (sink.force_idr || manual_gop) {
      check(surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                 amf_int64(sink.force_idr ? AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR
                                                        : AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_P)), "picture type");
    }
    if (sink.force_idr) {
      check(surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true), "repeat headers");
    }
    const auto sent = encoder->SubmitInput(surface);
    if (sent != AMF_OK && sink.live && sink.live->trace())
      sink.live->trace()->add(CastMetric::encoder_error);
    check(sent, "submit");
    sink.accepted();
    auto deadline = RecordingClock::now() + 2s;
    for (;;) {
      AMFDataPtr data;
      auto status = encoder->QueryOutput(&data);
      if (status != AMF_REPEAT) check(status, "output");
      if (data) {
        AMFBufferPtr buffer(data);
        if (!buffer || !buffer->GetNative() || !buffer->GetSize() || data->GetPts() != pts)
          throw std::runtime_error("AMF invalid output or PTS");
        amf_int64 kind{};
        check(data->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &kind), "frame type");
        const windows_cast::View raw{static_cast<const std::uint8_t*>(buffer->GetNative()), buffer->GetSize()};
        auto centered = center_amf_headers(raw, f.primaries(), f.transfer(), f.matrix());
        if (sink.last < 0 && (centered.empty() || kind != AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR))
          throw std::runtime_error("AMF first frame missing SPS or IDR");
        sink.stage(centered.empty() ? buffer->GetNative() : centered.data(),
                   centered.empty() ? buffer->GetSize() : centered.size(), pts,
                   kind == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR);
        return;
      }
      if (RecordingClock::now() >= deadline) throw std::runtime_error("AMF frame timeout");
      std::this_thread::sleep_for(1ms);
    }
  }
  void finish() {
    check(encoder->Drain(), "drain");
    auto deadline = RecordingClock::now() + 2s;
    for (;;) {
      amf::AMFDataPtr data;
      auto status = encoder->QueryOutput(&data);
      if (status == AMF_EOF) return;
      if (status != AMF_REPEAT) check(status, "drain output");
      if (data || RecordingClock::now() >= deadline)
        throw std::runtime_error("AMF unexpected drain output or timeout");
      std::this_thread::sleep_for(1ms);
    }
  }
  ~Amd() {
    if (encoder) {
      encoder->Terminate();
      encoder = nullptr;
    }
    if (context) context->Terminate();
  }
};

// The live and movie paths use the same converter and exactly one hardware
// session. Movie quality is never driven by a CastVideoPlan.
struct EncoderSet {
  explicit EncoderSet(const ResolvedRecording& spec) : mode(spec), format(mode) {}
  ResolvedRecording mode;
  Format format;
  com_ptr<ID3D11Device> device;
  com_ptr<ID3D11DeviceContext> context;
  Converter converter;
  std::unique_ptr<Nvidia> nvidia;
  std::unique_ptr<Amd> amd;
  std::unique_ptr<qsv::Encoder> intel;
  Writer writer;
  qsv::Sink intel_sink() {
    return {[this] { writer.accepted(); },
            [this](void* data, std::size_t size, Ticks pts, bool key) {
              writer.stage(data, size, pts, key);
            }, writer.force_idr};
  }

  qsv::Backend backend{};
  CastVideoPlan configured{};
  std::uint64_t attempted{};
  bool blocked{}, configured_manual_gop{};

  void create(const CastVideoPlan* plan) {
    if (nvidia || amd || intel) throw std::logic_error("HEVC session already open");
    const bool manual_gop = plan && windows_cast::moonlight_continuity(*plan);
    if (backend == qsv::Backend::intel) {
      try {
        intel = std::make_unique<qsv::Encoder>(device.get(), qsv::Format{
            format.w, format.h, format.fps, format.hdr, format.p3, format.quality,
            plan ? qsv::cast_kbps(plan->target_bps) : 0, plan ? qsv::cast_kbps(plan->peak_bps) : 0, manual_gop});
      } catch (const qsv::Unavailable& error) {
        throw failure(ErrorCode::unsupported_encoding, "intel_hevc_unavailable", error.what());
      }
    } else if (backend == qsv::Backend::nvidia) {
      nvidia = std::make_unique<Nvidia>();
      nvidia->create(device.get(), format, converter, plan);
    } else if (backend == qsv::Backend::amd) {
      amd = std::make_unique<Amd>();
      amd->create(device.get(), format, plan);
    } else {
      throw std::runtime_error("Unsupported recording adapter");
    }
    configured_manual_gop = manual_gop;
  }

  void open_encoder(qsv::Backend adapter, windows_cast::Sender* live) {
    backend = adapter;
    writer.live = live;
    if (!live) return create(nullptr);
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    writer.validate_sps = windows_cast::sunshine_sps_validator(static_cast<int>(format.w),
        static_cast<int>(format.h), format.hdr, format.p3, format.full);
#endif
    const auto& settings = mode.cast_settings.value();
    configured = live->configure(static_cast<int>(format.w), static_cast<int>(format.h),
                                  settings.preference, settings.frame_rate);
    attempted = configured.revision;
    try {
      create(&configured);
    } catch (...) {
      live->report(configured, CastVideoStatus::configuration_failed);
      throw;
    }
  }

  void drain() {
    if (nvidia) nvidia->finish();
    else if (intel) intel->finish(intel_sink());
    else if (amd) amd->finish();
  }

  void retire() {
    nvidia.reset();
    amd.reset();
    intel.reset();
    writer.live->retired();
  }

  // Apply a revision once. A partial property write or a driver error makes
  // the existing session untrusted. Only a new explicit rebuild can resume it.
  bool apply(const CastVideoPlan& plan) {
    auto& live = *writer.live;
    if (plan.revision <= attempted)
      return plan.revision == attempted && !blocked && (!plan.suspended || plan.probe);
    attempted = plan.revision;
    if (plan.suspended && !plan.probe) {
      live.report(plan, CastVideoStatus::suspended);
      return false;
    }
    try {
      // The host may have encoded its capability frame before the transport
      // was selected. Switch GOP policy once when an active plan negotiates it.
      const bool switch_gop = !blocked && !plan.probe &&
                              configured_manual_gop != windows_cast::moonlight_continuity(plan);
      if (plan.rebuild || switch_gop) {
        drain();
        retire();
        if (plan.rebuild) {
          const auto current = live.freeze();
          if (!current || current->revision != plan.revision) {
            blocked = true;
            return false;
          }
        }
        create(&plan);
      } else if (blocked) {
        live.report(plan, CastVideoStatus::configuration_failed);
        return false;
      } else if (plan.target_bps != configured.target_bps || plan.peak_bps != configured.peak_bps) {
        if (nvidia) nvidia->change(plan);
        else if (amd) amd->change(plan, configured.target_bps);
        else intel->change(qsv::cast_kbps(plan.target_bps), qsv::cast_kbps(plan.peak_bps), intel_sink());
      }
      configured = plan;
      blocked = false;
      return true;
    } catch (...) {
      retire();
      blocked = true;
      live.report(plan, CastVideoStatus::configuration_failed);
      if (!live.active() || !live.first_idr_at()) throw;
      return false;
    }
  }

  // A new marker on already submitted pixels is still a repeat. A retry
  // refers only to a conversion the hardware has not accepted yet.
  enum class InputOrigin { converted, retry, repeat };

  // Snapshot taken before the ROI conversion (or a static refresh).
  bool encode_converted(Ticks pts, const std::optional<CastVideoPlan>& frozen,
                        std::uint64_t capture_revision = 0,
                        const std::function<bool()>& still_current = {},
                        const windows_cast::CaptureEvidence* evidence = nullptr,
                        InputOrigin origin = InputOrigin::converted) {
    auto* live = writer.live;
    auto* trace = live ? live->trace().get() : nullptr;
    writer.accepted_at = {};
    if (live) {
      if (trace && origin == InputOrigin::retry) trace->add(CastMetric::win_retry_try);
      if (!frozen || !apply(*frozen)) {
        if (trace) trace->add(CastMetric::win_apply_block);
        return false;
      }
      // A slow reconfigure can overlap a stop or a new source generation.
      // Never retag a texture with a plan read after conversion.
      if (!live->eligible(*frozen, evidence)) {
        if (trace) trace->add(CastMetric::win_post_plan);
        return false;
      }
      if (still_current && !still_current()) {
        if (trace) trace->add(CastMetric::win_post_gate);
        return false;
      }
    }
    bool staging = live != nullptr;
    try {
      if (live) {
        const auto force = live->stage_input(pts, *frozen, frozen->target_bps,
                                              frozen->peak_bps, capture_revision, evidence);
        staging = false;
        if (!force) {
          if (trace) trace->add(CastMetric::win_stage_race);
          return false;
        }
        writer.force_idr = *force;
        writer.ahead_input = origin != InputOrigin::repeat && evidence && evidence->ahead() ? evidence->sequence() : 0;
        if (trace) {
          if (origin == InputOrigin::repeat) trace->batch({{CastMetric::submit}, {CastMetric::refresh}});
          else if (origin == InputOrigin::retry) trace->batch({{CastMetric::submit}, {CastMetric::win_retry_submit}});
          else trace->add(CastMetric::submit);
        }
      }
      if (nvidia) nvidia->send(format, converter, pts, writer);
      else if (intel) intel->send(converter.texture.get(), pts, intel_sink());
      else amd->send(format, converter, pts, writer);
      return true;
    } catch (...) {
      if (!live) throw;
      if (staging && trace) trace->add(CastMetric::win_stage_error);
      retire();
      blocked = true;
      live->report(*frozen, CastVideoStatus::encoder_failed);
      if (!live->active() || !live->first_idr_at()) throw;
      return false;
    }
  }

  // The GPU holds one converted ROI. Keep provenance attached to its pixels
  // across submission, asynchronous output, and any number of static repeats.
  RetainedSurface retained;
  std::optional<FrozenSurfaceCapture> pixels;
  void retain(const CastVideoPlan& plan, Ticks pts, const windows_cast::CaptureEvidence* evidence) {
    retained = {plan.generation, plan.admission_revision};
    pixels.reset();
    if (evidence && evidence->matches(plan))
      pixels.emplace(FrozenSurfaceCapture{plan, *evidence, pts});
  }
  std::optional<windows_cast::CaptureEvidence> renewal(
      const CastVideoPlan& plan, const windows_cast::CaptureAdmission& admission) const {
    if (!pixels || plan.suspended || plan.probe || plan.generation != retained.generation ||
        windows_cast::moonlight_continuity(plan) != windows_cast::moonlight_continuity(pixels->plan)) return {};
    if (plan.admission_revision == retained.revision) {
      if (pixels->submitted) return {};  // Plain repeat, no new approval.
    } else if (!windows_cast::moonlight_continuity(plan) || !pixels->matches(retained, plan)) {
      return {};  // Neither preflight nor a legacy surface can be promoted.
    }
    return admission.renewal(plan, pixels->evidence);
  }
  bool encode_retained(Ticks pts, const CastVideoPlan& plan, const std::function<bool()>& still_current,
                       InputOrigin origin = InputOrigin::converted,
                       const windows_cast::CaptureEvidence* renewed = nullptr) {
    const auto* evidence = renewed ? renewed : pixels ? &pixels->evidence : nullptr;
    const auto tag = renewed ? plan.admission_revision : retained.revision;
    const bool sent = encode_converted(pts, plan, tag, still_current, evidence, origin);
    if (pixels && writer.accepted_at != CaptureTime{}) {
      // QSV can accept this input and return an older output or MORE_DATA.
      // Commit only this surface. Pending inputs already hold frozen copies.
      pixels->submitted = true;
      if (renewed) {
        retained.revision = tag;
        pixels->plan = plan;
        pixels->evidence = *renewed;
      }
    }
    return sent;
  }
};
}  // namespace

struct WindowsRecordingVideo::Impl : EncoderSet {
  using Queue = CaptureQueue<capture::Direct3D11CaptureFrame>;
  using Frame = capture::Direct3D11CaptureFrame;
  struct Refresh {
    std::shared_ptr<Queue> inbox = std::make_shared<Queue>();
    capture::Direct3D11CaptureFramePool pool{nullptr};
    capture::GraphicsCaptureSession session{nullptr};
    CastVideoPlan plan;
    ~Refresh() { retire_refresh(*inbox, session, pool); }
  };
  std::shared_ptr<Queue> queue = std::make_shared<Queue>();
  WindowsDisplayInfo frozen;
  capture::GraphicsCaptureItem item{nullptr};
  capture::Direct3D11CaptureFramePool pool{nullptr};
  capture::GraphicsCaptureSession session{nullptr};
  dx::Direct3D11::IDirect3DDevice runtime_device{nullptr};
  std::optional<windows_recording::WakeSignal> notify;
  std::optional<RefreshProfile> profile;
  std::shared_ptr<RecordingScopeGate> scope_gate;
  bool borderless_allowed{};
  RefreshRequest request;
  std::unique_ptr<Refresh> refresh;
  Frame frame{nullptr};
  bool from_refresh{};
  CaptureTime received{}, effective{};
  Ticks source_ticks{};
  std::uint64_t sequence{};
  struct Backup {
    com_ptr<ID3D11Texture2D> image;
    std::optional<FrozenSurfaceCapture> proof;
    explicit operator bool() const noexcept { return bool(image); }
  };
  ProtectedHistory<Backup> history;
  // This is the trusted primary cursor. The queue also tracks selected
  // supplemental images, without turning a future stamp into a watermark.
  Ticks last_source = -1;
  const WindowsCaptureOptions capture_options;
  Impl(const ResolvedRecording& spec, WindowsCaptureOptions options)
      : EncoderSet(spec), capture_options(options) {}
  ~Impl() { close(); }
  void close() noexcept {
    queue->close();
    if (frame) queue->reject({CastMetric::win_reject_unconsumed}, from_refresh);
    frame = nullptr;
    refresh.reset();
    retained = {};
    pixels.reset();
    history = {};
    received = {};
    notify.reset();
    runtime_device = nullptr;
    if (session) {
      try {
        session.Close();
      } catch (...) {
      }
      session = nullptr;
    }
    if (pool) {
      try {
        pool.Close();
      } catch (...) {
      }
      pool = nullptr;
    }
    item = nullptr;
  }
  void prepare(const WindowsDisplayInfo& display, windows_cast::Sender* live) {
    frozen = display;
    com_ptr<IDXGIFactory4> factory;
    check_hresult(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
    com_ptr<IDXGIAdapter1> adapter;
    check_hresult(factory->EnumAdapterByLuid({display.dxgi_adapter_low, display.dxgi_adapter_high},
                                             IID_PPV_ARGS(adapter.put())));
    DXGI_ADAPTER_DESC1 desc{};
    check_hresult(adapter->GetDesc1(&desc));
    backend = qsv::backend(desc.VendorId);
    if (backend == qsv::Backend::unsupported)
      throw failure(ErrorCode::unsupported_encoding, "hardware_hevc_unavailable", display.gpu_name);
    if (backend == qsv::Backend::intel && format.full)
      throw failure(ErrorCode::unsupported_encoding, "chroma_444", "QSV HEVC requires 4:2:0");
    check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                    nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr,
                                    context.put()));
    context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    converter.create(device.get(), format, display, mode.selection.local_pixels,
                     backend == qsv::Backend::intel, capture_options);
    open_encoder(backend, live);
  }
  static std::unique_ptr<Impl> configure(ResolvedRecording mode, windows_cast::Sender* live,
                                         WindowsCaptureOptions options) {
    const auto cast = mode.target == RecordingTarget::cast;
    if (!valid_video_policy(mode))
      throw failure(ErrorCode::invalid_input, "cast_settings");
    auto& selection = mode.selection;
    auto state = windows_query_recording_display(selection.display.id.value);
    if (!state) throw state.error();
    if (selection.display.capture_size_px != state.value().snapshot.capture_size_px)
      throw failure(ErrorCode::display_configuration_changed, "display_size");
    if (cast && !matches_selected_display(selection.display, state.value(), false))
      throw failure(ErrorCode::display_configuration_changed, "display_identity");
    if (incompatible_range(mode.format.range, state.value().snapshot.dynamic_range))
      throw failure(ErrorCode::display_configuration_changed, "display_range");
    auto roi = selection.local_pixels;
    if (!contains_roi(selection.display.capture_size_px, roi) || ((roi.width | roi.height) & 1))
      throw failure(ErrorCode::invalid_input, "selection_out_of_bounds");
    for (;;) {
      try {
        auto result = std::make_unique<Impl>(mode, options);
        result->prepare(state.value(), live);
        return result;
      } catch (...) {
        auto error = caught(ErrorCode::unsupported_encoding, "current_format");
        if (cast || mode.chroma != RecordingChroma::yuv444 ||
            error.code != ErrorCode::unsupported_encoding)
          throw error;
        error.safe_context["reason"] = "chroma_444";
        fallback_to_420(mode, std::move(error));
      }
    }
  }
  void check_size(winrt::Windows::Graphics::SizeInt32 size) {
    if (PixelSize{size.Width, size.Height} != mode.selection.display.capture_size_px)
      throw failure(ErrorCode::display_configuration_changed, "display_size");
  }
  void start(const windows_recording::WakeSignal& wake, const WindowsBorderlessAccess& access,
             RecordingDiagnostic* border) {
    com_ptr<IInspectable> inspect;
    check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspect.put()));
    auto rt = inspect.as<dx::Direct3D11::IDirect3DDevice>();
    auto make =
        winrt::get_activation_factory<capture::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    check_hresult(make->CreateForMonitor(reinterpret_cast<HMONITOR>(mode.selection.display.id.value),
                                         winrt::guid_of<capture::GraphicsCaptureItem>(),
                                         winrt::put_abi(item)));
    check_size(item.Size());
    if (writer.live) {
      queue->live = true;
      queue->trace = writer.live->trace();
    }
    item.Closed([state = queue, wake](auto&&, auto&&) noexcept {
      if (state->target_closed()) wake.notify();
    });
    pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
        rt, dx::DirectXPixelFormat::R16G16B16A16Float, 5, item.Size());
    pool.FrameArrived([state = queue, wake](auto&& source, auto&&) {
      if (state->receive(source)) wake.notify();
    });
    session = pool.CreateCaptureSession(item);
    try {
      session.MinUpdateInterval(0ms);
    } catch (const winrt::hresult_error&) {
    }
    start_session(session, access, border);
    if (writer.live) {
      runtime_device = rt;
      notify = wake;
      if (matches_selected_display(mode.selection.display, frozen, true)) profile = read_profile(session);
      using Status = winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
      borderless_allowed = access.allowed && access.source == WindowsBorderlessAccess::Source::capability &&
                           access.native_code == static_cast<std::uint32_t>(Status::Allowed);
    }
  }
  // Only the recording worker touches the sessions. The callback owns a
  // distinct inbox per request, never an Impl or a pointer to the sender.
  bool capture_open() const noexcept { return !queue->closed && (!scope_gate || scope_gate->open()); }
  bool refresh_allowed(const CastVideoPlan& plan) const {
    return writer.live && capture_open() && writer.live->eligible(plan) &&
           capture_open() && request.current(plan, RecordingClock::now());
  }
  bool validated_refresh_allowed(const CastVideoPlan& plan, const windows_cast::CaptureEvidence* evidence) const {
    if (!windows_cast::moonlight_continuity(plan)) return refresh_allowed(plan);
    return evidence && capture_open() && writer.live->eligible(plan, evidence) && capture_open() &&
           request.accepts(plan, *evidence, source_ticks, received, RecordingClock::now());
  }
  bool no_newer_primary(Ticks through, CaptureTime floor) const noexcept {
    return queue->idle_after_discard([&](const Queue::Sample& sample) {
      return primary_discard(sample.ticks, through, sample.received, floor);
    });
  }
  bool check_refresh_source() {
    if (!item || !session || !profile || read_profile(session) != profile) return false;
    check_size(item.Size());
    const auto current = windows_query_recording_display(frozen.monitor);
    return current && same_refresh_display(frozen, current.value(), mode.selection.local_pixels);
  }
  void request_refresh(const CastVideoPlan& plan, CaptureTime floor) {
    if (!writer.live || !profile || !notify || !runtime_device || !pool || frame ||
        !no_newer_primary(last_source, floor) || !request.claim(plan, floor, RecordingClock::now())) return;
    refresh.reset();
    if (!refresh_allowed(plan)) return;
    try {
      if (!check_refresh_source()) return;
      auto shot = std::make_unique<Refresh>();
      shot->inbox->live = true;
      shot->inbox->sequence = queue->sequence;
      shot->inbox->floor = request.lower;
      shot->inbox->trace = queue->trace;
      shot->plan = plan;
      shot->pool = capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
          runtime_device, dx::DirectXPixelFormat::R16G16B16A16Float, 1, item.Size());
      shot->pool.FrameArrived([state = shot->inbox, parent = queue, wake = *notify,
                               expires = request.expires](auto&& source, auto&&) {
        if (!parent->closed && state->receive(source, expires)) wake.notify();
      });
      shot->session = shot->pool.CreateCaptureSession(item);
      if (!copy_profile(shot->session, *profile, borderless_allowed) ||
          !no_newer_primary(last_source, floor) || !refresh_allowed(plan)) return;
      shot->session.StartCapture();
      if (read_profile(shot->session) != profile || !refresh_allowed(plan)) return;
      refresh = std::move(shot);
    } catch (...) {
      // Optional refresh failures never fall back to a different monitor,
      // pixel format or access request. The main session is still the source.
      // Re-throw protection loss rather than treating it as an empty shot.
      writer.live->require_protection();
    }
  }
  bool poll_refresh() {
    if (!refresh || !refresh_allowed(refresh->plan)) return false;
    auto& inbox = *refresh->inbox;
    Frame candidate{nullptr};
    CaptureTime at{}, bounded{};
    Ticks source{};
    std::uint64_t order{};
    {
      std::lock_guard lock(inbox.mutex);
      if (inbox.closed) return false;
      if (inbox.pending.empty()) return true;  // Still within the one-shot deadline.
      auto& sample = inbox.pending.front();
      candidate = std::move(sample.frame);
      source = sample.ticks;
      at = sample.received;
      bounded = sample.effective();
      order = sample.sequence;
      inbox.pending.clear();
    }
    auto reason = CastMetric::win_reject_stamp;
    try {
      if (source <= last_source) {
        inbox.reject({CastMetric::win_reject_order}, true);
        return false;
      }
      if (auto why = request.rejection(source, at, RecordingClock::now())) {
        inbox.reject(why, true);
        return false;
      }
      reason = CastMetric::win_reject_geometry;
      check_size(candidate.ContentSize());
      reason = CastMetric::win_reject_texture;
      (void)texture(candidate, true);
      reason = CastMetric::win_reject_profile;
      if (read_profile(refresh->session) != profile || !check_refresh_source()) {
        inbox.reject({reason}, true);
        return false;
      }
      reason = CastMetric::win_reject_gate;
      if (!refresh_allowed(refresh->plan)) {
        inbox.reject({reason}, true);
        return false;
      }
      if (!queue->select_shot(source, at, request.source_floor, &reason)) {
        inbox.reject({reason}, true);
        return false;
      }
      frame = std::move(candidate);
      received = at;
      effective = bounded;
      source_ticks = source;
      sequence = order;
      from_refresh = true;
      return true;
    } catch (...) {
      inbox.reject({reason}, true);
      writer.live->require_protection();
      return false;
    }
  }
  std::optional<RecordingClock::time_point> poll(CaptureTime floor, bool local_only) {
    if (frame) queue->reject({CastMetric::win_reject_unconsumed}, from_refresh);
    frame = nullptr;
    received = {};
    if (std::exchange(from_refresh, false) || local_only) refresh.reset();
    if (!pool) throw failure(ErrorCode::precondition_failed, "capture_closed");
    {
      std::lock_guard lock(queue->mutex);
      if (writer.live) queue->floor = floor;
      if (writer.live && local_only) queue->discard(CastMetric::win_reject_suspended);
      while (!queue->pending.empty()) {
        auto next = std::move(queue->pending.front());
        queue->pending.pop_front();
        Ticks pts;
        auto reason = CastMetric::win_reject_stamp;
        try {
          pts = writer.live ? next.ticks : next.frame.SystemRelativeTime().count();
          if (writer.live) {
            if (auto why = capture_time_rejection(pts, next.received, floor)) {
              queue->reject(why);
              continue;
            }
          }
          reason = CastMetric::win_reject_geometry;
          check_size(next.frame.ContentSize());
        } catch (...) {
          queue->reject({reason});
          throw;
        }
        if (pts <= last_source) {
          queue->reject({CastMetric::win_reject_order});
          continue;
        }
        if (frame && queue->trace) queue->trace->batch({{CastMetric::replaced}, {CastMetric::win_coalesced}});
        if (!writer.live || !next.ahead()) last_source = pts;
        source_ticks = pts;
        if (writer.live) effective = next.effective();
        sequence = next.sequence;
        received = next.received;
        frame = std::move(next.frame);
        if (!writer.live) break;
      }
    }
    if (refresh && (frame || !poll_refresh())) refresh.reset();
    if (!frame) {
      if (auto error = queue->take_failure()) throw std::move(*error);
      return {};
    }
    // WGC's SystemRelativeTime and MSVC steady_clock both use QPC since boot.
    if (queue->trace) {
      if (from_refresh) queue->trace->batch({{CastMetric::picked}, {CastMetric::win_shot_picked}});
      else queue->trace->add(CastMetric::picked);
    }
    return writer.live ? effective : RecordingClock::time_point{std::chrono::duration_cast<RecordingClock::duration>(
        winrt::Windows::Foundation::TimeSpan{source_ticks})};
  }
  bool idle() const noexcept {
    return !frame && queue->idle() && (!refresh || refresh->inbox->idle());
  }
  com_ptr<ID3D11Texture2D> texture(const Frame& current, bool supplementary = false) const {
    const auto access =
        current.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> raw;
    check_hresult(access->GetInterface(IID_PPV_ARGS(raw.put())));
    D3D11_TEXTURE2D_DESC desc{};
    raw->GetDesc(&desc);
    const PixelSize size{static_cast<int>(desc.Width), static_cast<int>(desc.Height)};
    if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || !contains_roi(size, mode.selection.local_pixels))
      throw failure(ErrorCode::unsupported_pixel_format, "capture_texture");
    if (supplementary) {
      com_ptr<ID3D11Device> owner;
      raw->GetDevice(owner.put());
      if (size != frozen.snapshot.capture_size_px || owner.get() != device.get())
        throw failure(ErrorCode::display_configuration_changed, "refresh_texture");
    }
    return raw;
  }
  bool preserve(RetainedSurface next) {
    return history.preserve(*writer.live, retained, next, [this] {
      return Backup{converter.backup_surface(device.get(), context.get()), pixels};
    });
  }
  bool restore(const CastVideoPlan& plan, RetainedSurface desired) {
    if (retained == desired) return true;
    auto* live = writer.live;
    const auto backup = history.restore(*live, plan, desired);
    if (!backup || !preserve(desired) || !idle() ||
        !live->reusable_capture(plan, desired.revision)) return false;
    converter.replace_surface(context.get(), backup.image.get());
    retained = desired;
    pixels = backup.proof;
    return true;
  }
  bool has_frozen_capture(const CastVideoPlan& current, std::uint64_t tag) const {
    return pixels && !pixels->submitted && retained.revision == tag && windows_cast::moonlight_continuity(current) &&
           !blocked && attempted <= pixels->plan.revision && pixels->matches(retained, current);
  }
  // A failed optional shot must not overwrite the last authorized ROI.
  // Stage into a temporary surface with the same converters and view formats.
  bool convert_refresh(const Frame& current, const CastVideoPlan& plan, const windows_cast::CaptureEvidence* evidence,
                       ShotConversion& shot) {
    if (!refresh || !validated_refresh_allowed(plan, evidence)) return false;
    shot.reason = CastMetric::win_reject_newer;
    if (!no_newer_primary(last_source, request.source_floor)) return false;
    try {
      shot.reason = CastMetric::win_reject_texture;
      auto raw = texture(current, true);
      shot.reason = CastMetric::win_reject_conversion;
      auto candidate = converter.candidate_surface(device.get());
      shot.stage = ShotConversion::Stage::run;
      candidate.run(device.get(), context.get(), raw.get(), format);
      shot.stage = ShotConversion::Stage::converted;
      if (queue->trace) queue->trace->batch({{CastMetric::convert}, {CastMetric::win_shot_convert}});
      shot.reason = CastMetric::win_reject_profile;
      if (read_profile(refresh->session) != profile || !check_refresh_source()) return false;
      shot.reason = CastMetric::win_reject_history;
      if (!preserve({plan.generation, plan.admission_revision})) return false;
      shot.reason = CastMetric::win_reject_gate;
      if (!validated_refresh_allowed(plan, evidence)) return false;
      shot.reason = CastMetric::win_reject_newer;
      if (!no_newer_primary(last_source, request.source_floor)) return false;
      retained = {};
      shot.reason = CastMetric::win_reject_conversion;
      converter.replace_surface(context.get(), candidate.texture.get());
      return true;
    } catch (...) {
      try {
        writer.live->require_protection();
      } catch (...) {
        // Protection loss bypasses the caller's normal rejection path.
        if (shot.stage == ShotConversion::Stage::run && queue->trace)
          queue->trace->add(CastMetric::win_convert_error);
        throw;
      }
      return false;
    }
  }
  bool submit(Ticks pts, bool repeat_live_frame, const std::optional<CastVideoPlan>& plan,
              std::uint64_t capture_revision, const windows_cast::CaptureEvidence* evidence) {
    auto* live = writer.live;
    const auto block = [&](CastMetric reason = CastMetric::win_repeat_block) {
      if (live && live->trace()) {
        if (repeat_live_frame && reason != CastMetric::win_repeat_block)
          live->trace()->batch({{reason}, {CastMetric::win_repeat_block}});
        else live->trace()->add(reason);
      }
      return false;
    };
    if (live) {
      if (!plan) return block(CastMetric::win_pre_plan);
      if (!capture_open()) return block(CastMetric::win_pre_gate);
      if (!live->eligible(*plan, evidence)) return block(CastMetric::win_pre_plan);
    }
    if (repeat_live_frame) {
      // Static WGC targets can stop issuing FrameArrived. Retain only the
      // converted ROI on the GPU, never the original display surface.
      if (!live || pts <= writer.last || !pool || !retained.generation) return block();
      if (evidence) {
        // Only a proof issued by the worker for these exact, still-current
        // pixels may accompany a new marker. Check for arrivals again after
        // any GPU backup or reconfiguration, just before staging the input.
        if (!pixels || capture_revision != plan->admission_revision || !evidence->matches(*plan) ||
            retained.generation != plan->generation || pts < pixels->first_pts ||
            evidence->sequence() != pixels->evidence.sequence() ||
            evidence->original() != pixels->evidence.original() ||
            evidence->received() != pixels->evidence.received() || !idle()) return block();
        const bool promotion = retained.revision != capture_revision;
        if (promotion && (!windows_cast::moonlight_continuity(*plan) || !pixels->matches(retained, *plan) ||
                          !preserve({plan->generation, capture_revision}))) return block();
        check_size(item.Size());
        return encode_retained(pts, *plan, [this, promotion] {
          return capture_open() && (!promotion || check_refresh_source()) && capture_open() && idle();
        }, pixels->submitted ? InputOrigin::repeat : InputOrigin::retry, evidence);
      }
      if (has_frozen_capture(*plan, capture_revision)) {
        if (!idle() || pts < pixels->first_pts) return block();
        check_size(item.Size());
        const auto captured = pixels->plan;
        return encode_retained(pts, captured, [this] { return capture_open() && idle(); }, InputOrigin::retry);
      }
      if (!plan->probe && !restore(*plan, {plan->generation, capture_revision})) return block();
      auto current = [&] {
        if (!capture_open() || !idle()) return false;
        // Local probes may sample the surface but can never promote it.
        if (plan->probe) return plan->suspended && !capture_revision;
        return !plan->suspended && retained.matches(*plan, capture_revision,
            live->reusable_capture(*plan, capture_revision));
      };
      if (!current()) return block();
      check_size(item.Size());
      if (!plan->probe && pixels && pixels->evidence.matches(*plan))
        return encode_retained(pts, *plan, current, pixels->submitted ? InputOrigin::repeat : InputOrigin::retry);
      return encode_converted(pts, plan, capture_revision, current, nullptr, InputOrigin::repeat);
    }
    if (!frame || pts < 0 || pts <= writer.last)
      throw failure(ErrorCode::precondition_failed, "invalid_frame");
    if (live && (capture_revision != plan->admission_revision || !evidence || !evidence->matches(*plan) ||
                 evidence->sequence() != sequence || evidence->received() != received ||
                 evidence->original() != capture_point(source_ticks)))
      return block(CastMetric::win_pre_tag);
    auto current = std::exchange(frame, nullptr);
    if (from_refresh) {
      ShotConversion shot;
      const auto converted = live && convert_refresh(current, *plan, evidence, shot);
      current = nullptr;
      from_refresh = false;
      refresh.reset();
      if (!converted) {
        queue->reject_shot(shot);
        return false;
      }
      retain(*plan, pts, evidence);
      return encode_retained(pts, *plan, [this] {
        return capture_open() && no_newer_primary(last_source, request.source_floor);
      });
    }
    com_ptr<ID3D11Texture2D> raw;
    try {
      raw = texture(current);
    } catch (...) {
      queue->reject({CastMetric::win_reject_texture});
      throw;
    }
    if (live && !preserve({plan->generation, capture_revision})) {
      queue->reject({CastMetric::win_reject_history});
      return false;
    }
    auto encode = [&] {
      retained = {};
      pixels.reset();
      try {
        converter.run(device.get(), context.get(), raw.get(), format);
      } catch (...) {
        if (queue->trace) queue->trace->add(CastMetric::win_convert_error);
        throw;
      }
      if (queue->trace) queue->trace->add(CastMetric::convert);
      // Retain these pixels even if a plan race vetoes this submission.
      if (live) {
        retain(*plan, pts, evidence);
        return encode_retained(pts, *plan, [this] { return capture_open(); });
      }
      return encode_converted(pts, plan);
    };
    try {
      return encode();
    } catch (...) {
      auto reason = caught(ErrorCode::unsupported_encoding, "chroma_444");
      if (writer.live || !format.full || !nvidia || writer.last >= 0 ||
          reason.code != ErrorCode::unsupported_encoding)
        throw;
      // CUDA map/register and NVENC rejection can first happen on a real
      // frame. Reuse its WGC surface and PTS before exposing the first frame.
      nvidia.reset();
      converter = {};
      fallback_to_420(mode, std::move(reason));
      format = Format(mode);
      converter.create(device.get(), format, frozen, mode.selection.local_pixels, false, capture_options);
      nvidia = std::make_unique<Nvidia>();
      nvidia->create(device.get(), format, converter);
      return encode();
    }
  }
};

WindowsRecordingVideo::WindowsRecordingVideo(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WindowsRecordingVideo::~WindowsRecordingVideo() = default;
const ResolvedRecording& WindowsRecordingVideo::actual_spec() const noexcept { return impl_->mode; }
bool WindowsRecordingVideo::may_delay_output() const noexcept { return impl_->intel != nullptr; }

std::shared_ptr<CastSink> windows_recording_video_detail::capability_sink(RecordingTarget target) {
  if (target == RecordingTarget::cast) return std::make_shared<CastQueue>();
  return {};
}

Result<ResolvedRecording, Error> WindowsRecordingVideo::resolve(
    const RecordingQuery& query, WindowsCaptureOptions options) {
  using Out = Result<ResolvedRecording, Error>;
  try {
    if (!valid_video_white(query.target, query.format.hdr_reference_white, query.cast_settings))
      return Out::failure(failure(ErrorCode::invalid_input, "cast_settings"));
    auto mode = video_policy(query);
    auto& roi = mode.selection.local_pixels;
    if (!contains_roi(mode.selection.display.capture_size_px, roi))
      return Out::failure(failure(ErrorCode::invalid_input, "selection_out_of_bounds"));
    roi.width &= ~1;
    roi.height &= ~1;
    if (roi.empty()) return Out::failure(failure(ErrorCode::invalid_input, "selection_too_small"));
    // Use the same rate-control mode and initial plan as the real launch.
    // Only a movie query can fall back to a different chroma mode.
    auto queue = capability_sink(mode.target);
    std::optional<windows_cast::Sender> probe;
    if (queue) probe.emplace(std::move(queue));
    return Out::success(Impl::configure(mode, probe ? &*probe : nullptr, options)->mode);
  } catch (...) {
    return Out::failure(caught(ErrorCode::unsupported_encoding, "current_format"));
  }
}
Result<std::unique_ptr<WindowsRecordingVideo>, Error> WindowsRecordingVideo::open(
    const RecordingRequest& request, const std::filesystem::path& path,
    windows_recording::WakeSignal wake, WindowsBorderlessAccess access, RecordingDiagnostic* border,
    windows_cast::Sender* live, WindowsCaptureOptions options) {
  using Out = Result<std::unique_ptr<WindowsRecordingVideo>, Error>;
  try {
    if (bool(request.cast) != bool(live) || bool(live) != (request.resolved.target == RecordingTarget::cast))
      return Out::failure(failure(ErrorCode::precondition_failed, "invalid_cast_sink"));
    auto impl = Impl::configure(request.resolved, live, options);
    impl->scope_gate = request.scope_gate;
    if (live) {
      // Configuration can block inside the driver. Recheck before WGC.
      live->require_protection();
      if (!live->active()) return Out::failure(failure(ErrorCode::capture_failed, "cast_closed"));
    } else {
      try {
        impl->writer.open(path, impl->format);
      } catch (...) {
        return Out::failure(caught(ErrorCode::path_not_writable, "video_open"));
      }
    }
    impl->start(wake, access, border);
    return Out::success(
        std::unique_ptr<WindowsRecordingVideo>(new WindowsRecordingVideo(std::move(impl))));
  } catch (...) {
    return Out::failure(caught(ErrorCode::capture_failed, "capture_start"));
  }
}
Result<std::optional<RecordingClock::time_point>, Error> WindowsRecordingVideo::poll_frame(
    RecordingClock::time_point floor, bool local_only) {
  using Out = Result<std::optional<RecordingClock::time_point>, Error>;
  try {
    return Out::success(impl_->poll(floor, local_only));
  } catch (...) {
    return Out::failure(caught(ErrorCode::capture_failed, "capture_frame"));
  }
}
RecordingClock::time_point WindowsRecordingVideo::frame_original_at() const noexcept {
  return impl_->frame && impl_->writer.live ? capture_point(impl_->source_ticks) : RecordingClock::time_point{};
}
RecordingClock::time_point WindowsRecordingVideo::frame_received_at() const noexcept {
  return impl_->frame ? impl_->received : RecordingClock::time_point{};
}
std::uint64_t WindowsRecordingVideo::frame_sequence() const noexcept {
  return impl_->frame ? impl_->sequence : 0;
}
void WindowsRecordingVideo::request_refresh(const CastVideoPlan& plan, RecordingClock::time_point floor) {
  impl_->request_refresh(plan, floor);
}
void WindowsRecordingVideo::cancel_refresh() noexcept {
  if (impl_->frame) impl_->queue->reject({CastMetric::win_reject_cancel}, impl_->from_refresh);
  impl_->frame = nullptr;
  impl_->received = {};
  impl_->from_refresh = false;
  impl_->refresh.reset();
}
void WindowsRecordingVideo::update_idle(const CastVideoPlan& plan) {
  if (!plan.suspended || plan.probe || !impl_->writer.live || !impl_->writer.live->eligible(plan)) return;
  cancel_refresh();
  impl_->history = {};
  impl_->pixels.reset();
  (void)impl_->apply(plan);
}
bool WindowsRecordingVideo::has_surface() const noexcept {
  return impl_->retained.generation && impl_->idle();
}
std::optional<windows_cast::CaptureEvidence> WindowsRecordingVideo::renewal(
    const CastVideoPlan& plan, const windows_cast::CaptureAdmission& admission) const {
  if (!impl_->writer.live || !impl_->capture_open() || !impl_->idle()) return {};
  const auto proof = impl_->renewal(plan, admission);
  if (!proof || (plan.admission_revision != impl_->retained.revision && !impl_->check_refresh_source())) return {};
  return proof;
}
std::optional<std::uint64_t> WindowsRecordingVideo::retained_revision(const CastVideoPlan& plan) const {
  if (!impl_->writer.live) return {};
  const auto idle = impl_->idle();
  if (idle && has_frozen_capture(plan, impl_->retained.revision)) return impl_->retained.revision;
  return impl_->history.select(*impl_->writer.live, impl_->retained, plan, idle);
}
bool WindowsRecordingVideo::has_frozen_capture(const CastVideoPlan& plan, std::uint64_t capture_revision) const {
  return impl_->has_frozen_capture(plan, capture_revision);
}
Result<RecordingClock::time_point, Error> WindowsRecordingVideo::submit_frame(
    std::chrono::nanoseconds pts, bool repeat_live_frame, std::optional<CastVideoPlan> frozen,
    std::uint64_t capture_revision, const windows_cast::CaptureEvidence* evidence) {
  using Out = Result<RecordingClock::time_point, Error>;
  try {
    if (!impl_->submit(media_ticks(pts), repeat_live_frame, frozen, capture_revision, evidence))
      return Out::success(RecordingClock::time_point{});
    return Out::success(impl_->writer.accepted_at);
  } catch (...) {
    return Out::failure(caught(ErrorCode::capture_failed, "encode_frame"));
  }
}
std::function<void()> WindowsRecordingVideo::stop_ingress() const {
  return [state = impl_->queue]() noexcept { state->closed.store(true); };
}
void WindowsRecordingVideo::close_capture() noexcept { impl_->close(); }
std::optional<Error> WindowsRecordingVideo::take_capture_failure() {
  return impl_->queue->take_failure();
}
Result<WindowsRecordingVideo::Completion, Error> WindowsRecordingVideo::finish(
    std::chrono::nanoseconds duration) {
  using Out = Result<Completion, Error>;
  std::optional<Error> drain_failure;
  close_capture();
  if (impl_->writer.live) return Out::success({impl_->writer.samples, {}});
  try {
    impl_->drain();
  } catch (...) {
    auto error = caught(ErrorCode::capture_failed, "encoder_drain");
    // A delayed encoder may fail after handing off complete access units.
    // Never retry a failed write or publish a video with no decodable prefix.
    if (!impl_->intel || !impl_->writer.samples || error.code != ErrorCode::capture_failed)
      return Out::failure(std::move(error));
    drain_failure = std::move(error);
  }
  try {
    impl_->writer.finish(media_ticks(duration));
    return Out::success({impl_->writer.samples, std::move(drain_failure)});
  } catch (...) {
    return Out::failure(caught(ErrorCode::path_not_writable, "video_finalize"));
  }
}
}  // namespace hdrshot

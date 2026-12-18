#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "windows_recording_video.hpp"
#include "windows_recording_video_detail.hpp"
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

struct Format {
  UINT w, h, fps;
  bool hdr, p3, full;
  int quality;
  explicit Format(const ResolvedRecording& mode)
      : w(static_cast<UINT>(mode.selection.local_pixels.width)),
        h(static_cast<UINT>(mode.selection.local_pixels.height)),
        fps(static_cast<UINT>(mode.format.frame_rate)),
        hdr(mode.format.range == RecordingRange::hdr),
        p3(!hdr && mode.format.sdr_gamut == RecordingSdrGamut::display_p3),
        full(mode.chroma == RecordingChroma::yuv444),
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
  com_ptr<IMFSinkWriter> writer;
  DWORD track{};
  com_ptr<IMFSample> pending;
  Ticks last = -1;
  std::size_t samples{};
  RecordingClock::time_point accepted_at{};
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
              bool align_for_qsv = false) {
    pad_edges = align_for_qsv;
    const bool legacy = display.advanced_color_mode == 0;
    if (legacy) {
      auto uploaded = WindowsIccGpuTransform::create(d, display.icc_profile);
      if (!uploaded) throw uploaded.error();
      icc = uploaded.value();
    }
    auto white = WindowsColor::scrgb_to_edr_scale(display.source_white);
    if (!white) throw white.error();
    // An SDR-only desktop has no absolute scale. Anchor its diffuse white
    // at 203 nits for HDR output. Native HDR scRGB is always 80 nits/unit.
    const float scale = f.hdr ? (display.source_white.hdr_active ? 80.f : 203.f) : white.value();
    pitch = (f.w * 2 + 255) & ~255u;
    struct {
      int x, y, w, h;
      float scale;
      UINT pitch;
      UINT padding[2];
    } values{roi.x, roi.y, roi.width, roi.height, scale, pitch, {}};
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
  void create(ID3D11Device* d, const Format& f, Converter& converter) {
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
    cfg.gopLength = 30;
    cfg.rcParams.enableLookahead = 0;
    cfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
    cfg.rcParams.targetQuality = static_cast<uint8_t>(36 - 10 * f.quality);
    cfg.rcParams.averageBitRate = 0;
    cfg.rcParams.maxBitRate = 0;
    auto& he = cfg.encodeCodecConfig.hevcConfig;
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
    check(api.nvEncInitializeEncoder(enc, &init), "initialize");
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
    check(api.nvEncEncodePicture(enc, &pic), "send");
    sink.accepted_at = RecordingClock::now();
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
  static void check(AMF_RESULT r, const char* where) {
    if (r != AMF_OK) throw std::runtime_error(std::string(where) + " AMF=" + std::to_string(r));
  }
  void create(ID3D11Device* device, const Format& f) {
    using namespace amf;
    if (f.full) throw std::runtime_error("AMF HEVC 4:4:4 unavailable");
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
    set(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, 1);
    set(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, 5);
    set(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, 30);
    set(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, 0);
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
    set(AMF_VIDEO_ENCODER_HEVC_QP_I, 34 - 10 * f.quality);
    set(AMF_VIDEO_ENCODER_HEVC_QP_P, 34 - 10 * f.quality);
  }
  void send(const Format& f, Converter& converter, Ticks pts, Writer& sink) {
    using namespace amf;
    AMFSurfacePtr surface;
    check(context->CreateSurfaceFromDX11Native(converter.texture.get(), &surface, nullptr), "surface");
    surface->SetPts(pts);
    surface->SetDuration(10000000 / f.fps);
    check(encoder->SubmitInput(surface), "submit");
    sink.accepted_at = RecordingClock::now();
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
        auto centered = center_amf_headers(
            {static_cast<const std::uint8_t*>(buffer->GetNative()), buffer->GetSize()},
            f.primaries(), f.transfer(), f.matrix());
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
}  // namespace
struct WindowsRecordingVideo::Impl {
  using Queue = CaptureQueue<capture::Direct3D11CaptureFrame>;
  std::shared_ptr<Queue> queue = std::make_shared<Queue>();
  WindowsDisplayInfo frozen;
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
    return {[this] { writer.accepted_at = RecordingClock::now(); },
            [this](void* data, std::size_t size, Ticks pts, bool key) {
              writer.stage(data, size, pts, key);
            }};
  }
  capture::GraphicsCaptureItem item{nullptr};
  capture::Direct3D11CaptureFramePool pool{nullptr};
  capture::GraphicsCaptureSession session{nullptr};
  capture::Direct3D11CaptureFrame frame{nullptr};
  Ticks last_source = -1;
  explicit Impl(const ResolvedRecording& spec) : mode(spec), format(mode) {}
  ~Impl() { close(); }
  void close() noexcept {
    queue->close();
    frame = nullptr;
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
  void prepare(const WindowsDisplayInfo& display) {
    frozen = display;
    com_ptr<IDXGIFactory4> factory;
    check_hresult(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
    com_ptr<IDXGIAdapter1> adapter;
    check_hresult(factory->EnumAdapterByLuid({display.dxgi_adapter_low, display.dxgi_adapter_high},
                                             IID_PPV_ARGS(adapter.put())));
    DXGI_ADAPTER_DESC1 desc{};
    check_hresult(adapter->GetDesc1(&desc));
    const auto backend = qsv::backend(desc.VendorId);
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
                     backend == qsv::Backend::intel);
    if (backend == qsv::Backend::intel) {
      try {
        intel = std::make_unique<qsv::Encoder>(device.get(), qsv::Format{
            format.w, format.h, format.fps, format.hdr, format.p3, format.quality});
      } catch (const qsv::Unavailable& error) {
        throw failure(ErrorCode::unsupported_encoding, "intel_hevc_unavailable", error.what());
      }
    } else if (backend == qsv::Backend::nvidia) {
      nvidia = std::make_unique<Nvidia>();
      nvidia->create(device.get(), format, converter);
    } else {
      amd = std::make_unique<Amd>();
      amd->create(device.get(), format);
    }
  }
  static std::unique_ptr<Impl> configure(ResolvedRecording mode) {
    auto& selection = mode.selection;
    auto state = windows_query_recording_display(selection.display.id.value);
    if (!state) throw state.error();
    if (selection.display.capture_size_px != state.value().snapshot.capture_size_px)
      throw failure(ErrorCode::display_configuration_changed, "display_size");
    if (incompatible_range(mode.format.range, state.value().snapshot.dynamic_range))
      throw failure(ErrorCode::display_configuration_changed, "display_range");
    auto roi = selection.local_pixels;
    if (!contains_roi(selection.display.capture_size_px, roi) || ((roi.width | roi.height) & 1))
      throw failure(ErrorCode::invalid_input, "selection_out_of_bounds");
    for (;;) {
      try {
        auto result = std::make_unique<Impl>(mode);
        result->prepare(state.value());
        return result;
      } catch (...) {
        auto error = caught(ErrorCode::unsupported_encoding, "current_format");
        if (mode.chroma != RecordingChroma::yuv444 || error.code != ErrorCode::unsupported_encoding)
          throw error;
        error.safe_context["reason"] = "chroma_444";
        mode.fallback = std::move(error);
        mode.chroma = RecordingChroma::yuv420;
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
  }
  std::optional<RecordingClock::time_point> poll() {
    frame = nullptr;
    if (!pool) throw failure(ErrorCode::precondition_failed, "capture_closed");
    std::lock_guard lock(queue->mutex);
    while (!queue->pending.empty()) {
      auto next = std::move(queue->pending.front());
      queue->pending.pop_front();
      check_size(next.ContentSize());
      auto pts = next.SystemRelativeTime().count();
      if (pts <= last_source) continue;
      last_source = pts;
      frame = std::move(next);
      break;
    }
    if (!frame) {
      if (auto error = queue->take_failure()) throw std::move(*error);
      return {};
    }
    // WGC's SystemRelativeTime and MSVC steady_clock both use QPC since boot.
    return RecordingClock::time_point{std::chrono::duration_cast<RecordingClock::duration>(
        winrt::Windows::Foundation::TimeSpan{last_source})};
  }
  void submit(Ticks pts) {
    if (!frame || pts < 0 || pts <= writer.last)
      throw failure(ErrorCode::precondition_failed, "invalid_frame");
    auto current = std::exchange(frame, nullptr);
    auto access =
        current.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
    com_ptr<ID3D11Texture2D> raw;
    check_hresult(access->GetInterface(IID_PPV_ARGS(raw.put())));
    D3D11_TEXTURE2D_DESC td{};
    raw->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        !contains_roi({static_cast<int>(td.Width), static_cast<int>(td.Height)},
                      mode.selection.local_pixels))
      throw failure(ErrorCode::unsupported_pixel_format, "capture_texture");
    auto encode = [&] {
      converter.run(device.get(), context.get(), raw.get(), format);
      if (nvidia)
        nvidia->send(format, converter, pts, writer);
      else if (intel)
        intel->send(converter.texture.get(), pts, intel_sink());
      else
        amd->send(format, converter, pts, writer);
    };
    try {
      encode();
    } catch (...) {
      auto reason = caught(ErrorCode::unsupported_encoding, "chroma_444");
      if (!format.full || !nvidia || writer.last >= 0 || reason.code != ErrorCode::unsupported_encoding)
        throw;
      // CUDA map/register and NVENC rejection can first happen on a real
      // frame. Reuse its WGC surface and PTS before exposing the first frame.
      nvidia.reset();
      converter = {};
      mode.fallback = std::move(reason);
      mode.chroma = RecordingChroma::yuv420;
      format = Format(mode);
      converter.create(device.get(), format, frozen, mode.selection.local_pixels);
      nvidia = std::make_unique<Nvidia>();
      nvidia->create(device.get(), format, converter);
      encode();
    }
  }
};

WindowsRecordingVideo::WindowsRecordingVideo(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WindowsRecordingVideo::~WindowsRecordingVideo() = default;
const ResolvedRecording& WindowsRecordingVideo::actual_spec() const noexcept { return impl_->mode; }
bool WindowsRecordingVideo::may_delay_output() const noexcept { return impl_->intel != nullptr; }

Result<ResolvedRecording, Error> WindowsRecordingVideo::resolve(const RecordingQuery& query) {
  using Out = Result<ResolvedRecording, Error>;
  try {
    ResolvedRecording mode{query.selection,
                           query.format,
                           query.format.chroma_preference == RecordingChromaPreference::prefer_444
                               ? RecordingChroma::yuv444
                               : RecordingChroma::yuv420,
                           {},
                           query.audio};
    auto& roi = mode.selection.local_pixels;
    if (!contains_roi(mode.selection.display.capture_size_px, roi))
      return Out::failure(failure(ErrorCode::invalid_input, "selection_out_of_bounds"));
    roi.width &= ~1;
    roi.height &= ~1;
    if (roi.empty()) return Out::failure(failure(ErrorCode::invalid_input, "selection_too_small"));
    return Out::success(Impl::configure(mode)->mode);
  } catch (...) {
    return Out::failure(caught(ErrorCode::unsupported_encoding, "current_format"));
  }
}
Result<std::unique_ptr<WindowsRecordingVideo>, Error> WindowsRecordingVideo::open(
    const RecordingRequest& request, const std::filesystem::path& path,
    windows_recording::WakeSignal wake, WindowsBorderlessAccess access, RecordingDiagnostic* border) {
  using Out = Result<std::unique_ptr<WindowsRecordingVideo>, Error>;
  try {
    auto impl = Impl::configure(request.resolved);
    try {
      impl->writer.open(path, impl->format);
    } catch (...) {
      return Out::failure(caught(ErrorCode::path_not_writable, "video_open"));
    }
    impl->start(wake, access, border);
    return Out::success(
        std::unique_ptr<WindowsRecordingVideo>(new WindowsRecordingVideo(std::move(impl))));
  } catch (...) {
    return Out::failure(caught(ErrorCode::capture_failed, "capture_start"));
  }
}
Result<std::optional<RecordingClock::time_point>, Error> WindowsRecordingVideo::poll_frame() {
  using Out = Result<std::optional<RecordingClock::time_point>, Error>;
  try {
    return Out::success(impl_->poll());
  } catch (...) {
    return Out::failure(caught(ErrorCode::capture_failed, "capture_frame"));
  }
}
Result<RecordingClock::time_point, Error> WindowsRecordingVideo::submit_frame(std::chrono::nanoseconds pts) {
  using Out = Result<RecordingClock::time_point, Error>;
  try {
    impl_->submit(media_ticks(pts));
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
  try {
    if (impl_->nvidia)
      impl_->nvidia->finish();
    else if (impl_->intel)
      impl_->intel->finish(impl_->intel_sink());
    else
      impl_->amd->finish();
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

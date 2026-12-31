#include "windows_recording_qsv.hpp"
#include "windows_recording_video_amf_vui.hpp"

#include <dxgi1_2.h>
#include <vpl/mfxdispatcher.h>
#include <vpl/mfxmemory.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

namespace hdrshot::qsv {
namespace {
using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

void check(mfxStatus status, const char* what) {
  if (status != MFX_ERR_NONE)
    throw std::runtime_error(std::string("QSV ") + what + ": " + std::to_string(status));
}

void check_parameters(mfxStatus status, const Parameters& actual, Format wanted, const char* stage) {
  // A driver can normalize nonessential defaults, but may never silently
  // substitute software, change colour, reorder pictures or resize the ROI.
  if (status != MFX_WRN_INCOMPATIBLE_VIDEO_PARAM) check(status, stage);
  if (!actual.matches(wanted))
    throw std::runtime_error(std::string("QSV changed HEVC format at ") + stage +
                             " (" + std::to_string(status) + ")");
}

void require_runtime(mfxStatus status, const char* stage) {
  if (status != MFX_ERR_NONE)
    throw Unavailable(std::string("QSV ") + stage + ": " + std::to_string(status));
}

mfxU16 quantizer(Format f) {
  // oneVPL subtracts 6 * (bit depth - 8) from HEVC CQP values.
  return static_cast<mfxU16>(34 - 10 * f.quality + (f.hdr ? 12 : 0));
}

mfxU16 aligned(unsigned value, unsigned unit) {
  return static_cast<mfxU16>((value + unit - 1) & ~(unit - 1));
}
}  // namespace

unsigned cast_kbps(unsigned bps) {
  if (!bps || bps % 1000 || bps / 1000 > 65535)
    throw std::invalid_argument("QSV cast rate cannot be represented exactly");
  return bps / 1000;
}

Parameters::Parameters(Format f) {
  if (!f.width || !f.height || ((f.width | f.height) & 1) || f.width > 16384 || f.height > 16384 ||
      !f.fps || f.fps > 120 || f.quality < 0 || f.quality > 2 ||
      (!!f.target_kbps != !!f.peak_kbps) || f.target_kbps > f.peak_kbps || f.peak_kbps > 65535)
    throw std::invalid_argument("QSV invalid video format");
  video.AsyncDepth = 1;
  video.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;
  auto& m = video.mfx;
  m.CodecId = MFX_CODEC_HEVC;
  m.CodecProfile = static_cast<mfxU16>(f.hdr ? MFX_PROFILE_HEVC_MAIN10 : MFX_PROFILE_HEVC_MAIN);
  m.TargetUsage = MFX_TARGETUSAGE_BALANCED;
  m.GopPicSize = 30;
  m.GopRefDist = 1;
  if (f.target_kbps) {
    m.RateControlMethod = MFX_RATECONTROL_VBR;
    m.TargetKbps = static_cast<mfxU16>(f.target_kbps);
    m.MaxKbps = static_cast<mfxU16>(f.peak_kbps);
  } else {
    m.RateControlMethod = MFX_RATECONTROL_CQP;
    m.QPI = m.QPP = m.QPB = quantizer(f);
  }
  auto& i = m.FrameInfo;
  i.FourCC = f.hdr ? MFX_FOURCC_P010 : MFX_FOURCC_NV12;
  i.BitDepthLuma = i.BitDepthChroma = f.hdr ? 10 : 8;
  i.Shift = f.hdr ? 1 : 0;
  i.ChromaFormat = MFX_CHROMAFORMAT_YUV420;
  i.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
  i.FrameRateExtN = f.fps;
  i.FrameRateExtD = 1;
  i.AspectRatioW = i.AspectRatioH = 1;
  i.Width = static_cast<mfxU16>(surface_extent(f.width));
  i.Height = static_cast<mfxU16>(surface_extent(f.height));
  i.CropW = static_cast<mfxU16>(f.width);
  i.CropH = static_cast<mfxU16>(f.height);

  signal.Header = {MFX_EXTBUFF_VIDEO_SIGNAL_INFO, sizeof(signal)};
  signal.VideoFormat = 5;  // unspecified source, explicit colour description
  signal.VideoFullRange = 0;
  signal.ColourDescriptionPresent = 1;
  signal.ColourPrimaries = static_cast<mfxU16>(f.primaries());
  signal.TransferCharacteristics = static_cast<mfxU16>(f.transfer());
  signal.MatrixCoefficients = static_cast<mfxU16>(f.matrix());
  hevc.Header = {MFX_EXTBUFF_HEVC_PARAM, sizeof(hevc)};
  hevc.PicWidthInLumaSamples = aligned(f.width, 8);
  hevc.PicHeightInLumaSamples = aligned(f.height, 8);
  extensions[0] = &signal.Header;
  extensions[1] = &hevc.Header;
  video.ExtParam = extensions;
  video.NumExtParam = 2;
}

bool Parameters::matches(Format f) const {
  const auto& m = video.mfx;
  const auto& i = m.FrameInfo;
  const auto depth = f.hdr ? 10 : 8;
  const auto multiplier = std::max<unsigned>(1, m.BRCParamMultiplier);
  const bool rate = f.target_kbps
                        ? m.RateControlMethod == MFX_RATECONTROL_VBR &&
                              m.TargetKbps * multiplier == f.target_kbps &&
                              m.MaxKbps * multiplier == f.peak_kbps
                        : m.RateControlMethod == MFX_RATECONTROL_CQP &&
                              m.QPI == quantizer(f) && m.QPP == quantizer(f);
  return video.IOPattern == MFX_IOPATTERN_IN_VIDEO_MEMORY && video.AsyncDepth == 1 &&
         m.CodecId == MFX_CODEC_HEVC &&
         m.CodecProfile == (f.hdr ? MFX_PROFILE_HEVC_MAIN10 : MFX_PROFILE_HEVC_MAIN) &&
         rate && m.GopRefDist == 1 && !m.EncodedOrder &&
         hevc.PicWidthInLumaSamples == aligned(f.width, 8) &&
         hevc.PicHeightInLumaSamples == aligned(f.height, 8) &&
         i.FourCC == static_cast<mfxU32>(f.hdr ? MFX_FOURCC_P010 : MFX_FOURCC_NV12) &&
         i.ChromaFormat == MFX_CHROMAFORMAT_YUV420 && i.PicStruct == MFX_PICSTRUCT_PROGRESSIVE &&
         i.BitDepthLuma == depth && i.BitDepthChroma == depth && i.Shift == (f.hdr ? 1 : 0) &&
         !i.CropX && !i.CropY && i.CropW == f.width && i.CropH == f.height &&
         i.Width >= i.CropW && i.Height >= i.CropH && i.FrameRateExtD &&
         i.FrameRateExtN == std::uint64_t(f.fps) * i.FrameRateExtD &&
         signal.ColourDescriptionPresent == 1 && !signal.VideoFullRange &&
         signal.ColourPrimaries == f.primaries() && signal.TransferCharacteristics == f.transfer() &&
         signal.MatrixCoefficients == f.matrix();
}

Stream::Stream(Format format, mfxSession session, mfxU32 buffer_size,
               decltype(&MFXVideoENCODE_EncodeFrameAsync) encode,
               decltype(&MFXVideoCORE_SyncOperation) sync)
    : format_(format), session_(session), encode_(encode), sync_(sync),
      bytes_(std::size_t(buffer_size) + 31), capacity_(buffer_size) {
  void* address = bytes_.data();
  auto space = bytes_.size();
  aligned_ = static_cast<mfxU8*>(std::align(32, capacity_, address, space));
  if (!capacity_ || !aligned_) throw std::invalid_argument("QSV empty bitstream buffer");
}

void Stream::send(mfxFrameSurface1& surface, std::int64_t pts, const Sink& sink) {
  if (closed_ || pts <= last_ || (last_ < 0 && pts != 0 && !format_.target_kbps) || pending_.size() >= 8)
    throw std::runtime_error("QSV invalid input order or excessive latency");
  // oneVPL timestamps use 90 kHz. Keep original 100 ns MP4 timestamps even
  // for successive WGC inputs which map to the same 90 kHz tick.
  const auto stamp = static_cast<mfxU64>(pts / 10000 * 90 + pts % 10000 * 90 / 10000);
  surface.Data.TimeStamp = last_ < 0 ? stamp : std::max<mfxU64>(token_ + 1, stamp);
  // A sync failure can leave the runtime using our bitstream storage. Never
  // reuse it on the interruption path. State closes the session before freeing it.
  closed_ = true;
  submit(&surface, pts, sink);
  closed_ = false;
}

void Stream::finish(const Sink& sink) {
  if (closed_) return;
  closed_ = true;
  while (submit(nullptr, 0, sink)) {}
  if (!pending_.empty()) throw std::runtime_error("QSV drain lost a frame");
}

bool Stream::submit(mfxFrameSurface1* input, std::int64_t pts, const Sink& sink) {
  stream_ = {};
  stream_.Data = aligned_;
  stream_.MaxLength = capacity_;
  stream_.TimeStamp = static_cast<mfxU64>(MFX_TIMESTAMP_UNKNOWN);
  control_ = {};
  const bool force_idr = input && (last_ < 0 || sink.force_idr);
  if (force_idr) control_.FrameType = MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF;
  else if (input && format_.manual_gop) control_.FrameType = MFX_FRAMETYPE_P | MFX_FRAMETYPE_REF;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  mfxSyncPoint point{};
  for (;;) {
    const auto status = encode_(session_, control_.FrameType ? &control_ : nullptr, input, &stream_, &point);
    if (status == MFX_WRN_DEVICE_BUSY && !point && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
      continue;
    }
    if (status != MFX_ERR_MORE_DATA) check(status, "submit");
    if (input) {
      sink.accepted();
      last_ = pts;
      token_ = input->Data.TimeStamp;
      pending_.push_back({token_, pts});
    }
    if (status == MFX_ERR_MORE_DATA) return false;
    break;
  }
  if (!point || pending_.empty()) throw std::runtime_error("QSV unexpected output");
  for (;;) {
    auto status = sync_(session_, point, 50);
    if (status == MFX_WRN_IN_EXECUTION && std::chrono::steady_clock::now() < deadline) continue;
    check(status, "sync");
    break;
  }
  if (stream_.Data != aligned_ || !stream_.DataLength ||
      stream_.DataOffset > capacity_ || stream_.DataLength > capacity_ - stream_.DataOffset ||
      stream_.TimeStamp != pending_.front().token || (stream_.FrameType & MFX_FRAMETYPE_B))
    throw std::runtime_error("QSV invalid or reordered bitstream");
  auto* data = stream_.Data + stream_.DataOffset;
  bool key = false;
  auto centered = windows_recording_video_detail::center_qsv_headers(
      {data, stream_.DataLength}, format_.primaries(), format_.transfer(), format_.matrix(),
      {format_.width, format_.height, format_.hdr ? 10u : 8u}, first_, key);
  sink.stage(centered.empty() ? data : centered.data(),
             centered.empty() ? stream_.DataLength : centered.size(), pending_.front().pts, key);
  first_ = false;
  pending_.pop_front();
  return true;
}

namespace {
unsigned adapter_index(ID3D11Device* device) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC target{};
  ComPtr<IDXGIFactory1> factory;
  if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
      FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&target)) ||
      backend(target.VendorId) != Backend::intel ||
      FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
    throw Unavailable("QSV requires the display's Intel adapter");
  for (unsigned index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> candidate;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(factory->EnumAdapters1(index, &candidate))) break;
    if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
        desc.AdapterLuid.LowPart == target.AdapterLuid.LowPart &&
        desc.AdapterLuid.HighPart == target.AdapterLuid.HighPart)
      return index;
  }
  throw Unavailable("QSV display adapter lost");
}

void filter(mfxLoader loader, const char* name, mfxU32 number, char* text = nullptr) {
  auto config = MFXCreateConfig(loader);
  mfxVariant value{};
  value.Version.Version = MFX_VARIANT_VERSION;
  value.Type = text ? MFX_VARIANT_TYPE_PTR : MFX_VARIANT_TYPE_U32;
  if (text) value.Data.Ptr = text;
  else value.Data.U32 = number;
  if (!config || MFXSetConfigFilterProperty(config, reinterpret_cast<const mfxU8*>(name), value))
    throw Unavailable(std::string("QSV filter ") + name);
}

struct Surface {
  mfxFrameSurface1* frame{};
  explicit Surface(mfxSession session) {
    check(MFXMemory_GetSurfaceForEncode(session, &frame), "get video surface");
    if (!frame || !frame->FrameInterface || !frame->FrameInterface->Release)
      throw std::runtime_error("QSV missing frame interface");
  }
  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;
  ~Surface() { frame->FrameInterface->Release(frame); }

  // The surface owns this texture. GetNativeHandle does not AddRef.
  ID3D11Texture2D* texture(ID3D11Device* device, Format format) const {
    mfxHDL resource{};
    mfxResourceType type{};
    if (!frame->FrameInterface->GetNativeHandle ||
        frame->FrameInterface->GetNativeHandle(frame, &resource, &type) != MFX_ERR_NONE ||
        !resource || type != MFX_RESOURCE_DX11_TEXTURE)
      throw std::runtime_error("QSV requires D3D11 video memory");
    auto* tex = static_cast<ID3D11Texture2D*>(resource);
    ComPtr<ID3D11Device> owner;
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDevice(&owner);
    tex->GetDesc(&desc);
    if (owner.Get() != device || desc.ArraySize != 1 || desc.MipLevels != 1 ||
        desc.Format != (format.hdr ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12) ||
        desc.Width < surface_extent(format.width) || desc.Height < surface_extent(format.height))
      throw std::runtime_error("QSV incompatible D3D11 surface");
    return tex;
  }
};
}  // namespace

struct Encoder::State {
  Format format;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  mfxLoader loader{};
  mfxSession session{};
  bool initialized = false;
  std::unique_ptr<Stream> stream;

  State(ID3D11Device* d, Format f) : format(f), device(d) {}
  ~State() {
    if (initialized) MFXVideoENCODE_Close(session);
    if (session) MFXClose(session);
    if (loader) MFXUnload(loader);
  }

  void open() {
    const unsigned index = adapter_index(device.Get());
    device->GetImmediateContext(&context);
    loader = MFXLoad();
    if (!loader) throw Unavailable("QSV loader");
    // Use the dispatcher's Intel hardware fast path. DXGI adapter index is
    // a filter, not the implementation index passed to MFXCreateSession.
    char name[] = "mfx-gen";
    filter(loader, "mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE);
    filter(loader, "mfxImplDescription.ImplName", 0, name);
    filter(loader, "mfxImplDescription.VendorID", 0x8086);
    filter(loader, "mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11);
    filter(loader, "DXGIAdapterIndex", index);
    mfxVersion version{};
    require_runtime(MFXCreateSession(loader, 0, &session), "MFXCreateSession");
    if (!session) throw Unavailable("QSV missing session");
    require_runtime(MFXQueryVersion(session, &version), "MFXQueryVersion");
    if (version.Major < 2) throw Unavailable("QSV requires oneVPL 2.x hardware");
    require_runtime(MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, device.Get()),
                    "MFXVideoCORE_SetHandle");

    configure(false);
  }

  void configure(bool reset) {
    Parameters requested(format), negotiated(format), active(format);
    auto status = MFXVideoENCODE_Query(session, &requested.video, &negotiated.video);
    check_parameters(status, negotiated, format, "Query");
    if (reset) {
      status = MFXVideoENCODE_Reset(session, &negotiated.video);
      check_parameters(status, negotiated, format, "Reset");
    } else {
      status = MFXVideoENCODE_Init(session, &negotiated.video);
      initialized = status >= MFX_ERR_NONE;
      check_parameters(status, negotiated, format, "Init");
    }
    if (format.target_kbps) {
      // Do not mistake an untouched requested rate for device readback.
      active.video.mfx.TargetKbps = active.video.mfx.MaxKbps = 0;
      active.video.mfx.RateControlMethod = 0;
    }
    check(MFXVideoENCODE_GetVideoParam(session, &active.video), "read HEVC parameters");
    check_parameters(MFX_ERR_NONE, active, format, "GetVideoParam");
    // Check the allocation contract during resolution, before starting WGC.
    Surface(session).texture(device.Get(), format);
    const auto& m = active.video.mfx;
    const auto size = std::uint64_t(m.BufferSizeInKB) * std::max<unsigned>(1, m.BRCParamMultiplier) * 1024;
    if (!size || size > 256u * 1024 * 1024) throw std::runtime_error("QSV invalid bitstream size");
    stream = std::make_unique<Stream>(format, session, static_cast<mfxU32>(size),
                                      MFXVideoENCODE_EncodeFrameAsync, MFXVideoCORE_SyncOperation);
  }
};

Encoder::Encoder(ID3D11Device* device, Format format) : state_(std::make_unique<State>(device, format)) {
  state_->open();
}
Encoder::~Encoder() = default;

void Encoder::send(ID3D11Texture2D* texture, std::int64_t pts, const Sink& sink) {
  const auto f = state_->format;
  Surface surface(state_->session);
  auto* target = surface.texture(state_->device.Get(), f);
  // The converter has filled the coded edges from the visible ROI.
  D3D11_BOX box{0, 0, 0, surface_extent(f.width), surface_extent(f.height), 1};
  state_->context->CopySubresourceRegion(target, 0, 0, 0, 0, texture, 0, &box);
  state_->context->Flush();
  state_->stream->send(*surface.frame, pts, sink);
}

void Encoder::finish(const Sink& sink) { state_->stream->finish(sink); }

void Encoder::change(unsigned target_kbps, unsigned peak_kbps, const Sink& sink) {
  if (!state_->format.target_kbps || !target_kbps || peak_kbps < target_kbps || peak_kbps > 65535)
    throw std::invalid_argument("QSV invalid rate transition");
  // Emit delayed frames against their original plan. Re-negotiate both
  // the rate and required bitstream capacity before the next forced IDR.
  finish(sink);
  state_->format.target_kbps = target_kbps;
  state_->format.peak_kbps = peak_kbps;
  state_->configure(true);
}

}  // namespace hdrshot::qsv

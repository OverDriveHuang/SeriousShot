#pragma once

#include "platform/windows/windows_cast_video_pixels.hpp"
#include "platform/windows/windows_cast_video_test.hpp"

#include <d3d11_4.h>
#include <cstdlib>
#include <map>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace hdrshot::windows_cast::video_detail {

inline constexpr unsigned max_gpu_frames = 8;
inline constexpr ULONGLONG gpu_completion_timeout_ms = 1500;

struct ContextGuard {
  ID3D11Multithread* context;
  explicit ContextGuard(ID3D11Multithread* lock) : context(lock) {
    if (context) context->Enter();
  }
  ~ContextGuard() { if (context) context->Leave(); }
  ContextGuard(const ContextGuard&) = delete;
  ContextGuard& operator=(const ContextGuard&) = delete;
};

inline DXGI_FORMAT surface_format(const Format& format) {
  return format.ten ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
}

inline bool supports_hevc(const WindowsD3DDevice& gpu, const Format& format) {
  com_ptr<ID3D11VideoDevice> video;
  if (FAILED(gpu.device->QueryInterface(IID_PPV_ARGS(video.put())))) return false;
  const auto profile = format.ten ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10
                                  : D3D11_DECODER_PROFILE_HEVC_VLD_MAIN;
  const D3D11_VIDEO_DECODER_DESC desc{profile, format.width, format.height, surface_format(format)};
  BOOL supported{};
  UINT count{};
  return SUCCEEDED(video->CheckVideoDecoderFormat(&profile, desc.OutputFormat, &supported)) &&
      supported && SUCCEEDED(video->GetVideoDecoderConfigCount(&desc, &count)) && count;
}

struct PlanarCopy {
  unsigned width, height;
  com_ptr<ID3D11Texture2D> texture;
  com_ptr<ID3D11ShaderResourceView> y, uv;

  PlanarCopy(const WindowsD3DDevice& gpu, const Format& format, unsigned w, unsigned h)
      : width(w), height(h) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = surface_format(format);
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, texture.put()));
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    view.Format = format.ten ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    check_hresult(gpu.device->CreateShaderResourceView(texture.get(), &view, y.put()));
    view.Format = format.ten ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    check_hresult(gpu.device->CreateShaderResourceView(texture.get(), &view, uv.put()));
  }

  void copy_from(ID3D11DeviceContext* context, const AVFrame& frame) const {
    auto* input = reinterpret_cast<ID3D11Texture2D*>(frame.data[0]);
    const auto slice = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(frame.data[1]));
    // Keep the entire allocated NV12/P010 slice. The cast shader clamps
    // sampling to the validated visible region.
    context->CopySubresourceRegion(texture.get(), 0, 0, 0, 0, input,
                                    D3D11CalcSubresource(0, slice, 1), nullptr);
  }
};

struct FreeAvCodec {
  void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
};
struct FreeAvFrame {
  void operator()(AVFrame* p) const { av_frame_free(&p); }
};
struct FreeAvPacket {
  void operator()(AVPacket* p) const { av_packet_free(&p); }
};
struct FreeAvBuffer {
  void operator()(AVBufferRef* p) const { av_buffer_unref(&p); }
};
using AvFrame = std::unique_ptr<AVFrame, FreeAvFrame>;

// Preserve the decoded code values while making the existing NV12/P010-style
// upload layout. HEVC conformance crop may remove only right/bottom padding.
inline std::vector<std::uint8_t> pack_moonlight_planes(const AVFrame& frame, const Format& format) {
  const auto width = format.width;
  const auto height = format.height;
  const unsigned bytes = format.ten ? 2 : 1;
  const auto pitch = width * bytes;
  const auto chroma_offset = static_cast<size_t>(pitch) * height;
  std::vector<std::uint8_t> result(chroma_offset + chroma_offset / 2);
  for (unsigned plane = 0; plane < 3; ++plane) {
    const auto columns = width / (plane ? 2 : 1);
    const auto rows = height / (plane ? 2 : 1);
    const auto stride = static_cast<ptrdiff_t>(frame.linesize[plane]);
    require(frame.data[plane] && std::abs(stride) >= static_cast<ptrdiff_t>(columns * bytes));
    for (unsigned row = 0; row < rows; ++row) {
      const auto* source = frame.data[plane] + static_cast<ptrdiff_t>(row) * stride;
      auto* target = result.data() + size_t(row) * pitch;
      if (plane) target += chroma_offset + (plane - 1) * bytes;
      if (!plane && !format.ten) {
        std::memcpy(target, source, pitch);
        continue;
      }
      for (unsigned column = 0; column < columns; ++column) {
        if (format.ten) {
          const auto code = source[0] | (static_cast<unsigned>(source[1]) << 8);
          require(code <= 1023);
          target[0] = static_cast<std::uint8_t>(code << 6);
          target[1] = static_cast<std::uint8_t>(code >> 2);
        } else {
          *target = *source;
        }
        source += bytes;
        target += bytes * (plane ? 2 : 1);
      }
    }
  }
  return result;
}

struct DecodedPicture {
  qint64 pts;
  unsigned coded_width, coded_height;
  bool centered;
  AvFrame hardware;
  std::shared_ptr<PlanarCopy> sampled;
  std::vector<std::uint8_t> software;
};

struct HardwareDecodeUnavailable {
  const char* operation;
  int status;
};
struct BadDecodedPicture {
  int status{};
};
struct FfmpegFailure {
  const char* operation;
  int status;
};

// Lives on the decoder worker. Moving an AVFrame across threads retains the
// array slice in FFmpeg's pool independently of the codec context lifetime.
class MoonlightDecoder final {
  static constexpr size_t max_pending_pts = 16;
  static constexpr size_t max_output_per_unit = 1;
  const Format format_;
  const WindowsD3DDevice& gpu_;
  ID3D11Multithread* context_lock_;
  const bool hardware_;
  const MoonlightVideoTest* test_;
  bool missing_format_{};
  std::unique_ptr<AVCodecContext, FreeAvCodec> codec_;
  std::map<qint64, bool> pending_;
  std::shared_ptr<PlanarCopy> sampled_;
  qint64 last_input_{-1}, last_output_{-1};

  static AVPixelFormat choose_format(AVCodecContext* codec, const AVPixelFormat* offered) {
    auto& self = *static_cast<MoonlightDecoder*>(codec->opaque);
    const auto wanted = self.hardware_ ? AV_PIX_FMT_D3D11 :
        self.format_.ten ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
    for (; *offered != AV_PIX_FMT_NONE; ++offered) {
      if (*offered == wanted) return wanted;
    }
    self.missing_format_ = true;
    return AV_PIX_FMT_NONE;
  }

  void check_decode(int result, const char* operation) const {
    if (result >= 0) return;
    const bool configuration_error = result == AVERROR_INVALIDDATA || result == AVERROR(EINVAL) ||
        result == AVERROR(ENOSYS) || result == AVERROR(ENOTSUP) || result == AVERROR_EXTERNAL;
    if (hardware_ && missing_format_ && configuration_error)
      throw HardwareDecodeUnavailable{operation, result};
    if (result == AVERROR_INVALIDDATA && !missing_format_) throw BadDecodedPicture{result};
    throw FfmpegFailure{operation, result};
  }

  static void lock_context(void* lock) { static_cast<ID3D11Multithread*>(lock)->Enter(); }
  static void unlock_context(void* lock) { static_cast<ID3D11Multithread*>(lock)->Leave(); }

  void bind_hardware() {
    std::unique_ptr<AVBufferRef, FreeAvBuffer> device(av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA));
    if (!device) throw FfmpegFailure{"allocate D3D11VA context", AVERROR(ENOMEM)};
    auto* context = reinterpret_cast<AVHWDeviceContext*>(device->data);
    auto* d3d = static_cast<AVD3D11VADeviceContext*>(context->hwctx);
    d3d->device = gpu_.device.get();
    d3d->device->AddRef();
    // FFmpeg's device context owns the same immediate context COM object.
    d3d->device_context = gpu_.context.get();
    d3d->device_context->AddRef();
    d3d->lock = lock_context;
    d3d->unlock = unlock_context;
    d3d->lock_ctx = context_lock_;
    context_lock_->AddRef();
    context->user_opaque = context_lock_;
    context->free = [](AVHWDeviceContext* device_context) {
      static_cast<ID3D11Multithread*>(device_context->user_opaque)->Release();
    };
    const auto result = av_hwdevice_ctx_init(device.get());
    if (result == AVERROR(ENOSYS) || result == AVERROR(ENOTSUP))
      throw HardwareDecodeUnavailable{"initialize D3D11VA context", result};
    if (result < 0) throw FfmpegFailure{"initialize D3D11VA context", result};
    codec_->hw_device_ctx = av_buffer_ref(device.get());
    if (!codec_->hw_device_ctx) throw FfmpegFailure{"retain D3D11VA context", AVERROR(ENOMEM)};
    // In addition to FFmpeg's references: 8 GPU queries, 3 queued outputs,
    // 1 output crossing workers and 1 staged by the render worker.
    codec_->extra_hw_frames = max_gpu_frames + 5;
  }

  void validate_picture(const AVFrame& picture, bool key) const {
    const bool dimensions = picture.width >= static_cast<int>(format_.width) &&
        picture.height >= static_cast<int>(format_.height) &&
        !picture.crop_left && !picture.crop_top &&
        picture.crop_right == static_cast<unsigned>(picture.width) - format_.width &&
        picture.crop_bottom == static_cast<unsigned>(picture.height) - format_.height;
    if (!dimensions || (picture.flags & AV_FRAME_FLAG_CORRUPT) || picture.decode_error_flags ||
        picture.color_range != AVCOL_RANGE_MPEG || picture.chroma_location != AVCHROMA_LOC_CENTER ||
        picture.color_primaries != (format_.pq ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709) ||
        picture.color_trc != (format_.pq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_IEC61966_2_1) ||
        picture.colorspace != (format_.pq ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_BT709) ||
        bool(picture.flags & AV_FRAME_FLAG_KEY) != key) {
      throw BadDecodedPicture{};
    }
  }

  std::shared_ptr<PlanarCopy> sample_for(const AVFrame& picture) {
    if (picture.format != AV_PIX_FMT_D3D11 || !picture.hw_frames_ctx || !picture.data[0])
      throw HardwareDecodeUnavailable{"get native D3D11VA surface", AVERROR(ENOTSUP)};
    const auto* frames = reinterpret_cast<AVHWFramesContext*>(picture.hw_frames_ctx->data);
    auto* texture = reinterpret_cast<ID3D11Texture2D*>(picture.data[0]);
    const auto slice = reinterpret_cast<std::uintptr_t>(picture.data[1]);
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    com_ptr<ID3D11Device> owner;
    texture->GetDevice(owner.put());
    if (frames->sw_format != (format_.ten ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12) ||
        owner.get() != gpu_.device.get() || desc.Format != surface_format(format_) ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || slice >= desc.ArraySize ||
        desc.Width < static_cast<unsigned>(picture.width) ||
        desc.Height < static_cast<unsigned>(picture.height)) {
      throw HardwareDecodeUnavailable{"validate native D3D11VA surface", AVERROR(ENOTSUP)};
    }
    if (!sampled_ || sampled_->width != desc.Width || sampled_->height != desc.Height) {
      try {
        sampled_ = std::make_shared<PlanarCopy>(gpu_, format_, desc.Width, desc.Height);
      } catch (const winrt::hresult_error& error) {
        const auto status = error.code().value;
        if (status == DXGI_ERROR_UNSUPPORTED || status == E_NOTIMPL || status == E_INVALIDARG)
          throw HardwareDecodeUnavailable{"create D3D11VA shader view", status};
        throw;
      }
    }
    return sampled_;
  }

 public:
  MoonlightDecoder(const Format& format, const WindowsD3DDevice& gpu,
                   ID3D11Multithread* context_lock, bool hardware, const MoonlightVideoTest* test = nullptr)
      : format_(format), gpu_(gpu), context_lock_(context_lock), hardware_(hardware), test_(test) {
    require(avcodec_version() == LIBAVCODEC_VERSION_INT && avutil_version() == LIBAVUTIL_VERSION_INT);
    auto* decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    require(decoder != nullptr);
    codec_.reset(avcodec_alloc_context3(decoder));
    if (!codec_) throw FfmpegFailure{"allocate HEVC decoder", AVERROR(ENOMEM)};
    if (hardware_) bind_hardware();
    codec_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_->err_recognition = AV_EF_EXPLODE;
    codec_->thread_count = hardware_ ? 1 : 4;
    codec_->thread_type = FF_THREAD_SLICE;
    codec_->pkt_timebase = AVRational{1, 1'000'000};
    codec_->width = static_cast<int>(format.width);
    codec_->height = static_cast<int>(format.height);
    codec_->apply_cropping = 0;
    codec_->opaque = this;
    codec_->get_format = choose_format;
    const auto result = avcodec_open2(codec_.get(), decoder, nullptr);
    if (result < 0) throw FfmpegFailure{"open HEVC decoder", result};
  }

  std::vector<DecodedPicture> push(qint64 pts, bool key, const QByteArray& bytes,
                                   std::optional<bool> chroma) {
    if (pts <= last_input_ || chroma == false || (last_input_ < 0 && !chroma) ||
        pending_.size() >= max_pending_pts)
      throw BadDecodedPicture{};
    pending_.emplace(pts, key);
    last_input_ = pts;
    std::unique_ptr<AVPacket, FreeAvPacket> packet(av_packet_alloc());
    if (!packet) throw FfmpegFailure{"allocate HEVC packet", AVERROR(ENOMEM)};
    const auto packet_status = av_new_packet(packet.get(), static_cast<int>(bytes.size()));
    if (packet_status < 0) throw FfmpegFailure{"allocate HEVC packet bytes", packet_status};
    std::memcpy(packet->data, bytes.constData(), bytes.size());
    packet->pts = packet->dts = pts;
    if (key) packet->flags |= AV_PKT_FLAG_KEY;
    missing_format_ = false;
    if (test_ && test_->before_send_packet) {
      const auto injected = test_->before_send_packet(hardware_);
      missing_format_ = injected.native_format_unavailable;
      check_decode(injected.error, "submit HEVC packet");
    }
    check_decode(avcodec_send_packet(codec_.get(), packet.get()), "submit HEVC packet");

    std::vector<DecodedPicture> pictures;
    for (;;) {
      AvFrame frame(av_frame_alloc());
      if (!frame) throw FfmpegFailure{"allocate HEVC output frame", AVERROR(ENOMEM)};
      const auto result = avcodec_receive_frame(codec_.get(), frame.get());
      if (result == AVERROR(EAGAIN)) return pictures;
      check_decode(result, "receive HEVC frame");
      const auto output = pending_.find(frame->pts);
      if (output == pending_.end() || frame->pts <= last_output_ || pictures.size() == max_output_per_unit)
        throw BadDecodedPicture{};
      validate_picture(*frame, output->second);
      DecodedPicture picture{frame->pts, static_cast<unsigned>(frame->width),
                             static_cast<unsigned>(frame->height),
                             frame->chroma_location == AVCHROMA_LOC_CENTER, {}, {}, {}};
      pending_.erase(output);
      last_output_ = frame->pts;
      if (hardware_) {
        picture.sampled = sample_for(*frame);
        picture.hardware = std::move(frame);
      } else {
        if (frame->format != (format_.ten ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P))
          throw BadDecodedPicture{};
        picture.software = pack_moonlight_planes(*frame, format_);
      }
      pictures.push_back(std::move(picture));
    }
  }
};

}  // namespace hdrshot::windows_cast::video_detail

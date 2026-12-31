#include "platform/macos/macos_cast_ffmpeg.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_videotoolbox.h>
}

#include <QDebug>

#include <cerrno>
#include <cstring>
#include <deque>
#include <cstdlib>

namespace hdrshot::mac_cast {

class FFmpegDecoder::Impl {
 public:
  explicit Impl(const CastMedia& media) : media_(media) {}
  ~Impl() {
    close_codec();
    av_packet_free(&packet_);
    av_frame_free(&frame_);
    if (pool_) CVPixelBufferPoolRelease(pool_);
  }

  Result decode(qint64 pts, bool key, const QByteArray& annex) {
    if (!moonlight_media(media_) || pts < 0 || pts <= last_input_) return {State::failed};
    last_input_ = pts;
    if (!codec_ && !key) return {State::wait_idr};

    AccessUnit unit;
    if (!unit.read(annex, key, false)) return {State::failed};
    if (key && (!codec_ || unit.headers != headers_)) {
      auto format = hevc_format(unit.headers);
      const bool valid = format && format_matches(format, media_);
      if (format) CFRelease(format);
      if (!valid) return {State::failed};
      // An IDR is independent. Drop output still held by the old configuration.
      close_codec();
      headers_ = std::move(unit.headers);
    }
    if (!packet_) packet_ = av_packet_alloc();
    if (!frame_) frame_ = av_frame_alloc();
    if (!packet_ || !frame_) {
      qWarning("Mac cast FFmpeg allocation failed");
      return {State::failed};
    }
    av_packet_unref(packet_);
    if (av_new_packet(packet_, static_cast<int>(annex.size())) < 0) return {State::failed};
    std::memcpy(packet_->data, annex.constData(), static_cast<std::size_t>(annex.size()));
    packet_->pts = packet_->dts = pts;
    if (key) packet_->flags |= AV_PKT_FLAG_KEY;

    // Exactly one alternate backend. A failure before the codec has consumed
    // its opening IDR may retry that IDR; later faults need a fresh IDR.
    const bool opening = !codec_;
    Result result{State::again};
    auto error = opening ? open_codec() : Error::none;
    if (error == Error::none) error = submit(result.frames);
    if (error == Error::codec && hardware_) {
      qWarning("Mac cast VideoToolbox path failed; using FFmpeg software at synchronization");
      close_codec();
      hardware_ = false;
      result.frames.clear();
      if (!opening) {
        av_packet_unref(packet_);
        return {State::wait_idr};
      }
      error = open_codec();
      if (error == Error::none) error = submit(result.frames);
    }
    av_packet_unref(packet_);
    if (error != Error::none) {
      qWarning("Mac cast FFmpeg rejected the decode state or video format");
      return {State::failed};
    }
    if (!result.frames.empty()) {
      last_output_ = result.frames.back().first;
      result.state = State::ready;
      result.hardware = hardware_;
    }
    return result;
  }

 private:
  enum class Error { none, codec, invalid };
  static constexpr std::size_t max_pending = 8;

  static AVPixelFormat select_format(AVCodecContext* context, const AVPixelFormat* formats) {
    const auto* self = static_cast<const Impl*>(context->opaque);
    const auto required = self->hardware_ ? AV_PIX_FMT_VIDEOTOOLBOX : self->software_format();
    for (auto* fmt = formats; *fmt != AV_PIX_FMT_NONE; ++fmt)
      if (*fmt == required) return *fmt;
    return AV_PIX_FMT_NONE;
  }

  AVPixelFormat software_format() const {
    return media_.bits == 10 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
  }

  Error open_codec() {
    if (avcodec_version() != LIBAVCODEC_VERSION_INT || avutil_version() != LIBAVUTIL_VERSION_INT) {
      qWarning("Mac cast FFmpeg runtime version differs from its build headers");
      return Error::invalid;
    }
    const auto* hevc = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!hevc) return Error::invalid;
    codec_ = avcodec_alloc_context3(hevc);
    if (!codec_) return Error::invalid;
    codec_->opaque = this;
    codec_->get_format = select_format;
    codec_->pkt_timebase = {1, 1000000};
    codec_->flags |= AV_CODEC_FLAG_LOW_DELAY;
    codec_->err_recognition = AV_EF_EXPLODE;
    // Retain the original one-pass playout behavior without frame threads.
    codec_->thread_count = hardware_ ? 1 : 4;
    codec_->thread_type = FF_THREAD_SLICE;
    if (hardware_ && (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) ||
        av_hwdevice_ctx_create(&codec_->hw_device_ctx, AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
                               nullptr, nullptr, 0) < 0)) return Error::codec;
    return avcodec_open2(codec_, hevc, nullptr) < 0 ? Error::codec : Error::none;
  }

  void close_codec() {
    if (frame_) av_frame_unref(frame_);
    avcodec_free_context(&codec_);
    pending_.clear();
  }

  Error submit(std::vector<std::pair<qint64, Image>>& frames) {
    auto rc = avcodec_send_packet(codec_, packet_);
    if (rc == AVERROR(EAGAIN)) {
      const auto error = drain(frames);
      if (error != Error::none) return error;
      rc = avcodec_send_packet(codec_, packet_);
    }
    if (rc < 0) return Error::codec;
    if (pending_.size() == max_pending) return Error::codec;
    pending_.push_back(packet_->pts);
    return drain(frames);
  }

  Error drain(std::vector<std::pair<qint64, Image>>& frames) {
    for (;;) {
      const auto rc = avcodec_receive_frame(codec_, frame_);
      if (rc == AVERROR(EAGAIN)) return Error::none;
      if (rc < 0) return Error::codec;
      const auto last = frames.empty() ? last_output_ : frames.back().first;
      const auto pts = frame_->pts;
      if (pending_.empty() || pts != pending_.front() || pts <= last ||
          (frame_->flags & AV_FRAME_FLAG_CORRUPT) || frame_->decode_error_flags || !matches_color(*frame_))
        return Error::invalid;
      const auto wanted = hardware_ ? AV_PIX_FMT_VIDEOTOOLBOX : software_format();
      if (frame_->format != wanted) return Error::invalid;
      if (!hardware_ && !crop_software(*frame_)) return Error::invalid;
      const bool uncropped = !frame_->crop_left && !frame_->crop_top &&
          !frame_->crop_right && !frame_->crop_bottom &&
          media_.size == QSize(frame_->width, frame_->height);
      if (!uncropped) return hardware_ ? Error::codec : Error::invalid;

      Image image;
      if (hardware_ && frame_->data[3]) {
        auto pixel = reinterpret_cast<CVPixelBufferRef>(frame_->data[3]);
        image = Image(CVPixelBufferRetain(pixel), CVPixelBufferRelease);
      } else if (!hardware_) {
        image = pack_software(*frame_);
      }
      if (!image || !matches_geometry(image.get())) return Error::codec;
      if (!matches_attachments(image.get())) return Error::invalid;
      pending_.pop_front();
      frames.emplace_back(pts, std::move(image));
      av_frame_unref(frame_);
    }
  }

  bool matches_color(const AVFrame& frame) const {
    const bool pq = media_.bits == 10;
    return frame.color_primaries == (pq ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709) &&
        frame.color_trc == (pq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_IEC61966_2_1) &&
        frame.colorspace == (pq ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_BT709) &&
        frame.color_range == AVCOL_RANGE_MPEG && frame.chroma_location == AVCHROMA_LOC_CENTER;
  }

  bool matches_geometry(CVPixelBufferRef pixel) const {
    const auto w = static_cast<std::size_t>(media_.size.width());
    const auto h = static_cast<std::size_t>(media_.size.height());
    return CVPixelBufferGetPixelFormatType(pixel) == pixel_type(media_) &&
        CVPixelBufferGetIOSurface(pixel) && CVPixelBufferGetPlaneCount(pixel) == 2 &&
        CVPixelBufferGetWidth(pixel) == w && CVPixelBufferGetHeight(pixel) == h &&
        CVPixelBufferGetWidthOfPlane(pixel, 0) == w && CVPixelBufferGetHeightOfPlane(pixel, 0) == h &&
        CVPixelBufferGetWidthOfPlane(pixel, 1) == w / 2 && CVPixelBufferGetHeightOfPlane(pixel, 1) == h / 2 &&
        CGRectEqualToRect(CVImageBufferGetCleanRect(pixel), CGRectMake(0, 0, w, h));
  }

  bool matches_attachments(CVPixelBufferRef pixel) const {
    const auto matches = [pixel](CFStringRef key, CFStringRef expected, bool optional = false) {
      const auto value = CVBufferCopyAttachment(pixel, key, nullptr);
      if (!value) return optional;
      const bool equal = CFEqual(value, expected);
      CFRelease(value);
      return equal;
    };
    const bool pq = media_.bits == 10;
    return matches(kCVImageBufferColorPrimariesKey,
                   pq ? kCVImageBufferColorPrimaries_ITU_R_2020 : kCVImageBufferColorPrimaries_ITU_R_709_2) &&
        matches(kCVImageBufferTransferFunctionKey,
                pq ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ : kCVImageBufferTransferFunction_sRGB) &&
        matches(kCVImageBufferYCbCrMatrixKey,
                pq ? kCVImageBufferYCbCrMatrix_ITU_R_2020 : kCVImageBufferYCbCrMatrix_ITU_R_709_2) &&
        matches(kCVImageBufferChromaLocationTopFieldKey, kCVImageBufferChromaLocation_Center) &&
        matches(kCVImageBufferChromaLocationBottomFieldKey, kCVImageBufferChromaLocation_Center, true);
  }

  static bool crop_software(AVFrame& frame) {
    // In 4:2:0 an odd top/left crop changes the chroma sample grid.
    if ((frame.crop_left | frame.crop_top) & 1) return false;
    return !av_frame_apply_cropping(&frame, AV_FRAME_CROP_UNALIGNED);
  }

  Image pack_software(const AVFrame& frame) {
    const auto bytes = media_.bits == 10 ? 2 : 1;
    for (int plane = 0; plane < 3; ++plane) {
      const auto row = frame.width * bytes / (plane ? 2 : 1);
      if (!frame.data[plane] || std::abs(std::int64_t(frame.linesize[plane])) < row) return {};
    }
    if (!pool_) {
      NSDictionary* options = @{
          (__bridge NSString*)kCVPixelBufferWidthKey:@(frame.width),
          (__bridge NSString*)kCVPixelBufferHeightKey:@(frame.height),
          (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:@(pixel_type(media_)),
          (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey:@YES,
          (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey:@{}};
      if (CVPixelBufferPoolCreate(nullptr, nullptr, (__bridge CFDictionaryRef)options, &pool_)) return {};
    }
    CVPixelBufferRef pixel{};
    if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool_, &pixel)) return {};
    Image image(pixel, CVPixelBufferRelease);
    if (!matches_geometry(pixel) || CVPixelBufferLockBaseAddress(pixel, 0)) return {};
    const bool copied = copy_planes(frame, pixel, bytes);
    const auto unlocked = CVPixelBufferUnlockBaseAddress(pixel, 0);
    if (!copied || unlocked || av_vt_pixbuf_set_attachments(codec_, pixel, &frame) < 0) return {};
    return image;
  }

  static bool copy_planes(const AVFrame& frame, CVPixelBufferRef pixel, int bytes) {
    for (int plane = 0; plane < 2; ++plane) {
      const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
      auto* dst = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
      if (!dst || stride < static_cast<std::size_t>(frame.width * bytes)) return false;
      for (int y = 0; y < frame.height / (plane + 1); ++y) {
        const auto* a = frame.data[plane] + std::ptrdiff_t(y) * frame.linesize[plane];
        const auto* b = plane ? frame.data[2] + std::ptrdiff_t(y) * frame.linesize[2] : nullptr;
        if (bytes == 1 && !plane) {
          std::memcpy(dst, a, frame.width);
        } else if (bytes == 1) {
          for (int x = 0; x < frame.width / 2; ++x) {
            dst[2 * x] = a[x];
            dst[2 * x + 1] = b[x];
          }
        } else {
          auto* words = reinterpret_cast<std::uint16_t*>(dst);
          const auto aligned = [](const std::uint8_t* from) {
            return static_cast<std::uint16_t>((unsigned(from[0]) + 256u * from[1]) << 6);
          };
          for (int x = 0; x < frame.width / (plane + 1); ++x) {
            words[x * (plane + 1)] = aligned(a + 2 * x);
            if (plane) words[2 * x + 1] = aligned(b + 2 * x);
          }
        }
        dst += stride;
      }
    }
    return true;
  }

  CastMedia media_;
  AVCodecContext* codec_{};
  AVPacket* packet_{};
  AVFrame* frame_{};
  CVPixelBufferPoolRef pool_{};
  std::array<QByteArray, 3> headers_;
  std::deque<qint64> pending_;
  qint64 last_input_{-1}, last_output_{-1};
  bool hardware_{true};
};

FFmpegDecoder::FFmpegDecoder(const CastMedia& media) : impl_(std::make_unique<Impl>(media)) {}
FFmpegDecoder::~FFmpegDecoder() = default;

FFmpegDecoder::Result FFmpegDecoder::decode(qint64 pts, bool key, const QByteArray& annex) {
  return impl_->decode(pts, key, annex);
}

}  // namespace hdrshot::mac_cast

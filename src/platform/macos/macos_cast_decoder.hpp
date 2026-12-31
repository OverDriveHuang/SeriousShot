#pragma once

#include "ui/qt/cast_player.hpp"

#import <VideoToolbox/VideoToolbox.h>

#include <array>
#include <span>
#include <utility>
#include <vector>

namespace hdrshot::mac_cast {

using Image = std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>>;

// Instrument the native decode and playout queues without a window or output
// device. The sink receives the PCM due on the UI thread, never preroll data.
// Counts span the whole connection, unlike the per-generation wire feedback.
// An optional per-player test hook runs on the decode thread, outside the
// media lock, with the actual input PTS. It must return before retirement.
struct MemoryPlaybackStats {
  qint64 decoded{}, selected{}, first_decoded_us{-1}, decoded_pts_us{-1};
  qint64 first_selected_us{-1}, selected_pts_us{-1}, max_gap_us{}, peak_pending{};
  qint64 resyncs{}, stale_outputs{}, audio_frames{}, muted_input{}, muted_copies{};
  qint64 played_frames{}, flushed_frames{}, starts{};
  qint64 submitted{}, gpu_completed{}, gpu_errors{};
  // In-memory only. A subset of played_frames already scheduled before
  // their start but first observed at/after the end of that packet.
  qint64 late_observation_frames{}, max_observation_lag_us{};
};
std::unique_ptr<CastPlayer> make_cast_memory_player(
    CastMedia, CastPlaybackEvents, std::function<void(qint64, const QByteArray&)> output,
    std::function<void(qint64)> before_decode = {});
MemoryPlaybackStats memory_playback_stats(const CastPlayer*);

inline OSType pixel_type(const CastMedia& media) {
  if (media.chroma == 444)
    return media.bits == 10 ? kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange
                            : kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange;
  return media.bits == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

// Parse one Annex B access unit. Parameter sets belong to this IDR only.
// Subsequent P frames may reference only the active, validated configuration.
struct AccessUnit {
  std::array<QByteArray, 3> headers;
  QByteArray data;

  bool read(QByteArrayView input, bool key, bool pack_for_vt = true) {
    if (input.size() < 6 || input.size() > 16 * 1024 * 1024) return false;
    bool idr = false;
    bool vcl = false;
    constexpr QByteArrayView start("\0\0\1", 3);
    auto offset = input.indexOf(start);
    if (offset < 0 || offset > 1 || (offset && input.front())) return false;
    unsigned units = 0;
    int vcl_type = -1;
    while (offset >= 0) {
      if (++units > 4096) return false;
      const auto begin = offset + 3;
      offset = input.indexOf(start, begin);
      auto end = offset < 0 ? input.size() : offset;
      while (end > begin && !input[end - 1]) --end;
      if (end - begin < 2) return false;
      const auto nal = input.sliced(begin, end - begin);
      if ((nal[0] & 0x80) || (nal[0] & 1) || (nal[1] & 0xf8) || !(nal[1] & 7)) return false;
      const unsigned type = (static_cast<unsigned char>(nal[0]) >> 1) & 63u;
      if (type >= 32 && type <= 34) {
        auto& header = headers[type - 32];
        if (!key || !header.isEmpty() || nal.size() > 65535) return false;
        header = nal.toByteArray();
        continue;
      }
      if (!pack_for_vt && type < 32) {
        if (nal.size() < 3 || bool(nal[2] & 0x80) != !vcl ||
            (vcl && static_cast<unsigned>(vcl_type) != type)) return false;
        vcl_type = static_cast<int>(type);
      }
      idr |= type == 19 || type == 20;
      vcl |= type < 32;
      if (!pack_for_vt) continue;
      const auto length = static_cast<std::uint32_t>(nal.size());
      for (int shift : {24, 16, 8, 0}) data.append(static_cast<char>(length >> shift));
      data.append(nal);
    }
    return vcl && idr == key && (!key ||
        (!headers[0].isEmpty() && !headers[1].isEmpty() && !headers[2].isEmpty()));
  }
};

inline CMVideoFormatDescriptionRef hevc_format(const std::array<QByteArray, 3>& headers) {
  std::array<const std::uint8_t*, 3> pointers{};
  std::array<std::size_t, 3> lengths{};
  for (std::size_t i = 0; i < headers.size(); ++i) {
    pointers[i] = reinterpret_cast<const std::uint8_t*>(headers[i].constData());
    lengths[i] = static_cast<std::size_t>(headers[i].size());
  }
  CMVideoFormatDescriptionRef format{};
  const auto status = CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, pointers.size(),
      pointers.data(), lengths.data(), 4, nullptr, &format);
  if (status && format) CFRelease(std::exchange(format, nullptr));
  return format;
}

inline bool format_matches(CMVideoFormatDescriptionRef format, const CastMedia& media) {
  const auto dims = CMVideoFormatDescriptionGetDimensions(format);
  if (media.size != QSize(dims.width, dims.height) || dims.width < 2 || dims.height < 2 ||
      dims.width > 8192 || dims.height > 8192 || (dims.width & 1) || (dims.height & 1) ||
      (media.chroma != 420 && media.chroma != 444)) return false;
  const bool pq = media.color == "pq";
  if (media.bits != (pq ? 10 : 8) || (!pq && media.color != "709" && media.color != "p3")) return false;
  NSDictionary* atoms = (__bridge NSDictionary*)CMFormatDescriptionGetExtension(
      format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  NSData* config = atoms[@"hvcC"];
  if (config.length < 23) return false;
  const auto* h = static_cast<const std::uint8_t*>(config.bytes);
  if (h[0] != 1 || (h[16] & 3) != (media.chroma == 420 ? 1 : 3) ||
      8 + (h[17] & 7) != media.bits || 8 + (h[18] & 7) != media.bits) return false;
  const auto matches = [&](CFStringRef name, CFStringRef expected) {
    const auto value = CMFormatDescriptionGetExtension(format, name);
    return value && CFEqual(value, expected);
  };
  return matches(kCMFormatDescriptionExtension_ColorPrimaries,
                 pq ? kCMFormatDescriptionColorPrimaries_ITU_R_2020 :
                 media.color == "p3" ? kCMFormatDescriptionColorPrimaries_P3_D65 :
                                       kCMFormatDescriptionColorPrimaries_ITU_R_709_2) &&
         matches(kCMFormatDescriptionExtension_TransferFunction,
                 pq ? kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ :
                      kCMFormatDescriptionTransferFunction_sRGB) &&
         matches(kCMFormatDescriptionExtension_YCbCrMatrix,
                 pq ? kCMFormatDescriptionYCbCrMatrix_ITU_R_2020 :
                      kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2) &&
         CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo) != kCFBooleanTrue;
}

class Decoder {
 public:
  explicit Decoder(CastMedia media) : media_(std::move(media)) {}
  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;
  ~Decoder() { close(); }

  Image decode(qint64 pts, bool key, const QByteArray& annex) {
    AccessUnit unit;
    if (pts < 0 || !unit.read(annex, key)) return {};
    if (!session_) {
      if (!key || format_ || !open(unit)) return {};
    } else if (key && unit.headers != headers_) {
      // A rate change may rebuild the sender's encoder without resetting a
      // healthy viewer. Only a complete IDR can replace the parameter sets.
      // Validate the same negotiated size, depth, range and color on reopen.
      if (!media_.dynamic) return {};
      close();
      if (!open(unit)) return {};
    }
    // VT decode is synchronous on a dedicated worker. The block is valid
    // until the output handler has returned, with no frame reordering.
    const auto size = static_cast<std::size_t>(unit.data.size());
    CMBlockBufferRef block{};
    if (CMBlockBufferCreateWithMemoryBlock(nullptr, unit.data.data(), size, kCFAllocatorNull,
        nullptr, 0, size, 0, &block)) return {};
    CMSampleBufferRef sample{};
    const CMSampleTimingInfo timing{kCMTimeInvalid, CMTimeMake(pts, 1000000), kCMTimeInvalid};
    auto status = CMSampleBufferCreateReady(nullptr, block, format_, 1, 1, &timing, 1, &size, &sample);
    CFRelease(block);
    if (status) return {};
    __block Image result;
    status = VTDecompressionSessionDecodeFrameWithOutputHandler(session_, sample, 0, nullptr,
        ^(OSStatus error, VTDecodeInfoFlags flags, CVImageBufferRef frame, CMTime stamp, CMTime) {
          if (!error && !(flags & kVTDecodeInfo_FrameDropped) && frame &&
              CMTimeCompare(stamp, timing.presentationTimeStamp) == 0)
            result = Image(CVPixelBufferRetain(frame), CVPixelBufferRelease);
        });
    CFRelease(sample);
    if (status || !result || CVPixelBufferGetPixelFormatType(result.get()) != pixel_type(media_) ||
        CVPixelBufferGetWidth(result.get()) != static_cast<std::size_t>(media_.size.width()) ||
        CVPixelBufferGetHeight(result.get()) != static_cast<std::size_t>(media_.size.height())) return {};
    return result;
  }

 private:
  void close() {
    if (session_) {
      VTDecompressionSessionInvalidate(session_);
      CFRelease(session_);
      session_ = nullptr;
    }
    if (format_) CFRelease(std::exchange(format_, nullptr));
  }

  bool open(const AccessUnit& unit) {
    headers_ = unit.headers;
    format_ = hevc_format(headers_);
    if (!format_ || !format_matches(format_, media_)) return false;
    NSDictionary* output = @{(__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:@(pixel_type(media_)),
        (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey:@YES,
        (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    return !VTDecompressionSessionCreate(nullptr, format_, nullptr,
        (__bridge CFDictionaryRef)output, nullptr, &session_);
  }

  CastMedia media_;
  std::array<QByteArray, 3> headers_;
  CMVideoFormatDescriptionRef format_{};
  VTDecompressionSessionRef session_{};
};

}  // namespace hdrshot::mac_cast

#include "platform/macos/macos_recording_port.hpp"

#include "platform/macos/macos_recording_audio.hpp"
#include "platform/macos/macos_recording_color.hpp"
#include "platform/macos/macos_recording_writer.hpp"
#include "platform/qt/qt_recording_file.hpp"

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Metal/Metal.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <limits>
#include <thread>
#include <unordered_map>
#include <utility>
#include <unistd.h>

namespace hdrshot {
namespace {

using namespace std::chrono_literals;
using ResolveResult = Result<ResolvedRecording, Error>;
constexpr size_t max_in_flight = 8;
constexpr size_t max_encoded_samples = 16;
constexpr size_t max_audio_packets = 96;
constexpr auto startup_snapshot_sequence = std::numeric_limits<std::uint64_t>::max();
constexpr auto source_lag = 750ms;
constexpr auto heartbeat = 20ms;
constexpr auto resume_snapshot_delay = 120ms;
constexpr auto resume_timeout = 1500ms;
constexpr auto writer_watchdog = 8s;
constexpr std::array audio_sources{recording_media::Source::system, recording_media::Source::microphone};
using MediaTime = recording_media::Time;
using Source = recording_media::Source;
using SourceState = recording_media::SourceState;
using GapReason = recording_media::GapReason;
using DiagnosticKind = RecordingDiagnostic::Kind;
constexpr recording_media::QueueLimits audio_limits{384000 * 3, 3072};
constexpr auto max_audio_details = 64U;

Error recording_error(ErrorCode code, const char* reason, std::string detail = {},
                      std::source_location origin = std::source_location::current()) {
  return {code, "MacRecording", Retryability::after_user_action,
          {{"reason", reason}, {"detail", std::move(detail)}}, origin};
}

Error recording_error(ErrorCode code, const char* reason, NSError* error,
                      std::source_location origin = std::source_location::current()) {
  auto problem = recording_error(code, reason, error ? error.localizedDescription.UTF8String : "", origin);
  if (error) {
    problem.safe_context["nativeCode"] = std::to_string(error.code);
    problem.safe_context["nativeDomain"] = error.domain.UTF8String;
  }
  return problem;
}

Error recording_error(ErrorCode code, const char* reason, OSStatus status,
                      std::source_location origin = std::source_location::current()) {
  auto problem = recording_error(code, reason, std::to_string(status), origin);
  if (status) {
    problem.safe_context["nativeCode"] = std::to_string(status);
    problem.safe_context["nativeDomain"] = "OSStatus";
  }
  return problem;
}

SCWindow* owned_window(SCShareableContent* content, std::uint32_t number) {
  for (SCWindow* candidate in content.windows) {
    if (candidate.windowID != number) continue;
    if (candidate.owningApplication.processID == getpid()) return candidate;
    if (candidate.owningApplication) continue;
    // ScreenCaptureKit can redact an owner in a current-process lookup.
    NSArray<NSDictionary*>* census = CFBridgingRelease(
        CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, number));
    for (NSDictionary* entry in census) {
      if ([entry[(__bridge NSString*)kCGWindowNumber] unsignedIntValue] == number &&
          [entry[(__bridge NSString*)kCGWindowOwnerPID] intValue] == getpid()) return candidate;
    }
  }
  return nil;
}

struct WindowSnapshot {
  std::shared_ptr<const MacRecordingWindowProtection> protection;
  std::optional<MacRecordingWindowIdentity> selection;
  SCWindow* prefetched_selection{};
  std::vector<MacRecordingWindowIdentity> current;
};

struct ExcludedWindow {
  MacRecordingWindowIdentity identity;
  SCWindow* native;
};

struct WindowFilterSet {
  RecordingProtectionGeneration generation{};
  std::vector<ExcludedWindow> windows;

  [[nodiscard]] bool matches(const WindowFilterSet& other) const {
    return generation == other.generation && windows.size() == other.windows.size() &&
        std::ranges::all_of(windows, [&](const auto& entry) {
          return other.contains(entry.identity);
        });
  }

  [[nodiscard]] const ExcludedWindow* contains(const MacRecordingWindowIdentity& identity) const {
    const auto entry = std::ranges::find(windows, identity, &ExcludedWindow::identity);
    return entry == windows.end() ? nullptr : &*entry;
  }
};

using WindowLookup = std::function<WindowSnapshot(SessionId)>;

template <typename Result>
struct StartupReply {
  bool ready{};
  Result result{};
};

bool hdr(const ResolvedRecording& mode) {
  return mode.format.range == RecordingRange::hdr;
}

OSType output_format(const ResolvedRecording& mode) {
  if (hdr(mode))
    return mode.chroma == RecordingChroma::yuv444 ? kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange
                                                 : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  return mode.chroma == RecordingChroma::yuv444 ? kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange
                                               : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

CFStringRef primaries(const ResolvedRecording& mode) {
  if (hdr(mode)) return kCVImageBufferColorPrimaries_ITU_R_2020;
  return mode.format.sdr_gamut == RecordingSdrGamut::display_p3
      ? kCVImageBufferColorPrimaries_P3_D65 : kCVImageBufferColorPrimaries_ITU_R_709_2;
}

CFStringRef transfer(const ResolvedRecording& mode) {
  return hdr(mode) ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ
                   : kCVImageBufferTransferFunction_sRGB;
}

CFStringRef matrix(const ResolvedRecording& mode) {
  return hdr(mode) ? kCVImageBufferYCbCrMatrix_ITU_R_2020 : kCVImageBufferYCbCrMatrix_ITU_R_709_2;
}

NSDictionary* surface_attributes(const ResolvedRecording& mode) {
  const auto area = mode.selection.local_pixels;
  return @{(__bridge NSString*)kCVPixelBufferWidthKey: @(area.width),
           (__bridge NSString*)kCVPixelBufferHeightKey: @(area.height),
           (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey: @(output_format(mode)),
           (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
           (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES};
}

OSStatus make_encoder(const ResolvedRecording& mode, VTCompressionOutputCallback callback,
                      void* context, VTCompressionSessionRef* encoder) {
  const auto area = mode.selection.local_pixels;
  NSDictionary* specification = @{
    (__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
  OSStatus status = VTCompressionSessionCreate(nullptr, area.width, area.height,
      kCMVideoCodecType_HEVC, (__bridge CFDictionaryRef)specification,
      (__bridge CFDictionaryRef)surface_attributes(mode), nullptr, callback, context, encoder);
  if (status) return status;
  NSString* profile = hdr(mode) ? (__bridge NSString*)kVTProfileLevel_HEVC_Main10_AutoLevel
                                : (__bridge NSString*)kVTProfileLevel_HEVC_Main_AutoLevel;
  if (mode.chroma == RecordingChroma::yuv444)
    profile = hdr(mode) ? @"HEVC_Main44410_AutoLevel" : @"HEVC_Main444_AutoLevel";
  constexpr std::array<double, 3> quality{.50, .70, .90};
  NSDictionary* properties = @{
    (__bridge NSString*)kVTCompressionPropertyKey_RealTime: @YES,
    (__bridge NSString*)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
    (__bridge NSString*)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration: @2,
    (__bridge NSString*)kVTCompressionPropertyKey_Quality: @(quality.at(static_cast<size_t>(mode.format.quality))),
    (__bridge NSString*)kVTCompressionPropertyKey_ExpectedFrameRate: @(static_cast<int>(mode.format.frame_rate)),
    (__bridge NSString*)kVTCompressionPropertyKey_ProfileLevel: profile,
    (__bridge NSString*)kVTCompressionPropertyKey_ColorPrimaries: (__bridge NSString*)primaries(mode),
    (__bridge NSString*)kVTCompressionPropertyKey_TransferFunction: (__bridge NSString*)transfer(mode),
    (__bridge NSString*)kVTCompressionPropertyKey_YCbCrMatrix: (__bridge NSString*)matrix(mode)};
  for (NSString* key in properties) {
    status = VTSessionSetProperty(*encoder, (__bridge CFStringRef)key, (__bridge CFTypeRef)properties[key]);
    if (status) return status;
  }
  status = VTCompressionSessionPrepareToEncodeFrames(*encoder);
  if (status) return status;
  CFTypeRef actual = nullptr;
  status = VTSessionCopyProperty(*encoder, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                 nullptr, &actual);
  const bool hardware = actual && CFEqual(actual, kCFBooleanTrue);
  if (actual) CFRelease(actual);
  if (status) return status;
  return hardware ? 0 : static_cast<OSStatus>(kVTVideoEncoderNotAvailableNowErr);
}

void dispose_encoder(VTCompressionSessionRef encoder) {
  if (!encoder) return;
  VTCompressionSessionInvalidate(encoder);
  CFRelease(encoder);
}

bool has_hardware_hevc() {
  CFArrayRef available = nullptr;
  if (VTCopyVideoEncoderList(nullptr, &available) || !available) return true;
  bool found = false;
  for (NSDictionary* encoder in CFBridgingRelease(available)) {
    const auto codec = [encoder[(__bridge NSString*)kVTVideoEncoderList_CodecType] unsignedIntValue];
    NSNumber* hardware = encoder[(__bridge NSString*)kVTVideoEncoderList_IsHardwareAccelerated];
    if (codec == kCMVideoCodecType_HEVC && (!hardware || hardware.boolValue)) {
      found = true;
      break;
    }
  }
  return found;
}

ResolveResult resolve_mode(RecordingQuery query) {
  if (!CGPreflightScreenCaptureAccess()) {
    return ResolveResult::failure(recording_error(ErrorCode::permission_denied, "screen_capture"));
  }
  if (query.audio.microphone) {
    const auto authorization = microphone_authorization();
    if (authorization != RecordingAudioStatus::available)
      return ResolveResult::failure(recording_error(ErrorCode::permission_denied,
          authorization == RecordingAudioStatus::permission_required
              ? "microphone_permission_required" : "microphone_permission_denied"));
  }
  auto& area = query.selection.local_pixels;
  const auto limit = query.selection.display.capture_size_px;
  if (area.x < 0 || area.y < 0 || area.right() > limit.width || area.bottom() > limit.height)
    return ResolveResult::failure(recording_error(ErrorCode::invalid_input, "selection_out_of_bounds"));
  const int right = area.right() & ~1;
  const int bottom = area.bottom() & ~1;
  area.x = (area.x + 1) & ~1;
  area.y = (area.y + 1) & ~1;
  area.width = right - area.x;
  area.height = bottom - area.y;
  if (area.empty())
    return ResolveResult::failure(recording_error(ErrorCode::invalid_input, "selection_too_small"));

  auto test = [](const ResolvedRecording& mode) {
    VTCompressionSessionRef encoder = nullptr;
    const auto status = make_encoder(mode, nullptr, nullptr, &encoder);
    dispose_encoder(encoder);
    return status;
  };
  ResolvedRecording mode{query.selection, query.format, RecordingChroma::yuv420, {}, query.audio};
  if (query.format.chroma_preference == RecordingChromaPreference::prefer_444) {
    mode.chroma = RecordingChroma::yuv444;
    const auto status = test(mode);
    if (!status) return ResolveResult::success(mode);
    mode.fallback = recording_error(ErrorCode::unsupported_encoding, "chroma_444", status);
    mode.chroma = RecordingChroma::yuv420;
  }
  const auto status = test(mode);
  if (!status) return ResolveResult::success(mode);
  return ResolveResult::failure(recording_error(ErrorCode::unsupported_encoding,
      has_hardware_hevc() ? "current_format" : "hardware_hevc_unavailable",
      status));
}

std::optional<Error> open_with_chroma_fallback(ResolvedRecording& mode,
    const std::function<std::optional<Error>(const ResolvedRecording&)>& open) {
  auto error = open(mode);
  if (error && mode.chroma == RecordingChroma::yuv444) {
    auto fallback = mode;
    fallback.chroma = RecordingChroma::yuv420;
    fallback.fallback = std::move(error);
    error = open(fallback);
    if (!error) mode = std::move(fallback);
  }
  return error;
}

NSURL* file_url(const QString& path) {
  return [NSURL fileURLWithPath:path.toNSString()];
}

bool matches(CFDictionaryRef attachments, CFStringRef key, CFStringRef value) {
  auto actual = CFDictionaryGetValue(attachments, key);
  return actual && CFEqual(actual, value);
}

// Read the same compressed format description a decoder sees. Reading a
// sample also distinguishes a valid but empty MP4 from a playable track.
std::chrono::nanoseconds verified_duration(NSURL* url, const ResolvedRecording& mode) {
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray<AVAssetTrack*>* tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
  const auto expected_audio = mode.audio.system && mode.audio.microphone ? 3U
      : static_cast<unsigned>(mode.audio.system || mode.audio.microphone);
  if (tracks.count != 1 || [asset tracksWithMediaType:AVMediaTypeAudio].count != expected_audio) return 0ns;
  auto track = tracks.firstObject;
  auto description = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
  if (!description || CMFormatDescriptionGetMediaSubType(description) != kCMVideoCodecType_HEVC) return 0ns;
  const auto dimensions = CMVideoFormatDescriptionGetDimensions(description);
  const auto area = mode.selection.local_pixels;
  if (dimensions.width != area.width || dimensions.height != area.height) return 0ns;
  auto extensions = CMFormatDescriptionGetExtensions(description);
  if (!matches(extensions, kCMFormatDescriptionExtension_ColorPrimaries, primaries(mode)) ||
      !matches(extensions, kCMFormatDescriptionExtension_TransferFunction, transfer(mode)) ||
      !matches(extensions, kCMFormatDescriptionExtension_YCbCrMatrix, matrix(mode))) return 0ns;
  auto atoms = (__bridge NSDictionary*)CFDictionaryGetValue(
      extensions, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  NSData* configuration = atoms[@"hvcC"];
  if (configuration.length < 23) return 0ns;
  const auto* bytes = static_cast<const std::uint8_t*>(configuration.bytes);
  const auto expected_depth = hdr(mode) ? 2 : 0;
  const auto expected_chroma = mode.chroma == RecordingChroma::yuv444 ? 3 : 1;
  if (bytes[0] != 1 || (bytes[16] & 3) != expected_chroma ||
      (bytes[17] & 7) != expected_depth || (bytes[18] & 7) != expected_depth) return 0ns;
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  if (![reader canAddOutput:output]) return 0ns;
  [reader addOutput:output];
  if (![reader startReading]) return 0ns;
  CMTime end = kCMTimeInvalid;
  const CMTime tick = CMTimeMake(1, track.naturalTimeScale);
  for (;;) {
    @autoreleasepool {
      auto sample = [output copyNextSampleBuffer];
      if (!sample) break;
      if (CMSampleBufferGetNumSamples(sample) == 0) {
        CFRelease(sample);
        continue;
      }
      const CMTime start = pts(sample);
      const CMTime duration = CMSampleBufferGetDuration(sample);
      const CMTime decode = CMSampleBufferGetDecodeTimeStamp(sample);
      const CMTime expected = CMTIME_IS_NUMERIC(end) ? end : track.timeRange.start;
      const bool valid = CMTIME_IS_NUMERIC(start) && CMTIME_IS_NUMERIC(duration) &&
          CMTimeCompare(duration, kCMTimeZero) > 0 &&
          CMTimeCompare(CMTimeAbsoluteValue(CMTimeSubtract(expected, start)), tick) <= 0 &&
          (!CMTIME_IS_NUMERIC(decode) || CMTimeCompare(decode, start) == 0) &&
          (CMTIME_IS_NUMERIC(end) || sync_sample(sample)) &&
          CMSampleBufferGetTotalSampleSize(sample) > 0;
      end = CMTimeAdd(start, duration);
      CFRelease(sample);
      if (!valid) return 0ns;
    }
  }
  if (reader.status != AVAssetReaderStatusCompleted || !CMTIME_IS_NUMERIC(end) ||
      CMTimeCompare(CMTimeAbsoluteValue(CMTimeSubtract(end, CMTimeRangeGetEnd(track.timeRange))), tick) > 0)
    return 0ns;
  return std::chrono::nanoseconds(CMTimeConvertScale(track.timeRange.duration,
      1000000000, kCMTimeRoundingMethod_Default).value);
#pragma clang diagnostic pop
}

CMTime track_time(CMTime relative_time, CMTimeScale scale) {
  return CMTimeConvertScale(relative_time, scale, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
}

bool remux_prefix(NSURL* source, NSURL* target, CMTime limit,
                  std::span<const recording_media::Track> layout = {}, RecordingPcmSpool* pcm = nullptr,
                  recording_media::FrameIndex target_frames = 0) {
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:source options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  auto track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  const auto audio = [asset tracksWithMediaType:AVMediaTypeAudio];
#pragma clang diagnostic pop
  if (!track || audio.count != layout.size() ||
      (!layout.empty() && (!pcm || target_frames > pcm->frames() || !pcm->rewind()))) return false;
  // The reader emits PTS relative to the source session start on the track
  // time grid. Use that same grid for the end so a sample on the end tick
  // cannot be written and then hidden by a zero-length edit.
  const auto track_end = track_time(limit, track.naturalTimeScale);
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  if (![reader canAddOutput:output]) return false;
  [reader addOutput:output];
  if (![reader startReading]) return false;
  Writer writer;
  if (!writer.open(target, nullptr, layout)) return false;
  recording_media::FrameIndex written{};
  const auto write_pcm = [&](auto through) {
    while (written < through) {
      const auto count = std::min<recording_media::FrameIndex>(1024, through - written);
      const auto batch = pcm->read(count);
      if (!batch || !writer.append_audio(*batch)) return false;
      written += count;
    }
    return true;
  };
  while (auto sample = [output copyNextSampleBuffer]) {
    if (CMSampleBufferGetNumSamples(sample) == 0) {
      CFRelease(sample);
      continue;
    }
    if (CMTimeCompare(pts(sample), track_end) >= 0) {
      CFRelease(sample);
      break;
    }
    const auto sample_frames = CMTimeConvertScale(pts(sample), recording_audio_rate,
        kCMTimeRoundingMethod_RoundTowardZero);
    writer.receive(sample);
    CFRelease(sample);
    if (writer.failed) break;
    if (pcm && (!CMTIME_IS_NUMERIC(sample_frames) || sample_frames.value < 0 ||
        !write_pcm(std::min(target_frames, static_cast<recording_media::FrameIndex>(sample_frames.value)))))
      return false;
  }
  const bool readable = reader.status != AVAssetReaderStatusFailed;
  [reader cancelReading];
  if (!readable) return false;
  return pcm ? write_pcm(target_frames) && writer.finish(limit, {limit, target_frames})
             : writer.finish(track_end);
}

class MetalConverter {
 public:
  ~MetalConverter() {
    if (cache_) CFRelease(cache_);
    if (pool_) CFRelease(pool_);
  }

  bool open(const ResolvedRecording& mode, NSError** error) {
    mode_ = mode;
    auto device = MTLCreateSystemDefaultDevice();
    auto source = [NSString stringWithUTF8String:macos_recording_shader];
    auto library = [device newLibraryWithSource:source options:nil error:error];
    auto function = [library newFunctionWithName:hdr(mode) ? @"hdr" : @"sdr"];
    if (!function) return false;
    pipeline_ = [device newComputePipelineStateWithFunction:function error:error];
    queue_ = [device newCommandQueue];
    return pipeline_ && queue_ &&
        !CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &cache_) &&
        !CVPixelBufferPoolCreate(nullptr, nullptr,
            (__bridge CFDictionaryRef)surface_attributes(mode), &pool_);
  }

  CVPixelBufferRef convert(CVPixelBufferRef source) {
    const auto area = mode_.selection.local_pixels;
    if (CVPixelBufferGetWidth(source) != static_cast<size_t>(area.width) ||
        CVPixelBufferGetHeight(source) != static_cast<size_t>(area.height)) return nullptr;

    const bool is_hdr = hdr(mode_);
    if (is_hdr && CVPixelBufferGetPixelFormatType(source) == output_format(mode_) &&
        equal(source, kCVImageBufferColorPrimariesKey, primaries(mode_)) &&
        equal(source, kCVImageBufferTransferFunctionKey, transfer(mode_)) &&
        equal(source, kCVImageBufferYCbCrMatrixKey, matrix(mode_)))
      { CFRetain(source); return source; }

    if (is_hdr) {
      if (CVPixelBufferGetPixelFormatType(source) != kCVPixelFormatType_444YpCbCr10BiPlanarFullRange ||
          !equal(source, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65) ||
          !equal(source, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) ||
          !equal(source, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) return nullptr;
    } else if (CVPixelBufferGetPixelFormatType(source) != kCVPixelFormatType_64RGBAHalf) {
      return nullptr;
    }

    CVPixelBufferRef output = nullptr;
    if (CVPixelBufferPoolCreatePixelBuffer(nullptr, pool_, &output)) return nullptr;
    CVBufferSetAttachment(output, kCVImageBufferColorPrimariesKey, primaries(mode_), kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferTransferFunctionKey, transfer(mode_), kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(output, kCVImageBufferYCbCrMatrixKey, matrix(mode_), kCVAttachmentMode_ShouldPropagate);
    if (mode_.chroma == RecordingChroma::yuv420) {
      CVBufferSetAttachment(output, kCVImageBufferChromaLocationTopFieldKey,
                            kCVImageBufferChromaLocation_Center, kCVAttachmentMode_ShouldPropagate);
      CVBufferSetAttachment(output, kCVImageBufferChromaLocationBottomFieldKey,
                            kCVImageBufferChromaLocation_Center, kCVAttachmentMode_ShouldPropagate);
    }

    const auto yformat = is_hdr ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
    const auto uvformat = is_hdr ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
    std::array<CVMetalTextureRef, 4> textures{};
    std::size_t count = 0;
    textures[count++] = view(source, is_hdr ? yformat : MTLPixelFormatRGBA16Float, 0, MTLTextureUsageShaderRead);
    if (is_hdr) textures[count++] = view(source, uvformat, 1, MTLTextureUsageShaderRead);
    textures[count++] = view(output, yformat, 0, MTLTextureUsageShaderWrite);
    textures[count++] = view(output, uvformat, 1, MTLTextureUsageShaderWrite);
    bool valid = std::all_of(textures.begin(), textures.begin() + static_cast<std::ptrdiff_t>(count), [](auto value) { return value != nullptr; });
    if (valid) {
      auto command = [queue_ commandBuffer];
      auto encoder = [command computeCommandEncoder];
      [encoder setComputePipelineState:pipeline_];
      for (std::size_t i = 0; i < count; ++i) [encoder setTexture:CVMetalTextureGetTexture(textures[i]) atIndex:i];
      const unsigned step = mode_.chroma == RecordingChroma::yuv444 ? 1 : 2;
      [encoder setBytes:&step length:sizeof(step) atIndex:0];
      [encoder dispatchThreads:MTLSizeMake(static_cast<size_t>(area.width) / step, static_cast<size_t>(area.height) / step, 1)
          threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
      [encoder endEncoding];
      [command commit];
      [command waitUntilCompleted];
      valid = command.status == MTLCommandBufferStatusCompleted;
    }
    for (auto texture : textures) if (texture) CFRelease(texture);
    if (!valid) {
      CFRelease(output);
      return nullptr;
    }
    return output;
  }

 private:
  static bool equal(CVPixelBufferRef source, CFStringRef key, CFStringRef expected) {
    auto actual = CVBufferCopyAttachment(source, key, nullptr);
    const bool match = actual && CFEqual(actual, expected);
    if (actual) CFRelease(actual);
    return match;
  }

  CVMetalTextureRef view(CVPixelBufferRef pixel, MTLPixelFormat format, size_t plane, MTLTextureUsage usage) {
    const bool planar = CVPixelBufferIsPlanar(pixel);
    const auto w = planar ? CVPixelBufferGetWidthOfPlane(pixel, plane) : CVPixelBufferGetWidth(pixel);
    const auto h = planar ? CVPixelBufferGetHeightOfPlane(pixel, plane) : CVPixelBufferGetHeight(pixel);
    NSDictionary* attributes = @{(__bridge NSString*)kCVMetalTextureUsage: @(usage)};
    CVMetalTextureRef texture = nullptr;
    CVMetalTextureCacheCreateTextureFromImage(nullptr, cache_, pixel, (__bridge CFDictionaryRef)attributes,
                                              format, w, h, plane, &texture);
    return texture;
  }

  ResolvedRecording mode_;
  CVMetalTextureCacheRef cache_{};
  CVPixelBufferPoolRef pool_{};
  id<MTLComputePipelineState> pipeline_ = nil;
  id<MTLCommandQueue> queue_ = nil;
};

struct Pending {
  CVPixelBufferRef pixel;
  CMTime source;
  bool snapshot{};
  std::uint64_t sequence{};
};

struct Submission {
  CMTime expected_pts;
  bool first;
};

struct ResumeFrame {
  void* token;
  RecordingPauseCommand command;
  MediaTime source;
  MediaTime effective;
};

struct Encoded {
  void* token;
  Submission submission;
  OSStatus status;
  VTEncodeInfoFlags flags;
  CMSampleBufferRef sample;
};

struct Capture;
struct CaptureCallbackGate {
  template <typename Receive>
  void receive(Receive&& callback) {
    std::lock_guard lock(mutex);
    if (auto current = capture.lock()) callback(*current);
  }

  void detach() {
    std::lock_guard lock(mutex);
    capture.reset();
  }

  std::mutex mutex;
  std::weak_ptr<Capture> capture;
};

// One Capture owns one attempt. A callback gate belongs to just one native
// stream. Replacement at startup detaches that gate and retires its whole FIFO.
struct AudioInput {
  struct Entry {
    RecordingClock::time_point at{RecordingClock::now()};
    std::uint64_t sequence{};
    std::uint64_t count{1};
    std::unique_ptr<std::remove_pointer_t<CMSampleBufferRef>, decltype(&CFRelease)> sample{nullptr, CFRelease};
    std::optional<NativeAudioPacket> packet{};
    AudioIssue issue{};
  };

  // Protected by Capture::mutex. A full queue has at most one extra loss
  // marker at the tail, followed only by an irreversible input closure.
  std::deque<Entry> queue;
  std::uint64_t sequence{};
  bool transferring{};
  bool closed{};

  // Media thread only. A pending block still owns its ingress slot.
  RecordingAudioClock clock;
  std::optional<recording_media::PcmBlock> pending;
  std::optional<MediaTime> begin, last_end;
  RecordingClock::time_point pending_at{}, received{}, last_level{}, last_event{};
  std::uint64_t rejected{};
  bool faulted{};
  bool had_fault{};
};

struct Capture : std::enable_shared_from_this<Capture> {
  Capture(RecordingRequest request, RecordingPort::EventHandler events, FileStorePort& files,
          WindowLookup windows = {})
      : request(std::move(request)), events(std::move(events)), files(files), windows(std::move(windows)),
        protected_windows(this->windows ? this->windows(this->request.attempt).protection : nullptr) {
    if (!this->request.first_frame_deadline)
      this->request.first_frame_deadline = RecordingClock::now() + recording_first_frame_timeout;
  }

  void post(RecordingEvent event) {
    auto deliver = events;
    const auto id = request.attempt;
    dispatch_async(dispatch_get_main_queue(), ^{ deliver(id, event); });
  }

  CMTime source_time(RecordingClock::time_point at) const {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(at - host_snapshot);
    return CMTimeAdd(host_pts, CMTimeMake(ns.count(), 1000000000));
  }

  // ScreenCaptureKit sample PTS and the Core Media host clock share an epoch.
  // Delivery time is only the fallback for missing or unusable timestamps.
  RecordingClock::time_point interruption_time(CMTime source,
                                               RecordingClock::time_point observed_at) const {
    if (!CMTIME_IS_NUMERIC(source) || source.epoch != host_pts.epoch) return observed_at;
    const auto delta = CMTimeConvertScale(CMTimeSubtract(source, host_pts),
                                          1000000000, kCMTimeRoundingMethod_Default);
    if (!CMTIME_IS_NUMERIC(delta)) return observed_at;
    return std::min(observed_at, host_snapshot + std::chrono::nanoseconds(delta.value));
  }

  std::optional<RecordingClock::time_point> first_frame_time(
      CMTime source, RecordingClock::time_point accepted_at) const {
    if (!CMTIME_IS_NUMERIC(source) || source.epoch != host_pts.epoch) return std::nullopt;
    const auto delta = CMTimeConvertScale(CMTimeSubtract(source, host_pts),
                                          1000000000, kCMTimeRoundingMethod_Default);
    if (!CMTIME_IS_NUMERIC(delta)) return std::nullopt;
    const auto elapsed = std::chrono::nanoseconds(delta.value);
    // The first screen frame must come from this capture's observed host-clock
    // interval. Keep the session fallback if a clock value falls outside it.
    if (elapsed < 0ns || elapsed > accepted_at - host_snapshot) return std::nullopt;
    return host_snapshot + elapsed;
  }

  void stop(RecordingStop update, std::optional<Error> source_error = std::nullopt) {
    std::lock_guard lock(mutex);
    if (update.attempt != request.attempt) return;
    const bool timeout = update.reason == RecordingStopReason::startup_timeout;
    if (timeout && first_accepted && *first_accepted < update.at) return;
    const bool public_stop = !timeout && update.version != 0;
    if (public_stop && update.version <= last_public_stop_version) return;
    if (public_stop) last_public_stop_version = update.version;
    expire_startup(RecordingClock::now());
    const bool earlier_pause = update.confirmed_pause &&
        (!confirmed_pause || update.confirmed_pause->at < confirmed_pause->at) &&
        (!boundary || update.confirmed_pause->at < boundary->at);
    if (earlier_pause) confirmed_pause = update.confirmed_pause;
    if (source_error) {
      stream_stopped = *source_error;
      if (!interruption) interruption = RecordingInterruption{std::nullopt, std::move(*source_error)};
    }
    const bool installed = remember_stop(update);
    // An autonomous interruption closes image admission before it notifies
    // the GUI. Confirm the GUI's matching version against that genuine cutoff.
    const bool already_interrupted = boundary && boundary->version == 0 &&
        boundary->reason == RecordingStopReason::interrupted && boundary->at <= update.at;
    if (public_stop && (installed || already_interrupted ||
        (earlier_pause && boundary && boundary->reason != RecordingStopReason::startup_timeout)))
      post(RecordingStopCutoffInstalled{update.version});
    condition.notify_one();
  }

  void enqueue(CVPixelBufferRef pixel, CMTime source, std::uint64_t snapshot_sequence = 0) {
    if (!CMTIME_IS_NUMERIC(source)) return;
    std::lock_guard lock(mutex);
    if (boundary) return;
    if (pending.size() >= 3) {
      CFRelease(pending.front().pixel);
      pending.pop_front();
    }
    CFRetain(pixel);
    pending.push_back({pixel, source, snapshot_sequence != 0, snapshot_sequence});
    condition.notify_one();
  }

  void failed(Error problem) {
    std::lock_guard lock(mutex);
    fail_locked(std::move(problem), RecordingClock::now());
    condition.notify_one();
  }

  // Publish the primary failure before stopCapture or writer cleanup can
  // report a secondary failure. Never change an earlier, genuine user cut.
  void fail_locked(Error problem, RecordingClock::time_point at) {
    if (failure) return;
    const bool installed = remember_stop({request.attempt, RecordingStopReason::interrupted, at});
    failure = std::move(problem);
    RecordingDiagnostic fact{.kind = DiagnosticKind::fatal, .at = at, .error_code = failure->code};
    if (installed) fact.cutoff = at;
    const auto& context = failure->safe_context;
    if (auto why = context.find("reason"); why != context.end()) fact.reason = why->second;
    if (auto code = context.find("nativeCode"); code != context.end()) {
      const auto* end = code->second.data() + code->second.size();
      std::int64_t value{};
      auto parsed = std::from_chars(code->second.data(), end, value);
      if (parsed.ec == std::errc{} && parsed.ptr == end) fact.native_code = value;
    }
    post(std::move(fact));
  }

  // Requires mutex. Keep the genuine stop even when an earlier provisional
  // timeout currently governs admission.
  bool remember_stop(const RecordingStop& update) {
    if (update.reason != RecordingStopReason::startup_timeout &&
        (!explicit_boundary || update.at < explicit_boundary->at)) explicit_boundary = update;
    if (boundary && update.at >= boundary->at) return false;
    boundary = update;
    return true;
  }

  // The worker enforces the same absolute startup deadline as the UI.
  // Requires mutex. A prior user or system stop still owns the cutoff.
  void expire_startup(RecordingClock::time_point now) {
    const auto deadline = request.first_frame_deadline;
    if (deadline && now >= *deadline && !first_accepted && (!boundary || *deadline < boundary->at))
      boundary = RecordingStop{request.attempt, RecordingStopReason::startup_timeout, *deadline};
  }

  // Requires mutex. Queue admission closes at stop; submission can continue
  // for pre-cutoff frames once the encoder has already accepted a first frame.
  bool before_cutoff(CMTime source) const {
    return !boundary || (first_accepted && *first_accepted < boundary->at &&
        CMTimeCompare(source, source_time(boundary->at)) < 0);
  }

  bool set_paused(RecordingPauseCommand command) {
    std::lock_guard lock(mutex);
    if (command.attempt != request.attempt || boundary || !first_accepted) return false;
    if (command.sequence <= last_pause_sequence) return true;
    last_pause_sequence = command.sequence;
    pause_commands.push_back(command);
    condition.notify_one();
    return true;
  }

  std::optional<MediaTime> cutoff() const {
    if (!boundary) return std::nullopt;
    auto at = boundary->at;
    if (confirmed_pause) at = std::min(at, confirmed_pause->at);
    return media_time(source_time(at));
  }

  RecordingClock::time_point steady_time(MediaTime time) const {
    return host_snapshot + (time - media_time(host_pts).value_or(time));
  }

  AudioInput& input(Source source) { return audio_inputs[static_cast<std::size_t>(source)]; }

  void stage_audio(Source source, AudioInput::Entry entry) {
    std::lock_guard lock(mutex);
    auto& lane = input(source);
    if (!audio_ingress || lane.closed || !request.resolved.audio.includes(public_audio_source(source))) return;
    entry.sequence = ++lane.sequence;
    const auto occupied = lane.queue.size() + lane.transferring;
    if (occupied >= max_audio_packets) {
      if (occupied > max_audio_packets) {
        ++lane.queue.back().count;
        return;
      }
      AudioInput::Entry rejected{entry.at, entry.sequence};
      rejected.issue = entry.packet || entry.sample
          ? AudioIssue{.reason = "ingress_full", .observed = occupied, .limit = max_audio_packets}
          : entry.issue;
      lane.queue.push_back(std::move(rejected));
    } else {
      lane.queue.push_back(std::move(entry));
    }
    condition.notify_one();
  }

  void stage_system_audio(CMSampleBufferRef sample) {
    AudioInput::Entry entry;
    if (sample) {
      CFRetain(sample);
      entry.sample.reset(sample);
    }
    stage_audio(Source::system, std::move(entry));
  }

  void stage_microphone_audio(std::optional<NativeAudioPacket> packet, AudioIssue issue = {}) {
    AudioInput::Entry entry;
    entry.packet = std::move(packet);
    entry.issue = issue;
    stage_audio(Source::microphone, std::move(entry));
  }

  void microphone_changed(bool permission_denied = false) {
    std::lock_guard lock(mutex);
    auto& lane = input(Source::microphone);
    if (!audio_ingress || lane.closed || !request.resolved.audio.microphone) return;
    lane.closed = true;
    auto& end = lane.queue.emplace_back();
    end.sequence = ++lane.sequence;
    end.issue.reason = permission_denied ? "microphone_permission_denied" : "microphone_input";
    // Serialize loss of the microphone with first-frame admission, including
    // the interval while VideoToolbox is accepting the first candidate.
    if (!first_accepted)
      fail_locked(recording_error(permission_denied ? ErrorCode::permission_denied : ErrorCode::capture_failed,
                                  end.issue.reason), end.at);
    condition.notify_one();
  }

  // Called only by the media worker. Logging toggles never mutate the clocks,
  // ingress queues, fault state or actual PCM.
  bool sync_audio_logging(RecordingClock::time_point at) {
    if (!request.diagnostic_since) return true;
    const auto since = RecordingClock::time_point{RecordingClock::duration{request.diagnostic_since->load()}};
    if (since != log_since) {
      log_since = since;
      audio_details = 0;
      omitted_details = 0;
      for (auto& ranges : committed_gaps) ranges.clear();
      for (auto& lane : audio_inputs) {
        lane.had_fault = false;
        lane.rejected = 0;
      }
    }
    return at >= since;
  }

  void audio_detail(RecordingDiagnostic detail, bool first = false) {
    if (detail.at < log_since) return;
    if (audio_details < max_audio_details || first) {
      ++audio_details;
      post(std::move(detail));
    } else {
      ++omitted_details;
      last_omission = detail.at;
    }
  }

  void mark_source_fault(Source source, const AudioIssue& issue, RecordingClock::time_point at,
                         std::uint64_t lost = 0) {
    auto& lane = input(source);
    const bool logging = sync_audio_logging(at);
    if (logging) lane.rejected += lost;
    const std::string_view reason{issue.reason};
    const bool denied = reason == "microphone_permission_denied";
    const bool disconnected = reason == "microphone_input";
    const auto state = denied ? SourceState::unauthorized :
                       disconnected ? SourceState::disconnected : SourceState::interrupted;
    if (lane.faulted && state == SourceState::interrupted && (!logging || lane.had_fault)) return;
    lane.faulted = true;
    lane.last_event = at;
    audio->set_state(request.attempt.value, source, state);
    audio_detail({.kind = DiagnosticKind::fault, .source = public_audio_source(source),
        .reason = issue.reason, .at = at, .observed = issue.observed, .expected = issue.expected,
        .limit = issue.limit, .native_code = issue.native_code, .count = lost}, !lane.had_fault);
    if (logging) lane.had_fault = true;
    if (!timeline.origin()) {
      const auto category = denied || disconnected ? issue.reason :
          reason == "ingress_full" ? "recording_audio_queue" : "recording_audio_continuity";
      interrupt_at({public_audio_source(source), recording_error(
          denied ? ErrorCode::permission_denied : ErrorCode::capture_failed, category)},
          media_time(source_time(at)).value_or(0ns));
      return;
    }
    report_levels(RecordingClock::now(), source);
  }

  void interrupt_at(RecordingInterruption event, MediaTime at) {
    const auto stop_at = steady_time(at);
    {
      std::lock_guard lock(mutex);
      if (!interruption) {
        interruption = event;
        post(RecordingInterrupted{event, stop_at});
      }
      remember_stop({request.attempt, RecordingStopReason::interrupted, stop_at});
    }
  }

  bool stop_for_audio_writer_stall() {
    if (stalled_audio_prefix) return true;
    const auto error = recording_error(ErrorCode::capture_failed, "recording_media_stalled");
    if (!audio || !first_sync || !writer.tail || writer.failed || pcm.frames() == 0) {
      failed(error);
      return false;
    }

    const auto observed = media_time(source_time(RecordingClock::now())).value_or(0ns);
    auto through = observed;
    {
      std::lock_guard lock(mutex);
      through = cutoff().value_or(through);
    }
    // The spool contains only all-lane commits. Round the exact sample-grid
    // end down on the nanosecond clock so a fractional tick cannot ask for
    // one more sample, then map that effective time through existing cuts.
    const auto grid_end = CMTimeMake(static_cast<std::int64_t>(pcm.frames()), recording_audio_rate);
    auto remaining = media_time(CMTimeConvertScale(grid_end, 1'000'000'000,
                                                  kCMTimeRoundingMethod_RoundTowardZero)).value_or(0ns);
    auto prefix = through;
    for (const auto& interval : timeline.intervals(through)) {
      const auto length = interval.end - interval.begin;
      if (remaining <= length) {
        prefix = interval.begin + remaining;
        break;
      }
      remaining -= length;
    }
    if (timeline.elapsed(prefix) <= 0ns || audio->target_frames(timeline, prefix) > pcm.frames()) {
      failed(error);
      return false;
    }

    const auto lane = writer.blocked_audio_track();
    std::optional<RecordingAudioSource> source;
    if (lane == recording_media::TrackKind::system) source = RecordingAudioSource::system;
    if (lane == recording_media::TrackKind::microphone) source = RecordingAudioSource::microphone;
    // Startup/admission compares the control event to encoder acceptance.
    // The retained media prefix can end before that acceptance timestamp.
    stalled_audio_prefix = prefix;
    interrupt_at({source, error}, observed);
    return true;
  }

  void accept_audio(Source source, AudioInput::Entry entry, std::optional<MediaTime> stop) {
    auto& lane = input(source);
    const auto now = media_time(source_time(entry.at)).value_or(0ns);
    const auto anchor = lane.clock.last_anchor();
    // At most one anchor on the far side of the cut can prove a leading
    // packet. No later samples may occupy the shared PCM queue.
    if (stop && anchor && *anchor >= *stop) return;
    if (entry.sample) entry.packet = read_system_audio(entry.sample.get(), &entry.issue);
    const auto reject = [&](AudioIssue issue) {
      lane.clock = {};
      mark_source_fault(source, issue, entry.at, entry.count);
    };
    if (!entry.packet) return reject(entry.issue);
    const auto start = entry.packet->start;
    if (stop && !anchor && start >= *stop) return;
    if (start < 0ns) return reject({"packet_time"});
    if (start > now + source_lag)
      return reject({.reason = "future_clock", .observed = (start - now).count(),
                     .limit = MediaTime{source_lag}.count()});
    if (lane.last_end && start <= *lane.last_end)
      return reject({"clock_regression", (start - *lane.last_end).count()});
    if (entry.packet->channels != (source == Source::system ? 2U : 1U)) return reject({"packet_format"});

    auto update = lane.clock.observe(std::move(*entry.packet));
    if (update.discontinuity) {
      // observe retains a trustworthy new anchor on a forward clock step.
      mark_source_fault(source, update.issue, entry.at, 1);
    } else if (update.block) {
      lane.pending = std::move(*update.block);
      lane.pending_at = entry.at;
    }
  }

  bool transfer_audio(Source source, std::optional<MediaTime> stop) {
    auto& lane = input(source);
    if (lane.pending) {
      const auto interval = lane.pending->source_time;
      using recording_media::PushResult;
      bool has_native_sample = false;
      const auto result = stop && interval.begin >= *stop ? PushResult::discarded :
          audio->push_recovering(request.attempt.value, source, timeline,
                                 std::move(*lane.pending), &has_native_sample);
      if (result == PushResult::full) {
        if (!timeline.origin()) {
          mark_source_fault(source, {"ingress_full"}, lane.pending_at, 1);
        } else {
          return false;
        }
      } else if (result == PushResult::accepted) {
        if (!lane.begin) lane.begin = interval.begin;
        if (has_native_sample) lane.received = lane.pending_at;
        lane.last_end = interval.end;
        if (lane.faulted && has_native_sample) {
          lane.faulted = false;
          sync_audio_logging(lane.received);
          lane.last_event = lane.received;
          audio->set_state(request.attempt.value, source, SourceState::available);
          audio->refresh_levels(timeline);
          audio_detail({.kind = DiagnosticKind::recovered, .source = public_audio_source(source),
                        .reason = "source_resumed", .at = lane.received});
          report_levels(RecordingClock::now(), source);
        }
      } else if (result == PushResult::discarded) {
        if (sync_audio_logging(lane.pending_at)) ++lane.rejected;
      } else {
        lane.clock = {};
        mark_source_fault(source, {"pcm_rejected"}, lane.pending_at, 1);
      }
      lane.pending.reset();
    }
    std::lock_guard lock(mutex);
    lane.transferring = false;
    return true;
  }

  // Offer the finite snapshot that precedes this turn's expiry watermark.
  // Later callbacks must not indefinitely delay settlement on either lane.
  void drain_audio_ingress(std::optional<MediaTime> stop) {
    if (!audio || stalled_audio_prefix) return;
    std::array<std::size_t, 2> remaining{};
    {
      std::lock_guard lock(mutex);
      for (std::size_t i = 0; i < remaining.size(); ++i)
        remaining[i] = audio_inputs[i].queue.size() + audio_inputs[i].transferring;
    }
    while (remaining[0] || remaining[1]) {
      for (auto source : audio_sources) {
        auto& left = remaining[static_cast<std::size_t>(source)];
        if (!left) continue;
        auto& lane = input(source);
        if (!lane.pending) {
          AudioInput::Entry entry;
          {
            std::lock_guard lock(mutex);
            entry = std::move(lane.queue.front());
            lane.queue.pop_front();
            lane.transferring = true;
          }
          @autoreleasepool { accept_audio(source, std::move(entry), stop); }
        }
        // A blocked packet stays at the head for the next turn after pull.
        if (transfer_audio(source, stop)) --left;
        else left = 0;
      }
    }
  }

  // Requires mutex. Wake immediately for arrivals after the snapshot.
  bool audio_backlog() const {
    return std::ranges::any_of(audio_inputs, [](const auto& lane) {
      return !lane.queue.empty() && !lane.transferring;
    });
  }

  void advance_audio(MediaTime through, MediaTime expired, GapReason reason) {
    for (auto source : audio_sources) {
      if (!request.resolved.audio.includes(public_audio_source(source))) continue;
      auto& lane = input(source);
      // A received packet blocked on PCM capacity is not missing, even when
      // the writer took longer than the normal late-arrival allowance.
      const auto limit = lane.pending ? std::min(expired, lane.pending->source_time.begin) : expired;
      const bool gap = audio->advance_gaps(request.attempt.value, source, timeline, through, limit, reason);
      // A delayed settlement of a historical gap must not undo recovery.
      if (gap && !lane.faulted && (!lane.last_end || *lane.last_end <= limit)) {
        const auto at = RecordingClock::now();
        const auto wait = std::chrono::duration_cast<MediaTime>(at - lane.received);
        const char* cause = reason == GapReason::capacity ? "gap_capacity" :
                            reason == GapReason::final ? "gap_final" : "source_timeout";
        mark_source_fault(source, {.reason = cause, .observed = wait.count(),
                          .limit = MediaTime{source_lag}.count()}, at);
      }
    }
  }

  MediaTime audio_through(MediaTime now, std::optional<MediaTime> stop) {
    auto through = stop ? std::min(*stop, now) : now - resume_snapshot_delay;
    if (resume_command) through = std::min(through, *media_time(source_time(resume_command->at)));
    if (stop && !resume_frame && !resume_command) timeline.stop(*stop);
    return through;
  }

  bool service_audio(MediaTime through, MediaTime now, bool finishing = false, bool waiting_for_tail = false) {
    // Do not expire pending ingress on shutdown. Only when an actual
    // capacity limit is hit may an older hole need to be settled first.
    const auto expired = finishing || waiting_for_tail || timeline.cutoff() ? MediaTime::min() :
        std::min(through, now - source_lag);
    advance_audio(through, expired, GapReason::expired);
    for (auto source : audio_sources) {
      auto& lane = input(source);
      if (!lane.pending) continue;
      const auto frames = lane.pending->interleaved.size() / (source == Source::system ? 2U : 1U);
      if (auto release = audio->release_through(source, frames); release && *release > expired)
        advance_audio(through, std::min(*release, through), GapReason::capacity);
    }
    return feed_audio(through, finishing);
  }

  void log_startup_video_rejection(Pending frame, const char* stage,
                                   RecordingClock::time_point observed_at) {
    const unsigned flag = frame.snapshot ? 2U : 1U;
    if (startup_video_rejected & flag) return;
    startup_video_rejected |= flag;
    const auto relative = CMTimeConvertScale(CMTimeSubtract(frame.source, host_pts),
                                              1000000000, kCMTimeRoundingMethod_Default);
    const auto observed = std::chrono::duration_cast<std::chrono::nanoseconds>(observed_at - host_snapshot);
    post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = stage, .at = observed_at,
        .observed = CMTIME_IS_NUMERIC(relative) ? std::optional{relative.value} : std::nullopt,
        .expected = observed.count(), .count = frame.snapshot ? 1U : 0U});
  }

  void first_sync_failed(const char* stage, std::optional<std::int64_t> native_code = {},
                         std::optional<std::int64_t> drift = {},
                         ErrorCode code = ErrorCode::capture_failed) {
    post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = stage,
                              .observed = drift, .native_code = native_code});
    auto problem = recording_error(code, "recording_first_sync", std::string(stage));
    if (native_code) problem.safe_context["nativeCode"] = std::to_string(*native_code);
    failed(std::move(problem));
  }

  bool audio_ready_for_start(MediaTime start) const {
    for (auto source : audio_sources) {
      if (!request.resolved.audio.includes(public_audio_source(source))) continue;
      const auto begin = audio_inputs[static_cast<std::size_t>(source)].begin;
      if (!begin || *begin > start) return false;
    }
    return true;
  }

  void report_levels(RecordingClock::time_point now, std::optional<Source> changed = {}) {
    if (!audio || !timeline.recording() || (!changed && now < next_level)) return;
    {
      std::lock_guard lock(mutex);
      if (boundary) return;
    }
    if (!changed) next_level = now + 100ms;
    audio->refresh_levels(timeline);
    for (auto source : audio_sources) {
      if (changed && *changed != source) continue;
      if (!request.resolved.audio.includes(public_audio_source(source))) continue;
      const auto level = audio->level(source);
      if (level.state == SourceState::waiting) continue;
      auto& lane = input(source);
      const auto status = level.state == SourceState::available ? RecordingAudioStatus::available :
          level.state == SourceState::unauthorized ? RecordingAudioStatus::permission_denied :
                                                   RecordingAudioStatus::unavailable;
      lane.last_level = std::max(now, lane.last_level + RecordingClock::duration{1});
      post(RecordingAudioLevel{public_audio_source(source), status,
          status == RecordingAudioStatus::available ? std::clamp(level.peak, 0.0F, 1.0F) : 0.0F,
          lane.last_level});
    }
  }

  // Only fully submitted, all-track batches count. Retain bounded ranges
  // until the latest stop/rebuild decision has fixed the playable prefix.
  void note_gaps(const recording_media::Batch& batch) {
    if (batch.gaps.empty() || !sync_audio_logging(RecordingClock::now())) return;
    const auto first_visible = log_since > host_snapshot
        ? audio->target_frames(timeline, media_time(source_time(log_since)).value_or(0ns)) : 0;
    for (const auto& gap : batch.gaps) {
      if (gap.end_frame <= first_visible) continue;
      const auto first = std::max(first_visible, gap.first_frame);
      auto& ranges = committed_gaps[static_cast<std::size_t>(gap.source)];
      const auto cause = gap.reason == GapReason::expired ? "gap_expired" :
                         gap.reason == GapReason::capacity ? "gap_capacity" : "gap_final";
      if (!ranges.empty() && ranges.back().reason == cause && ranges.back().end_frame == first) {
        ranges.back().end_frame = gap.end_frame;
      } else if (ranges.size() < max_audio_details / 2) {
        ranges.push_back({.kind = DiagnosticKind::gap, .source = public_audio_source(gap.source),
            .reason = cause, .first_frame = first, .end_frame = gap.end_frame});
      } else {
        ++omitted_details;
        last_omission = RecordingClock::now();
      }
    }
  }

  void flush_audio_diagnostics(recording_media::FrameIndex frames) {
    if (!sync_audio_logging(RecordingClock::now())) return;
    if (diagnostics_flushed) return;
    diagnostics_flushed = true;
    for (auto source : audio_sources) {
      const auto& lane = input(source);
      for (auto detail : committed_gaps[static_cast<std::size_t>(source)]) {
        if (*detail.first_frame >= frames) break;
        detail.end_frame = std::min(frames, *detail.end_frame);
        audio_detail(std::move(detail));
      }
      if (lane.had_fault || lane.rejected) {
        post(RecordingDiagnostic{.kind = DiagnosticKind::summary, .source = public_audio_source(source),
            .reason = lane.faulted ? "source_unavailable" : "source_available",
            .at = lane.had_fault ? lane.last_event : lane.received, .count = lane.rejected});
      }
    }
    if (omitted_details)
      post(RecordingDiagnostic{.kind = DiagnosticKind::summary, .reason = "diagnostics_omitted",
                                .at = last_omission, .count = omitted_details});
  }

  bool feed_audio(MediaTime through, bool finishing = false) {
    if (!audio || !writer.tail || !timeline.origin() || stalled_audio_prefix) return true;
    for (unsigned n = 0; finishing || n < 3; ++n) {
      if (!audio_batch) {
        audio_batch = audio->pull(timeline, through, 1024);
        if (audio_batch) audio_batch_started = RecordingClock::now();
      }
      if (!audio_batch) {
        if (auto missing = audio->missing_sample()) {
          post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .source = public_audio_source(missing->source),
                                   .reason = "recording_audio_continuity"});
          failed(recording_error(ErrorCode::capture_failed, "recording_audio_continuity"));
          return false;
        }
        return true;
      }
      const auto result = writer.offer_audio(*audio_batch);
      const auto now = RecordingClock::now();
      if (result == Writer::AudioWrite::blocked || result == Writer::AudioWrite::progressed) {
        if (result == Writer::AudioWrite::progressed) {
          last_writer_progress = now;
          audio_committed = audio_batch->source_sample_end;
        }
        if (now - *audio_batch_started >= writer_watchdog) return stop_for_audio_writer_stall();
        if (!finishing) return true;
        if (result == Writer::AudioWrite::blocked) std::this_thread::sleep_for(2ms);
        continue;
      }
      if (result == Writer::AudioWrite::failed || !pcm.append(*audio_batch)) {
        failed(recording_error(ErrorCode::path_not_writable, "recording_audio_finalize",
            writer.writer.error));
        return false;
      }
      last_writer_progress = now;
      audio_committed = audio_batch->source_sample_end;
      note_gaps(*audio_batch);
      audio_batch.reset();
      audio_batch_started.reset();
    }
    return true;
  }

  void service_pause_commands() {
    std::deque<RecordingPauseCommand> commands;
    {
      std::lock_guard lock(mutex);
      if (boundary) {
        resume_command.reset();
        pause_commands.clear();
        return;
      }
      commands.swap(pause_commands);
    }
    for (const auto& command : commands) {
      const auto requested = media_time(source_time(command.at));
      if (!requested || !timeline.origin()) {
        post(RecordingPauseRejected{command.sequence, recording_error(ErrorCode::capture_failed,
            "recording_resume_frame")});
        continue;
      }
      if (!command.paused) {
        resume_command = command;
        snapshot_requested = false;
        continue;
      }
      const auto submitted = media_time(last_submitted);
      const auto committed = std::max(audio_committed.value_or(*requested),
          submitted ? *submitted + 2us : *requested);
      const auto cut = std::max(*requested, committed);
      if (timeline.pause(*requested, committed)) {
        if (audio) {
          // The next active segment must not redisplay a pre-pause peak.
          for (auto source : audio_sources) {
            if (audio->level(source).state != SourceState::available) continue;
            audio->set_state(request.attempt.value, source, SourceState::waiting);
            audio->set_state(request.attempt.value, source, SourceState::available);
          }
        }
        post(RecordingPauseApplied{command.sequence, true, steady_time(cut), timeline.elapsed(cut), {}});
      } else {
        post(RecordingPauseRejected{command.sequence, recording_error(ErrorCode::capture_failed,
            "recording_resume_frame")});
      }
    }
  }

  void admit_first(void* token, CMTime raw, MediaTime origin, RecordingClock::time_point accepted_at) {
    std::lock_guard lock(mutex);
    if (failure || input(Source::microphone).closed) return;
    if (!first_accepted) {
      const auto deadline = request.first_frame_deadline;
      if ((deadline && accepted_at >= *deadline) ||
          (explicit_boundary && accepted_at >= explicit_boundary->at)) return;
      first_accepted = accepted_at;
      first_token = token;
      timeline.start(origin);
      if (boundary && boundary->reason == RecordingStopReason::startup_timeout) {
        boundary = explicit_boundary;
        if (boundary && boundary->version != 0 && boundary->version == last_public_stop_version)
          post(RecordingStopCutoffInstalled{boundary->version});
      }
      post(RecordingFirstFrame{request.resolved, origin, accepted_at, first_frame_time(raw, accepted_at)});
    }
  }

  template <typename Converter>
  bool submit(Pending frame, Converter& converter) {
    const auto source = media_time(frame.source);
    const bool starting = !timeline.origin();
    const auto observed_at = RecordingClock::now();
    if (!source || (starting && audio && !first_frame_time(frame.source, observed_at))) {
      CFRelease(frame.pixel);
      if (starting) {
        // An unproved candidate has not reached VT and cannot own the first token.
        log_startup_video_rejection(frame, "candidate_clock", observed_at);
        return true;
      }
      failed(recording_error(ErrorCode::capture_failed, "hevc_output", "invalid source frame clock"));
      return false;
    }

    const bool resuming = !starting && !timeline.recording() && resume_command &&
        steady_time(*source) >= resume_command->at &&
        RecordingClock::now() <= resume_command->at + resume_timeout;
    if ((!starting && !resuming && !timeline.map(*source)) ||
        (starting && audio && !audio_ready_for_start(*source))) {
      CFRelease(frame.pixel);
      return true;
    }
    CVPixelBufferRef surface = converter.convert(frame.pixel);
    CFRelease(frame.pixel);
    if (!surface && frame.snapshot) {
      if (starting) log_startup_video_rejection(frame, "candidate_pixel_format", observed_at);
      return true;
    }
    if (!surface) {
      failed(recording_error(ErrorCode::unsupported_pixel_format, "metal_conversion"));
      return false;
    }
    void* token = nullptr;
    const auto effective = starting ? 0ns : resuming ? timeline.elapsed(*source) : *timeline.map(*source);
    const auto encoder_time = starting ? frame.source : core_media_time(*timeline.origin() + effective);
    {
      std::lock_guard lock(mutex);
      expire_startup(RecordingClock::now());
      if (failure || !before_cutoff(frame.source) || (resuming && boundary)) {
        CFRelease(surface);
        return !failure;
      }
      token = reinterpret_cast<void*>(++next_submission);
      in_flight.emplace(token, Submission{encoder_time, starting});
    }
    auto options = starting || resuming
        ? @{(__bridge NSString*)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
    VTEncodeInfoFlags information{};
    const auto status = VTCompressionSessionEncodeFrame(encoder, surface, encoder_time,
        kCMTimeInvalid, (__bridge CFDictionaryRef)options, token, &information);
    const auto accepted_at = RecordingClock::now();
    CFRelease(surface);
    if (status || (information & kVTEncodeInfo_FrameDropped)) finish_submission(token);
    if (status) {
      failed(recording_error(ErrorCode::capture_failed, "hevc_submit", status));
      return false;
    }
    if (information & kVTEncodeInfo_FrameDropped) return true;
    if (resuming) {
      resume_frame = ResumeFrame{token, *resume_command, *source, effective};
    } else {
      last_submitted = frame.source;
      if (starting) admit_first(token, frame.source, *source, accepted_at);
    }
    return true;
  }

  void process_encoded(bool finishing = false) {
    for (;;) {
      Encoded result{};
      {
        std::lock_guard lock(mutex);
        if (encoded_samples.empty() || (!finishing && !writer.video_ready())) return;
        result = encoded_samples.front();
        encoded_samples.pop_front();
      }
      @autoreleasepool {
        const bool first = result.token == first_token;
        const bool ready = result.sample && CMSampleBufferDataIsReady(result.sample) &&
            !(result.flags & kVTEncodeInfo_FrameDropped) && result.status == noErr;
        const bool matches_time = ready && CMTimeCompare(pts(result.sample), result.submission.expected_pts) == 0;
        if (resume_frame && resume_frame->token == result.token) {
          const auto frame = *std::exchange(resume_frame, std::nullopt);
          std::lock_guard lock(mutex);
          if (boundary || !resume_command || resume_command->sequence != frame.command.sequence ||
              !matches_time || !sync_sample(result.sample) ||
              !timeline.resume(*media_time(source_time(frame.command.at)), frame.source)) {
            if (result.sample) CFRelease(result.sample);
            continue;
          }
          resume_command.reset();
          last_submitted = core_media_time(frame.source);
          next_level = {};
          if (audio) audio->refresh_levels(timeline);
          post(RecordingPauseApplied{frame.command.sequence, false, steady_time(frame.source), frame.effective,
                                     protection_generation()});
        }
        if (first && (!matches_time || !sync_sample(result.sample))) {
          const auto actual = result.sample ? pts(result.sample) : kCMTimeInvalid;
          const auto expected = result.submission.expected_pts;
          const auto drift = CMTimeConvertScale(CMTimeSubtract(actual, expected),
                                                  1000000000, kCMTimeRoundingMethod_Default);
          const auto* stage = result.status ? "vt_first_status" :
              (result.flags & kVTEncodeInfo_FrameDropped) ? "vt_first_dropped" :
              !ready ? "vt_first_not_ready" : !matches_time ? "vt_first_pts" : "vt_first_non_sync";
          first_sync_failed(stage, result.status ? std::optional{result.status} : std::nullopt,
                            CMTIME_IS_NUMERIC(drift) ? std::optional{drift.value} : std::nullopt);
        } else if (result.status || (ready && !matches_time)) {
          failed(recording_error(ErrorCode::capture_failed, "hevc_output", result.status));
        } else if (matches_time && (first || first_sync) && (!result.submission.first || first)) {
          writer.receive(result.sample);
          if (writer.failed) {
            if (first) first_sync_failed("writer_first_append",
                writer.writer.error ? std::optional{writer.writer.error.code} : std::nullopt,
                {}, ErrorCode::path_not_writable);
            else failed(recording_error(ErrorCode::path_not_writable, "writer_append",
                                        writer.writer.error));
          } else {
            if (first) first_sync = writer.tail != nullptr;
            last_writer_progress = RecordingClock::now();
          }
        }
        if (result.sample) CFRelease(result.sample);
      }
    }
  }

  void request_current_frame(const RecordingPauseCommand& command);

  void check_audio_sources(RecordingClock::time_point now) {
    if (live_microphone && now >= next_source_check) {
      next_source_check = now + 250ms;
      if (microphone_authorization() != RecordingAudioStatus::available) microphone_changed(true);
    }
    if (!timeline.origin()) return;
    for (auto source : audio_sources) {
      if (!request.resolved.audio.includes(public_audio_source(source))) continue;
      const auto& lane = input(source);
      if (lane.faulted || lane.pending || now < lane.received + source_lag) continue;
      {
        std::lock_guard lock(mutex);
        if (!lane.queue.empty()) continue;
      }
      mark_source_fault(source, {.reason = "source_timeout",
          .observed = std::chrono::duration_cast<MediaTime>(now - lane.received).count(),
          .limit = MediaTime{source_lag}.count()}, now);
    }
  }

  template <typename Converter>
  void process_pending(Converter& converter, std::function<void()> release_microphone = {}) {
    std::optional<RecordingClock::time_point> drain_started;
    for (;;) {
      @autoreleasepool {
        process_encoded();
        if (stalled_audio_prefix) return;
        service_pause_commands();
        auto now = RecordingClock::now();
        std::optional<MediaTime> stop;
        {
          std::lock_guard lock(mutex);
          expire_startup(now);
          if (failure || stopped_without_frames()) return;
          stop = cutoff();
        }
        drain_audio_ingress(stop);
        bool close_microphone;
        {
          std::lock_guard lock(mutex);
          if (failure || stopped_without_frames()) return;
          stop = cutoff();
          close_microphone = input(Source::microphone).closed;
        }
        if (close_microphone && release_microphone) {
          live_microphone = false;
          std::exchange(release_microphone, {})();
        }
        if (!stop) refresh_recording_filter(now);
        const auto host_now = media_time(source_time(now)).value_or(0ns);

        if (!stop && audio && !timeline.origin() && active_filter && audio_ready_for_start(host_now)) {
          bool request_snapshot = false;
          {
            std::lock_guard lock(mutex);
            if (!startup_snapshot_in_flight && now >= next_startup_snapshot) {
              startup_snapshot_in_flight = request_snapshot = true;
              next_startup_snapshot = now + resume_snapshot_delay;
            }
          }
          if (request_snapshot) request_current_frame({request.attempt, startup_snapshot_sequence, false, now});
        }

        if (resume_command) {
          if (now >= resume_command->at + resume_timeout) {
            post(RecordingPauseRejected{resume_command->sequence, recording_error(
                ErrorCode::capture_failed, "recording_resume_frame")});
            resume_command.reset();
          } else if (!snapshot_requested && now >= resume_command->at + resume_snapshot_delay) {
            snapshot_requested = true;
            request_current_frame(*resume_command);
          }
        }

        if (audio && first_sync) {
          // While the UI can still install earlier operations, hold a short
          // mutable suffix. Late cutoffs beyond it are rebuilt from PCM.
          const auto through = audio_through(host_now, stop);
          if (!service_audio(through, host_now, false, stop.has_value()) || stalled_audio_prefix) return;
          if (!stop) check_audio_sources(now);
          report_levels(now);
        }

        std::unique_lock lock(mutex);
        if (failure || stopped_without_frames()) return;
        if (first_accepted && !first_sync && now > *first_accepted + writer_watchdog) {
          lock.unlock();
          first_sync_failed("vt_first_timeout");
          return;
        }
        if ((!encoded_samples.empty() || audio_batch) && now > last_writer_progress + writer_watchdog) {
          const bool audio_only = audio_batch && encoded_samples.empty();
          lock.unlock();
          if (audio_only) stop_for_audio_writer_stall();
          else failed(recording_error(ErrorCode::capture_failed, "recording_media_stalled"));
          return;
        }
        stop = cutoff();
        if (stop && !drain_started) drain_started = now;
        if (!pending.empty() && !resume_frame && in_flight.size() < max_in_flight &&
            encoded_samples.size() < max_encoded_samples - max_in_flight &&
            (first_sync || !first_accepted)) {
          const auto frame = pending.front();
          pending.pop_front();
          const bool use = before_cutoff(frame.source) &&
              (!frame.snapshot || (!first_accepted && frame.sequence == startup_snapshot_sequence) ||
               (resume_command && frame.sequence == resume_command->sequence)) &&
              (!CMTIME_IS_NUMERIC(last_submitted) || CMTimeCompare(frame.source, last_submitted) > 0);
          lock.unlock();
          if (use) {
            if (!submit(frame, converter)) {
              std::lock_guard failure_lock(mutex);
              if (failure) return;
            }
          } else {
            CFRelease(frame.pixel);
          }
          continue;
        }
        if (in_flight.size() >= max_in_flight ||
            ((resume_frame || (first_accepted && !first_sync)) && !in_flight.empty())) {
          lock.unlock();
          const auto status = VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid);
          if (status) {
            failed(recording_error(ErrorCode::capture_failed, "hevc_drain", status));
            return;
          }
          lock.lock();
          if (!encoded_samples.empty()) continue;
        }
        if (stop && pending.empty() && encoded_samples.empty() && !audio_batch) {
          // Let each selected source supply a packet spanning the frozen
          // cutoff, plus the following clock anchor, for up to source_lag.
          if (!audio || !first_sync || !timeline.origin()) return;
          const auto proof = audio->progress(timeline, *stop);
          if (proof.video_through == proof.common_through || now >= *drain_started + source_lag) return;
        }
        if (audio_backlog() || (!audio_batch && std::ranges::any_of(audio_sources, [&](Source source) {
              const auto& pending = input(source).pending;
              return pending && !audio->release_through(source,
                  pending->interleaved.size() / (source == Source::system ? 2U : 1U));
            }))) continue;
        condition.wait_for(lock, heartbeat);
      }
    }
  }

  // Callback state is owned only by this attempt's waiter. All startup
  // waits share the stop condition and the first-frame cutoff.
  template <typename Result>
  bool complete_startup(const std::weak_ptr<StartupReply<Result>>& weak_reply, Result result) {
    std::lock_guard lock(mutex);
    auto reply = weak_reply.lock();
    expire_startup(RecordingClock::now());
    if (!reply || boundary) return false;
    reply->result = std::move(result);
    reply->ready = true;
    condition.notify_one();
    return true;
  }

  template <typename Result>
  std::optional<Result> await_startup(std::shared_ptr<StartupReply<Result>>& reply,
                                      RecordingClock::time_point timeout = RecordingClock::time_point::max()) {
    std::unique_lock lock(mutex);
    condition.wait_until(lock, std::min(*request.first_frame_deadline, timeout),
                         [&] { return boundary || reply->ready; });
    expire_startup(RecordingClock::now());
    std::optional<Result> result;
    if (!boundary && reply->ready) result = std::move(reply->result);
    reply.reset();
    return result;
  }

  using ContentReply = std::pair<SCShareableContent*, NSError*>;
  Result<std::pair<SCDisplay*, SCContentFilter*>, RecordingEvent> make_filter();
  void refresh_recording_filter(RecordingClock::time_point);
  void acknowledge_filter_update(std::uint64_t sequence, bool succeeded);
  void protection_ready();
  void drain_protection();
  [[nodiscard]] std::optional<RecordingProtectionGeneration> protection_generation() const;
  void run();
  // Requires mutex. An accepted frame at the cutoff belongs to the next
  // interval even when its source timestamp precedes the cutoff.
  std::optional<RecordingEvent> stopped_without_frames() const {
    if (!boundary || (first_accepted && *first_accepted < boundary->at)) return std::nullopt;
    if (boundary->reason == RecordingStopReason::startup_timeout)
      return RecordingFailure{recording_error(ErrorCode::capture_failed, "first_frame_timeout"), {}};
    if (boundary->reason == RecordingStopReason::display_changed)
      return RecordingFailure{recording_error(ErrorCode::display_configuration_changed, "display_changed"), {}};
    if (boundary->reason == RecordingStopReason::user || boundary->reason == RecordingStopReason::quit)
      return RecordingCancelled{};
    if (failure) return RecordingFailure{*failure, {}};
    if (interruption) return RecordingFailure{interruption->error, {}};
    if (stream_stopped) return RecordingFailure{*stream_stopped, {}};
    return RecordingCancelled{};
  }

  std::optional<RecordingEvent> stopped_before_begin() {
    std::lock_guard lock(mutex);
    expire_startup(RecordingClock::now());
    return stopped_without_frames();
  }
  RecordingEvent record();
  using VerifyMovie = std::function<std::chrono::nanoseconds(NSURL*, const ResolvedRecording&)>;
  RecordingEvent finish_recording(const QString& path, OSStatus flush,
                                  const VerifyMovie& verify = verified_duration);
  void finish_submission(void* token) {
    std::lock_guard lock(mutex);
    in_flight.erase(token);
    condition.notify_one();
  }

  static void encoded(void* context, void* token, OSStatus status, VTEncodeInfoFlags flags,
                      CMSampleBufferRef sample) {
    auto& capture = *static_cast<Capture*>(context);
    std::lock_guard lock(capture.mutex);
    const auto found = capture.in_flight.find(token);
    if (found == capture.in_flight.end()) return;
    if (capture.encoded_samples.size() >= max_encoded_samples) {
      capture.fail_locked(recording_error(ErrorCode::capture_failed, "recording_media_stalled"),
                          RecordingClock::now());
    } else {
      if (sample) CFRetain(sample);
      capture.encoded_samples.push_back({token, found->second, status, flags, sample});
    }
    capture.in_flight.erase(found);
    capture.condition.notify_one();
  }

  RecordingRequest request;
  RecordingPort::EventHandler events;
  FileStorePort& files;
  const WindowLookup windows;
  std::shared_ptr<const MacRecordingWindowProtection> protected_windows;
  QtRecordingFile file;
  std::mutex mutex;
  std::condition_variable condition;
  std::deque<Pending> pending;
  std::optional<RecordingStop> boundary;
  std::optional<RecordingStop> explicit_boundary;
  std::uint64_t last_public_stop_version{};
  std::optional<Error> failure;
  std::optional<Error> stream_stopped;
  Writer writer;
  std::uintptr_t next_submission{};
  std::unordered_map<void*, Submission> in_flight;
  std::deque<Encoded> encoded_samples;
  void* first_token{};
  bool first_sync{};
  bool audio_ingress{true};
  bool live_microphone{};
  dispatch_group_t retired_inputs{dispatch_group_create()};
  std::array<AudioInput, 2> audio_inputs;
  std::array<std::vector<RecordingDiagnostic>, 2> committed_gaps;
  unsigned audio_details{};
  RecordingClock::time_point log_since{};
  std::uint64_t omitted_details{};
  RecordingClock::time_point last_omission{};
  std::optional<RecordingInterruption> interruption;
  std::optional<recording_media::Audio> audio;
  RecordingPcmSpool pcm;
  recording_media::Timeline timeline;
  std::optional<MediaTime> audio_committed;
  std::optional<recording_media::Batch> audio_batch;
  std::optional<RecordingClock::time_point> audio_batch_started;
  std::optional<MediaTime> stalled_audio_prefix;
  RecordingClock::time_point last_writer_progress = RecordingClock::now();
  bool diagnostics_flushed{};
  std::optional<ResumeFrame> resume_frame;
  std::deque<RecordingPauseCommand> pause_commands;
  std::uint64_t last_pause_sequence{};
  std::optional<RecordingPauseBoundary> confirmed_pause;
  std::optional<RecordingPauseCommand> resume_command;
  bool snapshot_requested{};
  SCContentFilter* active_filter{};
  SCDisplay* active_display{};
  SCStream* active_stream{};
  WindowFilterSet installed_windows;
  WindowFilterSet updating_windows;
  SCContentFilter* updating_filter{};
  std::shared_ptr<StartupReply<ContentReply>> filter_query;
  WindowSnapshot queried_windows;
  // All submissions run in order on the capture worker. Completion callbacks
  // report their sequence under the media mutex and never install a filter.
  std::uint64_t next_filter_update{};
  std::uint64_t pending_filter_update{};
  std::optional<bool> filter_update_succeeded;
  bool reconcile_filter{};
  bool pending_reconciliation{};
  RecordingClock::time_point next_filter_query{};
  RecordingClock::time_point filter_operation_deadline{};
  CGRect active_rect{};
  std::shared_ptr<CaptureCallbackGate> snapshot_gate;
  bool startup_snapshot_in_flight{};
  RecordingClock::time_point next_startup_snapshot{};
  unsigned startup_video_rejected{};
  RecordingClock::time_point next_level{};
  RecordingClock::time_point next_source_check{};
  VTCompressionSessionRef encoder{};
  CMTime last_submitted = kCMTimeInvalid;
  std::optional<RecordingClock::time_point> first_accepted;
  const RecordingClock::time_point host_snapshot = RecordingClock::now();
  const CMTime host_pts = CMClockGetTime(CMClockGetHostTimeClock());
};

}  // namespace
}  // namespace hdrshot

@interface HdrShotRecordingSource : NSObject <SCStreamOutput, SCStreamDelegate>
- (instancetype)initWithCapture:(hdrshot::Capture*)capture;
- (void)detach;
- (void)acceptStartForStream:(SCStream*)stream;
@end

@implementation HdrShotRecordingSource {
  std::mutex _captureMutex;
  std::weak_ptr<hdrshot::Capture> _weakCapture;
  NSError* _pendingStop;
  bool _started;
}
- (instancetype)initWithCapture:(hdrshot::Capture*)capture {
  self = [super init];
  if (self) _weakCapture = capture->weak_from_this();
  return self;
}

- (void)detach {
  std::lock_guard lock(_captureMutex);
  _weakCapture.reset();
}

- (void)acceptStartForStream:(SCStream*)stream {
  NSError* error = nil;
  {
    std::lock_guard lock(_captureMutex);
    _started = true;
    error = std::exchange(_pendingStop, nil);
  }
  if (error) [self stream:stream didStopWithError:error];
}

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  const auto observed_at = hdrshot::RecordingClock::now();
  std::lock_guard lock(_captureMutex);
  auto capture = _weakCapture.lock();
  if (!capture) return;
  if (type == SCStreamOutputTypeAudio) {
    capture->stage_system_audio(sample);
    return;
  }
  if (type != SCStreamOutputTypeScreen) return;
  NSDictionary* attachment = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false) firstObject];
  NSNumber* status = attachment[SCStreamFrameInfoStatus];
  const auto pixel = CMSampleBufferGetImageBuffer(sample);
  if (status && status.intValue == SCFrameStatusComplete && pixel)
    capture->enqueue(pixel, CMSampleBufferGetPresentationTimeStamp(sample));
  if (_started && status && status.intValue == SCFrameStatusSuspended) {
    const auto at = capture->interruption_time(CMSampleBufferGetPresentationTimeStamp(sample), observed_at);
    auto error = hdrshot::recording_error(hdrshot::ErrorCode::capture_failed, "screen_stream_stopped");
    capture->stop({capture->request.attempt, hdrshot::RecordingStopReason::interrupted, at}, error);
    capture->post(hdrshot::RecordingInterrupted{hdrshot::RecordingInterruption{std::nullopt, std::move(error)}, at});
  }
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  const auto at = hdrshot::RecordingClock::now();
  std::lock_guard lock(_captureMutex);
  auto capture = _weakCapture.lock();
  if (!capture) return;
  if (!_started) {
    _pendingStop = error;
    return;
  }
  auto problem = hdrshot::recording_error(hdrshot::ErrorCode::capture_failed,
      "screen_stream_stopped", error);
  capture->stop({capture->request.attempt, hdrshot::RecordingStopReason::interrupted, at}, problem);
  capture->post(hdrshot::RecordingInterrupted{hdrshot::RecordingInterruption{std::nullopt, std::move(problem)}, at});
}
@end

namespace hdrshot {
namespace {

using FilterLookup = Result<std::pair<SCDisplay*, SCContentFilter*>, RecordingEvent>;

RecordingProtectionGeneration window_generation(const WindowSnapshot& snapshot) {
  return snapshot.protection ? snapshot.protection->generation : 0;
}

WindowFilterSet resolve_exclusions(SCShareableContent* content, const WindowSnapshot& snapshot,
    DisplayId display, const WindowFilterSet& installed = {}, const WindowSnapshot* queried = nullptr) {
  WindowFilterSet excluded{window_generation(snapshot), {}};
  for (const auto& identity : snapshot.current) {
    if (identity.display != display) continue;
    if (installed.generation == excluded.generation) {
      if (const auto* retained = installed.contains(identity)) {
        excluded.windows.push_back(*retained);
        continue;
      }
    }
    auto* window = content && queried && window_generation(*queried) == excluded.generation &&
            std::ranges::find(queried->current, identity) != queried->current.end()
        ? owned_window(content, identity.number) : nil;
    if (!window && snapshot.selection == identity) window = snapshot.prefetched_selection;
    if (window) excluded.windows.push_back({identity, window});
  }
  return excluded;
}

SCContentFilter* display_filter(SCDisplay* display, const WindowFilterSet& exclusions) {
  auto* windows = [NSMutableArray<SCWindow*> arrayWithCapacity:exclusions.windows.size()];
  for (const auto& entry : exclusions.windows) [windows addObject:entry.native];
  @try {
    return [[SCContentFilter alloc] initWithDisplay:display excludingWindows:windows];
  } @catch (NSException*) {
    return nil;
  }
}

FilterLookup Capture::make_filter() {
  const auto display_id = request.resolved.selection.display.id;
  if (auto stopped = stopped_before_begin()) return FilterLookup::failure(std::move(*stopped));
  const auto initial_windows = windows ? windows(request.attempt) : WindowSnapshot{};
  auto reply = std::make_shared<StartupReply<ContentReply>>();
  const std::weak_ptr weak_reply = reply;
  const auto weak_capture = weak_from_this();
  [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
      completionHandler:^(SCShareableContent* result, NSError* error) {
        if (auto capture = weak_capture.lock())
          capture->complete_startup(weak_reply, ContentReply{result, error});
      }];
  const auto content = await_startup(reply);
  if (!content) {
    return FilterLookup::failure(stopped_before_begin().value_or(RecordingFailure{
        recording_error(ErrorCode::capture_failed, "display_lookup"), {}}));
  }
  SCDisplay* display = nil;
  for (SCDisplay* candidate in content->first.displays) {
    if (candidate.displayID == display_id.value) display = candidate;
  }
  if (!display) {
    return FilterLookup::failure(RecordingFailure{recording_error(
        ErrorCode::display_configuration_changed, "display_lookup", content->second), {}});
  }
  const auto snapshot = windows ? windows(request.attempt) : WindowSnapshot{};
  auto excluded = resolve_exclusions(content->first, snapshot, display_id, {}, &initial_windows);
  const auto optional_deadline = std::min(RecordingClock::now() + 150ms, *request.first_frame_deadline - 350ms);
  if (excluded.windows.size() < snapshot.current.size() && optional_deadline > RecordingClock::now()) {
    auto own_reply = std::make_shared<StartupReply<ContentReply>>();
    const std::weak_ptr weak_own_reply = own_reply;
    [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:
        ^(SCShareableContent* result, NSError* error) {
          if (auto capture = weak_capture.lock())
            capture->complete_startup(weak_own_reply, ContentReply{result, error});
        }];
    const auto own = await_startup(own_reply, optional_deadline);
    excluded = resolve_exclusions(own ? own->first : nil, windows(request.attempt), display_id,
                                  excluded, &snapshot);
  }
  if (excluded.windows.size() < snapshot.current.size()) {
    post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = "window_exclusion",
                             .observed = excluded.windows.size(), .expected = snapshot.current.size()});
  }
  auto* filter = display_filter(display, excluded);
  if (filter) installed_windows = std::move(excluded);
  else filter = display_filter(display, {});
  return FilterLookup::success({display, filter});
}

void Capture::refresh_recording_filter(RecordingClock::time_point now) {
  if (!windows || !active_stream || now < next_filter_query) return;
  bool force = false;
  {
    std::lock_guard lock(mutex);
    if (pending_filter_update) {
      if (!filter_update_succeeded && now < filter_operation_deadline) return;
      if (filter_update_succeeded.value_or(false)) {
        installed_windows = std::move(updating_windows);
        active_filter = updating_filter;
      } else if (!filter_update_succeeded || pending_reconciliation) {
        // A late success can change the stream after a newer request. Keep
        // the last acknowledged filter locally and reassert the live set.
        reconcile_filter = true;
      }
      pending_filter_update = 0;
      pending_reconciliation = false;
      filter_update_succeeded.reset();
      updating_windows = {};
      updating_filter = nil;
      next_filter_query = now + 500ms;
      return;
    }
    force = reconcile_filter;
  }

  const auto display = request.resolved.selection.display.id;
  const auto snapshot = windows(request.attempt);
  if (!protected_windows && snapshot.protection) {
    protected_windows = snapshot.protection;
    protection_ready();
  }
  auto desired = resolve_exclusions(nil, snapshot, display, installed_windows);
  const bool different = !desired.matches(installed_windows);
  if (filter_query) {
    SCShareableContent* content = nil;
    {
      std::lock_guard lock(mutex);
      if (!filter_query->ready && now < filter_operation_deadline && !different) return;
      if (filter_query->ready) content = filter_query->result.first;
      filter_query.reset();
    }
    if (content) desired = resolve_exclusions(content, snapshot, display, desired, &queried_windows);
    queried_windows = {};
    next_filter_query = now + 500ms;
  }

  if (!desired.matches(installed_windows) || force) {
    auto* filter = display_filter(active_display, desired);
    if (!filter) {
      next_filter_query = now + 1s;
      return;
    }
    updating_windows = std::move(desired);
    updating_filter = filter;
    const auto sequence = ++next_filter_update;
    {
      std::lock_guard lock(mutex);
      pending_filter_update = sequence;
      pending_reconciliation = reconcile_filter;
      reconcile_filter = false;
    }
    filter_operation_deadline = now + 1s;
    const auto weak_capture = weak_from_this();
    [active_stream updateContentFilter:filter completionHandler:^(NSError* error) {
      if (auto capture = weak_capture.lock()) capture->acknowledge_filter_update(sequence, !error);
    }];
    return;
  }

  const bool missing = std::ranges::any_of(snapshot.current, [&](const auto& identity) {
    return identity.display == display && !installed_windows.contains(identity);
  });
  if (!missing || now < next_filter_query) return;
  filter_query = std::make_shared<StartupReply<ContentReply>>();
  queried_windows = snapshot;
  filter_operation_deadline = now + 1s;
  const std::weak_ptr weak_query = filter_query;
  const auto weak_capture = weak_from_this();
  [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:
      ^(SCShareableContent* result, NSError* error) {
        if (auto capture = weak_capture.lock())
          capture->complete_startup(weak_query, ContentReply{result, error});
      }];
}

void Capture::acknowledge_filter_update(std::uint64_t sequence, bool succeeded) {
  std::lock_guard lock(mutex);
  if (pending_filter_update == sequence) filter_update_succeeded = succeeded;
  else if (succeeded) reconcile_filter = true;
  condition.notify_one();
}

std::optional<RecordingProtectionGeneration> Capture::protection_generation() const {
  if (!protected_windows) return std::nullopt;
  return protected_windows->generation;
}

void Capture::protection_ready() {
  if (protected_windows && protected_windows->mark_ready())
    post(RecordingProtectionReady{protected_windows->generation});
}

void Capture::drain_protection() {
  if (protected_windows) post(RecordingProtectionDrained{protected_windows->generation});
}

SCStreamConfiguration* capture_configuration(const ResolvedRecording& mode, CGRect source_rect,
                                               bool system_audio) {
  const bool sdr_709 = !hdr(mode) && mode.format.sdr_gamut == RecordingSdrGamut::bt709;
  // Canonical composition preserves extended P3 until it is converted to BT.709.
  SCStreamConfiguration* config = (hdr(mode) || sdr_709)
      ? [SCStreamConfiguration streamConfigurationWithPreset:SCStreamConfigurationPresetCaptureHDRStreamCanonicalDisplay]
      : [SCStreamConfiguration new];
  if (!hdr(mode)) {
    config.pixelFormat = kCVPixelFormatType_64RGBAHalf;
    config.colorSpaceName = sdr_709 ? kCGColorSpaceExtendedLinearSRGB : kCGColorSpaceLinearDisplayP3;
  }
  const auto area = mode.selection.local_pixels;
  config.sourceRect = source_rect;
  config.scalesToFit = NO;
  config.width = static_cast<size_t>(area.width);
  config.height = static_cast<size_t>(area.height);
  config.showsCursor = YES;
  config.minimumFrameInterval = CMTimeMake(1, static_cast<int>(mode.format.frame_rate));
  config.queueDepth = 6;
  config.capturesAudio = system_audio;
  if (system_audio) {
    config.sampleRate = recording_audio_rate;
    config.channelCount = 2;
  }
  return config;
}

void Capture::request_current_frame(const RecordingPauseCommand& command) {
  if (!active_filter) return;
  if (!snapshot_gate) {
    snapshot_gate = std::make_shared<CaptureCallbackGate>();
    snapshot_gate->capture = weak_from_this();
  }
  const auto gate = snapshot_gate;
  const auto sequence = command.sequence;
  auto config = capture_configuration(request.resolved, active_rect, false);
  [SCScreenshotManager captureSampleBufferWithFilter:active_filter configuration:config
      completionHandler:^(CMSampleBufferRef sample, NSError* error) {
        gate->receive([&](Capture& capture) {
          if (sequence == startup_snapshot_sequence) {
            {
              std::lock_guard lock(capture.mutex);
              capture.startup_snapshot_in_flight = false;
            }
            if (error || !sample)
              capture.post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = "startup_snapshot_output",
                  .native_code = error ? std::optional{error.code} : std::nullopt});
            capture.condition.notify_one();
          }
          if (error || !sample) return;
          auto pixel = CMSampleBufferGetImageBuffer(sample);
          if (pixel) capture.enqueue(pixel, pts(sample), sequence);
        });
      }];
}

class RecordingMicrophone {
 public:
  explicit RecordingMicrophone(dispatch_group_t retired) : retired_(retired) {}
  ~RecordingMicrophone() { stop(); }

  std::optional<Error> start(const std::shared_ptr<Capture>& capture) {
    if (microphone_authorization() != RecordingAudioStatus::available)
      return recording_error(ErrorCode::permission_denied, "microphone_permission_denied");
    if (![AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio])
      return recording_error(ErrorCode::capture_failed, "microphone_input", "No input device");

    NSError* error = nil;
    @try {
      engine_ = [AVAudioEngine new];
      input_ = engine_.inputNode;
      const auto format = [input_ outputFormatForBus:0];
      if (format.channelCount == 0 || format.sampleRate <= 0)
        return recording_error(ErrorCode::capture_failed, "microphone_input", "Invalid input format");
      gate_ = std::make_shared<CaptureCallbackGate>();
      gate_->capture = capture;
      const auto gate = gate_;
      [input_ installTapOnBus:0 bufferSize:1024 format:format
                         block:^(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp) {
        gate->receive([&](Capture& current) {
          AudioIssue issue;
          auto packet = read_microphone_audio(buffer, timestamp, &issue);
          current.stage_microphone_audio(std::move(packet), issue);
        });
      }];
      tapped_ = true;
      listener_ = [[NSNotificationCenter defaultCenter] addObserverForName:AVAudioEngineConfigurationChangeNotification
          object:engine_ queue:nil usingBlock:^(NSNotification*) {
            gate->receive([](Capture& current) { current.microphone_changed(); });
          }];
      [engine_ prepare];
      if ([engine_ startAndReturnError:&error]) return std::nullopt;
    } @catch (NSException* exception) {
      const auto detail = exception.reason.UTF8String;
      return recording_error(ErrorCode::capture_failed, "microphone_input", detail ? detail : "");
    }
    return recording_error(ErrorCode::capture_failed, "microphone_input", error);
  }

  void stop() {
    if (gate_) gate_->detach();
    gate_.reset();
    if (!engine_) return;
    // The retired tap cannot reach this or any subsequent Capture. A slow
    // device teardown must not stall the remaining source or MP4 finalization.
    id listener = std::exchange(listener_, nil);
    auto input = std::exchange(input_, nil);
    auto engine = std::exchange(engine_, nil);
    const bool tapped = std::exchange(tapped_, false);
    dispatch_group_async(retired_, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      if (listener) [[NSNotificationCenter defaultCenter] removeObserver:listener];
      if (tapped) [input removeTapOnBus:0];
      [engine stop];
    });
  }

 private:
  dispatch_group_t retired_{};
  AVAudioEngine* engine_{};
  AVAudioInputNode* input_{};
  id listener_{};
  std::shared_ptr<CaptureCallbackGate> gate_;
  bool tapped_{};
};

RecordingEvent Capture::record() {
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);
  auto native_filter = make_filter();
  if (!native_filter) return std::move(native_filter.error());
  auto [display, filter] = std::move(native_filter.value());
  if (!filter)
    return RecordingFailure{recording_error(ErrorCode::capture_failed, "display_filter"), {}};
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);

  auto query = resolve_mode({{}, request.resolved.selection, request.resolved.format, request.resolved.audio});
  if (!query) return RecordingFailure{query.error(), {}};
  request.resolved = query.value();
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);

  auto path = file.prepare(files, request.output_directory);
  if (!path) return RecordingFailure{path.error(), {}};
  NSError* error = nil;
  const auto selected_audio = request.resolved.audio;
  if (selected_audio.system || selected_audio.microphone) {
    audio.emplace(request.attempt.value,
        recording_media::Selection{selected_audio.system, selected_audio.microphone},
        recording_audio_rate, audio_limits);
    if (!pcm.open(path.value(), audio->tracks()))
      return RecordingFailure{recording_error(ErrorCode::path_not_writable, "recording_audio_finalize"), {}};
  }
  const auto layout = audio ? audio->tracks() : std::span<const recording_media::Track>{};
  if (!writer.open(file_url(path.value()), &error, layout))
    return RecordingFailure{recording_error(ErrorCode::path_not_writable, "writer_open", error), {}};
  std::unique_ptr<MetalConverter> converter;
  const auto open = [&](const ResolvedRecording& mode) -> std::optional<Error> {
    auto candidate = std::make_unique<MetalConverter>();
    NSError* setup_error = nil;
    if (!candidate->open(mode, &setup_error))
      return recording_error(ErrorCode::capture_failed, "metal_setup", setup_error);
    const auto status = make_encoder(mode, &Capture::encoded, this, &encoder);
    if (status) {
      dispose_encoder(std::exchange(encoder, nullptr));
      return recording_error(ErrorCode::unsupported_encoding, "hevc_open", status);
    }
    converter = std::move(candidate);
    return std::nullopt;
  };
  if (auto failure = open_with_chroma_fallback(request.resolved, open))
    return RecordingFailure{std::move(*failure), {}};

  const auto rect = request.resolved.selection.local_pixels;
  const auto original = request.resolved.selection.display.capture_size_px;
  const double scale_x = original.width / display.frame.size.width;
  const double scale_y = original.height / display.frame.size.height;
  if (std::abs(scale_x - filter.pointPixelScale) > 0.02 || std::abs(scale_y - filter.pointPixelScale) > 0.02)
    return RecordingFailure{recording_error(ErrorCode::display_configuration_changed, "display_scale_changed"), {}};

  active_filter = filter;
  active_display = display;
  active_rect = CGRectMake(rect.x / scale_x, rect.y / scale_y, rect.width / scale_x, rect.height / scale_y);
  auto config = capture_configuration(request.resolved, active_rect, selected_audio.system);
  auto queue = dispatch_queue_create("dev.hdrshot.recording.frames", DISPATCH_QUEUE_SERIAL);
  auto audio_queue = selected_audio.system
      ? dispatch_queue_create("dev.hdrshot.recording.system-audio", DISPATCH_QUEUE_SERIAL) : nullptr;
  HdrShotRecordingSource* observer = nil;
  SCStream* stream = nil;
  const auto configure_stream = [&](SCContentFilter* candidate) -> std::optional<RecordingFailure> {
    observer = [[HdrShotRecordingSource alloc] initWithCapture:this];
    stream = [[SCStream alloc] initWithFilter:candidate configuration:config delegate:observer];
    NSError* stream_error = nil;
    if (![stream addStreamOutput:observer type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&stream_error])
      return RecordingFailure{recording_error(ErrorCode::capture_failed, "stream_output", stream_error), {}};
    if (audio_queue && ![stream addStreamOutput:observer type:SCStreamOutputTypeAudio
        sampleHandlerQueue:audio_queue error:&stream_error])
      return RecordingFailure{recording_error(ErrorCode::capture_failed, "system_audio_input", stream_error), {}};
    return std::nullopt;
  };
  const auto remove_outputs = [&] {
    [observer detach];
    for (auto type : {SCStreamOutputTypeScreen, SCStreamOutputTypeAudio}) {
      if (type == SCStreamOutputTypeAudio && !audio_queue) continue;
      NSError* problem = nil;
      if (![stream removeStreamOutput:observer type:type error:&problem])
        post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup,
            .source = type == SCStreamOutputTypeAudio ? std::optional{RecordingAudioSource::system} : std::nullopt,
            .reason = "stream_output_remove",
            .native_code = problem ? std::optional{problem.code} : std::nullopt});
    }
  };
  if (auto failure = configure_stream(filter)) return *failure;

  RecordingMicrophone microphone(retired_inputs);
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);
  if (selected_audio.microphone) {
    if (auto error = microphone.start(shared_from_this())) return RecordingFailure{std::move(*error), {}};
    live_microphone = true;
  }
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);

  const auto start_stream = [&] {
    auto reply = std::make_shared<StartupReply<NSError*>>();
    const std::weak_ptr weak_reply = reply;
    const auto weak_capture = weak_from_this();
    __weak SCStream* weak_stream = stream;
    [stream startCaptureWithCompletionHandler:^(NSError* error) {
      auto capture = weak_capture.lock();
      if (capture && capture->complete_startup(weak_reply, error)) return;
      if (!error) [weak_stream stopCaptureWithCompletionHandler:^(NSError*) {}];
    }];
    return await_startup(reply);
  };
  auto started = start_stream();
  const auto retry_without_exclusions = [&] {
    if (installed_windows.windows.empty() || !started || !*started ||
        ![(*started).domain isEqualToString:SCStreamErrorDomain]) return false;
    switch ((*started).code) {
      case SCStreamErrorFailedToStart:
      case SCStreamErrorInvalidParameter:
      case SCStreamErrorNoWindowList:
      case SCStreamErrorNoCaptureSource: return true;
      default: return false;
    }
  };
  if (retry_without_exclusions()) {
    if (auto stopped = stopped_before_begin()) return std::move(*stopped);
    if (auto* fallback = display_filter(display, {})) {
      post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = "stream_start",
                                .native_code = (*started).code});
      remove_outputs();
      {
        std::lock_guard lock(mutex);
        for (const auto& item : pending) CFRelease(item.pixel);
        pending.clear();
        input(Source::system).queue.clear();
      }
      active_filter = fallback;
      installed_windows = {};
      if (auto failure = configure_stream(fallback)) return *failure;
      started = start_stream();
    }
  }
  if (started && !*started) {
    [observer acceptStartForStream:stream];
    active_stream = stream;
    protection_ready();
    process_pending(*converter, [&] { microphone.stop(); });
    active_stream = nil;
  } else if (started && *started) {
    post(RecordingDiagnostic{.kind = DiagnosticKind::fatal, .reason = "stream_start",
                              .native_code = (*started).code, .error_code = ErrorCode::capture_failed});
  }

  {
    std::lock_guard lock(mutex);
    audio_ingress = false;
  }
  microphone.stop();
  if (snapshot_gate) snapshot_gate->detach();
  snapshot_gate.reset();
  remove_outputs();
  if (started && !*started) {
    const auto stopped = dispatch_semaphore_create(0);
    __block NSError* stop_problem = nil;
    [stream stopCaptureWithCompletionHandler:^(NSError* problem) {
      stop_problem = problem;
      dispatch_semaphore_signal(stopped);
    }];
    if (dispatch_semaphore_wait(stopped, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC)))
      post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "stream_stop_timeout",
                                .limit = MediaTime{4s}.count()});
    else if (stop_problem)
      post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "stream_stop",
                                .native_code = stop_problem.code});
  }
  stream = nil;
  observer = nil;
  active_filter = nil;
  if (!started || *started) {
    if (auto stopped_attempt = stopped_before_begin()) return std::move(*stopped_attempt);
    return RecordingFailure{recording_error(ErrorCode::capture_failed, "stream_start",
                                            started ? *started : nil), {}};
  }
  const auto flush = VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid);
  if (flush)
    post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "hevc_drain", .native_code = flush});
  process_encoded(true);

  return finish_recording(path.value(), flush);
}

RecordingEvent Capture::finish_recording(const QString& path, OSStatus flush,
                                          const VerifyMovie& verify) {
  const auto& mode = request.resolved;
  std::optional<MediaTime> raw_stop;
  {
    std::lock_guard lock(mutex);
    audio_ingress = false;
    if (auto result = stopped_without_frames()) return std::move(*result);
    if (flush || writer.failed || !writer.tail || !in_flight.empty() || !encoded_samples.empty() ||
        (first_token && !first_sync) || failure)
      return RecordingFailure{failure.value_or(recording_error(
          ErrorCode::capture_failed, "hevc_drain", flush)), {}};
    raw_stop = cutoff();
  }
  if (!raw_stop)
    return RecordingFailure{recording_error(ErrorCode::capture_failed, "hevc_drain"), {}};

  if (audio) {
    if (!stalled_audio_prefix) {
      // Admission is closed. Drain at most two bounded FIFOs, alternating
      // transfer and writes so a full PCM queue cannot prevent tail delivery.
      bool drained = false;
      for (size_t pass = 0; pass <= 2 * (max_audio_packets + 2); ++pass) {
        {
          std::lock_guard lock(mutex);
          raw_stop = cutoff().value_or(*raw_stop);
        }
        timeline.stop(*raw_stop);
        drain_audio_ingress(raw_stop);
        drained = std::ranges::all_of(audio_inputs, [](const auto& lane) {
          return lane.queue.empty() && !lane.pending;
        });
        if (drained) {
          advance_audio(*raw_stop, *raw_stop, GapReason::final);
          if (!feed_audio(*raw_stop, true)) break;
        } else if (!service_audio(*raw_stop, *raw_stop, true)) break;
        if (drained || stalled_audio_prefix) break;
      }
      std::lock_guard lock(mutex);
      if (failure) return RecordingFailure{*failure, {}};
      if (!drained && !stalled_audio_prefix)
        return RecordingFailure{recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity"), {}};
    }
    if (stalled_audio_prefix) {
      std::lock_guard lock(mutex);
      raw_stop = std::min(cutoff().value_or(*raw_stop), *stalled_audio_prefix);
      timeline.stop(*raw_stop);
    }
    audio->seal(request.attempt.value);
  }

  const auto first = writer.first;
  const auto zero = media_time(first).value_or(0ns);
  const auto effective_end = [&](MediaTime stop) {
    return timeline.origin() ? timeline.elapsed(stop) : stop - zero;
  };
  const auto frames_through = [&](MediaTime stop) {
    return audio ? audio->target_frames(timeline, stop) : recording_media::FrameIndex{};
  };
  auto finalized_end = effective_end(*raw_stop);
  auto finalized_frames = frames_through(*raw_stop);
  if (finalized_end <= 0ns || (audio && (finalized_frames == 0 || pcm.frames() < finalized_frames))) {
    std::lock_guard lock(mutex);
    return RecordingFailure{interruption ? interruption->error :
        recording_error(ErrorCode::capture_failed, "mp4_trim_duration"), {}};
  }

  const auto tail = pts(writer.tail);
  const auto limit = CMTimeAdd(first, core_media_time(finalized_end));
  const auto tail_grid = track_time(CMTimeSubtract(tail, first), track_scale);
  const auto limit_grid = track_time(core_media_time(finalized_end), track_scale);
  const auto tail_position = CMTimeCompare(tail_grid, limit_grid);
  bool rebuild = stalled_audio_prefix || tail_position > 0 || (!audio && tail_position == 0) ||
      (audio && pcm.frames() > finalized_frames);
  const bool sealed = rebuild
      ? writer.finish_for_trim(CMTimeMaximum(limit, CMTimeAdd(tail,
            CMTimeMake(1, static_cast<int>(mode.format.frame_rate)))))
      : audio ? writer.finish(limit, {core_media_time(finalized_end), finalized_frames})
              : writer.finish(limit);
  if (!sealed)
    return RecordingFailure{recording_error(ErrorCode::path_not_writable,
        audio ? "recording_audio_finalize" : "writer_finish", writer.writer.error), {}};

  auto movie = path;
  bool remuxed = true;
  auto duration = rebuild ? 0ns : verify(file_url(path), mode);
  for (;;) {
    MediaTime candidate{};
    recording_media::FrameIndex candidate_frames{};
    {
      std::lock_guard lock(mutex);
      if (auto result = stopped_without_frames()) return std::move(*result);
      const auto latest = cutoff();
      if (!latest) return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim"), {}};
      candidate = effective_end(*latest);
      candidate_frames = frames_through(*latest);
      if (candidate <= 0ns || (audio && (candidate_frames == 0 || candidate_frames > pcm.frames())))
        return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim_duration"), {}};

      // Source, encoding and track layout are fixed for this attempt. Decide
      // whether the result still applies and publish under the same lock.
      if (!rebuild && candidate == finalized_end && candidate_frames == finalized_frames) {
        if (!remuxed)
          return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim"), {}};
        if (duration <= 0ns || std::chrono::abs(duration - candidate) > 1667ns)
          return RecordingFailure{recording_error(ErrorCode::capture_failed,
              movie == path ? "mp4_verify" : "mp4_trim_duration"), {}};
        flush_audio_diagnostics(finalized_frames);
        auto published = file.publish(movie);
        if (!published) {
          auto retained = published.error();
          retained.verified_duration = duration;
          return retained;
        }
        return RecordingReceipt{mode, duration, std::move(published.value()), interruption};
      }
    }

    // A superseded result (even a failed copy) is never a source. Drain
    // AVFoundation temporaries before discarding it on the next iteration.
    if (movie != path) file.discard_trimmed(movie);
    movie = file.prepare_trimmed_path();
    @autoreleasepool {
      const auto tracks = audio ? audio->tracks() : std::span<const recording_media::Track>{};
      remuxed = remux_prefix(file_url(path), file_url(movie), core_media_time(candidate),
                             tracks, audio ? &pcm : nullptr, candidate_frames);
      duration = remuxed ? verify(file_url(movie), mode) : 0ns;
    }
    finalized_end = candidate;
    finalized_frames = candidate_frames;
    rebuild = false;
  }
}

void Capture::run() {
  @autoreleasepool {
    auto outcome = record();
    if (!std::holds_alternative<RecordingReceipt>(outcome)) {
      std::lock_guard lock(mutex);
      expire_startup(RecordingClock::now());
      if (auto stopped = stopped_without_frames()) outcome = std::move(*stopped);
    }
    flush_audio_diagnostics(pcm.frames());
    dispose_encoder(std::exchange(encoder, nullptr));
    for (auto item : pending) CFRelease(item.pixel);
    pending.clear();
    for (auto& result : encoded_samples) if (result.sample) CFRelease(result.sample);
    encoded_samples.clear();
    for (auto& lane : audio_inputs) lane.queue.clear();
    writer.close();
    pcm.close();
    file = {};
    post(std::move(outcome));
    // Release is queued after run() returns, on the same serial GUI channel.
    drain_protection();
    dispatch_group_wait(retired_inputs, DISPATCH_TIME_FOREVER);
  }
}

class MacRecordingPort final : public RecordingPort {
 public:
  MacRecordingPort(FileStorePort& files, WindowLookup windows)
      : files_(files), windows_(std::move(windows)),
        capabilities_(dispatch_queue_create("dev.hdrshot.recording.capability", DISPATCH_QUEUE_SERIAL)) {}

  RecordingPortCapabilities capabilities() const override {
    return {{true, true}, true, static_cast<bool>(windows_)};
  }

  bool request_audio_permission(RecordingAudioSource source, PermissionCompletion complete) override {
    if (source != RecordingAudioSource::microphone) return false;
    const auto complete_on_main = ^(RecordingAudioStatus status) {
      dispatch_async(dispatch_get_main_queue(), ^{ complete({source, status}); });
    };
    const auto status = microphone_authorization();
    if (status == RecordingAudioStatus::permission_required) {
      [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL) {
        complete_on_main(microphone_authorization());
      }];
    } else {
      complete_on_main(status);
    }
    return true;
  }

  bool set_paused(RecordingPauseCommand command) override {
    auto active = active_.lock();
    return active && active->set_paused(command);
  }

  void resolve(RecordingQuery query, ResolveCompletion complete) override {
    dispatch_async(capabilities_, ^{
      @autoreleasepool {
        auto result = resolve_mode(query);
        dispatch_async(dispatch_get_main_queue(), ^{ complete(query.id, result); });
      }
    });
  }

  void start(RecordingRequest request, EventHandler events) override {
    __block auto capture = std::make_shared<Capture>(std::move(request), std::move(events), files_, windows_);
    active_ = capture;
    // Install the cancellation route before dispatching any native work.
    dispatch_async(dispatch_get_main_queue(), ^{
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        capture->run();
        auto callback = capture->events;
        auto attempt = capture->request.attempt;
        capture.reset();
        dispatch_async(dispatch_get_main_queue(), ^{ callback(attempt, RecordingReleased{}); });
      });
    });
  }

  void stop_or_cancel(RecordingStop stop) override {
    if (auto active = active_.lock(); active && active->request.attempt == stop.attempt)
      active->stop(stop);
  }

 private:
  FileStorePort& files_;
  WindowLookup windows_;
  dispatch_queue_t capabilities_;
  std::weak_ptr<Capture> active_;
};

}  // namespace

struct MacRecordingWindowExclusions::State : std::enable_shared_from_this<State> {
  void prefetch() {
    // Requires mutex. Only one prefetch may be outstanding across selection changes.
    if (prefetching || !windows.selection || windows.prefetched_selection) return;
    prefetching = true;
    const auto identity = *windows.selection;
    const auto revision = selection_revision;
    const auto weak = weak_from_this();
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent* result, NSError*) {
          auto state = weak.lock();
          if (!state) return;
          SCWindow* candidate = owned_window(result, identity.number);
          dispatch_async(dispatch_get_main_queue(), ^{
            std::lock_guard lock(state->mutex);
            state->prefetching = false;
            if (state->selection_revision == revision) state->windows.prefetched_selection = candidate;
            else state->prefetch();
          });
        }];
  }

  std::mutex mutex;
  WindowSnapshot windows;
  std::vector<MacRecordingWindowIdentity> available;
  std::uint64_t selection_revision{};
  RecordingProtectionGeneration last_generation{};
  std::shared_ptr<MacRecordingWindowProtection> protection;
  bool prefetching{};
};

MacRecordingWindowProtection::MacRecordingWindowProtection(
    SessionId attempt, DisplayId display, RecordingProtectionGeneration generation,
    std::vector<MacRecordingWindowIdentity> windows)
    : attempt(attempt), display(display), generation(generation), windows_(std::move(windows)) {}

std::vector<MacRecordingWindowIdentity> MacRecordingWindowProtection::windows() const {
  std::lock_guard lock(mutex_);
  return windows_;
}

MacRecordingWindowExclusions::MacRecordingWindowExclusions() : state_(std::make_shared<State>()) {}

void MacRecordingWindowExclusions::set_selection_window(std::optional<MacRecordingWindowIdentity> identity) {
  std::lock_guard lock(state_->mutex);
  if (state_->windows.selection == identity) return;
  state_->windows.selection = identity;
  state_->windows.prefetched_selection = nil;
  ++state_->selection_revision;
  state_->prefetch();
}

void MacRecordingWindowExclusions::set_available_windows(
    std::span<const MacRecordingWindowIdentity> identities) {
  std::lock_guard lock(state_->mutex);
  auto& available = state_->available;
  available.clear();
  for (const auto& identity : identities) {
    if (!identity.number || !identity.native_instance || !identity.display.value) continue;
    const auto collision = std::ranges::any_of(identities, [&](const auto& other) {
      return (other.number == identity.number || other.native_instance == identity.native_instance) &&
          other != identity;
    });
    if (!collision && std::ranges::find(available, identity) == available.end()) available.push_back(identity);
  }
}

std::optional<RecordingProtectionGeneration> MacRecordingWindowExclusions::prepare(
    SessionId attempt, DisplayId display, std::span<const MacRecordingWindowIdentity> identities) {
  if (!attempt.value || !display.value) return std::nullopt;
  std::vector<MacRecordingWindowIdentity> unique;
  for (const auto& identity : identities) {
    if (identity.display != display || !identity.number || !identity.native_instance)
      return std::nullopt;
    const auto matching = std::ranges::find_if(unique, [&](const auto& candidate) {
      return identity.number == candidate.number || identity.native_instance == candidate.native_instance;
    });
    if (matching == unique.end()) unique.push_back(identity);
    else if (*matching != identity) return std::nullopt;
  }
  std::lock_guard lock(state_->mutex);
  if (state_->protection) return std::nullopt;
  const auto generation = ++state_->last_generation;
  state_->protection.reset(new MacRecordingWindowProtection(
      attempt, display, generation, std::move(unique)));
  return generation;
}

void MacRecordingWindowExclusions::update_windows(SessionId attempt, RecordingProtectionGeneration generation,
    std::span<const MacRecordingWindowIdentity> identities) {
  std::lock_guard lock(state_->mutex);
  const auto& protection = state_->protection;
  if (!protection || protection->attempt != attempt || protection->generation != generation) return;
  std::lock_guard windows_lock(protection->mutex_);
  auto& current = protection->windows_;
  current.clear();
  for (const auto& identity : identities) {
    if (identity.display != protection->display || !identity.number || !identity.native_instance) continue;
    const auto duplicate = std::ranges::any_of(current, [&](const auto& candidate) {
      return candidate.number == identity.number || candidate.native_instance == identity.native_instance;
    });
    if (!duplicate) current.push_back(identity);
  }
}

void MacRecordingWindowExclusions::drain(SessionId attempt, RecordingProtectionGeneration generation) {
  std::lock_guard lock(state_->mutex);
  const auto& protection = state_->protection;
  if (protection && protection->attempt == attempt && protection->generation == generation) {
    state_->protection.reset();
  }
}

std::shared_ptr<const MacRecordingWindowProtection> MacRecordingWindowExclusions::protection(
    SessionId attempt) const {
  std::lock_guard lock(state_->mutex);
  const auto& protection = state_->protection;
  return protection && protection->attempt == attempt ? protection : nullptr;
}

std::unique_ptr<RecordingPort> make_macos_recording_port(
    FileStorePort& files, const MacRecordingWindowExclusions* exclusions) {
  WindowLookup lookup;
  if (exclusions) {
    lookup = [state = exclusions->state_](SessionId attempt) {
      std::lock_guard lock(state->mutex);
      auto windows = state->windows;
      if (state->protection && state->protection->attempt == attempt) {
        windows.protection = state->protection;
        windows.current = state->protection->windows();
      } else if (!state->protection) {
        windows.current = state->available;
      }
      return windows;
    };
  }
  return std::make_unique<MacRecordingPort>(files, std::move(lookup));
}

}  // namespace hdrshot

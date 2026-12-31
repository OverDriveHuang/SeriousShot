#include "platform/macos/macos_recording_port.hpp"

#include "platform/macos/macos_cast_sender.hpp"
#include "platform/macos/macos_recording_audio.hpp"
#include "platform/macos/macos_recording_inputs.hpp"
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
constexpr size_t cast_in_flight = 3;
constexpr auto cast_flush_after = 40ms;
constexpr auto cast_low_rate_flush_after = 70ms;
constexpr auto cast_idle_after = 70ms;
constexpr size_t max_encoded_samples = 16;
constexpr size_t max_audio_packets = 96;
constexpr auto startup_snapshot_sequence = std::numeric_limits<std::uint64_t>::max();
constexpr auto source_lag = 750ms;
constexpr auto cast_source_lag = 180ms;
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
// Only compare local monotonic observations. The source clock may have
// been retimed for the encoder, and is not an elapsed-time measurement.
std::uint64_t cast_elapsed_us(RecordingClock::time_point start, RecordingClock::time_point end) noexcept {
  if (end <= start || start == RecordingClock::time_point{}) return 0;
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
}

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

bool valid_video_white(const RecordingFormat& format, const std::optional<RecordingCastSettings>& settings) {
  return valid_hdr_reference_white(format.hdr_reference_white) &&
         (!settings || settings->hdr_reference_white == format.hdr_reference_white);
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

OSStatus prepare_encoder(VTCompressionSessionRef encoder) {
  auto status = VTCompressionSessionPrepareToEncodeFrames(encoder);
  if (status) return status;
  CFTypeRef actual = nullptr;
  status = VTSessionCopyProperty(encoder, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                 nullptr, &actual);
  const bool hardware = actual && CFEqual(actual, kCFBooleanTrue);
  if (actual) CFRelease(actual);
  if (status) return status;
  return hardware ? 0 : static_cast<OSStatus>(kVTVideoEncoderNotAvailableNowErr);
}

OSStatus make_encoder(const ResolvedRecording& mode, VTCompressionOutputCallback callback,
                      void* context, VTCompressionSessionRef* encoder, bool casting = false) {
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
    if (casting && [key isEqualToString:(__bridge NSString*)kVTCompressionPropertyKey_Quality]) continue;
#if defined(__arm64__)
    // On Apple Silicon, forcing RealTime at session creation can throttle
    // hardware HEVC below the negotiated rate even with no sink pressure.
    if (casting && [key isEqualToString:(__bridge NSString*)kVTCompressionPropertyKey_RealTime]) continue;
#endif
    status = VTSessionSetProperty(*encoder, (__bridge CFStringRef)key, (__bridge CFTypeRef)properties[key]);
    if (status) return status;
  }
  if (casting) {
    status = VTSessionSetProperty(*encoder, kVTCompressionPropertyKey_AllowOpenGOP, kCFBooleanFalse);
    if (status) return status;
  }
  // On this hardware a rate first set after Prepare can read back exactly
  // yet remain ineffective. A real cast is prepared by configure_encoder()
  // after setting both rate properties. Capability queries still test VT.
  return casting && callback ? noErr : prepare_encoder(*encoder);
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
  if (!valid_video_white(query.format, query.cast_settings))
    return ResolveResult::failure(recording_error(ErrorCode::invalid_input, "current_format"));
  if (!CGPreflightScreenCaptureAccess()) {
    return ResolveResult::failure(recording_error(ErrorCode::permission_denied, "screen_capture"));
  }
  if (query.target == RecordingTarget::cast) {
    if (!query.cast_settings || !valid_cast_preference(query.cast_settings->preference) ||
        !valid_cast_frame_rate(query.cast_settings->frame_rate) ||
        query.format != cast_format(query.format.range, *query.cast_settings))
      return ResolveResult::failure(recording_error(ErrorCode::invalid_input, "current_format"));
  } else if (query.target != RecordingTarget::movie || query.cast_settings) {
    return ResolveResult::failure(recording_error(ErrorCode::invalid_input, "current_format"));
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
    const auto status = make_encoder(mode, nullptr, nullptr, &encoder, mode.target == RecordingTarget::cast);
    dispose_encoder(encoder);
    return status;
  };
  ResolvedRecording mode{query.selection, query.format, RecordingChroma::yuv420, {}, {},
                         query.target, query.cast_settings};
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

// ScreenCaptureKit can supply just an ICC profile on an RGhA frame. Cache
// the local reference profiles instead of running ColorSync on every frame.
bool canonical_p3(CVPixelBufferRef source) {
  if (CVBufferHasAttachment(source, kCVImageBufferYCbCrMatrixKey) ||
      CVBufferHasAttachment(source, kCVImageBufferGammaLevelKey)) return false;
  using Value = std::unique_ptr<const void, decltype(&CFRelease)>;
  const auto attachment = [source](CFStringRef key) {
    return Value(CVBufferCopyAttachment(source, key, nullptr), CFRelease);
  };
  const auto gamut = attachment(kCVImageBufferColorPrimariesKey);
  const auto curve = attachment(kCVImageBufferTransferFunctionKey);
  if ((gamut && !CFEqual(gamut.get(), kCVImageBufferColorPrimaries_P3_D65)) ||
      (curve && !CFEqual(curve.get(), kCVImageBufferTransferFunction_sRGB))) return false;
  const auto space = attachment(kCVImageBufferCGColorSpaceKey);
  const auto icc = attachment(kCVImageBufferICCProfileKey);
  if (!space && !icc) return gamut && curve;
  if ((space && CFGetTypeID(space.get()) != CGColorSpaceGetTypeID()) ||
      (icc && CFGetTypeID(icc.get()) != CFDataGetTypeID())) return false;

  struct Reference {
    explicit Reference(CFStringRef name) : color(CGColorSpaceCreateWithName(name), CGColorSpaceRelease),
        profile(color ? CGColorSpaceCopyICCData(color.get()) : nullptr, CFRelease) {}
    std::unique_ptr<CGColorSpace, decltype(&CGColorSpaceRelease)> color;
    Value profile;
  };
  static const Reference p3(kCGColorSpaceDisplayP3), extended(kCGColorSpaceExtendedDisplayP3);
  const auto matches = [](CFTypeRef value, CFTypeRef a, CFTypeRef b) {
    return (a && CFEqual(value, a)) || (b && CFEqual(value, b));
  };
  return (!space || matches(space.get(), p3.color.get(), extended.color.get())) &&
         (!icc || matches(icc.get(), p3.profile.get(), extended.profile.get()));
}

class MetalConverter {
 public:
  ~MetalConverter() {
    if (cache_) CFRelease(cache_);
    if (pool_) CFRelease(pool_);
  }

  bool open(const ResolvedRecording& mode, NSError** error) {
    if (!valid_video_white(mode.format, mode.cast_settings)) return false;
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
    if (!source || CVPixelBufferGetWidth(source) != static_cast<size_t>(area.width) ||
        CVPixelBufferGetHeight(source) != static_cast<size_t>(area.height)) return nullptr;

    const bool is_hdr = hdr(mode_);
    if (CVPixelBufferGetPixelFormatType(source) != kCVPixelFormatType_64RGBAHalf ||
        CVPixelBufferIsPlanar(source) || (is_hdr && !canonical_p3(source))) return nullptr;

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
    const std::array textures{
        view(source, MTLPixelFormatRGBA16Float, 0, MTLTextureUsageShaderRead),
        view(output, yformat, 0, MTLTextureUsageShaderWrite),
        view(output, uvformat, 1, MTLTextureUsageShaderWrite)};
    bool valid = std::ranges::all_of(textures, [](auto value) { return value && CVMetalTextureGetTexture(value); });
    if (valid) {
      auto command = [queue_ commandBuffer];
      auto encoder = [command computeCommandEncoder];
      [encoder setComputePipelineState:pipeline_];
      for (std::size_t i = 0; i < textures.size(); ++i)
        [encoder setTexture:CVMetalTextureGetTexture(textures[i]) atIndex:i];
      const unsigned step = mode_.chroma == RecordingChroma::yuv444 ? 1 : 2;
      [encoder setBytes:&step length:sizeof(step) atIndex:0];
      if (is_hdr) {
        const auto white = static_cast<float>(pq_diffuse_white_nits(mode_.format.hdr_reference_white));
        [encoder setBytes:&white length:sizeof(white) atIndex:1];
      }
      [encoder dispatchThreads:MTLSizeMake(static_cast<size_t>(area.width) / step, static_cast<size_t>(area.height) / step, 1)
          threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
      [encoder endEncoding];
      [command commit];
      [command waitUntilCompleted];
      valid = encoder && command.status == MTLCommandBufferStatusCompleted;
    }
    for (auto texture : textures) if (texture) CFRelease(texture);
    if (!valid) {
      CFRelease(output);
      return nullptr;
    }
    return output;
  }

 private:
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

struct CastSnapshot {
  std::uint64_t sequence{};
  SessionId attempt{};
  RecordingAudioScope scope{};
  RecordingProtectionGeneration protection{};
  CastVideoPlan plan{};
  CGDirectDisplayID display{};
  CGRect rect{};
  std::uintptr_t filter{};
  std::size_t width{}, height{};
  OSType format{};
  CMTime requested{kCMTimeInvalid};
  std::uint64_t primary{};  // A successful live enqueue supersedes this request.

  bool current(CMTime now) const {
    return mac_cast::host_stamp(now) && mac_cast::host_stamp(requested) &&
        CMTimeCompare(now, requested) >= 0 && CMTimeCompare(CMTimeSubtract(now, requested), CMTimeMake(1, 1)) < 0;
  }
};

struct CastSource {
  std::uint64_t generation{};
  RecordingProtectionGeneration protection{};
  bool operator==(const CastSource&) const = default;
};

// Keep exact PTS identities across plan generations within one Capture.
// These stamps can only veto duplicates, never raise a time floor or carry
// pixels or approval. Pin the last selected lead too: a slow encoder may
// outlive the bounded history of pre-conversion replacements.
struct CastLeadHistory {
  std::array<CMTime, 16> recent{};
  std::size_t next{};
  CMTime selected{kCMTimeInvalid};

  bool contains(CMTime pts) const {
    const auto matches = [pts](CMTime value) {
      return mac_cast::host_stamp(value) && !CMTimeCompare(value, pts);
    };
    return matches(selected) || std::ranges::any_of(recent, matches);
  }

  void remember(CMTime pts) {
    recent[next] = pts;
    next = (next + 1) % recent.size();
  }
};

// Per-primary-stream order, copied under the media mutex before coalescing.
// A future stamp can identify an immediate duplicate, but cannot raise a
// lower bound: the next trustworthy PTS may even predate that receipt.
// A screenshot has its own clock and never raises the live stream's floor.
struct CastOrder {
  CastSource context{};
  CMTime lower{kCMTimeZero};
  CMTime trusted{kCMTimeInvalid};
  std::optional<CMTime> displayed{};
  mac_cast::SampleTime previous{};

  std::optional<CastMetric> rejection(const mac_cast::SampleTime& sample) const {
    if ((previous.sequence && sample.sequence && sample.sequence <= previous.sequence) ||
        (mac_cast::host_stamp(previous.obtained) && CMTimeCompare(sample.obtained, previous.obtained) < 0) ||
        (mac_cast::host_stamp(previous.source) && !CMTimeCompare(sample.source, previous.source)) ||
        (mac_cast::host_stamp(trusted) && CMTimeCompare(sample.source, trusted) <= 0))
      return CastMetric::mac_reject_pending_pts;
    if (sample.displayed && displayed && CMTimeCompare(*sample.displayed, *displayed) < 0)
      return CastMetric::mac_reject_display_floor;
    if (CMTimeCompare(sample.effective(), lower) < 0 ||
        (sample.displayed && CMTimeCompare(*sample.displayed, lower) < 0))
      return CastMetric::mac_reject_no_bound;
    return {};
  }

  void remember(const mac_cast::SampleTime& sample) {
    previous = sample;
    if (!sample.ahead(sample.source)) trusted = sample.source;
    if (sample.displayed && !sample.ahead(*sample.displayed)) displayed = sample.displayed;
  }
};

// Retain the original evidence with the converted pixels, independently
// of their last encoded marker. Repetition never refreshes acquisition time.
struct CastImage {
  mac_cast::SampleTime sample;
  CGRect rect{};
  std::uintptr_t filter{}, stream{};
  CGDirectDisplayID display{};
  RecordingAudioScope scope{};
  bool uncounted_ahead{};
};

struct Pending {
  CVPixelBufferRef pixel;
  CMTime source;
  bool snapshot{};
  std::uint64_t sequence{};
  bool cast_refresh{};
  RecordingClock::time_point received{};
  CMTime obtained{mac_cast::host_time()};
  std::optional<CMTime> displayed{};
  std::optional<CastSnapshot> cast_snapshot{};
  std::optional<CastSource> cast_source{};
  std::uint64_t acquisition{};
  bool traced_ahead{};

  mac_cast::SampleTime sample() const { return {source, displayed, obtained, acquisition}; }
  bool primary() const { return !snapshot && !cast_snapshot && !cast_refresh; }
};

using CastSurface = std::shared_ptr<std::remove_pointer_t<CVPixelBufferRef>>;
using OwnedPixel = std::unique_ptr<std::remove_pointer_t<CVPixelBufferRef>, decltype(&CVPixelBufferRelease)>;

struct Submission {
  CMTime expected_pts;
  bool first;
  RecordingClock::time_point submitted{};
  CastVideoPlan plan{};
  std::uint64_t capture_revision{};
  RecordingProtectionGeneration protection{};
  bool recheck_display{};
  CastSurface image{};
  CMTime capture_lower{kCMTimeZero};
  bool require_idr{};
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
    std::optional<NativeAudioPacket> packet{};
    AudioIssue issue{};
    std::uint64_t generation{};
  };

  // Protected by Capture::mutex. A full queue has at most one extra loss
  // marker at the tail. Controls are independent of packet capacity.
  std::deque<Entry> queue;
  std::uint64_t sequence{};
  bool transferring{};
  std::uint64_t admitted{};

  // Media thread only. A pending block still owns its ingress slot.
  std::uint64_t generation{}, clock_generation{};
  RecordingClock::time_point opened{};
  RecordingAudioClock clock;
  std::optional<recording_media::PcmBlock> pending;
  std::optional<MediaTime> last_end;
  MediaTime cast_period{};
  RecordingClock::time_point pending_at{}, received{}, last_level{}, last_event{};
  std::uint64_t rejected{};
  bool faulted{};
  bool had_fault{};
};

struct SourceChange {
  Source source;
  std::uint64_t generation;
  bool enabled;
  RecordingClock::time_point at;
  RecordingSourceError problem;
  std::optional<RecordingSourceFact> source_fact{};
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
    if (update.attempt != request.attempt || publishing) return;
    const bool timeout = update.reason == RecordingStopReason::startup_timeout;
    if (timeout && first_accepted && (!request.cast || first_sync) && *first_accepted < update.at) return;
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

  void enqueue(CVPixelBufferRef pixel, CMTime source, std::uint64_t snapshot_sequence = 0,
               CMTime obtained = mac_cast::host_time(), std::optional<CMTime> displayed = {},
               std::optional<CastSnapshot> snapshot = {}, std::optional<CastSource> source_proof = {},
               const Pending* retry = nullptr) {
    const mac_cast::SampleTime sample{source, displayed, obtained};
    const bool shot = snapshot_sequence || snapshot;
    const bool ahead = trace && !retry && sample.observe(*trace, shot);
    const auto reject = [&](CastMetric reason) {
      if (!trace) return;
      if (retry) trace->batch({{CastMetric::stale}, {CastMetric::mac_stale_retry}});
      else trace->batch({{CastMetric::capture_reject}, {reason}, {CastMetric::mac_shot_reject, shot}});
    };
    if (!CMTIME_IS_NUMERIC(source)) return reject(CastMetric::mac_reject_pts_nonnumeric);
    std::lock_guard lock(mutex);
    if (boundary) return reject(CastMetric::mac_reject_boundary);
    if (request.scope_gate && !request.scope_gate->open()) return reject(CastMetric::mac_reject_scope);
    if (request.cast) {
      if (const auto reason = mac_cast::capture_rejection(source, displayed, obtained,
              snapshot ? snapshot->requested : kCMTimeZero, mac_cast::host_time())) return reject(*reason);
      // The startup audio timeline needs an in-range PTS. A prior display
      // event alone does not invalidate a current preflight picture. Keep a
      // usable queued input, or wake the worker for a protected screenshot.
      if (!first_accepted && audio && CMTimeCompare(sample.effective(), host_pts) < 0) {
        if (pending.empty()) {
          startup_clock_rejected = true;
          condition.notify_one();
        }
        return reject(CastMetric::mac_reject_source_before_lower);
      }
      // Do not let a late startup screenshot displace the final live frame.
      if (snapshot_sequence) {
        if (first_accepted) return reject(CastMetric::mac_reject_startup_accepted);
        if (!pending.empty()) return reject(CastMetric::mac_reject_startup_pending);
      }
      if (snapshot) {
        if (!pending.empty()) return reject(CastMetric::mac_reject_snapshot_pending);
        if (!snapshot->current(obtained)) return reject(CastMetric::mac_reject_snapshot_expired);
      }
      const auto plan = request.cast->video_plan();
      const CastSource current{plan.generation, protection_generation().value_or(0)};
      if (!source_proof) source_proof = current;
      if (retry && *source_proof != current) return reject(CastMetric::mac_reject_no_bound);
      if (snapshot && (snapshot->primary != primary_sequence || !snapshot_plan(*snapshot, plan)))
        return reject(CastMetric::mac_reject_snapshot_expired);
      if (!shot) {
        if ((!retry && primary_leads.contains(source)) ||
            (retry && retry->acquisition && !pending.empty() && pending.back().acquisition > retry->acquisition))
          return reject(CastMetric::mac_reject_pending_pts);
        if (cast_replacement.context != *source_proof) cast_replacement = {.context=*source_proof};
        // The callback owns this order, including frames coalesced before
        // the worker ever saw them. A retry is not a new acquisition.
        if (!retry || !pending.empty()) {
          if (const auto reason = cast_replacement.rejection(sample)) return reject(*reason);
          cast_replacement.remember(sample);
          if (!retry && sample.ahead(source)) primary_leads.remember(source);
        }
      }
    }
    const bool replace = pending.size() >= (request.cast ? 1u : 3u);
    if (replace) {
      CFRelease(pending.front().pixel);
      pending.pop_front();
    }
    CFRetain(pixel);
    pending.push_back({pixel, source, snapshot_sequence != 0, snapshot_sequence});
    if (request.cast) {
      auto& item = pending.back();
      item.received = retry ? retry->received : RecordingClock::now();
      item.obtained = obtained;
      item.displayed = displayed;
      item.cast_snapshot = snapshot;
      item.cast_source = source_proof;
      item.acquisition = retry ? retry->acquisition : ++acquisition;
      item.traced_ahead = retry ? retry->traced_ahead : ahead;
      if (!shot) primary_sequence = item.acquisition;
      if (trace) trace->batch({{retry ? CastMetric::deferred : CastMetric::capture_queue},
          {CastMetric::replaced, replace}, {CastMetric::mac_replace_pending, replace},
          {CastMetric::source_ahead_queue, ahead}, {CastMetric::snapshot, !retry && shot},
          {CastMetric::mac_hold_pace, retry != nullptr}});
    }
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
    close_cast();
    return true;
  }

  // Requires mutex. The sink itself also fences any in-flight video copy
  // so a concurrent close cannot leave an accepted packet after cutoff.
  void close_cast() {
    if (request.cast && !std::exchange(cast_closed, true)) request.cast->close();
  }

  // The worker enforces the same absolute startup deadline as the UI.
  // Requires mutex. A prior user or system stop still owns the cutoff.
  void expire_startup(RecordingClock::time_point now) {
    const auto deadline = request.first_frame_deadline;
    if (deadline && now >= *deadline && (!first_accepted || (request.cast && !first_sync)) &&
        (!boundary || *deadline < boundary->at))
      remember_stop({request.attempt, RecordingStopReason::startup_timeout, *deadline});
  }

  // Requires mutex. Queue admission closes at stop; submission can continue
  // for pre-cutoff frames once the encoder has already accepted a first frame.
  bool before_cutoff(CMTime source) const {
    return !boundary || (first_accepted && *first_accepted < boundary->at &&
        CMTimeCompare(source, source_time(boundary->at)) < 0);
  }

  bool set_paused(RecordingPauseCommand command) {
    std::lock_guard lock(mutex);
    if (request.cast || command.attempt != request.attempt || boundary || !first_accepted) return false;
    if (command.sequence <= last_pause_sequence) return true;
    last_pause_sequence = command.sequence;
    pause_commands.push_back(command);
    condition.notify_one();
    return true;
  }

  std::optional<MediaTime> cutoff() const {
    if (!boundary) return std::nullopt;
    auto at = boundary->at;
    if (request.scope_gate) at = std::min(at, request.scope_gate->cutoff().value_or(at));
    if (confirmed_pause) at = std::min(at, confirmed_pause->at);
    return media_time(source_time(at));
  }

  RecordingClock::time_point steady_time(MediaTime time) const {
    return host_snapshot + (time - media_time(host_pts).value_or(time));
  }

  AudioInput& input(Source source) { return audio_inputs[static_cast<std::size_t>(source)]; }

  // Input controller -> capture mutex is the only lock order. Device calls,
  // sample conversion, the writer, and waiting for teardown all run outside.
  bool bind_inputs(std::shared_ptr<mac_inputs::Inputs> controller) {
    inputs = std::move(controller);
    const auto weak = weak_from_this();
    return inputs->bind(request, {
        [weak](Source source, std::uint64_t generation, bool active,
               RecordingClock::time_point at, RecordingSourceError error,
               std::optional<RecordingSourceFact> fact) {
          if (auto capture = weak.lock()) capture->change_audio(source, generation, active, at, error, fact);
        },
        [weak](Source source, std::uint64_t generation, std::optional<NativeAudioPacket> packet,
               AudioIssue issue) {
          if (auto capture = weak.lock()) {
            AudioInput::Entry entry;
            entry.packet = std::move(packet);
            entry.issue = issue;
            entry.generation = generation;
            capture->stage_audio(source, std::move(entry));
          }
        },
        [weak](RecordingClock::time_point at) {
          if (auto capture = weak.lock()) {
            capture->stop({capture->request.attempt, RecordingStopReason::interrupted, at});
            capture->post(RecordingInterrupted{{}, at});
          }
        }});
  }

  void change_audio(Source source, std::uint64_t generation, bool enabled, RecordingClock::time_point at,
                    RecordingSourceError problem = RecordingSourceError::none,
                    std::optional<RecordingSourceFact> fact = {}) {
    std::lock_guard lock(mutex);
    auto& lane = input(source);
    if (!generation || !audio_ingress || boundary || (request.scope_gate && !request.scope_gate->open()) ||
        (enabled ? lane.admitted != 0 : lane.admitted != generation)) return;
    // Capture the admission time under the same mutex used to take a finite
    // snapshot. A control arriving after a snapshot never predates its watermark.
    if (inputs) at = std::max(at, RecordingClock::now());
    lane.admitted = enabled ? generation : 0;
    changes.push_back({source, generation, enabled, at, problem, fact});
    if (!enabled && request.cast && !cast_closed) {
      revoked_through = mix_revision;
      if (!request.cast->revoke_audio(revoked_through)) {
        fail_locked(recording_error(ErrorCode::capture_failed, "recording_audio_continuity"), at);
      }
    }
    condition.notify_one();
  }

  void stage_audio(Source source, AudioInput::Entry entry) {
    std::lock_guard lock(mutex);
    auto& lane = input(source);
    if (!audio_ingress || !lane.admitted || entry.generation != lane.admitted) return;
    if (request.scope_gate && !request.scope_gate->open() &&
        (request.cast || request.scope_gate->interrupted() || !request.scope_gate->cutoff())) return;
    if (boundary && request.cast) return;
    entry.sequence = ++lane.sequence;
    const auto occupied = lane.queue.size() + lane.transferring;
    if (occupied >= max_audio_packets) {
      if (occupied > max_audio_packets) {
        ++lane.queue.back().count;
        return;
      }
      AudioInput::Entry rejected{entry.at, entry.sequence};
      rejected.generation = entry.generation;
      rejected.issue = entry.packet
          ? AudioIssue{.reason = "ingress_full", .observed = occupied, .limit = max_audio_packets}
          : entry.issue;
      lane.queue.push_back(std::move(rejected));
    } else {
      lane.queue.push_back(std::move(entry));
    }
    condition.notify_one();
  }

  void install_change(const SourceChange& change) {
    auto& lane = input(change.source);
    const auto at = media_time(source_time(change.at));
    if (!at || !(change.enabled ?
        audio->activate(request.attempt.value, change.source, change.generation, *at) :
        audio->close(request.attempt.value, change.source, change.generation, *at))) {
      failed(recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity"));
      return;
    }
    lane.generation = change.enabled ? change.generation : 0;
    lane.faulted = change.problem != RecordingSourceError::none;
    if (change.enabled) {
      lane.opened = lane.received = change.at;
      lane.cast_period = {};
      if (inputs) inputs->level(change.source, change.generation, change.at, 0);
    } else if (lane.faulted) {
      const bool mic = change.source == Source::microphone;
      const char* reason = !mic ? "system_audio_input" :
          change.problem == RecordingSourceError::permission_denied ? "microphone_permission_denied" :
          "microphone_input";
      // Media time is clamped to this worker's admission watermark. Logging
      // uses the original observation, including across a diagnostics toggle.
      const auto observed = change.source_fact ? change.source_fact->at : change.at;
      if (sync_audio_logging(observed)) {
        lane.last_event = change.at;
        audio_detail({.kind = DiagnosticKind::fault, .source = public_audio_source(change.source),
            .reason = reason, .at = observed, .source_generation = change.generation,
            .source_fact = change.source_fact}, !lane.had_fault);
        lane.had_fault = true;
      }
    }
    if (request.cast) {
      pending_mix = *at;
      announce_mix();
    }
  }

  static std::int64_t audio_stamp(recording_media::FrameIndex frame) {
    return static_cast<std::int64_t>((frame / recording_audio_rate) * 1000000 +
                                     (frame % recording_audio_rate) * 1000000 / recording_audio_rate);
  }

  void announce_mix() {
    if (!pending_mix || !first_sync || !timeline.origin()) return;
    const auto elapsed = timeline.elapsed(*pending_mix);
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed);
    const auto frame = static_cast<std::uint64_t>(seconds.count()) * recording_audio_rate +
        (static_cast<std::uint64_t>((elapsed - seconds).count()) * recording_audio_rate + 999999999) / 1000000000;
    std::lock_guard lock(mutex);
    if (boundary || cast_closed || (request.scope_gate && !request.scope_gate->open())) return;
    const std::array sources{input(Source::system).generation, input(Source::microphone).generation};
    bool continuous = false;
    for (auto source : audio_sources) {
      const auto index = static_cast<unsigned>(source);
      const auto& lane = input(source);
      if (!sources[index]) continue;
      if (sources[index] != lane.admitted) return;  // Superseded changes cannot move the baseline.
      if (!lane.faulted && sources[index] == mix_sources[index]) continuous = true;
    }
    const auto mask = static_cast<std::uint8_t>((sources[0] ? 1 : 0) | (sources[1] ? 2 : 0));
    // An adjacent audible state lets the player finish its scheduled tail.
    // A skipped revision marks replacement without inventing a silent packet.
    const auto step = mask && (mix_sources[0] || mix_sources[1]) && !continuous ? 2u : 1u;
    constexpr auto max_revision = (std::uint64_t{1} << 53) - 1;
    if (mix_revision > max_revision - step) {
      fail_locked(recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity"), RecordingClock::now());
      return;
    }
    mix_sources = sources;
    mix_start = audio_stamp(frame);
    mix_revision += step;
    request.cast->audio_state(mix_revision, mix_start, mask);
    pending_mix.reset();
  }

  void send_mix(const recording_media::Batch& batch) {
    if (!batch.active_mask) return;
    const auto pts = audio_stamp(batch.first_frame);
    const auto floor = recording_media::cast_capture_floor_us(timeline, batch);
    if (!floor || *floor < 0 || *floor > pts) return;
    const auto plan = request.cast->video_plan();
    const auto revision = mix_revision;
    const auto allowed = [&] {
      if (boundary || cast_closed || !revision || revision <= revoked_through ||
          (request.scope_gate && !request.scope_gate->open()) ||
          plan.suspended || plan.probe || plan.generation != sync_generation ||
          pts < sync_start || pts < mix_start || batch.source_generation != mix_sources) return false;
      bool available = false;
      for (auto source : audio_sources) {
        const auto& lane = input(source);
        if (lane.admitted != batch.source_generation[static_cast<unsigned>(source)]) return false;
        available |= lane.admitted != 0 && !lane.faulted;
      }
      // Do not turn two timed-out sources into a stream of invented silence.
      // Real all-zero samples from an active source are valid media.
      return available;
    };
    {
      std::lock_guard lock(mutex);
      if (!allowed()) return;
    }
    std::array<std::int16_t, 2 * 480> stereo;
    const auto& mix = batch.interleaved.front();
    if (mix.size() != 2 * batch.frame_count || mix.size() > stereo.size()) return;
    std::ranges::transform(mix, stereo.begin(), [](float sample) {
      return static_cast<std::int16_t>(std::clamp(
          std::lround(std::clamp(sample, -1.f, 1.f) * 32768.f), -32768L, 32767L));
    });
    std::lock_guard lock(mutex);
    if (allowed() && revision == mix_revision && request.cast->video_plan().generation == plan.generation)
      request.cast->audio(plan.generation, revision, pts, *floor, std::span{stereo}.first(mix.size()));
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
    if (!lane.generation || (lane.clock_generation && lane.generation != lane.clock_generation)) return;
    const bool logging = sync_audio_logging(at);
    if (logging) lane.rejected += lost;
    const std::string_view reason{issue.reason};
    const auto state = SourceState::interrupted;
    if (lane.faulted && state == SourceState::interrupted && (!logging || lane.had_fault)) return;
    lane.faulted = true;
    // A timed-out input no longer has a contiguous device clock. Its next
    // complete live packet must not be discarded as a clock step.
    if (request.cast && reason == "source_timeout") lane.clock = {};
    lane.last_event = at;
    audio->set_state(request.attempt.value, source, state, lane.generation);
    audio_detail({.kind = DiagnosticKind::fault, .source = public_audio_source(source),
        .reason = issue.reason, .at = at, .observed = issue.observed, .expected = issue.expected,
        .limit = issue.limit, .native_code = issue.native_code, .count = lost,
        .source_generation = lane.generation}, !lane.had_fault);
    if (logging) lane.had_fault = true;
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

  bool stop_for_audio_failure(RecordingInterruption event) {
    if (std::exchange(audio_stalled, true)) return false;
    const auto observed = media_time(source_time(RecordingClock::now())).value_or(0ns);
    interrupt_at(std::move(event), observed);
    return false;
  }

  bool audio_failure() {
    auto problem = pcm.failure();
    return stop_for_audio_failure(problem.value_or(RecordingInterruption{{},
        recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity")}));
  }

  void accept_audio(Source source, AudioInput::Entry entry, std::optional<MediaTime> stop) {
    auto& lane = input(source);
    if (entry.generation != lane.clock_generation) {
      lane.clock = {};
      lane.last_end.reset();
      lane.clock_generation = entry.generation;
    }
    const auto received = media_time(source_time(entry.at));
    const auto now = received.value_or(0ns);
    const auto anchor = lane.clock.last_anchor();
    // At most one anchor on the far side of the cut can prove a leading
    // packet. No later samples may occupy the shared PCM queue.
    if (stop && anchor && *anchor >= *stop) return;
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
    if (lane.last_end && (request.cast ? (!anchor && start < *lane.last_end) : start <= *lane.last_end))
      return reject({"clock_regression", (start - *lane.last_end).count()});
    if (entry.packet->channels != (source == Source::system ? 2U : 1U)) return reject({"packet_format"});

    using Delivery = RecordingAudioClock::Delivery;
    auto update = lane.clock.observe(std::move(*entry.packet), request.cast ? Delivery::live : Delivery::recording,
                                     received);
    if (update.discontinuity) {
      // observe retains a trustworthy new anchor on a forward clock step.
      mark_source_fault(source, update.issue, entry.at, 1);
    } else if (update.block) {
      lane.pending = std::move(*update.block);
      lane.pending->generation = entry.generation;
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
                                 std::move(*lane.pending), &has_native_sample, true);
      if (result == PushResult::full) {
        if (!timeline.origin()) {
          mark_source_fault(source, {"ingress_full"}, lane.pending_at, 1);
        } else {
          return false;
        }
      } else if (result == PushResult::accepted) {
        has_native_sample &= lane.clock_generation == lane.generation;
        if (has_native_sample) lane.received = lane.pending_at;
        lane.last_end = interval.end;
        if (request.cast && has_native_sample) lane.cast_period = interval.end - interval.begin;
        if (lane.faulted && has_native_sample) {
          // The first recovered packet gives an upper bound on the hole.
          // Settle only that lane up to its first real sample, otherwise
          // returning to the normal deadline stalls the other lane again.
          if (request.cast)
            audio->advance_gaps(request.attempt.value, source, timeline, interval.begin,
                                interval.begin, GapReason::expired);
          lane.faulted = false;
          sync_audio_logging(lane.received);
          lane.last_event = lane.received;
          audio->set_state(request.attempt.value, source, SourceState::available, lane.generation);
          audio->refresh_levels(timeline);
          audio_detail({.kind = DiagnosticKind::recovered, .source = public_audio_source(source),
                        .reason = "source_resumed", .at = lane.received,
                        .source_generation = lane.generation});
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
    if (!audio || audio_stalled) return;
    std::deque<SourceChange> pending_changes;
    std::array<std::size_t, 2> remaining{};
    {
      std::lock_guard lock(mutex);
      pending_changes.swap(changes);
      for (std::size_t i = 0; i < remaining.size(); ++i)
        remaining[i] = audio_inputs[i].queue.size() + audio_inputs[i].transferring;
    }
    for (const auto& change : pending_changes) install_change(change);
    announce_mix();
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
    // No more anchors can be admitted for a closed generation. Retire its
    // retained native packet after the final pre-close FIFO prefix, including
    // when the new generation never delivers its first packet.
    for (auto& lane : audio_inputs) {
      if (lane.pending || !lane.clock_generation || lane.clock_generation == lane.generation) continue;
      lane.clock = {};
      lane.clock_generation = 0;
      // last_end records the proved prefix, independent of the retired tap.
      // The next native generation resets it before observing its first packet.
    }
  }

  // Requires mutex. Wake immediately for arrivals after the snapshot.
  bool audio_backlog() const {
    return !changes.empty() || std::ranges::any_of(audio_inputs, [](const auto& lane) {
      return !lane.queue.empty() && !lane.transferring;
    });
  }

  void advance_audio(MediaTime through, MediaTime expired, GapReason reason) {
    for (auto source : audio_sources) {
      auto& lane = input(source);
      // A received packet blocked on PCM capacity is not missing, even when
      // the writer took longer than the normal late-arrival allowance.
      // Once a live source has failed, do not hold the healthy lane for
      // the normal 180 ms on every tick. Keep room for one complete native
      // packet plus a heartbeat, even on a 128 ms microphone callback.
      auto deadline = expired;
      if (request.cast && lane.faulted && reason == GapReason::expired && expired != MediaTime::min())
        deadline = std::max(expired, through - std::max(MediaTime{60ms}, lane.cast_period + heartbeat));
      const auto limit = lane.pending ? std::min(deadline, lane.pending->source_time.begin) : deadline;
      const bool gap = audio->advance_gaps(request.attempt.value, source, timeline, through, limit, reason);
      // A delayed settlement of a historical gap must not undo recovery.
      if (gap && lane.generation && !lane.faulted &&
          (lane.clock_generation != lane.generation || !lane.last_end || *lane.last_end <= limit) &&
          media_time(source_time(lane.opened)).value_or(limit) < limit) {
        const auto at = RecordingClock::now();
        const auto wait = std::chrono::duration_cast<MediaTime>(at - lane.received);
        const char* cause = reason == GapReason::capacity ? "gap_capacity" :
                            reason == GapReason::final ? "gap_final" : "source_timeout";
        mark_source_fault(source, {.reason = cause, .observed = wait.count(),
                          .limit = MediaTime{request.cast ? cast_source_lag : source_lag}.count()}, at);
      }
    }
  }

  MediaTime audio_through(MediaTime now, std::optional<MediaTime> stop) {
    if (request.cast) return now;
    auto through = stop ? std::min(*stop, now) : now - resume_snapshot_delay;
    if (resume_command) through = std::min(through, *media_time(source_time(resume_command->at)));
    if (stop && !resume_frame && !resume_command) timeline.stop(*stop);
    return through;
  }

  bool service_audio(MediaTime through, MediaTime now, bool finishing = false, bool waiting_for_tail = false) {
    // Do not expire pending ingress on shutdown. Only when an actual
    // capacity limit is hit may an older hole need to be settled first.
    const auto expired = finishing || waiting_for_tail || timeline.cutoff() ? MediaTime::min() :
        std::min(through, now - (request.cast ? cast_source_lag : source_lag));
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

  void report_levels(RecordingClock::time_point now, std::optional<Source> changed = {}) {
    if (!audio || !timeline.recording() || (!changed && now < next_level)) return;
    {
      std::lock_guard lock(mutex);
      if (boundary) return;
    }
    if (!changed) next_level = now + 100ms;
    for (auto source : audio_sources) {
      if (changed && *changed != source) continue;
      auto& lane = input(source);
      if (!lane.generation) continue;
      const auto level = audio->take_level(source);
      lane.last_level = std::max(now, lane.last_level + RecordingClock::duration{1});
      if (inputs) inputs->level(source, lane.generation, lane.last_level,
          level.state == SourceState::available ? std::clamp(level.peak, 0.f, 1.f) : 0.f);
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
    if (!audio || (!request.cast && !writer.tail) || !timeline.origin()) return true;
    if (audio_stalled) return false;
    for (unsigned n = 0; finishing || n < (request.cast ? 16u : 3u); ++n) {
      if (!request.cast && pcm.failure()) return audio_failure();
      const auto advanced = audio->advance_silent_through(timeline, through);
      if (!request.cast) {
        if (!pcm.advance_silence(advanced)) return audio_failure();
        if (!pcm.writable()) {
          if (pcm.failure()) return audio_failure();
          if (!finishing) return true;
          std::this_thread::sleep_for(2ms);
          continue;
        }
      }
      auto batch = audio->pull(timeline, through, request.cast ? 480 : 1024);
      if (!batch) {
        if (auto missing = audio->missing_sample()) {
          post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .source = public_audio_source(missing->source),
                                   .reason = "recording_audio_continuity"});
          return stop_for_audio_failure({public_audio_source(missing->source),
              recording_error(ErrorCode::capture_failed, "recording_audio_continuity")});
        }
        return true;
      }
      if (request.cast) {
        send_mix(*batch);
        cast_audio_end = batch->first_frame + batch->frame_count;
      } else {
        const auto end = batch->source_sample_end;
        // append moves only the sample arrays. Record gap metadata for the
        // submitted range and clip it to the verified prefix during finalization.
        if (!pcm.append(std::move(*batch))) return audio_failure();
        audio_committed = end;
      }
      note_gaps(*batch);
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
        if (audio) audio->refresh_levels(timeline);
        post(RecordingPauseApplied{command.sequence, true, steady_time(cut), timeline.elapsed(cut), {}});
      } else {
        post(RecordingPauseRejected{command.sequence, recording_error(ErrorCode::capture_failed,
            "recording_resume_frame")});
      }
    }
  }

  bool configure_cast() {
    const auto& mode = request.resolved;
    const auto rect = mode.selection.local_pixels;
    const auto& settings = mode.cast_settings;
    if (!request.cast || mode.target != RecordingTarget::cast || !settings ||
        !valid_video_white(mode.format, settings) ||
        mode.chroma != RecordingChroma::yuv420 || mode.format != cast_format(mode.format.range, *settings) ||
        !request.cast->configure_video(rect.width, rect.height, settings->preference, settings->frame_rate))
      return false;
    encoder_plan = request.cast->video_plan();
    return encoder_plan.revision && encoder_plan.generation && encoder_plan.request_idr &&
        !encoder_plan.suspended && !encoder_plan.probe && encoder_plan.target_bps &&
        encoder_plan.peak_bps >= encoder_plan.target_bps &&
        encoder_plan.fps == static_cast<int>(settings->frame_rate);
  }

  OSStatus configure_encoder() {
    if (!admission.observe(encoder_plan)) return kVTParameterErr;
    if (encoder_plan.moonlight) {
      std::lock_guard lock(mutex);
      const CastSource context{encoder_plan.generation, protection_generation().value_or(0)};
      if (cast_replacement.context != context) cast_replacement = {.context=context};
      cast_replacement.lower = admission.source_lower;
    }
    if (encoder_prepared && encoder_rates.matches(encoder_plan)) return noErr;
    auto status = encoder_rates.set(encoder, encoder_plan);
    if (!status && !encoder_prepared) {
      status = prepare_encoder(encoder);
      encoder_prepared = !status;
    }
    const auto checked = encoder_rates.read(encoder, encoder_plan);
    return status ? status : checked;
  }

  // Only the capture worker changes plans or touches VT. The sink can replace
  // a plan while we drain, build, convert or wait for an asynchronous output.
  bool cast_current(const CastVideoPlan& plan, bool exact = true) {
    std::lock_guard lock(mutex);
    if (boundary || cast_closed || (request.scope_gate && !request.scope_gate->open())) return false;
    const auto current = request.cast->video_plan();
    return plan.generation == current.generation && plan.probe == current.probe &&
        plan.suspended == current.suspended && plan.moonlight == current.moonlight &&
        (!exact || plan.revision == current.revision);
  }

  void cast_status(const CastVideoPlan& plan, CastVideoStatus status) {
    if (!cast_current(plan)) return;
    if (status != CastVideoStatus::dropped) {
      sync_generation = 0;
      next_cast_idr = {};
      if (plan.moonlight) cast_needs_sync = true;
      if (status != CastVideoStatus::suspended) failed_plan = plan.revision;
    }
    const auto actual = status == CastVideoStatus::suspended ? mac_cast::Rates{} : encoder_rates;
    request.cast->video_applied({plan.revision, plan.generation, actual.target, actual.peak,
                                 actual.fps, -1, status});
  }

  // Measure only explicit VT drains. Sleeping for a cadence slot or waiting
  // for SCK on the worker condition is not time spent in VideoToolbox.
  OSStatus complete_frames(CMTime through) {
    if (!trace || !trace->active()) return VTCompressionSessionCompleteFrames(encoder, through);
    const auto begin = RecordingClock::now();
    const auto status = VTCompressionSessionCompleteFrames(encoder, through);
    const auto us = cast_elapsed_us(begin, RecordingClock::now());
    trace->batch({{CastMetric::vt_wait}, {CastMetric::vt_wait_us, us},
        {CastMetric::vt_wait_max_us, us, CastOp::peak}, {CastMetric::encoder_error, status != noErr}});
    return status;
  }

  void retire_encoder() {
    // Invalidate before allocating its successor, even on a failed drain.
    // The token counter is per capture, never reset or reused by a new VT.
    if (encoder) {
      const auto status = complete_frames(kCMTimeInvalid);
      dispose_encoder(std::exchange(encoder, nullptr));
      if (status)
        post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "hevc_drain", .native_code = status});
    }
    encoder_rates = {};
    encoder_prepared = false;
    std::deque<Encoded> discarded;
    {
      std::lock_guard lock(mutex);
      if (trace && (!in_flight.empty() || !encoded_samples.empty()))
        trace->batch({{CastMetric::encoder_drop, in_flight.size()}, {CastMetric::output_reject, encoded_samples.size()}});
      in_flight.clear();
      discarded.swap(encoded_samples);
    }
    for (auto& item : discarded) if (item.sample) CFRelease(item.sample);
  }

  // Requires mutex. A callback moves atomically from VT to the delivery
  // queue. Only the sink can turn its frozen boundary into an accepted one.
  template <typename Visit>
  void for_unresolved(const CastVideoPlan& plan, RecordingProtectionGeneration protection, Visit visit) const {
    if (!plan.moonlight || plan.suspended || plan.generation != admission.generation ||
        !admission.waiting() || !protected_cast(protection)) return;
    const auto consider = [&](const Submission& prior) {
      if (prior.plan.generation == plan.generation && prior.plan.revision > failed_plan &&
          prior.protection == protection && prior.capture_revision > admission.accepted &&
          prior.capture_revision <= admission.revision) visit(prior);
    };
    for (const auto& entry : in_flight) consider(entry.second);
    for (const auto& entry : encoded_samples) consider(entry.submission);
  }

  void select_cast_surface() {
    std::lock_guard lock(mutex);
    select_cast_surface_locked();
  }

  void select_cast_surface_locked() {
    if ((accepted_surface && !protected_cast(accepted_protection)) ||
        (last_surface && !protected_cast(surface_protection))) {
      accepted_surface.reset();
      last_surface.reset();
      admission.clear_accepted();
      surface_revision = surface_generation = 0;
      return;
    }
    // The latest protected Moonlight input remains the still even if its
    // AU was declined. Restoring an older accepted surface loses that change.
    if (encoder_plan.moonlight || !accepted_surface || !admission.waiting() ||
        surface_revision == admission.revision ||
        (surface_revision == admission.accepted && last_surface.get() == accepted_surface.get())) return;
    last_surface.reset(CVPixelBufferRetain(accepted_surface.get()));
    surface_generation = admission.generation;
    surface_revision = admission.accepted;
    surface_protection = accepted_protection;
  }

  bool prepare_cast(const CastVideoPlan& plan, bool* superseded = nullptr) {
    // Only a plan race can justify trying a popped frame again. In particular,
    // a failed VT setter/readback must not masquerade as a newer plan.
    const auto current = [&] {
      const bool valid = cast_current(plan);
      if (superseded) *superseded = !valid;
      return valid;
    };
    if (!plan.revision || !plan.generation || plan.revision < encoder_plan.revision ||
        plan.generation < encoder_plan.generation ||
        (plan.moonlight && failed_plan == plan.revision) || !current()) return false;
    if (plan.revision == encoder_plan.revision) {
      select_cast_surface();
      encoder_plan.request_idr = plan.request_idr;
      return encoder && plan == encoder_plan && failed_plan != plan.revision &&
          (!plan.suspended || plan.probe) && admission.observe(plan);
    }
    const bool switched = encoder_plan.generation != plan.generation;
    encoder_plan = plan;  // At most one rebuild or failure per revision.
    if (switched) {
      sync_generation = 0;
      next_cast_idr = {};
      accepted_surface.reset();
      submitted_order = {};
      last_submitted = kCMTimeInvalid;
      surface_image = {};
      cast_cadence = {};
      if (plan.moonlight) {
        cast_needs_sync = true;
        // A paused surface may be used by the existing local-only VT probe.
        // Neither it nor its marker may pass to another media generation.
        surface_revision = surface_generation = 0;
      }
      if (!plan.suspended) {
        last_surface.reset();
        surface_revision = surface_generation = 0;
      }
    }
    if (plan.admission_revision != admission.revision) next_cast_snapshot = RecordingClock::now() + resume_snapshot_delay;
    // No SCK replacement can split observing a source boundary from publishing it.
    bool observed;
    {
      std::lock_guard lock(mutex);
      observed = admission.observe(plan) && !(switched && !plan.suspended && !plan.admission_revision);
      if (observed) {
        select_cast_surface_locked();
        const CastSource context{plan.generation, protection_generation().value_or(0)};
        if (cast_replacement.context != context) cast_replacement = {.context=context};
        if (plan.moonlight) cast_replacement.lower = admission.source_lower;
        if (switched) {
          last_idle = kCMTimeInvalid;
          active_snapshot = 0;
          if (!pending.empty() && pending.front().cast_source != context) {
            CFRelease(pending.front().pixel);
            pending.pop_front();
            if (trace) trace->batch({{CastMetric::stale}, {CastMetric::mac_stale_context}});
          }
        }
      }
    }
    if (!observed) {
      cast_status(plan, CastVideoStatus::configuration_failed);
      return false;
    }
    if (plan.suspended && !plan.probe) {
      cast_status(plan, CastVideoStatus::suspended);
      return false;
    }
    if (plan.fps > static_cast<int>(request.resolved.format.frame_rate) ||
        (switched && !plan.request_idr) || (!switched && plan.rebuild) ||
        (plan.probe && !plan.suspended)) {
      cast_status(plan, CastVideoStatus::configuration_failed);
      return false;
    }
    if (plan.rebuild || !encoder) {
      retire_encoder();
      if (!current()) return false;
      if (make_encoder(request.resolved, &Capture::encoded, this, &encoder, true)) {
        dispose_encoder(std::exchange(encoder, nullptr));
        cast_status(plan, CastVideoStatus::encoder_failed);
        return false;
      }
      next_cast_idr = {};
    }
    if (configure_encoder()) {
      cast_status(plan, CastVideoStatus::configuration_failed);
      return false;
    }
    return current();
  }

  void admit_first(void* token, CMTime raw, MediaTime origin, RecordingClock::time_point accepted_at) {
    std::lock_guard lock(mutex);
    if (failure || (request.scope_gate && request.scope_gate->interrupted())) return;
    if (!first_accepted) {
      const auto deadline = request.first_frame_deadline;
      if ((deadline && accepted_at >= *deadline) ||
          (explicit_boundary && accepted_at >= explicit_boundary->at)) return;
      first_accepted = accepted_at;
      first_token = token;
      timeline.start(origin);
      if (audio) audio->refresh_levels(timeline);
      if (boundary && boundary->reason == RecordingStopReason::startup_timeout) {
        boundary = explicit_boundary;
        if (boundary && boundary->version != 0 && boundary->version == last_public_stop_version)
          post(RecordingStopCutoffInstalled{boundary->version});
      }
      if (!request.cast)
        post(RecordingFirstFrame{request.resolved, origin, accepted_at, first_frame_time(raw, accepted_at)});
    }
  }

  bool protected_cast(RecordingProtectionGeneration expected) const {
    if (request.scope_gate && !request.scope_gate->open()) return false;
    if (expected != protection_generation().value_or(0)) return false;
    if (protected_windows && (!request.scope_gate || protected_windows->attempt != request.attempt ||
        protected_windows->display != request.resolved.selection.display.id ||
        !protected_windows->ready_for_cast(request.scope_gate->scope))) return false;
    return !active_filter || (active_stream && active_display &&
        active_display.displayID == request.resolved.selection.display.id.value);
  }

  static MediaTime idr_interval(const CastVideoPlan& plan) {
    return plan.moonlight ? 1s : 500ms;
  }

  bool refresh_allowed(const CastVideoPlan& plan, RecordingClock::time_point now) const {
    if (!last_surface || !protected_cast(surface_protection)) return false;
    if (plan.probe) return true;  // Local-only encode, never a new proof.
    if (surface_generation != plan.generation) return false;
    if (plan.moonlight) return surface_revision && surface_revision <= admission.revision &&
        surface_image.filter == reinterpret_cast<std::uintptr_t>((__bridge void*)active_filter) &&
        surface_image.stream == reinterpret_cast<std::uintptr_t>((__bridge void*)active_stream) &&
        surface_image.display == active_display.displayID && CGRectEqualToRect(surface_image.rect, active_rect) &&
        surface_image.scope == (request.scope_gate ? request.scope_gate->scope : 0) &&
        admission.allows(surface_image.sample.source, surface_image.sample.displayed, surface_image.sample.obtained);
    if (surface_revision == plan.admission_revision) return true;
    return surface_revision && surface_revision == admission.accepted && now >= last_refresh + 500ms;
  }

  // Requires mutex. Complete and Idle both testify that the original
  // stream is live. In the absence of either for a whole IDR interval,
  // renew the evidence with a protected snapshot for a waiting viewer.
  // A synthetic refresh never counts as a capture or as a heartbeat.
  bool current_image(const CastVideoPlan& plan, CMTime now) const {
    const auto recent = [&](CMTime at) {
      return mac_cast::host_stamp(at) && CMTimeCompare(now, at) >= 0 &&
          CMTimeCompare(CMTimeSubtract(now, at), core_media_time(idr_interval(plan))) <= 0;
    };
    return recent(surface_image.sample.obtained) || recent(last_idle);
  }

  static bool snapshot_plan(const CastSnapshot& shot, const CastVideoPlan& plan) {
    return (shot.plan.generation == plan.generation && shot.plan.revision == plan.revision &&
            shot.plan.admission_revision == plan.admission_revision && shot.plan.moonlight == plan.moonlight) ||
        mac_cast::pure_approval(shot.plan, plan);
  }

  bool snapshot_current(const CastSnapshot& shot, const CastVideoPlan& plan) const {
    return shot.sequence == cast_snapshot_sequence && shot.attempt == request.attempt && request.scope_gate &&
        shot.scope == request.scope_gate->scope && protected_cast(shot.protection) &&
        snapshot_plan(shot, plan) && admission.can_request(mac_cast::host_time()) &&
        shot.filter == reinterpret_cast<std::uintptr_t>((__bridge void*)active_filter) &&
        shot.display == active_display.displayID && CGRectEqualToRect(shot.rect, active_rect) &&
        shot.current(mac_cast::host_time());
  }

  std::optional<CastMetric> source_rejection(const Pending& frame, const CastVideoPlan& plan,
                                             RecordingProtectionGeneration protection) const {
    if (frame.cast_source && (frame.cast_source->generation != plan.generation ||
                             frame.cast_source->protection != protection)) return CastMetric::mac_stale_context;
    if (frame.primary()) {
      if (const auto rejected = submitted_order.rejection(frame.sample()))
        return *rejected == CastMetric::mac_reject_display_floor ? CastMetric::mac_stale_display :
                                                                  CastMetric::mac_stale_order;
    }
    return {};
  }

  // Only submit observes these results. cast_work can examine the same frame
  // repeatedly while earlier admissions are still in VT.
  struct ProofTrace {
    CastMetric stale{CastMetric::mac_stale_approval};
    std::optional<CastMetric> rejected{};
    CMTime lower{kCMTimeZero};

    CastPoint early(const Pending& frame) const noexcept {
      std::uint64_t us{};
      if (rejected == CastMetric::mac_reject_source_before_lower)
        us = mac_cast::positive_us(lower, frame.source);
      else if (rejected == CastMetric::mac_reject_displayed_before_lower && frame.displayed)
        us = mac_cast::positive_us(lower, *frame.displayed);
      return {CastMetric::mac_floor_early_max_us, us, CastOp::peak};
    }
  };

  std::optional<mac_cast::CaptureProof> cast_proof(const Pending& frame, const CastVideoPlan& plan,
      RecordingProtectionGeneration protection, RecordingClock::time_point now, ProofTrace* observation = nullptr) const {
    const auto reject = [&](CastMetric reason) {
      if (observation) observation->stale = reason;
      return std::nullopt;
    };
    if (frame.cast_refresh) {
      if (frame.pixel != last_surface.get() || !refresh_allowed(plan, now))
        return reject(CastMetric::mac_stale_refresh);
      if (plan.probe) return mac_cast::CaptureProof{};
      if (!plan.moonlight) return mac_cast::CaptureProof{surface_revision, admission.lower};
      if (!admission.waiting()) return admission.latest();
      std::lock_guard lock(mutex);
      if (current_image(plan, mac_cast::host_time())) return admission.latest();
      if (admission.accepted) return admission.retained();
      return reject(CastMetric::mac_stale_refresh);
    }
    if (auto reason = source_rejection(frame, plan, protection)) return reject(*reason);
    if (frame.cast_snapshot && !snapshot_current(*frame.cast_snapshot, plan))
      return reject(CastMetric::mac_stale_snapshot);
    // Prove the original capture against the source lifetime. A same-source
    // approval constrains the new submission, not the retained pixels.
    if (observation) observation->lower = admission.source_lower;
    if (!admission.allows(frame.source, frame.displayed, frame.obtained,
                          observation ? &observation->rejected : nullptr)) return std::nullopt;
    return plan.probe ? mac_cast::CaptureProof{} : admission.latest();
  }

  RecordingClock::time_point cast_due(const CastVideoPlan& plan, const Pending* frame) const {
    const auto slot = cast_cadence.due(plan.fps);
    if (plan.moonlight || !cast_encoder_time || !first_sync) return slot;
    const auto next_pts = *cast_encoder_time + mac_cast::Cadence::period(plan.fps);
    // Wait out only the remainder of the slot. An early live frame can be
    // replaced until then, without restarting a still-image timer on arrival.
    if (frame) {
      const auto source = media_time(frame->sample().effective());
      if (source && *source + 1ms < next_pts)
        return frame->received == RecordingClock::time_point{} ? RecordingClock::time_point::max() :
            std::max(slot, frame->received + cast_idle_after);
    }
    return slot;
  }

  // Requires mutex. While C is pending, B can still advance the accepted
  // marker from A. Settle intermediate markers before re-proving a frame,
  // even if the callback has just moved from VT to the delivery queue.
  bool awaiting_admission(const CastVideoPlan& plan, RecordingProtectionGeneration protection,
                          std::uint64_t capture) const {
    bool waiting = false;
    for_unresolved(plan, protection, [&](const Submission& prior) {
      waiting |= prior.capture_revision < admission.revision || prior.capture_revision > capture;
    });
    return waiting;
  }

  bool live_input(const Pending& frame, const CastVideoPlan& plan,
                  RecordingProtectionGeneration protection) const {
    return !frame.cast_refresh && !frame.snapshot && !frame.cast_snapshot && frame.cast_source &&
        frame.received != RecordingClock::time_point{} && !source_rejection(frame, plan, protection) &&
        mac_cast::captured_between(frame.source, frame.displayed, frame.obtained,
                                   kCMTimeZero, mac_cast::host_time());
  }

  // Requires mutex. Transfer the original SCK input back to its single slot,
  // never the converted surface, a synthetic refresh, or a screenshot. The
  // next attempt must prove the original timestamps against the active plan.
  bool defer_live(const Pending& frame, const CastVideoPlan& plan, const CastVideoPlan& current,
                  RecordingProtectionGeneration protection, CastMetric hold, const ProofTrace& observation) {
    const auto discard = [&](CastMetric cause) {
      if (trace && trace->active()) trace->batch({{CastMetric::stale}, {cause}, {hold}, observation.early(frame)});
      return false;
    };
    if (!plan.moonlight || plan.suspended || plan.probe ||
        boundary || cast_closed || failure || plan.revision <= failed_plan || !protected_cast(protection))
      return discard(CastMetric::mac_stale_defer_plan);
    // A pending IDR can survive a same-settings approval or change within
    // a revision. Re-select the original input against the new plan instead
    // of signing an obsolete conversion or losing a final desktop update.
    auto dynamic = plan;
    dynamic.request_idr = current.request_idr;
    if (current != dynamic && (!current.moonlight || current.suspended || current.probe || current.rebuild ||
        current.generation != plan.generation || current.revision <= plan.revision ||
        current.admission_revision < plan.admission_revision || current.admission_revision > current.revision))
      return discard(CastMetric::mac_stale_defer_plan);
    if (!live_input(frame, plan, protection)) return discard(CastMetric::mac_stale_defer_input);
    if (!admission.allows(frame.source, frame.displayed, frame.obtained))
      return discard(CastMetric::mac_stale_defer_bound);
    const bool replace = !pending.empty();
    if (replace) {
      auto& newer = pending.front();
      if (newer.acquisition > frame.acquisition && live_input(newer, plan, protection) &&
          admission.allows(newer.source, newer.displayed, newer.obtained)) {
        if (trace && trace->active())
          trace->batch({{CastMetric::replaced}, {CastMetric::mac_replace_newer}, {hold}, observation.early(frame)});
        return false;
      }
      CFRelease(newer.pixel);
      pending.pop_front();
    }
    pending.push_back(frame);
    if (trace && trace->active()) trace->batch({{CastMetric::deferred}, {CastMetric::replaced, replace},
        {CastMetric::mac_replace_defer, replace}, {hold}, observation.early(frame)});
    return true;
  }

  template <typename Converter>
  bool submit(Pending frame, Converter& converter,
              RecordingClock::time_point decision_at = RecordingClock::now()) {
    OwnedPixel input(frame.pixel, CVPixelBufferRelease);
    // Never convert an unbounded future stamp to nanoseconds. The source
    // evidence remains unchanged across deferral, conversion and repetition.
    auto effective_source = request.cast && !frame.cast_refresh ? frame.sample().effective() : frame.source;
    auto source = media_time(effective_source);
    const bool starting = !timeline.origin();
    const auto observed_at = RecordingClock::now();
    // A deferred input can be picked again. Count work here, and original
    // admissions at enqueue(). Refreshes bypass conversion entirely.
    if (trace) {
      if (frame.cast_refresh) trace->add(CastMetric::refresh);
      else trace->batch({{CastMetric::picked},
          {CastMetric::capture_age_max_us, cast_elapsed_us(frame.received, decision_at), CastOp::peak}});
    }
    ProofTrace observation;
    const auto discard = [&](CastMetric reason) {
      if (trace && trace->active()) trace->batch({{CastMetric::stale}, {reason}, observation.early(frame)});
      return true;
    };
    if (!source || (starting && audio && !first_frame_time(effective_source, observed_at))) {
      if (starting || request.cast) {
        // An unproved candidate has not reached VT and cannot own the first token.
        if (starting) log_startup_video_rejection(frame, "candidate_clock", observed_at);
        return discard(source ? CastMetric::mac_stale_start : CastMetric::mac_stale_source);
      }
      failed(recording_error(ErrorCode::capture_failed, "hevc_output", "invalid source frame clock"));
      return false;
    }

    if (request.cast && source && !starting && *source < *timeline.origin() && frame.primary() &&
        cast_origin_ahead) {
      // The first receipt established zero during a clock lead. A real
      // following update can be slightly older than that zero. Its original
      // bounds and order are still checked independently by cast_proof.
      effective_source = frame.obtained;
      source = media_time(effective_source);
      if (!source) return discard(CastMetric::mac_stale_source);
    }
    const bool resuming = !starting && !timeline.recording() && resume_command &&
        steady_time(*source) >= resume_command->at &&
        RecordingClock::now() <= resume_command->at + resume_timeout;
    if (!starting && !resuming && !timeline.map(*source)) return discard(CastMetric::mac_stale_timeline);
    const auto plan = request.cast ? request.cast->video_plan() : CastVideoPlan{};
    const auto protection = protection_generation().value_or(0);
    const bool recheck_display = !frame.primary();
    const auto defer = [&](const CastVideoPlan& current, CastMetric hold) {
      if (defer_live(frame, plan, current, protection, hold, observation)) input.release();
    };
    mac_cast::CaptureProof proof;
    if (request.cast) {
      bool superseded = false;
      const bool prepared = prepare_cast(plan, &superseded);
      if (!prepared || !protected_cast(protection)) {
        if (plan.moonlight && superseded) {
          std::lock_guard lock(mutex);
          defer(request.cast->video_plan(), CastMetric::mac_hold_plan);
        } else return discard(prepared ? CastMetric::mac_stale_gate : CastMetric::mac_stale_plan);
        return true;
      }
      const auto capture = cast_proof(frame, plan, protection, decision_at, &observation);
      if (!capture) {
        // The first capture of this generation may still be in VT. Until
        // it is accepted there is no retained lower bound to fall back to.
        if (plan.moonlight && !admission.accepted && admission.waiting()) {
          std::lock_guard lock(mutex);
          defer(request.cast->video_plan(), CastMetric::mac_hold_proof);
        } else return discard(observation.stale);
        return true;
      }
      proof = *capture;
      if (recheck_display && active_filter && !mac_cast::can_capture(active_display.displayID)) {
        cast_screen_lost();
        return false;
      }
      // Coalesce before Metal, never throw away an encoded reference to pace
      // its dependants. An idle final update can use the next scheduled slot.
      if (decision_at < cast_due(plan, &frame) ||
          (starting && cast_encoder_time && *source <= *cast_encoder_time)) {
        // A new plan can arrive after cast_work() popped this final live
        // change. Keep it in the one-element queue unless already replaced.
        if (plan.moonlight && !starting) {
          std::lock_guard lock(mutex);
          defer(request.cast->video_plan(), CastMetric::mac_hold_pace);
        } else if (!starting && !frame.cast_refresh && frame.received != RecordingClock::time_point{}) {
          enqueue(frame.pixel, frame.source, frame.sequence, frame.obtained, frame.displayed,
                  frame.cast_snapshot, frame.cast_source, &frame);
        } else return discard(CastMetric::mac_stale_pace);
        return true;
      }
    }
    const bool time_conversion = trace && !frame.cast_refresh && trace->active();
    const auto convert_start = time_conversion ? RecordingClock::now() : RecordingClock::time_point{};
    CVPixelBufferRef surface = converter.convert(frame.pixel);
    if (surface && time_conversion) {
      const auto us = cast_elapsed_us(convert_start, RecordingClock::now());
      trace->batch({{CastMetric::convert}, {CastMetric::convert_us, us},
                    {CastMetric::convert_max_us, us, CastOp::peak}});
    }
    if (!plan.moonlight) input.reset();
    if (!surface && (frame.snapshot || frame.cast_snapshot)) {
      if (starting) log_startup_video_rejection(frame, "candidate_pixel_format", observed_at);
      return discard(CastMetric::mac_stale_pixel);
    }
    if (!surface) {
      failed(recording_error(ErrorCode::unsupported_pixel_format, "metal_conversion"));
      return false;
    }
    void* token = nullptr;
    const auto effective = starting ? 0ns : resuming ? timeline.elapsed(*source) : *timeline.map(*source);
    auto encoder_time = starting ? effective_source : core_media_time(*timeline.origin() + effective);
    bool retimed = false;
    // A delayed SCK callback can predate the last still refresh but be newer
    // than the last real sample. Preserve that change and advance only its
    // encoder timestamp. Transport stamps are quantized to microseconds.
    const auto capture_revision = proof.revision;
    const bool fresh = capture_revision > admission.accepted;
    if (request.cast && !starting) {
      auto at = *timeline.origin() + effective;
      if (cast_encoder_time) {
        const auto step = cast_cadence.last_slot ? mac_cast::Cadence::period(plan.fps) : MediaTime{1us};
        at = std::max(at, *cast_encoder_time + step);
      }
      if (fresh) {
        const auto lower = proof.minimum(timeline);
        if (!lower) {
          CFRelease(surface);
          return discard(CastMetric::mac_stale_pts_floor);
        }
        at = std::max(at, *lower);
      }
      retimed = at > *source;
      encoder_time = core_media_time(at);
    } else if (fresh && !proof.covers(*source, *source)) {
      CFRelease(surface);
      return discard(CastMetric::mac_stale_pts_floor);
    }
    const bool refresh = request.cast && (plan.request_idr ||
        (plan.moonlight ? *media_time(encoder_time) >= next_cast_idr : fresh || *source >= next_cast_idr));
    {
      std::lock_guard lock(mutex);
      expire_startup(RecordingClock::now());
      if (failure || !before_cutoff(effective_source) || ((request.cast || resuming) && boundary) ||
          (request.cast && request.scope_gate && !request.scope_gate->open())) {
        CFRelease(surface);
        if (trace) trace->add(CastMetric::mac_pre_cutoff);
        return !failure;
      }
      if (request.cast) {
        const auto current = request.cast->video_plan();
        const bool same_plan = current.revision == plan.revision &&
            (!plan.moonlight || current == plan);
        const bool reconfigure = !same_plan && !mac_cast::pure_approval(plan, current);
        if (reconfigure || awaiting_admission(plan, protection, capture_revision)) {
          defer(current, reconfigure ? CastMetric::mac_hold_reconfigure : CastMetric::mac_hold_admission);
          CFRelease(surface);
          return true;
        }
        // A live slot freezes at selection. On fast displays a newer callback
        // may arrive during every conversion; it belongs to the next slot.
        // Only a screenshot or a repeated still yields to pending live input.
        if (!protected_cast(protection) || (recheck_display && !pending.empty()) ||
            (frame.cast_snapshot && !snapshot_current(*frame.cast_snapshot, current))) {
          CFRelease(surface);
          return discard(CastMetric::mac_stale_gate);
        }
      }
      if (request.cast && frame.primary())
        primary_leads.selected = frame.sample().ahead(frame.source) ? frame.source : kCMTimeInvalid;
      token = reinterpret_cast<void*>(++next_submission);
      in_flight.emplace(token, Submission{encoder_time, starting,
          request.cast ? RecordingClock::now() : RecordingClock::time_point{}, plan,
          capture_revision, protection, recheck_display,
          capture_revision ? CastSurface(CVPixelBufferRetain(surface), CVPixelBufferRelease) : CastSurface{},
          proof.lower, plan.moonlight && refresh});
      if (trace && trace->active()) {
        // Retiming used the nanosecond media clock, not the raw SCK scale.
        const auto ns = retimed ? static_cast<std::uint64_t>(encoder_time.value) -
            static_cast<std::uint64_t>(source->count()) : 0;
        trace->batch({{CastMetric::submit}, {CastMetric::retimed, retimed},
            {CastMetric::mac_retime_max_us, ns / 1000 + (ns % 1000 != 0), CastOp::peak},
            {CastMetric::inflight_max, in_flight.size(), CastOp::peak}});
      }
    }
    input.reset();
    auto options = starting || resuming || refresh
        ? @{(__bridge NSString*)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
    VTEncodeInfoFlags information{};
    const bool time_submit = trace && trace->active();
    const auto submit_start = time_submit ? RecordingClock::now() : RecordingClock::time_point{};
    const auto status = VTCompressionSessionEncodeFrame(encoder, surface, encoder_time,
        kCMTimeInvalid, (__bridge CFDictionaryRef)options, token, &information);
    const auto accepted_at = RecordingClock::now();
    const bool accepted = !status && !(information & kVTEncodeInfo_FrameDropped);
    const bool ahead = frame.cast_refresh ? surface_image.uncounted_ahead : frame.traced_ahead;
    if (time_submit) trace->batch({{CastMetric::submitted, accepted},
        {CastMetric::source_ahead_submit, accepted && ahead},
        {CastMetric::submit_max_us, cast_elapsed_us(submit_start, accepted_at), CastOp::peak}});
    if (request.cast && !status) {
      const bool dropped = (information & kVTEncodeInfo_FrameDropped) != 0;
      // A synchronous drop still consumes this encoder timestamp. Two late
      // callbacks following a still IDR must never reuse the same PTS.
      cast_encoder_time = media_time(encoder_time);
      last_refresh = decision_at;
      if (!starting || !dropped) cast_cadence.commit(decision_at, plan.fps);
      // Keep the latest protected change even if VT declined it immediately.
      // A static desktop might never deliver another capture callback.
      if (!frame.cast_refresh && !plan.probe && (!dropped || !starting)) {
        const auto received = frame.received == RecordingClock::time_point{} ? accepted_at : frame.received;
        cast_still_after = received + cast_idle_after;
        last_surface.reset(CVPixelBufferRetain(surface));
        surface_generation = plan.generation;
        surface_revision = capture_revision;
        surface_protection = protection;
        surface_image = {frame.sample(), active_rect,
            reinterpret_cast<std::uintptr_t>((__bridge void*)active_filter),
            reinterpret_cast<std::uintptr_t>((__bridge void*)active_stream),
            active_display.displayID, request.scope_gate ? request.scope_gate->scope : 0, dropped && ahead};
        if (frame.primary()) submitted_order.remember(frame.sample());
      } else if (accepted && frame.cast_refresh && !plan.probe) {
        surface_image.uncounted_ahead = false;
        if (plan.moonlight) surface_revision = capture_revision;
      }
      if (dropped) {
        // VT can decline a retry synchronously. Never spin on the same IDR.
        cast_still_after = std::max(cast_still_after, accepted_at + heartbeat);
        if (!frame.cast_refresh) last_submitted = effective_source;
      } else if (refresh) {
        next_cast_idr = *cast_encoder_time + idr_interval(plan);
      }
    }
    CFRelease(surface);
    if (status || (information & kVTEncodeInfo_FrameDropped)) {
      const bool retired = finish_submission(token);
      if (request.cast && retired) {
        if (trace) trace->add(status ? CastMetric::encoder_error : CastMetric::encoder_drop);
        cast_encode_fault(plan, status ? CastVideoStatus::encoder_failed : CastVideoStatus::dropped);
      }
    }
    if (status) {
      if (request.cast && first_sync) return true;
      failed(recording_error(ErrorCode::capture_failed, "hevc_submit", status));
      return false;
    }
    if (information & kVTEncodeInfo_FrameDropped) {
      if (starting) startup_drop = true;
      return true;
    }
    if (resuming) {
      resume_frame = ResumeFrame{token, *resume_command, *source, effective};
    } else {
      if (!frame.cast_refresh) last_submitted = effective_source;
      if (starting) {
        cast_origin_ahead = request.cast && frame.sample().ahead(frame.source);
        admit_first(token, effective_source, *source, accepted_at);
      }
    }
    return true;
  }

  void cast_encode_fault(const CastVideoPlan& submitted, CastVideoStatus status) {
    if (submitted.moonlight && status == CastVideoStatus::encoder_failed && cast_current(submitted, false)) {
      // Fence the local chain even when concurrent plan changes supersede
      // the feedback after this malformed or missing reference AU.
      cast_needs_sync = true;
      next_cast_idr = {};
      const auto current = request.cast->video_plan();
      if (current.generation == submitted.generation && current.moonlight &&
          current.probe == submitted.probe && current.suspended == submitted.suspended)
        cast_status(current, status);
      return;
    }
    cast_status(submitted, status);
  }

  void send_video(CMSampleBufferRef sample, bool first, const Submission& submission) {
    const auto& plan = submission.plan;
    const auto capture = submission.capture_revision;
    if (capture < admission.accepted || !protected_cast(submission.protection)) {
      if (trace) trace->add(CastMetric::output_reject);
      // Suppress dependants of an omitted reference until the next IDR.
      // A stale duplicate changes nothing.
      const auto time = media_time(submission.expected_pts);
      if (plan.moonlight && time && timeline.origin() &&
          std::chrono::duration_cast<std::chrono::microseconds>(*time - *timeline.origin()).count() > last_cast_pts)
        cast_needs_sync = true;
      return;
    }
    if (submission.recheck_display && active_filter && !mac_cast::can_capture(active_display.displayID)) {
      if (trace) trace->add(CastMetric::output_reject);
      cast_screen_lost();
      return;
    }
    const bool key = sync_sample(sample);
    const auto bytes = mac_cast::annex_b(sample, key);
    const auto raw = pts(sample);
    const auto time = media_time(raw);
    const auto require_key = plan.moonlight ? submission.require_idr : plan.request_idr || capture > admission.accepted;
    if (bytes.empty() || !time || !timeline.origin() || (require_key && !key)) {
      if (trace) trace->add(CastMetric::encoder_error);
      next_cast_idr = {};
      cast_encode_fault(plan, CastVideoStatus::encoder_failed);
      if (!first_sync) failed(recording_error(ErrorCode::capture_failed, "hevc_output"));
      return;
    }
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(*time - *timeline.origin());
    // A checked Annex B output can still be withheld by the reference gate
    // or the cutoff below. Rejections by CastSink itself belong to its queue.
    if (trace && stamp.count() >= 0)
      trace->batch({{CastMetric::encoded}, {CastMetric::encoded_bytes, bytes.size()},
                    {CastMetric::idr, key}, {CastMetric::probe, plan.probe},
                    {CastMetric::encoded_pts_us, static_cast<std::uint64_t>(stamp.count()), CastOp::last}});
    if (plan.moonlight && cast_needs_sync && !key) {
      if (trace) trace->batch({{CastMetric::output_reject}, {CastMetric::await_key}});
      return;
    }
    {
      std::lock_guard lock(mutex);
      expire_startup(RecordingClock::now());
      if (boundary || cast_closed || (request.scope_gate && !request.scope_gate->open()) ||
          stamp.count() <= last_cast_pts) {
        if (trace) trace->add(CastMetric::output_reject);
        return;
      }
    }
    // The sink does its own final closed-state check. Annex B validation and
    // large video copies must not occupy the microphone revocation lock.
    if (!request.cast->video(plan, stamp.count(), key, bytes, capture)) {
      if (plan.moonlight) cast_needs_sync = true;
      next_cast_idr = {};
      cast_still_after = std::max(cast_still_after, RecordingClock::now() + heartbeat);
      return;
    }
    const auto now = RecordingClock::now();
    std::lock_guard lock(mutex);
    expire_startup(now);
    if (boundary || cast_closed || (request.scope_gate && !request.scope_gate->open())) return;
    last_cast_pts = stamp.count();
    const auto current = request.cast->video_plan();
    if (current.generation != plan.generation) return;
    if (capture && !plan.probe && admission.generation == plan.generation) {
      admission.accept({capture, submission.capture_lower});
      accepted_surface = submission.image;
      accepted_protection = submission.protection;
      select_cast_surface_locked();
    }
    if (key && plan.moonlight) {
      if (cast_needs_sync && next_cast_idr == MediaTime{}) next_cast_idr = *time + idr_interval(plan);
      cast_needs_sync = false;
    }
    if (key && !plan.probe && sync_generation != plan.generation) {
      sync_generation = plan.generation;
      sync_start = stamp.count();
    }
    if (plan.revision == current.revision && plan.revision == encoder_plan.revision &&
        applied_plan != plan.revision && (!plan.request_idr || key)) {
      request.cast->video_applied({plan.revision, plan.generation, encoder_rates.target,
          encoder_rates.peak, encoder_rates.fps, stamp.count(), CastVideoStatus::applied});
      applied_plan = plan.revision;
    }
    if (first && key && !plan.probe) {
      first_sync = true;
      first_accepted = now;
      post(RecordingFirstFrame{request.resolved, *time, now, first_frame_time(raw, now)});
    }
  }

  // Requires mutex. With frame reordering disabled, PTS is also reference
  // order. A later callback must not bypass an unresolved predecessor, which
  // may still invalidate the chain or advance the accepted capture marker.
  auto next_encoded() {
    auto first = encoded_samples.begin();
    if (first == encoded_samples.end() || !request.cast || !first->submission.plan.moonlight) return first;
    const auto earlier = [](const Submission& a, const Submission& b) {
      return CMTimeCompare(a.expected_pts, b.expected_pts) < 0;
    };
    first = std::ranges::min_element(encoded_samples, earlier, &Encoded::submission);
    for (const auto& [token, prior] : in_flight)
      if (prior.plan.generation == first->submission.plan.generation &&
          earlier(prior, first->submission)) return encoded_samples.end();
    return first;
  }

  void process_encoded(bool finishing = false) {
    for (;;) {
      Encoded result{};
      {
        std::lock_guard lock(mutex);
        const auto next = next_encoded();
        if (next == encoded_samples.end() || (!request.cast && !finishing && !writer.video_ready())) return;
        result = *next;
        encoded_samples.erase(next);
      }
      @autoreleasepool {
        const bool first = result.token == first_token;
        const bool ready = result.sample && CMSampleBufferDataIsReady(result.sample) &&
            !(result.flags & kVTEncodeInfo_FrameDropped) && result.status == noErr;
        const bool matches_time = ready && CMTimeCompare(pts(result.sample), result.submission.expected_pts) == 0;
        if (request.cast) {
          const auto& plan = result.submission.plan;
          // A same-generation hot update keeps the existing reference chain.
          // No callback, including failures, may cross a generation barrier.
          if ((failed_plan && plan.revision <= failed_plan) || !cast_current(plan, false)) {
            if (trace) trace->add(CastMetric::output_reject);
            if (result.sample) CFRelease(result.sample);
            continue;
          }
          if (!matches_time) {
            const bool dropped = !result.status && (result.flags & kVTEncodeInfo_FrameDropped);
            if (trace) trace->add(dropped ? CastMetric::encoder_drop : CastMetric::encoder_error);
            cast_encode_fault(plan, dropped ? CastVideoStatus::dropped : CastVideoStatus::encoder_failed);
            if (!first) {
              if (result.sample) CFRelease(result.sample);
              if (!dropped || (plan.moonlight ? result.submission.require_idr : plan.request_idr))
                next_cast_idr = {};
              continue;
            }
          }
        }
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
          if (trace && matches_time) trace->add(CastMetric::encoder_error);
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
          if (request.cast) {
            send_video(result.sample, first, result.submission);
            CFRelease(result.sample);
            continue;
          }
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
        } else if (trace && matches_time) trace->add(CastMetric::output_reject);
        if (result.sample) CFRelease(result.sample);
      }
    }
  }

  void request_current_frame(const RecordingPauseCommand& command);
  // Requires mutex. The OS does not offer cancellation for these calls.
  // One missing callback may be superseded after a second, but preflight and
  // live recovery together never own more than two outstanding requests.
  // An obsolete callback only releases its own slot.
  std::uint64_t reserve_snapshot(RecordingClock::time_point now) {
    if (active_snapshot && now < snapshot_deadline) return 0;
    active_snapshot = 0;
    for (auto& slot : outstanding_snapshots) {
      if (slot) continue;
      snapshot_deadline = now + 1s;
      return slot = active_snapshot = ++cast_snapshot_sequence;
    }
    return 0;
  }

  bool finish_snapshot(std::uint64_t sequence) {
    if (!sequence) return false;
    for (auto& slot : outstanding_snapshots) {
      if (slot != sequence) continue;
      slot = 0;
      if (sequence != active_snapshot) return false;
      active_snapshot = 0;
      return true;
    }
    return false;
  }

  void request_cast_frame(RecordingClock::time_point now);

  void receive_cast_frame(const CastSnapshot& shot, CMSampleBufferRef sample, CMTime obtained) {
    {
      std::lock_guard lock(mutex);
      if (!finish_snapshot(shot.sequence)) return;
      if (boundary || cast_closed || !sample || !shot.current(obtained) || !CMSampleBufferDataIsReady(sample) ||
          !request.scope_gate || request.scope_gate->scope != shot.scope || !request.scope_gate->open() ||
          request.attempt != shot.attempt || !snapshot_plan(shot, request.cast->video_plan())) return;
    }
    const auto pixel = CMSampleBufferGetImageBuffer(sample);
    if (!pixel || CVPixelBufferGetWidth(pixel) != shot.width || CVPixelBufferGetHeight(pixel) != shot.height ||
        CVPixelBufferGetPixelFormatType(pixel) != shot.format) return;
    NSDictionary* attachment = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false) firstObject];
    NSNumber* status = attachment[SCStreamFrameInfoStatus];
    if (status && (![status isKindOfClass:NSNumber.class] || status.intValue != SCFrameStatusComplete)) return;
    enqueue(pixel, CMSampleBufferGetPresentationTimeStamp(sample), 0, obtained, mac_cast::display_time(attachment), shot);
  }

  void cast_screen_lost() {
    std::lock_guard lock(mutex);
    if (!request.cast || boundary) return;
    const auto at = RecordingClock::now();
    remember_stop({request.attempt, RecordingStopReason::interrupted, at});
    interruption = RecordingInterruption{{}, recording_error(ErrorCode::capture_failed, "screen_stream_stopped")};
    post(RecordingInterrupted{*interruption, at});
    condition.notify_one();
  }

  void check_audio_sources(RecordingClock::time_point now) {
    if (!timeline.origin()) return;
    for (auto source : audio_sources) {
      const auto& lane = input(source);
      if (!lane.generation) continue;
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

  bool needs_startup_snapshot(MediaTime) const {
    return !timeline.origin() && (startup_drop || startup_video_rejected || startup_clock_rejected);
  }

  struct CastWork {
    bool blocked{};
    bool refresh{};
    bool drain{};
    CMTime through{kCMTimeInvalid};
    RecordingClock::time_point wake{RecordingClock::time_point::max()};
  };

  // Requires mutex. The first sync frame still completes immediately. During
  // steady capture, let VT overlap encoding with the next Metal conversion.
  // A gap between callbacks is normal and does not mean the desktop is idle.
  CastWork cast_work(RecordingClock::time_point now, MediaTime host_now) const {
    if ((encoder_plan.suspended && !encoder_plan.probe) ||
        (failed_plan && failed_plan == encoder_plan.revision)) return {.blocked=true};
    if (!first_sync) return {};
    const auto fps = encoder_plan.fps;
    const auto* frame = pending.empty() ? nullptr : &pending.front();
    const auto due = cast_due(encoder_plan, frame);
    const bool waiting_for_output = encoder_plan.moonlight && !encoded_samples.empty();
    bool blocked = now < due || waiting_for_output;
    if (!blocked && frame && !in_flight.empty() && encoder_plan.moonlight && admission.waiting()) {
      const auto protection = protection_generation().value_or(0);
      const auto proof = cast_proof(*frame, encoder_plan, protection, now);
      blocked = proof && awaiting_admission(encoder_plan, protection, proof->revision);
    }
    // If only an earlier admission is pending, wait for its callback or the
    // oldest VT deadline. The cadence slot may already be in the past.
    const auto wake = now < due && !waiting_for_output ? due : RecordingClock::time_point::max();
    if (in_flight.empty()) {
      if (waiting_for_output) return {.blocked = true};
      const bool refresh = encoder_plan.request_idr || host_now >= next_cast_idr ||
                           (!encoder_plan.moonlight && applied_plan != encoder_plan.revision);
      if (encoder_plan.moonlight && !encoder_plan.probe && !admission.accepted &&
          pending.empty() && !current_image(encoder_plan, mac_cast::host_time())) return {.blocked=true};
      if (encoder_plan.moonlight && pending.empty() && refresh_allowed(encoder_plan, now)) {
        const auto idr_due = refresh ? now : now + (next_cast_idr - host_now);
        const auto still_due = std::max({due, cast_still_after, idr_due});
        return {.blocked = blocked, .refresh = still_due <= now,
                .wake = still_due > now ? still_due : RecordingClock::time_point::max()};
      }
      return {.blocked = blocked, .refresh = !blocked && pending.empty() && refresh &&
                          now >= cast_still_after && refresh_allowed(encoder_plan, now), .wake = wake};
    }
    if (!encoder_plan.moonlight && fps <= 30)
      return {.blocked = blocked, .drain = pending.empty() || in_flight.size() >= 2,
              .wake = wake};
    const auto& first = std::ranges::min_element(in_flight, [](const auto& a, const auto& b) {
      return CMTimeCompare(a.second.expected_pts, b.second.expected_pts) < 0;
    })->second;
    const auto deadline = first.submitted + (fps <= 30 ? cast_low_rate_flush_after : cast_flush_after);
    const auto capacity = fps <= 30 ? 2u : cast_in_flight;
    if (now >= deadline || (frame && in_flight.size() + encoded_samples.size() >= capacity))
      return {.blocked = blocked, .drain = true, .through = first.expected_pts};
    return {.blocked = blocked, .wake = std::min(wake, deadline)};
  }

  template <typename Converter>
  void process_pending(Converter& converter) {
    std::optional<RecordingClock::time_point> drain_started;
    for (;;) {
      @autoreleasepool {
        const auto observed = RecordingClock::now();
        if (request.cast && active_filter && observed >= next_cast_check) {
          next_cast_check = observed + 100ms;
          if (!mac_cast::can_capture(active_display.displayID)) {
            cast_screen_lost();
            return;
          }
        }
        process_encoded();
        if (audio_stalled) return;
        service_pause_commands();
        auto now = RecordingClock::now();
        std::optional<MediaTime> stop;
        {
          std::lock_guard lock(mutex);
          expire_startup(now);
          if (failure || stopped_without_frames()) return;
          stop = cutoff();
        }
        if (stop && request.cast) return;
        // Keep audio running while the next admission awaits a fresh image.
        const bool ready = !request.cast || prepare_cast(request.cast->video_plan());
        drain_audio_ingress(stop);
        {
          std::lock_guard lock(mutex);
          if (failure || stopped_without_frames()) return;
          stop = cutoff();
        }
        if (!stop && !request.cast) refresh_recording_filter(now);
        if (!stop && ready && request.cast && active_filter && admission.waiting())
          request_cast_frame(now);
        const auto host_now = media_time(source_time(now)).value_or(0ns);

        if (!stop && active_filter && !timeline.origin()) {
          bool request_snapshot = false;
          {
            std::lock_guard lock(mutex);
            if (!boundary && !startup_snapshot_in_flight && now >= next_startup_snapshot &&
                needs_startup_snapshot(host_now) && (!request.cast || pending.empty())) {
              request_snapshot = true;
              startup_snapshot_in_flight = !request.cast;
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
          if (!service_audio(through, host_now, false, stop.has_value())) return;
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
        if (!request.cast && !encoded_samples.empty() && now > last_writer_progress + writer_watchdog) {
          lock.unlock();
          failed(recording_error(ErrorCode::capture_failed, "recording_media_stalled"));
          return;
        }
        stop = cutoff();
        if (request.cast && stop) return;
        if (stop && !drain_started) drain_started = now;
        // A callback can arrive while servicing audio. Deliver that output
        // before choosing another surface or triggering a still refresh.
        if (request.cast && next_encoded() != encoded_samples.end()) continue;
        const auto decision_at = request.cast ? RecordingClock::now() : now;
        const auto work = !ready ? CastWork{.blocked=true} : request.cast
            ? cast_work(decision_at, media_time(source_time(decision_at)).value_or(host_now)) : CastWork{};
        // ScreenCaptureKit need not produce another complete frame on an idle
        // desktop. Resubmit the last protected surface on the same host clock.
        if (work.refresh) {
          struct Reuse {
            CVPixelBufferRef convert(CVPixelBufferRef pixel) { return CVPixelBufferRetain(pixel); }
          } reuse;
          auto pixel = CVPixelBufferRetain(last_surface.get());
          lock.unlock();
          if (!submit({.pixel=pixel, .source=source_time(decision_at), .cast_refresh=true}, reuse, decision_at)) return;
          continue;
        }
        if (!work.blocked && !work.drain && !pending.empty() && !resume_frame &&
            in_flight.size() < (request.cast ? cast_in_flight : max_in_flight) &&
            encoded_samples.size() < max_encoded_samples - max_in_flight &&
            (first_sync || !first_accepted)) {
          const auto frame = pending.front();
          pending.pop_front();
          const bool eligible = before_cutoff(request.cast ? frame.sample().effective() : frame.source) &&
              (!frame.snapshot || (!first_accepted && frame.sequence == startup_snapshot_sequence) ||
               (resume_command && frame.sequence == resume_command->sequence));
          const bool use = eligible && (request.cast
              ? !frame.primary() || submitted_order.rejection(frame.sample()) != CastMetric::mac_reject_pending_pts
              : !CMTIME_IS_NUMERIC(last_submitted) || CMTimeCompare(frame.source, last_submitted) > 0);
          lock.unlock();
          if (use) {
            if (!submit(frame, converter, decision_at)) {
              std::lock_guard failure_lock(mutex);
              if (failure) return;
            }
          } else {
            if (trace) trace->batch({{CastMetric::stale},
                {eligible ? CastMetric::mac_stale_order : CastMetric::mac_stale_pending}});
            CFRelease(frame.pixel);
          }
          continue;
        }
        if (work.drain || in_flight.size() >= max_in_flight ||
            ((resume_frame || (first_accepted && !first_sync)) && !in_flight.empty())) {
          lock.unlock();
          // A numeric PTS forces only the oldest submission through. Startup,
          // legacy low rates and file recording retain the full drain.
          const auto status = complete_frames(work.through);
          if (status) {
            if (request.cast && first_sync) {
              cast_status(encoder_plan, CastVideoStatus::encoder_failed);
              retire_encoder();
              continue;
            }
            failed(recording_error(ErrorCode::capture_failed, "hevc_drain", status));
            return;
          }
          lock.lock();
          if (work.drain && encoder_plan.moonlight && std::ranges::any_of(in_flight, [&](const auto& item) {
                return CMTimeCompare(item.second.expected_pts, work.through) == 0;
              })) {
            // A successful flush should have retired this exact token. Do
            // not repeatedly flush a past deadline if the callback is late.
            condition.wait_for(lock, heartbeat);
            continue;
          }
          if (work.drain || !encoded_samples.empty()) continue;
        }
        if (stop && pending.empty() && encoded_samples.empty()) {
          // Let each selected source supply a packet spanning the frozen
          // cutoff, plus the following clock anchor, for up to source_lag.
          if (!audio || !first_sync || !timeline.origin()) return;
          const auto proof = audio->progress(timeline, *stop);
          if (proof.video_through == proof.common_through || now >= *drain_started + source_lag) return;
        }
        if (audio_backlog() || std::ranges::any_of(audio_sources, [&](Source source) {
              const auto& pending = input(source).pending;
              return pending && !audio->release_through(source,
                  pending->interleaved.size() / (source == Source::system ? 2U : 1U));
            })) continue;
        if (work.wake == RecordingClock::time_point::max()) condition.wait_for(lock, heartbeat);
        else condition.wait_until(lock, std::min(RecordingClock::now() + heartbeat, work.wake));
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
    if (!boundary || (first_accepted && (!request.cast || first_sync) && *first_accepted < boundary->at)) return std::nullopt;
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
                                  const VerifyMovie& verify = verified_recording_duration);
  bool finish_submission(void* token) {
    std::lock_guard lock(mutex);
    const auto retired = in_flight.erase(token);
    condition.notify_one();
    return retired != 0;
  }

  static void encoded(void* context, void* token, OSStatus status, VTEncodeInfoFlags flags,
                      CMSampleBufferRef sample) {
    auto& capture = *static_cast<Capture*>(context);
    const bool observed = capture.trace && capture.trace->active();
    const auto arrived = observed ? RecordingClock::now() : RecordingClock::time_point{};
    std::lock_guard lock(capture.mutex);
    const auto found = capture.in_flight.find(token);
    if (found == capture.in_flight.end()) return;
    if (observed) capture.trace->batch({{CastMetric::vt_callback},
        {CastMetric::encode_max_us, cast_elapsed_us(found->second.submitted, arrived), CastOp::peak}});
    if (capture.encoded_samples.size() >= max_encoded_samples) {
      if (capture.trace) capture.trace->add(CastMetric::output_reject);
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
  const std::shared_ptr<CastTrace> trace{request.cast ? request.cast->trace() : nullptr};
  RecordingPort::EventHandler events;
  FileStorePort& files;
  const WindowLookup windows;
  std::shared_ptr<const MacRecordingWindowProtection> protected_windows;
  QtRecordingFile file;
  mutable std::mutex mutex;
  std::condition_variable condition;
  std::deque<Pending> pending;
  CastLeadHistory primary_leads;  // Read and written under mutex.
  CastOrder cast_replacement;  // Read and written under mutex.
  CastOrder submitted_order;   // Worker only.
  std::uint64_t acquisition{}, primary_sequence{};
  CMTime last_idle{kCMTimeInvalid};
  RecordingClock::time_point snapshot_deadline{};
  std::array<std::uint64_t, 2> outstanding_snapshots{};
  bool startup_clock_rejected{};
  CastImage surface_image{};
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
  bool cast_closed{}, cast_needs_sync{}, cast_origin_ahead{};
  MediaTime next_cast_idr{};
  RecordingClock::time_point cast_still_after{}, last_refresh{}, next_cast_snapshot{};
  std::uint64_t cast_snapshot_sequence{}, active_snapshot{}, surface_generation{}, surface_revision{};
  RecordingProtectionGeneration surface_protection{};
  CastSurface accepted_surface;
  RecordingProtectionGeneration accepted_protection{};
  mac_cast::Admission admission;
  std::optional<MediaTime> cast_encoder_time;
  std::int64_t last_cast_pts{-1};
  recording_media::FrameIndex cast_audio_end{};
  RecordingClock::time_point next_cast_check{};
  OwnedPixel last_surface{nullptr, CVPixelBufferRelease};
  bool audio_ingress{true};
  std::shared_ptr<mac_inputs::Inputs> inputs;
  std::deque<SourceChange> changes;
  std::uint64_t mix_revision{}, revoked_through{}, sync_generation{};
  std::array<std::uint64_t, 2> mix_sources{};
  std::int64_t mix_start{}, sync_start{};
  std::optional<MediaTime> pending_mix;
  std::uint64_t applied_plan{}, failed_plan{};
  mac_cast::Rates encoder_rates;
  bool encoder_prepared{};
  mac_cast::Cadence cast_cadence;
  CastVideoPlan encoder_plan{};
  std::array<AudioInput, 2> audio_inputs;
  std::array<std::vector<RecordingDiagnostic>, 2> committed_gaps;
  unsigned audio_details{};
  RecordingClock::time_point log_since{};
  std::uint64_t omitted_details{};
  RecordingClock::time_point last_omission{};
  std::optional<RecordingInterruption> interruption;
  std::optional<recording_media::Audio> audio;
  RecordingAudioStore pcm;
  recording_media::Timeline timeline;
  std::optional<MediaTime> audio_committed;
  bool audio_stalled{}, publishing{};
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
  bool startup_drop{};
  RecordingClock::time_point next_level{};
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
  const auto obtained = hdrshot::mac_cast::host_time();
  std::lock_guard lock(_captureMutex);
  auto capture = _weakCapture.lock();
  if (!capture) return;
  if (type != SCStreamOutputTypeScreen) return;
  NSDictionary* attachment = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false) firstObject];
  NSNumber* status = attachment[SCStreamFrameInfoStatus];
  const auto pixel = CMSampleBufferGetImageBuffer(sample);
  const bool complete = status && status.intValue == SCFrameStatusComplete && pixel;
  if (capture->trace) {
    using hdrshot::CastMetric;
    const auto outcome = complete ? CastMetric::complete :
        status && status.intValue == SCFrameStatusIdle ? CastMetric::idle :
        !pixel ? CastMetric::no_image : CastMetric::capture_other;
    capture->trace->batch({{CastMetric::capture}, {outcome}});
  }
  if (capture->request.cast && status && status.intValue == SCFrameStatusIdle) {
    std::lock_guard media_lock(capture->mutex);
    capture->last_idle = obtained;
  }
  if (complete)
    capture->enqueue(pixel, CMSampleBufferGetPresentationTimeStamp(sample), 0, obtained,
                     hdrshot::mac_cast::display_time(attachment));
  if (status && ((_started && status.intValue == SCFrameStatusSuspended) ||
      (capture->request.cast && (status.intValue == SCFrameStatusBlank ||
       status.intValue == SCFrameStatusStopped || status.intValue == SCFrameStatusSuspended)))) {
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
  if (request.cast) {
    auto* filter = mac_cast::protected_filter(display, content->first);
    if (!filter || !mac_cast::can_capture(display.displayID))
      return FilterLookup::failure(RecordingFailure{
          recording_error(ErrorCode::capture_failed, "window_exclusion"), {}});
    return FilterLookup::success({display, filter});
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
  // Cast capture has no unfiltered fallback. Bind the scope only after
  // SCStream accepted the filter excluding this entire application.
  const auto cast_scope = request.cast && request.scope_gate ? request.scope_gate->scope : 0;
  if (protected_windows && protected_windows->mark_ready(cast_scope))
    post(RecordingProtectionReady{protected_windows->generation});
}

void Capture::drain_protection() {
  if (protected_windows) post(RecordingProtectionDrained{protected_windows->generation});
}

SCStreamConfiguration* capture_configuration(const ResolvedRecording& mode, CGRect source_rect) {
  SCStreamConfiguration* config;
  if (hdr(mode)) {
    config = [SCStreamConfiguration streamConfigurationWithPreset:
        SCStreamConfigurationPresetCaptureHDRScreenshotCanonicalDisplay];
    config.captureDynamicRange = SCCaptureDynamicRangeHDRCanonicalDisplay;
    config.colorSpaceName = kCGColorSpaceExtendedDisplayP3;
    config.shouldBeOpaque = YES;
  } else {
    const bool sdr_709 = mode.format.sdr_gamut == RecordingSdrGamut::bt709;
    config = sdr_709
        ? [SCStreamConfiguration streamConfigurationWithPreset:SCStreamConfigurationPresetCaptureHDRStreamCanonicalDisplay]
        : [SCStreamConfiguration new];
    config.colorSpaceName = sdr_709 ? kCGColorSpaceExtendedLinearSRGB : kCGColorSpaceLinearDisplayP3;
  }
  config.pixelFormat = kCVPixelFormatType_64RGBAHalf;
  const auto area = mode.selection.local_pixels;
  config.sourceRect = source_rect;
  config.scalesToFit = NO;
  config.width = static_cast<size_t>(area.width);
  config.height = static_cast<size_t>(area.height);
  config.showsCursor = YES;
  config.minimumFrameInterval = CMTimeMake(1, static_cast<int>(mode.format.frame_rate));
  config.queueDepth = 6;
  config.capturesAudio = NO;
  return config;
}

// Idle SCK callbacks carry no new image. Use the running stream's whole-app
// exclusion and exact capture geometry. One ticket is current. A timeout
// allows a retry, with at most two unanswered calls across this capture.
// Late replies only free their slot. Live frames and audio never wait.
void Capture::request_cast_frame(RecordingClock::time_point now) {
  if (now < next_cast_snapshot || !admission.can_request(mac_cast::host_time()) ||
      !request.scope_gate || !active_filter || !active_stream ||
      !protected_windows || !protected_cast(protected_windows->generation) || !cast_current(encoder_plan)) return;
  std::uint64_t primary;
  {
    std::lock_guard lock(mutex);
    if (active_snapshot && now >= snapshot_deadline) active_snapshot = 0;
    if (active_snapshot || !pending.empty() || !in_flight.empty() || !encoded_samples.empty()) return;
    if (encoder_plan.moonlight && refresh_allowed(encoder_plan, now) &&
        current_image(encoder_plan, mac_cast::host_time())) return;
    primary = primary_sequence;
  }
  if (!mac_cast::can_capture(active_display.displayID)) {
    cast_screen_lost();
    return;
  }
  auto config = capture_configuration(request.resolved, active_rect);
  if (!snapshot_gate) {
    snapshot_gate = std::make_shared<CaptureCallbackGate>();
    snapshot_gate->capture = weak_from_this();
  }
  const auto gate = snapshot_gate;
  CastSnapshot shot{0, request.attempt, request.scope_gate->scope,
      protected_windows->generation, encoder_plan, active_display.displayID, active_rect,
      reinterpret_cast<std::uintptr_t>((__bridge void*)active_filter), config.width, config.height,
      config.pixelFormat, mac_cast::host_time(), primary};
  if (!mac_cast::host_stamp(shot.requested) || CMTimeCompare(shot.requested, admission.lower) < 0) return;
  {
    std::lock_guard lock(mutex);
    if (boundary || cast_closed || !pending.empty() || !request.scope_gate->open() ||
        primary_sequence != primary || request.cast->video_plan().revision != shot.plan.revision) return;
    shot.sequence = reserve_snapshot(now);
    if (!shot.sequence) return;
    next_cast_snapshot = now + 500ms;
  }
  [SCScreenshotManager captureSampleBufferWithFilter:active_filter configuration:config
      completionHandler:^(CMSampleBufferRef sample, NSError* error) {
        const auto obtained = mac_cast::host_time();
        gate->receive([&](Capture& capture) { capture.receive_cast_frame(shot, error ? nullptr : sample, obtained); });
      }];
}

void Capture::request_current_frame(const RecordingPauseCommand& command) {
  if (!active_filter) return;
  if (!snapshot_gate) {
    snapshot_gate = std::make_shared<CaptureCallbackGate>();
    snapshot_gate->capture = weak_from_this();
  }
  const auto gate = snapshot_gate;
  const auto sequence = command.sequence;
  const bool cast = bool(request.cast);
  const auto plan = cast ? request.cast->video_plan() : CastVideoPlan{};
  std::uint64_t ticket{};
  if (cast) {
    std::lock_guard lock(mutex);
    if (boundary || cast_closed || !pending.empty() || first_accepted) return;
    ticket = reserve_snapshot(command.at);
    if (!ticket) return;
  }
  const auto requested = mac_cast::host_time();
  auto config = capture_configuration(request.resolved, active_rect);
  [SCScreenshotManager captureSampleBufferWithFilter:active_filter configuration:config
      completionHandler:^(CMSampleBufferRef sample, NSError* error) {
        const auto obtained = mac_cast::host_time();
        gate->receive([&](Capture& capture) {
          if (sequence == startup_snapshot_sequence) {
            {
              std::lock_guard lock(capture.mutex);
              if (cast && !capture.finish_snapshot(ticket)) return;
              capture.startup_snapshot_in_flight = false;
            }
            if (error || !sample)
              capture.post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = "startup_snapshot_output",
                  .native_code = error ? std::optional{error.code} : std::nullopt});
            capture.condition.notify_one();
          }
          if (error || !sample) return;
          if (cast && (capture.request.cast->video_plan().generation != plan.generation ||
              !mac_cast::host_stamp(requested) || CMTimeCompare(obtained, requested) < 0 ||
              CMTimeCompare(CMTimeSubtract(obtained, requested), CMTimeMake(1, 1)) >= 0 ||
              !CMSampleBufferDataIsReady(sample))) return;
          auto pixel = CMSampleBufferGetImageBuffer(sample);
          if (pixel) {
            NSDictionary* attachment = [(__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false) firstObject];
            if (cast) {
              NSNumber* status = attachment[SCStreamFrameInfoStatus];
              if ((status && (![status isKindOfClass:NSNumber.class] || status.intValue != SCFrameStatusComplete)) ||
                  CVPixelBufferGetWidth(pixel) != config.width || CVPixelBufferGetHeight(pixel) != config.height ||
                  CVPixelBufferGetPixelFormatType(pixel) != config.pixelFormat ||
                  !mac_cast::captured_between(pts(sample), mac_cast::display_time(attachment),
                                              obtained, requested, obtained)) return;
            }
            capture.enqueue(pixel, pts(sample), sequence, obtained, mac_cast::display_time(attachment));
          }
        });
      }];
}

RecordingEvent Capture::record() {
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);
  if (!inputs || !request.scope_gate || !request.scope_gate->open() ||
      !valid_video_white(request.resolved.format, request.resolved.cast_settings) ||
      request.output_directory.empty() != bool(request.cast) ||
      (request.resolved.target == RecordingTarget::cast) != bool(request.cast))
    return RecordingFailure{recording_error(ErrorCode::invalid_input, "current_format"), {}};
  auto native_filter = make_filter();
  if (!native_filter) return std::move(native_filter.error());
  auto [display, filter] = std::move(native_filter.value());
  if (!filter)
    return RecordingFailure{recording_error(ErrorCode::capture_failed, "display_filter"), {}};
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);

  const auto& intent = request.resolved;
  auto query = resolve_mode({request.capability_query, intent.selection, intent.format, {},
                             intent.target, intent.cast_settings});
  if (!query) return RecordingFailure{query.error(), {}};
  if (query.value().selection != intent.selection || query.value().format != intent.format ||
      query.value().target != intent.target || query.value().cast_settings != intent.cast_settings ||
      (intent.target == RecordingTarget::cast && intent.chroma != RecordingChroma::yuv420))
    return RecordingFailure{recording_error(ErrorCode::invalid_input, "current_format"), {}};
  if (intent.chroma == RecordingChroma::yuv420 && query.value().chroma == RecordingChroma::yuv444) {
    query.value().chroma = RecordingChroma::yuv420;
    query.value().fallback = intent.fallback;
  }
  query.value().audio = intent.audio;
  request.resolved = query.value();
  if (auto stopped = stopped_before_begin()) return std::move(*stopped);
  if (request.cast && !configure_cast())
    return RecordingFailure{recording_error(ErrorCode::unsupported_encoding, "hevc_open"), {}};

  QString path;
  if (!request.cast) {
    auto prepared = file.prepare(files, request.output_directory);
    if (!prepared) return RecordingFailure{prepared.error(), {}};
    path = std::move(prepared.value());
  }
  NSError* error = nil;
  audio.emplace(request.attempt.value, recording_audio_rate, audio_limits);
  if (!request.cast && (!pcm.open(path) || !writer.open_video_source(file_url(path), &error)))
    return RecordingFailure{recording_error(ErrorCode::path_not_writable, "writer_open", error), {}};
  std::unique_ptr<MetalConverter> converter;
  const auto open = [&](const ResolvedRecording& mode) -> std::optional<Error> {
    auto candidate = std::make_unique<MetalConverter>();
    NSError* setup_error = nil;
    if (!candidate->open(mode, &setup_error))
      return recording_error(ErrorCode::capture_failed, "metal_setup", setup_error);
    auto status = make_encoder(mode, &Capture::encoded, this, &encoder, bool(request.cast));
    if (!status && request.cast) status = configure_encoder();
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
  auto config = capture_configuration(request.resolved, active_rect);
  auto queue = dispatch_queue_create("dev.hdrshot.recording.frames", DISPATCH_QUEUE_SERIAL);
  HdrShotRecordingSource* observer = nil;
  SCStream* stream = nil;
  const auto configure_stream = [&](SCContentFilter* candidate) -> std::optional<RecordingFailure> {
    observer = [[HdrShotRecordingSource alloc] initWithCapture:this];
    stream = [[SCStream alloc] initWithFilter:candidate configuration:config delegate:observer];
    NSError* stream_error = nil;
    if (![stream addStreamOutput:observer type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&stream_error])
      return RecordingFailure{recording_error(ErrorCode::capture_failed, "stream_output", stream_error), {}};
    return std::nullopt;
  };
  const auto remove_outputs = [&] {
    [observer detach];
    NSError* problem = nil;
    if (![stream removeStreamOutput:observer type:SCStreamOutputTypeScreen error:&problem])
      post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "stream_output_remove",
                              .native_code = problem ? std::optional{problem.code} : std::nullopt});
  };
  if (auto failure = configure_stream(filter)) return *failure;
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
  if (!request.cast && retry_without_exclusions()) {
    if (auto stopped = stopped_before_begin()) return std::move(*stopped);
    if (auto* fallback = display_filter(display, {})) {
      post(RecordingDiagnostic{.kind = DiagnosticKind::fault, .reason = "stream_start",
                                .native_code = (*started).code});
      remove_outputs();
      {
        std::lock_guard lock(mutex);
        for (const auto& item : pending) CFRelease(item.pixel);
        pending.clear();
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
    process_pending(*converter);
    active_stream = nil;
  } else if (started && *started) {
    post(RecordingDiagnostic{.kind = DiagnosticKind::fatal, .reason = "stream_start",
                              .native_code = (*started).code, .error_code = ErrorCode::capture_failed});
  }

  {
    std::lock_guard lock(mutex);
    audio_ingress = false;
  }
  inputs->stop_producer();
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
  const auto flush = encoder ? complete_frames(kCMTimeInvalid) : noErr;
  if (flush)
    post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "hevc_drain", .native_code = flush});
  if (request.cast) {
    std::lock_guard lock(mutex);
    if (failure) return RecordingFailure{*failure, {}};
    if (interruption) return RecordingFailure{interruption->error, {}};
    return RecordingCancelled{};
  }
  process_encoded(true);

  return finish_recording(path, flush);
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

  if (!audio || !timeline.origin())
    return RecordingFailure{recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity"), {}};
  // No ingress survives this point. Alternate the two finite snapshots with
  // disk submissions to free space for any pending tail, then close the store.
  bool drained = false;
  timeline.stop(*raw_stop);
  for (size_t pass = 0; !audio_stalled && pass <= 2 * (max_audio_packets + 2); ++pass) {
    {
      std::lock_guard lock(mutex);
      raw_stop = cutoff().value_or(*raw_stop);
      timeline.stop(*raw_stop);
    }
    drain_audio_ingress(raw_stop);
    drained = std::ranges::all_of(audio_inputs, [](const auto& lane) {
      return lane.queue.empty() && !lane.pending;
    });
    if (drained) {
      advance_audio(*raw_stop, *raw_stop, GapReason::final);
      feed_audio(*raw_stop, true);
      break;
    }
    if (!service_audio(*raw_stop, *raw_stop, true)) break;
  }
  if (!drained && !audio_stalled) audio_failure();
  audio->seal(request.attempt.value);
  if (!pcm.drain() && !audio_stalled) audio_failure();

  const auto sealed = writer.seal_video_source(timeline.elapsed(*raw_stop));
  if (!sealed) return RecordingFailure{recording_error(ErrorCode::path_not_writable,
      "writer_finish", writer.writer.error), {}};

  auto recoverable = pcm.frames();
  bool video_only = false;
  auto movie = path;
  for (;;) {
    std::optional<RecordingMoviePlan> plan;
    std::uint64_t version{};
    {
      std::lock_guard lock(mutex);
      if (auto result = stopped_without_frames()) return std::move(*result);
      if (failure) return RecordingFailure{*failure, {}};
      const auto latest = cutoff();
      if (!latest) return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim"), {}};
      version = last_public_stop_version;
      if (!audio_stalled && audio->target_frames(timeline, *latest) > pcm.frames()) {
        audio_stalled = true;
        if (!interruption) interruption = RecordingInterruption{{},
            recording_error(ErrorCode::state_inconsistent, "recording_audio_continuity")};
      }
      if (!video_only) plan = recording_movie_plan(timeline, &*audio, *latest, recoverable);
      if (!plan && audio_stalled) {
        // There is no positive common prefix. The source is a real video,
        // which is recoverable only after applying the same cut and verifying it.
        video_only = true;
        plan = recording_movie_plan(timeline, nullptr, *latest);
      }
      if (!plan) return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim_duration"), {}};
    }

    if (movie != path) file.discard_trimmed(movie);
    movie = path;
    RecordingRemuxResult result{};
    MediaTime duration{};
    @autoreleasepool {
      if (plan->needs_remux(*sealed)) {
        movie = file.prepare_trimmed_path();
        result = remux_recording_prefix(file_url(path), file_url(movie), *plan, pcm);
      }
      if (!result.failure) {
        auto expected = mode;
        expected.audio = plan->used_audio;
        duration = verify(file_url(movie), expected);
      }
    }

    std::optional<RecordingInterruption> retained_issue;
    {
      std::lock_guard lock(mutex);
      if (auto stopped = stopped_without_frames()) return std::move(*stopped);
      if (failure) return RecordingFailure{*failure, {}};
      const auto latest = cutoff();
      if (!latest) return RecordingFailure{recording_error(ErrorCode::capture_failed, "mp4_trim"), {}};
      // A new stop version can be identical on the source clock. Reuse only
      // an exactly matching plan, including layout and all source cut points.
      if (version != last_public_stop_version || *latest != *raw_stop) {
        const auto current = video_only ? recording_movie_plan(timeline, nullptr, *latest) :
            recording_movie_plan(timeline, &*audio, *latest, recoverable);
        if (current != plan) continue;
      }
      if (result.failure) {
        if (!interruption) interruption = *result.failure;
        if (!plan->frames) return RecordingFailure{result.failure->error, {}};
        audio_stalled = true;
        if (result.committed_frames && result.committed_frames < plan->frames)
          recoverable = result.committed_frames;
        else
          video_only = true;
        continue;
      }
      if (duration <= 0ns || std::chrono::abs(duration - plan->duration) > 1667ns)
        return RecordingFailure{recording_error(ErrorCode::capture_failed,
            movie == path ? "mp4_verify" : "mp4_trim_duration"), {}};
      // Linearize publication here. No stop can replace this validated
      // candidate once the exclusive native rename has been authorized.
      retained_issue = interruption;
      publishing = true;
    }
    flush_audio_diagnostics(plan->frames);
    auto published = file.publish(movie);
    if (!published) {
      auto retained = published.error();
      retained.verified_duration = duration;
      return retained;
    }
    return RecordingReceipt{mode, duration, std::move(published.value()), retained_issue, plan->used_audio};
  }
}

void Capture::run() {
  @autoreleasepool {
    auto outcome = record();
    if (inputs) inputs->stop_producer();
    if (!std::holds_alternative<RecordingReceipt>(outcome)) {
      std::lock_guard lock(mutex);
      close_cast();
      expire_startup(RecordingClock::now());
      if (auto stopped = stopped_without_frames()) outcome = std::move(*stopped);
    }
    flush_audio_diagnostics(request.cast ? cast_audio_end : pcm.frames());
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
    if (inputs) inputs->wait_for_retirement();
  }
}

class MacRecordingPort final : public RecordingPort {
 public:
  using Resolver = std::function<ResolveResult(RecordingQuery)>;
  MacRecordingPort(FileStorePort& files, WindowLookup windows, Resolver resolve = resolve_mode,
                   mac_inputs::Backend backend = mac_inputs::native_backend())
      : resolve_(std::move(resolve)), backend_(std::move(backend)), files_(files), windows_(std::move(windows)),
        capabilities_(dispatch_queue_create("dev.hdrshot.recording.capability", DISPATCH_QUEUE_SERIAL)) {}

  RecordingPortCapabilities capabilities() const override {
    return {{true, true}, true, static_cast<bool>(windows_)};
  }

  ~MacRecordingPort() override {
    for (auto& query : queries_) if (query.cancelled) query.cancelled->store(true);
    if (inputs_) inputs_->stop_producer();
  }

  void prepare_audio_scope(const std::shared_ptr<RecordingScopeGate>& gate) override {
    (void)controls_for(gate);
  }

  bool set_audio_source(RecordingSourceCommand command, SourceHandler handler) override {
    if (!command.scope_gate || !command.scope_gate->open() || command.scope_gate->scope != command.scope ||
        !command.scope || (!inputs_ && command.attempt)) return false;
    auto controls = controls_for(command.scope_gate);
    return controls && controls->command(std::move(command), std::move(handler));
  }

  bool close_audio_scope(RecordingAudioScope scope, SourceReleased done) override {
    if (inputs_ && inputs_->scope() == scope) {
      auto released = released_;
      inputs_->close([released, done = std::move(done)] {
        released->store(true);
        if (done) done();
      });
    } else if (done) {
      done();
    }
    return true;
  }

  bool set_paused(RecordingPauseCommand command) override {
    auto active = active_.lock();
    return active && active->set_paused(command);
  }

  void resolve(RecordingQuery query, ResolveCompletion complete) override {
    auto& current = queries_[query.target == RecordingTarget::cast ? 1 : 0];
    if (current.cancelled) current.cancelled->store(true);
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    current = {query.id, cancelled};
    const auto resolve = resolve_;
    dispatch_async(capabilities_, ^{
      @autoreleasepool {
        if (cancelled->load()) return;
        auto result = resolve(query);
        dispatch_async(dispatch_get_main_queue(), ^{
          if (!cancelled->load()) complete(query.id, result);
        });
      }
    });
  }

  void cancel_resolve(OperationId id) override {
    for (auto& query : queries_) if (query.id == id && query.cancelled) query.cancelled->store(true);
  }

  void start(RecordingRequest request, EventHandler events) override {
    __block auto capture = std::make_shared<Capture>(std::move(request), std::move(events), files_, windows_);
    active_ = capture;
    if (auto controls = controls_for(capture->request.scope_gate)) {
      if (!capture->bind_inputs(controls)) capture->inputs.reset();
    }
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
  struct Query {
    OperationId id{};
    std::shared_ptr<std::atomic_bool> cancelled;
  };

  std::shared_ptr<mac_inputs::Inputs> controls_for(const std::shared_ptr<RecordingScopeGate>& gate) {
    if (!gate || !gate->scope || !gate->open()) return {};
    if (inputs_ && inputs_->scope() != gate->scope) {
      if (!released_->load()) return {};
      inputs_.reset();
    }
    if (!inputs_) {
      released_ = std::make_shared<std::atomic_bool>(false);
      inputs_ = std::make_shared<mac_inputs::Inputs>(gate, backend_);
      inputs_->observe();
    }
    return inputs_;
  }

  Resolver resolve_;
  mac_inputs::Backend backend_;
  std::array<Query, 2> queries_{};
  std::shared_ptr<mac_inputs::Inputs> inputs_;
  std::shared_ptr<std::atomic_bool> released_;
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

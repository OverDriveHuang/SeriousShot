#include "platform/macos/macos_recording_writer.hpp"
#include "platform/macos/macos_recording_audio.hpp"
#include "platform/macos/macos_recording_port.hpp"
#include "test_support.hpp"

#import <AudioToolbox/AudioToolbox.h>
#import <VideoToolbox/VideoToolbox.h>

#include <QString>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <numbers>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace hdrshot {

struct RecordingAudioStoreTestAccess {
  // Only inspect handles after drain or while the one producer is idle
  // with no outstanding batch.
  static std::FILE*& handle(RecordingAudioStore& store, std::size_t i) {
    return store.files_[i].file_;
  }

  static off_t bytes(RecordingAudioStore& store, std::size_t i) {
    auto file = handle(store, i);
    if (!file) return 0;
    struct stat info{};
    HDRSHOT_CHECK(fstat(fileno(file), &info) == 0 && info.st_nlink == 0 &&
                  (info.st_mode & 0777) == 0600 && (fcntl(fileno(file), F_GETFD) & FD_CLOEXEC));
    return info.st_size;
  }
};

}  // namespace hdrshot

namespace {

namespace media = hdrshot::recording_media;
using namespace std::chrono_literals;
using StoreAccess = hdrshot::RecordingAudioStoreTestAccess;
constexpr int rate = 48'000;
const CMTime origin = CMClockGetTime(CMClockGetHostTimeClock());
constexpr std::int64_t late_start = 479'520;
constexpr std::int64_t earlier_stop = 479'760;
constexpr std::int64_t normal_stop = 480'000;

CMTime source_pts(std::int64_t frame) { return CMTimeAdd(origin, CMTimeMake(frame, rate)); }

id compressed_frame(std::uint8_t gray = 127, bool hdr = false) {
  __block id output = nil;
  VTCompressionSessionRef encoder = nullptr;
  const auto status = VTCompressionSessionCreate(nullptr, 320, 180, kCMVideoCodecType_HEVC,
      (__bridge CFDictionaryRef)@{(__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES},
      nullptr, nullptr, nullptr, nullptr, &encoder);
  HDRSHOT_CHECK(status == noErr && encoder);
  id encoder_owner = CFBridgingRelease(encoder);
  HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AllowFrameReordering,
                                    kCFBooleanFalse) == noErr);
  const auto primaries = hdr ? kCVImageBufferColorPrimaries_ITU_R_2020 : kCVImageBufferColorPrimaries_ITU_R_709_2;
  const auto transfer = hdr ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ : kCVImageBufferTransferFunction_sRGB;
  const auto matrix = hdr ? kCVImageBufferYCbCrMatrix_ITU_R_2020 : kCVImageBufferYCbCrMatrix_ITU_R_709_2;
  if (hdr) HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_ProfileLevel,
                                             kVTProfileLevel_HEVC_Main10_AutoLevel) == noErr);
  HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_ColorPrimaries, primaries) == noErr);
  HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_TransferFunction, transfer) == noErr);
  HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_YCbCrMatrix, matrix) == noErr);
  CVPixelBufferRef pixel = nullptr;
  const auto format = hdr ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_32BGRA;
  HDRSHOT_CHECK(CVPixelBufferCreate(nullptr, 320, 180, format,
                                  (__bridge CFDictionaryRef)@{}, &pixel) == kCVReturnSuccess);
  id pixel_owner = CFBridgingRelease(pixel);
  HDRSHOT_CHECK(CVPixelBufferLockBaseAddress(pixel, 0) == kCVReturnSuccess);
  if (hdr) {
    for (std::size_t i = 0; i < 2; ++i) {
      auto* row = static_cast<std::uint16_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, i));
      const auto words = CVPixelBufferGetBytesPerRowOfPlane(pixel, i) * CVPixelBufferGetHeightOfPlane(pixel, i) / 2;
      std::fill_n(row, words, static_cast<std::uint16_t>(i ? (512 << 6) : (gray << 8)));
    }
  } else {
    std::memset(CVPixelBufferGetBaseAddress(pixel), gray, CVPixelBufferGetBytesPerRow(pixel) * 180);
  }
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  CVBufferSetAttachment(pixel, kCVImageBufferColorPrimariesKey, primaries, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferTransferFunctionKey, transfer, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferYCbCrMatrixKey, matrix, kCVAttachmentMode_ShouldPropagate);
  HDRSHOT_CHECK(VTCompressionSessionEncodeFrameWithOutputHandler(encoder, pixel, kCMTimeZero,
      CMTimeMake(1, 10), nullptr, nullptr, ^(OSStatus error, VTEncodeInfoFlags, CMSampleBufferRef sample) {
        if (!error && sample) output = (__bridge id)sample;
      }) == noErr);
  HDRSHOT_CHECK(VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid) == noErr);
  VTCompressionSessionInvalidate(encoder);
  HDRSHOT_CHECK(encoder_owner && pixel_owner && output);
  return output;
}

void send_video_at(hdrshot::Writer& writer, id fixture, CMTime start) {
  CMSampleBufferRef sample = nullptr;
  const CMSampleTimingInfo timing{CMTimeMake(1, 10), start, start};
  HDRSHOT_CHECK(CMSampleBufferCreateCopyWithNewTiming(nullptr, (__bridge CMSampleBufferRef)fixture,
                                                       1, &timing, &sample) == noErr);
  id sample_owner = CFBridgingRelease(sample);
  writer.receive((__bridge CMSampleBufferRef)sample_owner);
  HDRSHOT_CHECK(!writer.failed);
}

void send_video(hdrshot::Writer& writer, id fixture, std::int64_t at) {
  send_video_at(writer, fixture, source_pts(at));
}

float tone(double frequency, std::int64_t frame) {
  return static_cast<float>(std::sin(2 * std::numbers::pi * frequency * static_cast<double>(frame) / rate));
}

media::Batch pcm(std::span<const media::Track> tracks, std::int64_t begin, std::int64_t end,
                 bool duplicate_mix = false) {
  media::Batch batch{static_cast<media::FrameIndex>(begin), static_cast<std::size_t>(end - begin),
                     {}, std::vector<std::vector<float>>(tracks.size())};
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const auto track = tracks[i];
    auto& samples = batch.interleaved[i];
    samples.reserve(batch.frame_count * track.channels);
    for (auto frame = begin; frame < end; ++frame) {
      const auto tail = frame < late_start ? 0 : (frame < earlier_stop ? 1 : (frame < normal_stop ? 2 : 3));
      for (unsigned channel = 0; channel < track.channels; ++channel) {
        auto system = (channel == 0 ? .25F : .125F) * tone(440, frame);
        auto mic = .125F * tone(880, frame);
        if (tail) {
          system += .24F * tone(1200 + 400 * tail, frame);
          mic += .24F * tone(2400 + 400 * tail, frame);
        }
        if (duplicate_mix || track.kind == media::TrackKind::mix)
          samples.push_back(.75F * (system + mic));
        else
          samples.push_back(track.kind == media::TrackKind::system ? system : mic);
      }
    }
  }
  return batch;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

std::vector<float> decode(AVURLAsset* asset, AVAssetTrack* track, unsigned channels) {
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:@{
      AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMIsFloatKey: @YES,
      AVLinearPCMBitDepthKey: @32, AVLinearPCMIsNonInterleaved: @NO}];
  HDRSHOT_CHECK([reader canAddOutput:output]);
  [reader addOutput:output];
  HDRSHOT_CHECK([reader startReading]);
  std::vector<float> samples;
  while (auto sample = [output copyNextSampleBuffer]) {
    id sample_owner = CFBridgingRelease(sample);
    auto buffer = CMSampleBufferGetDataBuffer((__bridge CMSampleBufferRef)sample_owner);
    if (!buffer) continue;
    const auto count = static_cast<std::size_t>(CMSampleBufferGetNumSamples(sample)) * channels;
    const auto old_size = samples.size();
    HDRSHOT_CHECK(CMTimeCompare(hdrshot::pts(sample),
        CMTimeMake(static_cast<std::int64_t>(old_size / channels), rate)) == 0);
    samples.resize(old_size + count);
    HDRSHOT_CHECK(CMBlockBufferCopyDataBytes(buffer, 0, count * sizeof(float),
                                           samples.data() + old_size) == noErr);
  }
  HDRSHOT_CHECK(reader.status == AVAssetReaderStatusCompleted);
  return samples;
}

double amplitude(const std::vector<float>& pcm, unsigned channels, unsigned channel,
                 std::int64_t from, std::int64_t to, double frequency) {
  double cosine = 0;
  double sine = 0;
  for (auto frame = from; frame < to; ++frame) {
    const double value = pcm.at(static_cast<std::size_t>(frame) * channels + channel);
    const auto phase = 2 * std::numbers::pi * frequency * static_cast<double>(frame) / rate;
    cosine += value * std::cos(phase);
    sine += value * std::sin(phase);
  }
  return 2 * std::hypot(cosine, sine) / static_cast<double>(to - from);
}

bool has_expected_sources(const std::vector<float>& samples, const media::Track& track,
                          std::int64_t start, std::int64_t end) {
  for (unsigned channel = 0; channel < track.channels; ++channel) {
    const bool system = amplitude(samples, track.channels, channel, start, end, 440) > .035;
    const bool mic = amplitude(samples, track.channels, channel, start, end, 880) > .035;
    if (system != (track.kind != media::TrackKind::microphone) ||
        mic != (track.kind != media::TrackKind::system)) return false;
  }
  return true;
}

bool check_movie(NSURL* url, std::span<const media::Track> tracks, std::int64_t end,
                 std::int64_t video_ticks) {
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
  auto videos = [asset tracksWithMediaType:AVMediaTypeVideo];
  auto audios = [asset tracksWithMediaType:AVMediaTypeAudio];
  HDRSHOT_CHECK(videos.count == 1 && audios.count == tracks.size());
  const auto video = videos.firstObject;
  HDRSHOT_CHECK(video.naturalTimeScale == hdrshot::track_scale);
  HDRSHOT_CHECK(CMTimeCompare(video.timeRange.duration, CMTimeMake(video_ticks, hdrshot::track_scale)) == 0);
  if (tracks.size() == 3) {
    AVMediaSelectionGroup* group =
        [asset mediaSelectionGroupForMediaCharacteristic:AVMediaCharacteristicAudible];
    HDRSHOT_CHECK(group.options.count == 3 && [group.defaultOption.displayName hasPrefix:@"Mix"]);
  }
  bool source_identity = true;
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const auto spec = tracks[i];
    auto track = audios[i];
    auto format = (__bridge CMAudioFormatDescriptionRef)track.formatDescriptions.firstObject;
    const auto asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format);
    auto titles = [AVMetadataItem metadataItemsFromArray:track.metadata
                                         filteredByIdentifier:@"uiso/titl"];
    HDRSHOT_CHECK(titles.count == 1 && titles.firstObject.stringValue.UTF8String == spec.name);
    HDRSHOT_CHECK(track.enabled == spec.is_default && asbd && asbd->mFormatID == kAudioFormatMPEG4AAC);
    HDRSHOT_CHECK(track.naturalTimeScale == rate &&
                  CMTimeCompare(track.timeRange.duration, CMTimeMake(end, rate)) == 0);
    HDRSHOT_CHECK(asbd->mSampleRate == rate && asbd->mChannelsPerFrame == spec.channels);
    const auto samples = decode(asset, track, spec.channels);
    HDRSHOT_CHECK(samples.size() == static_cast<std::size_t>(end) * spec.channels);
    if (end < rate / 10) continue;
    source_identity &= has_expected_sources(samples, spec, 0, rate / 10);
    source_identity &= has_expected_sources(samples, spec, end - rate / 10, end);
    if (spec.kind == media::TrackKind::system) {
      const auto left = amplitude(samples, spec.channels, 0, 0, rate / 10, 440);
      const auto right = amplitude(samples, spec.channels, 1, 0, rate / 10, 440);
      HDRSHOT_CHECK_NEAR(left / right, 2.0, .15);
      if (end > late_start)
        HDRSHOT_CHECK(amplitude(samples, spec.channels, 0, late_start, earlier_stop, 1600) > .10);
      if (end == normal_stop)
        HDRSHOT_CHECK(amplitude(samples, spec.channels, 0, earlier_stop, normal_stop, 2000) > .10);
    }
    if (spec.kind == media::TrackKind::microphone && end > late_start) {
      HDRSHOT_CHECK(amplitude(samples, spec.channels, 0, late_start, earlier_stop, 2800) > .10);
      if (end == normal_stop)
        HDRSHOT_CHECK(amplitude(samples, spec.channels, 0, earlier_stop, normal_stop, 3200) > .10);
    }
  }
  return source_identity;
}

#pragma clang diagnostic pop

NSURL* output_path(NSURL* folder, NSString* name) {
  return [folder URLByAppendingPathComponent:[name stringByAppendingPathExtension:@"mp4"]];
}

hdrshot::ResolvedRecording mode_for(hdrshot::RecordingAudioSelection used) {
  return {{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}}, {hdrshot::RecordingRange::sdr},
          hdrshot::RecordingChroma::yuv420, {}, used};
}

void feed(hdrshot::RecordingAudioStore& store, media::Audio& audio, const media::Timeline& line,
          media::Time through) {
  const auto deadline = hdrshot::RecordingClock::now() + 8s;
  for (;;) {
    HDRSHOT_CHECK(store.advance_silence(audio.advance_silent_through(line, through)));
    while (!store.writable()) {
      HDRSHOT_CHECK(!store.failure() && hdrshot::RecordingClock::now() < deadline);
      std::this_thread::sleep_for(100us);
    }
    auto batch = audio.pull(line, through, 997);
    if (!batch) break;
    HDRSHOT_CHECK(store.append(std::move(*batch)));
  }
  HDRSHOT_CHECK(!audio.missing_sample() && store.submitted() == audio.next_frame());
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct VideoSamples {
  NSData* configuration;
  std::vector<std::vector<std::uint8_t>> packets;
};

VideoSamples read_video(NSURL* url, std::int64_t ticks) {
  auto asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
  auto track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  HDRSHOT_CHECK(track && track.naturalTimeScale == hdrshot::track_scale);
  const auto format = (__bridge CMVideoFormatDescriptionRef)track.formatDescriptions.firstObject;
  HDRSHOT_CHECK(format && CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC);
  const auto extensions = (__bridge NSDictionary*)CMFormatDescriptionGetExtensions(format);
  NSDictionary* atoms = extensions[(__bridge NSString*)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
  VideoSamples data{atoms[@"hvcC"], {}};
  HDRSHOT_CHECK(data.configuration.length > 23);
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  HDRSHOT_CHECK([reader canAddOutput:output]);
  [reader addOutput:output];
  HDRSHOT_CHECK([reader startReading]);
  auto expected = kCMTimeZero;
  while (auto sample = [output copyNextSampleBuffer]) {
    id owner = CFBridgingRelease(sample);
    if (!CMSampleBufferGetNumSamples(sample)) continue;
    const auto duration = CMSampleBufferGetDuration(sample);
    HDRSHOT_CHECK(owner && CMTIME_IS_NUMERIC(duration) && duration.value > 0 &&
                  CMTimeCompare(expected, hdrshot::pts(sample)) == 0);
    expected = CMTimeAdd(expected, duration);
    auto buffer = CMSampleBufferGetDataBuffer(sample);
    HDRSHOT_CHECK(buffer && CMBlockBufferGetDataLength(buffer));
    auto& packet = data.packets.emplace_back(CMBlockBufferGetDataLength(buffer));
    HDRSHOT_CHECK(CMBlockBufferCopyDataBytes(buffer, 0, packet.size(), packet.data()) == noErr);
  }
  HDRSHOT_CHECK(reader.status == AVAssetReaderStatusCompleted &&
                CMTimeCompare(expected, CMTimeMake(ticks, hdrshot::track_scale)) == 0);
  return data;
}

void check_dynamic_movie(NSURL* url, hdrshot::RecordingAudioSelection used, std::int64_t frames,
                         bool silent = false) {
  auto asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
  auto tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
  const bool both = used.system && used.microphone;
  HDRSHOT_CHECK(tracks.count == (both ? 3u : (used.system || used.microphone ? 1u : 0u)));
  if (both) {
    auto group = [asset mediaSelectionGroupForMediaCharacteristic:AVMediaCharacteristicAudible];
    HDRSHOT_CHECK(group.options.count == 3 && [group.defaultOption.displayName hasPrefix:@"Mix"]);
  }
  for (NSUInteger i = 0; i < tracks.count; ++i) {
    @autoreleasepool {
      const bool mix = both && i == 0;
      const bool system = used.system && i == (both ? 1u : 0u);
      NSString* name = mix ? @"Mix" : system ? @"System" : @"Microphone";
      const auto channels = mix || system ? 2u : 1u;
      auto track = tracks[i];
      auto titles = [AVMetadataItem metadataItemsFromArray:track.metadata filteredByIdentifier:@"uiso/titl"];
      HDRSHOT_CHECK(titles.count == 1 && [titles.firstObject.stringValue isEqualToString:name]);
      HDRSHOT_CHECK(track.enabled == (i == 0) && track.naturalTimeScale == rate &&
                    CMTimeCompare(track.timeRange.start, kCMTimeZero) == 0 &&
                    CMTimeCompare(track.timeRange.duration, CMTimeMake(frames, rate)) == 0);
      auto samples = decode(asset, track, channels);
      HDRSHOT_CHECK(samples.size() == static_cast<std::size_t>(frames) * channels);
      if (silent) {
        HDRSHOT_CHECK(std::ranges::all_of(samples, [](float x) { return std::abs(x) < .001f; }));
        continue;
      }
      // Independent effective-time oracle. Check every complete 100 ms
      // window, including both sides of each transition and the file tail.
      constexpr auto window = rate / 10;
      for (auto frame = 0LL; frame + window <= frames; frame += window) {
        const bool speaker = (system || mix) && frame >= 10 * rate && frame < 20 * rate;
        const bool mic = !system && frame >= 20 * rate && frame < 30 * rate;
        for (unsigned channel = 0; channel < channels; ++channel) {
          const auto left = amplitude(samples, channels, channel, frame, frame + window, 400);
          const auto mono = amplitude(samples, channels, channel, frame, frame + window, 900);
          HDRSHOT_CHECK_NEAR(left, speaker ? (channel ? .15 : .30) : 0., speaker ? .04 : .02);
          HDRSHOT_CHECK_NEAR(mono, mic ? .30 : 0., mic ? .04 : .02);
        }
      }
    }
  }
}

void hdr_pause_reopen(NSURL* folder) {
  using namespace hdrshot;
  const auto t0 = media_time(origin).value();
  const auto video = output_path(folder, @"hdr-source");
  const auto target = output_path(folder, @"hdr-cut");
  id frame = compressed_frame(145, true);
  Writer source;
  RecordingAudioStore store;
  media::Timeline line;
  media::Audio audio(47, rate, {3 * rate, 8});
  HDRSHOT_CHECK(line.start(t0) && line.pause(t0 + 1s, t0 + 1s) && line.resume(t0 + 1500ms, t0 + 1500ms));
  HDRSHOT_CHECK(source.open_video_source(video, nullptr) && store.open(QString::fromNSString(video.path)));
  for (int i = 0; i < 240; ++i) send_video(source, frame, i * (rate / 120));
  // Distinct pre-T0, paused, and post-revision markers. The microphone
  // spans the pause and the system source is explicitly closed and reopened.
  const auto insert = [&](media::Source lane, std::uint64_t generation, int begin_ms, int end_ms) {
    const auto begin = t0 + std::chrono::milliseconds(begin_ms);
    const auto end = t0 + std::chrono::milliseconds(end_ms);
    const bool system = lane == media::Source::system;
    media::PcmBlock data{{begin, end}, {}, {}, generation};
    for (int i = begin_ms * 48; i < end_ms * 48; ++i) {
      const auto frequency = i < 0 ? 1800 : i >= 2250 * 48 ? 2300 :
          i >= 1000 * 48 && i < 1500 * 48 ? 1300 : system ? 400 : 900;
      data.interleaved.push_back(.25F * tone(frequency, i));
      if (system) data.interleaved.push_back(.125F * tone(frequency, i));
    }
    HDRSHOT_CHECK(audio.activate(47, lane, generation, begin) &&
                  audio.push_recovering(47, lane, line, std::move(data)) == media::PushResult::accepted &&
                  audio.close(47, lane, generation, end));
  };
  insert(media::Source::system, 1, -100, 1050);
  insert(media::Source::microphone, 1, 500, 2500);
  insert(media::Source::system, 3, 1750, 2500);
  HDRSHOT_CHECK(line.stop(t0 + 2500ms));
  for (const auto lane : {media::Source::system, media::Source::microphone})
    HDRSHOT_CHECK(!audio.advance_gaps(47, lane, line, t0 + 2500ms, t0 + 2500ms, media::GapReason::final));
  feed(store, audio, line, t0 + 2500ms);
  HDRSHOT_CHECK(store.drain() && store.frames() == 2 * rate);
  HDRSHOT_CHECK(source.seal_video_source(2s) == 2s && line.stop(t0 + 2250ms));
  const auto plan = recording_movie_plan(line, &audio, t0 + 2500ms, store.frames());
  HDRSHOT_CHECK(plan && plan->duration == 1750ms && plan->source_cutoff == t0 + 2250ms && plan->frames == 84000);
  HDRSHOT_CHECK(!remux_recording_prefix(video, target, *plan, store).failure);
  auto mode = mode_for({true, true});
  mode.format.range = RecordingRange::hdr;
  HDRSHOT_CHECK(verified_recording_duration(target, mode) == 1750ms &&
                verified_recording_duration(target, mode_for({true, true})) == 0ns);
  const auto original = read_video(video, 1'200'000);
  const auto data = read_video(target, 1'050'000);
  HDRSHOT_CHECK([original.configuration isEqualToData:data.configuration] &&
                original.packets.size() == 240 && data.packets.size() == 210 &&
                std::equal(data.packets.begin(), data.packets.end(), original.packets.begin()));
  auto asset = [AVURLAsset URLAssetWithURL:target options:nil];
  auto tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
  HDRSHOT_CHECK(tracks.count == 3);
  for (NSUInteger i = 0; i < tracks.count; ++i) {
    const auto channels = i == 2 ? 1u : 2u;
    auto samples = decode(asset, tracks[i], channels);
    HDRSHOT_CHECK(samples.size() == 84000 * channels);
    for (int at = 0; at < 84000; at += 2400) {
      const auto level = [&](int hz) { return amplitude(samples, channels, 0, at, at + 2400, hz); };
      const bool sys = i != 2 && (at < 48000 || at >= 60000);
      const bool mic = i != 1 && at >= 24000;
      HDRSHOT_CHECK_NEAR(level(400), sys ? .25 : 0., sys ? .04 : .02);
      HDRSHOT_CHECK_NEAR(level(900), mic ? .25 : 0., mic ? .04 : .02);
      HDRSHOT_CHECK(level(1300) < .02 && level(1800) < .02 && level(2300) < .02);
    }
  }
}

#pragma clang diagnostic pop

void dynamic_tracks_and_earlier_stops(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto video = output_path(folder, @"dynamic-source");
  const auto t0 = media_time(origin).value();
  media::Timeline line;
  media::Audio audio(42, rate, {10 * rate, 8});
  RecordingAudioStore store;
  Writer source;
  HDRSHOT_CHECK(line.start(t0) && store.open(QString::fromNSString(video.path)) &&
                source.open_video_source(video, nullptr));
  send_video(source, fixture, 0);
  HDRSHOT_CHECK(CMTimeCompare(source.first, origin) == 0);
  feed(store, audio, line, t0 + 10s);
  HDRSHOT_CHECK(store.frames() == 10 * rate && !StoreAccess::handle(store, 0) && !StoreAccess::handle(store, 1));
  const auto sys = media::Source::system;
  const auto mic = media::Source::microphone;
  media::PcmBlock speakers{{t0 + 10s, t0 + 20s}, {}, {}, 1};
  media::PcmBlock microphone{{t0 + 20s, t0 + 30s}, {}, {}, 3};
  for (int i = 0; i < 10 * rate; ++i) {
    speakers.interleaved.push_back(.30F * tone(400, i));
    speakers.interleaved.push_back(.15F * tone(400, i));
    microphone.interleaved.push_back(.30F * tone(900, i));
  }
  HDRSHOT_CHECK(audio.activate(42, sys, 1, t0 + 10s) &&
                audio.push(42, sys, line, std::move(speakers)) == media::PushResult::accepted &&
                audio.close(42, sys, 1, t0 + 20s) && audio.activate(42, mic, 3, t0 + 20s) &&
                audio.push(42, mic, line, std::move(microphone)) == media::PushResult::accepted &&
                audio.close(42, mic, 3, t0 + 30s) && line.stop(t0 + 40s));
  for (const auto lane : {sys, mic})
    HDRSHOT_CHECK(!audio.advance_gaps(42, lane, line, t0 + 40s, t0 + 40s, media::GapReason::final));
  for (int i = 1; i < 40; ++i) send_video(source, i == 30 ? compressed_frame(30) : fixture, i * rate);
  feed(store, audio, line, t0 + 40s);
  HDRSHOT_CHECK(audio.seal(42) && store.drain() && !store.writable() && store.frames() == 40 * rate);
  HDRSHOT_CHECK(StoreAccess::bytes(store, 0) == 3'840'000 && StoreAccess::bytes(store, 1) == 1'920'000);
  HDRSHOT_CHECK(source.seal_video_source(40s) == 40s && verified_recording_duration(video, mode_for({})) == 40s);
  const auto original = read_video(video, 24'000'000);
  HDRSHOT_CHECK(original.packets.size() == 40);
  const auto candidate = [&](NSString* name, media::Time cutoff, RecordingAudioSelection used,
                             std::int64_t frames, std::int64_t ticks) {
    @autoreleasepool {
      const auto plan = recording_movie_plan(line, &audio, t0 + cutoff, store.frames());
      HDRSHOT_CHECK(plan && plan->used_audio == used && plan->needs_remux(40s) &&
                    plan->duration == cutoff && plan->frames == static_cast<media::FrameIndex>(frames));
      const auto url = output_path(folder, name);
      const auto result = remux_recording_prefix(video, url, *plan, store);
      HDRSHOT_CHECK(!result.failure && result.committed_frames == plan->frames);
      HDRSHOT_CHECK(std::chrono::abs(verified_recording_duration(url, mode_for(used)) - cutoff) <= 1667ns);
      HDRSHOT_CHECK(verified_recording_duration(url, mode_for({!used.system, used.microphone})) == 0ns);
      auto wrong = mode_for(used);
      wrong.format.range = RecordingRange::hdr;
      HDRSHOT_CHECK(verified_recording_duration(url, wrong) == 0ns);
      const auto data = read_video(url, ticks);
      HDRSHOT_CHECK([data.configuration isEqualToData:original.configuration] &&
                    data.packets.size() == static_cast<std::size_t>((ticks + 599999) / 600000) &&
                    std::equal(data.packets.begin(), data.packets.end(), original.packets.begin()));
      check_dynamic_movie(url, used, frames);
    }
  };
  candidate(@"dynamic-40", 40s, {true, true}, 1'920'000, 24'000'000);
  candidate(@"dynamic-20", 20s, {true, false}, 960'000, 12'000'000);
  candidate(@"dynamic-15", 15s, {true, false}, 720'000, 9'000'000);
  candidate(@"dynamic-10-plus-ns", 10s + 1ns, {true, false}, 480'001, 6'000'000);
  candidate(@"dynamic-10", 10s, {}, 0, 6'000'000);
  candidate(@"dynamic-5", 5s, {}, 0, 3'000'000);

  // Preserve the complete frames of a physically truncated second source.
  auto full = recording_movie_plan(line, &audio, t0 + 40s).value();
  HDRSHOT_CHECK(ftruncate(fileno(StoreAccess::handle(store, 1)), 480'002) == 0);
  const auto failed = remux_recording_prefix(video, output_path(folder, @"short"), full, store);
  HDRSHOT_CHECK(failed.failure && failed.failure->source == RecordingAudioSource::microphone &&
                failed.failure->error.safe_context.at("operation") == "pcm_short" &&
                failed.committed_frames == 1'080'000 && store.frames() == failed.committed_frames);
  const auto recovery = recording_movie_plan(line, &audio, t0 + 40s, failed.committed_frames);
  HDRSHOT_CHECK(recovery && recovery->duration == 22500ms);
  candidate(@"dynamic-recovered", recovery->duration, {true, true}, 1'080'000, 13'500'000);
}

void still_with_late_empty_mic(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto t0 = media_time(origin).value();
  const auto video = output_path(folder, @"still-source");
  Writer source;
  media::Timeline line;
  media::Audio audio(43, rate, {rate, 8});
  RecordingAudioStore store;
  HDRSHOT_CHECK(source.open_video_source(video, nullptr) && store.open(QString::fromNSString(video.path)));
  send_video(source, fixture, 0);
  const auto sys = media::Source::system;
  const auto mic = media::Source::microphone;
  HDRSHOT_CHECK(audio.activate(43, sys, 1, t0 - 1s) && audio.close(43, sys, 1, t0) &&
                line.start(t0) && line.pause(t0 + 2s, t0 + 2s) &&
                audio.activate(43, sys, 3, t0 + 2s) && audio.close(43, sys, 3, t0 + 3s) &&
                line.resume(t0 + 4s, t0 + 4s));
  const auto pause = recording_movie_plan(line, &audio, t0 + 3s);
  HDRSHOT_CHECK(pause && pause->duration == 2s && !pause->frames && !pause->needs_remux(2s));
  feed(store, audio, line, t0 + 121s);
  HDRSHOT_CHECK(store.frames() == 119 * rate && !StoreAccess::handle(store, 0) && !StoreAccess::handle(store, 1));
  HDRSHOT_CHECK(audio.activate(43, mic, 1, t0 + 121s) && line.stop(t0 + 122s) &&
                audio.advance_gaps(43, mic, line, t0 + 122s, t0 + 122s, media::GapReason::final));
  feed(store, audio, line, t0 + 122s);
  HDRSHOT_CHECK(store.drain() && StoreAccess::bytes(store, 0) == 0 &&
                StoreAccess::bytes(store, 1) == 192'000 && store.frames() == 120 * rate);
  auto sealed = source.seal_video_source(line.elapsed(t0 + 122s));
  HDRSHOT_CHECK(sealed && *sealed == 120s && verified_recording_duration(video, mode_for({})) == 120s);
  const auto cut = recording_movie_plan(line, &audio, t0 + 122s, 119 * rate + 4801);
  HDRSHOT_CHECK(cut && cut->source_cutoff == t0 + 121s + 100'020'833ns &&
                cut->duration == 119s + 100'020'833ns && cut->frames == 119 * rate + 4801);
  const auto plan = recording_movie_plan(line, &audio, t0 + 122s, store.frames());
  HDRSHOT_CHECK(plan && plan->needs_remux(*sealed) && !plan->used_audio.system && plan->used_audio.microphone);
  const auto url = output_path(folder, @"still-late-mic");
  auto result = remux_recording_prefix(video, url, *plan, store);
  HDRSHOT_CHECK(!result.failure && result.committed_frames == 120 * rate);
  HDRSHOT_CHECK(verified_recording_duration(url, mode_for({false, true})) == 120s);
  HDRSHOT_CHECK(verified_recording_duration(url, mode_for({true, false})) == 0ns);
  HDRSHOT_CHECK(read_video(url, 72'000'000).packets.size() == 1);
  check_dynamic_movie(url, {false, true}, 120 * rate, true);
  // An actual stop in the paused interval discards the resumed microphone.
  const auto earlier = output_path(folder, @"still-pause");
  HDRSHOT_CHECK(!remux_recording_prefix(video, earlier, *pause, store).failure);
  HDRSHOT_CHECK(verified_recording_duration(earlier, mode_for({})) == 2s);
}

void source_tick_boundaries(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto t0 = media_time(origin).value();
  media::Timeline line;
  HDRSHOT_CHECK(line.start(t0) && !recording_movie_plan(line, nullptr, t0 + 833ns));
  for (const auto delta : {833ns, 834ns, 1s + 0ns}) {
    const auto url = output_path(folder, [NSString stringWithFormat:@"source-%lld", delta.count()]);
    Writer out;
    HDRSHOT_CHECK(out.open_video_source(url, nullptr));
    send_video(out, fixture, 0);
    send_video_at(out, fixture, CMTimeAdd(origin, core_media_time(400ns)));
    if (delta == 1s) {
      send_video_at(out, fixture, CMTimeAdd(origin, core_media_time(900ms)));
      send_video_at(out, fixture, CMTimeAdd(origin, core_media_time(1s - 833ns)));
    }
    const auto end = out.seal_video_source(delta);
    if (delta == 833ns) {
      HDRSHOT_CHECK(!end);
      continue;
    }
    HDRSHOT_CHECK(end == delta && !out.tail);
    const auto packets = read_video(url, delta == 1s ? 600000 : 1);
    HDRSHOT_CHECK(packets.packets.size() == (delta == 1s ? 2u : 1u));
  }
  // A stop earlier than a packet already submitted for compression must
  // shorten the final video physically, regardless of an empty audio layout.
  Writer out;
  RecordingAudioStore empty;
  const auto video = output_path(folder, @"crossed-source");
  HDRSHOT_CHECK(!out.open_video_source(nil, nullptr) && verified_recording_duration(nil, mode_for({})) == 0ns);
  HDRSHOT_CHECK(out.open_video_source(video, nullptr));
  for (int i = 0; i < 4; ++i) send_video(out, fixture, i * rate);
  HDRSHOT_CHECK(!out.flush_final_video(CMTimeMakeWithEpoch(4, 1, 1)));
  const auto sealed = out.seal_video_source(1500ms);
  HDRSHOT_CHECK(sealed == 3s);
  const auto cut = recording_movie_plan(line, nullptr, t0 + 1500ms);
  HDRSHOT_CHECK(cut && cut->needs_remux(*sealed));
  const auto earlier = output_path(folder, @"crossed-rebuilt");
  HDRSHOT_CHECK(!remux_recording_prefix(video, earlier, *cut, empty).failure);
  HDRSHOT_CHECK(read_video(earlier, 900000).packets.size() == 2);
  HDRSHOT_CHECK(verified_recording_duration(earlier, mode_for({})) == 1500ms);
  const auto outside = recording_movie_plan(line, nullptr, t0 + 4s);
  HDRSHOT_CHECK(outside && remux_recording_prefix(video, output_path(folder, @"overshoot"),
                                                  *outside, empty).failure);
}

media::Batch storage_batch(media::FrameIndex first, std::size_t count, std::uint8_t mask) {
  // Deliberately invalid Mix, and non-zero disabled inputs. The store must
  // retain only the selected lanes and reconstruct the mix on each read.
  media::Batch batch{first, count, {}, {std::vector<float>(2 * count, -5.f), {}, {}}};
  for (std::size_t i = 0; i < count; ++i) {
    batch.interleaved[1].insert(batch.interleaved[1].end(), {.75F, -.25F});
    batch.interleaved[2].push_back(.75F);
  }
  batch.active_mask = mask;
  batch.source_generation = {mask & 1u, mask & 2u};
  return batch;
}

void sparse_store_rebuild(NSURL* folder) {
  using namespace hdrshot;
  RecordingAudioStore store;
  HDRSHOT_CHECK(store.open(QString::fromNSString(output_path(folder, @"sparse").path)));
  HDRSHOT_CHECK(store.advance_silence(3) && !store.advance_silence(2));
  HDRSHOT_CHECK(!store.append(storage_batch(4, 1, 1)) && !store.append(storage_batch(3, 1025, 1)));
  auto invalid = storage_batch(3, 1, 1);
  invalid.interleaved[1][0] = NAN;
  HDRSHOT_CHECK(!store.append(std::move(invalid)) && store.submitted() == 3);
  HDRSHOT_CHECK(store.append(storage_batch(3, 4, 1)) && store.append(storage_batch(7, 2, 3)) &&
                store.append(storage_batch(9, 3, 2)) && store.advance_silence(17) &&
                store.append(storage_batch(17, 2, 1)) && store.advance_silence(22));
  HDRSHOT_CHECK(!store.rewind({true, true}) && store.drain() && store.frames() == 22 &&
                StoreAccess::bytes(store, 0) == 64 && StoreAccess::bytes(store, 1) == 20);
  HDRSHOT_CHECK(!store.advance_silence(23) && !store.append(storage_batch(22, 1, 1)));
  for (const auto count : {1u, 5u, 22u}) {
    HDRSHOT_CHECK(store.rewind({true, true}) && !store.read(23) && !store.read(0));
    for (std::size_t i = 0; i < 22; i += count) {
      auto batch = store.read(std::min<std::size_t>(count, 22 - i));
      HDRSHOT_CHECK(batch && batch->first_frame == i);
      for (std::size_t j = 0; j < batch->frame_count; ++j) {
        const auto t = i + j;
        const bool sys = (3 <= t && t < 9) || (17 <= t && t < 19);
        const bool mic = 7 <= t && t < 12;
        const auto& data = batch->interleaved;
        HDRSHOT_CHECK(data[1][2*j] == (sys ? .75F : 0.F) &&
                      data[1][2*j + 1] == (sys ? -.25F : 0.F) &&
                      data[2][j] == (mic ? .75F : 0.F));
        HDRSHOT_CHECK(data[0][2*j] == (sys && mic ? 1.F : sys || mic ? .75F : 0.F));
        HDRSHOT_CHECK_NEAR(data[0][2*j + 1], sys && mic ? 1.F / 3.F : sys ? -.25F : mic ? .75F : 0.F, 1e-6);
      }
    }
    HDRSHOT_CHECK(!store.read(1));
  }
  // Truncate after rewinding so that the actual read must detect EOF.
  HDRSHOT_CHECK(store.rewind({true, true}) && store.read(7));
  HDRSHOT_CHECK(ftruncate(fileno(StoreAccess::handle(store, 1)), 0) == 0);
  HDRSHOT_CHECK(!store.read(5) && store.failure() && store.frames() == 7);
  HDRSHOT_CHECK(store.rewind({true, false}) && store.read(7) && !store.read(1));
  store.close();
  HDRSHOT_CHECK(!store.writable() && !store.frames() && !store.submitted());
}

struct ShortWrite {
  std::FILE* original{};
  dispatch_semaphore_t entered = dispatch_semaphore_create(0);
  dispatch_semaphore_t resume = dispatch_semaphore_create(0);
  bool wrote_half{};
  bool delayed_success{};

  static int write(void* opaque, const char* buf, int n) {
    auto& fault = *static_cast<ShortWrite*>(opaque);
    if (!fault.wrote_half) {
      dispatch_semaphore_signal(fault.entered);
      if (!dispatch_semaphore_wait(fault.resume, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) {
        if (fault.delayed_success)
          return static_cast<int>(::write(fileno(fault.original), buf, static_cast<std::size_t>(n)));
        fault.wrote_half = true;
        return static_cast<int>(::write(fileno(fault.original), buf, static_cast<std::size_t>(n / 2)));
      }
    }
    errno = ENOSPC;
    return -1;
  }
};

void storage_failures_keep_prefix(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto t0 = media_time(origin).value();
  const auto video = output_path(folder, @"fault-source");
  Writer source;
  HDRSHOT_CHECK(source.open_video_source(video, nullptr));
  send_video(source, fixture, 0);
  media::Timeline line;
  media::Audio audio(44, rate, {rate, 8});
  HDRSHOT_CHECK(line.start(t0) && audio.activate(44, media::Source::system, 1, t0) &&
                audio.activate(44, media::Source::microphone, 1, t0) && line.stop(t0 + 1s));
  RecordingAudioStore missing;
  const auto path = QString::fromNSString(video.path);
  HDRSHOT_CHECK(missing.open(QString::fromNSString(folder.path) + QStringLiteral("/absent/movie.mp4")) &&
                missing.append(storage_batch(0, 480, 3)) && !missing.drain());
  auto problem = missing.failure();
  HDRSHOT_CHECK(problem && problem->source == RecordingAudioSource::system && !missing.frames() &&
                problem->error.safe_context.at("operation") == "pcm_open" &&
                problem->error.safe_context.at("nativeDomain") == "POSIX" &&
                problem->error.safe_context.at("nativeCode") == std::to_string(ENOENT));
  HDRSHOT_CHECK(!recording_movie_plan(line, &audio, t0 + 1s, missing.frames()));
  const auto fallback = recording_movie_plan(line, nullptr, t0 + 1s);
  HDRSHOT_CHECK(fallback && !fallback->needs_remux(1s) && source.seal_video_source(1s) == 1s &&
                verified_recording_duration(video, mode_for({})) == 1s);
  RecordingAudioStore wrong_folder;
  HDRSHOT_CHECK(wrong_folder.open(path + QStringLiteral("/absent/movie.mp4")) &&
                wrong_folder.append(storage_batch(0, 480, 2)) && !wrong_folder.drain());
  const auto not_directory = wrong_folder.failure();
  HDRSHOT_CHECK(not_directory && not_directory->source == RecordingAudioSource::microphone &&
                not_directory->error.safe_context.at("nativeCode") == std::to_string(ENOTDIR));

  ShortWrite fault;
  RecordingAudioStore store;
  HDRSHOT_CHECK(store.open(path) && store.append(storage_batch(0, 480, 3)));
  const auto deadline = RecordingClock::now() + 2s;
  while (!store.frames() && RecordingClock::now() < deadline) std::this_thread::sleep_for(100us);
  HDRSHOT_CHECK(store.frames() == 480);
  auto& file = StoreAccess::handle(store, 1);
  fault.original = file;
  auto wrapper = fwopen(&fault, ShortWrite::write);
  HDRSHOT_CHECK(wrapper && std::setvbuf(wrapper, nullptr, _IONBF, 0) == 0);
  file = wrapper;
  HDRSHOT_CHECK(store.append(storage_batch(480, 480, 3)) &&
                !dispatch_semaphore_wait(fault.entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
  // Backpressure includes the in-flight batch. No code on the media thread
  // waits for the held write or mistakes success on the first lane for a pair.
  while (store.writable() && store.submitted() < 50 * 480)
    HDRSHOT_CHECK(store.append(storage_batch(store.submitted(), 480, 3)));
  const bool bounded = store.submitted() == 49 * 480 && !store.writable() && store.frames() == 480;
  dispatch_semaphore_signal(fault.resume);
  const auto drained = store.drain();
  file = fault.original;
  std::fclose(wrapper);
  problem = store.failure();
  HDRSHOT_CHECK(bounded && !drained && fault.wrote_half && store.frames() == 480 && problem &&
                problem->source == RecordingAudioSource::microphone &&
                problem->error.code == ErrorCode::storage_full &&
                problem->error.safe_context.at("operation") == "pcm_write" &&
                problem->error.safe_context.at("nativeCode") == std::to_string(ENOSPC));
  HDRSHOT_CHECK(StoreAccess::bytes(store, 0) == 960 * 8 && StoreAccess::bytes(store, 1) == 720 * 4);
  const auto prefix = recording_movie_plan(line, &audio, t0 + 1s, store.frames());
  HDRSHOT_CHECK(prefix && prefix->duration == 10ms && prefix->frames == 480);
  const auto output = output_path(folder, @"short-write-recovered");
  HDRSHOT_CHECK(!remux_recording_prefix(video, output, *prefix, store).failure &&
                verified_recording_duration(output, mode_for({true, true})) == 10ms);
  auto previous = [NSData dataWithContentsOfURL:output];
  const auto occupied = remux_recording_prefix(video, output, *prefix, store);
  HDRSHOT_CHECK(occupied.failure && occupied.failure->error.code == ErrorCode::path_already_exists);
  const auto& detail = occupied.failure->error.safe_context;
  std::printf("occupied target rejected at %s, %s %s\n", detail.at("operation").c_str(),
              detail.at("nativeDomain").c_str(), detail.at("nativeCode").c_str());
  HDRSHOT_CHECK(detail.at("operation") == "writer_start" || detail.at("operation") == "writer_open");
  HDRSHOT_CHECK(detail.at("nativeDomain") == AVFoundationErrorDomain.UTF8String);
  HDRSHOT_CHECK(detail.at("nativeCode") == std::to_string(AVErrorFileAlreadyExists));
  HDRSHOT_CHECK([previous isEqualToData:[NSData dataWithContentsOfURL:output]]);
  HDRSHOT_CHECK(verified_recording_duration(output, mode_for({true, true})) == 10ms);
}

void stalled_and_rejected_batches(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto path = QString::fromNSString(folder.path) + QStringLiteral("/faults.mp4");
  ShortWrite fault;
  fault.delayed_success = true;
  RecordingAudioStore blocked;
  HDRSHOT_CHECK(blocked.open(path) && blocked.append(storage_batch(0, 1024, 3)));
  const auto deadline = RecordingClock::now() + 2s;
  while (!blocked.frames() && RecordingClock::now() < deadline) std::this_thread::sleep_for(100us);
  HDRSHOT_CHECK(blocked.frames() == 1024);
  auto& file = StoreAccess::handle(blocked, 0);
  fault.original = file;
  auto wrapper = fwopen(&fault, ShortWrite::write);
  HDRSHOT_CHECK(wrapper && std::setvbuf(wrapper, nullptr, _IONBF, 0) == 0);
  file = wrapper;
  HDRSHOT_CHECK(blocked.append(storage_batch(1024, 1024, 3)) &&
                !dispatch_semaphore_wait(fault.entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
  const auto stalled = blocked.failure(RecordingClock::now() + 8s);
  dispatch_semaphore_signal(fault.resume);
  const auto complete = blocked.drain();
  file = fault.original;
  std::fclose(wrapper);
  HDRSHOT_CHECK(stalled && stalled->source == RecordingAudioSource::system &&
                stalled->error.safe_context.at("reason") == "recording_media_stalled" &&
                !stalled->error.safe_context.contains("nativeCode") && !complete &&
                blocked.frames() == 1024 && blocked.submitted() == 2048);
  HDRSHOT_CHECK(StoreAccess::bytes(blocked, 0) == 2048 * 8 && StoreAccess::bytes(blocked, 1) == 1024 * 4);
  HDRSHOT_CHECK(blocked.rewind({true, true}) && blocked.read(1024) && !blocked.read(1));

  // Inject a malformed floating-point sample into the actual file after
  // drain. AVAssetWriter must never see an invalid AAC input or its suffix.
  RecordingAudioStore audio_file;
  media::Timeline line;
  media::Audio audio(45, rate, {rate, 8});
  const auto t0 = media_time(origin).value();
  HDRSHOT_CHECK(audio_file.open(path) && line.start(t0) &&
                audio.activate(45, media::Source::system, 1, t0) && line.stop(t0 + 200ms));
  for (std::size_t i = 0; i < 9600; i += 960)
    HDRSHOT_CHECK(audio_file.append(storage_batch(i, 960, 1)));
  HDRSHOT_CHECK(audio_file.drain());
  const auto bad = std::numeric_limits<float>::quiet_NaN();
  const auto descriptor = fileno(StoreAccess::handle(audio_file, 0));
  HDRSHOT_CHECK(pwrite(descriptor, &bad, sizeof(bad), 4100 * 8) == sizeof(bad));
  const auto video = output_path(folder, @"aac-source");
  Writer source;
  HDRSHOT_CHECK(source.open_video_source(video, nullptr));
  send_video(source, fixture, 0);
  HDRSHOT_CHECK(source.seal_video_source(200ms) == 200ms);
  const auto full = recording_movie_plan(line, &audio, t0 + 200ms);
  HDRSHOT_CHECK(full && full->frames == 9600);
  const auto rejected = remux_recording_prefix(video, output_path(folder, @"aac-rejected"), *full, audio_file);
  HDRSHOT_CHECK(rejected.failure && rejected.failure->source == RecordingAudioSource::system &&
                rejected.failure->error.code == ErrorCode::capture_failed &&
                rejected.failure->error.safe_context.at("operation") == "aac_write" &&
                rejected.committed_frames == 4096);
  const auto prefix = recording_movie_plan(line, &audio, t0 + 200ms, rejected.committed_frames);
  HDRSHOT_CHECK(prefix && prefix->duration == 85'333'333ns && prefix->frames == 4096);
  const auto output = output_path(folder, @"aac-recovered");
  HDRSHOT_CHECK(!remux_recording_prefix(video, output, *prefix, audio_file).failure &&
                verified_recording_duration(output, mode_for({true, false})) == 85'333'333ns);
  HDRSHOT_CHECK(read_video(output, 51200).packets.size() == 1);
}

void sub_sample_source(NSURL* folder, id fixture) {
  using namespace hdrshot;
  const auto video = output_path(folder, @"subsample-source");
  const auto t0 = media_time(origin).value();
  media::Timeline line;
  media::Audio audio(46, rate, {rate, 8});
  RecordingAudioStore store;
  Writer source;
  HDRSHOT_CHECK(store.open(QString::fromNSString(video.path)) && source.open_video_source(video, nullptr) &&
                line.start(t0) && audio.activate(46, media::Source::microphone, 7, t0 + 10us) &&
                audio.close(46, media::Source::microphone, 7, t0 + 10us + 1ns) && line.stop(t0 + 1s));
  send_video(source, fixture, 0);
  HDRSHOT_CHECK(source.seal_video_source(1s) == 1s);
  audio.advance_gaps(46, media::Source::microphone, line, t0 + 1s, t0 + 1s, media::GapReason::final);
  feed(store, audio, line, t0 + 1s);
  HDRSHOT_CHECK(store.drain() && !StoreAccess::handle(store, 1) && store.frames() == rate);
  const auto plan = recording_movie_plan(line, &audio, t0 + 1s, store.frames());
  HDRSHOT_CHECK(plan && plan->used_audio.microphone && plan->frames == rate);
  const auto output = output_path(folder, @"subsample-mic");
  HDRSHOT_CHECK(!remux_recording_prefix(video, output, *plan, store).failure);
  check_dynamic_movie(output, {false, true}, rate, true);
}

struct Clip {
  bool duplicate_mix{};
  std::optional<CMTime> cutoff;
  std::optional<CMTime> video_cutoff;
  std::optional<std::int64_t> video_ticks;
  std::optional<std::int64_t> submitted_frames;
  std::optional<media::FrameIndex> claimed_frames;
  bool reject{};
};

void record(NSURL* url, id fixture, media::Selection sources, std::int64_t end, Clip clip = {}) {
  media::Audio layout(1, sources, rate, {rate, 2});
  const auto tracks = layout.tracks();
  hdrshot::Writer writer;
  NSError* error = nil;
  HDRSHOT_CHECK(writer.open(url, &error, tracks));
  constexpr int interval = 4800;
  const auto submitted = clip.submitted_frames.value_or(end);
  for (std::int64_t frame = 0; frame < end; frame += interval) {
    send_video(writer, fixture, frame);
    if (!tracks.empty() && frame < submitted) {
      const auto next = frame + interval;
      const auto through = next >= end ? submitted : std::min(next, submitted);
      if (frame < late_start && late_start < through) {
        HDRSHOT_CHECK(writer.append_audio(pcm(tracks, frame, late_start, clip.duplicate_mix)));
        HDRSHOT_CHECK(writer.append_audio(pcm(tracks, late_start, through, clip.duplicate_mix)));
      } else {
        HDRSHOT_CHECK(writer.append_audio(pcm(tracks, frame, through, clip.duplicate_mix)));
      }
    }
  }
  const auto cutoff = clip.cutoff.value_or(CMTimeMake(end, rate));
  const auto host_end = CMTimeAdd(origin, clip.video_cutoff.value_or(cutoff));
  const auto frames = clip.claimed_frames.value_or(static_cast<media::FrameIndex>(end));
  const bool finished = tracks.empty() ? writer.finish(host_end) :
      writer.finish(host_end, hdrshot::Writer::AudioCutoff{cutoff, frames});
  if (clip.reject) {
    HDRSHOT_CHECK(!finished);
    return;
  }
  HDRSHOT_CHECK(finished);
  const auto video_ticks = clip.video_ticks.value_or(CMTimeConvertScale(CMTimeSubtract(host_end, origin),
      hdrshot::track_scale, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value);
  HDRSHOT_CHECK(check_movie(url, tracks, end, video_ticks) != clip.duplicate_mix);
}

struct VideoMarker {
  std::int64_t ns;
  id frame;
};

void video_tick_clip(NSURL* folder, NSString* name, std::span<const VideoMarker> markers,
                     std::int64_t cutoff_ns, std::int64_t audio_frames, bool expect_file,
                     std::int64_t video_ticks = 600000) {
  media::Audio layout(1, {true, true}, rate, {rate, 2});
  const auto tracks = layout.tracks();
  const auto url = output_path(folder, name);
  hdrshot::Writer writer;
  HDRSHOT_CHECK(writer.open(url, nullptr, tracks));
  HDRSHOT_CHECK(!markers.empty() && markers.front().ns == 0);
  const auto origin_ns = [](std::int64_t ns) { return CMTimeMake(ns, 1'000'000'000); };
  send_video_at(writer, markers.front().frame, origin);
  if (audio_frames > 0)
    HDRSHOT_CHECK(writer.append_audio(pcm(tracks, 0, std::min<std::int64_t>(rate / 2, audio_frames))));
  for (const auto& marker : markers.subspan(1))
    send_video_at(writer, marker.frame, CMTimeAdd(origin, origin_ns(marker.ns)));
  if (audio_frames > rate / 2)
    HDRSHOT_CHECK(writer.append_audio(pcm(tracks, rate / 2, audio_frames)));
  const auto cutoff = origin_ns(cutoff_ns);
  const auto target = cutoff_ns == 1'000'000'000 ? rate : 1;
  const bool sealed = writer.finish(CMTimeAdd(origin, cutoff),
                                    {cutoff, static_cast<media::FrameIndex>(target)});
  std::printf("%s: sealed=%d, submitted_pcm=%lld, expected=%d\n", name.UTF8String,
              sealed, static_cast<long long>(audio_frames), expect_file);
  HDRSHOT_CHECK(sealed == expect_file);
  if (expect_file)
    HDRSHOT_CHECK(check_movie(url, tracks, audio_frames, video_ticks));
}

class UnusedFiles final : public hdrshot::FileStorePort {
 public:
  hdrshot::Result<hdrshot::FileReceipt, hdrshot::Error> write(const hdrshot::WriteFileRequest&) override {
    throw std::logic_error("pre-start stop unexpectedly attempted to write a file");
  }
};

void check_stop_ack(bool timeout_owns_earlier_cutoff) {
  using namespace hdrshot;
  using namespace std::chrono_literals;
  struct Delivery {
    std::vector<RecordingEvent> events;
    bool released{};
    bool correct_thread_and_attempt{true};
  };
  auto delivery = std::make_shared<Delivery>();
  UnusedFiles files;
  auto port = make_macos_recording_port(files);
  const SessionId attempt{1};
  const auto now = RecordingClock::now();
  const auto deadline = timeout_owns_earlier_cutoff ? now - 1s : now + 1s;
  port->start({attempt, {}, {}, deadline}, [delivery, attempt](SessionId received, RecordingEvent event) {
    delivery->correct_thread_and_attempt &= received == attempt && NSThread.isMainThread;
    delivery->released |= std::holds_alternative<RecordingReleased>(event);
    delivery->events.push_back(std::move(event));
  });
  port->stop_or_cancel({{2}, RecordingStopReason::user, now, 1});
  if (timeout_owns_earlier_cutoff) {
    port->stop_or_cancel({attempt, RecordingStopReason::startup_timeout, deadline, 0});
    port->stop_or_cancel({attempt, RecordingStopReason::user, now, 1});
  } else {
    port->stop_or_cancel({attempt, RecordingStopReason::user, now, 1});
    port->stop_or_cancel({attempt, RecordingStopReason::user, now, 1});
    port->stop_or_cancel({attempt, RecordingStopReason::interrupted, now - 20ms, 2});
    port->stop_or_cancel({attempt, RecordingStopReason::user, now - 40ms, 1});
    port->stop_or_cancel({attempt, RecordingStopReason::user, now - 10ms, 3});
  }

  const auto limit = now + 2s;
  while (!delivery->released && RecordingClock::now() < limit)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
  HDRSHOT_CHECK(delivery->released && delivery->correct_thread_and_attempt);
  const auto& events = delivery->events;
  if (timeout_owns_earlier_cutoff) {
    HDRSHOT_CHECK(events.size() == 2 && std::holds_alternative<RecordingFailure>(events[0]));
  } else {
    HDRSHOT_CHECK(events.size() == 4 && std::holds_alternative<RecordingCancelled>(events[2]));
    const auto* first = std::get_if<RecordingStopCutoffInstalled>(&events[0]);
    const auto* earlier = std::get_if<RecordingStopCutoffInstalled>(&events[1]);
    HDRSHOT_CHECK(first && first->version == 1 && earlier && earlier->version == 2);
  }
  HDRSHOT_CHECK(std::holds_alternative<RecordingReleased>(events.back()));
}

}  // namespace

int main() {
  @autoreleasepool {
    NSString* requested = NSProcessInfo.processInfo.environment[@"SERIOUSSHOT_WRITER_TEST_OUTPUT"];
    NSURL* folder = [NSURL fileURLWithPath:requested ? requested : [NSTemporaryDirectory()
        stringByAppendingPathComponent:NSUUID.UUID.UUIDString] isDirectory:YES];
    if (![NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:NO
                                                 attributes:nil error:nullptr]) return 1;
    id fixture = compressed_frame();
    const auto result = hdrshot::test::run({
      {"T99 dynamic source history, trimmed HEVC and physically truncated PCM", [&] {
        dynamic_tracks_and_earlier_stops(folder, fixture);
      }},
      {"T99 one 120 s frame, last-second microphone without packets and pause-only source", [&] {
        still_with_late_empty_mic(folder, fixture);
      }},
      {"T99 zero-based video, same-tick collision and physical earlier cutoff", [&] {
        source_tick_boundaries(folder, fixture);
      }},
      {"T99 sparse source ranges, source isolation, clipped Mix and late short read", [&] {
        sparse_store_rebuild(folder);
      }},
      {"T99 first-open failure, bounded writes and partial second lane retain the safe prefix", [&] {
        storage_failures_keep_prefix(folder, fixture);
      }},
      {"T99 stalled lane, delayed success and AAC rejection retain only committed prefixes", [&] {
        stalled_and_rejected_batches(folder, fixture);
      }},
      {"T99 positive activation between grid samples selects a silent track", [&] {
        sub_sample_source(folder, fixture);
      }},
      {"T99 120 fps Main10 PQ, paused interval, reopened source and overlapping tones", [&] {
        hdr_pause_reopen(folder);
      }},
      {"S06 zero, system, microphone and dual AAC tracks", [&] {
        record(output_path(folder, @"zero"), fixture, {}, rate);
        record(output_path(folder, @"system"), fixture, {true, false}, rate);
        record(output_path(folder, @"mic"), fixture, {false, true}, rate);
        record(output_path(folder, @"dual"), fixture, {true, true}, rate);
        media::Audio layout(1, {true, true}, rate, {rate, 2});
        std::vector<media::Track> wrong(layout.tracks().begin(), layout.tracks().end());
        std::swap(wrong[0].is_default, wrong[1].is_default);
        hdrshot::Writer writer;
        HDRSHOT_CHECK(!writer.open(output_path(folder, @"wrong-default"), nullptr, wrong));
      }},
      {"S06 rejects duplicate Mix by independent source readback", [&] {
        record(output_path(folder, @"duplicate-mix"), fixture, {true, true}, rate, {.duplicate_mix = true});
      }},
      {"S08 precut late block at 10 s and 9.995 s", [&] {
        record(output_path(folder, @"stop"), fixture, {true, true}, normal_stop);
        record(output_path(folder, @"earlier-stop"), fixture, {true, true}, earlier_stop);
      }},
      {"S08 refuses to seal a hidden suffix or an unproved tail gap", [&] {
        record(output_path(folder, @"hidden-suffix"), fixture, {true, true}, earlier_stop,
               {.submitted_frames = normal_stop + 480, .reject = true});
        record(output_path(folder, @"tail-gap"), fixture, {true, true}, normal_stop,
               {.submitted_frames = late_start, .reject = true});
      }},
      {"S08 1 GHz host-clock cutoffs and exact 48 kHz ends", [&] {
        HDRSHOT_CHECK(origin.timescale == 1'000'000'000);
        const auto run = [&](NSString* name, std::int64_t frames, CMTime cutoff, std::int64_t ticks) {
          record(output_path(folder, name), fixture, {true, true}, frames,
                 {.cutoff = cutoff, .video_ticks = ticks});
        };
        run(@"host-ns-exact", 479760, CMTimeMake(9'995'000'000, origin.timescale), 5997000);
        run(@"host-ns-plus-1", 479761, CMTimeMake(9'995'000'001, origin.timescale), 5997000);
        run(@"host-ns-before-frame", 479761, CMTimeMake(9'995'020'833, origin.timescale), 5997012);
        run(@"host-ns-after-frame", 479762, CMTimeMake(9'995'020'834, origin.timescale), 5997013);
        run(@"host-exact-frame-1", 479761, CMTimeMake(479761, rate), 5997012);
        run(@"host-exact-frame-2", 479762, CMTimeMake(479762, rate), 5997025);
        run(@"host-exact-frame-3", 479763, CMTimeMake(479763, rate), 5997038);
      }},
      {"S08 one-frame submission and declared-target errors cannot seal", [&] {
        const auto cutoff = CMTimeMake(9'995'000'001, origin.timescale);
        record(output_path(folder, @"host-one-short"), fixture, {true, true}, 479761,
               {.cutoff = cutoff, .submitted_frames = 479760, .reject = true});
        record(output_path(folder, @"host-one-long"), fixture, {true, true}, 479761,
               {.cutoff = cutoff, .submitted_frames = 479762, .reject = true});
        record(output_path(folder, @"host-false-short"), fixture, {true, true}, 479761,
               {.cutoff = cutoff, .submitted_frames = 479760, .claimed_frames = 479760, .reject = true});
        record(output_path(folder, @"host-false-long"), fixture, {true, true}, 479761,
               {.cutoff = cutoff, .submitted_frames = 479762, .claimed_frames = 479762, .reject = true});
        record(output_path(folder, @"host-mismatched-cutoffs"), fixture, {true, true}, 479761,
               {.cutoff = cutoff, .video_cutoff = CMTimeMake(9'995'000'000, origin.timescale), .reject = true});
      }},
      {"S08 one and 833 ns tails share the final HEVC tick", [&] {
        id first = compressed_frame(40);
        id prefix = compressed_frame(100);
        id tail = compressed_frame(180);
        for (const int delta : {1, 833}) {
          const std::array markers{VideoMarker{0, first}, VideoMarker{900'000'000, prefix},
                                   VideoMarker{1'000'000'000 - delta, tail}};
          video_tick_clip(folder, [NSString stringWithFormat:@"video-tail-%d", delta],
                          markers, 1'000'000'000, rate, true);
        }
      }},
      {"S08 an 834 ns or 10 us tail keeps its representable HEVC ticks", [&] {
        id first = compressed_frame(40);
        id prefix = compressed_frame(100);
        id tail = compressed_frame(180);
        for (const int delta : {834, 10000}) {
          const std::array markers{VideoMarker{0, first}, VideoMarker{900'000'000, prefix},
                                   VideoMarker{1'000'000'000 - delta, tail}};
          video_tick_clip(folder, [NSString stringWithFormat:@"video-tail-%d", delta],
                          markers, 1'000'000'000, rate, true);
        }
      }},
      {"S08 consecutive same-tick frames preserve the first representative", [&] {
        id first = compressed_frame(40);
        id prefix = compressed_frame(100);
        id tail = compressed_frame(180);
        id collision = compressed_frame(220);
        const std::array tail_markers{VideoMarker{0, first}, VideoMarker{900'000'000, prefix},
            VideoMarker{999'999'167, tail}, VideoMarker{999'999'500, collision},
            VideoMarker{999'999'999, collision}};
        video_tick_clip(folder, @"video-tail-many", tail_markers, 1'000'000'000, rate, true);
        const std::array internal_markers{VideoMarker{0, first}, VideoMarker{100, collision},
            VideoMarker{800, collision}, VideoMarker{900'000'000, prefix},
            VideoMarker{900'000'833, collision}, VideoMarker{999'999'166, tail}};
        video_tick_clip(folder, @"video-interior-many", internal_markers, 1'000'000'000, rate, true);
      }},
      {"S08 zero representable first frame or missing PCM cannot seal", [&] {
        id first = compressed_frame(40);
        const std::array initial{VideoMarker{0, first}};
        video_tick_clip(folder, @"video-no-first-tick", initial, 833, 1, false);
        video_tick_clip(folder, @"video-first-single-tick", initial, 834, 1, true, 1);
        const std::array collisions{VideoMarker{0, first}, VideoMarker{100, fixture},
                                    VideoMarker{800, fixture}};
        video_tick_clip(folder, @"video-no-first-tick-many", collisions, 833, 1, false);
        video_tick_clip(folder, @"video-no-pcm", initial, 1'000'000'000, 0, false);
      }},
      {"S05 publishes only installed public stop versions before terminal events", [] {
        check_stop_ack(false);
        check_stop_ack(true);
      }},
    });
    if (!requested) [NSFileManager.defaultManager removeItemAtURL:folder error:nullptr];
    return result;
  }
}

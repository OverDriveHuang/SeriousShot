#include "platform/macos/macos_recording_writer.hpp"
#include "platform/macos/macos_recording_port.hpp"
#include "test_support.hpp"

#import <AudioToolbox/AudioToolbox.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>

namespace {

namespace media = hdrshot::recording_media;
constexpr int rate = 48'000;
const CMTime origin = CMClockGetTime(CMClockGetHostTimeClock());
constexpr std::int64_t late_start = 479'520;
constexpr std::int64_t earlier_stop = 479'760;
constexpr std::int64_t normal_stop = 480'000;

CMTime source_pts(std::int64_t frame) { return CMTimeAdd(origin, CMTimeMake(frame, rate)); }

id compressed_frame(std::uint8_t gray = 127) {
  __block id output = nil;
  VTCompressionSessionRef encoder = nullptr;
  const auto status = VTCompressionSessionCreate(nullptr, 320, 180, kCMVideoCodecType_HEVC,
      (__bridge CFDictionaryRef)@{(__bridge NSString*)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES},
      nullptr, nullptr, nullptr, nullptr, &encoder);
  HDRSHOT_CHECK(status == noErr && encoder);
  id encoder_owner = CFBridgingRelease(encoder);
  HDRSHOT_CHECK(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AllowFrameReordering,
                                    kCFBooleanFalse) == noErr);
  CVPixelBufferRef pixel = nullptr;
  HDRSHOT_CHECK(CVPixelBufferCreate(nullptr, 320, 180, kCVPixelFormatType_32BGRA,
                                  (__bridge CFDictionaryRef)@{}, &pixel) == kCVReturnSuccess);
  id pixel_owner = CFBridgingRelease(pixel);
  HDRSHOT_CHECK(CVPixelBufferLockBaseAddress(pixel, 0) == kCVReturnSuccess);
  std::memset(CVPixelBufferGetBaseAddress(pixel), gray, CVPixelBufferGetBytesPerRow(pixel) * 180);
  CVPixelBufferUnlockBaseAddress(pixel, 0);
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

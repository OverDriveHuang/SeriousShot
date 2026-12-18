// Synthetic native adapter inputs and production Capture, VideoToolbox and MP4 writer.
// This executable never opens a ScreenCaptureKit stream or an audio input device.
#include "platform/macos/macos_recording_port.mm"
#include "test_support.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <cstring>
#include <numbers>
#include <sys/stat.h>

namespace hdrshot {

struct RecordingPcmSpoolTestAccess {
  static off_t bytes(const RecordingPcmSpool& spool) {
    struct stat info{};
    HDRSHOT_CHECK(spool.file_ && fstat(fileno(spool.file_), &info) == 0 && info.st_nlink == 0);
    return info.st_size;
  }
};

namespace {

using namespace std::chrono_literals;

class TestFiles final : public FileStorePort {
 public:
  Result<bool, Error> prepare_directory(const std::string&) override {
    return Result<bool, Error>::success(true);
  }
  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    throw std::logic_error("native capture fixture uses atomic movie publication");
  }
};

struct AdapterPixel {
  CVPixelBufferRef convert(CVPixelBufferRef pixel) { CFRetain(pixel); return pixel; }
};

CVPixelBufferRef pixel(const ResolvedRecording& mode, int gray) {
  CVPixelBufferRef frame{};
  const auto rect = mode.selection.local_pixels;
  HDRSHOT_CHECK(CVPixelBufferCreate(nullptr, static_cast<size_t>(rect.width), static_cast<size_t>(rect.height),
      output_format(mode),
      (__bridge CFDictionaryRef)surface_attributes(mode), &frame) == noErr);
  HDRSHOT_CHECK(CVPixelBufferLockBaseAddress(frame, 0) == noErr);
  std::memset(CVPixelBufferGetBaseAddressOfPlane(frame, 0), gray,
      CVPixelBufferGetHeightOfPlane(frame, 0) * CVPixelBufferGetBytesPerRowOfPlane(frame, 0));
  std::memset(CVPixelBufferGetBaseAddressOfPlane(frame, 1), 128,
      CVPixelBufferGetHeightOfPlane(frame, 1) * CVPixelBufferGetBytesPerRowOfPlane(frame, 1));
  CVPixelBufferUnlockBaseAddress(frame, 0);
  CVBufferSetAttachment(frame, kCVImageBufferColorPrimariesKey, primaries(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(frame, kCVImageBufferTransferFunctionKey, transfer(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(frame, kCVImageBufferYCbCrMatrixKey, matrix(mode), kCVAttachmentMode_ShouldPropagate);
  return frame;
}

float signal(unsigned frequency, std::uint64_t position) {
  return .34F * static_cast<float>(std::sin(2 * std::numbers::pi * frequency *
      static_cast<double>(position) / recording_audio_rate));
}

constexpr std::uint64_t stimulus_position = 12000;
constexpr float source_over_unity = 1.125F;

enum class SystemStimulus { ordinary, over_unity, nonfinite };

void send_system(Capture& owner, CMTime start, std::uint64_t position, unsigned frequency,
                 SystemStimulus stimulus) {
  constexpr unsigned channels = 2;
  constexpr unsigned frames = 480;
  std::array<float, frames * channels> pcm;
  for (unsigned frame = 0; frame < frames; ++frame) {
    const auto value = signal(frequency, position + frame);
    pcm[frame * channels] = value;
    pcm[frame * channels + 1] = value * .5F;
    if (position + frame == stimulus_position) {
      if (stimulus == SystemStimulus::over_unity) pcm[frame * channels] = source_over_unity;
      if (stimulus == SystemStimulus::nonfinite)
        pcm[frame * channels] = std::numeric_limits<float>::quiet_NaN();
    }
  }
  const UInt32 frame_size = sizeof(float) * channels;
  const AudioStreamBasicDescription description{recording_audio_rate, kAudioFormatLinearPCM,
      kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, frame_size, 1, frame_size, channels, 32, 0};
  CMAudioFormatDescriptionRef format{};
  CMBlockBufferRef memory{};
  CMSampleBufferRef sample{};
  HDRSHOT_CHECK(CMAudioFormatDescriptionCreate(nullptr, &description, 0, nullptr, 0, nullptr,
                                              nullptr, &format) == noErr);
  HDRSHOT_CHECK(CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, sizeof pcm, nullptr, nullptr,
      0, sizeof pcm, 0, &memory) == noErr);
  HDRSHOT_CHECK(CMBlockBufferReplaceDataBytes(pcm.data(), memory, 0, sizeof pcm) == noErr);
  const CMSampleTimingInfo timing{CMTimeMake(1, recording_audio_rate), start, kCMTimeInvalid};
  const std::size_t sample_size = frame_size;
  HDRSHOT_CHECK(CMSampleBufferCreateReady(nullptr, memory, format, frames, 1, &timing,
      1, &sample_size, &sample) == noErr);
  owner.stage_system_audio(sample);
  CFRelease(sample);
  CFRelease(memory);
  CFRelease(format);
}

void send_microphone(Capture& owner, CMTime start, std::uint64_t position, unsigned frequency) {
  constexpr unsigned frames = 480;
  auto format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:recording_audio_rate channels:1];
  auto buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:frames];
  buffer.frameLength = frames;
  for (unsigned frame = 0; frame < frames; ++frame)
    buffer.floatChannelData[0][frame] = signal(frequency, position + frame);
  auto timestamp = [AVAudioTime timeWithHostTime:CMClockConvertHostTimeToSystemUnits(start)
                                    sampleTime:static_cast<AVAudioFramePosition>(position)
                                        atRate:recording_audio_rate];
  const auto packet = read_microphone_audio(buffer, timestamp);
  HDRSHOT_CHECK(packet && packet->interleaved.size() == frames);
  owner.stage_microphone_audio(packet);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
void check_sdr_tags(const RecordingReceipt& receipt, bool display_p3) {
  auto asset = [AVURLAsset URLAssetWithURL:file_url(QString::fromStdString(receipt.exact_path)) options:nil];
  auto track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  const auto format = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
  HDRSHOT_CHECK(format && CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC);
  const auto primaries_tag = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_ColorPrimaries);
  const auto transfer_tag = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_TransferFunction);
  const auto matrix_tag = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_YCbCrMatrix);
  HDRSHOT_CHECK(primaries_tag && CFEqual(primaries_tag, display_p3 ?
      kCMFormatDescriptionColorPrimaries_P3_D65 : kCMFormatDescriptionColorPrimaries_ITU_R_709_2));
  HDRSHOT_CHECK(transfer_tag && CFEqual(transfer_tag, kCMFormatDescriptionTransferFunction_sRGB));
  HDRSHOT_CHECK(matrix_tag && CFEqual(matrix_tag, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2));
}

void read_video_markers(const RecordingReceipt& receipt) {
  auto asset = [AVURLAsset URLAssetWithURL:file_url(QString::fromStdString(receipt.exact_path)) options:nil];
  auto track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:@{
      (NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)}];
  [reader addOutput:output];
  HDRSHOT_CHECK([reader startReading]);
  std::vector<int> luma;
  while (auto sample = [output copyNextSampleBuffer]) {
    if (auto frame = CMSampleBufferGetImageBuffer(sample)) {
      HDRSHOT_CHECK(CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly) == noErr);
      const auto* pixels = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(frame, 0));
      luma.push_back(pixels[40 * CVPixelBufferGetBytesPerRowOfPlane(frame, 0) + 40]);
      CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
    }
    CFRelease(sample);
  }
  HDRSHOT_CHECK(reader.status == AVAssetReaderStatusCompleted && !luma.empty());
  HDRSHOT_CHECK(std::abs(luma.front() - 100) < 4 && std::abs(luma.back() - 150) < 4);
  HDRSHOT_CHECK(std::ranges::none_of(luma, [](auto code) { return code > 170; }));
}

void read_tones(const RecordingReceipt& receipt, std::span<const recording_media::Track> layout,
                MediaTime total, std::optional<MediaTime> splice, bool over_unity) {
  auto url = file_url(QString::fromStdString(receipt.exact_path));
  auto asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
  auto tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
  HDRSHOT_CHECK(tracks.count == layout.size());
  for (std::size_t i = 0; i < layout.size(); ++i) {
    const auto& expected = layout[i];
    auto track = tracks[i];
    const auto expected_frames = CMTimeConvertScale(core_media_time(total), recording_audio_rate,
        kCMTimeRoundingMethod_RoundTowardPositiveInfinity);
    HDRSHOT_CHECK(CMTimeCompare(track.timeRange.duration, expected_frames) == 0);
    auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
    auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:@{
        AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @32,
        AVLinearPCMIsFloatKey: @YES, AVLinearPCMIsNonInterleaved: @NO}];
    [reader addOutput:output];
    HDRSHOT_CHECK([reader startReading]);
    std::vector<float> mono;
    while (auto sample = [output copyNextSampleBuffer]) {
      auto block = CMSampleBufferGetDataBuffer(sample);
      const auto frames = static_cast<std::size_t>(CMSampleBufferGetNumSamples(sample));
      std::vector<float> interleaved(frames * expected.channels);
      HDRSHOT_CHECK(CMBlockBufferCopyDataBytes(block, 0, interleaved.size() * sizeof(float),
                                             interleaved.data()) == noErr);
      for (std::size_t frame = 0; frame < static_cast<std::size_t>(frames); ++frame)
        mono.push_back(interleaved[frame * expected.channels]);
      CFRelease(sample);
    }
    HDRSHOT_CHECK(reader.status == AVAssetReaderStatusCompleted && mono.size() > 4000);
    if (over_unity && expected.kind == recording_media::TrackKind::system)
      HDRSHOT_CHECK(*std::ranges::max_element(mono) > .65F);
    const auto magnitude = [&](unsigned frequency, std::size_t begin, std::size_t end) {
      double real = 0;
      double imaginary = 0;
      for (auto i = begin; i < end; ++i) {
        const auto theta = 2 * std::numbers::pi * frequency * static_cast<double>(i) / recording_audio_rate;
        real += mono[i] * std::cos(theta);
        imaginary += mono[i] * std::sin(theta);
      }
      return std::hypot(real, imaginary) * 2 / static_cast<double>(end - begin);
    };
    std::vector<std::pair<std::size_t, std::size_t>> regions{{1000, mono.size() - 1000}};
    if (splice) {
      const auto split = static_cast<std::size_t>(CMTimeConvertScale(core_media_time(*splice),
          recording_audio_rate, kCMTimeRoundingMethod_Default).value);
      HDRSHOT_CHECK(split > 2000 && split + 2000 < mono.size());
      regions = {{1000, split - 1000}, {split + 1000, mono.size() - 1000}};
    }
    for (auto [begin, end] : regions) {
      const auto amp = [&](unsigned tone) { return magnitude(tone, begin, end); };
      HDRSHOT_CHECK((amp(400) > .19) == (expected.kind != recording_media::TrackKind::microphone));
      HDRSHOT_CHECK((amp(900) > .19) == (expected.kind != recording_media::TrackKind::system));
      if (splice) {
        HDRSHOT_CHECK(amp(1700) < .01 && amp(2100) < .01);
        HDRSHOT_CHECK(amp(2300) < .01 && amp(2700) < .01);
      }
    }

  }
}
#pragma clang diagnostic pop

void run_adapter(RecordingAudioSelection selected, bool edit, bool missing_tail = false,
                 SystemStimulus stimulus = SystemStimulus::ordinary, bool reject_stale_start = false,
                 bool display_p3 = false) {
  QTemporaryDir directory;
  TestFiles files;
  RecordingFormat format{RecordingRange::sdr};
  if (display_p3) format.sdr_gamut = RecordingSdrGamut::display_p3;
  else HDRSHOT_CHECK(format.sdr_gamut == RecordingSdrGamut::bt709);
  const ResolvedRecording mode{{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}},
      format, RecordingChroma::yuv420, {}, selected};
  const SessionId attempt{4};
  std::optional<RecordingFirstFrame> first;
  std::optional<RecordingPauseApplied> paused;
  std::optional<RecordingPauseApplied> resumed;
  std::optional<Error> rejected;
  std::optional<RecordingClock::time_point> autonomous_stop;
  std::vector<RecordingDiagnostic> details;
  std::vector<RecordingAudioLevel> levels;
  std::vector<std::uint64_t> stop_acks;
  auto capture = std::make_shared<Capture>(
      RecordingRequest{attempt, mode, directory.path().toStdString()}, [&](auto which, RecordingEvent event) {
        HDRSHOT_CHECK(which == attempt);
        if (auto value = std::get_if<RecordingFirstFrame>(&event)) first = *value;
        if (auto value = std::get_if<RecordingPauseApplied>(&event)) {
          if (value->paused) paused = *value;
          else resumed = *value;
        }
        if (auto value = std::get_if<RecordingPauseRejected>(&event)) rejected = value->error;
        if (auto value = std::get_if<RecordingInterrupted>(&event)) autonomous_stop = value->at;
        if (auto value = std::get_if<RecordingDiagnostic>(&event)) details.push_back(*value);
        if (auto value = std::get_if<RecordingAudioLevel>(&event)) levels.push_back(*value);
        if (auto value = std::get_if<RecordingStopCutoffInstalled>(&event)) stop_acks.push_back(value->version);
      }, files);
  auto& owner = *capture;
  const auto path = owner.file.prepare(files, owner.request.output_directory);
  HDRSHOT_CHECK(path.has_value());
  if (selected.system || selected.microphone) {
    owner.audio.emplace(attempt.value, recording_media::Selection{selected.system, selected.microphone},
        recording_audio_rate, recording_media::QueueLimits{96000, 256});
    HDRSHOT_CHECK(owner.pcm.open(path.value(), owner.audio->tracks()));
  }
  const auto layout = owner.audio ? owner.audio->tracks() : std::span<const recording_media::Track>{};
  HDRSHOT_CHECK(owner.writer.open(file_url(path.value()), nullptr, layout));
  HDRSHOT_CHECK(make_encoder(mode, &Capture::encoded, &owner, &owner.encoder) == noErr);
  if (reject_stale_start) {
    AdapterPixel converter;
    const auto old = owner.source_time(owner.host_snapshot - 20ms);
    auto foreign_epoch = owner.source_time(RecordingClock::now());
    ++foreign_epoch.epoch;
    const auto future = owner.source_time(RecordingClock::now() + 500ms);
    const auto current_before_audio = owner.source_time(RecordingClock::now());
    for (const auto [source, snapshot] : {std::pair{old, false}, std::pair{kCMTimeInvalid, true},
        std::pair{foreign_epoch, true}, std::pair{future, true}, std::pair{current_before_audio, false}}) {
      HDRSHOT_CHECK(owner.submit({pixel(mode, 231), source, snapshot,
          snapshot ? startup_snapshot_sequence : 0U}, converter));
      HDRSHOT_CHECK(!owner.failure && owner.next_submission == 0 && !owner.first_accepted &&
          !owner.first_token && !owner.timeline.origin());
    }
  }
  std::optional<RecordingEvent> result;
  std::optional<RecordingClock::time_point> revised;
  std::atomic<RecordingClock::duration::rep> revision_for_writer{};
  std::optional<MediaTime> gap;
  std::atomic<bool> early_finish{false};
  std::atomic<int> verifications{};
  std::thread worker([&] {
    @autoreleasepool {
      AdapterPixel converter;
      owner.process_pending(converter);
      const auto flush = VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
      owner.process_encoded(true);
      result = owner.finish_recording(path.value(), flush, [&](NSURL* movie, const ResolvedRecording& actual) {
        ++verifications;
        if (edit && verifications == 1) {
          const auto revision = revision_for_writer.load();
          if (revision != 0)
            owner.stop({attempt, RecordingStopReason::user,
                        RecordingClock::time_point{RecordingClock::duration{revision}}, 2});
        }
        return verified_duration(movie, actual);
      });
      early_finish.store(true);
    }
  });

  const auto base = RecordingClock::now() + 10ms;
  bool pause_sent = false;
  std::optional<RecordingClock::time_point> resume_requested;
  std::optional<RecordingClock::time_point> fresh_frame_at;
  bool stale_frame_sent = false;
  bool stale_frame_applied = false;
  bool stop_sent = false;
  bool autonomous_ack_requested = false;
  RecordingClock::time_point user_stop{};
  auto next = base;
  std::uint64_t position = 0;
  while (RecordingClock::now() < base + 3500ms && !early_finish.load()) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .001, false);
    const auto now = RecordingClock::now();
    if (now < next) continue;
    if (edit && first && !pause_sent && now >= first->accepted_at + 170ms) {
      pause_sent = owner.set_paused({attempt, 1, true, now});
    }
    if (paused && !resume_requested && now >= paused->at + 130ms &&
        owner.set_paused({attempt, 2, false, now})) {
      resume_requested = now;
      const auto stale = pixel(mode, 210);
      owner.enqueue(stale, owner.source_time(*resume_requested - 4ms), 2U);
      CFRelease(stale);
      stale_frame_sent = true;
    }
    if (resumed && (!fresh_frame_at || resumed->at < *fresh_frame_at))
      stale_frame_applied = true;
    if (resumed && !revised) {
      revised = resumed->at + 147ms + 701ns;
      revision_for_writer.store(revised->time_since_epoch().count());
    }
    if (autonomous_stop && !autonomous_ack_requested) {
      owner.stop({attempt, RecordingStopReason::interrupted, *autonomous_stop, 3});
      autonomous_ack_requested = true;
    }
    if (!stop_sent && ((!edit && first && now > first->accepted_at + 300ms) ||
        (edit && revised && now > *revised + 190ms))) {
      user_stop = now;
      owner.stop({attempt, RecordingStopReason::user, now, 1});
      stop_sent = true;
    }
    const auto start = owner.source_time(next);
    // A pause-only stimulus must finish before the earliest legal resume.
    const bool pause_marker = paused && !resumed && next > paused->at + 20ms && !resume_requested;
    const bool after_revision = revised && next > *revised + 12ms;
    if (selected.system)
      send_system(owner, start, position, pause_marker ? 1700 : after_revision ? 2300 : 400, stimulus);
    if (selected.microphone && (!missing_tail || !first || next < first->accepted_at + 210ms))
      send_microphone(owner, start, position, pause_marker ? 2100 : after_revision ? 2700 : 900);
    else if (missing_tail && !gap) gap = media_time(CMTimeSubtract(start, CMTimeMake(1, 100)));
    const bool fresh = resume_requested && !fresh_frame_at && next >= *resume_requested + 50ms;
    if (!stop_sent && ((position % 1440 == 0 && !resume_requested) || fresh)) {
      // Hold the current image still until a post-request one-shot frame
      // becomes available. The separate stale frame must leave resume pending.
      const auto marker = !edit && (missing_tail || stimulus == SystemStimulus::nonfinite) &&
                          position > stimulus_position;
      const auto frame = pixel(mode, fresh || marker ? 150 : pause_marker ? 230 : 100);
      owner.enqueue(frame, start, fresh ? 2U : 0U);
      if (fresh) fresh_frame_at = next;
      CFRelease(frame);
    }
    next += 10ms;
    position += 480;
  }
  const bool invalid_source = stimulus == SystemStimulus::nonfinite;
  if (!stop_sent && !early_finish.load())
    owner.stop({attempt, RecordingStopReason::user, RecordingClock::now(), 1});
  worker.join();
  dispose_encoder(std::exchange(owner.encoder, nullptr));
  const auto after_terminal = RecordingClock::now() + 100ms;
  do {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .001, false);
    if (autonomous_stop && !autonomous_ack_requested) {
      owner.stop({attempt, RecordingStopReason::interrupted, *autonomous_stop, 3});
      autonomous_ack_requested = true;
    }
  } while (autonomous_ack_requested && std::ranges::find(stop_acks, 3U) == stop_acks.end() &&
           RecordingClock::now() < after_terminal);
  if (!result || !std::holds_alternative<RecordingReceipt>(*result)) {
    std::fprintf(stderr,
        "terminal=%s first=%d pause=%d resume_requested=%d stale_sent=%d fresh_sent=%d resumed=%d revised=%d stopped=%d\n",
        !result ? "missing" : std::holds_alternative<RecordingCancelled>(*result) ? "cancelled" : "failed",
        first.has_value(), paused.has_value(), resume_requested.has_value(), stale_frame_sent,
        fresh_frame_at.has_value(), resumed.has_value(), revised.has_value(), stop_sent);
    if (result) {
      if (const auto* failure = std::get_if<RecordingFailure>(&*result)) {
        for (const auto& [key, value] : failure->error.safe_context)
          std::fprintf(stderr, "%s=%s\n", key.c_str(), value.c_str());
      }
    }
  }
  HDRSHOT_CHECK(result && std::holds_alternative<RecordingReceipt>(*result));
  HDRSHOT_CHECK(!rejected && first && first->timeline_at && stop_sent);
  if (edit) HDRSHOT_CHECK(paused && resume_requested && stale_frame_sent && fresh_frame_at && resumed &&
                         revised && !stale_frame_applied && verifications >= 2);
  if (reject_stale_start) {
    HDRSHOT_CHECK(owner.first_token && owner.first_sync && owner.timeline.origin() == first->source_pts);
    HDRSHOT_CHECK(first->source_pts >= media_time(owner.source_time(base)).value());
  }
  const auto& receipt = std::get<RecordingReceipt>(*result);
  check_sdr_tags(receipt, display_p3);
  HDRSHOT_CHECK(!receipt.interruption && !autonomous_stop && !autonomous_ack_requested);
  const auto expected = edit ? (paused->at - *first->timeline_at) + (*revised - resumed->at)
                             : user_stop - *first->timeline_at;
  HDRSHOT_CHECK(receipt.resolved.audio == selected && std::chrono::abs(receipt.duration - expected) <= 1667ns);
  if (invalid_source || missing_tail) {
    const auto source = invalid_source ? RecordingAudioSource::system : RecordingAudioSource::microphone;
    const auto has = [&](DiagnosticKind kind) {
      return std::ranges::any_of(details, [&](const auto& item) {
        return item.kind == kind && item.source == source;
      });
    };
    HDRSHOT_CHECK(has(DiagnosticKind::fault) && has(DiagnosticKind::gap));
    HDRSHOT_CHECK(has(DiagnosticKind::recovered) == invalid_source);
    const auto start = invalid_source ? media_time(owner.source_time(base + 240ms)) : gap;
    HDRSHOT_CHECK(start && *start > first->source_pts);
    const auto begin = owner.audio->target_frames(owner.timeline, *start);
    const auto end = invalid_source ? begin + 960 : owner.pcm.frames();
    HDRSHOT_CHECK(end <= owner.pcm.frames() && end > begin && owner.pcm.rewind());
    std::uint64_t checked = 0;
    for (auto remaining = owner.pcm.frames(); remaining;) {
      auto batch = owner.pcm.read(std::min<std::uint64_t>(remaining, 1024));
      HDRSHOT_CHECK(batch.has_value());
      for (auto frame = 0U; frame < batch->frame_count; ++frame) {
        const auto index = batch->first_frame + frame;
        // The AVAudioTime host tick can round at the edge of a sample.
        if (index < begin + 1 || index >= end) continue;
        const float system = batch->interleaved[1][frame * 2];
        const float mic = batch->interleaved[2][frame];
        HDRSHOT_CHECK((invalid_source ? system : mic) == 0.F);
        HDRSHOT_CHECK(batch->interleaved[0][frame * 2] == (invalid_source ? mic : system));
        ++checked;
      }
      remaining -= batch->frame_count;
    }
    HDRSHOT_CHECK(checked == end - begin - 1);
    if (invalid_source) {
      const auto red = std::ranges::find_if(levels, [](const auto& item) {
        return item.source == RecordingAudioSource::system && item.status == RecordingAudioStatus::unavailable;
      });
      HDRSHOT_CHECK(red != levels.end() && red->peak == 0.F);
      HDRSHOT_CHECK(std::any_of(red + 1, levels.end(), [&](const auto& item) {
        return item.source == red->source && item.at > red->at && item.status == RecordingAudioStatus::available;
      }));
    }
    read_video_markers(receipt);
  }
  const bool over_unity = stimulus == SystemStimulus::over_unity;
  read_tones(receipt, layout, expected, edit ? std::optional{paused->elapsed} : std::nullopt, over_unity);
  if (over_unity) {
    HDRSHOT_CHECK(owner.pcm.rewind());
    std::array<float, 3> peaks{};
    for (std::uint64_t remaining = owner.pcm.frames(); remaining != 0;) {
      const auto batch = owner.pcm.read(std::min<std::uint64_t>(remaining, 1024));
      HDRSHOT_CHECK(batch.has_value());
      for (std::size_t track = 0; track < peaks.size(); ++track)
        peaks[track] = std::max(peaks[track], *std::ranges::max_element(batch->interleaved[track]));
      remaining -= batch->frame_count;
    }
    HDRSHOT_CHECK(peaks[0] <= 1.F && peaks[1] == source_over_unity && peaks[2] < .35F);
  }
  if (edit) read_video_markers(receipt);
  if (const auto output = qEnvironmentVariable("HDRSHOT_CAPTURE_AUDIO_EVIDENCE"); edit && !output.isEmpty())
    HDRSHOT_CHECK(QFile::copy(QString::fromStdString(receipt.exact_path), QDir(output).filePath("edited.mp4")));
  owner.writer.close();
  owner.file = {};
  HDRSHOT_CHECK(QDir(directory.path()).entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot |
                                                QDir::Hidden).size() == 1);
}

void clock_and_private_spool() {
  const auto packet = [](MediaTime start, recording_media::FrameIndex frame) {
    return NativeAudioPacket{start, 44100, frame, 1, std::vector<float>(441, .25F)};
  };
  RecordingAudioClock clock;
  HDRSHOT_CHECK(!clock.observe(packet(1s, 0)).block);
  auto update = clock.observe(packet(1s + 10001us, 441));
  HDRSHOT_CHECK(update.block && !update.discontinuity && update.block->source_time.end == 1s + 10001us);
  HDRSHOT_CHECK(update.block->device_timing->clock.source_at(441) == 1s + 10001us);
  HDRSHOT_CHECK(clock.observe(packet(1s + 20002us, 883)).discontinuity);
  const auto regression = clock.observe(packet(1s + 30002us, 400));
  HDRSHOT_CHECK(regression.discontinuity && regression.issue.observed == -483 && !clock.last_anchor());
  HDRSHOT_CHECK(!clock.observe(packet(2s, 0)).block);
  const auto delta = clock.observe(packet(2s + 12ms, 441));
  HDRSHOT_CHECK(delta.discontinuity && delta.issue.observed == 12000000 &&
      delta.issue.expected == 10000000 && delta.issue.limit == 500000 && !delta.issue.native_code);
  HDRSHOT_CHECK(clock.observe(packet(2s + 22ms, 882)).block.has_value());

  QTemporaryDir directory;
  QDir files(directory.path());
  recording_media::Audio audio(3, {true, true}, recording_audio_rate, {48000, 64});
  RecordingPcmSpool spool;
  HDRSHOT_CHECK(!spool.open(files.filePath("missing/pending.mp4"), audio.tracks()));
  HDRSHOT_CHECK(spool.open(files.filePath("pending.mp4"), audio.tracks()));
  HDRSHOT_CHECK(files.entryList(QDir::Files | QDir::Hidden).isEmpty());
  // Exercise the production mixer with asymmetric peaks on both sides of zero.
  recording_media::Timeline timeline;
  HDRSHOT_CHECK(timeline.start(0ns));
  constexpr auto end = 62500ns;  // Three frames at 48 kHz.
  const auto feed = [&](recording_media::Source source, std::vector<float> samples) {
    HDRSHOT_CHECK(audio.push(3, source, timeline, {{0ns, end}, std::move(samples)}) ==
                  recording_media::PushResult::accepted);
    HDRSHOT_CHECK(audio.settle(3, source, end));
  };
  feed(recording_media::Source::system, {1.5F, -1.F, -.75F, -.25F, -.5F, .25F});
  feed(recording_media::Source::microphone, {.5F, -.5F, .25F});
  const auto first = audio.pull(timeline, end, 2);
  const auto last = audio.pull(timeline, end, 2);
  HDRSHOT_CHECK(first && last && first->frame_count == 2 && last->frame_count == 1);
  HDRSHOT_CHECK(first->interleaved[0] == (std::vector<float>{1.F, -.25F, -1.F, -.6F}));
  HDRSHOT_CHECK(spool.append(*first) && !spool.append(*first) && spool.append(*last));
  HDRSHOT_CHECK(spool.frames() == 3 && RecordingPcmSpoolTestAccess::bytes(spool) == 36);
  HDRSHOT_CHECK(spool.rewind() && !spool.read(4));
  const auto all = spool.read(3);
  HDRSHOT_CHECK(all && all->first_frame == 0 && all->interleaved.size() == 3 && !spool.read(1));
  for (std::size_t track = 0; track < 3; ++track) {
    auto expected = first->interleaved[track];
    expected.insert(expected.end(), last->interleaved[track].begin(), last->interleaved[track].end());
    HDRSHOT_CHECK(all->interleaved[track].size() == expected.size() &&
        std::memcmp(all->interleaved[track].data(), expected.data(), expected.size() * sizeof(float)) == 0);
  }
  HDRSHOT_CHECK(spool.rewind());
  const auto prefix = spool.read(1);
  HDRSHOT_CHECK(prefix && prefix->interleaved[0] == (std::vector<float>{1.F, -.25F}) &&
      prefix->interleaved[1] == (std::vector<float>{1.5F, -1.F}) &&
      prefix->interleaved[2] == (std::vector<float>{.5F}));
  spool.close();
  HDRSHOT_CHECK(spool.frames() == 0 && !spool.rewind() && !spool.read(1));

  recording_media::Audio mic(3, {false, true}, recording_audio_rate, {48000, 64});
  HDRSHOT_CHECK(spool.open(files.filePath("pending.mp4"), mic.tracks()));
  const recording_media::Batch mono{0, 2, {}, {{.5F, -.25F}}};
  HDRSHOT_CHECK(spool.append(mono) && RecordingPcmSpoolTestAccess::bytes(spool) == 8 && spool.rewind());
  const auto single = spool.read(2);
  HDRSHOT_CHECK(single && single->interleaved == mono.interleaved);
  spool.close();
  HDRSHOT_CHECK(files.entryList(QDir::Files | QDir::Hidden).isEmpty());
}

void track_matrix() {
  run_adapter({}, false);
  run_adapter({true, false}, false);
  run_adapter({false, true}, false);
  run_adapter({true, true}, false);
}
void pause_and_earlier_cutoff() { run_adapter({true, true}, true); }
void explicit_p3() { run_adapter({true, true}, false, false, SystemStimulus::ordinary, false, true); }
void missing_microphone_tail() { run_adapter({true, true}, false, true); }

// Drive the production adapter on a deterministic 1 ms host-clock grid.
// The queues, VT encoder, AAC lanes, PCM spool and final file are real.
struct PacketMovie {
  QTemporaryDir directory;
  TestFiles files;
  const ResolvedRecording mode{{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}},
      {RecordingRange::sdr}, RecordingChroma::yuv420, {}, {true, true}};
  const SessionId attempt{59};
  const std::shared_ptr<std::vector<RecordingEvent>> events = std::make_shared<std::vector<RecordingEvent>>();
  Capture owner{{attempt, mode, directory.path().toStdString()},
      [sink = events](SessionId, RecordingEvent event) { sink->push_back(std::move(event)); }, files};
  const MediaTime origin = media_time(owner.host_pts).value();
  QString path;

  explicit PacketMovie(recording_media::QueueLimits limits = audio_limits) {
    auto prepared = owner.file.prepare(files, owner.request.output_directory);
    HDRSHOT_CHECK(prepared.has_value());
    path = prepared.value();
    owner.audio.emplace(attempt.value, recording_media::Selection{true, true}, recording_audio_rate, limits);
    HDRSHOT_CHECK(owner.pcm.open(path, owner.audio->tracks()));
    HDRSHOT_CHECK(owner.writer.open(file_url(path), nullptr, owner.audio->tracks()));
    HDRSHOT_CHECK(make_encoder(mode, &Capture::encoded, &owner, &owner.encoder) == noErr);
    for (int i : {0, 1}) for (auto source : audio_sources) send(source, i);
    owner.drain_audio_ingress({});
    frame(0, 100);
    HDRSHOT_CHECK(owner.timeline.origin() == origin && owner.first_sync);
  }

  ~PacketMovie() {
    dispose_encoder(std::exchange(owner.encoder, nullptr));
    owner.writer.close();
  }

  void frame(int at, int code = 150, bool hold = false) {
    AdapterPixel converter;
    const auto source = core_media_time(origin + at * 1ms);
    HDRSHOT_CHECK(owner.submit({pixel(mode, code), source, false, 0}, converter));
    HDRSHOT_CHECK(VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid) == noErr);
    if (!hold) owner.process_encoded(true);
  }

  void send(Source source, int slot, bool marker = false, bool silence = false) {
    AudioInput::Entry entry;
    entry.at = owner.host_snapshot + slot * 1ms;
    const bool system = source == Source::system;
    const auto position = static_cast<std::uint64_t>(slot) * 48;
    NativeAudioPacket packet{origin + slot * 1ms, recording_audio_rate,
                             system ? std::nullopt : std::optional{position}, system ? 2U : 1U, {}};
    packet.interleaved.reserve(packet.channels * 48);
    for (unsigned n = 0; n < 48; ++n) {
      const auto sample = silence ? 0.F : marker ? .875F : signal(system ? 400 : 900, position + n);
      packet.interleaved.push_back(sample);
      if (system) packet.interleaved.push_back(.5F * sample);
    }
    entry.packet = std::move(packet);
    owner.stage_audio(source, std::move(entry));
  }

  void pump(int slot) {
    for (size_t n = 0; n <= max_audio_packets; ++n) {
      owner.drain_audio_ingress({});
      const auto now = origin + slot * 1ms;
      const auto through = owner.audio_through(now, {});
      HDRSHOT_CHECK(owner.service_audio(through, now));
      HDRSHOT_CHECK(owner.feed_audio(through, true));
      if (!owner.audio_backlog() && !owner.audio_inputs[0].pending && !owner.audio_inputs[1].pending) return;
    }
    HDRSHOT_CHECK(false);
  }

  RecordingReceipt finish(MediaTime end, MediaTime expected) {
    owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + end, 1});
    owner.process_encoded(true);
    const auto result = owner.finish_recording(path, noErr);
    HDRSHOT_CHECK(std::holds_alternative<RecordingReceipt>(result));
    const auto receipt = std::get<RecordingReceipt>(result);
    HDRSHOT_CHECK(!receipt.interruption && !owner.interruption);
    HDRSHOT_CHECK(std::chrono::abs(receipt.duration - expected) <= 1667ns);
    HDRSHOT_CHECK(owner.pcm.frames() == owner.audio->target_frames(owner.timeline, origin + end));
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .005, false);
    return receipt;
  }

  template <typename Expected>
  void verify_pcm(Expected expected) {
    HDRSHOT_CHECK(owner.pcm.rewind());
    for (auto remaining = owner.pcm.frames(); remaining;) {
      auto batch = owner.pcm.read(std::min<std::uint64_t>(remaining, 1024));
      HDRSHOT_CHECK(batch.has_value());
      for (std::size_t i = 0; i < batch->frame_count; ++i) {
        const auto [system, mic] = expected(batch->first_frame + i);
        HDRSHOT_CHECK(batch->interleaved[1][2 * i] == system);
        HDRSHOT_CHECK(batch->interleaved[1][2 * i + 1] == .5F * system);
        HDRSHOT_CHECK(batch->interleaved[2][i] == mic);
        HDRSHOT_CHECK(batch->interleaved[0][2 * i] == system + mic);
        HDRSHOT_CHECK(batch->interleaved[0][2 * i + 1] == .5F * system + mic);
      }
      remaining -= batch->frame_count;
    }
  }
};

void recording_logging_intervals_are_independent() {
  PacketMovie movie;
  auto& owner = movie.owner;
  auto epoch = std::make_shared<std::atomic<RecordingClock::duration::rep>>(
      RecordingClock::time_point::max().time_since_epoch().count());
  owner.request.diagnostic_since = epoch;
  for (unsigned i = 0; i < max_audio_details + 10; ++i)
    owner.mark_source_fault(Source::system, {"ingress_full"}, owner.host_snapshot, 7);
  recording_media::Batch batch{};
  batch.gaps.push_back({Source::system, GapReason::expired, {movie.origin, movie.origin + 3ms}, 0, 144});
  owner.note_gaps(batch);
  HDRSHOT_CHECK(owner.committed_gaps[0].empty() && !owner.audio_details);
  epoch->store((owner.host_snapshot + 1ms).time_since_epoch().count());
  owner.note_gaps(batch);
  HDRSHOT_CHECK(owner.committed_gaps[0].size() == 1 && owner.committed_gaps[0].front().first_frame == 48);
  owner.mark_source_fault(Source::system, {"clock_delta"}, owner.host_snapshot + 2ms, 1);
  movie.send(Source::system, 3);
  movie.send(Source::system, 4);
  owner.drain_audio_ingress({});
  HDRSHOT_CHECK(!owner.input(Source::system).faulted && owner.audio_details >= 2);
  HDRSHOT_CHECK(owner.input(Source::system).rejected < 7);
  owner.failed(recording_error(ErrorCode::path_not_writable, "writer_append", OSStatus{-1234}));
  owner.post(RecordingDiagnostic{.kind = DiagnosticKind::cleanup, .reason = "stream_stop"});
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
  std::vector<RecordingDiagnostic> trace;
  for (const auto& event : *movie.events)
    if (const auto* fact = std::get_if<RecordingDiagnostic>(&event)) trace.push_back(*fact);
  HDRSHOT_CHECK(trace.size() >= 4 && trace.front().reason == "clock_delta" && trace.front().count == 1);
  const auto& failure = trace.at(trace.size() - 2);
  HDRSHOT_CHECK(failure.kind == DiagnosticKind::fatal && failure.native_code == -1234 &&
                failure.cutoff && *failure.cutoff == owner.boundary->at);
  HDRSHOT_CHECK(trace.back().kind == DiagnosticKind::cleanup);
}

void staggered_gaps_and_both_sources_lost() {
  PacketMovie movie;
  // An absent following anchor also invalidates the immediately preceding
  // packet. Retain its start, so each expected hole begins at the exact ms.
  const auto gaps = [](Source source, std::uint64_t ms, bool input) {
    const auto from = ms - (input && ms ? 1U : 0U);
    if (source == Source::system)
      return (from >= 500 && ms < 510) || (from >= 2000 && ms < 2200) || from >= 9900;
    return (from >= 750 && ms < 950) || (from >= 2000 && ms < 2010) || from >= 9800;
  };
  for (int slot = 2; slot <= 10000; ++slot) {
    for (auto source : audio_sources)
      if (!gaps(source, static_cast<std::uint64_t>(slot), true)) movie.send(source, slot);
    if (slot % 20 == 0) movie.pump(slot);
  }
  movie.frame(9950);
  auto receipt = movie.finish(10s, 10s);
  HDRSHOT_CHECK(movie.owner.pcm.frames() == 480000);
  movie.verify_pcm([&](std::uint64_t index) {
    return std::pair{gaps(Source::system, index / 48, false) ? 0.F : signal(400, index),
                     gaps(Source::microphone, index / 48, false) ? 0.F : signal(900, index)};
  });
  for (auto source : audio_sources) {
    const auto& ranges = movie.owner.committed_gaps[static_cast<std::size_t>(source)];
    HDRSHOT_CHECK(ranges.size() == 3);
    HDRSHOT_CHECK(ranges.back().first_frame == (source == Source::system ? 475200 : 470400));
    HDRSHOT_CHECK(ranges.back().end_frame == 480000);
    HDRSHOT_CHECK(movie.owner.input(source).faulted);
  }
  read_tones(receipt, movie.owner.audio->tracks(), 10s, {}, false);
  read_video_markers(receipt);
}

void pressure_preserves_the_other_lane() {
  for (auto lost : audio_sources) {
    PacketMovie movie({384000 * 3, 512});
    for (int slot = 2; slot <= 1800; ++slot) {
      for (auto source : audio_sources)
        if (source != lost || slot <= 300) movie.send(source, slot);
      if (slot % 20 == 0) movie.pump(slot);
    }
    const auto healthy = lost == Source::system ? Source::microphone : Source::system;
    HDRSHOT_CHECK(!movie.owner.input(healthy).had_fault && !movie.owner.input(healthy).rejected);
    HDRSHOT_CHECK(movie.owner.input(lost).faulted);
    movie.frame(1700);
    auto receipt = movie.finish(1800ms, 1800ms);
    HDRSHOT_CHECK(movie.owner.committed_gaps[static_cast<std::size_t>(lost)].front().reason == "gap_capacity");
    HDRSHOT_CHECK(movie.owner.committed_gaps[static_cast<std::size_t>(healthy)].empty());
    movie.verify_pcm([&](std::uint64_t index) {
      return std::pair{lost == Source::system && index >= 14400 ? 0.F : signal(400, index),
                       lost == Source::microphone && index >= 14400 ? 0.F : signal(900, index)};
    });
    read_video_markers(receipt);
  }
}

void sustained_invalid_ingress_cannot_starve_the_other_lane() {
  PacketMovie movie;
  auto& owner = movie.owner;
  for (int slot = 20; slot <= 4000; slot += 20) {
    for (int i = std::max(slot - 19, 2); i <= slot; ++i) movie.send(Source::system, i);
    // One more than the old fixed drain budget on the first turn leaves
    // exactly one bad packet outstanding on every subsequent turn.
    for (int i = 0; i < (slot == 20 ? 33 : 32); ++i) owner.stage_microphone_audio({});
    owner.drain_audio_ingress({});
    const auto now = movie.origin + slot * 1ms;
    const auto through = owner.audio_through(now, {});
    HDRSHOT_CHECK(owner.service_audio(through, now) && owner.feed_audio(through, true));
    HDRSHOT_CHECK(!owner.input(Source::system).had_fault && !owner.input(Source::system).rejected);
  }
  HDRSHOT_CHECK(owner.pcm.frames() >= 3 * recording_audio_rate);
  movie.frame(3900);
  movie.finish(4s, 4s);
  HDRSHOT_CHECK(owner.committed_gaps[0].empty());
  movie.verify_pcm([](std::uint64_t i) {
    return std::pair{signal(400, i), i < 48 ? signal(900, i) : 0.F};
  });
}

void blocked_received_audio_survives_the_expiry_watermark() {
  PacketMovie movie({48 * 512, 512});
  auto& owner = movie.owner;
  for (int slot = 2; slot <= 540; ++slot) {
    for (auto source : audio_sources) movie.send(source, slot);
    if (slot % 20 == 0) owner.drain_audio_ingress({});
  }
  HDRSHOT_CHECK(owner.audio_inputs[0].pending && owner.audio_inputs[1].pending);
  const auto now = movie.origin + 1280ms;
  const auto through = owner.audio_through(now, {});
  HDRSHOT_CHECK(owner.service_audio(through, now) && owner.feed_audio(through, true));
  owner.drain_audio_ingress({});
  movie.frame(530);
  movie.finish(540ms, 540ms);
  HDRSHOT_CHECK(owner.committed_gaps[0].empty() && owner.committed_gaps[1].empty());
  movie.verify_pcm([](std::uint64_t i) { return std::pair{signal(400, i), signal(900, i)}; });
}

void resume_candidates_preserve_early_audio() {
  for (const int resume : {1200, 350, 0}) {
    PacketMovie movie;
    auto& owner = movie.owner;
    for (int slot = 2; slot <= 1450; ++slot) {
      if (slot == 200 || slot == 300) {
        HDRSHOT_CHECK(owner.set_paused({movie.attempt, slot == 200 ? 1U : 2U,
                                        slot == 200, owner.host_snapshot + slot * 1ms}));
        owner.service_pause_commands();
      }
      if (slot == (resume ? resume : 350)) movie.frame(slot, 150, true);
      if (slot == 1200) {
        HDRSHOT_CHECK(owner.audio->queued_blocks(Source::system) > 800);
        if (resume) {
          owner.process_encoded(true);
          HDRSHOT_CHECK(owner.timeline.recording_begin() == movie.origin + resume * 1ms);
        }
      }
      const bool paused = slot >= 200 && (!resume || slot < resume);
      for (auto source : audio_sources) movie.send(source, slot, paused);
      if (slot % 20 == 0) movie.pump(slot);
    }
    const auto total = resume ? 200ms + (1450 - resume) * 1ms : 200ms;
    auto receipt = movie.finish(1450ms, total);
    HDRSHOT_CHECK(!owner.audio_inputs[0].had_fault && !owner.audio_inputs[1].had_fault);
    HDRSHOT_CHECK(owner.committed_gaps[0].empty() && owner.committed_gaps[1].empty());
    movie.verify_pcm([&](std::uint64_t index) {
      const auto real = index < 9600 ? index : index + static_cast<std::uint64_t>(resume - 200) * 48;
      return std::pair{signal(400, real), signal(900, real)};
    });
    if (resume) read_video_markers(receipt);
  }
}

void cutoff_admits_late_tail_and_rejects_suffix() {
  for (const bool restore : {false, true}) {
    PacketMovie movie;
    auto& owner = movie.owner;
    for (int slot = 2; slot <= 310; ++slot) {
      movie.send(Source::system, slot);
      if (slot <= 250) movie.send(Source::microphone, slot);
      if (slot % 20 == 0) movie.pump(slot);
    }
    movie.frame(280);
    constexpr auto cut = 310500us;
    std::this_thread::sleep_until(owner.host_snapshot + cut);
    owner.stop({movie.attempt, RecordingStopReason::user, owner.host_snapshot + cut, 1});
    const auto start = RecordingClock::now();
    std::atomic<bool> done{};
    std::thread worker([&] {
      @autoreleasepool {
        AdapterPixel converter;
        owner.process_pending(converter);
        done.store(true);
      }
    });
    // Keep the healthy lane firing every millisecond through the full
    // grace period. 700 ms in, the missing 60 ms tail is older than 750 ms.
    int suffix = 0;
    bool delivered = false;
    while (!done.load() && suffix < 1500) {
      std::this_thread::sleep_until(start + (++suffix) * 1ms);
      movie.send(Source::system, 310 + suffix, true);
      if (restore && suffix == 700) {
        for (int slot = 251; slot <= 311; ++slot) movie.send(Source::microphone, slot, slot == 311);
        delivered = true;
      }
    }
    worker.join();
    HDRSHOT_CHECK(delivered == restore && suffix >= 650 && suffix < 1500);
    HDRSHOT_CHECK(RecordingClock::now() < start + 2s);
    auto receipt = movie.finish(cut, cut);
    HDRSHOT_CHECK(owner.pcm.frames() == 14904 && !owner.audio_inputs[0].had_fault);
    HDRSHOT_CHECK(owner.committed_gaps[0].empty() && owner.committed_gaps[1].empty() == restore);
    movie.verify_pcm([&](std::uint64_t index) {
      return std::pair{signal(400, index), restore || index < 12000 ? signal(900, index) : 0.F};
    });
    read_tones(receipt, owner.audio->tracks(), cut, {}, false);
    read_video_markers(receipt);
  }
}

void faults_respect_input_order_and_pause() {
  for (bool denied : {false, true}) {
    PacketMovie movie;
    auto& owner = movie.owner;
    auto& system = owner.input(Source::system);
    auto& mic = owner.input(Source::microphone);
    // 96 accepted samples, four overflow attempts, then a valid silent pair.
    for (int slot = 2; slot < 102; ++slot) movie.send(Source::system, slot);
    for (int slot = 2; slot <= 55; ++slot) movie.send(Source::microphone, slot);
    owner.microphone_changed(denied);
    movie.send(Source::microphone, 56);
    HDRSHOT_CHECK(system.queue.size() == max_audio_packets + 1 &&
                  system.queue.back().sequence == 99 && system.queue.back().count == 4);
    owner.drain_audio_ingress({});
    movie.send(Source::system, 102, false, true);
    movie.send(Source::system, 103, false, true);
    movie.pump(103);
    HDRSHOT_CHECK(!owner.boundary && !owner.interruption && mic.closed && mic.faulted);
    HDRSHOT_CHECK(mic.last_end == movie.origin + 55ms);
    HDRSHOT_CHECK(owner.audio->level(Source::microphone).state ==
                  (denied ? SourceState::unauthorized : SourceState::disconnected));
    HDRSHOT_CHECK(system.rejected == 4 && system.had_fault && !system.faulted &&
                  system.last_end == movie.origin + 103ms);
    HDRSHOT_CHECK(owner.audio->level(Source::system).state == SourceState::available &&
                  owner.audio->level(Source::system).peak == 0.F);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .005, false);
    std::vector<RecordingAudioLevel> levels;
    for (const auto& event : *movie.events)
      if (const auto* level = std::get_if<RecordingAudioLevel>(&event);
          level && level->source == RecordingAudioSource::system) levels.push_back(*level);
    HDRSHOT_CHECK(levels.size() == 2 && levels[0].at < levels[1].at &&
                  levels[0].status == RecordingAudioStatus::unavailable &&
                  levels[1].status == RecordingAudioStatus::available);

    HDRSHOT_CHECK(owner.timeline.pause(movie.origin + 104ms, movie.origin + 104ms));
    movie.send(Source::system, 101);
    movie.pump(106);
    HDRSHOT_CHECK(system.faulted && !system.clock.last_anchor());
    AudioInput::Entry future;
    future.at = owner.host_snapshot;
    future.packet = NativeAudioPacket{movie.origin + 751ms, recording_audio_rate, {}, 2,
                                      std::vector<float>(96, .1F)};
    owner.stage_audio(Source::system, std::move(future));
    movie.pump(107);
    HDRSHOT_CHECK(system.faulted && !system.clock.last_anchor());
    movie.send(Source::system, 108);
    movie.pump(108);
    HDRSHOT_CHECK(system.faulted);
    movie.send(Source::system, 109);
    movie.pump(109);
    HDRSHOT_CHECK(!system.faulted && system.last_level == levels[1].at);
    owner.check_audio_sources(owner.host_snapshot + 860ms);
    HDRSHOT_CHECK(system.faulted && !owner.boundary);
  }
}

void startup_fault_preserves_failure() {
  TestFiles files;
  ResolvedRecording mode{};
  mode.audio.microphone = true;
  Capture owner{{{88}, mode, {}}, [](SessionId, RecordingEvent) {}, files};
  owner.audio.emplace(88, recording_media::Selection{false, true}, recording_audio_rate, audio_limits);
  owner.stage_microphone_audio({});
  owner.drain_audio_ingress({});
  auto outcome = owner.stopped_before_begin();
  HDRSHOT_CHECK(outcome && std::holds_alternative<RecordingFailure>(*outcome));
  HDRSHOT_CHECK(std::get<RecordingFailure>(*outcome).error.safe_context.at("reason") ==
                "recording_audio_continuity");
  for (bool denied : {true, false}) {
    Capture pending{{{89}, mode, {}}, [](SessionId, RecordingEvent) {}, files};
    pending.audio.emplace(89, recording_media::Selection{false, true}, recording_audio_rate, audio_limits);
    const auto origin = media_time(pending.host_pts).value();
    for (std::uint64_t i = 0; i < 40; ++i)
      pending.stage_microphone_audio(NativeAudioPacket{origin + i * 1ms, 48000, i * 48, 1,
                                                      std::vector<float>(48, 0.25F)});
    if (denied) pending.microphone_changed(true);
    else pending.stage_microphone_audio({});
    pending.drain_audio_ingress({});
    pending.admit_first(nullptr, pending.host_pts, origin, RecordingClock::now());
    auto stopped = pending.stopped_before_begin();
    HDRSHOT_CHECK(!pending.first_accepted && stopped && std::holds_alternative<RecordingFailure>(*stopped));
    HDRSHOT_CHECK(std::get<RecordingFailure>(*stopped).error.safe_context.at("reason") ==
                  (denied ? "microphone_permission_denied" : "recording_audio_continuity"));
  }
}

enum class StalledPrefix { none, single_frame, after_pause, revise_stop, stop_before_acceptance };

void writer_stall_prefix(StalledPrefix scenario) {
  QTemporaryDir directory;
  TestFiles files;
  const RecordingAudioSelection selected{true, true};
  const ResolvedRecording mode{{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}},
      {RecordingRange::sdr}, RecordingChroma::yuv420, {}, selected};
  const SessionId attempt{4};
  Capture owner(RecordingRequest{attempt, mode, directory.path().toStdString()},
      [](SessionId, RecordingEvent) {}, files);
  const auto path = owner.file.prepare(files, owner.request.output_directory);
  HDRSHOT_CHECK(path.has_value());
  owner.audio.emplace(attempt.value, recording_media::Selection{true, true}, recording_audio_rate,
                      recording_media::QueueLimits{96000, 256});
  const auto layout = owner.audio->tracks();
  HDRSHOT_CHECK(owner.pcm.open(path.value(), layout) && owner.writer.open(file_url(path.value()), nullptr, layout));

  const auto origin = media_time(owner.host_pts).value();
  HDRSHOT_CHECK(owner.timeline.start(origin));
  const bool paused = scenario == StalledPrefix::after_pause || scenario == StalledPrefix::revise_stop;
  if (paused) {
    HDRSHOT_CHECK(owner.timeline.pause(origin + 50ms, origin + 50ms));
    HDRSHOT_CHECK(owner.timeline.resume(origin + 180ms, origin + 180ms));
  }
  owner.first_accepted = owner.host_snapshot + (paused ? 15ms : 250ms);
  HDRSHOT_CHECK(make_encoder(mode, nullptr, nullptr, &owner.encoder) == noErr);
  const auto first = pixel(mode, 100);
  Writer* writer = &owner.writer;
  HDRSHOT_CHECK(VTCompressionSessionEncodeFrameWithOutputHandler(owner.encoder, first, owner.host_pts,
      kCMTimeInvalid, nullptr, nullptr, ^(OSStatus status, VTEncodeInfoFlags, CMSampleBufferRef sample) {
        if (!status && sample && sync_sample(sample)) writer->receive(sample);
      }) == noErr);
  CFRelease(first);
  HDRSHOT_CHECK(VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid) == noErr);
  dispose_encoder(std::exchange(owner.encoder, nullptr));
  HDRSHOT_CHECK(owner.writer.tail && !CMTIME_IS_NUMERIC(owner.writer.written_through));
  owner.first_sync = true;

  constexpr std::size_t complete_frames = 4801;
  if (scenario != StalledPrefix::none) {
    for (std::size_t begin = 0; begin < complete_frames; begin += 1024) {
      const auto count = std::min<std::size_t>(1024, complete_frames - begin);
      recording_media::Batch shared{begin, count, {}, std::vector<std::vector<float>>(layout.size())};
      for (std::size_t position = begin; position < begin + count; ++position) {
        const float system = signal(400, position);
        const float mic = signal(900, position);
        shared.interleaved[0].insert(shared.interleaved[0].end(), {system + mic, system * .5F + mic});
        shared.interleaved[1].insert(shared.interleaved[1].end(), {system, system * .5F});
        shared.interleaved[2].push_back(mic);
      }
      HDRSHOT_CHECK(owner.writer.append_audio(shared) && owner.pcm.append(shared));
    }
  }
  std::this_thread::sleep_until(owner.host_snapshot + 300ms);
  if (scenario == StalledPrefix::stop_before_acceptance)
    owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 95ms, 1});
  const bool recoverable = owner.stop_for_audio_writer_stall();
  HDRSHOT_CHECK(recoverable == (scenario != StalledPrefix::none));
  if (recoverable) {
    const auto expected_prefix = scenario == StalledPrefix::stop_before_acceptance ? 95ms :
        (paused ? 230'020'833ns : 100'020'833ns);
    HDRSHOT_CHECK(owner.stalled_audio_prefix == origin + expected_prefix);
  }
  unsigned validations = 0;
  const auto result = owner.finish_recording(path.value(), noErr, [&](NSURL* movie, const ResolvedRecording& actual) {
    ++validations;
    HDRSHOT_CHECK(validations <= 3);
    const QDir pending = QFileInfo(path.value()).dir();
    HDRSHOT_CHECK(QFile::exists(path.value()));
    HDRSHOT_CHECK(pending.entryList({QStringLiteral("trimmed-*.mp4")}, QDir::Files).size() == 1);
    if (scenario == StalledPrefix::revise_stop && validations == 1)
      owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 228ms, 1});
    const auto duration = verified_duration(movie, actual);
    HDRSHOT_CHECK(duration > 0ns);
    if (scenario == StalledPrefix::revise_stop && validations >= 2) {
      // Tighten after validation, then repeat the same cutoff with a new version.
      owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 225ms, validations});
    }
    return duration;
  });
  if (scenario == StalledPrefix::none) {
    const auto& failure = std::get<RecordingFailure>(result);
    HDRSHOT_CHECK(failure.error.safe_context.at("reason") == "recording_media_stalled" && !failure.recovery_path);
  } else if (scenario == StalledPrefix::stop_before_acceptance) {
    HDRSHOT_CHECK(std::holds_alternative<RecordingCancelled>(result));
  } else {
    const auto& receipt = std::get<RecordingReceipt>(result);
    const auto expected = scenario == StalledPrefix::revise_stop ? 95ms : 100'020'833ns;
    HDRSHOT_CHECK(std::chrono::abs(receipt.duration - expected) <= 1667ns);
    HDRSHOT_CHECK(receipt.interruption && receipt.interruption->error.safe_context.at("reason") ==
        "recording_media_stalled");
    HDRSHOT_CHECK(validations == (scenario == StalledPrefix::revise_stop ? 3U : 1U));
    HDRSHOT_CHECK(QDir(directory.path()).entryList(QDir::Files).size() == 1);
    read_tones(receipt, layout, expected, std::nullopt, false);
  }
  owner.writer.close();
  owner.file = {};
}

void stalled_writer_keeps_only_proven_media() {
  for (const auto scenario : {StalledPrefix::none, StalledPrefix::single_frame, StalledPrefix::after_pause,
                              StalledPrefix::revise_stop, StalledPrefix::stop_before_acceptance})
    writer_stall_prefix(scenario);
}

void deferred_cleanup_and_recovery() {
  QTemporaryDir folder;
  HDRSHOT_CHECK(folder.isValid());
  TestFiles files;
  QtRecordingFile file;
  const auto source = file.prepare(files, folder.path().toStdString());
  HDRSHOT_CHECK(source.has_value());
  const auto write = [](const QString& path, const QByteArray& bytes) {
    QFile movie(path);
    HDRSHOT_CHECK(movie.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    HDRSHOT_CHECK(movie.write(bytes) == bytes.size());
  };
  write(source.value(), "original");
  const auto obsolete = file.prepare_trimmed_path();
  write(obsolete, "obsolete");
  file.discard_trimmed(source.value());
  HDRSHOT_CHECK(QFile::exists(source.value()));

  // Deny unlink in the attempt directory, then deny rename into the
  // destination. Restore both before checking the failure paths.
  const auto pending = QFile::encodeName(QFileInfo(source.value()).absolutePath());
  HDRSHOT_CHECK(chmod(pending.constData(), 0500) == 0);
  file.discard_trimmed(obsolete);
  HDRSHOT_CHECK(chmod(pending.constData(), 0700) == 0);
  HDRSHOT_CHECK(QFile::exists(obsolete));
  const auto latest = file.prepare_trimmed_path();
  write(latest, "verified");
  file.discard_trimmed(obsolete);
  HDRSHOT_CHECK(QFile::exists(obsolete));

  const auto destination = QFile::encodeName(folder.path());
  HDRSHOT_CHECK(chmod(destination.constData(), 0500) == 0);
  const auto result = file.publish(latest);
  HDRSHOT_CHECK(chmod(destination.constData(), 0700) == 0);
  HDRSHOT_CHECK(!result && result.error().recovery_path == latest.toStdString());
  HDRSHOT_CHECK(!QFile::exists(obsolete) && !QFile::exists(source.value()));
  file.discard_trimmed(latest);
  file = {};
  QFile recovery(latest);
  HDRSHOT_CHECK(recovery.open(QIODevice::ReadOnly) && recovery.readAll() == "verified");
}

void rejected_startup_frames_do_not_own_t0() {
  run_adapter({true, true}, false, false, SystemStimulus::ordinary, true);
}
void finite_and_nonfinite_source() {
  run_adapter({true, true}, false, false, SystemStimulus::over_unity);
  run_adapter({true, true}, false, false, SystemStimulus::nonfinite);
}

}  // namespace
}  // namespace hdrshot

int main() {
  @autoreleasepool {
    return hdrshot::test::run({
        {"native adapters produce zero, one and three tracks through Capture", hdrshot::track_matrix},
        {"explicit Display P3 produces P3-D65 and sRGB HEVC tags", hdrshot::explicit_p3},
        {"logging gates and native failure before cleanup", hdrshot::recording_logging_intervals_are_independent},
        {"native pause and earlier stop physically rebuild the AAC prefix", hdrshot::pause_and_earlier_cutoff},
        {"missing microphone tail keeps video and system through user stop", hdrshot::missing_microphone_tail},
        {"two staggered drops and both failed tracks preserve 10s", hdrshot::staggered_gaps_and_both_sources_lost},
        {"512-block pressure preserves the healthy 1ms lane", hdrshot::pressure_preserves_the_other_lane},
        {"persistent malformed microphone packets cannot starve system audio",
         hdrshot::sustained_invalid_ingress_cannot_starve_the_other_lane},
        {"1ms input while awaiting a protected resume frame", hdrshot::resume_candidates_preserve_early_audio},
        {"writer delay cannot expire a pending real packet", hdrshot::blocked_received_audio_survives_the_expiry_watermark},
        {"stop keeps a late crossing tail, never 1ms suffixes", hdrshot::cutoff_admits_late_tail_and_rejects_suffix},
        {"FIFO loss, silence, clock faults and microphone closure", hdrshot::faults_respect_input_order_and_pause},
        {"first packet error still fails startup", hdrshot::startup_fault_preserves_failure},
        {"native stalled AAC keeps the proved two-source prefix and any earlier cutoff",
         hdrshot::stalled_writer_keeps_only_proven_media},
        {"failed obsolete cleanup cannot discard the retained movie", hdrshot::deferred_cleanup_and_recovery},
        {"stale or unproved startup frames cannot own the accepted token or AAC zero",
         hdrshot::rejected_startup_frames_do_not_own_t0},
        {"native device anchors and anonymous PCM storage", hdrshot::clock_and_private_spool},
        {"native input preserves source headroom and recovers after nonfinite PCM", hdrshot::finite_and_nonfinite_source},
    });
  }
}

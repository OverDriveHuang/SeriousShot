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
  unsigned prepared{};
  Result<bool, Error> prepare_directory(const std::string&) override {
    ++prepared;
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

CMSampleBufferRef system_packet(CMTime start, std::uint64_t position, unsigned frequency, SystemStimulus stimulus) {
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
  CFRelease(memory);
  CFRelease(format);
  return sample;
}

void send_system(Capture& owner, CMTime start, std::uint64_t position, unsigned frequency,
                 SystemStimulus stimulus) {
  const auto sample = system_packet(start, position, frequency, stimulus);
  AudioInput::Entry entry;
  entry.packet = read_system_audio(sample, &entry.issue);
  entry.generation = 1;
  owner.stage_audio(Source::system, std::move(entry));
  CFRelease(sample);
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
  owner.stage_audio(Source::microphone, {.packet = packet, .generation = 1});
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
                MediaTime total, std::optional<MediaTime> splice, bool over_unity, bool dynamic = false) {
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
    if (dynamic) {
      HDRSHOT_CHECK(mono.size() >= static_cast<std::size_t>(expected_frames.value));
      const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(total);
      for (unsigned second = 1; second < seconds.count(); second += 2) {
        const auto middle = static_cast<std::size_t>(second * recording_audio_rate);
        const auto audible = [&](unsigned tone) {
          return magnitude(tone, middle - 6000, middle + 6000) > .19;
        };
        HDRSHOT_CHECK(audible(400) == (second >= 10 && second < 20 &&
            expected.kind != recording_media::TrackKind::microphone));
        HDRSHOT_CHECK(audible(900) == (second >= 20 && second < 30 &&
            expected.kind != recording_media::TrackKind::system));
      }
      continue;
    }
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
        if (auto value = std::get_if<RecordingStopCutoffInstalled>(&event)) stop_acks.push_back(value->version);
      }, files);
  auto& owner = *capture;
  const auto path = owner.file.prepare(files, owner.request.output_directory);
  HDRSHOT_CHECK(path.has_value());
  owner.audio.emplace(attempt.value, recording_audio_rate, recording_media::QueueLimits{96000, 256});
  for (auto source : audio_sources) {
    if (selected.includes(public_audio_source(source)))
      owner.change_audio(source, 1, true, owner.host_snapshot);
  }
  const auto layout = recording_media::tracks_for({selected.system, selected.microphone});
  HDRSHOT_CHECK(owner.pcm.open(path.value()));
  HDRSHOT_CHECK(owner.writer.open_video_source(file_url(path.value()), nullptr));
  HDRSHOT_CHECK(make_encoder(mode, &Capture::encoded, &owner, &owner.encoder) == noErr);
  if (reject_stale_start) {
    AdapterPixel converter;
    const auto old = owner.source_time(owner.host_snapshot - 20ms);
    auto foreign_epoch = owner.source_time(RecordingClock::now());
    ++foreign_epoch.epoch;
    const auto future = owner.source_time(RecordingClock::now() + 500ms);
    for (const auto [source, snapshot] : {std::pair{old, false}, std::pair{kCMTimeInvalid, true},
        std::pair{foreign_epoch, true}, std::pair{future, true}}) {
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
        return verified_recording_duration(movie, actual);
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
  HDRSHOT_CHECK(receipt.resolved.audio == selected && receipt.used_audio == selected && std::chrono::abs(receipt.duration - expected) <= 1667ns);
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
    HDRSHOT_CHECK(end <= owner.pcm.frames() && end > begin && owner.pcm.rewind({true, true}));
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
      const auto fault = std::ranges::find_if(details, [](const auto& item) {
        return item.source == RecordingAudioSource::system && item.kind == DiagnosticKind::fault &&
               item.reason == "nonfinite" && item.source_generation == 1;
      });
      HDRSHOT_CHECK(fault != details.end());
      HDRSHOT_CHECK(std::any_of(fault + 1, details.end(), [&](const auto& item) {
        return item.source == fault->source && item.at > fault->at &&
               item.kind == DiagnosticKind::recovered && item.source_generation == 1;
      }));
    }
    read_video_markers(receipt);
  }
  const bool over_unity = stimulus == SystemStimulus::over_unity;
  read_tones(receipt, layout, expected, edit ? std::optional{paused->elapsed} : std::nullopt, over_unity);
  if (over_unity) {
    HDRSHOT_CHECK(owner.pcm.rewind({true, true}));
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

  explicit PacketMovie(recording_media::QueueLimits limits = audio_limits, bool armed = true) {
    if (!armed) owner.request.resolved.audio = {};
    auto prepared = owner.file.prepare(files, owner.request.output_directory);
    HDRSHOT_CHECK(prepared.has_value());
    path = prepared.value();
    owner.audio.emplace(attempt.value, recording_audio_rate, limits);
    HDRSHOT_CHECK(owner.pcm.open(path));
    HDRSHOT_CHECK(owner.writer.open_video_source(file_url(path), nullptr));
    HDRSHOT_CHECK(make_encoder(mode, &Capture::encoded, &owner, &owner.encoder) == noErr);
    if (armed) {
      for (auto source : audio_sources) owner.change_audio(source, 1, true, owner.host_snapshot);
      for (int i : {0, 1}) for (auto source : audio_sources) send(source, i);
    }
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

  void send(Source source, int slot, bool marker = false, bool silence = false,
            std::uint64_t generation = 1) {
    AudioInput::Entry entry;
    entry.at = owner.host_snapshot + slot * 1ms;
    entry.generation = generation;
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
    HDRSHOT_CHECK(owner.pcm.rewind({true, true}));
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
    for (int i = 0; i < (slot == 20 ? 33 : 32); ++i)
      owner.stage_audio(Source::microphone, {.generation = 1});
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
    owner.change_audio(Source::microphone, 1, false, owner.host_snapshot + 56ms,
                       denied ? RecordingSourceError::permission_denied : RecordingSourceError::disconnected);
    movie.send(Source::microphone, 56);
    HDRSHOT_CHECK(system.queue.size() == max_audio_packets + 1 &&
                  system.queue.back().sequence == 99 && system.queue.back().count == 4);
    owner.drain_audio_ingress({});
    movie.send(Source::system, 102, false, true);
    movie.send(Source::system, 103, false, true);
    movie.pump(103);
    HDRSHOT_CHECK(!owner.boundary && !owner.interruption && !mic.admitted && !mic.generation && mic.faulted);
    HDRSHOT_CHECK(mic.last_end == movie.origin + 55ms);
    HDRSHOT_CHECK(owner.audio->level(Source::microphone).state == SourceState::unselected);
    HDRSHOT_CHECK(system.rejected == 4 && system.had_fault && !system.faulted &&
                  system.last_end == movie.origin + 103ms);
    HDRSHOT_CHECK(owner.audio->level(Source::system).state == SourceState::available &&
                  owner.audio->level(Source::system).peak == 0.F);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .005, false);
    std::vector<RecordingDiagnostic> facts;
    for (const auto& event : *movie.events)
      if (const auto* detail = std::get_if<RecordingDiagnostic>(&event)) facts.push_back(*detail);
    HDRSHOT_CHECK(std::ranges::any_of(facts, [=](const auto& detail) {
      return detail.source == RecordingAudioSource::microphone && detail.source_generation == 1 &&
          detail.reason == (denied ? "microphone_permission_denied" : "microphone_input");
    }));
    HDRSHOT_CHECK(std::ranges::any_of(facts, [](const auto& detail) {
      return detail.source == RecordingAudioSource::system && detail.kind == DiagnosticKind::recovered;
    }));
    const auto prior_level = system.last_level;
    HDRSHOT_CHECK(owner.timeline.pause(movie.origin + 104ms, movie.origin + 104ms));
    movie.send(Source::system, 101);
    movie.pump(106);
    HDRSHOT_CHECK(system.faulted && !system.clock.last_anchor());
    AudioInput::Entry future;
    future.at = owner.host_snapshot;
    future.generation = 1;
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
    HDRSHOT_CHECK(!system.faulted && system.last_level == prior_level);
    owner.check_audio_sources(owner.host_snapshot + 860ms);
    HDRSHOT_CHECK(system.faulted && !owner.boundary);
  }
}

void startup_fault_preserves_video() {
  TestFiles files;
  for (const auto reason : {RecordingSourceError::permission_denied, RecordingSourceError::disconnected,
                            RecordingSourceError::none}) {
    ResolvedRecording mode{};
    mode.audio.microphone = true;
    Capture owner{{{88}, mode, {}}, [](SessionId, RecordingEvent) {}, files};
    owner.audio.emplace(88, recording_audio_rate, audio_limits);
    const auto origin = media_time(owner.host_pts).value();
    owner.change_audio(Source::microphone, 1, true, owner.host_snapshot);
    if (reason == RecordingSourceError::none)
      owner.stage_audio(Source::microphone, {.generation = 1});
    else
      owner.change_audio(Source::microphone, 1, false, owner.host_snapshot, reason);
    owner.drain_audio_ingress({});
    HDRSHOT_CHECK(owner.input(Source::microphone).faulted && !owner.stopped_before_begin());
    HDRSHOT_CHECK(!owner.needs_startup_snapshot(origin));
    owner.admit_first(nullptr, owner.host_pts, origin, RecordingClock::now());
    HDRSHOT_CHECK(owner.first_accepted && !owner.stopped_before_begin() &&
                  owner.timeline.origin() == origin && !owner.interruption);
    HDRSHOT_CHECK(owner.audio->used_through(owner.timeline, origin + 1s).microphone ==
                  (reason == RecordingSourceError::none));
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
  owner.audio.emplace(attempt.value, recording_audio_rate, recording_media::QueueLimits{96000, 256});
  for (auto source : audio_sources) owner.change_audio(source, 1, true, owner.host_snapshot);
  owner.drain_audio_ingress({});
  const auto layout = owner.audio->tracks();
  HDRSHOT_CHECK(owner.pcm.open(path.value()) && owner.writer.open_video_source(file_url(path.value()), nullptr));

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
      shared.active_mask = 3;
      HDRSHOT_CHECK(owner.pcm.append(std::move(shared)));
    }
  }
  std::this_thread::sleep_until(owner.host_snapshot + 300ms);
  if (scenario == StalledPrefix::stop_before_acceptance)
    owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 95ms, 1});
  HDRSHOT_CHECK(owner.pcm.drain());
  HDRSHOT_CHECK(!owner.stop_for_audio_failure({{}, recording_error(ErrorCode::capture_failed,
                                                                 "recording_media_stalled")}));
  HDRSHOT_CHECK(owner.audio_stalled && owner.pcm.frames() ==
      (scenario == StalledPrefix::none ? 0U : complete_frames));
  unsigned validations = 0;
  const auto result = owner.finish_recording(path.value(), noErr, [&](NSURL* movie, const ResolvedRecording& actual) {
    ++validations;
    HDRSHOT_CHECK(validations <= 3);
    const QDir pending = QFileInfo(path.value()).dir();
    HDRSHOT_CHECK(QFile::exists(path.value()));
    HDRSHOT_CHECK(pending.entryList({QStringLiteral("trimmed-*.mp4")}, QDir::Files).size() ==
                  (scenario == StalledPrefix::none ? 0 : 1));
    if (scenario == StalledPrefix::revise_stop && validations == 1)
      owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 228ms, 1});
    const auto duration = verified_recording_duration(movie, actual);
    HDRSHOT_CHECK(duration > 0ns);
    if (scenario == StalledPrefix::revise_stop && validations >= 2) {
      // Tighten after validation, then repeat the same cutoff with a new version.
      owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 225ms, validations});
    }
    return duration;
  });
  if (scenario == StalledPrefix::none) {
    HDRSHOT_CHECK(std::holds_alternative<RecordingReceipt>(result));
    const auto& receipt = std::get<RecordingReceipt>(result);
    HDRSHOT_CHECK(receipt.interruption && receipt.interruption->error.safe_context.at("reason") ==
        "recording_media_stalled" && receipt.used_audio == RecordingAudioSelection{});
    read_tones(receipt, {}, receipt.duration, {}, false);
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

void changing_sources_and_revised_layout() {
  PacketMovie movie(audio_limits, false);
  auto& owner = movie.owner;
  const auto change = [&](Source source, bool value, int at) {
    owner.change_audio(source, 1, value, owner.host_snapshot + at * 1ms);
  };
  for (int slot = 0; slot <= 40000; ++slot) {
    if (slot == 10000) change(Source::system, true, slot);
    // Include the clock anchor for the last eligible 1ms packet. Even if
    // drained after the close, that last packet must survive exactly once.
    if (10000 <= slot && slot <= 20000) movie.send(Source::system, slot);
    if (slot == 20000) {
      change(Source::system, false, slot);
      change(Source::microphone, true, slot);
    }
    if (20000 <= slot && slot <= 30000) movie.send(Source::microphone, slot);
    if (slot == 30000) change(Source::microphone, false, slot);
    if (slot % 20 == 0) movie.pump(slot);
    if (slot > 0 && slot < 40000 && slot % 5000 == 0) movie.frame(slot);
  }
  owner.stop({movie.attempt, RecordingStopReason::user, owner.host_snapshot + 40s, 1});
  const std::array<RecordingAudioSelection, 3> layouts{{{true, true}, {true, false}, {}}};
  const std::array durations{40s, 15s, 5s};
  std::size_t passes = 0;
  const auto result = owner.finish_recording(movie.path, noErr, [&](NSURL* url, const ResolvedRecording& mode) {
    HDRSHOT_CHECK(passes < layouts.size() && mode.audio == layouts[passes]);
    const auto duration = verified_recording_duration(url, mode);
    HDRSHOT_CHECK(std::chrono::abs(duration - durations[passes]) <= 1667ns);
    const auto layout = recording_media::tracks_for({mode.audio.system, mode.audio.microphone});
    read_tones({mode, duration, url.path.UTF8String}, layout, duration, {}, false, true);
    if (++passes < layouts.size())
      owner.stop({movie.attempt, RecordingStopReason::user, owner.host_snapshot + durations[passes], passes + 1});
    return duration;
  });
  HDRSHOT_CHECK(passes == 3 && std::holds_alternative<RecordingReceipt>(result));
  const auto& receipt = std::get<RecordingReceipt>(result);
  HDRSHOT_CHECK(!receipt.interruption && receipt.used_audio == RecordingAudioSelection{});
  HDRSHOT_CHECK(QDir(movie.directory.path()).entryList(QDir::Files).size() == 1);
  HDRSHOT_CHECK(owner.pcm.frames() == 40U * recording_audio_rate);
  movie.verify_pcm([](auto frame) {
    const auto second = frame / recording_audio_rate;
    return std::pair{second >= 10 && second < 20 ? signal(400, frame) : 0.F,
                     second >= 20 && second < 30 ? signal(900, frame) : 0.F};
  });
}

struct MemoryCast final : CastSink {
  struct Sound {
    std::uint64_t generation, revision;
    std::int64_t pts, floor;
    std::vector<std::int16_t> stereo;
  };
  struct Change {
    std::uint64_t revision;
    std::int64_t pts;
    std::uint8_t mask;
    bool operator==(const Change&) const = default;
  };
  CastVideoPlan plan{1, 1000000, 1000000, 30, false, true, 7};
  std::vector<Sound> sound;
  std::vector<Change> changes;
  std::uint64_t revoked{};
  unsigned offers{}, applied{}, closed{};
  bool accept{true}, acknowledge{true}, configured{}, idr{}, order_ok{true};

  bool configure_video(int width, int height, CastPreference preference, CastFrameRate fps) override {
    configured = width == 320 && height == 180 && preference == CastPreference::smooth &&
                 fps == CastFrameRate::fps_30;
    return configured;
  }
  CastVideoPlan video_plan() const override { return plan; }
  bool video(const CastVideoPlan& submitted, std::int64_t pts, bool key,
             std::span<const std::uint8_t> bytes, std::uint64_t capture) override {
    ++offers;
    unsigned mask = 0;
    for (std::size_t p = 0; p + 6 <= bytes.size(); ++p) {
      if (bytes[p] || bytes[p + 1] || bytes[p + 2] || bytes[p + 3] != 1) continue;
      const unsigned type = (bytes[p + 4] >> 1) & 63;
      if (type >= 32 && type <= 34) mask |= 1U << (type - 32);
      if (type == 19 || type == 20) mask |= 8U;
    }
    idr = mask == 15 && configured && submitted == plan && !capture && pts == 0 && key;
    return idr && accept;
  }
  void video_applied(const CastVideoApplied& actual) override {
    ++applied;
    order_ok &= idr && accept && offers == 1 && actual.generation == plan.generation &&
        actual.revision == plan.revision && actual.fps == plan.fps && actual.target_bps == plan.target_bps &&
        actual.peak_bps == plan.peak_bps && actual.first_pts_us == 0 && actual.status == CastVideoStatus::applied;
  }
  bool revoke_audio(std::uint64_t revision) noexcept override {
    revoked = revision;
    return acknowledge;
  }
  void audio_state(std::uint64_t revision, std::int64_t pts, std::uint8_t mask) override {
    changes.push_back({revision, pts, mask});
  }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts,
             std::int64_t floor, std::span<const std::int16_t> stereo) override {
    sound.push_back({generation, revision, pts, floor, {stereo.begin(), stereo.end()}});
  }
  void close() override { ++closed; }
};

ResolvedRecording control_mode(bool cast) {
  ResolvedRecording mode{{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}},
      {RecordingRange::sdr}, RecordingChroma::yuv420, {}};
  if (cast) {
    mode.target = RecordingTarget::cast;
    mode.cast_settings = RecordingCastSettings{};
    mode.format = cast_format(RecordingRange::sdr, *mode.cast_settings);
  }
  return mode;
}

void cast_observed_before_route_lock() {
  for (const auto source : audio_sources) {
    std::optional<NativeAudioPacket> queued;
    std::mutex route_lock;
    std::unique_lock hold(route_lock);
    auto waiting = dispatch_semaphore_create(0);
    mac_inputs::Callbacks route;
    route.stamp = [&]() -> std::optional<SessionId> {
      dispatch_semaphore_signal(waiting);
      std::lock_guard delayed(route_lock);
      return SessionId{19};
    };
    route.sample = [&](SessionId, std::optional<NativeAudioPacket> packet, AudioIssue) {
      queued = std::move(packet);
    };
    // The device's anchor is ahead, but this real callback enters before
    // the simulated approval. A read after the lock would pass the wrong side.
    auto observer = [[HdrShotSystemAudio alloc] initWithCallbacks:route];
    const auto format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:1];
    auto input = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:480];
    input.frameLength = 480;
    std::fill_n(input.floatChannelData[0], 480, .125f);
    const auto ahead = CMTimeAdd(mac_cast::host_time(), CMTimeMake(1, 2));
    auto timestamp = [AVAudioTime timeWithHostTime:CMClockConvertHostTimeToSystemUnits(ahead)
                                        sampleTime:0 atRate:48000];
    const auto sample = system_packet(ahead, 0, 440, SystemStimulus::ordinary);
    std::thread native([&] { @autoreleasepool {
      if (source == Source::microphone) mac_inputs::microphone_sample(route, input, timestamp);
      else [observer stream:(SCStream*)[NSObject new] didOutputSampleBuffer:sample ofType:SCStreamOutputTypeAudio];
    }});
    const auto blocked = dispatch_semaphore_wait(waiting, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    std::this_thread::sleep_for(2ms);
    const auto boundary = *media_time(mac_cast::host_time());
    hold.unlock();
    native.join();
    CFRelease(sample);
    HDRSHOT_CHECK(!blocked && queued && queued->start > boundary &&
                  queued->capture_floor && *queued->capture_floor < boundary);
    RecordingAudioClock clock;
    const auto result = clock.observe(std::move(*queued), RecordingAudioClock::Delivery::live,
                                      media_time(mac_cast::host_time()));
    HDRSHOT_CHECK(result.block && result.block->capture_floor && *result.block->capture_floor < boundary);
  }
}

void cast_native_evidence() {
  RecordingAudioClock clock;
  using enum RecordingAudioClock::Delivery;
  const auto packet = [](MediaTime original, int position) {
    return NativeAudioPacket{original, 48000, static_cast<unsigned>(position), 1, std::vector<float>(4800)};
  };
  const auto start = clock.observe(packet(3400ms, 0), live, 3510ms);
  HDRSHOT_CHECK(start.block && start.block->capture_floor == 3400ms);
  const auto adjusted = clock.observe(packet(3499ms, 4800), live, 3610ms);
  HDRSHOT_CHECK(adjusted.block && adjusted.block->source_time.begin == 3500ms &&
                adjusted.block->capture_floor == 3499ms);
  auto earlier = packet(3599ms, 9600);
  earlier.capture_floor = 3597ms;
  const auto native = clock.observe(std::move(earlier), live, 3700ms);
  HDRSHOT_CHECK(native.block && native.block->capture_floor == 3597ms);
  const auto arrived = clock.observe(packet(3699ms, 14400), live, 3698ms);
  HDRSHOT_CHECK(arrived.block && arrived.block->capture_floor == 3698ms);
  auto missing = packet(3799ms, 19200);
  missing.capture_floor.reset();
  auto unknown = clock.observe(std::move(missing), live, 3900ms);
  HDRSHOT_CHECK(unknown.block && !unknown.block->capture_floor);
  unknown = clock.observe(packet(3899ms, 24000), live);
  HDRSHOT_CHECK(unknown.block && !unknown.block->capture_floor);
}

void cast_admission_mix_and_revoke() {
  for (bool accept : {false, true}) {
    TestFiles files;
    auto cast = std::make_shared<MemoryCast>();
    cast->accept = accept;
    auto mode = control_mode(true);
    Capture owner(RecordingRequest{.attempt={31}, .resolved=mode, .output_directory={}, .cast=cast},
                  [](auto, auto){}, files);
    owner.audio.emplace(31, recording_audio_rate, audio_limits);
    owner.request.resolved.format.sdr_gamut = RecordingSdrGamut::display_p3;
    HDRSHOT_CHECK(!owner.configure_cast() && !cast->configured);
    owner.request.resolved = mode;
    HDRSHOT_CHECK(owner.configure_cast());
    HDRSHOT_CHECK(make_encoder(mode, Capture::encoded, &owner, &owner.encoder, true) == noErr);
    struct Guard {
      Capture& capture;
      ~Guard() { dispose_encoder(std::exchange(capture.encoder, nullptr)); }
    } guard{owner};
    HDRSHOT_CHECK(owner.configure_encoder() == noErr);
    AdapterPixel converter;
    HDRSHOT_CHECK(owner.submit({pixel(mode, 100), owner.host_pts}, converter));
    HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
    owner.process_encoded(true);
    HDRSHOT_CHECK(cast->idr && cast->offers == 1 && cast->order_ok);
    HDRSHOT_CHECK(owner.first_sync == accept && cast->applied == static_cast<unsigned>(accept));
    if (!accept) continue;

    const auto origin = *owner.timeline.origin();
    const auto stage = [&](Source source, std::uint64_t generation, int slot) {
      const bool system = source == Source::system;
      const unsigned channels = system ? 2 : 1;
      AudioInput::Entry entry;
      entry.at = owner.host_snapshot + slot * 10ms;
      entry.generation = generation;
      entry.packet = NativeAudioPacket{origin + slot * 10ms, recording_audio_rate, {}, channels,
          std::vector<float>(480 * channels, system ? .125F : .25F)};
      owner.stage_audio(source, std::move(entry));
    };
    const auto pump = [&](int count, short expected) {
      owner.drain_audio_ingress({});
      const auto through = origin + count * 10ms;
      HDRSHOT_CHECK(owner.service_audio(through, through));
      HDRSHOT_CHECK(cast->sound.size() == static_cast<std::size_t>(count));
      const auto& last = cast->sound.back();
      HDRSHOT_CHECK(last.stereo.size() == 960 && last.pts == (count - 1) * 10000 && last.floor == last.pts &&
                    last.generation == cast->plan.generation && last.revision == cast->changes.back().revision);
      HDRSHOT_CHECK(std::ranges::all_of(last.stereo, [=](short sample) { return sample == expected; }));
    };
    owner.change_audio(Source::system, 1, true, owner.host_snapshot);
    stage(Source::system, 1, 0);
    pump(1, 4096);
    owner.change_audio(Source::microphone, 1, true, owner.host_snapshot + 10ms);
    stage(Source::microphone, 1, 1);
    stage(Source::system, 1, 1);
    pump(2, 12288);
    owner.change_audio(Source::system, 1, false, owner.host_snapshot + 20ms);
    HDRSHOT_CHECK(cast->revoked == 2 && cast->changes.size() == 2);
    stage(Source::system, 1, 2);
    stage(Source::microphone, 1, 2);
    pump(3, 8192);
    owner.change_audio(Source::microphone, 1, false, owner.host_snapshot + 30ms);
    HDRSHOT_CHECK(cast->revoked == 3 && cast->changes.size() == 3);
    recording_media::Batch old{1440, 480, {}, {std::vector<float>(960, .25F)}};
    old.active_mask = 2;
    old.source_generation = {0, 1};
    old.capture_floor = origin + 30ms;
    owner.send_mix(old);
    owner.drain_audio_ingress({});
    HDRSHOT_CHECK((cast->changes == std::vector<MemoryCast::Change>{
        {1, 0, 1}, {2, 10000, 3}, {3, 20000, 2}, {4, 30000, 0}}));
    owner.change_audio(Source::microphone, 3, true, owner.host_snapshot + 30ms);
    stage(Source::microphone, 1, 3);
    owner.drain_audio_ingress({});
    owner.send_mix(old);
    HDRSHOT_CHECK(cast->sound.size() == 3 && cast->changes.back().revision == 5);
    stage(Source::microphone, 3, 3);
    pump(4, 8192);

    old.source_generation = {0, 3};
    old.first_frame = 1920;
    old.capture_floor.reset();
    owner.send_mix(old);
    old.capture_floor = origin - 1ns;
    owner.send_mix(old);
    HDRSHOT_CHECK(cast->sound.size() == 4);
    old.capture_floor = origin + 39999us + 999ns;
    owner.send_mix(old);
    HDRSHOT_CHECK(cast->sound.size() == 5 && cast->sound.back().pts == 40000 && cast->sound.back().floor == 39999);

    cast->acknowledge = false;
    owner.change_audio(Source::microphone, 3, false, owner.host_snapshot + 40ms);
    HDRSHOT_CHECK(cast->revoked == 5 && cast->closed == 1 && owner.boundary && owner.failure);
    HDRSHOT_CHECK(!files.prepared && !owner.writer.writer && !owner.pcm.frames());
  }
}

template<class Condition>
void wait_for_input(Condition ready) {
  const auto end = RecordingClock::now() + 2s;
  while (!ready() && RecordingClock::now() < end)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .002, false);
  HDRSHOT_CHECK(ready());
}

// Replaces only hardware and permission prompts. Production control workers,
// per-lane serial queues, identity checks and the main callback queue run.
struct NativeDouble : std::enable_shared_from_this<NativeDouble> {
  using Failure = RecordingSourceError;
  using Permission = RecordingAudioStatus;
  struct Driver final : mac_inputs::Device {
    std::shared_ptr<NativeDouble> state;
    explicit Driver(std::shared_ptr<NativeDouble> state) : state(std::move(state)) {}
    ~Driver() override {
      ++state->retiring;
      if (state->block)
        dispatch_semaphore_wait(state->release, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
      ++state->retired;
    }
    Failure health() override { return state->health; }
  };
  std::mutex mutex;
  std::vector<mac_inputs::Open> devices;
  std::vector<std::function<void(bool)>> prompts;
  std::atomic_bool regular{true}, block{}, safe{true}, block_lookup{}, lookup{};
  dispatch_semaphore_t release_lookup{dispatch_semaphore_create(0)};
  std::atomic<Permission> permission{Permission::available};
  std::atomic<Failure> health{Failure::none};
  std::atomic<unsigned> retiring{}, retired{}, requested{}, probes{}, reads{}, unregistered{};
  std::atomic<AudioDeviceID> selected{42};
  std::atomic_bool cold{};
  dispatch_semaphore_t warm{dispatch_semaphore_create(0)};
  dispatch_queue_t monitor{};
  std::function<void()> change;
  dispatch_semaphore_t release{dispatch_semaphore_create(0)};
  mac_inputs::Backend backend() {
    auto state = shared_from_this();
    return {
      [state](auto display) { return state->safe && display == 1; },
      [state](Source) {
        ++state->probes;
        return state->permission.load();
      },
      [state](Source, auto valid, auto reply) {
        if (!valid()) return;
        std::lock_guard lock(state->mutex);
        state->prompts.push_back(std::move(reply));
        ++state->requested;
      },
      [state](Source source, auto) -> std::string {
        if (source == Source::system) {
          if (state->block_lookup) {
            state->lookup = true;
            dispatch_semaphore_wait(state->release_lookup, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
          }
          return "display";
        }
        return state->regular ? "A" : "B";
      },
      [state](mac_inputs::Open request) {
        std::lock_guard lock(state->mutex);
        state->devices.push_back(std::move(request));
        return std::make_unique<Driver>(state);
      },
      [state](AudioDeviceID id, RecordingSourceDetail&) -> std::string {
        if (!id || state->selected != id) return {};
        return id == 42 && state->regular ? "A" : "B";
      },
      [state](RecordingSourceDetail&) {
        ++state->reads;
        if (state->cold)
          dispatch_semaphore_wait(state->warm, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
        return state->selected.load();
      },
      [state](dispatch_queue_t queue, auto changed, RecordingSourceDetail&) {
        state->monitor = queue;
        state->change = std::move(changed);
        return [state] {
          state->change = {};
          ++state->unregistered;
        };
      }
    };
  }
  void ready() {
    wait_for_input([&] { return reads.load() != 0; });
    dispatch_sync(monitor, ^{});
  }
  void select(AudioDeviceID id) {
    selected = id;
    dispatch_sync(monitor, ^{ change(); });
  }
  void answer(unsigned index, bool granted) {
    std::function<void(bool)> reply;
    {
      std::lock_guard lock(mutex);
      reply = prompts.at(index);
    }
    reply(granted);
  }
  std::size_t count() {
    std::lock_guard lock(mutex);
    return devices.size();
  }
  mac_inputs::Open last(Source source) {
    std::lock_guard lock(mutex);
    for (auto it = devices.rbegin(); it != devices.rend(); ++it)
      if (it->source == source) return *it;
    throw std::logic_error("no native open for this source");
  }
};

using Phase = RecordingSourcePhase;
using Identity = std::shared_ptr<const RecordingSourceIdentity>;
using Updates = std::vector<RecordingSourceUpdate>;

RecordingSourceCommand command_for(const std::shared_ptr<RecordingScopeGate>& gate, Source source,
                                   unsigned generation, bool enabled, Identity original = {}) {
  return {gate->scope, public_audio_source(source), generation, {}, enabled, RecordingClock::now(),
          control_mode(false).selection.display, gate, bool(original), std::move(original)};
}

struct InputScene {
  const std::shared_ptr<NativeDouble> native = std::make_shared<NativeDouble>();
  const std::shared_ptr<RecordingScopeGate> gate = std::make_shared<RecordingScopeGate>(36);
  const std::shared_ptr<mac_inputs::Inputs> inputs = std::make_shared<mac_inputs::Inputs>(gate, native->backend());
  const std::shared_ptr<Updates> events = std::make_shared<Updates>();
  explicit InputScene(bool cold = false) {
    native->cold = cold;
    inputs->observe();
    if (!cold) native->ready();
  }
  ~InputScene() {
    native->cold = false;
    dispatch_semaphore_signal(native->warm);
    native->block = native->block_lookup = false;
    dispatch_semaphore_signal(native->release_lookup);
    dispatch_semaphore_signal(native->release);
    inputs->stop_producer();
    inputs->wait_for_retirement();
  }
  void change(Source source, unsigned generation, bool enabled, Identity previous = {}) {
    auto command = command_for(gate, source, generation, enabled, std::move(previous));
    HDRSHOT_CHECK(inputs->command(command, [events = events](auto update) { events->push_back(update); }));
  }
  RecordingSourceUpdate next(Source source, unsigned generation, Phase phase,
                             std::optional<SessionId> attempt = {}) {
    RecordingSourceUpdate result;
    wait_for_input([&] {
      for (const auto& event : *events) {
        if (event.scope == gate->scope && event.attempt == attempt &&
            event.source == public_audio_source(source) && event.generation == generation &&
            event.phase == phase) {
          result = event;
          return true;
        }
      }
      return false;
    });
    return result;
  }
};

void query_and_pending_permission_are_scoped() {
  TestFiles files;
  auto native = std::make_shared<NativeDouble>();
  auto observed = std::make_shared<std::vector<OperationId>>();
  MacRecordingPort port(files, {}, [](RecordingQuery query) {
    return ResolveResult::success(control_mode(query.target == RecordingTarget::cast));
  }, native->backend());
  const auto query = [&](std::uint64_t id, bool cast) {
    const auto mode = control_mode(cast);
    port.resolve({{id}, mode.selection, mode.format, {}, mode.target, mode.cast_settings},
        [observed](auto id, auto) { observed->push_back(id); });
  };
  query(1, false);
  query(2, true);
  query(3, false);
  port.cancel_resolve({1});
  wait_for_input([&] { return observed->size() == 2; });
  HDRSHOT_CHECK(((*observed)[0] == OperationId{2} && (*observed)[1] == OperationId{3}));
  HDRSHOT_CHECK(!native->probes && !native->count());

  native->permission = RecordingAudioStatus::permission_required;
  auto gate = std::make_shared<RecordingScopeGate>(24);
  port.prepare_audio_scope(gate);
  native->ready();
  HDRSHOT_CHECK(!native->probes && !native->requested && !native->count());
  auto old = command_for(gate, Source::microphone, 1, true);
  HDRSHOT_CHECK(port.set_audio_source(old, {}));
  wait_for_input([&] { return native->requested == 1; });
  HDRSHOT_CHECK(port.set_audio_source(command_for(gate, Source::microphone, 2, false), {}));
  HDRSHOT_CHECK(!port.set_audio_source(old, {}));
  HDRSHOT_CHECK(port.set_audio_source(command_for(gate, Source::microphone, 3, true), {}));
  wait_for_input([&] { return native->requested == 2; });
  native->answer(0, true);
  auto released = std::make_shared<int>();
  gate->close(RecordingClock::now());
  HDRSHOT_CHECK(port.close_audio_scope(24, [released] { ++*released; }));
  wait_for_input([&] { return *released == 1; });
  HDRSHOT_CHECK(native->unregistered == 1);
  native->permission = RecordingAudioStatus::available;
  native->answer(1, true);
  HDRSHOT_CHECK(!native->count() && !port.set_audio_source(old, {}));

  auto fresh = std::make_shared<RecordingScopeGate>(25);
  HDRSHOT_CHECK(port.set_audio_source(command_for(fresh, Source::system, 1, true), {}));
  wait_for_input([&] { return native->count() == 1; });
  HDRSHOT_CHECK(native->last(Source::system).source == Source::system);
  fresh->interrupt(RecordingClock::now());
  HDRSHOT_CHECK(port.close_audio_scope(25, [released] { ++*released; }));
  wait_for_input([&] { return *released == 2; });
  HDRSHOT_CHECK(native->retired == 1 && native->count() == 1);
}

void exact_endpoint_and_deferred_retirement() {
  const auto mic = Source::microphone;
  InputScene scene;
  auto native = scene.native;
  scene.change(mic, 1, true);
  const auto original = scene.next(mic, 1, Phase::active).identity;
  HDRSHOT_CHECK(original && original->retry_valid());
  const auto old = native->last(mic).callbacks;
  native->block = true;
  scene.change(mic, 2, false);
  wait_for_input([&] { return native->retiring == 1; });
  HDRSHOT_CHECK(!old.stamp() && original->retry_valid());
  scene.change(mic, 3, true, original);
  scene.change(mic, 4, false);
  scene.change(mic, 5, true, original);
  scene.change(Source::system, 1, true);
  const auto system = scene.next(Source::system, 1, Phase::active).identity;
  HDRSHOT_CHECK(native->count() == 2 && native->retired == 0 && system && system != original);
  native->block = false;
  dispatch_semaphore_signal(native->release);
  const auto current = scene.next(mic, 5, Phase::active).identity;
  HDRSHOT_CHECK(native->count() == 3 && current && current != original && current->retry_valid());
  old.failed(RecordingSourceError::disconnected);
  HDRSHOT_CHECK(current->retry_valid() && system->retry_valid());
  native->last(mic).callbacks.failed(RecordingSourceError::disconnected);
  // This must already be false before any GUI completion can have run.
  HDRSHOT_CHECK(!current->retry_valid() && original->retry_valid() && system->retry_valid());
  scene.next(mic, 5, Phase::failed);

  scene.change(mic, 6, true, current);
  scene.next(mic, 6, Phase::failed);
  native->regular = false;
  scene.change(mic, 7, true, original);
  scene.next(mic, 7, Phase::failed);
  native->regular = true;
  scene.change(mic, 8, true, system);
  scene.next(mic, 8, Phase::failed);
  HDRSHOT_CHECK(native->count() == 3);
  scene.change(mic, 9, true);
  auto last = scene.next(mic, 9, Phase::active).identity;
  auto callbacks = native->last(mic).callbacks;
  native->block = true;
  scene.gate->interrupt(RecordingClock::now());
  HDRSHOT_CHECK(!callbacks.stamp() && !callbacks.valid());
  auto released = std::make_shared<int>();
  scene.inputs->close([released] { ++*released; });
  wait_for_input([&] { return native->retiring == 4; });
  HDRSHOT_CHECK(!*released && !scene.inputs->command(command_for(scene.gate, mic, 10, true), {}));
  callbacks.failed(RecordingSourceError::disconnected);
  HDRSHOT_CHECK(last && !last->retry_valid());
  native->block = false;
  dispatch_semaphore_signal(native->release);
  dispatch_semaphore_signal(native->release);
  wait_for_input([&] { return *released == 1; });
  HDRSHOT_CHECK(native->retired == 4 && system->retry_valid());
}

void promotion_replaces_only_unprotected_streams() {
  for (const auto pending : {false, true}) {
    InputScene scene;
    const auto system = Source::system;
    const auto mic = Source::microphone;
    const auto native = scene.native;
    scene.change(mic, 1, true);
    const auto selected = scene.next(mic, 1, Phase::active);
    const auto microphone = native->last(mic).callbacks;
    const auto preview = microphone.stamp();
    HDRSHOT_CHECK(preview && !preview->value && selected.identity);
    auto packet = [](MediaTime start, float value) {
      return NativeAudioPacket{start, recording_audio_rate, {}, 1, std::vector<float>(480, value)};
    };
    microphone.sample(*preview, packet(1ms, .9F), {});
    wait_for_input([&] {
      return std::ranges::any_of(*scene.events, [](auto& e) { return e.peak == .9F; });
    });
    wait_for_input([&] { return scene.events->back().peak == 0.F; });

    // Deliberately hold lookup before the opening phase can be posted.
    native->block_lookup = pending;
    scene.change(system, 1, true);
    std::optional<mac_inputs::Callbacks> unprotected;
    if (pending) {
      wait_for_input([&] { return native->lookup.load(); });
    } else {
      scene.next(system, 1, Phase::active);
      auto old = native->last(system);
      HDRSHOT_CHECK(!old.exclude_application);
      unprotected = old.callbacks;
    }

    auto sink = std::make_shared<MemoryCast>();
    TestFiles files;
    const SessionId attempt{37};
    auto capture = std::make_shared<Capture>(
        RecordingRequest{.attempt=attempt, .resolved=control_mode(true), .output_directory={},
            .cast=sink, .audio_scope=scene.gate->scope, .source_generation={1,1}, .scope_gate=scene.gate},
        [](auto, auto){}, files);
    auto& owner = *capture;
    owner.audio.emplace(attempt.value, recording_audio_rate, audio_limits);
    HDRSHOT_CHECK(scene.gate->bind_cast(sink));
    HDRSHOT_CHECK(owner.bind_inputs(scene.inputs));
    native->block_lookup = false;
    dispatch_semaphore_signal(native->release_lookup);
    wait_for_input([&] {
      std::lock_guard lock(owner.mutex);
      return owner.input(system).admitted && owner.input(mic).admitted;
    });
    HDRSHOT_CHECK(native->count() == (pending ? 2U : 3U) && native->retired == (pending ? 0U : 1U));
    HDRSHOT_CHECK(native->last(system).exclude_application && microphone.stamp() == attempt);
    if (unprotected) {
      HDRSHOT_CHECK(!unprotected->valid() && !unprotected->stamp());
      unprotected->failed(RecordingSourceError::disconnected);
      unprotected->sample(attempt, packet(1ms, .9F), {});
    }
    microphone.sample(*preview, packet(1ms, .95F), {});
    owner.drain_audio_ingress({});
    const auto active = scene.next(mic, 1, Phase::active, attempt);
    const auto protected_audio = scene.next(system, 1, Phase::active, attempt);
    HDRSHOT_CHECK(active.peak == 0.F && active.identity == selected.identity);
    HDRSHOT_CHECK(protected_audio.identity && protected_audio.identity->retry_valid());
    HDRSHOT_CHECK(owner.input(system).sequence == 0 && owner.input(mic).sequence == 0);
    const auto start = *media_time(owner.source_time(RecordingClock::now() + 2ms));
    auto crossing = packet(start, .25F);
    std::fill_n(crossing.interleaved.begin(), 240, .9F);
    microphone.sample(attempt, std::move(crossing), {});
    owner.drain_audio_ingress({});
    HDRSHOT_CHECK(owner.timeline.start(start + 5ms));
    owner.audio->refresh_levels(owner.timeline);
    owner.report_levels(RecordingClock::now());
    wait_for_input([&] {
      return std::ranges::any_of(*scene.events, [=](const auto& update) {
        return update.attempt == attempt && update.peak == .25F;
      });
    });
    HDRSHOT_CHECK(owner.audio->take_level(mic).peak == 0.F);
    HDRSHOT_CHECK(!std::ranges::any_of(*scene.events, [](const auto& update) {
      return update.attempt && update.peak > .25F;
    }));
    const auto before = owner.input(mic).sequence;
    scene.inputs->interrupt(RecordingClock::now());
    microphone.sample(attempt, packet(start + 10ms, .8F), {});
    HDRSHOT_CHECK(!microphone.stamp() && owner.input(mic).sequence == before);
    HDRSHOT_CHECK(sink->closed && owner.boundary && !files.prepared);
  }

  for (bool cast : {false, true}) {
    auto mode = control_mode(cast);
    mode.audio = {true, true};
    HDRSHOT_CHECK(!capture_configuration(mode, CGRectMake(0, 0, 320, 180)).capturesAudio);
  }
  auto regular = mac_inputs::system_configuration(false);
  auto protected_audio = mac_inputs::system_configuration(true);
  HDRSHOT_CHECK(regular.capturesAudio && !regular.excludesCurrentProcessAudio);
  HDRSHOT_CHECK(protected_audio.capturesAudio && protected_audio.excludesCurrentProcessAudio &&
                protected_audio.channelCount == 2 && protected_audio.sampleRate == recording_audio_rate);
}

void permission_during_promotion_and_movie_tail() {
  InputScene scene;
  scene.native->permission = RecordingAudioStatus::permission_required;
  scene.change(Source::microphone, 1, true);
  wait_for_input([&] { return scene.native->requested == 1; });
  TestFiles files;
  const SessionId attempt{41};
  auto capture = std::make_shared<Capture>(
      RecordingRequest{.attempt=attempt, .resolved=control_mode(false), .output_directory={},
          .audio_scope=scene.gate->scope, .source_generation={0,1}, .scope_gate=scene.gate},
      [](auto, auto){}, files);
  auto& owner = *capture;
  owner.audio.emplace(attempt.value, recording_audio_rate, audio_limits);
  HDRSHOT_CHECK(owner.bind_inputs(scene.inputs));
  scene.next(Source::microphone, 1, Phase::waiting_permission, attempt);
  HDRSHOT_CHECK(scene.native->count() == 0);
  scene.native->permission = RecordingAudioStatus::available;
  scene.native->answer(0, true);
  wait_for_input([&] {
    std::lock_guard lock(owner.mutex);
    return owner.input(Source::microphone).admitted == 1;
  });
  owner.drain_audio_ingress({});
  auto active = scene.next(Source::microphone, 1, Phase::active, attempt);
  HDRSHOT_CHECK(active.identity && scene.native->count() == 1 && scene.native->requested == 1);
  scene.native->answer(0, false);
  auto callbacks = scene.native->last(Source::microphone).callbacks;
  HDRSHOT_CHECK(active.identity->retry_valid() && callbacks.stamp() == attempt);
  const auto cutoff = RecordingClock::now();
  scene.gate->close(cutoff);
  owner.stop({attempt, RecordingStopReason::user, cutoff, 1});
  auto released = std::make_shared<int>();
  scene.inputs->close([released] { ++*released; });
  HDRSHOT_CHECK(!callbacks.valid() && callbacks.stamp() == attempt);
  auto packet = NativeAudioPacket{*media_time(owner.source_time(cutoff - 5ms)),
      recording_audio_rate, {}, 1, std::vector<float>(480, .1F)};
  callbacks.sample(attempt, packet, {});
  HDRSHOT_CHECK(owner.input(Source::microphone).sequence == 1 && !*released);
  scene.inputs->stop_producer();
  wait_for_input([&] { return *released == 1; });
  callbacks.sample(attempt, packet, {});
  HDRSHOT_CHECK(!callbacks.stamp() && owner.input(Source::microphone).sequence == 1 &&
                active.identity->retry_valid() && scene.native->retired == 1);
}

void snapshot_is_bound_before_waiting_for_teardown() {
  const auto mic = Source::microphone;
  {
    InputScene scene(true);
    wait_for_input([&] { return scene.native->reads.load() != 0; });
    scene.change(mic, 1, true);
    scene.native->cold = false;
    dispatch_semaphore_signal(scene.native->warm);
    const auto cold = scene.next(mic, 1, Phase::failed);
    HDRSHOT_CHECK(cold.fact && cold.fact->detail.stage == RecordingSourceStage::default_input);
    HDRSHOT_CHECK(!scene.native->count() && !scene.native->requested);
    scene.native->select(0);
    scene.change(mic, 2, true);
    scene.next(mic, 2, Phase::failed);
    HDRSHOT_CHECK(!scene.native->count());
    scene.native->select(42);
    scene.change(mic, 3, true);
    scene.next(mic, 3, Phase::active);
    HDRSHOT_CHECK(scene.native->last(mic).microphone_id == 42);
  }
  for (bool announce : {false, true}) {
    InputScene scene;
    auto native = scene.native;
    scene.change(mic, 1, true);
    scene.next(mic, 1, Phase::active);
    auto original = native->last(mic);
    HDRSHOT_CHECK(original.admission && original.admission->load());
    native->block = true;
    scene.change(mic, 2, false);
    HDRSHOT_CHECK(!original.admission->load());
    wait_for_input([&] { return native->retiring == 1; });
    auto reads = native->reads.load();
    scene.change(mic, 3, true);
    // Recheck runs even though the serial device queue cannot progress.
    wait_for_input([&] { return native->reads > reads; });
    native->ready();
    if (announce) {
      native->select(75);
      native->select(42);
      scene.next(mic, 3, Phase::failed);
    } else {
      native->selected = 75;  // notification delayed until after retirement
    }
    scene.change(Source::system, 1, true);
    const auto healthy = scene.next(Source::system, 1, Phase::active);
    HDRSHOT_CHECK(healthy.identity && !native->retired);
    native->block = false;
    dispatch_semaphore_signal(native->release);
    const auto failed = scene.next(mic, 3, Phase::failed);
    HDRSHOT_CHECK(failed.fact && failed.fact->detail.stage == RecordingSourceStage::default_input);
    HDRSHOT_CHECK(native->count() == 2 && healthy.identity->retry_valid());
    if (announce) native->select(75);
    scene.change(mic, 4, true);
    scene.next(mic, 4, Phase::active);
    const auto fresh = native->last(mic);
    HDRSHOT_CHECK(fresh.microphone_id == 75 && fresh.endpoint == "B");
    original.callbacks.failed(RecordingSourceError::disconnected);
    HDRSHOT_CHECK(fresh.callbacks.valid() && fresh.admission->load());
  }
}

void permission_cannot_select_a_new_default() {
  InputScene scene;
  auto native = scene.native;
  native->permission = RecordingAudioStatus::permission_required;
  scene.change(Source::microphone, 1, true);
  wait_for_input([&] { return native->requested == 1; });
  native->selected = 75;
  native->permission = RecordingAudioStatus::available;
  native->answer(0, true);
  const auto failed = scene.next(Source::microphone, 1, Phase::failed);
  HDRSHOT_CHECK(failed.fact && failed.fact->detail.stage == RecordingSourceStage::default_input);
  HDRSHOT_CHECK(!native->count());
  native->select(75);
  scene.change(Source::microphone, 2, true);
  const auto active = scene.next(Source::microphone, 2, Phase::active);
  auto route = native->last(Source::microphone);
  HDRSHOT_CHECK(route.microphone_id == 75 && active.identity && active.identity->retry_valid());
  native->select(42);
  HDRSHOT_CHECK(!active.identity->retry_valid() && !route.admission->load() && !route.callbacks.stamp());
  scene.next(Source::microphone, 2, Phase::failed);
  native->permission = RecordingAudioStatus::permission_required;
  scene.change(Source::microphone, 3, true, active.identity);
  scene.next(Source::microphone, 3, Phase::failed);
  HDRSHOT_CHECK(native->requested == 1 && native->count() == 1);
}

void preview_failure_replay_and_empty_lane_alignment() {
  const auto mic = Source::microphone;
  {
    InputScene scene;
    scene.change(mic, 1, true);
    const auto active = scene.next(mic, 1, Phase::active);
    HDRSHOT_CHECK(active.fact && active.fact->detail.stage == RecordingSourceStage::active);
    auto route = scene.native->last(mic);
    const auto at = RecordingClock::now();
    route.callbacks.structured_failure(RecordingSourceError::unavailable,
        {RecordingSourceStage::start, RecordingSourceApi::audio_unit, -10863}, at);
    route.callbacks.failed(RecordingSourceError::disconnected);
    HDRSHOT_CHECK(!route.admission->load() && !active.identity->retry_valid());
    const SessionId attempt{43};
    RecordingRequest request{.attempt=attempt, .resolved=control_mode(false), .output_directory={},
        .audio_scope=scene.gate->scope, .source_generation={0,1}, .scope_gate=scene.gate};
    HDRSHOT_CHECK(scene.inputs->bind(request, {}));
    const auto preview = scene.next(mic, 1, Phase::failed);
    const auto promoted = scene.next(mic, 1, Phase::failed, attempt);
    for (const auto& update : {preview, promoted}) {
      HDRSHOT_CHECK(update.fact && !update.fact->attempt && update.fact->at == at &&
          update.fact->error == RecordingSourceError::unavailable &&
          update.fact->detail.stage == RecordingSourceStage::start && update.fact->detail.os_status == -10863);
    }
    HDRSHOT_CHECK(preview.fact->sequence == promoted.fact->sequence &&
        preview.fact->instance == promoted.fact->instance && promoted.at >= at);
  }
  {
    InputScene scene;
    scene.change(Source::system, 1, true);
    scene.next(Source::system, 1, Phase::active);
    auto mode = control_mode(false);
    mode.audio = {true, true};
    RecordingRequest request{.attempt={44}, .resolved=mode, .output_directory={},
        .audio_scope=scene.gate->scope, .source_generation={1,2}, .scope_gate=scene.gate};
    HDRSHOT_CHECK(!scene.inputs->bind(request, {}));
    request.resolved.audio = {};
    request.source_generation = {2,2};
    HDRSHOT_CHECK(!scene.inputs->bind(request, {}));  // system still active
    request.source_generation = {0,2};
    HDRSHOT_CHECK(!scene.inputs->bind(request, {}));  // stale
    request.source_generation = {1,2};
    request.resolved.audio = {true, false};
    request.scope_gate = std::make_shared<RecordingScopeGate>(scene.gate->scope);
    HDRSHOT_CHECK(!scene.inputs->bind(request, {}));
    request.scope_gate = scene.gate;
    TestFiles files;
    auto capture = std::make_shared<Capture>(request, [](auto, auto){}, files);
    HDRSHOT_CHECK(capture->bind_inputs(scene.inputs));
    HDRSHOT_CHECK(capture->input(Source::system).admitted == 1 && !capture->input(mic).admitted);
    auto stale = command_for(scene.gate, mic, 2, true);
    stale.attempt = request.attempt;
    HDRSHOT_CHECK(!scene.inputs->command(stale, {}));
  }
  {
    InputScene scene;
    scene.native->permission = RecordingAudioStatus::permission_required;
    scene.change(mic, 1, true);
    wait_for_input([&] { return scene.native->requested == 1; });
    HDRSHOT_CHECK(!scene.inputs->bind({.attempt={45}, .resolved=control_mode(false), .output_directory={},
        .audio_scope=scene.gate->scope, .source_generation={0,2}, .scope_gate=scene.gate}, {}));
  }
}

void preview_render_error_is_reported_once_without_closing() {
  InputScene scene;
  const auto mic = Source::microphone;
  for (unsigned generation : {1U, 3U}) {
    scene.change(mic, generation, true);
    const auto active = scene.next(mic, generation, Phase::active);
    const auto route = scene.native->last(mic);
    const auto token = route.admission->load();
    HDRSHOT_CHECK(token && active.fact && active.identity);
    const auto error_at = RecordingClock::now();
    route.callbacks.admitted_sample(token, {}, {.reason="audio_render", .native_code=-10863}, error_at);
    route.callbacks.admitted_sample(token, {}, {.reason="audio_render", .native_code=-50}, RecordingClock::now());
    const auto good_at = RecordingClock::now();
    route.callbacks.admitted_sample(token, NativeAudioPacket{1ms, 48000, 0, 1, std::vector<float>(480)},
                                    {}, good_at);
    route.callbacks.admitted_sample(token, {}, {.reason="audio_render", .native_code=-51}, RecordingClock::now());
    HDRSHOT_CHECK(route.callbacks.valid() && route.admission->load() == token && active.identity->retry_valid());
    scene.change(mic, generation + 1, false);
    scene.next(mic, generation + 1, Phase::off);  // drain all earlier GUI notices
    unsigned errors{}, packets{};
    for (const auto& update : *scene.events) {
      if (update.generation != generation || !update.fact) continue;
      const auto& fact = *update.fact;
      HDRSHOT_CHECK(update.phase == Phase::active && update.error == RecordingSourceError::none &&
          update.identity == active.identity && !fact.attempt && fact.scope == scene.gate->scope &&
          fact.generation == generation && fact.instance == active.fact->instance &&
          fact.source == RecordingAudioSource::microphone);
      if (fact.detail.stage == RecordingSourceStage::callback) {
        HDRSHOT_CHECK(!packets && fact.at == error_at && fact.error == RecordingSourceError::unavailable &&
            fact.detail.api == RecordingSourceApi::audio_render && fact.detail.os_status == -10863);
        ++errors;
      }
      if (fact.detail.stage == RecordingSourceStage::first_packet) {
        HDRSHOT_CHECK(errors == 1 && fact.at == good_at && fact.error == RecordingSourceError::none);
        ++packets;
      }
    }
    HDRSHOT_CHECK(errors == 1 && packets == 1);
  }
}

void admitted_packet_and_fault_keep_original_ownership() {
  const auto mic = Source::microphone;
  InputScene scene;
  scene.change(mic, 1, true);
  const auto opened = scene.next(mic, 1, Phase::active);
  const auto route = scene.native->last(mic);
  const auto preview = route.admission->load();
  NativeAudioPacket zero{1ms, 48000, 0, 1, std::vector<float>(480)};
  auto broken = zero;
  broken.interleaved.front() = std::numeric_limits<float>::infinity();
  const auto count_good = [&] {
    return std::ranges::count_if(*scene.events, [](const auto& e) {
      return e.fact && e.fact->detail.stage == RecordingSourceStage::first_packet;
    });
  };
  route.callbacks.admitted_sample(preview, {}, {"packet_time"}, RecordingClock::now());
  route.callbacks.admitted_sample(preview, broken, {}, RecordingClock::now());
  const auto before = scene.events->size();
  wait_for_input([&] { return scene.events->size() > before; });
  HDRSHOT_CHECK(!count_good() && scene.events->back().peak == 0.f);
  const SessionId attempt{46};
  TestFiles files;
  auto details = std::make_shared<std::vector<RecordingDiagnostic>>();
  auto capture = std::make_shared<Capture>(
      RecordingRequest{.attempt=attempt, .resolved=control_mode(false), .output_directory={},
          .audio_scope=scene.gate->scope, .source_generation={0,1}, .scope_gate=scene.gate},
      [details](auto, auto event) {
        if (auto value = std::get_if<RecordingDiagnostic>(&event)) details->push_back(*value);
      }, files);
  capture->audio.emplace(attempt.value, recording_audio_rate, audio_limits);
  HDRSHOT_CHECK(capture->bind_inputs(scene.inputs));
  capture->drain_audio_ingress({});
  const auto current = route.admission->load();
  HDRSHOT_CHECK(current && current != preview);
  route.callbacks.admitted_sample(preview, zero, {}, RecordingClock::now());
  route.callbacks.admitted_sample(0, zero, {}, RecordingClock::now());
  HDRSHOT_CHECK(!capture->input(mic).sequence);
  const auto arrived = RecordingClock::now();
  zero.start = *media_time(capture->source_time(arrived));
  zero.capture_floor = zero.start;
  route.callbacks.admitted_sample(current, zero, {}, arrived);
  route.callbacks.admitted_sample(current, zero, {}, RecordingClock::now());
  wait_for_input([&] { return count_good() == 1; });
  HDRSHOT_CHECK(scene.events->back().fact && scene.events->back().fact->attempt == attempt &&
      scene.events->back().fact->at == arrived && scene.events->back().peak == 0.f);
  const auto at = RecordingClock::now();
  route.callbacks.structured_failure(RecordingSourceError::permission_denied,
      {.stage = RecordingSourceStage::permission, .api = RecordingSourceApi::av_capture, .authorized = false}, at);
  route.callbacks.admitted_sample(current, zero, {}, RecordingClock::now());
  HDRSHOT_CHECK(!route.admission->load() && !opened.identity->retry_valid() &&
      capture->input(mic).sequence == 2 && !capture->input(mic).admitted && !capture->boundary);
  capture->drain_audio_ingress({});
  const auto failure = scene.next(mic, 1, Phase::failed, attempt);
  wait_for_input([&] { return !details->empty(); });
  HDRSHOT_CHECK(count_good() == 1 && failure.fact && failure.fact->at == at && failure.peak == 0.f);
  const auto& fact = details->front().source_fact;
  HDRSHOT_CHECK(fact && fact->at == at && fact->sequence == failure.fact->sequence &&
      fact->instance == failure.fact->instance && fact->attempt == attempt &&
      fact->detail.authorized == false && details->front().source_generation == 1);
}

void pause_only_does_not_create_a_track() {
  PacketMovie movie(audio_limits, false);
  auto& owner = movie.owner;
  for (int slot = 0; slot <= 500; ++slot) {
    const auto at = owner.host_snapshot + slot * 1ms;
    if (slot == 100 || slot == 200) {
      HDRSHOT_CHECK(owner.set_paused({movie.attempt, slot == 100 ? 1U : 2U, slot == 100, at}));
      owner.service_pause_commands();
    }
    if (slot == 120) owner.change_audio(Source::system, 1, true, at);
    if (slot >= 120 && slot <= 180) movie.send(Source::system, slot, true);
    if (slot == 180) owner.change_audio(Source::system, 1, false, at);
    if (slot == 220) owner.change_audio(Source::microphone, 1, true, at);
    if (slot == 300) movie.frame(300);
    if (slot >= 220 && slot <= 350) movie.send(Source::microphone, slot, slot < 300, slot >= 300);
    if (slot == 350) owner.change_audio(Source::microphone, 1, false, at);
    if (slot % 10 == 0) movie.pump(slot);
  }
  const auto receipt = movie.finish(500ms, 300ms);
  HDRSHOT_CHECK((receipt.used_audio == RecordingAudioSelection{false, true}));
  HDRSHOT_CHECK(owner.pcm.frames() == 14400 && owner.pcm.rewind({false, true}));
  for (auto remaining = owner.pcm.frames(); remaining;) {
    auto batch = owner.pcm.read(std::min<std::uint64_t>(remaining, 1024));
    HDRSHOT_CHECK(batch && batch->interleaved.size() == 1);
    HDRSHOT_CHECK(std::ranges::all_of(batch->interleaved.front(), [](float value) { return value == 0; }));
    remaining -= batch->frame_count;
  }
}

void reopened_source_timeout_and_unverified_movie() {
  PacketMovie movie(audio_limits, false);
  auto& owner = movie.owner;
  const auto system = Source::system;
  owner.change_audio(system, 1, true, owner.host_snapshot);
  movie.send(system, 0);
  movie.send(system, 1);
  movie.pump(2);
  auto& lane = owner.input(system);
  HDRSHOT_CHECK(lane.clock.last_anchor().has_value());
  owner.change_audio(system, 1, false, owner.host_snapshot + 2ms);
  owner.change_audio(system, 3, true, owner.host_snapshot + 3ms);
  movie.send(system, 3, true, false, 1);
  movie.pump(4);
  HDRSHOT_CHECK(!lane.clock.last_anchor() && lane.generation == 3 && !lane.faulted);
  owner.check_audio_sources(owner.host_snapshot + 800ms);
  HDRSHOT_CHECK(lane.faulted && !owner.boundary);
  owner.stop({movie.attempt, RecordingStopReason::user, owner.host_snapshot + 1s, 1});
  unsigned passed = 0;
  const auto result = owner.finish_recording(movie.path, noErr, [&](NSURL* url, const ResolvedRecording& mode) {
    HDRSHOT_CHECK(verified_recording_duration(url, mode) == 1s);
    ++passed;
    return 0ns;
  });
  HDRSHOT_CHECK(passed == 1 && std::holds_alternative<RecordingFailure>(result));
  HDRSHOT_CHECK(!std::get<RecordingFailure>(result).recovery_path);
  HDRSHOT_CHECK(QDir(movie.directory.path()).entryList(QDir::Files).empty());
}

}  // namespace
}  // namespace hdrshot

int main() {
  @autoreleasepool {
    return hdrshot::test::run({
        {"cold defaults, blocked retirement and A-B-A cannot retarget a click", hdrshot::snapshot_is_bound_before_waiting_for_teardown},
        {"a late grant cannot change the microphone or prompt on retained retry", hdrshot::permission_cannot_select_a_new_default},
        {"preview replay keeps the fault and only empty unrequested lanes align", hdrshot::preview_failure_replay_and_empty_lane_alignment},
        {"preview render errors keep one code per generation and allow recovery", hdrshot::preview_render_error_is_reported_once_without_closing},
        {"admitted samples and media failure retain one owner and one time", hdrshot::admitted_packet_and_fault_keep_original_ownership},
        {"a pause-only system source is absent and valid silent microphone counts", hdrshot::pause_only_does_not_create_a_track},
        {"reopened source without data times out and a failed verification cannot publish", hdrshot::reopened_source_timeout_and_unverified_movie},
        {"preview promotion fences the old SCK instance, clock, samples and peaks", hdrshot::promotion_replaces_only_unprotected_streams},
        {"pending grant transfers once and a movie stop drains only the old tap", hdrshot::permission_during_promotion_and_movie_tail},
        {"query isolation, cancelled and late authorization replies", hdrshot::query_and_pending_permission_are_scoped},
        {"exact retry token, delayed close, per-source generations and synchronous lock", hdrshot::exact_endpoint_and_deferred_retirement},
        {"native audio callbacks sample the clock before routing lock contention", hdrshot::cast_observed_before_route_lock},
        {"cast evidence keeps the earliest native, unadjusted and observed packet time", hdrshot::cast_native_evidence},
        {"real VT IDR before applied, stereo changes, revocation and failure shutdown", hdrshot::cast_admission_mix_and_revoke},
        {"40s silent / system / microphone / silent and 3 to 1 to 0 track recovery", hdrshot::changing_sources_and_revised_layout},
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
        {"unavailable or bad audio before the first frame cannot stop video", hdrshot::startup_fault_preserves_video},
        {"stalled PCM keeps the proved two-source prefix and any earlier cutoff",
         hdrshot::stalled_writer_keeps_only_proven_media},
        {"failed obsolete cleanup cannot discard the retained movie", hdrshot::deferred_cleanup_and_recovery},
        {"stale or unproved startup frames cannot own the accepted token or AAC zero",
         hdrshot::rejected_startup_frames_do_not_own_t0},
        {"native device anchors and anonymous PCM storage", hdrshot::clock_and_private_spool},
        {"native input preserves source headroom and recovers after nonfinite PCM", hdrshot::finite_and_nonfinite_source},
    });
  }
}

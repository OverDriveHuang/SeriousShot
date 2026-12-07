// Synthetic native adapter inputs and production Capture, VideoToolbox and MP4 writer.
// This executable never opens a ScreenCaptureKit stream or an audio input device.
#include "platform/macos/macos_recording_port.mm"
#include "test_support.hpp"

#include <QDir>
#include <QTemporaryDir>

#include <numbers>

namespace hdrshot {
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
                 SystemStimulus stimulus = SystemStimulus::ordinary, bool reject_stale_start = false) {
  QTemporaryDir directory;
  TestFiles files;
  const ResolvedRecording mode{{{{1}, {}, 1., {320, 180}}, 1, {0, 0, 320, 180}},
      {RecordingRange::sdr}, RecordingChroma::yuv420, {}, selected};
  const SessionId attempt{4};
  std::optional<RecordingFirstFrame> first;
  std::optional<RecordingPauseApplied> paused;
  std::optional<RecordingPauseApplied> resumed;
  std::optional<Error> rejected;
  std::optional<RecordingClock::time_point> autonomous_stop;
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
      owner.drain_audio_ingress();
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
      const auto frame = pixel(mode, fresh ? 150 : pause_marker ? 230 : 100);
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
  HDRSHOT_CHECK(!rejected && first && first->timeline_at && (stop_sent || invalid_source));
  if (edit) HDRSHOT_CHECK(paused && resume_requested && stale_frame_sent && fresh_frame_at && resumed &&
                         revised && !stale_frame_applied && verifications >= 2);
  if (reject_stale_start) {
    HDRSHOT_CHECK(owner.first_token && owner.first_sync && owner.timeline.origin() == first->source_pts);
    HDRSHOT_CHECK(first->source_pts >= media_time(owner.source_time(base)).value());
  }
  const auto& receipt = std::get<RecordingReceipt>(*result);
  if (invalid_source || missing_tail) {
    HDRSHOT_CHECK(autonomous_ack_requested && std::ranges::find(stop_acks, 3U) != stop_acks.end());
    HDRSHOT_CHECK(receipt.interruption && receipt.interruption->source ==
        (invalid_source ? RecordingAudioSource::system : RecordingAudioSource::microphone));
    HDRSHOT_CHECK(receipt.interruption->error.safe_context.at("reason") == "recording_audio_continuity");
  } else {
    HDRSHOT_CHECK(!receipt.interruption);
  }
  const auto invalid_at = base + std::chrono::milliseconds(stimulus_position * 1000 / recording_audio_rate);
  if (missing_tail) HDRSHOT_CHECK(gap.has_value());
  const auto expected = invalid_source ? invalid_at - *first->timeline_at : missing_tail ? *gap - first->source_pts
      : edit ? (paused->at - *first->timeline_at) + (*revised - resumed->at) : user_stop - *first->timeline_at;
  HDRSHOT_CHECK(receipt.resolved.audio == selected && std::chrono::abs(receipt.duration - expected) <= 1667ns);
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

  QTemporaryDir directory;
  QDir files(directory.path());
  recording_media::Audio audio(3, {true, true}, recording_audio_rate, {48000, 64});
  RecordingPcmSpool spool;
  HDRSHOT_CHECK(!spool.open(files.filePath("missing/pending.mp4"), audio.tracks()));
  HDRSHOT_CHECK(spool.open(files.filePath("pending.mp4"), audio.tracks()));
  HDRSHOT_CHECK(files.entryList(QDir::Files | QDir::Hidden).isEmpty());
  const recording_media::Batch accepted{0, 2, {}, {{.1F, .2F, .3F, .4F}, {.5F, .6F, .7F, .8F}, {.9F, 1.F}}};
  HDRSHOT_CHECK(spool.append(accepted) && spool.frames() == 2 && spool.rewind());
  const auto prefix = spool.read(1);
  HDRSHOT_CHECK(prefix && prefix->interleaved[0] == (std::vector<float>{.1F, .2F}) &&
      prefix->interleaved[2] == (std::vector<float>{.9F}));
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
void missing_microphone_tail() { run_adapter({true, true}, false, true); }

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
    if (++validations == 1 && scenario == StalledPrefix::revise_stop)
      owner.stop({attempt, RecordingStopReason::user, owner.host_snapshot + 225ms, 1});
    return verified_duration(movie, actual);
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
    HDRSHOT_CHECK(validations == (scenario == StalledPrefix::revise_stop ? 2U : 1U));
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
        {"native pause and earlier stop physically rebuild the AAC prefix", hdrshot::pause_and_earlier_cutoff},
        {"native missing input preserves the proven complete prefix", hdrshot::missing_microphone_tail},
        {"native stalled AAC keeps the proved two-source prefix and any earlier cutoff",
         hdrshot::stalled_writer_keeps_only_proven_media},
        {"stale or unproved startup frames cannot own the accepted token or AAC zero",
         hdrshot::rejected_startup_frames_do_not_own_t0},
        {"native device anchors and anonymous PCM storage", hdrshot::clock_and_private_spool},
        {"native input preserves source headroom and interrupts on nonfinite PCM", hdrshot::finite_and_nonfinite_source},
    });
  }
}

#include "platform/macos/macos_recording_writer.hpp"

#include "platform/macos/macos_recording_audio.hpp"

#import <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <thread>
#include <utility>

namespace hdrshot {

bool sync_sample(CMSampleBufferRef sample) {
  NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  return ![attachments.firstObject[(__bridge NSString*)kCMSampleAttachmentKey_NotSync] boolValue];
}

CMTime pts(CMSampleBufferRef sample) { return CMSampleBufferGetPresentationTimeStamp(sample); }

namespace {

using namespace std::chrono_literals;
using recording_media::FrameIndex;
using recording_media::Time;
using recording_media::Track;
using recording_media::TrackKind;
constexpr CMTimeScale audio_rate = 48000;
// Common multiple of both media grids so edits retain either type of tick.
constexpr CMTimeScale audio_movie_scale = 1200000;

constexpr std::array dual_layout{
    Track{TrackKind::mix, "Mix", 2, true, true},
    Track{TrackKind::system, "System", 2, false, true},
    Track{TrackKind::microphone, "Microphone", 1, false, true},
};

bool same_track(const Track& actual, const Track& expected) {
  return actual.kind == expected.kind && actual.name == expected.name &&
      actual.channels == expected.channels && actual.is_default == expected.is_default &&
      actual.in_alternate_group == expected.in_alternate_group;
}

NSString* audio_title(const Track& track) {
  return [[NSString alloc] initWithBytes:track.name.data() length:track.name.size()
                                 encoding:NSUTF8StringEncoding];
}

CMAudioFormatDescriptionRef make_pcm_format(unsigned channels) {
  const auto bytes = static_cast<UInt32>(channels * sizeof(float));
  const AudioStreamBasicDescription description{
      audio_rate, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
      bytes, 1, bytes, channels, 32, 0};
  CMAudioFormatDescriptionRef format = nullptr;
  if (CMAudioFormatDescriptionCreate(nullptr, &description, 0, nullptr, 0, nullptr, nullptr, &format))
    return nullptr;
  return format;
}

CMSampleBufferRef make_pcm_sample(CMAudioFormatDescriptionRef format, std::span<const float> pcm,
                                  std::size_t frames, unsigned channels, CMTime start) {
  CMBlockBufferRef block = nullptr;
  if (CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, pcm.size_bytes(), nullptr,
                                       nullptr, 0, pcm.size_bytes(), 0, &block)) return nullptr;
  const auto copied = CMBlockBufferReplaceDataBytes(pcm.data(), block, 0, pcm.size_bytes());
  CMSampleBufferRef sample = nullptr;
  if (!copied) {
    const CMSampleTimingInfo timing{CMTimeMake(1, audio_rate), start, kCMTimeInvalid};
    const std::size_t frame_bytes = channels * sizeof(float);
    if (CMSampleBufferCreateReady(nullptr, block, format, static_cast<CMItemCount>(frames),
                                 1, &timing, 1, &frame_bytes, &sample)) sample = nullptr;
  }
  CFRelease(block);
  return sample;
}

bool may_be_video_reference(CMSampleBufferRef sample) {
  NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  id dependency = attachments.firstObject[(__bridge NSString*)kCMSampleAttachmentKey_IsDependedOnByOthers];
  return dependency != (__bridge id)kCFBooleanFalse;
}

bool wait_writer(AVAssetWriter* writer, AVAssetWriterInput* input) {
  const auto deadline = RecordingClock::now() + 8s;
  while (!input.readyForMoreMediaData && writer.status == AVAssetWriterStatusWriting &&
      RecordingClock::now() < deadline) std::this_thread::sleep_for(2ms);
  return input.readyForMoreMediaData;
}

bool append_until(AVAssetWriter* writer, AVAssetWriterInput* input,
                  CMSampleBufferRef sample, CMTime start, CMTime end, CMTime decode) {
  const auto duration = CMTimeSubtract(end, start);
  if (!CMTIME_IS_NUMERIC(duration) || CMTimeCompare(duration, kCMTimeZero) <= 0 ||
      !wait_writer(writer, input)) return false;
  const CMSampleTimingInfo timing{duration, start, decode};
  CMSampleBufferRef adjusted = nullptr;
  if (CMSampleBufferCreateCopyWithNewTiming(nullptr, sample, 1, &timing, &adjusted)) return false;
  const bool ok = [input appendSampleBuffer:adjusted];
  CFRelease(adjusted);
  return ok;
}

}  // namespace

Writer::~Writer() { close(); }

void Writer::close() {
  if (tail) CFRelease(std::exchange(tail, nullptr));
  if (writer.status == AVAssetWriterStatusWriting) [writer cancelWriting];
  input = nil;
  audio_inputs_ = nil;
  pcm_formats_ = nil;
  audio_tracks_.clear();
  next_audio_frame_ = 0;
  audio_lanes_appended_.fill(false);
  latest_video_source_ = kCMTimeInvalid;
  skipped_video_reference_ = false;
  zero_based_ = video_finished_ = false;
  url_ = nil;
  writer = nil;
  first = written_through = kCMTimeInvalid;
  failed = false;
}

bool Writer::open(NSURL* url, NSError** error, std::span<const recording_media::Track> tracks) {
  close();
  if (!url.isFileURL) return false;
  if (tracks.size() == 1) {
    const auto& selected = tracks.front();
    if (selected.kind == TrackKind::mix) return false;
    auto expected = selected.kind == TrackKind::system ? dual_layout[1] : dual_layout[2];
    expected.is_default = true;
    expected.in_alternate_group = false;
    if (!same_track(selected, expected)) return false;
    audio_tracks_.push_back(expected);
  } else if (!tracks.empty()) {
    if (!std::ranges::equal(tracks, dual_layout, same_track)) return false;
    audio_tracks_.assign(dual_layout.begin(), dual_layout.end());
  }

  writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:error];
  if (!writer) return false;
  url_ = url;
  zero_based_ = !audio_tracks_.empty();
  writer.movieTimeScale = audio_tracks_.empty() ? track_scale : audio_movie_scale;
  return true;
}

bool Writer::open_video_source(NSURL* url, NSError** error) {
  if (!open(url, error)) return false;
  zero_based_ = true;
  return true;
}

bool Writer::add_audio_inputs() {
  if (audio_tracks_.empty()) return true;
  audio_inputs_ = [NSMutableArray arrayWithCapacity:audio_tracks_.size()];
  pcm_formats_ = [NSMutableArray arrayWithCapacity:audio_tracks_.size()];
  for (const auto& track : audio_tracks_) {
    const auto format = make_pcm_format(track.channels);
    if (!format) return false;
    [pcm_formats_ addObject:CFBridgingRelease(format)];
    NSDictionary* settings = @{
        AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @(audio_rate),
        AVNumberOfChannelsKey: @(track.channels), AVEncoderBitRateKey: @(track.channels == 1 ? 96000 : 160000)};
    auto lane = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeAudio
                                              outputSettings:settings sourceFormatHint:format];
    auto title = [AVMutableMetadataItem metadataItem];
    title.identifier = AVMetadataIdentifierQuickTimeUserDataTrackName;
    title.dataType = (__bridge NSString*)kCMMetadataBaseDataType_UTF8;
    title.extendedLanguageTag = @"und";
    title.value = audio_title(track);
    lane.metadata = @[title];
    if (![writer canAddInput:lane]) return false;
    [writer addInput:lane];
    [audio_inputs_ addObject:lane];
  }
  if (audio_tracks_.front().in_alternate_group) {
    auto group = [AVAssetWriterInputGroup assetWriterInputGroupWithInputs:audio_inputs_
                                                              defaultInput:audio_inputs_.firstObject];
    if (![writer canAddInputGroup:group]) return false;
    [writer addInputGroup:group];
  }
  return true;
}

void Writer::receive(CMSampleBufferRef sample) {
  if (video_finished_ || !sample || !writer) {
    failed = true;
    return;
  }
  if (failed || (!input && !sync_sample(sample))) return;
  const auto source = pts(sample);
  if (zero_based_) {
    if (!CMTIME_IS_NUMERIC(source) || source.epoch != 0 || source.value < 0 ||
        (CMTIME_IS_NUMERIC(latest_video_source_) &&
         CMTimeCompare(source, latest_video_source_) <= 0)) {
      failed = true;
      return;
    }
    if (tail && CMTimeCompare(video_time(source), video_time(pts(tail))) == 0) {
      // Keep the first representative of this tick, including the start
      // sync frame. Physical samples need a positive number of video ticks.
      latest_video_source_ = source;
      skipped_video_reference_ |= may_be_video_reference(sample);
      return;
    }
    // A future dependent HEVC sample could need a frame that had no tick.
    // A new sync frame can continue from the retained prefix safely.
    if (skipped_video_reference_ && !sync_sample(sample)) {
      failed = true;
      return;
    }
    skipped_video_reference_ = false;
  }
  if (!input) {
    input = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo outputSettings:nil
                                         sourceFormatHint:CMSampleBufferGetFormatDescription(sample)];
    input.expectsMediaDataInRealTime = YES;
    input.mediaTimeScale = track_scale;
    if (![writer canAddInput:input]) { failed = true; return; }
    [writer addInput:input];
    if (!add_audio_inputs() || ![writer startWriting]) { failed = true; return; }
    first = source;
    [writer startSessionAtSourceTime:zero_based_ ? kCMTimeZero : first];
  }
  if (tail && !write_tail(source)) {
    failed = true;
    return;
  }
  CFRetain(sample);
  tail = sample;
  latest_video_source_ = source;
}

bool Writer::video_ready() const {
  return !video_finished_ && (!input || input.readyForMoreMediaData ||
                               writer.status != AVAssetWriterStatusWriting);
}

bool Writer::append_audio(const recording_media::Batch& batch) {
  auto deadline = RecordingClock::now() + 8s;
  while (RecordingClock::now() < deadline) {
    switch (offer_audio(batch)) {
      case AudioWrite::complete: return true;
      case AudioWrite::failed: return false;
      case AudioWrite::progressed: deadline = RecordingClock::now() + 8s; break;
      case AudioWrite::blocked: std::this_thread::sleep_for(2ms); break;
    }
  }
  failed = true;
  return false;
}

Writer::AudioWrite Writer::offer_audio(const recording_media::Batch& batch) {
  const auto reject = [this] { failed = true; return AudioWrite::failed; };
  if (failed || writer.status != AVAssetWriterStatusWriting || audio_inputs_.count == 0 ||
      batch.interleaved.size() != audio_inputs_.count || batch.first_frame != next_audio_frame_ ||
      batch.frame_count == 0 ||
      batch.frame_count > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - next_audio_frame_ ||
      batch.frame_count > std::numeric_limits<std::size_t>::max() / (2 * sizeof(float))) return reject();

  for (std::size_t i = 0; i < audio_tracks_.size(); ++i) {
    const auto& pcm = batch.interleaved[i];
    const auto& track = audio_tracks_[i];
    // The source tracks carry native floating-point PCM and may exceed
    // unity. Only the generated mix has a full-scale peak contract.
    if (pcm.size() != batch.frame_count * track.channels ||
        !std::ranges::all_of(pcm, [bounded_mix = track.kind == TrackKind::mix](float value) {
          return std::isfinite(value) && (!bounded_mix || std::abs(value) <= 1);
        })) return reject();
  }

  const auto start = CMTimeMake(static_cast<std::int64_t>(next_audio_frame_), audio_rate);
  bool complete = true;
  bool progressed = false;
  for (std::size_t i = 0; i < audio_tracks_.size(); ++i) {
    auto lane = audio_inputs_[i];
    if (audio_lanes_appended_[i]) continue;
    if (!lane.readyForMoreMediaData) {
      complete = false;
      continue;
    }
    const auto format = (__bridge CMAudioFormatDescriptionRef)pcm_formats_[i];
    const auto sample = make_pcm_sample(format, batch.interleaved[i], batch.frame_count,
                                        audio_tracks_[i].channels, start);
    if (!sample) return reject();
    const bool accepted = [lane appendSampleBuffer:sample];
    CFRelease(sample);
    if (!accepted) return reject();
    audio_lanes_appended_[i] = true;
    progressed = true;
  }
  if (!complete) return progressed ? AudioWrite::progressed : AudioWrite::blocked;
  audio_lanes_appended_.fill(false);
  next_audio_frame_ += batch.frame_count;
  return AudioWrite::complete;
}

std::optional<recording_media::TrackKind> Writer::blocked_audio_track() const {
  std::optional<recording_media::TrackKind> blocked;
  for (std::size_t i = 0; i < audio_tracks_.size(); ++i) {
    if (audio_lanes_appended_[i]) continue;
    if (blocked) return std::nullopt;
    blocked = audio_tracks_[i].kind;
  }
  return blocked;
}

CMTime Writer::video_time(CMTime source) const {
  if (!zero_based_ || !CMTIME_IS_NUMERIC(source)) return source;
  // The HEVC-only source and every AAC layout use the same video origin.
  return CMTimeConvertScale(CMTimeSubtract(source, first), track_scale,
                            kCMTimeRoundingMethod_RoundHalfAwayFromZero);
}

bool Writer::write_tail(CMTime end) {
  if (!tail || !append_until(writer, input, tail, video_time(pts(tail)), video_time(end),
                             video_time(CMSampleBufferGetDecodeTimeStamp(tail)))) return false;
  written_through = end;
  CFRelease(std::exchange(tail, nullptr));
  return true;
}

namespace {

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

bool valid_audio(AVURLAsset* asset, std::span<const Track> layout, CMTime audio_duration) {
  auto tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
  if (tracks.count != layout.size()) return false;
  if (layout.empty()) return true;
  if (!CMTIME_IS_NUMERIC(audio_duration) || audio_duration.value <= 0) return false;
  for (std::size_t i = 0; i < layout.size(); ++i) {
    const auto& expected = layout[i];
    auto track = tracks[i];
    const auto format = (__bridge CMAudioFormatDescriptionRef)track.formatDescriptions.firstObject;
    const auto asbd = format ? CMAudioFormatDescriptionGetStreamBasicDescription(format) : nullptr;
    auto title = [AVMetadataItem metadataItemsFromArray:track.metadata filteredByIdentifier:@"uiso/titl"];
    if (!asbd || asbd->mFormatID != kAudioFormatMPEG4AAC || asbd->mSampleRate != audio_rate ||
        asbd->mChannelsPerFrame != expected.channels || track.enabled != expected.is_default ||
        title.count != 1 || ![title.firstObject.stringValue isEqualToString:audio_title(expected)] ||
        track.totalSampleDataLength <= 0 || CMTimeCompare(track.timeRange.start, kCMTimeZero) != 0 ||
        track.naturalTimeScale != audio_rate ||
        CMTimeCompare(track.timeRange.duration, audio_duration) != 0) return false;
  }
  if (layout.front().in_alternate_group) {
    auto group = [asset mediaSelectionGroupForMediaCharacteristic:AVMediaCharacteristicAudible];
    if (group.options.count != layout.size() || !group.defaultOption.playable ||
        ![group.defaultOption.displayName hasPrefix:@"Mix"]) return false;
  }
  return true;
}

}  // namespace

bool Writer::verify_audio(CMTime audio_duration, CMTime video_duration) const {
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url_
      options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
  auto videos = [asset tracksWithMediaType:AVMediaTypeVideo];
  auto video = videos.firstObject;
  return videos.count == 1 && video.naturalTimeScale == track_scale &&
      CMTimeCompare(video.timeRange.start, kCMTimeZero) == 0 &&
      CMTimeCompare(video.timeRange.duration, video_duration) == 0 &&
      valid_audio(asset, audio_tracks_, audio_duration);
}
#pragma clang diagnostic pop

bool Writer::finish(CMTime end) {
  if (!audio_tracks_.empty() || failed) return false;
  if (!zero_based_) return write_tail(end) && seal(end);
  return flush_final_video(end) && seal(video_time(end));
}

bool Writer::flush_final_video(CMTime end) {
  if (failed || !zero_based_ || !CMTIME_IS_NUMERIC(end) || end.epoch != 0 ||
      !CMTIME_IS_NUMERIC(first)) return false;
  if (video_finished_) return CMTimeCompare(written_through, end) == 0;
  if (!tail || writer.status != AVAssetWriterStatusWriting) return false;
  const auto video_end = video_time(end);
  if (!CMTIME_IS_NUMERIC(video_end) || CMTimeCompare(video_end, kCMTimeZero) <= 0) return false;
  if (CMTimeCompare(video_end, video_time(pts(tail))) == 0) {
    // The preceding sample already reaches this tick. Do not write a
    // zero-duration packet and then hide it behind an edit.
    if (!CMTIME_IS_NUMERIC(written_through) ||
        CMTimeCompare(video_end, video_time(written_through)) != 0) return false;
    CFRelease(std::exchange(tail, nullptr));
    written_through = end;
  } else if (!write_tail(end)) {
    return false;
  }
  [input markAsFinished];
  video_finished_ = true;
  return true;
}

std::optional<Time> Writer::seal_video_source(Time duration) {
  if (!zero_based_ || !audio_tracks_.empty() || !tail || duration <= 0ns ||
      CMTimeConvertScale(core_media_time(duration), track_scale, kCMTimeRoundingMethod_Default).value <= 0)
    return {};
  auto end = CMTimeAdd(first, core_media_time(duration));
  if (CMTimeCompare(video_time(pts(tail)), video_time(end)) > 0) {
    // The previous packet already reaches beyond the revised cutoff. Keep
    // its physical end in the private source; never publish that suffix.
    end = pts(tail);
    duration = media_time(CMTimeSubtract(end, first)).value_or(0ns);
  }
  if (duration <= 0ns || !finish(end)) return {};
  return duration;
}

bool Writer::finish(CMTime end, AudioCutoff audio) {
  if (audio_tracks_.empty() || failed || !CMTIME_IS_NUMERIC(end) ||
      !CMTIME_IS_NUMERIC(audio.effective_end) || audio.effective_end.epoch != 0 ||
      CMTimeCompare(CMTimeAdd(first, audio.effective_end), end) != 0) return false;

  // A frame is included iff its start is strictly before the exact cutoff.
  // Verify the caller's declared count independently of what it submitted.
  const auto target = CMTimeConvertScale(audio.effective_end, audio_rate,
                                         kCMTimeRoundingMethod_RoundTowardPositiveInfinity);
  if (!CMTIME_IS_NUMERIC(target) || target.value <= 0 ||
      static_cast<recording_media::FrameIndex>(target.value) != audio.frames ||
      next_audio_frame_ != audio.frames) return false;

  if (!flush_final_video(end)) return false;
  const auto video_end = video_time(end);
  const auto audio_end = CMTimeMake(target.value, audio_rate);

  // The final written video sample already carries the video-grid end.
  // Do not let the session edit truncate a legal audio sample.
  return seal(CMTimeMaximum(video_end, audio_end)) && verify_audio(audio_end, video_end);
}

bool Writer::finish_for_trim(CMTime end) {
  if (audio_tracks_.empty()) return finish(end);
  if (failed || next_audio_frame_ == 0 || !flush_final_video(end)) return false;
  return seal(CMTimeMaximum(video_time(end),
      CMTimeMake(static_cast<std::int64_t>(next_audio_frame_), audio_rate)));
}

bool Writer::seal(CMTime session_end) {
  if (writer.status != AVAssetWriterStatusWriting) return false;
  [writer endSessionAtSourceTime:session_end];
  if (!video_finished_) [input markAsFinished];
  video_finished_ = true;
  for (AVAssetWriterInput* lane in audio_inputs_) [lane markAsFinished];
  const auto done = dispatch_semaphore_create(0);
  [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
  return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC)) == 0 &&
      writer.status == AVAssetWriterStatusCompleted;
}

std::optional<RecordingMoviePlan> recording_movie_plan(const recording_media::Timeline& timeline,
    const recording_media::Audio* audio, Time cutoff, std::optional<FrameIndex> recoverable_frames) {
  if (timeline.cutoff()) cutoff = std::min(cutoff, *timeline.cutoff());
  if (audio && recoverable_frames && audio->target_frames(timeline, cutoff) > *recoverable_frames) {
    // Floor the absolute 48 kHz grid once. Rounding each recorded interval
    // separately can select an extra sample on the far side of a pause.
    const auto grid = CMTimeMake(static_cast<std::int64_t>(*recoverable_frames), audio_rate);
    const auto ns = CMTimeConvertScale(grid, 1'000'000'000, kCMTimeRoundingMethod_RoundTowardZero);
    if (!CMTIME_IS_NUMERIC(ns) || ns.value <= 0) return {};
    Time remaining{ns.value};
    for (const auto& interval : timeline.intervals(cutoff)) {
      if (remaining <= interval.end - interval.begin) {
        cutoff = interval.begin + remaining;
        break;
      }
      remaining -= interval.end - interval.begin;
    }
  }
  const auto duration = timeline.elapsed(cutoff);
  if (duration <= 0ns ||
      CMTimeConvertScale(core_media_time(duration), track_scale, kCMTimeRoundingMethod_Default).value <= 0)
    return {};
  const auto used = audio ? audio->used_through(timeline, cutoff) : recording_media::Selection{};
  const auto frames = audio ? audio->target_frames(timeline, cutoff) : 0;
  if ((recoverable_frames && frames > *recoverable_frames) ||
      ((used.system || used.microphone) != (frames != 0))) return {};
  return RecordingMoviePlan{cutoff, duration, frames, {used.system, used.microphone}};
}

namespace {

RecordingRemuxResult remux_error(const char* operation, FrameIndex committed = 0,
                                 NSError* native = nil, std::optional<TrackKind> blocked = {},
                                 bool stalled = false,
                                 std::source_location location = std::source_location::current()) {
  // A malformed source or an invalid PCM sample is a media failure. Only
  // identify storage errors when the framework actually reports one.
  auto code = ErrorCode::capture_failed;
  if ([native.domain isEqualToString:AVFoundationErrorDomain]) {
    if (native.code == AVErrorFileAlreadyExists) code = ErrorCode::path_already_exists;
    if (native.code == AVErrorDiskFull) code = ErrorCode::storage_full;
  }
  Error error{code, "MacRecording", Retryability::after_user_action,
      {{"reason", stalled ? "recording_media_stalled" : "mp4_trim"}, {"operation", operation}}, location};
  if (native) {
    error.safe_context["nativeCode"] = std::to_string(native.code);
    error.safe_context["nativeDomain"] = native.domain.UTF8String;
  }
  std::optional<RecordingAudioSource> source;
  if (blocked == TrackKind::system) source = RecordingAudioSource::system;
  if (blocked == TrackKind::microphone) source = RecordingAudioSource::microphone;
  return {RecordingInterruption{source, std::move(error)}, committed};
}

struct CancelReader {
  AVAssetReader* reader;
  ~CancelReader() {
    if (reader.status == AVAssetReaderStatusReading) [reader cancelReading];
  }
};

}  // namespace

RecordingRemuxResult remux_recording_prefix(NSURL* source, NSURL* target,
                                            const RecordingMoviePlan& plan, RecordingAudioStore& pcm) {
  const recording_media::Selection used{plan.used_audio.system, plan.used_audio.microphone};
  const auto layout = recording_media::tracks_for(used);
  const auto limit = core_media_time(plan.duration);
  const auto video_end = CMTimeConvertScale(limit, track_scale, kCMTimeRoundingMethod_RoundHalfAwayFromZero);
  const auto grid = CMTimeConvertScale(limit, audio_rate, kCMTimeRoundingMethod_RoundTowardPositiveInfinity);
  if (!source.isFileURL || !target.isFileURL || [source isEqual:target] ||
      !CMTIME_IS_NUMERIC(video_end) || video_end.value <= 0 ||
      !CMTIME_IS_NUMERIC(grid) || grid.value <= 0 ||
      plan.frames != (layout.empty() ? 0 : static_cast<FrameIndex>(grid.value))) return remux_error("plan");
  if (plan.frames && (!pcm.rewind(used) || plan.frames > pcm.frames())) {
    if (auto issue = pcm.failure()) return {std::move(issue), pcm.frames()};
    return remux_error("pcm_prefix", pcm.frames());
  }
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:source
      options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  auto videos = [asset tracksWithMediaType:AVMediaTypeVideo];
  auto track = videos.firstObject;
  if (videos.count != 1 || [asset tracksWithMediaType:AVMediaTypeAudio].count ||
      track.naturalTimeScale != track_scale || !CMTIME_IS_NUMERIC(track.timeRange.start) ||
      CMTimeCompare(track.timeRange.duration, video_end) < 0) return remux_error("video_source");
  const auto start = track.timeRange.start;
#pragma clang diagnostic pop

  NSError* error = nil;
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
  if (!reader) return remux_error("reader_create", 0, error);
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  if (![reader canAddOutput:output]) return remux_error("reader_input", 0, reader.error);
  [reader addOutput:output];
  if (![reader startReading]) return remux_error("reader_start", 0, reader.error);
  const CancelReader cleanup{reader};

  Writer out;
  if (!(layout.empty() ? out.open_video_source(target, &error) : out.open(target, &error, layout)))
    return remux_error("writer_open", 0, error);
  auto expected = kCMTimeZero;
  const auto final_end = CMTimeAdd(start, limit);
  FrameIndex written = 0;
  std::optional<recording_media::Batch> pending;
  bool video_done = false;
  auto video_progress = RecordingClock::now();
  auto audio_progress = video_progress;
  while (!video_done || written < plan.frames) {
    @autoreleasepool {
      bool made_progress = false;
      if (!video_done && out.video_ready()) {
        if (CMTimeCompare(expected, video_end) >= 0) {
          // The compressed tail already covers the final tick. Finish this
          // input once so a long still does not pin the entire AAC stream.
          if (!out.flush_final_video(final_end))
            return remux_error("video_tail", written, out.writer.error);
          video_done = true;
        } else {
          auto sample = [output copyNextSampleBuffer];
          if (!sample) return remux_error("video_read", written, reader.error);
          const auto count = CMSampleBufferGetNumSamples(sample);
          if (count == 0) {
            CFRelease(sample);
            continue;
          }
          const auto offset = CMTimeSubtract(pts(sample), start);
          const auto duration = CMSampleBufferGetDuration(sample);
          const auto description = CMSampleBufferGetFormatDescription(sample);
          const bool valid = count == 1 && description &&
              CMFormatDescriptionGetMediaSubType(description) == kCMVideoCodecType_HEVC &&
              CMTIME_IS_NUMERIC(offset) && CMTimeCompare(offset, expected) == 0 &&
              CMTIME_IS_NUMERIC(duration) && duration.value > 0 &&
              (CMTIME_IS_NUMERIC(out.first) || sync_sample(sample));
          if (valid) out.receive(sample);
          CFRelease(sample);
          if (!valid) return remux_error("video_sample", written, reader.error);
          if (out.failed) return remux_error(CMTIME_IS_NUMERIC(out.first) ? "video_copy" : "writer_start",
                                              written, out.writer.error);
          expected = CMTimeAdd(offset, duration);
        }
        video_progress = RecordingClock::now();
        made_progress = true;
      }

      if (written < plan.frames) {
        if (!pending) {
          pending = pcm.read(std::min<FrameIndex>(1024, plan.frames - written));
          if (!pending) {
            if (auto issue = pcm.failure()) return {std::move(issue), pcm.frames()};
            return remux_error("pcm_read", written);
          }
        }
        // A track can accept independently. Never replace a partial batch,
        // and never let the video or another AAC lane reset its deadline.
        const auto result = out.offer_audio(*pending);
        if (result == Writer::AudioWrite::failed)
          return remux_error("aac_write", written, out.writer.error, out.blocked_audio_track());
        if (result == Writer::AudioWrite::complete) {
          written += pending->frame_count;
          pending.reset();
          audio_progress = RecordingClock::now();
          made_progress = true;
        } else if (result == Writer::AudioWrite::progressed) {
          made_progress = true;
        }
      }
      const auto now = RecordingClock::now();
      if (!video_done && now - video_progress >= 8s)
        return remux_error("video_write", written, out.writer.error, {}, true);
      if (written < plan.frames && now - audio_progress >= 8s)
        return remux_error("aac_write", written, out.writer.error, out.blocked_audio_track(), true);
      if (!made_progress) std::this_thread::sleep_for(200us);
    }
  }
  if (reader.status == AVAssetReaderStatusFailed) return remux_error("video_read", written, reader.error);
  const bool sealed = plan.frames ? out.finish(final_end, {limit, plan.frames}) : out.finish(final_end);
  if (!sealed) return remux_error("writer_finish", written, out.writer.error);
  return {{}, written};
}

namespace {

bool matches(CFDictionaryRef attachments, CFStringRef key, CFStringRef value) {
  auto actual = CFDictionaryGetValue(attachments, key);
  return actual && CFEqual(actual, value);
}

}  // namespace

// Read the same compressed format description a decoder sees. Reading a
// sample also distinguishes a valid but empty MP4 from a playable track.
Time verified_recording_duration(NSURL* url, const ResolvedRecording& mode) {
  if (!url.isFileURL) return 0ns;
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray<AVAssetTrack*>* tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
  if (tracks.count != 1) return 0ns;
  auto track = tracks.firstObject;
  if (track.naturalTimeScale != track_scale || CMTimeCompare(track.timeRange.start, kCMTimeZero) != 0 ||
      !CMTIME_IS_NUMERIC(track.timeRange.duration) || track.timeRange.duration.value <= 0) return 0ns;
  const auto layout = recording_media::tracks_for({mode.audio.system, mode.audio.microphone});
  const auto audio = [asset tracksWithMediaType:AVMediaTypeAudio];
  const auto length = audio.count ? audio.firstObject.timeRange.duration : kCMTimeInvalid;
  if (!valid_audio(asset, layout, length)) return 0ns;
  if (audio.count) {
    // The exact frame count was checked at seal time. Recheck both track
    // grids when opening the candidate independently before publication.
    const auto difference = CMTimeSubtract(length, track.timeRange.duration);
    if (CMTimeCompare(difference, CMTimeMake(-1, track_scale)) < 0 ||
        CMTimeCompare(difference, CMTimeAdd(CMTimeMake(1, audio_rate), CMTimeMake(1, track_scale))) > 0)
      return 0ns;
  }
  auto description = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
  if (!description || CMFormatDescriptionGetMediaSubType(description) != kCMVideoCodecType_HEVC) return 0ns;
  const auto dimensions = CMVideoFormatDescriptionGetDimensions(description);
  const auto area = mode.selection.local_pixels;
  if (dimensions.width != area.width || dimensions.height != area.height) return 0ns;
  auto extensions = CMFormatDescriptionGetExtensions(description);
  const bool hdr = mode.format.range == RecordingRange::hdr;
  const auto primaries = hdr ? kCVImageBufferColorPrimaries_ITU_R_2020 :
      mode.format.sdr_gamut == RecordingSdrGamut::display_p3 ? kCVImageBufferColorPrimaries_P3_D65 :
                                                             kCVImageBufferColorPrimaries_ITU_R_709_2;
  const auto transfer = hdr ? kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ : kCVImageBufferTransferFunction_sRGB;
  const auto matrix = hdr ? kCVImageBufferYCbCrMatrix_ITU_R_2020 : kCVImageBufferYCbCrMatrix_ITU_R_709_2;
  if (!extensions || !matches(extensions, kCMFormatDescriptionExtension_ColorPrimaries, primaries) ||
      !matches(extensions, kCMFormatDescriptionExtension_TransferFunction, transfer) ||
      !matches(extensions, kCMFormatDescriptionExtension_YCbCrMatrix, matrix)) return 0ns;
  auto atoms = (__bridge NSDictionary*)CFDictionaryGetValue(
      extensions, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  NSData* configuration = atoms[@"hvcC"];
  if (configuration.length < 23) return 0ns;
  const auto* bytes = static_cast<const std::uint8_t*>(configuration.bytes);
  const auto expected_depth = hdr ? 2 : 0;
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
  return media_time(track.timeRange.duration).value_or(0ns);
#pragma clang diagnostic pop
}

}  // namespace hdrshot

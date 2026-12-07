#include "platform/macos/macos_recording_writer.hpp"

#include "ports/recording_port.hpp"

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
  url_ = nil;
  writer = nil;
  first = written_through = kCMTimeInvalid;
  failed = false;
}

bool Writer::open(NSURL* url, NSError** error, std::span<const recording_media::Track> tracks) {
  close();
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
  writer.movieTimeScale = audio_tracks_.empty() ? track_scale : audio_movie_scale;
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
  if (failed || (!input && !sync_sample(sample))) return;
  const auto source = pts(sample);
  if (!audio_tracks_.empty()) {
    if (!CMTIME_IS_NUMERIC(source) ||
        (CMTIME_IS_NUMERIC(latest_video_source_) &&
         (source.epoch != latest_video_source_.epoch ||
          CMTimeCompare(source, latest_video_source_) <= 0))) {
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
    [writer startSessionAtSourceTime:audio_tracks_.empty() ? first : kCMTimeZero];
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
  return !input || input.readyForMoreMediaData || writer.status != AVAssetWriterStatusWriting;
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
  if (audio_tracks_.empty() || !CMTIME_IS_NUMERIC(source)) return source;
  // Audio uses an exact zero-based frame grid. Rebase compressed video to the
  // same origin and convert its boundaries to the separate HEVC track grid.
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

bool Writer::verify_audio(CMTime audio_duration, CMTime video_duration) const {
  AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url_
      options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  auto videos = [asset tracksWithMediaType:AVMediaTypeVideo];
  auto video = videos.firstObject;
  auto tracks = [asset tracksWithMediaType:AVMediaTypeAudio];
  if (videos.count != 1 || video.naturalTimeScale != track_scale ||
      CMTimeCompare(video.timeRange.start, kCMTimeZero) != 0 ||
      CMTimeCompare(video.timeRange.duration, video_duration) != 0 ||
      tracks.count != audio_tracks_.size()) return false;
  for (std::size_t i = 0; i < audio_tracks_.size(); ++i) {
    const auto& expected = audio_tracks_[i];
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
  if (audio_tracks_.front().in_alternate_group) {
    auto group = [asset mediaSelectionGroupForMediaCharacteristic:AVMediaCharacteristicAudible];
    if (group.options.count != audio_tracks_.size() || !group.defaultOption.playable) return false;
  }
#pragma clang diagnostic pop
  return true;
}

bool Writer::finish(CMTime end) {
  return audio_tracks_.empty() && !failed && write_tail(end) && seal(end);
}

bool Writer::finish(CMTime end, AudioCutoff audio) {
  if (audio_tracks_.empty() || failed || !tail || !CMTIME_IS_NUMERIC(end) ||
      !CMTIME_IS_NUMERIC(audio.effective_end) || audio.effective_end.epoch != 0 ||
      CMTimeCompare(CMTimeAdd(first, audio.effective_end), end) != 0) return false;

  // A frame is included iff its start is strictly before the exact cutoff.
  // Verify the caller's declared count independently of what it submitted.
  const auto target = CMTimeConvertScale(audio.effective_end, audio_rate,
                                         kCMTimeRoundingMethod_RoundTowardPositiveInfinity);
  if (!CMTIME_IS_NUMERIC(target) || target.value <= 0 ||
      static_cast<recording_media::FrameIndex>(target.value) != audio.frames ||
      next_audio_frame_ != audio.frames) return false;

  const auto video_end = video_time(end);
  if (!CMTIME_IS_NUMERIC(video_end) || CMTimeCompare(video_end, kCMTimeZero) <= 0) return false;
  const auto audio_end = CMTimeMake(target.value, audio_rate);
  if (CMTimeCompare(video_end, video_time(pts(tail))) == 0) {
    // The preceding sample already reaches this tick. The pending tail has
    // no duration on the video grid, so leave it out of the physical file.
    if (!CMTIME_IS_NUMERIC(written_through) ||
        CMTimeCompare(video_end, video_time(written_through)) != 0) return false;
    CFRelease(std::exchange(tail, nullptr));
  } else if (!write_tail(end)) {
    return false;
  }

  // The final written video sample already carries the video-grid end.
  // Do not let the session edit truncate a legal audio sample.
  return seal(CMTimeMaximum(video_end, audio_end)) && verify_audio(audio_end, video_end);
}

bool Writer::finish_for_trim(CMTime end) {
  if (audio_tracks_.empty()) return finish(end);
  if (failed || next_audio_frame_ == 0 || !write_tail(end)) return false;
  return seal(CMTimeMaximum(video_time(end),
      CMTimeMake(static_cast<std::int64_t>(next_audio_frame_), audio_rate)));
}

bool Writer::seal(CMTime session_end) {
  [writer endSessionAtSourceTime:session_end];
  [input markAsFinished];
  for (AVAssetWriterInput* lane in audio_inputs_) [lane markAsFinished];
  const auto done = dispatch_semaphore_create(0);
  [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
  return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC)) == 0 &&
      writer.status == AVAssetWriterStatusCompleted;
}

}  // namespace hdrshot

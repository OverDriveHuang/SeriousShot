#pragma once

#include "application/recording_media.hpp"
#include "ports/recording_port.hpp"

#include <array>

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>

namespace hdrshot {

class RecordingAudioStore;

inline constexpr CMTimeScale track_scale = 600000;

bool sync_sample(CMSampleBufferRef sample);
CMTime pts(CMSampleBufferRef sample);

// The serial owner feeds compressed video and pre-cut, contiguous PCM batches.
// PCM indices are relative to the first accepted video sample.
class Writer {
 public:
  Writer() = default;
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;
  ~Writer();

  bool open(NSURL* url, NSError** error, std::span<const recording_media::Track> tracks = {});
  // Retain 'first' on the host clock but write a zero-based HEVC-only source.
  bool open_video_source(NSURL* url, NSError** error);
  // Supply Timeline::elapsed(stop), not a host timestamp. The sealed source
  // can be longer when earlier video samples have already been committed.
  [[nodiscard]] std::optional<recording_media::Time> seal_video_source(recording_media::Time duration);
  void receive(CMSampleBufferRef sample);
  // Audio batches are already cut and mapped to the 48 kHz effective time grid.
  bool append_audio(const recording_media::Batch& batch);
  enum class AudioWrite { blocked, progressed, complete, failed };
  AudioWrite offer_audio(const recording_media::Batch& batch);
  [[nodiscard]] std::optional<recording_media::TrackKind> blocked_audio_track() const;
  [[nodiscard]] bool video_ready() const;
  bool finish(CMTime end);
  bool flush_final_video(CMTime end);

  struct AudioCutoff {
    CMTime effective_end;  // Exact cutoff relative to the first video frame, before host-clock rounding.
    recording_media::FrameIndex frames;  // Half-open target from the shared timeline.
  };
  bool finish(CMTime end, AudioCutoff audio);
  // Seal a private source for rebuilding a physically truncated prefix.
  bool finish_for_trim(CMTime end);
  void close();

  CMSampleBufferRef tail = nullptr;
  AVAssetWriter* writer = nil;
  CMTime first = kCMTimeInvalid;
  CMTime written_through = kCMTimeInvalid;
  bool failed = false;

 private:
  bool write_tail(CMTime end);
  bool add_audio_inputs();
  CMTime video_time(CMTime source) const;
  bool seal(CMTime session_end);
  bool verify_audio(CMTime audio_duration, CMTime video_duration) const;

  AVAssetWriterInput* input = nil;
  std::vector<recording_media::Track> audio_tracks_;
  NSMutableArray<AVAssetWriterInput*>* audio_inputs_ = nil;
  NSMutableArray* pcm_formats_ = nil;
  recording_media::FrameIndex next_audio_frame_{};
  std::array<bool, 3> audio_lanes_appended_{};
  CMTime latest_video_source_ = kCMTimeInvalid;
  bool skipped_video_reference_{};
  bool zero_based_{};
  bool video_finished_{};
  NSURL* url_ = nil;
};

struct RecordingMoviePlan {
  recording_media::Time source_cutoff{};
  recording_media::Time duration{};
  recording_media::FrameIndex frames{};
  RecordingAudioSelection used_audio{};
  [[nodiscard]] bool needs_remux(recording_media::Time sealed_duration) const {
    return frames != 0 || duration != sealed_duration;
  }
  friend bool operator==(const RecordingMoviePlan&, const RecordingMoviePlan&) = default;
};

// Recompute this key (and compare the stop version) before publishing. Pass
// nullptr only for an explicitly reported video-only recovery or no audio.
[[nodiscard]] std::optional<RecordingMoviePlan> recording_movie_plan(
    const recording_media::Timeline&, const recording_media::Audio*, recording_media::Time source_cutoff,
    std::optional<recording_media::FrameIndex> recoverable_frames = std::nullopt);

struct RecordingRemuxResult {
  std::optional<RecordingInterruption> failure;
  // On PCM or AAC failure this is a conservative all-lane retry bound.
  recording_media::FrameIndex committed_frames{};
};

[[nodiscard]] RecordingRemuxResult remux_recording_prefix(
    NSURL* source, NSURL* target, const RecordingMoviePlan&, RecordingAudioStore& pcm);
// Set mode.audio to plan.used_audio on a copy of the resolved mode.
[[nodiscard]] recording_media::Time verified_recording_duration(NSURL* url, const ResolvedRecording& mode);

}  // namespace hdrshot

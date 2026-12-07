#pragma once

#include "application/recording_media.hpp"

#include <array>

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>

namespace hdrshot {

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
  void receive(CMSampleBufferRef sample);
  // Audio batches are already cut and mapped to the 48 kHz effective time grid.
  bool append_audio(const recording_media::Batch& batch);
  enum class AudioWrite { blocked, progressed, complete, failed };
  AudioWrite offer_audio(const recording_media::Batch& batch);
  [[nodiscard]] std::optional<recording_media::TrackKind> blocked_audio_track() const;
  [[nodiscard]] bool video_ready() const;
  bool finish(CMTime end);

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
  NSURL* url_ = nil;
};

}  // namespace hdrshot

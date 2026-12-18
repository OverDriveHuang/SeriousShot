#pragma once

#include "application/recording_media.hpp"
#include "ports/recording_port.hpp"

#import <AVFoundation/AVFoundation.h>

#include <cstdio>

class QString;

namespace hdrshot {

inline constexpr unsigned recording_audio_rate = 48000;

RecordingAudioStatus microphone_authorization();
RecordingAudioSource public_audio_source(recording_media::Source source);
std::optional<recording_media::Time> media_time(CMTime time);
CMTime core_media_time(recording_media::Time time);

struct NativeAudioPacket {
  recording_media::Time start;
  unsigned sample_rate;
  std::optional<recording_media::FrameIndex> first_device_frame;
  unsigned channels;
  std::vector<float> interleaved;
};

// Only fixed operation names and measured quantities cross the input callback.
struct AudioIssue {
  const char* reason{"packet_unreadable"};
  std::optional<std::int64_t> observed{}, expected{}, limit{}, native_code{};
};

std::optional<NativeAudioPacket> read_system_audio(CMSampleBufferRef sample, AudioIssue* issue = nullptr);
std::optional<NativeAudioPacket> read_microphone_audio(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp,
                                                       AudioIssue* issue = nullptr);

// Adjacent observed anchors describe each native packet on the shared host clock.
class RecordingAudioClock {
 public:
  struct Update {
    std::optional<recording_media::PcmBlock> block;
    bool discontinuity{};
    AudioIssue issue{};
  };

  Update observe(NativeAudioPacket packet);
  [[nodiscard]] std::optional<recording_media::Time> last_anchor() const;

 private:
  std::optional<NativeAudioPacket> previous_;
};

// Owns an unlinked 0600 spool. Only accepted, already-cut effective PCM goes here.
// The spool is used to create an exact AAC prefix when an earlier stop arrives.
class RecordingPcmSpool {
 public:
  RecordingPcmSpool() = default;
  RecordingPcmSpool(const RecordingPcmSpool&) = delete;
  RecordingPcmSpool& operator=(const RecordingPcmSpool&) = delete;
  ~RecordingPcmSpool();

  bool open(const QString& movie_path, std::span<const recording_media::Track> tracks);
  void close();
  bool append(const recording_media::Batch& batch);
  bool rewind();
  std::optional<recording_media::Batch> read(std::size_t frames);
  [[nodiscard]] recording_media::FrameIndex frames() const { return written_; }

 private:
  friend struct RecordingPcmSpoolTestAccess;
  std::FILE* file_{};
  std::vector<unsigned> channels_;
  bool rebuild_mix_{};
  recording_media::FrameIndex written_{};
  recording_media::FrameIndex read_{};
};

}  // namespace hdrshot

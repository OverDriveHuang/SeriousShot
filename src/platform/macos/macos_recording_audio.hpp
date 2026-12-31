#pragma once

#include "application/recording_media.hpp"
#include "ports/recording_port.hpp"

#import <AVFoundation/AVFoundation.h>

#include <cstdio>
#include <memory>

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
  // Earliest native timestamp, before rescheduling or copying the packet.
  std::optional<recording_media::Time> capture_floor{start};
};

// Only fixed operation names and measured quantities cross the input callback.
struct AudioIssue {
  const char* reason{"packet_unreadable"};
  std::optional<std::int64_t> observed{}, expected{}, limit{}, native_code{};
};

std::optional<NativeAudioPacket> read_system_audio(CMSampleBufferRef sample, AudioIssue* issue = nullptr,
    CMTime received = CMClockGetTime(CMClockGetHostTimeClock()));
std::optional<NativeAudioPacket> read_microphone_audio(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp,
    AudioIssue* issue = nullptr, CMTime received = CMClockGetTime(CMClockGetHostTimeClock()));

// Adjacent observed anchors describe each native packet on the shared host clock.
class RecordingAudioClock {
 public:
  struct Update {
    std::optional<recording_media::PcmBlock> block;
    bool discontinuity{};
    AudioIssue issue{};
  };

  // A file waits for both anchors. Live mode emits the completed packet at
  // its own end and corrects clock drift at the next continuous boundary.
  enum class Delivery { recording, live };
  Update observe(NativeAudioPacket packet, Delivery delivery = Delivery::recording,
                 std::optional<recording_media::Time> received = {});
  [[nodiscard]] std::optional<recording_media::Time> last_anchor() const;

 private:
  std::optional<NativeAudioPacket> previous_;
  recording_media::FrameIndex previous_frames_{};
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
  [[nodiscard]] std::optional<int> native_error() const { return native_error_; }

 private:
  friend struct RecordingPcmSpoolTestAccess;
  friend struct RecordingAudioStoreTestAccess;
  friend class RecordingAudioStore;
  bool write_frames(std::span<const float> samples, std::size_t frames);
  bool read_frames(std::span<float> samples, std::size_t frames);
  std::FILE* file_{};
  std::optional<int> native_error_;
  std::vector<unsigned> channels_;
  bool rebuild_mix_{};
  recording_media::FrameIndex written_{};
  recording_media::FrameIndex read_{};
};

// One movie only. The media thread owns the cursor. Disk work never runs
// under the producer lock. Never open a store for a preview or cast.
class RecordingAudioStore {
 public:
  RecordingAudioStore();
  RecordingAudioStore(const RecordingAudioStore&) = delete;
  RecordingAudioStore& operator=(const RecordingAudioStore&) = delete;
  ~RecordingAudioStore();

  // No file is created until a source actually contributes frames.
  bool open(const QString& movie_path);
  // One producer. Check before Audio::pull(..., 1024). A slot includes any
  // in-flight batch and cannot be stolen by the disk worker.
  [[nodiscard]] bool writable() const;
  bool advance_silence(recording_media::FrameIndex through);
  bool append(recording_media::Batch&& batch);
  [[nodiscard]] recording_media::FrameIndex submitted() const;
  // Complete, common, recoverable prefix only. Includes proved all-off gaps.
  [[nodiscard]] recording_media::FrameIndex frames() const;
  [[nodiscard]] std::optional<RecordingInterruption> failure(
      RecordingClock::time_point now = RecordingClock::now()) const;

  // Finalization thread only, outside all capture/GUI locks. Even on failure
  // the committed prefix can be rewound and read for a shorter candidate.
  bool drain();
  bool rewind(recording_media::Selection used);
  std::optional<recording_media::Batch> read(std::size_t frames);
  void close();

 private:
  friend struct RecordingAudioStoreTestAccess;
  struct State;
  std::array<RecordingPcmSpool, 2> files_;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

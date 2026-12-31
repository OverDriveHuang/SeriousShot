#pragma once

#include "application/recording_media.hpp"
#include "ports/recording_port.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct IAudioCaptureClient;

namespace hdrshot::windows_recording {

inline constexpr unsigned audio_sample_rate = 48000;

[[nodiscard]] RecordingAudioStatus probe_audio_source(RecordingAudioSource,
                                                      RecordingDiagnostic* problem = nullptr);

struct StereoFrame {
  float left{}, right{};
};

// Construct once per loopback endpoint. The reader supplies one interleaved
// frame in the endpoint's native sample format, converted to float.
class SystemDownmix {
 public:
  SystemDownmix() = default;
  SystemDownmix(unsigned channels, std::uint32_t mask);

  template <class Read>
  [[nodiscard]] StereoFrame mix(Read read) const {
    StereoFrame frame;
    for (std::size_t i = 0; i < gains_.size(); ++i) {
      const auto gain = gains_[i];
      if (!gain.left && !gain.right) continue;
      const auto value = read(i);
      if (gain.left) frame.left += gain.left * value;
      if (gain.right) frame.right += gain.right * value;
    }
    return frame;
  }

 private:
  std::vector<StereoFrame> gains_;
};

struct AudioInterruption {
  recording_media::Source source;
  recording_media::SourceState state;
  std::string detail;
};

struct AudioInputEvent {
  RecordingClock::time_point at;
  std::optional<recording_media::PcmBlock> block;
  std::optional<RecordingDiagnostic> diagnostic;
  recording_media::SourceState state{recording_media::SourceState::available};
};

// One capture per attempt, one FIFO per source. Only the serial media
// consumer calls take/consume. A taken item still occupies its budget.
class AudioCapture {
 public:
  AudioCapture(std::uint64_t attempt, recording_media::Selection);
  // A supplied client is opened on its endpoint owner and transfers one
  // reference. Its input is 48 kHz float (system stereo, microphone mono).
  using ClientFactory = std::function<IAudioCaptureClient*(recording_media::Source)>;
  AudioCapture(std::uint64_t attempt, recording_media::Selection, ClientFactory);
  ~AudioCapture();
  void open();
  [[nodiscard]] std::chrono::milliseconds service_interval() const;
  [[nodiscard]] const std::optional<AudioInterruption>& failure() const;
  [[nodiscard]] std::optional<RecordingDiagnostic> first_fault() const;
  [[nodiscard]] std::size_t buffered(recording_media::Source) const;
  [[nodiscard]] std::optional<AudioInputEvent> take(recording_media::Source);
  void consume(recording_media::Source);
  [[nodiscard]] RecordingClock::time_point last_progress(recording_media::Source) const;
  void set_cutoff(recording_media::Time);
  // Seal ingress immediately. Destruction joins both endpoint owners.
  void close();
  // Collect Stop failures separately from sealed PCM. Wait at most 30 ms
  // for late drivers; the attempt still owns them until destruction.
  [[nodiscard]] std::vector<RecordingDiagnostic> take_cleanup();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Spools PCM until the final effective cutoff is known, so AAC never sees
// samples outside that cutoff. The finalized video-only source stays reusable.
class AudioWriter {
 public:
  struct EncodingOptions {
    std::chrono::milliseconds stall_timeout{8000};
    std::function<void(recording_media::TrackKind, recording_media::FrameIndex)> before_submit;
    // Wake the recording loop only. May run on the writer thread or during
    // timeout detection, always after pcm_error() becomes observable.
    std::function<void()> on_pcm_failure;
    std::function<void(recording_media::TrackKind, recording_media::FrameIndex)> before_pcm_write;
    std::size_t pcm_capacity_frames{audio_sample_rate};
    std::size_t pcm_capacity_batches{256};
  };
  AudioWriter(const std::filesystem::path& video_path, std::span<const recording_media::Track>);
  AudioWriter(const std::filesystem::path& video_path, std::span<const recording_media::Track>,
              EncodingOptions);
  // Dynamic Audio uses three in-memory slots but does not decide file tracks
  // until the final protected video prefix and the active intervals are known.
  AudioWriter(const std::filesystem::path& video_path, EncodingOptions);
  ~AudioWriter();
  void note_video_pts(recording_media::Time pts);
  // After an encoder interruption, discard admitted inputs with no packet.
  // Map the first missing timestamp back across pauses to cap both tracks.
  void retain_video_prefix(std::size_t samples, recording_media::Timeline& timeline);
  void retain_audio_prefix(recording_media::FrameIndex frames, recording_media::Timeline& timeline);
  // One producer checks capacity before pulling audio. The in-flight batch
  // occupies both frame and batch capacity until all tracks have flushed.
  [[nodiscard]] std::size_t writable_frames() const;
  // Advance only to the absolute cursor proved by Audio::advance_silent_through.
  void advance_silence(recording_media::FrameIndex);
  void write(recording_media::Batch);
  [[nodiscard]] recording_media::FrameIndex accepted_frames() const;
  // Poll on the producer thread to detect a stalled write even without a wake.
  [[nodiscard]] std::optional<std::string> pcm_error() const;
  [[nodiscard]] std::optional<RecordingDiagnostic> pcm_fault() const;
  // Seal, drain and join. After a failure only written_frames() can be reused.
  void drain();
  [[nodiscard]] std::optional<std::string> finish(
      const std::filesystem::path& destination, recording_media::Time duration,
      recording_media::FrameIndex target_frames);
  [[nodiscard]] std::optional<std::string> finish(
      const std::filesystem::path& destination, recording_media::Time duration,
      recording_media::FrameIndex target_frames, recording_media::Selection used);
  [[nodiscard]] recording_media::FrameIndex written_frames() const;
  // Like recoverable_frames(), describes only the most recent finish().
  [[nodiscard]] std::optional<RecordingDiagnostic> encoding_fault() const;
  // Valid after a failed AAC pass. Retry only through this common prefix.
  [[nodiscard]] recording_media::FrameIndex recoverable_frames() const;

 private:
  std::optional<std::string> finish_impl(const std::filesystem::path&, recording_media::Time,
                                        recording_media::FrameIndex, std::optional<recording_media::Selection>);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot::windows_recording

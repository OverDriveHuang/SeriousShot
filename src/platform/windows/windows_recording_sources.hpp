#pragma once

#include "platform/windows/windows_recording_audio.hpp"

#include <array>
#include <functional>
#include <memory>
#include <vector>

namespace hdrshot::windows_recording {

// One owner per selection. All callbacks to the GUI are dispatched, never
// executed inline by a device or by the media thread.
class AudioSources {
 public:
  using Dispatch = std::function<void(std::function<void()>)>;
  using Revoke = std::function<void()>;
  using Post = std::function<void(RecordingEvent)>;
  using Snapshot = std::function<void(std::uint8_t, std::array<std::uint64_t, 2>,
                                      RecordingClock::time_point)>;

  AudioSources(RecordingAudioScope scope, Dispatch dispatch, AudioCapture::ClientFactory factory = {});
  ~AudioSources();
  [[nodiscard]] bool set(RecordingSourceCommand, RecordingPort::SourceHandler);
  // revoke and wake must be nonblocking. Neither may call back into AudioSources.
  [[nodiscard]] bool bind(const RecordingRequest&, Revoke revoke = {}, std::function<void()> wake = {});
  void close(RecordingPort::SourceReleased released = {});

  // Recorder only. Pump before pulling through 'closed'. For final drains
  // permit already admitted prefixes to be consumed after close().
  void pump(recording_media::Audio&, const recording_media::Timeline&, RecordingClock::time_point now,
            recording_media::Time closed, bool finishing, Post post);
  [[nodiscard]] bool pending() const;
  // Recorder only, after its final pull or abandonment. An Attempt can live
  // past release, but must not keep residual PCM or accept a pending anchor.
  // Forward the final diagnostics on the attempt's channel before its result.
  // Endpoint retirement and its GUI acknowledgement remain separate barriers.
  [[nodiscard]] std::vector<RecordingDiagnostic> finish_media();

  // Short critical sections shared with synchronous revocation. Convert PCM
  // outside this lock. The final check covers both active and inactive lanes.
  [[nodiscard]] bool snapshot(const Snapshot&) const;
  [[nodiscard]] bool submit(const recording_media::Batch&, const std::function<void()>&) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot::windows_recording

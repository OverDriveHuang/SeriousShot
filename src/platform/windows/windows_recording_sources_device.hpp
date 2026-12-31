#pragma once

#include "platform/windows/windows_recording_audio.hpp"

namespace hdrshot::windows_recording::source_device {

enum class Mode { stop, preview, recording, drain };

// Invoked synchronously on one endpoint's MTA. Never retain a borrowed buffer
// or a live COM interface outside that thread. A drain only completes the
// pre-cutoff prefix of a movie; it cannot open or promote an endpoint.
struct Callbacks {
  std::function<Mode()> mode;
  std::function<bool(std::shared_ptr<const RecordingSourceIdentity>, unsigned rate)> started;
  std::function<void(float)> preview;
  std::function<void(recording_media::PcmBlock&&)> pcm;
  std::function<void(RecordingDiagnostic, RecordingSourceError)> problem;
  std::function<void(std::chrono::milliseconds)> wait;
};

void run(recording_media::Source, const AudioCapture::ClientFactory&,
         const std::shared_ptr<const RecordingSourceIdentity>& expected, const Callbacks&);

}  // namespace hdrshot::windows_recording::source_device

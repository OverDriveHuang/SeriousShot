#pragma once

#include "ports/recording_port.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_recording_audio.hpp"

#include <functional>
#include <memory>

namespace hdrshot {

class WindowsRecordingWindows;

class WindowsRecordingPort final : public RecordingPort {
 public:
  explicit WindowsRecordingPort(FileStorePort&, const WindowsRecordingWindows* windows = nullptr,
      std::function<WindowsBorderlessAccess()> prepare_borderless = {},
      windows_recording::AudioCapture::ClientFactory client = {});
  ~WindowsRecordingPort() override;

  // GUI thread only. Each probe and recording takes its own snapshot.
  void set_capture_options(WindowsCaptureOptions options);
  void resolve(RecordingQuery, ResolveCompletion) override;
  void cancel_resolve(OperationId) override;
  void set_display_changed_handler(std::function<void()> handler);
  void start(RecordingRequest, EventHandler) override;
  void stop_or_cancel(RecordingStop) override;
  [[nodiscard]] RecordingPortCapabilities capabilities() const override;
  bool set_paused(RecordingPauseCommand) override;
  bool set_audio_source(RecordingSourceCommand, SourceHandler) override;
  bool close_audio_scope(RecordingAudioScope, SourceReleased) override;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

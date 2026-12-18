#pragma once

#include "ports/recording_port.hpp"
#include "platform/windows/windows_capture.hpp"

#include <functional>
#include <memory>

namespace hdrshot {

class WindowsRecordingWindows;
namespace recording_media { struct Selection; }
namespace windows_recording { class AudioCapture; }

class WindowsRecordingPort final : public RecordingPort {
 public:
  explicit WindowsRecordingPort(FileStorePort&, const WindowsRecordingWindows* windows = nullptr,
      std::function<WindowsBorderlessAccess()> prepare_borderless = {},
      std::function<std::unique_ptr<windows_recording::AudioCapture>(
          std::uint64_t, recording_media::Selection)> make_audio = {});
  ~WindowsRecordingPort() override;

  void resolve(RecordingQuery, ResolveCompletion) override;
  void cancel_resolve(OperationId) override;
  void set_display_changed_handler(std::function<void()> handler);
  void start(RecordingRequest, EventHandler) override;
  void stop_or_cancel(RecordingStop) override;
  [[nodiscard]] RecordingPortCapabilities capabilities() const override;
  bool request_audio_permission(RecordingAudioSource, PermissionCompletion) override;
  bool set_paused(RecordingPauseCommand) override;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

#pragma once

#include "ports/recording_port.hpp"
#include "windows_capture.hpp"
#include "windows_recording_wake.hpp"

#include <filesystem>
#include <functional>
#include <memory>

namespace hdrshot {

// The worker owns a Windows Runtime MTA and Media Foundation startup for the
// lifetime of this object. All operations and destruction are on that worker.
class WindowsRecordingVideo final {
 public:
  static Result<ResolvedRecording, Error> resolve(const RecordingQuery& query);
  static Result<std::unique_ptr<WindowsRecordingVideo>, Error> open(
      const RecordingRequest& request, const std::filesystem::path& video_file,
      windows_recording::WakeSignal wake = {}, WindowsBorderlessAccess access = {},
      RecordingDiagnostic* border = nullptr);

  ~WindowsRecordingVideo();
  const ResolvedRecording& actual_spec() const noexcept;
  bool may_delay_output() const noexcept;
  Result<std::optional<RecordingClock::time_point>, Error> poll_frame();
  // Encoder admission time, before waiting for compressed output or writing it.
  Result<RecordingClock::time_point, Error> submit_frame(std::chrono::nanoseconds pts);
  // The returned callback is safe on the command thread. Already accepted
  // frames stay available to the worker for a bounded final drain.
  std::function<void()> stop_ingress() const;
  void close_capture() noexcept;
  // A bounded final drain can end before poll_frame reaches a latched WGC
  // error. Call after close_capture to collect it exactly once.
  [[nodiscard]] std::optional<Error> take_capture_failure();
  struct Completion {
    std::size_t samples{};
    std::optional<Error> drain_failure;
  };
  Result<Completion, Error> finish(std::chrono::nanoseconds duration);

 private:
  struct Impl;
  explicit WindowsRecordingVideo(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot

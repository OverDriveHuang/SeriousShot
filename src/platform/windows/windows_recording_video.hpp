#pragma once

#include "ports/recording_port.hpp"
#include "windows_capture.hpp"
#include "windows_cast_admission.hpp"
#include "windows_recording_wake.hpp"

#include <filesystem>
#include <functional>
#include <memory>

namespace hdrshot {
namespace windows_cast { class Sender; }

// The worker owns a Windows Runtime MTA and Media Foundation startup for the
// lifetime of this object. All operations and destruction are on that worker.
class WindowsRecordingVideo final {
 public:
  static Result<ResolvedRecording, Error> resolve(
      const RecordingQuery& query, WindowsCaptureOptions options = {});
  static Result<std::unique_ptr<WindowsRecordingVideo>, Error> open(
      const RecordingRequest& request, const std::filesystem::path& video_file,
      windows_recording::WakeSignal wake = {}, WindowsBorderlessAccess access = {},
      RecordingDiagnostic* border = nullptr, windows_cast::Sender* live = nullptr,
      WindowsCaptureOptions options = {});

  ~WindowsRecordingVideo();
  const ResolvedRecording& actual_spec() const noexcept;
  bool may_delay_output() const noexcept;
  // Poll returns bounded source time for the timeline. Keep both QPC stamps
  // and the observation order available for independent capture validation.
  Result<std::optional<RecordingClock::time_point>, Error> poll_frame(
      RecordingClock::time_point floor = {}, bool local_only = false);
  RecordingClock::time_point frame_original_at() const noexcept;
  RecordingClock::time_point frame_received_at() const noexcept;
  std::uint64_t frame_sequence() const noexcept;
  void request_refresh(const CastVideoPlan& plan, RecordingClock::time_point floor);
  void cancel_refresh() noexcept;
  void update_idle(const CastVideoPlan& plan);
  bool has_surface() const noexcept;
  std::optional<windows_cast::CaptureEvidence> renewal(
      const CastVideoPlan&, const windows_cast::CaptureAdmission&) const;
  std::optional<std::uint64_t> retained_revision(const CastVideoPlan&) const;
  bool has_frozen_capture(const CastVideoPlan&, std::uint64_t capture_revision) const;
  // Encoder admission time, before waiting for compressed output or writing it.
  // A zero value means the live input was superseded or skipped before admission.
  Result<RecordingClock::time_point, Error> submit_frame(std::chrono::nanoseconds pts,
                                                       bool repeat_live_frame = false,
                                                       std::optional<CastVideoPlan> frozen = {},
                                                       std::uint64_t capture_revision = 0,
                                                       const windows_cast::CaptureEvidence* evidence = nullptr);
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

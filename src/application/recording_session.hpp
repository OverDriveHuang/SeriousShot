#pragma once

#include "application/recording_diagnostics.hpp"

#include <array>

namespace hdrshot {

enum class RecordingPhase { idle, selecting, starting, recording, saving };

struct RecordingProtectionState {
  RecordingProtectionGeneration generation;
  bool ready{};
  bool drained{};
};

struct RecordingSessionState {
  RecordingPhase phase{RecordingPhase::idle};
  std::optional<RecordingSelection> selection;
  std::optional<ResolvedRecording> resolved;
  std::optional<Error> capability_error;
  std::optional<RecordingFirstFrame> first_frame;
  std::optional<SessionId> attempt;
  bool startup_wait_expired{};
  RecordingPortCapabilities capabilities;
  RecordingAudioSelection audio;
  std::optional<OperationId> capability_query;
  std::optional<RecordingAudioSource> requesting_permission;
  std::optional<RecordingAudioPermission> audio_permission;
  std::array<std::optional<RecordingAudioLevel>, 2> audio_levels;
  bool paused{};
  std::optional<RecordingPauseCommand> pending_pause;
  std::optional<Error> pause_error;
  std::optional<RecordingStop> stop;
  bool stop_cutoff_installed{};
  std::vector<RecordingProtectionState> protection;
  std::optional<RecordingInterruption> interruption;
  std::chrono::nanoseconds elapsed{};
  RecordingClock::time_point elapsed_at_time{};

  [[nodiscard]] std::chrono::nanoseconds elapsed_at(RecordingClock::time_point now) const;
  [[nodiscard]] bool show_saving_at(RecordingClock::time_point now) const;
};

class RecordingSession {
 public:
  using StateChanged = std::function<void(const RecordingSessionState&)>;
  using Finished = std::function<void(const RecordingEvent&)>;

  RecordingSession(RecordingPort& port, StateChanged changed, Finished finished);
  ~RecordingSession();
  RecordingSession(const RecordingSession&) = delete;
  RecordingSession& operator=(const RecordingSession&) = delete;

  [[nodiscard]] const RecordingSessionState& state() const { return state_; }
  void set_diagnostics(DiagnosticsPort* port) { diagnostics_.attach(port); }
  [[nodiscard]] bool open();
  void select(std::optional<RecordingSelection> selection, RecordingFormat format);
  void select(std::optional<RecordingSelection> selection, RecordingFormat format,
      RecordingAudioSelection audio);
  void set_format(RecordingFormat);
  void set_audio(RecordingAudioSelection);
  bool request_audio_permission(RecordingAudioSource);
  [[nodiscard]] bool start(std::string output_directory,
      std::optional<RecordingClock::time_point> first_frame_deadline = {},
      std::optional<OperationId> expected_query = {});
  bool set_paused(bool paused, RecordingClock::time_point at);
  // Register the generation before asking the native port to protect its windows.
  bool hold_protection(SessionId attempt, RecordingProtectionGeneration generation);
  bool stop(RecordingStopReason reason, RecordingClock::time_point at);
  void dismiss();
  void finish_before_quit(std::function<void()> ready, RecordingClock::time_point at);

 private:
  void cancel_pending_query();
  void request_capability();
  void event(SessionId attempt, RecordingEvent event);
  void dispatch_stop();
  void enter_saving(RecordingClock::time_point at);
  void finish_if_released();
  void record_audio_level(const RecordingAudioLevel&);
  void apply_pause(const RecordingPauseApplied&);
  void notify() const;
  void complete_quit();

  RecordingPort& port_;
  RecordingDiagnostics diagnostics_;
  StateChanged changed_;
  Finished finished_;
  RecordingSessionState state_;
  RecordingFormat format_;
  RecordingAudioSelection audio_;
  OperationId query_;
  OperationId permission_;
  SessionId last_attempt_;
  std::optional<RecordingQuery> pending_query_;
  std::optional<RecordingStop> startup_timeout_;
  std::optional<RecordingPauseBoundary> confirmed_pause_;
  std::optional<Error> attempt_contract_error_;
  std::optional<RecordingClock::time_point> first_frame_deadline_;
  std::function<void()> quitting_;
  std::uint64_t stop_version_{};
  std::uint64_t dispatched_stop_version_{};
  std::uint64_t pause_sequence_{};
  unsigned drain_notifications_{};
  bool port_started_{};
  bool dispatched_startup_timeout_{};
  bool delivering_result_{};
  bool finished_attempt_{};
  bool released_{};
  bool published_{};
  // Callbacks can remain queued after the owner tears down the GUI.
  std::shared_ptr<int> lifetime_{std::make_shared<int>()};
};

}  // namespace hdrshot

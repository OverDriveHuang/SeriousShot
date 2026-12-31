#pragma once

#include "application/recording_diagnostics.hpp"

#include <array>
#include <deque>

namespace hdrshot {

enum class RecordingPhase { idle, selecting, starting, recording, saving };

struct RecordingProtectionState {
  RecordingProtectionGeneration generation;
  bool ready{};
  bool drained{};
};

struct RecordingSourceState {
  bool desired{};
  bool retry_selected{};
  RecordingSourcePhase phase{};
  std::uint64_t generation{};
  RecordingSourceError error{};
  float peak{};
  RecordingClock::time_point at{};
  std::uint64_t sequence{};
};

// Native callbacks keep this route, not a QWidget or RecordingSession pointer.
// Capture the returned scope before posting the interruption to the GUI.
class RecordingInterruptRoute {
 public:
  [[nodiscard]] RecordingAudioScope interrupt(RecordingClock::time_point at) const;

 private:
  friend class RecordingSession;
  void bind(const std::shared_ptr<RecordingScopeGate>& gate);
  mutable std::mutex mutex_;
  std::weak_ptr<RecordingScopeGate> gate_;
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
  std::optional<OperationId> capability_query;
  bool paused{};
  std::optional<RecordingPauseCommand> pending_pause;
  std::optional<Error> pause_error;
  std::optional<RecordingStop> stop;
  bool stop_cutoff_installed{};
  std::vector<RecordingProtectionState> protection;
  std::optional<RecordingInterruption> interruption;
  std::chrono::nanoseconds elapsed{};
  RecordingClock::time_point elapsed_at_time{};
  std::optional<ResolvedRecording> cast_resolved;
  std::optional<OperationId> cast_capability_query;
  std::optional<Error> cast_capability_error;
  RecordingAudioScope audio_scope{};
  std::array<RecordingSourceState, 2> sources{};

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
  [[nodiscard]] bool busy() const;
  [[nodiscard]] std::shared_ptr<RecordingInterruptRoute> interrupt_route() const { return route_; }
  bool interrupt(RecordingAudioScope scope, RecordingStopReason reason, RecordingClock::time_point at);
  void set_diagnostics(DiagnosticsPort* port) { diagnostics_.attach(port); }
  [[nodiscard]] bool open();
  enum class Edit { replace, resizing, resized };
  void select(std::optional<RecordingSelection> selection, RecordingFormat format,
              Edit edit = Edit::replace);
  void set_format(RecordingFormat);
  void set_preferences(RecordingFormat, CastPreference, CastFrameRate);
  bool set_audio_enabled(RecordingAudioSource, bool enabled, RecordingClock::time_point at);
  [[nodiscard]] bool start(std::string output_directory,
      std::optional<RecordingClock::time_point> first_frame_deadline = {},
      std::optional<OperationId> expected_query = {}, std::shared_ptr<CastSink> cast = {});
  void cast_ready() { if (casting_ && state_.phase == RecordingPhase::recording) cast_ready_ = true; }
  bool set_paused(bool paused, RecordingClock::time_point at);
  // Register the generation before asking the native port to protect its windows.
  bool hold_protection(SessionId attempt, RecordingProtectionGeneration generation);
  bool stop(RecordingStopReason reason, RecordingClock::time_point at);
  void dismiss();
  void finish_before_quit(std::function<void()> ready, RecordingClock::time_point at);

 private:
  struct PendingQuery {
    std::optional<RecordingQuery> query;
    bool dispatched{};
  };
  void cancel_pending_query(RecordingTarget);
  void clear_capabilities(bool movie, bool cast);
  void request_capability(bool movie, bool cast);
  void query_target(RecordingQuery);
  void begin_scope();
  void close_scope(RecordingClock::time_point);
  void scope_released(RecordingAudioScope);
  void source_update(const RecordingSourceUpdate&);
  void source_fact(const RecordingSourceFact&);
  bool command_source(RecordingAudioSource, bool enabled, RecordingClock::time_point at, bool retry);
  void clear_peaks();
  void event(SessionId attempt, RecordingEvent event);
  void dispatch_stop();
  void enter_saving(RecordingClock::time_point at);
  void finish_if_released();
  void apply_pause(const RecordingPauseApplied&);
  void notify() const;
  void complete_quit();

  RecordingPort& port_;
  RecordingDiagnostics diagnostics_;
  StateChanged changed_;
  Finished finished_;
  RecordingSessionState state_;
  std::optional<RecordingSelection> resize_origin_;
  std::uint64_t selection_revision_{};
  bool changing_selection_{};
  RecordingFormat format_;
  CastPreference cast_preference_{CastPreference::smooth};
  CastFrameRate cast_frame_rate_{CastFrameRate::fps_30};
  OperationId query_;
  SessionId last_attempt_;
  std::array<PendingQuery, 2> pending_queries_;
  std::shared_ptr<RecordingInterruptRoute> route_{std::make_shared<RecordingInterruptRoute>()};
  std::shared_ptr<RecordingScopeGate> gate_;
  std::array<std::shared_ptr<const RecordingSourceIdentity>, 2> identities_;
  // The GUI and media queues may report the same event in either order, even
  // after an explicit retry. Keep a bounded history separate from media grants.
  struct SourceOperation {
    std::uint64_t generation;
    OperationId id;
    RecordingClock::time_point started;
    std::optional<SessionId> attempt;
    struct Key {
      std::optional<SessionId> attempt;
      std::uint64_t instance{}, sequence{};
      bool operator==(const Key&) const = default;
    };
    // Activation, first packet and fault for the preview and bound device.
    std::array<Key, 8> seen{};
    std::optional<RecordingClock::time_point> ended{};
  };
  std::array<std::deque<SourceOperation>, 2> source_operations_;
  std::array<std::vector<std::uint64_t>, 2> requested_sources_;
  RecordingAudioScope retiring_scope_{};
  unsigned source_commands_in_flight_{};
  bool source_admitted_{};
  bool close_requested_{};
  bool close_unsupported_{};
  bool starting_retry_{};
  bool discard_selection_{};
  bool dispatching_close_{};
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
  bool casting_{}, cast_ready_{};
  // Callbacks can remain queued after the owner tears down the GUI.
  std::shared_ptr<int> lifetime_{std::make_shared<int>()};
};

}  // namespace hdrshot

#pragma once

#include "core/frame.hpp"
#include "ports/cast.hpp"
#include "ports/export_ports.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <vector>

namespace hdrshot {

using RecordingClock = std::chrono::steady_clock;

enum class RecordingChroma { yuv420, yuv444 };

inline constexpr auto initial_recording_range = RecordingRange::hdr;
inline constexpr auto recording_first_frame_timeout = std::chrono::seconds(6);
inline constexpr auto recording_saving_hint_delay = std::chrono::milliseconds(350);
inline constexpr auto recording_subdirectory = "Recordings";

struct RecordingSelection {
  DisplaySnapshot display;
  DisplayGeneration generation{};
  PixelRect local_pixels;

  friend bool operator==(const RecordingSelection&, const RecordingSelection&) = default;
};

struct RecordingFormat {
  RecordingRange range{initial_recording_range};
  RecordingSdrGamut sdr_gamut{RecordingSdrGamut::bt709};
  RecordingChromaPreference chroma_preference{RecordingChromaPreference::fixed_420};
  RecordingFrameRate frame_rate{RecordingFrameRate::fps_30};
  RecordingQuality quality{RecordingQuality::medium};
  PqDiffuseWhite hdr_reference_white{PqDiffuseWhite::nits_203};

  friend bool operator==(const RecordingFormat&, const RecordingFormat&) = default;
};

enum class RecordingAudioSource { system, microphone };
enum class RecordingAudioStatus { available, permission_required, permission_denied, unavailable };
enum class RecordingTarget { movie, cast };

struct RecordingCastSettings {
  CastPreference preference{CastPreference::smooth};
  CastFrameRate frame_rate{CastFrameRate::fps_30};
  PqDiffuseWhite hdr_reference_white{PqDiffuseWhite::nits_203};
  friend bool operator==(const RecordingCastSettings&, const RecordingCastSettings&) = default;
};

[[nodiscard]] constexpr RecordingFormat cast_format(RecordingRange range, RecordingCastSettings settings) {
  return {range, RecordingSdrGamut::bt709, RecordingChromaPreference::fixed_420,
          settings.frame_rate == CastFrameRate::fps_60 ? RecordingFrameRate::fps_60 : RecordingFrameRate::fps_30,
          RecordingQuality::medium, settings.hdr_reference_white};
}

using RecordingAudioScope = std::uint64_t;

// Shared by the selection, native input queues and the attempt. Never calls the
// GUI or waits for device teardown. A retained gate cannot affect a later scope.
class RecordingScopeGate {
 public:
  explicit RecordingScopeGate(RecordingAudioScope id) : scope(id) {}
  const RecordingAudioScope scope;

  [[nodiscard]] bool open() const noexcept { return !closed_.load() && !interrupted_.load(); }
  [[nodiscard]] bool interrupted() const noexcept { return interrupted_.load(); }
  [[nodiscard]] std::optional<RecordingClock::time_point> cutoff() const {
    std::lock_guard lock(mutex_);
    return cutoff_;
  }
  // Check under the native admission lock as well, immediately before accepting
  // device/permission results or submitting media. Preserve only proven tails
  // before cutoff() on a movie stop.
  void interrupt(RecordingClock::time_point at) {
    interrupted_.store(true);
    close(at);
  }
  void close(RecordingClock::time_point at) {
    std::shared_ptr<CastSink> sink;
    {
      std::lock_guard lock(mutex_);
      if (!cutoff_ || at < *cutoff_) cutoff_ = at;
      closed_.store(true);
      sink = cast_.lock();
      cast_.reset();
    }
    if (sink) sink->close();
  }
  [[nodiscard]] bool bind_cast(const std::shared_ptr<CastSink>& sink) {
    std::lock_guard lock(mutex_);
    if (!open()) return false;
    cast_ = sink;
    return true;
  }

 private:
  std::atomic_bool closed_{}, interrupted_{};
  mutable std::mutex mutex_;
  std::optional<RecordingClock::time_point> cutoff_;
  std::weak_ptr<CastSink> cast_;
};

enum class RecordingSourcePhase { off, waiting_permission, opening, active, failed };
enum class RecordingSourceError { none, unsupported, permission_denied, disconnected, unavailable, interrupted };

// No device identifiers, names, exception strings or sample data cross this
// boundary. A present false is a negative observation, not an unknown value.
enum class RecordingSourceStage {
  command, permission, default_input, device_alive, identity, bind, hardware_format,
  client_format, listener, callback, initialize, start, health, active, first_packet, running, stopped
};
enum class RecordingSourceApi { none, av_capture, core_audio, audio_unit, audio_render };

struct RecordingSourceDetail {
  RecordingSourceStage stage{};
  RecordingSourceApi api{};
  std::optional<std::int32_t> os_status{};
  std::optional<bool> device_match{}, aggregate{}, format_valid{}, authorized{};
  bool exception{};
};

// Immutable observation. Promotion may resend a snapshot with a new attempt
// and sequence, but both the snapshot and media boundary carry the original
// fact (including its preview/attempt ownership and native observation time).
struct RecordingSourceFact {
  RecordingAudioScope scope{};
  RecordingAudioSource source{};
  std::uint64_t generation{};
  std::optional<SessionId> attempt{};
  std::uint64_t instance{}, sequence{};
  RecordingClock::time_point at{};
  RecordingSourceError error{};
  RecordingSourceDetail detail{};
};

// A fresh token per (scope, source, generation). A retry command carries the
// previous token for device comparison only. A null token cannot prove the
// source is safe to retain. Tokens never own live devices or grant permission.
// Invalidate under the native admission lock on failure/disconnect, before
// posting GUI callbacks. An ordinary stop must leave the token intact.
struct RecordingSourceIdentity {
  virtual ~RecordingSourceIdentity() = default;
  void invalidate_retry() const noexcept { state_.store(State::invalid); }
  [[nodiscard]] bool retry_valid() const noexcept { return state_.load() != State::invalid; }

 private:
  friend class RecordingSession;
  enum class State { fresh, bound, invalid };
  // A token returned for another lane or generation cannot become current again.
  [[nodiscard]] bool bind_once() const noexcept {
    auto expected = State::fresh;
    return state_.compare_exchange_strong(expected, State::bound);
  }
  mutable std::atomic<State> state_{State::fresh};
};

struct RecordingSourceCommand {
  RecordingAudioScope scope{};
  RecordingAudioSource source{};
  std::uint64_t generation{};
  std::optional<SessionId> attempt{};
  bool enabled{};
  RecordingClock::time_point at{};
  DisplaySnapshot display{};
  std::shared_ptr<RecordingScopeGate> scope_gate{};
  bool retry{};
  std::shared_ptr<const RecordingSourceIdentity> identity{};
};

struct RecordingSourceUpdate {
  RecordingAudioScope scope{};
  RecordingAudioSource source{};
  std::uint64_t generation{};
  std::optional<SessionId> attempt{};
  std::uint64_t sequence{};  // Starts at 1 for each (scope, source, generation, attempt).
  RecordingSourcePhase phase{};
  RecordingClock::time_point at{};
  float peak{};
  RecordingSourceError error{};
  std::shared_ptr<const RecordingSourceIdentity> identity{};
  std::optional<RecordingSourceFact> fact{};
};

struct RecordingAudioSelection {
  bool system{};
  bool microphone{};

  [[nodiscard]] bool includes(RecordingAudioSource source) const {
    return source == RecordingAudioSource::system ? system : microphone;
  }

  friend bool operator==(const RecordingAudioSelection&, const RecordingAudioSelection&) = default;
};

struct RecordingPortCapabilities {
  RecordingAudioSelection audio;
  bool pause{};
  bool window_protection{};
};

struct RecordingQuery {
  OperationId id;
  RecordingSelection selection;
  RecordingFormat format;
  RecordingAudioSelection audio{};
  RecordingTarget target{RecordingTarget::movie};
  std::optional<RecordingCastSettings> cast_settings{};

  friend bool operator==(const RecordingQuery&, const RecordingQuery&) = default;
};

struct ResolvedRecording {
  RecordingSelection selection;
  RecordingFormat format;
  RecordingChroma chroma{RecordingChroma::yuv420};
  std::optional<Error> fallback;
  RecordingAudioSelection audio{};
  RecordingTarget target{RecordingTarget::movie};
  std::optional<RecordingCastSettings> cast_settings{};
};

struct RecordingRequest {
  SessionId attempt;
  ResolvedRecording resolved;
  std::string output_directory;
  std::optional<RecordingClock::time_point> first_frame_deadline{};
  OperationId capability_query{};
  // Monotonic start of the current detailed logging interval. max disables
  // aggregation. Only the session writes this, no sink crosses to a worker.
  std::shared_ptr<const std::atomic<RecordingClock::duration::rep>> diagnostic_since{};
  std::shared_ptr<CastSink> cast{};
  // At start, bind this exact selection to attempt, promote each current
  // generation and send a new snapshot through its SourceHandler with attempt.
  // Discard all pre-start PCM, clocks and levels. No request means no device.
  RecordingAudioScope audio_scope{};
  std::array<std::uint64_t, 2> source_generation{};
  std::shared_ptr<RecordingScopeGate> scope_gate{};
};

enum class RecordingStopReason { user, startup_timeout, display_changed, interrupted, quit };

using RecordingProtectionGeneration = std::uint64_t;

struct RecordingPauseBoundary {
  std::uint64_t sequence{};
  RecordingClock::time_point at;
  std::chrono::nanoseconds elapsed{};
};

struct RecordingStop {
  SessionId attempt;
  RecordingStopReason reason;
  RecordingClock::time_point at;
  // Version zero is reserved for the provisional first-frame timeout.
  std::uint64_t version{};
  std::vector<RecordingProtectionGeneration> protection_generations{};
  // Present when the last pause/resume action seen by the GUI was a pause.
  // Even a resume already applied by the native port must be excluded from this prefix.
  // The original stop time still applies if it is earlier than this boundary.
  std::optional<RecordingPauseBoundary> confirmed_pause{};
};

struct RecordingPauseCommand {
  SessionId attempt;
  std::uint64_t sequence{};
  bool paused{};
  RecordingClock::time_point at;
};

struct RecordingPauseApplied {
  std::uint64_t sequence{};
  bool paused{};
  RecordingClock::time_point at;
  std::chrono::nanoseconds elapsed{};
  // On resume, at identifies the current frame accepted after the request.
  // Reports the generation that protected that frame when known. The
  // confirmed media boundary is valid even when exclusion is unavailable.
  std::optional<RecordingProtectionGeneration> protection_generation{};
};

struct RecordingPauseRejected {
  std::uint64_t sequence{};
  Error error;
};

// Facts travel on the same serial channel as completion. Neither source
// faults nor gaps are terminal events. Never pass native error text here.
struct RecordingDiagnostic {
  enum class Kind { fault, recovered, gap, cleanup, summary, fatal, backend_finish, effective_cutoff };
  Kind kind{};
  std::optional<RecordingAudioSource> source{};
  std::string reason{};
  RecordingClock::time_point at{RecordingClock::now()};
  std::optional<std::int64_t> observed{}, expected{}, limit{}, native_code{};
  std::optional<std::uint64_t> first_frame{}, end_frame{}, count{};
  std::optional<RecordingClock::time_point> cutoff{};
  std::optional<ErrorCode> error_code{};
  // Optional native observations. The sink admits only known API, phase and
  // reason codes. HRESULTs retain their original 32-bit pattern.
  std::string phase{}, api{};
  std::optional<std::uint32_t> hresult{};
  std::optional<std::source_location> origin{};
  std::optional<std::uint64_t> generation{}, flags{}, prev_position{}, position{},
      prev_frames{}, frames{}, rate_hz{}, capture_capacity_frames{}, render_capacity_frames{},
      queued_packets{}, max_packets{}, queued_frames{}, max_frames{};
  std::optional<std::int64_t> qpc_delta_ns{}, poll_target_ns{}, poll_interval_ns{};
  std::optional<RecordingStop> stop{};
  std::optional<std::chrono::nanoseconds> duration{};
  // Source command number. Distinct from a native capture/clock generation.
  std::optional<std::uint64_t> source_generation{};
  std::optional<RecordingSourceFact> source_fact{};
};

struct RecordingProtectionReady {
  RecordingProtectionGeneration generation;
};

struct RecordingStopCutoffInstalled {
  std::uint64_t version{};
};

struct RecordingProtectionDrained {
  RecordingProtectionGeneration generation;
};

struct RecordingInterruption {
  std::optional<RecordingAudioSource> source;
  Error error;
};

struct RecordingFirstFrame {
  ResolvedRecording resolved;
  std::chrono::nanoseconds source_pts;
  RecordingClock::time_point accepted_at;
  // The source timestamp mapped onto RecordingClock, for UI interpolation.
  std::optional<RecordingClock::time_point> timeline_at{};
};

struct RecordingReceipt {
  ResolvedRecording resolved;
  std::chrono::nanoseconds duration;
  std::string exact_path;
  std::optional<RecordingInterruption> interruption{};
  // From the verified final file, independent of opening intent or last toggle.
  RecordingAudioSelection used_audio{};
};

struct RecordingFailure {
  Error error;
  std::optional<std::string> recovery_path;
  std::optional<std::chrono::nanoseconds> verified_duration{};
};

struct RecordingCancelled {};
struct RecordingReleased {};
struct RecordingInterrupted {
  std::optional<RecordingInterruption> interruption{};
  // Supply the actual boundary so the session can send its versioned cutoff.
  std::optional<RecordingClock::time_point> at{};
  RecordingClock::time_point observed_at{RecordingClock::now()};
};

using RecordingEvent = std::variant<RecordingFirstFrame, RecordingReceipt, RecordingFailure,
                                    RecordingCancelled, RecordingReleased, RecordingInterrupted,
                                    RecordingPauseApplied, RecordingPauseRejected,
                                    RecordingProtectionReady, RecordingStopCutoffInstalled,
                                    RecordingProtectionDrained, RecordingDiagnostic>;

// Commands are called on the GUI thread. Completions must be posted back to that thread.
// Each start must produce exactly one receipt, failure, or cancellation and one release.
// stop_or_cancel may be called more than once, including with an earlier boundary.
// A startup timeout cannot stop a recording whose first frame was accepted before the deadline.
// On a normal stop, publish the matching cutoff version once new image input is closed.
// A replacement with an earlier cutoff must leave that input closed. For every held
// protection generation, deliver drain on the serial GUI channel and wait for its handler to
// return before release. Release means that all remaining native resources have been freed.
class RecordingPort {
 public:
  using ResolveCompletion = std::function<void(OperationId, Result<ResolvedRecording, Error>)>;
  using EventHandler = std::function<void(SessionId, RecordingEvent)>;
  using SourceHandler = std::function<void(RecordingSourceUpdate)>;
  using SourceReleased = std::function<void()>;

  virtual ~RecordingPort() = default;
  virtual void resolve(RecordingQuery query, ResolveCompletion complete) = 0;
  // Invalidate only this subscriber. A shared OS request can still finish.
  virtual void cancel_resolve(OperationId) {}
  virtual void start(RecordingRequest request, EventHandler events) = 0;
  virtual void stop_or_cancel(RecordingStop stop) = 0;

  // Optional read-only observation of default-device changes during selection.
  // No capture, permission request, GUI callback or wait for a device here.
  // Release the observer in close_audio_scope even if no source was requested.
  virtual void prepare_audio_scope(const std::shared_ptr<RecordingScopeGate>&) {}

  // All callbacks, including release, run on the serial GUI channel. A true
  // return admits a command, not a device. Disable synchronously seals ingress
  // and revokes cast output even on failure. During promotion keep the handler
  // but tag NEW snapshots with the bound attempt. Never relabel queued events.
  [[nodiscard]] virtual bool set_audio_source(RecordingSourceCommand, SourceHandler) { return false; }
  // Idempotent per scope. Seal synchronously, then release once per call after
  // actual device retirement. Never wait for an invalidated permission prompt.
  // Silent ports own no devices. A port accepting source commands MUST override
  // this method and return true, otherwise the session stays busy (fail closed).
  [[nodiscard]] virtual bool close_audio_scope(RecordingAudioScope, SourceReleased) { return false; }

  [[nodiscard]] virtual RecordingPortCapabilities capabilities() const { return {}; }
  // An accepted command must produce a matching event unless stopping has begun.
  virtual bool set_paused(RecordingPauseCommand) { return false; }
};

}  // namespace hdrshot

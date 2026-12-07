#pragma once

#include "core/frame.hpp"
#include "ports/export_ports.hpp"

#include <chrono>
#include <vector>

namespace hdrshot {

using RecordingClock = std::chrono::steady_clock;

enum class RecordingRange { sdr, hdr };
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

  friend bool operator==(const RecordingFormat&, const RecordingFormat&) = default;
};

enum class RecordingAudioSource { system, microphone };
enum class RecordingAudioStatus { available, permission_required, permission_denied, unavailable };

struct RecordingAudioSelection {
  bool system{};
  bool microphone{};

  [[nodiscard]] bool includes(RecordingAudioSource source) const {
    return source == RecordingAudioSource::system ? system : microphone;
  }

  friend bool operator==(const RecordingAudioSelection&, const RecordingAudioSelection&) = default;
};

struct RecordingAudioPermission {
  RecordingAudioSource source;
  RecordingAudioStatus status;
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

  friend bool operator==(const RecordingQuery&, const RecordingQuery&) = default;
};

struct ResolvedRecording {
  RecordingSelection selection;
  RecordingFormat format;
  RecordingChroma chroma{RecordingChroma::yuv420};
  std::optional<Error> fallback;
  RecordingAudioSelection audio{};
};

struct RecordingRequest {
  SessionId attempt;
  ResolvedRecording resolved;
  std::string output_directory;
  std::optional<RecordingClock::time_point> first_frame_deadline{};
  OperationId capability_query{};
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

struct RecordingAudioLevel {
  RecordingAudioSource source;
  RecordingAudioStatus status;
  float peak{};
  RecordingClock::time_point at;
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
};

struct RecordingFailure {
  Error error;
  std::optional<std::string> recovery_path;
};

struct RecordingCancelled {};
struct RecordingReleased {};
struct RecordingInterrupted {
  std::optional<RecordingInterruption> interruption{};
  // Supply the actual boundary so the session can send its versioned cutoff.
  std::optional<RecordingClock::time_point> at{};
};

using RecordingEvent = std::variant<RecordingFirstFrame, RecordingReceipt, RecordingFailure,
                                    RecordingCancelled, RecordingReleased, RecordingInterrupted,
                                    RecordingPauseApplied, RecordingPauseRejected, RecordingAudioLevel,
                                    RecordingProtectionReady, RecordingStopCutoffInstalled,
                                    RecordingProtectionDrained>;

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
  using PermissionCompletion = std::function<void(RecordingAudioPermission)>;

  virtual ~RecordingPort() = default;
  virtual void resolve(RecordingQuery query, ResolveCompletion complete) = 0;
  virtual void start(RecordingRequest request, EventHandler events) = 0;
  virtual void stop_or_cancel(RecordingStop stop) = 0;

  // Legacy ports continue to support silent recording. Optional operations return false
  // when unsupported. A true return guarantees delivery of a matching completion or event,
  // unless the recording has already begun stopping (for a pause command).
  [[nodiscard]] virtual RecordingPortCapabilities capabilities() const { return {}; }
  virtual bool request_audio_permission(RecordingAudioSource, PermissionCompletion) { return false; }
  virtual bool set_paused(RecordingPauseCommand) { return false; }
};

}  // namespace hdrshot

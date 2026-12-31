#pragma once

#include "core/ids.hpp"
#include "ports/recording_port.hpp"

#include <cstdint>
#include <functional>

class QWidget;

namespace hdrshot {

enum class RecordingWindowRole { selection, border, timer, stop, toolbar, pause, audio, grip, count };

// A cast window is independent of the fixed recording protection set. The UI
// issues a new nonzero generation for each registration, even on a reused widget.
enum class CastWindowRole { bar, invite, list };
struct CastWindowRegistration {
  RecordingAudioScope scope{};
  SessionId attempt{};
  DisplayId display{};
  CastWindowRole role{};
  QWidget* widget{};
  std::uintptr_t native_id{};  // internalWinId() when this ticket was issued
  std::uint64_t generation{};
  bool operator==(const CastWindowRegistration&) const = default;
};

inline constexpr auto recording_border_lost_property = "recordingBorderLost";
// First painted row as a fraction of the border surface's full display height.
inline constexpr auto recording_border_painted_top_property = "recordingBorderPaintedTop";

// GUI-thread interface. A null widget withdraws the current window for that role.
class QtRecordingWindowPort {
 public:
  virtual ~QtRecordingWindowPort() = default;
  virtual void set_window(RecordingWindowRole, QWidget*, DisplayId = {}) = 0;
  virtual void begin_selection_handoff(QWidget&) = 0;
  virtual void end_selection_handoff(QWidget&) = 0;
  [[nodiscard]] virtual bool can_exclude_border() const = 0;
  // The widgets for this attempt have fixed flags and their initial native geometry.
  // A protecting adapter binds them before the media port starts. Keep their identities
  // registered until the media port delivers RecordingProtectionDrained.
  [[nodiscard]] virtual std::optional<RecordingProtectionGeneration> prepare_attempt(
      SessionId, DisplayId) { return std::nullopt; }
  virtual void drain_attempt(SessionId, RecordingProtectionGeneration) {}
  // Only the exclusion of cast controls may degrade. The capture scope,
  // session monitoring and a usable Stop control remain mandatory.
  [[nodiscard]] virtual bool cast_exclusion_best_effort() const { return false; }
  // Verify the attempt, display and actual native identity. The initial
  // registration precedes show. Best-effort adapters accept visible retries,
  // own exclusion retries while registered, and retire the exact ticket before
  // reporting a lost binding on the GUI thread. Never retire a replacement.
  [[nodiscard]] virtual bool register_cast_window(const CastWindowRegistration&,
                                                  std::function<void()> /* lost */) { return false; }
  virtual void unregister_cast_window(const CastWindowRegistration&) {}
  [[nodiscard]] virtual bool reduced_motion() const { return false; }
};

}  // namespace hdrshot

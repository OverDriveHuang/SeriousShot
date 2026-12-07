#pragma once

#include "core/ids.hpp"
#include "ports/recording_port.hpp"

class QWidget;

namespace hdrshot {

enum class RecordingWindowRole { selection, border, timer, stop, toolbar, pause, count };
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
  [[nodiscard]] virtual bool reduced_motion() const { return false; }
};

}  // namespace hdrshot

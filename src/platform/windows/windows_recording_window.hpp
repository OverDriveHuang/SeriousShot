#pragma once

#include "ui/qt/qt_recording_window_port.hpp"

#include <functional>
#include <memory>

namespace hdrshot {

// All methods run on the GUI thread. The media port samples the prepared
// generation synchronously, then delivers Ready and Drained through its event channel.
class WindowsRecordingWindows final : public QtRecordingWindowPort {
 public:
  using SetExclusion = std::function<bool(QWidget&, bool)>;
  WindowsRecordingWindows();
  explicit WindowsRecordingWindows(SetExclusion set_exclusion);
  ~WindowsRecordingWindows() override;

  void set_window(RecordingWindowRole role, QWidget* widget, DisplayId display = {}) override;
  void begin_selection_handoff(QWidget& widget) override;
  void end_selection_handoff(QWidget& widget) override;
  [[nodiscard]] bool can_exclude_border() const override;
  [[nodiscard]] bool reduced_motion() const override;
  [[nodiscard]] std::optional<RecordingProtectionGeneration> prepare_attempt(SessionId, DisplayId) override;
  void drain_attempt(SessionId, RecordingProtectionGeneration) override;
  [[nodiscard]] std::optional<RecordingProtectionGeneration> generation(SessionId) const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

class WindowsRecordingSystemEvents {
 public:
  explicit WindowsRecordingSystemEvents(std::function<void(RecordingClock::time_point)> interrupted,
                                        std::function<void(RecordingClock::time_point)> displays_changed);
  ~WindowsRecordingSystemEvents();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

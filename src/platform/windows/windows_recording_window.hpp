#pragma once

#include "ui/qt/qt_recording_window_port.hpp"

#include <functional>
#include <memory>

namespace hdrshot {

// All methods run on the GUI thread. The media port samples the prepared
// generation synchronously, then delivers Ready and Drained through its event channel.
class WindowsRecordingWindows final : public QtRecordingWindowPort {
 public:
  // Return the result of the write. Readback is a separate GUI operation.
  using SetExclusion = std::function<bool(QWidget&, bool)>;
  using FollowDesktop = std::function<void(QWidget&)>;
  WindowsRecordingWindows();
  explicit WindowsRecordingWindows(SetExclusion set_exclusion, FollowDesktop follow = {});
  ~WindowsRecordingWindows() override;

  void set_window(RecordingWindowRole role, QWidget* widget, DisplayId display = {}) override;
  void begin_selection_handoff(QWidget& widget) override;
  void end_selection_handoff(QWidget& widget) override;
  [[nodiscard]] bool can_exclude_border() const override;
  [[nodiscard]] bool reduced_motion() const override;
  [[nodiscard]] std::optional<RecordingProtectionGeneration> prepare_attempt(SessionId, DisplayId) override;
  void drain_attempt(SessionId, RecordingProtectionGeneration) override;
  [[nodiscard]] bool cast_exclusion_best_effort() const override { return true; }
  [[nodiscard]] bool register_cast_window(const CastWindowRegistration&, std::function<void()> lost) override;
  void unregister_cast_window(const CastWindowRegistration&) override;
  [[nodiscard]] std::optional<RecordingProtectionGeneration> generation(SessionId) const;
  // Session monitoring remains mandatory. Window affinity is retried by
  // the GUI and cannot close this generation's media gate.
  [[nodiscard]] bool begin_cast_protection(SessionId, std::function<void()> lost,
                                           RecordingAudioScope scope = {}) const;
  [[nodiscard]] std::function<bool()> cast_probe(SessionId) const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

class WindowsRecordingSystemEvents {
 public:
  explicit WindowsRecordingSystemEvents(std::function<void(RecordingClock::time_point)> interrupted,
                                        std::function<void(RecordingClock::time_point)> displays_changed);
  ~WindowsRecordingSystemEvents();
  // Called on the same GUI thread that owns the session notification window.
  [[nodiscard]] static bool can_preview(const DisplaySnapshot&);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

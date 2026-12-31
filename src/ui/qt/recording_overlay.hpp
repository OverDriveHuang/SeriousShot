#pragma once

#include "application/recording_session.hpp"
#include "platform/hotkey_clock.hpp"
#include "ports/window_catalog_port.hpp"
#include "ui/qt/save_success_feedback.hpp"

#include <QPointer>

#include <span>

class QFrame;
class QToolButton;

namespace hdrshot {

class CastHost;
class RecordingAudioButtons;
struct RecordingAudioAction;
class ToolbarComboBox;
class QtWindowActivationPort;
class QtRecordingWindowPort;
enum class RecordingWindowRole;

struct RecordingScreen {
  QPointer<QScreen> screen;
  DisplaySnapshot display;
  DisplayGeneration generation{};
  PixelSize native_mode_size_px{};
  // Window-catalog coordinates may be measured independently of Qt placement.
  std::optional<LogicalRect> catalog_frame_points{};

  [[nodiscard]] static DisplayDynamicRange range_from_current_edr(double edr);
};

struct RecordingWindowSelectionContext {
  SessionId session;
  WindowCatalogPort* catalog{};
  std::function<void()> before_query{};
  std::function<std::vector<RecordingScreen>()> current_screens{};
};

[[nodiscard]] RecordingClock::time_point recording_input_time(quint64 platform_milliseconds);
[[nodiscard]] QString recording_shortcut_failure_message();
[[nodiscard]] QString recording_failure_message(const RecordingFailure&);

struct RecordingHotkeyClockSample {
  HotkeyClock::time_point uptime;
  RecordingClock::time_point timeline;

  static RecordingHotkeyClockSample now() {
    return {HotkeyClock::now(), RecordingClock::now()};
  }
};

class RecordingOverlay {
 public:
  RecordingOverlay(RecordingPort&, SaveSuccessFeedback&,
                   std::function<void(const RecordingFailure&)> report,
                   QtWindowActivationPort* activation = nullptr,
                   std::function<RecordingHotkeyClockSample()> hotkey_clock =
                       RecordingHotkeyClockSample::now,
                   QtRecordingWindowPort* windows = nullptr);
  ~RecordingOverlay();

  void open(std::vector<RecordingScreen>, const SettingsSnapshot&, RecordingWindowSelectionContext = {});
  void apply_settings(const SettingsSnapshot&);
  void set_range_confirmed_handler(std::function<void(RecordingRange)> handler);
  void toggle(RecordingClock::time_point at);
  // Native entry points defer UI changes until input/menu dispatch unwinds.
  [[nodiscard]] std::function<void()> prepare_panel_request(
      std::function<void()> open, std::function<void()> resume_settings);
  [[nodiscard]] std::function<void()> prepare_hotkey(RecordingClock::time_point at,
      std::function<void()> open, std::function<void()> resume_settings);
  [[nodiscard]] std::function<void()> prepare_hotkey(HotkeyClock::time_point pressed,
      std::function<void()> open, std::function<void()> resume_settings);
  [[nodiscard]] std::shared_ptr<RecordingInterruptRoute> interrupt_route() const {
    return session_.interrupt_route();
  }
  void interrupt(RecordingAudioScope, RecordingClock::time_point at,
      RecordingStopReason reason = RecordingStopReason::display_changed);
  void interrupt(RecordingClock::time_point at,
      RecordingStopReason reason = RecordingStopReason::display_changed);
  void update_displays(std::span<const RecordingScreen>, RecordingClock::time_point at);
  void set_settings_active(bool active);
  void border_lost(RecordingClock::time_point at);
  void quit(RecordingClock::time_point at, std::function<void()> ready);

  [[nodiscard]] bool selecting() const;
  [[nodiscard]] bool recording() const;
  [[nodiscard]] bool busy(std::optional<HotkeyClock::time_point> pressed = {}) const;
  void set_diagnostics(const std::shared_ptr<DiagnosticsPort>& port) {
    session_.set_diagnostics(port.get());
    cast_diagnostics_ = port;
  }

 private:
  class Surface;
  class Border;
  class Hud;
  struct CatalogDispatch;
  struct HeldProtection {
    SessionId attempt;
    RecordingProtectionGeneration generation;
  };
  void drag(Surface&, QPoint anchor, QPoint current, bool completed, bool begin = false);
  [[nodiscard]] bool choosing_initial_area() const;
  void refresh_catalog();
  void cancel_catalog();
  void clear_initial_selection();
  void catalog_topology_changed();
  void accept_catalog(SessionId, OperationId, DisplayGeneration, Result<WindowSnapshot, Error>);
  void install_pending_catalog();
  void set_selection(Surface&, PixelRect, bool completed);
  void apply_target_range(DisplayDynamicRange);
  [[nodiscard]] bool refresh_selected_screen();
  void reconcile_target_range();
  [[nodiscard]] bool mode_available(int row) const;
  void update(const RecordingSessionState&);
  void update_selection_feedback(const RecordingSessionState&);
  void finish(const RecordingEvent&);
  bool place_toolbar();
  QRect place_panel(QWidget&, QFrame&, QLabel&, bool active_hud);
  void move_hud(QPoint position);
  void place_hud_actions(QPoint hud_origin, bool prepare_windows = true);
  void hide_hud();
  [[nodiscard]] bool border_protection_ready(const RecordingSessionState&) const;
  void prepare_protection(const RecordingSessionState&);
  void release_protection();
  void clear_window_registration();
  void update_toolbar_menu(ToolbarComboBox&, QWidget*);
  void dismiss_toolbar_menu();
  void place_toolbar_host();
  bool route_toolbar_input(QObject*, QEvent*);
  void update_recording_hud(const RecordingSessionState&);
  void update_timer();
  void move_border(const QRect& geometry);
  void update_surfaces(bool selecting, bool starting, bool recording);
  void activate(QWidget& window);
  void focus_selection();
  [[nodiscard]] bool selection_suspended() const;
  [[nodiscard]] bool can_start(bool share = false) const;
  void request_audio(const RecordingAudioAction&);
  void wait_for_cast_drain(std::function<void()>);
  void retire_cast();
  void start_recording(OperationId, bool share = false);
  void update_selection_suspension();
  [[nodiscard]] std::function<void()> prepare_hotkey(RecordingClock::time_point at,
      std::function<void()> open, std::function<void()> resume_settings,
      std::optional<HotkeyClock::time_point> pressed);

  SaveSuccessFeedback& feedback_;
  QtWindowActivationPort* activation_;
  QtRecordingWindowPort* windows_;
  std::function<void(const RecordingFailure&)> report_;
  RecordingSession session_;
  std::weak_ptr<DiagnosticsPort> cast_diagnostics_;
  std::function<RecordingHotkeyClockSample()> hotkey_clock_;
  std::vector<std::unique_ptr<Surface>> surfaces_;
  const std::shared_ptr<CatalogDispatch> catalog_dispatch_;
  RecordingWindowSelectionContext selection_context_{};
  OperationId next_catalog_operation_{};
  std::optional<OperationId> catalog_operation_;
  DisplayGeneration catalog_generation_{};
  QTimer catalog_refresh_;
  bool catalog_busy_retried_{};
  WindowSnapshotRef pending_catalog_;
  Surface* initial_owner_{};
  bool selection_confirmed_{};
  Surface* selected_{};
  std::unique_ptr<Border> border_;
  std::unique_ptr<Hud> hud_;
  QWidget* toolbar_{};
  QFrame* toolbar_panel_{};
  QRect toolbar_panel_frame_;
  QRect toolbar_available_;
  QPoint menu_anchor_;
  ToolbarComboBox* open_combo_{};
  QWidget* toolbar_menu_{};
  QTimer menu_deactivation_;
  ToolbarComboBox* mode_{};
  RecordingAudioButtons* audio_{};
  QLabel* summary_{};
  QLabel* waiting_{};
  QLabel* notice_{};
  std::unique_ptr<CastHost> cast_, retiring_cast_;
  QToolButton* share_{};
  QFrame* share_separator_{};
  QFrame* record_separator_{};
  QToolButton* action_{};
  QToolButton* close_{};
  QFrame* close_separator_{};
  RecordingPhase shortcut_phase_{RecordingPhase::idle};
  HotkeyClock::time_point shortcut_phase_entered_at_{};
  RecordingHotkeyClockSample shortcut_attempt_started_at_{};
  std::uint64_t shortcut_revision_{};
  std::array<std::uint64_t, 2> shortcut_sources_{}, audio_sequences_{};
  RecordingAudioSelection shortcut_intent_{};
  std::optional<DisplayId> shortcut_target_;
  DisplayDynamicRange shortcut_display_range_{DisplayDynamicRange::unknown};
  RecordingRange shortcut_range_{initial_recording_range};
  std::optional<SessionId> protection_attempt_;
  std::optional<HeldProtection> held_protection_;
  bool was_starting_{};
  bool overlay_has_focus_{};
  bool settings_active_{};
  bool starting_with_full_chroma_{};
  bool hud_dark_{};
  bool cast_ready_{}, quitting_{};
  QString cast_failure_;
  QTimer timer_;
  QTimer startup_;
  RecordingClock::time_point startup_deadline_;
  // Display only. Starting a recording always requires the current resolved query.
  std::optional<RecordingSelection> summary_selection_;
  RecordingFormat summary_format_;
  bool summary_fallback_{};
  QString retry_notice_;
  QTimer save_indicator_;
  SaveFeedbackAnchor feedback_anchor_;
  std::optional<QPoint> toolbar_anchor_;
  std::string save_folder_;
  RecordingFormat format_;
  std::optional<RecordingRange> preferred_range_;
  std::function<void(RecordingRange)> range_confirmed_;
};

}  // namespace hdrshot

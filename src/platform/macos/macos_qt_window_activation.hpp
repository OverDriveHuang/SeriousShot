#pragma once
#include "ui/qt/qt_window_activation_port.hpp"
#include "platform/macos/macos_qt_nonactivating_window.hpp"
#include "ui/qt/qt_recording_window_port.hpp"
#include "ports/recording_port.hpp"

#include <QElapsedTimer>
#include <QPointer>
#include <QTimer>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
namespace hdrshot {
class MacQtWindowActivation final : public QtWindowActivationPort {
 public:
  void activate(QWidget& window) override;
};

class MacQtSettingsWindowActivation final : public QtWindowActivationPort {
 public:
  MacQtSettingsWindowActivation();
  ~MacQtSettingsWindowActivation() override;
  void activate(QWidget& window) override;
  [[nodiscard]] std::function<void()> suspend_for_menu();
  void detach();

 private:
  std::unique_ptr<MacQtNonactivatingWindow> panel_;
};

class MacQtRecordingWindowActivation final : public QtWindowActivationPort {
 public:
  MacQtRecordingWindowActivation();
  ~MacQtRecordingWindowActivation() override;
  void set_settings_window(QWidget* window) { settings_ = window; }
  [[nodiscard]] int desktop_focus() const;
  void remember_desktop_focus(std::optional<int> menu_focus);
  void release_overlay_input(bool explicit_stop = false) override;
  void remember_other_application(int pid);
  void cancel_pending_mouse_stop_focus() { mouse_stop_focus_.stop(); }
  void prepare_overlay(QWidget& window) override;
  void prepare_recording_toolbar(QWidget& window) override;
  void prepare_cast_window(QWidget& window) override;
  void watch_outside_menu_clicks(std::function<void()> dismiss) override;
  void prepare_recording_stop(QWidget& window) override;
  void set_overlay_geometry(QWidget& window, const QRect& geometry) override;
  void set_recording_border_geometry(QWidget& border, const QRect& geometry) override;
  void activate(QWidget& window) override;

 private:
  [[nodiscard]] bool owns_native_key_window() const;
  void yield_to_previous_application();
  enum class MouseHitTest { window_flags, visible_pixels };
  void prepare_window(QWidget& window, bool use_panel, MouseHitTest hit_test = MouseHitTest::window_flags,
                      MacQtNonactivatingWindow::Role role = MacQtNonactivatingWindow::Role::overlay);

  struct Panel {
    QPointer<QWidget> widget;
    std::unique_ptr<MacQtNonactivatingWindow> window;
  };
  [[nodiscard]] Panel* find_panel(QWidget& widget);

  QPointer<QWidget> settings_;
  std::function<void()> remove_outside_click_monitor_;
  std::vector<Panel> panels_;
  int previous_foreground_pid_{};
  QTimer mouse_stop_focus_;
  QElapsedTimer mouse_stop_wait_;
};
class MacRecordingWindowExclusions;

class MacQtRecordingWindows final : public QtRecordingWindowPort {
 public:
  MacQtRecordingWindows(MacRecordingWindowExclusions&,
                        std::function<void(RecordingClock::time_point)> border_lost);
  ~MacQtRecordingWindows() override;
  void set_window(RecordingWindowRole, QWidget*, DisplayId) override;
  void begin_selection_handoff(QWidget&) override;
  void end_selection_handoff(QWidget&) override;
  std::optional<RecordingProtectionGeneration> prepare_attempt(SessionId, DisplayId) override;
  void drain_attempt(SessionId, RecordingProtectionGeneration) override;
  bool register_cast_window(const CastWindowRegistration&, std::function<void()> lost) override;
  void unregister_cast_window(const CastWindowRegistration&) override;
  bool reduced_motion() const override;
  bool can_exclude_border() const override { return true; }

 private:
  // The native cast library is also linked by clients without the overlay.
  // Only a live tracker on this GUI thread can vouch for a registered panel.
  friend bool protect_cast_window(QWidget*);
  using CastCheck = std::function<bool(QWidget*)>;
  inline static thread_local std::weak_ptr<CastCheck> cast_check_;
  class Tracker;
  std::unique_ptr<Tracker> tracker_;
};

}  // namespace hdrshot

#pragma once
#include "core/error.hpp"
#include <QWidget>
#include <functional>
#include <optional>
namespace hdrshot {
// Only native surface/window actions. Shared host owns editor and session flow.
class QtOverlayWindowPort {
 public:
  virtual ~QtOverlayWindowPort() = default;
  virtual void prepare(QWidget& host) = 0;
  [[nodiscard]] virtual std::optional<Error> preparation_error() const { return {}; }
  virtual void configure(QWidget& host, bool order_front) = 0;
  virtual void show_for_input(QWidget& host) {
    host.show();
    configure(host, true);
    host.raise();
    host.activateWindow();
    host.setFocus();
  }
  virtual void resize(QWidget& host) = 0;
  virtual void set_system_dialog_active(QWidget& host, bool active, bool restore_focus) = 0;
  [[nodiscard]] virtual bool observes_native_input_loss() const { return false; }
  // Optional native edge notifications for input loss.
  // Called on the UI thread only. Internal control/overlay focus transfers are
  // not interruptions. Clearing the callback disconnects the client.
  virtual void set_input_interrupted(std::function<void()> callback) { (void)callback; }
  // Ask before native mouse activation, which precedes Qt's pointer filters.
  virtual void set_text_focus_guard(std::function<bool()> /*guard*/) {}
  virtual void refresh_canvas_cursor(QWidget&) {}
  virtual void restore_input_focus(QWidget& host) { host.activateWindow(); host.setFocus(); }
  // Multiple displays may share one text-input session. Finish it before
  // hiding the first overlay, even if the analyzer has yet to show its window.
  virtual void prepare_text_input(QWidget&) {}
  virtual void finish_text_input(bool /*handoff_to_analyzer*/) {}
  [[nodiscard]] virtual void* native_surface() const = 0;
  [[nodiscard]] virtual void* magnifier_surface() const { return nullptr; }
  virtual void move_magnifier(QWidget&, const QRect&) {}
  virtual void show_magnifier() {}
  virtual void hide_magnifier() {}
};
} // namespace hdrshot

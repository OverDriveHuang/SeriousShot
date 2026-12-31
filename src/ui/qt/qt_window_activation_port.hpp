#pragma once
#include <QWidget>
#include <functional>
namespace hdrshot {
// UI adapter boundary: business/View code never calls a native window API.
class QtWindowActivationPort {
 public:
  virtual ~QtWindowActivationPort() = default;
  virtual void prepare_overlay(QWidget&) {}
  virtual void prepare_recording_toolbar(QWidget& window) { prepare_overlay(window); }
  // Nonactivating, keyboard-capable controls. Preserve native per-pixel hit
  // testing in the transparent space between the two audio buttons.
  virtual void prepare_recording_audio(QWidget& window) { prepare_recording_toolbar(window); }
  virtual void prepare_cast_window(QWidget& window) { prepare_recording_toolbar(window); }
  // Qt delivers in-process presses. A nonactivating toolbar can also remain open
  // while the user clicks another application. Clear the callback on dismissal.
  virtual void watch_outside_menu_clicks(std::function<void()>) {}
  virtual void prepare_recording_stop(QWidget& window) { prepare_overlay(window); }
  virtual void set_overlay_geometry(QWidget& window, const QRect& geometry) { window.setGeometry(geometry); }
  virtual void set_recording_border_geometry(QWidget& border, const QRect& geometry) {
    border.setGeometry(geometry);
  }
  virtual void release_overlay_input(bool = false) {}
  virtual void activate(QWidget& window) = 0;
};
class QtDefaultWindowActivation final : public QtWindowActivationPort {
 public:
  void activate(QWidget& window) override {
    window.showNormal();
    window.raise();
    window.activateWindow();
  }
};
}  // namespace hdrshot

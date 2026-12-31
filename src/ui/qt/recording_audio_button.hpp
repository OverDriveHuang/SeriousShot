#pragma once

#include "application/recording_session.hpp"
#include "ui/qt/toolbar_style.hpp"

#include <QTimer>
#include <QToolButton>

#include <array>
#include <functional>

namespace hdrshot {

// Both the MP4 and cast controls submit intent through the same scope-bound
// session. A queued click cannot reinterpret a closed source as a retry.
struct RecordingAudioAction {
  RecordingAudioScope scope{};
  RecordingPhase phase{};
  RecordingAudioSource source{};
  std::uint64_t generation{};
  bool enable{};
  bool operator==(const RecordingAudioAction&) const = default;
};

class RecordingAudioButton final : public QToolButton {
 public:
  RecordingAudioButton(RecordingAudioSource, QWidget*);
  void display(const RecordingSessionState&, bool dark);
  QString hint() const;
  std::function<void(RecordingAudioAction)> requested;
  std::function<void()> hint_changed;

 private:
  void nextCheckState() override {}  // Only the session can confirm an opened device.
  void paintEvent(QPaintEvent*) override;
  bool event(QEvent*) override;
  void describe();

  RecordingAudioAction action_{}, pressed_action_{};
  RecordingSourcePhase phase_{};
  RecordingSourceError error_{};
  bool retained_{}, paused_{}, dark_{};
  std::uint64_t sequence_{};
  int level_{};
  QTimer silence_;
};

class RecordingAudioButtons final : public QWidget {
 public:
  static constexpr int side = toolbar_style::button_size;
  static constexpr int span = 2 * side + toolbar_style::spacing;
  explicit RecordingAudioButtons(QWidget* parent, Qt::WindowFlags flags = {});
  void display(const RecordingSessionState&, bool dark);
  QString hint() const;
  std::function<void(RecordingAudioAction)> requested;
  std::function<void()> hint_changed;

 private:
  void paintEvent(QPaintEvent*) override;
  std::array<RecordingAudioButton*, 2> buttons_;
  bool dark_{};
};

// Keep the shared toolbar metrics and states, with neutral grays for the
// recording and sharing controls and the matching independent HUD backing.
inline QString recording_toolbar_style(bool dark) {
  return toolbar_style::sheet(dark) + QStringLiteral(
      "QFrame#editorToolbar {background:%1; border-color:%2;}"
      "QFrame[toolbarSeparator=\"true\"] {background:%2;}"
      "QLabel { color:%3; background:transparent; }"
      "QToolButton:focus, QComboBox:focus {border:2px solid %4;}"
      "QToolButton {color:%3;}"
      "QToolButton:hover {background:%5;}"
      "QToolButton:pressed {background:%6;}"
      "QToolButton:checked {background:%7; color:%8; border-color:%7;}"
      "QToolButton:checked:hover {background:%9;}"
      "QToolButton:checked:pressed {background:%10;}"
      "QToolButton:checked:focus {border:2px solid %8;}"
      "QComboBox {background:%5; color:%3; border-color:%2;}")
      .arg(dark ? "#292929" : "#F6F6F6", dark ? "#494949" : "#D8D8D8",
           dark ? "#EAEAEA" : "#383838", dark ? "#FFFFFF" : "#151515",
           dark ? "#525252" : "#D0D0D0", dark ? "#676767" : "#BEBEBE",
           dark ? "#D9D9D9" : "#404040", dark ? "#242424" : "#FFFFFF",
           dark ? "#EFEFEF" : "#525252", dark ? "#BDBDBD" : "#292929");
}

}  // namespace hdrshot

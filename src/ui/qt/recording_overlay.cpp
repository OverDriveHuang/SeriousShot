#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/cast_host.hpp"
#include "ui/qt/recording_audio_button.hpp"
#include "ui/qt/recording_toolbar_grip.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include "ui/qt/qt_recording_window_port.hpp"

#include "domain/geometry/selection_model.hpp"
#include "ports/capture_preview_ports.hpp"
#include "ui/qt/selection_resize.hpp"
#include "ui/qt/toolbar_combo_box.hpp"
#include "ui/qt/toolbar_style.hpp"
#include "ui/qt/toolbar_symbol_button.hpp"
#include "ui/qt/status_message_style.hpp"

#include <QApplication>
#include <QComboBox>
#include <QCursor>
#include <QDir>
#include <QFontInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegion>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStyle>
#include <QToolButton>
#include <QWindow>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <time.h>
#endif

namespace hdrshot {
namespace {

constexpr auto overlay_flags = Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint;
constexpr int handle_extent = 7;
constexpr int recording_outline_thickness_px = 2 * OverlayStyle::default_selection_border_half_width_px;
constexpr auto passive_flags = overlay_flags | Qt::WindowDoesNotAcceptFocus |
    Qt::WindowTransparentForInput | Qt::NoDropShadowWindowHint;
constexpr auto action_flags = overlay_flags | Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint;
const QColor stop_red("#D32F2F");
#ifdef _WIN32
// Zero-alpha pixels in a layered HWND pass pointer input to the window below.
const QColor windows_hit_fill(0, 0, 0, 1);
#endif

void prepare(QWidget& widget) {
  widget.setAttribute(Qt::WA_QuitOnClose, false);
  widget.setAttribute(Qt::WA_TranslucentBackground);
  widget.setAttribute(Qt::WA_ShowWithoutActivating);
#ifdef __APPLE__
  widget.setAttribute(Qt::WA_MacAlwaysShowToolWindow);
#endif
}

QPoint bounded_origin(QPoint requested, QSize size, QRect available) {
  return {
      std::clamp(requested.x(), available.left(), std::max(available.left(), available.right() - size.width() + 1)),
      std::clamp(requested.y(), available.top(), std::max(available.top(), available.bottom() - size.height() + 1))};
}

QString range_label(RecordingSdrGamut gamut) {
  if (gamut == RecordingSdrGamut::display_p3) {
    //% "SDR (clipped) · P3-sRGB"
    return qtTrId("recording.sdr_p3");
  }
  //% "SDR (clipped) · BT.709-sRGB"
  return qtTrId("recording.sdr_709");
}

bool has_reason(const Error& error, std::string_view expected) {
  const auto reason = error.safe_context.find("reason");
  return reason != error.safe_context.end() && reason->second == expected;
}

bool first_frame_timed_out(const Error& error) { return has_reason(error, "first_frame_timeout"); }

QString audio_source_name(RecordingAudioSource source) {
  if (source == RecordingAudioSource::system) {
    //% "System Audio"
    return qtTrId("recording.audio.system");
  }
  //% "Microphone"
  return qtTrId("recording.audio.microphone");
}

bool microphone_permission_error(const Error& error) {
  return has_reason(error, "microphone_permission_required") ||
      has_reason(error, "microphone_permission_denied") || has_reason(error, "audio_source_permission");
}

QRectF map_physical(PixelRect area, QSize size, PixelSize physical) {
  const auto sx = size.width() / double(physical.width);
  const auto sy = size.height() / double(physical.height);
  return {area.x * sx, area.y * sy, area.width * sx, area.height * sy};
}

void paint_outline(QPainter& painter, QSize size, PixelSize physical, PixelRect area,
                   bool draw_outside, bool sharing = false) {
  if (area.empty()) return;
  constexpr int thickness = recording_outline_thickness_px;
  PixelRect outer = area;
  PixelRect inner{area.x + thickness, area.y + thickness,
                  area.width - 2 * thickness, area.height - 2 * thickness};
  if (draw_outside) {
    const int left = std::min(area.x, thickness);
    const int top = std::min(area.y, thickness);
    const int right = std::min(physical.width - area.x - area.width, thickness);
    const int bottom = std::min(physical.height - area.y - area.height, thickness);
    outer = {area.x - left, area.y - top, area.width + left + right, area.height + top + bottom};
    inner = {area.x + thickness - left, area.y + thickness - top,
             area.width - 2 * thickness + left + right, area.height - 2 * thickness + top + bottom};
  }
  QPainterPath outline;
  outline.addRect(map_physical(outer, size, physical));
  if (!inner.empty()) outline.addRect(map_physical(inner, size, physical));
  painter.fillPath(outline, sharing ? QColor("#F5A619") : QColor(211, 47, 47));
}

QString error_label(const Error& error) {
  if (first_frame_timed_out(error)) {
    //% "Timed out waiting for the first frame. Try recording again."
    return qtTrId("recording.first_frame_timeout");
  }
  if (has_reason(error, "microphone_permission_required")) {
    //% "Allow microphone access to record this source."
    return qtTrId("recording.audio.permission_required");
  }
  if (microphone_permission_error(error)) {
    //% "Allow SeriousShot to use the microphone in System Settings, then check access again."
    return qtTrId("recording.audio.permission_denied");
  }
  if (has_reason(error, "audio_source_unsupported")) {
    //% "This computer cannot record the selected audio source."
    return qtTrId("recording.audio.unsupported");
  }
  if (has_reason(error, "microphone_input")) {
    //% "Microphone input is unavailable. Check your input device."
    return qtTrId("recording.audio.microphone_unavailable");
  }
  if (has_reason(error, "system_audio_input")) {
    //% "System audio is unavailable. Check your output device."
    return qtTrId("recording.audio.system_unavailable");
  }
  if (has_reason(error, "audio_source_unavailable") || has_reason(error, "recording_audio_continuity") ||
      has_reason(error, "recording_audio_queue") ||
      has_reason(error, "recording_audio_finalize")) {
    //% "Audio could not be recorded. Check your audio sources and try again."
    return qtTrId("recording.audio.input_failed");
  }
  if (has_reason(error, "recording_resume_frame")) {
    //% "Could not get a current frame. Try resuming again."
    return qtTrId("recording.pause.resume_frame");
  }
  if (has_reason(error, "recording_window_protection") ||
      has_reason(error, "recording_window_protection_unavailable") ||
      has_reason(error, "recording_window_protection_lost")) {
    //% "Could not protect the recording controls. Try recording again."
    return qtTrId("recording.window_protection");
  }
  switch (error.code) {
    case ErrorCode::permission_denied:
      //% "Allow screen recording in System Settings and try again."
      return qtTrId("recording.permission");
    case ErrorCode::display_configuration_changed:
      //% "The display changed. Select a recording area again."
      return qtTrId("recording.display_changed");
    case ErrorCode::unsupported_encoding:
      if (has_reason(error, "intel_hevc_unavailable")) {
        //% "Intel hardware H.265 encoding is unavailable for this display. Check the Intel graphics driver or select another display."
        return qtTrId("recording.intel_unavailable");
      }
      if (auto reason = error.safe_context.find("reason");
          reason != error.safe_context.end() && reason->second == "hardware_hevc_unavailable") {
        //% "No H.265 hardware encoder is available on this computer."
        return qtTrId("recording.no_hardware");
      }
      [[fallthrough]];
    default:
      //% "The selected recording format is unavailable."
      return qtTrId("recording.format_unavailable");
  }
}

class RecordingInputRouter final : public QObject {
 public:
  RecordingInputRouter(QObject* parent, std::function<bool(QObject*, QEvent*)> handler)
      : QObject(parent), handler_(std::move(handler)) {}
 protected:
  bool eventFilter(QObject* watched, QEvent* event) override { return handler_(watched, event); }
 private:
  std::function<bool(QObject*, QEvent*)> handler_;
};

class PressTimestamp final : public QObject {
 public:
  using QObject::QObject;
  RecordingClock::time_point pressed_at() const { return at_.value_or(RecordingClock::now()); }
 protected:
  bool eventFilter(QObject*, QEvent* event) override {
    if (event->type() == QEvent::MouseButtonPress)
      at_ = recording_input_time(static_cast<QMouseEvent*>(event)->timestamp());
    else if (event->type() == QEvent::KeyPress)
      at_ = recording_input_time(static_cast<QKeyEvent*>(event)->timestamp());
    return false;
  }
 private:
  std::optional<RecordingClock::time_point> at_;
};

class RecordingButton : public QToolButton {
 public:
  using QToolButton::QToolButton;
  bool pressed_with_mouse() const { return pressed_with_mouse_; }
  RecordingClock::time_point pressed_at() const {
    return pressed_at_.value_or(RecordingClock::now());
  }

 protected:
  void mousePressEvent(QMouseEvent* event) override {
    pressed_at_ = recording_input_time(event->timestamp());
    pressed_with_mouse_ = true;
    QToolButton::mousePressEvent(event);
    pressed_with_mouse_ = false;
  }
  void mouseReleaseEvent(QMouseEvent* event) override {
    QToolButton::mouseReleaseEvent(event);
    pressed_at_.reset();
  }
  void keyPressEvent(QKeyEvent* event) override {
    pressed_at_ = recording_input_time(event->timestamp());
    QToolButton::keyPressEvent(event);
  }
  void keyReleaseEvent(QKeyEvent* event) override {
    QToolButton::keyReleaseEvent(event);
    pressed_at_.reset();
  }

 private:
  std::optional<RecordingClock::time_point> pressed_at_;
  bool pressed_with_mouse_{};
};

enum class Icon { pause, resume };

void draw_icon(QPainter& painter, Icon icon, const QPointF& center, const QColor& ink) {
  painter.save();
  painter.translate(center);
  painter.setPen(QPen(ink, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  painter.setBrush(Qt::NoBrush);
  QPainterPath path;
  switch (icon) {
    case Icon::pause:
      painter.setPen(Qt::NoPen);
      painter.setBrush(ink);
      painter.drawRoundedRect(QRectF(-4.5, -5.5, 3, 11), .55, .55);
      painter.drawRoundedRect(QRectF(1.5, -5.5, 3, 11), .55, .55);
      break;
    case Icon::resume:
      painter.setPen(Qt::NoPen);
      painter.setBrush(ink);
      path.moveTo(-3.5, -5.5);
      path.lineTo(5, 0);
      path.lineTo(-3.5, 5.5);
      path.closeSubpath();
      painter.drawPath(path);
      break;
  }
  painter.restore();
}

QColor toolbar_ink(bool dark) { return QColor(dark ? "#EAEAEA" : "#383838"); }

void style_recording_notice(QLabel& label, const QPalette& palette, bool error) {
  const bool dark = palette.color(QPalette::Window).lightness() < 128;
  const auto style = error ? status_message_style(palette, true) :
      QStringLiteral("QLabel { color: %1; background: %2; border: 1px solid %3;"
                     " border-radius: 8px; padding: 8px 12px; font-weight: 600; }")
          .arg(toolbar_ink(dark).name(),
               dark ? QStringLiteral("#292929") : QStringLiteral("#F6F6F6"),
               dark ? QStringLiteral("#565656") : QStringLiteral("#D1D1D1"));
  if (label.styleSheet() != style) label.setStyleSheet(style);
}


class RecordingSignal final : public QWidget {
 public:
  explicit RecordingSignal(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("recordingSignal"));
    setFixedSize(10, toolbar_style::button_size);
    setAttribute(Qt::WA_TransparentForMouseEvents);
  }
  void set_state(bool paused, bool dim, bool dark) {
    if (paused_ == paused && dim_ == dim && dark_ == dark) return;
    paused_ = paused;
    dim_ = dim;
    dark_ = dark;
    update();
  }
 private:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    if (paused_) {
      painter.setPen(QPen(toolbar_ink(dark_), 1.6, Qt::SolidLine, Qt::RoundCap));
      painter.drawLine(QPointF(3.5, 15), QPointF(3.5, 23));
      painter.drawLine(QPointF(6.5, 15), QPointF(6.5, 23));
      return;
    }
    auto color = stop_red;
    if (dim_) color.setAlphaF(.32F);
    painter.setPen(Qt::NoPen);
    painter.setBrush(color);
    painter.drawEllipse(QRectF(1, 15, 8, 8));
  }

  bool paused_{};
  bool dim_{};
  bool dark_{};
};

class RecordingPauseButton final : public RecordingButton {
 public:
  using RecordingButton::RecordingButton;
  void set_state(bool paused, bool pending, bool dark) {
    if (initialized_ && paused_ == paused && pending_ == pending && dark_ == dark) return;
    initialized_ = true;
    paused_ = paused;
    pending_ = pending;
    dark_ = dark;
    //% "Resume recording"
    const auto resume = qtTrId("recording.pause.resume");
    //% "Pause recording"
    const auto pause = qtTrId("recording.pause.pause");
    setAccessibleName(paused ? resume : pause);
    //% "Waiting for the recording to resume"
    const auto resuming = qtTrId("recording.pause.resuming");
    //% "Waiting for the recording to pause"
    const auto pausing = qtTrId("recording.pause.pausing");
    setAccessibleDescription(pending ? (paused ? resuming : pausing) : QString{});
    setEnabled(!pending);
    update();
  }
 private:
  void paintEvent(QPaintEvent* event) override {
    RecordingButton::paintEvent(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    auto ink = toolbar_ink(dark_);
    if (!isEnabled()) ink.setAlphaF(.42F);
    draw_icon(painter, paused_ ? Icon::resume : Icon::pause,
              QPointF(width() * .5, height() * .5), ink);
  }
  bool paused_{};
  bool pending_{};
  bool dark_{};
  bool initialized_{};
};

}  // namespace

RecordingAudioButton::RecordingAudioButton(RecordingAudioSource source, QWidget* parent)
    : QToolButton(parent) {
  action_.source = source;
  setObjectName(source == RecordingAudioSource::system ? QStringLiteral("recordingSystemAudio")
                                                       : QStringLiteral("recordingMicrophoneAudio"));
  setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
  setCheckable(true);
  setFocusPolicy(Qt::StrongFocus);
  setCursor(Qt::PointingHandCursor);
  setAccessibleName(audio_source_name(source));
  connect(this, &QToolButton::pressed, this, [this] { pressed_action_ = action_; });
  connect(this, &QToolButton::clicked, this, [this] {
    if (action_ == pressed_action_ && requested) requested(action_);
  });
  silence_.setSingleShot(true);
  connect(&silence_, &QTimer::timeout, this, [this] {
    level_ = 0;
    describe();
    update();
  });
}

QString RecordingAudioButton::hint() const {
  if (retained_) return /*% "Selected" */ qtTrId("recording.audio.selected");
  switch (phase_) {
    case RecordingSourcePhase::opening:
      return /*% "Opening…" */ qtTrId("recording.audio.opening");
    case RecordingSourcePhase::waiting_permission:
      return /*% "Awaiting access" */ qtTrId("recording.audio.waiting");
    case RecordingSourcePhase::failed:
      switch (error_) {
        case RecordingSourceError::permission_denied:
          return /*% "Access denied" */ qtTrId("recording.audio.denied");
        case RecordingSourceError::disconnected:
          return /*% "Device lost" */ qtTrId("recording.audio.disconnected");
        case RecordingSourceError::interrupted:
          return /*% "Interrupted" */ qtTrId("recording.audio.interrupted");
        case RecordingSourceError::unsupported:
          return /*% "Unsupported" */ qtTrId("recording.audio.not_supported");
        default:
          return /*% "Unavailable" */ qtTrId("recording.audio.unavailable");
      }
    default: return {};
  }
}

void RecordingAudioButton::describe() {
  QString description;
  if (retained_) {
    //% "Selected for the next start. Input is off. Click to deselect."
    description = qtTrId("recording.audio.retained");
  } else if (phase_ == RecordingSourcePhase::off) {
    description = /*% "Off. Click to turn on." */ qtTrId("recording.audio.off");
  } else if (phase_ == RecordingSourcePhase::active) {
    const auto level = /*% "Audio level %1 of 5" */ qtTrId("recording.audio.meter_level").arg(level_);
    description = paused_ ? /*% "Recording paused. Click to turn off." */ qtTrId("recording.audio.paused")
                          : /*% "On. %1. Click to turn off." */ qtTrId("recording.audio.on").arg(level);
  } else if (phase_ == RecordingSourcePhase::failed) {
    description = isEnabled() ? /*% "%1. Click to retry." */ qtTrId("recording.audio.retry").arg(hint())
                              : hint();
  } else {
    description = /*% "%1. Click to cancel." */ qtTrId("recording.audio.cancel").arg(hint());
  }
  if (description != accessibleDescription()) setAccessibleDescription(description);
  // Native tooltips are independent windows and are not in the recording
  // exclusion list. Use the in-panel feedback area once a session starts.
  const auto tip = action_.phase == RecordingPhase::selecting
      ? accessibleName() + QLatin1Char('\n') + description : QString{};
  if (tip != toolTip()) setToolTip(tip);
}

void RecordingAudioButton::display(const RecordingSessionState& state, bool dark) {
  const auto source = action_.source;
  const auto& lane = state.sources[static_cast<std::size_t>(source)];
  const bool supported = state.capabilities.audio.includes(source);
  const auto phase = supported ? lane.phase : RecordingSourcePhase::failed;
  const auto error = supported ? lane.error : RecordingSourceError::unsupported;
  const RecordingAudioAction action{state.audio_scope, state.phase, source, lane.generation,
                                    !(lane.desired || lane.retry_selected)};
  const bool fresh = action != action_ || lane.sequence != sequence_;
  const bool changed = action != action_ || phase_ != phase || error_ != error ||
      retained_ != lane.retry_selected || paused_ != state.paused || dark_ != dark;
  if (!changed && !fresh) return;
  action_ = action;
  sequence_ = lane.sequence;
  phase_ = phase;
  error_ = error;
  retained_ = lane.retry_selected;
  paused_ = state.paused;
  dark_ = dark;
  setEnabled(supported);
  setChecked(phase_ == RecordingSourcePhase::active || retained_);
  const int before = level_;
  if (phase_ != RecordingSourcePhase::active || paused_ || lane.peak <= 0) {
    level_ = 0;
    silence_.stop();
  } else if (fresh) {
    level_ = std::clamp(static_cast<int>(std::ceil(lane.peak * 5)), 0, 5);
    // A source that stops reporting samples must not stay pinned to an old
    // peak. Other sources and periodic toolbar updates never renew this timer.
    silence_.start(300);
  }
  if (changed || level_ != before) {
    describe();
    update();
    if (changed && hint_changed) hint_changed();
  }
}

bool RecordingAudioButton::event(QEvent* event) {
  const auto kind = event->type();
  const auto result = QToolButton::event(event);
  if ((kind == QEvent::Enter || kind == QEvent::Leave ||
       kind == QEvent::FocusIn || kind == QEvent::FocusOut) && hint_changed) hint_changed();
  return result;
}

void RecordingAudioButton::paintEvent(QPaintEvent*) {
  const bool failed = phase_ == RecordingSourcePhase::failed;
  const bool active = phase_ == RecordingSourcePhase::active;
  const bool waiting = phase_ == RecordingSourcePhase::waiting_permission || phase_ == RecordingSourcePhase::opening;
  const auto ink = failed ? QColor(dark_ ? "#FF6B6B" : "#D43D3D") : QColor(dark_ ? "#EAEAEA" : "#383838");
  const auto background = QColor(isDown() ? (dark_ ? "#676767" : "#BEBEBE")
      : underMouse() ? (dark_ ? "#525252" : "#D0D0D0")
      : active || retained_ ? (dark_ ? "#383838" : "#E9E9E9") : (dark_ ? "#292929" : "#F6F6F6"));
  QPainter p(this);
  p.setRenderHint(QPainter::Antialiasing);
  p.setBrush(background);
  p.setPen(hasFocus() ? QPen(ink, 1.5) : QPen(Qt::NoPen));
  p.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), 7, 7);
  p.setBrush(Qt::NoBrush);
  p.setPen(QPen(ink, 1.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
  p.translate(7, active || failed || waiting || retained_ ? 4 : 7);
  if (action_.source == RecordingAudioSource::microphone) {
    p.drawRoundedRect(QRectF(9, 2, 6, 13), 3, 3);
    p.drawArc(QRectF(5, 4, 14, 14), 180 * 16, 180 * 16);
    p.drawLine(12, 18, 12, 22);
    p.drawLine(9, 22, 15, 22);
  } else {
    QPainterPath path;
    path.moveTo(3, 9);
    path.lineTo(7, 9);
    path.lineTo(12, 5);
    path.lineTo(12, 19);
    path.lineTo(7, 15);
    path.lineTo(3, 15);
    path.closeSubpath();
    path.moveTo(16, 9);
    path.quadTo(19, 12, 16, 15);
    path.moveTo(19, 6);
    path.quadTo(25, 12, 19, 18);
    p.drawPath(path);
  }
  if (failed) {
    p.setPen(QPen(background, 4.5, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(24, 2, 24, 11);
    p.setPen(QPen(ink, 2.2, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(24, 2, 24, 7);
    p.drawPoint(24, 11);
  }
  if (waiting) {
    p.setBrush(dark_ ? QColor("#FFBD61") : QColor("#9B5700"));
    p.setPen(Qt::NoPen);
    for (int x : {5, 12, 19}) p.drawEllipse(QPointF(x, 27), 1.9, 1.9);
  } else if (active || failed || retained_) {
    const QColor lit(dark_ ? "#83D7BC" : "#247159"), idle(dark_ ? "#5E5E5E" : "#BDBDBD");
    p.setRenderHint(QPainter::Antialiasing, false);
    for (int i = 0; i < 5; ++i) p.fillRect(i * 5, 25, 4, 4, i < level_ ? lit : idle);
    if (retained_) {
      p.setRenderHint(QPainter::Antialiasing);
      p.drawLine(17, 4, 20, 7);
      p.drawLine(20, 7, 25, 1);
    }
  } else {
    p.setPen(QPen(background, 4.5, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(2, 2, 22, 22);
    p.setPen(QPen(ink, 2, Qt::SolidLine, Qt::RoundCap));
    p.drawLine(2, 2, 22, 22);
  }
}

RecordingAudioButtons::RecordingAudioButtons(QWidget* parent, Qt::WindowFlags flags)
    : QWidget(parent, flags),
      buttons_{new RecordingAudioButton(RecordingAudioSource::system, this),
               new RecordingAudioButton(RecordingAudioSource::microphone, this)} {
  setFixedSize(span, side);
  buttons_[1]->move(side + toolbar_style::spacing, 0);
  setTabOrder(buttons_[0], buttons_[1]);
  setFocusProxy(buttons_[0]);
  for (auto* button : buttons_) {
    button->requested = [this](RecordingAudioAction action) { if (requested) requested(action); };
    button->hint_changed = [this] { if (hint_changed) hint_changed(); };
  }
}

void RecordingAudioButtons::display(const RecordingSessionState& state, bool dark) {
  if (dark_ != dark) {
    dark_ = dark;
    update();
  }
  for (auto* button : buttons_) button->display(state, dark);
}

QString RecordingAudioButtons::hint() const {
  for (auto* button : buttons_) if (button->underMouse()) return button->hint();
  for (auto* button : buttons_) if (button->hasFocus()) return button->hint();
  return {};
}

void RecordingAudioButtons::paintEvent(QPaintEvent*) {
  QPainter p(this);
  for (auto* button : buttons_) p.fillRect(button->geometry(), QColor(dark_ ? "#292929" : "#F6F6F6"));
}

RecordingClock::time_point recording_input_time(quint64 platform_milliseconds) {
  using namespace std::chrono;
  const auto now = RecordingClock::now();
  if (!platform_milliseconds) return now;
#ifdef _WIN32
  const auto recent = static_cast<std::uint32_t>(GetTickCount());
  const auto event = static_cast<std::uint32_t>(platform_milliseconds);
  const auto age = static_cast<std::int32_t>(recent - event);
#elif defined(__APPLE__)
  const auto uptime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
  const auto age = static_cast<std::int64_t>(uptime) - static_cast<std::int64_t>(platform_milliseconds);
#else
  const auto age = 0;
#endif
  return age >= 0 ? now - milliseconds(age) : now;
}

QString recording_shortcut_failure_message() {
  //% "Could not register the recording shortcut. Change it in Settings."
  return qtTrId("recording.shortcut_unavailable");
}

QString recording_failure_message(const RecordingFailure& failure) {
  if (has_reason(failure.error, "cast_unsafe_audio"))
    return /*% "Sharing stopped because audio could not be turned off safely." */ qtTrId("cast.host.unsafe_audio");
  if (has_reason(failure.error, "cast_protection"))
    return /*% "Sharing stopped because the controls could not be hidden from viewers." */ qtTrId("cast.host.protection");
  if (has_reason(failure.error, "cast_incompatible"))
    return /*% "The sharing components are incompatible or unavailable. Check the SeriousShot installation on this device." */
        qtTrId("cast.host.incompatible");
  if (has_reason(failure.error, "cast_video_unsupported"))
    return /*% "Sharing ended because the encoded video exceeded the supported sharing format limits." */
        qtTrId("cast.host.video_unsupported");
  if (has_reason(failure.error, "cast_network"))
    return /*% "Sharing ended. Check the local network before starting again." */ qtTrId("cast.host.network_lost");
  if (has_reason(failure.error, "cast_source"))
    return /*% "Sharing ended. Check the display and screen recording permission." */ qtTrId("cast.host.source_lost");
  if (failure.recovery_path) {
    //% "Recording could not be published. The video is available at:\n%1"
    return qtTrId("recording.recovery").arg(QString::fromStdString(*failure.recovery_path));
  }
  const auto saved = failure.error.safe_context.find("recording_interruption_saved");
  const bool saved_prefix = saved != failure.error.safe_context.end() && saved->second == "true";
  if (failure.error.code == ErrorCode::path_not_writable && !saved_prefix) {
    //% "Could not save the recording. Check the recording folder and available disk space."
    return qtTrId("recording.write_failed");
  }
  if (first_frame_timed_out(failure.error)) return error_label(failure.error);
  if (has_reason(failure.error, "recording_border_lost")) {
    //% "Recording stopped because the recording border disappeared."
    return qtTrId("recording.border_lost");
  }
  if (saved_prefix) {
    const auto source = failure.error.safe_context.find("audio_source");
    const auto name = source == failure.error.safe_context.end() ? QString{} : audio_source_name(
        source->second == "system" ? RecordingAudioSource::system : RecordingAudioSource::microphone);
    if (has_reason(failure.error, "recording_media_stalled")) {
      const auto track = name.isEmpty() ? /*% "Audio" */ qtTrId("recording.audio.label") : name;
      //% "Writing %1 timed out. The recorded portion was saved."
      return qtTrId("recording.audio.write_stalled_saved").arg(track);
    }
    if (!name.isEmpty()) {
      //% "Recording stopped because %1 was interrupted. The recorded portion was saved."
      return qtTrId("recording.audio.source_interrupted").arg(name);
    }
    //% "Recording was interrupted. The recorded portion was saved."
    return qtTrId("recording.interrupted_saved");
  }
  const auto label = error_label(failure.error);
  if (label != qtTrId("recording.format_unavailable")) return label;
  if (failure.error.code == ErrorCode::capture_failed) {
    //% "The recording could not be completed. Try recording again."
    return qtTrId("recording.capture_failed");
  }
  return label;
}

struct RecordingOverlay::CatalogDispatch {
  std::mutex mutex;
  QObject* context{};
};

class RecordingOverlay::Surface final : public QWidget {
 public:
  Surface(RecordingOverlay& overlay, RecordingScreen info)
      : QWidget(nullptr, overlay_flags), owner(overlay), target(std::move(info)) {
    prepare(*this);
    setObjectName(QStringLiteral("recordingSelectionSurface"));
    setCursor(Qt::CrossCursor);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    winId();
    windowHandle()->setScreen(target.screen);
    const auto screen_geometry = target.screen->geometry();
    setGeometry(screen_geometry);
    screen_pixels_ = screen_pixels(screen_geometry);
    if (owner.activation_) {
      owner.activation_->prepare_overlay(*this);
      owner.activation_->set_overlay_geometry(*this, screen_geometry);
    }
    QObject::connect(target.screen, &QScreen::geometryChanged, this, [this](const QRect& geometry) {
      screen_changed(geometry);
    });
    QObject::connect(target.screen, &QScreen::physicalDotsPerInchChanged, this, [this] {
      if (target.screen) screen_changed(target.screen->geometry());
    });
    QObject::connect(target.screen, &QScreen::availableGeometryChanged, this, [this] {
      owner.place_toolbar();
    });
    QObject::connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen* removed) {
      if (removed == target.screen) invalidate(RecordingClock::now());
    });
    QObject::connect(target.screen, &QObject::destroyed, this, [this] { invalidate(RecordingClock::now()); });
  }

  PixelPoint pixels(QPoint pos) const {
    return {static_cast<int>(std::lround(pos.x() * double(target.display.capture_size_px.width) / width())),
            static_cast<int>(std::lround(pos.y() * double(target.display.capture_size_px.height) / height()))};
  }

  QRectF local_rect(PixelRect rect) const {
    return map_physical(rect, size(), target.display.capture_size_px);
  }

  QRect points(PixelRect rect) const { return local_rect(rect).toAlignedRect(); }

  void mark_only(bool enabled) {
    if (marker == enabled) return;
    marker = enabled;
    hide();
    setWindowFlags(overlay_flags | (marker ? Qt::WindowTransparentForInput |
        Qt::WindowDoesNotAcceptFocus : Qt::WindowFlags{}));
    if (valid && target.screen) {
      const auto screen_geometry = geometry();
      winId();
      windowHandle()->setScreen(target.screen);
      setGeometry(screen_geometry);
      if (!marker && owner.activation_) owner.activation_->prepare_overlay(*this);
    }
  }

  void invalidate(RecordingClock::time_point at) {
    if (!valid) return;
    owner.catalog_topology_changed();
    valid = false;
    hide();
    if (owner.selected_ == this) owner.interrupt(at);
  }

  void set_catalog(WindowSnapshotRef snapshot) {
    gesture.reset();
    if (snapshot)
      gesture.emplace(std::move(snapshot), target.display.id, target.display.capture_size_px);
    update();
  }

  void cancel_initial_press() {
    if (gesture) gesture->cancel();
    manual_preview = {};
    update();
  }

  void refresh_hover(QPointF point) {
    if (!gesture || !valid || !owner.choosing_initial_area() || owner.initial_owner_) return;
    for (const auto& surface : owner.surfaces_) {
      if (surface.get() != this) surface->clear_hover();
    }
    const auto previous = gesture->preview();
    gesture->move(selection_pointer(point));
    if (previous != gesture->preview()) update();
  }

  RecordingOverlay& owner;
  RecordingScreen target;
  PixelRect area;
  PixelRect before_drag;
  bool valid{true};
  bool marker{};
  bool handing_off{};
  bool dragging{};
  std::optional<SelectionAdjustment> adjustment;
  QPoint anchor;

 private:
  std::optional<WindowSelectionGesture> gesture;
  PreviewHighlight manual_preview;

  SelectionPointer selection_pointer(QPointF pos) const {
    const auto pixels = target.display.capture_size_px;
    const bool inside = pos.x() >= 0 && pos.y() >= 0 && pos.x() < width() && pos.y() < height();
    const auto component = [](double point, int extent, int physical) {
      return static_cast<int>(std::clamp(point / std::max(1, extent), 0., 1.) * physical);
    };
    return {{component(pos.x(), width(), pixels.width), component(pos.y(), height(), pixels.height)},
            pos.x(), pos.y(), inside};
  }

  void clear_hover() {
    if (!gesture || gesture->preview().rect.empty()) return;
    gesture->leave();
    update();
  }

  void move_initial(QPointF pos) {
    if (gesture && gesture->pressed()) {
      gesture->move(selection_pointer(pos));
    } else {
      const auto size = target.display.capture_size_px;
      manual_preview = {PreviewHighlightKind::manual_drag,
                        SelectionModel::normalize_drag(pixels(anchor), pixels(pos.toPoint()),
                                                       {0, 0, size.width, size.height})};
    }
    update();
  }

  void release_initial(QPointF pos) {
    PixelRect result;
    if (gesture && gesture->pressed()) {
      result = gesture->release(selection_pointer(pos)).value_or(PixelRect{});
    } else {
      move_initial(pos);
      result = manual_preview.rect;
    }
    owner.initial_owner_ = nullptr;
    manual_preview = {};
    update();
    if (!result.empty()) {
      owner.set_selection(*this, result, true);
      if (!owner.selection_suspended() && owner.toolbar_->isVisible()) owner.focus_selection();
    } else {
      owner.install_pending_catalog();
      refresh_hover(pos);
    }
  }

  bool event(QEvent* event) override {
    if (valid && dragging && adjustment && owner.selected_ == this && owner.selecting() &&
        (event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide)) {
      dragging = false;
      adjustment.reset();
      // An unexpected hide may never be followed by an ungrab or a release.
      if (event->type() == QEvent::Hide && !owner.selection_suspended())
        owner.session_.dismiss();
      else
        owner.set_selection(*this, {}, true);
    }
    if (valid && (event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide) &&
        owner.initial_owner_ == this) {
      owner.initial_owner_ = nullptr;
      cancel_initial_press();
      owner.install_pending_catalog();
    }
    return QWidget::event(event);
  }

  QSize screen_pixels(const QRect& geometry) const {
    return geometry.size() * target.screen->devicePixelRatio();
  }

  void screen_changed(const QRect& geometry) {
    if (!valid) return;
    owner.catalog_topology_changed();
    const auto pixels = screen_pixels(geometry);
    if (pixels != screen_pixels_) {
      if (owner.selected_ == this) {
        invalidate(RecordingClock::now());
        return;
      }
      screen_pixels_ = pixels;
      target.display.capture_size_px = {pixels.width(), pixels.height()};
      target.display.point_pixel_scale = target.screen->devicePixelRatio();
    }
    target.display.desktop_frame_points = {double(geometry.x()), double(geometry.y()),
        double(geometry.width()), double(geometry.height())};
    const auto previous_origin = pos();
    if (owner.activation_) owner.activation_->set_overlay_geometry(*this, geometry);
    else setGeometry(geometry);
    if (owner.selected_ == this) {
      owner.feedback_anchor_.source_geometry.translate(geometry.topLeft() - previous_origin);
      if (owner.border_) owner.move_border(geometry);
      owner.place_toolbar();
    }
  }

  QSize screen_pixels_;

  auto handles() const {
    const auto box = points(area);
    const auto mid = box.center();
    return std::array{QPoint(mid.x(), box.top()), box.topRight(), QPoint(box.right(), mid.y()),
        box.bottomRight(), QPoint(mid.x(), box.bottom()), box.bottomLeft(),
        QPoint(box.left(), mid.y()), box.topLeft()};
  }

  void paintEvent(QPaintEvent*) override {
    if (handing_off) return;
    QPainter painter(this);
    const auto preview = gesture && !gesture->preview().rect.empty() ? gesture->preview() : manual_preview;
    const bool initial = area.empty() && !preview.rect.empty();
    const auto paint_area = initial ? preview.rect : area;
    const QRect box = points(paint_area);
    if (!marker) {
      painter.setClipRegion(QRegion(rect()).subtracted(QRegion(box)));
      painter.fillRect(rect(), QColor(0, 0, 0, 86));
      painter.setClipping(false);
#ifdef _WIN32
      // Keep the interactive opening hittable. Otherwise revealing the window
      // triggers Leave, clearing the highlight until the next mouse move.
      if (!box.isEmpty()) painter.fillRect(box, windows_hit_fill);
#endif
    }
    if (box.isEmpty()) return;
    paint_outline(painter, size(), target.display.capture_size_px, paint_area, false);
    if (!initial && !marker) {
      for (auto point : handles()) {
        painter.fillRect(QRect(point - QPoint(3, 3), QSize(handle_extent, handle_extent)), QColor(211, 47, 47));
      }
    }
  }

  void mousePressEvent(QMouseEvent* event) override {
    if (event->button() != Qt::LeftButton || marker || handing_off || !valid ||
        !owner.selecting() || owner.selection_suspended()) return;
    if (owner.choosing_initial_area()) {
      if (owner.initial_owner_ || !selection_pointer(event->position()).inside) return;
      refresh_hover(event->position());
      anchor = event->position().toPoint();
      owner.initial_owner_ = this;
      if (gesture && gesture->preview().kind == PreviewHighlightKind::window_candidate)
        gesture->press(selection_pointer(event->position()));
      return;
    }
    anchor = event->position().toPoint();
    adjustment = selection_edge_at(local_rect(area), event->position());
    before_drag = area;
    dragging = true;
    owner.drag(*this, anchor, anchor, false, true);
  }

  void mouseMoveEvent(QMouseEvent* event) override {
    if (marker || handing_off || !valid) return;
    if (owner.choosing_initial_area()) {
      if (owner.initial_owner_ == this) move_initial(event->position());
      else refresh_hover(event->position());
      return;
    }
    if (dragging) {
      owner.drag(*this, anchor, event->position().toPoint(), false);
    } else {
      const auto edge = selection_edge_at(local_rect(area), event->position());
      setCursor(edge ? selection_resize_cursor(*edge) : Qt::CrossCursor);
    }
  }

  void leaveEvent(QEvent*) override {
    clear_hover();
    if (!dragging) setCursor(Qt::CrossCursor);
  }

  void enterEvent(QEnterEvent* event) override { refresh_hover(event->position()); }

  void mouseReleaseEvent(QMouseEvent* event) override {
    if (!valid) return;
    if (owner.initial_owner_ == this && event->button() == Qt::LeftButton) {
      release_initial(event->position());
      return;
    }
    if (!dragging || event->button() != Qt::LeftButton) return;
    dragging = false;
    owner.drag(*this, anchor, event->position().toPoint(), true);
    const auto edge = selection_edge_at(local_rect(area), event->position());
    setCursor(edge ? selection_resize_cursor(*edge) : Qt::CrossCursor);
  }

  void keyPressEvent(QKeyEvent* event) override {
    if (valid && event->key() == Qt::Key_Escape) owner.session_.dismiss();
  }
};

class RecordingOverlay::Border final : public QWidget {
 public:
  Border(const Surface& surface, bool can_exclude)
      : QWidget(nullptr, overlay_flags | Qt::WindowDoesNotAcceptFocus |
                             Qt::WindowTransparentForInput | Qt::NoDropShadowWindowHint),
        area_(surface.area), physical_(surface.target.display.capture_size_px), can_exclude_(can_exclude) {
    prepare(*this);
    setObjectName(QStringLiteral("recordingBorder"));
    if (can_exclude_) {
      const int painted_top = std::max(0, area_.y - recording_outline_thickness_px);
      setProperty(recording_border_painted_top_property, double(painted_top) / physical_.height);
    }
    winId();
    windowHandle()->setScreen(surface.target.screen);
  }

 private:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    if (!property(recording_border_lost_property).toBool())
      paint_outline(painter, size(), physical_, area_, can_exclude_, property("sharing").toBool());
  }

  PixelRect area_;
  PixelSize physical_;
  bool can_exclude_;
};

class RecordingActionWindow final : public QWidget {
 public:
  RecordingActionWindow() : QWidget(nullptr, action_flags) {}

#ifdef _WIN32
 private:
  void paintEvent(QPaintEvent*) override {
    // Include the space between the pause bars.
    QPainter(this).fillRect(rect(), windows_hit_fill);
  }
#endif
};

// The passive HUD and all four interactive regions keep fixed native identities.
class RecordingOverlay::Hud final : public QWidget {
 public:
  Hud() : QWidget(nullptr, passive_flags) {
    prepare(*this);
    setObjectName(QStringLiteral("recordingStatusWindow"));
    auto* shell = new QVBoxLayout(this);
    shell->setContentsMargins(0, 0, 0, 0);
    panel = new QFrame(this);
    panel->setObjectName(QStringLiteral("editorToolbar"));
    panel->setAttribute(Qt::WA_StyledBackground);
    shell->addWidget(panel);
    auto* stack = new QVBoxLayout(panel);
    stack->setContentsMargins(toolbar_style::horizontal_margin, toolbar_style::vertical_margin,
                              toolbar_style::horizontal_margin, toolbar_style::vertical_margin);
    stack->setSpacing(toolbar_style::spacing);
    auto* row = new QHBoxLayout();
    row->setSpacing(toolbar_style::spacing);
    stack->addLayout(row);
    grip_slot = new QWidget(panel);
    grip_slot->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
    grip_slot->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(grip_slot);
    grip_separator = cast_separator(panel);
    grip_separator->setObjectName(QStringLiteral("recordingGripSeparator"));
    grip_separator->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(grip_separator);
    stop_slot = new QWidget(panel);
    stop_slot->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
    stop_slot->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(stop_slot);
    signal = new RecordingSignal(panel);
    row->addWidget(signal);
    elapsed = new QLabel(QStringLiteral("00:00"), panel);
    elapsed->setObjectName(QStringLiteral("recordingElapsedTime"));
    elapsed->setAttribute(Qt::WA_TransparentForMouseEvents);
    elapsed->setTextInteractionFlags(Qt::NoTextInteraction);
    elapsed->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    row->addWidget(elapsed);
    audio_slot = new QWidget(panel);
    audio_slot->setFixedSize(audio_window.size());
    audio_slot->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(audio_slot);
    prepare(audio_window);
    audio_window.setObjectName(QStringLiteral("recordingAudioWindow"));
    audio_window.setAccessibleName(qtTrId("recording.audio.label"));
    audio_window.hint_changed = [this] { update_action_feedback(); };
    pause_slot = new QWidget(panel);
    pause_slot->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
    pause_slot->setAttribute(Qt::WA_TransparentForMouseEvents);
    row->addWidget(pause_slot);
    notice = new QLabel(panel);
    notice->setObjectName(QStringLiteral("recordingHudNotice"));
    notice->setAlignment(Qt::AlignHCenter);
    notice->setWordWrap(true);
    notice->setAttribute(Qt::WA_TransparentForMouseEvents);
    notice->hide();
    stack->addWidget(notice);

    action_feedback_ = new QLabel(panel);
    action_feedback_->setObjectName(QStringLiteral("recordingActionFeedback"));
    action_feedback_->setAttribute(Qt::WA_TransparentForMouseEvents);
    action_feedback_->setTextInteractionFlags(Qt::NoTextInteraction);
    action_feedback_->setTextFormat(Qt::PlainText);
    action_feedback_->setAlignment(Qt::AlignCenter);
    action_feedback_->setWordWrap(true);
    action_feedback_->hide();

    grip_window.setObjectName(QStringLiteral("recordingGripWindow"));
    prepare(grip_window);
    grip = new RecordingToolbarGrip(&grip_window);
    grip->setObjectName(QStringLiteral("recordingToolbarGrip"));
    grip_window.setFixedSize(grip->size());
    stop_window.setObjectName(QStringLiteral("recordingStopWindow"));
    pause_window.setObjectName(QStringLiteral("recordingPauseWindow"));
    stop = new RecordingButton(&stop_window);
    stop->setObjectName(QStringLiteral("recordingStopButton"));
    stop->setText(QStringLiteral("■"));
    stop->setProperty("primary", true);
    //% "Stop and save"
    stop->setAccessibleName(qtTrId("recording.stop_save"));
    pause = new RecordingPauseButton(&pause_window);
    pause->setObjectName(QStringLiteral("recordingPauseButton"));
    for (auto* button : {stop, static_cast<RecordingButton*>(pause)}) {
      auto& window = *button->parentWidget();
      prepare(window);
      auto* layout = new QVBoxLayout(&window);
      layout->setContentsMargins(0, 0, 0, 0);
      button->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
      layout->addWidget(button);
      window.installEventFilter(this);
    }
  }

  ~Hud() override {
    audio_window.hint_changed = {};
    stop_window.removeEventFilter(this);
    pause_window.removeEventFilter(this);
  }

  void show_recording_widgets(bool active, bool can_pause, bool with_grip = true) {
    grip_slot->setVisible(active && with_grip);
    grip_separator->setVisible(active && with_grip);
    stop_slot->setVisible(active);
    signal->setVisible(active);
    elapsed->setVisible(active);
    audio_slot->setVisible(active);
    pause_slot->setVisible(active && can_pause);
  }

  void place_action_feedback(bool dark) {
    const auto geometry = stop_slot->geometry();
    const auto left = geometry.right() + 1;
    const auto right = audio_slot->geometry().left() - 1;
    action_feedback_->setGeometry(QRect(QPoint(left, geometry.top()), QPoint(right, geometry.bottom()))
                                      .intersected(panel->contentsRect()));
    feedback_dark_ = dark;
    fit_feedback();
    style_action_feedback();
  }

  void show_action_feedback(bool paused, bool pending, bool suppress_hover,
                            QString message, QString description) {
    paused_ = paused;
    pending_ = pending;
    suppress_hover_ = suppress_hover;
    message_ = std::move(message);
    description_ = std::move(description);
    update_action_feedback();
  }

  void clear_action_feedback() {
    hovered_ = nullptr;
    action_feedback_->hide();
    action_feedback_->clear();
    action_feedback_->setAccessibleDescription({});
    message_.clear();
    description_.clear();
  }

  QFrame* panel;
  QLabel* elapsed;
  QLabel* notice;
  RecordingSignal* signal;
  QWidget* grip_slot;
  QFrame* grip_separator;
  RecordingActionWindow grip_window;
  RecordingToolbarGrip* grip;
  QRect requested_frame;
  std::optional<QPoint> manual_offset;
  QWidget* audio_slot;
  RecordingAudioButtons audio_window{nullptr, overlay_flags | Qt::NoDropShadowWindowHint};
  QWidget* stop_slot;
  QWidget* pause_slot;
  RecordingActionWindow stop_window;
  RecordingActionWindow pause_window;
  RecordingButton* stop;
  RecordingPauseButton* pause;

 private:
  bool eventFilter(QObject* watched, QEvent* event) override {
    const bool action_visible = watched == &stop_window ? stop_window.isVisible() : pause_window.isVisible();
    if (event->type() == QEvent::Enter && action_visible) {
      hovered_ = watched;
      update_action_feedback();
    } else if (hovered_ == watched && (event->type() == QEvent::Leave || event->type() == QEvent::Hide)) {
      hovered_ = nullptr;
      update_action_feedback();
    }
    return QWidget::eventFilter(watched, event);
  }

  void fit_feedback() {
    auto font = elapsed->font();
    const auto box = action_feedback_->size();
    auto fits = [&] {
      const auto bounds = QFontMetrics(font).boundingRect(QRect(QPoint{}, box),
          Qt::AlignCenter | Qt::TextWordWrap, action_feedback_->text());
      return bounds.width() <= box.width() && bounds.height() <= box.height();
    };
    for (int size = QFontInfo(font).pixelSize() - 1; size >= 9 && !fits(); --size) font.setPixelSize(size);
    if (font != action_feedback_->font()) action_feedback_->setFont(font);
  }

  void style_action_feedback() {
    const bool error = suppress_hover_ && !message_.isEmpty();
    const auto ink = error ? (feedback_dark_ ? QStringLiteral("#FF9AA5") : QStringLiteral("#A72424"))
                           : toolbar_ink(feedback_dark_).name();
    const auto style = QStringLiteral("background:%1; color:%2;")
        .arg(feedback_dark_ ? QStringLiteral("#292929") : QStringLiteral("#F6F6F6"), ink);
    if (action_feedback_->styleSheet() != style) action_feedback_->setStyleSheet(style);
  }

  void update_action_feedback() {
    style_action_feedback();
    auto text = message_;
    if (text.isEmpty() && !suppress_hover_) {
      if (hovered_ == &stop_window) {
        //% "Stop and save"
        text = qtTrId("recording.hint.stop");
      } else if (hovered_ == &pause_window && !pending_) {
        //% "Resume"
        const auto resume = qtTrId("recording.hint.resume");
        //% "Pause"
        const auto pause = qtTrId("recording.hint.pause");
        text = paused_ ? resume : pause;
      } else if (audio_window.isVisible()) {
        text = audio_window.hint();
      }
    }
    if (action_feedback_->text() != text) {
      action_feedback_->setText(text);
      fit_feedback();
    }
    if (action_feedback_->accessibleDescription() != description_)
      action_feedback_->setAccessibleDescription(description_);
    action_feedback_->setVisible(!text.isEmpty());
  }

  QLabel* action_feedback_{};
  QObject* hovered_{};
  QString message_;
  QString description_;
  bool feedback_dark_{};
  bool paused_{};
  bool pending_{};
  bool suppress_hover_{};
};

void RecordingOverlay::move_border(const QRect& geometry) {
  if (activation_) activation_->set_recording_border_geometry(*border_, geometry);
  else border_->setGeometry(geometry);
}

RecordingOverlay::RecordingOverlay(
    RecordingPort& port, SaveSuccessFeedback& feedback,
    std::function<void(const RecordingFailure&)> report, QtWindowActivationPort* activation,
    std::function<RecordingHotkeyClockSample()> hotkey_clock, QtRecordingWindowPort* windows)
    : feedback_(feedback), activation_(activation), windows_(windows), report_(std::move(report)),
      session_(port, [this](const auto& state) { update(state); },
          [this](const auto& event) { finish(event); }),
      hotkey_clock_(std::move(hotkey_clock)), catalog_dispatch_(std::make_shared<CatalogDispatch>()) {
  toolbar_ = new QWidget(nullptr, overlay_flags);
  catalog_dispatch_->context = toolbar_;
  catalog_refresh_.setSingleShot(true);
  QObject::connect(&catalog_refresh_, &QTimer::timeout, toolbar_, [this] { refresh_catalog(); });
  QObject::connect(qApp, &QGuiApplication::screenAdded, toolbar_, [this] {
    if (selecting() && !selection_confirmed_ && selection_context_.current_screens)
      update_displays(selection_context_.current_screens(), RecordingClock::now());
  }, Qt::QueuedConnection);
  prepare(*toolbar_);
  toolbar_->setObjectName(QStringLiteral("editorToolbar"));
  // The native host remains translucent. Its child paints the continuous
  // rounded screenshot-toolbar background, including the gaps between controls.
  toolbar_panel_ = new QFrame(toolbar_);
  toolbar_panel_->setObjectName(QStringLiteral("editorToolbar"));
  toolbar_panel_->setAttribute(Qt::WA_StyledBackground);
  auto* stack = new QVBoxLayout(toolbar_panel_);
  stack->setContentsMargins(toolbar_style::horizontal_margin, toolbar_style::vertical_margin,
      toolbar_style::horizontal_margin, toolbar_style::vertical_margin);
  stack->setSpacing(toolbar_style::spacing);
  auto* layout = new QHBoxLayout();
  stack->addLayout(layout);
  layout->setSpacing(toolbar_style::spacing);
  summary_ = new QLabel(toolbar_panel_);
  summary_->setObjectName(QStringLiteral("recordingSummary"));
  mode_ = new ToolbarComboBox(toolbar_panel_);
  mode_->setObjectName(QStringLiteral("recordingRange"));
  mode_->setMinimumHeight(toolbar_style::button_size);
  //% "HDR · BT.2020-PQ"
  mode_->addItem(qtTrId("recording.hdr"));
  mode_->addItem(range_label(format_.sdr_gamut));
  audio_ = new RecordingAudioButtons(toolbar_panel_);
  audio_->requested = [this](const auto& action) { request_audio(action); };
  mode_->embed_popup(*toolbar_, [this](QWidget* menu) { update_toolbar_menu(*mode_, menu); });
  auto* action = new RecordingButton(toolbar_panel_);
  action->setObjectName(QStringLiteral("recordingStartStopButton"));
  action_ = action;
  action_->setProperty("primary", true);
  action_->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
  action_->setText(QStringLiteral("●"));
  //% "Start recording"
  action_->setAccessibleName(qtTrId("recording.start"));
  auto* close = new ToolbarSymbolButton(ToolbarSymbol::cancel, true, toolbar_panel_);
  auto* close_timestamp = new PressTimestamp(close);
  close->installEventFilter(close_timestamp);
  close_ = close;
  close_->setObjectName(QStringLiteral("recordingCancelButton"));
  //% "Cancel recording (Esc)"
  close_->setAccessibleName(qtTrId("recording.cancel"));
  close_->setMinimumSize(toolbar_style::button_size, toolbar_style::button_size);
  notice_ = new QLabel(toolbar_panel_);
  notice_->setObjectName(QStringLiteral("recordingNotice"));
  close_->setProperty("cancelAction", true);
  close_separator_ = new QFrame(toolbar_panel_);
  close_separator_->setObjectName(QStringLiteral("recordingCancelSeparator"));
  close_separator_->setProperty("toolbarSeparator", true);
  close_separator_->setFrameShape(QFrame::VLine);
  close_separator_->setFrameShadow(QFrame::Plain);
  close_separator_->setFixedSize(toolbar_style::separator_width, toolbar_style::separator_height);
  share_ = make_share_button(toolbar_panel_);
  share_separator_ = cast_separator(toolbar_panel_);
  record_separator_ = cast_separator(toolbar_panel_);
  action_->setToolTip(action_->accessibleName());
  action_->setStyleSheet("QToolButton {background:#D32F2F; color:white;}"
                         "QToolButton:hover {background:#E13D3D;}"
                         "QToolButton:pressed {background:#A72424;}"
                         "QToolButton:disabled {background:#A09D96;}");
  layout->addWidget(share_);
  layout->addWidget(share_separator_);
  layout->addWidget(mode_);
  layout->addWidget(audio_);
  layout->addWidget(record_separator_);
  layout->addWidget(action_);
  layout->addWidget(close_separator_);
  //% "Waiting"
  waiting_ = new QLabel(qtTrId("recording.starting"), toolbar_panel_);
  waiting_->setObjectName(QStringLiteral("recordingWaiting"));
  waiting_->setAlignment(Qt::AlignCenter);
  waiting_->setMinimumWidth(58);
  waiting_->setAttribute(Qt::WA_TransparentForMouseEvents);
  layout->addWidget(waiting_);
  layout->addWidget(close_);
  summary_->setAlignment(Qt::AlignHCenter);
  notice_->setAlignment(Qt::AlignHCenter);
  notice_->setWordWrap(true);
  notice_->setAttribute(Qt::WA_TransparentForMouseEvents);
  stack->addWidget(summary_);
  stack->addWidget(notice_);
  QWidget::setTabOrder(share_, mode_);
  QWidget::setTabOrder(mode_, audio_);
  QWidget::setTabOrder(audio_, action_);
  QWidget::setTabOrder(action_, close_);
  hud_ = std::make_unique<Hud>();
  hud_->grip->origin = [this] { return hud_->requested_frame.topLeft(); };
  hud_->grip->moved = [this](QPoint position) { move_hud(position); };
  hud_->audio_window.requested = [this](const auto& request) { request_audio(request); };
  menu_deactivation_.setSingleShot(true);
  QObject::connect(&menu_deactivation_, &QTimer::timeout, toolbar_, [this] { dismiss_toolbar_menu(); });
  qApp->installEventFilter(new RecordingInputRouter(toolbar_, [this](QObject* watched, QEvent* event) {
    return route_toolbar_input(watched, event);
  }));
  QObject::connect(share_, &QToolButton::clicked, toolbar_, [this] {
    if (can_start(true)) start_recording(*session_.state().cast_capability_query, true);
  });
  QObject::connect(action_, &QToolButton::pressed, toolbar_, [this, action] {
    toggle(action->pressed_at());
  });
  QObject::connect(hud_->stop, &QToolButton::pressed, toolbar_, [this] {
    const bool return_focus = recording() && hud_->stop->pressed_with_mouse() && !selection_suspended();
    toggle(hud_->stop->pressed_at());
    if (return_focus && activation_) activation_->release_overlay_input(true);
  });
  QObject::connect(hud_->pause, &QToolButton::pressed, toolbar_, [this] {
    const auto& state = session_.state();
    if (state.capabilities.pause) session_.set_paused(!state.paused, hud_->pause->pressed_at());
  });
  QObject::connect(close_, &QToolButton::clicked, toolbar_, [this, close_timestamp] {
    if (selecting()) session_.dismiss();
    else toggle(close_timestamp->pressed_at());
  });
  mode_->set_commit_guard([this] {
    return selecting() && !selection_suspended() && session_.state().selection && refresh_selected_screen();
  });
  QObject::connect(mode_, &QComboBox::currentIndexChanged, toolbar_, [this](int index) {
    if (!mode_available(index)) {
      const QSignalBlocker block(mode_);
      mode_->setCurrentIndex(format_.range == RecordingRange::hdr ? 0 : 1);
      return;
    }
    format_.range = index == 0 ? RecordingRange::hdr : RecordingRange::sdr;
    session_.set_format(format_);
  });
  QObject::connect(mode_, &QComboBox::activated, toolbar_, [this](int index) {
    if (index != mode_->currentIndex() || !mode_available(index)) return;
    preferred_range_ = format_.range;
    if (range_confirmed_) range_confirmed_(format_.range);
  });
  QObject::connect(&timer_, &QTimer::timeout, toolbar_, [this] { update_timer(); });
  startup_.setSingleShot(true);
  startup_.setTimerType(Qt::PreciseTimer);
  QObject::connect(&startup_, &QTimer::timeout, toolbar_, [this] {
    session_.stop(RecordingStopReason::startup_timeout, startup_deadline_);
  });
  save_indicator_.setSingleShot(true);
  save_indicator_.setTimerType(Qt::PreciseTimer);
  QObject::connect(&save_indicator_, &QTimer::timeout, toolbar_, [this] {
    if (session_.state().phase == RecordingPhase::saving) update(session_.state());
  });
}

RecordingOverlay::~RecordingOverlay() {
  // Surface hides during teardown must not re-enter the selection UI.
  if (selected_) selected_->dragging = false;
  {
    const std::scoped_lock lock(catalog_dispatch_->mutex);
    catalog_dispatch_->context = nullptr;
  }
  if (cast_) cast_->shutdown();
  clear_initial_selection();
  dismiss_toolbar_menu();
  hide_hud();
  release_protection();
  update_surfaces(false, false, false);
  clear_window_registration();
  delete toolbar_;
  feedback_.set_recording_active(false);
}

void RecordingOverlay::activate(QWidget& window) {
  overlay_has_focus_ = true;
  if (activation_) activation_->activate(window);
  else window.activateWindow();
}

DisplayDynamicRange RecordingScreen::range_from_current_edr(double edr) {
  if (!std::isfinite(edr) || edr < 1.) return DisplayDynamicRange::unknown;
  return edr == 1. ? DisplayDynamicRange::sdr : DisplayDynamicRange::hdr;
}

void RecordingOverlay::set_range_confirmed_handler(std::function<void(RecordingRange)> handler) {
  range_confirmed_ = std::move(handler);
}

bool RecordingOverlay::mode_available(int row) const {
  return selecting() && !selection_suspended() && selected_ && selected_->valid &&
      selected_->target.screen && session_.state().selection &&
      (row == 1 || (row == 0 && selected_->target.display.dynamic_range != DisplayDynamicRange::sdr));
}

void RecordingOverlay::apply_target_range(DisplayDynamicRange range) {
  const bool sdr_only = range == DisplayDynamicRange::sdr;
  format_.range = sdr_only ? RecordingRange::sdr : preferred_range_.value_or(initial_recording_range);
  const QSignalBlocker block(mode_);
  auto* hdr = static_cast<QStandardItemModel*>(mode_->model())->item(0);
  hdr->setEnabled(!sdr_only);
  hdr->setSelectable(!sdr_only);
  mode_->setCurrentIndex(format_.range == RecordingRange::hdr ? 0 : 1);
}

void RecordingOverlay::open(std::vector<RecordingScreen> screens, const SettingsSnapshot& prefs,
                            RecordingWindowSelectionContext selection_context) {
  if (quitting_ || busy() || screens.empty()) return;
  retry_notice_.clear();
  preferred_range_ = prefs.recording_range;
  apply_target_range(DisplayDynamicRange::unknown);
  apply_settings(prefs);
  for (auto& info : screens) {
    if (info.screen && info.display.capture_size_px.width > 0 && info.display.capture_size_px.height > 0)
      surfaces_.push_back(std::make_unique<Surface>(*this, std::move(info)));
  }
  if (surfaces_.empty()) return;
  selection_context_ = std::move(selection_context);
  ++catalog_generation_;
  if (session_.open()) {
    focus_selection();
    refresh_catalog();
  }
}

bool RecordingOverlay::choosing_initial_area() const {
  return selecting() && !selection_suspended() && !selection_confirmed_;
}

void RecordingOverlay::refresh_catalog() {
  auto* catalog = selection_context_.catalog;
  if (!catalog || !choosing_initial_area() || catalog_operation_) return;
  const bool refresh_native = static_cast<bool>(selection_context_.current_screens);
  const auto current = refresh_native ? selection_context_.current_screens() : std::vector<RecordingScreen>{};
  DisplaySnapshotSet displays{catalog_generation_, {}};
  for (const auto& surface : surfaces_) {
    if (!surface->valid || !surface->target.screen || !surface->isVisible()) continue;
    const auto& target = surface->target;
    const auto match = std::ranges::find_if(current, [&target](const auto& fresh) {
      return fresh.display.id == target.display.id && fresh.screen == target.screen;
    });
    if (refresh_native && (match == current.end() ||
                           match->display.capture_size_px != target.display.capture_size_px)) continue;
    const auto& info = refresh_native ? *match : target;
    auto display = info.display;
    if (info.catalog_frame_points) {
      const auto qt = target.screen->geometry();
      const LogicalRect qt_frame{double(qt.x()), double(qt.y()), double(qt.width()), double(qt.height())};
      // Qt and Quartz use upper-left desktop points here. Wait for their
      // display snapshots and the surface to describe the same topology.
      if (*info.catalog_frame_points != qt_frame || surface->geometry() != qt) continue;
      display.desktop_frame_points = *info.catalog_frame_points;
    }
    displays.displays.push_back(display);
  }
  if (displays.displays.empty()) return;
  const auto session = selection_context_.session;
  const OperationId operation{++next_catalog_operation_.value};
  const auto generation = displays.generation;
  catalog_operation_ = operation;
  if (selection_context_.before_query) selection_context_.before_query();
  catalog->snapshot_windows({session, operation, std::move(displays)},
      [this, weak = std::weak_ptr{catalog_dispatch_}, session, operation, generation](auto result) mutable {
        const auto dispatch = weak.lock();
        if (!dispatch) return;
        // The destructor closes this gate before destroying the Qt context.
        // A queued invoke is then either delivered on the GUI thread or removed with that context.
        const std::scoped_lock lock(dispatch->mutex);
        if (!dispatch->context) return;
        QMetaObject::invokeMethod(dispatch->context,
            [this, session, operation, generation, result = std::move(result)]() mutable {
              accept_catalog(session, operation, generation, std::move(result));
            }, Qt::QueuedConnection);
      });
}

void RecordingOverlay::accept_catalog(SessionId session, OperationId operation,
    DisplayGeneration generation, Result<WindowSnapshot, Error> result) {
  if (!choosing_initial_area() || selection_context_.session != session ||
      catalog_operation_ != operation || catalog_generation_ != generation) return;
  catalog_operation_.reset();
  if (!result) {
    // Cancelling a Mac request retires its callback while its single worker
    // may still be inside Quartz. Allow one retry after the normal query timeout.
    if (!catalog_busy_retried_ && has_reason(result.error(), "metadata_query_busy")) {
      catalog_busy_retried_ = true;
      catalog_refresh_.start(std::chrono::milliseconds{250});
    }
    return;
  }
  if (result.value().session_id != session || result.value().operation_id != operation ||
      result.value().display_generation != generation) return;
  pending_catalog_ = std::make_shared<const WindowSnapshot>(std::move(result.value()));
  install_pending_catalog();
}

void RecordingOverlay::install_pending_catalog() {
  if (!pending_catalog_ || !choosing_initial_area() || initial_owner_) return;
  const auto snapshot = std::exchange(pending_catalog_, {});
  const auto pointer = QCursor::pos();
  Surface* hovered = nullptr;
  for (const auto& surface : surfaces_) {
    if (!surface->valid || !surface->target.screen || !surface->isVisible()) continue;
    surface->set_catalog(snapshot);
    if (surface->geometry().contains(pointer)) hovered = surface.get();
  }
  if (hovered) hovered->refresh_hover(hovered->mapFromGlobal(pointer));
}

void RecordingOverlay::cancel_catalog() {
  catalog_refresh_.stop();
  catalog_busy_retried_ = false;
  pending_catalog_.reset();
  const auto operation = std::exchange(catalog_operation_, {});
  if (operation && selection_context_.catalog)
    selection_context_.catalog->cancel(selection_context_.session, *operation);
}

void RecordingOverlay::clear_initial_selection() {
  if (auto* surface = std::exchange(initial_owner_, nullptr)) surface->cancel_initial_press();
  for (const auto& surface : surfaces_) surface->set_catalog({});
  cancel_catalog();
}

void RecordingOverlay::catalog_topology_changed() {
  if (!choosing_initial_area()) return;
  ++catalog_generation_;
  clear_initial_selection();
  if (selection_context_.catalog) catalog_refresh_.start(0);
}

void RecordingOverlay::apply_settings(const SettingsSnapshot& settings) {
  save_folder_ = settings.default_save_folder;
  format_ = {format_.range, settings.recording_sdr_gamut, settings.recording_chroma,
             settings.recording_frame_rate, settings.recording_quality,
             settings.pq_diffuse_white};
  const QSignalBlocker block_mode(mode_);
  mode_->setItemText(1, range_label(format_.sdr_gamut));
  mode_->updateGeometry();
  session_.set_preferences(format_, settings.cast_preference, settings.cast_frame_rate);
}

void RecordingOverlay::drag(
    Surface& surface, QPoint anchor, QPoint current, bool completed, bool begin) {
  const auto size = surface.target.display.capture_size_px;
  const PixelRect bounds{0, 0, size.width, size.height};
  const auto a = surface.pixels(anchor);
  const auto b = surface.pixels(current);
  const auto area = surface.adjustment
      ? SelectionModel::adjust({0, surface.before_drag}, *surface.adjustment, a, b, bounds).desktop_rect
      : SelectionModel::normalize_drag(a, b, bounds);
  if (begin || selected_ != &surface) toolbar_anchor_.reset();
  set_selection(surface, area, completed);
  if (completed && !selection_suspended() && toolbar_->isVisible()) focus_selection();
}

void RecordingOverlay::set_selection(Surface& surface, PixelRect area, bool completed) {
  if (completed && !area.empty() && !selection_confirmed_) {
    selection_confirmed_ = true;
    clear_initial_selection();
  }
  if (selected_ != &surface || !completed || surface.area != area) dismiss_toolbar_menu();
  const auto& previous = session_.state().selection;
  const bool resizing = selected_ == &surface && surface.valid && surface.adjustment &&
      !surface.before_drag.empty() && (!previous ||
          (previous->display.id == surface.target.display.id && previous->generation == surface.target.generation));
  if (selected_ && selected_ != &surface) {
    selected_->area = {};
    selected_->QWidget::update();
  }
  selected_ = &surface;
  surface.area = area;
  surface.QWidget::update();
  std::optional<RecordingSelection> selection;
  if (completed && !area.empty()) {
    const auto scope = session_.state().audio_scope;
    if (!refresh_selected_screen()) {
      if (resizing && session_.state().audio_scope == scope && !session_.state().selection)
        session_.select({}, format_);
      return;
    }
    apply_target_range(surface.target.display.dynamic_range);
    selection = RecordingSelection{surface.target.display, surface.target.generation, area};
  }
  using Edit = RecordingSession::Edit;
  const auto edit = !resizing ? Edit::replace : (completed ? Edit::resized : Edit::resizing);
  session_.select(selection, format_, edit);
  if ((!completed || area.empty()) && (!resizing || !session_.state().selection)) toolbar_->hide();
}

std::function<void()> RecordingOverlay::prepare_panel_request(
    std::function<void()> open, std::function<void()> resume_settings) {
  const auto revision = shortcut_revision_;
  if (!busy()) {
    return [this, revision, open = std::move(open)] {
      if (shortcut_revision_ == revision) open();
    };
  }
  if (selecting() && settings_active_) {
    return [this, revision, resume_settings = std::move(resume_settings)] {
      if (shortcut_revision_ == revision) resume_settings();
    };
  }
  return {};
}

std::function<void()> RecordingOverlay::prepare_hotkey(RecordingClock::time_point at,
    std::function<void()> open, std::function<void()> resume_settings) {
  return prepare_hotkey(at, std::move(open), std::move(resume_settings), {});
}

std::function<void()> RecordingOverlay::prepare_hotkey(HotkeyClock::time_point pressed,
    std::function<void()> open, std::function<void()> resume_settings) {
  return prepare_hotkey(RecordingClock::now(), std::move(open), std::move(resume_settings), pressed);
}

std::function<void()> RecordingOverlay::prepare_hotkey(RecordingClock::time_point at,
    std::function<void()> open, std::function<void()> resume_settings,
    std::optional<HotkeyClock::time_point> pressed) {
  const auto& state = session_.state();
  // A Carbon callback can arrive after its originating phase has ended.
  const bool delayed_stop = pressed && state.phase == RecordingPhase::saving &&
      *pressed < shortcut_phase_entered_at_;
  if (state.phase == RecordingPhase::starting || state.phase == RecordingPhase::recording || delayed_stop) {
    if (pressed) {
      if (*pressed < shortcut_attempt_started_at_.uptime) return {};
      // Map within this attempt's awake segment. A callback after wake must
      // still give a pre-sleep press its original recording cutoff.
      at = shortcut_attempt_started_at_.timeline +
          std::chrono::duration_cast<RecordingClock::duration>(
              *pressed - shortcut_attempt_started_at_.uptime);
    }
    return [this, at, attempt = state.attempt] {
      // A stop received before Saving still belongs to this attempt. The
      // session accepts it during Saving only if it advances the cutoff.
      if (session_.state().attempt == attempt) session_.stop(RecordingStopReason::user, at);
    };
  }
  if (pressed && *pressed < shortcut_phase_entered_at_) return {};
  if (selecting() && !settings_active_) {
    if (!can_start()) return {};
    return [this, revision = shortcut_revision_, query = *state.capability_query] {
      if (shortcut_revision_ == revision && session_.state().capability_query == query)
        start_recording(query);
    };
  }
  return prepare_panel_request(std::move(open), std::move(resume_settings));
}

bool RecordingOverlay::can_start(bool share) const {
  const auto& state = session_.state();
  return !retiring_cast_ && selecting() && !selection_suspended() && selected_ && selected_->valid &&
      (share ? state.cast_resolved && state.cast_capability_query : state.resolved && state.capability_query);
}

void RecordingOverlay::request_audio(const RecordingAudioAction& request) {
  const auto& state = session_.state();
  if (request.scope != state.audio_scope || request.phase != state.phase ||
      (selecting() && (selection_suspended() || !refresh_selected_screen()))) return;
  const auto& lane = state.sources[static_cast<std::size_t>(request.source)];
  if (request.scope != state.audio_scope || request.generation != lane.generation ||
      request.enable == (lane.desired || lane.retry_selected)) return;
  session_.set_audio_enabled(request.source, request.enable, RecordingClock::now());
}

void RecordingOverlay::toggle(RecordingClock::time_point at) {
  if (selecting()) {
    if (can_start()) start_recording(*session_.state().capability_query);
  } else {
    session_.stop(RecordingStopReason::user, at);
  }
}

void RecordingOverlay::start_recording(OperationId query, bool share) {
  const auto& state = session_.state();
  if (!can_start(share) || !refresh_selected_screen() || !can_start(share) ||
      (share ? state.cast_capability_query : state.capability_query) != query) return;
  const auto dir = QDir(QString::fromStdString(save_folder_))
      .filePath(QString::fromLatin1(recording_subdirectory));
  if (!share && dir.isEmpty()) return;
  dismiss_toolbar_menu();
  hud_->manual_offset.reset();
  toolbar_anchor_ = QPoint(toolbar_panel_frame_.center().x(), toolbar_panel_frame_.top()) - selected_->pos();
  feedback_anchor_ = SaveSuccessFeedback::capture(toolbar_);
  retry_notice_.clear();
  starting_with_full_chroma_ = !share && state.resolved->chroma == RecordingChroma::yuv444;
  startup_deadline_ = RecordingClock::now() + recording_first_frame_timeout;
  startup_.start(recording_first_frame_timeout);
  if (share) {
    cast_ = std::make_unique<CastHost>(windows_, activation_);
    cast_->set_diagnostics(cast_diagnostics_);
    cast_ready_ = false;
    cast_failure_.clear();
    cast_->audio_requested = [this](const auto& action) { request_audio(action); };
    cast_->ready = [this] { cast_ready_ = true; session_.cast_ready(); };
    cast_->stop = [this, scope = state.audio_scope](bool failed) {
      if (!cast_ || session_.state().audio_scope != scope) return;
      if (failed) {
        cast_failure_ = cast_->failure();
        retry_notice_ = cast_failure_ == "cast_network"
            ? /*% "Could not share. Check local network access and try again." */ qtTrId("cast.host.network_error")
            : recording_failure_message({{ErrorCode::capture_failed, "Cast", Retryability::after_user_action,
                {{"reason", cast_failure_.toStdString()}}}, {}});
      }
      session_.stop(failed ? RecordingStopReason::interrupted : RecordingStopReason::user, RecordingClock::now());
    };
  }
  if (!session_.start(share ? std::string{} : dir.toStdString(), startup_deadline_, query,
                      share ? cast_->source : nullptr)) {
    startup_.stop();
    cast_.reset();
  }
}

void RecordingOverlay::border_lost(RecordingClock::time_point at) {
  if (border_) {
    border_->setProperty(recording_border_lost_property, true);
    border_->QWidget::update();
  }
  // A movie can tolerate losing just the decorative border. Sharing cannot
  // continue once the native adapter loses the protection of a fixed window.
  if (cast_ && !cast_->source->closed()) {
    cast_failure_ = QStringLiteral("cast_protection");
    // Native notifications can be nested in show() or registration. Seal the
    // original media gate now, then let the native caller leave its stack.
    const auto scope = interrupt_route()->interrupt(at);
    QTimer::singleShot(0, toolbar_, [this, scope, at] {
      interrupt(scope, at, RecordingStopReason::interrupted);
    });
  }
}

void RecordingOverlay::interrupt(RecordingClock::time_point at, RecordingStopReason reason) {
  interrupt(session_.state().audio_scope, at, reason);
}

void RecordingOverlay::interrupt(RecordingAudioScope scope, RecordingClock::time_point at,
                                 RecordingStopReason reason) {
  if (!scope || scope != session_.state().audio_scope) return;
  session_.interrupt(scope, reason, at);
}

bool RecordingOverlay::refresh_selected_screen() {
  if (!selected_ || !selected_->valid || !selected_->target.screen) return false;
  // A display notification can trail the native change. Never carry a user
  // action over to a newly resolved target, even with a synchronous backend.
  const auto revision = shortcut_revision_;
  if (selection_context_.current_screens)
    update_displays(selection_context_.current_screens(), RecordingClock::now());
  else
    reconcile_target_range();
  return selected_ && selected_->valid && revision == shortcut_revision_;
}

void RecordingOverlay::reconcile_target_range() {
  const auto& selection = session_.state().selection;
  if (!selecting() || !selected_ || !selected_->valid || selected_->dragging || !selection) return;
  const auto range = selected_->target.display.dynamic_range;
  if (selection->display.dynamic_range == range) return;
  dismiss_toolbar_menu();
  auto updated = *selection;
  updated.display.dynamic_range = range;
  apply_target_range(range);
  session_.select(updated, format_);
}

void RecordingOverlay::update_displays(std::span<const RecordingScreen> current, RecordingClock::time_point at) {
  Surface* invalid_selection = nullptr;
  bool topology_changed = false;
  for (const auto& surface : surfaces_) {
    if (!surface->valid) continue;
    const auto match = std::ranges::find_if(current, [&](const auto& screen) {
      return screen.display.id == surface->target.display.id && screen.screen == surface->target.screen;
    });
    if (match == current.end()) {
      if (surface.get() == selected_) invalid_selection = selected_;
      else surface->invalidate(at);
      continue;
    }
    const bool size_changed = match->display.capture_size_px != surface->target.display.capture_size_px ||
        match->native_mode_size_px != surface->target.native_mode_size_px;
    auto& target = surface->target;
    topology_changed |= size_changed ||
        match->display.desktop_frame_points != target.display.desktop_frame_points ||
        match->display.point_pixel_scale != target.display.point_pixel_scale ||
        match->catalog_frame_points != target.catalog_frame_points;
    target.catalog_frame_points = match->catalog_frame_points;
    target.display.dynamic_range = match->display.dynamic_range;
    if (!selected_) {
      target.display.desktop_frame_points = match->display.desktop_frame_points;
      target.display.point_pixel_scale = match->display.point_pixel_scale;
    }
    if (!size_changed) continue;
    if (surface.get() == selected_) {
      invalid_selection = selected_;
    } else {
      surface->target.display.capture_size_px = match->display.capture_size_px;
      surface->target.display.point_pixel_scale = match->display.point_pixel_scale;
      surface->target.native_mode_size_px = match->native_mode_size_px;
    }
  }
  if (invalid_selection) invalid_selection->invalidate(at);
  else reconcile_target_range();
  if (selecting() && selection_context_.catalog && !selection_confirmed_) {
    for (const auto& screen : current) {
      if (!screen.screen || screen.display.capture_size_px.width <= 0 ||
          screen.display.capture_size_px.height <= 0) continue;
      const auto existing = std::ranges::find_if(surfaces_, [&](const auto& surface) {
        return surface->valid && surface->target.display.id == screen.display.id;
      });
      if (existing != surfaces_.end()) continue;
      auto& added = surfaces_.emplace_back(std::make_unique<Surface>(*this, screen));
      added->setVisible(!selection_suspended());
      topology_changed = true;
    }
  }
  if (topology_changed) catalog_topology_changed();
}

void RecordingOverlay::set_settings_active(bool active) {
  if (settings_active_ == active) return;
  settings_active_ = active;
  if (active) clear_initial_selection();
  if (selecting()) shortcut_phase_entered_at_ = hotkey_clock_().uptime;
  ++shortcut_revision_;
  update_selection_suspension();
  if (!active) refresh_catalog();
}

bool RecordingOverlay::selection_suspended() const {
  return settings_active_;
}

void RecordingOverlay::update_selection_suspension() {
  const auto phase = session_.state().phase;
  if (phase == RecordingPhase::idle || phase == RecordingPhase::recording) return;
  const bool needs_focus = !selection_suspended() && selecting() && !toolbar_anchor_;
  update(session_.state());
  if (needs_focus) focus_selection();
}

void RecordingOverlay::focus_selection() {
  if (selection_suspended() || !selecting()) return;
  if (toolbar_->isVisible()) {
    activate(*toolbar_);
    (action_->isEnabled() ? static_cast<QWidget*>(action_) : mode_)->setFocus(Qt::OtherFocusReason);
    return;
  }
  const auto valid = [](const auto& surface) { return surface->valid && surface->isVisible(); };
  auto target = std::ranges::find_if(surfaces_, [&](const auto& surface) {
    return valid(surface) && surface->geometry().contains(QCursor::pos());
  });
  if (target == surfaces_.end()) target = std::ranges::find_if(surfaces_, valid);
  if (target != surfaces_.end()) {
    activate(**target);
    (*target)->setFocus();
  }
}

void RecordingOverlay::quit(RecordingClock::time_point at, std::function<void()> ready) {
  if (quitting_) return;
  quitting_ = true;
  session_.finish_before_quit([this, ready = std::move(ready)]() mutable {
    wait_for_cast_drain(std::move(ready));
  }, at);
}

void RecordingOverlay::wait_for_cast_drain(std::function<void()> ready) {
  if (!cast_busy() && (!retiring_cast_ || !retiring_cast_->process_running()) &&
      (!cast_ || !cast_->process_running())) {
    if (ready) ready();
    return;
  }
  QTimer::singleShot(25, toolbar_, [this, ready = std::move(ready)]() mutable {
    wait_for_cast_drain(std::move(ready));
  });
}

void RecordingOverlay::retire_cast() {
  if (!retiring_cast_) return;
  if (retiring_cast_->process_running()) {
    QTimer::singleShot(25, toolbar_, [this] { retire_cast(); });
    return;
  }
  retiring_cast_.reset();
  if (selecting()) update(session_.state());
}

bool RecordingOverlay::busy(std::optional<HotkeyClock::time_point> pressed) const {
  return session_.busy() || retiring_cast_ || (pressed && *pressed < shortcut_phase_entered_at_);
}
bool RecordingOverlay::selecting() const { return session_.state().phase == RecordingPhase::selecting; }
bool RecordingOverlay::recording() const { return session_.state().phase == RecordingPhase::recording; }

void RecordingOverlay::update_selection_feedback(const RecordingSessionState& state) {
  const bool selecting = state.phase == RecordingPhase::selecting;
  if (!selecting || !state.selection || !selected_ || selected_->dragging || !selected_->valid ||
      state.selection != summary_selection_ || format_ != summary_format_) {
    summary_selection_.reset();
    summary_fallback_ = false;
  }
}

void RecordingOverlay::update(const RecordingSessionState& state) {
  update_selection_feedback(state);
  const bool selecting = state.phase == RecordingPhase::selecting;
  const bool retry = selecting && shortcut_phase_ != state.phase && state.selection;
  // open() and start() notify before showing the surfaces or starting the
  // recorder. A failed attempt returns to selection, where retry hides it again.
  if (shortcut_phase_ != state.phase)
    feedback_.set_recording_active(state.phase != RecordingPhase::idle && !retry);
  const auto target = state.selection ? std::optional{state.selection->display.id} : std::nullopt;
  const auto range = state.selection ? state.selection->display.dynamic_range : DisplayDynamicRange::unknown;
  const std::array generations{state.sources[0].generation, state.sources[1].generation};
  const std::array sequences{state.sources[0].sequence, state.sources[1].sequence};
  const auto previous = std::exchange(audio_sequences_, sequences);
  const RecordingAudioSelection retained{state.sources[0].retry_selected, state.sources[1].retry_selected};
  if (shortcut_phase_ != state.phase ||
      (selecting && (shortcut_sources_ != generations || shortcut_intent_ != retained ||
                     shortcut_target_ != target || shortcut_display_range_ != range ||
                     shortcut_range_ != format_.range))) {
    shortcut_phase_ = state.phase;
    shortcut_sources_ = generations;
    shortcut_intent_ = retained;
    shortcut_target_ = target;
    shortcut_display_range_ = range;
    shortcut_range_ = format_.range;
    const auto sample = hotkey_clock_();
    shortcut_phase_entered_at_ = sample.uptime;
    if (state.phase == RecordingPhase::starting) shortcut_attempt_started_at_ = sample;
    ++shortcut_revision_;
  } else if (selecting && sequences != previous && !selection_suspended() &&
             selected_ && selected_->valid && audio_->isVisible()) {
    // Only an input notification advances the sequence within this scope and
    // generation. Do not reposition or register a native panel per sample.
    audio_->display(state, selected_->palette().color(QPalette::Window).lightness() < 128);
    return;
  }
  const bool starting = state.phase == RecordingPhase::starting;
  const bool recording = state.phase == RecordingPhase::recording;
  const bool saving = state.phase == RecordingPhase::saving;
  if (held_protection_ && std::ranges::any_of(state.protection, [this](const auto& protection) {
        return protection.generation == held_protection_->generation && protection.drained;
      })) {
    release_protection();
  }
  if (!selecting && !starting && overlay_has_focus_) {
    overlay_has_focus_ = false;
    if (!selection_suspended() && activation_) activation_->release_overlay_input();
  }
  if (!starting) { startup_.stop(); was_starting_ = false; }
  if (!recording) {
    timer_.stop();
    hide_hud();
    // A failed protection attempt has no drain event. Retire the movie-only
    // grip before a retry can start sharing from the same selection.
    if (windows_ && !held_protection_ && (retry || saving))
      windows_->set_window(RecordingWindowRole::grip, nullptr);
    if (windows_ && !held_protection_ && !state.capabilities.window_protection) {
      windows_->set_window(RecordingWindowRole::timer, nullptr);
      windows_->set_window(RecordingWindowRole::stop, nullptr);
      windows_->set_window(RecordingWindowRole::pause, nullptr);
      windows_->set_window(RecordingWindowRole::audio, nullptr);
    }
  }
  if (!saving) save_indicator_.stop();
  if (cast_ && (saving || selecting || state.phase == RecordingPhase::idle)) {
    cast_->shutdown();
    if (!saving) {
      if (cast_->process_running()) {
        retiring_cast_ = std::move(cast_);
        QTimer::singleShot(25, toolbar_, [this] { retire_cast(); });
      } else {
        cast_.reset();
      }
    }
  }
  if (state.phase == RecordingPhase::idle) {
    clear_initial_selection();
    selection_context_ = {};
    selection_confirmed_ = false;
    toolbar_->hide();
    update_surfaces(false, false, false);
    clear_window_registration();
    // Mouse/key dispatch can still be on a Surface's stack.
    for (auto& surface : surfaces_) {
      surface->valid = false;
      if (surface->target.screen) QObject::disconnect(surface->target.screen, nullptr, surface.get(), nullptr);
      QObject::disconnect(qApp, nullptr, surface.get(), nullptr);
      surface.release()->deleteLater();
    }
    surfaces_.clear();
    selected_ = nullptr;
    toolbar_anchor_.reset();
    shortcut_phase_entered_at_ = hotkey_clock_().uptime;
    return;
  }
  if (retry && selected_ && selected_->valid && !refresh_selected_screen()) return;
  if (selection_suspended() && (selecting || starting || saving)) {
    overlay_has_focus_ = false;
    was_starting_ = false;
    toolbar_->hide();
    save_indicator_.stop();
    update_surfaces(false, starting, false);
    return;
  }
  if (selecting && selected_ && !selected_->valid) {
    toolbar_->hide();
    update_surfaces(false, false, false);
    QTimer::singleShot(0, toolbar_, [this, scope = state.audio_scope] {
      if (session_.state().audio_scope == scope && this->selecting() && selected_ && !selected_->valid)
        session_.dismiss();
    });
    return;
  }
  const auto& resolved = state.resolved ? state.resolved : state.cast_resolved;
  if (resolved && selected_ && selected_->area != resolved->selection.local_pixels) {
    selected_->area = resolved->selection.local_pixels;
    selected_->QWidget::update();
  }
  update_surfaces(selecting, starting, recording);
  if (!selected_) {
    toolbar_->hide();
    return;
  }
  if (saving) {
    toolbar_->hide();
    if (cast_) return;
    hud_->show_recording_widgets(false, false);
    //% "Saving recording…"
    hud_->notice->setText(qtTrId("recording.saving"));
    style_recording_notice(*hud_->notice, selected_->palette(), false);
    const auto now = RecordingClock::now();
    const bool ready = state.show_saving_at(now);
    hud_->notice->setVisible(ready);
    hud_->setVisible(ready && place_toolbar());
    save_indicator_.stop();
    if (!ready && state.stop && state.stop_cutoff_installed) {
      save_indicator_.start(std::chrono::ceil<std::chrono::milliseconds>(
          state.stop->at + recording_saving_hint_delay - now));
    }
    return;
  }
  if (!selected_->valid || !selected_->target.screen) {
    toolbar_->hide();
    hide_hud();
    return;
  }
  if (recording) {
    toolbar_->hide();
    if (cast_) {
      if (!border_protection_ready(state)) {
        border_lost(RecordingClock::now());
        return;
      }
      cast_->update_session(state, selected_->target.screen,
                            selected_->points(selected_->area).translated(selected_->pos()));
    } else {
      update_recording_hud(state);
    }
    return;
  }
  if (selecting && (selected_->dragging || selected_->area.empty())) {
    toolbar_->hide();
    return;
  }
  const bool restore_selection_focus = selecting && toolbar_anchor_.has_value();
  if (restore_selection_focus) toolbar_anchor_.reset();
  const bool focus_starting_toolbar = starting && !was_starting_;
  const auto size = selected_->area;
  QString caption = QStringLiteral("%1 × %2").arg(size.width).arg(size.height);
  if (state.resolved) {
    const auto& format = state.resolved->format;
    QString quality;
    switch (format.quality) {
      case RecordingQuality::low:
        //% "Low"
        quality = qtTrId("recording.quality_low"); break;
      case RecordingQuality::medium:
        //% "Medium"
        quality = qtTrId("recording.quality_medium"); break;
      case RecordingQuality::high:
        //% "High"
        quality = qtTrId("recording.quality_high"); break;
    }
    caption += /*% "  ·  Recording  %1  ·  %2  ·  %3 fps" */ qtTrId("recording.video_summary")
        .arg(state.resolved->chroma == RecordingChroma::yuv444 ? QStringLiteral("4:4:4") : QStringLiteral("4:2:0"),
             quality).arg(static_cast<int>(format.frame_rate));
  }
  if (state.resolved || !summary_selection_) summary_->setText(caption);
  if (selecting) {
    summary_selection_ = state.selection;
    summary_format_ = format_;
    if (state.resolved) summary_fallback_ = state.resolved->fallback.has_value();
  }
  summary_->setVisible(selecting);
  mode_->setVisible(selecting);
  audio_->setVisible(selecting);
  if (selecting) audio_->display(state, selected_->palette().color(QPalette::Window).lightness() < 128);
  close_->setVisible(selecting || starting);
  close_separator_->setVisible(selecting);
  waiting_->setVisible(starting && !state.startup_wait_expired);
  share_->setVisible(selecting);
  share_->setEnabled(can_start(true));
  if (selecting) {
    const auto& cast = state.cast_resolved;
    auto description = share_->accessibleName();
    if (cast && cast->cast_settings) {
      const auto& options = *cast->cast_settings;
      description += QStringLiteral("\n%1  ·  %2  ·  4:2:0  ·  %3 fps")
          .arg(options.preference == CastPreference::quality ? qtTrId("settings.cast.quality")
                                                            : qtTrId("settings.cast.smooth"),
               cast->format.range == RecordingRange::hdr ? qtTrId("recording.hdr")
                                                          : range_label(RecordingSdrGamut::bt709))
          .arg(static_cast<int>(options.frame_rate));
    } else if (state.cast_capability_error) {
      description += QLatin1Char('\n') + error_label(*state.cast_capability_error);
    }
    share_->setToolTip(description);
    share_->setAccessibleDescription(description);
  }
  share_separator_->setVisible(selecting);
  record_separator_->setVisible(selecting);
  action_->setVisible(selecting);
  action_->setEnabled(can_start());
  QStringList messages;
  bool notice_error = false;
  if (starting && state.startup_wait_expired) {
    //% "Timed out waiting for the first frame. Try recording again."
    messages << qtTrId("recording.first_frame_timeout");
    notice_error = true;
  } else if (selecting) {
    if (state.capability_error) messages << error_label(*state.capability_error);
    if (state.cast_capability_error) {
      //% "Sharing unavailable. %1"
      messages << qtTrId("cast.host.unavailable")
                      .arg(error_label(*state.cast_capability_error));
    }
    if (messages.isEmpty() && !retry_notice_.isEmpty()) messages << retry_notice_;
    notice_error = !messages.isEmpty();
    if (messages.isEmpty() && summary_fallback_) {
      //% "4:4:4 unavailable for this recording"
      messages << qtTrId("recording.chroma_fallback");
    }
  }
  notice_->setVisible(!messages.isEmpty());
  notice_->setText(messages.join(QLatin1Char('\n')));
  style_recording_notice(*notice_, selected_->palette(), notice_error);
  if (!place_toolbar()) return;
  if (windows_ && state.capabilities.window_protection && !held_protection_)
    windows_->set_window(RecordingWindowRole::toolbar, toolbar_, selected_->target.display.id);
  toolbar_->show();
  if (restore_selection_focus) focus_selection();
  if (focus_starting_toolbar) {
    activate(*toolbar_);
    close_->setFocus(Qt::OtherFocusReason);
  }
  was_starting_ = starting;
  if (focus_starting_toolbar && state.capabilities.window_protection) prepare_protection(state);
}

void RecordingOverlay::update_surfaces(bool selecting, bool starting, bool recording) {
  const bool showing_border = windows_ && selected_ && selected_->valid && selected_->target.screen &&
      (starting || recording);
  if (!showing_border && border_) {
    if (!held_protection_) windows_->set_window(RecordingWindowRole::border, nullptr);
    border_->hide();
    if (!held_protection_) border_.reset();
  }

  QWidget* selection_window = nullptr;
  for (const auto& surface : surfaces_) {
    const bool target = surface.get() == selected_ && surface->valid && surface->target.screen;
    const bool handing_off = target && showing_border && starting;
    if (handing_off && !surface->handing_off) {
      windows_->begin_selection_handoff(*surface);
      surface->handing_off = true;
      surface->repaint();
    }
    if (!starting && surface->handing_off && !held_protection_) {
      windows_->set_window(RecordingWindowRole::selection, nullptr);
      if (!selecting) surface->hide();
      windows_->end_selection_handoff(*surface);
      surface->handing_off = false;
      surface->QWidget::update();
    }
    if (surface->valid && surface->target.screen) {
      surface->mark_only(!windows_ && target && (starting || recording));
      surface->setVisible(selecting || handing_off || (!windows_ && target && (starting || recording)));
    }
    if (target && surface->isVisible() && (handing_off || selecting))
      selection_window = surface.get();
  }

  if (!windows_) return;
  if (!held_protection_)
    windows_->set_window(RecordingWindowRole::selection, selection_window,
                         selection_window ? selected_->target.display.id : DisplayId{});
  if (showing_border && !border_) {
    border_ = std::make_unique<Border>(*selected_, windows_->can_exclude_border());
    border_->setProperty("sharing", bool(cast_));
    if (activation_) activation_->prepare_overlay(*border_);
    move_border(selected_->target.screen->geometry());
    windows_->set_window(RecordingWindowRole::border, border_.get(), selected_->target.display.id);
  }
  if (showing_border && (starting || recording))
    border_->setVisible(border_protection_ready(session_.state()));
}

bool RecordingOverlay::border_protection_ready(const RecordingSessionState& state) const {
  return !state.capabilities.window_protection ||
      (held_protection_ && std::ranges::any_of(state.protection, [this](const auto& protection) {
        return protection.generation == held_protection_->generation && protection.ready && !protection.drained;
      }));
}

bool RecordingOverlay::route_toolbar_input(QObject* watched, QEvent* event) {
  if (toolbar_menu_) {
    if (event->type() == QEvent::WindowDeactivate && watched == toolbar_) {
      // Closing a focused list during AppKit's key-window transfer can give
      // the old panel the keyboard again before the new panel takes it.
      menu_deactivation_.start(0);
    } else if (event->type() == QEvent::Hide && watched == toolbar_) {
      dismiss_toolbar_menu();
    } else if (event->type() == QEvent::FocusIn) {
      const auto reason = static_cast<QFocusEvent*>(event)->reason();
      auto* target = qobject_cast<QWidget*>(watched);
      if ((reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason) &&
          target && target != toolbar_menu_ && !toolbar_menu_->isAncestorOf(target)) {
        dismiss_toolbar_menu();
      }
    } else if (event->type() == QEvent::MouseButtonPress ||
               event->type() == QEvent::MouseButtonDblClick) {
      const auto* widget = qobject_cast<QWidget*>(watched);
      const auto* click = static_cast<QMouseEvent*>(event);
      const bool combo_click = widget == mode_ && widget->isEnabled() &&
          click->button() == Qt::LeftButton;
      if (widget && widget != toolbar_menu_ && !toolbar_menu_->isAncestorOf(widget) && !combo_click) {
        dismiss_toolbar_menu();
      }
    }
  }
  if (event->type() != QEvent::KeyPress || selection_suspended() ||
      QApplication::activePopupWidget()) return false;
  auto* key = static_cast<QKeyEvent*>(event);
  if (key->key() != Qt::Key_Escape) return false;
  auto* widget = qobject_cast<QWidget*>(watched);
  if (!widget) return false;
  bool belongs = widget == toolbar_ || toolbar_->isAncestorOf(widget);
  for (const auto& surface : surfaces_)
    belongs = belongs || widget == surface.get() || surface->isAncestorOf(widget);
  if (!belongs) return false;
  const auto phase = session_.state().phase;
  if (phase != RecordingPhase::selecting && phase != RecordingPhase::starting) return false;
  if (!key->isAutoRepeat()) {
    if (toolbar_menu_) dismiss_toolbar_menu();
    else if (phase == RecordingPhase::selecting) session_.dismiss();
    else session_.stop(RecordingStopReason::user, recording_input_time(key->timestamp()));
  }
  key->accept();
  return true;
}

void RecordingOverlay::update_toolbar_menu(ToolbarComboBox& combo, QWidget* menu) {
  if (!menu && open_combo_ != &combo) return;
  // A new opening, including one of the same list, supersedes a queued close.
  menu_deactivation_.stop();
  if (menu) {
    const auto previous = std::exchange(open_combo_, &combo);
    if (!previous) menu_anchor_ = toolbar_panel_frame_.topLeft();
    toolbar_menu_ = menu;
    if (previous && previous != &combo) previous->hidePopup();
    if (!previous && activation_) {
      activation_->watch_outside_menu_clicks([this, host = QPointer(toolbar_)] {
        if (host) dismiss_toolbar_menu();
      });
    }
  } else {
    open_combo_ = nullptr;
    toolbar_menu_ = nullptr;
    if (activation_) activation_->watch_outside_menu_clicks({});
  }
  place_toolbar_host();
}

void RecordingOverlay::dismiss_toolbar_menu() {
  if (open_combo_) open_combo_->hidePopup();
}

void RecordingOverlay::place_toolbar_host() {
  if (!toolbar_panel_frame_.isValid()) return;
  auto host_frame = toolbar_panel_frame_;
  QRect menu_frame;
  if (toolbar_menu_) {
    const auto button_pos = open_combo_->mapTo(toolbar_panel_, QPoint{});
    const QRect button(toolbar_panel_frame_.topLeft() + button_pos, open_combo_->size());
    menu_frame = open_combo_->embedded_popup_frame(button, toolbar_panel_frame_, toolbar_available_);
    host_frame = host_frame.united(menu_frame);
  }
  const auto local = [&host_frame](const QRect& global) {
    return global.translated(-host_frame.topLeft());
  };
  toolbar_panel_->setGeometry(local(toolbar_panel_frame_));
  if (activation_) activation_->set_overlay_geometry(*toolbar_, host_frame);
  else toolbar_->setGeometry(host_frame);
  if (toolbar_menu_) {
    toolbar_menu_->setGeometry(local(menu_frame));
    toolbar_->setMask(QRegion(toolbar_panel_->geometry()) | QRegion(toolbar_menu_->geometry()));
  } else {
    toolbar_->clearMask();
  }
}

void RecordingOverlay::prepare_protection(const RecordingSessionState& state) {
  if (held_protection_ || !state.attempt || protection_attempt_ == state.attempt) return;
  const auto attempt = *state.attempt;
  protection_attempt_ = attempt;
  auto generation = std::optional<RecordingProtectionGeneration>{};
  if (windows_) {
    hud_->elapsed->setText(QStringLiteral("00:00"));
    hud_->elapsed->setMinimumWidth(hud_->elapsed->sizeHint().width());
    hud_->show_recording_widgets(true, state.capabilities.pause, !cast_);
    hud_->notice->hide();
    const auto frame = place_panel(*hud_, *hud_->panel, *hud_->notice, true);
    if (frame.isValid()) {
      place_hud_actions(frame.topLeft());
      const auto display = selected_->target.display.id;
      windows_->set_window(RecordingWindowRole::timer, hud_.get(), display);
      if (!cast_) windows_->set_window(RecordingWindowRole::grip, &hud_->grip_window, display);
      windows_->set_window(RecordingWindowRole::stop, &hud_->stop_window, display);
      windows_->set_window(RecordingWindowRole::pause, &hud_->pause_window, display);
      windows_->set_window(RecordingWindowRole::audio, &hud_->audio_window, display);
      generation = windows_->prepare_attempt(attempt, display);
    }
  }
  if (generation && session_.hold_protection(attempt, *generation)) {
    held_protection_ = HeldProtection{attempt, *generation};
  } else if (generation) {
    windows_->drain_attempt(attempt, *generation);
  }
}

void RecordingOverlay::release_protection() {
  if (!held_protection_) return;
  const auto phase = session_.state().phase;
  const bool active = phase == RecordingPhase::starting || phase == RecordingPhase::recording;
  if (!active) {
    hide_hud();
    toolbar_->hide();
    if (border_) border_->hide();
  }
  windows_->drain_attempt(held_protection_->attempt, held_protection_->generation);
  held_protection_.reset();
  if (!active) clear_window_registration();
}

void RecordingOverlay::clear_window_registration() {
  if (!windows_) return;
  for (const auto role : {RecordingWindowRole::toolbar, RecordingWindowRole::timer, RecordingWindowRole::grip,
                         RecordingWindowRole::stop, RecordingWindowRole::pause, RecordingWindowRole::audio})
    windows_->set_window(role, nullptr);
}

void RecordingOverlay::move_hud(QPoint position) {
  if (!recording() || cast_ || !hud_->grip_window.isVisible() || !selected_ || !selected_->valid ||
      !selected_->target.screen || !hud_->requested_frame.isValid()) return;
  const auto* screen = selected_->target.screen.data();
  const auto available = screen->availableGeometry().intersected(screen->geometry()).adjusted(5, 5, -5, -5);
  if (!available.isValid()) return;
  position = bounded_origin(position, hud_->requested_frame.size(), available);
  hud_->manual_offset = position - selected_->pos();
  if (position == hud_->requested_frame.topLeft()) return;
  const auto attempt = session_.state().attempt;
  const QPointer<Hud> alive(hud_.get());
  const QRect frame(position, hud_->requested_frame.size());
  hud_->requested_frame = frame;
  if (activation_) activation_->set_overlay_geometry(*hud_, frame);
  else hud_->setGeometry(frame);
  if (!alive || !recording() || session_.state().attempt != attempt ||
      !hud_->grip_window.isVisible() || hud_->requested_frame != frame) return;
  place_hud_actions(position, false);
}

void RecordingOverlay::place_hud_actions(QPoint hud_origin, bool prepare_windows) {
  const auto attempt = session_.state().attempt;
  const auto phase = session_.state().phase;
  const QPointer<Hud> alive(hud_.get());
  const auto place = [&](QWidget& window, const QWidget& slot) {
    if (prepare_windows) {
      window.winId();
      if (window.windowHandle()->screen() != hud_->screen()) window.windowHandle()->setScreen(hud_->screen());
    }
    // Cocoa can keep an embedded Qt top-level view's previous global origin
    // while the hidden HUD is moved. The layout gives us the slot locally.
    const QRect geometry(hud_origin + slot.mapTo(hud_.get(), QPoint{}), slot.size());
    if (activation_) {
      if (prepare_windows) {
        if (&window == &hud_->audio_window) activation_->prepare_recording_audio(window);
        else activation_->prepare_recording_stop(window);
      }
      activation_->set_overlay_geometry(window, geometry);
    } else {
      window.setGeometry(geometry);
    }
    return alive && session_.state().attempt == attempt && session_.state().phase == phase &&
        hud_->requested_frame.topLeft() == hud_origin;
  };
  if (!cast_ && !place(hud_->grip_window, *hud_->grip_slot)) return;
  if (!place(hud_->audio_window, *hud_->audio_slot)) return;
  // Keep Stop as the last action prepared by the activation adapter.
  if (!place(hud_->pause_window, *hud_->pause_slot)) return;
  place(hud_->stop_window, *hud_->stop_slot);
}

void RecordingOverlay::hide_hud() {
  hud_->grip->cancel_drag();
  hud_->grip_window.hide();
  hud_->audio_window.hide();
  hud_->audio_window.display({}, hud_dark_);
  hud_->stop_window.hide();
  hud_->pause_window.hide();
  hud_->clear_action_feedback();
  hud_->hide();
}

void RecordingOverlay::update_recording_hud(const RecordingSessionState& state) {
  const bool opening = !hud_->isVisible();
  hud_->show_recording_widgets(true, state.capabilities.pause);
  const bool resume_error = state.paused && state.pause_error.has_value();
  QString notice;
  //% "Could not change the pause state. Try again."
  const auto pause_failed = qtTrId("recording.pause.failed");
  if (state.pause_error && !resume_error) {
    notice = pause_failed;
  } else if (starting_with_full_chroma_ && state.resolved && state.resolved->chroma == RecordingChroma::yuv420) {
    //% "4:4:4 unavailable. Recording in 4:2:0."
    notice = qtTrId("recording.chroma_fallback_actual");
  }
  const bool notice_changed = hud_->notice->text() != notice;
  if (notice_changed) hud_->notice->setText(notice);
  style_recording_notice(*hud_->notice, selected_->palette(), state.pause_error && !resume_error);
  hud_->notice->setVisible(!notice.isEmpty());
  update_timer();
  if (opening || notice_changed) {
    if (!place_toolbar()) return;
  }
  //% "Recording"
  const auto active = qtTrId("recording.pause.recording");
  //% "Paused"
  const auto paused = qtTrId("recording.pause.paused");
  hud_->setAccessibleName(state.paused ? paused : active);
  hud_->signal->setAccessibleName(state.paused ? paused : active);
  hud_->pause->set_state(state.paused, state.pending_pause.has_value(), hud_dark_);
  QString feedback;
  QString feedback_detail;
  if (resume_error) {
    //% "Resume failed"
    feedback = qtTrId("recording.hint.resume_failed");
    feedback_detail = has_reason(*state.pause_error, "recording_resume_frame")
        ? error_label(*state.pause_error) : pause_failed;
  } else if (state.pending_pause && !state.pending_pause->paused) {
    //% "Resuming"
    feedback = qtTrId("recording.hint.resuming");
    feedback_detail = hud_->pause->accessibleDescription();
  }
  hud_->show_action_feedback(state.paused, state.pending_pause.has_value(), state.pause_error.has_value(),
                             std::move(feedback), std::move(feedback_detail));
  hud_->audio_window.display(state, hud_dark_);
  update_timer();  // Apply the current theme to the indicator after placing a newly opened panel.
  if (opening) {
    hud_->show();
    hud_->grip_window.show();
    hud_->pause_window.setVisible(state.capabilities.pause);
    hud_->audio_window.show();
    hud_->stop_window.show();
    if (windows_ && !held_protection_) {
      const auto display = selected_->target.display.id;
      windows_->set_window(RecordingWindowRole::timer, hud_.get(), display);
      windows_->set_window(RecordingWindowRole::grip, &hud_->grip_window, display);
      windows_->set_window(RecordingWindowRole::stop, &hud_->stop_window, display);
      if (state.capabilities.pause) windows_->set_window(RecordingWindowRole::pause, &hud_->pause_window, display);
      windows_->set_window(RecordingWindowRole::audio, &hud_->audio_window, display);
    }
  }
  if (!timer_.isActive()) timer_.start(150);
}

bool RecordingOverlay::place_toolbar() {
  const auto phase = session_.state().phase;
  if (phase == RecordingPhase::recording && cast_) {
    if (!selected_ || !selected_->valid || !selected_->target.screen ||
        !border_protection_ready(session_.state())) return false;
    cast_->update_session(session_.state(), selected_->target.screen,
                          selected_->points(selected_->area).translated(selected_->pos()));
    return true;
  }
  if (phase == RecordingPhase::recording || phase == RecordingPhase::saving) {
    const bool active = phase == RecordingPhase::recording;
    const auto frame = place_panel(*hud_, *hud_->panel, *hud_->notice, active);
    if (!frame.isValid()) return false;
    if (active) place_hud_actions(frame.topLeft());
    return true;
  }
  return place_panel(*toolbar_, *toolbar_panel_, *notice_, false).isValid();
}

QRect RecordingOverlay::place_panel(QWidget& host, QFrame& panel, QLabel& notice, bool active_hud) {
  if (!selected_) return {};
  const bool target_available = selected_->valid && selected_->target.screen;
  if (!target_available && session_.state().phase != RecordingPhase::saving) return {};
  auto* screen = target_available ? selected_->target.screen.data() : QGuiApplication::primaryScreen();
  if (!screen) return {};
  auto work_area = screen->availableGeometry();
#ifdef _WIN32
  // A top or left taskbar can offset Qt's scaled work area beyond the
  // physical screen. Keep both the panel and its embedded menu on screen.
  work_area = work_area.intersected(screen->geometry());
#else
  if (active_hud && !cast_) work_area = work_area.intersected(screen->geometry());
#endif
  const auto available = work_area.adjusted(5, 5, -5, -5);
  if (!available.isValid()) return {};
  const auto palette = selected_->palette();
  const bool dark = palette.color(QPalette::Window).lightness() < 128;
  const auto style = recording_toolbar_style(dark);
  if (panel.styleSheet() != style) panel.setStyleSheet(style);
  if (&host == hud_.get()) {
    hud_dark_ = dark;
    if (active_hud && !cast_) hud_->grip->setPalette(palette);
    if (hud_->pause_window.styleSheet() != style) hud_->pause_window.setStyleSheet(style);
    const auto stop_style = style +
        QStringLiteral("QToolButton[primary=\"true\"] { background:#D32F2F; color:white; }"
                       "QToolButton[primary=\"true\"]:hover { background:#E13D3D; }"
                       "QToolButton[primary=\"true\"]:pressed { background:#A72424; }");
    if (hud_->stop_window.styleSheet() != stop_style) hud_->stop_window.setStyleSheet(stop_style);
  } else {
    close_->setProperty("darkTheme", dark);
    if (!waiting_->isHidden()) {
      const auto ink = QStringLiteral("QLabel { color: %1; font-weight: 600; padding: 0 5px; }")
          .arg(toolbar_ink(dark).name());
      if (waiting_->styleSheet() != ink) waiting_->setStyleSheet(ink);
    }
  }
  host.setMaximumWidth(available.width());
  // On wider translated toolbars, let an error span the entire controls row.
  const int notice_limit = &host == toolbar_ && selecting()
      ? std::max(440, panel.layout()->itemAt(0)->sizeHint().width()) : 440;
  notice.setMaximumWidth(std::clamp(available.width() - 2 * toolbar_style::horizontal_margin, 1, notice_limit));
  host.winId();
  if (host.windowHandle()->screen() != screen) host.windowHandle()->setScreen(screen);
  const bool recording_toolbar = &host == toolbar_;
  if (activation_) {
    if (recording_toolbar) activation_->prepare_recording_toolbar(host);
    else activation_->prepare_overlay(host);
  }
  panel.layout()->activate();
  if (host.layout()) host.layout()->activate();
  const auto size = (recording_toolbar ? panel.sizeHint() : host.sizeHint()).boundedTo(available.size());
  const QRect box = target_available ? selected_->points(selected_->area).translated(selected_->pos())
                                      : QRect(available.center(), QSize(1, 1));
  int x = box.center().x() - size.width() / 2;
  int y = box.bottom() + 8;
  if (y + size.height() > available.bottom()) y = box.top() - size.height() - 8;
  if (y < available.top()) {
    y = box.center().y() - size.height() / 2;
    if (box.left() - size.width() - 8 >= available.left()) x = box.left() - size.width() - 8;
    else if (box.right() + size.width() + 8 <= available.right()) x = box.right() + 8;
    else y = available.bottom() - size.height();
  }
  if (target_available && toolbar_anchor_) {
    x = selected_->x() + toolbar_anchor_->x() - size.width() / 2;
    y = selected_->y() + toolbar_anchor_->y();
    if (active_hud) {
      // Keep the Stop button at the original timer-and-Stop anchor as the HUD grows right.
      const auto baseline_width = 2 * (toolbar_style::horizontal_margin + panel.frameWidth()) +
          toolbar_style::button_size + toolbar_style::spacing +
          hud_->elapsed->fontMetrics().horizontalAdvance(QStringLiteral("00:00"));
      x = selected_->x() + toolbar_anchor_->x() - baseline_width / 2;
      if (!cast_) x -= toolbar_style::button_size + toolbar_style::separator_width + 2 * toolbar_style::spacing;
    }
  }
  // Reflow may temporarily clamp a longer timer or a warning row. Only a
  // user drag changes the remembered point on the selected display.
  const auto requested = active_hud && !cast_ && hud_->manual_offset
      ? selected_->pos() + *hud_->manual_offset : QPoint(x, y);
  const auto position = bounded_origin(requested, size, available);
  if (recording_toolbar) {
    toolbar_panel_frame_ = QRect(position, size);
    if (toolbar_menu_) {
      if (toolbar_available_ != available) menu_anchor_ = position;
      // A capability issue can grow the panel.
      // Clamp against the original anchor so removing that row restores it.
      toolbar_panel_frame_.moveTopLeft({
          std::clamp(menu_anchor_.x(), available.left(), std::max(available.left(), available.right() - size.width() + 1)),
          std::clamp(menu_anchor_.y(), available.top(), std::max(available.top(), available.bottom() - size.height() + 1))});
    }
    toolbar_available_ = available;
    toolbar_panel_->resize(size);
    panel.layout()->setGeometry(panel.contentsRect());
    place_toolbar_host();
    return toolbar_panel_frame_;
  }
  const QRect geometry(position, size);
  if (active_hud) hud_->requested_frame = geometry;
  if (activation_) activation_->set_overlay_geometry(host, geometry);
  else host.setGeometry(geometry);
  host.layout()->setGeometry(QRect(QPoint{}, size));
  panel.layout()->setGeometry(panel.contentsRect());
  if (active_hud) hud_->place_action_feedback(dark);
  return geometry;
}

void RecordingOverlay::update_timer() {
  const auto& state = session_.state();
  const auto now = RecordingClock::now();
  const auto effective = state.elapsed_at(now);
  const auto reduced_motion = (windows_ && windows_->reduced_motion()) ||
      hud_->style()->styleHint(QStyle::SH_Widget_Animation_Duration) == 0;
  const bool dim = !reduced_motion && (std::chrono::duration_cast<std::chrono::milliseconds>(effective).count() % 1200) >= 800;
  hud_->signal->set_state(state.paused, !state.paused && dim, hud_dark_);
  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
      effective).count();
  const auto text = QStringLiteral("%1:%2")
      .arg(elapsed / 60, 2, 10, QChar('0')).arg(elapsed % 60, 2, 10, QChar('0'));
  if (text == hud_->elapsed->text()) return;
  hud_->elapsed->setText(text);
  const auto width = hud_->elapsed->sizeHint().width();
  if (width != hud_->elapsed->minimumWidth()) {
    hud_->elapsed->setMinimumWidth(width);
    if (hud_->isVisible()) place_toolbar();
  }
}

void RecordingOverlay::finish(const RecordingEvent& event) {
  save_indicator_.stop();
  toolbar_->hide();
  hide_hud();
  if (cast_) {
    const auto& state = session_.state();
    if (!cast_->failure().isEmpty()) cast_failure_ = cast_->failure();
    // The native sender can lose the fixed protection set before the
    // dynamic host exists, or before its own loss callback reaches Qt.
    const auto* failure = std::get_if<RecordingFailure>(&event);
    if (cast_failure_ != "cast_unsafe_audio" &&
        ((failure && has_reason(failure->error, "cast_protection")) ||
         (state.interruption && has_reason(state.interruption->error, "cast_protection")))) {
      cast_failure_ = QStringLiteral("cast_protection");
    }
    if (cast_ready_) {
      const bool interrupted = state.interruption || std::holds_alternative<RecordingFailure>(event) ||
          (state.stop && (state.stop->reason == RecordingStopReason::interrupted ||
                          state.stop->reason == RecordingStopReason::display_changed));
      if ((interrupted || !cast_failure_.isEmpty()) && report_) {
        report_({{ErrorCode::capture_failed, "Cast", Retryability::after_user_action,
                 {{"reason", cast_failure_.isEmpty() ? "cast_source" : cast_failure_.toStdString()}}}, {}});
      }
      return;
    }
    if (!cast_failure_.isEmpty()) {
      const RecordingFailure failed{{ErrorCode::capture_failed, "Cast", Retryability::after_user_action,
                                    {{"reason", cast_failure_.toStdString()}}}, {}};
      if (retry_notice_.isEmpty() || cast_failure_ != "cast_network")
        retry_notice_ = recording_failure_message(failed);
      if (state.first_frame && report_) report_(failed);
      return;
    }
    if (failure) {
      if (!state.first_frame) {
        retry_notice_ = /*% "Could not start sharing. Check screen recording permission and try again." */
            qtTrId("cast.host.capture_error");
        if (microphone_permission_error(failure->error)) retry_notice_ = recording_failure_message(*failure);
      } else if (report_) report_(*failure);
    }
    return;
  }
  if (const auto* result = std::get_if<RecordingReceipt>(&event)) {
    feedback_.completed_video(result->exact_path, feedback_anchor_,
        starting_with_full_chroma_ && result->resolved.chroma == RecordingChroma::yuv420);
    if (result->interruption && report_) {
      auto error = result->interruption->error;
      error.safe_context["recording_interruption_saved"] = "true";
      if (result->interruption->source) {
        error.safe_context["audio_source"] =
            result->interruption->source == RecordingAudioSource::system ? "system" : "microphone";
      }
      report_({std::move(error), {}});
    }
  } else if (const auto* failure = std::get_if<RecordingFailure>(&event)) {
    if (!session_.state().first_frame) {
      retry_notice_ = recording_failure_message(*failure);
    }
    if (report_) report_(*failure);
  }
}

}  // namespace hdrshot

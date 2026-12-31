#pragma once

#include "ui/qt/toolbar_style.hpp"

#include <QCoreApplication>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QWidget>

#include <cstdint>
#include <functional>
#include <optional>

namespace hdrshot {

// Only this square owns the gesture. The toolbar and its other controls keep
// their original mouse and keyboard policies, including transparent gaps.
class RecordingToolbarGrip final : public QWidget {
 public:
  explicit RecordingToolbarGrip(QWidget* parent) : QWidget(parent) {
    setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
    setFocusPolicy(Qt::NoFocus);
    setMouseTracking(true);
    setCursor(Qt::SizeAllCursor);
    // A native tooltip would be a separate, unprotected window.
    setAccessibleName(/*% "Drag to move the toolbar" */ qtTrId("recording.toolbar.move"));
    window()->installEventFilter(this);
  }

  std::function<QPoint()> origin;
  std::function<void(QPoint)> moved;

  void cancel_drag() {
    ++gesture_;
    drag_.reset();
  }

 private:
  struct Drag {
    QPointF press;
    QPoint start;
    QPoint last;
  };
  std::optional<Drag> drag_;
  std::uint64_t gesture_{};

  static bool interrupts(QEvent::Type type) {
    return type == QEvent::UngrabMouse || type == QEvent::WindowDeactivate ||
           type == QEvent::FocusOut || type == QEvent::Hide;
  }

  bool eventFilter(QObject* watched, QEvent* event) override {
    if (interrupts(event->type())) cancel_drag();
    return QWidget::eventFilter(watched, event);
  }

  bool event(QEvent* event) override {
    if (interrupts(event->type()) || (event->type() == QEvent::EnabledChange && !isEnabled()))
      cancel_drag();
    return QWidget::event(event);
  }

  void mousePressEvent(QMouseEvent* event) override {
    if (!event->buttons().testFlag(Qt::LeftButton)) cancel_drag();
    if (event->button() != Qt::LeftButton || !event->buttons().testFlag(Qt::LeftButton) ||
        !isVisible() || !origin || !moved) {
      event->ignore();
      return;
    }
    event->accept();
    cancel_drag();
    const auto gesture = gesture_;
    const auto get_origin = origin;
    const QPointer<RecordingToolbarGrip> alive(this);
    const auto press = event->globalPosition();
    const auto start = get_origin();
    if (alive && gesture == gesture_ && isVisible()) drag_ = Drag{press, start, start};
  }

  void mouseMoveEvent(QMouseEvent* event) override {
    if (!event->buttons().testFlag(Qt::LeftButton)) cancel_drag();
    if (drag_) update_position(event, false);
    else event->ignore();
  }

  void mouseReleaseEvent(QMouseEvent* event) override {
    if (event->button() == Qt::LeftButton && drag_) update_position(event, true);
    else {
      if (!event->buttons().testFlag(Qt::LeftButton)) cancel_drag();
      event->ignore();
    }
  }

  void update_position(QMouseEvent* event, bool released) {
    event->accept();
    const auto position = drag_->start + (event->globalPosition() - drag_->press).toPoint();
    const bool changed = position != drag_->last;
    drag_->last = position;
    if (released) cancel_drag();
    // Native placement can synchronously hide or retire the whole toolbar.
    // Finish updating the gesture and keep the callback alive across dispatch.
    if (changed && moved) {
      const auto move_toolbar = moved;
      move_toolbar(position);
    }
  }

  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    painter.setPen(QPen(QColor(dark ? "#858B94" : "#767E89"), 1.7,
                        Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    // Same Lucide move geometry as the pinned window, 24 units at 22 DIP.
    painter.translate(width() / 2. - 11., height() / 2. - 11.);
    painter.scale(22. / 24., 22. / 24.);
    painter.drawLine(QPointF(12, 2), QPointF(12, 22));
    painter.drawLine(QPointF(2, 12), QPointF(22, 12));
    QPainterPath heads;
    heads.moveTo(15, 19); heads.lineTo(12, 22); heads.lineTo(9, 19);
    heads.moveTo(19, 9); heads.lineTo(22, 12); heads.lineTo(19, 15);
    heads.moveTo(5, 9); heads.lineTo(2, 12); heads.lineTo(5, 15);
    heads.moveTo(9, 5); heads.lineTo(12, 2); heads.lineTo(15, 5);
    painter.drawPath(heads);
  }
};

}  // namespace hdrshot

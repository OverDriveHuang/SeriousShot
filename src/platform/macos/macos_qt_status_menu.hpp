#pragma once

#include <QHideEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPointer>
#include <QTimer>

namespace hdrshot {

class MacStatusMenu final : public QMenu {
 protected:
  void mousePressEvent(QMouseEvent* event) override {
    const auto button = event->button();
    if (button == Qt::LeftButton || button == Qt::RightButton) {
      if (auto* action = command_at(event->position().toPoint())) {
        // AppKit dispatches the status item outside Qt. A valid click on the
        // newly opened menu can then match Qt's last cursor position.
        pressed_button_ = button;
        setActiveAction(action);
        event->accept();
        return;
      }
    }
    QMenu::mousePressEvent(event);
  }

  void mouseReleaseEvent(QMouseEvent* event) override {
    if (pressed_button_ == Qt::NoButton || event->button() != pressed_button_) {
      QMenu::mouseReleaseEvent(event);
      return;
    }
    pressed_button_ = Qt::NoButton;
    QPointer<QAction> action = command_at(event->position().toPoint());
    event->accept();
    hide();
    if (action) QTimer::singleShot(0, action, [action] { if (action) action->trigger(); });
  }

  void hideEvent(QHideEvent* event) override {
    pressed_button_ = Qt::NoButton;
    QMenu::hideEvent(event);
  }

 private:
  QAction* command_at(const QPoint& pos) const {
    auto* action = actionAt(pos);
    return action && action->isEnabled() && !action->isSeparator() && !action->menu() ? action : nullptr;
  }

  Qt::MouseButton pressed_button_ = Qt::NoButton;
};

}  // namespace hdrshot

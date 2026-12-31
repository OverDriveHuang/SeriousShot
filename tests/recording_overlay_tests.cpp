#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/cast_host.hpp"
#include <QFile>
#include "ui/qt/ui_language_runtime.hpp"
#include "application/capture_interaction_session.hpp"
#include "platform/qt/qt_capture_recording_exclusion.hpp"
#include "platform/qt/qt_export_task_executor.hpp"
#include "ports/window_catalog_port.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include "ui/qt/qt_recording_window_port.hpp"
#include "recording_overlay_test_support.hpp"

#include <QAccessible>
#include <QApplication>
#include <QWindow>
#include <QComboBox>
#include <QCursor>
#include <QAbstractItemView>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QFrame>
#include <QHideEvent>
#include <QImage>
#include <QLabel>
#include <QListView>
#include <QThread>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWheelEvent>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include <algorithm>
#include <array>
#include <future>
#include <limits>
#include <map>
#include <utility>

namespace hdrshot {
namespace {
// The target moves under the pointer. Preserve the original global trajectory
// and recalculate local coordinates for each dispatch, including release.
void pointer_at(QWidget* target, QEvent::Type type, QPoint global, Qt::MouseButton button = Qt::LeftButton) {
  QMouseEvent event(type, target->mapFromGlobal(global), global, type == QEvent::MouseMove ? Qt::NoButton : button,
                    type == QEvent::MouseButtonRelease ? Qt::NoButton : button, Qt::NoModifier);
  QApplication::sendEvent(target, &event);
}

void drag_by(QWidget* target, QPoint delta, Qt::MouseButton button = Qt::LeftButton) {
  const auto start = target->mapToGlobal(target->rect().center());
  pointer_at(target, QEvent::MouseButtonPress, start, button);
  pointer_at(target, QEvent::MouseMove, start + delta / 2, button);
  pointer_at(target, QEvent::MouseMove, start + delta, button);
  pointer_at(target, QEvent::MouseButtonRelease, start + delta, button);
}

void check_grip(QWidget* bar, QWidget* grip, QWidget* stop, const char* separator) {
  const auto frame = recording_test::global_rect(bar);
  auto* line = bar->findChild<QFrame*>(separator);
  HDRSHOT_CHECK(grip && grip->isVisible() && grip->isEnabled() && grip->cursor().shape() == Qt::SizeAllCursor);
  HDRSHOT_CHECK(grip->focusPolicy() == Qt::NoFocus && grip->toolTip().isEmpty() &&
                grip->accessibleName() == qtTrId("recording.toolbar.move") &&
                !grip->accessibleName().isEmpty() && grip->accessibleName() != "recording.toolbar.move");
  HDRSHOT_CHECK(line && line->isVisible() && line->property("toolbarSeparator").toBool());
  HDRSHOT_CHECK(recording_test::global_rect(grip) == QRect(9, 8, 38, 38).translated(frame.topLeft()));
  HDRSHOT_CHECK(recording_test::global_rect(line) == QRect(52, 14, 1, 26).translated(frame.topLeft()));
  HDRSHOT_CHECK(stop && recording_test::global_rect(stop) == QRect(58, 8, 38, 38).translated(frame.topLeft()));
  HDRSHOT_CHECK(grip->window()->childAt(grip->mapTo(grip->window(), grip->rect().center())) == grip);
  // Both five-point gaps and the rule are passive. Dispatch to the actual
  // child under each point on the bar, never to the adjacent action window.
  for (int x = 47; x < 58; ++x) {
    const QPoint local(x, 27);
    auto* hit = bar->childAt(local);
    HDRSHOT_CHECK(hit != grip && hit != stop);
    if (!hit) hit = bar;
    const auto at = frame.topLeft() + local;
    pointer_at(hit, QEvent::MouseButtonPress, at);
    pointer_at(hit, QEvent::MouseMove, at + QPoint(0, 23));
    pointer_at(hit, QEvent::MouseButtonRelease, at + QPoint(0, 23));
    HDRSHOT_CHECK(recording_test::global_rect(bar) == frame);
  }
  drag_by(grip, {12, 24}, Qt::RightButton);
  HDRSHOT_CHECK(recording_test::global_rect(bar) == frame);
}
}  // namespace

// Drive the real view from the same state notifications as the transport.
// No network listener, screen capture, clipboard or native window is needed.
struct CastHostTestAccess {
  static RecordingSessionState state_for(const RecordingRequest& request) {
    RecordingSessionState state;
    state.phase = RecordingPhase::recording;
    state.audio_scope = request.audio_scope;
    state.attempt = request.attempt;
    state.first_frame = RecordingFirstFrame{request.resolved, {}, RecordingClock::now()};
    state.capabilities.audio = {true, true};
    return state;
  }

  static QWidget* popup(CastHost& host) { return host.popup_.get(); }
  static QString status(const CastHost& host) { return host.scope_->text(); }
  static void recreate_handle(CastHost& host) {
    HDRSHOT_CHECK(QApplication::platformName() == "offscreen");
    const auto previous = host.internalWinId();
    const bool visible = host.isVisible();
    if (visible) host.hide();
    host.destroy();
    HDRSHOT_CHECK(host.winId() && host.internalWinId() != previous);
    if (visible) host.show();
  }
  static void tick(CastHost& host) {
    HDRSHOT_CHECK(host.timer_.isActive());
    HDRSHOT_CHECK(QMetaObject::invokeMethod(&host.timer_, "timeout", Qt::DirectConnection));
  }
  static void prime(CastHost& host, const RecordingRequest& request, std::function<bool(QWidget*)> protect = {}) {
    host.protect_ = protect ? std::move(protect) :
        [](QWidget* window) { return !window->isVisible() && window->internalWinId(); };
    HDRSHOT_CHECK(host.prepare_bar(state_for(request), QApplication::primaryScreen(), {10, 90, 760, 500}));
    HDRSHOT_CHECK(!host.invite_button_->isEnabled() && !host.people_->isEnabled());
    HDRSHOT_CHECK(host.duration_->text() == qtTrId("cast.host.preparing"));
    HDRSHOT_CHECK(host.findChild<QToolButton*>("castStop")->isEnabled());
    host.invite_button_->click();
    HDRSHOT_CHECK(!host.popup_ && !host.elapsed_.isValid());
  }

  static void set_protection(CastHost& host, std::function<bool(QWidget*)> fn) {
    host.protect_ = std::move(fn);
  }
  static void notify(CastHost& host, const QJsonObject& message) {
    host.transport_.event_received(message);
  }
  static void invite(CastHost& host) {
    const auto text = QStringLiteral("SeriousShot 192.168.1.20 SSC2-192.168.1.20-14000-13000-1920x1080-10-420-pq-1-") +
        QString(32,'a') + '-' + QString(64,'b') + '-' + QString(64,'c');
    notify(host, {{"op","ready"},{"invite",text}});
  }
  static void timed(CastHost& host) {
    const auto wait = [](int ms) {
      QEventLoop loop;
      QTimer::singleShot(ms, Qt::PreciseTimer, &loop, &QEventLoop::quit);
      loop.exec();
    };
    invite(host);
    notify(host, {{"op","request"},{"id","a"},{"name","Viewer"},{"ip","192.168.1.222"}});
    auto* allow = host.popup_->findChild<QPushButton*>("allow");
    HDRSHOT_CHECK(allow && allow->isEnabled());
    allow->click();
    notify(host, {{"op","joined"},{"id","a"}});
    wait(1250);
    HDRSHOT_CHECK(host.popup_ && host.collapse_.isActive());
    wait(450);
    HDRSHOT_CHECK(!host.popup_ && host.live());
    host.people_->click();
    wait(1000);
    HDRSHOT_CHECK(host.popup_ && host.collapse_.isActive());
    QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
    QApplication::sendEvent(host.popup_.get(), &tab);
    wait(4200);
    HDRSHOT_CHECK(host.popup_ && host.live());
    wait(1000);
    HDRSHOT_CHECK(!host.popup_ && host.live());
  }

  static void drag_controls(CastHost& host) {
    // A two-row bar in the middle leaves only 138 points on the larger side
    // after the gap. Exercise both the invitation and an overflowing list.
    auto* grip = host.findChild<QWidget*>("castToolbarGrip");
    check_grip(&host, grip, host.findChild<QToolButton*>("castStop"), "castGripSeparator");
    const auto bar = host.bar_ticket_;
    const auto selection = host.selection_;
    const auto area = host.area_;
    HDRSHOT_CHECK(area.size() == QSize(388, 388) && host.height() == 97 && grip->window() == &host);
    const QPoint middle(area.left(), area.top() + (area.height() - host.height()) / 2);
    const auto move_to = [&](QPoint point) {
      const auto ticket = host.popup_ticket_;
      drag_by(grip, point - host.pos());
      host.refresh();
      qApp->processEvents();
      HDRSHOT_CHECK(host.live() && host.selection_ == selection && !host.source->closed());
      HDRSHOT_CHECK(host.pos() == point && area.contains(host.geometry()) && host.bar_ticket_ == bar &&
                    host.internalWinId() == bar->native_id);
      HDRSHOT_CHECK(host.popup_ && host.popup_ticket_ == ticket && ticket->native_id == host.popup_->internalWinId());
      const auto popup = host.popup_->geometry();
      HDRSHOT_CHECK(area.contains(popup) && !host.geometry().intersects(popup));
      const auto* anchor = host.page_ == 1 ? host.invite_button_ : host.people_;
      const int right = anchor->mapTo(&host, QPoint{}).x() + point.x() + anchor->width() - 1;
      HDRSHOT_CHECK(popup.right() == std::clamp(right, area.left() + popup.width() - 1, area.right()));
      const int below = area.bottom() - host.geometry().bottom();
      const int above = host.y() - area.top();
      if (popup.height() + 8 <= below) HDRSHOT_CHECK(popup.top() == host.geometry().bottom() + 9);
      else HDRSHOT_CHECK(popup.bottom() == host.y() - 9);
      if (host.scroll_) {
        auto* scroll = host.scroll_;
        const int required = scroll->widget()->sizeHint().height();
        const int room = std::max(above, below) - 8 - (popup.height() - scroll->viewport()->height());
        HDRSHOT_CHECK(scroll->viewport()->height() == room && scroll->verticalScrollBar()->maximum() == required - room);
      } else {
        for (auto* item : host.popup_->findChildren<QWidget*>()) {
          if (!qobject_cast<QLabel*>(item) && !qobject_cast<QPushButton*>(item)) continue;
          HDRSHOT_CHECK(item->isVisible() && popup.contains(recording_test::global_rect(item)));
          HDRSHOT_CHECK(item->height() >= item->fontMetrics().height());
        }
      }
    };
    const auto corner = area.bottomRight() - QPoint(host.width() - 1, host.height() - 1);
    move_to(area.topLeft());
    auto* scroll = host.scroll_;
    auto* last = scroll->findChildren<QPushButton*>().last();
    host.popup_->activateWindow();
    last->setFocus(Qt::TabFocusReason);
    qApp->processEvents();
    auto* vertical = scroll->verticalScrollBar();
    vertical->setValue(vertical->maximum());
    HDRSHOT_CHECK(vertical->value() > 0 && QApplication::focusWidget() == last);
    move_to(corner);
    HDRSHOT_CHECK(host.scroll_ == scroll && vertical->value() == vertical->maximum());
    move_to(middle);
    HDRSHOT_CHECK(host.scroll_ == scroll && QApplication::focusWidget() == last);
    HDRSHOT_CHECK(scroll->viewport()->rect().contains(QRect(last->mapTo(scroll->viewport(), QPoint{}), last->size())));
    const auto id = last->property("ticket").toString();
    last->click();
    HDRSHOT_CHECK(host.guests_.back().id == id && host.guests_.back().decided && host.pos() == middle);
    host.invite_button_->click();
    HDRSHOT_CHECK(host.page_ == 1 && !host.scroll_ && host.pos() == middle);
    move_to(QPoint(corner.x(), area.top()));
    move_to(QPoint(area.left(), corner.y()));
    move_to(middle);
    notify(host, {{"op","left"},{"id",id}});
    HDRSHOT_CHECK(host.page_ == 1 && host.pos() == middle);
  }

  static void exercise(CastHost& host) {
    const auto original_bar = host.bar_ticket_;
    const auto validate_bar = [&] {
      HDRSHOT_CHECK(host.area_.contains(host.geometry()) && host.bar_ticket_ == original_bar &&
                    host.internalWinId() == original_bar->native_id);
      const auto check_child = [&](QWidget* child) {
        HDRSHOT_CHECK(child->isVisible());
        const QRect bounds(child->mapTo(&host, QPoint{}), child->size());
        HDRSHOT_CHECK(host.rect().contains(bounds));
        return bounds;
      };
      for (auto* label : {host.scope_, host.duration_}) {
        check_child(label);
        HDRSHOT_CHECK(label->fontMetrics().horizontalAdvance(label->text()) <= label->contentsRect().width());
      }
      std::vector<QRect> interactive;
      for (auto* button : host.findChildren<QToolButton*>()) {
        if (button == host.pending_ && host.pending_->isHidden()) continue;
        HDRSHOT_CHECK(button->isEnabled() && button->focusPolicy() == Qt::StrongFocus);
        const auto hit = check_child(button);
        HDRSHOT_CHECK(button->height() == 38 && !button->accessibleName().isEmpty());
        HDRSHOT_CHECK(button->fontMetrics().horizontalAdvance(button->text()) + 6 <= hit.width());
        HDRSHOT_CHECK(host.childAt(hit.center()) == button);
        for (const auto& other : interactive) HDRSHOT_CHECK(!other.intersects(hit));
        interactive.push_back(hit);
      }
      HDRSHOT_CHECK(interactive.size() == (host.pending_->isVisible() ? 6u : 5u));
      if (host.popup_) {
        HDRSHOT_CHECK(host.popup_ticket_ && host.popup_ticket_->native_id == host.popup_->internalWinId());
        HDRSHOT_CHECK(host.area_.contains(host.popup_->geometry()) &&
                      !host.popup_->geometry().intersects(host.geometry()));
        if (host.scroll_) HDRSHOT_CHECK(host.scroll_->horizontalScrollBar()->maximum() == 0);
        for (auto* item : host.popup_->findChildren<QLabel*>())
          HDRSHOT_CHECK(item->fontMetrics().horizontalAdvance(item->text()) <= item->contentsRect().width() + 1);
      }
    };
    auto notify = [&](QJsonObject e) {
      host.transport_.event_received(std::move(e));
      qApp->processEvents();
      if (host.live()) validate_bar();
    };
    const auto invite = QStringLiteral("SeriousShot 192.168.1.20 SSC2-192.168.1.20-14000-13000-1920x1080-10-420-pq-1-") +
        QString(32,'a') + '-' + QString(64,'b') + '-' + QString(64,'c');
    notify({{"op","ready"},{"invite",invite}});
    HDRSHOT_CHECK(host.live() && host.popup_ && host.isVisible() && !host.pending_->isVisible());
    check_grip(&host, host.findChild<QWidget*>("castToolbarGrip"), host.findChild<QToolButton*>("castStop"),
               "castGripSeparator");
    HDRSHOT_CHECK(host.invite_button_->isEnabled() && host.people_->isEnabled());
    bool visible_ip = false;
    for (const auto* label : host.popup_->findChildren<QLabel*>()) {
      HDRSHOT_CHECK(!label->text().contains("SSC2") && !label->text().contains(QString(6, 'c')));
      visible_ip |= label->text() == "192.168.1.20";
    }
    HDRSHOT_CHECK(visible_ip);
    const auto capture = qEnvironmentVariable("HDRSHOT_CONTROLS_CAPTURE");
    if (!capture.isEmpty()) {
      HDRSHOT_CHECK(host.popup_->grab().save(capture + "-invite.png"));
      HDRSHOT_CHECK(host.grab().save(capture + "-idle.png"));
    }
    auto request = [&](QString id) {
      notify({{"op","request"},{"id",id},{"name",QString(64, 'X')},{"ip","192.168.1.222"}});
    };
    const auto bar = host.bar_ticket_;
    const auto invite_ticket = host.popup_ticket_;
    HDRSHOT_CHECK(bar->role == CastWindowRole::bar && invite_ticket->role == CastWindowRole::invite);
    const auto audio_bounds = host.audio_->geometry();
    const auto bar_bounds = host.geometry();
    const auto start_time = host.elapsed_.msecsSinceReference();
    auto* copy = host.popup_->findChild<QPushButton*>();
    HDRSHOT_CHECK(copy && copy->text() == qtTrId("cast.host.copy"));
    // No live worker in this fixture. A stale invitation must never reach
    // the clipboard, even when the popup is already open.
    copy->click();
    const auto has_label = [&](const QString& text) {
      for (auto* label : host.popup_->findChildren<QLabel*>())
        if (label->text() == text) return true;
      return false;
    };
    HDRSHOT_CHECK(has_label(qtTrId("cast.host.copy_failed")));
    // A failed handoff may leave the original entry valid. A successful retry
    // must clear the error even if no replacement invitation event arrives.
    host.show_copy_result(true);
    HDRSHOT_CHECK(copy->text() == qtTrId("cast.host.copied") &&
                  has_label(qtTrId("cast.host.copy_hint")) && !has_label(qtTrId("cast.host.copy_failed")));
    copy->click();
    HDRSHOT_CHECK(copy->text() == qtTrId("cast.host.copy") && has_label(qtTrId("cast.host.copy_failed")));
    const auto renewed = QString(invite).replace("192.168.1.20", "10.42.128.254")
                                        .replace(QString(64,'c'), QString(64,'d'));
    notify({{"op","invitation"},{"invite",renewed}});
    HDRSHOT_CHECK(host.invite_ == renewed && has_label("10.42.128.254") && !has_label("192.168.1.20"));
    HDRSHOT_CHECK(has_label(qtTrId("cast.host.copy_hint")) && host.popup_ticket_ == invite_ticket &&
                  host.popup_->findChild<QPushButton*>() == copy && host.geometry() == bar_bounds &&
                  host.elapsed_.msecsSinceReference() == start_time);
    notify({{"op","audio_unavailable"}});
    HDRSHOT_CHECK(host.scope_->text() == qtTrId("cast.host.audio_unavailable"));
    notify({{"op","audio_available"}});
    HDRSHOT_CHECK(host.scope_->text() == host.format_ && host.audio_->geometry() == audio_bounds &&
                  host.geometry() == bar_bounds && host.popup_ticket_ == invite_ticket);
    request("first");
    request("second");
    auto* previous = host.popup_->findChildren<QPushButton*>().at(1);
    const auto list_ticket = host.popup_ticket_;
    notify({{"op","invitation"},{"invite",invite}});
    HDRSHOT_CHECK(host.guests_.size() == 2 && host.popup_ticket_ == list_ticket && host.invite_ == invite &&
                  host.popup_->findChildren<QPushButton*>().at(1) == previous);
    auto* latest = host.pending_;
    HDRSHOT_CHECK(latest->isVisible() && latest->size() == host.people_->size());
    if (host.height() > 60) {
      HDRSHOT_CHECK(host.geometry() == bar_bounds && host.audio_->geometry() == audio_bounds);
    }
    const auto old_ticket = host.popup_ticket_;
    HDRSHOT_CHECK(old_ticket->role == CastWindowRole::list && old_ticket->generation != invite_ticket->generation);
    const bool night = qApp->palette().color(QPalette::Window).lightness() < 128;
    const auto style_check = [&](QPushButton* button, bool red) {
      HDRSHOT_CHECK(button && button->height() == 28 && button->focusPolicy() == Qt::StrongFocus);
      const auto style = button->styleSheet();
      HDRSHOT_CHECK(style.contains("border-radius:7px") && !style.contains("gradient"));
      HDRSHOT_CHECK(style.contains(night ? "#FF6B6B" : "#D43D3D") == red);
      HDRSHOT_CHECK(button->width() >= button->fontMetrics().horizontalAdvance(button->text()) + 14);
      auto image = button->grab().toImage();
      const int column = qRound(8 * image.devicePixelRatio());
      const auto fill = image.pixelColor(column, image.height() / 2);
      HDRSHOT_CHECK(fill.red() == fill.green() && fill.red() == fill.blue());
      for (int y = qRound(5 * image.devicePixelRatio()); y < image.height() - qRound(5 * image.devicePixelRatio()); ++y)
        HDRSHOT_CHECK(image.pixelColor(column, y) == fill);
    };
    style_check(host.popup_->findChild<QPushButton*>("deny"), true);
    style_check(previous, false);
    // The page can be dismissed manually despite pending requests. A real
    // replacement must reject stale clicks and old collapse callbacks.
    host.people_->click();
    HDRSHOT_CHECK(!host.popup_ && host.pending_->isVisible());
    host.pending_->click();
    previous->click();
    HDRSHOT_CHECK(host.guests_.size() == 2 && !host.guests_.front().decided);
    const auto new_ticket = host.popup_ticket_;
    HDRSHOT_CHECK(new_ticket && old_ticket->generation != new_ticket->generation);
    notify({{"op","left"},{"id","first"}});
    HDRSHOT_CHECK(host.guests_.size() == 1 && !host.guests_.front().decided);
    host.popup_->findChild<QPushButton*>("allow")->click();
    HDRSHOT_CHECK(host.guests_.front().decided && !host.collapse_.isActive());
    notify({{"op","deferred"},{"id","second"}});
    HDRSHOT_CHECK(!host.guests_.front().decided && host.guests_.front().deferred);
    HDRSHOT_CHECK(!host.popup_->findChild<QPushButton*>("allow")->isEnabled() &&
                  host.popup_->findChild<QPushButton*>("deny")->isEnabled() && !host.collapse_.isActive());
    host.people_->click();
    notify({{"op","pending"},{"id","second"}});
    HDRSHOT_CHECK(!host.popup_ && !host.guests_.front().deferred && !host.guests_.front().decided);
    host.pending_->click();
    host.popup_->findChild<QPushButton*>("allow")->click();
    notify({{"op","joined"},{"id","second"}});
    HDRSHOT_CHECK(host.guests_.front().watching && host.pending_->isHidden());
    style_check(host.popup_->findChild<QPushButton*>("remove"), false);
    const auto done = host.deadline_;
    HDRSHOT_CHECK(host.collapse_.isActive() && done.at - host.elapsed_.elapsed() > 1350 &&
                  done.at - host.elapsed_.elapsed() <= 1500);
    host.expire(done, done.at - 1);
    HDRSHOT_CHECK(host.popup_ != nullptr);
    notify({{"op","paused"},{"id","second"},{"generation",2},{"reason","decoder"}});
    HDRSHOT_CHECK(host.guests_.front().paused == "decoder" && host.deadline_.revision == done.revision);
    notify({{"op","resumed"},{"id","second"},{"generation",1}});
    HDRSHOT_CHECK(host.guests_.front().paused == "decoder");
    notify({{"op","resumed"},{"id","second"},{"generation",3}});
    notify({{"op","paused"},{"generation",3},{"reason","bandwidth"}});
    HDRSHOT_CHECK(host.guests_.front().paused.isEmpty() && host.paused_ == "bandwidth" &&
                  host.scope_->text() == qtTrId("cast.host.paused"));
    notify({{"op","resumed"},{"generation",4}});
    HDRSHOT_CHECK(host.paused_.isEmpty() && host.deadline_.revision == done.revision);
    request("third");
    host.expire(done, done.at + 100);
    HDRSHOT_CHECK(host.popup_ && !host.collapse_.isActive() && host.bar_ticket_ == bar);
    notify({{"op","left"},{"id","third"}});
    const auto after_withdrawal = host.deadline_;
    host.expire(after_withdrawal, after_withdrawal.at);
    HDRSHOT_CHECK(!host.popup_ && host.people_->isVisible());
    host.people_->click();
    const auto manual = host.deadline_;
    HDRSHOT_CHECK(manual.at - host.elapsed_.elapsed() > 4900 && manual.at - host.elapsed_.elapsed() <= 5000);
    auto* button = host.popup_->findChild<QPushButton*>("remove");
    QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
    QApplication::sendEvent(button, &tab);
    const auto after_key = host.deadline_;
    HDRSHOT_CHECK(after_key.revision > manual.revision);
    auto* viewport = host.scroll_->viewport();
    QWheelEvent wheel(QPointF{}, QPointF{}, {}, QPoint{0, -120}, Qt::NoButton, Qt::NoModifier,
                      Qt::ScrollUpdate, false);
    QApplication::sendEvent(viewport, &wheel);
    const auto after_wheel = host.deadline_;
    HDRSHOT_CHECK(after_wheel.revision > after_key.revision);
    host.expire(manual, manual.at + 1000);
    HDRSHOT_CHECK(host.page_ == 2);
    host.invite_button_->click();
    host.expire(after_wheel, after_wheel.at);
    HDRSHOT_CHECK(host.page_ == 1 && host.popup_);
    QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(host.popup_.get(), &escape);
    HDRSHOT_CHECK(!host.popup_ && host.live());
    host.clock_.audience(false, host.elapsed_.elapsed() + 3600000);
    host.clock_.audience(true, host.elapsed_.elapsed());
    host.refresh();
    qApp->processEvents();
    auto* label = host.duration_;
    HDRSHOT_CHECK(label->text().contains("01:00:") &&
        label->fontMetrics().horizontalAdvance(label->text()) <= label->contentsRect().width());
    notify({{"op","left"},{"id","second"}});
    HDRSHOT_CHECK(label->text().contains("10:00"));
    request("last");
    host.popup_->findChild<QPushButton*>("deny")->click();
    HDRSHOT_CHECK(!host.collapse_.isActive());
    notify({{"op","deferred"},{"id","last"}});
    notify({{"op","pending"},{"id","last"}});
    HDRSHOT_CHECK(host.guests_.front().decided && !host.popup_->findChild<QPushButton*>("allow")->isEnabled() &&
                  !host.popup_->findChild<QPushButton*>("deny")->isEnabled());
    notify({{"op","left"},{"id","last"}});
    HDRSHOT_CHECK(host.popup_ && host.guests_.empty() && host.collapse_.isActive());
    const auto empty = host.deadline_;
    host.expire(empty, empty.at);
    HDRSHOT_CHECK(!host.popup_);
    // Opening and refreshing a request list must preserve the user's
    // keyboard target. Explicit keyboard navigation is tested separately.
    host.activateWindow();
    host.people_->setFocus(Qt::TabFocusReason);
    qApp->processEvents();
    HDRSHOT_CHECK(QApplication::focusWidget() == host.people_);
    host.transport_.event_received({{"op","request"},{"id","leon"},{"name","Leon"},{"ip","192.168.1.21"}});
    HDRSHOT_CHECK(host.popup_ && host.popup_->testAttribute(Qt::WA_ShowWithoutActivating) &&
                  QApplication::focusWidget() == host.people_);
    qApp->processEvents();
    validate_bar();
    // The offscreen plugin automatically activates any new Tool when it
    // delivers queued window events, even a plain WA_ShowWithoutActivating
    // control. First explicitly focus the bar, then check updates in place.
    host.activateWindow();
    host.people_->setFocus(Qt::TabFocusReason);
    qApp->processEvents();
    HDRSHOT_CHECK(QApplication::focusWidget() == host.people_);
    host.popup_->findChild<QPushButton*>("allow")->click();
    notify({{"op","joined"},{"id","leon"}});
    notify({{"op","request"},{"id","june"},{"name","June"},{"ip","192.168.1.22"}});
    HDRSHOT_CHECK(QApplication::focusWidget() == host.people_);
    auto* remove = host.popup_->findChild<QPushButton*>("remove");
    HDRSHOT_CHECK(remove && remove->property("ticket") == "leon");
    host.popup_->activateWindow();
    remove->setFocus(Qt::TabFocusReason);
    qApp->processEvents();
    HDRSHOT_CHECK(QApplication::focusWidget() == remove);
    notify({{"op","request"},{"id","mia"},{"name","Mia"},{"ip","192.168.1.23"}});
    auto* restored = host.popup_->findChild<QPushButton*>("remove");
    HDRSHOT_CHECK(restored && restored->property("ticket") == "leon" &&
                  QApplication::focusWidget() == restored);
    const auto verify_audience = [&](const QString& suffix) {
      auto* popup = host.popup_.get();
      auto* scroll = host.scroll_;
      auto* viewport = scroll->viewport();
      auto* vertical = scroll->verticalScrollBar();
      const auto ticket = host.popup_ticket_;
      const auto controls = popup->findChildren<QPushButton*>();
      HDRSHOT_CHECK(!controls.isEmpty());
      const auto inside = [&](QWidget* item) {
        return viewport->rect().contains(QRect(item->mapTo(viewport, QPoint{}), item->size())) &&
               popup->rect().adjusted(0, 7, 0, -7).contains(QRect(item->mapTo(popup, QPoint{}), item->size()));
      };
      const int available = std::max(host.area_.bottom() - host.geometry().bottom(),
                                     host.y() - host.area_.top());
      const int chrome = popup->height() - viewport->height();
      const int room = available - chrome - 8;
      const int required = scroll->widget()->sizeHint().height();
      HDRSHOT_CHECK(room > 0 && viewport->height() == std::min(room, required));
      HDRSHOT_CHECK(vertical->maximum() == std::max(0, required - room));
      if (auto* focus = QApplication::focusWidget(); focus && scroll->isAncestorOf(focus) &&
          focus->property("ticket").isValid()) {
        HDRSHOT_CHECK(inside(focus) && inside(focus->parentWidget()));
      }
      if (required > room) {
        popup->activateWindow();
        controls.front()->setFocus(Qt::TabFocusReason);
        qApp->processEvents();
      }
      vertical->setValue(0);
      qApp->processEvents();
      HDRSHOT_CHECK(inside(controls.front()) && inside(controls.front()->parentWidget()));
      if (required <= room) {
        for (auto* item : popup->findChildren<QWidget*>()) {
          if (qobject_cast<QLabel*>(item) || qobject_cast<QPushButton*>(item)) HDRSHOT_CHECK(inside(item));
        }
      } else {
        HDRSHOT_CHECK(!inside(controls.back()->parentWidget()));
        if (!capture.isEmpty()) HDRSHOT_CHECK(popup->grab().save(capture + suffix + "-top.png"));
        const auto step = [&](QPushButton* target, bool forward) {
          auto* current = popup->focusWidget();
          HDRSHOT_CHECK(current);
          QKeyEvent tab(QEvent::KeyPress, forward ? Qt::Key_Tab : Qt::Key_Backtab,
                        forward ? Qt::NoModifier : Qt::ShiftModifier);
          QApplication::sendEvent(current, &tab);
          qApp->processEvents();
          HDRSHOT_CHECK(QApplication::focusWidget() == target && inside(target) && inside(target->parentWidget()));
        };
        HDRSHOT_CHECK(QApplication::focusWidget() == controls.front());
        for (qsizetype i = 1; i < controls.size(); ++i) step(controls[i], true);
        HDRSHOT_CHECK(inside(controls.back()) && inside(controls.back()->parentWidget()));
        HDRSHOT_CHECK(vertical->value() == vertical->maximum());
        if (!capture.isEmpty()) HDRSHOT_CHECK(popup->grab().save(capture + suffix + "-bottom.png"));
        for (qsizetype i = controls.size() - 1; i > 0; --i) step(controls[i - 1], false);
        HDRSHOT_CHECK(QApplication::focusWidget() == controls.front() && inside(controls.front()));
        vertical->setValue(0);
        qApp->processEvents();
      }
      HDRSHOT_CHECK(ticket == host.popup_ticket_ && host.bar_ticket_ == bar);
      if (!capture.isEmpty()) {
        qInfo() << "cast layout" << suffix << host.area_ << host.geometry() << popup->geometry()
                << "content/room" << required << room << "scroll" << vertical->maximum();
        HDRSHOT_CHECK(popup->grab().save(capture + suffix + ".png"));
      }
    };
    verify_audience("-audience");
    int name_height{}, ip_height{};
    for (auto* label : host.popup_->findChildren<QLabel*>()) {
      if (label->text() == "Leon") name_height = label->fontMetrics().height();
      if (label->text() == "192.168.1.21") ip_height = label->fontMetrics().height();
    }
    HDRSHOT_CHECK(ip_height && ip_height <= name_height);
    const auto mixed = host.popup_->findChildren<QPushButton*>();
    HDRSHOT_CHECK(mixed.size() == 5 && mixed[0]->property("ticket") == "june" &&
                  mixed[2]->property("ticket") == "mia" && mixed[4]->property("ticket") == "leon");
    HDRSHOT_CHECK(mixed[0]->objectName() == "deny" && mixed[1]->objectName() == "allow" &&
                  mixed[4]->objectName() == "remove" && !host.collapse_.isActive());
    for (auto* action : mixed) {
      HDRSHOT_CHECK(action->isVisible() && action->isEnabled() &&
                    action->accessibleDescription().contains("192.168.1."));
    }
    if (!capture.isEmpty()) {
      HDRSHOT_CHECK(host.grab().save(capture + "-sharing.png"));
    }
    mixed[1]->click();
    notify({{"op","joined"},{"id","june"}});
    notify({{"op","paused"},{"id","june"},{"generation",2},{"reason","decoder"}});
    HDRSHOT_CHECK(host.scope_->text() == qtTrId("cast.host.partly_paused").arg(1) && !host.collapse_.isActive());
    verify_audience("-paused");
    for (const auto* id : {"leon","june","mia"}) notify({{"op","left"},{"id",id}});
    // At the default 800-point screen height, grow the list just past the
    // centred viewport. The row count depends on the platform's font.
    const bool test_scroll_restore = host.area_.height() >= 700 && host.area_.height() <= 800;
    bool restored_scroll = false;
    for (int i = 0; i < 18; ++i) {
      request(QString::number(i));
      if (!test_scroll_restore || restored_scroll) continue;
      auto* grip = host.findChild<QWidget*>("castToolbarGrip");
      if (i == 0) {
        host.activateWindow();
        host.people_->setFocus(Qt::TabFocusReason);
        qApp->processEvents();
        drag_by(grip, {0, host.area_.center().y() - host.geometry().center().y()});
        qApp->processEvents();
      }
      auto* vertical = host.scroll_->verticalScrollBar();
      const int range = vertical->maximum();
      if (range <= 30) continue;
      const auto centred = host.geometry();
      const auto ticket = host.popup_ticket_;
      const auto count = host.guests_.size();
      const auto* list = host.scroll_;
      const auto round_trip = [&](bool refresh, int expected) {
        const auto* rows = list->widget();
        const auto at = grip->mapToGlobal(grip->rect().center());
        pointer_at(grip, QEvent::MouseButtonPress, at);
        pointer_at(grip, QEvent::MouseMove, at + QPoint(0, host.area_.top() - centred.top()));
        qApp->processEvents();
        HDRSHOT_CHECK(host.y() == host.area_.top() && host.popup_ticket_ == ticket &&
                      host.scroll_ == list && list->widget() == rows);
        HDRSHOT_CHECK(vertical->maximum() == 0 && vertical->value() == 0);
        if (refresh) {
          // A status update can rebuild the rows while every request fits.
          for (bool deferred : {true, false}) {
            notify({{"op", deferred ? "deferred" : "pending"}, {"id", "0"}});
            HDRSHOT_CHECK(host.popup_ticket_ == ticket && host.scroll_ == list && host.guests_.size() == count);
            HDRSHOT_CHECK(host.guests_.front().deferred == deferred && vertical->maximum() == 0);
          }
        }
        pointer_at(grip, QEvent::MouseMove, at);
        pointer_at(grip, QEvent::MouseButtonRelease, at);
        qApp->processEvents();
        HDRSHOT_CHECK(host.geometry() == centred && host.popup_ticket_ == ticket && host.scroll_ == list);
        HDRSHOT_CHECK(host.guests_.size() == count && (refresh || list->widget() == rows));
        HDRSHOT_CHECK(vertical->maximum() == range && vertical->value() == expected);
      };
      vertical->setValue(30);
      HDRSHOT_CHECK(vertical->value() == 30 && QApplication::focusWidget() == host.people_);
      round_trip(false, 30);
      round_trip(true, 30);
      host.pending_->click();
      HDRSHOT_CHECK(host.popup_ticket_ == ticket && vertical->value() == 0);
      round_trip(false, 0);
      restored_scroll = true;
    }
    HDRSHOT_CHECK(!test_scroll_restore || restored_scroll);
    HDRSHOT_CHECK(host.guests_.size() == 18 && host.popup_->findChildren<QPushButton*>().size() == 36);
    // A 1440-point display can fit all 18 rows. Force a real scroll there too.
    if (host.scroll_->verticalScrollBar()->maximum() == 0)
      for (int i = 18; i < 34; ++i) request(QString::number(i));
    auto* scroll = host.popup_->findChild<QScrollArea*>();
    HDRSHOT_CHECK(scroll && scroll->verticalScrollBar()->maximum() > 0);
    scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
    qApp->processEvents();
    auto* last = host.popup_->findChildren<QPushButton*>().last();
    const QRect bounds(last->mapTo(scroll->viewport(), QPoint{}), last->size());
    HDRSHOT_CHECK(scroll->viewport()->rect().contains(bounds));
    HDRSHOT_CHECK(host.popup_->rect().adjusted(0, 5, 0, -5).contains(
        QRect(last->mapTo(host.popup_.get(), QPoint{}), last->size())));
    HDRSHOT_CHECK(host.area_.contains(host.popup_->geometry()));
    HDRSHOT_CHECK(host.width() < 800 && host.area_.contains(host.geometry()));
    if (auto prefix = qEnvironmentVariable("HDRSHOT_CONTROLS_CAPTURE"); !prefix.isEmpty()) {
      HDRSHOT_CHECK(host.grab().save(prefix + "-bar.png"));
      HDRSHOT_CHECK(host.popup_->grab().save(prefix + "-list.png"));
    }
    const auto same = host.popup_ticket_;
    const auto original_area = host.area_;
    const auto original_format = host.format_;
    const auto reflow = [&](QRect area, const QString& format) {
      host.area_ = area;
      host.format_ = format;
      host.arrange_bar();
      host.refresh();
      host.update_list();
      qApp->processEvents();
      validate_bar();
      HDRSHOT_CHECK(host.popup_ticket_ == same);
    };
    reflow(QRect(original_area.topLeft(), QSize(388, 388)), QStringLiteral("3840 × 2160  ·  HDR"));
    reflow(original_area, original_format);
    auto* stop = host.findChild<QToolButton*>("castStop");
    host.activateWindow();
    stop->setFocus(Qt::TabFocusReason);
    qApp->processEvents();
    HDRSHOT_CHECK(QApplication::focusWidget() == stop);
    for (auto* next : {host.findChild<QToolButton*>("recordingSystemAudio"),
                       host.findChild<QToolButton*>("recordingMicrophoneAudio"),
                       host.invite_button_, host.people_, host.pending_}) {
      QKeyEvent tab(QEvent::KeyPress, Qt::Key_Tab, Qt::NoModifier);
      QApplication::sendEvent(QApplication::focusWidget(), &tab);
      qApp->processEvents();
      HDRSHOT_CHECK(next && QApplication::focusWidget() == next);
    }
    for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
      QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
      QApplication::sendEvent(host.pending_, &space);
    }
    HDRSHOT_CHECK(host.popup_ticket_ == same && host.scroll_->verticalScrollBar()->value() == 0);
    reflow(QRect(original_area.topLeft(), QSize(388, 388)), QStringLiteral("3840 × 2160  ·  HDR"));
    drag_controls(host);
    host.findChild<QToolButton*>("castStop")->click();
    HDRSHOT_CHECK(host.source->closed() && !host.live() && !host.popup_);
    notify({{"op","ready"},{"invite",invite}});
    HDRSHOT_CHECK(!host.live());
  }
};
}  // namespace hdrshot

namespace {
using namespace hdrshot;

using namespace hdrshot::recording_test;

void escape(QWidget* widget, bool repeat = false) {
  QKeyEvent event(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier, {}, repeat);
  QApplication::sendEvent(widget, &event);
  qApp->processEvents();
}

class RecordingActivation final : public QtWindowActivationPort {
 public:
  void activate(QWidget& window) override { ++activations; last = &window; }
  void prepare_cast_window(QWidget& window) override {
    HDRSHOT_CHECK(!window.isVisible() && window.testAttribute(Qt::WA_ShowWithoutActivating));
    ++cast_preparations;
  }
  void watch_outside_menu_clicks(std::function<void()> dismiss) override {
    *outside_click = std::move(dismiss);
  }
  void prepare_recording_stop(QWidget& window) override {
    stop_window = &window;
    if (displace_prepared_action)
      action_frames[&window] = window.geometry().translated(180, 90);
  }
  void set_overlay_geometry(QWidget& window, const QRect& geometry) override {
    if (window.objectName() == "editorToolbar") ++toolbar_placements;
    if (window.objectName() == "recordingStatusWindow") {
      hud_frame = geometry;
      if (retain_qt_hud_origin) {
        window.resize(geometry.size());
        return;
      }
    }
    if (window.objectName() == "recordingGripWindow" ||
        window.objectName() == "recordingStopWindow" || window.objectName() == "recordingPauseWindow" ||
        window.objectName() == "recordingAudioWindow") {
      action_frames[&window] = geometry;
      ++action_placements;
    }
    window.setGeometry(geometry);
    if (&window == lose_on_move) {
      lose_on_move = nullptr;
      report_loss();
    }
  }
  QWidget* lose_on_move{};
  std::function<void()> report_loss;
  QRect hud_frame;
  std::map<QWidget*, QRect> action_frames;
  int action_placements{}, toolbar_placements{}, activations{}, cast_preparations{};
  bool retain_qt_hud_origin{};
  bool displace_prepared_action{};
  QPointer<QWidget> last;
  QPointer<QWidget> stop_window;
  std::shared_ptr<std::function<void()>> outside_click = std::make_shared<std::function<void()>>();
};

class RecordingWindows final : public QtRecordingWindowPort {
 public:
  void set_window(RecordingWindowRole role, QWidget* window, DisplayId id) override {
    widgets[static_cast<std::size_t>(role)] = window;
    if (window) HDRSHOT_CHECK(id == DisplayId{1});
  }
  void begin_selection_handoff(QWidget& window) override {
    handoff = &window;
    window.setAttribute(Qt::WA_TransparentForMouseEvents);
  }
  void end_selection_handoff(QWidget& window) override {
    HDRSHOT_CHECK(handoff == &window);
    window.setAttribute(Qt::WA_TransparentForMouseEvents, false);
    handoff.clear();
  }
  bool can_exclude_border() const override { return true; }
  std::optional<RecordingProtectionGeneration> prepare_attempt(SessionId attempt, DisplayId display) override {
    HDRSHOT_CHECK(display == DisplayId{1});
    prepared_attempt = attempt;
    ++prepares;
    for (const auto role : {RecordingWindowRole::selection, RecordingWindowRole::border,
                           RecordingWindowRole::toolbar, RecordingWindowRole::timer,
                           RecordingWindowRole::stop, RecordingWindowRole::pause, RecordingWindowRole::audio})
      HDRSHOT_CHECK(get(role) && get(role)->windowHandle());
    for (const auto role : {RecordingWindowRole::border, RecordingWindowRole::timer,
                           RecordingWindowRole::stop, RecordingWindowRole::pause, RecordingWindowRole::audio})
      HDRSHOT_CHECK(!get(role)->isVisible());
    auto* grip = get(RecordingWindowRole::grip);
    if (get(RecordingWindowRole::border)->property("sharing").toBool()) HDRSHOT_CHECK(!grip);
    else HDRSHOT_CHECK(grip && !grip->isVisible() && grip->windowHandle() && grip->internalWinId());
    protected_grip = grip;
    return allow_protection ? std::optional{generation} : std::nullopt;
  }
  void drain_attempt(SessionId attempt, RecordingProtectionGeneration drained) override {
    HDRSHOT_CHECK(attempt == prepared_attempt && drained == generation);
    HDRSHOT_CHECK(get(RecordingWindowRole::grip) == protected_grip && (!protected_grip || !protected_grip->isVisible()));
    HDRSHOT_CHECK(!get(RecordingWindowRole::timer)->isVisible() &&
                  !get(RecordingWindowRole::stop)->isVisible() &&
                  !get(RecordingWindowRole::pause)->isVisible() && !get(RecordingWindowRole::audio)->isVisible());
    ++drains;
  }
  bool cast_exclusion_best_effort() const override { return best_effort; }
  bool register_cast_window(const CastWindowRegistration& ticket, std::function<void()> lost) override {
    ++registrations;
    const auto index = static_cast<std::size_t>(ticket.role);
    if (!ticket.scope || !ticket.attempt.value || ticket.display != DisplayId{1} ||
        !ticket.native_id || !ticket.generation || !ticket.widget || (!best_effort && ticket.widget->isVisible()) ||
        ticket.native_id != ticket.widget->internalWinId() || dynamic.at(index)) return false;
    if (fail_registration) return false;
    dynamic[index] = ticket;
    losses.push_back([this, ticket, index, notify = std::move(lost)] {
      if (best_effort && dynamic[index] == ticket) dynamic[index].reset();
      notify();
    });
    current_loss[index] = losses.back();
    if (fail_during_registration) losses.back()();
    return true;
  }
  void unregister_cast_window(const CastWindowRegistration& ticket) override {
    auto& bound = dynamic.at(static_cast<std::size_t>(ticket.role));
    if (bound == ticket) {
      if (ticket.widget->isVisible() && (!best_effort || ticket.native_id == ticket.widget->internalWinId()))
        visible_at_release = true;
      bound.reset();
    }
  }
  std::array<std::optional<CastWindowRegistration>, 3> dynamic{};
  std::vector<std::function<void()>> losses;
  std::array<std::function<void()>, 3> current_loss;
  int registrations{};
  bool best_effort{}, fail_registration{}, fail_during_registration{}, visible_at_release{};
  bool reduced_motion() const override { return reduce_motion; }

  QWidget* get(RecordingWindowRole role) const { return widgets[static_cast<std::size_t>(role)]; }

  std::array<QPointer<QWidget>, static_cast<std::size_t>(RecordingWindowRole::count)> widgets;
  QPointer<QWidget> handoff;
  QPointer<QWidget> protected_grip;
  SessionId prepared_attempt;
  RecordingProtectionGeneration generation{37};
  int prepares{};
  int drains{};
  bool allow_protection{true};
  bool reduce_motion{};
};

class RecordingCatalog final : public WindowCatalogPort {
 public:
  void snapshot_windows(const SnapshotWindowsRequest& request, Completion completion) override {
    requests.push_back(request);
    completions.push_back(std::move(completion));
    if (synchronous) complete(completions.size() - 1, *synchronous);
  }

  void cancel(SessionId session, OperationId operation) override {
    cancelled.emplace_back(session, operation);
  }

  void complete(std::size_t index, std::vector<WindowCandidate> candidates) {
    HDRSHOT_CHECK(index < requests.size() && completions[index]);
    auto completion = std::move(completions[index]);
    const auto& request = requests[index];
    completion(Result<WindowSnapshot, Error>::success(
        {request.session_id, request.operation_id, request.displays.generation, std::move(candidates)}));
  }

  void fail(std::size_t index, Error error = {ErrorCode::capture_failed, "test", Retryability::never, {}}) {
    HDRSHOT_CHECK(index < requests.size() && completions[index]);
    auto completion = std::move(completions[index]);
    completion(Result<WindowSnapshot, Error>::failure(std::move(error)));
  }

  void check_cancelled(std::size_t index) const {
    const auto& request = requests.at(index);
    HDRSHOT_CHECK((std::ranges::find(cancelled, std::pair{request.session_id, request.operation_id}) !=
                   cancelled.end()));
  }

  std::vector<SnapshotWindowsRequest> requests;
  std::vector<Completion> completions;
  std::vector<std::pair<SessionId, OperationId>> cancelled;
  std::optional<std::vector<WindowCandidate>> synchronous;
};

RecordingScreen primary_recording_screen() {
  auto* screen = QApplication::primaryScreen();
  const auto desktop = screen->geometry();
  return {screen, {{1}, {double(desktop.x()), double(desktop.y()), double(desktop.width()), double(desktop.height())},
                   2.0, {desktop.width() * 2, desktop.height() * 2}, DisplayDynamicRange::hdr}, 1};
}

struct Fixture {
  RecordingBackend backend;
  SaveSuccessFeedback feedback;
  RecordingActivation activation;
  RecordingWindows windows;
  std::vector<RecordingFailure> failures;
  RecordingOverlay overlay;
  QTemporaryDir temp;
  SettingsSnapshot prefs;
  std::vector<RecordingScreen> screens;
  QPointer<QWidget> surface;
  QWidget* toolbar{};
  QWidget* hud{};
  QWidget* grip{};
  QToolButton* begin{};
  QToolButton* stop{};
  QToolButton* pause{};
  QToolButton* cancel{};
  QComboBox* mode{};
  QToolButton *system{}, *microphone{}, *share{}, *hud_system{}, *hud_microphone{};
  QWidget* audio_window{};
  explicit Fixture(std::function<RecordingHotkeyClockSample()> clock =
                       RecordingHotkeyClockSample::now, bool native_windows = false,
                   RecordingPortCapabilities offered = {}, RecordingCatalog* catalog = nullptr,
                   std::function<void()> before_catalog_query = {},
                   std::function<std::vector<RecordingScreen>()> current_screens = {})
      : overlay(backend, feedback, [this](const RecordingFailure& failure) { failures.push_back(failure); },
                &activation, std::move(clock), native_windows ? &windows : nullptr) {
    backend.offered = offered;
    prefs.default_save_folder = temp.path().toStdString();
    screens = {primary_recording_screen()};
    if (catalog || current_screens) {
      overlay.open(screens, prefs, {
          SessionId{501}, catalog, std::move(before_catalog_query), std::move(current_screens)});
    } else {
      overlay.open(screens, prefs);
    }
    find_surface();
    for (auto* widget : QApplication::topLevelWidgets()) {
      if (widget->objectName() == "editorToolbar") toolbar = widget;
    }
    HDRSHOT_CHECK(surface && toolbar);
    hud = top_level("recordingStatusWindow");
    auto* grip_window = top_level("recordingGripWindow");
    grip = grip_window ? grip_window->findChild<QWidget*>("recordingToolbarGrip") : nullptr;
    HDRSHOT_CHECK(grip && grip->window() == grip_window && !grip->isVisible());
    begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
    stop = top_level("recordingStopWindow")->findChild<QToolButton*>("recordingStopButton");
    pause = top_level("recordingPauseWindow")->findChild<QToolButton*>("recordingPauseButton");
    cancel = toolbar->findChild<QToolButton*>("recordingCancelButton");
    mode = toolbar->findChild<QComboBox*>("recordingRange");
    system = toolbar->findChild<QToolButton*>("recordingSystemAudio");
    microphone = toolbar->findChild<QToolButton*>("recordingMicrophoneAudio");
    share = toolbar->findChild<QToolButton*>("castStart");
    audio_window = top_level("recordingAudioWindow");
    HDRSHOT_CHECK(hud && begin && stop && pause && cancel && mode && system && microphone && share && audio_window);
    hud_system = audio_window->findChild<QToolButton*>("recordingSystemAudio");
    hud_microphone = audio_window->findChild<QToolButton*>("recordingMicrophoneAudio");
    HDRSHOT_CHECK(hud_system && hud_microphone && !toolbar->findChild<QComboBox*>("recordingAudio") &&
                  !toolbar->findChild<QToolButton*>("recordingMicrophonePermission"));
  }
  void find_surface() {
    surface.clear();
    for (auto* widget : QApplication::topLevelWidgets()) {
      if (widget->objectName() == "recordingSelectionSurface" && widget->isVisible()) surface = widget;
    }
    HDRSHOT_CHECK(surface);
  }

  void select() {
    drag(surface, {31, 41}, {286, 192});
    HDRSHOT_CHECK(toolbar->isVisible() && begin->isEnabled());
  }
  void reopen() {
    if (overlay.selecting()) escape(surface);
    HDRSHOT_CHECK(!overlay.busy());
    overlay.open(screens, prefs);
    find_surface();
  }
};

void share_has_a_single_live_sink_and_no_file() {
  Fixture f;
  f.select();
  auto* share = f.toolbar->findChild<QToolButton*>("castStart");
  HDRSHOT_CHECK(share && share->isEnabled() && share->isVisible());
  HDRSHOT_CHECK(share->x() < f.mode->x() && f.mode->x() < f.begin->x());
  share->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->cast && f.backend.request->output_directory.empty());
  const auto attempt = f.backend.request->attempt;
  const auto selection = f.backend.request->resolved.selection;
  f.backend.update(attempt, RecordingFailure{{ErrorCode::capture_failed, "test", Retryability::after_user_action, {}}, {}});
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible() && share->isEnabled());
  f.begin->click();
  HDRSHOT_CHECK(!f.backend.request->cast && !f.backend.request->output_directory.empty());
  HDRSHOT_CHECK(f.backend.request->resolved.selection == selection);
  f.backend.update(f.backend.request->attempt, RecordingCancelled{});
  f.backend.update(f.backend.request->attempt, RecordingReleased{});
}

void sharing_transitions_preserve_the_view_and_approval_scope() {
  HDRSHOT_CHECK(QApplication::platformName() == "offscreen");
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.select();
  f.toolbar->findChild<QToolButton*>("castStart")->click();
  auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
  HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast && !host->isVisible());
  const auto request = *f.backend.request;
  CastHostTestAccess::prime(*host, request);
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  qApp->processEvents();
  HDRSHOT_CHECK(!cast_busy() && !f.stop->isVisible() && !f.pause->isVisible() &&
                !f.grip->isVisible() && !f.windows.get(RecordingWindowRole::grip));
  auto* system = host->findChild<QToolButton*>("recordingSystemAudio");
  auto* microphone = host->findChild<QToolButton*>("recordingMicrophoneAudio");
  HDRSHOT_CHECK(system && microphone && system->isVisible() && microphone->isVisible());
  const auto geometry = host->geometry();
  for (auto* control : {microphone, system, microphone, system, system}) {
    control->click();
    HDRSHOT_CHECK(host->geometry() == geometry && f.windows.dynamic[0] && !f.backend.stopped);
  }
  HDRSHOT_CHECK(f.backend.sources.size() == 5 && f.backend.sources.back().command.attempt == request.attempt);
  f.backend.publish(4, RecordingSourcePhase::active, .8f);
  const auto activations = f.activation.activations;
  CastHostTestAccess::exercise(*host);
  HDRSHOT_CHECK(f.activation.activations == activations && f.activation.cast_preparations >= 3);
  HDRSHOT_CHECK(!f.windows.visible_at_release && std::ranges::none_of(f.windows.dynamic,
      [](const auto& ticket) { return ticket.has_value(); }));
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::user);
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(!f.overlay.busy() && !f.overlay.selecting() && !cast_busy());
}

void cast_window_loss_seals_media_and_rejects_stale_tickets() {
  // A native sender may terminate for loss of a fixed window before the
  // dynamic toolbar's own notification. Preserve that exact user message.
  const Error lost{ErrorCode::capture_failed, "test", Retryability::after_recreate,
                   {{"reason", "cast_protection"}}};
  for (bool started : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.select();
    f.share->click();
    auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
    HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
    const auto request = *f.backend.request;
    const auto source = host->source;
    if (started) {
      f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
      CastHostTestAccess::prime(*host, request);
      f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
      CastHostTestAccess::invite(*host);
      f.backend.update(request.attempt, RecordingInterrupted{RecordingInterruption{{}, lost}, RecordingClock::now()});
    }
    f.backend.update(request.attempt, RecordingFailure{lost, {}});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(source->closed() && f.windows.drains == 1);
    if (started) {
      HDRSHOT_CHECK(f.failures.size() == 1 && recording_failure_message(f.failures.front()) ==
                    qtTrId("cast.host.protection"));
    } else {
      auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
      HDRSHOT_CHECK(f.overlay.selecting() && notice && notice->isVisible() &&
                    notice->text() == qtTrId("cast.host.protection"));
    }
  }

  enum class Fail { before_ready, registration, in_registration, protection, in_protection, popup, border, audio,
                    move_bar, move_list };
  for (auto failure : {Fail::before_ready, Fail::registration, Fail::in_registration,
                       Fail::protection, Fail::in_protection, Fail::popup, Fail::border, Fail::audio,
                       Fail::move_bar, Fail::move_list}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.select();
    f.share->click();
    auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
    HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
    const auto request = *f.backend.request;
    const auto source = host->source;
    const auto timer = f.windows.get(RecordingWindowRole::timer)->internalWinId();
    const auto audio = f.windows.get(RecordingWindowRole::audio)->internalWinId();
    if (failure != Fail::before_ready)
      f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    const bool moving = failure == Fail::move_bar || failure == Fail::move_list;
    const bool running = failure == Fail::popup || failure == Fail::border || failure == Fail::audio || moving;
    int protected_count{};
    if (running) {
      CastHostTestAccess::prime(*host, request);
    } else {
      f.windows.fail_registration = failure == Fail::registration;
      f.windows.fail_during_registration = failure == Fail::in_registration;
      CastHostTestAccess::set_protection(*host, [&](QWidget* window) {
        ++protected_count;
        HDRSHOT_CHECK(!window->isVisible() && window->internalWinId() == f.windows.dynamic[0]->native_id);
        if (failure == Fail::in_protection) f.windows.losses.back()();
        return false;  // Even unexpected startup paths cannot start a live transport.
      });
    }
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    if (running) {
      CastHostTestAccess::invite(*host);
      HDRSHOT_CHECK(f.windows.dynamic[1] && f.windows.losses.size() == 2 && host->live());
      const auto retired = f.windows.losses.back();
      const auto old_click = *f.activation.outside_click;
      const auto old = *f.windows.dynamic[1];
      CastHostTestAccess::notify(*host, {{"op","request"},{"id","q"},{"name","X"},{"ip","192.168.1.21"}});
      HDRSHOT_CHECK(!f.windows.dynamic[1] && f.windows.dynamic[2] && f.windows.losses.size() == 3);
      const auto current = *f.windows.dynamic[2];
      HDRSHOT_CHECK(current.scope == request.audio_scope && current.attempt == request.attempt &&
                    current.generation > old.generation && current.widget->isVisible());
      retired();
      old_click();
      f.windows.unregister_cast_window(old);
      HDRSHOT_CHECK(host->live() && !source->closed() && f.windows.dynamic[2] == current);
      HDRSHOT_CHECK(timer == f.windows.get(RecordingWindowRole::timer)->internalWinId() &&
                    audio == f.windows.get(RecordingWindowRole::audio)->internalWinId() &&
                    !f.windows.get(RecordingWindowRole::audio)->isVisible());
      if (moving) {
        auto* grip = host->findChild<QWidget*>("castToolbarGrip");
        HDRSHOT_CHECK(grip && grip->isVisible());
        f.activation.lose_on_move = failure == Fail::move_bar ? host : current.widget;
        f.activation.report_loss = failure == Fail::move_bar ? f.windows.losses.front() : f.windows.losses.back();
        const auto at = grip->mapToGlobal(grip->rect().center());
        pointer_at(grip, QEvent::MouseButtonPress, at);
        pointer_at(grip, QEvent::MouseMove, at + QPoint(0, 41));
        HDRSHOT_CHECK(!f.activation.lose_on_move && source->closed() && !host->isVisible());
      } else if (failure == Fail::border) f.overlay.border_lost(RecordingClock::now());
      else if (failure == Fail::audio)
        CastHostTestAccess::notify(*host, {{"op","end"},{"reason","unsafe_audio"}});
      else f.windows.losses.back()();
    } else {
      HDRSHOT_CHECK(protected_count == (failure == Fail::protection || failure == Fail::in_protection ? 1 : 0));
      HDRSHOT_CHECK(!host->isVisible());
      if (failure == Fail::before_ready)
        HDRSHOT_CHECK(f.windows.losses.empty() && request.scope_gate->interrupted());
    }
    HDRSHOT_CHECK(source->closed() && !cast_busy());
    qApp->processEvents();
    HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::interrupted);
    HDRSHOT_CHECK(!f.windows.visible_at_release && std::ranges::none_of(f.windows.dynamic,
        [](const auto& ticket) { return ticket.has_value(); }));
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.windows.drains == 1 && f.failures.size() == 1);
    HDRSHOT_CHECK(recording_failure_message(f.failures.front()) ==
                  qtTrId(failure == Fail::audio ? "cast.host.unsafe_audio" : "cast.host.protection"));
    for (const auto& stale : f.windows.losses) stale();
    HDRSHOT_CHECK(f.failures.size() == 1);
  }
}

void cast_controls_retry_exclusion_without_stopping_the_share() {
  enum class Fault { registration, in_registration, protection, in_protection, replaced_popup, new_handle };
  for (auto fault : {Fault::registration, Fault::in_registration, Fault::protection,
                     Fault::in_protection, Fault::replaced_popup, Fault::new_handle}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.windows.best_effort = true;
    f.select();
    f.share->click();
    auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
    HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
    const auto request = *f.backend.request;
    const auto source = host->source;
    f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    f.windows.fail_registration = fault == Fault::registration;
    f.windows.fail_during_registration = fault == Fault::in_registration;
    const auto join = [&] {
      CastHostTestAccess::notify(*host, {{"op","request"},{"id","q"},{"name","Viewer"},{"ip","192.168.1.21"}});
    };
    int protections{};
    CastHostTestAccess::prime(*host, request, [&](QWidget* widget) {
      ++protections;
      HDRSHOT_CHECK(!widget->isVisible() && widget->internalWinId());
      if (fault == Fault::new_handle && widget == host) {
        CastHostTestAccess::recreate_handle(*host);
        f.windows.losses.back()();
      }
      if (fault == Fault::in_protection) f.windows.losses.back()();
      if (fault == Fault::replaced_popup && widget->objectName() == "castInvitation") join();
      return false;
    });
    auto* stop = host->findChild<QToolButton*>("castStop");
    HDRSHOT_CHECK(stop && stop->isVisible() && stop->isEnabled() && !source->closed());
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    CastHostTestAccess::invite(*host);
    if (fault != Fault::replaced_popup) {
      auto* invitation = CastHostTestAccess::popup(*host);
      HDRSHOT_CHECK(invitation && invitation->isVisible());
      bool masked{};
      for (const auto* label : invitation->findChildren<QLabel*>()) {
        HDRSHOT_CHECK(!label->text().contains("SSC2-") && !label->text().contains(QString(32, 'a')));
        masked |= label->text() == "••••  ••••  ••••";
      }
      HDRSHOT_CHECK(masked);
      join();
    }
    auto* list = CastHostTestAccess::popup(*host);
    HDRSHOT_CHECK(list && list->isVisible() && list->objectName() == "castAudience");
    auto* allow = list->findChild<QPushButton*>("allow");
    HDRSHOT_CHECK(allow && allow->isEnabled() && host->live() && !source->closed() && !f.backend.stopped);
    HDRSHOT_CHECK(f.windows.registrations == 3);
    HDRSHOT_CHECK(protections == (f.windows.fail_registration || f.windows.fail_during_registration ? 0 : 3));
    const auto before = host->pos();
    drag_by(host->findChild<QWidget*>("castToolbarGrip"), {0, 20});
    HDRSHOT_CHECK(before != host->pos() && CastHostTestAccess::popup(*host) == list);

    // Binding failures need a new ticket, even on an already visible window.
    // A native exclusion failure on a valid binding is retried by the adapter.
    f.windows.fail_registration = f.windows.fail_during_registration = false;
    const int expected = fault == Fault::new_handle ? 1 :
        (fault == Fault::protection || fault == Fault::replaced_popup ? 0 : 2);
    int retries{};
    CastHostTestAccess::set_protection(*host, [&](QWidget* widget) {
      HDRSHOT_CHECK(widget->isVisible() && widget->internalWinId());
      ++retries;
      return true;
    });
    CastHostTestAccess::tick(*host);
    HDRSHOT_CHECK(retries == expected && f.windows.dynamic[0] && !f.windows.dynamic[1] && f.windows.dynamic[2]);
    const auto bar = *f.windows.dynamic[0];
    const auto prior = *f.windows.dynamic[2];
    const auto lost = f.windows.current_loss[2];
    lost();
    HDRSHOT_CHECK(!f.windows.dynamic[2] && host->live() && !source->closed() && allow->isEnabled());
    CastHostTestAccess::tick(*host);
    HDRSHOT_CHECK(f.windows.dynamic[2] && f.windows.dynamic[2]->generation > prior.generation);
    const auto replacement = f.windows.dynamic[2];
    lost();
    f.windows.unregister_cast_window(prior);
    CastHostTestAccess::tick(*host);
    HDRSHOT_CHECK(retries == expected + 1 && f.windows.dynamic[0] == bar && f.windows.dynamic[2] == replacement);
    if (fault == Fault::new_handle) {
      // The handle has changed, but the loss callback has not arrived yet.
      const auto old_bar_loss = f.windows.current_loss[0];
      CastHostTestAccess::recreate_handle(*host);
      CastHostTestAccess::tick(*host);
      old_bar_loss();
      HDRSHOT_CHECK(f.windows.dynamic[0] && f.windows.dynamic[0]->generation > bar.generation &&
                    f.windows.dynamic[0]->native_id == host->internalWinId() && f.windows.dynamic[2] == replacement);
    }
    allow->click();
    HDRSHOT_CHECK(!allow->isEnabled() && !source->closed() && !f.backend.stopped);
    CastHostTestAccess::notify(*host, {{"op","joined"},{"id","q"}});
    HDRSHOT_CHECK(stop->isVisible() && stop->isEnabled() && !source->closed() && !cast_busy());
    stop->click();
    HDRSHOT_CHECK(source->closed() && !f.windows.visible_at_release);
    qApp->processEvents();
    HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::user);
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.windows.drains == 1 && f.failures.empty());
  }
}

void best_effort_cast_still_requires_a_stop_control_and_valid_source() {
  enum class Fault { missing_stop, missing_window, display, protection, in_popup, audio };
  for (auto fault : {Fault::missing_stop, Fault::missing_window, Fault::display,
                     Fault::protection, Fault::in_popup, Fault::audio}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.windows.best_effort = true;
    f.select();
    f.share->click();
    auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
    HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
    const auto request = *f.backend.request;
    const auto source = host->source;
    f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    CastHostTestAccess::prime(*host, request);
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    if (fault == Fault::in_popup) {
      CastHostTestAccess::set_protection(*host, [&](QWidget*) {
        f.overlay.border_lost(RecordingClock::now());
        return false;
      });
      CastHostTestAccess::invite(*host);
    } else if (fault == Fault::display)
      host->update_session(CastHostTestAccess::state_for(request), nullptr, {});
    else if (fault == Fault::protection) f.overlay.border_lost(RecordingClock::now());
    else if (fault == Fault::audio)
      CastHostTestAccess::notify(*host, {{"op","end"},{"reason","unsafe_audio"}});
    else {
      if (fault == Fault::missing_stop) {
        CastHostTestAccess::invite(*host);
        host->findChild<QToolButton*>("castStop")->setEnabled(false);
      } else host->hide();
      CastHostTestAccess::tick(*host);
    }
    HDRSHOT_CHECK(source->closed() && !cast_busy());
    qApp->processEvents();
    HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::interrupted);
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.windows.drains == 1 && f.failures.size() == 1);
  }
}

void cast_reports_failure(const QString& reason, bool ready,
                          const QString& failure, const char* message_id) {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  f.select();
  f.share->click();
  auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
  HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
  CastHostTestAccess::prime(*host, request);
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  const auto source = host->source;
  if (ready) CastHostTestAccess::invite(*host);
  HDRSHOT_CHECK(host->live() == ready);
  CastHostTestAccess::notify(*host, {{"op", "end"}, {"reason", reason}});
  HDRSHOT_CHECK(source->closed() && !host->live() && host->failure() == failure && !cast_busy());
  qApp->processEvents();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::interrupted);
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
  f.backend.update(request.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.failures.size() == 1 && recording_failure_message(f.failures.front()) == qtTrId(message_id));
}

void cast_reports_failures_by_phase() {
  cast_reports_failure("incompatible", false, "cast_incompatible", "cast.host.incompatible");
  cast_reports_failure("lost", true, "cast_network", "cast.host.network_lost");
  cast_reports_failure("unsupported", true, "cast_video_unsupported", "cast.host.video_unsupported");
}

void cast_popup_uses_real_monotonic_deadlines() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.select();
  f.share->click();
  auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
  HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
  const auto request = *f.backend.request;
  CastHostTestAccess::prime(*host, request);
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  CastHostTestAccess::timed(*host);
}

void closing_share_toolbar_revokes_the_media_source() {
  CastHost bar(nullptr, nullptr);
  auto source = bar.source;
  const std::array<std::uint8_t, 28> idr{
      0,0,0,1,0x40,1,0x80, 0,0,0,1,0x42,1,0x80,
      0,0,0,1,0x44,1,0x80, 0,0,0,1,0x26,1,0x80};
  const std::array<std::uint8_t, 7> frame{0,0,0,1,2,1,0x80};
  HDRSHOT_CHECK(source->configure_video(1920, 1080, CastPreference::smooth, CastFrameRate::fps_60));
  const auto plan = source->video_plan();
  HDRSHOT_CHECK(plan.admission_revision == 0);
  HDRSHOT_CHECK(!source->video(plan, 0, false, frame, 0));
  HDRSHOT_CHECK(source->take().isEmpty());
  HDRSHOT_CHECK(source->video(plan, 1, true, idr, 0));
  HDRSHOT_CHECK(source->take().startsWith('I'));
  HDRSHOT_CHECK(source->video(plan, 2, false, frame, 0));
  bool stopped = false;
  bar.stop = [&](bool failure) { stopped = !failure; };
  bar.show();
  HDRSHOT_CHECK(bar.close());
  HDRSHOT_CHECK(source->closed() && !source->video(plan, 3, true, idr, 0));
  HDRSHOT_CHECK(source->take().isEmpty());
  qApp->processEvents();
  HDRSHOT_CHECK(stopped);
}

void audience_clock_and_invitation_contract() {
  CastClock clock;
  HDRSHOT_CHECK(clock.seconds(0) == 600 && !clock.expired(599999) && clock.expired(600000));
  clock.audience(true, 5000);
  clock.audience(true, 9000);
  HDRSHOT_CHECK(clock.seconds(140000) == 135);
  clock.audience(false, 140000);
  HDRSHOT_CHECK(clock.seconds(140000) == 600 && !clock.expired(739999));
  clock.audience(true, 157000);
  HDRSHOT_CHECK(clock.seconds(158000) == 136 && clock.seconds(3757000) == 3735);
  const auto key = QStringLiteral("SSC2-192.168.1.20-14000-13000-640x480-10-420-pq-1-") +
      QString(32,'a') + '-' + QString(64,'b') + '-' + QString(64,'c');
  const auto canonical = parse_cast_invitation(key);
  HDRSHOT_CHECK(canonical.second == "192.168.1.20" && parse_cast_invitation(canonical.first) == canonical);
  const auto legacy = parse_cast_invitation(QString(key).replace("SSC2-", "SSC1-"));
  HDRSHOT_CHECK(legacy.second == canonical.second && legacy.first != canonical.first &&
                parse_cast_invitation(legacy.first) == legacy);
  const auto routed = parse_cast_invitation(QString(key).replace("192.168.1.20", "8.8.8.8"));
  HDRSHOT_CHECK(routed.second == "8.8.8.8" && parse_cast_invitation(routed.first) == routed);
  for (auto bad : {QString(key).replace("14000", "99999"), QString(key).replace("-10-", "-8-"),
                   QString(key).replace("192.168.1.20", "224.0.0.1"),
                   QString(key).replace("192.168.1.20", "127.0.0.1"),
                   QString(key).replace("192.168.1.20", "0.0.0.0"), key.left(key.size()-1),
                   QString("SeriousShot 192.168.1.19 ") + key})
    HDRSHOT_CHECK(parse_cast_invitation(bad).first.isEmpty());
}

constexpr QPoint window_point{100, 90};
constexpr PixelRect front_window{160, 140, 180, 120};
constexpr PixelRect back_window{120, 100, 420, 300};
constexpr WindowCandidate front_candidate{1, DisplayId{1}, front_window, 0};
constexpr WindowCandidate back_candidate{2, DisplayId{1}, back_window, 1};

void hover_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton);
}

void press_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
}

void release_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseButtonRelease, at, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
}

void check_recording_roi(const Fixture& f, PixelRect expected) {
  HDRSHOT_CHECK(f.backend.pending.size() == 1);
  const auto& selection = f.backend.pending.front().first.selection;
  HDRSHOT_CHECK(selection.display.id == DisplayId{1} && selection.local_pixels == expected);
}

QWidget* recording_surface_on(const RecordingScreen& screen) {
  for (auto* widget : QApplication::topLevelWidgets())
    if (widget->isVisible() && widget->objectName() == "recordingSelectionSurface" &&
        widget->geometry() == screen.screen->geometry()) return widget;
  return nullptr;
}

void open_dual_recording(Fixture& f, RecordingCatalog& catalog, int trigger) {
  HDRSHOT_CHECK(QGuiApplication::platformName() == "offscreen");
  const auto screens = QGuiApplication::screens();
  HDRSHOT_CHECK(screens.size() == 2 && screens.front() == QApplication::primaryScreen());
  escape(f.surface);
  f.backend.defer_queries = true;
  auto right = primary_recording_screen();
  right.screen = screens.at(1);
  const auto bounds = right.screen->geometry();
  HDRSHOT_CHECK(screens.front()->geometry().right() + 1 == bounds.left());
  right.display.id = {2};
  right.display.desktop_frame_points = {double(bounds.x()), double(bounds.y()),
                                         double(bounds.width()), double(bounds.height())};
  right.display.capture_size_px = {bounds.width() * 2, bounds.height() * 2};
  f.screens.push_back(right);

  // Cursor movement is confined to the offscreen plugin's two virtual displays.
  QCursor::setPos(screens.at(trigger)->geometry().center());
  HDRSHOT_CHECK(QGuiApplication::screenAt(QCursor::pos()) == screens.at(trigger));
  const auto open = [&] { f.overlay.open(f.screens, f.prefs, {SessionId{505}, &catalog}); };
  auto request = trigger == 0 ? f.overlay.prepare_panel_request(open, [] {})
                              : f.overlay.prepare_hotkey(RecordingClock::now(), open, [] {});
  HDRSHOT_CHECK(bool(request));
  request();
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  const auto& displays = catalog.requests.front().displays.displays;
  HDRSHOT_CHECK(displays.size() == 2);
  for (const auto& screen : f.screens) {
    HDRSHOT_CHECK(recording_surface_on(screen));
    HDRSHOT_CHECK(std::ranges::find(displays, screen.display) != displays.end());
  }
}

void first_press_picks_the_display_for_drag_or_window_click() {
  enum class Gesture { manual_drag, drag_from_window, click_window };
  for (const auto target : {1, 0}) {
    for (const auto gesture : {Gesture::manual_drag, Gesture::drag_from_window, Gesture::click_window}) {
      RecordingCatalog catalog;
      Fixture f;
      open_dual_recording(f, catalog, 1 - target);
      if (gesture != Gesture::manual_drag) {
        catalog.complete(0, {front_candidate, {2, DisplayId{2}, back_window, 1}});
        qApp->processEvents();
      }
      const auto& screen = f.screens.at(static_cast<std::size_t>(target));
      auto* surface = recording_surface_on(screen);
      HDRSHOT_CHECK(surface);
      QCursor::setPos(surface->mapToGlobal(window_point));
      hover_recording_surface(surface, window_point);
      HDRSHOT_CHECK(f.backend.pending.empty());
      press_recording_surface(surface, window_point);
      HDRSHOT_CHECK(!f.toolbar->isVisible() && f.backend.pending.empty());

      PixelRect expected = target == 1 ? back_window : front_window;
      QPoint end = window_point;
      if (gesture != Gesture::click_window) {
        // Qt keeps the grab on the originating surface across the seam.
        end = {target == 1 ? -50 : surface->width() + 50, 192};
        QCursor::setPos(surface->mapToGlobal(end));
        HDRSHOT_CHECK(QGuiApplication::screenAt(QCursor::pos()) == f.screens.at(static_cast<std::size_t>(1 - target)).screen.data());
        mouse(surface, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
        expected = target == 1 ? PixelRect{0, 180, 200, 204}
                               : PixelRect{200, 180, screen.display.capture_size_px.width - 200, 204};
      }
      release_recording_surface(surface, end);
      HDRSHOT_CHECK(f.toolbar->isVisible() && f.backend.pending.size() == 1);
      const auto& selection = f.backend.pending.front().first.selection;
      HDRSHOT_CHECK(selection.display == screen.display && selection.local_pixels == expected);
      escape(surface);
    }
  }
}

void abandoned_first_press_allows_a_different_display() {
  for (const bool cancelled : {false, true}) {
    RecordingCatalog catalog;
    Fixture f;
    open_dual_recording(f, catalog, 0);
    auto* right = recording_surface_on(f.screens.back());
    HDRSHOT_CHECK(right);
    press_recording_surface(right, window_point);
    if (cancelled) {
      QEvent ungrab(QEvent::UngrabMouse);
      QApplication::sendEvent(right, &ungrab);
      release_recording_surface(right, {286, 192});
    } else {
      release_recording_surface(right, window_point);
    }
    HDRSHOT_CHECK(f.backend.pending.empty());
    auto* left = recording_surface_on(f.screens.front());
    HDRSHOT_CHECK(left);
    drag(left, {31, 41}, {286, 192});
    check_recording_roi(f, {62, 82, 510, 302});
    escape(left);
  }
}

// Fixture geometry is in logical points. Sample the centre of each point in
// the original grab, without rescaling its colours or its alpha channel.
QColor logical_pixel(const QImage& image, int x, int y) {
  const auto scale = image.devicePixelRatio();
  const QPoint pixel{static_cast<int>((x + 0.5) * scale), static_cast<int>((y + 0.5) * scale)};
  HDRSHOT_CHECK(image.rect().contains(pixel));
  return image.pixelColor(pixel);
}

QColor logical_pixel(const QImage& image, QPoint point) {
  return logical_pixel(image, point.x(), point.y());
}

void check_recording_selection_paint(const QImage& image, QRect box, bool confirmed = false) {
  HDRSHOT_CHECK(QRect(QPoint(), image.deviceIndependentSize().toSize()).contains(box.adjusted(0, 0, 0, 1)));
  const QColor red("#D32F2F");
  const QColor shade(0, 0, 0, 86);
  const int x = box.left() + box.width() / 4;
  const int y = box.top() + box.height() / 4;
  // The fixture maps four capture pixels to two logical points.
  for (int inset : {0, 1}) {
    HDRSHOT_CHECK(logical_pixel(image, box.left() + inset, y) == red);
    HDRSHOT_CHECK(logical_pixel(image, box.right() - inset, y) == red);
    HDRSHOT_CHECK(logical_pixel(image, x, box.top() + inset) == red);
    HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() - inset) == red);
  }
#ifdef Q_OS_WIN
  const QColor interior(0, 0, 0, 1);  // Nonzero alpha keeps a layered HWND hittable.
#else
  const QColor interior(Qt::transparent);
#endif
  HDRSHOT_CHECK(logical_pixel(image, box.left() + 2, y) == interior);
  HDRSHOT_CHECK(logical_pixel(image, box.right() - 2, y) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.top() + 2) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() - 2) == interior);
  HDRSHOT_CHECK(logical_pixel(image, box.center()) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() + 1) == shade);
  HDRSHOT_CHECK(logical_pixel(image, box.center().x(), box.bottom() + 1) == (confirmed ? red : shade));
}

void original_recording_open_keeps_manual_click_and_short_drag() {
  Fixture f;
  f.backend.defer_queries = true;
  hover_recording_surface(f.surface, window_point);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  press_recording_surface(f.surface, window_point);
  mouse(f.surface, QEvent::MouseMove, window_point + QPoint(50, 40), Qt::NoButton, Qt::LeftButton);
  check_recording_selection_paint(f.surface->grab().toImage(), {window_point, QSize(50, 40)});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  drag(f.surface, window_point, window_point + QPoint(1, 2));
  check_recording_roi(f, {200, 180, 2, 4});
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

void catalog_hover_previews_then_click_commits_the_front_window_once() {
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(catalog.requests.size() == 1 && catalog.requests[0].session_id == SessionId{501});
  HDRSHOT_CHECK(catalog.requests[0].displays.displays.size() == 1 &&
                catalog.requests[0].displays.displays[0] == f.screens[0].display);
  const auto idle = f.surface->grab().toImage();
  constexpr WindowCandidate edge_candidate{3, DisplayId{1}, {0, 0, 100, 80}, 2};
  catalog.complete(0, {back_candidate, edge_candidate, front_candidate});
  qApp->processEvents();

  const QRect front_box(80, 70, 90, 60);
  hover_recording_surface(f.surface, window_point);
  const auto hover = f.surface->grab().toImage();
  check_recording_selection_paint(hover, front_box);
  for (const auto point : {QPoint(112, 85), QPoint(153, 112), window_point}) {
    hover_recording_surface(f.surface, point);
    HDRSHOT_CHECK(f.surface->grab().toImage() == hover);
  }
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  hover_recording_surface(f.surface, {280, 230});
  HDRSHOT_CHECK(f.surface->grab().toImage() == idle);

  hover_recording_surface(f.surface, {10, 10});
  check_recording_selection_paint(f.surface->grab().toImage(), {0, 0, 50, 40});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  // Leave must clear the uncommitted candidate without selecting or querying.
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(f.surface, &leave);
  HDRSHOT_CHECK(f.surface->grab().toImage() == idle);
  press_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.surface->grab().toImage() == hover &&
                f.backend.pending.empty() && !f.toolbar->isVisible());
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
  check_recording_selection_paint(f.surface->grab().toImage(), front_box, true);
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

#ifdef Q_OS_WIN
// Offscreen sendEvent tests bypass the layered HWND's per-pixel hit test.
// Run explicitly on an interactive desktop with --windows-hover-hit-test.
void windows_hover_hit_test() {
  HDRSHOT_CHECK(QGuiApplication::platformName() == "windows");
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, true, {}, &catalog);
  f.backend.defer_queries = true;
  const auto screen = f.screens.front().screen->availableGeometry();
  f.surface->setGeometry(QRect(screen.topLeft() + QPoint(20, 20), QSize(360, 240)));
  f.surface->raise();
  const auto size = f.screens.front().display.capture_size_px;
  const PixelRect candidate{size.width / 4, size.height / 4, size.width / 2, size.height / 2};
  catalog.complete(0, {{1, DisplayId{1}, candidate, 0}});
  qApp->processEvents();
  const auto hwnd = reinterpret_cast<HWND>(f.surface->winId());
  const auto check_hit = [&](QPoint point) {
    const auto scale = f.surface->devicePixelRatioF();
    POINT native{qRound(point.x() * scale), qRound(point.y() * scale)};
    HDRSHOT_CHECK(ClientToScreen(hwnd, &native));
    HDRSHOT_CHECK(WindowFromPoint(native) == hwnd);
  };
  hover_recording_surface(f.surface, {10, 10});
  qApp->processEvents();
  check_hit(window_point);
  for (int i = 0; i < 24; ++i) {
    const QPoint point(108 + i * 6, 95 + i);
    check_hit(point);
    hover_recording_surface(f.surface, point);
    qApp->processEvents();
    check_hit(point);
    check_hit({300, 170});  // Outside the candidate, still inside the shade.
  }
  HDRSHOT_CHECK(catalog.requests.size() == 1 && f.backend.pending.empty());
  check_hit(window_point);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  qApp->processEvents();
  check_recording_roi(f, candidate);
  check_hit(window_point);
  const auto& [query, complete] = f.backend.pending.front();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  qApp->processEvents();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.windows.handoff);
  const auto attempt = f.backend.request->attempt;
  f.cancel->click();
  f.backend.update(attempt, RecordingCancelled{});
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && !f.windows.handoff);
  check_hit(window_point);
}
#endif

void crossing_the_candidate_threshold_keeps_manual_drag_after_moving_back() {
  RecordingCatalog catalog;
  catalog.synchronous = std::vector{front_candidate};
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  qApp->processEvents();
  hover_recording_surface(f.surface, window_point);
  const auto hover = f.surface->grab().toImage();
  press_recording_surface(f.surface, window_point);
  const auto across_threshold = window_point + QPoint(8, 3);
  mouse(f.surface, QEvent::MouseMove, across_threshold, Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(f.surface->grab().toImage() != hover &&
                f.backend.pending.empty() && !f.toolbar->isVisible());
  mouse(f.surface, QEvent::MouseMove, window_point + QPoint(50, 40), Qt::NoButton, Qt::LeftButton);
  check_recording_selection_paint(f.surface->grab().toImage(), {window_point, QSize(50, 40)});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  const auto close_to_anchor = window_point + QPoint(2, 3);
  mouse(f.surface, QEvent::MouseMove, close_to_anchor, Qt::NoButton, Qt::LeftButton);
  release_recording_surface(f.surface, close_to_anchor);
  check_recording_roi(f, {200, 180, 4, 6});
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

void empty_failed_and_blocked_catalogs_keep_short_manual_drags() {
  enum class CatalogResult { empty, failed, blocked };
  for (const auto result : {CatalogResult::empty, CatalogResult::failed, CatalogResult::blocked}) {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    if (result == CatalogResult::failed) {
      catalog.fail(0);
    } else if (result == CatalogResult::blocked) {
      auto blocker = front_candidate;
      blocker.role = WindowHitRole::blocker;
      catalog.complete(0, {back_candidate, blocker});
    } else {
      catalog.complete(0, {});
    }
    qApp->processEvents();
    press_recording_surface(f.surface, window_point);
    release_recording_surface(f.surface, window_point);
    HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
    drag(f.surface, window_point, window_point + QPoint(1, 2));
    check_recording_roi(f, {200, 180, 2, 4});
  }
}

void late_catalog_cannot_steal_a_manual_press_and_old_open_cannot_replace_new() {
  {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    press_recording_surface(f.surface, window_point);
    catalog.complete(0, {front_candidate});
    qApp->processEvents();
    HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
    release_recording_surface(f.surface, window_point + QPoint(1, 2));
    check_recording_roi(f, {200, 180, 2, 4});
  }
  {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    escape(f.surface);
    catalog.check_cancelled(0);
    f.overlay.open(f.screens, f.prefs, {SessionId{502}, &catalog});
    f.find_surface();
    HDRSHOT_CHECK(catalog.requests.size() == 2 && catalog.requests[1].session_id == SessionId{502});
    catalog.complete(1, {front_candidate});
    catalog.complete(0, {back_candidate});
    qApp->processEvents();
    press_recording_surface(f.surface, window_point);
    release_recording_surface(f.surface, window_point);
    check_recording_roi(f, front_window);
  }
}

void settings_pause_cancels_pending_catalog_and_refreshes_once_on_return() {
  RecordingCatalog catalog;
  int refreshes = 0;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog, [&] { ++refreshes; });
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(refreshes == 1);
  press_recording_surface(f.surface, window_point);
  f.overlay.set_settings_active(true);
  catalog.check_cancelled(0);
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  HDRSHOT_CHECK(!f.surface->isVisible() && f.backend.pending.empty());
  f.overlay.set_settings_active(false);
  qApp->processEvents();
  HDRSHOT_CHECK(f.surface->isVisible() && refreshes == 2 && catalog.requests.size() == 2);
  release_recording_surface(f.surface, window_point + QPoint(20, 20));
  HDRSHOT_CHECK(f.backend.pending.empty());
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void display_topology_invalidates_installed_catalog_and_discards_pressed_gesture() {
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  auto moved = f.screens;
  moved.front().display.desktop_frame_points.x -= 125;
  f.overlay.update_displays(moved, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 2);
  HDRSHOT_CHECK(catalog.requests[0].displays.generation != catalog.requests[1].displays.generation);
  HDRSHOT_CHECK(catalog.requests[1].displays.displays[0].desktop_frame_points ==
                moved.front().display.desktop_frame_points);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void catalog_rejects_a_mixed_qt_and_quartz_topology() {
  auto native_screen = primary_recording_screen();
  const auto aligned = native_screen.display.desktop_frame_points;
  native_screen.catalog_frame_points = aligned;
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog, {},
            [&] { return std::vector{native_screen}; });
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(catalog.requests.size() == 1);

  // The Quartz provider has advanced before Qt and the Mac notification's
  // update_displays call. The Qt event must retire the old request immediately.
  native_screen.catalog_frame_points->x -= 125;
  auto* screen = native_screen.screen.data();
  HDRSHOT_CHECK(QMetaObject::invokeMethod(
      screen, "geometryChanged", Qt::DirectConnection, Q_ARG(QRect, screen->geometry())));
  catalog.check_cancelled(0);
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty());

  // Exercise notification reconciliation while the fresh source disagrees,
  // followed by a coherent snapshot. Only that snapshot can reach the catalog.
  f.overlay.update_displays(std::span{&native_screen, 1}, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  native_screen.catalog_frame_points = aligned;
  f.overlay.update_displays(std::span{&native_screen, 1}, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 2 &&
                catalog.requests[1].displays.displays[0].desktop_frame_points == aligned);
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void reopened_catalog_retries_a_retiring_worker_once() {
  using namespace std::chrono_literals;
  const Error busy{ErrorCode::precondition_failed, "test", Retryability::never,
                   {{"reason", "metadata_query_busy"}}};
  const auto wait_for_retry = [] {
    QEventLoop delay;
    QTimer::singleShot(400ms, &delay, &QEventLoop::quit);
    delay.exec();
  };
  for (const bool worker_recovers : {true, false}) {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    escape(f.surface);
    catalog.check_cancelled(0);
    f.overlay.open(f.screens, f.prefs, {SessionId{502}, &catalog});
    f.find_surface();
    HDRSHOT_CHECK(catalog.requests.size() == 2);

    catalog.fail(1, busy);
    qApp->processEvents();
    HDRSHOT_CHECK(catalog.requests.size() == 2);
    catalog.complete(0, {back_candidate});
    wait_for_retry();
    HDRSHOT_CHECK(catalog.requests.size() == 3);
    const auto& retry = catalog.requests[2];
    HDRSHOT_CHECK(retry.session_id == SessionId{502} &&
                  retry.operation_id != catalog.requests[1].operation_id &&
                  retry.displays == catalog.requests[1].displays);
    if (worker_recovers) {
      catalog.complete(2, {front_candidate});
      qApp->processEvents();
      press_recording_surface(f.surface, window_point);
      release_recording_surface(f.surface, window_point);
      check_recording_roi(f, front_window);
    } else {
      catalog.fail(2, busy);
      wait_for_retry();
      HDRSHOT_CHECK(catalog.requests.size() == 3);
      drag(f.surface, window_point, window_point + QPoint(1, 2));
      check_recording_roi(f, {200, 180, 2, 4});
    }
  }
}

void selecting_cancel_and_escape_cover_focused_widgets() {
  {
    Fixture f;
    escape(f.surface);
    HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible()) && !f.toolbar->isVisible());
  }
  for (int target : {0, 1, 2}) {
    Fixture f; f.select();
    auto* separator = f.toolbar->findChild<QFrame*>("recordingCancelSeparator");
    HDRSHOT_CHECK(separator && separator->isVisible() && separator->property("toolbarSeparator").toBool());
    HDRSHOT_CHECK(f.cancel->property("cancelAction").toBool());
    HDRSHOT_CHECK(f.cancel->property("toolbarSymbol").toString() == "cancel");
    HDRSHOT_CHECK(separator->geometry().right() < f.cancel->geometry().left());
    QWidget* focused = target == 0 ? static_cast<QWidget*>(f.begin) : target == 1 ? static_cast<QWidget*>(f.mode) : static_cast<QWidget*>(f.toolbar);
    focused->setFocus(); escape(focused);
    HDRSHOT_CHECK(!f.overlay.busy() && !f.toolbar->isVisible() && (!f.surface || !f.surface->isVisible()));
  }
  { Fixture f; f.select(); f.cancel->click(); HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible())); }
}

void popup_escape_is_consumed_before_selection_escape() {
  Fixture f; f.select();
  f.mode->showPopup(); qApp->processEvents();
  auto* list = check_open_menu(f.toolbar, f.mode);
  escape(list);
  HDRSHOT_CHECK(f.overlay.selecting() && f.surface->isVisible() && f.toolbar->isVisible());
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !f.backend.request);
  escape(f.mode);
  HDRSHOT_CHECK(!f.overlay.busy());
}

void popup_commits_the_shared_list_selection_once() {
  Fixture f;
  std::vector<RecordingRange> saved;
  f.overlay.set_range_confirmed_handler([&](auto range) { saved.push_back(range); });
  auto setup = f.prefs;
  setup.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  f.overlay.apply_settings(setup);
  f.select();
  int commits = 0;
  QObject::connect(f.mode, &QComboBox::currentIndexChanged, f.mode, [&](int) { ++commits; });
  f.mode->showPopup();
  auto* list = check_open_menu(f.toolbar, f.mode);
  const auto hdr = qtTrId("recording.hdr");
  const auto p3 = qtTrId("recording.sdr_p3");
  HDRSHOT_CHECK(f.mode->currentText() == hdr);
  HDRSHOT_CHECK(list->model()->index(0, 0).data().toString() == hdr);
  HDRSHOT_CHECK(list->model()->index(1, 0).data().toString() == p3);
  for (int key : {Qt::Key_Down, Qt::Key_Return}) {
    QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
    QApplication::sendEvent(list, &event);
  }
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.overlay.selecting() && commits == 1);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.mode->currentText() == p3);

  f.mode->showPopup();
  list = check_open_menu(f.toolbar, f.mode);
  const auto hdr_row = list->visualRect(f.mode->model()->index(0, f.mode->modelColumn())).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, hdr_row, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, hdr_row, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.overlay.selecting() && commits == 2);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && f.mode->currentText() == hdr);

  for (const auto [key, expected] : {std::pair{Qt::Key_End, 1}, std::pair{Qt::Key_Home, 0}}) {
    QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
    QApplication::sendEvent(f.mode, &event);
    HDRSHOT_CHECK(f.mode->currentIndex() == expected && !visible_menu(f.toolbar));
  }
  HDRSHOT_CHECK(commits == 4 && !f.backend.request);

  f.overlay.apply_settings(f.prefs);
  f.mode->showPopup();
  list = check_open_menu(f.toolbar, f.mode);
  const auto bt709 = qtTrId("recording.sdr_709");
  HDRSHOT_CHECK(list->model()->index(1, 0).data().toString() == bt709);
  const auto sdr_row = list->visualRect(list->model()->index(1, 0)).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, sdr_row, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, sdr_row, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.mode->currentIndex() == 1);
  HDRSHOT_CHECK(f.mode->currentText() == bt709 && commits == 5 && !f.backend.request);
  HDRSHOT_CHECK((saved == std::vector{RecordingRange::sdr, RecordingRange::hdr, RecordingRange::sdr,
                                      RecordingRange::hdr, RecordingRange::sdr}));
}

void mode_key(QWidget* widget, int key, const QString& text = {}) {
  QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier, text);
  QApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void wheel_mode(QComboBox* mode, int delta) {
  const auto center = mode->rect().center();
  QWheelEvent event(center, mode->mapToGlobal(center), {}, {0, delta},
                    Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
  QApplication::sendEvent(mode, &event);
  QApplication::processEvents();
}

QListView* open_mode_menu(Fixture& f) {
  f.mode->showPopup();
  return check_open_menu(f.toolbar, f.mode);
}

void confirm_mode_by_mouse(Fixture& f, int row) {
  auto* list = open_mode_menu(f);
  const auto point = list->visualRect(list->model()->index(row, 0)).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
  QApplication::processEvents();
}

void only_confirmed_modes_persist_and_same_row_retries_without_probing() {
  Fixture f;
  std::vector<RecordingRange> attempts;
  f.overlay.set_range_confirmed_handler([&](RecordingRange range) {
    attempts.push_back(range);
    if (attempts.size() > 1) f.prefs.recording_range = range; // first sync failed
  });
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0);
  auto* list = open_mode_menu(f);
  const auto point = list->visualRect(list->model()->index(1, 0)).center();
  mouse(list->viewport(), QEvent::MouseMove, point, Qt::NoButton, Qt::NoButton);
  mode_key(list, Qt::Key_Down);
  escape(list);
  f.mode->setCurrentIndex(1);
  f.mode->setCurrentIndex(0);
  f.overlay.apply_settings(f.prefs);
  qApp->processEvents();
  HDRSHOT_CHECK(attempts.empty() && f.begin->isEnabled());

  f.backend.defer_queries = true;
  confirm_mode_by_mouse(f, 1);
  HDRSHOT_CHECK(attempts == std::vector{RecordingRange::sdr} && !f.prefs.recording_range);
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled());
  const auto& [query, callback] = f.backend.pending.front();
  HDRSHOT_CHECK(query.format.range == RecordingRange::sdr);
  RecordingBackend::answer(query, callback, RecordingChroma::yuv420);
  f.overlay.apply_settings(f.prefs);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.begin->isEnabled());
  mode_key(open_mode_menu(f), Qt::Key_Return);
  HDRSHOT_CHECK(attempts.size() == 2 && f.prefs.recording_range == RecordingRange::sdr);
  mode_key(open_mode_menu(f), Qt::Key_Space);
  confirm_mode_by_mouse(f, 1);
  HDRSHOT_CHECK(attempts.size() == 4 && f.backend.pending.size() == 1 && f.begin->isEnabled());
  f.backend.defer_queries = false;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && attempts.size() == 4);
  wheel_mode(f.mode, 120);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && attempts.size() == 5 &&
                f.prefs.recording_range == RecordingRange::hdr);
  f.reopen();
  f.select();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::hdr);
  HDRSHOT_CHECK(attempts.size() == 5);
}

void sdr_gamut_summary_matches_the_frozen_request() {
  Fixture f;
  for (auto gamut : {RecordingSdrGamut::bt709, RecordingSdrGamut::display_p3, RecordingSdrGamut::bt709}) {
    f.prefs.recording_sdr_gamut = gamut;
    f.reopen();
    f.select();
    confirm_mode_by_mouse(f, 1);
    const auto label = gamut == RecordingSdrGamut::display_p3 ? qtTrId("recording.sdr_p3") : qtTrId("recording.sdr_709");
    HDRSHOT_CHECK(f.mode->currentText() == label && f.begin->isEnabled());
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr &&
                  f.backend.request->resolved.format.sdr_gamut == gamut);
    const auto request = *f.backend.request;
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    f.stop->click();
    f.backend.update(request.attempt, RecordingReceipt{request.resolved, std::chrono::milliseconds(100),
        f.temp.filePath("finished.mp4").toStdString()});
    f.backend.update(request.attempt, RecordingReleased{});
    HDRSHOT_CHECK(!f.overlay.busy());
  }
}

void disabled_hdr_is_visible_in_both_toolbar_themes() {
  for (const bool dark : {false, true}) {
    Fixture f;
    // Keep SDR checked in both cases so the only difference is HDR availability.
    f.prefs.recording_range = RecordingRange::sdr;
    const auto hdr_row = [&](DisplayDynamicRange range) {
      f.screens[0].display.dynamic_range = range;
      f.reopen();
      auto palette = f.surface->palette();
      palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
      f.surface->setPalette(palette);
      f.select();
      auto* list = open_mode_menu(f);
      auto* menu = list->parentWidget();
      const auto row = list->visualRect(list->model()->index(0, 0));
      const auto origin = list->viewport()->mapTo(menu, row.topLeft());
      const auto grab = [&] {
        const auto image = menu->grab().toImage();
        const auto scale = image.devicePixelRatio();
        return image.copy(QRect(origin * scale, row.size() * scale));
      };
      const auto image = grab();
      if (range == DisplayDynamicRange::sdr) {
        mouse(list->viewport(), QEvent::MouseMove, row.center(), Qt::NoButton, Qt::NoButton);
        QApplication::processEvents();
        HDRSHOT_CHECK(grab() == image);
      }
      f.mode->hidePopup();
      return image;
    };
    const auto disabled = hdr_row(DisplayDynamicRange::sdr);
    const auto enabled = hdr_row(DisplayDynamicRange::hdr);
    HDRSHOT_CHECK(!disabled.isNull() && disabled.size() == enabled.size());
    // Sample the actual popup, including its opaque background beneath the transparent list.
    const auto contrast = [dark](const QImage& image, bool marker) {
      const int split = qRound(22 * image.devicePixelRatio());
      const int background = qGray(image.pixel(1, image.height() / 2));
      HDRSHOT_CHECK((background < 128) == dark);
      int peak = 0;
      for (int y = 0; y < image.height(); ++y)
        for (int x = marker ? 0 : split; x < (marker ? split : image.width()); ++x)
          peak = std::max(peak, std::abs(qGray(image.pixel(x, y)) - background));
      return peak;
    };
    const int normal = contrast(enabled, false);
    const int muted = contrast(disabled, false);
    HDRSHOT_CHECK(normal > 100 && muted > normal / 3 && muted < normal * 2 / 3);
    HDRSHOT_CHECK(contrast(disabled, true) > normal / 3 && contrast(enabled, true) == 0);
  }
}

void known_sdr_blocks_hdr_and_only_explicit_sdr_overrides_hdr() {
  Fixture f;
  int saves = 0;
  f.prefs.recording_range = RecordingRange::hdr;
  f.overlay.set_range_confirmed_handler([&](auto range) { ++saves; f.prefs.recording_range = range; });
  f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
  f.reopen();
  f.select();
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && saves == 0);
  const auto hdr = f.mode->model()->index(0, 0);
  HDRSHOT_CHECK(!(hdr.flags() & Qt::ItemIsEnabled));
  HDRSHOT_CHECK(f.mode->model()->index(1, 0).flags() & Qt::ItemIsEnabled);
  confirm_mode_by_mouse(f, 0);
  HDRSHOT_CHECK(visible_menu(f.toolbar) && saves == 0);
  escape(visible_menu(f.toolbar));
  // This test binary has no application translations. Exercise real prefix search.
  f.mode->setItemText(0, "HDR");
  f.mode->setItemText(1, "SDR");
  mode_key(f.mode, Qt::Key_Home);
  mode_key(f.mode, Qt::Key_H, "h");
  wheel_mode(f.mode, 120);
  f.mode->setCurrentIndex(0);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.backend.pending.empty() && saves == 0);
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  f.stop->click();
  f.backend.update(request.attempt, RecordingReceipt{request.resolved, std::chrono::milliseconds(100),
      f.temp.filePath("finished.mp4").toStdString()});
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(!f.overlay.busy() && saves == 0);
  f.backend.defer_queries = false;
  f.screens[0].display.dynamic_range = DisplayDynamicRange::hdr;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && (hdr.flags() & Qt::ItemIsEnabled));
  f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  qApp->processEvents();
  f.backend.defer_queries = true;
  mode_key(open_mode_menu(f), Qt::Key_Space);
  HDRSHOT_CHECK(saves == 1 && f.prefs.recording_range == RecordingRange::sdr && f.backend.pending.empty());
  f.screens[0].display.dynamic_range = DisplayDynamicRange::hdr;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && (hdr.flags() & Qt::ItemIsEnabled));
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.pending[0].first.format.range == RecordingRange::sdr);
  f.backend.defer_queries = false;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && saves == 1);
}

void check_compact_waiting(const Fixture& f, const QRect& anchor) {
  auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* separator = f.toolbar->findChild<QFrame*>("recordingCancelSeparator");
  auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
  HDRSHOT_CHECK(waiting && waiting->isVisible() && waiting->text() == qtTrId("recording.starting"));
  HDRSHOT_CHECK(notice && !notice->isVisible() && separator && !separator->isVisible());
  HDRSHOT_CHECK(summary && !summary->isVisible() && !f.mode->isVisible() && !f.system->isVisible() && !f.microphone->isVisible());
  HDRSHOT_CHECK(!f.begin->isVisible() && f.cancel->isVisible() && f.cancel->isEnabled());
  const auto panel = global_rect(f.begin->parentWidget());
  const auto label = global_rect(waiting);
  const auto cancel = global_rect(f.cancel);
  HDRSHOT_CHECK(panel == global_rect(f.toolbar) && panel.height() == 54);
  HDRSHOT_CHECK(panel.top() == anchor.top() && qAbs(panel.center().x() - anchor.center().x()) <= 1);
  HDRSHOT_CHECK(panel.contains(label) && panel.contains(cancel) && cancel.size() == QSize(38, 38));
  HDRSHOT_CHECK(label.right() < cancel.left() && qAbs(label.center().y() - cancel.center().y()) <= 1);
  HDRSHOT_CHECK(!waiting->wordWrap() &&
                waiting->contentsRect().width() >= waiting->fontMetrics().horizontalAdvance(waiting->text()));
}

void startup_escape_and_close_return_same_selection_after_cancel() {
  for (bool use_escape : {false, true}) {
    Fixture f;
    f.select();
    const auto anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, anchor);
    HDRSHOT_CHECK(f.backend.request && f.cancel->isVisible() && !f.begin->isVisible());
    const auto initial_attempt = f.backend.request->attempt;
    const auto roi = f.backend.request->resolved.selection.local_pixels;
    if (use_escape) escape(f.cancel); else f.cancel->click();
    HDRSHOT_CHECK(f.backend.stopped && f.overlay.busy() && !f.toolbar->isVisible());
    f.backend.update(f.backend.request->attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(!f.toolbar->isVisible()); // late first-frame notification cannot re-enter recording
    f.activation.last.clear();
    f.backend.update(f.backend.request->attempt, RecordingCancelled{});
    f.backend.update(f.backend.request->attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible() && f.surface->isVisible());
    HDRSHOT_CHECK(f.activation.last == f.toolbar);
    HDRSHOT_CHECK(f.begin->isEnabled() && !f.toolbar->findChild<QLabel*>("recordingWaiting")->isVisible());
    HDRSHOT_CHECK(f.toolbar->findChild<QFrame*>("recordingCancelSeparator")->isVisible());
    escape(f.begin, true);
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible());
    f.begin->click();
    check_compact_waiting(f, anchor);
    HDRSHOT_CHECK(f.backend.request->attempt != initial_attempt);
    HDRSHOT_CHECK(f.backend.request->resolved.selection.local_pixels == roi);
    f.backend.update(f.backend.request->attempt, RecordingCancelled{});
    f.backend.update(f.backend.request->attempt, RecordingReleased{});
    qApp->processEvents();
    escape(f.begin);
    HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible()));
  }
}

void recording_escape_does_not_stop_and_close_is_hidden() {
  Fixture f; f.select(); f.begin->click();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.stop->isVisible() && !f.begin->isVisible() && !f.cancel->isVisible());
  HDRSHOT_CHECK(!f.toolbar->findChild<QFrame*>("recordingCancelSeparator")->isVisible());
  escape(f.stop);
  HDRSHOT_CHECK(!f.backend.stopped && f.overlay.busy() && f.stop->isVisible());
  f.stop->click();
  HDRSHOT_CHECK(f.backend.stopped && (!f.surface || !f.surface->isVisible()) && !f.hud->isVisible());
  f.backend.update(f.backend.request->attempt, RecordingCancelled{});
  f.backend.update(f.backend.request->attempt, RecordingReleased{});
  f.overlay.quit(RecordingClock::now(), [] {});
}

void record_through_toolbar() {
  RecordingBackend backend;
  SaveSuccessFeedback feedback;
  RecordingOverlay overlay(backend, feedback, {});
  QTemporaryDir temp;
  SettingsSnapshot prefs;
  prefs.default_save_folder = temp.path().toStdString();
  auto* screen = QApplication::primaryScreen();
  HDRSHOT_CHECK(screen);
  const auto desktop = screen->geometry();
  const std::vector<RecordingScreen> screens{{screen, {
      {1}, {double(desktop.x()), double(desktop.y()), double(desktop.width()), double(desktop.height())},
      2.0, {desktop.width() * 2, desktop.height() * 2}, DisplayDynamicRange::hdr}, 1}};

  overlay.open(screens, prefs);
  QWidget *surface = nullptr, *toolbar = nullptr;
  for (auto* widget : QApplication::topLevelWidgets()) {
    if (widget->objectName() == "recordingSelectionSurface" && widget->isVisible()) surface = widget;
    if (widget->objectName() == "editorToolbar") toolbar = widget;
  }
  HDRSHOT_CHECK(surface && surface->isVisible() && toolbar && !toolbar->isVisible());
  mouse(surface, QEvent::MouseButtonPress, {31, 41}, Qt::LeftButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseMove, {286, 192}, Qt::NoButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseButtonRelease, {286, 192}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  auto* begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
  auto* mode = toolbar->findChild<QComboBox*>("recordingRange");
  HDRSHOT_CHECK(toolbar->isVisible() && begin && begin->isEnabled() && mode && mode->currentIndex() == 0);
  mode->setCurrentIndex(1);
  qApp->processEvents();
  const auto anchor = toolbar->geometry();
  begin->click();
  HDRSHOT_CHECK(backend.request && backend.request->resolved.format.range == RecordingRange::sdr);
  const auto roi = backend.request->resolved.selection.local_pixels;
  HDRSHOT_CHECK((roi == PixelRect{62, 82, 510, 302}));
  HDRSHOT_CHECK(backend.request->output_directory == temp.filePath(QStringLiteral("Recordings")).toStdString());
  HDRSHOT_CHECK(surface->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!begin->isVisible() && toolbar->geometry().top() == anchor.top());
  backend.update(backend.request->attempt,
      RecordingFirstFrame{backend.request->resolved, {}, RecordingClock::now()});
  auto* hud = top_level("recordingStatusWindow");
  auto* stop = top_level("recordingStopWindow")->findChild<QToolButton*>("recordingStopButton");
  auto* elapsed = hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(stop->isVisible() && stop->text() == "■" && elapsed && elapsed->text() == "00:00");
  qApp->processEvents();
  HDRSHOT_CHECK(elapsed->isVisible() && elapsed->mapToGlobal(QPoint(0, 0)).x() > stop->mapToGlobal(QPoint(stop->width(), 0)).x());
  HDRSHOT_CHECK(hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop->window() != hud && !stop->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(elapsed->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(elapsed->textInteractionFlags() == Qt::NoTextInteraction);
  HDRSHOT_CHECK(hud->geometry().top() == anchor.top());

  const QPoint center = elapsed->rect().center();
  mouse(elapsed, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
  mouse(elapsed, QEvent::MouseButtonRelease, center, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!backend.stopped);
  overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(backend.stopped && !hud->isVisible() && !toolbar->isVisible() && !surface->isVisible() && overlay.busy());
  backend.update(backend.request->attempt, RecordingReceipt{backend.request->resolved,
      std::chrono::milliseconds(100), temp.filePath("finished.mp4").toStdString()});
  HDRSHOT_CHECK(overlay.busy());
  backend.update(backend.request->attempt, RecordingReleased{});
  HDRSHOT_CHECK(!overlay.busy());
  overlay.open(screens, prefs);
  HDRSHOT_CHECK(overlay.selecting());
  overlay.quit(RecordingClock::now(), [] {});
}
void running_time_expands_and_toolbar_background_is_painted() {
  using namespace std::chrono_literals;
  Fixture f;
  f.select();
  for (const QColor color : {QColor("#ffffff"), QColor("#111111")}) {
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, color);
    f.surface->setPalette(palette);
    auto alternate = f.prefs;
    alternate.recording_quality = RecordingQuality::high;
    f.overlay.apply_settings(alternate);
    f.overlay.apply_settings(f.prefs);
    qApp->processEvents();
    const auto image = f.toolbar->grab().toImage();
    HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 3) ==
        (color.lightness() < 128 ? QColor("#292929") : QColor("#F6F6F6")));
  }
  f.begin->click();
  f.backend.update(f.backend.request->attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, RecordingClock::now() - 99min - 59s});
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(elapsed && elapsed->text() == "99:59");
  const auto initial_width = f.hud->width();
  const auto stop_position = f.stop->window()->pos();
  QElapsedTimer deadline;
  deadline.start();
  while (elapsed->text() == "99:59" && deadline.elapsed() < 1600) {
    qApp->processEvents();
    QThread::msleep(20);
  }
  HDRSHOT_CHECK(elapsed->text().startsWith("100:"));
  HDRSHOT_CHECK(elapsed->width() >= elapsed->sizeHint().width());
  HDRSHOT_CHECK(f.hud->width() > initial_width);
  HDRSHOT_CHECK(f.stop->window()->pos() == stop_position);
  const auto image = f.hud->grab().toImage();
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 3) == QColor("#292929"));
}

void selection_border_and_edge_cursors() {
  Fixture f;
  f.select();
  const std::array cases{
      std::pair{QPoint(91, 41), Qt::SizeVerCursor},
      std::pair{QPoint(286, 41), Qt::SizeBDiagCursor},
      std::pair{QPoint(286, 80), Qt::SizeHorCursor},
      std::pair{QPoint(286, 192), Qt::SizeFDiagCursor},
      std::pair{QPoint(132, 192), Qt::SizeVerCursor},
      std::pair{QPoint(31, 192), Qt::SizeBDiagCursor},
      std::pair{QPoint(31, 90), Qt::SizeHorCursor},
      std::pair{QPoint(31, 41), Qt::SizeFDiagCursor},
      std::pair{QPoint(151, 83), Qt::CrossCursor}};
  for (const auto& [point, cursor] : cases) {
    mouse(f.surface, QEvent::MouseMove, point, Qt::NoButton, Qt::NoButton);
    HDRSHOT_CHECK(f.surface->cursor().shape() == cursor);
  }
  // Scaling in the fixture is 2 capture pixels per logical point.
  const auto image = f.surface->grab().toImage();
  const QColor red("#D32F2F");
  HDRSHOT_CHECK(logical_pixel(image, 31, 80) == red && logical_pixel(image, 32, 80) == red);
  HDRSHOT_CHECK(logical_pixel(image, 33, 80) != red && logical_pixel(image, 30, 80) != red);
  mouse(f.surface, QEvent::MouseButtonPress, {286, 80}, Qt::LeftButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseMove, {300, 80}, Qt::NoButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseButtonRelease, {300, 80}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  f.begin->click();
  HDRSHOT_CHECK((f.backend.request->resolved.selection.local_pixels == PixelRect{62, 82, 538, 302}));
}

void native_handoff_keeps_old_identity_and_paints_only_the_new_border() {
  Fixture f(RecordingHotkeyClockSample::now, true);
  f.select();
  QWidget* old = f.surface;
  f.begin->click();
  QPointer<QWidget> border = f.windows.get(RecordingWindowRole::border);
  HDRSHOT_CHECK(border && border != old && border->objectName() == "recordingBorder");
  HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::selection) == old && f.windows.handoff == old);
  HDRSHOT_CHECK(old->isVisible() && old->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(border->windowFlags().testFlag(Qt::WindowTransparentForInput));
  const auto old_surface = old->grab().toImage();
  HDRSHOT_CHECK(logical_pixel(old_surface, 31, 80).alpha() == 0 && logical_pixel(old_surface, 0, 0).alpha() == 0);
  const QPoint center(158, 116);
  HDRSHOT_CHECK(logical_pixel(old_surface, center).alpha() == 0);
  const QColor red("#D32F2F");
  const auto marker = border->grab().toImage();
  HDRSHOT_CHECK(logical_pixel(marker, center).alpha() == 0);
  HDRSHOT_CHECK(logical_pixel(marker, 29, 80) == red && logical_pixel(marker, 30, 80) == red);
  HDRSHOT_CHECK(logical_pixel(marker, 28, 80).alpha() == 0 && logical_pixel(marker, 31, 80).alpha() == 0);
  HDRSHOT_CHECK(!f.windows.get(RecordingWindowRole::timer) && !f.windows.get(RecordingWindowRole::stop));

  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(!old->isVisible() && !f.windows.handoff);
  HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::border) == border);
  HDRSHOT_CHECK(logical_pixel(border->grab().toImage(), center).alpha() == 0);
  auto* timer = f.windows.get(RecordingWindowRole::timer);
  auto* stop = f.windows.get(RecordingWindowRole::stop);
  HDRSHOT_CHECK(timer && timer->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop && !stop->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop == f.activation.stop_window && stop->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
  HDRSHOT_CHECK(stop->geometry() == QRect(f.stop->mapToGlobal(QPoint{}), f.stop->size()));
  border->setProperty(recording_border_lost_property, true);
  HDRSHOT_CHECK(logical_pixel(border->grab().toImage(), 29, 80).alpha() == 0);
  const auto loss = RecordingClock::now();
  f.overlay.border_lost(loss);
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.recording() && !f.backend.stopped && f.stop->isVisible());
  const auto user_stop = loss + std::chrono::milliseconds(1);
  f.overlay.toggle(user_stop);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == user_stop &&
                f.backend.stopped->reason == RecordingStopReason::user);
  HDRSHOT_CHECK(!border && !f.windows.get(RecordingWindowRole::timer) &&
                !f.windows.get(RecordingWindowRole::stop));
}

void recording_border_borrows_only_missing_pixels_at_the_screen_edges() {
  for (const int inset : {0, 1}) {
    Fixture f(RecordingHotkeyClockSample::now, true);
    const auto size = f.surface->size();
    mouse(f.surface, QEvent::MouseButtonPress, {inset, inset}, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, {size.width() - inset, size.height() - inset},
          Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, {size.width() - inset, size.height() - inset},
          Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled());
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request.has_value());
    const auto request = *f.backend.request;
    const auto area = request.resolved.selection.local_pixels;
    HDRSHOT_CHECK((area == PixelRect{2 * inset, 2 * inset,
                                    2 * (size.width() - 2 * inset), 2 * (size.height() - 2 * inset)}));
    const auto marker = f.windows.get(RecordingWindowRole::border)->grab().toImage();
    const QColor red("#D32F2F");
    const int x = marker.width() / 2;
    const int y = marker.height() / 2;
    const int thickness = qRound(2 * marker.devicePixelRatio());
    for (int offset = 0; offset < thickness; ++offset) {
      HDRSHOT_CHECK(marker.pixelColor(offset, y) == red && marker.pixelColor(x, offset) == red);
      HDRSHOT_CHECK(marker.pixelColor(marker.width() - 1 - offset, y) == red);
      HDRSHOT_CHECK(marker.pixelColor(x, marker.height() - 1 - offset) == red);
    }
    HDRSHOT_CHECK(marker.pixelColor(thickness, y).alpha() == 0 && marker.pixelColor(x, thickness).alpha() == 0);
    HDRSHOT_CHECK(marker.pixelColor(0, 0) == red && marker.pixelColor(thickness, thickness).alpha() == 0);
    f.cancel->click();
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingReleased{});
    HDRSHOT_CHECK(f.overlay.selecting() && !f.windows.handoff && f.surface->isVisible());
#ifdef Q_OS_WIN
    HDRSHOT_CHECK(f.surface->grab().toImage().pixelColor(x, y) == QColor(0, 0, 0, 1));
#endif
  }
}

void no_exclusion_support_keeps_the_legacy_border_visible() {
  Fixture f;
  const auto size = f.surface->size();
  mouse(f.surface, QEvent::MouseButtonPress, {0, 0}, Qt::LeftButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseMove, {size.width(), size.height()}, Qt::NoButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseButtonRelease, {size.width(), size.height()}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  HDRSHOT_CHECK(f.begin->isEnabled());
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request.has_value());
  const auto full = f.backend.request->resolved.selection.local_pixels;
  HDRSHOT_CHECK((full == PixelRect{0, 0, 2 * size.width(), 2 * size.height()}));
  const auto image = f.surface->grab().toImage();
  const QColor red("#D32F2F");
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 0) == red);
  HDRSHOT_CHECK(image.pixelColor(image.width() - 1, image.height() / 2) == red);
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, image.height() - 1) == red);
  HDRSHOT_CHECK(image.pixelColor(0, image.height() / 2) == red);
  HDRSHOT_CHECK(image.pixelColor(image.rect().center()).alpha() == 0);
}

void quit_preserves_confirmation_cutoff_and_waits_for_release() {
  using namespace std::chrono_literals;
  Fixture f;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  const auto confirmed = RecordingClock::now() - 2s;
  bool ready = false;
  f.overlay.quit(confirmed, [&] { ready = true; });
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::quit);
  HDRSHOT_CHECK(f.backend.stopped->at == confirmed && !ready);
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-quit.mp4"});
  HDRSHOT_CHECK(!ready);
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(ready);
}

void recording_blocks_screenshots_until_result_and_release() {
  using namespace std::chrono_literals;
  Fixture f;
  QtCaptureRecordingExclusion exclusion([](auto) { return false; },
      [&](auto pressed) { return f.overlay.busy(pressed); });

  HDRSHOT_CHECK(f.overlay.selecting() && exclusion.blocks_capture());
  f.select();
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.request && !f.overlay.selecting() && exclusion.blocks_capture());
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.overlay.recording() && exclusion.blocks_capture());

  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.stopped && exclusion.blocks_capture());
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-exclusive.mp4"});
  HDRSHOT_CHECK(exclusion.blocks_capture());
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!exclusion.blocks_capture());
}

void recording_hides_previous_save_until_cancel_failure_or_release() {
  QtUiLanguageRuntime language;
  HDRSHOT_CHECK(language.initialize(*qApp, UiLanguage::english, [] { return UiLanguage::english; }).has_value());
  Fixture f;
  escape(f.surface);
  f.feedback.completed_video("/tmp/previous.mp4", SaveSuccessFeedback::capture(nullptr));
  qApp->processEvents();
  auto *host = top_level("saveSuccessFeedbackHost");
  HDRSHOT_CHECK(host && host->isVisible());
  auto *text = host->findChild<QLabel *>("saveSuccessFeedback");
  HDRSHOT_CHECK(text && text->text().contains("previous.mp4"));
  const auto open = [&] { f.overlay.open(f.screens, f.prefs); f.find_surface(); };
  const auto hotkey = [&] {
    auto action = f.overlay.prepare_hotkey(RecordingClock::now(), open, [] {});
    HDRSHOT_CHECK(static_cast<bool>(action));
    action();
    qApp->processEvents();
  };
  hotkey();
  HDRSHOT_CHECK(f.overlay.selecting() && !host->isVisible());
  escape(f.surface);
  HDRSHOT_CHECK(!f.overlay.busy() && host->isVisible());
  hotkey();
  f.select();
  f.backend.on_start = [&] { HDRSHOT_CHECK(!host->isVisible()); };
  hotkey();
  const auto failed = f.backend.request->attempt;
  f.backend.update(failed, RecordingFailure{{ErrorCode::capture_failed, "test",
      Retryability::after_user_action, {{"reason", "recording_first_sync"}}}, {}});
  f.backend.update(failed, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && host->isVisible());
  hotkey();
  const auto retry = *f.backend.request;
  HDRSHOT_CHECK(retry.attempt != failed);
  f.backend.update(retry.attempt, RecordingFirstFrame{retry.resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.overlay.recording() && !host->isVisible());
  hotkey();
  f.backend.update(retry.attempt, RecordingReceipt{retry.resolved, {}, "/tmp/new.mp4"});
  qApp->processEvents();
  HDRSHOT_CHECK(!host->isVisible());
  f.backend.update(retry.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(host->isVisible() && text->text().contains("previous.mp4"));
}

void deferred_recording_input_keeps_its_original_intent() {
  using namespace std::chrono_literals;
  Fixture f;
  int opens = 0;
  const auto open = [&] { ++opens; };
  const auto resume = [] {};
  const auto at = RecordingClock::now();
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(at, open, resume));

  f.select();
  auto start = f.overlay.prepare_hotkey(at, open, resume);
  HDRSHOT_CHECK(static_cast<bool>(start));
  start();
  HDRSHOT_CHECK(f.backend.request && !f.overlay.selecting());
  const auto attempt = f.backend.request->attempt;
  auto stop = f.overlay.prepare_hotkey(at, open, resume);
  HDRSHOT_CHECK(static_cast<bool>(stop));
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  stop();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->attempt == attempt && f.backend.stopped->at == at);

  // Receiving input in Saving must not generate an open-panel action, even
  // when the terminal receipt and release arrive before queued UI dispatch.
  auto late_hotkey = f.overlay.prepare_hotkey(at, open, resume);
  auto late_menu = f.overlay.prepare_panel_request(open, resume);
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-intent.mp4"});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!late_hotkey && !late_menu && !f.overlay.busy());

  auto open_now = f.overlay.prepare_hotkey(at, open, resume);
  auto stale_menu = f.overlay.prepare_panel_request(open, resume);
  HDRSHOT_CHECK(open_now && stale_menu);
  open_now();
  HDRSHOT_CHECK(opens == 1);
  f.overlay.open(f.screens, f.prefs);
  f.overlay.interrupt(RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(!f.overlay.busy());
  stale_menu();
  HDRSHOT_CHECK(opens == 1);
}

void hotkey_callback_after_release_keeps_saving_press_ignored() {
  Fixture f;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.overlay.toggle(RecordingClock::now());
  const auto pressed_in_saving = HotkeyClock::now();
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, {}, "/tmp/t82-late.mp4"});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!f.overlay.busy());
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(pressed_in_saving, [] {}, [] {}));
  HDRSHOT_CHECK(static_cast<bool>(
      f.overlay.prepare_hotkey(HotkeyClock::now(), [] {}, [] {})));
}

void native_stop_uses_attempt_anchor_across_sleep() {
  using namespace std::chrono_literals;
  RecordingHotkeyClockSample clock{
      HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
  Fixture f([&] { return clock; });
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, clock.timeline});

  const auto press = clock.uptime + 275us;
  const auto expected_cutoff = clock.timeline + 275us;
  clock.uptime += 100ms;
  clock.timeline += 100ms;
  f.overlay.interrupt(clock.timeline);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == clock.timeline);
  clock.uptime += 75ms;
  clock.timeline += 2h + 75ms;

  auto late_stop = f.overlay.prepare_hotkey(press, [] {}, [] {});
  HDRSHOT_CHECK(static_cast<bool>(late_stop));
  late_stop();
  HDRSHOT_CHECK(f.backend.stopped->attempt == attempt && f.backend.stopped->at == expected_cutoff);
}

void current_edr_classification_and_unknown_target_allow_hdr() {
  HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(1.) == DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(1.001) == DisplayDynamicRange::hdr);
  for (double edr : {0., .75, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(edr) == DisplayDynamicRange::unknown);
  }
  Fixture f;
  f.screens[0].display.dynamic_range = DisplayDynamicRange::unknown;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && (f.mode->model()->index(0, 0).flags() & Qt::ItemIsEnabled));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::hdr &&
                f.backend.request->resolved.selection.display.dynamic_range == DisplayDynamicRange::unknown);
}

void late_hotkeys_cannot_start_a_different_display_or_mode() {
  using namespace std::chrono_literals;
  for (int scenario = 0; scenario < 4; ++scenario) {
    RecordingHotkeyClockSample clock{HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
    Fixture f([&] { return clock; });
    const bool second_display = scenario == 3;
    if (scenario == 1 || second_display) f.prefs.recording_range = RecordingRange::sdr;
    if (second_display) {
      auto other = primary_recording_screen();
      other.display.id = {2};
      f.screens.push_back(other);
    }
    f.reopen();
    f.select();
    const auto press = clock.uptime + 10us;
    auto delayed = f.overlay.prepare_hotkey(press, [] {}, [] {});
    HDRSHOT_CHECK(static_cast<bool>(delayed));
    clock.uptime += 20us;
    f.backend.defer_queries = true;
    if (second_display) {
      QWidget* other = nullptr;
      for (auto* widget : QApplication::topLevelWidgets())
        if (widget->isVisible() && widget != f.surface && widget->objectName() == "recordingSelectionSurface")
          other = widget;
      HDRSHOT_CHECK(other);
      drag(other, {31, 41}, {286, 192});
    } else if (scenario == 2) {
      confirm_mode_by_mouse(f, 1);
    } else {
      f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
      f.overlay.update_displays(f.screens, clock.timeline);
    }
    HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled());
    const auto& [query, done] = f.backend.pending.front();
    HDRSHOT_CHECK(query.format.range == RecordingRange::sdr);
    RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
    delayed();
    HDRSHOT_CHECK(!f.backend.request && !f.overlay.prepare_hotkey(press, [] {}, [] {}));
    int starts = 0;
    f.backend.on_start = [&] { ++starts; };
    auto fresh = f.overlay.prepare_hotkey(clock.uptime + 1us, [] {}, [] {});
    HDRSHOT_CHECK(static_cast<bool>(fresh));
    fresh();
    HDRSHOT_CHECK(starts == 1 && f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
    HDRSHOT_CHECK(f.backend.request->resolved.selection.display == query.selection.display);
  }
}

void display_changes_retire_menus_and_ignore_out_of_order_probes() {
  Fixture f;
  int saves = 0;
  f.overlay.set_range_confirmed_handler([&](auto) { ++saves; });
  f.backend.defer_queries = true;
  drag(f.surface, {31, 41}, {286, 192});
  HDRSHOT_CHECK(f.backend.pending.size() == 1);
  auto* old_menu = open_mode_menu(f);
  const auto change = [&](DisplayDynamicRange range) {
    f.screens[0].display.dynamic_range = range;
    f.overlay.update_displays(f.screens, RecordingClock::now());
  };
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(!old_menu->isVisible() && f.mode->currentIndex() == 1 && !f.begin->isEnabled());
  mode_key(old_menu, Qt::Key_Return);
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && saves == 0);
  change(DisplayDynamicRange::hdr);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && f.backend.pending.size() == 3);
  const auto answer = [&](std::size_t index, bool success) {
    const auto& [query, done] = f.backend.pending.at(index);
    if (success) RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    else done(query.id, Result<ResolvedRecording, Error>::failure(
        {ErrorCode::unsupported_encoding, "test", Retryability::never, {}}));
  };
  answer(0, true);
  HDRSHOT_CHECK(!f.begin->isEnabled());
  answer(2, true);
  answer(1, false);
  HDRSHOT_CHECK(f.begin->isEnabled() && f.mode->currentIndex() == 0);
  change(DisplayDynamicRange::sdr);
  change(DisplayDynamicRange::hdr);
  answer(4, false);
  answer(3, true);
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(!f.begin->isEnabled() && !f.backend.request && saves == 0);
  HDRSHOT_CHECK(f.mode->model()->index(0, 0).flags() & Qt::ItemIsEnabled);

  press_recording_surface(f.surface, {350, 190});
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(f.backend.pending.size() == 5 && !f.toolbar->isVisible());
  release_recording_surface(f.surface, {500, 340});
  HDRSHOT_CHECK(f.backend.pending.size() == 6 && f.backend.pending[5].first.format.range == RecordingRange::sdr);
  HDRSHOT_CHECK(f.backend.pending[5].first.selection.display.dynamic_range == DisplayDynamicRange::sdr);
  answer(5, true);
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && saves == 0 && f.backend.request->resolved.format.range == RecordingRange::sdr);
}

void native_range_is_checked_at_selection_confirmation_start_and_retry() {
  auto fresh = primary_recording_screen();
  Fixture f(RecordingHotkeyClockSample::now, false, {}, nullptr, {}, [&] { return std::vector{fresh}; });
  int saves = 0;
  f.overlay.set_range_confirmed_handler([&](auto) { ++saves; });
  fresh.display.dynamic_range = DisplayDynamicRange::sdr;
  f.backend.defer_queries = true;
  drag(f.surface, {31, 41}, {286, 192});
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.pending[0].first.format.range == RecordingRange::sdr);
  const auto answer_last = [&] {
    const auto& [query, done] = f.backend.pending.back();
    RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
  };
  answer_last();
  auto* list = open_mode_menu(f);
  fresh.display.dynamic_range = DisplayDynamicRange::hdr;
  mode_key(list, Qt::Key_Space);
  HDRSHOT_CHECK(saves == 0 && !list->isVisible() && f.mode->currentIndex() == 0);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && f.backend.pending[1].first.format.range == RecordingRange::hdr);
  answer_last();
  fresh.display.dynamic_range = DisplayDynamicRange::sdr;
  f.begin->click();
  HDRSHOT_CHECK(!f.backend.request && f.backend.pending.size() == 3 && !f.begin->isEnabled());
  answer_last();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
  const auto attempt = f.backend.request->attempt;
  fresh.display.dynamic_range = DisplayDynamicRange::hdr;
  f.backend.update(attempt, RecordingFailure{{ErrorCode::capture_failed, "test", Retryability::never, {}}, {}});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.overlay.selecting() && f.mode->currentIndex() == 0 && saves == 0);
  HDRSHOT_CHECK(f.backend.pending.back().first.format.range == RecordingRange::hdr);
  answer_last();
  ++fresh.native_mode_size_px.width;
  f.begin->click();
  qApp->processEvents();
  HDRSHOT_CHECK(!f.overlay.busy() && f.backend.request->attempt == attempt && saves == 0);
}

void native_hotkey_does_not_cross_a_settings_transition() {
  using namespace std::chrono_literals;
  RecordingHotkeyClockSample clock{
      HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
  Fixture f([&] { return clock; });
  f.select();

  const auto selecting_press = clock.uptime + 10us;
  clock.uptime += 20us;
  f.overlay.set_settings_active(true);
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(selecting_press, [] {}, [] {}));

  const auto settings_press = clock.uptime + 10us;
  clock.uptime += 20us;
  f.overlay.set_settings_active(false);
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(settings_press, [] {}, [] {}));
  auto fresh = f.overlay.prepare_hotkey(clock.uptime + 1us, [] {}, [] {});
  HDRSHOT_CHECK(static_cast<bool>(fresh));
  fresh();
  HDRSHOT_CHECK(f.backend.request.has_value());
}

void deferred_stop_cannot_stop_a_different_attempt() {
  Fixture f;
  f.select();
  f.overlay.toggle(RecordingClock::now());
  auto old_stop = f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
  HDRSHOT_CHECK(old_stop && f.backend.request);
  const auto first = f.backend.request->attempt;
  f.backend.update(first, RecordingCancelled{});
  f.backend.update(first, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting());
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.request && f.backend.request->attempt != first);
  old_stop();
  HDRSHOT_CHECK(!f.backend.stopped);
}

void screenshot_blocks_recording_while_selecting_and_through_export_publication() {
  using namespace std::chrono_literals;
  CaptureInteractionSession screenshot;
  QtCaptureRecordingExclusion exclusion([&](auto) { return screenshot.active(); },
      [](auto) { return false; });
  HDRSHOT_CHECK(!exclusion.blocks_recording());
  const SessionId id{1};
  HDRSHOT_CHECK(screenshot.begin(id) && exclusion.blocks_recording());
  HDRSHOT_CHECK(screenshot.ready(PresentReceipt{id, OperationId{1}, FrameId{1}, 7, 1, 0}));
  HDRSHOT_CHECK(exclusion.blocks_recording());

  // A synchronous save cancellation releases its hold without queuing work.
  exclusion.track_screenshot_export([](bool saved) { HDRSHOT_CHECK(!saved); })(false);
  QObject context;
  QtExportTaskExecutor executor(context);
  std::promise<void> started, unblock, write_finished;
  auto started_future = started.get_future();
  auto unblock_future = unblock.get_future();
  auto written_future = write_finished.get_future();
  bool published = false;
  auto complete = exclusion.track_screenshot_export([&](bool saved) {
    published = saved && exclusion.blocks_recording();
  });
  executor.background([&, complete = std::move(complete)]() mutable {
    started.set_value();
    if (unblock_future.wait_for(2s) != std::future_status::ready) return;
    executor.main_thread([complete = std::move(complete)]() mutable { complete(true); });
  });
  // This starts only after the preceding worker has returned, while the UI
  // thread still has a publication callback waiting in its event queue.
  executor.background([&] { write_finished.set_value(); });
  const bool worker_started = started_future.wait_for(1s) == std::future_status::ready;
  const bool overlay_closed = screenshot.finish(id);
  const bool blocked_while_writing = exclusion.blocks_recording();
  unblock.set_value();
  const bool worker_finished = written_future.wait_for(1s) == std::future_status::ready;
  const bool blocked_while_awaiting_publication = exclusion.blocks_recording() && !published;
  executor.drain();
  HDRSHOT_CHECK(worker_started && overlay_closed && blocked_while_writing);
  HDRSHOT_CHECK(worker_finished && blocked_while_awaiting_publication && published);
  HDRSHOT_CHECK(!exclusion.blocks_recording());
}

void settings_refresh_discards_stale_capability_and_preserves_running_request() {
  Fixture f;
  f.select();
  f.backend.defer_queries = true;
  f.mode->setCurrentIndex(1);
  auto settings = f.prefs;
  settings.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  settings.recording_frame_rate = RecordingFrameRate::fps_120;
  settings.recording_chroma = RecordingChromaPreference::prefer_444;
  settings.recording_quality = RecordingQuality::high;
  settings.default_save_folder = "/tmp/t82-new-folder";
  f.overlay.apply_settings(settings);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && !f.begin->isEnabled());
  const auto& [latest, latest_callback] = f.backend.pending[1];
  const auto& [old, old_callback] = f.backend.pending[0];
  RecordingBackend::answer(latest, latest_callback, RecordingChroma::yuv444);
  RecordingBackend::answer(old, old_callback, RecordingChroma::yuv420);
  HDRSHOT_CHECK(f.begin->isEnabled() && f.mode->currentText().contains(qtTrId("recording.sdr_p3")));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.format == latest.format);
  HDRSHOT_CHECK(f.backend.request->resolved.chroma == RecordingChroma::yuv444);
  HDRSHOT_CHECK(f.backend.request->output_directory == "/tmp/t82-new-folder/Recordings");
  const auto started = *f.backend.request;
  f.overlay.apply_settings(f.prefs);
  HDRSHOT_CHECK(f.backend.pending.size() == 2);
  HDRSHOT_CHECK(f.backend.request->resolved.format == started.resolved.format);
  HDRSHOT_CHECK(f.backend.request->output_directory == started.output_directory);
  f.backend.update(started.attempt, RecordingCancelled{});
  f.backend.update(started.attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.backend.pending.size() == 3);
  HDRSHOT_CHECK(f.backend.pending.back().first.format.frame_rate == RecordingFrameRate::fps_30);
}

void settings_owns_selection_while_opened_and_returns_updated_roi() {
  Fixture f;
  f.select();
  f.mode->showPopup();
  check_open_menu(f.toolbar, f.mode);
  f.activation.last.clear();
  f.overlay.set_settings_active(true);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click);
  HDRSHOT_CHECK(!f.toolbar->isVisible() && !f.surface->isVisible() && !f.activation.last);
  auto settings = f.prefs;
  settings.recording_frame_rate = RecordingFrameRate::fps_60;
  settings.default_save_folder = "/tmp/t82-settings-owner";
  f.overlay.apply_settings(settings);
  qApp->processEvents();
  HDRSHOT_CHECK(!f.toolbar->isVisible() && !f.surface->isVisible());
  f.overlay.set_settings_active(false);
  HDRSHOT_CHECK(f.toolbar->isVisible() && f.surface->isVisible() && f.activation.last == f.toolbar);
  HDRSHOT_CHECK(!visible_menu(f.toolbar));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.frame_rate == RecordingFrameRate::fps_60);
  HDRSHOT_CHECK(f.backend.request->output_directory == "/tmp/t82-settings-owner/Recordings");
  HDRSHOT_CHECK((f.backend.request->resolved.selection.local_pixels == PixelRect{62, 82, 510, 302}));
}

void display_origin_is_live_but_resolution_stops_recording() {
  Fixture f;
  f.select();
  f.begin->click();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  qApp->processEvents();
  const auto geometry = f.surface->geometry();
  const auto anchor = f.hud->pos();
  auto* screen = f.screens.front().screen.data();
  Q_EMIT screen->geometryChanged(geometry.translated(15, 10));
  HDRSHOT_CHECK(!f.backend.stopped && f.surface->geometry() == geometry.translated(15, 10));
  HDRSHOT_CHECK(f.hud->pos() == anchor + QPoint(15, 10));
  Q_EMIT screen->geometryChanged(geometry.adjusted(0, 0, -16, -12));
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::display_changed);
  HDRSHOT_CHECK(!f.surface->isVisible() && !f.hud->isVisible());
}

void native_display_change_is_seen_with_identical_qt_geometry() {
  for (bool display_id_changes : {false, true}) {
    Fixture f;
    f.select();
    f.begin->click();
    const auto attempt = f.backend.request->attempt;
    f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    auto updated = f.screens;
    updated.front().display.desktop_frame_points.x += 24;
    f.overlay.update_displays(updated, RecordingClock::now());
    HDRSHOT_CHECK(!f.backend.stopped);
    if (display_id_changes) updated.front().display.id = {2};
    else updated.front().native_mode_size_px = {1280, 720};
    const auto changed_at = RecordingClock::now();
    f.overlay.update_displays(updated, changed_at);
    HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == changed_at);
    HDRSHOT_CHECK(f.backend.stopped->reason == RecordingStopReason::display_changed);
    HDRSHOT_CHECK(!f.hud->isVisible() && !f.surface->isVisible());
    QElapsedTimer wait;
    wait.start();
    while (!f.hud->isVisible() && wait.elapsed() < 800) {
      qApp->processEvents();
      QThread::msleep(20);
    }
    auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
    HDRSHOT_CHECK(f.hud->isVisible() && notice->text() == qtTrId("recording.saving"));
    HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  }
}

void saving_hint_waits_for_the_current_cutoff() {
  Fixture f;
  f.backend.confirm_stops = false;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  const auto now = RecordingClock::now();
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, now});
  f.overlay.interrupt(now);
  const auto original = f.backend.stopped->version;
  QEventLoop delay;
  QTimer::singleShot(recording_saving_hint_delay + std::chrono::milliseconds(80),
                     &delay, &QEventLoop::quit);
  delay.exec();
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{original});
  HDRSHOT_CHECK(f.hud->isVisible());
  f.overlay.interrupt(now - std::chrono::milliseconds(1));
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{original});
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{f.backend.stopped->version});
  HDRSHOT_CHECK(f.hud->isVisible());
  f.backend.update(attempt, RecordingCancelled{});
  HDRSHOT_CHECK(!f.hud->isVisible());
}

void elapsed_uses_the_media_timeline_anchor() {
  Fixture f;
  f.select();
  f.begin->click();
  const auto now = RecordingClock::now();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, now, now - std::chrono::seconds(5)});
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(elapsed && elapsed->text() == QStringLiteral("00:05"));
}

void startup_timeout_is_distinct_and_returns_to_retry() {
  Fixture f;
  f.select();
  const auto before = RecordingClock::now();
  f.begin->click();
  QElapsedTimer deadline;
  deadline.start();
  while (!f.backend.stopped && deadline.elapsed() < 7000) {
    qApp->processEvents();
    QThread::msleep(20);
  }
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::startup_timeout);
  HDRSHOT_CHECK(f.backend.stopped->at - before >= std::chrono::seconds(6));
  const auto attempt = f.backend.request->attempt;
  const RecordingFailure timeout{{ErrorCode::capture_failed, "test", Retryability::after_recreate,
      {{"reason", "first_frame_timeout"}}}, {}};
  f.backend.update(attempt, timeout);
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == recording_failure_message(timeout));
  HDRSHOT_CHECK(notice->text() == qtTrId("recording.first_frame_timeout"));
  HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")));
  HDRSHOT_CHECK(f.begin->isEnabled());
}

void late_first_frame_cannot_beat_the_gui_timer() {
  Fixture f(RecordingHotkeyClockSample::now, true);
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  HDRSHOT_CHECK(f.backend.request->first_frame_deadline.has_value());
  auto* border = f.windows.get(RecordingWindowRole::border);
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, *f.backend.request->first_frame_deadline});
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == *f.backend.request->first_frame_deadline);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::startup_timeout);
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
  HDRSHOT_CHECK(waiting && !waiting->isVisible() && f.cancel->isVisible());
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == qtTrId("recording.first_frame_timeout"));
  HDRSHOT_CHECK(notice->wordWrap() && notice->styleSheet().contains(QStringLiteral("#FF7382")));
  HDRSHOT_CHECK(!f.overlay.recording() && f.windows.get(RecordingWindowRole::border) == border);
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, *f.backend.request->first_frame_deadline - std::chrono::milliseconds(1)});
  HDRSHOT_CHECK(f.overlay.recording() && f.windows.get(RecordingWindowRole::border) == border);
}

void start_time_chroma_fallback_displays_the_delivered_format() {
  Fixture f;
  f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
  f.overlay.apply_settings(f.prefs);
  f.select();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.chroma == RecordingChroma::yuv444);
  auto actual = f.backend.request->resolved;
  actual.chroma = RecordingChroma::yuv420;
  f.backend.update(f.backend.request->attempt, RecordingFirstFrame{actual, {}, RecordingClock::now()});
  auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback_actual"));
  HDRSHOT_CHECK(notice->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(actual.format.chroma_preference == RecordingChromaPreference::prefer_444);
}

QListView* open_range_menu(Fixture& f) {
  f.mode->showPopup();
  return check_open_menu(f.toolbar, f.mode);
}

void embedded_menus_keep_body_anchor_and_fit_both_rows_on_first_show() {
  for (const bool bottom_edge : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    if (bottom_edge) drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    else f.select();
    const auto collapsed = global_rect(f.toolbar);
    const auto button = global_rect(f.begin);
#ifdef _WIN32
    HDRSHOT_CHECK(f.toolbar->screen()->geometry().contains(collapsed));
#endif
    const auto id = f.toolbar->internalWinId();
    HDRSHOT_CHECK(id && button.isValid());
    {
      auto* combo = f.mode;
      const auto anchor = global_rect(combo);
      QSize first_size;
      for (int open = 0; open < 2; ++open) {
        combo->showPopup();
        auto* list = check_open_menu(f.toolbar, combo);
        const auto menu = global_rect(list->parentWidget());
        const auto host = global_rect(f.toolbar);
        HDRSHOT_CHECK(host.contains(menu) && host.contains(collapsed));
        HDRSHOT_CHECK(f.toolbar->screen()->availableGeometry().contains(menu));
#ifdef _WIN32
        HDRSHOT_CHECK(f.toolbar->screen()->geometry().contains(menu));
#endif
        HDRSHOT_CHECK(bottom_edge ? menu.bottom() < anchor.top() : menu.top() > anchor.bottom());
        HDRSHOT_CHECK(global_rect(combo) == anchor && global_rect(f.begin) == button);
        HDRSHOT_CHECK(f.toolbar->internalWinId() == id);
        if (open == 0) first_size = menu.size();
        else HDRSHOT_CHECK(menu.size() == first_size);
        const auto input = f.toolbar->mask();
        HDRSHOT_CHECK(input.contains(f.toolbar->mapFromGlobal(menu.center())));
        HDRSHOT_CHECK(input.contains(f.toolbar->mapFromGlobal(button.center())));
        const QPoint outside_menu(collapsed.right() - 2, menu.center().y());
        HDRSHOT_CHECK(host.contains(outside_menu) && !menu.contains(outside_menu));
        HDRSHOT_CHECK(!input.contains(f.toolbar->mapFromGlobal(outside_menu)));
        combo->hidePopup();
        HDRSHOT_CHECK(!visible_menu(f.toolbar) && global_rect(f.toolbar) == collapsed);
        HDRSHOT_CHECK(f.toolbar->mask().isEmpty() ||
                      f.toolbar->mask().contains(f.toolbar->mapFromGlobal(button.center())));
      }
    }
  }
}

void menu_padding_keeps_selection_and_tab_leaves_before_starting() {
  for (const bool backwards : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    f.select();
    f.toolbar->activateWindow();
    QApplication::processEvents();
    auto* list = open_range_menu(f);
    auto* menu = list->parentWidget();
    const QPoint padding(menu->width() / 2, 2);
    HDRSHOT_CHECK(menu->rect().contains(padding) && !menu->childAt(padding));
    const auto selected = list->currentIndex();
    mouse(menu, QEvent::MouseButtonPress, padding, Qt::LeftButton, Qt::LeftButton);
    mouse(menu, QEvent::MouseButtonRelease, padding, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(visible_menu(f.toolbar) == list && list->currentIndex() == selected);
    HDRSHOT_CHECK(!f.system->isChecked() && !f.microphone->isChecked() && f.mode->currentIndex() == 0);
    HDRSHOT_CHECK(QApplication::focusWidget() == list);
    const auto step_focus = [backwards] {
      QKeyEvent tab(QEvent::KeyPress, backwards ? Qt::Key_Backtab : Qt::Key_Tab,
                    backwards ? Qt::ShiftModifier : Qt::NoModifier);
      QApplication::sendEvent(QApplication::focusWidget(), &tab);
    };
    step_focus();
    auto* next = QApplication::focusWidget();
    HDRSHOT_CHECK(next && next != menu && !menu->isAncestorOf(next));
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click && !f.backend.request);

    // A subsequent Space on Start is safe once the focused control and the
    // visible toolbar agree. Traverse the real tab order to get there.
    for (int steps = 0; QApplication::focusWidget() != f.begin && steps < 8; ++steps)
      step_focus();
    HDRSHOT_CHECK(QApplication::focusWidget() == f.begin);
    for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
      QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
      QApplication::sendEvent(f.begin, &space);
    }
    HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.audio == RecordingAudioSelection{});
  }
}

void start_from_an_upward_menu_uses_the_same_anchor_as_a_closed_toolbar() {
  QRect expected_waiting, expected_hud;
  for (const bool open_menu : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    const auto anchor = global_rect(f.begin->parentWidget());
    auto* list = open_range_menu(f);
    const auto button = global_rect(f.begin);
    HDRSHOT_CHECK(global_rect(list->parentWidget()).bottom() < button.top());
    f.system->click();
    HDRSHOT_CHECK(global_rect(f.begin) == button && visible_menu(f.toolbar) == list);
    if (!open_menu) f.mode->hidePopup();
    f.overlay.toggle(RecordingClock::now());
    HDRSHOT_CHECK(f.backend.request && !visible_menu(f.toolbar));
    check_compact_waiting(f, anchor);
    const auto waiting = global_rect(f.toolbar);
    const auto& request = *f.backend.request;
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(f.hud->isVisible() && !f.toolbar->isVisible());
    if (open_menu) {
      HDRSHOT_CHECK(waiting == expected_waiting && f.activation.hud_frame == expected_hud);
    } else {
      expected_waiting = waiting;
      expected_hud = f.activation.hud_frame;
    }
  }
}

void deactivation_defers_dismissal_and_does_not_close_a_reopened_menu() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.toolbar->activateWindow();
  QApplication::processEvents();

  const auto deactivate = [&] {
    auto* original = open_range_menu(f);
    HDRSHOT_CHECK(QApplication::focusWidget() == original);
    bool refocused_owner = false;
    const auto connection = QObject::connect(qApp, &QApplication::focusChanged,
        [&](QWidget*, QWidget* next) { refocused_owner |= (next == f.mode); });
    QEvent event(QEvent::WindowDeactivate);
    QApplication::sendEvent(f.toolbar, &event);
    QObject::disconnect(connection);
    HDRSHOT_CHECK(visible_menu(f.toolbar) == original && !refocused_owner);
  };

  deactivate();
  QApplication::processEvents();
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click && f.overlay.selecting());

  // Reopening the same combo reuses its QListView. An old callback must
  // distinguish two openings even when both widget pointers are identical.
  {
    auto* next = f.mode;
    deactivate();
    f.mode->hidePopup();
    next->showPopup();
    auto* reopened = check_open_menu(f.toolbar, next);
    QApplication::processEvents();
    HDRSHOT_CHECK(visible_menu(f.toolbar) == reopened && *f.activation.outside_click);
    HDRSHOT_CHECK(!f.backend.request);
    next->hidePopup();
  }
}

void switching_and_outside_clicks_dismiss_once_and_release_the_monitor() {
  std::shared_ptr<std::function<void()>> monitor;
  QPointer<QListView> destroyed_list;
  {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.select();
    monitor = f.activation.outside_click;
    const auto anchor = global_rect(f.begin);
    auto* original = open_range_menu(f);
    const auto point = f.system->rect().center();
    mouse(f.system, QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
    mouse(f.system, QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(global_rect(f.begin) == anchor && !original->isVisible() && !*monitor && f.system->isChecked());
    open_range_menu(f);
    HDRSHOT_CHECK(static_cast<bool>(*monitor));
    auto external_click = *monitor;
    external_click();
    qApp->processEvents();
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*monitor && f.overlay.selecting() && !f.backend.request);

    QToolButton other_target;
    other_target.show();
    int clicks = 0;
    QObject::connect(&other_target, &QToolButton::clicked, [&clicks] { ++clicks; });
    f.mode->showPopup();
    check_open_menu(f.toolbar, f.mode);
    const auto outside = other_target.rect().center();
    mouse(&other_target, QEvent::MouseButtonPress, outside, Qt::LeftButton, Qt::LeftButton);
    mouse(&other_target, QEvent::MouseButtonRelease, outside, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(clicks == 1 && !visible_menu(f.toolbar) && !*monitor && !f.backend.request);

    open_range_menu(f);
    f.backend.defer_queries = true;
    drag(f.surface, {340, 230}, {480, 320});
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*monitor && f.backend.pending.size() == 1);
    const auto& [query, complete] = f.backend.pending.front();
    HDRSHOT_CHECK((query.selection.local_pixels == PixelRect{680, 460, 280, 180}));
    RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
    destroyed_list = open_range_menu(f);
  }
  QApplication::processEvents();
  HDRSHOT_CHECK(destroyed_list.isNull() && !*monitor);
}

void audio_rechecks_keep_the_toolbar_and_menu_still() {
  // Comparing only the final frames misses a transient row that appears and
  // disappears within the same input event.
  struct LayoutChanges final : QObject {
    bool changed{};
    bool eventFilter(QObject*, QEvent* event) override {
      if (event->type() == QEvent::Move || event->type() == QEvent::Resize ||
          event->type() == QEvent::Show || event->type() == QEvent::Hide) changed = true;
      return false;
    }
  };
  for (const bool bottom_edge : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    if (bottom_edge) drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    else f.select();
    auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
    auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
    HDRSHOT_CHECK(summary && summary->isVisible() && notice);
    const auto caption = summary->text();
    HDRSHOT_CHECK(caption.contains("4:2:0") && caption.contains("30 fps"));
    auto* list = open_range_menu(f);
    qApp->processEvents();
    LayoutChanges events;
    for (auto* widget : std::array<QWidget*, 8>{f.toolbar, f.begin->parentWidget(), list->parentWidget(),
                                               f.begin, f.system, summary, notice, f.microphone})
      widget->installEventFilter(&events);
    f.backend.defer_queries = true;
    RecordingAudioSelection expected;
    for (int row : {0, 0, 1, 0, 0, 1, 0, 1}) {
      if (row == 0) expected.system = !expected.system;
      else expected.microphone = !expected.microphone;
      (row ? f.microphone : f.system)->click();
      const auto placements = f.activation.toolbar_placements;
      if (f.backend.sources.back().command.enabled) {
        for (int pulse = 1; pulse <= 20; ++pulse)
          f.backend.publish(f.backend.sources.size() - 1, RecordingSourcePhase::active, float(pulse) / 20.f);
        HDRSHOT_CHECK(f.activation.toolbar_placements == placements);
      }
      qApp->processEvents();
      HDRSHOT_CHECK(f.backend.pending.empty() && f.backend.cast_pending.empty());
      HDRSHOT_CHECK(f.system->isChecked() == expected.system && f.microphone->isChecked() == expected.microphone);
      HDRSHOT_CHECK(!events.changed && summary->text() == caption && visible_menu(f.toolbar) == list);
      HDRSHOT_CHECK(f.begin->isEnabled() && f.share->isEnabled() && !notice->isVisible());
    }
    HDRSHOT_CHECK(f.backend.sources.size() == 8);
  }
}

void chroma_fallback_is_reused_only_for_the_same_video_selection() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
  f.overlay.apply_settings(f.prefs);
  f.backend.defer_queries = true;
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
  HDRSHOT_CHECK(notice && summary);
  const auto fallback = [&] {
    HDRSHOT_CHECK(f.backend.pending.size() == 1);
    const auto [query, complete] = f.backend.pending.front();
    f.backend.pending.clear();
    HDRSHOT_CHECK(query.format.chroma_preference == RecordingChromaPreference::prefer_444);
    complete(query.id, Result<ResolvedRecording, Error>::success({query.selection, query.format,
        RecordingChroma::yuv420, Error{ErrorCode::unsupported_encoding, "test", Retryability::never, {}},
        query.audio}));
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled() && summary->text().contains("4:2:0"));
    HDRSHOT_CHECK(notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback"));
  };
  const auto check_fresh = [&] {
    HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled() && !notice->isVisible());
    HDRSHOT_CHECK(summary->isVisible() && !summary->text().contains("4:2:0"));
  };
  drag(f.surface, {31, 41}, {286, 192});
  fallback();
  const auto caption = summary->text();
  auto* list = open_range_menu(f);
  const auto frame = global_rect(f.toolbar);
  f.microphone->click();
  HDRSHOT_CHECK(f.begin->isEnabled() && summary->text() == caption && global_rect(f.toolbar) == frame);
  HDRSHOT_CHECK(notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback"));
  HDRSHOT_CHECK(f.backend.pending.empty());
  escape(list);

  f.reopen();
  drag(f.surface, {31, 41}, {286, 192});
  check_fresh();
  fallback();
  drag(f.surface, {286, 192}, {240, 160});
  check_fresh();
  fallback();
  f.mode->setCurrentIndex(1);
  check_fresh();
  const auto& [query, complete] = f.backend.pending.front();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv444);
  HDRSHOT_CHECK(f.begin->isEnabled() && !notice->isVisible() && summary->text().contains("4:4:4"));
}

int lit_segments(QWidget* button) {
  const auto image = button->grab().toImage();
  int lit = 0;
  for (int i = 0; i < 5; ++i) {
    const auto color = logical_pixel(image, 9 + 5 * i, 31);
    if (color.green() > color.red() + 30 && color.green() > color.blue() + 15) ++lit;
  }
  return lit;
}

void audio_buttons_reject_stale_starts_and_support_keyboard_and_accessibility() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.toolbar->activateWindow();
  f.system->setFocus(Qt::TabFocusReason);
  qApp->processEvents();
  HDRSHOT_CHECK(f.toolbar->focusWidget() == f.system);
  if (auto prefix = qEnvironmentVariable("HDRSHOT_CONTROLS_CAPTURE"); !prefix.isEmpty())
    HDRSHOT_CHECK(f.toolbar->grab().save(prefix + "-preview.png"));
  for (auto* button : {f.system, f.microphone}) {
    HDRSHOT_CHECK(button->isVisible() && !button->isChecked() && button->size() == QSize(38, 38));
    HDRSHOT_CHECK(button->accessibleDescription() == qtTrId("recording.audio.off"));
    const auto image = button->grab().toImage();
    const auto slash = logical_pixel(image, 10, 10);
    const auto backing = logical_pixel(image, 10, 14);
    HDRSHOT_CHECK(std::abs(slash.lightness() - backing.lightness()) > 60);
    HDRSHOT_CHECK(button->focusPolicy() == Qt::StrongFocus);
  }
  const auto get_hotkey = [&] {
    return f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
  };
  auto stale_none = get_hotkey();
  auto* ax = QAccessible::queryAccessibleInterface(f.system);
  HDRSHOT_CHECK(ax && ax->text(QAccessible::Name) == qtTrId("recording.audio.system"));
  HDRSHOT_CHECK(ax->actionInterface() &&
                ax->actionInterface()->actionNames().contains(QAccessibleActionInterface::pressAction()));
  ax->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
  QEventLoop wait;
  QTimer::singleShot(180, &wait, &QEventLoop::quit);
  wait.exec();
  HDRSHOT_CHECK(f.system->isChecked() && ax->state().checked && !f.microphone->isChecked());
  auto stale_system = get_hotkey();
  mode_key(f.system, Qt::Key_Tab);
  HDRSHOT_CHECK(f.toolbar->focusWidget() == f.microphone);
  for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
    QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
    QApplication::sendEvent(f.microphone, &space);
  }
  HDRSHOT_CHECK(f.system->isChecked() && f.microphone->isChecked() && f.backend.sources.size() == 2);
  stale_system();
  stale_none();
  HDRSHOT_CHECK(!f.backend.request);
  auto current = get_hotkey();
  f.backend.publish(0, RecordingSourcePhase::active, .6f);
  HDRSHOT_CHECK(lit_segments(f.system) == 3 && !lit_segments(f.microphone));
  current();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.audio == (RecordingAudioSelection{true, true}));
  auto request = *f.backend.request;
  f.cancel->click();
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.system->isChecked() && f.microphone->isChecked());
  HDRSHOT_CHECK(f.system->accessibleDescription() == qtTrId("recording.audio.retained") &&
                f.backend.sources.size() == 2 && !lit_segments(f.system));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->attempt != request.attempt &&
                f.backend.request->resolved.audio == request.resolved.audio &&
                f.backend.request->resolved.selection == request.resolved.selection &&
                f.backend.request->resolved.format == request.resolved.format &&
                f.backend.sources.size() == 4 && f.backend.sources[2].command.retry &&
                f.backend.sources[2].command.identity == f.backend.sources[0].identity &&
                f.backend.sources[2].identity != f.backend.sources[0].identity);
}

void edge_resize_preserves_preview_audio_only() {
  for (const bool share : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    f.select();
    f.system->click();
    f.microphone->click();
    auto stale = f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
    mouse(f.surface, QEvent::MouseButtonPress, {286, 192}, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, {287, 192}, Qt::NoButton, Qt::LeftButton);
    HDRSHOT_CHECK(stale && !f.toolbar->isVisible() && f.backend.sources.size() == 2);
    stale();
    HDRSHOT_CHECK(!f.backend.request && !f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {}));
    mouse(f.surface, QEvent::MouseButtonRelease, {287, 192}, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(f.system->isChecked() && f.microphone->isChecked() && f.backend.sources.size() == 2);
    (share ? f.share : f.begin)->click();
    HDRSHOT_CHECK(f.backend.request && bool(f.backend.request->cast) == share &&
                  f.backend.request->resolved.audio == (RecordingAudioSelection{true, true}));
  }
  enum class Loss { ungrab, hide, settings, size };
  for (const auto loss : {Loss::ungrab, Loss::hide, Loss::settings, Loss::size}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    f.select();
    f.system->click();
    f.microphone->click();
    mouse(f.surface, QEvent::MouseButtonPress, {286, 192}, Qt::LeftButton, Qt::LeftButton);
    HDRSHOT_CHECK(f.backend.sources.size() == 2 && !f.toolbar->isVisible());
    if (loss == Loss::ungrab) {
      QEvent cancel(QEvent::UngrabMouse);
      QApplication::sendEvent(f.surface, &cancel);
    } else if (loss == Loss::hide) {
      QHideEvent hidden;
      QApplication::sendEvent(f.surface, &hidden);
    } else if (loss == Loss::settings) {
      f.overlay.set_settings_active(true);
      HDRSHOT_CHECK(!f.surface->isVisible());
      f.overlay.set_settings_active(false);
    } else {
      ++f.screens.front().display.capture_size_px.width;  // Same display id and generation.
      f.overlay.update_displays(f.screens, RecordingClock::now());
    }
    const bool retired = loss == Loss::size || loss == Loss::hide;
    if (retired) {
      HDRSHOT_CHECK(!f.overlay.busy() && f.backend.retired.size() == 1 &&
                    !f.backend.sources[0].command.scope_gate->open());
    } else {
      HDRSHOT_CHECK(f.overlay.selecting() && f.backend.sources.size() == 4 &&
                    !f.backend.sources[2].command.enabled && !f.backend.sources[3].command.enabled);
    }
    if (f.surface) mouse(f.surface, QEvent::MouseButtonRelease, {287, 192}, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(!f.backend.request && !f.toolbar->isVisible() &&
                  f.backend.sources.size() == (retired ? 2u : 4u));
  }
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.system->click();
  drag(f.surface, {100, 100}, {210, 180});
  HDRSHOT_CHECK(!f.system->isChecked() && f.backend.sources.size() == 2 && !f.backend.sources[1].command.enabled);
}

void audio_survives_start_failure_and_resets_on_new_open() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.system->click();
  f.microphone->click();
  confirm_mode_by_mouse(f, 1);
  f.begin->click();
  const auto initial = *f.backend.request;
  HDRSHOT_CHECK((initial.resolved.audio == RecordingAudioSelection{true, true}));
  f.backend.update(initial.attempt, RecordingFailure{
      {ErrorCode::capture_failed, "test", Retryability::after_user_action, {}}, {}});
  f.backend.sources[1].identity->invalidate_retry();  // Failure raced the queued release.
  f.backend.update(initial.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && f.begin->isEnabled() && f.system->isChecked() &&
                !f.microphone->isChecked() && f.backend.sources.size() == 2);
  f.begin->click();
  const auto retry = *f.backend.request;
  HDRSHOT_CHECK(retry.attempt != initial.attempt && retry.resolved.audio == (RecordingAudioSelection{true, false}) &&
                retry.resolved.selection == initial.resolved.selection);
  f.backend.update(retry.attempt, RecordingFirstFrame{retry.resolved, {}, RecordingClock::now()});
  f.stop->click();
  f.backend.update(retry.attempt, RecordingReceipt{retry.resolved, std::chrono::milliseconds(100),
      f.temp.filePath("finished.mp4").toStdString()});
  f.backend.update(retry.attempt, RecordingReleased{});
  f.reopen();
  f.select();
  HDRSHOT_CHECK(!f.system->isChecked() && !f.microphone->isChecked());
  HDRSHOT_CHECK(f.system->accessibleDescription() == qtTrId("recording.audio.off"));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.audio == RecordingAudioSelection{} && f.backend.sources.size() == 3);
}

void permissions_during_selection_do_not_block_video_or_reopen_old_inputs() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  const auto bounds = f.toolbar->geometry();
  f.backend.defer_sources = true;
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(f.backend.sources.empty());
  f.microphone->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 1 && f.backend.sources[0].command.enabled && !f.microphone->isChecked());
  HDRSHOT_CHECK(f.microphone->accessibleDescription().contains(qtTrId("recording.audio.waiting")));
  f.system->click();
  f.backend.publish(1, RecordingSourcePhase::opening);
  HDRSHOT_CHECK(f.system->accessibleDescription().contains(qtTrId("recording.audio.opening")));
  f.backend.publish(1, RecordingSourcePhase::active, .84f);
  HDRSHOT_CHECK(f.system->isChecked() && lit_segments(f.system) == 5);
  const auto capture = qEnvironmentVariable("HDRSHOT_CONTROLS_CAPTURE");
  if (!capture.isEmpty()) HDRSHOT_CHECK(f.toolbar->grab().save(capture + "-permission.png"));
  f.microphone->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 3 && !f.backend.sources[2].command.enabled);
  f.backend.publish(0, RecordingSourcePhase::active, 1.f);
  HDRSHOT_CHECK(!f.microphone->isChecked() && !lit_segments(f.microphone));
  f.microphone->click();
  f.backend.publish(3, RecordingSourcePhase::failed, 0.f, RecordingSourceError::permission_denied);
  HDRSHOT_CHECK(f.microphone->accessibleDescription() ==
      qtTrId("recording.audio.retry").arg(qtTrId("recording.audio.denied")));
  if (!capture.isEmpty()) HDRSHOT_CHECK(f.toolbar->grab().save(capture + "-denied.png"));
  f.backend.publish(3, RecordingSourcePhase::active, 1.f);
  HDRSHOT_CHECK(!f.microphone->isChecked() && f.system->isChecked() && f.toolbar->geometry() == bounds);
  HDRSHOT_CHECK(f.share->isEnabled() && f.begin->isEnabled() && f.backend.pending.empty() &&
                f.backend.cast_pending.empty());
  f.microphone->click();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 5 && f.backend.request->source_generation[1] ==
                f.backend.sources[4].command.generation);
  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(!lit_segments(f.hud_system) && !f.hud_microphone->isChecked());
  f.backend.publish(4, RecordingSourcePhase::active, 1.f);
  HDRSHOT_CHECK(!f.hud_microphone->isChecked());
  f.backend.publish(4, RecordingSourcePhase::active, .21f, {}, request.attempt);
  HDRSHOT_CHECK(f.hud_microphone->isChecked() && lit_segments(f.hud_microphone) == 2);
  HDRSHOT_CHECK(f.backend.sources.size() == 5 && f.stop->isEnabled() && f.pause->isEnabled());
}

void preview_interrupt_and_quit_wait_for_exact_scope_retirement() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.backend.defer_release = true;
  f.select();
  f.system->click();
  const auto before = f.backend.sources.front().command;
  const auto at = RecordingClock::now();
  const auto scope = f.overlay.interrupt_route()->interrupt(at);
  HDRSHOT_CHECK(scope == before.scope && !before.scope_gate->open());
  f.overlay.interrupt(scope, at, RecordingStopReason::interrupted);
  HDRSHOT_CHECK(f.overlay.busy() && !f.overlay.selecting() && !f.toolbar->isVisible());
  f.overlay.open(f.screens, f.prefs);
  HDRSHOT_CHECK(!f.overlay.selecting() && f.backend.retired == std::vector{scope});
  f.backend.releases.front()();
  HDRSHOT_CHECK(!f.overlay.busy());
  f.reopen();
  f.select();
  f.microphone->click();
  f.overlay.interrupt(scope, at, RecordingStopReason::interrupted);
  f.backend.publish(0, RecordingSourcePhase::active, 1.f);
  HDRSHOT_CHECK(f.overlay.selecting() && !f.system->isChecked() && f.microphone->isChecked());
  int ready{};
  f.overlay.quit(RecordingClock::now(), [&] { ++ready; });
  f.overlay.quit(RecordingClock::now(), [&] { ++ready; });
  HDRSHOT_CHECK(ready == 0 && f.overlay.busy() && f.backend.releases.size() == 2);
  f.backend.releases[0]();
  HDRSHOT_CHECK(ready == 0);
  f.backend.releases[1]();
  HDRSHOT_CHECK(ready == 1 && !f.overlay.busy());
}

void mode_queries_and_failures_stay_independent() {
  for (const bool movie : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
    f.prefs.recording_range = RecordingRange::sdr;
    f.prefs.recording_sdr_gamut = RecordingSdrGamut::display_p3;
    f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
    f.prefs.recording_frame_rate = RecordingFrameRate::fps_120;
    f.prefs.cast_preference = CastPreference::quality;
    f.prefs.cast_frame_rate = CastFrameRate::fps_60;
    f.backend.defer_queries = true;
    f.reopen();
    drag(f.surface, {31, 41}, {286, 192});
    HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.cast_pending.size() == 1);
    const auto [file, resolve_file] = f.backend.pending.front();
    const auto [cast, resolve_cast] = f.backend.cast_pending.front();
    HDRSHOT_CHECK(cast.id != file.id && file.format.frame_rate == RecordingFrameRate::fps_120 &&
                  file.format.sdr_gamut == RecordingSdrGamut::display_p3 && cast.target == RecordingTarget::cast &&
                  cast.cast_settings->preference == CastPreference::quality &&
                  cast.format.frame_rate == RecordingFrameRate::fps_60 &&
                  cast.format.chroma_preference == RecordingChromaPreference::fixed_420 &&
                  cast.format.sdr_gamut == RecordingSdrGamut::bt709);
    const auto unavailable = Result<ResolvedRecording, Error>::failure(
        {ErrorCode::unsupported_encoding, "test", Retryability::never, {}});
    if (movie) {
      resolve_cast(cast.id, unavailable);
      RecordingBackend::answer(file, resolve_file, RecordingChroma::yuv444);
      HDRSHOT_CHECK(!f.share->isEnabled() && f.begin->isEnabled());
      f.overlay.toggle(RecordingClock::now());
      HDRSHOT_CHECK(!f.backend.request->cast && f.backend.request->capability_query == file.id);
    } else {
      resolve_file(file.id, unavailable);
      RecordingBackend::answer(cast, resolve_cast, RecordingChroma::yuv420);
      HDRSHOT_CHECK(f.share->isEnabled() && !f.begin->isEnabled());
      HDRSHOT_CHECK(f.share->toolTip().contains("4:2:0") && f.share->toolTip().contains("60 fps") &&
                    f.share->toolTip().contains("709") && !f.share->toolTip().contains("P3"));
      f.prefs.cast_preference = CastPreference::smooth;
      f.overlay.apply_settings(f.prefs);
      HDRSHOT_CHECK(!f.share->isEnabled() && f.backend.pending.size() == 1 && f.backend.cast_pending.size() == 2);
      RecordingBackend::answer(cast, resolve_cast, RecordingChroma::yuv420);
      HDRSHOT_CHECK(!f.share->isEnabled());
      const auto& [current, done] = f.backend.cast_pending.back();
      RecordingBackend::answer(current, done, RecordingChroma::yuv420);
      f.share->click();
      HDRSHOT_CHECK(f.backend.request && f.backend.request->cast && f.backend.request->capability_query == current.id &&
                    f.backend.request->resolved.cast_settings->preference == CastPreference::smooth);
    }
  }
}

void shared_hdr_reference_white_reprobes_both_actions() {
  for (const bool cast : {false, true}) {
    Fixture f;
    f.backend.defer_queries = true;
    drag(f.surface, {31, 41}, {286, 192});
    auto& chosen = cast ? f.backend.cast_pending : f.backend.pending;
    auto& alternate = cast ? f.backend.pending : f.backend.cast_pending;
    auto* action = cast ? f.share : f.begin;
    auto* other = cast ? f.begin : f.share;
    HDRSHOT_CHECK(chosen.size() == 1 && alternate.size() == 1);
    const auto [old, old_reply] = chosen.front();
    const auto [stable, stable_reply] = alternate.front();
    HDRSHOT_CHECK(old.format.hdr_reference_white == PqDiffuseWhite::nits_203 &&
                  stable.format.hdr_reference_white == PqDiffuseWhite::nits_203);
    RecordingBackend::answer(stable, stable_reply, RecordingChroma::yuv420);
    HDRSHOT_CHECK(other->isEnabled() && !action->isEnabled());
    constexpr auto white = PqDiffuseWhite::nits_100;
    f.prefs.pq_diffuse_white = white;
    if (cast) {
      f.prefs.recording_quality = RecordingQuality::high;
      f.prefs.cast_frame_rate = CastFrameRate::fps_60;
    }
    f.overlay.apply_settings(f.prefs);
    f.overlay.apply_settings(f.prefs);
    HDRSHOT_CHECK(chosen.size() == 2 && alternate.size() == 2 && !other->isEnabled() && !action->isEnabled());
    RecordingBackend::answer(old, old_reply, RecordingChroma::yuv420);
    HDRSHOT_CHECK(!action->isEnabled() && !other->isEnabled());
    const auto [current, reply] = chosen.back();
    const auto [second, second_reply] = alternate.back();
    HDRSHOT_CHECK(current.format.range == RecordingRange::hdr && current.format.hdr_reference_white == white &&
                  second.format.hdr_reference_white == white && current.id != old.id && second.id != stable.id &&
                  current.cast_settings.has_value() == cast && second.cast_settings.has_value() != cast &&
                  f.backend.cast_pending.back().first.cast_settings->hdr_reference_white == white &&
                  f.backend.cast_pending.back().first.cast_settings->frame_rate == f.prefs.cast_frame_rate &&
                  f.backend.pending.back().first.format.quality == f.prefs.recording_quality);
    RecordingBackend::answer(current, reply, RecordingChroma::yuv420);
    HDRSHOT_CHECK(action->isEnabled() && !other->isEnabled());
    RecordingBackend::answer(second, second_reply, RecordingChroma::yuv420);
    HDRSHOT_CHECK(action->isEnabled() && other->isEnabled());
    action->click();
    HDRSHOT_CHECK(f.backend.request && f.backend.request->capability_query == current.id &&
                  f.backend.request->resolved.format == current.format &&
                  f.backend.request->resolved.cast_settings == current.cast_settings);
  }
}

void unoffered_sources_and_legacy_pause_leave_the_silent_entry_usable() {
  for (const bool offer_system : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{offer_system, false}, false, false});
    f.select();
    HDRSHOT_CHECK(f.system->isVisible() && f.microphone->isVisible() && !f.microphone->isEnabled());
    f.microphone->click();
    f.system->click();
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request->resolved.audio == (RecordingAudioSelection{offer_system, false}));
    f.backend.update(f.backend.request->attempt,
        RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(!f.pause->isVisible() && f.stop->isVisible() && f.hud_microphone->isVisible() &&
                  !f.hud_microphone->isEnabled() && f.backend.sources.size() == std::size_t(offer_system));
  }
}

void save_composited_hud(Fixture& f, const QString& file) {
  // Render only our synthetic widgets. The transparent HUD and all four
  // action windows retain their independent native-equivalent coordinates.
  HDRSHOT_CHECK(QApplication::platformName() == "offscreen");
  auto frame = f.hud->grab().toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
  QPainter paint(&frame);
  for (auto* window : {f.grip->window(), f.stop->window(), f.pause->window(), f.audio_window}) {
    const auto origin = window->mapToGlobal(QPoint{}) - f.hud->mapToGlobal(QPoint{});
    HDRSHOT_CHECK(window->isVisible() && f.hud->rect().contains(QRect(origin, window->size())));
    paint.drawPixmap(origin, window->grab());
  }
  paint.end();
  HDRSHOT_CHECK(frame.save(file));
}

void source_faults_latch_until_explicit_retry_and_do_not_move_the_hud() {
  for (const bool dark : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    f.windows.reduce_motion = true;
    f.select();
    f.begin->click();
    const auto request = *f.backend.request;
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    auto* system = f.hud_system;
    auto* mic = f.hud_microphone;
    HDRSHOT_CHECK(!system->isChecked() && !mic->isChecked());
    const auto hud = f.hud->geometry();
    const auto sound = f.audio_window->geometry();
    const auto native = f.audio_window->internalWinId();
    system->click();
    mic->click();
    f.backend.publish(0, RecordingSourcePhase::active, .99f);
    f.backend.publish(1, RecordingSourcePhase::active, .64f);
    HDRSHOT_CHECK(lit_segments(system) == 5 && lit_segments(mic) == 4);
    const auto prefix = qEnvironmentVariable("HDRSHOT_CONTROLS_CAPTURE");
    const auto name = prefix + (dark ? "-dark" : "-light");
    if (!prefix.isEmpty()) save_composited_hud(f, name + "-hud-both.png");
    // A device can fail while the turn-off gesture is still in flight.
    // Releasing must not change the original intent into a retry.
    mouse(system, QEvent::MouseButtonPress, {19, 19}, Qt::LeftButton, Qt::LeftButton);
    f.backend.publish(0, RecordingSourcePhase::failed, 0.f, RecordingSourceError::disconnected);
    mouse(system, QEvent::MouseButtonRelease, {19, 19}, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(f.backend.sources.size() == 2);
    f.backend.publish(0, RecordingSourcePhase::active, .75f);
    qApp->processEvents();
    HDRSHOT_CHECK(!system->isChecked() && system->isEnabled() && mic->isChecked() && lit_segments(mic) == 4);
    HDRSHOT_CHECK(system->accessibleDescription() ==
                  qtTrId("recording.audio.retry").arg(qtTrId("recording.audio.disconnected")));
    if (!prefix.isEmpty()) save_composited_hud(f, name + "-hud-failed.png");
    const auto image = system->grab().toImage();
    const auto red = logical_pixel(image, 31, 9);
    HDRSHOT_CHECK(red.red() - red.green() > 70 && !lit_segments(system));
    system->click();
    f.backend.publish(0, RecordingSourcePhase::active, 1.f);
    HDRSHOT_CHECK(system->isChecked() && !lit_segments(system));
    f.backend.publish(2, RecordingSourcePhase::active, .85f);
    HDRSHOT_CHECK(lit_segments(system) == 5);
    mic->click();
    HDRSHOT_CHECK(!lit_segments(mic) && !mic->isChecked() && system->isChecked());
    f.backend.publish(1, RecordingSourcePhase::active, 1.f);
    HDRSHOT_CHECK(!lit_segments(mic));
    if (!prefix.isEmpty()) {
      HDRSHOT_CHECK(f.audio_window->grab().save(name + "-audio.png"));
      save_composited_hud(f, name + "-hud.png");
    }
    auto stop = f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
    system->click();
    mic->click();
    mic->click();
    HDRSHOT_CHECK(f.hud->geometry() == hud && f.audio_window->geometry() == sound &&
                  f.audio_window->internalWinId() == native && !f.backend.stopped);
    stop();
    HDRSHOT_CHECK(f.backend.stopped && !f.audio_window->isVisible() && !f.hud->isVisible());
  }
}

void hud_only_actions_are_interactive_and_pause_freezes_media_display() {
  using namespace std::chrono_literals;
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.windows.reduce_motion = true;
  f.select();
  f.system->click();
  f.microphone->click();
  f.begin->click();
  const auto request = *f.backend.request;
  const auto now = RecordingClock::now();
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now, now - 5s});
  auto* system = f.hud_system;
  auto* microphone = f.hud_microphone;
  auto* signal = f.hud->findChild<QWidget*>("recordingSignal");
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(system->isVisible() && microphone->isVisible() && signal->isVisible() && elapsed->text() == "00:05");
  HDRSHOT_CHECK(logical_pixel(signal->grab().toImage(), 5, 19) == QColor("#D32F2F"));
  HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  for (auto* widget : {signal, static_cast<QWidget*>(elapsed)})
    HDRSHOT_CHECK(widget->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(!f.audio_window->windowFlags().testFlag(Qt::WindowTransparentForInput) &&
                !f.audio_window->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus) &&
                f.audio_window->size() == QSize(81, 38) && !f.audio_window->childAt(40, 19));
  const auto audio_image = f.audio_window->grab().toImage();
  HDRSHOT_CHECK(logical_pixel(audio_image, 40, 19).alpha() == 0 && logical_pixel(audio_image, 1, 19).alpha() != 0);
  for (auto* button : {system, microphone}) {
    HDRSHOT_CHECK(button->focusPolicy() == Qt::StrongFocus);
    mouse(button, QEvent::MouseButtonPress, {17, 17}, Qt::LeftButton, Qt::LeftButton);
    mouse(button, QEvent::MouseButtonRelease, {43, 17}, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(button->isChecked() && f.backend.sources.size() == 2);
  }
  for (auto* action : {f.grip, static_cast<QWidget*>(f.stop), static_cast<QWidget*>(f.pause)}) {
    HDRSHOT_CHECK(action->isVisible() && action->size() == QSize(38, 38));
    HDRSHOT_CHECK(action->window()->size() == action->size());
    HDRSHOT_CHECK(action->window()->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
    HDRSHOT_CHECK(!action->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
#ifdef _WIN32
    const auto hit_area = action->window()->grab().toImage();
    for (int y = 0; y < hit_area.height(); ++y)
      for (int x = 0; x < hit_area.width(); ++x)
        HDRSHOT_CHECK(hit_area.pixelColor(x, y).alpha() != 0);
#endif
  }
  const auto stop_position = f.stop->window()->geometry();
  const auto pause_position = f.pause->window()->geometry();
  HDRSHOT_CHECK(stop_position.right() < system->mapToGlobal(QPoint{}).x() &&
                pause_position.left() > microphone->mapToGlobal(QPoint{microphone->width(), 0}).x());
  HDRSHOT_CHECK(logical_pixel(f.stop->grab().toImage(), 19, 7) == QColor("#D32F2F"));
  f.backend.publish(0, RecordingSourcePhase::active, .67f, {}, request.attempt, now);
  f.backend.publish(1, RecordingSourcePhase::active, 0.f, {}, request.attempt, now);
  HDRSHOT_CHECK(system->accessibleDescription().contains(qtTrId("recording.audio.meter_level").arg(4)));
  HDRSHOT_CHECK(microphone->accessibleDescription().contains(qtTrId("recording.audio.meter_level").arg(0)));
  HDRSHOT_CHECK(lit_segments(system) == 4 && !lit_segments(microphone));
  f.backend.publish(1, RecordingSourcePhase::failed, 0.f, RecordingSourceError::unavailable, request.attempt, now + 1ms);
  HDRSHOT_CHECK(microphone->accessibleDescription() ==
                qtTrId("recording.audio.retry").arg(qtTrId("recording.audio.unavailable")));
  f.pause->click();
  f.pause->click();
  HDRSHOT_CHECK(f.backend.pause_commands.size() == 1 && !f.pause->isEnabled() && f.stop->isEnabled());
  const auto paused = f.backend.pause_commands.back();
  f.backend.update(request.attempt, RecordingPauseApplied{paused.sequence, true, paused.at, 5s});
  const auto held_meter = system->grab().toImage();
  const auto paused_icon = signal->grab().toImage();
  f.backend.publish(0, RecordingSourcePhase::active, 1.f, {}, request.attempt, paused.at + 1s);
  HDRSHOT_CHECK(system->grab().toImage() == held_meter && signal->grab().toImage() == paused_icon);
  HDRSHOT_CHECK(elapsed->text() == "00:05" && f.hud->accessibleName() == qtTrId("recording.pause.paused"));
  HDRSHOT_CHECK(f.pause->isEnabled() && f.pause->accessibleName() == qtTrId("recording.pause.resume"));
  HDRSHOT_CHECK(f.stop->window()->geometry() == stop_position && f.pause->window()->geometry() == pause_position);
  f.audio_window->activateWindow();
  system->setFocus(Qt::TabFocusReason);
  qApp->processEvents();
  mode_key(system, Qt::Key_Tab);
  HDRSHOT_CHECK(f.audio_window->focusWidget() == microphone);
  for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
    QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
    QApplication::sendEvent(microphone, &space);
  }
  HDRSHOT_CHECK(microphone->isChecked() && !lit_segments(microphone));
  f.backend.publish(2, RecordingSourcePhase::active, .87f);
  HDRSHOT_CHECK(!lit_segments(microphone));
  f.pause->click();
  HDRSHOT_CHECK(f.backend.pause_commands.size() == 2 && !f.pause->isEnabled());
  const auto resume = f.backend.pause_commands.back();
  HDRSHOT_CHECK(!resume.paused && f.stop->isEnabled());
  f.backend.update(request.attempt, RecordingPauseApplied{resume.sequence, false, resume.at, 5s});
  HDRSHOT_CHECK(f.pause->isEnabled() && f.pause->accessibleName() == qtTrId("recording.pause.pause"));
  HDRSHOT_CHECK(f.hud->accessibleName() == qtTrId("recording.pause.recording") && f.stop->window()->geometry() == stop_position);
  HDRSHOT_CHECK(!lit_segments(system) && !lit_segments(microphone));
  f.backend.publish(2, RecordingSourcePhase::active, .41f);
  HDRSHOT_CHECK(lit_segments(microphone) == 3);
  f.stop->click();
  HDRSHOT_CHECK(!f.hud->isVisible() && !f.pause->isVisible() && !f.stop->isVisible() && f.backend.stopped);
}

void dragging_the_hud_moves_only_this_attempts_controls() {
  HDRSHOT_CHECK(QApplication::platformName() == "offscreen");
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  f.select();
  const auto start = [&] {
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request && !f.grip->isVisible());
    const auto request = *f.backend.request;
    f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    qApp->processEvents();
    HDRSHOT_CHECK(f.hud->height() == 54 && f.windows.get(RecordingWindowRole::grip) == f.grip->window());
    return request;
  };
  const auto request = start();
  const auto automatic = f.hud->geometry();
  const auto placements = f.activation.action_frames;
  const auto* border = f.windows.get(RecordingWindowRole::border);
  const auto outline = border->geometry();
  std::map<QWidget*, WId> ids;
  for (auto* window : {f.hud, f.grip->window(), f.stop->window(), f.audio_window, f.pause->window()})
    ids.emplace(window, window->internalWinId());
  check_grip(f.hud, f.grip, f.stop, "recordingGripSeparator");
  auto* screen = f.screens.front().screen.data();
  const auto desktop = screen->geometry();
  const auto available = screen->availableGeometry().intersected(desktop).adjusted(5, 5, -5, -5);
  const auto moved = [&](QPoint origin) {
    const auto delta = origin - automatic.topLeft();
    HDRSHOT_CHECK(f.hud->geometry() == automatic.translated(delta) && f.activation.hud_frame == f.hud->geometry());
    for (const auto& [window, bounds] : placements)
      HDRSHOT_CHECK(window->geometry() == bounds.translated(delta) && f.activation.action_frames.at(window) == window->geometry());
    for (const auto& [window, id] : ids) HDRSHOT_CHECK(id && window->internalWinId() == id && window->isVisible());
    HDRSHOT_CHECK(!f.backend.stopped && f.windows.prepares == 1 && !f.windows.drains &&
                  f.backend.request->attempt == request.attempt && f.backend.request->resolved.selection == request.resolved.selection);
  };
  moved(automatic.topLeft());
  const auto middle = available.topLeft() + QPoint((available.width() - f.hud->width()) / 2,
                                                  (available.height() - f.hud->height()) / 2);
  const auto end = available.bottomRight() - f.hud->rect().bottomRight();
  for (int dx : {-1, 1}) for (int dy : {-1, 1}) {
    drag_by(f.grip, {dx * desktop.width(), dy * desktop.height()});
    moved({dx < 0 ? available.left() : end.x(), dy < 0 ? available.top() : end.y()});
  }
  drag_by(f.grip, middle - f.hud->pos());
  moved(middle);
  const auto base = f.grip->mapToGlobal(f.grip->rect().center());
  for (auto reason : {QEvent::UngrabMouse, QEvent::WindowDeactivate, QEvent::MouseMove}) {
    pointer_at(f.grip, QEvent::MouseButtonPress, base);
    if (reason == QEvent::MouseMove) pointer_at(f.grip, reason, base + QPoint(0, 15), Qt::NoButton);
    else {
      QEvent event(reason);
      QApplication::sendEvent(f.grip, &event);
    }
    pointer_at(f.grip, QEvent::MouseMove, base + QPoint(0, 27));
    pointer_at(f.grip, QEvent::MouseButtonRelease, base + QPoint(0, 31));
    moved(middle);
  }
  pointer_at(f.grip, QEvent::MouseButtonPress, base);
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(f.grip, &leave);
  pointer_at(f.grip, QEvent::MouseMove, base + QPoint(0, 26));
  moved(middle + QPoint(0, 26));
  pointer_at(f.grip, QEvent::MouseButtonRelease, base + QPoint(0, 36));
  pointer_at(f.grip, QEvent::MouseMove, base + QPoint(0, 90));
  moved(middle + QPoint(0, 36));
  HDRSHOT_CHECK(f.backend.pause_commands.empty() && f.backend.sources.empty() && border->geometry() == outline);
  for (bool paused : {true, false}) {
    f.pause->click();
    const auto command = f.backend.pause_commands.back();
    HDRSHOT_CHECK(command.paused == paused);
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, paused, command.at, {}});
    if (paused) drag_by(f.grip, {0, -36});
    moved(middle);
  }
  f.hud_system->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 1 && f.backend.sources.front().command.attempt == request.attempt);
  moved(middle);
  const QPoint shift(-12, 15);
  Q_EMIT screen->geometryChanged(desktop.translated(shift));
  moved(middle + shift);
  Q_EMIT screen->geometryChanged(desktop);
  moved(middle);
  drag_by(f.grip, available.topLeft() - middle);
  moved(available.topLeft());
  f.stop->click();
  HDRSHOT_CHECK(f.backend.stopped && !f.grip->isVisible() && !f.hud->findChild<QFrame*>("recordingGripSeparator")->isVisible());
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
  f.backend.update(request.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && !f.windows.get(RecordingWindowRole::grip));
  const auto next = start();
  HDRSHOT_CHECK(next.attempt != request.attempt && f.hud->geometry() == automatic);
}

void hover_action(QWidget& window, bool hovered) {
  if (hovered) {
    const auto local = window.rect().center();
    QEnterEvent enter(local, local, window.mapToGlobal(local));
    QApplication::sendEvent(&window, &enter);
  } else {
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&window, &leave);
  }
}

void cast_microphone_retry_is_distinct_from_transport_audio_failure() {
  HDRSHOT_CHECK(QApplication::platformName() == "offscreen");
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.select();
  f.system->click();
  f.backend.defer_sources = true;
  f.microphone->click();
  f.backend.publish(1, RecordingSourcePhase::failed, 0.f, RecordingSourceError::permission_denied);
  const auto denied = qtTrId("recording.audio.denied");
  HDRSHOT_CHECK(f.system->isChecked() && f.microphone->toolTip().contains(denied) && f.share->isEnabled());
  f.share->click();
  auto* host = dynamic_cast<CastHost*>(top_level("castToolbar"));
  HDRSHOT_CHECK(host && f.backend.request && f.backend.request->cast);
  const auto request = *f.backend.request;
  HDRSHOT_CHECK(request.resolved.audio == (RecordingAudioSelection{true, false}));
  CastHostTestAccess::prime(*host, request);
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  f.backend.publish(0, RecordingSourcePhase::active, .8f, {}, request.attempt);
  qApp->processEvents();
  auto* mic = host->findChild<QToolButton*>("recordingMicrophoneAudio");
  auto* system = host->findChild<QToolButton*>("recordingSystemAudio");
  auto* stop = host->findChild<QToolButton*>("castStop");
  HDRSHOT_CHECK(mic && system && stop && system->isChecked() && lit_segments(system) == 4);
  const auto position = mic->geometry();
  const auto red = [mic] {
    const auto ink = logical_pixel(mic->grab().toImage(), 31, 9);
    return ink.red() - ink.green() > 70;
  };
  const auto check_failure = [&](const QString& reason) {
    HDRSHOT_CHECK(mic->isVisible() && mic->isEnabled() && !mic->isChecked() && mic->toolTip().isEmpty());
    HDRSHOT_CHECK(mic->accessibleDescription() == qtTrId("recording.audio.retry").arg(reason));
    HDRSHOT_CHECK(CastHostTestAccess::status(*host) == reason && mic->geometry() == position);
    HDRSHOT_CHECK(system->isChecked() && stop->isVisible() && stop->isEnabled() && !f.backend.stopped);
    HDRSHOT_CHECK(red() && !lit_segments(mic));
  };
  host->activateWindow();
  stop->setFocus(Qt::TabFocusReason);
  qApp->processEvents();
  hover_action(*mic, true);
  check_failure(denied);
  hover_action(*mic, false);
  HDRSHOT_CHECK(CastHostTestAccess::status(*host) != denied);
  mic->setFocus(Qt::TabFocusReason);
  qApp->processEvents();
  HDRSHOT_CHECK(mic->hasFocus());
  check_failure(denied);
  for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
    QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
    QApplication::sendEvent(mic, &space);
  }
  HDRSHOT_CHECK(f.backend.sources.size() == 3 && f.backend.sources[2].command.enabled &&
                f.backend.sources[2].command.attempt == request.attempt && !red());
  f.backend.publish(2, RecordingSourcePhase::failed, 0.f, RecordingSourceError::unavailable);
  check_failure(qtTrId("recording.audio.unavailable"));
  mouse(mic, QEvent::MouseButtonPress, {19,19}, Qt::LeftButton, Qt::LeftButton);
  mouse(mic, QEvent::MouseButtonRelease, {19,19}, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(f.backend.sources.size() == 4 && f.backend.sources[3].command.enabled &&
                f.backend.sources[3].command.generation > f.backend.sources[2].command.generation);
  f.backend.publish(3, RecordingSourcePhase::active, .6f);
  f.backend.publish(2, RecordingSourcePhase::failed, 0.f, RecordingSourceError::disconnected);
  HDRSHOT_CHECK(mic->isChecked() && lit_segments(mic) == 3 && !red());
  CastHostTestAccess::invite(*host);
  CastHostTestAccess::notify(*host, {{"op","audio_unavailable"}});
  HDRSHOT_CHECK(CastHostTestAccess::status(*host) == qtTrId("cast.host.audio_unavailable"));
  HDRSHOT_CHECK(mic->isChecked() && !red() && system->isChecked() && !f.backend.stopped);
  CastHostTestAccess::notify(*host, {{"op","audio_available"}});
  HDRSHOT_CHECK(CastHostTestAccess::status(*host) != qtTrId("cast.host.audio_unavailable") &&
                f.backend.sources.size() == 4 && mic->isChecked() && system->isChecked());
  stop->click();
  HDRSHOT_CHECK(host->source->closed());
  qApp->processEvents();  // CastHost queues the owner callback after closing ingress.
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::user);
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingReleased{});
  qApp->processEvents();
}

void action_feedback_stays_in_the_existing_hud_through_resume_and_timeout() {
  for (const auto fallback : {false, true}) {
    using namespace std::chrono_literals;
    Fixture f(RecordingHotkeyClockSample::now, true, {{}, true, true});
    f.backend.confirm_stops = false;
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, fallback ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    const auto error_ink = fallback ? QStringLiteral("#FF9AA5") : QStringLiteral("#A72424");
    if (fallback) {
      f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
      f.overlay.apply_settings(f.prefs);
    }
    // Right/bottom edge stresses both screen clamping and action insets without a live display.
    const auto edge = f.surface->rect().bottomRight() - QPoint(2, 2);
    const auto from = edge - QPoint(180, 150);
    mouse(f.surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, edge, Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, edge, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled());
    f.begin->click();
    const auto request = *f.backend.request;
    auto resolved = request.resolved;
    if (fallback) resolved.chroma = RecordingChroma::yuv420;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    f.backend.update(request.attempt, RecordingFirstFrame{resolved, {}, now, now - 5s});
    auto* feedback = f.hud->findChild<QLabel*>("recordingActionFeedback");
    auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
    HDRSHOT_CHECK(feedback && !feedback->isVisible() && notice->isVisible() == fallback);
    auto& stop = *f.stop->window();
    auto& pause = *f.pause->window();
    const auto hud_bounds = f.hud->geometry();
    const auto stop_bounds = stop.geometry();
    const auto pause_bounds = pause.geometry();
    const auto hud_native = f.hud->winId();
    const auto stop_native = stop.winId();
    const auto pause_native = pause.winId();
    const auto window_count = QApplication::topLevelWidgets().size();
    const auto check_feedback = [&](const char* id) {
      const QRect feedback_bounds(feedback->mapToGlobal(QPoint{}), feedback->size());
      HDRSHOT_CHECK(feedback->isVisible() && feedback->text() == qtTrId(id));
      HDRSHOT_CHECK(!feedback->isWindow() && feedback->window() == f.hud);
      HDRSHOT_CHECK(feedback->testAttribute(Qt::WA_TransparentForMouseEvents));
      HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
      HDRSHOT_CHECK(hud_bounds.contains(feedback_bounds) && f.surface->screen()->availableGeometry().contains(hud_bounds));
      HDRSHOT_CHECK(!feedback_bounds.intersects(stop_bounds) && !feedback_bounds.intersects(pause_bounds));
      HDRSHOT_CHECK(hud_bounds == f.hud->geometry() && stop_bounds == stop.geometry() && pause_bounds == pause.geometry());
      HDRSHOT_CHECK(hud_native == f.hud->winId() && stop_native == stop.winId() && pause_native == pause.winId());
      HDRSHOT_CHECK(QApplication::topLevelWidgets().size() == window_count);
      HDRSHOT_CHECK(f.stop->isEnabled() && f.stop->toolTip().isEmpty() && f.pause->toolTip().isEmpty());
      HDRSHOT_CHECK(notice->isVisible() == fallback);
    };
    hover_action(stop, true);
    check_feedback("recording.hint.stop");
    hover_action(stop, false);
    HDRSHOT_CHECK(!feedback->isVisible());
    hover_action(pause, true);
    check_feedback("recording.hint.pause");
    f.pause->click();
    HDRSHOT_CHECK(!feedback->isVisible() && !f.pause->isEnabled());
    auto command = f.backend.pause_commands.back();
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, true, command.at, 5s});
    check_feedback("recording.hint.resume");
    hover_action(pause, false);
    HDRSHOT_CHECK(!feedback->isVisible());
    f.pause->click();
    command = f.backend.pause_commands.back();
    HDRSHOT_CHECK(!command.paused);
    check_feedback("recording.hint.resuming");
    hover_action(stop, true);
    check_feedback("recording.hint.resuming");
    const Error timeout{ErrorCode::capture_failed, "test", Retryability::after_user_action,
                        {{"reason", "recording_resume_frame"}}};
    f.backend.update(request.attempt, RecordingPauseRejected{command.sequence + 1, timeout});
    check_feedback("recording.hint.resuming");
    f.backend.update(request.attempt, RecordingPauseRejected{command.sequence, timeout});
    check_feedback("recording.hint.resume_failed");
    HDRSHOT_CHECK(feedback->styleSheet().contains(error_ink));
    HDRSHOT_CHECK(f.pause->isEnabled() && feedback->accessibleDescription() == qtTrId("recording.pause.resume_frame"));
    f.pause->click();
    command = f.backend.pause_commands.back();
    check_feedback("recording.hint.resuming");
    HDRSHOT_CHECK(!feedback->styleSheet().contains(error_ink));
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, false, command.at, 5s,
        f.windows.generation});
    check_feedback("recording.hint.stop");
    hover_action(stop, false);
    HDRSHOT_CHECK(!feedback->isVisible() && feedback->accessibleDescription().isEmpty());
    f.pause->click();
    command = f.backend.pause_commands.back();
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, true, command.at, 5s});
    f.pause->click();
    command = f.backend.pause_commands.back();
    check_feedback("recording.hint.resuming");
    f.stop->click();
    HDRSHOT_CHECK(!feedback->isVisible() && !f.hud->isVisible() && f.backend.stopped);
    hover_action(stop, true);
    HDRSHOT_CHECK(feedback->isHidden());
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, false, command.at, 5s,
        f.windows.generation});
    HDRSHOT_CHECK(!feedback->isVisible() && !f.hud->isVisible());
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingReleased{});
  }
}


void failed_start_uses_error_color_and_retry_returns_to_neutral_waiting() {
  for (const bool dark : {false, true}) {
    Fixture f;
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    f.select();
    const auto anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, anchor);
    auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
    auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
    const auto neutral = waiting->palette().color(QPalette::WindowText);
    HDRSHOT_CHECK(neutral == QColor(dark ? "#EAEAEA" : "#383838"));
    HDRSHOT_CHECK(f.begin->parentWidget()->styleSheet().contains(
        dark ? QStringLiteral("#292929") : QStringLiteral("#F6F6F6"), Qt::CaseInsensitive));
    const auto request = *f.backend.request;
    const RecordingFailure failure{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
        {{"reason", "recording_first_sync"}}}, {}};
    f.backend.update(request.attempt, failure);
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(!waiting->isVisible() && notice->isVisible() && notice->text() == qtTrId("recording.capture_failed"));
    HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")) &&
                  notice->styleSheet().contains(dark ? QStringLiteral("rgba(111,30,38,245)")
                                                      : QStringLiteral("rgba(255,225,228,248)")));
    HDRSHOT_CHECK(f.begin->isEnabled());
    const auto retry_anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, retry_anchor);
    HDRSHOT_CHECK(waiting->palette().color(QPalette::WindowText) == neutral);
  }
}

void first_sync_failure_uses_the_general_capture_message() {
  const RecordingFailure failure{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
      {{"reason", "recording_first_sync"}}}, {}};
  HDRSHOT_CHECK(recording_failure_message(failure) == qtTrId("recording.capture_failed"));
}

void saved_writer_stall_is_distinct_from_a_source_interruption() {
  RecordingFailure issue{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
      {{"reason", "recording_media_stalled"}, {"recording_interruption_saved", "true"}}}, {}};
  const auto stalled = qtTrId("recording.audio.write_stalled_saved");
  HDRSHOT_CHECK(recording_failure_message(issue) == stalled.arg(qtTrId("recording.audio.label")));
  issue.error.safe_context["audio_source"] = "microphone";
  const auto mic = qtTrId("recording.audio.microphone");
  HDRSHOT_CHECK(recording_failure_message(issue) == stalled.arg(mic));
  issue.error.safe_context["reason"] = "recording_audio_continuity";
  HDRSHOT_CHECK(recording_failure_message(issue) == qtTrId("recording.audio.source_interrupted").arg(mic));
  issue.error.safe_context.erase("recording_interruption_saved");
  HDRSHOT_CHECK(recording_failure_message(issue) != stalled.arg(mic));
  issue = {{ErrorCode::path_not_writable, "test", Retryability::after_user_action,
            {{"recording_interruption_saved", "true"}}}, {}};
  HDRSHOT_CHECK(recording_failure_message(issue) == qtTrId("recording.interrupted_saved"));
  issue.error.safe_context["recording_interruption_saved"] = "false";
  HDRSHOT_CHECK(recording_failure_message(issue) == qtTrId("recording.write_failed"));
  issue.error.safe_context.clear();
  HDRSHOT_CHECK(recording_failure_message(issue) == qtTrId("recording.write_failed"));

  // Exercise the callback which marks a verified prefix, not just the label.
  Fixture f;
  f.select();
  f.begin->click();
  const auto request = *f.backend.request;
  const auto now = RecordingClock::now();
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
  const RecordingInterruption disk{{}, issue.error};
  f.backend.update(request.attempt, RecordingInterrupted{disk, now + std::chrono::seconds(1)});
  f.backend.update(request.attempt, RecordingReceipt{request.resolved, std::chrono::seconds(1),
      f.temp.filePath("saved-prefix.mp4").toStdString(), disk});
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.failures.size() == 1 && !f.overlay.busy());
  HDRSHOT_CHECK(f.failures.front().error.code == ErrorCode::path_not_writable &&
                recording_failure_message(f.failures.front()) == qtTrId("recording.interrupted_saved"));
}

void startup_and_shutdown_use_the_same_protection_generation() {
  for (const bool result_first : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.backend.confirm_stops = false;
    f.select();
    auto* list = open_range_menu(f);
    const auto toolbar_id = f.toolbar->internalWinId();
    HDRSHOT_CHECK(toolbar_id && *f.activation.outside_click);
    const auto active_before_toggle = f.activation.last;
    f.system->click();
    f.microphone->click();
    HDRSHOT_CHECK(visible_menu(f.toolbar) == list && f.activation.last == active_before_toggle);
    f.backend.on_start = [&] {
      HDRSHOT_CHECK(f.windows.prepared_attempt == f.backend.request->attempt);
      HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click);
      HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::toolbar) == f.toolbar && f.toolbar->isVisible());
      HDRSHOT_CHECK(f.toolbar->internalWinId() == toolbar_id);
      HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::grip) == f.grip->window() && !f.grip->isVisible());
      for (auto& window : f.windows.widgets)
        HDRSHOT_CHECK(!window || window->isWindow());
      HDRSHOT_CHECK(!f.hud->isVisible() && !f.stop->isVisible() && !f.pause->isVisible());
    };
    f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {})();
    QApplication::processEvents();
    const auto request = *f.backend.request;
    const auto generation = f.windows.generation;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
    f.backend.update(request.attempt, RecordingProtectionReady{generation + 1});
    HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
    HDRSHOT_CHECK(!f.windows.get(RecordingWindowRole::border)->isVisible());
    f.backend.update(request.attempt, RecordingProtectionReady{generation});
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::border)->isVisible());
    HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
    const auto native = f.hud->winId();
    const auto grip_id = f.grip->window()->internalWinId();
    const auto audio_id = f.audio_window->internalWinId();
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::audio) == f.audio_window && f.audio_window->isVisible());
    f.backend.publish(0, RecordingSourcePhase::active, .5f, {}, request.attempt, now);
    HDRSHOT_CHECK(f.audio_window->internalWinId() == audio_id);
    HDRSHOT_CHECK(f.hud->winId() == native);
    f.stop->click();
    HDRSHOT_CHECK(f.backend.stopped->protection_generations == std::vector{generation});
    HDRSHOT_CHECK(!f.hud->isVisible() && !f.stop->isVisible() && !f.pause->isVisible());
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::timer) == f.hud);
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::grip) == f.grip->window() && !f.grip->isVisible() &&
                  grip_id && grip_id == f.grip->window()->internalWinId());
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::audio) == f.audio_window && !f.audio_window->isVisible());
    f.backend.update(request.attempt, RecordingProtectionDrained{generation + 1});
    HDRSHOT_CHECK(f.windows.drains == 0 && f.overlay.busy());
    if (result_first) f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{generation});
    HDRSHOT_CHECK(f.windows.drains == 1 && !f.windows.get(RecordingWindowRole::grip) &&
                  !f.windows.get(RecordingWindowRole::timer) &&
                  !f.windows.get(RecordingWindowRole::audio) && f.overlay.busy());
    f.backend.update(request.attempt, RecordingReleased{});
    if (!result_first) {
      HDRSHOT_CHECK(f.overlay.busy() && !f.overlay.selecting());
      f.backend.update(request.attempt, RecordingCancelled{});
    }
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible());
  }
}

void recording_actions_follow_the_requested_hud_frame_across_attempts() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  QWidget settings;
  settings.show();
  f.overlay.set_settings_active(true);
  qApp->processEvents();
  f.overlay.set_settings_active(false);
  // The auxiliary settings window can still be visible, but it does not own overlay input.
  HDRSHOT_CHECK(settings.isVisible());
  auto* stop = f.stop->window();
  auto* pause = f.pause->window();
  const auto check_placement = [&] {
    const auto frame = f.activation.hud_frame;
    const auto grip_frame = f.activation.action_frames.at(f.grip->window());
    const auto stop_frame = f.activation.action_frames.at(stop);
    const auto pause_frame = f.activation.action_frames.at(pause);
    const auto audio_frame = f.activation.action_frames.at(f.audio_window);
    HDRSHOT_CHECK(frame.contains(stop_frame) && frame.contains(pause_frame) && frame.contains(audio_frame));
    HDRSHOT_CHECK(audio_frame.size() == QSize(81, 38) && audio_frame.left() > stop_frame.right() &&
                  audio_frame.right() < pause_frame.left() && audio_frame.top() == stop_frame.top());
    HDRSHOT_CHECK(stop_frame.size() == f.stop->size() && pause_frame.size() == f.pause->size());
    HDRSHOT_CHECK(frame.contains(grip_frame) && grip_frame.size() == QSize(38, 38) &&
                  grip_frame.top() == stop_frame.top() && stop_frame.left() - grip_frame.left() == 49);
    HDRSHOT_CHECK(grip_frame.left() - frame.left() == frame.right() - pause_frame.right());
    HDRSHOT_CHECK(stop_frame.top() == pause_frame.top() && stop_frame.right() < pause_frame.left());
    return pause_frame.left() - stop_frame.left();
  };
  QRect previous;
  int previous_actions_gap = 0;
  for (const bool dual_source : {false, true}) {
    const auto anchor = dual_source ? QPoint(520, 310) : QPoint(25, 35);
    const auto end = anchor + QPoint(160, 125);
    mouse(f.surface, QEvent::MouseButtonPress, anchor, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    if (dual_source) {
      f.system->click();
      f.microphone->click();
      f.activation.retain_qt_hud_origin = true;
    }
    f.begin->click();
    const auto request = *f.backend.request;
    HDRSHOT_CHECK(request.resolved.audio == (RecordingAudioSelection{dual_source, dual_source}));
    const auto placements_before_visibility = f.activation.action_placements;
    // The underlying panel can be recreated independently of the Qt action rectangle.
    f.activation.displace_prepared_action = true;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now, now});
    f.activation.displace_prepared_action = false;
    qApp->processEvents();
    HDRSHOT_CHECK(stop->isVisible() && pause->isVisible() && settings.isVisible());
    HDRSHOT_CHECK(f.activation.action_placements >= placements_before_visibility + 4);
    const auto gap = check_placement();
    if (dual_source) {
      HDRSHOT_CHECK(f.hud->geometry().topLeft() == previous.topLeft());
      HDRSHOT_CHECK(!previous.intersects(f.activation.hud_frame) && gap == previous_actions_gap);
      const auto placements = f.activation.action_placements;
      f.backend.publish(0, RecordingSourcePhase::active, .4f, {}, request.attempt, now);
      f.backend.publish(1, RecordingSourcePhase::active, .8f, {}, request.attempt, now);
      HDRSHOT_CHECK(f.activation.action_placements == placements);
      const auto requested = f.activation.hud_frame;
      drag_by(f.grip, {0, -18});
      HDRSHOT_CHECK(f.hud->geometry().topLeft() == previous.topLeft() &&
                    f.activation.hud_frame == requested.translated(0, -18) && check_placement() == gap);
    }
    previous = f.activation.hud_frame;
    previous_actions_gap = gap;
    f.stop->click();
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting());
  }
}

void recording_controls_remain_available_without_a_protection_generation() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  f.windows.allow_protection = false;
  f.select();
  f.begin->click();
  const auto request = *f.backend.request;
  HDRSHOT_CHECK(f.windows.prepares == 1 && !f.backend.stopped);
  const auto now = RecordingClock::now();
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
  f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
  f.overlay.border_lost(now);
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.recording() && !f.backend.stopped && f.windows.prepares == 1);
  HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
  HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!f.stop->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!f.pause->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
  const auto before = f.hud->pos();
  drag_by(f.grip, {0, 17});
  HDRSHOT_CHECK(f.hud->pos() == before + QPoint(0, 17) && f.windows.prepares == 1);

  f.pause->click();
  const auto pause = f.backend.pause_commands.back();
  HDRSHOT_CHECK(pause.paused);
  f.backend.update(request.attempt, RecordingPauseApplied{pause.sequence, true, pause.at, {}});
  f.pause->click();
  const auto resume = f.backend.pause_commands.back();
  HDRSHOT_CHECK(!resume.paused && resume.sequence != pause.sequence);
  f.backend.update(request.attempt, RecordingPauseApplied{resume.sequence, false, resume.at, {}});
  HDRSHOT_CHECK(f.pause->isEnabled() && f.stop->isVisible() && !f.backend.stopped);

  f.stop->click();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::user &&
                f.backend.stopped->protection_generations.empty());
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.overlay.selecting() && f.windows.drains == 0 && f.windows.prepares == 1);
}

}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  QtUiLanguageRuntime language;
  const auto locale = app.arguments().contains("--zh") ? UiLanguage::simplified_chinese : UiLanguage::english;
  if (!language.initialize(app, locale, [locale] { return locale; })) return 1;
  if (app.arguments().contains("--dark") || app.arguments().contains("--light")) {
    auto palette = app.palette();
    palette.setColor(QPalette::Window, app.arguments().contains("--dark") ? Qt::black : Qt::white);
    app.setPalette(palette);
  }
  if (app.arguments().contains("--cast-timing"))
    return hdrshot::test::run({{"1.5 and 5 seconds with real Qt timers", cast_popup_uses_real_monotonic_deadlines}});
  if (app.arguments().contains("--controls-only"))
    return hdrshot::test::run({
        {"cast approvals and popup", sharing_transitions_preserve_the_view_and_approval_scope},
        {"cast microphone failure and retry", cast_microphone_retry_is_distinct_from_transport_audio_failure},
        {"cast protection and stale callbacks", cast_window_loss_seals_media_and_rejects_stale_tickets},
        {"cast control retries", cast_controls_retry_exclusion_without_stopping_the_share},
        {"cast stop and source remain mandatory", best_effort_cast_still_requires_a_stop_control_and_valid_source},
        {"cast startup, encoding and network failures", cast_reports_failures_by_phase},
        {"audio keyboard and accessibility", audio_buttons_reject_stale_starts_and_support_keyboard_and_accessibility},
        {"permission and cancellation", permissions_during_selection_do_not_block_video_or_reopen_old_inputs},
        {"separate targets", mode_queries_and_failures_stay_independent},
        {"shared HDR reference white", shared_hdr_reference_white_reprobes_both_actions},
        {"source fault and retry", source_faults_latch_until_explicit_retry_and_do_not_move_the_hud},
        {"audio clicks and pause", hud_only_actions_are_interactive_and_pause_freezes_media_display},
        {"recording grip, bounds and cancellation", dragging_the_hud_moves_only_this_attempts_controls},
        {"interrupted recordings", saved_writer_stall_is_distinct_from_a_source_interruption}});
  if (app.arguments().contains("--trigger-display"))
    return hdrshot::test::run({
        {"first press chooses the recording display for seam drags and window clicks", first_press_picks_the_display_for_drag_or_window_click},
        {"cancelled or empty first selections allow another display", abandoned_first_press_allows_a_different_display}});
#ifdef Q_OS_WIN
  if (app.arguments().contains("--windows-hover-hit-test"))
    return hdrshot::test::run({{"Windows recording hover retains mouse input", windows_hover_hit_test}});
#endif
  return hdrshot::test::run({{"live sink and failed start recovery", share_has_a_single_live_sink_and_no_file},
                            {"cast approvals, list geometry, time and user stop", sharing_transitions_preserve_the_view_and_approval_scope},
                            {"cast microphone failure and retry", cast_microphone_retry_is_distinct_from_transport_audio_failure},
                            {"cast protection and stale callbacks", cast_window_loss_seals_media_and_rejects_stale_tickets},
                            {"cast control retries", cast_controls_retry_exclusion_without_stopping_the_share},
                            {"cast stop and source remain mandatory", best_effort_cast_still_requires_a_stop_control_and_valid_source},
                            {"cast startup, encoding and network failures", cast_reports_failures_by_phase},
                            {"closing cast toolbar revokes media", closing_share_toolbar_revokes_the_media_source},
                            {"cast clock and embedded invitation", audience_clock_and_invitation_contract},
                            {"default recording open keeps short manual drags", original_recording_open_keeps_manual_click_and_short_drag},
                            {"recording catalog preview and frontmost window click", catalog_hover_previews_then_click_commits_the_front_window_once},
                            {"recording candidate drag threshold latches", crossing_the_candidate_threshold_keeps_manual_drag_after_moving_back},
                            {"empty, failed and blocked recording catalogs preserve manual input", empty_failed_and_blocked_catalogs_keep_short_manual_drags},
                            {"late recording catalog completion and reopened overlay", late_catalog_cannot_steal_a_manual_press_and_old_open_cannot_replace_new},
                            {"settings cancel and refresh the recording catalog", settings_pause_cancels_pending_catalog_and_refreshes_once_on_return},
                            {"display topology invalidates the recording catalog and pressed input", display_topology_invalidates_installed_catalog_and_discards_pressed_gesture},
                            {"window catalog ignores mixed Qt and Quartz topology", catalog_rejects_a_mixed_qt_and_quartz_topology},
                            {"recording window catalog retries a retiring worker once", reopened_catalog_retries_a_retiring_worker_once},
                            {"selection escape and close", selecting_cancel_and_escape_cover_focused_widgets},
                            {"popup consumes first escape", popup_escape_is_consumed_before_selection_escape},
                            {"shared popup commits mouse and keyboard once", popup_commits_the_shared_list_selection_once},
                            {"explicit recording mode confirmation and failed-save retry", only_confirmed_modes_persist_and_same_row_retries_without_probing},
                            {"SDR gamut summary and start request", sdr_gamut_summary_matches_the_frozen_request},
                            {"disabled HDR has a distinct marker and muted text", disabled_hdr_is_visible_in_both_toolbar_themes},
                            {"SDR target blocks HDR and preserves active preference", known_sdr_blocks_hdr_and_only_explicit_sdr_overrides_hdr},
                            {"startup cancellation restores selection", startup_escape_and_close_return_same_selection_after_cancel},
                            {"recording escape does not stop", recording_escape_does_not_stop_and_close_is_hidden},
                            {"recording overlay locks the physical ROI and toolbar through stop",
                             record_through_toolbar},
                            {"toolbar paints both themes and expands with elapsed time", running_time_expands_and_toolbar_background_is_painted},
                            {"recording border and eight edge cursors", selection_border_and_edge_cursors},
                            {"native-window handoff and recording overlay roles", native_handoff_keeps_old_identity_and_paints_only_the_new_border},
                            {"action panels follow the requested HUD and reconcile at show across attempts",
                             recording_actions_follow_the_requested_hud_frame_across_attempts},
                            {"recording border borrows only missing screen-edge pixels", recording_border_borrows_only_missing_pixels_at_the_screen_edges},
                            {"default window adapter keeps a visible full-screen border", no_exclusion_support_keeps_the_legacy_border_visible},
                            {"quit forwards confirmation boundary and waits for release", quit_preserves_confirmation_cutoff_and_waits_for_release},
                            {"recording blocks screenshots through result and release", recording_blocks_screenshots_until_result_and_release},
                            {"re-recording suspends save feedback", recording_hides_previous_save_until_cancel_failure_or_release},
                            {"deferred hotkeys and menu retain their original intent", deferred_recording_input_keeps_its_original_intent},
                            {"native callback after release ignores a press during Saving", hotkey_callback_after_release_keeps_saving_press_ignored},
                            {"native stop preserves the attempt timeline across sleep", native_stop_uses_attempt_anchor_across_sleep},
                            {"native hotkey does not cross a settings transition", native_hotkey_does_not_cross_a_settings_transition},
                            {"current EDR and unknown display range", current_edr_classification_and_unknown_target_allow_hdr},
                            {"hotkeys preserve target, display range and mode", late_hotkeys_cannot_start_a_different_display_or_mode},
                            {"display range changes invalidate old menus and queries", display_changes_retire_menus_and_ignore_out_of_order_probes},
                            {"native target checks before confirmation, start and retry", native_range_is_checked_at_selection_confirmation_start_and_retry},
                            {"deferred stop stays with its original attempt", deferred_stop_cannot_stop_a_different_attempt},
                            {"screenshots block recording through export publication", screenshot_blocks_recording_while_selecting_and_through_export_publication},
                            {"settings updates supersede stale capability queries", settings_refresh_discards_stale_capability_and_preserves_running_request},
                            {"explicit settings own input and preserve ROI", settings_owns_selection_while_opened_and_returns_updated_roi},
                            {"native display change detected without new Qt geometry", native_display_change_is_seen_with_identical_qt_geometry},
                            {"display origin keeps recording; changed resolution stops", display_origin_is_live_but_resolution_stops_recording},
                            {"saving hint waits for the current cutoff", saving_hint_waits_for_the_current_cutoff},
                            {"elapsed comes from the media timeline", elapsed_uses_the_media_timeline_anchor},
                            {"startup timeout returns to the same selection with a reason", startup_timeout_is_distinct_and_returns_to_retry},
                            {"late first frame does not overtake the startup deadline", late_first_frame_cannot_beat_the_gui_timer},
                            {"start-time fallback displays actual chroma", start_time_chroma_fallback_displays_the_delivered_format},
                            {"audio checks keep the panel and menu still", audio_rechecks_keep_the_toolbar_and_menu_still},
                            {"chroma fallback stays with its video selection", chroma_fallback_is_reused_only_for_the_same_video_selection},
                            {"audio buttons, keyboard, accessibility and stale shortcut", audio_buttons_reject_stale_starts_and_support_keyboard_and_accessibility},
                            {"resize keeps live preview audio", edge_resize_preserves_preview_audio_only},
                            {"audio retained only for the same selection retry", audio_survives_start_failure_and_resets_on_new_open},
                            {"embedded menu geometry, anchor and input region", embedded_menus_keep_body_anchor_and_fit_both_rows_on_first_show},
                            {"menu padding and Tab/Backtab before Space on Start", menu_padding_keeps_selection_and_tab_leaves_before_starting},
                            {"starting from upward menu keeps waiting and HUD anchors", start_from_an_upward_menu_uses_the_same_anchor_as_a_closed_toolbar},
                            {"deactivation defers dismissal and preserves a newer menu", deactivation_defers_dismissal_and_does_not_close_a_reopened_menu},
                            {"switching, outside clicks and monitor teardown", switching_and_outside_clicks_dismiss_once_and_release_the_monitor},
                            {"preview permission and stale input events", permissions_during_selection_do_not_block_video_or_reopen_old_inputs},
                            {"preview interruption, quit and scope retirement", preview_interrupt_and_quit_wait_for_exact_scope_retirement},
                            {"independent recording and sharing queries", mode_queries_and_failures_stay_independent},
                            {"shared HDR reference white", shared_hdr_reference_white_reprobes_both_actions},
                            {"legacy silent entry and unoffered sources", unoffered_sources_and_legacy_pause_leave_the_silent_entry_usable},
                            {"HUD input, audio levels and confirmed pause", hud_only_actions_are_interactive_and_pause_freezes_media_display},
                            {"recording grip moves only the current controls", dragging_the_hud_moves_only_this_attempts_controls},
                            {"HUD source faults, retry and stable geometry", source_faults_latch_until_explicit_retry_and_do_not_move_the_hud},
                            {"HUD action hints, resume wait and timeout", action_feedback_stays_in_the_existing_hud_through_resume_and_timeout},
                            {"first synchronization failure is a capture failure", first_sync_failure_uses_the_general_capture_message},
                            {"saved writer stall names the write timeout", saved_writer_stall_is_distinct_from_a_source_interruption},
                            {"failed starts are red and retry waits are neutral", failed_start_uses_error_color_and_retry_returns_to_neutral_waiting},
                            {"protected HUD keeps its hosts through drain", startup_and_shutdown_use_the_same_protection_generation},
                            {"recording controls survive missing exclusion", recording_controls_remain_available_without_a_protection_generation}});
}

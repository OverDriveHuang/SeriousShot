#include "platform/windows/windows_pinned_gestures.hpp"
#include "platform/cpu/cpu_analysis_port.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/pinned_screenshot_window.hpp"
#include "test_support.hpp"
#include <QApplication>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QThread>
#include <QToolButton>
#include <QWheelEvent>
#include <cmath>
#include <iostream>
#include <limits>

namespace hdrshot {
namespace {
analysis::Input image() {
  auto pixels = make_cpu_analysis_source({300, 200}, analysis::FloatImage(300*200, {.2f,.3f,.4f,1.f}));
  HDRSHOT_CHECK(pixels.has_value());
  return {pixels.value(), 1, false};
}

template<class Predicate> void until(Predicate done) {
  QElapsedTimer wait;
  wait.start();
  while (!done() && wait.elapsed() < 2000) {
    QApplication::processEvents();
    QThread::msleep(2);
  }
  HDRSHOT_CHECK(done());
}

struct Pin {
  PinnedScreenshotWindow window{image(), {}};
  AnalyzerSourceView *source = window.source_view();
  QWidget *surface = source->presentation_surface();
  WindowsPinnedGestures gestures{window, {}};
  Pin() {
    window.setAttribute(Qt::WA_ShowWithoutActivating);
    window.setGeometry(-2600, -2600, 500, 500);
    window.show();
    QApplication::processEvents();
    source->set_transform({false, 1., {}});
    HDRSHOT_CHECK(source->size() == QSize(500, 500));
  }
};

POINT physical(QWidget *widget, QPointF local) {
  const auto pixels = (local * widget->devicePixelRatioF()).toPoint();
  POINT at{pixels.x(), pixels.y()};
  HDRSHOT_CHECK(ClientToScreen(reinterpret_cast<HWND>(widget->winId()), &at));
  return at;
}
} // namespace

// Exercise the actual Qt/Win32 binding without injecting system input. Only
// the digitizer hit and the explicitly simulated transform sequences are fake.
struct WindowsPinnedGestureTestAccess {
  using View = WindowsPinnedGestures::Viewport;

  static View &start(Pin &pin, QWidget *target, QPointF local = {200, 200}) {
    auto &g = pin.gestures;
    auto hwnd = reinterpret_cast<HWND>(target->winId());
    const auto screen = physical(pin.source, local);
    QPointF anchor;
    auto *item = g.hit(hwnd, PT_TOUCHPAD, screen, anchor);
    HDRSHOT_CHECK(item && item->registered && item->view);
    HDRSHOT_CHECK(QLineF(local, anchor).length() < 1.);
    g.contact(*item, anchor);
    HDRSHOT_CHECK(g.active_ == item && g.timer_.isActive());
    return *item;
  }

  static void native_viewports() {
    Pin pin, other;
    std::cout << "Native source DPR=" << pin.source->devicePixelRatioF() << '\n';
    auto &g = pin.gestures;
    const auto hwnd = reinterpret_cast<HWND>(pin.window.winId());
    const auto screen = physical(pin.source, {200, 200});
    QPointF anchor;
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
    for (auto type : {PT_MOUSE, PT_TOUCH, PT_PEN, PT_POINTER})
      HDRSHOT_CHECK(!g.hit(hwnd, type, screen, anchor));
    HDRSHOT_CHECK(!g.hit(reinterpret_cast<HWND>(other.window.winId()), PT_TOUCHPAD, screen, anchor));
    auto *button = pin.window.findChild<QToolButton *>("pinTopmost");
    HDRSHOT_CHECK(button && button->isVisible());
    const auto control = physical(button, button->rect().center());
    HDRSHOT_CHECK(!g.hit(hwnd, PT_TOUCHPAD, control, anchor));
    HDRSHOT_CHECK(!g.hit(hwnd, PT_TOUCHPAD, physical(pin.source, {-10, -10}), anchor));
    SendMessageW(hwnd, DM_POINTERHITTEST, 0, 0);
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());

    // Drive real system callbacks, including the automatic return to the
    // identity matrix, twice per HWND. No timer should survive completion.
    for (auto *widget : std::array<QWidget *, 3>{&pin.window, pin.source, pin.surface}) {
      for (int i = 1; i <= 2; ++i) {
        const auto before = pin.source->transform().pan;
        auto &item = start(pin, widget);
        const auto dpr = pin.source->devicePixelRatioF();
        const float x = float(-12 * i * dpr), y = float(8 * i * dpr);
        HDRSHOT_CHECK(SUCCEEDED(item.view->ZoomToRect(x, y, x + item.bounds.right,
                                                       y + item.bounds.bottom, FALSE)));
        until([&] { return !g.active_ && !g.timer_.isActive(); });
        HDRSHOT_CHECK(pin.source->transform().pan == before + QPointF(12 * i, -8 * i));
        HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
        HDRSHOT_CHECK(other.source->transform().pan.isNull());
      }
    }
    auto &item = start(pin, pin.surface);
    HDRSHOT_CHECK(SUCCEEDED(item.view->ZoomToRect(0, 0, item.bounds.right / 2.f,
                                                 item.bounds.bottom / 2.f, FALSE)));
    until([&] { return !g.active_ && !g.timer_.isActive(); });
    HDRSHOT_CHECK_NEAR(pin.source->effective_scale(), 2., 1e-5);
    HDRSHOT_CHECK(other.source->effective_scale() == 1.);
  }

  static void native_pointer_messages() {
    Pin pin, other;
    auto &g = pin.gestures;
    const auto hwnd = reinterpret_cast<HWND>(pin.surface->winId());
    const auto send = [&](HWND target, WORD id) {
      SendMessageW(target, DM_POINTERHITTEST, MAKEWPARAM(id, 0x77), MAKELPARAM(0, 0));
    };
    POINT position = physical(pin.source, {180, 220});
    int queries{}, claims{};
    UINT32 queried{}, claimed{};
    IDirectManipulationViewport *destination{};
    POINTER_INPUT_TYPE kind = PT_TOUCHPAD;
    HRESULT result = E_FAIL;
    g.locate_pointer_ = [&](UINT32 id, POINTER_INPUT_TYPE &type, POINT &at) {
      ++queries;
      queried = id;
      at = position;
      type = kind;
      return id != 0;
    };
    g.set_contact_ = [&](IDirectManipulationViewport &view, UINT32 id) {
      ++claims;
      claimed = id;
      destination = &view;
      return result;
    };
    send(reinterpret_cast<HWND>(other.surface->winId()), 0);
    HDRSHOT_CHECK(!queries && !claims && !g.active_);
    send(hwnd, 0);
    HDRSHOT_CHECK(queries == 1 && !claims);
    for (auto type : {PT_TOUCH, PT_PEN, PT_MOUSE, PT_POINTER}) {
      kind = type;
      send(hwnd, 11);
      HDRSHOT_CHECK(queried == 11 && !claims && !g.active_ && !g.timer_.isActive());
    }
    kind = PT_TOUCHPAD;
    send(hwnd, 42);
    HDRSHOT_CHECK(claims == 1 && claimed == 42 && !g.active_ && !g.timer_.isActive());
    result = S_OK;
    send(hwnd, 0x1234);
    HDRSHOT_CHECK(g.active_ && g.active_->hwnd == hwnd && g.timer_.isActive());
    HDRSHOT_CHECK(queries == 7 && claims == 2 && queried == 0x1234 && claimed == queried);
    HDRSHOT_CHECK(destination == g.active_->view.Get());
    HDRSHOT_CHECK(QLineF(g.anchor_, {180, 220}).length() < 1.);
    g.sample(destination, 1., QPointF(-20, 8) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(-20, 8));
    HDRSHOT_CHECK(other.source->transform().pan.isNull());
  }

  static void pinch() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, pin.surface, {440, 260}).view.Get();
    const auto anchor = g.anchor_;
    const auto pixel = pin.source->source_at(anchor);
    for (int i = 1; i <= 8; ++i) {
      const double s = std::pow(1.004, i);
      const auto offset = (anchor + QPointF(20, -10)) * ((1. - s) * g.dpr_);
      g.sample(view, s, offset);
      if (i == 7) g.sample(view, s, offset); // Coalesced duplicate before the pinch threshold.
      if (i < 8) {
        HDRSHOT_CHECK(pin.source->transform().pan.isNull());
        HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
      }
    }
    HDRSHOT_CHECK_NEAR(pin.source->effective_scale(), 1.004, 1e-7);
    g.sample(view, g.scale_ * .98, {120, 90});
    HDRSHOT_CHECK_NEAR(pin.source->effective_scale(), 1.004 * .98, 1e-7);
    g.sample(view, g.scale_, {180, 30});
    HDRSHOT_CHECK(QLineF(pixel, pin.source->source_at(anchor)).length() < 1e-6);
    const auto before = pin.source->transform();
    g.status(view, DIRECTMANIPULATION_INERTIA);
    g.sample(view, 2., {250, 250});
    HDRSHOT_CHECK(pin.source->effective_scale() == before.scale);
    HDRSHOT_CHECK(pin.source->transform().pan == before.pan);
  }

  static void pan_and_coast() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, pin.source).view.Get();
    g.dpr_ = 1.5;
    for (int i = 1; i <= 30; ++i) g.sample(view, 1., {i * .5, i * -.25});
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(10, -5));
    // An anchored change in scale during a pan must not add pivot motion.
    const auto moved = g.translation_ * 1.2 - g.anchor_ * (.2 * g.dpr_);
    g.sample(view, 1.2, moved + QPointF(3, 6));
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(12, -1));
    HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
    g.status(view, DIRECTMANIPULATION_INERTIA);
    g.sample(view, 1.2, g.translation_ + QPointF(9, 3));
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(18, 1));
    g.status(view, DIRECTMANIPULATION_RUNNING);
    g.sample(view, 1.2, g.translation_ + QPointF(-7, 0) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(11, 1));
    g.status(view, DIRECTMANIPULATION_READY);
    g.status(view, DIRECTMANIPULATION_RUNNING);
    g.sample(view, 1., {});
    g.status(view, DIRECTMANIPULATION_READY);
    g.status(view, DIRECTMANIPULATION_READY);
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(11, 1));
  }

  static void offset_pivot() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, &pin.window, {440, 270}).view.Get();
    const auto cursor_pixel = pin.source->source_at(g.anchor_);
    const auto pivot = QPointF(40, 20) * g.dpr_;
    for (int i = 1; i <= 8; ++i) {
      const auto scale = std::pow(1.004, i);
      g.sample(view, scale, pivot * (1. - scale), pivot);
      if (i < 8) HDRSHOT_CHECK(pin.source->transform().pan.isNull());
    }
    HDRSHOT_CHECK_NEAR(pin.source->effective_scale(), 1.004, 1e-7);
    HDRSHOT_CHECK(QLineF(cursor_pixel, pin.source->source_at(g.anchor_)).length() < 1e-6);
  }

  static void coalesced_motion() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, pin.surface).view.Get();
    // A half-pixel residual must not flip back and forth when the same
    // transform is delivered more than once.
    const auto at = QPointF(.5, -.5) * g.dpr_;
    g.sample(view, 1., at);
    const auto before = pin.source->transform().pan;
    g.sample(view, 1., at);
    HDRSHOT_CHECK(pin.source->transform().pan == before);
  }

  static void pan_with_scale_noise() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, pin.surface).view.Get();
    // The first coalesced sample already contains a small distance change.
    for (int i = 1; i <= 12; ++i) {
      const auto s = std::pow(1.003, i);
      g.sample(view, s, g.translation_ * 1.003 +
          (QPointF(6, -4) - g.anchor_ * .003) * g.dpr_);
    }
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(72, -48));
    HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
  }

  static void slow_pan_with_scale_noise() {
    Pin pin;
    auto &g = pin.gestures;
    auto *view = start(pin, pin.surface).view.Get();
    for (int i = 1; i <= 20; ++i) {
      const auto scale = i % 2 ? 1.001 : 1.;
      const auto factor = scale / g.scale_;
      g.sample(view, scale, g.translation_ * factor +
          (QPointF(.4, 0.) - g.anchor_ * (factor - 1.)) * g.dpr_);
    }
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(8, 0));
    HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
  }

  static void hide_during_begin() {
    Pin pin;
    auto &g = pin.gestures;
    struct Interruption final : QObject {
      Pin *pin{};
      int begins{}, stale_scrolls{};
      bool eventFilter(QObject *target, QEvent *event) override {
        if (target != pin->source) return false;
        if (event->type() == QEvent::NativeGesture &&
            static_cast<QNativeGestureEvent *>(event)->gestureType() == Qt::BeginNativeGesture &&
            ++begins == 1) {
          pin->window.hide();
          return true;
        }
        if (event->type() == QEvent::Wheel && !pin->source->isVisible() &&
            static_cast<QWheelEvent *>(event)->phase() == Qt::ScrollBegin) ++stale_scrolls;
        return false;
      }
    } interrupt;
    interrupt.pin = &pin;
    qApp->installEventFilter(&interrupt);
    HDRSHOT_CHECK(g.views_.front().registered);
    g.contact(g.views_.front(), {200, 200});
    HDRSHOT_CHECK(interrupt.begins == 1 && !g.active_ && !g.timer_.isActive());
    HDRSHOT_CHECK(!interrupt.stale_scrolls);
    pin.window.show();
    until([&] { return g.manager_ && g.views_.front().registered; });
    auto *view = start(pin, pin.surface).view.Get();
    g.sample(view, 1., QPointF(-8, 6) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(-8, 6));
  }

  static void rebound(bool reduced, bool large) {
    Pin pin;
    auto &g = pin.gestures;
    pin.window.reduced_motion = [reduced] { return reduced; };
    if (large) pin.source->set_transform({false, 1000. / 300., {}});
    const double limit = large ? 500. : 250.;
    auto *view = start(pin, pin.surface).view.Get();
    g.sample(view, 1., QPointF(180, 0) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(180, 0));
    g.sample(view, 1., QPointF(900, 0) * g.dpr_);
    const auto edge = pin.source->transform().pan.x();
    HDRSHOT_CHECK(edge > limit);
    g.status(view, DIRECTMANIPULATION_INERTIA);
    g.sample(view, 1., QPointF(1050, 20) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(reduced ? limit : edge, 20));
    until([&] { return pin.source->transform().pan == QPointF(limit, 20); });
    g.status(view, DIRECTMANIPULATION_RUNNING);
    g.sample(view, 1., QPointF(1040, 20) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(limit - 10., 20));
  }

  static void interruptions() {
    Pin pin;
    auto &g = pin.gestures;
    for (auto type : {QEvent::WindowDeactivate, QEvent::DevicePixelRatioChange, QEvent::Hide,
                      QEvent::MouseButtonPress, QEvent::TouchBegin, QEvent::Resize, QEvent::Close}) {
      auto old = start(pin, pin.surface).view;
      g.sample(old.Get(), 1., {12, 24});
      if (type == QEvent::MouseButtonPress) {
        const QPoint center(200, 200);
        for (bool press : {true, false}) {
          QMouseEvent mouse(press ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease,
              center, pin.surface->mapToGlobal(center), Qt::LeftButton,
              press ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
          QApplication::sendEvent(pin.surface, &mouse);
        }
      } else if (type == QEvent::TouchBegin) {
        QTouchEvent touch(QEvent::TouchBegin);
        g.eventFilter(pin.surface, &touch);
      } else if (type == QEvent::Hide) {
        pin.window.hide();
        pin.window.show();
      } else if (type == QEvent::Resize) {
        pin.window.resize(520, 520);
      } else if (type == QEvent::Close) {
        pin.window.close();
      } else {
        QEvent event(type);
        QApplication::sendEvent(&pin.window, &event);
      }
      QApplication::processEvents();
      HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
      const auto before = pin.source->transform();
      g.status(old.Get(), DIRECTMANIPULATION_RUNNING);
      g.sample(old.Get(), 2., {900, 900});
      HDRSHOT_CHECK(pin.source->transform().pan == before.pan);
      HDRSHOT_CHECK(pin.source->effective_scale() == before.scale);
    }
  }

  static void invalid_and_wheel() {
    Pin pin;
    auto &g = pin.gestures;
    auto old = start(pin, pin.surface).view;
    g.sample(old.Get(), std::numeric_limits<double>::quiet_NaN(), {45, 0});
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
    HDRSHOT_CHECK(pin.source->transform().pan.isNull());
    const QPointF center(250, 250);
    QWheelEvent wheel(center, pin.surface->mapToGlobal(center), {}, {0, 120}, Qt::NoButton,
                      Qt::NoModifier, Qt::NoScrollPhase, false);
    QApplication::sendEvent(pin.surface, &wheel);
    HDRSHOT_CHECK(pin.source->effective_scale() > 1.);
    QApplication::processEvents();
    auto *view = start(pin, pin.surface).view.Get();
    g.interaction(view, DIRECTMANIPULATION_INTERACTION_BEGIN);
    g.interaction(view, DIRECTMANIPULATION_INTERACTION_END);
    g.pump();
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
    auto resumed = start(pin, pin.surface).view;
    g.sample(resumed.Get(), 1., QPointF(8, 2) * g.dpr_);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(8, 2));
    g.status(resumed.Get(), DIRECTMANIPULATION_SUSPENDED);
    HDRSHOT_CHECK(!g.active_ && !g.timer_.isActive());
  }

  static void collapse_and_resume() {
    Pin pin;
    auto &g = pin.gestures;
    auto *button = pin.window.findChild<QToolButton *>("pinCollapse");
    HDRSHOT_CHECK(button);
    auto old = start(pin, pin.surface).view;
    g.sample(old.Get(), 1., QPointF(12, 8) * g.dpr_);
    button->click();
    QApplication::processEvents();
    HDRSHOT_CHECK(!pin.source->isVisible() && !g.active_ && !g.manager_ && !g.timer_.isActive());
    button->click();
    until([&] { return pin.source->isVisible() && g.manager_; });
    auto *view = start(pin, pin.source).view.Get();
    HDRSHOT_CHECK(view != old.Get());
    g.sample(old.Get(), 2., {100, 100});
    g.sample(view, 1., QPointF(-4, -3) * g.dpr_);
    HDRSHOT_CHECK(pin.source->effective_scale() == 1.);
    HDRSHOT_CHECK(pin.source->transform().pan == QPointF(8, 5));
  }
};
} // namespace hdrshot

int main(int argc, char **argv) {
  QApplication app(argc, argv);
  app.setQuitOnLastWindowClosed(false);
  using Test = hdrshot::WindowsPinnedGestureTestAccess;
  return hdrshot::test::run({
      {"Direct Manipulation callbacks on all image HWNDs and independent pins", Test::native_viewports},
      {"Pointer hit messages claim only an identified touchpad in this pin", Test::native_pointer_messages},
      {"Slow pinch keeps the anchor and excludes pan and inertia", Test::pinch},
      {"Content pivot and cursor can be far apart during a slow pinch", Test::offset_pivot},
      {"Fractional pan, pivot compensation, system inertia and takeover", Test::pan_and_coast},
      {"Duplicate physical samples do not reverse half-pixel residuals", Test::coalesced_motion},
      {"Panning survives small scale changes from the first sample", Test::pan_with_scale_noise},
      {"Slow subpixel pan survives alternating scale noise", Test::slow_pan_with_scale_noise},
      {"Hiding during native begin cannot leave an active timer", Test::hide_during_begin},
      {"Reduced motion immediately settles only the affected axis", [] { Test::rebound(true, false); }},
      {"Normal motion rebounds while the other axis coasts", [] { Test::rebound(false, true); }},
      {"Interrupted native callbacks cannot resume a stale gesture", Test::interruptions},
      {"Collapsed pins release gesture viewports and resume independently", Test::collapse_and_resume},
      {"Invalid gestures leave the ordinary wheel usable", Test::invalid_and_wheel},
  });
}

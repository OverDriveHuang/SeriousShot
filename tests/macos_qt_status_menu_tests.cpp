#include "platform/macos/macos_qt_status_menu.hpp"
#include "test_support.hpp"

#include <QApplication>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QTest>
#include <QWindow>

namespace {

void status_menu_keeps_its_window_while_losing_focus() {
  hdrshot::MacStatusMenu menu;
  auto* action = menu.addAction(QStringLiteral("Settings"));
  int hides = 0;
  int commands = 0;
  QObject::connect(&menu, &QMenu::aboutToHide, &menu, [&] { ++hides; });
  QObject::connect(action, &QAction::triggered, &menu, [&] { ++commands; });
  menu.popup(QPoint(100, 100));
  QPointer<QWindow> window = menu.windowHandle();
  HDRSHOT_CHECK(window && window->handle() && QApplication::activePopupWidget() == &menu);
  auto* handle = window->handle();
  const auto id = menu.internalWinId();
  struct SurfaceWatch final : QObject {
    bool destroyed_surface{};
    bool eventFilter(QObject*, QEvent* event) override {
      if (event->type() == QEvent::PlatformSurface &&
          static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType() ==
              QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed)
        destroyed_surface = true;
      return false;
    }
  } watch;
  window->installEventFilter(&watch);
  for (int i = 1; i <= 3; ++i) {
    // Cocoa closes the active popup synchronously inside its resign-key callback.
    HDRSHOT_CHECK(QApplication::activePopupWidget() == &menu);
    window->close();
    HDRSHOT_CHECK(!menu.isVisible() && !QApplication::activePopupWidget());
    HDRSHOT_CHECK(!watch.destroyed_surface && window && window->handle() == handle &&
                  menu.internalWinId() == id);
    HDRSHOT_CHECK(hides == i && commands == 0);
    menu.popup(QPoint(100, 100));
    QApplication::processEvents();
    HDRSHOT_CHECK(menu.isVisible() && window && window->handle() == handle);
  }
  QTest::keyClick(&menu, Qt::Key_Escape);
  QApplication::processEvents();
  HDRSHOT_CHECK(hides == 4 && commands == 0 && !menu.isVisible());
  menu.popup(QPoint(100, 100));
  QTest::mouseClick(menu.windowHandle(), Qt::LeftButton, Qt::NoModifier,
                    menu.actionGeometry(action).center());
  QApplication::processEvents();
  HDRSHOT_CHECK(hides == 5 && commands == 1 && !menu.isVisible());
}

void status_menu_uses_each_local_press_and_release() {
  hdrshot::MacStatusMenu menu;
  auto* capture = menu.addAction(QStringLiteral("Capture"));
  auto* settings = menu.addAction(QStringLiteral("Settings"));
  int captures = 0;
  int settings_opens = 0;
  QObject::connect(capture, &QAction::triggered, &menu, [&] { ++captures; });
  QObject::connect(settings, &QAction::triggered, &menu, [&] { ++settings_opens; });

  QWidget desktop;
  desktop.resize(700, 500);
  desktop.show();
  QApplication::processEvents();
  const auto open_menu = [&] {
    menu.popup(QPoint(100, 100));
    QApplication::processEvents();
    HDRSHOT_CHECK(menu.isVisible());
  };
  open_menu();
  const QPoint last_qt_position = menu.mapToGlobal(menu.actionGeometry(settings).center());
  menu.hide();

  // The status item moves the real pointer outside Qt. When the popup opens,
  // the last position that Qt received can still be this same Settings row.
  const auto reopen_and_click_settings = [&](Qt::MouseButton button) {
    QTest::mouseMove(desktop.windowHandle(), desktop.mapFromGlobal(last_qt_position));
    open_menu();
    const auto row = menu.actionGeometry(settings).center();
    HDRSHOT_CHECK(menu.mapToGlobal(row) == last_qt_position);
    const auto old_count = settings_opens;
    QTest::mousePress(menu.windowHandle(), button, Qt::NoModifier, row);
    HDRSHOT_CHECK(menu.isVisible() && settings_opens == old_count);
    QTest::mouseRelease(menu.windowHandle(), button, Qt::NoModifier, row);
    QApplication::processEvents();
    HDRSHOT_CHECK(!menu.isVisible() && settings_opens == old_count + 1);
  };
  for (int click = 0; click < 3; ++click) reopen_and_click_settings(Qt::LeftButton);
  reopen_and_click_settings(Qt::RightButton);

  open_menu();
  const auto row = menu.actionGeometry(settings).center();
  QTest::mousePress(menu.windowHandle(), Qt::LeftButton, Qt::NoModifier, row);
  QTest::mouseRelease(menu.windowHandle(), Qt::LeftButton, Qt::NoModifier, QPoint(-20, -20));
  QApplication::processEvents();
  HDRSHOT_CHECK(!menu.isVisible() && settings_opens == 4 && captures == 0);

  open_menu();
  QTest::keyClick(&menu, Qt::Key_Down);
  QTest::keyClick(&menu, Qt::Key_Return);
  QApplication::processEvents();
  HDRSHOT_CHECK(!menu.isVisible() && settings_opens == 4 && captures == 1);
}

}  // namespace

int main(int argc, char** argv) {
  QApplication application(argc, argv);
  if (QGuiApplication::platformName() != QStringLiteral("offscreen")) return 2;
  return hdrshot::test::run({
      {"focus loss dismisses the status menu without destroying its platform window",
       status_menu_keeps_its_window_while_losing_focus},
      {"status menu honors repeated clicks, drag cancellation, and keyboard selection",
       status_menu_uses_each_local_press_and_release},
  });
}

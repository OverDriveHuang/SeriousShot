#include "platform/macos/macos_qt_status_menu.hpp"
#include "test_support.hpp"

#include <QApplication>
#include <QTest>
#include <QWindow>

namespace {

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
      {"status menu honors repeated clicks, drag cancellation, and keyboard selection",
       status_menu_uses_each_local_press_and_release},
  });
}

#include "platform/windows/windows_overlay_input.hpp"
#include "test_support.hpp"

#include <QApplication>
#include <QMouseEvent>
#include <QToolButton>

namespace {
using hdrshot::windows_overlay_input_target;

void captured_coordinates_round_trip_across_the_virtual_desktop() {
  // A cursor and a client origin can both fit in 16 bits while the
  // WM_MOUSEMOVE/WM_LBUTTONUP client coordinate wraps in either direction.
  for (const int origin : {-32768, -18000, -100, 0, 100, 18000, 32767}) {
    for (int screen = -32768; screen <= 32767; ++screen) {
      const auto packed = static_cast<qint16>(screen - origin);
      HDRSHOT_CHECK(hdrshot::windows_overlay_client_coordinate(origin, packed) == screen - origin);
    }
  }
}

void physical_edges_hit_the_editor() {
  QWidget host;
  QWidget editor(&host);
  editor.show();
  for (const QSize pixels : {QSize(1920, 1080), QSize(2560, 1440), QSize(3840, 2160)}) {
    for (const double scale : {1., 1.25, 1.5, 1.75, 2.}) {
      host.resize(qRound(pixels.width() / scale), qRound(pixels.height() / scale));
      editor.setGeometry(host.rect());
      for (int x : {0, pixels.width() / 2, pixels.width() - 1}) {
        for (int y : {0, pixels.height() / 2, pixels.height() - 1}) {
          const QPointF local(x / scale, y / scale);
          HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, local, true) == &editor);
        }
      }
    }
  }
}

void fractional_positions_respect_child_edges() {
  QWidget host;
  host.resize(100, 80);
  QWidget editor(&host);
  editor.setGeometry(host.rect());
  QWidget button(&editor);
  button.setGeometry(10, 20, 30, 40);
  editor.show();
  button.show();
  HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, {9.5, 20}, true) == &editor);
  HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, {10, 20}, true) == &button);
  HDRSHOT_CHECK(windows_overlay_input_target(host, &editor, {10, 20}, true) == &editor);
  HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, {39.5, 59.5}, true) == &button);
  HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, {40, 60}, true) == &editor);
  // The native client may still extend past Qt's rounded dimensions.
  HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, {100.1, 80.1}, true) == &editor);
}

void custom_dpi_matches_physical_pixel_edges() {
  QWidget host;
  host.resize(120, 120);
  QToolButton button(&host);
  button.setGeometry(30, 30, 30, 30);
  button.show();
  // At 112 DPI, physical 35 / (112 / 96.) lands just below 30 DIP.
  for (int dpi = 96; dpi <= 240; ++dpi) {
    const double scale = double(dpi) / 96.;
    for (int p = 0; p < 120; ++p) {
      const double dip = p / scale;
      const int expected = p * 96 / dpi;
      for (const auto point : {QPointF(dip, 45.), QPointF(45., dip)}) {
        const bool inside = expected >= 30 && expected < 60;
        HDRSHOT_CHECK((windows_overlay_input_target(host, nullptr, point, true) == &button) == inside);
        const auto relative = hdrshot::windows_overlay_target_position(host, button, point, true);
        HDRSHOT_CHECK(button.rect().contains(relative.toPoint()) == inside);
        HDRSHOT_CHECK(hdrshot::windows_overlay_target_position(host, host, point, true) == point);
      }
    }
  }
  HDRSHOT_CHECK(hdrshot::windows_overlay_target_position(host, button, {-.25, 45.}, false).x() == -31.);
}

void grabbed_edge_button_disarms_at_the_native_boundary() {
  constexpr double scale = 1.75;
  const QRect client(0, 0, 2560, 1440);
  QWidget host;
  host.resize(qRound(client.width() / scale), qRound(client.height() / scale));
  QToolButton button(&host);
  button.setGeometry(host.width() - 30, host.height() - 30, 30, 30);
  button.show();
  int clicks = 0;
  QObject::connect(&button, &QToolButton::clicked, [&] { ++clicks; });
  const auto send = [&](QPoint pixel, bool press) {
    const bool inside = client.contains(pixel);
    const auto pos = QPointF(pixel) / scale;
    auto *target = windows_overlay_input_target(host, press ? nullptr : &button, pos, inside);
    HDRSHOT_CHECK(target == &button);
    const auto local = hdrshot::windows_overlay_target_position(host, *target, pos, inside);
    QMouseEvent mouse(press ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease,
                      local, pos, pos, Qt::LeftButton, press ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(target, &mouse);
  };
  for (const auto end : {client.bottomRight(), QPoint(2560, 1439), QPoint(2559, 1440), QPoint(2560, 1440)}) {
    send(client.bottomRight(), true);
    HDRSHOT_CHECK(button.isDown());
    send(end, false);
    HDRSHOT_CHECK(!button.isDown() && clicks == 1);
  }
}

void only_a_grab_keeps_the_child_outside_the_client() {
  QWidget host;
  host.resize(100, 80);
  QWidget editor(&host);
  editor.setGeometry(host.rect());
  editor.show();
  for (const QPointF local : {QPointF(-.5, 30), QPointF(99.75, 30), QPointF(160, 90)}) {
    HDRSHOT_CHECK(windows_overlay_input_target(host, nullptr, local, false) == &host);
    HDRSHOT_CHECK(windows_overlay_input_target(host, &editor, local, false) == &editor);
  }
}
} // namespace

int main(int argc, char **argv) {
  QApplication app(argc, argv);
  return hdrshot::test::run({
      {"Windows grabbed mouse coordinates survive a wide virtual desktop", captured_coordinates_round_trip_across_the_virtual_desktop},
      {"Windows native edges at 100-200% scaling", physical_edges_hit_the_editor},
      {"Windows fractional positions at controls", fractional_positions_respect_child_edges},
      {"Windows custom DPI matches both edges of a grabbed button", custom_dpi_matches_physical_pixel_edges},
      {"Windows rounded Qt edge cannot extend a grabbed button past the HWND", grabbed_edge_button_disarms_at_the_native_boundary},
      {"Windows capture inside and outside the HWND", only_a_grab_keeps_the_child_outside_the_client},
  });
}

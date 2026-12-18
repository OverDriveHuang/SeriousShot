#include "platform/windows/windows_recording_window.hpp"

#include <QApplication>
#include <QEvent>
#include <QWidget>
#include <windows.h>
#include <wtsapi32.h>

#include <array>
#include <iostream>
#include <set>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; return 1; } } while (false)

int main(int argc, char** argv) {
  using namespace hdrshot;
  using Role = RecordingWindowRole;
  QApplication app(argc, argv);
  constexpr auto count = static_cast<std::size_t>(Role::count);
  std::array<QWidget, count> widgets;
  QWidget settings;
  QWidget replacement;
  auto& selection = widgets[static_cast<std::size_t>(Role::selection)];
  auto& border = widgets[static_cast<std::size_t>(Role::border)];
  auto& stop = widgets[static_cast<std::size_t>(Role::stop)];
  std::set<QWidget*> excluded;
  bool fail_all = false;
  WindowsRecordingWindows windows([&](QWidget& widget, bool enable) {
    if (!enable) excluded.erase(&widget);
    else if (fail_all || &widget == &border) return false;
    else excluded.insert(&widget);
    return true;
  });

  for (std::size_t i = 0; i < count; ++i)
    windows.set_window(static_cast<Role>(i), &widgets[i], DisplayId{3});
  const auto hwnd = reinterpret_cast<HWND>(selection.winId());
  CHECK(IsWindow(hwnd));
  const auto style = [hwnd] { return GetWindowLongPtrW(hwnd, GWL_EXSTYLE); };
  constexpr auto mask = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
  const auto original = style() & mask;
  windows.begin_selection_handoff(selection);
  CHECK((style() & mask) == mask);
  windows.end_selection_handoff(selection);
  CHECK((style() & mask) == original);

  const auto generation = windows.prepare_attempt(SessionId{1}, DisplayId{3});
  CHECK(generation && windows.generation(SessionId{1}) == generation);
  CHECK(!windows.generation(SessionId{2}));
  CHECK(!windows.prepare_attempt(SessionId{2}, DisplayId{3}));
  CHECK(excluded.size() == count - 1 && !excluded.contains(&settings));
  CHECK(border.property(recording_border_lost_property).toBool());
  windows.set_window(Role::stop, &replacement, DisplayId{3});
  CHECK(!excluded.contains(&stop) && excluded.contains(&replacement));
  windows.drain_attempt(SessionId{2}, *generation);
  windows.drain_attempt(SessionId{1}, *generation + 1);
  CHECK(excluded.size() == count - 1);
  fail_all = true;
  QEvent retry(QEvent::Show);
  QApplication::sendEvent(&replacement, &retry);
  windows.drain_attempt(SessionId{1}, *generation);
  CHECK(excluded.empty() && !windows.generation(SessionId{1}));
  const auto second = windows.prepare_attempt(SessionId{2}, DisplayId{3});
  CHECK(second && second != generation && excluded.empty());
  windows.drain_attempt(SessionId{2}, *second);

  const auto previous = QApplication::topLevelWidgets();
  int interrupts = 0;
  int changes = 0;
  auto last = RecordingClock::time_point{};
  WindowsRecordingSystemEvents events([&](auto at) { ++interrupts; last = at; },
                                      [&](auto at) { ++changes; last = at; });
  HWND receiver = nullptr;
  for (auto* widget : QApplication::topLevelWidgets())
    if (!previous.contains(widget)) receiver = reinterpret_cast<HWND>(widget->internalWinId());
  CHECK(receiver && IsWindow(receiver));
  const auto before = RecordingClock::now();
  SendMessageW(receiver, WM_WTSSESSION_CHANGE, WTS_SESSION_LOCK, 0);
  SendMessageW(receiver, WM_POWERBROADCAST, PBT_APMSUSPEND, 0);
  SendMessageW(receiver, WM_DISPLAYCHANGE, 32, 0);
  const auto after = RecordingClock::now();
  CHECK(!interrupts && !changes);
  QApplication::processEvents();
  CHECK(interrupts == 2 && changes == 1 && last >= before && last <= after);
  return 0;
}

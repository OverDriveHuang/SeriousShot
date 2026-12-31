#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_cast_protection.hpp"
#include "platform/windows/windows_qt_ports.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QShowEvent>
#include <QThread>
#include <QWidget>
#include <QWindow>
#include <windows.h>
#include <wtsapi32.h>

#include <array>
#include <iostream>
#include <map>
#include <set>
#include <utility>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; return 1; } } while (false)

namespace {
using namespace hdrshot;
using Role = RecordingWindowRole;

struct RecreatedWidget final : QWidget {
  void recreate() {
    destroy();
    winId();
  }
};

template<class Predicate>
bool pump(Predicate done) {
  QElapsedTimer deadline;
  deadline.start();
  while (!done() && deadline.elapsed() < 1500) {
    QApplication::processEvents();
    QThread::msleep(5);
  }
  return done();
}

int hidden_controls() {
  WindowsQtWindowActivation activation;
  QWidget audio(nullptr, Qt::Tool | Qt::FramelessWindowHint);
  audio.setFixedSize(81, 38);
  activation.prepare_recording_audio(audio);
  const auto hwnd = reinterpret_cast<HWND>(audio.winId());
  activation.prepare_recording_audio(audio);
  CHECK(!IsWindowVisible(hwnd) && audio.testAttribute(Qt::WA_ShowWithoutActivating));
  CHECK(!(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)));
  CHECK(SendMessageW(hwnd, WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(hwnd),
                     MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) == MA_NOACTIVATE);
  HRGN region = CreateRectRgn(0, 0, 0, 0);
  CHECK(region && GetWindowRgn(hwnd, region) == COMPLEXREGION);
  const auto scale = audio.devicePixelRatioF();
  for (int y = 0; y < qRound(38 * scale); ++y) {
    for (int x = 0; x < qRound(81 * scale); ++x) {
      const bool button = x < qRound(38 * scale) || x >= qRound(43 * scale);
      CHECK(bool(PtInRegion(region, x, y)) == button);
    }
  }
  CHECK(DeleteObject(region));
  QWidget bar(nullptr, Qt::Tool | Qt::FramelessWindowHint);
  activation.prepare_cast_window(bar);
  CHECK(!IsWindowVisible(reinterpret_cast<HWND>(bar.winId())));
  CHECK(bar.testAttribute(Qt::WA_ShowWithoutActivating));
  CHECK(!bar.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
  return 0;
}

int registered_controls() {
  // Real hidden QWidget identities, injected exclusion readback and desktop
  // migration. No visible surface, WTS registration or shell COM calls.
  QWidget timer, stop, audio, pause, border, bar, list;
  RecreatedWidget invite;
  auto old_list = std::make_unique<QWidget>();
  constexpr DisplayId display{77};
  constexpr SessionId attempt{20};
  constexpr RecordingAudioScope scope{30};
  int stopped{}, reported{};
  auto stop_media = [&] { ++stopped; };
  auto lost = [&] { ++reported; };
  static HWND denied{};
  auto readback = [](HWND hwnd) { return hwnd && hwnd != denied; };
  std::set<QWidget*> followed;
  QWidget* lose_during_move{};
  std::map<QWidget*, int> attempts;
  std::set<QWidget*> cleared;
  std::function<void()> during_apply;
  QWidget* fail_write{};
  WindowsRecordingWindows windows([&](QWidget& widget, bool on) {
    if (on) {
      ++attempts[&widget];
      if (auto run = std::exchange(during_apply, {})) run();
    } else cleared.insert(&widget);
    return !on || fail_write != &widget;
  }, [&](QWidget& widget) {
    followed.insert(&widget);
    if (&widget == lose_during_move) denied = reinterpret_cast<HWND>(widget.internalWinId());
  });
  windows.set_window(Role::timer, &timer, display);
  windows.set_window(Role::stop, &stop, display);
  windows.set_window(Role::audio, &audio, display);
  windows.set_window(Role::pause, &pause, display);
  windows.set_window(Role::border, &border, display);
  auto ticket = [&](QWidget& widget, CastWindowRole role, std::uint64_t generation) {
    return CastWindowRegistration{scope, attempt, display, role, &widget, widget.winId(), generation};
  };
  const auto first = ticket(bar, CastWindowRole::bar, 1);
  CHECK(!windows.register_cast_window(first, lost));
  auto gen = windows.prepare_attempt(attempt, display);
  CHECK(gen && windows.begin_cast_protection(attempt, stop_media, scope));
  auto guard = windows_cast::overlay_guard().lock();
  CHECK(guard && guard->registered_overlay);
  guard->check_overlay = readback;
  CHECK(!guard->registered_overlay(&bar, reinterpret_cast<HWND>(first.native_id)));
  for (int i = 0; i < 7; ++i) {
    auto bad = first;
    if (i == 0) ++bad.scope;
    if (i == 1) ++bad.attempt.value;
    if (i == 2) ++bad.display.value;
    if (i == 3) bad.native_id = timer.internalWinId();
    if (i == 4) bad.generation = 0;
    if (i == 5) bad.role = static_cast<CastWindowRole>(999);
    if (i == 6) bad.widget = &stop;
    CHECK(!windows.register_cast_window(bad, lost));
  }
  CHECK(!windows.register_cast_window(ticket(audio, CastWindowRole::bar, 1), lost));
  fail_write = &bar;
  CHECK(windows.register_cast_window(first, lost));
  CHECK(!guard->registered_overlay(&bar, reinterpret_cast<HWND>(first.native_id)));
  CHECK(guard->intact() && !stopped && !reported);
  fail_write = nullptr;
  const auto failed_writes = attempts[&bar];
  CHECK(pump([&] { return attempts[&bar] > failed_writes; }));
  CHECK(guard->registered_overlay(&bar, reinterpret_cast<HWND>(first.native_id)));
  CHECK(!windows.register_cast_window(first, lost));
  const auto older = ticket(*old_list, CastWindowRole::list, 2);
  const auto newer = ticket(list, CastWindowRole::list, 3);
  CHECK(windows.register_cast_window(older, lost));
  CHECK(windows.register_cast_window(newer, lost));
  windows.unregister_cast_window(older);
  old_list.reset();
  windows.unregister_cast_window(older);
  auto wrong_role = newer;
  wrong_role.role = CastWindowRole::invite;
  windows.unregister_cast_window(wrong_role);
  CHECK(guard->registered_overlay(&list, reinterpret_cast<HWND>(newer.native_id)));
  const auto same_widget = ticket(list, CastWindowRole::list, 4);
  CHECK(windows.register_cast_window(same_widget, lost));
  windows.unregister_cast_window(newer);
  CHECK(guard->registered_overlay(&list, reinterpret_cast<HWND>(newer.native_id)));
  CHECK(!windows.register_cast_window(newer, lost));
  const auto popup = ticket(invite, CastWindowRole::invite, 5);
  denied = reinterpret_cast<HWND>(popup.native_id);
  CHECK(windows.register_cast_window(popup, lost));
  CHECK(!guard->registered_overlay(&invite, denied) && guard->intact());
  CHECK(guard->registered_overlay(&list, reinterpret_cast<HWND>(same_widget.native_id)));
  denied = nullptr;
  QShowEvent show;
  QApplication::sendEvent(&invite, &show);
  CHECK(guard->registered_overlay(&invite, reinterpret_cast<HWND>(popup.native_id)));
  auto probe = windows.cast_probe(attempt);
  CHECK(probe && probe() && !stopped && !reported);
  const std::set<QWidget*> expected{&timer, &stop, &pause, &audio, &border, &bar, &list, &invite};
  CHECK(pump([&] { return followed == expected; }));
  CHECK(followed == expected && probe());
  for (auto* widget : followed)
    CHECK(!widget->isVisible() && !IsWindowVisible(reinterpret_cast<HWND>(widget->internalWinId())));
  const auto delayed_check = guard->registered_overlay;
  denied = reinterpret_cast<HWND>(same_widget.native_id);
  const auto list_attempts = attempts[&list];
  CHECK(pump([&] { return attempts[&list] > list_attempts; }));
  CHECK(probe() && !stopped && !reported);
  windows.unregister_cast_window(same_widget);
  CHECK(!delayed_check(&list, denied) && probe() && !stopped && !reported);
  CHECK(!cleared.contains(&list));
  denied = nullptr;

  // The old HWND cannot authorize its replacement. Rebinding needs a new
  // ticket, and a delayed unregister of the old one must leave it intact.
  invite.recreate();
  CHECK(reported == 1 && probe() && !stopped);
  CHECK(!delayed_check(&invite, reinterpret_cast<HWND>(popup.native_id)));
  CHECK(!windows.register_cast_window(popup, lost));
  auto refreshed = ticket(invite, CastWindowRole::invite, 6);
  CHECK(windows.register_cast_window(refreshed, lost));
  windows.unregister_cast_window(popup);
  CHECK(delayed_check(&invite, reinterpret_cast<HWND>(refreshed.native_id)));

  // Re-enter during the native call on the very same widget. The old
  // registration must neither overwrite the new one nor operate on its HWND.
  auto superseded = ticket(list, CastWindowRole::list, 7);
  auto latest = ticket(list, CastWindowRole::list, 8);
  bool rebound{};
  during_apply = [&] { rebound = windows.register_cast_window(latest, lost); };
  CHECK(!windows.register_cast_window(superseded, lost));
  windows.unregister_cast_window(superseded);
  CHECK(rebound && delayed_check(&list, reinterpret_cast<HWND>(latest.native_id)));
  CHECK(!stopped && reported == 1 && probe());
  windows.drain_attempt(attempt, *gen);
  CHECK(!guard->registered_overlay);
  CHECK(!cleared.contains(&bar) && !cleared.contains(&list) && !cleared.contains(&invite));

  gen = windows.prepare_attempt(attempt, display);
  CHECK(gen && windows.begin_cast_protection(attempt, stop_media, scope + 1));
  guard = windows_cast::overlay_guard().lock();
  guard->check_overlay = readback;
  auto current = first;
  ++current.scope;
  current.generation = 9;
  CHECK(windows.register_cast_window(current, lost));
  CHECK(!delayed_check(&bar, reinterpret_cast<HWND>(current.native_id)));
  windows.unregister_cast_window(first);
  CHECK(!probe() && guard->registered_overlay(&bar, reinterpret_cast<HWND>(current.native_id)));
  lose_during_move = &bar;
  const auto prior = attempts[&bar];
  CHECK(pump([&] { return denied && attempts[&bar] > prior; }));
  lose_during_move = nullptr;
  denied = nullptr;
  CHECK(guard->registered_overlay(&bar, reinterpret_cast<HWND>(current.native_id)));
  CHECK(guard->intact() && !stopped && reported == 1);
  windows.drain_attempt(attempt, *gen);

  gen = windows.prepare_attempt(attempt, display);
  CHECK(gen && windows.begin_cast_protection(attempt, stop_media, scope));
  guard = windows_cast::overlay_guard().lock();
  guard->check_overlay = readback;
  auto transient = std::make_unique<QWidget>();
  CHECK(!windows.register_cast_window(first, lost));
  auto reentered = ticket(invite, CastWindowRole::invite, 11);
  rebound = false;
  CHECK(windows.register_cast_window(ticket(*transient, CastWindowRole::invite, 10), [&] {
    ++reported;
    rebound = windows.register_cast_window(reentered, lost);
  }));
  transient.reset();
  CHECK(rebound && guard->intact() && !stopped && reported == 2);
  CHECK(guard->registered_overlay(&invite, reinterpret_cast<HWND>(reentered.native_id)));
  windows.drain_attempt(attempt, *gen);

  // Draining from inside exclusion releases the in-flight ticket as well.
  gen = windows.prepare_attempt(attempt, display);
  CHECK(gen && windows.begin_cast_protection(attempt, stop_media, scope));
  during_apply = [&] { windows.drain_attempt(attempt, *gen); };
  CHECK(!windows.register_cast_window(ticket(bar, CastWindowRole::bar, 12), lost));
  CHECK(windows_cast::overlay_guard().expired() && !stopped && reported == 2);
  return 0;
}

int session_notifications() {
  // No WTS subscription or actual machine changes. Send synthetic messages
  // directly to the cast's hidden native receiver, after losing a timer HWND.
  RecreatedWidget timer;
  QWidget stop, replacement;
  constexpr DisplayId display{78};
  constexpr SessionId attempt{21};
  int stopped{};
  WindowsRecordingWindows windows([](QWidget&, bool) { return false; });
  windows.set_window(Role::timer, &timer, display);
  windows.set_window(Role::stop, &stop, display);
  auto gen = windows.prepare_attempt(attempt, display);
  CHECK(gen && windows.begin_cast_protection(attempt, [&] { ++stopped; }));
  auto guard = windows_cast::overlay_guard().lock();
  CHECK(guard && guard->intact());
  const auto receiver = guard->notification;
  CHECK(receiver && IsWindow(receiver) && !IsWindowVisible(receiver));
  CHECK(receiver != reinterpret_cast<HWND>(timer.internalWinId()));
  timer.recreate();
  windows.set_window(Role::timer, &replacement, display);
  CHECK(guard->intact() && !stopped && IsWindow(receiver) && guard->notification == receiver);
  SendMessageW(receiver, WM_WTSSESSION_CHANGE, WTS_SESSION_LOCK, 0);
  CHECK(stopped == 1 && !guard->intact());
  SendMessageW(receiver, WM_WTSSESSION_CHANGE, WTS_SESSION_UNLOCK, 0);
  CHECK(stopped == 1 && !guard->intact());
  windows.drain_attempt(attempt, *gen);
  CHECK(!IsWindow(receiver));

  for (int i = 0; i < 3; ++i) {
    gen = windows.prepare_attempt(attempt, display);
    CHECK(gen && windows.begin_cast_protection(attempt, [&] { ++stopped; }));
    guard = windows_cast::overlay_guard().lock();
    CHECK(guard && guard->intact());
    auto hwnd = guard->notification;
    if (i == 0) SendMessageW(hwnd, WM_DISPLAYCHANGE, 32, 0);
    if (i == 1) SendMessageW(hwnd, WM_POWERBROADCAST, PBT_APMSUSPEND, 0);
    if (i == 2) {
      auto* receiver_widget = QWidget::find(reinterpret_cast<WId>(hwnd));
      CHECK(receiver_widget && receiver_widget->windowHandle());
      receiver_widget->windowHandle()->destroy();
    }
    CHECK(!guard->intact() && stopped == i + 2);
    windows.drain_attempt(attempt, *gen);
  }
  CHECK(windows_cast::overlay_guard().expired());
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  using namespace hdrshot;
  using Role = RecordingWindowRole;
  QApplication app(argc, argv);
  CHECK(hidden_controls() == 0);
  CHECK(registered_controls() == 0);
  CHECK(session_notifications() == 0);
  constexpr auto count = static_cast<std::size_t>(Role::count);
  std::array<QWidget, count> widgets;
  QWidget settings;
  QWidget replacement;
  auto& selection = widgets[static_cast<std::size_t>(Role::selection)];
  auto& border = widgets[static_cast<std::size_t>(Role::border)];
  auto& stop = widgets[static_cast<std::size_t>(Role::stop)];
  auto& grip = widgets[static_cast<std::size_t>(Role::grip)];
  std::set<QWidget*> excluded;
  std::set<QWidget*> followed;
  bool fail_all = false;
  WindowsRecordingWindows windows([&](QWidget& widget, bool enable) {
    if (!enable) excluded.erase(&widget);
    else if (fail_all || &widget == &border) return false;
    else excluded.insert(&widget);
    return true;
  }, [&](QWidget& widget) { followed.insert(&widget); });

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
  const auto id = grip.internalWinId();
  CHECK(id && excluded.contains(&grip) && !IsWindowVisible(reinterpret_cast<HWND>(id)));
  grip.move(41, 29);
  QElapsedTimer deadline;
  deadline.start();
  while (followed.empty() && deadline.elapsed() < 1500) {
    QApplication::processEvents();
    QThread::msleep(5);
  }
  std::set<QWidget*> expected;
  for (auto role : {Role::timer, Role::stop, Role::pause, Role::audio, Role::border, Role::grip})
    expected.insert(&widgets[static_cast<std::size_t>(role)]);
  CHECK(followed == expected && grip.internalWinId() == id && excluded.contains(&grip));
  CHECK(!grip.isVisible() && !IsWindowVisible(reinterpret_cast<HWND>(id)));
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
  CHECK(interrupts == 2 && changes == 1 && last >= before && last <= after);
  CHECK(!WindowsRecordingSystemEvents::can_preview({}));
  QApplication::processEvents();
  CHECK(interrupts == 2 && changes == 1 && last >= before && last <= after);
  return 0;
}

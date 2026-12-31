#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_cast_protection.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QWidget>
#include <iostream>
#include <map>
#include <set>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; return 1; } } while (false)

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

int unverified_cleanup() {
  using namespace hdrshot;
  using Role = RecordingWindowRole;
  constexpr DisplayId display{27};
  constexpr SessionId attempt{42};
  QWidget timer, stop, toolbar;
  bool allow_retry{}, stopped{};
  std::set<QWidget*> writes;
  std::map<QWidget*, int> clears;
  WindowsRecordingWindows windows([&](QWidget& widget, bool on) {
    if (!on) {
      ++clears[&widget];
      writes.erase(&widget);
      return true;
    }
    if (&widget == &stop || (&widget == &toolbar && !allow_retry)) return false;
    writes.insert(&widget);
    return true;
  });
  windows.set_window(Role::timer, &timer, display);
  windows.set_window(Role::stop, &stop, display);
  static HWND unreadable{};
  static int failures{};
  for (const bool withdraw : {true, false}) {
    allow_retry = false;
    clears.clear();
    windows.set_window(Role::toolbar, &toolbar, display);
    const auto generation = windows.prepare_attempt(attempt, display);
    CHECK(generation && writes.size() == 1 && writes.contains(&timer));
    CHECK(windows.begin_cast_protection(attempt, [&] { stopped = true; }));
    auto guard = windows_cast::overlay_guard().lock();
    CHECK(guard);
    unreadable = reinterpret_cast<HWND>(toolbar.internalWinId());
    failures = 0;
    guard->check_overlay = [](HWND hwnd) {
      if (hwnd != unreadable) return true;
      ++failures;
      return false;
    };
    // Opening failed. The retry really writes affinity, but no readback
    // ever succeeds before the exact withdrawal or drain.
    allow_retry = true;
    CHECK(pump([] { return failures > 0; }));
    CHECK(writes.contains(&toolbar) && !stopped && guard->intact());
    windows.drain_attempt(attempt, *generation - 1);
    CHECK(writes.contains(&toolbar) && clears.empty());
    if (withdraw) {
      windows.set_window(Role::toolbar, nullptr);
      CHECK(!writes.contains(&toolbar) && clears[&toolbar] == 1 && guard->intact());
    }
    windows.drain_attempt(attempt, *generation);
    CHECK(!stopped && writes.empty() && clears[&toolbar] == 1 && clears[&timer] == 1);
    CHECK(!clears.contains(&stop));  // Never undo an unsuccessful write.
  }
  return 0;
}

int main(int argc, char** argv) {
  using namespace hdrshot;
  using Role = RecordingWindowRole;
  QApplication application(argc, argv);
  CHECK(unverified_cleanup() == 0);
  QWidget timer, stop, toolbar, replacement, border, selection;
  std::set<QWidget*> protected_set;
  std::map<QWidget*, int> attempts;
  QWidget* deny = &toolbar;
  bool deny_all{};
  WindowsRecordingWindows windows([&](QWidget& w, bool on) {
    if (on) ++attempts[&w];
    if (on && (deny_all || deny == &w)) return false;
    if (on) protected_set.insert(&w);
    else protected_set.erase(&w);
    return true;
  });
  constexpr DisplayId display{27};
  int lost = 0;
  auto failed = [&] { ++lost; };
  CHECK(windows.cast_exclusion_best_effort());
  CHECK(!windows.begin_cast_protection(SessionId{1}, failed));
  windows.set_window(Role::timer, &timer, display);
  auto gen = windows.prepare_attempt(SessionId{1}, display);
  CHECK(gen && !windows.begin_cast_protection(SessionId{1}, failed));
  windows.drain_attempt(SessionId{1}, *gen);
  windows.set_window(Role::stop, &stop, display);
  windows.set_window(Role::toolbar, &toolbar, display);
  gen = windows.prepare_attempt(SessionId{2}, display);
  CHECK(gen && protected_set.size() == 2);
  CHECK(windows.begin_cast_protection(SessionId{2}, failed));
  auto first = windows.cast_probe(SessionId{2});
  CHECK(first && first() && !lost);
  const auto initial = attempts;
  CHECK(pump([&] { return attempts[&toolbar] > initial.at(&toolbar); }));
  CHECK(first() && !lost && !protected_set.contains(&toolbar));
  deny = nullptr;
  CHECK(pump([&] { return protected_set.contains(&toolbar); }));
  CHECK(initial.at(&timer) == attempts[&timer] && initial.at(&stop) == attempts[&stop]);
  windows.drain_attempt(SessionId{2}, *gen);
  CHECK(!first() && protected_set.empty());
  gen = windows.prepare_attempt(SessionId{3}, display);
  CHECK(gen && protected_set.size() == 3);
  CHECK(!windows.begin_cast_protection(SessionId{2}, failed));
  CHECK(windows.begin_cast_protection(SessionId{3}, failed));
  auto probe = windows.cast_probe(SessionId{3});
  CHECK(probe && probe());
  CHECK(!windows.begin_cast_protection(SessionId{3}, failed));
  windows.drain_attempt(SessionId{3}, *gen + 1);
  CHECK(lost == 0 && protected_set.size() == 3);
  windows.set_window(Role::toolbar, &replacement, display);
  CHECK(!lost && !protected_set.contains(&toolbar) && protected_set.contains(&replacement));
  CHECK(probe());
  windows.set_window(Role::stop, nullptr);
  CHECK(lost == 1 && !probe());
  windows.drain_attempt(SessionId{3}, *gen);
  CHECK(protected_set.empty());
  windows.set_window(Role::stop, &stop, display);
  windows.set_window(Role::border, &border, display);
  windows.set_window(Role::selection, &selection, display);
  deny_all = true;
  attempts.clear();
  gen = windows.prepare_attempt(SessionId{4}, display);
  CHECK(gen && windows.begin_cast_protection(SessionId{4}, failed));
  CHECK(attempts.size() == 5 && protected_set.empty());
  CHECK(border.property(recording_border_lost_property).toBool());
  CHECK(!probe());
  auto next = windows.cast_probe(SessionId{4});
  CHECK(next && next());
  deny_all = false;
  CHECK(pump([&] { return protected_set.size() == 5; }));
  CHECK(!border.property(recording_border_lost_property).toBool() && next() && lost == 1);
  windows.set_window(Role::selection, nullptr);
  CHECK(!next() && lost == 2);
  windows.drain_attempt(SessionId{4}, *gen);

  // Inject readback loss after a successful opening. Sender threads never
  // run a GUI audit, even when the affinity is currently unavailable.
  static HWND failed_overlay{};
  static int reads{};
  gen = windows.prepare_attempt(SessionId{5}, display);
  CHECK(gen && windows.begin_cast_protection(SessionId{5}, failed));
  auto gate = windows_cast::overlay_guard().lock();
  CHECK(gate);
  gate->check_overlay = [](HWND hwnd) { ++reads; return hwnd != failed_overlay; };
  failed_overlay = reinterpret_cast<HWND>(timer.internalWinId());
  const auto before = attempts;
  bool accepted{};
  std::thread sender([&, check = windows.cast_probe(SessionId{5})] { accepted = check(); });
  sender.join();
  CHECK(accepted && !reads && lost == 2);
  CHECK(pump([&] { return attempts[&timer] > before.at(&timer); }));
  CHECK(gate->intact() && lost == 2 && attempts[&stop] == before.at(&stop));
  failed_overlay = nullptr;
  const auto retries = attempts[&timer];
  reads = 0;
  CHECK(pump([&] { return reads > 4; }));
  CHECK(attempts[&timer] == retries && gate->intact());
  // A hard monitor fault still latches closed, with one GUI notification.
  gate->open = false;
  CHECK(!gate->intact() && pump([&] { return lost == 3; }));
  windows.drain_attempt(SessionId{5}, *gen);
  CHECK(windows_cast::overlay_guard().expired());

  gen = windows.prepare_attempt(SessionId{6}, display);
  CHECK(gen && windows.begin_cast_protection(SessionId{6}, failed));
  auto second = windows_cast::overlay_guard().lock();
  CHECK(second && second != gate && !gate->intact() && second->intact() && lost == 3);
  windows.drain_attempt(SessionId{6}, *gen);
  windows.set_window(Role::timer, nullptr);
  CHECK(lost == 3 && protected_set.empty() && !second->intact());
  return 0;
}

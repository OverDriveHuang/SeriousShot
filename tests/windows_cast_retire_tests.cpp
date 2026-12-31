// Exercise the actual GUI/worker handoff with no display, codec or audio device.
#include "platform/windows/windows_cast_player_impl.hpp"

#include <QApplication>
#include <QTimer>
#include <QWidget>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <semaphore>
#include <thread>

namespace {
using namespace hdrshot;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using windows_cast::Audio;

// A teardown regression must not unwind through an outstanding native worker.
[[noreturn]] void fail(int line, const char* reason) {
  std::fprintf(stderr, "retirement failed at %d: %s\n", line, reason);
  std::fflush(stderr);
  std::_Exit(1);
}
#define CHECK(expr) do { if (!(expr)) fail(__LINE__, #expr); } while (false)

template<class Ready>
void wait_until(Ready ready, bool dispatch = false) {
  const auto until = Clock::now() + 3s;
  while (!ready()) {
    CHECK(Clock::now() < until);
    if (dispatch) QCoreApplication::processEvents();
    std::this_thread::sleep_for(1ms);
  }
}

#include "windows_cast_layout_cases.hpp"

enum class Point { create, stage, draw, submit, destroy, queued, exception, failed, audio,
                   transition, failed_cleanup, none };
struct Probe {
  explicit Probe(Point where) : point(where) {}
  const Point point;
  const DWORD gui = GetCurrentThreadId();
  std::binary_semaphore resume{0};
  std::atomic<bool> blocked{}, staged{}, closing{}, audio_started{}, audio_done{};
  std::atomic<int> destroyed{}, submitted{}, callbacks{}, failures{}, released{}, deleted{};
  layout_cases::Probe layout;
  void hold(Point here) {
    if (point == here && !blocked.exchange(true)) CHECK(resume.try_acquire_for(2s));
  }
};

struct Output {
  static inline std::atomic<std::shared_ptr<Probe>> current;
  std::shared_ptr<Probe> p = current.load();
  DWORD owner = GetCurrentThreadId();
  HWND target;
  layout_cases::Layer layer;
  std::uint64_t count{};
  qint64 decoded{-1};
  bool dirty{};

  Output(HWND hwnd, const CastMedia& media) : target(hwnd), layer{p->layout, media.size} {
    CHECK(owner != p->gui && IsWindow(target));
    p->hold(Point::create);
  }
  ~Output() {
    p->hold(Point::destroy);
    p->hold(Point::failed_cleanup);
    CHECK(owner == GetCurrentThreadId() && IsWindow(target));
    ++p->destroyed;
  }
  bool stage(qint64 pts, bool, const QByteArray& bytes) {
    p->hold(pts ? Point::queued : Point::stage);
    if (bytes == "empty") {
      ++p->layout.empty;
      return true;
    }
    decoded = pts;
    dirty = true;
    p->staged = true;
    return p->point != Point::exception && p->point != Point::failed &&
           !(pts && p->point == Point::failed_cleanup);
  }
  bool refresh(bool, const windows_cast::PresentationGate& gate) {
    ++p->layout.refreshes;
    if (dirty) {
      gate.draw_and_present([&] { p->hold(Point::draw); }, [&](auto admission) {
        CHECK(admission.owns_lock());
        CHECK(!p->closing);
        layer.submitted();
        ++count;
        ++p->submitted;
        p->hold(Point::submit);  // Stop can bypass even the admission lock.
        admission.unlock();
        p->hold(Point::transition);  // The driver is still processing this frame.
      });
      dirty = false;
    }
    return true;
  }
  bool compose(const CastViewLayout& requested, const windows_cast::PresentationGate& gate,
               CastViewLayout& applied) {
    return layer.compose(requested, gate, applied);
  }
  bool conceal() { return layer.conceal(); }
  void discard_staged() { dirty = false; }
  qint64 decoded_pts() const { return decoded; }
  bool can_map() const { return false; }
  std::uint64_t presented() const { return count; }
};

void check_layout(layout_cases::Case which, bool dynamic = true) {
  const auto p = std::make_shared<Probe>(Point::none);
  Output::current.store(p);
  layout_cases::run<Output>(p, {{640, 360}, 8, 420, "709", false, false, dynamic}, which);
  Output::current.store(nullptr);
}

void check_retire(Point point) {
  auto p = std::make_shared<Probe>(point);
  Output::current.store(p);
  QWidget surface;
  HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
                              HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
  CHECK(IsWindow(hwnd) && !surface.isVisible());
  const bool sound = point == Point::audio || point == Point::transition;
  Audio::Driver driver = [p](HANDLE stop, const Audio::Pull& pull) {
    CHECK(!p->audio_started.exchange(true));
    CHECK(WaitForSingleObject(stop, 2000) == WAIT_OBJECT_0);
    p->hold(Point::audio);
    std::array<char, 1920> old{};
    old.fill(0x5a);
    CHECK(pull(old.data(), 480) == 0);
    CHECK(std::all_of(old.begin(), old.end(), [](char sample) { return sample == 0; }));
    p->audio_done = true;
    return false;
  };
  const auto event = [p] {
    CHECK(!p->closing && GetCurrentThreadId() == p->gui);
    ++p->callbacks;
  };
  CastPlaybackEvents events{event, event, [event](bool) { event(); },
      [p, event](quint64) {
        // The failed output was revoked before the GUI drained the first-frame callback.
        CHECK(p->point != Point::failed_cleanup);
        event();
      }, [p, event](quint64 generation) {
        event();
        CHECK(generation == 1 && ++p->failures == 1);
      }};
  // Only the GUI owns this slot. Even a duplicate completion from an old
  // worker has no reference to the next test's player or stack.
  auto slot = std::make_shared<std::unique_ptr<CastPlayer>>();
  auto& player = *slot;
  player = std::make_unique<windows_cast::Player<Output>>(&surface, hwnd,
      CastMedia{{96, 72}, 8, 420, "709", sound, true, true}, events, driver);
  CHECK(player->set_playback_state({1, 1, 0, sound, false}));
  player->video(0, true, "key");
  if (point == Point::queued || point == Point::failed_cleanup) player->video(16666, false, "delta");
  if (sound) {
    player->audio(0, QByteArray(1920, 1));
    wait_until([&] { return p->audio_started && p->staged; });
    if (point == Point::transition) wait_until([&] { return p->blocked.load(); });
    const auto start = Clock::now();
    CHECK(player->set_playback_state({1, 2, 10000, false, false}));
    if (point == Point::transition) {
      CHECK(player->playback_stats().selected_pts_us == 0);
      player->video(16666, false, "queued");
      player->mapping(false);
      CHECK(player->set_playback_state({2, 2, 10000, false, true}));
      const auto reset = player->playback_stats();
      CHECK(reset.generation == 2 && reset.pending == 0 && reset.received_pts_us == -1 &&
            reset.decoded_pts_us == -1 && reset.selected_pts_us == -1);
      wait_until([&] { return p->audio_done.load(); });
      std::printf("blocked Present, mute and pause us=%lld\n",
          static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count()));
    }
    CHECK(Clock::now() - start < 250ms);
  }
  // Leave first-frame and error notifications queued unless this case
  // explicitly exercises retirement after the GUI has observed failure.
  if (point == Point::failed_cleanup) {
    wait_until([&] { return p->blocked.load(); });
    wait_until([&] { return p->failures == 1; }, true);
    CHECK(p->submitted == 1 && !p->destroyed);
  }
  else if (point == Point::failed) wait_until([&] { return p->failures == 1; }, true);
  else if (point == Point::exception) wait_until([&] { return p->destroyed == 1; });
  else if (point == Point::destroy) wait_until([&] { return p->staged.load(); });
  else wait_until([&] { return p->blocked.load(); });

  if (point == Point::submit) {
    const auto probe = Clock::now();
    CHECK(player->playback_stats().generation == 0);
    CHECK(Clock::now() - probe < 50ms);
  }
  const auto start = Clock::now();
  p->closing = true;
  player->retire([p, weak = std::weak_ptr(slot)] {
    CHECK(p->destroyed == 1 && (!p->audio_started || p->audio_done));
    CHECK(++p->released == 1);
    CHECK(QMetaObject::invokeMethod(qApp, [p, weak] {
      const auto owner = weak.lock();
      CHECK(GetCurrentThreadId() == p->gui && owner && *owner);
      owner->reset();
      ++p->deleted;
    }, Qt::QueuedConnection));
  });
  const auto elapsed = Clock::now() - start;
  CHECK(elapsed < 250ms);
  if (point != Point::exception && point != Point::failed) {
    wait_until([&] { return p->blocked.load(); });
    bool heartbeat{};
    QTimer::singleShot(0, qApp, [&] { heartbeat = true; });
    wait_until([&] { return heartbeat; }, true);
    CHECK(player && !p->released && IsWindow(hwnd) && !surface.isVisible());
    p->resume.release();
  }
  wait_until([&] { return p->deleted == 1; }, true);
  QCoreApplication::processEvents();
  CHECK(!player && p->released == 1 && p->destroyed == 1);
  if (point == Point::failed_cleanup) CHECK(p->failures == 1 && p->callbacks == 2);  // Map + failure.
  else CHECK(p->callbacks == (point == Point::failed ? 1 : 0));
  if (point == Point::submit || point == Point::queued || point == Point::transition) CHECK(p->submitted == 1);
  if (point == Point::create || point == Point::stage || point == Point::draw) CHECK(!p->submitted);
  CHECK(!surface.isVisible() && DestroyWindow(hwnd));
  Output::current.store(nullptr);
  std::printf("retire case=%d owner_us=%lld\n", static_cast<int>(point),
              static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()));
}
}  // namespace

int main(int argc, char** argv) {
  const bool view_only = argc == 2 && QByteArray(argv[1]) == "--view-layout";
  CHECK((argc == 1 || view_only) && qputenv("QT_QPA_PLATFORM", "offscreen"));
  QApplication app(argc, argv);
  CHECK(app.platformName() == "offscreen");
  std::jthread watchdog([](std::stop_token stop) {
    const auto deadline = Clock::now() + 20s;
    while (!stop.stop_requested()) {
      CHECK(Clock::now() < deadline);
      std::this_thread::sleep_for(20ms);
    }
  });
  for (auto point : {Point::create, Point::stage, Point::draw, Point::submit, Point::destroy,
                     Point::queued, Point::exception, Point::failed, Point::audio,
                     Point::transition, Point::failed_cleanup})
    if (!view_only || point != Point::audio) check_retire(point);
  using layout_cases::Case;
  for (const auto which : {Case::delayed, Case::future, Case::future_reset,
                           Case::lost, Case::reconnect, Case::resync})
    check_layout(which);
  check_layout(Case::delayed, false);  // SSC1 uses generation zero.
}

// Dedicated hidden Qt child. Do not show, capture or activate a user window.
#include "ui/qt/cast_player.hpp"
#include "platform/windows/windows_cast_video.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QWidget>
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <utility>

namespace {
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failed at %d: %s\n", __LINE__, #x); return 1; } } while (false)

template<class Predicate> bool pump(Predicate predicate) {
  QElapsedTimer time;
  time.start();
  do {
    QApplication::processEvents();
    if (predicate()) return true;
    QThread::msleep(5);
  } while (time.elapsed() < 4000);
  return false;
}

QSize client_pixels(HWND child) {
  RECT client{};
  if (!GetClientRect(child, &client)) return {};
  return {int(client.right), int(client.bottom)};
}

#ifdef HDRSHOT_CAST_MOONLIGHT
using namespace hdrshot;

// Only the split workers report decoded pictures, selected PTS and successful
// new submissions. Observe those calls, not just the requested transport flag.
struct SplitTrace final : CastTrace {
  std::atomic<qint64> submitted_pts{-1};
  std::atomic<std::uint64_t> decoded{}, presented{}, redraw{};
  qint64 selected_pts{-1};  // Render worker only.
  bool active() const noexcept override { return true; }
  void peak(CastMetric, std::uint64_t) noexcept override {}
  void last(CastMetric metric, std::uint64_t value) noexcept override {
    if (metric == CastMetric::selected_pts_us) selected_pts = qint64(value);
  }
  void add(CastMetric metric, std::uint64_t value) noexcept override {
    if (metric == CastMetric::decoded) decoded += value;
    if (metric == CastMetric::redraw) redraw += value;
    if (metric == CastMetric::presented) {
      presented += value;
      submitted_pts = selected_pts;
    }
  }
};

int split_layout(QWidget& owner, int fps) {
  // The synthetic SDR IDR from windows_cast_moonlight_video_tests.cpp.
  const auto key = QByteArray::fromHex(
      "000000014601100000000140010c01ffff01600000030090000003000003003cba024000000001420101016000000300"
      "90000003000003003ca008080a165ba4a4c2f016a021a034820000030002000003007810000000014401c07181120000"
      "012801ade0c7a617a881ffc0d293808fbc3c8fae11db50000003000003000003002c2000");
  const CastMedia media{{256, 160}, 8, 420, QStringLiteral("709"), false, true, true, true};
  QWidget surface(&owner);
  surface.setGeometry(0, 0, 192, 144);
  const auto child = reinterpret_cast<HWND>(surface.winId());
  const auto pixels = client_pixels(child);
  const auto intent = [&](quint64 revision, bool fit, QPointF pan = {}) {
    return CastViewLayout::resolve(media.size, pixels, surface.devicePixelRatioF(), fit,
                                   2. * pixels.width() / media.size.width(), pan, 1, revision);
  };
  const auto fit = intent(1, true);
  const auto zoom = intent(2, false);
  const auto moved = intent(3, false, {-7, 3});
  const auto stopped = intent(4, false, {8, -4});
  CHECK(fit.valid() && zoom.valid() && zoom.target.left() < 0.);
  CHECK(moved.valid() && moved.target != zoom.target);
  CHECK(stopped.valid() && stopped.target != moved.target && stopped.target != fit.target);
  auto trace = std::make_shared<SplitTrace>();
  int first{};
  bool failure{};
  CastPlaybackEvents events;
  events.trace = trace;
  events.first_frame_generation = [&](quint64 generation) {
    if (generation != 1) failure = true;
    ++first;
  };
  events.failed_generation = [&](quint64) { failure = true; };
  events.failed = [&] { failure = true; };
  auto player = make_cast_player(&surface, media, std::move(events));
  CHECK(player);
  CHECK(player->native_viewport() == pixels);
  player->mute(true);
  CHECK(player->set_playback_state({1, 0, 0, false, false}));
  player->set_view_layout(fit);
  player->set_view_layout(zoom);
  CHECK(!first && !player->applied_view_layout().valid());
  // can_map requires a valid sync ticket. Feed the first AU without waiting for
  // the legacy READY handshake, then withhold further input until first frame.
  QElapsedTimer elapsed;
  elapsed.start();
  player->video(0, true, key);
  CHECK(pump([&] { return failure || first; }));
  CHECK(!failure && first == 1 && trace->submitted_pts == 0);
  CHECK(player->applied_view_layout() == zoom);

  const auto start = elapsed.nsecsElapsed() / 1000;
  qint64 pts{};
  for (int i = 1; i <= fps / 2; ++i) {
    pts = start + i * 1'000'000LL / fps;
    CHECK(pump([&] { return failure || elapsed.nsecsElapsed() / 1000 >= pts; }));
    CHECK(!failure);
    player->video(pts, true, key);
    if (i == 4) player->set_view_layout(moved);
  }
  CHECK(pump([&] {
    return failure || (trace->submitted_pts == pts && player->applied_view_layout() == moved);
  }));
  CHECK(!failure && trace->decoded > 1 && trace->presented > 1);
  const auto presented = trace->presented.load(), redraw = trace->redraw.load();
  player->set_view_layout(stopped);
  CHECK(pump([&] { return failure || player->applied_view_layout() == stopped; }));
  // Let the ordinary display poll run after the composition-only change.
  elapsed.restart();
  CHECK(pump([&] { return failure || elapsed.elapsed() >= 150; }));
  CHECK(player->applied_view_layout() == stopped);
  CHECK(!failure && first == 1 && trace->presented == presented && trace->redraw == redraw);
  CHECK(reinterpret_cast<HWND>(surface.internalWinId()) == child && client_pixels(child) == pixels);
  CHECK(!surface.isVisible() && !owner.isVisible());
  std::printf("split %d Hz: %llu decoded, %llu presented, stopped layout without redraw\n",
              fps, static_cast<unsigned long long>(trace->decoded.load()),
              static_cast<unsigned long long>(presented));
  return 0;
}
#endif
}

int main(int argc, char** argv) {
  using namespace hdrshot;
  QApplication app(argc, argv);
  if (app.platformName() != "windows") return 77;
  const QByteArray key = QByteArray::fromHex(
      "0000000140010c01ffff01600000030090000003000003001eba0240000000014201010160000003009000000300000300"
      "1ea0308147cb96e92930b9a808680d2080000003008000001e04000000014401c07183120000012801add930e0c7a617"
      "a881ffc0d293808ff7a012c479888c8c6596e080");
  const QByteArray delta = QByteArray::fromHex("000000010201d00978836de7259556cbc1fb1494ad8d42ba1ba7b579d4");
  const CastMedia media{{96,72},8,420,QStringLiteral("709"),true};
  QWidget owner(nullptr, Qt::Tool | Qt::WindowDoesNotAcceptFocus);
  owner.setAttribute(Qt::WA_ShowWithoutActivating);
  owner.resize(320,240);
  owner.winId();
  CHECK(!owner.isVisible());
  CHECK(protect_cast_window(&owner));
  DWORD affinity{};
  CHECK(GetWindowDisplayAffinity(reinterpret_cast<HWND>(owner.winId()), &affinity));
  CHECK(affinity == WDA_EXCLUDEFROMCAPTURE);
  {
    QWidget canvas(&owner);
    canvas.setGeometry(-3200, -1600, 4096, 2304);
    const auto child = reinterpret_cast<HWND>(canvas.winId());
    CHECK(child != reinterpret_cast<HWND>(owner.winId()));
    CHECK(windows_cast::display_window(child) == reinterpret_cast<HWND>(owner.winId()));
    CHECK(!canvas.isVisible() && !owner.isVisible());
  }
  for (int round = 0; round != 3; ++round) {
    int first{}, failure{}, mapping{};
    auto surface = std::make_unique<QWidget>(&owner);
    surface->setGeometry(0,0,192,144);
    auto player = make_cast_player(surface.get(), media,
        {[&] { ++first; }, [&] { ++failure; }, [&](bool can_map) { mapping += can_map ? 100 : 1; }});
    CHECK(player && !surface->isVisible());
    player->mute(true);
    player->mapping(true);
    QElapsedTimer first_due;
    first_due.start();
    player->video(5000000, true, round == 1 ? QByteArray("invalid") : key);
    player->audio(5000000, QByteArray(1920, 0));
    player->video(5016667, false, delta);
    if (round == 0) {
      CHECK(pump([&] { return failure || first; }));
      CHECK(first == 1 && failure == 0 && mapping == 1);
      CHECK(first_due.elapsed() >= 245);  // No presentation ahead of audio preroll.
      // A standalone SSC1 player has no viewer or explicit layout.
      const auto child = reinterpret_cast<HWND>(surface->winId());
      const auto fit = CastViewLayout::fit(media.size, client_pixels(child));
      CHECK(player->native_viewport() == fit.viewport);
      CHECK(fit.valid() && player->applied_view_layout() == fit);
      surface->resize(200,150);
      player->audio(5020000, QByteArray(1920, 0));
      surface.reset();
      CHECK(player->native_viewport().isEmpty());
      CHECK(pump([&] { return failure; }));
      CHECK(failure == 1);
    } else if (round == 1) {
      CHECK(pump([&] { return failure; }));
      CHECK(failure == 1 && !first);
    }
    player.reset();
    QApplication::processEvents();
    if (round == 2) CHECK(!failure && !first);
    CHECK(!owner.isVisible());
  }
#ifdef HDRSHOT_CAST_MOONLIGHT
  CHECK(split_layout(owner, 30) == 0);
  CHECK(split_layout(owner, 60) == 0);
#endif
  return 0;
}

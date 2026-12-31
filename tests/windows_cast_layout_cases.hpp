#pragma once

// Shared by the two in-memory Player tests, after CHECK and wait_until.
namespace layout_cases {
struct Probe {
  std::atomic<bool> mismatch{}, block{}, waiting{};
  std::binary_semaphore resume{0};
  std::atomic<int> refreshes{}, misses{}, commits{}, concealed{}, empty{};
  std::atomic<Clock::rep> submitted_at{};
};

struct Layer {
  Probe& probe;
  const QSize source;
  const DWORD owner = GetCurrentThreadId();
  CastViewLayout current{};
  bool eligible{};

  void submitted() {
    eligible = true;
    probe.submitted_at = Clock::now().time_since_epoch().count();
  }
  bool compose(const CastViewLayout& requested, const windows_cast::PresentationGate& gate,
               CastViewLayout& applied) {
    CHECK(owner == GetCurrentThreadId() && eligible);
    applied = {};
    const QSize pixels = probe.mismatch ? QSize(320, 180) : QSize(640, 360);
    const auto next = requested == CastViewLayout{} ? CastViewLayout::fit(source, pixels)
                                                   : requested.for_viewport(pixels);
    if (!next.valid()) {
      ++probe.misses;
      return true;
    }
    CHECK(next.source == source);
    gate.draw_and_present([&] {
      if (probe.block.exchange(false)) {
        probe.waiting = true;
        CHECK(probe.resume.try_acquire_for(2s));
      }
    }, [&](auto admission) {
      CHECK(admission.owns_lock());
      admission.unlock();
      if (current != next) ++probe.commits;
      applied = current = next;
    });
    return true;
  }
  bool conceal() {
    CHECK(owner == GetCurrentThreadId());
    if (eligible) ++probe.concealed;
    eligible = false;
    current = {};
    return true;
  }
};

inline CastViewLayout zoom(QSize source, quint64 revision) {
  const auto layout = CastViewLayout::resolve(source, {640, 360}, 1., false, 1280. / source.width(),
                                             {static_cast<double>(revision), -36.}, 7, revision);
  CHECK(layout.valid());
  return layout;
}

enum class Case { delayed, future, future_reset, lost, reconnect, resync };

template<class Output, class Observer>
void run(const std::shared_ptr<Observer>& p, CastMedia tag, Case which) {
  auto& layer = p->layout;
  layer.mismatch = which == Case::delayed;
  layer.block = which == Case::lost;
  QWidget surface;
  const auto hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
  CHECK(IsWindow(hwnd) && !surface.isVisible());
  int first{};
  quint64 expected = tag.dynamic ? 1 : 0;
  CastPlaybackEvents events;
  events.first_frame = [&] {
    CHECK(GetCurrentThreadId() == p->gui && !tag.dynamic && ++first == 1);
  };
  events.first_frame_generation = [&](quint64 generation) {
    CHECK(GetCurrentThreadId() == p->gui && tag.dynamic && generation == expected && ++first == 1);
  };
  events.failed = [] { fail(__LINE__, "layout playback failed"); };
  events.failed_generation = [](quint64) { fail(__LINE__, "dynamic layout playback failed"); };
  const Audio::Driver muted = [](void*, const Audio::Pull&) -> bool {
    fail(__LINE__, "unexpected audio endpoint");
  };
  std::optional<std::chrono::milliseconds> lead;
  if (tag.moonlight) lead = 0ms;
  windows_cast::Player<Output> player(&surface, hwnd, tag, events, muted, lead);
  if (tag.dynamic) CHECK(player.set_playback_state({1, 0, 0, false, false}));
  auto wanted = zoom(tag.size, 1);
  const auto bound = [&] { return player.applied_view_layout() == wanted; };
  const auto move = [&] {
    wanted = zoom(tag.size, wanted.revision + 1);
    player.set_view_layout(wanted);
  };
  player.set_view_layout(wanted);
  CHECK(!player.applied_view_layout().valid() && !layer.commits && !first);
  const auto start = Clock::now();
  player.video(0, true, "key");
  if (layer.mismatch) {
    // Keep the physical extent wrong across a retry, without another GUI wake or packet.
    wait_until([&] { return layer.misses >= 2; }, true);
    QCoreApplication::processEvents();
    CHECK(p->submitted == 1 && !layer.commits && !first && !player.applied_view_layout().valid());
  }
  if (which == Case::lost) {
    wait_until([&] { return layer.waiting.load(); });
    CHECK(p->submitted == 1 && !layer.commits && !player.applied_view_layout().valid());
  } else {
    layer.mismatch = false;
    if (which == Case::delayed) wait_until([&] { return bound() && first; }, true);
    else wait_until(bound);
    // A second composition is a worker barrier. Keep reconnect and resync callbacks queued.
    move();
    wait_until(bound);
    CHECK(layer.commits == 2 && p->submitted == 1);
  }

  if (which == Case::lost || which == Case::reconnect) {
    CHECK(player.set_playback_state({2, 0, 0, false, true}));
    // Revoke while preparing the transform, just before final admission.
    if (which == Case::lost) layer.resume.release();
    wait_until([&] { return layer.concealed || p->destroyed; });
    if (which == Case::lost) CHECK(!layer.commits);
    expected = 3;
    CHECK(player.set_playback_state({3, 0, 0, false, false}));
    move();
    QCoreApplication::processEvents();
    CHECK(!first && !player.applied_view_layout().valid());
    player.video(1, true, "resume");
    wait_until([&] { return bound() && first; }, true);
    CHECK(p->submitted == 2);
  } else if (which == Case::resync) {
    // A PTS jump renews sync on both paths without changing generation. The first
    // new IDR produces no picture, so neither the old visual nor its callback is usable.
    player.video(3'000'000, true, "empty");
    move();
    wait_until([&] { return layer.empty && layer.concealed && !player.applied_view_layout().valid(); });
    QCoreApplication::processEvents();
    CHECK(!first && p->submitted == 1 && layer.commits == 2);
    player.video(3'000'001, true, "new picture");
    wait_until([&] { return bound() && first; }, true);
    player.video(6'000'000, true, "another sync");
    wait_until([&] { return p->submitted == 3 && bound(); });
    move();
    wait_until(bound);
  } else {
    wait_until([&] { return first == 1; }, true);
    if (which == Case::future || which == Case::future_reset) {
      const auto pts = std::chrono::duration_cast<std::chrono::microseconds>(
          Clock::now() - start + 500ms);
      player.video(pts.count(), false, "future");
      wait_until([&] { return player.playback_stats().decoded_pts_us == pts.count(); });
      for (int i = 0; i != 32; ++i) move();
      // Late GUI updates from an obsolete revision or a different viewer
      // cannot take ownership while the next packet is still pending.
      player.set_view_layout(zoom(tag.size, 1));
      auto other = zoom(tag.size, wanted.revision + 1);
      ++other.instance;
      player.set_view_layout(other);
      wait_until(bound);
      wait_until([&] { return player.playback_stats().selected_pts_us == 0; });
      CHECK(p->submitted == 1);
      if (which == Case::future_reset) {
        // Change sync underneath the pending frame, with no new decoded
        // picture. Neither the old front nor the staged frame can qualify.
        player.video(3'000'000, true, "empty");
        move();
        wait_until([&] { return layer.empty && layer.concealed && !player.applied_view_layout().valid(); });
        CHECK(p->submitted == 1 && first == 1);
        player.video(3'000'001, true, "resume");
        wait_until([&] { return bound() && p->submitted == 2; }, true);
        wait_until([&] { return player.playback_stats().selected_pts_us == 3'000'001; });
      } else {
        wait_until([&] { return p->submitted == 2; });
        CHECK(Clock::time_point(Clock::duration(layer.submitted_at.load())) >= start + pts);
        wait_until([&] { return player.playback_stats().selected_pts_us == pts.count(); });
      }
    } else {
      // Eight separately observed moves cannot be serviced by eight media refreshes.
      // Permit the normal monitor poll, even if a timer fires during the burst.
      const auto refreshes = layer.refreshes.load();
      for (int i = 0; i != 8; ++i) {
        for (int j = 0; j != 16; ++j) move();
        wait_until(bound);
      }
      CHECK(layer.refreshes - refreshes < 8 && p->submitted == 1);
    }
  }
  QCoreApplication::processEvents();
  CHECK(first == 1 && bound());
  player.retire([p] { ++p->released; });
  wait_until([&] { return p->released == 1; });
  CHECK(DestroyWindow(hwnd) && !surface.isVisible());
}
}  // namespace layout_cases

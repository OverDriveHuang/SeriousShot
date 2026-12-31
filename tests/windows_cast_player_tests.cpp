#include "platform/windows/windows_cast_queue.hpp"
#include "platform/windows/windows_cast_playback.hpp"
#include "platform/windows/windows_cast_video.hpp"
#include "ui/qt/cast_player.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::cerr << __LINE__ << ": " #x "\n"; return 1; } } while (false)

namespace {
using namespace std::chrono_literals;
using hdrshot::windows_cast::Audio;
using Playback = hdrshot::windows_cast::Playback;

// Keep copies of the real epoch-bound callbacks. The driver touches no
// endpoint, and the test advances the common clock only between pulls.
struct MemoryPlayback {
  Audio::Clock::time_point now{Audio::Clock::time_point{} + 1h};
  std::array<std::promise<Audio::Pull>, 2> drivers;
  std::atomic<unsigned> starts{};
  Audio audio{[this](HANDLE stop, const Audio::Pull& pull) {
                const auto index = starts++;
                if (index >= drivers.size()) return false;
                drivers[index].set_value(pull);
                return WaitForSingleObject(stop, 3000) == WAIT_OBJECT_0;
              }, [this] { return now; }};
  ~MemoryPlayback() {
    if (auto worker = audio.retire(); worker.joinable()) worker.join();
  }
  Audio::Pull driver(unsigned index) {
    auto ready = drivers.at(index).get_future();
    return ready.wait_for(2s) == std::future_status::ready ? ready.get() : Audio::Pull{};
  }
  static bool read(const Audio::Pull& pull, char mark) {
    QByteArray bytes(1920, '?');
    return pull && pull(bytes.data(), 480) == (mark ? 480u : 0u) && bytes == QByteArray(1920, mark);
  }
};

int playback_boundaries() {
  using Change = Playback::Change;
  enum class Cut { continuous, disabled, skipped, equal_pts, paused, generation, muted, crossing, not_decoded };
  for (auto cut : {Cut::continuous, Cut::disabled, Cut::skipped, Cut::equal_pts, Cut::paused,
                   Cut::generation, Cut::muted, Cut::crossing, Cut::not_decoded}) {
    MemoryPlayback output;
    auto& audio = output.audio;
    Playback track({{1920, 1080}, 8, 420, "709", false, true, true});
    const auto start = output.now;
    const auto apply = [&](hdrshot::CastPlaybackState state) { return track.apply(state, &audio); };
    const auto send = [&](qint64 pts, char mark) {
      if (!track.allow_audio(pts, 1920) || !audio.push(pts, QByteArray(1920, mark))) return false;
      track.queue.audio_received(pts, 480, output.now);
      return true;
    };
    CHECK(apply({1, 1, 0, true, false}) == Change::generation);
    CHECK(track.video(0, true, "IDR", start));
    audio.schedule(0, track.queue.anchor());
    CHECK(track.queue.pop().pts == 0);
    if (cut != Cut::not_decoded) {
      CHECK(track.queue.decoded_due(0, start) == start + 250ms);
      audio.decoded(0, track.queue.anchor());
    }
    // A late video lane may rebase after 250 ms unless audio is current.
    // A retained cut must leave this queue evidence in place too.
    CHECK(track.video(10000, false, "late", start + 500ms));
    CHECK(track.queue.pop().pts == 10000);
    output.now = start + 740ms;
    CHECK(send(500000, 'a'));
    const auto first = output.driver(0);
    CHECK(output.read(first, 0));  // Establish the cursor just before PCM.
    if (cut == Cut::muted) audio.mute(true);
    const bool reset = cut == Cut::generation || cut == Cut::paused;
    const hdrshot::CastPlaybackState next{
        reset ? 2u : 1u, cut == Cut::skipped ? 3u : 2u,
        cut == Cut::equal_pts ? 0 : cut == Cut::crossing ? 509999 : 510000,
        cut != Cut::disabled, cut == Cut::paused};
    CHECK(apply(next) == (reset ? Change::generation : Change::mix));
    CHECK(apply(next) == Change::none);
    CHECK(apply({1, 1, 900000, true, false}) == Change::invalid);
    CHECK(track.state == next);
    output.now = start + 750ms;
    if (cut == Cut::continuous) {
      CHECK(!track.allow_audio(509999, 1920));
      CHECK(track.video(20000, false, "later", output.now));
      CHECK(track.queue.clock_pts() == 0 && track.queue.anchor() == start + 250ms);
      CHECK(send(510000, 'b'));
      CHECK(apply({1, 3, 520000, true, false}) == Change::mix);
      CHECK(apply({1, 2, 999999, true, false}) == Change::invalid);
      CHECK(!track.allow_audio(519999, 4) && send(520000, 'c'));
      for (char mark : {'a', 'b', 'c'}) {
        CHECK(output.read(first, mark));
        output.now += 10ms;
      }
      CHECK(output.starts == 1);
    } else {
      if (cut == Cut::muted) audio.mute(false);
      CHECK(output.read(first, 0));
      if (reset) {
        CHECK(track.queue.clock_pts() == -1 && !track.allow_audio(510000, 4));
      } else if (cut == Cut::disabled) {
        CHECK(!track.allow_audio(510000, 4));
        CHECK(apply({1, 3, 520000, true, false}) == Change::mix);
        CHECK(send(520000, 'c'));
        const auto second = output.driver(1);
        CHECK(output.read(first, 0) && output.read(second, 0));
        output.now += 10ms;
        CHECK(output.read(second, 0));
        output.now += 10ms;
        CHECK(output.read(second, 'c'));
      } else {
        CHECK(track.video(20000, false, "later", output.now));
        CHECK(track.queue.clock_pts() == 20000);
      }
    }
  }
  return 0;
}
}  // namespace

int main() {
  using namespace std::chrono_literals;
  using Queue = hdrshot::windows_cast::VideoQueue;
  CHECK(playback_boundaries() == 0);
  CHECK(!hdrshot::make_cast_player(nullptr, {}, {}));
  CHECK(!hdrshot::protect_cast_window(nullptr));
  using hdrshot::windows_cast::apply_mapping;
  CHECK(apply_mapping(true));
  CHECK(!apply_mapping(false) && !apply_mapping(true, false));
  CHECK(apply_mapping(true, true));
  Queue q;
  const auto t = Queue::Clock::now();
  constexpr qint64 start = 45000000000;
  {
    using Track = hdrshot::windows_cast::Playback;
    using Change = Track::Change;
    Track track({{1920, 1080}, 8, 420, "709", false, true, true});
    CHECK(!track.video(0, true, "old", t));
    CHECK(track.apply({1, 0, 1, false, false}) == Change::invalid);
    CHECK(track.apply({1, 0, 0, false, false}) == Change::generation);
    CHECK(!track.allow_audio(0, 1920));
    CHECK(!track.video(0, false, "no sync", t));
    CHECK(track.video(0, true, "start", t));
    CHECK(track.snapshot().pending == 1 && track.snapshot().received_pts_us == 0);
    CHECK(track.apply({1, 1, 50000, true, false}) == Change::mix);
    CHECK(track.snapshot().pending == 1 && track.queue.anchor() == t + 250ms);
    CHECK(!track.allow_audio(49999, 4) && track.allow_audio(50000, 3840));
    CHECK(!track.allow_audio(50000, 3844));
    CHECK(track.apply({1, 2, 60000, false, false}) == Change::mix);
    CHECK(track.apply({1, 1, 50000, true, false}) == Change::invalid);
    CHECK(!track.allow_audio(60000, 4) && track.snapshot().pending == 1);
    CHECK(track.apply({2, 2, 60000, false, true}) == Change::generation);
    CHECK(!track.active(1) && !track.active(2) && track.snapshot().pending == 0);
    CHECK(track.snapshot().received_pts_us == -1 && track.snapshot().decoded_pts_us == -1);
    CHECK(!track.video(90000, true, "paused", t));
    CHECK(track.apply({3, 2, 60000, true, false}) == Change::invalid);
    CHECK(track.apply({3, 2, 70000, false, false}) == Change::invalid);
    CHECK(track.apply({3, 3, 59999, true, false}) == Change::invalid);
    CHECK(track.state.generation == 2 && track.state.suspended);
    CHECK(track.apply({3, 3, 90000, true, false}) == Change::generation);
    CHECK(!track.active(1) && track.active(3));
    CHECK(!track.allow_audio(90000, 1920));
    CHECK(!track.video(0, true, "previous IDR", t));
    CHECK(!track.video(90000, false, "orphan", t));
    CHECK(track.video(90000, true, "resume", t));
    for (int i = 1; i != 100; ++i)
      CHECK(track.video(90000 + i * 10000, false, "overload", t));
    CHECK(track.snapshot().resyncs == 1 && track.snapshot().pending == 0);
    CHECK(track.video(1090000, true, "refresh", t + 1s) && track.snapshot().pending == 1);
    CHECK(track.apply({2, 4, 90000, true, false}) == Change::invalid);
    Track legacy({{1920, 1080}, 8, 444, "p3", true});
    CHECK(legacy.apply({1, 1, 0, true, false}) == Change::invalid);
    CHECK(legacy.allow_audio(0, 24576));
    CHECK(legacy.video(0, true, "legacy", t) && legacy.allow_audio(0, 24576));
  }
  {
    using Track = hdrshot::windows_cast::Playback;
    using Change = Track::Change;
    using hdrshot::windows_cast::PresentationGate;
    Track track({{3840, 2160}, 10, 420, "pq", true, true, true});
    CHECK(track.apply({1, 1, 0, true, false}) == Change::generation);
    CHECK(track.video(0, true, "IDR", t));
    track.stats.selected_pts_us = track.queue.pop().pts;
    std::mutex mutex;
    bool stopping{}, unlocked{}, admitted{};
    int submitted{};
    auto submit = [&](PresentationGate::Admission admission) {
      admitted = admission.owns_lock();
      ++submitted;
      // A competing GUI update must not fit between validation and submission.
      std::thread competitor([&] {
        std::unique_lock lock(mutex, std::try_to_lock);
        unlocked = lock.owns_lock();
      });
      competitor.join();
    };
    const PresentationGate first{mutex, [&] { return !stopping && track.can_present(1); }};
    CHECK(first.draw_and_present([] {}, submit));
    CHECK(submitted == 1 && admitted && !unlocked);
    // Model a GUI transition while the worker is drawing into its back buffer.
    Change change{};
    CHECK(!first.draw_and_present([&] {
      std::lock_guard lock(mutex);
      change = track.apply({2, 1, 0, true, true});
    }, submit));
    CHECK(change == Change::generation && submitted == 1);
    CHECK(track.apply({3, 1, 0, true, false}) == Change::generation);
    CHECK(!track.allow_audio(100000, 1920));
    CHECK(track.video(100000, true, "new IDR", t));
    CHECK(!track.allow_audio(99999, 1920) && track.allow_audio(100000, 1920));
    track.stats.selected_pts_us = track.queue.pop().pts;
    CHECK(!first.draw_and_present([] {}, submit) && submitted == 1);
    const PresentationGate resumed{mutex, [&] { return !stopping && track.can_present(3); }};
    CHECK(resumed.draw_and_present([&] {
      std::lock_guard lock(mutex);
      change = track.apply({3, 2, 110000, false, false});
    }, submit));
    CHECK(change == Change::mix && submitted == 2 && admitted && !unlocked);
    CHECK(!resumed.draw_and_present([&] {
      std::lock_guard lock(mutex);
      stopping = true;
    }, submit));
    CHECK(submitted == 2);
  }
  for (int fps : {60, 120}) {
    Queue buffered(true);
    for (int i = 0; i < fps * 2 / 5; ++i) {
      const auto offset = std::chrono::microseconds(i * 1000000LL / fps);
      CHECK(buffered.push(start + offset.count(), !i, "frame", t + offset));
      CHECK(buffered.sync_pts() == start && buffered.anchor() == t + 250ms);
    }
    CHECK(!buffered.decoded_due(start - 1, t));
    for (int i = 0; i < fps * 2 / 5; ++i) {
      const auto frame = buffered.pop();
      CHECK(buffered.decoded_due(frame.pts, t) == frame.due);
      CHECK(frame.due == t + 250ms + std::chrono::microseconds(i * 1000000LL / fps));
    }
    CHECK(buffered.empty());
  }
  Queue quiet(true);
  CHECK(quiet.push(start, true, "first", t));
  CHECK(quiet.pop().key);
  CHECK(quiet.push(start + 500000, false, "refresh", t + 500ms));
  CHECK(quiet.decoded_due(start, t + 500ms) == t + 500ms);
  CHECK(quiet.anchor() == t + 500ms && quiet.pop().due == t + 1s);
  quiet.reset();
  CHECK(!quiet.decoded_due(start, t + 1500ms));
  CHECK(quiet.push(start + 2000000, true, "resume", t + 30s));
  CHECK(quiet.decoded_due(start + 2000000, t + 30s) == t + 30s + 250ms);
  for (bool audio : {false, true}) {
    // MFT accepts the new input but returns the frame two refreshes behind.
    // If the 1 s startup shift leaks into the arrival predictor, input #3
    // changes the sync group, dropping the next two outputs and queued PCM.
    Queue sparse(audio);
    for (int i = 0; i < 12; ++i) {
      const auto now = t + i * 500ms;
      const auto pts = start + i * 500000LL;
      CHECK(sparse.push(pts, i % 2 == 0, "refresh", now));
      CHECK(sparse.sync_pts() == start && sparse.pop().pts == pts);
      if (i >= 2) {
        CHECK(sparse.decoded_due(pts - 1000000, now) == now);
        CHECK(sparse.anchor() == t + 1s);
      }
    }
    // The sender resumes motion. Up to 120 frames can now arrive while
    // the renderer waits for the first fast frame's delayed presentation.
    constexpr auto transition = 5500ms;
    for (int i = 1; i <= 120; ++i) {
      const auto offset = std::chrono::microseconds(i * 1000000LL / 120);
      CHECK(sparse.push(start + 5500000 + offset.count(), false, "fast", t + transition + offset));
      CHECK(sparse.sync_pts() == start);
    }
    CHECK(sparse.pop().due == t + transition + 1s + 8333us);
    CHECK(sparse.push(start + 7200000, false, "overload", t + 7200ms));
    CHECK(!sparse.synced() && sparse.empty());
    CHECK(sparse.push(start + 7500000, true, "recover", t + 7500ms));
    CHECK(sparse.sync_pts() == start + 7500000);
    CHECK(sparse.pop().due == t + 7500ms + (audio ? 250ms : 0ms));
  }
  Queue stalled(true);
  for (int i = 0; i <= 3; ++i) {
    CHECK(stalled.push(start + i * 500000LL, !i, "held", t + i * 500ms));
    CHECK(stalled.pop().key == !i);
  }
  CHECK(!stalled.decoded_due(start, t + 1550ms));
  CHECK(stalled.anchor() == t + Queue::max_start);
  CHECK(stalled.decoded_due(start + 500000, t + 1550ms) == t + 1750ms);
  CHECK(!stalled.decoded_due(start + 1000000, t + 2500ms));
  // A single late packet is ambiguous. Only a sustained clock pause should
  // re-anchor. Outputs from the previous group cannot reopen audio.
  CHECK(stalled.push(start + 2000000, true, "restart", t + 3s));
  CHECK(stalled.sync_pts() == start && stalled.pop().due == t + 3250ms);
  CHECK(stalled.push(start + 2250000, false, "confirmed", t + 3250ms));
  CHECK(stalled.sync_pts() == start + 2250000);
  CHECK(!stalled.decoded_due(start + 1500000, t + 3s));
  CHECK(stalled.decoded_due(stalled.pop().pts, t + 3250ms) == t + 3500ms);
  for (bool audio : {false, true}) {
    const auto lead = audio ? 250ms : 0ms;
    Queue recovering(audio);
    CHECK(recovering.push(start, true, "first", t));
    CHECK(recovering.decoded_due(recovering.pop().pts, t) == t + lead);
    // Even when the overflowing packet is itself an IDR, reject both old
    // queued pictures and any delayed transform output from before the gap.
    CHECK(recovering.push(start + 10000, false, "pending", t + 10ms));
    CHECK(recovering.push(start + 800000, true, "idr", t + 800ms));
    CHECK(recovering.clock_pts() == start && recovering.sync_pts() == start + 800000);
    CHECK(!recovering.decoded_due(start + 10000, t + 800ms));
    CHECK(recovering.pop().due == t + 800ms + lead && recovering.empty());
    // A hole followed by a run of late inter pictures must not move time
    // if the audio track is actually keeping up with the original clock.
    for (int i = 0; i <= 4; ++i) {
      const auto wall = t + 1500ms + 100ms * i;
      if (audio) recovering.audio_received(start + 1500000 + i * 100000, 480, wall);
      const auto pts = start + 1000000 + i * 100000;
      CHECK(recovering.push(pts, false, "late", wall));
      recovering.pop();
    }
    CHECK(recovering.clock_pts() == (audio ? start : start + 1300000));
    CHECK(recovering.push(start + 5000000, true, "jump", t + 2s));
    CHECK(recovering.clock_pts() == start + 5000000 && recovering.pop().due == t + 2s + lead);
    CHECK(!recovering.decoded_due(start + 1400000, t + 2s));
    recovering.reset();
    CHECK(recovering.clock_pts() < 0 && !recovering.synced() && recovering.empty());
    CHECK(!recovering.decoded_due(start + 5000000, t + 2s));
  }
  Queue long_run(true);
  CHECK(long_run.push(start, true, "start", t));
  CHECK(long_run.decoded_due(long_run.pop().pts, t) == t + 250ms);
  CHECK(long_run.push(start + 3600000000LL, true, "hour", t + 1h));
  CHECK(long_run.clock_pts() == start && long_run.pop().due == t + 1h + 250ms);
  long_run.audio_received(Queue::max_pts, 480, t + 1h);
  CHECK(long_run.push(Queue::max_pts, true, "extreme", t + 1h));
  CHECK(long_run.pop().due == t + 1h + 250ms);
  CHECK(!q.push(-1, true, "a", t));
  CHECK(!q.push(1, true, {}, t));
  CHECK(q.push(start, false, "p", t) && q.empty() && !q.synced());
  CHECK(q.push(start + 1, true, "key", t) && q.synced() && q.due() == t);
  CHECK(q.sync_pts() == start + 1);
  CHECK(!q.push(start + 1, false, "duplicate", t));
  CHECK(!q.push(start - 100, false, "backwards", t));
  CHECK(q.push(start + 20001, false, "next", t));
  CHECK(q.pop().bytes == "key" && q.due() == t + 20ms);
  CHECK(!q.pop().key && q.empty());
  CHECK(q.push(start + 2000000, false, "after pause", t + 1s));
  CHECK(q.pop().due == t + 1s);
  for (int i = 1; i <= int(Queue::max_frames) + 1; ++i) CHECK(q.push(start + 2000000 + i, false, "p", t + 1s));
  CHECK(!q.synced() && q.empty());
  CHECK(q.sync_pts() == -1);
  CHECK(q.push(start + 2100000, false, "p", t + 1s) && q.empty());
  CHECK(q.push(start + 2200000, true, "idr", t + 1s) && q.synced());
  CHECK(q.push(start + 3000000, true, "idr2", t + 2s));
  CHECK(q.pop().bytes == "idr2" && q.empty());
  // The UI may receive a burst while the display pipeline is being created.
  Queue cold(true);
  for (int i = 0; i < 84; ++i) {
    const auto offset = std::chrono::microseconds(i * 1000000LL / 120);
    CHECK(cold.push(start + offset.count(), !i, "video", t + offset));
  }
  CHECK(cold.sync_pts() == start && cold.pop().pts == start);
  CHECK(cold.decoded_due(start, t + 700ms) == t + 700ms);
  CHECK(cold.push(start + 700000, false, "video", t + 700ms));
  CHECK(cold.sync_pts() == start);
  CHECK(!q.push(Queue::max_pts + 1, true, "a", t));
  CHECK(!q.push(Queue::max_pts, true, QByteArray(Queue::max_access_unit + 1, 0), t));
  return 0;
}

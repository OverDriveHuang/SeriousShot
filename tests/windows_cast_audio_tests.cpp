#include "platform/windows/windows_cast_audio.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <stdexcept>
#include <thread>

namespace {
using hdrshot::windows_cast::Audio;

void require(bool ok, const char* what) {
  if (!ok) throw std::runtime_error(what);
}

template<class Check>
void wait_for_condition(Check check, const char* what) {
  using namespace std::chrono_literals;
  const auto deadline = Audio::Clock::now() + 2s;
  while (!check()) {
    require(Audio::Clock::now() < deadline, what);
    std::this_thread::sleep_for(1ms);
  }
}

QByteArray pcm(unsigned n, int left = -301, int right = 302) {
  QByteArray bytes;
  for (unsigned i = 0; i < n; ++i) {
    for (auto sample : {left, right}) {
      const auto value = static_cast<std::uint16_t>(sample);
      bytes.append(char(value & 255));
      bytes.append(char(value >> 8));
    }
  }
  return bytes;
}

struct Pulse {
  HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  Pulse() { require(handle != nullptr, "create event"); }
  ~Pulse() { CloseHandle(handle); }
  void signal() { require(SetEvent(handle) != FALSE, "signal"); }
  void wait() { require(WaitForSingleObject(handle, 2000) == WAIT_OBJECT_0, "timed out"); }
};

// No device creation. Each wake explicitly pulls a known number of frames.
struct OutputState {
  Pulse wake, rendered;
  std::atomic<unsigned> started{}, closed{};
  unsigned requested{}, copied{};
  std::array<char, 5760 * 4> bytes{};

  bool run(HANDLE stop, const Audio::Pull& pull) {
    ++started;
    HANDLE events[]{stop, wake.handle};
    for (;;) {
      const auto signal = WaitForMultipleObjects(2, events, FALSE, 3000);
      if (signal == WAIT_OBJECT_0) {
        ++closed;
        return true;
      }
      if (signal != WAIT_OBJECT_0 + 1) return false;
      copied = pull(bytes.data(), requested);
      rendered.signal();
    }
  }

  QByteArray read(unsigned n, unsigned expected) {
    require(n && n <= bytes.size() / 4, "test size");
    requested = n;
    wake.signal();
    rendered.wait();
    require(copied == expected, "read count");
    return QByteArray(bytes.data(), n * 4);
  }
};

// A driver can finish after its GUI owner. Keep even the error paths safe
// if an assertion unwinds while the output thread is still retiring.
struct Output {
  std::shared_ptr<OutputState> state = std::make_shared<OutputState>();
  std::atomic<unsigned>& started = state->started;
  std::atomic<unsigned>& closed = state->closed;

  Audio::Driver driver() const {
    return [s = state](HANDLE stop, const Audio::Pull& pull) { return s->run(stop, pull); };
  }
  QByteArray read(unsigned n, unsigned expected) { return state->read(n, expected); }
  void wait_closed(unsigned count) const {
    wait_for_condition([&] { return closed == count; }, "output did not retire within two seconds");
    require(started == count, "unexpected output instance");
  }
};

void mute_and_lifecycle() {
  Output sink;
  {
    Audio audio(sink.driver());
    require(audio.healthy() && !sink.started, "constructor opened device");
    audio.mute(true);
    for (int i = 0; i < 1000; ++i) require(audio.push(i * 10'000, pcm(480)), "silent validation");
    require(!sink.started && audio.healthy(), "silent player opened device");
    audio.mute(false);
    require(!sink.started, "unmute opened device before media");
    const auto first = pcm(480, 101, 102);
    require(audio.push(10'000'000, first) && sink.read(240, 240) == first.left(960), "stereo");
    audio.mute(true);
    audio.mute(true);
    sink.wait_closed(1);
    require(audio.push(10'010'000, pcm(480)) && sink.started == 1, "device reopened while muted");
    audio.mute(false);
    require(!audio.push(10'010'000, pcm(480)), "old muted packet replayed");
    const auto newer = pcm(480, 421, -120);
    require(audio.push(10'080'000, newer) && sink.read(480, 480) == newer,
            "unmute played stale buffer or silence");
  }
  sink.wait_closed(2);
}

void frames_and_gaps() {
  Output sink;
  Audio audio(sink.driver());
  require(!audio.push(-1, pcm(1)) && !audio.push(0, {}) &&
          !audio.push(0, QByteArray(3, 'x')) && !audio.push(0, pcm(5761)), "invalid input");
  require(!sink.started, "malformed media started driver");
  const auto block = pcm(480);
  require(audio.push(0, block), "initial block");
  require(!audio.push(0, block) && !audio.push(9990, block.left(3)), "duplicate or malformed");
  require(sink.read(960, 480) == block + pcm(480, 0, 0), "underrun");
  require(audio.push(20'000, block) && sink.read(480, 480) == block, "double-counted underrun");
  require(audio.push(40'000, block) && sink.read(960, 960) == pcm(480, 0, 0) + block, "gap");
  for (int i = 0; i < 13; ++i) require(audio.push(50'000 + i * 10'000, pcm(480, i, -i)), "queue");
  for (int i = 1; i <= 12; ++i) require(sink.read(480, 480) == pcm(480, i, -i), "wrap or bound");
  require(audio.push(180'000, block) && audio.push(2'000'000, pcm(120, 1, -1)), "restart");
  require(sink.read(120, 120) == pcm(120, 1, -1), "stale samples after long gap");
  for (int i = 0; i < 200; ++i)
    require(audio.push(2'002'500 + i * 1'000'000LL / 48000, pcm(1)), "rounding");
  require(sink.read(200, 200) == pcm(200), "cumulative drift");
}

struct Playout {
  using Clock = std::chrono::steady_clock;
  static constexpr qint64 origin = 45'000'000'000LL;
  static constexpr int lead = 250;
  std::shared_ptr<std::atomic<int>> clock_ms = std::make_shared<std::atomic<int>>(0);
  std::atomic<int>& elapsed_ms = *clock_ms;
  Output sink;
  Audio audio{sink.driver(), [ms = clock_ms] { return instant(ms->load()); }};

  static Clock::time_point instant(int ms) {
    return Clock::time_point{} + std::chrono::hours(1) + std::chrono::milliseconds(ms);
  }
  Clock::time_point now() const { return instant(elapsed_ms.load()); }
  Playout() { audio.schedule(origin, now() + std::chrono::milliseconds(lead)); }
  void send(int ms, const QByteArray& samples) {
    require(audio.push(origin + ms * 1000LL, samples), "scheduled audio rejected");
  }
};

// Each 10 ms block has a distinct stereo signature. After one input fails,
// the other still carries the same waveform and must not be silenced.
QByteArray waveform(int block, bool lose_mic) {
  const int system = 1000 + block;
  const int mic = lose_mic && block >= 50 ? 0 : 240;
  return pcm(240, system + mic, -system + mic) + pcm(240, -system + mic, system + mic);
}

void callback_jitter(int source_rate, int source_frames, bool lose_mic) {
  // Model the boundary after conversion to 48 kHz stereo. A 1024-frame
  // callback at 8 kHz completes 12 or 13 ten-ms packets on successive pulls.
  const auto arrival_ms = [=](int block) {
    const int samples = (block + 1) * (source_rate / 100);
    const int callback = (samples + source_frames - 1) / source_frames;
    const int jitter = 20 + (callback % 3) * 20;
    if (lose_mic && block >= 50) return block * 10 + 180 + jitter;
    return callback * source_frames * 1000 / source_rate + jitter;
  };
  Playout p;
  const auto silent = pcm(480, 0, 0);
  constexpr int blocks = 150;
  int sent{};
  for (int ms = 0; ms < p.lead + blocks * 10; ms += 10) {
    p.elapsed_ms = ms;
    while (sent < blocks && arrival_ms(sent) <= ms) {
      p.send(sent * 10, waveform(sent, lose_mic));
      ++sent;
    }
    if (ms == p.lead - 10) {
      require(sent >= 10, "expected PCM before first video decode");
      p.audio.decoded(p.origin);
    }
    if (ms < p.lead) {
      if (sent) require(p.sink.read(480, 0) == silent, "audio escaped preroll");
      continue;
    }
    const int block = (ms - p.lead) / 10;
    require(p.sink.read(480, 480) == waveform(block, lose_mic), "callback waveform or timing changed");
  }
  require(sent == blocks && p.sink.started == 1 && !p.sink.closed && p.audio.healthy(),
          "playback interrupted during callback jitter");
}

void scheduled_late_audio() {
  const auto silent = pcm(480, 0, 0);
  {
    Playout pending;
    pending.send(0, waveform(0, false));
    pending.elapsed_ms = pending.lead;
    require(pending.sink.read(480, 0) == silent, "audio before first decoded frame");
  }
  Playout p;
  p.send(0, waveform(0, false));
  p.send(30, waveform(3, false));
  p.audio.decoded(p.origin);
  p.elapsed_ms = p.lead;
  require(p.sink.read(480, 480) == waveform(0, false), "lost first buffered PCM");
  p.elapsed_ms = p.lead + 10;
  require(p.sink.read(480, 0) == silent, "missing interval not padded");
  p.elapsed_ms = p.lead + 20;
  p.send(0, pcm(480, 900, 900));  // Fully behind the playout cursor.
  p.send(15, pcm(240, 800, 800) + waveform(2, false));
  require(p.sink.read(480, 480) == waveform(2, false), "late prefix not trimmed");
  p.elapsed_ms = p.lead + 30;
  require(p.sink.read(480, 480) == waveform(3, false), "late data flushed queued PCM");
  require(p.sink.started == 1 && !p.sink.closed, "late data restarted the driver");
}

void timed_mute_and_stop() {
  using namespace std::chrono_literals;
  Output sink;
  auto ms = std::make_shared<std::atomic<int>>(0);
  {
    Audio audio(sink.driver(), [ms] { return Playout::instant(ms->load()); });
    audio.schedule(0, Playout::instant(0) + 250ms);
    require(audio.push(0, waveform(0, false)), "start timed sound");
    audio.decoded(0);
    *ms = 250;
    require(sink.read(480, 480) == waveform(0, false), "initial timed samples");
    require(audio.push(10000, waveform(1, false)), "pending audio");
    audio.mute(true);
    sink.wait_closed(1);
    *ms += 1000;
    require(audio.push(1000000, waveform(100, false)), "drop muted sound");
    require(sink.started == 1, "muted audio reopened output");
    audio.mute(false);
    require(audio.push(1010000, waveform(101, false)), "unmute current sound");
    require(sink.read(480, 0) == pcm(480, 0, 0), "muted samples leaked");
    *ms += 10;
    require(sink.read(480, 480) == waveform(101, false), "unmute shifted clock");
    require(audio.push(1020000, waveform(102, false)), "pending on stop");
  }
  sink.wait_closed(2);
}

void sparse_video_startup() {
  // With two retained 500 ms pictures, the first output can be a second late.
  // Deliver PCM in 100 ms bursts, including one burst ahead of that output.
  Playout p;
  for (int ms = 0; ms < 4000; ms += 10) {
    p.elapsed_ms = ms;
    if (ms == 1000) {
      p.send(2000, pcm(480, 12, 12));  // Outside the pending group's storage.
      p.audio.decoded(p.origin, p.now());
    }
    if (ms % 100 == 0) {
      QByteArray batch;
      for (int i = 0; i < 10; ++i) batch += waveform(ms / 10 + i, false);
      p.send(ms, batch);
    }
    if (ms < 1000) {
      require(p.sink.read(480, 0) == pcm(480, 0, 0), "sound before sparse video");
    } else {
      require(p.sink.read(480, 480) == waveform((ms - 1000) / 10, false),
              "sparse video lost continuous audio");
    }
  }
  require(p.sink.started == 1 && !p.sink.closed, "sparse video reset the audio driver");
}

void before_first_key() {
  using namespace std::chrono_literals;
  const auto now = Playout::instant(0);
  auto ms = std::make_shared<std::atomic<int>>(0);
  Output sink;
  Audio audio(sink.driver(), [ms] { return Playout::instant(ms->load()); });
  audio.schedule(-1, {});
  const auto burst = pcm(6144, 104, -105);
  require(audio.push(Playout::origin, burst), "128 ms burst before video");
  require(sink.started == 0, "voice before key");
  audio.schedule(Playout::origin, now + 250ms);
  *ms = 250;
  require(sink.read(480, 0) == pcm(480, 0, 0), "audio before picture");
  *ms = 410;
  audio.decoded(Playout::origin, now + 410ms);
  require(sink.read(4800, 4800) == burst.left(4800 * 4), "first 100ms after slow decode");
  *ms = 510;
  require(sink.read(1344, 1344) == burst.mid(4800 * 4), "remaining 28ms after slow decode");
  require(!audio.push(Playout::origin + 128000, pcm(12001)), "oversized timed burst");
}

void replace_mix() {
  Output sink;
  auto ms = std::make_shared<std::atomic<int>>(0);
  Audio audio(sink.driver(), [ms] { return Playout::instant(ms->load()); });
  audio.schedule(0, Playout::instant(0));
  audio.decoded(0);
  require(audio.push(0, pcm(960, 100, -100)), "initial audio");
  require(sink.read(480, 480) == pcm(480, 100, -100), "initial mix");
  *ms += 10;
  audio.clear_mix(false);
  sink.wait_closed(1);
  require(audio.push(20000, pcm(480, 150, -150)), "second mix");
  require(sink.read(480, 0) == pcm(480, 0, 0), "old mix replayed");
  *ms += 10;
  require(sink.read(480, 480) == pcm(480, 150, -150), "new mix changed clock");
  audio.mute(true);
  audio.clear_mix(true);
  audio.schedule(30000, Playout::instant(ms->load()));
  audio.decoded(30000);
  require(audio.push(30000, pcm(480)) && sink.started == 2, "generation reset local mute");
}

enum class Retire { mute, mix, generation, destroy };

// Keep both the driver and the old pull callable alive past stop. The owner
// alone can release the driver. Its timeout turns a synchronous join into a
// deterministic test failure instead of wedging the test process.
struct SlowOutput {
  Pulse started, stopping, release, retired;
  Audio::Pull late;
  Output replacement;
  std::atomic<unsigned> starts{};
  bool initial{}, before{}, after{}, timed_out{};

  bool run(HANDLE stop, const Audio::Pull& pull) {
    if (++starts != 1) return replacement.state->run(stop, pull);
    late = pull;
    std::array<char, 480 * 4> bytes{};
    const auto zero = [&] {
      bytes.fill(0x5a);
      return pull(bytes.data(), 480) == 0 &&
             std::all_of(bytes.begin(), bytes.end(), [](char c) { return c == 0; });
    };
    initial = pull(bytes.data(), 480) == 480 && QByteArray(bytes.data(), 1920) == pcm(480, 11, 12);
    started.signal();
    if (WaitForSingleObject(stop, 2000) != WAIT_OBJECT_0) return false;
    before = zero();
    stopping.signal();
    timed_out = WaitForSingleObject(release.handle, 1000) != WAIT_OBJECT_0;
    after = zero();
    retired.signal();
    return false;  // Stop/Reset failed after revocation. This failure is stale.
  }
};

bool retired_driver_failure(Retire action, const char* name) {
  using namespace std::chrono_literals;
  auto driver = std::make_shared<SlowOutput>();
  const auto now = Playout::instant(0);
  auto audio = std::make_unique<Audio>(
      [driver](HANDLE stop, const Audio::Pull& pull) { return driver->run(stop, pull); },
      [now] { return now; });
  audio->schedule(0, now);
  audio->decoded(0);
  require(audio->push(0, pcm(1440, 11, 12)), "original driver");
  driver->started.wait();
  require(driver->initial, "missing original waveform");

  const bool generation = action == Retire::generation;
  const auto start = Audio::Clock::now();
  if (action == Retire::destroy) audio.reset();
  else if (action == Retire::mute) audio->mute(true);
  else audio->clear_mix(generation);
  const auto elapsed = Audio::Clock::now() - start;
  driver->stopping.wait();
  const qint64 pts = generation ? 500000 : 0;
  const auto replacement = pcm(480, 31, 32);
  // If the old code blocked the owner until timeout, skip submitting more
  // media to that already failed session and report all four negative cases.
  if (audio && elapsed < 250ms) {
    if (action == Retire::mute) {
      require(audio->push(0, pcm(480, 51, 52)), "muted input rejected");
      audio->mute(false);
    } else if (action == Retire::mix) {
      for (int i = 0; i < 32; ++i) {
        require(audio->push(0, pcm(480, 101 + i, -101 - i)), "transient mix");
        audio->clear_mix(false);
      }
    }
    if (generation) audio->schedule(pts, now);
    require(audio->push(pts, replacement), "replacement driver");
    require(driver->starts == 1, "concurrent output while the old driver was blocked");
  }
  driver->release.signal();
  driver->retired.wait();
  const bool ok = elapsed < 250ms && !driver->timed_out && driver->before && driver->after;
  std::cout << "retire " << name << ": owner_us="
            << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
            << " timeout=" << driver->timed_out << " silent=" << driver->before << ',' << driver->after << '\n';
  if (ok && audio) {
    auto& sink = driver->replacement;
    wait_for_condition([&] { return sink.started == 1; }, "replacement did not start");
    std::array<char, 1920> stale{};
    stale.fill(0x5a);
    require(driver->late(stale.data(), 480) == 0 &&
                std::all_of(stale.begin(), stale.end(), [](char v) { return v == 0; }),
            "retired pull drained replacement after stop event was reused");
    if (generation) {
      require(sink.read(480, 0) == pcm(480, 0, 0), "old picture unlocked new PCM");
      audio->decoded(pts);
    }
    require(sink.read(480, 480) == replacement && audio->healthy(), "replacement PCM lost or stale failure");
    audio.reset();
    sink.wait_closed(1);
    require(driver->starts == 2, "superseded mix reopened the device");
  }
  audio.reset();
  wait_for_condition([&] { return driver.use_count() == 1; }, "driver storage still retained");
  std::array<char, 4> stale{1, 2, 3, 4};
  require(driver->late(stale.data(), 1) == 0 && stale == std::array<char, 4>{},
          "late callback after release returned audio");
  return ok;
}

void invalidation() {
  auto lost = std::make_shared<Pulse>();
  Audio audio([lost](HANDLE, const Audio::Pull&) { lost->signal(); return false; });
  (void)audio.push(0, pcm(480));
  lost->wait();
  for (int i = 0; i < 1000 && audio.healthy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  require(!audio.healthy() && !audio.push(10'000, pcm(480)), "driver loss was hidden");
}

#include "windows_cast_audio_boundary.hpp"
}  // namespace

int main() {
  try {
    mute_and_lifecycle();
    frames_and_gaps();
    callback_jitter(48000, 4800, false);
    callback_jitter(8000, 1024, false);
    callback_jitter(48000, 4800, true);
    scheduled_late_audio();
    timed_mute_and_stop();
    replace_mix();
    bool responsive = retired_driver_failure(Retire::mute, "mute");
    responsive &= retired_driver_failure(Retire::mix, "mix");
    responsive &= retired_driver_failure(Retire::generation, "generation");
    responsive &= retired_driver_failure(Retire::destroy, "destroy");
    require(responsive, "blocked owner or stale PCM after output revocation");
    sparse_video_startup();
    before_first_key();
    invalidation();
    audio_boundary::run();
    std::cout << "Cast audio tests passed with an in-memory output driver.\n";
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}

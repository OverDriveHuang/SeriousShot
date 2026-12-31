#pragma once

// Included in windows_cast_audio_tests.cpp with the in-memory Output driver.
// These cases begin after the receiver has validated the state transition.
namespace audio_boundary {
using namespace std::chrono_literals;

enum class Change { remove, add, reverse, adjacent };

// 440 Hz runs throughout [4.2, 5.8). Its stereo polarity and slightly
// different amplitude per packet expose swaps, replay and displacement.
// 880 Hz is the mic, in phase on both channels. No header silence.
std::array<QByteArray, 160> waveform(Change change) {
  std::array<QByteArray, 160> blocks;
  constexpr double c = 0.9983418166140283, s = 0.057564026959567284;  // 440 Hz at 48 kHz
  double x = 1., y = 0.;
  for (int n = 0; n < 160; ++n) {
    const bool mic = change == Change::add ? n >= 80 :
                     n < 80 || (change == Change::reverse && n >= 90) ||
                     (change == Change::adjacent && n >= 81);
    auto& block = blocks[n];
    block.reserve(480 * 4);
    for (int i = 0; i < 480; ++i) {
      const int system = int((4096 + n) * y);
      const int voice = mic ? int(2048 * (2 * x * y)) : 0;
      for (int sample : {system + voice, -system + voice}) {
        block.append(char(sample & 255));
        block.append(char(std::uint16_t(sample) >> 8));
      }
      const auto next = x * c - y * s;
      y = x * s + y * c;
      x = next;
    }
  }
  return blocks;
}

void trace(Change change, const char* label) {
  const auto blocks = waveform(change);
  auto ms = std::make_shared<std::atomic<int>>(0);
  Output sink;
  Audio audio(sink.driver(), [ms] { return Playout::instant(ms->load()); });
  constexpr qint64 origin = 4'200'000;
  audio.schedule(origin, Playout::instant(250));
  audio.decoded(origin);
  int copied{};
  for (int n = 0; n < 160 + 25; ++n) {
    *ms = n * 10;
    const auto pts = origin + n * 10'000;
    if (n == 80 || (change == Change::reverse && n == 90) ||
        (change == Change::adjacent && n == 81)) {
      require(audio.switch_mix(pts), "buffered continuous mix rejected");
    }
    if (n < 160) require(audio.push(pts, blocks[n]), "tone input rejected");
    if (n < 25) {
      require(sink.read(480, 0) == pcm(480, 0, 0), "tone before original clock");
    } else {
      require(sink.read(480, 480) == blocks[n - 25], "tone missing, altered or played out of order");
      copied += 480;
    }
  }
  require(copied == 76'800 && sink.started == 1 && !sink.closed && audio.healthy(),
          "continuous mix restarted the endpoint");
  *ms += 10;
  require(sink.read(480, 0) == pcm(480, 0, 0), "repeated tone after the last frame");
  std::cout << "boundary " << label << " [4200000,5800000) exact_stereo_frames=" << copied << '\n';
}

struct Scheduled {
  Output sink;
  static Audio::Clock::time_point instant(int us) {
    return Playout::instant(0) + std::chrono::microseconds(us);
  }
  std::shared_ptr<std::atomic<int>> time = std::make_shared<std::atomic<int>>(0);
  Audio audio{sink.driver(), [t = time] { return instant(t->load()); }};
  Scheduled() {
    audio.schedule(0, instant(0));
    audio.decoded(0);
    put(0, 480);
    require(sink.read(480, 480) == pcm(480), "prime endpoint");
    *time = 10'000;
  }
  void put(qint64 pts, unsigned frames) {
    require(audio.push(pts, pcm(frames)), "boundary input rejected");
  }
  void reject(qint64 cut) {
    require(!audio.switch_mix(cut), "unsafe retention");
    sink.wait_closed(1);
  }
};

void limits() {
  {
    Playout p;
    p.send(0, pcm(480));
    p.audio.decoded(p.origin);
    wait_for_condition([&] { return p.sink.started == 1; }, "endpoint startup");
    require(!p.audio.switch_mix(p.origin + 10'000), "endpoint never observed a callback");
    p.sink.wait_closed(1);
  }
  {
    Playout p;
    p.send(0, pcm(480));
    require(p.sink.read(480, 0) == pcm(480, 0, 0), "audio before first picture");
    require(!p.audio.switch_mix(p.origin + 10'000), "movable first decode anchor");
    p.sink.wait_closed(1);
  }
  {
    Scheduled p;
    p.put(10'000, 1);
    require(p.audio.switch_mix(10'021) && p.sink.read(1, 1) == pcm(1), "ceil single frame");
  }
  {
    Scheduled p;
    p.put(10'000, 1);
    p.reject(10'020);
  }
  {
    Scheduled p;
    p.put(10'000, 481);
    p.reject(20'000);
  }
  {
    Scheduled p;
    p.put(10'000, 4800);
    p.put(20'000, 480);
    p.reject(30'000);  // Earlier longer packet still reaches 110 ms.
  }
  {
    Scheduled p;
    p.put(10'000, 480);
    require(p.sink.read(480, 480) == pcm(480), "submitted boundary packet");
    p.reject(19'999);  // The endpoint already took it. Its end still counts.
  }
  {
    Scheduled p;
    p.put(300'000, 480);
    require(p.audio.switch_mix(310'000), "exactly 300 ms refused");
    *p.time = 300'000;
    require(p.sink.read(480, 480) == pcm(480), "exact 300 ms packet lost");
  }
  {
    Scheduled p;
    p.put(300'001, 480);
    p.reject(310'001);  // Same rounded sample index, but one microsecond too far.
  }
  {
    Scheduled p;
    p.put(10'000, 480);
    require(p.audio.switch_mix(20'000), "switch before clock reversal");
    *p.time = 9'999;
    require(p.sink.read(480, 0) == pcm(480, 0, 0), "old PCM survived a backwards clock");
  }
  {
    Scheduled p;
    p.put(10'000, 480);
    require(p.audio.switch_mix(20'000), "switch before rebase");
    p.audio.schedule(0, Scheduled::instant(10'000));
    p.audio.decoded(0);
    *p.time = 20'000;
    require(p.sink.read(480, 0) == pcm(480, 0, 0), "retained PCM moved to new anchor");
  }
  {
    Scheduled p;
    require(!p.audio.push((1LL << 53) - 1, pcm(1)), "unrepresentable end");
  }
  {
    Scheduled p;
    p.put(10'000, 480);
    require(p.audio.switch_mix(20'000), "retain before endpoint stall");
    *p.time += 500'000;
    require(p.sink.read(480, 0) == pcm(480, 0, 0), "old PCM after 500 ms stall");
    *p.time += 10'000;
    const auto current = pcm(480, 77, -78);
    require(p.audio.push(520'000, current) && p.sink.read(480, 480) == current,
            "endpoint failed to recover on original clock");
  }
  {
    Scheduled p;
    p.put(10'000, 480);
    require(p.audio.switch_mix(20'000), "retain before all off");
    p.audio.clear_mix(false);
    p.sink.wait_closed(1);
    const auto current = pcm(480, 79, -80);
    require(p.audio.push(20'000, current) && p.sink.read(480, 0) == pcm(480, 0, 0),
            "retained segment revived after all off");
    *p.time += 10'000;
    require(p.sink.read(480, 480) == current, "all off changed playout anchor");
  }
}

// The worker pauses after copying into reversible storage. Never block its
// owner indefinitely, including while reporting an unexpected failure.
struct Device {
  Pulse wake, pending, release, done;
  std::array<char, 960 * 4> data{};
  unsigned n{}, padding{}, copied{};
  std::chrono::microseconds latency{};
  bool hold{}, timeout{};

  bool run(HANDLE stop, const Audio::Submit& submit) {
    HANDLE events[]{stop, wake.handle};
    for (;;) {
      const auto hit = WaitForMultipleObjects(2, events, FALSE, 3000);
      if (hit == WAIT_OBJECT_0) return true;
      if (hit != WAIT_OBJECT_0 + 1) return false;
      data.fill(0x5a);
      copied = submit(data.data(), n, padding, latency, [this] {
        if (!hold) return;
        pending.signal();
        timeout = WaitForSingleObject(release.handle, 1000) != WAIT_OBJECT_0;
      });
      done.signal();
    }
  }
  void begin(unsigned frames, unsigned queued = 0, std::chrono::microseconds delay = {}, bool block = false) {
    require(frames <= data.size() / 4, "device block too large");
    n = frames;
    padding = queued;
    latency = delay;
    hold = block;
    wake.signal();
    if (block) pending.wait();
  }
  void expect(unsigned count, const QByteArray& samples, const char* why) {
    done.wait();
    require(!timeout && copied == count && QByteArray(data.data(), n * 4) == samples, why);
  }
};

struct Endpoint {
  std::shared_ptr<Device> device = std::make_shared<Device>();
  std::shared_ptr<std::atomic<int>> ms = std::make_shared<std::atomic<int>>(0);
  Audio audio{Audio::Endpoint([d = device](HANDLE stop, const Audio::Submit& submit) {
                return d->run(stop, submit);
              }), [t = ms] { return Playout::instant(t->load()); }};
  Endpoint() {
    audio.schedule(0, Playout::instant(0));
    audio.decoded(0);
    require(audio.push(0, pcm(480)), "device prime input");
    device->begin(480);
    device->expect(480, pcm(480), "device prime");
    *ms = 10;
    require(audio.push(10'000, pcm(480, 111, -112)), "device old segment");
  }
};

void padding_and_delay() {
  {
    Endpoint p;
    const auto next = pcm(480, 333, -334);
    require(p.audio.switch_mix(20'000) && p.audio.push(20'000, next), "crossing block");
    p.device->begin(960);
    p.device->expect(960, pcm(480, 111, -112) + next, "one pull across exact boundary");
  }
  {
    Endpoint p;
    require(p.audio.switch_mix(20'000), "partial device block");
    p.device->begin(480, 96, 3ms);  // 2 ms queued + 3 ms latency, 5 ms remaining.
    p.device->expect(240, pcm(240, 111, -112) + pcm(240, 0, 0), "offset within delayed device block");
  }
  for (unsigned padding : {0u, 192u, 480u}) {
    Endpoint p;
    require(p.audio.switch_mix(20'000), "delayed block");
    p.device->begin(480, padding, std::chrono::milliseconds(10 - padding / 48));
    p.device->expect(0, pcm(480, 0, 0), "expired cursor with padding or latency");
  }
}

enum class AtSubmit { stall, first_cut, second_cut, mute, retire };

void final_handoff(AtSubmit action) {
  Endpoint p;
  if (action != AtSubmit::first_cut) require(p.audio.switch_mix(20'000), "initial cut");
  if (action == AtSubmit::second_cut)
    require(p.audio.push(20'000, pcm(480, 333, -334)), "second segment");
  p.device->begin(480, 0, 0us, true);
  bool accepted = true;
  std::thread worker;
  const auto start = Audio::Clock::now();
  switch (action) {
    case AtSubmit::stall: *p.ms += 500; break;
    case AtSubmit::first_cut:
      accepted = p.audio.switch_mix(20'000);
      *p.ms += 500;
      break;
    case AtSubmit::second_cut:
      accepted = p.audio.switch_mix(30'000);
      *p.ms += 10;  // 20 ms is too late for the first segment, even though the next ends at 30.
      break;
    case AtSubmit::mute:
      p.audio.mute(true);
      p.audio.mute(false);
      break;
    case AtSubmit::retire: worker = p.audio.retire(); break;
  }
  const auto elapsed = Audio::Clock::now() - start;
  p.device->release.signal();
  if (worker.joinable()) worker.join();
  require(accepted && elapsed < 250ms, "owner waited for final device submission or lost cut");
  p.device->expect(0, pcm(480, 0, 0), "expired or revoked bytes in final handoff");
}

// B enters on the 3.516666 s IDR. Replay the dynamic source's two tones,
// including each second's 100 ms of actual, copied digital silence. Use an
// exact 10 ms device clock here, separately from the wall-clock pipe test.
void listener_b(bool preserve) {
  auto time = std::make_shared<std::atomic<int>>(3520);
  Output sink;
  Audio audio(sink.driver(), [time] { return Playout::instant(time->load()); });
  audio.schedule(3'516'666, Playout::instant(3766) + 666us);
  audio.decoded(3'516'666);
  std::array<int, 7> counts{};
  std::array<QByteArray, 25> pending;
  for (int block = 352; block < 700; ++block) {
    *time = block * 10;
    if (block == 500) {
      if (preserve) {
        require(audio.switch_mix(5'000'000), "B transition unexpectedly revoked");
      } else {
        audio.clear_mix(false);
        sink.wait_closed(1);
      }
    }
    QByteArray data;
    for (int i = 0; i < 480; ++i) {
      const int sample = block % 100 * 480 + i;
      const auto tone = [sample](int hz) {
        const double phase = sample * double(hz) / 48000.;
        return sample < 4800 ? 0.f : float(.125 * std::sin(2 * std::numbers::pi * phase));
      };
      const auto mix = tone(440) + (block < 500 ? tone(880) : 0.f);
      const auto value = std::uint16_t(std::lround(mix * 32768.f));
      for (int channel = 0; channel < 2; ++channel) {
        data.append(char(value & 255));
        data.append(char(value >> 8));
      }
    }
    require(audio.push(block * 10000, data), "B input rejected");
    auto& expected = pending[block % 25];
    const bool copied = block >= 377 && (preserve || block < 500 || block >= 525);
    require(sink.read(480, copied ? 480 : 0) == (copied ? expected : QByteArray(1920, 0)),
            "B sample mismatch");
    if (copied) counts[(block - 25) / 100] += 480;
    expected = std::move(data);
  }
  *time = 7000;
  audio.clear_mix(false);
  sink.wait_closed(preserve ? 1 : 2);
  require(counts[3] == 23040 && counts[4] == (preserve ? 48000 : 36000) &&
          counts[5] == 48000 && counts[6] == 36000, "B audio boundary coverage");
  std::cout << "B exact clock preserve=" << preserve << " copied seconds 4/5/6="
            << counts[4] << '/' << counts[5] << '/' << counts[6] << '\n';
}

void run() {
  listener_b(false);
  listener_b(true);
  trace(Change::remove, "remove");
  trace(Change::add, "add");
  trace(Change::reverse, "reverse");
  trace(Change::adjacent, "adjacent");
  limits();
  padding_and_delay();
  for (auto action : {AtSubmit::stall, AtSubmit::first_cut, AtSubmit::second_cut, AtSubmit::mute, AtSubmit::retire})
    final_handoff(action);
}
}  // namespace audio_boundary

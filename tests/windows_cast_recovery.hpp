#pragma once

// Replay the production Windows queue, decoder and timed PCM against one
// virtual clock. The render scheduling mirrors Player::render, but the GPU,
// physical display and WASAPI endpoint are never opened. Durations below
// are injected service costs, not benchmarks of the machine running the test.
#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_queue.hpp"
#include "platform/windows/windows_cast_video_decoder.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>
#include <array>
#include <cstdio>
#include <future>
#include <vector>

namespace recovery {
using namespace hdrshot;
using namespace windows_cast;
using namespace windows_cast::video_detail;
using namespace std::chrono_literals;

constexpr qint64 second = 1'000'000;
constexpr qint64 lead = 250'000;
constexpr qint64 end = 8 * second;
constexpr qint64 never = 100 * second;
constexpr auto epoch = Audio::Clock::time_point(1s);
inline auto at(qint64 us) { return epoch + std::chrono::microseconds(us); }
inline qint64 stamp(int i) { return i * second / 60; }

enum class Fault { none, decode, render, busy, paused, held, both, clock_pause, video_lag };
struct Case {
  const char* name;
  Fault fault;
  qint64 duration;
  bool audio = true;
};

// Each stereo pair carries the unique, nonzero index of its source sample.
// A zero pair is silence inserted by the player. A copied byte count alone
// cannot detect repeated or skipped audio after a video resynchronization.
struct Sound {
  std::promise<Audio::Pull> ready;
  Audio::Pull pull;
  unsigned previous{}, repeated{}, skipped{}, silent{}, run{}, longest{};
  Audio audio;

  explicit Sound(qint64& now) : audio([this](void* stop, const Audio::Pull& read) {
    ready.set_value(read);
    return WaitForSingleObject(stop, INFINITE) == WAIT_OBJECT_0;
  }, [&now] { return at(now); }) {
    audio.schedule(-1, {});
  }
  ~Sound() {
    if (auto worker = audio.retire(); worker.joinable()) worker.join();
  }

  void feed(qint64 pts) {
    QByteArray pcm(480 * 4, Qt::Uninitialized);
    const auto first = static_cast<quint32>(pts * 48 / 1000);
    for (unsigned i = 0; i < 480; ++i)
      qToLittleEndian<quint32>(first + i + 1, pcm.data() + 4 * i);
    require(audio.push(pts, pcm));
    if (!pull) {
      auto callback = ready.get_future();
      require(callback.wait_for(3s) == std::future_status::ready);
      pull = callback.get();
    }
  }

  void read(qint64 now) {
    std::array<quint32, 480> pcm{};
    const auto filled = pull(pcm.data(), 480);
    unsigned count = 0;
    for (const auto sample : pcm) {
      const auto index = qFromLittleEndian(sample);
      if (!index) {
        if (now >= lead) {
          ++silent;
          longest = std::max(longest, ++run);
        }
        continue;
      }
      require(now >= lead && index <= 8 * 48000);
      ++count;
      run = 0;
      if (index <= previous) ++repeated;
      else skipped += index - previous - 1;
      previous = index;
    }
    require(count == filled);
  }
};

inline QJsonObject replay(const Case& test, const Format& format, const std::vector<QByteArray>& cycle) {
  qint64 now = 0, video_at = 0, pcm_at = 0, read_at = 0, wake = never;
  const qint64 until = second + test.duration;
  const auto active = [&] { return now >= second && now < until; };
  const auto stopped = test.fault == Fault::clock_pause ? test.duration : 0;
  const auto source_time = [&](qint64 pts) { return pts < second ? pts : pts + stopped; };
  const auto arrival = [&](qint64 pts, bool video) {
    if (video && pts >= second && pts < until && test.fault == Fault::video_lag)
      return std::min(pts + 500'000, until);
    if (pts >= second && pts < until &&
        (test.fault == Fault::both || (video && test.fault == Fault::held))) return until;
    return source_time(pts);
  };
  qint64 pcm_pts{};
  const auto prebuffer = test.audio ? lead : 0;
  if (!test.audio) pcm_at = read_at = never;
  VideoQueue queue(test.audio);
  Sound sound(now);
  Decoder decoder(format);
  enum class Step { idle, decoding, waiting, rendering } step = Step::idle;
  int input{}, handed{}, decoded{}, submitted{}, skipped{}, peak{}, resets{}, keys{}, rebases{};
  qint64 staged = -1, group = -1, last_input = -1, last_submit = -1, last_pts = -1;
  qint64 max_gap{}, stable = -1, max_age{}, last_output = -1;
  auto output = [&](const Picture& pic) {
    const int index = static_cast<int>((pic.pts_us * 60 + second / 2) / second);
    require(stamp(index) == pic.pts_us && pic.pts_us > last_output);
    unsigned marker{};
    for (unsigned bit = 0; bit < 8; ++bit) {
      const auto* src = pic.data + 20 * pic.pitch + (40 * bit + 20) * (format.ten ? 2 : 1);
      const bool high = format.ten ? qFromLittleEndian<quint16>(src) > 32768 : *src > 128;
      if (high) marker |= 1u << bit;
    }
    require(marker == std::min(unsigned(index) % 120, 60u));
    last_output = staged = pic.pts_us;
    ++decoded;
  };
  while (now < end + prebuffer + stopped) {
    // Video first on equal timestamps. Holding one track never pauses PCM.
    while (video_at == now) {
      const auto before = queue.sync_pts();
      const auto clock = queue.clock_pts();
      const bool key = input % 30 == 0;
      require(queue.push(stamp(input), key, cycle[input % 120], at(now)));
      if (clock != queue.clock_pts()) {
        if (test.audio) sound.audio.schedule(queue.clock_pts(), queue.anchor());
        if (clock >= 0) ++rebases;
      }
      if (before != queue.sync_pts()) {
        if (before >= 0 && clock == queue.clock_pts()) ++resets;
        if (step == Step::waiting) wake = now;
      }
      // Measure actual pending packets without adding a test API to the product.
      auto pending = queue;
      int depth{};
      while (!pending.empty()) {
        pending.pop();
        ++depth;
      }
      peak = std::max(peak, depth);
      ++input;
      video_at = input == 480 ? never : arrival(stamp(input), true);
    }
    while (now == pcm_at) {
      sound.feed(pcm_pts);
      queue.audio_received(pcm_pts, 480, at(now));
      pcm_pts += 10'000;
      pcm_at = pcm_pts < end ? arrival(pcm_pts, false) : never;
    }
    if (now == wake) {
      wake = never;
      if (step == Step::decoding && staged >= 0) {
        const auto due = queue.decoded_due(staged, at(now));
        if (due) {
          group = queue.sync_pts();
          if (test.audio) sound.audio.decoded(staged, queue.anchor());
          step = Step::waiting;
          wake = std::max(now, std::chrono::duration_cast<std::chrono::microseconds>(*due - epoch).count());
        } else {
          ++skipped;
        }
      }
      if (step == Step::waiting && (wake == never || wake == now)) {
        wake = never;
        if (group == queue.sync_pts()) {
          // A busy DXGI swap chain skips a present without blocking. An
          // expensive drawing operation blocks the shared render worker.
          if (!(test.fault == Fault::busy && active() && ((staged * 60 + second / 2) / second) % 2)) {
            require(staged > last_pts);
            if (last_submit >= 0) max_gap = std::max(max_gap, now - last_submit);
            last_pts = staged;
            last_submit = now;
            const auto age = now - source_time(staged);
            max_age = std::max(max_age, age);
            if (now >= until) {
              if (age > prebuffer + (test.audio ? 16'667 : 50'000)) stable = -1;
              else if (stable < 0) stable = now;
            }
            ++submitted;
          }
          step = Step::rendering;
          wake = now + (test.fault == Fault::render && active() ? 33'334 : 500);
        }
      }
      if (wake == never) step = Step::idle;
    }
    if (step == Step::idle && !queue.empty()) {
      const auto packet = queue.pop();
      if (last_input >= 0 && packet.pts - last_input > 16'667) {
        require(packet.key);
        ++keys;
      }
      last_input = packet.pts;
      staged = -1;
      decoder.push(packet.pts, packet.key, packet.bytes, output);
      ++handed;
      step = Step::decoding;
      wake = now + (test.fault == Fault::decode && active() ? 33'334 : 1'000);
      if (test.fault == Fault::paused && active()) wake = until;
    }
    if (now == read_at) {
      sound.read(now);
      read_at += 10'000;
    }
    const auto next = std::min({video_at, pcm_at, read_at, wake});
    require(next > now);
    now = next;
  }
  // No EOS drain is counted as a live presentation. Drain only to verify
  // that the same decoder accepted every post-gap IDR and its dependants.
  const auto live_outputs = decoded;
  decoder.drain(output);
  require(sound.audio.healthy() && input == 480 && decoded == handed && submitted > 0);
  require(test.audio ? pcm_pts == end : !sound.pull && pcm_pts == 0);
  require(peak <= 46 && last_pts >= end - second);
  require(!sound.repeated && sound.previous == (test.audio ? 8 * 48000u : 0u));
  if (test.fault == Fault::video_lag)
    require(max_age <= lead + 750'000 && max_gap < second);
  else
    require(max_age <= lead + 150'000);
  if (test.fault == Fault::both) {
    // 250 ms buffered sound covers only the first part of a 450 ms outage.
    require(rebases == 0 && sound.silent == 200 * 48 && sound.skipped == sound.silent);
  } else if (test.fault == Fault::clock_pause) {
    require(rebases == 1 && sound.silent >= 750 * 48 && sound.silent <= 1100 * 48);
  } else {
    require(!rebases && !sound.silent && !sound.skipped && stable >= until);
  }
  if (test.fault == Fault::none || test.fault == Fault::busy || test.fault == Fault::render) {
    require(!sound.silent && !sound.skipped && !sound.repeated && !resets && handed == 480);
  }
  // A paused decoder can miss several GOPs before processing the latest IDR.
  if (test.fault == Fault::decode || (test.fault == Fault::paused && test.duration >= second))
    require(keys > 0 && keys <= resets && stable >= until);
  if (test.fault == Fault::render || (test.fault == Fault::paused && test.duration < second))
    require(skipped && stable >= until);

  return {{"case", test.name}, {"queue_peak", peak}, {"reset", resets}, {"idr_resumes", keys},
          {"mft_live", live_outputs}, {"pending_pcm_ms", test.audio ? (8 * 48000 - sound.previous) / 48. : 0.},
          {"clock_changes", rebases}, {"mft", decoded}, {"discard", skipped}, {"submit", submitted},
          {"max_gap_ms", max_gap / 1000.}, {"max_age_ms", max_age / 1000.},
          {"tail_age_ms", (last_submit - source_time(last_pts)) / 1000.},
          {"audio_interrupted", test.fault == Fault::both || test.fault == Fault::clock_pause},
          {"catch_up_ms", stable < 0 ? -1. : (stable - until) / 1000.},
          {"silent_ms", sound.silent / 48.}, {"longest_silence_ms", sound.longest / 48.},
          {"missing_samples", qint64(sound.skipped)}, {"repeated_samples", qint64(sound.repeated)}};
}

inline void run(const QString& color, const std::vector<QByteArray>& cycle) {
  const Format format(CastMedia{{320, 180}, color == "pq" ? 10 : 8, 420, color, true});
  QJsonArray results;
  for (const auto& test : std::array{
           Case{"normal", Fault::none, 0}, Case{"present_busy", Fault::busy, 4 * second},
           Case{"render_30", Fault::render, 4 * second}, Case{"decode_30", Fault::decode, 4 * second},
           Case{"no_audio_decode_30", Fault::decode, 4 * second, false},
           Case{"pause_350ms", Fault::paused, 350'000}, Case{"pause_1s", Fault::paused, second},
           Case{"video_hold_300ms", Fault::held, 300'000}, Case{"video_hold_400ms", Fault::held, 400'000},
           Case{"video_hold_401ms", Fault::held, 401'000}, Case{"video_hold_450ms", Fault::held, 450'000},
           Case{"video_hold_501ms", Fault::held, 501'000},
           Case{"video_lag_500ms", Fault::video_lag, 4 * second},
           Case{"both_hold_450ms", Fault::both, 450'000},
           Case{"source_clock_pause_750ms", Fault::clock_pause, 750'000}}) {
    results.append(replay(test, format, cycle));
  }
  std::puts(QJsonDocument(results).toJson(QJsonDocument::Compact).constData());
}
}  // namespace recovery

#pragma once

// Paced synthetic SSC2 replay. Input is the per-viewer stream after admission
// and reassembly, never the encoder's source-generation packets. No HWND,
// network code, output endpoint or media files. Only aggregate data leave here.
#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_playback.hpp"
#include "platform/windows/windows_cast_video_decoder.hpp"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtGlobal>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <numbers>
#include <thread>
#include <vector>

namespace dynamic_pipe {
using namespace hdrshot;
using namespace windows_cast;
using namespace windows_cast::video_detail;
using namespace std::chrono_literals;
using Clock = VideoQueue::Clock;
constexpr qint64 max_number = 9'007'199'254'740'991LL;

inline void send_line(const QJsonObject& value) {
  require(std::puts(QJsonDocument(value).toJson(QJsonDocument::Compact).constData()) >= 0);
  require(std::fflush(stdout) == 0);
}

inline qint64 number(const QJsonValue& value) {
  const auto n = value.toInteger(-1);
  require(value.isDouble() && n >= 0 && n <= max_number);
  return n;
}

inline bool flag(const QJsonValue& value) {
  require(value.isBool());
  return value.toBool();
}

// The longest synthetic run is 180 seconds. Keep up to two more seconds
// separate for callbacks after the media endpoint. Never fold them into it.
// Measure each tone independently over complete contiguous 50 ms windows
// (exactly 22 and 44 cycles). Ignore the edges of the 100 ms quiet interval.
struct Meter {
  struct Segment {
    qint64 frames{}, quiet{}, windows{}, samples{}, copied{};
    int peak{}, quiet_peak{}, hz440{}, hz880{};
  };
  std::array<Segment, 182> segments{};
  qint64 unequal{}, prior{-2};
  unsigned count{};
  double re[2]{}, im[2]{};

  // Pull returns a count, not the positions of individual copied samples.
  // Attribute the whole request and its actual copy count to the callback's
  // starting second. A straddling callback can shift these by less than 10 ms.
  void pull(qint64 pts, unsigned n) {
    if (pts < 0) {
      require(!n);
      return;
    }
    auto& s = segments.at(static_cast<std::size_t>(pts / 1'000'000));
    s.samples += 480;
    s.copied += n;
  }

  void measure(qint64 pts, const char* bytes, int frames, bool complete = true) {
    const auto first = (pts * 48 + (pts >= 0 ? 500 : -500)) / 1000;
    for (int i = 0; i < frames; ++i) {
      const auto index = first + i;
      if (index < 0) continue;
      const int left = qFromLittleEndian<qint16>(bytes + 4 * i);
      const int right = qFromLittleEndian<qint16>(bytes + 4 * i + 2);
      unequal += left != right;
      auto& s = segments.at(static_cast<std::size_t>(index / 48000));
      ++s.frames;
      const int peak = std::max(std::abs(left), std::abs(right));
      s.peak = std::max(s.peak, peak);
      const auto sample = index % 48000;
      if (sample >= 20 * 48 && sample < 80 * 48) {
        ++s.quiet;
        s.quiet_peak = std::max(s.quiet_peak, peak);
      }
      // A partial pull contains padding at unknown positions. Include it
      // in output coverage, but never certify a tone window using that block.
      if (!complete || sample < 150 * 48 || sample >= 950 * 48) continue;
      if (index != prior + 1) count = 0;
      prior = index;
      if (!count) re[0] = re[1] = im[0] = im[1] = 0;
      for (int band = 0; band != 2; ++band) {
        const double phase = 2 * std::numbers::pi * (440 << band) * count / 48000.;
        re[band] += left * std::cos(phase);
        im[band] += left * std::sin(phase);
      }
      if (++count == 2400) {
        const auto level = [&](int band) {
          return int(std::lround(std::hypot(re[band], im[band]) / 1200.));
        };
        s.hz440 = std::max(s.hz440, level(0));
        s.hz880 = std::max(s.hz880, level(1));
        ++s.windows;
        count = 0;
      }
    }
  }

  QJsonArray report(bool output = false) const {
    QJsonArray rows;
    int second{};
    for (const auto& s : segments) {
      if (s.frames || s.samples) {
        QJsonObject row{{"s", second}, {"frames", s.frames}, {"peak", s.peak},
                        {"quiet", s.quiet}, {"quiet_peak", s.quiet_peak},
                        {"windows", s.windows}, {"hz440", s.hz440}, {"hz880", s.hz880}};
        if (output) {
          row.insert("samples", s.samples);
          row.insert("copied", s.copied);
        }
        rows.append(row);
      }
      ++second;
    }
    return rows;
  }
};

inline qint64 micros(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}

struct QuietRun {
  qint64 previous{-2}, run{}, peak{-1};
  void sample(qint64 index, const char* stereo) {
    if (index != previous + 1) run = 0;
    previous = index;
    const auto level = std::max(std::abs(int(qFromLittleEndian<qint16>(stereo))),
                                std::abs(int(qFromLittleEndian<qint16>(stereo + 2))));
    run = level <= 8 ? run + 1 : 0;
    peak = std::max(peak, run);
  }
  qint64 ms() const { return peak < 0 ? -1 : peak / 48; }
};

// The real timed PCM ring is pulled at 48 kHz through the injected driver.
// Count copied samples separately from the zero-fill of a 10 ms render block.
struct MemoryOutput {
  std::atomic<qint64> origin{};
  std::atomic<bool> muted{};
  Meter played;
  QuietRun slow_quiet, stall_quiet;
  qint64 copied{}, muted_copies{}, starts{};

  // Include even a completely empty pull, unlike the copied-PCM meter.
  // Only compare the central 800 ms of each audible source second.
  void check_quiet(qint64 pts, const char* bytes) {
    if (pts < 5'000'000 || pts >= 11'000'000) return;
    const auto first = (pts * 48 + 500) / 1000;
    for (int i = 0; i < 480; ++i) {
      const auto index = first + i;
      const auto phase = index % 48000, second = index / 48000;
      if (phase < 150 * 48 || phase >= 950 * 48) continue;
      if (second == 5 || second == 6) slow_quiet.sample(index, bytes + 4 * i);
      if (second == 9 || second == 10) stall_quiet.sample(index, bytes + 4 * i);
    }
  }

  bool drive(HANDLE stop, const Audio::Pull& pull) {
    ++starts;
    auto tick = Clock::now();
    qint64 previous_origin{}, next{}, quiet_next{};
    bool aligned = false;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
      std::array<char, 480 * 4> bytes{};
      const auto base = origin.load();
      const auto pts = micros(Clock::now()) - base;
      // A single mute interval is injected. Never relabel an already-issued
      // pull as a muted one if the controller switched mid-callback.
      const bool silent = muted.load();
      const auto n = pull(bytes.data(), 480);
      copied += n;
      if (silent && muted.load()) muted_copies += n;
      // The device cursor advances by samples, not the jitter in callback
      // arrival. Follow the same 50 ms stall threshold as TimedPcm::pull.
      if (base != previous_origin || pts > next + 50000) aligned = false;
      // Before the first successful copy the tone meter has no cursor.
      // Count consecutive empty callbacks by samples even during this gap.
      if (aligned) quiet_next = next;
      else if (base != previous_origin || n || pts > quiet_next + 50000) quiet_next = pts;
      if (base) played.pull(quiet_next, n);
      if (!silent) check_quiet(quiet_next, bytes.data());
      quiet_next += 10000;
      if (n) {
        if (!aligned) next = pts;
        played.measure(next, bytes.data(), 480, n == 480);
        aligned = true;
      }
      previous_origin = base;
      if (aligned) next += 10000;
      tick += 10ms;
      if (tick < Clock::now() - 10ms) tick = Clock::now();
      std::this_thread::sleep_until(tick);
    }
    return true;
  }
};

// Decoder thread only. A periodic keyframe does not prove recovery. Count
// only a new sync group after a queue drop within the same viewer generation.
struct Recovery {
  quint64 generation{};
  int baseline{};
  qint64 idr{-1}, selected{-1}, next{-1};

  void arm(quint64 owner, int resets) {
    if (!generation) {
      generation = owner;
      baseline = resets;
    }
  }
  void key(quint64 owner, int resets, qint64 pts) {
    if (generation == owner && resets > baseline && idr < 0) idr = pts;
  }
  void observe(quint64 owner, qint64 group, qint64 pts, bool after) {
    if (owner != generation) return;
    if (selected < 0 && idr >= 0 && group == idr && pts >= idr) selected = pts;
    if (after && next < 0) next = pts;
  }
};

struct Pressure {
  bool enabled{};
  Recovery slow, stall;
  qint64 prior{-1}, cadence{16'667}, slow_frames{}, stall_ms{}, stall_at{-1};

  void delay(const VideoQueue::Packet& packet, quint64 owner, int resets, qint64 group,
             Clock::time_point before) {
    if (!enabled) return;
    const auto pts = packet.pts;
    // Use adjacent source timestamps for both 30 and 60 Hz. A skipped GOP
    // is not a change in frame duration.
    if (prior >= 0 && pts - prior >= 15'000 && pts - prior <= 35'000) cadence = pts - prior;
    prior = pts;
    if (packet.key && pts == group) {
      if (stall_at < 0) slow.key(owner, resets, pts);
      else stall.key(owner, resets, pts);
    }
    if (pts >= 5'000'000 && pts < 7'000'000) {
      slow.arm(owner, resets);
      const auto until = before + std::chrono::microseconds(2 * cadence);
      if (Clock::now() < until) {
        ++slow_frames;
        std::this_thread::sleep_until(until);
      }
    } else if (stall_at < 0 && pts >= 9'500'000 && pts < 10'000'000) {
      stall.arm(owner, resets);
      stall_at = pts;
      const auto start = Clock::now();
      std::this_thread::sleep_for(650ms);
      stall_ms = (micros(Clock::now()) - micros(start)) / 1000;
    }
  }
};

struct Receiver {
  const CastMedia media;
  const QString listener;
  Playback play;
  MemoryOutput memory;
  Audio audio;
  Meter received;
  QCryptographicHash image{QCryptographicHash::Sha256}, sound{QCryptographicHash::Sha256};
  qint64 video{}, keys{}, pcm{}, pcm_frames{}, muted_input{}, late{}, approvals{}, changes{}, pauses{}, resumes{};
  qint64 last_audio{-1}, mute_at{-1}, unmute_at{-1}, first_video{-1}, last_video{-1};
  qint64 decoded{}, selected{}, last_output{-1}, last_selected{-1}, drained{}, stale_outputs{};
  Pressure pressure;
  qint64 resyncs{}, stale_group{}, original_origin{}, previous_selection{-1}, max_gap{}, last_late{-1};
  int peak_pending{};
  std::mutex mutex;
  std::condition_variable_any wake;
  std::exception_ptr error;
  bool ending{};

  explicit Receiver(const CastMedia& desc, const QString& who)
      : media(desc), listener(who), play(media),
        audio([this](void* stop, const Audio::Pull& pull) { return memory.drive(stop, pull); }) {
    pressure.enabled = who == "B" && qEnvironmentVariable("T99_CAST_TEST_SLOW") == "1";
    audio.schedule(-1, {});
  }

  // The memory driver borrows this fixture. Drain it on both successful
  // receipt and exception unwinding before reading or freeing its counters.
  void drain_audio() {
    if (auto worker = audio.retire(); worker.joinable()) worker.join();
  }
  ~Receiver() { drain_audio(); }

  void control(const QJsonObject& event) {
    const auto op = event["op"].toString();
    const bool approved = op == "approved";
    require(approved || op == "paused" || op == "resumed" || op == "audio");
    require(approved == !approvals);
    if (approved) {
      const auto protocol = event["protocol"].toString();
      const QJsonObject expected{{"width", media.size.width()}, {"height", media.size.height()},
                                 {"bits", media.bits}, {"chroma", 420}, {"color", media.color},
                                 {"audio", true}};
      require((protocol == "tcp" || protocol == "quic") && event["media"].toObject() == expected);
      ++approvals;
    }
    auto next = play.state;
    next.generation = quint64(number(event["generation"]));
    require(next.generation > 0);
    if (next.generation < play.state.generation ||
        (next.generation == play.state.generation && op != "audio")) {
      ++late;
      return;
    }
    if (op == "paused") {
      next.suspended = true;
    } else {
      if (op == "audio") require(next.generation == play.state.generation);
      else next.suspended = approved && flag(event["suspended"]);
      next.audio_revision = quint64(number(event["revision"]));
      next.audio_pts_us = number(event["pts"]);
      next.audio = flag(event["enabled"]);
      if (op == "audio" && next.audio_revision < play.state.audio_revision) {
        ++late;
        return;
      }
    }
    Playback::Change change;
    {
      std::lock_guard lock(mutex);
      change = play.apply(next, &audio);
      require(change != Playback::Change::invalid);
    }
    if (change == Playback::Change::none) return;
    changes += op == "audio";
    pauses += op == "paused";
    resumes += op == "resumed";
    wake.notify_all();
  }

  void local_mute(qint64 pts, bool sound_packet) {
    if (listener != "A") return;
    if (mute_at < 0 && pts >= 2'000'000) {
      audio.mute(true);
      memory.muted = true;
      mute_at = pts;
    }
    // If the video lane leads a live mix, wait for its matching PCM boundary.
    // A late pre-10s audio packet must still encounter the local mute.
    if (unmute_at < 0 && pts >= 10'000'000 && sound_packet) {
      memory.muted = false;
      audio.mute(false);
      unmute_at = pts;
    }
  }

  void packet(const QByteArray& frame) {
    require(approvals && frame.size() > 25 && frame.size() <= 16 * 1024 * 1024);
    const auto kind = frame[0];
    const auto pts = qFromBigEndian<qint64>(frame.constData() + 1);
    const auto generation = qFromBigEndian<quint64>(frame.constData() + 9);
    const auto revision = qFromBigEndian<quint64>(frame.constData() + 17);
    require((kind == 'I' || kind == 'V' || kind == 'A') && pts >= 0 && pts <= max_number);
    require(generation && generation <= play.state.generation && revision <= quint64(max_number));
    if (generation < play.state.generation || play.state.suspended) {
      ++late;
      return;
    }
    auto data = frame.sliced(25);
    if (kind == 'A') {
      require(revision && revision <= play.state.audio_revision && data.size() <= 3840 && data.size() % 4 == 0);
      if (revision < play.state.audio_revision || !play.allow_audio(pts, data.size())) {
        ++late;
        return;
      }
      require(pts > last_audio);
      last_audio = pts;
      local_mute(pts, true);
      require(audio.push(pts, data));
      const auto frames = int(data.size() / 4);
      {
        std::lock_guard lock(mutex);
        play.queue.audio_received(pts, frames, Clock::now());
      }
      received.measure(pts, data.constData(), frames);
      sound.addData(frame);
      ++pcm;
      pcm_frames += frames;
      if (memory.muted) ++muted_input;
    } else {
      require(!revision);
      local_mute(pts, false);
      {
        std::lock_guard lock(mutex);
        const auto prior = play.queue.clock_pts();
        const int resets = play.queue.resyncs();
        require(play.video(pts, kind == 'I', std::move(data), Clock::now()));
        resyncs += play.queue.resyncs() - resets;
        // Preserve the first arrival plus the original playout lead. A
        // subsequent rebase must not make a slow final selection look fresh.
        if (!video) original_origin = micros(play.queue.anchor()) - play.queue.clock_pts();
        if (prior != play.queue.clock_pts()) {
          memory.origin = micros(play.queue.anchor()) - play.queue.clock_pts();
          audio.schedule(play.queue.clock_pts(), play.queue.anchor());
        }
        peak_pending = std::max(peak_pending, play.queue.pending());
      }
      wake.notify_all();
      image.addData(frame);
      if (!video) first_video = pts;
      last_video = pts;
      ++video;
      keys += kind == 'I';
    }
  }

  void picture(quint64 owner, qint64 pts, bool drain) {
    std::unique_lock lock(mutex);
    if (!play.active(owner)) {
      ++stale_outputs;
      return;
    }
    require(pts > last_output && pts <= play.stats.received_pts_us);
    last_output = play.stats.decoded_pts_us = pts;
    ++decoded;
    drained += drain;
    const auto group = play.queue.sync_pts();
    const auto due = play.queue.decoded_due(pts, Clock::now());
    if (!due) {
      if (group < 0 || pts < group) ++stale_group;
      return;
    }
    memory.origin = micros(play.queue.anchor()) - play.queue.clock_pts();
    audio.decoded(pts, play.queue.anchor());
    wake.wait_until(lock, *due, [&] { return !play.active(owner) || group != play.queue.sync_pts(); });
    if (!play.active(owner)) return;
    if (group != play.queue.sync_pts()) {
      ++stale_group;
      return;
    }
    require(group >= 0 && pts >= group);
    const auto now = micros(Clock::now());
    if (previous_selection >= 0) max_gap = std::max(max_gap, now - previous_selection);
    previous_selection = now;
    last_late = std::max<qint64>(0, now - original_origin - pts) / 1000;
    pressure.slow.observe(owner, group, pts, pts >= 7'000'000);
    pressure.stall.observe(owner, group, pts, pressure.stall_at >= 0);
    last_selected = play.stats.selected_pts_us = pts;
    ++selected;
  }

  void consume(std::stop_token stop) {
    quint64 owner{};
    std::unique_ptr<Decoder> decoder;
    for (;;) {
      std::unique_lock lock(mutex);
      wake.wait(lock, stop, [&] { return ending || !play.queue.empty(); });
      if (stop.stop_requested()) return;
      if (play.queue.empty()) {
        const bool drain = decoder && play.active(owner);
        lock.unlock();
        if (drain) {
          std::vector<qint64> tail;
          decoder->drain([&](const Picture& p) { tail.push_back(p.pts_us); });
          for (auto pts : tail) picture(owner, pts, true);
        }
        return;
      }
      const auto generation = play.state.generation;
      const auto group = play.queue.sync_pts();
      const auto resets = play.queue.resyncs();
      auto frame = play.queue.pop();
      lock.unlock();
      if (owner != generation) {
        require(frame.key);
        decoder.reset();
        decoder = std::make_unique<Decoder>(Format(media));
        owner = generation;
      }
      // Release the MFT buffer before waiting for the playout timestamp.
      std::vector<qint64> outputs;
      const auto before = Clock::now();
      decoder->push(frame.pts, frame.key, frame.bytes, [&](const Picture& p) { outputs.push_back(p.pts_us); });
      // Neither an input/feedback lock nor an MFT buffer is held while slow.
      pressure.delay(frame, owner, resets, group, before);
      for (auto pts : outputs) picture(owner, pts, false);
    }
  }

  void feedback(std::stop_token stop) {
    auto due = Clock::now();
    for (;;) {
      due += 250ms;
      std::unique_lock lock(mutex);
      wake.wait_until(lock, stop, due, [&] { return ending; });
      if (ending || stop.stop_requested()) return;
      const auto stats = play.snapshot();
      lock.unlock();
      if (!stats.generation) continue;
      send_line({{"op", "playback"}, {"generation", qint64(stats.generation)},
                 {"received_pts_us", stats.received_pts_us}, {"decoded_pts_us", stats.decoded_pts_us},
                 {"selected_pts_us", stats.selected_pts_us}, {"pending", stats.pending},
                 {"resyncs", stats.resyncs}});
    }
  }

  void background(std::stop_token stop, bool render) noexcept {
    try {
      if (render) consume(stop);
      else feedback(stop);
    } catch (...) {
      std::lock_guard lock(mutex);
      if (!error) error = std::current_exception();
      ending = true;
      wake.notify_all();
    }
  }

  void receipt() {
    drain_audio();
    require(approvals && audio.healthy() && !memory.muted_copies);
    const auto digest = [](QCryptographicHash& h) { return QString::fromLatin1(h.result().toHex()); };
    send_line({{"op", "receipt"}, {"listener", listener}, {"generation", qint64(play.state.generation)},
               {"video", video}, {"keys", keys}, {"audio", pcm}, {"audio_frames", pcm_frames}, {"decoded", decoded},
               {"selected", selected}, {"drained", drained}, {"stale_outputs", stale_outputs},
               {"video_sha256", digest(image)}, {"audio_sha256", digest(sound)},
               {"first_pts_us", first_video}, {"last_pts_us", last_video},
               {"decoded_pts_us", last_output}, {"selected_pts_us", last_selected},
               {"audio_pts_us", last_audio}, {"peak_pending", peak_pending}, {"late", late},
               {"resyncs", resyncs}, {"stale_group", stale_group},
               {"slow_frames", pressure.slow_frames}, {"stall_ms", pressure.stall_ms},
               {"stall_at_us", pressure.stall_at},
               {"slow_idr_us", pressure.slow.idr}, {"slow_selected_us", pressure.slow.selected},
               {"stall_idr_us", pressure.stall.idr}, {"stall_selected_us", pressure.stall.selected},
               {"slow_next_us", pressure.slow.next}, {"stall_next_us", pressure.stall.next},
               {"max_gap_ms", max_gap / 1000}, {"last_late_ms", last_late},
               {"slow_zero_ms", memory.slow_quiet.ms()}, {"stall_zero_ms", memory.stall_quiet.ms()},
               {"mix_events", changes}, {"pauses", pauses}, {"resumes", resumes},
               {"mute_at", mute_at}, {"unmute_at", unmute_at}, {"muted_input", muted_input},
               {"muted_copies", memory.muted_copies}, {"copied", memory.copied}, {"starts", memory.starts},
               {"unequal_input", received.unequal}, {"unequal_output", memory.played.unequal},
               {"input", received.report()}, {"played", memory.played.report(true)}});
  }
};

template<class Read>
void run(int width, int height, const QString& color, const QString& listener, Read read) {
  require((listener == "A" || listener == "B") && (color == "pq" || color == "709"));
  const CastMedia media{{width, height}, color == "pq" ? 10 : 8, 420, color, false, true, true};
  (void)Format(media);
  Receiver receiver(media, listener);
  std::jthread decoder([&](std::stop_token stop) { receiver.background(stop, true); });
  std::jthread reporter([&](std::stop_token stop) { receiver.background(stop, false); });
  QByteArray frame;
  for (;;) {
    require(read(frame));
    {
      std::lock_guard lock(receiver.mutex);
      if (receiver.error) std::rethrow_exception(receiver.error);
    }
    if (frame.startsWith('{')) {
      require(frame.size() <= 4096);
      const auto event = QJsonDocument::fromJson(frame).object();
      if (event["op"] == "end") break;
      receiver.control(event);
    } else {
      receiver.packet(frame);
    }
  }
  {
    std::lock_guard lock(receiver.mutex);
    receiver.ending = true;
  }
  receiver.wake.notify_all();
  reporter.join();
  decoder.join();
  if (receiver.error) std::rethrow_exception(receiver.error);
  receiver.receipt();
}
}  // namespace dynamic_pipe

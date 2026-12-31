#pragma once

// Explicit, offline 4K60 PQ replay. Use the same product MFT and queue as the
// receiver. No HWND, render target, socket, microphone or output endpoint.
#include "windows_cast_recovery.hpp"
#include <QCryptographicHash>
#include <QScopeGuard>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace recovery::wall {
using Clock = VideoQueue::Clock;
constexpr int duration = 12;
inline double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

struct PcmCounts {
  quint32 previous{}, count{}, holes{}, repeats{}, zeroes{}, gap{};
  bool drive(HANDLE stop, const Audio::Pull& pull) {
    auto due = Clock::now();
    for (;;) {
      if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return true;
      std::array<quint32, 480> block{};
      const auto copied = pull(block.data(), 480);
      unsigned actual{};
      for (auto sample : block) {
        if (!sample) {
          if (previous) ++gap;
          continue;
        }
        // Count zeros only between two actual samples, not preroll or EOS.
        zeroes += gap;
        gap = 0;
        ++actual;
        if (sample <= previous) ++repeats;
        else holes += sample - previous - 1;
        previous = sample;
        ++count;
      }
      if (actual != copied) return false;
      due += 10ms;
      std::this_thread::sleep_until(due);
    }
  }
};

inline QJsonObject run(const std::vector<QByteArray>& cycle, bool slow) {
  const Format format(CastMedia{{3840, 2160}, 10, 420, "pq", true});
  Decoder decoder(format);
  VideoQueue queue(true);
  std::mutex mutex;
  std::condition_variable changed;
  PcmCounts counts;
  Audio audio([&](void* stop, const Audio::Pull& pull) { return counts.drive(stop, pull); });
  const auto drain = [&] {
    if (auto worker = audio.retire(); worker.joinable()) worker.join();
  };
  auto cleanup = qScopeGuard(drain);
  audio.schedule(-1, {});
  const auto start = Clock::now() + 20ms;
  const auto cutoff = start + std::chrono::seconds(duration) + 300ms;
  int peak{}, received{}, changes{};
  double latest{};
  std::exception_ptr error;
  bool failed = false;
  std::jthread producer([&](std::stop_token stop) {
    try {
      for (int tick = 0; tick < duration * 300 && !stop.stop_requested(); ++tick) {
        if (tick % 3 && tick % 5) continue;
        const auto pts = tick * second / 300;
        const auto due = start + std::chrono::microseconds(pts);
        std::this_thread::sleep_until(due);
        latest = std::max(latest, ms(Clock::now() - due));
        if (!(tick % 5)) {
          const int index = tick / 5;
          std::lock_guard lock(mutex);
          const auto clock = queue.clock_pts();
          require(queue.push(pts, index % 60 == 0, cycle[index % 360], Clock::now()));
          ++received;
          if (clock != queue.clock_pts()) {
            if (clock >= 0) ++changes;
            audio.schedule(queue.clock_pts(), queue.anchor());
          }
          auto copy = queue;
          int n = 0;
          while (!copy.empty()) {
            copy.pop();
            ++n;
          }
          peak = std::max(peak, n);
          changed.notify_one();
        }
        if (!(tick % 3)) {
          // Unique 32-bit stereo sample tags in place of sparse pulses.
          QByteArray block(1920, Qt::Uninitialized);
          for (quint32 i = 0; i < 480; ++i)
            qToLittleEndian<quint32>(quint32(tick / 3) * 480 + i + 1, block.data() + i * 4);
          require(audio.push(pts, block));
          std::lock_guard lock(mutex);
          queue.audio_received(pts, 480, Clock::now());
        }
      }
    } catch (...) {
      std::lock_guard lock(mutex);
      error = std::current_exception();
      failed = true;
      changed.notify_one();
    }
  });

  int handed{}, outputs{}, markers{}, resumes{}, resumed_outputs{}, dropped{}, accepted{};
  qint64 previous = -1, decoded = -1, last = -1, resume_pts = -1;
  double max_gap{}, age{}, max_age{}, work{}, resume_max{};
  auto submitted = start;
  const auto picture = [&](const Picture& p) {
    const int index = static_cast<int>((p.pts_us * 60 + second / 2) / second);
    require(p.pts_us == stamp(index) && p.pts_us > decoded && index < duration * 60);
    decoded = p.pts_us;
    ++outputs;
    const auto* row = p.data + 2128 * p.pitch;
    const auto marker = qFromLittleEndian<quint16>(row + (4 * (index % 360) + 10) * 2) >> 6;
    const auto background = qFromLittleEndian<quint16>(row + 2000 * 2) >> 6;
    if (marker > background + 20) ++markers;
  };
  for (;;) {
    std::unique_lock lock(mutex);
    changed.wait_until(lock, cutoff, [&] { return failed || !queue.empty(); });
    if (failed || Clock::now() >= cutoff) break;
    if (queue.empty()) continue;
    auto packet = queue.pop();
    lock.unlock();
    if (previous >= 0 && packet.pts - previous > 16'667) {
      require(packet.key);
      ++resumes;
      resume_pts = packet.pts;
    }
    previous = packet.pts;
    const auto before = Clock::now();
    const auto old = decoded;
    decoder.push(packet.pts, packet.key, packet.bytes, picture);
    work += ms(Clock::now() - before);
    ++handed;
    if (slow && before >= start + 2s && before < start + 6s)
      std::this_thread::sleep_until(before + 33'334us);
    if (decoded == old) continue;
    lock.lock();
    const auto group = queue.sync_pts();
    const auto due = queue.decoded_due(decoded, Clock::now());
    if (!due) {
      ++dropped;
      continue;
    }
    audio.decoded(decoded, queue.anchor());
    changed.wait_until(lock, std::min(cutoff, *due), [&] { return failed || group != queue.sync_pts(); });
    const auto now = Clock::now();
    if (failed || now >= cutoff) break;
    if (group != queue.sync_pts()) continue;
    require(decoded > last);
    if (accepted) max_gap = std::max(max_gap, ms(now - submitted));
    last = decoded;
    submitted = now;
    age = ms(now - start) - double(decoded) / 1000.;
    max_age = std::max(max_age, age);
    if (resume_pts >= 0 && decoded >= resume_pts) {
      ++resumed_outputs;
      resume_max = std::max(resume_max, ms(now - start) - double(resume_pts) / 1000.);
      resume_pts = -1;
    }
    ++accepted;
  }
  producer.join();
  if (error) std::rethrow_exception(error);
  drain();
  cleanup.dismiss();
  queue.reset();
  const auto live = outputs;
  decoder.drain(picture);
  require(audio.healthy() && received == duration * 60 && outputs == handed && accepted > 0);
  return {{"mode", slow ? "33ms_floor_2s_to_6s" : "natural"}, {"input", received},
          {"max_source_late_ms", latest}, {"queued_peak", peak}, {"clock_changes", changes},
          {"mft_inputs", handed}, {"live_outputs", live}, {"marker_matches", markers},
          {"idr_resumes", resumes}, {"resumed_outputs", resumed_outputs}, {"max_resume_age_ms", resume_max},
          {"late_discard", dropped}, {"accepted", accepted},
          {"decode_work_ms", work}, {"max_gap_ms", max_gap}, {"max_age_ms", max_age},
          {"last_pts_ms", double(last) / 1000.}, {"tail_age_ms", age},
          {"cutoff_after_last_ms", ms(cutoff - submitted)},
          {"audio_frames", qint64(counts.count)}, {"audio_missing", qint64(counts.holes)},
          {"audio_repeats", qint64(counts.repeats)}, {"internal_silence", qint64(counts.zeroes)}};
}
}  // namespace recovery::wall

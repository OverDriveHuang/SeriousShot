#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_audio_limits.hpp"

#include <QThreadPool>

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace hdrshot::windows_cast {
namespace {

using Microsoft::WRL::ComPtr;
using Event = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr unsigned rate = 48000;
constexpr unsigned stride = 4;  // S16LE left + right
constexpr unsigned capacity = rate * 120 / 1000;

// Absolute sample indices avoid accumulating rounding error across packets.
std::uint64_t sample_index(std::uint64_t us) {
  return us / 1'000'000 * rate + (us % 1'000'000 * rate + 500'000) / 1'000'000;
}

// Timed gaps share the same budget as PCM. Under pressure retain the latest
// 120 ms, even if the output device stalls. The ring stores complete frames.
class Fifo {
 public:
  void append(std::uint64_t gap, const char* bytes, unsigned frames) {
    const auto missing = gap - std::min(gap, underrun_);
    underrun_ = 0;
    if (missing >= capacity) {
      head_ = size_ = 0;
    } else if (missing) {
      put(nullptr, static_cast<unsigned>(missing));
    }
    put(bytes, frames);
  }

  unsigned pull(void* output, unsigned frames) {
    auto* dest = static_cast<char*>(output);
    const auto copied = std::min(frames, size_);
    const auto first = std::min(copied, capacity - head_);
    std::memcpy(dest, data_.data() + head_ * stride, first * stride);
    std::memcpy(dest + first * stride, data_.data(), (copied - first) * stride);
    std::memset(dest + copied * stride, 0, (frames - copied) * stride);
    head_ = (head_ + copied) % capacity;
    size_ -= copied;
    underrun_ += frames - copied;
    return copied;
  }

 private:
  void put(const char* bytes, unsigned frames) {
    const auto tail = (head_ + size_) % capacity;
    const auto first = std::min(frames, capacity - tail);
    auto* dest = data_.data() + tail * stride;
    if (bytes) {
      std::memcpy(dest, bytes, first * stride);
      std::memcpy(data_.data(), bytes + first * stride, (frames - first) * stride);
    } else {
      std::memset(dest, 0, first * stride);
      std::memset(data_.data(), 0, (frames - first) * stride);
    }
    size_ += frames;
    if (size_ > capacity) {
      head_ = (head_ + size_ - capacity) % capacity;
      size_ = capacity;
    }
  }

  std::array<char, capacity * stride> data_{};
  unsigned head_{}, size_{};
  std::uint64_t underrun_{};
};

// Leave room for sparse video (two delayed 500 ms frames), early delivery
// and a whole 250 ms callback. This is storage, not the normal playout lead.
// Tags preserve gaps across out-of-order packets and ring wraparound.
class TimedPcm {
  static constexpr unsigned timeline_frames = 2 * rate;

 public:
  using Clock = Audio::Clock;
  void clear() {
    ++serial;
    limits.reset();
    tags_.fill(0);
    cursor_.reset();
    buffered = false;
  }

  void schedule(qint64 pts, Clock::time_point due) {
    if (pts < 0 || (group >= 0 && (group != pts || ready))) clear();
    else if (follow_audible_clock && group == pts) limits.delay_before_first_pull(due_, due);
    group = pts;
    due_ = due;
    first_ = pts < 0 ? 0 : static_cast<qint64>(sample_index(pts));
    ready = false;
    cursor_.reset();
  }

  void put(qint64 start, const char* bytes, unsigned frames, Clock::time_point now) {
    auto head = std::max(first_, cursor_.value_or(first_));
    if (group >= 0) {
      const auto current = ready ? std::max(head, first_ + offset(now)) : head;
      // An invalid future timestamp must never displace valid buffered PCM.
      if (start + frames <= head || start + frames > current + timeline_frames) return;
      if (follow_audible_clock) head = current;
    }
    for (unsigned i = 0; i < frames; ++i) {
      const auto index = start + i;
      if (index < head) continue;
      const auto slot = static_cast<std::size_t>(index % timeline_frames);
      if (tags_[slot] > head && tags_[slot] != index + 1 &&
          (group >= 0 || tags_[slot] > index)) continue;
      tags_[slot] = index + 1;
      std::memcpy(data_.data() + slot * stride, bytes + i * stride, stride);
      buffered = true;
    }
  }

  unsigned pull(void* out, unsigned n, Clock::time_point audible, audio_detail::Delivery& delivery) {
    auto* bytes = static_cast<char*>(out);
    std::memset(bytes, 0, n * stride);
    if (!ready || group < 0 || due_ < Clock::time_point{}) return 0;
    const auto expected = first_ + offset(audible);
    // Padding and endpoint latency predict when the first output sample is
    // audible. Keep small callback jitter sample-contiguous. After a gap,
    // move forward to that prediction so retained PCM occupies its own slot.
    // The cursor cannot go backwards, including across a continuous mix cut.
    constexpr auto split_jitter_samples = rate / 500;  // 2 ms
    constexpr auto legacy_jitter_samples = rate / 20;  // 50 ms
    const auto jitter = follow_audible_clock ? split_jitter_samples : legacy_jitter_samples;
    if (!cursor_ || expected > *cursor_ + jitter) cursor_ = expected;
    delivery.first = *cursor_;
    delivery.serial = serial;
    unsigned copied = 0;
    for (unsigned i = 0; i < n; ++i) {
      const auto index = (*cursor_)++;
      if (index < first_) continue;
      const auto slot = static_cast<std::size_t>(index % timeline_frames);
      if (tags_[slot] != index + 1) continue;
      std::memcpy(bytes + i * stride, data_.data() + slot * stride, stride);
      tags_[slot] = 0;
      delivery.copied.set(i);
      ++copied;
    }
    return copied;
  }

  bool retain(qint64 cut, Clock::time_point now) {
    if (ready && cursor_) return limits.retain(cut, group, due_, now);
    return follow_audible_clock && !cursor_ && buffered && limits.retain(cut, group, due_, now, true);
  }

  audio_detail::Limits limits;
  std::uint64_t serial{1};
  bool ready{}, buffered{}, follow_audible_clock{};
  qint64 group{-1};

 private:
  qint64 offset(Clock::time_point time) const {
    if (time < Clock::time_point{} || due_ < Clock::time_point{}) return 0;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(time - due_).count();
    return us >= 0 ? static_cast<qint64>(sample_index(us)) : -static_cast<qint64>(sample_index(-us));
  }
  Clock::time_point due_{};
  qint64 first_{};
  std::optional<qint64> cursor_;
  std::array<qint64, timeline_frames> tags_{};
  std::array<char, timeline_frames * stride> data_{};
};

struct Mta {
  const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  ~Mta() { if (SUCCEEDED(result)) CoUninitialize(); }
};

bool play(HANDLE stop, const Audio::Submit& submit) {
  if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return true;
  Mta mta;
  if (FAILED(mta.result)) return false;
  Event ready(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
  ComPtr<IMMDeviceEnumerator> devices;
  ComPtr<IMMDevice> endpoint;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioRenderClient> renderer;
  if (!ready || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&devices))) ||
      FAILED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &endpoint)) ||
      FAILED(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &client)))
    return false;

  const WAVEFORMATEX format{WAVE_FORMAT_PCM, 2, rate, rate * stride, stride, 16, 0};
  constexpr DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST |
                          AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
  UINT32 buffer{};
  if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 300'000, 0, &format, nullptr)) ||
      FAILED(client->SetEventHandle(ready.get())) || FAILED(client->GetBufferSize(&buffer)) ||
      !buffer || buffer > rate || FAILED(client->GetService(IID_PPV_ARGS(&renderer))))
    return false;

  REFERENCE_TIME latency{};
  // Unknown latency still permits normal playback, never a retained tail.
  const bool measured = SUCCEEDED(client->GetStreamLatency(&latency)) &&
                        latency >= 0 && latency <= 10'000'000;
  const auto delay = std::chrono::microseconds(measured ? (latency + 9) / 10 : -1);
  auto fill = [&] {
    UINT32 padding{};
    if (FAILED(client->GetCurrentPadding(&padding)) || padding > buffer) return false;
    const auto free = buffer - padding;
    if (!free) return true;
    BYTE* output{};
    if (FAILED(renderer->GetBuffer(free, &output))) return false;
    const auto count = output && WaitForSingleObject(stop, 0) == WAIT_TIMEOUT
                           ? submit(output, free, padding, delay, {}) : 0;
    // No waits or driver queries between the last reversible check in submit
    // and the endpoint handoff. ReleaseBuffer itself is not cancellable.
    return SUCCEEDED(renderer->ReleaseBuffer(free, count ? 0 : AUDCLNT_BUFFERFLAGS_SILENT)) && output;
  };
  // A stalled Start must not replay media filled before the device ran.
  BYTE* prime{};
  if (FAILED(renderer->GetBuffer(buffer, &prime)) ||
      FAILED(renderer->ReleaseBuffer(buffer, AUDCLNT_BUFFERFLAGS_SILENT))) return false;
  if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return true;
  if (FAILED(client->Start())) return false;
  const HANDLE wait[]{stop, ready.get()};
  bool ok = true;
  for (;;) {
    const auto result = WaitForMultipleObjects(2, wait, FALSE, 1000);
    if (result == WAIT_OBJECT_0) break;
    if (result != WAIT_OBJECT_0 + 1 || !fill()) {
      ok = false;
      break;
    }
  }
  const auto stopped = client->Stop();
  const auto reset = client->Reset();
  return ok && SUCCEEDED(stopped) && SUCCEEDED(reset);
}

}  // namespace

struct Audio::Impl : std::enable_shared_from_this<Audio::Impl> {
  Impl(Endpoint output, Now stamp) : driver(std::move(output)), now(std::move(stamp)) {}
  // Only the worker resets stop, after the previous driver has returned.
  // A blocked device can have at most one pending replacement, never a
  // second simultaneous endpoint or a queue of superseded start commands.
  void revoke_locked() {
    ++epoch;
    requested = false;
    if (stop) SetEvent(stop.get());
    if (timed) timed->clear();
    fifo = {};
  }

  unsigned submit(std::uint64_t owner, void* out, unsigned n, unsigned padding,
                  std::chrono::microseconds latency, const std::function<void()>& before_commit) {
    using namespace std::chrono;
    if (!out || !n || n > rate) return 0;
    const auto silence = [&] {
      std::memset(out, 0, n * stride);
      return 0u;
    };
    const bool known = padding <= rate && latency >= 0us && latency <= 1s;
    const auto queued = nanoseconds((1'000'000'000LL * std::min(padding, rate) + rate - 1) / rate);
    const auto delay = queued + (known ? latency : 0us);
    const auto valid = [delay](Clock::time_point stamp) {
      return stamp >= Clock::time_point{} && stamp <= Clock::time_point::max() - delay;
    };
    audio_detail::Delivery delivery;
    unsigned count{};
    {
      std::scoped_lock guard(mutex);
      if (!requested || epoch != owner) return silence();
      if (!timed) return fifo.pull(out, n);
      const auto stamp = now();
      timed->limits.observe(stamp, known && valid(stamp));
      if (!valid(stamp)) return silence();
      count = timed->pull(out, n, stamp + delay, delivery);
    }
    // No media or device lock spans the simulated preemption. Re-read
    // permission, time and all intervening cuts at the final handoff.
    if (before_commit) before_commit();
    if (!count) return 0;
    std::scoped_lock guard(mutex);
    if (!requested || epoch != owner || timed->serial != delivery.serial) return silence();
    const auto stamp = now();
    timed->limits.observe(stamp, known && valid(stamp));
    if (!valid(stamp)) return silence();
    return timed->limits.check(delivery, static_cast<char*>(out), n, count, stamp + delay, known);
  }

  void run() {
    std::unique_lock lock(mutex);
    for (;;) {
      wake.wait(lock, [&] { return requested || retiring; });
      if (retiring) return;
      if (!ResetEvent(stop.get())) {
        retiring = true;
        failed = true;
        return;
      }
      const auto owner = epoch;
      lock.unlock();
      try {
        const Submit render = [weak = weak_from_this(), owner](void* out, unsigned n, unsigned padding,
                                                              std::chrono::microseconds latency,
                                                              const std::function<void()>& before) {
          if (auto state = weak.lock()) return state->submit(owner, out, n, padding, latency, before);
          if (out && n <= rate) std::memset(out, 0, n * stride);
          return 0u;
        };
        if (driver) driver(stop.get(), render);
        else play(stop.get(), render);
      } catch (...) {
        // Apply errors only to a still-current driver below.
      }
      lock.lock();
      if (epoch == owner) {
        // Even a successful return before cancellation lost the endpoint.
        revoke_locked();
        failed = true;
      }
    }
  }

  Endpoint driver;
  Now now;
  std::unique_ptr<TimedPcm> timed;
  Event stop{nullptr, CloseHandle};
  std::condition_variable wake;
  std::uint64_t epoch{};
  bool requested{}, retiring{};
  std::mutex mutex;
  Fifo fifo;
  std::atomic<bool> failed{};
  bool muted{};
  std::optional<std::uint64_t> next;
};

Audio::Audio() : Audio(Driver{}) {}
Audio::Audio(Driver driver) : Audio(std::move(driver), Clock::now) {}
Audio::Audio(Driver driver, Now now)
    : Audio(driver ? Endpoint([run = std::move(driver)](void* stop, const Submit& submit) {
        return run(stop, [submit](void* out, unsigned n) {
          return submit(out, n, 0, std::chrono::microseconds{}, {});
        });
      }) : Endpoint{}, std::move(now)) {}
Audio::Audio(Endpoint driver, Now now) : impl_(std::make_shared<Impl>(std::move(driver), std::move(now))) {}
Audio::~Audio() {
  // Standalone users (without a receiver retirement barrier) may also be
  // destroyed during a slow Stop. The worker owns only its private state.
  if (auto worker = retire(); worker.joinable())
    QThreadPool::globalInstance()->start([thread = std::move(worker)]() mutable { thread.join(); });
}

std::thread Audio::retire() {
  std::scoped_lock lock(impl_->mutex);
  impl_->retiring = impl_->muted = true;
  impl_->revoke_locked();
  impl_->wake.notify_one();
  return std::move(worker_);
}

bool Audio::request_locked() {
  if (impl_->requested) return true;
  if (!worker_.joinable()) {
    impl_->stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!impl_->stop) return false;
    try {
      worker_ = std::thread([state = impl_] { state->run(); });
    } catch (...) {
      return false;
    }
  }
  impl_->requested = true;
  impl_->wake.notify_one();
  return true;
}

void Audio::schedule(qint64 pts, Clock::time_point due, bool follow_audible_clock) {
  auto& state = *impl_;
  std::scoped_lock lock(state.mutex);
  if (state.retiring) return;
  if (!state.timed) state.timed = std::make_unique<TimedPcm>();
  state.timed->follow_audible_clock = follow_audible_clock;
  state.timed->schedule(pts, due);
  if (pts >= 0 && state.timed->buffered && !state.muted && !request_locked()) state.failed = true;
}

void Audio::decoded(qint64 pts, Clock::time_point adjusted) {
  auto& state = *impl_;
  std::scoped_lock lock(state.mutex);
  if (state.timed && state.timed->group >= 0 && pts >= state.timed->group && !state.timed->ready) {
    if (adjusted != Clock::time_point{}) state.timed->schedule(state.timed->group, adjusted);
    state.timed->ready = true;
  }
}

bool Audio::push(qint64 pts_us, const QByteArray& pcm) {
  auto& state = *impl_;
  std::scoped_lock lock(state.mutex);
  if (state.retiring) return false;
  // A single 1024-sample callback at 8 kHz can arrive as 6144 stereo frames.
  const unsigned packet_limit = state.timed ? rate / 4 : capacity;
  if (!healthy() || pts_us < 0 || pcm.isEmpty() || pcm.size() % stride || pcm.size() > packet_limit * stride)
    return false;
  const auto first = sample_index(static_cast<std::uint64_t>(pts_us));
  const auto frames = static_cast<unsigned>(pcm.size() / stride);
  if (state.timed) {
    if (state.muted) return true;
    if (!state.timed->limits.accept(pts_us, frames)) return false;
    state.timed->put(static_cast<qint64>(first), pcm.constData(), frames, state.now());
    if (state.timed->group < 0 || !state.timed->buffered) return true;
    if (!request_locked()) state.failed = true;
    return healthy();
  }
  if (state.next && first < *state.next) return false;
  const auto gap = first - state.next.value_or(first);
  state.next = first + frames;
  if (state.muted) return true;

  // The first packet following unmute establishes a new FIFO anchor.
  state.fifo.append(state.requested ? gap : 0, pcm.constData(), frames);
  if (!request_locked()) state.failed = true;
  return healthy();
}

void Audio::mute(bool muted) {
  std::scoped_lock lock(impl_->mutex);
  if (impl_->retiring || impl_->muted == muted) return;
  impl_->muted = muted;
  if (muted) impl_->revoke_locked();
}

bool Audio::healthy() const { return !impl_->failed.load(); }

bool Audio::switch_mix(qint64 cut_us) {
  std::scoped_lock lock(impl_->mutex);
  if (impl_->retiring) return false;
  if (impl_->requested && !impl_->muted && !impl_->failed && impl_->timed &&
      impl_->timed->retain(cut_us, impl_->now())) return true;
  impl_->revoke_locked();
  impl_->failed = false;
  impl_->next.reset();
  return false;
}

void Audio::clear_mix(bool new_generation) {
  std::scoped_lock lock(impl_->mutex);
  if (impl_->retiring) return;
  impl_->revoke_locked();
  impl_->failed = false;
  impl_->next.reset();
  if (new_generation) {
    if (!impl_->timed) impl_->timed = std::make_unique<TimedPcm>();
    impl_->timed->schedule(-1, {});
  }
}

}  // namespace hdrshot::windows_cast

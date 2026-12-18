#include "platform/windows/windows_recording_audio.hpp"
#include "platform/windows/windows_recording_mp4.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <mutex>
#include <source_location>
#include <stdexcept>
#include <thread>
#include <utility>

namespace hdrshot::windows_recording {

SystemDownmix::SystemDownmix(unsigned channels, std::uint32_t mask) {
  if (channels == 1) {
    gains_.push_back({1.f, 1.f});
    return;
  }
  constexpr float surround = .7071f;
  constexpr auto left = SPEAKER_BACK_LEFT | SPEAKER_FRONT_LEFT_OF_CENTER | SPEAKER_SIDE_LEFT |
                        SPEAKER_TOP_FRONT_LEFT | SPEAKER_TOP_BACK_LEFT;
  constexpr auto right = SPEAKER_BACK_RIGHT | SPEAKER_FRONT_RIGHT_OF_CENTER | SPEAKER_SIDE_RIGHT |
                         SPEAKER_TOP_FRONT_RIGHT | SPEAKER_TOP_BACK_RIGHT;
  // Missing or inconsistent masks cannot identify an LFE. Keep the first
  // pair and fold additional channels into both sides rather than lose one.
  const bool mapped = static_cast<unsigned>(std::popcount(mask)) == channels &&
                      !(mask & (SPEAKER_RESERVED | SPEAKER_ALL));
  gains_.reserve(channels);
  for (unsigned i = 0; i < channels; ++i) {
    // WAVEFORMATEXTENSIBLE interleaves in ascending speaker-bit order.
    const auto speaker = mapped ? mask & (0u - mask)
                                : i == 0 ? SPEAKER_FRONT_LEFT : i == 1 ? SPEAKER_FRONT_RIGHT : 0u;
    if (mapped) mask &= mask - 1;
    if (speaker == SPEAKER_FRONT_LEFT) gains_.push_back({1.f, 0.f});
    else if (speaker == SPEAKER_FRONT_RIGHT) gains_.push_back({0.f, 1.f});
    else if (speaker == SPEAKER_LOW_FREQUENCY) gains_.push_back({});
    else if (speaker & left) gains_.push_back({surround, 0.f});
    else if (speaker & right) gains_.push_back({0.f, surround});
    else gains_.push_back({surround, surround});
  }
}

namespace {
using namespace recording_media;
using namespace std::chrono_literals;
using Microsoft::WRL::ComPtr;
using Path = std::filesystem::path;
using Point = RecordingClock::time_point;
using Diagnostic = RecordingDiagnostic;
using Location = std::source_location;

constexpr auto fresh = 150ms;
constexpr auto no_progress = 500ms;
constexpr auto warmup = 2500ms;
constexpr std::size_t max_packets = 2048;

RecordingAudioSource audio_source(Source source) {
  return source == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone;
}

Diagnostic problem(Source source, const char* reason, Location origin = Location::current()) {
  Diagnostic d{Diagnostic::Kind::fault, audio_source(source), reason};
  d.origin = origin;
  return d;
}

Diagnostic native_failure(Source source, HRESULT hr, const char* api, Location origin = Location::current()) {
  auto d = problem(source, "wasapi", origin);
  d.api = api;
  d.hresult = static_cast<std::uint32_t>(hr);
  return d;
}

SourceState state_for(const Diagnostic& d) {
  if (d.hresult) {
    auto hr = static_cast<HRESULT>(*d.hresult);
    if (hr == E_ACCESSDENIED) return SourceState::unauthorized;
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
        hr == AUDCLNT_E_SERVICE_NOT_RUNNING || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
      return SourceState::disconnected;
  }
  return SourceState::interrupted;
}

struct Packet {
  UINT64 position{};
  Time time{};
  UINT32 frames{};
  DWORD flags{};
  std::vector<float> samples;
};

// All COM interfaces, including the silent loopback driver and borrowed
// capture buffers, stay on the endpoint's own MTA thread.
class Endpoint {
 public:
  explicit Endpoint(Source id) : source(id) {}
  const Source source;
  unsigned rate{};
  std::optional<Packet> previous;
  std::chrono::milliseconds interval{10};
  Point poll_start{};
  Time poll_interval{};

  void open(bool start, const AudioCapture::ClientFactory& factory = {}) {
    const bool system = source == Source::system;
    if (factory) {
      capture.Attach(factory(source));
      if (!capture) throw problem(source, "packet_format");
      channels = system ? 2 : 1;
      if (system) downmix = SystemDownmix(channels, 0);
      rate = audio_sample_rate;
      floating = true;
      capture_capacity = rate / 5;
      return;
    }
    ComPtr<IMMDeviceEnumerator> devices;
    require_api(
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&devices)),
        "enumerator");
    ComPtr<IMMDevice> device;
    require_api(devices->GetDefaultAudioEndpoint(system ? eRender : eCapture, eConsole, &device),
                "default_device");
    require_api(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &client),
                "capture_activate");
    WAVEFORMATEX* raw = nullptr;
    require_api(client->GetMixFormat(&raw), "mix_format");
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
    if (!raw) throw problem(source, "packet_format");
    channels = raw->nChannels;
    rate = raw->nSamplesPerSec;
    auto tag = raw->wFormatTag;
    std::uint32_t mask{};
    if (tag == WAVE_FORMAT_EXTENSIBLE && raw->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
      const auto* extended = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(raw);
      tag = static_cast<WORD>(extended->SubFormat.Data1);
      mask = extended->dwChannelMask;
    }
    floating = tag == WAVE_FORMAT_IEEE_FLOAT && raw->wBitsPerSample == 32;
    if (!channels || !rate || rate > 1'000'000'000 || raw->nBlockAlign != channels * (floating ? 4u : 2u) ||
        (!floating && !(tag == WAVE_FORMAT_PCM && raw->wBitsPerSample == 16)))
      throw problem(source, "packet_format");
    // Probing must not briefly start a stream: some drivers then withhold
    // packets from the actual recording session.
    if (!start) {
      WAVEFORMATEX* closest = nullptr;
      auto hr = client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, raw, &closest);
      CoTaskMemFree(closest);
      require_api(hr, "format_support");
      if (hr != S_OK) throw problem(source, "packet_format");
      return;
    }
    if (system) downmix = SystemDownmix(channels, mask);
    constexpr REFERENCE_TIME buffer = 2'000'000;
    require_api(client->Initialize(AUDCLNT_SHAREMODE_SHARED, system ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0,
                                   buffer, 0, raw, nullptr), "capture_initialize");
    require_api(client->GetService(IID_PPV_ARGS(&capture)), "capture_service");
    REFERENCE_TIME period{};
    require_api(client->GetDevicePeriod(&period, nullptr), "device_period");
    require_api(client->GetBufferSize(&capture_capacity), "capture_size");
    auto capacity = capture_capacity;
    if (system) {
      // An idle render engine may send no loopback packets at all. Only
      // actual captured packets establish silence/coverage.
      require_api(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, &driver),
                  "render_activate");
      require_api(driver->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, buffer, 0, raw, nullptr),
                  "render_initialize");
      require_api(driver->GetBufferSize(&render_capacity), "render_size");
      require_api(driver->GetService(IID_PPV_ARGS(&render)), "render_service");
      feed();
      require_api(driver->Start(), "render_start");
      driver_started = true;
      capacity = std::min(capacity, render_capacity);
    }
    const auto half_buffer = std::chrono::milliseconds(500LL * capacity / rate);
    interval = std::clamp(std::min(std::chrono::milliseconds(period / 10'000), half_buffer), 1ms, 10ms);
    require_api(client->Start(), "capture_start");
    client_started = true;
  }

  void stop(const auto& report) {
    auto cleanup = [&](HRESULT hr, const char* api, Location origin = Location::current()) {
      if (FAILED(hr)) {
        auto d = native_failure(source, hr, api, origin);
        d.kind = Diagnostic::Kind::cleanup;
        report(std::move(d));
      }
    };
    if (client_started) cleanup(client->Stop(), "capture_stop");
    if (driver_started) cleanup(driver->Stop(), "render_stop");
  }

  void feed() {
    if (!render) return;
    UINT32 used{};
    require_api(driver->GetCurrentPadding(&used), "render_padding");
    if (used >= render_capacity) return;
    BYTE* bytes{};
    require_api(render->GetBuffer(render_capacity - used, &bytes), "render_get_buffer");
    require_api(render->ReleaseBuffer(render_capacity - used, AUDCLNT_BUFFERFLAGS_SILENT),
                "render_release_buffer");
  }

  // Report the primary fault before ReleaseBuffer. If release also fails,
  // preserve both observations and never reuse an unconfirmed anchor.
  std::optional<Packet> read(const auto& report) {
    Packet packet;
    BYTE* bytes{};
    UINT64 qpc{};
    auto hr = require_api(capture->GetBuffer(&bytes, &packet.frames, &packet.flags, &packet.position, &qpc),
                          "capture_get_buffer");
    if (hr == AUDCLNT_S_BUFFER_EMPTY) return {};
    struct Lease {
      IAudioCaptureClient* owner;
      UINT32 frames;
      ~Lease() { if (owner) owner->ReleaseBuffer(frames); }
    } lease{capture.Get(), packet.frames};
    bool broken = false;
    bool valid = packet.frames != 0;
    if (valid) {
      try {
        decode(packet, bytes, qpc);
        if (auto d = discontinuity(packet)) {
          broken = true;
          report(describe(std::move(*d), &packet));
          previous.reset();
        }
      } catch (Diagnostic& d) {
        valid = false;
        broken = true;
        report(describe(std::move(d), &packet));
        previous.reset();
      }
    }
    lease.owner = nullptr;
    try {
      require_api(capture->ReleaseBuffer(packet.frames), "capture_release_buffer");
    } catch (Diagnostic& d) {
      if (broken) d.kind = Diagnostic::Kind::cleanup;
      throw describe(std::move(d), &packet);
    }
    if (!valid) return {};
    last_clock = packet.time;
    return packet;
  }

  Diagnostic describe(Diagnostic d, const Packet* packet = nullptr) const {
    if (rate) d.rate_hz = rate;
    if (capture_capacity) d.capture_capacity_frames = capture_capacity;
    if (render_capacity) d.render_capacity_frames = render_capacity;
    d.poll_target_ns = Time(interval).count();
    if (poll_start != Point{}) d.poll_interval_ns = std::max(poll_interval, Time(d.at - poll_start)).count();
    if (previous) {
      d.prev_position = previous->position;
      d.prev_frames = previous->frames;
      if (packet && packet->time.count()) d.qpc_delta_ns = (packet->time - previous->time).count();
    }
    if (packet) {
      d.flags = packet->flags;
      d.position = packet->position;
      d.frames = packet->frames;
    }
    return d;
  }

 private:
  HRESULT require_api(HRESULT hr, const char* api, Location origin = Location::current()) const {
    if (FAILED(hr)) throw native_failure(source, hr, api, origin);
    return hr;
  }

  void decode(Packet& packet, const BYTE* bytes, UINT64 qpc) {
    if ((packet.flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || !qpc || qpc > INT64_MAX / 100)
      throw problem(source, "packet_time");
    packet.time = Time(qpc * 100);  // WASAPI QPC in 100 ns, same epoch as MSVC steady_clock.
    auto ahead = Point(packet.time) - RecordingClock::now();
    if (ahead > fresh) {
      auto d = problem(source, "future_clock");
      d.observed = Time(ahead).count();
      d.limit = Time(fresh).count();
      throw d;
    }
    if (packet.time <= last_clock) {
      auto d = problem(source, "clock_regression");
      d.observed = packet.time.count();
      d.expected = last_clock.count();
      throw d;
    }
    const bool silent = packet.flags & AUDCLNT_BUFFERFLAGS_SILENT;
    if (packet.frames > capture_capacity || packet.position > UINT64_MAX - packet.frames || (!bytes && !silent))
      throw problem(source, "packet_format");
    const bool system = source == Source::system;
    packet.samples.reserve(std::size_t(packet.frames) * (system ? 2u : 1u));
    auto sample = [&](std::size_t index) {
      if (silent) return 0.f;
      return floating ? reinterpret_cast<const float*>(bytes)[index]
                      : reinterpret_cast<const short*>(bytes)[index] / 32768.f;
    };
    for (std::size_t i = 0; i < packet.frames; ++i) {
      auto base = i * channels;
      if (system) {
        const auto frame = downmix.mix([&](std::size_t c) { return sample(base + c); });
        packet.samples.insert(packet.samples.end(), {frame.left, frame.right});
      } else {
        float mono{};
        for (unsigned c = 0; c < channels; ++c) mono += sample(base + c);
        packet.samples.push_back(mono / channels);
      }
    }
    if (std::any_of(packet.samples.begin(), packet.samples.end(), [](float v) { return !std::isfinite(v); }))
      throw problem(source, "packet_format");
  }

  std::optional<Diagnostic> discontinuity(const Packet& packet) const {
    if (!previous) return {};
    const auto expected = previous->position + previous->frames;
    if (expected != packet.position) {
      auto d = problem(source, "device_position");
      if (expected <= INT64_MAX) d.expected = static_cast<std::int64_t>(expected);
      if (packet.position <= INT64_MAX) d.observed = static_cast<std::int64_t>(packet.position);
      if (packet.position < expected) throw d;
      return d;
    }
    if (packet.flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)
      return problem(source, "data_discontinuity");
    const auto nominal = Time(1'000'000'000LL * previous->frames / rate);
    const auto elapsed = packet.time - previous->time;
    if (elapsed >= nominal * 2 || elapsed <= nominal / 2) {
      auto d = problem(source, "clock_delta");
      d.observed = elapsed.count();
      d.expected = nominal.count();
      d.limit = (elapsed > nominal ? nominal * 2 : nominal / 2).count();
      return d;
    }
    return {};
  }

  SystemDownmix downmix;
  unsigned channels{};
  bool floating{}, driver_started{}, client_started{};
  Time last_clock{};
  UINT32 capture_capacity{}, render_capacity{};
  ComPtr<IAudioClient> client, driver;
  ComPtr<IAudioCaptureClient> capture;
  ComPtr<IAudioRenderClient> render;
};

struct Lane {
  explicit Lane(Source id) : source(id) {}
  const Source source;
  std::deque<AudioInputEvent> queue;
  std::optional<AudioInputEvent> overflow;
  // A terminal device failure must survive a full FIFO and its overflow
  // marker. No subsequent packet can be produced on this endpoint.
  std::optional<AudioInputEvent> terminal_event;
  std::optional<std::size_t> taken;
  std::size_t frames{}, max_frames{};
  Point anchor{}, progress{};
  bool timed_out{}, terminal{};

  std::size_t size() const { return queue.size() + taken.has_value(); }

  void stats(Diagnostic& d) const {
    d.queued_packets = size();
    d.max_packets = max_packets;
    d.queued_frames = frames;
    d.max_frames = max_frames;
  }
};
}  // namespace

RecordingAudioStatus probe_audio_source(RecordingAudioSource which, RecordingDiagnostic* problem_out) {
  const auto source = which == RecordingAudioSource::system ? Source::system : Source::microphone;
  try {
    Endpoint endpoint(source);
    endpoint.open(false);
    return RecordingAudioStatus::available;
  } catch (Diagnostic& d) {
    auto status = state_for(d) == SourceState::unauthorized ? RecordingAudioStatus::permission_denied
                                                           : RecordingAudioStatus::unavailable;
    d.phase = "probe";
    if (problem_out) *problem_out = std::move(d);
    return status;
  }
}

struct AudioCapture::Impl {
  explicit Impl(ClientFactory clients) : factory(std::move(clients)) {}

  ClientFactory factory;
  std::mutex mutex;
  std::condition_variable changed;
  std::array<Lane, 2> lanes{Lane(Source::system), Lane(Source::microphone)};
  std::vector<Lane*> selected;
  std::chrono::milliseconds interval{10};
  bool ready{}, closed{};
  Time cutoff{Time::max()};
  std::optional<Diagnostic> first;
  std::optional<AudioInterruption> error;
  std::vector<Diagnostic> cleanup;
  std::size_t exited{};
  std::vector<std::jthread> workers;

  Lane& lane(Source source) { return lanes[source == Source::system ? 0 : 1]; }

  // Called under mutex. An overflow consumes one reserved notification
  // slot, ordered after all accepted input and before any later packet.
  void fault(Lane& input, Diagnostic d) {
    d.phase = ready ? "capture" : "startup";
    input.stats(d);
    if (d.kind == Diagnostic::Kind::fault && (!first || d.at < first->at)) first = d;
    const auto state = state_for(d);
    if (state == SourceState::unauthorized || state == SourceState::disconnected) input.terminal = true;
    if (input.terminal && input.overflow) {
      input.terminal_event = AudioInputEvent{d.at, {}, std::move(d), state};
    } else if (input.overflow) {
      if (d.reason == "ingress_full") ++*input.overflow->diagnostic->count;
    } else if (input.size() == max_packets || d.reason == "ingress_full") {
      d.count = 1;
      input.overflow = AudioInputEvent{d.at, {}, std::move(d), state};
    } else {
      input.queue.push_back({d.at, {}, std::move(d), state});
    }
  }

  // Also run from the consumer's heartbeat. A blocked GetBuffer cannot
  // announce its own timeout. Backdate the observation to the deadline
  // when a late video submission spans the first-frame decision.
  void timeout(Lane& input, Point now) {
    if (!ready || closed || input.timed_out || input.terminal || input.progress == Point{} ||
        input.anchor.time_since_epoch() >= cutoff || now < input.progress + no_progress)
      return;
    input.timed_out = true;
    auto d = problem(input.source, "source_timeout");
    d.at = input.progress + no_progress;
    d.observed = Time(now - input.progress).count();
    d.limit = Time(no_progress).count();
    fault(input, std::move(d));
  }

  void admit(Lane& input, const Packet& next, std::optional<Packet>& previous) {
    auto now = RecordingClock::now();
    std::optional<PcmBlock> block;
    if (previous) {
      DeviceSpan span{previous->position, next.position, {previous->time, next.time}};
      block = PcmBlock{span.source_time, std::move(previous->samples), DevicePacketTiming{span, previous->position}};
    }
    std::lock_guard lock(mutex);
    if (closed) return;
    if (!ready) {
      // The latest packet becomes the first candidate; no video can be
      // accepted until all selected endpoints have a fresh anchor.
      input.anchor = Point(next.time);
      input.progress = std::min(input.anchor, now);
      changed.notify_all();
      return;
    }
    timeout(input, now);
    input.anchor = Point(next.time);
    if (!block || block->source_time.begin >= cutoff) return;
    if (input.overflow || input.size() == max_packets || previous->frames > input.max_frames - input.frames) {
      fault(input, problem(input.source, "ingress_full"));
      return;
    }
    input.frames += previous->frames;
    input.queue.push_back({now, std::move(block), {}});
    // Old packets returned after a driver stall do not buy another full
    // grace interval. Do not count future anchors as progress yet.
    input.progress = std::min(input.anchor, now);
    if (input.progress + no_progress > now) input.timed_out = false;
  }

  void run(Lane& input) {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
      Endpoint endpoint(input.source);
      auto report = [&](Diagnostic d) {
        std::lock_guard lock(mutex);
        if ((closed || !ready) && d.kind == Diagnostic::Kind::cleanup) {
          d.phase = "finish";
          cleanup.push_back(std::move(d));
          return;
        }
        if (closed) return;
        timeout(input, d.at);
        fault(input, std::move(d));
        changed.notify_all();
      };
      try {
        if (FAILED(com)) throw native_failure(input.source, com, "com_initialize");
        endpoint.open(true, factory);
        {
          std::lock_guard lock(mutex);
          input.max_frames = 2ULL * endpoint.rate;
          interval = std::min(interval, endpoint.interval);
        }
        for (;;) {
          {
            std::lock_guard lock(mutex);
            if (closed) break;
          }
          auto now = RecordingClock::now();
          if (endpoint.poll_start != Point{}) endpoint.poll_interval = now - endpoint.poll_start;
          endpoint.poll_start = now;
          unsigned packets = 0;
          try {
            endpoint.feed();
            for (; packets < 64; ++packets) {
              {
                std::lock_guard lock(mutex);
                if (closed) break;
              }
              auto next = endpoint.read(report);
              if (!next) break;
              admit(input, *next, endpoint.previous);
              endpoint.previous = std::move(next);
            }
          } catch (Diagnostic& d) {
            auto state = state_for(d);
            report(endpoint.describe(std::move(d)));
            endpoint.previous.reset();
            if (state == SourceState::unauthorized || state == SourceState::disconnected) break;
          }
          if (packets == 64) continue;
          std::unique_lock lock(mutex);
          if (changed.wait_for(lock, endpoint.interval, [&] { return closed; })) break;
        }
      } catch (Diagnostic& d) {
        report(endpoint.describe(std::move(d)));
      } catch (...) {
        report(problem(input.source, "pcm_rejected"));
      }
      endpoint.stop([&](Diagnostic d) {
        d.phase = "finish";
        std::lock_guard lock(mutex);
        cleanup.push_back(std::move(d));  // At most one per started stream.
      });
    }
    if (SUCCEEDED(com)) CoUninitialize();
    {
      std::lock_guard lock(mutex);
      ++exited;
    }
    changed.notify_all();
  }
};

AudioCapture::AudioCapture(std::uint64_t attempt, Selection selection) : AudioCapture(attempt, selection, {}) {}

AudioCapture::AudioCapture(std::uint64_t, Selection selection, ClientFactory factory)
    : impl_(std::make_unique<Impl>(std::move(factory))) {
  if (selection.system) impl_->selected.push_back(&impl_->lane(Source::system));
  if (selection.microphone) impl_->selected.push_back(&impl_->lane(Source::microphone));
}

AudioCapture::~AudioCapture() {
  close();
  impl_->workers.clear();
}

void AudioCapture::open() {
  auto& state = *impl_;
  if (state.selected.empty()) return;
  auto begin = RecordingClock::now();
  auto deadline = begin + warmup;
  for (auto* input : state.selected)
    state.workers.emplace_back([&state, input] { state.run(*input); });

  std::unique_lock lock(state.mutex);
  while (!state.closed && !state.first) {
    auto now = RecordingClock::now();
    auto start = now;
    Lane* waiting = nullptr;
    for (auto* input : state.selected) {
      if (input->anchor == Point{} || now - input->anchor > fresh) waiting = input;
      start = std::max(start, input->anchor);
    }
    if (!waiting && now <= deadline) {
      state.ready = true;
      state.changed.wait_until(lock, start, [&] { return state.closed || state.first.has_value(); });
      break;
    }
    if (now >= deadline) {
      auto& input = waiting ? *waiting : *state.selected.front();
      auto d = problem(input.source, "first_packet_timeout");
      d.at = deadline;
      d.observed = Time(now - begin).count();
      d.limit = Time(warmup).count();
      state.fault(input, std::move(d));
      break;
    }
    state.changed.wait_until(lock, deadline);
  }
  if (state.first) {
    const auto& d = *state.first;
    const auto source = d.source == RecordingAudioSource::system ? Source::system : Source::microphone;
    state.error = AudioInterruption{source, state_for(d), d.reason};
    state.closed = true;
    state.changed.notify_all();
  }
}

const std::optional<AudioInterruption>& AudioCapture::failure() const { return impl_->error; }

std::chrono::milliseconds AudioCapture::service_interval() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->interval;
}

std::optional<RecordingDiagnostic> AudioCapture::first_fault() const {
  std::lock_guard lock(impl_->mutex);
  const auto now = RecordingClock::now();
  for (auto* lane : impl_->selected) impl_->timeout(*lane, now);
  return impl_->first;
}

std::size_t AudioCapture::buffered(Source source) const {
  std::lock_guard lock(impl_->mutex);
  auto& input = impl_->lane(source);
  impl_->timeout(input, RecordingClock::now());
  return input.queue.size() + input.overflow.has_value() + input.terminal_event.has_value();
}

std::optional<AudioInputEvent> AudioCapture::take(Source source) {
  std::lock_guard lock(impl_->mutex);
  auto& input = impl_->lane(source);
  if (input.taken || (input.queue.empty() && !input.overflow && !input.terminal_event)) return {};
  if (input.queue.empty()) {
    input.taken = 0;
    return std::exchange(input.overflow ? input.overflow : input.terminal_event, {});
  }
  auto event = std::move(input.queue.front());
  input.queue.pop_front();
  input.taken = event.block ? event.block->interleaved.size() / (source == Source::system ? 2 : 1) : 0;
  return event;
}

void AudioCapture::consume(Source source) {
  std::lock_guard lock(impl_->mutex);
  auto& input = impl_->lane(source);
  if (!input.taken) return;
  input.frames -= *input.taken;
  input.taken.reset();
  if (input.overflow) {
    input.queue.push_back(std::move(*input.overflow));
    input.overflow.reset();
  }
}

Point AudioCapture::last_progress(Source source) const {
  std::lock_guard lock(impl_->mutex);
  return impl_->lane(source).progress;
}

void AudioCapture::set_cutoff(Time cutoff) {
  std::lock_guard lock(impl_->mutex);
  impl_->cutoff = std::min(impl_->cutoff, cutoff);
}

void AudioCapture::close() {
  {
    std::lock_guard lock(impl_->mutex);
    impl_->closed = true;
  }
  impl_->changed.notify_all();
}

std::vector<RecordingDiagnostic> AudioCapture::take_cleanup() {
  std::unique_lock lock(impl_->mutex);
  impl_->changed.wait_for(lock, 30ms, [&] { return impl_->exited == impl_->workers.size(); });
  return std::exchange(impl_->cleanup, {});
}

namespace {
Diagnostic writer_fault(bool pcm, Point at = RecordingClock::now(), Location origin = Location::current()) {
  Diagnostic d{.kind = pcm ? Diagnostic::Kind::fatal : Diagnostic::Kind::cleanup,
               .reason = pcm ? "recording_media_stalled" : "recording_finalize", .at = at};
  d.origin = origin;
  return d;
}

Diagnostic writer_timeout(bool pcm, Point deadline, Time limit, Location origin = Location::current()) {
  auto d = writer_fault(pcm, deadline, origin);
  d.limit = limit.count();
  d.observed = Time(RecordingClock::now() - deadline + limit).count();
  return d;
}

struct ApiError {
  Diagnostic fault;
  std::string detail;
};

void check(HRESULT hr, const char* stage, Location origin = Location::current()) {
  if (SUCCEEDED(hr)) return;
  auto d = writer_fault(false, RecordingClock::now(), origin);
  d.hresult = static_cast<std::uint32_t>(hr);
  throw ApiError{std::move(d), std::format("{} (HRESULT 0x{:08X})", stage, static_cast<unsigned>(hr))};
}

struct Encoder {
  ComPtr<IMFSinkWriter> sink;
  DWORD stream{};
  std::ifstream pcm;
  unsigned channels;
  Encoder(const Path& input, const Path& path, unsigned channel_count) : channels(channel_count) {
    pcm.exceptions(std::ios::failbit | std::ios::badbit);
    pcm.open(input, std::ios::binary);
    ComPtr<IMFAttributes> attrs;
    check(MFCreateAttributes(&attrs, 1), "AAC attributes");
    check(attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE), "AAC offline encoding");
    check(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &sink), "AAC sink");
    for (bool encoded : {true, false}) {
      ComPtr<IMFMediaType> type;
      check(MFCreateMediaType(&type), "AAC type");
      check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "AAC major type");
      check(type->SetGUID(MF_MT_SUBTYPE, encoded ? MFAudioFormat_AAC : MFAudioFormat_PCM), "AAC subtype");
      check(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16), "AAC bit depth");
      check(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, audio_sample_rate), "AAC rate");
      check(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels), "AAC channels");
      check(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                            channels * (encoded ? 12000 : 2 * audio_sample_rate)),
            "AAC bitrate");
      if (encoded) {
        check(sink->AddStream(type.Get(), &stream), "AAC stream");
      } else {
        check(type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 2 * channels), "PCM alignment");
        check(sink->SetInputMediaType(stream, type.Get(), nullptr), "PCM input");
      }
    }
    check(sink->BeginWriting(), "AAC begin");
  }
  void submit(FrameIndex offset, DWORD count) {
    auto ticks = [](FrameIndex frame) {
      return static_cast<LONGLONG>(frame * 10'000'000 / audio_sample_rate);
    };

    const DWORD length = count * channels * 2;
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    check(MFCreateSample(&sample), "AAC sample");
    check(MFCreateMemoryBuffer(length, &buffer), "AAC buffer");
    BYTE* data{};
    check(buffer->Lock(&data, nullptr, nullptr), "AAC lock");
    try {
      pcm.read(reinterpret_cast<char*>(data), length);
    } catch (...) {
      buffer->Unlock();
      throw;
    }
    check(buffer->Unlock(), "AAC unlock");
    check(buffer->SetCurrentLength(length), "AAC sample size");
    check(sample->AddBuffer(buffer.Get()), "AAC add buffer");
    check(sample->SetSampleTime(ticks(offset)), "AAC time");
    check(sample->SetSampleDuration(ticks(offset + count) - ticks(offset)), "AAC duration");
    check(sink->WriteSample(stream, sample.Get()), "AAC write");
  }
};

struct PcmFiles {
  Path dir;
  std::vector<Path> raw;
  ~PcmFiles() {
    std::error_code ec;
    for (auto& path : raw) std::filesystem::remove(path, ec);
    if (!dir.empty()) std::filesystem::remove(dir, ec);
  }
};

// A timed-out MF call can still return later. The old pass owns its own
// readers and private AAC outputs, never the destination or the video.
struct EncodingPass {
  std::shared_ptr<PcmFiles> files;
  std::vector<Track> tracks;
  std::vector<Path> aac;
  AudioWriter::EncodingOptions options;
  FrameIndex frames{};
  std::mutex mutex;
  std::condition_variable changed;
  struct Progress {
    FrameIndex accepted{};
    RecordingClock::time_point deadline;
    bool done{};
    std::string error;
    std::optional<Diagnostic> fault;
  };
  std::vector<Progress> progress;
  bool cancelled{};

  ~EncodingPass() {
    std::error_code ec;
    for (auto& path : aac) std::filesystem::remove(path, ec);
  }

  // On rejection let slower peers catch up to the last accepted batch. They
  // keep their own deadlines; progress on one track cannot hide another stall.
  FrameIndex target_locked() const {
    FrameIndex target = frames;
    for (const auto& p : progress) {
      if (!p.error.empty()) target = std::min(target, p.accepted);
    }
    return target;
  }

  void encode(size_t index, Encoder& encoder) {
    for (FrameIndex offset = 0; offset < frames;) {
      {
        std::lock_guard lock(mutex);
        if (cancelled || offset >= target_locked()) return;
      }
      auto count = static_cast<DWORD>(std::min<FrameIndex>(4096, frames - offset));
      if (options.before_submit) options.before_submit(tracks[index].kind, offset);
      encoder.submit(offset, count);
      offset += count;
      {
        std::lock_guard lock(mutex);
        if (cancelled) return;
        progress[index].accepted = offset;
        progress[index].deadline = RecordingClock::now() + options.stall_timeout;
      }
      changed.notify_one();
    }
    check(encoder.sink->Finalize(), "AAC finalize");
  }

  void run(size_t index) {
    auto fail = [&](Diagnostic d, std::string detail) {
      std::lock_guard lock(mutex);
      auto& state = progress[index];
      state.fault = std::move(d);
      state.error = std::move(detail);
    };
    // Publish failure before releasing the sink or shutting down MF.
    // Those steps can be much slower than the original failed operation.
    std::optional<Encoder> encoder;
    auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : com;
    try {
      check(mf, "AAC worker startup");
      encoder.emplace(files->raw[index], aac[index], tracks[index].channels);
      encode(index, *encoder);
    } catch (ApiError& e) {
      fail(std::move(e.fault), std::move(e.detail));
    } catch (const std::exception& e) {
      fail(writer_fault(false), e.what());
    } catch (...) {
      fail(writer_fault(false), "AAC worker exception");
    }
    encoder.reset();
    if (SUCCEEDED(mf)) MFShutdown();
    if (SUCCEEDED(com)) CoUninitialize();
    {
      std::lock_guard lock(mutex);
      progress[index].done = true;
    }
    changed.notify_one();
  }
};

std::optional<std::string> run_pass(const std::shared_ptr<EncodingPass>& pass, FrameIndex& recoverable,
                                    std::vector<std::jthread>& workers, std::optional<Diagnostic>& fault) {
  const auto first = workers.size();
  pass->progress.resize(pass->tracks.size());
  for (auto& state : pass->progress) state.deadline = RecordingClock::now() + pass->options.stall_timeout;
  for (size_t i = 0; i < pass->tracks.size(); ++i) workers.emplace_back([pass, i] { pass->run(i); });

  std::unique_lock lock(pass->mutex);
  // The order of Mix/System/Microphone in the file says nothing about
  // which worker failed first. A later timeout must not hide its error.
  auto first_failure = [&](std::string detail) {
    recoverable = pass->frames;
    for (size_t i = 0; i < pass->progress.size(); ++i) {
      const auto& state = pass->progress[i];
      recoverable = std::min(recoverable, state.accepted);
      if (state.fault && (!fault || state.fault->at < fault->at)) {
        fault = state.fault;
        detail = std::string(pass->tracks[i].name) + " " + state.error;
      }
    }
    return detail;
  };
  for (;;) {
    auto deadline = RecordingClock::time_point::max();
    size_t slowest{};
    for (size_t i = 0; i < pass->progress.size(); ++i) {
      const auto& state = pass->progress[i];
      if (!state.done && state.deadline < deadline) {
        deadline = state.deadline;
        slowest = i;
      }
    }
    if (deadline == RecordingClock::time_point::max()) break;
    if (RecordingClock::now() >= deadline) {
      pass->cancelled = true;
      fault = writer_timeout(false, deadline, pass->options.stall_timeout);
      auto detail = first_failure(std::string(pass->tracks[slowest].name) + " AAC write timeout");
      lock.unlock();
      // Best effort only: synchronous file I/O can be cancelled, an internal
      // MF lock cannot. Keep ownership until every outstanding worker joins.
      CancelSynchronousIo(workers[first + slowest].native_handle());
      return detail;
    }
    pass->changed.wait_until(lock, deadline);
  }
  lock.unlock();
  for (size_t i = first; i < workers.size(); ++i) workers[i].join();
  for (const auto& state : pass->progress)
    if (state.fault) return first_failure({});
  return {};
}
}  // namespace

struct AudioWriter::Impl {
  Path video;
  std::shared_ptr<PcmFiles> files = std::make_shared<PcmFiles>();
  std::vector<Track> tracks;
  std::vector<std::ofstream> pcm;
  EncodingOptions options;
  std::vector<Time> video_pts;
  FrameIndex recoverable{};
  unsigned pass{};
  // An interrupted pass may unwind concurrently with recovery. Join before
  // releasing PCM/video ownership or reporting the attempt fully drained.
  std::vector<std::jthread> workers;

  std::mutex mutex;
  std::condition_variable changed;
  std::deque<Batch> pending;
  FrameIndex accepted{}, written{};
  std::optional<std::string> error;
  std::optional<Diagnostic> pcm_fault, encoding_fault;
  RecordingClock::time_point deadline;
  bool sealed{}, done{};
  std::jthread pcm_worker;

  size_t writable_locked() const {
    if (tracks.empty() || sealed || error || pending.size() >= options.pcm_capacity_batches) return 0;
    // Track layout is fixed. At most five floats per frame across all
    // selected tracks, or 960,000 bytes of samples at the default capacity.
    return options.pcm_capacity_frames - static_cast<size_t>(accepted - written);
  }

  void wake_failure() noexcept {
    changed.notify_all();
    try {
      if (options.on_pcm_failure) options.on_pcm_failure();
    } catch (...) {
      // Notification is advisory. Preserve the original error for polling.
    }
  }

  void fail(Diagnostic d, std::string reason) {
    {
      std::lock_guard lock(mutex);
      if (error) return;
      error = std::move(reason);
      pcm_fault = std::move(d);
    }
    wake_failure();
  }

  void run_pcm() {
    size_t track{};
    try {
      std::vector<short> buffer;
      for (;;) {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return sealed || error || !pending.empty(); });
        if (error || pending.empty()) break;
        // Keep a slot charged while conversion and file I/O run unlocked.
        auto batch = std::move(pending.front());
        lock.unlock();
        for (track = 0; track < tracks.size(); ++track) {
          const auto& data = batch.interleaved[track];
          buffer.resize(data.size());
          std::ranges::transform(data, buffer.begin(), [](float v) {
            return static_cast<short>(std::lround(std::clamp(v, -1.f, 1.f) * 32767.f));
          });
          if (options.before_pcm_write) {
            options.before_pcm_write(tracks[track].kind, batch.first_frame);
            std::lock_guard check_timeout(mutex);
            if (error) break;
          }
          auto& file = pcm[track];
          file.write(reinterpret_cast<const char*>(buffer.data()), buffer.size() * sizeof(short));
          file.flush();
          std::lock_guard progress(mutex);
          if (error) break;
          deadline = RecordingClock::now() + options.stall_timeout;
          if (track + 1 == tracks.size()) {
            written += batch.frame_count;
            pending.pop_front();
          }
        }
      }
      for (track = 0; track < pcm.size(); ++track) pcm[track].close();
    } catch (const std::exception& e) {
      auto d = writer_fault(true);
      auto name = track < tracks.size() ? tracks[track].name : std::string_view{};
      fail(std::move(d), std::format("{} PCM write failed: {}", name, e.what()));
    } catch (...) {
      fail(writer_fault(true), "PCM worker exception");
    }
    pcm.clear();
    {
      std::lock_guard lock(mutex);
      done = true;
    }
    changed.notify_all();
  }
};
AudioWriter::AudioWriter(const Path& video, std::span<const Track> tracks)
    : AudioWriter(video, tracks, EncodingOptions{}) {}
AudioWriter::AudioWriter(const Path& video, std::span<const Track> tracks, EncodingOptions options)
    : impl_(std::make_unique<Impl>()) {
  impl_->options = std::move(options);
  impl_->video = video;
  impl_->tracks.assign(tracks.begin(), tracks.end());
  if (tracks.empty()) return;
  Path dir = video;
  dir += L".audio";
  if (!std::filesystem::create_directory(dir))
    throw std::runtime_error("PCM scratch directory already exists");
  impl_->files->dir = dir;
  for (size_t i = 0; i < tracks.size(); ++i) {
    auto name = std::to_wstring(i);
    impl_->files->raw.push_back(dir / (name + L".pcm"));
    auto& file = impl_->pcm.emplace_back();
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(impl_->files->raw.back(), std::ios::out | std::ios::binary | std::ios::trunc);
  }
  impl_->pcm_worker = std::jthread([state = impl_.get()] { state->run_pcm(); });
}
AudioWriter::~AudioWriter() { drain(); }

void AudioWriter::note_video_pts(Time pts) {
  auto& times = impl_->video_pts;
  if (times.empty() ? pts != Time::zero() : pts <= times.back())
    throw std::logic_error("Invalid HEVC timestamp");
  times.push_back(pts);
}

void AudioWriter::retain_video_prefix(std::size_t samples, recording_media::Timeline& timeline) {
  auto& times = impl_->video_pts;
  if (!samples || samples > times.size() || !timeline.cutoff())
    throw std::logic_error("Invalid HEVC prefix");
  if (samples == times.size()) return;
  auto remaining = times[samples];
  times.resize(samples);
  for (const auto& interval : timeline.intervals(*timeline.cutoff())) {
    if (remaining <= interval.end - interval.begin) {
      timeline.stop(interval.begin + remaining);
      break;
    }
    remaining -= interval.end - interval.begin;
  }
}

size_t AudioWriter::writable_frames() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->writable_locked();
}

FrameIndex AudioWriter::accepted_frames() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->accepted;
}

FrameIndex AudioWriter::written_frames() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->written;
}

FrameIndex AudioWriter::recoverable_frames() const { return impl_->recoverable; }

void AudioWriter::write(Batch batch) {
  std::unique_lock lock(impl_->mutex);
  if (impl_->error) throw std::runtime_error(*impl_->error);
  if (impl_->sealed) throw std::logic_error("PCM already sealed");
  if (!batch.frame_count || batch.first_frame != impl_->accepted ||
      batch.interleaved.size() != impl_->tracks.size())
    throw std::runtime_error("Inconsistent PCM batch");
  if (batch.frame_count > impl_->writable_locked()) throw std::runtime_error("PCM queue full");
  for (size_t i = 0; i < impl_->tracks.size(); ++i) {
    if (batch.interleaved[i].size() != batch.frame_count * impl_->tracks[i].channels)
      throw std::runtime_error("Invalid PCM sample count");
  }
  impl_->pending.push_back(std::move(batch));
  impl_->accepted += impl_->pending.back().frame_count;
  if (impl_->pending.size() == 1) impl_->deadline = RecordingClock::now() + impl_->options.stall_timeout;
  lock.unlock();
  impl_->changed.notify_one();
}

std::optional<std::string> AudioWriter::pcm_error() const {
  std::unique_lock lock(impl_->mutex);
  if (!impl_->error && !impl_->done && (!impl_->pending.empty() || impl_->sealed) &&
      RecordingClock::now() >= impl_->deadline) {
    impl_->error = "PCM write timeout";
    impl_->pcm_fault = writer_timeout(true, impl_->deadline, impl_->options.stall_timeout);
    lock.unlock();
    // Best effort only. The owner still joins before touching any files.
    impl_->wake_failure();
    CancelSynchronousIo(impl_->pcm_worker.native_handle());
    lock.lock();
  }
  return impl_->error;
}

std::optional<RecordingDiagnostic> AudioWriter::pcm_fault() const {
  (void)pcm_error();
  std::lock_guard lock(impl_->mutex);
  return impl_->pcm_fault;
}

std::optional<RecordingDiagnostic> AudioWriter::encoding_fault() const {
  return impl_->encoding_fault;
}

void AudioWriter::drain() {
  if (!impl_->pcm_worker.joinable()) return;
  std::unique_lock lock(impl_->mutex);
  impl_->sealed = true;
  if (impl_->pending.empty()) impl_->deadline = RecordingClock::now() + impl_->options.stall_timeout;
  impl_->changed.notify_one();
  while (!impl_->done && !impl_->error) {
    const auto deadline = impl_->deadline;
    if (impl_->changed.wait_until(lock, deadline) == std::cv_status::timeout) {
      lock.unlock();
      (void)pcm_error();
      lock.lock();
    }
  }
  lock.unlock();
  impl_->pcm_worker.join();
  lock.lock();
  impl_->pending.clear();
}

std::optional<std::string> AudioWriter::finish(const Path& destination, Time duration, FrameIndex frames) {
  impl_->recoverable = 0;
  impl_->encoding_fault.reset();
  try {
    drain();
    if (!impl_->tracks.empty() && (!frames || frames > impl_->written))
      throw std::runtime_error("Missing PCM coverage at final cutoff");
    auto pass = std::make_shared<EncodingPass>();
    pass->files = impl_->files;
    pass->options.stall_timeout = impl_->options.stall_timeout;
    pass->options.before_submit = impl_->options.before_submit;
    pass->tracks = impl_->tracks;
    pass->frames = frames;
    auto prefix = std::to_wstring(++impl_->pass) + L"-";
    for (size_t i = 0; i < impl_->tracks.size(); ++i)
      pass->aac.push_back(impl_->files->dir / (prefix + std::to_wstring(i) + L".m4a"));
    if (!pass->tracks.empty()) {
      if (auto error = run_pass(pass, impl_->recoverable, impl_->workers, impl_->encoding_fault)) return error;
    }
    assemble_mp4(impl_->video, destination, duration, frames, impl_->tracks, pass->aac, impl_->video_pts);
    return {};
  } catch (const std::exception& ex) {
    if (!impl_->encoding_fault) impl_->encoding_fault = writer_fault(false);
    return ex.what();
  }
}

}  // namespace hdrshot::windows_recording

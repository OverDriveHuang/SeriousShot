#include "platform/windows/windows_recording_audio.hpp"

#include <windows.h>
#include <audioclient.h>
#include <mfapi.h>

#include <atomic>
#include <cmath>
#include <deque>
#include <format>
#include <fstream>
#include <future>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <thread>
#include <iostream>
#include <numbers>
#include <stdexcept>

using namespace hdrshot;
using namespace hdrshot::recording_media;
using namespace hdrshot::windows_recording;
using namespace std::chrono_literals;

namespace {
using Path = std::filesystem::path;

void require(bool ok, const std::string& message) {
  if (!ok) throw std::runtime_error(message);
}

void system_downmix_impulses() {
  const StereoFrame l{1, 0}, r{0, 1}, c{.7071f, .7071f}, bl{.7071f, 0}, br{0, .7071f}, lfe{};
  auto check = [](unsigned mask, std::initializer_list<StereoFrame> expected) {
    SystemDownmix matrix(static_cast<unsigned>(expected.size()), mask);
    std::size_t impulse = 0;
    for (auto gain : expected) {
      const auto actual = matrix.mix([&](std::size_t i) { return i == impulse ? 1.f : 0.f; });
      require(actual.left == gain.left && actual.right == gain.right,
              "WASAPI downmix mask " + std::to_string(mask) + ", channel " + std::to_string(impulse));
      ++impulse;
    }
  };
  check(0, {{1, 1}});
  check(0x4, {{1, 1}});
  check(0, {l, r});
  check(0x3, {l, r});
  check(0x33, {l, r, bl, br});  // QUAD has neither center nor LFE.
  check(0x3f, {l, r, c, lfe, bl, br});
  check(0x60f, {l, r, c, lfe, bl, br});
  check(0x63f, {l, r, c, lfe, bl, br, bl, br});
  check(0, {l, r, c, c});
  check(0x3f, {l, r, c, c});  // Mask inconsistent with the channel count.
}

std::string word(unsigned v) { return {char(v >> 24), char(v >> 16), char(v >> 8), char(v)}; }
std::string box(std::string name, std::string payload) {
  return word(static_cast<unsigned>(payload.size() + 8)) + name + payload;
}

// Table fixture, with four distinguishable opaque packets in two chunks.
// Supply a real, no-B HEVC input as argv[1] for independent decoder checks.
void fixture(const Path& path) {
  const auto z = word(0), one = word(1), two = word(2), four = word(4);
  auto table = box("stsd", z + one + box("hvc1", "configuration")) + box("stts", z + one + four + word(500)) +
               box("stsc", z + one + one + two + one) + box("stsz", z + four + four) +
               box("stco", z + two + word(8) + word(16)) + box("stss", z + two + one + word(3));
  auto minf = box("vmhd", z) + box("dinf", z) + box("stbl", table);
  auto media = box("mdhd", z + z + z + word(1000) + word(2000)) + box("minf", minf);
  std::ofstream(path, std::ios::binary)
      << box("mdat", "A111B222C333D444") + box("moov", box("trak", box("tkhd", z + z) + box("mdia", media)));
}

std::string read(const Path& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), {});
}

void exercise(const Path& video, const Path& output, Selection selection, bool synthetic) {
  Timeline timeline;
  require(timeline.start(0s), "timeline");
  Audio audio(17, selection, audio_sample_rate, {96000, 64});
  AudioWriter::EncodingOptions options;
  options.pcm_capacity_frames = 96000;  // The fixture submits two seconds without pacing.
  AudioWriter writer(video, audio.tracks(), options);
  if (synthetic) {
    // The fifth input was admitted but its asynchronous encode failed. The
    // fixture contains only the four preceding packets. Trim across a pause.
    for (auto pts : {0ms, 500ms, 1000ms, 1500ms, 1800ms}) writer.note_video_pts(pts);
    Timeline interrupted;
    require(interrupted.start(5s) && interrupted.pause(6s, 6s) &&
            interrupted.resume(7s, 7s) && interrupted.stop(10s), "pause before interrupted drain");
    writer.retain_video_prefix(4, interrupted);
    require(interrupted.cutoff() == 7800ms && interrupted.elapsed(10s) == 1800ms,
            "first missing packet caps both tracks without including the pause");
    require(interrupted.stop(7600ms), "a newer earlier cutoff must still win");
    writer.retain_video_prefix(4, interrupted);
    require(interrupted.elapsed(10s) == 1600ms, "no stale cutoff extension");
    Timeline synchronous;
    require(synchronous.start(5s) && synchronous.stop(6800ms), "first failed input cutoff");
    require(!synchronous.stop(8800ms), "a two-second driver timeout must not lengthen the recording");
    writer.retain_video_prefix(4, synchronous);
    require(synchronous.elapsed(10s) == 1800ms, "failed input was never added to the PTS list");
    Timeline resuming;
    require(resuming.start(5s) && resuming.pause(6800ms, 6800ms) &&
            resuming.resume(7s, 8s) && resuming.stop(8s), "failed first resumed frame");
    writer.retain_video_prefix(4, resuming);
    require(resuming.elapsed(10s) == 1800ms, "exclude pause and failed resume");
  }
  for (auto source : {Source::system, Source::microphone}) {
    const bool system = source == Source::system;
    if (!(system ? selection.system : selection.microphone)) continue;
    std::vector<float> signal;
    for (int i = 0; i < 96000; ++i) {
      // At 795 ms the two shared markers must survive at their original
      // positions. The negative marker just beyond the cutoff must disappear.
      float value = i == 4800 || i == 38060 ? .95f : i == 38200 ? -.95f : 0.f;
      if (i >= 9600 && i < 33600)
        value = static_cast<float>(.4 * std::sin(2 * std::numbers::pi * (system ? 660 : 1100) * i / 48000));
      signal.push_back(value);
      if (system) signal.push_back(value);
    }
    require(audio.push(17, source, timeline, {{0s, 2s}, std::move(signal)}) == PushResult::accepted, "input");
    require(audio.settle(17, source, 2s), "settle");
  }
  if (!audio.tracks().empty()) {
    while (auto batch = audio.pull(timeline, 2s, 4096)) writer.write(std::move(*batch));
    writer.drain();
    require(writer.written_frames() == 96000, "all PCM spooled");
    require(writer.finish(output, 3s, 144000).has_value(), "reject unproved PCM");
  } else {
    writer.drain();
    require(!writer.writable_frames() && !writer.pcm_error(), "unexpected silent PCM writer");
  }
  for (auto cut : {1500ms, 795ms, 1ms}) {
    auto error = writer.finish(output, cut, cut.count() * 48);
    require(!error, error.value_or(""));
    auto mp4 = read(output);
    require(mp4.find("hvc1") != mp4.npos || mp4.find("hev1") != mp4.npos, "HEVC entry");
    require((mp4.find("mp4a") != mp4.npos) == !audio.tracks().empty(), "AAC track presence");
    for (auto& track : audio.tracks()) require(mp4.find(track.name) != mp4.npos, "track name");
    if (synthetic) {
      require(mp4.find("configuration") != mp4.npos && mp4.find("A111") != mp4.npos,
              "codec or first packet lost");
      require((mp4.find("B222") != mp4.npos) == (cut > 500ms), "second packet");
      require((mp4.find("C333") != mp4.npos) == (cut > 1s), "third packet");
      require(mp4.find("D444") == mp4.npos, "packet at or after cutoff");
    }
    if (!synthetic && cut == 795ms) break;
  }
}

Batch pcm_batch(const Audio& audio, FrameIndex first, size_t count = 4800) {
  Batch batch{first, count, {}, {}};
  for (const auto& track : audio.tracks()) {
    const auto value = track.kind == TrackKind::system ? .125f : .25f;
    batch.interleaved.emplace_back(track.channels * count, first ? -value : value);
  }
  return batch;
}

void reject(AudioWriter& writer, Batch batch, std::string_view detail) {
  try {
    writer.write(std::move(batch));
  } catch (const std::exception& e) {
    require(std::string_view(e.what()).find(detail) != std::string_view::npos, e.what());
    return;
  }
  throw std::runtime_error("unexpected PCM acceptance");
}

void pcm_stall(const Path& input, std::chrono::milliseconds delay, bool limit_batches) {
  Audio audio(17, {true, true}, audio_sample_rate, {96000, 64});
  std::promise<void> entered, release;
  auto gate = release.get_future();
  AudioWriter::EncodingOptions options;
  options.pcm_capacity_frames = limit_batches ? 48000 : 9600;
  options.pcm_capacity_batches = limit_batches ? 2 : 256;
  options.before_pcm_write = [&](TrackKind track, FrameIndex first) {
    if (track != TrackKind::mix || first) return;
    entered.set_value();
    require(gate.wait_for(3s) == std::future_status::ready, "PCM producer blocked on I/O");
  };
  AudioWriter writer(input, audio.tracks(), options);
  auto bad = pcm_batch(audio, 0);
  bad.interleaved.back().pop_back();
  reject(writer, std::move(bad), "sample count");
  writer.write(pcm_batch(audio, 0));
  require(entered.get_future().wait_for(2s) == std::future_status::ready, "PCM worker did not start");
  require(writer.writable_frames() == options.pcm_capacity_frames - 4800, "in-flight frames uncharged");
  reject(writer, pcm_batch(audio, 0), "Inconsistent");
  writer.write(pcm_batch(audio, 4800));
  require(!writer.writable_frames() && !writer.pcm_error(), "full queue incorrectly reported");
  reject(writer, pcm_batch(audio, 9600, 1), "queue full");
  std::this_thread::sleep_for(delay);
  require(writer.accepted_frames() == 9600 && !writer.written_frames(), "accepted and flushed confused");
  release.set_value();
  writer.drain();
  writer.drain();
  require(!writer.pcm_error() && writer.written_frames() == 9600, "short stall lost PCM");
  reject(writer, pcm_batch(audio, 9600), "sealed");
  for (size_t i = 0; i < audio.tracks().size(); ++i) {
    auto raw = read(Path(input).concat(L".audio") / (std::to_wstring(i) + L".pcm"));
    const auto count = 4800 * audio.tracks()[i].channels;
    const short value = audio.tracks()[i].kind == TrackKind::system ? 4096 : 8192;
    std::vector<short> expected(count, value);
    expected.insert(expected.end(), count, static_cast<short>(-value));
    require(raw == std::string_view(reinterpret_cast<const char*>(expected.data()), expected.size() * 2),
            "PCM samples crossed batches or tracks");
  }
}

void pcm_failure(const Path& input, const Path& output) {
  Audio audio(17, {true, true}, audio_sample_rate, {96000, 64});
  std::promise<void> release, failed;
  RecordingClock::time_point injected{}, notified{};
  auto gate = release.get_future();
  AudioWriter::EncodingOptions options;
  options.on_pcm_failure = [&] {
    notified = RecordingClock::now();
    failed.set_value();
  };
  options.before_pcm_write = [&](TrackKind track, FrameIndex first) {
    if (track == TrackKind::microphone && first == 4800) {
      require(gate.wait_for(3s) == std::future_status::ready, "missing trailing PCM");
      injected = RecordingClock::now();
      throw std::runtime_error("injected PCM fault");
    }
  };
  AudioWriter writer(input, audio.tracks(), options);
  for (auto first : {0, 4800, 9600}) writer.write(pcm_batch(audio, first));
  release.set_value();
  require(failed.get_future().wait_for(2s) == std::future_status::ready, "PCM failure did not wake");
  auto error = writer.pcm_error();
  require(error && error->find("injected PCM fault") != std::string::npos, "lost PCM failure");
  auto fault = writer.pcm_fault();
  require(fault && fault->reason == "recording_media_stalled" && !fault->hresult &&
          injected <= fault->at && fault->at <= notified, "PCM failure timestamp replaced by poll time");
  require(!writer.writable_frames(), "failure allowed new pulls");
  reject(writer, pcm_batch(audio, 14400), "injected PCM fault");
  require(writer.finish(output, 200ms, 9600).has_value(), "accepted partial track");
  require(writer.accepted_frames() == 14400 && writer.written_frames() == 4800 &&
              !writer.recoverable_frames() && !std::filesystem::exists(output),
          "incorrect PCM recovery boundary");
  const auto scratch = Path(input).concat(L".audio");
  require(std::filesystem::file_size(scratch / L"0.pcm") == 9600 * 2 * sizeof(short) &&
              std::filesystem::file_size(scratch / L"2.pcm") == 4800 * sizeof(short),
          "fixture did not exercise unequal track lengths");
  require(!writer.finish(output, 100ms, 4800), "common PCM prefix not recoverable");
  require(writer.pcm_fault()->at == fault->at && !writer.encoding_fault(),
          "retry changed the PCM fault or retained a previous encoding failure");
  auto mp4 = read(output);
  for (const auto& track : audio.tracks()) require(mp4.find(track.name) != mp4.npos, "partial PCM recovery");
  require(mp4.find("B222") == mp4.npos, "video extends past recoverable audio");
  std::filesystem::remove(output);
}

void pcm_timeout(const Path& input, bool poll) {
  Audio audio(17, {true, false}, audio_sample_rate, {96000, 64});
  std::promise<void> entered, release;
  auto gate = release.get_future();
  AudioWriter::EncodingOptions options;
  options.stall_timeout = 100ms;
  unsigned wakes{};
  options.on_pcm_failure = [&] {
    ++wakes;
    release.set_value();
  };
  options.before_pcm_write = [&](TrackKind, FrameIndex) {
    entered.set_value();
    require(gate.wait_for(3s) == std::future_status::ready, "PCM watchdog did not release worker");
  };
  AudioWriter writer(input, audio.tracks(), options);
  const auto before = RecordingClock::now();
  writer.write(pcm_batch(audio, 0));
  const auto after = RecordingClock::now();
  require(entered.get_future().wait_for(2s) == std::future_status::ready, "missing PCM stall");
  if (poll) {
    std::this_thread::sleep_for(150ms);
    require(writer.pcm_error().has_value(), "active recording did not detect PCM stall");
  }
  writer.drain();
  const auto error = writer.pcm_error();
  require(error && error->find("timeout") != std::string::npos && wakes == 1 && !writer.written_frames(),
          "timeout lost, duplicated, or counted as a flush");
  auto fault = writer.pcm_fault();
  require(fault && fault->at >= before + 100ms && fault->at <= after + 100ms &&
          fault->limit == 100'000'000 && fault->observed >= fault->limit && !fault->hresult,
          "PCM timeout did not record its original deadline");
}

void pcm_destructor(const Path& input) {
  Audio audio(17, {false, true}, audio_sample_rate, {96000, 64});
  unsigned writes{};
  AudioWriter::EncodingOptions options;
  options.before_pcm_write = [&](TrackKind, FrameIndex) { ++writes; };
  {
    AudioWriter writer(input, audio.tracks(), options);
    writer.write(pcm_batch(audio, 0));
    writer.write(pcm_batch(audio, 4800));
  }
  require(writes == 2 && !std::filesystem::exists(Path(input).concat(L".audio")),
          "destructor abandoned PCM work or scratch");
}

void temporary_stall(const Path& input, const Path& output) {
  Audio audio(17, {true, true}, audio_sample_rate, {96000, 64});
  std::promise<void> blocked, system_progress, mic_progress;
  auto gate = blocked.get_future().share();
  auto system = system_progress.get_future();
  auto mic = mic_progress.get_future();
  bool observed = false;
  AudioWriter::EncodingOptions options;
  options.before_submit = [&](TrackKind track, FrameIndex offset) {
    // The peers cannot start their second batch until Mix has stopped. Mix
    // cannot resume until both peers have accepted two additional batches.
    if (track == TrackKind::mix && offset == 4096) {
      blocked.set_value();
      require(system.wait_for(2s) == std::future_status::ready, "System stalled behind Mix");
      require(mic.wait_for(2s) == std::future_status::ready, "Microphone stalled behind Mix");
      observed = true;
    } else if (track != TrackKind::mix && offset == 4096) {
      require(gate.wait_for(2s) == std::future_status::ready, "Mix did not reach stall");
    } else if (offset == 12288) {
      if (track == TrackKind::system) system_progress.set_value();
      if (track == TrackKind::microphone) mic_progress.set_value();
    }
  };
  AudioWriter writer(input, audio.tracks(), options);
  Batch batch{0, 48000, 1s, {}};
  for (auto& track : audio.tracks()) batch.interleaved.emplace_back(track.channels * 48000, .25f);
  writer.write(batch);
  const auto error = writer.finish(output, 1s, 48000);
  require(!error, error.value_or(""));
  require(observed && read(output).find("B222") != std::string::npos, "short stall lost media");
  std::filesystem::remove(output);
}

void recover(const Path& input, const Path& output, TrackKind failed, FrameIndex at, bool stall) {
  Audio audio(17, {true, true}, audio_sample_rate, {96000, 64});
  std::promise<void> release;
  auto wait = release.get_future().share();
  AudioWriter::EncodingOptions options;
  options.stall_timeout = stall ? 1500ms : 8000ms;
  options.before_submit = [=](TrackKind track, FrameIndex offset) {
    if (track != failed || offset != at) return;
    if (stall)
      wait.wait_for(8s);
    else
      throw std::runtime_error("injected rejection");
  };
  {
    AudioWriter writer(input, audio.tracks(), options);
    Batch batch{0, 48000, 1s, {}};
    for (auto& track : audio.tracks()) batch.interleaved.emplace_back(track.channels * 48000, .25f);
    writer.write(batch);
    auto failure = writer.finish(output, 1s, 48000);
    require(failure && writer.recoverable_frames() == at, "wrong recoverable prefix");
    auto d = writer.encoding_fault();
    require(d && d->reason == "recording_finalize" && !d->hresult &&
            (stall ? d->limit == 1'500'000'000 : !d->limit), "missing AAC failure or invented HRESULT");
    require(!std::filesystem::exists(output), "published incomplete tracks");
    if (stall) require(failure->find("timeout") != std::string::npos, "watchdog did not fire");
    if (at) {
      auto error = writer.finish(output, Time(at * 1'000'000'000 / audio_sample_rate), at);
      require(!error, error.value_or(""));
      require(!writer.encoding_fault(), "stale AAC failure on retry");
      auto mp4 = read(output);
      for (auto& track : audio.tracks()) require(mp4.find(track.name) != mp4.npos, "missing recovered track");
      require(mp4.find("B222") == mp4.npos, "late video in recovered prefix");
      require(!writer.finish(output, 100ms, 4800), "earlier stop after AAC failure");
      std::filesystem::remove(output);
    }
    release.set_value();
  }
  auto scratch = input;
  scratch += L".audio";
  require(!std::filesystem::exists(scratch), "timed out worker leaked scratch");
}

void encoding_first_failure(const Path& input, const Path& output) {
  Audio audio(17, {true, true}, audio_sample_rate, {96000, 64});
  std::promise<void> mix_entered, microphone_failed;
  auto mix = mix_entered.get_future();
  auto mic = microphone_failed.get_future();
  RecordingClock::time_point early{}, late{};
  AudioWriter::EncodingOptions options;
  options.before_submit = [&](TrackKind track, FrameIndex) {
    if (track == TrackKind::mix) {
      mix_entered.set_value();
      require(mic.wait_for(2s) == std::future_status::ready, "microphone did not start");
      std::this_thread::sleep_for(100ms);
      late = RecordingClock::now();
      throw std::runtime_error("second rejection");
    }
    if (track == TrackKind::microphone) {
      require(mix.wait_for(2s) == std::future_status::ready, "Mix did not start");
      early = RecordingClock::now();
      microphone_failed.set_value();
      throw std::runtime_error("first rejection");
    }
  };
  AudioWriter writer(input, audio.tracks(), options);
  writer.write(pcm_batch(audio, 0));
  const auto error = writer.finish(output, 100ms, 4800);
  const auto d = writer.encoding_fault();
  require(error && error->find("first rejection") != std::string::npos &&
          d && d->at >= early && d->at < late && !d->hresult && !writer.recoverable_frames(),
          "AAC errors selected by file order or dated at join");
}

void encoding_native_error(const Path& input, const Path& output) {
  Audio audio(17, {true, false}, audio_sample_rate, {96000, 64});
  AudioWriter writer(input, audio.tracks());
  writer.write(pcm_batch(audio, 0));
  // Deny the first pass access to a regular file in this private fixture.
  // A directory here can stall the native URL resolver indefinitely.
  const auto blocked = Path(input).concat(L".audio") / L"1-0.m4a";
  HANDLE lock = CreateFileW(blocked.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
  require(lock != INVALID_HANDLE_VALUE, "AAC blocker");
  const auto error = writer.finish(output, 100ms, 4800);
  require(CloseHandle(lock) && std::filesystem::remove(blocked), "AAC blocker cleanup");
  const auto d = writer.encoding_fault();
  require(d && d->reason == "recording_finalize" && d->hresult && d->origin && error &&
          error->find(std::format("HRESULT 0x{:08X}", *d->hresult)) != std::string::npos,
          "lost original Media Foundation HRESULT or origin");
  require(!writer.finish(output, 100ms, 4800) && !writer.encoding_fault(), "native error survived retry");
  std::filesystem::remove(output);
}

// Feed the real MTA owners through the WASAPI buffer interface. All
// timestamps use WASAPI 100 ns units and all values are synthetic.
struct Packet {
  UINT64 position{}, stamp{};
  UINT32 frames{480};
  DWORD flags{};
  float value{.25f};
  HRESULT read{S_OK}, release{S_OK};
  std::shared_future<void> stall{};
};

UINT64 stamp_now() {
  return static_cast<UINT64>(RecordingClock::now().time_since_epoch().count() / 100);
}

class Script final : public IAudioCaptureClient {
 public:
  void add(Packet packet) {
    std::lock_guard lock(mutex);
    packets.push_back(std::move(packet));
  }

  IAudioCaptureClient* open() {
    owner = GetCurrentThreadId();
    return this;  // Stack fixture outlives the capture, with one initial reference.
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
  ULONG STDMETHODCALLTYPE Release() override {
    if (owner != GetCurrentThreadId()) incorrect_thread = true;
    return --references;
  }
  HRESULT STDMETHODCALLTYPE GetNextPacketSize(UINT32*) override { return E_NOTIMPL; }

  HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** data, UINT32* frames, DWORD* flags,
                                      UINT64* position, UINT64* stamp) override {
    if (owner != GetCurrentThreadId()) incorrect_thread = true;
    {
      std::lock_guard lock(mutex);
      if (packets.empty()) return AUDCLNT_S_BUFFER_EMPTY;
      active = std::move(packets.front());
      packets.pop_front();
    }
    ++entered;
    if (active.stall.valid()) active.stall.wait_for(3s);
    if (active.read != S_OK) return active.read;
    samples.assign(active.frames * 2, active.value);
    *data = (active.flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : reinterpret_cast<BYTE*>(samples.data());
    *frames = active.frames;
    *flags = active.flags;
    *position = active.position;
    *stamp = active.stamp;
    if (ahead && !active.position) {
      *stamp = stamp_now() + 600'000;
      first_stamp = *stamp;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 frames) override {
    if (owner != GetCurrentThreadId() || frames != active.frames) incorrect_thread = true;
    ++released;
    return active.release;
  }

  std::atomic<DWORD> owner{};
  std::atomic<ULONG> references{1};
  std::atomic<unsigned> entered{}, released{};
  std::atomic<bool> incorrect_thread{};
  bool ahead{};
  std::atomic<UINT64> first_stamp{};

 private:
  std::mutex mutex;
  std::deque<Packet> packets;
  Packet active;
  std::vector<float> samples;
};

void wait_until(const auto& ready, const char* message) {
  const auto deadline = RecordingClock::now() + 1500ms;
  while (!ready()) {
    require(RecordingClock::now() < deadline, message);
    std::this_thread::sleep_for(1ms);
  }
}

AudioInputEvent pop(AudioCapture& capture, Source source = Source::system) {
  auto event = capture.take(source);
  require(event && !capture.take(source), "missing event or an unconsumed packet was bypassed");
  capture.consume(source);
  return std::move(*event);
}

void endpoint_faults() {
  Script system, mic;
  const auto start = stamp_now() - 500'000;
  system.add({0, start});
  mic.add({0, start});
  {
    AudioCapture capture(17, {true, true}, [&](Source s) {
      return (s == Source::system ? system : mic).open();
    });
    capture.open();
    require(!capture.failure() && !capture.first_fault(), "concurrent warmup");
    require(system.owner != mic.owner && system.owner != GetCurrentThreadId() &&
            mic.owner != GetCurrentThreadId(), "endpoints must have separate MTA owners");

    // Remove one 10 ms packet. Never stretch its predecessor across the
    // gap. The first good anchor is real WASAPI silence with no data pointer.
    system.add({480, start + 100'000});
    system.add({1440, start + 300'000, 480, AUDCLNT_BUFFERFLAGS_SILENT});
    system.add({1920, start + 400'000});
    system.add({2400, start + 500'000, 480, AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR, 0, S_OK, E_FAIL});
    system.add({2880, start + 600'000});
    system.add({3360, start + 700'000});
    system.add({3840, start + 700'000});
    system.add({4320, start + 900'000, 480, 0, std::numeric_limits<float>::quiet_NaN()});
    system.add({4800, start + 20'000'000});
    system.add({0, 0, 0, 0, 0, AUDCLNT_E_DEVICE_INVALIDATED});
    system.add({5280, start + 1'100'000});  // Must not read again after invalidation.
    wait_until([&] { return capture.buffered(Source::system) >= 10; }, "missing fault or recovery");
    mic.add({480, start + 100'000});
    mic.add({960, start + 200'000});
    wait_until([&] { return capture.buffered(Source::microphone) >= 2; }, "healthy input was starved");
    capture.close();
    auto first = capture.first_fault();
    require(!capture.failure() && first && first->reason == "device_position" &&
            first->source == RecordingAudioSource::system && !first->hresult &&
            first->expected == 960 && first->position == 1440 && first->prev_position == 480 &&
            first->qpc_delta_ns == 20'000'000 && first->rate_hz == 48000 &&
            first->capture_capacity_frames == 9600 && first->poll_target_ns == 10'000'000,
            "wrong first fault, native fields or clock evidence");
    require(pop(capture).block->device_timing->first_device_frame == 0, "lost pre-fault data");
    require(pop(capture).at == first->at, "first observation changed in transit");
    auto restored = pop(capture);
    require(restored.block && restored.block->device_timing->first_device_frame == 1440 &&
            restored.block->interleaved == std::vector<float>(960, 0), "fresh silent anchor discarded");
    auto invalid = pop(capture).diagnostic;
    auto cleanup = pop(capture).diagnostic;
    require(invalid && invalid->reason == "packet_time" && !invalid->hresult &&
            cleanup && cleanup->kind == RecordingDiagnostic::Kind::cleanup &&
            cleanup->api == "capture_release_buffer" && cleanup->hresult == std::uint32_t(E_FAIL) &&
            cleanup->origin && cleanup->at >= invalid->at, "release error hid the timestamp fault");
    require(pop(capture).block->device_timing->first_device_frame == 2880, "bad timestamp reused");
    for (auto reason : {"clock_regression", "packet_format", "future_clock"}) {
      auto d = pop(capture).diagnostic;
      require(d && d->reason == reason && !d->hresult, "program error reported as an HRESULT");
    }
    auto lost = pop(capture);
    require(lost.diagnostic && lost.diagnostic->api == "capture_get_buffer" &&
            lost.diagnostic->hresult == std::uint32_t(AUDCLNT_E_DEVICE_INVALIDATED) &&
            lost.state == SourceState::disconnected && system.entered == 11 && system.released == 10 &&
            !capture.buffered(Source::system), "invalidation retried or leaked a buffer");
    for (int i = 0; i < 2; ++i)
      require(pop(capture, Source::microphone).block->interleaved == std::vector<float>(480, .25f),
              "microphone PCM changed after system failure");
  }
  require(!system.references && !mic.references && !system.incorrect_thread && !mic.incorrect_thread,
          "endpoints not released by their MTA owners");
}

void packet_clock() {
  Script script;
  const auto start = stamp_now() - 500'000;
  script.add({0, start});
  AudioCapture capture(18, {true, false}, [&](Source) { return script.open(); });
  capture.open();
  require(!capture.failure(), "clock warmup");
  // Contiguous device positions do not justify stretching 10 ms over
  // 20 ms. Both this jump and a flagged gap can supply a new anchor.
  script.add({480, start + 200'000});
  script.add({960, start + 300'000});
  script.add({1440, start + 400'000, 480, AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY});
  script.add({1920, start + 500'000});
  // Release failed, so a repeated packet with the same QPC is the first
  // confirmed arrival and is eligible as an anchor.
  script.add({2400, start + 600'000, 480, 0, .25f, S_OK, AUDCLNT_E_BUFFER_ERROR});
  script.add({2400, start + 600'000});
  script.add({2880, start + 700'000});
  wait_until([&] { return capture.buffered(Source::system) >= 6; }, "missing clock observations");
  capture.close();
  for (auto reason : {"clock_delta", "data_discontinuity", "wasapi"}) {
    auto d = pop(capture).diagnostic;
    auto recovered = pop(capture).block;
    require(d && d->reason == reason && recovered && recovered->device_timing &&
            recovered->device_timing->first_device_frame == d->position &&
            recovered->capture_floor && *recovered->capture_floor <= recovered->source_time.begin &&
            recovered->source_time.end - recovered->source_time.begin == 10ms,
            "missing source fault, stale anchor, or stretched audio");
    if (d->reason == "wasapi")
      require(d->api == "capture_release_buffer" && d->kind == RecordingDiagnostic::Kind::fault &&
              d->hresult == std::uint32_t(AUDCLNT_E_BUFFER_ERROR), "lost primary release failure");
    else
      require(!d->hresult, "synthetic HRESULT for a clock error");
  }
}

void packet_first_observation() {
  Script script;
  script.ahead = true;
  script.add({0, 0, 480, AUDCLNT_BUFFERFLAGS_SILENT});
  AudioCapture capture(19, {true, false}, [&](Source) { return script.open(); });
  capture.open();  // Waits through the first device timestamp.
  require(!capture.failure() && script.first_stamp.load(), "future anchor failed");
  const auto stamp = script.first_stamp.load();
  const Time first{static_cast<Time::rep>(stamp * 100)};
  script.add({480, stamp + 100'000});
  wait_until([&] { return capture.buffered(Source::system) != 0; }, "missing delayed anchor");
  auto block = pop(capture).block;
  capture.close();
  require(block && block->source_time.begin == first && block->capture_floor &&
          *block->capture_floor >= first - 60ms && *block->capture_floor < first,
          "future QPC or next GetBuffer replaced the first observation");
}

void packet_retry_observation() {
  Script script;
  script.add({0, stamp_now(), 7200});
  AudioCapture capture(20, {true, false}, [&](Source) { return script.open(); });
  capture.open();
  require(!capture.failure(), "retry warmup");
  const auto stamp = stamp_now() + 1'200'000;
  const Time qpc{static_cast<Time::rep>(stamp * 100)};
  script.add({7200, stamp, 480, 0, .875f, S_OK, AUDCLNT_E_BUFFER_ERROR});
  wait_until([&] { return capture.buffered(Source::system) != 0; }, "missing initial release failure");
  const auto failed = pop(capture);
  require(failed.diagnostic && failed.diagnostic->api == "capture_release_buffer" && !failed.block,
          "failed release committed an anchor");
  // Admit a new viewer and issue its IDR after the first observation, but
  // before the future QPC. Both the second failure and the successful retry
  // arrive after that QPC. Neither may make these samples new to the viewer.
  const auto approval = failed.at.time_since_epoch() + 1ms;
  const auto idr = approval + 1ms;
  require(idr < qpc, "retry did not straddle approval and IDR");
  std::this_thread::sleep_until(RecordingClock::time_point{qpc});
  script.add({7200, stamp, 480, 0, .625f, S_OK, AUDCLNT_E_BUFFER_ERROR});
  script.add({7200, stamp, 480, 0, .125f});
  script.add({7680, stamp + 100'000});
  script.add({8160, stamp + 200'000});
  wait_until([&] { return capture.buffered(Source::system) >= 3; }, "missing repeated release and retry");
  capture.close();
  const auto repeated = pop(capture);
  const auto retry = pop(capture).block;
  const auto next = pop(capture).block;
  require(repeated.diagnostic && repeated.diagnostic->api == "capture_release_buffer" && !repeated.block &&
          repeated.at.time_since_epoch() >= qpc && retry && retry->source_time.begin == qpc &&
          retry->capture_floor && *retry->capture_floor < approval &&
          retry->interleaved == std::vector<float>(960, .125f),
          "repeat failure advanced the original floor or exposed unconfirmed PCM");
  require(next && next->capture_floor && *next->capture_floor > idr && !capture.buffered(Source::system),
          "release failure poisoned disjoint PCM");
}

void packet_retry_overlap() {
  Script script;
  const auto start = stamp_now() - 500'000;
  script.add({0, start});
  AudioCapture capture(21, {true, false}, [&](Source) { return script.open(); });
  capture.open();
  require(!capture.failure(), "overlap warmup");
  script.add({480, start + 100'000, 480, 0, .875f, S_OK, AUDCLNT_E_BUFFER_ERROR});
  // Both halves intersect the failed packet. A successful release of the
  // first half must not retire the evidence covering the second half.
  script.add({480, start + 100'000, 240, 0, .25f});
  script.add({720, start + 150'000, 240, 0, .5f});
  script.add({960, start + 200'000});
  script.add({1440, start + 300'000});
  wait_until([&] { return capture.buffered(Source::system) >= 4; }, "missing split retry");
  capture.close();
  const auto failed = pop(capture);
  require(failed.diagnostic && failed.diagnostic->api == "capture_release_buffer" && !failed.block,
          "split retry lost the original failure");
  for (float value : {.25f, .5f}) {
    const auto block = pop(capture).block;
    require(block && !block->capture_floor && block->interleaved == std::vector<float>(480, value),
            "ambiguous retry entered the cast or lost its recording PCM");
  }
  const auto next = pop(capture).block;
  require(next && next->capture_floor == next->source_time.begin && !capture.buffered(Source::system),
          "non-overlapping packet failed to recover");
}

void endpoint_startup() {
  Script system, mic;
  system.add({0, 0, 0, 0, 0, E_ACCESSDENIED});
  AudioCapture capture(17, {true, true}, [&](Source s) {
    return (s == Source::system ? system : mic).open();
  });
  capture.open();
  auto d = capture.first_fault();
  require(capture.failure() && capture.failure()->state == SourceState::unauthorized && d &&
          d->source == RecordingAudioSource::system && d->hresult == std::uint32_t(E_ACCESSDENIED) &&
          d->phase == "startup" && d->api == "capture_get_buffer" && !system.released,
          "missing permission failure while the other endpoint was warming");
  Script invalid;
  invalid.add({0, 0, 480, AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR, 0, S_OK, E_FAIL});
  AudioCapture broken(18, {true, false}, [&](Source) { return invalid.open(); });
  broken.open();
  auto cleanup = broken.take_cleanup();
  require(broken.failure() && broken.first_fault()->reason == "packet_time" &&
          cleanup.size() == 1 && cleanup.front().kind == RecordingDiagnostic::Kind::cleanup &&
          cleanup.front().hresult == std::uint32_t(E_FAIL) && broken.take_cleanup().empty(),
          "startup release failure lost, repeated or promoted");
  Script idle;
  AudioCapture silent(19, {false, true}, [&](Source) { return idle.open(); });
  silent.open();
  d = silent.first_fault();
  require(silent.failure() && d && d->reason == "first_packet_timeout" && !d->hresult &&
          d->limit == 2'500'000'000 && d->observed >= d->limit, "empty endpoint did not time out");
}

void denied_while_releasing_bad_packet() {
  Script script;
  const auto start = stamp_now();
  script.add({0, start});
  AudioCapture capture(20, {false, true}, [&](Source) { return script.open(); });
  capture.open();
  require(!capture.failure(), "release denial warmup");
  script.add({480, start + 100'000, 480, AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR, 0, S_OK, E_ACCESSDENIED});
  script.add({960, start + 200'000});
  wait_until([&] { return !script.references; }, "denied endpoint kept polling");
  auto bad = pop(capture, Source::microphone);
  auto denied = pop(capture, Source::microphone);
  require(bad.diagnostic && bad.diagnostic->reason == "packet_time" && !bad.diagnostic->hresult &&
          capture.first_fault()->at == bad.at && denied.state == SourceState::unauthorized &&
          denied.diagnostic && denied.diagnostic->kind == RecordingDiagnostic::Kind::cleanup &&
          denied.diagnostic->api == "capture_release_buffer" &&
          denied.diagnostic->hresult == std::uint32_t(E_ACCESSDENIED) && script.entered == 2 &&
          script.released == 2 && !capture.buffered(Source::microphone),
          "bad packet hid terminal denial or permission failure displaced the first fault");
}

void blocked_endpoint() {
  Script system, mic;
  std::promise<void> unblock;
  {
    const auto start = stamp_now();
    system.add({0, start});
    mic.add({0, start});
    AudioCapture capture(21, {true, true}, [&](Source s) {
      return (s == Source::system ? system : mic).open();
    });
    capture.open();
    require(!capture.failure(), "blocked endpoint setup");
    const auto progress = capture.last_progress(Source::system);
    system.add({480, start + 100'000, 480, 0, .25f, S_OK, S_OK, unblock.get_future().share()});
    wait_until([&] { return system.entered == 2; }, "no held GetBuffer");
    // Media thread does not drain either queue while the first video frame
    // is being submitted. The second endpoint continues to advance.
    for (unsigned i = 1; i <= 54; ++i) {
      std::this_thread::sleep_until(progress + 10ms * i);
      mic.add({480ULL * i, start + 100'000ULL * i});
    }
    wait_until([&] { return capture.buffered(Source::microphone) >= 54; }, "independent producer stalled");
    auto d = capture.first_fault();
    require(d && d->reason == "source_timeout" && d->at == progress + 500ms && !d->hresult &&
            capture.buffered(Source::system) == 1 && capture.buffered(Source::system) == 1,
            "stall crossing first admission missed or counted twice");
    capture.close();
    require(capture.take_cleanup().empty() && system.released == 1 && system.references == 1,
            "closing or collecting cleanup waited for GetBuffer or released early");
    system.add({960, start + 200'000});
    unblock.set_value();
    wait_until([&] { return !system.references; }, "late endpoint not released");
    require(system.released == 2 && capture.buffered(Source::system) == 1, "late packet admitted after close");
    for (unsigned i = 0; i < 54; ++i)
      require(pop(capture, Source::microphone).block->device_timing->first_device_frame == 480ULL * i,
              "healthy endpoint packet loss or reordering during stall");
  }
}

void ingress_limits(bool by_frames, bool revoke = false) {
  Script script;
  const auto start = stamp_now() - 500'000;
  const UINT32 frames = by_frames ? 4800 : 1;
  const unsigned capacity = by_frames ? 20 : 2048;
  auto packet = [&](unsigned i) {
    const auto position = UINT64(i) * frames;
    script.add({position, start + position * 10'000'000 / 48000, frames});
  };
  packet(0);
  AudioCapture capture(23, {false, true}, [&](Source) { return script.open(); });
  capture.open();
  const auto s = Source::microphone;
  require(!capture.failure(), "ingress warmup");
  auto submit = [&](unsigned i) {
    if (by_frames) std::this_thread::sleep_until(RecordingClock::time_point(Time(start * 100)) + 100ms * i);
    packet(i);
  };
  submit(1);
  wait_until([&] { return capture.buffered(s) != 0; }, "first queued packet");
  auto held = capture.take(s);
  require(held && held->block, "take first packet");
  for (unsigned i = 2; i <= capacity + 2; ++i) submit(i);
  wait_until([&] { return script.released == capacity + 3; }, "input did not fill");
  // A subsequent read proves the last packet has completed admission.
  script.add({0, 0, 0, 0, 0, AUDCLNT_S_BUFFER_EMPTY});
  wait_until([&] { return script.entered == capacity + 4; }, "final packet not processed");
  require(!capture.take(s) && capture.buffered(s) == capacity, "in-flight budget or overflow slot lost");
  if (revoke) {
    script.add({0, 0, 0, 0, 0, E_ACCESSDENIED});
    wait_until([&] { return capture.buffered(s) == capacity + 1; }, "lost terminal error behind overflow");
    capture.consume(s);
    for (unsigned i = 1; i < capacity; ++i) require(pop(capture, s).block.has_value(), "lost queued input");
    const auto overflow = pop(capture, s);
    const auto denied = pop(capture, s);
    require(overflow.diagnostic && overflow.diagnostic->reason == "ingress_full" &&
            overflow.diagnostic->count == 2 && denied.state == SourceState::unauthorized &&
            denied.diagnostic && denied.diagnostic->hresult == static_cast<UINT32>(E_ACCESSDENIED) &&
            !capture.buffered(s), "terminal state replaced or reordered");
    return;
  }
  capture.consume(s);
  require(pop(capture, s).block->device_timing->first_device_frame == frames, "oldest queued block overwritten");
  submit(capacity + 3);
  wait_until([&] { return capture.buffered(s) == capacity; }, "no admission after capacity returned");
  capture.close();
  for (unsigned i = 2; i < capacity; ++i)
    require(pop(capture, s).block->device_timing->first_device_frame == UINT64(i) * frames, "queue order");
  auto loss = pop(capture, s).diagnostic;
  require(loss && loss->reason == "ingress_full" && !loss->hresult && loss->count == 2 &&
          loss->queued_packets == capacity && loss->max_packets == 2048 &&
          loss->queued_frames == UINT64(capacity) * frames && loss->max_frames == 96000, "wrong ingress loss");
  require(pop(capture, s).block->device_timing->first_device_frame == UINT64(capacity + 2) * frames &&
          !capture.buffered(s), "recovered packet overtook overflow or disappeared");
}

void cutoff_tail() {
  Script script;
  const auto start = stamp_now();
  script.add({0, start});
  AudioCapture capture(25, {true, false}, [&](Source) { return script.open(); });
  capture.open();
  require(!capture.failure(), "cutoff warmup");
  capture.set_cutoff(Time(start * 100) + 35ms);
  capture.set_cutoff(Time(start * 100) + 15ms);
  capture.set_cutoff(Time(start * 100) + 30ms);
  for (unsigned i = 1; i <= 5; ++i) script.add({480ULL * i, start + 100'000ULL * i});
  wait_until([&] { return script.released == 6; }, "tail was not observed");
  capture.close();
  require(capture.buffered(Source::system) == 2 && !capture.first_fault(), "pure suffix or lost tail");
  auto a = pop(capture), b = pop(capture);
  require(a.block && b.block && a.block->source_time.end == b.block->source_time.begin &&
          b.block->source_time.end == Time(start * 100) + 20ms, "lost crossing packet or anchor");
}

// Opt in with --endpoints on a machine with both devices. Keep all real
// samples in memory and require the complete first half-second after probing.
void exercise_endpoints() {
  for (auto selected : {Selection{true, false}, Selection{false, true}, Selection{true, true}}) {
    if (selected.system)
      require(probe_audio_source(RecordingAudioSource::system) == RecordingAudioStatus::available,
              "loopback probe");
    if (selected.microphone)
      require(probe_audio_source(RecordingAudioSource::microphone) == RecordingAudioStatus::available,
              "microphone probe");
    AudioCapture capture(17, selected);
    capture.open();
    if (capture.failure()) throw std::runtime_error(capture.failure()->detail);
    require(capture.service_interval() >= 1ms && capture.service_interval() <= 10ms, "WASAPI period");
    Audio audio(17, selected, audio_sample_rate, {384000, 2048});
    Timeline line;
    const auto start = RecordingClock::now().time_since_epoch();
    require(line.start(start), "endpoint timeline");
    FrameIndex copied{};
    auto drain = [&](Time through) {
      for (auto source : {Source::system, Source::microphone}) {
        if (!(source == Source::system ? selected.system : selected.microphone)) continue;
        for (auto n = capture.buffered(source); n; --n) {
          auto event = pop(capture, source);
          if (event.diagnostic) throw std::runtime_error(event.diagnostic->reason);
          require(event.block && event.block->device_timing, "unanchored real packet");
          auto result = audio.push_recovering(17, source, line, std::move(*event.block));
          require(result == PushResult::accepted || result == PushResult::discarded, "endpoint PCM rejected");
        }
        require(!audio.advance_gaps(17, source, line, through, start, GapReason::expired),
                "real endpoint must not manufacture a gap");
      }
      while (auto batch = audio.pull(line, through, 4096)) {
        require(batch->gaps.empty(), "gap concealed by inserted silence");
        copied += batch->frame_count;
      }
    };
    auto verify = [&](Time duration) {
      const auto target = static_cast<FrameIndex>(duration.count() * audio_sample_rate / 1'000'000'000);
      while (RecordingClock::now().time_since_epoch() < start + duration + 500ms && copied < target) {
        drain(std::min(start + duration, RecordingClock::now().time_since_epoch()));
        std::this_thread::sleep_for(capture.service_interval());
      }
      require(copied == target, "partial native endpoint coverage");
    };
    verify(500ms);
    require(copied == 24000, "partial endpoint startup coverage");
    if (selected.system && selected.microphone) {
      auto duration = 500ms;
      for (auto delay : {80ms, 350ms, 1150ms}) {
        // Simulate a stalled video submission on the media consumer only.
        std::this_thread::sleep_for(delay);
        auto system = capture.buffered(Source::system);
        auto microphone = capture.buffered(Source::microphone);
        duration += delay;
        verify(duration);
        std::cout << "consumer stall ms=" << delay.count() << " buffered system=" << system
                  << " microphone=" << microphone << " covered frames=" << copied << '\n';
      }
    }
    capture.close();
    if (auto d = capture.first_fault()) throw std::runtime_error(d->reason);
    require(capture.take_cleanup().empty(), "real endpoint failed to stop");
  }
}
}  // namespace

int main(int argc, char** argv) {
  if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION))) return 1;
  int code = 0;
  try {
    system_downmix_impulses();
    endpoint_startup();
    endpoint_faults();
    packet_clock();
    packet_first_observation();
    packet_retry_observation();
    packet_retry_overlap();
    denied_while_releasing_bad_packet();
    blocked_endpoint();
    ingress_limits(false);
    ingress_limits(false, true);
    ingress_limits(true);
    cutoff_tail();
    auto dir = std::filesystem::temp_directory_path() /
               ("SeriousShot-audio-" + std::to_string(GetCurrentProcessId()) + "-" +
                std::to_string(GetTickCount64()));
    require(std::filesystem::create_directory(dir), "test directory");
    bool live = argc == 2 && std::string_view(argv[1]) == "--endpoints";
    if (live) exercise_endpoints();
    bool synthetic = argc == 1 || live;
    auto input = dir / "video.mp4";
    if (synthetic)
      fixture(input);
    else
      std::filesystem::copy_file(argv[1], input);
    for (int i = 0; i < 4; ++i) {
      auto output = dir / (std::to_string(i) + ".mp4");
      exercise(input, output, {bool(i & 1), bool(i & 2)}, synthetic);
      if (synthetic) std::filesystem::remove(output);
    }
    if (synthetic) {
      auto output = dir / "recovered.mp4";
      pcm_stall(input, 90ms, false);
      pcm_stall(input, 200ms, true);
      pcm_failure(input, output);
      pcm_timeout(input, true);
      pcm_timeout(input, false);
      pcm_destructor(input);
      temporary_stall(input, output);
      encoding_first_failure(input, output);
      encoding_native_error(input, output);
      recover(input, output, TrackKind::microphone, 0, false);
      for (auto track : {TrackKind::mix, TrackKind::system, TrackKind::microphone})
        recover(input, output, track, 12288, false);
      recover(input, output, TrackKind::microphone, 12288, true);
    }
    std::filesystem::remove(input);
    if (synthetic)
      std::filesystem::remove(dir);
    else
      std::cout << dir << '\n';
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    code = 1;
  }
  MFShutdown();
  CoUninitialize();
  return code;
}

#include "platform/windows/windows_recording_audio.hpp"
#include "platform/windows/windows_recording_mp4.hpp"
#include "platform/windows/windows_recording_spool.hpp"
#include "platform/windows/windows_recording_timeline.hpp"

#include <windows.h>
#include <mfapi.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <future>
#include <iostream>
#include <numbers>
#include <thread>

using namespace hdrshot::recording_media;
using namespace hdrshot::windows_recording;
using namespace std::chrono_literals;

namespace {
namespace fs = std::filesystem;
using Path = fs::path;

void require(bool ok, const std::string& detail) {
  if (!ok) throw std::runtime_error(detail);
}

std::string word(unsigned value) {
  return {char(value >> 24), char(value >> 16), char(value >> 8), char(value)};
}
std::string box(std::string type, std::string data) {
  return word(static_cast<unsigned>(data.size() + 8)) + type + data;
}

// CTest needs no decoder or camera. The optional two paths replace this table
// fixture with an 80-frame synthetic HEVC and retain the movies for PyAV.
void still_fixture(const Path& video) {
  const auto z = word(0), one = word(1);
  auto table = box("stsd", z + one + box("hvc1", "fixture")) + box("stts", z + one + one + word(500)) +
               box("stsc", z + one + one + one + one) + box("stsz", z + word(4) + one) +
               box("stco", z + one + word(8)) + box("stss", z + one + one);
  auto minf = box("vmhd", z) + box("dinf", z) + box("stbl", table);
  auto media = box("mdhd", z + z + z + word(1000) + word(500)) + box("minf", minf);
  std::ofstream(video, std::ios::binary)
      << box("mdat", "A111") + box("moov", box("trak", box("tkhd", z + z) + box("mdia", media)));
}

Batch block(FrameIndex first, size_t frames) {
  return {first, frames, {}, {std::vector<float>(2 * frames, -1.f),
                            std::vector<float>(2 * frames, .75f), std::vector<float>(frames, .75f)},
          {}, {}, 3, {1, 1}};
}

void reader(const Path& dir) {
  // Two separated system runs. Mix sees one microphone run spanning both.
  spool::Sources sources;
  std::ofstream system, mic;
  const float stereo[]{.75f, -.375f, -.5f, .25f};
  const float mono[]{.75f, 0.f, -.75f};
  sources[0].append(system, dir, 0, 1, 1, std::span(stereo).first(2));
  sources[0].append(system, dir, 0, 4, 1, std::span(stereo).last(2));
  sources[1].append(mic, dir, 1, 1, 3, mono);
  system.close();
  mic.close();
  {
    spool::Reader mix(sources, TrackKind::mix, 6);
    std::array<short, 12> output{};
    mix.read(0, 2, output.data());
    mix.read(2, 4, output.data() + 4);
    require(output == std::array<short, 12>{0, 0, 32767, 8192, 0, 0, -24575, -24575, -16384, 8192, 0, 0},
            "float peak limiting and alignment");
  }
  for (const auto& lane : sources) fs::remove(lane.path);
}

void write_failure(const Path& video) {
  std::promise<void> started, resume;
  auto release = resume.get_future();
  AudioWriter::EncodingOptions options;
  options.pcm_capacity_frames = 960;
  options.before_pcm_write = [&](TrackKind kind, FrameIndex at) {
    if (kind == TrackKind::system && !at) {
      started.set_value();
      require(release.wait_for(3s) == std::future_status::ready, "write gate timeout");
    }
    if (kind == TrackKind::microphone && at) throw std::runtime_error("injected partial PCM");
  };
  AudioWriter writer(video, options);
  writer.write(block(0, 480));
  require(started.get_future().wait_for(2s) == std::future_status::ready, "write gate start");
  writer.advance_silence(4'800'000);
  require(!writer.written_frames() && writer.writable_frames() == 480, "unflushed gap or unbounded queue");
  writer.write(block(4'800'000, 480));
  writer.advance_silence(9'600'000);
  require(!writer.writable_frames() && !writer.written_frames(), "pending payload was not charged");
  resume.set_value();
  writer.drain();
  require(writer.pcm_fault() && writer.written_frames() == 4'800'000, "partial write advanced both lanes");
}

void short_read(const Path& video) {
  AudioWriter writer(video, AudioWriter::EncodingOptions{});
  writer.write(block(0, 48000));
  writer.drain();
  auto scratch = Path(video).concat(L".audio");
  fs::resize_file(scratch / "microphone.f32", 100);
  const auto output = video.parent_path() / "truncated.mp4";
  require(writer.finish(output, 1s, 48000, {true, true}) && writer.encoding_fault() &&
          !writer.recoverable_frames() && !fs::exists(output), "short read mistaken for silence");
}

void pump(AudioWriter& writer, Audio& audio, const Timeline& line, Time through) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (;;) {
    writer.advance_silence(audio.advance_silent_through(line, through));
    const auto capacity = writer.writable_frames();
    if (!capacity) {
      require(std::chrono::steady_clock::now() < deadline, "PCM stalled");
      std::this_thread::sleep_for(1ms);
      continue;
    }
    auto batch = audio.pull(line, through, std::min<size_t>(capacity, 4096));
    if (!batch) {
      require(!audio.missing_sample(), "sample coverage");
      break;
    }
    // Prove that no previously computed mix, even a full-scale marker,
    // is read back or copied into a source track.
    std::ranges::fill(batch->interleaved.at(0), -1.f);
    writer.write(std::move(*batch));
  }
}

void movie(AudioWriter& writer, const Audio& audio, const Timeline& line, const Path& path,
           Selection expected, FrameIndex frames) {
  const auto end = *line.cutoff();
  const auto used = audio.used_through(line, end);
  require(used == expected && audio.target_frames(line, end) == frames, "effective window or frame count");
  auto error = writer.finish(path, line.elapsed(end), frames, used);
  require(!error, error.value_or(""));
  std::ifstream input(path, std::ios::binary);
  const std::string file{std::istreambuf_iterator<char>(input), {}};
  auto at = file.rfind("moov");
  require(at != std::string::npos, "movie metadata");
  const std::string_view metadata(file.data() + at, file.size() - at);
  size_t after = 0;
  for (const auto& track : tracks_for(expected)) {
    auto header = metadata.find("tkhd", after ? after : metadata.find("tkhd") + 4);
    require(header != metadata.npos && metadata.substr(header + 4, 4) ==
            word(track.is_default ? 0x01000003 : 0x01000002), "default track");
    require(metadata.at(header + 51) == static_cast<char>(track.in_alternate_group), "alternate group");
    auto name = metadata.find("hdlr", header);
    require(name != metadata.npos && metadata.substr(name + 28, track.name.size()) == track.name, "name/order");
    after = name + 4;
  }
  require(metadata.find("tkhd", after ? after : metadata.find("tkhd") + 4) == metadata.npos, "extra track");
}

void tone(Audio& audio, const Timeline& line, Time t, Source source, std::uint64_t generation) {
  const bool stereo = source == Source::system;
  std::vector<float> signal;
  const unsigned hz = !line.map(t) ? 2100 : stereo ? 400 : 900;
  for (unsigned i = 0; i < 4800; ++i) {
    const auto v = static_cast<float>(.75 * std::cos(2 * std::numbers::pi * hz * i / 48000));
    signal.push_back(v);
    if (stereo) signal.push_back(-.5f * v);
  }
  require(audio.push(1, source, line, {{t, t + 100ms}, std::move(signal), {}, generation}) == PushResult::accepted,
          "input");
  require(audio.settle(1, source, t + 100ms, generation), "settle");
}

void switches(const Path& video, bool still, bool loss) {
  // 100 ms control changes or one microphone loss after 13 seconds.
  const int blocks = loss ? 140 : 40;
  Timeline line;
  require(line.start(0s) && line.stop(blocks * 100ms), "switch timeline");
  Audio audio(1, audio_sample_rate, {96000, 32});
  AudioWriter writer(video, AudioWriter::EncodingOptions{});
  for (int i = 0; i < (still ? 1 : 80); ++i) writer.note_video_pts(i * 500ms);
  for (int i = 0; i < blocks; ++i) {
    const Time at = i * 100ms;
    const int mask = loss ? (i < 130 ? 3 : 1) : i % 4;
    for (auto source : {Source::system, Source::microphone}) {
      const bool enabled = mask & (source == Source::system ? 1 : 2);
      auto generation = audio.generation_at(source, at);
      if (!enabled && generation) require(audio.close(1, source, generation, at), "close after loss or toggle");
      if (!enabled) continue;
      if (!generation) {
        generation = static_cast<unsigned>(i + 1);
        require(audio.activate(1, source, generation, at), "reopen");
      }
      tone(audio, line, at, source, generation);
    }
    pump(writer, audio, line, at + 100ms);
  }
  writer.drain();
  movie(writer, audio, line, video.parent_path() / (loss ? "lost.mp4" : "switches.mp4"),
        {true, true}, blocks * 4800);
}

void dynamic(const Path& video, bool still) {
  Timeline line;
  require(line.start(1s) && line.pause(13s, 13s) && line.resume(15s, 15s) && line.stop(43s), "timeline");
  Audio audio(1, audio_sample_rate, {96000, 32});
  const auto dir = video.parent_path();
  const auto scratch = Path(video).concat(L".audio");
  AudioWriter::EncodingOptions options;
  bool reject_once{};
  bool reject_first{};
  auto gate = std::make_shared<hdrshot::RecordingScopeGate>(1);
  gate->close(hdrshot::RecordingClock::time_point{43s});
  options.before_submit = [&](TrackKind kind, FrameIndex at) {
    if (kind == TrackKind::microphone && !at && reject_first) {
      gate->interrupt(hdrshot::RecordingClock::time_point{6s});
      throw std::runtime_error("obsolete first AAC packet");
    }
    if (kind == TrackKind::microphone && at == 770048 && reject_once) {
      reject_once = false;
      throw std::runtime_error("injected AAC rejection");
    }
  };
  AudioWriter writer(video, options);
  for (int i = 0; i < (still ? 1 : 80); ++i) writer.note_video_pts(i * 500ms);
  pump(writer, audio, line, 11s);
  require(writer.written_frames() == 480000 && !fs::exists(scratch), "initial silence stored");
  for (auto source : {Source::system, Source::microphone}) {
    const bool stereo = source == Source::system;
    const Time begin = stereo ? 11s : 23s, end = stereo ? 23s : 33s;
    require(audio.activate(1, source, 1, begin), "activation");
    for (Time t = begin; t < end; t += 100ms) {
      tone(audio, line, t, source, 1);
      pump(writer, audio, line, t + 100ms);
    }
    require(audio.close(1, source, 1, end), "close");
  }
  pump(writer, audio, line, 43s);
  writer.drain();
  require(!writer.pcm_error() && writer.written_frames() == 1920000, "sparse coverage");
  require(fs::file_size(scratch / "system.f32") == 3840000 && fs::file_size(scratch / "microphone.f32") == 1920000 &&
          std::distance(fs::directory_iterator(scratch), fs::directory_iterator{}) == 2, "spool bytes");
  movie(writer, audio, line, dir / "full.mp4", {true, true}, 1920000);
  auto tracks = tracks_for({true, true});
  auto rejected_layout = [&] {
    try {
      verify_mp4_layout(dir / "full.mp4", 40s, 1920000, tracks);
    } catch (const std::runtime_error&) {
      return true;
    }
    return false;
  };
  std::swap(tracks[1], tracks[2]);
  require(rejected_layout(), "alternate order mismatch ignored");
  std::swap(tracks[1], tracks[2]);
  tracks[1].is_default = true;
  require(rejected_layout(), "multiple defaults ignored");
  tracks[1].is_default = false;
  tracks[2].in_alternate_group = false;
  require(rejected_layout(), "alternate group mismatch ignored");
  // An earlier cutoff can arrive while the first AAC packet is being
  // submitted. A zero-length AAC prefix is irrelevant to a silent movie.
  reject_first = true;
  require(writer.finish(dir / "obsolete.mp4", 40s, 1920000, {true, true}) &&
          !writer.recoverable_frames(), "obsolete AAC zero-prefix failure");
  auto shorter = line;
  require(shorter.stop(limited_cutoff(43s, gate)), "native interruption during AAC");
  movie(writer, audio, shorter, dir / "revised.mp4", {}, 0);
  reject_first = false;
  reject_once = true;
  const auto rejected = dir / "rejected.mp4";
  require(writer.finish(rejected, 40s, 1920000, {true, true}) && writer.recoverable_frames() == 770048 &&
          !fs::exists(rejected), "common AAC prefix");
  writer.retain_audio_prefix(writer.recoverable_frames(), line);
  require(line.cutoff() == 19'042'666'666ns, "recover prefix across pause");
  movie(writer, audio, line, dir / "prefix.mp4", {true, false}, 770048);
  require(line.stop(18s), "new earlier stop");
  movie(writer, audio, line, dir / "single.mp4", {true, false}, 720000);
  require(line.stop(6s), "second earlier stop");
  movie(writer, audio, line, dir / "silent.mp4", {}, 0);
}

void silent(const Path& video, bool still) {
  Timeline line;
  require(line.start(1s) && line.pause(1500ms, 1500ms) && line.resume(2500ms, 2500ms) && line.stop(4s),
          "silent clock");
  Audio audio(1, audio_sample_rate, {96000, 32});
  AudioWriter writer(video, AudioWriter::EncodingOptions{});
  for (int i = 0; i < (still ? 1 : 80); ++i) writer.note_video_pts(i * 500ms);
  require(audio.activate(1, Source::system, 1, 0s) && audio.close(1, Source::system, 1, 1s) &&
          audio.activate(1, Source::system, 2, 1500ms) && audio.close(1, Source::system, 2, 2500ms),
          "only preview and pause");
  require(audio.activate(1, Source::microphone, 1, 3s) &&
          audio.close(1, Source::microphone, 1, 3s + 1ns), "sub-sample activation");
  require(audio.advance_gaps(1, Source::microphone, line, 4s, 4s, GapReason::final), "prove missing sample");
  pump(writer, audio, line, 4s);
  writer.drain();
  require(!fs::exists(Path(video).concat(L".audio")), "silence used PCM storage");
  movie(writer, audio, line, video.parent_path() / "blink.mp4", {false, true}, 96000);
  require(line.stop(3s), "exact stop");
  movie(writer, audio, line, video.parent_path() / "exact.mp4", {}, 0);
}
}  // namespace

int main(int argc, char** argv) {
  if ((argc != 1 && argc != 3) || FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
      FAILED(MFStartup(MF_VERSION))) return 1;
  int result = 0;
  try {
    const bool fixture = argc == 1;
    const auto dir = fixture ? fs::temp_directory_path() / ("SeriousShot-spool-" +
        std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64())) : Path(argv[2]);
    require(fs::create_directory(dir), "create unique test directory");
    const auto video = dir / "source.mp4";
    if (fixture) still_fixture(video);
    else fs::copy_file(argv[1], video);
    reader(dir);
    write_failure(video);
    short_read(video);
    dynamic(video, fixture);
    silent(video, fixture);
    switches(video, fixture, false);
    switches(video, fixture, true);
    require(!fs::exists(Path(video).concat(L".audio")), "scratch not reclaimed");
    if (fixture) {
      for (const auto name : {"source", "full", "prefix", "single", "silent", "revised", "blink", "exact",
                              "switches", "lost"})
        fs::remove(dir / (std::string(name) + ".mp4"));
      require(fs::remove(dir), "unexpected test file");
    }
    std::cout << "Dynamic PCM, prefix recovery and AAC track layout passed\n";
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    result = 1;
  }
  MFShutdown();
  CoUninitialize();
  return result;
}

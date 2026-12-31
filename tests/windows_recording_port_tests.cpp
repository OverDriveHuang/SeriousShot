#include "platform/windows/windows_qt_ports.hpp"
#include "platform/windows/windows_recording_candidate.hpp"
#include "platform/windows/windows_recording_port.hpp"
#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_recording_recovery.hpp"
#include "platform/windows/windows_recording_trace.hpp"
#include "platform/windows/windows_cast_mix.hpp"
#include "platform/windows/windows_cast_sender.hpp"
#include "platform/windows/windows_recording_timeline.hpp"
#include "test_support.hpp"

#include <deque>

#include <QApplication>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFile>
#include <QPainter>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <iostream>

using namespace hdrshot;
using namespace std::chrono_literals;
namespace {

void report(const Error& error) {
  std::cerr << error.module;
  for (const auto& [key, value] : error.safe_context) std::cerr << " " << key << "=" << value;
  std::cerr << '\n';
}

namespace recovery {
using namespace hdrshot::recording_media;
using namespace hdrshot::windows_recording;
using Point = RecordingClock::time_point;

struct Ingress {
  std::deque<AudioInputEvent> events[2];
  std::size_t buffered(Source source) const { return events[static_cast<int>(source)].size(); }
  std::optional<AudioInputEvent> take(Source source) {
    auto& queue = events[static_cast<int>(source)];
    if (queue.empty()) return {};
    auto event = std::move(queue.front());
    queue.pop_front();
    return event;
  }
  void consume(Source) {}
  void packet(Source source, Time begin, Time end, float sample) {
    const auto frames = (end - begin).count() * 48000 / 1'000'000'000;
    events[static_cast<int>(source)].push_back({Point{end},
        PcmBlock{{begin, end}, std::vector<float>(frames * (source == Source::system ? 2 : 1), sample)}});
  }
  void interrupt(Source source, Time at) {
    events[static_cast<int>(source)].push_back({Point{at}, {},
        RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault,
          .source = source == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone,
          .reason = "device_position", .at = Point{at}}, SourceState::interrupted});
  }
};

void missing_source(Source lost, Time duration) {
  Timeline line;
  HDRSHOT_CHECK(line.start(0ns));
  Audio audio(1, {true, true}, 48000, {192000, 4096});
  Ingress in;
  const auto healthy = lost == Source::system ? Source::microphone : Source::system;
  const auto track = lost == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone;
  const auto amplitude = [](Source source) { return source == Source::system ? .25f : .125f; };
  unsigned events{};
  RecordingInputs inputs(1, audio, line, [&](const RecordingDiagnostic& fact) {
    HDRSHOT_CHECK(fact.source == track && events < 3);
    const auto current = audio.level(lost);
    if (events++ == 0) {
      HDRSHOT_CHECK(fact.kind == RecordingDiagnostic::Kind::fault &&
                    fact.reason == "device_position" && fact.at == Point{100ms});
      HDRSHOT_CHECK(current.state == SourceState::interrupted && current.peak == 0.f);
    } else if (events == 2) {
      HDRSHOT_CHECK(fact.kind == RecordingDiagnostic::Kind::recovered &&
                    fact.reason == "source_resumed" && fact.at == Point{600ms});
      HDRSHOT_CHECK(current.state == SourceState::available && current.peak == amplitude(lost));
    } else {
      HDRSHOT_CHECK(fact.kind == RecordingDiagnostic::Kind::fault &&
                    fact.reason == "source_timeout" && fact.at == Point{1250ms});
      HDRSHOT_CHECK(current.state == SourceState::interrupted && current.peak == 0.f);
    }
    HDRSHOT_CHECK(audio.level(healthy).state == SourceState::available &&
                  audio.level(healthy).peak == amplitude(healthy));
  });
  for (auto source : {Source::system, Source::microphone}) {
    in.packet(source, 0ms, 100ms, amplitude(source));
    if (source == lost) in.interrupt(source, 100ms);
    else in.packet(source, 100ms, 100ms + duration, amplitude(source));
    in.packet(source, 100ms + duration, 600ms, amplitude(source));
  }
  inputs.pump(in, Point{1200ms}, 600ms, false);
  HDRSHOT_CHECK(events == 2);
  HDRSHOT_CHECK(audio.take_level(lost).peak == amplitude(lost));
  HDRSHOT_CHECK(audio.level(lost).state == SourceState::available && audio.level(lost).peak == 0.f);
  HDRSHOT_CHECK(audio.take_level(healthy).peak == amplitude(healthy));
  HDRSHOT_CHECK(audio.take_level(healthy).peak == 0.f);
  auto batch = audio.pull(line, 600ms, 48000);
  HDRSHOT_CHECK(batch && batch->frame_count == 28800 && batch->gaps.size() == 1);
  const auto count = static_cast<FrameIndex>(duration.count() * 48000 / 1'000'000'000);
  HDRSHOT_CHECK(batch->gaps[0].source == lost && batch->gaps[0].first_frame == 4800 &&
                batch->gaps[0].end_frame == 4800 + count);
  for (FrameIndex i = 0; i < batch->frame_count; ++i) {
    const bool missing = i >= 4800 && i < 4800 + count;
    const float sys = missing && lost == Source::system ? 0.f : .25f;
    const float mic = missing && lost == Source::microphone ? 0.f : .125f;
    HDRSHOT_CHECK(batch->interleaved[1][2*i] == sys && batch->interleaved[2][i] == mic &&
                  batch->interleaved[0][2*i] == sys + mic);
  }
  // At 600 ms the track was covered exactly. Past that point a genuine
  // missing tail must still raise its own timeout on just the lost source.
  in.packet(healthy, 600ms, 650ms, amplitude(healthy));
  inputs.pump(in, Point{1250ms}, 650ms, false);
  HDRSHOT_CHECK(events == 3);
}

void stop_during_outage() {
  Timeline line;
  HDRSHOT_CHECK(line.start(0ns));
  Audio audio(1, {true, true}, 48000, {768000, 4096});
  Ingress in;
  RecordingInputs inputs(1, audio, line, [](RecordingDiagnostic) {});
  in.packet(Source::system, 0s, 9850ms, .25f);
  in.packet(Source::microphone, 0s, 9800ms, .125f);
  in.interrupt(Source::microphone, 9800ms);
  HDRSHOT_CHECK(line.stop(10s));
  inputs.pump(in, Point{10200ms}, 10s, true);
  // A real tail packet arriving inside the grace interval wins over zeros.
  in.packet(Source::system, 9850ms, 9900ms, .25f);
  in.interrupt(Source::system, 9900ms);
  inputs.pump(in, Point{10300ms}, 10s, true);
  inputs.seal_gaps(10s);
  auto batch = audio.pull(line, 10s, 500000);
  HDRSHOT_CHECK(batch && batch->frame_count == 480000 && batch->gaps.size() == 2);
  for (FrameIndex i = 0; i < batch->frame_count; ++i) {
    const float sys = i < 475200 ? .25f : 0.f;
    const float mic = i < 470400 ? .125f : 0.f;
    HDRSHOT_CHECK(batch->interleaved[1][2*i] == sys && batch->interleaved[2][i] == mic &&
                  batch->interleaved[0][2*i] == sys + mic);
  }
}

void resumed_meter() {
  Timeline line;
  HDRSHOT_CHECK(line.start(0ns));
  Audio audio(1, {true, false}, 48000, {960, 2});
  Ingress in;
  RecordingInputs inputs(1, audio, line, [](RecordingDiagnostic) { HDRSHOT_CHECK(false); });
  inputs.begin_segment();
  HDRSHOT_CHECK(audio.level(Source::system).state == SourceState::waiting &&
                audio.level(Source::system).peak == 0.f);
  in.packet(Source::system, 0ms, 10ms, 1.f);
  inputs.pump(in, Point{10ms}, 10ms, false);
  HDRSHOT_CHECK(audio.level(Source::system).state == SourceState::available &&
                audio.level(Source::system).peak == 1.f);
  HDRSHOT_CHECK(line.pause(10ms, 0ms) && line.resume(35ms, 40ms));
  inputs.begin_segment();
  HDRSHOT_CHECK(audio.level(Source::system).state == SourceState::waiting &&
                audio.take_level(Source::system).peak == 0.f);
  in.packet(Source::system, 40ms, 50ms, .125f);
  inputs.pump(in, Point{50ms}, 50ms, false);
  HDRSHOT_CHECK(audio.level(Source::system).state == SourceState::available &&
                audio.take_level(Source::system).peak == .125f);
  HDRSHOT_CHECK(audio.level(Source::microphone).state == SourceState::unselected &&
                audio.level(Source::microphone).peak == 0.f);
}

void trace_boundaries() {
  using Kind = RecordingDiagnostic::Kind;
  RecordingRequest request{};
  auto since = std::make_shared<std::atomic<RecordingClock::duration::rep>>(0);
  request.diagnostic_since = since;
  std::vector<RecordingDiagnostic> facts;
  RecordingTrace trace(request, [&](RecordingDiagnostic fact) { facts.push_back(std::move(fact)); });
  trace.accepted = Point{10ms};
  trace.finishing = Point{100ms};
  for (int i = 0; i < 300; ++i) trace.note({.kind = Kind::summary});
  trace.note({.kind = Kind::fault, .source = RecordingAudioSource::system, .at = Point{5ms}});
  HDRSHOT_CHECK(facts.size() == 65 && facts.back().phase == "startup");
  trace.note({.kind = Kind::fault, .source = RecordingAudioSource::microphone, .at = Point{120ms}});
  HDRSHOT_CHECK(facts.back().phase == "finish");
  trace.flush(0);
  HDRSHOT_CHECK(facts.back().reason == "diagnostics_omitted" && facts.back().count == 236);
  trace.note({.kind = Kind::cleanup, .reason = "capture_arrival", .at = Point{90ms}});
  HDRSHOT_CHECK(facts.back().phase == "capture");
  *since = RecordingClock::duration::max().count();
  trace.note({.kind = Kind::fatal});
  *since = 1;
  facts.clear();
  Timeline line;
  HDRSHOT_CHECK(line.start(10ms));
  const Gap gap{Source::system, GapReason::expired, {20ms, 30ms}, 480, 960};
  trace.phase = "capture";
  trace.gaps({&gap, 1}, line);
  trace.phase = "finish";
  trace.flush(720);
  HDRSHOT_CHECK(facts.size() == 1 && facts[0].phase == "capture" &&
                facts[0].first_frame == 480 && facts[0].end_frame == 720);
  RecordingTrace broken(request, [](RecordingDiagnostic) { throw std::runtime_error("sink"); });
  broken.note({.kind = Kind::fatal});
  broken.measure(false, RecordingClock::now());
  broken.gaps({&gap, 1}, line);
  broken.flush(960);
}

void pressure() {
  Timeline line;
  HDRSHOT_CHECK(line.start(0ns));
  Audio audio(1, {true, true}, 48000, {960, 2});
  Ingress in;
  RecordingInputs inputs(1, audio, line, [](RecordingDiagnostic) {});
  for (int i = 0; i < 12; ++i) in.packet(Source::system, 10ms*i, 10ms*(i+1), .25f);
  in.interrupt(Source::microphone, 0ns);
  std::size_t count{};
  for (int turn = 0; turn < 20 && count < 5760; ++turn) {
    inputs.pump(in, Point{1s}, 120ms, false);
    if (auto batch = audio.pull(line, 120ms, 5760)) {
      count += batch->frame_count;
      for (float value : batch->interleaved[1]) HDRSHOT_CHECK(value == .25f);
      for (auto gap : batch->gaps) HDRSHOT_CHECK(gap.source == Source::microphone);
    }
  }
  HDRSHOT_CHECK(!inputs.pending() && count == 5760);
}
}  // namespace recovery


// These tests need neither a physical monitor nor access to the microphone.
void pause_after_silence() {
  using namespace recording_media;
  Timeline timeline;
  Time committed{};
  Audio audio(1, 48000, {48000, 48});
  HDRSHOT_CHECK(timeline.start(1s));
  const auto cursor = audio.advance_silent_through(timeline, 1010ms);
  HDRSHOT_CHECK(cursor == 480);
  windows_recording::commit_silence(timeline, 1010ms, cursor, committed);
  HDRSHOT_CHECK(timeline.pause(1009ms, committed));
  HDRSHOT_CHECK(audio.activate(1, Source::microphone, 1, 1500ms));
  HDRSHOT_CHECK(timeline.resume(1900ms, 2s));
  audio.refresh_levels(timeline);
  HDRSHOT_CHECK(audio.push(1, Source::microphone, timeline,
      {{2s, 2010ms}, std::vector<float>(480, .25f), {}, 1}) == PushResult::accepted);
  HDRSHOT_CHECK(audio.settle(1, Source::microphone, 2010ms, 1));
  const auto first = audio.pull(timeline, 2010ms, 960);
  HDRSHOT_CHECK(first && first->first_frame == 480 && first->frame_count == 480);
  HDRSHOT_CHECK(first->interleaved[2].front() == .25f && first->interleaved[2].back() == .25f);
}

void approval_after_pause() {
  using namespace recording_media;
  using windows_cast::LiveCadence;
  Timeline timeline;
  HDRSHOT_CHECK(timeline.start(1s));
  HDRSHOT_CHECK(timeline.pause(1500ms, 1s));
  HDRSHOT_CHECK(timeline.resume(1900ms, 2s));
  const auto frame = timeline.map(2100ms);
  HDRSHOT_CHECK(frame && *frame == 600ms);
  for (const auto edge : {0ns, 100ns, 900ns, 1000ns, 1100ns}) {
    const auto observed = 2500ms + edge;
    const auto active = timeline.elapsed(observed);
    HDRSHOT_CHECK(active == 1s + edge);
    const auto pts = LiveCadence::after_approval(*frame, active);
    const auto encoded_us = pts / 100ns / 10;
    HDRSHOT_CHECK(encoded_us * 1us >= active && encoded_us * 1us < active + 1us);
    // A packet stamped after approval can still contain an older sample.
    Batch batch{48'480, 1, 2511ms, {}};
    batch.capture_floor = observed - 100ns;
    const auto earlier = cast_capture_floor_us(timeline, batch);
    HDRSHOT_CHECK(earlier && *earlier < encoded_us);
    batch.capture_floor = observed + 1us;
    const auto later = cast_capture_floor_us(timeline, batch);
    HDRSHOT_CHECK(later && *later >= encoded_us);
  }
}

void dual_queries() {
  WindowsFileStorePort files;
  int prompts = 0;
  WindowsRecordingPort port(files, nullptr, [&] { ++prompts; return WindowsBorderlessAccess{}; });
  RecordingQuery movie{OperationId{1}, {}, {}};
  RecordingQuery cast{OperationId{2}, {}, cast_format(RecordingRange::sdr, {}), {},
                      RecordingTarget::cast, RecordingCastSettings{}};
  QEventLoop loop;
  std::vector<OperationId> completed;
  bool invalid = true;
  const auto done = [&](auto id, auto result) {
    invalid &= !result && QThread::currentThread() == qApp->thread();
    completed.push_back(id);
    if (completed.size() == 2) loop.quit();
  };
  port.resolve(movie, done);
  port.resolve(cast, done);
  port.cancel_resolve(movie.id);
  movie.id = OperationId{3};
  port.resolve(movie, done);
  QTimer::singleShot(3000, &loop, &QEventLoop::quit);
  loop.exec();
  HDRSHOT_CHECK(!prompts && invalid && completed.size() == 2);
  HDRSHOT_CHECK(std::ranges::count(completed, movie.id) == 1 && std::ranges::count(completed, cast.id) == 1);
}

void live_audio_gate() {
  using windows_cast::Mix;
  struct Tap {
    std::uint64_t generation{1}, revision{}, through{};
    std::int64_t pts{};
    int sent{}, mask{};
    bool sealed{true}, closed{};
    std::uint64_t source_generation() const { return generation; }
    bool revoke_audio(std::uint64_t value) { through = value; return sealed; }
    void close() { closed = true; }
    void audio_state(std::uint64_t rev, std::int64_t at, std::uint8_t sources) {
      revision = rev;
      pts = at;
      mask = sources;
    }
    void audio(std::uint64_t gen, std::uint64_t rev, std::int64_t at, std::int64_t capture_floor,
               std::span<const std::int16_t> pcm) {
      HDRSHOT_CHECK(gen == generation && rev == revision && rev > through && at >= pts);
      HDRSHOT_CHECK(at == 1000 && capture_floor == 517);
      HDRSHOT_CHECK(pcm.size() == 2 && pcm[0] == 1200 && pcm[1] == -1200);
      ++sent;
    }
  } sender;
  Mix mix;
  Mix::Packet packet;
  recording_media::Batch batch{1, 1, 1ms, {{1200.f / 32768, -1200.f / 32768}, {1.f, 1.f}, {1.f}}};
  batch.active_mask = 3;
  batch.source_generation = {1, 1};
  recording_media::Timeline timeline;
  HDRSHOT_CHECK(timeline.start(1s));
  const auto begin = [&] {
    return mix.begin(sender, mix.freeze(sender), batch,
                     recording_media::cast_capture_floor_us(timeline, batch), packet);
  };
  mix.update(sender, 0, {}, 0ns);
  HDRSHOT_CHECK(!sender.revision && !begin());
  mix.update(sender, 3, {1, 1}, 1ns);
  HDRSHOT_CHECK(!begin());  // No capture evidence.
  batch.capture_floor = 1s - 1ns;
  HDRSHOT_CHECK(!begin());  // A partial pre-origin block must not be clamped to zero.
  HDRSHOT_CHECK(!mix.begin(sender, mix.freeze(sender), batch, -1, packet));
  HDRSHOT_CHECK(!mix.begin(sender, mix.freeze(sender), batch, 21, packet));
  batch.capture_floor = 1s;
  HDRSHOT_CHECK(sender.revision == 1 && sender.pts == 20 && begin() && packet.capture_floor_us == 0);
  Mix::convert(batch, packet);
  mix.revoke(sender);
  mix.commit(sender, packet);
  HDRSHOT_CHECK(sender.through == 1 && !sender.sent && !begin());
  mix.update(sender, 3, {1, 3}, 1ms);
  mix.commit(sender, packet);
  HDRSHOT_CHECK(!sender.sent && !begin());
  batch.source_generation[1] = 3;
  batch.first_frame = 48;
  batch.capture_floor = 1s + 517999ns;
  HDRSHOT_CHECK(begin());
  Mix::convert(batch, packet);
  const auto in_flight = mix.freeze(sender);
  ++sender.generation;
  mix.commit(sender, packet);
  HDRSHOT_CHECK(!mix.begin(sender, in_flight, batch, recording_media::cast_capture_floor_us(timeline, batch), packet));
  HDRSHOT_CHECK(!sender.sent && begin());
  Mix::convert(batch, packet);
  mix.commit(sender, packet);
  HDRSHOT_CHECK(sender.sent == 1);
  batch.capture_floor.reset();
  HDRSHOT_CHECK(!begin());
  mix.commit(sender, packet);
  HDRSHOT_CHECK(sender.sent == 1);  // Failed admission cannot reuse the previous conversion.
  batch.capture_floor = 1s + 1ms;
  mix.revoke(sender);
  mix.update(sender, 0, {}, 2ms);
  HDRSHOT_CHECK(!sender.mask && sender.revision == 3 && !begin());
  sender.sealed = false;
  mix.revoke(sender);
  HDRSHOT_CHECK(sender.closed);
}

void earlier_native_stop() {
  using namespace recording_media;
  using windows_recording::limited_cutoff;
  const auto gate = std::make_shared<RecordingScopeGate>(7);
  Timeline timeline;
  HDRSHOT_CHECK(timeline.start(1s));
  Audio audio(1, 48000, {48000, 48});
  HDRSHOT_CHECK(audio.activate(1, Source::system, 1, 1s));
  HDRSHOT_CHECK(audio.activate(1, Source::microphone, 1, 2500ms));
  gate->close(RecordingClock::time_point{3s});
  timeline.stop(3s);
  const auto verified = limited_cutoff(3s, gate);
  HDRSHOT_CHECK(verified == 3s && audio.used_through(timeline, verified).microphone);
  // Native closure precedes the GUI stop command. The candidate must be
  // invalidated without waiting for its version to change.
  gate->interrupt(RecordingClock::time_point{2s});
  const auto current = limited_cutoff(verified, gate);
  HDRSHOT_CHECK(current == 2s && current < verified);
  timeline.stop(current);
  const auto used = audio.used_through(timeline, current);
  HDRSHOT_CHECK(used.system && !used.microphone);
  gate->close(RecordingClock::time_point{2500ms});
  HDRSHOT_CHECK(limited_cutoff(3s, gate) == 2s);
  HDRSHOT_CHECK(limited_cutoff(1500ms, gate) == 1500ms);
}

void no_callback_close() {
  WindowsFileStorePort files;
  WindowsRecordingPort port(files, nullptr, {}, [](recording_media::Source) -> IAudioCaptureClient* {
    return nullptr;
  });
  auto gate = std::make_shared<RecordingScopeGate>(1);
  RecordingSourceCommand command{1, RecordingAudioSource::microphone, 1, {}, true,
                                 RecordingClock::now(), {}, gate};
  HDRSHOT_CHECK(!port.set_audio_source(command, {}));
  HDRSHOT_CHECK(port.set_audio_source(command, [](auto) {}));
  command.enabled = false;
  ++command.generation;
  HDRSHOT_CHECK(port.set_audio_source(command, {}));
  HDRSHOT_CHECK(!port.set_audio_source(command, {}));
  QEventLoop loop;
  bool released = false;
  HDRSHOT_CHECK(port.close_audio_scope(1, [&] { released = true; loop.quit(); }));
  QTimer::singleShot(3000, &loop, &QEventLoop::quit);
  if (!released) loop.exec();
  HDRSHOT_CHECK(released);
}

void early_exit(bool timeout) {
  QTemporaryDir folder;
  HDRSHOT_CHECK(folder.isValid());
  WindowsFileStorePort files;
  WindowsRecordingWindows windows;
  WindowsRecordingPort port(files, &windows);
  const auto id = SessionId{3};
  const auto generation = windows.prepare_attempt(id, DisplayId{9});
  HDRSHOT_CHECK(generation.has_value());
  const QString path = folder.filePath("occupied");
  QFile marker(path);
  HDRSHOT_CHECK(marker.open(QIODevice::WriteOnly));
  marker.write("unchanged");
  marker.close();
  QEventLoop loop;
  std::vector<RecordingEvent> events;
  bool gui_only = true, draining = false;
  RecordingRequest request{id, {}, path.toStdString(), RecordingClock::now() + (timeout ? -1s : 5s)};
  port.start(request, [&](SessionId attempt, RecordingEvent event) {
    gui_only &= QThread::currentThread() == qApp->thread() && attempt == id;
    if (auto* drain = std::get_if<RecordingProtectionDrained>(&event)) {
      draining = true;
      windows.drain_attempt(id, drain->generation);
      QEventLoop nested;
      QTimer::singleShot(30, &nested, &QEventLoop::quit);
      nested.exec();
      draining = false;
    }
    if (std::holds_alternative<RecordingReleased>(event)) gui_only &= !draining;
    if (std::holds_alternative<RecordingReleased>(event)) loop.quit();
    events.push_back(std::move(event));
  });
  port.stop_or_cancel({SessionId{2}, RecordingStopReason::quit, RecordingClock::now(), 1});
  HDRSHOT_CHECK(!port.set_paused({SessionId{2}, 1, true, RecordingClock::now()}));
  QTimer::singleShot(5000, &loop, &QEventLoop::quit);
  loop.exec();
  HDRSHOT_CHECK(gui_only);
  HDRSHOT_CHECK(events.size() == 3);
  HDRSHOT_CHECK(std::get<RecordingProtectionDrained>(events.front()).generation == *generation);
  HDRSHOT_CHECK(!windows.generation(id));
  const auto& error = std::get<RecordingFailure>(events[1]).error;
  if (timeout) {
    HDRSHOT_CHECK(error.safe_context.at("reason") == "first_frame_timeout");
  } else {
    HDRSHOT_CHECK(error.code == ErrorCode::path_not_writable);
  }
  HDRSHOT_CHECK(std::holds_alternative<RecordingReleased>(events.back()));
  HDRSHOT_CHECK(marker.open(QIODevice::ReadOnly));
  HDRSHOT_CHECK(marker.readAll() == "unchanged");
  HDRSHOT_CHECK(QDir(folder.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).size() == 1);
}

void write_marker(const QString& path, const QByteArray& contents) {
  QFile file(path);
  HDRSHOT_CHECK(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  HDRSHOT_CHECK(file.write(contents) == contents.size() && file.flush());
}

QByteArray read_marker(const QString& path) {
  QFile file(path);
  HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
  return file.readAll();
}

// Model the worker after media verification, using actual temporary files.
void candidate_lifetime() {
  QTemporaryDir folder;
  HDRSHOT_CHECK(folder.isValid());
  WindowsFileStorePort store;
  QtRecordingFile file, other;
  auto source = file.prepare(store, folder.path().toStdString());
  HDRSHOT_CHECK(source && other.prepare(store, folder.path().toStdString()));
  write_marker(source.value(), "source");
  auto unrelated = other.prepare_trimmed_path();
  write_marker(unrelated, "other attempt");
  windows_recording::MovieCandidate candidate(file);
  HDRSHOT_CHECK(!candidate.reuse_or_discard(2s, 96000));
  auto first = file.prepare_trimmed_path();
  write_marker(first, "verified");
  candidate.verified(first, 2s, 96000);
  file.discard_trimmed(source.value());
  file.discard_trimmed(unrelated);
  HDRSHOT_CHECK(candidate.reuse_or_discard(2s, 96000) && candidate.path() == first);
  HDRSHOT_CHECK(read_marker(first) == "verified");
  HDRSHOT_CHECK(!candidate.reuse_or_discard(2s, 95999) && !QFile::exists(first));
  auto second = file.prepare_trimmed_path();
  write_marker(second, "shorter");
  candidate.verified(second, 2s, 95999);
  HDRSHOT_CHECK(!candidate.reuse_or_discard(2s - 1ns, 95999) && !QFile::exists(second));
  const auto old_layout = file.prepare_trimmed_path();
  write_marker(old_layout, "system + mic");
  candidate.verified(old_layout, 2s, 96000, {true, true});
  HDRSHOT_CHECK(candidate.reuse_or_discard(2s, 96000, {true, true}));
  HDRSHOT_CHECK(!candidate.reuse_or_discard(2s, 96000, {true, false}) && !QFile::exists(old_layout));
  HDRSHOT_CHECK(read_marker(source.value()) == "source");
  HDRSHOT_CHECK(read_marker(unrelated) == "other attempt");
}

void locked_candidate_and_publication() {
  QTemporaryDir folder;
  HDRSHOT_CHECK(folder.isValid());
  WindowsFileStorePort store;
  QString recovery;
  {
    QtRecordingFile file;
    auto source = file.prepare(store, folder.path().toStdString());
    HDRSHOT_CHECK(source.has_value());
    write_marker(source.value(), "source");
    windows_recording::MovieCandidate candidate(file);
    auto first = file.prepare_trimmed_path();
    write_marker(first, "obsolete");
    candidate.verified(first, 2s, 0);
    auto handle = CreateFileW(first.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HDRSHOT_CHECK(handle != INVALID_HANDLE_VALUE);
    const bool reused = candidate.reuse_or_discard(1s, 0);
    CloseHandle(handle);
    HDRSHOT_CHECK(!reused && candidate.path().isEmpty() && read_marker(first) == "obsolete");
    auto next = file.prepare_trimmed_path();
    write_marker(next, "correct");
    candidate.verified(next, 1s, 0);
    handle = CreateFileW(next.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_READ,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HDRSHOT_CHECK(handle != INVALID_HANDLE_VALUE);
    const auto result = file.publish(candidate.path());
    CloseHandle(handle);
    HDRSHOT_CHECK(!result && result.error().recovery_path == next.toStdString());
    HDRSHOT_CHECK(!QFile::exists(first) && !QFile::exists(source.value()));
    recovery = next;
    file.discard_trimmed(recovery);
  }
  HDRSHOT_CHECK(read_marker(recovery) == "correct");
}

void existing_movie_name() {
  QTemporaryDir folder;
  HDRSHOT_CHECK(folder.isValid());
  WindowsFileStorePort store;
  QtRecordingFile file;
  HDRSHOT_CHECK(file.prepare(store, folder.path().toStdString()).has_value());
  // Seed the identical target name without depending on the wall clock.
  const auto original = file.prepare_trimmed_path();
  write_marker(original, "existing");
  const auto occupied = file.publish(original);
  HDRSHOT_CHECK(occupied.has_value());
  const auto next = file.prepare_trimmed_path();
  write_marker(next, "new");
  const auto saved = file.publish(next);
  HDRSHOT_CHECK(saved && saved.value().ends_with(" (2).mp4"));
  HDRSHOT_CHECK(read_marker(QString::fromStdString(saved.value())) == "new");
  HDRSHOT_CHECK(read_marker(QString::fromStdString(occupied.value())) == "existing");
}

class TestPattern final : public QWidget {
 public:
  TestPattern() : QWidget(nullptr, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool) {
    setAttribute(Qt::WA_ShowWithoutActivating);
    resize(520, 340);
    move(64, 64);
    connect(&timer_, &QTimer::timeout, this, [this] { ++frame_; update(); });
    timer_.start(16);
  }

 private:
  void paintEvent(QPaintEvent*) override {
    QPainter painter(this);
    painter.fillRect(rect(), QColor(20, 68, 108));
    painter.fillRect(0, 0, width() / 2, height(), QColor(214, 132, 32));
    painter.fillRect((frame_ * 4) % width(), 0, 12, height(), Qt::white);
    painter.fillRect(48, 48, 64, 64, Qt::red);
    painter.fillRect(192, 48, 64, 64, Qt::green);
    painter.setPen(Qt::white);
    painter.drawText(rect(), Qt::AlignCenter, QString::number(frame_));
  }
  QTimer timer_;
  int frame_{};
};

// Explicit manual target only. Record the interior of a moving test window,
// keeping desktop content out of the requested rectangle.
void live(const QStringList& args) {
  TestPattern pattern;
  pattern.show();
  QApplication::processEvents();
  const auto handle = reinterpret_cast<HWND>(pattern.winId());
  RECT bounds{};
  HDRSHOT_CHECK(GetWindowRect(handle, &bounds));
  const auto monitor = MonitorFromWindow(handle, MONITOR_DEFAULTTONULL);
  MONITORINFO info{sizeof(info)};
  HDRSHOT_CHECK(monitor && GetMonitorInfoW(monitor, &info));
  const auto screen = info.rcMonitor;
  HDRSHOT_CHECK(bounds.right - bounds.left >= 432 && bounds.bottom - bounds.top >= 272);
  DisplaySnapshot display;
  display.id = DisplayId{reinterpret_cast<std::uintptr_t>(monitor)};
  display.capture_size_px = {int(screen.right - screen.left), int(screen.bottom - screen.top)};
  RecordingSelection selection{display, 1, {int(bounds.left - screen.left + 16),
                                            int(bounds.top - screen.top + 16), 400, 240}};
  RecordingFormat format;
  format.range = args.contains("--hdr") ? RecordingRange::hdr : RecordingRange::sdr;
  if (args.contains("--444")) format.chroma_preference = RecordingChromaPreference::prefer_444;
  if (args.contains("--p3")) format.sdr_gamut = RecordingSdrGamut::display_p3;
  if (args.contains("--60")) format.frame_rate = RecordingFrameRate::fps_60;
  if (args.contains("--120")) format.frame_rate = RecordingFrameRate::fps_120;
  if (args.contains("--low")) format.quality = RecordingQuality::low;
  if (args.contains("--high")) format.quality = RecordingQuality::high;
  const bool zero = args.contains("--zero");
  QTemporaryDir scratch;
  HDRSHOT_CHECK(scratch.isValid());
  const auto folder = zero ? scratch.path() : args.at(2);
  RecordingAudioSelection audio{args.contains("--system"), args.contains("--microphone")};
  QEventLoop loop;
  WindowsFileStorePort files;
  WindowsRecordingWindows windows;
  WindowsRecordingPort port(files, &windows);
  const SessionId id{1};
  const auto generation = windows.prepare_attempt(id, display.id);
  std::optional<RecordingReceipt> receipt;
  std::optional<RecordingPauseApplied> pause;
  std::optional<RecordingClock::time_point> t0, resume, cutoff;
  unsigned results{}, releases{};
  bool installed{}, drained{}, resumed{}, cancelled{}, matching_spec{}, wrong_attempt{};
  QTimer guard;
  guard.setSingleShot(true);
  QObject::connect(&guard, &QTimer::timeout, &loop, &QEventLoop::quit);
  guard.start(55000);  // Optional WGC consent can take up to 30 s before recording starts.
  const auto stop = [&] {
    const auto now = RecordingClock::now();
    cutoff = now - 125ms;
    port.stop_or_cancel({id, RecordingStopReason::user, now, 1});
    port.stop_or_cancel({id, RecordingStopReason::interrupted, *cutoff, 2});
  };
  auto gate = std::make_shared<RecordingScopeGate>(1);
  bool accepted_audio = true;
  port.resolve({{1}, selection, format, {}}, [&](OperationId query, auto resolved) {
    if (!resolved) {
      report(resolved.error());
      loop.quit();
      return;
    }
    RecordingRequest request{id, resolved.value(), folder.toStdString(), RecordingClock::now() + 6s, query};
    request.scope_gate = gate;
    request.audio_scope = gate->scope;
    port.start(std::move(request),
        [&](SessionId attempt, RecordingEvent event) {
          wrong_attempt |= attempt != id;
          if (auto first = std::get_if<RecordingFirstFrame>(&event)) {
            const auto& spec = first->resolved;
            matching_spec = spec.format == format && spec.audio == RecordingAudioSelection{} &&
                            spec.selection == selection;
            t0 = first->timeline_at;
            if (zero) {
              // Deliver a delayed stop at the exact first hardware admission boundary.
              port.stop_or_cancel({id, RecordingStopReason::user, first->accepted_at, 1});
              return;
            }
            port.stop_or_cancel({id, RecordingStopReason::startup_timeout, RecordingClock::now()});
            // This manual smoke test opens only the explicitly requested
            // inputs, after the user-approved live video actually started.
            for (auto source : {RecordingAudioSource::system, RecordingAudioSource::microphone}) {
              if (audio.includes(source)) {
                accepted_audio &= port.set_audio_source(
                    {gate->scope, source, 1, id, true, RecordingClock::now(), display, gate},
                    [&](auto update) { accepted_audio &= update.phase != RecordingSourcePhase::failed; });
              }
            }
            QTimer::singleShot(800, &loop, [&] { port.set_paused({id, 1, true, RecordingClock::now()}); });
          } else if (auto applied = std::get_if<RecordingPauseApplied>(&event)) {
            if (applied->paused) {
              pause = *applied;
              QTimer::singleShot(450, &loop, [&] { port.set_paused({id, 2, false, RecordingClock::now()}); });
            } else {
              resume = applied->at;
              resumed = pause && pause->elapsed == applied->elapsed;
              QTimer::singleShot(1000, &loop, stop);
            }
          } else if (auto installed_stop = std::get_if<RecordingStopCutoffInstalled>(&event)) {
            installed |= installed_stop->version == 2;
          } else if (auto drain = std::get_if<RecordingProtectionDrained>(&event)) {
            drained = drain->generation == generation;
            windows.drain_attempt(id, drain->generation);
          } else if (auto result = std::get_if<RecordingReceipt>(&event)) {
            ++results;
            receipt = *result;
            std::cout << "file=" << receipt->exact_path << " duration_ns=" << receipt->duration.count() << '\n';
            if (receipt->interruption) report(receipt->interruption->error);
          } else if (auto problem = std::get_if<RecordingFailure>(&event)) {
            ++results;
            report(problem->error);
          } else if (std::holds_alternative<RecordingCancelled>(event)) {
            ++results;
            cancelled = true;
          } else if (std::holds_alternative<RecordingReleased>(event)) {
            ++releases;
            loop.quit();
          }
        });
  });
  loop.exec();
  HDRSHOT_CHECK(!wrong_attempt && matching_spec && t0 && drained && results == 1 && releases == 1);
  if (zero) {
    HDRSHOT_CHECK(cancelled && !receipt);
    QDirIterator files_left(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    HDRSHOT_CHECK(!files_left.hasNext());
    return;
  }
  HDRSHOT_CHECK(t0 && pause && resume && cutoff && resumed && installed && drained);
  HDRSHOT_CHECK(receipt && !receipt->interruption);
  HDRSHOT_CHECK(accepted_audio && receipt->resolved.format == format && receipt->used_audio == audio);
  HDRSHOT_CHECK(receipt->duration == pause->at - *t0 + (*cutoff - *resume));
  HDRSHOT_CHECK(QFile::exists(QString::fromStdString(receipt->exact_path)));
}

}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  const auto args = app.arguments();
  if (args.size() >= 3 && args[1] == "--live")
    return test::run({{"native recording, pause and earlier stop", [&] { live(args); }}});
  return test::run({
      {"independent casting and movie probes can cancel separately", dual_queries},
      {"pause cannot shorten already committed silent spans", pause_after_silence},
      {"approval uses active time and preserves the original PCM floor", approval_after_pause},
      {"source and video revocation fence live PCM", live_audio_gate},
      {"earlier native cutoff invalidates pending tracks before GUI stop", earlier_native_stop},
      {"accepted source can close without a status callback", no_callback_close},
      {"per-source fault and recovery preserve the other track", [] {
         for (auto source : {recording_media::Source::system, recording_media::Source::microphone})
           for (auto duration : {10ms, 200ms}) recovery::missing_source(source, duration);
       }},
      {"preserve the common grid to hand stop after both inputs fail", recovery::stop_during_outage},
      {"bounded diagnostics keep phase, clip gaps and isolate sink failures", recovery::trace_boundaries},
      {"resume never replays a pre-pause peak", recovery::resumed_meter},
      {"full media FIFO keeps the pending healthy block", recovery::pressure},
      {"timeout releases protected windows without creating a movie", [] { early_exit(true); }},
      {"file preparation failure drains exactly once", [] { early_exit(false); }},
      {"reuse only a verified movie with matching duration and audio frames", candidate_lifetime},
      {"locked obsolete movie does not replace the recovery file", locked_candidate_and_publication},
      {"publication preserves existing movies", existing_movie_name},
  });
}

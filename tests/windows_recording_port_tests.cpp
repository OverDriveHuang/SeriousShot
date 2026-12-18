#include "platform/windows/windows_qt_ports.hpp"
#include "platform/windows/windows_recording_candidate.hpp"
#include "platform/windows/windows_recording_port.hpp"
#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_recording_recovery.hpp"
#include "platform/windows/windows_recording_trace.hpp"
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
  std::vector<RecordingAudioLevel> levels;
  RecordingInputs inputs(1, audio, line, [&](RecordingEvent event) {
    if (const auto* level = std::get_if<RecordingAudioLevel>(&event)) levels.push_back(*level);
  });
  for (auto source : {Source::system, Source::microphone}) {
    const auto amplitude = source == Source::system ? .25f : .125f;
    in.packet(source, 0ms, 100ms, amplitude);
    if (source == lost) in.interrupt(source, 100ms);
    else in.packet(source, 100ms, 100ms + duration, amplitude);
    in.packet(source, 100ms + duration, 600ms, amplitude);
  }
  inputs.pump(in, Point{1200ms}, 600ms, false);
  const auto track = lost == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone;
  std::optional<Point> fault;
  bool recovered{};
  for (const auto& level : levels) {
    if (level.status != RecordingAudioStatus::available) {
      HDRSHOT_CHECK(level.source == track && level.peak == 0.f);
      fault = level.at;
    } else if (level.source == track && fault) {
      HDRSHOT_CHECK(level.at > *fault && level.peak > 0.f);
      recovered = true;
    }
  }
  HDRSHOT_CHECK(fault && recovered);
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
}

void stop_during_outage() {
  Timeline line;
  HDRSHOT_CHECK(line.start(0ns));
  Audio audio(1, {true, true}, 48000, {768000, 4096});
  Ingress in;
  RecordingInputs inputs(1, audio, line, [](RecordingEvent) {});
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
  std::vector<RecordingAudioLevel> levels;
  RecordingInputs inputs(1, audio, line, [&](RecordingEvent event) {
    if (auto* level = std::get_if<RecordingAudioLevel>(&event)) levels.push_back(*level);
  });
  inputs.begin_segment();
  HDRSHOT_CHECK(levels.empty());
  in.packet(Source::system, 0ms, 10ms, 1.f);
  inputs.pump(in, Point{10ms}, 10ms, false);
  HDRSHOT_CHECK(levels.size() == 1 && levels.front().peak == 1.f);
  HDRSHOT_CHECK(line.pause(10ms, 0ms) && line.resume(35ms, 40ms));
  inputs.begin_segment();
  HDRSHOT_CHECK(levels.size() == 2 && levels.back().status == RecordingAudioStatus::available &&
                levels.back().peak == 0.f && levels.back().at > levels.front().at);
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
  RecordingInputs inputs(1, audio, line, [](RecordingEvent) {});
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
  port.resolve({{1}, selection, format, audio}, [&](OperationId query, auto resolved) {
    if (!resolved) {
      report(resolved.error());
      loop.quit();
      return;
    }
    port.start({id, resolved.value(), folder.toStdString(), RecordingClock::now() + 6s, query},
        [&](SessionId attempt, RecordingEvent event) {
          wrong_attempt |= attempt != id;
          if (auto first = std::get_if<RecordingFirstFrame>(&event)) {
            const auto& spec = first->resolved;
            matching_spec = spec.format == format && spec.audio == audio && spec.selection == selection;
            t0 = first->timeline_at;
            if (zero) {
              // Deliver a delayed stop at the exact first hardware admission boundary.
              port.stop_or_cancel({id, RecordingStopReason::user, first->accepted_at, 1});
              return;
            }
            port.stop_or_cancel({id, RecordingStopReason::startup_timeout, RecordingClock::now()});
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
  HDRSHOT_CHECK(receipt->resolved.format == format && receipt->resolved.audio == audio);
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

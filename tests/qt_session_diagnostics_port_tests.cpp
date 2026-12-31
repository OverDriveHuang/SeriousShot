#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "application/recording_diagnostics.hpp"
#include "platform/windows/windows_capture_diagnostics.hpp"
#include "test_support.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <filesystem>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
using namespace hdrshot;
constexpr const char* build = "2026-09-08 00:00:00";
QByteArray read(const std::string& path) {
  QFile file(QString::fromStdString(path));
  HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
  return file.readAll();
}
void write(const QString& path, const QByteArray& bytes) {
  QFile file(path);
  HDRSHOT_CHECK(file.open(QIODevice::WriteOnly));
  HDRSHOT_CHECK(file.write(bytes) == bytes.size());
}
DiagnosticEvent completion(std::string format = "PNG", std::string range = "HDR") {
  DiagnosticEvent event{};
  event.subsystem = "export"; event.command = "copy"; event.stage = "complete";
  event.outcome = "success";
  event.safe_context = {{"format", std::move(format)}, {"range", std::move(range)}, {"elapsedMs", "1234"}};
  return event;
}
void starts_rotate_only_owned_logs() {
  QTemporaryDir dir;
  HDRSHOT_CHECK(dir.isValid());
  const auto legacy = dir.filePath("runtime.jsonl");
  const auto foreign = dir.filePath("notes.log");
  write(legacy, "old log"); write(foreign, "keep this");
  HDRSHOT_CHECK(QDir(dir.path()).mkdir("runtime-20200101-000000-000-000.log"));
  const auto link = dir.filePath("runtime-20200101-000000-001-000.log");
  std::error_code ec;
  std::filesystem::create_symlink(foreign.toStdString(), link.toStdString(), ec);
  const bool linked = !ec; // Windows may require a symlink privilege.
  std::string previous;
  for (int launch = 0; launch < 5; ++launch) {
    QtSessionDiagnosticsPort log(dir.path().toStdString());
    HDRSHOT_CHECK(log.start(build, launch % 2 == 0 ? "macOS" : "Windows").has_value());
    const auto path = log.exact_path();
    HDRSHOT_CHECK(path != previous);
    HDRSHOT_CHECK(read(path).contains("start SeriousShot build=2026-09-08_00:00:00 platform="));
    if (launch == 0) HDRSHOT_CHECK(QFileInfo::exists(legacy));
    else {
      HDRSHOT_CHECK(!QFileInfo::exists(legacy));
      HDRSHOT_CHECK(QFileInfo::exists(QString::fromStdString(previous)));
    }
    const auto logs = QDir(dir.path()).entryList({"runtime*.log", "runtime.jsonl"}, QDir::Files | QDir::NoSymLinks);
    HDRSHOT_CHECK(logs.size() == 2);
    HDRSHOT_CHECK(read(foreign.toStdString()) == "keep this");
    HDRSHOT_CHECK(QFileInfo(dir.filePath("runtime-20200101-000000-000-000.log")).isDir());
    if (linked) HDRSHOT_CHECK(QFileInfo(link).isSymLink());
    previous = path;
  }
  HDRSHOT_CHECK(QFileInfo::exists(QString::fromStdString(previous))); // no delete on exit
}
void failed_start_preserves_previous() {
  QTemporaryDir dir;
  const auto old = dir.filePath("runtime.jsonl");
  write(old, "keep");
  const auto blocked = dir.filePath("not-a-directory");
  write(blocked, "block");
  QtSessionDiagnosticsPort failed(blocked.toStdString());
  HDRSHOT_CHECK(!failed.start(build, "macOS"));
  HDRSHOT_CHECK(read(old.toStdString()) == "keep");
  QtSessionDiagnosticsPort valid(dir.path().toStdString());
  HDRSHOT_CHECK(valid.start(build, "Windows").has_value());
  const auto before = read(valid.exact_path());
  HDRSHOT_CHECK(!valid.start(build, "Windows"));
  HDRSHOT_CHECK(read(valid.exact_path()) == before);
  HDRSHOT_CHECK(read(old.toStdString()) == "keep");
}
void compact_results_and_errors_only() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build, "macOS").has_value());
  const auto header = read(log.exact_path());
  for (const auto* subsystem : {"export", "capture", "tray_menu", "settings_window"}) {
    for (const auto* outcome : {"started", "triggered", "success", "observed"}) {
      DiagnosticEvent noise{};
      noise.subsystem = subsystem; noise.stage = "encode_started"; noise.outcome = outcome;
      HDRSHOT_CHECK(log.record(noise).has_value());
    }
  }
  HDRSHOT_CHECK(read(log.exact_path()) == header);
  auto result = completion("JPEG", "SDR");
  result.safe_context["path"] = "/private/secret";
  result.safe_context["text"] = "secret-content";
  result.destination_name = "secret-filename.png";
  HDRSHOT_CHECK(log.record(result).has_value());
  result.outcome = "failure"; result.error_code = "storage_full";
  result.safe_context["range"] = "unknown";
  result.safe_context["reason"] = "publication_not_visible";
  HDRSHOT_CHECK(log.record(result).has_value());
  result.outcome = "cancelled";
  HDRSHOT_CHECK(log.record(result).has_value());
  DiagnosticEvent capture{};
  capture.subsystem = "capture"; capture.outcome = "failure";
  capture.error_code = "permission_denied\nINJECTED";
  capture.safe_context["reason"] = "/private/secret\nINJECTED";
  HDRSHOT_CHECK(log.record(capture).has_value());
  const auto bytes = read(log.exact_path());
  HDRSHOT_CHECK(bytes.count('\n') == 5);
  HDRSHOT_CHECK(bytes.contains("copy JPEG SDR 1234ms ok\n"));
  HDRSHOT_CHECK(bytes.contains("copy JPEG unknown 1234ms failure code=storage_full reason=publication_not_visible\n"));
  HDRSHOT_CHECK(bytes.contains("copy JPEG unknown 1234ms cancelled\n"));
  HDRSHOT_CHECK(!bytes.contains("secret"));
}
void two_hundred_results_under_twenty_kb() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build, "Windows").has_value());
  for (int i = 0; i < 200; ++i) {
    auto result = completion(i % 2 ? "JPEG" : "PNG", i % 3 ? "HDR" : "SDR");
    result.command = i % 3 == 0 ? "save_as" : i % 3 == 1 ? "save" : "copy";
    result.safe_context["elapsedMs"] = "12345";
    if (i % 40 == 0) { result.outcome = "failure"; result.error_code = "path_not_writable"; }
    HDRSHOT_CHECK(log.record(result).has_value());
  }
  const auto bytes = read(log.exact_path());
  HDRSHOT_CHECK(bytes.count('\n') == 201);
  HDRSHOT_CHECK(bytes.size() < 20000);
  std::cout << "200 operations + startup: " << bytes.size() << " bytes\n";
}
void concurrent_results_do_not_interleave() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build, "macOS").has_value());
  const auto worker = [&] {
    for (int i = 0; i < 50; ++i) HDRSHOT_CHECK(log.record(completion()).has_value());
  };
  std::thread a(worker), b(worker);
  a.join(); b.join();
  const auto bytes = read(log.exact_path());
  HDRSHOT_CHECK(bytes.count('\n') == 101);
  HDRSHOT_CHECK(bytes.count("copy PNG HDR 1234ms ok\n") == 100);
}
void detailed_mode_hot_switch_preserves_file_and_privacy() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build, "macOS").has_value());
  const auto path = log.exact_path();
  HDRSHOT_CHECK(!log.detailed_logging());
  DiagnosticEvent event{};
  event.session_id = SessionId{12}; event.operation_id = OperationId{3};
  event.subsystem = "capture"; event.stage = "native_return"; event.outcome = "success";
  event.safe_context = {{"width","4112"},{"currentEDR","4.5"},{"api","captureImageWithFilter"},
      {"path","/Users/private/company"}, {"text","secret content"}, {"ICC","private-profile"},
      {"nativeCode","1\nsecret"}, {"reason","user secret"}, {"windowTitle","secret window"}};
  HDRSHOT_CHECK(log.record(event).has_value());
  HDRSHOT_CHECK(!read(path).contains("native_return"));
  log.set_detailed_logging(true);
  HDRSHOT_CHECK(log.detailed_logging());
  HDRSHOT_CHECK(log.record(event).has_value());
  const Error error{ErrorCode::capture_failed, "fixture", Retryability::same_input,
      {{"reason","fixture_failure"},{"nativeCode","-3801"},{"path","/private/hidden"}}};
  auto copied = error;
  record_diagnostic_stage(&log, SessionId{12}, OperationId{3}, "capture",
      "failure_origin", "failure", {}, &copied);
  auto detailed = read(path);
  HDRSHOT_CHECK(detailed.contains("session=12 op=3 capture.native_return success"));
  HDRSHOT_CHECK(detailed.contains("width=4112"));
  HDRSHOT_CHECK(detailed.contains("currentEDR=4.5"));
  HDRSHOT_CHECK(detailed.contains("nativeCode=-3801"));
  HDRSHOT_CHECK(detailed.contains("at=tests/qt_session_diagnostics_port_tests.cpp:"));
  HDRSHOT_CHECK(detailed.contains("function="));
  for (auto* forbidden : {"secret","/Users","/private","company","private-profile"})
    HDRSHOT_CHECK(!detailed.contains(forbidden));
  log.set_detailed_logging(false);
  log.set_detailed_logging(false); // Idempotent: one transition only.
  HDRSHOT_CHECK(log.record(event).has_value());
  HDRSHOT_CHECK(log.exact_path() == path);
  auto bytes = read(path);
  HDRSHOT_CHECK(bytes.count("capture.native_return") == 1);
  HDRSHOT_CHECK(bytes.count("mode=detailed") == 1);
  HDRSHOT_CHECK(bytes.count("mode=simple") == 1);
}

void hot_switch_is_safe_while_worker_records() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build, "Windows").has_value());
  std::thread worker([&] { for (int i=0;i<100;++i) (void)log.record(completion()); });
  for (int i=0;i<20;++i) log.set_detailed_logging(i%2==0);
  worker.join();
  auto bytes=read(log.exact_path());
  HDRSHOT_CHECK(bytes.count('\n') == 121);
  HDRSHOT_CHECK(bytes.count("logging mode=") == 20);
}
void capture_compatibility_fields_survive_actual_sink() {
  QTemporaryDir dir;
  QtSessionDiagnosticsPort log(dir.path().toStdString());
  HDRSHOT_CHECK(log.start(build,"Windows").has_value());
  const auto before=read(log.exact_path());
  auto write_capture=[&](bool g,bool b,bool hdr) {
    const WindowsCaptureOptions options{g,b,0.5};
    const float normal=hdr?static_cast<float>(80.0/204.0):1.0F;
    const auto selected=resolve_capture_adjustment(options,hdr,normal);
    HDRSHOT_CHECK(selected.has_value());
    record_capture_adjustment_diagnostics(&log,SessionId{7},OperationId{9},42,
        options,selected.value(),204.0,normal,hdr);
  };
  write_capture(true,true,true);
  HDRSHOT_CHECK(read(log.exact_path())==before);
  log.set_detailed_logging(true);
  for (bool g : {false,true}) for (bool b : {false,true}) write_capture(g,b,true);
  write_capture(true,true,false);
  const auto bytes=read(log.exact_path());
  HDRSHOT_CHECK(bytes.count("windows.color.capture.options")==5);
  HDRSHOT_CHECK(bytes.count("windows.color.capture.white_applied")==5);
  HDRSHOT_CHECK(bytes.contains("source=gain_on"));
  HDRSHOT_CHECK(bytes.contains("source=gain_off"));
  HDRSHOT_CHECK(bytes.contains("reason=white_bypass_on"));
  HDRSHOT_CHECK(bytes.contains("reason=white_bypass_off"));
  HDRSHOT_CHECK(bytes.contains("diffuseWhite=204"));
  HDRSHOT_CHECK(bytes.contains("scale=0.392156"));
  HDRSHOT_CHECK(bytes.contains("scale=0.5"));
  HDRSHOT_CHECK(bytes.contains("scale=1 "));
  HDRSHOT_CHECK(bytes.contains("displayId=42"));
  HDRSHOT_CHECK(bytes.contains("session=7"));
  HDRSHOT_CHECK(bytes.contains("op=9"));
  const WindowsCaptureOptions tiny{true,true,1e-8};
  record_capture_adjustment_diagnostics(&log,SessionId{7},OperationId{9},42,tiny,
      resolve_capture_adjustment(tiny,true,1.0F).value(),204.0,1.0F,true);
  HDRSHOT_CHECK(read(log.exact_path()).contains("scale=1e-08"));
}
void recording_events_are_private_and_ordered_on_disk() {
  using namespace std::chrono_literals;
  using Kind = RecordingDiagnostic::Kind;
  QTemporaryDir dir;
  QtSessionDiagnosticsPort sink(dir.path().toStdString());
  HDRSHOT_CHECK(sink.start(build, "macOS").has_value());
  RecordingDiagnostics log;
  log.attach(&sink);
  RecordingRequest request{};
  request.attempt = SessionId{41};
  request.capability_query = OperationId{27};
  request.output_directory = "/private/secret";
  log.begin(request);
  const RecordingDiagnostic old{Kind::fault, RecordingAudioSource::microphone, "pcm_rejected"};
  log.observe(old);
  const auto path = sink.exact_path();
  HDRSHOT_CHECK(!read(path).contains("recording."));
  sink.set_detailed_logging(true);
  log.attach(&sink);
  log.observe(old);  // queued before enabling
  log.observe({.kind = Kind::fault, .source = RecordingAudioSource::system, .reason = "clock_delta",
               .observed = 21000000, .expected = 10000000, .limit = 20834});
  log.observe({.kind = Kind::fault, .source = RecordingAudioSource::microphone, .reason = "pcm_copy",
               .native_code = -12731});
  log.observe({Kind::recovered, RecordingAudioSource::system, "source_resumed"});
  log.stop({request.attempt, RecordingStopReason::user, RecordingClock::now(), 3});
  log.observe({.kind = Kind::gap, .source = RecordingAudioSource::system, .reason = "gap_final",
               .first_frame = 480, .end_frame = 960});
  log.finish(RecordingReceipt{request.resolved, 20ms, "/private/secret.mp4"});
  auto bytes = read(path);
  HDRSHOT_CHECK(!bytes.contains("pcm_rejected") && bytes.contains("incomplete=1"));
  HDRSHOT_CHECK(bytes.contains("session=41 op=27 recording.fault observed"));
  HDRSHOT_CHECK(bytes.contains("source=system reason=clock_delta"));
  HDRSHOT_CHECK(bytes.contains("observed=21000000 expected=10000000 limit=20834"));
  HDRSHOT_CHECK(bytes.contains("nativeCode=-12731 source=microphone reason=pcm_copy"));
  HDRSHOT_CHECK(bytes.contains("recording.recovered available"));
  HDRSHOT_CHECK(bytes.contains("recording.stop user") && bytes.contains("version=3"));
  HDRSHOT_CHECK(bytes.contains("recording.gap submitted") && bytes.contains("firstFrame=480 endFrame=960"));
  HDRSHOT_CHECK(bytes.contains("recording.result saved") && bytes.contains("durationNs=20000000"));
  HDRSHOT_CHECK(bytes.count("firstFaultSeq=1 ") == 6);
  log.begin(request);
  Error error{ErrorCode::path_not_writable, "secret", Retryability::never,
              {{"operation","publish"}, {"native_error","28"}, {"reason","secret_device"},
               {"detail","secret"}, {"nativeDomain","secret"}}};
  log.finish(RecordingFailure{error, "/private/secret", 21ms});
  const RecordingInterrupted old_interruption{
      RecordingInterruption{{}, {ErrorCode::capture_failed, "test", Retryability::never,
                                 {{"reason", "screen_stream_stopped"}}}}, RecordingClock::now()};
  sink.set_detailed_logging(false);
  log.attach(&sink);
  HDRSHOT_CHECK(request.diagnostic_since && request.diagnostic_since->load() ==
      RecordingClock::time_point::max().time_since_epoch().count());
  sink.set_detailed_logging(true);
  log.attach(&sink);
  log.interrupted(old_interruption);
  log.begin(request);
  const auto stopped = RecordingClock::now();
  log.observe({.kind = Kind::fatal, .reason = "writer_append", .at = stopped,
               .native_code = -11800, .cutoff = stopped, .error_code = ErrorCode::path_not_writable});
  log.observe({.kind = Kind::cleanup, .reason = "stream_stop", .native_code = -3801});
  log.finish(RecordingFailure{{ErrorCode::path_not_writable, "test", Retryability::never,
      {{"reason", "writer_append"}}}, {}});
  const auto trace = read(path);
  const auto failure = trace.indexOf("recording.backend_stop failure");
  const auto cleanup = trace.indexOf("recording.cleanup failure");
  const auto result = trace.indexOf("recording.result failed");
  HDRSHOT_CHECK(failure >= 0 && cleanup > failure && result > cleanup);
  HDRSHOT_CHECK(trace.mid(failure, cleanup - failure).contains("nativeCode=-11800 reason=writer_append"));
  HDRSHOT_CHECK(trace.mid(failure, cleanup - failure).contains("cutoffNs="));
  HDRSHOT_CHECK(trace.mid(cleanup).contains("nativeCode=-3801 reason=stream_stop"));
  // The start request is seq=1. All three lines must point to the
  // original encoder/write failure, not to the later cleanup error.
  HDRSHOT_CHECK(trace.mid(failure).count("firstFaultSeq=2") == 3);
  HDRSHOT_CHECK(!trace.contains("screen_stream_stopped") && trace.contains("durationNs=21000000"));
  log.begin(request);
  const auto earlier = RecordingClock::now();
  log.observe({Kind::fault, RecordingAudioSource::system, "device_position", earlier + 2ms});
  log.observe({Kind::fault, RecordingAudioSource::microphone, "packet_format", earlier});
  log.observe({Kind::fault, RecordingAudioSource::system, "packet_time", earlier});
  log.finish(RecordingReceipt{request.resolved, 1s, "secret"});
  const auto reordered = read(path).mid(trace.size());
  HDRSHOT_CHECK(reordered.contains("reason=device_position seq=2 firstFaultSeq=2"));
  HDRSHOT_CHECK(reordered.contains("reason=packet_format seq=3 firstFaultSeq=3"));
  HDRSHOT_CHECK(reordered.contains("reason=packet_time seq=4 firstFaultSeq=3"));
  HDRSHOT_CHECK(reordered.contains("seq=5 firstFaultSeq=3"));
  DiagnosticEvent forged{};
  forged.subsystem = "recording";
  forged.outcome = "failure";
  forged.safe_context = {{"reason","secret_device"}, {"source","secret"}, {"observed","23.7"},
      {"limit","9223372036854775808"}, {"endFrame","1e3"}, {"api","secret"}, {"nativeCode","28x"}};
  HDRSHOT_CHECK(sink.record(forged).has_value());
  sink.set_detailed_logging(false);
  log.attach(&sink);
  log.observe(old);
  log.finish(RecordingCancelled{});
  HDRSHOT_CHECK(sink.record(forged).has_value());
  bytes = read(path);
  HDRSHOT_CHECK(bytes.contains("recording.result publish_failed_retained") && bytes.contains("nativeCode=28 "));
  for (const auto* forbidden : {"secret", "/private", " observed=23.7", "9223372036854775808", "1e3",
                                "nativeCode=28x", "pcm_rejected", "cancelled"})
    HDRSHOT_CHECK(!bytes.contains(forbidden));
}

void recording_windows_native_and_cutoff_fields_on_disk() {
  using namespace std::chrono_literals;
  using Kind = RecordingDiagnostic::Kind;
  constexpr auto system = RecordingAudioSource::system;
  QTemporaryDir dir;
  QtSessionDiagnosticsPort sink(dir.path().toStdString());
  HDRSHOT_CHECK(sink.start(build, "Windows").has_value());
  sink.set_detailed_logging(true);
  RecordingDiagnostics log;
  log.attach(&sink);
  const auto path = sink.exact_path();
  const auto started = RecordingClock::now();
  const Error probe{ErrorCode::permission_denied, "secret", Retryability::after_user_action,
      {{"reason", "microphone_permission_denied"}, {"probeReason", "wasapi"}, {"api", "capture_activate"},
       {"hresult", "2147942405"}, {"source", "microphone"}, {"detail", "secret_device"},
       {"observedTicks", std::to_string(RecordingClock::now().time_since_epoch().count())}}};
  log.probe(OperationId{9}, started, probe);
  const auto initial = read(path);
  HDRSHOT_CHECK(initial.contains("session=0 op=9 recording.probe failure"));
  HDRSHOT_CHECK(initial.contains("hresult=0x80070005 source=microphone reason=wasapi phase=probe api=capture_activate"));
  HDRSHOT_CHECK(!initial.contains("firstFaultSeq=") && !initial.contains("observedTicks"));

  RecordingRequest request{};
  request.attempt = SessionId{7};
  request.capability_query = OperationId{10};
  log.begin(request);
  log.observe({.kind = Kind::summary, .reason = "wgc_denied", .observed = 0,
               .phase = "startup", .api = "GraphicsCaptureAccess.GetResults"});
  log.observe({.kind = Kind::summary, .reason = "video_submit", .observed = 350000000, .phase = "capture"});
  log.observe({.kind = Kind::summary, .reason = "media_wait", .observed = 2000000, .phase = "capture"});
  const auto before = read(path);
  HDRSHOT_CHECK(before.contains("reason=wgc_denied phase=startup api=GraphicsCaptureAccess.GetResults"));
  HDRSHOT_CHECK(before.contains("observed=0") && before.contains("reason=video_submit") &&
                before.contains("reason=media_wait") && !before.contains("firstFaultSeq="));

  // Injected GetBuffer and ReleaseBuffer failures must remain distinguishable
  // even when the operating system returned the same HRESULT.
  log.observe({.kind = Kind::fault, .source = system, .reason = "wasapi", .phase = "capture",
               .api = "capture_get_buffer", .hresult = 0x88890004u, .origin = std::source_location::current(),
               .generation = 3, .flags = 1, .prev_position = 4294967296ULL, .position = 4294968256ULL,
               .prev_frames = 480, .frames = 480, .rate_hz = 48000, .capture_capacity_frames = 9600,
               .render_capacity_frames = 9600, .queued_packets = 2, .max_packets = 2048,
               .queued_frames = 960, .max_frames = 96000, .qpc_delta_ns = -10,
               .poll_target_ns = 10000000, .poll_interval_ns = 15000000});
  log.observe({.kind = Kind::cleanup, .source = system, .reason = "wasapi", .phase = "capture",
               .api = "capture_release_buffer", .hresult = 0x88890004u, .origin = std::source_location::current()});
  log.observe({.kind = Kind::fault, .source = system, .reason = "wasapi", .phase = "capture",
               .api = "capture_get_buffer", .hresult = 0x80070005u});
  const auto native = read(path).mid(before.size());
  HDRSHOT_CHECK(native.count("hresult=0x88890004") == 2 && native.count("hresult=0x80070005") == 1);
  HDRSHOT_CHECK(native.count("api=capture_get_buffer") == 2 && native.count("api=capture_release_buffer") == 1);
  HDRSHOT_CHECK(native.count("at=tests/qt_session_diagnostics_port_tests.cpp:") == 2);
  for (const auto* required : {"generation=3", "flags=1", "prevPosition=4294967296", "position=4294968256",
       "prevFrames=480", "frames=480", "rateHz=48000", "captureCapacityFrames=9600", "renderCapacityFrames=9600",
       "queuedPackets=2", "maxPackets=2048", "queuedFrames=960", "maxFrames=96000", "qpcDeltaNs=-10",
       "pollTargetNs=10000000", "pollIntervalNs=15000000"})
    HDRSHOT_CHECK(native.contains(required));
  const auto verify_mark = read(path).size();
  log.observe({.kind = Kind::cleanup, .reason = "recording_verify", .phase = "finish",
               .api = "MFCreateSourceReaderFromURL", .hresult = 0x80070020u,
               .origin = std::source_location::current()});
  log.observe({.kind = Kind::cleanup, .reason = "recording_verify", .phase = "finish",
               .api = "IMFSample.GetTotalLength", .hresult = 0x80004005u});
  log.observe({.kind = Kind::cleanup, .reason = "recording_verify", .phase = "finish"});
  const auto verify = read(path).mid(verify_mark);
  HDRSHOT_CHECK(verify.count("reason=recording_verify") == 3 && verify.count("hresult=") == 2);
  HDRSHOT_CHECK(verify.contains("hresult=0x80070020 reason=recording_verify phase=finish api=MFCreateSourceReaderFromURL"));
  HDRSHOT_CHECK(verify.contains("hresult=0x80004005 reason=recording_verify phase=finish api=IMFSample.GetTotalLength"));
  HDRSHOT_CHECK(verify.contains("at=tests/qt_session_diagnostics_port_tests.cpp:"));
  const auto mark = read(path).size();
  log.observe({.kind = Kind::fault, .source = system, .reason = "data_discontinuity", .flags = 1});
  log.observe({.kind = Kind::fault, .source = system, .reason = "first_packet_timeout",
               .observed = 500000001, .limit = 500000000});
  const auto at = RecordingClock::now();
  const RecordingStop user{request.attempt, RecordingStopReason::user, at, 1};
  log.stop(user);
  log.observe({.kind = Kind::backend_finish, .stop = user});
  RecordingStop revised{request.attempt, RecordingStopReason::display_changed, at - 1ms, 2};
  revised.confirmed_pause = RecordingPauseBoundary{1, at - 2ms, 500ms};
  log.observe({.kind = Kind::effective_cutoff, .cutoff = at - 2ms, .stop = revised, .duration = 500ms});
  log.observe({.kind = Kind::summary, .reason = "diagnostics_omitted", .count = 301});
  log.finish(RecordingReceipt{request.resolved, 500ms, "secret"});
  const auto trace = read(path).mid(mark);
  HDRSHOT_CHECK(trace.contains("reason=data_discontinuity") && trace.contains("reason=first_packet_timeout"));
  HDRSHOT_CHECK(!trace.contains("hresult=") && trace.contains("recording.backend_finish user"));
  HDRSHOT_CHECK(trace.contains("recording.effective_cutoff display_changed") && trace.contains("version=2"));
  HDRSHOT_CHECK(trace.contains("pauseNs=") && trace.count("durationNs=500000000") == 2);
  const auto effective = trace.mid(trace.indexOf("recording.effective_cutoff"));
  const auto cutoff = effective.split('\n').front().split(' ');
  QByteArray cutoff_ns, pause_ns;
  for (const auto& field : cutoff) {
    if (field.startsWith("cutoffNs=")) cutoff_ns = field.mid(9);
    if (field.startsWith("pauseNs=")) pause_ns = field.mid(8);
  }
  HDRSHOT_CHECK(!cutoff_ns.isEmpty() && cutoff_ns == pause_ns);
  HDRSHOT_CHECK(trace.contains("reason=diagnostics_omitted") && trace.contains("count=301"));
  HDRSHOT_CHECK(trace.count("recording.result saved") == 1 && trace.count("firstFaultSeq=5 ") == 7);
  HDRSHOT_CHECK(!read(path).contains("secret"));
}

void recording_switch_does_not_reconstruct_old_failures() {
  using namespace std::chrono_literals;
  using Kind = RecordingDiagnostic::Kind;
  QTemporaryDir dir;
  QtSessionDiagnosticsPort sink(dir.path().toStdString());
  HDRSHOT_CHECK(sink.start(build, "Windows").has_value());
  RecordingDiagnostics log;
  const auto toggle = [&](bool enabled) {
    sink.set_detailed_logging(enabled);
    log.attach(&sink);
  };
  toggle(true);
  const auto path = sink.exact_path();
  RecordingRequest request{};
  for (bool partial : {false, true}) {
    ++request.attempt.value;
    log.begin(request);
    toggle(false);
    const auto at = RecordingClock::now();
    const Error error{ErrorCode::capture_failed, "fixture", Retryability::after_recreate,
        {{"reason", "wasapi"}, {"api", "render_start"}, {"hresult", "2147942405"},
         {"observedTicks", std::to_string(at.time_since_epoch().count())}}};
    const RecordingInterruption cause{RecordingAudioSource::system, error};
    log.observe({.kind = Kind::fault, .reason = "packet_format"});
    toggle(true);
    const auto mark = read(path).size();
    log.probe(OperationId{15}, at, error);
    log.interrupted({cause, at, at});
    log.observe({.kind = Kind::fault, .reason = "packet_time", .at = at});
    if (partial) log.finish(RecordingReceipt{request.resolved, 500ms, "secret", cause});
    else log.finish(RecordingFailure{error, {}});
    const auto tail = read(path).mid(mark);
    HDRSHOT_CHECK(tail.contains(partial ? "recording.result partial" : "recording.result failed"));
    HDRSHOT_CHECK(tail.count('\n') == 1 && tail.contains("incomplete=1"));
    for (auto* forbidden : {"source=", "reason=", "code=", "hresult=", "api=", "firstFaultSeq=", " at="})
      HDRSHOT_CHECK(!tail.contains(forbidden));
  }
  HDRSHOT_CHECK(!read(path).contains("packet_format"));
  ++request.attempt.value;
  log.begin(request);
  const auto mark = read(path).size();
  const RecordingStop user{request.attempt, RecordingStopReason::user, RecordingClock::now(), 1};
  log.observe({.kind = Kind::backend_finish, .stop = user});
  log.observe({.kind = Kind::effective_cutoff, .stop = user, .duration = 300ms});
  HDRSHOT_CHECK(!read(path).mid(mark).contains("firstFaultSeq="));
  log.observe({.kind = Kind::cleanup, .reason = "recording_write", .phase = "finish"});
  log.finish(RecordingFailure{{ErrorCode::path_not_writable, "fixture", Retryability::after_user_action,
                               {{"operation", "publish"}, {"native_error", "5"}}}, "secret", 300ms});
  const auto saved = read(path).mid(mark);
  HDRSHOT_CHECK(saved.count("firstFaultSeq=4 ") == 2 && !saved.contains("incomplete="));
  HDRSHOT_CHECK(saved.contains("publish_failed_retained") && saved.contains("nativeCode=5"));
#ifdef _WIN32
  HDRSHOT_CHECK(saved.contains("nativeDomain=Win32 phase=publish api=MoveFileExW"));
#endif
}

void recording_source_observations_are_private_on_disk() {
  using Stage = RecordingSourceStage;
  using Api = RecordingSourceApi;
  using Error = RecordingSourceError;
  constexpr auto mic = RecordingAudioSource::microphone;
  QTemporaryDir dir;
  QtSessionDiagnosticsPort sink(dir.path().toStdString());
  HDRSHOT_CHECK(sink.start(build, "macOS").has_value());
  const auto path = sink.exact_path();
  RecordingDiagnostics log;
  log.attach(&sink);
  const auto disabled = RecordingClock::now();
  const RecordingSourceFact old{3, mic, 1, {}, 5, 1, disabled, Error::unavailable,
      {Stage::hardware_format, Api::audio_unit, -10868}};
  log.source({15}, disabled, old);
  HDRSHOT_CHECK(!read(path).contains("recording."));
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
  sink.set_detailed_logging(true);
  log.attach(&sink);
  log.source({15}, disabled, old);
  const auto started = RecordingClock::now();
  RecordingSourceFact fact{3, mic, 2, {}, 6, 1, started, Error::unavailable,
      {.stage = Stage::bind, .api = Api::audio_unit, .os_status = -10879,
       .device_match = false, .aggregate = true, .format_valid = true, .authorized = true}};
  RecordingRequest request{};
  request.attempt = SessionId{8};
  request.capability_query = OperationId{7};
  log.begin(request);
  log.source({16}, started, fact);
  fact.generation = 3;
  fact.attempt = request.attempt;
  fact.instance = 7;
  fact.at = RecordingClock::now();
  fact.error = Error::none;
  fact.detail = {Stage::active};
  log.source({17}, started, fact);
  ++fact.sequence;
  fact.detail = {.stage = Stage::first_packet, .format_valid = true};
  log.source({17}, started, fact);
  ++fact.sequence;
  fact.error = Error::permission_denied;
  fact.detail = {.stage = Stage::permission, .api = Api::av_capture, .authorized = false};
  log.source({17}, started, fact);
  ++fact.sequence;
  fact.error = Error::disconnected;
  fact.detail = {.stage = Stage::health, .api = Api::core_audio, .exception = true};
  log.source({17}, started, fact);
  log.observe({.kind = RecordingDiagnostic::Kind::fault, .source = mic,
      .reason = "audio_render", .native_code = -50, .source_generation = 3});
  log.finish(RecordingCancelled{});
  const auto trace = read(path);
  HDRSHOT_CHECK(!trace.contains("-10868") && !trace.contains("generation=") && !trace.contains("unknown"));
  for (auto* required : {"session=0 op=16 recording.source failure code=capture_failed",
                         "nativeCode=-10879 source=microphone reason=audio_source_unavailable",
                         "nativeDomain=OSStatus phase=bind api=AudioUnit", "scope=3 sourceOperation=16",
                         "sourceGeneration=2 sourceInstance=6 sourceSeq=1",
                         "deviceMatch=0 aggregate=1 formatValid=1 authorized=1", "sourceNs=0",
                         "session=8 op=7 recording.source active", "recording.source first_packet",
                         "phase=permission api=AVCaptureDevice", "authorized=0",
                         "phase=health api=CoreAudio", "exception=1", "reason=audio_source_disconnected",
                         "nativeCode=-50 source=microphone reason=audio_render nativeDomain=OSStatus api=AudioUnitRender",
                         "recording.result cancelled seq=7 firstFaultSeq=4"})
    HDRSHOT_CHECK(trace.contains(required));
  HDRSHOT_CHECK(trace.count("nativeCode=") == 2 && trace.count("firstFaultSeq=") == 4);
  sink.set_detailed_logging(false);
  log.attach(&sink);
  const auto mark = read(path).size();
  log.source({17}, started, fact);
  HDRSHOT_CHECK(read(path).size() == mark);
}

void recording_sink_rejects_forged_fields_and_reports_unwritable_logs() {
  QTemporaryDir dir;
  HDRSHOT_CHECK(dir.isValid());
  const auto target = dir.filePath("blocked");
  write(target, "keep");
  QtSessionDiagnosticsPort sink(target.toStdString());
  HDRSHOT_CHECK(!sink.start(build, "Windows"));
  sink.set_detailed_logging(true);
  RecordingDiagnostics log;
  log.attach(&sink);
  RecordingRequest request{};
  log.begin(request);
  const auto at = RecordingClock::now();
  const RecordingSourceFact preview{3, RecordingAudioSource::microphone, 1, {}, 1, 1, at,
      RecordingSourceError::unavailable, {RecordingSourceStage::bind}};
  log.source({4}, at, preview);
  HDRSHOT_CHECK(QFile::rename(target, dir.filePath("preserved")));
  HDRSHOT_CHECK(sink.start(build, "Windows").has_value());
  log.finish(RecordingCancelled{});
  const auto path = sink.exact_path();
  HDRSHOT_CHECK(read(path).contains("dropped=1"));
  log.source({5}, at, {3, RecordingAudioSource::microphone, 2, {}, 2, 1, at,
      RecordingSourceError::none, {RecordingSourceStage::active}});
  HDRSHOT_CHECK(read(path).count("dropped=1") == 2);
  DiagnosticEvent forged{};
  forged.subsystem = "recording";
  forged.stage = forged.command = forged.error_code = "PrivateDevice_01";
  forged.outcome = "failure";
  forged.safe_context = {{"api", "PrivateDevice_01"}, {"phase", "PrivateDevice_01"}, {"reason", "PrivateDevice_01"},
      {"source", "PrivateDevice_01"}, {"nativeDomain", "PrivateDevice_01"}, {"position", "18446744073709551616"},
      {"prevPosition", "-1"}, {"rateHz", "4294967296"}, {"flags", "2x"}, {"queuedPackets", "-1"},
      {"incomplete", "2"}, {"durationNs", "-3"}, {"qpcDeltaNs", "1.5"}, {"pollIntervalNs", "-1"},
      {"scope", "PrivateDevice_01"}, {"sourceOperation", "-2"}, {"sourceGeneration", "-1"},
      {"sourceInstance", "18446744073709551616"}, {"sourceSeq", "2x"}, {"sourceNs", "-2"},
      {"deviceMatch", "2"}, {"formatValid", "-1"}, {"exception", "PrivateDevice_01"},
      {"aggregate", "01"}, {"authorized", "true"}, {"uid", "PrivateDevice_01"},
      {"hresult", "0x80070005"}, {"nativeCode", "2\nPrivateDevice_01"}};
  const auto mark = read(path).size();
  HDRSHOT_CHECK(sink.record(forged).has_value());
  sink.set_detailed_logging(false);
  HDRSHOT_CHECK(sink.record(forged).has_value());
  const auto trace = read(path).mid(mark);
  HDRSHOT_CHECK(trace.count('\n') == 3);
  for (auto* forbidden : {"PrivateDevice", "position=", "prevPosition=", "rateHz=", "flags=", "queuedPackets=",
                          "scope=", "sourceOperation=", "sourceGeneration=", "sourceInstance=", "sourceSeq=",
                          "sourceNs=", "deviceMatch=", "formatValid=", "exception=", "aggregate=", "authorized=",
                          "incomplete=", "durationNs=", "qpcDeltaNs=", "pollIntervalNs=", "hresult=", "nativeCode="})
    HDRSHOT_CHECK(!trace.contains(forbidden));
}

#ifdef _WIN32
void recording_flush_failure_is_reported_without_aborting() {
  QTemporaryDir dir;
  HDRSHOT_CHECK(dir.isValid());
  QtSessionDiagnosticsPort sink(dir.path().toStdString());
  HDRSHOT_CHECK(sink.start(build, "Windows").has_value());
  sink.set_detailed_logging(true);
  const auto path = sink.exact_path();
  const auto before = read(path);
  RecordingDiagnostics log;
  log.attach(&sink);
  RecordingRequest request{};
  // A shared byte-range lock permits readback and denies the logger's
  // writes on its own handle, including writes past the current EOF.
  const auto name = QDir::toNativeSeparators(QString::fromStdString(path)).toStdWString();
  const auto handle = CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  HDRSHOT_CHECK(handle != INVALID_HANDLE_VALUE);
  const std::unique_ptr<void, decltype(&CloseHandle)> close(handle, &CloseHandle);
  OVERLAPPED range{};
  HDRSHOT_CHECK(LockFileEx(handle, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, 0, &range));
  const auto failed = sink.record(completion());
  log.begin(request);
  const auto blocked = read(path);
  HDRSHOT_CHECK(UnlockFileEx(handle, 0, MAXDWORD, 0, &range));
  HDRSHOT_CHECK(!failed && blocked == before);
  const auto& reason = failed.error().safe_context.at("reason");
  HDRSHOT_CHECK(reason == "flush_failed" || reason == "write_failed");
  std::cout << "Locked log returned " << reason << '\n';
  log.finish(RecordingCancelled{});
  const auto after = read(path);
  HDRSHOT_CHECK(after.contains("recording.result cancelled") && after.contains("dropped=1"));
}
#endif

void recording_video_reasons_survive_both_log_modes() {
  for (const bool detailed : {false, true}) {
    QTemporaryDir dir;
    QtSessionDiagnosticsPort log(dir.path().toStdString());
    HDRSHOT_CHECK(log.start(build, "Windows").has_value());
    log.set_detailed_logging(detailed);
    for (const auto* reason : {"capture_arrival", "capture_closed", "capture_frame", "capture_start",
        "capture_target_closed", "capture_texture", "chroma_444", "current_format", "display_size",
        "encode_frame", "encoder_drain", "intel_hevc_unavailable", "invalid_frame", "video_finalize",
        "video_no_samples", "video_open", "video_write"}) {
      const auto before = read(log.exact_path()).size();
      record_diagnostic_failure(&log, "recording", {ErrorCode::capture_failed, "fixture",
          Retryability::never, {{"reason", reason}, {"detail", "secret_device"}}});
      const auto line = read(log.exact_path()).mid(before);
      HDRSHOT_CHECK(line.contains(QByteArray(" reason=") + reason));
      HDRSHOT_CHECK(!line.contains("secret_device"));
    }
  }
}

void native_codes_are_strict_and_mode_independent() {
  for (const bool detailed : {false, true}) {
    QTemporaryDir dir;
    QtSessionDiagnosticsPort log(dir.path().toStdString());
    HDRSHOT_CHECK(log.start(build, "Windows").has_value());
    log.set_detailed_logging(detailed);
    const auto emit_record = [&](const std::string& key, const std::string& value) {
      const auto before = read(log.exact_path()).size();
      Error error{ErrorCode::capture_failed, "fixture", Retryability::never,
          {{"reason", "injected_failure"}, {"path", "/private/secret"}}};
      error.safe_context[key] = value;
      record_diagnostic_stage(&log, SessionId{17}, OperationId{2}, "capture", "ready", "failure", {}, &error);
      return read(log.exact_path()).mid(before);
    };
    for (const auto& [value, expected] : std::vector<std::pair<std::string, std::string>>{
        {"0", "0x00000000"}, {"1", "0x00000001"}, {"2147483648", "0x80000000"},
        {"2147942405", "0x80070005"}, {"4294967295", "0xFFFFFFFF"}}) {
      const auto line = emit_record("hresult", value);
      HDRSHOT_CHECK(line.contains(QByteArray::fromStdString("hresult=" + expected)));
      HDRSHOT_CHECK(line.contains(" at=") == detailed);
      HDRSHOT_CHECK(!line.contains("secret"));
      HDRSHOT_CHECK(line.count('\n') == 1);
    }
    for (const auto* value : {"", "-1", "4294967296", " 1", "1 ", "+1", "1.0", "1e3",
        "0x80070005", "1x", "1\ninjected", "999999999999999999999999999999999"})
      HDRSHOT_CHECK(!emit_record("hresult", value).contains("hresult="));
    for (const auto* value : {"-3801", "0", "9223372036854775807", "-9223372036854775808"})
      HDRSHOT_CHECK(emit_record("nativeCode", value).contains(QByteArray("nativeCode=") + value));
    for (const auto* value : {"", "9223372036854775808", "-9223372036854775809", "+1", "-1.0",
        "nan", " 1", "1 ", "1e3", "1\nsecret"})
      HDRSHOT_CHECK(!emit_record("nativeCode", value).contains("nativeCode="));
    const auto no_native = emit_record("reason", "frame_timeout");
    HDRSHOT_CHECK(!no_native.contains("hresult="));
    HDRSHOT_CHECK(!no_native.contains("nativeCode="));
    HDRSHOT_CHECK(no_native.contains("reason=frame_timeout"));
  }
}
}  // namespace
int main() {
  return hdrshot::test::run({
      {"recording event order, switch and privacy", recording_events_are_private_and_ordered_on_disk},
      {"source observations and privacy on disk", recording_source_observations_are_private_on_disk},
      {"WASAPI codes and final cutoff on disk", recording_windows_native_and_cutoff_fields_on_disk},
      {"late recording errors across logging intervals", recording_switch_does_not_reconstruct_old_failures},
      {"recording sink failure and forged fields", recording_sink_rejects_forged_fields_and_reports_unwritable_logs},
#ifdef _WIN32
      {"locked recording file write and flush", recording_flush_failure_is_reported_without_aborting},
#endif
      {"recording video failure reasons in both modes", recording_video_reasons_survive_both_log_modes},
      {"native integer fields and both modes", native_codes_are_strict_and_mode_independent},
      {"capture compatibility actual detailed sink", capture_compatibility_fields_survive_actual_sink},
      {"detailed hot switch, source origin and privacy", detailed_mode_hot_switch_preserves_file_and_privacy},
      {"hot switch during background writes", hot_switch_is_safe_while_worker_records},
      {"session rotation and safe targets", starts_rotate_only_owned_logs},
      {"creation failure preserves old logs", failed_start_preserves_previous},
      {"compact results and errors only", compact_results_and_errors_only},
      {"200 operations log size", two_hundred_results_under_twenty_kb},
      {"concurrent records are complete lines", concurrent_results_do_not_interleave}});
}

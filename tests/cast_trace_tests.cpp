#include "platform/qt/cast_trace_fields.hpp"
#include "platform/qt/cast_trace_session.hpp"
#include "platform/qt/cast_transport.hpp"
#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "test_support.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThreadPool>
#include <atomic>
#include <limits>
#include <thread>
#include <vector>

namespace hdrshot {
struct CastTraceTestAccess {
  static void install_file(QtSessionDiagnosticsPort& target, std::unique_ptr<QFile> file) {
    target.file_ = std::move(file);  // Before start(), never switch a live log.
  }
  static inline std::atomic<std::uint64_t> clock{};
  static std::uint64_t steady() noexcept { return clock.load(); }
  static std::uint64_t wall() noexcept { return 100'250'000 + steady(); }
  static auto create(const std::shared_ptr<DiagnosticsPort>& log, bool tx = true) {
    clock = 0;
    return std::shared_ptr<CastTraceSession>(
        new CastTraceSession(log, log->detail_revision(), tx, wall, steady));
  }
};

namespace {
using M = CastMetric;
using Access = CastTraceTestAccess;

void drain() { HDRSHOT_CHECK(QThreadPool::globalInstance()->waitForDone(5000)); }

struct Log {
  QTemporaryDir folder;
  std::shared_ptr<QtSessionDiagnosticsPort> port;
  Log() : port(std::make_shared<QtSessionDiagnosticsPort>(folder.path().toStdString())) {
    HDRSHOT_CHECK(folder.isValid() && port->start("test", "synthetic").has_value());
  }
  QByteArray read() {
    drain();
    QFile file(QString::fromStdString(port->exact_path()));
    HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
  }
};

void native_seconds() {
  Log log;
  auto trace = Access::create(log.port);
  trace->add(M::capture, 999);
  trace->batch({{M::plan_fps, 30, CastOp::last}, {M::queue_depth, 3, CastOp::last}});
  HDRSHOT_CHECK(!trace->active() && !log.read().contains("cast."));
  log.port->set_detailed_logging(true);
  trace->batch({{M::encoded}, {M::encoded_bytes, 700}, {M::encoded_pts_us, 0, CastOp::last}});
  trace->peak(M::queue_wait_max_us, 33);
  trace->peak(M::queue_wait_max_us, 27);
  trace->add(M::count);
  Access::clock = 750'000;
  trace->batch({{M::encoded, 2}, {M::encoded_bytes, 1250}, {M::encoded_pts_us, 33000, CastOp::last}});
  Access::clock = 2'900'000;
  trace->tick();
  trace->close();
  trace->close();
  trace->add(M::capture, 999);
  const auto bytes = log.read();
  HDRSHOT_CHECK(!trace->active() && bytes.count("cast.tx second") == 3 && bytes.count("cast.tx tail") == 1);
  int found = 0;
  for (const auto& line : bytes.split('\n')) {
    if (!line.contains("cast.tx ")) continue;
    ++found;
    HDRSHOT_CHECK(line.contains(" capture=0 ") && line.contains(" queue_peak=3 ") &&
                  line.contains(" plan_fps=30") && line.contains(" log_lost=0"));
    if (line.contains(" sec=100 "))
      HDRSHOT_CHECK(line.contains(" span_ms=750 ") && line.contains(" encoded=1 encoded_bytes=700 ") &&
                    line.contains(" encoded_pts_us=0 ") && line.contains(" queue_wait_max_us=33 "));
    else if (line.contains(" sec=101 "))
      HDRSHOT_CHECK(line.contains(" span_ms=1000 ") && line.contains(" encoded=2 encoded_bytes=1250 ") &&
                    line.contains(" encoded_pts_us=33000 "));
    else if (line.contains(" sec=102 "))
      HDRSHOT_CHECK(line.contains(" span_ms=1000 ") && line.contains(" encoded=0 encoded_bytes=0 "));
    else HDRSHOT_CHECK(line.contains(" sec=103 ") && line.contains(" span_ms=150 "));
  }
  HDRSHOT_CHECK(found == 4);
}

void mac_rejection_fields() {
  // Distinct counts expose an exchanged field name as well as a missing one.
  struct Field { M metric; const char* name; };
#define REASON(suffix) {M::mac_reject_##suffix, "mac_reject_" #suffix}
  constexpr Field fields[]{
      REASON(pts_nonnumeric), REASON(boundary), REASON(scope), REASON(lower_invalid),
      REASON(now_invalid), REASON(obtained_invalid), REASON(obtained_after_now),
      REASON(source_invalid), REASON(source_before_lower), REASON(source_after_obtained),
      REASON(displayed_invalid), REASON(displayed_before_lower), REASON(displayed_after_obtained),
      REASON(startup_accepted), REASON(startup_pending), REASON(snapshot_pending),
      REASON(snapshot_expired), REASON(pending_pts), REASON(display_floor), REASON(no_bound)};
#undef REASON
  Log log;
  auto tx = Access::create(log.port);
  auto rx = Access::create(log.port, false);
  const auto record = [](const auto& trace, M cause, std::uint64_t count) {
    trace->batch({{M::capture_reject, count}, {cause, count}});
  };
  record(tx, M::mac_reject_boundary, 999);  // Disabled.
  log.port->set_detailed_logging(true);
  record(tx, M::mac_reject_boundary, 888);  // Unpublished epoch.
  log.port->set_detailed_logging(false);
  log.port->set_detailed_logging(true);
  for (std::size_t i = 0; i < std::size(fields); ++i) record(tx, fields[i].metric, i + 1);
  tx->add(M::received, 333);
  record(rx, M::mac_reject_scope, 444);
  rx->add(M::received, 2);
  Access::clock = 750'000;
  record(tx, M::mac_reject_pending_pts, 3);
  Access::clock += 10'000;
  tx->seal();
  record(tx, M::mac_reject_pending_pts, 555);
  tx->close();
  rx->close();
  const auto bytes = log.read();
  HDRSHOT_CHECK(bytes.count("cast.tx second") == 1 && bytes.count("cast.tx tail") == 1 &&
                bytes.count("cast.rx second") == 1 && bytes.count("cast.rx tail") == 1);
  for (const auto& line : bytes.split('\n')) {
    if (line.contains("cast.rx ")) {
      HDRSHOT_CHECK(!line.contains("mac_reject_") && !line.contains(" capture_reject="));
      if (line.contains("cast.rx second")) HDRSHOT_CHECK(line.contains(" received=2 "));
    }
    if (!line.contains("cast.tx ")) continue;
    HDRSHOT_CHECK(!line.contains(" received=") && line.contains(" epoch=3 "));
    const bool tail = line.contains("cast.tx tail");
    HDRSHOT_CHECK(line.contains(tail ? " sec=101 span_ms=10 " : " sec=100 span_ms=750 "));
    const auto tokens = line.trimmed().split(' ');
    HDRSHOT_CHECK(line.count(" mac_reject_") == (tail ? 1 : qsizetype(std::size(fields))));
    std::size_t sum = 0;
    for (std::size_t i = 0; i < std::size(fields); ++i) {
      if (tail && fields[i].metric != M::mac_reject_pending_pts) continue;
      const auto count = tail ? 3u : i + 1;
      HDRSHOT_CHECK(tokens.count(QByteArray(fields[i].name) + '=' + QByteArray::number(qulonglong(count))) == 1);
      sum += count;
    }
    HDRSHOT_CHECK(tokens.count("capture_reject=" + QByteArray::number(qulonglong(sum))) == 1);
  }
}

void timing_fields() {
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  struct Interval { std::uint64_t lo, hi; M source, display; };
#define BIN(lo, hi, suffix) {lo, hi, M::source_ahead_##suffix, M::mac_display_ahead_##suffix}
  constexpr Interval intervals[]{
      BIN(0, 0, invalid), BIN(1, 1'000, le1ms), BIN(1'001, 5'000, le5ms),
      BIN(5'001, 17'000, le17ms), BIN(17'001, 34'000, le34ms),
      BIN(34'001, 100'000, le100ms), BIN(100'001, maximum, gt100ms)};
#undef BIN
  for (const auto& interval : intervals) {
    for (auto us : {interval.lo, interval.hi}) {
      HDRSHOT_CHECK(cast_source_ahead_bucket(us) == interval.source);
      HDRSHOT_CHECK(cast_display_ahead_bucket(us) == interval.display);
    }
  }

  // Check the enum-to-text contract independently of the writer's ordered table.
#define KEY(id) HDRSHOT_CHECK(QByteArray(cast_fields::native[static_cast<std::size_t>(M::id)]) == #id)
  KEY(source_ahead_le1ms); KEY(source_ahead_le5ms); KEY(source_ahead_le17ms);
  KEY(source_ahead_le34ms); KEY(source_ahead_le100ms); KEY(source_ahead_gt100ms);
  KEY(source_ahead_max_us); KEY(source_ahead_invalid); KEY(mac_display_ahead_le1ms);
  KEY(mac_display_ahead_le5ms); KEY(mac_display_ahead_le17ms); KEY(mac_display_ahead_le34ms);
  KEY(mac_display_ahead_le100ms); KEY(mac_display_ahead_gt100ms); KEY(mac_display_ahead_max_us);
  KEY(mac_both_ahead); KEY(mac_shot_reject); KEY(mac_shot_ahead); KEY(mac_replace_pending);
  KEY(mac_replace_defer); KEY(mac_replace_newer); KEY(mac_stale_retry); KEY(mac_stale_pending);
  KEY(mac_stale_source); KEY(mac_stale_start); KEY(mac_stale_timeline); KEY(mac_stale_plan);
  KEY(mac_stale_context); KEY(mac_stale_order); KEY(mac_stale_display); KEY(mac_stale_snapshot);
  KEY(mac_stale_approval); KEY(mac_stale_refresh); KEY(mac_stale_pace); KEY(mac_stale_pixel);
  KEY(mac_stale_pts_floor); KEY(mac_stale_gate); KEY(mac_stale_defer_plan);
  KEY(mac_stale_defer_input); KEY(mac_stale_defer_bound); KEY(mac_hold_plan); KEY(mac_hold_proof);
  KEY(mac_hold_pace); KEY(mac_hold_admission); KEY(mac_hold_reconfigure); KEY(mac_pre_cutoff);
  KEY(mac_approval_fallback); KEY(mac_floor_early_max_us); KEY(mac_retime_max_us);
  KEY(mac_display_ahead_invalid); KEY(win_shot_capture); KEY(win_shot_queue); KEY(win_shot_picked);
  KEY(win_shot_reject); KEY(win_shot_convert); KEY(win_shot_ahead); KEY(win_queue_full);
  KEY(win_coalesced); KEY(win_reject_closed); KEY(win_reject_expired); KEY(win_reject_enqueue);
  KEY(win_reject_clear); KEY(win_reject_suspended); KEY(win_reject_superseded);
  KEY(win_reject_bad_time); KEY(win_reject_ahead); KEY(win_reject_floor); KEY(win_reject_order);
  KEY(win_reject_stamp); KEY(win_reject_geometry); KEY(win_reject_texture); KEY(win_reject_profile);
  KEY(win_reject_newer); KEY(win_reject_gate); KEY(win_reject_history); KEY(win_reject_conversion);
  KEY(win_reject_unconsumed); KEY(win_reject_cancel); KEY(win_reject_clock); KEY(win_floor_changes);
  KEY(win_floor_early_max_us); KEY(win_pick_evidence); KEY(win_pick_scope); KEY(win_pick_start);
  KEY(win_pick_timeline); KEY(win_pick_resolution); KEY(win_pick_slot); KEY(win_slot_early_max_us);
  KEY(win_pick_pts_floor); KEY(win_retime_max_us); KEY(win_tick_trunc); KEY(win_pre_plan);
  KEY(win_pre_gate); KEY(win_pre_tag); KEY(win_convert_error); KEY(win_post_shot);
  KEY(win_apply_block); KEY(win_post_plan); KEY(win_post_gate); KEY(win_cadence_pts);
  KEY(win_cadence_wall); KEY(win_cadence_both); KEY(win_pts_early_max_us); KEY(win_wall_early_max_us);
  KEY(win_stage_race); KEY(win_stage_error); KEY(win_protection); KEY(win_repeat_try);
  KEY(win_repeat_block); KEY(win_retry_try); KEY(win_retry_submit);
  KEY(source_ahead_queue); KEY(source_ahead_submit);
#undef KEY

  Log log;
  auto tx = Access::create(log.port);
  auto rx = Access::create(log.port, false);
  tx->batch({{M::source_ahead_le1ms, 999}, {M::source_ahead_queue, 999}});
  HDRSHOT_CHECK(!log.read().contains("source_ahead_"));
  log.port->set_detailed_logging(true);
  tx->batch({{M::win_reject_gate, 888}, {M::source_ahead_submit, 888}});
  log.port->set_detailed_logging(false);
  log.port->set_detailed_logging(true);
  Access::clock = 749'999;
  rx->add(M::received);
  // Keep the old rejection keys readable independently of what caused a drop.
  for (std::uint64_t us : {1'001u, 777u})
    tx->batch({{M::capture_reject}, {M::mac_reject_source_after_obtained},
               {cast_source_ahead_bucket(us)}, {M::source_ahead_max_us, us, CastOp::peak},
               {M::mac_both_ahead}, {cast_display_ahead_bucket(5'001)}});
  Access::clock = 750'000;
  tx->batch({{M::capture_reject}, {M::win_reject_ahead}, {M::win_shot_reject}, {M::win_shot_ahead},
             {cast_source_ahead_bucket(101'000)}, {M::source_ahead_max_us, 101'000, CastOp::peak}});
  rx->batch({{M::decoded}, {M::mac_both_ahead}, {M::win_reject_ahead}, {M::source_ahead_max_us},
             {M::source_ahead_queue}, {M::source_ahead_submit}});
  // Two admitted observations at the field peaks. A replacement leaves just
  // one original to reach the encoder in the next second, followed by a repeat.
  Access::clock = 2'749'999;
  for (std::uint64_t us : {5'521u, 4'824u})
    tx->batch({{cast_source_ahead_bucket(us)}, {M::source_ahead_max_us, us, CastOp::peak},
               {M::capture_queue}, {M::source_ahead_queue}});
  tx->batch({{M::mac_both_ahead}, {cast_display_ahead_bucket(5'521)}, {M::replaced}});
  Access::clock = 2'750'000;
  tx->batch({{M::submitted}, {M::source_ahead_submit}});
  tx->batch({{M::submitted}, {M::refresh}});
  Access::clock = 3'750'000;
  // A saturated sender second must survive file I/O, including the last key.
  for (std::size_t i = 0; i < cast_fields::rx_begin; ++i)
    tx->peak(static_cast<M>(i), maximum);
  Access::clock = 4'750'000;
  tx->seal();
  tx->add(M::win_reject_gate, 777);
  tx->close();
  rx->close();
  const auto bytes = log.read();
  HDRSHOT_CHECK(bytes.count("cast.tx second") == 5 && bytes.count("cast.rx second") == 5);
  HDRSHOT_CHECK(!bytes.contains("source_ahead_queue=999") && !bytes.contains("source_ahead_submit=888"));
  int checked = 0;
  for (const auto& line : bytes.split('\n')) {
    if (line.contains("cast.rx "))
      HDRSHOT_CHECK(!line.contains(" win_") && !line.contains(" mac_") && !line.contains(" source_ahead_"));
    if (!line.contains("cast.tx second")) continue;
    HDRSHOT_CHECK(line.contains(" log_lost=0") && !line.contains("win_reject_gate=888") &&
                  !line.contains("win_reject_gate=777") && line.size() < 8192);
    const auto keys = line.trimmed().split(' ');
    if (line.contains(" sec=100 ")) {
      HDRSHOT_CHECK(keys.contains("capture_reject=2") && keys.contains("mac_both_ahead=2") &&
                    keys.contains("source_ahead_le1ms=1") && keys.contains("source_ahead_le5ms=1") &&
                    keys.contains("mac_display_ahead_le17ms=2") && keys.contains("source_ahead_max_us=1001"));
    } else if (line.contains(" sec=101 ")) {
      HDRSHOT_CHECK(!line.contains("mac_both_ahead=") && keys.contains("capture_reject=1") &&
                    keys.contains("win_reject_ahead=1") && keys.contains("win_shot_ahead=1") &&
                    keys.contains("source_ahead_gt100ms=1") && keys.contains("source_ahead_max_us=101000"));
    } else if (line.contains(" sec=102 ")) {
      HDRSHOT_CHECK(keys.contains("capture_queue=2") && keys.contains("source_ahead_queue=2") &&
                    keys.contains("source_ahead_le5ms=1") && keys.contains("source_ahead_le17ms=1") &&
                    keys.contains("source_ahead_max_us=5521") && keys.contains("mac_both_ahead=1") &&
                    keys.contains("replaced=1") && !line.contains(" source_ahead_submit=") &&
                    !line.contains(" capture_reject="));
    } else if (line.contains(" sec=103 ")) {
      HDRSHOT_CHECK(keys.contains("source_ahead_submit=1") && keys.contains("submitted=2") &&
                    keys.contains("refresh=1") && line.count(" source_ahead_") == 1);
    } else {
      HDRSHOT_CHECK(line.contains(" sec=104 "));
      for (std::size_t i = 0; i < cast_fields::rx_begin; ++i)
        HDRSHOT_CHECK(keys.count(QByteArray(cast_fields::native[i]) + "=18446744073709551615") == 1);
      ++checked;
    }
  }
  HDRSHOT_CHECK(checked == 1 && !bytes.contains("win_reject_gate=777"));
}

void long_stall_and_switch() {
  Log log;
  log.port->set_detailed_logging(true);
  auto trace = Access::create(log.port, false);
  trace->add(M::received, 777);
  log.port->set_detailed_logging(false);
  trace->add(M::received, 888);
  log.port->set_detailed_logging(true);
  trace->last(M::generation, 9);
  Access::clock = 13'000'000;
  trace->tick();
  trace->add(M::await_key, 2);
  trace->add(M::received, 123);
  trace->close();
  const auto data = log.read();
  HDRSHOT_CHECK(!data.contains("received=777") && !data.contains("received=888"));
  HDRSHOT_CHECK(data.count("cast.rx ") == 8 && data.contains("epoch=3 sec=106 span_ms=1000 missing=6 "));
  HDRSHOT_CHECK(data.contains(" generation=9 await_key=2 received=123 ") && !data.contains("cast.tx "));
}

void across_threads() {
  Log log;
  log.port->set_detailed_logging(true);
  auto trace = Access::create(log.port);
  std::vector<std::thread> native;
  for (int i = 0; i < 6; ++i) native.emplace_back([trace] {
    for (int j = 0; j < 5000; ++j)
      trace->batch({{M::encoded}, {M::encoded_bytes, 123}});
  });
  for (auto& t : native) t.join();
  trace->close();
  HDRSHOT_CHECK(log.read().contains(" encoded=30000 encoded_bytes=3690000 "));
}

QJsonObject answer(QJsonObject request, int sec) {
  QJsonObject sample{{"sec", sec}, {"span_ms", 1000}, {"missing", 0}};
  for (auto key : cast_fields::wire) sample[key] = 0;
  sample["sent"] = 29;
  sample["acked"] = 27;
  request["sample"] = sample;
  return request;
}

void worker_protocol() {
  Log log;
  auto trace = Access::create(log.port);
  const QString id = "LOCAL_NEVER_PERSIST";
  trace->ready(1);
  HDRSHOT_CHECK(trace->request(id, true).isEmpty());
  log.port->set_detailed_logging(true);
  for (const auto& bad : {QJsonValue{}, QJsonValue(2), QJsonValue(true), QJsonValue("1")}) {
    trace->ready(bad);
    HDRSHOT_CHECK(trace->request(id, true).isEmpty());
  }
  trace->ready(1);
  HDRSHOT_CHECK(trace->request(id, false).isEmpty());
  const auto first = trace->request(id, true);
  HDRSHOT_CHECK(first["serial"] == 1 && first["epoch"] == 1);
  Access::clock = 1'000'000;
  trace->receive("wrong", answer(first, 100));
  HDRSHOT_CHECK(trace->request(id, true).isEmpty());
  log.port->set_detailed_logging(false);
  trace->receive(id, answer(first, 100));
  const auto stop = trace->request(id, true);
  HDRSHOT_CHECK(stop["epoch"] == 0 && stop["serial"] == 2);
  log.port->set_detailed_logging(true);
  trace->receive(id, answer(stop, 101));
  const auto next = trace->request(id, true);
  HDRSHOT_CHECK(next["epoch"] == 3 && next["serial"] == 3);
  trace->receive(id, answer(first, 101));
  auto bad = answer(next, 102);
  auto fields = bad["sample"].toObject();
  fields["wire_bytes"] = "INVITATION_PRIVATE";
  bad["sample"] = fields;
  trace->receive(id, bad);
  Access::clock += 500'000;
  const auto ok = trace->request(id, true);
  HDRSHOT_CHECK(ok["serial"] == 4);
  const auto reply = answer(ok, 103);
  HDRSHOT_CHECK(QJsonDocument(reply).toJson(QJsonDocument::Compact).size() < 4096);
  trace->receive(id, reply);
  trace->receive(id, reply);
  Access::clock += 500'000;
  const auto late = trace->request(id, true);
  Access::clock += 2'100'000;
  trace->close();
  trace->receive(id, answer(late, 104));
  const auto bytes = log.read();
  HDRSHOT_CHECK(bytes.count("cast.wire second") == 1 && bytes.contains("epoch=3 sec=103 "));
  HDRSHOT_CHECK(bytes.contains(" sent=29 ") && bytes.contains(" acked=27 "));
  HDRSHOT_CHECK(bytes.contains(" wire_gap=0 wire_invalid=1 wire_sec=103 ") && bytes.contains(" wire_state=4 "));
  HDRSHOT_CHECK(!bytes.contains("INVITATION_PRIVATE") && !bytes.contains("LOCAL_NEVER_PERSIST"));
}

void wire_gaps() {
  Log log;
  log.port->set_detailed_logging(true);
  auto trace = Access::create(log.port);
  const QString id = "test";
  trace->ready(1);
  auto empty = trace->request(id, true);
  empty["sample"] = QJsonObject{};
  trace->receive(id, empty);
  Access::clock = 1'000'000;
  trace->tick();
  HDRSHOT_CHECK(log.read().contains(" wire_state=2 wire_gap=0 wire_invalid=0 wire_sec=0 "));
  trace->receive(id, answer(trace->request(id, true), 100));
  Access::clock += 500'000;
  auto malformed = answer(trace->request(id, true), 101);
  malformed["sample"] = 5;
  trace->receive(id, malformed);
  Access::clock += 1'500'000;
  trace->receive(id, answer(trace->request(id, true), 102));
  trace->tick();
  const auto log1 = log.read();
  HDRSHOT_CHECK(log1.contains(" wire_state=3 wire_gap=1 wire_invalid=1 wire_sec=102 "));
  HDRSHOT_CHECK(log1.contains(" sec=102 span_ms=1000 missing=1 "));
  Access::clock += 500'000;
  auto old = trace->request(id, true);
  log.port->set_detailed_logging(false);
  log.port->set_detailed_logging(true);
  trace->add(M::capture);
  Access::clock += 2'200'000;
  trace->tick();
  HDRSHOT_CHECK(trace->request(id, true).isEmpty());
  HDRSHOT_CHECK(log.read().contains(" wire_state=4 wire_gap=0 wire_invalid=0 wire_sec=0 wire_lag_ms=2200 "));
  trace->receive(id, answer(old, 103));
  HDRSHOT_CHECK(trace->request(id, true)["epoch"] == 3);
  trace->close();
  HDRSHOT_CHECK(log.read().count("cast.wire second") == 2);
}

void original_stop_gate() {
  Log log;
  log.port->set_detailed_logging(true);
  auto source = std::make_shared<CastQueue>();
  CastTransport channel;
  channel.set_diagnostics(log.port, source);
  const auto trace = source->trace();
  HDRSHOT_CHECK(trace && trace->active());
  CastTransport other;
  other.set_diagnostics(log.port, source);
  HDRSHOT_CHECK(!other.trace() && source->trace() == trace);
  trace->add(M::encoded, 2);
  std::thread gate([source] { source->close(); });
  gate.join();
  HDRSHOT_CHECK(!trace->active());
  trace->add(M::encoded, 10000);
  channel.stop();
  channel.stop();
  auto native = Access::create(log.port);
  native->ready(1);
  HDRSHOT_CHECK(!native->request("local", true).isEmpty());
  Access::clock = 400'000;
  native->seal();
  Access::clock = 5'000'000;
  native->tick();
  native->close();
  const auto bytes = log.read();
  HDRSHOT_CHECK(bytes.count("cast.tx tail") == 2 && bytes.contains(" encoded=2 "));
  HDRSHOT_CHECK(!bytes.contains(" encoded=10002 ") && bytes.contains(" sec=100 span_ms=400 "));
  HDRSHOT_CHECK(!bytes.contains(" sec=101 ") && bytes.contains(" wire_lag_ms=400 ") &&
                !bytes.contains(" wire_state=4 "));
}

void private_fields() {
  Log log;
  DiagnosticEvent e;
  e.subsystem = "cast";
  e.detail_only = true;
  e.session_id = {3};
  e.operation_id = {1};
  e.outcome = "failure";
  e.stage = "wire";
  e.command = e.destination_name = e.error_code = "PRIVATE_TAG";
  e.safe_context = {{"sent", "30"}, {"wire_bytes", "24 PRIVATE_TAG"}, {"acked", "-1"},
                    {"blocked", "18446744073709551616"}, {"ip", "PRIVATE_TAG"},
                    {"reason", "3.5"}, {"net", "123"}, {"received", "18"}};
  HDRSHOT_CHECK(log.port->record(e).has_value());
  log.port->set_detailed_logging(true);
  HDRSHOT_CHECK(log.port->record(e).has_value());
  e.outcome = "second";
  e.stage = "PRIVATE_TAG";
  HDRSHOT_CHECK(log.port->record(e).has_value());
  e.stage = "wire";
  HDRSHOT_CHECK(log.port->record(e).has_value());
  log.port->set_detailed_logging(false);
  log.port->set_detailed_logging(true);
  HDRSHOT_CHECK(log.port->record(e).has_value());
  const auto text = log.read();
  HDRSHOT_CHECK(text.count("cast.") == 1 && text.contains("cast.wire second attempt=3 epoch=1 sent=30\n"));
  HDRSHOT_CHECK(!text.contains("PRIVATE_TAG"));
}

struct SlowFile final : QFile {
  std::atomic<bool> block{}, timeout{}, fail_next{};
  QSemaphore started, resume;
  qint64 writeData(const char* data, qint64 size) override {
    if (fail_next.exchange(false)) return -1;
    if (block.exchange(false)) {
      started.release();
      if (!resume.tryAcquire(1, 3000)) timeout.store(true);
    }
    return QFile::writeData(data, size);
  }
};

void real_file_contention() {
  QTemporaryDir dir;
  auto port = std::make_shared<QtSessionDiagnosticsPort>(dir.path().toStdString());
  auto file = std::make_unique<SlowFile>();
  auto* gate = file.get();
  Access::install_file(*port, std::move(file));
  HDRSHOT_CHECK(port->start("test", "synthetic").has_value());
  const auto path = port->exact_path();
  port->set_detailed_logging(true);
  auto trace = Access::create(port);
  trace->add(M::capture);
  Access::clock = 2'000'000;
  gate->block.store(true);
  trace->tick();
  HDRSHOT_CHECK(gate->started.tryAcquire(1, 2000));
  DiagnosticEvent event{};
  event.subsystem = "recording";
  event.stage = "stop";
  event.outcome = "user";
  event.detail_only = true;
  const auto queued = port->record(event);
  port->set_detailed_logging(false);
  const bool off = !port->detailed_logging() && !trace->active() && port->exact_path() == path;
  port->set_detailed_logging(true);
  trace->add(M::capture, 3);
  trace->close();
  gate->resume.release();
  drain();
  HDRSHOT_CHECK(off && !gate->timeout.load() && queued && queued.value().queued);
  QFile input(QString::fromStdString(path));
  HDRSHOT_CHECK(input.open(QIODevice::ReadOnly));
  const auto data = input.readAll();
  const auto before = data.indexOf("cast.tx second");
  const auto stopping = data.indexOf("recording.stop user");
  const auto disabled = data.indexOf("logging mode=simple");
  const auto after = data.indexOf("cast.tx tail");
  HDRSHOT_CHECK(before >= 0 && stopping > before && disabled > stopping && after > disabled);
  HDRSHOT_CHECK(data.count("cast.tx second") == 1 && data.contains("epoch=3 sec=102 ") &&
                data.contains(" capture=3 "));
}

void deferred_write_failure() {
  QTemporaryDir dir;
  auto port = std::make_shared<QtSessionDiagnosticsPort>(dir.path().toStdString());
  auto file = std::make_unique<SlowFile>();
  auto* gate = file.get();
  Access::install_file(*port, std::move(file));
  HDRSHOT_CHECK(port->start("test", "synthetic").has_value());
  port->set_detailed_logging(true);
  auto trace = Access::create(port);
  gate->block.store(true);
  trace->close();
  HDRSHOT_CHECK(gate->started.tryAcquire(1, 2000));
  DiagnosticEvent event{};
  event.subsystem = "recording";
  event.stage = "stop";
  event.outcome = "user";
  event.detail_only = true;
  const auto result = port->record(event);
  port->set_detailed_logging(false);
  gate->fail_next.store(true);
  gate->resume.release();
  drain();
  HDRSHOT_CHECK(result && result.value().queued && !gate->timeout.load() && !gate->fail_next.load());
  event.detail_only = false;
  event.outcome = "failure";
  HDRSHOT_CHECK(port->record(event).has_value() && port->record(event).has_value());
  QFile input(QString::fromStdString(port->exact_path()));
  HDRSHOT_CHECK(input.open(QIODevice::ReadOnly));
  const auto data = input.readAll();
  HDRSHOT_CHECK(!data.contains("recording.stop user") && data.count(" logging lost=2") == 1 &&
                data.count(" recording failure") == 2);
}

struct SlowPort final : DiagnosticsPort {
  std::shared_ptr<DetailRevision> epoch{std::make_shared<DetailRevision>(1)};
  QSemaphore entered, release;
  std::atomic<bool> first{true};
  std::vector<DiagnosticEvent> events;
  std::shared_ptr<const DetailRevision> detail_revision() const noexcept override { return epoch; }
  Result<DiagnosticReceipt, Error> record(const DiagnosticEvent& event) override {
    if (first.exchange(false)) {
      entered.release();
      release.tryAcquire(1, 3000);
      return Result<DiagnosticReceipt, Error>::failure(
          {ErrorCode::path_not_writable, "synthetic", Retryability::never, {}});
    }
    events.push_back(event);
    return Result<DiagnosticReceipt, Error>::success({});
  }
};

void bounded_slow_writer() {
  auto port = std::make_shared<SlowPort>();
  auto trace = Access::create(port);
  Access::clock = 1'000'000;
  trace->tick();
  HDRSHOT_CHECK(port->entered.tryAcquire(1, 2000));
  // While the first write is still blocked, the pump can keep taking AUs.
  auto source = std::make_shared<CastQueue>();
  CastTransport channel;
  channel.set_diagnostics(port, source);
  HDRSHOT_CHECK(channel.trace() == source->trace() && source->trace()->active());
  for (int tick = 0; tick < 30; ++tick) {
    trace->add(M::capture);
    Access::clock += 1'000'000;
    trace->tick();
  }
  channel.stop();
  const bool stopped = !source->trace()->active() && !port->first.load();
  port->release.release();
  drain();
  HDRSHOT_CHECK(stopped && !port->events.empty() && port->events.size() <= 16);
  HDRSHOT_CHECK(port->events.front().safe_context.at("log_lost") == "1");
  trace->close();
  drain();
  HDRSHOT_CHECK(port->events.back().outcome == "tail" &&
                port->events.back().safe_context.at("log_lost") != "0");
}

void stale_batch() {
  auto port = std::make_shared<SlowPort>();
  auto trace = Access::create(port);
  Access::clock = 2'000'000;
  trace->tick();
  HDRSHOT_CHECK(port->entered.tryAcquire(1, 2000));
  port->epoch->store(2);
  port->epoch->store(3);
  trace->add(M::capture);
  trace->close();
  port->release.release();
  drain();
  HDRSHOT_CHECK(port->events.size() == 1 && port->events[0].operation_id.value == 3);
  HDRSHOT_CHECK(port->events[0].safe_context.at("capture") == "1" &&
                port->events[0].safe_context.at("log_lost") == "0");
}
}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  using namespace hdrshot;
  return test::run({
    {"real detailed log, boundaries, empty seconds, sticky settings, one tail", native_seconds},
    {"Mac rejection causes stay with their total in sender seconds and tail", mac_rejection_fields},
    {"source and display bins, sender fields and maximum whole-file row", timing_fields},
    {"bounded missed intervals and off-on fence", long_stall_and_switch},
    {"concurrent source callbacks and coherent frame bytes", across_threads},
    {"local capability, congestion, independent replies, stale and malformed samples", worker_protocol},
    {"empty probes, lost replies across epochs and missing seconds", wire_gaps},
    {"the media cutoff precedes delayed GUI shutdown", original_stop_gate},
    {"numeric allowlist and disk epoch guard", private_fields},
    {"a blocked QFile cannot strand the GUI or cross mode boundaries", real_file_contention},
    {"lost deferred records are visible after switching to simple", deferred_write_failure},
    {"no GUI wait or unbounded backlog on failed slow writes", bounded_slow_writer},
    {"pending writes cannot cross a logging revision", stale_batch},
  });
}

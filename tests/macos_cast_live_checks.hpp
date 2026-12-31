#pragma once

// Small, deterministic negative controls. No network, codec, workers or UI.
namespace hdrshot {
namespace {

bool invitation_check() {
  Trial t;
  const QString ip = "192.168.1.2";
  const auto raw = QString("SeriousShot  %1  SSC2-%1-4321-4322-3840x2160-10-420-pq-1-%2-%3-%4")
      .arg(ip, QString(32, 'a'), QString(64, 'b'), QString(64, 'c'));
  if (!t.invitation(raw, ip) || t.invitation(raw, "192.168.1.3") ||
      t.invitation(QString(raw).replace("SSC2", "SSC1"), ip) ||
      t.invitation(QString(raw).replace("3840x2160", "1920x1080"), ip) ||
      t.invitation(QString(raw).replace("10-420-pq", "8-420-709"), ip) ||
      t.invitation(QString(raw).replace("10-420-pq", "8-420-p3"), ip) ||
      t.invitation(QString(raw).replace("pq-1-", "pq-0-"), ip)) return false;
  t.timeout = true;
  return !t.invitation(QString(raw).replace("-4322-", "-0-"), ip) &&
         !t.invitation(QString(raw).replace("-4321-", "-0-"), ip);
}

bool option_check() {
  for (const QString& args : QStringList{"--color p3", "--tcp-timeout", "--dynamic --slow",
      "--listener A", "--dynamic --size 1536x864", "--dynamic --listener both --seconds 15",
      "--dynamic --listener B --pause", "--dynamic --hold-receipts x", "--dynamic --dynamic",
      "--dynamic --seconds 48 --trace-output /tmp/unused.json", "--trace-recovery recovery_trace.py"})
    if (Trial{}.parse(("trial check --av-height 1080 " + args).split(' '))) return false;
  return Trial{}.parse({"trial", "check", "--dynamic", "--size", "1536x864", "--fps", "30"});
}

bool handoff_check(bool toolbar) {
  const Trial t;
  CastQueue warm, actual, different;
  const auto init = [](CastQueue& q, int width = 3840) {
    return q.configure_video(width, 2160, CastPreference::smooth, CastFrameRate::fps_60);
  };
  if (!init(warm) || !init(actual) || !init(different, 1920)) return false;
  const auto idr = QByteArray::fromHex("00000001400180000000014201800000000144018000000001260180");
  const auto delta = QByteArray::fromHex("00000001020180");
  const auto span = [](const QByteArray& bytes) {
    return std::span(reinterpret_cast<const std::uint8_t*>(bytes.constData()), std::size_t(bytes.size()));
  };
  const auto initial = warm.video_plan();
  if (!Access::handoff(warm, actual, t.media, t.mode(), toolbar).isEmpty() ||
      !warm.video(initial, 0, true, span(idr), 0) ||
      !Access::handoff(warm, different, t.media, t.mode(), toolbar).isEmpty()) return false;
  auto wrong = t.mode();
  wrong.format.range = RecordingRange::sdr;
  if (!Access::handoff(warm, actual, t.media, wrong, toolbar).isEmpty()) return false;
  auto options = Access::handoff(warm, actual, t.media, t.mode(), toolbar);
  if (options.isEmpty() || !warm.closed() || actual.video_plan() != initial || !actual.take().isEmpty() ||
      !Access::handoff(warm, different, t.media, t.mode(), toolbar).isEmpty()) return false;
  auto plan = options["plan"].toObject();
  plan["revision"] = plan["generation"] = 2;
  if (!Access::change(actual, plan) || actual.video(initial, 0, true, span(idr), 0) ||
      actual.video(actual.video_plan(), 0, false, span(delta), 2) || !actual.take_local().isEmpty() ||
      !actual.video(actual.video_plan(), 1, true, span(idr), 2) ||
      actual.video(actual.video_plan(), 1, true, span(idr), 2)) return false;
  SourceRecord first;
  if (!first.parse(actual.take_local()) || first.evidence != 2 || first.wire != record({'I', 1, 2, 0, idr}))
    return false;
  actual.close();
  return !actual.video(actual.video_plan(), 2, true, span(idr), 2);
}

bool proof_check(bool earlier) {
  AdmissionProof p;
  const CastVideoPlan plan{3, 4000000, 4000000, 60, false, true, 2, false, false, 3};
  if (!p.request(plan, late_join_us, false) || p.request(plan, late_join_us, false)) return false;
  constexpr qint64 at = late_join_us + 16666;
  const SourceRecord key{record({'I', at, 2, 0, "I"}), 3, at, 2};
  const QJsonObject applied{{"op", "video_applied"}, {"revision", 3}, {"generation", 2},
      {"status", "applied"}, {"first_pts_us", at}, {"target_bps", 4000000}, {"peak_bps", 4000000}, {"fps", 60}};
  for (const auto& [field, value] : QJsonObject{{"revision", 2}, {"generation", 1}, {"status", "dropped"},
      {"fps", 30}, {"peak_bps", 0}, {"target_bps", 3999999}, {"first_pts_us", late_join_us}}.asKeyValueRange()) {
    auto stale = applied;
    stale[field.toString()] = value;
    p.confirm(stale, plan);
    if (p.minimum >= 0) return false;
  }
  if (!earlier && p.allows(key)) return false;
  p.confirm(applied, plan);
  if (p.allows({"I", 3, at - 1, 2}) || p.allows({"I", 3, at, 1}) || p.allows({"V", 3, at, 2}) ||
      p.allows({"I", 2, at, 2}) || p.allows({"A", at, at, 2})) return false;
  const auto start = earlier ? at : at + 500000;
  return p.allows({"I", 3, start, 2}) && !p.allows({"V", 2, start + 1, 2}) &&
         !p.allows({"A", start - 1, start + 1, 2}) && p.allows({"A", start, start + 1, 2});
}

bool local_header_check() {
  SourceRecord data;
  const auto audio = record({'A', 3800000, 2, 1, "abcd"});
  QByteArray local(9, 'a');
  qToBigEndian<qint64>(3790000, local.data() + 1);
  const auto joined = local + audio;
  if (!data.parse(joined) || data.evidence != 3790000 || data.wire != audio ||
      data.parse(audio) || data.parse(local + joined) || data.parse(record({'I', 1, 2, 0, "I"})) ||
      data.parse(record({'i', 1, 2, 0, "I"}))) return false;
  qToBigEndian<qint64>(3800001, local.data() + 1);
  return !data.parse(local + audio);
}

// Use a scratch candidate rooted in the isolated build slot. No attempt to
// create a host, dial, or start a subprocess. Require stdin/stdout pipes as
// the actual seal wrapper does, including for the two-viewer role.
bool runtime_check(const QStringList& argv) {
  if ((argv.size() != 8 && argv.size() != 12) || argv[2] != "--package" || argv[4] != "--quiet-first" ||
      argv[6] != "--hold-receipts") return false;
  const QString package = argv[3], quiet = argv[5], hold = argv[7];
  const QStringList normal{"trial", "join", "--peer", "192.168.1.2", "--package", package,
                           "--av-height", "1080"};
  const QStringList dual = normal + QStringList{"--dynamic", "--listener", "both"};
  const QStringList silent{"--tcp-timeout", "--quiet-first", quiet};
  const QStringList delay{"--hold-receipts", hold};
  const QStringList long_run = dual + QStringList{"--seconds", "48"};
  QDir path;
  QStringList args;
  auto checked = [&](const QStringList& trial) {
    Trial t;
    return t.parse(trial) && Access::runtime_for(t, path, args) &&
           path.absolutePath() == QDir(package).absoluteFilePath("Contents/Resources/cast");
  };
  if (!checked(normal) || !checked(normal + silent) || !checked(dual + silent) || !checked(long_run + delay) ||
      checked(dual + delay) || checked(long_run + silent) || checked(dual + silent + QStringList{"--slow"}) ||
      checked(long_run + delay + silent) || checked(dual + QStringList{"--tcp-timeout", "--quiet-first", hold}) ||
      checked(long_run + QStringList{"--hold-receipts", quiet}) ||
      checked(dual + QStringList{"--tcp-timeout", "--quiet-first", "relative.py"})) return false;
  if (argv.size() == 12) {
    if (argv[8] != "--trace-recovery" || argv[10] != "--trace-output") return false;
    const auto trace = argv.mid(8);
    auto host = normal;
    host[1] = "host";
    const auto dynamic_host = host + QStringList{"--dynamic", "--seconds", "48"};
    if (!checked(dynamic_host) || args.size() != 5 || !args.last().contains("run_path('worker.py'") ||
        !checked(dynamic_host + trace) || args.size() != 7 || args[5] != argv[9] || args[6] != argv[11] ||
        !args[4].contains("runpy.run_path(sys.argv.pop(1),run_name='__main__')") ||
        checked(host + trace) || checked(host + QStringList{"--dynamic"} + trace) ||
        checked(long_run + trace) || checked(dynamic_host + delay + trace) ||
        checked(dynamic_host + trace + silent) || checked(dynamic_host + trace.mid(2)) ||
        checked(dynamic_host + trace.mid(0, 2)) || checked(dynamic_host + trace + trace) ||
        checked(dynamic_host + trace.mid(0, 3) + QStringList{"relative.json"}) ||
        checked(dynamic_host + trace.mid(0, 3) + QStringList{package + "/trace.json"}) ||
        checked(dynamic_host + trace.mid(0, 3) + QStringList{argv[11] + ".txt"}) ||
        QFileInfo::exists(argv[11])) return false;
  }
  Trial toolbar;
  if (!toolbar.parse({"trial", "audience", "192.168.1.2", "--package", package}) ||
      !Access::runtime_for(toolbar, path, args) || path.absolutePath() !=
          QDir(package).absoluteFilePath("Contents/Resources/cast")) return false;
  CastTransport t;
  if (!Access::select_toolbar(t, toolbar, {}) || t.process_running()) return false;
  toolbar.package = "relative.app";
  if (Access::runtime_for(toolbar, path, args)) return false;
  toolbar.package = package + "/nonexistent.app";
  return !Access::runtime_for(toolbar, path, args);
}

bool meter_check() {
  ToneMeter meter(48);
  const QByteArray sample(480 * 4, 0);
  for (auto pts : {12'500'000, 13'000'000, 47'990'000}) meter.measure(pts, sample);
  const auto rows = meter.report();
  for (int i = 0; i < 48; ++i) {
    const auto row = rows.at(i).toObject();
    const int expect = i == 12 || i == 13 || i == 47 ? 480 : 0;
    if (row["s"].toInt(-1) != i || row["frames"].toInt(-1) != expect) return false;
  }
  if (meter.outside || rows.size() != 48 || can_unmute('V', 10'000'000) ||
      can_unmute('I', 10'016'666) || can_unmute('A', 9'990'000) || !can_unmute('A', 10'000'000))
    return false;
  meter.measure(48'000'000, sample);
  return meter.outside;
}

int check_controls(const QStringList& argv) {
  std::vector<bool> tests{invitation_check(), option_check(), handoff_check(false), handoff_check(true),
                          proof_check(false), proof_check(true), local_header_check(), meter_check()};
  if (argv.size() > 2) tests.push_back(runtime_check(argv));
  const auto ok = std::ranges::count(tests, true);
  std::printf("{\"valid\":%d,\"count\":%d}\n", int(ok), int(tests.size()));
  return ok == int(tests.size()) ? 0 : 1;
}
}  // namespace
}  // namespace hdrshot

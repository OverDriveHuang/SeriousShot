#include "platform/qt/qt_capture_recording_exclusion.hpp"
#include "platform/qt/qt_recording_lifecycle.hpp"
#include "macos_cast_audience.hpp"
#include "recording_overlay_test_support.hpp"
#include "ui/qt/ui_language_runtime.hpp"

#include <QApplication>
#include <QEventLoop>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QScreen>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QToolButton>

#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>

namespace hdrshot {
struct CastTransportTestAccess {
  // Exercise the real process guard and asynchronous stop without a socket.
  static bool start_reader(CastTransport& transport) {
    transport.used_ = transport.running_ = true;
    auto* worker = transport.process_.data();
    worker->start(QCoreApplication::applicationFilePath(), {"--read-stop"});
    return worker->waitForStarted(3000);
  }
  static bool approve(CastTransport& transport) {
    transport.dynamic_ = true;
    transport.expected_media_ = {{"width", 320}, {"height", 180}, {"color", "709"},
                                 {"bits", 8}, {"chroma", 420}, {"audio", true}};
    return transport.viewer_event({{"op", "waiting"}}) &&
        transport.viewer_event({{"op", "approved"}, {"generation", 1}, {"revision", 0},
            {"suspended", false}, {"enabled", false}, {"pts", 0}, {"media", transport.expected_media_}});
  }
};
}  // namespace hdrshot

namespace {
using namespace hdrshot;
using namespace hdrshot::recording_test;
using namespace std::chrono_literals;

struct Fixture {
  RecordingBackend backend;
  SaveSuccessFeedback feedback;
  RecordingOverlay overlay{backend, feedback, {}};
  QtRecordingLifecycle app{overlay};
  QTemporaryDir directory;
  SettingsSnapshot settings;
  std::vector<RecordingScreen> screens;
  QToolButton *mic{}, *share{}, *record{};

  Fixture() {
    HDRSHOT_CHECK(directory.isValid());
    settings.default_save_folder = directory.path().toStdString();
    settings.recording_frame_rate = RecordingFrameRate::fps_120;
    settings.recording_chroma = RecordingChromaPreference::prefer_444;
    settings.cast_preference = CastPreference::quality;
    settings.cast_frame_rate = CastFrameRate::fps_60;
    backend.offered = {{true, true}, true, false};
    auto* screen = QApplication::primaryScreen();
    const auto bounds = screen->geometry();
    screens.push_back({screen, {{1}, {double(bounds.x()), double(bounds.y()),
        double(bounds.width()), double(bounds.height())}, 1., {bounds.width(), bounds.height()},
        DisplayDynamicRange::hdr}, 1});
  }
  void select() {
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    overlay.open(screens, settings);
    auto* surface = top_level("recordingSelectionSurface");
    auto* toolbar = top_level("editorToolbar");
    HDRSHOT_CHECK(surface && toolbar && overlay.selecting());
    drag(surface, {46, 71}, {322, 233});
    mic = toolbar->findChild<QToolButton*>("recordingMicrophoneAudio");
    share = toolbar->findChild<QToolButton*>("castStart");
    record = toolbar->findChild<QToolButton*>("recordingStartStopButton");
    HDRSHOT_CHECK(mic && share && record && mic->isEnabled());
  }
};

bool wait_for(const std::function<bool()>& done) {
  QEventLoop wait;
  QTimer poll;
  QObject::connect(&poll, &QTimer::timeout, &wait, [&] { if (done()) wait.quit(); });
  QTimer::singleShot(3000, &wait, &QEventLoop::quit);
  poll.start(5);
  if (!done()) wait.exec();
  return done();
}

void preview_interrupt() {
  Fixture f;
  f.backend.defer_sources = f.backend.defer_release = true;
  f.select();
  f.mic->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 1);
  const auto old = f.backend.sources.front().command;
  f.overlay.set_settings_active(true);
  const auto at = RecordingClock::now();
  std::thread(f.app.interruption_handler(), at).join();
  HDRSHOT_CHECK(old.scope_gate->interrupted() && old.scope_gate->cutoff() == at);
  HDRSHOT_CHECK(f.overlay.selecting() && f.backend.retired.empty());
  f.backend.publish(0, RecordingSourcePhase::active, 1.f);
  QApplication::processEvents();
  HDRSHOT_CHECK(!f.overlay.selecting() && f.backend.retired == std::vector{old.scope});
  QtCaptureRecordingExclusion exclusion{[](auto) { return false; },
      [&](auto pressed) { return f.overlay.busy(pressed); }};
  HDRSHOT_CHECK(exclusion.blocks_capture() && f.app.blocks_restart());
  f.overlay.open(f.screens, f.settings);
  HDRSHOT_CHECK(!f.overlay.selecting());
  f.backend.releases.front()();
  HDRSHOT_CHECK(!exclusion.blocks_capture() && !f.app.blocks_restart());
}

void interrupted_start() {
  Fixture f;
  f.backend.defer_queries = true;
  f.select();
  HDRSHOT_CHECK(f.backend.cast_pending.size() == 1 && f.backend.pending.size() == 1);
  const auto& [movie, file_reply] = f.backend.pending.front();
  const auto& [share, cast_reply] = f.backend.cast_pending.front();
  HDRSHOT_CHECK(movie.target == RecordingTarget::movie && !movie.cast_settings &&
                movie.format.frame_rate == RecordingFrameRate::fps_120);
  HDRSHOT_CHECK(share.id != movie.id && share.target == RecordingTarget::cast && share.cast_settings &&
                share.cast_settings->preference == CastPreference::quality &&
                share.format.frame_rate == RecordingFrameRate::fps_60 &&
                share.format.chroma_preference == RecordingChromaPreference::fixed_420);
  RecordingBackend::answer(share, cast_reply, RecordingChroma::yuv420);
  HDRSHOT_CHECK(f.share->isEnabled() && !f.record->isEnabled());
  f.mic->click();
  const auto at = RecordingClock::now();
  f.backend.on_start = [&] { std::thread(f.app.interruption_handler(), at).join(); };
  f.share->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->cast);
  const auto& request = *f.backend.request;
  const auto sink = std::dynamic_pointer_cast<CastQueue>(request.cast);
  HDRSHOT_CHECK(sink && sink->closed() && request.scope_gate->interrupted());
  HDRSHOT_CHECK(request.capability_query == share.id && request.resolved.cast_settings == share.cast_settings);
  RecordingBackend::answer(movie, file_reply, RecordingChroma::yuv444);
  QApplication::processEvents();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == at &&
                f.backend.stopped->reason == RecordingStopReason::interrupted);
  f.backend.update(request.attempt, RecordingCancelled{});
  HDRSHOT_CHECK(f.app.blocks_restart());
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(!f.overlay.busy() && !f.app.blocks_restart());
}

void stale_observer() {
  std::function<void(RecordingClock::time_point)> notify;
  {
    Fixture f;
    notify = f.app.interruption_handler();
    notify(RecordingClock::now());  // No selection. Must not close a future one.
    f.select();
    f.mic->click();
    HDRSHOT_CHECK(f.backend.sources.size() == 1);
    const auto old = f.backend.sources.front().command;
    const auto at = RecordingClock::now();
    std::thread(notify, at).join();
    f.overlay.interrupt(old.scope, at, RecordingStopReason::interrupted);
    HDRSHOT_CHECK(!f.overlay.busy());
    // select processes the original queued interrupt after opening a new scope.
    f.select();
    f.mic->click();
    f.backend.publish(0, RecordingSourcePhase::active, 1.f);
    HDRSHOT_CHECK(f.backend.sources.size() == 2);
    const auto current = f.backend.sources.back().command;
    HDRSHOT_CHECK(current.scope != old.scope && current.scope_gate->open() && f.overlay.selecting());
    notify(RecordingClock::now());  // Leave a GUI delivery queued across destruction.
    HDRSHOT_CHECK(current.scope_gate->interrupted());
  }
  Fixture fresh;
  std::thread(notify, RecordingClock::now()).join();
  fresh.select();
  fresh.mic->click();
  HDRSHOT_CHECK(fresh.backend.sources.size() == 1 && fresh.backend.sources.front().command.scope_gate->open());
}

void changed_display() {
  Fixture f;
  f.select();
  f.mic->click();
  HDRSHOT_CHECK(f.backend.sources.size() == 1);
  const auto source = f.backend.sources.front().command;
  auto changed = f.screens;
  changed.front().display.desktop_frame_points.x += 20;
  f.overlay.update_displays(changed, RecordingClock::now());
  HDRSHOT_CHECK(source.scope_gate->open() && f.overlay.selecting());
  changed.front().display.capture_size_px.width -= 2;
  const auto at = RecordingClock::now();
  f.overlay.update_displays(changed, at);
  HDRSHOT_CHECK(source.scope_gate->interrupted() && source.scope_gate->cutoff() == at);
  HDRSHOT_CHECK(!f.overlay.busy() && f.backend.retired == std::vector{source.scope});
}

void rejected_quit_and_restart() {
  Fixture f;
  QTabWidget tabs;
  CastJoin join(tabs, {});
  int requests{}, cancels{};
  join.request = [&](QString, QString) { ++requests; };
  join.cancel = [&] { ++cancels; };
  HDRSHOT_CHECK(!f.app.confirm_exit(false, [] { return false; }));
  join.request("synthetic", "A");
  // A synchronous update must not acknowledge shutdown after work began
  // inside a modal confirmation. A declined request leaves both roles usable.
  HDRSHOT_CHECK(!f.app.confirm_exit(true, [&] { f.select(); return true; }));
  join.request("synthetic", "B");
  HDRSHOT_CHECK(requests == 2 && cancels == 0 && f.overlay.selecting());
  f.record->click();
  HDRSHOT_CHECK(f.backend.request && !f.backend.request->cast);
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.app.confirm_exit(false, [] { return true; }));
  const auto confirmed = RecordingClock::now();
  int completed{};
  f.app.quit(&join, confirmed, [&] { ++completed; });
  HDRSHOT_CHECK(!join.request && cancels == 1 && !completed && f.backend.stopped);
  HDRSHOT_CHECK(f.backend.stopped->reason == RecordingStopReason::quit && f.backend.stopped->at == confirmed);
  f.backend.update(attempt, RecordingCancelled{});
  HDRSHOT_CHECK(!completed);
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(completed == 1);
}

struct HeldPlayer final : CastPlayer {
  static inline std::function<void()> release;
  static inline int destroyed{};
  ~HeldPlayer() override { ++destroyed; }
  void video(qint64, bool, QByteArray) override {}
  void audio(qint64, QByteArray) override {}
  void mute(bool) override {}
  void mapping(bool) override {}
  bool set_playback_state(const CastPlaybackState&) override { return true; }
  void retire(std::function<void()> done) override { release = std::move(done); }
};

void pending_quit() {
  Fixture f;
  QTabWidget tabs;
  CastJoin join(tabs, {});
  int requests{}, cancels{}, completed{};
  std::function<void(const QJsonObject&)> late;
  bind_cast_join(join, [](QWidget*, CastMedia, CastPlaybackEvents) -> std::unique_ptr<CastPlayer> {
    return {};
  }, [&](CastTransport& channel, QString, QString) {
    ++requests;
    late = channel.event_received;
    late({{"op", "waiting"}});
    late({{"op", "deferred"}});
  });
  join.parse_invitation = [](const QString& text) { return CastJoin::Invitation{text, "192.0.2.1"}; };
  auto* input = join.findChild<QLineEdit*>("castInvitation");
  auto* name = join.findChild<QLineEdit*>("castName");
  auto* submit = join.findChild<QPushButton*>("castSubmit");
  HDRSHOT_CHECK(input && name && submit);
  name->setText("A");
  input->setText("synthetic");
  submit->click();
  HDRSHOT_CHECK(requests == 1 && late && join.stage() == CastJoin::Stage::deferred);
  join.cancel = [&, cancel = std::move(join.cancel)] {
    ++cancels;
    cancel();
    join.settings_hidden();
    submit->click();  // Reentrant submission while the first request is being cancelled.
  };
  f.app.quit(&join, RecordingClock::now(), [&] { ++completed; });
  late({{"op", "end"}, {"reason", "denied"}});
  submit->click();
  HDRSHOT_CHECK(join.stage() == CastJoin::Stage::cancelled && !join.request && !join.cancel);
  HDRSHOT_CHECK(completed == 1 && requests == 1 && cancels == 1);
}

void simultaneous_quit() {
  Fixture f;
  const int before = HeldPlayer::destroyed;
  f.backend.defer_release = true;
  f.select();
  f.mic->click();
  QTabWidget tabs;
  CastJoin join(tabs, {});
  bool started{};
  bind_cast_join(join, [](QWidget*, CastMedia, CastPlaybackEvents) -> std::unique_ptr<CastPlayer> {
    return std::make_unique<HeldPlayer>();
  }, [&](CastTransport& channel, QString, QString) {
    started = CastTransportTestAccess::start_reader(channel) && CastTransportTestAccess::approve(channel);
  });
  join.display(CastJoin::Stage::connecting);
  join.request("synthetic", "A");
  HDRSHOT_CHECK(started && join.stage() == CastJoin::Stage::approved && cast_busy());
  const auto confirmed = RecordingClock::now();
  int completed{}, nested{}, cancels{};
  bool sealed_before_cancel{};
  join.cancel = [&, cancel = std::move(join.cancel)] {
    ++cancels;
    sealed_before_cancel = !join.request && !join.cancel && f.backend.retired.empty();
    f.app.quit(&join, confirmed, [&] { ++nested; });
    cancel();
  };
  HDRSHOT_CHECK(f.app.confirm_exit(false, [] { return true; }));
  f.app.quit(&join, confirmed, [&] { ++completed; });
  HDRSHOT_CHECK(cancels == 1 && sealed_before_cancel && !completed && !nested);
  HDRSHOT_CHECK(cast_busy() && cast_playback_retiring() && HeldPlayer::release && f.backend.releases.size() == 1);
  f.backend.releases.front()();
  HDRSHOT_CHECK(!completed && !nested && f.app.blocks_restart());
  HDRSHOT_CHECK(wait_for([] { return !cast_busy(); }));
  // Allow multiple 25 ms polling cycles after the worker exits. The player
  // alone must still hold the application open.
  QEventLoop settling;
  QTimer::singleShot(100, &settling, &QEventLoop::quit);
  settling.exec();
  const bool held = !completed && HeldPlayer::destroyed == before && cast_playback_retiring();
  std::thread(std::exchange(HeldPlayer::release, {})).join();
  HDRSHOT_CHECK(wait_for([&] { return completed == 1 && !cast_playback_retiring(); }));
  f.app.quit(&join, confirmed, [&] { ++nested; });
  HDRSHOT_CHECK(held && HeldPlayer::destroyed == before + 1 && !cast_busy());
  HDRSHOT_CHECK(completed == 1 && cancels == 1 && !nested && !join.request);
}

void retiring_blocks_restart() {
  Fixture f;
  QTabWidget tabs;
  CastJoin join(tabs, {});
  bool approved{};
  bind_cast_join(join, [](QWidget*, CastMedia, CastPlaybackEvents) -> std::unique_ptr<CastPlayer> {
    return std::make_unique<HeldPlayer>();
  }, [&](CastTransport& channel, QString, QString) { approved = CastTransportTestAccess::approve(channel); });
  join.display(CastJoin::Stage::connecting);
  join.request("synthetic", "A");
  HDRSHOT_CHECK(approved && join.stage() == CastJoin::Stage::approved);
  const int before = HeldPlayer::destroyed;
  join.cancel();
  HDRSHOT_CHECK(HeldPlayer::release && cast_playback_retiring() && !cast_busy() && !f.overlay.busy());
  const bool held = f.app.blocks_restart() && !f.app.confirm_exit(true, [] { return true; });
  std::thread(std::exchange(HeldPlayer::release, {})).join();
  HDRSHOT_CHECK(wait_for([] { return !cast_playback_retiring(); }));
  HDRSHOT_CHECK(held && HeldPlayer::destroyed == before + 1 && !f.app.blocks_restart());
  HDRSHOT_CHECK(f.app.confirm_exit(true, [] { return true; }));
}

void idle_quit() {
  Fixture f;
  int completed{};
  HDRSHOT_CHECK(f.app.confirm_exit(true, [] { return true; }));
  f.app.quit(nullptr, RecordingClock::now(), [&] {
    ++completed;
    f.app.quit(nullptr, RecordingClock::now(), [&] { ++completed; });
  });
  HDRSHOT_CHECK(completed == 1 && f.app.blocks_restart());
}

void audience_reopens_for_removal() {
  CastHostTestAccess audience;
  ResolvedRecording mode{};
  mode.target = RecordingTarget::cast;
  mode.selection.local_pixels = {0, 0, 320, 180};
  mode.cast_settings = RecordingCastSettings{CastPreference::smooth, CastFrameRate::fps_60};
  mode.format = cast_format(RecordingRange::sdr, *mode.cast_settings);
  audience.peer = QStringLiteral("192.0.2.1");
  int blocks{};
  QString failure;
  audience.end = [&](QString reason) { failure = reason; };
  audience.resume = [&] { ++blocks; };
  HDRSHOT_CHECK(audience.prepare_offline(mode));
  audience.offline_event({{"op", "ready"}, {"invite", "synthetic"}});
  audience.age.start();
  HDRSHOT_CHECK(audience.windows.bar && audience.windows.popup &&
                audience.windows.popup->role == CastWindowRole::invite);
  for (const auto* id : {"A", "B"})
    audience.offline_event({{"op", "request"}, {"id", id}, {"ip", audience.peer}, {"name", "synthetic"}});
  audience.advance();
  HDRSHOT_CHECK(audience.step == CastHostTestAccess::Step::allow_first);
  audience.offline_event({{"op", "joined"}, {"id", "A"}});
  audience.advance();
  audience.next_block();
  HDRSHOT_CHECK(blocks == 1 && audience.step == CastHostTestAccess::Step::allow_second);
  audience.offline_event({{"op", "joined"}, {"id", "B"}});
  audience.advance();
  HDRSHOT_CHECK(blocks == 2 && audience.windows.popup);
  const auto previous = *audience.windows.popup;
  HDRSHOT_CHECK(wait_for([&] { return !audience.windows.popup; }));
  audience.next_block();
  HDRSHOT_CHECK(audience.step == CastHostTestAccess::Step::remove_first && audience.windows.popup);
  HDRSHOT_CHECK(audience.windows.popup->generation > previous.generation);
  audience.windows.unregister_cast_window(previous);
  HDRSHOT_CHECK(audience.windows.popup && audience.windows.popup->role == CastWindowRole::list);
  audience.offline_event({{"op", "left"}, {"id", "A"}});
  audience.advance();
  audience.next_block();
  HDRSHOT_CHECK(failure.isEmpty() && blocks == 3 && audience.host.source->closed());
  HDRSHOT_CHECK(!audience.windows.bar && !audience.windows.popup && !cast_busy());
}
}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--read-stop") {
    while (std::getchar() != EOF) {}
    return 0;
  }
  qputenv("QT_QPA_PLATFORM", "offscreen");
  QApplication app(argc, argv);
  app.setQuitOnLastWindowClosed(false);
  QtUiLanguageRuntime language;
  if (!language.initialize(app, UiLanguage::english, [] { return UiLanguage::english; })) return 1;
  return hdrshot::test::run({
      {"preview interrupt during settings and pending permission", preview_interrupt},
      {"interrupt during a cast start seals its sink and preserves both queries", interrupted_start},
      {"late native and authorization events cannot affect another scope", stale_observer},
      {"valid display moves and invalidated selection", changed_display},
      {"rejected quit and new work during synchronous restart", rejected_quit_and_restart},
      {"deferred join cannot reconnect during or after quit", pending_quit},
      {"viewer, worker, and audio retirement across reentrant quit", simultaneous_quit},
      {"a retiring viewer alone blocks restart until it is destroyed", retiring_blocks_restart},
      {"idle quit acknowledges once without a settings window", idle_quit},
      {"synthetic host reopens the collapsed list to remove only A", audience_reopens_for_removal}});
}

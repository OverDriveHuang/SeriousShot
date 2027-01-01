#include "test_support.hpp"
#include "platform/qt/cast_transport.hpp"
#include "ui/qt/cast_join.hpp"
#include "ui/qt/cast_viewer.hpp"
#include "ui/qt/ui_language_runtime.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QEventLoop>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QPointingDevice>
#include <QPushButton>
#include <QScreen>
#include <QTabWidget>
#include <QToolButton>
#include <QWheelEvent>
#include <QWindow>
#include <QTest>
#include <QtEndian>
#include <thread>

namespace hdrshot {
// Start at the controlled pipe boundary. Use CastTransport's production
// snapshot and packet validators without launching a process or dialing.
struct CastTransportTestAccess {
  static void connect(CastTransport& t, bool dynamic, const QJsonObject& media) {
    t.used_ = t.running_ = true;
    t.dynamic_ = dynamic;
    t.expected_media_ = media;
  }
  static void event(CastTransport& t, const QJsonObject& message) {
    t.receive(QJsonDocument(message).toJson(QJsonDocument::Compact));
  }
  static void packet(CastTransport& t, char kind, qint64 pts, quint64 generation, quint64 revision) {
    QByteArray data(t.dynamic_ ? 25 : 9, '\0');
    data[0] = kind;
    qToBigEndian(pts, data.data() + 1);
    if (t.dynamic_) {
      qToBigEndian(generation, data.data() + 9);
      qToBigEndian(revision, data.data() + 17);
    }
    data += kind == 'A' ? QByteArray::fromHex("0100ffff") :
            kind == 'I' ? QByteArray::fromHex("000001400180000001420180000001440180000001260180") :
                          QByteArray::fromHex("000001020180");
    t.receive(std::move(data));
  }
  static qint64 sequence(const CastTransport& t) { return t.sequence_; }
  static bool running(const CastTransport& t) { return t.running_; }
  static bool initialize(CastTransport& t) {
    t.pending_init_ = {{"op", "join"}};
    const auto prepare = t.prepare_command();
    QJsonObject reply{{"op", "initialized"}, {"version", 2}};
    if (prepare.contains("video_profile")) reply["video_profile"] = prepare["video_profile"];
    event(t, reply);
    return reply.contains("video_profile");
  }
};
}  // namespace hdrshot

namespace {
using namespace hdrshot;
using Stage = CastJoin::Stage;
using Access = CastTransportTestAccess;

struct JoinFixture {
  QTabWidget tabs;
  CastJoin join{tabs, {18, 18, 18, 18}};
  QLineEdit* input = join.findChild<QLineEdit*>("castInvitation");
  QLineEdit* name = join.findChild<QLineEdit*>("castName");
  QPushButton* paste = join.findChild<QPushButton*>("castPaste");
  QPushButton* submit = join.findChild<QPushButton*>("castSubmit");
  QPushButton* rejoin = join.findChild<QPushButton*>("castRejoin");
  QLabel* status = join.findChild<QLabel*>("castStatus");
  QString clipboard = "A", requested, requested_name;
  int reads{}, calls{}, cancels{}, focuses{};

  JoinFixture() {
    tabs.addTab(new QWidget(&tabs), "Other");
    tabs.addTab(&join, qtTrId("settings.tab.cast"));
    join.parse_invitation = [](const QString& raw) -> CastJoin::Invitation {
      if (raw == "A" || raw == "Full A") return {"Full A", "192.168.1.20"};
      if (raw == "B") return {"B", "192.168.1.20"};
      if (raw == "C") return {"C", "192.168.1.30"};
      return {};
    };
    join.request = [&](QString key, QString who) { ++calls; requested = key; requested_name = who; };
    join.read_clipboard = [&] { ++reads; return clipboard; };
    join.cancel = [&] { ++cancels; };
    join.focus_viewer = [&] { ++focuses; };
    name->setText(" Sam ");
    tabs.resize(800, 730);
    tabs.show();
    tabs.setCurrentWidget(&join);
    QApplication::processEvents();
  }
  void watch() {
    paste->click();
    submit->click();
    join.display(Stage::pending);
    join.display(Stage::watching);
    HDRSHOT_CHECK(tabs.isHidden() && join.stage() == Stage::watching);
  }
};

void paste_and_cancel() {
  JoinFixture f;
  HDRSHOT_CHECK(f.input->echoMode() == QLineEdit::Password);
  HDRSHOT_CHECK(!f.submit->isEnabled() && f.rejoin->isHidden());
  f.paste->click();
  f.paste->click();
  f.clipboard = " ";
  f.paste->click();
  HDRSHOT_CHECK(f.calls == 0 && f.input->text() == "A" && f.submit->isEnabled());
  QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
  QApplication::sendEvent(f.input, &enter);
  HDRSHOT_CHECK(f.calls == 1 && f.requested == "Full A" && f.requested_name == "Sam");
  HDRSHOT_CHECK(f.join.stage() == Stage::connecting && !f.paste->isEnabled());
  f.submit->click();
  f.join.display(Stage::watching);
  HDRSHOT_CHECK(f.cancels == 1 && f.join.stage() == Stage::cancelled);
  f.submit->click();
  f.join.display(Stage::pending);
  f.tabs.setCurrentIndex(0);
  HDRSHOT_CHECK(f.cancels == 1 && f.join.stage() == Stage::pending);
  f.join.settings_hidden();
  HDRSHOT_CHECK(f.cancels == 2 && f.join.stage() == Stage::cancelled);
  f.tabs.setCurrentWidget(&f.join);
  f.clipboard = "bad";
  f.paste->click();
  HDRSHOT_CHECK(!f.submit->isEnabled() && f.input->text() == "bad");
}

void last_success_only() {
  JoinFixture f;
  f.watch();
  f.tabs.show();
  f.submit->click();
  HDRSHOT_CHECK(f.focuses == 1 && f.calls == 1 && !f.input->isEnabled());
  f.join.settings_hidden();
  f.join.display(Stage::interrupted);
  HDRSHOT_CHECK(f.input->text().isEmpty() && f.name->text() == " Sam ");
  HDRSHOT_CHECK(f.status->text().contains("192.168.1.20") && f.rejoin->isVisible());
  f.input->setText("C");
  f.name->setText("   ");
  HDRSHOT_CHECK(!f.submit->isEnabled() && !f.rejoin->isEnabled());
  f.name->setText("Kim");
  HDRSHOT_CHECK(f.submit->text() == qtTrId("cast.join.connect"));
  f.submit->click();
  HDRSHOT_CHECK(f.requested == "C" && f.requested_name == "Kim");
  f.join.display(Stage::unreachable);
  HDRSHOT_CHECK(f.input->text() == "C" && f.rejoin->isVisible());
  f.input->setText("B");
  f.submit->click();
  f.join.display(Stage::declined);
  HDRSHOT_CHECK(f.rejoin->isVisible());
  f.rejoin->click();
  HDRSHOT_CHECK(f.calls == 4 && f.reads == 1 && f.input->text() == "Full A");
  HDRSHOT_CHECK(f.requested == "Full A" && f.join.stage() == Stage::connecting);
  f.join.display(Stage::identity);
  HDRSHOT_CHECK(f.rejoin->isVisible() && f.input->text() == "Full A");
  f.rejoin->click();
  f.join.display(Stage::wrong_key);
  HDRSHOT_CHECK(f.rejoin->isHidden());
}

void invalidation() {
  for (auto reason : {Stage::removed, Stage::ended, Stage::declined}) {
    JoinFixture f;
    f.watch();
    if (reason == Stage::declined) {
      f.join.display(Stage::left);
      f.tabs.show();
      HDRSHOT_CHECK(f.input->text().isEmpty() && f.rejoin->isVisible());
      f.rejoin->click();
      f.join.display(Stage::pending);
    }
    f.join.display(reason);
    HDRSHOT_CHECK(f.rejoin->isHidden() && f.name->text() == " Sam ");
    if (reason == Stage::ended) HDRSHOT_CHECK(f.input->text().isEmpty());
  }
}

struct PlaybackTrace {
  CastMedia media;
  CastPlaybackEvents events;
  CastPlaybackState state;
  CastViewLayout layout;
  QSize native_size;
  int viewport_reads{};
  bool layout_first{};
  QPointer<QWidget> surface;
  std::function<void()> release, on_retire;
  int video{}, audio{}, updates{}, feedback{}, retired{}, destroyed{};
  bool muted{}, mapped{true}, held{}, released_before_surface{}, unsupported{};
  qint64 last{-1};
};
std::shared_ptr<PlaybackTrace> next_player;

struct TestPlayer final : CastPlayer {
  std::shared_ptr<PlaybackTrace> trace = std::exchange(next_player, {});
  ~TestPlayer() override {
    trace->released_before_surface = !trace->surface.isNull();
    ++trace->destroyed;
  }
  QSize native_viewport() const override {
    ++trace->viewport_reads;
    return trace->native_size;
  }
  void set_view_layout(const CastViewLayout& layout) override {
    if (!trace->layout.revision)
      trace->layout_first = !trace->updates && !trace->video && !trace->surface->isVisible();
    trace->layout = layout;
  }
  void video(qint64 pts, bool, QByteArray) override { ++trace->video; trace->last = pts; }
  void audio(qint64, QByteArray) override { ++trace->audio; }
  void mute(bool value) override { trace->muted = value; }
  void mapping(bool value) override { trace->mapped = value; }
  bool set_playback_state(const CastPlaybackState& next) override {
    if (trace->state.generation != next.generation) trace->last = -1;
    trace->state = next;
    ++trace->updates;
    return !trace->unsupported;
  }
  CastPlaybackStats playback_stats() const override {
    ++trace->feedback;
    return {trace->state.generation, trace->last};
  }
  void retire(std::function<void()> released) override {
    ++trace->retired;
    trace->muted = true;
    if (trace->on_retire) trace->on_retire();
    if (trace->held) trace->release = std::move(released);
    else released();
  }
};

std::unique_ptr<CastPlayer> test_player(QWidget* surface, CastMedia media, CastPlaybackEvents events) {
  auto player = std::make_unique<TestPlayer>();
  auto& trace = *player->trace;
  trace.surface = surface;
  if (trace.native_size.isValid())
    trace.native_size = surface->size() * surface->devicePixelRatioF() - QSize(1, 0);
  trace.media = std::move(media);
  trace.events = std::move(events);
  return player;
}

struct ReceiverFixture {
  JoinFixture f;
  CastTransport* channel{};
  bool dynamic, negotiate, selected{};
  QJsonObject media;
  std::shared_ptr<PlaybackTrace> trace;

  explicit ReceiverFixture(bool modern = true, bool prepare = false) : dynamic(modern), negotiate(prepare),
      media{{"width", 1920}, {"height", 1080}, {"bits", modern ? 10 : 8},
            {"chroma", modern ? 420 : 444}, {"color", modern ? "pq" : "p3"}, {"audio", true}} {
    auto parse = f.join.parse_invitation;
    bind_cast_join(f.join, test_player, [this](CastTransport& t, QString, QString) {
      channel = &t;
      Access::connect(t, dynamic, media);
      selected = negotiate && Access::initialize(t);
    });
    f.join.parse_invitation = std::move(parse);
    f.paste->click();
    f.submit->click();
    event({{"op","waiting"}});
    HDRSHOT_CHECK(f.join.stage() == Stage::pending && !cast_busy());
  }
  void event(const QJsonObject& msg) { Access::event(*channel, msg); }
  void approve(bool unsupported = false, bool measure = false) {
    trace = next_player = std::make_shared<PlaybackTrace>();
    if (measure) trace->native_size = {0, 0};
    trace->unsupported = unsupported;
    QJsonObject message{{"op","approved"}, {"media",media}};
    if (selected) message["video_profile"] = "sunshine-hevc-1";
    if (dynamic) {
      message["generation"] = 1;
      message["revision"] = 0;
      message["pts"] = 0;
      message["enabled"] = false;
      message["suspended"] = false;
    }
    event(message);
    HDRSHOT_CHECK(trace->surface);
  }
  void pause(int generation, const QString& reason) {
    event({{"op","paused"}, {"generation",generation}, {"reason",reason}});
  }
  void mix(int generation, int revision, int pts, bool audio, bool resume = false) {
    event({{"op",resume ? "resumed" : "audio"}, {"generation",generation}, {"revision",revision},
           {"pts",pts}, {"enabled",audio}});
  }
  void start(int generation, int pts) {
    Access::packet(*channel, 'I', pts, quint64(generation), 0);
    if (dynamic) trace->events.first_frame_generation(quint64(generation));
    else trace->events.first_frame();
    QApplication::processEvents();
    HDRSHOT_CHECK(f.join.stage() == Stage::watching && f.tabs.isHidden());
  }
  QWidget* viewer() const { return trace->surface->window(); }
};

void collect_viewers() {
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  QApplication::processEvents();
}

void dynamic_receiver() {
  ReceiverFixture r;
  auto& f = r.f;
  r.event({{"op","deferred"}});
  HDRSHOT_CHECK(f.join.stage() == Stage::deferred);
  r.event({{"op","pending"}});
  HDRSHOT_CHECK(f.join.stage() == Stage::pending);
  r.event({{"op","deferred"}});
  r.approve();
  auto first = r.trace;
  const auto old_packet = r.channel->packet_received;
  const auto stale_end = r.channel->event_received;
  HDRSHOT_CHECK(f.join.stage() == Stage::approved && f.tabs.isVisible() && !r.viewer()->isVisible());
  HDRSHOT_CHECK(first->updates == 1 && first->media.dynamic && first->media.audio_capable &&
                !first->media.moonlight && !first->media.audio && first->muted);
  Access::packet(*r.channel,'I',0,1,0);
  first->events.first_frame_generation(1);
  first->events.failed_generation(1);
  first->events.can_map(true);
  r.pause(2, "encoder");
  r.mix(2, 1, 100, true);
  QApplication::processEvents();
  HDRSHOT_CHECK(f.join.stage() == Stage::approved && first->state.suspended && first->muted &&
                f.status->text().contains(qtTrId("cast.host.paused_encoder")));
  r.mix(3, 1, 100, true, true);
  first->events.first_frame_generation(1);
  first->events.failed_generation(1);
  old_packet({'V', 1000, 3, 0, "v"});
  old_packet({'I', 1100, 1, 0, "i"});
  old_packet({'A', 1200, 3, 1, "data"});
  QApplication::processEvents();
  HDRSHOT_CHECK(first->video == 1 && !first->audio && f.join.stage() == Stage::approved);
  r.start(3, 2000);
  auto* viewer = r.viewer();
  const auto handle = first->surface->winId();
  auto* mute = viewer->findChild<QToolButton*>("castMute");
  auto* tone = viewer->findChild<QToolButton*>("castToneMapping");
  HDRSHOT_CHECK(first->video == 2 && !first->muted && tone->isHidden() && mute->isVisible());
  first->events.can_map(true);
  QApplication::processEvents();
  tone->click();
  mute->click();
  Access::packet(*r.channel,'A',2000,3,1);
  r.mix(3, 2, 3000, false);
  HDRSHOT_CHECK(mute->isHidden() && mute->isChecked());
  r.mix(3, 3, 4000, true);
  old_packet({'A', 4500, 3, 1, "data"});
  old_packet({'A', 3500, 3, 3, "data"});
  Access::packet(*r.channel,'A',4500,3,3);
  HDRSHOT_CHECK(first->audio == 2 && first->muted && mute->isChecked() && !first->mapped);
  r.pause(4, "decoder");
  f.tabs.show();
  auto* pause = viewer->findChild<QLabel*>("castPaused");
  HDRSHOT_CHECK(pause->isVisible() && pause->text().contains(qtTrId("cast.host.paused_decoder")));
  HDRSHOT_CHECK(f.join.stage() == Stage::watching && first->muted && f.tabs.isVisible());
  r.mix(5, 3, 4000, true, true);
  Access::packet(*r.channel,'I',5000,5,0);
  first->events.first_frame_generation(5);
  QApplication::processEvents();
  HDRSHOT_CHECK(pause->isHidden() && first->muted && f.tabs.isVisible() && !first->mapped);
  HDRSHOT_CHECK(first->surface->winId() == handle && viewer == r.viewer());
  mute->click();
  HDRSHOT_CHECK(!first->muted);
  first->held = true;
  viewer->findChild<QToolButton*>("pinClose")->click();
  HDRSHOT_CHECK(f.join.stage() == Stage::left && first->muted && !viewer->isVisible() &&
                !viewer->isEnabled() && first->retired == 1 && cast_playback_retiring());
  f.join.cancel();
  f.rejoin->click();
  r.event({{"op","waiting"}});
  r.approve();
  r.start(1, 0);
  std::thread worker([old = first->events, release = first->release] {
    old.first_frame_generation(1);
    old.failed_generation(1);
    old.can_map(true);
    release();
    release();
  });
  worker.join();
  stale_end({{"op","end"}, {"reason","removed"}});
  old_packet({'A', 5000, 1, 0, "data"});
  collect_viewers();
  HDRSHOT_CHECK(first->destroyed == 1 && first->released_before_surface && !first->surface);
  HDRSHOT_CHECK(!cast_playback_retiring() && f.join.stage() == Stage::watching && !r.trace->audio);
  HDRSHOT_CHECK(r.viewer()->findChild<QToolButton*>("castToneMapping")->isHidden());
  r.event({{"op","end"},{"reason","lost"}});
  collect_viewers();
  HDRSHOT_CHECK(f.join.stage() == Stage::interrupted && r.trace->destroyed == 1 && !r.trace->surface);
}

void approval_and_video_timeouts() {
  for (int phase = 0; phase != 4; ++phase) {
    ReceiverFixture r(true, true);
    if (phase == 1) r.event({{"op","deferred"}});
    if (phase >= 2) r.approve();
    if (phase == 3) r.start(1, 0);
    r.event({{"op","end"}, {"reason","timeout"}});
    collect_viewers();
    if (phase < 2) {
      HDRSHOT_CHECK(r.f.join.stage() == Stage::expired);
      HDRSHOT_CHECK(r.f.status->text().contains(qtTrId("cast.join.timeout")));
    } else {
      HDRSHOT_CHECK(r.f.join.stage() == Stage::interrupted);
      HDRSHOT_CHECK(!r.f.status->text().contains(qtTrId("cast.join.timeout")));
      HDRSHOT_CHECK(r.trace->destroyed == 1 && !r.trace->surface && !cast_playback_retiring());
    }
  }
}

void profile_and_stop_order() {
  ReceiverFixture mismatch(true, true);
  mismatch.event({{"op", "approved"}, {"media", mismatch.media}, {"video_profile", "unknown"}});
  HDRSHOT_CHECK(mismatch.f.join.stage() == Stage::incompatible);
  HDRSHOT_CHECK(mismatch.f.status->text().contains(qtTrId("cast.join.protocol")));
  HDRSHOT_CHECK(!mismatch.f.status->text().contains(qtTrId("cast.join.mismatch")));

  ReceiverFixture r(true, true);
  r.approve();
  r.start(1,0);
  HDRSHOT_CHECK(r.trace->media.moonlight == r.selected && r.trace->media.audio_capable);
  auto* viewer = r.viewer();
  auto* channel = r.channel;
  const auto stale_end = channel->event_received;
  const auto stale_packet = channel->packet_received;
  QStringList order;
  r.trace->on_retire = [&] {
    order << "retire";
    HDRSHOT_CHECK(Access::running(*channel) && viewer->isVisible() && r.trace->surface);
    stale_end({{"op", "end"}, {"reason", "removed"}});
    stale_packet({'V', 101, 1, 0, "v"});
    r.trace->events.failed_generation(1);
    HDRSHOT_CHECK(r.f.join.stage() == Stage::watching && r.trace->video == 1);
  };
  struct HideProbe final : QObject {
    std::function<void()> on_hide;
    bool eventFilter(QObject*, QEvent* event) override {
      if (event->type() == QEvent::Hide) on_hide();
      return false;
    }
  } probe;
  probe.on_hide = [&] {
    order << "hide";
    HDRSHOT_CHECK(!Access::running(*channel) && r.trace->retired == 1 && r.trace->surface && !r.trace->destroyed);
  };
  viewer->installEventFilter(&probe);
  viewer->findChild<QToolButton*>("pinClose")->click();
  HDRSHOT_CHECK(order == QStringList({"retire", "hide"}) && r.f.join.stage() == Stage::left);
  viewer->removeEventFilter(&probe);
  collect_viewers();
  HDRSHOT_CHECK(r.trace->destroyed == 1 && r.trace->released_before_surface && !r.trace->surface);
}

void incompatible_and_cancelled() {
  ReceiverFixture rejected;
  rejected.approve(true);
  collect_viewers();
  HDRSHOT_CHECK(rejected.f.join.stage() == Stage::unsupported && rejected.trace->retired == 1);
  ReceiverFixture r;
  r.approve();
  Access::packet(*r.channel,'I',0,1,0);
  r.trace->events.first_frame_generation(1);
  r.f.join.settings_hidden();
  collect_viewers();
  HDRSHOT_CHECK(r.f.join.stage() == Stage::left && r.f.rejoin->isHidden() && !r.trace->surface);
  r.trace->events.failed_generation(1);
  QApplication::processEvents();
  HDRSHOT_CHECK(r.f.join.stage() == Stage::left && !cast_playback_retiring());
}

void legacy_receiver() {
  ReceiverFixture r(false);
  r.approve();
  HDRSHOT_CHECK(!r.trace->media.dynamic && !r.trace->media.moonlight &&
                r.trace->media.audio && r.trace->media.chroma == 444 &&
                r.trace->media.color == "p3" && r.trace->updates == 0);
  r.start(0, 50);
  Access::packet(*r.channel,'A',50,0,0);
  r.event({{"op","audio"}, {"enabled",false}});
  HDRSHOT_CHECK(r.trace->muted && r.viewer()->findChild<QToolButton*>("castMute")->isHidden());
  Access::packet(*r.channel,'A',100,0,0);
  r.event({{"op","audio"}, {"enabled",true}});
  Access::packet(*r.channel,'A',150,0,0);
  HDRSHOT_CHECK(r.trace->audio == 2 && !r.trace->muted && !r.trace->updates);
  r.event({{"op","end"},{"reason","removed"}});
  collect_viewers();
  HDRSHOT_CHECK(r.f.join.stage() == Stage::removed && !r.trace->surface && !cast_playback_retiring());
}

void receiver_deadline() {
  ReceiverFixture early, watching;
  early.approve();
  watching.approve();
  watching.start(1,0);
  for (auto* r : {&early, &watching}) r->pause(2,"bandwidth");
  QElapsedTimer timer;
  timer.start();
  QTest::qWait(12250);
  for (auto* r : {&early, &watching}) {
    HDRSHOT_CHECK(r->trace->feedback >= 40 && Access::sequence(*r->channel) == r->trace->feedback);
    std::cout << "paused_ms=" << timer.elapsed() << " feedback=" << r->trace->feedback << '\n';
    r->mix(3, 0, 0, false, true);
  }
  HDRSHOT_CHECK(early.f.join.stage() == Stage::approved && watching.f.join.stage() == Stage::watching);
  timer.restart();
  // Keep valid video flowing but suppress decoder output. Mix changes and
  // stale completions must not defeat the independent first-picture timer.
  int n = 0;
  while (!early.trace->retired && !watching.trace->retired && timer.elapsed() < 13000) {
    ++n;
    for (auto* r : {&early, &watching}) {
      Access::packet(*r->channel, n == 1 ? 'I' : 'V', n * 100000, 3, 0);
      r->mix(3, n, n * 100000, n % 2 != 0);
      r->trace->events.first_frame_generation(1);
    }
    QTest::qWait(100);
  }
  QTest::qWait(100);
  std::cout << "first-picture deadline_ms=" << timer.elapsed() << " mix_changes=" << n << '\n';
  HDRSHOT_CHECK(timer.elapsed() >= 12000 && timer.elapsed() < 13000);
  HDRSHOT_CHECK(early.f.join.stage() == Stage::unsupported && watching.f.join.stage() == Stage::unsupported);
  HDRSHOT_CHECK(!cast_playback_retiring() && !early.trace->surface && !watching.trace->surface);
}

QRect video_box(CastViewer& viewer) {
  auto* surface = viewer.surface();
  const auto layout = viewer.view_layout();
  HDRSHOT_CHECK(layout.valid() && surface->geometry() == surface->parentWidget()->rect());
  return {surface->mapTo(&viewer, QPoint()) + (layout.target.topLeft() / layout.dpr).toPoint(),
          (layout.target.size() / layout.dpr).toSize()};
}

// Window-local, fractional input. Never move the system pointer.
void viewer_mouse(QWidget* target, QPointF pos, QEvent::Type type = QEvent::MouseMove,
                  Qt::MouseButtons down = Qt::NoButton) {
  const auto global = target->window()->mapToGlobal(pos);
  QMouseEvent event(type, target->mapFromGlobal(global), pos, global,
                    type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, down, Qt::NoModifier);
  QApplication::sendEvent(target, &event);
}

void viewer_move(CastViewer& viewer, QPointF pos) {
  auto* target = viewer.childAt(pos.toPoint());
  viewer_mouse(target ? target : &viewer, pos);
}

void viewer_wheel(CastViewer& viewer, QPoint pos, QPoint pan = {}) {
  auto* target = viewer.childAt(pos);
  HDRSHOT_CHECK(target);
  const auto global = viewer.mapToGlobal(pos);
  QWheelEvent wheel(target->mapFromGlobal(global), global, pan, pan.isNull() ? QPoint(0, 120) : QPoint(),
                    Qt::NoButton, Qt::NoModifier, pan.isNull() ? Qt::NoScrollPhase : Qt::ScrollUpdate, false);
  QApplication::sendEvent(target, &wheel);
}

void viewer_pinch(CastViewer& viewer, QPoint pos) {
  auto* target = viewer.childAt(pos);
  HDRSHOT_CHECK(target);
  const auto global = viewer.mapToGlobal(pos);
  QNativeGestureEvent pinch(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                            target->mapFromGlobal(global), pos, global, 1., QPointF(), 1);
  QApplication::sendEvent(target, &pinch);
}

void viewer_layout_delivery() {
  ReceiverFixture r;
  r.approve(false, true);
  const auto first = r.trace;
  const auto initial = first->layout;
  HDRSHOT_CHECK(first->layout_first && initial.valid() && initial.instance && initial.revision);
  HDRSHOT_CHECK(first->viewport_reads && initial.viewport == first->native_size);
  HDRSHOT_CHECK(initial.source == first->media.size && initial.fitted && !first->video);
  HDRSHOT_CHECK(r.f.join.stage() == Stage::approved && !r.viewer()->isVisible());
  r.start(1, 0);
  auto* viewer = static_cast<CastViewer*>(r.viewer());
  const auto handle = viewer->surface()->winId();
  const auto geometry = viewer->surface()->geometry();
  const auto version = first->layout.revision;
  viewer_wheel(*viewer, {100, 100});
  HDRSHOT_CHECK(first->video == 1 && first->layout.revision > version && !first->layout.fitted);
  HDRSHOT_CHECK(first->layout == viewer->view_layout());
  const auto zoomed = first->layout;
  viewer_wheel(*viewer, {100, 100}, {3, 5});
  HDRSHOT_CHECK(first->layout.revision == zoomed.revision + 1 && first->layout.instance == initial.instance);
  HDRSHOT_CHECK(first->layout.target.size() == zoomed.target.size() &&
                first->layout.target.topLeft() != zoomed.target.topLeft());
  HDRSHOT_CHECK(viewer->surface()->geometry() == geometry && viewer->surface()->winId() == handle);
  const auto stale = viewer->view_layout_changed;
  const auto last = first->layout;
  first->held = true;
  viewer->findChild<QToolButton*>("pinClose")->click();
  HDRSHOT_CHECK(!viewer->view_layout_changed && first->retired == 1);
  r.f.rejoin->click();
  r.event({{"op","waiting"}});
  r.approve();
  const auto replacement = r.trace->layout;
  HDRSHOT_CHECK(replacement.instance != initial.instance && r.trace->layout_first);
  stale(initial);
  HDRSHOT_CHECK(first->layout == last && r.trace->layout == replacement);
  first->release();
  r.f.join.cancel();
  collect_viewers();
  HDRSHOT_CHECK(!cast_playback_retiring());
}

void viewer_native_viewport() {
  CastViewer viewer({640, 360}, false, false);
  viewer.resize(513, 340);
  viewer.show();
  QApplication::processEvents();
  auto* canvas = viewer.surface();
  auto* actual = viewer.findChild<QToolButton*>("pinOneToOne");
  auto* fit = viewer.findChild<QToolButton*>("pinFit");
  const auto dpr = viewer.devicePixelRatioF();
  const auto qt = canvas->size() * dpr;
  QSize native;
  int reads = 0;
  viewer.set_viewport_query([&] { ++reads; return native; });
  HDRSHOT_CHECK(viewer.view_layout().viewport == qt);  // Not yet ready.
  native = qt + QSize(2, 0);
  actual->click();
  HDRSHOT_CHECK(viewer.view_layout().viewport == qt);  // Stale dimensions.
  auto zoom = [&](QSize pixels) {
    native = pixels;  // No intervening resize. Measure again before inverting the anchor.
    const auto before = reads;
    const auto left = std::floor((pixels.width() - 640) * .5 + .5);
    const QPointF point = QPointF(256., 120.) / dpr;
    QNativeGestureEvent pinch(Qt::ZoomNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                              point, canvas->mapTo(&viewer, point), canvas->mapToGlobal(point), 3., QPointF(), 1);
    QApplication::sendEvent(canvas, &pinch);
    const auto out = viewer.view_layout();
    HDRSHOT_CHECK(reads == before + 1 && out.viewport == pixels && out.pixel_scale == 4.);
    HDRSHOT_CHECK_NEAR(out.target.x() + (256. - left) * 4., 256., 1e-6);
  };
  for (int delta : {-1, 1}) {
    native = qt + QSize(delta, 0);
    fit->click();
    actual->click();
    const auto one = viewer.view_layout();
    HDRSHOT_CHECK(one.viewport == native && one.target.width() == 640.);
    if (dpr == 1.25 && delta == -1)
      HDRSHOT_CHECK(qt == QSize(641, 360) && one.viewport == QSize(640, 360) && one.target.x() == 0.);
    zoom(native);
    fit->click();
    actual->click();
    zoom(qt - QSize(delta, 0));
  }
  viewer.set_viewport_query({});
  const auto before = reads;
  fit->click();
  HDRSHOT_CHECK(reads == before && viewer.view_layout().viewport == qt);
}

void viewer_anchors() {
  // The same fractional positions used by the pre-fix probe, including letterboxing.
  CastViewer viewer({3840, 2160}, false, false);
  viewer.show();
  auto* fit = viewer.findChild<QToolButton*>("pinFit");
  auto* canvas = viewer.surface();
  const auto handle = canvas->winId();
  int samples = 0;
  for (QSize size : {QSize(1280, 720), QSize(1281, 721), QSize(1025, 721), QSize(1280, 480)}) {
    viewer.resize(size.width(), size.height() + 52);
    QApplication::processEvents();
    const auto window = viewer.geometry();
    const auto fixed = canvas->geometry();
    HDRSHOT_CHECK(fixed == QRect(QPoint(), size));
    for (int x : {1, 103, 321, 487, 715, 920, 1021}) for (int y : {1, 51, 183, 344, 476, 567, 639}) {
      fit->click();
      const auto start = viewer.view_layout();
      const QPointF anchor(x + .25, y + .8);
      const auto pixel = anchor * start.dpr;
      if (!start.target.contains(pixel)) continue;
      const auto global = canvas->mapToGlobal(anchor);
      auto step = [&](int delta) {
        QWheelEvent wheel(anchor, global, {}, {0, delta}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QApplication::sendEvent(canvas, &wheel);
      };
      step(120);
      const auto out = viewer.view_layout();
      HDRSHOT_CHECK(out.revision == start.revision + 1 && out.instance == start.instance);
      HDRSHOT_CHECK_NEAR(out.pixel_scale / start.pixel_scale, std::exp(.216), 1e-9);
      const auto offset = pixel - start.target.topLeft();
      HDRSHOT_CHECK_NEAR(out.target.x() + offset.x() * out.target.width() / start.target.width(), pixel.x(), 1.);
      HDRSHOT_CHECK_NEAR(out.target.y() + offset.y() * out.target.height() / start.target.height(), pixel.y(), 1.);
      QApplication::processEvents();
      HDRSHOT_CHECK(viewer.view_layout() == out && canvas->geometry() == fixed && viewer.geometry() == window);
      step(-120);
      const auto back = viewer.view_layout();
      HDRSHOT_CHECK_NEAR(back.target.x(), start.target.x(), 1.);
      HDRSHOT_CHECK_NEAR(back.target.y(), start.target.y(), 1.);
      HDRSHOT_CHECK_NEAR(back.pixel_scale, start.pixel_scale, 1e-9);
      HDRSHOT_CHECK(canvas->winId() == handle && canvas->geometry() == fixed && viewer.geometry() == window);
      ++samples;
    }
  }
  HDRSHOT_CHECK(samples == 158);
  // Invert the actual 1:1 origin (-63), not the unsnapped model (-63.5).
  const auto one = CastViewLayout::resolve({640, 360}, {513, 289}, 1., false, 1., {}, 1, 1);
  const auto four = CastViewLayout::resolve(one.source, one.viewport, 1., false, 4.,
                                            one.anchored_pan({256., 144.}, 4.), 1, 2);
  HDRSHOT_CHECK(one.target.x() == -63. && four.target.x() + 319. * 4. == 256.);
  // Even at a subpixel aspect ratio a thumbnail covers at least one sample centre.
  const auto thin = CastViewLayout::fit({3840, 32}, {64, 2});
  HDRSHOT_CHECK(thin.target.height() == 1. && thin.contained());
  HDRSHOT_CHECK(thin.target.contains(QPointF(32.5, .5)) || thin.target.contains(QPointF(32.5, 1.5)));
}

void viewer_toolbar() {
  CastViewer viewer({1920, 1080}, true, true);
  viewer.show();
  QApplication::processEvents();
  const auto handle = viewer.surface()->winId();
  auto button = [&](const char* name) { return viewer.findChild<QToolButton*>(name); };
  auto* bar = button("pinClose")->parentWidget();
  auto* viewport = viewer.findChild<QWidget*>("castViewport");
  HDRSHOT_CHECK(viewport && viewport->parentWidget() == &viewer && bar->parentWidget() == &viewer);
  HDRSHOT_CHECK(viewer.surface()->parentWidget() == viewport && viewport->windowHandle());
  HDRSHOT_CHECK(viewer.surface()->windowHandle()->parent() == viewport->windowHandle());
  HDRSHOT_CHECK(viewport->windowHandle()->parent() == viewer.windowHandle());
  const auto viewport_id = viewport->winId();
  auto* grip = button("pinWindowGrip");
  auto* live = viewer.findChild<QLabel*>("castLive");
  auto* expand = button("castExpand");
  auto* collapse = button("pinCollapse");
  auto* tone = button("castToneMapping");
  for (int requested : {450, 469, 470, 481, 482, 483, 489, 490, 500, 710, 724, 725, 730, 883, 884, 889, 1280}) {
    const int width = qMax(requested, 482);
    viewer.resize(requested, 256);
    for (bool audio : {false, true}) for (bool map : {false, true}) {
      viewer.set_has_audio(audio);
      viewer.set_can_map(map);
      for (bool folded : {false, true}) {
        if (folded) collapse->click();
        QApplication::processEvents();
        HDRSHOT_CHECK(viewer.size() == QSize(width, folded ? 52 : 256));
        HDRSHOT_CHECK(bar->isVisible() && bar->geometry() == QRect(0, 0, width, 52));
        HDRSHOT_CHECK(viewer.childAt(0, 0) == bar && viewer.childAt(width - 1, 51) == bar);
        HDRSHOT_CHECK(viewport->winId() == viewport_id && viewer.surface()->parentWidget() == viewport);
        HDRSHOT_CHECK(viewer.surface()->isVisible() && viewer.surface()->windowHandle()->parent() == viewport->windowHandle());
        HDRSHOT_CHECK(grip->isVisible() && grip->width() >= 38 && grip->height() == 38);
        HDRSHOT_CHECK(viewer.childAt(grip->x() + grip->width() / 2, 30) == grip);
        HDRSHOT_CHECK(viewer.surface()->winId() == handle);
        auto check_button = [&](const char* id, int x) {
          auto* b = button(id);
          HDRSHOT_CHECK(b->isVisible() && b->geometry() == QRect(x, 8, 38, 38));
          if (b != collapse || !folded) HDRSHOT_CHECK(viewer.childAt(x + 19, 30) == b);
        };
        check_button("pinClose", width - 47);
        check_button("pinCollapse", width - 133);
        check_button("pinTopmost", width - (folded ? 90 : 182));
        check_button("pinFit", 9);
        check_button("pinOneToOne", 52);
        HDRSHOT_CHECK(button("pinFit")->isEnabled() == !folded);
        HDRSHOT_CHECK(button("pinOneToOne")->isEnabled() == !folded);
        HDRSHOT_CHECK(button("castMute")->isVisible() == audio);
        if (audio) check_button("castMute", width - (folded ? 182 : 231));
        HDRSHOT_CHECK(tone->isVisible() == (map && !folded));
        HDRSHOT_CHECK(button("castFullscreen")->isVisible() == !folded);
        HDRSHOT_CHECK(live->isVisible() == folded && expand->isVisible() == folded);
        QList<int> lines{95, width - 139};
        if (!folded) lines.append(width - 188);
        if (audio) lines.append(lines.last() - 49);
        auto check_grip = [&] {
          const int left = folded ? live->geometry().right() + 6 : 101;
          HDRSHOT_CHECK(grip->geometry() == QRect(left, 8, lines.last() - 5 - left, 38));
          HDRSHOT_CHECK(grip->width() >= 38);
        };
        if (!folded) {
          HDRSHOT_CHECK(viewport->geometry() == QRect(0, 52, width, 204));
          if (map) {
            HDRSHOT_CHECK(tone->geometry() == QRect(lines.last() - 89, 8, 84, 38));
            HDRSHOT_CHECK(viewer.childAt(tone->x() + 42, 30) == tone);
            HDRSHOT_CHECK(tone->fontMetrics().horizontalAdvance(tone->text()) <= tone->width() - 6);
            lines.append(lines.last() - 95);
          }
          check_button("castFullscreen", width - 90);
          check_grip();
        } else {
          const QRect slot(collapse->mapTo(&viewer, QPoint()), collapse->size());
          HDRSHOT_CHECK(video_box(viewer).center() == slot.center() && slot.contains(video_box(viewer)));
          HDRSHOT_CHECK(viewport->geometry() == video_box(viewer) && viewer.surface()->size() == QSize(32, 18));
          HDRSHOT_CHECK(expand->size() == QSize(14, 14) && expand->geometry().bottomRight() == slot.bottomRight());
          HDRSHOT_CHECK(viewer.childAt(slot.center()) == viewer.surface());
          HDRSHOT_CHECK(viewer.childAt(expand->geometry().center()) == expand);
          HDRSHOT_CHECK(live->text() == qtTrId("cast.viewer.live"));
          HDRSHOT_CHECK(live->x() == 101 && !live->wordWrap() && live->width() == live->sizeHint().width());
          const auto live_box = live->geometry();
          check_grip();
          viewer.set_suspended(true, "bandwidth");
          HDRSHOT_CHECK(live->text().contains(qtTrId("cast.host.paused_bandwidth")));
          HDRSHOT_CHECK(live->x() == 101 && live->height() == 38);
          if (live->wordWrap()) {
            const auto height = live->heightForWidth(live->width());
            HDRSHOT_CHECK(height > 0 && height <= live->height());
            if (width == 482 && audio) HDRSHOT_CHECK(live->width() == 145);
          } else HDRSHOT_CHECK(live->width() >= live->sizeHint().width());
          check_grip();
          viewer.set_has_audio(!audio);
          HDRSHOT_CHECK(grip->width() >= 38 && button("castMute")->isVisible() == !audio);
          if (audio && width == 482) HDRSHOT_CHECK(!live->wordWrap() && live->width() <= 194);
          viewer.set_has_audio(audio);
          check_grip();
          viewer.set_suspended(false);
          HDRSHOT_CHECK(!live->wordWrap() && live->geometry() == live_box);
          check_grip();
        }
        QList<QRect> seen;
        for (auto* item : bar->findChildren<QWidget*>(QString{}, Qt::FindDirectChildrenOnly)) {
          if (!item->isVisible()) continue;
          const auto box = item->geometry();
          HDRSHOT_CHECK(bar->rect().contains(box));
          for (const auto& other : seen) HDRSHOT_CHECK(!other.intersects(box));
          seen.append(box);
          if (item->property("toolbarSeparator").toBool()) {
            HDRSHOT_CHECK(box == QRect(box.x(), 14, 1, 26) && lines.removeOne(box.x()));
          }
        }
        HDRSHOT_CHECK(lines.isEmpty());
        if (folded) {
          if (map) QTest::mouseClick(viewer.surface(), Qt::LeftButton);
          else QTest::mouseClick(expand, Qt::LeftButton);
          HDRSHOT_CHECK(viewer.size() == QSize(width, 256) && viewer.minimumSize() == QSize(482, 100));
          HDRSHOT_CHECK(viewer.surface()->winId() == handle && button("pinFit")->isEnabled());
          check_button("pinCollapse", width - 133);
          check_button("castFullscreen", width - 90);
          check_button("pinClose", width - 47);
        }
      }
    }
  }
}

void viewer_toolbar_drag() {
  CastViewer viewer({1920, 1080}, true, true);
  viewer.setGeometry(40, 40, 884, 256);
  viewer.show();
  QApplication::processEvents();
  auto button = [&](const char* name) { return viewer.findChild<QToolButton*>(name); };
  button("pinOneToOne")->click();  // A canvas drag would pan the zoomed video.
  auto drag = [&](QPoint local, QPoint delta = {12, 6}) {
    auto* target = viewer.childAt(local);
    HDRSHOT_CHECK(target);
    const auto start = viewer.mapToGlobal(local);
    auto send = [&](QEvent::Type type, QPoint global) {
      QMouseEvent event(type, target->mapFromGlobal(global), global,
                        type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                        type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
      QApplication::sendEvent(target, &event);
    };
    send(QEvent::MouseButtonPress, start);
    send(QEvent::MouseMove, start + delta);
    send(QEvent::MouseButtonRelease, start + delta);
  };
  for (bool folded : {false, true}) {
    if (folded) button("pinCollapse")->click();
    for (int x : {48, 95, 120, 442, 884 - 139}) {  // Blank, separators, status and grip.
      const auto before = viewer.geometry();
      const auto video = viewer.view_layout().target;
      drag({x, 30});
      HDRSHOT_CHECK(viewer.geometry() == before.translated(12, 6) && viewer.view_layout().target == video);
    }
  }
  button("castExpand")->click();
  const auto normal = viewer.geometry();
  drag({viewer.width() - 2, 30});
  HDRSHOT_CHECK(viewer.geometry() == normal.adjusted(0, 0, 12, 0));
  drag({viewer.width() - 2, 30}, {-500, 0});
  HDRSHOT_CHECK(viewer.width() == 482 && button("pinWindowGrip")->width() == 44);
  button("castFullscreen")->click();
  const auto full = viewer.geometry();
  const auto video = viewer.view_layout().target;
  HDRSHOT_CHECK(!button("pinClose")->isVisible());
  viewer_move(viewer, {100., .75});
  HDRSHOT_CHECK(QTest::qWaitFor([&] { return button("pinClose")->isVisible(); }, 500));
  drag({viewer.width() - 139, 30});
  HDRSHOT_CHECK(viewer.geometry() == full && viewer.view_layout().target == video);
}

void viewer_viewport() {
  for (const auto pixels : {QSize(1920, 1080), QSize(1080, 1920), QSize(32768, 512)}) {
    CastViewer viewer(pixels, true, true);
    const auto work = viewer.screen()->availableGeometry();
    const auto limit = work.size() - QSize(16, 68);
    auto expected = pixels.width() == 32768 ? QSize(32000, 500) :
                    pixels.width() == 1080 ? QSize(500, 889) : QSize(889, 500);
    if (expected.width() > limit.width() || expected.height() > limit.height())
      expected.scale(limit, Qt::KeepAspectRatio);
    HDRSHOT_CHECK(viewer.size() == (expected + QSize(0, 52)).expandedTo({482, 100}));
    HDRSHOT_CHECK(viewer.geometry().center() == work.center());
    viewer.resize(482, 100);
    viewer.show();
    auto* viewport = viewer.findChild<QWidget*>("castViewport");
    HDRSHOT_CHECK(viewport && viewport->geometry() == QRect(0, 52, 482, 48));
    HDRSHOT_CHECK(viewport->geometry().contains(video_box(viewer)));
    HDRSHOT_CHECK(video_box(viewer).size() == (pixels.width() == 32768 ? QSize(482, 8) :
                  pixels.width() == 1080 ? QSize(27, 48) : QSize(85, 48)));
    if (pixels.width() == 32768) {
      viewer.findChild<QToolButton*>("pinOneToOne")->click();
      HDRSHOT_CHECK_NEAR(viewer.view_layout().target.width(), 8192., 1e-6);
    }
  }

  CastViewer viewer({1920, 1080}, true, true);
  viewer.resize(512, 340);
  viewer.show();
  auto* bar = viewer.findChild<QWidget*>("pinnedToolbar");
  auto* fit = viewer.findChild<QToolButton*>("pinFit");
  auto* surface = viewer.surface();
  const QRect frame(0, 52, 512, 288);
  HDRSHOT_CHECK(bar && fit->isChecked() && video_box(viewer) == frame);
  const auto strip = bar->grab().toImage();
  HDRSHOT_CHECK(!strip.isNull());
  for (int y : {0, strip.height() - 1}) {
    for (int x : {0, strip.width() - 1}) {
      const auto corner = strip.pixelColor(x, y);
      HDRSHOT_CHECK(corner.alpha() == 255 && corner.lightness() > 27);
    }
  }
  for (int x : {0, 256, 511}) {
    HDRSHOT_CHECK(viewer.childAt(x, 51) == bar && viewer.childAt(x, 52) == surface);
    HDRSHOT_CHECK(viewer.childAt(x, 339) == surface);
  }
  for (QPoint pos : {QPoint(48, 30), QPoint(25, 30), QPoint(256, 51)}) {
    viewer_pinch(viewer, pos);
    viewer_wheel(viewer, pos);
    viewer_wheel(viewer, pos, {13, 7});
    HDRSHOT_CHECK(fit->isChecked() && video_box(viewer) == frame);
  }
  const QPoint anchor(128, 124);  // One quarter of the way across and down the video.
  const auto canvas = surface->geometry();
  const auto window = viewer.geometry();
  viewer_pinch(viewer, anchor);
  HDRSHOT_CHECK(video_box(viewer) == QRect(-128, 52 - 72, 1024, 576));
  HDRSHOT_CHECK(viewer.childAt(128, 51) == bar && viewer.childAt(128, 52) == surface);
  viewer_wheel(viewer, anchor, {13, 7});
  HDRSHOT_CHECK(video_box(viewer) == QRect(-115, 52 - 65, 1024, 576));
  viewer_wheel(viewer, anchor, {0, 1000});
  HDRSHOT_CHECK(video_box(viewer).y() == 52 + 144);
  viewer_wheel(viewer, anchor, {0, -2000});
  HDRSHOT_CHECK(video_box(viewer).y() == 52 - 432);
  fit->click();
  HDRSHOT_CHECK(video_box(viewer) == frame);
  viewer_wheel(viewer, anchor);
  const auto box = video_box(viewer);
  HDRSHOT_CHECK(box.width() > frame.width());
  HDRSHOT_CHECK(surface->geometry() == canvas && viewer.geometry() == window);
  HDRSHOT_CHECK_NEAR(box.left() + box.width() / 4., anchor.x(), 1.);
  HDRSHOT_CHECK_NEAR(box.top() + box.height() / 4., anchor.y(), 1.);

  // Odd spans leave a half-pixel pan after zoom. Crossing zero must not add a pixel.
  CastViewer odd({513, 289}, true, true);
  odd.setGeometry(40, 40, 513, 341);
  odd.show();
  const QPoint start(256, 52 + 144), delta(15, -28);
  viewer_pinch(odd, start);
  const auto zoomed = odd.view_layout();
  HDRSHOT_CHECK_NEAR(zoomed.target.x(), -256. * zoomed.dpr, 1.);
  HDRSHOT_CHECK_NEAR(zoomed.target.y(), -144. * zoomed.dpr, 1.);
  HDRSHOT_CHECK_NEAR(zoomed.target.width(), 1026. * zoomed.dpr, 1.);
  HDRSHOT_CHECK_NEAR(zoomed.target.height(), 578. * zoomed.dpr, 1.);
  viewer_mouse(odd.surface(), start, QEvent::MouseButtonPress, Qt::LeftButton);
  viewer_mouse(odd.surface(), start + delta, QEvent::MouseMove, Qt::LeftButton);
  viewer_mouse(odd.surface(), start + delta, QEvent::MouseButtonRelease);
  HDRSHOT_CHECK(odd.view_layout().target == zoomed.target.translated(QPointF(delta) * zoomed.dpr));
}

void viewer_fullscreen() {
  CastViewer viewer(QApplication::primaryScreen()->size(), true, true);
  viewer.setGeometry(40, 40, 512, 340);
  viewer.show();
  auto* surface = viewer.surface();
  auto* viewport = viewer.findChild<QWidget*>("castViewport");
  auto* full = viewer.findChild<QToolButton*>("castFullscreen");
  auto* bar = full->parentWidget();
  HDRSHOT_CHECK(viewport);
  const auto handle = surface->winId();
  const auto normal = viewer.geometry();
  full->click();
  HDRSHOT_CHECK(bar->isHidden() && video_box(viewer) == viewer.rect());
  viewer.focus_viewer();
  viewer.set_has_audio(false);
  QApplication::processEvents();
  auto enter = [&](QPointF pos) {
    QEnterEvent event(pos, pos, viewer.mapToGlobal(pos));
    QApplication::sendEvent(&viewer, &event);
  };
  QEvent leave(QEvent::Leave), activate(QEvent::WindowActivate);
  QApplication::sendEvent(&viewer, &leave);
  enter({100., 30.});
  HDRSHOT_CHECK(bar->isHidden());
  QApplication::sendEvent(&viewer, &activate);
  enter({100., .75});  // A focus or layout change without leaving is not a top-edge crossing.
  HDRSHOT_CHECK(bar->isHidden());
  for (QPointF pos : {QPointF(100., 13.), QPointF(100., -.25), QPointF(-.25, 0.),
                      QPointF(viewer.width(), .5), QPointF(100., 24.)}) {
    viewer_move(viewer, pos);
    HDRSHOT_CHECK(bar->isHidden());
  }
  // The hidden toolbar's old footprint belongs to the canvas, even during a drag to y=0.
  viewer_pinch(viewer, viewer.rect().center());
  const auto zoomed = video_box(viewer);
  HDRSHOT_CHECK(viewer.childAt(100, 28) == surface);
  viewer_mouse(surface, {100., 28.}, QEvent::MouseButtonPress, Qt::LeftButton);
  viewer_mouse(surface, {115., 0.}, QEvent::MouseMove, Qt::LeftButton);
  HDRSHOT_CHECK(bar->isHidden() && video_box(viewer) == zoomed.translated(15, -28));
  QEvent deactivate(QEvent::WindowDeactivate);
  QApplication::sendEvent(&viewer, &deactivate);
  viewer_mouse(surface, {150., 0.}, QEvent::MouseMove, Qt::LeftButton);
  viewer_mouse(surface, {150., 0.}, QEvent::MouseButtonRelease);
  const auto panned = video_box(viewer);
  HDRSHOT_CHECK(bar->isHidden() && panned == zoomed.translated(15, -28));
  viewer_move(viewer, {100., 160.});
  viewer_move(viewer, {100., 0.});  // A fast move may skip every intermediate row.
  HDRSHOT_CHECK(QTest::qWaitFor([&] { return bar->isVisible(); }, 500));
  HDRSHOT_CHECK(bar->geometry() == QRect(0, 0, viewer.width(), 52));
  HDRSHOT_CHECK(viewer.childAt(48, 51) == bar && viewer.childAt(48, 52) == surface);
  viewer_wheel(viewer, {48, 30});
  viewer_pinch(viewer, {25, 30});
  HDRSHOT_CHECK(video_box(viewer) == panned && viewport->geometry() == viewer.rect());
  full->click();
  HDRSHOT_CHECK(viewer.geometry() == normal && full->isVisible());
  // Changing mode still needs to relayout when no resize event is generated.
  viewer.setGeometry(viewer.screen()->geometry());
  full->click();
  HDRSHOT_CHECK(bar->isHidden() && viewport->geometry() == viewer.rect());
  QApplication::sendEvent(&viewer, &leave);
  QApplication::sendEvent(&viewer, &deactivate);
  enter({100., .75});  // Cross-screen entry can arrive without a MouseMove.
  HDRSHOT_CHECK(QTest::qWaitFor([&] { return bar->isVisible(); }, 500));
  viewer.findChild<QToolButton*>("pinCollapse")->click();
  HDRSHOT_CHECK(!full->isChecked() && bar->isVisible() && viewer.height() == 52);
  viewer.findChild<QToolButton*>("castExpand")->click();
  HDRSHOT_CHECK(viewer.geometry() == viewer.screen()->geometry());
  HDRSHOT_CHECK(viewport->geometry() == viewer.rect().adjusted(0, 52, 0, 0));
  HDRSHOT_CHECK(surface->winId() == handle && surface->parentWidget() == viewport);
}

void viewer_reveal_deadline() {
  CastViewer viewer({1920, 1080}, true, true);
  viewer.show();
  auto* full = viewer.findChild<QToolButton*>("castFullscreen");
  auto* bar = full->parentWidget();
  full->click();
  QApplication::processEvents();
  auto* surface = viewer.surface();
  const auto viewport = surface->geometry();
  HDRSHOT_CHECK(bar->isHidden() && viewer.childAt(100, 12) == surface);

  // Leaving the half-open strip before 150 ms cancels the pending reveal.
  // At 1x, 1.5x and 2x the boundary is the same in window-local coordinates.
  viewer_move(viewer, {100., 12.75});
  QTest::qWait(60);
  HDRSHOT_CHECK(bar->isHidden());
  viewer_move(viewer, {100., 13.});
  QTest::qWait(200);
  HDRSHOT_CHECK(bar->isHidden());

  // A press during the delay gives the whole gesture to the canvas.
  viewer_move(viewer, {100., 8.});
  viewer_mouse(surface, {100., 8.}, QEvent::MouseButtonPress, Qt::LeftButton);
  viewer_mouse(surface, {140., 0.}, QEvent::MouseMove, Qt::LeftButton);
  QTest::qWait(200);
  HDRSHOT_CHECK(bar->isHidden());
  viewer_mouse(surface, {140., 0.}, QEvent::MouseButtonRelease);
  QTest::qWait(200);
  HDRSHOT_CHECK(bar->isHidden());

  // Horizontal motion inside the strip must not keep restarting the delay.
  viewer_move(viewer, {100., 150.});
  QElapsedTimer elapsed;
  elapsed.start();
  viewer_move(viewer, {100., 12.75});
  HDRSHOT_CHECK(bar->isHidden());
  HDRSHOT_CHECK(QTest::qWaitFor([&] {
    if (bar->isVisible()) return true;
    viewer_move(viewer, {100. + elapsed.elapsed() % 40, 12.75});
    return false;
  }, 500));
  HDRSHOT_CHECK(elapsed.elapsed() >= 140);
  auto* fit = viewer.findChild<QToolButton*>("pinFit");
  HDRSHOT_CHECK(surface->geometry() == viewport && viewer.childAt(25, 30) == fit);

  // Simulate a reserved top edge by shifting the offscreen window relative to
  // the virtual work area. This exercises the coordinate conversion without
  // changing the system cursor or depending on a platform menu bar.
  if (QGuiApplication::platformName() != "offscreen") return;
  full->click();
  full->click();
  constexpr int offset = 36;
  viewer.move(viewer.screen()->availableGeometry().topLeft() - QPoint(0, offset));
  QApplication::processEvents();
  HDRSHOT_CHECK(viewer.mapToGlobal(QPoint(0, offset)).y() == viewer.screen()->availableGeometry().top());
  viewer_move(viewer, {100., offset - .25});
  QTest::qWait(200);
  HDRSHOT_CHECK(bar->isHidden());
  viewer_move(viewer, {100., offset + 12.75});
  HDRSHOT_CHECK(QTest::qWaitFor([&] { return bar->isVisible(); }, 500));
  HDRSHOT_CHECK(bar->geometry() == QRect(0, offset, viewer.width(), 52));
  HDRSHOT_CHECK(viewer.childAt(25, offset + 30) == fit && surface->geometry() == viewport);
  full->click();
  HDRSHOT_CHECK(bar->y() == 0 && viewer.childAt(25, 30) == fit);
}

void viewer_hide_deadline() {
  // Check the timelines in parallel, including a full timeout after re-entry.
  CastViewer normal({512, 288}, true, true), folded({512, 288}, true, true);
  CastViewer returned({512, 288}, true, true), fading({512, 288}, true, true);
  CastViewer hovered({512, 288}, true, true), ungrabbed({512, 288}, true, true);
  CastViewer deactivated({512, 288}, true, true);
  const auto viewers = {&normal, &folded, &returned, &hovered, &ungrabbed, &deactivated, &fading};
  auto bar = [](CastViewer& viewer) { return viewer.findChild<QWidget*>("pinnedToolbar"); };
  for (auto* viewer : viewers) {
    viewer->setGeometry(40, 40, 512, 340);
    viewer->show();
    viewer->findChild<QToolButton*>("castFullscreen")->click();
  }
  QApplication::processEvents();
  for (auto* viewer : viewers) viewer_move(*viewer, {100., 0.});
  HDRSHOT_CHECK(QTest::qWaitFor([&] {
    for (auto* viewer : viewers) if (!bar(*viewer)->isVisible()) return false;
    return true;
  }, 600));
  auto notify = [](QWidget* target, QEvent::Type type) {
    QEvent event(type);
    QApplication::sendEvent(target, &event);
  };
  notify(&normal, QEvent::Leave);
  notify(&folded, QEvent::Leave);
  normal.findChild<QToolButton*>("castFullscreen")->click();
  folded.findChild<QToolButton*>("pinCollapse")->click();
  // Offscreen can post another activation and Enter while showing each native bar.
  // Drain those follow-up events before placing any timed pointer samples.
  QApplication::processEvents(QEventLoop::AllEvents, 100);
  notify(&normal, QEvent::Leave);
  notify(&folded, QEvent::Leave);
  viewer_move(hovered, {25., 30.});
  notify(&hovered, QEvent::WindowDeactivate);
  notify(&hovered, QEvent::WindowActivate);  // The pointer never left the button.
  for (auto* viewer : {&ungrabbed, &deactivated}) {
    auto* button = viewer->findChild<QToolButton*>("pinFit");
    HDRSHOT_CHECK(button && viewer->childAt(25, 30) == button);
    // Start with a held button so a second press cannot activate a different test window.
    viewer_mouse(button, {25., 30.}, QEvent::MouseMove, Qt::LeftButton);
    viewer_mouse(button, {25., 90.}, QEvent::MouseMove, Qt::LeftButton);
  }
  viewer_move(returned, {100., 52.});
  const auto original = video_box(fading);
  QElapsedTimer elapsed;
  elapsed.start();
  viewer_move(fading, {100., 52.});
  QTest::qWait(370);
  HDRSHOT_CHECK(bar(fading)->isVisible() && bar(returned)->isVisible());
  HDRSHOT_CHECK(bar(hovered)->isVisible() && bar(ungrabbed)->isVisible() && bar(deactivated)->isVisible());
  // No button release follows either cancellation. Hiding must resume outside the bar.
  notify(ungrabbed.findChild<QToolButton*>("pinFit"), QEvent::UngrabMouse);
  notify(&deactivated, QEvent::WindowDeactivate);
  viewer_move(returned, {25., 30.});  // Re-enter on a button, not the frame.
  const auto returned_at = elapsed.elapsed();
  viewer_move(fading, {200., 150.});
  notify(&fading, QEvent::WindowDeactivate);
  notify(&fading, QEvent::WindowActivate);  // Do not extend the original deadline.
  HDRSHOT_CHECK(QTest::qWaitFor([&] { return bar(fading)->isHidden(); }, 520));
  HDRSHOT_CHECK(elapsed.elapsed() >= 640 && elapsed.elapsed() < 950);
  HDRSHOT_CHECK(video_box(fading) == original && bar(returned)->isVisible());
  HDRSHOT_CHECK(bar(ungrabbed)->isVisible() && bar(deactivated)->isVisible());
  // Restarting the timer on return would also pass at the original deadline.
  const auto remaining = returned_at + 700 - elapsed.elapsed();
  if (remaining > 0) QTest::qWait(int(remaining));
  HDRSHOT_CHECK(elapsed.elapsed() - returned_at > 650 && bar(returned)->isVisible());
  HDRSHOT_CHECK(bar(hovered)->isVisible());
  HDRSHOT_CHECK(bar(ungrabbed)->isHidden() && bar(deactivated)->isHidden());
  HDRSHOT_CHECK(bar(normal)->isVisible() && normal.size() == QSize(512, 340));
  HDRSHOT_CHECK(bar(folded)->isVisible() && folded.size() == QSize(512, 52));
}

void video_window() {
  CastViewer viewer({1920, 1080}, true, true);
  int leaves = 0;
  bool muted = false, mapping = true;
  viewer.mute_changed = [&](bool off) { muted = off; };
  viewer.mapping_changed = [&](bool on) { mapping = on; };
  viewer.leave = [&] { ++leaves; };
  viewer.show();
  QApplication::processEvents();
  auto button = [&](const char* id) { return viewer.findChild<QToolButton*>(id); };
  auto* tone = button("castToneMapping");
  auto* mute = button("castMute");
  auto* full = button("castFullscreen");
  auto* collapse = button("pinCollapse");
  auto* surface = viewer.surface();
  auto* viewport = viewer.findChild<QWidget*>("castViewport");
  HDRSHOT_CHECK(viewport);
  const auto handle = surface->winId();
  HDRSHOT_CHECK(handle && !button("pinSave") && !button("pinAnalyze") && !button("pinCopy"));
  for (int width : {450, 469, 470, 500}) {
    viewer.resize(width, 256);
    QApplication::processEvents();
    HDRSHOT_CHECK(viewer.width() == qMax(width, 482) && tone->width() == 84);
    HDRSHOT_CHECK(button("pinWindowGrip")->width() >= 38);
    HDRSHOT_CHECK(button("pinClose")->geometry().right() < viewer.width());
    HDRSHOT_CHECK(full->geometry().right() < button("pinClose")->x());
    HDRSHOT_CHECK(tone->isVisible() && mute->isVisible() && full->isVisible());
  }
  button("pinOneToOne")->click();
  HDRSHOT_CHECK(button("pinOneToOne")->isChecked());
  const auto dpr = viewer.devicePixelRatioF();
  const auto original = viewer.view_layout();
  HDRSHOT_CHECK(surface->geometry() == viewport->rect() && original.viewport == viewport->size() * dpr);
  HDRSHOT_CHECK(original.dpr == dpr && original.target.size() == QSizeF(1920, 1080));
  // Actual pixels use the physical grid, including at fractional display scales.
  const int dw = 1920 - original.viewport.width(), dh = 1080 - original.viewport.height();
  HDRSHOT_CHECK(2 * original.target.x() + dw == qAbs(dw) % 2);
  HDRSHOT_CHECK(2 * original.target.y() + dh == qAbs(dh) % 2);
  auto drag = [&](QEvent::Type type, int dx) {
    const QPointF global = viewer.mapToGlobal(QPoint(100 + dx, 150));
    const bool moving = type == QEvent::MouseMove;
    QMouseEvent event(type, surface->mapFromGlobal(global), global,
                      moving ? Qt::NoButton : Qt::LeftButton,
                      type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(surface, &event);
  };
  drag(QEvent::MouseButtonPress, 0);
  drag(QEvent::MouseMove, 17);
  drag(QEvent::MouseButtonRelease, 17);
  const auto dragged = viewer.view_layout();
  HDRSHOT_CHECK_NEAR(dragged.pan.x() - original.pan.x(), 17., 1e-7);
  HDRSHOT_CHECK(dragged.target.x() == std::floor(-dw * .5 + dragged.pan.x() * dpr + .5));
  HDRSHOT_CHECK(dragged.target.size() == original.target.size() && dragged.revision > original.revision);
  HDRSHOT_CHECK(surface->geometry() == viewport->rect());
  mute->click();
  tone->click();
  HDRSHOT_CHECK(muted && !mapping);
  const auto save = [&](const QString& state) {
    const auto prefix = qEnvironmentVariable("HDRSHOT_CAST_VIEWER_SCREENSHOT");
    if (prefix.isEmpty()) return;
    const auto language = qtTrId("settings.tab.cast") == "Cast" ? "en" : "zh";
    const auto theme = QApplication::palette().color(QPalette::Window).lightness() < 128 ? "dark" : "light";
    HDRSHOT_CHECK(viewer.grab().save(prefix + "-" + language + "-" + theme + "-" + state + ".png"));
  };
  auto* pause = viewer.findChild<QLabel*>("castPaused");
  auto* live = viewer.findChild<QLabel*>("castLive");
  const auto cause = qtTrId("cast.host.paused_bandwidth");
  HDRSHOT_CHECK(viewer.set_suspended(true, "bandwidth") == cause);
  HDRSHOT_CHECK(pause && pause->isVisible() && pause->text().contains(cause));
  HDRSHOT_CHECK(viewer.accessibleDescription() == pause->text());
  HDRSHOT_CHECK(pause->width() >= pause->sizeHint().width() && viewer.rect().contains(pause->geometry()));
  HDRSHOT_CHECK(pause->y() > button("pinClose")->parentWidget()->geometry().bottom());
  HDRSHOT_CHECK(pause->geometry().center() == viewport->geometry().center());
  HDRSHOT_CHECK(mute->isChecked() && !tone->isChecked() && !mapping);
  save("paused");
  collapse->click();
  QApplication::processEvents();
  HDRSHOT_CHECK(viewer.height() == 52 && surface->width() <= 38 && surface->isVisible());
  HDRSHOT_CHECK(mute->isVisible() && !tone->isVisible() && !full->isVisible());
  HDRSHOT_CHECK(!pause->isVisible() && live && live->isVisible() && live->text() == pause->text());
  HDRSHOT_CHECK(live->wordWrap() ? live->heightForWidth(live->width()) <= live->height()
                                : live->width() >= live->sizeHint().width());
  HDRSHOT_CHECK(button("pinClose")->geometry().right() < viewer.width());
  save("collapsed");
  HDRSHOT_CHECK(button("castExpand")->isVisible() && !button("castExpand")->toolTip().isEmpty());
  button("castExpand")->click();
  HDRSHOT_CHECK(viewer.view_layout().target == dragged.target && muted);
  HDRSHOT_CHECK(viewer.set_suspended(true, "unknown") == qtTrId("cast.host.paused"));
  HDRSHOT_CHECK(viewer.accessibleDescription() == qtTrId("cast.host.paused"));
  HDRSHOT_CHECK(viewer.set_suspended(false).isEmpty());
  HDRSHOT_CHECK(!pause->isVisible() && live->text() == qtTrId("cast.viewer.live") &&
                mute->isChecked() && !mapping && surface->winId() == handle);
  button("pinFit")->click();
  HDRSHOT_CHECK(surface->width() <= viewer.width() && surface->height() <= viewer.height());
  HDRSHOT_CHECK(viewport->geometry().contains(video_box(viewer)));
  viewer.set_can_map(false);
  viewer.set_has_audio(false);
  HDRSHOT_CHECK(!tone->isVisible() && !mute->isVisible());
  viewer.set_can_map(true);
  HDRSHOT_CHECK(tone->isVisible() && tone->isChecked() && mapping);
  const QPointF center = viewer.mapToGlobal(viewer.rect().center());
  const auto previous_width = viewer.view_layout().target.width();
  QWheelEvent wheel(surface->mapFromGlobal(center), center, {}, {0, 120}, Qt::NoButton,
                    Qt::NoModifier, Qt::NoScrollPhase, false);
  QApplication::sendEvent(surface, &wheel);
  HDRSHOT_CHECK(viewer.view_layout().target.width() > previous_width && !button("pinFit")->isChecked());
  const auto normal = viewer.geometry();
  full->click();
  HDRSHOT_CHECK(viewer.geometry() == viewer.screen()->geometry());
  HDRSHOT_CHECK(full->parentWidget()->isHidden() && viewport->geometry() == viewer.rect());
  QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(&viewer, &escape);
  HDRSHOT_CHECK(viewer.geometry() == normal && !full->isChecked());
  HDRSHOT_CHECK(full->isVisible() && viewport->geometry() == viewer.rect().adjusted(0, 52, 0, 0));
  button("pinTopmost")->click();
  HDRSHOT_CHECK(!(viewer.windowHandle()->flags() & Qt::WindowStaysOnTopHint));
  HDRSHOT_CHECK(surface->winId() == handle);
  button("pinClose")->click();
  HDRSHOT_CHECK(leaves == 1 && !viewer.isVisible());
}
}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  if (app.arguments().contains("--receiver-deadline")) {
    QtUiLanguageRuntime runtime;
    if (!runtime.initialize(app, UiLanguage::english, [] { return UiLanguage::english; })) return 1;
    return test::run({{"pause and rearm real first-picture deadlines", receiver_deadline}});
  }
  int failures = 0;
  for (auto language : {UiLanguage::simplified_chinese, UiLanguage::english}) {
    QtUiLanguageRuntime runtime;
    if (!runtime.initialize(app, language, [language] { return language; })) return 1;
    for (const auto shade : {30, 240}) {
      QPalette palette = app.palette();
      palette.setColor(QPalette::Window, QColor(shade, shade, shade));
      const int ink = 255 - shade;
      palette.setColor(QPalette::WindowText, QColor(ink, ink, ink));
      app.setPalette(palette);
      if (!app.arguments().contains("--viewer-only")) failures += hdrshot::test::run({
        {"paste requires explicit submit and cancellation ends attempt", paste_and_cancel},
        {"rejoin uses last successful invitation independent of draft", last_success_only},
        {"confirmed host outcomes clear the corresponding record", invalidation},
        {"dynamic receiver, audio revisions, stale callbacks and retirement", dynamic_receiver},
        {"only unanswered applications expire, video timeouts report interruption", approval_and_video_timeouts},
        {"unsupported player and cancellation before first picture", incompatible_and_cancelled},
        {"protocol mismatch, negotiated media and ordered synchronous retirement", profile_and_stop_order},
        {"legacy static P3 444 player and SSC1 audio", legacy_receiver},
      });
      failures += hdrshot::test::run({
        {"hidden layout, static redraw requests and retired outputs", viewer_layout_delivery},
        {"measured viewport, fractional 1:1 and query retirement", viewer_native_viewport},
        {"fixed native surface, wheel anchors and pixel alignment", viewer_anchors},
        {"viewer toolbar groups and thumbnail stay aligned across states", viewer_toolbar},
        {"viewer toolbar drags in gaps and respects resize edges and full screen", viewer_toolbar_drag},
        {"viewer initial sizing, video clipping and gesture anchors", viewer_viewport},
        {"full screen top edge and input isolation", viewer_fullscreen},
        {"native viewer toolbar, pan, thumbnail and media callbacks", video_window},
      });
      if (language == UiLanguage::simplified_chinese && shade == 30)
        failures += hdrshot::test::run({
          {"viewer top 13 logical pixels require continuous 150 ms hover", viewer_reveal_deadline},
          {"viewer overlay stays on hover and hides 650 ms after leaving", viewer_hide_deadline},
        });
    }
  }
  return failures ? 1 : 0;
}

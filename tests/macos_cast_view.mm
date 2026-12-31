// Dedicated silent integration test. Only synthetic 720p charts from
// tests/cast/visual.py and tests/windows_cast_chart.py via tests/cast/seal.py.
// No screen capture, clipboard access or system input events.
#include "platform/qt/cast_transport.hpp"
#include "ui/qt/cast_join.hpp"
#include "ui/qt/cast_viewer.hpp"
#include "ui/qt/ui_language_runtime.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <QApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <sys/stat.h>

namespace {
using namespace hdrshot;
using Stage = CastJoin::Stage;

// The visual chart has one receiver. Observe its applied version without
// retaining the receiver across a poll or requesting an extra refresh.
std::weak_ptr<CastPlayer> chart_output;

// SSC2 advertises audio capability even for a silent chart. Independently
// refuse any enabled mix and never forward PCM to the platform renderer.
class ChartPlayer final : public CastPlayer {
 public:
  explicit ChartPlayer(std::unique_ptr<CastPlayer> player) : player_(std::move(player)) {
    chart_output = player_;
  }
  void video(qint64 pts, bool key, QByteArray data) override {
    player_->video(pts, key, std::move(data));
  }
  void audio(qint64, QByteArray) override {}
  void mute(bool) override { player_->mute(true); }
  void mapping(bool value) override { player_->mapping(value); }
  QSize native_viewport() const override { return player_->native_viewport(); }
  void set_view_layout(const CastViewLayout& value) override { player_->set_view_layout(value); }
  CastViewLayout applied_view_layout() const override { return player_->applied_view_layout(); }
  bool set_playback_state(const CastPlaybackState& state) override {
    return !state.audio && player_->set_playback_state(state);
  }
  CastPlaybackStats playback_stats() const override { return player_->playback_stats(); }
  void retire(std::function<void()> released) override { player_->retire(std::move(released)); }
 private:
  std::shared_ptr<CastPlayer> player_;
};

std::unique_ptr<CastPlayer> silent_player(QWidget* surface, CastMedia media, CastPlaybackEvents events) {
  if (media.audio) return {};
  auto player = make_cast_player(surface, std::move(media), std::move(events));
  if (!player) return {};
  return std::make_unique<ChartPlayer>(std::move(player));
}

bool chart_format(const QString& invite, const QString& format) {
  return (invite.contains("SSC2-") && invite.contains(format + "-1-")) ||
         (invite.contains("SSC1-") && invite.contains(format + "-0-"));
}

class Check final : public QObject {
 public:
  bool start(QString invite, const QString& peer) {
    const auto [canonical, ip] = parse_cast_invitation(invite);
    pq_ = chart_format(canonical, "-1280x720-10-420-pq");
    if (ip.isEmpty() || ip != peer || (!pq_ && !chart_format(canonical, "-1280x720-8-420-709") &&
                                       !chart_format(canonical, "-1280x720-8-420-p3"))) return false;
    qApp->installEventFilter(this);
    tabs_.addTab(&join_, "Cast");
    bind_cast_join(join_, silent_player);
    join_.read_clipboard = [canonical] { return canonical; };
    join_.findChild<QLineEdit*>("castName")->setText("synthetic");
    join_.findChild<QPushButton*>("castPaste")->click();
    join_.read_clipboard = {};
    if (cast_busy()) return false;
    lifetime_.start();
    join_.findChild<QPushButton*>("castSubmit")->click();
    auto* worker = join_.findChild<QProcess*>();
    if (!worker || !cast_busy()) return false;
    connect(worker, &QProcess::started, this, [this] { started_worker_ = lifetime_.elapsed(); });
    connect(worker, &QProcess::bytesWritten, this, [this](qint64 bytes) {
      if (!written_) first_write_ = lifetime_.elapsed();
      written_ += bytes;
    });
    connect(worker, &QProcess::readyReadStandardOutput, this, [this] {
      if (first_reply_ < 0) first_reply_ = lifetime_.elapsed();
    });
    connect(&poll_, &QTimer::timeout, this, [this] { tick(); });
    poll_.start(20);
    return true;
  }

 private:
  bool eventFilter(QObject* object, QEvent* event) override {
    if (event->type() == QEvent::Polish || event->type() == QEvent::Show) {
      if (auto* widget = dynamic_cast<CastViewer*>(object)) {
        widget->setAttribute(Qt::WA_ShowWithoutActivating);
        viewer_ = widget;
        if (event->type() == QEvent::Show) {
          auto* view = (__bridge NSView*)reinterpret_cast<void*>(widget->winId());
          view.window.ignoresMouseEvents = YES;
        }
      }
    }
    return false;
  }

  void finish(const char* error) {
    poll_.stop();
    const QJsonObject result{{"error", QString::fromLatin1(error)}, {"pq", pq_},
      {"decoded_ms", decoded_ms_}, {"occluded", occluded_}, {"visible", visible_},
      {"edr_requested", edr_}, {"headroom", headroom_},
      {"device_pixel_ratio", dpr_}, {"actual_width_px", actual_width_}, {"actual_height_px", actual_height_},
      {"one_to_one", actual_}, {"fit", fit_}, {"thumbnail", collapsed_}, {"expanded", expanded_},
      {"mapping_matches", mapping_matches_}, {"hidden_mute", silent_},
      {"worker_ms", started_worker_}, {"write_ms", first_write_}, {"reply_ms", first_reply_},
      {"ipc_out_bytes", written_}, {"started_ms", started_ms_}, {"elapsed_ms", lifetime_.elapsed()},
      {"stage", static_cast<int>(join_.stage())}, {"closed", !viewer_}, {"idle", !cast_busy()}};
    std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
    QCoreApplication::exit(*error ? 1 : 0);
  }

  void tick() {
    @autoreleasepool {
      const auto elapsed = lifetime_.elapsed();
      if (elapsed > (first_reply_ < 0 ? 33000 : first_reply_ + 14000)) return finish("time_limit");
      if (join_.stage() == Stage::connecting || join_.stage() == Stage::pending ||
          join_.stage() == Stage::deferred || join_.stage() == Stage::approved) return;
      if (join_.stage() == Stage::ended) {
        if (viewer_ || cast_busy() || cast_playback_retiring()) return;
        const auto clear = join_.findChild<QLineEdit*>("castInvitation")->text().isEmpty() &&
                           join_.findChild<QPushButton*>("castRejoin")->isHidden();
        if (decoded_ms_ >= 0 && occluded_ && !visible_ && clear) return finish("display_occluded");
        return finish(visible_ && actual_ && fit_ && collapsed_ && expanded_ && silent_ &&
                      mapping_matches_ && clear ? "" : "view_assertions");
      }
      if (join_.stage() != Stage::watching || !viewer_) {
        if (cast_busy()) return;
        return finish("connection");
      }
      // Stage::watching follows the native decoder's first frame notification.
      if (decoded_ms_ < 0) decoded_ms_ = elapsed;
      auto* surface = viewer_->surface();
      auto* view = (__bridge NSView*)reinterpret_cast<void*>(surface->winId());
      CAMetalLayer* video = nil;
      for (CALayer* clip in view.layer.sublayers)
        for (CALayer* layer in clip.sublayers)
          if ([layer isKindOfClass:CAMetalLayer.class]) video = (CAMetalLayer*)layer;
      occluded_ = view.window && !(view.window.occlusionState & NSWindowOcclusionStateVisible);
      if (!video || !view.window || occluded_ ||
          video.drawableSize.width < 1 || video.drawableSize.height < 1) return;
      const auto pixels = video.drawableSize;
      const auto scale = view.window.backingScaleFactor;
      const auto backing = [view convertRectToBacking:view.bounds].size;
      const QSize size(qRound(backing.width), qRound(backing.height));
      const auto expected = viewer_->view_layout().for_viewport(size);
      CastViewLayout applied;
      if (auto player = chart_output.lock()) applied = player->applied_view_layout();
      if (!applied.valid() || applied != expected) return;
      const auto drawable = size.width() > 8192 || size.height() > 8192 ? applied.source : size;
      if (pixels.width != drawable.width() || pixels.height != drawable.height() ||
          !CGRectEqualToRect(video.superlayer.frame, view.layer.bounds) ||
          surface->geometry() != surface->parentWidget()->rect()) return finish("invalid_canvas");
      auto button = [this](const char* id) { return viewer_->findChild<QToolButton*>(id); };
      if (!visible_) {
        visible_ = true;
        started_ms_ = elapsed;
        handle_ = surface->winId();
      }
      if (surface->winId() != handle_) return finish("changed_native_handle");
      const auto age = elapsed - started_ms_;
      if (age < 500) return;
      silent_ = button("castMute")->isHidden();
      if (step_ != 3) {
        auto* tone = button("castToneMapping");
        headroom_ = view.window.screen.maximumExtendedDynamicRangeColorComponentValue;
        edr_ = video.wantsExtendedDynamicRangeContent;
        const bool should_map = pq_ && headroom_ <= 1.;
        mapping_matches_ = !tone->isHidden() == should_map && (!should_map || tone->isChecked()) &&
            edr_ == (pq_ && view.window.screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.);
      }
      if (step_ == 0) {
        if (!applied.fitted || !applied.contained()) return finish("initial_fit");
        canvas_ = surface->geometry();
        button("pinOneToOne")->click();
        ++step_;
      } else if (step_ == 1 && age > 1100) {
        dpr_ = scale;
        actual_width_ = applied.target.width();
        actual_height_ = applied.target.height();
        actual_ = actual_width_ == 1280. && actual_height_ == 720. && !applied.fitted &&
                  surface->geometry() == canvas_ && button("pinOneToOne")->isChecked();
        button("pinFit")->click();
        ++step_;
      } else if (step_ == 2 && age > 1700) {
        fit_ = button("pinFit")->isChecked() && applied.fitted && applied.contained() &&
               surface->geometry() == canvas_ &&
               (std::abs(applied.target.width() - size.width()) < 1e-6 ||
                std::abs(applied.target.height() - size.height()) < 1e-6);
        button("pinCollapse")->click();
        ++step_;
      } else if (step_ == 3 && age > 2200) {
        collapsed_ = viewer_->height() == 52 && surface->width() <= 38;
        button("castExpand")->click();
        ++step_;
      } else if (step_ == 4 && age > 2700) {
        expanded_ = viewer_->height() > 52 && surface->width() > 400 &&
                    surface->mapTo(viewer_.data(), QPoint()).y() >= 52;
        ++step_;
      }
    }
  }

  QTabWidget tabs_;
  CastJoin join_{tabs_, {18,18,18,18}};
  QPointer<CastViewer> viewer_;
  QElapsedTimer lifetime_;
  QTimer poll_;
  WId handle_{};
  QRect canvas_;
  int step_{};
  bool occluded_{};
  qint64 decoded_ms_{-1}, started_ms_{}, started_worker_{-1}, first_write_{-1}, first_reply_{-1}, written_{};
  double headroom_{}, dpr_{}, actual_width_{}, actual_height_{};
  bool pq_{}, visible_{}, actual_{}, fit_{}, collapsed_{}, expanded_{}, silent_{}, edr_{}, mapping_matches_{};
};
// Two independent settings windows, one host, the same address and name.
// Exercise the production join controls, media receiver and native decoder.
// Pair with tests/cast/visual.py --admission. Nothing goes to the clipboard.
class AdmissionCheck final : public QObject {
  struct Guest {
    QTabWidget tabs;
    CastJoin page{tabs, {18, 18, 18, 18}};
    QPushButton* submit = page.findChild<QPushButton*>("castSubmit");
    QPushButton* rejoin = page.findChild<QPushButton*>("castRejoin");
    QLineEdit* input = page.findChild<QLineEdit*>("castInvitation");
    QLineEdit* name = page.findChild<QLineEdit*>("castName");
    int reads{};

    void prepare(const QString& invitation) {
      tabs.addTab(&page, "Cast");
      bind_cast_join(page, silent_player);
      name->setText("synthetic");
      page.read_clipboard = [this, invitation] { ++reads; return invitation; };
      page.findChild<QPushButton*>("castPaste")->click();
    }
    bool at(Stage s) const { return page.stage() == s; }
  };

 public:
  bool start(const QString& invitation, const QString& peer) {
    const auto [canonical, ip] = parse_cast_invitation(invitation);
    if (ip.isEmpty() || peer != ip || !chart_format(canonical, "-1280x720-10-420-pq")) return false;
    qApp->installEventFilter(this);
    first_.prepare(canonical);
    second_.prepare(canonical);
    if (cast_busy() || !first_.at(Stage::ready) || !second_.at(Stage::ready)) return false;
    first_.submit->click();
    connect(&poll_, &QTimer::timeout, this, [this] { tick(); });
    elapsed_.start();
    poll_.start(20);
    return true;
  }

 private:
  bool eventFilter(QObject* object, QEvent* event) override {
    if (event->type() == QEvent::Polish || event->type() == QEvent::Show) {
      if (auto* viewer = dynamic_cast<CastViewer*>(object)) {
        viewer->setAttribute(Qt::WA_ShowWithoutActivating);
        viewer->setAttribute(Qt::WA_DontShowOnScreen);
        if (event->type() == QEvent::Show) {
          viewer_ = viewer;
          ++opened_;
        }
      }
    }
    return false;
  }

  void end(const char* error) {
    poll_.stop();
    const QJsonObject receipt{{"error", QString::fromLatin1(error)}, {"step", step_},
        {"first", int(first_.page.stage())}, {"second", int(second_.page.stage())},
        {"opened", opened_}, {"rejoin_clicks", rejoins_}, {"test_pastes", first_.reads + second_.reads},
        {"idle", !cast_busy()}, {"closed", !viewer_}, {"elapsed_ms", elapsed_.elapsed()}};
    std::puts(QJsonDocument(receipt).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
    QCoreApplication::exit(*error ? 1 : 0);
  }

  void tick() {
    if (elapsed_.elapsed() > 40000) return end("timeout");
    if (first_.reads != 1 || second_.reads != 1 || second_.name->text() != "synthetic")
      return end("unexpected_input");
    if (step_ > 1 && !first_.at(Stage::cancelled)) return end("withdrawal_invalidated");
    if (opened_ > 2 || (step_ < 4 && viewer_)) return end("unexpected_viewer");
    switch (step_) {
      case 0:
        if (!first_.at(Stage::pending)) return;
        second_.submit->click();
        break;
      case 1:
        if (!second_.at(Stage::declined)) return;
        if (!first_.at(Stage::pending)) return end("wrong_guest");
        first_.page.settings_hidden();
        break;
      case 2:
        if (cast_busy()) return;
        if (!second_.submit->isEnabled() || !second_.rejoin->isHidden()) return end("bad_retry");
        second_.submit->click();
        break;
      case 3:
      case 6:
        if (!second_.at(Stage::pending)) return;
        pending_.start();
        break;
      case 4:
      case 7:
        if (!second_.at(Stage::watching)) return;
        if (!viewer_ || pending_.elapsed() < 300 || opened_ != (step_ == 4 ? 1 : 2))
          return end("approval_not_independent");
        if (step_ == 4) viewer_->findChild<QToolButton*>("pinClose")->click();
        break;
      case 5:
        if (!second_.at(Stage::left) || cast_busy() || cast_playback_retiring()) return;
        if (viewer_ || !second_.input->text().isEmpty()) return end("uncleared_viewer");
        second_.input->setText("unsubmitted draft");
        if (second_.submit->isEnabled() || second_.rejoin->isHidden() || !second_.rejoin->isEnabled())
          return end("rejoin_not_available");
        ++rejoins_;
        second_.rejoin->click();
        if (!second_.at(Stage::connecting)) return end("rejoin_not_started");
        break;
      case 8:
        if (!second_.at(Stage::removed) || cast_busy() || cast_playback_retiring()) return;
        if (viewer_ || !second_.rejoin->isHidden() || !second_.submit->isEnabled())
          return end("removal_not_applied");
        second_.submit->click();
        break;
      case 9:
        if (!second_.at(Stage::pending)) return;
        break;
      case 10:
        if (!second_.at(Stage::ended) || cast_busy()) return;
        if (viewer_ || opened_ != 2 || !second_.rejoin->isHidden() || !second_.input->text().isEmpty())
          return end("session_not_cleared");
        return end("");
    }
    ++step_;
  }

  Guest first_, second_;
  QPointer<CastViewer> viewer_;
  QTimer poll_;
  QElapsedTimer elapsed_, pending_;
  int step_{}, rejoins_{}, opened_{};
};
}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    struct stat info{};
    char line[1100]{};
    const bool admission = argc == 3 && std::string_view(argv[2]) == "admission";
    if ((!admission && argc != 2) || fstat(STDIN_FILENO, &info) || !S_ISFIFO(info.st_mode) ||
        !std::fgets(line, sizeof(line), stdin)) return 2;
    QApplication app(argc, argv);
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    app.setQuitOnLastWindowClosed(false);
    QtUiLanguageRuntime language;
    if (app.platformName() != "cocoa" || !language.initialize(app, UiLanguage::simplified_chinese,
        [] { return UiLanguage::simplified_chinese; })) return 2;
    if (admission) {
      AdmissionCheck check;
      if (!check.start(QString::fromUtf8(line).trimmed(), app.arguments().at(1))) return 2;
      return app.exec();
    }
    Check check;
    if (!check.start(QString::fromUtf8(line).trimmed(), app.arguments().at(1))) return 2;
    return app.exec();
  }
}

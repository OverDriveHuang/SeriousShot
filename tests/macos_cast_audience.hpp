#pragma once

// Opt-in test of the real offscreen host toolbar, for tests/cast/audience.py.
// Use two independent Windows workers with the same test name and address.
// Each two-second block starts at an IDR. Media remains synthetic throughout.
#include "ui/qt/cast_host.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include <QApplication>
#include <QCryptographicHash>
#include <QPushButton>
#include <QScreen>
#include <QToolButton>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>

namespace hdrshot {
struct CastHostTestAccess {
  struct Track {
    QCryptographicHash video{QCryptographicHash::Sha256}, audio{QCryptographicHash::Sha256};
    void add(char kind, QByteArrayView header, QByteArrayView data) {
      auto& hash = kind == 'A' ? audio : video;
      hash.addData(header);
      hash.addData(data);
    }
    QJsonObject receipt() const {
      return {{"video_sha256", QString::fromLatin1(video.result().toHex())},
              {"audio_sha256", QString::fromLatin1(audio.result().toHex())}};
    }
  } first, second;
  // This adapter only accepts the offscreen plugin's synthetic handles. No
  // NSView, user windows, display enumeration or native protection are used.
  struct Windows final : QtRecordingWindowPort, QtWindowActivationPort {
    void set_window(RecordingWindowRole, QWidget*, DisplayId) override {}
    void begin_selection_handoff(QWidget&) override {}
    void end_selection_handoff(QWidget&) override {}
    bool can_exclude_border() const override { return true; }
    void activate(QWidget&) override {}
    bool register_cast_window(const CastWindowRegistration& ticket, std::function<void()>) override {
      if (QApplication::platformName() != "offscreen" || ticket.scope != 1 ||
          ticket.attempt != SessionId{1} || ticket.display != display || !ticket.generation ||
          !ticket.widget || ticket.widget->isVisible() || !ticket.native_id ||
          std::uintptr_t(ticket.widget->internalWinId()) != ticket.native_id) return false;
      auto& slot = ticket.role == CastWindowRole::bar ? bar : popup;
      if (slot) return false;
      slot = ticket;
      return true;
    }
    void unregister_cast_window(const CastWindowRegistration& ticket) override {
      auto& slot = ticket.role == CastWindowRole::bar ? bar : popup;
      if (slot == ticket) slot.reset();
    }
    bool protected_window(QWidget* widget) const {
      const auto matches = [widget](const auto& ticket) {
        return ticket && ticket->widget == widget && !widget->isVisible() &&
            ticket->native_id == std::uintptr_t(widget->internalWinId());
      };
      return matches(bar) || matches(popup);
    }
    DisplayId display{};
    std::optional<CastWindowRegistration> bar, popup;
  } windows;
  CastHost host{&windows, &windows};
  CastTransport& transport() { return host.transport_; }
  enum class Step { requests, allow_first, first_only, allow_second, both, remove_first,
                    second_only, stopping };
  Step step{Step::requests};
  QString a, b, peer;
  std::function<void()> resume;
  std::function<void(QString)> end;
  QTimer poll;
  QElapsedTimer age;
  QString protocol;

  RecordingSessionState session(ResolvedRecording mode) {
    if (!mode.selection.display.id.value) mode.selection.display.id = DisplayId{1};
    windows.display = mode.selection.display.id;
    host.protect_ = [this](QWidget* widget) { return windows.protected_window(widget); };
    RecordingSessionState state;
    state.phase = RecordingPhase::recording;
    state.audio_scope = 1;
    state.attempt = SessionId{1};
    state.first_frame = RecordingFirstFrame{mode, {}, RecordingClock::now()};
    return state;
  }

  // The shared lifecycle test injects GUI events with no worker or invitation.
  bool prepare_offline(const ResolvedRecording& mode) {
    return host.prepare_bar(session(mode), QApplication::primaryScreen(), {40, 90, 640, 360});
  }
  void offline_event(const QJsonObject& event) { host.event_from_worker(event); }

  void start(const ResolvedRecording& mode) {
    if (QApplication::platformName() != "offscreen" || mode.target != RecordingTarget::cast ||
        !mode.cast_settings || peer.isEmpty()) return end("bad_cast_mode");
    auto receiver = host.transport_.event_received;
    host.transport_.event_received = [this, receiver](const QJsonObject& event) {
      if (event["op"] == "request") {
        if (event["protocol"] != "tcp") return end("unexpected_protocol");
        protocol = event["protocol"].toString();
      }
      receiver(event);
    };
    host.ready = [this] {
      // Private pipe to seal.py only. Do not replace the user's clipboard.
      std::puts(host.invite_.toUtf8().constData());
      std::fflush(stdout);
      age.start();
      poll.start(10);
    };
    host.stop = [this](bool failed) {
      poll.stop();
      end(!failed && step == Step::stopping && !host.live() && host.source->closed() &&
          !windows.bar && !windows.popup
          ? QString{} : QStringLiteral("unexpected_toolbar_stop"));
    };
    QObject::connect(&poll, &QTimer::timeout, &host, [this] { advance(); });
    host.update_session(session(mode), QApplication::primaryScreen(), {40, 90, 640, 360});
  }

  bool click(const QString& ticket, const QString& action) {
    if (host.guests_.size() != 2 ||
        host.guests_[0].id != a || host.guests_[1].id != b ||
        std::ranges::any_of(host.guests_, [this](const auto& guest) {
          return guest.name != "synthetic" || guest.ip != peer;
        })) return false;
    // The last approval collapses the list after 1.5 s. Reopen it using the
    // same control a person would use before removing a viewer.
    if (host.page_ != 2 && host.people_->isVisible() && host.people_->isEnabled())
      host.people_->click();
    if (host.page_ != 2 || !host.popup_ || !host.popup_->isVisible()) return false;
    for (auto* button : host.popup_->findChildren<QPushButton*>()) {
      if (button->objectName() == action && button->property("ticket").toString() == ticket &&
          button->isVisible() && button->isEnabled()) {
        button->click();
        return true;
      }
    }
    return false;
  }

  void advance() {
    const auto& guests = host.guests_;
    if (guests.size() > 2 || std::ranges::any_of(guests, [this](const auto& g) {
          return g.name != "synthetic" || g.ip != peer || g.id.isEmpty();
        })) return end("unexpected_guest");
    if (age.elapsed() > 180000) return end("request_timeout");
    if (step == Step::requests) {
      if (guests.size() < 2) return;
      a = guests[0].id;
      b = guests[1].id;
      if (a == b || guests[0].watching || guests[1].watching ||
          !host.pending_->isVisible() || !click(a, "allow"))
        return end("bad_pending");
      step = Step::allow_first;
    } else if (step == Step::remove_first || step == Step::second_only) {
      if (guests.size() == 2 && step == Step::remove_first) return;
      if (guests.size() != 1 || guests[0].id != b || !guests[0].watching ||
          host.pending_->isVisible()) return end("removed_wrong_viewer");
      if (step == Step::remove_first) {
        step = Step::second_only;
        resume();
      }
    } else if (step != Step::stopping) {
      if (guests.size() != 2 || guests[0].id != a || guests[1].id != b)
        return end("changed_request");
      if (!guests[0].watching && step == Step::allow_first) return;
      if (!guests[0].watching || guests[1].watching == host.pending_->isVisible())
        return end("bad_audience");
      if (step == Step::allow_first && !guests[1].watching) {
        step = Step::first_only;
        resume();
      } else if (step == Step::allow_second && guests[1].watching) {
        step = Step::both;
        resume();
      }
    }
  }

  void next_block() {
    if (step == Step::first_only && click(b, "allow")) {
      step = Step::allow_second;
    } else if (step == Step::both && click(a, "remove")) {
      step = Step::remove_first;
    } else if (step == Step::second_only) {
      auto* stop = host.findChild<QToolButton*>("castStop");
      if (!stop || !stop->isEnabled() || !stop->isVisible()) return end("missing_stop");
      step = Step::stopping;
      stop->click();
    } else end("toolbar_action");
  }
};
}  // namespace hdrshot

#include "platform/qt/cast_transport.hpp"
#include "ui/qt/cast_join.hpp"
#include "ui/qt/cast_viewer.hpp"

#include <atomic>
#include <mutex>
#include <utility>

namespace hdrshot {
namespace {
using Stage = CastJoin::Stage;

int retiring{};

// A worker may still hold a native target after the transport exits or the
// settings page is destroyed. Keep both objects on the GUI thread, independent
// of that page. deleteLater also handles a synchronous release in closeEvent.
class RetiringViewer final : public QObject {
 public:
  RetiringViewer(std::unique_ptr<CastViewer> viewer, std::unique_ptr<CastPlayer> player)
      : viewer_(std::move(viewer)), player_(std::move(player)) { ++retiring; }
  ~RetiringViewer() override {
    player_.reset();
    viewer_.reset();
    --retiring;
  }

  void seal() {
    if (!player_) return complete(released);
    player_->retire([this, done = std::make_shared<std::atomic_bool>(false)] {
      if (!done->exchange(true)) complete(released);
    });
  }

  void hide() {
    viewer_->setEnabled(false);
    viewer_->hide();
    complete(hidden);
  }

 private:
  static constexpr unsigned released = 1, hidden = 2;
  void complete(unsigned step) {
    // A synchronous release must keep the surface alive through channel stop.
    if ((completed_.fetch_or(step) | step) == (released | hidden)) deleteLater();
  }

  std::unique_ptr<CastViewer> viewer_;
  std::unique_ptr<CastPlayer> player_;
  std::atomic_uint completed_{};
};

class Receiver final : public QObject {
  // A decoder may finish off-thread, even during destruction. Hold the lock
  // just while posting to a live receiver. Only the GUI thread changes owner
  // and it invalidates this ticket before touching either the player or UI.
  struct Ticket {
    std::mutex lock;
    Receiver* owner{};
    quint64 generation{};
  };

 public:
  Receiver(CastJoin& page, decltype(&make_cast_player) factory, CastConnect start)
      : QObject(&page), page_(page), make_player_(factory) {
    first_.setSingleShot(true);
    first_.setTimerType(Qt::PreciseTimer);
    connect(&first_, &QTimer::timeout, this, [this] { end(Stage::unsupported); });
    feedback_.setTimerType(Qt::PreciseTimer);
    connect(&feedback_, &QTimer::timeout, this, [this] {
      if (player_ && channel_) channel_->playback(player_->playback_stats());
    });
    page.parse_invitation = parse_cast_invitation;
    page.request = [this, start = std::move(start)](QString invite, QString name) {
      auto& channel = attempt();
      if (start) start(channel, std::move(invite), std::move(name));
      else channel.join(std::move(invite), std::move(name));
    };
    page.cancel = [this] { reset(); };
    page.focus_viewer = [this] {
      if (viewer_ && page_.stage() == Stage::watching) viewer_->focus_viewer();
    };
  }

  ~Receiver() override { reset(); }

 private:
  CastTransport& attempt() {
    reset();
    ticket_ = std::make_shared<Ticket>();
    ticket_->owner = this;
    channel_ = new CastTransport(this);
    channel_->set_diagnostics(page_.diagnostics());
    channel_->event_received = [ticket = ticket_](const auto& event) {
      if (ticket->owner) ticket->owner->dispatch(event);
    };
    channel_->packet_received = [ticket = ticket_](CastPacket packet) {
      if (ticket->owner) ticket->owner->deliver(std::move(packet));
    };
    return *channel_;
  }

  void reset() {
    if (ticket_) {
      auto retired = std::move(ticket_);
      std::lock_guard lock(retired->lock);
      retired->owner = nullptr;
    }
    first_.stop();
    feedback_.stop();
    if (viewer_) {
      viewer_->view_layout_changed = {};
      viewer_->set_viewport_query({});
    }
    auto* channel = std::exchange(channel_, nullptr);
    auto* retired = viewer_ ? new RetiringViewer(std::move(viewer_), std::move(player_)) : nullptr;
    state_ = {};
    start_pts_ = -1;
    muted_ = false;
    if (retired) retired->seal();
    if (channel) {
      channel->stop();
      channel->deleteLater();
    }
    if (retired) retired->hide();
  }

  void end(Stage stage) {
    reset();
    page_.display(stage);
  }

  void dispatch(const QJsonObject& message) {
    const auto op = message["op"].toString();
    if (op == "waiting" || op == "pending") return page_.display(Stage::pending);
    if (op == "deferred") return page_.display(Stage::deferred);
    if (op == "approved" && !viewer_) return open(message["media"].toObject());
    if (op == "audio" || op == "paused" || op == "resumed")
      return update(message["reason"].toString(), false);
    if (op != "end") return;
    const auto reason = message["reason"].toString();
    if (reason == "stopped") return end(Stage::ended);
    if (reason == "identity") return end(Stage::identity);
    if (reason == "mismatch") return end(Stage::wrong_key);
    if (reason == "incompatible") return end(Stage::incompatible);
    if (reason == "removed") return end(Stage::removed);
    if (reason == "denied") return end(Stage::declined);
    // The host also reports a video handshake / first receipt timeout after
    // consent. Only an unanswered application belongs to the expiry screen.
    if (reason == "timeout" && !player_) return end(Stage::expired);
    if (reason == "unsupported") return end(Stage::unsupported);
    end(player_ ? Stage::interrupted : Stage::unreachable);
  }

  void deliver(CastPacket packet) {
    if (!player_ || state_.suspended || packet.generation != state_.generation) return;
    if (packet.kind == 'A') {
      if (!state_.audio || packet.audio_revision != state_.audio_revision ||
          packet.pts_us < state_.audio_pts_us ||
          (channel_->dynamic() && (start_pts_ < 0 || packet.pts_us < start_pts_))) return;
      player_->audio(packet.pts_us, std::move(packet.data));
    } else if (!packet.audio_revision && (packet.kind == 'I' || packet.kind == 'V')) {
      if (start_pts_ < 0) {
        if (packet.kind != 'I') return;
        start_pts_ = packet.pts_us;
      }
      player_->video(packet.pts_us, packet.kind == 'I', std::move(packet.data));
    }
  }

  void sync_mute() {
    player_->mute(muted_ || !state_.audio || state_.suspended);
  }

  void update(const QString& reason, bool initial) {
    const auto next = channel_->playback_state();
    const bool restart = initial || state_.generation != next.generation;
    if (restart) {
      std::lock_guard lock(ticket_->lock);
      ticket_->generation = next.generation;
    }
    if (!player_ || (channel_->dynamic() && !player_->set_playback_state(next)))
      return end(Stage::unsupported);
    state_ = next;
    sync_mute();
    viewer_->set_has_audio(state_.audio);
    if (!restart) return;
    start_pts_ = -1;
    // A mix change cannot extend the first-picture deadline. Every new
    // generation, even an in-place resync, must actually produce a picture.
    if (state_.suspended) first_.stop();
    else first_.start(12000);
    const auto cause = viewer_->set_suspended(state_.suspended, reason);
    page_.set_suspended(state_.suspended, reason == "bandwidth" ? QString{} : cause);
  }

  void first_frame(quint64 generation) {
    if (state_.suspended || state_.generation != generation || start_pts_ < 0) return;
    first_.stop();
    if (page_.stage() != Stage::approved) return;
    page_.display(Stage::watching);
    if (viewer_ && page_.stage() == Stage::watching) viewer_->focus_viewer();
  }

  CastPlaybackEvents callbacks() {
    auto later = [ticket = ticket_](auto fn) {
      std::lock_guard lock(ticket->lock);
      if (!ticket->owner) return;
      QMetaObject::invokeMethod(ticket->owner, [ticket, generation = ticket->generation, fn] {
        if (auto* owner = ticket->owner; owner && owner->state_.generation == generation)
          fn(*owner);
      }, Qt::QueuedConnection);
    };
    auto first = [later](quint64 generation) {
      later([generation](Receiver& r) { r.first_frame(generation); });
    };
    auto fail = [later](quint64 generation) {
      later([generation](Receiver& r) {
        if (generation == r.state_.generation) r.end(Stage::unsupported);
      });
    };
    return {[first] { first(0); }, [fail] { fail(0); },
            [later](bool enabled) {
              later([enabled](Receiver& r) { r.viewer_->set_can_map(enabled); });
            }, first, fail, channel_->trace()};
  }

  void open(const QJsonObject& m) {
    state_ = channel_->playback_state();
    ticket_->generation = state_.generation;
    CastMedia media{{m["width"].toInt(), m["height"].toInt()}, m["bits"].toInt(),
                    m["chroma"].toInt(), m["color"].toString(), state_.audio,
                    m["audio"].toBool(), channel_->dynamic(), channel_->moonlight()};
    if (media.size.isEmpty() || media.size.width() > 16384 || media.size.height() > 16384)
      return end(Stage::unsupported);
    if (media.moonlight && (!media.dynamic || !media.audio_capable || media.chroma != 420 ||
        ((media.size.width() | media.size.height()) & 1) ||
        !((media.bits == 8 && media.color == "709") || (media.bits == 10 && media.color == "pq"))))
      return end(Stage::incompatible);
    page_.display(Stage::approved);
    viewer_ = std::make_unique<CastViewer>(media.size, media.audio, false);
    viewer_->leave = [ticket = ticket_] {
      if (ticket->owner) ticket->owner->end(Stage::left);
    };
    viewer_->mute_changed = [ticket = ticket_](bool muted) {
      if (auto* r = ticket->owner; r && r->player_) {
        r->muted_ = muted;
        r->sync_mute();
      }
    };
    viewer_->mapping_changed = [ticket = ticket_](bool enabled) {
      if (auto* r = ticket->owner; r && r->player_) r->player_->mapping(enabled);
    };
    player_ = make_player_(viewer_->surface(), media, callbacks());
    if (!player_) return end(Stage::unsupported);
    viewer_->set_viewport_query([ticket = ticket_] {
      if (auto* r = ticket->owner; r && r->player_) return r->player_->native_viewport();
      return QSize{};
    });
    viewer_->view_layout_changed = [ticket = ticket_](const CastViewLayout& layout) {
      if (auto* r = ticket->owner; r && r->player_) r->player_->set_view_layout(layout);
    };
    // A hidden viewer has already resolved its first layout. Showing it requires
    // a real first picture, so the renderer cannot wait for a resize or expose.
    player_->set_view_layout(viewer_->view_layout());
    // A paused player continues reporting the new empty generation. Control
    // heartbeats alone do not qualify it for recovery.
    if (media.dynamic) feedback_.start(250);
    update({}, true);
  }

  CastJoin& page_;
  decltype(&make_cast_player) make_player_;
  CastTransport* channel_{};
  std::shared_ptr<Ticket> ticket_;
  std::unique_ptr<CastViewer> viewer_;
  std::unique_ptr<CastPlayer> player_;
  CastPlaybackState state_;
  QTimer first_, feedback_;
  qint64 start_pts_{-1};
  bool muted_{};
};
}  // namespace

bool cast_playback_retiring() { return retiring != 0; }
void bind_cast_join(CastJoin& join, decltype(&make_cast_player) factory, CastConnect start) {
  new Receiver(join, factory, std::move(start));
}
}  // namespace hdrshot

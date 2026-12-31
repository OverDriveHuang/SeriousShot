#pragma once

#include "platform/qt/cast_transport.hpp"
#include "ui/qt/cast_join.hpp"
#include "ui/qt/cast_player.hpp"
#include "ui/qt/recording_overlay.hpp"

#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace hdrshot {

// Owned by the GUI shell, destroyed before its overlay. Only the returned
// interruption handler may run on a native notification thread.
class QtRecordingLifecycle final : public QObject {
 public:
  explicit QtRecordingLifecycle(RecordingOverlay& recording) : recording_(recording) {
    dispatch_->owner = this;
  }
  ~QtRecordingLifecycle() override {
    const std::lock_guard lock(dispatch_->mutex);
    dispatch_->owner = nullptr;
  }

  [[nodiscard]] std::function<void(RecordingClock::time_point)> interruption_handler() const {
    return [weak = std::weak_ptr{dispatch_}, route = recording_.interrupt_route()](auto at) {
      const auto state = weak.lock();
      if (!state) return;
      const auto scope = route->interrupt(at);
      if (!scope) return;
      // Serialize posting against destruction. A late notification neither
      // reads a widget nor looks up the scope of a later session.
      const std::lock_guard lock(state->mutex);
      if (!state->owner) return;
      QMetaObject::invokeMethod(state->owner, [weak, scope, at] {
        // Only the GUI thread reads the owner here or clears it on teardown.
        if (const auto active = weak.lock(); active && active->owner)
          active->owner->recording_.interrupt(scope, at, RecordingStopReason::interrupted);
      }, Qt::QueuedConnection);
    };
  }

  [[nodiscard]] bool blocks_restart() const {
    return quitting_ || recording_.busy() || cast_busy() || cast_playback_retiring();
  }

  // A modal confirmation can dispatch events. Recheck before acknowledging
  // a synchronous restart or update. A normal user quit may drain active work.
  [[nodiscard]] bool confirm_exit(bool require_idle, const std::function<bool()>& confirm) const {
    if (quitting_ || (require_idle && blocks_restart()) || !confirm()) return false;
    return !quitting_ && (!require_idle || !blocks_restart());
  }

  void quit(CastJoin* join, RecordingClock::time_point at, std::function<void()> ready) {
    if (quitting_) return;
    quitting_ = true;
    if (join) {
      join->request = {};
      if (auto cancel = std::exchange(join->cancel, {})) cancel();
    }
    recording_.quit(at, [guard = QPointer(this), ready = std::move(ready)]() mutable {
      if (guard) guard->finish_after_playback(std::move(ready));
    });
  }

 private:
  struct Dispatch {
    std::mutex mutex;
    QtRecordingLifecycle* owner{};
  };

  void finish_after_playback(std::function<void()> ready) {
    if (!cast_busy() && !cast_playback_retiring()) {
      if (ready) ready();
      return;
    }
    QTimer::singleShot(25, this, [this, ready = std::move(ready)]() mutable {
      finish_after_playback(std::move(ready));
    });
  }

  RecordingOverlay& recording_;
  const std::shared_ptr<Dispatch> dispatch_{std::make_shared<Dispatch>()};
  bool quitting_{};
};

}  // namespace hdrshot

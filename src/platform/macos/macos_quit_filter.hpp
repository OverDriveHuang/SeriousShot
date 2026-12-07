#pragma once

#include <QCoreApplication>
#include <QEvent>
#include <QMetaObject>

#include <functional>
#include <utility>

namespace hdrshot {

class MacQuitFilter final : public QObject {
 public:
  explicit MacQuitFilter(std::function<void()> request_shutdown)
      : request_shutdown_(std::move(request_shutdown)) {}

  void queue_exit() {
    if (exit_queued_) return;
    exit_queued_ = true;
    // Cocoa implements quit() as another native termination request. Let the
    // current request return, then exit the Qt loop without reentering AppKit.
    QMetaObject::invokeMethod(this, [] { QCoreApplication::exit(0); }, Qt::QueuedConnection);
  }

 private:
  bool eventFilter(QObject*, QEvent* event) override {
    if (event->type() != QEvent::Quit) return false;
    if (!exit_queued_) request_shutdown_();
    return true;
  }

  std::function<void()> request_shutdown_;
  bool exit_queued_{};
};

} // namespace hdrshot

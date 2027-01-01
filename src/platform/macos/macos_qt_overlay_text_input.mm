#include "platform/macos/macos_qt_overlay_text_input.hpp"
#include "platform/macos/macos_qt_nonactivating_window.hpp"

#import <AppKit/AppKit.h>

#include <QApplication>
#include <QDeadlineTimer>
#include <QPointer>
#include <QTimer>
#include <QVariant>
#include <QWidget>

namespace hdrshot {
namespace {
NSView* qt_view(WId id) {
  return (__bridge NSView*)reinterpret_cast<void*>(id);
}

bool overlay_has_key_window() {
  auto* key = NSApp.keyWindow;
  if (!key || NSApp.modalWindow || QApplication::activeModalWidget()) return false;
  for (auto* host : QApplication::topLevelWidgets()) {
    if (host->isVisible() && host->property("seriousshotCaptureOverlay").toBool() &&
        qt_view(host->internalWinId()).window == key) return true;
  }
  return false;
}

void return_foreground(NSRunningApplication* previous) {
  if (!previous || previous.terminated ||
      ![NSWorkspace.sharedWorkspace.frontmostApplication isEqual:NSRunningApplication.currentApplication])
    return;
  [NSApp yieldActivationToApplication:previous];
  [previous activateFromApplication:NSRunningApplication.currentApplication options:0];
}
}  // namespace

struct MacQtOverlayTextInput::Impl : std::enable_shared_from_this<Impl> {
  NSRunningApplication* previous{nil};
  id observer{nil};
  bool pending{};
  bool finished{};
  QDeadlineTimer expiry;
  // At most one cancelled session may still be awaiting an AppKit reply.
  // The timer holds only this short-lived state, never the host or its panel.
  inline static std::weak_ptr<Impl> late_return;

  ~Impl() { forget(); }

  void forget() {
    pending = false;
    if (observer) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:observer];
    observer = nil;
    previous = nil;
  }

  void activation_changed(NSRunningApplication* active) {
    const bool ours = [active isEqual:NSRunningApplication.currentApplication];
    pending = false;
    if (!finished) {
      if (!ours) forget();
      return;
    }
    auto* target = previous;
    forget();
    if (!ours || late_return.lock().get() != this || expiry.hasExpired() ||
        QCoreApplication::closingDown() || NSApp.keyWindow || NSApp.mainWindow ||
        NSApp.modalWindow || QApplication::activeModalWidget() || QApplication::activePopupWidget())
      return;
    late_return.reset();
    return_foreground(target);
  }

  void await_late_activation() {
    constexpr int lifetime_ms = 300;
    auto state = shared_from_this();
    late_return = state;
    expiry = QDeadlineTimer(lifetime_ms, Qt::PreciseTimer);
    QTimer::singleShot(lifetime_ms, Qt::PreciseTimer, qApp, [state] { state->forget(); });
  }

  bool request_foreground(bool focusing_field) {
    auto* front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!front) return false;
    if ([front isEqual:NSRunningApplication.currentApplication]) {
      pending = false;
      return true;
    }
    // Press and field creation can occur in the same turn of the run loop.
    // The initial activation may still be in progress when the field gains focus.
    if (focusing_field && pending && [front isEqual:previous]) return true;
    if (![front isEqual:previous]) {
      forget();
      previous = front;
      const auto weak = weak_from_this();
      // A nonactivating panel can remain key across changes of the frontmost
      // application. Once the user switches away, never restore the old app.
      observer = [NSWorkspace.sharedWorkspace.notificationCenter
          addObserverForName:NSWorkspaceDidActivateApplicationNotification object:nil
          queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* notification) {
        auto self = weak.lock();
        NSRunningApplication* active = notification.userInfo[NSWorkspaceApplicationKey];
        if (self && self->previous == front && active) self->activation_changed(active);
      }];
    }
    // NSApp.active can already be YES while another app still owns text
    // input. Recheck actual ownership on each explicit request and at exit.
    pending = true;
    [NSApp activateIgnoringOtherApps:YES];
    auto* actual = NSWorkspace.sharedWorkspace.frontmostApplication;
    if ([actual isEqual:NSRunningApplication.currentApplication]) {
      pending = false;
      return true;
    }
    // A pending or denied request can leave the previous app in front. Keep
    // the existing nonactivating input path, but never follow a third app.
    return [actual isEqual:previous];
  }
};

MacQtOverlayTextInput::MacQtOverlayTextInput() : impl_(std::make_shared<Impl>()) {
  if (auto prior = Impl::late_return.lock()) prior->forget();
  Impl::late_return.reset();
}
MacQtOverlayTextInput::~MacQtOverlayTextInput() = default;

void MacQtOverlayTextInput::prepare(QWidget& host, MacQtNonactivatingWindow& panel) {
  auto state = impl_;
  if (state->finished || !host.isVisible() || !panel.owns(host) || NSApp.modalWindow ||
      QApplication::activeModalWidget()) return;
  auto* window = qt_view(host.internalWinId()).window;
  if (!window.visible || !window.canBecomeKeyWindow) return;
  const QPointer<QWidget> guard(&host);
  const QPointer<QWidget> focus(host.focusWidget());
  if (!state->request_foreground(focus && focus->testAttribute(Qt::WA_InputMethodEnabled)) ||
      state->finished || !guard || !guard->isVisible() ||
      !window.visible || NSApp.modalWindow || QApplication::activeModalWidget()) return;
  if (!window.keyWindow || NSApp.keyWindow != window ||
      QGuiApplication::focusWindow() != host.windowHandle()) panel.focus(host);
  if (state->finished || !guard || !window.keyWindow || !focus || !focus->isVisible() ||
      !focus->testAttribute(Qt::WA_InputMethodEnabled)) return;
  // Qt already maps the editor caret into host coordinates. A child NSView
  // would add the editor offset a second time and disappear on edit teardown.
  // Keep the persistent host as Cocoa's client and the line edit as Qt focus.
  auto* client = qt_view(host.internalWinId());
  if (client.window == window && window.firstResponder != client)
    [window makeFirstResponder:client];
  if (!state->finished && focus && focus->isVisible() && window.keyWindow && !focus->hasFocus())
    focus->setFocus(Qt::OtherFocusReason);
}

void MacQtOverlayTextInput::finish(bool handoff_to_analyzer) {
  auto state = impl_;
  if (state->finished) return;
  state->finished = true;
  auto* previous = state->previous;
  const bool restore = !handoff_to_analyzer && previous && !previous.terminated &&
                       overlay_has_key_window();
  // Escape can close the last panel before the activation request completes.
  // Keep the existing notification subscription only for that outstanding
  // request. Never schedule an unconditional delayed application switch.
  if (restore && state->pending &&
      [NSWorkspace.sharedWorkspace.frontmostApplication isEqual:previous]) {
    state->await_late_activation();
    return;
  }
  state->forget();
  if (restore) return_foreground(previous);
}
}  // namespace hdrshot

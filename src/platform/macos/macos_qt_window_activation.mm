#include "platform/macos/macos_qt_window_activation.hpp"
#include "platform/macos/macos_qt_nonactivating_window.hpp"
#include "platform/macos/macos_recording_port.hpp"
#import <AppKit/AppKit.h>
#import <os/log.h>
#import <CoreGraphics/CoreGraphics.h>

#include <QEvent>
#include <QGuiApplication>
#include <QPlatformSurfaceEvent>
#include <QScreen>
#include <QWindow>
#include <QTimer>
#include <algorithm>
#include <array>
#include <utility>
namespace hdrshot {
void MacQtWindowActivation::activate(QWidget& window) {
  window.showNormal();
  NSView* view = (__bridge NSView*)(reinterpret_cast<void*>(window.winId()));
  NSWindow* native = view.window;
  if (native != nil) {
    native.hidesOnDeactivate = NO;
    native.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
        NSWindowCollectionBehaviorFullScreenAuxiliary;
    if (native.miniaturized) [native deminiaturize:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [native makeKeyAndOrderFront:nil];
  }
  window.raise();
  window.activateWindow();
}

MacQtSettingsWindowActivation::MacQtSettingsWindowActivation() = default;
MacQtSettingsWindowActivation::~MacQtSettingsWindowActivation() = default;

void MacQtSettingsWindowActivation::activate(QWidget& window) {
  if (QGuiApplication::platformName() != QStringLiteral("cocoa")) {
    QtDefaultWindowActivation{}.activate(window);
    return;
  }

  window.setAttribute(Qt::WA_ShowWithoutActivating);
  if (!panel_ || !panel_->owns(window)) {
    panel_ = std::make_unique<MacQtNonactivatingWindow>(window,
        MacQtNonactivatingWindow::Role::settings);
  }
  if (!panel_->owns(window)) {
    MacQtWindowActivation{}.activate(window);
    return;
  }
  window.showNormal();
  panel_->focus(window);
}

std::function<void()> MacQtSettingsWindowActivation::suspend_for_menu() {
  return panel_ ? panel_->suspend_key_responder() : std::function<void()>{};
}

void MacQtSettingsWindowActivation::detach() {
  panel_.reset();
}

namespace {
NSView* native_view(QWidget& widget) {
  return (__bridge NSView*)(reinterpret_cast<void*>(widget.winId()));
}

}  // namespace

MacQtRecordingWindowActivation::MacQtRecordingWindowActivation() {
  // AppKit can activate the app after Qt handles the mouse-down on Stop.
  // Return input once that mouse gesture has ended, without keeping the
  // stop window up until mouse-up or changing the recording cutoff.
  mouse_stop_focus_.setInterval(10);
  QObject::connect(&mouse_stop_focus_, &QTimer::timeout, &mouse_stop_focus_, [this] {
    if (mouse_stop_wait_.hasExpired(1000)) {
      mouse_stop_focus_.stop();
      return;
    }
    if (desktop_focus() != NSProcessInfo.processInfo.processIdentifier || (NSEvent.pressedMouseButtons & 1u))
      return;
    mouse_stop_focus_.stop();
    const auto key = NSApp.keyWindow;
    if (!key || owns_native_key_window() || (settings_ && native_view(*settings_).window == key))
      yield_to_previous_application();
  });
}

MacQtRecordingWindowActivation::~MacQtRecordingWindowActivation() {
  watch_outside_menu_clicks({});
}

int MacQtRecordingWindowActivation::desktop_focus() const {
  return NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
}

MacQtRecordingWindowActivation::Panel* MacQtRecordingWindowActivation::find_panel(QWidget& widget) {
  const auto existing = std::ranges::find_if(panels_, [&widget](const Panel& panel) {
    return panel.widget == &widget;
  });
  return existing == panels_.end() ? nullptr : &*existing;
}

void MacQtRecordingWindowActivation::prepare_overlay(QWidget& window) {
  prepare_window(window, !window.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
}

void MacQtRecordingWindowActivation::prepare_recording_toolbar(QWidget& window) {
  // Setting ignoresMouseEvents, even to NO, disables AppKit's automatic
  // per-pixel hit testing for the lifetime of this panel.
  prepare_window(window, true, MouseHitTest::visible_pixels);
}

void MacQtRecordingWindowActivation::prepare_recording_stop(QWidget& window) {
  // The pointer-only Stop window receives the press. Disabling key focus
  // does not prevent AppKit from activating the application on that click.
  prepare_window(window, true);
}

void MacQtRecordingWindowActivation::watch_outside_menu_clicks(std::function<void()> dismiss) {
  if (remove_outside_click_monitor_) {
    remove_outside_click_monitor_();
    remove_outside_click_monitor_ = {};
  }
  if (!dismiss || QGuiApplication::platformName() != QStringLiteral("cocoa")) return;

  // A nonactivating panel may receive no deactivation when the user clicks the
  // already-frontmost app. AppKit observes that mouse-down without consuming it.
  const auto clicks = NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown | NSEventMaskOtherMouseDown;
  id monitor = [NSEvent addGlobalMonitorForEventsMatchingMask:clicks handler:^(NSEvent*) {
    dismiss();
  }];
  if (monitor) remove_outside_click_monitor_ = [monitor] { [NSEvent removeMonitor:monitor]; };
}

void MacQtRecordingWindowActivation::prepare_window(QWidget& window, bool use_panel, MouseHitTest hit_test) {
  std::erase_if(panels_, [](const Panel& panel) { return panel.widget.isNull(); });
  auto* attached = find_panel(window);
  if (!attached) {
    panels_.push_back({&window, {}});
    attached = &panels_.back();
  }
  if (attached->window && !attached->window->owns(window)) attached->window.reset();
  if (!attached->window && use_panel)
    attached->window = std::make_unique<MacQtNonactivatingWindow>(window);
  auto* native = native_view(window).window;
  native.hidesOnDeactivate = NO;
  if (hit_test == MouseHitTest::window_flags && attached->window && attached->window->owns(window))
    native.ignoresMouseEvents = window.windowFlags().testFlag(Qt::WindowTransparentForInput);
}

void MacQtRecordingWindowActivation::set_recording_border_geometry(QWidget& border, const QRect& geometry) {
  border.setGeometry(geometry);
  // Exclusion registration orders the hidden Cocoa window on screen before
  // QWidget's first show. At that point Qt may still have a 640x480 QWindow.
  if (auto* handle = border.windowHandle(); handle && handle->geometry() != geometry)
    handle->setGeometry(geometry);
}

void MacQtRecordingWindowActivation::set_overlay_geometry(QWidget& window, const QRect& geometry) {
  if (auto* attached = find_panel(window); attached && attached->window)
    attached->window->place(window, geometry);
  else
    window.setGeometry(geometry);
}

void MacQtRecordingWindowActivation::remember_desktop_focus(std::optional<int> menu_focus) {
  mouse_stop_focus_.stop();
  previous_foreground_pid_ = menu_focus ? *menu_focus : desktop_focus();
}

void MacQtRecordingWindowActivation::remember_other_application(int pid) {
  if (pid && pid != NSProcessInfo.processInfo.processIdentifier) previous_foreground_pid_ = pid;
}

bool MacQtRecordingWindowActivation::owns_native_key_window() const {
  const auto key = NSApp.keyWindow;
  return key && std::ranges::any_of(panels_, [&](const auto& panel) {
    return panel.widget && panel.widget->isVisible() && native_view(*panel.widget).window == key;
  });
}

void MacQtRecordingWindowActivation::release_overlay_input(bool explicit_stop) {
  if (!previous_foreground_pid_ || previous_foreground_pid_ == NSProcessInfo.processInfo.processIdentifier) return;
  if (explicit_stop) {
    mouse_stop_wait_.start();
    mouse_stop_focus_.start();
  } else if (desktop_focus() == NSProcessInfo.processInfo.processIdentifier && owns_native_key_window()) {
    yield_to_previous_application();
  }
}

void MacQtRecordingWindowActivation::yield_to_previous_application() {
  NSRunningApplication* previous =
      [NSRunningApplication runningApplicationWithProcessIdentifier:previous_foreground_pid_];
  if (previous && !previous.terminated) {
    [NSApp yieldActivationToApplication:previous];
    [previous activateFromApplication:NSRunningApplication.currentApplication options:0];
  }
}

void MacQtRecordingWindowActivation::activate(QWidget& window) {
  if (auto* attached = find_panel(window); attached && attached->window && attached->window->owns(window)) {
    attached->window->focus(window);
  } else {
    window.activateWindow();
  }
}
namespace {
constexpr NSWindowCollectionBehavior recording_behavior_groups =
    NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorMoveToActiveSpace |
    NSWindowCollectionBehaviorFullScreenPrimary | NSWindowCollectionBehaviorFullScreenAuxiliary |
    NSWindowCollectionBehaviorFullScreenNone | NSWindowCollectionBehaviorManaged |
    NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorStationary |
    NSWindowCollectionBehaviorPrimary | NSWindowCollectionBehaviorAuxiliary |
    NSWindowCollectionBehaviorCanJoinAllApplications;

constexpr NSWindowCollectionBehavior recording_behavior =
    NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
    NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorCanJoinAllApplications;

NSWindow* current_window(QWidget& widget) {
  const auto handle = widget.internalWinId();
  if (!handle) return nil;
  return ((__bridge NSView*)(reinterpret_cast<void*>(handle))).window;
}
}  // namespace

class MacQtRecordingWindows::Tracker final : public QObject {
 public:
  Tracker(MacRecordingWindowExclusions& exclusions,
          std::function<void(RecordingClock::time_point)> border_lost)
      : exclusions_(exclusions), border_lost_(std::move(border_lost)) {
    identity_check_.setInterval(33);
    connect(&identity_check_, &QTimer::timeout, this, [this] { check_identities(); });
    connect(qApp, &QGuiApplication::primaryScreenChanged, this, [this] {
      update_border_level(windows_[static_cast<std::size_t>(RecordingWindowRole::border)]);
    });
  }

  ~Tracker() override {
    if (attempt_) drain(attempt_->id, attempt_->generation);
    for (auto& entry : windows_) reset(entry);
    exclusions_.set_available_windows({});
    if (handoff_) handoff_.ignoresMouseEvents = prior_mouse_passthrough_;
  }

  void set(RecordingWindowRole role, QWidget* widget, DisplayId display) {
    auto& entry = windows_[static_cast<std::size_t>(role)];
    if (entry.widget != widget || entry.display != display) {
      if (attempt_) {
        retain_during_attempt(entry.native);
      }
      reset(entry);
      entry.widget = widget;
      entry.display = display;
      if (widget) widget->installEventFilter(this);
    }
    check_identities();
    if (widget && !identity_check_.isActive()) identity_check_.start();
    if (!attempt_ && std::ranges::none_of(windows_, [](const auto& item) { return !!item.widget; }))
      identity_check_.stop();
  }

  void begin_handoff(QWidget& widget) {
    handoff_widget_ = &widget;
    if (auto* native = current_window(widget)) use_for_handoff(native);
  }

  void end_handoff(QWidget& widget) {
    if (handoff_widget_ != &widget) return;
    if (auto* native = handoff_; native && native.windowNumber == handoff_number_)
      native.ignoresMouseEvents = prior_mouse_passthrough_;
    handoff_widget_.clear();
    handoff_ = nil;
    handoff_number_ = 0;
  }

  std::optional<RecordingProtectionGeneration> prepare(SessionId id, DisplayId display) {
    if (attempt_) return std::nullopt;
    std::vector<MacRecordingWindowIdentity> identities;
    for (std::size_t i = 0; i < windows_.size(); ++i) {
      auto& entry = windows_[i];
      const auto role = static_cast<RecordingWindowRole>(i);
      if (entry.display != display || !entry.widget) continue;
      refresh(role, entry);
      if (entry.native && !entry.widget->isVisible()) prime(entry, role);
      entry.number = window_number(entry.native);
      const bool lost_handoff = role == RecordingWindowRole::selection && handoff_widget_ == entry.widget &&
          handoff_number_ > 0 && (entry.native != handoff_ || entry.number != handoff_number_);
      if (!entry.number || entry.unavailable || current_window(*entry.widget) != entry.native || lost_handoff) {
        os_log_error(OS_LOG_DEFAULT, "SeriousShot recording window role %zu could not be registered", i);
        continue;
      }
      identities.push_back(identity(entry));
    }
    if (const auto generation = exclusions_.prepare(id, display, identities)) {
      attempt_ = Attempt{id, *generation, display, exclusions_.protection(id)};
      identity_check_.start();
      return generation;
    }
    discard_masks();
    return std::nullopt;
  }

  void drain(SessionId id, RecordingProtectionGeneration generation) {
    if (!attempt_ || attempt_->id != id || attempt_->generation != generation) return;
    identity_check_.stop();
    attempt_.reset();
    exclusions_.drain(id, generation);
    discard_masks();
    retired_windows_ = nil;
    check_identities();
  }

 private:
  struct MaskedWindow {
    NSWindow* native;
    CGFloat alpha;
    std::optional<BOOL> prior_mouse_override;
  };

  struct Entry {
    QPointer<QWidget> widget;
    QPointer<QWindow> window_handle;
    DisplayId display;
    NSWindow* native = nil;
    id close_observer = nil;
    NSWindowCollectionBehavior prior{};
    std::uint32_t number{};
    std::optional<NSInteger> prior_border_level;
    bool changed_behavior{};
    bool unavailable{};
  };

  struct Attempt {
    SessionId id;
    RecordingProtectionGeneration generation;
    DisplayId display;
    std::shared_ptr<const MacRecordingWindowProtection> protection;
  };

  static std::uint32_t window_number(NSWindow* native) {
    return native.windowNumber > 0 ? static_cast<std::uint32_t>(native.windowNumber) : 0;
  }

  static MacRecordingWindowIdentity identity(const Entry& entry) {
    return {entry.display, entry.number, reinterpret_cast<std::uintptr_t>((__bridge void*)entry.native)};
  }

  static void update_border_level(Entry& entry) {
    if (!entry.prior_border_level || !entry.native || !entry.widget || !entry.window_handle) return;
    auto* screen = entry.window_handle->screen();
    const auto painted_top = entry.widget->property(recording_border_painted_top_property);
    auto desired = *entry.prior_border_level;
    const auto passive = Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput;
    if (screen && painted_top.isValid() && entry.widget->windowFlags().testFlags(passive)) {
      const auto desktop = screen->geometry();
      double top_band = screen->availableGeometry().top() - desktop.top();
      if (screen == QGuiApplication::primaryScreen()) {
        // A hidden menu may temporarily have no reserved space on the main
        // display. Its status bar and safe area still describe the top band.
        top_band = std::max({top_band, NSStatusBar.systemStatusBar.thickness,
                             NSScreen.screens.firstObject.safeAreaInsets.top});
      }
      if (painted_top.toDouble() * desktop.height() < top_band) {
        // The ordinary menu strip can cover the first painted row even
        // though the border's native frame and capture exclusion are correct.
        desired = std::max(desired, NSInteger(CGWindowLevelForKey(kCGMainMenuWindowLevelKey)) + 1);
      }
    }
    if (entry.native.level != desired) entry.native.level = desired;
  }

  static void restore(const MaskedWindow& masked, bool make_visible) {
    if (!make_visible) [masked.native orderOut:nil];
    masked.native.alphaValue = masked.alpha;
    if (masked.prior_mouse_override) masked.native.ignoresMouseEvents = *masked.prior_mouse_override;
  }

  void unmask(NSWindow* native) {
    const auto masked = std::ranges::find(masked_, native, &MaskedWindow::native);
    if (masked == masked_.end()) return;
    restore(*masked, true);
    masked_.erase(masked);
  }

  void discard_masks() {
    for (const auto& masked : masked_) restore(masked, false);
    masked_.clear();
  }

  void mask(NSWindow* native, RecordingWindowRole role) {
    if (!native || std::ranges::find(masked_, native, &MaskedWindow::native) != masked_.end()) return;
    // The toolbar already passes input through at zero alpha. Keep its
    // native per-pixel policy intact when the same panel is shown again.
    std::optional<BOOL> prior_mouse_override;
    if (role != RecordingWindowRole::toolbar) {
      prior_mouse_override = native.ignoresMouseEvents;
      native.ignoresMouseEvents = YES;
    }
    masked_.push_back({native, native.alphaValue, prior_mouse_override});
    native.alphaValue = 0;
  }

  void prime(Entry& entry, RecordingWindowRole role) {
    // Establish a WindowServer surface without showing the Qt controls or
    // taking input. Keep the same host installed when Qt later shows them.
    mask(entry.native, role);
    [entry.native orderFrontRegardless];
    [entry.native displayIfNeeded];
  }

  void use_for_handoff(NSWindow* native) {
    handoff_ = native;
    handoff_number_ = native.windowNumber;
    prior_mouse_passthrough_ = native.ignoresMouseEvents;
    native.ignoresMouseEvents = YES;
  }

  void detach_native(Entry& entry) {
    if (entry.close_observer) {
      [NSNotificationCenter.defaultCenter removeObserver:entry.close_observer];
      entry.close_observer = nil;
    }
    if (auto* old = entry.native; old && entry.changed_behavior) {
      const auto restored = (old.collectionBehavior & ~recording_behavior_groups) | entry.prior;
      if (old.collectionBehavior != restored) old.collectionBehavior = restored;
    }
    if (entry.native && entry.prior_border_level && entry.native.level != *entry.prior_border_level)
      entry.native.level = *entry.prior_border_level;
    entry.prior_border_level.reset();
    entry.native = nil;
    entry.number = 0;
    entry.changed_behavior = false;
  }

  void reset(Entry& entry) {
    detach_native(entry);
    if (entry.widget) entry.widget->removeEventFilter(this);
    if (entry.window_handle) entry.window_handle->removeEventFilter(this);
    entry.widget.clear();
    entry.window_handle.clear();
    entry.display = {};
    entry.unavailable = false;
  }

  void retain_during_attempt(NSWindow* native) {
    if (!native) return;
    if (!retired_windows_) retired_windows_ = [NSMutableArray array];
    if (![retired_windows_ containsObject:native]) [retired_windows_ addObject:native];
  }

  void check_identities() {
    std::vector<MacRecordingWindowIdentity> identities;
    for (std::size_t i = 0; i < windows_.size(); ++i) {
      auto& entry = windows_[i];
      if (!entry.widget || (attempt_ && entry.display != attempt_->display)) continue;
      auto* current = current_window(*entry.widget);
      if (entry.native != current || entry.number != window_number(current) ||
          entry.window_handle != entry.widget->windowHandle()) {
        if (attempt_) retain_during_attempt(entry.native);
        if (entry.native != current) entry.unavailable = false;
        refresh(static_cast<RecordingWindowRole>(i), entry);
      }
      if (!entry.number || entry.unavailable) continue;
      identities.push_back(identity(entry));
      if (attempt_ && attempt_->protection->ready() && entry.widget->isVisible()) unmask(entry.native);
    }
    if (attempt_) exclusions_.update_windows(attempt_->id, attempt_->generation, identities);
    exclusions_.set_available_windows(identities);
  }

  void refresh(RecordingWindowRole role, Entry& entry) {
    auto* handle = entry.widget ? entry.widget->windowHandle() : nullptr;
    if (entry.window_handle != handle) {
      if (entry.window_handle) entry.window_handle->removeEventFilter(this);
      entry.window_handle = handle;
      if (handle) handle->installEventFilter(this);
    }
    auto* native = entry.widget ? current_window(*entry.widget) : nil;
    const auto number = window_number(native);
    if (entry.native != native) detach_native(entry);
    if (native && !entry.native) {
      entry.native = native;
      if (role == RecordingWindowRole::border) entry.prior_border_level = native.level;
      if (role != RecordingWindowRole::selection) {
        native.hidesOnDeactivate = NO;
        entry.prior = native.collectionBehavior & recording_behavior_groups;
        entry.changed_behavior = true;
        const auto desired = (native.collectionBehavior & ~recording_behavior_groups) | recording_behavior;
        if (native.collectionBehavior != desired) native.collectionBehavior = desired;
      }
      entry.close_observer = [NSNotificationCenter.defaultCenter
          addObserverForName:NSWindowWillCloseNotification object:native queue:nil
          usingBlock:^(NSNotification* notice) {
            auto& current = windows_[static_cast<std::size_t>(role)];
            if (current.native != notice.object) return;
            current.unavailable = true;
            if (attempt_) retain_during_attempt(current.native);
            check_identities();
            if (!attempt_ && role == RecordingWindowRole::border && border_lost_)
              border_lost_(RecordingClock::now());
          }];
    }
    update_border_level(entry);
    entry.number = number;
    if (role == RecordingWindowRole::selection) {
      if (handoff_widget_ && handoff_widget_ == entry.widget) {
        if (handoff_number_ > 0 && (native != handoff_ || native.windowNumber != handoff_number_)) {
          exclusions_.set_selection_window(std::nullopt);
          if (!attempt_ && border_lost_) border_lost_(RecordingClock::now());
          return;
        }
        if (native && handoff_number_ <= 0) use_for_handoff(native);
      }
      exclusions_.set_selection_window(number ? std::optional{identity(entry)} : std::nullopt);
    }
  }

  bool eventFilter(QObject* watched, QEvent* event) override {
    const auto type = event->type();
    if (type == QEvent::Move || type == QEvent::Resize) {
      auto& border = windows_[static_cast<std::size_t>(RecordingWindowRole::border)];
      if (border.widget == watched || border.window_handle == watched) update_border_level(border);
      return false;
    }
    if (type != QEvent::WinIdChange && type != QEvent::Show &&
        type != QEvent::PlatformSurface && type != QEvent::Destroy) return false;
    for (std::size_t i = 0; i < windows_.size(); ++i) {
      auto& entry = windows_[i];
      if (entry.widget != watched && entry.window_handle != watched) continue;
      const bool destroying = type == QEvent::Destroy || (type == QEvent::PlatformSurface &&
          static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType() ==
              QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
      entry.unavailable = destroying;
      if (destroying && attempt_) retain_during_attempt(entry.native);
      check_identities();
      if (type == QEvent::Show) update_border_level(entry);
    }
    return false;
  }

  MacRecordingWindowExclusions& exclusions_;
  std::function<void(RecordingClock::time_point)> border_lost_;
  std::array<Entry, static_cast<std::size_t>(RecordingWindowRole::count)> windows_;
  std::vector<MaskedWindow> masked_;
  NSMutableArray<NSWindow*>* retired_windows_ = nil;
  std::optional<Attempt> attempt_;
  QTimer identity_check_;
  QPointer<QWidget> handoff_widget_;
  __weak NSWindow* handoff_ = nil;
  NSInteger handoff_number_{};
  BOOL prior_mouse_passthrough_{};
};

MacQtRecordingWindows::MacQtRecordingWindows(
    MacRecordingWindowExclusions& exclusions,
    std::function<void(RecordingClock::time_point)> border_lost)
    : tracker_(std::make_unique<Tracker>(exclusions, std::move(border_lost))) {}

MacQtRecordingWindows::~MacQtRecordingWindows() = default;

void MacQtRecordingWindows::set_window(RecordingWindowRole role, QWidget* widget, DisplayId display) {
  tracker_->set(role, widget, display);
}

void MacQtRecordingWindows::begin_selection_handoff(QWidget& widget) { tracker_->begin_handoff(widget); }
void MacQtRecordingWindows::end_selection_handoff(QWidget& widget) { tracker_->end_handoff(widget); }
std::optional<RecordingProtectionGeneration> MacQtRecordingWindows::prepare_attempt(SessionId id, DisplayId display) {
  return tracker_->prepare(id, display);
}

void MacQtRecordingWindows::drain_attempt(SessionId id, RecordingProtectionGeneration generation) {
  tracker_->drain(id, generation);
}

bool MacQtRecordingWindows::reduced_motion() const {
  return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
}
}  // namespace hdrshot

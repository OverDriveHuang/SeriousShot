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
#include <QThread>
#include <QWindow>
#include <QTimer>
#include <algorithm>
#include <array>
#include <utility>

// AppKit can change a panel independently of the Qt surface. Observe the
// policy synchronously, retaining the timed identity audit as a fallback.
@interface SeriousShotCastPolicyObserver : NSObject
@property(nonatomic, copy) void (^changed)(void);
@end

@implementation SeriousShotCastPolicyObserver
- (void)observeValueForKeyPath:(NSString*)path ofObject:(id)object
                        change:(NSDictionary*)change context:(void*)context {
  auto check = self.changed;
  if (check) check();
}
@end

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

void MacQtRecordingWindowActivation::prepare_cast_window(QWidget& window) {
  prepare_window(window, true, MouseHitTest::visible_pixels, MacQtNonactivatingWindow::Role::cast_control);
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

void MacQtRecordingWindowActivation::prepare_window(QWidget& window, bool use_panel, MouseHitTest hit_test,
                                                    MacQtNonactivatingWindow::Role role) {
  std::erase_if(panels_, [](const Panel& panel) { return panel.widget.isNull(); });
  auto* attached = find_panel(window);
  if (!attached) {
    panels_.push_back({&window, {}});
    attached = &panels_.back();
  }
  if (attached->window && !attached->window->owns(window)) attached->window.reset();
  if (!attached->window && use_panel)
    attached->window = std::make_unique<MacQtNonactivatingWindow>(window, role);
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

constexpr NSWindowCollectionBehavior cycle_behavior =
    NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorParticipatesInCycle;

NSWindow* current_window(QWidget& widget) {
  const auto handle = widget.internalWinId();
  if (!handle) return nil;
  return ((__bridge NSView*)(reinterpret_cast<void*>(handle))).window;
}

bool on_display(QWindow* handle, NSWindow* native, DisplayId display) {
  auto* screen = handle ? handle->screen() : nullptr;
  auto* cocoa = screen ? screen->nativeInterface<QNativeInterface::QCocoaScreen>() : nullptr;
  const auto key = NSDeviceDescriptionKey(@"NSScreenNumber");
  return cocoa && display.value &&
      [cocoa->nativeScreen().deviceDescription[key] unsignedIntValue] == display.value &&
      [native.screen.deviceDescription[key] unsignedIntValue] == display.value;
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
      if (check_) {
        // The dynamic layer must never be folded into the fixed set, even
        // if a caller reuses the widget or switches roles during retirement.
        lose_cast();
        return;
      }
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
      attempt_ = Attempt{id, *generation, display, exclusions_.protection(id), std::move(identities)};
      identity_check_.start();
      return generation;
    }
    discard_masks();
    return std::nullopt;
  }

  void drain(SessionId id, RecordingProtectionGeneration generation) {
    if (!attempt_ || attempt_->id != id || attempt_->generation != generation) return;
    identity_check_.stop();
    if (cast_check_.lock() == check_) cast_check_.reset();
    check_.reset();
    attempt_.reset();
    for (auto& control : controls_) retire(control);
    exclusions_.drain(id, generation);
    discard_masks();
    retired_windows_ = nil;
    check_identities();
  }

  bool register_cast_window(const CastWindowRegistration& ticket, std::function<void()> lost) {
    const auto index = static_cast<std::size_t>(ticket.role);
    if (thread() != QThread::currentThread() || QGuiApplication::platformName() != QStringLiteral("cocoa") ||
        !border_lost_ || !lost || index >= controls_.size() || !attempt_ || attempt_->lost ||
        ticket.generation <= attempt_->last_registration || !authorized(ticket) ||
        !ticket.widget || !ticket.native_id || QWidget::find(ticket.native_id) != ticket.widget)
      return false;
    auto& widget = *ticket.widget;
    if (!widget.isWindow() || widget.isVisible() || !widget.testAttribute(Qt::WA_ShowWithoutActivating) ||
        widget.internalWinId() != ticket.native_id || !widget.windowHandle()) return false;
    auto* native = current_window(widget);
    if (!interactive(widget, native) || native.visible || !window_number(native) ||
        !on_display(widget.windowHandle(), native, ticket.display)) return false;
    for (const auto& fixed : windows_)
      if (fixed.widget == &widget || fixed.native == native || fixed.number == window_number(native))
        return false;
    auto& slot = controls_[index];
    for (const auto& other : controls_) {
      if (&other != &slot && (other.panel.widget == &widget || other.panel.native == native ||
                              other.panel.number == window_number(native))) return false;
    }
    if (slot.panel.widget && (slot.panel.widget->isVisible() || slot.panel.native.visible)) return false;
    if (!check_) {
      if (!cast_check_.expired() || !fixed_intact()) return false;
      attempt_->fixed = attempt_->protection->windows();
      check_ = std::make_shared<CastCheck>([this](QWidget* owner) {
        return check_controls() && std::ranges::any_of(controls_, [owner](const Control& control) {
          return control.ticket.generation && control.panel.widget == owner;
        });
      });
      cast_check_ = check_;
    }
    if (!check_controls()) return false;
    // Replacement is allowed only for a hidden, intact registration. Retire
    // its observers before binding the new ticket, even on the same NSPanel.
    const QPointer<QWidget> owner(&widget);
    const auto current = check_;
    retire(slot);
    if (check_ != current || !attempt_ || attempt_->lost || slot.ticket.generation ||
        !owner || owner->internalWinId() != ticket.native_id || current_window(*owner) != native ||
        owner->isVisible() || native.visible || !owner->windowHandle()) return false;
    attempt_->last_registration = ticket.generation;
    slot.ticket = ticket;
    slot.lost = std::move(lost);
    auto& panel = slot.panel;
    panel.widget = &widget;
    panel.window_handle = widget.windowHandle();
    panel.display = ticket.display;
    panel.native = native;
    panel.number = window_number(native);
    widget.installEventFilter(this);
    panel.window_handle->installEventFilter(this);
    const auto gone = [this, ticket, index] {
      if (controls_[index].ticket == ticket) lose_cast(&controls_[index]);
    };
    const auto inspect = [this, ticket, index] {
      if (controls_[index].ticket == ticket) check_controls();
    };
    slot.destroyed = connect(&widget, &QObject::destroyed, this, gone);
    slot.surface_destroyed = connect(panel.window_handle, &QObject::destroyed, this, gone);
    slot.screen_changed = connect(panel.window_handle, &QWindow::screenChanged, this, inspect);
    panel.close_observer = [NSNotificationCenter.defaultCenter
        addObserverForName:NSWindowWillCloseNotification object:native queue:nil
        usingBlock:^(NSNotification*) { gone(); }];
    follow(panel, true);
    if (slot.ticket != ticket || !check_controls()) {
      if (slot.ticket == ticket) retire(slot);
      return false;
    }
    slot.policy = [SeriousShotCastPolicyObserver new];
    slot.policy.changed = ^{ inspect(); };
    [native addObserver:slot.policy forKeyPath:@"collectionBehavior" options:0 context:nullptr];
    [native addObserver:slot.policy forKeyPath:@"contentView" options:0 context:nullptr];
    return true;
  }

  void unregister_cast_window(const CastWindowRegistration& ticket) {
    const auto index = static_cast<std::size_t>(ticket.role);
    if (thread() != QThread::currentThread() || index >= controls_.size() || !ticket.generation ||
        controls_[index].ticket != ticket) return;
    // A loss in the interval between audits must not disappear on withdrawal.
    check_controls();
    auto& control = controls_[index];
    if (control.ticket != ticket) return;
    if (control.panel.widget && control.panel.widget->isVisible()) {
      lose_cast(&control);
      return;
    }
    retire(control);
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
    NSWindowCollectionBehavior managed{};
    __weak NSView* prior_responder = nil;
    std::uint32_t number{};
    std::optional<NSInteger> prior_border_level;
    BOOL prior_hides{};
    bool unavailable{};
  };

  struct Control {
    CastWindowRegistration ticket;
    Entry panel;
    std::function<void()> lost;
    QMetaObject::Connection destroyed;
    QMetaObject::Connection surface_destroyed;
    QMetaObject::Connection screen_changed;
    SeriousShotCastPolicyObserver* policy = nil;
  };

  struct Attempt {
    SessionId id;
    RecordingProtectionGeneration generation;
    DisplayId display;
    std::shared_ptr<const MacRecordingWindowProtection> protection;
    std::vector<MacRecordingWindowIdentity> fixed;
    std::uint64_t last_registration{};
    bool lost{};
  };

  static std::uint32_t window_number(NSWindow* native) {
    return native.windowNumber > 0 ? static_cast<std::uint32_t>(native.windowNumber) : 0;
  }

  static MacRecordingWindowIdentity identity(const Entry& entry) {
    return {entry.display, entry.number, reinterpret_cast<std::uintptr_t>((__bridge void*)entry.native)};
  }

  static bool interactive(QWidget& widget, NSWindow* native) {
    return widget.isWindow() && widget.testAttribute(Qt::WA_ShowWithoutActivating) &&
        [native isKindOfClass:NSPanel.class] && native.level > NSNormalWindowLevel &&
        (native.styleMask & NSWindowStyleMaskNonactivatingPanel) &&
        native.contentView == (__bridge NSView*)reinterpret_cast<void*>(widget.internalWinId()) &&
        static_cast<NSPanel*>(native).becomesKeyOnlyIfNeeded && native.canBecomeKeyWindow &&
        !native.canBecomeMainWindow && !native.ignoresMouseEvents && !native.hidesOnDeactivate;
  }

  bool authorized(const CastWindowRegistration& ticket) const {
    return attempt_ && attempt_->id == ticket.attempt && attempt_->display == ticket.display &&
        attempt_->protection && attempt_->protection->ready_for_cast(ticket.scope) &&
        exclusions_.protection(ticket.attempt) == attempt_->protection;
  }

  static bool intact(const Entry& entry) {
    return entry.widget && entry.window_handle && entry.native && entry.number && !entry.unavailable &&
        entry.widget->windowHandle() == entry.window_handle && current_window(*entry.widget) == entry.native &&
        window_number(entry.native) == entry.number;
  }

  bool fixed_intact() const {
    const auto& border = windows_[static_cast<std::size_t>(RecordingWindowRole::border)];
    if (!intact(border) || border.display != attempt_->display ||
        !on_display(border.window_handle, border.native, attempt_->display) ||
        (border.native.collectionBehavior & recording_behavior_groups) != recording_behavior) return false;
    return std::ranges::all_of(attempt_->fixed, [this](const auto& id) {
      return std::ranges::any_of(windows_, [&id](const Entry& entry) {
        return identity(entry) == id && intact(entry);
      });
    });
  }

  void lose_cast(Control* control = nullptr) {
    if (!attempt_ || std::exchange(attempt_->lost, true)) return;
    auto report = control ? std::move(control->lost) : std::function<void()>{};
    // Closing the media gate must precede UI callbacks, which can withdraw
    // every panel synchronously. A Hide can arrive after the UI cleared its ticket.
    if (border_lost_) border_lost_(RecordingClock::now());
    if (report) report();
  }

  bool check_controls() {
    if (!attempt_ || attempt_->lost || !check_) return false;
    if (!fixed_intact()) {
      lose_cast();
      return false;
    }
    for (auto& control : controls_) {
      const auto& ticket = control.ticket;
      if (!ticket.generation) continue;
      const auto& panel = control.panel;
      if (!authorized(ticket) || !intact(panel) || panel.widget != ticket.widget ||
          panel.widget->internalWinId() != ticket.native_id || !interactive(*panel.widget, panel.native) ||
          !on_display(panel.window_handle, panel.native, ticket.display) ||
          (panel.native.collectionBehavior & (recording_behavior_groups | cycle_behavior)) !=
              (recording_behavior | NSWindowCollectionBehaviorParticipatesInCycle)) {
        lose_cast(&control);
        return false;
      }
    }
    return true;
  }

  void retire(Control& control) {
    if (!control.ticket.generation) return;
    control.ticket = {};
    disconnect(control.destroyed);
    disconnect(control.surface_destroyed);
    disconnect(control.screen_changed);
    control.lost = {};
    if (control.policy) {
      [control.panel.native removeObserver:control.policy forKeyPath:@"collectionBehavior"];
      [control.panel.native removeObserver:control.policy forKeyPath:@"contentView"];
      control.policy = nil;
    }
    reset(control.panel);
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
    // A write of even NO disables per-pixel hit testing for the panel's
    // lifetime, including the five-point gap between the audio controls.
    std::optional<BOOL> prior_mouse_override;
    if (role != RecordingWindowRole::toolbar && role != RecordingWindowRole::audio) {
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

  static void follow(Entry& entry, bool keyboard) {
    auto* native = entry.native;
    const bool cycle = keyboard && native.canBecomeKeyWindow && native.level != NSNormalWindowLevel;
    entry.managed = recording_behavior_groups | (cycle ? cycle_behavior : 0);
    entry.prior = native.collectionBehavior & entry.managed;
    entry.prior_hides = native.hidesOnDeactivate;
    native.hidesOnDeactivate = NO;
    if (cycle) {
      // System window cycling should enter the original Qt view. Declaring
      // the responder does not request activation or take keyboard focus.
      entry.prior_responder = native.initialFirstResponder;
      native.initialFirstResponder = native.contentView;
    }
    const auto desired = (native.collectionBehavior & ~entry.managed) | recording_behavior |
        (cycle ? NSWindowCollectionBehaviorParticipatesInCycle : 0);
    if (native.collectionBehavior != desired) native.collectionBehavior = desired;
  }

  void detach_native(Entry& entry) {
    if (entry.close_observer) {
      [NSNotificationCenter.defaultCenter removeObserver:entry.close_observer];
      entry.close_observer = nil;
    }
    if (auto* old = entry.native; old && entry.managed) {
      if (entry.managed & cycle_behavior) old.initialFirstResponder = entry.prior_responder;
      const auto restored = (old.collectionBehavior & ~entry.managed) | entry.prior;
      if (old.collectionBehavior != restored) old.collectionBehavior = restored;
      if (old.hidesOnDeactivate != entry.prior_hides) old.hidesOnDeactivate = entry.prior_hides;
    }
    if (entry.native && entry.prior_border_level && entry.native.level != *entry.prior_border_level)
      entry.native.level = *entry.prior_border_level;
    entry.prior_border_level.reset();
    entry.native = nil;
    entry.number = 0;
    entry.managed = 0;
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
    if (check_) check_controls();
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
      if (role != RecordingWindowRole::selection)
        follow(entry, role == RecordingWindowRole::audio);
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
    const bool destroying = type == QEvent::Destroy || (type == QEvent::PlatformSurface &&
        static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType() ==
            QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
    if (check_ && (destroying || type == QEvent::WinIdChange || type == QEvent::Show || type == QEvent::Hide)) {
      for (auto& control : controls_) {
        if (control.panel.widget != watched && control.panel.window_handle != watched) continue;
        QPointer<QObject> owner(watched);
        if (destroying) lose_cast(&control);
        else check_controls();
        return !owner;
      }
    }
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
  std::array<Control, 3> controls_;
  std::shared_ptr<CastCheck> check_;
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

bool MacQtRecordingWindows::register_cast_window(const CastWindowRegistration& ticket,
                                                std::function<void()> lost) {
  return tracker_->register_cast_window(ticket, std::move(lost));
}

void MacQtRecordingWindows::unregister_cast_window(const CastWindowRegistration& ticket) {
  tracker_->unregister_cast_window(ticket);
}

bool MacQtRecordingWindows::reduced_motion() const {
  return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
}
}  // namespace hdrshot

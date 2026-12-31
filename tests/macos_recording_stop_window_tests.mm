#include "platform/macos/macos_qt_window_activation.hpp"
#include "platform/macos/macos_recording_port.hpp"
#include "ui/qt/cast_host.hpp"
#include "ui/qt/recording_audio_button.hpp"
#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "recording_overlay_test_support.hpp"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <QApplication>
#include <QEventLoop>
#include <QImage>
#include <QPlatformSurfaceEvent>
#include <QTemporaryDir>
#include <QToolButton>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <array>
#include <string_view>

// Reading ignoresMouseEvents cannot distinguish the default from an explicit
// NO. Observe setter calls on this test's real panel, including NO-to-NO.
@interface RecordingMousePolicyObserver : NSObject
@property(nonatomic) NSUInteger writes;
@end

@implementation RecordingMousePolicyObserver
- (void)observeValueForKeyPath:(NSString*)keyPath ofObject:(id)object
                        change:(NSDictionary*)change context:(void*)context {
  ++_writes;
}
@end

namespace {

using namespace hdrshot;
using namespace hdrshot::recording_test;

constexpr auto floating = Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint;
constexpr auto passive = floating | Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput |
    Qt::NoDropShadowWindowHint;
constexpr auto spaces = NSWindowCollectionBehaviorCanJoinAllSpaces |
    NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorStationary |
    NSWindowCollectionBehaviorCanJoinAllApplications;
constexpr auto cycle = NSWindowCollectionBehaviorParticipatesInCycle;

NSWindow* native_window(QWidget& widget) {
  auto* view = (__bridge NSView*)reinterpret_cast<void*>(widget.internalWinId());
  return view.window;
}

void prepare_control(QWidget& widget, MacQtRecordingWindowActivation& activation, bool audio = false) {
  widget.setAttribute(Qt::WA_TranslucentBackground);
  widget.setAttribute(Qt::WA_ShowWithoutActivating);
  widget.setAttribute(Qt::WA_MacAlwaysShowToolWindow);
  widget.winId();
  widget.windowHandle()->setScreen(QApplication::primaryScreen());
  if (audio) activation.prepare_recording_audio(widget);
  else activation.prepare_cast_window(widget);
  const auto pos = QApplication::primaryScreen()->availableGeometry().topLeft() + QPoint(40, 40);
  const QRect frame(pos, audio ? QSize(81, 38) : QSize(265, 82));
  activation.set_overlay_geometry(widget, frame);
  auto* native = native_window(widget);
  HDRSHOT_CHECK(!widget.isVisible() && native && !native.visible && native.windowNumber > 0);
  HDRSHOT_CHECK([native isKindOfClass:NSPanel.class] && (native.styleMask & NSWindowStyleMaskNonactivatingPanel));
  HDRSHOT_CHECK(native.canBecomeKeyWindow && !native.canBecomeMainWindow && !native.hidesOnDeactivate);
  HDRSHOT_CHECK(static_cast<NSPanel*>(native).becomesKeyOnlyIfNeeded && !native.ignoresMouseEvents);
  HDRSHOT_CHECK(NSWidth(native.frame) == frame.width() && NSHeight(native.frame) == frame.height());
}

void two_audio_buttons_leave_only_the_gap_transparent() {
  RecordingAudioButtons audio(nullptr, floating | Qt::NoDropShadowWindowHint);
  audio.setAttribute(Qt::WA_TranslucentBackground);
  auto* system = audio.findChild<QToolButton*>("recordingSystemAudio");
  auto* mic = audio.findChild<QToolButton*>("recordingMicrophoneAudio");
  HDRSHOT_CHECK(system && mic && system->nextInFocusChain() == mic && audio.size() == QSize(81, 38));
  HDRSHOT_CHECK(system->geometry() == QRect(0, 0, 38, 38) && mic->geometry() == QRect(43, 0, 38, 38));
  HDRSHOT_CHECK(audio.childAt(19, 19) == system && !audio.childAt(40, 19) && audio.childAt(62, 19) == mic);
  RecordingSessionState state{};
  state.capabilities.audio = {true, true};
  state.phase = RecordingPhase::recording;
  state.audio_scope = 7;
  for (bool dark : {false, true}) {
    for (unsigned mask = 0; mask < 4; ++mask) {
      for (std::size_t i = 0; i < 2; ++i) {
        state.sources[i].desired = (mask & (1u << i)) != 0;
        state.sources[i].phase = state.sources[i].desired ? RecordingSourcePhase::active : RecordingSourcePhase::off;
      }
      audio.display(state, dark);
      QImage painted(audio.size(), QImage::Format_ARGB32_Premultiplied);
      painted.fill(Qt::transparent);
      audio.render(&painted);
      int filled = 0, gap = 0;
      for (int y = 0; y < painted.height(); ++y)
        for (int x = 0; x < painted.width(); ++x)
          if (qAlpha(painted.pixel(x, y))) ++(x >= 38 && x < 43 ? gap : filled);
      HDRSHOT_CHECK(filled == 2888 && gap == 0);
      HDRSHOT_CHECK(!protect_cast_window(&audio));
    }
  }
}

void audio_keeps_native_mouse_policy_and_keyboard_access(bool prime) {
  RecordingAudioButtons audio(nullptr, floating | Qt::NoDropShadowWindowHint);
  MacQtRecordingWindowActivation activation;
  prepare_control(audio, activation, true);
  NSWindow* panel = native_window(audio);
  const auto prior = panel.collectionBehavior;
  NSView* responder = panel.initialFirstResponder;
  const auto alpha = panel.alphaValue;
  auto* observer = [RecordingMousePolicyObserver new];
  [panel addObserver:observer forKeyPath:@"ignoresMouseEvents" options:0 context:nullptr];
  @try {
    const DisplayId display{1};
    const SessionId attempt{14};
    MacRecordingWindowExclusions exclusions;
    MacQtRecordingWindows windows(exclusions, {});
    // In background-only tests, never order a window, even at zero alpha.
    // Register after preparation to exercise the production identity refresh.
    if (prime) windows.set_window(RecordingWindowRole::audio, &audio, display);
    const auto generation = windows.prepare_attempt(attempt, display);
    HDRSHOT_CHECK(generation.has_value());
    if (!prime) windows.set_window(RecordingWindowRole::audio, &audio, display);
    activation.prepare_recording_audio(audio);
    HDRSHOT_CHECK(native_window(audio) == panel && observer.writes == 0 && panel.canBecomeKeyWindow == !prime);
    HDRSHOT_CHECK(panel.initialFirstResponder == panel.contentView);
    if (!prime) {
      panel.alphaValue = 0;
      HDRSHOT_CHECK(!panel.canBecomeKeyWindow);
      panel.alphaValue = alpha;
      HDRSHOT_CHECK(panel.canBecomeKeyWindow);
    }
    HDRSHOT_CHECK((panel.collectionBehavior & (spaces | cycle)) == (spaces | cycle));
    HDRSHOT_CHECK(panel.visible == prime && panel.alphaValue == (prime ? 0 : alpha));
    const auto protection = exclusions.protection(attempt);
    HDRSHOT_CHECK(protection && protection->windows().size() == 1);
    HDRSHOT_CHECK(protection->windows().front().number == panel.windowNumber);
    windows.drain_attempt(attempt, *generation);
    windows.set_window(RecordingWindowRole::audio, nullptr, {});
    HDRSHOT_CHECK(!panel.visible && panel.alphaValue == alpha && panel.collectionBehavior == prior);
    HDRSHOT_CHECK(panel.initialFirstResponder == responder && panel.canBecomeKeyWindow);
    HDRSHOT_CHECK(!panel.ignoresMouseEvents && observer.writes == 0);
    panel.ignoresMouseEvents = NO;
    HDRSHOT_CHECK(observer.writes > 0);
  } @finally {
    [panel removeObserver:observer forKeyPath:@"ignoresMouseEvents"];
  }
}

struct HiddenCast {
  static constexpr SessionId attempt{17};
  static constexpr RecordingAudioScope scope{88};
  const DisplayId display;
  int sealed{}, reports{};
  bool order_ok{true};
  RecordingScopeGate gate{scope};
  QWidget border{nullptr, passive};
  MacQtRecordingWindowActivation activation;
  MacRecordingWindowExclusions exclusions;
  MacQtRecordingWindows windows{exclusions, [this](auto at) {
    gate.interrupt(at);
    ++sealed;
  }};
  RecordingProtectionGeneration generation{};

  explicit HiddenCast(DisplayId target = DisplayId{CGMainDisplayID()}) : display(target) {
    border.setAttribute(Qt::WA_ShowWithoutActivating);
    border.winId();
    activation.prepare_overlay(border);
    activation.set_recording_border_geometry(border, QApplication::primaryScreen()->geometry());
    begin();
  }

  void begin() {
    // Empty preparation avoids ordering a window or prefetching a selection.
    generation = windows.prepare_attempt(attempt, display).value();
    windows.set_window(RecordingWindowRole::border, &border, display);
    HDRSHOT_CHECK(!native_window(border).visible && hold()->windows().size() == 1);
  }
  void drain() {
    windows.drain_attempt(attempt, generation);
    windows.set_window(RecordingWindowRole::border, nullptr, {});
  }
  auto hold() const -> std::shared_ptr<const MacRecordingWindowProtection> {
    return exclusions.protection(attempt);
  }
  CastWindowRegistration prepare(QWidget& widget, CastWindowRole role, std::uint64_t serial) {
    prepare_control(widget, activation);
    return {scope, attempt, display, role, &widget, widget.internalWinId(), serial};
  }
  bool bind(const CastWindowRegistration& ticket) {
    return windows.register_cast_window(ticket, [this] {
      order_ok &= sealed > reports;
      ++reports;
    });
  }
};

void hidden_cast_controls_keep_normal_frames_across_native_recreation() {
  struct Control : QWidget {
    using QWidget::QWidget;
    using QWidget::destroy;
  };
  HiddenCast test;
  Control widget(nullptr, floating);
  HDRSHOT_CHECK(test.hold()->mark_ready(test.scope));
  std::uint64_t serial{};
  for (auto role : {CastWindowRole::bar, CastWindowRole::invite, CastWindowRole::list}) {
    const auto ticket = test.prepare(widget, role, ++serial);
    auto* panel = native_window(widget);
    const auto number = panel.windowNumber;
    HDRSHOT_CHECK(![panel isZoomed] && test.bind(ticket));
    test.activation.prepare_cast_window(widget);
    const QRect frame(widget.pos() + QPoint(6, 8), QSize(385, 145));
    test.activation.set_overlay_geometry(widget, frame);
    HDRSHOT_CHECK(widget.internalWinId() == ticket.native_id && native_window(widget) == panel);
    HDRSHOT_CHECK(panel.windowNumber == number && !panel.visible && ![panel isZoomed]);
    HDRSHOT_CHECK(widget.geometry() == frame && NSWidth(panel.frame) == frame.width() &&
                  NSHeight(panel.frame) == frame.height() && protect_cast_window(&widget));
    test.windows.unregister_cast_window(ticket);
    HDRSHOT_CHECK(!protect_cast_window(&widget) && !test.sealed);
    // Keep the QWidget, but make the next prepare acquire a new native view.
    widget.destroy();
    HDRSHOT_CHECK(!widget.internalWinId());
  }
  test.drain();
}

void hidden_cast_requires_the_protected_attempt_and_original_owner() {
  HiddenCast test;
  QWidget bar(nullptr, floating), invite(nullptr, floating), audience(nullptr, floating);
  auto old = std::make_unique<QWidget>(nullptr, floating);
  auto first = test.prepare(bar, CastWindowRole::bar, 1);
  const auto earlier = test.prepare(*old, CastWindowRole::list, 2);
  auto current = test.prepare(audience, CastWindowRole::list, 3);
  const auto popup = test.prepare(invite, CastWindowRole::invite, 5);
  HDRSHOT_CHECK(!protect_cast_window(nullptr) && !protect_cast_window(&bar) && !test.bind(first));
  HDRSHOT_CHECK(test.hold()->mark_ready() && !test.hold()->mark_ready(test.scope) && !test.bind(first));
  test.drain();
  test.begin();
  RecordingAudioButtons audio(nullptr, floating | Qt::NoDropShadowWindowHint);
  prepare_control(audio, test.activation, true);
  test.windows.set_window(RecordingWindowRole::audio, &audio, test.display);
  const auto fixed = test.hold()->windows();
  HDRSHOT_CHECK(fixed.size() == 2);
  HDRSHOT_CHECK(test.hold()->mark_ready(test.scope));
  for (int i = 0; i < 8; ++i) {
    auto wrong = first;
    if (i == 0) ++wrong.scope;
    if (i == 1) ++wrong.attempt.value;
    if (i == 2) ++wrong.display.value;
    if (i == 3) wrong.native_id = invite.internalWinId();
    if (i == 4) wrong.generation = 0;
    if (i == 5) wrong.role = static_cast<CastWindowRole>(777);
    if (i == 6) wrong.widget = &invite;
    if (i == 7) wrong.scope = 0;
    HDRSHOT_CHECK(!test.bind(wrong));
  }
  const auto prior = native_window(bar).collectionBehavior;
  HDRSHOT_CHECK(!test.windows.register_cast_window(first, {}));
  auto conflict = first;
  conflict.widget = &audio;
  conflict.native_id = audio.internalWinId();
  HDRSHOT_CHECK(!test.bind(conflict));
  HDRSHOT_CHECK(test.bind(first) && protect_cast_window(&bar) && !test.bind(first));
  conflict = first;
  conflict.role = CastWindowRole::list;
  ++conflict.generation;
  HDRSHOT_CHECK(!test.bind(conflict));
  HDRSHOT_CHECK(test.bind(earlier) && test.bind(current));
  test.windows.unregister_cast_window(earlier);
  old.reset();
  auto wrong = current;
  wrong.role = CastWindowRole::invite;
  test.windows.unregister_cast_window(wrong);
  HDRSHOT_CHECK(protect_cast_window(&audience) && test.sealed == 0);
  auto same = current;
  ++same.generation;
  HDRSHOT_CHECK(test.bind(same));
  test.windows.unregister_cast_window(current);
  HDRSHOT_CHECK(protect_cast_window(&audience) && !test.bind(current));
  HDRSHOT_CHECK(test.bind(popup) && test.hold()->windows() == fixed);
  for (auto* widget : {&bar, &invite, &audience}) {
    HDRSHOT_CHECK(protect_cast_window(widget) && !native_window(*widget).visible);
    HDRSHOT_CHECK((native_window(*widget).collectionBehavior & (spaces | cycle)) == (spaces | cycle));
    HDRSHOT_CHECK(native_window(*widget).initialFirstResponder == native_window(*widget).contentView);
  }
  test.windows.drain_attempt(test.attempt, test.generation + 1);
  HDRSHOT_CHECK(protect_cast_window(&bar));
  test.windows.unregister_cast_window(popup);
  HDRSHOT_CHECK(!protect_cast_window(&invite) && protect_cast_window(&bar));
  test.drain();
  test.windows.set_window(RecordingWindowRole::audio, nullptr, {});
  HDRSHOT_CHECK(native_window(bar).collectionBehavior == prior && !protect_cast_window(&bar));
  test.begin();
  HDRSHOT_CHECK(test.hold()->mark_ready(test.scope + 1));
  auto next = first;
  ++next.scope;
  HDRSHOT_CHECK(!test.bind(first) && test.bind(next));
  test.windows.unregister_cast_window(first);
  HDRSHOT_CHECK(protect_cast_window(&bar) && !test.sealed && !test.reports);
  test.drain();
}

void native_display_and_media_gate_are_rechecked_before_show() {
  {
    // A widget callback alone cannot stop a fixed-window loss or an already
    // withdrawing host. Without the synchronous session route, fail closed.
    const DisplayId display{CGMainDisplayID()};
    MacRecordingWindowExclusions exclusions;
    MacQtRecordingWindows windows(exclusions, {});
    MacQtRecordingWindowActivation activation;
    QWidget bar(nullptr, floating), border(nullptr, passive);
    const auto generation = windows.prepare_attempt(HiddenCast::attempt, display).value();
    border.winId();
    activation.prepare_overlay(border);
    activation.set_recording_border_geometry(border, QApplication::primaryScreen()->geometry());
    windows.set_window(RecordingWindowRole::border, &border, display);
    HDRSHOT_CHECK(exclusions.protection(HiddenCast::attempt)->mark_ready(HiddenCast::scope));
    prepare_control(bar, activation);
    HDRSHOT_CHECK(!windows.register_cast_window({HiddenCast::scope, HiddenCast::attempt, display,
        CastWindowRole::bar, &bar, bar.internalWinId(), 1}, [] {}));
    windows.drain_attempt(HiddenCast::attempt, generation);
  }
  {
    // The ticket and the attempt agree, but the actual panel is on a
    // different display. Check the native Cocoa route, not just two IDs.
    HiddenCast wrong(DisplayId{std::uint64_t(CGMainDisplayID()) + 1});
    QWidget bar(nullptr, floating);
    auto ticket = wrong.prepare(bar, CastWindowRole::bar, 1);
    HDRSHOT_CHECK(wrong.hold()->mark_ready(wrong.scope) && !wrong.bind(ticket));
    HDRSHOT_CHECK(!protect_cast_window(&bar));
    wrong.drain();
  }
  HiddenCast test;
  CastHost host(&test.windows, &test.activation);
  HDRSHOT_CHECK(test.gate.bind_cast(host.source) && test.hold()->mark_ready(test.scope));
  host.winId();
  host.windowHandle()->setScreen(QApplication::primaryScreen());
  test.activation.prepare_cast_window(host);
  const auto area = QApplication::primaryScreen()->availableGeometry();
  test.activation.set_overlay_geometry(host, QRect(area.topLeft() + QPoint(6, 6), QSize(750, 60)));
  const CastWindowRegistration ticket{test.scope, test.attempt, test.display, CastWindowRole::bar,
                                      &host, host.internalWinId(), 1};
  auto* panel = native_window(host);
  const auto original = panel.collectionBehavior;
  bool closed_before_ui = false;
  HDRSHOT_CHECK(test.windows.register_cast_window(ticket, [&] {
    closed_before_ui = host.source->closed() && test.gate.interrupted();
    // The real host also withdraws synchronously from its failure handler.
    test.windows.unregister_cast_window(ticket);
  }));
  HDRSHOT_CHECK(protect_cast_window(&host) && !host.source->closed() && !host.process_running());
  panel.collectionBehavior &= ~NSWindowCollectionBehaviorFullScreenAuxiliary;
  HDRSHOT_CHECK(closed_before_ui && test.sealed == 1 && !protect_cast_window(&host));
  HDRSHOT_CHECK(panel.collectionBehavior == original && !panel.visible && !host.process_running());
  test.drain();
}

void hidden_cast_latches_native_loss_before_retiring() {
  for (int fault = 0; fault < 10; ++fault) {
    HiddenCast test;
    auto bar = std::make_unique<QWidget>(nullptr, floating);
    const auto ticket = test.prepare(*bar, CastWindowRole::bar, 1);
    HDRSHOT_CHECK(test.hold()->mark_ready(test.scope) && test.bind(ticket));
    NSWindow* panel = native_window(*bar);
    if (fault == 0) bar.reset();
    if (fault == 1) [panel close];
    if (fault == 2) {
      QPlatformSurfaceEvent event(QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
      QApplication::sendEvent(bar->windowHandle(), &event);
    }
    if (fault == 3) {
      panel.collectionBehavior &= ~NSWindowCollectionBehaviorCanJoinAllSpaces;
      HDRSHOT_CHECK(test.sealed == 1);
      test.windows.unregister_cast_window(ticket);
    }
    if (fault == 4) {
      panel.hidesOnDeactivate = YES;
      QEventLoop loop;
      QTimer::singleShot(150, &loop, &QEventLoop::quit);
      loop.exec(QEventLoop::ExcludeUserInputEvents);
    }
    if (fault == 5) test.windows.set_window(RecordingWindowRole::border, nullptr, {});
    if (fault == 6) {
      panel.collectionBehavior &= ~NSWindowCollectionBehaviorParticipatesInCycle;
      HDRSHOT_CHECK(test.sealed == 1);
    }
    if (fault == 7) {
      panel.hidesOnDeactivate = YES;
      test.windows.unregister_cast_window(ticket);
    }
    if (fault == 8) {
      NSView* view = panel.contentView;
      panel.contentView = nil;
      HDRSHOT_CHECK(test.sealed == 1);
      panel.contentView = view;
    }
    if (fault == 9) {
      test.exclusions.drain(test.attempt, test.generation);
      HDRSHOT_CHECK(!protect_cast_window(bar.get()));
    }
    HDRSHOT_CHECK(test.sealed == 1 && test.order_ok && test.reports == (fault == 5 ? 0 : 1));
    HDRSHOT_CHECK(test.gate.interrupted());
    HDRSHOT_CHECK(!protect_cast_window(bar.get()));
    test.windows.unregister_cast_window(ticket);
    HDRSHOT_CHECK(test.sealed == 1);
    test.drain();
  }
}

void pointer_only_stop_is_a_nonactivating_native_panel() {
  QWidget stop(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                        Qt::WindowDoesNotAcceptFocus | Qt::NoDropShadowWindowHint);
  stop.setAttribute(Qt::WA_ShowWithoutActivating);
  stop.setAttribute(Qt::WA_TranslucentBackground);
  const auto id = stop.winId();
  auto* view = (__bridge NSView*)reinterpret_cast<void*>(id);
  auto* stock_window = view.window;
  HDRSHOT_CHECK(stock_window);
  const auto prior_level = stock_window.level;

  hdrshot::MacQtRecordingWindowActivation activation;
  activation.prepare_recording_stop(stop);
  auto* native = view.window;
  HDRSHOT_CHECK(native && native != stock_window && [native isKindOfClass:NSPanel.class]);
  HDRSHOT_CHECK((native.styleMask & NSWindowStyleMaskNonactivatingPanel) != 0);
  HDRSHOT_CHECK(!native.canBecomeKeyWindow && !native.canBecomeMainWindow && !native.ignoresMouseEvents);
  HDRSHOT_CHECK(!native.hidesOnDeactivate && !native.visible && native.level == prior_level);

  const auto primary_top = NSMaxY(NSScreen.screens.firstObject.frame);
  for (auto* screen : QApplication::screens()) {
    const auto origin = screen->availableGeometry().topLeft();
    for (const auto position : {origin + QPoint(30, 26), origin + QPoint(82, 93)}) {
      const QRect frame(position, QSize(38, 38));
      activation.prepare_recording_stop(stop);
      activation.set_overlay_geometry(stop, frame);
      HDRSHOT_CHECK(stop.winId() == id && view.window == native);
      HDRSHOT_CHECK(!native.visible && stop.geometry() == frame);
      const auto native_frame = NSMakeRect(
          frame.x(), primary_top - frame.y() - frame.height(), frame.width(), frame.height());
      HDRSHOT_CHECK(NSEqualRects(native.frame, native_frame));

      // An embedded QWidget can retain the requested coordinates when the
      // AppKit carrier has a different actual screen frame.
      // Keep this particular perturbation on the same screen. Moving up from
      // the first row can cross into the display above and synchronously
      // update Qt's geometry, removing the stale-geometry precondition.
      [native setFrame:NSOffsetRect(native_frame, 125, -85) display:NO];
      HDRSHOT_CHECK(stop.geometry() == frame && !NSEqualRects(native.frame, native_frame));
      activation.set_overlay_geometry(stop, frame);
      HDRSHOT_CHECK(!native.visible && stop.geometry() == frame && NSEqualRects(native.frame, native_frame));

      // Also exercise the upward offset, even if it changes the backing
      // display. Both coordinates must be restored in either case.
      [native setFrame:NSOffsetRect(native_frame, 125, 85) display:NO];
      HDRSHOT_CHECK(!NSEqualRects(native.frame, native_frame));
      activation.set_overlay_geometry(stop, frame);
      HDRSHOT_CHECK(!native.visible && stop.geometry() == frame && NSEqualRects(native.frame, native_frame));
    }
  }
}

void hidden_toolbar_registration_preserves_automatic_mouse_hit_testing() {
  QWidget toolbar(nullptr, Qt::Tool | Qt::FramelessWindowHint);
  toolbar.setAttribute(Qt::WA_TranslucentBackground);
  MacQtRecordingWindowActivation activation;
  activation.prepare_recording_toolbar(toolbar);
  auto* view = (__bridge NSView*)reinterpret_cast<void*>(toolbar.internalWinId());
  NSWindow* panel = view.window;
  HDRSHOT_CHECK(panel && !panel.visible && !panel.ignoresMouseEvents);
  const CGFloat original_alpha = panel.alphaValue;
  MacRecordingWindowExclusions exclusions;
  MacQtRecordingWindows windows(exclusions, {});
  const DisplayId display{1};
  const SessionId attempt{51};
  auto* observer = [RecordingMousePolicyObserver new];
  [panel addObserver:observer forKeyPath:@"ignoresMouseEvents" options:0 context:nullptr];
  @try {
    activation.prepare_recording_toolbar(toolbar);
    HDRSHOT_CHECK(view.window == panel && observer.writes == 0);
    windows.set_window(RecordingWindowRole::toolbar, &toolbar, display);
    const auto generation = windows.prepare_attempt(attempt, display);
    HDRSHOT_CHECK(generation && panel.visible && panel.alphaValue == 0 && observer.writes == 0);
    windows.drain_attempt(attempt, *generation);
    HDRSHOT_CHECK(!panel.visible && panel.alphaValue == original_alpha && observer.writes == 0);

    // A same-value write is precisely the regression this check must detect.
    panel.ignoresMouseEvents = NO;
    HDRSHOT_CHECK(observer.writes > 0);
  } @finally {
    [panel removeObserver:observer forKeyPath:@"ignoresMouseEvents"];
  }
}

void recording_menus_keep_the_original_toolbar_panel_and_window_number() {
  RecordingBackend backend;
  backend.offered = {{true, true}, true, true};
  SaveSuccessFeedback feedback;
  MacQtRecordingWindowActivation activation;
  MacRecordingWindowExclusions exclusions;
  MacQtRecordingWindows windows(exclusions, {});
  RecordingOverlay overlay(backend, feedback, {}, &activation, RecordingHotkeyClockSample::now, &windows);
  QTemporaryDir folder;
  SettingsSnapshot settings;
  settings.default_save_folder = folder.path().toStdString();
  auto* screen = QApplication::primaryScreen();
  const auto desktop = screen->geometry();
  overlay.open({{screen, {{1}, {double(desktop.x()), double(desktop.y()),
                             double(desktop.width()), double(desktop.height())},
                          1.0, {desktop.width(), desktop.height()}}, 1}}, settings);
  auto* surface = top_level("recordingSelectionSurface");
  auto* toolbar = top_level("editorToolbar");
  HDRSHOT_CHECK(surface && toolbar);
  drag(surface, {31, 41}, {286, 192});
  HDRSHOT_CHECK(toolbar->isVisible());
  auto* system = toolbar->findChild<QToolButton*>("recordingSystemAudio");
  auto* mic = toolbar->findChild<QToolButton*>("recordingMicrophoneAudio");
  auto* mode = toolbar->findChild<QComboBox*>("recordingRange");
  auto* begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
  HDRSHOT_CHECK(system && mic && mode && begin && begin->isEnabled());
  HDRSHOT_CHECK(!toolbar->findChild<QComboBox*>("recordingAudio"));
  HDRSHOT_CHECK(!toolbar->findChild<QToolButton*>("recordingMicrophonePermission"));
  const auto id = toolbar->internalWinId();
  auto* view = (__bridge NSView*)reinterpret_cast<void*>(id);
  NSWindow* panel = view.window;
  HDRSHOT_CHECK(panel && panel.visible && (panel.styleMask & NSWindowStyleMaskNonactivatingPanel));
  const auto number = panel.windowNumber;
  HDRSHOT_CHECK(number > 0);
  const auto collapsed = panel.frame;
  const auto original = global_rect(begin);

  const auto visible_windows = []() -> NSSet<NSNumber*>* {
    auto* numbers = [NSMutableSet<NSNumber*> set];
    for (NSWindow* window in NSApp.windows)
      if (window.visible) [numbers addObject:@(window.windowNumber)];
    return [numbers copy];
  };
  auto* initial_windows = visible_windows();
  {
    NSRect first{};
    for (int open = 0; open < 2; ++open) {
      mode->showPopup();
      qApp->processEvents();
      auto* list = check_open_menu(toolbar, mode);
      HDRSHOT_CHECK(toolbar->internalWinId() == id && view.window == panel && panel.windowNumber == number);
      HDRSHOT_CHECK([initial_windows isEqualToSet:visible_windows()]);
      HDRSHOT_CHECK(NSHeight(panel.frame) > NSHeight(collapsed) && global_rect(begin) == original);
      const auto menu_frame = global_rect(list->parentWidget());
      const auto native_menu = NSMakeRect(menu_frame.x(), NSMaxY(NSScreen.screens.firstObject.frame) -
          menu_frame.y() - menu_frame.height(), menu_frame.width(), menu_frame.height());
      HDRSHOT_CHECK(NSContainsRect(panel.frame, native_menu));
      if (open == 0) first = panel.frame;
      else HDRSHOT_CHECK(NSEqualRects(first, panel.frame));
      mode->hidePopup();
      qApp->processEvents();
      HDRSHOT_CHECK(!visible_menu(toolbar) && NSEqualRects(panel.frame, collapsed));
    }
  }

  drag(surface, {1, 1}, surface->rect().bottomRight() - QPoint(1, 1));
  const auto bottom_anchor = global_rect(begin);
  mode->showPopup();
  auto* list = check_open_menu(toolbar, mode);
  const auto menu_frame = global_rect(list->parentWidget());
  HDRSHOT_CHECK(menu_frame.bottom() < bottom_anchor.top());
  const auto expanded_frame = panel.frame;
  backend.defer_sources = true;
  for (auto* button : {system, mic}) {
    const auto index = backend.sources.size();
    button->click();
    HDRSHOT_CHECK(backend.sources.size() == index + 1);
    const auto& command = backend.sources.back().command;
    HDRSHOT_CHECK(command.enabled && command.source == (button == system
        ? RecordingAudioSource::system : RecordingAudioSource::microphone));
    HDRSHOT_CHECK(visible_menu(toolbar) == list && global_rect(begin) == bottom_anchor);
    HDRSHOT_CHECK(global_rect(list->parentWidget()) == menu_frame && NSEqualRects(panel.frame, expanded_frame));
    backend.publish(index, RecordingSourcePhase::active);
    qApp->processEvents();
    HDRSHOT_CHECK(begin->isEnabled() && button->isChecked());
    HDRSHOT_CHECK(visible_menu(toolbar) == list && global_rect(begin) == bottom_anchor);
    HDRSHOT_CHECK(global_rect(list->parentWidget()) == menu_frame && NSEqualRects(panel.frame, expanded_frame));
    HDRSHOT_CHECK(view.window == panel && panel.windowNumber == number);
  }
  backend.defer_sources = false;
  mode->hidePopup();
  HDRSHOT_CHECK(global_rect(begin) == bottom_anchor);

  // Start through the real overlay while the menu is open. The port receives a
  // request only after the native exclusion adapter has bound the toolbar.
  mode->showPopup();
  check_open_menu(toolbar, mode);
  overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(backend.request && !visible_menu(toolbar));
  const auto attempt = backend.request->attempt;
  const auto protection = exclusions.protection(attempt);
  HDRSHOT_CHECK(protection != nullptr);
  const MacRecordingWindowIdentity expected{{1}, static_cast<std::uint32_t>(number),
      reinterpret_cast<std::uintptr_t>((__bridge void*)panel)};
  HDRSHOT_CHECK(std::ranges::count(protection->windows(), expected) == 1);
  // The border is primed by the real exclusion adapter before Qt first shows
  // it. A correct widget rectangle alone can hide Cocoa's default 640x480.
  auto* border = top_level("recordingBorder");
  HDRSHOT_CHECK(border && border->windowHandle() && !border->isVisible());
  auto* border_view = (__bridge NSView*)reinterpret_cast<void*>(border->internalWinId());
  auto* border_window = border_view.window;
  const auto frame = NSMakeRect(desktop.x(), NSMaxY(NSScreen.screens.firstObject.frame)
      - desktop.y() - desktop.height(), desktop.width(), desktop.height());
  const auto check_border = [&] {
    HDRSHOT_CHECK(border->geometry() == desktop && border->windowHandle()->geometry() == desktop);
    HDRSHOT_CHECK(border_view.window == border_window && NSEqualRects(border_window.frame, frame));
    const MacRecordingWindowIdentity identity{{1}, static_cast<std::uint32_t>(border_window.windowNumber),
        reinterpret_cast<std::uintptr_t>((__bridge void*)border_window)};
    HDRSHOT_CHECK(std::ranges::count(protection->windows(), identity) == 1);
  };
  check_border();
  backend.update(attempt, RecordingProtectionReady{protection->generation});
  qApp->processEvents();
  HDRSHOT_CHECK(border->isVisible());
  check_border();
  backend.update(attempt, RecordingCancelled{});
  backend.update(attempt, RecordingProtectionDrained{protection->generation});
  backend.update(attempt, RecordingReleased{});
}

void primary_top_edge_border_stays_above_the_menu_bar_without_lifting_controls() {
  const auto run = [](int top, bool overlaps_top_band) {
    RecordingBackend backend;
    backend.offered = {{true, true}, true, true};
    SaveSuccessFeedback feedback;
    MacQtRecordingWindowActivation activation;
    MacRecordingWindowExclusions exclusions;
    MacQtRecordingWindows windows(exclusions, {});
    RecordingOverlay overlay(backend, feedback, {}, &activation, RecordingHotkeyClockSample::now, &windows);
    QTemporaryDir folder;
    SettingsSnapshot settings;
    settings.default_save_folder = folder.path().toStdString();
    auto* screen = QApplication::primaryScreen();
    const auto desktop = screen->geometry();
    overlay.open({{screen, {{1}, {double(desktop.x()), double(desktop.y()),
                               double(desktop.width()), double(desktop.height())},
                            1.0, {desktop.width(), desktop.height()}}, 1}}, settings);
    auto* surface = top_level("recordingSelectionSurface");
    auto* toolbar = top_level("editorToolbar");
    HDRSHOT_CHECK(surface && toolbar);
    const auto native = [](QWidget* widget) -> NSWindow* {
      auto* view = (__bridge NSView*)reinterpret_cast<void*>(widget->internalWinId());
      return view.window;
    };
    const auto selection_level = native(surface).level;
    drag(surface, {0, top}, surface->rect().bottomRight() + QPoint(1, 1));
    auto* toolbar_carrier = native(toolbar);
    HDRSHOT_CHECK(toolbar->isVisible() && toolbar_carrier && toolbar_carrier.windowNumber > 0);
    const auto toolbar_number = toolbar_carrier.windowNumber;
    const auto toolbar_level = toolbar_carrier.level;
    const auto menu_level = CGWindowLevelForKey(kCGMainMenuWindowLevelKey);
    HDRSHOT_CHECK(toolbar_level < menu_level);
    overlay.toggle(RecordingClock::now());
    HDRSHOT_CHECK(backend.request && backend.request->resolved.selection.local_pixels.y == top);
    const auto attempt = backend.request->attempt;
    const auto protection = exclusions.protection(attempt);
    auto* border = top_level("recordingBorder");
    HDRSHOT_CHECK(protection && border && !border->isVisible());
    auto* carrier = native(border);
    HDRSHOT_CHECK(carrier && carrier.windowNumber > 0);
    const MacRecordingWindowIdentity expected{{1}, static_cast<std::uint32_t>(carrier.windowNumber),
        reinterpret_cast<std::uintptr_t>((__bridge void*)carrier)};
    const auto check = [&] {
      HDRSHOT_CHECK(native(border) == carrier && carrier.windowNumber == expected.number);
      HDRSHOT_CHECK(carrier.level == (overlaps_top_band ? menu_level + 1 : selection_level));
      HDRSHOT_CHECK(carrier.level < CGWindowLevelForKey(kCGPopUpMenuWindowLevelKey));
      HDRSHOT_CHECK(carrier.ignoresMouseEvents && !carrier.canBecomeKeyWindow);
      HDRSHOT_CHECK(native(toolbar) == toolbar_carrier && toolbar_carrier.windowNumber == toolbar_number &&
                    toolbar_carrier.level == toolbar_level);
      HDRSHOT_CHECK(std::ranges::count(protection->windows(), expected) == 1);
    };
    check();
    backend.update(attempt, RecordingProtectionReady{protection->generation});
    qApp->processEvents();
    HDRSHOT_CHECK(border->isVisible());
    check();
    backend.update(attempt, RecordingCancelled{});
    backend.update(attempt, RecordingProtectionDrained{protection->generation});
    backend.update(attempt, RecordingReleased{});
  };
  run(0, true);
  run(8, true);
  run(130, false);
}

void native_ids_can_follow_changes_without_ending_the_attempt() {
  MacRecordingWindowExclusions exclusions;
  const SessionId first{31}, next{32};
  const DisplayId display{9}, other{10};
  const MacRecordingWindowIdentity toolbar{display, 21, 0x2100};
  const MacRecordingWindowIdentity stop{display, 22, 0x2200};
  const MacRecordingWindowIdentity replacement{display, 32, 0x3200};
  const std::array registered{toolbar, stop, toolbar};
  const std::array wrong_display{toolbar, MacRecordingWindowIdentity{other, 22, 0x2200}};
  const std::array recycled_number{toolbar, MacRecordingWindowIdentity{display, 21, 0x4400}};

  HDRSHOT_CHECK(!exclusions.prepare(first, display, wrong_display));
  HDRSHOT_CHECK(!exclusions.prepare(first, display, recycled_number));
  const auto generation = exclusions.prepare(first, display, registered);
  HDRSHOT_CHECK(generation.has_value());
  const auto active = exclusions.protection(first);
  HDRSHOT_CHECK(active && active->attempt == first && active->display == display && active->generation == *generation);
  const auto initial = active->windows();
  HDRSHOT_CHECK(initial.size() == 2 && initial[0] == toolbar && initial[1] == stop);
  HDRSHOT_CHECK(!exclusions.prepare(next, display, registered));
  HDRSHOT_CHECK(!exclusions.protection(next));
  HDRSHOT_CHECK(!active->ready() && active->mark_ready() && active->ready() && !active->mark_ready());

  const std::array changed{toolbar, replacement, replacement, MacRecordingWindowIdentity{other, 50, 0x5000}};
  exclusions.update_windows(next, *generation, changed);
  exclusions.update_windows(first, *generation + 1, changed);
  exclusions.drain(first, *generation + 1);
  HDRSHOT_CHECK(active->windows() == initial && exclusions.protection(first) == active);
  exclusions.update_windows(first, *generation, changed);
  const auto updated = active->windows();
  HDRSHOT_CHECK(updated.size() == 2 && updated[0] == toolbar && updated[1] == replacement);
  exclusions.update_windows(first, *generation, {});
  HDRSHOT_CHECK(active->windows().empty() && active->ready());

  exclusions.drain(first, *generation);
  const auto next_generation = exclusions.prepare(next, display, {});
  HDRSHOT_CHECK(next_generation && *next_generation > *generation);
  exclusions.update_windows(first, *generation, registered);
  exclusions.drain(next, *generation);
  const auto current = exclusions.protection(next);
  HDRSHOT_CHECK(current && current->windows().empty() && !current->ready());
}

class UnusedFileStore final : public FileStorePort {
 public:
  std::atomic<int> calls{};

  Result<bool, Error> prepare_directory(const std::string&) override {
    ++calls;
    return FileStorePort::prepare_directory({});
  }

  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    ++calls;
    return Result<FileReceipt, Error>::failure(
        {ErrorCode::path_not_writable, "UnusedFileStore", Retryability::never, {}});
  }
};

void expired_startup_drains_registered_windows_before_release() {
  MacRecordingWindowExclusions exclusions;
  UnusedFileStore files;
  auto port = make_macos_recording_port(files, &exclusions);
  HDRSHOT_CHECK(port->capabilities().window_protection);
  HDRSHOT_CHECK(!make_macos_recording_port(files)->capabilities().window_protection);
  const SessionId attempt{6};
  const DisplayId display{9};
  const auto generation = exclusions.prepare(attempt, display, {});
  HDRSHOT_CHECK(generation.has_value());

  RecordingRequest request{};
  request.attempt = attempt;
  request.resolved.selection.display.id = display;
  request.first_frame_deadline = RecordingClock::now() - std::chrono::milliseconds(1);
  auto events = std::make_shared<std::vector<RecordingEvent>>();
  port->start(request, [events, attempt](SessionId actual_attempt, RecordingEvent event) {
    if (actual_attempt == attempt) events->push_back(std::move(event));
  });
  const auto deadline = RecordingClock::now() + std::chrono::seconds(3);
  while (RecordingClock::now() < deadline &&
         (events->empty() || !std::holds_alternative<RecordingReleased>(events->back()))) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  }

  HDRSHOT_CHECK(events->size() == 3);
  const auto* failure = std::get_if<RecordingFailure>(&events->front());
  const auto* drain = std::get_if<RecordingProtectionDrained>(&(*events)[1]);
  HDRSHOT_CHECK(failure && failure->error.safe_context.at("reason") == "first_frame_timeout");
  HDRSHOT_CHECK(drain && drain->generation == *generation);
  HDRSHOT_CHECK(std::holds_alternative<RecordingReleased>(events->back()));
  exclusions.drain(attempt, drain->generation);
  HDRSHOT_CHECK(!exclusions.protection(attempt) && files.calls == 0);
}

}  // namespace

int main(int argc, char** argv) {
  const bool hidden = argc == 2 && std::string_view(argv[1]) == "--hidden-only";
  if (argc > 1 && !hidden && !(argc == 2 && std::string_view(argv[1]) == "--synthetic")) return 2;
  if (hidden && (qgetenv("QT_QPA_PLATFORM") != "cocoa" ||
                 qgetenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM") != "1" ||
                 ![NSBundle.mainBundle.infoDictionary[@"LSBackgroundOnly"] boolValue])) return 77;
  QApplication application(argc, argv);
  hdrshot::QtUiLanguageRuntime language;
  if (!language.initialize(application, hdrshot::UiLanguage::english, [] { return hdrshot::UiLanguage::english; }))
    return 1;
  if (application.arguments().contains(QStringLiteral("--synthetic"))) {
    return hdrshot::test::run({
        {"Both themes and all source combinations leave the audio gap transparent",
         two_audio_buttons_leave_only_the_gap_transparent},
        {"Native IDs can change without ending the attempt", native_ids_can_follow_changes_without_ending_the_attempt},
        {"Expired startup drains the registered windows before Release",
         expired_startup_drains_registered_windows_before_release},
    });
  }
  if (QApplication::platformName() != QStringLiteral("cocoa") || !NSScreen.mainScreen) return 77;
  if (hidden) {
    if (NSApp.activationPolicy != NSApplicationActivationPolicyProhibited || NSApp.active || NSApp.keyWindow)
      return 77;
    int activations{};
    auto* count = &activations;
    auto* center = NSNotificationCenter.defaultCenter;
    auto* active = [center addObserverForName:NSApplicationDidBecomeActiveNotification object:NSApp
        queue:nil usingBlock:^(NSNotification*) { ++*count; }];
    auto* key = [center addObserverForName:NSWindowDidBecomeKeyNotification object:nil
        queue:nil usingBlock:^(NSNotification*) { ++*count; }];
    const int result = hdrshot::test::run({
        {"Hidden Stop is nonactivating and keeps its geometry",
         pointer_only_stop_is_a_nonactivating_native_panel},
        {"Audio stays keyboard-capable and preserves automatic per-pixel input",
         [] { audio_keeps_native_mouse_policy_and_keyboard_access(false); }},
        {"Hidden cast controls stay unzoomed through resize and native recreation",
         hidden_cast_controls_keep_normal_frames_across_native_recreation},
        {"Only the current application exclusion and exact hidden tickets protect cast panels",
         hidden_cast_requires_the_protected_attempt_and_original_owner},
        {"Native display checks and synchronous loss withdrawal protect the real host queue",
         native_display_and_media_gate_are_rechecked_before_show},
        {"A failed binding closes media before notifying the UI",
         hidden_cast_latches_native_loss_before_retiring},
        {"The background process never acquired activation or keyboard focus", [&] {
          HDRSHOT_CHECK(!activations && !NSApp.active && !NSApp.keyWindow);
          for (NSWindow* window in NSApp.windows) HDRSHOT_CHECK(!window.visible);
        }},
    });
    [center removeObserver:active];
    [center removeObserver:key];
    return result;
  }
  return hdrshot::test::run({
      {"Stop keeps pointer delivery and native geometry without activation",
       pointer_only_stop_is_a_nonactivating_native_panel},
      {"Hidden toolbar keeps automatic mouse hit testing through native prepare and drain",
       hidden_toolbar_registration_preserves_automatic_mouse_hit_testing},
      {"Priming audio preserves automatic hit testing through drain",
       [] { audio_keeps_native_mouse_policy_and_keyboard_access(true); }},
      {"Recording menus resize the original Cocoa panel and keep its capture exclusion",
       recording_menus_keep_the_original_toolbar_panel_and_window_number},
      {"A primary top-band border sits above the menu bar without lifting controls",
       primary_top_edge_border_stays_above_the_menu_bar_without_lifting_controls},
  });
}

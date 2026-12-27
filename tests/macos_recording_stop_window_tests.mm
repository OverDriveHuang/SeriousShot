#include "platform/macos/macos_qt_window_activation.hpp"
#include "platform/macos/macos_recording_port.hpp"
#include "ui/qt/recording_overlay.hpp"
#include "recording_overlay_test_support.hpp"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <QApplication>
#include <QTemporaryDir>
#include <QToolButton>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <array>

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
  auto* audio = toolbar->findChild<QComboBox*>("recordingAudio");
  auto* mode = toolbar->findChild<QComboBox*>("recordingRange");
  auto* begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
  HDRSHOT_CHECK(audio && mode && begin && begin->isEnabled());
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
  for (auto* combo : {audio, mode}) {
    NSRect first{};
    for (int open = 0; open < 2; ++open) {
      combo->showPopup();
      qApp->processEvents();
      auto* list = check_open_menu(toolbar, combo);
      HDRSHOT_CHECK(toolbar->internalWinId() == id && view.window == panel && panel.windowNumber == number);
      HDRSHOT_CHECK([initial_windows isEqualToSet:visible_windows()]);
      HDRSHOT_CHECK(NSHeight(panel.frame) > NSHeight(collapsed) && global_rect(begin) == original);
      const auto menu_frame = global_rect(list->parentWidget());
      const auto native_menu = NSMakeRect(menu_frame.x(), NSMaxY(NSScreen.screens.firstObject.frame) -
          menu_frame.y() - menu_frame.height(), menu_frame.width(), menu_frame.height());
      HDRSHOT_CHECK(NSContainsRect(panel.frame, native_menu));
      if (open == 0) first = panel.frame;
      else HDRSHOT_CHECK(NSEqualRects(first, panel.frame));
      combo->hidePopup();
      qApp->processEvents();
      HDRSHOT_CHECK(!visible_menu(toolbar) && NSEqualRects(panel.frame, collapsed));
    }
  }

  drag(surface, {1, 1}, surface->rect().bottomRight() - QPoint(1, 1));
  const auto bottom_anchor = global_rect(begin);
  audio->showPopup();
  auto* audio_list = check_open_menu(toolbar, audio);
  const auto menu_frame = global_rect(audio_list->parentWidget());
  HDRSHOT_CHECK(menu_frame.bottom() < bottom_anchor.top());
  const auto expanded_frame = panel.frame;
  auto* permission = toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
  HDRSHOT_CHECK(permission && !permission->isVisible());
  backend.defer_queries = true;
  for (const int row : {0, 1}) {
    click_audio_row(*audio_list, row);
    HDRSHOT_CHECK(backend.pending.size() == 1);
    auto [query, complete] = std::move(backend.pending.front());
    backend.pending.clear();
    HDRSHOT_CHECK((query.audio == RecordingAudioSelection{true, row == 1}));
    HDRSHOT_CHECK(!begin->isEnabled() && !permission->isVisible() && backend.permission_requests == 0);
    HDRSHOT_CHECK(visible_menu(toolbar) == audio_list && global_rect(begin) == bottom_anchor);
    HDRSHOT_CHECK(global_rect(audio_list->parentWidget()) == menu_frame && NSEqualRects(panel.frame, expanded_frame));
    RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
    qApp->processEvents();
    HDRSHOT_CHECK(begin->isEnabled() && !permission->isVisible() && backend.permission_requests == 0);
    HDRSHOT_CHECK(visible_menu(toolbar) == audio_list && global_rect(begin) == bottom_anchor);
    HDRSHOT_CHECK(global_rect(audio_list->parentWidget()) == menu_frame && NSEqualRects(panel.frame, expanded_frame));
    HDRSHOT_CHECK(view.window == panel && panel.windowNumber == number);
  }
  backend.defer_queries = false;
  audio->hidePopup();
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
  QApplication application(argc, argv);
  if (application.arguments().contains(QStringLiteral("--synthetic"))) {
    return hdrshot::test::run({
        {"Native IDs can change without ending the attempt", native_ids_can_follow_changes_without_ending_the_attempt},
        {"Expired startup drains the registered windows before Release",
         expired_startup_drains_registered_windows_before_release},
    });
  }
  if (QApplication::platformName() != QStringLiteral("cocoa") || !NSScreen.mainScreen) return 77;
  return hdrshot::test::run({
      {"Stop keeps pointer delivery and native geometry without activation",
       pointer_only_stop_is_a_nonactivating_native_panel},
      {"Hidden toolbar keeps automatic mouse hit testing through native prepare and drain",
       hidden_toolbar_registration_preserves_automatic_mouse_hit_testing},
      {"Recording menus resize the original Cocoa panel and keep its capture exclusion",
       recording_menus_keep_the_original_toolbar_panel_and_window_number},
      {"A primary top-band border sits above the menu bar without lifting controls",
       primary_top_edge_border_stays_above_the_menu_bar_without_lifting_controls},
  });
}

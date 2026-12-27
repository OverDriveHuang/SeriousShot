#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "application/capture_interaction_session.hpp"
#include "platform/qt/qt_capture_recording_exclusion.hpp"
#include "platform/qt/qt_export_task_executor.hpp"
#include "ports/window_catalog_port.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include "ui/qt/qt_recording_window_port.hpp"
#include "recording_overlay_test_support.hpp"

#include <QApplication>
#include <QComboBox>
#include <QCursor>
#include <QAbstractItemView>
#include <QElapsedTimer>
#include <QEnterEvent>
#include <QFrame>
#include <QImage>
#include <QLabel>
#include <QListView>
#include <QThread>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QScreen>
#include <QTemporaryDir>
#include <QToolButton>
#include <QWheelEvent>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#include <algorithm>
#include <array>
#include <future>
#include <limits>
#include <map>
#include <utility>

namespace {
using namespace hdrshot;

using namespace hdrshot::recording_test;

void escape(QWidget* widget, bool repeat = false) {
  QKeyEvent event(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier, {}, repeat);
  QApplication::sendEvent(widget, &event);
  qApp->processEvents();
}

class RecordingActivation final : public QtWindowActivationPort {
 public:
  void activate(QWidget& window) override { last = &window; }
  void watch_outside_menu_clicks(std::function<void()> dismiss) override {
    *outside_click = std::move(dismiss);
  }
  void prepare_recording_stop(QWidget& window) override {
    stop_window = &window;
    if (displace_prepared_action)
      action_frames[&window] = window.geometry().translated(180, 90);
  }
  void set_overlay_geometry(QWidget& window, const QRect& geometry) override {
    if (window.objectName() == "recordingStatusWindow") {
      hud_frame = geometry;
      if (retain_qt_hud_origin) {
        window.resize(geometry.size());
        return;
      }
    }
    if (window.objectName() == "recordingStopWindow" || window.objectName() == "recordingPauseWindow") {
      action_frames[&window] = geometry;
      ++action_placements;
    }
    window.setGeometry(geometry);
  }
  QRect hud_frame;
  std::map<QWidget*, QRect> action_frames;
  int action_placements{};
  bool retain_qt_hud_origin{};
  bool displace_prepared_action{};
  QPointer<QWidget> last;
  QPointer<QWidget> stop_window;
  std::shared_ptr<std::function<void()>> outside_click = std::make_shared<std::function<void()>>();
};

class RecordingWindows final : public QtRecordingWindowPort {
 public:
  void set_window(RecordingWindowRole role, QWidget* window, DisplayId id) override {
    widgets[static_cast<std::size_t>(role)] = window;
    if (window) HDRSHOT_CHECK(id == DisplayId{1});
  }
  void begin_selection_handoff(QWidget& window) override {
    handoff = &window;
    window.setAttribute(Qt::WA_TransparentForMouseEvents);
  }
  void end_selection_handoff(QWidget& window) override {
    HDRSHOT_CHECK(handoff == &window);
    window.setAttribute(Qt::WA_TransparentForMouseEvents, false);
    handoff.clear();
  }
  bool can_exclude_border() const override { return true; }
  std::optional<RecordingProtectionGeneration> prepare_attempt(SessionId attempt, DisplayId display) override {
    HDRSHOT_CHECK(display == DisplayId{1});
    prepared_attempt = attempt;
    ++prepares;
    for (const auto role : {RecordingWindowRole::selection, RecordingWindowRole::border,
                           RecordingWindowRole::toolbar, RecordingWindowRole::timer,
                           RecordingWindowRole::stop, RecordingWindowRole::pause})
      HDRSHOT_CHECK(get(role) && get(role)->windowHandle());
    for (const auto role : {RecordingWindowRole::border, RecordingWindowRole::timer,
                           RecordingWindowRole::stop, RecordingWindowRole::pause})
      HDRSHOT_CHECK(!get(role)->isVisible());
    return allow_protection ? std::optional{generation} : std::nullopt;
  }
  void drain_attempt(SessionId attempt, RecordingProtectionGeneration drained) override {
    HDRSHOT_CHECK(attempt == prepared_attempt && drained == generation);
    HDRSHOT_CHECK(!get(RecordingWindowRole::timer)->isVisible() &&
                  !get(RecordingWindowRole::stop)->isVisible() &&
                  !get(RecordingWindowRole::pause)->isVisible());
    ++drains;
  }
  bool reduced_motion() const override { return reduce_motion; }

  QWidget* get(RecordingWindowRole role) const { return widgets[static_cast<std::size_t>(role)]; }

  std::array<QPointer<QWidget>, static_cast<std::size_t>(RecordingWindowRole::count)> widgets;
  QPointer<QWidget> handoff;
  SessionId prepared_attempt;
  RecordingProtectionGeneration generation{37};
  int prepares{};
  int drains{};
  bool allow_protection{true};
  bool reduce_motion{};
};

class RecordingCatalog final : public WindowCatalogPort {
 public:
  void snapshot_windows(const SnapshotWindowsRequest& request, Completion completion) override {
    requests.push_back(request);
    completions.push_back(std::move(completion));
    if (synchronous) complete(completions.size() - 1, *synchronous);
  }

  void cancel(SessionId session, OperationId operation) override {
    cancelled.emplace_back(session, operation);
  }

  void complete(std::size_t index, std::vector<WindowCandidate> candidates) {
    HDRSHOT_CHECK(index < requests.size() && completions[index]);
    auto completion = std::move(completions[index]);
    const auto& request = requests[index];
    completion(Result<WindowSnapshot, Error>::success(
        {request.session_id, request.operation_id, request.displays.generation, std::move(candidates)}));
  }

  void fail(std::size_t index, Error error = {ErrorCode::capture_failed, "test", Retryability::never, {}}) {
    HDRSHOT_CHECK(index < requests.size() && completions[index]);
    auto completion = std::move(completions[index]);
    completion(Result<WindowSnapshot, Error>::failure(std::move(error)));
  }

  void check_cancelled(std::size_t index) const {
    const auto& request = requests.at(index);
    HDRSHOT_CHECK((std::ranges::find(cancelled, std::pair{request.session_id, request.operation_id}) !=
                   cancelled.end()));
  }

  std::vector<SnapshotWindowsRequest> requests;
  std::vector<Completion> completions;
  std::vector<std::pair<SessionId, OperationId>> cancelled;
  std::optional<std::vector<WindowCandidate>> synchronous;
};

RecordingScreen primary_recording_screen() {
  auto* screen = QApplication::primaryScreen();
  const auto desktop = screen->geometry();
  return {screen, {{1}, {double(desktop.x()), double(desktop.y()), double(desktop.width()), double(desktop.height())},
                   2.0, {desktop.width() * 2, desktop.height() * 2}, DisplayDynamicRange::hdr}, 1};
}

struct Fixture {
  RecordingBackend backend;
  SaveSuccessFeedback feedback;
  RecordingActivation activation;
  RecordingWindows windows;
  RecordingOverlay overlay;
  QTemporaryDir temp;
  SettingsSnapshot prefs;
  std::vector<RecordingScreen> screens;
  QPointer<QWidget> surface;
  QWidget* toolbar{};
  QWidget* hud{};
  QToolButton* begin{};
  QToolButton* stop{};
  QToolButton* pause{};
  QToolButton* cancel{};
  QComboBox* mode{};
  QComboBox* audio{};
  explicit Fixture(std::function<RecordingHotkeyClockSample()> clock =
                       RecordingHotkeyClockSample::now, bool native_windows = false,
                   RecordingPortCapabilities offered = {}, RecordingCatalog* catalog = nullptr,
                   std::function<void()> before_catalog_query = {},
                   std::function<std::vector<RecordingScreen>()> current_screens = {})
      : overlay(backend, feedback, {}, &activation, std::move(clock), native_windows ? &windows : nullptr) {
    backend.offered = offered;
    prefs.default_save_folder = temp.path().toStdString();
    screens = {primary_recording_screen()};
    if (catalog || current_screens) {
      overlay.open(screens, prefs, {
          SessionId{501}, catalog, std::move(before_catalog_query), std::move(current_screens)});
    } else {
      overlay.open(screens, prefs);
    }
    find_surface();
    for (auto* widget : QApplication::topLevelWidgets()) {
      if (widget->objectName() == "editorToolbar") toolbar = widget;
    }
    HDRSHOT_CHECK(surface && toolbar);
    hud = top_level("recordingStatusWindow");
    begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
    stop = top_level("recordingStopWindow")->findChild<QToolButton*>("recordingStopButton");
    pause = top_level("recordingPauseWindow")->findChild<QToolButton*>("recordingPauseButton");
    cancel = toolbar->findChild<QToolButton*>("recordingCancelButton");
    mode = toolbar->findChild<QComboBox*>("recordingRange");
    audio = toolbar->findChild<QComboBox*>("recordingAudio");
    HDRSHOT_CHECK(hud && begin && stop && pause && cancel && mode && audio);
  }
  void find_surface() {
    surface.clear();
    for (auto* widget : QApplication::topLevelWidgets()) {
      if (widget->objectName() == "recordingSelectionSurface" && widget->isVisible()) surface = widget;
    }
    HDRSHOT_CHECK(surface);
  }

  void select() {
    drag(surface, {31, 41}, {286, 192});
    HDRSHOT_CHECK(toolbar->isVisible() && begin->isEnabled());
  }
  void reopen() {
    if (overlay.selecting()) escape(surface);
    HDRSHOT_CHECK(!overlay.busy());
    overlay.open(screens, prefs);
    find_surface();
  }
};

constexpr QPoint window_point{100, 90};
constexpr PixelRect front_window{160, 140, 180, 120};
constexpr PixelRect back_window{120, 100, 420, 300};
constexpr WindowCandidate front_candidate{1, DisplayId{1}, front_window, 0};
constexpr WindowCandidate back_candidate{2, DisplayId{1}, back_window, 1};

void hover_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseMove, at, Qt::NoButton, Qt::NoButton);
}

void press_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
}

void release_recording_surface(QWidget* surface, QPoint at) {
  mouse(surface, QEvent::MouseButtonRelease, at, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
}

void check_recording_roi(const Fixture& f, PixelRect expected) {
  HDRSHOT_CHECK(f.backend.pending.size() == 1);
  const auto& selection = f.backend.pending.front().first.selection;
  HDRSHOT_CHECK(selection.display.id == DisplayId{1} && selection.local_pixels == expected);
}

QWidget* recording_surface_on(const RecordingScreen& screen) {
  for (auto* widget : QApplication::topLevelWidgets())
    if (widget->isVisible() && widget->objectName() == "recordingSelectionSurface" &&
        widget->geometry() == screen.screen->geometry()) return widget;
  return nullptr;
}

void open_dual_recording(Fixture& f, RecordingCatalog& catalog, int trigger) {
  HDRSHOT_CHECK(QGuiApplication::platformName() == "offscreen");
  const auto screens = QGuiApplication::screens();
  HDRSHOT_CHECK(screens.size() == 2 && screens.front() == QApplication::primaryScreen());
  escape(f.surface);
  f.backend.defer_queries = true;
  auto right = primary_recording_screen();
  right.screen = screens.at(1);
  const auto bounds = right.screen->geometry();
  HDRSHOT_CHECK(screens.front()->geometry().right() + 1 == bounds.left());
  right.display.id = {2};
  right.display.desktop_frame_points = {double(bounds.x()), double(bounds.y()),
                                         double(bounds.width()), double(bounds.height())};
  right.display.capture_size_px = {bounds.width() * 2, bounds.height() * 2};
  f.screens.push_back(right);

  // Cursor movement is confined to the offscreen plugin's two virtual displays.
  QCursor::setPos(screens.at(trigger)->geometry().center());
  HDRSHOT_CHECK(QGuiApplication::screenAt(QCursor::pos()) == screens.at(trigger));
  const auto open = [&] { f.overlay.open(f.screens, f.prefs, {SessionId{505}, &catalog}); };
  auto request = trigger == 0 ? f.overlay.prepare_panel_request(open, [] {})
                              : f.overlay.prepare_hotkey(RecordingClock::now(), open, [] {});
  HDRSHOT_CHECK(bool(request));
  request();
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  const auto& displays = catalog.requests.front().displays.displays;
  HDRSHOT_CHECK(displays.size() == 2);
  for (const auto& screen : f.screens) {
    HDRSHOT_CHECK(recording_surface_on(screen));
    HDRSHOT_CHECK(std::ranges::find(displays, screen.display) != displays.end());
  }
}

void first_press_picks_the_display_for_drag_or_window_click() {
  enum class Gesture { manual_drag, drag_from_window, click_window };
  for (const auto target : {1, 0}) {
    for (const auto gesture : {Gesture::manual_drag, Gesture::drag_from_window, Gesture::click_window}) {
      RecordingCatalog catalog;
      Fixture f;
      open_dual_recording(f, catalog, 1 - target);
      if (gesture != Gesture::manual_drag) {
        catalog.complete(0, {front_candidate, {2, DisplayId{2}, back_window, 1}});
        qApp->processEvents();
      }
      const auto& screen = f.screens.at(target);
      auto* surface = recording_surface_on(screen);
      HDRSHOT_CHECK(surface);
      QCursor::setPos(surface->mapToGlobal(window_point));
      hover_recording_surface(surface, window_point);
      HDRSHOT_CHECK(f.backend.pending.empty());
      press_recording_surface(surface, window_point);
      HDRSHOT_CHECK(!f.toolbar->isVisible() && f.backend.pending.empty());

      PixelRect expected = target == 1 ? back_window : front_window;
      QPoint end = window_point;
      if (gesture != Gesture::click_window) {
        // Qt keeps the grab on the originating surface across the seam.
        end = {target == 1 ? -50 : surface->width() + 50, 192};
        QCursor::setPos(surface->mapToGlobal(end));
        HDRSHOT_CHECK(QGuiApplication::screenAt(QCursor::pos()) == f.screens.at(1 - target).screen.data());
        mouse(surface, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
        expected = target == 1 ? PixelRect{0, 180, 200, 204}
                               : PixelRect{200, 180, screen.display.capture_size_px.width - 200, 204};
      }
      release_recording_surface(surface, end);
      HDRSHOT_CHECK(f.toolbar->isVisible() && f.backend.pending.size() == 1);
      const auto& selection = f.backend.pending.front().first.selection;
      HDRSHOT_CHECK(selection.display == screen.display && selection.local_pixels == expected);
      escape(surface);
    }
  }
}

void abandoned_first_press_allows_a_different_display() {
  for (const bool cancelled : {false, true}) {
    RecordingCatalog catalog;
    Fixture f;
    open_dual_recording(f, catalog, 0);
    auto* right = recording_surface_on(f.screens.back());
    HDRSHOT_CHECK(right);
    press_recording_surface(right, window_point);
    if (cancelled) {
      QEvent ungrab(QEvent::UngrabMouse);
      QApplication::sendEvent(right, &ungrab);
      release_recording_surface(right, {286, 192});
    } else {
      release_recording_surface(right, window_point);
    }
    HDRSHOT_CHECK(f.backend.pending.empty());
    auto* left = recording_surface_on(f.screens.front());
    HDRSHOT_CHECK(left);
    drag(left, {31, 41}, {286, 192});
    check_recording_roi(f, {62, 82, 510, 302});
    escape(left);
  }
}

// Fixture geometry is in logical points. Sample the centre of each point in
// the original grab, without rescaling its colours or its alpha channel.
QColor logical_pixel(const QImage& image, int x, int y) {
  const auto scale = image.devicePixelRatio();
  const QPoint pixel{static_cast<int>((x + 0.5) * scale), static_cast<int>((y + 0.5) * scale)};
  HDRSHOT_CHECK(image.rect().contains(pixel));
  return image.pixelColor(pixel);
}

QColor logical_pixel(const QImage& image, QPoint point) {
  return logical_pixel(image, point.x(), point.y());
}

void check_recording_selection_paint(const QImage& image, QRect box, bool confirmed = false) {
  HDRSHOT_CHECK(QRect(QPoint(), image.deviceIndependentSize().toSize()).contains(box.adjusted(0, 0, 0, 1)));
  const QColor red("#D32F2F");
  const QColor shade(0, 0, 0, 86);
  const int x = box.left() + box.width() / 4;
  const int y = box.top() + box.height() / 4;
  // The fixture maps four capture pixels to two logical points.
  for (int inset : {0, 1}) {
    HDRSHOT_CHECK(logical_pixel(image, box.left() + inset, y) == red);
    HDRSHOT_CHECK(logical_pixel(image, box.right() - inset, y) == red);
    HDRSHOT_CHECK(logical_pixel(image, x, box.top() + inset) == red);
    HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() - inset) == red);
  }
#ifdef Q_OS_WIN
  const QColor interior(0, 0, 0, 1);  // Nonzero alpha keeps a layered HWND hittable.
#else
  const QColor interior(Qt::transparent);
#endif
  HDRSHOT_CHECK(logical_pixel(image, box.left() + 2, y) == interior);
  HDRSHOT_CHECK(logical_pixel(image, box.right() - 2, y) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.top() + 2) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() - 2) == interior);
  HDRSHOT_CHECK(logical_pixel(image, box.center()) == interior);
  HDRSHOT_CHECK(logical_pixel(image, x, box.bottom() + 1) == shade);
  HDRSHOT_CHECK(logical_pixel(image, box.center().x(), box.bottom() + 1) == (confirmed ? red : shade));
}

void original_recording_open_keeps_manual_click_and_short_drag() {
  Fixture f;
  f.backend.defer_queries = true;
  hover_recording_surface(f.surface, window_point);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  press_recording_surface(f.surface, window_point);
  mouse(f.surface, QEvent::MouseMove, window_point + QPoint(50, 40), Qt::NoButton, Qt::LeftButton);
  check_recording_selection_paint(f.surface->grab().toImage(), {window_point, QSize(50, 40)});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  drag(f.surface, window_point, window_point + QPoint(1, 2));
  check_recording_roi(f, {200, 180, 2, 4});
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

void catalog_hover_previews_then_click_commits_the_front_window_once() {
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(catalog.requests.size() == 1 && catalog.requests[0].session_id == SessionId{501});
  HDRSHOT_CHECK(catalog.requests[0].displays.displays.size() == 1 &&
                catalog.requests[0].displays.displays[0] == f.screens[0].display);
  const auto idle = f.surface->grab().toImage();
  constexpr WindowCandidate edge_candidate{3, DisplayId{1}, {0, 0, 100, 80}, 2};
  catalog.complete(0, {back_candidate, edge_candidate, front_candidate});
  qApp->processEvents();

  const QRect front_box(80, 70, 90, 60);
  hover_recording_surface(f.surface, window_point);
  const auto hover = f.surface->grab().toImage();
  check_recording_selection_paint(hover, front_box);
  for (const auto point : {QPoint(112, 85), QPoint(153, 112), window_point}) {
    hover_recording_surface(f.surface, point);
    HDRSHOT_CHECK(f.surface->grab().toImage() == hover);
  }
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  hover_recording_surface(f.surface, {280, 230});
  HDRSHOT_CHECK(f.surface->grab().toImage() == idle);

  hover_recording_surface(f.surface, {10, 10});
  check_recording_selection_paint(f.surface->grab().toImage(), {0, 0, 50, 40});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());

  // Leave must clear the uncommitted candidate without selecting or querying.
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(f.surface, &leave);
  HDRSHOT_CHECK(f.surface->grab().toImage() == idle);
  press_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.surface->grab().toImage() == hover &&
                f.backend.pending.empty() && !f.toolbar->isVisible());
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
  check_recording_selection_paint(f.surface->grab().toImage(), front_box, true);
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

#ifdef Q_OS_WIN
// Offscreen sendEvent tests bypass the layered HWND's per-pixel hit test.
// Run explicitly on an interactive desktop with --windows-hover-hit-test.
void windows_hover_hit_test() {
  HDRSHOT_CHECK(QGuiApplication::platformName() == "windows");
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, true, {}, &catalog);
  f.backend.defer_queries = true;
  const auto screen = f.screens.front().screen->availableGeometry();
  f.surface->setGeometry(QRect(screen.topLeft() + QPoint(20, 20), QSize(360, 240)));
  f.surface->raise();
  const auto size = f.screens.front().display.capture_size_px;
  const PixelRect candidate{size.width / 4, size.height / 4, size.width / 2, size.height / 2};
  catalog.complete(0, {{1, DisplayId{1}, candidate, 0}});
  qApp->processEvents();
  const auto hwnd = reinterpret_cast<HWND>(f.surface->winId());
  const auto check_hit = [&](QPoint point) {
    const auto scale = f.surface->devicePixelRatioF();
    POINT native{qRound(point.x() * scale), qRound(point.y() * scale)};
    HDRSHOT_CHECK(ClientToScreen(hwnd, &native));
    HDRSHOT_CHECK(WindowFromPoint(native) == hwnd);
  };
  hover_recording_surface(f.surface, {10, 10});
  qApp->processEvents();
  check_hit(window_point);
  for (int i = 0; i < 24; ++i) {
    const QPoint point(108 + i * 6, 95 + i);
    check_hit(point);
    hover_recording_surface(f.surface, point);
    qApp->processEvents();
    check_hit(point);
    check_hit({300, 170});  // Outside the candidate, still inside the shade.
  }
  HDRSHOT_CHECK(catalog.requests.size() == 1 && f.backend.pending.empty());
  check_hit(window_point);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  qApp->processEvents();
  check_recording_roi(f, candidate);
  check_hit(window_point);
  const auto& [query, complete] = f.backend.pending.front();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  qApp->processEvents();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.windows.handoff);
  const auto attempt = f.backend.request->attempt;
  f.cancel->click();
  f.backend.update(attempt, RecordingCancelled{});
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && !f.windows.handoff);
  check_hit(window_point);
}
#endif

void crossing_the_candidate_threshold_keeps_manual_drag_after_moving_back() {
  RecordingCatalog catalog;
  catalog.synchronous = std::vector{front_candidate};
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  qApp->processEvents();
  hover_recording_surface(f.surface, window_point);
  const auto hover = f.surface->grab().toImage();
  press_recording_surface(f.surface, window_point);
  const auto across_threshold = window_point + QPoint(8, 3);
  mouse(f.surface, QEvent::MouseMove, across_threshold, Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(f.surface->grab().toImage() != hover &&
                f.backend.pending.empty() && !f.toolbar->isVisible());
  mouse(f.surface, QEvent::MouseMove, window_point + QPoint(50, 40), Qt::NoButton, Qt::LeftButton);
  check_recording_selection_paint(f.surface->grab().toImage(), {window_point, QSize(50, 40)});
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  const auto close_to_anchor = window_point + QPoint(2, 3);
  mouse(f.surface, QEvent::MouseMove, close_to_anchor, Qt::NoButton, Qt::LeftButton);
  release_recording_surface(f.surface, close_to_anchor);
  check_recording_roi(f, {200, 180, 4, 6});
  HDRSHOT_CHECK(f.toolbar->isVisible());
}

void empty_failed_and_blocked_catalogs_keep_short_manual_drags() {
  enum class CatalogResult { empty, failed, blocked };
  for (const auto result : {CatalogResult::empty, CatalogResult::failed, CatalogResult::blocked}) {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    if (result == CatalogResult::failed) {
      catalog.fail(0);
    } else if (result == CatalogResult::blocked) {
      auto blocker = front_candidate;
      blocker.role = WindowHitRole::blocker;
      catalog.complete(0, {back_candidate, blocker});
    } else {
      catalog.complete(0, {});
    }
    qApp->processEvents();
    press_recording_surface(f.surface, window_point);
    release_recording_surface(f.surface, window_point);
    HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
    drag(f.surface, window_point, window_point + QPoint(1, 2));
    check_recording_roi(f, {200, 180, 2, 4});
  }
}

void late_catalog_cannot_steal_a_manual_press_and_old_open_cannot_replace_new() {
  {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    press_recording_surface(f.surface, window_point);
    catalog.complete(0, {front_candidate});
    qApp->processEvents();
    HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
    release_recording_surface(f.surface, window_point + QPoint(1, 2));
    check_recording_roi(f, {200, 180, 2, 4});
  }
  {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    escape(f.surface);
    catalog.check_cancelled(0);
    f.overlay.open(f.screens, f.prefs, {SessionId{502}, &catalog});
    f.find_surface();
    HDRSHOT_CHECK(catalog.requests.size() == 2 && catalog.requests[1].session_id == SessionId{502});
    catalog.complete(1, {front_candidate});
    catalog.complete(0, {back_candidate});
    qApp->processEvents();
    press_recording_surface(f.surface, window_point);
    release_recording_surface(f.surface, window_point);
    check_recording_roi(f, front_window);
  }
}

void settings_pause_cancels_pending_catalog_and_refreshes_once_on_return() {
  RecordingCatalog catalog;
  int refreshes = 0;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog, [&] { ++refreshes; });
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(refreshes == 1);
  press_recording_surface(f.surface, window_point);
  f.overlay.set_settings_active(true);
  catalog.check_cancelled(0);
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  HDRSHOT_CHECK(!f.surface->isVisible() && f.backend.pending.empty());
  f.overlay.set_settings_active(false);
  qApp->processEvents();
  HDRSHOT_CHECK(f.surface->isVisible() && refreshes == 2 && catalog.requests.size() == 2);
  release_recording_surface(f.surface, window_point + QPoint(20, 20));
  HDRSHOT_CHECK(f.backend.pending.empty());
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void display_topology_invalidates_installed_catalog_and_discards_pressed_gesture() {
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
  f.backend.defer_queries = true;
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  auto moved = f.screens;
  moved.front().display.desktop_frame_points.x -= 125;
  f.overlay.update_displays(moved, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 2);
  HDRSHOT_CHECK(catalog.requests[0].displays.generation != catalog.requests[1].displays.generation);
  HDRSHOT_CHECK(catalog.requests[1].displays.displays[0].desktop_frame_points ==
                moved.front().display.desktop_frame_points);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty() && !f.toolbar->isVisible());
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void catalog_rejects_a_mixed_qt_and_quartz_topology() {
  auto native_screen = primary_recording_screen();
  const auto aligned = native_screen.display.desktop_frame_points;
  native_screen.catalog_frame_points = aligned;
  RecordingCatalog catalog;
  Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog, {},
            [&] { return std::vector{native_screen}; });
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(catalog.requests.size() == 1);

  // The Quartz provider has advanced before Qt and the Mac notification's
  // update_displays call. The Qt event must retire the old request immediately.
  native_screen.catalog_frame_points->x -= 125;
  auto* screen = native_screen.screen.data();
  HDRSHOT_CHECK(QMetaObject::invokeMethod(
      screen, "geometryChanged", Qt::DirectConnection, Q_ARG(QRect, screen->geometry())));
  catalog.check_cancelled(0);
  catalog.complete(0, {back_candidate});
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  HDRSHOT_CHECK(f.backend.pending.empty());

  // Exercise notification reconciliation while the fresh source disagrees,
  // followed by a coherent snapshot. Only that snapshot can reach the catalog.
  f.overlay.update_displays(std::span{&native_screen, 1}, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 1);
  native_screen.catalog_frame_points = aligned;
  f.overlay.update_displays(std::span{&native_screen, 1}, RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(catalog.requests.size() == 2 &&
                catalog.requests[1].displays.displays[0].desktop_frame_points == aligned);
  catalog.complete(1, {front_candidate});
  qApp->processEvents();
  press_recording_surface(f.surface, window_point);
  release_recording_surface(f.surface, window_point);
  check_recording_roi(f, front_window);
}

void reopened_catalog_retries_a_retiring_worker_once() {
  using namespace std::chrono_literals;
  const Error busy{ErrorCode::precondition_failed, "test", Retryability::never,
                   {{"reason", "metadata_query_busy"}}};
  const auto wait_for_retry = [] {
    QEventLoop delay;
    QTimer::singleShot(400ms, &delay, &QEventLoop::quit);
    delay.exec();
  };
  for (const bool worker_recovers : {true, false}) {
    RecordingCatalog catalog;
    Fixture f(RecordingHotkeyClockSample::now, false, {}, &catalog);
    f.backend.defer_queries = true;
    escape(f.surface);
    catalog.check_cancelled(0);
    f.overlay.open(f.screens, f.prefs, {SessionId{502}, &catalog});
    f.find_surface();
    HDRSHOT_CHECK(catalog.requests.size() == 2);

    catalog.fail(1, busy);
    qApp->processEvents();
    HDRSHOT_CHECK(catalog.requests.size() == 2);
    catalog.complete(0, {back_candidate});
    wait_for_retry();
    HDRSHOT_CHECK(catalog.requests.size() == 3);
    const auto& retry = catalog.requests[2];
    HDRSHOT_CHECK(retry.session_id == SessionId{502} &&
                  retry.operation_id != catalog.requests[1].operation_id &&
                  retry.displays == catalog.requests[1].displays);
    if (worker_recovers) {
      catalog.complete(2, {front_candidate});
      qApp->processEvents();
      press_recording_surface(f.surface, window_point);
      release_recording_surface(f.surface, window_point);
      check_recording_roi(f, front_window);
    } else {
      catalog.fail(2, busy);
      wait_for_retry();
      HDRSHOT_CHECK(catalog.requests.size() == 3);
      drag(f.surface, window_point, window_point + QPoint(1, 2));
      check_recording_roi(f, {200, 180, 2, 4});
    }
  }
}

void selecting_cancel_and_escape_cover_focused_widgets() {
  {
    Fixture f;
    escape(f.surface);
    HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible()) && !f.toolbar->isVisible());
  }
  for (int target : {0, 1, 2}) {
    Fixture f; f.select();
    auto* separator = f.toolbar->findChild<QFrame*>("recordingCancelSeparator");
    HDRSHOT_CHECK(separator && separator->isVisible() && separator->property("toolbarSeparator").toBool());
    HDRSHOT_CHECK(f.cancel->property("cancelAction").toBool());
    HDRSHOT_CHECK(f.cancel->property("toolbarSymbol").toString() == "cancel");
    HDRSHOT_CHECK(separator->geometry().right() < f.cancel->geometry().left());
    QWidget* focused = target == 0 ? static_cast<QWidget*>(f.begin) : target == 1 ? static_cast<QWidget*>(f.mode) : static_cast<QWidget*>(f.toolbar);
    focused->setFocus(); escape(focused);
    HDRSHOT_CHECK(!f.overlay.busy() && !f.toolbar->isVisible() && (!f.surface || !f.surface->isVisible()));
  }
  { Fixture f; f.select(); f.cancel->click(); HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible())); }
}

void popup_escape_is_consumed_before_selection_escape() {
  Fixture f; f.select();
  f.mode->showPopup(); qApp->processEvents();
  auto* list = check_open_menu(f.toolbar, f.mode);
  escape(list);
  HDRSHOT_CHECK(f.overlay.selecting() && f.surface->isVisible() && f.toolbar->isVisible());
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !f.backend.request);
  escape(f.mode);
  HDRSHOT_CHECK(!f.overlay.busy());
}

void popup_commits_the_shared_list_selection_once() {
  Fixture f;
  std::vector<RecordingRange> saved;
  f.overlay.set_range_confirmed_handler([&](auto range) { saved.push_back(range); });
  auto setup = f.prefs;
  setup.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  f.overlay.apply_settings(setup);
  f.select();
  int commits = 0;
  QObject::connect(f.mode, &QComboBox::currentIndexChanged, f.mode, [&](int) { ++commits; });
  f.mode->showPopup();
  auto* list = check_open_menu(f.toolbar, f.mode);
  const auto hdr = qtTrId("recording.hdr");
  const auto p3 = qtTrId("recording.sdr_p3");
  HDRSHOT_CHECK(f.mode->currentText() == hdr);
  HDRSHOT_CHECK(list->model()->index(0, 0).data().toString() == hdr);
  HDRSHOT_CHECK(list->model()->index(1, 0).data().toString() == p3);
  for (int key : {Qt::Key_Down, Qt::Key_Return}) {
    QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
    QApplication::sendEvent(list, &event);
  }
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.overlay.selecting() && commits == 1);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.mode->currentText() == p3);

  f.mode->showPopup();
  list = check_open_menu(f.toolbar, f.mode);
  const auto hdr_row = list->visualRect(f.mode->model()->index(0, f.mode->modelColumn())).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, hdr_row, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, hdr_row, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.overlay.selecting() && commits == 2);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && f.mode->currentText() == hdr);

  for (const auto [key, expected] : {std::pair{Qt::Key_End, 1}, std::pair{Qt::Key_Home, 0}}) {
    QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
    QApplication::sendEvent(f.mode, &event);
    HDRSHOT_CHECK(f.mode->currentIndex() == expected && !visible_menu(f.toolbar));
  }
  HDRSHOT_CHECK(commits == 4 && !f.backend.request);

  f.overlay.apply_settings(f.prefs);
  f.mode->showPopup();
  list = check_open_menu(f.toolbar, f.mode);
  const auto bt709 = qtTrId("recording.sdr_709");
  HDRSHOT_CHECK(list->model()->index(1, 0).data().toString() == bt709);
  const auto sdr_row = list->visualRect(list->model()->index(1, 0)).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, sdr_row, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, sdr_row, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.mode->currentIndex() == 1);
  HDRSHOT_CHECK(f.mode->currentText() == bt709 && commits == 5 && !f.backend.request);
  HDRSHOT_CHECK((saved == std::vector{RecordingRange::sdr, RecordingRange::hdr, RecordingRange::sdr,
                                      RecordingRange::hdr, RecordingRange::sdr}));
}

void mode_key(QWidget* widget, int key, const QString& text = {}) {
  QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier, text);
  QApplication::sendEvent(widget, &event);
  QApplication::processEvents();
}

void wheel_mode(QComboBox* mode, int delta) {
  const auto center = mode->rect().center();
  QWheelEvent event(center, mode->mapToGlobal(center), {}, {0, delta},
                    Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
  QApplication::sendEvent(mode, &event);
  QApplication::processEvents();
}

QListView* open_mode_menu(Fixture& f) {
  f.mode->showPopup();
  return check_open_menu(f.toolbar, f.mode);
}

void confirm_mode_by_mouse(Fixture& f, int row) {
  auto* list = open_mode_menu(f);
  const auto point = list->visualRect(list->model()->index(row, 0)).center();
  mouse(list->viewport(), QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
  mouse(list->viewport(), QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
  QApplication::processEvents();
}

void only_confirmed_modes_persist_and_same_row_retries_without_probing() {
  Fixture f;
  std::vector<RecordingRange> attempts;
  f.overlay.set_range_confirmed_handler([&](RecordingRange range) {
    attempts.push_back(range);
    if (attempts.size() > 1) f.prefs.recording_range = range; // first sync failed
  });
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0);
  auto* list = open_mode_menu(f);
  const auto point = list->visualRect(list->model()->index(1, 0)).center();
  mouse(list->viewport(), QEvent::MouseMove, point, Qt::NoButton, Qt::NoButton);
  mode_key(list, Qt::Key_Down);
  escape(list);
  f.mode->setCurrentIndex(1);
  f.mode->setCurrentIndex(0);
  f.overlay.apply_settings(f.prefs);
  qApp->processEvents();
  HDRSHOT_CHECK(attempts.empty() && f.begin->isEnabled());

  f.backend.defer_queries = true;
  confirm_mode_by_mouse(f, 1);
  HDRSHOT_CHECK(attempts == std::vector{RecordingRange::sdr} && !f.prefs.recording_range);
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled());
  const auto& [query, callback] = f.backend.pending.front();
  HDRSHOT_CHECK(query.format.range == RecordingRange::sdr);
  RecordingBackend::answer(query, callback, RecordingChroma::yuv420);
  f.overlay.apply_settings(f.prefs);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.begin->isEnabled());
  mode_key(open_mode_menu(f), Qt::Key_Return);
  HDRSHOT_CHECK(attempts.size() == 2 && f.prefs.recording_range == RecordingRange::sdr);
  mode_key(open_mode_menu(f), Qt::Key_Space);
  confirm_mode_by_mouse(f, 1);
  HDRSHOT_CHECK(attempts.size() == 4 && f.backend.pending.size() == 1 && f.begin->isEnabled());
  f.backend.defer_queries = false;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && attempts.size() == 4);
  wheel_mode(f.mode, 120);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && attempts.size() == 5 &&
                f.prefs.recording_range == RecordingRange::hdr);
  f.reopen();
  f.select();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::hdr);
  HDRSHOT_CHECK(attempts.size() == 5);
}

void sdr_gamut_summary_matches_the_frozen_request() {
  Fixture f;
  for (auto gamut : {RecordingSdrGamut::bt709, RecordingSdrGamut::display_p3, RecordingSdrGamut::bt709}) {
    f.prefs.recording_sdr_gamut = gamut;
    f.reopen();
    f.select();
    confirm_mode_by_mouse(f, 1);
    const auto label = gamut == RecordingSdrGamut::display_p3 ? qtTrId("recording.sdr_p3") : qtTrId("recording.sdr_709");
    HDRSHOT_CHECK(f.mode->currentText() == label && f.begin->isEnabled());
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr &&
                  f.backend.request->resolved.format.sdr_gamut == gamut);
    const auto request = *f.backend.request;
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    f.stop->click();
    f.backend.update(request.attempt, RecordingReceipt{request.resolved, std::chrono::milliseconds(100),
        f.temp.filePath("finished.mp4").toStdString()});
    f.backend.update(request.attempt, RecordingReleased{});
    HDRSHOT_CHECK(!f.overlay.busy());
  }
}

void disabled_hdr_is_visible_in_both_toolbar_themes() {
  for (const bool dark : {false, true}) {
    Fixture f;
    // Keep SDR checked in both cases so the only difference is HDR availability.
    f.prefs.recording_range = RecordingRange::sdr;
    const auto hdr_row = [&](DisplayDynamicRange range) {
      f.screens[0].display.dynamic_range = range;
      f.reopen();
      auto palette = f.surface->palette();
      palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
      f.surface->setPalette(palette);
      f.select();
      auto* list = open_mode_menu(f);
      auto* menu = list->parentWidget();
      const auto row = list->visualRect(list->model()->index(0, 0));
      const auto origin = list->viewport()->mapTo(menu, row.topLeft());
      const auto grab = [&] {
        const auto image = menu->grab().toImage();
        const auto scale = image.devicePixelRatio();
        return image.copy(QRect(origin * scale, row.size() * scale));
      };
      const auto image = grab();
      if (range == DisplayDynamicRange::sdr) {
        mouse(list->viewport(), QEvent::MouseMove, row.center(), Qt::NoButton, Qt::NoButton);
        QApplication::processEvents();
        HDRSHOT_CHECK(grab() == image);
      }
      f.mode->hidePopup();
      return image;
    };
    const auto disabled = hdr_row(DisplayDynamicRange::sdr);
    const auto enabled = hdr_row(DisplayDynamicRange::hdr);
    HDRSHOT_CHECK(!disabled.isNull() && disabled.size() == enabled.size());
    // Sample the actual popup, including its opaque background beneath the transparent list.
    const auto contrast = [dark](const QImage& image, bool marker) {
      const int split = qRound(22 * image.devicePixelRatio());
      const int background = qGray(image.pixel(1, image.height() / 2));
      HDRSHOT_CHECK((background < 128) == dark);
      int peak = 0;
      for (int y = 0; y < image.height(); ++y)
        for (int x = marker ? 0 : split; x < (marker ? split : image.width()); ++x)
          peak = std::max(peak, std::abs(qGray(image.pixel(x, y)) - background));
      return peak;
    };
    const int normal = contrast(enabled, false);
    const int muted = contrast(disabled, false);
    HDRSHOT_CHECK(normal > 100 && muted > normal / 3 && muted < normal * 2 / 3);
    HDRSHOT_CHECK(contrast(disabled, true) > normal / 3 && contrast(enabled, true) == 0);
  }
}

void known_sdr_blocks_hdr_and_only_explicit_sdr_overrides_hdr() {
  Fixture f;
  int saves = 0;
  f.prefs.recording_range = RecordingRange::hdr;
  f.overlay.set_range_confirmed_handler([&](auto range) { ++saves; f.prefs.recording_range = range; });
  f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
  f.reopen();
  f.select();
  f.backend.defer_queries = true;
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && saves == 0);
  const auto hdr = f.mode->model()->index(0, 0);
  HDRSHOT_CHECK(!(hdr.flags() & Qt::ItemIsEnabled));
  HDRSHOT_CHECK(f.mode->model()->index(1, 0).flags() & Qt::ItemIsEnabled);
  confirm_mode_by_mouse(f, 0);
  HDRSHOT_CHECK(visible_menu(f.toolbar) && saves == 0);
  escape(visible_menu(f.toolbar));
  // This test binary has no application translations. Exercise real prefix search.
  f.mode->setItemText(0, "HDR");
  f.mode->setItemText(1, "SDR");
  mode_key(f.mode, Qt::Key_Home);
  mode_key(f.mode, Qt::Key_H, "h");
  wheel_mode(f.mode, 120);
  f.mode->setCurrentIndex(0);
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && f.backend.pending.empty() && saves == 0);
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  f.stop->click();
  f.backend.update(request.attempt, RecordingReceipt{request.resolved, std::chrono::milliseconds(100),
      f.temp.filePath("finished.mp4").toStdString()});
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(!f.overlay.busy() && saves == 0);
  f.backend.defer_queries = false;
  f.screens[0].display.dynamic_range = DisplayDynamicRange::hdr;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && (hdr.flags() & Qt::ItemIsEnabled));
  f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  qApp->processEvents();
  f.backend.defer_queries = true;
  mode_key(open_mode_menu(f), Qt::Key_Space);
  HDRSHOT_CHECK(saves == 1 && f.prefs.recording_range == RecordingRange::sdr && f.backend.pending.empty());
  f.screens[0].display.dynamic_range = DisplayDynamicRange::hdr;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && (hdr.flags() & Qt::ItemIsEnabled));
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.pending[0].first.format.range == RecordingRange::sdr);
  f.backend.defer_queries = false;
  f.reopen();
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 1 && saves == 1);
}

void check_compact_waiting(const Fixture& f, const QRect& anchor) {
  auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* separator = f.toolbar->findChild<QFrame*>("recordingCancelSeparator");
  auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
  HDRSHOT_CHECK(waiting && waiting->isVisible() && waiting->text() == qtTrId("recording.starting"));
  HDRSHOT_CHECK(notice && !notice->isVisible() && separator && !separator->isVisible());
  HDRSHOT_CHECK(summary && !summary->isVisible() && !f.mode->isVisible() && !f.audio->isVisible());
  HDRSHOT_CHECK(!f.begin->isVisible() && f.cancel->isVisible() && f.cancel->isEnabled());
  const auto panel = global_rect(f.begin->parentWidget());
  const auto label = global_rect(waiting);
  const auto cancel = global_rect(f.cancel);
  HDRSHOT_CHECK(panel == global_rect(f.toolbar) && panel.height() == 54);
  HDRSHOT_CHECK(panel.top() == anchor.top() && qAbs(panel.center().x() - anchor.center().x()) <= 1);
  HDRSHOT_CHECK(panel.contains(label) && panel.contains(cancel) && cancel.size() == QSize(38, 38));
  HDRSHOT_CHECK(label.right() < cancel.left() && qAbs(label.center().y() - cancel.center().y()) <= 1);
  HDRSHOT_CHECK(!waiting->wordWrap() &&
                waiting->contentsRect().width() >= waiting->fontMetrics().horizontalAdvance(waiting->text()));
}

void startup_escape_and_close_return_same_selection_after_cancel() {
  for (bool use_escape : {false, true}) {
    Fixture f;
    f.select();
    const auto anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, anchor);
    HDRSHOT_CHECK(f.backend.request && f.cancel->isVisible() && !f.begin->isVisible());
    const auto initial_attempt = f.backend.request->attempt;
    const auto roi = f.backend.request->resolved.selection.local_pixels;
    if (use_escape) escape(f.cancel); else f.cancel->click();
    HDRSHOT_CHECK(f.backend.stopped && f.overlay.busy() && !f.toolbar->isVisible());
    f.backend.update(f.backend.request->attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(!f.toolbar->isVisible()); // late first-frame notification cannot re-enter recording
    f.activation.last.clear();
    f.backend.update(f.backend.request->attempt, RecordingCancelled{});
    f.backend.update(f.backend.request->attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible() && f.surface->isVisible());
    HDRSHOT_CHECK(f.activation.last == f.toolbar);
    HDRSHOT_CHECK(f.begin->isEnabled() && !f.toolbar->findChild<QLabel*>("recordingWaiting")->isVisible());
    HDRSHOT_CHECK(f.toolbar->findChild<QFrame*>("recordingCancelSeparator")->isVisible());
    escape(f.begin, true);
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible());
    f.begin->click();
    check_compact_waiting(f, anchor);
    HDRSHOT_CHECK(f.backend.request->attempt != initial_attempt);
    HDRSHOT_CHECK(f.backend.request->resolved.selection.local_pixels == roi);
    f.backend.update(f.backend.request->attempt, RecordingCancelled{});
    f.backend.update(f.backend.request->attempt, RecordingReleased{});
    qApp->processEvents();
    escape(f.begin);
    HDRSHOT_CHECK(!f.overlay.busy() && (!f.surface || !f.surface->isVisible()));
  }
}

void recording_escape_does_not_stop_and_close_is_hidden() {
  Fixture f; f.select(); f.begin->click();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.stop->isVisible() && !f.begin->isVisible() && !f.cancel->isVisible());
  HDRSHOT_CHECK(!f.toolbar->findChild<QFrame*>("recordingCancelSeparator")->isVisible());
  escape(f.stop);
  HDRSHOT_CHECK(!f.backend.stopped && f.overlay.busy() && f.stop->isVisible());
  f.stop->click();
  HDRSHOT_CHECK(f.backend.stopped && (!f.surface || !f.surface->isVisible()) && !f.hud->isVisible());
  f.backend.update(f.backend.request->attempt, RecordingCancelled{});
  f.backend.update(f.backend.request->attempt, RecordingReleased{});
  f.overlay.quit(RecordingClock::now(), [] {});
}

void record_through_toolbar() {
  RecordingBackend backend;
  SaveSuccessFeedback feedback;
  RecordingOverlay overlay(backend, feedback, {});
  QTemporaryDir temp;
  SettingsSnapshot prefs;
  prefs.default_save_folder = temp.path().toStdString();
  auto* screen = QApplication::primaryScreen();
  HDRSHOT_CHECK(screen);
  const auto desktop = screen->geometry();
  const std::vector<RecordingScreen> screens{{screen, {
      {1}, {double(desktop.x()), double(desktop.y()), double(desktop.width()), double(desktop.height())},
      2.0, {desktop.width() * 2, desktop.height() * 2}, DisplayDynamicRange::hdr}, 1}};

  overlay.open(screens, prefs);
  QWidget *surface = nullptr, *toolbar = nullptr;
  for (auto* widget : QApplication::topLevelWidgets()) {
    if (widget->objectName() == "recordingSelectionSurface" && widget->isVisible()) surface = widget;
    if (widget->objectName() == "editorToolbar") toolbar = widget;
  }
  HDRSHOT_CHECK(surface && surface->isVisible() && toolbar && !toolbar->isVisible());
  mouse(surface, QEvent::MouseButtonPress, {31, 41}, Qt::LeftButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseMove, {286, 192}, Qt::NoButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseButtonRelease, {286, 192}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  auto* begin = toolbar->findChild<QToolButton*>("recordingStartStopButton");
  auto* mode = toolbar->findChild<QComboBox*>("recordingRange");
  HDRSHOT_CHECK(toolbar->isVisible() && begin && begin->isEnabled() && mode && mode->currentIndex() == 0);
  mode->setCurrentIndex(1);
  qApp->processEvents();
  const auto anchor = toolbar->geometry();
  begin->click();
  HDRSHOT_CHECK(backend.request && backend.request->resolved.format.range == RecordingRange::sdr);
  const auto roi = backend.request->resolved.selection.local_pixels;
  HDRSHOT_CHECK((roi == PixelRect{62, 82, 510, 302}));
  HDRSHOT_CHECK(backend.request->output_directory == temp.filePath(QStringLiteral("Recordings")).toStdString());
  HDRSHOT_CHECK(surface->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!begin->isVisible() && toolbar->geometry().top() == anchor.top());
  backend.update(backend.request->attempt,
      RecordingFirstFrame{backend.request->resolved, {}, RecordingClock::now()});
  auto* hud = top_level("recordingStatusWindow");
  auto* stop = top_level("recordingStopWindow")->findChild<QToolButton*>("recordingStopButton");
  auto* elapsed = hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(stop->isVisible() && stop->text() == "■" && elapsed && elapsed->text() == "00:00");
  qApp->processEvents();
  HDRSHOT_CHECK(elapsed->isVisible() && elapsed->mapToGlobal(QPoint(0, 0)).x() > stop->mapToGlobal(QPoint(stop->width(), 0)).x());
  HDRSHOT_CHECK(hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop->window() != hud && !stop->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(elapsed->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(elapsed->textInteractionFlags() == Qt::NoTextInteraction);
  HDRSHOT_CHECK(hud->geometry().top() == anchor.top());

  const QPoint center = elapsed->rect().center();
  mouse(elapsed, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
  mouse(elapsed, QEvent::MouseButtonRelease, center, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!backend.stopped);
  overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(backend.stopped && !hud->isVisible() && !toolbar->isVisible() && !surface->isVisible() && overlay.busy());
  backend.update(backend.request->attempt, RecordingReceipt{backend.request->resolved,
      std::chrono::milliseconds(100), temp.filePath("finished.mp4").toStdString()});
  HDRSHOT_CHECK(overlay.busy());
  backend.update(backend.request->attempt, RecordingReleased{});
  HDRSHOT_CHECK(!overlay.busy());
  overlay.open(screens, prefs);
  HDRSHOT_CHECK(overlay.selecting());
  overlay.quit(RecordingClock::now(), [] {});
}
void running_time_expands_and_toolbar_background_is_painted() {
  using namespace std::chrono_literals;
  Fixture f;
  f.select();
  for (const QColor color : {QColor("#ffffff"), QColor("#111111")}) {
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, color);
    f.surface->setPalette(palette);
    auto alternate = f.prefs;
    alternate.recording_quality = RecordingQuality::high;
    f.overlay.apply_settings(alternate);
    f.overlay.apply_settings(f.prefs);
    qApp->processEvents();
    const auto image = f.toolbar->grab().toImage();
    HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 3) ==
        (color.lightness() < 128 ? QColor("#26292E") : QColor("#F5F6F8")));
  }
  f.begin->click();
  f.backend.update(f.backend.request->attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, RecordingClock::now() - 99min - 59s});
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(elapsed && elapsed->text() == "99:59");
  const auto initial_width = f.hud->width();
  const auto stop_position = f.stop->window()->pos();
  QElapsedTimer deadline;
  deadline.start();
  while (elapsed->text() == "99:59" && deadline.elapsed() < 1600) {
    qApp->processEvents();
    QThread::msleep(20);
  }
  HDRSHOT_CHECK(elapsed->text().startsWith("100:"));
  HDRSHOT_CHECK(elapsed->width() >= elapsed->sizeHint().width());
  HDRSHOT_CHECK(f.hud->width() > initial_width);
  HDRSHOT_CHECK(f.stop->window()->pos() == stop_position);
  const auto image = f.hud->grab().toImage();
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 3) == QColor("#26292E"));
}

void selection_border_and_edge_cursors() {
  Fixture f;
  f.select();
  const std::array cases{
      std::pair{QPoint(91, 41), Qt::SizeVerCursor},
      std::pair{QPoint(286, 41), Qt::SizeBDiagCursor},
      std::pair{QPoint(286, 80), Qt::SizeHorCursor},
      std::pair{QPoint(286, 192), Qt::SizeFDiagCursor},
      std::pair{QPoint(132, 192), Qt::SizeVerCursor},
      std::pair{QPoint(31, 192), Qt::SizeBDiagCursor},
      std::pair{QPoint(31, 90), Qt::SizeHorCursor},
      std::pair{QPoint(31, 41), Qt::SizeFDiagCursor},
      std::pair{QPoint(151, 83), Qt::CrossCursor}};
  for (const auto& [point, cursor] : cases) {
    mouse(f.surface, QEvent::MouseMove, point, Qt::NoButton, Qt::NoButton);
    HDRSHOT_CHECK(f.surface->cursor().shape() == cursor);
  }
  // Scaling in the fixture is 2 capture pixels per logical point.
  const auto image = f.surface->grab().toImage();
  const QColor red("#D32F2F");
  HDRSHOT_CHECK(logical_pixel(image, 31, 80) == red && logical_pixel(image, 32, 80) == red);
  HDRSHOT_CHECK(logical_pixel(image, 33, 80) != red && logical_pixel(image, 30, 80) != red);
  mouse(f.surface, QEvent::MouseButtonPress, {286, 80}, Qt::LeftButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseMove, {300, 80}, Qt::NoButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseButtonRelease, {300, 80}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  f.begin->click();
  HDRSHOT_CHECK((f.backend.request->resolved.selection.local_pixels == PixelRect{62, 82, 538, 302}));
}

void native_handoff_keeps_old_identity_and_paints_only_the_new_border() {
  Fixture f(RecordingHotkeyClockSample::now, true);
  f.select();
  QWidget* old = f.surface;
  f.begin->click();
  QPointer<QWidget> border = f.windows.get(RecordingWindowRole::border);
  HDRSHOT_CHECK(border && border != old && border->objectName() == "recordingBorder");
  HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::selection) == old && f.windows.handoff == old);
  HDRSHOT_CHECK(old->isVisible() && old->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(border->windowFlags().testFlag(Qt::WindowTransparentForInput));
  const auto old_surface = old->grab().toImage();
  HDRSHOT_CHECK(logical_pixel(old_surface, 31, 80).alpha() == 0 && logical_pixel(old_surface, 0, 0).alpha() == 0);
  const QPoint center(158, 116);
  HDRSHOT_CHECK(logical_pixel(old_surface, center).alpha() == 0);
  const QColor red("#D32F2F");
  const auto marker = border->grab().toImage();
  HDRSHOT_CHECK(logical_pixel(marker, center).alpha() == 0);
  HDRSHOT_CHECK(logical_pixel(marker, 29, 80) == red && logical_pixel(marker, 30, 80) == red);
  HDRSHOT_CHECK(logical_pixel(marker, 28, 80).alpha() == 0 && logical_pixel(marker, 31, 80).alpha() == 0);
  HDRSHOT_CHECK(!f.windows.get(RecordingWindowRole::timer) && !f.windows.get(RecordingWindowRole::stop));

  const auto request = *f.backend.request;
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(!old->isVisible() && !f.windows.handoff);
  HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::border) == border);
  HDRSHOT_CHECK(logical_pixel(border->grab().toImage(), center).alpha() == 0);
  auto* timer = f.windows.get(RecordingWindowRole::timer);
  auto* stop = f.windows.get(RecordingWindowRole::stop);
  HDRSHOT_CHECK(timer && timer->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop && !stop->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(stop == f.activation.stop_window && stop->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
  HDRSHOT_CHECK(stop->geometry() == QRect(f.stop->mapToGlobal(QPoint{}), f.stop->size()));
  border->setProperty(recording_border_lost_property, true);
  HDRSHOT_CHECK(logical_pixel(border->grab().toImage(), 29, 80).alpha() == 0);
  const auto loss = RecordingClock::now();
  f.overlay.border_lost(loss);
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.recording() && !f.backend.stopped && f.stop->isVisible());
  const auto user_stop = loss + std::chrono::milliseconds(1);
  f.overlay.toggle(user_stop);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == user_stop &&
                f.backend.stopped->reason == RecordingStopReason::user);
  HDRSHOT_CHECK(!border && !f.windows.get(RecordingWindowRole::timer) &&
                !f.windows.get(RecordingWindowRole::stop));
}

void recording_border_borrows_only_missing_pixels_at_the_screen_edges() {
  for (const int inset : {0, 1}) {
    Fixture f(RecordingHotkeyClockSample::now, true);
    const auto size = f.surface->size();
    mouse(f.surface, QEvent::MouseButtonPress, {inset, inset}, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, {size.width() - inset, size.height() - inset},
          Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, {size.width() - inset, size.height() - inset},
          Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled());
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request.has_value());
    const auto request = *f.backend.request;
    const auto area = request.resolved.selection.local_pixels;
    HDRSHOT_CHECK((area == PixelRect{2 * inset, 2 * inset,
                                    2 * (size.width() - 2 * inset), 2 * (size.height() - 2 * inset)}));
    const auto marker = f.windows.get(RecordingWindowRole::border)->grab().toImage();
    const QColor red("#D32F2F");
    const int x = marker.width() / 2;
    const int y = marker.height() / 2;
    const int thickness = qRound(2 * marker.devicePixelRatio());
    for (int offset = 0; offset < thickness; ++offset) {
      HDRSHOT_CHECK(marker.pixelColor(offset, y) == red && marker.pixelColor(x, offset) == red);
      HDRSHOT_CHECK(marker.pixelColor(marker.width() - 1 - offset, y) == red);
      HDRSHOT_CHECK(marker.pixelColor(x, marker.height() - 1 - offset) == red);
    }
    HDRSHOT_CHECK(marker.pixelColor(thickness, y).alpha() == 0 && marker.pixelColor(x, thickness).alpha() == 0);
    HDRSHOT_CHECK(marker.pixelColor(0, 0) == red && marker.pixelColor(thickness, thickness).alpha() == 0);
    f.cancel->click();
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingReleased{});
    HDRSHOT_CHECK(f.overlay.selecting() && !f.windows.handoff && f.surface->isVisible());
#ifdef Q_OS_WIN
    HDRSHOT_CHECK(f.surface->grab().toImage().pixelColor(x, y) == QColor(0, 0, 0, 1));
#endif
  }
}

void no_exclusion_support_keeps_the_legacy_border_visible() {
  Fixture f;
  const auto size = f.surface->size();
  mouse(f.surface, QEvent::MouseButtonPress, {0, 0}, Qt::LeftButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseMove, {size.width(), size.height()}, Qt::NoButton, Qt::LeftButton);
  mouse(f.surface, QEvent::MouseButtonRelease, {size.width(), size.height()}, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
  HDRSHOT_CHECK(f.begin->isEnabled());
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request.has_value());
  const auto full = f.backend.request->resolved.selection.local_pixels;
  HDRSHOT_CHECK((full == PixelRect{0, 0, 2 * size.width(), 2 * size.height()}));
  const auto image = f.surface->grab().toImage();
  const QColor red("#D32F2F");
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, 0) == red);
  HDRSHOT_CHECK(image.pixelColor(image.width() - 1, image.height() / 2) == red);
  HDRSHOT_CHECK(image.pixelColor(image.width() / 2, image.height() - 1) == red);
  HDRSHOT_CHECK(image.pixelColor(0, image.height() / 2) == red);
  HDRSHOT_CHECK(image.pixelColor(image.rect().center()).alpha() == 0);
}

void quit_preserves_confirmation_cutoff_and_waits_for_release() {
  using namespace std::chrono_literals;
  Fixture f;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  const auto confirmed = RecordingClock::now() - 2s;
  bool ready = false;
  f.overlay.quit(confirmed, [&] { ready = true; });
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::quit);
  HDRSHOT_CHECK(f.backend.stopped->at == confirmed && !ready);
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-quit.mp4"});
  HDRSHOT_CHECK(!ready);
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(ready);
}

void recording_blocks_screenshots_until_result_and_release() {
  using namespace std::chrono_literals;
  Fixture f;
  QtCaptureRecordingExclusion exclusion([](auto) { return false; },
      [&](auto pressed) { return f.overlay.busy(pressed); });

  HDRSHOT_CHECK(f.overlay.selecting() && exclusion.blocks_capture());
  f.select();
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.request && !f.overlay.selecting() && exclusion.blocks_capture());
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.overlay.recording() && exclusion.blocks_capture());

  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.stopped && exclusion.blocks_capture());
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-exclusive.mp4"});
  HDRSHOT_CHECK(exclusion.blocks_capture());
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!exclusion.blocks_capture());
}

void recording_hides_previous_save_until_cancel_failure_or_release() {
  QtUiLanguageRuntime language;
  HDRSHOT_CHECK(language.initialize(*qApp, UiLanguage::english, [] { return UiLanguage::english; }).has_value());
  Fixture f;
  escape(f.surface);
  f.feedback.completed_video("/tmp/previous.mp4", SaveSuccessFeedback::capture(nullptr));
  qApp->processEvents();
  auto *host = top_level("saveSuccessFeedbackHost");
  HDRSHOT_CHECK(host && host->isVisible());
  auto *text = host->findChild<QLabel *>("saveSuccessFeedback");
  HDRSHOT_CHECK(text && text->text().contains("previous.mp4"));
  const auto open = [&] { f.overlay.open(f.screens, f.prefs); f.find_surface(); };
  const auto hotkey = [&] {
    auto action = f.overlay.prepare_hotkey(RecordingClock::now(), open, [] {});
    HDRSHOT_CHECK(static_cast<bool>(action));
    action();
    qApp->processEvents();
  };
  hotkey();
  HDRSHOT_CHECK(f.overlay.selecting() && !host->isVisible());
  escape(f.surface);
  HDRSHOT_CHECK(!f.overlay.busy() && host->isVisible());
  hotkey();
  f.select();
  f.backend.on_start = [&] { HDRSHOT_CHECK(!host->isVisible()); };
  hotkey();
  const auto failed = f.backend.request->attempt;
  f.backend.update(failed, RecordingFailure{{ErrorCode::capture_failed, "test",
      Retryability::after_user_action, {{"reason", "recording_first_sync"}}}, {}});
  f.backend.update(failed, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && host->isVisible());
  hotkey();
  const auto retry = *f.backend.request;
  HDRSHOT_CHECK(retry.attempt != failed);
  f.backend.update(retry.attempt, RecordingFirstFrame{retry.resolved, {}, RecordingClock::now()});
  HDRSHOT_CHECK(f.overlay.recording() && !host->isVisible());
  hotkey();
  f.backend.update(retry.attempt, RecordingReceipt{retry.resolved, {}, "/tmp/new.mp4"});
  qApp->processEvents();
  HDRSHOT_CHECK(!host->isVisible());
  f.backend.update(retry.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(host->isVisible() && text->text().contains("previous.mp4"));
}

void deferred_recording_input_keeps_its_original_intent() {
  using namespace std::chrono_literals;
  Fixture f;
  int opens = 0;
  const auto open = [&] { ++opens; };
  const auto resume = [] {};
  const auto at = RecordingClock::now();
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(at, open, resume));

  f.select();
  auto start = f.overlay.prepare_hotkey(at, open, resume);
  HDRSHOT_CHECK(static_cast<bool>(start));
  start();
  HDRSHOT_CHECK(f.backend.request && !f.overlay.selecting());
  const auto attempt = f.backend.request->attempt;
  auto stop = f.overlay.prepare_hotkey(at, open, resume);
  HDRSHOT_CHECK(static_cast<bool>(stop));
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  stop();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->attempt == attempt && f.backend.stopped->at == at);

  // Receiving input in Saving must not generate an open-panel action, even
  // when the terminal receipt and release arrive before queued UI dispatch.
  auto late_hotkey = f.overlay.prepare_hotkey(at, open, resume);
  auto late_menu = f.overlay.prepare_panel_request(open, resume);
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, 100ms, "/tmp/t82-intent.mp4"});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!late_hotkey && !late_menu && !f.overlay.busy());

  auto open_now = f.overlay.prepare_hotkey(at, open, resume);
  auto stale_menu = f.overlay.prepare_panel_request(open, resume);
  HDRSHOT_CHECK(open_now && stale_menu);
  open_now();
  HDRSHOT_CHECK(opens == 1);
  f.overlay.open(f.screens, f.prefs);
  f.overlay.interrupt(RecordingClock::now());
  qApp->processEvents();
  HDRSHOT_CHECK(!f.overlay.busy());
  stale_menu();
  HDRSHOT_CHECK(opens == 1);
}

void hotkey_callback_after_release_keeps_saving_press_ignored() {
  Fixture f;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.overlay.toggle(RecordingClock::now());
  const auto pressed_in_saving = HotkeyClock::now();
  f.backend.update(attempt, RecordingReceipt{f.backend.request->resolved, {}, "/tmp/t82-late.mp4"});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(!f.overlay.busy());
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(pressed_in_saving, [] {}, [] {}));
  HDRSHOT_CHECK(static_cast<bool>(
      f.overlay.prepare_hotkey(HotkeyClock::now(), [] {}, [] {})));
}

void native_stop_uses_attempt_anchor_across_sleep() {
  using namespace std::chrono_literals;
  RecordingHotkeyClockSample clock{
      HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
  Fixture f([&] { return clock; });
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, clock.timeline});

  const auto press = clock.uptime + 275us;
  const auto expected_cutoff = clock.timeline + 275us;
  clock.uptime += 100ms;
  clock.timeline += 100ms;
  f.overlay.interrupt(clock.timeline);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == clock.timeline);
  clock.uptime += 75ms;
  clock.timeline += 2h + 75ms;

  auto late_stop = f.overlay.prepare_hotkey(press, [] {}, [] {});
  HDRSHOT_CHECK(static_cast<bool>(late_stop));
  late_stop();
  HDRSHOT_CHECK(f.backend.stopped->attempt == attempt && f.backend.stopped->at == expected_cutoff);
}

void current_edr_classification_and_unknown_target_allow_hdr() {
  HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(1.) == DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(1.001) == DisplayDynamicRange::hdr);
  for (double edr : {0., .75, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    HDRSHOT_CHECK(RecordingScreen::range_from_current_edr(edr) == DisplayDynamicRange::unknown);
  }
  Fixture f;
  f.screens[0].display.dynamic_range = DisplayDynamicRange::unknown;
  f.overlay.update_displays(f.screens, RecordingClock::now());
  f.select();
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && (f.mode->model()->index(0, 0).flags() & Qt::ItemIsEnabled));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::hdr &&
                f.backend.request->resolved.selection.display.dynamic_range == DisplayDynamicRange::unknown);
}

void late_hotkeys_cannot_start_a_different_display_or_mode() {
  using namespace std::chrono_literals;
  for (int scenario = 0; scenario < 4; ++scenario) {
    RecordingHotkeyClockSample clock{HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
    Fixture f([&] { return clock; });
    const bool second_display = scenario == 3;
    if (scenario == 1 || second_display) f.prefs.recording_range = RecordingRange::sdr;
    if (second_display) {
      auto other = primary_recording_screen();
      other.display.id = {2};
      f.screens.push_back(other);
    }
    f.reopen();
    f.select();
    const auto press = clock.uptime + 10us;
    auto delayed = f.overlay.prepare_hotkey(press, [] {}, [] {});
    HDRSHOT_CHECK(static_cast<bool>(delayed));
    clock.uptime += 20us;
    f.backend.defer_queries = true;
    if (second_display) {
      QWidget* other = nullptr;
      for (auto* widget : QApplication::topLevelWidgets())
        if (widget->isVisible() && widget != f.surface && widget->objectName() == "recordingSelectionSurface")
          other = widget;
      HDRSHOT_CHECK(other);
      drag(other, {31, 41}, {286, 192});
    } else if (scenario == 2) {
      confirm_mode_by_mouse(f, 1);
    } else {
      f.screens[0].display.dynamic_range = DisplayDynamicRange::sdr;
      f.overlay.update_displays(f.screens, clock.timeline);
    }
    HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled());
    const auto& [query, done] = f.backend.pending.front();
    HDRSHOT_CHECK(query.format.range == RecordingRange::sdr);
    RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
    delayed();
    HDRSHOT_CHECK(!f.backend.request && !f.overlay.prepare_hotkey(press, [] {}, [] {}));
    int starts = 0;
    f.backend.on_start = [&] { ++starts; };
    auto fresh = f.overlay.prepare_hotkey(clock.uptime + 1us, [] {}, [] {});
    HDRSHOT_CHECK(static_cast<bool>(fresh));
    fresh();
    HDRSHOT_CHECK(starts == 1 && f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
    HDRSHOT_CHECK(f.backend.request->resolved.selection.display == query.selection.display);
  }
}

void display_changes_retire_menus_and_ignore_out_of_order_probes() {
  Fixture f;
  int saves = 0;
  f.overlay.set_range_confirmed_handler([&](auto) { ++saves; });
  f.backend.defer_queries = true;
  drag(f.surface, {31, 41}, {286, 192});
  HDRSHOT_CHECK(f.backend.pending.size() == 1);
  auto* old_menu = open_mode_menu(f);
  const auto change = [&](DisplayDynamicRange range) {
    f.screens[0].display.dynamic_range = range;
    f.overlay.update_displays(f.screens, RecordingClock::now());
  };
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(!old_menu->isVisible() && f.mode->currentIndex() == 1 && !f.begin->isEnabled());
  mode_key(old_menu, Qt::Key_Return);
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && saves == 0);
  change(DisplayDynamicRange::hdr);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && f.backend.pending.size() == 3);
  const auto answer = [&](std::size_t index, bool success) {
    const auto& [query, done] = f.backend.pending.at(index);
    if (success) RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    else done(query.id, Result<ResolvedRecording, Error>::failure(
        {ErrorCode::unsupported_encoding, "test", Retryability::never, {}}));
  };
  answer(0, true);
  HDRSHOT_CHECK(!f.begin->isEnabled());
  answer(2, true);
  answer(1, false);
  HDRSHOT_CHECK(f.begin->isEnabled() && f.mode->currentIndex() == 0);
  change(DisplayDynamicRange::sdr);
  change(DisplayDynamicRange::hdr);
  answer(4, false);
  answer(3, true);
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(!f.begin->isEnabled() && !f.backend.request && saves == 0);
  HDRSHOT_CHECK(f.mode->model()->index(0, 0).flags() & Qt::ItemIsEnabled);

  press_recording_surface(f.surface, {350, 190});
  change(DisplayDynamicRange::sdr);
  HDRSHOT_CHECK(f.backend.pending.size() == 5 && !f.toolbar->isVisible());
  release_recording_surface(f.surface, {500, 340});
  HDRSHOT_CHECK(f.backend.pending.size() == 6 && f.backend.pending[5].first.format.range == RecordingRange::sdr);
  HDRSHOT_CHECK(f.backend.pending[5].first.selection.display.dynamic_range == DisplayDynamicRange::sdr);
  answer(5, true);
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && saves == 0 && f.backend.request->resolved.format.range == RecordingRange::sdr);
}

void native_range_is_checked_at_selection_confirmation_start_and_retry() {
  auto fresh = primary_recording_screen();
  Fixture f(RecordingHotkeyClockSample::now, false, {}, nullptr, {}, [&] { return std::vector{fresh}; });
  int saves = 0;
  f.overlay.set_range_confirmed_handler([&](auto) { ++saves; });
  fresh.display.dynamic_range = DisplayDynamicRange::sdr;
  f.backend.defer_queries = true;
  drag(f.surface, {31, 41}, {286, 192});
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.pending[0].first.format.range == RecordingRange::sdr);
  const auto answer_last = [&] {
    const auto& [query, done] = f.backend.pending.back();
    RecordingBackend::answer(query, done, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
  };
  answer_last();
  auto* list = open_mode_menu(f);
  fresh.display.dynamic_range = DisplayDynamicRange::hdr;
  mode_key(list, Qt::Key_Space);
  HDRSHOT_CHECK(saves == 0 && !list->isVisible() && f.mode->currentIndex() == 0);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && f.backend.pending[1].first.format.range == RecordingRange::hdr);
  answer_last();
  fresh.display.dynamic_range = DisplayDynamicRange::sdr;
  f.begin->click();
  HDRSHOT_CHECK(!f.backend.request && f.backend.pending.size() == 3 && !f.begin->isEnabled());
  answer_last();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.range == RecordingRange::sdr);
  const auto attempt = f.backend.request->attempt;
  fresh.display.dynamic_range = DisplayDynamicRange::hdr;
  f.backend.update(attempt, RecordingFailure{{ErrorCode::capture_failed, "test", Retryability::never, {}}, {}});
  f.backend.update(attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.overlay.selecting() && f.mode->currentIndex() == 0 && saves == 0);
  HDRSHOT_CHECK(f.backend.pending.back().first.format.range == RecordingRange::hdr);
  answer_last();
  ++fresh.native_mode_size_px.width;
  f.begin->click();
  qApp->processEvents();
  HDRSHOT_CHECK(!f.overlay.busy() && f.backend.request->attempt == attempt && saves == 0);
}

void native_hotkey_does_not_cross_a_settings_transition() {
  using namespace std::chrono_literals;
  RecordingHotkeyClockSample clock{
      HotkeyClock::time_point{40s}, RecordingClock::time_point{3h}};
  Fixture f([&] { return clock; });
  f.select();

  const auto selecting_press = clock.uptime + 10us;
  clock.uptime += 20us;
  f.overlay.set_settings_active(true);
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(selecting_press, [] {}, [] {}));

  const auto settings_press = clock.uptime + 10us;
  clock.uptime += 20us;
  f.overlay.set_settings_active(false);
  HDRSHOT_CHECK(!f.overlay.prepare_hotkey(settings_press, [] {}, [] {}));
  auto fresh = f.overlay.prepare_hotkey(clock.uptime + 1us, [] {}, [] {});
  HDRSHOT_CHECK(static_cast<bool>(fresh));
  fresh();
  HDRSHOT_CHECK(f.backend.request.has_value());
}

void deferred_stop_cannot_stop_a_different_attempt() {
  Fixture f;
  f.select();
  f.overlay.toggle(RecordingClock::now());
  auto old_stop = f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
  HDRSHOT_CHECK(old_stop && f.backend.request);
  const auto first = f.backend.request->attempt;
  f.backend.update(first, RecordingCancelled{});
  f.backend.update(first, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting());
  f.overlay.toggle(RecordingClock::now());
  HDRSHOT_CHECK(f.backend.request && f.backend.request->attempt != first);
  old_stop();
  HDRSHOT_CHECK(!f.backend.stopped);
}

void screenshot_blocks_recording_while_selecting_and_through_export_publication() {
  using namespace std::chrono_literals;
  CaptureInteractionSession screenshot;
  QtCaptureRecordingExclusion exclusion([&](auto) { return screenshot.active(); },
      [](auto) { return false; });
  HDRSHOT_CHECK(!exclusion.blocks_recording());
  const SessionId id{1};
  HDRSHOT_CHECK(screenshot.begin(id) && exclusion.blocks_recording());
  HDRSHOT_CHECK(screenshot.ready(PresentReceipt{id, OperationId{1}, FrameId{1}, 7, 1, 0}));
  HDRSHOT_CHECK(exclusion.blocks_recording());

  // A synchronous save cancellation releases its hold without queuing work.
  exclusion.track_screenshot_export([](bool saved) { HDRSHOT_CHECK(!saved); })(false);
  QObject context;
  QtExportTaskExecutor executor(context);
  std::promise<void> started, unblock, write_finished;
  auto started_future = started.get_future();
  auto unblock_future = unblock.get_future();
  auto written_future = write_finished.get_future();
  bool published = false;
  auto complete = exclusion.track_screenshot_export([&](bool saved) {
    published = saved && exclusion.blocks_recording();
  });
  executor.background([&, complete = std::move(complete)]() mutable {
    started.set_value();
    if (unblock_future.wait_for(2s) != std::future_status::ready) return;
    executor.main_thread([complete = std::move(complete)]() mutable { complete(true); });
  });
  // This starts only after the preceding worker has returned, while the UI
  // thread still has a publication callback waiting in its event queue.
  executor.background([&] { write_finished.set_value(); });
  const bool worker_started = started_future.wait_for(1s) == std::future_status::ready;
  const bool overlay_closed = screenshot.finish(id);
  const bool blocked_while_writing = exclusion.blocks_recording();
  unblock.set_value();
  const bool worker_finished = written_future.wait_for(1s) == std::future_status::ready;
  const bool blocked_while_awaiting_publication = exclusion.blocks_recording() && !published;
  executor.drain();
  HDRSHOT_CHECK(worker_started && overlay_closed && blocked_while_writing);
  HDRSHOT_CHECK(worker_finished && blocked_while_awaiting_publication && published);
  HDRSHOT_CHECK(!exclusion.blocks_recording());
}

void settings_refresh_discards_stale_capability_and_preserves_running_request() {
  Fixture f;
  f.select();
  f.backend.defer_queries = true;
  f.mode->setCurrentIndex(1);
  auto settings = f.prefs;
  settings.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  settings.recording_frame_rate = RecordingFrameRate::fps_120;
  settings.recording_chroma = RecordingChromaPreference::prefer_444;
  settings.recording_quality = RecordingQuality::high;
  settings.default_save_folder = "/tmp/t82-new-folder";
  f.overlay.apply_settings(settings);
  HDRSHOT_CHECK(f.backend.pending.size() == 2 && !f.begin->isEnabled());
  const auto& [latest, latest_callback] = f.backend.pending[1];
  const auto& [old, old_callback] = f.backend.pending[0];
  RecordingBackend::answer(latest, latest_callback, RecordingChroma::yuv444);
  RecordingBackend::answer(old, old_callback, RecordingChroma::yuv420);
  HDRSHOT_CHECK(f.begin->isEnabled() && f.mode->currentText().contains("sdr_p3"));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.format == latest.format);
  HDRSHOT_CHECK(f.backend.request->resolved.chroma == RecordingChroma::yuv444);
  HDRSHOT_CHECK(f.backend.request->output_directory == "/tmp/t82-new-folder/Recordings");
  const auto started = *f.backend.request;
  f.overlay.apply_settings(f.prefs);
  HDRSHOT_CHECK(f.backend.pending.size() == 2);
  HDRSHOT_CHECK(f.backend.request->resolved.format == started.resolved.format);
  HDRSHOT_CHECK(f.backend.request->output_directory == started.output_directory);
  f.backend.update(started.attempt, RecordingCancelled{});
  f.backend.update(started.attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.backend.pending.size() == 3);
  HDRSHOT_CHECK(f.backend.pending.back().first.format.frame_rate == RecordingFrameRate::fps_30);
}

void settings_owns_selection_while_opened_and_returns_updated_roi() {
  Fixture f;
  f.select();
  f.mode->showPopup();
  check_open_menu(f.toolbar, f.mode);
  f.activation.last.clear();
  f.overlay.set_settings_active(true);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click);
  HDRSHOT_CHECK(!f.toolbar->isVisible() && !f.surface->isVisible() && !f.activation.last);
  auto settings = f.prefs;
  settings.recording_frame_rate = RecordingFrameRate::fps_60;
  settings.default_save_folder = "/tmp/t82-settings-owner";
  f.overlay.apply_settings(settings);
  qApp->processEvents();
  HDRSHOT_CHECK(!f.toolbar->isVisible() && !f.surface->isVisible());
  f.overlay.set_settings_active(false);
  HDRSHOT_CHECK(f.toolbar->isVisible() && f.surface->isVisible() && f.activation.last == f.toolbar);
  HDRSHOT_CHECK(!visible_menu(f.toolbar));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.format.frame_rate == RecordingFrameRate::fps_60);
  HDRSHOT_CHECK(f.backend.request->output_directory == "/tmp/t82-settings-owner/Recordings");
  HDRSHOT_CHECK((f.backend.request->resolved.selection.local_pixels == PixelRect{62, 82, 510, 302}));
}

void display_origin_is_live_but_resolution_stops_recording() {
  Fixture f;
  f.select();
  f.begin->click();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
  qApp->processEvents();
  const auto geometry = f.surface->geometry();
  const auto anchor = f.hud->pos();
  auto* screen = f.screens.front().screen.data();
  Q_EMIT screen->geometryChanged(geometry.translated(15, 10));
  HDRSHOT_CHECK(!f.backend.stopped && f.surface->geometry() == geometry.translated(15, 10));
  HDRSHOT_CHECK(f.hud->pos() == anchor + QPoint(15, 10));
  Q_EMIT screen->geometryChanged(geometry.adjusted(0, 0, -16, -12));
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::display_changed);
  HDRSHOT_CHECK(!f.surface->isVisible() && !f.hud->isVisible());
}

void native_display_change_is_seen_with_identical_qt_geometry() {
  for (bool display_id_changes : {false, true}) {
    Fixture f;
    f.select();
    f.begin->click();
    const auto attempt = f.backend.request->attempt;
    f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    auto updated = f.screens;
    updated.front().display.desktop_frame_points.x += 24;
    f.overlay.update_displays(updated, RecordingClock::now());
    HDRSHOT_CHECK(!f.backend.stopped);
    if (display_id_changes) updated.front().display.id = {2};
    else updated.front().native_mode_size_px = {1280, 720};
    const auto changed_at = RecordingClock::now();
    f.overlay.update_displays(updated, changed_at);
    HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == changed_at);
    HDRSHOT_CHECK(f.backend.stopped->reason == RecordingStopReason::display_changed);
    HDRSHOT_CHECK(!f.hud->isVisible() && !f.surface->isVisible());
    QElapsedTimer wait;
    wait.start();
    while (!f.hud->isVisible() && wait.elapsed() < 800) {
      qApp->processEvents();
      QThread::msleep(20);
    }
    auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
    HDRSHOT_CHECK(f.hud->isVisible() && notice->text() == qtTrId("recording.saving"));
    HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  }
}

void saving_hint_waits_for_the_current_cutoff() {
  Fixture f;
  f.backend.confirm_stops = false;
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  const auto now = RecordingClock::now();
  f.backend.update(attempt, RecordingFirstFrame{f.backend.request->resolved, {}, now});
  f.overlay.interrupt(now);
  const auto original = f.backend.stopped->version;
  QEventLoop delay;
  QTimer::singleShot(recording_saving_hint_delay + std::chrono::milliseconds(80),
                     &delay, &QEventLoop::quit);
  delay.exec();
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{original});
  HDRSHOT_CHECK(f.hud->isVisible());
  f.overlay.interrupt(now - std::chrono::milliseconds(1));
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{original});
  HDRSHOT_CHECK(!f.hud->isVisible());
  f.backend.update(attempt, RecordingStopCutoffInstalled{f.backend.stopped->version});
  HDRSHOT_CHECK(f.hud->isVisible());
  f.backend.update(attempt, RecordingCancelled{});
  HDRSHOT_CHECK(!f.hud->isVisible());
}

void elapsed_uses_the_media_timeline_anchor() {
  Fixture f;
  f.select();
  f.begin->click();
  const auto now = RecordingClock::now();
  f.backend.update(f.backend.request->attempt,
      RecordingFirstFrame{f.backend.request->resolved, {}, now, now - std::chrono::seconds(5)});
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(elapsed && elapsed->text() == QStringLiteral("00:05"));
}

void startup_timeout_is_distinct_and_returns_to_retry() {
  Fixture f;
  f.select();
  const auto before = RecordingClock::now();
  f.begin->click();
  QElapsedTimer deadline;
  deadline.start();
  while (!f.backend.stopped && deadline.elapsed() < 7000) {
    qApp->processEvents();
    QThread::msleep(20);
  }
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::startup_timeout);
  HDRSHOT_CHECK(f.backend.stopped->at - before >= std::chrono::seconds(6));
  const auto attempt = f.backend.request->attempt;
  const RecordingFailure timeout{{ErrorCode::capture_failed, "test", Retryability::after_recreate,
      {{"reason", "first_frame_timeout"}}}, {}};
  f.backend.update(attempt, timeout);
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == recording_failure_message(timeout));
  HDRSHOT_CHECK(notice->text() == qtTrId("recording.first_frame_timeout"));
  HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")));
  HDRSHOT_CHECK(f.begin->isEnabled());
}

void late_first_frame_cannot_beat_the_gui_timer() {
  Fixture f(RecordingHotkeyClockSample::now, true);
  f.select();
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  HDRSHOT_CHECK(f.backend.request->first_frame_deadline.has_value());
  auto* border = f.windows.get(RecordingWindowRole::border);
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, *f.backend.request->first_frame_deadline});
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->at == *f.backend.request->first_frame_deadline);
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::startup_timeout);
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
  HDRSHOT_CHECK(waiting && !waiting->isVisible() && f.cancel->isVisible());
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == qtTrId("recording.first_frame_timeout"));
  HDRSHOT_CHECK(notice->wordWrap() && notice->styleSheet().contains(QStringLiteral("#FF7382")));
  HDRSHOT_CHECK(!f.overlay.recording() && f.windows.get(RecordingWindowRole::border) == border);
  f.backend.update(attempt, RecordingFirstFrame{
      f.backend.request->resolved, {}, *f.backend.request->first_frame_deadline - std::chrono::milliseconds(1)});
  HDRSHOT_CHECK(f.overlay.recording() && f.windows.get(RecordingWindowRole::border) == border);
}

void start_time_chroma_fallback_displays_the_delivered_format() {
  Fixture f;
  f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
  f.overlay.apply_settings(f.prefs);
  f.select();
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.chroma == RecordingChroma::yuv444);
  auto actual = f.backend.request->resolved;
  actual.chroma = RecordingChroma::yuv420;
  f.backend.update(f.backend.request->attempt, RecordingFirstFrame{actual, {}, RecordingClock::now()});
  auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
  HDRSHOT_CHECK(notice && notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback_actual"));
  HDRSHOT_CHECK(notice->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(actual.format.chroma_preference == RecordingChromaPreference::prefer_444);
}

QListView* open_audio_menu(Fixture& f) {
  f.audio->showPopup();
  return check_open_menu(f.toolbar, f.audio);
}

void embedded_menus_keep_body_anchor_and_fit_both_rows_on_first_show() {
  for (const bool bottom_edge : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    if (bottom_edge) drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    else f.select();
    const auto collapsed = global_rect(f.toolbar);
    const auto button = global_rect(f.begin);
#ifdef _WIN32
    HDRSHOT_CHECK(f.toolbar->screen()->geometry().contains(collapsed));
#endif
    const auto id = f.toolbar->internalWinId();
    HDRSHOT_CHECK(id && button.isValid());
    for (auto* combo : {f.audio, f.mode}) {
      const auto anchor = global_rect(combo);
      QSize first_size;
      for (int open = 0; open < 2; ++open) {
        combo->showPopup();
        auto* list = check_open_menu(f.toolbar, combo);
        const auto menu = global_rect(list->parentWidget());
        const auto host = global_rect(f.toolbar);
        HDRSHOT_CHECK(host.contains(menu) && host.contains(collapsed));
        HDRSHOT_CHECK(f.toolbar->screen()->availableGeometry().contains(menu));
#ifdef _WIN32
        HDRSHOT_CHECK(f.toolbar->screen()->geometry().contains(menu));
#endif
        HDRSHOT_CHECK(bottom_edge ? menu.bottom() < anchor.top() : menu.top() > anchor.bottom());
        HDRSHOT_CHECK(global_rect(combo) == anchor && global_rect(f.begin) == button);
        HDRSHOT_CHECK(f.toolbar->internalWinId() == id);
        if (open == 0) first_size = menu.size();
        else HDRSHOT_CHECK(menu.size() == first_size);
        const auto input = f.toolbar->mask();
        HDRSHOT_CHECK(input.contains(f.toolbar->mapFromGlobal(menu.center())));
        HDRSHOT_CHECK(input.contains(f.toolbar->mapFromGlobal(button.center())));
        const QPoint outside_menu(collapsed.right() - 2, menu.center().y());
        HDRSHOT_CHECK(host.contains(outside_menu) && !menu.contains(outside_menu));
        HDRSHOT_CHECK(!input.contains(f.toolbar->mapFromGlobal(outside_menu)));
        combo->hidePopup();
        HDRSHOT_CHECK(!visible_menu(f.toolbar) && global_rect(f.toolbar) == collapsed);
        HDRSHOT_CHECK(f.toolbar->mask().isEmpty() ||
                      f.toolbar->mask().contains(f.toolbar->mapFromGlobal(button.center())));
      }
    }
  }
}

void menu_padding_keeps_selection_and_tab_leaves_before_starting() {
  for (const bool backwards : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    f.select();
    f.toolbar->activateWindow();
    QApplication::processEvents();
    auto* list = open_audio_menu(f);
    auto* menu = list->parentWidget();
    const QPoint padding(menu->width() / 2, 2);
    HDRSHOT_CHECK(menu->rect().contains(padding) && !menu->childAt(padding));
    const auto selected = list->currentIndex();
    mouse(menu, QEvent::MouseButtonPress, padding, Qt::LeftButton, Qt::LeftButton);
    mouse(menu, QEvent::MouseButtonRelease, padding, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(visible_menu(f.toolbar) == list && list->currentIndex() == selected);
    for (int row = 0; row < f.audio->count(); ++row)
      HDRSHOT_CHECK(f.audio->itemData(row, Qt::CheckStateRole).toInt() == Qt::Unchecked);
    HDRSHOT_CHECK(QApplication::focusWidget() == list);
    const auto step_focus = [backwards] {
      QKeyEvent tab(QEvent::KeyPress, backwards ? Qt::Key_Backtab : Qt::Key_Tab,
                    backwards ? Qt::ShiftModifier : Qt::NoModifier);
      QApplication::sendEvent(QApplication::focusWidget(), &tab);
    };
    step_focus();
    auto* next = QApplication::focusWidget();
    HDRSHOT_CHECK(next && next != menu && !menu->isAncestorOf(next));
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click && !f.backend.request);

    // A subsequent Space on Start is safe once the focused control and the
    // visible toolbar agree. Traverse the real tab order to get there.
    for (int steps = 0; QApplication::focusWidget() != f.begin && steps < 8; ++steps)
      step_focus();
    HDRSHOT_CHECK(QApplication::focusWidget() == f.begin);
    for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
      QKeyEvent space(type, Qt::Key_Space, Qt::NoModifier);
      QApplication::sendEvent(f.begin, &space);
    }
    HDRSHOT_CHECK(f.backend.request && f.backend.request->resolved.audio == RecordingAudioSelection{});
  }
}

void start_from_an_upward_menu_uses_the_same_anchor_as_a_closed_toolbar() {
  QRect expected_waiting, expected_hud;
  for (const bool open_menu : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    const auto anchor = global_rect(f.begin->parentWidget());
    auto* list = open_audio_menu(f);
    const auto button = global_rect(f.begin);
    HDRSHOT_CHECK(global_rect(list->parentWidget()).bottom() < button.top());
    click_audio_row(*list, 0);
    HDRSHOT_CHECK(global_rect(f.begin) == button && visible_menu(f.toolbar) == list);
    if (!open_menu) f.audio->hidePopup();
    f.overlay.toggle(RecordingClock::now());
    HDRSHOT_CHECK(f.backend.request && !visible_menu(f.toolbar));
    check_compact_waiting(f, anchor);
    const auto waiting = global_rect(f.toolbar);
    const auto& request = *f.backend.request;
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(f.hud->isVisible() && !f.toolbar->isVisible());
    if (open_menu) {
      HDRSHOT_CHECK(waiting == expected_waiting && f.activation.hud_frame == expected_hud);
    } else {
      expected_waiting = waiting;
      expected_hud = f.activation.hud_frame;
    }
  }
}

void deactivation_defers_dismissal_and_does_not_close_a_reopened_menu() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.toolbar->activateWindow();
  QApplication::processEvents();

  const auto deactivate = [&] {
    auto* original = open_audio_menu(f);
    HDRSHOT_CHECK(QApplication::focusWidget() == original);
    bool refocused_owner = false;
    const auto connection = QObject::connect(qApp, &QApplication::focusChanged,
        [&](QWidget*, QWidget* next) { refocused_owner |= (next == f.audio); });
    QEvent event(QEvent::WindowDeactivate);
    QApplication::sendEvent(f.toolbar, &event);
    QObject::disconnect(connection);
    HDRSHOT_CHECK(visible_menu(f.toolbar) == original && !refocused_owner);
  };

  deactivate();
  QApplication::processEvents();
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click && f.overlay.selecting());

  // Reopening the same combo reuses its QListView. An old callback must
  // distinguish two openings even when both widget pointers are identical.
  for (auto* next : {f.audio, f.mode}) {
    deactivate();
    if (next == f.audio) f.audio->hidePopup();
    next->showPopup();
    auto* reopened = check_open_menu(f.toolbar, next);
    QApplication::processEvents();
    HDRSHOT_CHECK(visible_menu(f.toolbar) == reopened && *f.activation.outside_click);
    HDRSHOT_CHECK(!f.backend.request);
    next->hidePopup();
  }
}

void switching_and_outside_clicks_dismiss_once_and_release_the_monitor() {
  std::shared_ptr<std::function<void()>> monitor;
  QPointer<QListView> destroyed_list;
  {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.select();
    monitor = f.activation.outside_click;
    const auto anchor = global_rect(f.begin);
    auto* audio_list = open_audio_menu(f);
    click_audio_row(*audio_list, 0);
    HDRSHOT_CHECK(global_rect(f.begin) == anchor && visible_menu(f.toolbar) == audio_list);

    const auto point = f.mode->rect().center();
    mouse(f.mode, QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
    mouse(f.mode, QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
    auto* mode_list = check_open_menu(f.toolbar, f.mode);
    HDRSHOT_CHECK(!audio_list->isVisible() && audio_list != mode_list && *monitor);
    auto external_click = *monitor;
    external_click();
    qApp->processEvents();
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*monitor && f.overlay.selecting() && !f.backend.request);

    QToolButton other_target;
    other_target.show();
    int clicks = 0;
    QObject::connect(&other_target, &QToolButton::clicked, [&clicks] { ++clicks; });
    f.mode->showPopup();
    check_open_menu(f.toolbar, f.mode);
    const auto outside = other_target.rect().center();
    mouse(&other_target, QEvent::MouseButtonPress, outside, Qt::LeftButton, Qt::LeftButton);
    mouse(&other_target, QEvent::MouseButtonRelease, outside, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(clicks == 1 && !visible_menu(f.toolbar) && !*monitor && !f.backend.request);

    open_audio_menu(f);
    f.backend.defer_queries = true;
    drag(f.surface, {340, 230}, {480, 320});
    HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*monitor && f.backend.pending.size() == 1);
    const auto& [query, complete] = f.backend.pending.front();
    HDRSHOT_CHECK((query.selection.local_pixels == PixelRect{680, 460, 280, 180}));
    RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
    HDRSHOT_CHECK(f.begin->isEnabled());
    destroyed_list = open_audio_menu(f);
  }
  QApplication::processEvents();
  HDRSHOT_CHECK(destroyed_list.isNull() && !*monitor);
}

void audio_rechecks_keep_the_toolbar_and_menu_still() {
  // Comparing only the final frames misses a transient row that appears and
  // disappears within the same input event.
  struct LayoutChanges final : QObject {
    bool changed{};
    bool eventFilter(QObject*, QEvent* event) override {
      if (event->type() == QEvent::Move || event->type() == QEvent::Resize ||
          event->type() == QEvent::Show || event->type() == QEvent::Hide) changed = true;
      return false;
    }
  };
  for (const bool bottom_edge : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    if (bottom_edge) drag(f.surface, {1, 1}, f.surface->rect().bottomRight() - QPoint(1, 1));
    else f.select();
    auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
    auto* permission = f.toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
    auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
    HDRSHOT_CHECK(summary && summary->isVisible() && permission && notice);
    const auto caption = summary->text();
    HDRSHOT_CHECK(caption.contains("4:2:0") && caption.contains("30 fps"));
    auto* list = open_audio_menu(f);
    qApp->processEvents();
    LayoutChanges events;
    for (auto* widget : std::array<QWidget*, 8>{f.toolbar, f.begin->parentWidget(), list->parentWidget(),
                                               f.begin, f.audio, summary, notice, permission})
      widget->installEventFilter(&events);
    f.backend.defer_queries = true;
    RecordingAudioSelection expected;
    for (int row : {0, 0, 1, 0, 0, 1, 0, 1}) {
      if (row == 0) expected.system = !expected.system;
      else expected.microphone = !expected.microphone;
      const auto previous = f.backend.pending.size();
      click_audio_row(*list, row);
      HDRSHOT_CHECK(f.backend.pending.size() == previous + 1 && !f.begin->isEnabled());
      HDRSHOT_CHECK(!f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {}));
      f.overlay.toggle(RecordingClock::now());
      HDRSHOT_CHECK(!f.backend.request && !permission->isVisible() && !notice->isVisible());
      HDRSHOT_CHECK(!events.changed && summary->text() == caption && visible_menu(f.toolbar) == list);
      const auto& [query, complete] = f.backend.pending.back();
      HDRSHOT_CHECK(query.audio == expected);
      RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
      qApp->processEvents();
      HDRSHOT_CHECK(!events.changed && summary->text() == caption && visible_menu(f.toolbar) == list);
      HDRSHOT_CHECK(f.begin->isEnabled() && !permission->isVisible() && !notice->isVisible());
    }
    HDRSHOT_CHECK(f.backend.permission_requests == 0);
  }
}

void chroma_fallback_is_reused_only_for_the_same_video_selection() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
  f.overlay.apply_settings(f.prefs);
  f.backend.defer_queries = true;
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* summary = f.toolbar->findChild<QLabel*>("recordingSummary");
  HDRSHOT_CHECK(notice && summary);
  const auto fallback = [&] {
    HDRSHOT_CHECK(f.backend.pending.size() == 1);
    const auto [query, complete] = f.backend.pending.front();
    f.backend.pending.clear();
    HDRSHOT_CHECK(query.format.chroma_preference == RecordingChromaPreference::prefer_444);
    complete(query.id, Result<ResolvedRecording, Error>::success({query.selection, query.format,
        RecordingChroma::yuv420, Error{ErrorCode::unsupported_encoding, "test", Retryability::never, {}},
        query.audio}));
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled() && summary->text().contains("4:2:0"));
    HDRSHOT_CHECK(notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback"));
  };
  const auto check_fresh = [&] {
    HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.begin->isEnabled() && !notice->isVisible());
    HDRSHOT_CHECK(summary->isVisible() && !summary->text().contains("4:2:0"));
  };
  drag(f.surface, {31, 41}, {286, 192});
  fallback();
  const auto caption = summary->text();
  auto* list = open_audio_menu(f);
  const auto frame = global_rect(f.toolbar);
  click_audio_row(*list, 1);
  HDRSHOT_CHECK(!f.begin->isEnabled() && summary->text() == caption && global_rect(f.toolbar) == frame);
  HDRSHOT_CHECK(notice->isVisible() && notice->text() == qtTrId("recording.chroma_fallback"));
  fallback();
  escape(list);

  f.reopen();
  drag(f.surface, {31, 41}, {286, 192});
  check_fresh();
  fallback();
  drag(f.surface, {286, 192}, {240, 160});
  check_fresh();
  fallback();
  f.mode->setCurrentIndex(1);
  check_fresh();
  const auto& [query, complete] = f.backend.pending.front();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv444);
  HDRSHOT_CHECK(f.begin->isEnabled() && !notice->isVisible() && summary->text().contains("4:4:4"));
}

void audio_checklist_preserves_single_select_and_rejects_stale_start() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.toolbar->activateWindow();
  f.audio->setFocus(Qt::TabFocusReason);
  qApp->processEvents();
  HDRSHOT_CHECK(f.toolbar->focusWidget() == f.audio);
  HDRSHOT_CHECK(f.audio->isVisible() && f.audio->accessibleDescription() == qtTrId("recording.audio.none"));
  const auto get_hotkey = [&] {
    return f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {});
  };
  auto stale_none = get_hotkey();
  auto* list = open_audio_menu(f);
  const auto width = f.audio->width();
  click_audio_row(*list, 0);
  HDRSHOT_CHECK(visible_menu(f.toolbar) == list);
  HDRSHOT_CHECK(f.audio->width() == width && f.audio->accessibleDescription() == qtTrId("recording.audio.system"));
  HDRSHOT_CHECK(f.audio->itemData(0, Qt::CheckStateRole).toInt() == Qt::Checked);
  HDRSHOT_CHECK(f.mode->currentIndex() == 0 && f.backend.permission_requests == 0);
  auto stale_system = get_hotkey();
  list->setCurrentIndex(list->model()->index(1, 0));
  QKeyEvent space(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
  QApplication::sendEvent(list, &space);
  qApp->processEvents();
  HDRSHOT_CHECK(visible_menu(f.toolbar) == list);
  HDRSHOT_CHECK(f.audio->itemData(0, Qt::CheckStateRole).toInt() == Qt::Checked &&
                f.audio->itemData(1, Qt::CheckStateRole).toInt() == Qt::Checked);
  HDRSHOT_CHECK(f.audio->accessibleDescription() == qtTrId("recording.audio.both").arg(
      qtTrId("recording.audio.system"), qtTrId("recording.audio.microphone")));
  stale_system();
  stale_none();
  HDRSHOT_CHECK(!f.backend.request);
  escape(list);
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.overlay.selecting() && f.toolbar->focusWidget() == f.audio);
  auto* first_menu = open_audio_menu(f);
  HDRSHOT_CHECK(first_menu == list);
  auto current = get_hotkey();
  current();
  HDRSHOT_CHECK(!visible_menu(f.toolbar) && f.backend.request);
  HDRSHOT_CHECK((f.backend.request->resolved.audio == RecordingAudioSelection{true, true}));
  const auto attempt = f.backend.request->attempt;
  const auto resolved = f.backend.request->resolved;
  f.cancel->click();
  f.backend.update(attempt, RecordingCancelled{});
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.audio->itemData(0, Qt::CheckStateRole).toInt() == Qt::Checked &&
                f.audio->itemData(1, Qt::CheckStateRole).toInt() == Qt::Checked);
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->attempt != attempt &&
                f.backend.request->resolved.audio == resolved.audio &&
                f.backend.request->resolved.selection == resolved.selection &&
                f.backend.request->resolved.format == resolved.format);
}

void audio_survives_start_failure_and_resets_on_new_open() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  auto* list = open_audio_menu(f);
  click_audio_row(*list, 0);
  click_audio_row(*list, 1);
  escape(list);
  confirm_mode_by_mouse(f, 1);
  f.begin->click();
  const auto initial = *f.backend.request;
  HDRSHOT_CHECK((initial.resolved.audio == RecordingAudioSelection{true, true}));
  f.backend.update(initial.attempt, RecordingFailure{
      {ErrorCode::capture_failed, "test", Retryability::after_user_action, {}}, {}});
  f.backend.update(initial.attempt, RecordingReleased{});
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.selecting() && f.begin->isEnabled());
  for (int row : {0, 1}) HDRSHOT_CHECK(f.audio->itemData(row, Qt::CheckStateRole).toInt() == Qt::Checked);
  f.begin->click();
  const auto retry = *f.backend.request;
  HDRSHOT_CHECK(retry.attempt != initial.attempt && retry.resolved.audio == initial.resolved.audio &&
                retry.resolved.selection == initial.resolved.selection);
  f.backend.update(retry.attempt, RecordingFirstFrame{retry.resolved, {}, RecordingClock::now()});
  f.stop->click();
  f.backend.update(retry.attempt, RecordingReceipt{retry.resolved, std::chrono::milliseconds(100),
      f.temp.filePath("finished.mp4").toStdString()});
  f.backend.update(retry.attempt, RecordingReleased{});
  f.reopen();
  f.select();
  for (int row : {0, 1}) HDRSHOT_CHECK(f.audio->itemData(row, Qt::CheckStateRole).toInt() == Qt::Unchecked);
  HDRSHOT_CHECK(f.audio->accessibleDescription() == qtTrId("recording.audio.none"));
  f.begin->click();
  HDRSHOT_CHECK(f.backend.request->resolved.audio == RecordingAudioSelection{} && f.backend.permission_requests == 0);
}

void explicit_microphone_permission_is_separate_from_begin() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.backend.microphone_allowed = false;
  f.select();
  auto* list = open_audio_menu(f);
  click_audio_row(*list, 1);
  escape(list);
  HDRSHOT_CHECK(!f.begin->isEnabled() && !f.backend.request && f.backend.permission_requests == 0);
  auto* authorize = f.toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  HDRSHOT_CHECK(authorize->isVisible() && authorize->isEnabled());
  HDRSHOT_CHECK(notice->text() == qtTrId("recording.audio.permission_required"));
  HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")));
  authorize->click();
  HDRSHOT_CHECK(f.backend.permission_requests == 1 && !authorize->isEnabled() && !f.begin->isEnabled());
  HDRSHOT_CHECK(!f.backend.request && notice->text() == qtTrId("recording.audio.waiting_permission"));
  HDRSHOT_CHECK(!notice->styleSheet().contains(QStringLiteral("#FF7382")) &&
                !notice->styleSheet().contains(QStringLiteral("#3FC77A")));
  std::exchange(f.backend.permission, {})({RecordingAudioSource::microphone, RecordingAudioStatus::permission_denied});
  HDRSHOT_CHECK(authorize->isEnabled() && notice->text() == qtTrId("recording.audio.permission_denied"));
  HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")));
  authorize->click();
  f.backend.microphone_allowed = true;
  f.backend.defer_queries = true;
  std::exchange(f.backend.permission, {})({RecordingAudioSource::microphone, RecordingAudioStatus::available});
  qApp->processEvents();
  HDRSHOT_CHECK(!authorize->isVisible() && !notice->isVisible() && !f.begin->isEnabled());
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && !f.backend.request);
  const auto granted = global_rect(f.toolbar);
  const auto& [query, complete] = f.backend.pending.front();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  qApp->processEvents();
  HDRSHOT_CHECK(f.backend.permission_requests == 2 && f.begin->isEnabled() && !authorize->isVisible());
  HDRSHOT_CHECK(!notice->isVisible() && global_rect(f.toolbar) == granted);
  f.begin->click();
  HDRSHOT_CHECK((f.backend.request->resolved.audio == RecordingAudioSelection{false, true}));
  HDRSHOT_CHECK(f.backend.request->first_frame_deadline &&
                *f.backend.request->first_frame_deadline >= RecordingClock::now());
}

void audio_errors_follow_the_affected_source_during_rechecks() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.backend.defer_queries = true;
  auto* permission = f.toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  HDRSHOT_CHECK(permission && notice);
  auto* list = open_audio_menu(f);
  const auto fail = [&](ErrorCode code, const char* reason) {
    HDRSHOT_CHECK(f.backend.pending.size() == 1);
    const auto [query, complete] = f.backend.pending.front();
    f.backend.pending.clear();
    complete(query.id, Result<ResolvedRecording, Error>::failure(
        {code, "test", Retryability::after_user_action, {{"reason", reason}}}));
    qApp->processEvents();
    HDRSHOT_CHECK(!f.begin->isEnabled() && notice->isVisible());
  };
  click_audio_row(*list, 1);
  fail(ErrorCode::permission_denied, "microphone_permission_required");
  HDRSHOT_CHECK(permission->isVisible() && notice->text() == qtTrId("recording.audio.permission_required"));
  const auto frame = global_rect(f.toolbar);
  click_audio_row(*list, 0);
  HDRSHOT_CHECK(permission->isVisible() && notice->isVisible() && global_rect(f.toolbar) == frame);
  HDRSHOT_CHECK(!f.begin->isEnabled() && notice->text() == qtTrId("recording.audio.permission_required"));
  fail(ErrorCode::capture_failed, "system_audio_input");
  HDRSHOT_CHECK(permission->isVisible() && permission->isEnabled());
  HDRSHOT_CHECK(notice->text().count(qtTrId("recording.audio.system_unavailable")) == 1);
  HDRSHOT_CHECK(notice->text().count(qtTrId("recording.audio.permission_required")) == 1);
  click_audio_row(*list, 1);
  HDRSHOT_CHECK(!permission->isVisible() && notice->isVisible() && !f.begin->isEnabled());
  HDRSHOT_CHECK(notice->text() == qtTrId("recording.audio.system_unavailable"));
  fail(ErrorCode::capture_failed, "system_audio_input");
  click_audio_row(*list, 0);
  HDRSHOT_CHECK(!permission->isVisible() && !notice->isVisible() && !f.begin->isEnabled());
  HDRSHOT_CHECK(f.backend.pending.size() == 1 && f.backend.permission_requests == 0);
  const auto& [query, complete] = f.backend.pending.front();
  HDRSHOT_CHECK(query.audio == RecordingAudioSelection{});
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  HDRSHOT_CHECK(f.begin->isEnabled() && !permission->isVisible() && !notice->isVisible());
}

void rechecking_only_retires_confirmed_or_obsolete_errors() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  f.backend.defer_queries = true;
  auto* list = open_audio_menu(f);
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  auto* permission = f.toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
  const auto fail = [&](Error error) {
    const auto [query, complete] = f.backend.pending.back();
    complete(query.id, Result<ResolvedRecording, Error>::failure(std::move(error)));
    qApp->processEvents();
    HDRSHOT_CHECK(!f.begin->isEnabled() && notice->isVisible());
  };
  click_audio_row(*list, 0);
  fail({ErrorCode::capture_failed, "test", Retryability::after_user_action, {{"reason", "system_audio_input"}}});
  click_audio_row(*list, 1);
  HDRSHOT_CHECK(notice->text() == qtTrId("recording.audio.system_unavailable"));
  fail({ErrorCode::permission_denied, "test", Retryability::after_user_action,
        {{"reason", "microphone_permission_denied"}, {"systemAudioAvailable", "true"}}});
  HDRSHOT_CHECK(permission->isVisible() && notice->text() == qtTrId("recording.audio.permission_denied"));
  click_audio_row(*list, 0);
  fail({ErrorCode::unsupported_encoding, "test", Retryability::after_user_action,
        {{"reason", "hardware_hevc_unavailable"}, {"microphoneAvailable", "true"}}});
  HDRSHOT_CHECK(!permission->isVisible() && !notice->text().contains(qtTrId("recording.audio.permission_denied")));
  const auto message = notice->text();
  const auto frame = global_rect(f.toolbar);
  click_audio_row(*list, 0);
  HDRSHOT_CHECK(notice->isVisible() && notice->text() == message && global_rect(f.toolbar) == frame);
  const auto [query, complete] = f.backend.pending.back();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  HDRSHOT_CHECK(!notice->isVisible() && f.begin->isEnabled());
}

void startup_permission_failure_clears_after_grant() {
  Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
  f.select();
  auto* list = open_audio_menu(f);
  click_audio_row(*list, 1);
  escape(list);
  f.begin->click();
  const auto attempt = f.backend.request->attempt;
  f.backend.microphone_allowed = false;
  f.backend.update(attempt, RecordingFailure{{ErrorCode::permission_denied, "test",
      Retryability::after_user_action, {{"reason", "microphone_permission_denied"}}}, {}});
  f.backend.update(attempt, RecordingReleased{});
  qApp->processEvents();
  auto* permission = f.toolbar->findChild<QToolButton*>("recordingMicrophonePermission");
  auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
  HDRSHOT_CHECK(permission->isVisible() && notice->isVisible());
  permission->click();
  f.backend.defer_queries = true;
  std::exchange(f.backend.permission, {})({RecordingAudioSource::microphone, RecordingAudioStatus::available});
  HDRSHOT_CHECK(!f.begin->isEnabled() && !notice->isVisible() && !permission->isVisible());
  const auto [query, complete] = f.backend.pending.back();
  RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
  HDRSHOT_CHECK(f.begin->isEnabled() && !notice->isVisible() && !permission->isVisible());
}

void removing_a_failed_source_clears_the_startup_error() {
  for (const int row : {0, 1}) {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, true}, true, false});
    f.select();
    auto* list = open_audio_menu(f);
    click_audio_row(*list, 0);
    click_audio_row(*list, 1);
    escape(list);
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request.has_value());
    const auto attempt = f.backend.request->attempt;
    const auto reason = row == 0 ? "system_audio_input" : "microphone_input";
    f.backend.update(attempt, RecordingFailure{{ErrorCode::capture_failed, "test",
        Retryability::after_user_action, {{"reason", reason}}}, {}});
    f.backend.update(attempt, RecordingReleased{});
    qApp->processEvents();
    auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
    HDRSHOT_CHECK(notice && notice->isVisible() && f.begin->isEnabled());
    HDRSHOT_CHECK(notice->text() == (row == 0 ? qtTrId("recording.audio.system_unavailable")
                                             : qtTrId("recording.audio.microphone_unavailable")));
    f.backend.defer_queries = true;
    click_audio_row(*open_audio_menu(f), row);
    HDRSHOT_CHECK(!notice->isVisible() && !f.begin->isEnabled() && f.backend.pending.size() == 1);
    const auto& [query, complete] = f.backend.pending.front();
    HDRSHOT_CHECK((query.audio == RecordingAudioSelection{row == 1, row == 0}));
    RecordingBackend::answer(query, complete, RecordingChroma::yuv420);
    HDRSHOT_CHECK(!notice->isVisible() && f.begin->isEnabled());
  }
}

void unoffered_sources_and_legacy_pause_leave_the_silent_entry_usable() {
  {
    Fixture f;
    f.select();
    HDRSHOT_CHECK(!f.audio->isVisible());
    f.begin->click();
    HDRSHOT_CHECK(f.backend.request->resolved.audio == RecordingAudioSelection{});
    f.backend.update(f.backend.request->attempt,
        RecordingFirstFrame{f.backend.request->resolved, {}, RecordingClock::now()});
    HDRSHOT_CHECK(!f.pause->isVisible() && f.stop->isVisible() && f.backend.permission_requests == 0);
  }
  {
    Fixture f(RecordingHotkeyClockSample::now, false, {{true, false}, false, false});
    f.select();
    auto* list = open_audio_menu(f);
    HDRSHOT_CHECK(!(list->model()->index(1, 0).flags() & Qt::ItemIsEnabled));
    click_audio_row(*list, 1);
    HDRSHOT_CHECK(f.audio->itemData(1, Qt::CheckStateRole).toInt() == Qt::Unchecked);
    click_audio_row(*list, 0);
    escape(list);
    f.begin->click();
    HDRSHOT_CHECK((f.backend.request->resolved.audio == RecordingAudioSelection{true, false}));
    HDRSHOT_CHECK(f.backend.permission_requests == 0);
  }
}

void source_faults_are_visible_even_when_recovery_precedes_repaint() {
  using namespace std::chrono_literals;
  using Source = RecordingAudioSource;
  using Status = RecordingAudioStatus;
  for (const bool dark : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    f.select();
    auto* list = open_audio_menu(f);
    click_audio_row(*list, 0);
    click_audio_row(*list, 1);
    escape(list);
    f.begin->click();
    const auto request = *f.backend.request;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
    auto* system = f.hud->findChild<QWidget*>("recordingSystemMeter");
    auto* mic = f.hud->findChild<QWidget*>("recordingMicrophoneMeter");
    const auto send = [&](Source source, Status status, float peak, auto delta) {
      f.backend.update(request.attempt, RecordingAudioLevel{source, status, peak, now + delta});
    };
    const auto unavailable = qtTrId("recording.audio.meter_unavailable");
    struct Observer final : QObject {
      bool painted{};
      bool eventFilter(QObject* target, QEvent* event) override {
        if (event->type() == QEvent::Paint && static_cast<QWidget*>(target)->accessibleDescription() ==
            qtTrId("recording.audio.meter_unavailable")) painted = true;
        return false;
      }
    } observer;
    system->installEventFilter(&observer);
    const auto green_bars = [](QWidget* meter) {
      const auto image = meter->grab().toImage();
      int lit = 0;
      for (int i = 0; i < 5; ++i) {
        const auto color = logical_pixel(image, 7, 21 - 4 * i);
        if (color.green() > color.red() + 30 && color.green() > color.blue() + 15) ++lit;
      }
      return lit;
    };
    send(Source::microphone, Status::available, 0.f, 0ms);
    send(Source::system, Status::unavailable, 1.f, 1ms);
    send(Source::system, Status::available, 0.f, 2ms);
    send(Source::microphone, Status::available, .66f, 3ms);
    qApp->processEvents();
    HDRSHOT_CHECK(observer.painted && system->accessibleDescription() == unavailable);
    HDRSHOT_CHECK(green_bars(mic) == 4 && green_bars(system) == 0);
    HDRSHOT_CHECK(mic->accessibleDescription() == qtTrId("recording.audio.meter_level").arg(4));
    const auto red = [](QWidget* meter, int top, int bottom) {
      const auto image = meter->grab().toImage();
      for (int y = top; y < bottom; ++y) for (int x = 1; x < 14; ++x) {
        const auto ink = logical_pixel(image, x, y);
        if (ink.alpha() > 0 && ink.red() > ink.green() + 30 && ink.red() > ink.blue() + 30) return true;
      }
      return false;
    };
    HDRSHOT_CHECK(red(system, 4, 7) && red(system, 8, 19) && red(system, 24, 37));
    const auto meter = system->grab().toImage();
    // The opaque vertical stroke must be distinguishable from the tinted
    // empty bars and their surroundings, even with zero audio samples.
    const auto stroke = logical_pixel(meter, 7, 10);
    const auto bar = logical_pixel(meter, 7, 5);
    HDRSHOT_CHECK(stroke.alpha() > 220 && stroke.red() - stroke.green() > 120 && stroke != bar);
    HDRSHOT_CHECK(!red(mic, 4, 23) && !red(mic, 24, 37));
    send(Source::microphone, Status::unavailable, .99f, 4ms);
    send(Source::system, Status::available, .81f, 5ms);
    QEventLoop delay;
    QTimer::singleShot(165, &delay, &QEventLoop::quit);
    delay.exec();
    HDRSHOT_CHECK(system->accessibleDescription() == qtTrId("recording.audio.meter_level").arg(5));
    HDRSHOT_CHECK(green_bars(system) == 5);
    HDRSHOT_CHECK(!red(system, 4, 23) && !red(system, 24, 37));
    HDRSHOT_CHECK(mic->accessibleDescription() == unavailable && red(mic, 4, 7) && red(mic, 24, 37));
    send(Source::microphone, Status::available, 0.f, 6ms);
    HDRSHOT_CHECK(green_bars(mic) == 0);
    HDRSHOT_CHECK(mic->accessibleDescription() == qtTrId("recording.audio.meter_level").arg(0));
    HDRSHOT_CHECK(!red(mic, 4, 23) && !red(mic, 24, 37));
    send(Source::system, Status::unavailable, 0.f, 7ms);
    HDRSHOT_CHECK(!f.backend.stopped && f.pause->isEnabled() && f.stop->isEnabled());
    f.stop->click();
    HDRSHOT_CHECK(f.backend.stopped && !f.hud->isVisible() && system->accessibleDescription().isEmpty());
  }
}

void hud_only_actions_are_interactive_and_pause_freezes_media_display() {
  using namespace std::chrono_literals;
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, false});
  f.windows.reduce_motion = true;
  f.select();
  auto* list = open_audio_menu(f);
  click_audio_row(*list, 0);
  click_audio_row(*list, 1);
  escape(list);
  f.begin->click();
  const auto request = *f.backend.request;
  const auto now = RecordingClock::now();
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now, now - 5s});
  auto* system = f.hud->findChild<QWidget*>("recordingSystemMeter");
  auto* microphone = f.hud->findChild<QWidget*>("recordingMicrophoneMeter");
  auto* signal = f.hud->findChild<QWidget*>("recordingSignal");
  auto* elapsed = f.hud->findChild<QLabel*>("recordingElapsedTime");
  HDRSHOT_CHECK(system->isVisible() && microphone->isVisible() && signal->isVisible() && elapsed->text() == "00:05");
  HDRSHOT_CHECK(logical_pixel(signal->grab().toImage(), 5, 19) == QColor("#D32F2F"));
  HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  for (auto* widget : {signal, system, microphone, static_cast<QWidget*>(elapsed)})
    HDRSHOT_CHECK(widget->testAttribute(Qt::WA_TransparentForMouseEvents));
  for (auto* action : {f.stop, f.pause}) {
    HDRSHOT_CHECK(action->isVisible() && action->size() == QSize(38, 38));
    HDRSHOT_CHECK(action->window()->size() == action->size());
    HDRSHOT_CHECK(action->window()->windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
    HDRSHOT_CHECK(!action->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
#ifdef _WIN32
    const auto hit_area = action->window()->grab().toImage();
    for (int y = 0; y < hit_area.height(); ++y)
      for (int x = 0; x < hit_area.width(); ++x)
        HDRSHOT_CHECK(hit_area.pixelColor(x, y).alpha() != 0);
#endif
  }
  const auto stop_position = f.stop->window()->geometry();
  const auto pause_position = f.pause->window()->geometry();
  HDRSHOT_CHECK(stop_position.right() < system->mapToGlobal(QPoint{}).x() &&
                pause_position.left() > microphone->mapToGlobal(QPoint{microphone->width(), 0}).x());
  HDRSHOT_CHECK(logical_pixel(f.stop->grab().toImage(), 19, 7) == QColor("#D32F2F"));
  f.backend.update(request.attempt, RecordingAudioLevel{RecordingAudioSource::system, RecordingAudioStatus::available, .67f, now});
  f.backend.update(request.attempt, RecordingAudioLevel{RecordingAudioSource::microphone, RecordingAudioStatus::available, 0.f, now});
  HDRSHOT_CHECK(system->accessibleDescription() == qtTrId("recording.audio.meter_level").arg(4));
  HDRSHOT_CHECK(microphone->accessibleDescription() == qtTrId("recording.audio.meter_level").arg(0));
  HDRSHOT_CHECK(logical_pixel(system->grab().toImage(), 7, 21) != logical_pixel(microphone->grab().toImage(), 7, 21));
  f.backend.update(request.attempt, RecordingAudioLevel{
      RecordingAudioSource::microphone, RecordingAudioStatus::unavailable, 0.f, now + 1ms});
  HDRSHOT_CHECK(microphone->accessibleDescription() == qtTrId("recording.audio.meter_unavailable"));
  f.pause->click();
  f.pause->click();
  HDRSHOT_CHECK(f.backend.pause_commands.size() == 1 && !f.pause->isEnabled() && f.stop->isEnabled());
  const auto paused = f.backend.pause_commands.back();
  f.backend.update(request.attempt, RecordingPauseApplied{paused.sequence, true, paused.at, 5s});
  const auto held_meter = system->grab().toImage();
  const auto paused_icon = signal->grab().toImage();
  f.backend.update(request.attempt, RecordingAudioLevel{
      RecordingAudioSource::system, RecordingAudioStatus::available, 1.f, paused.at + 1s});
  HDRSHOT_CHECK(system->grab().toImage() == held_meter && signal->grab().toImage() == paused_icon);
  HDRSHOT_CHECK(elapsed->text() == "00:05" && f.hud->accessibleName() == qtTrId("recording.pause.paused"));
  HDRSHOT_CHECK(f.pause->isEnabled() && f.pause->accessibleName() == qtTrId("recording.pause.resume"));
  HDRSHOT_CHECK(f.stop->window()->geometry() == stop_position && f.pause->window()->geometry() == pause_position);
  f.pause->click();
  HDRSHOT_CHECK(f.backend.pause_commands.size() == 2 && !f.pause->isEnabled());
  const auto resume = f.backend.pause_commands.back();
  HDRSHOT_CHECK(!resume.paused && f.stop->isEnabled());
  f.backend.update(request.attempt, RecordingPauseApplied{resume.sequence, false, resume.at, 5s});
  HDRSHOT_CHECK(f.pause->isEnabled() && f.pause->accessibleName() == qtTrId("recording.pause.pause"));
  HDRSHOT_CHECK(f.hud->accessibleName() == qtTrId("recording.pause.recording") && f.stop->window()->geometry() == stop_position);
  f.stop->click();
  HDRSHOT_CHECK(!f.hud->isVisible() && !f.pause->isVisible() && !f.stop->isVisible() && f.backend.stopped);
}

void hover_action(QWidget& window, bool hovered) {
  if (hovered) {
    const auto local = window.rect().center();
    QEnterEvent enter(local, local, window.mapToGlobal(local));
    QApplication::sendEvent(&window, &enter);
  } else {
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(&window, &leave);
  }
}

void action_feedback_stays_in_the_existing_hud_through_resume_and_timeout() {
  for (const auto fallback : {false, true}) {
    using namespace std::chrono_literals;
    Fixture f(RecordingHotkeyClockSample::now, true, {{}, true, true});
    f.backend.confirm_stops = false;
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, fallback ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    const auto error_ink = fallback ? QStringLiteral("#FF9AA5") : QStringLiteral("#A72424");
    if (fallback) {
      f.prefs.recording_chroma = RecordingChromaPreference::prefer_444;
      f.overlay.apply_settings(f.prefs);
    }
    // Right/bottom edge stresses both screen clamping and action insets without a live display.
    const auto edge = f.surface->rect().bottomRight() - QPoint(2, 2);
    const auto from = edge - QPoint(180, 150);
    mouse(f.surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, edge, Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, edge, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    HDRSHOT_CHECK(f.begin->isEnabled());
    f.begin->click();
    const auto request = *f.backend.request;
    auto resolved = request.resolved;
    if (fallback) resolved.chroma = RecordingChroma::yuv420;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
    f.backend.update(request.attempt, RecordingFirstFrame{resolved, {}, now, now - 5s});
    auto* feedback = f.hud->findChild<QLabel*>("recordingActionFeedback");
    auto* notice = f.hud->findChild<QLabel*>("recordingHudNotice");
    HDRSHOT_CHECK(feedback && !feedback->isVisible() && notice->isVisible() == fallback);
    auto& stop = *f.stop->window();
    auto& pause = *f.pause->window();
    const auto hud_bounds = f.hud->geometry();
    const auto stop_bounds = stop.geometry();
    const auto pause_bounds = pause.geometry();
    const auto hud_native = f.hud->winId();
    const auto stop_native = stop.winId();
    const auto pause_native = pause.winId();
    const auto window_count = QApplication::topLevelWidgets().size();
    const auto check_feedback = [&](const char* id) {
      const QRect feedback_bounds(feedback->mapToGlobal(QPoint{}), feedback->size());
      HDRSHOT_CHECK(feedback->isVisible() && feedback->text() == qtTrId(id));
      HDRSHOT_CHECK(!feedback->isWindow() && feedback->window() == f.hud);
      HDRSHOT_CHECK(feedback->testAttribute(Qt::WA_TransparentForMouseEvents));
      HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
      HDRSHOT_CHECK(hud_bounds.contains(feedback_bounds) && f.surface->screen()->availableGeometry().contains(hud_bounds));
      HDRSHOT_CHECK(!feedback_bounds.intersects(stop_bounds) && !feedback_bounds.intersects(pause_bounds));
      HDRSHOT_CHECK(hud_bounds == f.hud->geometry() && stop_bounds == stop.geometry() && pause_bounds == pause.geometry());
      HDRSHOT_CHECK(hud_native == f.hud->winId() && stop_native == stop.winId() && pause_native == pause.winId());
      HDRSHOT_CHECK(QApplication::topLevelWidgets().size() == window_count);
      HDRSHOT_CHECK(f.stop->isEnabled() && f.stop->toolTip().isEmpty() && f.pause->toolTip().isEmpty());
      HDRSHOT_CHECK(notice->isVisible() == fallback);
    };
    hover_action(stop, true);
    check_feedback("recording.hint.stop");
    hover_action(stop, false);
    HDRSHOT_CHECK(!feedback->isVisible());
    hover_action(pause, true);
    check_feedback("recording.hint.pause");
    f.pause->click();
    HDRSHOT_CHECK(!feedback->isVisible() && !f.pause->isEnabled());
    auto command = f.backend.pause_commands.back();
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, true, command.at, 5s});
    check_feedback("recording.hint.resume");
    hover_action(pause, false);
    HDRSHOT_CHECK(!feedback->isVisible());
    f.pause->click();
    command = f.backend.pause_commands.back();
    HDRSHOT_CHECK(!command.paused);
    check_feedback("recording.hint.resuming");
    hover_action(stop, true);
    check_feedback("recording.hint.resuming");
    const Error timeout{ErrorCode::capture_failed, "test", Retryability::after_user_action,
                        {{"reason", "recording_resume_frame"}}};
    f.backend.update(request.attempt, RecordingPauseRejected{command.sequence + 1, timeout});
    check_feedback("recording.hint.resuming");
    f.backend.update(request.attempt, RecordingPauseRejected{command.sequence, timeout});
    check_feedback("recording.hint.resume_failed");
    HDRSHOT_CHECK(feedback->styleSheet().contains(error_ink));
    HDRSHOT_CHECK(f.pause->isEnabled() && feedback->accessibleDescription() == qtTrId("recording.pause.resume_frame"));
    f.pause->click();
    command = f.backend.pause_commands.back();
    check_feedback("recording.hint.resuming");
    HDRSHOT_CHECK(!feedback->styleSheet().contains(error_ink));
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, false, command.at, 5s,
        f.windows.generation});
    check_feedback("recording.hint.stop");
    hover_action(stop, false);
    HDRSHOT_CHECK(!feedback->isVisible() && feedback->accessibleDescription().isEmpty());
    f.pause->click();
    command = f.backend.pause_commands.back();
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, true, command.at, 5s});
    f.pause->click();
    command = f.backend.pause_commands.back();
    check_feedback("recording.hint.resuming");
    f.stop->click();
    HDRSHOT_CHECK(!feedback->isVisible() && !f.hud->isVisible() && f.backend.stopped);
    hover_action(stop, true);
    HDRSHOT_CHECK(feedback->isHidden());
    f.backend.update(request.attempt, RecordingPauseApplied{command.sequence, false, command.at, 5s,
        f.windows.generation});
    HDRSHOT_CHECK(!feedback->isVisible() && !f.hud->isVisible());
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingReleased{});
  }
}


void failed_start_uses_error_color_and_retry_returns_to_neutral_waiting() {
  for (const bool dark : {false, true}) {
    Fixture f;
    auto palette = f.surface->palette();
    palette.setColor(QPalette::Window, dark ? Qt::black : Qt::white);
    f.surface->setPalette(palette);
    f.select();
    const auto anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, anchor);
    auto* notice = f.toolbar->findChild<QLabel*>("recordingNotice");
    auto* waiting = f.toolbar->findChild<QLabel*>("recordingWaiting");
    const auto neutral = waiting->palette().color(QPalette::WindowText);
    HDRSHOT_CHECK(neutral == QColor(dark ? "#E7E9EC" : "#343940"));
    HDRSHOT_CHECK(f.begin->parentWidget()->styleSheet().contains(
        dark ? QStringLiteral("#26292E") : QStringLiteral("#F5F6F8"), Qt::CaseInsensitive));
    const auto request = *f.backend.request;
    const RecordingFailure failure{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
        {{"reason", "recording_first_sync"}}}, {}};
    f.backend.update(request.attempt, failure);
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(!waiting->isVisible() && notice->isVisible() && notice->text() == qtTrId("recording.capture_failed"));
    HDRSHOT_CHECK(notice->styleSheet().contains(QStringLiteral("#FF7382")) &&
                  notice->styleSheet().contains(dark ? QStringLiteral("rgba(111,30,38,245)")
                                                      : QStringLiteral("rgba(255,225,228,248)")));
    HDRSHOT_CHECK(f.begin->isEnabled());
    const auto retry_anchor = global_rect(f.begin->parentWidget());
    f.begin->click();
    check_compact_waiting(f, retry_anchor);
    HDRSHOT_CHECK(waiting->palette().color(QPalette::WindowText) == neutral);
  }
}

void first_sync_failure_uses_the_general_capture_message() {
  const RecordingFailure failure{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
      {{"reason", "recording_first_sync"}}}, {}};
  HDRSHOT_CHECK(recording_failure_message(failure) == qtTrId("recording.capture_failed"));
}

void saved_writer_stall_is_distinct_from_a_source_interruption() {
  RecordingFailure issue{{ErrorCode::capture_failed, "test", Retryability::after_user_action,
      {{"reason", "recording_media_stalled"}, {"recording_interruption_saved", "true"}}}, {}};
  const auto stalled = qtTrId("recording.audio.write_stalled_saved");
  HDRSHOT_CHECK(recording_failure_message(issue) == stalled.arg(qtTrId("recording.audio.label")));
  issue.error.safe_context["audio_source"] = "microphone";
  const auto mic = qtTrId("recording.audio.microphone");
  HDRSHOT_CHECK(recording_failure_message(issue) == stalled.arg(mic));
  issue.error.safe_context["reason"] = "recording_audio_continuity";
  HDRSHOT_CHECK(recording_failure_message(issue) == qtTrId("recording.audio.source_interrupted").arg(mic));
  issue.error.safe_context.erase("recording_interruption_saved");
  HDRSHOT_CHECK(recording_failure_message(issue) != stalled.arg(mic));
}

void startup_and_shutdown_use_the_same_protection_generation() {
  for (const bool result_first : {false, true}) {
    Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
    f.backend.confirm_stops = false;
    f.select();
    auto* list = open_audio_menu(f);
    const auto toolbar_id = f.toolbar->internalWinId();
    HDRSHOT_CHECK(toolbar_id && *f.activation.outside_click);
    const auto active_before_toggle = f.activation.last;
    click_audio_row(*list, 0);
    click_audio_row(*list, 1);
    HDRSHOT_CHECK(visible_menu(f.toolbar) == list && f.activation.last == active_before_toggle);
    f.backend.on_start = [&] {
      HDRSHOT_CHECK(f.windows.prepared_attempt == f.backend.request->attempt);
      HDRSHOT_CHECK(!visible_menu(f.toolbar) && !*f.activation.outside_click);
      HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::toolbar) == f.toolbar && f.toolbar->isVisible());
      HDRSHOT_CHECK(f.toolbar->internalWinId() == toolbar_id);
      for (auto& window : f.windows.widgets)
        HDRSHOT_CHECK(!window || window->isWindow());
      HDRSHOT_CHECK(!f.hud->isVisible() && !f.stop->isVisible() && !f.pause->isVisible());
    };
    f.overlay.prepare_hotkey(RecordingClock::now(), [] {}, [] {})();
    QApplication::processEvents();
    const auto request = *f.backend.request;
    const auto generation = f.windows.generation;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
    f.backend.update(request.attempt, RecordingProtectionReady{generation + 1});
    HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
    HDRSHOT_CHECK(!f.windows.get(RecordingWindowRole::border)->isVisible());
    f.backend.update(request.attempt, RecordingProtectionReady{generation});
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::border)->isVisible());
    HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
    const auto native = f.hud->winId();
    f.backend.update(request.attempt, RecordingAudioLevel{RecordingAudioSource::system, RecordingAudioStatus::available, .5f, now});
    HDRSHOT_CHECK(f.hud->winId() == native);
    f.stop->click();
    HDRSHOT_CHECK(f.backend.stopped->protection_generations == std::vector{generation});
    HDRSHOT_CHECK(!f.hud->isVisible() && !f.stop->isVisible() && !f.pause->isVisible());
    HDRSHOT_CHECK(f.windows.get(RecordingWindowRole::timer) == f.hud);
    f.backend.update(request.attempt, RecordingProtectionDrained{generation + 1});
    HDRSHOT_CHECK(f.windows.drains == 0 && f.overlay.busy());
    if (result_first) f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{generation});
    HDRSHOT_CHECK(f.windows.drains == 1 && !f.windows.get(RecordingWindowRole::timer) && f.overlay.busy());
    f.backend.update(request.attempt, RecordingReleased{});
    if (!result_first) {
      HDRSHOT_CHECK(f.overlay.busy() && !f.overlay.selecting());
      f.backend.update(request.attempt, RecordingCancelled{});
    }
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting() && f.toolbar->isVisible());
  }
}

void recording_actions_follow_the_requested_hud_frame_across_attempts() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  QWidget settings;
  settings.show();
  f.overlay.set_settings_active(true);
  qApp->processEvents();
  f.overlay.set_settings_active(false);
  // The auxiliary settings window can still be visible, but it does not own overlay input.
  HDRSHOT_CHECK(settings.isVisible());
  auto* stop = f.stop->window();
  auto* pause = f.pause->window();
  const auto check_placement = [&] {
    const auto frame = f.activation.hud_frame;
    const auto stop_frame = f.activation.action_frames.at(stop);
    const auto pause_frame = f.activation.action_frames.at(pause);
    HDRSHOT_CHECK(frame.contains(stop_frame) && frame.contains(pause_frame));
    HDRSHOT_CHECK(stop_frame.size() == f.stop->size() && pause_frame.size() == f.pause->size());
    HDRSHOT_CHECK(stop_frame.left() - frame.left() == frame.right() - pause_frame.right());
    HDRSHOT_CHECK(stop_frame.top() == pause_frame.top() && stop_frame.right() < pause_frame.left());
    return pause_frame.left() - stop_frame.left();
  };
  QRect previous;
  int previous_actions_gap = 0;
  for (const bool dual_source : {false, true}) {
    const auto anchor = dual_source ? QPoint(520, 310) : QPoint(25, 35);
    const auto end = anchor + QPoint(160, 125);
    mouse(f.surface, QEvent::MouseButtonPress, anchor, Qt::LeftButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
    mouse(f.surface, QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
    qApp->processEvents();
    if (dual_source) {
      auto* sources = open_audio_menu(f);
      click_audio_row(*sources, 0);
      click_audio_row(*sources, 1);
      escape(sources);
      f.activation.retain_qt_hud_origin = true;
    }
    f.begin->click();
    const auto request = *f.backend.request;
    HDRSHOT_CHECK(request.resolved.audio == (RecordingAudioSelection{dual_source, dual_source}));
    const auto placements_before_visibility = f.activation.action_placements;
    // The underlying panel can be recreated independently of the Qt action rectangle.
    f.activation.displace_prepared_action = true;
    const auto now = RecordingClock::now();
    f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now, now});
    f.activation.displace_prepared_action = false;
    qApp->processEvents();
    HDRSHOT_CHECK(stop->isVisible() && pause->isVisible() && settings.isVisible());
    HDRSHOT_CHECK(f.activation.action_placements >= placements_before_visibility + 2);
    const auto gap = check_placement();
    if (dual_source) {
      HDRSHOT_CHECK(f.hud->geometry().topLeft() == previous.topLeft());
      HDRSHOT_CHECK(!previous.intersects(f.activation.hud_frame) && gap > previous_actions_gap);
      const auto placements = f.activation.action_placements;
      f.backend.update(request.attempt, RecordingAudioLevel{
          RecordingAudioSource::system, RecordingAudioStatus::available, .4f, now});
      f.backend.update(request.attempt, RecordingAudioLevel{
          RecordingAudioSource::microphone, RecordingAudioStatus::available, .8f, now});
      HDRSHOT_CHECK(f.activation.action_placements == placements);
    }
    previous = f.activation.hud_frame;
    previous_actions_gap = gap;
    f.stop->click();
    f.backend.update(request.attempt, RecordingCancelled{});
    f.backend.update(request.attempt, RecordingProtectionDrained{f.windows.generation});
    f.backend.update(request.attempt, RecordingReleased{});
    qApp->processEvents();
    HDRSHOT_CHECK(f.overlay.selecting());
  }
}

void recording_controls_remain_available_without_a_protection_generation() {
  Fixture f(RecordingHotkeyClockSample::now, true, {{true, true}, true, true});
  f.windows.allow_protection = false;
  f.select();
  f.begin->click();
  const auto request = *f.backend.request;
  HDRSHOT_CHECK(f.windows.prepares == 1 && !f.backend.stopped);
  const auto now = RecordingClock::now();
  f.backend.update(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
  f.backend.update(request.attempt, RecordingProtectionReady{f.windows.generation});
  f.overlay.border_lost(now);
  qApp->processEvents();
  HDRSHOT_CHECK(f.overlay.recording() && !f.backend.stopped && f.windows.prepares == 1);
  HDRSHOT_CHECK(f.hud->isVisible() && f.stop->isVisible() && f.pause->isVisible());
  HDRSHOT_CHECK(f.hud->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!f.stop->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));
  HDRSHOT_CHECK(!f.pause->window()->windowFlags().testFlag(Qt::WindowTransparentForInput));

  f.pause->click();
  const auto pause = f.backend.pause_commands.back();
  HDRSHOT_CHECK(pause.paused);
  f.backend.update(request.attempt, RecordingPauseApplied{pause.sequence, true, pause.at, {}});
  f.pause->click();
  const auto resume = f.backend.pause_commands.back();
  HDRSHOT_CHECK(!resume.paused && resume.sequence != pause.sequence);
  f.backend.update(request.attempt, RecordingPauseApplied{resume.sequence, false, resume.at, {}});
  HDRSHOT_CHECK(f.pause->isEnabled() && f.stop->isVisible() && !f.backend.stopped);

  f.stop->click();
  HDRSHOT_CHECK(f.backend.stopped && f.backend.stopped->reason == RecordingStopReason::user &&
                f.backend.stopped->protection_generations.empty());
  f.backend.update(request.attempt, RecordingCancelled{});
  f.backend.update(request.attempt, RecordingReleased{});
  HDRSHOT_CHECK(f.overlay.selecting() && f.windows.drains == 0 && f.windows.prepares == 1);
}

}  // namespace

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  if (app.arguments().contains("--trigger-display"))
    return hdrshot::test::run({
        {"first press chooses the recording display for seam drags and window clicks", first_press_picks_the_display_for_drag_or_window_click},
        {"cancelled or empty first selections allow another display", abandoned_first_press_allows_a_different_display}});
#ifdef Q_OS_WIN
  if (app.arguments().contains("--windows-hover-hit-test"))
    return hdrshot::test::run({{"Windows recording hover retains mouse input", windows_hover_hit_test}});
#endif
  return hdrshot::test::run({{"default recording open keeps short manual drags", original_recording_open_keeps_manual_click_and_short_drag},
                            {"recording catalog preview and frontmost window click", catalog_hover_previews_then_click_commits_the_front_window_once},
                            {"recording candidate drag threshold latches", crossing_the_candidate_threshold_keeps_manual_drag_after_moving_back},
                            {"empty, failed and blocked recording catalogs preserve manual input", empty_failed_and_blocked_catalogs_keep_short_manual_drags},
                            {"late recording catalog completion and reopened overlay", late_catalog_cannot_steal_a_manual_press_and_old_open_cannot_replace_new},
                            {"settings cancel and refresh the recording catalog", settings_pause_cancels_pending_catalog_and_refreshes_once_on_return},
                            {"display topology invalidates the recording catalog and pressed input", display_topology_invalidates_installed_catalog_and_discards_pressed_gesture},
                            {"window catalog ignores mixed Qt and Quartz topology", catalog_rejects_a_mixed_qt_and_quartz_topology},
                            {"recording window catalog retries a retiring worker once", reopened_catalog_retries_a_retiring_worker_once},
                            {"selection escape and close", selecting_cancel_and_escape_cover_focused_widgets},
                            {"popup consumes first escape", popup_escape_is_consumed_before_selection_escape},
                            {"shared popup commits mouse and keyboard once", popup_commits_the_shared_list_selection_once},
                            {"explicit recording mode confirmation and failed-save retry", only_confirmed_modes_persist_and_same_row_retries_without_probing},
                            {"SDR gamut summary and start request", sdr_gamut_summary_matches_the_frozen_request},
                            {"disabled HDR has a distinct marker and muted text", disabled_hdr_is_visible_in_both_toolbar_themes},
                            {"SDR target blocks HDR and preserves active preference", known_sdr_blocks_hdr_and_only_explicit_sdr_overrides_hdr},
                            {"startup cancellation restores selection", startup_escape_and_close_return_same_selection_after_cancel},
                            {"recording escape does not stop", recording_escape_does_not_stop_and_close_is_hidden},
                            {"recording overlay locks the physical ROI and toolbar through stop",
                             record_through_toolbar},
                            {"toolbar paints both themes and expands with elapsed time", running_time_expands_and_toolbar_background_is_painted},
                            {"recording border and eight edge cursors", selection_border_and_edge_cursors},
                            {"native-window handoff and recording overlay roles", native_handoff_keeps_old_identity_and_paints_only_the_new_border},
                            {"action panels follow the requested HUD and reconcile at show across attempts",
                             recording_actions_follow_the_requested_hud_frame_across_attempts},
                            {"recording border borrows only missing screen-edge pixels", recording_border_borrows_only_missing_pixels_at_the_screen_edges},
                            {"default window adapter keeps a visible full-screen border", no_exclusion_support_keeps_the_legacy_border_visible},
                            {"quit forwards confirmation boundary and waits for release", quit_preserves_confirmation_cutoff_and_waits_for_release},
                            {"recording blocks screenshots through result and release", recording_blocks_screenshots_until_result_and_release},
                            {"re-recording suspends save feedback", recording_hides_previous_save_until_cancel_failure_or_release},
                            {"deferred hotkeys and menu retain their original intent", deferred_recording_input_keeps_its_original_intent},
                            {"native callback after release ignores a press during Saving", hotkey_callback_after_release_keeps_saving_press_ignored},
                            {"native stop preserves the attempt timeline across sleep", native_stop_uses_attempt_anchor_across_sleep},
                            {"native hotkey does not cross a settings transition", native_hotkey_does_not_cross_a_settings_transition},
                            {"current EDR and unknown display range", current_edr_classification_and_unknown_target_allow_hdr},
                            {"hotkeys preserve target, display range and mode", late_hotkeys_cannot_start_a_different_display_or_mode},
                            {"display range changes invalidate old menus and queries", display_changes_retire_menus_and_ignore_out_of_order_probes},
                            {"native target checks before confirmation, start and retry", native_range_is_checked_at_selection_confirmation_start_and_retry},
                            {"deferred stop stays with its original attempt", deferred_stop_cannot_stop_a_different_attempt},
                            {"screenshots block recording through export publication", screenshot_blocks_recording_while_selecting_and_through_export_publication},
                            {"settings updates supersede stale capability queries", settings_refresh_discards_stale_capability_and_preserves_running_request},
                            {"explicit settings own input and preserve ROI", settings_owns_selection_while_opened_and_returns_updated_roi},
                            {"native display change detected without new Qt geometry", native_display_change_is_seen_with_identical_qt_geometry},
                            {"display origin keeps recording; changed resolution stops", display_origin_is_live_but_resolution_stops_recording},
                            {"saving hint waits for the current cutoff", saving_hint_waits_for_the_current_cutoff},
                            {"elapsed comes from the media timeline", elapsed_uses_the_media_timeline_anchor},
                            {"startup timeout returns to the same selection with a reason", startup_timeout_is_distinct_and_returns_to_retry},
                            {"late first frame does not overtake the startup deadline", late_first_frame_cannot_beat_the_gui_timer},
                            {"start-time fallback displays actual chroma", start_time_chroma_fallback_displays_the_delivered_format},
                            {"audio checks keep the panel and menu still", audio_rechecks_keep_the_toolbar_and_menu_still},
                            {"chroma fallback stays with its video selection", chroma_fallback_is_reused_only_for_the_same_video_selection},
                            {"audio checklist and stale shortcut", audio_checklist_preserves_single_select_and_rejects_stale_start},
                            {"audio retained only for the same selection retry", audio_survives_start_failure_and_resets_on_new_open},
                            {"embedded menu geometry, anchor and input region", embedded_menus_keep_body_anchor_and_fit_both_rows_on_first_show},
                            {"menu padding and Tab/Backtab before Space on Start", menu_padding_keeps_selection_and_tab_leaves_before_starting},
                            {"starting from upward menu keeps waiting and HUD anchors", start_from_an_upward_menu_uses_the_same_anchor_as_a_closed_toolbar},
                            {"deactivation defers dismissal and preserves a newer menu", deactivation_defers_dismissal_and_does_not_close_a_reopened_menu},
                            {"switching, outside clicks and monitor teardown", switching_and_outside_clicks_dismiss_once_and_release_the_monitor},
                            {"explicit microphone permission before start", explicit_microphone_permission_is_separate_from_begin},
                            {"audio errors follow the selected sources", audio_errors_follow_the_affected_source_during_rechecks},
                            {"partial probe results retire only resolved errors", rechecking_only_retires_confirmed_or_obsolete_errors},
                            {"startup permission failure clears after grant", startup_permission_failure_clears_after_grant},
                            {"deselecting a failed source clears its startup error", removing_a_failed_source_clears_the_startup_error},
                            {"legacy silent entry and unoffered sources", unoffered_sources_and_legacy_pause_leave_the_silent_entry_usable},
                            {"HUD input, audio levels and confirmed pause", hud_only_actions_are_interactive_and_pause_freezes_media_display},
                            {"independent HUD source faults and transient recovery", source_faults_are_visible_even_when_recovery_precedes_repaint},
                            {"HUD action hints, resume wait and timeout", action_feedback_stays_in_the_existing_hud_through_resume_and_timeout},
                            {"first synchronization failure is a capture failure", first_sync_failure_uses_the_general_capture_message},
                            {"saved writer stall names the write timeout", saved_writer_stall_is_distinct_from_a_source_interruption},
                            {"failed starts are red and retry waits are neutral", failed_start_uses_error_color_and_retry_returns_to_neutral_waiting},
                            {"protected HUD keeps its hosts through drain", startup_and_shutdown_use_the_same_protection_generation},
                            {"recording controls survive missing exclusion", recording_controls_remain_available_without_a_protection_generation}});
}

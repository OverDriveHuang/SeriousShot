#include "platform/cpu/cpu_analysis_port.hpp"
#include "analyzer_native_drag.hpp"
#include "analyzer_original_export_contract.hpp"
#include "platform/windows/windows_analysis_backend.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_color.hpp"
#include "platform/windows/windows_qt_analyzer_controller.hpp"
#include "test_support.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/analyzer_window.hpp"
#include "ui/qt/source_presentation_controller.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include <cmath>
#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEvent>
#include <QMouseEvent>
#include <QPointer>
#include <QProcess>
#include <QThread>
#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <windows.h>

using namespace hdrshot;
namespace {
// Use the real hand-off, including the native child created before show().
// A prior top-level window in this process could consume the startup hint.
ExportSnapshot startup_snapshot(unsigned sequence) {
  auto desktop = std::make_shared<FrozenDesktop>();
  desktop->frame_id = {sequence};
  desktop->display_generation = 1;
  CanonicalFrameSegment segment;
  segment.display_id = {1};
  segment.size_px = {64, 48};
  segment.point_pixel_scale = 1;
  desktop->desktop_bounds_points = segment.desktop_frame_points = {0, 0, 64, 48};
  segment.encoding = WindowsColor::linear_p3_encoding();
  segment.pixel_format = PixelFormat::rgba32_float;
  segment.display_dynamic_range = DisplayDynamicRange::sdr;
  segment.rgba_float.assign(64 * 48 * 4, 1.0f);
  desktop->canonical_segments.push_back(std::move(segment));
  ExportSnapshot shot;
  shot.session_id = {sequence};
  shot.operation_id = {sequence};
  shot.frozen_desktop = desktop;
  shot.target_display_id = {1};
  shot.selection = {1, {0, 0, 64, 48}};
  shot.annotations.revision = 1;
  shot.annotation_render_plan = std::make_shared<AnnotationRenderPlan>(
      AnnotationRenderPlan{1, {64, 48}, {}, shot.selection.desktop_rect,
                           AnnotationScale::from(1).value()});
  return shot;
}

void check_analyzer_startup(WORD show) {
  STARTUPINFOW startup{};
  GetStartupInfoW(&startup);
  HDRSHOT_CHECK((startup.dwFlags & STARTF_USESHOWWINDOW) && startup.wShowWindow == show);
  QApplication::setQuitOnLastWindowClosed(false);
  WindowsQtAnalyzerController controller(*qApp, [](auto &&...) { return false; },
      [] { return SettingsSnapshot{}; }, [](std::string) {}, nullptr);
  for (unsigned sequence : {1u, 2u}) {
    int callbacks = 0;
    bool accepted = false;
    controller.open(startup_snapshot(sequence), [&](auto result) {
      ++callbacks;
      accepted = result && result.value();
    });
    QElapsedTimer timer;
    timer.start();
    while (!callbacks && timer.elapsed() < 12000) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
      QThread::msleep(2);
    }
    HDRSHOT_CHECK(callbacks == 1 && accepted);
    QCoreApplication::processEvents();
    QPointer<AnalyzerWindow> analyzer;
    for (auto *widget : QApplication::topLevelWidgets()) {
      if (auto *candidate = dynamic_cast<AnalyzerWindow *>(widget)) {
        HDRSHOT_CHECK(!analyzer);
        analyzer = candidate;
      }
    }
    HDRSHOT_CHECK(analyzer && analyzer->isVisible());
    const auto top = reinterpret_cast<HWND>(analyzer->internalWinId());
    const auto surface = reinterpret_cast<HWND>(
        analyzer->source_widget()->presentation_surface()->internalWinId());
    std::cout << "startup=" << show << " open=" << sequence
              << " qtVisible=1 nativeVisible=" << !!IsWindowVisible(top) << '\n';
    HDRSHOT_CHECK(top && IsWindowVisible(top) && !IsIconic(top));
    HDRSHOT_CHECK(MonitorFromWindow(top, MONITOR_DEFAULTTONULL));
    HDRSHOT_CHECK(surface && IsWindowVisible(surface) && GetAncestor(surface, GA_ROOT) == top);
    analyzer->set_close_confirmation([] { return true; });
    HDRSHOT_CHECK(controller.close_windows());
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    HDRSHOT_CHECK(!analyzer);
  }
}

void launch_analyzer_check(WORD show) {
  // Keep the child on the caller's desktop, including isolated CI desktops.
  wchar_t desktop[256]{};
  HDRSHOT_CHECK(GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()),
                                         UOI_NAME, desktop, sizeof(desktop), nullptr));
  QProcess child;
  child.setCreateProcessArgumentsModifier([show, &desktop](QProcess::CreateProcessArguments *args) {
    args->startupInfo->lpDesktop = desktop;
    args->startupInfo->dwFlags |= STARTF_USESHOWWINDOW;
    args->startupInfo->wShowWindow = show;
  });
  child.setProcessChannelMode(QProcess::MergedChannels);
  child.start(QCoreApplication::applicationFilePath(),
              {QStringLiteral("--startup-child"), QString::number(show)});
  HDRSHOT_CHECK(child.waitForStarted());
  const bool finished = child.waitForFinished(35000);
  std::cout << child.readAll().constData() << std::flush;
  HDRSHOT_CHECK(finished && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0);
}

analysis::Input fixture() {
  analysis::FloatImage pixels;
  for (int y = 0; y < 8; ++y)
    for (int x = 0; x < 16; ++x)
      pixels.push_back({float(x) / 4, float(y) / 4, 0.25F, 1});
  auto source = make_cpu_analysis_source({16, 8}, std::move(pixels));
  HDRSHOT_CHECK(source.has_value());
  return {source.value(), 1, true};
}
struct MouseFilter final : QObject {
  int presses{};
  QPointF position;
  bool eventFilter(QObject *, QEvent *event) override {
    if (event->type() == QEvent::MouseButtonPress) {
      ++presses;
      position = static_cast<QMouseEvent *>(event)->position();
    }
    return false;
  }
};
void measure_empty_overlay(int count, QSize target_pixels = {}) {
  const auto input = fixture();
  auto made = make_windows_analysis_presenter();
  HDRSHOT_CHECK(made.has_value());
  auto presenter = std::move(made.value());
  QWidget owner;
  owner.setAttribute(Qt::WA_ShowWithoutActivating);
  owner.setWindowOpacity(0);
  owner.resize(480, 320);
  AnalyzerSourceView source(&owner);
  source.set_source_size({16, 8});
  owner.show();
  QCoreApplication::processEvents();
  const double dpr = source.devicePixelRatioF();
  // Only the explicit benchmark requires an exact physical pixel size.
  if (target_pixels.isEmpty()) {
    source.resize(240, 150);
    target_pixels = source.size() * dpr;
  } else {
    source.resize(int(std::lround(target_pixels.width() / dpr)),
                  int(std::lround(target_pixels.height() / dpr)));
  }
  const int width = target_pixels.width(), height = target_pixels.height();
  auto *surface = source.presentation_surface();
  QCoreApplication::processEvents();
  const auto hwnd = reinterpret_cast<HWND>(surface->winId());
  HDRSHOT_CHECK(hwnd && IsWindowVisible(hwnd));
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_NOREDIRECTIONBITMAP);
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  RECT client{};
  HDRSHOT_CHECK(GetClientRect(hwnd, &client));
  HDRSHOT_CHECK(client.right == width && client.bottom == height);

  analysis::SourceView latest;
  int frames = 0;
  bool accepted = false;
  SourcePresentationController controller(owner, source, [] {
    SourcePresentationOptions options;
    options.include_operation_overlay = true;
    options.empty_overlay = EmptyOverlayPolicy::omit;
    return options;
  }, [&](analysis::SourceView frame, std::uintptr_t target) {
    latest = std::move(frame);
    ++frames;
    auto result = presenter->present(input, latest, target);
    accepted = result && result.value();
    return accepted;
  });
  source.overlay_changed = [&] { controller.request_present(); };
  const auto await_frame = [&](int previous) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    WindowsAnalysisPresentationStatus status;
    do {
      QCoreApplication::processEvents();
      status = windows_analysis_presentation_status(*presenter);
      if (frames > previous && (status.failed || !accepted ||
                                status.completed_generation == status.requested))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < until);
    HDRSHOT_CHECK(frames > previous && accepted);
    HDRSHOT_CHECK(status.failed == 0 && status.completed_generation == status.requested);
    HDRSHOT_CHECK(latest.target_size == (PixelSize{width, height}));
    HDRSHOT_CHECK_NEAR(latest.offset_x, source.image_rect().x() * dpr, 1e-9);
    return status;
  };

  controller.request_present();
  const auto initial = await_frame(0);
  const auto raster_start = source.presentation_overlay_bytes();
  const auto copy_start = controller.operation_overlay_copy_bytes();
  int marked = 0;
  auto last = initial;
  for (int i = 1; i <= count; ++i) {
    const auto previous = frames;
    const auto x = latest.offset_x;
    source.set_transform({false, 12., {double(i), 0.}});
    last = await_frame(previous);
    HDRSHOT_CHECK(latest.offset_x != x);
    marked += bool(latest.operation_overlay);
  }
  const auto raster = source.presentation_overlay_bytes() - raster_start;
  const auto copied = controller.operation_overlay_copy_bytes() - copy_start;
  const auto uploaded = last.marks_upload_bytes - initial.marks_upload_bytes;
  std::cout << "overlay " << width << 'x' << height << " dpr=" << dpr
            << " pans=" << count << " completed=" << last.completed - initial.completed
            << " marked=" << marked << " raster=" << raster
            << " copied=" << copied << " uploaded=" << uploaded << '\n';
  HDRSHOT_CHECK(last.completed - initial.completed >= std::uint64_t(count));
  HDRSHOT_CHECK(!raster && !copied && !uploaded && !marked);
  HDRSHOT_CHECK(!raster_start && !copy_start && !initial.marks_upload_bytes);

  // Positive control for all three counters, cache hit, then last mark removed.
  const auto bytes = std::uint64_t(width) * height * 4;
  const auto previous = frames;
  source.set_pins({{1, {8., 4.}, 1}});
  const auto marked_status = await_frame(previous);
  HDRSHOT_CHECK(bool(latest.operation_overlay));
  std::weak_ptr<const analysis::UiImage> old_marks = latest.operation_overlay;
  HDRSHOT_CHECK(source.presentation_overlay_bytes() == bytes);
  HDRSHOT_CHECK(controller.operation_overlay_copy_bytes() == bytes);
  HDRSHOT_CHECK(marked_status.marks_upload_bytes == bytes);
  controller.request_present();
  HDRSHOT_CHECK(await_frame(frames).marks_upload_bytes == bytes);
  HDRSHOT_CHECK(latest.operation_overlay == old_marks.lock());
  source.set_pins({});
  HDRSHOT_CHECK(await_frame(frames).marks_upload_bytes == bytes);
  HDRSHOT_CHECK(!latest.operation_overlay && old_marks.expired());
  HDRSHOT_CHECK(source.presentation_overlay_bytes() == bytes);
  HDRSHOT_CHECK(controller.operation_overlay_copy_bytes() == bytes);
  source.overlay_changed = {};
  controller.stop();
}

void native_source_child_composes_and_receives_input() {
  const auto input = fixture();
  auto window = std::make_unique<AnalyzerWindow>(input, std::string{});
  window->resize(800, 600);
  window->setWindowOpacity(0);
  window->show();
  QCoreApplication::processEvents();
  auto *surface = window->source_widget()->presentation_surface();
  const auto hwnd = reinterpret_cast<HWND>(surface->winId());
  HDRSHOT_CHECK(hwnd && IsWindow(hwnd) && IsWindowVisible(hwnd));
  SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                    GetWindowLongPtrW(hwnd, GWL_EXSTYLE) |
                        WS_EX_NOREDIRECTIONBITMAP);
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
  MouseFilter filter;
  surface->installEventFilter(&filter);
  const auto dpr = surface->devicePixelRatioF();
  const auto local =
      MAKELPARAM(static_cast<int>(5 * dpr), static_cast<int>(7 * dpr));
  SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, local);
  SendMessageW(hwnd, WM_LBUTTONUP, 0, local);
  QCoreApplication::processEvents();
  HDRSHOT_CHECK(filter.presses > 0);
  HDRSHOT_CHECK_NEAR(filter.position.x(), 5, 1);
  HDRSHOT_CHECK_NEAR(filter.position.y(), 7, 1);

  test::check_native_picker_drag(*window, [&](test::DragStep step, QPointF pos) {
    const UINT message = step == test::DragStep::press ? WM_LBUTTONDOWN
                       : step == test::DragStep::move  ? WM_MOUSEMOVE : WM_LBUTTONUP;
    const auto point = MAKELPARAM(qRound(pos.x() * dpr), qRound(pos.y() * dpr));
    SendMessageW(hwnd, message, step == test::DragStep::release ? 0 : MK_LBUTTON, point);
  });

  auto made = make_windows_analysis_presenter();
  HDRSHOT_CHECK(made.has_value());
  auto presenter = std::move(made.value());
  struct Mailbox {
    std::mutex mutex;
    std::optional<Error> error;
  };
  auto mailbox = std::make_shared<Mailbox>();
  set_windows_analysis_presenter_error_callback(*presenter, [mailbox](Error e) {
    const std::scoped_lock lock(mailbox->mutex);
    mailbox->error = std::move(e);
  });
  analysis::SourceView view;
  view.target_size = {static_cast<int>(surface->width() * dpr),
                      static_cast<int>(surface->height() * dpr)};
  view.scale = 2;
  HDRSHOT_CHECK(view.target_size.width > 0 && view.target_size.height > 0);
  auto overlay = std::make_shared<analysis::UiImage>();
  overlay->size = view.target_size;
  overlay->rgba.resize(std::size_t(view.target_size.width) *
                       view.target_size.height * 4);
  overlay->rgba[0] = 255;
  overlay->rgba[3] = 128;
  view.operation_overlay = overlay;
  for (int i = 0; i < 3; ++i) {
    view.offset_x = i;
    HDRSHOT_CHECK(
        presenter->present(input, view, reinterpret_cast<std::uintptr_t>(hwnd))
            .has_value());
  }
  const auto await_latest = [&] {
    const auto until =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    WindowsAnalysisPresentationStatus status;
    do {
      QCoreApplication::processEvents();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      status = windows_analysis_presentation_status(*presenter);
    } while (status.completed_generation < status.requested &&
             status.failed == 0 && std::chrono::steady_clock::now() < until);
    return status;
  };
  auto status = await_latest();
  if (status.failed) {
    const std::scoped_lock lock(mailbox->mutex);
    if (mailbox->error)
      std::cerr << "presenter error=" << to_string(mailbox->error->code)
                << '\n';
  }
  HDRSHOT_CHECK(status.completed_generation == status.requested &&
                status.completed > 0);
  window->resize(900, 650);
  QCoreApplication::processEvents();
  view.target_size = {
      static_cast<int>(surface->width() * surface->devicePixelRatioF()),
      static_cast<int>(surface->height() * surface->devicePixelRatioF())};
  view.operation_overlay.reset();
  HDRSHOT_CHECK(
      presenter->present(input, view, reinterpret_cast<std::uintptr_t>(hwnd))
          .has_value());
  status = await_latest();
  HDRSHOT_CHECK(status.completed_generation == status.requested &&
                status.failed == 0);
  // A failed asynchronous draw and a subsequent successful commit on the
  // same display must not need a monitor notification to retire the error.
  struct Feedback {
    std::atomic<std::uint64_t> failed{}, recovered{};
  };
  const auto feedback = std::make_shared<Feedback>();
  set_windows_frame_callback(*presenter, [feedback](std::uint64_t frame, std::optional<Error> error) {
    (error ? feedback->failed : feedback->recovered).store(frame);
  });
  auto await_notification = [](const auto &ticket) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ticket.load() && std::chrono::steady_clock::now() < until) {
      QCoreApplication::processEvents();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return ticket.load();
  };
  HDRSHOT_CHECK(presenter->present(input, view, 1).has_value());
  const auto failed = await_notification(feedback->failed);
  HDRSHOT_CHECK(failed && acknowledge_windows_frame(*presenter, failed, false));
  auto retry = [&] {
    feedback->recovered = 0;
    HDRSHOT_CHECK(presenter->present(input, view, reinterpret_cast<std::uintptr_t>(hwnd)).has_value());
    const auto ticket = await_notification(feedback->recovered);
    const auto latest = windows_analysis_presentation_status(*presenter);
    HDRSHOT_CHECK(ticket && latest.completed_generation == latest.requested);
    HDRSHOT_CHECK(latest.display_generation == status.display_generation);
    return ticket;
  };
  const auto stale = retry();
  // Reject another submission before the GUI has accepted the old result.
  HDRSHOT_CHECK(!presenter->present(input, view, 0));
  HDRSHOT_CHECK(!acknowledge_windows_frame(*presenter, stale, true));
  const auto current = retry();
  HDRSHOT_CHECK(acknowledge_windows_frame(*presenter, current, true));
  HDRSHOT_CHECK(!acknowledge_windows_frame(*presenter, current, true));
  set_windows_frame_callback(*presenter, {});
  // Close with work in flight. The presenter owns its retained input and must
  // never dereference this HWND after the window has gone.
  view.offset_x = 99;
  HDRSHOT_CHECK(
      presenter->present(input, view, reinterpret_cast<std::uintptr_t>(hwnd))
          .has_value());
  set_windows_analysis_presenter_error_callback(*presenter, {});
  surface->removeEventFilter(&filter);
  window.reset();
  presenter.reset();
  made.value().reset();
}
} // namespace
int main(int argc, char **argv) {
  QApplication app(argc, argv);
  QtUiLanguageRuntime language;
  const auto initialized = language.initialize(app, UiLanguage::simplified_chinese, {});
  if (!initialized || initialized.value().active_language != UiLanguage::simplified_chinese)
    qFatal("Unable to initialize the Chinese test translations");
  if (argc == 3 && app.arguments().at(1) == "--startup-child") {
    const auto show = app.arguments().at(2).toUShort();
    return hdrshot::test::run({{"first and reopened analyzer HWND", [show] { check_analyzer_startup(show); }}});
  }
  const auto displays = windows_enumerate_displays();
  if (!displays || displays.value().empty()) {
    std::cout << "SKIP: no available desktop display\n";
    return 77;
  }
  if (app.arguments().contains("--verify-startup"))
    return hdrshot::test::run({
        {"hidden startup", [] { launch_analyzer_check(SW_HIDE); }},
        {"normal startup", [] { launch_analyzer_check(SW_SHOWNORMAL); }}});
  if (app.arguments().contains("--verify-original-exports"))
    return hdrshot::test::run({{"cross-display original and independent report export",
        hdrshot::test::analyzer_original_export<WindowsQtAnalyzerController>}});
  if (app.arguments().contains("--empty-overlay-4k"))
    return hdrshot::test::run({{"100 empty 4K pans", [] {
      measure_empty_overlay(100, {3840, 2160});
    }}});
  return hdrshot::test::run(
      {{"hidden analyzer HWND presentation and input",
        native_source_child_composes_and_receives_input},
       {"empty pans and cached marks on HWND", [] { measure_empty_overlay(3); }}});
}

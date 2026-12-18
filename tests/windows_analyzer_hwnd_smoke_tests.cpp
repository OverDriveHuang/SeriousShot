#include "platform/cpu/cpu_analysis_port.hpp"
#include "platform/windows/windows_analysis_backend.hpp"
#include "platform/windows/windows_capture.hpp"
#include "test_support.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/analyzer_window.hpp"
#include "ui/qt/source_presentation_controller.hpp"
#include <cmath>
#include <QApplication>
#include <QCoreApplication>
#include <QEvent>
#include <QMouseEvent>
#include <chrono>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <windows.h>

using namespace hdrshot;
namespace {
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
  const auto displays = windows_enumerate_displays();
  if (!displays || displays.value().empty()) {
    std::cout << "SKIP: no available desktop display\n";
    return 77;
  }
  if (app.arguments().contains("--empty-overlay-4k"))
    return hdrshot::test::run({{"100 empty 4K pans", [] {
      measure_empty_overlay(100, {3840, 2160});
    }}});
  return hdrshot::test::run(
      {{"hidden analyzer HWND presentation and input",
        native_source_child_composes_and_receives_input},
       {"empty pans and cached marks on HWND", [] { measure_empty_overlay(3); }}});
}

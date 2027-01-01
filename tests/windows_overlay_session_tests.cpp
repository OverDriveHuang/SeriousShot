#include "ui/qt/ui_language_runtime.hpp"
#include "application/capture_interaction_session.hpp"
#include "platform/windows/windows_d3d_presenter.hpp"
#include "platform/windows/windows_gpu_source.hpp"
#include "platform/windows/windows_d3d_export.hpp"
#include "platform/qt/qt_export_task_executor.hpp"
#include "platform/windows/windows_qt_ports.hpp"
#include "test_support.hpp"
#include "ui/qt/qt_overlay_host.hpp"

#include <QApplication>
#include <QBackingStore>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFrame>
#include <QImage>
#include <QInputMethodEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QScreen>
#include <QToolButton>
#include <QWindow>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>
#include <windows.h>

using namespace hdrshot;
namespace {

struct EventTrace final : QObject {
  std::vector<std::string> events;
  bool eventFilter(QObject *object, QEvent *event) override {
    const auto kind = event->type();
    if (kind != QEvent::WindowActivate && kind != QEvent::WindowDeactivate &&
        kind != QEvent::ApplicationDeactivate && kind != QEvent::UngrabMouse)
      return false;
    const char *name = kind == QEvent::WindowActivate     ? "WindowActivate"
                       : kind == QEvent::WindowDeactivate ? "WindowDeactivate"
                       : kind == QEvent::ApplicationDeactivate
                           ? "ApplicationDeactivate"
                           : "UngrabMouse";
    events.emplace_back(std::string(object->objectName().toStdString()) + ':' +
                        name);
    return false;
  }
  void print() const {
    for (const auto &event : events)
      std::cerr << "  Qt " << event << '\n';
  }
};

struct NativeMessageTrace {
  struct Entry {
    HWND hwnd{};
    UINT message{};
    WPARAM wparam{};
    LPARAM lparam{};
  };
  static thread_local NativeMessageTrace *current;
  HHOOK hook{};
  std::vector<Entry> events;
  std::size_t printed{};

  NativeMessageTrace() {
    current = this;
    hook = SetWindowsHookExW(WH_CALLWNDPROC, procedure, nullptr,
                             GetCurrentThreadId());
    HDRSHOT_CHECK(hook != nullptr);
  }
  ~NativeMessageTrace() {
    UnhookWindowsHookEx(hook);
    current = nullptr;
  }
  static LRESULT CALLBACK procedure(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0 && current) {
      const auto *message = reinterpret_cast<const CWPSTRUCT *>(lparam);
      switch (message->message) {
      case WM_ACTIVATE:
      case WM_SETFOCUS:
      case WM_KILLFOCUS:
      case WM_CAPTURECHANGED:
      case WM_ACTIVATEAPP:
        if (current->events.size() < 512)
          current->events.push_back({message->hwnd, message->message,
                                     message->wParam, message->lParam});
        break;
      default:
        break;
      }
    }
    return CallNextHookEx(current ? current->hook : nullptr, code, wparam,
                          lparam);
  }
  void print_new() {
    while (printed < events.size()) {
      const auto &event = events[printed++];
      const char *name = event.message == WM_ACTIVATE    ? "WM_ACTIVATE"
                         : event.message == WM_SETFOCUS  ? "WM_SETFOCUS"
                         : event.message == WM_KILLFOCUS ? "WM_KILLFOCUS"
                         : event.message == WM_CAPTURECHANGED
                             ? "WM_CAPTURECHANGED"
                             : "WM_ACTIVATEAPP";
      wchar_t class_name[128]{};
      GetClassNameW(event.hwnd, class_name, 128);
      std::wcerr << L"  Win32 " << name << L" hwnd=" << event.hwnd << L" class="
                 << class_name << L" wparam=0x" << std::hex << event.wparam
                 << L" lparam=0x" << event.lparam << std::dec << L'\n';
    }
  }
};
thread_local NativeMessageTrace *NativeMessageTrace::current = nullptr;

struct Presenter final : PreviewPresenterPort {
  explicit Presenter(std::shared_ptr<WindowsD3DPreviewPresenter> actual)
      : actual(std::move(actual)) {}
  std::shared_ptr<WindowsD3DPreviewPresenter> actual;
  std::shared_ptr<std::atomic<int>> completed =
      std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<bool>> failed =
      std::make_shared<std::atomic<bool>>(false);
  std::optional<PresentPreviewRequest> last;
  void cancel(SessionId session, OperationId operation) override {
    actual->cancel(session, operation);
  }
  void present(const PresentPreviewRequest &request, Completion done) override {
    last = request;
    actual->present(request, [completed = completed, failed = failed,
                              done = std::move(done)](auto result) mutable {
      // The real presenter intentionally coalesces pending pointer previews.
      // Superseded requests are cancelled; readiness requires an actual frame.
      if (!result && result.error().code != ErrorCode::operation_cancelled) {
        std::cerr << "native fixture presentation failure "
                  << to_string(result.error().code) << '\n';
        failed->store(true);
      }
      if (result) completed->fetch_add(1);
      done(std::move(result));
    });
  }
};

void trace_hit(const char *step, POINT point, HWND underlay, HWND host) {
  const HWND hit = WindowFromPoint(point);
  wchar_t class_name[128]{};
  RECT bounds{};
  if (hit) {
    GetClassNameW(hit, class_name, 128);
    GetWindowRect(hit, &bounds);
  }
  std::wcerr << step << L" point=" << point.x << L',' << point.y << L" hit="
             << hit << L" class=" << class_name << L" rect=" << bounds.left
             << L',' << bounds.top << L',' << bounds.right << L','
             << bounds.bottom << L" visible=" << IsWindowVisible(hit)
             << L" underlay=" << underlay << L" host=" << host << L'\n';
}

struct CursorRestore {
  POINT saved{};
  HWND foreground{};
  bool left_down{};
  bool real_input{};
  bool restore_position{};
  explicit CursorRestore(bool real, bool moves_cursor = true)
      : foreground(GetForegroundWindow()), real_input(real),
        restore_position(moves_cursor && GetCursorPos(&saved)) {
  }
  ~CursorRestore() {
    if (left_down) {
      if (real_input) {
        INPUT release{};
        release.type = INPUT_MOUSE;
        release.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(1, &release, sizeof(release));
      } else {
        ReleaseCapture();
      }
    }
    if (restore_position) SetCursorPos(saved.x, saved.y);
    if (foreground && IsWindow(foreground))
      SetForegroundWindow(foreground);
  }
};

bool wait_until(const std::function<bool()> &condition, int timeout_ms = 1500) {
  QElapsedTimer clock;
  clock.start();
  while (clock.elapsed() < timeout_ms) {
    QApplication::processEvents(QEventLoop::AllEvents, 20);
    if (condition())
      return true;
    Sleep(5);
  }
  return condition();
}

void settle_visual_events() {
  QElapsedTimer clock;
  clock.start();
  while (clock.elapsed() < 300) {
    QApplication::processEvents(QEventLoop::AllEvents, 20);
    Sleep(5);
  }
}

std::vector<bool> text_ink(const QImage& image) {
  HDRSHOT_CHECK(!image.isNull());
  // Each ROI contains one right-aligned scalar, on an opaque uniform panel.
  // Compare glyph coverage, allowing SDR/HDR composition to change color.
  const int background = qGray(image.pixel(0, 0));
  std::vector<bool> mask;
  mask.reserve(std::size_t(image.width()) * image.height());
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x)
      mask.push_back(std::abs(qGray(image.pixel(x, y)) - background) > 55);
  return mask;
}

// Capture the composed desktop only. Do not ask any QWidget to paint or flush
// its backing store: that would conceal the historical native-child defect.
QImage desktop_pixels(const RECT& monitor) {
  const int width = monitor.right - monitor.left;
  const int height = monitor.bottom - monitor.top;
  HDC screen = GetDC(nullptr);
  HDRSHOT_CHECK(screen);
  HDC memory = CreateCompatibleDC(screen);
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void* bits{};
  HBITMAP bitmap = memory ? CreateDIBSection(screen, &info, DIB_RGB_COLORS,
                                            &bits, nullptr, 0) : nullptr;
  HGDIOBJ previous = bitmap ? SelectObject(memory, bitmap) : nullptr;
  const bool captured = previous && previous != HGDI_ERROR &&
      BitBlt(memory, 0, 0, width, height, screen, monitor.left, monitor.top,
             SRCCOPY | CAPTUREBLT) && GdiFlush();
  QImage pixels;
  if (captured)
    pixels = QImage(static_cast<const uchar*>(bits), width, height, width * 4,
                    QImage::Format_RGB32).copy();
  if (previous && previous != HGDI_ERROR) SelectObject(memory, previous);
  if (bitmap) DeleteObject(bitmap);
  if (memory) DeleteDC(memory);
  ReleaseDC(nullptr, screen);
  HDRSHOT_CHECK(captured && !pixels.isNull());
  return pixels;
}

void actual_screen_magnifier_readings(bool native_control = false,
                                     bool gamut = false, bool gpu_card = false) {
  CursorRestore restore_cursor(false);
  auto* screen = QGuiApplication::primaryScreen();
  HDRSHOT_CHECK(screen);
  const auto available = screen->availableGeometry();
  const double scale = screen->devicePixelRatio();
  MONITORINFO monitor{sizeof(monitor)};
  HDRSHOT_CHECK(GetMonitorInfoW(
      MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor));
  constexpr int width = 420, height = 600;
  const int x = available.left() + 20, y = available.top() + 20;
  WindowsDisplayInfo display;
  display.snapshot.id = {17};
  display.snapshot.desktop_frame_points = {double(x), double(y), width, height};
  display.snapshot.point_pixel_scale = scale;
  display.snapshot.capture_size_px = {qRound(width * scale), qRound(height * scale)};
  display.physical_x = monitor.rcMonitor.left +
      qRound((x - screen->geometry().left()) * scale);
  display.physical_y = monitor.rcMonitor.top +
      qRound((y - screen->geometry().top()) * scale);
  WindowsQtInputPlatformAdapter input;
  auto native = std::make_unique<WindowsQtOverlayWindow>(display);
  auto* window = native.get();
  QtOverlayHost host(std::move(native), {17}, SelectionSnapshot{1, {}}, input);
  host.setGeometry(x, y, width, height);
  host.prepare_hidden_native_surface();
  host.windowHandle()->setScreen(screen);
  OverlayEditorWidget editor(display.snapshot.capture_size_px, scale, nullptr,
                             "", input, SelectionSnapshot{1, {}}, &host);
  auto* toolbar = editor.findChild<QFrame*>("editorToolbar");
  auto* property = editor.findChild<QFrame*>("propertyBar");
  HDRSHOT_CHECK(toolbar && property);
  if (native_control) {
    // Diagnostic A/B control: reproduce the former child-HWND topology without
    // changing production code. A failure must come from desktop glyphs.
    editor.setAttribute(Qt::WA_NativeWindow);
    toolbar->setAttribute(Qt::WA_NativeWindow);
    property->setAttribute(Qt::WA_NativeWindow);
  }
  editor.setGeometry(host.rect());
  CaptureMagnifierPanel panel(&editor);
  MagnifierReadings fields;
  // A shorter image area keeps all four new groups visible together, including
  // wrapped Windows headings; production geometry is not changed by this test.
  const int image_height = gamut ? (gpu_card ? 40 : 32) : 216;
  if (gamut) {
    fields.selected.fill(false);
    for (int id : {9, 10, 11, 12}) fields.selected[id] = true;
  }
  panel.setGeometry(30, 30, 216,
                    panel.header_height() + image_height + panel.text_height(fields, 216));
  editor.set_magnifier_exclusion(panel.geometry());
  editor.show();
  window->configure(host, true);
  // Test only: actual desktop capture must include our owned transparent host.
  HDRSHOT_CHECK(SetWindowDisplayAffinity(reinterpret_cast<HWND>(host.winId()), WDA_NONE));
  HDRSHOT_CHECK(SetWindowDisplayAffinity(static_cast<HWND>(host.native_surface()), WDA_NONE));

  std::shared_ptr<WindowsD3DPreviewPresenter> card_presenter;
  FrozenDesktopRef card_source;
  QImage last_ui;
  std::uint64_t card_revision=0;
  if(gpu_card) {
    display.source_white={false,80};display.advanced_color_mode=1;
    auto created=WindowsD3DPreviewPresenter::create(host.native_surface(),display,{},host.native_magnifier_surface());
    HDRSHOT_CHECK(created.has_value());card_presenter=std::move(created.value());card_presenter->invalidate_card(1);
    auto frozen=std::make_shared<FrozenDesktop>();frozen->frame_id={91};frozen->display_generation=1;
    CanonicalFrameSegment segment;segment.display_id=display.snapshot.id;
    segment.size_px=display.snapshot.capture_size_px;segment.encoding=WindowsColor::linear_p3_encoding();
    segment.rgba_half.assign(std::size_t(segment.size_px.width)*segment.size_px.height*4,0x3800);
    for(std::size_t i=3;i<segment.rgba_half.size();i+=4)segment.rgba_half[i]=0x3c00;
    frozen->canonical_segments.push_back(std::move(segment));card_source=std::move(frozen);
    HDRSHOT_CHECK(SetWindowDisplayAffinity(static_cast<HWND>(host.native_magnifier_surface()),WDA_NONE));
  }
  const auto display_sample=[&](PixelPoint point,const MagnifierReadout& reading,const MagnifierReadings& selected,int image,int zoom) {
    panel.show_sample(point,reading,selected,image,zoom,!gpu_card);
    if(!gpu_card)return;
    window->move_magnifier(host,panel.geometry());
    last_ui=QImage(qRound(panel.width()*scale),qRound(panel.height()*scale),QImage::Format_RGBA8888);
    last_ui.setDevicePixelRatio(scale);last_ui.fill(Qt::transparent);
    panel.render(&last_ui); // Production UI-texture stimulus; never in observer.
    last_ui=last_ui.convertToFormat(QImage::Format_RGBA8888);
    MagnifierCardFrame frame{{1},card_source,display.snapshot.id,1,1,++card_revision,
        {last_ui.width(),last_ui.height()},
        {true,point,{0,qRound(panel.header_height()*scale),
         magnifier_odd_pixels(last_ui.width(),zoom)*zoom,
         magnifier_odd_pixels(qRound(image*scale),zoom)*zoom},zoom,card_revision},{}};
    frame.ui_rgba.resize(std::size_t(last_ui.width())*last_ui.height()*4);
    for(int row=0;row<last_ui.height();++row)std::copy_n(last_ui.constScanLine(row),std::size_t(last_ui.width())*4,
        frame.ui_rgba.data()+std::size_t(row)*last_ui.width()*4);
    auto complete=std::make_shared<std::atomic<bool>>(false),failed=std::make_shared<std::atomic<bool>>(false);
    card_presenter->present_card(std::move(frame),[complete,failed](auto result){*failed=!result;*complete=true;});
    HDRSHOT_CHECK(wait_until([&]{return complete->load();}));HDRSHOT_CHECK(!*failed);
    window->show_magnifier();
  };
  const QString output = qEnvironmentVariable("HDRSHOT_MAGNIFIER_SCREEN_OUTPUT");
  if (!output.isEmpty()) HDRSHOT_CHECK(QDir().mkpath(output));
  std::cerr << "screen fixture gamut=" << gamut << " nativeControl=" << native_control
            << " dpr=" << scale << " available=" << available.width() << 'x' << available.height()
            << " physical=" << monitor.rcMonitor.right - monitor.rcMonitor.left << 'x'
            << monitor.rcMonitor.bottom - monitor.rcMonitor.top << " panel="
            << panel.width() << 'x' << panel.height() << " output=" << output.toStdString() << '\n';
  auto verify = [&](const QString& stage, const std::vector<QString>& expected) {
    settle_visual_events();
    auto labels = panel.findChildren<QLabel*>("magnifierScalarValue");
    HDRSHOT_CHECK(labels.size() == qsizetype(expected.size()));
    for (qsizetype i = 0; i < labels.size(); ++i)
      HDRSHOT_CHECK(labels[i]->text() == expected[std::size_t(i)]);
    {
      const bool english = qApp->arguments().contains("--english-language-regression");
      QStringList selected_headings;
      if (fields.selected[0]) selected_headings << (english ? "Linear P3 · EDR" : "线性 P3 · EDR");
      if (fields.selected[9]) selected_headings << (english ? "Y′R′G′B′ / sRGB-sRGB (SDR)" : "Y′R′G′B′ / sRGB-sRGB（SDR）");
      if (fields.selected[10]) selected_headings << "Y′R′G′B′ / BT.2020-PQ";
      if (fields.selected[3]) selected_headings << (english ? "Linear YRGB / nit · P3" : "线性 YRGB / nit · P3");
      if (fields.selected[11]) selected_headings << (english ? "Linear YRGB / nit · sRGB" : "线性 YRGB / nit · sRGB");
      if (fields.selected[12]) selected_headings << (english ? "Linear YRGB / nit · BT.2020" : "线性 YRGB / nit · BT.2020");
      const auto headings = panel.findChildren<QLabel*>("magnifierGroupHeading");
      const auto channels = panel.findChildren<QLabel*>("magnifierChannel");
      HDRSHOT_CHECK(headings.size() == selected_headings.size() && channels.size() == labels.size());
      int previous_bottom = -1;
      for (qsizetype i = 0; i < headings.size(); ++i) {
        HDRSHOT_CHECK(headings[i]->text() == selected_headings[i]);
        HDRSHOT_CHECK(headings[i]->y() > previous_bottom);
        HDRSHOT_CHECK(headings[i]->height() >= headings[i]->heightForWidth(headings[i]->width()));
        previous_bottom = headings[i]->geometry().bottom();
        labels.push_back(headings[i]);
        if (gamut || i == 1) {
          const auto position = gamut ? 4*i : 3;
          HDRSHOT_CHECK(position < channels.size());
          const auto *y = channels[position];
          HDRSHOT_CHECK(y->text() == "Y" || y->text() == "Y′");
          HDRSHOT_CHECK(y->geometry().right() < labels[position]->x());
          HDRSHOT_CHECK(y->y() == headings[i]->y() && headings[i]->geometry().right() < y->x());
        }
      }
    }
    const QImage* image=nullptr;
    if(gpu_card) image=&last_ui;
    else {
      auto* store=panel.backingStore();HDRSHOT_CHECK(store);
      image=dynamic_cast<const QImage*>(store->paintDevice());
    }
    HDRSHOT_CHECK(image && !image->isNull());
    // Both references are read-only. The GPU case uses the texture submitted
    // by the stimulus, never an observation-time widget render/repaint.
    std::vector<QImage> backing;
    for(qsizetype i=0;i<labels.size();++i) {
      const QPoint offset=labels[i]->mapTo(gpu_card?static_cast<QWidget*>(&panel):static_cast<QWidget*>(&host),QPoint{});
      const QRect roi(qRound(offset.x()*scale),qRound(offset.y()*scale),qRound(labels[i]->width()*scale),qRound(labels[i]->height()*scale));
      HDRSHOT_CHECK(image->rect().contains(roi));backing.push_back(image->copy(roi));
    }
    const QImage desktop = (gamut || gpu_card) ? desktop_pixels(monitor.rcMonitor)
                                : screen->grabWindow(0).toImage();
    HDRSHOT_CHECK(!desktop.isNull());
    HDRSHOT_CHECK(desktop.width() == monitor.rcMonitor.right - monitor.rcMonitor.left);
    HDRSHOT_CHECK(desktop.height() == monitor.rcMonitor.bottom - monitor.rcMonitor.top);
    POINT host_origin{};
    HDRSHOT_CHECK(ClientToScreen(gpu_card?static_cast<HWND>(host.native_magnifier_surface()):reinterpret_cast<HWND>(host.winId()), &host_origin));
    if (gamut) {
      const QPoint origin = gpu_card?QPoint{}:panel.mapTo(&host, QPoint{});
      const QRect panel_roi(host_origin.x - monitor.rcMonitor.left + qRound(origin.x() * scale),
                            host_origin.y - monitor.rcMonitor.top + qRound(origin.y() * scale),
                            qRound(panel.width() * scale), qRound(panel.height() * scale));
      HDRSHOT_CHECK(desktop.rect().contains(panel_roi));
      HDRSHOT_CHECK(panel.geometry().bottom() < host.height());
      if (!output.isEmpty())
        HDRSHOT_CHECK(desktop.copy(panel_roi).save(QDir(output).filePath(stage + "-panel-screen.png")));
    }
    for (qsizetype i = 0; i < labels.size(); ++i) {
      const QPoint offset = labels[i]->mapTo(gpu_card?static_cast<QWidget*>(&panel):static_cast<QWidget*>(&host), QPoint{});
      const QRect roi(host_origin.x - monitor.rcMonitor.left + qRound(offset.x() * scale),
                      host_origin.y - monitor.rcMonitor.top + qRound(offset.y() * scale),
                      backing[std::size_t(i)].width(), backing[std::size_t(i)].height());
      HDRSHOT_CHECK(desktop.rect().contains(roi));
      const QImage actual = desktop.copy(roi);
      if (!output.isEmpty()) {
        const QString prefix = QDir(output).filePath(QString("%1-row%2").arg(stage).arg(i));
        HDRSHOT_CHECK(backing[std::size_t(i)].save(prefix + "-backing.png"));
        HDRSHOT_CHECK(actual.save(prefix + "-screen.png"));
      }
      const auto expected_ink = text_ink(backing[std::size_t(i)]);
      const auto actual_ink = text_ink(actual);
      HDRSHOT_CHECK(expected_ink.size() == actual_ink.size());
      int expected_count = 0, actual_count = 0, different = 0;
      for (std::size_t pixel = 0; pixel < expected_ink.size(); ++pixel) {
        expected_count += expected_ink[pixel];
        actual_count += actual_ink[pixel];
        different += expected_ink[pixel] != actual_ink[pixel];
      }
      std::cerr << "actual screen " << stage.toStdString() << " row=" << i
                << " value=" << labels[i]->text().toStdString()
                << " backingInk=" << expected_count << " screenInk=" << actual_count
                << " different=" << different << '\n';
      HDRSHOT_CHECK(expected_count >= 8);
      HDRSHOT_CHECK(different <= std::max(3, expected_count * 12 / 100));
    }
  };
  if (gamut) {
    // Lock the full menu/float order to the confirmed contract independently
    // of the production order array, then inspect every new group on screen.
    constexpr std::array<std::size_t, 13> order{0,1,9,2,10,3,11,12,4,5,6,7,8};
    HDRSHOT_CHECK(magnifier_reading_order == order);
    const auto exercise = [&](const QString& selection) {
      panel.setFixedHeight(panel.header_height() + image_height + panel.text_height(fields, 216));
      editor.set_magnifier_exclusion(panel.geometry());
      const std::array<MagnifierReadout, 4> samples{
          MagnifierReadout{}, magnifier_readout({.5,.5,.5},203,false),
          magnifier_readout({.75,.75,.75},203,false),
          magnifier_readout({2,.5,.25},203,false)};
      const std::array<QString, 4> stages{"placeholder", "half", "three-quarters", "hdr"};
      for (std::size_t stage = 0; stage < samples.size(); ++stage) {
        std::vector<QString> expected;
        for (const auto& row : magnifier_scalar_rows(samples[stage], fields))
          if (!row.heading) expected.push_back(row.value);
        display_sample({100,100},samples[stage],fields,image_height,8);
        verify(selection + '-' + stages[stage], expected);
      }
    };
    exercise("all-new");
    for (int id : {9,10,11,12}) {
      fields.selected.fill(false);
      fields.selected[id] = true;
      exercise("id" + QString::number(id));
    }
    if (!native_control) {
      HDRSHOT_CHECK(!editor.testAttribute(Qt::WA_NativeWindow));
      HDRSHOT_CHECK(!toolbar->testAttribute(Qt::WA_NativeWindow));
      HDRSHOT_CHECK(!property->testAttribute(Qt::WA_NativeWindow));
    }
    return;
  }
  const auto verify_default = [&](const char* stage, const QString& source,
                                  const QString& nit) {
    verify(stage, {source, source, source, nit, nit, nit, nit});
  };
  // The GPU/sampler path is covered separately by the two-host tests. This
  // case isolates delivery to the real Windows desktop, without mouse input.
  display_sample({100, 100}, {}, fields, image_height, 8);
  verify_default("placeholder", "--", "--");
  display_sample({100, 100}, magnifier_readout({.5, .5, .5}, 203, false),
                    fields, image_height, 8);
  verify_default("half", "0.5000", "101.5000");
  display_sample({100, 100}, magnifier_readout({.75, .75, .75}, 203, false),
                    fields, image_height, 8);
  verify_default("three-quarters", "0.7500", "152.2500");
  if (!native_control) {
    HDRSHOT_CHECK(!editor.testAttribute(Qt::WA_NativeWindow));
    HDRSHOT_CHECK(!toolbar->testAttribute(Qt::WA_NativeWindow));
    HDRSHOT_CHECK(!property->testAttribute(Qt::WA_NativeWindow));
  }
}

void check_magnifier_values(QtOverlayHost& host, const char* step,
                            const QString& source_value, const QString& nit_value) {
  // Independent exact gray fixtures: 0.25/0.5/0.75 EDR * default 203 nit.
  // Assert the actual scalar widgets, not only delivery or native visibility.
  const std::array<QString,7> expected{source_value,source_value,source_value,
      nit_value,nit_value,nit_value,nit_value};
  const auto correct=[&] {
    if(!host.magnifier_preview().visible)return false;
    const auto actual=host.findChildren<QLabel*>("magnifierScalarValue");
    if(actual.size()!=qsizetype(expected.size()))return false;
    for(qsizetype i=0;i<actual.size();++i)
      if(actual[i]->text()!=expected[std::size_t(i)])return false;
    return true;
  };
  const bool complete=wait_until(correct);
  const auto counts=host.magnifier_counters();
  std::cerr<<step<<" point="<<host.magnifier_preview().center.x<<','
      <<host.magnifier_preview().center.y<<" revision="<<host.magnifier_preview().revision
      <<" requested="<<counts.requested<<" readbacks="<<counts.readbacks
      <<" delivered="<<counts.delivered<<" inFlight="<<counts.in_flight
      <<" pending="<<counts.pending<<" actual=";
  for(const auto* value:host.findChildren<QLabel*>("magnifierScalarValue"))
    std::cerr<<value->text().toStdString()<<' ';
  std::cerr<<'\n';
  HDRSHOT_CHECK(complete);
}

POINT physical_point(const QWidget &widget, QPoint local) {
  const QPoint global = widget.mapToGlobal(local);
  const double scale = widget.devicePixelRatioF();
  return {qRound(global.x() * scale), qRound(global.y() * scale)};
}

bool send_mouse(POINT point, DWORD flags) {
  const auto virtual_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const auto virtual_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const auto virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const auto virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  INPUT input{};
  input.type = INPUT_MOUSE;
  input.mi.dx =
      static_cast<LONG>((static_cast<long long>(point.x - virtual_x) * 65535) /
                        std::max(1, virtual_width - 1));
  input.mi.dy =
      static_cast<LONG>((static_cast<long long>(point.y - virtual_y) * 65535) /
                        std::max(1, virtual_height - 1));
  input.mi.dwFlags =
      MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE | flags;
  return SendInput(1, &input, sizeof(input)) == 1;
}

bool send_key(WORD key, bool release) {
  INPUT input{};
  input.type = INPUT_KEYBOARD;
  input.ki.wVk = key;
  input.ki.dwFlags = release ? KEYEVENTF_KEYUP : 0;
  return SendInput(1, &input, sizeof(input)) == 1;
}

void trace_state(const char *step, const EventTrace &trace,
                 NativeMessageTrace &native_trace,
                 const OverlayInputRecovery &recovery) {
  const auto *active = QApplication::activeWindow();
  const auto *focus_widget = QApplication::focusWidget();
  std::cerr << step << " capture=" << GetCapture()
            << " foreground=" << GetForegroundWindow()
            << " focus=" << GetFocus()
            << " recoveryPending=" << recovery.pending()
            << " recoverySwallowing=" << recovery.swallowing() << " qtActive="
            << (active ? active->objectName().toStdString() : "<none>")
            << " qtFocus="
            << (focus_widget ? focus_widget->objectName().toStdString()
                             : "<none>")
            << '\n';
  trace.print();
  native_trace.print_new();
}

// Exercise the actual Windows composition/executor/presenter wiring while the
// pointer keeps moving, not just after release or an explicit worker drain.
void continuous_annotation_preview() {
  auto* screen = QGuiApplication::primaryScreen();
  HDRSHOT_CHECK(screen);
  const auto area = screen->availableGeometry();
  const int width = std::min(1200, area.width() - 40);
  const int height = std::min(800, area.height() - 40);
  const double scale = screen->devicePixelRatio();
  const PixelSize size{qRound(width * scale), qRound(height * scale)};
  WindowsDisplayInfo display;
  display.snapshot.id = {17};
  display.snapshot.desktop_frame_points = {double(area.x() + 20), double(area.y() + 20), double(width), double(height)};
  display.snapshot.point_pixel_scale = scale;
  display.snapshot.capture_size_px = size;
  display.advanced_color_mode = 1;
  display.source_white = {false, 80};
  MONITORINFO monitor{sizeof(monitor)};
  HDRSHOT_CHECK(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor));
  display.physical_x = monitor.rcMonitor.left + qRound((area.x() + 20 - screen->geometry().x()) * scale);
  display.physical_y = monitor.rcMonitor.top + qRound((area.y() + 20 - screen->geometry().y()) * scale);
  std::vector<std::uint16_t> pixels(std::size_t(size.width) * size.height * 4, 0x3800);
  for (std::size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 0x3c00;
  auto normalized = windows_normalize_scrgb_source(size, std::move(pixels), 1, 1);
  HDRSHOT_CHECK(normalized.has_value());
  auto frozen = std::make_shared<FrozenDesktop>();
  frozen->frame_id = {31}; frozen->display_generation = 9;
  CanonicalFrameSegment segment;
  segment.display_id = {17}; segment.size_px = size;
  segment.encoding = WindowsColor::linear_p3_encoding();
  segment.linear_source = normalized.value();
  frozen->canonical_segments.push_back(std::move(segment));
  WindowsQtInputPlatformAdapter input;
  QtExportTaskExecutor tasks(*qApp);
  auto host = std::make_unique<QtOverlayHost>(std::make_unique<WindowsQtOverlayWindow>(display),
      DisplayId{17}, SelectionSnapshot{1, {0, 0, size.width, size.height}}, input);
  host->setGeometry(area.x() + 20, area.y() + 20, width, height);
  HDRSHOT_CHECK(host->prepare_hidden_native_surface().has_value());
  host->windowHandle()->setScreen(screen);
  host->set_background_clean_composition(tasks, windows_clean_composition());
  host->set_annotation_preview_optimization(true);
  auto native = WindowsD3DPreviewPresenter::create(host->native_surface(), display);
  HDRSHOT_CHECK(native.has_value());
  auto presenter = std::make_shared<Presenter>(native.value());
  std::optional<ExportSnapshot> exported;
  host->set_export_requested([&](UiCommand, ExportSnapshot snapshot, auto done, QWidget *) {
    exported = std::move(snapshot);
    ExportReceipt receipt; receipt.destination = UserCancelled{};
    done(Result<ExportReceipt, Error>::success(receipt));
    return false; // Inspect exact snapshot without modifying the clipboard.
  }, SettingsSnapshot{});
  host->activate_capture({frozen, {{1}, {1}, {31}, 9, 1, 0}, {}}, presenter,
      std::make_shared<std::atomic<std::uint64_t>>(2));
  auto* editor = dynamic_cast<OverlayEditorWidget*>(host->findChild<QWidget*>("overlayEditor"));
  HDRSHOT_CHECK(editor && wait_until([&] { return presenter->completed->load() > 0; }));
  const auto mouse = [&](QEvent::Type type, QPointF point, Qt::MouseButton button, Qt::MouseButtons buttons) {
    QMouseEvent event(type, point, editor->mapToGlobal(point), button, buttons, Qt::NoModifier);
    QApplication::sendEvent(editor, &event);
  };
  const QPointF start(90, 140), initial(width - 220, height - 220);
  for (bool existing : {false, true}) {
    host->findChild<QToolButton*>(existing ? "toolSelect" : "toolArrow")->click();
    mouse(QEvent::MouseButtonPress, existing ? initial : start, Qt::LeftButton, Qt::LeftButton);
    const int before = presenter->completed->load();
    QElapsedTimer motion; motion.start();
    int moves = 0;
    while (motion.elapsed() < 1200) {
      const double t = std::min(1.0, motion.elapsed() / 1200.0);
      const QPointF end = existing ? initial + QPointF(90 * t, -70 * t)
                                  : QPointF(250, 230) + (initial - QPointF(250, 230)) * t;
      mouse(QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
      QApplication::processEvents(QEventLoop::AllEvents, 2);
      Sleep(4); ++moves;
    }
    const int during = presenter->completed->load() - before;
    // Release is deliberately a different position from the last queued move.
    const QPointF final = existing ? initial + QPointF(100, -80) : initial;
    mouse(QEvent::MouseButtonRelease, final, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(editor->annotations().objects.size() == 1);
    const auto arrow = editor->annotations().objects.front().arrow_geometry;
    HDRSHOT_CHECK(arrow && arrow->end == (PixelPoint{qRound(final.x() * scale), qRound(final.y() * scale)}));
    const auto revision = editor->annotations().revision;
    HDRSHOT_CHECK(wait_until([&] {
      return presenter->last && presenter->last->model.annotation_document.revision == revision &&
             presenter->last->model.clean_content && !presenter->last->model.clean_content->owned.empty();
    }));
    std::cout << "annotation native existing=" << existing << " size=" << size.width << 'x' << size.height
              << " moves=" << moves << " completed_during_motion=" << during << '\n';
    std::cout << "{\"" << (existing?"adjust":"create") << "\":{\"moves\":" << moves
              << ",\"completed_during_motion\":" << during << ",\"motion_ms\":" << motion.elapsed()
              << "},\"target_width\":" << size.width << ",\"target_height\":" << size.height
              << ",\"active_dpr\":" << scale << "}\n";
    HDRSHOT_CHECK(moves > 10 && during >= 3 && !presenter->failed->load());
  }
  // Exercise the real native underlay -> Qt forwarding path. Physical one-pixel
  // changes must survive fractional DPR division, including release
  // coordinates.
  for (int diameter : {4, 48, 72}) {
    host->findChild<QToolButton *>("toolBrush")->click();
    auto *sizes = host->findChild<QComboBox *>();
    HDRSHOT_CHECK(sizes);
    sizes->setCurrentIndex(sizes->findData(diameter));
    const HWND underlay = static_cast<HWND>(host->native_surface());
    const auto send = [&](UINT message, int x, int y, WPARAM buttons) {
      SendMessageW(underlay, message, buttons, MAKELPARAM(x, y));
    };
    int x = qRound(200 * scale), y = qRound(200 * scale);
    send(WM_LBUTTONDOWN, x, y, MK_LBUTTON);
    send(WM_MOUSEMOVE, x + 1, y, MK_LBUTTON);
    send(WM_MOUSEMOVE, x + 2, y + 1, MK_LBUTTON);
    const int before = presenter->completed->load();
    QElapsedTimer motion;
    motion.start();
    int moves = 2;
    while (motion.elapsed() < 1200) {
      double t = motion.elapsed() / 1200.;
      send(WM_MOUSEMOVE, qRound((220 + 180 * std::sin(t * 12)) * scale),
           qRound((220 + 120 * std::sin(t * 24)) * scale), MK_LBUTTON);
      QApplication::processEvents(QEventLoop::AllEvents, 2);
      Sleep(4);
      ++moves;
    }
    send(WM_LBUTTONUP, x + 3, y + 2, 0);
    const auto snapshot = editor->annotations();
    const auto &object = snapshot.objects.back();
    HDRSHOT_CHECK(object.kind == AnnotationKind::brush);
    const auto &points = object.brush_geometry->path->points;
    HDRSHOT_CHECK(points.size() > 10);
    HDRSHOT_CHECK_NEAR(points[1].x - points[0].x, 1., 1e-8);
    HDRSHOT_CHECK_NEAR(points[2].x - points[1].x, 1., 1e-8);
    HDRSHOT_CHECK_NEAR(points.back().x, double(x + 3), 1e-8);
    auto revision = editor->annotations().revision;
    HDRSHOT_CHECK(wait_until([&] {
      return presenter->last &&
             presenter->last->model.annotation_document.revision == revision;
    }));
    std::cout << "brush native diameter_dip=" << diameter << " moves=" << moves
              << " completed=" << presenter->completed->load() - before
              << " active_dpr=" << scale << '\n';
    HDRSHOT_CHECK(presenter->completed->load() - before >= 3);
    host->findChild<QToolButton *>("toolSelect")->click();
  }
  // Exact copy must own the final release geometry and fully composed pixels.
  host->findChild<QToolButton*>("actionCopy")->click();
  HDRSHOT_CHECK(wait_until([&] { return exported.has_value(); }));
  HDRSHOT_CHECK(exported->annotations == editor->annotations());
  HDRSHOT_CHECK(exported->clean_document_revision == exported->annotations.revision);
  HDRSHOT_CHECK(exported->clean_content && !exported->clean_content->owned.empty());
  // Compare the actual Windows native-source composition with the shared CPU
  // reference on explicit FP32 source pixels, including partial AA edges.
  auto offscreen = WindowsD3DPreviewPresenter::create(nullptr, display);
  HDRSHOT_CHECK(offscreen.has_value());
  auto clean = *presenter->last;
  clean.model.clean_content = exported->clean_content;
  clean.model.annotation_document = exported->annotations;
  clean.model.overlay_style.selection_border_width_px = 0;
  auto cpu_pixels = normalized.value()->read_region({0, 0, size.width, size.height});
  HDRSHOT_CHECK(cpu_pixels.has_value());
  auto cpu_source = std::make_shared<FrozenDesktop>(*frozen);
  cpu_source->canonical_segments[0].linear_source.reset();
  cpu_source->canonical_segments[0].rgba_float = std::move(cpu_pixels.value());
  CleanContentCache cpu_cache;
  auto cpu_content = cpu_cache.get(cpu_source, DisplayId{17}, exported->annotation_render_plan);
  HDRSHOT_CHECK(cpu_content.has_value());
  auto reference_content = std::make_shared<CleanContentSnapshot>(*cpu_content.value());
  reference_content->source = frozen;
  auto reference = clean; reference.model.clean_content = reference_content;
  auto actual = offscreen.value()->render_offscreen(clean);
  auto expected = offscreen.value()->render_offscreen(reference);
  HDRSHOT_CHECK(actual && expected && actual.value() == expected.value());
  // Destruction with queued work must safely join the native worker and discard
  // callbacks belonging to the closed host.
  host->findChild<QToolButton*>("toolArrow")->click();
  mouse(QEvent::MouseButtonPress, {140, 200}, Qt::LeftButton, Qt::LeftButton);
  mouse(QEvent::MouseMove, {double(width - 160), 260}, Qt::NoButton, Qt::LeftButton);
  host.reset(); tasks.drain();
  presenter.reset(); native.value().reset();
}

// All input coordinates are inside our two windows. A desktop without a usable
// interactive input queue is skipped in main, never reported as a passing test.
void two_top_level_native_overlay_session(bool drag_selection,
                                          bool message_replay,
                                          bool sibling_active = false,
                                          bool forced_interruption = false) {
  CursorRestore restore_cursor(!message_replay);
  EventTrace trace;
  NativeMessageTrace native_trace;
  qApp->installEventFilter(&trace);
  const auto remove_trace = [&] { qApp->removeEventFilter(&trace); };
  struct TraceCleanup {
    std::function<void()> run;
    ~TraceCleanup() { run(); }
  } trace_cleanup{remove_trace};

  auto *screen = QGuiApplication::primaryScreen();
  HDRSHOT_CHECK(screen != nullptr);
  const QRect available = screen->availableGeometry();
  const int width = std::min(420, (available.width() - 80) / 2);
  const int height = std::min(340, available.height() - 80);
  HDRSHOT_CHECK(width >= 280 && height >= 220);
  const int x = available.left() + 20;
  const int y = available.top() + 20;
  const double scale = screen->devicePixelRatio();
  const QRect physical_screen = [&] {
    MONITORINFO monitor{sizeof(monitor)};
    HDRSHOT_CHECK(GetMonitorInfoW(
        MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &monitor));
    return QRect(monitor.rcMonitor.left, monitor.rcMonitor.top,
                 monitor.rcMonitor.right - monitor.rcMonitor.left,
                 monitor.rcMonitor.bottom - monitor.rcMonitor.top);
  }();

  auto frozen = std::make_shared<FrozenDesktop>();
  frozen->frame_id = {3};
  frozen->display_generation = 9;
  auto windows = std::make_shared<WindowSnapshot>();
  windows->session_id = {1};
  windows->operation_id = {1};
  windows->display_generation = 9;
  CaptureInteractionSession lifecycle;
  HDRSHOT_CHECK(lifecycle.begin({1}));
  const PresentReceipt ready{{1}, {1}, {3}, 9, 1, 0};
  HDRSHOT_CHECK(lifecycle.ready(ready));
  auto recovery = std::make_shared<OverlayInputRecovery>();
  WindowsQtInputPlatformAdapter input_platform;
  std::array<std::unique_ptr<QtOverlayHost>, 2> hosts;
  std::array<std::shared_ptr<Presenter>, 2> presenters;
  std::array<HWND, 2> underlays{};
  std::array<PixelRect, 2> candidates{};
  int locks = 0;
  int exports = 0;
  bool invalid_export = false;
  DisplayId selected_display{};

  for (int index = 0; index < 2; ++index) {
    const DisplayId id{static_cast<std::uint64_t>(index + 7)};
    const int local_x = x + index * width;
    WindowsDisplayInfo display;
    display.snapshot.id = id;
    display.snapshot.desktop_frame_points = {
        static_cast<double>(local_x), static_cast<double>(y),
        static_cast<double>(width), static_cast<double>(height)};
    display.snapshot.point_pixel_scale = scale;
    display.snapshot.capture_size_px = {qRound(width * scale),
                                        qRound(height * scale)};
    display.physical_x = physical_screen.left() +
                         qRound((local_x - screen->geometry().left()) * scale);
    display.physical_y =
        physical_screen.top() + qRound((y - screen->geometry().top()) * scale);
    CanonicalFrameSegment segment;
    segment.display_id = id;
    segment.size_px = display.snapshot.capture_size_px;
    segment.point_pixel_scale = scale;
    segment.encoding = WindowsColor::linear_p3_encoding();
    std::vector<std::uint16_t> raw;
    raw.reserve(std::size_t(segment.size_px.width)*segment.size_px.height*4);
    for(int py=0;py<segment.size_px.height;++py)
      for(int px=0;px<segment.size_px.width;++px) {
        const std::uint16_t gray=px<segment.size_px.width/3 ? 0x3400 :
            px<2*segment.size_px.width/3 ? 0x3800 : 0x3a00;
        raw.insert(raw.end(),{gray,gray,gray,0x3c00});
      }
    // Match the production frozen-frame representation: normalize once to a
    // real native GPU source; no CPU half/float fallback may mask read failure.
    auto normalized=windows_normalize_scrgb_source(segment.size_px,std::move(raw),1.F,1.);
    HDRSHOT_CHECK(normalized.has_value());
    segment.pixel_format=PixelFormat::rgba32_float;
    segment.linear_source=std::move(normalized.value());
    frozen->canonical_segments.push_back(segment);
    display.source_white = {false, 80};
    display.advanced_color_mode = 1; // This fixture models an ACM target, without a Legacy ICC.
    // The click case mirrors the user's full-screen window candidate. The
    // drag case leaves a blank strip to begin a manual selection.
    candidates[index] =
        drag_selection ? PixelRect{qRound(40 * scale), qRound(35 * scale),
                                   qRound((width - 80) * scale),
                                   qRound((height - 130) * scale)}
                       : PixelRect{0, 0, display.snapshot.capture_size_px.width,
                                   display.snapshot.capture_size_px.height};
    windows->candidates.push_back(
        {static_cast<std::uint64_t>(index + 10), id, candidates[index], 0});
    auto host = std::make_unique<QtOverlayHost>(
        std::make_unique<WindowsQtOverlayWindow>(display), id,
        SelectionSnapshot{1, {}}, input_platform, recovery);
    host->setObjectName(QStringLiteral("overlay%1").arg(index));
    host->setGeometry(local_x, y, width, height);
    host->prepare_hidden_native_surface();
    host->windowHandle()->setScreen(screen);
    underlays[index] = static_cast<HWND>(host->native_surface());
    HDRSHOT_CHECK(underlays[index] && IsWindow(underlays[index]));
    host->set_interaction_allowed([&](DisplayId display_id) {
      return lifecycle.allows({1}, display_id);
    });
    host->set_initial_gesture_changed([&](DisplayId display_id, bool begin) {
      return lifecycle.initial_gesture({1}, display_id, begin);
    });
    host->set_selection_established([&](DisplayId display_id) {
      if (!lifecycle.lock({1}, display_id))
        return;
      ++locks;
      selected_display = display_id;
      for (auto &other : hosts)
        if (other &&
            other->property("testDisplayId").toULongLong() != display_id.value)
          other->set_interaction_locked(true);
    });
    host->setProperty("testDisplayId", static_cast<qulonglong>(id.value));
    host->set_export_requested(
        [&](UiCommand command, ExportSnapshot snapshot,
            QtOverlayHost::ExportCompleted, QWidget *) {
          if (command != UiCommand::copy_and_close ||
              snapshot.target_display_id != selected_display)
            invalid_export = true;
          ++exports;
          return false; // No clipboard or filesystem writes.
        },
        SettingsSnapshot{});
    auto actual = WindowsD3DPreviewPresenter::create(underlays[index], display, {}, host->native_magnifier_surface());
    HDRSHOT_CHECK(actual.has_value());
    presenters[index] = std::make_shared<Presenter>(actual.value());
    host->set_magnifier_card(actual.value());
    hosts[index] = std::move(host);
  }

  const auto payload = CaptureReadyPayload{frozen, ready, windows};
  const auto sequence = std::make_shared<std::atomic<std::uint64_t>>(2);
  // Initial display must use the frozen source before any pointer move.
  const auto initial_pointer=physical_point(*hosts[1],{width/2,90});
  HDRSHOT_CHECK(SetCursorPos(initial_pointer.x,initial_pointer.y));
  for (int index = 0; index < 2; ++index)
    hosts[index]->activate_capture(payload, presenters[index], sequence);
  std::cerr << "fixture raw0=" << underlays[0]
            << " qt0=" << reinterpret_cast<HWND>(hosts[0]->winId())
            << " raw1=" << underlays[1]
            << " qt1=" << reinterpret_cast<HWND>(hosts[1]->winId()) << '\n';
  HDRSHOT_CHECK(wait_until([&] {
    return hosts[0]->isVisible() && hosts[1]->isVisible() &&
           presenters[0]->completed->load() > 0 &&
           presenters[1]->completed->load() > 0;
  }));
  HDRSHOT_CHECK(!presenters[0]->failed->load() &&
                !presenters[1]->failed->load());
  HDRSHOT_CHECK(wait_until([&]{return hosts[1]->magnifier_preview().visible;}));
  HDRSHOT_CHECK(!hosts[0]->magnifier_preview().visible);
  check_magnifier_values(*hosts[1],"initial GPU sample before pointer move","0.5000","101.5000");
  if (message_replay) {
    // Protocol replay only: establish this thread's Qt active window without
    // sending system input through the external lock-screen desktop.
    SetActiveWindow(
        reinterpret_cast<HWND>(hosts[sibling_active ? 0 : 1]->winId()));
    QApplication::processEvents();
    trace_state("replay queue activation", trace, native_trace, *recovery);
  } else if (sibling_active) {
    // The left overlay owns foreground focus while the right overlay receives
    // the first real system click through its translucent native underlay.
    const HWND left = reinterpret_cast<HWND>(hosts[0]->winId());
    hosts[0]->activateWindow();
    SetForegroundWindow(left);
    HDRSHOT_CHECK(wait_until([&] {
      return GetActiveWindow() == left && GetForegroundWindow() == left;
    }));
    trace_state("real sibling activation", trace, native_trace, *recovery);
  }

  auto center = [&](int index) {
    return physical_point(*hosts[index], {width / 2, 90});
  };
  auto underlay_at = [&](POINT point) -> HWND {
    for (const HWND hwnd : underlays) {
      RECT rect{};
      if (GetWindowRect(hwnd, &rect) && point.x >= rect.left &&
          point.x < rect.right && point.y >= rect.top && point.y < rect.bottom)
        return hwnd;
    }
    return nullptr;
  };
  auto message_at = [&](HWND hwnd, UINT message, WPARAM wparam, POINT point) {
    HDRSHOT_CHECK(SetCursorPos(point.x, point.y));
    // Drain OS moves caused by relocating the cursor before replaying our
    // final protocol event; otherwise an older queued move can overwrite it.
    QApplication::processEvents();
    POINT client = point;
    HDRSHOT_CHECK(ScreenToClient(hwnd, &client));
    SendMessageW(hwnd, message, wparam, MAKELPARAM(client.x, client.y));
    QApplication::processEvents();
  };
  HWND previous_underlay{};
  auto move_to = [&](POINT point) {
    if (message_replay) {
      const HWND current = underlay_at(point);
      HDRSHOT_CHECK(current != nullptr);
      HDRSHOT_CHECK(SetCursorPos(point.x, point.y));
      if (previous_underlay && previous_underlay != current)
        SendMessageW(previous_underlay, WM_MOUSELEAVE, 0, 0);
      message_at(current, WM_MOUSEMOVE,
                 restore_cursor.left_down ? MK_LBUTTON : 0, point);
      previous_underlay = current;
      return;
    }
    HDRSHOT_CHECK(send_mouse(point, 0));
    HDRSHOT_CHECK(wait_until([&] {
      POINT current{};
      return GetCursorPos(&current) && std::abs(current.x - point.x) <= 1 &&
             std::abs(current.y - point.y) <= 1;
    }));
    QApplication::processEvents();
  };
  move_to(center(0));
  if (!message_replay) {
    trace_hit("first native canvas", center(0), underlays[0],
              reinterpret_cast<HWND>(hosts[0]->winId()));
    HDRSHOT_CHECK(WindowFromPoint(center(0)) == underlays[0]);
  }
  HDRSHOT_CHECK(wait_until([&] {
    return presenters[0]->last &&
           preview_selection_rect(presenters[0]->last->model) == candidates[0];
  }));
  HDRSHOT_CHECK(hosts[0]->magnifier_preview().visible);
  HDRSHOT_CHECK(valid_magnifier_preview(hosts[0]->magnifier_preview(),
                                      frozen->canonical_segments[0].size_px));
  check_magnifier_values(*hosts[0],"first host GPU sample","0.5000","101.5000");
  HDRSHOT_CHECK(locks == 0);

  move_to(center(1));
  if (!message_replay) {
    trace_hit("second native canvas", center(1), underlays[1],
              reinterpret_cast<HWND>(hosts[1]->winId()));
    HDRSHOT_CHECK(WindowFromPoint(center(1)) == underlays[1]);
  }
  HDRSHOT_CHECK(wait_until([&] {
    return presenters[1]->last &&
           preview_selection_rect(presenters[1]->last->model) == candidates[1];
  }));
  HDRSHOT_CHECK(hosts[1]->magnifier_preview().visible);
  HDRSHOT_CHECK(!hosts[0]->magnifier_preview().visible);
  check_magnifier_values(*hosts[1],"second host GPU sample","0.5000","101.5000");
  // Move across distinct source values without waiting for any readout. Once
  // stationary, the final 0.75 gray must replace both pending and stale values.
  for(int offset=0;offset<18;++offset)
    move_to(physical_point(*hosts[1],{50+(width-110)*offset/17,90}));
  HDRSHOT_CHECK(hosts[1]->magnifier_preview().center.x>=
      2*frozen->canonical_segments[1].size_px.width/3);
  check_magnifier_values(*hosts[1],"continuous motion then stationary GPU sample","0.7500","152.2500");
  const auto stopped=hosts[1]->magnifier_counters();
  move_to(physical_point(*hosts[1],{width-60,90}));
  QApplication::processEvents();
  HDRSHOT_CHECK(hosts[1]->magnifier_counters().requested==stopped.requested);
  check_magnifier_values(*hosts[1],"same stationary GPU pixel stays populated","0.7500","152.2500");
  // Old native input has no TrackMouseEvent/WM_MOUSELEAVE bridge: A remains
  // highlighted while B is highlighted after crossing the real HWND seam.
  trace_state("after cross-overlay move", trace, native_trace, *recovery);
  const bool hover_cleared = wait_until([&] {
    return presenters[0]->last &&
           presenters[0]->last->model.initial_highlight.rect.empty();
  });
  std::cerr << "cross-overlay old candidate cleared=" << hover_cleared << '\n';

  POINT down = center(1);
  POINT up = down;
  if (drag_selection) {
    down = physical_point(*hosts[1], {15, 45});
    up = physical_point(*hosts[1], {width - 18, height - 55});
    move_to(down);
  }
  if (forced_interruption) {
    HDRSHOT_CHECK(message_replay);
    message_at(underlays[1], WM_LBUTTONDOWN, MK_LBUTTON, down);
    restore_cursor.left_down = true;
    HDRSHOT_CHECK(GetCapture() == underlays[1]);
    SendMessageW(underlays[1], WM_CANCELMODE, 0, 0);
    restore_cursor.left_down = false;
    trace_state("after forced WM_CANCELMODE", trace, native_trace, *recovery);
    HDRSHOT_CHECK(recovery->pending());
    HDRSHOT_CHECK(GetCapture() != underlays[1]);
    message_at(underlays[1], WM_LBUTTONUP, 0, down);
    // The next complete click only restores focus; it must not establish the
    // candidate. A second independent click must then work normally.
    message_at(underlays[1], WM_LBUTTONDOWN, MK_LBUTTON, down);
    restore_cursor.left_down = true;
    message_at(underlays[1], WM_LBUTTONUP, 0, down);
    restore_cursor.left_down = false;
    trace_state("after recovery click", trace, native_trace, *recovery);
    HDRSHOT_CHECK(locks == 0);
    HDRSHOT_CHECK(!recovery->pending() && !recovery->swallowing());
  }
  const auto mouse_activation =
      message_replay ? SendMessageW(underlays[1], WM_MOUSEACTIVATE,
                                    reinterpret_cast<WPARAM>(underlays[1]),
                                    MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN))
                     : MA_NOACTIVATE;
  if (message_replay) {
    std::cerr << "native WM_MOUSEACTIVATE=" << mouse_activation
              << " (MA_NOACTIVATE=" << MA_NOACTIVATE << ")\n";
    if (mouse_activation == MA_ACTIVATE ||
        mouse_activation == MA_ACTIVATEANDEAT)
      SetActiveWindow(underlays[1]);
    message_at(underlays[1], WM_LBUTTONDOWN, MK_LBUTTON, down);
  } else {
    HDRSHOT_CHECK(send_mouse(down, MOUSEEVENTF_LEFTDOWN));
  }
  restore_cursor.left_down = true;
  const bool captured =
      wait_until([&] { return GetCapture() == underlays[1]; });
  trace_state("after candidate press", trace, native_trace, *recovery);
  HDRSHOT_CHECK(captured);
  HDRSHOT_CHECK(locks == 0);
  if (drag_selection) {
    const POINT midpoint{(down.x + up.x) / 2, (down.y + up.y) / 2};
    move_to(midpoint);
  }
  if (message_replay)
    message_at(underlays[1], WM_LBUTTONUP, 0, up);
  else
    HDRSHOT_CHECK(send_mouse(up, MOUSEEVENTF_LEFTUP));
  restore_cursor.left_down = false;
  HDRSHOT_CHECK(wait_until([&] { return GetCapture() != underlays[1]; }));
  trace_state("after candidate release", trace, native_trace, *recovery);
  HDRSHOT_CHECK(wait_until([&] { return locks == 1; }));
  HDRSHOT_CHECK(selected_display == DisplayId{8});
  if (drag_selection)
    HDRSHOT_CHECK(!presenters[1]->last->model.selection.desktop_rect.empty());
  else
    HDRSHOT_CHECK(presenters[1]->last->model.selection.desktop_rect ==
                  candidates[1]);
  auto *toolbar = hosts[1]->findChild<QFrame *>("editorToolbar");
  HDRSHOT_CHECK(toolbar != nullptr);
  HDRSHOT_CHECK(wait_until([&] { return toolbar->isVisible(); }));
  HDRSHOT_CHECK(!hosts[0]->findChild<QWidget *>("overlayEditor")->isVisible());

  // Move from the alpha-zero native canvas onto the opaque Qt toolbar and
  // back. Both surfaces must belong to this overlay, with stable focus.
  const QPoint toolbar_center =
      toolbar->mapTo(hosts[1].get(), toolbar->rect().center());
  const POINT toolbar_point = physical_point(*hosts[1], toolbar_center);
  move_to(toolbar_point);
  if (!message_replay) {
    const HWND toolbar_hit = WindowFromPoint(toolbar_point);
    HDRSHOT_CHECK(toolbar_hit != underlays[1]);
    HDRSHOT_CHECK(GetWindowThreadProcessId(toolbar_hit, nullptr) ==
                  GetCurrentThreadId());
  }
  move_to(center(1));
  if (!message_replay)
    HDRSHOT_CHECK(WindowFromPoint(center(1)) == underlays[1]);
  move_to(toolbar_point);
  move_to(center(1));

  if (message_replay) {
    const HWND keyboard_target = reinterpret_cast<HWND>(hosts[1]->winId());
    HDRSHOT_CHECK(PostMessageW(keyboard_target, WM_KEYDOWN, VK_RETURN, 0));
    HDRSHOT_CHECK(PostMessageW(keyboard_target, WM_KEYUP, VK_RETURN, 0));
  } else {
    // Never send a system-wide Enter if another window has taken focus.
    const HWND target = reinterpret_cast<HWND>(hosts[1]->winId());
    HDRSHOT_CHECK(GetForegroundWindow() == target && GetFocus() == target);
    HDRSHOT_CHECK(send_key(VK_RETURN, false));
    HDRSHOT_CHECK(send_key(VK_RETURN, true));
  }
  const bool entered = wait_until([&] { return exports == 1; });
  trace_state("after native Enter", trace, native_trace, *recovery);
  HDRSHOT_CHECK(entered);
  HDRSHOT_CHECK(!invalid_export);
  HDRSHOT_CHECK(locks == 1 && hosts[1]->isVisible());
  HDRSHOT_CHECK(hover_cleared);
  if (message_replay)
    HDRSHOT_CHECK(mouse_activation == MA_NOACTIVATE);
}

void native_capture_ownership_notifications() {
  struct MouseHost final : QWidget {
    int presses{}, releases{};
    bool event(QEvent *event) override {
      if (event->type() == QEvent::MouseButtonPress) ++presses;
      if (event->type() == QEvent::MouseButtonRelease) ++releases;
      return QWidget::event(event);
    }
  } host;
  WindowsDisplayInfo display;
  display.physical_x = 40; display.physical_y = 40;
  display.snapshot.capture_size_px = {240, 160};
  WindowsQtOverlayWindow window(display);
  window.prepare(host);
  HDRSHOT_CHECK(!window.preparation_error());
  const auto underlay = static_cast<HWND>(window.native_surface());
  HDRSHOT_CHECK(underlay && IsWindow(underlay));
  window.configure(host, true);
  QApplication::processEvents();
  int interrupted = 0;
  window.set_input_interrupted([&] { ++interrupted; });
  struct Cleanup {
    WindowsQtOverlayWindow &window;
    ~Cleanup() { window.set_input_interrupted({}); ReleaseCapture(); }
  } cleanup{window};
  const auto press = [&] {
    SendMessageW(underlay, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(30, 30));
    HDRSHOT_CHECK(GetCapture() == underlay);
  };
  const auto release = [&] {
    SendMessageW(underlay, WM_LBUTTONUP, 0, MAKELPARAM(30, 30));
    HDRSHOT_CHECK(GetCapture() == nullptr);
  };
  press();
  HDRSHOT_CHECK(host.presses == 1 && interrupted == 0);
  SetCapture(underlay); // Real synchronous self WM_CAPTURECHANGED.
  HDRSHOT_CHECK(GetCapture() == underlay && interrupted == 0);
  release();
  HDRSHOT_CHECK(host.releases == 1 && interrupted == 0);
  press();
  ReleaseCapture();
  HDRSHOT_CHECK(interrupted == 1 && GetCapture() == nullptr);
  QWidget peer;
  const auto peer_hwnd = reinterpret_cast<HWND>(peer.winId());
  press();
  SetCapture(peer_hwnd);
  HDRSHOT_CHECK(interrupted == 2 && GetCapture() == peer_hwnd);
  ReleaseCapture();
  press();
  SendMessageW(underlay, WM_CANCELMODE, 0, 0);
  HDRSHOT_CHECK(interrupted == 3 && GetCapture() == nullptr);
  press(); release();
  HDRSHOT_CHECK(interrupted == 3 && host.presses == 5 && host.releases == 2);
}

struct ReplayWindow {
  QPointer<QScreen> screen;
  HMONITOR monitor{};
  QRect pixels, logical;
};

struct DesktopReplay {
  std::array<ReplayWindow, 2> windows;
  bool stacked{}; // Index zero is the upper or left monitor.
};

// Keep the original single-monitor case independent of the hardware matrix.
DesktopReplay single_monitor_replay() {
  auto *screen = QGuiApplication::primaryScreen();
  const auto area = screen->availableGeometry();
  const double scale = screen->devicePixelRatio();
  const int width = std::min(400, (area.width() - 16) / 2);
  const int height = std::min(300, area.height() - 16);
  HDRSHOT_CHECK(width >= 200 && height >= 160);
  const int w = qRound(width * scale), h = qRound(height * scale);
  DesktopReplay replay;
  for (int i = 0; i < 2; ++i) {
    const int x = area.left() + 8, y = area.top() + 8;
    replay.windows[i] = {screen, nullptr, {qRound(x * scale) + i * w, qRound(y * scale), w, h},
                         {x + i * width, y, width, height}};
  }
  return replay;
}

std::optional<DesktopReplay> physical_monitor_replay() {
  struct Display {
    QScreen *screen;
    HMONITOR monitor;
    QRect bounds;
  };
  std::vector<Display> displays;
  for (auto *screen : QGuiApplication::screens()) {
    const auto *native = screen->nativeInterface<QNativeInterface::QWindowsScreen>();
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!native || !GetMonitorInfoW(native->handle(), &info)) continue;
    const auto &r = info.rcMonitor;
    displays.push_back({screen, native->handle(),
                        QRect(r.left, r.top, r.right - r.left, r.bottom - r.top)});
  }
  std::optional<DesktopReplay> best;
  std::tuple<bool, bool, int> best_score{};
  for (const auto &a : displays) for (const auto &b : displays) {
    if (a.monitor == b.monitor) continue;
    const bool stacked = a.bounds.bottom() + 1 == b.bounds.top();
    if (!stacked && a.bounds.right() + 1 != b.bounds.left()) continue;
    const int first = stacked ? std::max(a.bounds.left(), b.bounds.left())
                              : std::max(a.bounds.top(), b.bounds.top());
    const int last = stacked ? std::min(a.bounds.right(), b.bounds.right())
                             : std::min(a.bounds.bottom(), b.bounds.bottom());
    // The start and end must both hit a display and span at least two pixels.
    if (last - first < 2) continue;
    const bool negative = std::min({a.bounds.x(), a.bounds.y(), b.bounds.x(), b.bounds.y()}) < 0;
    const auto score = std::tuple{a.screen->devicePixelRatio() != b.screen->devicePixelRatio(),
                                  negative, last - first};
    if (best && score <= best_score) continue;
    const auto window = [&](const Display &d, bool before) {
      const auto &r = d.bounds;
      const double scale = d.screen->devicePixelRatio();
      const int w = std::min(qRound(320 * scale), r.width());
      const int h = std::min(qRound(180 * scale), r.height());
      const int center = first + (last - first) / 2;
      const int x = stacked ? std::clamp(center - w / 2, r.left(), r.right() + 1 - w)
                            : before ? r.right() + 1 - w : r.left();
      const int y = stacked ? (before ? r.bottom() + 1 - h : r.top())
                            : std::clamp(center - h / 2, r.top(), r.bottom() + 1 - h);
      // Scale only offsets within the screen. Windows screen origins are signed pixels.
      const QPoint qt = d.screen->geometry().topLeft() +
          QPoint(qRound((x - r.x()) / scale), qRound((y - r.y()) / scale));
      return ReplayWindow{d.screen, d.monitor, {x, y, w, h},
                          QRect(qt, QSize(qRound(w / scale), qRound(h / scale)))};
    };
    DesktopReplay pair{{window(a, true), window(b, false)}, stacked};
    if (std::any_of(pair.windows.begin(), pair.windows.end(), [](const ReplayWindow &w) {
          return w.pixels.width() < 110 || w.pixels.height() < 110;
        })) continue;
    best = pair;
    best_score = score;
  }
  return best;
}

void check_replay_window(QtOverlayHost &host, const ReplayWindow &window) {
  HDRSHOT_CHECK(window.screen && host.windowHandle()->screen() == window.screen);
  const auto *native = window.screen->nativeInterface<QNativeInterface::QWindowsScreen>();
  HDRSHOT_CHECK(native && native->handle() == window.monitor);
  const double scale = window.screen->devicePixelRatio();
  HDRSHOT_CHECK_NEAR(host.devicePixelRatioF(), scale, 1e-6);
  for (const auto hwnd : {reinterpret_cast<HWND>(host.winId()), static_cast<HWND>(host.native_surface())}) {
    HDRSHOT_CHECK(IsWindowVisible(hwnd) && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
    HDRSHOT_CHECK(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) == window.monitor);
    HDRSHOT_CHECK_NEAR(GetDpiForWindow(hwnd) / 96., scale, 1e-6);
    RECT client{};
    POINT origin{};
    HDRSHOT_CHECK(GetClientRect(hwnd, &client) && ClientToScreen(hwnd, &origin));
    HDRSHOT_CHECK(QRect(origin.x, origin.y, client.right, client.bottom) == window.pixels);
  }
}

enum class TextReplay { none, commit_before_release, commit_after_release, cancel };

// Keep the real document/preview transaction without requiring a font bundle
// for the native focus test. Glyph shape is covered by the FreeType tests.
struct ReplayTextRasterizer final : TextRasterizerPort {
  Result<TextMetrics, Error> measure(const TextMeasureRequest &) override {
    return Result<TextMetrics, Error>::success({{24, 24}, "fixture"});
  }
  Result<TextCoverageMask, Error> rasterize(const TextRasterRequest &r) override {
    const auto count = std::size_t(r.mask_size_px.width) * r.mask_size_px.height;
    return Result<TextCoverageMask, Error>::success(
        {r.object_id, r.mask_size_px, std::vector<std::uint8_t>(count, 128), "fixture"});
  }
};

void altgr_preserves_annotation_tool_and_text() {
  WindowsQtInputPlatformAdapter input;
  ReplayTextRasterizer rasterizer;
  OverlayEditorWidget editor({1000, 600}, 1., &rasterizer, "", input, {1, {0, 0, 1000, 600}});
  editor.resize(1000, 600);
  editor.show();
  QApplication::processEvents();
  std::vector<UiCommand> actions;
  editor.set_action_requested([&](UiCommand command) { actions.push_back(command); });
  const auto tool = [&](Qt::Key key) {
    QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
    QApplication::sendEvent(&editor, &event);
  };
  const auto pointer = [&](QEvent::Type type, QPointF p, Qt::KeyboardModifiers mods = {}) {
    const auto button = type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton;
    QMouseEvent event(type, p, p, editor.mapToGlobal(p), button,
                      type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, mods);
    QApplication::sendEvent(&editor, &event);
  };
  tool(Qt::Key_1);
  pointer(QEvent::MouseButtonPress, {100, 100});
  pointer(QEvent::MouseButtonRelease, {300, 300});
  HDRSHOT_CHECK(editor.annotations().objects.size() == 1);
  const auto original = editor.annotations().objects.front();
  tool(Qt::Key_4);
  int offset{};
  for (const auto mods : {Qt::ControlModifier | Qt::AltModifier, Qt::GroupSwitchModifier | Qt::AltModifier}) {
    const QPointF p(200 + offset, 200);
    pointer(QEvent::MouseMove, p, mods);
    HDRSHOT_CHECK(editor.cursor().shape() == Qt::SizeAllCursor);
    pointer(QEvent::MouseButtonPress, p, mods);
    pointer(QEvent::MouseButtonRelease, p + QPointF(10, 0), Qt::AltModifier);
    offset += 10;
    HDRSHOT_CHECK(editor.annotations().objects.size() == 1);
    const auto& moved = editor.annotations().objects.front();
    HDRSHOT_CHECK(moved.id == original.id && moved.bounds.x == original.bounds.x + offset);
  }
  pointer(QEvent::MouseButtonPress, {220, 200}, Qt::AltModifier);
  pointer(QEvent::MouseButtonRelease, {260, 200});
  HDRSHOT_CHECK(editor.annotations().objects.size() == 2 && editor.annotations().objects.back().arrow_geometry);
  tool(Qt::Key_5);
  pointer(QEvent::MouseButtonPress, {400, 100});
  pointer(QEvent::MouseButtonRelease, {530, 160});
  auto* field = editor.findChild<QLineEdit*>("annotationTextEditor");
  HDRSHOT_CHECK(field && field->hasFocus());
  QKeyEvent altgr(QEvent::KeyPress, Qt::Key_S, Qt::ControlModifier | Qt::AltModifier, QStringLiteral("ś"));
  QApplication::sendEvent(field, &altgr);
  HDRSHOT_CHECK(field->text() == QStringLiteral("ś") && actions.empty());
}

void replay_sibling_text_clicks(QtOverlayHost &owner, QtOverlayHost &sibling, TextReplay scenario) {
  const auto owner_hwnd = reinterpret_cast<HWND>(owner.winId());
  const auto sibling_hwnd = reinterpret_cast<HWND>(sibling.winId());
  const auto owner_surface = static_cast<HWND>(owner.native_surface());
  const auto sibling_surface = static_cast<HWND>(sibling.native_surface());
  for (auto hwnd : {owner_hwnd, owner_surface, sibling_hwnd, sibling_surface})
    HDRSHOT_CHECK(GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId());
  auto *editor = dynamic_cast<OverlayEditorWidget *>(owner.findChild<QWidget *>("overlayEditor"));
  auto *other = dynamic_cast<OverlayEditorWidget *>(sibling.findChild<QWidget *>("overlayEditor"));
  HDRSHOT_CHECK(editor && other);
  const auto activate = [](HWND hwnd) {
    return SendMessageW(hwnd, WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(hwnd),
                        MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN));
  };
  const auto send = [](HWND surface, UINT message, double scale) {
    SendMessageW(surface, message, message == WM_LBUTTONDOWN ? MK_LBUTTON : 0,
                 MAKELPARAM(qRound(36 * scale), qRound(24 * scale)));
    HDRSHOT_CHECK(GetCapture() == (message == WM_LBUTTONDOWN ? surface : nullptr));
  };
  const auto press = [&] { send(sibling_surface, WM_LBUTTONDOWN, sibling.devicePixelRatioF()); };
  const auto release = [&] { send(sibling_surface, WM_LBUTTONUP, sibling.devicePixelRatioF()); };

  send(owner_surface, WM_LBUTTONDOWN, owner.devicePixelRatioF());
  send(owner_surface, WM_LBUTTONUP, owner.devicePixelRatioF());
  QApplication::processEvents();
  QPointer<QLineEdit> edit = owner.findChild<QLineEdit *>("annotationTextEditor");
  HDRSHOT_CHECK(edit && edit->isVisible() && edit->hasFocus() && editor->editing_text());
  HDRSHOT_CHECK(GetActiveWindow() == owner_hwnd && GetFocus() == owner_hwnd);
  struct FocusTrace final : QObject {
    int losses{};
    bool eventFilter(QObject *, QEvent *event) override {
      if (event->type() == QEvent::FocusOut) ++losses;
      return false;
    }
  } focus;
  edit->installEventFilter(&focus);
  NativeMessageTrace trace;
  const auto check_draft = [&] {
    HDRSHOT_CHECK(GetActiveWindow() == owner_hwnd && GetFocus() == owner_hwnd);
    HDRSHOT_CHECK(edit && QApplication::focusWidget() == edit.data() && !focus.losses);
    HDRSHOT_CHECK(std::none_of(trace.events.begin(), trace.events.end(), [&](const auto &e) {
      return e.hwnd == owner_hwnd && e.message == WM_KILLFOCUS;
    }));
    HDRSHOT_CHECK(editor->editing_text() && !other->editing_text());
    HDRSHOT_CHECK(editor->annotations().objects.empty() && other->annotations().objects.empty());
  };
  QInputMethodEvent preedit(QStringLiteral("zhong"), {});
  QApplication::sendEvent(edit.data(), &preedit);
  check_draft();
  HDRSHOT_CHECK(edit->text().isEmpty());
  // The layered window and its transparent area have separate native paths.
  const auto activation = activate(sibling_hwnd);
  HDRSHOT_CHECK(activate(sibling_surface) == MA_NOACTIVATE);
  press();
  QApplication::processEvents();
  std::cerr << "preedit sibling WM_MOUSEACTIVATE=" << activation
            << " owner=" << owner_hwnd << " active=" << GetActiveWindow()
            << " focus=" << GetFocus() << " Qt FocusOut=" << focus.losses << '\n';
  check_draft();
  HDRSHOT_CHECK(activation == MA_NOACTIVATE);
  const bool commit = scenario != TextReplay::cancel;
  if (scenario == TextReplay::commit_after_release) {
    release();
    QApplication::processEvents();
    check_draft();
  }
  QInputMethodEvent resolve;
  if (commit) resolve.setCommitString(QStringLiteral("中"));
  QApplication::sendEvent(QApplication::focusWidget(), &resolve);
  if (scenario != TextReplay::commit_after_release) release();
  QApplication::processEvents();
  check_draft();
  HDRSHOT_CHECK(edit->text() == (commit ? QStringLiteral("中") : QString{}));

  // The first outside click with no preedit only closes the original draft.
  HDRSHOT_CHECK(activate(sibling_hwnd) == MA_NOACTIVATE);
  press();
  release();
  QApplication::processEvents();
  HDRSHOT_CHECK(GetActiveWindow() == owner_hwnd && GetFocus() == owner_hwnd);
  HDRSHOT_CHECK(!editor->editing_text() && !other->editing_text() && other->annotations().objects.empty());
  const auto &objects = editor->annotations().objects;
  HDRSHOT_CHECK(objects.size() == (commit ? 1u : 0u));
  if (!objects.empty()) HDRSHOT_CHECK(objects.front().text == "中");

  // With no draft left, the same click must transfer both focus and editing.
  HDRSHOT_CHECK(activate(sibling_hwnd) == MA_ACTIVATE);
  HDRSHOT_CHECK(activate(sibling_surface) == MA_NOACTIVATE);
  press();
  release();
  QApplication::processEvents();
  HDRSHOT_CHECK(GetActiveWindow() == sibling_hwnd && GetFocus() == sibling_hwnd);
  auto *next = sibling.findChild<QLineEdit *>("annotationTextEditor");
  HDRSHOT_CHECK(next && next->hasFocus() && next->text().isEmpty() && other->editing_text());
  HDRSHOT_CHECK(!editor->editing_text() && editor->annotations().objects.empty());
  HDRSHOT_CHECK(other->annotations().objects.size() == (commit ? 1u : 0u));
}

// All pointer messages go to the grabbing underlay, even across physical seams.
void desktop_input_replay(bool reverse, const DesktopReplay &replay = single_monitor_replay(),
                          TextReplay text = TextReplay::none) {
  struct InputPreview final : PreviewPresenterPort {
    PixelRect last{};
    DisplayId target{};
    SelectionSnapshot selection{};
    PreviewHighlight highlight{};
    void cancel(SessionId, OperationId) override {}
    void present(const PresentPreviewRequest &request, Completion done) override {
      const auto &model = request.model;
      last = preview_selection_rect(model);
      target = request.target_display_id;
      selection = model.selection;
      highlight = model.initial_highlight;
      done(Result<PresentReceipt, Error>::success({
          model.session_id, request.operation_id, model.frozen_desktop->frame_id,
          model.display_generation, model.selection.revision,
          model.annotation_document.revision, model.initial_highlight.revision}));
    }
  };
  CursorRestore restore(false, false);
  if (text != TextReplay::none) restore.foreground = nullptr;
  const bool physical = replay.windows[0].monitor != nullptr;
  if (physical) {
    restore.foreground = nullptr; // Never activate another application's HWND.
    HDRSHOT_CHECK(AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                               DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
  }
  std::array<DisplayId, 2> ids{DisplayId{71}, DisplayId{42}};
  const std::size_t start = reverse ? 1 : 0, end = 1 - start;
  auto frozen = std::make_shared<FrozenDesktop>();
  frozen->frame_id = {30};
  frozen->display_generation = 9;
  const PresentReceipt ready{{1}, {1}, {30}, 9, 1, 0};
  CaptureInteractionSession lifecycle;
  HDRSHOT_CHECK(lifecycle.begin({1}) && lifecycle.ready(ready));
  WindowsQtInputPlatformAdapter input;
  auto recovery = std::make_shared<OverlayInputRecovery>();
  SettingsSnapshot settings;
  settings.analysis_defaults.magnifier_enabled = false;
  std::vector<std::pair<UiCommand, ExportSnapshot>> exports;
  std::array<std::shared_ptr<InputPreview>, 2> previews;
  std::array<std::unique_ptr<QtOverlayHost>, 2> hosts;
  for (std::size_t i = 0; i < hosts.size(); ++i) {
    const auto &window = replay.windows[i];
    HDRSHOT_CHECK(window.screen);
    const auto &pixels = window.pixels;
    const double scale = window.screen->devicePixelRatio();
    WindowsDisplayInfo display;
    display.monitor = reinterpret_cast<std::uintptr_t>(window.monitor);
    if (physical) ids[i] = DisplayId{display.monitor};
    display.physical_x = pixels.x();
    display.physical_y = pixels.y();
    display.snapshot.id = ids[i];
    display.snapshot.capture_size_px = {pixels.width(), pixels.height()};
    display.snapshot.point_pixel_scale = scale;
    display.snapshot.desktop_origin_in_pixels = true;
    display.snapshot.desktop_frame_points = {double(display.physical_x), double(display.physical_y),
                                             pixels.width() / scale, pixels.height() / scale};
    CanonicalFrameSegment segment;
    segment.display_id = ids[i];
    segment.display_identity = i == 0 ? "native-first" : "native-second";
    segment.size_px = display.snapshot.capture_size_px;
    segment.point_pixel_scale = scale;
    segment.desktop_frame_points = display.snapshot.desktop_frame_points;
    segment.desktop_origin_in_pixels = true;
    // Distinct, synthetic linear gray sources. No desktop pixels are read.
    segment.encoding = WindowsColor::linear_p3_encoding();
    segment.rgba_half.assign(std::size_t(pixels.width()) * pixels.height() * 4, i ? 0x3400 : 0x3800);
    for (std::size_t k = 3; k < segment.rgba_half.size(); k += 4) segment.rgba_half[k] = 0x3c00;
    frozen->canonical_segments.push_back(std::move(segment));
    hosts[i] = std::make_unique<QtOverlayHost>(
        std::make_unique<WindowsQtOverlayWindow>(display), ids[i],
        SelectionSnapshot{1, {}}, input, recovery);
    auto &host = *hosts[i];
    if (text != TextReplay::none) host.set_text_rasterizer(std::make_shared<ReplayTextRasterizer>(), {});
    host.setGeometry(window.logical);
    HDRSHOT_CHECK(host.prepare_hidden_native_surface().has_value());
    if (physical) host.windowHandle()->setScreen(window.screen);
    host.set_interaction_allowed([&](DisplayId id) { return lifecycle.allows({1}, id); });
    host.set_initial_gesture_changed([&](DisplayId id, bool begin) {
      return lifecycle.initial_gesture({1}, id, begin);
    });
    host.set_export_requested([&](UiCommand command, ExportSnapshot snapshot, auto, QWidget *) {
      exports.emplace_back(command, std::move(snapshot));
      return false; // Never publish to the clipboard or disk.
    }, settings);
  }
  const auto layout = DesktopLayout::from(*frozen);
  HDRSHOT_CHECK(layout.has_value());
  const auto &bounds = frozen->canonical_segments[end].desktop_frame_points;
  const auto prior = layout.value().select({bounds.x + 8, bounds.y + 12},
                                           {bounds.x + 108, bounds.y + 92});
  HDRSHOT_CHECK(prior.has_value());
  const auto region = SelectionHistoryRegion::capture(layout.value(), prior.value());
  HDRSHOT_CHECK(region.has_value());
  auto navigation = std::make_shared<SelectionHistoryNavigation>(
      std::make_shared<SelectionHistory>(SelectionHistory::Regions{*region}));
  auto sequence = std::make_shared<std::atomic<std::uint64_t>>(2);
  for (std::size_t i = 0; i < hosts.size(); ++i) {
    previews[i] = std::make_shared<InputPreview>();
    hosts[i]->set_history_navigation(navigation);
    hosts[i]->activate_capture({frozen, ready, {}}, previews[i], sequence);
  }
  HDRSHOT_CHECK(DesktopOverlaySession::attach({hosts[0].get(), hosts[1].get()}));
  auto &source = *hosts[start];
  const auto keyboard = reinterpret_cast<HWND>(source.winId());
  const auto underlay = static_cast<HWND>(source.native_surface());
  SetActiveWindow(keyboard);
  QApplication::processEvents();
  HDRSHOT_CHECK(IsWindow(underlay) && !recovery->pending());
  if (physical) {
    for (std::size_t i = 0; i < hosts.size(); ++i)
      check_replay_window(*hosts[i], replay.windows[i]);
  }
  const auto &first = replay.windows[0].pixels;
  const auto &second = replay.windows[1].pixels;
  const auto &origin = replay.windows[start].pixels;
  const bool stacked = replay.stacked;
  const int seam = stacked ? second.top() : second.left();
  const int last = stacked ? std::min(first.right(), second.right()) : std::min(first.bottom(), second.bottom());
  const int span = std::min(100, last - (stacked ? std::max(first.left(), second.left())
                                                 : std::max(first.top(), second.top())));
  HDRSHOT_CHECK(span >= 2);
  const auto point = [=](int across, int along) {
    return stacked ? QPoint(along, seam + across) : QPoint(seam + across, along);
  };
  const auto mouse = [&](UINT message, QPoint desktop) {
    if (physical) {
      HDRSHOT_CHECK(GetWindowThreadProcessId(underlay, nullptr) == GetCurrentThreadId());
      const auto &target = replay.windows[message == WM_LBUTTONDOWN ? start : end];
      HDRSHOT_CHECK(target.pixels.contains(desktop));
      HDRSHOT_CHECK(MonitorFromPoint(POINT{desktop.x(), desktop.y()}, MONITOR_DEFAULTTONULL) == target.monitor);
    }
    POINT client{desktop.x(), desktop.y()};
    HDRSHOT_CHECK(ScreenToClient(underlay, &client));
    HDRSHOT_CHECK(QPoint(client.x, client.y) == desktop - origin.topLeft());
    SendMessageW(underlay, message, message == WM_LBUTTONUP ? 0 : MK_LBUTTON,
                 MAKELPARAM(client.x, client.y));
  };
  const auto key = [&](int code, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    auto *focused = source.focusWidget();
    HDRSHOT_CHECK(focused && focused->window() == &source);
    QKeyEvent press(QEvent::KeyPress, code, modifiers);
    QApplication::sendEvent(focused, &press);
  };

  if (text != TextReplay::none) {
    HDRSHOT_CHECK(!physical && !reverse && !stacked);
    mouse(WM_LBUTTONDOWN, first.topLeft() + QPoint(8, 8));
    mouse(WM_MOUSEMOVE, second.center());
    mouse(WM_LBUTTONUP, second.bottomRight() - QPoint(8, 8));
    const auto selected = source.current_desktop_plan();
    HDRSHOT_CHECK(selected && selected->pieces.size() == 2 && !GetCapture());
    key(Qt::Key_5);
    replay_sibling_text_clicks(*hosts[end], source, text);
    HDRSHOT_CHECK(exports.empty() && !recovery->pending() && !recovery->swallowing());
    return;
  }

  if (!physical) {
    // The exclusive client edge must not get clamped into the editor.
    mouse(WM_LBUTTONDOWN, point(reverse ? -1 : 0, origin.y() + 20));
    HDRSHOT_CHECK(lifecycle.allows({1}, ids[end]));
    mouse(WM_LBUTTONUP, point(reverse ? -80 : 80, origin.y() + 120));
    HDRSHOT_CHECK(!source.current_desktop_plan());
  }

  // Start on the last common row (column when stacked). Leave exactly one
  // pixel on the first display in the final crop, regardless of drag direction.
  const auto anchor = point(reverse ? 100 : -1, last);
  // Even a short shared edge must cross the eight-DIP drag threshold.
  const int distance = std::max(32, qCeil(8 * std::max(hosts[0]->devicePixelRatioF(),
                                                       hosts[1]->devicePixelRatioF())));
  const auto moved = point(reverse ? -distance : distance, last - std::min(49, span));
  const auto released = point(reverse ? -1 : 100, last - span);
  const auto check_pieces = [&](QPoint tip, const SelectionPlan *plan) {
    // Independent integer, half-open reference. Neither Qt's scaled screen
    // geometry nor DesktopLayout::select supplies the expected rectangles.
    const QRect box(std::min(anchor.x(), tip.x()), std::min(anchor.y(), tip.y()),
                    std::abs(anchor.x() - tip.x()), std::abs(anchor.y() - tip.y()));
    if (plan) {
      HDRSHOT_CHECK(plan->pieces.size() == 2 && plan->edge_connected() && plan->scale == 1.);
      HDRSHOT_CHECK(plan->size_px == (PixelSize{box.width(), box.height()}));
      HDRSHOT_CHECK_NEAR(plan->bounds.x, box.x(), 1e-6);
      HDRSHOT_CHECK_NEAR(plan->bounds.y, box.y(), 1e-6);
      HDRSHOT_CHECK_NEAR(plan->bounds.width, box.width(), 1e-6);
      HDRSHOT_CHECK_NEAR(plan->bounds.height, box.height(), 1e-6);
    }
    for (std::size_t i = 0; i < hosts.size(); ++i) {
      const auto &surface = replay.windows[i].pixels;
      const auto part = box.intersected(surface);
      HDRSHOT_CHECK(!part.isEmpty());
      const PixelRect local{part.x() - surface.x(), part.y() - surface.y(), part.width(), part.height()};
      const auto &preview = *previews[i];
      HDRSHOT_CHECK(preview.target == ids[i] && preview.last == local);
      if (!plan) {
        HDRSHOT_CHECK(preview.selection.desktop_rect.empty());
        HDRSHOT_CHECK(preview.highlight.kind == PreviewHighlightKind::manual_drag);
        continue;
      }
      HDRSHOT_CHECK(preview.highlight.kind == PreviewHighlightKind::none);
      HDRSHOT_CHECK(preview.selection.revision == plan->revision);
      const auto *piece = plan->find(ids[i]);
      HDRSHOT_CHECK(piece && piece->source_px == local);
      HDRSHOT_CHECK(piece->destination_px == (PixelRect{
          part.x() - box.x(), part.y() - box.y(), part.width(), part.height()}));
    }
  };
  HDRSHOT_CHECK(!GetCapture() && !source.current_desktop_plan());
  mouse(WM_LBUTTONDOWN, anchor);
  restore.left_down = true;
  HDRSHOT_CHECK(GetCapture() == underlay && !lifecycle.allows({1}, ids[end]));
  mouse(WM_MOUSEMOVE, moved);
  check_pieces(moved, nullptr);
  if (!physical) key(Qt::Key_R);
  HDRSHOT_CHECK(!source.current_desktop_plan() && GetCapture() == underlay);
  mouse(WM_LBUTTONUP, released);
  HDRSHOT_CHECK(!GetCapture() && lifecycle.allows({1}, ids[end]));
  restore.left_down = false;
  const auto plan = source.current_desktop_plan();
  HDRSHOT_CHECK(plan && plan == hosts[end]->current_desktop_plan());
  check_pieces(released, plan.get());
  for (std::size_t i = 0; i < hosts.size(); ++i) {
    const auto bars = hosts[i]->findChildren<QFrame *>("editorToolbar");
    HDRSHOT_CHECK(bars.size() == 1 && bars.front()->isVisible() == (i == end));
  }
  const auto *old_copy = source.findChild<QToolButton *>("actionCopy");
  const auto *copy = hosts[end]->findChild<QToolButton *>("actionCopy");
  HDRSHOT_CHECK(old_copy && !old_copy->isVisible() && copy && copy->isVisible());

  // Focus remains on the origin while the release window owns the commands.
  if (!physical) {
    key(Qt::Key_1);
    const auto *rectangle = hosts[end]->findChild<QToolButton *>("toolRectangle");
    HDRSHOT_CHECK(rectangle && rectangle->isChecked());
    key(Qt::Key_R);
    const auto recalled = source.current_desktop_plan();
    HDRSHOT_CHECK(recalled && recalled->pieces == prior.value().pieces);
    key(Qt::Key_R, Qt::ShiftModifier);
  }
  const auto restored = source.current_desktop_plan();
  HDRSHOT_CHECK(restored && restored->pieces == plan->pieces);
  HDRSHOT_CHECK(!physical || restored == plan);
  source.setFocus();
  HDRSHOT_CHECK(source.focusWidget() == &source && exports.empty());
  HDRSHOT_CHECK(GetWindowThreadProcessId(keyboard, nullptr) == GetCurrentThreadId());
  HDRSHOT_CHECK(PostMessageW(keyboard, WM_KEYDOWN, VK_RETURN, 0));
  HDRSHOT_CHECK(PostMessageW(keyboard, WM_KEYUP, VK_RETURN, 0));
  HDRSHOT_CHECK(wait_until([&] { return !exports.empty(); }));
  QApplication::processEvents();
  HDRSHOT_CHECK(exports.size() == 1 && exports.front().first == UiCommand::copy_and_close);
  HDRSHOT_CHECK(exports.front().second.target_display_id == ids[end]);
  HDRSHOT_CHECK(exports.front().second.selection_plan == restored);
  HDRSHOT_CHECK(exports.front().second.frozen_desktop == frozen);
  HDRSHOT_CHECK(exports.front().second.selection.desktop_rect == restored->canvas());
  HDRSHOT_CHECK(exports.front().second.selection.revision == restored->revision);
}

} // namespace

bool interactive_input_desktop() {
  USEROBJECTFLAGS flags{};
  DWORD bytes{};
  if (!GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &flags,
                                 sizeof(flags), &bytes) ||
      !(flags.dwFlags & WSF_VISIBLE))
    return false;
  HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
  if (!input)
    return false;
  std::array<wchar_t, 256> input_name{};
  std::array<wchar_t, 256> thread_name{};
  const bool same =
      GetUserObjectInformationW(input, UOI_NAME, input_name.data(),
                                sizeof(input_name), &bytes) &&
      GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()),
                                UOI_NAME, thread_name.data(),
                                sizeof(thread_name), &bytes) &&
      input_name == thread_name;
  CloseDesktop(input);
  return same;
}

int main(int argc, char **argv) {
  const bool physical_replay = std::any_of(argv + 1, argv + argc, [](const char *arg) {
    return std::string_view(arg) == "--physical-desktop-replay";
  });
  if (physical_replay) SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  QApplication app(argc, argv);
  hdrshot::QtUiLanguageRuntime language_runtime;
  const bool english = app.arguments().contains("--english-language-regression");
  const auto language = english ? hdrshot::UiLanguage::english : hdrshot::UiLanguage::simplified_chinese;
  const auto initialization = language_runtime.initialize(app, language, [=] { return language; });
  HDRSHOT_CHECK(initialization && initialization.value().active_language == language &&
                !initialization.value().catalog_error);
  const bool desktop_replay = argc > 1 && std::string(argv[1]) == "--desktop-input-replay";
  const bool text_replay = argc > 1 && std::string(argv[1]) == "--desktop-text-replay";
  const bool message_replay =
      physical_replay || desktop_replay || text_replay || (argc > 1 && std::string(argv[1]) == "--message-replay");
  const bool native_control =
      argc > 1 && (std::string(argv[1]) == "--visual-readings-native-control" ||
                   std::string(argv[1]) == "--visual-gamut-readings-native-control");
  const bool gamut_only = argc > 1 &&
      (std::string(argv[1]) == "--visual-gamut-readings" ||
       std::string(argv[1]) == "--visual-gamut-readings-native-control");
  const bool gpu_card=argc>1 && std::string(argv[1])=="--visual-card-readings";
  const bool visual_readings = gpu_card || native_control || gamut_only ||
      (argc > 1 && std::string(argv[1]) == "--visual-readings");
  if (!QGuiApplication::primaryScreen() ||
      (!message_replay && !interactive_input_desktop()) ||
      !GetSystemMetrics(SM_CXSCREEN) || !GetSystemMetrics(SM_CYSCREEN)) {
    std::cerr << "SKIP: no interactive Windows desktop/input queue\n";
    return 77;
  }
  if (physical_replay) {
    const auto replay = physical_monitor_replay();
    if (!replay) {
      std::cerr << "SKIP: no two Windows monitors with a usable shared physical edge\n";
      return 77;
    }
    std::cout << "Physical replay " << (replay->stacked ? "top/bottom" : "left/right");
    for (const auto &window : replay->windows)
      std::cout << " client=" << window.pixels.x() << ',' << window.pixels.y()
                << ' ' << window.pixels.width() << 'x' << window.pixels.height()
                << " DPR=" << window.screen->devicePixelRatio();
    std::cout << '\n';
    return hdrshot::test::run({
        {"adjacent monitor HWNDs: captured forward drag and Enter",
         [&] { desktop_input_replay(false, *replay); }},
        {"adjacent monitor HWNDs: captured reverse drag and Enter",
         [&] { desktop_input_replay(true, *replay); }},
    });
  }
  if (!message_replay) {
    const POINT center{GetSystemMetrics(SM_CXSCREEN) / 2,
                       GetSystemMetrics(SM_CYSCREEN) / 2};
    wchar_t class_name[128]{};
    GetClassNameW(WindowFromPoint(center), class_name, 128);
    if (std::wstring(class_name) == L"LockScreenBackstopFrame") {
      std::cerr << "SKIP: Windows lock screen covers system input\n";
      return 77;
    }
  }
  if (argc > 1 && std::string(argv[1]) == "--annotation-performance")
    return hdrshot::test::run({{"continuous Windows annotation preview, final geometry, exact pixels and close", continuous_annotation_preview}});
  if (visual_readings) {
    const auto available = QGuiApplication::primaryScreen()->availableGeometry();
    if (available.height() < 640 || available.width() < 460) {
      std::cerr << "SKIP: actual-screen readings require a visible 600-point host\n";
      return 77;
    }
    std::vector<hdrshot::test::TestCase> cases;
    if(gpu_card) {
      for(bool dark:{false,true}) {
        auto palette=app.palette();palette.setColor(QPalette::Window,dark?QColor("#25282d"):QColor("#fafafa"));
        palette.setColor(QPalette::WindowText,dark?QColor("#e8edf2"):QColor("#20252c"));
        app.setPalette(palette);
        const int result=hdrshot::test::run({
          {dark?"GPU card dark: natural scalar refresh":"GPU card light: natural scalar refresh",[]{actual_screen_magnifier_readings(false,false,true);}},
          {dark?"GPU card dark: gamut fields and SDR/HDR refresh":"GPU card light: gamut fields and SDR/HDR refresh",[]{actual_screen_magnifier_readings(false,true,true);}}
        });
        if(result)return result;
      }
      return 0;
    }
    if (!gamut_only)
      cases.emplace_back("actual Windows screen: placeholder then stationary scalar refresh",
                         [=] { actual_screen_magnifier_readings(native_control); });
    cases.emplace_back("actual Windows BitBlt screen: four new gamut groups order and SDR/HDR refresh",
                       [=] { actual_screen_magnifier_readings(native_control, true); });
    return hdrshot::test::run(cases);
  }
  const std::vector<hdrshot::test::TestCase> text_cases{
      {"Windows Alt draws, AltGr moves and types", altgr_preserves_annotation_tool_and_text},
      {"desktop HWND: sibling press preserves preedit, commit once after release",
       [] { desktop_input_replay(false, single_monitor_replay(), TextReplay::commit_after_release); }},
      {"desktop HWND: commit preedit before sibling release without replaying the click",
       [] { desktop_input_replay(false, single_monitor_replay(), TextReplay::commit_before_release); }},
      {"desktop HWND: cancel preedit before sibling release, then resume normal clicks",
       [] { desktop_input_replay(false, single_monitor_replay(), TextReplay::cancel); }},
  };
  if (text_replay) return hdrshot::test::run(text_cases);
  std::vector<hdrshot::test::TestCase> desktop_cases{
      {"desktop HWND: last pixel, captured drag, history and keys",
       [] { desktop_input_replay(false); }},
      {"desktop HWND: negative captured coordinates and keys",
       [] { desktop_input_replay(true); }},
  };
  desktop_cases.insert(desktop_cases.end(), text_cases.begin(), text_cases.end());
  if (desktop_replay) return hdrshot::test::run(desktop_cases);
  std::vector<hdrshot::test::TestCase> cases{
      {"native capture: self ownership, transfer, release and cancellation",
       native_capture_ownership_notifications},
      {"two native overlays: candidate click, toolbar, Enter",
       [=] { two_top_level_native_overlay_session(false, message_replay); }},
      {"two native overlays: cross-window drag selection",
       [=] { two_top_level_native_overlay_session(true, message_replay); }},
  };
  if (message_replay) {
    cases.insert(cases.end(), desktop_cases.begin(), desktop_cases.end());
    cases.emplace_back("message replay: click inactive sibling overlay", [] {
      two_top_level_native_overlay_session(false, true, true);
    });
    cases.emplace_back(
        "message replay: capture cancellation and recovery click",
        [] { two_top_level_native_overlay_session(false, true, false, true); });
  }
  if (!message_replay) {
    cases.emplace_back("real SendInput: click inactive sibling overlay", [] {
      two_top_level_native_overlay_session(false, false, true);
    });
  }
  return hdrshot::test::run(cases);
}

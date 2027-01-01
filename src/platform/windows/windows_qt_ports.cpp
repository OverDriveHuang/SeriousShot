#include "platform/windows/windows_qt_ports.hpp"
#include "platform/windows/windows_hotkey_binding.hpp"
#include "platform/windows/windows_overlay_input.hpp"
#include "ui/qt/toolbar_style.hpp"
#include <windows.h>
#include <shlobj.h>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include "platform/windows/windows_exit_coordinator.hpp"
#include <QKeyEvent>
#include <QImage>
#include <QMouseEvent>
#include <QPixmap>
#include <QPointer>
#include <QRegion>
#include <QScreen>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>
#include <QWindow>
#include <QTimer>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <sstream>

namespace hdrshot {
namespace {
// These controls must not take focus when they appear or follow the user.
// Unlike the passive timer and the stop button, keyboard activation remains
// possible. Native mouse activation is independent of keyboard navigation.
class RecordingControlInput final : public QObject, QAbstractNativeEventFilter {
 public:
  RecordingControlInput(QWidget& widget, bool audio) : QObject(&widget), window_(&widget), audio_(audio) {
    widget.installEventFilter(this);
    QCoreApplication::instance()->installNativeEventFilter(this);
    if (audio_) shape();
  }
  ~RecordingControlInput() override {
    if (auto* app = QCoreApplication::instance()) app->removeNativeEventFilter(this);
  }

 private:
  bool nativeEventFilter(const QByteArray&, void* message, qintptr* result) override {
    const auto& msg = *static_cast<MSG*>(message);
    if (msg.message != WM_MOUSEACTIVATE || !result || !window_ || !msg.hwnd ||
        msg.hwnd != reinterpret_cast<HWND>(window_->internalWinId())) return false;
    *result = MA_NOACTIVATE;
    return true;
  }

  bool eventFilter(QObject*, QEvent* event) override {
    if (audio_ && window_ && (event->type() == QEvent::WinIdChange || event->type() == QEvent::Show ||
                             event->type() == QEvent::DevicePixelRatioChange)) shape();
    return false;
  }

  void shape() const {
    const auto hwnd = reinterpret_cast<HWND>(window_->internalWinId());
    if (!hwnd) return;
    // Rounding both edges independently matters at 125% and 150%. The gap
    // must be outside the native region, including for other processes.
    constexpr int size = toolbar_style::button_size;
    constexpr int right = size + toolbar_style::spacing;
    const auto scale = window_->devicePixelRatioF();
    const int side = qRound(size * scale);
    const auto region = CreateRectRgn(0, 0, side, side);
    const auto second = CreateRectRgn(qRound(right * scale), 0, qRound((right + size) * scale), side);
    const bool shaped = region && second && CombineRgn(region, region, second, RGN_OR) == COMPLEXREGION &&
                        SetWindowRgn(hwnd, region, FALSE);
    if (second) DeleteObject(second);
    if (!shaped) {
      if (region) DeleteObject(region);
      window_->setMask(QRegion(0, 0, size, size) | QRegion(right, 0, size, size));
    }
  }

  QPointer<QWidget> window_;
  bool audio_;
};

void prepare_control(QWidget& window, bool audio) {
  window.setAttribute(Qt::WA_ShowWithoutActivating);
  window.setAttribute(Qt::WA_TransparentForMouseEvents, false);
  window.setWindowFlag(Qt::WindowDoesNotAcceptFocus, false);
  window.setWindowFlag(Qt::WindowTransparentForInput, false);
  constexpr auto prepared = "windowsRecordingControlPrepared";
  if (window.property(prepared).toBool()) return;
  window.setProperty(prepared, true);
  new RecordingControlInput(window, audio);
}
}  // namespace

void WindowsQtWindowActivation::prepare_recording_audio(QWidget& window) { prepare_control(window, true); }
void WindowsQtWindowActivation::prepare_cast_window(QWidget& window) { prepare_control(window, false); }

void WindowsQtWindowActivation::activate(QWidget& window) {
  window.showNormal();
  const auto hwnd=reinterpret_cast<HWND>(window.winId());
  // STARTUPINFO/SW_HIDE can override the first ShowWindow call while Qt already
  // considers its widget visible. Reconcile the actual HWND on every reopen.
  if(!IsWindowVisible(hwnd)) ShowWindow(hwnd,SW_SHOW);
  if(IsIconic(hwnd)) ShowWindow(hwnd,SW_RESTORE);
  window.raise();
  window.activateWindow();
}
namespace {
Error port_error(const char* module,const char* reason,ErrorCode code=ErrorCode::invalid_input) {
  return {code,module,Retryability::after_user_action,{{"reason",reason}}};
}
Error file_error(DWORD code) {
  const auto type=code==ERROR_FILE_EXISTS || code==ERROR_ALREADY_EXISTS ? ErrorCode::path_already_exists :
      (code==ERROR_DISK_FULL || code==ERROR_HANDLE_DISK_FULL ? ErrorCode::storage_full : ErrorCode::path_not_writable);
  return {type,"WindowsFileStore",Retryability::after_user_action,{{"win32",std::to_string(code)}}};
}
std::wstring wide(const std::string& value) { return QString::fromUtf8(value).toStdWString(); }
class WindowsAtomicSink final : public AtomicFileSink {
 public:
  WindowsAtomicSink(HANDLE handle,std::wstring pending,std::string path,bool overwrite)
      :handle_(handle),pending_(std::move(pending)),path_(std::move(path)),overwrite_(overwrite){}
  ~WindowsAtomicSink() override { abort(); }
  Result<std::size_t,Error> write(std::span<const std::uint8_t> bytes) override {
    if(handle_==INVALID_HANDLE_VALUE) return Result<std::size_t,Error>::failure(file_error(ERROR_INVALID_HANDLE));
    if(bytes.empty()) return Result<std::size_t,Error>::success(0);
    const DWORD requested=static_cast<DWORD>(std::min<std::size_t>(bytes.size(),std::numeric_limits<DWORD>::max()));
    DWORD written=0;
    if(!WriteFile(handle_,bytes.data(),requested,&written,nullptr) || written==0) return Result<std::size_t,Error>::failure(file_error(GetLastError()));
    bytes_+=written;
    return Result<std::size_t,Error>::success(written);
  }
  Result<FileReceipt,Error> commit() override {
    if(handle_==INVALID_HANDLE_VALUE || bytes_==0) return Result<FileReceipt,Error>::failure(file_error(ERROR_INVALID_HANDLE));
    if(!FlushFileBuffers(handle_)) { auto e=file_error(GetLastError()); abort(); return Result<FileReceipt,Error>::failure(e); }
    CloseHandle(handle_); handle_=INVALID_HANDLE_VALUE;
    if(!MoveFileExW(pending_.c_str(),wide(path_).c_str(),MOVEFILE_WRITE_THROUGH | (overwrite_?MOVEFILE_REPLACE_EXISTING:0))) {
      auto e=file_error(GetLastError()); abort(); return Result<FileReceipt,Error>::failure(e);
    }
    pending_.clear();
    return Result<FileReceipt,Error>::success({path_,bytes_});
  }
  void abort() noexcept override {
    if(handle_!=INVALID_HANDLE_VALUE) { CloseHandle(handle_); handle_=INVALID_HANDLE_VALUE; }
    if(!pending_.empty()) { DeleteFileW(pending_.c_str()); pending_.clear(); }
  }
 private:
  HANDLE handle_{INVALID_HANDLE_VALUE};
  std::wstring pending_;
  std::string path_;
  bool overwrite_{};
  std::size_t bytes_{};
};
}
Result<QKeySequence,Error> WindowsQtInputPlatformAdapter::display_global_hotkey(const std::string& hotkey) const {
  Qt::KeyboardModifiers mods{}; Qt::Key key=Qt::Key_unknown;
  std::stringstream stream(hotkey); std::string token;
  while(std::getline(stream,token,'+')) {
    if(token=="Control") mods|=Qt::ControlModifier;
    else if(token=="Alt") mods|=Qt::AltModifier;
    else if(token=="Shift") mods|=Qt::ShiftModifier;
    else if(token=="Windows") mods|=Qt::MetaModifier;
    else if(token.size()==1 && key==Qt::Key_unknown &&
        ((token[0]>='A' && token[0]<='Z') || (token[0]>='0' && token[0]<='9'))) key=static_cast<Qt::Key>(token[0]);
    else return Result<QKeySequence,Error>::failure(port_error("WindowsInput","invalid_hotkey"));
  }
  if(mods==Qt::NoModifier || key==Qt::Key_unknown) return Result<QKeySequence,Error>::failure(port_error("WindowsInput","modifier_and_key_required"));
  return Result<QKeySequence,Error>::success(QKeySequence(QKeyCombination(mods,key)));
}
Result<std::string,Error> WindowsQtInputPlatformAdapter::canonical_global_hotkey(const QKeySequence& sequence) const {
  if(sequence.count()!=1) return Result<std::string,Error>::failure(port_error("WindowsInput","one_key_combination_required"));
  const auto combo=sequence[0]; const auto key=combo.key(); const auto mods=combo.keyboardModifiers();
  if(!((key>=Qt::Key_A && key<=Qt::Key_Z) || (key>=Qt::Key_0 && key<=Qt::Key_9)) || mods==Qt::NoModifier)
    return Result<std::string,Error>::failure(port_error("WindowsInput","unsupported_hotkey"));
  std::string result;
  if(mods.testFlag(Qt::MetaModifier)) result+="Windows+";
  if(mods.testFlag(Qt::ControlModifier)) result+="Control+";
  if(mods.testFlag(Qt::AltModifier)) result+="Alt+";
  if(mods.testFlag(Qt::ShiftModifier)) result+="Shift+";
  result+=static_cast<char>(key);
  return Result<std::string,Error>::success(std::move(result));
}
QString WindowsQtInputPlatformAdapter::fixed_shortcut_label(UiCommand command) const {
  switch(command) {
    case UiCommand::cancel_capture:return QStringLiteral("Esc");
    //% "Enter / double-click selection"
    case UiCommand::copy_and_close:return qtTrId("settings.fixed_shortcuts.copy_windows");
    case UiCommand::save_default:return QStringLiteral("Ctrl+S");
    case UiCommand::save_as:return QStringLiteral("Ctrl+Alt+S");
    case UiCommand::undo:return QStringLiteral("Ctrl+Z");
    case UiCommand::redo:return QStringLiteral("Ctrl+Y");
    default:return {};
  }
}
std::optional<UiCommand> WindowsQtInputPlatformAdapter::fixed_overlay_command(const QKeyEvent& event,FocusContext focus,CompletionBindings bindings) const {
  // AltGr+S can produce a printable character instead of the Save As chord.
  if (event.key() == Qt::Key_S && event.modifiers().testFlags(Qt::ControlModifier | Qt::AltModifier) &&
      !event.text().isEmpty() && event.text().front().isPrint() &&
      event.text().compare(QStringLiteral("s"), Qt::CaseInsensitive) != 0)
    return std::nullopt;
  return InputMapper::map(overlay_key(event, focus), bindings);
}
namespace {
thread_local WindowsHotkeyIds thread_hotkey_ids;
}
WindowsGlobalHotkeyPort::WindowsGlobalHotkeyPort() { QCoreApplication::instance()->installNativeEventFilter(this); }
WindowsGlobalHotkeyPort::~WindowsGlobalHotkeyPort() { (void)unregister_hotkey(); QCoreApplication::instance()->removeNativeEventFilter(this); }
void WindowsGlobalHotkeyPort::set_trigger_handler(HotkeyTriggerHandler handler) {
  handler_ = [handler = std::move(handler)](std::uint64_t) { if (handler) handler(); };
}
void WindowsGlobalHotkeyPort::set_timestamped_handler(std::function<void(std::uint64_t)> handler) {
  handler_ = std::move(handler);
}
Result<HotkeyReceipt,Error> WindowsGlobalHotkeyPort::register_hotkey(std::string hotkey) { return replace_hotkey(std::move(hotkey)); }
Result<HotkeyReceipt,Error> WindowsGlobalHotkeyPort::replace_hotkey(std::string hotkey) {
  if(hotkey==current_) return Result<HotkeyReceipt,Error>::success({current_});
  const auto parsed=WindowsQtInputPlatformAdapter{}.display_global_hotkey(hotkey);
  if(!parsed) return Result<HotkeyReceipt,Error>::failure(parsed.error());
  const auto combo=parsed.value()[0]; const auto mods=combo.keyboardModifiers();
  UINT native=MOD_NOREPEAT;
  if(mods.testFlag(Qt::ControlModifier)) native|=MOD_CONTROL;
  if(mods.testFlag(Qt::AltModifier)) native|=MOD_ALT;
  if(mods.testFlag(Qt::ShiftModifier)) native|=MOD_SHIFT;
  if(mods.testFlag(Qt::MetaModifier)) native|=MOD_WIN;
  const int candidate = thread_hotkey_ids.acquire();
  if (!candidate)
    return Result<HotkeyReceipt,Error>::failure(port_error("WindowsHotkey","no_registration_id",ErrorCode::hotkey_conflict));
  const auto registration_tick = GetTickCount64();
  if (!RegisterHotKey(nullptr,candidate,native,static_cast<UINT>(combo.key()))) {
    thread_hotkey_ids.release(candidate);
    return Result<HotkeyReceipt,Error>::failure(port_error("WindowsHotkey","registration_failed",ErrorCode::hotkey_conflict));
  }
  if (active_id_ && !UnregisterHotKey(nullptr, active_id_)) {
    if (UnregisterHotKey(nullptr, candidate)) thread_hotkey_ids.release(candidate);
    return Result<HotkeyReceipt,Error>::failure(port_error("WindowsHotkey","unregistration_failed",ErrorCode::hotkey_conflict));
  }
  if (active_id_) thread_hotkey_ids.release(active_id_);
  active_id_=candidate; current_=std::move(hotkey); registered_at_=registration_tick;
  return Result<HotkeyReceipt,Error>::success({current_});
}
Result<HotkeyReceipt,Error> WindowsGlobalHotkeyPort::unregister_hotkey() {
  if (active_id_) {
    if (!UnregisterHotKey(nullptr, active_id_))
      return Result<HotkeyReceipt,Error>::failure(port_error("WindowsHotkey","unregistration_failed",ErrorCode::hotkey_conflict));
    thread_hotkey_ids.release(active_id_);
  }
  active_id_=0; current_.clear(); return Result<HotkeyReceipt,Error>::success({});
}
bool WindowsGlobalHotkeyPort::nativeEventFilter(const QByteArray&,void* message,qintptr* result) {
  const auto* msg=static_cast<MSG*>(message);
  if (msg->message != WM_HOTKEY || msg->hwnd || !active_id_ ||
      msg->wParam != static_cast<WPARAM>(active_id_)) return false;
  const auto pressed = windows_message_tick(msg->time, GetTickCount64());
  if (pressed && *pressed >= registered_at_ && handler_) handler_(*pressed);
  if (result) *result = 0;
  return true;
}
struct WindowsQtOverlayWindow::NativeInput final : QAbstractNativeEventFilter {
  QPointer<QWidget> host;
  QPointer<QWidget> grabbed;
  QPointer<QWidget> hovered;
  std::function<void()> interrupted;
  std::function<bool()> text_focus_guard;
  bool preserve_text_focus() const { return text_focus_guard && text_focus_guard(); }
  bool nativeEventFilter(const QByteArray&, void* message, qintptr* result) override {
    const auto& msg = *static_cast<MSG*>(message);
    if (msg.message != WM_MOUSEACTIVATE || !result || !host || !msg.hwnd ||
        msg.hwnd != reinterpret_cast<HWND>(host->internalWinId()) || !preserve_text_focus())
      return false;
    // Deliver the click, but let the editor resolve its composition first.
    *result = MA_NOACTIVATE;
    return true;
  }
  bool releasing_capture{};
  bool tracking_leave{};
  HCURSOR custom_cursor{};
  qint64 custom_key{};
  ~NativeInput() override {
    if (auto* app = QCoreApplication::instance()) app->removeNativeEventFilter(this);
    if(custom_cursor) DestroyCursor(custom_cursor);
  }
  struct MouseHit {
    QWidget *target;
    QPointF local;
    bool inside;
  };
  MouseHit mouse_hit(HWND hwnd, POINT point) const {
    const auto scale = host->devicePixelRatioF();
    const QPointF local(point.x / scale, point.y / scale);
    RECT bounds{};
    const bool inside = GetClientRect(hwnd, &bounds) && PtInRect(&bounds, point);
    return {windows_overlay_input_target(*host, grabbed.data(), local, inside), local, inside};
  }
  void track_leave(HWND hwnd) {
    if (tracking_leave) return;
    TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
    tracking_leave = TrackMouseEvent(&tracking) != FALSE;
  }
  void leave_if_outside(HWND hwnd) {
    POINT point{};
    RECT bounds{};
    if (!hovered || !GetCursorPos(&point) || !GetWindowRect(hwnd, &bounds) ||
        PtInRect(&bounds, point)) return;
    // The HDR underlay and its Qt controls form one logical window. Crossing
    // their alpha boundary is not leaving the overlay or losing input focus.
    auto target = hovered;
    hovered = nullptr;
    while (target) {
      const bool is_host = target == host;
      const QPointer<QWidget> parent = target->parentWidget();
      QEvent leave(QEvent::Leave);
      QApplication::sendEvent(target, &leave);
      if (is_host) break;
      target = parent;
    }
  }
  void update_cursor(QWidget* target) {
    const auto* override_cursor=QApplication::overrideCursor();
    const auto& cursor=override_cursor ? *override_cursor : target->cursor();
    const auto shape=cursor.shape();
    if(shape==Qt::BitmapCursor && !cursor.pixmap().isNull()) {
      const auto pixmap=cursor.pixmap();
      if(!custom_cursor || custom_key!=pixmap.cacheKey()) {
        const auto bitmap=pixmap.toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
        BITMAPV5HEADER header{};header.bV5Size=sizeof(header);
        header.bV5Width=bitmap.width();header.bV5Height=-bitmap.height();
        header.bV5Planes=1;header.bV5BitCount=32;header.bV5Compression=BI_BITFIELDS;
        header.bV5RedMask=0x00FF0000;header.bV5GreenMask=0x0000FF00;
        header.bV5BlueMask=0x000000FF;header.bV5AlphaMask=0xFF000000;
        void* bits=nullptr;
        HDC dc=GetDC(nullptr);
        HBITMAP color=CreateDIBSection(dc,reinterpret_cast<BITMAPINFO*>(&header),DIB_RGB_COLORS,&bits,nullptr,0);
        ReleaseDC(nullptr,dc);
        HBITMAP mask=CreateBitmap(bitmap.width(),bitmap.height(),1,1,nullptr);
        if(color && mask && bits) {
          for(int y=0;y<bitmap.height();++y)
            std::memcpy(static_cast<std::byte*>(bits)+y*bitmap.width()*4,bitmap.constScanLine(y),bitmap.width()*4);
          ICONINFO icon{};icon.fIcon=FALSE;icon.xHotspot=cursor.hotSpot().x();
          icon.yHotspot=cursor.hotSpot().y();icon.hbmMask=mask;icon.hbmColor=color;
          if(auto created=CreateIconIndirect(&icon)) {
            if(custom_cursor) DestroyCursor(custom_cursor);
            custom_cursor=created;custom_key=pixmap.cacheKey();
          }
        }
        if(color) DeleteObject(color);
        if(mask) DeleteObject(mask);
      }
      if(custom_cursor) {SetCursor(custom_cursor);return;}
    }
    LPCWSTR resource=IDC_ARROW;
    switch(shape) {
      case Qt::CrossCursor: resource=IDC_CROSS;break;
      case Qt::IBeamCursor: resource=IDC_IBEAM;break;
      case Qt::SizeVerCursor: resource=IDC_SIZENS;break;
      case Qt::SizeHorCursor: resource=IDC_SIZEWE;break;
      case Qt::SizeFDiagCursor: resource=IDC_SIZENWSE;break;
      case Qt::SizeBDiagCursor: resource=IDC_SIZENESW;break;
      case Qt::SizeAllCursor: case Qt::OpenHandCursor: case Qt::ClosedHandCursor: resource=IDC_SIZEALL;break;
      case Qt::PointingHandCursor: resource=IDC_HAND;break;
      case Qt::ForbiddenCursor: resource=IDC_NO;break;
      case Qt::WaitCursor: resource=IDC_WAIT;break;
      case Qt::BusyCursor: resource=IDC_APPSTARTING;break;
      case Qt::WhatsThisCursor: resource=IDC_HELP;break;
      case Qt::BlankCursor: SetCursor(nullptr);return;
      default: break;
    }
    SetCursor(LoadCursorW(nullptr,resource));
  }
  static LRESULT CALLBACK procedure(HWND hwnd,UINT message,WPARAM wparam,LPARAM lparam) {
    if(message==WM_NCCREATE) {
      const auto* create=reinterpret_cast<CREATESTRUCTW*>(lparam);
      SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self=reinterpret_cast<NativeInput*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
    // WS_EX_NOACTIVATE alone does not prevent mouse queue activation. The Qt
    // host owns keyboard focus; activating this raw HWND interrupts its editor.
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (self && message == WM_MOUSELEAVE) {
      self->tracking_leave = false;
      self->leave_if_outside(hwnd);
      return 0;
    }
    if(self && (message==WM_CAPTURECHANGED || message==WM_CANCELMODE)) {
      // Reasserting our own capture emits WM_CAPTURECHANGED too; ownership
      // has not been lost, so preserve the active gesture.
      if(message==WM_CAPTURECHANGED && reinterpret_cast<HWND>(lparam)==hwnd &&
          GetCapture()==hwnd) return 0;
      if(self->grabbed && !self->releasing_capture) {
        self->grabbed=nullptr;
        if(self->interrupted) self->interrupted();
      }
      if(message==WM_CANCELMODE) ReleaseCapture();
      return 0;
    }
    if(self && self->host && message==WM_SETCURSOR && LOWORD(lparam)==HTCLIENT) {
      POINT point{};
      if (GetCursorPos(&point) && ScreenToClient(hwnd, &point))
        self->update_cursor(self->mouse_hit(hwnd, point).target);
      else
        self->update_cursor(self->grabbed ? self->grabbed.data() : self->host.data());
      return TRUE;
    }
    if(self && self->host && (message==WM_MOUSEMOVE || message==WM_LBUTTONDOWN ||
        message==WM_LBUTTONUP || message==WM_LBUTTONDBLCLK || message==WM_RBUTTONDOWN || message==WM_RBUTTONUP)) {
      // Windows skips alpha-zero parts of the Qt layered HWND. The opaque
      // FP16 underlay receives those mouse events and routes them to the same
      // Qt child widgets; it contains no selection/editor policy.
      auto* host=self->host.data();
      POINT point{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
      POINT origin{};
      if (self->grabbed && ClientToScreen(hwnd, &origin)) {
        point.x = windows_overlay_client_coordinate(origin.x, point.x);
        point.y = windows_overlay_client_coordinate(origin.y, point.y);
      }
      const auto [target, local, inside] = self->mouse_hit(hwnd, point);
      self->hovered = target;
      self->track_leave(hwnd);
      const bool down=message==WM_LBUTTONDOWN || message==WM_RBUTTONDOWN || message==WM_LBUTTONDBLCLK;
      const bool up=message==WM_LBUTTONUP || message==WM_RBUTTONUP;
      const auto button=message==WM_MOUSEMOVE ? Qt::NoButton :
          (message==WM_RBUTTONDOWN || message==WM_RBUTTONUP ? Qt::RightButton:Qt::LeftButton);
      Qt::MouseButtons buttons;
      if(wparam&MK_LBUTTON) buttons|=Qt::LeftButton;
      if(wparam&MK_RBUTTON) buttons|=Qt::RightButton;
      Qt::KeyboardModifiers modifiers;
      if(wparam&MK_SHIFT) modifiers|=Qt::ShiftModifier;
      if(wparam&MK_CONTROL) modifiers|=Qt::ControlModifier;
      if(GetKeyState(VK_MENU)&0x8000) modifiers|=Qt::AltModifier;
      if(down) {
        // Complete the sibling HWND activation before the synthetic press;
        // otherwise delayed Qt focus-out events can cancel the new gesture.
        // A draft on either monitor owns keyboard focus until the shared
        // editor accepts the click. Even a brief focus loss can commit an IME.
        if (!self->preserve_text_focus()) {
          const auto host_hwnd = reinterpret_cast<HWND>(host->winId());
          if (GetActiveWindow() != host_hwnd) SetActiveWindow(host_hwnd);
          host->activateWindow();
          target->setFocus(Qt::MouseFocusReason);
        }
        self->grabbed=target;
        SetCapture(hwnd);
      }
      const auto type=message==WM_LBUTTONDBLCLK ? QEvent::MouseButtonDblClick :
          (down ? QEvent::MouseButtonPress : (up ? QEvent::MouseButtonRelease:QEvent::MouseMove));
      const auto target_local = windows_overlay_target_position(*host, *target, local, inside);
      const auto global = QPointF(host->mapToGlobal(QPoint{})) + local;
      // Keep the unrounded host position even when a grabbed child
      // receives a move outside its own bounds and propagates it.
      QMouseEvent event(type, target_local, local, global,
                        button, buttons, modifiers);
      QApplication::sendEvent(target,&event);
      self->update_cursor(target);
      if(up && buttons==Qt::NoButton) {
        self->grabbed=nullptr;self->releasing_capture=true;
        ReleaseCapture();self->releasing_capture=false;
        self->leave_if_outside(hwnd);
      }
      return 0;
    }
    return DefWindowProcW(hwnd,message,wparam,lparam);
  }
};
WindowsQtOverlayWindow::WindowsQtOverlayWindow(WindowsDisplayInfo display)
    :input_(std::make_unique<NativeInput>()),display_(std::move(display)){}
void WindowsQtOverlayWindow::prepare(QWidget& host) {
  // A separate native underlay keeps Qt's SDR backing store from repainting
  // the authoritative HDR image. Qt retains all editor/input business logic.
  host.setAttribute(Qt::WA_TranslucentBackground);
  host.setAttribute(Qt::WA_OpaquePaintEvent,false);
  host_handle_=reinterpret_cast<void*>(host.winId());
  input_->host=&host;
  QCoreApplication::instance()->installNativeEventFilter(input_.get());
  WNDCLASSW klass{};klass.hInstance=GetModuleHandleW(nullptr);klass.lpfnWndProc=NativeInput::procedure;
  klass.lpszClassName=L"SeriousShotHdrUnderlay";klass.style=CS_DBLCLKS;klass.hCursor=LoadCursorW(nullptr,IDC_ARROW);
  RegisterClassW(&klass);
  surface_=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_NOREDIRECTIONBITMAP,
      klass.lpszClassName,L"SeriousShot HDR surface",WS_POPUP,display_.physical_x,display_.physical_y,
      display_.snapshot.capture_size_px.width,display_.snapshot.capture_size_px.height,
      nullptr,nullptr,GetModuleHandleW(nullptr),input_.get());
  if(!surface_) {
    const auto code=GetLastError();
    preparation_error_=Error{ErrorCode::presenter_failed,"WindowsQtOverlayWindow",Retryability::after_recreate,
        {{"api","CreateWindowExW"},{"reason","underlay_window"},{"win32",std::to_string(code)}}};
    return;
  }
  SetWindowLongPtrW(static_cast<HWND>(host_handle_),GWLP_HWNDPARENT,reinterpret_cast<LONG_PTR>(surface_));
  SetWindowDisplayAffinity(static_cast<HWND>(surface_),WDA_EXCLUDEFROMCAPTURE);
  SetWindowDisplayAffinity(static_cast<HWND>(host_handle_),WDA_EXCLUDEFROMCAPTURE);
  WNDCLASSW card{};card.hInstance=GetModuleHandleW(nullptr);
  card.lpszClassName=L"SeriousShotMagnifierCard";
  card.lpfnWndProc=[](HWND hwnd,UINT message,WPARAM w,LPARAM l)->LRESULT {
    if(message==WM_NCHITTEST) return HTTRANSPARENT;
    if(message==WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd,message,w,l);
  };
  RegisterClassW(&card);
  magnifier_=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST|
      WS_EX_NOREDIRECTIONBITMAP|WS_EX_TRANSPARENT,card.lpszClassName,L"SeriousShot magnifier",
      WS_POPUP,display_.physical_x,display_.physical_y,1,1,
      static_cast<HWND>(host_handle_),nullptr,GetModuleHandleW(nullptr),nullptr);
  if(!magnifier_) {
    const auto code=GetLastError();
    preparation_error_=Error{ErrorCode::presenter_failed,"WindowsQtOverlayWindow",Retryability::after_recreate,
        {{"api","CreateWindowExW"},{"reason","magnifier_window"},{"win32",std::to_string(code)}}};
    return;
  }
  SetWindowDisplayAffinity(static_cast<HWND>(magnifier_),WDA_EXCLUDEFROMCAPTURE);
  host.installEventFilter(this);
  configure(host,false);
}
void WindowsQtOverlayWindow::configure(QWidget& host,bool order_front) {
  if(!surface_) return;
  SetWindowPos(static_cast<HWND>(surface_),HWND_TOPMOST,display_.physical_x,display_.physical_y,
      display_.snapshot.capture_size_px.width,display_.snapshot.capture_size_px.height,
      SWP_NOACTIVATE | (order_front?SWP_SHOWWINDOW:0));
  if(order_front) {
    presented_=true;
    host.show();
    SetWindowPos(static_cast<HWND>(host_handle_),HWND_TOPMOST,display_.physical_x,display_.physical_y,
        display_.snapshot.capture_size_px.width,display_.snapshot.capture_size_px.height,SWP_SHOWWINDOW);
    host.raise(); host.activateWindow(); SetForegroundWindow(static_cast<HWND>(host_handle_));
  }
}
void WindowsQtOverlayWindow::resize(QWidget&) {}
WindowsQtOverlayWindow::~WindowsQtOverlayWindow() {
  if(magnifier_) DestroyWindow(static_cast<HWND>(magnifier_));
  if(surface_) DestroyWindow(static_cast<HWND>(surface_));
}
void WindowsQtOverlayWindow::move_magnifier(QWidget& host,const QRect& rect) {
  if(!magnifier_) return;
  const auto scale=host.devicePixelRatioF();
  const QRect physical(display_.physical_x+qRound(rect.x()*scale),display_.physical_y+qRound(rect.y()*scale),
      qRound(rect.width()*scale),qRound(rect.height()*scale));
  if(physical==magnifier_rect_) return;
  magnifier_rect_=physical;
  SetWindowPos(static_cast<HWND>(magnifier_),HWND_TOPMOST,
      physical.x(),physical.y(),physical.width(),physical.height(),SWP_NOACTIVATE);
}
void WindowsQtOverlayWindow::show_magnifier() {
  if(magnifier_ && input_->host && input_->host->isVisible() && !system_dialog_active_ &&
      !IsWindowVisible(static_cast<HWND>(magnifier_)))
    SetWindowPos(static_cast<HWND>(magnifier_),HWND_TOPMOST,0,0,0,0,
        SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
}
void WindowsQtOverlayWindow::hide_magnifier() {
  if(magnifier_) ShowWindow(static_cast<HWND>(magnifier_),SW_HIDE);
}
bool WindowsQtOverlayWindow::eventFilter(QObject*,QEvent* event) {
  if(event->type()==QEvent::Hide) {
    hide_magnifier();
    if(surface_) ShowWindow(static_cast<HWND>(surface_),SW_HIDE);
  }
  if(event->type()==QEvent::WindowDeactivate && presented_ && !system_dialog_active_) {
    const QPointer<WindowsQtOverlayWindow> guard(this);
    QTimer::singleShot(0,input_->host,[guard] {
      if(!guard || !guard->presented_ || guard->system_dialog_active_ ||
         !guard->input_->host || !guard->input_->host->isVisible() ||
         QApplication::activePopupWidget() || QApplication::activeModalWidget()) return;
      for(auto* top:QApplication::topLevelWidgets())
        if(top->isVisible() && top->property("seriousshotCaptureOverlay").toBool() && top->isActiveWindow()) return;
      if(guard->input_interrupted_) guard->input_interrupted_();
    });
  }
  return false;
}
void WindowsQtOverlayWindow::set_system_dialog_active(QWidget& host,bool active,bool restore_focus) {
  if(!surface_) return;
  system_dialog_active_=active;
  if(active) hide_magnifier();
  SetWindowPos(static_cast<HWND>(surface_),active?HWND_NOTOPMOST:HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
  SetWindowPos(static_cast<HWND>(host_handle_),active?HWND_NOTOPMOST:HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
  if(restore_focus) { host.raise(); host.activateWindow(); SetForegroundWindow(static_cast<HWND>(host_handle_)); }
}
void WindowsQtOverlayWindow::set_input_interrupted(std::function<void()> callback) {
  input_interrupted_=std::move(callback);
  if(input_) input_->interrupted=input_interrupted_;
}
void WindowsQtOverlayWindow::set_text_focus_guard(std::function<bool()> guard) {
  input_->text_focus_guard=std::move(guard);
}
void WindowsQtOverlayWindow::refresh_canvas_cursor(QWidget& editor) {
  // A stationary pointer over the HDR underlay gets no new WM_SETCURSOR
  // when a modifier changes the cursor of its transparent Qt canvas.
  const auto hwnd = static_cast<HWND>(surface_);
  POINT point{};
  if (hwnd && input_->hovered == &editor && GetCursorPos(&point) &&
      WindowFromPoint(point) == hwnd && ScreenToClient(hwnd, &point) &&
      input_->mouse_hit(hwnd, point).target == &editor)
    input_->update_cursor(&editor);
}
void WindowsQtOverlayWindow::restore_input_focus(QWidget& host) {
  if(!host.isVisible() || system_dialog_active_) return;
  SetForegroundWindow(static_cast<HWND>(host_handle_));
  host.activateWindow();host.setFocus(Qt::MouseFocusReason);
}
Result<bool,Error> WindowsFileStorePort::prepare_directory(const std::string& folder) {
  if(folder.empty()) return Result<bool,Error>::failure(file_error(ERROR_PATH_NOT_FOUND));
  std::error_code ec;
  const auto path=std::filesystem::u8path(folder);
  std::filesystem::create_directories(path,ec);
  if(ec || !std::filesystem::is_directory(path,ec)) return Result<bool,Error>::failure(file_error(ERROR_PATH_NOT_FOUND));
  return Result<bool,Error>::success(true);
}
Result<std::unique_ptr<AtomicFileSink>,Error> WindowsFileStorePort::open_atomic(const OpenAtomicFileRequest& request) {
  if(request.exact_path.empty()) return Result<std::unique_ptr<AtomicFileSink>,Error>::failure(file_error(ERROR_PATH_NOT_FOUND));
  const auto pending=wide(request.exact_path)+L"."+QUuid::createUuid().toString(QUuid::Id128).toStdWString()+L".pending";
  const auto handle=CreateFileW(pending.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(handle==INVALID_HANDLE_VALUE) return Result<std::unique_ptr<AtomicFileSink>,Error>::failure(file_error(GetLastError()));
  return Result<std::unique_ptr<AtomicFileSink>,Error>::success(std::make_unique<WindowsAtomicSink>(handle,pending,request.exact_path,request.overwrite));
}
Result<FileReceipt,Error> WindowsFileStorePort::write(const WriteFileRequest& request) {
  if(request.bytes.empty()) return Result<FileReceipt,Error>::failure(file_error(ERROR_INVALID_DATA));
  auto sink=open_atomic({request.exact_path,request.overwrite});
  if(!sink) return Result<FileReceipt,Error>::failure(sink.error());
  auto remaining=request.bytes;
  while(!remaining.empty()) {
    const auto written=sink.value()->write(remaining);
    if(!written) return Result<FileReceipt,Error>::failure(written.error());
    remaining=remaining.subspan(written.value());
  }
  return sink.value()->commit();
}
WindowsClipboardPort::WindowsClipboardPort(std::string cache_directory)
    :cache_directory_(std::move(cache_directory)) {}
WindowsClipboardPort::~WindowsClipboardPort() { if(owner_) DestroyWindow(static_cast<HWND>(owner_)); }
Result<ClipboardReceipt,Error> WindowsClipboardPort::write(const ClipboardWriteRequest& request) {
  const bool png=std::find(request.mime_types.begin(),request.mime_types.end(),"image/png")!=request.mime_types.end();
  const bool jpeg=std::find(request.mime_types.begin(),request.mime_types.end(),"image/jpeg")!=request.mime_types.end();
  if(request.bytes.empty() || png==jpeg) return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard","unsupported_mime",ErrorCode::unsupported_encoding));
  if(!owner_) owner_=CreateWindowExW(0,L"STATIC",L"SeriousShot Clipboard",0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
  if(!owner_) return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard","owner_failed",ErrorCode::clipboard_rejected));
  // File-aware consumers receive the same encoded original as image-aware
  // consumers. Never decode/re-encode pixels or publish an SDR bitmap here.
  // Each clipboard file is immutable and survives app exit / later copies:
  // clipboard history and consumers may still reference an earlier file.
  const auto root=cache_directory_.empty()
      ? QStandardPaths::writableLocation(QStandardPaths::CacheLocation)+QStringLiteral("/clipboard")
      : QString::fromStdString(cache_directory_);
  if(!QDir().mkpath(root)) return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard","cache_directory_failed",ErrorCode::clipboard_rejected));
  const auto path=QDir(root).absoluteFilePath(QStringLiteral("SeriousShot_")+
      QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss_"))+
      QUuid::createUuid().toString(QUuid::WithoutBraces)+(png?QStringLiteral(".png"):QStringLiteral(".jpg")));
  QSaveFile file(path);
  if(request.bytes.size()>static_cast<std::size_t>(std::numeric_limits<qint64>::max()) ||
      !file.open(QIODevice::WriteOnly) ||
      file.write(reinterpret_cast<const char*>(request.bytes.data()),static_cast<qint64>(request.bytes.size()))!=static_cast<qint64>(request.bytes.size()) || !file.commit())
    return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard","cache_write_failed",ErrorCode::clipboard_rejected));
  const auto failure=[&](const char* reason) {
    QFile::remove(path);
    return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard",reason,ErrorCode::clipboard_rejected));
  };
  auto native_path=QDir::toNativeSeparators(path).toStdWString();
  native_path.append(2,L'\0');
  DROPFILES header{};header.pFiles=sizeof(header);header.fWide=TRUE;
  std::vector<std::uint8_t> drop(sizeof(header)+native_path.size()*sizeof(wchar_t));
  std::memcpy(drop.data(),&header,sizeof(header));
  std::memcpy(drop.data()+sizeof(header),native_path.data(),native_path.size()*sizeof(wchar_t));
  const auto allocate=[](const void* bytes,std::size_t length) {
    std::unique_ptr<void,decltype(&GlobalFree)> memory(GlobalAlloc(GMEM_MOVEABLE,length),&GlobalFree);
    if(memory) {
      if(auto* data=GlobalLock(memory.get())) {
        std::memcpy(data,bytes,length);GlobalUnlock(memory.get());
      } else memory.reset();
    }
    return memory;
  };
  const auto format=RegisterClipboardFormatW(png?L"PNG":L"JFIF");
  const auto effect_format=RegisterClipboardFormatW(L"Preferred DropEffect");
  const DWORD effect=DROPEFFECT_COPY;
  auto original=allocate(request.bytes.data(),request.bytes.size());
  auto file_drop=allocate(drop.data(),drop.size());
  auto copy_effect=allocate(&effect,sizeof(effect));
  if(!format || !effect_format || !original || !file_drop || !copy_effect) return failure("allocation_failed");
  if(!OpenClipboard(static_cast<HWND>(owner_))) return failure("busy");
  bool published=EmptyClipboard() && SetClipboardData(format,original.get())!=nullptr;
  bool file_published=false;
  if(published) {
    (void)original.release();
    file_published=SetClipboardData(CF_HDROP,file_drop.get())!=nullptr;
    published=file_published;
    if(file_published) {
      (void)file_drop.release();
      published=SetClipboardData(effect_format,copy_effect.get())!=nullptr;
      if(published) (void)copy_effect.release();
    }
  }
  CloseClipboard();
  if(!published) {
    if(!file_published) return failure("publish_failed");
    // CF_HDROP already references the file: do not invalidate it on a later failure.
    return Result<ClipboardReceipt,Error>::failure(port_error("WindowsClipboard","copy_effect_failed",ErrorCode::clipboard_rejected));
  }
  return Result<ClipboardReceipt,Error>::success({request.bytes.size(),{png?"image/png":"image/jpeg","text/uri-list"}});
}
WindowsFileDialogPort::WindowsFileDialogPort(WindowsExitCoordinator *exit):exit_(exit) {}
Result<ChooseSavePathOutcome,Error> WindowsFileDialogPort::choose_save_path(const ChooseSavePathRequest& request) {
  if(exit_ && !exit_->accepting_work())
    return Result<ChooseSavePathOutcome,Error>::success(UserCancelled{});
  const QPointer<QWidget> owner=QApplication::activeWindow();
  // A synchronous stack dialog must never be a QObject child of an editor:
  // closing one window or destroying its controller may delete that editor
  // inside exec(). Use native transient ownership only; it owns no C++ object.
  //% "Save Screenshot"
  QFileDialog dialog(nullptr,qtTrId("capture.save_dialog.title"),QString::fromUtf8(request.initial_folder));
  dialog.setObjectName(QStringLiteral("windowsSaveDialog"));
  if(owner) {
    (void)dialog.winId();
    if(owner->windowHandle()) dialog.windowHandle()->setTransientParent(owner->windowHandle());
    QObject::connect(owner,&QObject::destroyed,&dialog,&QDialog::reject);
  }
  auto call=exit_?std::optional<WindowsExitCoordinator::Call>(exit_->enter_dialog(dialog)):std::nullopt;
  dialog.setAcceptMode(QFileDialog::AcceptSave);
  const bool png=request.save_format==SaveFormat::png_display_p3_dual_range;
  dialog.setNameFilter(png?
      //% "PNG image (*.png)"
      qtTrId("capture.save_dialog.png_filter"):
      //% "JPEG image (*.jpg)"
      qtTrId("capture.save_dialog.jpeg_filter"));
  dialog.setDefaultSuffix(png?QStringLiteral("png"):QStringLiteral("jpg"));
  dialog.selectFile(QString::fromUtf8(request.suggested_name));
  if(dialog.exec()!=QDialog::Accepted || dialog.selectedFiles().isEmpty()) return Result<ChooseSavePathOutcome,Error>::success(UserCancelled{});
  return Result<ChooseSavePathOutcome,Error>::success(ChosenPath{dialog.selectedFiles().front().toUtf8().toStdString()});
}
LocalDateTime WindowsClockPort::now_local() const {
  const auto now=QDateTime::currentDateTime(); const auto d=now.date(); const auto t=now.time();
  return {d.year(),static_cast<std::uint8_t>(d.month()),static_cast<std::uint8_t>(d.day()),
      static_cast<std::uint8_t>(t.hour()),static_cast<std::uint8_t>(t.minute()),static_cast<std::uint8_t>(t.second()),static_cast<std::int16_t>(now.offsetFromUtc()/60)};
}
}  // namespace hdrshot

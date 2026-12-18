#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_capture.hpp"

#include <QEvent>
#include <QLibrary>
#include <QPointer>
#include <QTimer>
#include <QWidget>
#include <array>
#include <windows.h>
#include <wtsapi32.h>

namespace hdrshot {
namespace {
constexpr auto window_count = static_cast<std::size_t>(RecordingWindowRole::count);

HWND handle(QWidget& widget) {
  return reinterpret_cast<HWND>(widget.internalWinId());
}

bool set_exclusion(QWidget& widget, bool excluded) {
  // Before Windows 10 2004 this value produces a black rectangle in the capture.
  if (excluded && windows_build_number() < 19041) return false;
  const auto hwnd = handle(widget);
  const DWORD expected = excluded ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
  if (!widget.isWindow() || !hwnd || !SetWindowDisplayAffinity(hwnd, expected)) return false;
  DWORD actual{};
  if (GetWindowDisplayAffinity(hwnd, &actual) && actual == expected) return true;
  if (excluded) SetWindowDisplayAffinity(hwnd, WDA_NONE);
  return false;
}

void apply_handoff_style(QWidget& widget, bool enabled, LONG_PTR original = 0) {
  if (const auto hwnd = handle(widget)) {
    constexpr LONG_PTR mask = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    const auto style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (style & ~mask) | (enabled ? mask : original & mask));
  }
}
}  // namespace

struct WindowsRecordingWindows::State final : QObject {
  explicit State(SetExclusion set_exclusion) : affinity(std::move(set_exclusion)) {}

  struct Window {
    QPointer<QWidget> widget;
    DisplayId display;
    HWND protected_handle{};
  };

  SetExclusion affinity;
  std::array<Window, window_count> windows;
  QPointer<QWidget> handoff;
  LONG_PTR handoff_original{};
  SessionId attempt{};
  DisplayId display{};
  RecordingProtectionGeneration next{1};
  std::optional<RecordingProtectionGeneration> active;

  void protect(Window& entry, bool border) {
    if (!entry.widget || !active || entry.display != display) return;
    const auto hwnd = handle(*entry.widget);
    if (entry.protected_handle != hwnd) entry.protected_handle = nullptr;
    // Show and WinIdChange may be delivered together. A failed refresh must
    // not lose ownership of an affinity already applied to this same HWND.
    if (hwnd && !entry.protected_handle && affinity(*entry.widget, true)) entry.protected_handle = hwnd;
    if (border) {
      entry.widget->setProperty(recording_border_lost_property, !entry.protected_handle);
      entry.widget->update();
    }
  }

  bool eventFilter(QObject* object, QEvent* event) override {
    if (event->type() != QEvent::WinIdChange && event->type() != QEvent::Show) return false;
    for (std::size_t i = 0; i < windows.size(); ++i) {
      auto& entry = windows[i];
      if (entry.widget == object && entry.widget->internalWinId())
        protect(entry, i == static_cast<std::size_t>(RecordingWindowRole::border));
    }
    if (handoff == object && handle(*handoff)) {
      if (event->type() == QEvent::WinIdChange)
        handoff_original = GetWindowLongPtrW(handle(*handoff), GWL_EXSTYLE);
      apply_handoff_style(*handoff, true);
    }
    return false;
  }
};

WindowsRecordingWindows::WindowsRecordingWindows() : WindowsRecordingWindows(set_exclusion) {}
WindowsRecordingWindows::WindowsRecordingWindows(SetExclusion set_exclusion)
    : state_(std::make_unique<State>(std::move(set_exclusion))) {}
WindowsRecordingWindows::~WindowsRecordingWindows() {
  if (state_->active) drain_attempt(state_->attempt, *state_->active);
  if (state_->handoff) end_selection_handoff(*state_->handoff);
}

void WindowsRecordingWindows::set_window(RecordingWindowRole role, QWidget* widget, DisplayId display) {
  const auto index = static_cast<std::size_t>(role);
  if (index >= state_->windows.size()) return;
  auto& current = state_->windows[index];
  if (current.widget == widget && current.display == display) return;
  if (current.widget) {
    if (current.protected_handle && current.protected_handle == handle(*current.widget))
      state_->affinity(*current.widget, false);
    if (current.widget != state_->handoff) current.widget->removeEventFilter(state_.get());
  }
  current = {widget, display, nullptr};
  if (widget) {
    widget->installEventFilter(state_.get());
    if (state_->active) {
      widget->winId();
      state_->protect(current, role == RecordingWindowRole::border);
    }
  }
}

void WindowsRecordingWindows::begin_selection_handoff(QWidget& widget) {
  if (state_->handoff == &widget) return;
  if (state_->handoff) end_selection_handoff(*state_->handoff);
  widget.winId();
  state_->handoff_original = GetWindowLongPtrW(handle(widget), GWL_EXSTYLE);
  state_->handoff = &widget;
  widget.installEventFilter(state_.get());
  apply_handoff_style(widget, true);
}

void WindowsRecordingWindows::end_selection_handoff(QWidget& widget) {
  if (state_->handoff != &widget) return;
  apply_handoff_style(widget, false, state_->handoff_original);
  if (state_->windows[static_cast<std::size_t>(RecordingWindowRole::selection)].widget != &widget)
    widget.removeEventFilter(state_.get());
  state_->handoff.clear();
}

bool WindowsRecordingWindows::can_exclude_border() const { return true; }

bool WindowsRecordingWindows::reduced_motion() const {
  BOOL enabled = TRUE;
  return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && !enabled;
}

std::optional<RecordingProtectionGeneration> WindowsRecordingWindows::prepare_attempt(
    SessionId attempt, DisplayId display) {
  if (state_->active) return std::nullopt;
  state_->attempt = attempt;
  state_->display = display;
  state_->active = state_->next++;
  for (std::size_t i = 0; i < state_->windows.size(); ++i) {
    auto& entry = state_->windows[i];
    if (!entry.widget || entry.display != display) continue;
    entry.widget->winId();
    state_->protect(entry, i == static_cast<std::size_t>(RecordingWindowRole::border));
  }
  // Even a failed affinity call must not block recording, or leave the selection
  // handoff waiting forever. Suppress a failed border and keep control input usable.
  return state_->active;
}

void WindowsRecordingWindows::drain_attempt(SessionId attempt, RecordingProtectionGeneration generation) {
  if (this->generation(attempt) != generation) return;
  state_->active.reset();
  for (auto& entry : state_->windows) {
    if (entry.widget && entry.protected_handle && entry.protected_handle == handle(*entry.widget))
      state_->affinity(*entry.widget, false);
    entry.protected_handle = nullptr;
  }
}

std::optional<RecordingProtectionGeneration> WindowsRecordingWindows::generation(SessionId attempt) const {
  return state_->attempt == attempt ? state_->active : std::nullopt;
}

struct WindowsRecordingSystemEvents::State final : QWidget {
  using Register = BOOL (WINAPI*)(HWND, DWORD);
  using Unregister = BOOL (WINAPI*)(HWND);

  State(std::function<void(RecordingClock::time_point)> interrupted, std::function<void(RecordingClock::time_point)> displays_changed)
      : QWidget(nullptr, Qt::Tool | Qt::WindowDoesNotAcceptFocus),
        interrupted(std::move(interrupted)), displays_changed(std::move(displays_changed)) {
    const auto reg = reinterpret_cast<Register>(library.resolve("WTSRegisterSessionNotification"));
    unregister = reinterpret_cast<Unregister>(library.resolve("WTSUnRegisterSessionNotification"));
    if (reg && unregister) registered = reg(reinterpret_cast<HWND>(winId()), NOTIFY_FOR_THIS_SESSION);
    else winId();
  }

  ~State() override { if (registered) unregister(handle(*this)); }

  bool nativeEvent(const QByteArray&, void* native_message, qintptr*) override {
    const auto& message = *static_cast<const MSG*>(native_message);
    if ((message.message == WM_WTSSESSION_CHANGE &&
         (message.wParam == WTS_SESSION_LOCK || message.wParam == WTS_CONSOLE_DISCONNECT ||
          message.wParam == WTS_REMOTE_DISCONNECT || message.wParam == WTS_SESSION_LOGOFF)) ||
        (message.message == WM_POWERBROADCAST && message.wParam == PBT_APMSUSPEND)) {
      const auto at = RecordingClock::now();
      QTimer::singleShot(0, this, [this, at] { interrupted(at); });
    } else if (message.message == WM_DISPLAYCHANGE) {
      const auto at = RecordingClock::now();
      QTimer::singleShot(0, this, [this, at] { displays_changed(at); });
    }
    return false;
  }

  QLibrary library{QStringLiteral("wtsapi32"), this};
  Unregister unregister{};
  bool registered{};
  std::function<void(RecordingClock::time_point)> interrupted;
  std::function<void(RecordingClock::time_point)> displays_changed;
};

WindowsRecordingSystemEvents::WindowsRecordingSystemEvents(
    std::function<void(RecordingClock::time_point)> interrupted, std::function<void(RecordingClock::time_point)> displays_changed)
    : state_(std::make_unique<State>(std::move(interrupted), std::move(displays_changed))) {}
WindowsRecordingSystemEvents::~WindowsRecordingSystemEvents() = default;

}  // namespace hdrshot

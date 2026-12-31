#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_cast_protection.hpp"

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <QDebug>
#include <QEvent>
#include <QLibrary>
#include <QLoggingCategory>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QWidget>
#include <array>
#include <map>
#include <utility>
#include <vector>
#include <windows.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <wtsapi32.h>

namespace hdrshot {
namespace {
constexpr auto window_count = static_cast<std::size_t>(RecordingWindowRole::count);
thread_local unsigned session_observers{};
Q_LOGGING_CATEGORY(cast_windows, "hdrshot.cast.windows.controls", QtWarningMsg)

HWND handle(QWidget& widget) {
  return reinterpret_cast<HWND>(widget.internalWinId());
}

bool own_top_level(HWND hwnd) {
  DWORD pid{};
  return hwnd && GetWindowThreadProcessId(hwnd, &pid) == GetCurrentThreadId() &&
         pid == GetCurrentProcessId() && GetAncestor(hwnd, GA_ROOT) == hwnd;
}

bool write_exclusion(QWidget& widget, bool excluded) {
  // Before Windows 10 2004 this value produces a black rectangle in the capture.
  if (excluded && windows_build_number() < 19041) return false;
  const auto hwnd = handle(widget);
  const DWORD expected = excluded ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
  // Report the write alone. A failed readback does not undo a successful
  // native write, and the fixed window still needs cleanup on withdrawal.
  return widget.isWindow() && hwnd && SetWindowDisplayAffinity(hwnd, expected);
}

void apply_handoff_style(QWidget& widget, bool enabled, LONG_PTR original = 0) {
  if (const auto hwnd = handle(widget)) {
    constexpr LONG_PTR mask = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    const auto style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, (style & ~mask) | (enabled ? mask : original & mask));
  }
}
}  // namespace

struct WindowsRecordingWindows::State final : QObject, QAbstractNativeEventFilter {
  State(SetExclusion set_exclusion, FollowDesktop follow)
      : affinity(std::move(set_exclusion)), follow_desktop(std::move(follow)) {
    QObject::connect(&audit, &QTimer::timeout, this, [this] { audit_windows(); });
    QObject::connect(&desktop_tick, &QTimer::timeout, this, [this] { follow_controls(); });
  }

  struct Window {
    QPointer<QWidget> widget;
    DisplayId display;
    HWND written_handle{};
    bool applying{};
    bool degraded{};
  };

  struct Control {
    CastWindowRegistration ticket;
    QPointer<QWidget> widget;
    std::function<void()> lost;
    QMetaObject::Connection destroyed;
    bool applying{};
    std::optional<bool> excluded;

    HWND hwnd() const { return reinterpret_cast<HWND>(ticket.native_id); }
    bool matches() const {
      return widget && widget->isWindow() && handle(*widget) == hwnd() && own_top_level(hwnd());
    }
  };

  SetExclusion affinity;
  FollowDesktop follow_desktop;
  Microsoft::WRL::ComPtr<IVirtualDesktopManager> desktops;
  QTimer desktop_tick;
  RecordingAudioScope scope{};
  // Qt's presentation counter spans attempts. Retain the high-water mark
  // even if a caller reuses an attempt and audio scope after drain.
  std::uint64_t last_registration{};
  // GUI only. Keep at most one presentation per widget.
  std::map<std::uint64_t, Control> controls;
  std::array<Window, window_count> windows;
  QPointer<QWidget> handoff;
  LONG_PTR handoff_original{};
  SessionId attempt{};
  DisplayId display{};
  RecordingProtectionGeneration next{1};
  std::optional<RecordingProtectionGeneration> active;
  QTimer audit;
  std::function<void()> on_loss;
  bool native_affinity{};
  std::shared_ptr<windows_cast::Protection> guard;
  std::unique_ptr<QWidget> receiver;

  bool prepared() const {
    if (!active || !display.value) return false;
    for (auto role : {RecordingWindowRole::timer, RecordingWindowRole::stop}) {
      const auto& entry = windows[static_cast<std::size_t>(role)];
      if (!entry.widget || entry.display != display) return false;
    }
    return true;
  }

  void lose_protection() {
    if (guard) guard->open = false;
    if (auto notify = std::exchange(on_loss, {})) {
      audit.stop();
      desktop_tick.stop();
      notify();
    }
  }

  bool check_protection() {
    if (!guard) return true;  // ordinary recording keeps best-effort exclusion
    if (!on_loss) return false;
    for (auto role : {RecordingWindowRole::stop, RecordingWindowRole::selection}) {
      const auto& entry = windows[static_cast<std::size_t>(role)];
      if (entry.display == display && !entry.widget) {
        lose_protection();
        return false;
      }
    }
    if (!receiver || handle(*receiver) != guard->notification || !guard->intact()) {
      lose_protection();
      return false;
    }
    return true;
  }

  void retire(const CastWindowRegistration& ticket, bool lost = false) {
    const auto it = controls.find(ticket.generation);
    if (it == controls.end() || it->second.ticket != ticket) return;
    auto entry = std::move(it->second);
    QObject::disconnect(entry.destroyed);
    controls.erase(it);
    if (entry.widget) entry.widget->removeEventFilter(this);
    // Leave the affinity on these dedicated windows until native destruction.
    // Neither a late hide nor an old ticket may unprotect a reused HWND.
    // Release first: the UI can synchronously bind a new ticket or drain.
    if (lost && on_loss && entry.lost) entry.lost();
  }

  Control* find_control(const CastWindowRegistration& ticket) {
    const auto it = controls.find(ticket.generation);
    return it != controls.end() && it->second.ticket == ticket ? &it->second : nullptr;
  }

  bool protect_control(CastWindowRegistration ticket) {
    auto gate = guard;
    auto* entry = find_control(ticket);
    if (!gate || !gate->open || !entry || entry->applying) return false;
    if (!entry->matches()) {
      retire(ticket, true);
      return false;
    }
    if (entry->excluded.value_or(false) && gate->check_overlay(entry->hwnd())) return true;
    entry->applying = true;
    const bool applied = affinity(*entry->widget, true);
    // The native call may have dispatched a handle change, a new ticket or
    // an entire session drain. Never use the old registry node after it.
    if (guard != gate || !(entry = find_control(ticket))) return false;
    entry->applying = false;
    if (!entry->matches()) {
      retire(ticket, true);
      return false;
    }
    const bool verified = applied && gate->check_overlay(entry->hwnd());
    if (std::exchange(entry->excluded, verified) != verified)
      qCDebug(cast_windows) << "control" << int(ticket.role) << "affinity" << applied << "readback" << verified;
    return gate->open && verified;
  }

  void audit_windows() {
    auto gate = guard;
    if (!gate || !check_protection()) return;
    for (std::size_t i = 0; i < windows.size(); ++i) {
      if (gate != guard || !gate->open) return;
      protect(windows[i], i == static_cast<std::size_t>(RecordingWindowRole::border));
    }
    std::vector<CastWindowRegistration> tickets;
    for (const auto& [_, entry] : controls) tickets.push_back(entry.ticket);
    for (const auto& ticket : tickets) {
      if (gate != guard || !gate->open) return;
      protect_control(ticket);
    }
  }

  void follow_controls() {
    if (!active || !check_protection()) return;
    const auto round = active;
    // Shell COM calls can dispatch Qt events. Carry only guarded snapshots
    // across them and revalidate ownership before moving anything.
    struct Target {
      QPointer<QWidget> widget;
      std::optional<CastWindowRegistration> ticket;
    };
    std::vector<Target> targets;
    for (auto role : {RecordingWindowRole::border, RecordingWindowRole::timer, RecordingWindowRole::grip,
                      RecordingWindowRole::stop, RecordingWindowRole::pause, RecordingWindowRole::audio}) {
      const auto& entry = windows[static_cast<std::size_t>(role)];
      if (entry.widget && entry.display == display) targets.push_back({entry.widget, {}});
    }
    for (const auto& [_, entry] : controls)
      if (entry.widget) targets.push_back({entry.widget, entry.ticket});
    for (auto& [target, ticket] : targets) {
      if (active != round || !target || (ticket && !find_control(*ticket))) continue;
      if (follow_desktop) {
        follow_desktop(*target);
      } else if (native_affinity && target->isVisible()) {
        const auto hwnd = handle(*target);
        const auto owned = [&] {
          if (!target || active != round || !target->isVisible() || handle(*target) != hwnd ||
              !own_top_level(hwnd) || !IsWindowVisible(hwnd)) return false;
          if (ticket) return ticket->native_id == target->internalWinId() && find_control(*ticket) != nullptr;
          for (const auto& entry : windows)
            if (entry.widget == target && entry.display == display) return true;
          return false;
        };
        if (!owned()) continue;
        if (!desktops && FAILED(CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_INPROC_SERVER,
                                                 IID_PPV_ARGS(desktops.GetAddressOf())))) return;
        BOOL current{};
        if (!owned() || desktops->IsWindowOnCurrentVirtualDesktop(hwnd, &current) != S_OK || current) continue;
        // Hidden probes have no reliable desktop ID. Use only the desktop
        // membership of a stable foreground window, never its contents.
        const HWND anchor = GetForegroundWindow();
        GUID id{};
        if (!anchor || desktops->GetWindowDesktopId(anchor, &id) != S_OK || IsEqualGUID(id, GUID_NULL) ||
            desktops->IsWindowOnCurrentVirtualDesktop(anchor, &current) != S_OK || !current ||
            GetForegroundWindow() != anchor || !owned() || !check_protection()) continue;
        desktops->MoveWindowToDesktop(hwnd, id);
      }
      if (active != round || !check_protection()) return;
    }
  }

  bool nativeEventFilter(const QByteArray&, void* message, qintptr*) override {
    if (!on_loss) return false;
    const auto& msg = *static_cast<MSG*>(message);
    if ((msg.hwnd == guard->notification && (msg.message == WM_DESTROY || msg.message == WM_NCDESTROY)) ||
        msg.message == WM_DISPLAYCHANGE ||
        (msg.message == WM_POWERBROADCAST && msg.wParam == PBT_APMSUSPEND) ||
        (msg.message == WM_WTSSESSION_CHANGE &&
         (msg.wParam == WTS_SESSION_LOCK || msg.wParam == WTS_CONSOLE_DISCONNECT ||
          msg.wParam == WTS_REMOTE_DISCONNECT || msg.wParam == WTS_SESSION_LOGOFF)))
      lose_protection();
    return false;
  }

  void protect(Window& entry, bool border) {
    if (!entry.widget || !active || entry.display != display || entry.applying) return;
    const auto widget = entry.widget;
    const auto hwnd = handle(*widget);
    if (entry.written_handle != hwnd) entry.written_handle = nullptr;
    const auto round = active;
    const auto gate = guard;
    bool verified = entry.written_handle && (!gate || gate->check_overlay(hwnd));
    if (hwnd && !verified) {
      entry.applying = true;
      const bool applied = affinity(*widget, true);
      if (active != round || entry.widget != widget) return;
      entry.applying = false;
      if (!widget || handle(*widget) != hwnd) return;
      // Bind the write to this generation and HWND before verification.
      // During a cast the GUI retries failures until withdrawal or drain.
      if (applied) entry.written_handle = hwnd;
      verified = applied && (gate ? gate->check_overlay(hwnd)
                                  : !native_affinity || windows_cast::excluded(hwnd));
      if (!gate && applied && !verified) {
        // Ordinary recording keeps its immediate rollback on failed readback.
        entry.written_handle = nullptr;
        affinity(*widget, false);
      }
    }
    const bool degraded = !verified;
    if (gate && std::exchange(entry.degraded, degraded) != degraded)
      qCDebug(cast_windows) << "fixed" << (&entry - windows.data()) << "excluded" << verified;
    if (border && widget && widget->property(recording_border_lost_property).toBool() != degraded) {
      widget->setProperty(recording_border_lost_property, degraded);
      if (widget) widget->update();
    }
  }

  bool eventFilter(QObject* object, QEvent* event) override {
    QPointer<QObject> owner(object);
    if (on_loss && (event->type() == QEvent::WinIdChange || event->type() == QEvent::Destroy ||
                    event->type() == QEvent::Show)) {
      if (receiver.get() == object) {
        if (event->type() == QEvent::Destroy || handle(*receiver) != guard->notification)
          lose_protection();
        return !owner;
      }
      for (const auto& [_, entry] : controls) {
        if (entry.ticket.widget != object) continue;
        auto ticket = entry.ticket;
        if (event->type() == QEvent::Destroy || !entry.matches()) retire(ticket, true);
        else protect_control(ticket);
        return !owner;
      }
    }
    if (event->type() != QEvent::WinIdChange && event->type() != QEvent::Show) return false;
    for (std::size_t i = 0; i < windows.size(); ++i) {
      auto& entry = windows[i];
      if (entry.widget == object && entry.widget->internalWinId())
        protect(entry, i == static_cast<std::size_t>(RecordingWindowRole::border));
      if (!owner) return true;
    }
    if (handoff == object && handle(*handoff)) {
      if (event->type() == QEvent::WinIdChange)
        handoff_original = GetWindowLongPtrW(handle(*handoff), GWL_EXSTYLE);
      apply_handoff_style(*handoff, true);
    }
    return false;
  }
};

WindowsRecordingWindows::WindowsRecordingWindows() : WindowsRecordingWindows(write_exclusion) {
  state_->native_affinity = true;
}
WindowsRecordingWindows::WindowsRecordingWindows(SetExclusion set_exclusion, FollowDesktop follow)
    : state_(std::make_unique<State>(std::move(set_exclusion), std::move(follow))) {}
WindowsRecordingWindows::~WindowsRecordingWindows() {
  state_->lose_protection();
  if (state_->active) drain_attempt(state_->attempt, *state_->active);
  if (state_->handoff) end_selection_handoff(*state_->handoff);
}

void WindowsRecordingWindows::set_window(RecordingWindowRole role, QWidget* widget, DisplayId display) {
  const auto index = static_cast<std::size_t>(role);
  if (index >= state_->windows.size()) return;
  auto& current = state_->windows[index];
  if (current.widget == widget && current.display == display) return;
  // An explicitly withdrawn stop control or source differs from a transient
  // WinIdChange. Affinity of the replacement is always tried independently.
  if (state_->guard && current.display == state_->display &&
      (role == RecordingWindowRole::stop || role == RecordingWindowRole::selection) &&
      (!widget || display != state_->display)) state_->lose_protection();
  if (current.widget) {
    if (current.written_handle && current.written_handle == handle(*current.widget))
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
  if (state_->native_affinity || state_->follow_desktop) state_->desktop_tick.start(350);
  return state_->active;
}

bool WindowsRecordingWindows::register_cast_window(const CastWindowRegistration& ticket,
                                                    std::function<void()> lost) {
  auto& state = *state_;
  auto* widget = ticket.widget;
  const auto hwnd = reinterpret_cast<HWND>(ticket.native_id);
  if (QThread::currentThread() != state.thread() || !lost || !state.guard || !state.on_loss ||
      !ticket.scope || ticket.scope != state.scope || !generation(ticket.attempt) ||
      !ticket.display.value || ticket.display != state.display || ticket.generation <= state.last_registration ||
      (ticket.role != CastWindowRole::bar && ticket.role != CastWindowRole::invite &&
       ticket.role != CastWindowRole::list) ||
      !widget || !own_top_level(hwnd) || QWidget::find(ticket.native_id) != widget ||
      !widget->isWindow() || handle(*widget) != hwnd)
    return false;
  for (const auto& entry : state.windows)
    if (entry.widget == widget || entry.written_handle == hwnd) return false;
  if (state.native_affinity &&
      MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) != reinterpret_cast<HMONITOR>(ticket.display.value))
    return false;
  if (!state.check_protection()) return false;
  auto gate = state.guard;
  // A replacement HWND can already be visible. Only a fresh, scoped ticket
  // from the UI may bind it. Retire the old lease without touching affinity.
  for (const auto& [_, existing] : state.controls) {
    if (existing.widget == widget) {
      const auto previous = existing.ticket;
      state.retire(previous);
      break;
    }
  }
  state.last_registration = ticket.generation;
  auto& entry = state.controls[ticket.generation];
  entry.ticket = ticket;
  entry.widget = widget;
  entry.lost = std::move(lost);
  widget->installEventFilter(&state);
  entry.destroyed = QObject::connect(widget, &QObject::destroyed, &state, [&state, ticket] {
    state.retire(ticket, true);
  });
  // Registration owns retries even if the initial exclusion failed.
  state.protect_control(ticket);
  return state.guard == gate && gate->open && state.find_control(ticket);
}

void WindowsRecordingWindows::unregister_cast_window(const CastWindowRegistration& ticket) {
  if (state_->thread() == QThread::currentThread()) state_->retire(ticket);
}

void WindowsRecordingWindows::drain_attempt(SessionId attempt, RecordingProtectionGeneration generation) {
  if (this->generation(attempt) != generation) return;
  state_->on_loss = {};
  if (state_->guard) {
    state_->guard->open = false;
    state_->guard->registered_overlay = {};
    auto& current = windows_cast::overlay_guard();
    if (current.lock() == state_->guard) current.reset();
    if (state_->guard->native && state_->receiver && handle(*state_->receiver) == state_->guard->notification)
      WTSUnRegisterSessionNotification(state_->guard->notification);
  }
  state_->guard.reset();
  state_->desktop_tick.stop();
  for (const auto& [_, control] : state_->controls) {
    QObject::disconnect(control.destroyed);
    if (control.widget) control.widget->removeEventFilter(state_.get());
  }
  state_->controls.clear();
  state_->scope = {};
  state_->audit.stop();
  if (auto* app = QCoreApplication::instance()) app->removeNativeEventFilter(state_.get());
  state_->receiver.reset();
  state_->active.reset();
  for (auto& entry : state_->windows) {
    if (entry.widget && entry.written_handle && entry.written_handle == handle(*entry.widget))
      state_->affinity(*entry.widget, false);
    entry.written_handle = nullptr;
    entry.applying = false;
    entry.degraded = false;
  }
}

std::optional<RecordingProtectionGeneration> WindowsRecordingWindows::generation(SessionId attempt) const {
  return state_->attempt == attempt ? state_->active : std::nullopt;
}

bool WindowsRecordingWindows::begin_cast_protection(SessionId attempt, std::function<void()> lost,
                                                     RecordingAudioScope scope) const {
  auto* app = QCoreApplication::instance();
  if (!app || !lost || state_->guard || !generation(attempt) || !state_->prepared() ||
      !windows_cast::overlay_guard().expired()) return false;
  auto guard = std::make_shared<windows_cast::Protection>();
  guard->native = state_->native_affinity;
  // Never register WTS on a control. Its HWND can disappear or change
  // independently of the console session (including during a local retry).
  auto receiver = std::make_unique<QWidget>(nullptr, Qt::Tool | Qt::WindowDoesNotAcceptFocus);
  guard->notification = reinterpret_cast<HWND>(receiver->winId());
  if (!guard->notification) return false;
  if (!guard->native) {
    guard->check_overlay = [](HWND hwnd) { return hwnd != nullptr; };
  } else if (!WTSRegisterSessionNotification(guard->notification, NOTIFY_FOR_THIS_SESSION)) {
    qCDebug(cast_windows) << "session registration failed" << GetLastError();
    return false;
  }
  if (!guard->intact()) {
    if (guard->native) WTSUnRegisterSessionNotification(guard->notification);
    return false;
  }
  state_->receiver = std::move(receiver);
  state_->receiver->installEventFilter(state_.get());
  state_->guard = std::move(guard);
  state_->scope = scope;
  state_->on_loss = std::move(lost);
  auto bound = [state = QPointer<State>(state_.get()), gate = std::weak_ptr(state_->guard)]() -> State* {
    const auto owner = gate.lock();
    return owner && state && owner == state->guard ? state.data() : nullptr;
  };
  if (scope) {
    state_->guard->registered_overlay = [bound](const void* widget, HWND hwnd) {
      auto* state = bound();
      if (!state || !state->check_protection()) return false;
      for (const auto& [_, entry] : state->controls)
        if (entry.widget.data() == widget && entry.hwnd() == hwnd) return state->protect_control(entry.ticket);
      return false;
    };
  }
  windows_cast::overlay_guard() = state_->guard;
  app->installNativeEventFilter(state_.get());
  state_->audit.start(100);
  return true;
}

std::function<bool()> WindowsRecordingWindows::cast_probe(SessionId attempt) const {
  if (!generation(attempt) || !state_->guard) return {};
  return [guard = state_->guard] { return guard->intact(); };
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
    if (registered) ++session_observers;
  }

  ~State() override {
    if (registered) {
      --session_observers;
      unregister(handle(*this));
    }
  }

  bool nativeEvent(const QByteArray&, void* native_message, qintptr*) override {
    const auto& message = *static_cast<const MSG*>(native_message);
    if ((message.message == WM_WTSSESSION_CHANGE &&
         (message.wParam == WTS_SESSION_LOCK || message.wParam == WTS_CONSOLE_DISCONNECT ||
          message.wParam == WTS_REMOTE_DISCONNECT || message.wParam == WTS_SESSION_LOGOFF)) ||
        (message.message == WM_POWERBROADCAST && message.wParam == PBT_APMSUSPEND)) {
      const auto at = RecordingClock::now();
      // The owner seals the captured scope immediately and queues only the
      // UI work. Never look up a different session on a later event turn.
      auto notify = interrupted;
      notify(at);
    } else if (message.message == WM_DISPLAYCHANGE) {
      const auto at = RecordingClock::now();
      auto notify = displays_changed;
      notify(at);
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

bool WindowsRecordingSystemEvents::can_preview(const DisplaySnapshot& display) {
  if (!session_observers || !display.id.value || !windows_cast::active_console()) return false;
  MONITORINFO info{sizeof(MONITORINFO)};
  const auto monitor = reinterpret_cast<HMONITOR>(display.id.value);
  return GetMonitorInfoW(monitor, &info) &&
         info.rcMonitor.right - info.rcMonitor.left == display.capture_size_px.width &&
         info.rcMonitor.bottom - info.rcMonitor.top == display.capture_size_px.height;
}

}  // namespace hdrshot

#pragma once

#include <windows.h>
#include <wtsapi32.h>
#include <atomic>
#include <functional>
#include <memory>

namespace hdrshot::windows_cast {

inline bool excluded(HWND hwnd) {
  DWORD actual{}, pid{};
  return GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId() &&
         GetWindowDisplayAffinity(hwnd, &actual) && actual == WDA_EXCLUDEFROMCAPTURE;
}

inline bool active_console() {
  DWORD id{}, bytes{};
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &id) || id != WTSGetActiveConsoleSessionId())
    return false;
  LPWSTR data{};
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, id, WTSSessionInfoEx, &data, &bytes))
    return false;
  const auto* info = reinterpret_cast<WTSINFOEXW*>(data);
  const bool unlocked = info && bytes >= sizeof(WTSINFOEXW) && info->Level == 1 &&
      info->Data.WTSInfoExLevel1.SessionId == id && info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
      info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK &&
      id == WTSGetActiveConsoleSessionId();
  WTSFreeMemory(data);
  return unlocked;
}

struct Protection {
  std::atomic_bool open{true};
  bool native{};
  HWND notification{};

  // GUI only. Registration owns one exact presentation. Affinity can be
  // unavailable while the same control remains usable and keeps retrying.
  bool (*check_overlay)(HWND) = excluded;
  std::function<bool(const void*, HWND)> registered_overlay;

  // Sender and GUI. Only check the independent session monitor and console.
  // Never touch Qt objects or run callbacks under the encoder's lock.
  bool intact() {
    if (!open.load()) return false;
    if (native && (!IsWindow(notification) || !active_console())) open = false;
    return open.load();
  }
};

// Only the current GUI-thread generation accepts new sharing controls.
// Old widgets and delayed deletes retain a weak reference to their own gate.
inline std::weak_ptr<Protection>& overlay_guard() {
  static thread_local std::weak_ptr<Protection> guard;
  return guard;
}

}  // namespace hdrshot::windows_cast

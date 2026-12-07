#pragma once

#include <bitset>
#include <cstdint>
#include <optional>

namespace hdrshot {

// RegisterHotKey(nullptr, ...) uses the receiving thread's ID namespace.
// Callers keep their old ID reserved until the replacement has succeeded.
class WindowsHotkeyIds {
 public:
  int acquire() {
    for (int tried = 0; tried < last_id; ++tried) {
      const int id = next_;
      next_ = (id == last_id) ? 1 : id + 1;
      if (!used_.test(id)) {
        used_.set(id);
        return id;
      }
    }
    return 0;
  }

  void release(int id) { used_.reset(id); }

 private:
  static constexpr int last_id = 0xbfff;  // Win32 application ID range.
  std::bitset<last_id + 1> used_;
  int next_{0x5301};
};

// MSG.time has 32 bits. Resolve against system uptime at dispatch. Over half a
// cycle the past and future are ambiguous, so the event cannot start a session.
inline std::optional<std::uint64_t> windows_message_tick(
    std::uint32_t message_tick, std::uint64_t uptime_ms) {
  const std::uint32_t age = static_cast<std::uint32_t>(uptime_ms) - message_tick;
  if (age >= 0x80000000u || age > uptime_ms) return std::nullopt;
  return uptime_ms - age;
}

}  // namespace hdrshot

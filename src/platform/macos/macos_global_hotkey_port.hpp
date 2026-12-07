#pragma once

#include "platform/hotkey_clock.hpp"
#include "ports/export_ports.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace hdrshot {

[[nodiscard]] std::optional<HotkeyClock::time_point> mac_hotkey_press_time(
    double seconds_since_boot, HotkeyClock::time_point uptime = HotkeyClock::now());

struct MacHotkeyDescriptor {
  std::uint32_t carbon_modifiers{};
  std::uint32_t carbon_key_code{};

  friend bool operator==(const MacHotkeyDescriptor&, const MacHotkeyDescriptor&) = default;
};

class MacGlobalHotkeyPort final : public GlobalHotkeyPort {
 public:
  MacGlobalHotkeyPort();
  ~MacGlobalHotkeyPort() override;

  MacGlobalHotkeyPort(const MacGlobalHotkeyPort&) = delete;
  MacGlobalHotkeyPort& operator=(const MacGlobalHotkeyPort&) = delete;

  void set_trigger_handler(HotkeyTriggerHandler handler) override;
  void set_timestamped_handler(std::function<void(double seconds_since_boot)> handler);
  [[nodiscard]] Result<HotkeyReceipt, Error> register_hotkey(std::string hotkey) override;
  [[nodiscard]] Result<HotkeyReceipt, Error> replace_hotkey(std::string hotkey) override;
  [[nodiscard]] Result<HotkeyReceipt, Error> unregister_hotkey() override;

  [[nodiscard]] static Result<MacHotkeyDescriptor, Error> parse_hotkey(
      const std::string& hotkey);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot

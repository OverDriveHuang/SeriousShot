#include "platform/macos/macos_global_hotkey_port.hpp"
#include "test_support.hpp"

#include <Carbon/Carbon.h>

#include <limits>
#include <vector>

namespace {

void parses_default_mac_hotkey() {
  const auto parsed = hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+Shift+2");
  HDRSHOT_CHECK(parsed.has_value());
  HDRSHOT_CHECK((parsed.value().carbon_modifiers & cmdKey) != 0);
  HDRSHOT_CHECK((parsed.value().carbon_modifiers & controlKey) == 0);
}

void command_and_control_are_not_interchanged_at_native_registration_boundary() {
  const auto command = hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+Shift+2");
  const auto control = hdrshot::MacGlobalHotkeyPort::parse_hotkey("Control+Shift+2");
  HDRSHOT_CHECK(command.has_value());
  HDRSHOT_CHECK(control.has_value());
  HDRSHOT_CHECK((command.value().carbon_modifiers & cmdKey) != 0);
  HDRSHOT_CHECK((command.value().carbon_modifiers & controlKey) == 0);
  HDRSHOT_CHECK((control.value().carbon_modifiers & controlKey) != 0);
  HDRSHOT_CHECK((control.value().carbon_modifiers & cmdKey) == 0);
}

void parses_option_and_letter() {
  const auto parsed = hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+Option+S");
  HDRSHOT_CHECK(parsed.has_value());
}

void rejects_missing_modifier_and_unsupported_key() {
  const auto missing = hdrshot::MacGlobalHotkeyPort::parse_hotkey("2");
  HDRSHOT_CHECK(!missing.has_value());
  HDRSHOT_CHECK(missing.error().code == hdrshot::ErrorCode::invalid_input);

  const auto unsupported = hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+Shift+F12");
  HDRSHOT_CHECK(!unsupported.has_value());
  HDRSHOT_CHECK(unsupported.error().code == hdrshot::ErrorCode::invalid_input);
}

void rejects_duplicate_modifier_or_key() {
  HDRSHOT_CHECK(!hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+Command+2").has_value());
  HDRSHOT_CHECK(!hdrshot::MacGlobalHotkeyPort::parse_hotkey("Command+2+3").has_value());
}

void carbon_timestamps_preserve_precision_and_reject_invalid_time() {
  using namespace std::chrono_literals;
  using hdrshot::mac_hotkey_press_time;
  const auto native_now = GetCurrentEventTime();
  const auto older = mac_hotkey_press_time(native_now - 0.001);
  const auto newer = mac_hotkey_press_time(native_now - 0.00075);
  HDRSHOT_CHECK(older && newer && *newer - *older >= 249us && *newer - *older <= 251us);
  HDRSHOT_CHECK(!mac_hotkey_press_time(0));
  HDRSHOT_CHECK(!mac_hotkey_press_time(-1));
  HDRSHOT_CHECK(!mac_hotkey_press_time(std::numeric_limits<double>::quiet_NaN()));
  HDRSHOT_CHECK(!mac_hotkey_press_time(std::numeric_limits<double>::infinity()));
  HDRSHOT_CHECK(!mac_hotkey_press_time(std::numeric_limits<double>::max()));
  HDRSHOT_CHECK(!mac_hotkey_press_time(native_now + 1));

  const auto same_tick = hdrshot::HotkeyClock::time_point{1s};
  HDRSHOT_CHECK(mac_hotkey_press_time(1.00000000075, same_tick) == same_tick);
  HDRSHOT_CHECK(!mac_hotkey_press_time(1.00000000175, same_tick));
}

}  // namespace

int main() {
  using hdrshot::test::TestCase;
  return hdrshot::test::run(std::vector<TestCase>{
      {"parse default Mac hotkey", parses_default_mac_hotkey},
      {"native Command and Control are distinct", command_and_control_are_not_interchanged_at_native_registration_boundary},
      {"parse option and letter", parses_option_and_letter},
      {"reject missing modifier and unsupported key", rejects_missing_modifier_and_unsupported_key},
      {"reject duplicate modifier or key", rejects_duplicate_modifier_or_key},
      {"Carbon event times preserve precision and reject invalid values",
       carbon_timestamps_preserve_precision_and_reject_invalid_time},
  });
}

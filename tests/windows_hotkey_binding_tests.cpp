#include "platform/windows/windows_hotkey_binding.hpp"
#include "test_support.hpp"

#include <bitset>

using namespace hdrshot;
namespace {

void capture_and_recording_keep_their_ids_while_rebinding() {
  WindowsHotkeyIds ids;
  const int capture = ids.acquire();
  const int recording = ids.acquire();
  const int replacement = ids.acquire();
  HDRSHOT_CHECK(capture && recording && replacement);
  HDRSHOT_CHECK(capture != recording && capture != replacement && recording != replacement);
  ids.release(replacement);  // Failed RegisterHotKey leaves both old bindings active.

  std::bitset<0xc000> seen;
  seen.set(capture);
  seen.set(recording);
  for (int i = 2; i < 0xbfff; ++i) {
    const auto id = ids.acquire();
    HDRSHOT_CHECK(id > 0 && id < 0xc000 && !seen.test(id));
    seen.set(id);
  }
  HDRSHOT_CHECK(ids.acquire() == 0);
  ids.release(capture);
  HDRSHOT_CHECK(ids.acquire() == capture);
  HDRSHOT_CHECK(ids.acquire() == 0);
}

void original_message_time_survives_dispatch_delay_and_rollover() {
  constexpr std::uint64_t cycle = std::uint64_t{1} << 32;
  HDRSHOT_CHECK(windows_message_tick(95, 105) == 95);
  HDRSHOT_CHECK(windows_message_tick(0xfffffffbu, 2 * cycle + 4) == 2 * cycle - 5);
  HDRSHOT_CHECK(windows_message_tick(0, cycle) == cycle);
  HDRSHOT_CHECK(!windows_message_tick(110, 105));
  HDRSHOT_CHECK(!windows_message_tick(0xfffffffbu, 4));
  HDRSHOT_CHECK(!windows_message_tick(0, cycle + 0x80000000));
}

}  // namespace

int main() {
  return test::run({
      {"capture and recording retain distinct registration IDs", capture_and_recording_keep_their_ids_while_rebinding},
      {"native message time survives delay and wraps", original_message_time_survives_dispatch_delay_and_rollover},
  });
}

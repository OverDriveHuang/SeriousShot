#include "platform/windows/windows_recording_video_detail.hpp"
#include "platform/windows/windows_recording_video_amf_vui.hpp"

#include "platform/windows/windows_recording_wake.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

using namespace hdrshot::windows_recording_video_detail;
using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* name) {
  if (condition) return;
  std::cerr << name << '\n';
  std::exit(1);
}

void check_capture_failures() {
  using hdrshot::RecordingClock;
  using hdrshot::ErrorCode;
  struct Pool {
    int frame{};
    int TryGetNextFrame() const {
      if (!frame) winrt::check_hresult(E_ACCESSDENIED);
      return frame;
    }
  };
  for (int drain : {0, 1, 3}) {
    CaptureQueue<int> queue;
    for (int i = 1; i <= 3; ++i) require(queue.receive(Pool{i}), "accepted before fault");
    const auto before = RecordingClock::now();
    require(queue.receive(Pool{}), "failed arrival wakes media worker");
    const auto after = RecordingClock::now();
    require(!queue.target_closed(after + 1ms), "later close cannot replace first failure");
    require(!queue.receive(Pool{4}), "no new frames after a fault");
    for (int i = 0; i < drain; ++i) {
      require(queue.pending.front() == i + 1, "accepted frames preserved through failure");
      queue.pending.pop_front();
    }
    queue.close(); // paused, interrupted mid-drain or all three slots drained
    const auto error = queue.take_failure();
    require(error && error->code == ErrorCode::capture_failed &&
            error->safe_context.at("reason") == "capture_arrival", "unpolled failure survives close");
    const auto ticks = std::stoll(error->safe_context.at("observedTicks"));
    require(ticks >= before.time_since_epoch().count() && ticks <= after.time_since_epoch().count(),
            "callback timestamp is independent of final drain");
    require(error->safe_context.at("nativeCode") == std::to_string(E_ACCESSDENIED) &&
            error->safe_context.at("hresult") == std::to_string(static_cast<std::uint32_t>(E_ACCESSDENIED)),
            "retain signed native code and original HRESULT bits");
    require(!queue.take_failure(), "finalization consumes at most one failure");
  }
  CaptureQueue<int> polled;
  const auto earlier = RecordingClock::now() - 100ms;
  require(polled.receive(Pool{}) && polled.target_closed(earlier), "earlier observation wins across callbacks");
  const auto error = polled.take_failure();
  require(error && error->code == ErrorCode::display_configuration_changed &&
          error->safe_context.at("reason") == "capture_target_closed" &&
          error->safe_context.at("observedTicks") == std::to_string(earlier.time_since_epoch().count()) &&
          !error->safe_context.contains("hresult") && !error->safe_context.contains("nativeCode"),
          "target close retains its own timestamp without a manufactured HRESULT");
  polled.close();
  require(!polled.take_failure(), "finish does not report a polled error again");

  CaptureQueue<int> stopped;
  stopped.closed.store(true);
  require(!stopped.receive(Pool{}) && stopped.target_closed(), "real close while draining remains visible");
  stopped.close();
  require(stopped.take_failure().has_value(), "stop does not discard closure");
  CaptureQueue<int> released;
  released.close();
  require(!released.target_closed() && !released.take_failure(), "teardown callback is not a fault");
}

void check_recording_range() {
  using Range = hdrshot::RecordingRange;
  using Display = hdrshot::DisplayDynamicRange;
  require(incompatible_range(Range::hdr, Display::sdr), "revalidate SDR on resolve and start");
  require(!incompatible_range(Range::hdr, Display::unknown), "unknown does not ban HDR");
  require(!incompatible_range(Range::hdr, Display::hdr), "HDR target accepts HDR");
  for (auto display : {Display::sdr, Display::hdr, Display::unknown})
    require(!incompatible_range(Range::sdr, display), "any target accepts SDR");
}

void check_border_policy() {
  using Access = hdrshot::WindowsBorderlessAccess;
  using Source = Access::Source;
  using Fact = hdrshot::RecordingDiagnostic;
  struct Session {
    std::string calls;
    bool set_error{}, get_error{}, still_on{}, start_error{};
    void IsBorderRequired(bool value) {
      require(!value, "recording never requests a border");
      calls += 'w';
      if (set_error) winrt::check_hresult(E_ACCESSDENIED);
    }
    bool IsBorderRequired() {
      calls += 'r';
      if (get_error) winrt::check_hresult(E_NOTIMPL);
      return still_on;
    }
    void StartCapture() {
      calls += 's';
      if (start_error) winrt::check_hresult(E_FAIL);
    }
  };
  const auto fallback = [](Source source, std::uint32_t code, const char* reason) {
    Session capture;
    Fact diagnostic;
    start_session(capture, {false, code, "bordered_fallback", {}, source}, &diagnostic);
    require(capture.calls == "s", "no property access without permission");
    require(diagnostic.kind == Fact::Kind::summary && diagnostic.phase == "startup" &&
            diagnostic.reason == reason, "distinct optional fallback");
    if (source == Source::hresult)
      require(diagnostic.hresult == code, "access failure preserves HRESULT");
    else require(!diagnostic.hresult, "status cannot become HRESULT");
    if (source == Source::capability || source == Source::async_status)
      require(diagnostic.observed == code, "enum preserved");
    else require(!diagnostic.observed, "no invented permission code");
  };
  fallback(Source::unmatched, 0, "wgc_unmatched");
  fallback(Source::unavailable, 0, "wgc_unavailable");
  fallback(Source::capability, 0, "wgc_denied");
  fallback(Source::capability, 2, "wgc_denied");
  fallback(Source::async_status, 2, "wgc_async");
  fallback(Source::timeout, WAIT_TIMEOUT, "wgc_timeout");
  fallback(Source::exception, 0, "wgc_access_error");
  fallback(Source::hresult, static_cast<std::uint32_t>(E_ACCESSDENIED), "wgc_access_error");

  const Access allowed{true, 4, "available", {}, Source::capability};
  for (const bool bordered : {false, true}) {
    Session capture;
    capture.still_on = bordered;
    Fact diagnostic;
    start_session(capture, allowed, &diagnostic);
    require(capture.calls == "wrs", "write and read exactly once before startup");
    require(diagnostic.reason == (bordered ? "wgc_border_on" : "wgc_border_off") &&
            diagnostic.observed == 4 && !diagnostic.hresult, "actual readback with permission code");
  }
  for (const bool set_failure : {false, true}) {
    Session capture;
    capture.set_error = set_failure;
    capture.get_error = !set_failure;
    Fact diagnostic;
    start_session(capture, allowed, &diagnostic);
    require(capture.calls == (set_failure ? "ws" : "wrs"), "property failure still starts once");
    require(diagnostic.reason == (set_failure ? "wgc_set_error" : "wgc_read_error") &&
            diagnostic.hresult == static_cast<std::uint32_t>(set_failure ? E_ACCESSDENIED : E_NOTIMPL)
            && diagnostic.origin && diagnostic.observed == 4, "property error keeps native provenance");
  }
  Session failed;
  failed.start_error = true;
  try {
    start_session(failed, allowed, nullptr);
    require(false, "StartCapture failure must escape the optional boundary");
  } catch (const winrt::hresult_error& failure) {
    require(failed.calls == "wrs" && failure.code() == E_FAIL, "no second capture on startup failure");
  }
}

void check_wake_signal() {
  using hdrshot::RecordingClock;
  using hdrshot::windows_recording::WakeSignal;

  WakeSignal worker;
  {
    const auto callback = worker;
    callback.notify();
    callback.notify();
  }
  const auto deadline = RecordingClock::now() + 2s;
  worker.wait(deadline);
  require(RecordingClock::now() < deadline, "notification before wait survives callback destruction");

  const auto timeout = RecordingClock::now() + 20ms;
  worker.wait(timeout);
  require(RecordingClock::now() >= timeout, "coalesced notifications reset after one wake");

  const auto stale_callback = worker;
  worker = WakeSignal{};
  stale_callback.notify();
  const auto next_attempt = RecordingClock::now() + 20ms;
  worker.wait(next_attempt);
  require(RecordingClock::now() >= next_attempt, "late callback cannot wake next attempt");

  for (bool timed : {true, false}) {
    std::atomic_bool stop{false};
    const auto limit = RecordingClock::now() + 2s;
    std::jthread command([worker, &stop] {
      std::this_thread::sleep_for(20ms);
      stop.store(true);
      worker.notify();
    });
    worker.wait(timed ? std::optional{limit} : std::nullopt);
    require(stop.load() && RecordingClock::now() < limit,
            timed ? "stop interrupts deadline wait" : "stop interrupts indefinite wait");
  }
}
}  // namespace

int main() {
  check_capture_failures();
  check_recording_range();
  check_border_policy();
  check_wake_signal();
  constexpr hdrshot::PixelSize screen{1920, 1080};
  require(contains_roi(screen, {0, 0, 1920, 1080}), "full screen");
  require(contains_roi(screen, {19, 17, 1901, 1063}), "bottom right");
  require(!contains_roi(screen, {0, 0, 0, 1}), "zero width");
  require(!contains_roi(screen, {-1, 0, 20, 20}), "negative offset");
  require(!contains_roi(screen, {1, 0, 1920, 1080}), "right overflow");
  require(!contains_roi(screen, {0, 1, 1920, 1080}), "bottom overflow");
  require(!contains_roi(screen, {INT32_MAX, 0, 3, 8}), "coordinate overflow");
  require(!contains_roi(screen, {4, 8, INT32_MAX, 3}), "size overflow");
  require(media_ticks(0ns) == 0, "zero epoch");
  require(media_ticks(33333333ns) == 333333, "100ns timebase");
  require(media_ticks(24h + 199ns) == 864000000001LL, "long duration");
  require(intermediate_end(0, 812345) == 812345, "single held frame");
  require(intermediate_end(123, 123) == 124, "stop exactly at sample");
  require(intermediate_end(123, 44) == 124, "late earlier cutoff");
  require(!intermediate_end(-1, 10), "empty recording");
  require(!intermediate_end(0, -1), "negative duration");
  require(!intermediate_end(INT64_MAX, 12), "duration overflow");

  // 512x256 Main, AMF 1.4.26, 709/sRGB/709. Include the following
  // start code and payload to guard against rewriting picture bytes.
  const std::vector<std::uint8_t> amf{
      0, 0, 0, 1, 0x42, 1, 1, 1, 0x60, 0, 0, 3, 0, 0xb0, 0, 0, 3, 0,
      0, 3, 0, 0xba, 0xa0, 4, 2, 1, 1, 0x72, 0xe4, 0x90, 0xa5, 0x64,
      0xb8, 0xff, 0xc0, 0, 0x40, 0, 0x5a, 0x80, 0x86, 0x80,
      0x82, 0, 0, 3, 0, 2, 0, 0, 3, 0, 0x3d, 0x88, 0, 0, 0, 1, 0x28, 1, 0xaf};
  std::vector<std::uint8_t> expected(amf.begin(), amf.begin() + 42);
  expected.insert(expected.end(), {0xd2, 8, 0, 0, 3, 0, 8, 0, 0, 3, 0, 0xf6, 0x20,
                                   0, 0, 0, 1, 0x28, 1, 0xaf});
  require(center_amf_headers(amf, 1, 13, 1) == expected, "AMF centered chroma");
  require(center_amf_headers(expected, 1, 13, 1) == expected, "AMF idempotent conversion");
  try {
    center_amf_headers(amf, 9, 16, 9);
    require(false, "AMF mismatched color contract");
  } catch (const std::runtime_error&) {
  }
}

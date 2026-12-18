#pragma once

#include "core/geometry.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_capture_operations.hpp"
#include "ports/recording_port.hpp"

#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace hdrshot::windows_recording_video_detail {

inline void set_hresult(Error& error, std::int32_t hr) {
  error.safe_context["nativeCode"] = std::to_string(hr);
  error.safe_context["hresult"] = std::to_string(static_cast<std::uint32_t>(hr));
}

// Keep one slot for the encoder and one for the producer in addition to the
// three pending frames. WGC callbacks never wait for an encode. Closed may
// run during TryGetNextFrame, so retain the first observation independently
// of the frame lock. Format the error only on the consuming thread.
template<class Frame>
struct CaptureQueue {
  std::mutex mutex;
  std::deque<Frame> pending;
  std::atomic_bool closed{false};

  template<class Pool>
  bool receive(const Pool& source) noexcept {
    std::lock_guard lock(mutex);
    if (closed) return false;
    try {
      auto next = source.TryGetNextFrame();
      // Stop only publishes the atomic flag. This load commits the arrival.
      if (!next || closed.load()) return false;
      if (pending.size() == 3) pending.pop_front();
      pending.push_back(std::move(next));
      return true;
    } catch (const winrt::hresult_error& error) {
      return latch({RecordingClock::now(), false, error.code().value, std::source_location::current()});
    } catch (...) {
      return latch({RecordingClock::now(), false, {}, std::source_location::current()});
    }
  }

  bool target_closed(RecordingClock::time_point at = RecordingClock::now(),
                     std::source_location origin = std::source_location::current()) noexcept {
    return latch({at, true, {}, origin});
  }

  void close() noexcept {
    std::lock_guard lock(mutex);
    closed = true;
    {
      std::lock_guard guard(failure_mutex_);
      sealed_ = true;
    }
    pending.clear();
  }

  std::optional<Error> take_failure() {
    std::lock_guard guard(failure_mutex_);
    if (!first_ || consumed_) return {};
    const auto& fact = *first_;
    Error error{fact.target_closed ? ErrorCode::display_configuration_changed : ErrorCode::capture_failed,
                "windows.recording.video", Retryability::after_recreate,
                {{"reason", fact.target_closed ? "capture_target_closed" : "capture_arrival"},
                 {"observedTicks", std::to_string(fact.at.time_since_epoch().count())}}, fact.origin};
    if (fact.hresult) set_hresult(error, *fact.hresult);
    consumed_ = true;
    return error;
  }

 private:
  struct Observation {
    RecordingClock::time_point at;
    bool target_closed;
    std::optional<std::int32_t> hresult;
    std::source_location origin;
  };
  bool latch(Observation fact) noexcept {
    std::lock_guard guard(failure_mutex_);
    if (sealed_ || consumed_ || (first_ && first_->at <= fact.at)) return false;
    first_ = fact;
    closed = true;
    return true;
  }
  std::mutex failure_mutex_;
  std::optional<Observation> first_;
  bool consumed_{}, sealed_{};
};

inline bool incompatible_range(RecordingRange requested, DisplayDynamicRange current) noexcept {
  return requested == RecordingRange::hdr && current == DisplayDynamicRange::sdr;
}

// The optional permission has already been resolved on a separate queue.
// A failed setter/getter cannot block recording. StartCapture itself remains
// outside this boundary so the caller's normal failure cleanup still runs.
template<class Session>
void start_session(Session& session, const WindowsBorderlessAccess& access,
                   RecordingDiagnostic* diagnostic) {
  using Source = WindowsBorderlessAccess::Source;
  using Status = winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus;
  const char* reason = "wgc_unmatched";
  const char* api = nullptr;
  std::optional<std::uint32_t> hr;
  std::optional<std::source_location> origin;
  std::optional<std::int64_t> observed;
  switch (access.source) {
    case Source::unmatched: break;
    case Source::unavailable: reason = "wgc_unavailable"; break;
    case Source::timeout: reason = "wgc_timeout"; break;
    case Source::async_status:
      reason = "wgc_async";
      observed = access.native_code;
      break;
    case Source::hresult:
    case Source::exception:
      reason = "wgc_access_error";
      if (access.source == Source::hresult) hr = access.native_code;
      if (access.error) {
        origin = access.error->origin;
        const auto it = access.error->safe_context.find("api");
        if (it != access.error->safe_context.end()) api = it->second.c_str();
      }
      break;
    case Source::capability:
      observed = access.native_code;
      reason = "wgc_denied";
      if (!access.allowed || access.native_code != static_cast<std::uint32_t>(Status::Allowed)) break;
      try {
        reason = "wgc_set_error";
        api = "GraphicsCaptureSession.IsBorderRequired.set";
        windows_capture_call(api, [&] { session.IsBorderRequired(false); });
        reason = "wgc_read_error";
        api = "GraphicsCaptureSession.IsBorderRequired.get";
        const bool bordered = windows_capture_call(api, [&] { return session.IsBorderRequired(); });
        reason = bordered ? "wgc_border_on" : "wgc_border_off";
      } catch (const WindowsCaptureCallFailure& error) {
        origin = error.error.origin;
        if (FAILED(error.native_code)) hr = static_cast<std::uint32_t>(error.native_code);
      } catch (...) {
        // Diagnostics for the optional property must not veto StartCapture.
      }
      break;
  }
  if (diagnostic) {
    try {
      RecordingDiagnostic fact{RecordingDiagnostic::Kind::summary, {}, reason};
      fact.phase = "startup";
      fact.observed = observed;
      fact.hresult = hr;
      fact.origin = origin;
      if (api) fact.api = api;
      *diagnostic = std::move(fact);
    } catch (...) {}
  }
  session.StartCapture();
}

inline bool contains_roi(PixelSize source, PixelRect roi) noexcept {
  return !roi.empty() && roi.x >= 0 && roi.y >= 0 &&
      roi.width <= source.width && roi.height <= source.height &&
      roi.x <= source.width - roi.width && roi.y <= source.height - roi.height;
}

inline std::int64_t media_ticks(std::chrono::nanoseconds value) noexcept {
  return value.count() / 100;
}

// One duration tick keeps the last already-encoded frame readable in the
// intermediate file. The final publisher uses the authoritative earlier cut.
inline std::optional<std::int64_t> intermediate_end(
    std::int64_t last_pts, std::int64_t requested_end) noexcept {
  if (last_pts < 0 || last_pts == INT64_MAX || requested_end < 0) return std::nullopt;
  return requested_end > last_pts ? requested_end : last_pts + 1;
}

}  // namespace hdrshot::windows_recording_video_detail

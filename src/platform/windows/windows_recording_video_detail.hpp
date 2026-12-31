#pragma once

#include "core/geometry.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_capture_operations.hpp"
#include "platform/windows/windows_cast_admission.hpp"
#include "ports/cast_trace.hpp"
#include "ports/recording_port.hpp"

#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>

namespace hdrshot::windows_recording_video_detail {

// Capability probes create an isolated, unattached cast queue. No worker,
// permission gate, or captured media is created by this query.
[[nodiscard]] std::shared_ptr<CastSink> capability_sink(RecordingTarget);

// Check the original white before cast_format rebuilds the recording format.
inline bool valid_video_white(RecordingTarget target, PqDiffuseWhite white,
                              const std::optional<RecordingCastSettings>& settings) noexcept {
  if (!valid_hdr_reference_white(white)) return false;
  if (target == RecordingTarget::movie) return !settings;
  return target == RecordingTarget::cast && settings && settings->hdr_reference_white == white;
}

inline ResolvedRecording video_policy(const RecordingQuery& query) {
  const bool cast = query.target == RecordingTarget::cast;
  const auto format = cast && query.cast_settings
                          ? cast_format(query.format.range, *query.cast_settings)
                          : query.format;
  const bool prefer_444 = !cast && format.chroma_preference == RecordingChromaPreference::prefer_444;
  return {query.selection, format, prefer_444 ? RecordingChroma::yuv444 : RecordingChroma::yuv420,
          {}, query.audio, query.target, query.cast_settings};
}

inline bool valid_video_policy(const ResolvedRecording& mode) {
  if (!valid_video_white(mode.target, mode.format.hdr_reference_white, mode.cast_settings)) return false;
  if (mode.target == RecordingTarget::movie) return true;
  return valid_cast_preference(mode.cast_settings->preference) &&
         valid_cast_frame_rate(mode.cast_settings->frame_rate) &&
         mode.format == cast_format(mode.format.range, *mode.cast_settings) &&
         mode.chroma == RecordingChroma::yuv420;
}

inline void set_hresult(Error& error, std::int32_t hr) {
  error.safe_context["nativeCode"] = std::to_string(hr);
  error.safe_context["hresult"] = std::to_string(static_cast<std::uint32_t>(hr));
}

// Keep the first failed predicate and its optional measurement together until
// the original discard site. An empty result means no predicate failed.
struct CaptureRejection {
  CastMetric reason{CastMetric::count};
  std::uint64_t us{};
  explicit operator bool() const noexcept { return reason != CastMetric::count; }
};

using CaptureTime = RecordingClock::time_point;

// WGC's signed TimeSpan counts 100 ns ticks. A representable QPC reading
// may lead the callback. Keep it for diagnostics, never as a future deadline.
inline CaptureTime capture_point(std::int64_t ticks) noexcept {
  if (ticks <= 0 || ticks > INT64_MAX / 100) return {};
  return CaptureTime{std::chrono::nanoseconds{ticks * 100}};
}

inline std::uint64_t capture_gap_us(CaptureTime later, CaptureTime earlier) noexcept {
  if (earlier <= CaptureTime{} || later <= earlier) return 0;
  const auto ns = static_cast<std::uint64_t>((later - earlier).count());
  return ns / 1'000 + (ns % 1'000 != 0);
}

inline CaptureRejection capture_time_rejection(std::int64_t ticks, CaptureTime received,
                                                CaptureTime floor = {}) noexcept {
  const auto original = capture_point(ticks);
  if (original == CaptureTime{}) return {CastMetric::win_reject_bad_time};
  if (received <= CaptureTime{}) return {CastMetric::win_reject_clock};
  const auto effective = original < received ? original : received;
  if (effective < floor) return {CastMetric::win_reject_floor, capture_gap_us(floor, effective)};
  return {};
}

struct ShotConversion {
  enum class Stage { prepare, run, converted };
  CastMetric reason{CastMetric::win_reject_gate};
  Stage stage{Stage::prepare};
};

inline CaptureRejection arrival_rejection(bool closed, RecordingClock::time_point received,
                                           const std::optional<RecordingClock::time_point>& expires) noexcept {
  if (closed) return {CastMetric::win_reject_closed};
  if (expires && received >= *expires) return {CastMetric::win_reject_expired};
  return {};
}

// Keep one slot for the encoder and one for the producer in addition to the
// three pending frames. WGC callbacks never wait for an encode. Closed may
// run during TryGetNextFrame, so retain the first observation independently
// of the frame lock. Format the error only on the consuming thread.
template<class Frame>
struct CaptureQueue {
  struct Sample {
    Frame frame;
    CaptureTime received;
    std::int64_t ticks{};
    std::uint64_t sequence{};
    [[nodiscard]] bool ahead() const noexcept { return capture_point(ticks) > received; }
    [[nodiscard]] CaptureTime effective() const noexcept { return ahead() ? received : capture_point(ticks); }
  };
  std::mutex mutex;
  std::deque<Sample> pending;
  std::atomic_bool closed{false};
  // Bound before callback registration. No sender pointer escapes to WGC.
  std::shared_ptr<CastTrace> trace;
  bool live{};
  CaptureTime floor{};  // Worker updates under mutex before polling.
  std::shared_ptr<std::atomic_uint64_t> sequence = std::make_shared<std::atomic_uint64_t>(0);

  void reject(CaptureRejection why, bool shot = false, std::size_t count = 1) const noexcept {
    if (!trace || !count || !why) return;
    const CastPoint total{CastMetric::capture_reject, count}, first{why.reason, count};
    const CastPoint subset{CastMetric::win_shot_reject, count};
    if (why.reason == CastMetric::win_reject_floor) {
      const CastPoint peak{CastMetric::win_floor_early_max_us, why.us, CastOp::peak};
      if (shot) trace->batch({total, first, subset, peak});
      else trace->batch({total, first, peak});
    } else if (shot) trace->batch({total, first, subset});
    else trace->batch({total, first});
  }

  void reject_shot(ShotConversion failure) const noexcept {
    if (!trace) return;
    if (failure.stage == ShotConversion::Stage::prepare) return reject({failure.reason}, true);
    const auto detail = failure.stage == ShotConversion::Stage::run ? CastMetric::win_convert_error
                                                                   : CastMetric::win_post_shot;
    trace->batch({{CastMetric::capture_reject}, {failure.reason}, {CastMetric::win_shot_reject}, {detail}});
  }

  // Caller holds mutex.
  void discard(CastMetric reason = CastMetric::win_reject_clear) noexcept {
    reject({reason}, collected_, pending.size());
    pending.clear();
  }

  template<class Pool, class Clock = decltype(&RecordingClock::now)>
  bool receive(const Pool& source, std::optional<CaptureTime> expires = {}, Clock clock = &RecordingClock::now) noexcept {
    std::lock_guard lock(mutex);
    if (closed || (expires && (collected_ || clock() >= *expires))) return false;
    bool fetched = false, replaced = false;
    std::uint64_t ahead_us{};
    auto observe = [&](CastMetric result, std::uint64_t early_us = 0) noexcept {
      if (!trace) return;
      auto read = [&](auto... points) noexcept {
        if (expires) trace->batch({{CastMetric::capture}, {CastMetric::win_shot_capture}, points...});
        else trace->batch({{CastMetric::capture}, points...});
      };
      if (!fetched) return read(CastPoint{result});
      auto complete = [&](auto... points) noexcept {
        if (replaced) read(CastPoint{CastMetric::complete}, CastPoint{CastMetric::replaced},
                           CastPoint{CastMetric::win_queue_full}, points...);
        else read(CastPoint{CastMetric::complete}, points...);
      };
      // Count the skew once at acquisition. It may coincide with a real
      // rejection, and only a committed enqueue contributes to ahead_queue.
      auto outcome = [&](auto... points) noexcept {
        if (result == CastMetric::capture_queue) {
          if (expires) complete(CastPoint{result}, CastPoint{CastMetric::win_shot_queue}, points...);
          else complete(CastPoint{result}, points...);
        } else if (expires) complete(CastPoint{CastMetric::capture_reject}, CastPoint{result},
                                     CastPoint{CastMetric::win_shot_reject}, points...);
        else complete(CastPoint{CastMetric::capture_reject}, CastPoint{result}, points...);
      };
      auto measure = [&](auto... points) noexcept {
        if (early_us) outcome(CastPoint{CastMetric::win_floor_early_max_us, early_us, CastOp::peak}, points...);
        else if (ahead_us && result == CastMetric::capture_queue)
          outcome(CastPoint{CastMetric::source_ahead_queue}, points...);
        else outcome(points...);
      };
      if (!ahead_us) return measure();
      const CastPoint bucket{cast_source_ahead_bucket(ahead_us)};
      const CastPoint peak{CastMetric::source_ahead_max_us, ahead_us, CastOp::peak};
      if (expires) measure(CastPoint{CastMetric::win_shot_ahead}, bucket, peak);
      else measure(bucket, peak);
    };
    auto reason = CastMetric::capture_other;
    auto failed = [&](Observation fact) noexcept {
      const auto wake = latch(fact);
      observe(reason);
      return wake;
    };
    try {
      auto next = source.TryGetNextFrame();
      const auto received = clock();
      if (!next) {
        observe(CastMetric::no_image);
        return false;
      }
      fetched = true;
      if (auto why = arrival_rejection(closed.load(), received, expires)) {
        observe(why.reason);
        return false;
      }
      std::int64_t ticks{};
      std::uint64_t order{};
      if constexpr (requires { next.SystemRelativeTime().count(); }) {
        if (live) {
          reason = CastMetric::win_reject_stamp;
          ticks = next.SystemRelativeTime().count();
          const auto original = capture_point(ticks);
          ahead_us = capture_gap_us(original, received);
          if (auto why = capture_time_rejection(ticks, received, floor)) {
            observe(why.reason, why.us);
            return false;
          }
          if (!order_.accepts(original, received) || received < received_) {
            observe(CastMetric::win_reject_order);
            return false;
          }
          order = sequence->fetch_add(1, std::memory_order_relaxed) + 1;
        }
      }
      reason = CastMetric::win_reject_enqueue;
      pending.push_back({std::move(next), received, ticks, order});
      if (order) {
        order_.commit(capture_point(ticks), received);
        received_ = received;
      }
      replaced = pending.size() > 3;
      if (replaced) pending.pop_front();
      if (expires) collected_ = true;
      observe(CastMetric::capture_queue);
      return true;
    } catch (const winrt::hresult_error& error) {
      return failed({RecordingClock::now(), false, error.code().value, std::source_location::current()});
    } catch (...) {
      return failed({RecordingClock::now(), false, {}, std::source_location::current()});
    }
  }

  bool idle() noexcept {
    std::lock_guard lock(mutex);
    return !closed && pending.empty();
  }

  // Serialize a validated shot with arrivals on the main pool. A primary
  // that is at least as new wins. Record the chosen shot before unlocking
  // so a delayed older primary cannot veto it halfway through conversion.
  bool select_shot(std::int64_t ticks, CaptureTime received, CaptureTime source_floor,
                   CastMetric* reason = nullptr) noexcept {
    std::lock_guard lock(mutex);
    if (reason) *reason = CastMetric::win_reject_newer;
    if (closed || floor != source_floor || capture_time_rejection(ticks, received, floor)) return false;
    const auto original = capture_point(ticks);
    if (!order_.accepts(original, received)) {
      if (reason) *reason = CastMetric::win_reject_order;
      return false;
    }
    while (!pending.empty()) {
      const auto& primary = pending.front();
      auto why = capture_time_rejection(primary.ticks, primary.received, floor);
      if (!why) {
        if (original > received || primary.effective() >= original) return false;
        why = {CastMetric::win_reject_superseded};
      }
      pending.pop_front();
      reject(why);
    }
    order_.commit(original, received);
    if (received_ < received) received_ = received;
    return !closed;
  }

  // A stale primary callback may have arrived while the worker validated
  // the one-shot. Preserve anything unknown for normal failure handling.
  template<class Stale>
  bool idle_after_discard(Stale stale) noexcept {
    std::lock_guard lock(mutex);
    if (closed) return false;
    try {
      while (!pending.empty()) {
        auto why = stale(pending.front());
        if (!why) break;
        pending.pop_front();
        if constexpr (std::is_same_v<decltype(why), bool>) reject({CastMetric::win_reject_superseded});
        else reject(why);
      }
    } catch (...) {
      return false;
    }
    return !closed && pending.empty();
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
    discard();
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
  // Changing the admission floor does not restart WGC. Keep the ordering
  // and equality checks for the full stream, including selected shots.
  windows_cast::CaptureOrder order_;
  CaptureTime received_{};
  bool collected_{};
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

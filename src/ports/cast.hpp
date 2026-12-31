#pragma once

#include "ports/cast_trace.hpp"
#include "ports/export_ports.hpp"

#include <cstdint>
#include <memory>
#include <span>

namespace hdrshot {

inline constexpr std::size_t cast_media_header_bytes = 25;
inline constexpr std::size_t cast_max_video_bytes = 16 * 1024 * 1024 - cast_media_header_bytes;
inline constexpr std::size_t cast_max_audio_frames = 960;

// Freeze this before each encode, including forced refreshes. revision identifies
// a rate decision. generation fences the *source*, never a viewer's playback.
struct CastVideoPlan {
  std::uint64_t revision{};
  std::uint32_t target_bps{}, peak_bps{};
  int fps{};
  bool suspended{}, request_idr{};
  std::uint64_t generation{};
  bool rebuild{}, probe{};  // A probe encodes locally while transmission is suspended.
  // Local admission marker issued by the host. Zero for preflight and probes.
  // On the Moonlight path an approval within this generation does not move
  // the source boundary. A new submission may use the latest surface after
  // revalidating its source and scope. Its output PTS must cover the observed
  // approval time on the active media timeline (round up to microseconds).
  // Legacy admissions still require a fresh source-time boundary.
  std::uint64_t admission_revision{};
  bool moonlight{};  // Local negotiated media path, independent of one viewer's admission.
  friend bool operator==(const CastVideoPlan&, const CastVideoPlan&) = default;
};

enum class CastVideoStatus { applied, suspended, configuration_failed, encoder_failed, dropped };

struct CastVideoApplied {
  std::uint64_t revision{}, generation{};
  std::uint32_t target_bps{}, peak_bps{};  // Actual settings, not the requested values on failure.
  int fps{};
  std::int64_t first_pts_us{-1};
  CastVideoStatus status{CastVideoStatus::configuration_failed};
};

// Live taps copy caller storage. No network, filesystem or device I/O on submission.
// Both tracks use microseconds from the first video frame. No B-frame reordering.
class CastSink {
 public:
  virtual ~CastSink() = default;
  [[nodiscard]] virtual std::shared_ptr<CastTrace> trace() const noexcept { return {}; }
  // Once, before creating the encoder. Use the aligned output dimensions.
  [[nodiscard]] virtual bool configure_video(int, int, CastPreference, CastFrameRate) { return false; }
  [[nodiscard]] virtual CastVideoPlan video_plan() const { return {}; }
  virtual void video_applied(const CastVideoApplied&) {}
  // Freeze both the encoding plan and the marker earned at input submission
  // through asynchronous output. Never upgrade in-flight or queued media.
  [[nodiscard]] virtual bool video(const CastVideoPlan&, std::int64_t, bool,
                                   std::span<const std::uint8_t>, std::uint64_t /*capture_revision*/) {
    return false;
  }
  // Revoke synchronously through the highest allocated mix revision (inclusive).
  // The media thread alone publishes newer revisions. Mask bits 1=system, 2=mic.
  [[nodiscard]] virtual bool revoke_audio(std::uint64_t) noexcept { return false; }
  virtual void audio_state(std::uint64_t, std::int64_t,
                           std::uint8_t) { close(); }
  // The earliest contributing sample in source time, relative to the origin
  // and rounded down. Never synthesize it from the presentation timestamp.
  virtual void audio(std::uint64_t, std::uint64_t, std::int64_t, std::int64_t /*capture_floor_us*/,
                     std::span<const std::int16_t>) { close(); }
  virtual void close() = 0;
};

}  // namespace hdrshot

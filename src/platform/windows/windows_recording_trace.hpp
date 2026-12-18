#pragma once

#include "application/recording_media.hpp"
#include "ports/recording_port.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

namespace hdrshot::windows_recording {

// The GUI owns the sink. Keep only bounded, generation-local observations
// here. A stop can still shorten a batch that has already reached disk.
class RecordingTrace {
  using Kind = RecordingDiagnostic::Kind;
  using Clock = RecordingClock;
  using Point = Clock::time_point;
  using Frame = recording_media::FrameIndex;
  using Time = recording_media::Time;
  struct Statistics {
    std::array<std::vector<RecordingDiagnostic>, 2> gaps;
    std::array<std::optional<RecordingDiagnostic>, 2> last_state;
    std::array<std::optional<RecordingDiagnostic>, 2> longest, latest;
    std::array<bool, 2> source_fault{};
    bool cleanup{};
    unsigned details{};
    std::uint64_t omitted{};
  };

 public:
  RecordingTrace(const RecordingRequest& request, std::function<void(RecordingDiagnostic)> send)
      : request_(request), send_(std::move(send)) {}

  void note(RecordingDiagnostic fact) noexcept try {
    if (!enabled(fact.at)) return;
    bool critical = fact.kind == Kind::fatal || fact.kind == Kind::backend_finish ||
                    fact.kind == Kind::effective_cutoff;
    if (fact.source && (fact.kind == Kind::fault || fact.kind == Kind::recovered)) {
      const auto i = *fact.source == RecordingAudioSource::system ? 0u : 1u;
      if (fact.kind == Kind::fault && !std::exchange(stats_.source_fault[i], true)) {
        critical = true;
        for (const auto& adjacent : stats_.latest) if (adjacent) send_(*adjacent);
      }
      stats_.last_state[i] = RecordingDiagnostic{.kind = Kind::summary, .source = fact.source,
          .reason = fact.kind == Kind::fault ? "source_unavailable" : "source_available", .at = fact.at};
    }
    if (fact.kind == Kind::cleanup) critical |= !std::exchange(stats_.cleanup, true);
    if (!critical && stats_.details >= 64) {
      ++stats_.omitted;
      return;
    }
    if (!critical) ++stats_.details;
    if (fact.phase != "publish" && (fact.kind == Kind::fault || fact.kind == Kind::recovered ||
                                    fact.kind == Kind::fatal || fact.kind == Kind::cleanup))
      fact.phase = fact.at < accepted ? "startup" : fact.at < finishing ? "capture" : "finish";
    else if (fact.phase.empty()) fact.phase = phase;
    send_(std::move(fact));
  } catch (...) {
    ++stats_.omitted;  // Diagnostic allocation / delivery cannot fail the recording.
  }

  void measure(bool submit, Point start) noexcept try {
    const auto now = Clock::now();
    if (!enabled(start)) return;
    const auto ns = std::chrono::duration_cast<Time>(now - start).count();
    auto& latest = stats_.latest[submit ? 0 : 1];
    latest = RecordingDiagnostic{.kind = Kind::summary, .reason = submit ? "video_submit" : "media_wait",
                                 .at = now, .observed = ns, .phase = phase};
    auto& maximum = stats_.longest[submit ? 0 : 1];
    if (!maximum || ns > *maximum->observed)
      maximum = latest;
    if (now - start >= std::chrono::milliseconds(100))
      note({.kind = Kind::summary, .reason = submit ? "video_submit" : "media_wait",
            .at = now, .observed = ns});
  } catch (...) {
    ++stats_.omitted;  // Diagnostic allocation / delivery cannot fail the recording.
  }

  void gaps(std::span<const recording_media::Gap> gaps, recording_media::Timeline& timeline) noexcept try {
    if (gaps.empty() || !enabled(Clock::now())) return;
    const auto visible = timeline.elapsed(std::chrono::duration_cast<Time>(since_.time_since_epoch()));
    const auto first_visible = static_cast<Frame>(visible.count() / 1'000'000'000) * 48000 +
        static_cast<Frame>((visible.count() % 1'000'000'000 * 48000 + 999'999'999) / 1'000'000'000);
    for (const auto& gap : gaps) {
      if (gap.end_frame <= first_visible) continue;
      const auto first = std::max(gap.first_frame, first_visible);
      const auto i = gap.source == recording_media::Source::system ? 0u : 1u;
      const char* reason = gap.reason == recording_media::GapReason::expired ? "gap_expired" :
                           gap.reason == recording_media::GapReason::capacity ? "gap_capacity" : "gap_final";
      auto& ranges = stats_.gaps[i];
      if (!ranges.empty() && ranges.back().end_frame == first && ranges.back().reason == reason)
        ranges.back().end_frame = gap.end_frame;
      else if (ranges.size() < 64)
        ranges.push_back({.kind = Kind::gap, .source = i ? RecordingAudioSource::microphone :
                           RecordingAudioSource::system, .reason = reason,
                           .first_frame = first, .end_frame = gap.end_frame, .phase = phase});
      else
        ++stats_.omitted;
    }
  } catch (...) {
    ++stats_.omitted;  // Diagnostic allocation / delivery cannot fail the recording.
  }

  void flush(Frame frames) noexcept try {
    if (!enabled(Clock::now())) return;
    auto ranges = std::move(stats_.gaps);
    for (auto& stream : ranges) {
      for (auto& fact : stream) {
        if (*fact.first_frame >= frames) break;
        fact.end_frame = std::min(frames, *fact.end_frame);
        note(fact);
      }
    }
    if (!enabled(Clock::now())) return;
    for (auto& fact : stats_.last_state) if (fact) send_(*fact);
    for (auto& fact : stats_.longest) if (fact) send_(*fact);
    if (stats_.omitted)
      send_({.kind = Kind::summary, .reason = "diagnostics_omitted", .count = stats_.omitted});
  } catch (...) {
    ++stats_.omitted;  // Diagnostic allocation / delivery cannot fail the recording.
  }

  const char* phase{"startup"};
  Point accepted{Point::max()}, finishing{Point::max()};

 private:
  bool enabled(Point at) {
    if (!request_.diagnostic_since) return false;
    Point since{Clock::duration{request_.diagnostic_since->load()}};
    if (since != since_) {
      stats_ = {};
      since_ = since;
    }
    return at >= since_;
  }

  const RecordingRequest& request_;
  std::function<void(RecordingDiagnostic)> send_;
  Point since_{};
  Statistics stats_;
};

}  // namespace hdrshot::windows_recording

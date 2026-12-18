#pragma once

#include "windows_recording_audio.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace hdrshot::windows_recording {

// One consumer on the recorder thread. The producer behind each FIFO keeps
// its reservation until consume(), including when the media queue is full.
class RecordingInputs {
  using Source = recording_media::Source;
  using State = recording_media::SourceState;
  using Time = recording_media::Time;
  using Point = RecordingClock::time_point;
  using Kind = RecordingDiagnostic::Kind;
  using Reason = recording_media::GapReason;
  using Audio = recording_media::Audio;
  using Timeline = recording_media::Timeline;
  struct Lane {
    std::optional<AudioInputEvent> pending;
    Point notified{};
    Point fault_at{};
    Time last_end{};
    bool faulted{};
  };
  static constexpr std::array sources{Source::system, Source::microphone};
  static constexpr auto tolerance = std::chrono::milliseconds(500);

 public:
  using Post = std::function<void(RecordingEvent)>;
  RecordingInputs(std::uint64_t attempt, Audio& audio, const Timeline& timeline, Post post)
      : attempt_(attempt), audio_(audio), timeline_(timeline), post_(std::move(post)) {}

  // A resume starts a new meter interval. Keep existing faults, but never
  // replay the last pre-pause peak while waiting for the first new sample.
  void begin_segment() {
    std::array<bool, 2> reset{};
    for (auto source : sources) {
      reset[index(source)] = audio_.level(source).state == State::available;
      if (reset[index(source)])
        audio_.set_state(attempt_, source, State::waiting);
    }
    audio_.refresh_levels(timeline_);
    for (auto source : sources) report(source, reset[index(source)]);
  }

  bool pending() const { return lanes_[0].pending || lanes_[1].pending; }

  template <class Capture>
  void pump(Capture& capture, Point now, Time closed, bool finishing) {
    using namespace recording_media;
    std::array<std::size_t, 2> left{};
    for (auto source : sources) {
      const auto i = index(source);
      if (selected(source)) left[i] = capture.buffered(source) + lanes_[i].pending.has_value();
    }

    // A finite snapshot prevents a continuously active source from
    // starving video, stop commands, or the other source.
    std::optional<Time> capacity;
    while (left[0] || left[1]) {
      for (auto source : sources) {
        auto& count = left[index(source)];
        if (!count) continue;
        auto& lane = lanes_[index(source)];
        if (!lane.pending) lane.pending = capture.take(source);
        if (!lane.pending) {
          count = 0;
          continue;
        }
        auto& event = *lane.pending;
        if (event.block) {
          auto& block = *event.block;
          const auto span = block.source_time;
          bool native{};
          const auto status = audio_.push_recovering(attempt_, source, timeline_, std::move(block), &native);
          if (status == PushResult::full) {
            const auto frames = block.interleaved.size() / (source == Source::system ? 2 : 1);
            if (auto boundary = audio_.release_through(source, frames)) {
              capacity = std::min(capacity.value_or(*boundary), *boundary);
              count = 0;
              continue;
            }
          }
          if (status == PushResult::accepted && native) {
            const auto previous = lane.last_end;
            lane.last_end = std::max(previous, span.end);
            if (lane.faulted && timeline_.recording() && event.at >= lane.fault_at &&
                span.end > previous && span.end > *timeline_.recording_begin() &&
                span.end > event.at.time_since_epoch() - tolerance) {
              lane.faulted = false;
              audio_.set_state(attempt_, source, State::available);
              audio_.refresh_levels(timeline_);
              post_(RecordingDiagnostic{.kind = Kind::recovered, .source = external(source),
                                        .reason = "source_resumed", .at = event.at});
              report(source);
            }
          } else if (status != PushResult::accepted && status != PushResult::discarded) {
            fault(source, State::interrupted, {.kind = Kind::fault, .source = external(source),
                  .reason = status == PushResult::full ? "ingress_full" : "pcm_rejected", .at = event.at});
          }
        }
        if (event.diagnostic) {
          if (event.diagnostic->kind == Kind::fault || event.state == State::unauthorized ||
              event.state == State::disconnected)
            fault(source, event.state, std::move(*event.diagnostic));
          else
            post_(std::move(*event.diagnostic));
        }
        lane.pending.reset();
        capture.consume(source);
        --count;
      }
    }

    if (!timeline_.origin()) return;
    for (auto source : sources) {
      if (!selected(source)) continue;
      auto& lane = lanes_[index(source)];
      const bool backlog = lane.pending || capture.buffered(source);
      if (backlog && !capacity) continue;
      const auto expired = std::min(closed, (now - tolerance).time_since_epoch());
      if (!finishing && !backlog)
        advance(source, closed, expired, Reason::expired, now);
      if (capacity) {
        auto until = std::min(*capacity, closed);
        if (lane.pending && lane.pending->block)
          until = std::min(until, lane.pending->block->source_time.begin);
        else if (backlog)
          continue;
        advance(source, closed, until, Reason::capacity, now);
      }
    }
    if (timeline_.recording() && now >= next_report_) {
      next_report_ = now + std::chrono::milliseconds(100);
      for (auto source : sources) report(source);
    }
  }

  void seal_gaps(Time cutoff) {
    for (auto source : sources)
      if (selected(source)) advance(source, cutoff, cutoff, Reason::final, RecordingClock::now());
  }

 private:
  static std::size_t index(Source source) { return static_cast<std::size_t>(source); }
  bool selected(Source source) const { return audio_.level(source).state != State::unselected; }
  static RecordingAudioSource external(Source source) {
    return source == Source::system ? RecordingAudioSource::system : RecordingAudioSource::microphone;
  }

  void advance(Source source, Time closed, Time until, Reason reason, Point now) {
    if (!audio_.advance_gaps(attempt_, source, timeline_, closed, until, reason)) return;
    auto& lane = lanes_[index(source)];
    // At a stop a missing final tap does not prove the device failed.
    if (reason == Reason::final || lane.faulted || lane.last_end > until) return;
    fault(source, State::interrupted, {.kind = Kind::fault, .source = external(source),
          .reason = reason == Reason::capacity ? "gap_capacity" :
                    "source_timeout", .at = now});
  }

  void fault(Source source, State state, RecordingDiagnostic fact) {
    auto& lane = lanes_[index(source)];
    const bool changed = !lane.faulted || audio_.level(source).state != state;
    lane.faulted = true;
    lane.fault_at = std::max(lane.fault_at, fact.at);
    audio_.set_state(attempt_, source, state);
    post_(std::move(fact));
    if (changed) report(source);
  }

  void report(Source source, bool reset_peak = false) {
    if (!timeline_.recording()) return;
    const auto level = audio_.level(source);
    if (level.state == State::unselected || (level.state == State::waiting && !reset_peak)) return;
    auto& sent = lanes_[index(source)].notified;
    sent = std::max(sent + RecordingClock::duration{1}, RecordingClock::now());
    const auto status = level.state == State::available || level.state == State::waiting
                            ? RecordingAudioStatus::available :
                        level.state == State::unauthorized ? RecordingAudioStatus::permission_denied :
                        RecordingAudioStatus::unavailable;
    post_(RecordingAudioLevel{external(source), status,
                             status == RecordingAudioStatus::available ? level.peak : 0.f, sent});
  }

  std::uint64_t attempt_;
  Audio& audio_;
  const Timeline& timeline_;
  Post post_;
  std::array<Lane, 2> lanes_{};
  Point next_report_{};
};

}  // namespace hdrshot::windows_recording

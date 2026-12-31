#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace hdrshot::recording_media {

using Time = std::chrono::nanoseconds;
using FrameIndex = std::uint64_t;

struct Interval {
  Time begin;
  Time end;
};

// A mapping between two independently observed device/host clock anchors.
// Use one span for every packet split from the same continuous anchor interval.
struct DeviceSpan {
  FrameIndex first_device_frame;
  FrameIndex end_device_frame;
  Interval source_time;

  // Maps to the preceding integer nanosecond, as does the common output grid.
  [[nodiscard]] std::optional<Time> source_at(FrameIndex device_frame) const;
};

// One timeline per attempt. Source times share the same monotonic clock.
class Timeline {
 public:
  bool start(Time first_video_source_time);
  bool pause(Time requested_at, Time committed_through);
  bool resume(Time requested_at, Time current_protected_frame);
  bool stop(Time cutoff);

  [[nodiscard]] std::optional<Time> origin() const { return origin_; }
  [[nodiscard]] std::optional<Time> cutoff() const { return cutoff_; }
  [[nodiscard]] bool recording() const { return active_begin_.has_value() && !cutoff_; }
  [[nodiscard]] std::optional<Time> recording_begin() const { return recording() ? active_begin_ : std::nullopt; }
  [[nodiscard]] std::vector<Interval> intervals(Time through) const;
  [[nodiscard]] std::optional<Time> recorded_end(Time through) const;
  [[nodiscard]] std::optional<Time> map(Time source_time) const;
  [[nodiscard]] Time elapsed(Time through) const;

 private:
  std::optional<Time> origin_;
  std::optional<Time> active_begin_;
  std::optional<Time> closed_through_;
  std::optional<Time> cutoff_;
  std::vector<Interval> closed_;
};

enum class Source { system, microphone };
enum class SourceState { unselected, waiting, available, disconnected, unauthorized, interrupted };
enum class TrackKind { mix, system, microphone };

struct Selection {
  bool system{};
  bool microphone{};
  friend bool operator==(const Selection&, const Selection&) = default;
};

// One ordered generation history per source. Boundaries are on the same host
// clock as Timeline, intervals are half-open, and active silence counts as use.
class SourceIntervals {
 public:
  bool activate(std::uint64_t generation, Time at);
  bool close(std::uint64_t generation, Time at);
  [[nodiscard]] std::uint64_t current() const;
  [[nodiscard]] std::uint64_t generation_at(Time) const;
  [[nodiscard]] bool used_through(const Timeline&, Time through) const;

 private:
  friend class Audio;
  struct Span { Time end; std::uint64_t generation; };
  [[nodiscard]] std::optional<Interval> window(std::uint64_t generation) const;
  [[nodiscard]] Time next_boundary(Time) const;
  void discard_consumed(const std::vector<Interval>& valid, Time through);
  std::map<Time, Span> spans_;
  std::uint64_t last_generation_{};
  std::optional<Time> last_boundary_, first_used_;
  bool active_{};
};

struct Level {
  SourceState state{SourceState::unselected};
  float peak{};
};

struct Track {
  TrackKind kind;
  std::string_view name;
  unsigned channels;
  bool is_default;
  bool in_alternate_group;
};

[[nodiscard]] std::vector<Track> tracks_for(Selection);
[[nodiscard]] std::optional<float> peak_for(std::span<const float> samples);

struct QueueLimits {
  std::size_t sample_frames_per_source;
  std::size_t blocks_per_source;
};

struct DevicePacketTiming {
  DeviceSpan clock;
  FrameIndex first_device_frame;
};

struct PcmBlock {
  // Host-clock times of the first sample and the one-past-last sample for
  // an independently anchored block. For packets of a shared device span,
  // Audio derives these bounds from device_timing.
  Interval source_time;
  // Interleaved stereo for system audio and one lane for mono microphone.
  std::vector<float> interleaved;
  std::optional<DevicePacketTiming> device_timing{};
  std::uint64_t generation{};  // Required in dynamic mode, from the input callback.
  // Earliest provable original packet time on the source clock, before
  // correction, trimming or resampling. Unknown input is never castable.
  std::optional<Time> capture_floor{};
};

enum class PushResult { accepted, discarded, not_selected, obsolete, invalid, overlap, full };

struct Progress {
  std::optional<Time> video_through;
  // Source-time coverage up to the video boundary, in System, Microphone order.
  std::array<std::optional<Time>, 2> source_through;
  std::optional<Time> common_through;
};

struct MissingSample {
  Source source;
  Time source_time;
};

enum class GapReason { expired, capacity, final };

struct Gap {
  Source source;
  GapReason reason;
  Interval source_time;  // missing input in host time, excluding paused intervals
  FrameIndex first_frame;
  FrameIndex end_frame;  // exclusive, on the effective output grid
};

struct Batch {
  FrameIndex first_frame;  // effective PTS = first_frame / configured sample rate
  std::size_t frame_count;
  // Treat this as a submitted-media boundary only after the encoder accepts the
  // batch. The nominal end can exceed a known cut by a fraction of one sample.
  Time source_sample_end;
  std::vector<std::vector<float>> interleaved;  // same order as Audio::tracks()
  // By source (System, Microphone): zero-valued grid points before the first
  // eligible native tap of an active segment. These require proved coverage.
  std::array<std::size_t, 2> alignment_padding{};
  // Only the zero-filled output range in this batch. Report after successful
  // submission and clip to the final playable frame count on a revised stop.
  std::vector<Gap> gaps{};
  // Constant over this batch. Generation 0 means inactive in dynamic mode.
  // The sender allocates its own monotonic wire revision under its submit lock.
  std::uint8_t active_mask{};  // System=1, Microphone=2
  std::array<std::uint64_t, 2> source_generation{};
  // Earliest original time across all contributing native packets, including
  // real zero samples. A wholly synthetic batch uses its first grid point.
  std::optional<Time> capture_floor{};
};

// Cast uses a 48 kHz grid. No value means the entire batch must be withheld
// from cast output. Movie samples, meters and track selection are unaffected.
[[nodiscard]] std::optional<std::int64_t> cast_capture_floor_us(const Timeline&, const Batch&);

// Owned by one serial media thread for one attempt. Capture callbacks transfer
// or retain PCM in the platform's bounded ingress and retire before sealing.
// The caller supplies device-clock observations and all capacity/timeout policy.
class Audio {
 public:
  Audio(std::uint64_t attempt, Selection, unsigned sample_rate, QueueLimits);
  // Dynamic input. tracks() is the fixed in-memory layout [Mix, System,
  // Microphone], never the final MP4 layout. Both inputs start closed.
  Audio(std::uint64_t attempt, unsigned sample_rate, QueueLimits);
  bool activate(std::uint64_t attempt, Source, std::uint64_t generation, Time at);
  // Pass the OPEN generation being closed, not the next command number.
  bool close(std::uint64_t attempt, Source, std::uint64_t generation, Time at);
  [[nodiscard]] Selection used_through(const Timeline&, Time through) const;
  [[nodiscard]] std::uint64_t generation_at(Source, Time) const;
  // Skip only a proved all-off prefix. Returns the new absolute PCM cursor.
  FrameIndex advance_silent_through(const Timeline&, Time closed_through);
  [[nodiscard]] FrameIndex next_frame() const { return next_frame_; }
  Audio(const Audio&) = delete;
  Audio& operator=(const Audio&) = delete;

  [[nodiscard]] std::span<const Track> tracks() const { return tracks_; }
  [[nodiscard]] Level level(Source) const;
  // Dynamic meters accumulate the peak between UI ticks. Reading it once
  // resets only that source's peak, not its device/availability state.
  [[nodiscard]] Level take_level(Source);
  // Recheck queued PCM after T0 or a confirmed resume. Accepted blocks also
  // update their own meter, independent of PCM pulls and other sources.
  void refresh_levels(const Timeline&);
  [[nodiscard]] std::size_t queued_frames(Source) const;
  [[nodiscard]] std::size_t queued_blocks(Source) const;

  PushResult push(std::uint64_t attempt, Source, const Timeline&, PcmBlock);
  // Opt-in recovery path. Retain uncovered windows on their original clock.
  // On full, the caller still owns the payload and may retry the same packet.
  // An accepted clock window can contain alignment padding alone. Only
  // eligible native taps (including actual silence) allow a meter to recover.
  PushResult push_recovering(std::uint64_t attempt, Source, const Timeline&, PcmBlock&&,
                             bool* has_native_sample = nullptr, bool admitted_before_close = false);
  // Count packets discarded wholly or partly by the recovery path.
  [[nodiscard]] std::size_t clipped_packets(Source) const;
  // Earliest boundary that would free the requested space. No boundary if
  // already available or if the reservation itself exceeds the queue limits.
  [[nodiscard]] std::optional<Time> release_through(Source, std::size_t reserve_frames,
                                                    std::size_t reserve_blocks = 1) const;
  // Submit proven silence separately from a missing block or clock/endpoint
  // interruption. Status changes never manufacture coverage.
  PushResult prove_silence(std::uint64_t attempt, Source, const Timeline&, Interval, Time observed_through,
                           std::uint64_t generation = 0);
  // The source guarantees it has delivered all coverage available before this
  // watermark. Submit overlapping boundary packets in full before settling;
  // observing a later PCM block cannot settle a source.
  bool settle(std::uint64_t attempt, Source, Time through, std::uint64_t generation = 0);
  // Instead of settle: consume contiguous input up to closed_through and
  // commit missing ranges only up to expired_through. True iff a gap was
  // newly committed, which does not imply that the source is still down.
  bool advance_gaps(std::uint64_t attempt, Source, const Timeline&, Time closed_through,
                    Time expired_through, GapReason);
  bool set_state(std::uint64_t attempt, Source, SourceState, std::uint64_t generation = 0);
  bool seal(std::uint64_t attempt);

  // video_through must be a proven, protected source-time prefix. A known audio
  // gap can shorten it. A pause is crossed only if preceding active media is proved.
  [[nodiscard]] Progress progress(const Timeline&, Time video_through);
  // closed_through additionally guarantees that no future pause/resume will
  // be inserted before it. While awaiting a protected resume frame, hold this
  // boundary before any potential new segment.
  [[nodiscard]] std::optional<Batch> pull(const Timeline&, Time closed_through, std::size_t max_frames);
  // If a proved point no longer has a retained input, surface the source
  // and time for retry or terminal prefix handling.
  [[nodiscard]] std::optional<MissingSample> missing_sample() const { return missing_sample_; }
  // Recompute even after consumption. A tighter late stop can require the
  // platform to revise encoder/writer output already accepted.
  [[nodiscard]] FrameIndex target_frames(const Timeline&, Time through) const;

 private:
  struct Window {
    Interval source_time;
    std::shared_ptr<const PcmBlock> packet;
  };

  struct GapSpan {
    Time end;
    GapReason reason;
  };

  struct Expiry {
    Time through;
    GapReason reason;
    bool added{};
  };

  struct Input {
    std::size_t channels{};
    Level level;
    std::map<Time, Window> blocks;
    std::map<Time, GapSpan> gaps;
    std::size_t queued_frames{};
    std::size_t clipped_packets{};
    std::optional<Interval> metered;  // active-segment origin and latest observed packet end
    std::optional<Time> settled_through;
    std::optional<Time> covered_through;
    SourceIntervals intervals;
  };

  using Stereo = std::array<float, 2>;

  struct Sample {
    Stereo lanes{};
    bool alignment_padding{};
    const PcmBlock* native{};  // Borrowed until this pull retires consumed windows.
  };

  [[nodiscard]] bool current(std::uint64_t attempt) const { return attempt == attempt_ && !sealed_; }
  PushResult push_packet(std::uint64_t attempt, Source, const Timeline&, PcmBlock&&, bool* has_native_sample,
                         bool admitted_before_close = false);
  PushResult enqueue(Source, const Timeline&, PcmBlock&&, std::size_t frames, bool* has_native_sample);
  Time coverage(Input&, const std::vector<Interval>&, Expiry* = nullptr);
  [[nodiscard]] Progress progress(const std::vector<Interval>&);
  bool observe_level(Input&, const Window&, Time active_begin);
  void describe_gaps(Batch&, Source, Interval, Time effective_begin) const;
  // Causal zero-order hold on the common grid. No lookahead or fixed delay:
  // one source tap is held until the next, within the same active segment.
  [[nodiscard]] std::optional<Sample> sample(const Input&, Time active_begin, Time source_time) const;
  void discard_consumed(const Timeline&, const std::vector<Interval>&, Time through,
                        std::optional<Time> proved_through);

  const std::uint64_t attempt_;
  const unsigned sample_rate_;
  const QueueLimits limits_;
  std::array<Input, 2> inputs_;
  std::vector<Track> tracks_;
  std::optional<Time> discarded_through_;
  std::optional<MissingSample> missing_sample_;
  FrameIndex next_frame_{};
  bool sealed_{};
  bool dynamic_{};
};

}  // namespace hdrshot::recording_media

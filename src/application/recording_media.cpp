#include "application/recording_media.hpp"
#include "application/recording_mix.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace hdrshot::recording_media {
namespace {

constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000;

std::size_t source_index(Source source) {
  return static_cast<std::size_t>(source);
}

bool member(Interval interval, Time time) {
  return interval.begin <= time && time < interval.end;
}

FrameIndex frame_at_or_after(Time effective_time, unsigned rate) {
  const auto ticks = static_cast<std::uint64_t>(effective_time.count());
  const auto seconds = ticks / nanoseconds_per_second;
  const auto fraction = ticks % nanoseconds_per_second;
  return seconds * rate + (fraction * rate + nanoseconds_per_second - 1) / nanoseconds_per_second;
}

Time frame_time(FrameIndex frame, unsigned rate) {
  const auto seconds = frame / rate;
  const auto fraction = frame % rate;
  return Time{static_cast<Time::rep>(seconds * nanoseconds_per_second + fraction * nanoseconds_per_second / rate)};
}

std::optional<FrameIndex> nanosecond_span(Interval span) {
  if (span.begin >= span.end) return std::nullopt;
  const auto delta = static_cast<FrameIndex>(span.end.count()) - static_cast<FrameIndex>(span.begin.count());
  if (delta > static_cast<FrameIndex>(std::numeric_limits<Time::rep>::max())) return std::nullopt;
  return delta;
}

std::optional<Time> map_capture_floor(const Timeline& timeline, Time source) {
  // Validate the full span before Timeline::map subtracts signed durations.
  // A pause or a tighter cutoff can also invalidate a known packet time.
  const auto origin = timeline.origin();
  if (!origin || (source != *origin && !nanosecond_span({*origin, source}))) return std::nullopt;
  return timeline.map(source);
}

std::optional<Time> packet_capture_floor(const Timeline& timeline, const PcmBlock& packet) {
  if (!packet.capture_floor || !map_capture_floor(timeline, *packet.capture_floor)) return std::nullopt;
  // DeviceSpan may put the first native tap earlier than the reported
  // timestamp. Compare before clipping the packet to an admitted window.
  const auto first = packet.source_time.begin;
  if (first != *packet.capture_floor && !map_capture_floor(timeline, first)) return std::nullopt;
  return std::min(first, *packet.capture_floor);
}

// Computes floor(ticks * step / span) for 0 <= step <= span. Divide first
// and handle the uncommon overflow case without relying on a 128-bit type.
FrameIndex scale_floor(FrameIndex ticks, FrameIndex step, FrameIndex span) {
  const auto whole = ticks / span * step;
  const auto remainder = ticks % span;
  if (step == 0 || remainder <= std::numeric_limits<FrameIndex>::max() / step) {
    return whole + remainder * step / span;
  }

  FrameIndex quotient = 0;
  FrameIndex residue = 0;
  const auto add_residue = [&](FrameIndex value) {
    if (residue >= span - value) {
      residue -= span - value;
      ++quotient;
    } else {
      residue += value;
    }
  };
  for (auto bit = std::bit_width(step); bit != 0; --bit) {
    quotient *= 2;
    add_residue(residue);
    if (((step >> (bit - 1)) & 1U) != 0) add_residue(remainder);
  }
  return whole + quotient;
}

Time native_tap_time(const PcmBlock& block, FrameIndex frames, FrameIndex index) {
  if (block.device_timing) {
    const auto& device = *block.device_timing;
    // The full interval and packet indices were validated at admission.
    return *device.clock.source_at(device.first_device_frame + index);
  }
  const auto duration = static_cast<FrameIndex>((block.source_time.end - block.source_time.begin).count());
  return block.source_time.begin + Time{static_cast<Time::rep>(scale_floor(duration, index, frames))};
}

std::size_t native_tap_at_or_before(const PcmBlock& block, std::size_t frames, Time at) {
  const auto duration = static_cast<long double>((block.source_time.end - block.source_time.begin).count());
  const auto elapsed = static_cast<long double>((at - block.source_time.begin).count());
  const auto estimate = elapsed / duration * static_cast<long double>(frames);
  auto index = std::min(static_cast<std::size_t>(estimate), frames - 1);
  // The estimate is for addressing only. The canonical time test enforces
  // causality at the common grid point, including after a rounded packet end.
  while (index + 1 < frames && native_tap_time(block, frames, index + 1) <= at) ++index;
  while (index > 0 && native_tap_time(block, frames, index) > at) --index;
  return index;
}

std::span<const float> native_samples(const PcmBlock& block, std::size_t channels, Interval span) {
  if (span.begin >= span.end || block.interleaved.empty()) return {};
  if (span.begin == block.source_time.begin && span.end == block.source_time.end) return block.interleaved;
  const auto frames = block.interleaved.size() / channels;
  auto first = native_tap_at_or_before(block, frames, span.begin);
  if (native_tap_time(block, frames, first) < span.begin) ++first;
  const auto end = span.end == block.source_time.end
                       ? frames : native_tap_at_or_before(block, frames, span.end - Time{1}) + 1;
  if (first >= end) return {};
  return std::span{block.interleaved}.subspan(first * channels, (end - first) * channels);
}

}  // namespace

std::optional<std::int64_t> cast_capture_floor_us(const Timeline& timeline, const Batch& batch) {
  constexpr unsigned cast_rate = 48'000;
  if (!batch.capture_floor || !batch.frame_count) return std::nullopt;
  const auto mapped = map_capture_floor(timeline, *batch.capture_floor);
  if (!mapped) return std::nullopt;
  // Bound the grid before converting a frame index to signed nanoseconds.
  const auto end = frame_at_or_after(Time::max(), cast_rate);
  if (batch.first_frame >= end || batch.frame_count > end - batch.first_frame) return std::nullopt;
  const auto last = frame_time(batch.first_frame + batch.frame_count - 1, cast_rate);
  if (*timeline.origin() > Time::max() - last) return std::nullopt;
  const auto pts = frame_time(batch.first_frame, cast_rate);
  return std::chrono::floor<std::chrono::microseconds>(std::min(*mapped, pts)).count();
}

std::optional<Time> DeviceSpan::source_at(FrameIndex device_frame) const {
  const auto duration = nanosecond_span(source_time);
  if (!duration || first_device_frame >= end_device_frame ||
      device_frame < first_device_frame || device_frame > end_device_frame) {
    return std::nullopt;
  }
  const auto offset = scale_floor(*duration, device_frame - first_device_frame, end_device_frame - first_device_frame);
  return source_time.begin + Time{static_cast<Time::rep>(offset)};
}

bool Timeline::start(Time first_video_source_time) {
  if (origin_) return false;
  origin_ = first_video_source_time;
  active_begin_ = first_video_source_time;
  return true;
}

bool Timeline::pause(Time requested_at, Time committed_through) {
  if (!recording()) return false;
  const auto boundary = std::max({requested_at, committed_through, *active_begin_});
  if (*active_begin_ < boundary) closed_.push_back({*active_begin_, boundary});
  active_begin_.reset();
  closed_through_ = boundary;
  return true;
}

bool Timeline::resume(Time requested_at, Time current_protected_frame) {
  if (!closed_through_ || active_begin_ || cutoff_ ||
      current_protected_frame < std::max(requested_at, *closed_through_)) {
    return false;
  }
  active_begin_ = current_protected_frame;
  return true;
}

bool Timeline::stop(Time cutoff) {
  if (cutoff_ && cutoff >= *cutoff_) return false;
  cutoff_ = cutoff;
  return true;
}

std::vector<Interval> Timeline::intervals(Time through) const {
  if (cutoff_) through = std::min(through, *cutoff_);
  std::vector<Interval> result;
  result.reserve(closed_.size() + (active_begin_ ? 1 : 0));
  for (const auto& interval : closed_) {
    if (interval.begin >= through) break;
    result.push_back({interval.begin, std::min(interval.end, through)});
  }
  if (active_begin_ && *active_begin_ < through) result.push_back({*active_begin_, through});
  return result;
}

std::optional<Time> Timeline::recorded_end(Time through) const {
  if (cutoff_) through = std::min(through, *cutoff_);
  if (active_begin_ && *active_begin_ < through) return through;
  for (auto it = closed_.rbegin(); it != closed_.rend(); ++it) {
    if (it->begin < through) return std::min(it->end, through);
  }
  return std::nullopt;
}

std::optional<Time> Timeline::map(Time source_time) const {
  if (cutoff_ && source_time >= *cutoff_) return std::nullopt;
  Time effective{};
  for (const auto& interval : closed_) {
    if (source_time < interval.begin) return std::nullopt;
    if (member(interval, source_time)) return effective + (source_time - interval.begin);
    effective += interval.end - interval.begin;
  }
  if (active_begin_ && source_time >= *active_begin_) return effective + (source_time - *active_begin_);
  return std::nullopt;
}

Time Timeline::elapsed(Time through) const {
  if (cutoff_) through = std::min(through, *cutoff_);
  Time effective{};
  for (const auto& interval : closed_) {
    if (through <= interval.begin) break;
    effective += std::min(interval.end, through) - interval.begin;
  }
  if (active_begin_ && through > *active_begin_) effective += through - *active_begin_;
  return effective;
}

bool SourceIntervals::activate(std::uint64_t generation, Time at) {
  if (active_ || generation <= last_generation_ || (last_boundary_ && at < *last_boundary_) ||
      at == Time::max()) return false;
  spans_.emplace(at, Span{Time::max(), generation});
  active_ = true;
  last_generation_ = generation;
  last_boundary_ = at;
  return true;
}

bool SourceIntervals::close(std::uint64_t generation, Time at) {
  if (!active_ || generation != last_generation_ || at < *last_boundary_) return false;
  auto tail = std::prev(spans_.end());
  if (tail->first == at) spans_.erase(tail);
  else tail->second.end = at;
  active_ = false;
  last_boundary_ = at;
  return true;
}

std::uint64_t SourceIntervals::current() const {
  return active_ ? last_generation_ : 0;
}

std::uint64_t SourceIntervals::generation_at(Time at) const {
  const auto after = spans_.upper_bound(at);
  if (after == spans_.begin()) return 0;
  const auto& span = std::prev(after)->second;
  return at < span.end ? span.generation : 0;
}

Time SourceIntervals::next_boundary(Time at) const {
  const auto after = spans_.upper_bound(at);
  if (after != spans_.begin() && at < std::prev(after)->second.end) return std::prev(after)->second.end;
  return after != spans_.end() ? after->first : Time::max();
}

std::optional<Interval> SourceIntervals::window(std::uint64_t generation) const {
  for (auto it = spans_.rbegin(); it != spans_.rend(); ++it) {
    if (it->second.generation < generation) break;
    if (it->second.generation == generation) return Interval{it->first, it->second.end};
  }
  return std::nullopt;
}

bool SourceIntervals::used_through(const Timeline& timeline, Time through) const {
  if (!timeline.origin()) return false;
  if (timeline.cutoff()) through = std::min(through, *timeline.cutoff());
  if (first_used_) return *first_used_ < through;
  const auto valid = timeline.intervals(through);
  auto video = valid.begin();
  for (const auto& [begin, span] : spans_) {
    while (video != valid.end() && video->end <= begin) ++video;
    if (video == valid.end()) break;
    if (video->begin < span.end) return true;
  }
  return false;
}

void SourceIntervals::discard_consumed(const std::vector<Interval>& valid, Time through) {
  auto video = valid.begin();
  while (!spans_.empty() && spans_.begin()->second.end <= through) {
    const auto& [begin, span] = *spans_.begin();
    if (active_ && span.generation == last_generation_) break;
    if (!first_used_) {
      while (video != valid.end() && video->end <= begin) ++video;
      if (video != valid.end() && video->begin < span.end) first_used_ = std::max(begin, video->begin);
    }
    spans_.erase(spans_.begin());
  }
}

std::vector<Track> tracks_for(Selection selection) {
  std::vector<Track> tracks;
  const bool both = selection.system && selection.microphone;
  if (both) tracks.push_back({TrackKind::mix, "Mix", 2, true, true});
  if (selection.system) tracks.push_back({TrackKind::system, "System", 2, !both, both});
  if (selection.microphone) tracks.push_back({TrackKind::microphone, "Microphone", 1, !both, both});
  return tracks;
}

std::optional<float> peak_for(std::span<const float> samples) {
  if (samples.empty()) return std::nullopt;
  float peak{};
  for (float value : samples) {
    if (!std::isfinite(value)) return std::nullopt;
    peak = std::max(peak, std::abs(value));
  }
  return std::min(1.f, peak);
}

Audio::Audio(std::uint64_t attempt, Selection selection, unsigned sample_rate, QueueLimits limits)
    : attempt_(attempt), sample_rate_(sample_rate), limits_(limits), tracks_(tracks_for(selection)) {
  if (sample_rate_ == 0 || sample_rate_ > nanoseconds_per_second) {
    throw std::invalid_argument("recording PCM sample rate is outside the nanosecond time representation");
  }
  if (selection.system) {
    inputs_[0].channels = 2;
    inputs_[0].level.state = SourceState::waiting;
  }
  if (selection.microphone) {
    inputs_[1].channels = 1;
    inputs_[1].level.state = SourceState::waiting;
  }
}

Audio::Audio(std::uint64_t attempt, unsigned sample_rate, QueueLimits limits)
    : Audio(attempt, {true, true}, sample_rate, limits) {
  dynamic_ = true;
  for (auto& input : inputs_) input.level = {};
}

bool Audio::activate(std::uint64_t attempt, Source source, std::uint64_t generation, Time at) {
  if (!dynamic_ || !current(attempt) || source_index(source) >= inputs_.size() ||
      (discarded_through_ && at < *discarded_through_)) return false;
  auto& input = inputs_[source_index(source)];
  if (!input.intervals.activate(generation, at)) return false;
  // An earlier progress query may have looked ahead through an unused lane.
  // It must not prove samples for the new generation.
  if (input.covered_through && *input.covered_through > at) input.covered_through = at;
  if (input.settled_through && *input.settled_through > at) input.settled_through = at;
  input.level = {SourceState::available, 0.f};
  input.metered.reset();
  return true;
}

bool Audio::close(std::uint64_t attempt, Source source, std::uint64_t generation, Time at) {
  if (!dynamic_ || !current(attempt) || source_index(source) >= inputs_.size() ||
      (discarded_through_ && at < *discarded_through_)) return false;
  auto& input = inputs_[source_index(source)];
  if (!input.intervals.close(generation, at)) return false;
  input.level = {};
  input.metered.reset();
  // Preserve the pre-close window on its original device clock. Do not shorten
  // PcmBlock itself: that would rescale every sample of the retained prefix.
  auto erase = input.blocks.lower_bound(at);
  if (erase != input.blocks.begin()) {
    auto& prefix = std::prev(erase)->second.source_time;
    prefix.end = std::min(prefix.end, at);
  }
  while (erase != input.blocks.end()) {
    const auto& packet = erase->second.packet;
    if (packet.use_count() == 1) input.queued_frames -= packet->interleaved.size() / input.channels;
    erase = input.blocks.erase(erase);
  }
  input.gaps.erase(input.gaps.lower_bound(at), input.gaps.end());
  if (!input.gaps.empty()) input.gaps.rbegin()->second.end = std::min(input.gaps.rbegin()->second.end, at);
  if (input.covered_through && *input.covered_through > at) input.covered_through = at;
  if (input.settled_through && *input.settled_through > at) input.settled_through = at;
  return true;
}

Selection Audio::used_through(const Timeline& timeline, Time through) const {
  if (!dynamic_) return {inputs_[0].channels != 0, inputs_[1].channels != 0};
  return {inputs_[0].intervals.used_through(timeline, through),
          inputs_[1].intervals.used_through(timeline, through)};
}

std::uint64_t Audio::generation_at(Source source, Time at) const {
  return source_index(source) < inputs_.size() ? inputs_[source_index(source)].intervals.generation_at(at) : 0;
}

Level Audio::level(Source source) const {
  return inputs_[source_index(source)].level;
}

Level Audio::take_level(Source source) {
  auto& meter = inputs_[source_index(source)].level;
  return {meter.state, std::exchange(meter.peak, 0.f)};
}

std::size_t Audio::queued_frames(Source source) const {
  return inputs_[source_index(source)].queued_frames;
}

std::size_t Audio::queued_blocks(Source source) const {
  return inputs_[source_index(source)].blocks.size();
}

std::size_t Audio::clipped_packets(Source source) const {
  return inputs_[source_index(source)].clipped_packets;
}

std::optional<Time> Audio::release_through(Source source, std::size_t reserve_frames,
                                          std::size_t reserve_blocks) const {
  const auto& input = inputs_[source_index(source)];
  if (!input.channels || reserve_frames > limits_.sample_frames_per_source ||
      reserve_blocks > limits_.blocks_per_source) {
    return std::nullopt;
  }
  auto free_frames = limits_.sample_frames_per_source - input.queued_frames;
  auto free_blocks = limits_.blocks_per_source - input.blocks.size();
  if (free_frames >= reserve_frames && free_blocks >= reserve_blocks) return std::nullopt;

  // Windows in this serial queue are the only owners. The whole original
  // packet stays resident until its last remaining window can be released.
  std::map<const PcmBlock*, long> releasing;
  for (const auto& [begin, window] : input.blocks) {
    const auto& packet = window.packet;
    if (packet.use_count() == 1 || ++releasing[packet.get()] == packet.use_count()) {
      free_frames += packet->interleaved.size() / input.channels;
    }
    ++free_blocks;
    if (free_frames >= reserve_frames && free_blocks >= reserve_blocks) return window.source_time.end;
  }
  return std::nullopt;
}

PushResult Audio::push(std::uint64_t attempt, Source source, const Timeline& timeline, PcmBlock block) {
  return push_packet(attempt, source, timeline, std::move(block), nullptr);
}

PushResult Audio::push_recovering(std::uint64_t attempt, Source source, const Timeline& timeline, PcmBlock&& block,
                                  bool* has_native_sample, bool admitted_before_close) {
  bool unused{};
  if (!has_native_sample) has_native_sample = &unused;
  *has_native_sample = false;
  return push_packet(attempt, source, timeline, std::move(block), has_native_sample, admitted_before_close);
}

PushResult Audio::push_packet(std::uint64_t attempt, Source source, const Timeline& timeline,
                              PcmBlock&& block, bool* has_native_sample, bool admitted_before_close) {
  if (!current(attempt)) return PushResult::obsolete;
  if (source_index(source) >= inputs_.size()) return PushResult::invalid;
  if (dynamic_ && (!block.generation || (!admitted_before_close &&
      inputs_[source_index(source)].intervals.current() != block.generation))) return PushResult::obsolete;
  const auto channels = inputs_[source_index(source)].channels;
  if (channels == 0) return PushResult::not_selected;
  if (block.interleaved.empty() || block.interleaved.size() % channels != 0) return PushResult::invalid;
  const auto frames = block.interleaved.size() / channels;
  if (block.device_timing) {
    const auto& device = *block.device_timing;
    const auto& clock = device.clock;
    if (device.first_device_frame > clock.end_device_frame ||
        frames > clock.end_device_frame - device.first_device_frame) {
      return PushResult::invalid;
    }
    const auto begin = clock.source_at(device.first_device_frame);
    const auto end = clock.source_at(device.first_device_frame + frames);
    const auto duration = nanosecond_span(clock.source_time);
    if (!begin || !end || !duration || *duration < clock.end_device_frame - clock.first_device_frame) {
      return PushResult::invalid;
    }
    block.source_time = {*begin, *end};
  }
  return enqueue(source, timeline, std::move(block), frames, has_native_sample);
}

PushResult Audio::prove_silence(std::uint64_t attempt, Source source, const Timeline& timeline,
                               Interval interval, Time observed_through, std::uint64_t generation) {
  if (!current(attempt)) return PushResult::obsolete;
  if (source_index(source) >= inputs_.size()) return PushResult::invalid;
  if (dynamic_ && (!generation || generation != inputs_[source_index(source)].intervals.current()))
    return PushResult::obsolete;
  if (inputs_[source_index(source)].channels == 0) return PushResult::not_selected;
  if (interval.end > observed_through) return PushResult::invalid;
  return enqueue(source, timeline, {interval, {}, {}, generation}, 0, nullptr);
}

PushResult Audio::enqueue(Source source, const Timeline& timeline, PcmBlock&& block,
                          std::size_t frames, bool* has_native_sample) {
  const bool recovering = has_native_sample != nullptr;
  auto& input = inputs_[source_index(source)];
  auto [begin, end] = block.source_time;
  const auto duration = nanosecond_span(block.source_time);
  if (!duration || frames > *duration) {
    return PushResult::invalid;
  }
  if (dynamic_) {
    const auto bounds = input.intervals.window(block.generation);
    if (!bounds) return PushResult::obsolete;
    begin = std::max(begin, bounds->begin);
    end = std::min(end, bounds->end);
    if (begin >= end) return PushResult::discarded;
  }
  if (recovering) {
    if (timeline.origin()) begin = std::max(begin, *timeline.origin());
    if (timeline.cutoff()) end = std::min(end, *timeline.cutoff());
    if (discarded_through_) begin = std::max(begin, *discarded_through_);
    if (input.settled_through) begin = std::max(begin, *input.settled_through);
  } else {
    if ((timeline.origin() && end <= *timeline.origin()) || (timeline.cutoff() && begin >= *timeline.cutoff()) ||
        (discarded_through_ && end <= *discarded_through_)) {
      return PushResult::discarded;
    }
    if (input.settled_through && begin < *input.settled_through) return PushResult::obsolete;
  }

  if (begin >= end) {
    ++input.clipped_packets;
    return PushResult::discarded;
  }

  // First accepted input wins. Never re-time or duplicate the payload when a
  // late block straddles one or more previously accepted windows.
  std::vector<Interval> windows;
  auto next = input.blocks.lower_bound(begin);
  if (next != input.blocks.begin() && std::prev(next)->second.source_time.end > begin) --next;
  auto cursor = begin;
  for (; next != input.blocks.end() && next->first < end; ++next) {
    if (!recovering) return PushResult::overlap;
    if (cursor < next->first) windows.push_back({cursor, next->first});
    cursor = next->second.source_time.end;
  }
  if (cursor < end) windows.push_back({cursor, end});
  if (windows.empty()) {
    ++input.clipped_packets;
    return PushResult::discarded;
  }
  if (frames > limits_.sample_frames_per_source - input.queued_frames ||
      windows.size() > limits_.blocks_per_source - input.blocks.size()) {
    return PushResult::full;
  }
  if (!std::ranges::all_of(block.interleaved, [](float value) { return std::isfinite(value); })) {
    return PushResult::invalid;
  }
  if (windows.size() != 1 || windows.front().begin != block.source_time.begin ||
      windows.front().end != block.source_time.end) {
    ++input.clipped_packets;
  }
  if (recovering && block.interleaved.capacity() > block.interleaved.size()) {
    std::vector<float>(block.interleaved).swap(block.interleaved);
  }
  const auto packet = std::make_shared<const PcmBlock>(std::move(block));
  for (const auto window : windows) {
    const auto inserted = input.blocks.emplace_hint(next, window.begin, Window{window, packet});
    const auto active_begin = timeline.recording_begin();
    const bool current_input = !dynamic_ || input.intervals.current() == packet->generation;
    if (current_input && has_native_sample && !*has_native_sample) {
      const auto begin_tap = std::max(window.begin, active_begin.value_or(window.begin));
      *has_native_sample = !native_samples(*packet, input.channels, {begin_tap, window.end}).empty();
    }
    if (active_begin && current_input) observe_level(input, inserted->second, *active_begin);
  }
  input.queued_frames += frames;
  return PushResult::accepted;
}

bool Audio::settle(std::uint64_t attempt, Source source, Time through, std::uint64_t generation) {
  if (!current(attempt) || source_index(source) >= inputs_.size()) return false;
  auto& input = inputs_[source_index(source)];
  if (dynamic_) {
    const auto span = input.intervals.window(generation);
    if (!span || through <= span->begin) return false;
    through = std::min(through, span->end);
  }
  if (input.channels == 0 || (input.settled_through && through <= *input.settled_through)) return false;
  input.settled_through = through;
  return true;
}

bool Audio::advance_gaps(std::uint64_t attempt, Source source, const Timeline& timeline, Time closed_through,
                         Time expired_through, GapReason reason) {
  if (!current(attempt)) return false;
  auto& input = inputs_[source_index(source)];
  if (!input.channels) return false;
  const auto valid = timeline.intervals(closed_through);
  if (valid.empty()) return false;
  Expiry expiry{expired_through, reason};
  const auto through = coverage(input, valid, &expiry);
  if (!input.settled_through || through > *input.settled_through) input.settled_through = through;
  return expiry.added;
}

bool Audio::set_state(std::uint64_t attempt, Source source, SourceState state, std::uint64_t generation) {
  if (!current(attempt) || state == SourceState::unselected || source_index(source) >= inputs_.size()) return false;
  auto& input = inputs_[source_index(source)];
  if (dynamic_ && (!generation || generation != input.intervals.current())) return false;
  if (input.channels == 0) return false;
  input.level = {state, state == SourceState::available ? input.level.peak : 0.0F};
  return true;
}

bool Audio::seal(std::uint64_t attempt) {
  if (!current(attempt)) return false;
  sealed_ = true;
  return true;
}

Time Audio::coverage(Input& input, const std::vector<Interval>& intervals, Expiry* expiry) {
  for (const auto& interval : intervals) {
    auto position = std::max(interval.begin, input.covered_through.value_or(interval.begin));
    while (position < interval.end) {
      const auto end = dynamic_ ? std::min(interval.end, input.intervals.next_boundary(position)) : interval.end;
      if (dynamic_ && !input.intervals.generation_at(position)) {
        // A disabled lane is known silence, never a timeout or a source fault.
        position = end;
        input.covered_through = end;
        continue;
      }
      const auto settled = expiry ? end : std::min(end, input.settled_through.value_or(position));
      auto block = input.blocks.upper_bound(position);
      if (block != input.blocks.begin() && std::prev(block)->second.source_time.end > position) --block;
      while (position < settled) {
        if (block != input.blocks.end() && block->first <= position) {
          position = std::min(block->second.source_time.end, settled);
          ++block;
          continue;
        }
        if (!expiry || position >= expiry->through) break;
        auto gap_end = std::min(expiry->through, settled);
        if (block != input.blocks.end()) gap_end = std::min(gap_end, block->first);
        auto previous = input.gaps.rbegin();
        if (position > interval.begin && previous != input.gaps.rend() && previous->second.end == position &&
            previous->second.reason == expiry->reason) {
          previous->second.end = gap_end;
        } else {
          input.gaps.emplace_hint(input.gaps.end(), position, GapSpan{gap_end, expiry->reason});
        }
        expiry->added = true;
        position = gap_end;
      }
      input.covered_through = position;
      if (position < end) return position;
    }
  }
  return intervals.back().end;
}

Progress Audio::progress(const Timeline& timeline, Time video_through) {
  return progress(timeline.intervals(video_through));
}

Progress Audio::progress(const std::vector<Interval>& valid) {
  Progress result{};
  if (valid.empty()) return result;
  result.video_through = valid.back().end;
  result.common_through = result.video_through;
  for (std::size_t index = 0; index < inputs_.size(); ++index) {
    auto& input = inputs_[index];
    if (input.channels == 0) continue;
    const auto through = coverage(input, valid);
    result.source_through[index] = through;
    result.common_through = std::min(*result.common_through, through);
  }
  return result;
}

bool Audio::observe_level(Input& input, const Window& window, Time active_begin) {
  const auto span = window.source_time;
  const auto& block = *window.packet;
  if (dynamic_ && input.intervals.current() != block.generation) return false;
  const bool already_metered = input.metered && input.metered->begin == active_begin && span.end <= input.metered->end;
  if (span.end <= active_begin || already_metered ||
      (input.level.state != SourceState::waiting && input.level.state != SourceState::available)) {
    return false;
  }
  float peak = 0;
  if (!block.interleaved.empty()) {
    const auto samples = native_samples(block, input.channels, {std::max(active_begin, span.begin), span.end});
    const auto value = peak_for(samples);
    if (!value) return false;
    peak = *value;
  }
  if (dynamic_ && input.metered && input.metered->begin == active_begin)
    peak = std::max(peak, input.level.peak);
  input.metered = Interval{active_begin, span.end};
  input.level = {SourceState::available, peak};
  return true;
}

void Audio::refresh_levels(const Timeline& timeline) {
  const auto active_begin = timeline.recording_begin();
  if (sealed_) return;
  for (auto& input : inputs_) {
    if (dynamic_ && (!active_begin || !input.metered || input.metered->begin != *active_begin)) {
      input.level.peak = 0;
      input.metered.reset();
    }
    if (!active_begin) continue;
    if (dynamic_) {
      for (const auto& entry : input.blocks) observe_level(input, entry.second, *active_begin);
      continue;
    }
    const auto metered_end = (input.metered && input.metered->begin == *active_begin)
                                 ? input.metered->end : *active_begin;
    for (auto it = input.blocks.rbegin(); it != input.blocks.rend(); ++it) {
      if (it->second.source_time.end <= metered_end) {
        break;
      }
      if (observe_level(input, it->second, *active_begin)) break;
    }
  }
}

std::optional<Audio::Sample> Audio::sample(const Input& input, Time active_begin, Time source_time) const {
  if (input.channels == 0 || (dynamic_ && !input.intervals.generation_at(source_time))) return Sample{};
  const auto after = input.blocks.upper_bound(source_time);
  if (after == input.blocks.begin() || !member(std::prev(after)->second.source_time, source_time)) {
    const auto next = input.gaps.upper_bound(source_time);
    if (next != input.gaps.begin() && source_time < std::prev(next)->second.end) return Sample{};
    return std::nullopt;
  }
  const auto& window = std::prev(after)->second;
  const auto& block = *window.packet;
  if (block.interleaved.empty()) return Sample{};

  const auto frames = block.interleaved.size() / input.channels;
  const auto index = native_tap_at_or_before(block, frames, source_time);
  if (native_tap_time(block, frames, index) < std::max(active_begin, window.source_time.begin)) {
    // The clock interval is proved. An output grid point can precede the
    // first in-range native tap by part of one input period.
    return Sample{{}, true};
  }
  const auto first_lane = index * input.channels;
  return Sample{{block.interleaved[first_lane], block.interleaved[first_lane + input.channels - 1]}, false, &block};
}

void Audio::describe_gaps(Batch& batch, Source source, Interval interval, Time effective_begin) const {
  const auto& gaps = inputs_[source_index(source)].gaps;
  if (gaps.empty()) return;
  const auto source_at = [&](FrameIndex frame) {
    return interval.begin + (frame_time(frame, sample_rate_) - effective_begin);
  };
  const auto output_at = [&](Time source_time) {
    return frame_at_or_after(effective_begin + (source_time - interval.begin), sample_rate_);
  };
  const auto batch_end = batch.first_frame + batch.frame_count;
  auto gap = gaps.upper_bound(source_at(batch.first_frame));
  if (gap != gaps.begin()) --gap;
  for (; gap != gaps.end() && gap->first < interval.end; ++gap) {
    const auto begin = std::max(interval.begin, gap->first);
    const auto end = std::min(interval.end, gap->second.end);
    if (begin >= end) continue;
    const auto first_frame = output_at(begin);
    const auto end_frame = output_at(end);
    if (first_frame >= batch_end) break;
    if (first_frame == end_frame || end_frame <= batch.first_frame) continue;
    const Interval span{first_frame < batch.first_frame ? source_at(batch.first_frame) : begin,
                        end_frame > batch_end ? source_at(batch_end) : end};
    batch.gaps.push_back({source, gap->second.reason, span,
                          std::max(first_frame, batch.first_frame), std::min(end_frame, batch_end)});
  }
}

FrameIndex Audio::advance_silent_through(const Timeline& timeline, Time closed_through) {
  if (!dynamic_ || !timeline.origin()) return next_frame_;
  const auto valid = timeline.intervals(closed_through);
  const auto proof = progress(valid);
  Time effective_begin{};
  for (const auto& interval : valid) {
    if (!proof.common_through || interval.begin >= *proof.common_through) break;
    const auto end = std::min(interval.end, *proof.common_through);
    const auto effective_end = effective_begin + (end - interval.begin);
    const auto end_frame = frame_at_or_after(effective_end, sample_rate_);
    while (next_frame_ < end_frame) {
      const auto at = interval.begin + (frame_time(next_frame_, sample_rate_) - effective_begin);
      if (inputs_[0].intervals.generation_at(at) || inputs_[1].intervals.generation_at(at)) break;
      const auto next = std::min({end, inputs_[0].intervals.next_boundary(at),
                                  inputs_[1].intervals.next_boundary(at)});
      next_frame_ = frame_at_or_after(effective_begin + (next - interval.begin), sample_rate_);
    }
    if (next_frame_ < end_frame || end < interval.end) break;
    effective_begin = effective_end;
  }
  discard_consumed(timeline, valid, closed_through, proof.common_through);
  return next_frame_;
}

std::optional<Batch> Audio::pull(const Timeline& timeline, Time closed_through, std::size_t max_frames) {
  if (tracks_.empty() || !timeline.origin() || max_frames == 0) return std::nullopt;

  const auto valid = timeline.intervals(closed_through);
  const auto proof = progress(valid);
  missing_sample_.reset();
  Time effective_begin{};
  std::optional<Batch> result;
  for (const auto& interval : valid) {
    const auto effective_end = effective_begin + (interval.end - interval.begin);
    if (next_frame_ >= frame_at_or_after(effective_end, sample_rate_)) {
      effective_begin = effective_end;
      continue;
    }
    if (!proof.common_through || interval.begin >= *proof.common_through) break;
    auto allowed_end = std::min(*proof.common_through, interval.end);
    const auto first_time = interval.begin + (frame_time(next_frame_, sample_rate_) - effective_begin);
    if (dynamic_) {
      for (const auto& input : inputs_)
        allowed_end = std::min(allowed_end, input.intervals.next_boundary(first_time));
    }
    const auto end_frame = frame_at_or_after(effective_begin + (allowed_end - interval.begin), sample_rate_);
    if (end_frame <= next_frame_) break;

    const auto count = std::min<FrameIndex>(max_frames, end_frame - next_frame_);
    Batch batch{next_frame_, 0, {}, std::vector<std::vector<float>>(tracks_.size())};
    // Track the original packet of every actual tap, including held and zero
    // samples. A gap, an inactive source or alignment padding has no packet.
    // Check a packet only once per lane while its taps keep contributing.
    std::array<const PcmBlock*, 2> previous{};
    bool unknown = false;
    const auto contribute = [&](std::size_t index, const PcmBlock* packet) {
      if (!packet || previous[index] == packet || unknown) return;
      previous[index] = packet;
      const auto floor = packet_capture_floor(timeline, *packet);
      if (!floor) {
        unknown = true;
        batch.capture_floor.reset();
      } else if (!batch.capture_floor || *floor < *batch.capture_floor) {
        batch.capture_floor = floor;
      }
    };
    for (std::size_t index = 0; index < inputs_.size(); ++index) {
      const auto& input = inputs_[index];
      batch.source_generation[index] = input.intervals.generation_at(first_time);
      if (dynamic_ ? batch.source_generation[index] != 0 : input.channels != 0)
        batch.active_mask |= static_cast<std::uint8_t>(1U << index);
    }
    for (std::size_t index = 0; index < tracks_.size(); ++index) {
      batch.interleaved[index].reserve(count * tracks_[index].channels);
    }
    for (FrameIndex index = 0; index < count; ++index) {
      const auto source_time = interval.begin + (frame_time(next_frame_, sample_rate_) - effective_begin);
      const auto system = sample(inputs_[0], interval.begin, source_time);
      const auto microphone = sample(inputs_[1], interval.begin, source_time);
      if (!system || !microphone) {
        missing_sample_ = MissingSample{system ? Source::microphone : Source::system, source_time};
        break;
      }
      contribute(0, system->native);
      contribute(1, microphone->native);

      for (std::size_t track = 0; track < tracks_.size(); ++track) {
        auto& samples = batch.interleaved[track];
        switch (tracks_[track].kind) {
          case TrackKind::mix: {
            const auto combined = detail::mix(system->lanes, microphone->lanes[0]);
            samples.insert(samples.end(), combined.begin(), combined.end());
            break;
          }
          case TrackKind::system:
            samples.insert(samples.end(), system->lanes.begin(), system->lanes.end());
            break;
          case TrackKind::microphone:
            samples.push_back(microphone->lanes[0]);
            break;
        }
      }
      if (system->alignment_padding) ++batch.alignment_padding[0];
      if (microphone->alignment_padding) ++batch.alignment_padding[1];
      ++next_frame_;
      ++batch.frame_count;
    }
    if (batch.frame_count != 0) {
      if (!previous[0] && !previous[1]) batch.capture_floor = first_time;
      const auto fractional_end = next_frame_ % sample_rate_ * nanoseconds_per_second % sample_rate_;
      const auto rounded_end = frame_time(next_frame_, sample_rate_) + Time{fractional_end == 0 ? 0 : 1};
      batch.source_sample_end = interval.begin + (rounded_end - effective_begin);
      describe_gaps(batch, Source::system, {interval.begin, allowed_end}, effective_begin);
      describe_gaps(batch, Source::microphone, {interval.begin, allowed_end}, effective_begin);
      result = std::move(batch);
    }
    break;
  }
  discard_consumed(timeline, valid, closed_through, proof.common_through);
  return result;
}

void Audio::discard_consumed(const Timeline& timeline, const std::vector<Interval>& valid, Time through,
                             std::optional<Time> proved_through) {
  if (timeline.cutoff()) through = std::min(through, *timeline.cutoff());
  auto earliest_needed = through;
  Time effective_begin{};
  for (const auto& interval : valid) {
    const auto effective_end = effective_begin + (interval.end - interval.begin);
    if (next_frame_ < frame_at_or_after(effective_end, sample_rate_)) {
      earliest_needed = interval.begin + (frame_time(next_frame_, sample_rate_) - effective_begin);
      break;
    }
    effective_begin = effective_end;
  }
  if (proved_through && *proved_through < valid.back().end) {
    earliest_needed = std::min(earliest_needed, *proved_through);
  }
  if (earliest_needed >= *timeline.origin()) {
    discarded_through_ = std::max(earliest_needed, discarded_through_.value_or(earliest_needed));
  }
  const bool finished = timeline.cutoff() && earliest_needed == *timeline.cutoff();
  for (auto& input : inputs_) {
    if (dynamic_) input.intervals.discard_consumed(valid, earliest_needed);
    for (auto it = input.blocks.begin(); it != input.blocks.end();) {
      const auto& block = it->second;
      const auto span = block.source_time;
      const bool after_cutoff = timeline.cutoff() && span.begin >= *timeline.cutoff();
      const bool inactive = span.end <= through && std::ranges::none_of(valid, [&](Interval interval) {
        return interval.begin < span.end && span.begin < interval.end;
      });
      if (finished || (discarded_through_ && span.end <= *discarded_through_) || after_cutoff || inactive) {
        if (block.packet.use_count() == 1) {
          input.queued_frames -= block.packet->interleaved.size() / input.channels;
        }
        it = input.blocks.erase(it);
      } else {
        ++it;
      }
    }
    while (!input.gaps.empty() && (finished || input.gaps.begin()->second.end <= earliest_needed)) {
      input.gaps.erase(input.gaps.begin());
    }
  }
}

FrameIndex Audio::target_frames(const Timeline& timeline, Time through) const {
  const auto used = used_through(timeline, through);
  return used.system || used.microphone ? frame_at_or_after(timeline.elapsed(through), sample_rate_) : 0;
}

}  // namespace hdrshot::recording_media

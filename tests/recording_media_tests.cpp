#include "application/recording_media.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <numbers>
#include <string_view>
#include <utility>

using namespace hdrshot::recording_media;
using namespace std::chrono_literals;

namespace {

constexpr unsigned rate = 48'000;
constexpr std::uint64_t attempt = 17;

void require(bool condition, std::string_view message) {
  if (condition) return;
  std::cerr << message << '\n';
  std::exit(1);
}

bool equal(float input, float expected) {
  return std::abs(input - expected) <= 1e-6F;
}

PcmBlock constant(Interval time, std::size_t frames, float value, std::size_t channels = 1) {
  return {time, std::vector<float>(frames * channels, value)};
}

void require_batch(const std::optional<Batch>& batch, FrameIndex first, std::size_t frames) {
  require(batch && batch->first_frame == first && batch->frame_count == frames,
          "output sample range does not match the independent timeline");
}

void track_routing_and_signal() {
  Timeline timeline;
  require(timeline.start(2s), "accept hardware start time");
  constexpr auto make_system = [] {
    PcmBlock block{{2s, 3s}, {}};
    block.interleaved.reserve(2 * rate);
    for (unsigned frame = 0; frame != rate; ++frame) {
      const auto phase = 2.0 * std::numbers::pi * 440.0 * frame / rate;
      block.interleaved.push_back(static_cast<float>(0.25 * std::sin(phase)));
      block.interleaved.push_back(static_cast<float>(0.125 * std::sin(phase)));
    }
    return block;
  };
  constexpr auto make_microphone = [] {
    PcmBlock block{{2s, 3s}, {}};
    block.interleaved.reserve(rate);
    for (unsigned frame = 0; frame != rate; ++frame) {
      const auto phase = 2.0 * std::numbers::pi * 880.0 * frame / rate;
      block.interleaved.push_back(static_cast<float>(0.125 * std::sin(phase)));
    }
    return block;
  };

  for (const auto selection : {Selection{}, Selection{true, false}, Selection{false, true}, Selection{true, true}}) {
    Audio audio(attempt, selection, rate, {rate, 2});
    const auto tracks = audio.tracks();
    const bool both = selection.system && selection.microphone;
    const auto expected_count = both ? 3U : (selection.system || selection.microphone ? 1U : 0U);
    require(tracks.size() == expected_count, "selected sources determine 0/1/3 tracks");
    if (tracks.empty()) {
      require(!audio.pull(timeline, 3s, rate) && audio.target_frames(timeline, 3s) == 0,
              "muted recording produces no PCM");
      require(audio.level(Source::system).state == SourceState::unselected, "muted source has no meter");
      continue;
    }
    require(tracks.front().is_default, "first audio track is default");
    if (both) {
      require(tracks[0].kind == TrackKind::mix && tracks[0].name == "Mix" && tracks[0].channels == 2,
              "dual recording opens with stereo Mix");
      require(std::ranges::all_of(tracks, [](Track track) { return track.in_alternate_group; }) &&
                  !tracks[1].is_default && !tracks[2].is_default,
              "all dual tracks declare one alternate group and only Mix is default");
    } else {
      require(!tracks.front().in_alternate_group, "single audio track does not need an alternate group");
    }
    const auto system = make_system();
    const auto microphone = make_microphone();
    if (selection.system) {
      const auto track = tracks[both ? 1 : 0];
      require(track.kind == TrackKind::system && track.name == "System" && track.channels == 2,
              "System track is named stereo");
      require(audio.push(attempt, Source::system, timeline, system) == PushResult::accepted, "receive system signal");
      require(audio.settle(attempt, Source::system, 3s), "system input has arrived through 3 s");
    }
    if (selection.microphone) {
      const auto track = tracks[both ? 2 : 0];
      require(track.kind == TrackKind::microphone && track.name == "Microphone" && track.channels == 1,
              "Microphone track is named mono");
      require(audio.push(attempt, Source::microphone, timeline, microphone) == PushResult::accepted,
              "receive microphone signal");
      require(audio.settle(attempt, Source::microphone, 3s), "microphone input has arrived through 3 s");
    }
    const auto batch = audio.pull(timeline, 3s, rate);
    require_batch(batch, 0, rate);
    for (unsigned frame = 0; frame != rate; ++frame) {
      const auto left = system.interleaved[2 * frame];
      const auto right = system.interleaved[2 * frame + 1];
      const auto mic = microphone.interleaved[frame];
      if (selection.system) {
        const auto& pcm = batch->interleaved[both ? 1 : 0];
        require(equal(pcm[2 * frame], left) && equal(pcm[2 * frame + 1], right),
                "system track retains exact source signal and distinct channels");
      }
      if (selection.microphone) {
        require(equal(batch->interleaved[both ? 2 : 0][frame], mic),
                "microphone track retains exact source signal");
      }
      if (both) {
        const auto& mix = batch->interleaved[0];
        require(equal(mix[2 * frame], left + mic) && equal(mix[2 * frame + 1], right + mic),
                "normal Mix carries both tones with mono microphone centered");
      }
    }
    if (selection.system) {
      const auto level = audio.level(Source::system);
      require(level.state == SourceState::available && equal(level.peak, 0.25F),
              "system meter is the measured input peak");
    }
    if (selection.microphone) {
      require(equal(audio.level(Source::microphone).peak, 0.125F), "microphone meter is independent of system");
    }
  }

  Audio limited(attempt, {true, true}, rate, {rate, 2});
  require(limited.push(attempt, Source::system, timeline, constant({2s, 3s}, rate, 0.75F, 2)) == PushResult::accepted,
          "system peak accepted");
  require(limited.push(attempt, Source::microphone, timeline, constant({2s, 3s}, rate, 0.75F)) == PushResult::accepted,
          "microphone peak accepted");
  require(limited.settle(attempt, Source::system, 3s) && limited.settle(attempt, Source::microphone, 3s),
          "limiter inputs settled");
  const auto batch = limited.pull(timeline, 3s, rate);
  require_batch(batch, 0, rate);
  require(equal(batch->interleaved[0][0], 1.0F) && equal(batch->interleaved[1][0], 0.75F) &&
              equal(batch->interleaved[2][0], 0.75F),
          "over-full Mix is limited while source tracks remain intact");
  require(equal(limited.level(Source::system).peak, 0.75F), "meter follows actual changed source");
  require(limited.set_state(attempt, Source::system, SourceState::disconnected), "set device disconnection");
  require(limited.set_state(attempt, Source::microphone, SourceState::unauthorized), "set device denial");
  require(limited.level(Source::system).state == SourceState::disconnected &&
              limited.level(Source::microphone).state == SourceState::unauthorized,
          "silence, denial and disconnection are distinct");

  require(timeline.pause(3s, 3s), "pause freezes the measured peak");
  Audio paused(attempt, {true, false}, rate, {rate, 2});
  require(paused.push(attempt, Source::system, timeline, constant({2s, 3s}, rate, 0.5F, 2)) == PushResult::accepted &&
              paused.settle(attempt, Source::system, 3s), "late active PCM may still reach an encoder while paused");
  require_batch(paused.pull(timeline, 3s, rate), 0, rate);
  require(paused.level(Source::system).state == SourceState::waiting,
          "late pre-pause PCM does not change a frozen meter");
}

void half_open_intervals_and_sample_cuts() {
  Timeline timeline;
  require(timeline.start(1s) && !timeline.start(1100ms), "T0 cannot be renegotiated");
  require(timeline.pause(6s, 6s), "pause at effective 5 s");
  require(!timeline.resume(9s, 8999ms) && timeline.resume(9s, 9s), "resume only at current eligible source frame");
  require(timeline.stop(11s) && !timeline.stop(12s), "later stop cannot replace a locked cutoff");
  require(timeline.map(1s) == 0s && timeline.map(6s - 1ns) == 5s - 1ns && !timeline.map(6s) &&
              !timeline.map(8999ms) && timeline.map(9s) == 5s && !timeline.map(11s),
          "video mapping is half-open at each boundary");
  require(timeline.elapsed(8s) == 5s && timeline.elapsed(10s) == 6s && timeline.elapsed(12s) == 7s,
          "UI and prior cutoff queries use cumulative effective time");

  Audio audio(attempt, {false, true}, rate, {11 * rate, 4});
  auto input = constant({0s, 11s}, 11 * rate, 0.75F);
  std::fill_n(input.interleaved.begin() + rate, 5 * rate, 0.1F);
  std::fill_n(input.interleaved.begin() + 9 * rate, 2 * rate, 0.25F);
  require(audio.push(attempt, Source::microphone, timeline, std::move(input)) == PushResult::accepted,
          "accept a block spanning pre-T0, two active ranges and pause");
  require(audio.push(attempt, Source::microphone, timeline, constant({11s, 12s}, rate, 0.875F)) == PushResult::discarded,
          "cutoff and later samples do not occupy the queue");
  require(audio.settle(attempt, Source::microphone, 11s), "source proof reached the stop");
  const auto first = audio.pull(timeline, 11s, 8 * rate);
  require_batch(first, 0, 5 * rate);
  const auto second = audio.pull(timeline, 11s, 8 * rate);
  require_batch(second, 5 * rate, 2 * rate);
  require(std::ranges::all_of(first->interleaved[0], [](float value) { return equal(value, 0.1F); }) &&
              std::ranges::all_of(second->interleaved[0], [](float value) { return equal(value, 0.25F); }),
          "pre-start and pause sentinels never enter the output");
  require(!audio.pull(timeline, 12s, rate) && audio.target_frames(timeline, 12s) == 336'000,
          "effective source timeline contains exactly seven seconds");
  require(timeline.stop(10s) && timeline.elapsed(11s) == 6s && audio.target_frames(timeline, 11s) == 6 * rate,
          "a late source cutoff after the pause maps back to six effective seconds");

  Timeline multiple;
  require(multiple.start(0s) && multiple.pause(2s, 2s) && multiple.resume(3s, 3s) &&
              multiple.pause(4s, 4s) && multiple.resume(6s, 6s) && multiple.stop(7s) &&
              multiple.elapsed(7s) == 4s && multiple.map(6s) == 3s,
          "two gaps are removed from a historical query");
  Timeline committed;
  require(committed.start(0s) && committed.pause(5s, 5s + 20'834ns) && committed.stop(8s) &&
              committed.recorded_end(8s) == 5s + 20'834ns,
          "pause boundary covers already committed media and stops before any unconfirmed resume");
  Timeline paused;
  require(paused.start(0s) && paused.pause(2s, 2s) && paused.stop(3s) && paused.recorded_end(3s) == 2s,
          "stop while paused protects only the last nonempty active interval");

  Timeline fractional;
  require(fractional.start(0s) && fractional.pause(15us, 15us) && fractional.resume(30us, 30us) &&
              fractional.stop(45us), "sub-sample boundaries can accumulate on the common output grid");
  Audio short_audio(attempt, {false, true}, rate, {4, 1});
  require(short_audio.push(attempt, Source::microphone, fractional,
                           {{0us, 62'500ns}, {0.125F, 0.875F, 0.25F}}) == PushResult::accepted &&
              short_audio.settle(attempt, Source::microphone, 45us),
          "feed a resampling block with a pause sentinel between two active input samples");
  const auto left = short_audio.pull(fractional, 45us, 4);
  const auto right = short_audio.pull(fractional, 45us, 4);
  require_batch(left, 0, 1);
  require_batch(right, 1, 1);
  require(equal(left->interleaved[0][0], 0.125F) && right->interleaved[0][0] == 0.0F &&
              right->alignment_padding[1] == 1,
          "the recovery grid cannot borrow a pause-era or future tap before the first eligible native tap");

  Audio split(attempt, {false, true}, rate, {3, 2});
  require(split.push(attempt, Source::microphone, fractional, {{0us, 40us}, {0.125F, 0.875F}}) ==
              PushResult::accepted &&
              split.push(attempt, Source::microphone, fractional, {{40us, 60us}, {0.25F}}) ==
                  PushResult::accepted &&
              split.settle(attempt, Source::microphone, 45us),
          "the first eligible recovery sample can be in the adjacent callback packet");
  require_batch(split.pull(fractional, 45us, 4), 0, 1);
  const auto recovered = split.pull(fractional, 45us, 4);
  require_batch(recovered, 1, 1);
  require(recovered->interleaved == right->interleaved && recovered->alignment_padding == right->alignment_padding,
          "packet seams cannot change a recovery grid point or leak either side of a cut");

  Timeline identity;
  require(identity.start(0s), "exact grid identity fixture");
  Audio exact(attempt, {false, true}, rate, {3, 1});
  require(exact.push(attempt, Source::microphone, identity, {{0ns, 62'500ns}, {0.0F, 1.0F, 0.0F}}) ==
              PushResult::accepted && exact.settle(attempt, Source::microphone, 62'500ns),
          "an exact source grid and output grid align at fractional nanoseconds");
  const auto impulse = exact.pull(identity, 62'500ns, 3);
  require_batch(impulse, 0, 3);
  require(impulse->source_sample_end == 62'500ns &&
              impulse->interleaved[0] == std::vector<float>({0.0F, 1.0F, 0.0F}),
          "the common grid does not round away the original sample amplitude");

  Audio unavailable(attempt, {false, true}, rate, {1, 1});
  require(unavailable.push(attempt, Source::microphone, fractional, {{0us, 60us}, {0.125F}}) ==
              PushResult::accepted && unavailable.settle(attempt, Source::microphone, 45us),
          "the device can cover time without a valid native sample after a very short cut");
  require_batch(unavailable.pull(fractional, 45us, 4), 0, 1);
  const auto aligned = unavailable.pull(fractional, 45us, 4);
  require_batch(aligned, 1, 1);
  require(aligned->interleaved[0][0] == 0.0F && aligned->alignment_padding[1] == 1 &&
              !unavailable.missing_sample(),
          "positively covered sub-frame alignment padding is accounted for separately from an input gap");
}

void late_tail_and_earlier_stop() {
  for (const bool had_drained_before_correction : {false, true}) {
    Timeline timeline;
    require(timeline.start(9990ms) && timeline.stop(10s), "lock an initial exact cutoff");
    Audio audio(attempt, {true, true}, rate, {1000, 2});
    require(audio.push(attempt, Source::system, timeline, constant({9990ms, 10s}, 480, 0.125F, 2)) ==
                PushResult::accepted && audio.settle(attempt, Source::system, 10s),
            "system already reaches the initial stop");
    require(audio.progress(timeline, 10s).common_through == 9990ms && !audio.pull(timeline, 10s, 1000),
            "a late microphone block must be awaited before completing the shared PCM");
    auto late = constant({9990ms, 10010ms}, 960, 0.25F);
    std::fill(late.interleaved.begin() + 480, late.interleaved.end(), 0.875F);
    require(audio.push(attempt, Source::microphone, timeline, std::move(late)) == PushResult::accepted,
            "pre-cutoff microphone samples may arrive after stop");
    require(audio.progress(timeline, 10s).common_through == 9990ms,
            "arrival alone is not a source watermark");
    require(audio.settle(attempt, Source::microphone, 10s), "late source has completed through the cutoff");
    require(audio.progress(timeline, 10s).common_through == 10s, "both sources cover the initial effective cutoff");
    if (had_drained_before_correction) {
      const auto batch = audio.pull(timeline, 10s, 1000);
      require_batch(batch, 0, 480);
      require(std::ranges::all_of(batch->interleaved[2], [](float value) { return equal(value, 0.25F); }),
              "10 ms before original cutoff are kept and the sentinel after it is discarded");
    }
    require(timeline.stop(9995ms), "a delayed earlier cutoff supersedes the initial stop");
    require(audio.target_frames(timeline, 10s) == 240 && audio.progress(timeline, 10s).common_through == 9995ms,
            "historical sample count and retained prefix shrink even after consumption");
    require(audio.seal(attempt), "close current callback generation");
    require(!audio.settle(attempt, Source::microphone, 11s) &&
                audio.push(attempt, Source::microphone, timeline, constant({2s, 3s}, 1, 0.5F)) == PushResult::obsolete,
            "sealed attempts ignore later callbacks");
    const auto after = audio.pull(timeline, 10s, 1000);
    if (had_drained_before_correction) {
      require(!after, "late correction must not re-emit an earlier PCM prefix");
    } else {
      require_batch(after, 0, 240);
      require(std::ranges::all_of(after->interleaved[2], [](float value) { return equal(value, 0.25F); }),
              "queued shutdown drains only the corrected 5 ms");
    }
    require(audio.queued_blocks(Source::system) == 0 && audio.queued_blocks(Source::microphone) == 0,
            "the terminal drain releases both sides of a cross-cutoff block");
  }
  for (const auto stop : {1s - 1ns, 1s + 0ns}) {
    Timeline empty;
    require(empty.start(1s) && empty.stop(stop) && !empty.map(1s), "cutoff at or before T0 yields no media");
    Audio audio(attempt, {false, true}, rate, {4, 1});
    require(audio.target_frames(empty, 1s) == 0 && !audio.pull(empty, 1s, 4),
            "empty cutoff does not invent a PCM sample");
  }
}

void bounded_coverage_and_lifetime() {
  Timeline timeline;
  Audio audio(attempt, {true, true}, rate, {4800, 2});
  require(audio.push(attempt - 1, Source::system, timeline, constant({9s, 10s}, 2, 0.5F, 2)) ==
              PushResult::obsolete, "old capture attempt cannot enter a new queue");
  require(audio.push(attempt, Source::system, timeline, {{9s, 10s}, {0.5F}}) == PushResult::invalid,
          "malformed stereo cannot enter the queue");
  require(audio.push(attempt, Source::system, timeline, constant({9800ms, 9900ms}, 4800, 0.125F, 2)) ==
              PushResult::accepted, "PCM can be retained before T0");
  require(audio.push(attempt, Source::system, timeline, constant({9800ms, 9900ms}, 4800, 0.25F, 2)) ==
              PushResult::overlap, "duplicated PCM cannot replace an accepted packet");
  require(audio.push(attempt, Source::system, timeline, constant({9900ms, 10s}, 1, 0.25F, 2)) == PushResult::full,
          "per-source frame bound rejects overflow without affecting the other source");
  require(!audio.pull(timeline, 10s, 8), "pre-T0 PCM does not create a recording origin");
  require(timeline.start(9700ms), "first accepted frame fixes the origin");
  require(audio.prove_silence(attempt, Source::system, timeline, {9700ms, 9800ms}, 9799ms) ==
              PushResult::invalid, "future silence cannot form source coverage");
  require(audio.prove_silence(attempt, Source::system, timeline, {9700ms, 9800ms}, 10s) ==
              PushResult::accepted, "proven silence can arrive after a later active block");
  require(audio.prove_silence(attempt, Source::system, timeline, {9900ms, 10s}, 10s) == PushResult::full,
          "even zero-payload proofs obey the entry count bound");
  require(audio.prove_silence(attempt, Source::microphone, timeline, {9700ms, 9800ms}, 10s) ==
              PushResult::accepted, "one source's full queue does not block another source");
  require(audio.settle(attempt, Source::microphone, 10s) && audio.settle(attempt, Source::system, 10s),
          "source endpoint settling is independent");
  const auto proof = audio.progress(timeline, 10s);
  require(proof.video_through == 10s && proof.source_through[0] == 9900ms &&
              proof.source_through[1] == 9800ms && proof.common_through == 9800ms,
          "common proven prefix follows the first actual gap, even if notifications settled further");
  require(audio.push(attempt, Source::microphone, timeline, constant({9800ms, 9900ms}, 1, 0.25F)) ==
              PushResult::obsolete, "PCM arriving behind a sealed source watermark is explicitly stale");
  const auto zero = audio.pull(timeline, 10s, rate);
  require_batch(zero, 0, 4800);
  require(std::ranges::all_of(zero->interleaved[0], [](float value) { return value == 0.0F; }) &&
              audio.level(Source::microphone).state == SourceState::available && audio.level(Source::microphone).peak == 0,
          "verified past silence is actual zero PCM with an available source");
  require(!audio.pull(timeline, 10s, 100) && audio.queued_frames(Source::microphone) == 0 &&
              audio.queued_blocks(Source::microphone) == 0 && audio.queued_blocks(Source::system) == 1,
          "drain reclaims consumed blocks and does not fill a source hole");
  require(audio.set_state(attempt, Source::microphone, SourceState::interrupted) &&
              audio.level(Source::microphone).state == SourceState::interrupted &&
              audio.progress(timeline, 10s).common_through == 9800ms,
          "clock interruption creates no coverage and released blocks preserve historical watermarks");
  require(timeline.stop(9750ms) && audio.progress(timeline, 10s).common_through == 9750ms,
          "old data reclamation still permits historical earlier cutoff");

  Timeline fractional;
  require(fractional.start(0s), "fractional proof fixture starts at zero");
  Audio point(attempt, {false, true}, rate, {2, 2});
  require(point.push(attempt, Source::microphone, fractional, {{0ns, 1ns}, {0.125F}}) ==
              PushResult::accepted && point.settle(attempt, Source::microphone, 1ns),
          "feed coverage sufficient for one sample start but short of the command horizon");
  require_batch(point.pull(fractional, 10us, 1), 0, 1);
  require(point.push(attempt, Source::microphone, fractional, {{1ns, 10us}, {0.125F}}) ==
              PushResult::accepted && point.settle(attempt, Source::microphone, 10us) &&
              point.progress(fractional, 10us).common_through == 10us &&
              !point.pull(fractional, 10us, 1),
          "reading the final grid point must not drop source coverage needed before the next point");

  Timeline paused;
  require(paused.start(5s) && paused.pause(5s, 5s), "start paused with no retained active samples");
  Audio discard(attempt, {false, true}, rate, {8, 1});
  require(discard.push(attempt, Source::microphone, paused, constant({6s, 7s}, 8, 0.75F)) == PushResult::accepted,
          "don't discard PCM that may be after a still-pending resume");
  require(!discard.pull(paused, 7s, 8) && discard.queued_blocks(Source::microphone) == 0,
          "known pause-only blocks reclaim budget once the caller closes the command horizon");
  require(discard.push(attempt, Source::microphone, paused, constant({6s, 7s}, 8, 0.75F)) == PushResult::discarded,
          "known discarded audio cannot return through an out-of-order callback");
}

void anchored_drift() {
  Timeline timeline;
  require(timeline.start(0s), "drift fixture starts at zero");
  Audio audio(attempt, {true, true}, rate, {48'048, 2});
  constexpr unsigned device_mic_rate = 48'048;
  for (unsigned second = 0; second != 60; ++second) {
    const auto now = 1s * second;
    const auto finish = now + 1s;
    for (const auto source : {Source::microphone, Source::system}) {
      const unsigned device_rate = source == Source::microphone ? device_mic_rate : rate;
      const std::size_t channels = source == Source::microphone ? 1 : 2;
      const std::uint64_t start_frame = std::uint64_t{second} * device_rate;
      const DeviceSpan span{start_frame, start_frame + device_rate, {now, finish}};
      const auto midpoint = span.source_at(start_frame + device_rate / 2);
      require(midpoint == now + 500ms && span.source_at(start_frame + device_rate) == finish,
              "independent host anchors map both real frame positions to the same source time");
      auto later = constant({*midpoint, finish}, device_rate / 2, 0.0F, channels);
      later.device_timing = DevicePacketTiming{span, start_frame + device_rate / 2};
      auto earlier = constant({now, *midpoint}, device_rate / 2, 0, channels);
      earlier.device_timing = DevicePacketTiming{span, start_frame};
      std::fill_n(later.interleaved.begin(), channels, 0.5F);
      require(audio.push(attempt, source, timeline, std::move(later)) == PushResult::accepted &&
                  audio.push(attempt, source, timeline, std::move(earlier)) ==
                      PushResult::accepted &&
                  audio.settle(attempt, source, finish),
              "device PCM can arrive in reverse order and use anchored spans");
    }
    const auto pcm = audio.pull(timeline, finish, rate);
    require_batch(pcm, std::uint64_t{second} * rate, rate);
    require(equal(pcm->interleaved[1][2 * 24'000], 0.5F) && equal(pcm->interleaved[2][24'000], 0.5F) &&
                equal(pcm->interleaved[0][2 * 24'000], 1.0F) &&
                equal(pcm->interleaved[1][2 * 23'999], 0.0F) && equal(pcm->interleaved[2][23'999], 0.0F),
            "markers from different physical sample clocks meet at the same public frame");
    require(audio.queued_blocks(Source::system) == 0 && audio.queued_blocks(Source::microphone) == 0,
            "long recording does not accumulate past PCM blocks");
  }
  require(audio.target_frames(timeline, 60s) == 2'880'000 &&
              audio.progress(timeline, 60s).common_through == 60s,
          "2,880,000 and 2,882,880 native device samples share 60 s after anchor conversion");
  const DeviceSpan invalid{800, 799, {0s, 1s}};
  require(!invalid.source_at(799) && !DeviceSpan{0, 100, {4s, 3s}}.source_at(50),
          "bad clock anchors are rejected instead of using callback timestamps");
}

void packet_and_watermark_invariance() {
  Timeline timeline;
  require(timeline.start(0s), "2 Hz resampling fixture starts at zero");
  Audio whole(attempt, {false, true}, 4, {4, 2});
  require(whole.push(attempt, Source::microphone, timeline, {{0s, 2s}, {0, 0, 1, 1}}) == PushResult::accepted &&
              whole.settle(attempt, Source::microphone, 2s),
          "accept complete 2 Hz fixture");
  const auto together = whole.pull(timeline, 2s, 8);
  require_batch(together, 0, 8);

  Audio split(attempt, {false, true}, 4, {4, 2});
  require(split.push(attempt, Source::microphone, timeline, {{0s, 1s}, {0, 0}}) == PushResult::accepted &&
              split.push(attempt, Source::microphone, timeline, {{1s, 2s}, {1, 1}}) == PushResult::accepted &&
              split.settle(attempt, Source::microphone, 2s),
          "accept the same stream as two adjacent packets");
  const auto separate = split.pull(timeline, 2s, 8);
  require_batch(separate, 0, 8);

  Audio staged(attempt, {false, true}, 4, {4, 2});
  require(staged.push(attempt, Source::microphone, timeline, {{0s, 2s}, {0, 0, 1, 1}}) == PushResult::accepted &&
              staged.settle(attempt, Source::microphone, 1s),
          "accept the same stream with an earlier provisional watermark");
  const auto first = staged.pull(timeline, 2s, 8);
  require_batch(first, 0, 4);
  require(staged.settle(attempt, Source::microphone, 2s), "later watermark covers the remaining samples");
  const auto last = staged.pull(timeline, 2s, 8);
  require_batch(last, 4, 4);
  auto assembled = first->interleaved[0];
  assembled.insert(assembled.end(), last->interleaved[0].begin(), last->interleaved[0].end());
  require(together->interleaved == separate->interleaved && together->interleaved[0] == assembled,
          "the sample at 0.75 s and all other samples must be identical across packet and watermark choices");
  require(together->interleaved[0] == std::vector<float>({0, 0, 0, 0, 1, 1, 1, 1}),
          "causal output takes effect at the observed source tap, never before it");
}

void previously_encoded_prefix_matches_earlier_stop() {
  Timeline late;
  require(late.start(0s), "late stop fixture starts at zero");
  Audio seen(attempt, {false, true}, 4, {4, 1});
  require(seen.push(attempt, Source::microphone, late, {{0s, 2s}, {0, 0, 1, 1}}) == PushResult::accepted &&
              seen.settle(attempt, Source::microphone, 2s),
          "accept sentinel starting at native source time 1 s");
  const auto full = seen.pull(late, 2s, 8);
  require_batch(full, 0, 8);
  require(late.stop(900ms), "retroactive stop at 0.9 s arrives after the original PCM was emitted");
  const auto keep = seen.target_frames(late, 2s);
  require(keep == 4 && !seen.pull(late, 2s, 8), "shorten the output without repeating PCM");

  Timeline early;
  require(early.start(0s) && early.stop(900ms), "comparison knows the same cutoff before any pull");
  Audio clipped(attempt, {false, true}, 4, {4, 1});
  require(clipped.push(attempt, Source::microphone, early, {{0s, 2s}, {0, 0, 1, 1}}) == PushResult::accepted &&
              clipped.settle(attempt, Source::microphone, 2s),
          "comparison receives the same source data");
  const auto reference = clipped.pull(early, 2s, 8);
  require_batch(reference, 0, 4);
  require(std::equal(reference->interleaved[0].begin(), reference->interleaved[0].end(),
                     full->interleaved[0].begin()) &&
              std::ranges::all_of(reference->interleaved[0], [](float value) { return value == 0.0F; }),
          "shortening previously emitted PCM cannot leave any influence from native taps after the stop");
}

void meters_follow_their_own_source() {
  Timeline timeline;
  require(timeline.start(0s), "meter input has an active video origin");
  Audio audio(attempt, {true, true}, 4, {12, 4});
  const auto push_system = [&](Interval interval, float peak) {
    return audio.push(attempt, Source::system, timeline, constant(interval, 4, peak, 2));
  };
  require(push_system({0s, 1s}, 0.75F) == PushResult::accepted, "system input is already available");
  require(audio.level(Source::system).state == SourceState::available &&
              equal(audio.level(Source::system).peak, 0.75F) &&
              audio.level(Source::microphone).state == SourceState::waiting,
          "System meter reads actual PCM without waiting for the microphone, a watermark or a writer pull");
  require(!audio.pull(timeline, 1s, 4), "the same missing microphone still prevents Mix output");
  require(timeline.pause(1s, 1s) && push_system({1s, 2s}, 0.25F) == PushResult::accepted &&
              equal(audio.level(Source::system).peak, 0.75F),
          "new audio can arrive while both meter and media remain paused");
  require(timeline.resume(2s, 2s) && push_system({2s, 3s}, 0.5F) == PushResult::accepted &&
              equal(audio.level(Source::system).peak, 0.5F),
          "the first current source packet starts the meter after the confirmed resume");
  require(audio.push(attempt, Source::microphone, timeline, constant({1s, 2s}, 4, 0.875F)) ==
              PushResult::accepted && audio.level(Source::microphone).state == SourceState::waiting,
          "a late pause-era packet cannot drive a resumed source meter");

  require(timeline.pause(3s, 3s) &&
              audio.push(attempt, Source::microphone, timeline, constant({3s, 4s}, 4, 0.375F)) ==
                  PushResult::accepted && audio.level(Source::microphone).state == SourceState::waiting,
          "PCM received while a current frame is pending cannot change the paused meter");
  require(timeline.resume(3500ms, 3500ms), "confirm a protected frame while audio is already queued");
  audio.refresh_levels(timeline);
  require(audio.level(Source::microphone).state == SourceState::available &&
              equal(audio.level(Source::microphone).peak, 0.375F),
          "confirmed resume reads the eligible part of its queued PCM without a writer pull");

  Timeline crossed;
  require(crossed.start(0s), "same packet may cross multiple active segments");
  Audio retained(attempt, {false, true}, 4, {4, 1});
  require(retained.push(attempt, Source::microphone, crossed, {{0s, 4s}, {0.875F, 0.75F, 0.5F, 0.25F}}) ==
              PushResult::accepted && equal(retained.level(Source::microphone).peak, 0.875F),
          "meter the original observed packet");
  require(crossed.pause(1s, 1s) && crossed.resume(3s, 3s), "confirm the new active segment");
  retained.refresh_levels(crossed);
  require(equal(retained.level(Source::microphone).peak, 0.25F),
          "a confirmed resume reconsiders a retained cross-cut block using only the new active segment");
}

void converts_44k1_to_48k_without_device_clock() {
  constexpr unsigned input_rate = 44'100;
  Timeline timeline;
  require(timeline.start(0s), "sample-rate conversion starts with coincident source clocks");
  Audio audio(attempt, {false, true}, rate, {input_rate, 1});
  auto captured = constant({0s, 1s}, input_rate, 0);
  const auto radians = 2 * std::numbers::pi * 440;
  for (unsigned frame = 0; frame < input_rate; ++frame) {
    captured.interleaved[frame] = static_cast<float>(std::sin(radians * frame / input_rate));
  }

  require(audio.push(attempt, Source::microphone, timeline, captured) == PushResult::accepted &&
              audio.settle(attempt, Source::microphone, 1s),
          "receive a normalized 44.1 kHz signal");
  const auto result = audio.pull(timeline, 1s, rate);
  require_batch(result, 0, rate);
  for (unsigned frame = 0; frame < rate; ++frame) {
    const auto expected_tap = static_cast<std::uint64_t>(frame) * input_rate / rate;
    require(result->interleaved[0][frame] == captured.interleaved[expected_tap],
            "the output uses the latest eligible 44.1 kHz tap");
  }
}

void device_anchor_preserves_equal_rate_impulse() {
  for (const auto origin : {0ns, -37ms + 19ns, 37ms + 19ns}) {
    constexpr FrameIndex device_first = 17'000;
    constexpr std::size_t pulse_at = 128;
    const DeviceSpan clock{device_first, device_first + rate, {origin, origin + 1s}};
    const auto split_at = clock.source_at(device_first + pulse_at);
    require(split_at == origin + 2'666'666ns, "all device packet anchors use the same floor as the output grid");
    Timeline timeline;
    require(timeline.start(origin), "equal-rate fixture starts on a mapped native tap");

    Audio whole(attempt, {false, true}, rate, {rate, 2});
    auto impulse = constant({origin, origin + 1s}, rate, 0);
    impulse.interleaved[pulse_at] = 1.0F;
    require(whole.push(attempt, Source::microphone, timeline, impulse) == PushResult::accepted &&
                whole.settle(attempt, Source::microphone, origin + 1s),
            "accept a 48 kHz impulse in a single packet");
    const auto reference = whole.pull(timeline, origin + 1s, rate);
    require_batch(reference, 0, rate);
    require(reference->interleaved[0][pulse_at] == 1.0F, "whole packet keeps the original impulse");

    Audio split(attempt, {false, true}, rate, {rate, 2});
    auto tail = constant({*split_at, origin + 1s}, rate - pulse_at, 0);
    tail.interleaved.front() = 1.0F;
    require(split.push(attempt, Source::microphone, timeline, constant({origin, *split_at}, pulse_at, 0)) ==
                PushResult::accepted &&
                split.push(attempt, Source::microphone, timeline, std::move(tail)) == PushResult::accepted &&
                split.settle(attempt, Source::microphone, origin + 1s),
            "accept the identical 48 kHz stream split at the impulse");
    const auto partitioned = split.pull(timeline, origin + 1s, rate);
    require_batch(partitioned, 0, rate);
    require(partitioned->interleaved == reference->interleaved,
            "splitting on a rounded device anchor must retain the sample at the same equal-rate grid point");
  }
}

void shared_device_clock_is_packet_invariant() {
  for (const auto origin : {-37ms + 19ns, 37ms + 19ns}) {
    for (const auto native_rate : {44'100U, rate}) {
      for (const auto span_length : {1s + 0ns, 1s + 13ns}) {
        constexpr FrameIndex first_device = 31'401;
        const DeviceSpan clock{first_device, first_device + native_rate, {origin, origin + span_length}};
        const auto independent_time = [&](FrameIndex sample) {
          return origin + Time{static_cast<Time::rep>(sample * static_cast<FrameIndex>(span_length.count()) / native_rate)};
        };
        Timeline timeline;
        require(timeline.start(origin), "start at a nonzero source and device origin");
        const std::array<std::size_t, 9> divisions{0, 1, 127, 128, 129, 4093, 20'123, native_rate - 3, native_rate};
        std::vector<float> source(native_rate);
        for (std::size_t sample = 0; sample < source.size(); ++sample) {
          source[sample] = static_cast<float>(static_cast<int>(sample % 17) - 8) / 8.0F;
        }
        Audio whole(attempt, {false, true}, rate, {native_rate, divisions.size()});
        require(whole.push(attempt, Source::microphone, timeline, {{}, source, DevicePacketTiming{clock, first_device}}) ==
                    PushResult::accepted && whole.settle(attempt, Source::microphone, origin + span_length),
                "derive the complete block from the true device clock");
        const auto reference = whole.pull(timeline, origin + 1s, rate);
        require_batch(reference, 0, rate);
        FrameIndex native_sample = 0;
        for (FrameIndex output = 0; output < rate; ++output) {
          const auto at = origin + Time{static_cast<Time::rep>(output * 1'000'000'000ULL / rate)};
          while (native_sample + 1 < native_rate && independent_time(native_sample + 1) <= at) ++native_sample;
          require(reference->interleaved[0][output] == source[native_sample], "read exactly the independent native tap");
        }

        Audio split(attempt, {false, true}, rate, {native_rate, divisions.size()});
        for (auto piece = divisions.size() - 1; piece != 0; --piece) {
          const auto begin = divisions[piece - 1];
          const auto end = divisions[piece];
          require(clock.source_at(first_device + begin) == independent_time(begin) &&
                      clock.source_at(first_device + end) == independent_time(end),
                  "both packet ends align with the independent integer clock");
          const std::span samples(source.data() + begin, end - begin);
          require(split.push(attempt, Source::microphone, timeline,
                             {{}, {samples.begin(), samples.end()}, DevicePacketTiming{clock, first_device + begin}}) ==
                      PushResult::accepted,
                  "out-of-order packets use the same unrounded device indices and anchors");
        }
        std::vector<float> output;
        for (const auto limit : {independent_time(128), independent_time(20'123), origin + span_length}) {
          require(split.settle(attempt, Source::microphone, limit), "advance temporary source coverage");
          while (const auto block = split.pull(timeline, origin + 1s, 137)) {
            require(block->first_frame == output.size(), "partial pulls retain continuous common-grid addresses");
            output.insert(output.end(), block->interleaved[0].begin(), block->interleaved[0].end());
          }
        }
        require(output == reference->interleaved[0],
                "44.1/48 kHz device clock produces identical PCM across cuts and partial watermarks");
      }
    }
  }

  const auto full = FrameIndex{1} << 61;
  const DeviceSpan wide{0, full, {0ns, Time{static_cast<Time::rep>(2 * full - 1)}}};
  require(wide.source_at(full / 2 + 7) == Time{static_cast<Time::rep>(full + 13)} &&
              wide.source_at(full) == wide.source_time.end,
          "portable wide timestamp conversion retains exact floor without an overflowing product");
}

void device_clock_obeys_exact_media_cutoff() {
  constexpr FrameIndex device_first = 311;
  constexpr auto origin = 11ms + 13ns;
  const DeviceSpan clock{device_first, device_first + rate, {origin, origin + 1s}};
  auto input = constant({}, rate, 0);
  input.device_timing = DevicePacketTiming{clock, device_first};
  input.interleaved[128] = 1.0F;
  input.interleaved[129] = 0.25F;
  require(clock.source_at(device_first + 128) == origin + 2'666'666ns, "cut fixture has a noninteger native timestamp");
  for (const auto delta : {-1ns, 0ns, 1ns}) {
    const auto cutoff = origin + 2'666'666ns + delta;
    Timeline timeline;
    require(timeline.start(origin) && timeline.stop(cutoff), "install the independently known strict cutoff");
    Audio audio(attempt, {false, true}, rate, {rate, 1});
    require(audio.push(attempt, Source::microphone, timeline, input) == PushResult::accepted &&
                audio.settle(attempt, Source::microphone, origin + 1s),
            "settled native block spans the cutoff");
    const auto batch = audio.pull(timeline, origin + 1s, rate);
    require_batch(batch, 0, delta > 0ns ? 129 : 128);
    require(batch->interleaved[0].back() == (delta > 0ns ? 1.0F : 0.0F),
            "adjacent integer cutoffs never admit a native tap at the exclusive right edge");
  }

  Timeline paused;
  require(paused.start(origin) && paused.pause(origin + 2625us, origin + 2625us) &&
              paused.resume(origin + 2687500ns, origin + 2687500ns),
          "exclude the pulse in the gap between exact output grid points");
  Audio audio(attempt, {false, true}, rate, {rate, 1});
  require(audio.push(attempt, Source::microphone, paused, input) == PushResult::accepted &&
              audio.settle(attempt, Source::microphone, origin + 1s),
          "one device block carries the two active media ranges and the paused pulse");
  const auto first = audio.pull(paused, origin + 1s, rate);
  const auto last = audio.pull(paused, origin + 1s, rate);
  require_batch(first, 0, 126);
  require(last && last->first_frame == 126 && last->interleaved[0].front() == 0.25F &&
              std::ranges::none_of(last->interleaved[0], [](float value) { return value == 1.0F; }),
          "the recovery tap stays exact without carrying a preceding paused tap into the new segment");
}

void require_gap(const Gap& actual, Source source, GapReason reason, Interval span,
                 FrameIndex first, FrameIndex end) {
  require(actual.source == source && actual.reason == reason && actual.source_time.begin == span.begin &&
              actual.source_time.end == span.end && actual.first_frame == first && actual.end_frame == end,
          "missing input must map to exactly its own half-open source and output ranges");
}

void late_packets_and_silence() {
  Timeline timeline;
  Audio inactive(attempt, {false, false}, rate, {1, 1});
  Audio strict(attempt, {true, false}, rate, {rate, 2});
  constexpr auto system = Source::system;
  constexpr auto mic = Source::microphone;
  require(!strict.advance_gaps(attempt, system, timeline, 1s, 1s, GapReason::expired) && timeline.start(0s),
          "no gap before the first frame");
  require(!inactive.advance_gaps(attempt, mic, timeline, 1s, 1s, GapReason::expired) &&
              inactive.push_recovering(attempt, mic, timeline, {{0s, 1s}, {0.5F}}) == PushResult::not_selected &&
              !inactive.pull(timeline, 1s, rate), "gaps never create unselected tracks");
  require(strict.push(attempt, system, timeline, constant({0s, 500ms}, 24'000, 0.25F, 2)) == PushResult::accepted &&
              strict.push(attempt, system, timeline, constant({501ms, 1s}, 23'952, 0.5F, 2)) == PushResult::accepted &&
              strict.settle(attempt, system, 1s), "legacy caller still settles explicitly");
  require_batch(strict.pull(timeline, 1s, rate), 0, 24'000);
  require(!strict.pull(timeline, 1s, rate) && strict.queued_frames(system) == 23'952,
          "a strict source still stops at the first 1 ms hole");

  enum class Repair { late, expired, silence };
  for (bool both : {false, true}) {
    for (auto repair : {Repair::late, Repair::expired, Repair::silence}) {
      Audio audio(attempt, {true, both}, rate, {rate, 3});
      auto send = [&](Interval interval, std::size_t frames, float value) {
        return audio.push_recovering(attempt, system, timeline, constant(interval, frames, value, 2));
      };
      require(send({510ms, 1s}, 23'520, 0.5F) == PushResult::accepted &&
                  send({0s, 500ms}, 24'000, 0.25F) == PushResult::accepted &&
                  !audio.advance_gaps(attempt, system, timeline, 1s, 500ms, GapReason::expired),
              "the open hole permits out-of-order reception");
      if (both) {
        require(audio.push_recovering(attempt, mic, timeline, constant({0s, 1s}, rate, 0.125F)) ==
                    PushResult::accepted && !audio.advance_gaps(attempt, mic, timeline, 1s, 0s, GapReason::expired) &&
                    audio.progress(timeline, 1s).source_through[1] == 1s,
                "the other source advances independently");
      }
      require_batch(audio.pull(timeline, 1s, rate), 0, 24'000);
      require(!audio.advance_gaps(attempt - 1, system, timeline, 1s, 1s, GapReason::expired) &&
                  !audio.pull(timeline, 1s, rate), "an old attempt cannot expire an open hole");
      const Interval missing{500ms, 510ms};
      if (repair == Repair::expired) {
        require(audio.advance_gaps(attempt, system, timeline, 1s, 505ms, GapReason::expired) &&
                    audio.advance_gaps(attempt, system, timeline, 1s, 510ms, GapReason::expired) &&
                    send(missing, 480, 0.75F) == PushResult::discarded, "a closed hole rejects late input");
      } else if (repair == Repair::silence) {
        require(audio.prove_silence(attempt, system, timeline, missing, 1s) == PushResult::accepted,
                "proved silence can arrive out of order");
      } else {
        require(send(missing, 480, 0.75F) == PushResult::accepted, "late original input precedes expiry");
      }
      require(!audio.advance_gaps(attempt, system, timeline, 1s, 1s, GapReason::expired) && audio.seal(attempt) &&
                  !audio.advance_gaps(attempt, system, timeline, 2s, 2s, GapReason::final) &&
                  send({1s, 2s}, 1, 0.25F) == PushResult::obsolete, "expiry is idempotent and sealing final");
      const auto tail = audio.pull(timeline, 1s, rate);
      require_batch(tail, 24'000, 24'000);
      require(tail->gaps.size() == (repair == Repair::expired ? 1U : 0U) && !audio.missing_sample(),
              "a real zero and an expired hole have different evidence");
      if (!tail->gaps.empty()) require_gap(tail->gaps[0], system, GapReason::expired, missing, 24'000, 24'480);
      for (std::size_t i = 0; i < tail->frame_count; ++i) {
        const auto expected = i < 480 ? (repair == Repair::late ? 0.75F : 0.0F) : 0.5F;
        require(tail->interleaved[both ? 1 : 0][2 * i] == expected &&
                    (!both || (tail->interleaved[2][i] == 0.125F && tail->interleaved[0][2 * i] == expected + 0.125F)),
                "recovery preserves late PCM, the healthy channel and the following 490 ms");
      }
    }
  }
}

void clipped_recovery_windows() {
  Timeline timeline;
  constexpr auto mic = Source::microphone;
  require(timeline.start(0s), "begin fractional overlap case");
  Audio trailing(attempt, {false, true}, 8, {2, 2});
  bool has_sample = true;
  require(trailing.advance_gaps(attempt, mic, timeline, 500ms, 500ms, GapReason::expired) &&
              trailing.push_recovering(attempt, mic, timeline, {{0s, 1s}, {0.99F}}, &has_sample) ==
                  PushResult::accepted && !has_sample &&
              trailing.push_recovering(attempt, mic, timeline, {{1s, 2s}, {0.0F}}, &has_sample) ==
                  PushResult::accepted && has_sample,
          "a clipped window with only alignment padding cannot restore a source, an actual zero tap can");
  Audio audio(attempt, {false, true}, 8, {9, 3});
  auto crossing = [] {
    return PcmBlock{{}, {0.99F, 0.99F, 0.2F, 0.3F, 0.99F, 0.4F, 0.5F, 0.6F},
                    DevicePacketTiming{{100, 108, {0s, 2s}}, 100}};
  };
  const auto middle = [] { return constant({850ms, 1100ms}, 1, 0.45F); };
  require(audio.push_recovering(attempt - 1, mic, timeline, crossing()) == PushResult::obsolete &&
              audio.push_recovering(attempt, mic, timeline, {{0s, 1s}, {std::numeric_limits<float>::infinity()}}) ==
                  PushResult::invalid &&
              audio.push_recovering(attempt, mic, timeline, {{}, {0.5F}, DevicePacketTiming{{10, 11, {0s, 1s}}, 11}}) ==
                  PushResult::invalid, "recovery preserves generation, signal and clock validation");
  require(audio.set_state(attempt, mic, SourceState::interrupted) &&
              audio.advance_gaps(attempt, mic, timeline, 300ms, 2s, GapReason::expired) &&
              audio.progress(timeline, 2s).common_through == 300ms &&
              audio.level(mic).state == SourceState::interrupted && audio.level(mic).peak == 0.0F,
          "expiry cannot exceed the closed boundary or restore the meter");
  require(audio.push_recovering(attempt, mic, timeline, middle()) == PushResult::accepted &&
              audio.push_recovering(attempt, mic, timeline, middle()) == PushResult::discarded &&
              audio.push_recovering(attempt, mic, timeline, crossing()) == PushResult::accepted &&
              audio.clipped_packets(mic) == 2 && audio.queued_blocks(mic) == 3 && audio.queued_frames(mic) == 9,
          "two uncovered windows share one retained device packet and preserve the first input");
  require(audio.level(mic).state == SourceState::interrupted &&
              audio.set_state(attempt, mic, SourceState::available), "only the adapter can confirm source recovery");
  audio.refresh_levels(timeline);
  require(audio.level(mic).peak == 0.6F && audio.release_through(mic, 0) == 850ms &&
              audio.release_through(mic, 1) == 1100ms && audio.release_through(mic, 2) == 2s,
          "meter ignores clipped sentinels and capacity counts the shared payload until the last window");
  require(!audio.advance_gaps(attempt, mic, timeline, 2s, 2s, GapReason::final), "no gaps inside admitted windows");
  const auto first = audio.pull(timeline, 2s, 7);
  require_batch(first, 0, 7);
  require(first->interleaved[0] == std::vector<float>{0, 0, 0, 0, 0.2F, 0.2F, 0.3F} &&
              first->alignment_padding[1] == 1 && first->gaps.size() == 1 &&
              audio.queued_blocks(mic) == 2 && audio.queued_frames(mic) == 9,
          "grid alignment after clipping is distinct from a gap and never borrows the pre-cut tap");
  require_gap(first->gaps[0], mic, GapReason::expired, {0s, 300ms}, 0, 3);
  const auto second = audio.pull(timeline, 2s, 16);
  require_batch(second, 7, 9);
  require(second->interleaved[0] == std::vector<float>{0.45F, 0.45F, 0, 0.4F, 0.4F, 0.5F, 0.5F, 0.6F, 0.6F} &&
              second->alignment_padding[1] == 1 && second->gaps.empty() && !audio.queued_frames(mic),
          "a second clipped window rejoins at the original tap and releases its packet once");
  for (const auto limits : {QueueLimits{9, 2}, QueueLimits{8, 3}}) {
    Audio limited(attempt, {false, true}, 8, limits);
    auto pending = crossing();
    require(limited.push_recovering(attempt, mic, timeline, middle()) == PushResult::accepted &&
                limited.push_recovering(attempt, mic, timeline, std::move(pending)) == PushResult::full &&
                pending.interleaved == crossing().interleaved && limited.queued_blocks(mic) == 1 &&
                limited.queued_frames(mic) == 1, "frame and window limits each reject the entire submission atomically");
    require(limited.advance_gaps(attempt, mic, timeline, 1100ms, 850ms, GapReason::capacity),
            "advance only until the existing packet can be released");
    require_batch(limited.pull(timeline, 1100ms, 16), 0, 9);
    require(limited.push_recovering(attempt, mic, timeline, std::move(pending)) == PushResult::accepted,
            "the same payload survives backpressure and can be retried");
  }
}

void paused_recovery_and_pending_resume() {
  constexpr auto system = Source::system;
  constexpr auto mic = Source::microphone;
  for (bool resume : {false, true}) {
    Timeline timeline;
    Audio audio(attempt, {true, true}, rate, {10 * rate, 4});
    require(timeline.start(1s) && timeline.pause(6s, 6s), "five recorded seconds before pause");
    const auto advance = [&](Time end) {
      require(!audio.advance_gaps(attempt, system, timeline, end, end, GapReason::final),
              "known healthy audio needs no substitute");
      return audio.advance_gaps(attempt, mic, timeline, end, end, GapReason::final);
    };
    require(audio.push_recovering(attempt, system, timeline, constant({1s, 6s}, 5 * rate, 0.125F, 2)) ==
                PushResult::accepted &&
                audio.push_recovering(attempt, mic, timeline, constant({1s, 5900ms}, 235'200, 0.5F)) ==
                    PushResult::accepted &&
                audio.push_recovering(attempt, mic, timeline, constant({6s, 8s}, 2 * rate, 0.99F)) ==
                    PushResult::accepted && advance(8s),
            "close the pre-pause hole and drop the paused sentinel");
    const auto before = audio.pull(timeline, 8s, 6 * rate);
    require_batch(before, 0, 240'000);
    require(before->gaps.size() == 1 && audio.queued_blocks(mic) == 0, "no paused substitution or retained sentinel");
    require_gap(before->gaps[0], mic, GapReason::final, {5900ms, 6s}, 235'200, 240'000);
    for (std::size_t i = 0; i < before->frame_count; ++i) {
      const auto expected = i < 235'200 ? 0.5F : 0.0F;
      require(before->interleaved[1][2 * i] == 0.125F && before->interleaved[2][i] == expected &&
                  before->interleaved[0][2 * i] == 0.125F + expected, "mix before pause retains only available signals");
    }
    auto candidate = constant({8s, 11s}, 3 * rate, 0.25F, 2);
    std::fill_n(candidate.interleaved.begin(), 2 * rate, 0.99F);
    require(audio.push_recovering(attempt, system, timeline, std::move(candidate)) == PushResult::accepted &&
                audio.push_recovering(attempt, mic, timeline, constant({9200ms, 11s}, 86'400, 0.125F)) ==
                    PushResult::accepted &&
                !advance(8s) && !audio.pull(timeline, 8s, rate) && audio.queued_frames(system) == 3 * rate,
            "input awaiting a protected frame remains provisional");
    if (resume) require(timeline.resume(8s, 9s), "resume only at the first protected frame");
    require(timeline.stop(11s) && advance(12s) == resume, "stopping while paused closes no candidate gaps");
    const auto after = audio.pull(timeline, 12s, 3 * rate);
    if (resume) {
      require_batch(after, 240'000, 96'000);
      require(after->gaps.size() == 1, "only the active 200 ms after resume are missing");
      require_gap(after->gaps[0], mic, GapReason::final, {9s, 9200ms}, 240'000, 249'600);
      for (std::size_t i = 0; i < after->frame_count; ++i) {
        const auto expected = i < 9600 ? 0.0F : 0.125F;
        require(after->interleaved[1][2 * i] == 0.25F && after->interleaved[2][i] == expected &&
                    after->interleaved[0][2 * i] == 0.25F + expected, "pause marker excluded, recovery correctly timed");
      }
    } else {
      require(!after, "stopping without a confirmed resume drops the entire candidate segment");
    }
    require(audio.target_frames(timeline, 12s) == (resume ? 336'000U : 240'000U) &&
                !audio.queued_blocks(system) && !audio.queued_blocks(mic), "pause duration excluded on both paths");
  }
}

void two_missing_tails_and_tighter_stop() {
  Timeline timeline;
  constexpr auto system = Source::system;
  constexpr auto mic = Source::microphone;
  Audio audio(attempt, {true, true}, rate, {10 * rate, 2});
  require(timeline.start(0s) && timeline.stop(10s) &&
              audio.push_recovering(attempt, system, timeline, constant({0s, 9900ms}, 475'200, 0.25F, 2)) ==
                  PushResult::accepted &&
              audio.push_recovering(attempt, mic, timeline, constant({0s, 9800ms}, 470'400, 0.125F)) ==
                  PushResult::accepted &&
              audio.advance_gaps(attempt, system, timeline, 11s, 11s, GapReason::final) &&
              audio.advance_gaps(attempt, mic, timeline, 11s, 11s, GapReason::final),
          "final expiry completes different tails on each source without shortening the video");
  const auto all = audio.pull(timeline, 11s, 11 * rate);
  require_batch(all, 0, 480'000);
  require(all->gaps.size() == 2 && !audio.missing_sample(), "both gaps accounted for on selected sources");
  require_gap(all->gaps[0], system, GapReason::final, {9900ms, 10s}, 475'200, 480'000);
  require_gap(all->gaps[1], mic, GapReason::final, {9800ms, 10s}, 470'400, 480'000);
  for (std::size_t i = 0; i < all->frame_count; ++i) {
    const auto left = i < 475'200 ? 0.25F : 0.0F;
    const auto mono = i < 470'400 ? 0.125F : 0.0F;
    require(all->interleaved[1][2 * i] == left && all->interleaved[2][i] == mono &&
                all->interleaved[0][2 * i] == left + mono, "independent 100 ms and 200 ms missing tails");
  }
  require(timeline.stop(9850ms) && audio.target_frames(timeline, 11s) == 472'800 &&
              !audio.pull(timeline, 11s, rate), "the writer can recut already submitted PCM without duplication");

  Timeline short_cut;
  Audio single(attempt, {false, true}, rate, {4, 1});
  require(short_cut.start(0ns) && short_cut.stop(1ms) &&
              single.advance_gaps(attempt, mic, short_cut, 1ms, 20'834ns, GapReason::expired) &&
              single.advance_gaps(attempt, mic, short_cut, 1ms, 41'667ns, GapReason::capacity) &&
              single.advance_gaps(attempt, mic, short_cut, 1ms, 1ms, GapReason::final) &&
              short_cut.stop(83'334ns), "tighten an already committed all-missing single source");
  const auto first = single.pull(short_cut, 1ms, 4);
  const auto end = single.pull(short_cut, 1ms, 4);
  require_batch(first, 0, 4);
  require_batch(end, 4, 1);
  require(first->gaps.size() == 3 && end->gaps.size() == 1 &&
              first->interleaved[0] == std::vector<float>(4) && end->interleaved[0] == std::vector<float>(1) &&
              single.level(mic).state == SourceState::waiting, "missing-only audio never makes the source available");
  require_gap(first->gaps[0], mic, GapReason::expired, {0ns, 20'834ns}, 0, 2);
  require_gap(first->gaps[1], mic, GapReason::capacity, {20'834ns, 41'667ns}, 2, 3);
  require_gap(first->gaps[2], mic, GapReason::final, {41'667ns, 83'333ns}, 3, 4);
  require_gap(end->gaps[0], mic, GapReason::final, {83'333ns, 83'334ns}, 4, 5);
}

void sustained_gap_pressure() {
  constexpr auto system = Source::system;
  constexpr auto mic = Source::microphone;
  constexpr auto left = [](FrameIndex frame) { return static_cast<float>(frame % 7 + 1) / 64.0F; };
  constexpr auto mono = [](FrameIndex frame) { return static_cast<float>(frame % 11 + 1) / 32.0F; };
  for (const auto failed : {system, mic}) {
    for (const int outage_ms : {10, 200, 30'000, 55'000}) {
      const auto healthy = failed == system ? mic : system;
      const int packet_ms = outage_ms == 55'000 ? 1 : 10;
      const auto frames = static_cast<std::size_t>(packet_ms * 48);
      const auto reserve = static_cast<std::size_t>(40 / packet_ms + 1);
      const auto gap_begin = FrameIndex{240'000};
      const auto gap_end = gap_begin + static_cast<FrameIndex>(outage_ms) * 48;
      Timeline timeline;
      require(timeline.start(0s), "begin one-minute pressure case");
      Audio audio(attempt, {true, true}, rate, {3 * 384'000, 512});
      FrameIndex delivered{};
      FrameIndex reported{};
      std::size_t peak{};
      bool under_pressure = false;
      auto drain = [&](Time through) {
        while (const auto batch = audio.pull(timeline, through, 1024)) {
          require(batch->first_frame == delivered && !batch->alignment_padding[0] && !batch->alignment_padding[1],
                  "no cumulative drift or alignment padding on coincident 48 kHz inputs");
          for (const auto& gap : batch->gaps) {
            require(gap.source == failed && gap.first_frame == gap_begin + reported &&
                        gap.first_frame >= batch->first_frame && gap.end_frame <= batch->first_frame + batch->frame_count &&
                        gap.end_frame > gap.first_frame && gap.end_frame <= gap_end,
                    "report only missing frames in the current batch, without duplication");
            reported += gap.end_frame - gap.first_frame;
            under_pressure |= gap.reason == GapReason::capacity;
          }
          for (std::size_t i = 0; i < batch->frame_count; ++i, ++delivered) {
            const bool missing = delivered >= gap_begin && delivered < gap_end;
            const auto l = missing && failed == system ? 0.0F : left(delivered);
            const auto m = missing && failed == mic ? 0.0F : mono(delivered);
            require(batch->interleaved[1][2 * i] == l && batch->interleaved[1][2 * i + 1] == -l &&
                        batch->interleaved[2][i] == m && batch->interleaved[0][2 * i] == l + m &&
                        batch->interleaved[0][2 * i + 1] == -l + m,
                    "every stereo lane and microphone sample survives the other source's outage without shifting");
          }
        }
        require(!audio.missing_sample(), "all committed ranges remain readable");
      };
      for (int tick = 0; tick < 60'000; tick += 20) {
        for (int ms = tick; ms < tick + 20; ms += packet_ms) {
          const Interval span{std::chrono::milliseconds(ms), std::chrono::milliseconds(ms + packet_ms)};
          for (auto source : {system, mic}) {
            if (source == failed && ms >= 5000 && ms < 5000 + outage_ms) continue;
            auto block = constant(span, frames, 0, source == system ? 2 : 1);
            for (std::size_t i = 0; i < frames; ++i) {
              const auto frame = static_cast<FrameIndex>(ms) * 48 + i;
              if (source == system) {
                block.interleaved[2 * i] = left(frame);
                block.interleaved[2 * i + 1] = -left(frame);
              } else {
                block.interleaved[i] = mono(frame);
              }
            }
            require(audio.push_recovering(attempt, source, timeline, std::move(block)) == PushResult::accepted,
                    "a healthy input never encounters a full queue");
          }
        }
        peak = std::max(peak, audio.queued_blocks(healthy));
        const auto now = std::chrono::milliseconds(tick + 20);
        const auto closed = now - 120ms;
        require(!audio.advance_gaps(attempt, healthy, timeline, closed, now - 750ms, GapReason::expired),
                "the healthy source never needs expiry");
        audio.advance_gaps(attempt, failed, timeline, closed, now - 750ms, GapReason::expired);
        if (const auto release = audio.release_through(healthy, reserve * frames, reserve)) {
          require(*release <= closed &&
                      audio.advance_gaps(attempt, failed, timeline, closed, *release, GapReason::capacity),
                  "pressure expires just enough of the old missing source to reserve the next batch");
        }
        drain(closed);
      }
      require(timeline.stop(60s), "stop after sixty seconds");
      for (auto source : {system, mic}) audio.advance_gaps(attempt, source, timeline, 60s, 60s, GapReason::final);
      drain(60s);
      require(delivered == 2'880'000 && reported == gap_end - gap_begin &&
                  !audio.queued_frames(system) && !audio.queued_frames(mic) &&
                  !audio.clipped_packets(system) && !audio.clipped_packets(mic),
              "one minute of all three tracks, exact loss accounting, no dropped or retained PCM");
      if (packet_ms == 1) {
        require(under_pressure && peak == 491, "1 ms blocks require capacity expiry and stay within 512 slots");
      } else {
        require(!under_pressure && peak <= 77, "10 ms packets keep the entire 750 ms late allowance");
      }
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::pair<std::string_view, void (*)()> tests[] = {
      {"S06-routing", track_routing_and_signal},
      {"S07-cuts", half_open_intervals_and_sample_cuts},
      {"S08-tail", late_tail_and_earlier_stop},
      {"S09-coverage", bounded_coverage_and_lifetime},
      {"S09-drift", anchored_drift},
      {"G6-packets", packet_and_watermark_invariance},
      {"G6-earlier-stop", previously_encoded_prefix_matches_earlier_stop},
      {"G6-meters", meters_follow_their_own_source},
      {"G6-rate-conversion", converts_44k1_to_48k_without_device_clock},
      {"G6-device-clock", device_anchor_preserves_equal_rate_impulse},
      {"G6-device-packets", shared_device_clock_is_packet_invariant},
      {"G6-device-cutoff", device_clock_obeys_exact_media_cutoff},
      {"RC1-late", late_packets_and_silence},
      {"RC1-windows", clipped_recovery_windows},
      {"RC1-pause", paused_recovery_and_pending_resume},
      {"RC1-tails", two_missing_tails_and_tighter_stop},
      {"RC1-pressure", sustained_gap_pressure},
  };
  bool ran = false;
  for (const auto& [name, test] : tests) {
    if (argc == 1 || name == argv[1]) {
      test();
      std::cout << name << " passed\n";
      ran = true;
    }
  }
  require(ran, "unknown recording media test case");
}

// Opt-in playback pressure tests. --memory never opens an output device.
// The legacy renderer mode retains its own silent, zero-gain PCM checks.
#include "platform/macos/macos_recording_port.mm"
#include "platform/macos/macos_cast_decoder.hpp"
#include "test_support.hpp"
#include "macos_cast_samples.hpp"
#include <QCoreApplication>
#include <QtEndian>
#include <array>
#include <numbers>
#include <string_view>
#include <thread>

namespace {
using namespace std::chrono_literals;
std::atomic<bool> stall{}, waiting{}, slow{}, fail_stalled{};
std::vector<std::pair<qint64, qint64>> enqueued;
std::atomic<int> decoded{};
bool memory_output{};
}  // namespace

// Collect packets that really reached the zero-gain native renderer.
@interface AVSampleBufferAudioRenderer (CastTest)
- (void)castTestEnqueue:(CMSampleBufferRef)sample;
@end
@implementation AVSampleBufferAudioRenderer (CastTest)
- (void)castTestEnqueue:(CMSampleBufferRef)sample {
  auto at = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sample), 1000000,
                              kCMTimeRoundingMethod_Default);
  enqueued.emplace_back(at.value, CMSampleBufferGetNumSamples(sample));
  [self enqueueSampleBuffer:sample];
}
@end

namespace hdrshot::mac_cast {
struct ObservedDecoder : Decoder {
  using Decoder::Decoder;
  Image decode(qint64 pts, bool key, const QByteArray& bytes) {
    if (stall) {
      waiting = true;
      const auto deadline = RecordingClock::now() + 2s;
      while (stall && RecordingClock::now() < deadline) std::this_thread::sleep_for(1ms);
      if (fail_stalled.exchange(false)) return {};
    }
    if (slow) std::this_thread::sleep_for(33ms);
    auto image = Decoder::decode(pts, key, bytes);
    if (image) ++decoded;
    if (image) CVBufferSetAttachment(image.get(), CFSTR("cast-test-pts"), (__bridge CFNumberRef)@(pts),
                                    kCVAttachmentMode_ShouldNotPropagate);
    return image;
  }
};
}  // namespace hdrshot::mac_cast
#include "macos_cast_mix_output.hpp"
#define CMClockGetTime test_host_time
#define AVSampleBufferAudioRenderer CastTestOutput
#define AVSampleBufferRenderSynchronizer CastTestSync
#define Decoder ObservedDecoder
#define enqueueSampleBuffer castTestEnqueue
#include "platform/macos/macos_cast_player.mm"
#undef enqueueSampleBuffer
#undef Decoder
#undef AVSampleBufferRenderSynchronizer
#undef AVSampleBufferAudioRenderer
#undef CMClockGetTime

namespace hdrshot {
namespace {
constexpr int rate = 60;
qint64 stamp(int i) { return i * 1000000LL / rate; }

// The upper left retains the changing neutral luma marker. A constant
// lower-right patch distinguishes chroma planes, primaries and transfer.
void color_patch(CVPixelBufferRef pixel, bool pq) {
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(pixel, 0));
  for (unsigned plane = 0; plane < 2; ++plane) {
    const auto width = CVPixelBufferGetWidthOfPlane(pixel, plane);
    const auto height = CVPixelBufferGetHeightOfPlane(pixel, plane);
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    auto* data = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
    for (auto y = height / 2; y < height; ++y) {
      auto* row = data + stride * y;
      for (auto x = width / 2; x < width; ++x) {
        const auto set = [&](std::size_t i, unsigned v) {
          if (pq) reinterpret_cast<std::uint16_t*>(row)[i] = std::uint16_t(v << 8);
          else row[i] = std::uint8_t(v);
        };
        if (plane) {
          set(2 * x, 106);
          set(2 * x + 1, 158);
        } else {
          set(x, 113);
        }
      }
    }
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(pixel, 0));
}

struct Pictures {
  CastMedia spec;
  std::vector<Sink::Video> packets;
  explicit Pictures(bool pq, int height = 180, bool patch = false, bool p3 = false)
      : spec{{height * 16 / 9, height}, pq ? 10 : 8, 420, pq ? "pq" : p3 ? "p3" : "709", true} {
    ResolvedRecording mode{};
    mode.selection.local_pixels = {0, 0, spec.size.width(), spec.size.height()};
    mode.format.sdr_gamut = p3 ? RecordingSdrGamut::display_p3 : RecordingSdrGamut::bt709;
    mode.format.range = pq ? RecordingRange::hdr : RecordingRange::sdr;
    mode.format.frame_rate = RecordingFrameRate::fps_60;
    auto sink = std::make_shared<Sink>();
    NoFiles files;
    Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                  [](auto, auto){}, files);
    // The historical Display P3 input tests SSC1 decoding, not SSC2 hosting.
    HDRSHOT_CHECK(sink->configure_video(spec.size.width(), height, CastPreference::smooth, CastFrameRate::fps_60));
    owner.encoder_plan = sink->video_plan();
    HDRSHOT_CHECK(!make_encoder(mode, Capture::encoded, &owner, &owner.encoder, true));
    HDRSHOT_CHECK(!owner.configure_encoder());
    Identity converter;
    const auto base = RecordingClock::now() - 1s;
    for (int i = 0; i < 30; ++i) {
      auto* pixel = synthetic(mode, 60 + i * 4);
      if (patch) color_patch(pixel, pq);
      const auto now = base + std::chrono::nanoseconds(i * 1000000000LL / rate);
      HDRSHOT_CHECK(owner.submit({pixel, owner.source_time(now)}, converter, now));
      HDRSHOT_CHECK(owner.encoder && !VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
      owner.process_encoded();
    }
    dispose_encoder(owner.encoder);
    packets = std::move(sink->frames);
    HDRSHOT_CHECK(!owner.failure && packets.size() == 30 && packets.front().key);
  }
  void send(mac_cast::VideoQueue& video, int number) const {
    const auto& packet = packets[number % 30];
    video.push(stamp(number), packet.key, packet.bytes);
  }
  qint64 read(const mac_cast::Image& image) const {
    auto* value = (__bridge_transfer NSNumber*)CVBufferCopyAttachment(image.get(), CFSTR("cast-test-pts"), nullptr);
    HDRSHOT_CHECK(value != nil);
    const auto pts = value.longLongValue;
    HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
    const auto* y = CVPixelBufferGetBaseAddressOfPlane(image.get(), 0);
    const int luma = spec.bits == 10 ? *static_cast<const std::uint16_t*>(y) >> 8 :
                                     *static_cast<const std::uint8_t*>(y);
    CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
    const int index = int((pts * rate + 500000) / 1000000);
    HDRSHOT_CHECK_NEAR(luma, 60 + (index % 30) * 4, 4);
    return pts;
  }
};

// The decoder is busy on frame 0. A decodable IDR arrives at 30, the
// pending queue hits its limit at 33, then the source becomes quiet at 50.
void catch_up(bool pq) {
  Pictures stream(pq);
  mac_cast::VideoQueue video(stream.spec);
  waiting = slow = false;
  stall = true;
  stream.send(video, 0);
  const auto deadline = RecordingClock::now() + 1s;
  while (!waiting && RecordingClock::now() < deadline) std::this_thread::sleep_for(1ms);
  if (!waiting) stall = false;
  HDRSHOT_CHECK(waiting);
  for (int i = 1; i <= 50; ++i) stream.send(video, i);
  const auto released = RecordingClock::now();
  stall = false;
  qint64 last = -1;
  while (last < stamp(50) && RecordingClock::now() - released < 1s) {
    mac_cast::Image image;
    HDRSHOT_CHECK(video.poll(stamp(50), image));
    if (image) last = stream.read(image);
    std::this_thread::sleep_for(2ms);
  }
  std::cout << "quiet " << stream.spec.bits << " bit final_us=" << last << " target=" << stamp(50)
            << " recovery_ms=" << std::chrono::duration<double,std::milli>(RecordingClock::now()-released).count() << '\n';
  HDRSHOT_CHECK(last == stamp(50));
}

// A packet can have waited in the preroll buffer for more than 50 ms
// without being late. Do not give up pictures that can still be displayed.
void due_now() {
  Pictures stream(false);
  mac_cast::VideoQueue video(stream.spec);
  waiting = slow = false;
  stall = true;
  stream.send(video, 0);
  const auto deadline = RecordingClock::now() + 1s;
  while (!waiting && RecordingClock::now() < deadline) std::this_thread::sleep_for(1ms);
  if (!waiting) stall = false;
  HDRSHOT_CHECK(waiting);
  for (int i = 1; i < 30; ++i) stream.send(video, i);
  std::this_thread::sleep_for(70ms);
  mac_cast::Image first;
  HDRSHOT_CHECK(video.poll(stamp(1), first));
  stream.send(video, 30);
  stall = false;
  const auto released = RecordingClock::now();
  qint64 last = -1;
  while (last < stamp(15) && RecordingClock::now() - released < 500ms) {
    mac_cast::Image image;
    HDRSHOT_CHECK(video.poll(stamp(15), image));
    if (image) last = stream.read(image);
    std::this_thread::sleep_for(2ms);
  }
  std::cout << "preroll final_us=" << last << " target=" << stamp(15) << '\n';
  HDRSHOT_CHECK(last == stamp(15));
}

// Use the actual viewing shader. The test waits for each GPU command and
// reads the output before reusing the texture. There is no window, system
// compositor, refresh sync, physical display, capture device or speaker.
enum class Target { queue, linear, mapped, p3 };
struct Offscreen {
  mac_cast::Renderer renderer;
  id<MTLTexture> texture{};
  Target target;
  int completed{};
  qint64 max_render_us{}, max_gap_us{};
  RecordingClock::time_point last_frame{};
  int previous_index{-1};
  double previous_green{};

  explicit Offscreen(Target mode) : target(mode) {
    if (target == Target::queue) return;
    auto device = MTLCreateSystemDefaultDevice();
    HDRSHOT_CHECK(device && renderer.open(device));
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
        width:3840 height:2160 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModeShared;
    texture = [device newTextureWithDescriptor:desc];
    HDRSHOT_CHECK(texture != nil);
  }

  void check(const mac_cast::Image& image, const CastMedia& spec, qint64 pts) {
    if (target == Target::queue) return;
    @autoreleasepool {
      const auto start = RecordingClock::now();
      const bool mapped = target == Target::mapped;
      const bool pq = spec.color == "pq";
      auto command = renderer.render(image, texture, spec, pq && !mapped, mapped,
          QRectF(0, 0, texture.width, texture.height));
      HDRSHOT_CHECK(command != nil);
      [command commit];
      [command waitUntilCompleted];
      HDRSHOT_CHECK(command.status == MTLCommandBufferStatusCompleted);
      __fp16 rgba[4]{};
      [texture getBytes:rgba bytesPerRow:8 fromRegion:MTLRegionMake2D(2880, 1620, 1, 1) mipmapLevel:0];
      // Reference values for limited-range YCbCr (113,106,158) in linear
      // Display P3. PQ uses the 203-nit viewer reference or the SDR curve.
      using Triplet = std::array<double, 3>;
      const auto want = mapped ? Triplet{.93300, .01068, .01256}
                      : pq ? Triplet{2.32418, .02661, .03130}
                      : target == Target::p3 ? Triplet{.38503, .13191, .05526}
                      : Triplet{.34009, .14031, .06644};
      for (int channel = 0; channel < 3; ++channel) {
        HDRSHOT_CHECK(std::isfinite(double(rgba[channel])));
        HDRSHOT_CHECK_NEAR(double(rgba[channel]), want[channel],
                           pq && !mapped && !channel ? .20 : .02);
      }
      HDRSHOT_CHECK(rgba[3] == 1);
      // A constant patch alone cannot detect a stale render target. The
      // neutral ramp must progress and reset with the decoded frame tag.
      [texture getBytes:rgba bytesPerRow:8 fromRegion:MTLRegionMake2D(960, 540, 1, 1) mipmapLevel:0];
      const int index = int((pts * rate + 500000) / 1000000) % 30;
      const double green = double(rgba[1]);
      HDRSHOT_CHECK(std::isfinite(green) && green > 0 && rgba[3] == 1);
      if (completed && previous_index != index)
        HDRSHOT_CHECK(index > previous_index ? green > previous_green : green < previous_green);
      previous_index = index;
      previous_green = green;
      const auto now = RecordingClock::now();
      auto us = [](auto dt) { return std::chrono::duration_cast<std::chrono::microseconds>(dt).count(); };
      if (completed) max_gap_us = std::max<qint64>(max_gap_us, us(now - last_frame));
      last_frame = now;
      max_render_us = std::max<qint64>(max_render_us, us(now - start));
      ++completed;
    }
  }
};

// A video-only pause followed by a catch-up burst. Then emulate a slow
// decoder while polling video and advancing the native audio clock normally.
enum class Run { interrupted, joint, full };
void realtime(bool pq, Run run = Run::interrupted, Target target = Target::queue) {
  const bool full_size = run == Run::full;
  const bool both = run == Run::joint;
  // For --4k the same native scheduling and timestamp checks run without
  // any imposed delay or interruption. No compositor or window is used.
  const bool metal = target != Target::queue;
  Pictures stream(pq, full_size ? 2160 : 180, metal, target == Target::p3);
  Offscreen output(target);
  decoded = 0;
  mac_cast::VideoQueue video(stream.spec);
  mac_cast::Playback playback;
  AVSampleBufferAudioRenderer* renderer = nil;
  if (memory_output) {
    playback.configure(true, [](qint64 pts, const QByteArray& pcm) {
      enqueued.emplace_back(pts, pcm.size() / 4);
    });
  } else {
    renderer = [AVSampleBufferAudioRenderer new];
    renderer.volume = 0.f;
    renderer.muted = YES;
    HDRSHOT_CHECK(playback.open((id)renderer) && renderer.muted && renderer.volume == 0.f);
  }
  const auto silent = [&] {
    return memory_output ? !renderer : renderer.muted && renderer.volume == 0.f;
  };
  enqueued.clear();
  stall = slow = false;
  const auto start = RecordingClock::now();
  playback.start(0);
  int sent{}, audio{}, selected{};
  qint64 previous_output = -1, longest_wait = 0;
  qint64 last = -1, worst = 0, settled = -1, after_pause = -1, minimum_lead = 1000000;
  qint64 first_good = -1, release_lag = -1, post_release_max = 0;
  const int seconds = full_size ? 6 : 7;
  CMTime cursor{};
  for (;;) {
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(RecordingClock::now() - start).count();
    if (now > (seconds + 1) * 1000000LL) break;
    HDRSHOT_CHECK(playback.advance(cursor));
    HDRSHOT_CHECK(CMTIME_IS_NUMERIC(cursor) && silent());
    const bool pause = !full_size && now >= 600000 && now < 1050000;
    while ((!both || !pause) && audio < seconds * 100 && now >= audio * 10000LL) {
      const qint64 pts = audio++ * 10000LL;
      minimum_lead = std::min<qint64>(minimum_lead, pts - cursor.value);
      playback.audio(pts, QByteArray(1920, '\0'));
    }
    slow = !full_size && now >= 1800000 && now < 5800000;
    if (!pause)
      while (sent < seconds * rate && now >= stamp(sent)) stream.send(video, sent++);
    mac_cast::Image image;
    HDRSHOT_CHECK(video.poll(cursor.value, image));
    if (image) {
      const auto pts = stream.read(image);
      HDRSHOT_CHECK(pts > last && pts <= cursor.value);
      last = pts;
      ++selected;
      output.check(image, stream.spec, pts);
      if (previous_output >= 0) longest_wait = std::max<qint64>(longest_wait, now - previous_output);
      previous_output = now;
    }
    if (last >= 0 && cursor.value < seconds * 1000000LL) {
      const auto lag = cursor.value - last;
      worst = std::max<qint64>(worst, lag);
      if (!full_size && now >= 1050000 && after_pause < 0 && lag < 35000) after_pause = now - 1050000;
      if (!full_size && now >= 5800000) {
        if (release_lag < 0) release_lag = lag;
        post_release_max = std::max<qint64>(post_release_max, lag);
        // Confirm at least 200 ms continuously within 35 ms, starting
        // and ending on newly displayed pictures rather than a held one.
        if (lag >= 35000) first_good = -1;
        else if (image && first_good < 0) first_good = now;
        else if (image && now - first_good >= 200000 && settled < 0) settled = now - 5800000;
      }
    }
    if (cursor.value > seconds * 1000000LL && last == stamp(seconds * rate - 1)) break;
    // The actual viewer polls on an 8 ms timer. Account for our blocking
    // GPU readback within this interval, without trying to replay lost ticks.
    const auto remaining = 8ms - (RecordingClock::now() - start - std::chrono::microseconds(now));
    const auto delay = metal ? std::chrono::duration<double>(remaining).count() : .004;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, std::max(0., delay), false);
  }
  slow = false;
  playback.mute(true);
  std::cout << (full_size ? "2160p " : both ? "joint " : "pressure ") << stream.spec.bits << " bit max_video_age_us=" << worst
            << " pause_recover_us=" << after_pause << " half_confirm_us=" << settled
            << " release_lag_us=" << release_lag << " post_release_max_us=" << post_release_max
            << " sent=" << sent << " decoded=" << decoded.load() << " selected=" << selected
            << " longest_selection_gap_us=" << longest_wait
            << " metal_completed=" << output.completed << " max_render_us=" << output.max_render_us
            << " max_completed_gap_us=" << output.max_gap_us
            << " final_us=" << last << " PCM=" << enqueued.size() << " min_lead_us=" << minimum_lead << '\n';
  HDRSHOT_CHECK(!renderer.error && silent());
  HDRSHOT_CHECK(!metal || output.completed == selected);
  HDRSHOT_CHECK(selected > 0 && selected <= decoded.load() && decoded <= sent && sent == seconds * rate);
  if (full_size) {
    // These opt-in, unthrottled runs specifically check full-rate playout.
    // Keep the actual counts in the log if the machine cannot maintain it.
    HDRSHOT_CHECK(selected == sent && decoded.load() == sent);
  } else {
    HDRSHOT_CHECK(worst < 650000 && after_pause >= 0 && after_pause < 180000);
    HDRSHOT_CHECK(settled >= 0 && settled < 1000000);
  }
  HDRSHOT_CHECK(last == stamp(seconds * rate - 1) && !enqueued.empty());
  HDRSHOT_CHECK(enqueued.front().first == 0 && enqueued.back().first == seconds * 1000000LL - 10000);
  qint64 next = 0, missing = 0;
  for (const auto& [pts, frames] : enqueued) {
    HDRSHOT_CHECK(pts >= next && pts % 10000 == 0 && frames == 480);
    if (pts > next) {
      std::cout << "gap [" << next << ',' << pts << ") us\n";
      HDRSHOT_CHECK(both && next == 600000 && pts <= 850000);
      missing += pts - next;
    }
    next = pts + 10000;
  }
  mac_cast::MemoryPlaybackStats counts;
  playback.add_counts(counts);
  std::cout << "PCM gap us=" << missing << " late_observation_frames=" << counts.late_observation_frames
            << " max_lag_us=" << counts.max_observation_lag_us << '\n';
  if (both) HDRSHOT_CHECK(missing >= 150000 && missing <= 250000);
  else HDRSHOT_CHECK(!missing && enqueued.size() == seconds * 100 && minimum_lead > 0);
}

template<class Predicate>
bool pump_until(Predicate ready, std::chrono::milliseconds timeout = 1s) {
  const auto until = RecordingClock::now() + timeout;
  do {
    QCoreApplication::processEvents();
    if (ready()) return true;
    std::this_thread::sleep_for(1ms);
  } while (RecordingClock::now() < until);
  return ready();
}

QByteArray sound(int block, int mask, bool gaps = true) {
  std::array<std::int16_t, 960> samples{};
  for (int i = 0; i < 480 && (!gaps || block % 100 >= 10); ++i) {
    const auto phase = 2 * std::numbers::pi * (block * 480 + i) / 48000.;
    const auto value = ((mask & 1) ? 4096 * std::sin(440 * phase) : 0.) +
                       ((mask & 2) ? 4096 * std::sin(880 * phase) : 0.);
    samples[std::size_t(i * 2)] = samples[std::size_t(i * 2 + 1)] = std::int16_t(std::round(value));
  }
  return QByteArray(reinterpret_cast<const char*>(samples.data()), sizeof(samples));
}

CastMedia dynamic_media(const Pictures& stream) {
  auto media = stream.spec;
  media.audio = false;
  media.dynamic = media.audio_capable = true;
  return media;
}

#include "macos_cast_mix_boundary.hpp"
#include "macos_cast_mix_limits.hpp"

// Use a nonzero media origin, as for a late join. Check the PCM at its
// scheduled playout time, including real silent intervals within active mixes.
void dynamic_sound(bool pq) {
  Pictures stream(pq);
  const auto media = dynamic_media(stream);
  int announced{}, failed{}, mask{}, stale{}, muted_copies{}, first_block = -1, last_block = -1;
  bool muted{};
  constexpr qint64 base = 5000000;
  qint64 first_at{}, first_sound_at{};
  const auto origin = RecordingClock::now();
  const auto elapsed = [&] {
    return std::chrono::duration_cast<std::chrono::microseconds>(RecordingClock::now() - origin).count();
  };
  CastPlaybackEvents events{};
  events.first_frame_generation = [&](quint64 generation) {
    if (generation != 1) ++failed;
    ++announced;
    first_at = elapsed();
  };
  events.failed_generation = [&](quint64) { ++failed; };
  std::array<int, 4> blocks{};
  std::array<int, 250> admitted{};
  int earliest{};
  auto player = mac_cast::make_cast_memory_player(media, events, [&](qint64 pts, const QByteArray& pcm) {
    const int index = int((pts - base) / 10000);
    const int source = index >= earliest && index < int(admitted.size()) ? admitted[std::size_t(index)] : 0;
    if (!mask || !source || index <= last_block || (pts - base) % 10000 ||
        pcm != sound(index, source)) ++stale;
    if (muted) ++muted_copies;
    if (first_block < 0) {
      first_block = index;
      first_sound_at = elapsed();
    }
    last_block = index;
    ++blocks[std::size_t(source)];
  });
  HDRSHOT_CHECK(player && player->set_playback_state({1, 0, 0, false, false}));
  HDRSHOT_CHECK(!player->set_playback_state({1, 0, 0, true, false}));
  HDRSHOT_CHECK(!player->set_playback_state({1, 0, 0, false, true}));
  int sent{}, audio{}, muted_packets{};
  quint64 revision{};
  for (int i = 0; i < 250; ++i) {
    HDRSHOT_CHECK(pump_until([&] { return elapsed() >= i * 10000; }));
    const auto pts = base + i * 10000LL;
    if (i == 35) {
      const auto counts = mac_cast::memory_playback_stats(player.get());
      HDRSHOT_CHECK(!counts.starts && !counts.audio_frames && counts.selected > 0 && announced == 1);
    }
    const auto set = [&](int current) {
      mask = current;
      const CastPlaybackState state{1, ++revision, pts, mask != 0, false};
      HDRSHOT_CHECK(player->set_playback_state(state) && player->set_playback_state(state));
      HDRSHOT_CHECK(!player->set_playback_state({1, revision - 1, pts, false, false}));
      HDRSHOT_CHECK(!player->set_playback_state({1, revision, pts + 1, mask != 0, false}));
      player->audio(pts - 1, sound(i, 3));  // Before the new revision's effective time.
    };
    if (i == 35) set(2);
    if (i == 85 || i == 200) set(3);
    if (i == 110) set(0);
    if (i == 130) set(1);
    if (i == 75 || i == 145) {
      muted = i == 75;
      player->mute(muted);
    }
    if (!mask || muted) earliest = i + 1;
    else admitted[std::size_t(i)] = mask;
    while (stamp(sent) <= i * 10000LL) {
      const auto& frame = stream.packets[std::size_t(sent % 30)];
      player->video(base + stamp(sent++), frame.key, frame.bytes);
    }
    if (mask) {
      player->audio(pts, sound(i, mask));
      ++audio;
      if (muted) ++muted_packets;
    }
  }
  HDRSHOT_CHECK(pump_until([&] { return last_block == 249; }));
  const auto wire = player->playback_stats();
  const auto counts = mac_cast::memory_playback_stats(player.get());
  std::cout << (pq ? "PQ" : "709") << " first_us=" << first_at << " sound_us=" << first_sound_at
            << " decoded=" << counts.decoded << " selected=" << counts.selected << " sent=" << sent
            << " max_gap_us=" << counts.max_gap_us << " packets=" << audio
            << " muted=" << counts.muted_input << " played=" << counts.played_frames / 480
            << " flushed=" << counts.flushed_frames / 480 << " stale=" << stale
            << " starts=" << counts.starts << " late_observation_frames=" << counts.late_observation_frames
            << " max_lag_us=" << counts.max_observation_lag_us << '\n';
  HDRSHOT_CHECK(announced == 1 && !failed && !stale && !muted_copies && !counts.muted_copies);
  HDRSHOT_CHECK(first_at >= 249000 && first_at < 340000 && first_sound_at >= 599000 && first_sound_at < 660000);
  HDRSHOT_CHECK(first_block == 35 && !blocks[0] && blocks[1] == 55 && blocks[2] >= 10 && blocks[3] == 50);
  HDRSHOT_CHECK(audio == 195 && counts.audio_frames == 480 * audio && counts.starts == 2);
  HDRSHOT_CHECK(muted_packets == 50 && counts.muted_input == muted_packets && counts.flushed_frames > 0);
  HDRSHOT_CHECK(counts.played_frames + counts.flushed_frames == 480 * (audio - muted_packets));
  HDRSHOT_CHECK(wire.generation == 1 && wire.received_pts_us == base + stamp(sent - 1));
  HDRSHOT_CHECK(wire.decoded_pts_us == wire.received_pts_us && wire.selected_pts_us == wire.decoded_pts_us);
  HDRSHOT_CHECK(counts.decoded == sent && counts.selected >= sent - 3 && counts.max_gap_us < 80000);
  HDRSHOT_CHECK(!wire.pending && !wire.resyncs && !counts.stale_outputs);
}

void independent_decoders() {
  Pictures stream(false);
  constexpr qint64 base = 3500000;
  const auto gui = std::this_thread::get_id();
  std::atomic<bool> hold{true}, timed_out{}, wrong_thread{};
  std::atomic<qint64> observed{-1};
  std::atomic<int> calls{};
  const auto discard = [](qint64, const QByteArray&) {};
  auto a = mac_cast::make_cast_memory_player(dynamic_media(stream), {}, discard);
  auto b = mac_cast::make_cast_memory_player(dynamic_media(stream), {}, discard, [&](qint64 pts) {
    if (std::this_thread::get_id() == gui) wrong_thread = true;
    ++calls;
    observed = pts;
    const auto until = RecordingClock::now() + 2s;
    while (hold && RecordingClock::now() < until) std::this_thread::sleep_for(1ms);
    if (hold) timed_out = true;
  });
  HDRSHOT_CHECK(a && b && a->set_playback_state({1}) && b->set_playback_state({1}));
  const auto& idr = stream.packets.front().bytes;
  b->video(base, true, idr);
  HDRSHOT_CHECK(pump_until([&] { return observed.load() == base; }));
  a->video(0, true, idr);
  b->video(base + stamp(1), false, stream.packets[1].bytes);
  HDRSHOT_CHECK(pump_until([&] { return a->playback_stats().selected_pts_us == 0; }));
  const auto blocked = b->playback_stats();
  HDRSHOT_CHECK(!timed_out && !wrong_thread && calls == 1 && observed == base);
  HDRSHOT_CHECK(blocked.received_pts_us == base + stamp(1) && blocked.decoded_pts_us == -1 &&
                blocked.selected_pts_us == -1 && blocked.pending == 1);
  hold = false;
  HDRSHOT_CHECK(pump_until([&] { return b->playback_stats().selected_pts_us == base + stamp(1); }));
  HDRSHOT_CHECK(calls == 2 && !wrong_thread && !timed_out && observed == base + stamp(1));
  std::cout << "A selected during B stall=0 B pending=" << blocked.pending
            << " first_us=" << base << " last_us=" << observed.load() << " calls=" << calls.load() << '\n';
}

void delayed_generation(bool stale_failure) {
  Pictures stream(false);
  int failures{}, first{}, audio{};
  quint64 owner{};
  CastPlaybackEvents events{};
  events.first_frame_generation = [&](quint64 generation) { ++first; owner = generation; };
  events.failed_generation = [&](quint64) { ++failures; };
  auto player = mac_cast::make_cast_memory_player(dynamic_media(stream), events,
      [&](qint64 pts, const QByteArray& pcm) {
        if (pts != 1500000 || pcm != sound(15, 1)) ++failures;
        ++audio;
      });
  HDRSHOT_CHECK(player && player->set_playback_state({1,0,0,false,false}));
  const auto& idr = stream.packets.front().bytes;
  waiting = false;
  fail_stalled = stale_failure;
  stall = true;
  player->video(0, true, idr);
  HDRSHOT_CHECK(pump_until([] { return waiting.load(); }));
  HDRSHOT_CHECK(player->set_playback_state({2,0,0,false,true}));
  HDRSHOT_CHECK(player->set_playback_state({2,1,800000,true,true}));
  player->audio(900000, sound(15, 2));
  player->video(950000, true, idr);
  auto paused = player->playback_stats();
  HDRSHOT_CHECK(paused.generation == 2 && paused.received_pts_us == -1 && paused.decoded_pts_us == -1);
  HDRSHOT_CHECK(paused.selected_pts_us == -1 && !paused.pending && !paused.resyncs);
  HDRSHOT_CHECK(player->set_playback_state({3,1,800000,true,false}));
  HDRSHOT_CHECK(!player->set_playback_state({2,1,800000,true,true}));
  player->audio(1200000, sound(15, 2));
  player->video(1500000, true, idr);
  player->audio(1400000, sound(15, 2));
  player->audio(1500000, sound(15, 1));
  auto pending = player->playback_stats();
  HDRSHOT_CHECK(pending.generation == 3 && pending.received_pts_us == 1500000 && pending.pending == 1 &&
                pending.decoded_pts_us == -1 && pending.selected_pts_us == -1);
  stall = false;
  HDRSHOT_CHECK(pump_until([&] { return first && audio; }));
  auto counts = mac_cast::memory_playback_stats(player.get());
  HDRSHOT_CHECK(first == 1 && owner == 3 && !failures && audio == 1 && counts.stale_outputs == 1);
  HDRSHOT_CHECK(counts.audio_frames == 480 && counts.played_frames == 480 && counts.starts == 1);
  HDRSHOT_CHECK(counts.decoded == 1 && counts.selected == 1 && counts.first_selected_us == 1500000);
  waiting = false;
  stall = true;
  player->video(1600000, true, idr);
  HDRSHOT_CHECK(pump_until([] { return waiting.load(); }));
  player->audio(1700000, sound(17, 2, false));
  HDRSHOT_CHECK(player->set_playback_state({3,2,1710000,true,false}));
  counts = mac_cast::memory_playback_stats(player.get());
  HDRSHOT_CHECK(counts.audio_frames == 960 && counts.played_frames == 480 && !counts.flushed_frames);
  auto released = std::make_shared<std::atomic_int>(0);
  const auto before = RecordingClock::now();
  player->retire([released] { ++*released; });
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(RecordingClock::now() - before);
  const bool retained = !released->load();
  stall = false;
  HDRSHOT_CHECK(pump_until([&] { return released->load() != 0; }));
  player.reset();
  std::cout << "delayed " << (stale_failure ? "failure" : "frame") << " retire_us=" << elapsed.count()
            << " releases=" << released->load() << " stale=" << counts.stale_outputs << '\n';
  HDRSHOT_CHECK(retained && elapsed < 100ms && released->load() == 1 && first == 1 && !failures);
}
}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  @autoreleasepool {
    using namespace hdrshot;
    QCoreApplication application(argc, argv);
    if (argc > 1 && std::string_view(argv[1]) == "--memory") {
      memory_output = true;
      --argc;
      ++argv;
    }
    if (memory_output && argc == 2 && std::string_view(argv[1]) == "--dynamic") {
      return test::run({
        {"709 late audio and independent mute", [] { dynamic_sound(false); }},
        {"PQ late audio and independent mute", [] { dynamic_sound(true); }},
        {"delayed old picture and non-blocking retire", [] { delayed_generation(false); }},
        {"delayed old decode failure", [] { delayed_generation(true); }},
        {"slow decoder isolated to one viewer", independent_decoders},
        {"mix revocation, pause, failure and independent reopen", mix_limits::revocations},
        {"late first decode does not re-anchor sound", mix_limits::first_decode},
      });
    }
    if (memory_output && argc == 2 && std::string_view(argv[1]) == "--mix-boundary") {
      return test::run({
        {"system continues when microphone stops", [] { mix_boundary(false); }},
        {"system continues when microphone joins", [] { mix_boundary(true); }},
      });
    }
    if (memory_output && argc == 2 && std::string_view(argv[1]) == "--mix-limits") {
      return test::run({
        {"cut, sample duration, overflow and 300 ms", mix_limits::limits},
        {"maximum end through device submission", mix_limits::latest_end},
        {"two close cuts cannot extend an old segment", mix_limits::rapid},
        {"missing, replaced or invalid clock", mix_limits::clock_loss},
        {"GUI stall expires both queues", mix_limits::blocked},
        {"observation jitter is not a late device submission", mix_limits::scheduled_observation},
        {"blocked or revoked during device readiness", mix_limits::device_wait},
        {"unknown, failed, stopped or shifted renderer", mix_limits::device_clock},
        {"late removal cannot silence a new renderer", mix_limits::deferred_device},
      });
    }
    if (argc == 2 && std::string_view(argv[1]) == "--4k") {
      return test::run({
        {"2160p 60 Hz SDR native queue", [] { realtime(false, Run::full); }},
        {"2160p 60 Hz PQ native queue", [] { realtime(true, Run::full); }},
      });
    }
    if (argc == 2 && std::string_view(argv[1]) == "--4k-metal") {
      return test::run({
        {"2160p 60 Hz BT.709 Metal", [] { realtime(false, Run::full, Target::linear); }},
        {"2160p 60 Hz Display P3 Metal", [] { realtime(false, Run::full, Target::p3); }},
        {"2160p 60 Hz PQ to EDR Metal", [] { realtime(true, Run::full, Target::linear); }},
        {"2160p 60 Hz PQ to SDR Metal", [] { realtime(true, Run::full, Target::mapped); }},
      });
    }
    if (argc != 1) return 2;
    return test::run({
      {"SDR last GOP after overload", [] { catch_up(false); }},
      {"PQ last GOP after overload", [] { catch_up(true); }},
      {"preroll frames due at current cursor", due_now},
      {"SDR interrupted and half speed", [] { realtime(false); }},
      {"PQ interrupted and half speed", [] { realtime(true); }},
      {"PQ joint pause and half speed", [] { realtime(true, Run::joint); }},
    });
  }
}

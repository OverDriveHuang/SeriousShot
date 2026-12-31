// Production capture worker, hardware HEVC, mixed PCM and VideoToolbox.
// No screen capture, audio input, visible window, sockets or output files.
// The default path checks PCM in memory. Only --muted-renderer additionally
// exercises the native renderer with zero gain and mute before adding data.
#import <VideoToolbox/VideoToolbox.h>
#include <chrono>
#include <vector>
#include <string>

// Only the dedicated drop test overrides an encode result. Every other
// submission, including the final recovered IDR, goes to VideoToolbox.
namespace {
thread_local unsigned drop_count{};
thread_local bool ignore_average{};
thread_local std::string* property_order{};
OSStatus set_for_test(VTSessionRef session, CFStringRef key, CFTypeRef value) {
  if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
    if (property_order) *property_order += 'A';
    if (ignore_average) return noErr;
  } else if (property_order && CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) *property_order += 'P';
  else if (property_order && CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) *property_order += 'F';
  return VTSessionSetProperty(session, key, value);
}
thread_local CMTime last_drop{};
thread_local std::vector<std::chrono::steady_clock::time_point> drop_times;
OSStatus encode_for_test(VTCompressionSessionRef session, CVImageBufferRef image, CMTime pts,
                         CMTime duration, CFDictionaryRef properties, void* token, VTEncodeInfoFlags* flags) {
  if (drop_count) {
    --drop_count;
    last_drop = pts;
    drop_times.push_back(std::chrono::steady_clock::now());
    *flags = kVTEncodeInfo_FrameDropped;
    return noErr;
  }
  return VTCompressionSessionEncodeFrame(session, image, pts, duration, properties, token, flags);
}
}  // namespace
#include "macos_cast_clock.hpp"
#define CMClockGetTime host_for_test
#define VTSessionSetProperty set_for_test
#define VTCompressionSessionEncodeFrame encode_for_test
#include "platform/macos/macos_cast_sender.hpp"

// Stand-ins for the display and asynchronous system screenshot call. The
// running test has no real display, filter, stream, or permission request.
namespace hdrshot::mac_cast {
constexpr CGDirectDisplayID fake_display = 0xa4f1;
bool display_valid = true;
bool can_capture_for_test(CGDirectDisplayID display) { return display_valid && display == fake_display; }
}
@interface AdmissionDisplay : NSObject
@property(nonatomic) CGDirectDisplayID displayID;
@end
@implementation AdmissionDisplay
@end
using SnapshotReply = void (^)(CMSampleBufferRef, NSError*);
static SnapshotReply snapshot_reply;
static thread_local void (*on_snapshot)(SnapshotReply);
static SCStreamConfiguration* shot_config;
static SCContentFilter* shot_filter;
@interface AdmissionScreenshots : NSObject
@end
@implementation AdmissionScreenshots
+ (void)captureSampleBufferWithFilter:(SCContentFilter*)filter configuration:(SCStreamConfiguration*)configuration
    completionHandler:(SnapshotReply)reply {
  shot_config = configuration;
  shot_filter = filter;
  if (on_snapshot) on_snapshot(reply);
  else snapshot_reply = reply;
}
@end
#define can_capture can_capture_for_test
#define SCScreenshotManager AdmissionScreenshots
#include "platform/macos/macos_recording_port.mm"
#undef SCScreenshotManager
#undef can_capture
#undef VTCompressionSessionEncodeFrame
#undef VTSessionSetProperty
#undef CMClockGetTime
#include "platform/macos/macos_cast_player.mm"
#include "test_support.hpp"

#include <numeric>

#include "macos_cast_samples.hpp"
#include "macos_cast_trace.hpp"

namespace hdrshot {
namespace {

#include "macos_cast_tone.hpp"
#include "macos_recording_reference_white.hpp"

void render_offscreen(const mac_cast::Image& image, const CastMedia& media, double code) {
  auto device = MTLCreateSystemDefaultDevice();
  mac_cast::Renderer renderer;
  HDRSHOT_CHECK(device && renderer.open(device));
  auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
      width:16 height:16 mipmapped:NO];
  desc.usage = MTLTextureUsageRenderTarget;
  desc.storageMode = MTLStorageModeShared;
  auto target = [device newTextureWithDescriptor:desc];
  const auto render = [&](bool edr, bool mapping) {
    auto command = renderer.render(image, target, media, edr, mapping,
        QRectF(0, 0, target.width, target.height));
    HDRSHOT_CHECK(command != nil);
    [command commit];
    [command waitUntilCompleted];
    HDRSHOT_CHECK(command.status == MTLCommandBufferStatusCompleted);
    __fp16 rgba[4]{};
    [target getBytes:rgba bytesPerRow:8 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
    HDRSHOT_CHECK_NEAR(rgba[3], 1., .001);
    return double(rgba[1]);
  };
  if (media.color == "pq") {
    double pq = std::pow((code - 16.) / 219., 32. / 2523.);
    double nits = 10000. * std::pow((pq - 3424. / 4096.) / (2413. / 128. - 2392. / 128. * pq), 16384. / 2610.);
    HDRSHOT_CHECK_NEAR(render(true, true), nits/203., .06);
    HDRSHOT_CHECK_NEAR(render(false, false), 1., .001);
    HDRSHOT_CHECK_NEAR(render(false, true), nits/203. * cast_tone::gain(nits/203.), .02);
  } else {
    const double linear = std::pow(((code - 16.) / 219. + .055) / 1.055, 2.4);
    HDRSHOT_CHECK_NEAR(render(false, true), linear, .015);
  }
}

bool muted_renderer{};

ResolvedRecording test_mode(CastFrameRate fps = CastFrameRate::fps_30) {
  ResolvedRecording mode{};
  mode.selection.local_pixels = {0, 0, 320, 180};
  mode.target = RecordingTarget::cast;
  mode.chroma = RecordingChroma::yuv420;
  mode.cast_settings = RecordingCastSettings{CastPreference::smooth, fps};
  mode.format = cast_format(RecordingRange::sdr, *mode.cast_settings);
  return mode;
}

void enqueue_rejections() {
  using M = CastMetric;
  const auto t = [](int ms) { return CMTimeMake(ms, 1000); };
  const SourceClock clock(t(5000));
  const auto trace = std::make_shared<test::TraceTotals>();
  const auto sink = std::make_shared<Sink>();
  sink->observer = trace;
  const auto gate = std::make_shared<RecordingScopeGate>(1);
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=test_mode(), .output_directory={},
                                 .cast=sink, .scope_gate=gate}, [](auto, auto){}, files);
  OwnedPixel pixel(synthetic(owner.request.resolved, 80), CVPixelBufferRelease);
  const CastSource proof{};
  const Pending retried{};
  const CastSnapshot recent{.requested=t(4500)}, expired{.requested=t(4000)};
  const auto reasons = [&] {
    std::uint64_t sum = 0;
    for (auto i = int(M::mac_reject_pts_nonnumeric); i <= int(M::mac_reject_no_bound); ++i)
      sum += (*trace)[static_cast<M>(i)];
    return sum;
  };
  const auto reject = [&](M cause, CMTime pts, CMTime obtained, std::optional<CMTime> display = {},
                          std::optional<CastSnapshot> shot = {}, unsigned startup = 0,
                          std::source_location where = std::source_location::current()) {
    const auto before = (*trace)[M::capture_reject], prior = (*trace)[cause], stale = (*trace)[M::stale];
    const auto size = owner.pending.size();
    const auto head = size ? owner.pending.front().source : kCMTimeZero;
    for (bool retry : {false, true}) {
      owner.enqueue(pixel.get(), pts, startup, obtained, display, shot, proof, retry ? &retried : nullptr);
      test::check((*trace)[cause] == prior + 1 && (*trace)[M::capture_reject] == before + 1 &&
                  reasons() == before + 1 && trace->paired_rejections == before + 1 &&
                  (*trace)[M::stale] == stale + retry && (*trace)[M::mac_stale_retry] == stale + retry &&
                  !trace->mismatched_batches, "one paired first cause, retry only stale", where);
      test::check(owner.pending.size() == size && (!size || !CMTimeCompare(owner.pending.front().source, head)),
                  "rejection preserves the pending image", where);
    }
  };

  // Several invalid clocks at once must still produce just the first reason.
  {
    const SourceClock bad_now(t(-1));
    reject(M::mac_reject_lower_invalid, t(1), kCMTimeInvalid, {}, CastSnapshot{});
    reject(M::mac_reject_now_invalid, t(1), kCMTimeInvalid);
  }
  reject(M::mac_reject_obtained_invalid, t(-1), kCMTimeInvalid);
  reject(M::mac_reject_obtained_after_now, t(-1), t(5001));
  reject(M::mac_reject_source_invalid, t(-1), t(5000), kCMTimeInvalid);
  reject(M::mac_reject_source_before_lower, t(4499), t(5000), kCMTimeInvalid, recent);
  reject(M::mac_reject_displayed_invalid, t(5001), t(5000), kCMTimeInvalid);
  reject(M::mac_reject_displayed_invalid, t(5000), t(5000), kCMTimeInvalid);
  reject(M::mac_reject_displayed_before_lower, t(4500), t(5000), t(4499), recent);
  reject(M::mac_reject_source_before_lower, t(5000), t(4499), t(5001), recent);
  reject(M::mac_reject_snapshot_expired, t(5000), t(5000), {}, expired);
  owner.enqueue(pixel.get(), t(4500), 0, t(4500), t(4500), recent, proof);
  HDRSHOT_CHECK(owner.pending.size() == 1 && owner.pending.front().cast_snapshot);
  CFRelease(owner.pending.front().pixel);
  owner.pending.clear();

  auto& bounds = owner.cast_replacement;
  bounds.context = proof;
  bounds.lower = t(4600);
  bounds.displayed = t(4600);
  owner.enqueue(pixel.get(), t(4600), 0, t(5000), {}, {}, proof);
  HDRSHOT_CHECK(owner.pending.size() == 1 && !owner.pending.front().displayed);
  reject(M::mac_reject_startup_pending, t(4600), t(5000), {}, {}, 1);
  owner.first_accepted = RecordingClock::now();
  reject(M::mac_reject_startup_accepted, t(4600), t(5000), {}, {}, 1);
  reject(M::mac_reject_snapshot_pending, t(4600), t(5000), {}, expired);
  reject(M::mac_reject_pending_pts, t(4600), t(5000), t(4599));
  reject(M::mac_reject_pending_pts, t(4599), t(5000));
  reject(M::mac_reject_display_floor, t(4700), t(5000), t(4599));
  bounds.displayed.reset();
  reject(M::mac_reject_no_bound, t(4700), t(5000), t(4599));
  owner.enqueue(pixel.get(), t(4700), 0, t(5000), t(4600), {}, proof);
  HDRSHOT_CHECK(!CMTimeCompare(owner.pending.front().source, t(4700)));
  // Equal and older PTS cannot replace the last validated callback.
  reject(M::mac_reject_pending_pts, t(4600), t(5000));
  owner.enqueue(pixel.get(), t(4800), 0, t(5000), {}, {}, proof);
  HDRSHOT_CHECK(!CMTimeCompare(owner.pending.front().source, t(4800)));
  owner.enqueue(pixel.get(), t(5000), 0, t(5000), t(5000), {}, proof, &retried);
  HDRSHOT_CHECK(!CMTimeCompare(owner.pending.front().source, t(5000)));
  gate->close(RecordingClock::now());
  reject(M::mac_reject_scope, t(-1), kCMTimeInvalid);
  owner.boundary = RecordingStop{{1}, RecordingStopReason::user, RecordingClock::now()};
  reject(M::mac_reject_boundary, t(-1), kCMTimeInvalid);
  reject(M::mac_reject_pts_nonnumeric, kCMTimeInvalid, kCMTimeInvalid);
  HDRSHOT_CHECK((*trace)[M::capture_queue] == 4 && (*trace)[M::snapshot] == 1 &&
                (*trace)[M::replaced] == 3 && (*trace)[M::deferred] == 1);
  HDRSHOT_CHECK((*trace)[M::mac_replace_pending] == 3 && (*trace)[M::mac_hold_pace] == 1 &&
                (*trace)[M::mac_shot_reject] == 8 && (*trace)[M::mac_both_ahead] == 1);
  CFRelease(owner.pending.front().pixel);
  owner.pending.clear();
}

void open_test_encoder(Capture& owner) {
  HDRSHOT_CHECK(owner.configure_cast());
  HDRSHOT_CHECK(!make_encoder(owner.request.resolved, Capture::encoded, &owner, &owner.encoder, true));
  HDRSHOT_CHECK(!owner.configure_encoder());
}

void begin_audio(Capture& owner) {
  HDRSHOT_CHECK(owner.configure_cast());
  owner.audio.emplace(owner.request.attempt.value, recording_audio_rate, audio_limits);
  HDRSHOT_CHECK(owner.timeline.start(*media_time(owner.host_pts)));
  owner.first_sync = true;
  owner.sync_generation = owner.encoder_plan.generation;
  owner.first_accepted = owner.host_snapshot;
}

#include "macos_cast_mix.hpp"

void exercise(QString color, bool audio = false, bool use444 = false) {
  const bool pq = color == "pq";
  auto mode = test_mode();
  mode.format.range = pq ? RecordingRange::hdr : RecordingRange::sdr;
  mode.format.sdr_gamut = color == "p3" ? RecordingSdrGamut::display_p3 : RecordingSdrGamut::bt709;
  mode.chroma = use444 ? RecordingChroma::yuv444 : RecordingChroma::yuv420;
  mode.audio = {audio, audio};
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  if (audio) {
    owner.audio.emplace(1, recording_audio_rate, audio_limits);
    for (auto source : audio_sources) owner.change_audio(source, 1, true, owner.host_snapshot);
  }
  if (use444 || color == "p3") {
    // Exercise explicit legacy receive formats, never advertise them as SSC2.
    HDRSHOT_CHECK(!owner.configure_cast());
    HDRSHOT_CHECK(sink->configure_video(320, 180, CastPreference::smooth, CastFrameRate::fps_30));
    owner.encoder_plan = sink->video_plan();
  } else HDRSHOT_CHECK(owner.configure_cast());
  const auto status = make_encoder(mode, Capture::encoded, &owner, &owner.encoder, true);
  if (status && use444) {
    dispose_encoder(owner.encoder);
    std::cout << "444 unsupported on this encoder: " << status << '\n';
    return;
  }
  HDRSHOT_CHECK(!status && !owner.configure_encoder());
  std::thread worker([&] { @autoreleasepool {
    Identity converter;
    owner.process_pending(converter);
  }});
  auto base = RecordingClock::now();
  const auto time = [&](int i) { return owner.source_time(base + i * 10ms); };
  for (int i = 0; i < (audio ? 86 : 66); ++i) {
    std::this_thread::sleep_until(base + i * 10ms);
    if (audio && i < 60) {
      const auto at = *media_time(time(i));
      AudioInput::Entry packet;
      packet.packet = NativeAudioPacket{at, 48000, {}, 2, std::vector<float>(960, .125f)};
      packet.generation = 1;
      owner.stage_audio(Source::system, std::move(packet));
      if (i < 18)
        owner.stage_audio(Source::microphone, {.packet = NativeAudioPacket{at, 48000, {}, 1,
            std::vector<float>(480, .25f)}, .generation = 1});
      else if (i == 18)
        owner.change_audio(Source::microphone, 1, false, base + i * 10ms, RecordingSourceError::disconnected);
    }
    if (i == 5 || i == 14) {
      auto* frame = synthetic(mode, i == 5 ? 80 : 155);
      owner.enqueue(frame, time(i));
      CFRelease(frame);
    }
  }
  owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  worker.join();
  VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  owner.process_encoded(true);
  dispose_encoder(owner.encoder);
  if (owner.failure) std::cerr << owner.failure->safe_context.at("reason") << '\n';
  HDRSHOT_CHECK(!owner.failure && !owner.writer.writer && !owner.pcm.frames());
  HDRSHOT_CHECK(sink->stops == 1 && !sink->late);
  HDRSHOT_CHECK(sink->frames.size() >= 3);
  const auto& first = sink->frames.front();
  const auto& last = sink->frames.back();
  HDRSHOT_CHECK(first.stamp == 0 && first.key && last.key && last.stamp >= 500000 && last.stamp < 630000);
  const CastMedia spec{{320, 180}, pq ? 10 : 8, use444 ? 444 : 420, color, audio};
  mac_cast::Decoder decoder(spec);
  qint64 previous = -1;
  for (const auto& frame : sink->frames) {
    HDRSHOT_CHECK(frame.stamp > previous && decoder.decode(frame.stamp, frame.key, frame.bytes));
    previous = frame.stamp;
  }
  mac_cast::Decoder late(spec);
  HDRSHOT_CHECK(!late.decode(last.stamp, false, last.bytes));
  auto image = late.decode(last.stamp, true, last.bytes);
  HDRSHOT_CHECK(image != nullptr);
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  auto* data = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
  const int value = data[pq ? 1 : 0];
  CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
  HDRSHOT_CHECK_NEAR(value, 155, 3);
  render_offscreen(image, spec, 155.);
  mac_cast::VideoQueue scheduled(spec);
  scheduled.push(last.stamp, true, last.bytes);
  mac_cast::Image queued;
  const auto deadline = RecordingClock::now() + 1s;
  while (!queued && RecordingClock::now() < deadline) {
    HDRSHOT_CHECK(scheduled.poll(last.stamp - 1, queued) && !queued);
    HDRSHOT_CHECK(scheduled.poll(last.stamp, queued));
    std::this_thread::sleep_for(1ms);
  }
  HDRSHOT_CHECK(queued != nullptr);
  scheduled.push(last.stamp - 1, true, last.bytes);
  HDRSHOT_CHECK(!scheduled.poll(last.stamp, queued));
  auto wrong = spec;
  wrong.size.setWidth(318);
  HDRSHOT_CHECK(!mac_cast::Decoder(wrong).decode(last.stamp, true, last.bytes));
  wrong = spec;
  wrong.color = color == "p3" ? "709" : "p3";
  HDRSHOT_CHECK(!mac_cast::Decoder(wrong).decode(last.stamp, true, last.bytes));
  if (audio) {
    HDRSHOT_CHECK(owner.input(Source::microphone).faulted && owner.input(Source::system).faulted);
    HDRSHOT_CHECK(sink->pcm.size() > 41000 && sink->stamps.front() == 0 && sink->stamps.back() < 550000);
    HDRSHOT_CHECK(std::ranges::is_sorted(sink->stamps));
    HDRSHOT_CHECK(sink->pcm.at(1000) > 9000 && sink->pcm.at(40000) == 4096);
  } else HDRSHOT_CHECK(sink->pcm.empty());
  std::cout << color.toStdString() << " " << spec.chroma << " frames=" << sink->frames.size()
            << " still IDR us=" << last.stamp << " stereo frames=" << sink->pcm.size()/2 << '\n';
}

// Drive deadlines without sleeping or assuming any particular VT callback order.
void work_deadlines() {
  auto mode = test_mode(CastFrameRate::fps_60);
  NoFiles files;
  auto sink = std::make_shared<Sink>();
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  const auto now = RecordingClock::now();
  HDRSHOT_CHECK(owner.configure_cast());
  owner.encoder_plan.request_idr = false;
  owner.applied_plan = owner.encoder_plan.revision;
  owner.first_sync = true;
  owner.next_cast_idr = 500ms;
  owner.cast_still_after = now + 70ms;
  owner.last_surface.reset(synthetic(mode, 94));
  owner.surface_generation = owner.encoder_plan.generation;
  HDRSHOT_CHECK(!owner.cast_work(now + 69ms, 580ms).refresh);
  HDRSHOT_CHECK(!owner.cast_work(now + 70ms, 499ms).refresh);
  HDRSHOT_CHECK(owner.cast_work(now + 70ms, 500ms).refresh);
  owner.pending.emplace_back();
  HDRSHOT_CHECK(!owner.cast_work(now + 100ms, 550ms).refresh);
  owner.pending.clear();

  int ids[3]{};
  const auto oldest = CMTimeMake(7, 60);
  owner.in_flight.emplace(&ids[0], Submission{oldest, false, now});
  HDRSHOT_CHECK(owner.cast_work(now + 39ms, 2s).wake == now + 40ms);
  HDRSHOT_CHECK(CMTimeCompare(owner.cast_work(now + 40ms, 2s).through, oldest) == 0);
  owner.in_flight.emplace(&ids[2], Submission{CMTimeMake(9, 60), false, now + 30ms});
  owner.pending.emplace_back();
  HDRSHOT_CHECK(!CMTIME_IS_NUMERIC(owner.cast_work(now + 31ms, 2s).through));
  owner.in_flight.emplace(&ids[1], Submission{CMTimeMake(8, 60), false, now + 16ms});
  const auto full = owner.cast_work(now + 32ms, 2s);
  HDRSHOT_CHECK(CMTIME_IS_NUMERIC(full.through) && CMTimeCompare(full.through, oldest) == 0);
  owner.pending.clear();
  HDRSHOT_CHECK(!CMTIME_IS_NUMERIC(owner.cast_work(now + 32ms, 2s).through));
  owner.in_flight.erase(&ids[0]);
  HDRSHOT_CHECK(owner.cast_work(now + 41ms, 2s).wake == now + 56ms);
}

void low_rate_and_startup_retry() {
  auto mode = test_mode();
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  Identity converter;
  const auto now = RecordingClock::now();
  const auto host = *media_time(owner.source_time(now));
  HDRSHOT_CHECK(!owner.needs_startup_snapshot(host));
  drop_count = 1;
  HDRSHOT_CHECK(owner.submit({synthetic(mode, 60), owner.source_time(now - 2ms)}, converter));
  HDRSHOT_CHECK(!owner.first_sync && !owner.first_accepted && !owner.timeline.origin() && !owner.failure);
  HDRSHOT_CHECK(!owner.last_surface && sink->frames.empty() && owner.needs_startup_snapshot(host));
  // Supply the protected startup snapshot without accessing any screen.
  HDRSHOT_CHECK(owner.submit({synthetic(mode, 190), owner.source_time(now), true, startup_snapshot_sequence}, converter));
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
  owner.process_encoded();
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(owner.first_sync && !owner.needs_startup_snapshot(host) && sink->frames.size() == 1);
  HDRSHOT_CHECK(sink->frames[0].stamp == 0 && sink->frames[0].key);

  // Retain the two-slot, eager completion policy for the 30 Hz preset.
  int ids[2]{};
  owner.in_flight.emplace(&ids[0], Submission{CMTimeMake(1, 30), false, now});
  HDRSHOT_CHECK(owner.cast_work(now, host).drain);
  owner.pending.emplace_back();
  HDRSHOT_CHECK(!owner.cast_work(now, host).drain);
  owner.in_flight.emplace(&ids[1], Submission{CMTimeMake(2, 30), false, now});
  const auto work = owner.cast_work(now, host);
  HDRSHOT_CHECK(work.drain && !CMTIME_IS_NUMERIC(work.through));
}

void failed_first_output() {
  auto mode = test_mode();
  NoFiles files;
  auto sink = std::make_shared<Sink>();
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  HDRSHOT_CHECK(owner.configure_cast());
  int first{};
  owner.first_token = &first;
  owner.first_accepted = RecordingClock::now();
  owner.in_flight.emplace(&first, Submission{owner.host_pts, true, *owner.first_accepted, owner.encoder_plan});
  Capture::encoded(&owner, &first, noErr, kVTEncodeInfo_FrameDropped, nullptr);
  HDRSHOT_CHECK(owner.encoded_samples.size() == 1 && !owner.first_sync && owner.in_flight.empty());
  owner.process_encoded();
  HDRSHOT_CHECK(owner.failure && !owner.first_sync && owner.encoded_samples.empty());
  HDRSHOT_CHECK(owner.failure->safe_context.at("reason") == "recording_first_sync");
  HDRSHOT_CHECK(sink->frames.empty() && sink->pcm.empty() && sink->stops == 1);
}

// A delayed capture timestamp does not mean the screen has been idle since
// the most recent delivery. Do not immediately resubmit that same surface.
void old_pts_after_delivery() {
  auto mode = test_mode();
  mode.format.range = RecordingRange::sdr;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  auto* a = synthetic(mode, 94);
  const auto base = RecordingClock::now();
  owner.enqueue(a, owner.source_time(base - 600ms));
  CFRelease(a);
  std::thread worker([&] { @autoreleasepool {
    Identity converter;
    owner.process_pending(converter);
  }});
  while (sink->delivered.load() < 2 && RecordingClock::now() < base + 800ms)
    std::this_thread::sleep_for(1ms);
  const auto elapsed = RecordingClock::now() - base;
  owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  worker.join();
  VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  owner.process_encoded(true);
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(!owner.failure && sink->frames.size() == 2 && !sink->late);
  std::cout << "old source, first still at " << std::chrono::duration<double,std::milli>(elapsed).count() << " ms\n";
  HDRSHOT_CHECK(elapsed >= 70ms);
  HDRSHOT_CHECK(sink->frames.back().key && sink->frames.back().stamp >= 670000);
}

void close_during_conversion() {
  auto mode = test_mode();
  mode.format.range = RecordingRange::sdr;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  Identity converter;
  auto* a = synthetic(mode, 90);
  // The synthetic capture timestamp and Pending::obtained use the same host clock.
  const auto source = mac_cast::host_time();
  HDRSHOT_CHECK(owner.submit({a, source}, converter));
  HDRSHOT_CHECK(owner.next_submission == 1);
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
  owner.process_encoded();
  HDRSHOT_CHECK(owner.first_sync && sink->frames.size() == 1);
  struct Cutoff {
    Capture& owner;
    bool called{};
    CVPixelBufferRef convert(CVPixelBufferRef pixel) {
      called = true;
      owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
      return CVPixelBufferRetain(pixel);
    }
  } stop{owner};
  auto* b = synthetic(mode, 178);
  const auto at = RecordingClock::now() + 40ms;
  const SourceClock clock(owner.source_time(at));
  HDRSHOT_CHECK(owner.submit({b, owner.source_time(at)}, stop, at));
  HDRSHOT_CHECK(stop.called);
  VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  owner.process_encoded(true);
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(!owner.failure && sink->stops == 1 && !sink->late && sink->frames.size() == 1);
  HDRSHOT_CHECK(owner.next_submission == 1);
}

// A was sent successfully. VT declines B synchronously and also declines
// the first two still retries. There are no further capture callbacks.
void last_change_dropped() {
  auto mode = test_mode();
  mode.format.range = RecordingRange::sdr;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  Identity converter;
  const auto base = RecordingClock::now();
  HDRSHOT_CHECK(owner.submit({synthetic(mode, 60), owner.source_time(base - 650ms)}, converter, base - 650ms));
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
  owner.process_encoded();
  HDRSHOT_CHECK(owner.first_sync);
  drop_count = 1;
  HDRSHOT_CHECK(owner.submit({synthetic(mode, 190), owner.source_time(base - 540ms)}, converter, base - 540ms));
  HDRSHOT_CHECK(drop_count == 0 && owner.in_flight.empty());

  std::vector<RecordingClock::time_point> retries;
  std::thread worker([&] { @autoreleasepool {
    drop_count = 2;
    owner.process_pending(converter);
    retries = drop_times;
  }});
  while (sink->delivered.load() < 2 && RecordingClock::now() < base + 1500ms)
    std::this_thread::sleep_for(1ms);
  owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  worker.join();
  VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  owner.process_encoded(true);
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(!owner.failure && sink->frames.size() == 2 && retries.size() == 2);
  HDRSHOT_CHECK(!sink->late && sink->stops == 1);
  const auto& last = sink->frames.back();
  HDRSHOT_CHECK(last.key);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false});
  auto frame = decoder.decode(last.stamp, true, last.bytes);
  HDRSHOT_CHECK(frame && !CVPixelBufferLockBaseAddress(frame.get(), kCVPixelBufferLock_ReadOnly));
  const auto luma = *static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(frame.get(), 0));
  CVPixelBufferUnlockBaseAddress(frame.get(), kCVPixelBufferLock_ReadOnly);
  const auto backoff = retries[1] - retries[0];
  std::cout << "recovered Y=" << int(luma) << " retry ms="
            << std::chrono::duration<double, std::milli>(backoff).count() << '\n';
  HDRSHOT_CHECK_NEAR(luma, 190, 3);
  HDRSHOT_CHECK(backoff >= 20ms);
}

// Two late changes arrive after the still refresh. Both are explicitly
// dropped. Even unsuccessful submissions must advance the encoder clock.
void dropped_late_changes() {
  auto mode = test_mode();
  mode.format.range = RecordingRange::sdr;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  Identity converter;
  const auto base = RecordingClock::now() - 700ms;
  for (int offset : {0, 520}) {
    HDRSHOT_CHECK(owner.submit({.pixel=offset ? CVPixelBufferRetain(owner.last_surface.get()) : synthetic(mode, 60),
                                .source=owner.source_time(base + offset * 1ms),
                                .cast_refresh=offset != 0}, converter, base + offset * 1ms));
    HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
    owner.process_encoded();
  }
  HDRSHOT_CHECK(owner.first_sync && !owner.failure && sink->frames.size() == 2);
  const auto next = owner.next_cast_idr;
  drop_count = 2;
  HDRSHOT_CHECK(owner.submit({.pixel=synthetic(mode, 140), .source=owner.source_time(base + 480ms), .received=base + 530ms}, converter, base + 600ms));
  const auto b = last_drop;
  HDRSHOT_CHECK(owner.submit({.pixel=synthetic(mode, 190), .source=owner.source_time(base + 490ms), .received=base + 610ms}, converter, base + 680ms));
  const auto c = last_drop;
  owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(!owner.failure && owner.in_flight.empty() && drop_count == 0 && next == owner.next_cast_idr);
  const auto delta = media_time(CMTimeSubtract(c, b));
  if (delta) std::cout << "dropped PTS delta ns=" << delta->count() << '\n';
  HDRSHOT_CHECK(delta && *delta >= 1us);
}

// SCK may deliver the last real change just after a synthetic refresh with
// a newer timestamp. The next late joiner must see B even if no C arrives.
void delayed_change() {
  auto mode = test_mode();
  mode.format.range = RecordingRange::sdr;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  open_test_encoder(owner);
  auto* a = synthetic(mode, 60);
  auto* b = synthetic(mode, 190);
  const auto base = RecordingClock::now();
  owner.enqueue(a, mac_cast::host_time());
  CFRelease(a);
  std::thread worker([&] { @autoreleasepool {
    Identity converter;
    owner.process_pending(converter);
  }});
  while (sink->delivered.load() < 2 && RecordingClock::now() < base + 900ms)
    std::this_thread::sleep_for(1ms);
  const bool after_refresh = sink->delivered.load() == 2;
  owner.enqueue(b, owner.source_time(base + 499ms));
  CFRelease(b);
  while (sink->delivered.load() < 4 && RecordingClock::now() < base + 1400ms)
    std::this_thread::sleep_for(1ms);
  owner.cast_screen_lost();
  owner.stop({{1}, RecordingStopReason::interrupted, RecordingClock::now(), 1});
  worker.join();
  VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  owner.process_encoded(true);
  dispose_encoder(owner.encoder);
  HDRSHOT_CHECK(after_refresh && !owner.failure && owner.interruption && sink->stops == 1 && !sink->late);
  const auto& last = sink->frames.back();
  HDRSHOT_CHECK(last.key && last.stamp >= 1000000);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false});
  auto frame = decoder.decode(last.stamp, true, last.bytes);
  HDRSHOT_CHECK(frame && !CVPixelBufferLockBaseAddress(frame.get(), kCVPixelBufferLock_ReadOnly));
  const auto luma = *static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(frame.get(), 0));
  CVPixelBufferUnlockBaseAddress(frame.get(), kCVPixelBufferLock_ReadOnly);
  HDRSHOT_CHECK_NEAR(luma, 190, 3);
  HDRSHOT_CHECK(sink->frames.size() == 4 && sink->frames[2].stamp > sink->frames[1].stamp);
}

// Exercise the same scheduler and native output queue as the viewing surface.
// Keep two independent safeguards on this renderer instance. No global mixer
// settings or other applications are touched.
void receive_silently(const Sink& sink, const std::vector<MediaTime>& arrivals) {
  auto* renderer = [AVSampleBufferAudioRenderer new];
  renderer.volume = 0.f;
  renderer.muted = YES;
  mac_cast::Playback playback;
  HDRSHOT_CHECK(playback.open(renderer) && renderer.muted && renderer.volume == 0.f);
  constexpr qint64 first_idr = 5500000;
  const auto wall = RecordingClock::now();
  playback.start(first_idr);
  std::size_t packets = 0;
  CMTime cursor{};
  bool rendering = false;
  auto min_lead = qint64{1000000};
  while (RecordingClock::now() - wall < 2s) {
    HDRSHOT_CHECK(playback.advance(cursor));
    while (packets < arrivals.size() && RecordingClock::now() - wall >= arrivals[packets] + 20ms) {
      const auto begin = sink.offsets[packets];
      const auto end = packets + 1 == arrivals.size() ? sink.pcm.size() : sink.offsets[packets + 1];
      const auto pts = first_idr + sink.stamps[packets];
      min_lead = std::min<qint64>(min_lead, pts - cursor.value);
      HDRSHOT_CHECK(renderer.muted && renderer.volume == 0.f);
      playback.audio(pts, QByteArray(reinterpret_cast<const char*>(sink.pcm.data() + begin),
                     static_cast<qsizetype>(2 * (end - begin))));
      ++packets;
    }
    rendering |= renderer.status == AVQueuedSampleBufferRenderingStatusRendering;
    if (packets == arrivals.size() && cursor.value > first_idr + sink.stamps.back() + 20000) break;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .004, false);
  }
  std::cout << "muted renderer packets=" << packets << " min lead us=" << min_lead
            << " rendering=" << rendering << " cursor=" << cursor.value << '\n';
  HDRSHOT_CHECK(rendering && !renderer.error && renderer.muted && renderer.volume == 0.f &&
      min_lead > 0 && packets == arrivals.size() && cursor.value > first_idr + sink.stamps.back());
  playback.mute(true);
}

// Deliver complete hardware packets at their trailing edges, interleaving
// normal worker heartbeats. The first sample time is not the arrival time.
void trailing_packets(unsigned rate, unsigned frames) {
  auto mode = test_mode();
  mode.audio = {false, true};
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  begin_audio(owner);
  owner.change_audio(Source::microphone, 1, true, owner.host_snapshot);
  const auto start = *media_time(owner.host_pts);
  const MediaTime period{1000000000LL * frames / rate};
  auto next = period;
  auto beat = MediaTime{20ms};
  std::vector<MediaTime> arrivals;
  unsigned sent = 0;
  while (sent < 8) {
    const auto time = std::min(next, beat);
    if (time == next) {
      AudioInput::Entry packet;
      packet.at = owner.host_snapshot + time;
      packet.packet = NativeAudioPacket{start + period * sent, rate, sent * frames, 1,
          std::vector<float>(frames, float(sent + 1) / 16.f)};
      packet.generation = 1;
      owner.stage_audio(Source::microphone, std::move(packet));
      ++sent;
      next += period;
    }
    if (time == beat) beat += 20ms;
    owner.drain_audio_ingress({});
    HDRSHOT_CHECK(owner.service_audio(start + time, start + time));
    arrivals.resize(sink->stamps.size(), time);
  }
  const auto count = std::size_t(frames) * recording_audio_rate / rate;
  std::cout << rate << " Hz packet frames=" << frames << " received=" << sink->pcm.size()/2
            << " expected=" << count * sent << " first PTS=" << (sink->stamps.empty() ? -1 : sink->stamps.front()) << '\n';
  HDRSHOT_CHECK(sink->pcm.size() == 2 * count * sent);
  for (std::size_t i = 0; i < sink->pcm.size(); ++i)
    HDRSHOT_CHECK(sink->pcm[i] == static_cast<std::int16_t>((i / (2 * count) + 1) * 2048));
  HDRSHOT_CHECK(!owner.input(Source::microphone).faulted && !owner.input(Source::microphone).had_fault);
  HDRSHOT_CHECK(!owner.audio->clipped_packets(Source::microphone));
  HDRSHOT_CHECK(!sink->late && !arrivals.empty());
  for (std::size_t i = 0; i < arrivals.size(); ++i) {
    HDRSHOT_CHECK(sink->stamps[i] == qint64(sink->offsets[i] / 2) * 1000000 / 48000);
    HDRSHOT_CHECK(arrivals[i] + 20ms < 250ms + std::chrono::microseconds(sink->stamps[i]));
  }
  if (muted_renderer) receive_silently(*sink, arrivals);
}

// Supply independent, constant identifiable signals on both lanes. Stop
// one source for 1.5–2 s while checking the surviving PCM and its send age.
// Exercise both a permanent device loss and a recoverable callback outage.
void single_loss(Source missing, unsigned period_ms, bool disconnect, unsigned survivor_ms = 0) {
  auto mode = test_mode();
  mode.audio = {true, true};
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  Capture owner(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                [](auto, auto){}, files);
  begin_audio(owner);
  for (auto source : audio_sources) owner.change_audio(source, 1, true, owner.host_snapshot);
  const auto start = *media_time(owner.host_pts);
  if (!survivor_ms) survivor_ms = period_ms;
  const unsigned cycle = std::lcm(period_ms, survivor_ms);
  const unsigned lost_at = ((400 + cycle - 1) / cycle) * cycle;
  const unsigned resumed_at = lost_at + ((1500 + cycle - 1) / cycle) * cycle;
  const unsigned end = resumed_at + lost_at;
  std::vector<unsigned> ages;
  auto submitted = std::size_t{};
  for (unsigned ms = 1; ms <= end; ++ms) {
    for (auto source : audio_sources) {
      const unsigned duration = source == missing ? period_ms : survivor_ms;
      if (ms % duration || (source == missing && ms > lost_at && (disconnect || ms <= resumed_at))) continue;
      const bool mic = source == Source::microphone;
      const unsigned channels = mic ? 1 : 2;
      const unsigned rate = duration == 128 ? 8000 : 48000;
      AudioInput::Entry packet;
      packet.at = owner.host_snapshot + ms * 1ms;
      packet.packet = NativeAudioPacket{start + (ms - duration) * 1ms, rate,
          mic ? std::optional<recording_media::FrameIndex>{(ms - duration) * rate / 1000} : std::nullopt,
          channels, std::vector<float>(rate * duration / 1000 * channels, mic ? .25f : .125f)};
      packet.generation = 1;
      owner.stage_audio(source, std::move(packet));
    }
    if (ms % period_ms && ms % survivor_ms && ms % 20) continue;
    owner.drain_audio_ingress({});
    HDRSHOT_CHECK(owner.service_audio(start + ms * 1ms, start + ms * 1ms));
    if (disconnect && ms == lost_at)
      owner.change_audio(missing, 1, false, owner.host_snapshot + ms * 1ms, RecordingSourceError::disconnected);
    while (submitted < sink->stamps.size()) {
      const auto stamp = sink->stamps[submitted];
      HDRSHOT_CHECK(stamp == qint64(sink->offsets[submitted] / 2) * 1000000 / 48000);
      if (stamp >= (lost_at + 300) * 1000LL && stamp < resumed_at * 1000LL)
        ages.push_back(ms * 1000 - static_cast<unsigned>(stamp));
      ++submitted;
    }
  }
  HDRSHOT_CHECK(!ages.empty());
  std::ranges::sort(ages);
  auto good = missing == Source::microphone ? Source::system : Source::microphone;
  const auto surviving = missing == Source::microphone ? 4096 : 8192;
  std::size_t mismatches{};
  for (std::size_t i = 0; i < sink->pcm.size(); ++i) {
    const auto ms = i / 96;
    const bool both = ms < lost_at || (!disconnect && ms >= resumed_at);
    if (sink->pcm[i] != (both ? 12288 : surviving)) ++mismatches;
  }
  const auto p95 = ages[ages.size()*95/100];
  std::cout << "lost=" << (missing == Source::microphone ? "mic" : "system") << " packet_ms=" << period_ms << " survivor_ms=" << survivor_ms
            << " p95_us=" << p95 << " max_us=" << ages.back() << " samples_mismatched=" << mismatches
            << " end_ms=" << sink->pcm.size()/96 << " input_end=" << end << '\n';
  HDRSHOT_CHECK(!owner.input(good).had_fault && !owner.input(good).faulted);
  HDRSHOT_CHECK(owner.input(missing).had_fault && owner.input(missing).faulted == disconnect);
  HDRSHOT_CHECK(!owner.audio->clipped_packets(good));
  HDRSHOT_CHECK(!mismatches && sink->pcm.size() >= (end - 100) * 96);
  HDRSHOT_CHECK(p95 <= std::max({100u, period_ms + 40, survivor_ms}) * 1000u);
}

void audio_test() {
  NoFiles files;
  auto receiver = std::make_shared<Sink>();
  Capture owner(RecordingRequest{.attempt={1}, .resolved=test_mode(), .output_directory={}, .cast=receiver},
                [](auto, auto){}, files);
  begin_audio(owner);
  owner.change_audio(Source::microphone, 1, true, owner.host_snapshot + 500ms);
  const auto begin = *media_time(owner.host_pts) + 500ms;
  owner.stage_audio(Source::microphone, {.packet=NativeAudioPacket{begin, 48000, {}, 1, {-1.f, 0.f, 1.f}},
                                        .generation=1});
  owner.drain_audio_ingress({});
  HDRSHOT_CHECK(owner.service_audio(begin + 62500ns, begin + 62500ns));
  const auto& sink = *receiver;
  HDRSHOT_CHECK(!sink.stamps.empty() && !sink.late);
  HDRSHOT_CHECK(sink.stamps.front() == 500000 && sink.pcm == std::vector<std::int16_t>(
      {-32768, -32768, 0, 0, 32767, 32767}));
  AudioStreamBasicDescription desc{48000, kAudioFormatLinearPCM,
      kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 4, 1, 4, 2, 16, 0};
  CMAudioFormatDescriptionRef format{};
  HDRSHOT_CHECK(!CMAudioFormatDescriptionCreate(nullptr, &desc, 0, nullptr, 0, nullptr, nullptr, &format));
  const auto* data = reinterpret_cast<const char*>(sink.pcm.data());
  auto sample = mac_cast::pcm_sample(format, sink.stamps[0], QByteArray(data, 12));
  HDRSHOT_CHECK(sample && CMSampleBufferGetNumSamples(sample) == 3 &&
      CMTimeCompare(pts(sample), CMTimeMake(1, 2)) == 0);
  HDRSHOT_CHECK(!mac_cast::pcm_sample(format, 1, QByteArray(data, 9)));
  CFRelease(sample);
  CFRelease(format);
}

struct Stream {
  NoFiles files;
  std::shared_ptr<Sink> sink;
  std::shared_ptr<Capture> storage = std::make_shared<Capture>(
      RecordingRequest{.attempt={1}, .resolved=test_mode(CastFrameRate::fps_60),
                       .output_directory={}, .cast=sink}, [](auto, auto){}, files);
  Capture& owner = *storage;
  Identity converter;
  const RecordingClock::time_point base{RecordingClock::now()};

  explicit Stream(int approved_fps = 0, bool moonlight = false,
                  std::shared_ptr<Sink> destination = std::make_shared<Sink>()) : sink(std::move(destination)) {
    if (!approved_fps) {
      open_test_encoder(owner);
      return;
    }
    owner.request.scope_gate = std::make_shared<RecordingScopeGate>(41);
    owner.request.resolved.selection.display.id = {mac_cast::fake_display};
    MacRecordingWindowExclusions windows;
    HDRSHOT_CHECK(windows.prepare({1}, {mac_cast::fake_display}, {}).has_value());
    owner.protected_windows = windows.protection({1});
    HDRSHOT_CHECK(owner.protected_windows->mark_ready(41));
    HDRSHOT_CHECK(owner.configure_cast());
    sink->update({2, 1000000, 1000000, approved_fps, false, true, 2, false, false, 2, moonlight});
    owner.encoder_plan = sink->video_plan();
    const SourceClock clock(owner.source_time(base));
    HDRSHOT_CHECK(!make_encoder(owner.request.resolved, Capture::encoded, &owner, &owner.encoder, true));
    HDRSHOT_CHECK(!owner.configure_encoder() && owner.admission.waiting());
  }
  ~Stream() {
    property_order = nullptr;
    ignore_average = false;
    mac_cast::display_valid = true;
    snapshot_reply = nil;
    shot_config = nil;
    shot_filter = nil;
    if (owner.snapshot_gate) owner.snapshot_gate->detach();
    owner.retire_encoder();
    for (auto& frame : owner.pending) CFRelease(frame.pixel);
  }

  void feed(int source_ms, bool deliver = true, int wall_ms = -1) {
    const auto wall = base + (wall_ms < 0 ? source_ms : wall_ms) * 1ms;
    const SourceClock clock(owner.source_time(wall));
    if (sink->video_plan().admission_revision != owner.admission.revision)
      HDRSHOT_CHECK(owner.prepare_cast(sink->video_plan()));
    auto image = synthetic(owner.request.resolved, 95 + source_ms % 64);
    HDRSHOT_CHECK(owner.submit({image, owner.source_time(base + source_ms * 1ms)}, converter, wall));
    if (owner.encoder) HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
    if (deliver) owner.process_encoded();
    HDRSHOT_CHECK(!owner.failure);
  }
};

#include "macos_cast_admission.hpp"
#include "macos_cast_admission_moonlight.hpp"
#include "macos_cast_pacing_cases.hpp"
#include "macos_cast_trace_cases.hpp"

void hot_change() {
  Stream stream;
  auto& sink = *stream.sink;
  auto& owner = stream.owner;
  stream.feed(0);
  stream.feed(20, false);
  HDRSHOT_CHECK(owner.encoded_samples.size() == 1 && sink.frames.size() == 1);
  sink.update({2, 700000, 800000, 30, false, false, 1});
  auto session = owner.encoder;
  std::string order;
  property_order = &order;
  HDRSHOT_CHECK(owner.prepare_cast(sink.plan) && order == "APF");
  owner.process_encoded();
  // The old reference is still valid but cannot acknowledge the new rate.
  HDRSHOT_CHECK(sink.frames.size() == 2 && sink.frames.back().plan.revision == 1 && sink.reports.size() == 1);
  stream.feed(40);            // source and wall both too early
  stream.feed(60, true, 40);  // wall too early
  stream.feed(45, true, 60);  // source too early
  HDRSHOT_CHECK(owner.next_submission == 2);
  stream.feed(60);
  HDRSHOT_CHECK(owner.encoder == session && sink.frames.size() == 3 && sink.reports.size() == 2);
  const auto actual = sink.reports.back();
  HDRSHOT_CHECK(actual.revision == 2 && actual.fps == 30 && actual.target_bps == 700000 &&
                actual.peak_bps == 800000 && actual.first_pts_us == 60000);
  order.clear();
  sink.update({3, 1000000, 1000000, 60, false, true, 1});
  sink.reject = true;
  stream.feed(80);
  HDRSHOT_CHECK(order == "PAF" && sink.reports.size() == 2 && sink.plan.request_idr);
  sink.reject = false;
  stream.feed(100);
  HDRSHOT_CHECK(sink.reports.size() == 3 && sink.reports.back().first_pts_us == 100000 &&
                !sink.plan.request_idr && sink.frames.back().key && !sink.bad_reports);
  property_order = nullptr;
}

void failed_setter_and_rebuild() {
  Stream stream;
  auto& sink = *stream.sink;
  auto& owner = stream.owner;
  stream.feed(0);
  sink.update({2, 500000, 1000000, 30, false, false, 1});
  ignore_average = true;  // A successful property call with no actual effect.
  stream.feed(40);
  ignore_average = false;
  stream.feed(80);
  HDRSHOT_CHECK(sink.frames.size() == 1 && sink.reports.size() == 2 && !owner.sync_generation);
  const auto failure = sink.reports.back();
  HDRSHOT_CHECK(failure.status == CastVideoStatus::configuration_failed && failure.first_pts_us == -1 &&
                failure.target_bps == 1000000 && failure.fps == 30);
  sink.update({3, 500000, 500000, 15, false, true, 2, true});
  auto old = owner.encoder;
  CFRetain(old);
  stream.feed(120);
  const bool new_session = owner.encoder != old;
  CFRelease(old);
  auto rebuilt = owner.encoder;
  stream.feed(200);
  HDRSHOT_CHECK(new_session && rebuilt == owner.encoder && sink.frames.size() == 3);
  HDRSHOT_CHECK(sink.frames[1].key && sink.frames[1].plan.generation == 2 && !sink.bad_reports);
  HDRSHOT_CHECK(sink.reports.size() == 3 && sink.reports.back().first_pts_us == 120000 &&
                sink.reports.back().fps == 15 && sink.reports.back().status == CastVideoStatus::applied);
}

void callback_fences() {
  Stream stream;
  auto& sink = *stream.sink;
  auto& owner = stream.owner;
  stream.feed(0);
  int drops[2]{};
  for (auto& token : drops) {
    owner.in_flight.emplace(&token, Submission{owner.host_pts, false, stream.base, sink.plan});
    Capture::encoded(&owner, &token, noErr, kVTEncodeInfo_FrameDropped, nullptr);
  }
  owner.process_encoded();
  HDRSHOT_CHECK(sink.reports.size() == 3 && sink.reports[1].status == CastVideoStatus::dropped &&
                sink.reports[2].status == CastVideoStatus::dropped && owner.sync_generation == 1);
  stream.feed(20, false);
  int late{}, failed{};
  owner.in_flight.emplace(&late, Submission{owner.host_pts, false, stream.base, sink.plan});
  owner.in_flight.emplace(&failed, Submission{owner.host_pts, false, stream.base, sink.plan});
  Capture::encoded(&owner, &failed, kVTInvalidSessionErr, 0, nullptr);
  sink.update({2, 600000, 600000, 30, false, true, 2, true});
  owner.process_encoded();  // includes a real frame and a failed old callback
  HDRSHOT_CHECK(sink.frames.size() == 1 && sink.reports.size() == 3 && !owner.failure);
  stream.feed(80);
  Capture::encoded(&owner, &late, kVTInvalidSessionErr, 0, nullptr);
  HDRSHOT_CHECK(owner.in_flight.empty() && owner.encoded_samples.empty() && !sink.bad_reports);
  HDRSHOT_CHECK(sink.frames.size() == 2 && sink.frames.back().key && sink.reports.size() == 4);
  sink.update({3, 550000, 550000, 30, false, false, 2});
  stream.feed(120, false);
  owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
  owner.process_encoded();
  HDRSHOT_CHECK(sink.frames.size() == 2 && sink.reports.size() == 4 && sink.stops == 1 &&
                !owner.failure && !sink.late);
}

void conversion_boundary() {
  Stream stream;
  auto& sink = *stream.sink;
  auto& owner = stream.owner;
  stream.feed(0);
  struct Pause {
    Sink& sink;
    CVPixelBufferRef convert(CVPixelBufferRef image) {
      sink.update({2, 0, 0, 0, true, false, 2});
      return CVPixelBufferRetain(image);
    }
  } pause{sink};
  const auto at = stream.base + 20ms;
  const SourceClock clock(owner.source_time(at));
  HDRSHOT_CHECK(owner.submit({.pixel=synthetic(owner.request.resolved, 190),
                              .source=owner.source_time(at), .received=at}, pause, at));
  HDRSHOT_CHECK(!owner.prepare_cast(sink.plan) && owner.next_submission == 1 && sink.frames.size() == 1);
  HDRSHOT_CHECK(sink.reports.back().status == CastVideoStatus::suspended && !sink.bad_reports);
  auto* stale = CVPixelBufferRetain(owner.last_surface.get());
  sink.update({3, 700000, 700000, 30, false, true, 3, true});
  const auto resumed = stream.base + 100ms;
  const SourceClock after(owner.source_time(resumed));
  HDRSHOT_CHECK(owner.prepare_cast(sink.plan) && !owner.cast_work(resumed, 100ms).refresh);
  HDRSHOT_CHECK(!owner.last_surface);
  HDRSHOT_CHECK(owner.submit({.pixel=stale,
                              .source=owner.source_time(resumed), .cast_refresh=true},
                             stream.converter, resumed));
  HDRSHOT_CHECK(owner.next_submission == 1);
  HDRSHOT_CHECK(owner.submit({synthetic(owner.request.resolved, 172), owner.source_time(resumed)},
                             stream.converter, resumed));
  HDRSHOT_CHECK(!VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid));
  owner.process_encoded();
  HDRSHOT_CHECK(sink.frames.size() == 2 && !sink.bad_reports && sink.reports.size() == 3);
  const auto& frame = sink.frames.back();
  HDRSHOT_CHECK(frame.key && frame.stamp == 100000 && frame.plan.generation == 3 && frame.capture == 3);
  mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false, true, true});
  auto image = decoder.decode(frame.stamp, frame.key, frame.bytes);
  HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  const auto y = *static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
  CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
  HDRSHOT_CHECK_NEAR(y, 172, 3);
}

void suspended_still() {
  Stream stream;
  auto& sink = *stream.sink;
  auto& owner = stream.owner;
  stream.feed(0);
  std::thread worker([&] { @autoreleasepool { owner.process_pending(stream.converter); } });
  struct Stop {
    Capture& owner;
    std::thread& worker;
    ~Stop() {
      owner.stop({{1}, RecordingStopReason::user, RecordingClock::now(), 1});
      worker.join();
    }
  } stop{owner, worker};
  const auto wait = [&](std::uint64_t revision, CastVideoStatus status) {
    const auto deadline = RecordingClock::now() + 2s;
    while (RecordingClock::now() < deadline) {
      {
        std::lock_guard lock(sink.mutex);
        if (sink.reports.back().revision == revision) return sink.reports.back().status == status;
      }
      std::this_thread::sleep_for(2ms);
    }
    return false;
  };
  sink.update({2, 0, 0, 0, true, false, 2});
  HDRSHOT_CHECK(wait(2, CastVideoStatus::suspended));
  std::this_thread::sleep_for(560ms);
  HDRSHOT_CHECK(sink.delivered == 1);
  sink.update({3, 500000, 500000, 15, true, true, 3, true, true});
  HDRSHOT_CHECK(wait(3, CastVideoStatus::applied));
  sink.update({4, 0, 0, 0, true, false, 4});
  HDRSHOT_CHECK(wait(4, CastVideoStatus::suspended));
  auto pixel = synthetic(owner.request.resolved, 190);
  owner.enqueue(pixel, owner.source_time(RecordingClock::now()));
  CFRelease(pixel);
  std::this_thread::sleep_for(550ms);
  HDRSHOT_CHECK(sink.delivered == 1);
  const auto resumed = RecordingClock::now();
  sink.update({5, 650000, 650000, 30, false, true, 5, true});
  std::this_thread::sleep_for(120ms);
  HDRSHOT_CHECK(sink.delivered == 1);
  pixel = synthetic(owner.request.resolved, 169);
  owner.enqueue(pixel, mac_cast::host_time());
  CFRelease(pixel);
  HDRSHOT_CHECK(wait(5, CastVideoStatus::applied));
  // Local request for another IDR within the current admission.
  sink.update({6, 950000, 950000, 60, false, true, 5, false, false, 5});
  HDRSHOT_CHECK(wait(6, CastVideoStatus::applied));
  std::lock_guard lock(sink.mutex);
  HDRSHOT_CHECK(sink.frames.size() >= 3 && !sink.probes.empty() && !sink.late && !sink.bad_reports);
  HDRSHOT_CHECK(sink.probes.front().key && sink.probes.front().plan.generation == 3 && !sink.probes.front().capture);
  HDRSHOT_CHECK(sink.frames[1].key && sink.frames[1].plan.generation == 5 &&
                sink.frames[1].stamp >= std::chrono::duration_cast<std::chrono::microseconds>(resumed - stream.base).count());
  for (const auto& frame : {sink.frames[1], sink.frames[2]}) {
    mac_cast::Decoder decoder({{320, 180}, 8, 420, "709", false});
    auto image = decoder.decode(frame.stamp, frame.key, frame.bytes);
    HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
    const auto y = *static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
    CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly);
    HDRSHOT_CHECK(frame.capture == 5);
    HDRSHOT_CHECK_NEAR(y, 169, 3);
  }
}

void session() {
  NSDictionary* active = @{(__bridge NSString*)kCGSessionOnConsoleKey:@YES,
      (__bridge NSString*)kCGSessionLoginDoneKey:@YES};
  NSMutableDictionary* locked = [active mutableCopy];
  locked[@"CGSSessionScreenIsLocked"] = @YES;
  HDRSHOT_CHECK(mac_cast::active_session(@[active], active));
  HDRSHOT_CHECK(!mac_cast::active_session(@[locked], active));
  HDRSHOT_CHECK(!mac_cast::active_session(@[active], locked));
  HDRSHOT_CHECK(!mac_cast::active_session(@[], active));
  HDRSHOT_CHECK(!mac_cast::active_session(@[active], nil));
  HDRSHOT_CHECK(!mac_cast::protected_filter(nil, nil));
}

}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  using namespace hdrshot;
  using namespace std::chrono_literals;
  if (argc == 2 && std::string_view(argv[1]) == "--trace-only") {
    @autoreleasepool { return test::run({{"cast video counters", cast_pacing::video_counters},
                                       {"first rejection per capture", enqueue_rejections},
                                       {"source and display skew", trace_cases::clocks},
                                       {"submission and approval counters", trace_cases::submission},
                                       {"pending timestamp and stop race", trace_cases::popped},
                                       {"deferral and replacement counters", trace_cases::deferral}}); }
  }
  const std::vector<test::TestCase> white_cases{
      {"HDR reference white through Metal, 420 cast and 420/444 recording", video_white::convert},
      {"Canonical P3 capture evidence and invalid white settings", video_white::attachments},
      {"SDR pixels independent of HDR reference white", video_white::sdr}};
  if (argc == 2 && std::string_view(argv[1]) == "--reference-white") {
    @autoreleasepool { return test::run(white_cases); }
  }
  if (argc == 2 && std::string_view(argv[1]) == "--tone-only") {
    @autoreleasepool {
      return test::run({{"PQ ramp and saturated patches through Metal", cast_tone::offscreen}});
    }
  }
  muted_renderer = argc == 2 && std::string_view(argv[1]) == "--muted-renderer";
  const bool mix_only = argc == 2 && std::string_view(argv[1]) == "--mix-only";
  const bool admission_only = argc == 2 && std::string_view(argv[1]) == "--admission-only";
  if (argc != 1 && !muted_renderer && !mix_only && !admission_only) return 2;
  if (admission_only) {
    @autoreleasepool {
      return test::run({{"Moonlight approvals, late callbacks and one-second IDR", moonlight_admissions},
                        {"Moonlight shared reference recovery and revocation", moonlight_recovers_and_revokes}});
    }
  }
  @autoreleasepool {
    std::vector<test::TestCase> cases{
        {"mix skips superseded transitions and delayed packets", mix_skips_invalid_transition},
        {"mix compares generations only within a source", mix_cross_lane_identity},
        {"mix keeps an uninterrupted source adjacent", mix_adjacent_with_common_source},
        {"mix publishes explicit silence before reopening", mix_explicit_silence_and_reopen},
        {"mix retires both replaced generations", mix_both_replaced},
        {"mix never infers continuity from unannounced or interrupted inputs", mix_unconfirmed_or_faulted_source},
        {"mix retires stale callbacks across same-endpoint reconnects", mix_same_endpoint_reopened},
        {"mix closes before exceeding the exact integer limit", mix_revision_ceiling}};
    if (!mix_only) cases.insert(cases.end(), {{"console and protection", session},
                      {"source and acquisition clocks, rounding and rate precision", admission_clocks},
                      {"15 Hz, delayed admission preserves prior video and PCM", [] { admitted_still(15); }},
                      {"30 Hz, delayed admission preserves prior video and PCM", [] { admitted_still(30); }},
                      {"60 Hz, delayed admission preserves prior video and PCM", [] { admitted_still(60); }},
                      {"new approval during asynchronous delivery", successive_approvals},
                      {"Moonlight approvals, late callbacks and one-second IDR", moonlight_admissions},
                      {"Moonlight shared reference recovery and revocation", moonlight_recovers_and_revokes},
                      {"loss of protection during an in-flight still refresh", protection_lost_in_flight},
                      {"protected screenshot retries, replacements and expiry", protected_snapshot},
                      {"capture scheduling boundaries", work_deadlines},
                      {"cast video counters", cast_pacing::video_counters},
                      {"first rejection per capture", enqueue_rejections},
                      {"source and display skew", trace_cases::clocks},
                      {"submission and approval counters", trace_cases::submission},
                      {"pending timestamp and stop race", trace_cases::popped},
                      {"deferral and replacement counters", trace_cases::deferral},
                      {"source restart and bounded protected snapshot retries", cast_pacing::screenshot_recovery},
                      {"only stale first PTS wakes fallback, older display remains valid", cast_pacing::startup_fallback},
                      {"preflight retry keeps acquisition and counts once", cast_pacing::preflight_retry},
                      {"first future frame, stale competitor and only Idle", [] { cast_pacing::cold_start(false); }},
                      {"sole stale frame and Idle recover via startup snapshot", [] { cast_pacing::cold_start(true); }},
                      {"source and display clocks, 300 distinct submissions per case", cast_pacing::clock_series},
                      {"non-adjacent future PTS duplicate cannot evict the final change", cast_pacing::repeated_lead},
                      {"extreme clock recovery and newest retained input", cast_pacing::clock_recovery},
                      {"approval during an outstanding IDR preserves the final change", cast_pacing::idr_approval_race},
                      {"60 Hz capture during each conversion at admission", cast_pacing::continuous_input},
                      {"100/200/400 ms protected still reused on shared IDR", cast_pacing::still_approval},
                      {"admission after pause rounds upward on the media timeline", cast_pacing::approval_quantization},
                      {"Moonlight 32 ms input at 30 Hz", [] { cast_pacing::slot_trace(30, 32ms); }},
                      {"Moonlight 32 ms input at 15 Hz", [] { cast_pacing::slot_trace(15, 32ms); }},
                      {"Moonlight 16 ms input at 60 Hz", [] { cast_pacing::slot_trace(60, 16ms); }},
                      {"Moonlight alternating source jitter", [] { cast_pacing::slot_trace(30, 33333333ns, true); }},
                      {"Moonlight alternating delivery jitter", [] { cast_pacing::slot_trace(30, 33333333ns, false, true); }},
                      {"Moonlight oldest VT deadline and capacity", cast_pacing::deadlines},
                      {"Moonlight rate and admission change after slot selection", cast_pacing::change_after_selection},
                      {"Moonlight final change survives bitrate switch", [] { cast_pacing::reconfigure(false); }},
                      {"Moonlight newer callback supersedes conversion retry", [] { cast_pacing::reconfigure(true); }},
                      {"Moonlight cancellation during bitrate switch", cast_pacing::cancel_during_change},
                      {"Moonlight reversed VT callbacks wait for the reference", cast_pacing::reversed_callbacks},
                      {"Moonlight same approval keeps the latest still", [] { cast_pacing::latest_approved_surface(false); }},
                      {"Moonlight dropped last change reaches C on the next shared IDR", [] { cast_pacing::latest_approved_surface(true); }},
                      {"Moonlight latest input awaits first proof after restart", [] { cast_pacing::newer_behind_first_proof(false); }},
                      {"Moonlight older display event cannot replace eligible input", [] { cast_pacing::newer_behind_first_proof(true); }},
                      {"Moonlight stale display cannot supersede B's last change",
                       [] { cast_pacing::newer_behind_first_proof(true, cast_pacing::Race::during_retry); }},
                      {"Moonlight newer B input wins while A remains active",
                       [] { cast_pacing::newer_behind_first_proof(false, cast_pacing::Race::during_retry); }},
                      {"Moonlight late display regression cannot evict B's queued change",
                       [] { cast_pacing::newer_behind_first_proof(true, cast_pacing::Race::after_retry); }},
                      {"Moonlight late B callback supersedes B's queued change",
                       [] { cast_pacing::newer_behind_first_proof(false, cast_pacing::Race::after_retry); }},
                      {"Moonlight regressed display callback cannot evict C's first image",
                       [] { cast_pacing::first_proof_replaced_twice(false); }},
                      {"Moonlight C proof without display attachment survives stale replacement",
                       [] { cast_pacing::first_proof_replaced_twice(false, false); }},
                      {"Moonlight second C image supersedes the first after B drops",
                       [] { cast_pacing::first_proof_replaced_twice(true); }},
                      {"Moonlight C's first direct callback survives display regression",
                       [] { cast_pacing::first_proof_replaced_twice(false, true, cast_pacing::FirstInput::direct); }},
                      {"Moonlight newer C callback wins while the worker awaits B",
                       [] { cast_pacing::first_proof_replaced_twice(true, true, cast_pacing::FirstInput::direct); }},
                      {"Moonlight C's first callback survives display regression before polling",
                       [] { cast_pacing::first_proof_replaced_twice(false, true, cast_pacing::FirstInput::consecutive); }},
                      {"Moonlight newer C callback wins before polling",
                       [] { cast_pacing::first_proof_replaced_twice(true, true, cast_pacing::FirstInput::consecutive); }},
                      {"Moonlight overlap with B accepted", [] { cast_pacing::overlapping_approvals(true); }},
                      {"Moonlight overlap with B rejected", [] { cast_pacing::overlapping_approvals(false); }},
                      {"hot changes and independent wall/source slots", hot_change},
                      {"ignored VT setting, then one serial rebuild", failed_setter_and_rebuild},
                      {"late and dropped callbacks, stop before delivery", callback_fences},
                      {"pause during conversion requires a newly captured image", conversion_boundary},
                      {"suspended still, local IDR probe, resumed protected change", suspended_still},
                      {"30 Hz and silent startup retry", low_rate_and_startup_retry},
                      {"first callback drops the sync frame", failed_first_output},
                      {"old timestamp on active capture", old_pts_after_delivery},
                      {"last change dropped with no new frames", last_change_dropped},
                      {"two dropped changes after IDR", dropped_late_changes},
                      {"stop during conversion", close_during_conversion},
                      {"delayed real frame after IDR", delayed_change},
                      {"mono to 48k stereo PCM", audio_test},
                      {"SDR 709, microphone loss then system loss", [] { exercise("709", true); }},
                      {"48 kHz, 100 ms callbacks", [] { trailing_packets(48000, 4800); }},
                      {"8 kHz, 128 ms callbacks", [] { trailing_packets(8000, 1024); }},
                      {"system after mic unplug", [] { single_loss(Source::microphone, 10, true); }},
                      {"mic after system timeout", [] { single_loss(Source::system, 10, false); }},
                      {"long system callbacks recover", [] { single_loss(Source::system, 100, false); }},
                      {"long mic callbacks recover", [] { single_loss(Source::microphone, 128, false); }},
                      {"128 ms mic remains, 10 ms system recovers", [] { single_loss(Source::system, 10, false, 128); }},
                      {"10 ms system remains, 128 ms mic recovers", [] { single_loss(Source::microphone, 128, false, 10); }},
                      {"Display P3", [] { exercise("p3"); }},
                      {"PQ ramp and saturated patches through Metal", cast_tone::offscreen},
                      {"HDR Main10", [] { exercise("pq"); }},
                      {"optional 444 encoder", [] { exercise("pq", false, true); }}});
    if (!mix_only) cases.insert(cases.end(), white_cases.begin(), white_cases.end());
    return test::run(cases);
  }
}

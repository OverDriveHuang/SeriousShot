// Fixed synthetic HEVC, memory and device audio doubles, and offscreen Metal.
// The test never opens a viewer, an input device, or an audio output.
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QThread>
#include <deque>
#include <semaphore>
#include <vector>

namespace {
qint64 host_us{};
CMTime test_host_time(CMClockRef) { return CMTimeMake(host_us, 1000000); }

struct AudioDevice {
  qint64 anchor_host_us{-1}, anchor_pts{};
  qint64 clock_ready_us{}, ready_us{}, projection_delay_us{};
  std::function<void()> on_enqueue, on_flush;
  int flushes{};
  bool failed{};
  std::vector<qint64> submitted, played;
  std::deque<qint64> queued;
  bool muted{};

  // Simulate the independent device clock, even when the GUI hasn't polled.
  void play_due() {
    const auto anchor = anchor_host_us + projection_delay_us;
    if (muted || anchor_host_us < 0 || host_us < anchor) return;
    while (!queued.empty() && queued.front() <= anchor_pts + host_us - anchor) {
      played.push_back(queued.front());
      queued.pop_front();
    }
  }
} device_audio;
}

@interface CastTestAudioRenderer : NSObject
@property BOOL muted;
@property (readonly) BOOL readyForMoreMediaData;
@property (readonly) AVQueuedSampleBufferRenderingStatus status;
@property (readonly) CMTimebaseRef timebase;
- (void)enqueueSampleBuffer:(CMSampleBufferRef)sample;
- (void)flush;
@end

@implementation CastTestAudioRenderer {
  CMTimebaseRef _base;
  BOOL _accepted;
}
- (instancetype)init {
  self = [super init];
  if (self) CMTimebaseCreateWithSourceClock(nullptr, CMClockGetHostTimeClock(), &_base);
  return self;
}
- (void)dealloc { if (_base) CFRelease(_base); }
- (BOOL)muted { return device_audio.muted; }
- (void)setMuted:(BOOL)muted { device_audio.muted = muted; }
- (BOOL)readyForMoreMediaData { return host_us >= device_audio.ready_us; }
- (AVQueuedSampleBufferRenderingStatus)status {
  if (device_audio.failed) return AVQueuedSampleBufferRenderingStatusFailed;
  return _accepted ? AVQueuedSampleBufferRenderingStatusRendering :
                     AVQueuedSampleBufferRenderingStatusUnknown;
}
- (CMTimebaseRef)timebase {
  if (!_base || device_audio.anchor_host_us < 0 || host_us < device_audio.clock_ready_us) return nullptr;
  const auto anchor = device_audio.anchor_host_us + device_audio.projection_delay_us;
  if (CMTimebaseSetRateAndAnchorTime(_base, 1, CMTimeMake(device_audio.anchor_pts, 1000000),
                                   CMTimeMake(anchor, 1000000))) return nullptr;
  return _base;
}
- (void)enqueueSampleBuffer:(CMSampleBufferRef)sample {
  const auto pts = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sample),
      1000000, kCMTimeRoundingMethod_Default).value;
  device_audio.submitted.push_back(pts);
  device_audio.queued.push_back(pts);
  _accepted = YES;
  if (auto hook = std::exchange(device_audio.on_enqueue, {})) hook();
}
- (void)flush {
  ++device_audio.flushes;
  device_audio.queued.clear();
  if (auto hook = std::exchange(device_audio.on_flush, {})) hook();
}
@end

@interface CastTestAudioClock : NSObject
@property BOOL delaysRateChangeUntilHasSufficientMediaData;
@property float rate;
- (void)addRenderer:(CastTestAudioRenderer*)renderer;
- (void)removeRenderer:(CastTestAudioRenderer*)renderer atTime:(CMTime)time
    completionHandler:(void (^)(BOOL))complete;
- (void)setRate:(float)rate time:(CMTime)time atHostTime:(CMTime)host;
@end

@implementation CastTestAudioClock
- (void)addRenderer:(CastTestAudioRenderer*)renderer { renderer.muted = NO; }
- (void)removeRenderer:(CastTestAudioRenderer*)renderer atTime:(CMTime)time
    completionHandler:(void (^)(BOOL))complete {
  device_audio.anchor_host_us = -1;
  complete(YES);
}
- (void)setRate:(float)rate time:(CMTime)time atHostTime:(CMTime)host {
  self.rate = rate;
  device_audio.anchor_pts = CMTimeConvertScale(time, 1000000, kCMTimeRoundingMethod_Default).value;
  device_audio.anchor_host_us = CMTimeConvertScale(host, 1000000, kCMTimeRoundingMethod_Default).value;
}
@end

#define AVSampleBufferAudioRenderer CastTestAudioRenderer
#define AVSampleBufferRenderSynchronizer CastTestAudioClock
#define CMClockGetTime test_host_time
#include "platform/macos/macos_cast_player.mm"
#undef CMClockGetTime
#undef AVSampleBufferRenderSynchronizer
#undef AVSampleBufferAudioRenderer
#include "test_support.hpp"
#include "macos_cast_trace.hpp"

// A visible backing surface for the real player, entirely outside the window
// server. Only the Cocoa view/window queries are doubled. Rendering still uses
// CAMetalLayer, the actual decoder, clock, presentation gate and Metal shader.
@interface ChartSurface : NSObject
@property(nonatomic, strong) CALayer* layer;
@property(nonatomic) BOOL wantsLayer;
@property(nonatomic) BOOL hidden;
@property(nonatomic) CGFloat backingScaleFactor;
@end
@implementation ChartSurface
- (id)window { return self; }
- (NSScreen*)screen { return nil; }
- (BOOL)isHiddenOrHasHiddenAncestor { return self.hidden; }
- (NSWindowOcclusionState)occlusionState { return NSWindowOcclusionStateVisible; }
- (NSRect)bounds { return self.layer.bounds; }
- (NSRect)convertRectToBacking:(NSRect)rect {
  return CGRectApplyAffineTransform(rect, CGAffineTransformMakeScale(self.backingScaleFactor,
                                                                    self.backingScaleFactor));
}
@end

namespace hdrshot::mac_cast {
namespace {
using State = FFmpegDecoder::State;

// x265 ultrafast/zerolatency, QP 12, keyint 2, no info SEI, 64x64.
// Constant luma/chroma. The switch changes SAO, the negatives change chromaloc
// or transfer. PPS/VPS, actual slice headers and all NAL bytes are included.
const auto sdr0 = QByteArray::fromHex(
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003"
    "001ea020810596e92932b9a808680d2080000003008000000f04000000014401c07181120000012801af047865ca17fd"
    "ada5f5fd9dfecbcbbf6257d8dc5bf0"
);
const auto sdr1 = QByteArray::fromHex(
    "000000010201d0097e207707e7085e2560bdaaf0"
);
const auto sdr2 = QByteArray::fromHex(
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003"
    "001ea020810596e92932b9a808680d2080000003008000000f04000000014401c07181120000012801af046865ca17fd"
    "976df5fd9dfecbcbbf6257d8dc5bf0"
);
const auto sdr_switch0 = QByteArray::fromHex(
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003"
    "001ea020810596e92930b9a808680d2080000003008000000f04000000014401c07181120000012801ac11e0e6942ffb"
    "5b4bebfb3bfd9797db659e5948fc"
);
const auto pq0 = QByteArray::fromHex(
    "0000000140010c01ffff02200000030090000003000003001eba02400000000142010102200000030090000003000003"
    "001ea0208104d96e92932b9a848804d208000003000800000300f040000000014401c07181120000012801af047865ca"
    "16d7bd7eea7ecbbbce6257d8dc5bf0"
);
const auto left0 = QByteArray::fromHex(
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003"
    "001ea020810596e92932b9a808680f08000003000800000300f040000000014401c07181120000012801af047865ca17"
    "fdada5f5fd9dfecbcbbf6257d8dc5bf0"
);
const auto transfer0 = QByteArray::fromHex(
    "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003"
    "001ea020810596e92932b9a808080d2080000003008000000f04000000014401c07181120000012801af047865ca17fd"
    "ada5f5fd9dfecbcbbf6257d8dc5bf0"
);

const CastMedia sdr{{64, 64}, 8, 420, "709", false, true, true, true};
const CastMedia pq{{64, 64}, 10, 420, "pq", false, true, true, true};
constexpr qint64 start = 1234567;
constexpr qint64 step = 16667;

template <class Condition>
bool await(Condition condition, int timeout_ms = 3000) {
  QDeadlineTimer deadline(timeout_ms);
  while (!condition() && !deadline.hasExpired()) {
    QCoreApplication::processEvents();
    QThread::msleep(1);
  }
  return condition();
}

void poll_ticks() {
  QDeadlineTimer deadline(3 * playback_poll_ms);
  (void)await([&] { return deadline.hasExpired(); });
}

Image one(FFmpegDecoder& decoder, qint64 pts, bool key, const QByteArray& annex) {
  auto result = decoder.decode(pts, key, annex);
  HDRSHOT_CHECK(result.state == State::ready);
  HDRSHOT_CHECK(result.frames.size() == 1 && result.frames.front().first == pts);
  return std::move(result.frames.front().second);
}

std::array<int, 3> codes(const Image& image, bool ten_bits) {
  auto pixel = image.get();
  HDRSHOT_CHECK(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
  const auto* luma = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, 0));
  const auto* chroma = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, 1));
  std::array<int, 3> result;
  bool high_aligned = true;
  if (ten_bits) {
    const auto sample = [&high_aligned](const std::uint8_t* code) {
      const auto packed = unsigned(code[0]) + 256u * code[1];
      high_aligned &= !(packed & 63);
      return static_cast<int>(packed >> 6);
    };
    result = {sample(luma), sample(chroma), sample(chroma + 2)};
  } else {
    result = {*luma, chroma[0], chroma[1]};
  }
  CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
  HDRSHOT_CHECK(high_aligned);
  return result;
}

void check_codes(const Image& image, const CastMedia& media, std::array<int, 3> expected) {
  HDRSHOT_CHECK(CVPixelBufferGetPixelFormatType(image.get()) == pixel_type(media));
  const auto actual = codes(image, media.bits == 10);
  for (std::size_t i = 0; i < expected.size(); ++i)
    HDRSHOT_CHECK_NEAR(actual[i], expected[i], 1);
}

void decode_and_reconfigure() {
  FFmpegDecoder decoder(sdr);
  HDRSHOT_CHECK(decoder.decode(start, false, sdr1).state == State::wait_idr);
  check_codes(one(decoder, start + step, true, sdr0), sdr, {64, 144, 152});
  check_codes(one(decoder, start + 2 * step, false, sdr1), sdr, {66, 144, 152});
  AccessUnit first, next;
  HDRSHOT_CHECK(first.read(sdr0, true) && next.read(sdr_switch0, true) && first.headers != next.headers);
  check_codes(one(decoder, start + 3 * step, true, sdr_switch0), sdr, {64, 144, 152});
  check_codes(one(decoder, start + 4 * step, true, sdr2), sdr, {68, 144, 152});
  HDRSHOT_CHECK(decoder.decode(start + 4 * step, true, sdr0).state == State::failed);
  FFmpegDecoder pq_decoder(pq);
  check_codes(one(pq_decoder, start, true, pq0), pq, {509, 550, 584});
}

void reject_format() {
  FFmpegDecoder transfer(sdr), left(sdr), wrong_bit_depth(sdr), wrong_key(sdr);
  HDRSHOT_CHECK(transfer.decode(start, true, transfer0).state == State::failed);
  HDRSHOT_CHECK(left.decode(start, true, left0).state == State::failed);
  HDRSHOT_CHECK(wrong_bit_depth.decode(start, true, pq0).state == State::failed);
  HDRSHOT_CHECK(wrong_key.decode(start, true, sdr1).state == State::failed);
  auto other_size = sdr;
  other_size.size = {68, 64};
  FFmpegDecoder size(other_size);
  HDRSHOT_CHECK(size.decode(start, true, sdr0).state == State::failed);
  auto legacy = sdr;
  legacy.dynamic = false;
  HDRSHOT_CHECK(!valid_media(legacy));
  legacy.moonlight = false;
  HDRSHOT_CHECK(valid_media(legacy));
}

void render_surfaces() {
  auto device = MTLCreateSystemDefaultDevice();
  Renderer renderer;
  HDRSHOT_CHECK(device && renderer.open(device));
  auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
      width:16 height:16 mipmapped:NO];
  desc.usage = MTLTextureUsageRenderTarget;
  desc.storageMode = MTLStorageModeShared;
  auto target = [device newTextureWithDescriptor:desc];
  HDRSHOT_CHECK(target != nil);
  const auto render = [&](const CastMedia& media, const QByteArray& encoded, bool edr, bool mapping) {
    FFmpegDecoder decoder(media);
    auto image = one(decoder, start, true, encoded);
    HDRSHOT_CHECK(renderer.can_sample(image, media));
    std::weak_ptr held = image;
    auto command = renderer.render(image, target, media, edr, mapping,
        QRectF(0, 0, target.width, target.height));
    HDRSHOT_CHECK(command != nil);
    image.reset();
    HDRSHOT_CHECK(!held.expired());
    [command commit];
    [command waitUntilCompleted];
    HDRSHOT_CHECK(command.status == MTLCommandBufferStatusCompleted);
    __fp16 pixel[4]{};
    [target getBytes:pixel bytesPerRow:8 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
    HDRSHOT_CHECK_NEAR(pixel[3], 1., .001);
    return std::array<double, 3>{pixel[0], pixel[1], pixel[2]};
  };
  // Reference samples are fixed for the authored pixel values, with codec
  // rounding and Float16 rounding allowed. EDR and the SDR map share source PQ.
  const auto linear = render(sdr, sdr0, false, true);
  const auto expanded = render(pq, pq0, true, true);
  const auto mapped = render(pq, pq0, false, true);
  const std::array<double, 3> linear_reference{.10615, .02437, .09607};
  const std::array<double, 3> edr_reference{1.92697, .19733, 1.08678};
  // E21 RWTMO for Y10/Cb10/Cr10 = 509/550/584. Red stays below clipping.
  const std::array<double, 3> mapped_reference{.8299784, .0849938, .4680955};
  for (std::size_t i = 0; i < linear.size(); ++i) {
    HDRSHOT_CHECK_NEAR(linear[i], linear_reference[i], .004);
    HDRSHOT_CHECK_NEAR(expanded[i], edr_reference[i], .035);
    HDRSHOT_CHECK_NEAR(mapped[i], mapped_reference[i], .015);
  }
  const auto clipped = render(pq, pq0, false, false);
  HDRSHOT_CHECK_NEAR(clipped[0], 1., .001);
  HDRSHOT_CHECK_NEAR(clipped[1], edr_reference[1], .015);
  HDRSHOT_CHECK_NEAR(clipped[2], 1., .001);
  HDRSHOT_CHECK_NEAR(mapped[0], mapped_reference[0], .001);
}

void layout_pixels() {
  auto device = MTLCreateSystemDefaultDevice();
  Renderer renderer;
  HDRSHOT_CHECK(device && renderer.open(device));
  CVPixelBufferRef buffer{};
  NSDictionary* properties = @{(id)kCVPixelBufferMetalCompatibilityKey:@YES,
                               (id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, 64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                      (__bridge CFDictionaryRef)properties, &buffer));
  Image grid(buffer, CFRelease);
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(buffer, 0));
  for (int plane = 0; plane < 2; ++plane) {
    auto* data = static_cast<unsigned char*>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    for (int y = 0; y < (64 >> plane); ++y)
      for (int x = 0; x < 64; ++x)
        data[y * stride + x] = plane ? 128 : (x >= 32 && y < 32) ? 235 : 16;
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
      width:96 height:80 mipmapped:NO];
  desc.usage = MTLTextureUsageRenderTarget;
  desc.storageMode = MTLStorageModeShared;
  auto target = [device newTextureWithDescriptor:desc];
  constexpr double background = .010960094;
  const auto render = [&](QRectF picture) {
    auto command = renderer.render(grid, target, sdr, false, true, picture);
    HDRSHOT_CHECK(command);
    [command commit];
    [command waitUntilCompleted];
    HDRSHOT_CHECK(command.status == MTLCommandBufferStatusCompleted);
  };
  const auto pixel = [&](int x, int y, double linear) {
    __fp16 rgba[4]{};
    [target getBytes:rgba bytesPerRow:8 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
    for (int i = 0; i < 3; ++i) HDRSHOT_CHECK_NEAR(rgba[i], linear, .001);
    HDRSHOT_CHECK_NEAR(rgba[3], 1., .001);
  };
  render({16, 8, 64, 64});  // Physical 1:1. Distinguish black video from its opaque border.
  pixel(15, 8, background); pixel(16, 8, 0.); pixel(47, 8, 0.); pixel(48, 8, 1.);
  pixel(79, 39, 1.); pixel(79, 40, 0.); pixel(80, 39, background); pixel(79, 72, background);
  render({32, 24, 32, 32});
  pixel(48, 23, background); pixel(48, 24, 1.); pixel(63, 39, 1.); pixel(63, 40, 0.);
  render({-16, -8, 128, 128});  // Negative origin must crop, never rescale the remaining rectangle.
  pixel(45, 4, 0.); pixel(51, 53, 1.); pixel(51, 59, 0.); pixel(95, 0, 1.);
  render({0, 20, 96, 1});
  pixel(0, 19, background); pixel(0, 20, 0.); pixel(0, 21, background);
}

void layout_player(bool lose_reference) {
  auto* view = [ChartSurface new];
  view.layer = [CALayer layer];
  view.backingScaleFactor = 2.;
  view.layer.bounds = CGRectMake(0, 0, 48, 40);
  // Hold one GPU completion just before its readiness flag is published.
  // No production hook, view pointer or GPU wait on the GUI thread is needed.
  struct Hold : test::TraceTotals {
    std::atomic<bool> arm{}, entered{}, timed_out{};
    std::binary_semaphore resume{0};
    void add(CastMetric metric, std::uint64_t count) noexcept override {
      if (metric == CastMetric::render_complete && arm.exchange(false)) {
        entered.store(true);
        if (!resume.try_acquire_for(std::chrono::seconds(2))) timed_out.store(true);
        entered.store(false);
      }
      test::TraceTotals::add(metric, count);
    }
  };
  auto trace = std::make_shared<Hold>();
  int announced = 0, failures = 0;
  Player player(sdr, {.first_frame_generation = [&](quint64) { ++announced; },
                      .failed_generation = [&](quint64) { ++failures; }, .trace = trace});
  HDRSHOT_CHECK(player.native_viewport().isEmpty());
  HDRSHOT_CHECK(player.open((NSView*)view));
  HDRSHOT_CHECK(player.native_viewport() == QSize(96, 80));
  auto set = [&](QSize viewport, double scale, QPointF pan, quint64 version) {
    auto layout = CastViewLayout::resolve(sdr.size, viewport, 2., false, scale, pan, 9, version);
    player.set_view_layout(layout);
    return layout;
  };
  const auto initial = set({96, 80}, 1., {}, 1);
  host_us = 5000000;
  HDRSHOT_CHECK(player.set_playback_state({1, 0, 0, false, false}));
  HDRSHOT_CHECK(!player.applied_view_layout().valid());
  player.video(start, true, sdr0);
  host_us += moonlight_audio_preroll_ms * 1000;
  const auto applied = [&](const CastViewLayout& layout) {
    return await([&] { return player.applied_view_layout() == layout &&
                              (*trace)[CastMetric::render_complete] == std::uint64_t(player.counts().submitted); });
  };
  HDRSHOT_CHECK(applied(initial));
  HDRSHOT_CHECK(announced == 1 && !failures && player.counts().submitted == 1);
  auto* clip = view.layer.sublayers.firstObject;
  auto* layer = (CAMetalLayer*)clip.sublayers.firstObject;
  HDRSHOT_CHECK(CGSizeEqualToSize(layer.drawableSize, CGSizeMake(96, 80)));
  if (lose_reference) {
    player.video(start + step, false, sdr1);
    HDRSHOT_CHECK(await([&] { return player.playback_stats().resyncs == 1; }));
    player.video(start + 1000000, true, sdr2);
    HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == start + 1000000; }));
    const auto zoom = set({96, 80}, 2., {-1, 2}, 2);
    view.hidden = YES;
    poll_ticks();
    view.hidden = NO;
    host_us += 999999;
    poll_ticks();
    HDRSHOT_CHECK(!player.applied_view_layout().valid() && player.counts().submitted == 1);
    HDRSHOT_CHECK(player.playback_stats().selected_pts_us == start);
    ++host_us;
    HDRSHOT_CHECK(applied(zoom));
    HDRSHOT_CHECK(player.playback_stats().selected_pts_us == start + 1000000);
    HDRSHOT_CHECK(player.counts().submitted == 2 && !failures && announced == 1);
    return;
  }
  set({96, 80}, 1.5, {0, 1}, 2);
  const auto zoom = set({96, 80}, 2., {-1, 2}, 3);
  player.set_view_layout(initial);  // Obsolete, even if delivered last.
  HDRSHOT_CHECK(applied(zoom));
  HDRSHOT_CHECK(layer == clip.sublayers.firstObject && CGRectEqualToRect(layer.frame, view.bounds));
  HDRSHOT_CHECK(player.counts().submitted == 2 && player.counts().selected == 1);
  HDRSHOT_CHECK((*trace)[CastMetric::redraw] == 1 && (*trace)[CastMetric::render_submit] == 1);
  view.hidden = YES;
  const auto pan = set({96, 80}, 2., {4, 5}, 4);
  poll_ticks();
  HDRSHOT_CHECK(player.applied_view_layout() == zoom);
  view.hidden = NO;
  HDRSHOT_CHECK(applied(pan));
  trace->arm.store(true);
  view.layer.bounds = CGRectMake(0, 0, 4500, 40);
  HDRSHOT_CHECK(player.native_viewport() == QSize(9000, 80));
  const auto huge = set({9000, 80}, 1., {4, 5}, 5);
  HDRSHOT_CHECK(await([&] { return trace->entered.load(); }));
  poll_ticks();
  const bool held = clip.sublayers.firstObject == layer && player.applied_view_layout() == pan;
  trace->resume.release();
  HDRSHOT_CHECK(held && applied(huge) && !trace->timed_out.load());
  auto* source = (CAMetalLayer*)clip.sublayers.firstObject;
  HDRSHOT_CHECK(source != layer && CGSizeEqualToSize(source.drawableSize, CGSizeMake(64, 64)));
  const auto previous = player.counts().submitted;
  const auto reposition = set({9000, 80}, 2., {1, 2}, 6);
  HDRSHOT_CHECK(applied(reposition));
  HDRSHOT_CHECK(source == clip.sublayers.firstObject && player.counts().submitted == previous);
  HDRSHOT_CHECK_NEAR(source.frame.origin.x, reposition.target.x() / 2., .01);
  const auto expected_y = clip.contentsAreFlipped ? reposition.target.y() : 80. - reposition.target.bottom();
  HDRSHOT_CHECK_NEAR(source.frame.origin.y, expected_y / 2., .01);
  trace->arm.store(true);
  view.layer.bounds = CGRectMake(0, 0, 48, 40);
  const auto superseded = set({96, 80}, 1., {}, 7);
  HDRSHOT_CHECK(await([&] { return trace->entered.load(); }));
  const auto newest = set({96, 80}, 1.5, {}, 8);
  poll_ticks();
  const bool retained = clip.sublayers.firstObject == source && player.applied_view_layout() == reposition;
  trace->resume.release();
  bool stale = false;
  HDRSHOT_CHECK(retained && await([&] {
    const auto value = player.applied_view_layout();
    stale |= value == superseded;
    return value == newest;
  }));
  HDRSHOT_CHECK(!stale && !trace->timed_out.load());
  HDRSHOT_CHECK(announced == 1 && !failures && player.counts().selected == 1);
  HDRSHOT_CHECK(player.set_playback_state({2, 0, 0, false, true}));
  player.set_view_layout(zoom);
  HDRSHOT_CHECK(!player.applied_view_layout().valid() && !clip.sublayers.count);
}

void clock_and_pcm() {
  const QByteArray pcm(3840, 'x');  // 20 ms of stereo s16; output is memory only.
  for (int reserve : {moonlight_audio_preroll_ms, audio_preroll_ms}) {
    Playback clock;
    std::vector<qint64> stamps;
    clock.configure(true, [&](qint64 stamp, const QByteArray& bytes) {
      HDRSHOT_CHECK(bytes == pcm);
      stamps.push_back(stamp);
    }, reserve);
    host_us = 2000000;
    clock.start(start);
    clock.audio(start, pcm);
    CMTime time{};
    HDRSHOT_CHECK(clock.advance(time, false) && time.value == start - reserve * 1000);
    HDRSHOT_CHECK(clock.advance(time) && stamps.empty());
    host_us += reserve * 1000;
    HDRSHOT_CHECK(clock.advance(time) && time.value == start && stamps == std::vector{start});

    clock.mute(true);
    clock.audio(start + 20000, pcm);
    host_us += 20000;
    HDRSHOT_CHECK(clock.advance(time) && time.value == start + 20000 && stamps.size() == 1);
    clock.mute(false);
    clock.audio(start + 40000, pcm);
    HDRSHOT_CHECK(clock.advance(time) && stamps.size() == 1);
    host_us += 20000;
    HDRSHOT_CHECK(clock.advance(time) && time.value == start + 40000 &&
                  stamps == (std::vector{start, start + 40000}));

    clock.audio(start + 60000, pcm);
    HDRSHOT_CHECK(clock.advance(time));
    HDRSHOT_CHECK(clock.retain_mix(start + 80000));
    clock.audio(start + 80000, pcm);
    host_us += 20000;
    HDRSHOT_CHECK(clock.advance(time) && stamps.back() == start + 60000);
    host_us += 20000;
    HDRSHOT_CHECK(clock.advance(time) && time.value == start + 80000 && stamps.back() == start + 80000);

    clock.audio(start + 100000, pcm);
    HDRSHOT_CHECK(clock.advance(time));
    clock.clear_mix();
    host_us += 50000;
    HDRSHOT_CHECK(clock.advance(time) && time.value == start + 130000 && stamps.back() == start + 80000);
    clock.audio(start + 100000, pcm);
    HDRSHOT_CHECK(clock.advance(time) && stamps.back() == start + 80000);
  }
}

void first_frame_and_memory_pcm() {
  std::vector<qint64> events;
  constexpr qint64 host_start = 3000000;
  auto player = make_cast_memory_player(sdr, {
      .first_frame_generation = [&](quint64) { events.push_back(-1); }},
      [&](qint64 pts, const QByteArray&) { events.push_back(pts); });
  HDRSHOT_CHECK(player != nullptr);
  host_us = host_start;
  HDRSHOT_CHECK(player->set_playback_state({1, 1, 0, true, false}));
  player->video(start, true, sdr0);
  player->audio(start, QByteArray(3840, 'a'));
  HDRSHOT_CHECK(await([&] { return player->playback_stats().decoded_pts_us == start; }));
  host_us = host_start + 79000;
  poll_ticks();
  HDRSHOT_CHECK(events.empty() && player->playback_stats().selected_pts_us == -1);
  host_us = host_start + 80000;
  HDRSHOT_CHECK(await([&] { return events.size() == 2; }));
  HDRSHOT_CHECK(events == (std::vector<qint64>{-1, start}) &&
                player->playback_stats().selected_pts_us == start);
}

enum class MixSwitch { continuous, two_revisions, over_cut, skipped_revision, disabled,
                       expired, superseded_started, generation, retired, late_projection, drift };

void device_mix_before_first_frame(MixSwitch change) {
  constexpr qint64 host_start = 6000000, old_pts = start + 20000;
  const auto cut = start + (change == MixSwitch::over_cut ? 25000 : 30000);
  const auto new_pts = change == MixSwitch::expired || change == MixSwitch::superseded_started ?
      start + 40000 : cut;
  const QByteArray pcm(1920, 'a');  // 10 ms at 48 kHz, stereo s16.
  std::vector<quint64> first, failures;
  bool device_empty_at_first = false;
  device_audio = {};
  Player player(sdr, {
      .first_frame_generation = [&](quint64 generation) {
        first.push_back(generation);
        device_empty_at_first = device_audio.submitted.empty();
      },
      .failed_generation = [&](quint64 generation) { failures.push_back(generation); }});
  player.open_memory({}, {});  // Fake device branch, with no window or drawable.
  host_us = host_start;
  HDRSHOT_CHECK(player.set_playback_state({1, 1, 0, true, false}));
  player.video(start, true, sdr0);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == start; }));
  host_us = host_start + 33000;
  player.audio(old_pts, pcm);
  poll_ticks();
  HDRSHOT_CHECK(first.empty() && device_audio.submitted.empty());
  host_us = host_start + 40000;
  const quint64 generation = change == MixSwitch::generation ? 2 : 1;
  const quint64 revision = change == MixSwitch::skipped_revision ? 3 : 2;
  HDRSHOT_CHECK(player.set_playback_state({generation, revision, cut, change != MixSwitch::disabled, false}));
  if (generation == 2) {
    player.video(new_pts, true, sdr2);
    HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == new_pts; }));
  }
  player.audio(new_pts, pcm);
  if (change == MixSwitch::two_revisions) {
    host_us = host_start + 50000;
    HDRSHOT_CHECK(player.set_playback_state({1, 3, new_pts + 10000, true, false}));
    player.audio(new_pts + 10000, pcm);
    // Model the synchronizer's asynchronous timebase publication.
    device_audio.clock_ready_us = host_start + 85000;
  }
  if (change == MixSwitch::late_projection) device_audio.projection_delay_us = 1000;
  const auto released = std::make_shared<std::atomic<bool>>(false);
  if (change == MixSwitch::retired) player.retire([released] { released->store(true); });
  host_us = host_start + (generation == 2 ? 119000 : 79000);
  device_audio.play_due();
  poll_ticks();
  HDRSHOT_CHECK(first.empty() && device_audio.submitted.empty() && device_audio.played.empty());
  if (change == MixSwitch::retired) {
    host_us = host_start + 200000;
    HDRSHOT_CHECK(await([&] { return released->load(); }));
    device_audio.play_due();
    poll_ticks();
    HDRSHOT_CHECK(first.empty() && failures.empty() && device_audio.submitted.empty());
    return;
  }

  host_us = host_start + (generation == 2 || change == MixSwitch::expired ? 120000 :
                          change == MixSwitch::superseded_started ? 105000 : 80000);
  HDRSHOT_CHECK(await([&] { return first == std::vector{generation}; }));
  HDRSHOT_CHECK(device_empty_at_first && failures.empty() &&
                player.playback_stats().selected_pts_us == (generation == 2 ? new_pts : start));
  if (change == MixSwitch::two_revisions) {
    HDRSHOT_CHECK(device_audio.submitted.empty());
    host_us = host_start + 85000;
    HDRSHOT_CHECK(await([&] { return device_audio.submitted.size() == 3; }));
  }

  std::vector<qint64> expected;
  if (change == MixSwitch::continuous || change == MixSwitch::two_revisions || change == MixSwitch::drift)
    expected.push_back(old_pts);
  if (change != MixSwitch::disabled) expected.push_back(new_pts);
  if (change == MixSwitch::two_revisions) expected.push_back(new_pts + 10000);
  HDRSHOT_CHECK(device_audio.submitted == expected && device_audio.played.empty());
  if (change == MixSwitch::drift) {
    device_audio.projection_delay_us = 1000;
    host_us = host_start + 90000;
    poll_ticks();
    host_us = host_start + 145000;
    device_audio.play_due();
    HDRSHOT_CHECK(device_audio.queued.empty() && device_audio.played.empty() && failures.empty());
    return;
  }
  if (change == MixSwitch::continuous || change == MixSwitch::two_revisions) {
    host_us = host_start + 99999;
    device_audio.play_due();
    HDRSHOT_CHECK(device_audio.played.empty());
    ++host_us;
    device_audio.play_due();
    HDRSHOT_CHECK(device_audio.played == std::vector{old_pts});
    host_us = host_start + 110000;
    device_audio.play_due();
    HDRSHOT_CHECK(device_audio.played == (std::vector{old_pts, new_pts}));
  }
  host_us = host_start + 145000;
  device_audio.play_due();
  HDRSHOT_CHECK(device_audio.played == expected);
}

enum class DeviceMix { at_first_frame, clock_pending, not_ready, late_clock, after_flush,
                       submitted_valid, submitted_invalid, failed };

void switch_device_mix(DeviceMix scenario) {
  constexpr qint64 host_start = 7000000;
  constexpr qint64 a = start + 20000, b = start + 30000, c = start + 40000;
  const QByteArray pcm(1920, 'a');
  std::vector<quint64> first, failures;
  bool changed_at_first = false;
  device_audio = {};
  Player player(sdr, {
      .first_frame_generation = [&](quint64 generation) {
        first.push_back(generation);
        if (scenario == DeviceMix::at_first_frame) {
          changed_at_first = player.set_playback_state({1, 3, c, true, false});
          player.audio(c, pcm);
        }
      },
      .failed_generation = [&](quint64 generation) { failures.push_back(generation); }});
  player.open_memory({}, {});
  host_us = host_start;
  HDRSHOT_CHECK(player.set_playback_state({1, 1, 0, true, false}));
  player.video(start, true, sdr0);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == start; }));
  host_us += 33000;
  player.audio(a, pcm);
  host_us += 7000;
  HDRSHOT_CHECK(player.set_playback_state({1, 2, b, true, false}));
  player.audio(b, pcm);
  const bool submitted = scenario == DeviceMix::submitted_valid || scenario == DeviceMix::submitted_invalid;
  if (!submitted) device_audio.clock_ready_us = host_start + 85000;
  if (scenario == DeviceMix::not_ready) {
    device_audio.clock_ready_us = 0;
    device_audio.ready_us = host_start + 85000;
  }
  if (scenario == DeviceMix::late_clock) device_audio.clock_ready_us = host_start + 105000;
  host_us = host_start + 80000;
  HDRSHOT_CHECK(await([&] { return first == std::vector<quint64>{1}; }));
  HDRSHOT_CHECK(failures.empty() && device_audio.played.empty());
  HDRSHOT_CHECK(device_audio.submitted == (submitted ? std::vector{a, b} : std::vector<qint64>{}));

  host_us = host_start + 82000;
  if (scenario == DeviceMix::after_flush) {
    player.mute(true);
    player.mute(false);
    device_audio.ready_us = host_start + 85000;
    player.audio(c, pcm);
    poll_ticks();
    HDRSHOT_CHECK(device_audio.submitted.empty() && device_audio.flushes == 1);
    HDRSHOT_CHECK(player.set_playback_state({1, 3, c + 10000, true, false}));
    player.audio(c + 10000, pcm);
  } else if (scenario == DeviceMix::at_first_frame) {
    HDRSHOT_CHECK(changed_at_first);
  } else {
    if (scenario == DeviceMix::submitted_invalid) device_audio.clock_ready_us = host_start + 85000;
    if (scenario == DeviceMix::failed) device_audio.failed = true;
    HDRSHOT_CHECK(player.set_playback_state({1, 3, c, true, false}));
    if (scenario == DeviceMix::failed) {
      HDRSHOT_CHECK(device_audio.flushes == 1);
      device_audio.failed = false;
    }
    player.audio(c, pcm);
  }

  host_us = host_start + (scenario == DeviceMix::late_clock ? 105000 : 85000);
  std::vector<qint64> expected{a, b, c};
  if (scenario == DeviceMix::late_clock) expected = {b, c};
  if (scenario == DeviceMix::after_flush) expected = {c, c + 10000};
  if (scenario == DeviceMix::failed) expected = {c};
  HDRSHOT_CHECK(await([&] { return device_audio.submitted.size() >= expected.size(); }));
  HDRSHOT_CHECK(device_audio.submitted == expected);
  if (scenario == DeviceMix::submitted_invalid || scenario == DeviceMix::after_flush ||
      scenario == DeviceMix::failed)
    HDRSHOT_CHECK(device_audio.flushes == 1);
  else HDRSHOT_CHECK(device_audio.flushes == 0);

  host_us = host_start + 150000;
  device_audio.play_due();
  if (scenario == DeviceMix::submitted_invalid) expected = {c};
  HDRSHOT_CHECK(device_audio.played == expected && failures.empty());
}

enum class DeviceHandoff { continuous, invalid_projection, revoke, retire, flush_reentry };

void reenter_device_handoff(DeviceHandoff scenario) {
  constexpr qint64 host_start = 8000000;
  constexpr qint64 a = start + 20000, b = start + 30000, c = start + 40000;
  const QByteArray pcm(1920, 'a');
  device_audio = {};
  std::vector<quint64> first, failures;
  const auto released = std::make_shared<std::atomic<bool>>(false);
  bool reentered = false, changed = false, inner_changed = false;
  Player player(sdr, {.first_frame_generation = [&](quint64 gen) { first.push_back(gen); },
                      .failed_generation = [&](quint64 gen) { failures.push_back(gen); }});
  player.open_memory({}, {});
  host_us = host_start;
  HDRSHOT_CHECK(player.set_playback_state({1, 1, 0, true, false}));
  player.video(start, true, sdr0);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == start; }));
  player.audio(a, pcm);
  HDRSHOT_CHECK(player.set_playback_state({1, 2, b, true, false}));
  player.audio(b, pcm);

  device_audio.on_enqueue = [&] {
    reentered = first == std::vector<quint64>{1} && device_audio.submitted == std::vector{a};
    if (scenario == DeviceHandoff::retire) {
      player.retire([released] { released->store(true); });
      return;
    }
    if (scenario == DeviceHandoff::invalid_projection)
      device_audio.clock_ready_us = host_start + 85000;
    if (scenario == DeviceHandoff::flush_reentry) {
      device_audio.on_flush = [&] {
        inner_changed = player.set_playback_state({1, 4, c + 10000, true, false});
        player.audio(c + 10000, pcm);
      };
    }
    const bool enabled = scenario != DeviceHandoff::revoke && scenario != DeviceHandoff::flush_reentry;
    changed = player.set_playback_state({1, 3, c, enabled, false});
    player.audio(c, pcm);
  };
  host_us = host_start + 80000;
  HDRSHOT_CHECK(await([&] { return reentered; }));
  if (scenario != DeviceHandoff::retire && scenario != DeviceHandoff::flush_reentry)
    HDRSHOT_CHECK(changed);
  if (scenario == DeviceHandoff::flush_reentry) HDRSHOT_CHECK(inner_changed);
  if (scenario == DeviceHandoff::retire) HDRSHOT_CHECK(await([&] { return released->load(); }));
  host_us = host_start + 85000;
  poll_ticks();

  std::vector<qint64> expected{a};
  if (scenario == DeviceHandoff::continuous) expected = {a, b, c};
  if (scenario == DeviceHandoff::invalid_projection) expected = {a, c};
  if (scenario == DeviceHandoff::flush_reentry) expected = {a, c + 10000};
  HDRSHOT_CHECK(device_audio.submitted == expected && failures.empty());
  HDRSHOT_CHECK(device_audio.flushes == (scenario == DeviceHandoff::continuous ? 0 : 1));
  if (scenario != DeviceHandoff::continuous) expected.erase(expected.begin());
  host_us = host_start + 150000;
  device_audio.play_due();
  HDRSHOT_CHECK(device_audio.played == expected);
}

void generation_and_close() {
  using M = CastMetric;
  const auto trace = std::make_shared<test::TraceTotals>();
  std::binary_semaphore resume{0};
  std::atomic<qint64> decoding{-1};
  std::atomic<int> retired{};
  std::vector<quint64> first, failures;
  std::vector<qint64> audio;
  auto player = make_cast_memory_player(sdr, {
      .first_frame_generation = [&](quint64 generation) { first.push_back(generation); },
      .failed_generation = [&](quint64 generation) { failures.push_back(generation); }, .trace = trace},
      [&](qint64 pts, const QByteArray&) { audio.push_back(pts); },
      [&](qint64 pts) {
        decoding.store(pts);
        if (pts == start || pts == start + 200000) (void)resume.try_acquire_for(std::chrono::seconds(3));
      });
  HDRSHOT_CHECK(player != nullptr);
  host_us = 4000000;
  HDRSHOT_CHECK(player->set_playback_state({1, 1, 0, true, false}));
  player->video(start, true, left0);  // Race an invalid old generation.
  player->audio(start, QByteArray(3840, 'a'));
  HDRSHOT_CHECK(await([&] { return decoding.load() == start; }));
  HDRSHOT_CHECK(player->set_playback_state({2, 2, start + 100000, false, false}));
  player->video(start + 100000, true, sdr0);
  resume.release();
  HDRSHOT_CHECK(await([&] { return player->playback_stats().decoded_pts_us == start + 100000; }));
  host_us += 79000;
  QCoreApplication::processEvents();
  HDRSHOT_CHECK(first.empty());
  host_us += 1000;
  HDRSHOT_CHECK(await([&] { return first == std::vector<quint64>{2}; }));
  HDRSHOT_CHECK(player->playback_stats().selected_pts_us == start + 100000);
  HDRSHOT_CHECK(audio.empty() && failures.empty());
  HDRSHOT_CHECK(memory_playback_stats(player.get()).stale_outputs == 1);

  HDRSHOT_CHECK(player->set_playback_state({3, 3, start + 200000, true, false}));
  player->video(start + 200000, true, sdr0);
  player->audio(start + 200000, QByteArray(3840, 'a'));
  HDRSHOT_CHECK(await([&] { return decoding.load() == start + 200000; }));
  player->retire([&] { ++retired; });
  player->retire([&] { ++retired; });
  const bool held = retired.load() == 0;
  const bool closed = !player->set_playback_state({4, 3, start + 300000, true, false});
  host_us += 200000;
  resume.release();
  const bool released = await([&] { return retired.load() == 2; });
  HDRSHOT_CHECK(held && closed && released);
  HDRSHOT_CHECK(first == std::vector<quint64>{2} && audio.empty() && failures.empty());
  HDRSHOT_CHECK(player->playback_stats().decoded_pts_us == -1);
  // The first generation lost its ticket before decode. The last was
  // retired at the same hook. Only the middle generation reached FFmpeg.
  const auto& count = *trace;
  HDRSHOT_CHECK(count[M::rx_queue] == 3 && count[M::gate_drop] == 1 && count[M::decode] == 1);
  HDRSHOT_CHECK(count[M::decoded] == 1 && count[M::selected] == 1 && !count[M::render_submit]);
  HDRSHOT_CHECK(count[M::decoded_pts_us] == start + 100000 && count[M::selected_pts_us] == start + 100000);
  HDRSHOT_CHECK(count[M::hardware] + count[M::software] == 1);
  if (qgetenv("HDRSHOT_TEST_FAULT") == "startup") HDRSHOT_CHECK(count[M::software] == 1);
}
void recover_mid_gop() {
  FFmpegDecoder decoder(sdr);
  one(decoder, start, true, sdr0);
  auto failed = decoder.decode(start + step, false, sdr1);
  HDRSHOT_CHECK(failed.state == State::wait_idr && failed.frames.empty());
  HDRSHOT_CHECK(decoder.decode(start + 2 * step, false, sdr1).state == State::wait_idr);
  check_codes(one(decoder, start + 3 * step, true, sdr2), sdr, {68, 144, 152});
  HDRSHOT_CHECK(decoder.decode(start + 4 * step, true, transfer0).state == State::failed);
}

void recover_before_first_frame_and_audio() {
  using M = CastMetric;
  const auto trace = std::make_shared<test::TraceTotals>();
  constexpr qint64 host_start = 5000000, recovery_pts = start + 1000000;
  const QByteArray pcm(3840, 'a');
  std::vector<quint64> first, failures;
  bool renderer_empty_at_first = false;
  device_audio = {};
  Player player(sdr, {
      .first_frame_generation = [&](quint64 generation) {
        first.push_back(generation);
        renderer_empty_at_first = device_audio.submitted.empty();
      },
      .failed_generation = [&](quint64 generation) { failures.push_back(generation); }, .trace = trace});
  // No NSView or GPU drawable. An empty memory callback exercises Playback's
  // device submission branch using the two test doubles above.
  player.open_memory({}, {});
  host_us = host_start;
  HDRSHOT_CHECK(player.set_playback_state({1, 1, 0, true, false}));
  player.video(start, true, sdr0);
  player.audio(start, pcm);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == start; }));
  host_us = host_start + 10000;
  poll_ticks();
  HDRSHOT_CHECK(first.empty() && player.playback_stats().selected_pts_us == -1);

  // The injected hard-decoder failure clears the ready IDR before it is due.
  host_us = host_start + 30000;
  player.video(start + step, false, sdr1);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().resyncs == 1; }));
  host_us = host_start + 80000;
  device_audio.play_due();
  poll_ticks();
  HDRSHOT_CHECK(device_audio.played.empty() && device_audio.submitted.empty());
  host_us = host_start + 1000000;
  device_audio.play_due();
  poll_ticks();
  HDRSHOT_CHECK(first.empty() && failures.empty() && device_audio.played.empty() &&
                player.playback_stats().selected_pts_us == -1);

  player.video(recovery_pts, true, sdr2);
  player.audio(recovery_pts, pcm);
  player.audio(recovery_pts + 20000, pcm);
  HDRSHOT_CHECK(await([&] { return player.playback_stats().decoded_pts_us == recovery_pts; }));
  host_us = host_start + 1079000;
  poll_ticks();
  HDRSHOT_CHECK(first.empty() && device_audio.submitted.empty());
  host_us = host_start + 1080000;
  HDRSHOT_CHECK(await([&] { return first == std::vector<quint64>{1}; }));
  HDRSHOT_CHECK(renderer_empty_at_first && failures.empty() &&
                player.playback_stats().selected_pts_us == recovery_pts);
  const auto& count = *trace;
  HDRSHOT_CHECK(count[M::decode] == 3 && count[M::decode_error] == 1 && count[M::decoded] == 2);
  HDRSHOT_CHECK(count[M::hardware] == 1 && count[M::software] == 1 && count[M::gate_drop] == 1);
  HDRSHOT_CHECK(count[M::selected] == 1 && count[M::selected_pts_us] == recovery_pts && !count[M::render_submit]);
  HDRSHOT_CHECK(device_audio.submitted == (std::vector{recovery_pts, recovery_pts + 20000}) &&
                device_audio.played.empty() && player.counts().played_frames == 0);
  device_audio.play_due();
  HDRSHOT_CHECK(device_audio.played == std::vector{recovery_pts});
  host_us = host_start + 1099999;
  device_audio.play_due();
  HDRSHOT_CHECK(device_audio.played == std::vector{recovery_pts});
  host_us = host_start + 1100000;
  device_audio.play_due();
  HDRSHOT_CHECK(device_audio.played == device_audio.submitted);
}

void bound_sync_wait() {
  std::vector<quint64> first, failures;
  auto player = make_cast_memory_player(sdr, {
      .first_frame_generation = [&](quint64 generation) { first.push_back(generation); },
      .failed_generation = [&](quint64 generation) { failures.push_back(generation); }},
      [](qint64, const QByteArray&) {});
  HDRSHOT_CHECK(player != nullptr);
  host_us = 5000000;
  HDRSHOT_CHECK(player->set_playback_state({1, 0, 0, false, false}));
  player->video(start, true, sdr0);
  HDRSHOT_CHECK(await([&] { return player->playback_stats().decoded_pts_us == start; }));
  host_us += moonlight_audio_preroll_ms * 1000;
  HDRSHOT_CHECK(await([&] { return first == std::vector<quint64>{1}; }));
  player->video(start + step, false, sdr1);
  HDRSHOT_CHECK(await([&] { return player->playback_stats().resyncs == 1; }));
  player->video(start + 2 * step, false, sdr1);
  HDRSHOT_CHECK(failures.empty() && player->playback_stats().decoded_pts_us == start);
  HDRSHOT_CHECK(await([&] { return failures == std::vector<quint64>{1}; }, 4000));
  HDRSHOT_CHECK(player->playback_stats().decoded_pts_us == start);
}

void delayed_pts() {
  FFmpegDecoder decoder(sdr);
  HDRSHOT_CHECK(decoder.decode(start, true, sdr0).state == State::again);
  auto result = decoder.decode(start + step, false, sdr1);
  HDRSHOT_CHECK(result.state == State::ready && result.frames.size() == 2);
  HDRSHOT_CHECK(result.frames[0].first == start && result.frames[1].first == start + step);
}

void reject_invented_pts() {
  FFmpegDecoder decoder(sdr);
  const auto result = decoder.decode(start, true, sdr0);
  HDRSHOT_CHECK(result.state == State::failed && result.frames.empty());
}

}  // namespace
}  // namespace hdrshot::mac_cast

int main(int argc, char** argv) {
  @autoreleasepool {
    QCoreApplication app(argc, argv);
    using namespace hdrshot::mac_cast;
    if (argc == 2) {
      const QByteArray mode(argv[1]);
      if (mode == "--viewer-layout") return hdrshot::test::run({
          {"offset, crop, 1:1, thin thumbnail and background", layout_pixels},
          {"single IDR, coalescing, occlusion and oversized viewport", [] { layout_player(false); }},
          {"SDR, PQ EDR and PQ SDR while resizing", render_surfaces}});
      if (mode == "--viewer-recovery") {
        if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) return 77;
        return hdrshot::test::run({{"hold layout until the recovered image is due", [] { layout_player(true); }}});
      }
      if (mode == "--mid-gop") {
        if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) return 77;
        return hdrshot::test::run({{"recover at a fresh IDR", recover_mid_gop},
                                  {"hold device audio until the recovered first frame", recover_before_first_frame_and_audio},
                                  {"enforce a sync deadline when no IDR arrives", bound_sync_wait}});
      }
      if (mode == "--delayed") return hdrshot::test::run({{"EAGAIN drains actual output PTS", delayed_pts}});
      if (mode == "--bad-pts") return hdrshot::test::run({{"reject an unregistered output PTS", reject_invented_pts}});
      return 2;
    }
    return hdrshot::test::run({
        {"decode exact timestamps and raw values across IDRs and parameter sets", decode_and_reconfigure},
        {"reject conflicting color, dimensions, depth and IDR", reject_format},
        {"render SDR, PQ EDR and PQ SDR using the existing Metal pass", render_surfaces},
        {"retain audio and video clock at 80 ms and 250 ms", clock_and_pcm},
        {"announce the first frame before its due PCM at 80 ms", first_frame_and_memory_pcm},
        {"keep both device PCM segments across a continuous revision", [] { device_mix_before_first_frame(MixSwitch::continuous); }},
        {"keep three segments while the audio timebase starts", [] { device_mix_before_first_frame(MixSwitch::two_revisions); }},
        {"drop device PCM that crosses the mix cut", [] { device_mix_before_first_frame(MixSwitch::over_cut); }},
        {"drop old device PCM across an audio revision gap", [] { device_mix_before_first_frame(MixSwitch::skipped_revision); }},
        {"drop buffered and later PCM if the source disables audio", [] { device_mix_before_first_frame(MixSwitch::disabled); }},
        {"drop device PCM that ends before first picture", [] { device_mix_before_first_frame(MixSwitch::expired); }},
        {"drop superseded device PCM whose original start has passed", [] { device_mix_before_first_frame(MixSwitch::superseded_started); }},
        {"do not deliver old PCM on the next generation", [] { device_mix_before_first_frame(MixSwitch::generation); }},
        {"do not deliver PCM after retirement before first picture", [] { device_mix_before_first_frame(MixSwitch::retired); }},
        {"reject a renderer projection beyond the retained mix deadline", [] { device_mix_before_first_frame(MixSwitch::late_projection); }},
        {"flush submitted PCM when the renderer moves past its deadline", [] { device_mix_before_first_frame(MixSwitch::drift); }},
        {"retain local PCM when the first frame callback changes the mix", [] { switch_device_mix(DeviceMix::at_first_frame); }},
        {"retain local PCM after the first frame while the timebase is pending", [] { switch_device_mix(DeviceMix::clock_pending); }},
        {"retain local PCM after the first frame while the device is not ready", [] { switch_device_mix(DeviceMix::not_ready); }},
        {"drop only PCM that missed its original start while awaiting the timebase", [] { switch_device_mix(DeviceMix::late_clock); }},
        {"retain a new local mix after an earlier renderer was flushed", [] { switch_device_mix(DeviceMix::after_flush); }},
        {"keep submitted PCM on a continuous revision with a valid device clock", [] { switch_device_mix(DeviceMix::submitted_valid); }},
        {"flush submitted PCM when a continuous revision loses the device clock", [] { switch_device_mix(DeviceMix::submitted_invalid); }},
        {"do not carry local PCM across a device failure", [] { switch_device_mix(DeviceMix::failed); }},
        {"preserve the continuous revision during the first device handoff", [] { reenter_device_handoff(DeviceHandoff::continuous); }},
        {"treat the first in-flight enqueue as submitted with an invalid clock", [] { reenter_device_handoff(DeviceHandoff::invalid_projection); }},
        {"do not submit later PCM when the first device handoff revokes audio", [] { reenter_device_handoff(DeviceHandoff::revoke); }},
        {"do not submit later PCM when the first device handoff retires the player", [] { reenter_device_handoff(DeviceHandoff::retire); }},
        {"keep the newer mix published synchronously during device flush", [] { reenter_device_handoff(DeviceHandoff::flush_reentry); }},
        {"discard stale output across generation and repeated retirement", generation_and_close},
    });
  }
}

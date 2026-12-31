// Test-only stand-ins for the two AV classes used by Playback. In --memory
// mode even an unexpected renderer allocation cannot reach an audio device.
// Ordinary pressure runs still use the original zero-gain renderer.
#pragma once

namespace {
thread_local std::optional<qint64> test_host_us;
CMTime test_host_time(CMClockRef clock) {
  if (!test_host_us) return CMClockGetTime(clock);
  return *test_host_us < 0 ? kCMTimeInvalid : CMTimeMake(*test_host_us, 1000000);
}

struct FixedHost {
  static constexpr qint64 origin = 1000000;
  FixedHost() { test_host_us = origin; }
  ~FixedHost() { test_host_us.reset(); }
  void at(qint64 elapsed_us) { test_host_us = origin + elapsed_us; }
};
}  // namespace

@interface CastTestOutput : NSObject
@property(nonatomic) BOOL muted;
@property(nonatomic) BOOL readyForMoreMediaData;
@property(nonatomic) AVQueuedSampleBufferRenderingStatus status;
@property(nonatomic) CMTimebaseRef timebase;
@property(nonatomic) int accepted, flushed;
@property(nonatomic) qint64 lastPTS;
@property(nonatomic, copy) void (^beforeReady)(void);
- (void)castTestEnqueue:(CMSampleBufferRef)sample;
- (void)flush;
@end

@interface CastTestSync : NSObject
@property(nonatomic) BOOL delaysRateChangeUntilHasSufficientMediaData;
@property(nonatomic) float rate;
@property(nonatomic, readonly) CMTimebaseRef timebase;
@property(nonatomic, copy) void (^removed)(BOOL);
@property(nonatomic) BOOL deferRemoval;
- (void)setRate:(float)rate time:(CMTime)time atHostTime:(CMTime)host;
- (void)addRenderer:(CastTestOutput*)renderer;
- (void)removeRenderer:(CastTestOutput*)renderer atTime:(CMTime)time
     completionHandler:(void (^)(BOOL))completed;
@end

namespace {
CastTestOutput* test_output;
CastTestSync* test_sync;
}  // namespace

@implementation CastTestOutput
@synthesize readyForMoreMediaData = _ready;
+ (instancetype)new {
  if (!memory_output) return (id)[AVSampleBufferAudioRenderer new];
  test_output = [super new];
  test_output.readyForMoreMediaData = YES;
  return test_output;
}
- (BOOL)readyForMoreMediaData {
  if (self.beforeReady) self.beforeReady();
  return _ready;
}
- (void)castTestEnqueue:(CMSampleBufferRef)sample {
  ++_accepted;
  _lastPTS = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sample), 1000000,
                                kCMTimeRoundingMethod_Default).value;
  _status = AVQueuedSampleBufferRenderingStatusRendering;
}
- (void)flush { ++_flushed; }
@end

@implementation CastTestSync {
  CMTimebaseRef base_;
}
+ (instancetype)new {
  if (!memory_output) return (id)[AVSampleBufferRenderSynchronizer new];
  test_sync = [super new];
  return test_sync;
}
- (void)dealloc { if (base_) CFRelease(base_); }
- (CMTimebaseRef)timebase { return base_; }
- (void)setRate:(float)rate time:(CMTime)time atHostTime:(CMTime)host {
  _rate = rate;
  if (!base_) CMTimebaseCreateWithSourceClock(kCFAllocatorDefault, CMClockGetHostTimeClock(), &base_);
  if (base_) CMTimebaseSetRateAndAnchorTime(base_, rate, time, host);
  test_output.timebase = base_;
}
- (void)addRenderer:(CastTestOutput*)renderer { (void)renderer; }
- (void)removeRenderer:(CastTestOutput*)renderer atTime:(CMTime)time
     completionHandler:(void (^)(BOOL))completed {
  (void)renderer;
  (void)time;
  if (self.deferRemoval) self.removed = completed;
  else completed(YES);
}
@end

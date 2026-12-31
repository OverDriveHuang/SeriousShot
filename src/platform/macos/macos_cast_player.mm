#include "platform/macos/macos_cast_decoder.hpp"

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
#include "platform/macos/macos_cast_ffmpeg.hpp"
#endif

#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <QScopedValueRollback>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace hdrshot::mac_cast {
namespace {

// Keep every accepted timestamp representable after Core Media converts
// it to a nanosecond timebase, including small scheduling offsets.
constexpr auto max_stamp = std::numeric_limits<qint64>::max() / 1000 - 1000000;
constexpr int playback_poll_ms = 8;
constexpr int audio_preroll_ms = 250;
constexpr int moonlight_audio_preroll_ms = 80;
constexpr auto shader = R"metal(
#include <metal_stdlib>
using namespace metal;
)metal"
#include "platform/cast_rwtmo.inc"
R"metal(
struct Vertex { float4 pos [[position]]; };
vertex Vertex triangle(uint i [[vertex_id]]) {
  float2 p = float2((i << 1) & 2, i & 2);
  return {float4(p * float2(2,-2) + float2(-1,1), 0, 1)};
}
fragment float4 display(Vertex in [[stage_in]], texture2d<float> y [[texture(0)]],
                        texture2d<float> uv [[texture(1)]], constant float4& mode [[buffer(0)]],
                        constant float2& origin [[buffer(1)]]) {
  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
  // Raster coordinates are already pixel centres. Keep the uncropped source
  // rectangle even if it extends outside the fixed viewport.
  float2 p = (in.pos.xy - origin) * mode.xy;
  if (any(p < 0.f) || any(p >= 1.f)) return float4(float3(.010960094f), 1.f); // sRGB #1b1b1b
  float3 code = float3(y.sample(s,p).r, uv.sample(s,p).rg);
  // Video-range 8-bit or high-aligned 10-bit. Chroma is centered.
  bool pq = mode.z < 0.5f;
  code *= pq ? 65535.f / 256.f : 255.f;
  float luma = (code.r - 16.f) / 219.f;
  float2 c = (code.gb - 128.f) / 224.f;
  if (!pq) {
    float3 encoded = saturate(luma + float3(1.5748f*c.y, -.18732427f*c.x-.46812427f*c.y, 1.8556f*c.x));
    float3 rgb = select(encoded/12.92f, pow((encoded+.055f)/1.055f, 2.4f), encoded > .04045f);
    if (mode.z == 2.f) return float4(rgb,1);
    return float4(dot(rgb,float3(.82246197f,.17753803f,0.f)),
                  dot(rgb,float3(.03319420f,.96680580f,0.f)),
                  dot(rgb,float3(.01708263f,.07239744f,.91051993f)),1);
  }
  float3 encoded = saturate(luma + float3(1.4746f*c.y, -.16455313f*c.x-.57135313f*c.y, 1.8814f*c.x));
  float3 q = pow(encoded, 32.f/2523.f);
  float3 nits = 10000.f * pow(max(q-3424.f/4096.f, 0.f) /
                    (2413.f/128.f-2392.f/128.f*q), 16384.f/2610.f);
  float3 rgb = mode.w == 1.f ? cast_rwtmo_sdr(nits) : nits;
  float3 p3 = float3(dot(rgb,float3(1.34357825f,-.28217967f,-.06139858f)),
                     dot(rgb,float3(-.06529745f,1.07578792f,-.01049046f)),
                     dot(rgb,float3(.00282179f,-.01959849f,1.01677671f)));
  if (mode.w == 1.f) return float4(saturate(p3),1);
  return float4(mode.w == 2.f ? saturate(p3/203.f) : p3/203.f,1);
}
)metal";

class Renderer {
 public:
  ~Renderer() { if (cache_) CFRelease(cache_); }
  bool open(id<MTLDevice> device) {
    queue_ = [device newCommandQueue];
    if (!queue_ || CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &cache_)) return false;
    auto* options = [MTLCompileOptions new];
    options.mathMode = MTLMathModeSafe;
    auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader] options:options error:nil];
    if (!library) return false;
    auto* descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"triangle"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"display"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    pipeline_ = [device newRenderPipelineStateWithDescriptor:descriptor error:nil];
    return pipeline_ != nil;
  }

  bool can_sample(const Image& frame, const CastMedia& media) {
    const auto textures = views(frame, media);
    return textures[0] && textures[1];
  }

  id<MTLCommandBuffer> render(const Image& frame, id<MTLTexture> target, const CastMedia& media,
                              bool edr, bool mapping, QRectF picture) {
    if (!target || picture.isEmpty()) return nil;
    const auto textures = views(frame, media);
    if (!textures[0] || !textures[1]) return nil;
    auto command = [queue_ commandBuffer];
    if (!command) return nil;
    auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return nil;
    [encoder setRenderPipelineState:pipeline_];
    for (std::size_t i = 0; i < textures.size(); ++i)
      [encoder setFragmentTexture:CVMetalTextureGetTexture(textures[i].get()) atIndex:i];
    const std::array<float, 2> origin{float(picture.x()), float(picture.y())};
    const std::array<float, 4> mode{1.f / float(picture.width()), 1.f / float(picture.height()),
        media.color == "pq" ? 0.f : media.color == "709" ? 1.f : 2.f,
        edr ? 0.f : mapping ? 1.f : 2.f};
    [encoder setFragmentBytes:mode.data() length:sizeof(mode) atIndex:0];
    [encoder setFragmentBytes:origin.data() length:sizeof(origin) atIndex:1];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    // Hold the IOSurface and both views through GPU completion. RAII also
    // releases them when a closed player discards an uncommitted command.
    const Image retained = frame;
    [command addCompletedHandler:^(id<MTLCommandBuffer>) {
      (void)retained;
      (void)textures;
    }];
    return command;
  }

 private:
  using TextureView = std::shared_ptr<std::remove_pointer_t<CVMetalTextureRef>>;

  std::array<TextureView, 2> views(const Image& frame, const CastMedia& media) {
    auto* pixel = frame.get();
    if (!pixel || CVPixelBufferGetPlaneCount(pixel) != 2) return {};
    std::array<TextureView, 2> result{};
    for (std::size_t plane = 0; plane < result.size(); ++plane) {
      const auto format = media.bits == 10 ? (plane ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm)
                                           : (plane ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm);
      CVMetalTextureRef texture{};
      const auto status = CVMetalTextureCacheCreateTextureFromImage(nullptr, cache_, pixel, nullptr,
          format, CVPixelBufferGetWidthOfPlane(pixel, plane), CVPixelBufferGetHeightOfPlane(pixel, plane),
          plane, &texture);
      if (texture) result[plane] = TextureView(texture, CFRelease);
      if (status || !texture || !CVMetalTextureGetTexture(texture)) return {};
    }
    return result;
  }

  id<MTLCommandQueue> queue_{};
  id<MTLRenderPipelineState> pipeline_{};
  CVMetalTextureCacheRef cache_{};
};

// Decode in order. Back pressure stays inside this player, never reaching
// the host. When overloaded discard the undecoded GOP up to the next IDR.
class VideoQueue {
 public:
  explicit VideoQueue(const CastMedia& media, std::shared_ptr<CastTrace> trace = {})
      : media_(media), trace_(std::move(trace)) {
    const auto pixels = qint64(media.size.width()) * media.size.height();
    const auto bytes = std::max<qint64>(1, pixels * (media.chroma == 444 ? 6 : 3) / (media.bits == 10 ? 1 : 2));
    capacity_ = static_cast<std::size_t>(std::clamp<qint64>(192 * 1024 * 1024 / bytes, 1, 14));
    worker_ = std::thread([this] { decode(); });
  }
  ~VideoQueue() {
    if (worker_.joinable()) {
      stop();
      worker_.join();
    }
  }

  void stop() {
    std::lock_guard lock(mutex_);
    stop_ = true;
    clear_queued();
    wake_.notify_one();
  }

  // Installed only by the memory factory before publishing the player.
  // The first push synchronizes this one-time write with the worker.
  void observe_decode(std::function<void(qint64)> before_decode) {
    before_decode_ = std::move(before_decode);
  }

  void retire(std::function<void()> released) {
    stop();
    QThreadPool::globalInstance()->start(
        [worker = std::move(worker_), done = std::move(released)]() mutable {
          worker.join();
          done();
        });
  }

  void reset(quint64 generation) {
    std::lock_guard lock(mutex_);
    clear_queued();
    ++image_epoch_;
    cursor_ = -1;
    wait_for_idr_ = reset_decoder_ = true;
    recovery_until_ = {};
    failed_ = false;
    stats_ = CastPlaybackStats{generation};
    wake_.notify_one();
  }

  CastPlaybackStats snapshot() const {
    std::lock_guard lock(mutex_);
    auto result = stats_;
    result.pending = int(pending_.size());
    return result;
  }

  bool failed() const {
    std::lock_guard lock(mutex_);
    return failed_locked();
  }

  MemoryPlaybackStats counts() const {
    std::lock_guard lock(mutex_);
    return counts_;
  }

  void push(qint64 stamp, bool key, QByteArray data) {
    std::lock_guard lock(mutex_);
    if (failed_locked() || stop_) {
      if (!stop_ && trace_) trace_->add(CastMetric::rx_reject);
      return;
    }
    if (stamp < 0 || stamp > max_stamp || stamp <= last_ || data.isEmpty() ||
        data.size() > 16 * 1024 * 1024 - (media_.dynamic ? 25 : 9)) {
      if (trace_) trace_->add(CastMetric::rx_reject);
      failed_ = true;
      return;
    }
    stats_.received_pts_us = last_ = stamp;
    // A slow decoder can still have a complete, newer group waiting.
    // Resume from the newest IDR that fits instead of dropping that group
    // and freezing until the next refresh. Keep the audio clock unchanged.
    constexpr qsizetype max_bytes = 32 * 1024 * 1024;
    constexpr std::size_t max_frames = 32;
    // A network burst can enqueue old PTS just before a future IDR. Let a
    // responsive decoder catch up instead of waiting for that IDR to be due.
    // Packets in normal preroll can already be 250 ms old on delivery.
    // Require a missed playout deadline as well as real time in the queue.
    const auto received = std::chrono::steady_clock::now();
    const bool behind = key && !pending_.empty() && pending_.front().stamp + 50000 <= cursor_ &&
        received - pending_.front().received >= std::chrono::milliseconds(50);
    if (behind || pending_.size() >= max_frames || bytes_ + data.size() > max_bytes) {
      if (stats_.resyncs < std::numeric_limits<int>::max()) ++stats_.resyncs;
      ++counts_.resyncs;
      std::size_t keep = 0;
      if (!key) {
        qsizetype bytes = data.size();
        for (auto i = pending_.rbegin(); i != pending_.rend(); ++i) {
          bytes += i->data.size();
          const auto count = std::size_t(i - pending_.rbegin()) + 1;
          if (count >= max_frames || bytes > max_bytes) break;
          if (i->key) {
            keep = count;
            break;
          }
        }
      }
      if (trace_ && pending_.size() > keep) trace_->add(CastMetric::rx_evict, pending_.size() - keep);
      while (pending_.size() > keep) {
        bytes_ -= pending_.front().data.size();
        pending_.pop_front();
      }
      wait_for_idr_ = !keep;
    }
    if (wait_for_idr_ && !key) {
      if (trace_) trace_->batch({{CastMetric::rx_reject}, {CastMetric::await_key}});
      return;
    }
    wait_for_idr_ = false;
    bytes_ += data.size();
    pending_.push_back({stamp, key, std::move(data), received});
    if (trace_) trace_->batch({{CastMetric::rx_queue}, {CastMetric::pending_max, pending_.size(), CastOp::peak}});
    counts_.peak_pending = std::max(counts_.peak_pending, qint64(pending_.size()));
    wake_.notify_one();
  }

  // A reset or lost decoder reference invalidates even a selected image.
  // Sampling and GPU submission are outside this final admission lock.
  bool admits(quint64 epoch) const {
    std::lock_guard lock(mutex_);
    return !stop_ && !failed_locked() && epoch == image_epoch_;
  }

  bool poll(qint64 cursor, Image& frame, quint64* epoch = nullptr) {
    std::lock_guard lock(mutex_);
    if (failed_locked() || stop_) return false;
    cursor_ = cursor;
    const auto before = ready_.size();
    while (!ready_.empty() && ready_.front().first <= cursor) {
      stats_.selected_pts_us = ready_.front().first;
      frame = std::move(ready_.front().second);
      if (epoch) *epoch = image_epoch_;
      ready_.pop_front();
      wake_.notify_one();
    }
    if (stats_.selected_pts_us > counts_.selected_pts_us) {
      const auto now = std::chrono::steady_clock::now();
      // Only the newest due image survives this poll. A later tick with no
      // new frame may still redraw the retained image, but is not a selection.
      if (trace_) trace_->batch({{CastMetric::selected},
          {CastMetric::selected_pts_us, static_cast<std::uint64_t>(stats_.selected_pts_us), CastOp::last},
          {CastMetric::late_drop, before - ready_.size() - 1}});
      if (!counts_.selected++) counts_.first_selected_us = stats_.selected_pts_us;
      else {
        const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(now - last_poll_);
        counts_.max_gap_us = std::max(counts_.max_gap_us, qint64(gap.count()));
      }
      counts_.selected_pts_us = stats_.selected_pts_us;
      last_poll_ = now;
    }
    return true;
  }

 private:
  using SteadyClock = std::chrono::steady_clock;

  void clear_queued() {
    if (trace_ && (!pending_.empty() || !ready_.empty()))
      trace_->batch({{CastMetric::rx_evict, pending_.size()}, {CastMetric::gate_drop, ready_.size()}});
    pending_.clear();
    ready_.clear();
    bytes_ = 0;
  }

  bool failed_locked() const {
    return failed_ || (recovery_until_ != SteadyClock::time_point{} &&
        SteadyClock::now() >= recovery_until_);
  }

  void store(qint64 stamp, Image image, std::optional<bool> hardware = {}) {
    stats_.decoded_pts_us = counts_.decoded_pts_us = stamp;
    if (!counts_.decoded++) counts_.first_decoded_us = stamp;
    // Delayed output may arrive in a batch. Keep the existing surface limit.
    if (ready_.size() == capacity_) {
      if (trace_) trace_->add(CastMetric::late_drop);
      ready_.pop_front();
    }
    ready_.emplace_back(stamp, std::move(image));
    if (trace_) {
      const CastPoint output{CastMetric::decoded_pts_us, static_cast<std::uint64_t>(stamp), CastOp::last};
      if (hardware)
        trace_->batch({{CastMetric::decoded}, output, {*hardware ? CastMetric::hardware : CastMetric::software}});
      else trace_->batch({{CastMetric::decoded}, output});  // Legacy VT has no verified backend flag.
    }
  }

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
  void recover() {
    ++image_epoch_;
    if (recovery_until_ == SteadyClock::time_point{}) {
      // The negotiated sender normally emits one independent frame per second.
      recovery_until_ = SteadyClock::now() + std::chrono::seconds(3);
      if (stats_.resyncs < std::numeric_limits<int>::max()) ++stats_.resyncs;
      ++counts_.resyncs;
    }
    const auto held = ready_.size(), queued = pending_.size();
    ready_.clear();
    while (!pending_.empty() && !pending_.front().key) {
      bytes_ -= pending_.front().data.size();
      pending_.pop_front();
    }
    wait_for_idr_ = pending_.empty();
    if (trace_) trace_->batch({{CastMetric::decode_error}, {CastMetric::gate_drop, held},
                                {CastMetric::rx_evict, queued - pending_.size()}});
  }
#endif

  void decode() {
    std::optional<Decoder> decoder;
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    std::optional<FFmpegDecoder> ffmpeg;
#endif
    for (;;) {
      @autoreleasepool {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this] { return stop_ || reset_decoder_ ||
            (!failed_ && !pending_.empty() && ready_.size() < capacity_); });
        if (stop_) return;
        if (std::exchange(reset_decoder_, false)) {
          lock.unlock();
          decoder.reset();
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
          ffmpeg.reset();
#endif
          continue;
        }
        const auto generation = stats_.generation;
        auto item = std::move(pending_.front());
        pending_.pop_front();
        bytes_ -= item.data.size();
        lock.unlock();
        if (before_decode_) before_decode_(item.stamp);
        lock.lock();
        if (stop_) return;
        if (generation != stats_.generation) {
          ++counts_.stale_outputs;
          if (trace_) trace_->add(CastMetric::gate_drop);
          continue;
        }
        if (failed_locked()) {
          if (trace_) trace_->add(CastMetric::gate_drop);
          failed_ = true;
          continue;
        }
        if (trace_) trace_->add(CastMetric::decode);
        lock.unlock();

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
        if (media_.moonlight) {
          if (!ffmpeg) ffmpeg.emplace(media_);
          auto result = ffmpeg->decode(item.stamp, item.key, item.data);
          lock.lock();
          if (stop_) return;
          if (generation != stats_.generation) {
            ++counts_.stale_outputs;
            if (trace_) trace_->add(CastMetric::gate_drop);
            continue;
          }
          if (failed_locked() || result.state == FFmpegDecoder::State::failed) {
            if (trace_) trace_->add(CastMetric::decode_error);
            failed_ = true;
          } else if (result.state == FFmpegDecoder::State::wait_idr) {
            recover();
          } else if (result.state == FFmpegDecoder::State::ready) {
            recovery_until_ = {};
            for (auto& [pts, frame] : result.frames) store(pts, std::move(frame), result.hardware);
          }
          continue;
        }
#endif
        if (!decoder) decoder.emplace(media_);
        auto frame = decoder->decode(item.stamp, item.key, item.data);
        lock.lock();
        if (stop_) return;
        if (generation != stats_.generation) {
          ++counts_.stale_outputs;
          if (trace_) trace_->add(CastMetric::gate_drop);
          continue;
        }
        if (!frame) {
          if (trace_) trace_->add(CastMetric::decode_error);
          failed_ = true;
          continue;
        }
        store(item.stamp, std::move(frame));
      }
    }
  }
  struct Item {
    qint64 stamp;
    bool key;
    QByteArray data;
    std::chrono::steady_clock::time_point received;
  };
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  const CastMedia media_;
  const std::shared_ptr<CastTrace> trace_;
  std::function<void(qint64)> before_decode_;
  CastPlaybackStats stats_;
  MemoryPlaybackStats counts_;
  SteadyClock::time_point last_poll_{}, recovery_until_{};
  std::thread worker_;
  std::deque<Item> pending_;
  std::deque<std::pair<qint64, Image>> ready_;
  std::size_t capacity_{};
  qsizetype bytes_{};
  qint64 last_{-1}, cursor_{-1};
  quint64 image_epoch_{1};
  bool wait_for_idr_{true}, stop_{}, failed_{}, reset_decoder_{};
};

CMSampleBufferRef pcm_sample(CMAudioFormatDescriptionRef format, qint64 pts, const QByteArray& data) {
  if (pts < 0 || data.isEmpty() || data.size() > 48000 || data.size() % 4) return nullptr;
  const auto size = static_cast<std::size_t>(data.size());
  CMBlockBufferRef block{};
  if (CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, size, nullptr, nullptr, 0, size, 0, &block))
    return nullptr;
  CMSampleBufferRef sample{};
  if (!CMBlockBufferReplaceDataBytes(data.constData(), block, 0, size))
    CMAudioSampleBufferCreateReadyWithPacketDescriptions(nullptr, block, format,
        static_cast<CMItemCount>(size / 4), CMTimeMake(pts, 1000000), nullptr, &sample);
  CFRelease(block);
  return sample;
}

// Keep the video anchor on the host clock. A late audio renderer joins this
// timeline, and removing a renderer never stops or re-anchors video.
class Playback {
  struct Packet {
    qint64 stamp, end;
    QByteArray data;
    CMTime deadline{};  // Set once, when the packet's mix is superseded.
    bool scheduled_early{};
    bool retained_locally{};
  };
  struct Boundary {
    qint64 end;
    CMTime deadline;
    qint64 startup_pts{-1};
  };

 public:
  using Output = std::function<void(qint64, const QByteArray&)>;
  Playback() = default;
  Playback(const Playback&) = delete;
  Playback& operator=(const Playback&) = delete;
  ~Playback() {
    clear_mix();
    if (format_) CFRelease(format_);
  }

  void configure(bool capable, Output memory = {}, int preroll_ms = audio_preroll_ms) {
    capable_ = capable;
    memory_ = std::move(memory);
    preroll_ms_ = preroll_ms;
  }

  // Also accepts a preconfigured, muted renderer for existing native tests.
  bool open(AVSampleBufferAudioRenderer* renderer) {
    capable_ = renderer != nil;
    if (!capable_) return true;
    if (!prepare_format()) return false;
    const auto epoch = mix_epoch_;
    const auto clock = [AVSampleBufferRenderSynchronizer new];
    if (!clock) return false;
    clock.delaysRateChangeUntilHasSufficientMediaData = NO;
    if (epoch != mix_epoch_) return true;
    clock_ = clock;
    audio_ = renderer;
    [clock addRenderer:renderer];
    if (clock_ == clock && CMTIME_IS_NUMERIC(start_pts_)) sync();
    return true;
  }

  void start(qint64 pts) {
    // Reserve preroll for dynamic audio even when the host starts silently.
    if (CMTIME_IS_NUMERIC(start_pts_)) clear_mix();
    const auto host = CMClockGetTime(CMClockGetHostTimeClock());
    start_pts_ = CMTimeMake(pts, 1000000);
    scheduled_start_ = CMTimeAdd(host, CMTimeMake(capable_ ? preroll_ms_ : 60, 1000));
    if (clock_) sync();
  }

  void audio(qint64 pts, QByteArray data) {
    if (!capable_ || pts < 0 || pts > max_stamp || data.isEmpty() ||
        data.size() > 48000 || data.size() % 4 || pts <= last_audio_) return;
    const qint64 frames = data.size() / 4;
    const qint64 duration = (frames * 1000000 + 47999) / 48000;
    if (pts > max_stamp - duration) return;
    last_audio_ = pts;
    counts_.audio_frames += frames;
    if (muted_) {
      ++counts_.muted_input;
      return;
    }
    // An earlier, longer buffer may end later than the newest one. Include
    // buffers that have already left both local queues for the renderer.
    max_end_ = std::max(max_end_, pts + duration);
    audio_queue_.push_back({pts, pts + duration, std::move(data)});
    while (audio_queue_.size() > 64 || pts - audio_queue_.front().stamp > 500000)
      discard(audio_queue_);
  }

  void mute(bool muted) {
    if (std::exchange(muted_, muted) != muted && muted) clear_mix();
  }

  // Only packets accepted before this GUI-thread transition are eligible.
  // The video host anchor never waits for decoder startup or a new mix.
  bool retain_mix(qint64 cut, bool allow_local = false) {
    if (muted_ || cut > max_stamp || max_end_ < 0 || max_end_ > cut || !CMTIME_IS_NUMERIC(start_pts_) ||
        !CMTIME_IS_NUMERIC(scheduled_start_)) return false;
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    const auto end = host_time(max_end_);
    const auto limit = CMTimeAdd(now, CMTimeMake(300, 1000));
    const auto point = host_time(cut);
    if (!CMTIME_IS_NUMERIC(now) || !CMTIME_IS_NUMERIC(end) || !CMTIME_IS_NUMERIC(limit) ||
        !CMTIME_IS_NUMERIC(point) || CMTimeCompare(end, now) <= 0 ||
        CMTimeCompare(end, limit) > 0 || CMTimeCompare(end, point) > 0) return false;
    const Boundary boundary{max_end_, CMTimeMinimum(end, CMTimeMinimum(point, limit))};
    const auto epoch = mix_epoch_;
    // Creation and first picture may precede the first enqueue. Only an
    // uncommitted renderer can keep PCM based on the original host anchor.
    const bool retained_locally = !memory_ && allow_local && !submitted_;
    if (retained_locally) {
      const auto renderer = audio_;
      if (renderer && renderer.status == AVQueuedSampleBufferRenderingStatusFailed) return false;
      if (epoch != mix_epoch_) return false;
    } else if (!memory_) {
      if (!renderer_on_time(boundary, now) || epoch != mix_epoch_ ||
          !check_renderer(now) || epoch != mix_epoch_) return false;
      if (committed_.empty() || committed_.back().end != max_end_) {
        if (committed_.size() == 64) return false;
        committed_.push_back(boundary);
      }
    }
    // Later transitions never grant an extension to an earlier segment.
    for (auto* queue : {&audio_queue_, &staged_})
      for (auto& packet : *queue)
        if (!CMTIME_IS_VALID(packet.deadline)) {
          packet.deadline = boundary.deadline;
          packet.retained_locally = retained_locally;
        }
    if (allow_local && !memory_) ++mix_epoch_;
    return true;
  }

  void clear_mix() {
    ++mix_epoch_;
    const auto renderer = audio_;
    const auto clock = clock_;
    audio_ = nil;
    clock_ = nil;
    while (!audio_queue_.empty()) discard(audio_queue_);
    while (!staged_.empty()) discard(staged_);
    committed_.clear();
    max_end_ = -1;
    active_ = submitted_ = false;
    if (!renderer) return;

    // Publish the closed mix before calling the retiring device. Reentrant
    // updates can then open a new mix without the old flush touching it.
    auto group = pending_;
    dispatch_group_enter(group);
    renderer.muted = YES;
    [renderer flush];
    clock.rate = 0;
    [clock removeRenderer:renderer atTime:kCMTimeInvalid completionHandler:^(BOOL) {
      dispatch_group_leave(group);
    }];
  }

  bool advance(CMTime& time, bool deliver_audio = true) {
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    const auto current = CMTimeAdd(start_pts_, CMTimeSubtract(now, scheduled_start_));
    time = CMTimeConvertScale(current, 1000000, kCMTimeRoundingMethod_Default);
    if (!CMTIME_IS_NUMERIC(time)) {
      clear_mix();
      return false;
    }
    return !deliver_audio || play_audio(time, now);
  }

  bool play_audio(CMTime time, CMTime now) {
    if (muted_) return true;
    const auto epoch = mix_epoch_;
    const auto renderer = audio_;
    const bool failed = renderer && renderer.status == AVQueuedSampleBufferRenderingStatusFailed;
    if (epoch != mix_epoch_) return true;
    if (failed) return false;
    const bool on_time = check_renderer(now);
    if (epoch != mix_epoch_) return true;
    if (!on_time) {
      clear_mix();
      return true;
    }
    while (!audio_queue_.empty()) {
      const auto stamp = audio_queue_.front().stamp;
      if (stamp > time.value + 300000) break;
      if (audio_queue_.front().end <= time.value) {
        discard(audio_queue_);
        continue;
      }
      if (!active_) {
        if (memory_) {
          if (!prepare_format()) return false;
        } else if (!audio_) {
          const auto new_renderer = [AVSampleBufferAudioRenderer new];
          if (epoch != mix_epoch_) return true;
          const bool opened = new_renderer && open(new_renderer);
          if (epoch != mix_epoch_) return true;
          if (!opened) return false;
        }
        ++counts_.starts;
        active_ = true;
      }

      const auto current_packet = [&] {
        return epoch == mix_epoch_ && !audio_queue_.empty() && audio_queue_.front().stamp == stamp;
      };
      const auto device = audio_;
      const bool ready = !device || device.readyForMoreMediaData;
      if (!current_packet()) return true;
      if (!ready) break;
      // Keep metadata stable if a native call changes the queue.
      const auto packet = audio_queue_.front();
      const std::unique_ptr<std::remove_pointer_t<CMSampleBufferRef>, decltype(&CFRelease)>
          sample(pcm_sample(format_, packet.stamp, packet.data), CFRelease);
      if (!sample) return false;
      if (memory_) {
        // Read back the sample supplied to the simulated device queue.
        const auto block = CMSampleBufferGetDataBuffer(sample.get());
        QByteArray pcm(packet.data.size(), Qt::Uninitialized);
        const auto size = static_cast<std::size_t>(pcm.size());
        if (!block || CMBlockBufferGetDataLength(block) != size ||
            CMBlockBufferCopyDataBytes(block, 0, size, pcm.data())) return false;
        const auto submitted = CMClockGetTime(CMClockGetHostTimeClock());
        const auto start = host_time(packet.stamp);
        const bool early = CMTIME_IS_NUMERIC(submitted) && CMTIME_IS_NUMERIC(start) &&
                           CMTimeCompare(submitted, start) < 0;
        staged_.push_back({packet.stamp, packet.end, std::move(pcm), packet.deadline, early});
        audio_queue_.pop_front();
        if (staged_.size() > 64) discard(staged_);
        continue;
      }

      // Native readiness may change while the sample is being assembled.
      const bool device_on_time = check_renderer(CMClockGetTime(CMClockGetHostTimeClock()));
      if (!current_packet()) return true;
      if (!device_on_time) {
        clear_mix();
        return true;
      }
      const bool waiting = packet.retained_locally && waiting_for_renderer(packet.stamp);
      if (!current_packet()) return true;
      if (waiting) break;

      const Boundary boundary{packet.end, packet.deadline, packet.stamp};
      const bool on_deadline = !packet.retained_locally ||
          (committed_.size() < 64 && renderer_on_time(boundary, CMClockGetTime(CMClockGetHostTimeClock())));
      const bool eligible = on_deadline && !expired(packet);
      if (!current_packet()) return true;
      if (!eligible) {
        discard(audio_queue_);
        continue;
      }

      // Mark the actual handoff before calling into the device. A synchronous
      // revision or retirement can already have an in-flight sample to seal.
      if (packet.retained_locally) committed_.push_back(boundary);
      audio_queue_.pop_front();
      submitted_ = true;
      const auto group = pending_;
      dispatch_group_enter(group);
      [device enqueueSampleBuffer:sample.get()];
      dispatch_group_leave(group);
      if (epoch != mix_epoch_) return true;
    }
    while (!staged_.empty() && staged_.front().stamp <= time.value) {
      // Refresh the host clock for every handoff, including after a slow
      // prior callback. A stalled GUI must not drain old audio in a burst.
      if (!observe(staged_.front())) {
        discard(staged_);
        continue;
      }
      auto packet = std::move(staged_.front());
      staged_.pop_front();
      counts_.played_frames += packet.data.size() / 4;
      if (muted_) ++counts_.muted_copies;
      const auto epoch = mix_epoch_;
      memory_(packet.stamp, packet.data);
      if (epoch != mix_epoch_) return true;
    }
    return true;
  }

  dispatch_group_t pending() const { return pending_; }

  void add_counts(MemoryPlaybackStats& result) const {
    result.audio_frames = counts_.audio_frames;
    result.muted_input = counts_.muted_input;
    result.muted_copies = counts_.muted_copies;
    result.played_frames = counts_.played_frames;
    result.flushed_frames = counts_.flushed_frames;
    result.starts = counts_.starts;
    result.late_observation_frames = counts_.late_observation_frames;
    result.max_observation_lag_us = counts_.max_observation_lag_us;
  }

 private:
  CMTime host_time(qint64 pts) const {
    return CMTimeAdd(scheduled_start_, CMTimeMake(pts - start_pts_.value, 1000000));
  }

  bool expired(const Packet& packet) const {
    // Memory callbacks observe playout. A real renderer still has to be
    // handed the buffer before its original start, or a late enqueue may
    // play an entire superseded packet immediately past the boundary.
    if (!memory_ && CMTIME_IS_VALID(packet.deadline)) {
      const auto start = renderer_time(audio_, packet.stamp);
      const auto now = CMClockGetTime(CMClockGetHostTimeClock());
      if (!CMTIME_IS_NUMERIC(start) || !CMTIME_IS_NUMERIC(now) ||
          CMTimeCompare(now, start) > 0 || CMTimeCompare(now, host_time(packet.stamp)) > 0) return true;
    }
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    const auto end = host_time(packet.end);
    return !CMTIME_IS_NUMERIC(now) || !CMTIME_IS_NUMERIC(end) || CMTimeCompare(now, end) >= 0 ||
           (CMTIME_IS_VALID(packet.deadline) && CMTimeCompare(now, packet.deadline) >= 0);
  }

  bool observe(const Packet& packet) {
    // A memory sink observes previously scheduled samples at the GUI poll.
    // Allow one poll of reporting jitter only for a still-current packet
    // already scheduled before its start. Never extend a superseded segment
    // or the real renderer's submission deadline.
    if (!packet.scheduled_early || CMTIME_IS_VALID(packet.deadline)) return !expired(packet);
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    const auto end = host_time(packet.end);
    if (!CMTIME_IS_NUMERIC(now) || !CMTIME_IS_NUMERIC(end)) return false;
    if (CMTimeCompare(now, end) < 0) return true;
    const auto lag = CMTimeSubtract(now, end);
    if (!CMTIME_IS_NUMERIC(lag) || CMTimeCompare(lag, CMTimeMake(playback_poll_ms, 1000)) > 0)
      return false;
    const auto us = CMTimeConvertScale(lag, 1000000, kCMTimeRoundingMethod_RoundTowardPositiveInfinity);
    counts_.late_observation_frames += packet.data.size() / 4;
    counts_.max_observation_lag_us = std::max(counts_.max_observation_lag_us, qint64(us.value));
    return true;
  }

  static CMTime renderer_time(AVSampleBufferAudioRenderer* renderer, qint64 pts) {
    const auto base = renderer.timebase;
    if (!base || CMTimebaseGetRate(base) != 1) return kCMTimeInvalid;
    return CMSyncConvertTime(CMTimeMake(pts, 1000000), base, CMClockGetHostTimeClock());
  }

  bool waiting_for_renderer(qint64 pts) const {
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    return CMTIME_IS_NUMERIC(now) && CMTimeCompare(now, host_time(pts)) < 0 &&
           !CMTIME_IS_NUMERIC(renderer_time(audio_, pts));
  }

  bool renderer_on_time(const Boundary& boundary, CMTime now) const {
    const auto renderer = audio_;
    const auto clock = clock_;
    if (!renderer || renderer.muted || !clock || clock.rate != 1) return false;
    const auto status = renderer.status;
    if (status != AVQueuedSampleBufferRenderingStatusRendering) {
      // AVFoundation can report Unknown until the first enqueue. A retained
      // startup packet needs a valid projection before its start passes.
      if (status != AVQueuedSampleBufferRenderingStatusUnknown || boundary.startup_pts < 0 ||
          !CMTIME_IS_NUMERIC(now)) return false;
      const auto start = renderer_time(renderer, boundary.startup_pts);
      if (!CMTIME_IS_NUMERIC(start) || CMTimeCompare(now, start) > 0 ||
          CMTimeCompare(now, host_time(boundary.startup_pts)) > 0) return false;
    }
    const auto projected = renderer_time(renderer, boundary.end);
    return CMTIME_IS_NUMERIC(projected) && CMTimeCompare(projected, boundary.deadline) <= 0;
  }

  bool check_renderer(CMTime now) {
    if (!CMTIME_IS_NUMERIC(now)) return false;
    const auto epoch = mix_epoch_;
    for (std::size_t i = 0; i < committed_.size(); ++i) {
      const auto boundary = committed_[i];
      const bool on_time = renderer_on_time(boundary, now);
      if (epoch != mix_epoch_) return true;
      if (!on_time) return false;
    }
    while (!committed_.empty() && CMTimeCompare(now, committed_.front().deadline) >= 0)
      committed_.pop_front();
    return true;
  }

  void discard(std::deque<Packet>& queue) {
    counts_.flushed_frames += queue.front().data.size() / 4;
    queue.pop_front();
  }

  void sync() {
    const auto now = CMClockGetTime(CMClockGetHostTimeClock());
    if (CMTimeCompare(now, scheduled_start_) < 0)
      [clock_ setRate:1 time:start_pts_ atHostTime:scheduled_start_];
    else
      [clock_ setRate:1 time:CMTimeAdd(start_pts_, CMTimeSubtract(now, scheduled_start_)) atHostTime:now];
  }

  bool prepare_format() {
    if (format_) return true;
    AudioStreamBasicDescription desc{48000, kAudioFormatLinearPCM,
      kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 4, 1, 4, 2, 16, 0};
    return !CMAudioFormatDescriptionCreate(nullptr, &desc, 0, nullptr, 0, nullptr, nullptr, &format_);
  }

  CMTime start_pts_{}, scheduled_start_{};
  AVSampleBufferRenderSynchronizer* clock_{};
  AVSampleBufferAudioRenderer* audio_{};
  CMAudioFormatDescriptionRef format_{};
  std::deque<Packet> audio_queue_, staged_;
  std::deque<Boundary> committed_;
  Output memory_;
  MemoryPlaybackStats counts_;
  dispatch_group_t pending_ = dispatch_group_create();
  qint64 last_audio_{-1}, max_end_{-1};
  quint64 mix_epoch_{};
  int preroll_ms_{audio_preroll_ms};
  bool capable_{}, active_{}, muted_{}, submitted_{};
};

// Retained by the existing Metal completion block instead of a Player or
// view pointer. Old commands can finish after reset/retire. They still drain
// the dispatch group and lifetime counters, but not the active trace.
struct GpuGeneration {
  explicit GpuGeneration(std::shared_ptr<CastTrace> observer) : trace(std::move(observer)) {}

  void committed() noexcept {
    if (trace && active.load()) trace->add(new_image ? CastMetric::render_submit : CastMetric::redraw);
    new_image = false;
  }
  void completed(bool success) noexcept {
    // Publishing the failure can immediately retire this generation on the GUI thread.
    if (trace && active.load()) trace->add(success ? CastMetric::render_complete : CastMetric::render_error);
    if (!success) failed.store(true);
  }

  const std::shared_ptr<CastTrace> trace;
  std::atomic<bool> failed{}, active{true}, redrawing{};
  bool new_image{};  // GUI thread only. A missing drawable leaves this set.
};

// At very large desktop sizes render 1:1 into a bounded source texture and
// position its layer inside the same clipped viewport. In the usual case only
// the shader's picture rectangle changes during zoom.
struct Placement {
  QSize drawable;
  QRectF picture;
  bool source_layer;

  static Placement resolve(const CastViewLayout& layout) {
    if (layout.viewport.width() > 8192 || layout.viewport.height() > 8192)
      return {layout.source, QRectF(QPointF(), layout.source), true};
    return {layout.viewport, layout.target, false};
  }

  CGRect layer_frame(const CastViewLayout& layout, CGSize bounds, bool flipped) const {
    if (!source_layer) return {{0, 0}, bounds};
    const auto& r = layout.target;
    const double sx = bounds.width / layout.viewport.width();
    const double sy = bounds.height / layout.viewport.height();
    return CGRectMake(r.x() * sx, (flipped ? r.y() : layout.viewport.height() - r.bottom()) * sy,
                      r.width() * sx, r.height() * sy);
  }
};

class Player final : public CastPlayer {
 public:
  Player(CastMedia media, CastPlaybackEvents events)
      : media_(std::move(media)), events_(std::move(events)), video_(media_, events_.trace) {
    if (!media_.dynamic) state_.audio = media_.audio;
  }
  ~Player() override { detach(); }

  void retire(std::function<void()> released) override {
    detach();
    const auto group = playback_.pending();
    if (!std::exchange(joining_, true)) {
      dispatch_group_enter(group);
      video_.retire([group] { dispatch_group_leave(group); });
    }
    dispatch_group_notify(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      released();
    });
  }

  void open_memory(Playback::Output output, std::function<void(qint64)> before_decode) {
    memory_ = true;
    video_.observe_decode(std::move(before_decode));
    start_timer(std::move(output));
  }

  bool open(NSView* surface) {
    view_ = surface;
    device_ = MTLCreateSystemDefaultDevice();
    if (!view_ || !device_ || !renderer_.open(device_)) return false;
    view_.wantsLayer = YES;
    clip_ = [CALayer layer];
    if (!view_.layer || !clip_) return false;
    clip_.masksToBounds = YES;
    clip_.backgroundColor = [NSColor colorWithSRGBRed:27./255. green:27./255. blue:27./255. alpha:1.].CGColor;
    clip_.zPosition = 1.;  // Qt can recreate its backing content during resize.
    [view_.layer addSublayer:clip_];
    if (!replace_layer(false)) return false;
    start_timer({});
    return true;
  }

  QSize native_viewport() const override {
    if (retired_ || memory_ || !view_) return {};
    const auto pixels = backing_size();
    return pixels.isEmpty() ? QSize{} : pixels;
  }

  void set_view_layout(const CastViewLayout& value) override {
    if (retired_ || !value.valid() || value.source != media_.size ||
        (layout_.valid() && (value.instance != layout_.instance || value.revision <= layout_.revision))) return;
    layout_ = value;
  }

  CastViewLayout applied_view_layout() const override {
    if (!playing(state_.generation) || !video_.admits(applied_epoch_)) return {};
    return applied_;
  }

  bool set_playback_state(const CastPlaybackState& next) override {
    const bool restart = state_.generation != next.generation;
    if (retired_ || !media_.dynamic || !next.generation ||
        next.generation < state_.generation || next.audio_revision < state_.audio_revision ||
        next.audio_pts_us < state_.audio_pts_us || next.audio_pts_us > max_stamp ||
        (next.audio && (!media_.audio_capable || !next.audio_revision)) ||
        (next.audio_revision == state_.audio_revision &&
            (next.audio != state_.audio || next.audio_pts_us != state_.audio_pts_us)) ||
        (!restart && next.suspended != state_.suspended)) return false;
    if (next == state_) return true;
    // SSC2 skips a revision when no enabled source instance spans the
    // change. A generation change or any gap still seals the whole mix.
    const bool continuous = !restart && !state_.suspended && !next.suspended &&
        state_.audio && next.audio && state_.audio_revision &&
        next.audio_revision - state_.audio_revision == 1 && next.audio_pts_us > state_.audio_pts_us &&
        start_pts_ >= 0 && !failed_ && !gpu_->failed.load() && !video_.failed();
    const auto previous = state_;
    const bool retained = continuous && playback_.retain_mix(next.audio_pts_us, media_.moonlight);
    // A device query can synchronously close the player or publish a newer mix.
    if (retired_ || state_ != previous) return true;
    state_ = next;
    if (restart) {
      gpu_->active.store(false);
      video_.reset(next.generation);
      current_.reset();
      handoff_.reset();
      if (applied_.valid()) {
        // Late completions from the previous generation must not be able to
        // populate the next generation's visible layer.
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        clip_.sublayers = nil;
        [CATransaction commit];
        layer_ = nil;
        applied_ = {};
      }
      can_map_.reset();
      gpu_ = std::make_shared<GpuGeneration>(events_.trace);
      start_pts_ = -1;
      failed_ = announced_ = false;
      if (next.suspended) timer_.stop();
      else timer_.start(playback_poll_ms);
    }
    if (!retained) playback_.clear_mix();
    return true;
  }

  CastPlaybackStats playback_stats() const override { return video_.snapshot(); }

  MemoryPlaybackStats counts() const {
    auto result = video_.counts();
    playback_.add_counts(result);
    result.submitted = gpu_counts_->submitted.load();
    result.gpu_completed = gpu_counts_->completed.load();
    result.gpu_errors = gpu_counts_->errors.load();
    return result;
  }

  void video(qint64 pts, bool key, QByteArray bytes) override {
    if (retired_) return;
    if (failed_ || state_.suspended || (media_.dynamic && !state_.generation)) {
      if (events_.trace) events_.trace->add(CastMetric::rx_reject);
      return;
    }
    if (pts < 0 || pts > max_stamp || (start_pts_ < 0 && !key)) {
      if (events_.trace) events_.trace->batch({{CastMetric::rx_reject}, {CastMetric::await_key, start_pts_ < 0 && !key}});
      return fail();
    }
    if (start_pts_ < 0) {
      playback_.start(pts);
      start_pts_ = pts;
    }
    video_.push(pts, key, std::move(bytes));
  }

  void audio(qint64 pts, QByteArray data) override {
    if (retired_ || failed_ || state_.suspended || !state_.audio ||
        pts < state_.audio_pts_us || (media_.dynamic &&
            (start_pts_ < 0 || pts < start_pts_ || data.size() > 3840))) return;
    playback_.audio(pts, std::move(data));
  }

  void mute(bool muted) override { playback_.mute(muted); }

  void mapping(bool enabled) override {
    mapping_ = enabled;
    redraw_ = true;
  }

 private:
  void start_timer(Playback::Output output) {
    playback_.configure(media_.dynamic ? media_.audio_capable : media_.audio, std::move(output),
        media_.moonlight ? moonlight_audio_preroll_ms : audio_preroll_ms);
    timer_.setTimerType(Qt::PreciseTimer);
    QObject::connect(&timer_, &QTimer::timeout, &timer_, [this] { tick(); });
    if (!media_.dynamic) timer_.start(playback_poll_ms);
  }

  void detach() {
    if (std::exchange(retired_, true)) return;
    gpu_->active.store(false);
    timer_.stop();
    video_.stop();
    events_ = {};
    playback_.clear_mix();
    handoff_.reset();
    [clip_ removeFromSuperlayer];
    clip_ = nil;
    view_ = nil;
    layer_ = nil;
    current_.reset();
  }

  void fail() {
    if (retired_ || std::exchange(failed_, true)) return;
    gpu_->active.store(false);
    timer_.stop();
    playback_.clear_mix();
    if (media_.dynamic) {
      if (auto notify = events_.failed_generation) notify(state_.generation);
    } else if (auto notify = events_.failed) notify();
  }

  bool playing(quint64 generation) const {
    return !retired_ && !failed_ && !state_.suspended && generation == state_.generation;
  }

  bool replace_layer(bool source_layer) {
    auto layer = [CAMetalLayer layer];
    if (!layer) return false;
    layer.device = device_;
    layer.pixelFormat = MTLPixelFormatRGBA16Float;
    layer.toneMapMode = CAToneMapModeNever;
    auto space = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearDisplayP3);
    if (!space) return false;
    layer.colorspace = space;
    CGColorSpaceRelease(space);
    layer_ = layer;
    source_layer_ = source_layer;
    redraw_ = true;
    return true;
  }

  QSize backing_size() const {
    const auto size = [view_ convertRectToBacking:view_.bounds].size;
    return QSize(qRound(size.width), qRound(size.height));
  }

  void tick() {
    if (ticking_) return;
    QScopedValueRollback busy(ticking_, true);
    const auto generation = state_.generation;
    if (!playing(generation) || start_pts_ < 0) return;
    if (gpu_->failed.load() || video_.failed()) return fail();
    CMTime time{};
    if (!playback_.advance(time, !media_.moonlight)) return fail();
    if (!playing(generation) || !CMTIME_IS_NUMERIC(time)) return;
    Image latest;
    if (!video_.poll(time.value, latest, &current_epoch_)) return fail();
    const bool selected = bool(latest);
    if (selected) {
      current_ = std::move(latest);
      gpu_->new_image = true;
      redraw_ = true;
      if (!announced_) {
        if (media_.moonlight && !memory_ && !renderer_.can_sample(current_, media_)) {
          if (events_.trace) events_.trace->add(CastMetric::render_error);
          return fail();
        }
        if (!playing(generation) || !video_.admits(current_epoch_)) return;
        announced_ = true;
        if (media_.dynamic) {
          if (auto notify = events_.first_frame_generation) notify(generation);
        } else if (auto notify = events_.first_frame) notify();
      }
    }
    if (!playing(generation)) return;
    // A decoded frame can disappear from the ready queue during fallback.
    // Use the selected, checked first frame to open audio, on the same clock.
    if (media_.moonlight && announced_) {
      if (!playback_.play_audio(time, CMClockGetTime(CMClockGetHostTimeClock()))) return fail();
      if (!playing(generation)) return;
    }
    if (memory_ || !current_ || !video_.admits(current_epoch_)) return;
    auto* window = view_.window;
    if (!(window.occlusionState & NSWindowOcclusionStateVisible) || view_.hiddenOrHasHiddenAncestor) {
      if (selected && events_.trace) events_.trace->add(CastMetric::occluded);
      redraw_ = true;
      return;
    }
    const bool pq = media_.color == "pq";
    const bool edr = pq && window.screen.maximumExtendedDynamicRangeColorComponentValue > 1.0;
    const bool can_map = pq && !edr;
    const bool request_edr = pq && window.screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1;
    if (can_map_ != can_map) {
      can_map_ = can_map;
      redraw_ = true;
      if (auto notify = events_.can_map) notify(can_map);
      if (!playing(generation) || !video_.admits(current_epoch_)) return;
    }

    const auto bounds = view_.layer.bounds;
    const auto scale = window.backingScaleFactor;
    const auto pixels = backing_size();
    if (pixels.isEmpty() || CGRectIsEmpty(bounds) || scale <= 0.) return;
    const auto layout = layout_.valid() ? layout_.for_viewport(pixels)
                                       : CastViewLayout::fit(media_.size, pixels);
    if (!layout.valid()) return;  // A new size/DPR can precede Qt's layout event.
    // Only a cross-mode replacement waits for its first GPU completion.
    // Continue ticking the media clock and selecting due images meanwhile.
    if (handoff_ && !handoff_->ready->load()) return;
    const auto placement = Placement::resolve(layout);
    if ((!layer_ || source_layer_ != placement.source_layer) &&
        !replace_layer(placement.source_layer)) return fail();
    const auto drawable_size = CGSizeMake(placement.drawable.width(), placement.drawable.height());
    if (layer_.contentsScale != scale || !CGSizeEqualToSize(drawable_size, layer_.drawableSize) ||
        layer_.wantsExtendedDynamicRangeContent != request_edr ||
        (!layer_.superlayer && (!handoff_ || handoff_->candidate != layer_))) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer_.bounds = CGRectMake(0, 0, drawable_size.width / scale, drawable_size.height / scale);
      layer_.contentsScale = scale;
      layer_.drawableSize = drawable_size;
      // Keep the EDR request alive on capable screens as headroom ramps up.
      layer_.wantsExtendedDynamicRangeContent = request_edr;
      if (@available(macOS 26.0, *)) {
        layer_.preferredDynamicRange = request_edr ? CADynamicRangeHigh : CADynamicRangeStandard;
      }
      [CATransaction commit];
      redraw_ = true;
    }
    const auto frame = placement.layer_frame(layout, bounds.size, clip_.contentsAreFlipped);
    const auto mapping = mapping_;
    const auto current = [&] {
      return playing(generation) && layout_.revision == layout.revision && mapping_ == mapping &&
             view_.window == window && window.backingScaleFactor == scale &&
             CGRectEqualToRect(view_.layer.bounds, bounds) && backing_size() == pixels &&
             !view_.hiddenOrHasHiddenAncestor && (window.occlusionState & NSWindowOcclusionStateVisible) &&
             video_.admits(current_epoch_);
    };
    // Geometry and the clip are installed together. Keep the old layer attached
    // during a change of rendering mode until its replacement has a real image.
    const auto apply = [&] {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      clip_.frame = bounds;
      layer_.position = CGPointMake(CGRectGetMidX(frame), CGRectGetMidY(frame));
      layer_.affineTransform = CGAffineTransformMakeScale(frame.size.width / layer_.bounds.size.width,
                                                          frame.size.height / layer_.bounds.size.height);
      if (layer_.superlayer != clip_) clip_.sublayers = @[layer_];
      [CATransaction commit];
      applied_ = layout;
      applied_epoch_ = current_epoch_;
    };
    if (handoff_) {
      const auto& pending = *handoff_;
      const bool same = pending.candidate == layer_ && pending.generation == generation &&
          pending.epoch == current_epoch_ && pending.layout == layout &&
          CGRectEqualToRect(pending.bounds, bounds) && pending.scale == scale &&
          pending.mapping == mapping && pending.edr == edr && pending.request_edr == request_edr;
      handoff_.reset();
      if (same && current()) {
        apply();
        // A later frame of this same sync group may have become due.
        redraw_ = gpu_->new_image;
        if (!redraw_) return;
      } else {
        redraw_ = true;
      }
    }
    const bool reposition = !CGRectEqualToRect(clip_.frame, bounds) ||
                            !CGRectEqualToRect(layer_.frame, frame) || layer_.superlayer != clip_;
    if (!redraw_) {
      if (layout == applied_ && !reposition) return;
      if (source_layer_ && applied_epoch_ == current_epoch_) {
        if (current()) apply();
        return;
      }
    }

    const auto gpu = gpu_;
    const bool redraw_only = !gpu->new_image;
    if (redraw_only && gpu->redrawing.load()) return;  // The next tick takes only the latest layout.
    auto drawable = [layer_ nextDrawable];
    if (!current()) return;
    if (!drawable || drawable.texture.width != NSUInteger(placement.drawable.width()) ||
        drawable.texture.height != NSUInteger(placement.drawable.height())) {
      if (events_.trace) events_.trace->add(CastMetric::busy);
      return;
    }
    auto command = renderer_.render(current_, drawable.texture, media_, edr, mapping, placement.picture);
    if (!current()) return;
    if (!command) {
      if (events_.trace) events_.trace->add(CastMetric::render_error);
      return fail();
    }
    [command presentDrawable:drawable];
    // Admission serializes with reset/recover. No queue lock is held for GPU work.
    if (!current()) return;
    const auto counters = gpu_counts_;
    const auto group = playback_.pending();
    const auto ready = layer_.superlayer != clip_ && clip_.sublayers.count
                           ? std::make_shared<std::atomic<bool>>(false) : nullptr;
    if (redraw_only) gpu->redrawing.store(true);
    dispatch_group_enter(group);
    [command addCompletedHandler:^(id<MTLCommandBuffer> finished) {
      const bool success = finished.status == MTLCommandBufferStatusCompleted;
      if (success) ++counters->completed;
      else ++counters->errors;
      gpu->completed(success);
      if (redraw_only) gpu->redrawing.store(false);
      if (ready && success) ready->store(true);
      dispatch_group_leave(group);
    }];
    [command commit];
    ++counters->submitted;
    gpu->committed();
    if (!current()) return;
    if (ready) {
      handoff_ = Handoff{ready, layer_, generation, current_epoch_, layout, bounds, scale,
                         mapping, edr, request_edr};
      return;
    }
    if (reposition) apply();
    else {
      applied_ = layout;
      applied_epoch_ = current_epoch_;
    }
    redraw_ = false;
  }

  // Owned by the GUI. Only the independent readiness flag reaches Metal.
  struct Handoff {
    std::shared_ptr<std::atomic<bool>> ready;
    CAMetalLayer* candidate;
    quint64 generation, epoch;
    CastViewLayout layout;
    CGRect bounds;
    CGFloat scale;
    bool mapping, edr, request_edr;
  };

  struct GpuCounts { std::atomic<qint64> submitted{}, completed{}, errors{}; };

  CastMedia media_;
  CastPlaybackEvents events_;
  CastPlaybackState state_;
  VideoQueue video_;
  Renderer renderer_;
  QTimer timer_;
  NSView* view_{};
  id<MTLDevice> device_{};
  CALayer* clip_{};
  CAMetalLayer* layer_{};
  CastViewLayout layout_, applied_;
  std::optional<Handoff> handoff_;
  quint64 current_epoch_{}, applied_epoch_{};
  bool source_layer_{}, ticking_{};
  Playback playback_;
  Image current_;
  std::optional<bool> can_map_;
  std::shared_ptr<GpuGeneration> gpu_ = std::make_shared<GpuGeneration>(events_.trace);
  std::shared_ptr<GpuCounts> gpu_counts_ = std::make_shared<GpuCounts>();
  qint64 start_pts_{-1};
  bool memory_{}, retired_{}, joining_{}, failed_{}, announced_{}, redraw_{}, mapping_{true};
};

bool valid_media(const CastMedia& media) {
  if (media.moonlight) {
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    return moonlight_media(media);
#else
    return false;
#endif
  }
  return !media.size.isEmpty() && media.size.width() <= 8192 && media.size.height() <= 8192 &&
      (!media.dynamic || (media.audio_capable && media.chroma == 420 &&
          ((media.color == "709" && media.bits == 8) || (media.color == "pq" && media.bits == 10))));
}
}  // namespace

std::unique_ptr<CastPlayer> make_cast_memory_player(
    CastMedia media, CastPlaybackEvents events, Playback::Output output,
    std::function<void(qint64)> before_decode) {
  if (!output || !valid_media(media)) return {};
  auto player = std::make_unique<Player>(std::move(media), std::move(events));
  player->open_memory(std::move(output), std::move(before_decode));
  return player;
}

MemoryPlaybackStats memory_playback_stats(const CastPlayer* player) {
  if (auto* native = dynamic_cast<const Player*>(player)) return native->counts();
  return {};
}

}  // namespace hdrshot::mac_cast

namespace hdrshot {

std::unique_ptr<CastPlayer> make_cast_player(QWidget* surface, CastMedia media, CastPlaybackEvents events) {
  if (!surface || !mac_cast::valid_media(media)) return {};
  auto player = std::make_unique<mac_cast::Player>(std::move(media), std::move(events));
  if (!player->open((__bridge NSView*)reinterpret_cast<void*>(surface->winId()))) return {};
  return player;
}

}  // namespace hdrshot

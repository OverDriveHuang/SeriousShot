// Opt-in, no ScreenCaptureKit stream, network, input or audio device.
// Feed the same synthetic HDR surfaces into both production media threads.
// The MP4 is verified in a fresh temporary directory and is not retained.
#import <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

// Observe the same native calls without changing the application's capture
// interfaces. The test converter marks original input; a still refresh bypasses
// the converter. Count acceptance after VT returns, separately from attempts.
namespace {
using Timer = std::chrono::steady_clock;
double ms(Timer::duration delta) { return std::chrono::duration<double, std::milli>(delta).count(); }
struct Submits {
  int inputs{}, refreshes{}, dropped{}, drains{};
  bool original{};
  double max_encode_ms{}, max_drain_ms{}, total_drain_ms{};
  Timer::time_point conversion_start;
  std::vector<std::pair<CMTime, Timer::time_point>> beginnings;
};
thread_local Submits submitted;
OSStatus counted_encode(VTCompressionSessionRef session, CVImageBufferRef image, CMTime pts,
                        CMTime duration, CFDictionaryRef properties, void* token, VTEncodeInfoFlags* flags) {
  const auto original = std::exchange(submitted.original, false);
  const auto before = Timer::now();
  const auto status = VTCompressionSessionEncodeFrame(session, image, pts, duration, properties, token, flags);
  submitted.max_encode_ms = std::max(submitted.max_encode_ms, ms(Timer::now() - before));
  if (original) submitted.beginnings.emplace_back(pts, submitted.conversion_start);
  if (status || (*flags & kVTEncodeInfo_FrameDropped)) ++submitted.dropped;
  else ++(original ? submitted.inputs : submitted.refreshes);
  return status;
}
OSStatus counted_drain(VTCompressionSessionRef session, CMTime through) {
  const auto before = Timer::now();
  const auto status = VTCompressionSessionCompleteFrames(session, through);
  const auto elapsed = ms(Timer::now() - before);
  ++submitted.drains;
  submitted.total_drain_ms += elapsed;
  submitted.max_drain_ms = std::max(submitted.max_drain_ms, elapsed);
  return status;
}
}  // namespace

#include "macos_cast_clock.hpp"
#define CMClockGetTime host_for_test
#define VTCompressionSessionCompleteFrames counted_drain
#define VTCompressionSessionEncodeFrame counted_encode
#include "platform/macos/macos_recording_port.mm"
#undef VTCompressionSessionEncodeFrame
#undef VTCompressionSessionCompleteFrames
#undef CMClockGetTime
#include "test_support.hpp"
#include "macos_cast_samples.hpp"
#include "platform/macos/macos_cast_decoder.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <cmath>
#include <cstring>
#include <thread>

namespace hdrshot {
namespace {
struct TestDirectory final : FileStorePort {
  Result<bool, Error> prepare_directory(const std::string& path) override {
    return Result<bool, Error>::success(QDir(QString::fromStdString(path)).exists());
  }
  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    throw std::logic_error("writer owns the test movie");
  }
};

struct Inputs {
  MetalConverter metal;
  bool delayed{};
  int converted{};
  double elapsed_ms{};
  CVPixelBufferRef convert(CVPixelBufferRef input) {
    submitted.original = true;
    ++converted;
    const auto start = submitted.conversion_start = RecordingClock::now();
    // Controlled extra work in this test only. This leaves the hardware
    // encoder free to finish a previous submission concurrently.
    if (delayed) std::this_thread::sleep_for(7ms);
    // Only this benchmark's direct control supplies preconverted P010.
    auto result = CVPixelBufferGetPixelFormatType(input) == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
        ? CVPixelBufferRetain(input) : metal.convert(input);
    elapsed_ms += std::chrono::duration<double, std::milli>(RecordingClock::now() - start).count();
    return result;
  }
};

using Pixel = std::unique_ptr<std::remove_pointer_t<CVPixelBufferRef>, decltype(&CVPixelBufferRelease)>;

Pixel pattern(int width, int height, int phase, bool convert) {
  // For the same neutral PQ ramp and moving bar, invert the 203 nit scale
  // outside the timed callback to make the non-linear P3 capture input.
  auto format = convert ? kCVPixelFormatType_64RGBAHalf
                        : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  CVPixelBufferRef frame{};
  NSDictionary* attributes = @{(__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
                              (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES};
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, width, height, format,
                                    (__bridge CFDictionaryRef)attributes, &frame));
  Pixel pixel{frame, CVPixelBufferRelease};
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(frame, 0));
  for (size_t plane = 0; plane < (convert ? 1u : 2u); ++plane) {
    const auto stride = convert ? CVPixelBufferGetBytesPerRow(frame) : CVPixelBufferGetBytesPerRowOfPlane(frame, plane);
    auto* bytes = static_cast<std::uint8_t*>(convert ? CVPixelBufferGetBaseAddress(frame)
                                                    : CVPixelBufferGetBaseAddressOfPlane(frame, plane));
    const auto count = size_t(width);
    const auto rows = plane ? size_t(height / 2) : size_t(height);
    for (size_t y = 0; y < rows; ++y) {
      auto* row = bytes + y * stride;
      if (y && y != rows * 3 / 4) {
        std::memcpy(row, row - stride, count * (convert ? 8 : 2));
        continue;
      }
      for (size_t x = 0; x < count; ++x) {
        const int code = plane ? 512 : y < rows * 3 / 4 ? 96 + int(500 * x / count)
            : std::abs(int(x) - width / 2 - phase * 12) < 40 ? 640 : 160;
        if (convert) {
          const double p = std::pow((code - 64.) / 876., 32. / 2523.);
          const double edr = 10000. / 203. * std::pow((p - 3424. / 4096.) /
              (2413. / 128. - 2392. / 128. * p), 16384. / 2610.);
          auto* rgba = reinterpret_cast<__fp16*>(row) + 4 * x;
          rgba[0] = rgba[1] = rgba[2] = edr <= .0031308 ? 12.92 * edr : 1.055 * std::pow(edr, 1. / 2.4) - .055;
          rgba[3] = 1;
        } else {
          reinterpret_cast<std::uint16_t*>(row)[x] = std::uint16_t(code << 6);
        }
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(frame, 0);
  CVBufferSetAttachment(frame, kCVImageBufferColorPrimariesKey, convert
      ? kCVImageBufferColorPrimaries_P3_D65 : kCVImageBufferColorPrimaries_ITU_R_2020,
      kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(frame, kCVImageBufferTransferFunctionKey, convert
      ? kCVImageBufferTransferFunction_sRGB : kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
      kCVAttachmentMode_ShouldPropagate);
  if (!convert) CVBufferSetAttachment(frame, kCVImageBufferYCbCrMatrixKey,
      kCVImageBufferYCbCrMatrix_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);
  return pixel;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
std::vector<qint64> read_video(const RecordingReceipt& receipt) {
  auto asset = [AVURLAsset URLAssetWithURL:file_url(QString::fromStdString(receipt.exact_path)) options:nil];
  auto track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  HDRSHOT_CHECK(track && [asset tracksWithMediaType:AVMediaTypeAudio].count);
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  HDRSHOT_CHECK([reader canAddOutput:output]);
  [reader addOutput:output];
  HDRSHOT_CHECK([reader startReading]);
  std::vector<qint64> stamps;
  while (auto sample = [output copyNextSampleBuffer]) {
    const auto count = CMSampleBufferGetNumSamples(sample);
    if (count) {
      HDRSHOT_CHECK(count == 1);
      stamps.push_back(CMTimeConvertScale(pts(sample), 1000000, kCMTimeRoundingMethod_Default).value);
    }
    CFRelease(sample);
  }
  HDRSHOT_CHECK(reader.status == AVAssetReaderStatusCompleted);
  return stamps;
}
#pragma clang diagnostic pop

void measure(int height, int rate, int seconds, bool convert, bool sharing, bool delayed) {
  const int width = height * 16 / 9;
  std::vector<Pixel> frames;
  for (int phase = 0; phase < 4; ++phase) frames.push_back(pattern(width, height, phase, convert));

  QTemporaryDir dir;
  HDRSHOT_CHECK(dir.isValid());
  TestDirectory files;
  const auto sink = std::make_shared<Sink>();
  ResolvedRecording mode{};
  mode.selection.local_pixels = {0, 0, width, height};
  mode.format.frame_rate = static_cast<RecordingFrameRate>(rate);
  mode.format.range = RecordingRange::hdr;
  mode.audio = {true, false};
  if (sharing) {
    mode.target = RecordingTarget::cast;
    mode.cast_settings = RecordingCastSettings{CastPreference::smooth, static_cast<CastFrameRate>(rate)};
    mode.format = cast_format(mode.format.range, *mode.cast_settings);
  }
  const SessionId id{1};
  Capture owner(RecordingRequest{.attempt=id, .resolved=mode, .output_directory=sharing ? std::string{} : dir.path().toStdString(),
      .cast=sharing ? sink : nullptr}, [](auto, auto){}, files);
  owner.audio.emplace(1, recording_audio_rate, audio_limits);
  owner.change_audio(Source::system, 1, true, owner.host_snapshot);
  if (sharing) HDRSHOT_CHECK(owner.configure_cast());
  QString path;
  if (!sharing) {
    const auto prepared = owner.file.prepare(files, owner.request.output_directory);
    HDRSHOT_CHECK(prepared.has_value());
    path = prepared.value();
    HDRSHOT_CHECK(owner.pcm.open(path));
    HDRSHOT_CHECK(owner.writer.open_video_source(file_url(path), nullptr));
  }
  NSError* error = nil;
  Inputs converter;
  converter.delayed = delayed;
  HDRSHOT_CHECK(converter.metal.open(mode, &error));
  struct Callbacks {
    Capture& owner;
    std::mutex lock;
    std::vector<std::pair<CMTime, Timer::time_point>> times;
  } callbacks{owner, {}, {}};
  callbacks.times.reserve(rate * seconds + 16 * seconds);
  auto on_sample = [](void* context, void* token, OSStatus status, VTEncodeInfoFlags flags,
                      CMSampleBufferRef sample) {
    auto& log = *static_cast<Callbacks*>(context);
    if (sample) {
      const auto at = Timer::now();
      std::lock_guard guard(log.lock);
      log.times.emplace_back(pts(sample), at);
    }
    Capture::encoded(&log.owner, token, status, flags, sample);
  };
  HDRSHOT_CHECK(!make_encoder(mode, on_sample, &callbacks, &owner.encoder, sharing));
  if (sharing) HDRSHOT_CHECK(!owner.configure_encoder());
  Submits totals;
  std::thread worker([&] {
    submitted.beginnings.reserve(rate * seconds);
    @autoreleasepool { owner.process_pending(converter); }
    totals = submitted;
  });

  // Supply one clock anchor ahead of the first frame. Use one wall clock for
  // both sources. A full-rate producer must not wait for the encoder to finish.
  // Sample host time first so the time between clock reads cannot push a
  // synthetic share timestamp past the instant the frame was obtained.
  const auto anchor_host = sharing ? mac_cast::host_time() : kCMTimeInvalid;
  const auto anchor_steady = RecordingClock::now();
  const auto base = anchor_steady + 60ms;
  const auto synthetic_time = [&](RecordingClock::time_point at) {
    if (!sharing) return owner.source_time(at);
    const auto offset = std::chrono::duration_cast<std::chrono::nanoseconds>(at - anchor_steady);
    return CMTimeAdd(anchor_host, CMTimeMake(offset.count(), 1000000000));
  };
  const auto end = base + std::chrono::seconds(seconds);
  qint64 max_late{};
  double max_enqueue_ms{};
  int generated{};
  const auto audio = [&](CMTime time, bool pulse) {
    AudioInput::Entry entry;
    entry.packet = NativeAudioPacket{*media_time(time), 48000, {}, 2,
        std::vector<float>(960, pulse ? .05f : 0.f)};
    entry.generation = 1;
    owner.stage_audio(Source::system, std::move(entry));
  };
  for (int tick = -12; tick < seconds * 300; ++tick) {
    if (tick % 3 && (tick < 0 || tick % (300 / rate))) continue;
    const auto at = base + std::chrono::nanoseconds(tick * 1000000000LL / 300);
    std::this_thread::sleep_until(at);
    const auto time = synthetic_time(at);
    if (tick % 3 == 0) audio(time, tick % 150 == 0);
    if (tick >= 0 && tick % (300 / rate) == 0) {
      const auto late = std::chrono::duration_cast<std::chrono::microseconds>(RecordingClock::now() - at);
      max_late = std::max(max_late, qint64(late.count()));
      const auto enter = Timer::now();
      owner.enqueue(frames[size_t(generated++) % frames.size()].get(), time);
      max_enqueue_ms = std::max(max_enqueue_ms, ms(Timer::now() - enter));
    }
  }
  std::this_thread::sleep_until(end);
  owner.stop({id, RecordingStopReason::user, end, 1});
  // Recording drains its tail until the next audio clock anchor. A normal
  // audio callback continues until the stream has actually been closed.
  if (!sharing) {
    audio(owner.source_time(end), false);
    std::this_thread::sleep_until(end + 10ms);
    audio(owner.source_time(end + 10ms), false);
  }
  worker.join();
  const auto flush = VTCompressionSessionCompleteFrames(owner.encoder, kCMTimeInvalid);
  if (!sharing) owner.process_encoded(true);
  const auto drained = RecordingClock::now();
  dispose_encoder(std::exchange(owner.encoder, nullptr));
  const auto tail = std::ranges::count_if(owner.encoded_samples, [](const auto& item) {
    return item.sample && item.status == noErr && !(item.flags & kVTEncodeInfo_FrameDropped);
  });
  for (auto& item : owner.pending) CFRelease(item.pixel);
  for (auto& item : owner.encoded_samples) if (item.sample) CFRelease(item.sample);
  HDRSHOT_CHECK(!owner.failure && !owner.interruption && !flush);
  std::vector<qint64> stamps;
  qint64 duration{};
  auto finished = drained;
  if (sharing) {
    HDRSHOT_CHECK(sink->stops == 1 && !sink->late && !sink->pcm.empty() && !owner.writer.writer);
    HDRSHOT_CHECK(!sink->bad_reports && !sink->reports.empty());
    for (const auto& frame : sink->frames) stamps.push_back(frame.stamp);
  } else {
    const auto result = owner.finish_recording(path, flush);
    finished = RecordingClock::now();
    const auto* receipt = std::get_if<RecordingReceipt>(&result);
    HDRSHOT_CHECK(receipt && !receipt->interruption);
    duration = receipt->duration.count();
    stamps = read_video(*receipt);
    owner.writer.close();
  }
  HDRSHOT_CHECK(!stamps.empty() && generated == rate * seconds);
  qint64 gap{};
  int skips{}, short_steps{};
  for (std::size_t i = 1; i < stamps.size(); ++i) {
    const auto step = stamps[i] - stamps[i - 1];
    HDRSHOT_CHECK(step > 0);
    gap = std::max(gap, step);
    if (step > 1500000 / rate) ++skips;
    if (step < 500000 / rate) ++short_steps;
  }
  HDRSHOT_CHECK(qint64(owner.next_submission) == totals.inputs + totals.refreshes + totals.dropped);
  HDRSHOT_CHECK(totals.inputs <= converter.converted && converter.converted <= generated);
  std::vector<double> lag;
  double first_ms{}, max_gap_ms{}, max_callback_ms{}, max_wait_ms{};
  int matched{};
  if (sharing) {
    HDRSHOT_CHECK(owner.timeline.origin().has_value());
    const auto origin = owner.steady_time(*owner.timeline.origin());
    first_ms = ms(sink->received.front() - origin);
    for (size_t i = 1; i < stamps.size(); ++i)
      lag.push_back(ms(sink->received[i] - origin - std::chrono::microseconds(stamps[i])));
    std::ranges::sort(lag);
    for (const auto& [time, begin] : totals.beginnings)
      max_wait_ms = std::max(max_wait_ms, ms(begin - owner.steady_time(*media_time(time))));
    // Match by the same relative microsecond timestamp used in send_video.
    // Stop can suppress delivery after a callback, even if the queue is empty.
    for (const auto& [time, at] : callbacks.times) {
      const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
          *media_time(time) - *owner.timeline.origin()).count();
      const auto it = std::ranges::lower_bound(stamps, stamp);
      if (it == stamps.end() || *it != stamp) continue;
      ++matched;
      const auto i = std::size_t(it - stamps.begin());
      max_callback_ms = std::max(max_callback_ms, ms(sink->received[i] - at));
      if (i) max_gap_ms = std::max(max_gap_ms, ms(sink->received[i] - sink->received[i - 1]));
    }
    HDRSHOT_CHECK(std::size_t(matched) == stamps.size());
  }
  const QJsonObject receipt{{"path", sharing ? "share" : "movie"}, {"fps", rate}, {"height", height},
      {"convert", convert}, {"delay_ms", delayed ? 7 : 0}, {"seconds", seconds}, {"inputs", generated},
      {"converted", converter.converted}, {"convert_ms", converter.elapsed_ms},
      {"accepted_original", totals.inputs}, {"refresh_submissions", totals.refreshes},
      {"encoder_rejected", totals.dropped}, {"encoded_at_stop", qint64(tail)},
      {"sink_first_ms", first_ms}, {"sink_wall_gap_max_ms", max_gap_ms},
      {"enqueue_max_ms", max_enqueue_ms}, {"to_conversion_max_ms", max_wait_ms},
      {"encode_call_max_ms", totals.max_encode_ms}, {"drains", totals.drains},
      {"drain_max_ms", totals.max_drain_ms}, {"drain_total_ms", totals.total_drain_ms},
      {"callback_to_sink_max_ms", max_callback_ms}, {"callbacks_matched", matched},
      {"steps_under_half_frame", short_steps},
      {"submissions", qint64(owner.next_submission)}, {"output", int(stamps.size())},
      {"input_late_max_us", max_late}, {"gap_max_us", gap}, {"gaps_over_1_5_frames", skips},
      {"first_us", stamps.front()}, {"last_us", stamps.back()},
      {"stop_to_drain_ms", ms(drained - end)}, {"stop_to_verified_ms", ms(finished - end)},
      {"sink_p95_ms", lag.empty() ? 0. : lag[(lag.size() - 1) * 95 / 100]},
      {"sink_max_ms", lag.empty() ? 0. : lag.back()},
      {"mp4_ns", duration}, {"audio_frames", qint64(sharing ? sink->pcm.size() / 2 : owner.pcm.frames())}};
  std::puts(QJsonDocument(receipt).toJson(QJsonDocument::Compact).constData());
  std::fflush(stdout);
}
// Digital markers identify every accepted synthetic frame independently
// of the transport timestamp. Static, scrolling and fast scenes use the same
// 4:2:0 video ranges as the encoder. The pressure scene follows the 32-pixel
// tile stimulus used to select the VT fallback in the isolated rate study.
enum class Scene { still, digits, motion, pressure };
constexpr unsigned digits[] = {63, 6, 91, 79, 102, 109, 125, 7, 127, 111};

template<class T>
void paint(CVPixelBufferRef pixel, Scene scene, int frame, int marker) {
  const auto level = [](int code) { return T(sizeof(T) == 2 ? code << 8 : code); };
  const int width = int(CVPixelBufferGetWidth(pixel));
  for (int plane : {0, 1}) {
    auto* base = static_cast<std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pixel, plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    const int height = int(CVPixelBufferGetHeightOfPlane(pixel, plane));
    const int cell = 32 >> plane;
    for (int y = 0; y < height; ++y) {
      auto* row = reinterpret_cast<T*>(base + y * stride);
      const bool scroll = !plane && y >= 32 && scene == Scene::digits;
      if (!scroll && y % cell) {
        std::memcpy(row, base + (y-1) * stride, width * sizeof(T));
        continue;
      }
      if (scene == Scene::pressure) {
        for (int x = 0; x < width; x += 32) {
          const int j = y / cell;
          std::uint32_t seed = j * 1019 + (x / 32) * 103 + (j % 3 ? frame * 1613 : 0);
          for (int i = 0; i < 2; ++i) {
            seed = (seed ^ (seed >> 16)) * 0x45d9f3bu;
          }
          std::fill(row + x, row + std::min(x + 32, width),
                    level(plane ? 108 + int(seed % 41) : 32 + int(seed % 160)));
        }
      } else {
        std::fill(row, row + width, level(plane ? 128 : 183));
        if (scroll) {
          const int line = y + frame * 2, r = line % 30;
          if (r >= 18) continue;
          for (int x = 32; x + 160 < width; x += 384) {
            for (int digit = 0; digit < 10; ++digit) {
              const unsigned mask = digits[(line / 30 + x / 32 + digit * 3) % 10];
              auto* d = row + x + 16 * digit;
              if (r < 2 || (r >= 8 && r < 10) || r >= 16) {
                if (mask & (r < 2 ? 1u : r < 10 ? 64u : 8u)) std::fill(d, d + 10, level(40));
              } else {
                if (mask & (r < 8 ? 32u : 16u)) d[0] = d[1] = level(40);
                if (mask & (r < 8 ? 2u : 4u)) d[8] = d[9] = level(40);
              }
            }
          }
        } else if (!plane && scene == Scene::motion && y >= 32) {
          const int x = (frame * 83 + (y / 128) * 42) % (width - 96);
          std::fill(row + x, row + x + 96, level(48));
        }
      }
      if (!plane && !y)
        for (int bit = 0; bit < 12; ++bit)
          std::fill(row + bit * 32, row + (bit+1) * 32, level((marker >> bit) & 1 ? 208 : 32));
    }
  }
}

Pixel chart(const ResolvedRecording& mode, Scene scene, int frame, int marker) {
  CVPixelBufferRef raw{};
  const auto size = mode.selection.local_pixels;
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, size.width, size.height, output_format(mode),
      (__bridge CFDictionaryRef)surface_attributes(mode), &raw));
  Pixel result{raw, CVPixelBufferRelease};
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(raw, 0));
  if (hdr(mode)) paint<std::uint16_t>(raw, scene, frame, marker);
  else paint<std::uint8_t>(raw, scene, frame, marker);
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(raw, 0));
  CVBufferSetAttachment(raw, kCVImageBufferColorPrimariesKey, primaries(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(raw, kCVImageBufferTransferFunctionKey, transfer(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(raw, kCVImageBufferYCbCrMatrixKey, matrix(mode), kCVAttachmentMode_ShouldPropagate);
  return result;
}

int marker(const mac_cast::Image& image, bool pq) {
  HDRSHOT_CHECK(image && !CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  const auto* p = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
  p += 16 * CVPixelBufferGetBytesPerRowOfPlane(image.get(), 0);
  int n = 0;
  for (int bit = 0; bit < 12; ++bit) {
    const int x = 16 + 32 * bit;
    if (p[pq ? x * 2 + 1 : x] > 120) n |= 1 << bit;
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  return n;
}

// Independently read the seven strokes of ten central scrolling digits.
// This measures stroke preservation in the decoded planes, not readability
// of a real desktop font on a particular viewing panel.
int missed_digits(const mac_cast::Image& image, bool pq, int tick) {
  const auto height = int(CVPixelBufferGetHeight(image.get()));
  const int line = (height / 2 + tick + 29) / 30;
  const int y = line * 30 - tick;
  const int x = 32 + 384 * ((int(CVPixelBufferGetWidth(image.get())) / 2 - 32) / 384);
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  const auto* p = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image.get(), 0));
  const auto stride = CVPixelBufferGetBytesPerRowOfPlane(image.get(), 0);
  int errors = 0;
  for (int d = 0; d < 10; ++d) {
    unsigned mask = 0;
    constexpr int dx[] = {5, 9, 9, 5, 1, 1, 5}, dy[] = {1, 5, 12, 16, 12, 5, 8};
    for (int bit = 0; bit < 7; ++bit) {
      const int u = x + d * 16 + dx[bit];
      if (p[(y + dy[bit]) * stride + (pq ? 2 * u + 1 : u)] < 112) mask |= 1u << bit;
    }
    errors += mask != digits[(line + x / 32 + d * 3) % 10];
  }
  HDRSHOT_CHECK(!CVPixelBufferUnlockBaseAddress(image.get(), kCVPixelBufferLock_ReadOnly));
  return errors;
}

enum class Trial { matrix, pressure, hot, late };

void sweep(int height, int rate, bool pq, bool quality, Trial trial) {
  const bool pressure = trial != Trial::matrix;
  const bool hot = trial == Trial::hot || trial == Trial::late;
  const int width = height * 16 / 9;
  auto sink = std::make_shared<Sink>();
  NoFiles files;
  ResolvedRecording mode{};
  mode.selection.local_pixels = {0, 0, width, height};
  mode.target = RecordingTarget::cast;
  mode.cast_settings = RecordingCastSettings{quality ? CastPreference::quality : CastPreference::smooth,
                                             static_cast<CastFrameRate>(rate)};
  mode.format = cast_format(pq ? RecordingRange::hdr : RecordingRange::sdr, *mode.cast_settings);
  Capture capture(RecordingRequest{.attempt={1}, .resolved=mode, .output_directory={}, .cast=sink},
                  [](auto, auto){}, files);
  HDRSHOT_CHECK(capture.configure_cast());
  auto approved = sink->video_plan();
  approved.generation = approved.revision = 2;
  sink->update(approved);
  capture.encoder_plan = sink->video_plan();
  HDRSHOT_CHECK(!make_encoder(mode, Capture::encoded, &capture, &capture.encoder, true));
  struct Cleanup {
    Capture& owner;
    ~Cleanup() { owner.retire_encoder(); }
  } cleanup{capture};
  // Inject the former real-time hint before Prepare for the first three
  // seconds of --pressure only. Both rebuilds use the production defaults.
  const bool inject_realtime = trial == Trial::pressure;
  if (inject_realtime)
    HDRSHOT_CHECK(VTSessionSetProperty(capture.encoder, kVTCompressionPropertyKey_RealTime,
                                      kCFBooleanTrue) == noErr);
  // Negative control for drivers that accept and echo both properties after
  // Prepare but ignore them. Only the initial session uses the old order.
  // Its hot change and subsequent rebuild both use the production path.
  if (trial == Trial::late) {
    HDRSHOT_CHECK(!prepare_encoder(capture.encoder));
    capture.encoder_prepared = true;
  }
  HDRSHOT_CHECK(!capture.configure_encoder());
  const auto target = capture.encoder_plan.target_bps;
  const auto base = RecordingClock::now() + 40ms;
  const int seconds = pressure ? 9 : 3;
  Identity identity;
  int offered = 0;
  int streak = 0;
  std::vector<int> consecutive(seconds);
  for (int tick = 0; tick < 120 * seconds; ++tick) {
    @autoreleasepool {
      if (!pressure && tick < 120 && tick % 60) continue;
      const int second = tick / 120;
      const int step = pressure && second >= 3 && second < 6 ? 4 : 120 / rate;
      if (pressure && tick % step) continue;
      const auto at = base + std::chrono::nanoseconds(tick * 1000000000LL / 120);
      const SourceClock clock(capture.source_time(at));
      const auto previous_encoder = capture.encoder;
      if (hot && tick == 120) sink->update({3, 6666000, 6666000, 60, false, true, 2});
      if (pressure && tick == 360) sink->update({hot ? 4u : 3u, 6666000, 6666000, 30, false, true, 3, true});
      if (pressure && tick == 720) sink->update({hot ? 5u : 4u, target, target, 60, false, true, 4, true});
      HDRSHOT_CHECK(capture.prepare_cast(sink->video_plan()));
      const auto scene = pressure ? (second < 6 && (!hot || second) ? Scene::pressure : Scene::motion) :
          second == 0 ? Scene::still : second == 1 ? Scene::digits : Scene::motion;
      const int id = scene == Scene::still ? 0 : tick;
      // Submit all 120 Hz inputs to the production cadence check. If the
      // wrong slot wins, decoder markers expose it.
      auto pixel = chart(mode, scene, pressure ? (tick % 360) / step : tick / 2, id);
      if (pressure)
        std::this_thread::sleep_until(std::max(at, capture.cast_cadence.due(sink->plan.fps)));
      ++offered;
      const auto previous_reports = sink->reports.size();
      const auto previous_frames = sink->frames.size();
      if (tick == 120 && hot) streak = 0;
      if (pressure && (tick == 360 || tick == 720)) streak = 0;
      HDRSHOT_CHECK(capture.submit({.pixel=tick == 60 && !pressure ?
                                      CVPixelBufferRetain(capture.last_surface.get()) : pixel.release(),
                                    .source=capture.source_time(at),
                                    .cast_refresh=tick == 60 && !pressure},
                                   identity, pressure ? RecordingClock::now() : at));
      if (hot && tick == 120) HDRSHOT_CHECK(capture.encoder == previous_encoder);
      HDRSHOT_CHECK(capture.encoder && !VTCompressionSessionCompleteFrames(capture.encoder, kCMTimeInvalid));
      capture.process_encoded();
      HDRSHOT_CHECK(!capture.failure);
      if (sink->frames.size() > previous_frames) streak = 0;
      for (auto n = previous_reports; n < sink->reports.size(); ++n)
        if (sink->reports[n].status == CastVideoStatus::dropped)
          consecutive[second] = std::max(consecutive[second], ++streak);
    }
  }
  HDRSHOT_CHECK(!sink->frames.empty() && !sink->late && !sink->bad_reports);
  const CastMedia spec{{width, height}, pq ? 10 : 8, 420, pq ? "pq" : "709", false, true, true};
  mac_cast::Decoder decoder(spec);
  std::array<QByteArray, 3> headers;
  int changed = 0;
  std::vector<int> counts(seconds), keys(seconds);
  std::vector<qint64> bits(seconds);
  int drops = 0, applied = 0, glyphs = 0, errors = 0;
  for (const auto& report : sink->reports) {
    if (report.status == CastVideoStatus::dropped) ++drops;
    else {
      HDRSHOT_CHECK(report.status == CastVideoStatus::applied && report.first_pts_us >= 0);
      ++applied;
    }
  }
  for (const auto& packet : sink->frames) {
    @autoreleasepool {
      HDRSHOT_CHECK(packet.capture && packet.capture == packet.plan.admission_revision);
      const int second = int(packet.stamp / 1000000);
      HDRSHOT_CHECK(second >= 0 && second < seconds);
      ++counts[second];
      keys[second] += packet.key;
      bits[second] += packet.bytes.size() * 8;
      const int tick = int((packet.stamp * 120 + 500000) / 1000000);
      if (packet.key) {
        mac_cast::AccessUnit unit;
        HDRSHOT_CHECK(unit.read(packet.bytes, true));
        if (!headers.front().isEmpty() && headers != unit.headers) ++changed;
        headers = std::move(unit.headers);
      }
      const auto image = decoder.decode(packet.stamp, packet.key, packet.bytes);
      if (!image) std::fprintf(stderr, "decode failed at %lld us (rev %llu, headers changed %d times)\n",
                               packet.stamp, static_cast<unsigned long long>(packet.plan.revision), changed);
      HDRSHOT_CHECK(marker(image, pq) == (!pressure && !second ? 0 : tick));
      if (!pressure && second == 1) {
        glyphs += 10;
        errors += missed_digits(image, pq, tick);
      }
      if (packet.key) {
        mac_cast::Decoder late(spec);
        HDRSHOT_CHECK(marker(late.decode(packet.stamp, true, packet.bytes), pq) == (!pressure && !second ? 0 : tick));
      }
    }
  }
  QJsonArray output, bitrate, idrs, runs;
  for (int i = 0; i < seconds; ++i) {
    output.append(counts[i]);
    bitrate.append(bits[i]);
    idrs.append(keys[i]);
    runs.append(consecutive[i]);
  }
  QJsonObject result{{"height", height}, {"fps", rate}, {"pq", pq}, {"quality", quality},
      {"target", int(target)}, {"pressure", pressure}, {"inputs", offered}, {"submitted", qint64(capture.next_submission)},
      {"hot", hot}, {"late_settings", trial == Trial::late}, {"header_changes", changed},
      {"glyphs", glyphs}, {"glyph_errors", errors},
      {"consecutive_drops", runs},
      {"dropped", drops}, {"applied", applied}, {"decoded", output}, {"bits", bitrate}, {"keys", idrs}};
  if (inject_realtime) result.insert("initial_realtime_injected", true);
  std::puts(QJsonDocument(result).toJson(QJsonDocument::Compact).constData());
  std::fflush(stdout);
  HDRSHOT_CHECK(sink->frames.size() + drops == capture.next_submission);
  HDRSHOT_CHECK(applied == (hot ? 4 : pressure ? 3 : 1));
  if (!pressure) {
    HDRSHOT_CHECK(glyphs == rate * 10);
    HDRSHOT_CHECK(counts[0] == 2 && counts[1] == rate && counts[2] == rate && !drops);
    HDRSHOT_CHECK(keys[0] == 2 && keys[1] >= 1 && keys[2] >= 1);
  } else {
    const auto first = bits[0] + bits[1] + bits[2];
    const auto lower = bits[3] + bits[4] + bits[5];
    if (trial == Trial::late)
      HDRSHOT_CHECK(bits[1] > 6666000 && bits[2] > 6666000 && consecutive[1] < 2 && consecutive[2] < 2);
    else if (hot) HDRSHOT_CHECK((bits[1] > 6666000 && bits[2] > 6666000) ||
                                consecutive[1] >= 2 || consecutive[2] >= 2);
    else HDRSHOT_CHECK(first > qint64(3) * target || drops > 0);
    // Drops after a rebuild cannot establish that the initial session was overloaded.
    if (inject_realtime)
      HDRSHOT_CHECK(first > qint64(3) * target || std::max({consecutive[0], consecutive[1], consecutive[2]}) >= 2);
    HDRSHOT_CHECK(lower <= 3 * 6666000);
    for (int i = 3; i < seconds; ++i) {
      const int expected = i < 6 ? 30 : rate;
      HDRSHOT_CHECK(counts[i] > 0 && counts[i] <= expected && keys[i]);
    }
  }
}

}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  @autoreleasepool {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() == 2 && (args[1] == "--matrix" || args[1] == "--pressure" ||
                            args[1] == "--hot-pressure" || args[1] == "--late-pressure")) {
      try {
        if (args[1] == "--matrix") {
          for (int height : {864, 1080, 2160})
            for (auto fps : {30, 60})
              for (bool pq : {false, true})
                for (bool quality : {false, true}) hdrshot::sweep(height, fps, pq, quality, hdrshot::Trial::matrix);
        } else {
          const auto trial = args[1] == "--late-pressure" ? hdrshot::Trial::late :
              args[1] == "--hot-pressure" ? hdrshot::Trial::hot : hdrshot::Trial::pressure;
          for (bool pq : {false, true}) hdrshot::sweep(2160, 60, pq, false, trial);
        }
        return 0;
      } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
      }
    }
    if (args.size() != 6) return 2;
    const auto height = args[1].toInt(), rate = args[2].toInt(), seconds = args[3].toInt();
    if ((height != 1080 && height != 2160) || (rate != 30 && rate != 60) ||
        seconds < 2 || seconds > 60 || (args[4] != "metal" && args[4] != "metal-delay" && args[4] != "direct") ||
        (args[5] != "share" && args[5] != "movie")) return 2;
    try {
      hdrshot::measure(height, rate, seconds, args[4] != "direct", args[5] == "share", args[4] == "metal-delay");
      return 0;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return 1;
    }
  }
}

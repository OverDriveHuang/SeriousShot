#pragma once

// Shared synthetic surfaces and sink for offline Mac test programs.
namespace hdrshot {
namespace {

struct NoFiles final : FileStorePort {
  Result<bool, Error> prepare_directory(const std::string&) override {
    throw std::logic_error("cast must not prepare a directory");
  }
  Result<FileReceipt, Error> write(const WriteFileRequest&) override {
    throw std::logic_error("cast must not write a movie");
  }
};

// In-memory SSC2 receiver for the capture worker. No transport or renderer.
struct Sink final : CastSink {
  std::shared_ptr<CastTrace> observer{};
  std::shared_ptr<CastTrace> trace() const noexcept override { return observer; }
  struct Video { qint64 stamp; bool key; QByteArray bytes; CastVideoPlan plan; std::uint64_t capture{}; };
  std::vector<Video> frames, probes;
  std::vector<RecordingClock::time_point> received;
  std::vector<CastVideoApplied> reports;
  std::vector<qint64> stamps, floors;
  std::vector<std::size_t> offsets;
  std::vector<std::int16_t> pcm;
  std::atomic<unsigned> delivered{};
  unsigned stops{}, late{}, bad_reports{};
  mutable std::mutex mutex;
  CastVideoPlan plan{};
  qint64 last{-1};
  std::uint64_t mix{}, revoked{};
  std::uint8_t mask{};
  bool reject{};
  std::optional<CastVideoPlan> change_before_return;

  bool configure_video(int width, int height, CastPreference preference, CastFrameRate fps) override {
    std::lock_guard lock(mutex);
    if (plan.revision || stops) return false;
    const auto base = std::clamp(std::uint32_t(4000. * std::sqrt(double(width) * height / 2073600.)) * 1000u,
                                 1000000u, 8000000u);
    const auto target = base * (preference == CastPreference::quality ? 2u : 1u);
    plan = {1, target, target, static_cast<int>(fps), false, true, 1};
    return true;
  }
  CastVideoPlan video_plan() const override {
    std::lock_guard lock(mutex);
    return plan;
  }
  void update(CastVideoPlan next) {
    std::lock_guard lock(mutex);
    HDRSHOT_CHECK(next.revision > plan.revision && next.generation >= plan.generation);
    if (!next.suspended && !next.admission_revision)
      next.admission_revision = next.request_idr ? next.revision : plan.admission_revision;
    plan = next;
  }
  bool video(const CastVideoPlan& submitted, std::int64_t stamp, bool key,
             std::span<const std::uint8_t> bytes, std::uint64_t capture) override {
    std::lock_guard lock(mutex);
    if (stops) ++late;
    if (stops || reject || submitted.generation != plan.generation || stamp <= last ||
        (plan.suspended && !plan.probe)) return false;
    last = stamp;
    auto& output = plan.probe ? probes : frames;
    output.push_back({stamp, key, QByteArray(reinterpret_cast<const char*>(bytes.data()),
        static_cast<qsizetype>(bytes.size())), submitted, capture});
    if (submitted.revision == plan.revision && key && capture == plan.admission_revision)
      plan.request_idr = false;
    if (!plan.probe) {
      received.push_back(RecordingClock::now());
      ++delivered;
    }
    if (change_before_return) {
      plan = *change_before_return;
      change_before_return.reset();
    }
    return true;
  }
  void video_applied(const CastVideoApplied& value) override {
    std::lock_guard lock(mutex);
    const auto& output = plan.probe ? probes : frames;
    if (stops || value.revision != plan.revision || value.generation != plan.generation ||
        (value.status == CastVideoStatus::applied && (output.empty() ||
          output.back().plan.revision != value.revision || output.back().stamp != value.first_pts_us)))
      ++bad_reports;
    reports.push_back(value);
  }
  bool revoke_audio(std::uint64_t through) noexcept override {
    std::lock_guard lock(mutex);
    revoked = std::max(revoked, through);
    return !stops;
  }
  void audio_state(std::uint64_t revision, std::int64_t, std::uint8_t enabled) override {
    std::lock_guard lock(mutex);
    if (stops || revision <= revoked || revision <= mix) ++late;
    mix = revision;
    mask = enabled;
  }
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t stamp,
             std::int64_t floor, std::span<const std::int16_t> samples) override {
    std::lock_guard lock(mutex);
    if (stops || plan.suspended || plan.generation != generation ||
        !mask || revision != mix || revision <= revoked || floor < 0 || floor > stamp) ++late;
    stamps.push_back(stamp);
    floors.push_back(floor);
    offsets.push_back(pcm.size());
    pcm.insert(pcm.end(), samples.begin(), samples.end());
  }
  void close() override {
    std::lock_guard lock(mutex);
    ++stops;
  }
};

struct Identity {
  CVPixelBufferRef convert(CVPixelBufferRef image) { return CVPixelBufferRetain(image); }
};

[[maybe_unused]] CVPixelBufferRef synthetic(const ResolvedRecording& mode, int code) {
  CVPixelBufferRef pixel{};
  const auto size = mode.selection.local_pixels;
  HDRSHOT_CHECK(!CVPixelBufferCreate(nullptr, size.width, size.height, output_format(mode),
      (__bridge CFDictionaryRef)surface_attributes(mode), &pixel));
  HDRSHOT_CHECK(!CVPixelBufferLockBaseAddress(pixel, 0));
  for (std::size_t plane = 0; plane < 2; ++plane) {
    auto* data = CVPixelBufferGetBaseAddressOfPlane(pixel, plane);
    auto bytes = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane) * CVPixelBufferGetHeightOfPlane(pixel, plane);
    int value = plane ? 128 : code;
    if (hdr(mode)) std::fill_n(static_cast<std::uint16_t*>(data), bytes / 2, value << 8);
    else std::memset(data, value, bytes);
  }
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  CVBufferSetAttachment(pixel, kCVImageBufferColorPrimariesKey, primaries(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferTransferFunctionKey, transfer(mode), kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pixel, kCVImageBufferYCbCrMatrixKey, matrix(mode), kCVAttachmentMode_ShouldPropagate);
  return pixel;
}

}  // namespace
}  // namespace hdrshot

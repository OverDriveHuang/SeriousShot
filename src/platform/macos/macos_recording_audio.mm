#include "platform/macos/macos_recording_audio.hpp"

#include "application/recording_mix.hpp"

#include <QFile>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <deque>
#include <limits>
#include <mutex>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hdrshot {
namespace {

using namespace std::chrono_literals;
using recording_media::FrameIndex;
using recording_media::Time;
constexpr std::size_t max_packet_frames = 16384;
constexpr unsigned max_channels = 32;

std::optional<Time> native_floor(CMTime original, CMTime received) {
  const auto floor = [](CMTime value) {
    return media_time(CMTimeConvertScale(value, 1000000000, kCMTimeRoundingMethod_RoundTowardNegativeInfinity));
  };
  const auto first = floor(original), acquired = floor(received);
  if (!first || !acquired || *first < 0ns || *acquired < 0ns) return {};
  return std::min(*first, *acquired);
}

std::optional<NativeAudioPacket> read_pcm(AVAudioPCMBuffer* buffer, Time start,
    std::optional<FrameIndex> device_frame, unsigned target_channels) {
  const auto format = buffer.format;
  const auto frames = buffer.frameLength;
  const unsigned channels = format.channelCount;
  const auto rate = format.sampleRate;
  if (frames == 0 || frames > max_packet_frames || channels == 0 || channels > max_channels ||
      !std::isfinite(rate) || rate < 8000 || rate > 384000 || std::floor(rate) != rate)
    return std::nullopt;

  const auto* floats = buffer.floatChannelData;
  const auto* shorts = buffer.int16ChannelData;
  const auto* integers = buffer.int32ChannelData;
  if (!floats && !shorts && !integers) return std::nullopt;

  const auto stride = buffer.stride;
  const auto read = [&](std::size_t frame, unsigned channel) {
    const auto index = frame * stride;
    if (floats) return floats[channel][index];
    if (shorts) return static_cast<float>(shorts[channel][index]) / 32768.0F;
    return static_cast<float>(integers[channel][index]) / 2147483648.0F;
  };

  NativeAudioPacket packet{start, static_cast<unsigned>(rate), device_frame, target_channels, {}};
  packet.interleaved.reserve(static_cast<std::size_t>(frames) * target_channels);
  for (std::size_t frame = 0; frame < frames; ++frame) {
    if (target_channels == 1) {
      double mono = 0;
      for (unsigned channel = 0; channel < channels; ++channel) mono += read(frame, channel);
      packet.interleaved.push_back(static_cast<float>(mono / channels));
    } else {
      packet.interleaved.push_back(read(frame, 0));
      packet.interleaved.push_back(read(frame, channels > 1 ? 1 : 0));
    }
  }
  return packet;
}

}  // namespace

RecordingAudioStatus microphone_authorization() {
  switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
    case AVAuthorizationStatusAuthorized: return RecordingAudioStatus::available;
    case AVAuthorizationStatusNotDetermined: return RecordingAudioStatus::permission_required;
    case AVAuthorizationStatusDenied:
    case AVAuthorizationStatusRestricted: return RecordingAudioStatus::permission_denied;
  }
  return RecordingAudioStatus::unavailable;
}

RecordingAudioSource public_audio_source(recording_media::Source source) {
  return source == recording_media::Source::system
      ? RecordingAudioSource::system : RecordingAudioSource::microphone;
}

std::optional<Time> media_time(CMTime time) {
  if (!CMTIME_IS_NUMERIC(time) || time.epoch != 0) return std::nullopt;
  const auto converted = CMTimeConvertScale(time, 1000000000, kCMTimeRoundingMethod_Default);
  if (!CMTIME_IS_NUMERIC(converted)) return std::nullopt;
  return Time{converted.value};
}

CMTime core_media_time(Time time) { return CMTimeMake(time.count(), 1000000000); }

std::optional<NativeAudioPacket> read_system_audio(CMSampleBufferRef sample, AudioIssue* issue, CMTime received) {
  if (issue) *issue = {"packet_not_ready"};
  if (!sample || !CMSampleBufferDataIsReady(sample)) return std::nullopt;
  const auto original = CMSampleBufferGetPresentationTimeStamp(sample);
  const auto start = media_time(original);
  if (issue) *issue = {start ? "packet_format" : "packet_time"};
  const auto format_description = CMSampleBufferGetFormatDescription(sample);
  if (!start || !format_description ||
      CMFormatDescriptionGetMediaType(format_description) != kCMMediaType_Audio) return std::nullopt;
  const auto* description = CMAudioFormatDescriptionGetStreamBasicDescription(format_description);
  const auto frames = CMSampleBufferGetNumSamples(sample);
  if (!description || description->mFormatID != kAudioFormatLinearPCM ||
      description->mChannelsPerFrame == 0 || description->mChannelsPerFrame > 2 ||
      frames <= 0 || static_cast<std::size_t>(frames) > max_packet_frames) return std::nullopt;
  auto format = [[AVAudioFormat alloc] initWithStreamDescription:description];
  if (!format) return std::nullopt;
  auto buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
                                           frameCapacity:static_cast<AVAudioFrameCount>(frames)];
  if (!buffer) return std::nullopt;
  buffer.frameLength = static_cast<AVAudioFrameCount>(frames);
  const auto status = CMSampleBufferCopyPCMDataIntoAudioBufferList(
      sample, 0, static_cast<std::int32_t>(frames), buffer.mutableAudioBufferList);
  if (status) {
    if (issue) *issue = {.reason = "pcm_copy", .native_code = status};
    return std::nullopt;
  }
  auto packet = read_pcm(buffer, *start, std::nullopt, 2);
  if (packet) packet->capture_floor = native_floor(original, received);
  return packet;
}

std::optional<NativeAudioPacket> read_microphone_audio(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp,
    AudioIssue* issue, CMTime received) {
  if (issue) *issue = {"packet_time"};
  if (!timestamp.hostTimeValid || !timestamp.sampleTimeValid || timestamp.sampleTime < 0)
    return std::nullopt;
  const auto original = CMClockMakeHostTimeFromSystemUnits(timestamp.hostTime);
  const auto start = media_time(original);
  if (issue && start) *issue = {"packet_format"};
  if (!start || timestamp.sampleRate != buffer.format.sampleRate) return std::nullopt;
  auto packet = read_pcm(buffer, *start, static_cast<FrameIndex>(timestamp.sampleTime), 1);
  if (packet) packet->capture_floor = native_floor(original, received);
  return packet;
}

RecordingAudioClock::Update RecordingAudioClock::observe(NativeAudioPacket packet, Delivery delivery,
                                                         std::optional<Time> received) {
  // Do not let an unreadable packet serve even as the following clock anchor.
  if (!packet.channels || packet.channels > max_channels || packet.sample_rate < 8000 ||
      packet.sample_rate > 384000 || packet.first_device_frame.value_or(0) > INT64_MAX ||
      packet.interleaved.empty() || packet.interleaved.size() % packet.channels ||
      packet.interleaved.size() / packet.channels > max_packet_frames || packet.start < 0ns) {
    previous_.reset();
    return {{}, true, {"packet_format"}};
  }
  if (!std::ranges::all_of(packet.interleaved, [](float value) { return std::isfinite(value); })) {
    previous_.reset();
    return {{}, true, {"nonfinite"}};
  }
  if (previous_ && packet.start <= previous_->start) {
    const auto delta = packet.start - previous_->start;
    previous_.reset();
    return {{}, true, {"clock_regression", delta.count()}};
  }
  const FrameIndex count = packet.interleaved.size() / packet.channels;
  const auto frames = std::exchange(previous_frames_, count);
  auto previous = std::exchange(previous_, std::move(packet));
  auto& next = *previous_;
  const auto live_block = [&](Time begin) -> Update {
    const auto first = next.first_device_frame.value_or(0);
    const Time duration{static_cast<Time::rep>(count * 1000000000 / next.sample_rate)};
    if (next.start > Time::max() - duration || begin >= next.start + duration) {
      previous_.reset();
      return {{}, true, {"packet_time"}};
    }
    // The callback already owns all samples. Keep the first-sample anchor
    // and frame count for validation, but release the payload now. Never
    // accumulate rounded durations across packets or re-emit a prior tail.
    const recording_media::Interval interval{begin, next.start + duration};
    const recording_media::DevicePacketTiming timing{{first, first + count, interval}, first};
    recording_media::PcmBlock block{interval, std::move(next.interleaved), timing};
    if (received && *received >= 0ns && next.capture_floor && *next.capture_floor >= 0ns)
      block.capture_floor = std::min({begin, next.start, *received, *next.capture_floor});
    return {std::move(block), false};
  };
  if (!previous) return delivery == Delivery::live ? live_block(next.start) : Update{};
  const auto& prior = *previous;
  if (next.channels != prior.channels || next.sample_rate != prior.sample_rate)
    return {{}, true, {"packet_format"}};
  const auto first = prior.first_device_frame.value_or(0);
  if (frames > std::numeric_limits<FrameIndex>::max() - first ||
      next.first_device_frame.has_value() != prior.first_device_frame.has_value())
    return {{}, true, {"device_position"}};
  if (next.first_device_frame && *next.first_device_frame != first + frames) {
    const auto step = static_cast<std::int64_t>(*next.first_device_frame) - static_cast<std::int64_t>(first);
    if (step <= 0) previous_.reset();
    return {{}, true, {"device_position", step, frames}};
  }

  const auto span = next.start - prior.start;
  const auto nominal = Time{static_cast<Time::rep>(frames * 1000000000 / prior.sample_rate)};
  // SCK has no device position. A clock step larger than one native sample
  // period cannot prove that its entire interpacket interval was delivered.
  // The microphone additionally requires a continuous device sample counter.
  const auto tolerance = prior.first_device_frame
      ? std::min(2ms + 0ns, nominal / 20)
      : Time{1000000000 / prior.sample_rate + 1};
  if (std::chrono::abs(span - nominal) > tolerance)
    return {{}, true, {"clock_delta", span.count(), nominal.count(), tolerance.count()}};
  if (delivery == Delivery::live) return live_block(prior.start + nominal);
  const recording_media::Interval interval{prior.start, next.start};
  const recording_media::DevicePacketTiming timing{{first, first + frames, interval}, first};
  return {recording_media::PcmBlock{interval, std::move(previous->interleaved), timing}, false};
}

std::optional<Time> RecordingAudioClock::last_anchor() const {
  return previous_ ? std::optional{previous_->start} : std::nullopt;
}

RecordingPcmSpool::~RecordingPcmSpool() { close(); }

void RecordingPcmSpool::close() {
  if (file_) std::fclose(std::exchange(file_, nullptr));
  native_error_.reset();
  written_ = read_ = 0;
  channels_.clear();
  rebuild_mix_ = false;
}

bool RecordingPcmSpool::open(const QString& movie_path, std::span<const recording_media::Track> tracks) {
  native_error_.reset();
  std::size_t width = 0;
  if (file_ || tracks.empty()) return false;
  for (const auto& track : tracks) {
    if (track.channels != 1 && track.channels != 2) return false;
    width += track.channels;
  }
  if (width > 5) return false;
  auto pattern = QFile::encodeName(movie_path + QStringLiteral(".pcm-XXXXXX"));
  const int fd = mkostemp(pattern.data(), O_CLOEXEC);
  if (fd < 0) {
    native_error_ = errno;
    return false;
  }
  // Even a killed recording process leaves no named PCM file in this directory.
  if (unlink(pattern.constData()) != 0) {
    native_error_ = errno;
    ::close(fd);
    return false;
  }
  file_ = fdopen(fd, "w+b");
  if (!file_) {
    native_error_ = errno;
    ::close(fd);
    return false;
  }
  // An incomplete write must not leave buffered bytes to be retried by
  // rewind, and a second read must observe an actual truncation.
  if (std::setvbuf(file_, nullptr, _IONBF, 0) != 0) {
    std::fclose(std::exchange(file_, nullptr));
    return false;
  }
  for (const auto& track : tracks) channels_.push_back(track.channels);
  using recording_media::TrackKind;
  rebuild_mix_ = tracks.size() == 3 &&
      tracks[0].kind == TrackKind::mix && tracks[0].channels == 2 &&
      tracks[1].kind == TrackKind::system && tracks[1].channels == 2 &&
      tracks[2].kind == TrackKind::microphone && tracks[2].channels == 1;
  return true;
}

bool RecordingPcmSpool::append(const recording_media::Batch& batch) {
  native_error_.reset();
  if (!file_ || batch.first_frame != written_ || batch.interleaved.size() != channels_.size()) return false;
  std::array<float, 5 * 1024> ordered;
  if (batch.frame_count == 0 || batch.frame_count > 1024) return false;
  for (std::size_t track = 0; track < channels_.size(); ++track)
    if (batch.interleaved[track].size() != batch.frame_count * channels_[track]) return false;
  // Keep the complete writer layout in memory, but omit the derived stereo pair on disk.
  const std::size_t first_track = rebuild_mix_ ? 1 : 0;
  std::size_t size = 0;
  for (std::size_t frame = 0; frame < batch.frame_count; ++frame) {
    for (std::size_t track = first_track; track < channels_.size(); ++track) {
      const auto channels = channels_[track];
      for (unsigned channel = 0; channel < channels; ++channel)
        ordered[size++] = batch.interleaved[track][frame * channels + channel];
    }
  }
  return write_frames(std::span{ordered}.first(size), batch.frame_count);
}

bool RecordingPcmSpool::write_frames(std::span<const float> samples, std::size_t frames) {
  native_error_.reset();
  errno = 0;
  if (std::fwrite(samples.data(), sizeof(float), samples.size(), file_) != samples.size() ||
      std::fflush(file_) != 0) {
    if (errno) native_error_ = errno;
    return false;
  }
  written_ += frames;
  return true;
}

bool RecordingPcmSpool::rewind() {
  native_error_.reset();
  if (!file_) return false;
  std::clearerr(file_);
  if (std::fseek(file_, 0, SEEK_SET) != 0) {
    native_error_ = errno;
    return false;
  }
  read_ = 0;
  return true;
}

bool RecordingPcmSpool::read_frames(std::span<float> samples, std::size_t frames) {
  native_error_.reset();
  if (!file_ || frames > written_ - read_) return false;
  errno = 0;
  if (std::fread(samples.data(), sizeof(float), samples.size(), file_) != samples.size()) {
    if (errno && std::ferror(file_)) native_error_ = errno;
    return false;
  }
  read_ += frames;
  return true;
}

std::optional<recording_media::Batch> RecordingPcmSpool::read(std::size_t frames) {
  native_error_.reset();
  if (!file_ || frames == 0 || frames > 1024 || frames > written_ - read_) return std::nullopt;
  recording_media::Batch batch{read_, frames, {}, std::vector<std::vector<float>>(channels_.size())};
  for (std::size_t track = 0; track < channels_.size(); ++track)
    batch.interleaved[track].resize(frames * channels_[track]);

  const std::size_t first_track = rebuild_mix_ ? 1 : 0;
  unsigned width = 0;
  for (std::size_t track = first_track; track < channels_.size(); ++track) width += channels_[track];
  std::array<float, 5 * 1024> ordered;
  const auto size = width * frames;
  if (!read_frames(std::span{ordered}.first(size), frames)) return std::nullopt;
  std::size_t offset = 0;
  for (std::size_t frame = 0; frame < frames; ++frame) {
    for (std::size_t track = first_track; track < channels_.size(); ++track) {
      const auto channels = channels_[track];
      for (unsigned channel = 0; channel < channels; ++channel)
        batch.interleaved[track][frame * channels + channel] = ordered[offset++];
    }
    if (rebuild_mix_) {
      const auto& system = batch.interleaved[1];
      const auto mixed = recording_media::detail::mix(
          {system[2 * frame], system[2 * frame + 1]}, batch.interleaved[2][frame]);
      batch.interleaved[0][2 * frame] = mixed[0];
      batch.interleaved[0][2 * frame + 1] = mixed[1];
    }
  }
  return batch;
}

namespace {

constexpr std::size_t max_pending_pcm = 48;
constexpr auto pcm_timeout = 8s;

RecordingInterruption pcm_problem(std::optional<RecordingAudioSource> source, const char* operation,
                                  std::optional<int> native = {}, bool stalled = false,
                                  std::source_location location = std::source_location::current()) {
  const auto code = stalled ? ErrorCode::capture_failed :
      native == ENOSPC ? ErrorCode::storage_full : ErrorCode::path_not_writable;
  Error error{code, "MacRecording", Retryability::after_user_action,
      {{"reason", stalled ? "recording_media_stalled" : "recording_audio_finalize"},
       {"operation", operation}}, location};
  if (native) {
    error.safe_context["nativeDomain"] = "POSIX";
    error.safe_context["nativeCode"] = std::to_string(*native);
  }
  return {source, std::move(error)};
}

RecordingAudioSource source_for(std::size_t i) {
  return i == 0 ? RecordingAudioSource::system : RecordingAudioSource::microphone;
}

}  // namespace

struct RecordingAudioStore::State {
  explicit State(const QString& movie_path) : path(movie_path) {}
  struct Span { FrameIndex first, end; };
  struct Work {
    FrameIndex first, end;
    std::array<std::vector<float>, 2> samples;
  };
  struct Lane {
    std::vector<Span> spans;
    std::size_t cursor{};

    void record(FrameIndex first, FrameIndex end) {
      if (!spans.empty() && spans.back().end == first) spans.back().end = end;
      else spans.push_back({first, end});
    }

    FrameIndex prefix(FrameIndex physical, FrameIndex committed) const {
      for (const auto& span : spans) {
        const auto length = span.end - span.first;
        if (physical < length) return std::min(committed, span.first + physical);
        physical -= length;
      }
      return committed;
    }
  };

  const QString path;
  dispatch_queue_t queue = dispatch_queue_create("dev.hdrshot.recording.pcm", DISPATCH_QUEUE_SERIAL);
  dispatch_group_t pending = dispatch_group_create();
  std::mutex mutex;
  // First frame of each outstanding batch, including the in-flight write.
  // All gaps between them were explicitly proved silent by the producer.
  std::deque<FrameIndex> starts;
  RecordingClock::time_point progress{};
  FrameIndex submitted{}, committed{};
  std::optional<RecordingAudioSource> writing;
  std::optional<RecordingInterruption> fault;
  bool sealed{};
  // Owned by the disk queue until drain() transfers to the finalizer.
  std::array<Lane, 2> lanes;
  recording_media::Selection used{};
  FrameIndex read{};

  bool healthy(RecordingClock::time_point now = RecordingClock::now()) {
    if (!fault && !starts.empty() && now - progress >= pcm_timeout)
      fault = pcm_problem(writing, "pcm_write", {}, true);
    return !fault;
  }

  std::optional<RecordingInterruption> write(std::array<RecordingPcmSpool, 2>& files,
                                              const Work& batch) {
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (batch.samples[i].empty()) continue;
      {
        std::lock_guard lock(mutex);
        if (!healthy()) return {};
        writing = source_for(i);
      }
      auto& file = files[i];
      if (!file.frames() && !file.open(path, recording_media::tracks_for({i == 0, i == 1})))
        return pcm_problem(source_for(i), "pcm_open", file.native_error());
      if (!file.write_frames(batch.samples[i], batch.end - batch.first))
        return pcm_problem(source_for(i), "pcm_write", file.native_error());
    }
    // A complete first lane of a failed pair must not become visible.
    for (std::size_t i = 0; i < files.size(); ++i) {
      if (!batch.samples[i].empty()) lanes[i].record(batch.first, batch.end);
    }
    return {};
  }

  void commit(std::array<RecordingPcmSpool, 2>& files, const Work& batch) {
    auto issue = write(files, batch);
    std::lock_guard lock(mutex);
    if (issue && !fault) fault = std::move(issue);
    if (!healthy()) return;
    writing.reset();
    starts.pop_front();
    committed = starts.empty() ? submitted : starts.front();
    progress = RecordingClock::now();
  }

  void read_failure(std::size_t i, FrameIndex prefix, const char* operation, std::optional<int> native) {
    std::lock_guard lock(mutex);
    committed = std::min(committed, prefix);
    if (!fault) fault = pcm_problem(source_for(i), operation, native);
  }
};

RecordingAudioStore::RecordingAudioStore() = default;
RecordingAudioStore::~RecordingAudioStore() { close(); }

bool RecordingAudioStore::open(const QString& movie_path) {
  if (state_ || movie_path.isEmpty()) return false;
  state_ = std::make_unique<State>(movie_path);
  return true;
}

bool RecordingAudioStore::writable() const {
  if (!state_) return false;
  std::lock_guard lock(state_->mutex);
  return !state_->sealed && state_->healthy() && state_->starts.size() < max_pending_pcm;
}

bool RecordingAudioStore::advance_silence(FrameIndex through) {
  if (!state_ || through > INT64_MAX) return false;
  std::lock_guard lock(state_->mutex);
  if (state_->sealed || !state_->healthy() || through < state_->submitted) return false;
  state_->submitted = through;
  if (state_->starts.empty()) state_->committed = through;
  return true;
}

bool RecordingAudioStore::append(recording_media::Batch&& batch) {
  if (!state_ || batch.frame_count == 0 || batch.frame_count > 1024 ||
      batch.first_frame > INT64_MAX - batch.frame_count || batch.active_mask > 3 ||
      batch.interleaved.size() != 3) return false;
  for (std::size_t i = 0; i < files_.size(); ++i) {
    if (!(batch.active_mask & (1u << i))) continue;
    const auto& data = batch.interleaved[i + 1];
    if (data.size() != batch.frame_count * (2 - i) ||
        !std::ranges::all_of(data, [](float x) { return std::isfinite(x); })) return false;
  }
  auto* state = state_.get();
  {
    std::lock_guard lock(state->mutex);
    if (state->sealed || !state->healthy() || state->starts.size() >= max_pending_pcm ||
        batch.first_frame != state->submitted) return false;
    state->submitted += batch.frame_count;
    if (!batch.active_mask) {
      if (state->starts.empty()) state->committed = state->submitted;
      return true;
    }
    if (state->starts.empty()) state->progress = RecordingClock::now();
    state->starts.push_back(batch.first_frame);
  }
  // Only independent source lanes travel to disk. Do not keep a second
  // version of the mix or diagnostic payloads behind a blocked writer.
  auto work = std::make_shared<State::Work>();
  work->first = batch.first_frame;
  work->end = batch.first_frame + batch.frame_count;
  for (std::size_t i = 0; i < files_.size(); ++i) {
    if (batch.active_mask & (1u << i)) work->samples[i] = std::move(batch.interleaved[i + 1]);
  }
  auto* files = &files_;
  dispatch_group_async(state->pending, state->queue, ^{
    @autoreleasepool { state->commit(*files, *work); }
  });
  return true;
}

FrameIndex RecordingAudioStore::submitted() const {
  if (!state_) return 0;
  std::lock_guard lock(state_->mutex);
  return state_->submitted;
}

FrameIndex RecordingAudioStore::frames() const {
  if (!state_) return 0;
  std::lock_guard lock(state_->mutex);
  return state_->committed;
}

std::optional<RecordingInterruption> RecordingAudioStore::failure(RecordingClock::time_point now) const {
  if (!state_) return {};
  std::lock_guard lock(state_->mutex);
  state_->healthy(now);
  return state_->fault;
}

bool RecordingAudioStore::drain() {
  if (!state_) return false;
  {
    std::lock_guard lock(state_->mutex);
    state_->sealed = true;
  }
  // A timed-out kernel write still owns its handles. Freeze its prefix but
  // do not close or read those handles until the operation has retired.
  while (dispatch_group_wait(state_->pending, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC))) {
    if (failure()) {
      dispatch_group_wait(state_->pending, DISPATCH_TIME_FOREVER);
      break;
    }
  }
  return !failure();
}

bool RecordingAudioStore::rewind(recording_media::Selection used) {
  if (!state_ || !state_->sealed || (!used.system && !used.microphone)) return false;
  state_->read = 0;
  state_->used = {};
  for (std::size_t i = 0; i < files_.size(); ++i) {
    auto& lane = state_->lanes[i];
    lane.cursor = 0;
    if (lane.spans.empty() || !(i == 0 ? used.system : used.microphone)) continue;
    auto& file = files_[i];
    struct stat info{};
    if (fstat(fileno(file.file_), &info) != 0) {
      state_->read_failure(i, lane.spans.front().first, "pcm_stat", errno);
      return false;
    }
    const auto physical = static_cast<FrameIndex>(info.st_size) / ((2 - i) * sizeof(float));
    const auto prefix = lane.prefix(physical, frames());
    if (prefix < frames()) state_->read_failure(i, prefix, "pcm_short", {});
    if (!file.rewind()) {
      state_->read_failure(i, lane.spans.front().first, "pcm_rewind", file.native_error());
      return false;
    }
  }
  state_->used = used;
  return true;
}

std::optional<recording_media::Batch> RecordingAudioStore::read(std::size_t count) {
  if (!state_ || !state_->sealed || count == 0 || count > 1024 ||
      state_->read + count > frames()) return {};
  const auto used = state_->used;
  if (!used.system && !used.microphone) return {};
  const bool both = used.system && used.microphone;
  const auto first = state_->read;
  const auto end = first + count;
  recording_media::Batch batch{first, count, {}, {}};
  if (both) batch.interleaved.emplace_back(count * 2);
  for (std::size_t i = 0; i < files_.size(); ++i) {
    if (!(i == 0 ? used.system : used.microphone)) continue;
    const auto channels = 2 - i;
    auto& output = batch.interleaved.emplace_back(count * channels, 0.0F);
    auto& lane = state_->lanes[i];
    while (lane.cursor < lane.spans.size()) {
      const auto span = lane.spans[lane.cursor];
      if (span.first >= end) break;
      const auto begin = std::max(span.first, first);
      const auto length = std::min(end, span.end) - begin;
      auto samples = std::span{output}.subspan((begin - first) * channels, length * channels);
      if (!files_[i].read_frames(samples, length)) {
        state_->read_failure(i, begin, "pcm_read", files_[i].native_error());
        state_->used = {};
        return {};
      }
      if (span.end > end) break;
      ++lane.cursor;
    }
  }
  if (both) {
    const auto& system = batch.interleaved[1];
    const auto& microphone = batch.interleaved[2];
    for (std::size_t i = 0; i < count; ++i) {
      const auto mixed = recording_media::detail::mix({system[2 * i], system[2 * i + 1]}, microphone[i]);
      batch.interleaved[0][2 * i] = mixed[0];
      batch.interleaved[0][2 * i + 1] = mixed[1];
    }
  }
  state_->read = end;
  return batch;
}

void RecordingAudioStore::close() {
  if (!state_) return;
  drain();
  for (auto& file : files_) file.close();
  state_.reset();
}

}  // namespace hdrshot

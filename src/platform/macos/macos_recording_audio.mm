#include "platform/macos/macos_recording_audio.hpp"

#include "application/recording_mix.hpp"

#include <QFile>

#include <algorithm>
#include <cmath>
#include <limits>
#include <fcntl.h>
#include <unistd.h>

namespace hdrshot {
namespace {

using namespace std::chrono_literals;
using recording_media::FrameIndex;
using recording_media::Time;
constexpr std::size_t max_packet_frames = 16384;
constexpr unsigned max_channels = 32;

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

std::optional<NativeAudioPacket> read_system_audio(CMSampleBufferRef sample, AudioIssue* issue) {
  if (issue) *issue = {"packet_not_ready"};
  if (!sample || !CMSampleBufferDataIsReady(sample)) return std::nullopt;
  const auto start = media_time(CMSampleBufferGetPresentationTimeStamp(sample));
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
  return read_pcm(buffer, *start, std::nullopt, 2);
}

std::optional<NativeAudioPacket> read_microphone_audio(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp,
                                                       AudioIssue* issue) {
  if (issue) *issue = {"packet_time"};
  if (!timestamp.hostTimeValid || !timestamp.sampleTimeValid || timestamp.sampleTime < 0)
    return std::nullopt;
  const auto start = media_time(CMClockMakeHostTimeFromSystemUnits(timestamp.hostTime));
  if (issue && start) *issue = {"packet_format"};
  if (!start || timestamp.sampleRate != buffer.format.sampleRate) return std::nullopt;
  return read_pcm(buffer, *start, static_cast<FrameIndex>(timestamp.sampleTime), 1);
}

RecordingAudioClock::Update RecordingAudioClock::observe(NativeAudioPacket packet) {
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
  auto previous = std::exchange(previous_, std::move(packet));
  if (!previous) return {};
  const auto& next = *previous_;
  const auto& prior = *previous;
  if (next.channels != prior.channels || next.sample_rate != prior.sample_rate)
    return {{}, true, {"packet_format"}};
  const FrameIndex frames = prior.interleaved.size() / prior.channels;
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
  written_ = read_ = 0;
  channels_.clear();
  rebuild_mix_ = false;
}

bool RecordingPcmSpool::open(const QString& movie_path, std::span<const recording_media::Track> tracks) {
  std::size_t width = 0;
  if (file_ || tracks.empty()) return false;
  for (const auto& track : tracks) {
    if (track.channels != 1 && track.channels != 2) return false;
    width += track.channels;
  }
  if (width > 5) return false;
  auto pattern = QFile::encodeName(movie_path + QStringLiteral(".pcm-XXXXXX"));
  const int fd = mkstemp(pattern.data());
  if (fd < 0) return false;
  // Even a killed recording process leaves no named PCM file in this directory.
  if (unlink(pattern.constData()) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
    ::close(fd);
    return false;
  }
  file_ = fdopen(fd, "w+b");
  if (!file_) {
    ::close(fd);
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
  if (std::fwrite(ordered.data(), sizeof(float), size, file_) != size || std::fflush(file_) != 0)
    return false;
  written_ += batch.frame_count;
  return true;
}

bool RecordingPcmSpool::rewind() {
  if (!file_ || std::fseek(file_, 0, SEEK_SET) != 0) return false;
  read_ = 0;
  return true;
}

std::optional<recording_media::Batch> RecordingPcmSpool::read(std::size_t frames) {
  if (!file_ || frames == 0 || frames > 1024 || frames > written_ - read_) return std::nullopt;
  recording_media::Batch batch{read_, frames, {}, std::vector<std::vector<float>>(channels_.size())};
  for (std::size_t track = 0; track < channels_.size(); ++track)
    batch.interleaved[track].resize(frames * channels_[track]);

  const std::size_t first_track = rebuild_mix_ ? 1 : 0;
  unsigned width = 0;
  for (std::size_t track = first_track; track < channels_.size(); ++track) width += channels_[track];
  std::array<float, 5 * 1024> ordered;
  const auto size = width * frames;
  if (std::fread(ordered.data(), sizeof(float), size, file_) != size) return std::nullopt;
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
  read_ += frames;
  return batch;
}

}  // namespace hdrshot

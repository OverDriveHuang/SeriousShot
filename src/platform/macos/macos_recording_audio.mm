#include "platform/macos/macos_recording_audio.hpp"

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

std::optional<NativeAudioPacket> read_system_audio(CMSampleBufferRef sample) {
  if (!sample || !CMSampleBufferDataIsReady(sample)) return std::nullopt;
  const auto start = media_time(CMSampleBufferGetPresentationTimeStamp(sample));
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
  if (CMSampleBufferCopyPCMDataIntoAudioBufferList(sample, 0, static_cast<std::int32_t>(frames),
                                                   buffer.mutableAudioBufferList)) return std::nullopt;
  return read_pcm(buffer, *start, std::nullopt, 2);
}

std::optional<NativeAudioPacket> read_microphone_audio(AVAudioPCMBuffer* buffer, AVAudioTime* timestamp) {
  if (!timestamp.hostTimeValid || !timestamp.sampleTimeValid || timestamp.sampleTime < 0)
    return std::nullopt;
  const auto start = media_time(CMClockMakeHostTimeFromSystemUnits(timestamp.hostTime));
  if (!start || timestamp.sampleRate != buffer.format.sampleRate) return std::nullopt;
  return read_pcm(buffer, *start, static_cast<FrameIndex>(timestamp.sampleTime), 1);
}

RecordingAudioClock::Update RecordingAudioClock::observe(NativeAudioPacket packet) {
  auto previous = std::exchange(previous_, std::move(packet));
  if (!previous) return {};
  const auto& next = *previous_;
  const auto& prior = *previous;
  if (prior.channels == 0 || prior.sample_rate == 0 || prior.interleaved.empty() ||
      prior.interleaved.size() % prior.channels != 0 || next.channels != prior.channels ||
      next.sample_rate != prior.sample_rate) return {{}, true};
  const FrameIndex frames = prior.interleaved.size() / prior.channels;
  const auto first = prior.first_device_frame.value_or(0);
  if (frames > std::numeric_limits<FrameIndex>::max() - first || next.start <= prior.start ||
      next.first_device_frame.has_value() != prior.first_device_frame.has_value() ||
      next.first_device_frame.value_or(first + frames) != first + frames) return {{}, true};

  const auto span = next.start - prior.start;
  const auto nominal = Time{static_cast<Time::rep>(frames * 1000000000 / prior.sample_rate)};
  // SCK has no device position. A clock step larger than one native sample
  // period cannot prove that its entire interpacket interval was delivered.
  // The microphone additionally requires a continuous device sample counter.
  const auto tolerance = prior.first_device_frame
      ? std::min(2ms + 0ns, nominal / 20)
      : Time{1000000000 / prior.sample_rate + 1};
  if (std::chrono::abs(span - nominal) > tolerance) return {{}, true};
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
  return true;
}

bool RecordingPcmSpool::append(const recording_media::Batch& batch) {
  if (!file_ || batch.first_frame != written_ || batch.interleaved.size() != channels_.size()) return false;
  std::array<float, 5 * 1024> ordered;
  if (batch.frame_count == 0 || batch.frame_count > 1024) return false;
  for (std::size_t track = 0; track < channels_.size(); ++track)
    if (batch.interleaved[track].size() != batch.frame_count * channels_[track]) return false;
  std::size_t size = 0;
  for (std::size_t frame = 0; frame < batch.frame_count; ++frame) {
    for (std::size_t track = 0; track < channels_.size(); ++track) {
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

  unsigned width = 0;
  for (const auto channels : channels_) width += channels;
  std::array<float, 5 * 1024> ordered;
  const auto size = width * frames;
  if (std::fread(ordered.data(), sizeof(float), size, file_) != size) return std::nullopt;
  std::size_t offset = 0;
  for (std::size_t frame = 0; frame < frames; ++frame) {
    for (std::size_t track = 0; track < channels_.size(); ++track) {
      const auto channels = channels_[track];
      for (unsigned channel = 0; channel < channels; ++channel)
        batch.interleaved[track][frame * channels + channel] = ordered[offset++];
    }
  }
  read_ += frames;
  return batch;
}

}  // namespace hdrshot

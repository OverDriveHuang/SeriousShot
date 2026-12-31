#pragma once

// Test-only parent of a CastQueue. No socket, display, or physical input.
// The supervisor adds the private session binding. This process sees only
// test settings, rate plans and acknowledgement records, never invitations.
#include "platform/qt/cast_transport.hpp"
#include "platform/windows/windows_cast_mix.hpp"
#include "platform/windows/windows_cast_sender.hpp"

#include <QJsonDocument>
#include <QtEndian>
#include <windows.h>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace hdrshot {

struct CastTransportTestAccess {
  using Clock = std::chrono::steady_clock;
  static auto prepare(CastQueue& warmup, CastQueue& live, const CastMedia& media) {
    // Only the local preflight has an IDR before admission. Transfer its
    // unused mapping, never the queue, media, plan counters or timestamps.
    warmup.prepare_gate();
    auto options = warmup.host_options(media).value_or(QJsonObject{});
    if (!options.isEmpty()) {
      auto plan = options["plan"].toObject();
      plan["request_idr"] = live.video_plan().request_idr;
      options["plan"] = plan;
      live.gate_ = std::move(warmup.gate_);
      live.gate_ready_ = true;
    }
    warmup.close();
    return options;
  }
  static bool input(CastQueue& queue, const QJsonObject& message) {
    const auto op = message["op"].toString();
    if (op == "video_plan") return queue.change_plan(message);
    if (op != "audio_ack" && op != "sealed") return false;
    queue.acknowledge(message, Clock::now());
    return true;
  }
  static auto controls(CastQueue& queue) { return queue.controls(Clock::now()); }
};

namespace windows_cast::test_source {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

inline void require(bool valid) {
  if (!valid) throw std::runtime_error("Invalid synthetic SSC2 feed");
}

inline void write_record(QByteArray data) {
  quint32 size = qToBigEndian(static_cast<quint32>(data.size()));
  data.prepend(reinterpret_cast<const char*>(&size), 4);
  DWORD n{};
  require(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), data.constData(), DWORD(data.size()), &n, nullptr)
          && n == DWORD(data.size()));
}

inline void send_control(const QJsonObject& object) {
  write_record(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

class Source {
 public:
  explicit Source(bool dynamic) : dynamic_(dynamic) {
    require(timeline_.start(0ns));
    require(bool(timer_));
  }

  std::shared_ptr<CastQueue> queue = std::make_shared<CastQueue>();

  // Discard the bootstrap IDR locally. Only start the two-second mix ACK
  // window once the relay confirms that its worker is ready.
  void start(Sender& sender, CastQueue& warmup, const CastMedia& media) {
    const auto options = CastTransportTestAccess::prepare(warmup, *queue, media);
    require(!options.isEmpty() && !sender.first_idr_at());
    send_control(options);
    const auto deadline = Clock::now() + 190s;
    while (!armed_) {
      read_controls();
      require(!stopped_ && Clock::now() < deadline);
      if (!armed_) wait(2ms);
    }
    if (!dynamic_) sender.audio_state(1, 0, 1);
    while (!begun_) {
      pump(false);
      require(!stopped_ && Clock::now() < deadline);
      if (!begun_) wait(2ms);
    }
  }

  // Both media tracks use one 300 Hz source clock. Decode/transport
  // acknowledgements are processed even when the current plan is suspended.
  template<class EmitVideo>
  void play(Sender& sender, int fps, int seconds, EmitVideo video) {
    int skipped{};
    // D may have requested a new source generation with the join. The
    // first real frame is encoded now, with that plan, at PTS zero.
    const auto startup = Clock::now() + 30s;
    for (;;) {
      pump(false);
      const auto plan = queue->video_plan();
      if (!plan.suspended && plan.admission_revision) break;
      // A bandwidth veto may precede the very first live picture. Report
      // suspension without advancing either media clock or exposing PCM.
      require(!plan.probe && Clock::now() < startup);
      if (plan.suspended && reported_pause_ != plan.revision) {
        video(0);
        reported_pause_ = plan.revision;
      }
      wait(2ms);
    }
    video(0);
    require(sender.first_idr_at().has_value());
    start_ = Clock::now();
    pump(true);
    for (int tick = 0; tick < seconds * 300; ++tick) {
      const auto pts = std::chrono::nanoseconds(std::int64_t(tick) * 1000000000 / 300);
      const auto due = start_ + pts;
      pump(true);
      if (const auto now = Clock::now(); now < due) wait(due - now);
      require(!stopped_);
      if (tick && tick % (300 / fps) == 0) {
        const auto index = tick / (300 / fps);
        if (dynamic_ && Clock::now() >= due + 1s / double(fps)) ++skipped;
        else video(index);
      }
      if (tick % 3 == 0) feed(sender, tick / 3);
      pump(true);
    }
    // A pending final mix must receive its exact ACK before completion.
    const auto end = Clock::now() + 250ms;
    do {
      pump(true);
      wait(2ms);
    } while (Clock::now() < end && !stopped_);
    complete_ = true;
    send_control({{"op", "complete"}, {"skipped", skipped}});
    const auto until = Clock::now() + 10s;
    while (!stopped_) {
      read_controls();
      require(Clock::now() < until);
      if (!stopped_) wait(2ms);
    }
    queue->close();
  }

 private:
  void wait(Clock::duration delay) {
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<LONGLONG>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count() / 100);
    require(SetWaitableTimer(timer_.get(), &due, 0, nullptr, nullptr, FALSE) &&
            WaitForSingleObject(timer_.get(), 1000) == WAIT_OBJECT_0);
  }

  void read_controls() {
    const auto in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD available{};
    require(PeekNamedPipe(in, nullptr, 0, nullptr, &available, nullptr) && available <= 65536);
    while (available) {
      char part[4096];
      DWORD got{};
      require(ReadFile(in, part, std::min<DWORD>(available, sizeof(part)), &got, nullptr) && got);
      buffer_.append(part, got);
      available -= got;
      while (buffer_.size() >= 4) {
        const auto size = qFromBigEndian<quint32>(buffer_.constData());
        require(size && size <= 4096);
        if (buffer_.size() < size + 4) break;
        const auto msg = QJsonDocument::fromJson(buffer_.mid(4, size)).object();
        buffer_.remove(0, size + 4);
        if (msg["op"] == "arm" && !armed_) armed_ = true;
        else if (msg["op"] == "begin" && armed_ && !begun_) begun_ = true;
        else if (msg["op"] == "seal_source" && complete_ && !sealed_) {
          queue->close();
          sealed_ = true;
          send_control({{"op", "source_closed"}});
        } else if (msg["op"] == "stop") {
          stopped_ = true;
          queue->close();
          return;
        } else require(armed_ && !sealed_ && CastTransportTestAccess::input(*queue, msg));
      }
    }
  }

  void pump(bool media) {
    read_controls();
    require(!queue->closed());
    for (const auto& message : CastTransportTestAccess::controls(*queue)) send_control(message);
    if (media) {
      for (auto data = queue->take_local(); !data.isEmpty(); data = queue->take_local()) {
        require(data.front() == 'i' || data.front() == 'v' || data.front() == 'a');
        write_record(std::move(data));
      }
    }
  }

  void feed(Sender& sender, int block) {
    using namespace recording_media;
    if (!dynamic_) {
      std::array<std::int16_t, 960> pcm{};
      if (block % 50 == 0)
        for (int n = 0; n < 480; ++n) {
          pcm[2 * n] = 1200;
          pcm[2 * n + 1] = -1200;
        }
      sender.audio(sender.source_generation(), 1, block * 10000, block * 10000, pcm);
      return;
    }

    const auto begin = block * 10ms, end = begin + 10ms;
    const std::uint8_t mask = block < 100 ? 0 : block < 300 ? 2 : block < 500 ? 3 :
                              block < 700 ? 1 : block < 900 ? 0 : 3;
    if (mask != mask_) {
      mix_.revoke(sender);
      for (int i = 0; i < 2; ++i) {
        if (!((mask ^ mask_) & (1 << i))) continue;
        const auto source = i ? recording_media::Source::microphone : recording_media::Source::system;
        if (mask & (1 << i)) {
          ids_[i] = ++next_;
          require(audio_.activate(1, source, ids_[i], begin));
        } else {
          require(audio_.close(1, source, ids_[i], begin));
          ids_[i] = 0;
        }
      }
      mask_ = mask;
      mix_.update(sender, mask, ids_, begin);
    }
    for (int i = 0; i < 2; ++i) {
      if (!ids_[i]) continue;
      const auto source = i ? recording_media::Source::microphone : recording_media::Source::system;
      PcmBlock data{{begin, end}, {}, {}, ids_[i], begin};
      data.interleaved.reserve(960);
      for (int sample = 0; sample < 480; ++sample) {
        const auto phase = (block % 100 * 480 + sample) * (i ? 880. : 440.) / 48000.;
        const auto value = block % 100 < 10 ? 0.f : float(.125 * std::sin(2 * std::numbers::pi * phase));
        data.interleaved.push_back(value);
        if (!i) data.interleaved.push_back(value);
      }
      require(audio_.push(1, source, timeline_, std::move(data)) == PushResult::accepted);
      require(audio_.settle(1, source, end, ids_[i]));
    }
    const auto token = mix_.freeze(sender);
    const auto cursor = audio_.advance_silent_through(timeline_, end);
    if (!mask) return require(cursor == (block + 1) * 480ULL);
    auto batch = audio_.pull(timeline_, end, 480);
    require(batch && batch->frame_count == 480 && batch->first_frame == block * 480ULL && batch->gaps.empty());
    Mix::Packet packet;
    if (mix_.begin(sender, token, *batch, recording_media::cast_capture_floor_us(timeline_, *batch), packet)) {
      Mix::convert(*batch, packet);
      mix_.commit(sender, packet);
    }
  }

  bool dynamic_{}, armed_{}, begun_{}, stopped_{}, complete_{}, sealed_{};
  std::uint64_t reported_pause_{};
  Clock::time_point start_{};
  winrt::handle timer_{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE | SYNCHRONIZE)};
  QByteArray buffer_;
  std::uint8_t mask_{};
  std::uint64_t next_{};
  Mix::Generations ids_{};
  Mix mix_;
  recording_media::Timeline timeline_;
  recording_media::Audio audio_{1, 48000, {9600, 100}};
};
}  // namespace windows_cast::test_source
}  // namespace hdrshot

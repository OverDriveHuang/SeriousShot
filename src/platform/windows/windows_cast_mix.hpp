#pragma once

#include "application/recording_media.hpp"
#include "ports/cast.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>

namespace hdrshot::windows_cast {

// One instance per attempt. All methods except convert run under the same
// short AudioSources admission lock as the device open/close transitions.
class Mix {
 public:
  using Generations = std::array<std::uint64_t, 2>;
  struct Ticket {
    std::uint64_t generation{}, revision{};
    Generations ids{};
  };
  struct Packet {
    std::uint64_t generation{}, revision{};
    std::int64_t pts{}, capture_floor_us{-1};
    std::array<std::int16_t, 2 * cast_max_audio_frames> pcm{};
    std::size_t samples{};
  };

  template<class Sender>
  void revoke(Sender& sender) noexcept {
    if (failed_) return;
    sealed_ = revision_;
    if (!sender.revoke_audio(sealed_)) {
      failed_ = true;
      sender.close();
    }
  }

  template<class Sender>
  void update(Sender& sender, std::uint8_t mask, Generations ids, recording_media::Time elapsed) {
    if (failed_) throw std::runtime_error("Cannot revoke live audio");
    if (mask == mask_ && ids == ids_ && (!mask || revision_ > sealed_)) return;
    if (elapsed.count() < 0 || mask != ((ids[0] ? 1 : 0) | (ids[1] ? 2 : 0)))
      throw std::runtime_error("Invalid live source transition");
    // A snapshot can skip several closes and opens. Only a still-active
    // generation on the same lane proves continuity with the last announcement.
    const bool continuous = (ids[0] && ids[0] == ids_[0]) || (ids[1] && ids[1] == ids_[1]);
    const std::uint64_t revision_step = mask_ && mask && !continuous ? 2 : 1;
    constexpr auto max_revision = (std::uint64_t{1} << 53) - 1;
    if (revision_ > max_revision - revision_step) {
      revoke(sender);
      if (!failed_) {
        failed_ = true;
        sender.close();
      }
      throw std::overflow_error("Live audio revision exhausted");
    }
    const auto ns = static_cast<std::uint64_t>(elapsed.count());
    const auto frame = ns / 1000000000 * 48000 + (ns % 1000000000 * 48000 + 999999999) / 1000000000;
    floor_ = std::max(floor_, us(frame));
    mask_ = mask;
    ids_ = ids;
    revision_ += revision_step;
    sender.audio_state(revision_, floor_, mask);
  }

  // Freeze before Audio::pull resamples either input, not just before
  // converting the mixed floats to int16. A close invalidates even a
  // replacement mix with the same mask.
  template<class Sender>
  Ticket freeze(Sender& sender) const {
    if (failed_ || !mask_ || revision_ <= sealed_) return {};
    return {sender.source_generation(), revision_, ids_};
  }

  template<class Sender>
  bool begin(Sender& sender, const Ticket& ticket, const recording_media::Batch& batch,
             std::optional<std::int64_t> capture_floor_us, Packet& packet) const {
    packet.generation = 0;
    packet.samples = 0;
    const auto pts = us(batch.first_frame);
    if (failed_ || !mask_ || revision_ <= sealed_ || ticket.revision != revision_ ||
        !ticket.generation || ticket.generation != sender.source_generation() ||
        batch.active_mask != mask_ || batch.source_generation != ticket.ids || ticket.ids != ids_ ||
        pts < floor_ || !capture_floor_us || *capture_floor_us < 0 || *capture_floor_us > pts) return false;
    packet.generation = ticket.generation;
    packet.revision = ticket.revision;
    packet.pts = pts;
    // One packet may span another viewer's admission boundary. The host
    // checks this evidence separately for each viewer, not for the whole mix.
    packet.capture_floor_us = *capture_floor_us;
    return true;
  }

  static void convert(const recording_media::Batch& batch, Packet& packet) {
    if (batch.interleaved.size() != 3 || !batch.frame_count || batch.frame_count > cast_max_audio_frames ||
        batch.interleaved.front().size() != batch.frame_count * 2)
      throw std::runtime_error("Invalid dynamic stereo mix");
    const auto& mix = batch.interleaved.front();
    for (std::size_t i = 0; i < mix.size(); ++i) {
      if (!std::isfinite(mix[i])) throw std::runtime_error("Invalid PCM sample");
      packet.pcm[i] = static_cast<std::int16_t>(std::lround(std::clamp(mix[i] * 32768.f, -32768.f, 32767.f)));
    }
    packet.samples = mix.size();
  }

  template<class Sender>
  void commit(Sender& sender, const Packet& packet) const {
    if (failed_ || !mask_ || !packet.generation || packet.revision <= sealed_ || packet.revision != revision_ ||
        !packet.samples || packet.generation != sender.source_generation()) return;
    sender.audio(packet.generation, packet.revision, packet.pts, packet.capture_floor_us,
                 {packet.pcm.data(), packet.samples});
  }

 private:
  static std::int64_t us(std::uint64_t frame) {
    return static_cast<std::int64_t>(frame / 48000 * 1000000 + frame % 48000 * 1000000 / 48000);
  }
  std::uint64_t revision_{}, sealed_{};
  std::int64_t floor_{};
  Generations ids_{};
  std::uint8_t mask_{};
  bool failed_{};
};

}  // namespace hdrshot::windows_cast

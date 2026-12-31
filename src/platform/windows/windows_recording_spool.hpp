#pragma once

#include "application/recording_media.hpp"
#include "application/recording_mix.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace hdrshot::windows_recording::spool {

using recording_media::FrameIndex;
using recording_media::TrackKind;

// Sequential floats only. An absent range represents proved silence, whereas
// any missing byte within a range is an error. The writer owns the stream.
struct Lane {
  struct Span { FrameIndex first, end; };
  std::filesystem::path path;
  std::vector<Span> spans;

  void append(std::ofstream& stream, const std::filesystem::path& directory, unsigned lane,
              FrameIndex first, std::size_t frames, std::span<const float> samples) {
    if (!stream.is_open()) {
      path = directory / (lane ? L"microphone.f32" : L"system.f32");
      stream.exceptions(std::ios::failbit | std::ios::badbit);
      stream.open(path, std::ios::binary | std::ios::out | std::ios::trunc);
    }
    stream.write(reinterpret_cast<const char*>(samples.data()), samples.size_bytes());
    stream.flush();
    if (!spans.empty() && spans.back().end == first) spans.back().end += frames;
    else spans.push_back({first, first + frames});
  }
};

using Sources = std::array<Lane, 2>;

// Each AAC pass (including a retry while an interrupted pass retires) owns
// its own sequential cursors. Reading never changes the shared span index.
class Reader {
 public:
  Reader(const Sources& sources, TrackKind kind, FrameIndex frames) : sources_(sources), kind_(kind) {
    for (std::size_t i = 0; i < sources.size(); ++i) {
      if ((i == 0 && kind == TrackKind::microphone) || (i == 1 && kind == TrackKind::system)) continue;
      const auto& lane = sources[i];
      if (lane.spans.empty() || lane.spans.front().first >= frames) continue;
      files_[i].exceptions(std::ios::failbit | std::ios::badbit);
      files_[i].open(lane.path, std::ios::binary);
    }
  }

  void read(FrameIndex first, std::size_t count, short* output) {
    if (first != cursor_) throw std::logic_error("Discontinuous AAC source read");
    if (kind_ != TrackKind::microphone) load(0, 2, first, count);
    if (kind_ != TrackKind::system) load(1, 1, first, count);
    if (kind_ == TrackKind::mix) {
      for (std::size_t n = 0; n < count; ++n) {
        const auto mix = recording_media::detail::mix({samples_[0][2 * n], samples_[0][2 * n + 1]},
                                                      samples_[1][n]);
        *output++ = quantize(mix[0]);
        *output++ = quantize(mix[1]);
      }
    } else {
      const auto& data = samples_[kind_ == TrackKind::system ? 0 : 1];
      std::ranges::transform(data, output, quantize);
    }
    cursor_ += count;
  }

  static short quantize(float value) {
    if (!std::isfinite(value)) throw std::runtime_error("Nonfinite source PCM");
    return static_cast<short>(std::lround(std::clamp(value, -1.f, 1.f) * 32767.f));
  }

 private:
  void load(std::size_t index, unsigned channels, FrameIndex first, std::size_t count) {
    auto& samples = samples_[index];
    samples.assign(count * channels, 0.f);
    const auto& spans = sources_[index].spans;
    auto& next = next_[index];
    while (next < spans.size() && spans[next].first < first + count) {
      const auto& span = spans[next];
      const auto begin = std::max(span.first, first);
      const auto end = std::min(span.end, first + count);
      auto* data = samples.data() + (begin - first) * channels;
      files_[index].read(reinterpret_cast<char*>(data), (end - begin) * channels * sizeof(float));
      if (end < span.end) break;
      ++next;
    }
  }

  const Sources& sources_;
  TrackKind kind_;
  FrameIndex cursor_{};
  std::array<std::ifstream, 2> files_;
  std::array<std::size_t, 2> next_{};
  std::array<std::vector<float>, 2> samples_;
};

}  // namespace hdrshot::windows_recording::spool

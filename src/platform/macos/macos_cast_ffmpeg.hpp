#pragma once

#include "platform/macos/macos_cast_decoder.hpp"

namespace hdrshot::mac_cast {

inline bool moonlight_media(const CastMedia& media) {
  return media.dynamic && media.audio_capable && media.chroma == 420 &&
      ((media.color == "709" && media.bits == 8) || (media.color == "pq" && media.bits == 10)) &&
      media.size.width() >= 2 && media.size.height() >= 2 &&
      media.size.width() <= 8192 && media.size.height() <= 8192 &&
      !(media.size.width() & 1) && !(media.size.height() & 1);
}

// Keep FFmpeg's AVMediaType out of the AVFoundation presentation unit.
class FFmpegDecoder {
 public:
  enum class State { ready, again, wait_idr, failed };
  struct Result {
    State state;
    std::vector<std::pair<qint64, Image>> frames{};
    bool hardware{};  // Backend of the validated output batch, after any retry.
  };

  explicit FFmpegDecoder(const CastMedia&);
  FFmpegDecoder(const FFmpegDecoder&) = delete;
  FFmpegDecoder& operator=(const FFmpegDecoder&) = delete;
  ~FFmpegDecoder();

  Result decode(qint64 pts, bool key, const QByteArray& annex);

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot::mac_cast

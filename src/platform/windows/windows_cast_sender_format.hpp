#pragma once

#include "windows_cast_sender_hevc.hpp"
#include "windows_cast_video_bitstream.hpp"

namespace hdrshot::windows_cast {

inline SpsValidator sunshine_sps_validator(int width, int height, bool pq, bool p3, bool full_chroma) {
  return [width, height, pq, p3, full_chroma](View sps) {
    const CastMedia expected{QSize(width, height), pq ? 10 : 8, full_chroma ? 444 : 420,
                             pq ? QStringLiteral("pq") : p3 ? QStringLiteral("p3") : QStringLiteral("709")};
    const video_detail::Format format{expected};
    video_detail::require(!format.full_chroma && !format.p3 && video_detail::Sequence(sps).check(format));
  };
}

}  // namespace hdrshot::windows_cast

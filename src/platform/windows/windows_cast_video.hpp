#pragma once

#include "ui/qt/cast_player.hpp"
#include <windows.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace hdrshot::windows_cast {

// The viewer starts checked, before it can send a toggled signal. Apply
// that preference only to PQ on a display that requires SDR presentation.
inline constexpr bool default_mapping = true;
constexpr bool apply_mapping(bool can_map, bool requested = default_mapping) {
  return can_map && requested;
}

// Monitor selection follows the viewer window, independent of the video
// transform within its fixed viewport and of the viewer's owner.
inline HWND display_window(HWND surface) {
  return GetAncestor(surface, GA_ROOT);
}

// Serialize the final generation check through entry to the submission.
// Once admitted, the sole render thread owns one in-flight frame. Hand off
// the lock so the driver cannot stall GUI progress or the next mix change.
struct PresentationGate {
  std::mutex& mutex;
  std::function<bool()> current;
  using Admission = std::unique_lock<std::mutex>;

  [[nodiscard]] bool valid() const {
    const Admission lock(mutex);
    return current();
  }

  template<class Draw, class Submit>
  bool draw_and_present(Draw draw, Submit submit) const {
    draw();
    Admission lock(mutex);
    if (!current()) return false;
    submit(std::move(lock));
    return true;
  }
};

namespace video_detail { struct MoonlightVideoTest; }

// The render worker owns the HWND and destroys Video after the decoder worker
// has stopped. The legacy decoder stays on the render worker.
class Video final {
  struct Impl;

 public:
  struct Frame {
    qint64 pts_us{};
    unsigned coded_width{}, coded_height{};
    bool hardware{}, centered{};

   private:
    struct Payload;
    std::shared_ptr<const Payload> payload;
    friend struct Video::Impl;
  };
  using FramePtr = std::shared_ptr<const Frame>;
  enum class DecodeStatus { ok, need_key, fatal };
  enum class PresentStatus { idle, busy, occluded, rejected, submitted, failed };
  struct DecodeResult {
    DecodeStatus status{};
    std::vector<FramePtr> frames;
  };

  Video(HWND surface, const CastMedia& media);
  ~Video();
  Video(const Video&) = delete;
  Video& operator=(const Video&) = delete;
  [[nodiscard]] bool push(qint64 pts_us, bool key, const QByteArray& annex_b, bool mapping);
  // Decode and upload ahead of playout. refresh() presents at the output PTS.
  [[nodiscard]] bool stage(qint64 pts_us, bool key, const QByteArray& annex_b);
  [[nodiscard]] bool moonlight() const;
  [[nodiscard]] bool failed() const;
  [[nodiscard]] bool device_lost() const;
  [[nodiscard]] PresentStatus last_present_status() const;
  // Decoder worker only. One low-delay picture AU produces zero or one frame.
  [[nodiscard]] DecodeResult decode_frame(qint64 pts_us, bool key, const QByteArray& annex_b);
  void reset_decode();
  // Render worker only. Copy/upload is deferred until the guarded draw.
  [[nodiscard]] bool stage_frame(const FramePtr& frame);
  void discard_staged();
  [[nodiscard]] bool refresh(bool mapping);  // Standalone output, default fit.
  [[nodiscard]] bool refresh(bool mapping, const PresentationGate& gate);
  // A successful guarded Present stays hidden on a fresh output until bound
  // here. An invalid result with success means the layout was deferred.
  [[nodiscard]] bool compose(const CastViewLayout& requested, const PresentationGate& gate,
                             CastViewLayout& applied);
  [[nodiscard]] bool conceal();
  [[nodiscard]] bool can_map() const;
  [[nodiscard]] std::uint64_t presented() const;
  [[nodiscard]] qint64 decoded_pts() const;
  [[nodiscard]] bool drain(bool mapping);

 private:
  friend struct video_detail::MoonlightVideoTest;
  Video(HWND surface, const CastMedia& media, const video_detail::MoonlightVideoTest* test);
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot::windows_cast

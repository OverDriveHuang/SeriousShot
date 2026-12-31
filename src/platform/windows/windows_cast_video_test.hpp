#pragma once

#include "platform/windows/windows_cast_video.hpp"

namespace hdrshot::windows_cast::video_detail {

// Per-instance fault injection for a synthetic hidden surface. None of these
// controls are reachable from the viewer or its transport.
struct MoonlightVideoTest {
  struct DecodeInjection {
    int error{};
    bool native_format_unavailable{};
  };

  bool reject_hardware_start{};
  bool software_device_only{};
  std::function<ULONGLONG()> now;
  std::function<void()> drawn;
  std::function<HRESULT()> present;
  std::function<HRESULT()> completion;
  std::function<HRESULT()> device_status;
  std::function<bool()> display_transform;
  std::function<DecodeInjection(bool hardware)> before_send_packet;
  // Reports the first observed signal for the freshly copied frame, from
  // the render worker (including final drain). Keep this object alive until
  // the Video has been destroyed.
  void (*gpu_completed)(qint64) noexcept{};

  [[nodiscard]] std::unique_ptr<Video> open(HWND surface, const CastMedia& media) const {
    return std::unique_ptr<Video>(new Video(surface, media, this));
  }
  [[nodiscard]] std::size_t pending(const Video& video) const;
  [[nodiscard]] CastViewLayout applied(const Video& video) const;
};

}  // namespace hdrshot::windows_cast::video_detail

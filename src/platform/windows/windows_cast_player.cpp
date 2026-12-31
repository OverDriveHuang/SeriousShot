#include "ui/qt/cast_player.hpp"

#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_cast_player_impl.hpp"
#include "platform/windows/windows_cast_protection.hpp"

#include <QThread>
#include <QWidget>
#include <utility>

namespace hdrshot::windows_cast {
Q_LOGGING_CATEGORY(cast_playout, "hdrshot.cast.windows.playout", QtWarningMsg)
}

namespace hdrshot {
namespace {
using Player = windows_cast::Player<windows_cast::Video>;

bool valid(const CastMedia& media) {
  const int width = media.size.width(), height = media.size.height();
  const bool format = (media.color == "pq" && media.bits == 10) ||
                      ((media.color == "709" || media.color == "p3") && media.bits == 8);
  if (!format || width <= 0 || height <= 0 || width > 8192 || height > 8192) return false;
  if (media.dynamic && (!media.audio_capable || media.chroma != 420 || media.color == "p3")) return false;
  return media.chroma == 444 || (media.chroma == 420 && ((width | height) & 1) == 0);
}

}  // namespace

// Diagnostic for the opt-in native viewer test. Does not access Qt or the GPU.
std::uint64_t windows_cast_presented(const CastPlayer* player) {
  const auto* native = dynamic_cast<const Player*>(player);
  return native ? native->presented() : 0;
}

std::unique_ptr<CastPlayer> make_cast_player(QWidget* surface, CastMedia media, CastPlaybackEvents events) {
  if (!surface || surface->thread() != QThread::currentThread() || !valid(media)) return {};
  surface->setAttribute(Qt::WA_NativeWindow);
  const auto hwnd = reinterpret_cast<HWND>(surface->winId());
  if (!IsWindow(hwnd)) return {};
  try {
#ifdef HDRSHOT_CAST_MOONLIGHT
    if (windows_cast::supports_moonlight_playout(media)) {
      return std::make_unique<Player>(surface, hwnd, std::move(media), std::move(events),
                                      windows_cast::Audio::Driver{}, windows_cast::moonlight_playout_lead);
    }
#endif
    return std::make_unique<Player>(surface, hwnd, std::move(media), std::move(events));
  } catch (...) {
    return {};
  }
}

bool protect_cast_window(QWidget* window) {
  if (!window || !window->isWindow() || window->thread() != QThread::currentThread() ||
      windows_build_number() < 19041) return false;
  const auto hwnd = reinterpret_cast<HWND>(window->winId());
  auto guard = windows_cast::overlay_guard().lock();
  if (guard) {
    // A reentrant loss callback can drain the registration during this call.
    auto check = guard->registered_overlay;
    return check && check(window, hwnd);
  }
  return IsWindow(hwnd) && SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE) &&
         windows_cast::excluded(hwnd);
}
}  // namespace hdrshot

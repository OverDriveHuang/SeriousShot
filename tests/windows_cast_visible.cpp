// Opt-in test only. A private pipe feeds a short synthetic chart in real time.
// No networking, screen/audio capture, input injection or system setting changes.
// <pq|709|p3> <420|444> <seconds> [silent720]
// The optional mode accepts only 1280x720 4:2:0 video at 60 Hz for 4..8 seconds.
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_cast_protection.hpp"
#include "ui/qt/cast_player.hpp"
#include "ui/qt/cast_viewer.hpp"
#include "ui/qt/ui_language_runtime.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>
#include <QWindow>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>

#ifdef HDRSHOT_CAST_COUNT_PRESENTS
namespace hdrshot {
std::uint64_t windows_cast_presented(const CastPlayer*);
}
#endif

namespace {
using namespace hdrshot;

int result(QJsonObject stats, const QString& error) {
  stats.insert("error", error);
  std::puts(QJsonDocument(stats).toJson(QJsonDocument::Compact).constData());
  return error.isEmpty() ? 0 : 1;
}

class Probe {
 public:
  Probe(CastMedia media, int seconds, HANDLE pipe)
      : media_(std::move(media)), seconds_(seconds), pipe_(pipe) {}

  int run(QApplication& app) {
    app.setQuitOnLastWindowClosed(false);
    auto viewer = std::make_unique<CastViewer>(media_.size, media_.audio, false);
    view_ = viewer.get();
    view_->setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus |
                          Qt::WindowTransparentForInput);
    view_->setAttribute(Qt::WA_ShowWithoutActivating);
    const auto work = view_->screen()->availableGeometry().adjusted(18, 18, -18, -18);
    QRect target(0, 0, 512, 288 + 52);
    target.moveBottomRight(work.bottomRight());
    if (!work.contains(target)) return result({}, "work_area");
    view_->setGeometry(target);
    auto* pin = button("pinTopmost");
    auto* mute = button("castMute");
    fit_ = button("pinFit");
    actual_ = button("pinOneToOne");
    tone_ = button("castToneMapping");
    if (!pin || !mute || !fit_ || !actual_ || !tone_) return result({}, "controls");
    {
      // The normal pin handler calls raise(). Never invoke that in a test.
      const QSignalBlocker block(pin);
      pin->setChecked(false);
    }
    mute->setChecked(true);
    view_->mute_changed = [this](bool) { fail("mute_changed"); };
    view_->mapping_changed = [this](bool enabled) {
      if (player_) player_->mapping(enabled);
      ++mapping_changes_;
    };
    view_->leave = [this] {
      ++leaves_;
      if (!closing_) fail("unexpected_close");
    };
    hwnd_ = reinterpret_cast<HWND>(view_->winId());
    const auto style = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (!(style & WS_EX_NOACTIVATE) || (style & WS_EX_TOPMOST)) return result({}, "window_style");
    QObject::connect(&app, &QGuiApplication::focusWindowChanged, view_, [this](QWindow* window) {
      if (window && window == view_->windowHandle()) fail("activated");
    });
    player_ = make_cast_player(view_->surface(), media_, {
      [this] { show(); },
      [this] { fail("player"); },
      [this](bool enabled) {
        if (!map_known_) {
          stats_.insert("graphics_ready_ms", elapsed_.elapsed());
          // Let the local fixture start its real-time clock when the viewer is ready.
          std::puts("READY");
          std::fflush(stdout);
        }
        map_known_ = true;
        can_map_ = enabled;
        view_->set_can_map(enabled);
      }
    });
    if (!player_) return result({}, "player_creation");
    player_->mute(true);  // Before reading any input. Never unmute.
    view_->set_viewport_query([this] { return player_->native_viewport(); });
    child_ = reinterpret_cast<HWND>(view_->surface()->winId());
    // This direct player bypasses Receiver. Resolve the hidden viewer's geometry
    // now (Qt can defer resizeEvent until show), before READY or the first AU.
    fit_->click();
    const auto initial = view_->view_layout();
    if (!initial.valid() || !initial.fitted) {
      view_->set_viewport_query({});
      player_.reset();
      return result({}, "initial_layout");
    }
    view_->view_layout_changed = [this](const CastViewLayout& layout) {
      player_->set_view_layout(layout);
    };
    player_->set_view_layout(initial);
    QTimer pump;
    pump.setTimerType(Qt::PreciseTimer);
    QObject::connect(&pump, &QTimer::timeout, view_, [this] { tick(); });
    pump.start(4);
    elapsed_.start();
    app.exec();
    pump.stop();
    closing_ = true;
    const auto shown = shown_at_ < 0 ? 0 : elapsed_.elapsed() - shown_at_;
#ifdef HDRSHOT_CAST_COUNT_PRESENTS
    // Counts successful swap-chain submissions, including redraws. Not a
    // count of distinct physical scanouts or frames observed by a person.
    auto presents = windows_cast_presented(player_.get());
    stats_.insert("present_calls", qint64(presents));
    if (presents < 2) fail("no_progress");
#endif
    view_->view_layout_changed = {};
    view_->set_viewport_query({});
    view_->close();
    player_.reset();
    viewer.reset();
    const bool released = !IsWindow(hwnd_) && !IsWindow(child_) && leaves_ == 1;
    if (!released) fail("teardown");
    if (!complete_) fail("interrupted");
    stats_.insert("color", media_.color);
    stats_.insert("source_width", media_.size.width());
    stats_.insert("source_height", media_.size.height());
    stats_.insert("has_audio", media_.audio);
    stats_.insert("bits", media_.bits);
    stats_.insert("chroma", media_.chroma);
    stats_.insert("submitted_video", video_);
    stats_.insert("muted_audio_packets", audio_);
    stats_.insert("first_frame_callbacks", first_);
    stats_.insert("visible_ms", shown);
    stats_.insert("exposed", exposed_);
    stats_.insert("can_map", can_map_);
    stats_.insert("mapping_changes", mapping_changes_);
    stats_.insert("actual", actual_ok_);
    stats_.insert("fit_restored", fit_ok_);
    stats_.insert("viewport_stable", complete_ && fit_ok_);
    stats_.insert("closed", released);
    return result(stats_, error_);
  }

 private:
  QToolButton* button(const char* name) const {
    return view_->findChild<QToolButton*>(QString::fromLatin1(name));
  }

  void fail(const char* reason) {
    if (error_.isEmpty()) error_ = QString::fromLatin1(reason);
    if (!closing_) QCoreApplication::quit();
  }

  void show() {
    if (++first_ != 1 || !error_.isEmpty() || !windows_cast::active_console()) return fail("show");
    const auto monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(MONITORINFO)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return fail("monitor");
    const auto state = windows_query_display_state(reinterpret_cast<std::uintptr_t>(monitor));
    if (!state) return fail("display_state");
    const auto& display = state.value();
    stats_.insert("screen_width", int(info.rcMonitor.right - info.rcMonitor.left));
    stats_.insert("screen_height", int(info.rcMonitor.bottom - info.rcMonitor.top));
    stats_.insert("screen_bits", int(display.bits_per_color));
    stats_.insert("advanced_color_mode", int(display.advanced_color_mode));
    stats_.insert("hdr_output", display.advanced_color_mode == 2);
    stats_.insert("device_pixel_ratio", view_->devicePixelRatioF());
    expected_mapping_ = media_.color == "pq" && display.advanced_color_mode != 2;
    if (!windows_cast::active_console()) return fail("session");
    view_->show();  // Do not call focus_viewer(), raise(), or activateWindow().
    shown_at_ = elapsed_.elapsed();
    stats_.insert("first_visible_ms", shown_at_);
    stats_.insert("received_at_first_visible", video_);
    if (GetForegroundWindow() == hwnd_ || view_->isActiveWindow()) fail("activated");
  }

  bool submit(const QByteArray& packet) {
    if (!video_ && !audio_) stats_.insert("input_start_ms", elapsed_.elapsed());
    const auto pts = qFromBigEndian<qint64>(packet.constData() + 1);
    if (packet[0] == 'A') {
      if (!media_.audio || audio_ >= seconds_ * 100 || pts != audio_ * 10000LL ||
          packet.size() != 1929) return false;
      player_->audio(pts, packet.sliced(9));
      ++audio_;
    } else {
      const bool key = packet[0] == 'I';
      if ((!key && (packet[0] != 'V' || !video_)) || video_ >= seconds_ * 60 ||
          pts != video_ * 1'000'000LL / 60) return false;
      player_->video(pts, key, packet.sliced(9));
      ++video_;
    }
    return true;
  }

  void receive() {
    // Single reader on a dedicated anonymous byte pipe. Read only bytes known
    // to be available and bound each dispatch so UI and timeout events run.
    std::array<char, 32768> data;
    for (int i = 0; i < 8; ++i) {
      DWORD available{}, count{};
      if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &available, nullptr)) {
        if (GetLastError() != ERROR_BROKEN_PIPE || !pending_.isEmpty() ||
            video_ != seconds_ * 60 || audio_ != (media_.audio ? seconds_ * 100 : 0))
          return fail("truncated");
        eof_at_ = elapsed_.elapsed();
        return;
      }
      if (!available) return;
      if (!ReadFile(pipe_, data.data(), std::min(available, DWORD(data.size())), &count, nullptr) ||
          !count) return fail("read");
      pending_.append(data.data(), count);
      while (pending_.size() >= 4) {
        const auto size = qFromBigEndian<quint32>(pending_.constData());
        if (size <= 9 || size > 16 * 1024 * 1024) return fail("size");
        if (pending_.size() < 4 + qsizetype(size)) break;
        if (!submit(pending_.sliced(4, size))) return fail("packet");
        pending_.remove(0, 4 + size);
      }
    }
  }

  bool fixed_viewport() const {
    auto* surface = view_->surface();
    RECT bounds{};
    return QRect(surface->mapTo(view_, QPoint()), surface->size()) == QRect(0, 52, 512, 288) &&
           GetWindowRect(child_, &bounds) && EqualRect(&bounds, &viewport_bounds_);
  }

  // A button click publishes an intent. Only the native readback can confirm
  // that the render worker committed that revision for the actual client area.
  CastViewLayout applied() const {
    RECT client{};
    if (!GetClientRect(child_, &client)) return {};
    const auto expected = view_->view_layout().for_viewport(QSize(int(client.right), int(client.bottom)));
    const auto current = player_->applied_view_layout();
    if (!expected.valid() || expected.source != media_.size || current != expected) return {};
    return current;
  }

  void tick() {
    const auto now = elapsed_.elapsed();
    if (now > (seconds_ + 6) * 1000LL) return fail("timeout");
    if (now >= next_check_) {
      next_check_ = now + 100;
      if (!windows_cast::active_console()) return fail("session");
    }
    if (eof_at_ < 0) receive();
    if (shown_at_ < 0 || !error_.isEmpty()) return;
    if (GetForegroundWindow() == hwnd_ || view_->isActiveWindow()) return fail("activated");
    const auto style = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (!(style & WS_EX_NOACTIVATE) || (style & WS_EX_TOPMOST)) return fail("window_style");
    if (reinterpret_cast<HWND>(view_->surface()->internalWinId()) != child_) return fail("surface_changed");
    exposed_ |= view_->windowHandle()->isExposed() && IsWindowVisible(child_) && !IsIconic(hwnd_);
    const auto age = now - shown_at_;
    if (actual_requested_ && !fixed_viewport()) return fail("viewport_changed");
    if (age >= 120 && !actual_requested_) {
      const auto current = applied();
      if (!current.valid()) return;
      if (!current.fitted || !fit_->isChecked() ||
          !GetWindowRect(child_, &viewport_bounds_) || !fixed_viewport())
        return fail("initial_fit");
      fit_target_ = current.target;
      actual_requested_ = true;
      actual_->click();  // Invoke our own button slots, without a system input event.
      if (!actual_->isChecked() || !fixed_viewport()) return fail("actual_size");
    } else if (actual_requested_ && !actual_ok_) {
      const auto current = applied();
      if (!current.valid()) return;
      stats_.insert("actual_physical_width", current.target.width());
      stats_.insert("actual_physical_height", current.target.height());
      actual_ok_ = !current.fitted && current.target.size() == QSizeF(media_.size);
      stats_.insert("actual_pixel_match", actual_ok_);
      if (!actual_ok_) return fail("actual_pixels");
    } else if (age >= 290 && !fit_requested_) {
      fit_requested_ = true;
      fit_->click();
      if (!fit_->isChecked() || !fixed_viewport()) return fail("restore_fit");
    } else if (fit_requested_ && !fit_ok_) {
      const auto current = applied();
      if (!current.valid()) return;
      if (!current.fitted || current.target != fit_target_) return fail("restore_target");
      fit_ok_ = true;
    } else if (age >= 380 && mapping_changes_ == 0 && can_map_) {
      if (!tone_->isChecked() || tone_->isHidden()) return fail("mapping_initial");
      tone_->click();
    } else if (age >= 560 && mapping_changes_ == 1 && can_map_) {
      tone_->click();
    }
    if (eof_at_ < 0 || now - eof_at_ < 550 || age < 700) return;
    if (!map_known_ || can_map_ != expected_mapping_ || tone_->isHidden() == can_map_ ||
        mapping_changes_ != (can_map_ ? 2 : 0) || !tone_->isChecked()) return fail("mapping");
    if (!exposed_ || !fit_ok_ || !actual_ok_ || first_ != 1) return fail("viewer");
    complete_ = true;
    QCoreApplication::exit(0);
  }

  CastMedia media_;
  int seconds_;
  HANDLE pipe_;
  CastViewer* view_{};
  std::unique_ptr<CastPlayer> player_;
  QToolButton *fit_{}, *actual_{}, *tone_{};
  HWND hwnd_{}, child_{};
  RECT viewport_bounds_{};
  QRectF fit_target_;
  QElapsedTimer elapsed_;
  QByteArray pending_;
  QJsonObject stats_;
  QString error_;
  qint64 shown_at_{-1}, eof_at_{-1}, next_check_{};
  int video_{}, audio_{}, first_{}, leaves_{}, mapping_changes_{};
  bool actual_requested_{}, fit_requested_{};
  bool closing_{}, complete_{}, exposed_{}, map_known_{}, can_map_{}, expected_mapping_{}, actual_ok_{}, fit_ok_{};
};
}  // namespace

int main(int argc, char** argv) {
  using namespace hdrshot;
  const bool silent720 = argc == 5 && QByteArray(argv[4]) == "silent720";
  if (argc != 4 && !silent720) return result({}, "arguments");
  const auto color = QString::fromLatin1(argv[1]);
  const int chroma = QByteArray(argv[2]).toInt(), seconds = QByteArray(argv[3]).toInt();
  const auto input = GetStdHandle(STD_INPUT_HANDLE);
  if ((color != "pq" && color != "709" && color != "p3") || (chroma != 420 && chroma != 444) ||
      (silent720 && (chroma != 420 || seconds < 4 || seconds > 8)) ||
      seconds < 1 || seconds > 10 || GetFileType(input) != FILE_TYPE_PIPE) return result({}, "input");
  if (!windows_cast::active_console()) return result({}, "session");
  QApplication app(argc, argv);
  if (app.platformName() != "windows" || !app.primaryScreen()) return result({}, "platform");
  QtUiLanguageRuntime language;
  if (!language.initialize(app, UiLanguage::simplified_chinese, [] { return UiLanguage::simplified_chinese; }))
    return result({}, "catalog");
  const auto size = silent720 ? QSize(1280, 720) : QSize(320, 180);
  return Probe({size, color == "pq" ? 10 : 8, chroma, color, !silent720}, seconds, input).run(app);
}

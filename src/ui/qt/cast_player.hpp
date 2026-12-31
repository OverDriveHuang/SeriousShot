#pragma once

#include "ports/cast_trace.hpp"
#include "ui/qt/cast_view_layout.hpp"

#include <QByteArray>
#include <QString>
#include <QSize>
#include <functional>
#include <memory>

class QWidget;

namespace hdrshot {

struct CastMedia {
  QSize size;
  int bits{};
  int chroma{};  // 420 or 444
  QString color;  // pq, p3, 709
  bool audio{};  // Current mix, independent of local mute.
  bool audio_capable{}, dynamic{};
  bool moonlight{};  // Selected by the local transport worker during negotiation.
};

struct CastPlaybackState {
  quint64 generation{}, audio_revision{};
  qint64 audio_pts_us{};
  bool audio{}, suspended{};
  friend bool operator==(const CastPlaybackState&, const CastPlaybackState&) = default;
};

struct CastPlaybackStats {
  quint64 generation{};
  qint64 received_pts_us{-1}, decoded_pts_us{-1}, selected_pts_us{-1};
  int pending{}, resyncs{};
};

struct CastPacket {
  char kind{};
  qint64 pts_us{};
  quint64 generation{}, audio_revision{};  // Both zero for legacy SSC1 only.
  QByteArray data;
};

// GUI-thread calls. The child surface covers the viewport. Own bounded playback queues.
// Destruction must stop audio and detach rendering before the surface is destroyed.
class CastPlayer {
 public:
  virtual ~CastPlayer() = default;
  virtual void video(qint64 pts_us, bool key, QByteArray annex_b) = 0;
  virtual void audio(qint64 pts_us, QByteArray stereo_s16le_48000) = 0;
  virtual void mute(bool muted) = 0;
  virtual void mapping(bool enabled) = 0;
  // Geometry is independent of media arrival, playback state, and the display
  // mapping preference. Tests can observe the last accepted output geometry.
  // Query on the GUI thread. Fractional backing scales can round the two
  // client edges differently. Empty means the client is not available yet.
  [[nodiscard]] virtual QSize native_viewport() const { return {}; }
  virtual void set_view_layout(const CastViewLayout&) {}
  [[nodiscard]] virtual CastViewLayout applied_view_layout() const { return {}; }
  // Called once on the GUI thread. Seal input, output and callbacks now.
  // The receiver retains this player and its hidden surface until released()
  // is called exactly once (any thread), after native work has quiesced.
  // Never access this player after releasing it or wait for a GUI callback.
  virtual void retire(std::function<void()> released) {
    mute(true);
    released();
  }
  // Must be applied before any media of this generation or mix revision.
  // Only a new generation resets video. A mix change clears old samples only.
  [[nodiscard]] virtual bool set_playback_state(const CastPlaybackState&) { return false; }
  [[nodiscard]] virtual CastPlaybackStats playback_stats() const { return {}; }
};

struct CastPlaybackEvents {
  std::function<void()> first_frame;
  std::function<void()> failed;
  std::function<void(bool)> can_map;  // PQ on an SDR output. Report changes including initial.
  // SSC2 callbacks carry the generation captured at submission, including when
  // a decoder completes after its old queue has been invalidated.
  std::function<void(quint64)> first_frame_generation{};
  std::function<void(quint64)> failed_generation{};
  std::shared_ptr<CastTrace> trace{};
};

std::unique_ptr<CastPlayer> make_cast_player(QWidget* surface, CastMedia media, CastPlaybackEvents events);
// GUI-thread only. Application exit waits for all retired viewers, whereas
// ending a hosted share must not wait for an unrelated viewer.
bool cast_playback_retiring();
bool cast_neighbor_resolved(const QString& local, const QString& peer, unsigned interface_index);
bool protect_cast_window(QWidget* window);

}  // namespace hdrshot

#pragma once

#include "platform/qt/cast_lan.hpp"
#include "ports/cast.hpp"
#include "ui/qt/cast_player.hpp"

#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QTimer>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace hdrshot {

class CastTraceSession;
class DiagnosticsPort;

std::pair<QString, QString> parse_cast_invitation(const QString& text);
bool cast_busy();

class CastQueue final : public CastSink {
 public:
  [[nodiscard]] std::shared_ptr<CastTrace> trace() const noexcept override { return trace_; }
  [[nodiscard]] bool configure_video(int width, int height, CastPreference, CastFrameRate) override;
  [[nodiscard]] CastVideoPlan video_plan() const override;
  void video_applied(const CastVideoApplied&) override;
  [[nodiscard]] bool video(const CastVideoPlan&, std::int64_t pts, bool key,
                           std::span<const std::uint8_t> data, std::uint64_t capture_revision) override;
  [[nodiscard]] bool revoke_audio(std::uint64_t through_revision) noexcept override;
  void audio_state(std::uint64_t revision, std::int64_t effective_pts_us, std::uint8_t mask) override;
  void audio(std::uint64_t generation, std::uint64_t revision, std::int64_t pts, std::int64_t capture_floor_us,
             std::span<const std::int16_t> samples) override;
  void close() override;
  QByteArray take();        // Measurement only. Original uppercase SSC2 network record.
  QByteArray take_local();  // Host pipe only. i/v with actual revision, a + u64 floor + A.
  bool closed() const;

 private:
  friend class CastTransport;
  friend struct CastTransportTestAccess;
  using Clock = std::chrono::steady_clock;
  struct Gate;
  struct VideoCounters {
    Clock::time_point start{}, last_report{};
    qint64 bytes{}, frames{}, dropped{}, consecutive{}, peak{};
    qint64 idr_pts{-1};
  };
  struct Frame {
    QByteArray data;
    Clock::time_point queued;
    quint64 evidence{};  // Video capture revision or audio capture floor in microseconds.
    bool audio() const { return data.front() == 'A'; }
    qsizetype size() const { return data.size() + (audio() ? 9 : 0); }
  };
  struct Mix {
    quint64 revision{}, through{};
    qint64 pts{};
    std::uint8_t mask{};
  };

  // Gate setup and teardown can touch disk. Permission changes never do.
  void prepare_gate();
  std::optional<QJsonObject> host_options(const CastMedia&);
  bool change_plan(const QJsonObject&, bool moonlight = false);
  void trace_plan(bool changed) const noexcept;
  void evict_video(std::size_t count) noexcept;
  bool push(QByteArray packet, quint64 evidence);
  QByteArray take_view(bool local);
  void trim_audio(Clock::time_point before, qint64 newest_pts);
  void revoke_locked(quint64 through, Clock::time_point now);
  void close_locked();
  void check_deadlines(Clock::time_point now);
  void acknowledge(const QJsonObject&, Clock::time_point now);
  QList<QJsonObject> controls(Clock::time_point now);

  mutable std::mutex lock_;
  // Bound once, before the native source can be started. Detail changes
  // update the observer's epoch, never this shared handle.
  std::shared_ptr<CastTrace> trace_;
  std::size_t video_depth_{};
  std::optional<CastVideoApplied> last_reported_;
  std::shared_ptr<Gate> gate_;
  bool attached_{}, gate_ready_{}, closed_{}, unsafe_audio_{};
  std::deque<Frame> queue_;
  qsizetype bytes_{};
  bool need_key_{true}, key_taken_{}, first_key_{};
  qint64 last_video_pts_{-1}, first_video_pts_{-1}, last_audio_pts_{-1};
  QSize size_;
  CastPreference preference_{};
  quint32 reference_bps_{}, floor_bps_{};
  int ceiling_fps_{};
  CastVideoPlan plan_;
  std::deque<CastVideoPlan> previous_plans_;
  quint64 accepted_revision_{}, capture_revision_{};
  qint64 first_accepted_pts_{-1};
  VideoCounters counters_;
  std::optional<CastVideoApplied> applied_;
  Mix mix_;
  bool publish_mix_{true}, publish_revoke_{}, awaiting_mix_{}, permitted_{}, unavailable_{};
  quint64 seal_revision_{}, sent_through_{};
  Clock::time_point seal_deadline_{}, mix_deadline_{};
};

// Each instance represents exactly one attempt. Never recycle an approval or a socket.
class CastTransport final : public QObject {
 public:
  explicit CastTransport(QObject* parent = nullptr);
  ~CastTransport() override;
  void set_diagnostics(std::weak_ptr<DiagnosticsPort>, const std::shared_ptr<CastQueue>& source = {});
  [[nodiscard]] std::shared_ptr<CastTrace> trace() const;
  void host(CastMedia media, std::shared_ptr<CastQueue> source);
  void join(QString invite, QString name);
  // Recheck the advertised address on a copy click, including between timer ticks.
  [[nodiscard]] bool invitation_current();
  void send(const QJsonObject& command);
  void playback(const CastPlaybackStats& stats);
  [[nodiscard]] CastPlaybackState playback_state() const { return playback_; }
  [[nodiscard]] bool dynamic() const { return dynamic_; }
  [[nodiscard]] bool moonlight() const { return running_ && ready_ && !source_ && profile_selected_; }
  // This attempt only, including startup and asynchronous shutdown after stop().
  [[nodiscard]] bool process_running() const {
    return process_ && process_->state() != QProcess::NotRunning;
  }
  void stop();
  std::function<void(QJsonObject)> event_received;
  std::function<void(CastPacket)> packet_received;

 private:
  friend struct CastTransportTestAccess;
  [[nodiscard]] bool requests_moonlight() const;
  [[nodiscard]] QJsonObject prepare_command() const;
  void pin_route(QJsonObject& init, const lan::Local& local);
  bool check_network(const lan::Snapshot& network);
  void route_reply(const QJsonObject& reply);
  void start(QJsonObject init);
  void consume();
  void receive(QByteArray payload);
  bool viewer_event(const QJsonObject&);
  bool deliver(QByteArray payload);
  [[nodiscard]] bool preparing_local_profile() const;
  void finish_worker_failure(QString reason);
  void finish(QString reason);
  void pump();
  void poll_trace();
  void command(const QJsonObject&);
  void write_packet(const QByteArray&);
  QPointer<QProcess> process_;
  std::shared_ptr<CastTraceSession> trace_;
  QTimer trace_timer_;
  QTimer pump_, monitor_, deadline_;
  QJsonObject pending_init_, expected_media_;
  std::function<lan::Local(const QString&)> select_route_ = lan::choose;
  QJsonObject rebinding_;
  qint64 route_serial_{};
  struct RouteRetry {
    lan::Local target;
    std::chrono::steady_clock::time_point after;
  };
  QList<RouteRetry> route_retries_;
  QByteArray input_;
  QString peer_, local_, session_;
  int prefix_{};
  unsigned index_{};
  std::shared_ptr<CastQueue> source_;
  CastMedia host_media_;
  CastPlaybackState playback_;
  CastPlaybackStats previous_;
  std::chrono::steady_clock::time_point last_feedback_{};
  qint64 sequence_{}, last_video_pts_{-1}, start_pts_{-1}, last_audio_pts_{-1};
  bool used_{}, preparing_{}, dynamic_{}, running_{}, waiting_{}, ready_{}, audio_unavailable_{};
  bool profile_selected_{};
};

}  // namespace hdrshot

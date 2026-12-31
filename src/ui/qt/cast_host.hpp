#pragma once
#include "application/recording_session.hpp"
#include "platform/qt/cast_transport.hpp"
#include "ui/qt/qt_recording_window_port.hpp"
#include "ui/qt/recording_audio_button.hpp"

#include <QFrame>
#include <QPointer>
#include <QElapsedTimer>

class QBoxLayout;
class QToolButton;
class QLabel;
class QScrollArea;

namespace hdrshot {
class QtWindowActivationPort;
class RecordingToolbarGrip;
class CastClock {
 public:
  void audience(bool watching, qint64 now) {
    if (watching == watching_) return;
    if (watching_) total_ += now - start_;
    start_ = now;
    watching_ = watching;
  }
  qint64 seconds(qint64 now) const {
    return watching_ ? (total_ + now - start_) / 1000 : std::max<qint64>(0, 600 - (now - start_) / 1000);
  }
  bool expired(qint64 now) const { return !watching_ && seconds(now) == 0; }
 private:
  bool watching_{};
  qint64 start_{}, total_{};
};

QToolButton* make_share_button(QWidget* parent);
QFrame* cast_separator(QWidget* parent);

class CastHost final : public QFrame {
 public:
  CastHost(QtRecordingWindowPort*, QtWindowActivationPort*);
  ~CastHost() override;
  void set_diagnostics(std::weak_ptr<DiagnosticsPort> port) { transport_.set_diagnostics(port, source); }
  void update_session(const RecordingSessionState&, QScreen*, QRect selection);
  void shutdown();
  std::function<void()> ready;
  std::function<void(bool)> stop;
  std::function<void(RecordingAudioAction)> audio_requested;
  std::shared_ptr<CastQueue> source{std::make_shared<CastQueue>()};
  bool live() const { return !invite_.isEmpty(); }
  [[nodiscard]] bool process_running() const;
  [[nodiscard]] QString failure() const { return failure_; }

 private:
  friend struct CastHostTestAccess;
  void closeEvent(QCloseEvent*) override;
  bool eventFilter(QObject*, QEvent*) override;
  struct Guest {
    QString id, name, ip;
    bool watching{}, decided{}, deferred{}, denying{};
    qint64 generation{};
    QString paused{};
  };
  struct Deadline {
    RecordingAudioScope scope{};
    quint64 page{}, revision{};
    qint64 at{};
  };
  bool prepare_bar(const RecordingSessionState&, QScreen*, QRect selection);
  bool present(QWidget&, CastWindowRole, QRect);
  bool exclude_control(QWidget&, CastWindowRole);
  void check_controls();
  bool stop_available() const;
  void withdraw(QWidget&, std::optional<CastWindowRegistration>&);
  void event_from_worker(const QJsonObject&);
  void refresh();
  void arrange_bar();
  void place_bar(QRect frame, bool dragged, bool anchors_changed = false);
  void update_status();
  void show_page(int page);
  void show_copy_result(bool copied);
  void update_list();
  QRect popup_geometry();
  void place_popup();
  void dismiss_page();
  void cancel_collapse();
  void arm_collapse(int delay);
  void expire(Deadline, qint64 now);
  bool has_requests() const;
  void finish(bool failed, QString reason = {});
  void decide(const QString& id, const QString& action);

  QtRecordingWindowPort* windows_;
  QtWindowActivationPort* activation_;
  const bool best_effort_;
  QPointer<QToolButton> stop_button_;
  std::function<bool(QWidget*)> protect_{protect_cast_window};
  QPointer<QScreen> screen_;
  RecordingAudioScope session_scope_{};
  SessionId attempt_{};
  DisplayId display_{};
  std::optional<CastWindowRegistration> bar_ticket_, popup_ticket_;
  CastTransport transport_;
  CastClock clock_;
  QElapsedTimer elapsed_;
  QTimer timer_;
  QList<Guest> guests_;
  QString invite_, failure_, format_, paused_;
  qint64 media_generation_{};
  QBoxLayout *bar_layout_, *status_row_, *controls_row_;
  RecordingToolbarGrip* grip_;
  QToolButton *invite_button_, *people_, *pending_;
  QLabel *scope_, *duration_;
  RecordingAudioButtons* audio_;
  std::unique_ptr<QFrame> popup_;
  QScrollArea* scroll_{};
  struct ListPosition {
    int preferred{}, applied{-1};
    bool bottom{};
    QPointer<QWidget> focus;
  } list_position_;
  QRect area_, selection_, bar_frame_;
  std::optional<QPoint> manual_origin_;
  bool started_{}, stopped_{}, english_{}, audio_unavailable_{};
  int page_{};
  quint64 page_revision_{}, list_revision_{}, timer_revision_{};
  QTimer collapse_;
  Deadline deadline_{};
};
}  // namespace hdrshot

#pragma once
#include "application/export_workflow.hpp"
#include <QFont>
#include <QFutureWatcher>
#include <QPalette>
#include <QPointer>
#include <QRect>
#include <QScreen>
#include <QTimer>
#include <deque>
#include <functional>
#include <optional>

class QLabel;
class QMenu;
class QPushButton;
class QWidget;
namespace hdrshot {
class DiagnosticsPort;
// Value snapshot: neither the originating widget nor capture display is needed
// after submit. A moved pin uses its current screen, not its frozen capture ID.
struct SaveFeedbackAnchor {
  QRect source_geometry;
  QPointer<QScreen> screen;
  QPalette palette;
  QFont font;
};
class SaveSuccessFeedback final : public QObject {
public:
  using ConfigureWindow = std::function<void(QWidget &)>;
  // Run on a worker. An empty result means the native request was submitted.
  using RevealFile = std::function<std::optional<Error>(const QString &)>;
  explicit SaveSuccessFeedback(QObject *parent = nullptr, ConfigureWindow configure = {},
                               RevealFile reveal = {});
  ~SaveSuccessFeedback() override;
  static SaveFeedbackAnchor capture(QWidget *source);
  void completed(const Result<ExportReceipt, Error> &, SaveFeedbackAnchor);
  void completed_video(std::string path, SaveFeedbackAnchor, bool chroma_fell_back = false);
  void set_capture_active(bool);
  void set_recording_active(bool);
  void set_diagnostics(DiagnosticsPort *port) { diagnostics_ = port; }
private:
  struct Message {
    QString path;
    SaveFeedbackAnchor anchor;
    bool video{};
    bool chroma_fell_back{};
    quint64 id{};
    QString warning{};
  };
  void enqueue(Message);
  void schedule_show();
  void show_next();
  void suspend_or_resume();
  void dismiss_current();
  void stop_timers();
  void update_timer(bool entering = false);
  bool pointer_inside() const;
  void reveal_current();
  void update_content();
  void place_current();
  void place_button();
  bool eventFilter(QObject *, QEvent *) override;
  // The head stays in the queue while visible, suspended or awaiting the shell.
  std::deque<Message> queue_;
  quint64 next_id_{};
  QPointer<QLabel> label_;
  QPushButton *open_folder_{};
  QPointer<QMenu> menu_;
  QFutureWatcher<std::optional<Error>> *pending_{};
  QTimer timer_;
  QTimer hover_check_;
  ConfigureWindow configure_window_;
  RevealFile reveal_file_;
  DiagnosticsPort *diagnostics_{};
  bool scheduled_{};
  bool capture_active_{};
  bool recording_active_{};
};
} // namespace hdrshot

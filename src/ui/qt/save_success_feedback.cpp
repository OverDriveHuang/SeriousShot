#include "ui/qt/save_success_feedback.hpp"
#include "ports/diagnostics_port.hpp"
#include "ui/qt/status_message_style.hpp"
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QCursor>
#include <QFileInfo>
#include <QLabel>
#include <QMenu>
#include <QPromise>
#include <QPushButton>
#include <QThreadPool>
#include <QVBoxLayout>
#include <QWindow>
#include <algorithm>
#include <utility>

namespace hdrshot {
namespace {
std::optional<Error> submit_reveal(const QString &path, const SaveSuccessFeedback::RevealFile &reveal,
                                   const QPromise<std::optional<Error>> &promise) {
  // Checking a removable or network volume can block as well as the shell call.
  const QFileInfo info(path);
  if (!info.isAbsolute() || !info.isFile())
    return Error{ErrorCode::object_not_found, "save_feedback", Retryability::after_user_action,
                 {{"reason", "saved_file_unavailable"}}};
  if (promise.isCanceled()) return {};
  if (!reveal)
    return Error{ErrorCode::precondition_failed, "save_feedback", Retryability::never,
                 {{"reason", "file_reveal_unavailable"}}};
  return reveal(path);
}
} // namespace

SaveSuccessFeedback::SaveSuccessFeedback(QObject *parent, ConfigureWindow configure, RevealFile reveal)
    : QObject(parent), configure_window_(std::move(configure)), reveal_file_(std::move(reveal)) {
  timer_.setSingleShot(true);
  timer_.setTimerType(Qt::PreciseTimer);
  timer_.setInterval(save_success_duration_ms);
  // A window shown beneath a stationary cursor may never receive a Leave.
  // Check only while it is visible and hovered, with dismissal stopped.
  hover_check_.setInterval(80);
  connect(&hover_check_, &QTimer::timeout, this, [this] { update_timer(); });
  connect(&timer_, &QTimer::timeout, this, [this] {
    if (menu_ || pending_ || pointer_inside()) update_timer();
    else dismiss_current();
  });
  connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen *removed) {
    if (!queue_.empty() && label_ && label_->isVisible() &&
        (!queue_.front().anchor.screen || queue_.front().anchor.screen == removed)) {
      queue_.front().anchor.screen = nullptr;
      place_current();
      update_timer();
    }
  });
}

SaveSuccessFeedback::~SaveSuccessFeedback() {
  if (pending_) pending_->cancel();
  if (menu_) menu_->close();
  if (label_) delete label_->window();
}

SaveFeedbackAnchor SaveSuccessFeedback::capture(QWidget *source) {
  if (source) source = source->window();
  if (!source) source = QApplication::activeWindow();
  SaveFeedbackAnchor result;
  result.palette = source ? source->palette() : QApplication::palette();
  result.font = source ? source->font() : QApplication::font();
  if (source) {
    result.source_geometry = source->frameGeometry();
    result.screen = source->screen();
  } else {
    result.screen = QGuiApplication::screenAt(QCursor::pos());
  }
  if (!result.screen) result.screen = QGuiApplication::primaryScreen();
  if (result.source_geometry.isEmpty() && result.screen)
    result.source_geometry = result.screen->availableGeometry();
  return result;
}

void SaveSuccessFeedback::completed(const Result<ExportReceipt, Error> &result,
                                    SaveFeedbackAnchor anchor) {
  if (!result) return;
  const auto *file = std::get_if<FileReceipt>(&result.value().destination);
  if (!file) return; // Cancellation is also a successful Result variant.
  enqueue({QString::fromStdString(file->exact_path), std::move(anchor)});
}

void SaveSuccessFeedback::completed_video(std::string path, SaveFeedbackAnchor anchor, bool chroma_fell_back) {
  enqueue({QString::fromStdString(path), std::move(anchor), true, chroma_fell_back});
}

void SaveSuccessFeedback::enqueue(Message message) {
  if (message.path.isEmpty()) return;
  message.id = ++next_id_;
  queue_.push_back(std::move(message));
  schedule_show();
}

void SaveSuccessFeedback::schedule_show() {
  if (queue_.empty() || capture_active_ || recording_active_ ||
      (label_ && label_->isVisible()) || scheduled_) return;
  scheduled_ = true;
  // Let capture completion hide/destroy its overlays before showing feedback.
  QTimer::singleShot(0, this, [this] { scheduled_ = false; show_next(); });
}

void SaveSuccessFeedback::show_next() {
  if (capture_active_ || recording_active_ || queue_.empty()) return;
  if (!label_) {
    // A translucent top-level QLabel omits its QSS background on Windows.
    // Keep native window attributes on a host and the existing style on a
    // normal child label, as in the capture editor's status message.
    auto *host = new QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint |
                            Qt::WindowStaysOnTopHint | Qt::WindowDoesNotAcceptFocus);
    host->setObjectName(QStringLiteral("saveSuccessFeedbackHost"));
#ifdef __APPLE__
    // Keep save feedback present when another application is in front.
    host->setAttribute(Qt::WA_MacAlwaysShowToolWindow);
#endif
    host->setAttribute(Qt::WA_ShowWithoutActivating);
    host->setAttribute(Qt::WA_TranslucentBackground);
    host->setAttribute(Qt::WA_QuitOnClose, false);
    host->setFocusPolicy(Qt::NoFocus);
    auto *layout = new QVBoxLayout(host);
    layout->setContentsMargins(0,0,0,0);
    label_ = new QLabel(host);
    layout->addWidget(label_);
    label_->setObjectName(QStringLiteral("saveSuccessFeedback"));
    label_->setFocusPolicy(Qt::NoFocus);
    label_->setTextFormat(Qt::PlainText);
    label_->setAlignment(Qt::AlignCenter);
    label_->setWordWrap(true);
    label_->installEventFilter(this);
    host->installEventFilter(this);
    open_folder_ = new QPushButton(label_);
    open_folder_->setObjectName(QStringLiteral("saveSuccessOpenFolder"));
    open_folder_->setFocusPolicy(Qt::NoFocus);
    open_folder_->setAutoDefault(false);
    open_folder_->setCursor(Qt::PointingHandCursor);
    connect(open_folder_, &QPushButton::clicked, this, &SaveSuccessFeedback::reveal_current);
  }
  update_content();
  if (configure_window_) configure_window_(*label_->window());
  label_->window()->show();
  update_timer();
}

void SaveSuccessFeedback::update_content() {
  const auto &current = queue_.front();
  label_->setPalette(current.anchor.palette);
  label_->setFont(current.anchor.font);
  label_->setTextInteractionFlags(current.video ? Qt::NoTextInteraction : Qt::TextSelectableByMouse);
  label_->setFocusPolicy(Qt::NoFocus);
  //% "Right-click to copy the full save path"
  const auto path_tip = qtTrId("capture.saved.path_tooltip");
  label_->setToolTip(current.video ? QString{} : path_tip);
  //% "Video saved\n%1"
  const auto video = qtTrId("recording.saved");
  //% "Saved to:\n%1"
  auto text = (current.video ? video : qtTrId("capture.saved.path")).arg(current.path);
  if (current.chroma_fell_back) {
    //% "Recorded in 4:2:0 because 4:4:4 was unavailable."
    text += QStringLiteral("\n") + qtTrId("recording.chroma_fallback_saved");
  }
  if (!current.warning.isEmpty()) text += QStringLiteral("\n") + current.warning;
  label_->setText(text);
  //% "Open Folder"
  open_folder_->setText(qtTrId("capture.saved.open_folder"));
  open_folder_->setEnabled(!pending_);
  open_folder_->setFont(current.anchor.font);
  const bool dark = current.anchor.palette.color(QPalette::Window).lightness() < 128;
  open_folder_->setStyleSheet(QStringLiteral(
      "QPushButton { color: %1; background: %2; border: 1px solid %3; border-radius: 5px;"
      " padding: 4px 12px; font-weight: 600; }"
      "QPushButton:hover { background: %4; } QPushButton:pressed { background: %5; }"
      "QPushButton:disabled { color: %3; }")
      .arg(dark ? "#FFFFFF" : "#171717", dark ? "#393939" : "#FFFFFF",
           dark ? "#999999" : "#777777", dark ? "#525252" : "#F3F3F3",
           dark ? "#262626" : "#DEDEDE"));
  open_folder_->adjustSize();
  label_->setStyleSheet(status_message_style(current.anchor.palette, !current.warning.isEmpty(),
                                             open_folder_->height() + 8));
  place_current();
}

void SaveSuccessFeedback::set_capture_active(bool active) {
  if (capture_active_ == active) return;
  capture_active_ = active;
  suspend_or_resume();
}

void SaveSuccessFeedback::set_recording_active(bool active) {
  if (recording_active_ == active) return;
  recording_active_ = active;
  suspend_or_resume();
}

void SaveSuccessFeedback::suspend_or_resume() {
  if (capture_active_ || recording_active_) {
    stop_timers();
    if (menu_) menu_->close();
    if (label_) label_->window()->hide();
    if (pending_) {
      pending_->cancel();
      pending_ = nullptr;
    }
  } else {
    schedule_show();
  }
}

void SaveSuccessFeedback::dismiss_current() {
  if (queue_.empty() || capture_active_ || recording_active_) return;
  stop_timers();
  if (label_) label_->window()->hide();
  queue_.pop_front();
  schedule_show();
}

bool SaveSuccessFeedback::pointer_inside() const {
  if (!label_ || !label_->isVisible()) return false;
  const auto *host = label_->window();
  return host->rect().contains(host->mapFromGlobal(QCursor::pos()));
}

void SaveSuccessFeedback::stop_timers() {
  timer_.stop();
  hover_check_.stop();
}

void SaveSuccessFeedback::update_timer(bool entering) {
  if (!label_ || !label_->isVisible() || capture_active_ || recording_active_ || menu_ || pending_) {
    stop_timers();
  } else if (entering || pointer_inside()) {
    timer_.stop();
    if (!hover_check_.isActive()) hover_check_.start();
  } else {
    hover_check_.stop();
    if (!timer_.isActive()) timer_.start();
  }
}

void SaveSuccessFeedback::reveal_current() {
  if (queue_.empty() || !label_ || !label_->isVisible() || menu_ || pending_ ||
      capture_active_ || recording_active_) return;
  stop_timers();
  open_folder_->setEnabled(false);
  const auto &current = queue_.front();
  auto *watcher = new QFutureWatcher<std::optional<Error>>(this);
  pending_ = watcher;
  connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, id = current.id] {
    watcher->deleteLater();
    if (watcher != pending_ || queue_.empty() || queue_.front().id != id) return;
    pending_ = nullptr;
    const auto failure = watcher->result();
    record_diagnostic_stage(diagnostics_, {}, {}, "save_feedback", "reveal",
                            failure ? "failure" : "submitted", {}, failure ? &*failure : nullptr);
    if (!failure) {
      dismiss_current();
      return;
    }
    //% "File unavailable. Check the path and try again."
    const auto unavailable = qtTrId("capture.saved.file_unavailable");
    //% "Could not open the folder. Check access and try again."
    queue_.front().warning = failure->code == ErrorCode::object_not_found
        ? unavailable : qtTrId("capture.saved.reveal_failed");
    update_content();
    update_timer();
  });
  QPromise<std::optional<Error>> promise;
  watcher->setFuture(promise.future());
  QThreadPool::globalInstance()->start(
      [promise = std::move(promise), reveal = reveal_file_, path = current.path]() mutable {
    promise.start();
    try {
      promise.addResult(submit_reveal(path, reveal, promise));
    } catch (...) {
      promise.addResult(std::optional<Error>{Error{ErrorCode::dialog_failed, "save_feedback",
          Retryability::after_user_action, {{"reason", "file_reveal_exception"}}}});
    }
    promise.finish();
  });
}

void SaveSuccessFeedback::place_current() {
  auto *screen = queue_.front().anchor.screen.data();
  if (!screen || !QGuiApplication::screens().contains(screen))
    screen = QGuiApplication::primaryScreen();
  if (!screen || !label_) return;
  const auto available = screen->availableGeometry().adjusted(8, 8, -8, -8);
  auto *host = label_->window();
  const int width = std::max(1, std::min(720, available.width()));
  label_->setMinimumWidth(std::min(360, width));
  label_->setMaximumWidth(width);
  label_->setMaximumHeight(std::max(1, available.height()));
  host->setMinimumWidth(std::min(360, width));
  host->setMaximumWidth(width);
  host->setMaximumHeight(std::max(1, available.height()));
  host->adjustSize();
  place_button();
  const auto source = queue_.front().anchor.source_geometry;
  int x = source.center().x() - host->width() / 2;
  int y = source.top() - host->height() - 10;
  if (y < available.top()) y = source.top() + 10;
  x = std::clamp(x, available.left(), std::max(available.left(), available.right() - host->width() + 1));
  y = std::clamp(y, available.top(), std::max(available.top(), available.bottom() - host->height() + 1));
  host->winId();
  if (host->windowHandle()) host->windowHandle()->setScreen(screen);
  host->move(x, y);
}

void SaveSuccessFeedback::place_button() {
  open_folder_->move((label_->width() - open_folder_->width()) / 2,
                     label_->height() - open_folder_->height() - 9);
}

bool SaveSuccessFeedback::eventFilter(QObject *object, QEvent *event) {
  if (label_ && object == label_->window()) {
    // A parent receives only the outer boundary transitions. Crossing from
    // text into the button must not restart the countdown.
    // Enter can precede the global cursor update. Stop the old countdown
    // immediately and let the hover check reconcile the position later.
    if (event->type() == QEvent::Enter) update_timer(true);
    else if (event->type() == QEvent::Leave || event->type() == QEvent::Move ||
             event->type() == QEvent::Resize || event->type() == QEvent::ScreenChangeInternal)
      update_timer();
  }
  if (object == label_ && open_folder_ && event->type() == QEvent::Resize)
    place_button();
  if (object == label_ && event->type() == QEvent::ContextMenu && !queue_.empty() &&
      !queue_.front().video && label_->isVisible() && !menu_ && !pending_) {
    stop_timers();
    const auto id = queue_.front().id;
    QPointer<SaveSuccessFeedback> self(this);
    QMenu menu;
    menu_ = &menu;
    //% "Copy full save path"
    auto *copy = menu.addAction(qtTrId("capture.saved.copy_path"));
    auto *context = static_cast<QContextMenuEvent *>(event);
    auto *chosen = menu.exec(context->globalPos());
    if (!self) return true;
    menu_ = nullptr;
    if (!queue_.empty() && queue_.front().id == id && label_ && label_->isVisible()) {
      if (chosen == copy) QApplication::clipboard()->setText(queue_.front().path);
      if (self) update_timer();
    }
    return true;
  }
  return QObject::eventFilter(object, event);
}
} // namespace hdrshot

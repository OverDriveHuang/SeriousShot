#include "ui/qt/pinned_screenshot_window.hpp"
#include "ui/qt/pinned_screenshot_preview.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/source_presentation_controller.hpp"
#include "ui/qt/toolbar_symbol_button.hpp"
#include "ui/qt/toolbar_style.hpp"
#include "ui/qt/pinned_window_style.hpp"
#include <QPainter>
#include <QApplication>
#include <QCloseEvent>
#include <QCursor>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QResizeEvent>
#include <QScreen>
#include <QStyleHints>
#include <QTouchEvent>
#include <QWheelEvent>
#include <QWindow>
#include <algorithm>
#include <cmath>

namespace hdrshot {
namespace {
constexpr int minimum_window_width = minimum_pinned_screenshot_short_edge;
constexpr int minimum_window_height = 100;
// A late tail from a previous gesture must not end a newer gesture or its
// momentum. Each stream has its own clock. Qt can omit timestamps or split
// a single event into two samples with the same timestamp.
bool accept_timestamp(quint64 &latest, quint64 stamp, bool begin) {
  if (!begin && stamp && stamp<latest) return false;
  if (begin || stamp) latest=stamp;
  return true;
}
class WindowGrip final : public QWidget {
public:
  explicit WindowGrip(QWidget *parent) : QWidget(parent) { setMouseTracking(true); }
protected:
  void paintEvent(QPaintEvent *) override {
    QPainter painter(this);
    painter.setPen(QColor(palette().color(QPalette::Window).lightness()<128 ? "#858B94" : "#767E89"));
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen = painter.pen(); pen.setWidthF(1.7);
    pen.setCapStyle(Qt::RoundCap); pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    // Match the approved Lucide move SVG: 24-unit viewBox displayed at 22 px.
    // https://github.com/lucide-icons/lucide/blob/main/icons/move.svg
    painter.translate(width()/2.-11.,height()/2.-11.);
    painter.scale(22./24.,22./24.);
    painter.drawLine(QPointF(12,2),QPointF(12,22));
    painter.drawLine(QPointF(2,12),QPointF(22,12));
    QPainterPath heads;
    heads.moveTo(15,19);heads.lineTo(12,22);heads.lineTo(9,19);
    heads.moveTo(19,9);heads.lineTo(22,12);heads.lineTo(19,15);
    heads.moveTo(5,9);heads.lineTo(2,12);heads.lineTo(5,15);
    heads.moveTo(9,5);heads.lineTo(12,2);heads.lineTo(15,5);
    painter.drawPath(heads);
  }
};
}

QRect PinnedScreenshotWindow::initial_geometry(QSize image, int short_edge,
                                               QRect available) {
  const double factor = double(short_edge) / std::max(1, std::min(image.width(), image.height()));
  QSize size(std::max(minimum_window_width, int(std::lround(image.width() * factor))),
             std::max(minimum_window_height, int(std::lround(image.height() * factor))));
  size.scale(available.size() - QSize(16, 16), Qt::KeepAspectRatio);
  // scale() may upscale; only constrain oversize windows.
  QSize requested(std::max(minimum_window_width, int(std::lround(image.width() * factor))),
                  std::max(minimum_window_height, int(std::lround(image.height() * factor))));
  if (requested.width() <= available.width()-16 && requested.height() <= available.height()-16)
    size = requested;
  size.setWidth(std::max(std::min(minimum_window_width, available.width()), size.width()));
  return QRect(QPoint(available.right()-size.width()-7, available.top()+8), size);
}
PinnedScreenshotWindow::PinnedScreenshotWindow(analysis::Input input,
    PinnedScreenshotDefaults defaults, QWidget *parent)
    : QWidget(parent, Qt::Window | Qt::FramelessWindowHint), input_(std::move(input)) {
  setObjectName("pinnedScreenshotWindow");
  //% "Pinned Screenshot — SeriousShot"
  setWindowTitle(qtTrId("pinned.title"));
  setAttribute(Qt::WA_ShowWithoutActivating);
  setFocusPolicy(Qt::NoFocus);
  setMinimumSize(minimum_window_width, minimum_window_height);
  setMouseTracking(true);
  source_ = new AnalyzerSourceView(this);
  source_->setObjectName("pinnedSource");
  source_->setFocusPolicy(Qt::NoFocus);
  source_->set_source_size({int(input_.source->size_px().width), int(input_.source->size_px().height)});
  source_->set_tools(false, false, false);
  source_->view_changed = [this] { restore_cursors(); schedule_present(); };
  source_->gesture_changed = [this](bool active) { gesture_changed(active); };

  return_timer_.setTimerType(Qt::PreciseTimer);
  return_timer_.setInterval(16);
  connect(&return_timer_, &QTimer::timeout, this, [this] {
    const auto at=source_->transform().pan;
    update_pan({horizontal_.advance(at.x()),vertical_.advance(at.y())});
  });
  unphased_timer_.setSingleShot(true);
  unphased_timer_.setInterval(120);
  connect(&unphased_timer_, &QTimer::timeout, this, &PinnedScreenshotWindow::release_pan);

  toolbar_ = new QFrame(this);
  toolbar_->setObjectName("pinnedToolbar");
  toolbar_->setAttribute(Qt::WA_NativeWindow);
  toolbar_->setMouseTracking(true);  // The native bar covers the window's top resize strip.
  auto *row = new QHBoxLayout(toolbar_);
  row->setContentsMargins(toolbar_style::horizontal_margin, toolbar_style::vertical_margin, toolbar_style::horizontal_margin, toolbar_style::vertical_margin);
  row->setSpacing(toolbar_style::spacing);
  toolbar_->setCursor(Qt::ArrowCursor);
  auto plain = [&](const char *name, QString text, QString tip) {
    auto *b = new QToolButton(toolbar_);
    b->setObjectName(name); b->setText(text); b->setToolTip(tip);
    b->setFixedSize(toolbar_style::button_size,toolbar_style::button_size); b->setFocusPolicy(Qt::NoFocus); row->addWidget(b);
    return b;
  };
  auto *fit = plain("pinFit",
      //% "Fit"
      qtTrId("pinned.fit"),
      //% "Fit to window"
      qtTrId("pinned.fit_hint"));
  fit->setCheckable(true); fit->setChecked(true);
  connect(fit, &QToolButton::clicked, this, [this] {
    trackpad_.interrupt();
    stop_pan();
    source_->fit();
  });
  //% "Actual size"
  auto *one = plain("pinOneToOne", "1:1", qtTrId("pinned.actual_size"));
  one->setCheckable(true);
  connect(one, &QToolButton::clicked, this, [this] {
    trackpad_.interrupt();
    stop_pan();
    source_->zoom_at(QPointF(source_->width()/2., source_->height()/2.), 1./source_->effective_scale());
  });
  auto separator = [&] {
    auto *line = new QFrame(toolbar_); line->setObjectName("pinSeparator");
    line->setProperty("toolbarSeparator", true);
    line->setFixedSize(toolbar_style::separator_width,toolbar_style::separator_height); row->addWidget(line);
  };
  separator();
  grip_ = new WindowGrip(toolbar_);
  grip_->setObjectName("pinWindowGrip");
  //% "Drag to move pinned window"
  grip_->setToolTip(qtTrId("pinned.move_hint"));
  grip_->setCursor(Qt::SizeAllCursor); grip_->setMinimumWidth(0);
  row->addWidget(grip_, 1);
  separator();
  auto symbol = [&](const char *name, ToolbarSymbol icon, QString tip) {
    auto *b = new ToolbarSymbolButton(icon, true, toolbar_);
    b->setObjectName(name); b->setToolTip(tip); b->setFixedSize(toolbar_style::button_size,toolbar_style::button_size);
    b->setFocusPolicy(Qt::NoFocus); row->addWidget(b); return b;
  };
  auto action = [&](QToolButton *b, UiCommand command) {
    connect(b, &QToolButton::clicked, this, [this, command] {
      if (!busy_ && action_requested) action_requested(command);
    });
    b->setProperty("pinOperation", true);
  };
  //% "Open in Analyzer"
  auto *analyze = symbol("pinAnalyze", ToolbarSymbol::analyze, qtTrId("pinned.analyze"));
  analyze->setProperty("analysisAction", true); action(analyze, UiCommand::analyze);
  separator();
  //% "Save. Right-click for Save As."
  auto *save = symbol("pinSave", ToolbarSymbol::save, qtTrId("pinned.save_hint"));
  action(save, UiCommand::save_default);
  //% "Save options"
  auto *arrow = plain("pinSaveMenu", QString(), qtTrId("pinned.save_options"));
  arrow->setArrowType(Qt::DownArrow); // Native glyph, independent of font coverage.
  arrow->setFixedWidth(16); arrow->setProperty("pinOperation", true);
  // Save and its dropdown form one control; outer spacing matches capture.
  row->removeWidget(save); row->removeWidget(arrow);
  auto *save_group = new QWidget(toolbar_);
  auto *save_row = new QHBoxLayout(save_group);
  save_row->setContentsMargins(0,0,0,0); save_row->setSpacing(0);
  save_row->addWidget(save); save_row->addWidget(arrow);
  row->addWidget(save_group);
  auto menu = [this, save] {
    if (busy_) return;
    menu_open_ = true; reveal_toolbar();
    const QPointer<PinnedScreenshotWindow> guard(this);
    QMenu popup;
    //% "Save"
    auto *save_default = popup.addAction(qtTrId("pinned.save"));
    //% "Save As…"
    auto *save_as = popup.addAction(qtTrId("pinned.save_as"));
    auto *chosen = popup.exec(save->mapToGlobal(QPoint(0,save->height())));
    if (!guard || closed_) return;
    menu_open_ = false;
    if (chosen && action_requested) action_requested(chosen == save_as ? UiCommand::save_as : UiCommand::save_default);
    (void)save_default;
    if (!guard || closed_) return;
    if (!rect().contains(mapFromGlobal(QCursor::pos()))) hide_timer_.start();
  };
  connect(arrow, &QToolButton::clicked, this, menu);
  save->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(save, &QWidget::customContextMenuRequested, this, [menu](QPoint) { menu(); });
  //% "Copy"
  auto *copy = symbol("pinCopy", ToolbarSymbol::copy, qtTrId("pinned.copy"));
  copy->setProperty("primary", true); action(copy, UiCommand::copy_and_close);
  separator();
  //% "Always on top"
  topmost_ = symbol("pinTopmost", ToolbarSymbol::pin, qtTrId("pinned.topmost"));
  topmost_->setCheckable(true); topmost_->setChecked(defaults.always_on_top);
  connect(topmost_, &QToolButton::toggled, this, [this](bool checked) {
    if (topmost_changed) topmost_changed(checked);
  });
  separator();
  //% "Collapse pinned window"
  collapse_ = symbol("pinCollapse", ToolbarSymbol::panel_top_close, qtTrId("pinned.collapse"));
  collapse_->setAccessibleName(collapse_->toolTip());
  preview_ = new PinnedScreenshotPreview(*this,*collapse_,input_);
  connect(collapse_, &QToolButton::clicked, this, [this] { set_collapsed(!collapsed_); });
  //% "Close pinned window"
  auto *close = symbol("pinClose", ToolbarSymbol::cancel, qtTrId("pinned.close"));
  close->setProperty("cancelAction", true);
  connect(close, &QToolButton::clicked, this, &QWidget::close);
  status_ = new QLabel(this); status_->setObjectName("pinStatus");
  status_->setAttribute(Qt::WA_NativeWindow); status_->setWordWrap(true); status_->hide();

  hide_timer_.setSingleShot(true); hide_timer_.setInterval(650);
  connect(&hide_timer_, &QTimer::timeout, this, [this] {
    if (!collapsed_ && !menu_open_ && !moving_ && !resizing_ && !source_->dragging()) toolbar_->hide();
  });
  presentation_ = new SourcePresentationController(*this, *source_, [this] {
    SourcePresentationOptions options;
    options.settings.working_space = input_.is_hdr ? analysis::WorkingSpace::display_p3_pq :
                                                    analysis::WorkingSpace::display_p3_sdr;
    return options;
  }, [this](analysis::SourceView view, std::uintptr_t surface) {
    if (!present_requested)
      return false;
    source_->presentation_widget()->setFocusPolicy(Qt::NoFocus);
    if (toolbar_->isVisible()) toolbar_->raise();
    present_requested(std::move(view), surface);
    return true;
  }, [this] { return bool(present_requested); });
  // Observe native children for host drags. Their existing forwarder sends
  // gestures to Source, where this window can classify them exactly once.
  qApp->installEventFilter(this);
  update_theme();
  resize(533,400);
}
PinnedScreenshotWindow::~PinnedScreenshotWindow() {
  closed_ = true;
  delete preview_; preview_=nullptr;
  cancel_interaction();
  qApp->removeEventFilter(this);
  hide_timer_.stop();
  presentation_->stop();
  source_->view_changed = {};
  source_->gesture_changed = {};
}
bool PinnedScreenshotWindow::always_on_top() const { return topmost_->isChecked(); }
void PinnedScreenshotWindow::set_busy(bool busy) {
  busy_ = busy;
  if (busy) export_status_.begin_delivery();
  // Block duplicate requests without flashing every operation's disabled icon.
  // Both action callbacks and the save menu check busy_ before dispatch.
}
void PinnedScreenshotWindow::finish_export(bool delivered) {
  set_busy(false);
  if (export_status_.finish_delivery(delivered)) update_error(false);
}
void PinnedScreenshotWindow::finish_analysis(const QString &error) {
  set_busy(false);
  if (error.isEmpty() && analysis_error_.isEmpty()) return;
  analysis_error_ = error;
  update_error(!error.isEmpty());
}
void PinnedScreenshotWindow::show_delivery_error(const QString &message) {
  export_status_.fail_delivery(message);
  update_error();
}
void PinnedScreenshotWindow::show_error(QString message) {
  action_error_ = std::move(message);
  update_error();
}
void PinnedScreenshotWindow::update_error(bool reveal) {
  if (closed_) return;
  const auto message = export_status_.message(action_error_, analysis_error_);
  status_->setProperty("displayError", export_status_.has_display_error() &&
      !export_status_.has_delivery_error() && action_error_.isEmpty() && analysis_error_.isEmpty());
  if (message.isEmpty()) {
    expanded_status_visible_ = false;
    status_->clear();
    status_->hide();
    if (collapsed_) expanded_minimum_size_.setHeight(minimum_window_height);
    else setMinimumHeight(minimum_window_height);
    return;
  }
  status_->setText(message);
  if (collapsed_ && !reveal) return;
  set_collapsed(false);
  layout_status(true);
  status_->show(); status_->raise(); toolbar_->raise();
}
void PinnedScreenshotWindow::set_preflight_error(QString message) {
  if (message.isEmpty() && export_status_.preflight.isEmpty()) return;
  export_status_.preflight = std::move(message);
  update_error(!export_status_.preflight.isEmpty());
}
void PinnedScreenshotWindow::set_display_binding_error(const QString &message) {
  if (export_status_.display_binding == message) return;
  export_status_.display_binding = message;
  update_error(!message.isEmpty());
}
void PinnedScreenshotWindow::show_display_error(QString message) {
  export_status_.display = std::move(message);
  update_error();
}
void PinnedScreenshotWindow::clear_display_error() {
  if (export_status_.display.isEmpty()) return;
  export_status_.display.clear();
  update_error(false);
}
void PinnedScreenshotWindow::reveal_toolbar() {
  hide_timer_.stop(); toolbar_->show(); toolbar_->raise();
}
void PinnedScreenshotWindow::gesture_changed(bool active) {
  restore_cursors();
  if (active) reveal_toolbar();
  else if (!rect().contains(mapFromGlobal(QCursor::pos()))) hide_timer_.start();
}
void PinnedScreenshotWindow::set_collapsed(bool collapsed) {
  if (closed_ || collapsed_ == collapsed) return;
  preview_->dismiss();
  cancel_interaction();
  if (collapsed) {
    expanded_size_ = size();
    expanded_minimum_size_ = minimumSize();
    expanded_maximum_size_ = maximumSize();
    expanded_source_geometry_ = source_->geometry();
    expanded_status_visible_ = !status_->isHidden();
    collapsed_ = true;
    // Hide before resizing: Source keeps its real viewport and Fit/pan state,
    // while the existing presentation controller cancels pending hidden draws.
    source_->hide();
    status_->hide();
    setFixedSize(width(), toolbar_->height());
  } else {
    setMinimumSize(expanded_minimum_size_);
    setMaximumSize(expanded_maximum_size_);
    resize(expanded_size_);
    collapsed_ = false;
    source_->setGeometry(expanded_source_geometry_);
    // Preserve the moved bar's position. Only keep toolbar entry points inside
    // the current available screen; the image body does not force relocation.
    auto *target = QGuiApplication::screenAt(toolbar_->mapToGlobal(toolbar_->rect().center()));
    if (!target) target = screen();
    if (target) {
      const auto available = target->availableGeometry();
      const auto entries = toolbar_->geometry();
      const int left = available.left() - entries.left();
      const int top = available.top() - entries.top();
      const int right = std::max(left, available.right() - entries.right());
      const int bottom = std::max(top, available.bottom() - entries.bottom());
      move(std::clamp(x(), left, right), std::clamp(y(), top, bottom));
    }
    source_->show();
    if (expanded_status_visible_) {
      layout_status(true);
      status_->show(); status_->raise();
    }
  }
  for (const auto *name : {"pinFit", "pinOneToOne"})
    toolbar_->findChild<QToolButton *>(name)->setEnabled(!collapsed_);
  collapse_->set_symbol(collapsed_ ? ToolbarSymbol::panel_top_open : ToolbarSymbol::panel_top_close);
  //% "Collapse pinned window"
  collapse_->setToolTip(collapsed_ ? QString() : qtTrId("pinned.collapse"));
  collapse_->setAccessibleName(collapsed_ ?
      //% "Expand pinned window"
      qtTrId("pinned.expand") :
      //% "Collapse pinned window"
      qtTrId("pinned.collapse"));
  collapse_->setProperty("thumbnailMode",collapsed_);
  preview_->set_collapsed(collapsed_);
  update_theme();
  restore_cursors();
  reveal_toolbar();
  if (!collapsed_) {
    schedule_present();
    if (!rect().contains(mapFromGlobal(QCursor::pos()))) hide_timer_.start();
  }
}
void PinnedScreenshotWindow::layout_status(bool ensure_height) {
  const int top = toolbar_->geometry().bottom() + 9;
  const int desired_height = std::max(56, status_->heightForWidth(std::max(1, width()-16)));
  const int required = std::max(minimum_window_height, top + desired_height + 8);
  if (minimumHeight() != required) setMinimumHeight(required);
  int bottom = height();
  auto *target = QGuiApplication::screenAt(toolbar_->mapToGlobal(toolbar_->rect().center()));
  if (!target) target = screen();
  if (target) {
    const auto available = target->availableGeometry();
    // Keep a newly revealed error and the toolbar reachable together. Do
    // not move a large pin just to keep its entire image on a single screen.
    if (ensure_height && y()+required > available.bottom()+1)
      move(x(),std::max(available.top(),available.bottom()+1-required));
    bottom = std::min(bottom,available.bottom()+1-y());
  }
  status_->setGeometry(8, std::max(top, bottom-desired_height-8), width()-16, desired_height);
}
void PinnedScreenshotWindow::schedule_present() {
  if (toolbar_) {
    if (auto *fit=toolbar_->findChild<QToolButton *>("pinFit")) fit->setChecked(source_->transform().fit);
    if (auto *one=toolbar_->findChild<QToolButton *>("pinOneToOne"))
      one->setChecked(!source_->transform().fit && std::abs(source_->effective_scale()-1.)<1e-6);
  }
  refresh_presentation();
}
analysis::SourceView PinnedScreenshotWindow::presentation_view() const {
  return presentation_->view();
}
void PinnedScreenshotWindow::refresh_presentation() {
  if (!closed_ && presentation_)
    presentation_->request_present();
}
void PinnedScreenshotWindow::resizeEvent(QResizeEvent *e) {
  QWidget::resizeEvent(e);
  if (!collapsed_) source_->setGeometry(rect());
  toolbar_->setGeometry(0,0,width(), toolbar_style::button_size + 2*toolbar_style::vertical_margin);
  if (horizontal_.edge || vertical_.edge || trackpad_.momentum!=Trackpad::Momentum::none) {
    trackpad_.interrupt();
    stop_pan(true);
  }
  if (status_->isVisible()) layout_status(e->oldSize().width() > width());
  toolbar_->raise(); schedule_present();
}
void PinnedScreenshotWindow::showEvent(QShowEvent *e) {
  QWidget::showEvent(e); schedule_present();
  reveal_toolbar();
  if (!collapsed_ && !rect().contains(mapFromGlobal(QCursor::pos()))) hide_timer_.start();
}
void PinnedScreenshotWindow::closeEvent(QCloseEvent *e) {
  cancel_interaction();
  closed_ = true; presentation_->stop(); hide_timer_.stop();
  QWidget::closeEvent(e);
}
void PinnedScreenshotWindow::changeEvent(QEvent *e) {
  QWidget::changeEvent(e);
  if (e->type()==QEvent::PaletteChange) update_theme();
}
void PinnedScreenshotWindow::update_theme() {
  if (!toolbar_) return;
  const bool dark = palette().color(QPalette::Window).lightness()<128;
  toolbar_->setStyleSheet(toolbar_style::sheet(dark) + QString(
      "QToolButton:disabled { color:%1; background:transparent; border-color:transparent; }")
      .arg(dark ? "#80848B" : "#9CA0A5"));
  for (auto *b:toolbar_->findChildren<QToolButton *>()) b->setProperty("darkTheme",dark);
  collapse_->setStyleSheet(collapsed_ ? QString(
      "QToolButton {background:%1;} QToolButton:hover {background:%2;border-color:%3;}")
      .arg(dark?"#171B22":"#E0E3E8",dark?"#4D525A":"#DDE0E5",dark?"#A5AFBE":"#6A727E") : QString{});
  status_->setStyleSheet(dark?"background:#25282D;color:#FFB8B8;padding:6px;":
                            "background:#F6F7F9;color:#A52020;padding:6px;");
}
bool PinnedScreenshotWindow::image_fully_visible() const {
  // Use Source's current geometry, including pan, for both routing and cursors.
  // The tolerance only absorbs floating-point noise on an exactly fitted edge.
  constexpr double epsilon = 1e-6;
  return QRectF(source_->rect()).adjusted(-epsilon,-epsilon,epsilon,epsilon)
      .contains(source_->image_rect());
}
void PinnedScreenshotWindow::cancel_interaction() {
  trackpad_.interrupt();
  stop_pan(!closed_);
  moving_ = resizing_ = false;
  resize_edges_ = {};
  if (QWidget::mouseGrabber()==this) releaseMouse();
  source_->cancel_gesture();
  restore_cursors();
}
void PinnedScreenshotWindow::restore_cursors() {
  // Edge cursors are temporary, never the inherited cursor for image children.
  Qt::CursorShape shape = moving_ ? Qt::SizeAllCursor : Qt::ArrowCursor;
  if (resizing_) {
    const bool horizontal = resize_edges_ & (Qt::LeftEdge|Qt::RightEdge);
    const bool vertical = resize_edges_ & (Qt::TopEdge|Qt::BottomEdge);
    shape = horizontal && vertical ?
      (((resize_edges_&Qt::LeftEdge)&&(resize_edges_&Qt::TopEdge)) ||
       ((resize_edges_&Qt::RightEdge)&&(resize_edges_&Qt::BottomEdge)) ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor) :
      (horizontal ? Qt::SizeHorCursor : Qt::SizeVerCursor);
  }
  setCursor(shape);
  source_->setCursor(moving_ || resizing_ ? shape : source_->dragging() ?
      Qt::ClosedHandCursor : image_fully_visible() ? Qt::SizeAllCursor : Qt::OpenHandCursor);
  if (auto *surface = source_->findChild<QWidget *>("analyzerSourceSurface")) surface->unsetCursor();
  toolbar_->setCursor(moving_ || resizing_ ? shape : Qt::ArrowCursor);
  grip_->setCursor(Qt::SizeAllCursor);
}
bool PinnedScreenshotWindow::Trackpad::active() const {
  return native==Stream::active || scroll==Stream::active;
}
void PinnedScreenshotWindow::Trackpad::interrupt() {
  // A drag can be followed by either stream's updates without a fresh Begin.
  *this={};
  native=scroll=Stream::suppressed;
}
void PinnedScreenshotWindow::Trackpad::begin(Stream &stream) {
  // A new Begin on the same stream recovers a missing End. An overlapping
  // stream joins the current decision, even if it starts with an empty event.
  end(stream);
  if (!active()) momentum=Momentum::none;
  stream=Stream::active;
}
void PinnedScreenshotWindow::Trackpad::end(Stream &stream) {
  stream=Stream::idle;
  if (!active()) {
    intent=Intent::pending;
    magnification=1.;
  }
}
bool PinnedScreenshotWindow::Trackpad::lock(Intent requested) {
  if (intent==Intent::pending) intent=requested;
  return intent==requested;
}
bool PinnedScreenshotWindow::Trackpad::pinch(double factor) {
  if (intent==Intent::pan || !std::isfinite(factor) || factor<=0. || factor==1.) return false;
  if (intent==Intent::pending) {
    // Accumulate slow pinches. Apply only the crossing frame, then track
    // every increment in either direction without another dead zone.
    constexpr double threshold=1.03;
    magnification*=factor;
    if (magnification<threshold && magnification>1./threshold) return false;
  }
  return lock(Intent::pinch);
}
void PinnedScreenshotWindow::update_pan(QPointF delta) {
  if (horizontal_.returning() || vertical_.returning()) {
    if (!return_timer_.isActive()) return_timer_.start();
  } else {
    return_timer_.stop();
  }
  // Even a zero pan_by() would switch a fitted image to manual zoom.
  if (!delta.isNull()) source_->pan_by(delta);
}
void PinnedScreenshotWindow::pan(QPointF delta, bool momentum) {
  if (delta.isNull()) return;
  if (!momentum) {
    horizontal_.stopped=horizontal_.returning() && delta.x()==0.;
    vertical_.stopped=vertical_.returning() && delta.y()==0.;
  }
  const auto at=source_->transform().pan;
  const auto image=source_->image_rect();
  const auto x=PinnedPanRange::for_view(source_->width(),image.width());
  const auto y=PinnedPanRange::for_view(source_->height(),image.height(),toolbar_->geometry().bottom()+1);
  update_pan({horizontal_.move(at.x(),delta.x(),x,momentum),
              vertical_.move(at.y(),delta.y(),y,momentum)});
}
void PinnedScreenshotWindow::release_pan() {
  if (trackpad_.active() || (!horizontal_.needs_return() && !vertical_.needs_return())) return;
  const bool immediate=reduced_motion && reduced_motion();
  const auto at=source_->transform().pan;
  update_pan({horizontal_.release(at.x(),immediate),vertical_.release(at.y(),immediate)});
}
void PinnedScreenshotWindow::stop_pan(bool settle) {
  trackpad_.momentum=Trackpad::Momentum::none;
  unphased_timer_.stop();
  QPointF delta;
  if (settle && (horizontal_.edge || vertical_.edge)) {
    // A resize may have changed the legal endpoint. Never clamp an axis
    // that only the mouse or a zoom anchor has displaced.
    const auto at=source_->transform().pan;
    const auto image=source_->image_rect();
    if (horizontal_.edge)
      delta.setX(PinnedPanRange::for_view(source_->width(),image.width()).nearest(at.x())-at.x());
    if (vertical_.edge)
      delta.setY(PinnedPanRange::for_view(source_->height(),image.height(),toolbar_->geometry().bottom()+1)
                     .nearest(at.y())-at.y());
  }
  horizontal_={};
  vertical_={};
  update_pan(delta);
}
bool PinnedScreenshotWindow::handle_gesture(QEvent *event) {
  const bool host_drag=moving_ || resizing_;
  const auto kind=event->type();
  if (kind==QEvent::TouchBegin || kind==QEvent::TouchUpdate ||
      kind==QEvent::TouchEnd || kind==QEvent::TouchCancel) {
#ifdef Q_OS_MACOS
    // AppKit already recognizes scrolling and magnification. Raw indirect
    // contacts would apply a second, independent two-point transform.
    if (static_cast<QTouchEvent *>(event)->deviceType()==QInputDevice::DeviceType::TouchPad)
      return true;
#endif
    // A second direct contact must still supersede a *synthesized* press
    // from the first contact, including on external Windows touchscreens.
    if (host_drag || source_->physical_drag() || collapsed_) return true;
    if (kind==QEvent::TouchBegin) {
      trackpad_.interrupt();
      stop_pan();
    }
    return false;
  }
  if (kind!=QEvent::NativeGesture && kind!=QEvent::Wheel) return false;
  if (host_drag || source_->dragging() || collapsed_) {
    trackpad_.interrupt();
    stop_pan();
    return true;
  }

  using Stream=Trackpad::Stream;
  using Intent=Trackpad::Intent;
  using Momentum=Trackpad::Momentum;
  auto &pad=trackpad_;
  if (kind==QEvent::NativeGesture) {
    const auto &e=*static_cast<QNativeGestureEvent *>(event);
    if (!accept_timestamp(pad.native_timestamp,e.timestamp(),e.gestureType()==Qt::BeginNativeGesture))
      return true;
    pad.scroll_begin_timestamp.reset();
    if (e.gestureType()==Qt::BeginNativeGesture) {
      pad.begin(pad.native);
    } else if (e.gestureType()==Qt::EndNativeGesture) {
      const bool ending=pad.native==Stream::active;
      pad.end(pad.native);
      if (ending) release_pan();
    } else if (pad.native!=Stream::suppressed) {
      if (e.gestureType()==Qt::PanNativeGesture && !e.delta().isNull()) {
        if (pad.native==Stream::idle) pad.begin(pad.native);
        if (pad.lock(Intent::pan)) pan(e.delta());
      } else if (e.gestureType()==Qt::ZoomNativeGesture) {
        if (pad.native==Stream::idle) pad.begin(pad.native);
        if (pad.pinch(1.+e.value())) {
          stop_pan();
          source_->zoom_at(e.position(),1.+e.value());
        }
      }
    }
    return true;
  }

  const auto &wheel=*static_cast<QWheelEvent *>(event);
  const auto phase=wheel.phase();
  const auto intent=wheel.modifiers().testFlag(Qt::ControlModifier) ? Intent::pinch : Intent::pan;
  const auto delta=wheel.pixelDelta().isNull() ? wheel.angleDelta() : wheel.pixelDelta();
  const bool moving=intent==Intent::pinch ? delta.y()!=0 : !delta.isNull();
  const auto pan_delta=AnalyzerSourceView::wheel_pan_delta(wheel.pixelDelta(),wheel.angleDelta());
  if (phase!=Qt::NoScrollPhase && !accept_timestamp(pad.scroll_timestamp,wheel.timestamp(),phase==Qt::ScrollBegin))
    return true;
  // Qt can split one wheel event into two adjacent axes with the same
  // phase and timestamp. A later independent Begin must still recover.
  if (phase==Qt::ScrollBegin && pad.scroll_begin_timestamp!=wheel.timestamp()) {
    pad.begin(pad.scroll);
    pad.scroll_begin_timestamp=wheel.timestamp();
  } else {
    pad.scroll_begin_timestamp.reset();
  }
  if (phase==Qt::NoScrollPhase) {
    bool discrete=wheel.pixelDelta().isNull();
#ifdef Q_OS_MACOS
    // Cocoa also estimates pixels for detented wheels. The device object
    // may be shared with a touchpad, but the event source remains distinct.
    discrete|=wheel.source()==Qt::MouseEventNotSynthesized && !wheel.angleDelta().isNull();
#endif
    // An unphased trackpad delta can decide an open gesture but cannot
    // start one on its own: there would be no End to release it.
    if (delta.isNull() || (!discrete && (!moving || (pad.active() && !pad.lock(intent)))))
      return true;
    if (discrete || intent==Intent::pinch) {
      // A mouse wheel can preempt a finger pan before its last frame.
      // Consume that tail without letting it arm another momentum sequence.
      if (discrete && pad.active() && pad.intent!=Intent::pinch) pad.interrupt();
      stop_pan();
      source_->apply_wheel_delta(wheel,discrete);
    } else {
      if (!pad.active()) pad.momentum=Momentum::none;
      pan(pan_delta);
      if (!pad.active() && (horizontal_.needs_return() || vertical_.needs_return()))
        unphased_timer_.start();
    }
    return true;
  }
  if (pad.scroll==Stream::suppressed) {
    if (phase==Qt::ScrollEnd) pad.end(pad.scroll);
    return true;
  }
  if (phase==Qt::ScrollMomentum) {
    if (pad.scroll!=Stream::active && pad.momentum==Momentum::none) return true;
    pad.end(pad.scroll);
    release_pan();
    if (pad.momentum!=Momentum::none) {
      pad.momentum=Momentum::coasting;
      if (!pad.active() && intent==Intent::pan) {
        pan(pan_delta,true);
        release_pan();
      }
    }
    return true;
  }
  // Only an active finger stream can contribute a final delta. Qt can
  // duplicate an End, and a coasting stream has its own final End.
  if (phase==Qt::ScrollEnd && pad.scroll!=Stream::active) {
    if (pad.momentum==Momentum::coasting) pad.momentum=Momentum::none;
    return true;
  }
  if (moving) {
    pad.scroll=Stream::active;
    if (pad.lock(intent)) {
      if (intent==Intent::pan) {
        pad.momentum=Momentum::ready;
        pan(pan_delta);
      } else {
        stop_pan();
        source_->apply_wheel_delta(wheel);
      }
    }
  }
  if (phase==Qt::ScrollEnd) {
    pad.end(pad.scroll);
    release_pan();
  }
  return true;
}
bool PinnedScreenshotWindow::eventFilter(QObject *object, QEvent *event) {
  if (closed_) return false;
  auto *widget = qobject_cast<QWidget *>(object);
  if (!widget || widget->window()!=this || closed_) return false;
  // Passive thumbnail descendants are rerouted by the preview shell. Fronting
  // and button activation happen once on the resulting logical-button event.
  if (collapse_ && widget!=collapse_ && collapse_->isAncestorOf(widget)) return false;
  if (widget==this && (event->type()==QEvent::UngrabMouse ||
      event->type()==QEvent::WindowDeactivate || event->type()==QEvent::Hide)) {
    cancel_interaction();
  }
  if (event->type()==QEvent::Enter) { restore_cursors(); reveal_toolbar(); }
  if (event->type()==QEvent::Leave && widget==this && !collapsed_) hide_timer_.start();
  const auto kind = event->type();
  if (widget==source_) {
    const bool previously_active=trackpad_.active();
    if (handle_gesture(event)) {
      if (previously_active!=trackpad_.active()) gesture_changed(trackpad_.active());
      event->accept();
      return true;
    }
  }
  if (kind!=QEvent::MouseButtonPress && kind!=QEvent::MouseMove && kind!=QEvent::MouseButtonRelease)
    return false;
  restore_cursors();
  auto *mouse = static_cast<QMouseEvent *>(event);
  const QPoint local = mapFromGlobal(mouse->globalPosition().toPoint());
  Qt::Edges edges;
  if (!collapsed_) {
    constexpr int hit = pinned_window_style::resize_hit_width;
    if (local.x()<hit) edges|=Qt::LeftEdge;
    if (local.x()>=width()-hit) edges|=Qt::RightEdge;
    if (local.y()<hit) edges|=Qt::TopEdge;
    if (local.y()>=height()-hit) edges|=Qt::BottomEdge;
  }
  if (kind==QEvent::MouseButtonPress) {
    const bool native_source = widget==source_->presentation_widget();
    const bool image_region = widget==source_ || native_source;
    const bool physical_left = mouse->button()==Qt::LeftButton &&
        mouse->source()==Qt::MouseEventNotSynthesized;
    const bool host_drag = physical_left && (edges || widget==grip_ ||
        (!collapsed_ && image_region && !source_->dragging() && image_fully_visible()));
    if (physical_left && (host_drag || widget==source_)) {
      trackpad_.interrupt();
      stop_pan();
    }
    if (!physical_left && image_region && (trackpad_.active() || horizontal_.edge || vertical_.edge) &&
        mouse->source()!=Qt::MouseEventNotSynthesized) return true;
    // A native Source press that remains pan is forwarded to Source once by
    // its own filter; perform host fronting on that forwarded route only.
    if (front_requested && (!native_source || host_drag)) front_requested();
    if (host_drag) {
      resizing_=bool(edges); resize_edges_=edges; moving_=!resizing_;
      drag_origin_=mouse->globalPosition().toPoint(); original_geometry_=geometry();
      grabMouse(); restore_cursors(); reveal_toolbar(); return true;
    }
  }
  if (kind==QEvent::MouseMove && (moving_||resizing_)) {
    if (!mouse->buttons().testFlag(Qt::LeftButton)) {
      cancel_interaction();
      return true;
    }
    const auto delta = mouse->globalPosition().toPoint()-drag_origin_;
    if (moving_) move(original_geometry_.topLeft()+delta);
    else {
      auto r=original_geometry_;
      if (resize_edges_&Qt::LeftEdge) r.setLeft(std::min(r.right()-minimumWidth()+1,r.left()+delta.x()));
      if (resize_edges_&Qt::RightEdge) r.setRight(std::max(r.left()+minimumWidth()-1,r.right()+delta.x()));
      if (resize_edges_&Qt::TopEdge) r.setTop(std::min(r.bottom()-minimumHeight()+1,r.top()+delta.y()));
      if (resize_edges_&Qt::BottomEdge) r.setBottom(std::max(r.top()+minimumHeight()-1,r.bottom()+delta.y()));
      setGeometry(r);
    }
    return true;
  }
  if (kind==QEvent::MouseButtonRelease && (moving_||resizing_)) {
    if (mouse->button()!=Qt::LeftButton) return false;
    moving_=resizing_=false;
    if (QWidget::mouseGrabber()==this) releaseMouse();
    restore_cursors();
    if (!rect().contains(local)) hide_timer_.start();
    return true;
  }
  if (kind==QEvent::MouseMove && !source_->dragging()) {
    if (edges) {
      const bool corner=(edges&(Qt::LeftEdge|Qt::RightEdge))&&(edges&(Qt::TopEdge|Qt::BottomEdge));
      widget->setCursor(corner ? (((edges&Qt::LeftEdge)&&(edges&Qt::TopEdge))||
          ((edges&Qt::RightEdge)&&(edges&Qt::BottomEdge)) ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor) :
          (edges&(Qt::LeftEdge|Qt::RightEdge) ? Qt::SizeHorCursor : Qt::SizeVerCursor));
      // Propagation to the parent would restore the bar's arrow cursor.
      if (widget==toolbar_ && mouse->buttons()==Qt::NoButton) {
        mouse->accept();
        return true;
      }
    }
  }
  return false;
}
} // namespace hdrshot

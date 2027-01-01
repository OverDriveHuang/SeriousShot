#include "ui/qt/cast_viewer.hpp"

#include "domain/pinned_screenshot_defaults.hpp"
#include "ui/qt/pinned_window_style.hpp"
#include "ui/qt/toolbar_style.hpp"
#include "ui/qt/toolbar_symbol_button.hpp"

#include <QCloseEvent>
#include <QCursor>
#include <QEnterEvent>
#include <QFrame>
#include <QGuiApplication>
#include <QLabel>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QScreen>
#include <QShortcut>
#include <QWindow>
#include <algorithm>
#include <cmath>
#include <utility>

namespace hdrshot {
namespace {
constexpr int toolbar_height = toolbar_style::button_size + 2 * toolbar_style::vertical_margin;
constexpr int reveal_height = toolbar_height / 4;  // 13 logical pixels on either platform.
constexpr int minimum_height = 100;
constexpr int inset = toolbar_style::horizontal_margin + 1;  // Include the QFrame border.
constexpr int gap = toolbar_style::spacing;
constexpr int side = toolbar_style::button_size;
constexpr int mapping_width = 84;
constexpr int button_span = side + gap;
constexpr int separator_span = toolbar_style::separator_width + gap;
constexpr int zoom_width = inset + 2 * button_span + separator_span;
// Keep the established minimum even though the window buttons now share one separator.
constexpr int minimum_width = 482;

void describe(QToolButton* button, const QString& text) {
  button->setToolTip(text);
  button->setAccessibleName(text);
}

class ViewerIcon final : public QToolButton {
 public:
  enum Icon { volume, fullscreen, move_window };
  ViewerIcon(Icon icon, QWidget* parent) : QToolButton(parent), icon_(icon) {}
 private:
  Icon icon_;
  void paintEvent(QPaintEvent* event) override {
    if (icon_ != move_window) QToolButton::paintEvent(event);
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(width() / 2., height() / 2.);
    if (isDown()) { p.translate(2, 2); p.scale(.85, .85); }
    p.translate(-12, -12);
    const bool dark = property("darkTheme").toBool();
    const QColor ink = icon_ == move_window ? QColor(dark ? "#858B94" : "#767E89")
        : QColor(dark != isChecked() ? "#EEEEEE" : "#303030");
    p.setPen(QPen(ink, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    QPainterPath a;
    if (icon_ == volume) {
      a.moveTo(2, 9); a.lineTo(6, 9); a.lineTo(11, 5);
      a.lineTo(11, 19); a.lineTo(6, 15); a.lineTo(2, 15); a.closeSubpath();
      if (isChecked()) {
        a.moveTo(16, 9); a.lineTo(22, 15); a.moveTo(22, 9); a.lineTo(16, 15);
      } else {
        a.moveTo(15, 9); a.quadTo(18, 12, 15, 15);
        a.moveTo(18, 6); a.quadTo(24, 12, 18, 18);
      }
      p.drawPath(a);
      return;
    }
    if (icon_ == move_window) {
      a.moveTo(9, 5); a.lineTo(12, 2); a.lineTo(15, 5);
      a.moveTo(12, 2); a.lineTo(12, 12);
    } else {
      a.moveTo(3, 9); a.lineTo(isChecked() ? 9 : 3, isChecked() ? 9 : 3); a.lineTo(9, 3);
    }
    for (int i = 0; i < 4; ++i) {
      p.drawPath(a);
      p.translate(12, 12); p.rotate(90); p.translate(-12, -12);
    }
  }
};
}  // namespace

CastViewer::CastViewer(QSize pixels, bool has_audio, bool can_map)
    : QWidget(nullptr, Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint),
      pixels_(pixels.expandedTo({1, 1})), has_audio_(has_audio), can_map_(can_map) {
  setObjectName("castViewer");
  setWindowTitle(/*% "Viewing — SeriousShot" */ qtTrId("cast.viewer.title"));
  setMinimumSize(minimum_width, minimum_height);
  setAutoFillBackground(true);
  // Keep the native playback target under the same clipping parent, even
  // when moving the live picture into the collapsed toolbar.
  viewport_ = new QWidget(this);
  viewport_->setObjectName("castViewport");
  viewport_->setAttribute(Qt::WA_NativeWindow);
  viewport_->setAutoFillBackground(true);
  surface_ = new QWidget(viewport_);
  surface_->setObjectName("castSurface");
  surface_->setAttribute(Qt::WA_NativeWindow);
  surface_->setAttribute(Qt::WA_NoSystemBackground);
  toolbar_ = new QFrame(this);
  toolbar_->setObjectName("pinnedToolbar");
  toolbar_->setAttribute(Qt::WA_NativeWindow);
  auto button = [&](QToolButton* b, const char* id, const QString& hint, bool checkable = true) {
    b->setObjectName(id);
    describe(b, hint);
    b->setCheckable(checkable);
    b->setCursor(Qt::ArrowCursor);  // Do not inherit the drag cursor from the toolbar.
    b->setFixedSize(toolbar_style::button_size, toolbar_style::button_size);
    return b;
  };
  auto separator = [&] {
    auto* line = new QFrame(toolbar_);
    line->setProperty("toolbarSeparator", true);
    line->setFixedSize(toolbar_style::separator_width, toolbar_style::separator_height);
    line->setAttribute(Qt::WA_TransparentForMouseEvents);
    return line;
  };
  live_ = new QLabel(/*% "Live" */ qtTrId("cast.viewer.live"), toolbar_);
  live_->setObjectName("castLive");
  live_->setContentsMargins(5, 0, 5, 0);
  live_->setAttribute(Qt::WA_TransparentForMouseEvents);
  pause_ = new QLabel(this);
  pause_->setObjectName("castPaused");
  pause_->setAttribute(Qt::WA_NativeWindow);
  pause_->setAttribute(Qt::WA_TransparentForMouseEvents);
  pause_->setAlignment(Qt::AlignCenter);
  pause_->setContentsMargins(12, 6, 12, 6);
  pause_->setTextFormat(Qt::PlainText);
  pause_->hide();
  fit_ = button(new QToolButton(toolbar_), "pinFit", qtTrId("pinned.fit_hint"));
  fit_->setText(qtTrId("pinned.fit"));
  actual_ = button(new QToolButton(toolbar_), "pinOneToOne", qtTrId("pinned.actual_size"));
  actual_->setText("1:1");
  after_zoom_ = separator();
  grip_ = new ViewerIcon(ViewerIcon::move_window, toolbar_);
  grip_->setObjectName("pinWindowGrip");
  grip_->setMinimumWidth(toolbar_style::button_size);
  grip_->setFixedHeight(toolbar_style::button_size);
  grip_->setFocusPolicy(Qt::NoFocus);
  grip_->setCursor(Qt::SizeAllCursor);
  grip_->setToolTip(/*% "Drag to move viewer" */ qtTrId("cast.viewer.move"));
  before_mute_ = separator();
  const auto mute = /*% "Mute" */ qtTrId("cast.viewer.mute");
  mute_ = button(new ViewerIcon(ViewerIcon::volume, toolbar_), "castMute", mute);
  before_tone_ = separator();
  const auto mapping = /*% "Tone mapping on. Click to turn off." */ qtTrId("cast.viewer.mapping_on");
  tone_ = button(new QToolButton(toolbar_), "castToneMapping", mapping);
  tone_->setFixedWidth(mapping_width);
  tone_->setChecked(true);
  before_pin_ = separator();
  pin_ = button(new ToolbarSymbolButton(ToolbarSymbol::pin, true, toolbar_),
                "pinTopmost", qtTrId("pinned.topmost"));
  pin_->setChecked(true);
  collapse_ = button(new ToolbarSymbolButton(ToolbarSymbol::panel_top_close, true, toolbar_),
                     "pinCollapse", /*% "Collapse viewer" */ qtTrId("cast.viewer.collapse"), false);
  const auto fullscreen = /*% "Full screen" */ qtTrId("cast.viewer.full");
  before_window_ = separator();
  full_ = button(new ViewerIcon(ViewerIcon::fullscreen, toolbar_), "castFullscreen", fullscreen);
  expand_ = new QToolButton(this);
  expand_->setObjectName("castExpand");
  expand_->setAttribute(Qt::WA_NativeWindow);
  expand_->setArrowType(Qt::DownArrow);
  expand_->setFixedSize(14, 14);
  expand_->setFocusPolicy(Qt::NoFocus);
  expand_->hide();
  connect(expand_, &QToolButton::clicked, this, &CastViewer::toggle_collapsed);
  close_ = button(new ToolbarSymbolButton(ToolbarSymbol::cancel, true, toolbar_),
                  "pinClose", /*% "Leave" */ qtTrId("cast.viewer.leave"), false);
  close_->setProperty("cancelAction", true);

  connect(fit_, &QToolButton::clicked, this, [this] {
    fit_mode_ = true;
    pan_ = {};
    layout_view();
  });
  connect(actual_, &QToolButton::clicked, this, [this] {
    // QWidget sizes are logical, while this control matches decoded pixels to
    // display pixels, including fractional Windows scaling and Retina.
    const auto base = measure_picture();
    const QPointF center(base.viewport.width() * .5, base.viewport.height() * .5);
    zoom_to(base, center / base.dpr, 1.);
  });
  connect(mute_, &QToolButton::toggled, this, [this, mute](bool off) {
    describe(mute_, off ? /*% "Unmute" */ qtTrId("cast.viewer.unmute") : mute);
    if (mute_changed) mute_changed(off);
  });
  connect(tone_, &QToolButton::toggled, this, [this, mapping](bool on) {
    describe(tone_, on ? mapping : /*% "Tone mapping off. Highlights may clip. Click to turn on." */ qtTrId("cast.viewer.mapping_off"));
    if (mapping_changed) mapping_changed(on);
  });
  connect(pin_, &QToolButton::toggled, this, [this](bool on) {
    // Keep the native video handle stable while changing the window level.
    if (auto* handle = windowHandle()) handle->setFlag(Qt::WindowStaysOnTopHint, on);
    raise();
  });
  connect(collapse_, &QToolButton::clicked, this, &CastViewer::toggle_collapsed);
  connect(full_, &QToolButton::toggled, this, [this, fullscreen](bool on) {
    reveal_timer_.stop();
    hide_timer_.stop();
    drag_ = Drag::none;
    pointer_down_ = outside_ = overlay_hovered_ = false;
    toolbar_->setVisible(!on);
    grip_->setCursor(on ? Qt::ArrowCursor : Qt::SizeAllCursor);
    if (on) {
      normal_ = geometry();
      setGeometry(screen()->geometry());
    } else if (normal_.isValid()) setGeometry(normal_);
    watch_work_area();
    layout_view();  // The normal window may already cover the entire screen.
    describe(full_, on ? /*% "Exit full screen" */ qtTrId("cast.viewer.exit_full") : fullscreen);
  });
  connect(new QShortcut(QKeySequence(Qt::Key_Escape), this), &QShortcut::activated,
          this, [this] { full_->setChecked(false); });
  connect(close_, &QToolButton::clicked, this, &QWidget::close);
  // A screen transition can notify the parent and its native children in either order.
  screen_timer_.setSingleShot(true);
  connect(&screen_timer_, &QTimer::timeout, this, [this] {
    if (full_->isChecked()) {
      watch_work_area();
      layout_toolbar();
    }
    update_picture(true);
  });
  reveal_timer_.setSingleShot(true);
  reveal_timer_.setTimerType(Qt::PreciseTimer);
  reveal_timer_.setInterval(150);
  connect(&reveal_timer_, &QTimer::timeout, this, [this] {
    if (closed_ || !isVisible() || !full_->isChecked() || !toolbar_->isHidden() ||
        pointer_down_ || drag_ != Drag::none || QGuiApplication::mouseButtons()) return;
    if (outside_) {
      // The system menu can take the pointer straight from the video to
      // the screen edge without delivering any moves in the reveal band.
      const auto cursor = QCursor::pos();
      if (!screen() || toolbar_top() == 0 || !screen()->geometry().contains(cursor) ||
          cursor.y() != screen()->geometry().top()) return;
    }
    layout_toolbar();
    overlay_hovered_ = !outside_;
    toolbar_->show();
    toolbar_->raise();
    update_overlay_timer();
  });
  hide_timer_.setSingleShot(true);
  hide_timer_.setTimerType(Qt::PreciseTimer);
  hide_timer_.setInterval(650);
  connect(&hide_timer_, &QTimer::timeout, this, [this] {
    if (full_->isChecked() && !overlay_hovered_ && !pointer_down_ && drag_ == Drag::none)
      toolbar_->hide();
  });

  for (auto* child : findChildren<QWidget*>()) {
    child->setMouseTracking(true);
    child->installEventFilter(this);
  }
  setMouseTracking(true);
  installEventFilter(this);
  auto colors = palette();
  colors.setColor(QPalette::Window, QColor("#1b1b1b"));
  setPalette(colors);
  refresh_theme();
  const auto work = screen()->availableGeometry();
  auto size = pixels_ * (double(PinnedScreenshotDefaults{}.short_edge) /
                         std::min(pixels_.width(), pixels_.height()));
  const auto limit = (work.size() - QSize(16, 16 + toolbar_height)).expandedTo({1, 1});
  if (size.width() > limit.width() || size.height() > limit.height())
    size.scale(limit, Qt::KeepAspectRatio);
  size.rheight() += toolbar_height;
  setGeometry(QRect(QPoint(), size.expandedTo(minimumSize())));
  move(work.center() - rect().center());
  layout_view();
}

void CastViewer::focus_viewer() {
  if (collapsed_) toggle_collapsed();
  showNormal();
  raise();
  if (!testAttribute(Qt::WA_ShowWithoutActivating)) activateWindow();
}

void CastViewer::set_viewport_query(std::function<QSize()> query) {
  viewport_query_ = std::move(query);
  if (viewport_query_) update_picture();
}

void CastViewer::set_has_audio(bool enabled) {
  if (has_audio_ == enabled) return;
  has_audio_ = enabled;
  if (!enabled) mute_->setDown(false);
  layout_view();
}

QString CastViewer::set_suspended(bool suspended, const QString& reason) {
  QString cause, message;
  if (suspended) {
    if (reason == "encoder") cause = qtTrId("cast.host.paused_encoder");
    else if (reason == "decoder") cause = qtTrId("cast.host.paused_decoder");
    else if (reason == "bandwidth") cause = qtTrId("cast.host.paused_bandwidth");
    if (cause.isEmpty()) message = cause = qtTrId("cast.host.paused");
    else message = qtTrId("cast.host.paused_reason").arg(cause);
  }
  pause_->setText(message);
  live_->setText(message.isEmpty() ? qtTrId("cast.viewer.live") : message);
  setAccessibleDescription(message);
  layout_view();
  return cause;
}

void CastViewer::set_can_map(bool enabled) {
  if (can_map_ == enabled) return;
  can_map_ = enabled;
  tone_->setChecked(true);
  layout_view();
}

void CastViewer::refresh_theme() {
  const bool dark = QGuiApplication::palette().color(QPalette::Window).lightness() < 128;
  toolbar_->setStyleSheet(toolbar_style::sheet(dark));
  pause_->setStyleSheet(QStringLiteral("QLabel { background:%1; color:%2; border-radius:7px; }")
      .arg(dark ? "#262626" : "#F5F5F5", dark ? "#EEEEEE" : "#303030"));
  for (auto* b : toolbar_->findChildren<QToolButton*>()) b->setProperty("darkTheme", dark);
  expand_->setStyleSheet(QString("QToolButton {background:%1;color:%2;border:1px solid %3;border-radius:3px;}")
      .arg(dark ? "#262626" : "#F5F5F5", dark ? "white" : "#303030", dark ? "#555555" : "#CCCCCC"));
}

int CastViewer::toolbar_top() const {
  if (!full_->isChecked() || !screen()) return 0;
  return std::clamp(screen()->availableGeometry().top() - mapToGlobal(QPoint()).y(),
                    0, std::max(0, height() - toolbar_height));
}

void CastViewer::watch_work_area() {
  disconnect(work_area_changed_);
  if (!full_->isChecked() || !screen()) return;
  work_area_changed_ = connect(screen(), &QScreen::availableGeometryChanged, this, [this] {
    reveal_timer_.stop();
    layout_toolbar();
    if (!toolbar_->isHidden()) track_overlay(mapFromGlobal(QCursor::pos()), false);
  });
}

bool CastViewer::over_toolbar(QPointF position) const {
  return !toolbar_->isHidden() && position.x() >= 0. && position.x() < width() &&
         position.y() >= toolbar_->y() && position.y() < toolbar_->y() + toolbar_height;
}

void CastViewer::track_overlay(QPointF position, bool may_reveal) {
  if (!full_->isChecked()) return;
  // Remember motion even during a press. The grab may end without a release.
  overlay_hovered_ = over_toolbar(position);
  if (toolbar_->isHidden()) {
    const auto y = position.y() - toolbar_top();
    if (pointer_down_ || drag_ != Drag::none || position.x() < 0. || position.x() >= width() ||
        y < 0. || y >= reveal_height) {
      reveal_timer_.stop();
    } else if (may_reveal && !reveal_timer_.isActive()) {
      reveal_timer_.start();
    }
  }
  update_overlay_timer();
}

void CastViewer::update_overlay_timer() {
  if (!full_->isChecked()) return;
  if (toolbar_->isHidden() || overlay_hovered_ || pointer_down_ || drag_ != Drag::none) {
    hide_timer_.stop();
  } else if (!hide_timer_.isActive()) {
    hide_timer_.start();  // Further motion over the video must not postpone hiding.
  }
}

void CastViewer::showEvent(QShowEvent* event) {
  QWidget::showEvent(event);
  layout_view();
}

void CastViewer::closeEvent(QCloseEvent* event) {
  QWidget::closeEvent(event);
  if (closed_) return;
  closed_ = true;
  reveal_timer_.stop();
  outside_ = overlay_hovered_ = false;
  hide_timer_.stop();
  if (leave) leave();
}

void CastViewer::changeEvent(QEvent* event) {
  QWidget::changeEvent(event);
  if (event->type() == QEvent::PaletteChange && toolbar_) refresh_theme();
}

void CastViewer::resizeEvent(QResizeEvent* event) {
  QWidget::resizeEvent(event);
  layout_view();
}

void CastViewer::toggle_collapsed() {
  hide_timer_.stop();
  outside_ = overlay_hovered_ = false;
  if (!collapsed_) {
    full_->setChecked(false);
    expanded_ = size();
    collapsed_ = true;
    setFixedSize(width(), toolbar_height);
  } else {
    setMinimumSize(minimum_width, minimum_height);
    setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
    collapsed_ = false;
    resize(expanded_);
  }
  describe(collapse_, collapsed_ ? /*% "Expand viewer" */ qtTrId("cast.viewer.expand") : qtTrId("cast.viewer.collapse"));
  collapse_->setProperty("thumbnailMode", collapsed_);
  surface_->setToolTip(collapsed_ ? collapse_->toolTip() : QString());
  describe(expand_, collapse_->toolTip());
  layout_view();
}

void CastViewer::place_picture(const CastViewLayout& base, double scale, QPointF pan) {
  // Use exactly the same measured pixel dimensions for both sides of an input event.
  auto next = CastViewLayout::resolve(pixels_, base.viewport, base.dpr, false, scale, pan,
                                      base.instance, base.revision);
  if (!next.valid()) return;
  fit_mode_ = false;
  pixel_scale_ = next.pixel_scale;
  publish_picture(next);
}

void CastViewer::zoom_to(const CastViewLayout& base, QPointF anchor, double scale) {
  if (!base.valid() || !std::isfinite(scale) || scale <= 0.) return;
  const double limit = 8192. / std::max(pixels_.width(), pixels_.height());
  const auto next = std::clamp(scale, std::min(.01, limit), limit);
  place_picture(base, next, base.anchored_pan(anchor, next));
}

void CastViewer::layout_toolbar() {
  constexpr int top = toolbar_style::vertical_margin + 1;
  toolbar_->setGeometry(0, toolbar_top(), width(), toolbar_height);
  fit_->move(inset, top);
  actual_->move(inset + button_span, top);
  after_zoom_->move(inset + 2 * button_span, top + (side - after_zoom_->height()) / 2);
  fit_->setEnabled(!collapsed_);
  actual_->setEnabled(!collapsed_);
  live_->setVisible(collapsed_);
  full_->setVisible(!collapsed_);
  before_pin_->setVisible(!collapsed_);
  mute_->setVisible(has_audio_);
  before_mute_->setVisible(has_audio_);
  tone_->setVisible(can_map_ && !collapsed_);
  before_tone_->setVisible(can_map_ && !collapsed_);
  const auto text = QStringLiteral("HDR → SDR");
  tone_->setText(tone_->fontMetrics().horizontalAdvance(text) <= tone_->width() - 6
                 ? text : /*% "SDR" */ qtTrId("cast.viewer.short_map"));

  // Anchor the shared controls first so the thumbnail never shifts on collapse.
  int right = width() - inset;
  auto add_right = [&](QWidget* item) {
    right -= item->width();
    item->move(right, top + (side - item->height()) / 2);
    right -= gap;
  };
  add_right(close_);
  // The pin takes the hidden full-screen slot when folded. This leaves room for
  // the two-line pause reason without moving the thumbnail or close button.
  add_right(collapsed_ ? pin_ : full_);
  add_right(collapse_);
  add_right(before_window_);
  if (!collapsed_) {
    add_right(pin_);
    add_right(before_pin_);
  }
  if (has_audio_) {
    add_right(mute_);
    add_right(before_mute_);
  }

  int left = zoom_width;
  if (collapsed_) {
    // Measure the unwrapped text again when the status or audio controls change.
    live_->setWordWrap(false);
    const int natural_width = live_->sizeHint().width();
    const int label_width = std::min(natural_width, right - left - side - gap);
    live_->setWordWrap(label_width < natural_width);
    live_->setGeometry(left, top, label_width, side);
    left += label_width + gap;
  } else if (can_map_) {
    add_right(tone_);
    add_right(before_tone_);
  }
  grip_->setGeometry(left, top, right - left, side);
}

void CastViewer::layout_view() {
  layout_toolbar();
  pause_->setVisible(!collapsed_ && !pause_->text().isEmpty());
  expand_->setVisible(collapsed_);
  if (collapsed_) {
    // Reuse the same native target for the live thumbnail, without reparenting.
    const QRect button(collapse_->mapTo(this, QPoint()), collapse_->size());
    auto thumbnail = pixels_.scaled(button.size() - QSize(6, 6), Qt::KeepAspectRatio);
    QRect target({}, thumbnail.expandedTo({1, 1}));
    target.moveCenter(button.center());
    viewport_->setGeometry(target);
    surface_->setGeometry(viewport_->rect());
    viewport_->raise();
    expand_->move(button.bottomRight() - QPoint(expand_->width() - 1, expand_->height() - 1));
    expand_->raise();
    surface_->setCursor(Qt::PointingHandCursor);
    update_picture();
    return;
  }
  viewport_->setGeometry(rect().adjusted(0, full_->isChecked() ? 0 : toolbar_height, 0, 0));
  if (surface_->geometry() != viewport_->rect()) surface_->setGeometry(viewport_->rect());
  if (!pause_->isHidden()) {
    pause_->adjustSize();
    pause_->move(viewport_->geometry().center() - pause_->rect().center());
    pause_->raise();
  }
  if (!toolbar_->isHidden()) toolbar_->raise();
  update_picture();
}

CastViewLayout CastViewer::measure_picture() const {
  if (closed_ || surface_->size().isEmpty()) return {};
  const auto* native = surface_->windowHandle();
  const double dpr = native ? native->devicePixelRatio() : devicePixelRatioF();
  auto viewport = surface_->size() * dpr;
  if (viewport_query_) {
    const auto actual = viewport_query_();
    // A backing surface can differ by one pixel at fractional DPR. A larger
    // mismatch can be the previous window size during a resize or screen change.
    if (!actual.isEmpty() && std::abs(actual.width() - viewport.width()) <= 1 &&
        std::abs(actual.height() - viewport.height()) <= 1)
      viewport = actual;
  }
  return CastViewLayout::resolve(pixels_, viewport, dpr, collapsed_ || fit_mode_, pixel_scale_,
                                 pan_, layout_.instance, layout_.revision);
}

void CastViewer::update_picture(bool force) {
  publish_picture(measure_picture(), force);
}

void CastViewer::publish_picture(CastViewLayout next, bool force) {
  if (!next.valid()) return;
  static quint64 next_instance{};  // GUI thread only.
  if (!next.instance) next.instance = ++next_instance;
  if (!collapsed_) {
    pan_ = next.pan;
    fit_->setChecked(fit_mode_);
    actual_->setChecked(!fit_mode_ && std::abs(pixel_scale_ - 1.) < 1e-6);
    surface_->setCursor(next.contained() ? Qt::SizeAllCursor : Qt::OpenHandCursor);
  }
  if (!force && layout_ == next) return;
  ++next.revision;
  layout_ = next;
  if (view_layout_changed) view_layout_changed(next);
}

bool CastViewer::eventFilter(QObject* watched, QEvent* event) {
  if (closed_) return false;
  auto* widget = qobject_cast<QWidget*>(watched);
  switch (event->type()) {
    case QEvent::Enter:
      if (!full_->isChecked()) break;
      // A child can receive Enter just because the layout changed under the
      // pointer. Only a real window re-entry can substitute for a top-edge move.
      if (watched == this && event->isPointerEvent()) {
        if (outside_) {
          outside_ = false;
          track_overlay(static_cast<QEnterEvent*>(event)->position(),
                        QGuiApplication::mouseButtons() == Qt::NoButton);
        }
      } else if (widget == toolbar_ || toolbar_->isAncestorOf(widget)) {
        overlay_hovered_ = !toolbar_->isHidden();
        update_overlay_timer();
      } else if ((widget == viewport_ || widget == surface_) && event->isPointerEvent()) {
        track_overlay(widget->mapTo(this, static_cast<QEnterEvent*>(event)->position()), false);
      }
      break;
    case QEvent::Leave:
      if (!full_->isChecked()) break;
      if (watched == this && isVisible()) {
        outside_ = true;
        reveal_timer_.stop();
        if (toolbar_->isHidden() && toolbar_top() > 0 && !pointer_down_ && drag_ == Drag::none)
          reveal_timer_.start();
      }
      if (watched == this || watched == toolbar_) {
        overlay_hovered_ = false;
        update_overlay_timer();
      }
      break;
    case QEvent::Hide:
    case QEvent::UngrabMouse:
    case QEvent::WindowDeactivate:
      if (watched == this || (event->type() == QEvent::UngrabMouse && pointer_down_)) {
        reveal_timer_.stop();
        drag_ = Drag::none;
        pointer_down_ = false;
        // Losing focus or the grab can occur between a genuine Leave and Enter.
        if (event->type() == QEvent::Hide) {
          outside_ = overlay_hovered_ = false;
          hide_timer_.stop();
          if (full_->isChecked()) toolbar_->hide();
        } else {
          update_overlay_timer();
        }
      }
      break;
    case QEvent::DevicePixelRatioChange:
    case QEvent::ScreenChangeInternal:
      if (watched == this || watched == surface_) screen_timer_.start(0);
      break;
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::MouseButtonRelease:
    case QEvent::MouseMove:
      return mouse(widget, static_cast<QMouseEvent*>(event));
    case QEvent::Wheel: {
      auto* wheel = static_cast<QWheelEvent*>(event);
      if (collapsed_ || drag_ != Drag::none || over_toolbar(mapFromGlobal(wheel->globalPosition()))) {
        event->accept();
        return true;
      }
      const auto pixels = wheel->pixelDelta();
      const auto angle = wheel->angleDelta();
      bool discrete = pixels.isNull() && wheel->phase() == Qt::NoScrollPhase;
#ifdef Q_OS_MACOS
      // Cocoa also estimates a pixel delta for a detented wheel.
      discrete |= wheel->phase() == Qt::NoScrollPhase && !angle.isNull() &&
                  wheel->source() == Qt::MouseEventNotSynthesized;
#endif
      if (!discrete &&
          !wheel->modifiers().testFlag(Qt::ControlModifier)) {
        const auto delta = pixels.isNull() ? QPointF(angle) / 8. : QPointF(pixels);
        if (!delta.isNull()) {
          const auto base = measure_picture();
          place_picture(base, base.pixel_scale, base.pan + delta);
        }
      } else {
        const double amount = discrete || pixels.isNull() ? angle.y() : double(pixels.y()) * 8.;
        if (amount != 0.) {
          const auto base = measure_picture();
          zoom_to(base, viewport_->mapFromGlobal(wheel->globalPosition()), base.pixel_scale * std::exp(amount * .0018));
        }
      }
      event->accept();
      return true;
    }
    case QEvent::NativeGesture: {
      auto* gesture = static_cast<QNativeGestureEvent*>(event);
      if (!collapsed_ && drag_ == Drag::none && gesture->gestureType() == Qt::ZoomNativeGesture &&
          !over_toolbar(mapFromGlobal(gesture->globalPosition()))) {
        const auto base = measure_picture();
        zoom_to(base, viewport_->mapFromGlobal(gesture->globalPosition()), base.pixel_scale * (1. + gesture->value()));
      }
      event->accept();
      return true;
    }
    default: break;
  }
  return false;
}

bool CastViewer::mouse(QWidget* widget, QMouseEvent* event) {
  const auto global = event->globalPosition().toPoint();
  const auto pos = mapFromGlobal(event->globalPosition());
  const bool canvas = widget == this || widget == viewport_ || widget == surface_;
  const auto base = canvas && event->type() == QEvent::MouseButtonPress ? measure_picture() : layout_;
  const bool contained = base.contained();
  pointer_down_ = event->buttons() != Qt::NoButton;
  if (drag_ != Drag::none && !event->buttons().testFlag(Qt::LeftButton)) {
    drag_ = Drag::none;
    track_overlay(pos, false);
    return true;
  }
  track_overlay(pos, event->type() == QEvent::MouseMove);
  if (event->type() == QEvent::MouseMove && drag_ != Drag::none) {
    const auto delta = global - origin_;
    if (drag_ == Drag::move) move(original_.topLeft() + delta);
    if (drag_ == Drag::pan) {
      pan_ = original_pan_ + delta;
      update_picture();
    }
    if (drag_ == Drag::resize) {
      auto r = original_;
      if (edges_ & Qt::LeftEdge) r.setLeft(std::min(r.right() - minimumWidth() + 1, r.left() + delta.x()));
      if (edges_ & Qt::RightEdge) r.setRight(std::max(r.left() + minimumWidth() - 1, r.right() + delta.x()));
      if (edges_ & Qt::TopEdge) r.setTop(std::min(r.bottom() - minimumHeight() + 1, r.top() + delta.y()));
      if (edges_ & Qt::BottomEdge) r.setBottom(std::max(r.top() + minimumHeight() - 1, r.bottom() + delta.y()));
      setGeometry(r);
    }
    return true;
  }
  edges_ = {};
  if (!collapsed_ && !full_->isChecked()) {
    constexpr auto hit = pinned_window_style::resize_hit_width;
    if (pos.x() < hit) edges_ |= Qt::LeftEdge;
    if (pos.y() < hit) edges_ |= Qt::TopEdge;
    if (pos.x() >= width() - hit) edges_ |= Qt::RightEdge;
    if (pos.y() >= height() - hit) edges_ |= Qt::BottomEdge;
  }
  if (event->type() == QEvent::MouseMove) {
    if (edges_) {
      const bool x = edges_ & (Qt::LeftEdge | Qt::RightEdge);
      const bool y = edges_ & (Qt::TopEdge | Qt::BottomEdge);
      const bool diagonal = bool(edges_ & Qt::LeftEdge) == bool(edges_ & Qt::TopEdge);
      widget->setCursor(x && y ? (diagonal ? Qt::SizeFDiagCursor : Qt::SizeBDiagCursor)
                               : (x ? Qt::SizeHorCursor : Qt::SizeVerCursor));
    } else if (widget == toolbar_) {
      widget->setCursor(full_->isChecked() ? Qt::ArrowCursor : Qt::SizeAllCursor);
    } else if (canvas && !collapsed_) {
      widget->setCursor(contained ? Qt::SizeAllCursor : Qt::OpenHandCursor);
    }
    return false;
  }
  if (event->type() != QEvent::MouseButtonPress || event->button() != Qt::LeftButton) return false;
  if ((widget == surface_ || widget == viewport_) && collapsed_) {
    toggle_collapsed();
    return true;
  }
  // A press in the full-screen toolbar must not propagate to a zoomed canvas.
  if (full_->isChecked() && (widget == toolbar_ || widget == grip_ ||
                             (canvas && over_toolbar(pos)))) return true;
  if (edges_) drag_ = Drag::resize;
  else if (canvas && !collapsed_ && !contained && !over_toolbar(pos)) drag_ = Drag::pan;
  else if ((canvas || widget == toolbar_ || widget == grip_) && !full_->isChecked()) drag_ = Drag::move;
  else return false;
  origin_ = global;
  original_ = geometry();
  original_pan_ = base.pan;
  return true;
}

}  // namespace hdrshot

#include "ui/qt/analyzer_source_view.hpp"

#include <QEvent>
#include <QCoreApplication>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QPainter>
#include <QPainterPath>
#include <QTouchEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace hdrshot {
namespace {
// All geometry is in viewport DIPs. Clip the sample in source pixels before
// projecting it, but never close a path along the edge of the viewport.
struct PinMark {
  QPainterPath path;
  qreal stroke{};
  QString text;
  QRectF label;
};

PinMark pin_mark(const AnalyzerSourceView &view, const AnalyzerSourcePin &pin) {
  PinMark mark;
  QPointF label;
  if (pin.sample_size == 1) {
    const auto anchor = view.local_at({std::floor(pin.source.x()) + .5,
                                       std::floor(pin.source.y()) + .5});
    mark.stroke = 4;
    auto &path = mark.path;
    path.moveTo(anchor);
    path.lineTo(anchor + QPointF(0, -7));
    path.moveTo(anchor + QPointF(-6, -7));
    path.lineTo(anchor + QPointF(6, -7));
    path.lineTo(anchor + QPointF(3, -11));
    path.lineTo(anchor + QPointF(3, -17));
    path.lineTo(anchor + QPointF(5, -19));
    path.lineTo(anchor + QPointF(-5, -19));
    path.lineTo(anchor + QPointF(-3, -17));
    path.lineTo(anchor + QPointF(-3, -11));
    path.closeSubpath();
    label = anchor + QPointF(9, -19);
  } else {
    const auto b = view.sample_bounds(pin.source, pin.sample_size);
    const QRectF r(view.local_at(b.topLeft()), view.local_at(b.bottomRight()));
    mark.stroke = 3;
    mark.path.addRect(r);
    label = r.topLeft() + QPointF(0, -18);
  }
  mark.text = "#" + QString::number(pin.id);
  mark.label = QRectF(
      label, QSizeF(view.fontMetrics().horizontalAdvance(mark.text) + 6, 17));
  return mark;
}

class SourceOverlay final : public QWidget {
public:
  std::function<void(QPainter &)> paint;
  explicit SourceOverlay(QWidget *parent) : QWidget(parent) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_TranslucentBackground);
  }

protected:
  void paintEvent(QPaintEvent *) override {
    QPainter painter(this);
    if (paint)
      paint(painter);
  }
};
} // namespace

AnalyzerSourceView::AnalyzerSourceView(QWidget *parent) : QWidget(parent) {
  setObjectName("analyzerSourceView");
  setAccessibleName(
      /*% "Source Signal: zoom, pan, eyedropper, and analysis mask" */ qtTrId(
          "analyzer.source.accessibility"));
  setMouseTracking(true);
  setFocusPolicy(Qt::StrongFocus);
  setMinimumSize(1, 1);
  setAttribute(Qt::WA_AcceptTouchEvents);
  surface_ = new QWidget(this);
  surface_->setObjectName("analyzerSourceSurface");
  // A native NSView is a distinct input receiver. Transparent Qt hit testing
  // alone does not enable its mouse-moved delivery (hover used to need a click).
  surface_->setMouseTracking(true);
  surface_->setAttribute(Qt::WA_AcceptTouchEvents);
  surface_->installEventFilter(this);
  surface_->setAttribute(Qt::WA_NoSystemBackground);
  auto *overlay = new SourceOverlay(this);
  overlay_ = overlay;
  overlay_->setObjectName("analyzerSourceOverlay");
  overlay->paint = [this](QPainter &p) { draw_overlay(p); };
  setCursor(Qt::OpenHandCursor);
}
AnalyzerSourceView::~AnalyzerSourceView() = default;
QWidget *AnalyzerSourceView::presentation_surface() {
  // Native Qt children share the window backing store: a nominally transparent
  // sibling can carry an opaque copy of its parent's background. Native output
  // therefore owns ONE surface, including the explicit transparent marks image.
  // The QWidget overlay remains only for fixture/report raster rendering.
  native_presentation_ = true;
  overlay_->hide();
  surface_->setAttribute(Qt::WA_NativeWindow);
  (void)surface_->winId();
  return surface_;
}
void AnalyzerSourceView::set_source_size(QSize size) {
  source_size_ = size.expandedTo(QSize(1, 1));
  notify_view();
}
void AnalyzerSourceView::set_tools(bool picker, bool mask, bool ellipse) {
  if (picker_ == picker && mask_armed_ == mask && ellipse_ == ellipse)
    return;
  cancel_gesture();
  picker_ = picker;
  mask_armed_ = mask && !picker;
  ellipse_ = ellipse;
  if (picker_)
    update_cursor();
  else {
    hot_pin_ = 0;
    setCursor(mask_armed_ ? Qt::CrossCursor : Qt::OpenHandCursor);
  }
  invalidate_overlay();
}
void AnalyzerSourceView::set_sample_size(int size) {
  if (sample_size_ == size)
    return;
  sample_size_ = size;
  invalidate_overlay();
}
void AnalyzerSourceView::set_mask(std::optional<AnalyzerSourceMask> mask) {
  mask_ = mask;
  invalidate_overlay();
}
void AnalyzerSourceView::set_pins(std::vector<AnalyzerSourcePin> pins) {
  if (pins.size() == pins_.size() &&
      std::equal(pins.begin(), pins.end(), pins_.begin(), [](const auto &a, const auto &b) {
        return a.id == b.id && a.source == b.source && a.sample_size == b.sample_size;
      }))
    return;
  pins_ = std::move(pins);
  if (grabbed_pin_ && std::none_of(pins_.begin(), pins_.end(), [&](const auto &pin) {
        return pin.id == grabbed_pin_->id;
      })) {
    grabbed_pin_.reset();
    cancel_gesture();
  }
  update_cursor();
  invalidate_overlay();
}
void AnalyzerSourceView::set_transform(AnalyzerSourceTransform transform) {
  transform_ = transform;
  if (!std::isfinite(transform_.scale))
    transform_.scale = 1.;
  transform_.scale = std::clamp(transform_.scale, .01, 64.);
  if (!std::isfinite(transform_.pan.x()) || !std::isfinite(transform_.pan.y()))
    transform_.pan = {};
  notify_view();
}
double AnalyzerSourceView::effective_scale() const {
  return transform_.fit ? std::min(double(width()) / source_size_.width(),
                                   double(height()) / source_size_.height())
                        : transform_.scale;
}
QRectF AnalyzerSourceView::image_rect() const {
  const double scale = effective_scale();
  const QSizeF extent(source_size_.width() * scale,
                      source_size_.height() * scale);
  return QRectF(QPointF((width() - extent.width()) * .5,
                        (height() - extent.height()) * .5) +
                    transform_.pan,
                extent);
}
QPointF AnalyzerSourceView::source_at(QPointF local) const {
  return (local - image_rect().topLeft()) / std::max(.00001, effective_scale());
}
QPointF AnalyzerSourceView::local_at(QPointF source) const {
  return image_rect().topLeft() + source * effective_scale();
}
QRectF AnalyzerSourceView::sample_bounds(QPointF source, int size) const {
  const int half = (size - 1) / 2;
  return QRectF(std::floor(source.x()) - half, std::floor(source.y()) - half,
                size, size)
      .intersected(QRectF(QPointF(), source_size_));
}
bool AnalyzerSourceView::valid(QPointF source) const {
  return source.x() >= 0 && source.y() >= 0 &&
         source.x() < source_size_.width() &&
         source.y() < source_size_.height();
}
QPointF AnalyzerSourceView::bounded(QPointF source) const {
  return {std::clamp(source.x(), 0., source_size_.width() - .001),
          std::clamp(source.y(), 0., source_size_.height() - .001)};
}
void AnalyzerSourceView::fit() {
  transform_ = {};
  notify_view();
}
void AnalyzerSourceView::zoom_at(QPointF local, double factor) {
  const QPointF anchor = source_at(local);
  transform_.scale = std::clamp(effective_scale() * factor, .01, 64.);
  transform_.fit = false;
  transform_.pan += local - local_at(anchor);
  notify_view();
}
void AnalyzerSourceView::notify_view() {
  update_cursor();
  update();
  invalidate_overlay();
  if (view_changed)
    view_changed();
}
bool AnalyzerSourceView::transient_visible() const {
  return !report_mode_ && !multi_gesture_ && hover_.has_value() && !(pressed_ && mask_armed_);
}
void AnalyzerSourceView::set_report_mode(bool active) {
  report_mode_ = active;
  update();
  invalidate_overlay();
}
void AnalyzerSourceView::set_fixture_image(QImage image) {
  fixture_image_ = std::move(image);
  update();
}
void AnalyzerSourceView::resizeEvent(QResizeEvent *) {
  surface_->setGeometry(rect());
  overlay_->setGeometry(rect());
  if (!native_presentation_)
    overlay_->raise();
  notify_view();
}
void AnalyzerSourceView::paintEvent(QPaintEvent *) {
  QPainter p(this);
  if (report_mode_) {
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(rect(), Qt::transparent);
    return;
  }
  p.fillRect(rect(), QColor("#1b1b1b"));
  if (!fixture_image_.isNull()) {
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.drawImage(image_rect(), fixture_image_);
  }
}
void AnalyzerSourceView::draw_overlay(QPainter &p) {
  p.setFont(font());
  p.setRenderHint(QPainter::Antialiasing);
  p.setClipRect(rect());
  if (mask_) {
    QPainterPath shape;
    const QRectF bounds(local_at(mask_->bounds.topLeft()),
                        local_at(mask_->bounds.bottomRight()));
    if (mask_->ellipse)
      shape.addEllipse(bounds);
    else
      shape.addRect(bounds);
    QPainterPath outside;
    outside.addRect(rect());
    outside.addPath(shape);
    outside.setFillRule(Qt::OddEvenFill);
    if (!fixture_image_.isNull() && !report_mode_)
      p.fillPath(outside, QColor(0, 0, 0, 160));
    p.setPen(QPen(QColor("#f7f7f7"), 1.3, Qt::DashLine));
    p.drawPath(shape);
  }
  if (picker_visible()) {
    const QRectF b = sample_bounds(*hover_, sample_size_);
    QRectF r(local_at(b.topLeft()), local_at(b.bottomRight()));
    p.save();
    p.setClipRect(image_rect(), Qt::IntersectClip);
    p.setPen(QPen(QColor("#1f1f1f"), 3));
    p.drawRect(r);
    p.setPen(QPen(QColor("#ffdb7b"), 1));
    p.drawRect(r);
    const auto center = r.center();
    p.drawLine(center - QPointF(7, 0), center + QPointF(7, 0));
    p.drawLine(center - QPointF(0, 7), center + QPointF(0, 7));
    p.restore();
  }
  const auto draw_pin = [&](const AnalyzerSourcePin &pin, bool hot) {
    const auto mark = pin_mark(*this, pin);
    const QColor ink(hot ? "#d5d5d5" : "#f7f7f7");
    p.setPen(QPen(QColor("#1f1f1f"), mark.stroke));
    p.drawPath(mark.path);
    p.setPen(QPen(ink, pin.sample_size == 1 ? 1.5 : 1.));
    p.drawPath(mark.path);
    p.fillRect(mark.label, hot ? QColor("#4b4b4b") : QColor(31, 31, 31, 230));
    p.setPen(ink);
    p.drawText(mark.label, Qt::AlignCenter, mark.text);
  };
  // Keep the grabbed mark visible even while crossing a coincident pin.
  // Retained reports always use the original order and ink.
  const AnalyzerSourcePin *hot = nullptr;
  for (const auto &pin : pins_) {
    if (!report_mode_ && pin.id == hot_pin_)
      hot = &pin;
    else
      draw_pin(pin, false);
  }
  if (hot)
    draw_pin(*hot, true);
}
QImage AnalyzerSourceView::retained_overlay(double pixel_ratio) {
  const bool previous = report_mode_;
  report_mode_ = true;
  QImage image(QSize(int(std::lround(width() * pixel_ratio)),
                     int(std::lround(height() * pixel_ratio))),
               QImage::Format_RGBA8888);
  image.fill(Qt::transparent);
  image.setDevicePixelRatio(pixel_ratio);
  QPainter p(&image);
  draw_overlay(p);
  p.end();
  report_mode_ = previous;
  return image;
}
bool AnalyzerSourceView::clear_empty_presentation_overlay() {
  // Match draw_overlay's three sources of marks, including temporary picker
  // suppression during report capture and multi-touch gestures.
  if (mask_ || !pins_.empty() || picker_visible())
    return false;
  presentation_overlay_ = {};
  return true;
}
QImage AnalyzerSourceView::presentation_overlay(double pixel_ratio) {
  const QSize size(int(std::lround(width() * pixel_ratio)),
                   int(std::lround(height() * pixel_ratio)));
  if (overlay_dirty_ || presentation_overlay_.size() != size ||
      presentation_overlay_.devicePixelRatio() != pixel_ratio) {
    presentation_overlay_ = QImage(size, QImage::Format_RGBA8888);
    presentation_overlay_bytes_ += std::uint64_t(presentation_overlay_.sizeInBytes());
    presentation_overlay_.fill(Qt::transparent);
    presentation_overlay_.setDevicePixelRatio(pixel_ratio);
    QPainter p(&presentation_overlay_);
    draw_overlay(p);
    overlay_dirty_ = false;
  }
  return presentation_overlay_;
}
void AnalyzerSourceView::invalidate_overlay() {
  overlay_dirty_ = true;
  overlay_->update();
  if (overlay_changed)
    overlay_changed();
}
bool AnalyzerSourceView::in_viewport(QPointF local) const {
  return local.x() >= 0 && local.x() < width() &&
         local.y() >= 0 && local.y() < height();
}
std::optional<AnalyzerSourcePin> AnalyzerSourceView::hit_pin(QPointF local) const {
  if (!picker_ || multi_gesture_ || !in_viewport(local))
    return {};
  const QRectF viewport(rect());
  std::optional<AnalyzerSourcePin> hit;
  constexpr double radius = 3.; // DIPs from the stroke centre at every zoom.
  double nearest = radius;
  for (const auto &pin : pins_) {
    const auto mark = pin_mark(*this, pin);
    if (mark.label.contains(local)) {
      hit = pin;
      nearest = -1.; // Labels beat every outline. Later labels still win.
      continue;
    }
    const auto &path = mark.path;
    if (nearest < 0 || !path.boundingRect()
                            .adjusted(-radius, -radius, radius, radius)
                            .contains(local))
      continue;
    if (pin.sample_size == 1) {
      if (!viewport.contains(path.boundingRect())) {
        QPainterPathStroker stroker;
        stroker.setWidth(mark.stroke);
        if (!stroker.createStroke(path).intersects(viewport))
          continue;
      }
      if (path.contains(local)) {
        hit = pin;
        nearest = 0;
        continue;
      }
    }
    // Pin and box paths contain only line segments. Test each edge before
    // adding the hit tolerance so invisible edges cannot steal clicks.
    for (int i = 1; i < path.elementCount(); ++i) {
      if (path.elementAt(i).isMoveTo())
        continue;
      const QPointF a = path.elementAt(i - 1), b = path.elementAt(i);
      const auto half = mark.stroke * .5;
      if (!QRectF(a, b).normalized().adjusted(-half, -half, half, half)
               .intersects(viewport))
        continue;
      const auto v = b - a;
      const auto t = std::clamp(QPointF::dotProduct(local - a, v) /
                                    QPointF::dotProduct(v, v), 0., 1.);
      const double distance = QLineF(local, a + v * t).length();
      if (distance <= nearest) {
        nearest = distance;
        hit = pin;
      }
    }
  }
  return hit;
}
void AnalyzerSourceView::update_cursor() {
  // Non-picker hosts own their cursors, including pin-window resize edges,
  // closed-hand panning and passive thumbnail/preview surfaces.
  if (!picker_)
    return;
  const auto pin = pressed_ ? grabbed_pin_
                   : pointer_ ? hit_pin(*pointer_)
                              : std::nullopt;
  hot_pin_ = pin ? pin->id : 0;
  const auto shape = hot_pin_ ? Qt::SizeAllCursor : Qt::CrossCursor;
  if (cursor().shape() != shape)
    setCursor(shape);
}
void AnalyzerSourceView::update_hover(QPointF local) {
  pointer_ = in_viewport(local) ? std::optional<QPointF>(local) : std::nullopt;
  update_cursor();
  const QPointF source = source_at(local);
  hover_ = pointer_ && valid(source)
               ? std::optional<QPointF>(source) : std::nullopt;
  if (hover_changed)
    hover_changed((pressed_ && mask_armed_) || multi_gesture_ ? std::nullopt
                                                              : hover_);
  // During a pin drag set_pins invalidates only when the pixel actually
  // changes. Sub-pixel motion must not upload a second viewport-sized raster.
  if (picker_ && !(grabbed_pin_ && moved_))
    invalidate_overlay();
}
void AnalyzerSourceView::mousePressEvent(QMouseEvent *e) {
  if (e->button() != Qt::LeftButton)
    return;
  // A fresh physical press is an explicit new sequence, including when an OS
  // native gesture was interrupted without delivering End. Do not roll back
  // the completed pan/zoom, or leave tools permanently latched off.
  if (multi_gesture_ && e->source() != Qt::MouseEventNotSynthesized) {
    e->accept();
    return;
  }
  if (multi_gesture_)
    finish_multi_gesture(e->position(), false);
  if (pressed_)
    cancel_gesture();
  pressed_ = true;
  moved_ = false;
  press_point_ = last_point_ = e->position();
  press_source_ = source_at(press_point_);
  grabbed_pin_ = hit_pin(press_point_);
  old_mask_ = mask_;
  old_transform_ = transform_;
  setFocus();
  grabbing_mouse_ = true;
  grabMouse();
  grabbing_mouse_ = false;
  if (!pressed_)
    return;
  if (mask_armed_ && valid(source_at(e->position()))) {
    const auto source = bounded(source_at(e->position()));
    mask_ = AnalyzerSourceMask{QRectF(source, source), ellipse_};
  }
  if (gesture_changed)
    gesture_changed(true);
  update_hover(e->position());
  e->accept();
}
void AnalyzerSourceView::mouseMoveEvent(QMouseEvent *e) {
  // Some native trackpad and wheel streams omit their final End event. An
  // ordinary mouse move is the next unambiguous pointer action and must
  // restore picker hover; Qt's touch-synthesized moves are still part of the
  // active multi-finger gesture.
  if (multi_gesture_ && !multi_touch_active_ &&
      e->source() == Qt::MouseEventNotSynthesized && !e->buttons()) {
    finish_multi_gesture(e->position(), false);
    e->accept();
    return;
  }
  if (pressed_ && !e->buttons().testFlag(Qt::LeftButton))
    finish_gesture(last_point_, true);
  if (pressed_ && !multi_gesture_) {
    update_drag(e->position());
    if (mask_armed_ && valid(press_source_) && mask_) {
      mask_->bounds = QRectF(bounded(press_source_),
                             bounded(source_at(e->position())))
                          .normalized();
      if (moved_ && mask_changed)
        mask_changed(mask_);
    } else if (!picker_ && !mask_armed_) {
      if (transform_.fit) {
        transform_.scale = effective_scale();
        transform_.fit = false;
      }
      transform_.pan += e->position() - last_point_;
      notify_view();
    }
    last_point_ = e->position();
  }
  update_hover(e->position());
  e->accept();
}
void AnalyzerSourceView::update_drag(QPointF local) {
  if (!moved_ && QLineF(press_point_, local).length() > 4) {
    moved_ = true;
    if (grabbed_pin_)
      invalidate_overlay(); // Hide the hover box even at sub-pixel zoom deltas.
  }
  if (moved_ && grabbed_pin_)
    move_pin(source_at(local) - press_source_);
}
void AnalyzerSourceView::move_pin(QPointF delta) {
  const auto origin = grabbed_pin_->source;
  const auto point = bounded({std::floor(origin.x()) + .5 + delta.x(),
                              std::floor(origin.y()) + .5 + delta.y()});
  const QPoint pixel(int(std::floor(point.x())), int(std::floor(point.y())));
  // The callback synchronously replaces pins_. Do not carry a reference to
  // its elements into the callback or send a duplicate update on release.
  const auto id = grabbed_pin_->id;
  const bool changed = std::any_of(pins_.begin(), pins_.end(), [&](const auto &pin) {
    return pin.id == id && pin.source != pixel;
  });
  if (changed && pin_moved)
    pin_moved(id, pixel);
}
void AnalyzerSourceView::finish_gesture(QPointF local, bool cancel) {
  if (!pressed_)
    return;
  if (!cancel && picker_)
    update_drag(local); // A compressed event stream may omit the final move.
  const bool pin = !cancel && !moved_ && picker_ && !multi_gesture_;
  if (cancel) {
    transform_ = old_transform_;
    mask_ = old_mask_;
    if (grabbed_pin_ && moved_)
      move_pin({});
  } else if (mask_armed_ && !moved_)
    mask_ = old_mask_;
  grabbed_pin_.reset();
  pressed_ = false;
  releaseMouse();
  if (mask_changed && mask_armed_)
    mask_changed(mask_);
  if (pin && in_viewport(local) && valid(source_at(local)) && pin_requested)
    pin_requested(bounded(source_at(local)), sample_size_);
  if (gesture_changed)
    gesture_changed(false);
  // A real release supplies a fresh position. Cancellation only has the
  // last mouse move, which may predate a Leave from the native child.
  if (!cancel || pointer_)
    update_hover(local);
  notify_view();
}
void AnalyzerSourceView::mouseReleaseEvent(QMouseEvent *e) {
  if (e->button() == Qt::LeftButton)
    finish_gesture(e->position(), false);
  e->accept();
}
bool AnalyzerSourceView::cancel_gesture() {
  if (!pressed_ && !multi_gesture_)
    return false;
  if (multi_gesture_)
    finish_multi_gesture(last_point_, true);
  else
    finish_gesture(last_point_, true);
  return true;
}
void AnalyzerSourceView::begin_multi_gesture(QPointF local) {
  cancel_gesture();
  old_transform_ = transform_;
  multi_gesture_ = true;
  update_cursor();
  touch_distance_ = 0.;
  last_point_ = local;
  hover_.reset();
  if (hover_changed)
    hover_changed({});
  if (gesture_changed)
    gesture_changed(true);
  invalidate_overlay();
}
void AnalyzerSourceView::finish_multi_gesture(QPointF local, bool cancel) {
  if (!multi_gesture_)
    return;
  if (cancel)
    transform_ = old_transform_;
  multi_gesture_ = false;
  multi_touch_active_ = false;
  touch_distance_ = 0.;
  if (gesture_changed)
    gesture_changed(false);
  if (!cancel || pointer_)
    update_hover(local);
  notify_view();
}
void AnalyzerSourceView::clear_hover() {
  pointer_.reset();
  update_cursor();
  hover_.reset();
  if (hover_changed)
    hover_changed({});
  if (picker_)
    invalidate_overlay();
}
void AnalyzerSourceView::leaveEvent(QEvent *) {
  // Keep the grab and its preview until release or explicit cancellation.
  clear_hover();
}
void AnalyzerSourceView::wheelEvent(QWheelEvent *e) {
  if (pressed_)
    finish_gesture(last_point_, true);
  if (e->phase() == Qt::ScrollBegin && !multi_gesture_)
    begin_multi_gesture(e->position());
  const bool moving = !e->pixelDelta().isNull() || !e->angleDelta().isNull();
  if (moving && (e->phase() != Qt::NoScrollPhase || !e->pixelDelta().isNull()) &&
      !e->modifiers().testFlag(Qt::ControlModifier)) {
    if (transform_.fit) {
      transform_.scale = effective_scale();
      transform_.fit = false;
    }
    transform_.pan += e->pixelDelta().isNull() ? QPointF(e->angleDelta()) / 8.
                                             : QPointF(e->pixelDelta());
    notify_view();
  } else if (moving) {
    const double delta = e->pixelDelta().isNull() ? e->angleDelta().y()
                                                  : e->pixelDelta().y() * 8.;
    zoom_at(e->position(), std::exp(delta * .0018));
  }
  last_point_ = e->position();
  if (e->phase() == Qt::ScrollEnd)
    finish_multi_gesture(e->position(), false);
  else
    update_hover(e->position());
  e->accept();
}
bool AnalyzerSourceView::eventFilter(QObject *object, QEvent *event) {
  if (object == surface_) {
    // The surface fills rect(), so native-child local coordinates are exactly
    // the Source coordinates. Consume here to avoid duplicate parent bubbling.
    switch (event->type()) {
    case QEvent::UngrabMouse:
      // The child can relinquish its implicit press grab as this parent
      // takes over. Only a genuine loss of the parent's grab cancels.
      if (!grabbing_mouse_ && mouseGrabber() != this && pressed_)
        cancel_gesture();
      break;
    case QEvent::WindowDeactivate:
      cancel_gesture();
      break;
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease:
    case QEvent::MouseMove:
    case QEvent::Wheel:
    case QEvent::NativeGesture:
    case QEvent::TouchBegin:
    case QEvent::TouchUpdate:
    case QEvent::TouchEnd:
    case QEvent::TouchCancel:
    case QEvent::Leave:
      QCoreApplication::sendEvent(this, event);
      return true;
    default:
      break;
    }
  }
  return QWidget::eventFilter(object, event);
}
bool AnalyzerSourceView::event(QEvent *event) {
  if (event->type() == QEvent::Hide) {
    // Hiding a native child does not guarantee a preceding Leave.
    clear_hover();
    cancel_gesture();
  }
  if (event->type() == QEvent::UngrabMouse && pressed_)
    cancel_gesture();
  if (event->type() == QEvent::NativeGesture) {
    auto *e = static_cast<QNativeGestureEvent *>(event);
    if (e->gestureType() == Qt::BeginNativeGesture)
      begin_multi_gesture(e->position());
    if (e->gestureType() == Qt::ZoomNativeGesture) {
      if (!multi_gesture_)
        begin_multi_gesture(e->position());
      zoom_at(e->position(), 1. + e->value());
    }
    if (e->gestureType() == Qt::PanNativeGesture) {
      if (!multi_gesture_)
        begin_multi_gesture(e->position());
      if (transform_.fit) {
        transform_.scale = effective_scale();
        transform_.fit = false;
      }
      transform_.pan += e->delta();
      notify_view();
    }
    last_point_ = e->position();
    if (e->gestureType() == Qt::EndNativeGesture)
      finish_multi_gesture(e->position(), false);
    e->accept();
    return true;
  }
  if (event->type() == QEvent::TouchBegin ||
      event->type() == QEvent::TouchUpdate ||
      event->type() == QEvent::TouchEnd ||
      event->type() == QEvent::TouchCancel) {
    auto *e = static_cast<QTouchEvent *>(event);
    const auto &points = e->points();
    if (event->type() == QEvent::TouchCancel ||
        event->type() == QEvent::TouchEnd) {
      multi_touch_active_ = false;
      finish_multi_gesture(touch_center_, event->type() == QEvent::TouchCancel);
      e->accept();
      return true;
    }
    if (points.size() >= 2) {
      const QPointF center = (points[0].position() + points[1].position()) * .5;
      const double distance =
          QLineF(points[0].position(), points[1].position()).length();
      if (!multi_gesture_) {
        begin_multi_gesture(center);
      } else if (touch_distance_ > 0.) {
        zoom_at(touch_center_, distance / touch_distance_);
        transform_.pan += center - touch_center_;
        notify_view();
      }
      multi_touch_active_ = true;
      touch_center_ = center;
      last_point_ = center;
      touch_distance_ = std::max(1., distance);
      hover_.reset();
      if (hover_changed)
        hover_changed({});
    } else if (multi_gesture_)
      finish_multi_gesture(touch_center_, false);
    e->accept();
    return true;
  }
  if (event->type() == QEvent::WindowDeactivate)
    cancel_gesture();
  return QWidget::event(event);
}
} // namespace hdrshot

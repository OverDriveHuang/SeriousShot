#include "ui/qt/analyzer_swatch_panel.hpp"
#include "ui/qt/analyzer_control_style.hpp"
#include "ui/qt/analyzer_reading_grid.hpp"

#include "domain/analysis/math.hpp"

#include <QApplication>
#include <QClipboard>
#include <QBoxLayout>
#include <QEvent>
#include <QFocusEvent>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QGuiApplication>
#include <QHideEvent>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <QSizePolicy>
#include <QStyle>
#include <QToolButton>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace hdrshot {
namespace {
constexpr qint64 pair_success_hold_ms = 120;
constexpr qint64 pair_success_fade_ms = 350;
constexpr qint64 pair_success_total_ms = pair_success_hold_ms + pair_success_fade_ms;

class TransientOverlay final : public QWidget {
public:
  TransientOverlay(QWidget *parent, std::function<void(QPainter &)> paint)
      : QWidget(parent), paint_(std::move(paint)) {
    setObjectName("analyzerSwatchTransientOverlay");
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_TranslucentBackground);
  }

protected:
  void paintEvent(QPaintEvent *) override {
    if (!paint_)
      return;
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    paint_(painter);
  }

private:
  std::function<void(QPainter &)> paint_;
};

QColor color_of(const std::optional<std::array<float, 3>> &value) {
  if (!value)
    return QColor("#494949");
  return QColor::fromRgbF(float(std::clamp(double((*value)[0]), 0., 1.)),
                          float(std::clamp(double((*value)[1]), 0., 1.)),
                          float(std::clamp(double((*value)[2]), 0., 1.)));
}

class PairHandle final : public analyzer_control_style::PressToolButton {
public:
  explicit PairHandle(std::uint64_t id, QWidget *parent) : PressToolButton(parent), id_(id) {
    setProperty("swatchId", QVariant::fromValue<qulonglong>(id));
    QPixmap symbol(40, 40);
    symbol.setDevicePixelRatio(2);
    symbol.fill(Qt::transparent);
    QPainter painter(&symbol);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor("#e5e5e5"), 1.8, Qt::SolidLine,
                        Qt::RoundCap, Qt::RoundJoin));
    painter.drawPolyline(QPolygonF{{2.5, 16}, {9, 3}, {15.5, 16}, {2.5, 16}});
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor("#bfbfbf"));
    painter.drawEllipse(QPointF(17, 9.5), 2, 2);
    painter.end();
    setIcon(QIcon(symbol));
    analyzer_control_style::set_icon_button(this);
    setObjectName("analyzerSwatchPairHandle" + QString::number(id));
    setAccessibleName(
        /*% "Pair swatch #%1" */ qtTrId("analyzer.swatch.pair_accessibility")
            .arg(id));
    setToolTip(/*% "Pair Δ: drag or click, then choose the target Δ" */ qtTrId(
        "analyzer.swatch.pairing_hint"));
    setCursor(Qt::CrossCursor);
    setFocusPolicy(Qt::StrongFocus);
    connect(this, &QToolButton::clicked, this, [this] {
      if (clickedPair) clickedPair(id_);
    });
  }
  std::function<void(std::uint64_t, QPoint)> dropped;
  std::function<void(std::uint64_t)> clickedPair;
  std::function<void(QWidget *)> pressStarted;
  std::function<void(std::uint64_t, QPoint)> dragStarted;
  std::function<void(std::uint64_t, QPoint)> dragMoved;

protected:
  bool event(QEvent *event) override {
    if (event->type() == QEvent::Hide || event->type() == QEvent::WindowDeactivate ||
        event->type() == QEvent::UngrabMouse ||
        (event->type() == QEvent::EnabledChange && !isEnabled()) ||
        (event->type() == QEvent::FocusOut &&
         static_cast<QFocusEvent *>(event)->reason() != Qt::PopupFocusReason))
      cancel_drag();
    return PressToolButton::event(event);
  }
  void mousePressEvent(QMouseEvent *event) override {
    if (event->button() != Qt::LeftButton)
      return QToolButton::mousePressEvent(event);
    pressed_ = event->position().toPoint();
    dragging_ = false;
    canceled_ = false;
    setDown(true);
    if (pressStarted)
      pressStarted(this);
    event->accept();
  }
  void mouseMoveEvent(QMouseEvent *event) override {
    if (canceled_) {
      event->accept();
      return;
    }
    if (!(event->buttons() & Qt::LeftButton))
      return QToolButton::mouseMoveEvent(event);
    if (!dragging_ && (event->position().toPoint() - pressed_).manhattanLength() >=
                           QApplication::startDragDistance()) {
      dragging_ = true;
      if (dragStarted)
        dragStarted(id_, event->globalPosition().toPoint());
    }
    if (dragging_ && dragMoved)
      dragMoved(id_, event->globalPosition().toPoint());
    setDown(!dragging_ && rect().contains(event->position().toPoint()));
    event->accept();
  }
  void mouseReleaseEvent(QMouseEvent *event) override {
    if (event->button() != Qt::LeftButton)
      return;
    setDown(false);
    if (canceled_) {
      canceled_ = false;
      event->accept();
      return;
    }
    const bool was_dragging = dragging_;
    dragging_ = false;
    if (was_dragging) {
      if (dropped)
        dropped(id_, event->globalPosition().toPoint());
    } else if (clickedPair && rect().contains(event->position().toPoint())) {
      clickedPair(id_);
    }
    event->accept();
  }
public:
  void cancel_drag() {
    setDown(false);
    dragging_ = false;
    canceled_ = true;
    if (QWidget::mouseGrabber() == this)
      releaseMouse();
  }

private:
  std::uint64_t id_{};
  QPoint pressed_;
  bool dragging_{};
  bool canceled_{};
};

QLabel *color_chip(const QString &name, QWidget *parent) {
  auto *chip = new QLabel(parent);
  chip->setObjectName(name);
  chip->setFixedSize(20, 20);
  return chip;
}
QIcon unlink_icon() {
  QPixmap pixmap(analyzer_control_style::icon_canvas_side * 2,
                 analyzer_control_style::icon_canvas_side * 2);
  pixmap.setDevicePixelRatio(2);
  pixmap.fill(Qt::transparent);
  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setPen(QPen(QColor(analyzer_control_style::danger_foreground), 2, Qt::SolidLine, Qt::RoundCap,
                      Qt::RoundJoin));
  painter.drawRoundedRect(QRect(2, 6, 9, 6), 3, 3);
  painter.drawRoundedRect(QRect(9, 8, 9, 6), 3, 3);
  painter.drawLine(QPoint(6, 15), QPoint(14, 5));
  return QIcon(pixmap);
}
bool same_request(const analysis::SampleRequest &a,
                  const analysis::SampleRequest &b) {
  return a.id == b.id && a.x == b.x && a.y == b.y && a.side == b.side &&
         a.respect_mask == b.respect_mask;
}
void set_chip(QLabel *chip, const std::optional<std::array<float, 3>> &color,
              int radius = 3) {
  const auto style = QString("background:%1;border-radius:%2px;")
                         .arg(color_of(color).name()).arg(radius);
  if (chip->styleSheet() != style)
    chip->setStyleSheet(style);
}
const analysis::SampleResult *sample_for(const analysis::ResultRef &result,
                                         const analysis::SampleRequest &request) {
  if (!result)
    return nullptr;
  for (const auto &sample : result->samples)
    if (same_request(sample.request, request))
      return &sample;
  return nullptr;
}
// The sample identity and the coordinates have different emphasis. Keep the
// same plain text for assistive technology and for copying the entire card.
class SwatchTitle final : public QWidget {
public:
  using QWidget::QWidget;

  void bind(const analysis::SampleRequest &sample) {
    const auto id = "#" + QString::number(sample.id);
    const auto coords = QString("%1, %2").arg(sample.x).arg(sample.y);
    const auto side = QString("%1×%1").arg(sample.side);
    if (id == id_ && coords == coords_ && side == side_)
      return;
    id_ = id;
    coords_ = coords;
    side_ = side;
    setAccessibleName(id + " · " + coords + " · " + side);
    setToolTip(accessibleName());
    update();
  }

protected:
  void paintEvent(QPaintEvent *) override {
    using namespace analyzer_grid_style;
    QPainter p(this);
    auto id_font = number_font(font(), 13);
    id_font.setBold(true);
    const auto detail = number_font(font(), 11);
    const QString all = coords_ + "   ·   " + side_;
    const bool together = height() <= 30 &&
        QFontMetricsF(detail).horizontalAdvance(all) +
        QFontMetricsF(id_font).horizontalAdvance(id_) + 8 <= width();
    const int id_width = std::min(width() / 2, QFontMetrics(id_font).horizontalAdvance(id_) + 2);
    QRectF top(0, 0, width(), together ? height() : height() / 2);
    p.setFont(id_font);
    p.setPen(number);
    draw_text(p, QRectF(0, 0, id_width, top.height()), Qt::AlignLeft, id_);
    p.setFont(detail);
    p.setPen(label);
    draw_text(p, top.adjusted(id_width + 5, 0, 0, 0), Qt::AlignLeft,
              together ? all : side_);
    if (!together)
      draw_text(p, top.translated(0, top.height()), Qt::AlignLeft, coords_);
  }

private:
  QString id_, coords_, side_;
};

class SwatchHeader final : public QWidget {
public:
  explicit SwatchHeader(QWidget *parent) : QWidget(parent) {
    color = color_chip("analyzerSwatchColor", this);
    color->setFixedSize(44, 44);
    title = new SwatchTitle(this);
    primary = new AnalyzerReadingGrid(AnalyzerReadingGrid::Layout::primary, this);
    actions = new QWidget(this);
    buttons = new QHBoxLayout(actions);
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(7);
  }

  void fit_width(int viewport_width) {
    // Budget the same title column on every card, including four-digit
    // coordinates. A scrollbar may move every header across this threshold.
    wide_ = viewport_width >= 495;
    const int h = primary->sizeHint().height();
    const int needed = wide_ ? std::max(44, h) : 34 + h;
    if (maximumHeight() != needed)
      setFixedHeight(needed);
    place();
  }

  QLabel *color;
  SwatchTitle *title;
  AnalyzerReadingGrid *primary;
  QWidget *actions;
  QHBoxLayout *buttons;

protected:
  void resizeEvent(QResizeEvent *) override { place(); }

private:
  void place() {
    const int side = analyzer_control_style::icon_button_side;
    const int controls = 3 * side + 14;
    const int left = color->width() + 9;
    const int right = width() - controls;
    const int h = primary->sizeHint().height();
    color->move(0, (height() - color->height()) / 2);
    actions->setGeometry(right, wide_ ? (height() - side) / 2 : 0, controls, side);
    if (wide_) {
      title->setGeometry(left, 0, 63, height());
      primary->setGeometry(left + 67, (height() - h) / 2, right - left - 74, h);
    } else {
      title->setGeometry(left, 0, right - left - 4, side);
      primary->setGeometry(left, side + 4, width() - left, h);
    }
  }
  bool wide_{};
};

QString signed_difference(double value, int precision = 2) {
  auto text = reading_number(value, precision);
  if (value > 0 && text != QString::number(0., 'f', precision))
    text.prepend('+');
  return text;
}

class PairComponents final : public QWidget {
public:
  explicit PairComponents(QWidget *parent) : QWidget(parent) {
    setFixedHeight(22);
  }

  void bind(const analysis::PairEvaluation &evaluation) {
    names_[0] = evaluation.metric == analysis::PairMetric::itp ? "ΔI" : "ΔL";
    const auto &terms = evaluation.components;
    values_[0] = terms ? signed_difference(terms->lightness_or_intensity) : "—";
    values_[1] = terms ? signed_difference(terms->hue) : "—";
    values_[2] = terms ? signed_difference(terms->chroma) : "—";
    angle_ = terms && terms->hue_degrees
                 ? "(" + signed_difference(*terms->hue_degrees, 1) + "°)"
                 : "(—)";
    setAccessibleName(names_[0] + " " + values_[0] + "   ΔH " + values_[1] +
                      " " + angle_ + "   ΔC " + values_[2]);
    setToolTip(accessibleName());
    update();
  }

protected:
  void paintEvent(QPaintEvent *) override {
    using namespace analyzer_grid_style;
    QPainter p(this);
    const int edge = width() * 10 / 38;
    const int x[] = {0, edge, width() - edge, width()};
    const auto digits = number_font(font(), width() < 310 ? 11 : 12);
    const auto degrees = number_font(font(), 11);
    for (std::size_t i = 0; i < 3; ++i) {
      if (i)
        p.fillRect(x[i], 3, 1, height() - 6, rule);
      const auto name = names_[i] + "  ";
      const auto value = values_[i];
      const auto angle = i == 1 ? " " + angle_ : QString();
      const QFontMetricsF fm(digits);
      const qreal a = fm.horizontalAdvance(name), b = fm.horizontalAdvance(value);
      const qreal c = QFontMetricsF(degrees).horizontalAdvance(angle);
      const qreal available = std::max(1, x[i + 1] - x[i] - 5);
      const qreal factor = std::min(1., available / (a + b + c));
      const qreal start = (x[i + 1] + x[i] - factor * (a + b + c)) / 2.;
      p.save();
      p.translate(start, 0);
      p.scale(factor, 1.);
      p.setFont(digits);
      p.setPen(heading);
      draw_text(p, {0, 0, a, qreal(height())}, Qt::AlignLeft, name);
      p.setPen(number);
      draw_text(p, {a, 0, b, qreal(height())}, Qt::AlignLeft, value);
      p.setFont(degrees);
      p.setPen(heading);
      draw_text(p, {a + b, 0, c, qreal(height())}, Qt::AlignLeft, angle);
      p.restore();
    }
  }

private:
  std::array<QString, 3> names_{"", "ΔH", "ΔC"}, values_;
  QString angle_;
};

// On narrow viewports a long sample ID or total must give up spacing before
// the unlink button or any part of the two-line row leaves the viewport.
class PairLabel final : public QLabel {
public:
  PairLabel(const QString &text, QWidget *parent) : QLabel(text, parent) {
    setMinimumWidth(1);
  }

protected:
  void paintEvent(QPaintEvent *event) override {
    if (width() >= sizeHint().width())
      return QLabel::paintEvent(event);
    QPainter painter(this);
    painter.setPen(analyzer_grid_style::number);
    analyzer_grid_style::draw_text(painter, rect(), Qt::AlignLeft, text());
  }
};

class PairRow final : public QFrame {
public:
  PairRow(const analysis::SwatchPair &pair, const QString &suffix, QWidget *parent)
      : QFrame(parent), link(pair) {
    setObjectName("analyzerSwatchPairRow" + suffix);
    setProperty("pairSource", QVariant::fromValue<qulonglong>(pair.source_id));
    setProperty("pairTarget", QVariant::fromValue<qulonglong>(pair.target_id));
    setAccessibleName(
        /*% "Pair swatches #%1 and #%2" */ qtTrId("analyzer.swatch.pair_row_accessibility")
            .arg(pair.source_id).arg(pair.target_id));
    setProperty("swatchPairRow", true);
    setStyleSheet("QFrame[swatchPairRow=\"true\"]"
                  "{border:0;background:#232323;}");
    auto *pair_layout = new QVBoxLayout(this);
    pair_layout->setContentsMargins(4, 4, 4, 6);
    pair_layout->setSpacing(2);
    auto *result_line = new QWidget(this);
    result_line->setObjectName("analyzerSwatchPairResultLine" + suffix);
    auto *result_layout = new QHBoxLayout(result_line);
    result_layout->setContentsMargins(2, 0, 2, 0);
    result_layout->setSpacing(5);
    auto *endpoints = new QWidget(result_line);
    endpoints->setObjectName("analyzerSwatchPairEndpoints" + suffix);
    auto *endpoint_layout = new QHBoxLayout(endpoints);
    endpoint_layout->setContentsMargins(0, 0, 0, 0);
    endpoint_layout->setSpacing(4);
    color_a = color_chip("analyzerPairColorA_" + suffix, endpoints);
    color_b = color_chip("analyzerPairColorB_" + suffix, endpoints);
    color_a->setAccessibleName(/*% "Color of paired swatch #%1" */ qtTrId(
                                   "analyzer.swatch.pair_color_accessibility")
                                   .arg(pair.source_id));
    color_b->setAccessibleName(
        qtTrId("analyzer.swatch.pair_color_accessibility")
            .arg(pair.target_id));
    endpoint_layout->addWidget(color_a);
    endpoint_layout->addWidget(new PairLabel("#" + QString::number(pair.source_id), endpoints));
    endpoint_layout->addWidget(new QLabel("→", endpoints));
    endpoint_layout->addWidget(color_b);
    endpoint_layout->addWidget(new PairLabel("#" + QString::number(pair.target_id), endpoints));
    result_layout->addWidget(endpoints);
    value = new PairLabel({}, result_line);
    value->setStyleSheet("font-weight:bold;");
    value->setObjectName("analyzerSwatchPairValue" + suffix);
    metric = new PairLabel({}, result_line);
    metric->setObjectName("analyzerSwatchPairMetric" + suffix);
    auto *separator = new QWidget(result_line);
    separator->setFixedSize(1, 16);
    separator->setStyleSheet("background:#4f4f4f;");
    separator->setObjectName("analyzerSwatchPairSeparator" + suffix);
    result_layout->addWidget(separator);
    result_layout->addWidget(metric);
    result_layout->addWidget(value);
    result_layout->addStretch(1);
    unlink = new analyzer_control_style::CenteredTextToolButton(result_line);
    unlink->setObjectName("analyzerUnlinkSwatchPair" + suffix);
    unlink->setIcon(unlink_icon());
    unlink->setIconSize(QSize(16, 16));
    unlink->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    unlink->setText(/*% "Unlink" */ qtTrId("analyzer.swatch.unlink"));
    unlink->setToolTip(
        /*% "Unlink #%1 from #%2" */ qtTrId("analyzer.swatch.unlink_tooltip")
            .arg(pair.source_id)
            .arg(pair.target_id));
    unlink->setAccessibleName(unlink->toolTip());
    analyzer_control_style::set_danger_text_button(unlink);
    unlink->ensurePolished();
    unlink->setFixedWidth(unlink->fontMetrics().horizontalAdvance(unlink->text()) + 32);
    result_layout->addWidget(unlink);
    pair_layout->addWidget(result_line);
    components = new PairComponents(this);
    components->setObjectName("analyzerSwatchPairComponents" + suffix);
    pair_layout->addWidget(components);
    setFocusPolicy(Qt::StrongFocus);
  }

  void bind(const analysis::PairEvaluation &evaluation) {
    set_chip(color_a, evaluation.source_color);
    set_chip(color_b, evaluation.target_color);
    metric->setText(evaluation.metric == analysis::PairMetric::itp ? "ΔE_ITP" : "ΔE00");
    value->setText(evaluation.value ? reading_number(*evaluation.value, 2) : "—");
    value->setToolTip(evaluation.state == analysis::PairState::pending
                          ? /*% "Waiting for current samples" */ qtTrId(
                                "analyzer.swatch.pair_waiting")
                      : evaluation.state == analysis::PairState::unavailable
                          ? /*% "No valid paired samples" */ qtTrId(
                                "analyzer.swatch.pair_invalid")
                          : metric->text());
    components->bind(evaluation);
    setAccessibleDescription(metric->text() + " " + value->text() + "  " +
                             components->accessibleName());
  }

  analysis::SwatchPair link;
  QToolButton *unlink;

private:
  QLabel *color_a, *color_b, *value, *metric;
  PairComponents *components;
};
} // namespace

struct AnalyzerSwatchPanel::Card final : public QFrame {
  using QFrame::QFrame;
  SwatchHeader *header;
  AnalyzerReadingGrid *rest;
  std::vector<PairRow *> rows;
  QString copy_text;
};

AnalyzerSwatchPanel::AnalyzerSwatchPanel(QWidget *parent) : QWidget(parent) {
  pair_success_clock_.start();
  pair_success_timer_ = new QTimer(this);
  pair_success_timer_->setInterval(16);
  connect(pair_success_timer_, &QTimer::timeout, this,
          [this] { update_pair_success(); });
  setObjectName("analyzerSwatchPanel");
  setAttribute(Qt::WA_OpaquePaintEvent, false);
  auto *root = new QVBoxLayout(this);
  root->setContentsMargins(0, 0, 0, 0);
  scroll_ = new QScrollArea(this);
  scroll_->setObjectName("analyzerSwatchScroll");
  scroll_->setWidgetResizable(true);
  scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  content_ = new QWidget;
  content_->setObjectName("analyzerSwatchContent");
  content_->setStyleSheet("QWidget#analyzerSwatchContent{background:#2b2b2b;}");
  layout_ = new QVBoxLayout(content_);
  layout_->setContentsMargins(7, 7, 7, 7);
  layout_->setSpacing(6);
  layout_->addStretch();
  scroll_->setWidget(content_);
  auto *viewport = scroll_->viewport();
  viewport->installEventFilter(this);
  scroll_->verticalScrollBar()->installEventFilter(this);
  transient_overlay_ = new TransientOverlay(
      viewport, [this](QPainter &painter) { draw_transient(painter); });
  transient_overlay_->setGeometry(viewport->rect());
  transient_overlay_->raise();
  connect(scroll_->verticalScrollBar(), &QScrollBar::valueChanged,
          transient_overlay_, qOverload<>(&QWidget::update));
  root->addWidget(scroll_, 1);
}

QString AnalyzerSwatchPanel::pair_key(const analysis::SwatchPair &pair) {
  return QString::number(std::min(pair.source_id, pair.target_id)) + "_" +
         QString::number(std::max(pair.source_id, pair.target_id));
}

void AnalyzerSwatchPanel::set_samples_and_result(const analysis::Request &request,
                                                 analysis::ResultRef result,
                                                 AnalyzerReadings fields) {
  fields_ = fields;
  request_ = request;
  result_ = std::move(result);
  // Deleting a swatch invalidates all incident pairs. The model does not own
  // requests, so prune here before local rendering.
  std::vector<std::uint64_t> ids;
  for (const auto &sample : request_.samples)
    if (sample.id)
      ids.push_back(sample.id);
  std::vector<std::uint64_t> remove_ids;
  for (const auto &pair : pairs_.pairs())
    if (std::find(ids.begin(), ids.end(), pair.source_id) == ids.end() ||
        std::find(ids.begin(), ids.end(), pair.target_id) == ids.end())
      remove_ids.push_back(std::find(ids.begin(), ids.end(), pair.source_id) == ids.end()
                               ? pair.source_id : pair.target_id);
  for (const auto id : remove_ids)
    pairs_.remove_swatch(id);
  prune_pair_success();
  if (pending_source_ &&
      std::find(ids.begin(), ids.end(), *pending_source_) == ids.end())
    cancel_pair_gesture();
  std::vector<analysis::SampleRequest> fixed;
  for (const auto &sample : request_.samples)
    if (sample.id)
      fixed.push_back(sample);
  // Position, side and mask affect the binding, never the card identity.
  const bool same_shape = pairs_.pairs() == rendered_pairs_ &&
      std::equal(fixed.begin(), fixed.end(), rendered_fixed_.begin(), rendered_fixed_.end(),
                 [](const auto &a, const auto &b) { return a.id == b.id; });
  rendered_fixed_ = std::move(fixed);
  if (!same_shape)
    rebuild();
  else if (update_existing())
    sync_content_size();
  update();
}

// Pair gestures defer structural changes until the originating button has
// returned. An immediate report must see the same links as the model.
void AnalyzerSwatchPanel::sync_pair_rows() {
  if (rendered_pairs_ != pairs_.pairs())
    rebuild();
}

void AnalyzerSwatchPanel::remove_swatch(std::uint64_t id) {
  pairs_.remove_swatch(id);
  prune_pair_success();
  if (pending_source_ && *pending_source_ == id)
    cancel_pair_gesture();
  if (removeSwatch)
    removeSwatch(id);
}

void AnalyzerSwatchPanel::set_transient_hidden(bool hidden) {
  transient_hidden_ = hidden;
  apply_pair_success_opacity();
  if (hidden && transient_target_) {
    transient_target_->setProperty("swatchPairTarget", false);
    transient_target_->style()->unpolish(transient_target_);
    transient_target_->style()->polish(transient_target_);
    transient_target_ = nullptr;
  }
  update_transient_overlay();
  update();
}

bool AnalyzerSwatchPanel::cancel_pair_gesture() {
  if (!pending_source_ && !drag_handle_)
    return false;
  if (auto *handle = dynamic_cast<PairHandle *>(drag_handle_.data()))
    handle->cancel_drag();
  drag_handle_ = nullptr;
  pending_source_.reset();
  transient_cursor_ = {};
  transient_cursor_valid_ = false;
  transient_pair_.reset();
  if (transient_target_) {
    transient_target_->setProperty("swatchPairTarget", false);
    transient_target_->style()->unpolish(transient_target_);
    transient_target_->style()->polish(transient_target_);
    transient_target_ = nullptr;
  }
  update_transient_overlay();
  update();
  return true;
}

QWidget *AnalyzerSwatchPanel::card_at(const QPoint &global) const {
  if (!scroll_ ||
      !scroll_->viewport()->rect().contains(scroll_->viewport()->mapFromGlobal(global)))
    return nullptr;
  // Do not reinterpret another top-level analyzer window's card coordinates
  // in this panel's local geometry when a drag crosses between windows.
  QWidget *under_pointer = QApplication::widgetAt(global);
  if (!under_pointer)
    return nullptr;
  QWidget *ancestor = under_pointer;
  while (ancestor && ancestor != this)
    ancestor = ancestor->parentWidget();
  if (!ancestor)
    return nullptr;
  const QPoint content_point = content_->mapFromGlobal(global);
  for (auto *card : content_->findChildren<QFrame *>())
    if (card->property("swatchId").isValid() && card->geometry().contains(content_point))
      return card;
  return nullptr;
}

QWidget *AnalyzerSwatchPanel::handle_for(std::uint64_t id) const {
  return findChild<QWidget *>("analyzerSwatchPairHandle" + QString::number(id));
}

void AnalyzerSwatchPanel::try_pair(std::uint64_t source, std::uint64_t target) {
  if (!source || !target)
    return;
  if (source == target) {
    cancel_pair_gesture();
    return;
  }
  const auto outcome = pairs_.add_pair(source, target, request_.samples);
  drag_handle_ = nullptr;
  pending_source_.reset();
  transient_cursor_ = {};
  transient_cursor_valid_ = false;
  transient_pair_.reset();
  if (transient_target_) {
    transient_target_->setProperty("swatchPairTarget", false);
    transient_target_->style()->unpolish(transient_target_);
    transient_target_->style()->polish(transient_target_);
    transient_target_ = nullptr;
  }
  if (outcome == analysis::PairAddResult::added)
    pair_successes_.push_back({{source, target}, pair_success_clock_.elapsed()});
  if (outcome == analysis::PairAddResult::added) {
    pair_success_timer_->start();
    QTimer::singleShot(0, this, [this] { sync_pair_rows(); });
  }
  update_transient_overlay();
  update();
}

void AnalyzerSwatchPanel::set_transient_target(QWidget *target) {
  if (transient_target_ == target)
    return;
  if (transient_target_) {
    transient_target_->setProperty("swatchPairTarget", false);
    transient_target_->style()->unpolish(transient_target_);
    transient_target_->style()->polish(transient_target_);
  }
  transient_target_ = target;
  if (transient_target_) {
    transient_target_->setProperty("swatchPairTarget", true);
    transient_target_->style()->unpolish(transient_target_);
    transient_target_->style()->polish(transient_target_);
  }
  update_transient_overlay();
}

void AnalyzerSwatchPanel::update_transient_overlay() {
  if (transient_overlay_)
    transient_overlay_->update();
}

void AnalyzerSwatchPanel::prune_pair_success() {
  const auto &pairs = pairs_.pairs();
  std::erase_if(pair_successes_, [&](const PairSuccess &success) {
    return std::find(pairs.begin(), pairs.end(), success.pair) == pairs.end();
  });
  if (pair_successes_.empty())
    pair_success_timer_->stop();
  apply_pair_success_opacity();
  update_transient_overlay();
}

void AnalyzerSwatchPanel::apply_pair_success_opacity() {
  if (!content_)
    return;
  const auto now = pair_success_clock_.elapsed();
  for (auto *row : content_->findChildren<QFrame *>()) {
    if (!row->property("pairSource").isValid())
      continue;
    const auto source = row->property("pairSource").toULongLong();
    const auto target = row->property("pairTarget").toULongLong();
    const auto it = std::find_if(pair_successes_.begin(), pair_successes_.end(),
                                 [&](const PairSuccess &success) {
                                   return success.pair.source_id == source &&
                                          success.pair.target_id == target;
                                 });
    const qreal progress = it == pair_successes_.end() || transient_hidden_
                               ? 1.0
                               : std::clamp(qreal(now - it->started_ms - pair_success_hold_ms) /
                                                qreal(pair_success_fade_ms),
                                            0.0, 1.0);
    if (progress >= 1.0) {
      if (row->graphicsEffect())
        row->setGraphicsEffect(nullptr);
    } else {
      auto *effect = qobject_cast<QGraphicsOpacityEffect *>(row->graphicsEffect());
      if (!effect) {
        effect = new QGraphicsOpacityEffect(row);
        row->setGraphicsEffect(effect);
      }
      effect->setOpacity(progress);
    }
  }
}

void AnalyzerSwatchPanel::update_pair_success() {
  const auto now = pair_success_clock_.elapsed();
  std::erase_if(pair_successes_, [&](const PairSuccess &success) {
    return now - success.started_ms >= pair_success_total_ms;
  });
  if (pair_successes_.empty())
    pair_success_timer_->stop();
  apply_pair_success_opacity();
  update_transient_overlay();
}

void AnalyzerSwatchPanel::rebuild() {
  if (!layout_)
    return;
  prune_pair_success();
  const int scroll = scroll_restore_pending_ ? scroll_restore_target_
                                             : scroll_->verticalScrollBar()->value();
  scroll_restore_pending_ = true;
  const auto restore_generation = ++scroll_restore_generation_;
  set_transient_target(nullptr);
  transient_pair_.reset();
  cards_.clear();
  while (layout_->count() > 1) {
    auto *item = layout_->takeAt(0);
    delete item->widget();
    delete item;
  }
  rendered_pairs_ = pairs_.pairs();
  for (const auto &sample : rendered_fixed_) {
    auto *card = new Card(content_);
    card->setProperty("swatchId", QVariant::fromValue<qulonglong>(sample.id));
    card->setObjectName("analyzerSwatch" + QString::number(sample.id));
    card->setProperty("swatchCard", true);
    card->setStyleSheet("QFrame[swatchCard=\"true\"]{border:1px solid #474747;"
                        "border-radius:5px;background:#2b2b2b;}"
                        "QFrame[swatchCard=\"true\"][swatchPairTarget=\"true\"]"
                        "{border-color:#bfbfbf;}");
    auto *body = new QVBoxLayout(card);
    body->setContentsMargins(7, 6, 7, 6);
    body->setSpacing(5);
    auto *header = new SwatchHeader(card);
    card->header = header;
    header->title->setObjectName("analyzerSwatchLabel" + QString::number(sample.id));
    header->primary->setObjectName("analyzerSwatchPrimary" + QString::number(sample.id));
    auto *copy = new analyzer_control_style::PressToolButton(header->actions);
    copy->setObjectName("analyzerCopySwatch" + QString::number(sample.id));
    copy->setIcon(copy_icon_);
    copy->setToolTip(/*% "Copy readings for swatch #%1" */ qtTrId(
                         "analyzer.swatch.copy_readings")
                         .arg(sample.id));
    copy->setAccessibleName(copy->toolTip());
    analyzer_control_style::set_icon_button(copy);
    header->buttons->addWidget(copy);
    auto *handle = new PairHandle(sample.id, header->actions);
    handle->pressStarted = [this](QWidget *source) { drag_handle_ = source; };
    handle->clickedPair = [this](std::uint64_t id) {
      drag_handle_ = nullptr;
      if (pending_source_) {
        try_pair(*pending_source_, id);
        return;
      }
      pending_source_ = id;
      transient_cursor_valid_ = false;
      transient_pair_.reset();
      update_transient_overlay();
      update();
    };
    handle->dropped = [this](std::uint64_t id, QPoint global) {
      if (auto *target = card_at(global))
        try_pair(id, target->property("swatchId").toULongLong());
      else {
        cancel_pair_gesture();
      }
    };
    handle->dragStarted = [this](std::uint64_t id, QPoint global) {
      pending_source_ = id;
      transient_cursor_ = mapFromGlobal(global);
      transient_cursor_valid_ = true;
      transient_pair_.reset();
      update_transient_overlay();
      update();
    };
    handle->dragMoved = [this](std::uint64_t, QPoint global) {
      transient_cursor_ = mapFromGlobal(global);
      transient_cursor_valid_ = true;
      set_transient_target(card_at(global));
      update_transient_overlay();
      update();
    };
    header->buttons->addWidget(handle);
    auto *remove = new analyzer_control_style::PressToolButton(header->actions);
    remove->setObjectName("analyzerRemoveSwatch" + QString::number(sample.id));
    remove->setIcon(analyzer_control_style::danger_glyph(false));
    remove->setToolTip(
        /*% "Delete swatch #%1" */ qtTrId("analyzer.swatch.delete_tooltip")
            .arg(sample.id));
    remove->setAccessibleName(
        /*% "Delete swatch %1" */ qtTrId("analyzer.swatch.delete_accessibility")
            .arg(sample.id));
    analyzer_control_style::set_icon_button(remove, true);
    header->buttons->addWidget(remove);
    const auto id = sample.id;
    connect(remove, &QToolButton::clicked, this, [this, id] { remove_swatch(id); });
    card->installEventFilter(this);
    body->addWidget(header);
    card->rest = new AnalyzerReadingGrid(AnalyzerReadingGrid::Layout::fixed, card);
    card->rest->setObjectName("analyzerSwatchReadout" + QString::number(id));
    connect(copy, &QToolButton::clicked, card, [card] {
      if (auto *clipboard = QGuiApplication::clipboard())
        clipboard->setText(card->copy_text);
    });
    body->addWidget(card->rest);
    for (const auto &pair : rendered_pairs_) {
      if (pair.target_id != id)
        continue;
      auto *pair_row = new PairRow(pair, pair_key(pair), card);
      connect(pair_row->unlink, &QToolButton::clicked, this, [this, pair] {
        if (pairs_.remove_pair(pair.source_id, pair.target_id))
          QTimer::singleShot(0, this, [this] { sync_pair_rows(); });
      });
      card->rows.push_back(pair_row);
      body->addWidget(pair_row);
    }
    cards_.push_back(card);
    layout_->insertWidget(layout_->count() - 1, card);
    for (auto *child : card->findChildren<QWidget *>())
      child->installEventFilter(this);
  }
  update_existing();
  update_headers();
  for (auto *card : cards_)
    card->show();
  sync_content_size();
  // Showing the cards can synchronously fire rangeChanged. A user scroll
  // (including a nonzero value set by a range listener) wins immediately.
  auto *current_bar = scroll_->verticalScrollBar();
  if (!scroll_restore_pending_ ||
      (current_bar->value() > 0 && current_bar->value() != scroll)) {
    scroll_restore_pending_ = false;
    apply_pair_success_opacity();
    return;
  }
  current_bar->setValue(scroll);
  scroll_restore_target_ = scroll;
  const int value_after_rebuild = current_bar->value();
  QTimer::singleShot(0, this, [this, restore_generation, value_after_rebuild] {
    if (!scroll_restore_pending_ || restore_generation != scroll_restore_generation_)
      return;
    auto *bar = scroll_->verticalScrollBar();
    if (bar->value() != value_after_rebuild) {
      scroll_restore_pending_ = false;
      return;
    }
    sync_content_size();
    if (!scroll_restore_pending_ || restore_generation != scroll_restore_generation_)
      return;
    scroll_restore_pending_ = false;
    if (bar->value() == value_after_rebuild)
      bar->setValue(std::min(scroll_restore_target_, bar->maximum()));
  });
  apply_pair_success_opacity();
}

void AnalyzerSwatchPanel::update_headers() {
  const int width = scroll_->viewport()->width();
  for (auto *card : cards_)
    card->header->fit_width(width);
}

bool AnalyzerSwatchPanel::update_existing() {
  const bool compatible = result_ && result_->settings == request_.settings;
  std::array<int, 4> primary_digits{}, four_digits{};
  bool rows_changed = false;
  const auto measure = [](const auto &channels, auto &digits) {
    for (std::size_t c = 0; c < channels.size(); ++c)
      digits[c] = std::max(digits[c], int(channels[c].value.indexOf('.')));
  };
  for (std::size_t i = 0; i < cards_.size(); ++i) {
    auto *card = cards_[i];
    const auto &sample = rendered_fixed_[i];
    auto *header = card->header;
    header->title->bind(sample);
    const auto *data = compatible ? sample_for(result_, sample) : nullptr;
    const bool ready = data && data->mean.valid_count;
    set_chip(header->color, ready ? std::optional(data->mean.display_rgb) : std::nullopt, 4);
    // Keep the selected groups and height during a drag or workspace change,
    // but never copy a previous sample or placeholder channels as real data.
    auto groups = analyzer_reading_groups(
        ready ? data->mean : analysis::Readout{}, fields_,
        request_.settings.working_space, AnalyzerReadingMode::fixed);
    if (!ready)
      for (auto &group : groups)
        for (auto &channel : group.channels)
          channel.value = "—";
    const auto rows = ready ? analyzer_reading_rows(groups).join('\n') : QString("—");
    card->copy_text = header->title->accessibleName() + "\n" + rows;
    measure(groups.front().channels, primary_digits);
    header->primary->set_groups({groups.front()});
    groups.erase(groups.begin());
    for (const auto &group : groups)
      if (group.channels.size() == 4)
        measure(group.channels, four_digits);
    rows_changed = rows_changed || card->rest->groups().size() != groups.size();
    card->rest->set_groups(std::move(groups));
    header->primary->setToolTip(rows);
    card->rest->setToolTip(rows);
    card->rest->setVisible(!card->rest->groups().empty());
    for (auto *row : card->rows)
      row->bind(pairs_.evaluate_pair(row->link, request_, result_));
  }
  for (auto *card : cards_) {
    card->header->primary->set_integral_digits(primary_digits);
    card->rest->set_integral_digits(four_digits);
  }
  return rows_changed;
}

void AnalyzerSwatchPanel::sync_content_size() {
  // A menu change or unlink can shorten the list while scrolled to the
  // bottom. Clamp it before a same-turn report uses the visible fragment.
  // The vertical scrollbar can switch all headers between one and two
  // lines. In that case only, propagate their new height one more time.
  for (int pass = 0; pass < 2; ++pass) {
    const int header_height = cards_.empty() ? 0 : cards_.front()->header->height();
    for (auto *card : cards_)
      card->layout()->activate();
    layout_->invalidate();
    layout_->activate();
    const auto viewport = scroll_->viewport()->size();
    content_->resize(viewport.width(),
                     std::max(viewport.height(), layout_->minimumSize().height()));
    // Only dispatch to this scroll area. Draining the global event queue
    // could deliver a different sample revision.
    QEvent relayout(QEvent::LayoutRequest);
    QApplication::sendEvent(scroll_, &relayout);
    if (cards_.empty() || cards_.front()->header->height() == header_height)
      break;
  }
}

void AnalyzerSwatchPanel::paintEvent(QPaintEvent *) {
  QPainter painter(this);
  painter.fillRect(rect(), QColor("#2b2b2b"));
}

void AnalyzerSwatchPanel::draw_transient(QPainter &painter) const {
  if (transient_hidden_ || !transient_overlay_)
    return;
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setClipRect(transient_overlay_->rect());
  const auto port = [&](QWidget *handle) {
    return QPointF(transient_overlay_->mapFromGlobal(handle->mapToGlobal(
        QPoint(handle->rect().right(), handle->rect().center().y()))));
  };
  const auto curve = [&](QPointF start, QPointF end, std::uint64_t source_id,
                         std::uint64_t target_id) {
    const std::uint64_t low = std::min(source_id, target_id);
    const std::uint64_t high = std::max(source_id, target_id);
    const int lane = target_id ? int((low * 7 + high * 11) % 3) : 0;
    const qreal edge = std::min(qreal(transient_overlay_->width() - 4),
                                std::max(start.x(), end.x()) + 12 + lane * 5);
    QPainterPath path(start);
    path.cubicTo(QPointF(edge, start.y()), QPointF(edge, end.y()), end);
    painter.drawPath(path);
    painter.setBrush(QColor("#bfbfbf"));
    painter.drawEllipse(start, 2.5, 2.5);
    painter.drawEllipse(end, 2.5, 2.5);
  };
  const auto now = pair_success_clock_.elapsed();
  for (const auto &success : pair_successes_) {
    auto *source = handle_for(success.pair.source_id);
    auto *target = handle_for(success.pair.target_id);
    if (!source || !target)
      continue;
    const qreal remaining = std::clamp(
        1.0 - qreal(now - success.started_ms - pair_success_hold_ms) /
                  qreal(pair_success_fade_ms), 0.0, 1.0);
    if (remaining <= 0)
      continue;
    painter.save();
    painter.setOpacity(remaining);
    painter.setPen(QPen(QColor("#bfbfbf"), 2.3, Qt::SolidLine,
                        Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);
    for (auto *handle : {source, target}) {
      const QPoint top_left = transient_overlay_->mapFromGlobal(handle->mapToGlobal(QPoint(0, 0)));
      painter.drawRoundedRect(QRectF(top_left, handle->size()).adjusted(.8, .8, -.8, -.8),
                              5, 5);
    }
    curve(port(source), port(target), success.pair.source_id, success.pair.target_id);
    painter.restore();
  }
  painter.setPen(QPen(QColor("#bfbfbf"), 1.5, Qt::SolidLine,
                      Qt::RoundCap, Qt::RoundJoin));
  QPointF start;
  QPointF end;
  std::uint64_t source_id = 0;
  std::uint64_t target_id = 0;
  if (pending_source_) {
    source_id = *pending_source_;
    QWidget *source = handle_for(*pending_source_);
    if (!source)
      return;
    start = port(source);
    if (!transient_cursor_valid_) {
      painter.setBrush(QColor("#bfbfbf"));
      painter.drawEllipse(start, 3, 3);
      return;
    }
    end = transient_cursor_valid_
              ? transient_overlay_->mapFromGlobal(mapToGlobal(transient_cursor_))
              : start;
  } else if (transient_pair_) {
    source_id = transient_pair_->source_id;
    target_id = transient_pair_->target_id;
    QWidget *source = handle_for(transient_pair_->source_id);
    QWidget *target = handle_for(transient_pair_->target_id);
    if (!source || !target)
      return;
    start = port(source);
    end = port(target);
  } else
    return;
  // The same lane calculation serves live gestures, row hover and success.
  curve(start, end, source_id, target_id);
}

bool AnalyzerSwatchPanel::eventFilter(QObject *object, QEvent *event) {
  if (scroll_restore_pending_ &&
      (object == scroll_->viewport() || object == scroll_->verticalScrollBar()) &&
      (event->type() == QEvent::Wheel || event->type() == QEvent::MouseButtonPress ||
       event->type() == QEvent::KeyPress || event->type() == QEvent::TouchBegin ||
       event->type() == QEvent::NativeGesture))
    scroll_restore_pending_ = false;
  if (object == scroll_->viewport() && event->type() == QEvent::Resize) {
    update_headers();
    transient_overlay_->setGeometry(scroll_->viewport()->rect());
    transient_overlay_->raise();
  }
  auto *widget = qobject_cast<QWidget *>(object);
  if (!widget)
    return QWidget::eventFilter(object, event);
  if (event->type() == QEvent::MouseMove && pending_source_) {
    transient_cursor_ = widget->mapTo(this, static_cast<QMouseEvent *>(event)->position().toPoint());
    transient_cursor_valid_ = true;
    set_transient_target(card_at(static_cast<QMouseEvent *>(event)->globalPosition().toPoint()));
    update_transient_overlay();
    update();
  }
  QWidget *pair_row = widget;
  while (pair_row && pair_row != content_ &&
         !pair_row->property("pairSource").isValid())
    pair_row = pair_row->parentWidget();
  if ((event->type() == QEvent::Enter || event->type() == QEvent::FocusIn) &&
      !transient_hidden_) {
    if (pair_row && pair_row->property("pairSource").isValid()) {
      const auto source = pair_row->property("pairSource").toULongLong();
      const auto target = pair_row->property("pairTarget").toULongLong();
      if (source && target)
        transient_pair_ = analysis::SwatchPair{source, target};
    }
    update_transient_overlay();
    update();
  }
  if (event->type() == QEvent::Leave && widget == pair_row &&
      !transient_hidden_) {
    if (pair_row && pair_row->property("pairSource").isValid()) {
      transient_pair_.reset();
      update_transient_overlay();
      update();
    }
  }
  if (event->type() == QEvent::FocusOut && widget == pair_row &&
      pair_row->property("pairSource").isValid() && !transient_hidden_) {
    QPointer<QWidget> guarded_row(pair_row);
    QTimer::singleShot(0, this, [this, guarded_row] {
      QWidget *focus = QApplication::focusWidget();
      while (focus && focus != guarded_row)
        focus = focus->parentWidget();
      if (!focus && guarded_row && transient_pair_ &&
          transient_pair_->source_id ==
              guarded_row->property("pairSource").toULongLong() &&
          transient_pair_->target_id ==
              guarded_row->property("pairTarget").toULongLong()) {
        transient_pair_.reset();
        update_transient_overlay();
        update();
      }
    });
  }
  if (event->type() == QEvent::MouseButtonPress && pending_source_ &&
      static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton) {
    if (widget->objectName().startsWith("analyzerSwatchPairHandle") ||
        widget->objectName().startsWith("analyzerCopySwatch") ||
        widget->objectName().startsWith("analyzerUnlinkSwatchPair") ||
        widget->objectName().startsWith("analyzerRemoveSwatch"))
      return QWidget::eventFilter(object, event);
    QWidget *target = widget;
    while (target && target != content_ && !target->property("swatchId").isValid())
      target = target->parentWidget();
    if (target && target->property("swatchId").isValid()) {
      try_pair(*pending_source_, target->property("swatchId").toULongLong());
      return true;
    }
  }
  if (event->type() == QEvent::KeyPress &&
      static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape && pending_source_) {
    cancel_pair_gesture();
    return true;
  }
  return QWidget::eventFilter(object, event);
}

void AnalyzerSwatchPanel::resizeEvent(QResizeEvent *event) {
  QWidget::resizeEvent(event);
  update_transient_overlay();
  update();
}

void AnalyzerSwatchPanel::hideEvent(QHideEvent *event) {
  cancel_pair_gesture();
  transient_pair_.reset();
  set_transient_target(nullptr);
  QWidget::hideEvent(event);
}

} // namespace hdrshot

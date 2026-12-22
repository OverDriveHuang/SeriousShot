#include "ui/qt/analyzer_reading_grid.hpp"

#include <QClipboard>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>

#include <algorithm>

namespace hdrshot {
namespace analyzer_grid_style {
QFont number_font(QFont font, int pixels) {
  font.setPixelSize(pixels);
  font.setKerning(false);
  font.setFeature(QFont::Tag("tnum"), 1);
  return font;
}

void draw_text(QPainter &p, QRectF area, Qt::Alignment alignment,
               const QString &text) {
  if (area.isEmpty() || text.isEmpty())
    return;
  const QFontMetricsF metrics(p.font());
  const auto advance = metrics.horizontalAdvance(text);
  const auto flags = alignment | Qt::AlignVCenter | Qt::TextSingleLine;
  if (advance <= area.width()) {
    p.drawText(area, int(flags), text);
    return;
  }
  // Very wide values and translated headings keep every digit/sign. Only
  // compact the run that would overflow; never move its neighbour or rule.
  p.save();
  p.translate(area.topLeft());
  p.scale(area.width() / advance, 1.);
  p.drawText(QRectF(0, 0, advance, area.height()), int(flags), text);
  p.restore();
}
} // namespace analyzer_grid_style

namespace {
constexpr int columns = 5; // title + at most four channels
QFont grid_font(QFont font, int pixels, QFont::Weight weight = QFont::Normal) {
  font.setPixelSize(pixels);
  font.setWeight(weight);
  return font;
}
} // namespace

AnalyzerReadingGrid::AnalyzerReadingGrid(Layout layout, QWidget *parent)
    : QWidget(parent), layout_(layout) {
  setSizePolicy(QSizePolicy::Ignored, layout == Layout::comparison
                                         ? QSizePolicy::Preferred
                                         : QSizePolicy::Fixed);
  if (layout == Layout::comparison) {
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::IBeamCursor);
  }
}

void AnalyzerReadingGrid::set_groups(Groups groups) {
  const int rows = int(groups.size());
  const auto text = analyzer_reading_rows(groups).join('\n');
  bind(std::move(groups), rows, text);
}
void AnalyzerReadingGrid::set_integral_digits(std::array<int, 4> digits) {
  if (layout_ != Layout::comparison && digits != integral_digits_) {
    integral_digits_ = digits;
    update();
  }
}

void AnalyzerReadingGrid::set_status(int rows, const QString &message) {
  bind({}, rows, rows > 0 ? message : QString());
}
void AnalyzerReadingGrid::bind(Groups groups, int rows, const QString &text) {
  // A lone Y′ copy line omits the working transfer. Equal clipboard text
  // alone therefore does not imply equal visible headings.
  const bool changed = text_ != text || rows_ != rows ||
      !std::equal(groups_.begin(), groups_.end(), groups.begin(), groups.end(),
                  [](const auto &a, const auto &b) {
                    return a.kind == b.kind && a.title == b.title && a.unit == b.unit;
                  });
  rows_ = rows;
  const int preferred = sizeHint().height();
  if (maximumHeight() != preferred) {
    if (layout_ == Layout::comparison) {
      // On a short screen the layout can reclaim only the vertical padding
      // needed for the canvas; neither labels nor values wrap.
      setMinimumHeight(rows * QFontMetrics(grid_font(font(), 12)).height());
      setMaximumHeight(preferred);
    } else {
      setFixedHeight(preferred);
    }
    updateGeometry();
  }
  if (!changed)
    return;
  groups_ = std::move(groups);
  text_ = text;
  anchor_ = cursor_ = -1;
  setAccessibleName(text_);
  setToolTip(text_);
  update();
}

QSize AnalyzerReadingGrid::sizeHint() const {
  if (!rows_)
    return {0, 0};
  const int line = QFontMetrics(grid_font(font(), 12)).height();
  if (layout_ == Layout::primary)
    return {0, rows_ * std::max(36, 2 * line + 4)};
  if (layout_ == Layout::fixed)
    return {0, rows_ * std::max(24, line + 4)};
  return {0, rows_ * std::max(rows_ == 1 ? 32 : 22, line + 4) + 4};
}

int AnalyzerReadingGrid::row_height() const {
  if (!rows_)
    return 0;
  const int padding = layout_ == Layout::comparison ? 4 : 0;
  return std::max(1, std::min(height(), maximumHeight() - padding) / rows_);
}

QFont AnalyzerReadingGrid::value_font() const {
  const bool primary = layout_ == Layout::primary;
  auto f = font();
  f.setWeight(primary ? QFont::Medium : QFont::Normal);
  const bool four = primary && !groups_.empty() && groups_.front().channels.size() == 4;
  const int pixels = primary ? (four ? (width() < 235 ? 11 : 12) : 13)
                             : (width() < 420 ? 11 : 12);
  return analyzer_grid_style::number_font(f, pixels);
}

AnalyzerReadingGrid::Cell AnalyzerReadingGrid::cell_geometry(int row, int column) const {
  const auto &group = groups_.at(std::size_t(row));
  const bool primary = layout_ == Layout::primary;
  const bool compare = layout_ == Layout::comparison;
  const int count = int(group.channels.size());
  // Only the comparison grids share Y/R/G/B boundaries across 3- and
  // 4-channel signals. A fixed card always subdivides by actual channel count.
  const bool rgb_only = compare && count == 3 &&
      (group.kind == AnalyzerReadingKind::source_linear ||
       group.kind == AnalyzerReadingKind::working_rgb);
  const bool narrow = width() < 420;
  const int title_width = primary ? (group.kind == AnalyzerReadingKind::linear_nits ? 40 : 58)
                          : compare ? (narrow ? 61 : 101)
                                    : (narrow ? 66 : 101);
  const int key = std::min(width() / 4, title_width);
  const auto boundary = [&](int i) {
    return key + (width() - key) * (i + int(rgb_only)) / (count + int(rgb_only));
  };
  const int left = column ? boundary(column - 1) : 0;
  const int right = boundary(column);
  const int h = row_height();
  Cell c;
  c.bounds = QRect(left, (height() - rows_ * h) / 2 + row * h, right - left, h);
  const int pad = narrow ? 2 : std::clamp((width() - 400) / 12, 3, 10);
  c.label = QRectF(c.bounds).adjusted(2, 0, -2, 0);
  if (primary) {
    if (column || !group.unit.isEmpty()) {
      c.label.setHeight(h / 2.);
      c.number = c.label.translated(0, h / 2.);
    }
  } else if (column) {
    const auto &channel = group.channels.at(std::size_t(column - 1));
    const QFontMetricsF fm(grid_font(font(), narrow ? 11 : 12));
    c.label = QRectF(c.bounds).adjusted(1 + pad, 0, -pad, 0);
    c.number = c.label;
    c.label.setWidth(std::min(c.label.width() * .45, fm.horizontalAdvance(channel.name)));
    c.number.setLeft(c.label.right() + (narrow ? 1 : 2));
  }
  if (column) {
    const QFontMetricsF digits(value_font());
    const bool two_places = primary && (group.kind == AnalyzerReadingKind::linear_nits ||
                                        group.kind == AnalyzerReadingKind::lab);
    const bool angle = primary && group.kind == AnalyzerReadingKind::hue_chroma && column == 1;
    // All same-width cells share an anchor, including two-place linear
    // readings and the four-place encoded counterparts in a fixed table.
    const bool four_fixed = layout_ == Layout::fixed && count == 4;
    qreal fraction = std::min(
        digits.horizontalAdvance(angle ? ".0°" : two_places ? ".00" : ".0000"),
        c.bounds.width() * (two_places ? .35 : four_fixed ? .42 : .52));
    const int places = std::max(1, integral_digits_[std::size_t(column - 1)]);
    if (four_fixed && places >= 4) {
      // Share the compact budget proportionally with long nit integers.
      // The common label allowance keeps every row on the same decimal.
      const qreal usable = std::max(1, c.bounds.width() - 2 * pad - 10);
      const qreal suffix = digits.horizontalAdvance(".0000");
      fraction = std::min(fraction, usable * suffix /
                          (digits.horizontalAdvance('0') * places + suffix));
    }
    c.decimal_x = c.number.right() - fraction;
    if (primary) {
      // Center the longest run in this channel across the entire panel.
      // Digits share a decimal anchor without changing any cell boundaries.
      const qreal centered = c.number.center().x() +
          (digits.horizontalAdvance('0') * places - fraction) * .5;
      c.decimal_x = std::min(centered, c.decimal_x);
    }
  }
  return c;
}

void AnalyzerReadingGrid::paintEvent(QPaintEvent *) {
  using namespace analyzer_grid_style;
  QPainter p(this);
  if (groups_.empty()) {
    p.setPen(heading);
    draw_text(p, rect().adjusted(9, 0, -9, 0), Qt::AlignLeft, text_);
    return;
  }
  const bool primary = layout_ == Layout::primary;
  const bool reporting = window()->property("analyzerReportRender").toBool();
  const int size = width() < 420 ? 11 : 12;
  const auto digits = value_font();
  const auto name_font = grid_font(font(), size);
  const auto title_font = grid_font(font(), size, QFont::Medium);
  // Match the rounded grid origin at fractional scales. Only the primary
  // channel cells stack two fonts. Their top and bottom ink edges differ
  // by half the cap-height difference, shared between the two margins.
  qreal snap = 0, label_adjustment = 0;
  if (primary) {
    const auto transform = p.deviceTransform();
    if (transform.m22() > 0)
      snap = (qRound(transform.dy()) - transform.dy()) / transform.m22();
    label_adjustment = (QFontMetricsF(title_font, this).capHeight() -
                        QFontMetricsF(digits, this).capHeight()) / 4;
  }
  for (int row = 0; row < int(groups_.size()); ++row) {
    const auto &group = groups_[std::size_t(row)];
    for (int col = 0; col <= int(group.channels.size()); ++col) {
      auto c = cell_geometry(row, col);
      if (primary && col) {
        c.label.translate(0, snap + label_adjustment);
        c.number.translate(0, snap);
      }
      const int index = row * columns + col;
      if (!primary)
        p.fillRect(c.bounds, row % 2 ? alternate : base);
      if (!reporting && index >= std::min(anchor_, cursor_) &&
          index <= std::max(anchor_, cursor_))
        p.fillRect(c.bounds, QColor("#6b6b6b"));
      if (col || primary)
        p.fillRect(c.bounds.x(), c.bounds.y(), 1, c.bounds.height(), rule);
      if (!col) {
        p.setFont(title_font);
        p.setPen(heading);
        auto title = primary ? group.title : group.heading();
        if (!primary && (group.kind == AnalyzerReadingKind::working_rgb ||
                         group.kind == AnalyzerReadingKind::luma) &&
            QFontMetricsF(title_font).horizontalAdvance(title) > c.label.width()) {
          title = group.title + " " + group.unit;
          if (layout_ == Layout::comparison &&
              QFontMetricsF(title_font).horizontalAdvance(title) > c.label.width())
            title = group.unit;
        }
        draw_text(p, c.label, Qt::AlignHCenter, title);
        if (primary) {
          p.setFont(name_font);
          p.setPen(label);
          draw_text(p, c.number, Qt::AlignHCenter, group.unit);
        }
        continue;
      }
      const auto &channel = group.channels[std::size_t(col - 1)];
      p.setFont(primary ? title_font : name_font);
      p.setPen(primary ? heading : label);
      draw_text(p, c.label, primary ? Qt::AlignHCenter : Qt::AlignLeft, channel.name);
      p.setFont(digits);
      p.setPen(number);
      const auto &value = channel.value;
      const auto dot = value.indexOf('.');
      if (dot <= 0 || (!primary && group.kind == AnalyzerReadingKind::hue_chroma) ||
          value.contains('e')) {
        draw_text(p, c.number, primary ? Qt::AlignHCenter : Qt::AlignRight, value);
        continue;
      }
      if (layout_ != Layout::comparison) {
        // Fit both halves with the same scale around the shared decimal.
        const QFontMetricsF fm(digits);
        const qreal left = fm.horizontalAdvance(value.left(dot));
        const qreal right = fm.horizontalAdvance(value.mid(dot));
        const qreal factor = std::min({1., (c.decimal_x - c.number.left()) / left,
                                      (c.number.right() - c.decimal_x) / right});
        draw_text(p, {c.decimal_x - left * factor, c.number.top(),
                      (left + right) * factor, c.number.height()}, Qt::AlignLeft, value);
        continue;
      }
      // Anchor the fraction separately so a long integral part cannot
      // disturb decimal alignment in any other row or panel.
      QRectF integral = c.number, fraction = c.number;
      integral.setRight(c.decimal_x);
      fraction.setLeft(c.decimal_x);
      draw_text(p, integral, Qt::AlignRight, value.left(dot));
      draw_text(p, fraction, Qt::AlignLeft, value.mid(dot));
    }
  }
}

int AnalyzerReadingGrid::cell_at(QPoint pos) const {
  if (groups_.empty())
    return -1;
  const int h = row_height();
  const int row = std::clamp((pos.y() - (height() - rows_ * h) / 2) / h, 0, rows_ - 1);
  const int last = int(groups_[std::size_t(row)].channels.size());
  int col = 0;
  while (col < last && cell_geometry(row, col).bounds.right() < pos.x())
    ++col;
  return row * columns + col;
}
void AnalyzerReadingGrid::mousePressEvent(QMouseEvent *event) {
  if (layout_ != Layout::comparison || event->button() != Qt::LeftButton)
    return QWidget::mousePressEvent(event);
  anchor_ = cursor_ = cell_at(event->position().toPoint());
  update();
}
void AnalyzerReadingGrid::mouseMoveEvent(QMouseEvent *event) {
  if (anchor_ < 0 || !event->buttons().testFlag(Qt::LeftButton))
    return QWidget::mouseMoveEvent(event);
  cursor_ = cell_at(event->position().toPoint());
  update();
}
void AnalyzerReadingGrid::focusOutEvent(QFocusEvent *event) {
  anchor_ = cursor_ = -1;
  update();
  QWidget::focusOutEvent(event);
}
QString AnalyzerReadingGrid::selected_text() const {
  if (anchor_ < 0 || cursor_ < 0)
    return {};
  const auto [first, last] = std::minmax(anchor_, cursor_);
  if (first == 0 && last == cell_at(rect().bottomRight()))
    return text_;
  QStringList lines;
  for (int row = first / columns; row <= last / columns; ++row) {
    const auto &group = groups_.at(std::size_t(row));
    QStringList parts;
    if (row * columns >= first)
      parts << group.heading();
    for (int i = 0; i < int(group.channels.size()); ++i) {
      const int index = row * columns + i + 1;
      if (index >= first && index <= last)
        parts << group.channels[std::size_t(i)].value;
    }
    lines << parts.join('\t');
  }
  return lines.join('\n');
}
void AnalyzerReadingGrid::keyPressEvent(QKeyEvent *event) {
  if (layout_ == Layout::comparison && !groups_.empty() &&
      event->matches(QKeySequence::SelectAll)) {
    anchor_ = 0;
    cursor_ = cell_at(rect().bottomRight());
    update();
  } else if (anchor_ >= 0 && event->matches(QKeySequence::Copy)) {
    QGuiApplication::clipboard()->setText(selected_text());
  } else {
    QWidget::keyPressEvent(event);
  }
}
} // namespace hdrshot

#pragma once
#include "ui/qt/analysis_readings.hpp"
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QWidget>
#include <algorithm>
#include <cmath>

namespace hdrshot {
// The native HDR presenter owns the transparent square. The readings child
// always keeps its natural height so a short display clips only the last rows.
class CaptureMagnifierPanel final : public QWidget {
public:
  explicit CaptureMagnifierPanel(QWidget *parent) : QWidget(parent) {
    setObjectName("captureMagnifierPanel");
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    content_ = new Grid(this);
    content_->setObjectName("captureMagnifierReadings");
    content_->setAutoFillBackground(true);
    header_ = new QWidget(this);
    header_->setAutoFillBackground(true);
    auto *bar = new QHBoxLayout(header_);
    bar->setContentsMargins(8, 4, 8, 4);
    coordinate_ = new QLabel(header_);
    zoom_ = new QLabel(header_);
    bar->addWidget(coordinate_);
    bar->addStretch();
    bar->addWidget(zoom_);
    refresh_palette();
    hide();
  }
  static constexpr int header_height() { return 28; }

  // Reserve ten characters and both insets in each of three columns.
  // The two vertical rules each take one DIP.
  int minimum_grid_width() {
    measure_numbers();
    return 3 * (number_width_ + minimum_inset + preferred_right_inset) + 2;
  }

  int text_height(const MagnifierReadings &fields, int panel_width = 0) {
    const int w = panel_width ? panel_width : width();
    measure_numbers();
    if (layout_width_ != w || fields != layout_fields_ || layout_font_ != font()) {
      if (cells_.empty() || fields != layout_fields_)
        rebuild(fields);
      layout_fields_ = fields;
      layout_font_ = font();
      layout_width_ = w;
      layout_grid(w);
    }
    return content_->height();
  }

  void show_sample(PixelPoint point, const MagnifierReadout &value,
                   const MagnifierReadings &fields, int image_height,
                   int zoom, bool visible = true, qreal viewport_side = 0) {
    image_height_ = image_height;
    viewport_side_ = viewport_side;
    coordinate_->setText(QString("%1, %2").arg(point.x).arg(point.y));
    zoom_->setText(QString("%1×").arg(zoom));
    header_->setGeometry(0, 0, width(), header_height());
    refresh_palette();
    text_height(fields);
    const auto rows = magnifier_scalar_rows(value, fields);
    const QFontMetricsF number(number_font_, this);
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto &cell = cells_[i];
      if (!cell.value) continue;
      const int height = cell.value->set_reading(rows[i].value, number);
      if (!cell.name_padding) continue; // Y in the heading.
      // Mirror the unused space below the centered digits above the name.
      // Reserve its full font height even for descenders (e.g. Cp).
      const int inset = std::clamp((cell.value->height() - height) / 2, 0, cell.name_padding);
      cell.name->setContentsMargins(0, inset, 0, cell.name_padding - inset);
    }
    content_->move(0, header_height() + image_height_);
    if (visible) { show(); raise(); }
    else hide();
    ensurePolished();
    header_->layout()->activate();
    update();
  }

protected:
  void paintEvent(QPaintEvent *) override {
    QPainter p(this);
    // Rounding the logical card up at fractional scales can leave an extra
    // strip of UI outside the integral preview. Extend the border over it.
    const qreal side = viewport_side_ > 0 ? viewport_side_ : image_height_;
    const QColor edge("#c1c1c1");
    const int top = header_height();
    p.fillRect(QRectF(0, top, width(), 1), edge);
    p.fillRect(QRectF(0, top, 1, image_height_), edge);
    p.fillRect(QRectF(side - 1, top, width() - side + 1, image_height_), edge);
    p.fillRect(QRectF(0, top + side - 1, width(), image_height_ - side + 1), edge);
  }

private:
  static constexpr int minimum_inset = 2;
  static constexpr int preferred_right_inset = 7;

  struct Grid final : QWidget {
    using QWidget::QWidget;
    std::vector<QRect> titles, rules;
    void paintEvent(QPaintEvent *) override {
      QPainter p(this);
      const bool dark = palette().color(QPalette::Window).lightness() < 128;
      for (const auto &r : titles)
        p.fillRect(r, dark ? QColor("#393939") : QColor("#eaeaea"));
      for (const auto &r : rules)
        p.fillRect(r, dark ? QColor("#4f4f4f") : QColor("#cccccc"));
    }
  };

  // Let the translated label keep its exact text. A break after the slash
  // keeps a gamut-transfer pair together. Linear nit titles prefer the dot.
  struct Heading final : QLabel {
    using QLabel::QLabel;
    struct Lines {
      QString text;
      int flags;
      int height, width;
    };
    Lines lines(int width) const {
      const QFontMetricsF fm(font(), this);
      auto title = text();
      if (fm.horizontalAdvance(title) > width) {
        const auto split = title.contains(" · ") ? title.indexOf(" · ") : title.indexOf(" / ");
        if (split >= 0 && fm.horizontalAdvance(title.left(split + 2)) <= width &&
            fm.horizontalAdvance(title.mid(split + 3)) <= width)
          title[split + 2] = '\n';
      }
      // The last glyph (e.g. Q in BT.2020-PQ) may overhang its advance.
      // Borrow one DIP from the five-DIP gap to avoid a spurious extra line.
      const auto last = title.section('\n', -1);
      if (fm.horizontalAdvance(last) <= width && fm.tightBoundingRect(last).right() > width)
        ++width;
      const QRectF box(0, 0, width, 0);
      int flags = Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap;
      auto bounds = fm.boundingRect(box, flags, title);
      if (bounds.width() > width) {
        flags = Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWrapAnywhere;
        bounds = fm.boundingRect(box, flags, title);
      }
      return {title, flags, qCeil(bounds.height()), width};
    }
    int heightForWidth(int width) const override { return lines(width).height; }
    void paintEvent(QPaintEvent *) override {
      QPainter p(this);
      p.setPen(palette().color(QPalette::WindowText));
      p.drawText(QRectF(rect()), painted.flags, painted.text);
    }
    Lines painted{};
  };

  // Keep a single accessible, parseable QLabel for each number. Split only
  // the painting of exceptional values. The geometry is independent of text.
  struct Number final : QLabel {
    using QLabel::QLabel;
    int right_inset{preferred_right_inset};
    QString painted;
    int flags{};
    int set_reading(const QString &s, const QFontMetricsF &fm) {
      setText(s);
      painted = s;
      flags = Qt::AlignRight | Qt::AlignVCenter | Qt::TextDontClip;
      const int available = width() - minimum_inset - right_inset;
      if (fm.horizontalAdvance(s) <= available)
        return qCeil(fm.height());
      const auto split = s.contains('e') ? s.indexOf('e') : s.indexOf('.');
      if (split > 0 && fm.horizontalAdvance(s.left(split)) <= available &&
          fm.horizontalAdvance(s.mid(split)) <= available)
        painted.insert(split, '\n');
      else
        flags |= Qt::TextWrapAnywhere;
      return qCeil(fm.boundingRect(QRectF(0, 0, available, 0), flags, painted).height());
    }
    void paintEvent(QPaintEvent *) override {
      QPainter p(this);
      p.setPen(palette().color(QPalette::WindowText));
      p.drawText(QRectF(rect()).adjusted(minimum_inset, 0, -right_inset, 0), flags, painted);
    }
  };

  struct Cell {
    QLabel *name;
    Number *value; // Null for group headings.
    int name_padding{};
  };

  void measure_numbers() {
    const auto fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (fixed == number_font_ && layout_dpr_ == devicePixelRatioF() &&
        layout_dpi_ == logicalDpiY())
      return;
    number_font_ = fixed;
    layout_dpr_ = devicePixelRatioF();
    layout_dpi_ = logicalDpiY();
    const QFontMetricsF fm(fixed, this);
    qreal digit = 0;
    for (const QChar c : QStringLiteral("0123456789"))
      digit = std::max(digit, fm.horizontalAdvance(c));
    number_width_ = qCeil(8 * digit + std::max(digit, fm.horizontalAdvance('-')) +
                          fm.horizontalAdvance('.'));
    layout_width_ = 0;
  }

  void rebuild(const MagnifierReadings &fields) {
    for (const auto &cell : cells_) {
      delete cell.name;
      delete cell.value;
    }
    cells_.clear();
    for (const auto &row : magnifier_scalar_rows({}, fields)) {
      QLabel *name = row.heading ? new Heading(row.name, content_) : new QLabel(row.name, content_);
      if (!row.heading) name->setForegroundRole(QPalette::Text);
      name->setTextFormat(Qt::PlainText);
      name->setWordWrap(true);
      name->setObjectName(row.heading ? "magnifierGroupHeading" : "magnifierChannel");
      name->setAlignment((row.heading ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
      name->show();
      Number *number = nullptr;
      if (!row.heading) {
        number = new Number(content_);
        number->setObjectName("magnifierScalarValue");
        number->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        number->setTextFormat(Qt::PlainText);
        number->show();
      }
      cells_.push_back({name, number});
    }
  }

  void layout_grid(int w) {
    auto title_font = font();
    title_font.setPointSizeF(std::max(9., title_font.pointSizeF() - 1));
    const QFontMetricsF channel(font(), this), number(number_font_, this);
    const int line = qCeil(number.height());
    // On a constrained display, reduce the right inset for the entire
    // panel based on the narrowest column, independent of the sample.
    const int right_inset = std::clamp((w - 2) / 3 - number_width_ - minimum_inset,
                                       minimum_inset, preferred_right_inset);
    const int insets = minimum_inset + right_inset;
    content_->titles.clear();
    content_->rules.clear();
    int top = 0;
    for (std::size_t i = 0; i < cells_.size();) {
      auto *title = static_cast<Heading *>(cells_[i++].name);
      title->setFont(title_font);
      auto end = i;
      while (end < cells_.size() && cells_[end].value) {
        cells_[end].value->setFont(number_font_);
        cells_[end].value->right_inset = right_inset;
        ++end;
      }
      // The four-channel sets are always Y/R/G/B or their primed forms.
      const bool has_y = end - i == 4;
      const int y_name = has_y ? qCeil(channel.horizontalAdvance(cells_[i].name->text())) + 1 : 0;
      const int y_width = number_width_ + insets;
      const int title_width = std::max(1, w - 10 - (has_y ? y_name + y_width : 0));
      title->painted = title->lines(title_width);
      const int title_height = std::max({27, title->painted.height + 6,
                                        has_y ? 2 * line + 2 : 0});
      title->setGeometry(5, top, title->painted.width, title_height);
      if (has_y) {
        auto &y = cells_[i++];
        y.name->setGeometry(w - y_width - y_name, top, y_name, title_height);
        y.value->setGeometry(w - y_width, top, y_width, title_height);
      }
      content_->titles.emplace_back(0, top, w, title_height);
      top += title_height;
      content_->rules.emplace_back(0, top++, w, 1);
      const int count = int(end - i);
      const int usable = w - count + 1;
      const int narrow = std::max(1, usable / count - insets);
      int caption = qCeil(channel.height());
      for (auto j = i; j < end; ++j) {
        cells_[j].name->setContentsMargins(0, 0, 0, 0);
        caption = std::max(caption, cells_[j].name->heightForWidth(narrow));
      }
      const int wrapped = qCeil(number.boundingRect(QRectF(0, 0, narrow, 0),
          Qt::TextWrapAnywhere, "8888888.8888").height());
      const int number_height = std::max(2 * line, wrapped);
      const int padding = (number_height - line) / 2;
      const int row = caption + padding + number_height;
      for (int column = 0; column < count; ++column) {
        auto &cell = cells_[i++];
        const int left = usable * column / count + column;
        const int span = usable * (column + 1) / count - usable * column / count;
        if (column)
          content_->rules.emplace_back(left - 1, top, 1, row);
        cell.name_padding = padding;
        cell.name->setGeometry(left + minimum_inset, top, span - insets, caption + padding);
        cell.value->setGeometry(left, top + caption + padding, span, number_height);
      }
      top += row;
    }
    content_->resize(w, top);
    content_->update();
  }

  void refresh_palette() {
    auto pal = palette();
    const bool dark = pal.color(QPalette::Window).lightness() < 128;
    pal.setColor(QPalette::Window, dark ? QColor("#282828") : QColor("#fafafa"));
    pal.setColor(QPalette::WindowText, dark ? QColor("#ececec") : QColor("#252525"));
    pal.setColor(QPalette::Text, dark ? QColor("#c6c6c6") : QColor("#5c5c5c"));
    content_->setPalette(pal);
    header_->setPalette(pal);
  }

  std::vector<Cell> cells_;
  MagnifierReadings layout_fields_;
  QFont layout_font_, number_font_;
  int layout_width_{-1}, layout_dpi_{}, number_width_{};
  qreal layout_dpr_{};
  int image_height_{};
  qreal viewport_side_{};
  QWidget *header_{};
  QLabel *coordinate_{};
  QLabel *zoom_{};
  Grid *content_{};
};
} // namespace hdrshot

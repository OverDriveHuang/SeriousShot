#pragma once

#include "ui/qt/analysis_readings.hpp"
#include <QWidget>
#include <array>

namespace hdrshot {

// The analyzer has its own dark theme. Pair rows use the same ink, rules,
// numeric font and fitting logic as both kinds of reading table.
namespace analyzer_grid_style {
inline const QColor heading{"#c9c9c9"}, label{"#bcbcbc"}, number{"#f3f3f3"},
    rule{"#4f4f4f"}, base{"#252525"}, alternate{"#343434"};
QFont number_font(QFont font, int pixels);
void draw_text(QPainter &p, QRectF area, Qt::Alignment alignment,
               const QString &text);
} // namespace analyzer_grid_style

class AnalyzerReadingGrid final : public QWidget {
public:
  enum class Layout { comparison, primary, fixed };
  using Groups = std::vector<AnalyzerReadingGroup>;
  struct Cell {
    QRect bounds;
    QRectF label, number;
    qreal decimal_x{};
  };

  explicit AnalyzerReadingGrid(Layout layout, QWidget *parent = nullptr);
  void set_groups(Groups groups);
  void set_integral_digits(std::array<int, 4> digits);
  // Reserve the selected rows for pending, idle and report states.
  void set_status(int rows, const QString &message);
  const Groups &groups() const { return groups_; }
  QString text() const { return text_; }
  QString selected_text() const;
  QSize sizeHint() const override;
  int row_height() const;
  // Column 0 is the heading, other columns follow the group's channels.
  Cell cell_geometry(int row, int column) const;

protected:
  void paintEvent(QPaintEvent *) override;
  void mousePressEvent(QMouseEvent *) override;
  void mouseMoveEvent(QMouseEvent *) override;
  void keyPressEvent(QKeyEvent *) override;
  void focusOutEvent(QFocusEvent *) override;

private:
  int cell_at(QPoint pos) const;
  QFont value_font() const;
  void bind(Groups groups, int rows, const QString &text);
  Layout layout_;
  Groups groups_;
  std::array<int, 4> integral_digits_{};
  QString text_;
  int rows_{};
  int anchor_{-1}, cursor_{-1};
};
} // namespace hdrshot

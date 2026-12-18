#include "ui/qt/toolbar_combo_box.hpp"
#include "ui/qt/toolbar_combo_box_paint.hpp"
#include <QApplication>
#include <QEvent>
#include <QEnterEvent>
#include <QMouseEvent>
#include <QStyleOptionComboBox>
#include <QGuiApplication>
#include <QHideEvent>
#include <QKeyEvent>
#include <QListView>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QScreen>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <utility>

namespace hdrshot {
namespace {
constexpr int inset = 6;
constexpr int text_left = 12 + 12 + 8;
constexpr int right_padding = 18;
struct Colors {
  QColor shell, text, border, active, active_text;
};
Colors colors(const QComboBox* combo) {
  // Same tokens as toolbar_style::sheet; selected value is a check, not a second fill.
  return combo->palette().color(QPalette::Window).lightness() < 128
      ? Colors{"#26292E", "#E7E9EC", "#44484F", "#D9D9D9", "#20252C"}
      : Colors{"#F5F6F8", "#343940", "#D5D8DD", "#3B4046", "#FFFFFF"};
}
int row_height(const QComboBox* combo) {
  return std::max(28, combo->fontMetrics().height() + 8);
}
class ToolbarComboRowDelegate final : public QStyledItemDelegate {
 public:
  explicit ToolbarComboRowDelegate(ToolbarComboBox* combo, QObject* parent)
      : QStyledItemDelegate(parent), combo_(combo) {}
  bool editorEvent(QEvent*, QAbstractItemModel*, const QStyleOptionViewItem&,
                   const QModelIndex&) override {
    // The menu handles both keyboard and mouse toggles through commit_row.
    return false;
  }
  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override {
    auto styled = option;
    initStyleOption(&styled, index);
    return {QFontMetrics(styled.font).horizontalAdvance(styled.text) + text_left + right_padding,
            std::max(row_height(combo_), QFontMetrics(styled.font).height() + 8)};
  }
  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override {
    auto styled = option;
    initStyleOption(&styled, index);
    const auto theme = colors(combo_);
    const bool active = (option.state & QStyle::State_Selected) != 0;
    const bool enabled = (index.flags() & Qt::ItemIsEnabled) != 0;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing);
    painter->setPen(Qt::NoPen);
    if (active && enabled) {
      painter->setBrush(theme.active);
      painter->drawRoundedRect(QRectF(option.rect), 6, 6);
    }
    QColor ink = !enabled ? combo_->palette().color(QPalette::Disabled, QPalette::Text)
        : active ? theme.active_text : theme.text;
    painter->setFont(styled.font);
    const qreal x = option.rect.left() + 12 - inset;
    const qreal y = option.rect.center().y() + .5;
    const bool checked = combo_->is_check_list()
        ? index.data(Qt::CheckStateRole).toInt() == Qt::Checked
        : index.row() == combo_->currentIndex();
    if (checked) {
      QPainterPath tick;
      tick.moveTo(x + 1, y); tick.lineTo(x + 5, y + 4); tick.lineTo(x + 12, y - 5);
      painter->setPen(QPen(ink, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
      painter->drawPath(tick);
    } else if (!enabled && !combo_->is_check_list()) {
      // Toolbar QSS can give disabled and normal text the same color. Use the
      // existing check column to signal an unavailable choice without color alone.
      ink = theme.text;
      ink.setAlpha(140);
      painter->setBrush(Qt::NoBrush);
      painter->setPen(QPen(ink, 1.5, Qt::SolidLine, Qt::RoundCap));
      const QPointF center(x + 6, y);
      painter->drawEllipse(center, 5, 5);
      painter->drawLine(center - QPointF(3.5, 3.5), center + QPointF(3.5, 3.5));
      ink.setAlpha(110);
    }
    painter->setPen(ink);
    const auto label = QRectF(option.rect).adjusted(text_left - inset, 0, -(right_padding - inset), 0);
    painter->drawText(label, Qt::AlignLeft | Qt::AlignVCenter, styled.text);
    painter->restore();
  }
 private:
  ToolbarComboBox* combo_;
};
}  // namespace

class ToolbarComboPopup final : public QWidget {
 public:
  explicit ToolbarComboPopup(ToolbarComboBox* owner)
      : QWidget(owner, Qt::Popup | Qt::FramelessWindowHint), owner_(owner) {
    setObjectName("annotationSizePopup");
    setAttribute(Qt::WA_TranslucentBackground);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(inset, inset, inset, inset);
    layout->setSpacing(0);
    layout->setSizeConstraint(QLayout::SetNoConstraint);
    list = new QListView(this);
    list->setObjectName("annotationSizePopupView");
    list->setFrameShape(QFrame::NoFrame);
    list->setMinimumSize(0, 0);
    list->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    list->setStyleSheet("QListView { background:transparent; border:none; outline:none; padding:0; }");
    list->viewport()->setAutoFillBackground(false);
    list->setMouseTracking(true);
    list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setItemDelegate(new ToolbarComboRowDelegate(owner, list));
    list->installEventFilter(this);
    layout->addWidget(list);
    setFocusProxy(list);
    connect(list, &QListView::entered, this, [this](const QModelIndex& index) {
      if (index.flags() & Qt::ItemIsEnabled) list->setCurrentIndex(index);
    });
    connect(list, &QListView::clicked, this, [this](const QModelIndex& index) {
      if (index.flags() & Qt::ItemIsEnabled) owner_->commit_row(index.row());
    });
  }

  void open() {
    if (isVisible()) return;
    setFont(owner_->font());
    setPalette(owner_->palette());
    list->setFont(owner_->font());
    list->setModel(owner_->model());  // one shared model; selection stays local to this view
    list->setRootIndex(owner_->rootModelIndex());
    list->setModelColumn(owner_->modelColumn());
    if (owner_->is_check_list()) {
      list->setCurrentIndex({});
      list->clearSelection();
    } else {
      list->setCurrentIndex(owner_->model()->index(
          owner_->currentIndex(), owner_->modelColumn(), owner_->rootModelIndex()));
    }
    if (owner_->embedded_popup_changed_) {
      owner_->embedded_popup_changed_(this);
      raise();
    } else {
      const QRect anchor(owner_->mapToGlobal(QPoint{}), owner_->size());
      auto* screen = QGuiApplication::screenAt(anchor.center());
      if (!screen) screen = owner_->screen();
      setGeometry(frame_for(anchor, anchor, screen->availableGeometry(), false));
    }
    show();
    if (list->currentIndex().isValid()) list->scrollTo(list->currentIndex());
    list->setFocus(Qt::PopupFocusReason);
  }
  QRect frame_for(const QRect& anchor, const QRect& panel, const QRect& available,
                  bool embedded) const {
    int width = 0;
    int height = 0;
    QStyleOptionViewItem option;
    option.initFrom(list);
    option.font = list->font();
    for (int row = 0; row < owner_->count(); ++row) {
      const auto index = owner_->model()->index(row, owner_->modelColumn(), owner_->rootModelIndex());
      const auto size = list->itemDelegate()->sizeHint(option, index);
      width = std::max(width, size.width());
      height += size.height();
    }
    // The embedded list viewport excludes the menu frame's layout margins.
    if (embedded) width += 2 * inset;
    if (owner_->is_check_list()) width = std::max(width, owner_->width());
    const auto preferred_height = height + 2 * inset;
    constexpr int gap = 4;
    const int below = available.bottom() - panel.bottom() - gap;
    const int above = panel.top() - available.top() - gap;
    const bool expand_below = preferred_height <= below ||
        (embedded ? below >= above : false);
    const auto height_limit = embedded ? std::max(1, expand_below ? below : above)
                                       : available.height();
    height = std::min(preferred_height, height_limit);
    width = std::min(width, available.width());
    // Keep every row reachable when the available screen height requires scrolling.
    if (height < preferred_height)
      width = std::min(width + list->style()->pixelMetric(QStyle::PM_ScrollBarExtent), available.width());
    const int y = expand_below ? panel.bottom() + gap + 1 : panel.top() - height - gap;
    return {std::clamp(anchor.left(), available.left(), available.right() - width + 1),
            std::clamp(y, available.top(), available.bottom() - height + 1), width, height};
  }
  QListView* list;
 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (watched == list && event->type() == QEvent::KeyPress) {
      const auto key = static_cast<QKeyEvent*>(event)->key();
      if (key == Qt::Key_Escape) {
        owner_->hidePopup();
        owner_->setFocus(Qt::PopupFocusReason);
        return true;
      }
      if (key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Space) {
        const auto index = list->currentIndex();
        if (index.isValid() && (index.flags() & Qt::ItemIsEnabled)) owner_->commit_row(index.row());
        return true;
      }
    }
    return QWidget::eventFilter(watched, event);
  }
  void hideEvent(QHideEvent* event) override {
    QWidget::hideEvent(event);
    if (owner_->embedded_popup_changed_) owner_->embedded_popup_changed_(nullptr);
    owner_->popup_dismissed();  // also clear state when Qt dismisses outside this combo
  }
  void paintEvent(QPaintEvent*) override {
    const auto theme = colors(owner_);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(theme.border, 1));
    painter.setBrush(theme.shell);
    painter.drawRoundedRect(QRectF(rect()).adjusted(.5, .5, -.5, -.5), 10, 10);
  }
 private:
  ToolbarComboBox* owner_;
};

ToolbarComboBox::ToolbarComboBox(QWidget* parent)
    : QComboBox(parent), popup_(new ToolbarComboPopup(this)) { setMouseTracking(true); }
ToolbarComboBox::~ToolbarComboBox() { delete popup_; }
void ToolbarComboBox::set_commit_guard(std::function<bool()> guard) {
  commit_guard_ = std::move(guard);
}
void ToolbarComboBox::set_check_list(std::function<void()> changed) {
  check_changed_ = std::move(changed);
  if (is_check_list()) setCurrentIndex(-1);
  updateGeometry();
  update();
}
void ToolbarComboBox::set_check_summary(QString text, const QString& widest_summary) {
  if (check_summary_ == text && widest_summary_ == widest_summary) return;
  check_summary_ = std::move(text);
  widest_summary_ = widest_summary;
  setAccessibleDescription(check_summary_);
  updateGeometry();
  update();
}
void ToolbarComboBox::embed_popup(
    QWidget& host, std::function<void(QWidget*)> visibility_changed) {
  popup_->setParent(&host, Qt::Widget);
  popup_->setAttribute(Qt::WA_NoMousePropagation);
  // Child widgets normally follow their parent on its first show.
  popup_->hide();
  embedded_popup_changed_ = std::move(visibility_changed);
}

QRect ToolbarComboBox::embedded_popup_frame(const QRect& anchor, const QRect& panel,
                                            const QRect& available) const {
  return popup_->frame_for(anchor, panel, available, true);
}
void ToolbarComboBox::showPopup() {
  if (isEnabled() && count() != 0) {
    pressed_ = false;  // the popup grabs the release; never depend on it returning here
    popup_->open();
    update();
  }
}
void ToolbarComboBox::hidePopup() {
  const bool restore_focus = embedded_popup_changed_ && popup_->list->hasFocus();
  popup_->hide();
  if (restore_focus && isVisible()) setFocus(Qt::PopupFocusReason);
  popup_dismissed();
}
void ToolbarComboBox::popup_dismissed() {
  pressed_ = false;
  hovered_ = false;
  QComboBox::hidePopup();
  update();
}
QSize ToolbarComboBox::sizeHint() const {
  auto size = toolbar_combo_box_paint::preferred_size(*this);
  if (is_check_list()) {
    constexpr int label_to_arrow_clearance = 38;
    const auto label = std::max(fontMetrics().horizontalAdvance(widest_summary_),
                                fontMetrics().horizontalAdvance(check_summary_));
    size.setWidth(std::max(size.width(), label + label_to_arrow_clearance));
  }
  return size;
}
QSize ToolbarComboBox::minimumSizeHint() const { return sizeHint(); }
void ToolbarComboBox::paintEvent(QPaintEvent*) {
  using toolbar_combo_box_paint::State;
  const auto state = popup_->isVisible() ? State::popup_open
      : pressed_ ? State::pressed : hovered_ ? State::hover : State::normal;
  QPainter painter(this);
  toolbar_combo_box_paint::paint(painter, *this, state, is_check_list() ? check_summary_ : currentText());
  QStyleOptionComboBox option;
  initStyleOption(&option);
  if (hasFocus() && (option.state & QStyle::State_KeyboardFocusChange)) {
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(palette().color(QPalette::Highlight), 1));
    painter.drawRoundedRect(QRectF(rect()).adjusted(2, 2, -2, -2), 4, 4);
  }
}
void ToolbarComboBox::enterEvent(QEnterEvent* event) {
  hovered_ = isEnabled();
  update();
  QComboBox::enterEvent(event);
}
void ToolbarComboBox::leaveEvent(QEvent* event) {
  hovered_ = false;
  update();
  QComboBox::leaveEvent(event);
}
void ToolbarComboBox::mousePressEvent(QMouseEvent* event) {
  pressed_ = isEnabled() && event->button() == Qt::LeftButton;
  if (embedded_popup_changed_ && pressed_) {
    if (popup_->isVisible()) hidePopup();
    else showPopup();
    event->accept();
  } else {
    QComboBox::mousePressEvent(event);
  }
  if (popup_->isVisible()) pressed_ = false;
  update();
}
void ToolbarComboBox::mouseReleaseEvent(QMouseEvent* event) {
  pressed_ = false;
  if (embedded_popup_changed_ && event->button() == Qt::LeftButton) event->accept();
  else QComboBox::mouseReleaseEvent(event);
  update();
}
void ToolbarComboBox::mouseMoveEvent(QMouseEvent* event) {
  hovered_ = isEnabled() && rect().contains(event->position().toPoint());
  QComboBox::mouseMoveEvent(event);
  update();
}
void ToolbarComboBox::keyPressEvent(QKeyEvent* event) {
  const auto key = event->key();
  const bool opens_list = key == Qt::Key_Space || key == Qt::Key_Return ||
                          key == Qt::Key_Enter || key == Qt::Key_Up || key == Qt::Key_Down;
  if (opens_list && (is_check_list() || embedded_popup_changed_)) {
    showPopup();
    event->accept();
  } else if (is_check_list()) {
    QWidget::keyPressEvent(event);
  } else if (commit_guard_ && !commit_guard_()) {
    event->accept();
  } else {
    QComboBox::keyPressEvent(event);
  }
}
void ToolbarComboBox::wheelEvent(QWheelEvent* event) {
  if (is_check_list() || (commit_guard_ && !commit_guard_())) event->ignore();
  else QComboBox::wheelEvent(event);
}
void ToolbarComboBox::hideEvent(QHideEvent* event) {
  hidePopup();
  QComboBox::hideEvent(event);
}
void ToolbarComboBox::changeEvent(QEvent* event) {
  if (event->type() == QEvent::EnabledChange && !isEnabled()) hidePopup();
  QComboBox::changeEvent(event);
  if (event->type() == QEvent::FontChange) updateGeometry();
  update();
}
void ToolbarComboBox::commit_row(const int row) {
  if (!isEnabled() || !popup_->isVisible() || (commit_guard_ && !commit_guard_())) return;
  const auto index = model()->index(row, modelColumn(), rootModelIndex());
  if (!index.isValid() || !(index.flags() & Qt::ItemIsEnabled)) return;
  if (is_check_list()) {
    const bool checked = index.data(Qt::CheckStateRole).toInt() == Qt::Checked;
    if (model()->setData(index, checked ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole)) check_changed_();
    return;
  }
  // Existing currentTextChanged callbacks can clear/repopulate the same model.
  // Hide before committing, and retain only a row number across those callbacks.
  hidePopup();
  QPointer<ToolbarComboBox> self(this);
  setCurrentIndex(row);
  if (!self) return;
  const auto text = currentText();
  emit activated(row);
  if (self) emit textActivated(text);
}
}  // namespace hdrshot

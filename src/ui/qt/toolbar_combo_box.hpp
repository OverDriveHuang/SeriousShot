#pragma once
#include <QComboBox>
#include <functional>

namespace hdrshot {
class ToolbarComboPopup;
// Keeps QComboBox model/data/input/signals; closed and popup surfaces are shared Qt painting.
class ToolbarComboBox final : public QComboBox {
 public:
  explicit ToolbarComboBox(QWidget* parent = nullptr);
  ~ToolbarComboBox() override;
  void showPopup() override;
  void hidePopup() override;
  // Opt-in check-list behavior. Use CheckStateRole on each model row.
  void set_check_list(std::function<void()> changed);
  void set_check_summary(QString text, const QString& widest_summary);
  // Revalidate a changing target before a user action can change the index.
  void set_commit_guard(std::function<bool()> guard);
  // Attach the shared list to an ordinary widget host. The host positions it
  // before showing and is notified again when it closes.
  void embed_popup(QWidget& host, std::function<void(QWidget*)> visibility_changed);
  [[nodiscard]] QRect embedded_popup_frame(const QRect& anchor, const QRect& panel,
                                          const QRect& available) const;
  [[nodiscard]] bool is_check_list() const { return bool(check_changed_); }
  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;
 protected:
  void paintEvent(QPaintEvent* event) override;
  void enterEvent(QEnterEvent* event) override;
  void leaveEvent(QEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  void mouseReleaseEvent(QMouseEvent* event) override;
  void mouseMoveEvent(QMouseEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  void wheelEvent(QWheelEvent* event) override;
  void hideEvent(QHideEvent* event) override;
  void changeEvent(QEvent* event) override;
 private:
  friend class ToolbarComboPopup;
  void commit_row(int row);
  void popup_dismissed();
  ToolbarComboPopup* popup_;
  std::function<void()> check_changed_;
  std::function<bool()> commit_guard_;
  std::function<void(QWidget*)> embedded_popup_changed_;
  QString check_summary_;
  QString widest_summary_;
  bool hovered_{};
  bool pressed_{};
};
}  // namespace hdrshot

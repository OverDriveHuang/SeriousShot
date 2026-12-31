#pragma once

#include <functional>
#include <memory>

class QRect;
class QWidget;

namespace hdrshot {

// AppKit orders and focuses the panel. Qt keeps its existing QWindow and
// receives input through the original native NSView.
class MacQtNonactivatingWindow {
 public:
  enum class Role { overlay, popup, settings, cast_control };

  explicit MacQtNonactivatingWindow(QWidget& widget, Role role = Role::overlay);
  ~MacQtNonactivatingWindow();

  [[nodiscard]] bool owns(const QWidget& widget) const;
  [[nodiscard]] std::function<void()> suspend_key_responder();
  void focus(QWidget& widget);
  void place(QWidget& widget, const QRect& geometry);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace hdrshot

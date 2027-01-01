#pragma once

#include <memory>

class QWidget;

namespace hdrshot {
class MacQtNonactivatingWindow;

// One per capture, shared by all its display panels. UI thread only.
class MacQtOverlayTextInput final {
 public:
  MacQtOverlayTextInput();
  ~MacQtOverlayTextInput();
  MacQtOverlayTextInput(const MacQtOverlayTextInput&) = delete;
  MacQtOverlayTextInput& operator=(const MacQtOverlayTextInput&) = delete;

  void prepare(QWidget& host, MacQtNonactivatingWindow& panel);
  void finish(bool handoff_to_analyzer);

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};
}  // namespace hdrshot

#pragma once

#include "ports/diagnostics_port.hpp"
#include "ports/export_ports.hpp"
#include "ui/qt/qt_input_platform_adapter.hpp"

#include <utility>

namespace hdrshot {

// Let Qt deliver a conflicting global binding to the focused control, including
// text/IME. No settings changes or registration churn for unrelated shortcuts.
class OverlayHotkeyPause {
 public:
  void suspend(GlobalHotkeyPort& port, const QtInputPlatformAdapter& input,
               std::string binding, DiagnosticsPort* diagnostics) {
    if (paused() || binding.empty()) return;
    const auto sequence = input.display_global_hotkey(binding);
    if (!sequence || sequence.value().count() != 1) return;
    const auto chord = sequence.value()[0];
    QKeyEvent event(QEvent::KeyPress, chord.key(), chord.keyboardModifiers());
    const auto key = input.overlay_key(event, FocusContext::overlay);
    // Text editing is handled by the focused Qt control, independently of
    // the canvas command map. The hotkey editor also accepts Shift + text.
    const bool shifted_text = chord.keyboardModifiers() == Qt::ShiftModifier &&
        ((chord.key() >= Qt::Key_A && chord.key() <= Qt::Key_Z) ||
         (chord.key() >= Qt::Key_0 && chord.key() <= Qt::Key_9));
    if (!shifted_text && !event.matches(QKeySequence::SelectAll) &&
        !event.matches(QKeySequence::Copy) && !event.matches(QKeySequence::Cut) &&
        !event.matches(QKeySequence::Paste) && !event.matches(QKeySequence::Undo) &&
        !event.matches(QKeySequence::Redo) &&
        !InputMapper::editor_shortcut(key) && !InputMapper::map(key)) return;
    const auto result = port.unregister_hotkey();
    if (result) binding_ = std::move(binding);
    else record_diagnostic_failure(diagnostics, "hotkey.suspend", result.error());
  }

  [[nodiscard]] bool paused() const { return !binding_.empty(); }

  [[nodiscard]] bool restore(GlobalHotkeyPort& port, const std::string& current,
                             DiagnosticsPort* diagnostics) {
    if (!paused()) return true;
    const auto binding = std::exchange(binding_, {});
    if (current != binding) return true;  // Settings already replaced it.
    const auto result = port.register_hotkey(binding);
    if (!result) record_diagnostic_failure(diagnostics, "hotkey.restore", result.error());
    return result.has_value();
  }

 private:
  std::string binding_;
};

}  // namespace hdrshot

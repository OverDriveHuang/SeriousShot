#pragma once

#include "application/input_mapper.hpp"
#include "core/error.hpp"
#include "core/result.hpp"

#include <QKeyEvent>
#include <QKeySequence>
#include <QString>

#include <optional>
#include <string>

namespace hdrshot {

// Qt reports modifier keys using platform-specific semantics (on macOS the
// physical Command key is Qt::ControlModifier). Shared Qt views must not know
// those rules, so each platform composition root injects one adapter. The
// adapter normalizes physical keys; InputMapper contains no OS branch.
class QtInputPlatformAdapter {
 public:
  virtual ~QtInputPlatformAdapter() = default;

  [[nodiscard]] virtual Result<QKeySequence, Error> display_global_hotkey(
      const std::string& canonical_hotkey) const = 0;
  [[nodiscard]] virtual Result<std::string, Error> canonical_global_hotkey(
      const QKeySequence& sequence) const = 0;
  // Intercept layout-dependent key events before QKeySequenceEdit drops modifiers.
  [[nodiscard]] virtual std::optional<QKeySequence> normalize_global_hotkey_event(
      const QKeyEvent&) const { return std::nullopt; }
  [[nodiscard]] virtual QString fixed_shortcut_label(UiCommand command) const = 0;
  [[nodiscard]] virtual QString enter_label() const { return QStringLiteral("Enter"); }
  [[nodiscard]] virtual QString draw_on_top_label() const { return QStringLiteral("Alt"); }
  [[nodiscard]] virtual bool draw_on_top(Qt::KeyboardModifiers modifiers) const {
    return modifiers.testFlag(Qt::AltModifier);
  }
  // Holding a key across a change of focus must not confirm or dismiss the next layer.
  [[nodiscard]] static bool repeated_confirmation_or_escape(const QKeyEvent& event) {
    return event.isAutoRepeat() &&
           (event.key() == Qt::Key_Return || event.key() == Qt::Key_Enter ||
            event.key() == Qt::Key_Escape);
  }
  // Both adapters use Qt's primary modifier (Command on macOS). Preserve
  // Meta/GroupSwitch to keep e.g. physical Control+A out of unmodified A.
  [[nodiscard]] static KeyEvent overlay_key(const QKeyEvent& event, FocusContext focus) {
    Key key = Key::unknown;
    switch (event.key()) {
      case Qt::Key_Escape: key = Key::escape; break;
      case Qt::Key_Enter:
      case Qt::Key_Return: key = Key::enter; break;
      case Qt::Key_S: key = Key::s; break;
      case Qt::Key_Y: key = Key::y; break;
      case Qt::Key_Z: key = Key::z; break;
      case Qt::Key_R: key = Key::r; break;
      case Qt::Key_A: key = Key::a; break;
      default:
        if (event.key() >= Qt::Key_1 && event.key() <= Qt::Key_6)
          key = static_cast<Key>(event.key());
        break;
    }
    const auto mods = event.modifiers();
    return {focus, key,
            {mods.testFlag(Qt::ControlModifier), mods.testFlag(Qt::AltModifier),
             mods.testFlag(Qt::ShiftModifier), mods.testAnyFlags(Qt::MetaModifier | Qt::GroupSwitchModifier)},
            event.isAutoRepeat()};
  }
  [[nodiscard]] virtual std::optional<UiCommand> fixed_overlay_command(
      const QKeyEvent& event,
      FocusContext focus,
      CompletionBindings bindings = {}) const = 0;
};

}  // namespace hdrshot

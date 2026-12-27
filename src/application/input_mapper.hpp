#pragma once

#include "domain/input/completion_action.hpp"

#include <cstdint>
#include <optional>
#include <variant>

namespace hdrshot {

enum class FocusContext : std::uint8_t {
  overlay,
  image_region,
  text_editor,
  input_control,
  file_dialog,
  modal_control,
};

enum class Key : std::uint8_t {
  unknown, escape, enter, a = 'A', r = 'R', s = 'S', y = 'Y', z = 'Z',
  digit_1 = '1', digit_2, digit_3, digit_4, digit_5, digit_6
};

enum class EditorTool : std::uint8_t {
  select, rectangle, ellipse, line, arrow, text, brush
};
enum class HistoryDirection : std::uint8_t { older, back };
using EditorShortcut = std::variant<EditorTool, HistoryDirection>;

struct KeyModifiers {
  bool primary{};
  bool alternate{};
  bool shift{};
  bool other{};

  friend bool operator==(const KeyModifiers&, const KeyModifiers&) = default;
};

struct KeyEvent {
  FocusContext focus{FocusContext::overlay};
  Key key{Key::unknown};
  KeyModifiers modifiers{};
  bool auto_repeat{};
};

enum class PointerTarget : std::uint8_t { image_region, text_editor, button, menu, other };

struct PointerGesture {
  FocusContext focus{FocusContext::overlay};
  PointerTarget target{PointerTarget::other};
  std::uint8_t click_count{};
};

enum class ButtonAction : std::uint8_t { copy, save_default, save_as, cancel, undo, redo };

enum class UiCommand : std::uint8_t {
  cancel_capture,
  copy_and_close,
  save_default,
  save_as,
  undo,
  redo,
  analyze,
  pin_screenshot,
};

class InputMapper {
 public:
  [[nodiscard]] static std::optional<EditorShortcut> editor_shortcut(
      const KeyEvent& event);
  [[nodiscard]] static Key tool_key(EditorTool tool);
  [[nodiscard]] static std::optional<UiCommand> map(
      const KeyEvent& event,
      CompletionBindings bindings = {});
  [[nodiscard]] static std::optional<UiCommand> map(
      const PointerGesture& gesture,
      CompletionBindings bindings = {});
  [[nodiscard]] static UiCommand map(ButtonAction action);
};

}  // namespace hdrshot

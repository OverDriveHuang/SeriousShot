#pragma once
#include "core/error.hpp"
#include <QString>
#include <optional>
class QWidget;
namespace hdrshot {
void configure_macos_save_feedback_window(QWidget &window);
[[nodiscard]] std::optional<Error> reveal_macos_saved_file(const QString &path);
} // namespace hdrshot

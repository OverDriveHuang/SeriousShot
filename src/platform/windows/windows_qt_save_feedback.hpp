#pragma once

#include "core/error.hpp"
#include <QString>
#include <optional>

namespace hdrshot {
[[nodiscard]] std::optional<Error> reveal_windows_saved_file(const QString &path);
} // namespace hdrshot

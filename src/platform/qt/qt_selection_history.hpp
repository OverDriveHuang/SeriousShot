#pragma once

#include "application/selection_history.hpp"
#include "ports/diagnostics_port.hpp"

#include <QString>

namespace hdrshot {

// Store next to the resident app's local data, outside the user settings and
// their migration/rollback path. Isolated smoke runs supply their own root.
[[nodiscard]] std::shared_ptr<SelectionHistory> open_selection_history(
    const QString& data_directory, std::shared_ptr<DiagnosticsPort> diagnostics = {});

}  // namespace hdrshot

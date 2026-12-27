#pragma once

#include "application/input_mapper.hpp"
#include <QString>
#include <optional>

namespace hdrshot {
class DiagnosticsPort;
struct ExportSnapshot;

// On success the reservation belongs to this operation's snapshot, which
// must be moved to the worker rather than kept on a long-lived window.
[[nodiscard]] std::optional<QString> export_preflight_error(
    ExportSnapshot& snapshot, UiCommand command, DiagnosticsPort* diagnostics,
    const char* subsystem);

}  // namespace hdrshot

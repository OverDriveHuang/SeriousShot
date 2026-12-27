#pragma once

#include "application/export_completion_coordinator.hpp"

namespace hdrshot {

// The coordinator also returns a successful receipt for Save As cancellation.
[[nodiscard]] inline bool export_was_delivered(
    const ExportCompletionCoordinator::Outcome &result) {
  return result && !std::holds_alternative<UserCancelled>(result.value().destination);
}

}  // namespace hdrshot

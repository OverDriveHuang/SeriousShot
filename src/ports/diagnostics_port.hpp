#pragma once

#include "core/error.hpp"
#include "core/ids.hpp"
#include "core/result.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <map>
#include <string>
#include <optional>
#include <utility>

namespace hdrshot {

struct DiagnosticEvent {
  SessionId session_id{};
  OperationId operation_id{};
  std::string subsystem;
  std::string command;
  std::string stage;
  std::string outcome;
  std::string error_code;
  std::map<std::string, std::string> safe_context;
  std::string destination_name;
  std::uint64_t bytes{};
  std::optional<std::source_location> error_origin{};
  bool detail_only{};
};

struct DiagnosticReceipt {
  std::uint64_t sequence{};
  // Only while a background cast write has exclusive use of the file. A
  // queued receipt confirms acceptance, not a successful device flush.
  bool queued{};
};

class DiagnosticsPort {
 public:
  virtual ~DiagnosticsPort() = default;
  // Optional, read-only switch for high-frequency observers. Odd revisions
  // collect detail. A change fences async records, even across a quick off/on.
  using DetailRevision = std::atomic<std::uint64_t>;
  [[nodiscard]] virtual std::shared_ptr<const DetailRevision> detail_revision() const noexcept {
    return {};
  }
  virtual void set_detailed_logging(bool) {}
  [[nodiscard]] virtual bool detailed_logging() const { return false; }
  [[nodiscard]] virtual Result<DiagnosticReceipt, Error> record(
      const DiagnosticEvent& event) = 0;
};

// Common event policy; native adapters only supply safe factual fields.
inline void record_diagnostic_stage(DiagnosticsPort* port,
    SessionId session, OperationId operation, const std::string& subsystem,
    const std::string& stage, const std::string& outcome,
    std::map<std::string, std::string> context = {}, const Error* error = nullptr, bool detail_only = false) noexcept {
  try {
  if (!port || (!error && !port->detailed_logging())) return;
  DiagnosticEvent event{};
  event.detail_only = detail_only;
  event.session_id = session;
  event.operation_id = operation;
  event.subsystem = subsystem;
  event.stage = stage;
  event.outcome = outcome;
  event.safe_context = std::move(context);
  if (error) {
    event.error_code = to_string(error->code);
    event.error_origin = error->origin;
    event.safe_context.insert(error->safe_context.begin(), error->safe_context.end());
  }
  (void)port->record(event);
  } catch (...) {} // Diagnostics must not interrupt cancellation or completion.
}

// The sink admits stable codes/reasons and strictly validated native integers
// in its default log; paths, free-form context and image data remain excluded.
// Hosts may use this for startup/capture failures, not exports
// already recorded by ExportCompletionCoordinator.
inline void record_diagnostic_failure(DiagnosticsPort* port,
    const std::string& subsystem, const Error& error) {
  if (!port) return;
  DiagnosticEvent event{};
  event.subsystem = subsystem;
  event.outcome = "failure";
  event.error_code = to_string(error.code);
  event.error_origin = error.origin;
  event.safe_context = error.safe_context;
  (void)port->record(event);
}

}  // namespace hdrshot

#pragma once

#include "ports/cast_trace.hpp"
#include "ports/diagnostics_port.hpp"

#include <QJsonObject>
#include <memory>

namespace hdrshot {

// One channel attempt, including any encoder reconfiguration. Native threads
// can only see CastTrace. Control, polling and shutdown stay on the Qt thread.
class CastTraceSession final : public CastTrace {
 public:
  static std::shared_ptr<CastTraceSession> create(std::weak_ptr<DiagnosticsPort> port, bool sending);
  ~CastTraceSession() override;
  [[nodiscard]] bool active() const noexcept override;
  void add(CastMetric key, std::uint64_t value = 1) noexcept override;
  void peak(CastMetric key, std::uint64_t value) noexcept override;
  void last(CastMetric key, std::uint64_t value) noexcept override;
  void batch(std::initializer_list<CastPoint> points) noexcept override;

  void seal() noexcept override;
  void tick();
  void close();
  // Pull from the local host process only, never a network peer.
  void ready(const QJsonValue& capability);
  [[nodiscard]] QJsonObject request(const QString& session, bool pipe_available);
  void receive(const QString& session, const QJsonObject& response);

 private:
  friend struct CastTraceTestAccess;
  using Clock = std::uint64_t (*)() noexcept;
  CastTraceSession(std::weak_ptr<DiagnosticsPort>, std::shared_ptr<const DiagnosticsPort::DetailRevision>,
                   bool sending, Clock wall_us, Clock monotonic_us);
  void publish(bool closing);
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot

#pragma once

#include "ports/diagnostics_port.hpp"
#include <QFile>
#include <QMutex>
#include <string>

namespace hdrshot {

// Shared Mac/Windows disk executor. Hosts supply only their log directory,
// build identity and platform; no screenshot or native window logic lives here.
class QtSessionDiagnosticsPort final : public DiagnosticsPort {
 public:
  explicit QtSessionDiagnosticsPort(std::string directory);
  [[nodiscard]] Result<DiagnosticReceipt, Error> start(
      const std::string& build, const std::string& platform);
  [[nodiscard]] Result<DiagnosticReceipt, Error> record(
      const DiagnosticEvent& event) override;
  [[nodiscard]] std::string exact_path() const;
  [[nodiscard]] std::shared_ptr<const DetailRevision> detail_revision() const noexcept override {
    return detail_revision_;
  }
  void set_detailed_logging(bool enabled) override;
  [[nodiscard]] bool detailed_logging() const override;

 private:
  friend struct CastTraceTestAccess;
  Result<DiagnosticReceipt, Error> append(const QByteArray& line);
  Result<DiagnosticReceipt, Error> append_cast(QByteArray line, QMutexLocker<QMutex>& lock);
  const char* write_line(const QByteArray& line);
  std::string directory_;
  std::unique_ptr<QFile> file_{std::make_unique<QFile>()};
  std::string file_name_;
  // Only a cast flush releases mutex_ while it owns the file. A simultaneous
  // mode marker or lifecycle message follows it in FIFO order without I/O.
  bool cast_writing_{};
  QByteArray deferred_;
  std::uint64_t deferred_count_{}, lost_{};
  std::uint64_t sequence_{};
  bool detailed_{};
  const std::shared_ptr<DetailRevision> detail_revision_{std::make_shared<DetailRevision>(0)};
  mutable QMutex mutex_;
};

}  // namespace hdrshot

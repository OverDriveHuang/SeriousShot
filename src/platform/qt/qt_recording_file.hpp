#pragma once

#include "ports/recording_port.hpp"

#include <QString>
#include <QTemporaryDir>

namespace hdrshot {

// Retains a verified MP4 if publication fails. Unverified files are discarded.
class QtRecordingFile {
 public:
  [[nodiscard]] Result<QString, Error> prepare(
      FileStorePort& store, const std::string& output_directory);
  [[nodiscard]] QString prepare_trimmed_path();
#if defined(_WIN32) || defined(__APPLE__)
  // Best effort, limited to the most recent path in an active attempt.
  void discard_trimmed(const QString& path);
#endif
  [[nodiscard]] std::string retain(const QString& verified_path);
  [[nodiscard]] Result<std::string, RecordingFailure> publish(const QString& verified_path);

 private:
  std::unique_ptr<QTemporaryDir> pending_;
  QString output_directory_;
  QString basename_;
  unsigned trim_sequence_{};
};

}  // namespace hdrshot

#include "platform/qt/qt_recording_file.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <QDebug>
#include <windows.h>
#elif defined(__APPLE__)
#include <QDebug>
#include <cerrno>
#include <cstdio>
#else
#error QtRecordingFile requires an exclusive native rename
#endif

namespace hdrshot {

Result<QString, Error> QtRecordingFile::prepare(
    FileStorePort& store, const std::string& output_directory) {
  const auto prepared = store.prepare_directory(output_directory);
  if (!prepared) return Result<QString, Error>::failure(prepared.error());
  output_directory_ = QDir(QString::fromStdString(output_directory)).absolutePath();
  const QDir folder(output_directory_);
  pending_ = std::make_unique<QTemporaryDir>(folder.filePath(QStringLiteral(".recording-XXXXXX")));
  if (!pending_->isValid()) {
    return Result<QString, Error>::failure({ErrorCode::path_not_writable, "QtRecordingFile",
        Retryability::after_user_action, {{"detail", pending_->errorString().toStdString()}}});
  }
  basename_ = QStringLiteral("SeriousShot ") + QDateTime::currentDateTime().toString(
      QStringLiteral("yyyy-MM-dd HH-mm-ss"));
  return Result<QString, Error>::success(pending_->filePath(QStringLiteral("pending.mp4")));
}

QString QtRecordingFile::prepare_trimmed_path() {
  return pending_->filePath(QStringLiteral("trimmed-%1.mp4").arg(++trim_sequence_));
}

#if defined(_WIN32) || defined(__APPLE__)
void QtRecordingFile::discard_trimmed(const QString& path) {
  if (!pending_ || !pending_->isValid() || !pending_->autoRemove() || !trim_sequence_ ||
      path != pending_->filePath(QStringLiteral("trimmed-%1.mp4").arg(trim_sequence_)))
    return;
  QFile movie(path);
  if (!movie.remove())
    qWarning() << "QtRecordingFile: deferred obsolete movie cleanup" << movie.error();
}
#endif

std::string QtRecordingFile::retain(const QString& verified_path) {
  QDir directory(pending_->path());
  for (const auto& name : directory.entryList(QDir::Files | QDir::Hidden)) {
    if (directory.filePath(name) != verified_path) directory.remove(name);
  }
  pending_->setAutoRemove(false);
  return verified_path.toStdString();
}

Result<std::string, RecordingFailure> QtRecordingFile::publish(const QString& verified_path) {
  const QDir folder(output_directory_);
  int native_error = 0;
  for (int index = 0; index < 10000; ++index) {
    const auto suffix = index == 0 ? QString{} : QStringLiteral(" (%1)").arg(index + 1);
    const auto target = folder.filePath(basename_ + suffix + QStringLiteral(".mp4"));
#ifdef _WIN32
    const auto from = QDir::toNativeSeparators(verified_path).toStdWString();
    const auto to = QDir::toNativeSeparators(target).toStdWString();
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
      return Result<std::string, RecordingFailure>::success(target.toStdString());
    native_error = static_cast<int>(GetLastError());
    if (native_error != ERROR_ALREADY_EXISTS && native_error != ERROR_FILE_EXISTS) break;
#else
    if (renamex_np(QFile::encodeName(verified_path).constData(),
                   QFile::encodeName(target).constData(), RENAME_EXCL) == 0)
      return Result<std::string, RecordingFailure>::success(target.toStdString());
    native_error = errno;
    if (native_error != EEXIST) break;
#endif
  }
  return Result<std::string, RecordingFailure>::failure({
      {ErrorCode::path_not_writable, "QtRecordingFile", Retryability::after_user_action,
       {{"operation", "publish"}, {"native_error", std::to_string(native_error)}}},
      retain(verified_path)});
}

}  // namespace hdrshot

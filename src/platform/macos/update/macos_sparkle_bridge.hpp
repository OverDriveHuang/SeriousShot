#pragma once

#include "core/error.hpp"

#include <QFile>
#include <QTcpServer>
#include <chrono>
#include <optional>

namespace hdrshot::update {

// One instance per user-confirmed update. The archive is inaccessible until
// the updater has accepted this exact appcast and authorized the local GET.
class MacSparkleBridge final : public QObject {
public:
  ~MacSparkleBridge() override;
  std::optional<Error> open(const QString &path, quint64 size, const QByteArray &feed,
                            std::chrono::milliseconds lifetime = std::chrono::seconds(90));
  QByteArray feed_url() const;
  QByteArray archive_url() const;
  bool allow_archive();
  bool delivered() const { return stage_ == Stage::delivered; }
  void stop();

private:
  enum class Stage { idle, feed, waiting, archive, sending, delivered, closed };
  void accept();
  void serve(QTcpSocket *socket, const QByteArray &request);
  void pump(QTcpSocket *socket);

  QTcpServer server_;
  QFile file_;
  QByteArray authority_, prefix_, feed_;
  qint64 remaining_{};
  int connections_{};
  Stage stage_{Stage::idle};
};

} // namespace hdrshot::update

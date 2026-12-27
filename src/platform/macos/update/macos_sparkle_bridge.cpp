#include "platform/macos/update/macos_sparkle_bridge.hpp"
#include "platform/qt/update/update_storage.hpp"

#include <QDir>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hdrshot::update {
namespace {
constexpr int max_connections = 8;
constexpr int max_header = 8192;
constexpr qint64 chunk = 128 * 1024;

// Compare the wire target without URL decoding, normalization or path lookup.
// Exactly one request, a direct Host and no body or proxy metadata.
bool valid_get(const QByteArray &request, const QByteArray &target, const QByteArray &authority) {
  if (!request.startsWith("GET " + target + " HTTP/1.1\r\n") ||
      request.indexOf("\r\n\r\n") != request.size() - 4)
    return false;
  bool host = false;
  auto lines = request.chopped(2).split('\n');
  lines.removeFirst();
  lines.removeLast();
  for (auto &line : lines) {
    if (!line.endsWith('\r'))
      return false;
    line.chop(1);
    for (char c : line)
      if ((static_cast<unsigned char>(c) < 32 && c != '\t') || c == 127)
        return false;
    const auto colon = line.indexOf(':');
    if (colon <= 0)
      return false;
    const auto name = line.left(colon).toLower();
    for (char c : name)
      if (c != '-' && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9'))
        return false;
    if (name == "host") {
      if (host || line.mid(colon + 1).trimmed() != authority)
        return false;
      host = true;
    } else if (name == "origin" || name == "range" || name == "content-length" ||
               name == "transfer-encoding" || name == "upgrade" || name == "expect" ||
               name == "via" || name == "forwarded" || name.startsWith("proxy-") ||
               name.startsWith("x-forwarded-")) {
      return false;
    }
  }
  return host;
}

QByteArray response(const char *type, qint64 size) {
  return QByteArray("HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\nContent-Type: ") +
         type + "\r\nContent-Length: " + QByteArray::number(size) + "\r\n\r\n";
}
} // namespace

MacSparkleBridge::~MacSparkleBridge() { stop(); }

std::optional<Error> MacSparkleBridge::open(const QString &path, quint64 size,
                                            const QByteArray &feed,
                                            std::chrono::milliseconds lifetime) {
  if (stage_ != Stage::idle || feed.isEmpty() || feed.size() > 16384)
    return failure("mac_sparkle_invalid");
  if (!QDir::isAbsolutePath(path) || path.contains(QChar::Null) || !size || size > 1073741824)
    return failure("mac_sparkle_archive");

  // Pin the verified file by descriptor. Never reopen a pathname from a request.
  const int fd = ::open(QFile::encodeName(path), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return failure("mac_sparkle_archive");
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != qint64(size) ||
      !file_.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
    ::close(fd);
    return failure("mac_sparkle_archive");
  }

  server_.setProxy(QNetworkProxy::NoProxy);
  server_.setMaxPendingConnections(max_connections);
  server_.setListenBacklogSize(max_connections);
  if (!server_.listen(QHostAddress::LocalHost, 0)) {
    stop();
    return failure("mac_sparkle_bridge");
  }
  authority_ = "127.0.0.1:" + QByteArray::number(server_.serverPort());
  prefix_ = "/" + QUuid::createUuid().toByteArray(QUuid::Id128) + "/";
  feed_ = feed;
  remaining_ = st.st_size;
  stage_ = Stage::feed;
  connect(&server_, &QTcpServer::newConnection, this, &MacSparkleBridge::accept);
  QTimer::singleShot(lifetime, this, [this] { stop(); });
  return {};
}

QByteArray MacSparkleBridge::feed_url() const { return "http://" + authority_ + prefix_ + "feed.xml"; }
QByteArray MacSparkleBridge::archive_url() const { return "http://" + authority_ + prefix_ + "Release.dmg"; }

bool MacSparkleBridge::allow_archive() {
  if (stage_ != Stage::waiting || !server_.isListening())
    return false;
  stage_ = Stage::archive;
  return true;
}

void MacSparkleBridge::stop() {
  if (stage_ != Stage::delivered)
    stage_ = Stage::closed;
  server_.close();
  for (auto *socket : server_.findChildren<QTcpSocket *>())
    socket->abort();
  file_.close();
}

void MacSparkleBridge::accept() {
  auto *socket = server_.nextPendingConnection();
  if (!socket)
    return;
  connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
  if (++connections_ == max_connections)
    server_.close();
  if (socket->peerAddress() != QHostAddress::LocalHost) {
    socket->abort();
    return;
  }
  socket->setReadBufferSize(max_header + 1);
  auto *deadline = new QTimer(socket);
  deadline->setSingleShot(true);
  connect(deadline, &QTimer::timeout, socket, &QTcpSocket::abort);
  deadline->start(std::chrono::seconds(5));
  connect(socket, &QTcpSocket::readyRead, this, [this, socket, deadline] {
    if (socket->bytesAvailable() > max_header) {
      socket->abort();
      return;
    }
    const auto request = socket->peek(max_header);
    if (!request.contains("\r\n\r\n"))
      return;
    deadline->stop();
    socket->disconnect(this);
    serve(socket, request);
  });
}

void MacSparkleBridge::serve(QTcpSocket *socket, const QByteArray &request) {
  if (stage_ == Stage::feed && valid_get(request, prefix_ + "feed.xml", authority_)) {
    stage_ = Stage::waiting;
    socket->write(response("application/xml", feed_.size()) + feed_);
    socket->disconnectFromHost();
    return;
  }
  if (stage_ != Stage::archive || !valid_get(request, prefix_ + "Release.dmg", authority_)) {
    socket->abort();
    return;
  }
  stage_ = Stage::sending;
  server_.close();
  socket->write(response("application/octet-stream", remaining_));
  connect(socket, &QTcpSocket::bytesWritten, this, [this, socket] { pump(socket); });
  pump(socket);
}

void MacSparkleBridge::pump(QTcpSocket *socket) {
  if (stage_ != Stage::sending)
    return;
  if (remaining_ && socket->bytesToWrite() < chunk) {
    const auto bytes = file_.read(qMin(chunk, remaining_));
    if (bytes.isEmpty() || socket->write(bytes) != bytes.size()) {
      stop();
      return;
    }
    remaining_ -= bytes.size();
  }
  if (!remaining_ && !socket->bytesToWrite()) {
    stage_ = Stage::delivered;
    file_.close();
    socket->disconnectFromHost();
  }
}

} // namespace hdrshot::update

#include "platform/qt/update/update_catalog_format.hpp"
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QtEndian>
#include <cstdio>
#include <sodium.h>

namespace {
using namespace hdrshot::update;

int reject(const char *reason) {
  std::fprintf(stderr, "%s\n", reason);
  return 2;
}

QByteArray read_bounded(const QString &path, qint64 limit) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly) || file.size() > limit)
    return {};
  const auto data = file.read(limit + 1);
  return file.error() == QFileDevice::NoError && data.size() <= limit ? data : QByteArray{};
}

QByteArray public_key(const QString &path) {
  const auto text = read_bounded(path, 4096).trimmed();
  const auto key = QByteArray::fromHex(text);
  return key.size() == crypto_sign_PUBLICKEYBYTES && key.toHex() == text.toLower() ? key
                                                                                   : QByteArray{};
}

bool write_new(const QString &path, const QByteArray &data) {
  QFile file(path);
  return !data.isEmpty() && file.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
         file.write(data) == data.size() && file.flush();
}

QByteArray sign_bytes(const QByteArray &data, const QByteArray &secret) {
  QByteArray signature(crypto_sign_BYTES, 0);
  if (data.isEmpty() || secret.size() != crypto_sign_SECRETKEYBYTES ||
      crypto_sign_detached(reinterpret_cast<unsigned char *>(signature.data()), nullptr,
                           reinterpret_cast<const unsigned char *>(data.constData()),
                           static_cast<unsigned long long>(data.size()),
                           reinterpret_cast<const unsigned char *>(secret.constData())) != 0)
    return {};
  return signature.toBase64();
}

bool full_disk_image(const QByteArray &bytes) {
  // Only sign our single-file UDIF format, never an arbitrary byte stream,
  // catalog message or user-supplied feed. Bundle validation is a separate gate.
  constexpr qsizetype trailer_size = 512;
  if (bytes.size() <= trailer_size || bytes.startsWith("SeriousShot.UpdateCatalog.") ||
      bytes.startsWith("<?xml"))
    return false;
  const auto body_size = static_cast<quint64>(bytes.size() - trailer_size);
  const auto trailer = bytes.constData() + body_size;
  const auto data_size = qFromBigEndian<quint64>(trailer + 32);
  const auto plist_offset = qFromBigEndian<quint64>(trailer + 216);
  const auto plist_size = qFromBigEndian<quint64>(trailer + 224);
  return QByteArrayView(trailer, 4) == "koly" && qFromBigEndian<quint32>(trailer + 4) == 4 &&
         qFromBigEndian<quint32>(trailer + 8) == trailer_size && data_size > 0 &&
         data_size <= plist_offset && plist_offset < body_size && plist_size > 0 &&
         plist_size <= body_size - plist_offset;
}

int sparkle(const QStringList &args, bool signing) {
  auto target = QJsonDocument::fromJson(read_bounded(args[2], 256 * 1024)).object();
  auto parsed = catalog_format::parse_target(target, {});
  if (!parsed || QFileInfo(args[3]).fileName() != target["asset_name"].toString())
    return reject("Supply one v1 macOS target and the matching final DMG filename.");
  auto &candidate = parsed.value();
  if (!signing) {
    const auto key = public_key(args[4]);
    if (!verify_sparkle_archive(args[3], candidate, key))
      return reject("The DMG, target or Sparkle signatures do not match the public key.");
    if (args.size() == 6 && !write_new(args[5], signed_sparkle_feed(candidate, key)))
      return reject("Choose a new writable file for the verified XML.");
    return 0;
  }

  // A v1 release target has fourteen required fields. Reject pre-signed or
  // extended input to keep untrusted metadata out of the output.
  if (target.size() != 14 || !candidate.sparkle_ed_signature.empty())
    return reject("Supply the original unsigned v1 release target.");
  const auto bytes = catalog_format::archive_bytes(args[3], candidate);
  if (!full_disk_image(bytes))
    return reject("Supply a complete macOS arm64 DMG matching the target URL, size and SHA-256.");
  auto secret = read_bounded(args[4], crypto_sign_SECRETKEYBYTES);
  const auto wipe =
      qScopeGuard([&] { sodium_memzero(secret.data(), static_cast<size_t>(secret.size())); });
  candidate.sparkle_ed_signature = sign_bytes(bytes, secret).toStdString();
  const auto body = catalog_format::sparkle_body(candidate);
  candidate.sparkle_feed_signature = sign_bytes(body, secret).toStdString();
  if (candidate.sparkle_feed_signature.empty())
    return reject("Sparkle signing failed. Check the final target and secret key.");
  target["sparkle_ed_signature"] = QString::fromStdString(candidate.sparkle_ed_signature);
  target["sparkle_feed_signature"] = QString::fromStdString(candidate.sparkle_feed_signature);
  if (!write_new(args[5], QJsonDocument(target).toJson()))
    return reject("Choose a new writable file for the signed target.");
  return 0;
}

int sign_catalog(const QStringList &args) {
  const auto payload = read_bounded(args[2], 256 * 1024);
  if (QJsonDocument::fromJson(payload).object()["product"] != "SeriousShot")
    return reject("Supply a SeriousShot catalog payload.");
  auto secret = read_bounded(args[3], crypto_sign_SECRETKEYBYTES);
  const auto wipe =
      qScopeGuard([&] { sodium_memzero(secret.data(), static_cast<size_t>(secret.size())); });
  const auto signature = sign_bytes(QByteArray("SeriousShot.UpdateCatalog.v1") + payload, secret);
  if (signature.isEmpty())
    return reject("Catalog signing failed. Check the secret key.");
  const auto bytes =
      QJsonDocument(QJsonObject{{"schema_version", 1},
                                {"key_id", args[4]},
                                {"payload_base64", QString::fromLatin1(payload.toBase64())},
                                {"signature_base64", QString::fromLatin1(signature)}})
          .toJson(QJsonDocument::Indented);
  return write_new(args[5], bytes) ? 0
                                   : reject("Choose a new writable file for the signed catalog.");
}
} // namespace

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  const auto args = app.arguments();
  if (sodium_init() < 0)
    return 1;
  if (args.size() == 6 && args[1] == "sign-sparkle")
    return sparkle(args, true);
  if ((args.size() == 5 || args.size() == 6) && args[1] == "verify-sparkle")
    return sparkle(args, false);
  if (args.size() == 6 && args[1] == "sign")
    return sign_catalog(args);
  if (args.size() == 6 && args[1] == "verify") {
    hdrshot::update::Trust trust{
        public_key(args[3]), args[4], args[5],
        QUrl("https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/" +
             args[5] + ".json"),
        args[5] == "testing"};
    const auto valid = hdrshot::update::verify_catalog(read_bounded(args[2], 512 * 1024), trust);
    if (!valid)
      return 3;
    std::printf("signature/schema verified; %zu targets; local verification only\n",
                valid.value().targets.size());
    return 0;
  }
  if (args.size() == 3 && args[1] == "generate-test-key") {
    QByteArray pk(crypto_sign_PUBLICKEYBYTES, 0), sk(crypto_sign_SECRETKEYBYTES, 0);
    const auto wipe =
        qScopeGuard([&] { sodium_memzero(sk.data(), static_cast<size_t>(sk.size())); });
    if (crypto_sign_keypair(reinterpret_cast<unsigned char *>(pk.data()),
                            reinterpret_cast<unsigned char *>(sk.data())) != 0)
      return 2;
    QFile secret(args[2] + ".secret");
    if (!secret.open(QIODevice::WriteOnly | QIODevice::NewOnly,
                     QFile::ReadOwner | QFile::WriteOwner))
      return 3;
    if (secret.write(sk) != sk.size() || !secret.flush())
      return 4;
    secret.close();
    if (!write_new(args[2] + ".public", pk.toHex()))
      return 5;
    std::printf("Isolated testing key created. Never trust this key in a stable build.\n");
    return 0;
  }
  const bool help = args.size() == 2 && args[1] == "--help";
  std::fprintf(help ? stdout : stderr,
               "generate-test-key PREFIX\n"
               "sign PAYLOAD_JSON SECRET_KEY KEY_ID OUTPUT_JSON\n"
               "verify ENVELOPE_JSON PUBLIC_KEY KEY_ID CHANNEL\n"
               "sign-sparkle TARGET_JSON DMG SECRET_KEY OUTPUT_JSON\n"
               "verify-sparkle SIGNED_TARGET_JSON DMG PUBLIC_KEY [FEED_XML]\n"
               "Use a single macOS v1 target and the matching final DMG. Outputs must be new.\n");
  return help ? 0 : 2;
}

#include "platform/qt/update/update_catalog.hpp"
#include "platform/qt/update/macos_update_identity.hpp"
#include "platform/qt/update/update_catalog_format.hpp"
#include "platform/qt/update/update_storage.hpp"
#include <QCryptographicHash>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <sodium.h>
#ifndef HDRSHOT_UPDATE_PUBLIC_KEY
#define HDRSHOT_UPDATE_PUBLIC_KEY ""
#endif
#ifndef HDRSHOT_UPDATE_KEY_ID
#define HDRSHOT_UPDATE_KEY_ID ""
#endif
#ifndef HDRSHOT_UPDATE_CATALOG
#define HDRSHOT_UPDATE_CATALOG                                                                     \
  "https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/stable.json"
#endif
#ifndef HDRSHOT_UPDATE_CHANNEL
#define HDRSHOT_UPDATE_CHANNEL "stable"
#endif
#ifndef HDRSHOT_UPDATE_TESTING
#define HDRSHOT_UPDATE_TESTING 0
#endif
namespace hdrshot::update {
Trust compiled_trust() {
  return {QByteArray::fromHex(HDRSHOT_UPDATE_PUBLIC_KEY), HDRSHOT_UPDATE_KEY_ID,
          HDRSHOT_UPDATE_CHANNEL, QUrl(HDRSHOT_UPDATE_CATALOG), HDRSHOT_UPDATE_TESTING != 0};
}
bool Trust::configured() const {
  const auto expected =
      QString("https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/") +
      channel + ".json";
  return public_key.size() == crypto_sign_PUBLICKEYBYTES && !key_id.isEmpty() &&
         (channel == "stable" || testing) && catalog.toString() == expected;
}
bool allowed_url(const QUrl &url, bool catalog) {
  if (url.scheme() != "https" || !url.userInfo().isEmpty() || url.port(443) != 443)
    return false;
  const auto host = url.host().toLower();
  if (catalog)
    return host == "raw.githubusercontent.com" &&
           url.path().startsWith("/OverDriveHuang/SeriousShot/");
  return host == "github.com" || host == "api.github.com" ||
         host == "release-assets.githubusercontent.com" || host == "objects.githubusercontent.com";
}
static std::optional<std::uint64_t> number(const QJsonValue &value) {
  if (!value.isDouble())
    return {};
  const auto n = value.toDouble(-1);
  if (n < 0 || n > 9007199254740991.0 || n != static_cast<double>(static_cast<std::uint64_t>(n)))
    return {};
  return static_cast<std::uint64_t>(n);
}
static QByteArray signature_bytes(const std::string &text) {
  const auto encoded = QByteArray::fromStdString(text);
  const auto decoded =
      QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
  if (!decoded || decoded.decoded.size() != crypto_sign_BYTES ||
      decoded.decoded.toBase64() != encoded)
    return {};
  return decoded.decoded;
}

static bool verify_signature(const QByteArray &data, const QByteArray &signature,
                             const QByteArray &public_key) {
  return !data.isEmpty() && signature.size() == crypto_sign_BYTES &&
         public_key.size() == crypto_sign_PUBLICKEYBYTES && sodium_init() >= 0 &&
         crypto_sign_verify_detached(
             reinterpret_cast<const unsigned char *>(signature.constData()),
             reinterpret_cast<const unsigned char *>(data.constData()),
             static_cast<unsigned long long>(data.size()),
             reinterpret_cast<const unsigned char *>(public_key.constData())) == 0;
}

Result<Candidate, Error> catalog_format::parse_target(const QJsonObject &t,
                                                      const QString &channel) {
  using R = Result<Candidate, Error>;
  Candidate c;
  auto version = Version::parse(t["version"].toString().toStdString());
  auto os = Version::parse(t["minimum_os"].toString().toStdString());
  auto size = number(t["asset_size"]), rid = number(t["release_id"]), aid = number(t["asset_id"]);
  if (!version || !os || !size || !rid || !aid || !t["draft"].isBool() || !t["prerelease"].isBool())
    return R::failure(failure("candidate_fields"));
  c.version = version.value();
  c.minimum_os = os.value();
  c.channel = channel.toStdString();
  c.platform = t["platform"].toString().toStdString();
  c.architecture = t["architecture"].toString().toStdString();
  c.sha256 = t["sha256"].toString().toStdString();
  c.asset_url = t["asset_url"].toString().toStdString();
  c.asset_name = t["asset_name"].toString().toStdString();
  c.release_tag = t["release_tag"].toString().toStdString();
  c.asset_size = *size;
  c.release_id = *rid;
  c.asset_id = *aid;
  c.draft = t["draft"].toBool();
  c.prerelease = t["prerelease"].toBool();
  c.installer_protocol = t["installer_protocol"].toInt(-1);
  const auto url = QUrl(QString::fromStdString(c.asset_url));
  const auto expected = "/OverDriveHuang/SeriousShot/releases/download/" +
                        QString::fromStdString(c.release_tag) + "/" +
                        QString::fromStdString(c.asset_name);
  if (!allowed_url(url) || url.host() != "github.com" || url.path() != expected ||
      !url.query().isEmpty() || !url.fragment().isEmpty())
    return R::failure(failure("asset_source"));
  if (t.contains("sparkle_ed_signature") || t.contains("sparkle_feed_signature")) {
    c.sparkle_ed_signature = t["sparkle_ed_signature"].toString().toStdString();
    c.sparkle_feed_signature = t["sparkle_feed_signature"].toString().toStdString();
    if (c.platform != "macos" || signature_bytes(c.sparkle_ed_signature).isEmpty() ||
        signature_bytes(c.sparkle_feed_signature).isEmpty())
      return R::failure(failure("sparkle_signature_fields"));
  }
  return R::success(std::move(c));
}

static bool sparkle_target(const Candidate &c) {
  const auto name = QString::fromStdString(c.asset_name);
  if (c.platform != "macos" || c.architecture != "arm64" || name.size() <= 4 ||
      !name.endsWith(".dmg") || name != name.trimmed() || name.contains('/') ||
      name.contains('\\') || name.contains('\r') || name.contains('\n') ||
      name.contains(QChar::Null))
    return false;
  const auto expected = "https://github.com/OverDriveHuang/SeriousShot/releases/download/" +
                        c.release_tag + "/" + QUrl::toPercentEncoding(name).toStdString();
  const auto selected = select({c}, Identity{{}, c.minimum_os, c.channel, "macos", "arm64", {}});
  return expected == c.asset_url && selected && selected.value().has_value();
}

QByteArray catalog_format::sparkle_body(const Candidate &c) {
  if (!sparkle_target(c) || signature_bytes(c.sparkle_ed_signature).isEmpty())
    return {};
  // This is a wire format. Keep the exact UTF-8 bytes stable for existing releases.
  // All variable fields are fixed identifiers, decimal numbers, hex or canonical Base64.
  const auto version = QByteArray::fromStdString(c.version.text());
  return QByteArray("<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                    "<rss version=\"2.0\" "
                    "xmlns:sparkle=\"http://www.andymatuschak.org/xml-namespaces/sparkle\">"
                    "<channel><title>SeriousShot</title><sparkle:bundleIdentifier>") +
         macos_update_bundle_id + "</sparkle:bundleIdentifier><item><title>SeriousShot " + version +
         "</title><guid isPermaLink=\"false\">" + QByteArray::number(c.release_id) + "-" +
         QByteArray::number(c.asset_id) + "-" + QByteArray::fromStdString(c.sha256) +
         "</guid><sparkle:version>" + version + "</sparkle:version><sparkle:shortVersionString>" +
         version + "</sparkle:shortVersionString><sparkle:minimumSystemVersion>" +
         QByteArray::fromStdString(c.minimum_os.text()) +
         "</sparkle:minimumSystemVersion><enclosure url=\"Release.dmg\" length=\"" +
         QByteArray::number(c.asset_size) +
         "\" type=\"application/octet-stream\" sparkle:edSignature=\"" +
         QByteArray::fromStdString(c.sparkle_ed_signature) + "\"/></item></channel></rss>";
}

QByteArray signed_sparkle_feed(const Candidate &c, const QByteArray &public_key) {
  const auto body = catalog_format::sparkle_body(c);
  if (!verify_signature(body, signature_bytes(c.sparkle_feed_signature), public_key))
    return {};
  return body + "<!-- sparkle-signatures:\nedSignature: " +
         QByteArray::fromStdString(c.sparkle_feed_signature) +
         "\nlength: " + QByteArray::number(body.size()) + "\n-->\n";
}

QByteArray catalog_format::archive_bytes(const QString &path, const Candidate &c) {
  QFile file(path);
  const QFileInfo info(file);
  if (!sparkle_target(c) || !info.isFile() || info.isSymLink() || !file.open(QIODevice::ReadOnly) ||
      file.size() != static_cast<qint64>(c.asset_size))
    return {};
  // Ed25519 needs the message in one piece. Snapshot at most the validated
  // catalog length so the hash and signature bind exactly the same bytes.
  const auto bytes = file.read(static_cast<qint64>(c.asset_size));
  if (bytes.size() != static_cast<qsizetype>(c.asset_size) || !file.atEnd() ||
      file.error() != QFileDevice::NoError ||
      QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex().toStdString() != c.sha256)
    return {};
  return bytes;
}

Result<bool, Error> verify_sparkle_archive(const QString &path, const Candidate &c,
                                           const QByteArray &public_key) {
  using R = Result<bool, Error>;
  if (signed_sparkle_feed(c, public_key).isEmpty())
    return R::failure(failure("sparkle_feed_signature"));
  const auto bytes = catalog_format::archive_bytes(path, c);
  if (bytes.isEmpty())
    return R::failure(failure("sparkle_archive_integrity"));
  if (!verify_signature(bytes, signature_bytes(c.sparkle_ed_signature), public_key))
    return R::failure(failure("sparkle_archive_signature"));
  return R::success(true);
}
Result<Catalog, Error> verify_catalog(const QByteArray &bytes, const Trust &trust) {
  using R = Result<Catalog, Error>;
  if (!trust.configured())
    return R::failure(translated_failure(
        "正式更新签名源尚未配置",
        QT_TRID_NOOP("update.detail.signed_source_missing")));
  if (bytes.size() > 512 * 1024)
    return R::failure(failure("catalog_size"));
  QJsonParseError parse;
  auto doc = QJsonDocument::fromJson(bytes, &parse);
  if (parse.error != QJsonParseError::NoError || !doc.isObject())
    return R::failure(failure("catalog_json"));
  const auto envelope = doc.object();
  if (envelope["schema_version"] != 1 || envelope["key_id"] != trust.key_id)
    return R::failure(failure("catalog_schema_key"));
  const auto payloadResult = QByteArray::fromBase64Encoding(
      envelope["payload_base64"].toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
  const auto signatureResult = QByteArray::fromBase64Encoding(
      envelope["signature_base64"].toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
  if (!payloadResult || !signatureResult || payloadResult.decoded.size() > 256 * 1024 ||
      signatureResult.decoded.size() != crypto_sign_BYTES)
    return R::failure(failure("catalog_envelope"));
  const auto signed_bytes = QByteArray("SeriousShot.UpdateCatalog.v1") + payloadResult.decoded;
  if (!verify_signature(signed_bytes, signatureResult.decoded, trust.public_key))
    return R::failure(failure("catalog_signature"));
  doc = QJsonDocument::fromJson(payloadResult.decoded, &parse);
  if (parse.error != QJsonParseError::NoError || !doc.isObject())
    return R::failure(failure("catalog_payload"));
  const auto o = doc.object();
  auto rev = number(o["revision"]);
  if (o["product"] != "SeriousShot" || o["channel"] != trust.channel || !rev || *rev == 0 ||
      !o["targets"].isArray() || o["targets"].toArray().size() > 64)
    return R::failure(failure("catalog_contract"));
  Catalog catalog;
  catalog.revision = *rev;
  catalog.digest =
      QCryptographicHash::hash(payloadResult.decoded, QCryptographicHash::Sha256).toHex();
  for (const auto v : o["targets"].toArray()) {
    if (!v.isObject())
      return R::failure(failure("candidate_object"));
    auto parsed = catalog_format::parse_target(v.toObject(), trust.channel);
    if (!parsed)
      return R::failure(parsed.error());
    auto &c = parsed.value();
    if (!c.sparkle_feed_signature.empty() && signed_sparkle_feed(c, trust.public_key).isEmpty())
      return R::failure(failure("sparkle_feed_signature"));
    catalog.targets.push_back(std::move(c));
  }
  return R::success(catalog);
}
Result<bool, Error> verify_release(const QJsonObject &release, const Candidate &c) {
  using R = Result<bool, Error>;
  if (number(release["id"]) != c.release_id || !release["draft"].isBool() ||
      !release["prerelease"].isBool() || release["draft"].toBool() ||
      release["prerelease"].toBool() ||
      release["tag_name"].toString().toStdString() != c.release_tag ||
      release["url"].toString() !=
          QString("https://api.github.com/repos/OverDriveHuang/SeriousShot/releases/") +
              QString::number(c.release_id))
    return R::failure(translated_failure(
        "Release 不是匹配的正式发布",
        /*% "The release does not match the official update" */ QT_TRID_NOOP(
            "update.detail.release_mismatch")));
  for (const auto asset : release["assets"].toArray()) {
    const auto a = asset.toObject();
    if (number(a["id"]) != c.asset_id)
      continue;
    if (a["name"].toString().toStdString() != c.asset_name || number(a["size"]) != c.asset_size ||
        a["state"] != "uploaded" ||
        a["browser_download_url"].toString().toStdString() != c.asset_url)
      return R::failure(failure("release_asset_mismatch"));
    const auto digest = a["digest"].toString();
    if (!digest.isEmpty() && digest != "sha256:" + QString::fromStdString(c.sha256))
      return R::failure(failure("release_digest"));
    return R::success(true);
  }
  return R::failure(failure("release_asset_missing"));
}
} // namespace hdrshot::update

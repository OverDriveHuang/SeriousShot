#include "application/update_coordinator.hpp"
#include "platform/qt/update/macos_update_identity.hpp"
#include "platform/qt/update/update_catalog.hpp"
#include "platform/qt/update/update_catalog_format.hpp"
#include "platform/qt/update/update_package.hpp"
#include "platform/qt/update/application_paths.hpp"
#include "test_support.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <archive.h>
#include <archive_entry.h>
#include <sodium.h>
#undef HDRSHOT_CHECK
#define HDRSHOT_CHECK(...) ::hdrshot::test::check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__)
using namespace hdrshot;
using namespace hdrshot::update;
Candidate candidate() {
  Candidate c;
  c.channel = "stable";
  c.platform = "macos";
  c.architecture = "arm64";
  c.version = {0, 1, 5};
  c.minimum_os = {15, 5, 0};
  c.asset_size = 1;
  c.release_id = 123;
  c.asset_id = 456;
  c.release_tag = "v0.1.5";
  c.asset_name = "SeriousShot.dmg";
  c.asset_url = "https://github.com/OverDriveHuang/SeriousShot/releases/"
                "download/v0.1.5/SeriousShot.dmg";
  c.sha256 = QCryptographicHash::hash("x", QCryptographicHash::Sha256).toHex().toStdString();
  return c;
}
Identity identity() {
  Identity i;
  i.version = {0, 1, 4};
  i.os = {27, 0, 0};
  i.platform = "macos";
  i.architecture = "arm64";
  i.install = "test-only";
  return i;
}
struct Fake final : Effects {
  std::vector<std::function<void(Result<Checked, Error>)>> checks;
  std::vector<std::function<void()>> delays;
  std::function<void(Result<Receipt, Error>)> downloaded;
  std::function<void(bool)> question;
  Done installed, cancelled;
  std::function<void(std::uint64_t, std::uint64_t)> progress;
  bool hold_cancel{};
  bool busy_flag{}, operation_active{};
  std::optional<Error> prior_install;
  std::optional<Error> previous_install_error(const Candidate &) const override {return prior_install;}
  int downloads{}, questions{}, installs{};
  void check(const Identity &, std::function<void(Result<Checked, Error>)> d) override {
    checks.push_back(d);
  }
  void delay(unsigned, std::function<void()> d) override { delays.push_back(d); }
  void acquire_and_download(const Candidate &, std::function<void(std::uint64_t, std::uint64_t)> p,
                            std::function<void(Result<Receipt, Error>)> d) override {
    ++downloads;
    progress = std::move(p);
    downloaded = d;
  }
  void cancel_download(Done d) override {
    if (hold_cancel) cancelled=std::move(d);
    else d(Result<bool, Error>::success(true));
  }
  bool update_operation_active() const override { return operation_active; }
  bool busy() const override { return busy_flag; }
  void ask_install(const Candidate &, std::function<void(bool)> d) override {
    ++questions;
    question = d;
  }
  void install(const Candidate &, const Receipt &, Done d) override {
    ++installs;
    installed = d;
  }
  bool manual_install() const override { return true; }
  void checked() { checks.back()(Result<Checked, Error>::success({candidate()})); }
  void ready() { downloaded(Result<Receipt, Error>::success({candidate().key(), 1})); }
};
QByteArray test_signature(const QByteArray &message, const QByteArray &key) {
  QByteArray sig(crypto_sign_BYTES, 0);
  HDRSHOT_CHECK(crypto_sign_detached(reinterpret_cast<unsigned char *>(sig.data()), nullptr,
                                     reinterpret_cast<const unsigned char *>(message.constData()),
                                     static_cast<unsigned long long>(message.size()),
                                     reinterpret_cast<const unsigned char *>(key.constData())) ==
                0);
  return sig.toBase64();
}
QByteArray sign_payload(const QJsonObject &payload, const QByteArray &key) {
  const auto bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact),
             message = QByteArray("SeriousShot.UpdateCatalog.v1") + bytes;
  return QJsonDocument(
             QJsonObject{{"schema_version", 1},
                         {"key_id", "test"},
                         {"payload_base64", QString::fromLatin1(bytes.toBase64())},
                         {"signature_base64", QString::fromLatin1(test_signature(message, key))}})
      .toJson();
}
QJsonObject target(const Candidate &c) {
  return {{"version", QString::fromStdString(c.version.text())},
          {"minimum_os", QString::fromStdString(c.minimum_os.text())},
          {"platform", QString::fromStdString(c.platform)},
          {"architecture", QString::fromStdString(c.architecture)},
          {"asset_url", QString::fromStdString(c.asset_url)},
          {"asset_name", QString::fromStdString(c.asset_name)},
          {"sha256", QString::fromStdString(c.sha256)},
          {"release_tag", QString::fromStdString(c.release_tag)},
          {"asset_size", double(c.asset_size)},
          {"release_id", double(c.release_id)},
          {"asset_id", double(c.asset_id)},
          {"draft", false},
          {"prerelease", false},
          {"installer_protocol", 1}};
}
struct SparkleFixture {
  QByteArray pk = QByteArray(crypto_sign_PUBLICKEYBYTES, 0);
  QByteArray sk = QByteArray(crypto_sign_SECRETKEYBYTES, 0);
  Candidate mac = candidate();
  SparkleFixture() {
    HDRSHOT_CHECK(crypto_sign_keypair(reinterpret_cast<unsigned char *>(pk.data()),
                                      reinterpret_cast<unsigned char *>(sk.data())) == 0);
    mac.channel = "testing";
    mac.sparkle_ed_signature = test_signature("x", sk).toStdString();
    mac.sparkle_feed_signature =
        test_signature(catalog_format::sparkle_body(mac), sk).toStdString();
  }
  QJsonObject entry() const {
    auto item = target(mac);
    item["sparkle_ed_signature"] = QString::fromStdString(mac.sparkle_ed_signature);
    item["sparkle_feed_signature"] = QString::fromStdString(mac.sparkle_feed_signature);
    return item;
  }
  Result<Catalog, Error> verify(const QJsonArray &targets) const {
    Trust trust{pk, "test", "testing",
                QUrl("https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/"
                     "testing.json"),
                true};
    const auto bytes = sign_payload(
        {{"product", "SeriousShot"}, {"channel", "testing"}, {"revision", 1}, {"targets", targets}},
        sk);
    return verify_catalog(bytes, trust);
  }
};
void zip(const QString &path, const QList<QPair<QString, QByteArray>> &entries,
         bool symlink = false) {
  auto *w = archive_write_new();
  archive_write_set_format_zip(w);
#ifdef Q_OS_WIN
  HDRSHOT_CHECK(archive_write_open_filename_w(w, reinterpret_cast<const wchar_t *>(path.utf16())) ==
                ARCHIVE_OK);
#else
  HDRSHOT_CHECK(archive_write_open_filename(w, QFile::encodeName(path).constData()) == ARCHIVE_OK);
#endif
  for (const auto &f : entries) {
    auto *e = archive_entry_new();
    archive_entry_set_pathname(e, f.first.toUtf8().constData());
    archive_entry_set_size(e, f.second.size());
    archive_entry_set_filetype(e, symlink ? AE_IFLNK : AE_IFREG);
    archive_entry_set_perm(e, 0644);
    if (symlink)
      archive_entry_set_symlink(e, "../outside");
    HDRSHOT_CHECK(archive_write_header(w, e) == ARCHIVE_OK);
    if (!symlink)
      HDRSHOT_CHECK(archive_write_data(w, f.second.constData(),
                                       static_cast<size_t>(f.second.size())) == f.second.size());
    archive_entry_free(e);
  }
  archive_write_close(w);
  archive_write_free(w);
}
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  HDRSHOT_CHECK(sodium_init() >= 0);
  using hdrshot::test::run;
  return run({
      {"new successful round reprompts same package after Later", [] {
         Fake f; Coordinator c(identity(), f);
         c.trigger(100, true); f.checked(); f.ready(); f.question(false);
         c.trigger(101, false, true); f.checked(); f.ready();
         HDRSHOT_CHECK(f.questions == 2 && f.checks.size() == 2);
       }},
      {"unanswered question cannot block seven-day remote check", [] {
         Fake f; Coordinator c(identity(), f);
         c.trigger(100, true); f.checked(); f.ready();
         auto stale = f.question;
         c.tick(100 + 604800);
         HDRSHOT_CHECK(f.checks.size() == 2 && c.view().phase == Phase::checking);
         stale(true); HDRSHOT_CHECK(f.installs == 0);
       }},
      {"failed round cannot turn old package into an install prompt", [] {
         Fake f; Coordinator c(identity(), f);
         c.trigger(100, true); f.checked(); f.ready(); f.question(false);
         c.trigger(101, false, true);
         f.checks.back()(Result<Checked, Error>::failure(failure("offline")));
         c.tick(100 + 604800);
         HDRSHOT_CHECK(f.questions == 1 && c.view().phase == Phase::check_failed);
         c.install(); HDRSHOT_CHECK(f.installs == 0);
       }},
      {"schema one clients at 0.1.5 and 0.1.6 accept future and skipped versions", [] {
         QByteArray pk(32, 0), sk(64, 0);
         crypto_sign_keypair(reinterpret_cast<unsigned char *>(pk.data()), reinterpret_cast<unsigned char *>(sk.data()));
         Trust trust{pk, "test", "stable", QUrl("https://raw.githubusercontent.com/OverDriveHuang/SeriousShot/main/updates/stable.json"), false};
         for (const auto installed : {Version{0,1,5}, Version{0,1,6}}) {
           for (const auto future : {Version{0,1,7}, Version{0,1,8}}) {
             auto c = candidate(); c.version = future; c.release_tag = "v" + future.text();
             c.asset_url = "https://github.com/OverDriveHuang/SeriousShot/releases/download/" + c.release_tag + "/" + c.asset_name;
             const auto signed_catalog = sign_payload({{"product", "SeriousShot"}, {"channel", "stable"}, {"revision", 4}, {"targets", QJsonArray{target(c)}}}, sk);
             const auto verified = verify_catalog(signed_catalog, trust);
             HDRSHOT_CHECK(verified);
             auto i = identity(); i.version = installed;
             const auto selected = select(verified.value().targets, i);
             HDRSHOT_CHECK(selected && selected.value() && selected.value()->version == future && selected.value()->version > installed);
           }
         }
       }},
      {"same version different full metadata conflicts even with identical key", [] {
         auto a = candidate(), b = a; ++b.asset_id;
         HDRSHOT_CHECK(a.key() == b.key() && a != b);
         HDRSHOT_CHECK(!select({a,b}, identity()));
       }},
      {"rolled-back result survives cleanup and cannot cross owner or candidate",
       [] {
         QTemporaryDir tmp;auto c=candidate();Slot slot(tmp.path(),"install-a","stable");
         QJsonObject j{{"owner",slot.owner},{"channel",slot.channel},
           {"candidate",QString::fromStdString(c.key())},{"phase","rolled_back"},
           {"old_manifest",QJsonObject{{"version","0.1.4"}}},{"failure_reason","replace_move"},
           {"failure_context",QJsonObject{{"native_error","3"}}}};
         HDRSHOT_CHECK(slot.finish_install_result(j));
         HDRSHOT_CHECK(cleanup_managed(tmp.path()));
         auto result=read_json(install_result_path(tmp.path(),slot.owner,slot.channel));HDRSHOT_CHECK(result);
         auto error=install_result_error(result.value(),slot.owner,slot.channel,c);
         HDRSHOT_CHECK(error && error->safe_context.at("reason").find("0.1.4")!=std::string::npos);
         HDRSHOT_CHECK(error->safe_context.at("native_error")=="3");
         HDRSHOT_CHECK(!install_result_error(result.value(),"install-b",slot.channel,c));
         auto other=c;other.sha256=std::string(64,'0');
         HDRSHOT_CHECK(!install_result_error(result.value(),slot.owner,slot.channel,other));
         j["phase"]="complete";j["candidate"]=QString::fromStdString(other.key());
         HDRSHOT_CHECK(slot.finish_install_result(j) && QFileInfo::exists(install_result_path(tmp.path(),slot.owner,slot.channel)));
         j["candidate"]=QString::fromStdString(c.key());
         HDRSHOT_CHECK(slot.finish_install_result(j) && !QFileInfo::exists(install_result_path(tmp.path(),slot.owner,slot.channel)));
       }},
      {"rollback explanation survives fresh remote checks", [] {
         Fake f; f.prior_install=failure("更新失败，已恢复 0.1.4。无法替换应用文件");
         Coordinator c(identity(),f); c.trigger(100,true); f.checked(); f.ready();
         HDRSHOT_CHECK(f.questions==1 && c.view().error);
         f.question(false); c.tick(100+604799); HDRSHOT_CHECK(f.checks.size()==1);
         c.tick(100+604800); HDRSHOT_CHECK(f.checks.size()==2 && f.questions==1);
         f.checked(); f.ready(); HDRSHOT_CHECK(f.questions==2 && c.view().error);
       }},
      {"testing paths isolate daily settings and remain stable across versions",
       [] {
         Trust trust; trust.testing=true; trust.channel="testing";
         const auto a=application_paths("app-data","config/settings.ini","Pictures/SeriousShot",trust);
         // The path policy accepts trust and base locations only; product
         // version is not an input, so upgrades use the same namespace.
         const auto b=application_paths("app-data","config/settings.ini","Pictures/SeriousShot",trust);
         HDRSHOT_CHECK(a.data==b.data && a.config==b.config && a.pictures==b.pictures);
         HDRSHOT_CHECK(a.config=="app-data/testing/settings.ini" && a.pictures=="app-data/testing/Pictures");
         HDRSHOT_CHECK(testing_namespace("updates",trust)=="updates/testing");
         trust.testing=false;trust.channel="stable";
         const auto normal=application_paths("app-data","config/settings.ini","Pictures/SeriousShot",trust);
         HDRSHOT_CHECK(normal.data=="app-data" && normal.config=="config/settings.ini" && normal.pictures=="Pictures/SeriousShot");
         HDRSHOT_CHECK(testing_namespace("updates",trust)=="updates");
       }},
      {"strict version and lexicographic comparison",
       [] {
         for (const auto s : {"v0.1.5", "0.1", "0.01.5", "0.1.05", "-1.1.1", "0.1.5-beta",
                              "4294967296.0.0", "1.2.3.4", "1.2.3\n"})
           HDRSHOT_CHECK(!Version::parse(s));
         HDRSHOT_CHECK(Version::parse("0.1.9").value() < Version::parse("0.2.0").value());
         HDRSHOT_CHECK(Version::parse("0.10.0").value() > Version::parse("0.2.9").value());
       }},
      {"platform stable highest compatible candidate",
       [] {
         auto a = candidate(), b = a;
         b.version = {0, 9, 0};
         b.release_tag = "v0.9.0";
         b.prerelease = true;
         auto result = select({a, b}, identity());
         HDRSHOT_CHECK(result && result.value()->version == a.version);
         b.prerelease = false;
         b.minimum_os = {99, 0, 0};
         result = select({a, b}, identity());
         HDRSHOT_CHECK(result.value()->version == a.version);
         b.minimum_os = {0, 0, 0};
         b.architecture = "x64";
         HDRSHOT_CHECK(select({a, b}, identity()).value()->version == a.version);
       }},
      {"one shared round, three attempts, no fourth on tick",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         c.trigger(100, false, true);
         HDRSHOT_CHECK(f.checks.size() == 1);
         for (unsigned n = 0; n < 3; ++n) {
           f.checks.back()(Result<Checked, Error>::failure(
               failure("offline", ErrorCode::precondition_failed, Retryability::same_input)));
           if (n < 2)
             f.delays.back()();
         }
         HDRSHOT_CHECK(f.checks.size() == 3);
         HDRSHOT_CHECK(c.view().phase == Phase::check_failed);
         c.tick(101);
         HDRSHOT_CHECK(f.checks.size() == 3);
       }},
      {"second attempt success stops retry",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         f.checks.back()(Result<Checked, Error>::failure(
             failure("stage2", ErrorCode::precondition_failed, Retryability::same_input)));
         f.delays.back()();
         f.checked();
         f.ready();
         HDRSHOT_CHECK(f.checks.size() == 2 && f.downloads == 1 && f.questions == 1);
       }},
      {"busy and restart check remotely while missing install package requires recheck",
       [] {
         Fake f;
         f.busy_flag = true;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         f.checked();
         f.ready();
         HDRSHOT_CHECK(f.questions == 0);
         f.busy_flag = false;
         c.tick(101);
         HDRSHOT_CHECK(f.questions == 1);
         f.question(false);
         HDRSHOT_CHECK(c.view().phase == Phase::deferred);
         Coordinator restarted(identity(), f);
         restarted.trigger(200, true);
         f.checked();
         f.ready();
         HDRSHOT_CHECK(f.questions == 2);
         restarted.install();
         HDRSHOT_CHECK(f.installs == 1);
         f.installed(Result<bool, Error>::failure(failure("missing", ErrorCode::object_not_found)));
         HDRSHOT_CHECK(f.downloads == 2 && restarted.view().phase == Phase::check_failed);
         restarted.install(); HDRSHOT_CHECK(f.installs == 1);
         restarted.trigger(201, false, true); f.checked(); f.ready();
         HDRSHOT_CHECK(f.downloads == 3 && f.questions == 3 &&
                       restarted.view().phase == Phase::ready);
       }},
      {"cancellation rejects stale metadata and lifetime callbacks",
       [] {
         Fake f;
         {
           Coordinator c(identity(), f);
           c.trigger(1, true);
           c.cancel();
           f.checked();
           HDRSHOT_CHECK(f.downloads == 0);
         }
         f.checked();
         HDRSHOT_CHECK(f.downloads == 0);
       }},
      {"cancel drains before a new round and rejects late retry progress and completion", [] {
         Fake f; f.hold_cancel=true; Coordinator c(identity(),f);
         c.trigger(100,true);
         auto stale_check=f.checks.back();
         stale_check(Result<Checked,Error>::failure(
           failure("retry",ErrorCode::precondition_failed,Retryability::same_input)));
         auto stale_delay=f.delays.back();
         c.trigger(101,false,true); HDRSHOT_CHECK(f.checks.size()==1);
         c.cancel(); stale_delay(); stale_check(Result<Checked,Error>::success({candidate()}));
         HDRSHOT_CHECK(f.checks.size()==1 && f.downloads==0);
         f.cancelled(Result<bool,Error>::success(true));
         c.trigger(102,false,true); f.checked();
         auto old_progress=f.progress; auto old_done=f.downloaded;
         f.ready(); HDRSHOT_CHECK(f.questions==1);
         c.cancel(); c.trigger(103,false,true);
         HDRSHOT_CHECK(f.checks.size()==2); // Cancellation still owns the operation.
         f.cancelled(Result<bool,Error>::success(true));
         c.tick(104); HDRSHOT_CHECK(c.view().phase==Phase::idle && f.checks.size()==2);
         c.trigger(105,false,true);
         old_progress(99,100); old_done(Result<Receipt,Error>::success({candidate().key(),1}));
         HDRSHOT_CHECK(c.view().phase==Phase::checking && c.view().received==0 && f.questions==1);
         f.checked(); f.ready(); HDRSHOT_CHECK(f.questions==2 && f.checks.size()==3);
       }},
      {"higher incompatible version never shows current or install",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         auto incompatible = candidate();
         incompatible.minimum_os = {99, 0, 0};
         f.checks.back()(Result<Checked, Error>::success({{}, incompatible}));
         HDRSHOT_CHECK(c.view().detail.find("0.1.5") != std::string::npos);
         HDRSHOT_CHECK(c.view().last_check == 100 && c.view().last_success == 100);
         HDRSHOT_CHECK(f.downloads == 0);
         c.install();
         HDRSHOT_CHECK(f.installs == 0);
       }},
      {"cleanup independent from slot generation and survives refused path",
       [] {
         QTemporaryDir tmp;
         const auto root = tmp.path() + "/updates", target = tmp.path() + "/install",
                    tx = QString("transaction-a");
         QDir().mkpath(target);
         const auto runtime = root + "/helpers/" + tx,
                    backup = target + "/.seriousshot-backup-" + tx,
                    stage = target + "/.seriousshot-stage-" + tx;
         QDir().mkpath(runtime);
         QDir().mkpath(backup);
         QDir().mkpath(stage);
         QJsonObject j{{"transaction", tx},
                       {"target", target},
                       {"backup", backup},
                       {"staging", stage},
                       {"phase", "complete"}};
         HDRSHOT_CHECK(save_json(runtime + "/transaction.json", j));
         HDRSHOT_CHECK(register_cleanup(root, j, QCoreApplication::applicationPid()));
         HDRSHOT_CHECK(cleanup_managed(root));
         HDRSHOT_CHECK(QFileInfo::exists(runtime));
         HDRSHOT_CHECK(register_cleanup(root, j, 99999999));
         Slot next(root, "next-install", "testing");
         auto c = candidate();
         HDRSHOT_CHECK(next.reserve(c));
         next.release();
         HDRSHOT_CHECK(cleanup_managed(root));
         HDRSHOT_CHECK(!QFileInfo::exists(runtime) && !QFileInfo::exists(backup) &&
                       !QFileInfo::exists(stage));
         HDRSHOT_CHECK(QDir(root + "/cleanup").entryList({"*.json"}, QDir::Files).isEmpty());
       }},
      {"fresh successful check asks without prompt persistence",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(1, true);
         f.checked();
         f.ready();
         HDRSHOT_CHECK(f.questions == 1 && f.installs == 0 && c.view().phase == Phase::ready);
       }},
      {"no TTL and bounded seven-day schedule",
       [] {
         Schedule s;
         HDRSHOT_CHECK(s.due(100, true));
         s.begin(100);
         HDRSHOT_CHECK(!s.due(100 + 604799, false));
         HDRSHOT_CHECK(s.due(100 + 604800, false));
         HDRSHOT_CHECK(s.due(99, false));
         s.begin(99);
         HDRSHOT_CHECK(!s.due(99, false));
       }},
      {"Ed25519 protocol domain, wrong key, tamper, unconfigured fail closed",
       [] {
         QByteArray pk(32, 0), sk(64, 0);
         crypto_sign_keypair(reinterpret_cast<unsigned char *>(pk.data()),
                             reinterpret_cast<unsigned char *>(sk.data()));
         Trust trust{pk, "test", "stable",
                     QUrl("https://raw.githubusercontent.com/OverDriveHuang/"
                          "SeriousShot/main/"
                          "updates/stable.json"),
                     true};
         auto c = candidate();
         QJsonObject payload{{"product", "SeriousShot"},
                             {"channel", "stable"},
                             {"revision", 1},
                             {"targets", QJsonArray{target(c)}}};
         auto bytes = sign_payload(payload, sk);
         auto catalog = verify_catalog(bytes, trust);
         HDRSHOT_CHECK(catalog && catalog.value().targets.size() == 1);
         auto bad = QJsonDocument::fromJson(bytes).object();
         bad["payload_base64"] = QString::fromLatin1(QByteArray("{}").toBase64());
         HDRSHOT_CHECK(!verify_catalog(QJsonDocument(bad).toJson(), trust));
         trust.public_key[0] = char(trust.public_key[0] ^ 1);
         HDRSHOT_CHECK(!verify_catalog(bytes, trust));
         HDRSHOT_CHECK(!verify_catalog(bytes, compiled_trust()));
       }},
      {"Sparkle v1 signed bytes remain compatible with previously prepared catalogs",
       [] {
         auto c = candidate();
         c.sparkle_ed_signature = QByteArray(64, 'x').toBase64().toStdString();
         // Isolated hosts override only the bundle identifier in this fixed test vector.
         auto body = catalog_format::sparkle_body(c);
         body.replace(macos_update_bundle_id, "dev.hdrshot.desktop");
         HDRSHOT_CHECK(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex() ==
                       "a7c20726840d765534c3238b971142ce6d978805da3674461406e68e3aedd4c8");
       }},
      {"Sparkle v1 binds a single relative image and keeps legacy Mac and Windows catalogs "
       "readable",
       [] {
         SparkleFixture f;
         auto windows = candidate();
         windows.platform = "windows";
         windows.architecture = "x64";
         windows.channel = "testing";
         windows.minimum_os = {10, 0, 0};
         windows.asset_id = 457;
         windows.asset_name = "SeriousShot.zip";
         windows.asset_url.replace(windows.asset_url.size() - 3, 3, "zip");
         const Identity pc{{0, 1, 4}, {10, 0, 26300}, "testing", "windows", "x64", {}};
         const auto catalog = f.verify({f.entry(), target(windows)});
         HDRSHOT_CHECK(catalog && catalog.value().targets.size() == 2);
         HDRSHOT_CHECK(catalog.value().targets.front() == f.mac);
         const auto selected = select(catalog.value().targets, pc);
         HDRSHOT_CHECK(selected && selected.value() == windows);
         const auto legacy = f.verify({target(f.mac), target(windows)});
         HDRSHOT_CHECK(legacy &&
                       signed_sparkle_feed(legacy.value().targets.front(), f.pk).isEmpty());
         const auto previous = select(legacy.value().targets, pc);
         HDRSHOT_CHECK(previous && previous.value() == windows);
         // Re-sign each catalog with a valid Windows ZIP. Reject misplaced
         // fields even if they form a complete pair on the wrong platform.
         for (const auto fields : {1, 2, 3}) {
           auto zip = target(windows);
           const auto mac = f.entry();
           if (fields & 1) zip["sparkle_ed_signature"] = mac["sparkle_ed_signature"];
           if (fields & 2) zip["sparkle_feed_signature"] = mac["sparkle_feed_signature"];
           const auto invalid = f.verify({mac, zip});
           HDRSHOT_CHECK(!invalid && invalid.error().safe_context.at("reason") ==
                                         "sparkle_signature_fields");
         }
         const auto feed = signed_sparkle_feed(f.mac, f.pk);
         HDRSHOT_CHECK(feed.count("<item>") == 1 && feed.count("<enclosure ") == 1);
         HDRSHOT_CHECK(feed.contains(QByteArray("<sparkle:bundleIdentifier>") +
                                     macos_update_bundle_id + "</sparkle:bundleIdentifier>"));
         HDRSHOT_CHECK(feed.contains("url=\"Release.dmg\" length=\"1\"") &&
                       !feed.contains("https://"));
         const auto length = feed.indexOf("<!-- sparkle-signatures:");
         HDRSHOT_CHECK(length > 0 && feed.mid(length) ==
                                         "<!-- sparkle-signatures:\nedSignature: " +
                                             test_signature(feed.left(length), f.sk) +
                                             "\nlength: " + QByteArray::number(length) + "\n-->\n");
       }},
      {"Signed catalogs reject incomplete, noncanonical and mismatched Sparkle data",
       [] {
         SparkleFixture f;
         const auto valid = f.entry();
         for (const char *field : {"sparkle_feed_signature", "sparkle_ed_signature"}) {
           auto changed = valid;
           changed.remove(field);
           HDRSHOT_CHECK(!f.verify({changed}));
           auto malformed = valid[field].toString();
           malformed[85] = QChar(malformed[85].unicode() + 1); // Non-zero unused Base64 bits.
           HDRSHOT_CHECK(QByteArray::fromBase64(malformed.toLatin1()) ==
                         QByteArray::fromBase64(valid[field].toString().toLatin1()));
           for (const QJsonValue &value :
                QJsonArray{false, "", malformed, valid[field].toString().left(86),
                           QString::fromLatin1(QByteArray(64, 0).toBase64())}) {
             changed[field] = value;
             HDRSHOT_CHECK(!f.verify({changed}));
           }
         }
         const QJsonObject mutations{{"platform", "windows"},
                                     {"architecture", "x64"},
                                     {"minimum_os", "16.0.0"},
                                     {"asset_size", 2},
                                     {"asset_id", 457},
                                     {"release_id", 124},
                                     {"sha256", QString(64, 'a')},
                                     {"draft", true},
                                     {"installer_protocol", 2},
                                     {"asset_url", "https://example.com/image.dmg"}};
         for (auto it = mutations.begin(); it != mutations.end(); ++it) {
           auto changed = valid;
           changed[it.key()] = it.value();
           HDRSHOT_CHECK(!f.verify({changed}));
         }
         auto changed = valid;
         changed["version"] = "0.1.6";
         changed["release_tag"] = "v0.1.6";
         changed["asset_url"] = valid["asset_url"].toString().replace("0.1.5", "0.1.6");
         HDRSHOT_CHECK(!f.verify({changed}));
         auto wrong_id = catalog_format::sparkle_body(f.mac);
         wrong_id.replace(macos_update_bundle_id, "other.bundle");
         f.mac.sparkle_feed_signature = test_signature(wrong_id, f.sk).toStdString();
         HDRSHOT_CHECK(!f.verify({f.entry()}));
       }},
      {"Sparkle archive requires both signatures, matching bytes, size, hash and key",
       [] {
         SparkleFixture f;
         QTemporaryDir tmp;
         QFile file(tmp.filePath("cached.dmg"));
         const auto write = [&](const QByteArray &bytes) {
           HDRSHOT_CHECK(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
           HDRSHOT_CHECK(file.write(bytes) == bytes.size());
           file.close();
         };
         write("x");
         HDRSHOT_CHECK(verify_sparkle_archive(file.fileName(), f.mac, f.pk));
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), f.mac, SparkleFixture{}.pk));
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), f.mac, f.pk.left(31)));
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), candidate(), f.pk));
         write("xx");
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), f.mac, f.pk));
         write("y");
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), f.mac, f.pk));
         // A valid feed and digest cannot stand in for a signature on the actual image.
         f.mac.sha256 =
             QCryptographicHash::hash("y", QCryptographicHash::Sha256).toHex().toStdString();
         f.mac.sparkle_feed_signature =
             test_signature(catalog_format::sparkle_body(f.mac), f.sk).toStdString();
         HDRSHOT_CHECK(f.verify({f.entry()}));
         HDRSHOT_CHECK(!verify_sparkle_archive(file.fileName(), f.mac, f.pk));
       }},
      {"Release truth rejects prerelease draft wrong asset",
       [] {
         auto c = candidate();
         auto asset = QJsonObject{{"id", 456},
                                  {"name", QString::fromStdString(c.asset_name)},
                                  {"size", 1},
                                  {"state", "uploaded"},
                                  {"browser_download_url", QString::fromStdString(c.asset_url)},
                                  {"digest", "sha256:" + QString::fromStdString(c.sha256)}};
         QJsonObject release{{"id", 123},
                             {"url", "https://api.github.com/repos/"
                                     "OverDriveHuang/SeriousShot/releases/123"},
                             {"tag_name", "v0.1.5"},
                             {"draft", false},
                             {"prerelease", false},
                             {"assets", QJsonArray{asset}}};
         HDRSHOT_CHECK(verify_release(release, c));
         release["prerelease"] = true;
         HDRSHOT_CHECK(!verify_release(release, c));
         release["prerelease"] = false;
         release["draft"] = true;
         HDRSHOT_CHECK(!verify_release(release, c));
       }},
      {"slot generation, no foreign receipt, deferred replacement, stale "
       "writer recovery",
       [] {
         QTemporaryDir tmp;
         Slot a(tmp.path(), "install-a", "stable"), b(tmp.path(), "install-b", "testing");
         auto c = candidate();
         HDRSHOT_CHECK(a.reserve(c));
         QFile file(a.payload());
         HDRSHOT_CHECK(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
         HDRSHOT_CHECK(file.write("x") == 1);
         file.close();
         HDRSHOT_CHECK(QFile::rename(a.payload(), tmp.path() + "/payload.dmg"));
         a.record["suffix"] = ".dmg";
         a.record["phase"] = "ready";
         HDRSHOT_CHECK(a.save());
         auto receipt = a.verified(c);
         HDRSHOT_CHECK(receipt);
         a.release();
         HDRSHOT_CHECK(b.reserve(c));
         HDRSHOT_CHECK(b.record["generation"].toString().toULongLong() == 2);
         HDRSHOT_CHECK(!b.matches(receipt.value()));
         HDRSHOT_CHECK(!QFileInfo::exists(tmp.path() + "/payload.dmg"));
         b.release();
         HDRSHOT_CHECK(a.acquire());
         HDRSHOT_CHECK(a.record["phase"] == "empty");
       }},
      {"slot reservation parent-helper both-dead recovery and live-owner "
       "barrier",
       [] {
         QTemporaryDir tmp;
         Slot a(tmp.path(), "install", "stable");
         auto c = candidate();
         HDRSHOT_CHECK(a.reserve(c));
         a.record["phase"] = "reserved";
         a.record["parent_pid"] = QString::number(QCoreApplication::applicationPid());
         a.record["parent_creation"] = process_identity(QCoreApplication::applicationPid());
         HDRSHOT_CHECK(a.save());
         a.release();
         HDRSHOT_CHECK(!a.acquire());
         a.record["parent_pid"] = "99999999";
         a.record["helper_pid"] = "99999998";
         a.record["parent_creation"] = "dead";
         a.record["helper_creation"] = "dead";
         HDRSHOT_CHECK(a.save());
         a.release();
         HDRSHOT_CHECK(!a.acquire());
         HDRSHOT_CHECK(a.record["phase"] == "reserved");
         const auto journal=tmp.path()+"/transaction.json";
         HDRSHOT_CHECK(save_json(journal,{{"phase","complete"}}));
         a.record["journal"]=journal;
         HDRSHOT_CHECK(a.save());a.release();
         HDRSHOT_CHECK(!a.acquire());
         HDRSHOT_CHECK(a.record["phase"]=="reserved");
       }},
      {"manual mounted slot blocks another payload",
       [] {
         QTemporaryDir tmp;
         Slot a(tmp.path(), "install", "stable");
         HDRSHOT_CHECK(a.reserve(candidate()));
         a.record["phase"] = "manual_pending";
         HDRSHOT_CHECK(a.save());
         a.release();
         Slot b(tmp.path(), "other", "testing");
         HDRSHOT_CHECK(!b.reserve(candidate()));
         HDRSHOT_CHECK(!QFileInfo::exists(tmp.path() + "/payload.part"));
       }},
      {"ready plus orphan part converges, conflicting complete packages fail "
       "closed",
       [] {
         QTemporaryDir tmp;
         Slot slot(tmp.path(), "test", "stable");
         auto c = candidate();
         HDRSHOT_CHECK(slot.reserve(c));
         QFile complete(tmp.path() + "/payload.dmg");
         HDRSHOT_CHECK(complete.open(QIODevice::WriteOnly));
         complete.write("x");
         complete.close();
         slot.record["phase"] = "ready";
         slot.record["suffix"] = ".dmg";
         HDRSHOT_CHECK(slot.save());
         slot.release();
         QFile part(tmp.path() + "/payload.part");
         HDRSHOT_CHECK(part.open(QIODevice::WriteOnly));
         part.write("orphan");
         part.close();
         HDRSHOT_CHECK(!slot.verified(c));
         HDRSHOT_CHECK(slot.acquire() && slot.verified(c));
         HDRSHOT_CHECK(!QFileInfo::exists(tmp.path() + "/payload.part"));
         slot.release();
         QFile extra(tmp.path() + "/payload.zip");
         HDRSHOT_CHECK(extra.open(QIODevice::WriteOnly));
         extra.write("other");
         extra.close();
         HDRSHOT_CHECK(!slot.acquire());
       }},
      {"manual source preserved; platform link semantics and blocked deletion fail closed",
       [] {
         QTemporaryDir tmp;
         Slot s(tmp.path(), "test", "stable");
         auto c = candidate();
         HDRSHOT_CHECK(s.reserve(c));
         QFile f(tmp.path() + "/payload.dmg");
         HDRSHOT_CHECK(f.open(QIODevice::WriteOnly));
         f.write("x");
         f.close();
         s.record["suffix"] = ".dmg";
         s.record["phase"] = "manual_pending";
         s.record["mount"] = "keep-me";
         HDRSHOT_CHECK(s.save());
         s.release();
         QFile part(tmp.path() + "/payload.part");
         HDRSHOT_CHECK(part.open(QIODevice::WriteOnly));
         part.write("old");
         part.close();
         HDRSHOT_CHECK(s.acquire());
         HDRSHOT_CHECK(QFileInfo::exists(s.payload()) && s.record["mount"] == "keep-me" &&
                       !QFileInfo::exists(part.fileName()));
         s.release();
#ifdef Q_OS_WIN
         // QFile::link requires an explicit .lnk extension on Windows;
         // a Shell shortcut is not a filesystem link at payload.part.
         const auto shortcut = part.fileName() + ".lnk";
         HDRSHOT_CHECK(QFile::link(s.payload(), shortcut));
         HDRSHOT_CHECK(QFileInfo::exists(shortcut) && !QFileInfo::exists(part.fileName()));
         HDRSHOT_CHECK(s.acquire() && QFileInfo::exists(s.payload()));
         HDRSHOT_CHECK(QFile::remove(shortcut));
#else
         HDRSHOT_CHECK(QFile::link(s.payload(), part.fileName()));
         HDRSHOT_CHECK(!s.acquire());
         HDRSHOT_CHECK(QFile::remove(part.fileName()));
#endif
         s.release();
         HDRSHOT_CHECK(QDir().mkpath(part.fileName() + "/child"));
         HDRSHOT_CHECK(!s.acquire());
         HDRSHOT_CHECK(QFileInfo::exists(s.payload()));
       }},
      {"empty orphan payloads reclaimed before new writer",
       [] {
         QTemporaryDir tmp;
         Slot s(tmp.path(), "test", "stable");
         HDRSHOT_CHECK(s.reserve(candidate()));
         s.record["phase"] = "empty";
         HDRSHOT_CHECK(s.save());
         s.release();
         for (const auto suffix : {".part", ".zip", ".dmg"}) {
           QFile f(tmp.path() + "/payload" + suffix);
           HDRSHOT_CHECK(f.open(QIODevice::WriteOnly));
           f.write("old");
         }
         HDRSHOT_CHECK(s.reserve(candidate()));
         for (const auto suffix : {".part", ".zip", ".dmg"})
           HDRSHOT_CHECK(!QFileInfo::exists(tmp.path() + "/payload" + suffix));
       }},
      {"busy postpones reminder consumption and publishes idle before asking",
       [] {
         Fake f;
         f.busy_flag = true;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         f.checked();
         f.ready();
         HDRSHOT_CHECK(f.questions == 0 && !c.view().prompted);
         f.busy_flag = false;
         c.tick(101);
         HDRSHOT_CHECK(!c.view().busy && f.questions == 1);
         f.busy_flag = true;
         c.tick(102);
         HDRSHOT_CHECK(c.view().busy);
         f.busy_flag = false;
         c.tick(103);
         HDRSHOT_CHECK(!c.view().busy && f.questions == 1);
       }},
      {"successful manual pending round cold-start checks again before asking", [] {
         Fake f; Coordinator c(identity(), f);
         c.trigger(100,true); f.checked(); f.ready(); c.install();
         f.installed(Result<bool,Error>::success(true));
         HDRSHOT_CHECK(c.view().phase==Phase::manual_pending);
         c.trigger(101,true); HDRSHOT_CHECK(f.checks.size()==2 && f.questions==1);
         f.checked(); f.ready(); HDRSHOT_CHECK(f.questions==2 && f.downloads==2);
       }},
      {"cold-start failure never asks for an older verified package", [] {
         Fake f; Coordinator c(identity(), f);
         c.trigger(100,true); f.checked(); f.ready(); f.question(false);
         c.trigger(101,true);
         for(int n=0;n<3;++n) {
           f.checks.back()(Result<Checked,Error>::failure(
             failure("offline",ErrorCode::precondition_failed,Retryability::same_input)));
           if(n<2)f.delays.back()();
         }
         for(int n=0;n<20;++n)c.tick(102+n);
         HDRSHOT_CHECK(f.checks.size()==4 && f.questions==1 && c.view().phase==Phase::check_failed);
       }},
      {"manual check resets the single seven-day schedule and each success asks", [] {
         Fake f; Coordinator c(identity(),f);
         c.trigger(100,true); f.checked(); f.ready(); f.question(false);
         const auto manual=100+3*86400;
         c.trigger(manual,false,true); f.checked(); f.ready();
         HDRSHOT_CHECK(f.questions==2); f.question(false);
         c.tick(manual+604799); HDRSHOT_CHECK(f.checks.size()==2 && f.questions==2);
         c.tick(manual+604800); HDRSHOT_CHECK(f.checks.size()==3 && f.questions==2);
         f.checked(); f.ready(); HDRSHOT_CHECK(f.questions==3);
         c.tick(manual+604801); HDRSHOT_CHECK(f.questions==3);
       }},
      {"failed manual check owns its next schedule and cannot prompt old package", [] {
         Fake f; Coordinator c(identity(),f);
         c.trigger(100,true); f.checked(); f.ready(); f.question(false);
         c.trigger(200,false,true);
         f.checks.back()(Result<Checked,Error>::failure(failure("offline")));
         c.tick(100+604800); c.install();
         HDRSHOT_CHECK(f.questions==1 && f.checks.size()==2 && f.installs==0 &&
                       c.view().phase==Phase::check_failed);
         c.tick(200+604800); HDRSHOT_CHECK(f.checks.size()==3 && f.questions==1);
       }},
      {"incompatible candidate cannot borrow a prior verified package reminder or install",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         f.checked();
         f.ready();
         f.question(false);
         auto incompatible = candidate();
         incompatible.version = {0, 1, 6};
         incompatible.release_tag = "v0.1.6";
         incompatible.minimum_os = {99, 0, 0};
         c.trigger(101, false, true);
         f.checks.back()(Result<Checked, Error>::success({std::nullopt, incompatible}));
         c.install();
         HDRSHOT_CHECK(f.installs == 0);
         c.trigger(102, false, true);
         f.checks.back()(Result<Checked, Error>::failure(failure("metadata unavailable")));
         c.tick(100 + 604800);
         c.trigger(100 + 604801, true);
         HDRSHOT_CHECK(f.questions == 1 && f.downloads == 1 && f.installs == 0);
       }},
      {"busy checks when due and only prompts after successful check and idle", [] {
         Fake f; Coordinator c(identity(),f);
         c.trigger(100,true); f.checked(); f.ready(); f.question(false);
         f.busy_flag=true; c.tick(100+604800);
         HDRSHOT_CHECK(f.checks.size()==2 && f.questions==1);
         f.checked(); f.ready(); c.tick(100+604801); HDRSHOT_CHECK(f.questions==1);
         f.busy_flag=false; c.tick(100+604802); HDRSHOT_CHECK(f.questions==2);
         f.question(false); c.tick(100+604803); HDRSHOT_CHECK(f.questions==2);
       }},
      {"update operation preserves open callback token while Later closes question", [] {
         Fake f; Coordinator c(identity(),f);
         c.trigger(100,true); f.checked(); f.ready();
         const auto token=c.view().generation;
         f.operation_active=true; c.later(); c.trigger(101,false,true); c.install(); c.cancel();
         HDRSHOT_CHECK(c.view().generation==token && c.view().phase==Phase::ready &&
                       f.checks.size()==1 && f.installs==0);
         f.operation_active=false;
         c.manual_open_result(Result<bool,Error>::failure(failure("open gate failure")));
         HDRSHOT_CHECK(c.view().detail=="open gate failure" && c.view().phase==Phase::deferred);
       }},
      {"a new candidate has an immediate reminder despite Later for the old one",
       [] {
         Fake f;
         Coordinator c(identity(), f);
         c.trigger(100, true);
         f.checked();
         f.ready();
         f.question(false);
         auto newer = candidate();
         newer.version = {0, 1, 6};
         newer.release_tag = "v0.1.6";
         c.trigger(101, false, true);
         f.checks.back()(Result<Checked, Error>::success({newer}));
         f.downloaded(Result<Receipt, Error>::success({newer.key(), 4}));
         HDRSHOT_CHECK(f.questions == 2 && c.view().candidate->version == newer.version);
       }},
      {"safe Windows paths",
       [] {
         for (const auto p : {"../x", "/x", "x\\y", "a/../b", "a:stream", "CON.txt", "aux",
                              "com1.exe", "lpt9", "file.", "file ", "a//b"})
           HDRSHOT_CHECK(!safe_relative(p));
         HDRSHOT_CHECK(safe_relative("plugins/platforms/qwindows.dll"));
         HDRSHOT_CHECK(safe_relative(QString::fromUtf8("字体/正常.txt")));
       }},
      {"libarchive ZIP manifest extraction and adversarial names",
       [] {
         QTemporaryDir tmp;
         auto c = candidate();
         c.platform = "windows";
         c.architecture = "x64";
         const QByteArray data = "new exe";
         const auto digest = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
         QJsonObject manifest{
             {"product", "SeriousShot"},
             {"version", "0.1.5"},
             {"platform", "windows"},
             {"architecture", "x64"},
             {"installer_protocol", 1},
             {"entrypoint", "SeriousShot.exe"},
             {"unpacked_size", data.size()},
             {"files", QJsonArray{QJsonObject{{"path", "SeriousShot.exe"},
                                              {"size", data.size()},
                                              {"sha256", QString::fromLatin1(digest)}}}}};
         const auto mb = QJsonDocument(manifest).toJson();
         zip(tmp.path() + "/good.zip", {{"package_manifest.json", mb}, {"SeriousShot.exe", data}});
         HDRSHOT_CHECK(extract_zip(tmp.path() + "/good.zip", tmp.path() + "/good", c));
         for (const auto p : {"../escape", "CON.txt", "file.", "a:stream"}) {
           zip(tmp.path() + "/bad.zip", {{"package_manifest.json", mb}, {p, data}});
           HDRSHOT_CHECK(!extract_zip(tmp.path() + "/bad.zip",
                                      tmp.path() + "/bad-" + QString::number(qHash(p)), c));
         }
         zip(tmp.path() + "/duplicate.zip",
             {{"package_manifest.json", mb}, {"SeriousShot.exe", data}, {"seriousshot.EXE", data}});
         HDRSHOT_CHECK(!extract_zip(tmp.path() + "/duplicate.zip", tmp.path() + "/duplicate", c));
         zip(tmp.path() + "/symlink.zip", {{"link", data}}, true);
         HDRSHOT_CHECK(!extract_zip(tmp.path() + "/symlink.zip", tmp.path() + "/symlink", c));
       }},
  });
}

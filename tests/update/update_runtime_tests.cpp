#include "ui/qt/ui_language_runtime.hpp"
#include "platform/qt/update/qt_update_runtime.hpp"
#ifdef Q_OS_MACOS
#include "platform/qt/update/update_catalog_format.hpp"
#include "ui/qt/settings_window.hpp"
#endif
#include "test_support.hpp"
#include "ui/qt/update_window.hpp"
#include <QApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QFontDatabase>
#include <QPalette>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPushButton>
#include <QSslSocket>
#include <QStyleHints>
#include <QTemporaryDir>
#include <atomic>
#include <cstring>
#include <sodium.h>
#undef HDRSHOT_CHECK
#define HDRSHOT_CHECK(...) ::hdrshot::test::check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__)
using namespace hdrshot;
using namespace hdrshot::update;
struct Reply final : QNetworkReply {
  QByteArray bytes;
  qint64 offset{};
  std::atomic<qint64> *max_read{};
  std::atomic_bool *gate{};
  Reply(QNetworkRequest req, QByteArray body, int status, std::atomic<qint64> *largest, QObject *p,
        int delay = 0, std::atomic_bool *release_gate = nullptr)
      : QNetworkReply(p), bytes(std::move(body)), max_read(largest), gate(release_gate) {
    setRequest(req);
    setUrl(req.url());
    setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
    setRawHeader("ETag", "fixture-etag");
    open(QIODevice::ReadOnly);
    QTimer::singleShot(delay, this, [this] { finish_when_allowed(); });
  }
  void finish_when_allowed() {
      if (isFinished())
        return;
      if (gate && !gate->load()) {
        QTimer::singleShot(1, this, [this] { finish_when_allowed(); });
        return;
      }
      if (!bytes.isEmpty())
        emit readyRead();
      setFinished(true);
      emit finished();
  }
  void rate_limited() { setRawHeader("X-RateLimit-Remaining", "0"); }
  void redirect(const QUrl &url) { setAttribute(QNetworkRequest::RedirectionTargetAttribute, url); }
  void abort() override {
    if (isFinished())
      return;
    setError(QNetworkReply::OperationCanceledError, "aborted");
    setFinished(true);
    emit finished();
  }
  qint64 bytesAvailable() const override {
    return bytes.size() - offset + QNetworkReply::bytesAvailable();
  }
  qint64 readData(char *out, qint64 limit) override {
    const auto n = std::min(limit, bytes.size() - offset);
    if (n <= 0)
      return -1;
    std::memcpy(out, bytes.constData() + offset, static_cast<size_t>(n));
    offset += n;
    if (max_read && n > max_read->load())
      max_read->store(n);
    return n;
  }
};
struct Wire {
  QByteArray catalog, release, archive;
  std::atomic<int> checks{}, releases{}, downloads{};
  std::atomic<qint64> max_read{};
  int catalog_status{200}, release_status{200};
  bool rate_limit_header{}, abort_redirect{}, abort_catalog{};
  int redirects{}, reply_delay_ms{}, catalog_delay_ms{}, release_delay_ms{};
  std::atomic_bool *catalog_gate{};
  std::function<void()> before_download;
};
struct Manager final : QNetworkAccessManager {
  Wire &wire;
  Manager(Wire &w, QObject *p) : QNetworkAccessManager(p), wire(w) {}
  QNetworkReply *createRequest(Operation op, const QNetworkRequest &req, QIODevice *) override {
    HDRSHOT_CHECK(op == GetOperation);
    if (req.url().host() == "raw.githubusercontent.com") {
      ++wire.checks;
      auto *reply = new Reply(req, wire.catalog, wire.catalog_status, nullptr, this,
                              wire.catalog_delay_ms, wire.catalog_gate);
      if (wire.rate_limit_header) reply->rate_limited();
      if (wire.abort_catalog) QTimer::singleShot(0,reply,&QNetworkReply::abort);
      return reply;
    }
    if (req.url().host() == "api.github.com") {
      ++wire.releases;
      return new Reply(req, wire.release, wire.release_status, nullptr, this,
                       wire.release_delay_ms);
    }
    if (wire.before_download) wire.before_download();
    ++wire.downloads;
    if (wire.downloads <= wire.redirects) {
      auto *r = new Reply(req, {}, 302, nullptr, this, wire.reply_delay_ms);
      r->setProperty("fixture_redirect", true);
      if (wire.abort_redirect) QTimer::singleShot(0,r,&QNetworkReply::abort);
      r->redirect(QUrl("https://github.com/OverDriveHuang/SeriousShot/releases/"
                       "download/v0.1.5/fixture.dmg?step=" +
                       QString::number(wire.downloads)));
      return r;
    }
    return new Reply(req, wire.archive, 200, &wire.max_read, this, wire.reply_delay_ms);
  }
};
struct Installer : NativeInstaller {
  QString install_identity() const override { return "test"; }
  bool manual() const override { return true; }
  Result<bool, Error> install(Slot &, const Candidate &, const QByteArray &,
                              std::function<bool()>) override {
    return Result<bool, Error>::success(true);
  }
  Result<bool, Error> cancel_manual(Slot &) override { return Result<bool, Error>::success(true); }
};
// Mirrors the native cancel_manual contract; success must persist ready before reserve.
struct ResourceInstaller final : Installer {
  std::atomic<int> &cancels;
  bool refuse;
  ResourceInstaller(std::atomic<int> &n, bool fail) : cancels(n), refuse(fail) {}
  Result<bool, Error> cancel_manual(Slot &slot) override {
    ++cancels;
    HDRSHOT_CHECK(slot.lock && slot.record["phase"] == "manual_pending");
    if (refuse) return Result<bool,Error>::failure(failure("fixture detach refused", ErrorCode::state_inconsistent));
    slot.record["phase"] = "ready";
    slot.record.remove("mount");
    return slot.save();
  }
};
struct OpenGateInstaller final : Installer {
  std::atomic_bool &entered, &gate;
  bool fail;
  OpenGateInstaller(std::atomic_bool &e, std::atomic_bool &g, bool f) : entered(e), gate(g), fail(f) {}
  Result<bool, Error> open_manual(Slot &slot) override {
    entered = true;
    QElapsedTimer timer; timer.start();
    while (!gate.load() && timer.elapsed() < 2000) QThread::msleep(1);
    if (fail) return Result<bool,Error>::failure(failure("fixture open result preserved"));
    slot.record["phase"] = "manual_pending";
    auto saved=slot.save(); return saved;
  }
};
namespace hdrshot::update {
class RuntimeTestAccess {
public:
  static std::uint64_t confirmation_generation(const Runtime &r) { return r.confirmation_generation_; }
  static bool has_window(const Runtime &r) { return bool(r.update_window_); }
  static bool has_confirmation(const Runtime &r) { return bool(r.confirmation_); }
  static void quit_callback(Runtime &r, std::function<bool()> quit) { r.quit_ = std::move(quit); }
  static void busy_callback(Runtime &r, std::function<bool()> busy) { r.busy_ = std::move(busy); }
  static void idle(Runtime &r) {
    r.busy_ = [] { return false; };
  }
  static void metadata_budget(Runtime &r, int milliseconds) { r.metadata_timeout_ms_ = milliseconds; }
  static void download_budget(Runtime &r, int milliseconds) {
    r.download_timeout_ms_ = milliseconds;
  }
  static void replace_native(Runtime &r, std::unique_ptr<NativeInstaller> native) {
    r.native_ = std::move(native);
  }
  static void configure(Runtime &r, const Trust &trust, const QString &root, Wire &wire) {
    r.state_path_ = root + "/state.json";
    // A new instance must load the actual isolated persisted state, like the
    // production constructor, rather than retaining its default-path state.
    const auto state = read_json(r.state_path_);
    r.state_ = state ? state.value() : QJsonObject{};
    QMetaObject::invokeMethod(
        r.worker_,
        [&] {
          r.cache_path_ = root + "/cache.json";
          const auto cache = read_json(r.cache_path_);
          r.cache_ = cache ? cache.value() : QJsonObject{};
          r.envelope_ = QByteArray::fromBase64(r.cache_["envelope"].toString().toLatin1());
          r.trust_ = trust;
          r.slot_.root = root;
          r.slot_.channel = "testing";
          delete r.network_;
          r.network_ = new Manager(wire, r.worker_);
        },
        Qt::BlockingQueuedConnection);
  }
};
} // namespace hdrshot::update
struct Fixture {
  QTemporaryDir dir;
  Wire wire;
  Trust trust;
  QByteArray secret_key;
  Identity identity;
  Candidate c;
  std::unique_ptr<Runtime> runtime;
  Fixture() {
    HDRSHOT_CHECK(sodium_init() >= 0);
    QByteArray pk(32, 0), sk(64, 0);
    crypto_sign_keypair(reinterpret_cast<unsigned char *>(pk.data()),
                        reinterpret_cast<unsigned char *>(sk.data()));
    secret_key = sk;
    trust = {pk, "fixture", "testing",
             QUrl("https://raw.githubusercontent.com/OverDriveHuang/"
                  "SeriousShot/main/updates/"
                  "testing.json"),
             true};
    identity = {{0, 1, 4}, {27, 0, 0}, "testing", "macos", "arm64", "runtime-test"};
    wire.archive = QByteArray(8 * 1024 * 1024, 'x');
    c.version = {0, 1, 5};
    c.minimum_os = {15, 5, 0};
    c.channel = "testing";
    c.platform = "macos";
    c.architecture = "arm64";
    c.asset_name = "fixture.dmg";
    c.release_tag = "v0.1.5";
    c.asset_id = 456;
    c.release_id = 123;
    c.asset_url = "https://github.com/OverDriveHuang/SeriousShot/releases/"
                  "download/v0.1.5/fixture.dmg";
    c.asset_size = static_cast<std::uint64_t>(wire.archive.size());
    c.sha256 =
        QCryptographicHash::hash(wire.archive, QCryptographicHash::Sha256).toHex().toStdString();
    auto t = QJsonObject{{"version", "0.1.5"},
                         {"minimum_os", "15.5.0"},
                         {"platform", "macos"},
                         {"architecture", "arm64"},
                         {"asset_name", "fixture.dmg"},
                         {"release_tag", "v0.1.5"},
                         {"asset_id", 456},
                         {"release_id", 123},
                         {"asset_url", QString::fromStdString(c.asset_url)},
                         {"asset_size", double(c.asset_size)},
                         {"sha256", QString::fromStdString(c.sha256)},
                         {"draft", false},
                         {"prerelease", false},
                         {"installer_protocol", 1}};
    const auto payload = QJsonDocument(QJsonObject{{"product", "SeriousShot"},
                                                   {"channel", "testing"},
                                                   {"revision", 1},
                                                   {"targets", QJsonArray{t}}})
                             .toJson(QJsonDocument::Compact),
               message = QByteArray("SeriousShot.UpdateCatalog.v1") + payload;
    QByteArray signature(64, 0);
    crypto_sign_detached(reinterpret_cast<unsigned char *>(signature.data()), nullptr,
                         reinterpret_cast<const unsigned char *>(message.constData()),
                         static_cast<unsigned long long>(message.size()),
                         reinterpret_cast<const unsigned char *>(sk.constData()));
    wire.catalog =
        QJsonDocument(QJsonObject{{"schema_version", 1},
                                  {"key_id", "fixture"},
                                  {"payload_base64", QString::fromLatin1(payload.toBase64())},
                                  {"signature_base64", QString::fromLatin1(signature.toBase64())}})
            .toJson();
    wire.release =
        QJsonDocument(
            QJsonObject{{"id", 123},
                        {"url", "https://api.github.com/repos/OverDriveHuang/"
                                "SeriousShot/releases/123"},
                        {"tag_name", "v0.1.5"},
                        {"draft", false},
                        {"prerelease", false},
                        {"assets", QJsonArray{QJsonObject{{"id", 456},
                                                          {"name", "fixture.dmg"},
                                                          {"size", double(c.asset_size)},
                                                          {"state", "uploaded"},
                                                          {"browser_download_url",
                                                           QString::fromStdString(c.asset_url)}}}}})
            .toJson();
    runtime = std::make_unique<Runtime>(
        identity, std::make_unique<Installer>(), [] { return true; }, [] { return false; });
    RuntimeTestAccess::configure(*runtime, trust, dir.path(), wire);
  }
  template <class F> void await(F f) {
    QElapsedTimer timer;
    timer.start();
    while (!f() && timer.elapsed() < 10000) {
      QApplication::processEvents();
      QThread::msleep(2);
    }
    HDRSHOT_CHECK(f());
  }
  void start() { runtime->start(); }
};
struct FailedInstaller final : Installer {
  int &calls;
  explicit FailedInstaller(int &n) : calls(n) {}
  Result<bool, Error> install(Slot &, const Candidate &, const QByteArray &,
                              std::function<bool()>) override {
    ++calls;
    return Result<bool, Error>::failure(
        failure("隔离故障：安装目录不可写", ErrorCode::path_not_writable));
  }
};
struct CapturingInstaller final : Installer {
  QByteArray &captured;
  explicit CapturingInstaller(QByteArray &out) : captured(out) {}
  Result<bool, Error> install(Slot &, const Candidate &, const QByteArray &envelope,
                              std::function<bool()>) override {
    captured = envelope;
    return Result<bool, Error>::failure(failure("fixture stop", ErrorCode::operation_cancelled));
  }
};
struct ExitingManualInstaller final : Installer {
  std::atomic_bool &entered;
  explicit ExitingManualInstaller(std::atomic_bool &value) : entered(value) {}
  Result<bool, Error> install(Slot &, const Candidate &, const QByteArray &,
                              std::function<bool()> quit) override {
    entered = true;
    QThread::msleep(80);
    return quit() ? Result<bool, Error>::success(true)
                  : Result<bool, Error>::failure(
                        failure("退出已取消", ErrorCode::operation_cancelled));
  }
};
struct DelayedInstaller final : Installer {
  std::atomic_bool &entered;
  explicit DelayedInstaller(std::atomic_bool &e) : entered(e) {}
  bool manual() const override { return false; }
  Result<bool, Error> install(Slot &, const Candidate &, const QByteArray &,
                              std::function<bool()> quit) override {
    entered = true;
    QThread::msleep(150);
    return quit()
               ? Result<bool, Error>::success(true)
               : Result<bool, Error>::failure(failure("cancelled", ErrorCode::operation_cancelled));
  }
};
QByteArray catalog_revision(const Fixture &f, int revision, bool altered = false,
                            std::function<void(QJsonObject &)> mutate = {}) {
  const auto envelope = QJsonDocument::fromJson(f.wire.catalog).object();
  auto payload = QJsonDocument::fromJson(
                     QByteArray::fromBase64(envelope["payload_base64"].toString().toLatin1()))
                     .object();
  payload["revision"] = revision;
  if (mutate) mutate(payload);
  if (altered)
    payload["altered_fixture"] = true;
  const auto bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact),
             message = QByteArray("SeriousShot.UpdateCatalog.v1") + bytes;
  QByteArray signature(64, 0);
  crypto_sign_detached(reinterpret_cast<unsigned char *>(signature.data()), nullptr,
                       reinterpret_cast<const unsigned char *>(message.constData()),
                       static_cast<unsigned long long>(message.size()),
                       reinterpret_cast<const unsigned char *>(f.secret_key.constData()));
  auto result = envelope;
  result["payload_base64"] = QString::fromLatin1(bytes.toBase64());
  result["signature_base64"] = QString::fromLatin1(signature.toBase64());
  return QJsonDocument(result).toJson();
}
void invalid_catalog_signature_ui(bool english) {
  for (const bool windows : {false, true}) {
    for (const bool missing : {false, true}) {
      Fixture f;
      if (windows) {
        f.identity.platform = "windows";
        f.identity.architecture = "x64";
        f.runtime = std::make_unique<Runtime>(
            f.identity, std::make_unique<Installer>(), [] { return false; }, [] { return false; });
        RuntimeTestAccess::configure(*f.runtime, f.trust, f.dir.path(), f.wire);
      }
      f.wire.catalog = catalog_revision(f, 2, false, [missing](auto &payload) {
        auto t = payload["targets"].toArray().first().toObject();
        const auto signature = QString::fromLatin1(QByteArray(64, 'x').toBase64());
        t["sparkle_ed_signature"] = signature;
        if (!missing)
          t["sparkle_feed_signature"] = signature;
        payload["targets"] = QJsonArray{t};
      });
      f.start();
      const auto &view = f.runtime->coordinator().view();
      f.await([&] { return view.phase == Phase::check_failed; });
      HDRSHOT_CHECK(view.detail == (missing ? "sparkle_signature_fields" : "sparkle_feed_signature"));
      HDRSHOT_CHECK(f.wire.checks == 1 && !f.wire.downloads);
      auto &window = f.runtime->update_window();
      const auto *status = window.findChild<QLabel *>("updateWindowStatus");
      const QString detail = english ? "Could not verify this update. Check again or download it manually."
                                     : "无法验证此更新，请重新检查更新或手动下载。";
      HDRSHOT_CHECK(status->text() == (english ? "Update check failed: " : "检查更新失败：") + detail);
      auto download = view;
      download.phase = Phase::download_failed;
      window.set_view(download);
      HDRSHOT_CHECK(status->text() == (english ? "Download failed: " : "下载失败：") + detail);
    }
  }
}
#ifdef Q_OS_MACOS
namespace {
// Keep networking, signatures, slot persistence, event dispatch and the UI real.
// The signed bytes here are not a DMG. Only mounting and Sparkle are substituted.
struct SparkleFixture {
  using Outcome = Result<bool, Error>;
  struct Native final : Installer {
    SparkleFixture &test;
    explicit Native(SparkleFixture &t) : test(t) {}
    QString install_identity() const override {
      return test.moved ? QStringLiteral("moved") : QString::fromStdString(test.f.identity.install);
    }
    Outcome verify_host(const Identity &identity) const override {
      ++test.host_checks;
      if (identity.install != install_identity().toStdString() || identity.version != test.disk_version)
        return Outcome::failure(failure("mac_host_changed"));
      return Outcome::success(true);
    }
    Outcome preflight(Slot &slot, const Candidate &candidate) override {
      ++test.preflights;
      if (!slot.lock || candidate != test.f.c || QThread::currentThread() == qApp->thread())
        return Outcome::failure(failure("invalid_preflight"));
      if (test.refuse)
        return Outcome::failure(failure("mac_bundle_signature"));
      return Outcome::success(true);
    }
    Outcome install(Slot &, const Candidate &, const QByteArray &, std::function<bool()>) override {
      ++test.manual_calls;
      return Outcome::failure(failure("unexpected_manual_install"));
    }
  };
  struct Driver final : MacSparkleDriver {
    SparkleFixture &test;
    explicit Driver(SparkleFixture &t) : test(t) {}
    void start(const Candidate &c, const QString &archive, const QByteArray &feed,
               MacSparkleCallbacks callbacks) override {
      ++test.starts;
      test.inputs_ok = QThread::currentThread() == qApp->thread() && c == test.f.c &&
                       archive == test.path("payload.dmg") && !feed.isEmpty() &&
                       feed == signed_sparkle_feed(c, test.f.trust.public_key);
      test.callbacks = std::move(callbacks);
    }
  };
  int starts{}, quits{};
  std::atomic<int> preflights{}, manual_calls{}, host_checks{};
  Version disk_version{0, 1, 4};
  bool busy{}, inputs_ok{};
  std::atomic_bool refuse{}, moved{}, gate{};
  MacSparkleCallbacks callbacks;
  std::optional<Outcome> reply;
  Fixture f;

  explicit SparkleFixture(bool valid_archive = true, bool legacy = false) {
    if (!legacy) {
      f.wire.archive = "isolated signed archive";
      f.c.asset_size = static_cast<std::uint64_t>(f.wire.archive.size());
      f.c.sha256 = QCryptographicHash::hash(f.wire.archive, QCryptographicHash::Sha256)
                       .toHex().toStdString();
      const auto sign = [this](const QByteArray &bytes) {
        HDRSHOT_CHECK(!bytes.isEmpty());
        QByteArray sig(crypto_sign_BYTES, 0);
        HDRSHOT_CHECK(crypto_sign_detached(reinterpret_cast<unsigned char *>(sig.data()), nullptr,
            reinterpret_cast<const unsigned char *>(bytes.constData()),
            static_cast<unsigned long long>(bytes.size()),
            reinterpret_cast<const unsigned char *>(f.secret_key.constData())) == 0);
        return sig.toBase64().toStdString();
      };
      f.c.sparkle_ed_signature = sign(valid_archive ? f.wire.archive : QByteArray("other"));
      f.c.sparkle_feed_signature = sign(catalog_format::sparkle_body(f.c));
      f.wire.catalog = catalog_revision(f, 2, false, [this](auto &payload) {
        auto t = payload["targets"].toArray().first().toObject();
        t["sha256"] = QString::fromStdString(f.c.sha256);
        t["asset_size"] = double(f.c.asset_size);
        t["sparkle_ed_signature"] = QString::fromStdString(f.c.sparkle_ed_signature);
        t["sparkle_feed_signature"] = QString::fromStdString(f.c.sparkle_feed_signature);
        payload["targets"] = QJsonArray{t};
      });
    }
    create_runtime();
  }
  void create_runtime() {
    f.runtime.reset();
    f.runtime = std::make_unique<Runtime>(
        f.identity, std::make_unique<Native>(*this), [this] { return busy; },
        [this] { ++quits; return true; }, nullptr, std::make_unique<Driver>(*this));
    RuntimeTestAccess::configure(*f.runtime, f.trust, f.dir.path(), f.wire);
  }
  QString path(const QString &name) const { return f.dir.filePath(name); }
  QJsonObject slot() const { return read_json(path("slot.json")).value(); }
  const View &view() const { return f.runtime->coordinator().view(); }
  QPushButton *primary() { return f.runtime->update_window().findChild<QPushButton *>("updateWindowPrimary"); }
  void await_phase(Phase p) { f.await([&] { return view().phase == p; }); }
  void ready() {
    f.start();
    await_phase(Phase::ready);
    HDRSHOT_CHECK(!f.runtime->manual_install() && !f.runtime->quit_blocked());
    HDRSHOT_CHECK(!f.runtime->barrier_active() && f.wire.downloads == 1);
  }
  void begin() {
    const auto before = starts;
    primary()->click();
    HDRSHOT_CHECK(f.runtime->quit_blocked() && f.runtime->barrier_active());
    f.await([&] { return starts == before + 1; });
    HDRSHOT_CHECK(view().phase == Phase::preparing && inputs_ok && !quits && !manual_calls);
  }
  void recheck() {
    reply.reset();
    callbacks.recheck([this](Outcome result) { reply = std::move(result); });
    f.await([&] { return reply.has_value(); });
    HDRSHOT_CHECK(f.runtime->quit_blocked() && f.runtime->update_operation_active());
  }
  void approve() {
    recheck();
    HDRSHOT_CHECK(*reply && reply->value());
    const auto record = slot();
    HDRSHOT_CHECK(record["phase"] == "ready");
    for (const auto *name : {"owner", "channel", "generation", "key", "version"})
      HDRSHOT_CHECK(record["sparkle_handoff"].toObject()[name] == record[name]);
    callbacks.will_install();
    HDRSHOT_CHECK(view().phase == Phase::installing && !f.runtime->quit_blocked() && host_checks >= 2);
    HDRSHOT_CHECK(f.runtime->barrier_active() && !quits && !manual_calls);
  }
  void fail(Error error) {
    callbacks.failed(std::move(error));
    f.await([&] { return !f.runtime->barrier_active(); });
    HDRSHOT_CHECK(!f.runtime->quit_blocked() && view().error.has_value());
    HDRSHOT_CHECK(!slot().contains("sparkle_handoff") && !QFileInfo::exists(path("operation.lock")));
  }
};

void sparkle_ui(bool english) {
  SparkleFixture t;
  t.ready();
  auto &window = t.f.runtime->update_window();
  const auto label = [&](const char *name) { return window.findChild<QLabel *>(name)->text(); };
  HDRSHOT_CHECK(t.primary()->text() == (english ? "Install and Restart" : "安装并重启"));
  HDRSHOT_CHECK(window.findChild<QPushButton *>("updateWindowSecondary")->text() ==
                (english ? "Later" : "稍后"));
  t.begin();
  HDRSHOT_CHECK(label("updateWindowDetail") ==
                (english ? "Closing this window won’t cancel the update." : "关闭此窗口不会取消更新。"));
  t.fail(failure("mac_sparkle_permission", ErrorCode::permission_denied));
  HDRSHOT_CHECK(label("updateWindowDetail").contains(english ? "permissions" : "权限"));
  HDRSHOT_CHECK(t.primary()->isEnabled());
  HDRSHOT_CHECK(window.findChild<QPushButton *>("openReleasesButton")->text() ==
                (english ? "Download Manually ↗" : "前往官网下载 ↗"));
  t.begin();
  t.approve();
  HDRSHOT_CHECK(label("updateWindowStatus") ==
                (english ? "Installing and restarting…" : "正在安装并重启…"));
  HDRSHOT_CHECK(t.f.wire.downloads == 1);
}

void sparkle_pending_ui(bool english) {
  SparkleFixture t;
  t.ready();
  t.begin();
  auto &runtime = *t.f.runtime;
  auto &window = runtime.update_window();
  auto *close = window.findChild<QPushButton *>("updateWindowSecondary");
  const auto *status = window.findChild<QLabel *>("updateWindowStatus");
  const auto *detail = window.findChild<QLabel *>("updateWindowDetail");
  const auto pending = [&](bool installing) {
    const auto generation = t.view().generation;
    const auto checks = t.f.wire.checks.load();
    const auto starts = t.starts;
    close->click();
    HDRSHOT_CHECK(!window.isVisible() && t.callbacks.pending);
    t.callbacks.pending();
    t.callbacks.pending();
    HDRSHOT_CHECK(!window.isVisible() && !t.view().error && t.view().installation_pending);
    runtime.coordinator().cancel();
    runtime.coordinator().install();
    runtime.coordinator().tick(QDateTime::currentSecsSinceEpoch());
    runtime.show_details();
    HDRSHOT_CHECK(t.view().phase == (installing ? Phase::installing : Phase::preparing));
    HDRSHOT_CHECK(t.view().generation == generation && runtime.barrier_active());
    HDRSHOT_CHECK(runtime.quit_blocked() == !installing && !RuntimeTestAccess::has_confirmation(runtime));
    HDRSHOT_CHECK(window.isVisible() && close->isEnabled() && !t.primary()->isVisible());
    HDRSHOT_CHECK(!t.primary()->isEnabled() && t.starts == starts && t.f.wire.checks == checks);
    HDRSHOT_CHECK(!t.quits && !t.manual_calls && t.f.wire.downloads == 1);
    HDRSHOT_CHECK(detail->isVisible() && detail->text().contains(english ? "Don’t force quit" : "请勿强制退出"));
    if (installing) {
      HDRSHOT_CHECK(status->text() == (english ? "Waiting for SeriousShot to quit…" : "正在等待 SeriousShot 退出…"));
      HDRSHOT_CHECK(detail->text().contains(english ? "Quit SeriousShot" : "退出 SeriousShot"));
    } else {
      HDRSHOT_CHECK(status->text() == (english ? "Waiting for the installer…" : "正在等待安装结果…"));
      HDRSHOT_CHECK(detail->text().contains("macOS"));
      HDRSHOT_CHECK(detail->text().contains(english ? "wait for confirmation" : "等待确认"));
    }
  };
  pending(false);
  t.callbacks.will_install(); // No approval yet.
  HDRSHOT_CHECK(runtime.quit_blocked() && t.view().installation_pending);
  const auto first = t.callbacks;
  t.fail(failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled));
  first.pending();
  HDRSHOT_CHECK(!t.view().installation_pending && t.view().phase == Phase::deferred);
  HDRSHOT_CHECK(status->text() == (english ? "Installation canceled" : "安装已取消"));
  t.begin();
  first.pending();
  HDRSHOT_CHECK(!t.view().installation_pending && runtime.quit_blocked());
  t.recheck();
  HDRSHOT_CHECK(*t.reply && t.reply->value());
  pending(false);
  t.callbacks.will_install();
  HDRSHOT_CHECK(!t.view().installation_pending && t.view().phase == Phase::installing);
  HDRSHOT_CHECK(!runtime.quit_blocked() && runtime.barrier_active());
  pending(true);
  t.fail(failure("mac_sparkle_failed"));
  HDRSHOT_CHECK(!t.view().installation_pending && t.primary()->isEnabled());
  HDRSHOT_CHECK(t.view().phase == Phase::deferred && !runtime.barrier_active());
  t.begin();
  t.approve();
  HDRSHOT_CHECK(t.starts == 3 && t.f.wire.downloads == 1);
}
} // namespace
#endif
int main(int argc, char **argv) {
  if (!qEnvironmentVariableIsSet("HDRSHOT_UPDATE_NATIVE"))
    qputenv("QT_QPA_PLATFORM", "offscreen");
  QApplication app(argc, argv);
  const bool english = app.arguments().contains("--english") ||
                       qEnvironmentVariableIntValue("SERIOUSSHOT_TEST_ENGLISH") == 1;
  hdrshot::QtUiLanguageRuntime language;
  const auto locale = english ? hdrshot::UiLanguage::english
                              : hdrshot::UiLanguage::simplified_chinese;
  const auto initialized = language.initialize(app, locale, {});
  if (!initialized || initialized.value().active_language != locale)
    qFatal("Unable to initialize the requested test translations");
  const auto rollback_details = [english] {
    Candidate candidate;
    candidate.version = {0, 1, 5};
    const auto error = install_result_error(
        {{"owner", "fixture"}, {"channel", "stable"}, {"candidate", QString::fromStdString(candidate.key())},
         {"phase", "rolled_back"}, {"restored_version", "0.1.4"}, {"reason", "replace_move"},
         {"native_error", "32"}, {"qt_file_error", "17"}},
        "fixture", "stable", candidate);
    HDRSHOT_CHECK(error.has_value());
    HDRSHOT_CHECK(error->safe_context.at("reason") ==
                  "更新失败，已恢复 0.1.4。无法替换应用文件，请关闭同目录程序并检查写入权限（Windows 错误 32）");
    HDRSHOT_CHECK(error->safe_context.at("native_error") == "32");
    HDRSHOT_CHECK(error->safe_context.at("qt_file_error") == "17");
    View view;
    view.phase = Phase::deferred;
    view.error = error;
    view.detail_error = error;
    view.detail = error->safe_context.at("reason");
    UpdateWindow window;
    window.set_view(view);
    const auto *label = window.findChild<QLabel *>("updateWindowDetail");
    HDRSHOT_CHECK(label);
    if (english)
      HDRSHOT_CHECK(label->text() ==
                    "Update failed. Restored 0.1.4. Could not replace application files. "
                    "Close other apps in this folder and check write permissions. (Windows error 32)");
    else
      HDRSHOT_CHECK(label->text() == QString::fromStdString(view.detail));
  };
  if (app.arguments().contains("--english"))
    return hdrshot::test::run({
        {"English invalid signatures stay diagnostic on both platforms", [] { invalid_catalog_signature_ui(true); }},
#ifdef Q_OS_MACOS
        {"English Sparkle actions, permission error and explicit retry", [] { sparkle_ui(true); }},
        {"English pending installation, late callbacks and explicit retry", [] { sparkle_pending_ui(true); }},
#endif
        {"English rollback keeps version, distinct reason and native error", rollback_details},
        {"English check shows rate limit separately from denied access", [] {
          for (const bool limited : {false, true}) {
            Fixture f;
            f.wire.catalog_status = 403;
            f.wire.rate_limit_header = limited;
            f.start();
            f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
            const auto *label = f.runtime->update_window().findChild<QLabel *>("updateWindowStatus");
            HDRSHOT_CHECK(label);
            HDRSHOT_CHECK(label->text() ==
                          (limited ? "Update check failed: Update server rate limit reached. Try again later."
                                   : "Update check failed: Update server denied access. Try again later."));
            HDRSHOT_CHECK(f.runtime->coordinator().view().detail ==
                          (limited ? "更新源限流，请稍后重试" : "更新源拒绝访问，请稍后重试"));
          }
        }},
    });

  if (argc >= 3 && (std::string_view(argv[1]) == "--ui-probe" || std::string_view(argv[1]) == "--manual-ui-probe")) {
    const QString out = QString::fromUtf8(argv[2]);
    QDir().mkpath(out);
    // The offscreen Windows plugin has no system font/theme integration.
    // Keep these explicit presentation fixtures confined to the UI probe.
#ifdef Q_OS_WIN
    const int font_id = QFontDatabase::addApplicationFont("C:/Windows/Fonts/msyh.ttc");
    if (font_id < 0 || QFontDatabase::applicationFontFamilies(font_id).isEmpty())
      return 2;
    app.setFont(QFont(QFontDatabase::applicationFontFamilies(font_id).front(), 10));
#endif
    app.setStyle("Fusion");
    const bool dark = argc >= 4 && std::string_view(argv[3]) == "dark";
    QPalette palette;
    palette.setColor(QPalette::Window, dark ? QColor(32, 32, 32) : QColor(245, 245, 245));
    palette.setColor(QPalette::WindowText, dark ? Qt::white : Qt::black);
    palette.setColor(QPalette::Base, dark ? QColor(24, 24, 24) : Qt::white);
    palette.setColor(QPalette::AlternateBase, dark ? QColor(40, 40, 40) : QColor(235, 235, 235));
    palette.setColor(QPalette::Text, dark ? Qt::white : Qt::black);
    palette.setColor(QPalette::Button, dark ? QColor(48, 48, 48) : QColor(235, 235, 235));
    palette.setColor(QPalette::ButtonText, dark ? Qt::white : Qt::black);
    palette.setColor(QPalette::Highlight, QColor(0, 120, 215));
    palette.setColor(QPalette::HighlightedText, Qt::white);
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(128, 128, 128));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(128, 128, 128));
    app.setPalette(palette);
    UpdateWindow window;
    window.show();
    window.resize(argc >= 5 ? QString::fromUtf8(argv[4]).toInt() : 400, 320);
    auto step = std::make_shared<int>(std::string_view(argv[1])=="--manual-ui-probe"?4:0);
    auto *timer = new QTimer(&window);
    QObject::connect(timer, &QTimer::timeout, &window, [&] {
      View v;
      Candidate c;
      c.version = {0, 1, 5};
      c.release_tag = "v0.1.5";
      v.candidate = c;
      v.last_check = 1791810000;
      v.last_success = 1791809400;
      const std::array phases{Phase::downloading, Phase::ready, Phase::check_failed,
                              Phase::download_failed,Phase::deferred,Phase::deferred};
      v.phase = phases[static_cast<size_t>(*step % 6)];
      v.received = 42;
      v.total = 100;
      if (v.phase == Phase::check_failed || v.phase == Phase::download_failed)
        v.detail = "更新源拒绝访问，请稍后重试";
      if (v.phase == Phase::deferred) {
        v.error =
            failure("安装目录暂时不可写，请检查安装位置后重试。", ErrorCode::path_not_writable);
        v.detail = "安装目录暂时不可写，请检查安装位置后重试。";
      }
      if(*step==4) {
        v.error=failure("安装文件清单与当前程序不一致，自动更新未执行。当前版本仍可使用。");
        v.error->safe_context["manual_install_required"]="true";
        v.error->safe_context["install_directory"]="C:/Applications/SeriousShot/portable_installation_with_a_long_directory_name/long_directory_for_update_validation/long_directory_for_manual_replacement_validation/SeriousShot-0.1.4-windows-x64_2026-10-14_00-28-50";
        v.detail=v.error->safe_context.at("reason");
      }
      window.set_view(v);
      QApplication::processEvents();
      window.grab().save(out + QString("/update-window-%1.png").arg(*step));
      ++*step;
      if (*step == 6)
        app.quit();
    });
    timer->start(700);
    return app.exec();
  }
  return hdrshot::test::run({
      {"Chinese invalid signatures stay diagnostic on both platforms", [] { invalid_catalog_signature_ui(false); }},
#ifdef Q_OS_MACOS
      {"Chinese Sparkle actions, permission error and explicit retry", [] { sparkle_ui(false); }},
      {"Chinese pending installation, late callbacks and explicit retry", [] { sparkle_pending_ui(false); }},
      {"Language restart remains blocked until installation failure or cancellation is confirmed", [] {
         SparkleFixture t;
         auto &runtime = *t.f.runtime;
         int restarts{};
         const auto restart = [&] { ++restarts; return true; };
         t.busy = true;
         HDRSHOT_CHECK(runtime.request_language_restart(restart) == UiRestartOutcome::busy);
         t.busy = false;
         HDRSHOT_CHECK(runtime.request_language_restart([] { return false; }) == UiRestartOutcome::cancelled);
         t.ready();
         t.begin();
         HDRSHOT_CHECK(runtime.request_language_restart(restart) == UiRestartOutcome::busy);
         t.callbacks.pending();
         HDRSHOT_CHECK(runtime.request_language_restart(restart) == UiRestartOutcome::busy);
         t.approve();
         HDRSHOT_CHECK(!runtime.quit_blocked() && runtime.request_language_restart(restart) == UiRestartOutcome::busy);
         t.callbacks.pending();
         HDRSHOT_CHECK(runtime.request_language_restart(restart) == UiRestartOutcome::busy && !restarts);
         t.fail(failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled));
         HDRSHOT_CHECK(runtime.request_language_restart(restart) == UiRestartOutcome::accepted && restarts == 1);
       }},
      {"Sparkle starts only after explicit consent and never redownloads a deferred package", [] {
         SparkleFixture t;
         t.f.wire.reply_delay_ms = 50;
         t.f.runtime->show_details();
         t.f.await([&] { return t.f.wire.downloads == 1; });
         t.f.runtime->update_window().close();
         t.await_phase(Phase::ready);
         HDRSHOT_CHECK(!t.starts && !t.preflights && !t.f.runtime->quit_blocked());
         t.f.runtime->update_window().close();
         t.await_phase(Phase::deferred);
         t.create_runtime();
         t.ready();
         t.f.runtime->update_window().findChild<QPushButton *>("updateWindowSecondary")->click();
         HDRSHOT_CHECK(!t.starts && !t.preflights && t.view().phase == Phase::deferred);
         t.create_runtime();
         t.ready();
         t.busy = true;
         t.f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         HDRSHOT_CHECK(!t.primary()->isEnabled());
         t.f.runtime->coordinator().install();
         HDRSHOT_CHECK(!t.starts && !t.preflights && !t.f.runtime->barrier_active());
         t.busy = false;
         t.f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         t.f.wire.catalog_status = 304;
         t.begin();
         t.f.runtime->update_window().close();
         t.f.runtime->coordinator().cancel();
         t.f.runtime->coordinator().install();
         t.f.runtime->show_details();
         HDRSHOT_CHECK(t.f.runtime->quit_blocked() && t.f.wire.checks == 4 && t.starts == 1);
         t.callbacks.will_install(); // Out of order: the last check is still mandatory.
         HDRSHOT_CHECK(t.f.runtime->quit_blocked());
         t.approve();
         HDRSHOT_CHECK(t.f.wire.checks == 5 && t.f.wire.downloads == 1 && t.preflights == 1);
       }},
      {"Sparkle rejects unsigned targets, invalid archives, failed preflight and late busy", [] {
         for (int mode = 0; mode != 6; ++mode) {
           SparkleFixture t(mode != 1, mode == 0);
           if (mode == 0) {
             t.f.start();
             t.await_phase(Phase::download_failed);
             HDRSHOT_CHECK(!t.starts && !t.preflights && !t.f.wire.downloads);
             continue;
           }
           t.ready();
           if (mode == 2) t.refuse = true;
           if (mode == 3) t.moved = true;
           if (mode == 4) {
             auto record = t.slot();
             record["generation"] = "42";
             HDRSHOT_CHECK(save_json(t.path("slot.json"), record));
           }
           t.primary()->click();
           if (mode == 5) t.busy = true;
           t.f.await([&] { return t.view().error.has_value(); });
           HDRSHOT_CHECK(!t.starts && !t.manual_calls && !t.quits && !t.f.runtime->quit_blocked());
           HDRSHOT_CHECK(!t.f.runtime->barrier_active() && !QFileInfo::exists(t.path("operation.lock")));
           HDRSHOT_CHECK(t.preflights == ((mode == 2 || mode == 5) ? 1 : 0));
           HDRSHOT_CHECK(t.view().error->safe_context.contains("update_ui_id"));
         }
       }},
      {"Final Sparkle decision rejects withdrawal, changed signature, network, busy or stale receipt", [] {
         for (int mode = 0; mode != 9; ++mode) {
           SparkleFixture t;
           t.ready();
           t.begin();
           if (mode == 0 || mode == 1)
             t.f.wire.catalog = catalog_revision(t.f, 3, false, [mode](auto &payload) {
               auto target = payload["targets"].toArray().first().toObject();
               target["sparkle_feed_signature"] = QString::fromLatin1(QByteArray(64, 'x').toBase64());
               payload["targets"] = mode ? QJsonArray{target} : QJsonArray{};
             });
           if (mode == 2) t.f.wire.catalog = "unverified";
           if (mode == 3) {
             RuntimeTestAccess::metadata_budget(*t.f.runtime, 50);
             t.f.wire.catalog_gate = &t.gate;
           }
           if (mode == 4) t.busy = true;
           if (mode == 5) t.moved = true;
           if (mode == 6) {
             auto record = t.slot();
             record["generation"] = "99";
             HDRSHOT_CHECK(save_json(t.path("slot.json"), record));
           }
           if (mode == 7) {
             QFile payload(t.path("payload.dmg"));
             HDRSHOT_CHECK(payload.open(QIODevice::WriteOnly) && payload.write("bad") == 3);
           }
           if (mode == 8) t.disk_version = {0, 1, 6};
           t.recheck();
           HDRSHOT_CHECK(!*t.reply);
           t.callbacks.will_install();
           HDRSHOT_CHECK(t.f.runtime->quit_blocked() && t.view().phase == Phase::preparing);
           t.fail(t.reply->error());
           HDRSHOT_CHECK(t.view().phase == (mode == 4 ? Phase::deferred : Phase::check_failed));
           HDRSHOT_CHECK(t.starts == 1 && t.f.wire.checks == 3 && !t.quits);
           if (mode == 6) HDRSHOT_CHECK(t.slot()["generation"] == "99");
           if (mode == 0) {
             t.primary()->click();
             t.await_phase(Phase::idle);
             HDRSHOT_CHECK(!t.view().candidate && t.starts == 1);
           }
         }
       }},
      {"A Sparkle handoff cannot proceed without saving its pending receipt", [] {
         SparkleFixture t;
         t.ready();
         t.begin();
         const auto path = t.path("slot.json");
         QFile record(path);
         const auto permissions = record.permissions();
         HDRSHOT_CHECK(record.setPermissions(QFileDevice::ReadOwner));
         t.recheck();
         HDRSHOT_CHECK(record.setPermissions(permissions));
         HDRSHOT_CHECK(!*t.reply && t.reply->error().safe_context.at("update_ui_id") ==
                                      "update.detail.mac.save_failed");
         t.fail(t.reply->error());
         HDRSHOT_CHECK(t.view().phase == Phase::deferred && t.primary()->isEnabled());
         t.begin();
         t.approve();
       }},
      {"A stale install click must not clear a different installation's pending receipt", [] {
         SparkleFixture t;
         t.ready();
         auto foreign = t.slot();
         foreign["owner"] = "another-installation";
         foreign["generation"] = "17";
         QJsonObject marker;
         for (const auto *name : {"owner", "channel", "key", "generation", "version"})
           marker[name] = foreign.value(name);
         foreign["sparkle_handoff"] = marker;
         HDRSHOT_CHECK(save_json(t.path("slot.json"), foreign));
         t.primary()->click();
         t.await_phase(Phase::check_failed);
         HDRSHOT_CHECK(!t.starts && !t.preflights && !t.f.runtime->quit_blocked());
         HDRSHOT_CHECK(t.slot() == foreign);
       }},
      {"Sparkle failure while a catalog reply is queued cannot approve a retry", [] {
         SparkleFixture t;
         t.ready();
         t.begin();
         t.f.wire.catalog_gate = &t.gate;
         bool approved{};
         t.callbacks.recheck([&](auto result) { approved = result && result.value(); });
         t.f.await([&] { return t.f.wire.checks == 3; });
         t.fail(failure("mac_sparkle_timeout"));
         t.gate = true;
         t.begin();
         HDRSHOT_CHECK(!approved && t.f.runtime->quit_blocked() && !t.slot().contains("sparkle_handoff"));
         t.approve();
         HDRSHOT_CHECK(!approved && t.starts == 2);
       }},
      {"Canceled, failed and late Sparkle callbacks cannot authorize another session", [] {
         SparkleFixture t;
         t.ready();
         t.begin();
         auto first = t.callbacks;
         t.fail(failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled));
         HDRSHOT_CHECK(t.view().phase == Phase::deferred && t.primary()->isEnabled());
         t.begin();
         first.failed(failure("mac_sparkle_failed"));
         first.will_install();
         int declined{};
         first.recheck([&](auto result) { if (!result) ++declined; });
         HDRSHOT_CHECK(declined == 1 && t.f.runtime->quit_blocked() && t.starts == 2);
         t.approve();
         t.callbacks.will_install();
         t.fail(failure("mac_sparkle_failed"));
         HDRSHOT_CHECK(t.view().phase == Phase::deferred && t.primary()->isEnabled());
         t.begin();
         t.approve();
         HDRSHOT_CHECK(t.f.wire.downloads == 1 && t.starts == 3);
       }},
      {"Sparkle destructor declines a pending check, releases lock and ignores late callbacks", [] {
         SparkleFixture t;
         t.ready();
         t.begin();
         t.f.wire.catalog_gate = &t.gate;
         int declined{};
         t.callbacks.recheck([&](auto result) { if (!result) ++declined; });
         t.f.await([&] { return t.f.wire.checks == 3; });
         QElapsedTimer elapsed;
         elapsed.start();
         t.f.runtime.reset();
         HDRSHOT_CHECK(elapsed.elapsed() < 2000 && declined == 1);
         t.callbacks.pending();
         t.callbacks.will_install();
         t.callbacks.failed(failure("mac_sparkle_failed"));
         t.callbacks.recheck([&](auto result) { if (!result) ++declined; });
         HDRSHOT_CHECK(declined == 2 && !t.quits && !QFileInfo::exists(t.path("operation.lock")));
         HDRSHOT_CHECK(!t.slot().contains("sparkle_handoff"));
       }},
      {"Sparkle startup confirms only a matching ready installation; old versions ask again", [] {
         for (int mode = 0; mode != 6; ++mode) {
           SparkleFixture t;
           t.ready();
           t.begin();
           t.approve();
           t.f.runtime.reset();
           if (mode != 1) t.disk_version = t.f.identity.version = t.f.c.version;
           if (mode == 2) t.f.identity.install = "another-installation";
           if (mode >= 3) {
             auto record = t.slot();
             if (mode == 3) record["channel"] = "stable";
             if (mode == 4) record["generation"] = "22";
             if (mode == 5) record["key"] = "different";
             HDRSHOT_CHECK(save_json(t.path("slot.json"), record));
           }
           t.create_runtime(); // Constructing an app alone is not readiness.
           HDRSHOT_CHECK(t.slot().contains("sparkle_handoff") && QFileInfo::exists(t.path("payload.dmg")));
           t.f.start();
           if (mode == 1) {
             t.await_phase(Phase::ready);
             HDRSHOT_CHECK(t.view().error.has_value() && t.starts == 1 && !t.f.runtime->quit_blocked());
             HDRSHOT_CHECK(t.f.wire.downloads == 1 && !t.slot().contains("sparkle_handoff"));
             t.begin();
             t.approve();
             continue;
           }
           t.f.await([&] { return t.view().phase == Phase::idle && t.view().last_success > 0; });
           HDRSHOT_CHECK(t.slot().contains("sparkle_handoff") == (mode != 0));
           HDRSHOT_CHECK(QFileInfo::exists(t.path("payload.dmg")) == (mode != 0));
           HDRSHOT_CHECK(t.slot()["phase"] == (mode ? "ready" : "empty"));
         }
       }},
#endif
      {"Chinese rollback keeps version, distinct reason and native error", rollback_details},
      {"one settings details click immediately checks and repeated click shares task", [] {
         Fixture f; f.wire.catalog_delay_ms = 50;
         f.runtime->show_details();
         HDRSHOT_CHECK(f.runtime->update_window().isVisible());
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase == Phase::checking);
         f.runtime->show_details();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         HDRSHOT_CHECK(f.wire.checks == 1 && f.wire.downloads == 1);
       }},

      {"manual fallback opens package with selectable concrete instructions",[] {
        UpdateWindow w;View v;v.phase=Phase::deferred;Candidate c;c.version={0,1,5};v.candidate=c;
        v.error=failure("安装文件清单与当前程序不一致，当前版本仍可使用。");
        v.error->safe_context["manual_install_required"]="true";
        v.error->safe_context["install_directory"]="C:/Apps/SeriousShot";
        v.detail=v.error->safe_context.at("reason");int opened=0,installed=0;
        w.open_manual=[&]{++opened;};w.install=[&]{++installed;};w.set_view(v);
        auto* button=w.findChild<QPushButton*>("updateWindowPrimary");
        HDRSHOT_CHECK(button->text()==QStringLiteral("打开安装包"));button->click();
        HDRSHOT_CHECK(opened==1 && installed==0);
        auto* detail=w.findChild<QLabel*>("updateWindowDetail");
        HDRSHOT_CHECK(detail->text().contains("从托盘退出") && detail->text().contains("C:/Apps/SeriousShot"));
        HDRSHOT_CHECK(detail->textInteractionFlags() & Qt::TextSelectableByMouse);
      }},
      {"missing manual package offers redownload instead of install",[] {
        Fixture f;
        f.runtime->coordinator().manual_open_result(Result<bool,Error>::failure(
          failure("安装包已缺失，请重新下载。",ErrorCode::object_not_found)));
        const auto& view=f.runtime->coordinator().view();
        HDRSHOT_CHECK(view.phase==Phase::download_failed);
        auto& window=f.runtime->update_window();window.set_view(view);
        HDRSHOT_CHECK(window.findChild<QPushButton*>("updateWindowPrimary")->text()==QStringLiteral("重试"));
      }},
      {"window close semantics native chrome errors wrapping and release tag",
       [] {
         UpdateWindow w;
         int later = 0, cancel = 0, install = 0;
         w.later = [&] { ++later; };
         w.cancel = [&] { ++cancel; };
         w.install = [&] { ++install; };
         View v;
         v.phase = Phase::downloading;
         v.received = 42;
         v.total = 100;
         w.set_view(v);
         w.show();
         w.close();
         HDRSHOT_CHECK(later == 0 && cancel == 0 && !w.isVisible());
         HDRSHOT_CHECK(!(w.windowFlags() & Qt::FramelessWindowHint));
         HDRSHOT_CHECK(w.findChild<QLabel *>("updateWindowDetail")->text() ==
                       QStringLiteral("关闭此窗口后下载不会停止。"));
         v.phase = Phase::deferred;
         Candidate c;
         c.version = {0, 1, 5};
         c.release_tag = "v0.1.5";
         v.candidate = c;
         v.error = failure("目录不可写", ErrorCode::path_not_writable);
         v.detail = "目录不可写";
         w.set_view(v);
         HDRSHOT_CHECK(w.findChild<QLabel *>("updateWindowDetail")->text().contains("目录不可写"));
         w.findChild<QPushButton *>("updateWindowPrimary")->click();
         HDRSHOT_CHECK(install == 1);
         QUrl url;
         w.set_release_page_opener([&](const QUrl &u) {
           url = u;
           return true;
         });
         w.findChild<QPushButton *>("openReleasesButton")->click();
         HDRSHOT_CHECK(url.path() == "/OverDriveHuang/SeriousShot/releases");
         HDRSHOT_CHECK(w.findChild<QPushButton *>("openReleasesButton")->text() == QStringLiteral("前往官网下载 ↗"));
         w.show();
         w.close();
         HDRSHOT_CHECK(later == 1);
         v.error.reset();
         w.set_view(v);
         HDRSHOT_CHECK(w.findChild<QLabel *>("updateWindowStatus")->text() ==
                       QStringLiteral("新版本已下载，是否安装？"));
         v.phase = Phase::check_failed;
         v.detail = std::string(300, 'X');
         w.set_view(v);
         w.resize(400, 300);
         w.show();
         QApplication::processEvents();
         auto *label = w.findChild<QLabel *>("updateWindowStatus");
         HDRSHOT_CHECK(label->height() >= label->heightForWidth(label->width()));
       }},
      {"preparing shutdown never joins worker waiting synchronously for GUI",
       [] {
         Fixture f;
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         std::atomic_bool entered{false};
         RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<DelayedInstaller>(entered));
         auto state = read_json(f.dir.path() + "/slot.json");
         Receipt receipt{f.c.key(), state.value()["generation"].toString().toULongLong()};
         f.runtime->install(f.c, receipt, [](auto) {});
         f.await([&] { return entered.load(); });
         QElapsedTimer timer;
         timer.start();
         f.runtime.reset();
         HDRSHOT_CHECK(timer.elapsed() < 3000);
       }},
      {"shared signed cache cannot be downgraded by another Runtime",
       [] {
         std::atomic_bool release_new{false}, release_stale{false};
         Fixture f;
         f.identity.version = f.c.version;
         Wire stale;
         stale.catalog_gate = &release_stale;
         f.wire.catalog_gate = &release_new;
         stale.catalog = catalog_revision(f, 1);
         f.wire.catalog = catalog_revision(f, 2);
         auto b = std::make_unique<Runtime>(
             f.identity, std::make_unique<Installer>(), [] { return true; }, [] { return false; });
         RuntimeTestAccess::configure(*b, f.trust, f.dir.path(), stale);
         bool first = false, second = false, accepted = false;
         f.runtime->check(f.identity, [&](auto r) {
           HDRSHOT_CHECK(r);
           first = true;
         });
         // The first initial read lock is released before starting the second
         // request. Both HTTP replies remain in flight with the old cache.
         f.await([&] { return f.wire.checks == 1; });
         b->check(f.identity, [&](auto r) {
           accepted = bool(r);
           second = true;
         });
         f.await([&] { return stale.checks == 1; });
         release_new = true;
         f.await([&] { return first; });
         release_stale = true;
         f.await([&] { return first && second; });
         auto cache = read_json(f.dir.path() + "/cache.json");
         auto verified = verify_catalog(
             QByteArray::fromBase64(cache.value()["envelope"].toString().toLatin1()), f.trust);
         HDRSHOT_CHECK(!accepted && verified.value().revision == 2);
       }},
      {"same revision different signed bytes rejected",
       [] {
         Fixture f;
         f.identity.version = f.c.version;
         f.wire.catalog = catalog_revision(f, 2);
         bool finished = false;
         f.runtime->check(f.identity, [&](auto r) {
           HDRSHOT_CHECK(r);
           finished = true;
         });
         f.await([&] { return finished; });
         const auto original = read_json(f.dir.path() + "/cache.json").value();
         f.wire.catalog = catalog_revision(f, 2, true);
         finished = false;
         bool accepted = true;
         f.runtime->check(f.identity, [&](auto r) {
           accepted = bool(r);
           finished = true;
         });
         f.await([&] { return finished; });
         HDRSHOT_CHECK(!accepted && read_json(f.dir.path() + "/cache.json").value() == original);
       }},
      {"clean completion automatically creates the install question without an "
       "opened window",
       [] {
         Fixture f;
         RuntimeTestAccess::idle(*f.runtime);
         f.start();
         f.await([&] { return f.runtime->update_window().isVisible(); });
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase == Phase::ready &&
                       f.runtime->coordinator().view().prompted);
         auto &w = f.runtime->update_window();
         HDRSHOT_CHECK(w.findChild<QLabel *>("updateWindowStatus")->text() ==
                       QStringLiteral("新版本已下载，是否安装？"));
         w.close();
         for (int i = 0; i < 3; ++i)
           f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         HDRSHOT_CHECK(!w.isVisible());
       }},
      {"persisted manual transaction checks remotely then reuses mounted package", [] {
         Fixture f; f.start();
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready;});
         f.runtime.reset();
         auto record=read_json(f.dir.path()+"/slot.json").value();
         record["phase"]="manual_pending"; record["mount"]="fixture-mounted";
         HDRSHOT_CHECK(save_json(f.dir.path()+"/slot.json",record));
         std::atomic<int> cancels{};
         f.runtime=std::make_unique<Runtime>(f.identity,std::make_unique<ResourceInstaller>(cancels,false),
             []{return false;},[]{return false;});
         RuntimeTestAccess::configure(*f.runtime,f.trust,f.dir.path(),f.wire);
         f.wire.catalog_delay_ms=50; f.start();
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::checking;});
         HDRSHOT_CHECK(!RuntimeTestAccess::has_confirmation(*f.runtime));
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready;});
         HDRSHOT_CHECK(f.wire.checks==2 && f.wire.downloads==1 && cancels==0);
         HDRSHOT_CHECK(RuntimeTestAccess::has_confirmation(*f.runtime));
         HDRSHOT_CHECK(read_json(f.dir.path()+"/slot.json").value()==record);
       }},
      {"manual resource replacement releases owned mount and protects refused or foreign mount", [] {
         // 0 missing, 1 damaged, 2 new candidate, 3 release failure, 4 foreign mount, 5 foreign ready.
         for(int mode=0;mode<6;++mode) {
           Fixture f; f.start();
           f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready;});
           f.runtime.reset();
           auto record=read_json(f.dir.path()+"/slot.json").value();
           record["phase"]=mode==5?"ready":"manual_pending"; record["mount"]="fixture-mounted";
           if(mode>=4)record["owner"]="foreign-owner";
           HDRSHOT_CHECK(save_json(f.dir.path()+"/slot.json",record));
           if(mode==0)HDRSHOT_CHECK(QFile::remove(f.dir.path()+"/payload.dmg"));
           if(mode==1) { QFile payload(f.dir.path()+"/payload.dmg"); HDRSHOT_CHECK(payload.open(QIODevice::WriteOnly)); payload.write("damaged"); }
           if(mode==2 || mode==3)f.wire.catalog=catalog_revision(f,2,false,[](QJsonObject &p){
             auto ts=p["targets"].toArray();auto t=ts[0].toObject();t["version"]="0.1.6";t["release_tag"]="v0.1.6";
             t["asset_url"]="https://github.com/OverDriveHuang/SeriousShot/releases/download/v0.1.6/fixture.dmg";
             ts[0]=t;p["targets"]=ts;
           });
           std::atomic<int> cancels{};
           f.runtime=std::make_unique<Runtime>(f.identity,std::make_unique<ResourceInstaller>(cancels,mode==3),
               []{return true;},[]{return false;});
           RuntimeTestAccess::configure(*f.runtime,f.trust,f.dir.path(),f.wire);
           f.wire.before_download=[&] {
             const auto saved=read_json(f.dir.path()+"/slot.json").value();
             HDRSHOT_CHECK(saved["phase"]=="downloading" && !saved.contains("mount"));
             HDRSHOT_CHECK(!QFileInfo::exists(f.dir.path()+"/payload.dmg"));
             HDRSHOT_CHECK(cancels==(mode==5?0:1));
           };
           f.start(); const bool blocked=mode==3 || mode==4;
           f.await([&]{return f.runtime->coordinator().view().phase==(blocked?Phase::cleanup_blocked:Phase::ready);});
           const auto after=read_json(f.dir.path()+"/slot.json").value();
           HDRSHOT_CHECK(f.wire.checks==2 && f.wire.downloads==(blocked?1:2));
           HDRSHOT_CHECK(cancels==(mode==4 || mode==5?0:1));
           if(blocked) {
             HDRSHOT_CHECK(after==record && QFileInfo(f.dir.path()+"/payload.dmg").size()==qint64(f.c.asset_size));
             HDRSHOT_CHECK(!RuntimeTestAccess::has_confirmation(*f.runtime));
             if(mode==3)HDRSHOT_CHECK(f.runtime->coordinator().view().detail=="fixture detach refused");
           } else {
             HDRSHOT_CHECK(after["phase"]=="ready" && !after.contains("mount"));
             HDRSHOT_CHECK(after["generation"].toString().toULongLong()==record["generation"].toString().toULongLong()+1);
             HDRSHOT_CHECK(hash_file(f.dir.path()+"/payload.dmg").value().toStdString()==f.c.sha256);
           }
         }
       }},
      {"close during manual open preserves token and hidden completion result", [] {
         for(bool fail:{false,true}) {
           Fixture f; f.start();
           f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready;});
           RuntimeTestAccess::idle(*f.runtime);
           std::atomic_bool entered{}, gate{};
           struct Release { std::atomic_bool &g; ~Release(){g=true;} } release{gate};
           RuntimeTestAccess::replace_native(*f.runtime,std::make_unique<OpenGateInstaller>(entered,gate,fail));
           f.runtime->coordinator().manual_open_result(Result<bool,Error>::failure(failure("manual fallback")));
           auto &w=f.runtime->update_window(); w.show();
           const auto token=f.runtime->coordinator().view().generation;
           w.open_manual(); f.await([&]{return entered.load();});
           HDRSHOT_CHECK(f.runtime->update_operation_active()); w.close();
           HDRSHOT_CHECK(f.runtime->coordinator().view().generation==token && !w.isVisible());
           const auto checks=f.wire.checks.load();
           f.runtime->show_details(); HDRSHOT_CHECK(w.isVisible() && f.wire.checks==checks);
           w.close(); gate=true;
           f.await([&]{return !f.runtime->update_operation_active();});
           HDRSHOT_CHECK(!w.isVisible() && f.runtime->coordinator().view().generation==token);
           const auto &v=f.runtime->coordinator().view();
           HDRSHOT_CHECK(v.phase==(fail?Phase::deferred:Phase::manual_pending));
           HDRSHOT_CHECK(v.detail.find(fail?"fixture open result preserved":"安装包已打开")!=std::string::npos);
         }
       }},
      {"Later is reloaded across runtime restart and active install remains "
       "available",
       [] {
         Fixture f;
         RuntimeTestAccess::idle(*f.runtime);
         f.start();
         f.await([&] { return f.runtime->update_window().isVisible(); });
         f.runtime->update_window().close();
         f.runtime.reset();
         f.runtime = std::make_unique<Runtime>(
             f.identity, std::make_unique<Installer>(), [] { return false; }, [] { return false; });
         RuntimeTestAccess::configure(*f.runtime, f.trust, f.dir.path(), f.wire);
         f.start();
         f.await([&] { return f.runtime->update_window().isVisible(); });
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase == Phase::ready &&
                       f.runtime->coordinator().view().prompted && f.wire.downloads == 1);
         f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         f.runtime->update_window().findChild<QPushButton *>("updateWindowPrimary")->click();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::manual_pending; });
         HDRSHOT_CHECK(f.wire.downloads == 1);
       }},
      {"single owned window close consumes Later for one round and stale confirmation is "
       "cleared",
       [] {
         Fixture f;
         RuntimeTestAccess::idle(*f.runtime);
         auto &window = f.runtime->update_window();
         f.runtime->show_details();
         HDRSHOT_CHECK(&window == &f.runtime->update_window());
         f.start();
         f.await([&] {
           return f.runtime->coordinator().view().phase == Phase::ready &&
                  f.runtime->coordinator().view().prompted;
         });
         window.close();
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase == Phase::deferred &&
                       !window.isVisible());
         f.runtime->coordinator().trigger(100, false, true);
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready &&
                             RuntimeTestAccess::has_confirmation(*f.runtime); });
         window.findChild<QPushButton *>("updateWindowPrimary")->click();
         f.await([&] {
           auto v = f.runtime->coordinator().view();
           return v.phase == Phase::manual_pending;
         });
         HDRSHOT_CHECK(f.wire.downloads == 1);
       }},
      {"install failure appears in child window and retry needs a new explicit "
       "click",
       [] {
         Fixture f;
         RuntimeTestAccess::idle(*f.runtime);
         int calls = 0;
         RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<FailedInstaller>(calls));
         f.start();
         f.await([&] {
           return f.runtime->coordinator().view().phase == Phase::ready &&
                  f.runtime->update_window().isVisible();
         });
         auto *button = f.runtime->update_window().findChild<QPushButton *>("updateWindowPrimary");
         button->click();
         f.await([&] { return f.runtime->coordinator().view().error.has_value(); });
         HDRSHOT_CHECK(calls == 1 && f.runtime->update_window()
                                         .findChild<QLabel *>("updateWindowDetail")
                                         ->text()
                                         .contains("安装目录不可写"));
         QApplication::processEvents();
         HDRSHOT_CHECK(calls == 1);
         button->click();
         f.await([&] { return calls == 2 && f.runtime->coordinator().view().error.has_value(); });
       }},
      {"download presentation close keeps work and busy completion defers "
       "activation",
       [] {
         Fixture f;
         f.wire.reply_delay_ms = 100;
         f.start();
         auto &w = f.runtime->update_window();
         w.show();
         w.close();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         HDRSHOT_CHECK(!w.isVisible() && f.wire.downloads == 1 &&
                       !f.runtime->coordinator().view().prompted);
         RuntimeTestAccess::idle(*f.runtime);
         f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         f.await([&] { return w.isVisible(); });
         HDRSHOT_CHECK(f.runtime->coordinator().view().prompted);
       }},
      {"visible ready nonmodal window follows busy transitions",
       [] {
         Fixture f;
         bool busy = false;
         RuntimeTestAccess::busy_callback(*f.runtime, [&] { return busy; });
         f.start();
         f.await([&] {
           return f.runtime->update_window().isVisible() &&
                  f.runtime->coordinator().view().phase == Phase::ready;
         });
         auto *button = f.runtime->update_window().findChild<QPushButton *>("updateWindowPrimary");
         HDRSHOT_CHECK(button->isEnabled());
         busy = true;
         f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         HDRSHOT_CHECK(!button->isEnabled());
         busy = false;
         f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         HDRSHOT_CHECK(button->isEnabled());
       }},
#ifdef Q_OS_MACOS
      {"manual handoff blocks new work, checks late busy, releases barrier on "
       "refusal",
       [] {
         Fixture f;
         std::atomic_bool entered{false}, busy{false};
         int quits = 0;
         RuntimeTestAccess::busy_callback(*f.runtime, [&] { return busy.load(); });
         RuntimeTestAccess::quit_callback(*f.runtime, [&] {
           ++quits;
           return false;
         });
         RuntimeTestAccess::replace_native(*f.runtime,
                                           std::make_unique<ExitingManualInstaller>(entered));
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         f.wire.release_delay_ms = 100;
         f.runtime->coordinator().install();
         HDRSHOT_CHECK(f.runtime->barrier_active());
         f.await([&] { return entered.load(); });
         busy = true;
         f.await([&] { return f.runtime->coordinator().view().error.has_value(); });
         HDRSHOT_CHECK(quits == 0 && !f.runtime->barrier_active() &&
                       f.runtime->coordinator().view().phase == Phase::deferred);
         busy = false;
         entered = false;
         f.runtime->coordinator().install();
         HDRSHOT_CHECK(f.runtime->barrier_active());
         f.await([&] { return f.runtime->coordinator().view().error.has_value(); });
         HDRSHOT_CHECK(quits == 1 && !f.runtime->barrier_active());
       }},
      {"normal handoff owner destruction drains worker without dangling "
       "completion",
       [] {
         Fixture f;
         std::atomic_bool entered{false};
         int completions = 0;
         RuntimeTestAccess::idle(*f.runtime);
         RuntimeTestAccess::replace_native(*f.runtime,
                                           std::make_unique<ExitingManualInstaller>(entered));
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         const auto state = read_json(f.dir.path() + "/slot.json");
         Receipt receipt{f.c.key(), state.value()["generation"].toString().toULongLong()};
         RuntimeTestAccess::quit_callback(*f.runtime, [&] {
           f.runtime.reset();
           return true;
         });
         QElapsedTimer deadline;
         deadline.start();
         f.runtime->install(f.c, receipt, [&](auto) { ++completions; });
         f.await([&] { return !f.runtime; });
         HDRSHOT_CHECK(deadline.elapsed() < 3000 && completions == 0 &&
                       QFileInfo::exists(f.dir.path() + "/payload.dmg"));
       }},
#endif
      {"aborted redirect never starts another download", [] {
         Fixture f; f.wire.redirects=1; f.wire.reply_delay_ms=100; f.wire.abort_redirect=true;
         f.start();
         f.await([&] { const auto p=f.runtime->coordinator().view().phase;
           return p==Phase::download_failed || p==Phase::ready; });
         HDRSHOT_CHECK(f.wire.downloads==1);
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase==Phase::download_failed);
         HDRSHOT_CHECK(!QFileInfo::exists(f.dir.path()+"/payload.dmg"));
       }},
      {"aborted 304 never authenticates a successful check", [] {
         Fixture f;f.start();
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready;});
         f.runtime->coordinator().later();
         f.wire.catalog_status=304;f.wire.catalog.clear();f.wire.abort_catalog=true;
         f.wire.catalog_delay_ms=100;
         f.runtime->coordinator().trigger(200,false,true);
         f.await([&]{auto p=f.runtime->coordinator().view().phase;
           return p==Phase::check_failed || p==Phase::deferred;});
         HDRSHOT_CHECK(f.runtime->coordinator().view().phase==Phase::check_failed);
       }},
      {"download total deadline survives redirects",
       [] {
         Fixture f;
         f.wire.redirects = 2;
         // Leave enough room for native durable state writes and Windows
         // timer scheduling, while the second reply still exceeds the one
         // total deadline. A reset-per-redirect implementation reaches GET3.
         f.wire.reply_delay_ms = 650;
         RuntimeTestAccess::download_budget(*f.runtime, 1000);
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::download_failed; });
         HDRSHOT_CHECK(f.wire.downloads == 2 && !QFileInfo::exists(f.dir.path() + "/payload.dmg"));
       }},
      {"Qt TLS backend available",
       [] {
         HDRSHOT_CHECK(QSslSocket::supportsSsl());
         HDRSHOT_CHECK(!QSslSocket::availableBackends().isEmpty());
       }},
      {"signed catalog without Release API and bounded stream to single file",
       [] {
         Fixture f;
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         HDRSHOT_CHECK(f.wire.checks == 1 && f.wire.releases == 0 && f.wire.downloads == 1);
         HDRSHOT_CHECK(f.wire.max_read <= 1024 * 1024);
         auto state = read_json(f.dir.path() + "/slot.json");
         HDRSHOT_CHECK(state && state.value()["phase"] == "ready");
         HDRSHOT_CHECK(QFileInfo(f.dir.path() + "/payload.dmg").size() == 8 * 1024 * 1024);
         HDRSHOT_CHECK(!QFileInfo::exists(f.dir.path() + "/payload.part"));
       }},
      {"304 reuses only authenticated cache and records successful check",
       [] {
         Fixture f;
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         f.runtime->coordinator().later();
         f.wire.catalog_status = 304;
         f.wire.catalog.clear();
         f.runtime->coordinator().trigger(200, false, true);
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         HDRSHOT_CHECK(f.wire.checks == 2 && f.wire.downloads == 1);
         auto state = read_json(f.dir.path() + "/state.json");
         HDRSHOT_CHECK(state && state.value().contains("last_check") &&
                       state.value().contains("last_success"));
       }},
      {"HTTP 200 empty body is failure, never cached success",
       [] {
         Fixture f;
         f.wire.catalog.clear();
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
         HDRSHOT_CHECK(f.wire.downloads == 0 && f.wire.checks == 1);
       }},
      {"HTTP 304 without authenticated cache fails",
       [] {
         Fixture f;
         f.wire.catalog_status = 304;
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
         HDRSHOT_CHECK(f.wire.downloads == 0);
       }},
      {"403 needs response header evidence before claiming rate limit", [] {
         for (const bool limited : {false, true}) {
           Fixture f; f.wire.catalog_status = 403; f.wire.rate_limit_header = limited;
           bool done = false; std::string reason;
           f.runtime->check(f.identity, [&](auto result) {
             HDRSHOT_CHECK(!result); reason = result.error().safe_context.at("reason"); done = true;
           });
           f.await([&] { return done; });
           HDRSHOT_CHECK(reason == (limited ? "更新源限流，请稍后重试" : "更新源拒绝访问，请稍后重试"));
         }
       }},
      {"API access denied is irrelevant to catalog download and install", [] {
         Fixture f; f.wire.release_status = 403;
         int calls = 0;
         RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<FailedInstaller>(calls));
         f.start(); f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         RuntimeTestAccess::idle(*f.runtime);
         f.runtime->coordinator().install();
         f.await([&] { return calls == 1 && f.runtime->coordinator().view().phase == Phase::deferred; });
         HDRSHOT_CHECK(f.wire.checks == 2 && f.wire.releases == 0 && f.wire.downloads == 1);
       }},
      {"unchanged candidate installation receives freshly signed revision", [] {
         Fixture f; QByteArray captured;
         RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<CapturingInstaller>(captured));
         f.start(); f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         f.wire.catalog = catalog_revision(f, 2);
         const auto expected = f.wire.catalog;
         RuntimeTestAccess::idle(*f.runtime); f.runtime->coordinator().install();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::deferred; });
         HDRSHOT_CHECK(captured == expected && !f.runtime->barrier_active());
       }},
      {"withdrawal leaves retry route and successful empty check clears error", [] {
         Fixture f;
         f.start(); f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
         f.wire.catalog = catalog_revision(f, 2, false, [](QJsonObject &p) { p["targets"] = QJsonArray{}; });
         RuntimeTestAccess::idle(*f.runtime); f.runtime->coordinator().install();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
         f.runtime->coordinator().trigger(200, false, true);
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::idle; });
         HDRSHOT_CHECK(!f.runtime->coordinator().view().error && !f.runtime->coordinator().view().candidate);
         HDRSHOT_CHECK(f.wire.downloads == 1 && f.wire.releases == 0);
       }},
      {"login startup stays silent across automatic ready and later ticks until user interaction", [] {
         Fixture f;
         f.runtime->set_interactive_presentation_enabled(false);
         RuntimeTestAccess::idle(*f.runtime);
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready &&
                             RuntimeTestAccess::has_confirmation(*f.runtime); });
         for (int tick = 0; tick < 20; ++tick) {
           f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch() + tick);
           QApplication::processEvents();
           HDRSHOT_CHECK(!RuntimeTestAccess::has_window(*f.runtime));
           HDRSHOT_CHECK(RuntimeTestAccess::has_confirmation(*f.runtime));
           HDRSHOT_CHECK(!f.runtime->busy());
         }
         f.runtime->allow_interactive_presentation();
         HDRSHOT_CHECK(RuntimeTestAccess::has_window(*f.runtime));
         HDRSHOT_CHECK(f.runtime->update_window().isVisible());
         HDRSHOT_CHECK(RuntimeTestAccess::has_confirmation(*f.runtime));
         f.runtime->update_window().hide();
         f.runtime->allow_interactive_presentation();
         HDRSHOT_CHECK(!f.runtime->update_window().isVisible());
         f.runtime->show_details();
         HDRSHOT_CHECK(f.runtime->update_window().isVisible());
         f.runtime->update_window().later();
         HDRSHOT_CHECK(!RuntimeTestAccess::has_confirmation(*f.runtime));
       }},
      {"login startup checks ready and manual pending without presentation on later ticks", [] {
         for (bool pending : {false, true}) {
           Fixture f;
           f.runtime->set_interactive_presentation_enabled(false);
           RuntimeTestAccess::idle(*f.runtime);
           f.start();
           f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
           f.runtime.reset();
           if (pending) {
             auto record = read_json(f.dir.path() + "/slot.json").value();
             record["phase"] = "manual_pending";
             record["mount"] = "/Volumes/isolated-unmounted-fixture";
             HDRSHOT_CHECK(save_json(f.dir.path() + "/slot.json", record));
           }
           f.runtime = std::make_unique<Runtime>(f.identity, std::make_unique<Installer>(),
               [] { return false; }, [] { return false; });
           f.runtime->set_interactive_presentation_enabled(false);
           RuntimeTestAccess::configure(*f.runtime, f.trust, f.dir.path(), f.wire);
           f.start();
           f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
           for(int tick=0;tick<20;++tick) {
             f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch()+tick);
             QApplication::processEvents();
             HDRSHOT_CHECK(!RuntimeTestAccess::has_window(*f.runtime));
             HDRSHOT_CHECK(!f.runtime->busy());
           }
           HDRSHOT_CHECK(RuntimeTestAccess::has_confirmation(*f.runtime));
           HDRSHOT_CHECK(f.wire.downloads == 1);
           f.runtime->allow_interactive_presentation();
           HDRSHOT_CHECK(f.runtime->update_window().isVisible());
         }
       }},
      {"login startup errors never create a foreground window", [] {
         Fixture f; f.wire.catalog_status = 403;
         f.runtime->set_interactive_presentation_enabled(false);
         f.start();
         f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
         for(int tick=0;tick<10;++tick)f.runtime->coordinator().tick(200+tick);
         HDRSHOT_CHECK(!RuntimeTestAccess::has_window(*f.runtime));
         f.runtime->show_details();
         HDRSHOT_CHECK(f.runtime->update_window().isVisible());
       }},
      {"installation requires current authenticated catalog even with ready package", [] {
         for (int mode = 0; mode < 7; ++mode) {
           Fixture f; int calls = 0;
           RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<FailedInstaller>(calls));
           f.start(); f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
           if (mode == 0) f.wire.catalog_status = 403;
           if (mode == 1) f.wire.catalog = "invalid signature";
           if (mode == 2) f.wire.catalog = catalog_revision(f, 0);
           if (mode == 3) f.wire.catalog = catalog_revision(f, 1, true);
           if (mode == 4) { f.wire.catalog_status = 304; f.wire.catalog.clear(); }
           if (mode == 5) { f.wire.catalog_status = 304; f.wire.catalog.clear();
                           HDRSHOT_CHECK(QFile::remove(f.dir.path() + "/cache.json")); }
           if (mode == 6) { RuntimeTestAccess::metadata_budget(*f.runtime, 30); f.wire.catalog_delay_ms = 100; }
           RuntimeTestAccess::idle(*f.runtime); f.runtime->coordinator().install();
           f.await([&] { return f.runtime->coordinator().view().phase ==
                             (mode == 4 ? Phase::deferred : Phase::check_failed); });
           HDRSHOT_CHECK(calls == (mode == 4 ? 1 : 0));
           HDRSHOT_CHECK(!f.runtime->barrier_active() && f.wire.releases == 0);
         }
       }},
      {"install rechecks every signed candidate field and releases barrier", [] {
         for (int mode = 0; mode < 11; ++mode) {
           Fixture f; int calls = 0;
           RuntimeTestAccess::replace_native(*f.runtime, std::make_unique<FailedInstaller>(calls));
           f.start(); f.await([&] { return f.runtime->coordinator().view().phase == Phase::ready; });
           f.wire.catalog = catalog_revision(f, 2, false, [mode](QJsonObject &p) {
             auto ts = p["targets"].toArray(); auto t = ts[0].toObject();
             switch (mode) {
             case 0: p["targets"] = QJsonArray{}; return;
             case 1: t["sha256"] = QString(64, 'a'); break;
             case 2: t["asset_size"] = t["asset_size"].toDouble() + 1; break;
             case 3: t["asset_url"] = t["asset_url"].toString() + "?changed=1"; break;
             case 4: t["prerelease"] = true; break;
             case 5: t["minimum_os"] = "99.0.0"; break;
             case 6: t["installer_protocol"] = 2; break;
             case 7: t["release_id"] = 999; break;
             case 8: t["asset_id"] = 999; break;
             case 9: t["version"] = "0.1.6"; t["release_tag"] = "v0.1.6"; break;
             case 10: t["asset_name"] = "changed.dmg";
                      t["asset_url"] = "https://github.com/OverDriveHuang/SeriousShot/releases/download/v0.1.5/changed.dmg"; break;
             }
             ts[0] = t; p["targets"] = ts;
           });
           RuntimeTestAccess::idle(*f.runtime); f.runtime->coordinator().install();
           f.await([&] { return f.runtime->coordinator().view().phase == Phase::check_failed; });
           HDRSHOT_CHECK(calls == 0 && !f.runtime->barrier_active() && f.wire.releases == 0);
           f.runtime->coordinator().tick(300);
           HDRSHOT_CHECK(calls == 0);
         }
       }},
      {"missing Ready package repairs after fresh check and asks once in the new round", [] {
         Fixture f; RuntimeTestAccess::idle(*f.runtime); f.start();
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready &&
                            RuntimeTestAccess::has_confirmation(*f.runtime);});
         const auto first=RuntimeTestAccess::confirmation_generation(*f.runtime);
         f.runtime->update_window().close();
         HDRSHOT_CHECK(!RuntimeTestAccess::has_confirmation(*f.runtime));
         HDRSHOT_CHECK(QFile::remove(f.dir.path()+"/payload.dmg"));
         f.runtime->show_details();
         f.await([&]{return f.runtime->coordinator().view().phase==Phase::ready &&
                            RuntimeTestAccess::has_confirmation(*f.runtime);});
         const auto second=RuntimeTestAccess::confirmation_generation(*f.runtime);
         HDRSHOT_CHECK(f.wire.checks==2 && f.wire.downloads==2 && second>first);
         for(int n=0;n<10;++n)f.runtime->coordinator().tick(QDateTime::currentSecsSinceEpoch());
         HDRSHOT_CHECK(RuntimeTestAccess::confirmation_generation(*f.runtime)==second && f.wire.checks==2);
       }},
  });
}

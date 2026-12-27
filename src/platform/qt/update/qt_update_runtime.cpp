#include "platform/qt/update/qt_update_runtime.hpp"
#include "platform/qt/update/application_paths.hpp"
#include "core/build_metadata.hpp"
#include "ui/qt/settings_window.hpp"
#include <QApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QOperatingSystemVersion>
#include <QStandardPaths>
#include <QSysInfo>
#include <QUuid>
namespace hdrshot::update {
#ifdef Q_OS_MACOS
namespace {
using InstallResult = Result<bool, Error>;
Error sparkle_error(Error error) {
  auto &context = error.safe_context;
  if (context.contains("update_ui_id"))
    return error;
  // Preserve the driver’s diagnostic reason. Translate only the presentation.
  const auto &reason = context["reason"];
  const char *id = nullptr;
  if (reason == "mac_sparkle_busy")
    id = /*% "Another update is in progress. Try again later." */ QT_TRID_NOOP(
        "update.detail.mac.busy");
  else if (reason == "mac_sparkle_archive" || reason == "sparkle_archive_integrity") {
    context["recheck_required"] = "true";
    id = /*% "Installer missing or damaged. Check for updates to download it again." */ QT_TRID_NOOP(
        "update.detail.package_missing_recheck");
  } else if (reason == "mac_sparkle_bridge")
    id = /*% "Could not send the update to the local installer. Try again or download it manually." */ QT_TRID_NOOP(
        "update.detail.mac.bridge");
  else if (reason == "mac_sparkle_proxy")
    id = /*% "A proxy blocked the local installer. Allow direct connections to localhost or download manually." */ QT_TRID_NOOP(
        "update.detail.mac.proxy");
  else if (reason == "mac_sparkle_cancelled")
    id = /*% "SeriousShot is still running. Choose Install and Restart to try again." */ QT_TRID_NOOP(
        "update.detail.mac.cancelled");
  else if (reason == "mac_sparkle_permission")
    id = /*% "Check the app’s location, permissions and free disk space, then try again." */ QT_TRID_NOOP(
        "update.detail.mac.permission");
  else if (reason == "mac_sparkle_timeout")
    id = /*% "The installer timed out. Try again or download the update manually." */ QT_TRID_NOOP(
        "update.detail.mac.timeout");
  else if (reason == "mac_sparkle_resumed")
    id = /*% "The previous installation was canceled. Choose Install and Restart to try again." */ QT_TRID_NOOP(
        "update.detail.mac.resumed");
  else if (reason == "mac_sparkle_failed")
    id = /*% "The installer could not finish. Try again or download the update manually." */ QT_TRID_NOOP(
        "update.detail.mac.failed");
  else if (reason == "metadata_deadline" || context.contains("recheck_required"))
    id = /*% "Could not confirm that this update is still available. Check for updates again." */ QT_TRID_NOOP(
        "update.detail.mac.recheck");
  else {
    context["recheck_required"] = "true";
    id = /*% "Could not verify this update. Check again or download it manually." */ QT_TRID_NOOP(
        "update.detail.mac.invalid");
  }
  context["update_ui_id"] = id;
  return error;
}
Error installation_busy() {
  return translated_failure(
      "请先完成当前工作，再安装更新。",
      //% "Finish your current task before installing the update."
      QT_TRID_NOOP("update.detail.mac.finish_work"), ErrorCode::operation_cancelled);
}
QJsonObject handoff(const QJsonObject &record) {
  return {{"owner", record["owner"]}, {"channel", record["channel"]},
          {"key", record["key"]}, {"generation", record["generation"]},
          {"version", record["version"]}};
}
bool same_record(const Slot &slot) {
  const auto stored = read_json(slot.root + "/slot.json");
  return stored && stored.value() == slot.record;
}
} // namespace
#endif
Identity runtime_identity(const QString &install) {
  Identity i;
  auto v = Version::parse(product_version());
  if (v)
    i.version = v.value();
  i.install = install.toStdString();
  i.channel = compiled_trust().channel.toStdString();
  const auto os = QOperatingSystemVersion::current();
  i.os = {static_cast<std::uint32_t>(os.majorVersion()),
          static_cast<std::uint32_t>(std::max(0, os.minorVersion())),
          static_cast<std::uint32_t>(std::max(0, os.microVersion()))};
  i.platform = QSysInfo::productType() == "windows" ? "windows" : "macos";
  i.architecture = QSysInfo::buildCpuArchitecture() == "arm64" ? "arm64" : "x64";
  return i;
}
Runtime::Runtime(Identity i, std::unique_ptr<NativeInstaller> native, std::function<bool()> busy,
                 std::function<bool()> quit, QObject *parent)
    : QObject(parent), identity_(std::move(i)), native_(std::move(native)),
      trust_(compiled_trust()),
      slot_(testing_namespace(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
                "/OverDrive/SeriousShot/updates", trust_),
            QString::fromStdString(identity_.install), trust_.channel),
      busy_(std::move(busy)), quit_(std::move(quit)), coordinator_(identity_, *this) {
  const auto partition =
      QString::fromLatin1(QCryptographicHash::hash(QByteArray::fromStdString(
                                                       identity_.install + "|" + identity_.channel),
                                                   QCryptographicHash::Sha256)
                              .toHex());
  state_path_ = slot_.root + "/installations/" + partition + "/state.json";
  cache_path_ = slot_.root + "/catalog-" + trust_.channel + ".json";
  const auto state = read_json(state_path_);
  if (state)
    state_ = state.value();
  const auto result=read_json(install_result_path(slot_.root,slot_.owner,slot_.channel));
  if(result)install_result_=result.value();
  worker_ = new QObject;
  worker_->moveToThread(&thread_);
  QObject::connect(&thread_, &QThread::finished, worker_, &QObject::deleteLater);
  thread_.start();
  work([this] {
    network_ = new QNetworkAccessManager(worker_);
    const auto cache = read_json(cache_path_);
    if (cache) {
      cache_ = cache.value();
      envelope_ = QByteArray::fromBase64(cache_["envelope"].toString().toLatin1());
    }
  });
  coordinator_.changed = [this](const View &v) { render(v); };
  timer_.setInterval(1000);
  QObject::connect(&timer_, &QTimer::timeout, this, [this] {
    coordinator_.tick(QDateTime::currentSecsSinceEpoch());
    if (QDateTime::currentSecsSinceEpoch() % 30 == 0)
      work([this] { (void)cleanup_managed(slot_.root); });
  });
}
#ifdef Q_OS_MACOS
Runtime::Runtime(Identity identity, std::unique_ptr<NativeInstaller> native,
                 std::function<bool()> busy, std::function<bool()> quit, QObject *parent,
                 std::unique_ptr<MacSparkleDriver> driver)
    : Runtime(std::move(identity), std::move(native), std::move(busy), std::move(quit), parent) {
  sparkle_ = std::move(driver);
}
bool Runtime::quit_blocked() const {
  return sparkle_ && barrier_ && sparkle_step_ != SparkleStep::installing;
}
UiRestartOutcome Runtime::request_language_restart(std::function<bool()> restart) const {
  if (update_operation_active() || (busy_ && busy_()))
    return UiRestartOutcome::busy;
  return restart && restart() ? UiRestartOutcome::accepted : UiRestartOutcome::cancelled;
}
#endif
Runtime::~Runtime() {
  stopped_ = true;
#ifdef Q_OS_MACOS
  const auto generation = sparkle_generation_++;
  if (auto reply = std::move(sparkle_reply_))
    reply(InstallResult::failure(failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled)));
  sparkle_.reset();
  if (sparkle_step_ == SparkleStep::checking || sparkle_step_ == SparkleStep::rejected)
    work([this, generation] { (void)discard_sparkle_handoff(generation); });
#endif
  if (settings_)
    settings_->set_update_opener({});
  timer_.stop();
  QMetaObject::invokeMethod(
      worker_,
      [this] {
        if (reply_)
          reply_->abort();
        writer_.reset();
        slot_.release();
      },
      Qt::BlockingQueuedConnection);
  thread_.quit();
  thread_.wait();
}
void Runtime::work(std::function<void()> f) {
  QMetaObject::invokeMethod(worker_, std::move(f), Qt::QueuedConnection);
}
void Runtime::ui(std::function<void()> f) {
  QMetaObject::invokeMethod(
      this,
      [this, f = std::move(f)] {
        if (!stopped_)
          f();
      },
      Qt::QueuedConnection);
}
void Runtime::start() {
  work([this] {
    (void)cleanup_managed(slot_.root);
    auto acquired = slot_.acquire();
    if (!acquired && slot_.lock && slot_.record.contains("journal"))
      acquired = native_->recover(slot_);
    if (acquired && slot_.record["owner"] == slot_.owner &&
        slot_.record["channel"] == slot_.channel) {
      auto prior = Version::parse(slot_.record["version"].toString().toStdString());
      if (prior && identity_.version >= prior.value() &&
          slot_.record["phase"] == "manual_pending") {
        auto detached = native_->cancel_manual(slot_);
        if (detached) {
          auto removed = slot_.remove_payload();
          if (removed) {
            slot_.record["phase"] = "empty";
            (void)slot_.save();
          }
        }
      }
    }
#ifdef Q_OS_MACOS
    if (acquired) {
      auto unconfirmed = recover_sparkle_handoff();
      if (!unconfirmed.empty())
        ui([this, key = std::move(unconfirmed)] { unconfirmed_sparkle_key_ = key; });
    }
#endif
    slot_.release();
    ui([this] {
      timer_.start();
      coordinator_.trigger(QDateTime::currentSecsSinceEpoch(), true);
    });
  });
}
void Runtime::attach(SettingsWindow &w) {
  settings_ = &w;
  w.set_update_opener([this] { show_details(); });
  render(coordinator_.view());
}
void Runtime::delay(unsigned seconds, std::function<void()> f) {
  QTimer::singleShot(static_cast<int>(seconds * 1000), this, std::move(f));
}
bool Runtime::busy() const {
  return manual_opening_ || (busy_ && busy_()) || QApplication::activeModalWidget() != nullptr;
}
bool Runtime::manual_install() const {
#ifdef Q_OS_MACOS
  if (sparkle_)
    return false;
#endif
  return native_->manual();
}
std::optional<Error> Runtime::previous_install_error(const Candidate &c) const {
#ifdef Q_OS_MACOS
  if (sparkle_ && unconfirmed_sparkle_key_ == c.key())
    return translated_failure(
        "上次更新后仍在运行旧版。请重新选择“安装并重启”，或手动下载安装。",
        //% "The previous version is still running. Choose Install and Restart again or download manually."
        QT_TRID_NOOP("update.detail.mac.unconfirmed"));
#endif
  return install_result_error(install_result_,slot_.owner,slot_.channel,c);
}
bool Runtime::update_operation_active() const {
  return manual_opening_ || barrier_;
}
UpdateWindow &Runtime::update_window() {
  if (!update_window_) {
#ifdef Q_OS_MACOS
    update_window_ = std::make_unique<UpdateWindow>(nullptr, bool(sparkle_));
#else
    update_window_ = std::make_unique<UpdateWindow>();
#endif
    update_window_->install = [this] {
      if (confirmation_) {
        auto done = std::move(confirmation_);
        done(true);
      } else
        coordinator_.install();
    };
    update_window_->later = [this] {
      if (confirmation_) {
        auto done = std::move(confirmation_);
        done(false);
      } else
        coordinator_.later();
    };
    update_window_->cancel = [this] { coordinator_.cancel(); };
    update_window_->open_manual=[this] {
      if(busy())return;
      const auto candidate=coordinator_.view().candidate;if(!candidate)return;
      const auto token=coordinator_.view().generation;
      manual_opening_=true;
      auto view=coordinator_.view();view.busy=true;update_window_->set_view(view);
      work([this,c=*candidate,token] {
        auto result=slot_.acquire();
        if(result) {
          const auto checked=slot_.verified(c);
          if(checked)result=native_->open_manual(slot_);
          else {
            if(slot_.record["owner"]==slot_.owner && slot_.record["key"].toString().toStdString()==c.key() &&
               slot_.record["phase"]=="manual_pending")result=native_->cancel_manual(slot_);
            if(result)
              result = Result<bool, Error>::failure(translated_failure(
                  "安装包已缺失或损坏，请点击重试重新下载。",
                  //% "Installer missing or damaged. Click Retry to download again."
                  QT_TRID_NOOP("update.detail.package_missing_retry"),
                  ErrorCode::object_not_found));
          }
        }
        slot_.release();
        ui([this,c,token,result=std::move(result)]()mutable {
          manual_opening_=false;
          const auto& current=coordinator_.view();
          if(current.generation==token && current.candidate && current.candidate->key()==c.key())
            coordinator_.manual_open_result(std::move(result));
          else render(current);
        });
      });
    };
    update_window_->retry = [this] { show_details(); };
    update_window_->set_view(coordinator_.view());
  }
  return *update_window_;
}
void Runtime::set_interactive_presentation_enabled(bool allowed) {
  interactive_presentation_enabled_ = allowed;
}
void Runtime::allow_interactive_presentation() {
  if (interactive_presentation_enabled_) return;
  interactive_presentation_enabled_ = true;
  if (confirmation_) present_details_if_allowed();
}
void Runtime::show_details() {
  interactive_presentation_enabled_ = true;
  coordinator_.trigger(QDateTime::currentSecsSinceEpoch(), false, true);
  present_details_if_allowed();
}
void Runtime::present_details_if_allowed() {
  if (!interactive_presentation_enabled_) return;
  auto &window = update_window();
  window.set_view(coordinator_.view());
  window.present(settings_ ? settings_->window_activation_port() : nullptr);
}
void Runtime::ask_install(const Candidate &, std::function<void(bool)> done) {
  confirmation_generation_ = coordinator_.view().generation;
  confirmation_ = std::move(done);
  present_details_if_allowed();
}
void Runtime::get(const QUrl &url, const QByteArray &etag,
                  std::function<void(Result<QByteArray, Error>, QByteArray)> done, int redirects) {
  const bool is_catalog = url.host() == "raw.githubusercontent.com";
  const auto remaining = metadata_deadline_.remainingTime();
  if (remaining <= 0) {
    done(Result<QByteArray, Error>::failure(failure(
             "metadata_deadline", ErrorCode::precondition_failed, Retryability::same_input)),
         {});
    return;
  }
  if (!allowed_url(url, is_catalog) || redirects > 5) {
    done(Result<QByteArray, Error>::failure(failure("network_source")), {});
    return;
  }
  QNetworkRequest request(url);
  request.setRawHeader("User-Agent", "SeriousShot-updater/1");
  request.setRawHeader("Accept", "application/vnd.github+json");
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                       QNetworkRequest::ManualRedirectPolicy);
  request.setTransferTimeout(30000);
  if (!etag.isEmpty())
    request.setRawHeader("If-None-Match", etag);
  auto *r = network_->get(request);
  auto *deadline = new QTimer(r);
  deadline->setSingleShot(true);
  QObject::connect(deadline, &QTimer::timeout, r, &QNetworkReply::abort);
  deadline->start(static_cast<int>(std::min<qint64>(30000, remaining)));
  QObject::connect(r, &QNetworkReply::readyRead, r, [r] {
    if (r->bytesAvailable() > 512 * 1024)
      r->abort();
  });
  QObject::connect(
      r, &QNetworkReply::finished, worker_, [this, r, etag, done = std::move(done), redirects] {
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto location = r->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
        const auto bytes = r->readAll();
        const auto response_etag = r->rawHeader("ETag");
        const auto error = r->error();
        const auto original = r->url();
        const bool rate_limited = status == 429 ||
            (status == 403 && (r->rawHeader("X-RateLimit-Remaining") == "0" ||
                               !r->rawHeader("Retry-After").isEmpty()));
        r->deleteLater();
        // Aborted replies may retain HTTP status/Location headers. They must
        // neither follow redirects nor turn a cached 304 into success.
        if (error == QNetworkReply::NoError && status >= 300 && status < 400 &&
            status != 304 && !location.isEmpty()) {
          get(original.resolved(location), etag, std::move(done), redirects + 1);
          return;
        }
        if (error == QNetworkReply::NoError && status == 304) {
          done(Result<QByteArray, Error>::success({}),
               response_etag.isEmpty() ? etag : response_etag);
          return;
        }
        if (error != QNetworkReply::NoError || status != 200 || bytes.isEmpty() ||
            bytes.size() > 512 * 1024) {
          // Rate limits end this round; the normal schedule/manual action can
          // start a later round.
          const bool transient = status == 0 || status >= 500;
          const auto retry =
              transient ? Retryability::same_input : Retryability::never;
          const auto request_error = [&](const char *reason,
                                         const char *message_id) {
            return Result<QByteArray, Error>::failure(translated_failure(
                reason, message_id, ErrorCode::precondition_failed, retry));
          };
          if (status == 404) {
            done(request_error("更新清单不存在",
                               /*% "Update manifest not found" */ QT_TRID_NOOP(
                                   "update.detail.manifest_missing")),
                 {});
          } else if (rate_limited) {
            done(request_error(
                     "更新源限流，请稍后重试",
                     /*% "Update server rate limit reached. Try again later." */
                     QT_TRID_NOOP("update.detail.rate_limited")),
                 {});
          } else if (status == 403) {
            done(request_error(
                     "更新源拒绝访问，请稍后重试",
                     /*% "Update server denied access. Try again later." */
                     QT_TRID_NOOP("update.detail.source_denied")),
                 {});
          } else {
            done(request_error("更新网络请求失败",
                               /*% "Update request failed" */ QT_TRID_NOOP(
                                   "update.detail.network_request")),
                 {});
          }
          return;
        }
        done(Result<QByteArray, Error>::success(bytes), response_etag);
      });
}
void Runtime::check(const Identity &identity, std::function<void(Result<Checked, Error>)> done) {
  state_["last_check"] = QString::number(QDateTime::currentSecsSinceEpoch());
  const auto attempted_state = state_;
  work([this, attempted_state] { (void)save_json(state_path_, attempted_state); });
  work([this, identity, done = std::move(done)] {
    check_worker(identity, [this, done](auto r) {
      ui([this, done, r = std::move(r)]() mutable {
        if (r) {
          state_["last_success"] = QString::number(QDateTime::currentSecsSinceEpoch());
          const auto saved_state = state_;
          work([this, saved_state] { (void)save_json(state_path_, saved_state); });
        }
        done(std::move(r));
      });
    });
  });
}
void Runtime::check_worker(const Identity &identity,
                           std::function<void(Result<Checked, Error>)> done) {
  fetch_catalog(identity, [done = std::move(done)](auto fetched) {
    done(fetched ? Result<Checked, Error>::success(fetched.value().checked)
                 : Result<Checked, Error>::failure(fetched.error()));
  });
}
void Runtime::fetch_catalog(const Identity &identity,
                           std::function<void(Result<FetchedCatalog, Error>)> done) {
  metadata_deadline_ = QDeadlineTimer(metadata_timeout_ms_);
  if (!trust_.configured()) {
    done(Result<FetchedCatalog, Error>::failure(translated_failure(
        "正式更新签名源尚未配置",
        /*% "The signed update source is not configured" */ QT_TRID_NOOP(
            "update.detail.signed_source_missing"))));
    return;
  }
  // Catalog acceptance is shared across installations, not a per-Runtime
  // snapshot.
  {
    QDir().mkpath(QFileInfo(cache_path_).absolutePath());
    QLockFile catalog_lock(cache_path_ + ".lock");
    catalog_lock.setStaleLockTime(0);
    if (!catalog_lock.tryLock(0)) {
      done(Result<FetchedCatalog, Error>::failure(
          failure("catalog_busy", ErrorCode::precondition_failed, Retryability::same_input)));
      return;
    }
    const auto current = read_json(cache_path_);
    if (!current) {
      done(Result<FetchedCatalog, Error>::failure(current.error()));
      return;
    }
    cache_ = current.value();
  }
  const auto cached = QByteArray::fromBase64(cache_["envelope"].toString().toLatin1());
  const auto prior = verify_catalog(cached, trust_);
  const auto etag = prior ? cache_["etag"].toString().toLatin1() : QByteArray{};
  get(trust_.catalog, etag,
      [this, identity, cached, prior, done = std::move(done)](auto body, auto response_etag) {
        if (!body) {
          done(Result<FetchedCatalog, Error>::failure(body.error()));
          return;
        }
        const auto bytes = body.value().isEmpty() ? cached : body.value();
        const auto verified = verify_catalog(bytes, trust_);
        if (!verified) {
          done(Result<FetchedCatalog, Error>::failure(verified.error()));
          return;
        }
        if (prior && (verified.value().revision < prior.value().revision ||
                      (verified.value().revision == prior.value().revision &&
                       verified.value().digest != prior.value().digest))) {
          done(Result<FetchedCatalog, Error>::failure(failure("catalog_replay_conflict")));
          return;
        }
        auto selected = select(verified.value().targets, identity);
        if (!selected) {
          done(Result<FetchedCatalog, Error>::failure(selected.error()));
          return;
        }
        QLockFile catalog_lock(cache_path_ + ".lock");
        catalog_lock.setStaleLockTime(0);
        if (!catalog_lock.tryLock(0)) {
          done(Result<FetchedCatalog, Error>::failure(
              failure("catalog_busy", ErrorCode::precondition_failed, Retryability::same_input)));
          return;
        }
        const auto current = read_json(cache_path_);
        if (!current) {
          done(Result<FetchedCatalog, Error>::failure(current.error()));
          return;
        }
        const auto disk = verify_catalog(
            QByteArray::fromBase64(current.value()["envelope"].toString().toLatin1()), trust_);
        if (disk && (verified.value().revision < disk.value().revision ||
                     (verified.value().revision == disk.value().revision &&
                      verified.value().digest != disk.value().digest))) {
          done(Result<FetchedCatalog, Error>::failure(failure("catalog_replay_conflict")));
          return;
        }
        const QJsonObject accepted{{"envelope", QString::fromLatin1(bytes.toBase64())},
                                   {"etag", QString::fromLatin1(response_etag)}};
        const auto saved = save_json(cache_path_, accepted);
        if (!saved) {
          done(Result<FetchedCatalog, Error>::failure(saved.error()));
          return;
        }
        envelope_ = bytes;
        cache_ = accepted;
        catalog_lock.unlock();
        std::optional<Candidate> incompatible;
        for (const auto &c : verified.value().targets)
          if (c.product == "SeriousShot" && c.channel == identity.channel &&
              c.platform == identity.platform && c.architecture == identity.architecture &&
              !c.draft && !c.prerelease && c.minimum_os > identity.os &&
              (!incompatible || c.version > incompatible->version))
            incompatible = c;
        done(Result<FetchedCatalog, Error>::success({{selected.value(), incompatible}, bytes}));
      });
}
void Runtime::acquire_and_download(const Candidate &candidate,
                                   std::function<void(std::uint64_t, std::uint64_t)> progress,
                                   std::function<void(Result<Receipt, Error>)> done) {
  work([this, candidate, progress = std::move(progress), done = std::move(done)
#ifdef Q_OS_MACOS
        , automatic = bool(sparkle_)
#endif
  ] {
#ifdef Q_OS_MACOS
    if (automatic && signed_sparkle_feed(candidate, trust_.public_key).isEmpty()) {
      ui([done] {
        done(Result<Receipt, Error>::failure(sparkle_error(failure("sparkle_feed_signature"))));
      });
      return;
    }
#endif
    auto acquired = slot_.acquire();
    if (!acquired) {
      slot_.release();
      ui([done, e = acquired.error()] { done(Result<Receipt, Error>::failure(e)); });
      return;
    }
    auto existing = slot_.verified(candidate);
    if (existing) {
      slot_.release();
      ui([done, r = std::move(existing)]() mutable { done(std::move(r)); });
      return;
    }
    if (slot_.record["phase"] == "manual_pending") {
      auto released =
          slot_.record["owner"] == slot_.owner &&
                  slot_.record["channel"] == slot_.channel
              ? native_->cancel_manual(slot_)
              : Result<bool, Error>::failure(translated_failure(
                    "其他安装的安装包仍在使用",
                    /*% "Another installation is using its installer" */
                    QT_TRID_NOOP("update.detail.foreign_package_in_use")));
      if (!released) {
        auto error = released.error();
        error.safe_context["update_stage"] = "cleanup";
        slot_.release();
        ui([done, error] { done(Result<Receipt, Error>::failure(error)); });
        return;
      }
    }
    auto reserved = slot_.reserve(candidate);
    if (!reserved) {
      slot_.release();
      ui([done, e = reserved.error()] { done(Result<Receipt, Error>::failure(e)); });
      return;
    }
    download_worker(candidate, std::move(progress), std::move(done));
  });
}
void Runtime::download_worker(Candidate c,
                              std::function<void(std::uint64_t, std::uint64_t)> progress,
                              std::function<void(Result<Receipt, Error>)> done) {
  writer_ = std::make_unique<QFile>(slot_.payload());
  received_ = 0;
  download_error_.reset();
  download_deadline_ = QDeadlineTimer(download_timeout_ms_);
  download_done_ = std::move(done);
  ++operation_;
  const auto op = operation_;
  if (!writer_->open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
    writer_.reset();
    slot_.release();
    ui([done = std::move(download_done_)] {
      done(
          Result<Receipt, Error>::failure(failure("payload_create", ErrorCode::path_not_writable)));
    });
    return;
  }
  auto finish =
      std::make_shared<std::function<void(Result<Receipt, Error>)>>([this, op](auto result) {
        if (op != operation_)
          return;
        writer_.reset();
        if (!result) {
          auto cleaned = slot_.remove_payload();
          slot_.record["phase"] = cleaned ? "empty" : "cleanup_blocked";
          (void)slot_.save();
          if (!cleaned)
            result = Result<Receipt, Error>::failure(cleaned.error());
        }
        slot_.release();
        auto callback = std::move(download_done_);
        ui([callback, result = std::move(result)]() mutable { callback(std::move(result)); });
      });
  auto start = std::make_shared<std::function<void(QUrl, int)>>();
  *start = [this, c, op, progress, finish, start](QUrl url, int redirects) {
    if (!allowed_url(url) || redirects > 5) {
      (*finish)(Result<Receipt, Error>::failure(failure("download_redirect")));
      *start = {};
      return;
    }
    if (download_deadline_.remainingTime() <= 0) {
      (*finish)(Result<Receipt, Error>::failure(failure("download_total_deadline")));
      *start = {};
      return;
    }
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);
    request.setTransferTimeout(60000);
    auto *r = network_->get(request);
    r->setReadBufferSize(1024 * 1024);
    reply_ = r;
    auto *timeout = new QTimer(r);
    timeout->setSingleShot(true);
    timeout->start(static_cast<int>(std::max<qint64>(0, download_deadline_.remainingTime())));
    QObject::connect(timeout, &QTimer::timeout, r, &QNetworkReply::abort);
    QObject::connect(r, &QNetworkReply::readyRead, worker_, [this, r, c, op, progress] {
      if (op != operation_) {
        r->readAll();
        return;
      }
      const auto status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
      if (status != 200)
        return;
      while (r->bytesAvailable() > 0) {
        const auto chunk = r->read(1024 * 1024);
        received_ += static_cast<std::uint64_t>(chunk.size());
        if (received_ > c.asset_size || writer_->write(chunk) != chunk.size()) {
          download_error_ = translated_failure(
              "下载写入失败或大小超限",
              /*% "Could not write the download, or it exceeded the size limit"
               */
              QT_TRID_NOOP("update.detail.download_write_or_size"),
              ErrorCode::storage_full);
          r->abort();
          return;
        }
        ui([progress, n = received_, total = c.asset_size] { progress(n, total); });
      }
    });
    QObject::connect(
        r, &QNetworkReply::finished, worker_, [this, r, c, op, finish, start, redirects] {
          const auto status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
          const auto redirect = r->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
          const auto url = r->url();
          const auto error = r->error();
          const auto remaining = r->readAll();
          r->deleteLater();
          reply_.clear();
          if (op != operation_) {
            *start = {};
            return;
          }
          if (error == QNetworkReply::NoError && status >= 300 && status < 400 && !redirect.isEmpty()) {
            (*start)(url.resolved(redirect), redirects + 1);
            return;
          }
          if (!remaining.isEmpty() && status == 200) {
            received_ += static_cast<std::uint64_t>(remaining.size());
            if (received_ > c.asset_size || writer_->write(remaining) != remaining.size())
              download_error_ = failure("download_write");
          }
          if (download_error_ || error != QNetworkReply::NoError || status != 200 ||
              received_ != c.asset_size || !writer_->flush() || !durable_flush(*writer_)) {
            writer_.reset();
            const auto cleanup = slot_.remove_payload();
            slot_.record["phase"] = cleanup ? "empty" : "cleanup_blocked";
            (void)slot_.save();
            (*finish)(Result<Receipt, Error>::failure(
                cleanup
                    ? (download_error_
                           ? *download_error_
                           : translated_failure(
                                 "下载失败",
                                 /*% "Download failed" */ QT_TRID_NOOP(
                                     "update.detail.download_failed_generic")))
                    : cleanup.error()));
            *start = {};
            return;
          }
          writer_.reset();
          const auto hash = hash_file(slot_.payload());
          if (!hash || hash.value().toStdString() != c.sha256) {
            auto removed = slot_.remove_payload();
            slot_.record["phase"] = removed ? "empty" : "cleanup_blocked";
            (void)slot_.save();
            (*finish)(Result<Receipt, Error>::failure(
                removed
                    ? translated_failure(
                          "安装包校验失败",
                          /*% "Installer verification failed" */ QT_TRID_NOOP(
                              "update.detail.package_verification"))
                    : removed.error()));
            *start = {};
            return;
          }
          const auto suffix = c.platform == "windows" ? ".zip" : ".dmg";
          if (!QFile::rename(slot_.payload(), slot_.root + "/payload" + suffix)) {
            (*finish)(Result<Receipt, Error>::failure(failure("payload_rename")));
            *start = {};
            return;
          }
          slot_.record["suffix"] = suffix;
          slot_.record["phase"] = "ready";
          const auto saved = slot_.save();
          (*finish)(saved ? slot_.verified(c) : Result<Receipt, Error>::failure(saved.error()));
          *start = {};
        });
  };
  (*start)(QUrl(QString::fromStdString(c.asset_url)), 0);
}
void Runtime::cancel_download(Done done) {
  work([this, done = std::move(done)] {
    ++operation_;
    if (reply_)
      reply_->abort();
    writer_.reset();
    download_done_ = {};
    auto result = slot_.acquire();
    if (result) {
      if (slot_.record["owner"] != slot_.owner || slot_.record["channel"] != slot_.channel)
        result = Result<bool, Error>::failure(failure("slot_foreign"));
      else {
        if (slot_.record["phase"] == "manual_pending")
          result = native_->cancel_manual(slot_);
        if (result)
          result = slot_.remove_payload();
        if (result) {
          slot_.record["phase"] = "empty";
          result = slot_.save();
        }
      }
    }
    slot_.release();
    ui([done, r = std::move(result)]() mutable { done(std::move(r)); });
  });
}
void Runtime::recheck_install(const Candidate &c,
                              std::function<void(Result<QByteArray, Error>)> done) {
  using R = Result<QByteArray, Error>;
  fetch_catalog(identity_, [this, c, done = std::move(done)](auto checked) {
    if (checked && checked.value().checked.candidate &&
        checked.value().checked.candidate->version > identity_.version &&
        *checked.value().checked.candidate == c) {
      done(R::success(std::move(checked.value().envelope)));
      return;
    }
    auto error = checked
        ? translated_failure(
              "更新清单已变化，请重新检查更新",
              /*% "The update manifest changed. Check for updates again." */
              QT_TRID_NOOP("update.detail.catalog_changed"))
        : checked.error();
    error.safe_context["recheck_required"] = "true";
    done(R::failure(std::move(error)));
  });
}
void Runtime::install(const Candidate &c, const Receipt &receipt, Done done) {
#ifdef Q_OS_MACOS
  if (sparkle_) {
    prepare_sparkle(c, receipt, std::move(done));
    return;
  }
  // Opening a manual DMG now hands off to a normal exit. Prevent new work during
  // asynchronous catalog verification, then recheck busy on the GUI thread.
  barrier_ = true;
#else
  barrier_ = !manual_install();
#endif
  work([this, c, receipt, done = std::move(done)] {
    recheck_install(c, [this, c, receipt, done](auto checked) {
          auto result = checked ? Result<bool, Error>::success(true)
                                : Result<bool, Error>::failure(checked.error());
          if (result) {
            result = slot_.acquire();
            if (result) {
              auto package = slot_.verified(c);
              if (!slot_.matches(receipt) || !package)
                result = Result<bool, Error>::failure(translated_failure(
                    "安装包已缺失或损坏，请检查更新以自动补下载",
                    //% "Installer missing or damaged. Check for updates to download it again."
                    QT_TRID_NOOP("update.detail.package_missing_recheck"),
                    ErrorCode::object_not_found));
              else
                result = native_->install(slot_, c, checked.value(), [this] {
                  struct Decision {
                    std::atomic_bool done{false};
                    bool accepted{};
                  };
                  auto decision = std::make_shared<Decision>();
                  ui([this, decision] {
                    // A quit callback can destroy its owner synchronously. Copy
                    // the callable first and never touch Runtime after invoking it.
                    const auto quit = quit_;
#ifdef Q_OS_MACOS
                    const bool allowed = !busy();
#else
                    constexpr bool allowed = true;
#endif
                    decision->accepted = allowed && quit && quit();
                    decision->done.store(true, std::memory_order_release);
                  });
                  while (!decision->done.load(std::memory_order_acquire) && !stopped_.load())
                    QThread::msleep(20);
                  return decision->done.load(std::memory_order_acquire) && decision->accepted;
                });
            }
            slot_.release();
          }
          ui([this, done, r = std::move(result)]() mutable {
            if (!r)
              barrier_ = false;
            done(std::move(r));
          });
        });
  });
}
#ifdef Q_OS_MACOS
std::string Runtime::recover_sparkle_handoff() {
  auto &record = slot_.record;
  if (record.value("phase") != "ready" || record.value("suffix") != ".dmg" ||
      record.value("owner") != slot_.owner || record.value("channel") != slot_.channel ||
      record.value("sparkle_handoff").toObject() != handoff(record) ||
      !native_->verify_host(identity_))
    return {};
  const auto target = Version::parse(record.value("version").toString().toStdString());
  if (!target)
    return {};
  // A handoff never confers permission on the next session. Only a fully
  // initialized app running at this installation can confirm replacement.
  std::string unconfirmed;
  if (identity_.version >= target.value()) {
    if (!slot_.remove_payload())
      return {};
    record["phase"] = "empty";
  } else {
    unconfirmed = record.value("key").toString().toStdString();
  }
  record.remove("sparkle_handoff");
  (void)slot_.save();
  return unconfirmed;
}

InstallResult Runtime::discard_sparkle_handoff(std::uint64_t generation) {
  // A different installation may have claimed the cache since the prompt was
  // displayed. Even an exact match on disk is no proof that we wrote it.
  if (!slot_.lock || handoff_writer_ != generation || !same_record(slot_))
    return InstallResult::success(true);
  slot_.record.remove("sparkle_handoff");
  return slot_.save();
}

void Runtime::prepare_sparkle(const Candidate &c, const Receipt &receipt, Done done) {
  if (barrier_ || busy()) {
    done(InstallResult::failure(installation_busy()));
    return;
  }
  barrier_ = true;
  const auto generation = ++sparkle_generation_;
  sparkle_step_ = SparkleStep::validating;
  sparkle_done_ = std::move(done);
  unconfirmed_sparkle_key_.clear();
  work([this, c, receipt, generation] {
    recheck_install(c, [this, c, receipt, generation](auto checked) {
      if (generation != sparkle_generation_)
        return;
      auto result = checked ? slot_.acquire() : InstallResult::failure(checked.error());
      if (result)
        result = native_->verify_host(identity_);
      if (result && (!slot_.matches(receipt) ||
                     receipt.key != c.key() || slot_.record["suffix"] != ".dmg" ||
                     slot_.record["version"].toString().toStdString() != c.version.text() ||
                     !slot_.verified(c)))
        result = InstallResult::failure(failure("mac_sparkle_archive", ErrorCode::object_not_found));
      if (result)
        result = verify_sparkle_archive(slot_.payload(), c, trust_.public_key);
      if (result)
        result = native_->preflight(slot_, c);
      if (result && (!result.value() || slot_.record["phase"] != "ready" ||
                     !slot_.matches(receipt) || !same_record(slot_)))
        result = InstallResult::failure(failure("mac_sparkle_invalid"));
      if (!result) {
        ui([this, generation, error = result.error()] { fail_sparkle(generation, error); });
        return;
      }
      // The worker keeps the slot lock through Sparkle's last decision. No
      // synchronous GUI call or wait may be made while holding this lock.
      ui([this, generation, c, receipt, archive = slot_.payload(),
          feed = signed_sparkle_feed(c, trust_.public_key)] {
        start_sparkle(generation, c, receipt, archive, feed);
      });
    });
  });
}

void Runtime::start_sparkle(std::uint64_t generation, const Candidate &c,
                            const Receipt &receipt, const QString &archive, const QByteArray &feed) {
  if (generation != sparkle_generation_ || sparkle_step_ != SparkleStep::validating)
    return;
  if (busy() || feed.isEmpty()) {
    fail_sparkle(generation, feed.isEmpty() ? failure("sparkle_feed_signature") : installation_busy());
    return;
  }
  sparkle_step_ = SparkleStep::started;
  QPointer<Runtime> self(this);
  MacSparkleCallbacks callbacks;
  callbacks.recheck = [self, generation, c, receipt](Done reply) {
    if (!self || self->sparkle_generation_ != generation || self->sparkle_step_ != SparkleStep::started) {
      reply(InstallResult::failure(failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled)));
      return;
    }
    self->recheck_sparkle(generation, c, receipt, std::move(reply));
  };
  callbacks.will_install = [self, generation] {
    if (!self || self->sparkle_generation_ != generation || self->sparkle_step_ != SparkleStep::approved)
      return;
    self->sparkle_step_ = SparkleStep::installing;
    // Sparkle now requests normal application termination. Leave the new-work
    // barrier in place until shutdown (or an explicit installation failure).
    auto done = std::move(self->sparkle_done_);
    done(InstallResult::success(true));
  };
  callbacks.failed = [self, generation](Error error) {
    if (self)
      self->fail_sparkle(generation, std::move(error));
  };
  callbacks.pending = [self, generation] {
    if (self && self->sparkle_generation_ == generation)
      self->coordinator_.installation_pending();
  };
  sparkle_->start(c, archive, feed, std::move(callbacks));
}

void Runtime::recheck_sparkle(std::uint64_t generation, const Candidate &c,
                              const Receipt &receipt, Done reply) {
  sparkle_step_ = SparkleStep::checking;
  sparkle_reply_ = std::move(reply);
  work([this, c, receipt, generation] {
    recheck_install(c, [this, c, receipt, generation](auto checked) {
      if (generation != sparkle_generation_)
        return;
      auto result = checked ? native_->verify_host(identity_) : InstallResult::failure(checked.error());
      if (result && (!slot_.lock ||
                     slot_.record["phase"] != "ready" || !slot_.matches(receipt) ||
                     !slot_.verified(c) || !same_record(slot_)))
        result = InstallResult::failure(failure("mac_sparkle_archive", ErrorCode::object_not_found));
      if (result) {
        slot_.record["sparkle_handoff"] = handoff(slot_.record);
        handoff_writer_ = generation;
        auto saved = slot_.save();
        if (!saved) {
          auto error = saved.error();
          //% "Could not save the installation record. Check disk space and permissions, then try again."
          error.safe_context["update_ui_id"] = QT_TRID_NOOP("update.detail.mac.save_failed");
          result = InstallResult::failure(std::move(error));
        }
      }
      ui([this, generation, result = std::move(result)]() mutable {
        if (generation != sparkle_generation_ || sparkle_step_ != SparkleStep::checking)
          return;
        if (result && busy())
          result = InstallResult::failure(installation_busy());
        sparkle_step_ = result ? SparkleStep::approved : SparkleStep::rejected;
        // Even after a rejection keep the guard until the driver confirms
        // that its Skip completed. It may call back synchronously here.
        auto reply = std::move(sparkle_reply_);
        reply(std::move(result));
      });
    });
  });
}

void Runtime::fail_sparkle(std::uint64_t generation, Error error) {
  if (generation != sparkle_generation_)
    return;
  ++sparkle_generation_;
  const bool accepted = sparkle_step_ == SparkleStep::installing;
  sparkle_step_ = SparkleStep::finishing;
  sparkle_reply_ = {};
  work([this, generation, accepted, error = sparkle_error(std::move(error))]() mutable {
    if (auto saved = discard_sparkle_handoff(generation); !saved)
      error.safe_context["cleanup_error"] = saved.error().safe_context.at("reason");
    slot_.release();
    ui([this, accepted, error = std::move(error)]() mutable {
      sparkle_step_ = SparkleStep::idle;
      barrier_ = false;
      if (accepted)
        coordinator_.installation_failed(error);
      else {
        auto done = std::move(sparkle_done_);
        done(InstallResult::failure(std::move(error)));
      }
    });
  });
}
#endif
void Runtime::render(const View &view) {
  if (view.generation != confirmation_generation_ ||
      (view.phase != Phase::ready && view.phase != Phase::deferred &&
       view.phase != Phase::manual_pending))
    confirmation_ = {};
  if (update_window_)
    update_window_->set_view(view);
  if (settings_)
    settings_->set_update_view(view, manual_install());
}
} // namespace hdrshot::update

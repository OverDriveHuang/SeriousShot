#import "platform/macos/update/macos_sparkle_session.hpp"
#include "platform/macos/update/macos_sparkle_bridge.hpp"
#include "platform/qt/update/update_storage.hpp"
#include "test_support.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

using namespace hdrshot;
using namespace hdrshot::update;
using namespace std::chrono_literals;

namespace {
const QByteArray feed = "<test-feed/>";
const QByteArray image = QByteArray("sample\x00", 7).repeated(100003);
const quint64 image_size = quint64(image.size());

struct Payload {
  QTemporaryDir dir;
  QString path{dir.filePath("payload.dmg")};
  Payload() {
    HDRSHOT_CHECK(dir.isValid());
    QFile file(path);
    HDRSHOT_CHECK(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    HDRSHOT_CHECK(file.write(image) == image.size());
  }
};

QByteArray get(const QUrl &url) {
  return "GET " + url.path().toLatin1() + " HTTP/1.1\r\nHost: " + url.authority().toLatin1() + "\r\n\r\n";
}

QByteArray send(const QUrl &url, const QByteArray &request, bool split = false) {
  QTcpSocket socket;
  socket.setProxy(QNetworkProxy::NoProxy);
  socket.connectToHost(QHostAddress::LocalHost, quint16(url.port()));
  HDRSHOT_CHECK(socket.waitForConnected(1000));
  QEventLoop loop;
  QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
  QTimer::singleShot(3s, &loop, &QEventLoop::quit);
  if (split) {
    socket.write(request.chopped(1));
    QTimer::singleShot(10ms, &loop, [&] { socket.write(request.right(1)); });
  } else {
    socket.write(request);
  }
  loop.exec();
  HDRSHOT_CHECK(socket.state() == QAbstractSocket::UnconnectedState);
  return socket.readAll();
}

void closed(const QUrl &url) {
  QTcpSocket socket;
  socket.setProxy(QNetworkProxy::NoProxy);
  socket.connectToHost(QHostAddress::LocalHost, quint16(url.port()));
  HDRSHOT_CHECK(!socket.waitForConnected(1000));
}

void fetch(const QUrl &url, const QByteArray &payload) {
  const auto response = send(url, get(url), true);
  HDRSHOT_CHECK(response.startsWith("HTTP/1.1 200 OK\r\n"));
  HDRSHOT_CHECK(response.contains("Cache-Control: no-store\r\n"));
  HDRSHOT_CHECK(response.contains("Content-Length: " + QByteArray::number(payload.size()) + "\r\n"));
  HDRSHOT_CHECK(response.mid(response.indexOf("\r\n\r\n") + 4) == payload);
}

void one_delivery() {
  Payload data;
  MacSparkleBridge server;
  HDRSHOT_CHECK(!server.open(data.path, image_size, feed));
  QUrl xml = QUrl::fromEncoded(server.feed_url()), dmg = QUrl::fromEncoded(server.archive_url());
  HDRSHOT_CHECK(xml.host() == "127.0.0.1" && xml.port() > 0);
  HDRSHOT_CHECK(xml.resolved(QUrl("Release.dmg")) == dmg);
  HDRSHOT_CHECK(!server.allow_archive());
  HDRSHOT_CHECK(send(dmg, get(dmg)).isEmpty());
  fetch(xml, feed);
  HDRSHOT_CHECK(send(xml, get(xml)).isEmpty());
  HDRSHOT_CHECK(send(dmg, get(dmg)).isEmpty());
  HDRSHOT_CHECK(server.allow_archive() && !server.allow_archive());
  HDRSHOT_CHECK(!server.delivered());
  // Even a same-length replacement at the original path cannot be served.
  HDRSHOT_CHECK(QFile::rename(data.path, data.path + ".old"));
  QFile replacement(data.path);
  HDRSHOT_CHECK(replacement.open(QIODevice::WriteOnly | QIODevice::NewOnly));
  HDRSHOT_CHECK(replacement.write(QByteArray(image.size(), 'x')) == image.size());
  replacement.close();
  fetch(dmg, image);
  HDRSHOT_CHECK(server.delivered());
  closed(xml);
  closed(dmg);
}

void reject_requests() {
  Payload data;
  // Six failures per bridge leave room for the two legitimate GETs.
  for (int i = 0; i < 3; ++i) {
    MacSparkleBridge server;
    HDRSHOT_CHECK(!server.open(data.path, image_size, feed));
    QUrl url = QUrl::fromEncoded(server.feed_url());
    const auto valid = get(url);
    const auto extra = valid.chopped(2);
    const QList<QByteArray> bad{
        get(url).replace("GET ", "POST "), get(url).replace("feed.xml", "../feed.xml"),
        get(url).replace("feed.xml", "feed.xml?x"), get(url).replace("feed.xml", "%66eed.xml"),
        get(url).replace("GET /", "GET http://" + url.authority().toLatin1() + "/"), valid + valid,
        get(url).replace("127.0.0.1", "localhost"), get(url).replace("Host:", "Absent:"),
        extra + "Host: " + url.authority().toLatin1() + "\r\n\r\n", extra + "Forwarded: for=x\r\n\r\n",
        extra + "X-Forwarded-For: x\r\n\r\n", extra + "Proxy-Connection: keep-alive\r\n\r\n",
        extra + "Transfer-Encoding: chunked\r\n\r\n", extra + "Content-Length: 1\r\n\r\n",
        extra + "Range: bytes=1-10\r\n\r\n", extra + "X: " + QByteArray(8192, 'x') + "\r\n\r\n",
        extra + "X: abc\nY: def\r\n\r\n", get(url).replace("Host:", " Host:")};
    for (int j = 6 * i; j < 6 * (i + 1); ++j)
      HDRSHOT_CHECK(send(url, bad.at(j)).isEmpty());
    fetch(url, feed);
    HDRSHOT_CHECK(server.allow_archive());
    fetch(QUrl::fromEncoded(server.archive_url()), image);
  }
}

void close_and_limit() {
  Payload data;
  QUrl prior;
  {
    MacSparkleBridge server;
    HDRSHOT_CHECK(!server.open(data.path, image_size, feed));
    prior = QUrl::fromEncoded(server.feed_url());
  }
  closed(prior);
  MacSparkleBridge limited;
  HDRSHOT_CHECK(!limited.open(data.path, image_size, feed));
  const QUrl url = QUrl::fromEncoded(limited.feed_url());
  HDRSHOT_CHECK(url.path() != prior.path());
  for (int n = 0; n < 7; ++n)
    HDRSHOT_CHECK(send(url, get(prior)).isEmpty());
  fetch(url, feed);
  HDRSHOT_CHECK(!limited.allow_archive());
  closed(url);
  MacSparkleBridge timed;
  HDRSHOT_CHECK(!timed.open(data.path, image_size, feed, 10ms));
  QEventLoop loop;
  QTimer::singleShot(50ms, &loop, &QEventLoop::quit);
  loop.exec();
  closed(QUrl::fromEncoded(timed.feed_url()));
}

void reject_files() {
  Payload data;
  HDRSHOT_CHECK(QFile::link(data.path, data.path + ".link"));
  for (const QString &path : QStringList{"relative.dmg", data.path + ".link", data.dir.path(),
                                         data.path + QChar::Null + "x", data.path + ".missing"}) {
    MacSparkleBridge server;
    HDRSHOT_CHECK(server.open(path, image_size, feed).has_value());
  }
  MacSparkleBridge server;
  HDRSHOT_CHECK(server.open(data.path, image_size + 1, feed).has_value());
  HDRSHOT_CHECK(server.open(data.path, image_size, {}).has_value());
}
} // namespace

// Drive the real delegates and the loopback transport without ever creating
// an updater for the user's app. No external request or installation is made.
@interface SeriousShotSparkleSession (TestEvents)
- (void)timedOut;
- (void)watchForProgress:(std::chrono::milliseconds)duration;
@end

@interface SessionStub : SeriousShotSparkleSession
@property BOOL proxy, expire;
@end
@implementation SessionStub
- (BOOL)directURL:(NSURL *)url { return !_proxy && [url.host isEqualToString:@"127.0.0.1"]; }
- (void)watchForProgress:(std::chrono::milliseconds)duration {
  [super watchForProgress:_expire ? 0ms : duration];
}
@end

@interface UpdaterStub : NSObject
@property(weak) SessionStub *session;
@property BOOL automaticallyChecksForUpdates, automaticallyDownloadsUpdates, sendsSystemProfile;
@end
@implementation UpdaterStub
- (BOOL)startUpdater:(NSError **)error { return YES; }
- (BOOL)canCheckForUpdates { return YES; }
- (NSURL *)feedURL { return [NSURL URLWithString:[_session feedURLStringForUpdater:(id)self]]; }
- (void)checkForUpdates {}
@end

@interface ItemStub : NSObject
@property(strong) NSURL *fileURL;
@property SPUAppcastSigningValidationStatus signingValidationStatus;
@property SPUUserUpdateStage stage;
@property BOOL delta, duplicate;
@property uint64_t contentLength;
@end
@implementation ItemStub
- (NSArray *)items { return _duplicate ? @[self, self] : @[self]; }
- (BOOL)userInitiated { return YES; }
- (BOOL)isMacOsUpdate { return YES; }
- (BOOL)isInformationOnlyUpdate { return NO; }
- (BOOL)isDeltaUpdate { return _delta; }
- (NSDictionary *)deltaUpdates { return nil; }
- (NSString *)installationType { return @"application"; }
- (NSURL *)infoURL { return nil; }
- (NSURL *)releaseNotesURL { return nil; }
- (NSString *)versionString { return @"0.2.10"; }
- (NSString *)displayVersionString { return self.versionString; }
- (NSString *)minimumSystemVersion { return @"15.5.0"; }
@end

namespace {
using Check = Result<bool, Error>;
struct Attempt {
  Payload payload;
  SessionStub *session = [SessionStub new];
  UpdaterStub *updater = [UpdaterStub new];
  ItemStub *item = [ItemStub new];
  Done decision;
  int installs{}, failures{}, checks{}, cancellations{}, notices{};
  std::optional<Error> error;
  std::vector<SPUUserUpdateChoice> choices;

  explicit Attempt(bool beginCheck = true, bool observePending = true) {
    Candidate candidate;
    candidate.version = {0, 2, 10};
    candidate.minimum_os = {15, 5, 0};
    candidate.asset_size = image_size;
    updater.session = session;
    MacSparkleCallbacks callbacks{
        [this](Done d) { ++checks; decision = std::move(d); },
        [this] { ++installs; },
        [this](Error e) { ++failures; error = std::move(e); }};
    if (observePending)
      callbacks.pending = [this] { ++notices; };
    [session start:(id)updater candidate:candidate archive:payload.path feed:feed
          callbacks:std::move(callbacks)];
    HDRSHOT_CHECK(session.active);
    NSError *reason = nil;
    HDRSHOT_CHECK(![session updater:(id)updater mayPerformUpdateCheck:SPUUpdateCheckUpdatesInBackground
                               error:&reason]);
    HDRSHOT_CHECK([reason.userInfo[NSLocalizedDescriptionKey] length] > 0);
    if (!beginCheck)
      return;
    HDRSHOT_CHECK([session updater:(id)updater mayPerformUpdateCheck:SPUUpdateCheckUpdates error:&reason]);
    item.fileURL = [NSURL URLWithString:@"Release.dmg" relativeToURL:updater.feedURL];
    item.contentLength = image_size;
    item.signingValidationStatus = SPUAppcastSigningValidationStatusSucceeded;
  }
  ~Attempt() { [session invalidate]; }

  void found() {
    [session showUpdateFoundWithAppcastItem:(id)item state:(id)item
                                      reply:^(SPUUserUpdateChoice value) { choices.push_back(value); }];
  }
  bool select() {
    [session showUserInitiatedUpdateCheckWithCancellation:^{ ++cancellations; }];
    fetch(QUrl::fromNSURL(updater.feedURL), feed);
    [session updater:(id)updater didFinishLoadingAppcast:(id)item];
    NSError *reason = nil;
    BOOL accepted = [session updater:(id)updater shouldProceedWithUpdate:(id)item
                updateCheck:SPUUpdateCheckUpdates error:&reason];
    HDRSHOT_CHECK(accepted || [reason.userInfo[NSLocalizedDescriptionKey] length] > 0);
    return accepted;
  }
  void download() {
    HDRSHOT_CHECK(select());
    found();
    HDRSHOT_CHECK(choices.size() == 1 && choices.front() == SPUUserUpdateChoiceInstall);
    auto *request = [NSMutableURLRequest requestWithURL:item.fileURL];
    [session updater:(id)updater willDownloadUpdate:(id)item withRequest:request];
    [session showDownloadInitiatedWithCancellation:^{ ++cancellations; }];
  }
  void extract() {
    download();
    fetch(QUrl::fromNSURL(item.fileURL.absoluteURL), image);
    [session updater:(id)updater didDownloadUpdate:(id)item];
    [session showDownloadDidStartExtractingUpdate];
  }
  void ready() {
    [session showReadyToInstallAndRelaunch:^(SPUUserUpdateChoice value) { choices.push_back(value); }];
  }
  void finish(NSError *cause = nil) {
    [session updater:(id)updater didFinishUpdateCycleForUpdateCheck:SPUUpdateCheckUpdates error:cause];
  }
};

void single_approval() {
  Attempt a;
  a.extract();
  a.ready();
  a.ready();
  HDRSHOT_CHECK(a.checks == 1 && !a.installs && !a.failures);
  HDRSHOT_CHECK(![a.session updaterShouldRelaunchApplication:(id)a.updater]);
  a.decision(Check::success(true));
  a.decision(Check::success(false));
  a.ready();
  HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceInstall);
  HDRSHOT_CHECK([a.session updaterShouldRelaunchApplication:(id)a.updater]);
  HDRSHOT_CHECK(!a.installs);
  [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
  [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
  a.finish();
  HDRSHOT_CHECK(a.installs == 1 && !a.failures && !a.cancellations && !a.notices);
  [a.session timedOut];
  HDRSHOT_CHECK(a.notices == 1 && a.session.active);
}

void withdraw() {
  Attempt a;
  a.extract();
  a.ready();
  const auto cause = failure("withdrawn_at_ready");
  a.decision(Check::failure(cause));
  a.decision(Check::success(true));
  HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceSkip);
  [a.session dismissUpdateInstallation];
  [a.session updater:(id)[UpdaterStub new] didFinishUpdateCycleForUpdateCheck:SPUUpdateCheckUpdates error:nil];
  [a.session updater:(id)a.updater didFinishUpdateCycleForUpdateCheck:SPUUpdateCheckUpdateInformation error:nil];
  HDRSHOT_CHECK(!a.failures && !a.installs && a.session.active);
  a.finish();
  a.finish();
  HDRSHOT_CHECK(a.failures == 1 && a.error == cause && !a.session.active && !a.notices);
}

void refuse_recovery() {
  for (auto stage : {SPUUserUpdateStageDownloaded, SPUUserUpdateStageInstalling}) {
    Attempt a;
    a.item.stage = stage;
    a.found();
    HDRSHOT_CHECK(a.choices.size() == 1 && a.choices.front() == SPUUserUpdateChoiceSkip);
    HDRSHOT_CHECK(!a.failures && !a.installs && !a.checks);
    a.finish();
    HDRSHOT_CHECK(a.error == failure("mac_sparkle_resumed"));
  }
}

void provenance() {
  for (int bad = 0; bad < 5; ++bad) {
    Attempt a;
    switch (bad) {
    case 0: a.item.delta = YES; break;
    case 1: a.item.duplicate = YES; break;
    case 2: a.item.contentLength = 99; break;
    case 3: a.item.signingValidationStatus = SPUAppcastSigningValidationStatusSkipped; break;
    case 4: a.item.fileURL = [NSURL URLWithString:@"http://127.0.0.1:1/Release.dmg"]; break;
    }
    HDRSHOT_CHECK(!a.select());
    a.finish();
    HDRSHOT_CHECK(a.error == failure("mac_sparkle_invalid") && !a.installs);
  }
  Attempt a;
  a.session.proxy = YES;
  a.download();
  HDRSHOT_CHECK(a.cancellations == 1 && !a.installs);
  a.finish();
  HDRSHOT_CHECK(a.error == failure("mac_sparkle_proxy"));
}

void veto_errors() {
  Attempt a(false);
  NSError *__autoreleasing *ignore = nullptr;
  HDRSHOT_CHECK(![a.session updater:(id)a.updater mayPerformUpdateCheck:SPUUpdateCheckUpdateInformation
                               error:ignore]);
  NSError *reason = nil;
  a.session.proxy = YES;
  HDRSHOT_CHECK(![a.session updater:(id)a.updater mayPerformUpdateCheck:SPUUpdateCheckUpdates
                               error:&reason]);
  HDRSHOT_CHECK([reason.userInfo[NSLocalizedDescriptionKey] length] > 0);
  a.finish(reason);
  HDRSHOT_CHECK(a.error == failure("mac_sparkle_proxy"));
  Attempt b;
  HDRSHOT_CHECK(![b.session updater:(id)b.updater shouldProceedWithUpdate:(id)b.item
                         updateCheck:SPUUpdateCheckUpdates error:ignore]);
  b.finish();
  HDRSHOT_CHECK(b.error == failure("mac_sparkle_invalid"));
}

void timeouts() {
  Attempt delayed(false);
  [delayed.session timedOut];
  NSError *reason = nil;
  HDRSHOT_CHECK(![delayed.session updater:(id)delayed.updater mayPerformUpdateCheck:SPUUpdateCheckUpdates
                                    error:&reason]);
  HDRSHOT_CHECK(delayed.notices == 1 && !delayed.failures);
  delayed.finish();
  HDRSHOT_CHECK(delayed.error == failure("mac_sparkle_timeout"));
  Attempt checking;
  __block int cancelled = 0;
  [checking.session showUserInitiatedUpdateCheckWithCancellation:^{ ++cancelled; }];
  [checking.session timedOut];
  HDRSHOT_CHECK(cancelled == 1 && !checking.failures && checking.notices == 1);
  checking.finish();
  HDRSHOT_CHECK(checking.error == failure("mac_sparkle_timeout"));
  for (int stage = 0; stage < 3; ++stage) {
    Attempt a;
    if (!stage)
      a.download();
    else
      a.extract();
    if (stage == 2)
      a.ready();
    [a.session timedOut];
    if (stage == 1)
      a.ready();
    if (a.decision)
      a.decision(Check::success(true));
    HDRSHOT_CHECK(!a.installs && !a.failures && a.notices == 1);
    HDRSHOT_CHECK(a.cancellations == (stage == 0));
    if (stage)
      HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceSkip);
    a.finish();
    HDRSHOT_CHECK(a.error == failure("mac_sparkle_timeout"));
  }
}

void missing_progress() {
  // Expire the real one-shot timer after each transition. No additional
  // framework callback is needed to make an uncertain outcome visible.
  enum { extracting, rechecking, skipped, approved, installing };
  for (int stage = extracting; stage <= installing; ++stage) {
    Attempt a;
    a.session.expire = stage == extracting;
    a.extract();
    if (stage >= rechecking) {
      a.session.expire = stage == rechecking;
      a.ready();
    }
    if (stage >= skipped) {
      a.session.expire = stage != installing;
      a.decision(Check::success(stage != skipped));
    }
    if (stage == installing) {
      a.session.expire = YES;
      [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
    }
    QEventLoop loop;
    QTimer::singleShot(10ms, &loop, &QEventLoop::quit);
    loop.exec();
    HDRSHOT_CHECK(a.notices == 1 && !a.failures && a.session.active);
    [a.session timedOut];
    HDRSHOT_CHECK(a.notices == 1 && a.installs == (stage == installing));
    if (stage < approved) {
      if (stage == extracting)
        a.ready();
      if (a.decision)
        a.decision(Check::success(true));
      HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceSkip);
      a.finish();
      HDRSHOT_CHECK(a.failures == 1 && !a.installs);
    } else {
      [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
      HDRSHOT_CHECK(a.installs == 1 && a.choices.size() == 2);
      a.finish([NSError errorWithDomain:SUSparkleErrorDomain code:SUAuthenticationFailure userInfo:nil]);
      HDRSHOT_CHECK(a.failures == 1 && a.error->code == ErrorCode::permission_denied);
    }
    [a.session timedOut];
    HDRSHOT_CHECK(!a.session.active && a.notices == 1);
  }
  Attempt optional(true, false);
  [optional.session timedOut];
  optional.finish();
  HDRSHOT_CHECK(!optional.notices && optional.failures == 1);
}

void premature_finish() {
  for (bool ready : {false, true}) {
    Attempt a;
    a.extract();
    if (ready)
      a.ready();
    a.finish();
    HDRSHOT_CHECK(a.notices == 1 && a.session.active && !a.failures);
    if (ready)
      a.decision(Check::success(true));
    else
      a.ready();
    HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceSkip);
    // Neither a duplicate finish nor a timer proves that the earlier
    // completion acknowledged our later Skip.
    a.finish();
    [a.session timedOut];
    HDRSHOT_CHECK(a.notices == 1 && !a.failures && !a.installs && a.session.active);
  }
}

void delayed_handoff() {
  for (bool earlyFinish : {false, true}) {
    Attempt a;
    a.extract();
    a.ready();
    a.decision(Check::success(true));
    if (earlyFinish)
      a.finish();
    else
      [a.session timedOut];
    [a.session timedOut];
    HDRSHOT_CHECK(a.notices == 1 && !a.installs && !a.failures);
    a.session.expire = YES;
    [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
    [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
    HDRSHOT_CHECK(a.installs == 1 && a.notices == 1);
    QEventLoop loop;
    QTimer::singleShot(10ms, &loop, &QEventLoop::quit);
    loop.exec();
    HDRSHOT_CHECK(a.notices == 2 && a.session.active);
    [a.session timedOut];
    a.finish();
    HDRSHOT_CHECK(a.notices == 2 && !a.failures && a.installs == 1);
  }
}

void completed_installation() {
  Attempt a;
  a.extract();
  a.ready();
  a.decision(Check::success(true));
  [a.session updater:(id)a.updater willInstallUpdate:(id)a.item];
  __block int acknowledgements = 0;
  [a.session showUpdateInstalledAndRelaunched:YES acknowledgement:^{ ++acknowledgements; }];
  a.finish();
  [a.session timedOut];
  HDRSHOT_CHECK(acknowledgements == 1 && a.installs == 1 && !a.failures && !a.notices);
}

void invalidate_and_retry() {
  Attempt a;
  a.extract();
  a.ready();
  __weak SessionStub *prior = a.session;
  [a.session invalidate];
  [a.session invalidate];
  a.finish();
  a.session = nil;
  HDRSHOT_CHECK(prior == nil);
  Attempt next;
  a.decision(Check::success(true));
  HDRSHOT_CHECK(!a.installs && !a.failures && !next.installs);
  HDRSHOT_CHECK(a.choices.size() == 2 && a.choices.back() == SPUUserUpdateChoiceSkip);
  next.finish([NSError errorWithDomain:SUSparkleErrorDomain code:SUInstallationCanceledError userInfo:nil]);
  HDRSHOT_CHECK(next.failures == 1 && next.error->code == ErrorCode::operation_cancelled);
}
} // namespace

int main(int argc, char **argv) {
  @autoreleasepool {
    QCoreApplication app(argc, argv);
    return hdrshot::test::run({
        {"one bound archive after one feed", one_delivery},
        {"reject invalid requests before consuming a route", reject_requests},
        {"unique path, deadline, connection cap and destruction", close_and_limit},
        {"reject unbound or inconsistent inputs", reject_files},
        {"one authorization opens the quit gate at willInstall only", single_approval},
        {"withdrawal waits for the same cycle's end and preserves the cause", withdraw},
        {"resumed installations never inherit permission", refuse_recovery},
        {"reject proxy changes, altered origins, unsigned and delta entries", provenance},
        {"delegate vetoes populate NSError and tolerate a missing output", veto_errors},
        {"timeout cancellation depends on stage", timeouts},
        {"missing callbacks notify once and permit a late outcome", missing_progress},
        {"a premature cycle end cannot authorize an outstanding reply", premature_finish},
        {"a late handoff permits one new notice if quitting stalls", delayed_handoff},
        {"completed installation stops the quit timer without a notice", completed_installation},
        {"destruction cancels once and ignores stale approval", invalidate_and_retry},
    });
  }
}

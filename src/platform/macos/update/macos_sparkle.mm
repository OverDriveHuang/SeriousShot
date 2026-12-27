#import <CFNetwork/CFNetwork.h>
#import "platform/macos/update/macos_sparkle_session.hpp"

#include "platform/macos/update/macos_sparkle_bridge.hpp"
#include "platform/qt/update/macos_update_identity.hpp"
#include "platform/qt/update/update_catalog.hpp"
#include "platform/qt/update/update_storage.hpp"
#include <QTimer>
#include <utility>

using namespace hdrshot;
using namespace hdrshot::update;
using namespace std::chrono_literals;

namespace {
enum class Stage {
  idle, starting, checking, loaded, selected, offered, downloading, downloaded,
  extracting, rechecking, skipped, approved, installing, finished
};
using Choice = void (^)(SPUUserUpdateChoice);

// Sparkle requires an NSError for a delegate veto. The application presents
// the original diagnostic reason through Runtime's bilingual UI mapping.
BOOL veto(NSError **error, NSString *description) {
  if (error)
    *error = [NSError errorWithDomain:@"dev.hdrshot.update" code:1
                             userInfo:@{NSLocalizedDescriptionKey: description}];
  return NO;
}

Error sparkle_error(NSError *error) {
  if (![error.domain isEqualToString:SUSparkleErrorDomain])
    return failure("mac_sparkle_failed");
  Error result;
  switch (error.code) {
  case SUInstallationCanceledError:
  case SUInstallationAuthorizeLaterError:
    result = failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled);
    break;
  case SURunningTranslocated:
  case SURunningFromDiskImageError:
  case SUInstallationWriteNoPermissionError:
  case SUAuthenticationFailure:
    result = failure("mac_sparkle_permission", ErrorCode::permission_denied);
    break;
  case SUDownloadError:
    result = failure("mac_sparkle_bridge");
    break;
  case SUNoUpdateError:
  case SUAppcastParseError:
  case SUSignatureError:
  case SUValidationError:
  case SUNotValidUpdateError:
  case SUDowngradeError:
    result = failure("mac_sparkle_invalid");
    break;
  default:
    result = failure("mac_sparkle_failed");
  }
  result.safe_context["sparkle_code"] = std::to_string(error.code);
  return result;
}
} // namespace

@implementation SeriousShotSparkleSession {
  __weak SPUUpdater *_updater; // SPUUpdater owns its user driver.
  MacSparkleBridge _bridge;
  QTimer _deadline;
  MacSparkleCallbacks _callbacks;
  Candidate _candidate;
  NSString *_feedURL;
  NSString *_archiveURL;
  Stage _stage;
  BOOL _cycleEnded, _pendingShown;
  std::optional<Error> _error;
  void (^_cancel)(void);
  Choice _ready;
}

- (BOOL)active {
  return _stage != Stage::idle && _stage != Stage::finished;
}

- (void)invalidate {
  if (![self active])
    return;
  _stage = Stage::finished;
  _callbacks = {};
  _deadline.stop();
  _bridge.stop();
  Choice ready = _ready;
  auto cancel = _cancel;
  _ready = nil;
  _cancel = nil;
  if (ready)
    ready(SPUUserUpdateChoiceSkip);
  else if (cancel && !_bridge.delivered())
    cancel();
}

- (void)fail:(Error)error {
  auto callback = std::move(_callbacks.failed);
  [self invalidate];
  if (callback)
    callback(std::move(error));
}

- (void)remember:(Error)error {
  if (!_error)
    _error = std::move(error);
}

- (void)watchForProgress:(std::chrono::milliseconds)duration {
  if ([self active] && (!_cycleEnded || _stage == Stage::installing))
    _deadline.start(duration);
}

- (void)notifyPending {
  _deadline.stop();
  if (_pendingShown)
    return;
  _pendingShown = YES;
  auto pending = _callbacks.pending;
  if (pending)
    pending();
}

- (void)skip:(Choice)reply {
  // Dismiss after preparation would install on an ordinary quit. A Skip
  // queues the cancellation. Only the matching cycle's completion can
  // release the application's exit guard.
  Choice pending = [reply copy];
  if ([self active])
    _stage = Stage::skipped;
  _ready = nil;
  _cancel = nil;
  [self watchForProgress:30s];
  _bridge.stop();
  pending(SPUUserUpdateChoiceSkip);
}

- (void)timedOut {
  if (![self active] || (_cycleEnded && _stage != Stage::installing))
    return;
  if (_stage == Stage::skipped || _stage == Stage::approved || _stage == Stage::installing) {
    // The one-shot response has already been sent. In particular a delayed
    // willInstall must still be able to complete an approved handoff.
    [self notifyPending];
    return;
  }
  [self remember:failure("mac_sparkle_timeout")];
  _bridge.stop();
  __weak SeriousShotSparkleSession *weakSelf = self;
  if (_ready) {
    [self skip:_ready];
  } else if (_cancel && !_bridge.delivered()) {
    auto cancel = _cancel;
    _cancel = nil;
    cancel();
  }
  // Extraction and system authorization have no public cancellation block.
  // Wait for the actual failure or Skip at ready. Never infer cancellation
  // from a timer or sessionInProgress.
  [weakSelf notifyPending];
}

- (BOOL)directURL:(NSURL *)url {
  if (![url.scheme isEqualToString:@"http"] || ![url.host isEqualToString:@"127.0.0.1"] ||
      !url.port || url.user || url.password || url.query || url.fragment)
    return false;
  NSDictionary *settings = CFBridgingRelease(CFNetworkCopySystemProxySettings());
  if (!settings)
    return false;
  NSArray *routes = CFBridgingRelease(CFNetworkCopyProxiesForURL(
      (__bridge CFURLRef)url, (__bridge CFDictionaryRef)settings));
  return routes.count == 1 &&
         [routes[0][(__bridge NSString *)kCFProxyTypeKey] isEqual:(__bridge NSString *)kCFProxyTypeNone];
}

- (void)start:(SPUUpdater *)updater candidate:(const Candidate &)candidate
      archive:(const QString &)archive feed:(const QByteArray &)feed
    callbacks:(MacSparkleCallbacks)callbacks {
  _updater = updater;
  _candidate = candidate;
  _callbacks = std::move(callbacks);
  _stage = Stage::starting;
  if (auto error = _bridge.open(archive, candidate.asset_size, feed)) {
    [self fail:*error];
    return;
  }
  _feedURL = [NSString stringWithUTF8String:_bridge.feed_url().constData()];
  _archiveURL = [NSString stringWithUTF8String:_bridge.archive_url().constData()];
  if (![self directURL:[NSURL URLWithString:_feedURL]] ||
      ![self directURL:[NSURL URLWithString:_archiveURL]]) {
    [self fail:failure("mac_sparkle_proxy")];
    return;
  }
  NSError *error = nil;
  if (![updater startUpdater:&error]) {
    [self fail:sparkle_error(error)];
    return;
  }
  // Plist defaults are off, and user defaults must not enable a second
  // scheduler, automatic installation or profile parameters on our feed.
  if (updater.automaticallyChecksForUpdates)
    updater.automaticallyChecksForUpdates = NO;
  if (updater.automaticallyDownloadsUpdates)
    updater.automaticallyDownloadsUpdates = NO;
  if (updater.sendsSystemProfile)
    updater.sendsSystemProfile = NO;
  if (!updater.canCheckForUpdates || ![updater.feedURL.absoluteString isEqualToString:_feedURL]) {
    [self fail:failure("mac_sparkle_invalid")];
    return;
  }
  __weak SeriousShotSparkleSession *weakSelf = self;
  _deadline.setSingleShot(true);
  QObject::connect(&_deadline, &QTimer::timeout, &_deadline, [weakSelf] { [weakSelf timedOut]; });
  [self watchForProgress:90s];
  [updater checkForUpdates];
}

- (NSString *)feedURLStringForUpdater:(SPUUpdater *)updater { return _feedURL; }

- (BOOL)updater:(SPUUpdater *)updater mayPerformUpdateCheck:(SPUUpdateCheck)check
          error:(NSError **)error {
  if (_error || _stage != Stage::starting || updater != _updater || check != SPUUpdateCheckUpdates)
    return veto(error, @"This check is outside the confirmed update session.");
  _stage = Stage::checking;
  if (![updater.feedURL.absoluteString isEqualToString:_feedURL]) {
    [self remember:failure("mac_sparkle_invalid")];
    return veto(error, @"The update feed differs from the confirmed local feed.");
  }
  if (![self directURL:updater.feedURL]) {
    [self remember:failure("mac_sparkle_proxy")];
    return veto(error, @"The local update feed requires a direct connection.");
  }
  return YES;
}

- (BOOL)matches:(SUAppcastItem *)item {
  NSString *version = [NSString stringWithUTF8String:_candidate.version.text().c_str()];
  NSString *minimum = [NSString stringWithUTF8String:_candidate.minimum_os.text().c_str()];
  // A relative enclosure URL retains its base. Comparing NSURL objects
  // directly would reject Sparkle's resolved, signed Release.dmg.
  return item && item.signingValidationStatus == SPUAppcastSigningValidationStatusSucceeded &&
         [item.fileURL.absoluteString isEqualToString:_archiveURL] &&
         [item.fileURL.baseURL.absoluteString isEqualToString:_feedURL] &&
         [item.fileURL.relativeString isEqualToString:@"Release.dmg"] &&
         [item.versionString isEqualToString:version] && [item.displayVersionString isEqualToString:version] &&
         [item.minimumSystemVersion isEqualToString:minimum] && item.contentLength == _candidate.asset_size &&
         [item.installationType isEqualToString:@"application"] && item.macOsUpdate &&
         !item.informationOnlyUpdate && !item.deltaUpdate && !item.deltaUpdates.count &&
         !item.releaseNotesURL && !item.infoURL;
}

- (void)updater:(SPUUpdater *)updater didFinishLoadingAppcast:(SUAppcast *)appcast {
  _cancel = nil;
  if (updater != _updater || _stage != Stage::checking || appcast.items.count != 1 ||
      appcast.signingValidationStatus != SPUAppcastSigningValidationStatusSucceeded ||
      ![self matches:appcast.items.firstObject]) {
    [self remember:failure("mac_sparkle_invalid")];
    return;
  }
  _stage = Stage::loaded;
}

- (BOOL)updater:(SPUUpdater *)updater shouldProceedWithUpdate:(SUAppcastItem *)item
    updateCheck:(SPUUpdateCheck)check error:(NSError **)error {
  if (_error || updater != _updater || check != SPUUpdateCheckUpdates ||
      _stage != Stage::loaded || ![self matches:item]) {
    [self remember:failure("mac_sparkle_invalid")];
    return veto(error, @"The update does not match the confirmed signed appcast.");
  }
  _stage = Stage::selected;
  return YES;
}

- (BOOL)updater:(SPUUpdater *)updater shouldDownloadReleaseNotesForUpdate:(SUAppcastItem *)item {
  return NO;
}

- (void)showUpdatePermissionRequest:(SPUUpdatePermissionRequest *)request
                              reply:(void (^)(SUUpdatePermissionResponse *))reply {
  reply([[SUUpdatePermissionResponse alloc] initWithAutomaticUpdateChecks:NO sendSystemProfile:NO]);
}

- (void)showUserInitiatedUpdateCheckWithCancellation:(void (^)(void))cancel {
  if (_stage != Stage::checking || _error)
    cancel();
  else
    _cancel = [cancel copy];
}

- (void)showUpdateFoundWithAppcastItem:(SUAppcastItem *)item state:(SPUUserUpdateState *)state
                                 reply:(Choice)reply {
  _cancel = nil;
  if (state.stage != SPUUserUpdateStageNotDownloaded) {
    // In particular, Install on an already installing update bypasses the
    // ready callback. Skip clears a resumed download or cancels its installer.
    [self remember:failure("mac_sparkle_resumed")];
    [self skip:reply];
    return;
  }
  if (_error || _stage != Stage::selected || !state.userInitiated || ![self matches:item]) {
    [self remember:failure("mac_sparkle_invalid")];
    reply(SPUUserUpdateChoiceDismiss);
    return;
  }
  _stage = Stage::offered;
  reply(SPUUserUpdateChoiceInstall);
}

- (void)updater:(SPUUpdater *)updater willDownloadUpdate:(SUAppcastItem *)item
    withRequest:(NSMutableURLRequest *)request {
  if (_error || updater != _updater || _stage != Stage::offered || ![self matches:item] ||
      ![request.URL.absoluteString isEqualToString:_archiveURL] ||
      ![request.HTTPMethod isEqualToString:@"GET"]) {
    [self remember:failure("mac_sparkle_invalid")];
  } else if (![self directURL:request.URL.absoluteURL]) {
    [self remember:failure("mac_sparkle_proxy")];
  } else if (!_bridge.allow_archive()) {
    [self remember:failure("mac_sparkle_bridge")];
  } else {
    _stage = Stage::downloading;
    return;
  }
  // The delegate method has no veto return. Never let the ensuing task
  // access the unexpected origin, even while its cancellation is queued.
  _bridge.stop();
  request.URL = [NSURL URLWithString:@"about:blank"];
}

- (void)showDownloadInitiatedWithCancellation:(void (^)(void))cancel {
  if (_error || _stage != Stage::downloading)
    cancel();
  else
    _cancel = [cancel copy];
}

- (void)updater:(SPUUpdater *)updater didDownloadUpdate:(SUAppcastItem *)item {
  if (![self active])
    return;
  _cancel = nil;
  if (updater != _updater || _stage != Stage::downloading || !_bridge.delivered() || ![self matches:item])
    [self remember:failure("mac_sparkle_bridge")];
  _bridge.stop();
  _stage = Stage::downloaded;
}

- (void)showDownloadDidStartExtractingUpdate {
  if (![self active])
    return;
  _cancel = nil;
  if (_stage != Stage::downloaded)
    [self remember:failure("mac_sparkle_invalid")];
  _stage = Stage::extracting;
  [self watchForProgress:300s];
}

- (void)decide:(Result<bool, Error>)decision {
  if (_stage != Stage::rechecking || !_ready)
    return;
  if (!decision)
    [self remember:decision.error()];
  else if (!decision.value())
    [self remember:failure("mac_sparkle_cancelled", ErrorCode::operation_cancelled)];
  if (_error) {
    [self skip:_ready];
    return;
  }
  Choice reply = _ready;
  _ready = nil;
  _stage = Stage::approved;
  [self watchForProgress:30s];
  reply(SPUUserUpdateChoiceInstall);
}

- (void)showReadyToInstallAndRelaunch:(Choice)reply {
  if (_stage == Stage::rechecking || _stage == Stage::skipped ||
      _stage == Stage::approved || _stage == Stage::installing)
    return;
  if (_error || _stage != Stage::extracting || !_callbacks.recheck) {
    [self remember:failure("mac_sparkle_invalid")];
    [self skip:reply];
    return;
  }
  _stage = Stage::rechecking;
  _ready = [reply copy];
  [self watchForProgress:90s];
  __weak SeriousShotSparkleSession *weakSelf = self;
  auto recheck = std::move(_callbacks.recheck);
  recheck([weakSelf](Result<bool, Error> decision) { [weakSelf decide:std::move(decision)]; });
}

- (BOOL)updaterShouldRelaunchApplication:(SPUUpdater *)updater {
  return updater == _updater && _stage == Stage::approved && !_error;
}

- (void)updater:(SPUUpdater *)updater willInstallUpdate:(SUAppcastItem *)item {
  if (![self updaterShouldRelaunchApplication:updater] || ![self matches:item])
    return;
  _stage = Stage::installing;
  // The handoff clears the preparation notice. Waiting for normal quit is
  // a separate UI state, even if Sparkle already ended its check cycle.
  _pendingShown = NO;
  [self watchForProgress:90s];
  auto willInstall = std::move(_callbacks.will_install);
  if (willInstall)
    willInstall();
}

- (void)updater:(SPUUpdater *)updater didFinishUpdateCycleForUpdateCheck:(SPUUpdateCheck)check
          error:(NSError *)error {
  if (![self active] || _cycleEnded || updater != _updater || check != SPUUpdateCheckUpdates)
    return;
  _cycleEnded = YES;
  _cancel = nil;
  // A normal check completion after willInstall says nothing about how
  // long shutdown is taking. Let the running quit timer decide when to help.
  if (!error && _stage == Stage::installing)
    return;
  if (!error && (_stage == Stage::extracting || _stage == Stage::rechecking ||
                 _stage == Stage::approved)) {
    // Sparkle 2.11.1 clears its cycle completion after calling it once.
    // A finish preceding our Skip cannot confirm cancellation. Keep the
    // guard, report the uncertain result now and ignore duplicate finishes.
    __weak SeriousShotSparkleSession *weakSelf = self;
    if (_stage == Stage::extracting || _stage == Stage::rechecking) {
      [self remember:failure("mac_sparkle_failed")];
      if (_ready)
        [self skip:_ready];
    }
    [weakSelf notifyPending];
    return;
  }
  [self fail:_error.value_or(sparkle_error(error))];
}

- (void)showUpdateNotFoundWithError:(NSError *)error acknowledgement:(void (^)(void))ack {
  [self remember:sparkle_error(error)];
  ack();
}

- (void)showUpdaterError:(NSError *)error acknowledgement:(void (^)(void))ack {
  [self remember:sparkle_error(error)];
  ack();
}

// Progress, release notes and the single confirmation belong to the Qt UI.
- (void)showDownloadDidReceiveExpectedContentLength:(uint64_t)length {}
- (void)showDownloadDidReceiveDataOfLength:(uint64_t)length {}
- (void)showExtractionReceivedProgress:(double)progress {}
- (void)showUpdateReleaseNotesWithDownloadData:(SPUDownloadData *)data {}
- (void)showUpdateReleaseNotesFailedToDownloadWithError:(NSError *)error {}
- (void)showInstallingUpdateWithApplicationTerminated:(BOOL)terminated
                         retryTerminatingApplication:(void (^)(void))retry {}
- (void)showUpdateInstalledAndRelaunched:(BOOL)relaunched acknowledgement:(void (^)(void))ack {
  // This callback is only possible if the updater survived the installation.
  if (_stage == Stage::installing)
    [self invalidate];
  ack();
}
- (void)dismissUpdateInstallation {}
@end

namespace hdrshot::update {
namespace {
class SparkleDriver final : public MacSparkleDriver {
public:
  ~SparkleDriver() override { [session_ invalidate]; }

  void start(const Candidate &candidate, const QString &archive, const QByteArray &feed,
             MacSparkleCallbacks callbacks) override {
    if (!callbacks.failed)
      return;
    if ([session_ active]) {
      callbacks.failed(failure("mac_sparkle_busy"));
      return;
    }
    NSBundle *app = NSBundle.mainBundle;
    NSString *encoded = [app objectForInfoDictionaryKey:@"SUPublicEDKey"];
    if (![NSThread isMainThread] || !callbacks.recheck || !callbacks.will_install ||
        ![app.bundleIdentifier isEqualToString:[NSString stringWithUTF8String:macos_update_bundle_id]] ||
        ![encoded isKindOfClass:NSString.class] || feed.isEmpty() ||
        signed_sparkle_feed(candidate, QByteArray::fromBase64(encoded.UTF8String)) != feed) {
      callbacks.failed(failure("mac_sparkle_invalid"));
      return;
    }
    session_ = [SeriousShotSparkleSession new];
    updater_ = [[SPUUpdater alloc] initWithHostBundle:app applicationBundle:app
                                         userDriver:session_ delegate:session_];
    [session_ start:updater_ candidate:candidate archive:archive feed:feed callbacks:std::move(callbacks)];
  }

private:
  SeriousShotSparkleSession *__strong session_ = nil;
  SPUUpdater *__strong updater_ = nil;
};
} // namespace

std::unique_ptr<MacSparkleDriver> make_macos_sparkle_driver() {
  return std::make_unique<SparkleDriver>();
}
} // namespace hdrshot::update

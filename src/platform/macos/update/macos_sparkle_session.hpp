#pragma once

#import <Sparkle/Sparkle.h>
#include "platform/macos/update/macos_sparkle.hpp"

// A distinct delegate per attempt makes completions from an earlier updater
// incapable of authorizing or finishing its successor.
@interface SeriousShotSparkleSession : NSObject <SPUUserDriver, SPUUpdaterDelegate>
- (void)start:(SPUUpdater *)updater
    candidate:(const hdrshot::update::Candidate &)candidate
      archive:(const QString &)archive
         feed:(const QByteArray &)feed
    callbacks:(hdrshot::update::MacSparkleCallbacks)callbacks;
- (BOOL)active;
- (void)invalidate;
@end

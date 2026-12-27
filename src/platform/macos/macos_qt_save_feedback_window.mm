#include "platform/macos/macos_qt_save_feedback_window.hpp"
#include <QGuiApplication>
#include <QWidget>
#import <AppKit/AppKit.h>

namespace hdrshot {
void configure_macos_save_feedback_window(QWidget &window) {
  if (QGuiApplication::platformName() != "cocoa" || !window.internalWinId()) return;
  NSView *view = (__bridge NSView *)(void *)window.internalWinId();
  if (!view || ![view isKindOfClass:NSView.class]) return;
  NSWindow *native = view.window;
  if (native) native.animationBehavior = NSWindowAnimationBehaviorNone;
}

std::optional<Error> reveal_macos_saved_file(const QString &path) {
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:path.toNSString() isDirectory:NO];
    if (!url)
      return Error{ErrorCode::invalid_input, "macos_save_feedback", Retryability::after_user_action,
                   {{"api", "fileURLWithPath"}, {"reason", "invalid_file_url"}}};
    // AppKit accepts the request on any thread and supplies no result callback.
    [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[url]];
    return {};
  }
}
} // namespace hdrshot

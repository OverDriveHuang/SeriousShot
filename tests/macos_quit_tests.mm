#include "platform/macos/macos_quit_filter.hpp"

#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>

#include <QApplication>
#include <QTimer>

#include <iostream>
#include <string_view>
#include <unistd.h>

namespace {

OSStatus send_quit_to_self() {
  const pid_t pid = getpid();
  AEAddressDesc address{typeNull, nullptr};
  AppleEvent event{typeNull, nullptr}, reply{typeNull, nullptr};
  OSStatus status = AECreateDesc(typeKernelProcessID, &pid, sizeof(pid), &address);
  if (status == noErr) {
    status = AECreateAppleEvent(kCoreEventClass, kAEQuitApplication, &address,
        kAutoGenerateReturnID, kAnyTransactionID, &event);
  }
  if (status == noErr) {
    status = AESendMessage(&event, &reply, kAENoReply | kAENeverInteract | kAEDontReconnect,
        kAEDefaultTimeout);
  }
  AEDisposeDesc(&reply);
  AEDisposeDesc(&event);
  AEDisposeDesc(&address);
  return status;
}

bool run_quit(int argc, char** argv, bool from_system) {
  QApplication app(argc, argv);
  app.setQuitOnLastWindowClosed(false);
  [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
  if (NSApp.activationPolicy != NSApplicationActivationPolicyProhibited) {
    std::cerr << "Could not establish background-only activation policy\n";
    return false;
  }

  int requests = 0;
  bool returned_from_request = false;
  bool quit_after_request_returned = false;
  const auto request_shutdown = [&](hdrshot::MacQuitFilter& filter) {
    if (++requests != 1) return;
    filter.queue_exit();
    if (from_system) {
      // A second Quit received before the queued exit must stay intercepted.
      QEvent repeated(QEvent::Quit);
      QCoreApplication::sendEvent(&app, &repeated);
    }
    returned_from_request = true;
  };
  hdrshot::MacQuitFilter filter([&] { request_shutdown(filter); });
  app.installEventFilter(&filter);
  QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&] {
    quit_after_request_returned = returned_from_request;
  });

  QTimer::singleShot(0, &app, [&] {
    if (!from_system) {
      request_shutdown(filter);
    } else if (const auto status = send_quit_to_self(); status != noErr) {
      std::cerr << "Sending Quit AppleEvent failed: " << status << '\n';
      QCoreApplication::exit(2);
    }
  });
  QTimer::singleShot(3000, &app, [] { QCoreApplication::exit(3); });
  const int result = app.exec();
  if (result || requests != 1 || (from_system && !quit_after_request_returned)) {
    std::cerr << "Quit failed: event loop result=" << result << " requests=" << requests
              << " exited after request=" << quit_after_request_returned << '\n';
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const std::string_view entry = argv[1];
  if (entry != "apple-event" && entry != "menu") return 2;
  if (!run_quit(argc, argv, entry == "apple-event")) return 1;
  // AppKit can force exit with status 0. Require this marker after destruction.
  std::cout << "Qt quit and teardown completed\n";
  return 0;
}

#include "platform/macos/macos_qt_nonactivating_window.hpp"

#import <AppKit/AppKit.h>

#include <QEvent>
#include <QGuiApplication>
#include <QPointer>
#include <QWidget>

@interface SeriousShotInputPanel : NSPanel
@property(nonatomic) BOOL castControl;
- (void)setQtWidget:(QWidget*)widget settings:(BOOL)settings;
@end

@implementation SeriousShotInputPanel {
  QPointer<QWidget> _widget;
  BOOL _settings;
}

- (void)setQtWidget:(QWidget*)widget settings:(BOOL)settings {
  _widget = widget;
  _settings = settings;
}

- (BOOL)isZoomed {
  // AppKit can report a borderless cast panel as zoomed. Qt then calls
  // zoom: on first show to restore it and expands it to the whole desktop.
  return self.castControl ? NO : [super isZoomed];
}

- (BOOL)canBecomeKeyWindow {
  // Capture exclusion can order a completely transparent panel before its
  // controls are shown. It must not intercept keyboard navigation meanwhile.
  return _widget && self.alphaValue > 0 && !(_widget->windowFlags() &
                       (Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput));
}

- (BOOL)canBecomeMainWindow { return NO; }

- (BOOL)makeFirstResponder:(NSResponder*)responder {
  // A click inside the native line edit can move Cocoa focus before Qt
  // sees the press. Keep the host's text client (including marked text)
  // for the editor and the controls that proxy their Qt focus to it.
  if (_widget && responder && self.contentView && responder != self.contentView &&
      _widget->property("seriousshotCaptureOverlay").toBool() &&
      [responder isKindOfClass:NSView.class] && ((NSView*)responder).window == self) {
    auto* focus = _widget->focusWidget();
    if (focus && focus->isVisible() && focus->window() == _widget.data() &&
        focus->testAttribute(Qt::WA_InputMethodEnabled)) {
      auto* target = QWidget::find(reinterpret_cast<WId>((__bridge void*)responder));
      if (target && (target == focus || target->focusProxy() == focus))
        return self.firstResponder == self.contentView || [super makeFirstResponder:self.contentView];
    }
  }
  return [super makeFirstResponder:responder];
}

- (void)performClose:(id)sender {
  if (_settings && _widget) {
    _widget->close();
    return;
  }
  [super performClose:sender];
}

- (NSRect)constrainFrameRect:(NSRect)frameRect toScreen:(NSScreen*)screen {
  if (_settings) return [super constrainFrameRect:frameRect toScreen:screen];
  // The selection covers the requested physical screen, including its menu
  // bar and dock. The toolbar has already been placed in Qt's available area.
  return frameRect;
}
@end

namespace hdrshot {
namespace {

NSView* qt_view(WId id) {
  return (__bridge NSView*)(reinterpret_cast<void*>(id));
}

}  // namespace

struct MacQtNonactivatingWindow::Impl final : QObject {
  SeriousShotInputPanel* panel = nil;
  __weak NSView* view = nil;
  QPointer<QWidget> widget;
  Role role = Role::overlay;

  void set_native_frame(const QRect& geometry) {
    const auto primary = NSScreen.screens.firstObject;
    const auto frame = NSMakeRect(geometry.x(), NSMaxY(primary.frame) - geometry.y() - geometry.height(),
                                  geometry.width(), geometry.height());
    if (!NSEqualRects(frame, panel.frame)) [panel setFrame:frame display:NO];
  }

  ~Impl() override {
    if (widget) widget->removeEventFilter(this);
    [panel orderOut:nil];
    auto* qt = view;
    if (qt && panel.contentView == qt) panel.contentView = nil;
    // Qt still owns the view. This adapter only closes its own panel.
    [panel close];
  }

  bool eventFilter(QObject* watched, QEvent* event) override {
    if (watched != widget) return false;
    switch (event->type()) {
      case QEvent::Hide:
      case QEvent::Destroy:
        [panel orderOut:nil];
        break;
      case QEvent::Show:
        if (qt_view(widget->internalWinId()).window == panel) {
          // A Qt window embedded in this panel resizes its view without
          // moving the native window. Follow the popup's Qt-selected frame
          // before ordering it onscreen.
          if (role == Role::popup) set_native_frame(widget->geometry());
          if (widget->isVisible() && !panel.visible) [panel orderFrontRegardless];
        }
        break;
      case QEvent::WinIdChange:
        if (qt_view(widget->internalWinId()).window != panel) [panel orderOut:nil];
        break;
      default:
        break;
    }
    return false;
  }
};

MacQtNonactivatingWindow::MacQtNonactivatingWindow(QWidget& widget, Role role)
    : impl_(std::make_unique<Impl>()) {
  impl_->role = role;
  NSView* view = qt_view(widget.winId());
  NSWindow* source = view.window;
  if (!source || source.contentView != view) return;

  // AppKit's nonactivating behavior must be selected at initialization.
  // Keep the Qt view as the content view, so Cocoa hands it keyboard,
  // pointer, accessibility, and input-method events normally.
  const auto source_frame = source.frame;
  const bool settings = role == Role::settings;
  const auto style = settings ? source.styleMask : NSWindowStyleMaskBorderless;
  auto* panel = [[SeriousShotInputPanel alloc]
      initWithContentRect:[source contentRectForFrameRect:source_frame]
      styleMask:style | NSWindowStyleMaskNonactivatingPanel
      backing:NSBackingStoreBuffered defer:NO screen:source.screen];
  if (!panel) return;
  panel.castControl = role == Role::cast_control;
  [panel setQtWidget:&widget settings:settings];
  panel.releasedWhenClosed = NO;
  // A status menu needs to keep the key panel through the action click.
  // Qt's shared NSView does not declare a per-control need for panel input.
  panel.becomesKeyOnlyIfNeeded = role != Role::popup;
  panel.hidesOnDeactivate = NO;
  panel.backgroundColor = source.backgroundColor;
  panel.opaque = source.opaque;
  panel.hasShadow = source.hasShadow;
  panel.level = source.level;
  panel.collectionBehavior = source.collectionBehavior;
  panel.animationBehavior = NSWindowAnimationBehaviorNone;
  panel.movable = settings && source.movable;
  if (settings) {
    panel.title = source.title;
    panel.minSize = source.minSize;
    panel.maxSize = source.maxSize;
    panel.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace |
        NSWindowCollectionBehaviorFullScreenAuxiliary;
  }
  source.contentView = nil;
  panel.contentView = view;
  [panel setFrame:source_frame display:NO];
  impl_->view = view;
  impl_->panel = panel;
  impl_->widget = &widget;
  widget.installEventFilter(impl_.get());
}

MacQtNonactivatingWindow::~MacQtNonactivatingWindow() = default;

bool MacQtNonactivatingWindow::owns(const QWidget& widget) const {
  return impl_->panel && qt_view(widget.internalWinId()).window == impl_->panel;
}

std::function<void()> MacQtNonactivatingWindow::suspend_key_responder() {
  if (!impl_->widget || !owns(*impl_->widget)) return {};
  auto* view = impl_->view;
  auto* window = view.window;
  if (!window.keyWindow || window.firstResponder != view || ![window makeFirstResponder:nil]) return {};

  __weak NSWindow* previous_window = window;
  __weak NSView* previous_view = view;
  return [previous_window, previous_view] {
    auto* window = previous_window;
    if (window.keyWindow && window.firstResponder == window && previous_view.window == window)
      [window makeFirstResponder:previous_view];
  };
}

void MacQtNonactivatingWindow::focus(QWidget& widget) {
  if (!owns(widget) || !widget.isVisible()) return;
  auto* panel = impl_->panel;
  [panel orderFrontRegardless];
  [panel makeKeyWindow];
  // When the window was first shown, AppKit may already have selected the
  // view while the panel was not key. Let Qt observe focus in the key panel.
  if (panel.firstResponder == impl_->view && QGuiApplication::focusWindow() != widget.windowHandle())
    [panel makeFirstResponder:nil];
  [panel makeFirstResponder:impl_->view];
}

void MacQtNonactivatingWindow::place(QWidget& widget, const QRect& geometry) {
  widget.setGeometry(geometry);
  // An embedded view's Qt geometry and its AppKit carrier can disagree.
  // Reconcile the actual panel after Qt has applied its geometry.
  if (owns(widget)) impl_->set_native_frame(geometry);
}

}  // namespace hdrshot

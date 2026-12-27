#include "platform/windows/windows_pinned_gestures.hpp"
#include "ports/diagnostics_port.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/pinned_screenshot_window.hpp"

#include <QApplication>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QWheelEvent>
#include <wrl/implements.h>
#include <algorithm>
#include <cmath>
#include <utility>

namespace hdrshot {
using namespace Microsoft::WRL;

// AddEventHandler delivers on the HWND owner's thread. Late callbacks cannot
// hold a pin open or apply the previous HWND's transform to its replacement.
struct WindowsPinnedGestures::Handler final
    : RuntimeClass<RuntimeClassFlags<ClassicCom>, IDirectManipulationViewportEventHandler,
                   IDirectManipulationInteractionEventHandler> {
  QPointer<WindowsPinnedGestures> owner;
  STDMETHOD(OnViewportStatusChanged)(IDirectManipulationViewport *view,
      DIRECTMANIPULATION_STATUS current, DIRECTMANIPULATION_STATUS) override {
    if (owner) owner->status(view, current);
    return S_OK;
  }
  STDMETHOD(OnViewportUpdated)(IDirectManipulationViewport *) override { return S_OK; }
  STDMETHOD(OnContentUpdated)(IDirectManipulationViewport *view,
                              IDirectManipulationContent *content) override {
    float matrix[6]{};
    const auto result = content->GetContentTransform(matrix, 6);
    if (!owner || !owner->active_ || owner->active_->view.Get() != view) return result;
    if (FAILED(result)) {
      owner->failed("GetContentTransform", result);
      return result;
    }
    // The system's physical pivot can differ from the cursor used for zoom
    // in the pin. GetCenterPoint returns untransformed content coordinates.
    std::optional<QPointF> pivot;
    if (matrix[0] != owner->scale_) {
      ComPtr<IDirectManipulationPrimaryContent> primary;
      float x{}, y{};
      if (SUCCEEDED(view->GetPrimaryContent(IID_PPV_ARGS(&primary))) &&
          SUCCEEDED(primary->GetCenterPoint(&x, &y)) && std::isfinite(x) && std::isfinite(y))
        pivot = QPointF(x, y);
    }
    if (owner) owner->sample(view, matrix[0], {matrix[4], matrix[5]}, pivot);
    return result;
  }
  STDMETHOD(OnInteraction)(IDirectManipulationViewport2 *view,
                           DIRECTMANIPULATION_INTERACTION_TYPE interaction) override {
    if (owner) owner->interaction(view, interaction);
    return S_OK;
  }
};

WindowsPinnedGestures::WindowsPinnedGestures(PinnedScreenshotWindow &pin,
    std::shared_ptr<DiagnosticsPort> diagnostics)
    : QObject(&pin), pin_(&pin), source_(pin.source_view()),
      surface_(pin.source_view()->presentation_widget()), diagnostics_(std::move(diagnostics)) {
  setObjectName("windowsPinnedGestures");
  locate_pointer_ = [](UINT32 id, POINTER_INPUT_TYPE &device, POINT &screen) {
    return GetPointerType(id, &device) && GetCursorPos(&screen);
  };
  set_contact_ = [](IDirectManipulationViewport &view, UINT32 id) { return view.SetContact(id); };
  pin.reduced_motion = [] {
    BOOL enabled = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && !enabled;
  };
  timer_.setInterval(8);
  timer_.setTimerType(Qt::PreciseTimer);
  connect(&timer_, &QTimer::timeout, this, &WindowsPinnedGestures::pump);
  qApp->installEventFilter(this);
  qApp->installNativeEventFilter(this);
  schedule_bind();
}

WindowsPinnedGestures::~WindowsPinnedGestures() {
  if (qApp) {
    qApp->removeNativeEventFilter(this);
    qApp->removeEventFilter(this);
  }
  // QWidget teardown may already have destroyed the source and pin filters.
  active_ = nullptr;
  unbind();
}

void WindowsPinnedGestures::schedule_bind() {
  if (bind_pending_) return;
  bind_pending_ = true;
  QTimer::singleShot(0, this, [this] {
    bind_pending_ = false;
    bind();
  });
}

HRESULT WindowsPinnedGestures::configure(Viewport &item, HWND hwnd, Handler &handler) {
  if (!GetClientRect(hwnd, &item.bounds) || IsRectEmpty(&item.bounds)) return E_INVALIDARG;
  auto hr = manager_->CreateViewport(nullptr, hwnd, IID_PPV_ARGS(&item.view));
  if (FAILED(hr)) return hr;
  // Windows supplies translation inertia. Scaling has no inertial tail.
  hr = item.view->ActivateConfiguration(DIRECTMANIPULATION_CONFIGURATION_INTERACTION |
      DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_X | DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_Y |
      DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_INERTIA | DIRECTMANIPULATION_CONFIGURATION_SCALING);
  if (FAILED(hr)) return hr;
  hr = item.view->SetViewportOptions(DIRECTMANIPULATION_VIEWPORT_OPTIONS_MANUALUPDATE |
                                    DIRECTMANIPULATION_VIEWPORT_OPTIONS_EXPLICITHITTEST);
  if (FAILED(hr)) return hr;
  hr = item.view->SetViewportRect(&item.bounds);
  if (FAILED(hr)) return hr;
  hr = manager_->Activate(hwnd);
  if (FAILED(hr)) return hr;
  item.hwnd = hwnd;
  hr = item.view->Enable();
  if (FAILED(hr)) return hr;
  hr = item.view->AddEventHandler(hwnd, &handler, &item.cookie);
  item.registered = SUCCEEDED(hr);
  return hr;
}

void WindowsPinnedGestures::bind() {
  if (manager_ || !pin_ || !source_ || !surface_ || !surface_->isVisible()) return;
  auto hr = CoCreateInstance(CLSID_DirectManipulationManager, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&manager_));
  if (SUCCEEDED(hr)) hr = manager_->GetUpdateManager(IID_PPV_ARGS(&updates_));
  const auto handler = Make<Handler>();
  if (!handler) hr = E_OUTOFMEMORY;
  if (FAILED(hr)) return failed("CreateManager", hr);
  handler->owner = this;
  std::size_t count = 0;
  for (auto *widget : {surface_.data(), source_.data(), pin_.data()}) {
    // Never force an alien Qt widget to acquire a native handle.
    const auto hwnd = reinterpret_cast<HWND>(widget->internalWinId());
    if (!hwnd) continue;
    hr = configure(views_[count++], hwnd, *handler.Get());
    if (FAILED(hr)) return failed("ConfigureViewport", hr);
  }
  hr = updates_->Update(nullptr);
  if (FAILED(hr)) failed("Update", hr);
}

void WindowsPinnedGestures::unbind() {
  ++generation_;
  timer_.stop();
  const bool needs_end = std::exchange(active_, nullptr) && !resetting_;
  resetting_ = false;
  for (auto &item : views_) {
    if (item.registered) item.view->RemoveEventHandler(item.cookie);
    if (item.view) item.view->Abandon();
    if (item.hwnd) manager_->Deactivate(item.hwnd);
    item = {};
  }
  updates_.Reset();
  manager_.Reset();
  if (needs_end) finish();
}

void WindowsPinnedGestures::failed(const char *operation, HRESULT code) {
  // Recreate a failed active viewport once. An initialization failure leaves
  // ordinary input in place until a later surface/geometry change.
  if (active_) schedule_bind();
  record_diagnostic_failure(diagnostics_.get(), "pin.gestures",
      {ErrorCode::presenter_failed, "WindowsPinnedGestures", Retryability::after_recreate,
       {{"api", operation}, {"nativeCode", std::to_string(code)}}});
  unbind();
}

bool WindowsPinnedGestures::eventFilter(QObject *object, QEvent *event) {
  if (object != pin_ && object != source_ && object != surface_) return false;
  const auto type = event->type();
  if (type == QEvent::Show || type == QEvent::WinIdChange ||
      type == QEvent::DevicePixelRatioChange || type == QEvent::Resize || type == QEvent::Hide) {
    if (type != QEvent::Hide) schedule_bind();
    if (type != QEvent::Show) unbind();
  } else if (active_ && (type == QEvent::WindowDeactivate || type == QEvent::Close ||
             type == QEvent::TouchBegin || type == QEvent::UngrabMouse ||
             (type == QEvent::MouseButtonPress &&
              static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton &&
              static_cast<QMouseEvent *>(event)->source() == Qt::MouseEventNotSynthesized))) {
    schedule_bind();
    unbind();
  }
  return false;
}

WindowsPinnedGestures::Viewport *WindowsPinnedGestures::hit(HWND hwnd, POINTER_INPUT_TYPE type,
                                                          POINT screen, QPointF &anchor) {
  if (type != PT_TOUCHPAD || !pin_ || !source_ || !surface_ || !surface_->isVisible() ||
      QWidget::mouseGrabber() || QApplication::mouseButtons().testFlag(Qt::LeftButton)) return nullptr;
  for (auto &item : views_) {
    if (!hwnd || hwnd != item.hwnd) continue;
    if (!ScreenToClient(reinterpret_cast<HWND>(source_->effectiveWinId()), &screen)) return nullptr;
    anchor = QPointF(screen.x, screen.y) / source_->devicePixelRatioF();
    // Native siblings such as the toolbar overlap the image. A hit delivered
    // to the top level is not sufficient evidence that the image was hit.
    auto *child = pin_->childAt(source_->mapTo(pin_, anchor));
    return (child == source_ || child == surface_) ? &item : nullptr;
  }
  return nullptr;
}

bool WindowsPinnedGestures::nativeEventFilter(const QByteArray &type, void *message, qintptr *) {
  if (type != "windows_generic_MSG") return false;
  auto *msg = static_cast<MSG *>(message);
  if (msg->message != DM_POINTERHITTEST || !manager_ ||
      std::none_of(views_.begin(), views_.end(),
                   [msg](const auto &item) { return item.hwnd == msg->hwnd; })) return false;
  const auto id = GET_POINTERID_WPARAM(msg->wParam);
  POINTER_INPUT_TYPE device{};
  POINT screen{};
  QPointF anchor;
  if (!locate_pointer_(id, device, screen)) return false;
  auto *item = hit(msg->hwnd, device, screen, anchor);
  if (!item || resetting_ || (active_ && active_ != item)) return false;
  // Associating this contact lets Windows consume only the recognized
  // manipulation. Keep normal Qt processing for every window message.
  const auto view = item->view;
  const QPointer<WindowsPinnedGestures> self(this);
  if (SUCCEEDED(set_contact_(*view.Get(), id)) && self && view == item->view) contact(*item, anchor);
  return false;
}

void WindowsPinnedGestures::contact(Viewport &item, QPointF anchor) {
  ended_ = false;
  next_anchor_ = anchor;
  if (!active_) {
    active_ = &item;
    scale_ = 1.;
    translation_ = {};
    if (!begin(anchor)) return;
  }
  last_update_.start();
  timer_.start();
  pump();
}

void WindowsPinnedGestures::interaction(IDirectManipulationViewport *view,
                                         DIRECTMANIPULATION_INTERACTION_TYPE type) {
  if (!active_ || active_->view.Get() != view || resetting_) return;
  if (type == DIRECTMANIPULATION_INTERACTION_BEGIN) {
    ended_ = false;
    timer_.start();
  } else if (type == DIRECTMANIPULATION_INTERACTION_END) {
    ended_ = true;
  }
}

void WindowsPinnedGestures::pump() {
  if (!active_ || !updates_) return timer_.stop();
  // A rejected sequence or a lost terminal callback must not poll forever.
  if (last_update_.hasExpired(resetting_ ? 500 : 5000)) {
    schedule_bind();
    unbind();
    return;
  }
  const QPointer<WindowsPinnedGestures> self(this);
  const auto updates = updates_;
  const auto hr = updates->Update(nullptr);
  if (!self || updates != updates_) return;
  if (FAILED(hr)) return failed("Update", hr);
  if (active_ && ended_ && !resetting_) {
    // A contact without motion may never enter RUNNING or generate a
    // transition to READY. Drain its final update before ending the stream.
    ended_ = false;
    DIRECTMANIPULATION_STATUS state{};
    const auto view = active_->view;
    const auto result = view->GetStatus(&state);
    if (FAILED(result)) return failed("GetStatus", result);
    if (state == DIRECTMANIPULATION_READY || state == DIRECTMANIPULATION_ENABLED)
      status(view.Get(), DIRECTMANIPULATION_READY);
  }
}

void WindowsPinnedGestures::status(IDirectManipulationViewport *view, DIRECTMANIPULATION_STATUS state) {
  if (!active_ || active_->view.Get() != view) return;
  last_update_.restart();
  if (state == DIRECTMANIPULATION_DISABLED || state == DIRECTMANIPULATION_SUSPENDED) {
    schedule_bind();
    unbind();
  } else if (state == DIRECTMANIPULATION_READY) {
    if (!resetting_) {
      resetting_ = true;
      if (!finish()) return;
      if (scale_ != 1. || !translation_.isNull()) {
        // Returning the system viewport to identity produces its own
        // RUNNING/update/READY sequence. Never apply that inverse to the pin.
        const auto bounds = active_->bounds;
        const auto hr = view->ZoomToRect(0, 0, float(bounds.right), float(bounds.bottom), FALSE);
        if (FAILED(hr)) failed("ZoomToRect", hr);
        return;
      }
    }
    timer_.stop();
    active_ = nullptr;
    resetting_ = false;
  } else if (!resetting_ && state == DIRECTMANIPULATION_INERTIA && !coasting_) {
    coasting_ = true;
    if (gesture(Qt::EndNativeGesture)) scroll(Qt::ScrollMomentum);
  } else if (!resetting_ && state == DIRECTMANIPULATION_RUNNING && coasting_) {
    // Preserve the current absolute matrix across a fling takeover.
    if (finish()) begin(next_anchor_);
  }
}

bool WindowsPinnedGestures::begin(QPointF anchor) {
  ++generation_;
  anchor_ = anchor;
  dpr_ = source_->devicePixelRatioF();
  coasting_ = false;
  displacement_ = {};
  sent_ = {};
  return gesture(Qt::BeginNativeGesture) && scroll(Qt::ScrollBegin);
}

bool WindowsPinnedGestures::finish() {
  return (coasting_ || gesture(Qt::EndNativeGesture)) && scroll(Qt::ScrollEnd);
}

void WindowsPinnedGestures::sample(IDirectManipulationViewport *view, double scale, QPointF offset,
                                   std::optional<QPointF> pivot) {
  if (!active_ || active_->view.Get() != view || resetting_) return;
  const auto factor = scale / scale_;
  if (!std::isfinite(factor) || factor <= 0. || !std::isfinite(offset.x()) ||
      !std::isfinite(offset.y())) return failed("GetContentTransform", E_INVALIDARG);
  // A duplicate can arrive just before the shared pinch threshold. It must
  // neither commit a pending fractional pan nor keep a stale timer alive.
  if (scale == scale_ && offset == translation_) return;
  last_update_.restart();
  // Compare both matrices at the same content point, falling back to the
  // original cursor when the system has no center point to report.
  const auto center = pivot.value_or((anchor_ * dpr_ - translation_) / scale_);
  displacement_ += (offset - translation_ + center * (scale - scale_)) / dpr_;
  translation_ = offset;
  scale_ = scale;
  if (!coasting_ && (factor != 1. || scale != 1.)) {
    if (factor != 1. && !gesture(Qt::ZoomNativeGesture, factor - 1.)) return;
    // Hold mixed subpixel movement until a full logical pixel accumulates.
    // Preserve that distance even while the finger spacing is fluctuating.
    if (sent_.isNull() && std::abs(displacement_.x()) < 1. && std::abs(displacement_.y()) < 1.)
      return;
  }
  // Round cumulative positions. Rounding a signed residual of exactly half
  // a pixel can alternate directions on duplicate or single-axis samples.
  const auto current = displacement_.toPoint();
  const auto delta = current - sent_;
  if (delta.isNull()) return;
  sent_ = current;
  scroll(coasting_ ? Qt::ScrollMomentum : Qt::ScrollUpdate, delta);
}

bool WindowsPinnedGestures::gesture(Qt::NativeGestureType type, double value) {
  if (!source_ || !pin_) return false;
  QNativeGestureEvent event(type, QPointingDevice::primaryPointingDevice(), 2, anchor_,
      source_->mapTo(pin_, anchor_), source_->mapToGlobal(anchor_), value, {});
  return deliver(event);
}

bool WindowsPinnedGestures::scroll(Qt::ScrollPhase phase, QPoint delta) {
  if (!source_) return false;
  QWheelEvent event(anchor_, source_->mapToGlobal(anchor_), delta, {}, Qt::NoButton,
                    Qt::NoModifier, phase, false, Qt::MouseEventSynthesizedBySystem);
  return deliver(event);
}

bool WindowsPinnedGestures::deliver(QInputEvent &event) {
  // A synchronous Qt handler can close, hide or replace the pin while it
  // consumes the first of two events. Do not resume the retired stream.
  const QPointer<WindowsPinnedGestures> self(this);
  const auto generation = generation_;
  event.setTimestamp(GetTickCount64());
  QCoreApplication::sendEvent(source_, &event);
  return self && generation == self->generation_;
}

} // namespace hdrshot

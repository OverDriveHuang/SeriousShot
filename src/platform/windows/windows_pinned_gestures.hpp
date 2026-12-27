#pragma once

#include <QAbstractNativeEventFilter>
#include <QElapsedTimer>
#include <QInputEvent>
#include <QPointer>
#include <QTimer>
#include <QWidget>
#include <windows.h>
#include <directmanipulation.h>
#include <wrl/client.h>
#include <array>
#include <functional>
#include <memory>
#include <optional>

namespace hdrshot {
class DiagnosticsPort;
class PinnedScreenshotWindow;

// Each pin owns its input viewports. Direct Manipulation supplies cumulative
// physical transforms. The shared pin decides intent, bounds and rebound.
class WindowsPinnedGestures final : public QObject, public QAbstractNativeEventFilter {
 public:
  explicit WindowsPinnedGestures(PinnedScreenshotWindow &, std::shared_ptr<DiagnosticsPort>);
  ~WindowsPinnedGestures() override;

 private:
  friend struct WindowsPinnedGestureTestAccess;
  struct Handler;
  struct Viewport {
    HWND hwnd{};
    Microsoft::WRL::ComPtr<IDirectManipulationViewport> view;
    RECT bounds{};
    DWORD cookie{};
    bool registered{};
  };
  bool nativeEventFilter(const QByteArray &, void *, qintptr *) override;
  bool eventFilter(QObject *, QEvent *) override;
  void schedule_bind();
  void bind();
  HRESULT configure(Viewport &, HWND, Handler &);
  void unbind();
  void pump();
  void failed(const char *, HRESULT);
  Viewport *hit(HWND, POINTER_INPUT_TYPE, POINT, QPointF &);
  void contact(Viewport &, QPointF);
  void interaction(IDirectManipulationViewport *, DIRECTMANIPULATION_INTERACTION_TYPE);
  void status(IDirectManipulationViewport *, DIRECTMANIPULATION_STATUS);
  void sample(IDirectManipulationViewport *, double, QPointF, std::optional<QPointF> pivot = {});
  bool begin(QPointF);
  bool finish();
  bool gesture(Qt::NativeGestureType, double value = 0.);
  bool scroll(Qt::ScrollPhase, QPoint delta = {});
  bool deliver(QInputEvent &);

  QPointer<QWidget> pin_, source_, surface_;
  std::shared_ptr<DiagnosticsPort> diagnostics_;
  std::function<bool(UINT32, POINTER_INPUT_TYPE &, POINT &)> locate_pointer_;
  std::function<HRESULT(IDirectManipulationViewport &, UINT32)> set_contact_;
  Microsoft::WRL::ComPtr<IDirectManipulationManager> manager_;
  Microsoft::WRL::ComPtr<IDirectManipulationUpdateManager> updates_;
  std::array<Viewport, 3> views_{};
  Viewport *active_{};
  QTimer timer_;
  QElapsedTimer last_update_;
  quint64 generation_{};
  bool bind_pending_{}, resetting_{}, coasting_{}, ended_{};
  QPointF anchor_, next_anchor_, translation_, displacement_;
  QPoint sent_;
  double scale_{1.}, dpr_{1.};
};
} // namespace hdrshot

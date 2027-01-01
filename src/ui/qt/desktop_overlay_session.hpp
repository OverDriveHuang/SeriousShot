#pragma once
#include "application/input_mapper.hpp"
#include "domain/geometry/desktop_layout.hpp"
#include "domain/geometry/selection_model.hpp"
#include <QPointer>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QMouseEvent>
#include <memory>

class QAbstractButton;
class QWidget;

namespace hdrshot {
class QtOverlayHost;
class OverlayEditorWidget;
class DiagnosticsPort;
struct AnnotationRenderPlan;

// One controller per freeze, with non-owning references to the native windows.
// A gesture remains captured by its originating window until the final release.
class DesktopOverlaySession final : public QObject {
 public:
  // Failure leaves every host on its original single-display path.
  static bool attach(const std::vector<QtOverlayHost*>& hosts,
                     DiagnosticsPort* diagnostics=nullptr, SessionId session_id={}, OperationId operation={});
  std::shared_ptr<const SelectionPlan> current() const { return plan_; }
  bool present(QtOverlayHost&);
  void present_without_clean_content(QtOverlayHost&);
  void ungrab(QtOverlayHost&,QWidget* target);
  bool filter_left_button(QtOverlayHost&,QWidget*,const QMouseEvent&);
  void refresh_hover_cursor(const QKeyEvent& key);
  bool selecting() const {return pressed_!=nullptr;}
  OverlayEditorWidget* owner_editor() const;
  void interrupt();
  bool navigate(QtOverlayHost&,bool back);
  bool virtual_canvas() const { return virtual_; }
  bool available(const QtOverlayHost&) const;
  static bool preflight(QtOverlayHost&,struct ExportSnapshot&,UiCommand);
 private:
  bool eventFilter(QObject*,QEvent*) override;
  QtOverlayHost* host(DisplayId) const;
  DesktopPoint position(const QtOverlayHost&,QPointF) const;
  QRectF viewport(const QtOverlayHost&,const SelectionPlan&) const;
  bool assign(SelectionPlan,DisplayId,const std::vector<ObjectId>& preserved={});
  void draw(QtOverlayHost&,const SelectionPlan*,bool preview);
  void request_clean_preview(QtOverlayHost&,const std::shared_ptr<const AnnotationRenderPlan>&,
                             bool allow_retry);
  void preview(const SelectionPlan*);
  void finish_gesture();
  bool gesture(QtOverlayHost&,QMouseEvent&);
  std::vector<QPointer<QtOverlayHost>> hosts_;
  DesktopLayout layout_;
  std::shared_ptr<const SelectionPlan> plan_,drag_base_,highlight_;
  std::shared_ptr<const AnnotationRenderPlan> preview_input_;
  PixelRect required_{};
  QPointer<QtOverlayHost> owner_,pressed_,left_button_host_;
  QPointer<QtOverlayHost> hover_host_;
  QPointF hover_point_;
  QPointer<QAbstractButton> pressed_button_;
  bool cancelled_button_{};
  bool consume_double_click_{};
  DesktopPoint anchor_{};
  std::optional<PixelRect> candidate_;
  std::optional<SelectionAdjustment> adjustment_;
  bool manual_{},virtual_{},updating_{},forwarding_{};
  SelectionRevision revision_{};
  std::vector<ObjectId> drag_visible_;
};
} // namespace hdrshot

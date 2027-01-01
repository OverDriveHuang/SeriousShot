#include "ui/qt/desktop_overlay_session.hpp"
#include "ui/qt/qt_overlay_host.hpp"
#include "application/desktop_annotations.hpp"
#include "ui/qt/export_preflight.hpp"

#include <QAbstractButton>
#include <QFrame>
#include <QLineEdit>
#include <QScopedValueRollback>
#include <QToolButton>
#include <cmath>
#include <limits>
#include <utility>

namespace hdrshot {
namespace {
bool contains_point(const SelectionPiece* piece, DesktopPoint point) {
  if (!piece) return false;
  const auto& rect=piece->bounds;
  return point.x>=rect.x && point.y>=rect.y &&
         point.x<rect.x+rect.width && point.y<rect.y+rect.height;
}
} // namespace

bool DesktopOverlaySession::preflight(QtOverlayHost& h, ExportSnapshot& snapshot,
                                      UiCommand command) {
  const auto message = export_preflight_error(snapshot, command, h.diagnostics_.get(),
                                               "overlay.export_preflight");
  if (!message) return true;
  h.editor_->show_status(*message,true);
  return false;
}

bool DesktopOverlaySession::attach(const std::vector<QtOverlayHost*>& hosts,
                                   DiagnosticsPort* diagnostics, SessionId session_id, OperationId operation) {
  const auto reject=[&](const Error& error) {
    record_diagnostic_stage(diagnostics,session_id,operation,"overlay.desktop_attach",
                            "validate","failure",{},&error);
    if (!hosts.empty()) record_diagnostic_stage(diagnostics,session_id,operation,
        "overlay","desktop_fallback","single_display");
    return false;
  };
  const auto invalid=[&](const char* reason) {
    return reject({ErrorCode::invalid_input,"DesktopOverlaySession",Retryability::after_recreate,
                   {{"reason",reason}}});
  };
  if (hosts.empty() || !hosts.front() || !hosts.front()->frozen_desktop_) return invalid("missing_desktop");
  auto layout=DesktopLayout::from(*hosts.front()->frozen_desktop_);
  if (!layout) return reject(layout.error());
  if (layout.value().displays.size()!=hosts.size()) return invalid("display_host_count");
  auto session=std::make_shared<DesktopOverlaySession>();
  session->layout_=std::move(layout.value());
  for (auto* h:hosts) {
    if (!h || !h->editor_ || h->frozen_desktop_!=hosts.front()->frozen_desktop_ ||
        !session->layout_.find(h->target_display_id_) || session->host(h->target_display_id_))
      return invalid("display_host_mismatch");
    session->hosts_.push_back(h);
  }
  for (auto* h:hosts) {
    h->desktop_=session;
    h->editor_->native_pixel_desktop_=session->layout_.desktop_origin_in_pixels;
    h->editor_->desktop_selecting_ = [weak = std::weak_ptr<DesktopOverlaySession>(session)] {
      const auto current = weak.lock();
      return current && current->selecting();
    };
    h->editor_->desktop_distance_ =
        [weak = std::weak_ptr<DesktopOverlaySession>(session), h](QPointF a, QPointF b) {
          const auto current = weak.lock();
          if (!current) return QLineF(a, b).length();
          return current->layout_.distance_dip(current->position(*h, a), current->position(*h, b));
        };
    h->editor_->installEventFilter(session.get());
    // No toolbar until a gesture or a history request establishes a selection.
    h->editor_->passive_view_=true;
    h->editor_->layout_controls();
  }
  return true;
}

QtOverlayHost* DesktopOverlaySession::host(DisplayId id) const {
  for (const auto& h:hosts_) if (h && h->target_display_id_==id) return h.data();
  return nullptr;
}

OverlayEditorWidget* DesktopOverlaySession::owner_editor() const {
  return owner_ ? owner_->editor_ : nullptr;
}

bool DesktopOverlaySession::available(const QtOverlayHost& h) const {
  return h.capture_active_ && !h.system_dialog_active_ && !h.exporting_ &&
      (!owner_ || (!owner_->exporting_ && !owner_->system_dialog_active_)) &&
      (!h.interaction_allowed_ || h.interaction_allowed_(h.target_display_id_));
}

DesktopPoint DesktopOverlaySession::position(const QtOverlayHost& h,QPointF p) const {
  const auto& display=*layout_.find(h.target_display_id_);
  // The grabbing window continues to receive unbounded client coordinates.
  // On Windows multiply the original window DIP by its own DPR exactly once.
  if (layout_.desktop_origin_in_pixels) {
    const auto local=OverlayEditorWidget::native_window_pixels(p,display.ui_scale);
    return display.to_desktop({local.x,local.y});
  }
  return {display.bounds.x+p.x(),display.bounds.y+p.y()};
}

QRectF DesktopOverlaySession::viewport(const QtOverlayHost& h,const SelectionPlan& p) const {
  const auto& display=*layout_.find(h.target_display_id_);
  const auto& b=p.bounds;
  const auto factor=layout_.desktop_origin_in_pixels ? display.ui_scale : 1.;
  return {(b.x-display.bounds.x)/factor,(b.y-display.bounds.y)/factor,
          p.size_px.width/p.scale/factor,p.size_px.height/p.scale/factor};
}

void DesktopOverlaySession::draw(QtOverlayHost& h,const SelectionPlan* plan,bool previewing) {
  auto& e=*h.editor_;
  const auto* piece=plan ? plan->find(h.target_display_id_) : nullptr;
  const auto rect=piece ? piece->source_px : PixelRect{};
  const auto revision=plan ? plan->revision : revision_;
  OverlayStyle style;
  if (piece && (plan->pieces.size()>1 || virtual_)) {
    style.selection_border_width_px=0;
    e.desktop_outline_=viewport(h,*plan);
  } else e.desktop_outline_.reset();
  e.update();
  if (!h.capture_active_ || !h.presenter_) return;
  PreviewHighlight highlight{previewing && piece ? PreviewHighlightKind::manual_drag
                                                : PreviewHighlightKind::none,
                             previewing ? rect : PixelRect{},revision};
  if (previewing && !plan && pressed_==&h && !manual_ && candidate_)
    highlight={PreviewHighlightKind::window_candidate,*candidate_,revision};
  h.publish_preview({h.session_id_,h.frozen_desktop_,
      {revision,previewing ? PixelRect{} : rect},{},style,h.frozen_desktop_->display_generation,
      highlight,piece && !previewing ? h.clean_content_ : nullptr,
      h.magnifier_card_ ? MagnifierPreview{} : h.magnifier_});
}

void DesktopOverlaySession::preview(const SelectionPlan* proposal) {
  highlight_=proposal ? std::make_shared<SelectionPlan>(*proposal) : nullptr;
  for (const auto& h:hosts_) if (h) draw(*h,proposal,true);
}

void DesktopOverlaySession::present_without_clean_content(QtOverlayHost& h) {
  if (!plan_ || !plan_->find(h.target_display_id_)) return;
  // Keep the frozen image and the current crop in the native underlay.
  // Until composition recovers the editor can paint the same coverage itself.
  h.clean_content_.reset();
  h.clean_ready_plan_.reset();
  h.editor_->set_preview_fallback(true);
  draw(h,plan_.get(),false);
}

void DesktopOverlaySession::request_clean_preview(
    QtOverlayHost& h,const std::shared_ptr<const AnnotationRenderPlan>& local,bool allow_retry) {
  const auto owner=owner_;
  const auto epoch=owner->editor_->annotation_preview_epoch();
  const auto revision=owner->annotation_document_.revision;
  const bool transient=bool(owner->editor_->transient_annotation_render_plan_);
  if (!transient) h.clean_publication_floor_=h.clean_requested_;
  const auto ticket=++h.clean_requested_;
  const auto source=h.frozen_desktop_;
  h.async_clean_cache_->preview(source,h.target_display_id_,local,
      [guard=QPointer<QtOverlayHost>(&h),capture=plan_,owner,epoch,revision,transient,
       ticket,source,local,allow_retry](auto result) {
        // An in-flight drag can outpace every composition. Within that gesture
        // publish forward progress, but never cross a release, restart or undo.
        const auto current=[&] {
          if (!guard || !guard->capture_active_ || guard->frozen_desktop_!=source ||
              !owner || !owner->capture_active_ || owner->annotation_document_.revision!=revision ||
              !guard->desktop_ || guard->desktop_->owner_!=owner || guard->desktop_->plan_!=capture)
            return false;
          if (!transient) return ticket==guard->clean_requested_;
          return owner->editor_->annotation_preview_epoch()==epoch &&
                 owner->editor_->transient_annotation_render_plan_!=nullptr;
        };
        if (!current() || ticket<=guard->clean_publication_floor_) return;
        if (!result && result.error().code==ErrorCode::operation_cancelled) return;
        guard->clean_publication_floor_=ticket;
        if (!result) {
          if (ticket!=guard->clean_requested_) return;
          // Showing a label on a passive window can deactivate the drawing
          // window and interrupt its gesture.
          owner->editor_->show_status(qtTrId("capture.export.annotation_failed"),true);
          record_diagnostic_failure(guard->diagnostics_.get(),"overlay.clean_content",result.error());
          guard->desktop_->present_without_clean_content(*guard);
          // Reuse only this display's projection. Publishing the fallback can
          // itself cause a newer request, so check the ticket again.
          if (allow_retry && current() && ticket==guard->clean_requested_)
            guard->desktop_->request_clean_preview(*guard,local,false);
          return;
        }
        guard->editor_->set_preview_fallback(false);
        guard->clean_content_=std::move(result.value());
        guard->desktop_->draw(*guard,capture.get(),false);
      });
}

bool DesktopOverlaySession::present(QtOverlayHost& sender) {
  if (updating_) return true;
  // The desktop owns the initial drag even before its first move and when
  // the rectangle collapses to a line. Neither state resumes window hover.
  if (pressed_ && !plan_) {
    draw(sender,highlight_.get(),true);
    return true;
  }
  if (!plan_) return false;
  if (&sender!=owner_) {
    draw(sender,plan_.get(),false);
    return true;
  }
  if (!virtual_) return false;
  const auto input=sender.annotation_render_plan_;
  const bool changed=preview_input_!=input;
  preview_input_=input;
  for (const auto& h:hosts_) if (h) {
    if (h!=owner_) {
      h->editor_->annotation_render_plan_=h->editor_->canvas_clip_ ? sender.annotation_render_plan_ : nullptr;
      h->editor_->transient_annotation_render_plan_.reset();
      h->editor_->update();
    }
    if (changed && h->editor_->clean_content_presented_) {
      const auto local=input ? desktop_preview_coverage(
          *plan_,*layout_.find(h->target_display_id_),*input) : nullptr;
      if (!local) {
        h->clean_publication_floor_=++h->clean_requested_;
        h->clean_content_.reset();
        h->editor_->set_preview_fallback(false);
      } else if (h->async_clean_cache_) {
        request_clean_preview(*h,local,true);
      } else if (h->clean_cache_) {
        auto result=h->clean_cache_->get(h->frozen_desktop_,h->target_display_id_,local);
        if (result) {
          h->editor_->set_preview_fallback(false);
          h->clean_content_=std::move(result.value());
        } else {
          h->editor_->show_status(qtTrId("capture.export.annotation_failed"),true);
          present_without_clean_content(*h);
          continue;
        }
      }
    }
    draw(*h,plan_.get(),false);
  }
  return true;
}

bool DesktopOverlaySession::assign(SelectionPlan proposed,DisplayId preferred,
                                   const std::vector<ObjectId>& preserved) {
  if (owner_editor() && owner_editor()->annotation_gesture_active()) return false;
  if (proposed.pieces.empty()) return false;
  if (!proposed.find(preferred)) preferred=proposed.pieces.front().display_id;
  auto* next=host(preferred);
  if (!next || !next->editor_) return false;
  const auto& display=*layout_.find(preferred);
  const auto& piece=*proposed.find(preferred);
  const auto start=display.to_local({proposed.bounds.x,proposed.bounds.y});
  const bool spanning=proposed.pieces.size()!=1 || piece.destination_px!=proposed.canvas() ||
      piece.source_px.width!=proposed.size_px.width || piece.source_px.height!=proposed.size_px.height ||
      std::abs(start.x-piece.source_px.x)>1e-6 || std::abs(start.y-piece.source_px.y)>1e-6;
  const auto rect=spanning ? proposed.canvas() : piece.source_px;
  auto grid=spanning ? AnnotationGrid{proposed.bounds.x,proposed.bounds.y,proposed.scale,rect}
                           : AnnotationGrid{display.bounds.x,display.bounds.y,display.scale_x,rect};
  const double scale=layout_.desktop_origin_in_pixels ? display.ui_scale : proposed.scale;
  auto& dest=*next->editor_;
  auto& source=owner_ ? *owner_->editor_ : dest;
  auto document=source.document_;
  std::vector<PixelRect> mask;
  for (const auto& tile:proposed.pieces)
    mask.push_back(spanning ? tile.destination_px : tile.source_px);
  grid.allowed=mask;
  if (!plan_) {
    if (!document.set_grid(grid,{})) return false;
  } else if (*plan_!=proposed &&
             !project_desktop_annotations(document,grid,rect,std::move(mask),scale,
                                           next->text_rasterizer_.get(),preserved)) {
    source.show_status(qtTrId("capture.export.annotation_failed"),true);
    return false;
  }
  const auto& objects=document.snapshot().objects;
  for (const auto id:preserved)
    if (std::none_of(objects.begin(),objects.end(),[&](const auto& o){return o.id==id;}))
      return false;
  auto rendered=AnnotationRenderPlanner::build(document.snapshot(),rect,scale,next->text_rasterizer_.get(),
                                               &dest.annotation_coverage_cache_);
  if (!rendered) {
    source.show_status(qtTrId("capture.export.annotation_failed"),true);
    return false;
  }
  auto render=std::make_shared<AnnotationRenderPlan>(std::move(rendered.value()));
  const auto selection=SelectionSnapshot{proposed.revision,rect};
  {
    QScopedValueRollback<bool> change(updating_,true);
    if (&source!=&dest) {
      dest.next_object_id_=source.next_object_id_;
      dest.tool_=source.tool_;
      dest.color_srgb_rgb_=source.color_srgb_rgb_;
      dest.line_width_dip_=source.line_width_dip_;
      dest.font_size_dip_=source.font_size_dip_;
      dest.brush_diameter_dip_=source.brush_diameter_dip_;
      for (std::size_t i=0;i<std::size(dest.tool_buttons_);++i)
        dest.tool_buttons_[i]->setChecked(source.tool_buttons_[i]->isChecked());
      source.document_=AnnotationDocument::empty();
    }
    dest.document_=std::move(document);
    owner_=next;
    virtual_=spanning;
    preview_input_.reset();
    revision_=std::max(revision_,proposed.revision);
    plan_=std::make_shared<SelectionPlan>(std::move(proposed));
    highlight_.reset();
    for (const auto& h:hosts_) if (h) {
      auto& e=*h->editor_;
      e.reset_annotation_clicks();
      if (!pressed_) h->hide_magnifier();
      h->clean_content_.reset();
      h->clean_ready_plan_.reset();
      h->clean_pending_plan_.reset();
      e.set_preview_fallback(false);
      e.window_selection_.reset();
      e.passive_view_=h!=owner_;
      e.selection_=selection;
      e.desktop_outline_.reset();
      e.capture_size_px_=spanning ? plan_->size_px : display.size_px;
      e.point_pixel_scale_=layout_.desktop_origin_in_pixels
          ? layout_.find(h->target_display_id_)->ui_scale : scale;
      e.fixed_stroke_scale_=layout_.desktop_origin_in_pixels ? display.ui_scale : 0;
      e.viewport_=spanning ? viewport(*h,*plan_) : QRectF{};
      e.canvas_clip_.reset();
      if (const auto* tile=plan_->find(h->target_display_id_);spanning && tile)
        e.canvas_clip_=tile->destination_px;
      e.decoration_owner_=e.passive_view_ && e.canvas_clip_ ? &dest : nullptr;
      e.painted_plan_.reset();
      e.annotation_render_plan_= h==owner_ || e.canvas_clip_ ? render : nullptr;
      e.transient_annotation_render_plan_.reset();
      e.clean_content_presented_=h->async_clean_cache_ || h->clean_cache_;
      ++e.annotation_preview_epoch_;
      e.update_property_controls();
      e.layout_controls();
      e.update_pointer_cursor(e.mapFromGlobal(QCursor::pos()));
      e.update();
      h->selection_=selection;
      h->annotation_document_=e.annotations();
      h->annotation_render_plan_=e.annotation_render_plan_;
      h->initial_highlight_={};
    }
  }
  for (const auto& h:hosts_) if (h && h!=owner_) draw(*h,plan_.get(),false);
  next->present();
  return true;
}

bool DesktopOverlaySession::navigate(QtOverlayHost& h,bool back) {
  if (!available(h) || pressed_ || !h.history_navigation_) return false;
  return h.history_navigation_->navigate(back,layout_,plan_.get(),[&](SelectionPlan plan) {
    auto preferred=h.target_display_id_;
    return assign(std::move(plan),preferred);
  });
}

void DesktopOverlaySession::finish_gesture() {
  auto h=pressed_;
  pressed_.clear();
  h->editor_->selection_adjustment_.reset();
  h->editor_->dragging_selection_=false;
  if (!adjustment_ && h->initial_gesture_changed_)
    (void)h->initial_gesture_changed_(h->target_display_id_,false);
  adjustment_.reset();
  candidate_.reset();
  drag_base_.reset();
  drag_visible_.clear();
  highlight_.reset();
  // A resize may have moved the magnifier and the last valid selection to
  // another host. Invalidate its samples and deferred input even on a no-op
  // release. Initial selection will publish its final state below.
  QScopedValueRollback<bool> change(updating_,!plan_);
  for (const auto& sibling:hosts_) if (sibling) {
    if (!plan_) {
      if (auto& window=sibling->editor_->window_selection_) window->cancel();
      sibling->initial_highlight_={};
    }
    sibling->hide_magnifier();
  }
}

void DesktopOverlaySession::interrupt() {
  consume_double_click_ = false;
  hover_host_.clear();
  if (auto* editor = owner_editor()) {
    if (editor->annotation_gesture_active()) editor->interrupt_pointer_gesture();
    else editor->reset_annotation_clicks();
  }
  // Qt may still deliver a release after losing the grab. Disarm the actual
  // child even when the cancellation was reported on its host or editor.
  if (pressed_button_) {
    pressed_button_->setDown(false);
    cancelled_button_=true;
  }
  pressed_button_.clear();
  left_button_host_.clear();
  if (!pressed_) return;
  finish_gesture();
  if (plan_ && owner_) owner_->present();
  else preview(nullptr);
}

void DesktopOverlaySession::refresh_hover_cursor(const QKeyEvent& key) {
  // The keyboard can remain on the active display when the pointer crosses
  // a seam. Reuse the passive canvas hit without moving focus or ownership.
  if (!hover_host_ || !owner_ || hover_host_ == owner_ || !plan_ || pressed_ ||
      left_button_host_ || !hover_host_->capture_active_ || !hover_host_->editor_) return;
  auto* owner = owner_editor();
  if (!owner || owner->editing_text() || owner->annotation_gesture_active()) return;
  if (!contains_point(plan_->find(hover_host_->target_display_id_), position(*hover_host_, hover_point_)))
    return;
  auto* editor = hover_host_->editor_;
  editor->tool_ = owner->tool_;
  editor->refresh_modifier_cursor(key, hover_point_);
}

bool DesktopOverlaySession::gesture(QtOverlayHost& h,QMouseEvent& mouse) {
  auto* editor=h.editor_;
  const auto id=h.target_display_id_;
  const auto p=position(h,mouse.position());
  const auto* hit=layout_.hit(p);
  const auto type=mouse.type();
  if (type == QEvent::MouseMove && !left_button_host_ && !pressed_) {
    hover_host_ = &h;
    hover_point_ = mouse.position();
  } else if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick) {
    hover_host_.clear();
  }
  const bool second = type == QEvent::MouseButtonDblClick;
  auto* owner = owner_editor();
  if (owner && owner->annotation_gesture_active() && owner_ != &h) {
    // Normally Qt sends unbounded local coordinates to the grabbing window.
    // Also handle a backend delivering the event to the neighbouring editor.
    if (type == QEvent::MouseMove ||
        (type == QEvent::MouseButtonRelease && mouse.button() == Qt::LeftButton)) {
      const auto& screen = *layout_.find(owner_->target_display_id_);
      const auto scale = layout_.desktop_origin_in_pixels ? screen.ui_scale : 1.;
      const QPointF local{(p.x - screen.bounds.x) / scale, (p.y - screen.bounds.y) / scale};
      QMouseEvent forwarded(type, local, mouse.globalPosition(), mouse.button(), mouse.buttons(),
                            mouse.modifiers(), mouse.pointingDevice());
      if (type == QEvent::MouseMove) owner->mouseMoveEvent(&forwarded);
      else owner->mouseReleaseEvent(&forwarded);
    }
    if (type != QEvent::MouseButtonPress || mouse.button() != Qt::LeftButton) return true;
    // A fresh press can follow an unreported loss of grab on the old host.
    owner->interrupt_pointer_gesture();
  }
  if (type==QEvent::MouseButtonPress || second) {
    if (mouse.button()!=Qt::LeftButton || pressed_ || !available(h)) return true;
    if (second && std::exchange(consume_double_click_, false)) return true;
    consume_double_click_ = false;
    if (owner && owner->text_editor_) {
      consume_double_click_=true;
      if (owner_==&h) return false;
      owner->reset_annotation_clicks();
      if (!owner->guard_text_composition()) owner->finish_pending_text_edit();
      cancelled_button_=true;
      return true;
    }
    if (second && (!plan_ || !owner || owner->tool_ == EditorTool::select ||
                   owner->tool_ == EditorTool::brush)) {
      return plan_ && (owner_ != &h || !contains_point(plan_->find(id), p));
    }
    if (plan_) {
      const auto* part=plan_->find(id);
      if (!part) {
        if (owner) owner->reset_annotation_clicks();
        return true;
      }
      // A restored piece can cover less than the rectangular canvas on
      // this screen. Never start a hidden object in that excluded area.
      // The event may still belong to the grabbing host across a seam.
      const bool inside=hit && contains_point(plan_->find(hit->display_id),p);
      if (!inside && owner && owner->tool_!=EditorTool::select) {
        owner->reset_annotation_clicks();
        return true;
      }
      if (owner_!=&h && !assign(*plan_,id)) return true;
      editor->last_press_had_selection_=true;
      if (editor->tool_!=EditorTool::select) return !inside;
      // A selected object's rotation band can extend outside the crop.
      if (editor->annotation_adjustment_at(mouse.position())) return false;
      adjustment_=editor->selection_adjustment_at(mouse.position());
      if (!adjustment_) return !inside;
      drag_base_=plan_;
      // Marks revealed temporarily by a wider preview must not pin that edge.
      drag_visible_.clear();
      for (const auto& object:editor->annotations().objects) drag_visible_.push_back(object.id);
      required_=editor->annotation_bounds();
      if (!required_.empty()) {
        required_.x-=editor->selection_.desktop_rect.x;
        required_.y-=editor->selection_.desktop_rect.y;
      }
      editor->selection_adjustment_=adjustment_;
      editor->dragging_selection_=true;
    } else {
      if (h.initial_gesture_changed_ && !h.initial_gesture_changed_(id,true)) return true;
      // Retire only the pre-drag hover requests. A completion (including
      // failure) can arrive after release when the local plan still matches.
      for (const auto& sibling:hosts_) if (sibling) {
        sibling->clean_publication_floor_=sibling->clean_requested_;
        sibling->clean_pending_plan_.reset();
      }
      editor->last_press_had_selection_=false;
      if (editor->window_selection_) {
        editor->window_selection_->press(editor->selection_pointer(mouse.position()));
        const auto first=editor->initial_highlight();
        if (hit && hit->display_id==id && editor->window_selection_->pressed() &&
            first.kind==PreviewHighlightKind::window_candidate && !first.rect.empty())
          candidate_=first.rect;
      }
    }
    pressed_=&h;
    manual_=false;
    anchor_=p;
    if (!plan_) preview(nullptr);
    return true;
  }
  if (!pressed_) {
    if (owner_ && owner_!=&h && type==QEvent::MouseMove) {
      if (contains_point(plan_->find(id),p) || (plan_->find(id) &&
          (owner_->editor_->tool_==EditorTool::select || owner_->editor_->tool_==EditorTool::brush))) {
        editor->tool_=owner_->editor_->tool_;
        editor->brush_diameter_dip_=owner_->editor_->brush_diameter_dip_;
        editor->update_pointer_cursor(mouse.position(), mouse.modifiers());
      } else editor->setCursor(Qt::ArrowCursor);
    }
    if (owner && owner_ == &h && type == QEvent::MouseMove &&
        !owner->annotation_gesture_active() && owner->tool_ != EditorTool::select &&
        owner->tool_ != EditorTool::brush && (!hit || !contains_point(plan_->find(hit->display_id),p))) {
      editor->setCursor(Qt::ArrowCursor);
      return true;
    }
    return owner_ && owner_!=&h;
  }
  const bool release=type==QEvent::MouseButtonRelease;
  if (type!=QEvent::MouseMove && !release) return true;
  if (release && mouse.button()!=Qt::LeftButton) return true;
  // Integrating the Windows pixel path across a seam can put an exact
  // 8-DIP drag a few ULPs below the threshold (e.g. 8 by 6 px at 125%).
  constexpr auto threshold=WindowSelectionGesture::drag_threshold_logical_px;
  const auto tolerance=layout_.desktop_origin_in_pixels
      ? 4 * std::numeric_limits<double>::epsilon() * threshold : 0.;
  if (layout_.distance_dip(anchor_,p)>=threshold-tolerance)
    manual_=true;
  auto* source=pressed_.data();
  const auto origin=source->target_display_id_;
  const auto* start=layout_.find(origin);
  auto* target=hit ? host(hit->display_id) : nullptr;
  if (!release) {
    for (const auto& sibling:hosts_) if (sibling && sibling!=target) sibling->hide_magnifier();
  }
  if (!release && target && target!=source) {
    const auto local=hit->to_local(p);
    target->request_magnifier({local.x/hit->ui_scale,local.y/hit->ui_scale});
  }
  DesktopPoint a=anchor_, b=p;
  bool valid=manual_;
  const auto adjusting=adjustment_.has_value();
  const auto base=drag_base_;  // Release clears the gesture before applying its final position.
  if (adjusting) {
    const auto& bounds=base->bounds;
    a={bounds.x,bounds.y};
    b={bounds.x+bounds.width,bounds.y+bounds.height};
    using A=SelectionAdjustment;
    const auto edge=*adjustment_;
    if (edge==A::west || edge==A::north_west || edge==A::south_west) a.x+=p.x-anchor_.x;
    if (edge==A::east || edge==A::north_east || edge==A::south_east) b.x+=p.x-anchor_.x;
    if (edge==A::north || edge==A::north_east || edge==A::north_west) a.y+=p.y-anchor_.y;
    if (edge==A::south || edge==A::south_east || edge==A::south_west) b.y+=p.y-anchor_.y;
    const double minimum=2./base->scale;
    const auto last=base->to_desktop({double(required_.right()),double(required_.bottom())});
    const auto first=base->to_desktop({double(required_.x),double(required_.y)});
    if (a.x!=bounds.x) a.x=std::min(a.x,required_.empty()?b.x-minimum:std::min(first.x,b.x-minimum));
    if (a.y!=bounds.y) a.y=std::min(a.y,required_.empty()?b.y-minimum:std::min(first.y,b.y-minimum));
    if (b.x!=bounds.x+bounds.width) b.x=std::max(b.x,required_.empty()?a.x+minimum:std::max(last.x,a.x+minimum));
    if (b.y!=bounds.y+bounds.height) b.y=std::max(b.y,required_.empty()?a.y+minimum:std::max(last.y,a.y+minimum));
    // The press may be inside the handle's hit slop. The cursor can still
    // be on-screen when that offset pushes the proposed edge off the desktop.
    auto west=layout_.displays.front().bounds.x, north=layout_.displays.front().bounds.y;
    auto east=west, south=north;
    for (const auto& d:layout_.displays) {
      west=std::min(west,d.bounds.x);
      north=std::min(north,d.bounds.y);
      east=std::max(east,d.bounds.x+d.bounds.width);
      south=std::max(south,d.bounds.y+d.bounds.height);
    }
    a.x=std::max(west,a.x);
    a.y=std::max(north,a.y);
    b.x=std::min(east,b.x);
    b.y=std::min(south,b.y);
    valid=a.x<b.x && a.y<b.y;
  } else if (!manual_ && candidate_) {
    a=start->to_desktop({double(candidate_->x),double(candidate_->y)});
    b=start->to_desktop({double(candidate_->right()),double(candidate_->bottom())});
    valid=true;
  }
  std::vector<ObjectId> released_visible;
  if (release) {
    released_visible.swap(drag_visible_);
    finish_gesture();
  }
  if (valid) {
    const LogicalRect requested{a.x,a.y,b.x-a.x,b.y-a.y};
    if (adjusting && plan_->bounds==requested) return true;
    // Compute the drag from the pressed frame, but never infer the history
    // mask from a frame that may already have been cropped by a previous drag.
    const auto* restored=adjusting && source->history_navigation_
        ? source->history_navigation_->resize_base() : nullptr;
    auto proposal=restored ? layout_.resize(*restored,requested,++revision_) : layout_.select(a,b,++revision_);
    if (proposal) {
      if (!release && !adjusting) preview(&proposal.value());
      else if (assign(std::move(proposal.value()),!adjusting && manual_ && hit ? hit->display_id : origin,
                      release ? released_visible : drag_visible_))
        return true;
      if (!release) return true;
    }
  }
  if (!adjusting) {
    preview(nullptr);
    if (release) source->editor_->refresh_window_candidate(mouse.position());
  }
  return true;
}

void DesktopOverlaySession::ungrab(QtOverlayHost& h, QWidget* target) {
  if (pressed_!=&h && left_button_host_!=&h) return;
  // Qt can report lost capture on the host while the editor owns the
  // stroke. An editor-targeted event already cancels it in QWidget::event.
  auto* editor=h.editor_;
  const bool canvas=editor && target!=editor && !pressed_button_ && !editor->annotation_gesture_active() &&
      (editor->dragging_annotation_ || editor->dragging_annotation_transform_ ||
       editor->brush_active_ || editor->dragging_selection_);
  interrupt();
  if (canvas) editor->interrupt_pointer_gesture();
}

bool DesktopOverlaySession::filter_left_button(QtOverlayHost& h,QWidget* target,const QMouseEvent& event) {
  // A held move can re-arm a QAbstractButton even after setDown(false).
  // The OS may also skip the release entirely. A fresh press always wins.
  if (event.type()==QEvent::MouseMove)
    return cancelled_button_ && event.buttons().testFlag(Qt::LeftButton);
  if (event.type()==QEvent::MouseButtonRelease) {
    pressed_button_.clear();
    left_button_host_.clear();
    return std::exchange(cancelled_button_,false);
  }
  cancelled_button_=false;
  pressed_button_=qobject_cast<QAbstractButton*>(target);
  // A size combo opens a separate popup on press and never receives that
  // release. Popups and text controls already gate shortcuts via focus.
  left_button_host_=(pressed_button_ || target==h.editor_ || target==&h) ? &h : nullptr;
  return false;
}

bool DesktopOverlaySession::eventFilter(QObject* target,QEvent* event) {
  if (updating_ || forwarding_) return false;
  const auto type=event->type();
  if (type == QEvent::Leave && hover_host_ && target == hover_host_->editor_) hover_host_.clear();
  if (type!=QEvent::KeyPress && type!=QEvent::MouseMove &&
      type!=QEvent::MouseButtonPress && type!=QEvent::MouseButtonRelease &&
      type!=QEvent::MouseButtonDblClick) return false;
  for (const auto& h:hosts_) if (h && h->editor_==target && h->capture_active_) {
    if (type==QEvent::KeyPress) {
      auto& key=*static_cast<QKeyEvent*>(event);
      if (key.key()!=Qt::Key_Escape) {
        if (pressed_ || h->recovery_->pending() || h->recovery_->swallowing()) return true;
        // Even a press on empty space or an unselected monitor is a gesture.
        // Don't replace the selection or the active tool halfway through it.
        if (left_button_host_ && InputMapper::editor_shortcut(
            QtInputPlatformAdapter::overlay_key(key,FocusContext::overlay))) return true;
      }
      if (owner_ && owner_!=h) {
        QScopedValueRollback<bool> guard(forwarding_,true);
        QApplication::sendEvent(owner_->editor_,event);
        return true;
      }
      return false;
    }
    if (owner_ && (owner_->exporting_ || owner_->system_dialog_active_)) return true;
    return gesture(*h,*static_cast<QMouseEvent*>(event));
  }
  return false;
}
} // namespace hdrshot

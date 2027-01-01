#pragma once

#include <QCoreApplication>
#include "application/capture_session.hpp"
#include "application/magnifier_sampler.hpp"
#include "application/async_clean_content_cache.hpp"
#include "ports/magnifier_card_port.hpp"
#include "ui/qt/capture_magnifier_panel.hpp"
#include "domain/color/capture_edr_boundary.hpp"
#include "application/export_workflow.hpp"
#include "application/overlay_input_recovery.hpp"
#include "application/selection_history.hpp"
#include "ui/qt/overlay_editor_widget.hpp"
#include "ui/qt/desktop_overlay_session.hpp"
#include "ui/qt/qt_overlay_window_port.hpp"
#include <QKeyEvent>
#include <QApplication>
#include <QCursor>
#include <QMouseEvent>
#include <QPointer>
#include <QResizeEvent>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <utility>
namespace hdrshot {
inline void print_overlay_error(const Error& error) {
  std::cerr << to_string(error.code) << '\n';
}
// Shared editor/model/preview/completion wiring. The native port never owns
// selection policy, annotation geometry, output format or export snapshots.
class QtOverlayHost final : public QWidget {
  friend class DesktopOverlaySession;
  std::shared_ptr<DesktopOverlaySession> desktop_;
 public:
  [[nodiscard]] std::shared_ptr<const SelectionPlan> current_desktop_plan() const {
    return desktop_ ? desktop_->current() : nullptr;
  }
  MagnifierSampler::Counters magnifier_counters() const{return magnifier_sampler_.counters();}
  MagnifierPreview magnifier_preview() const{return magnifier_;}
  void set_diagnostics(std::shared_ptr<hdrshot::DiagnosticsPort> diagnostics) {
    diagnostics_ = std::move(diagnostics);
  }
  using ExportResult = hdrshot::Result<hdrshot::ExportReceipt, hdrshot::Error>;
  using ExportCompleted = std::function<void(ExportResult)>;
  using ExportRequested = std::function<bool(
      hdrshot::UiCommand, hdrshot::ExportSnapshot, ExportCompleted, QWidget*)>;
  using Finished = std::function<void()>;
  using AnalysisCompleted = std::function<void(Result<bool, Error>)>;
  using AnalysisRequested = std::function<void(ExportSnapshot, AnalysisCompleted)>;
  using InteractionAllowed = std::function<bool(hdrshot::DisplayId)>;
  using SelectionEstablished = std::function<void(hdrshot::DisplayId)>;
  using InitialGestureChanged = std::function<bool(hdrshot::DisplayId, bool)>;

  QtOverlayHost(
      std::unique_ptr<QtOverlayWindowPort> window,
      const hdrshot::DisplayId target_display_id,
      hdrshot::SelectionSnapshot initial_selection,
      hdrshot::QtInputPlatformAdapter& input_platform,
      std::shared_ptr<OverlayInputRecovery> recovery = std::make_shared<OverlayInputRecovery>())
      : window_(std::move(window)),
        target_display_id_(target_display_id),
        input_platform_(input_platform),
        selection_(initial_selection), recovery_(std::move(recovery)) {
    // Native window semantics are provided by the injected platform port.
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_NativeWindow);
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setProperty("seriousshotCaptureOverlay", true);
    magnifier_readout_timer_.setSingleShot(true);
    magnifier_readout_timer_.setTimerType(Qt::PreciseTimer);
    connect(&magnifier_readout_timer_, &QTimer::timeout, this, [this] {
      if (!magnifier_readout_deadline_) return;
      expire_magnifier_readout();
      if (capture_active_ && magnifier_.visible)
        show_magnifier({magnifier_.center, magnifier_revision_, {}});
    });
    magnifier_settle_timer_.setSingleShot(true);
    magnifier_settle_timer_.setTimerType(Qt::PreciseTimer);
    connect(&magnifier_settle_timer_, &QTimer::timeout, this, [this] {
      if (!magnifier_readout_expired_ || !magnifier_readout_.valid) return;
      magnifier_readout_expired_ = false;
      if (capture_active_ && magnifier_.visible)
        show_magnifier({magnifier_.center, magnifier_revision_, magnifier_readout_});
    });
    window_->set_input_interrupted([this] { input_interrupted(); });
    window_->set_text_focus_guard([this] {
      if (!capture_active_ || !isVisible() || system_dialog_active_) return false;
      auto* owner = desktop_ ? desktop_->owner_editor() : nullptr;
      if (!owner) owner = editor_;
      return owner && owner->editing_text();
    });
    qApp->installEventFilter(this);
  }

  ~QtOverlayHost() override {
    capture_active_ = false;
    hide_magnifier();
    if (async_clean_cache_) async_clean_cache_->close();
    magnifier_sampler_.close();
    window_->set_input_interrupted({});
    window_->set_text_focus_guard({});
    if (qApp) qApp->removeEventFilter(this);
    // QWidget's base destructor hides children AFTER our members are gone.
    // An editor with a hover candidate can report Hide/clear-preview there.
    // Destroy it while the session/presenter members are still alive.
    delete editor_;
    editor_ = nullptr;
  }

  Result<bool,Error> prepare_hidden_native_surface() {
    window_->prepare(*this);
    if(auto error=window_->preparation_error()) return Result<bool,Error>::failure(std::move(*error));
    return Result<bool,Error>::success(true);
  }

  [[nodiscard]] void* native_surface() const { return window_->native_surface(); }

  void set_export_requested(
      ExportRequested callback,
      hdrshot::SettingsSnapshot export_settings) {
    export_requested_ = std::move(callback);
    export_settings_ = std::move(export_settings);
    if (editor_) editor_->set_completion_bindings({
        export_settings_.enter_completion_action, export_settings_.double_click_completion_action});
  }

  void set_history_navigation(std::shared_ptr<SelectionHistoryNavigation> navigation) {
    history_navigation_ = std::move(navigation);
  }

  void set_finished(Finished callback) {
    finished_ = std::move(callback);
  }

  void set_analysis_requested(AnalysisRequested callback) {
    analysis_requested_ = std::move(callback);
    if (editor_) editor_->set_analysis_available(static_cast<bool>(analysis_requested_));
  }

  void set_pin_requested(AnalysisRequested callback) {
    pin_requested_ = std::move(callback);
    if (editor_) editor_->set_pin_available(static_cast<bool>(pin_requested_));
  }

  void set_interaction_allowed(InteractionAllowed callback) {
    interaction_allowed_ = std::move(callback);
  }

  void set_selection_established(SelectionEstablished callback) {
    selection_established_ = std::move(callback);
  }
  void set_initial_gesture_changed(InitialGestureChanged callback) {
    initial_gesture_changed_ = std::move(callback);
  }

  void set_interaction_locked(const bool locked) {
    interaction_locked_ = locked;
    if(locked)hide_magnifier();
    if (editor_ != nullptr) {
      editor_->set_interaction_locked(locked);
      editor_->setVisible(!locked);
    }
  }

  void set_system_dialog_active(const bool active, const bool restore_focus = false) {
    system_dialog_active_ = active;
    if(active)hide_magnifier();
    window_->set_system_dialog_active(*this, active, restore_focus);
    if (!active) {
      if (restore_focus && editor_ != nullptr && !interaction_locked_) editor_->setFocus();
      present();
    }
  }

  void set_magnifier_card(std::shared_ptr<MagnifierCardPresenterPort> card) { magnifier_card_ = std::move(card); }
  void* native_magnifier_surface() const { return window_->magnifier_surface(); }
  void set_annotation_preview_optimization(bool enabled) {
    annotation_preview_optimization_ = enabled;
  }
  void set_background_clean_composition(ExportTaskExecutorPort& tasks, std::shared_ptr<CleanCompositionPort> composition) {
    async_clean_cache_ = std::make_unique<AsyncCleanContentCache>(tasks, std::move(composition));
  }

  void set_clean_composition(std::shared_ptr<CleanCompositionPort> executor) {
    clean_cache_ = std::make_unique<CleanContentCache>(std::move(executor));
  }

  void set_text_rasterizer(
      std::shared_ptr<hdrshot::TextRasterizerPort> text_rasterizer,
      std::string text_editor_font_family) {
    text_rasterizer_ = std::move(text_rasterizer);
    text_editor_font_family_ = std::move(text_editor_font_family);
  }

  void activate_capture(
      const hdrshot::CaptureReadyPayload& payload,
      std::shared_ptr<hdrshot::PreviewPresenterPort> presenter,
      std::shared_ptr<std::atomic<std::uint64_t>> operation_sequence) {
    hide_magnifier();
    magnified_preview_.reset();
    frozen_desktop_ = payload.frozen_desktop;
    presenter_ = std::move(presenter);
    operation_sequence_ = std::move(operation_sequence);
    session_id_ = payload.present_receipt.session_id;
    const auto* segment = target_segment();
    if (segment == nullptr) {
      std::cerr << "Overlay target segment missing displayId="
                << target_display_id_.value << '\n';
      finish_capture();
      return;
    }
    editor_ = new hdrshot::OverlayEditorWidget(
        segment->size_px,
        segment->point_pixel_scale,
        text_rasterizer_.get(),
        text_editor_font_family_,
        input_platform_,
        selection_,
        this);
    editor_->set_annotation_preview_coalescing(
        annotation_preview_optimization_);
    editor_->set_clean_content_presented(clean_cache_ != nullptr || async_clean_cache_ != nullptr);
    editor_->set_analysis_available(static_cast<bool>(analysis_requested_));
    editor_->set_pin_available(static_cast<bool>(pin_requested_));
    editor_->setGeometry(rect());
    editor_->setObjectName(QStringLiteral("overlayEditor"));
    editor_->set_text_input_requested([this] {
      if (capture_active_ && !system_dialog_active_ && !exporting_ && !interaction_locked_)
        window_->prepare_text_input(*this);
    });
    editor_->set_window_candidates(payload.window_snapshot, target_display_id_);
    editor_->set_history_requested([this](bool back) {
      if (desktop_) desktop_->navigate(*this,back);
    });
    editor_->set_initial_gesture_changed([this](bool begin) {
      return !initial_gesture_changed_ || initial_gesture_changed_(target_display_id_, begin);
    });
    editor_->set_completion_bindings(hdrshot::CompletionBindings{
        export_settings_.enter_completion_action,
        export_settings_.double_click_completion_action,
    });
    annotation_render_plan_ = editor_->annotation_render_plan();
    editor_->set_interaction_started([this] {
      return !system_dialog_active_ && !exporting_ &&
          (!interaction_allowed_ || interaction_allowed_(target_display_id_));
    });
    editor_->set_preview_changed(
        [this](
            const hdrshot::SelectionSnapshot& selection,
            const hdrshot::AnnotationDocumentSnapshot& annotations,
            std::shared_ptr<const hdrshot::AnnotationRenderPlan> render_plan) {
      const bool establishes_selection = selection_.desktop_rect.empty() &&
          !selection.desktop_rect.empty();
      selection_ = selection;
      annotation_document_ = annotations;
      annotation_render_plan_ = std::move(render_plan);
      initial_highlight_ = editor_->initial_highlight();
      std::cout << "previewModelChanged selectionRevision=" << selection_.revision
                << " documentRevision=" << annotation_document_.revision
                << " annotationCount=" << annotation_document_.objects.size()
                << " coverageLayers="
                << (annotation_render_plan_ == nullptr
                        ? 0U
                        : annotation_render_plan_->ordered_layers.size())
                << '\n';
      if (!desktop_ && establishes_selection && selection_established_) {
        selection_established_(target_display_id_);
      }
      present();
    });
    editor_->set_action_requested([this](const hdrshot::UiCommand command) {
      std::cout << "uiCommand=" << static_cast<int>(command)
                << " selectionRevision=" << selection_.revision
                << " documentRevision=" << annotation_document_.revision << '\n';
      if (command == hdrshot::UiCommand::cancel_capture) {
        if (exporting_) {
          return;
        }
        finish_capture();
        return;
      }
      if (command != hdrshot::UiCommand::copy_and_close &&
          command != hdrshot::UiCommand::save_default &&
          command != hdrshot::UiCommand::save_as && command != hdrshot::UiCommand::analyze &&
          command != hdrshot::UiCommand::pin_screenshot) {
        return;
      }
      if (exporting_) {
        return;
      }
      if (command == hdrshot::UiCommand::analyze ? !analysis_requested_ :
          command == hdrshot::UiCommand::pin_screenshot ? !pin_requested_ : !export_requested_) {
        //% "Export is not ready."
        editor_->show_status(qtTrId("capture.export.unavailable"), true);
        return;
      }

      selection_ = editor_->selection();
      annotation_document_ = editor_->annotations();
      annotation_render_plan_ = editor_->annotation_render_plan();
      // Pending text is committed before this action. Freeze this version.
      ExportSnapshot snapshot{session_id_, next_operation_id(), frozen_desktop_, selection_,
          annotation_document_, annotation_render_plan_, export_settings_.default_save_folder,
          target_display_id_, export_settings_.save_format, export_settings_.pq_diffuse_white,
          export_settings_.hdr_pq_precision, export_settings_.ultra_hdr_jpeg_quality,
          clean_content_, annotation_document_.revision};
      if (desktop_ && desktop_->virtual_canvas()) {
        snapshot.selection_plan = desktop_->current();
        snapshot.clean_content.reset();
      }
      if (!DesktopOverlaySession::preflight(*this,snapshot,command)) return;
      if (snapshot.selection_plan) {
        dispatch_completion(command,std::move(snapshot));
        return;
      }
      if (async_clean_cache_ && annotation_render_plan_) {
        exporting_ = true; hide_magnifier(); editor_->setEnabled(false);
        //% "Preparing image…"
        editor_->show_status(qtTrId("capture.export.preparing"), false);
        const QPointer<QtOverlayHost> guard(this);
        async_clean_cache_->exact(frozen_desktop_, target_display_id_, annotation_render_plan_,
            [guard, command, snapshot=std::move(snapshot)](auto result) mutable {
          if (!guard || !guard->capture_active_ || guard->session_id_ != snapshot.session_id || guard->frozen_desktop_ != snapshot.frozen_desktop) return;
          if (!result) {
            guard->exporting_ = false; guard->editor_->setEnabled(true);
            //% "Failed to render annotations. Your edits were kept."
            guard->editor_->show_status(qtTrId("capture.export.annotation_failed"), true);
            record_diagnostic_failure(guard->diagnostics_.get(), "overlay.clean_content", result.error());
            return;
          }
          snapshot.clean_content = std::move(result.value());
          guard->dispatch_completion(command, std::move(snapshot));
        });
        return;
      }
      if (!refresh_clean_content()) return;
      snapshot.clean_content = clean_content_;
      dispatch_completion(command, std::move(snapshot));
    });

    magnifier_panel_=new CaptureMagnifierPanel(editor_);
    capture_active_ = true;
    window_->show_for_input(*this);
    editor_->show();
    editor_->raise();
    editor_->setFocus();
    const auto initial_input = magnifier_input_sequence_;
    const QPointer<OverlayEditorWidget> initial_editor(editor_);
    QTimer::singleShot(0, this, [this, initial_input, initial_editor] {
      if (!capture_active_ || editor_ != initial_editor) return;
      if (!interaction_locked_ && isVisible())
        editor_->refresh_window_candidate(editor_->mapFromGlobal(QCursor::pos()));
      if (magnifier_input_sequence_ == initial_input)
        request_magnifier(editor_->mapFromGlobal(QCursor::pos()));
      present();
    });
    std::cout << "qtHostReady=1 displayId=" << target_display_id_.value
              << " interaction=drag_selection_or_escape"
                 " nativeFullscreenExpected=0\n";
  }

 protected:
  bool eventFilter(QObject* watched, QEvent* event) override {
    if (capture_active_ && watched == this &&
        (event->type() == QEvent::Hide ||
         (event->type() == QEvent::Leave && !rect().contains(mapFromGlobal(QCursor::pos())))))
      hide_magnifier();
    if (!capture_active_ || !isVisible() || system_dialog_active_)
      return QWidget::eventFilter(watched, event);
    if (watched == qApp && event->type() == QEvent::ApplicationDeactivate &&
        !window_->observes_native_input_loss()) {
      input_interrupted();
      return false;
    }
    auto* target = qobject_cast<QWidget*>(watched);
    if (!target) return false;
    if (target == editor_ && event->type() == QEvent::CursorChange)
      window_->refresh_canvas_cursor(*target);
    if (target != this && !isAncestorOf(target)) {
      // The size list is a Qt::Popup window parented to the property combo.
      auto* popup = target->window();
      if (popup->windowType() != Qt::Popup || popup->objectName() != QStringLiteral("annotationSizePopup") ||
          !isAncestorOf(popup->parentWidget())) return false;
    }
    auto* owner = desktop_ ? desktop_->owner_editor() : nullptr;
    if (!owner) owner = editor_;
    if (desktop_ && (target == editor_ || target == this) &&
        (event->type() == QEvent::KeyPress || event->type() == QEvent::KeyRelease))
      desktop_->refresh_hover_cursor(*static_cast<QKeyEvent*>(event));
    if ((event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) &&
        owner && owner->filter_annotation_key(target, *static_cast<QKeyEvent*>(event))) {
      event->accept();
      return true;
    }
    RecoveryPointerEvent kind;
    switch (event->type()) {
      case QEvent::UngrabMouse:
        if (desktop_) desktop_->ungrab(*this,target);
        return false;
      case QEvent::MouseButtonPress: kind = RecoveryPointerEvent::press; break;
      case QEvent::MouseButtonDblClick: kind = RecoveryPointerEvent::double_click; break;
      case QEvent::MouseMove: kind = RecoveryPointerEvent::move; break;
      case QEvent::MouseButtonRelease: kind = RecoveryPointerEvent::release; break;
      default: return false;
    }
    auto* mouse = static_cast<QMouseEvent*>(event);
    if (kind != RecoveryPointerEvent::move && mouse->button() != Qt::LeftButton) return false;
    const auto action = recovery_->pointer(kind);
    if (action == RecoveryPointerAction::forward) {
      if (!editor_) return false;
      if (owner && owner->filter_annotation_pointer(target, *mouse)) {
        event->accept();
        return true;
      }
      // Child controls may consume a press without passing it to the canvas.
      // A held Copy button must keep its original target until release.
      if (desktop_ && desktop_->filter_left_button(*this,target,*mouse)) {
        event->accept();
        return true;
      }
      // The window position survives propagation from a grabbed child.
      // Qt can round the parent's local position, and a global round trip
      // can also lose the fractional part of the window origin.
      const auto position = mouse->scenePosition() - editor_->pos();
      const auto sequence = ++magnifier_input_sequence_;
      if (kind == RecoveryPointerEvent::move) {
        request_magnifier(position);
      } else {
        // Let the editor apply the press/release before deciding visibility.
        // Even a same-pixel move supersedes this event without a new sample.
        QTimer::singleShot(0, this, [this, sequence, position] {
          if (sequence == magnifier_input_sequence_) request_magnifier(position);
        });
      }
      return false;
    }
    hide_magnifier();
    if (action == RecoveryPointerAction::ordinary_press) {
      // Qt may label the next press a double click because it counted the
      // recovery click. Deliver an ordinary press, including to child controls.
      QMouseEvent press(QEvent::MouseButtonPress, mouse->position(), mouse->scenePosition(),
          mouse->globalPosition(), mouse->button(), mouse->buttons(), mouse->modifiers(),
          mouse->pointingDevice());
      QApplication::sendEvent(watched, &press);
    } else if (action == RecoveryPointerAction::restore_focus) {
      // A recovery click on the other display must restore the window that
      // owns the draft, including platforms without a text preparation hook.
      auto* host = owner && owner->editing_text()
          ? dynamic_cast<QtOverlayHost*>(owner->parentWidget()) : this;
      if (!host) host = this;
      host->window_->restore_input_focus(*host);
      if (host->editor_ && !host->interaction_locked_)
        host->editor_->restore_interaction_focus(host->editor_->mapFromGlobal(mouse->globalPosition()));
    } else if (kind == RecoveryPointerEvent::release && !recovery_->pending() &&
               editor_ && !interaction_locked_) {
      editor_->refresh_window_candidate(editor_->mapFromGlobal(mouse->globalPosition()));
    }
    event->accept();
    return true;
  }

  void mousePressEvent(QMouseEvent* event) override {
    // The full-size editor is the only mouse/selection policy. In particular,
    // ignored annotation clicks must never bubble into a second host selector.
    event->accept();
  }

  void mouseMoveEvent(QMouseEvent* event) override {
    event->accept();
  }

  void mouseReleaseEvent(QMouseEvent* event) override {
    event->accept();
  }

  void keyPressEvent(QKeyEvent* event) override {
    if (exporting_ || system_dialog_active_ ||
        QtInputPlatformAdapter::repeated_confirmation_or_escape(*event)) {
      event->accept();
      return;
    }
    auto* owner = desktop_ ? desktop_->owner_editor() : nullptr;
    if (!owner) owner = editor_;
    if (owner && (owner->editing_text() || owner->filter_annotation_key(this, *event))) {
      event->accept();
      return;
    }
    if (event->key() == Qt::Key_Escape) {
      if (!owner || !owner->dismiss_annotation_layer()) finish_capture();
      event->accept();
      return;
    }
    if (interaction_locked_) {
      event->accept();
      return;
    }
    // A platform window may have focus before its editor does. Avoid
    // redispatching ignored keys that bubbled up from input controls.
    if (capture_active_ && editor_ && editor_->isEnabled() && focusWidget() == this &&
        !QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
      const auto key = QtInputPlatformAdapter::overlay_key(*event, FocusContext::overlay);
      if (InputMapper::editor_shortcut(key) ||
          input_platform_.fixed_overlay_command(*event, FocusContext::overlay)) {
        if (!recovery_->pending() && !recovery_->swallowing())
          QApplication::sendEvent(editor_, event);
        event->accept();
        return;
      }
    }
    QWidget::keyPressEvent(event);
  }

  void resizeEvent(QResizeEvent* event) override {
    QWidget::resizeEvent(event);
    if (editor_ != nullptr) {
      editor_->setGeometry(rect());
      editor_->raise();
    }
    window_->resize(*this);
    if (frozen_desktop_ != nullptr) {
      present();
    }
  }

 private:

  void dispatch_completion(UiCommand command, ExportSnapshot snapshot) {
      exporting_ = true;
      const QPointer<QtOverlayHost> guard(this);
      const auto publication = history_navigation_ ? history_navigation_->publication(
          command, snapshot, snapshot.selection_plan ? snapshot.selection_plan.get() :
              current_desktop_plan().get()) : nullptr;
      if (command == hdrshot::UiCommand::analyze || command == hdrshot::UiCommand::pin_screenshot) {
        const bool pin = command == hdrshot::UiCommand::pin_screenshot;
        editor_->setEnabled(false);
        editor_->show_status(pin ?
            //% "Preparing pinned window…"
            qtTrId("capture.export.preparing_pin") :
            //% "Preparing analysis…"
            qtTrId("capture.export.preparing_analysis"), false);
        (pin ? pin_requested_ : analysis_requested_)(std::move(snapshot),
            [guard, pin, publication](Result<bool, Error> result) {
              if (publication) publication->opened(result);
              if (!guard || !guard->capture_active_) return;
              guard->exporting_ = false;
              if (result && result.value()) { guard->finish_capture(!pin); return; }
              guard->editor_->setEnabled(true);
              guard->editor_->show_status(pin ?
                  //% "Could not prepare the pinned window. Selection and annotations were kept."
                  qtTrId("capture.export.pin_failed") :
                  //% "Could not prepare analysis. Selection and annotations were kept."
                  qtTrId("capture.export.analysis_failed"), true);
              if (!result) record_diagnostic_failure(guard->diagnostics_.get(), pin ? "pin.prepare" : "analysis.prepare", result.error());
            });
        return;
      }
      const bool dispatched = export_requested_(
          command,
          std::move(snapshot),
          [guard, publication](ExportResult result) mutable {
        if (publication) publication->published(result);
        if (guard != nullptr) {
          guard->handle_export_completed(std::move(result));
        }
      }, this);
      if (!guard || !guard->capture_active_) return;
      if (!dispatched) {
        exporting_ = false; editor_->setEnabled(true);
      } else {
        // The immutable snapshot and destination ports are owned by the
        // background job. Return the user to the desktop immediately; the shell
        // reports any later failure through the resident tray application.
        finish_capture();
      }
  }

  void stop_magnifier_readout_grace() {
    magnifier_readout_timer_.stop();
    magnifier_readout_deadline_.reset();
  }
  void reset_magnifier_readout() {
    stop_magnifier_readout_grace();
    magnifier_settle_timer_.stop();
    magnifier_readout_expired_ = false;
    magnifier_readout_ = {};
  }
  void expire_magnifier_readout() {
    stop_magnifier_readout_grace();
    magnifier_readout_ = {};
    magnifier_readout_expired_ = true;
    // After an actual 80ms timeout, require 50ms at the same cursor point
    // before restoring digits. Sporadic successes during motion stay hidden.
    const auto remaining = std::chrono::milliseconds(50) -
        (std::chrono::steady_clock::now() - magnifier_last_move_);
    if (remaining > std::chrono::steady_clock::duration::zero())
      magnifier_settle_timer_.start(int(std::chrono::ceil<std::chrono::milliseconds>(remaining).count()));
  }
  void hide_magnifier() {
    ++magnifier_input_sequence_;
    reset_magnifier_readout();
    ++magnifier_revision_;magnifier_sampler_.invalidate();
    const bool shown=magnifier_.visible;magnifier_.visible=false;
    if(magnifier_panel_)magnifier_panel_->hide();
    ++card_generation_;
    window_->hide_magnifier();
    if(magnifier_card_) magnifier_card_->invalidate_card(card_generation_);
    if(editor_)editor_->set_magnifier_exclusion({});
    if(shown && capture_active_ && !magnifier_card_)present();
  }
  void request_magnifier(QPointF position) {
    if(!editor_ || !capture_active_ || interaction_locked_ || system_dialog_active_ || exporting_ || recovery_->pending() || recovery_->swallowing() ||
       !export_settings_.analysis_defaults.magnifier_enabled || (!editor_->magnifier_applicable() && !(desktop_ && desktop_->selecting()))) {hide_magnifier();return;}
    const auto* segment=target_segment();if(!segment)return;
    // The full-screen editor has integral DIP dimensions. Its rounded
    // right/bottom edges need not coincide with the frozen pixel grid.
    const auto hit = magnifier_source_hit(position.x(), position.y(),
                                         segment->point_pixel_scale, segment->size_px);
    if (!hit.inside) { hide_magnifier(); return; }
    const auto point = hit.point;
    if(magnifier_.visible && magnifier_.center==point)return;
    const auto revision=++magnifier_revision_;
    const auto now = std::chrono::steady_clock::now();
    magnifier_last_move_ = now;
    // Image/coordinates follow immediately. A completed reading may bridge one
    // short readback gap, bounded from the first move, never extended by motion.
    if (magnifier_readout_expired_) {
      magnifier_readout_ = {};
      magnifier_settle_timer_.start(50);
    } else if (magnifier_readout_.valid) {
      if (!magnifier_readout_deadline_) {
        magnifier_readout_deadline_ = now + std::chrono::milliseconds(80);
        magnifier_readout_timer_.start(80);
      } else if (now >= *magnifier_readout_deadline_) {
        expire_magnifier_readout();
      }
    }
    show_magnifier({point,revision,magnifier_readout_expired_ ? MagnifierReadout{} : magnifier_readout_});
    const QPointer<QtOverlayHost> guard(this);
    magnifier_sampler_.submit({frozen_desktop_,target_display_id_,point,revision,export_settings_.analysis_defaults.reference_white_nits},
      [guard](MagnifierSampleResult result){QMetaObject::invokeMethod(qApp,[guard,result=std::move(result)]{
        if(!guard || !guard->capture_active_ || result.revision!=guard->magnifier_revision_)return;
        guard->stop_magnifier_readout_grace();
        guard->magnifier_readout_ = result.readout;
        if (guard->magnifier_readout_expired_ && result.readout.valid &&
            std::chrono::steady_clock::now() - guard->magnifier_last_move_ >= std::chrono::milliseconds(50)) {
          guard->magnifier_readout_expired_ = false;
          guard->magnifier_settle_timer_.stop();
        }
        guard->show_magnifier({result.point,result.revision,
            guard->magnifier_readout_expired_ ? MagnifierReadout{} : result.readout});
      },Qt::QueuedConnection);});
  }
  void show_magnifier(const MagnifierSampleResult& sample) {
    const auto* segment=target_segment();if(!segment || !magnifier_panel_)return;
    const auto& d=export_settings_.analysis_defaults;
    const double scale=segment->point_pixel_scale;const int zoom=d.magnifier_zoom;
    const auto backing = devicePixelRatioF();
    constexpr int header = CaptureMagnifierPanel::header_height();
    // The frozen segment and the UI backing store have distinct pixel grids.
    // Keep the entire square and header visible before budgeting reading rows.
    const int max_height = editor_->height() - 8;
    const int max_width = std::min(editor_->width(), max_height - header);
    const int limit = std::min({int(std::floor(max_width * scale)), segment->size_px.width,
                                segment->size_px.height - qCeil(header * scale)});
    if (limit < zoom) return;
    int image_px = magnifier_odd_pixels(std::min(limit, int(220 * scale)), zoom) * zoom;
    const int required = magnifier_panel_->minimum_grid_width();
    while (qCeil(image_px / scale) < required && image_px + 2 * zoom <= limit)
      image_px += 2 * zoom;
    // A fractional logical size rounds up to the next whole DIP. The native
    // window position and dimensions are rounded independently on Windows.
    const int screen_width = qRound(segment->size_px.width / scale * backing);
    const int screen_height = qRound(segment->size_px.height / scale * backing);
    while (image_px >= zoom && qRound(qCeil(image_px / scale) * backing) > screen_width)
      image_px -= 2 * zoom;
    if (image_px < zoom) return;
    const int panel_width = qCeil(image_px / scale);
    const int image_height = panel_width;
    const int panel_height = std::min(max_height, image_height + header +
        magnifier_panel_->text_height(d.magnifier, panel_width));
    const auto position = [=](int point, int extent, int logical, int physical) {
      const int cursor = int(point / scale);
      const int preferred = cursor + 24 + extent > logical - 8
          ? cursor - extent - 24 : cursor + 24;
      int last = logical - extent;
      while (last > 0 && qRound(last * backing) + qRound(extent * backing) > physical)
        --last;
      return std::clamp(preferred, 0, std::max(0, last));
    };
    const int x = position(sample.point.x, panel_width, editor_->width(), screen_width);
    const int y = position(sample.point.y, panel_height, editor_->height(), screen_height);
    const int native_x = std::min(qRound(x * scale), segment->size_px.width - image_px);
    const int native_y = std::min(qRound((y + header) * scale), segment->size_px.height - image_px);
    const MagnifierPreview next{true,sample.point,{native_x,native_y,image_px,image_px},zoom,sample.revision};
    const bool image_changed=next!=magnifier_;magnifier_=next;
    magnifier_panel_->setGeometry(x,y,panel_width,panel_height);
    if (magnifier_card_) {
      // Desktop movement never enters the render worker or its resource mutex.
      window_->move_magnifier(*this, QRect(x,y,panel_width,panel_height));
      editor_->set_magnifier_exclusion({});
      const PixelSize size{qRound(panel_width*backing),qRound(panel_height*backing)};
      // Logical ceil() can add a physical UI pixel at fractional DPI. Keep
      // the HDR image on the original odd, integral source-cell grid.
      const int output_image_px=std::min(image_px,
          magnifier_odd_pixels(qRound(image_height*backing),zoom)*zoom);
      magnifier_panel_->show_sample(sample.point, sample.readout, d.magnifier,
                                    image_height, zoom, false, output_image_px / backing);
      if (size != card_size_) {
        card_size_ = size; ++card_generation_;
        window_->hide_magnifier(); magnifier_card_->invalidate_card(card_generation_);
      }
      // QMacStyle needs a Core Graphics-compatible premultiplied bitmap,
      // even for QLabel's NoFrame draw. Convert to the card's straight RGBA
      // upload contract only after native style painting has finished.
#ifdef Q_OS_MACOS
      QImage ui(size.width,size.height,QImage::Format_ARGB32_Premultiplied);
#else
      QImage ui(size.width,size.height,QImage::Format_RGBA8888);
#endif
      ui.setDevicePixelRatio(backing); ui.fill(Qt::transparent);
      magnifier_panel_->render(&ui);
      ui=ui.convertToFormat(QImage::Format_RGBA8888);
      MagnifierCardFrame frame{session_id_,frozen_desktop_,target_display_id_,
          frozen_desktop_->display_generation,card_generation_,sample.revision,size,
          {true,sample.point,{0,qRound(CaptureMagnifierPanel::header_height()*backing),
           output_image_px,output_image_px},zoom,sample.revision},{}};
      frame.ui_rgba.resize(std::size_t(size.width)*size.height*4);
      for(int row=0;row<size.height;++row)
        std::copy_n(ui.constScanLine(row),std::size_t(size.width)*4,
            frame.ui_rgba.data()+std::size_t(row)*size.width*4);
      const auto generation=card_generation_;
      const QPointer<QtOverlayHost> guard(this);
      magnifier_card_->present_card(std::move(frame),[guard,generation](auto result) {
        QMetaObject::invokeMethod(qApp,[guard,generation,result=std::move(result)] {
          if(!guard || !guard->capture_active_ || !guard->magnifier_.visible ||
              guard->card_generation_!=generation) return;
          if(result) guard->window_->show_magnifier();
          else if(result.error().code!=ErrorCode::operation_cancelled)
            record_diagnostic_failure(guard->diagnostics_.get(),"overlay.card",result.error());
        },Qt::QueuedConnection);
      });
    } else {
      editor_->set_magnifier_exclusion(magnifier_panel_->geometry());
      magnifier_panel_->show_sample(sample.point, sample.readout, d.magnifier,
                                    image_height, zoom, true, image_px / scale);
      if(image_changed)present();
    }
  }

  void input_interrupted() {
    if (!capture_active_ || !isVisible() || system_dialog_active_) return;
    hide_magnifier();
    recovery_->interrupt();
    if (desktop_) desktop_->interrupt();
    if (editor_) editor_->interrupt_pointer_gesture();
  }
  void handle_export_completed(ExportResult exported) {
    exporting_ = false;
    if (!exported) {
      std::cerr << "Export failed ";
      print_overlay_error(exported.error());
      if (editor_ != nullptr) {
        editor_->show_status(
            //% "Export failed: %1. Your edits were kept."
            qtTrId("capture.export.failed")
                .arg(QString::fromStdString(hdrshot::to_string(exported.error().code))),
            true);
      }
      return;
    }
    if (std::holds_alternative<hdrshot::UserCancelled>(exported.value().destination)) {
      if (editor_ != nullptr) {
        //% "Save As canceled. Your edits were kept."
        editor_->show_status(qtTrId("capture.export.save_as_canceled"), false);
      }
      return;
    }
    if (const auto* file = std::get_if<hdrshot::FileReceipt>(&exported.value().destination)) {
      std::cout << "exportCompleted destination=file path=" << file->exact_path
                << " bytes=" << file->bytes_written << '\n';
    } else if (const auto* clipboard =
                   std::get_if<hdrshot::ClipboardReceipt>(&exported.value().destination)) {
      std::cout << "exportCompleted destination=clipboard bytes="
                << clipboard->bytes_written << '\n';
    }
    // Accepted exports close immediately. Their publication can race deleteLater().
    if (capture_active_) finish_capture();
  }

  void finish_capture(bool handoff_to_analyzer = false) {
    capture_active_ = false;
    window_->finish_text_input(handoff_to_analyzer);
    hide_magnifier();
    if(async_clean_cache_) async_clean_cache_->close();
    magnifier_sampler_.close();
    hide();
    if (finished_) {
      finished_();
    }
  }

  [[nodiscard]] const hdrshot::CanonicalFrameSegment* target_segment() const {
    if (frozen_desktop_ == nullptr) {
      return nullptr;
    }
    const auto found = std::find_if(
        frozen_desktop_->canonical_segments.begin(),
        frozen_desktop_->canonical_segments.end(),
        [this](const hdrshot::CanonicalFrameSegment& candidate) {
          return candidate.display_id == target_display_id_;
        });
    return found == frozen_desktop_->canonical_segments.end() ? nullptr : &*found;
  }

  bool refresh_clean_content() {
    if (!clean_cache_ || !annotation_render_plan_) return true;
    auto result = clean_cache_->get(frozen_desktop_, target_display_id_, annotation_render_plan_);
    if (!result) {
      //% "Failed to render annotations. Your edits were kept."
      if (editor_) editor_->show_status(qtTrId("capture.export.annotation_failed"), true);
      return false;
    }
    clean_content_ = std::move(result.value());
    if (editor_) editor_->set_preview_fallback(false);
    const auto counts = clean_cache_->counters();
    record_diagnostic_stage(diagnostics_.get(), session_id_, OperationId{}, "overlay", "clean_content", "success", {
        {"contentBuilds", std::to_string(counts.content_builds)},
        {"contentCacheHits", std::to_string(counts.cache_hits)},
        {"composedPixels", std::to_string(counts.composed_pixels)},
        {"cleanBytes", std::to_string(counts.retained_sample_bytes)}});
    return true;
  }

  void present(bool retry_clean = true) {
    if (!capture_active_ || presenter_ == nullptr || frozen_desktop_ == nullptr ||
        operation_sequence_ == nullptr) {
      return;
    }
    if (desktop_ && desktop_->present(*this)) return;
    if (async_clean_cache_ && annotation_render_plan_) {
      const auto plan = annotation_render_plan_;
      if (clean_ready_plan_ != plan) {
        // Inline magnifiers are part of the underlay. Remove the lens from
        // the last submitted frame without waiting for the next composition
        // or mixing its new geometry with the previous annotation pixels.
        if (!magnifier_.visible && magnified_preview_) {
          auto previous = std::move(*magnified_preview_);
          previous.magnifier = {};
          publish_preview(std::move(previous));
        }
        const auto epoch = editor_->annotation_preview_epoch();
        if (clean_pending_plan_ == plan && clean_pending_epoch_ == epoch)
          return;
        clean_pending_plan_ = plan;
        clean_pending_epoch_ = epoch;
        const auto ticket = ++clean_requested_;
        const auto saved_selection = selection_;
        const auto saved_document = annotation_document_;
        const QPointer<QtOverlayHost> guard(this);
        const auto source=frozen_desktop_;
        async_clean_cache_->preview(
            source, target_display_id_, plan,
            [guard, plan, source, epoch, ticket, retry_clean, saved_selection,
             saved_document](auto result) {
              if (!guard || !guard->capture_active_ ||
                  guard->frozen_desktop_ != source || !guard->editor_ ||
                  ticket <= guard->clean_publication_floor_)
                return;
              if (guard->annotation_preview_optimization_) {
                if (guard->editor_->annotation_preview_epoch() != epoch ||
                    guard->annotation_document_.revision !=
                        saved_document.revision ||
                    guard->selection_ != saved_selection)
                  return;
              } else if (guard->annotation_render_plan_ != plan)
                return;
              if (guard->clean_pending_plan_ == plan &&
                  guard->clean_pending_epoch_ == epoch)
                guard->clean_pending_plan_.reset();
              if (!result) {
                if (result.error().code != ErrorCode::operation_cancelled) {
                  guard->editor_->show_status(
                      //% "Failed to render annotations. Your edits were kept."
                      qtTrId("capture.export.annotation_failed"), true);
                  record_diagnostic_failure(guard->diagnostics_.get(),
                                            "overlay.clean_content",
                                            result.error());
                  if (guard->desktop_ && guard->desktop_->current() &&
                      ticket == guard->clean_requested_ && guard->annotation_render_plan_ == plan) {
                    guard->desktop_->present_without_clean_content(*guard);
                    // A transient failure while resizing must not leave the
                    // previous crop on screen. Retry this exact preview once.
                    if (retry_clean) guard->present(false);
                  }
                }
                return;
              }
              guard->clean_content_ = std::move(result.value());
              guard->editor_->set_preview_fallback(false);
              guard->clean_ready_plan_ = plan;
              if (guard->annotation_preview_optimization_) {
                guard->clean_publication_floor_ = ticket;
                guard->publish_preview(hdrshot::PreviewModel{
                    guard->session_id_, source, saved_selection, saved_document,
                    hdrshot::OverlayStyle{}, source->display_generation,
                    guard->initial_highlight_, guard->clean_content_,
                    guard->magnifier_card_ ? MagnifierPreview{} : guard->magnifier_});
              } else
                guard->present();
            });
        return;
      }
    } else if (!refresh_clean_content()) {
      if (desktop_) desktop_->present_without_clean_content(*this);
      return;
    }
    publish_preview(hdrshot::PreviewModel{
        session_id_,
        frozen_desktop_,
        selection_,
        annotation_document_,
        hdrshot::OverlayStyle{},
        frozen_desktop_->display_generation,
        initial_highlight_,
        clean_content_,
        magnifier_card_ ? MagnifierPreview{} : magnifier_,
    });
  }

  void publish_preview(hdrshot::PreviewModel model) {
    const auto operation_id = next_operation_id();
    hdrshot::PresentPreviewRequest request{operation_id, std::move(model), target_display_id_};
    presenter_->present(request,
        [operation_id, session = session_id_, log = diagnostics_](
            hdrshot::Result<hdrshot::PresentReceipt, hdrshot::Error> result) {
          if (!result) {
            if (result.error().code ==
                hdrshot::ErrorCode::operation_cancelled) {
              return;
            }
            std::cerr << "Qt host presentation failed operationId="
                      << operation_id.value << ' ';
            hdrshot::record_diagnostic_stage(log.get(), session, operation_id,
                                             "overlay", "present", "failure",
                                             {}, &result.error());
            print_overlay_error(result.error());
          }
        });
    if (async_clean_cache_ && desktop_ && request.model.magnifier.visible)
      magnified_preview_ = std::move(request.model);
    else
      magnified_preview_.reset();
  }

  [[nodiscard]] hdrshot::OperationId next_operation_id() const {
    return hdrshot::OperationId{
        operation_sequence_->fetch_add(1U, std::memory_order_relaxed)};
  }

  std::unique_ptr<QtOverlayWindowPort> window_;
  hdrshot::DisplayId target_display_id_{};
  std::shared_ptr<hdrshot::PreviewPresenterPort> presenter_;
  std::shared_ptr<std::atomic<std::uint64_t>> operation_sequence_;
  std::shared_ptr<hdrshot::TextRasterizerPort> text_rasterizer_;
  std::string text_editor_font_family_;
  hdrshot::QtInputPlatformAdapter& input_platform_;
  hdrshot::FrozenDesktopRef frozen_desktop_;
  hdrshot::SessionId session_id_{};
  hdrshot::SelectionSnapshot selection_{};
  std::shared_ptr<OverlayInputRecovery> recovery_;
  std::shared_ptr<SelectionHistoryNavigation> history_navigation_;
  hdrshot::AnnotationDocumentSnapshot annotation_document_{};
  std::shared_ptr<const hdrshot::AnnotationRenderPlan> annotation_render_plan_;
  std::unique_ptr<CleanContentCache> clean_cache_;
  CleanContentRef clean_content_;
  bool annotation_preview_optimization_{false};
  std::uint64_t clean_requested_{}, clean_publication_floor_{}, clean_pending_epoch_{};
  std::unique_ptr<AsyncCleanContentCache> async_clean_cache_;
  std::shared_ptr<const AnnotationRenderPlan> clean_ready_plan_, clean_pending_plan_;
  hdrshot::PreviewHighlight initial_highlight_{};
  bool interaction_locked_{false};
  bool exporting_{false};
  bool capture_active_{false};
  bool system_dialog_active_{false};
  hdrshot::OverlayEditorWidget* editor_{};
  ExportRequested export_requested_;
  AnalysisRequested analysis_requested_;
  AnalysisRequested pin_requested_;
  Finished finished_;
  std::shared_ptr<hdrshot::DiagnosticsPort> diagnostics_;
  InteractionAllowed interaction_allowed_;
  SelectionEstablished selection_established_;
  InitialGestureChanged initial_gesture_changed_;
  hdrshot::SettingsSnapshot export_settings_{};
  MagnifierSampler magnifier_sampler_;
  CaptureMagnifierPanel* magnifier_panel_{};
  std::shared_ptr<MagnifierCardPresenterPort> magnifier_card_;
  std::uint64_t card_generation_{};
  PixelSize card_size_{};
  MagnifierPreview magnifier_{};
  std::optional<PreviewModel> magnified_preview_;
  std::uint64_t magnifier_input_sequence_{}, magnifier_revision_{};
  MagnifierReadout magnifier_readout_{};
  QTimer magnifier_readout_timer_;
  QTimer magnifier_settle_timer_;
  bool magnifier_readout_expired_{};
  std::chrono::steady_clock::time_point magnifier_last_move_{};
  std::optional<std::chrono::steady_clock::time_point> magnifier_readout_deadline_;
};


} // namespace hdrshot

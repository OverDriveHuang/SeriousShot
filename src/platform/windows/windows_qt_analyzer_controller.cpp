#include <QScopeGuard>
#include "platform/windows/windows_qt_analyzer_controller.hpp"
#include "application/analysis_session.hpp"
#include "application/analysis_workflow.hpp"
#include "platform/qt/qt_export_delivery.hpp"
#include "platform/windows/windows_analysis_backend.hpp"
#include "platform/windows/windows_color.hpp"
#include "platform/windows/windows_qt_ports.hpp"
#include "platform/windows/windows_source_display_binding.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/analyzer_window.hpp"
#include "ui/qt/export_preflight.hpp"
#include <QApplication>
#include <QPointer>
#include <chrono>
#include <exception>
#include <mutex>
#include <windows.h>

namespace hdrshot {
namespace {
Error adapter_error(const char *reason) {
  return {ErrorCode::invalid_input,
          "WindowsQtAnalyzerController",
          Retryability::after_user_action,
          {{"reason", reason}}};
}
QString readable_error(const Error &error) {
  return qtTrId("analyzer.error.module_code")
      .arg(QString::fromStdString(error.module),
           QString::fromStdString(to_string(error.code)));
}
} // namespace
struct WindowsQtAnalyzerController::Window {
  PreparedAnalysis prepared;
  DisplayDynamicRange captured_range{DisplayDynamicRange::sdr};
  WindowsAnalysisBackend backend;
  std::shared_ptr<AnalysisSession> session;
  QPointer<AnalyzerWindow> widget;
  bool presenter_error_reported{};
};
struct WindowsQtAnalyzerController::DispatchGate {
  explicit DispatchGate(QObject *target) : target(target) {}
  template <typename Callback> void post(Callback callback) {
    const std::scoped_lock lock(mutex);
    if (active)
      QMetaObject::invokeMethod(target, std::move(callback),
                                Qt::QueuedConnection);
  }
  void close() {
    const std::scoped_lock lock(mutex);
    active = false;
  }
  std::mutex mutex;
  QObject *target;
  bool active{true};
};

WindowsQtAnalyzerController::WindowsQtAnalyzerController(
    QObject &context, Export export_request, ReadSettings settings,
    SavePreferences preferences, std::shared_ptr<DiagnosticsPort> diagnostics,
    std::shared_ptr<WindowsDisplayStateService> displays)
    : dispatch_context_(context),
      dispatch_gate_(std::make_shared<DispatchGate>(&context)),
      prepare_executor_(context), export_request_(std::move(export_request)),
      read_settings_(std::move(settings)),
      save_preferences_(std::move(preferences)),
      diagnostics_(std::move(diagnostics)), displays_(std::move(displays)) {
  if (!displays_) displays_ = std::make_shared<WindowsDisplayStateService>(nullptr,diagnostics_);
  preference_timer_.setSingleShot(true);
  preference_timer_.setInterval(300);
  QObject::connect(&preference_timer_, &QTimer::timeout, this,
                   [this] { flush_preferences(); });
}
WindowsQtAnalyzerController::~WindowsQtAnalyzerController() { shutdown(); }

void WindowsQtAnalyzerController::open(
    ExportSnapshot snapshot, QtOverlayHost::AnalysisCompleted completed) {
  if (shutting_down_ || closing_windows_) {
    completed(Result<bool, Error>::failure(adapter_error("closing_windows")));
    return;
  }
  const QPointer<WindowsQtAnalyzerController> guard(this);
  auto gate = dispatch_gate_;
  auto diagnostics = diagnostics_;
  record_diagnostic_stage(diagnostics.get(), snapshot.session_id,
                          snapshot.operation_id, "analysis", "prepare",
                          "begin");
  ++pending_preparations_;
  prepare_executor_.background([guard, gate, diagnostics,
                                snapshot = std::move(snapshot),
                                completed = std::move(completed)]() mutable {
    const auto started = std::chrono::steady_clock::now();
    auto prepare = [&]() -> Result<std::shared_ptr<Window>, Error> {
      auto backend = make_windows_analysis_backend(diagnostics);
      if (!backend)
        return Result<std::shared_ptr<Window>, Error>::failure(backend.error());
      // Capture/export has its own processor and queue. Do not race that
      // mutable executor while establishing the analysis source class.
      WindowsLinearP3RangeProbe range;
      auto prepared =
          AnalysisWorkflow::prepare(snapshot, *backend.value().port, &range);
      if (!prepared)
        return Result<std::shared_ptr<Window>, Error>::failure(
            prepared.error());
      auto runtime = std::make_shared<Window>();
      if (!prepared.value().original.composed_hdr.has_value()) {
        auto captured_view = snapshot.target_display_id.value == 0
            ? FrameCropper::view(*snapshot.frozen_desktop, snapshot.selection)
            : FrameCropper::view_display(*snapshot.frozen_desktop,
                                        snapshot.target_display_id,
                                        snapshot.selection);
        if (!captured_view)
          return Result<std::shared_ptr<Window>, Error>::failure(captured_view.error());
        runtime->captured_range = captured_view.value().display_dynamic_range;
      }
      runtime->prepared = std::move(prepared.value());
      runtime->backend = std::move(backend.value());
      runtime->session = std::make_shared<AnalysisSession>(
          runtime->prepared.input, runtime->backend.port);
      return Result<std::shared_ptr<Window>, Error>::success(
          std::move(runtime));
    };
    auto result = [&]() {
      try {
        return prepare();
      } catch (const std::exception &) {
        return Result<std::shared_ptr<Window>, Error>::failure(
            adapter_error("prepare_exception"));
      }
    }();
    if (!result)
      record_diagnostic_failure(diagnostics.get(), "analysis.prepare",
                                result.error());
    else
      record_diagnostic_stage(
          diagnostics.get(), snapshot.session_id, snapshot.operation_id,
          "analysis", "prepare", "success",
          {{"elapsedMs",
            std::to_string(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count())}});
    // Only the independent ROI crosses to the UI; release the full desktop
    // and sparse capture resources before the new window is installed.
    snapshot = {};
    gate->post([guard, result = std::move(result),
                completed = std::move(completed)]() mutable {
      const auto finish_preparation = qScopeGuard([guard] {
        if (guard) --guard->pending_preparations_;
      });
      if (!guard || guard->shutting_down_ || guard->closing_windows_) {
        completed(Result<bool, Error>::failure(adapter_error("shutting_down")));
        return;
      }
      if (!result) {
        completed(Result<bool, Error>::failure(result.error()));
        return;
      }
      auto runtime = std::move(result.value());
      guard->install(runtime);
      // Hand off first, so the capture overlays cannot remain above the new
      // analyzer. Its immutable ROI is already independently owned.
      completed(Result<bool, Error>::success(true));
      // On hidden startup Qt may mark the first analyzer visible while
      // Windows keeps its HWND hidden. Reconcile both states after hand-off.
      if (runtime->widget)
        WindowsQtWindowActivation{}.activate(*runtime->widget);
    });
  });
}

void WindowsQtAnalyzerController::install(std::shared_ptr<Window> runtime) {
  std::erase_if(windows_, [](const auto &weak) { return weak.expired(); });
  windows_.push_back(runtime);
  const auto analysis_defaults = read_settings_().analysis_defaults;
  auto *window = new AnalyzerWindow(runtime->prepared.input,
                                    read_settings_().analyzer_preferences_json, nullptr, &analysis_defaults);
  // The Qt native child is the DComp HWND. Suppress its ordinary redirection
  // bitmap so Qt backing-store pixels cannot cover the FP16 Source visual.
  const auto surface = reinterpret_cast<HWND>(
      window->source_widget()->presentation_surface()->winId());
  SetWindowLongPtrW(surface, GWL_EXSTYLE,
                    GetWindowLongPtrW(surface, GWL_EXSTYLE) |
                        WS_EX_NOREDIRECTIONBITMAP);
  SetWindowPos(surface, nullptr, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                   SWP_FRAMECHANGED);
  runtime->widget = window;
  window->setAttribute(Qt::WA_DeleteOnClose);
  const QPointer<WindowsQtAnalyzerController> guard(this);
  auto gate = dispatch_gate_;
  auto diagnostics = diagnostics_;
  const std::weak_ptr<Window> weak_runtime = runtime;
  const QPointer<AnalyzerWindow> window_guard(window);
  auto attached = bind_windows_source_display(*window,
      *window->source_widget()->presentation_surface(),runtime->backend.presenter,displays_,
      [window_guard] { if (window_guard) window_guard->refresh_presentation(); },
      [window_guard,diagnostics](Error error) {
        record_diagnostic_failure(diagnostics.get(),"analysis.display_state",error);
        if (window_guard) window_guard->set_display_binding_error(readable_error(error));
      }, [window_guard] { if (window_guard) window_guard->set_display_binding_error({}); },
      {[weak_runtime, diagnostics](Error error) {
          const auto current = weak_runtime.lock();
          if (!current || !current->widget) return;
          record_diagnostic_failure(diagnostics.get(), "analysis.present.async", error);
          current->presenter_error_reported = true;
          current->widget->show_display_error(readable_error(error));
        }, [weak_runtime] {
          const auto current = weak_runtime.lock();
          if (!current || !current->widget) return;
          current->presenter_error_reported = false;
          current->widget->clear_display_error();
        }});
  if (!attached) {
    record_diagnostic_failure(diagnostics.get(),"analysis.display_attach",attached.error());
    window->set_display_binding_error(readable_error(attached.error()));
  }
  window->set_request_handler(
      [runtime, gate, diagnostics](analysis::Request request) {
        const auto revision = request.revision;
        const auto started = std::chrono::steady_clock::now();
        record_diagnostic_stage(
            diagnostics.get(), runtime->prepared.original.session_id,
            OperationId{revision}, "analysis", "request", "accepted",
            {{"diffuseWhite",
              std::to_string(request.settings.reference_white_nits)}});
        runtime->session->request(
            std::move(request),
            [runtime, gate, revision, diagnostics, started](auto result) {
              if (!result)
                record_diagnostic_failure(diagnostics.get(), "analysis.compute",
                                          result.error());
              else
                record_diagnostic_stage(
                    diagnostics.get(), runtime->prepared.original.session_id,
                    OperationId{revision}, "analysis", "compute", "success",
                    {{"elapsedMs",
                      std::to_string(
                          std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count())}});
              gate->post([runtime, revision, result = std::move(result)] {
                if (!runtime->widget)
                  return;
                if (result)
                  runtime->widget->accept_result(result.value());
                else
                  runtime->widget->accept_error(revision,
                                                readable_error(result.error()));
              });
            });
      });
  window->set_present_handler([runtime, guard](analysis::SourceView view,
                                               std::uintptr_t surface) {
    if (!guard || !runtime->widget || !surface)
      return;
    auto result = runtime->backend.presenter->present(runtime->prepared.input,
                                                      view, surface);
    if (!result && result.error().safe_context.contains("reason") &&
        result.error().safe_context.at("reason") == "analysis_work_pending")
      return;
    if (!result && !runtime->presenter_error_reported) {
      runtime->presenter_error_reported = true;
      record_diagnostic_failure(guard->diagnostics_.get(), "analysis.present",
                                result.error());
      runtime->widget->show_display_error(readable_error(result.error()));
    }
  }, EmptyOverlayPolicy::omit);
  window->set_preferences_changed([guard](std::string json) {
    if (!guard || guard->shutting_down_)
      return;
    guard->pending_preferences_ = std::move(json);
    guard->preference_timer_.start();
  });
  window->set_export_handler([runtime, guard](auto action, auto plan) {
    if (guard && !guard->shutting_down_)
      guard->export_from(runtime, action, std::move(plan));
  });
  QObject::connect(window, &QObject::destroyed, this, [runtime, guard] {
    runtime->session->stop();
    runtime->widget = nullptr;
    if (guard)
      guard->flush_preferences();
  });
}

void WindowsQtAnalyzerController::export_from(
    std::shared_ptr<Window> runtime, analysis::ExportAction action,
    analysis::ReportPlan plan) {
  if (!runtime->widget)
    return;
  const bool copy = action == analysis::ExportAction::copy_analysis ||
                    action == analysis::ExportAction::copy_original;
  auto original = runtime->prepared.original;
  const auto settings = read_settings_();
  original.operation_id = OperationId{next_operation_++};
  original.default_folder = settings.default_save_folder;
  original.save_format = settings.save_format;
  original.pq_diffuse_white = settings.pq_diffuse_white;
  original.hdr_pq_precision = settings.hdr_pq_precision;
  original.ultra_hdr_jpeg_quality = settings.ultra_hdr_jpeg_quality;
  const bool export_original = action == analysis::ExportAction::copy_original ||
                               action == analysis::ExportAction::save_original;
  if (export_original && original.composed_hdr.has_value()) {
    const auto command = copy ? UiCommand::copy_and_close : UiCommand::save_default;
    const auto error = export_preflight_error(original, command, diagnostics_.get(), "analysis.export_preflight");
    runtime->widget->set_preflight_error(error.value_or(QString{}));
    if (error) return;
  }
  runtime->widget->set_export_busy(true);
  if (export_original) {
    submit_export(runtime, copy, std::move(original));
    return;
  }
  const QPointer<WindowsQtAnalyzerController> guard(this);
  auto gate = dispatch_gate_;
  const auto queued = runtime->session->report(
      std::move(plan), [runtime, guard, gate, copy,
                        original = std::move(original)](auto result) {
        auto snapshot =
            result ? AnalysisWorkflow::report_snapshot(original, result.value())
                   : Result<ExportSnapshot, Error>::failure(result.error());
        gate->post([runtime, guard, copy,
                    snapshot = std::move(snapshot)]() mutable {
          if (!guard || !runtime->widget)
            return;
          if (snapshot)
            guard->submit_export(runtime, copy, std::move(snapshot.value()));
          else {
            runtime->widget->finish_export(false);
            runtime->widget->show_error(readable_error(snapshot.error()));
            record_diagnostic_failure(guard->diagnostics_.get(),
                                      "analysis.report", snapshot.error());
          }
        });
      });
  if (!queued) {
    runtime->widget->finish_export(false);
    runtime->widget->show_error(qtTrId("analyzer.error.queue_analysis"));
  }
}

void WindowsQtAnalyzerController::submit_export(
    std::shared_ptr<Window> runtime, bool copy,
    ExportSnapshot snapshot) {
  // A cross-display original retains its per-piece decision. A report from
  // that original classifies its own composed content.
  auto adapted = runtime->prepared.original.composed_hdr.has_value()
      ? Result<ExportSnapshot, Error>::success(std::move(snapshot))
      : windows_snapshot_with_capture_range(snapshot, runtime->captured_range);
  if (!adapted) {
    runtime->widget->finish_export(false);
    runtime->widget->show_error(readable_error(adapted.error()));
    record_diagnostic_failure(diagnostics_.get(), "analysis.export",
                              adapted.error());
    return;
  }
  const bool accepted = export_request_(
      copy ? UiCommand::copy_and_close : UiCommand::save_default,
      std::move(adapted.value()),
      [runtime](ExportCompletionCoordinator::Outcome result) {
        if (!runtime->widget)
          return;
        runtime->widget->finish_export(export_was_delivered(result));
        if (!result)
          runtime->widget->show_error(readable_error(result.error()));
      }, runtime->widget);
  if (!accepted && runtime->widget)
    runtime->widget->export_submission_rejected();
}

void WindowsQtAnalyzerController::flush_preferences() {
  preference_timer_.stop();
  if (!pending_preferences_)
    return;
  auto value = std::move(*pending_preferences_);
  pending_preferences_.reset();
  save_preferences_(std::move(value));
}
bool WindowsQtAnalyzerController::close_windows() {
  if (closing_windows_)
    return false;
  closing_windows_ = true;
  // close() runs a nested modal loop. Keep a stable strong snapshot and reject
  // incoming installations until every user decision in this pass is complete.
  std::vector<std::shared_ptr<Window>> current;
  for (const auto &weak : windows_)
    if (auto runtime = weak.lock())
      current.push_back(std::move(runtime));
  for (const auto &runtime : current) {
    if (runtime->widget && !runtime->widget->close()) {
      closing_windows_ = false;
      return false;
    }
  }
  closing_windows_ = false;
  return true;
}
void WindowsQtAnalyzerController::shutdown() {
  if (shutting_down_)
    return;
  shutting_down_ = true;
  dispatch_gate_->close();
  flush_preferences();
  prepare_executor_.drain();
  for (const auto &weak : windows_)
    if (auto runtime = weak.lock()) {
      runtime->session->stop();
      // Destruction is used only after application-level confirmation, or the
      // process event loop has ended. Never force-close an interactive window.
      if (runtime->widget)
        delete runtime->widget.data();
      (void)runtime->session->wait_for_stopped(std::chrono::milliseconds(2000));
    }
  windows_.clear();
}
} // namespace hdrshot

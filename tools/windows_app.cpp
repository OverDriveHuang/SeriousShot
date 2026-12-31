#include "platform/qt/qt_application_restart.hpp"
#include "platform/ui_language.hpp"
#include "platform/qt/qt_recording_lifecycle.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "platform/qt/update/qt_update_runtime.hpp"
#include "platform/windows/windows_login_startup_port.hpp"
#include "platform/windows/windows_launch_options.hpp"
#include "platform/windows/windows_capture_preparation.hpp"
#include "platform/qt/qt_capture_runtime.hpp"
#include "platform/qt/qt_capture_recording_exclusion.hpp"
#include "platform/windows/windows_recording_port.hpp"
#include "platform/windows/windows_recording_window.hpp"
#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/cast_join.hpp"
#include "ui/qt/capture_error_message.hpp"
#include "platform/qt/update/application_paths.hpp"
#include "platform/windows/update/windows_update_native.hpp"
#include "application/capture_interaction_session.hpp"
#include "application/headless_capture.hpp"
#include "application/capture_session.hpp"
#include "application/export_completion_coordinator.hpp"
#include "application/multi_display_preview_presenter.hpp"
#include "application/settings_workflow.hpp"
#include "adapters/shared/libultrahdr_encoder.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_d3d_export.hpp"
#include "platform/windows/windows_d3d_presenter.hpp"
#include "platform/windows/windows_qt_ports.hpp"
#include "platform/windows/windows_qt_save_feedback.hpp"
#include "platform/windows/windows_exit_coordinator.hpp"
#include "platform/windows/windows_window_catalog.hpp"
#include "platform/windows/windows_qt_analyzer_controller.hpp"
#include "platform/windows/windows_qt_pinned_screenshot.hpp"
#include "platform/windows/windows_display_state_service.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include <QToolButton>
#include "platform/windows/windows_capture_cli.hpp"
#include "platform/windows/windows_application_icon.hpp"
#include "platform/freetype/freetype_text_rasterizer_port.hpp"
#include "ports/annotation_font_contract.hpp"
#include "platform/qt/qt_export_task_executor.hpp"
#include "platform/qt/qt_folder_opener_port.hpp"
#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "core/build_metadata.hpp"
#include "platform/qt/qt_settings_store_port.hpp"
#include "ui/qt/qt_overlay_host.hpp"
#include "platform/qt/qt_selection_history.hpp"
#include "ui/qt/overlay_hotkey_pause.hpp"
#include "ui/qt/settings_window.hpp"
#include "ui/qt/save_success_feedback.hpp"
#include <windows.h>
#include <QApplication>
#include <QFile>
#include <QBackingStore>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QIcon>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QScreen>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QWindow>
#include <algorithm>
#include <atomic>
#include <iostream>
#include <map>
#include <string_view>

namespace {
using namespace hdrshot;
std::optional<std::uint64_t> settings_window_token(QWidget* window) {
  if (!window || !window->isWindow() || !window->isVisible() || window->isMinimized() ||
      QGuiApplication::platformName() != "windows" || !window->internalWinId()) return {};
  return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
      reinterpret_cast<HWND>(window->internalWinId())));
}
constexpr const char* default_hotkey="Control+Shift+2";
const RecordingHotkeyDefaults recording_defaults{"Control+Shift+9", "Control+Shift+8"};

HotkeyClock::time_point hotkey_time(std::uint64_t tick) {
  const auto now = GetTickCount64();
  return HotkeyClock::now() - std::chrono::milliseconds(now - tick);
}

// Read current mode once per enumeration. ICC, DXGI and encoder work remain
// on the media worker. The window catalog only needs geometry.
std::vector<RecordingScreen> recording_screens(std::vector<WindowsDisplayInfo>* catalog = nullptr) {
  std::vector<RecordingScreen> screens;
  const auto ranges = catalog ? std::map<std::string, DisplayDynamicRange>{}
                              : windows_recording_display_ranges();
  for (auto* screen : QGuiApplication::screens()) {
    const auto* native = screen->nativeInterface<QNativeInterface::QWindowsScreen>();
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!native || !GetMonitorInfoW(native->handle(), &monitor)) continue;
    const auto& rect = monitor.rcMonitor;
    const auto bounds = screen->geometry();
    WindowsDisplayInfo info;
    info.monitor = reinterpret_cast<std::uintptr_t>(native->handle());
    info.physical_x = rect.left;
    info.physical_y = rect.top;
    info.snapshot = {{info.monitor}, {double(bounds.x()), double(bounds.y()), double(bounds.width()),
                     double(bounds.height())}, screen->devicePixelRatio(),
                     {int(rect.right - rect.left), int(rect.bottom - rect.top)}, DisplayDynamicRange::unknown};
    if (!catalog) {
      const auto mode = ranges.find(QString::fromWCharArray(monitor.szDevice).toStdString());
      if (mode != ranges.end()) info.snapshot.dynamic_range = mode->second;
    }
    screens.push_back({screen, info.snapshot, 0, info.snapshot.capture_size_px, {}});
    if (catalog) catalog->push_back(std::move(info));
  }
  return screens;
}

// The selection context owns this watch. Notifications are hints only. A
// late async snapshot must never replace the current mode or cross sessions.
struct RecordingDisplayWatch : std::enable_shared_from_this<RecordingDisplayWatch> {
  std::shared_ptr<WindowsDisplayStateService> service;
  std::function<void()> changed;
  std::map<std::uintptr_t, WindowsDisplayStateService::Token> tokens;

  ~RecordingDisplayWatch() {
    for (const auto& entry : tokens) service->unsubscribe(entry.second);
  }

  std::vector<RecordingScreen> current() {
    auto screens = recording_screens();
    std::erase_if(tokens, [&](const auto& entry) {
      if (std::ranges::any_of(screens, [&](const auto& screen) {
            return screen.display.id.value == entry.first;
          })) return false;
      service->unsubscribe(entry.second);
      return true;
    });
    for (const auto& screen : screens) {
      const auto monitor = static_cast<std::uintptr_t>(screen.display.id.value);
      if (tokens.contains(monitor)) continue;
      const auto token = service->subscribe(monitor, [weak = weak_from_this()](auto) {
        if (const auto watch = weak.lock()) watch->changed();
      });
      if (token) tokens.emplace(monitor, token);
    }
    return screens;
  }
};

void print_error(const Error& error) {
  std::cerr<<error.module<<' '<<to_string(error.code);
  for (const auto &[key, value] : error.safe_context) {
    // Update presentation metadata is internal to the GUI.
    if (key == "update_ui_id" || key.starts_with("update_rollback_")) continue;
    std::cerr << ' ' << key << '=' << value;
  }
  std::cerr<<'\n';
}
struct Overlay {
  DisplayId display;
  QPointer<QtOverlayHost> host;
  std::shared_ptr<WindowsD3DPreviewPresenter> presenter;
};
// Composition root: all selection, annotation, settings, export and completion
// policies are the existing shared objects. Only native effects are wired here.
class WindowsApplicationShell {
 public:
  WindowsApplicationShell(QApplication& app,std::optional<QtApplicationRestartRequest>& restart_request,QString smoke_folder,bool smoke_copy=false,bool smoke_sequence=false,WindowsLaunchOrigin origin=WindowsLaunchOrigin::manual)
      :app_(app),restart_request_(restart_request),origin_(origin),smoke_folder_(std::move(smoke_folder)),smoke_copy_(smoke_copy),
       smoke_sequence_(smoke_sequence),
       exit_([this] {
               const auto confirm = [this] { return !analyzer_ || analyzer_->close_windows(); };
               return recording_lifecycle_
                   ? recording_lifecycle_->confirm_exit(require_idle_exit_, confirm) : confirm();
             },
             [this](int code){finalize_exit(code);}),
       clipboard_(smoke_folder_.isEmpty()?std::string{}:(smoke_folder_+QStringLiteral("/clipboard")).toStdString()),dialog_(&exit_),executor_(dispatch_context_){}
  ~WindowsApplicationShell() {
    exit_.finish_after_event_loop();
    capture_delivery_->shell=nullptr;
    if(capture_runtime_)capture_runtime_->shutdown();
    if(preparation_)preparation_->shutdown();
    if(capture_)capture_->shutdown();
    recording_events_.reset();
    updater_.reset();
    recording_lifecycle_.reset();
    recording_.reset();
    recording_port_.reset();
    delete settings_window_;
    if (tray_) tray_->setContextMenu(nullptr);
    delete tray_;
    delete tray_menu_;
    rasterizer_.reset();
    if(font_id_>=0)(void)QFontDatabase::removeApplicationFont(font_id_);
  }
  bool initialize() {
    const QString data_root=smoke_folder_.isEmpty() ?
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation):smoke_folder_;
    const QString pictures=smoke_folder_.isEmpty() ?
        QStandardPaths::writableLocation(QStandardPaths::PicturesLocation)+QStringLiteral("/SeriousShot"):smoke_folder_;
    const QString config=smoke_folder_.isEmpty() ?
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)+QStringLiteral("/settings.ini"):
        smoke_folder_+QStringLiteral("/settings.ini");
    const auto paths=update::application_paths(data_root,config,pictures,
        smoke_folder_.isEmpty()?update::compiled_trust():update::Trust{});
    diagnostics_folder_=(paths.data+QStringLiteral("/logs")).toStdString();
    auto session_log=std::make_unique<QtSessionDiagnosticsPort>(diagnostics_folder_);
    const auto log_started=session_log->start(std::string(build_timestamp()),"Windows");
    if(!log_started) print_error(log_started.error());
    diagnostics_=std::move(session_log);
    save_feedback_.set_diagnostics(diagnostics_.get());
    selection_history_ = open_selection_history(paths.data, diagnostics_);
    capture_runtime_=std::make_unique<QtCaptureRuntime>();
    preparation_=std::make_unique<WindowsCapturePreparationOwner>(diagnostics_);
    capture_=std::make_shared<WindowsCapturePort>(nullptr,WindowsCaptureOptions{},diagnostics_);
    displays_=std::make_shared<WindowsDisplayStateService>(nullptr,diagnostics_);
    store_=std::make_unique<QtSettingsStorePort>(paths.config.toStdString(),default_hotkey,paths.pictures.toStdString());
    if (origin_ == WindowsLaunchOrigin::recording_smoke) {
      SettingsPatch initial;
      initial.recording_frame_rate = RecordingFrameRate::fps_120;
      initial.recording_chroma = RecordingChromaPreference::fixed_420;
      const auto saved = store_->save(initial);
      if (!saved) { print_error(saved.error()); return false; }
    }
    const auto loaded=store_->load();
    if(!loaded) { record_diagnostic_failure(diagnostics_.get(),"startup",loaded.error());print_error(loaded.error());return false; }
    settings_=loaded.value();
    capture_->set_capture_options(windows_capture_options_from_settings(settings_));
    diagnostics_->set_detailed_logging(settings_.detailed_logging);
    if (!initialize_language()) return false;
    const auto capability=windows_check_capture_runtime_capabilities(diagnostics_.get());
    if(!capability) {
      record_diagnostic_failure(diagnostics_.get(),"startup",capability.error());
      print_error(capability.error());
      if(smoke_folder_.isEmpty() && origin_==WindowsLaunchOrigin::manual) {
        const auto reason=capability.error().safe_context.find("reason");
        const QString detail=reason==capability.error().safe_context.end()?QString{}:
            QString::fromStdString(reason->second);
        //% "This Windows session lacks the required capture capabilities."
        auto message = qtTrId("tray.windows.no_capture_capability");
        if (detail == QStringLiteral("cursor_exclusion_unavailable")) {
          //% "This system cannot capture without the cursor. Screen capture is unavailable."
          message = qtTrId("tray.windows.no_cursor_exclusion");
        }
        //% "\n\nDetails: %1"
        message += qtTrId("tray.capability_details").arg(detail);
        //% "SeriousShot capture unavailable"
        QMessageBox::critical(nullptr, qtTrId("tray.capture_unavailable"), message);
      }
      return false;
    }
    const auto font=QCoreApplication::applicationDirPath()+QStringLiteral("/assets/fonts/NotoSansSC-VF.ttf");
    rasterizer_=std::make_shared<FreeTypeTextRasterizerPort>(font.toStdString(),
        annotation_font::identity);
    QFile font_file(font);
    const auto font_bytes=font_file.open(QIODevice::ReadOnly)?font_file.readAll():QByteArray{};
    font_file.close();
    // Do not register the managed file path with the Windows font service:
    // its file handle can outlive this process and block an update rename.
    font_id_=QFontDatabase::addApplicationFontFromData(font_bytes);
    const auto families=QFontDatabase::applicationFontFamilies(font_id_);
    if(font_id_<0 || families.isEmpty()) {
      record_diagnostic_failure(diagnostics_.get(),"startup",{ErrorCode::invalid_input,"font",Retryability::never,{}});
      std::cerr<<"font unavailable\n";return false;
    }
    font_family_=families.front().toStdString();
    auto gpu=WindowsD3DExportPixelProcessor::create();
    if(!gpu) {record_diagnostic_failure(diagnostics_.get(),"startup",gpu.error());print_error(gpu.error());return false;}
    pixels_=std::move(gpu.value());
    completion_=std::make_unique<ExportCompletionCoordinator>(
        ExportCompletionPorts{files_,dialog_,clipboard_,clock_,executor_,rasterizer_.get(),pixels_.get(),pixels_.get(),&encoder_,&range_},
        [this](bool active,DisplayId owner) {
          for(auto& overlay:overlays_) if(overlay.host) overlay.host->set_system_dialog_active(active,!active && overlay.display==owner);
        },ExportCompletionCoordinator::Event{},diagnostics_.get());
    analyzer_=std::make_unique<WindowsQtAnalyzerController>(dispatch_context_,
        [this](auto command,auto snapshot,auto completed,QWidget *source) {
          return submit_export(command,std::move(snapshot),std::move(completed),source);
        },[this] {return settings_;},[this](std::string preferences) {
          const auto saved = SettingsWorkflow::save_analyzer_preferences(
              std::move(preferences), settings_, *store_);
          if (!saved) record_diagnostic_failure(
              diagnostics_.get(), "analysis.preferences", saved.error());
        },diagnostics_,displays_);
    pinned_=std::make_unique<QtPinnedScreenshotController>(dispatch_context_,
        [this](const ExportSnapshot &snapshot) {
          return prepare_windows_pinned_screenshot(snapshot,diagnostics_,displays_);
        },make_windows_pinned_window_port(diagnostics_),
        [this](auto command,auto snapshot,auto completed,QWidget *source) {
          return submit_export(command,std::move(snapshot),
              [this,completed=std::move(completed)](auto result) mutable {
                if(smoke_pin()) {
                  if(!result) report(result.error(),false);
                  else {std::cout<<"smokePinnedExport=success\n";smoke_completed();}
                }
                completed(std::move(result));
              },source);
        },[this](auto snapshot,auto completed) {
          open_analysis(std::move(snapshot),std::move(completed));
        },[this]{return settings_;},diagnostics_);
    tray_=new QSystemTrayIcon(app_.windowIcon(),&dispatch_context_);
    tray_->setToolTip(QStringLiteral("SeriousShot"));
    tray_menu_=new QMenu;
    capture_action_=tray_menu_->addAction(QString());
    recording_action_=tray_menu_->addAction(QString());
    QObject::connect(recording_action_, &QAction::triggered, &dispatch_context_,
                     [this] { request_recording(); });
    update_capture_action_text();
    QObject::connect(capture_action_,&QAction::triggered,&dispatch_context_,[this] {start_capture();});
    auto* settings_action=tray_menu_->addAction(qtTrId("tray.settings"));
    QObject::connect(settings_action,&QAction::triggered,&dispatch_context_,[this] {show_settings();});
    tray_menu_->addSeparator();
    auto* quit=tray_menu_->addAction(qtTrId("tray.quit"));
    QObject::connect(quit,&QAction::triggered,&dispatch_context_,[this] {shutdown();});
    tray_->setContextMenu(tray_menu_);
    QObject::connect(tray_,&QSystemTrayIcon::activated,&dispatch_context_,[this](auto reason) {
      if(reason==QSystemTrayIcon::DoubleClick) show_settings();
    });
    tray_->show();
    if (origin_ == WindowsLaunchOrigin::recording_smoke) {
      // Use the regular tray route. Selecting a region and starting remain explicit.
      capture_action_->setEnabled(false);
      settings_action->setEnabled(false);
      initialize_recording();
      QTimer::singleShot(0, &dispatch_context_, [this] { recording_action_->trigger(); });
      return true;
    }
    hotkey_.set_timestamped_handler([this](std::uint64_t pressed) {
      const auto at = hotkey_time(pressed);
      QTimer::singleShot(0, &dispatch_context_, [this, pressed, at] {
        if (!capture_released_at_ || pressed > *capture_released_at_) start_capture(at);
      });
    });
    const auto registered=hotkey_.register_hotkey(settings_.global_capture_hotkey);
    if (!registered) {
      record_diagnostic_failure(diagnostics_.get(), "hotkey", registered.error());
      print_error(registered.error());
      //% "Shortcut unavailable"
      const auto title = qtTrId("tray.windows.shortcut_unavailable");
      //% "Open Settings and change the capture shortcut."
      tray_->showMessage(title, qtTrId("tray.windows.change_shortcut"));
    }
    initialize_recording();
    if(!smoke_folder_.isEmpty()) {
      if(smoke_pin()) show_settings();
      QTimer::singleShot(100,&dispatch_context_,[this] {start_capture();});
      QTimer::singleShot(smoke_sequence_?45000:15000,&dispatch_context_,[this] {if(!smoke_exported_) {std::cerr<<"smoke timeout\n";shutdown(1);}});
    } else if(origin_==WindowsLaunchOrigin::manual) show_settings();
    std::cout<<"appShellReady=1 windowsBuild="<<windows_build_number()<<" hotkey="<<settings_.global_capture_hotkey<<'\n';
    if(smoke_folder_.isEmpty()){
      auto update_native=update::native_installer();auto identity=update::runtime_identity(update_native->install_identity());
      updater_=std::make_unique<update::Runtime>(std::move(identity),std::move(update_native),
        [this]{return recording_lifecycle_->blocks_restart() || !exit_.accepting_work() ||
            exit_.synchronous_call_active() || lifecycle_.active() || executor_.pending() ||
            (analyzer_ && analyzer_->has_windows()) || (pinned_ && pinned_->has_windows());},
        [this]{return shutdown_for_restart();});
      updater_->set_interactive_presentation_enabled(origin_==WindowsLaunchOrigin::manual);
      updater_->start();
      if(settings_window_)updater_->attach(*settings_window_);
      update::windows_write_start_receipt();
    }
    return true;
  }
  void shutdown(int code=0) { exit_.request_exit(code); }
 private:
  bool shutdown_for_restart() {
    if (recording_lifecycle_->blocks_restart()) return false;
    const QScopedValueRollback guard(require_idle_exit_, true);
    return exit_.shutdown_synchronously();
  }

  UiRestartOutcome restart_application(UiLanguage language) {
    if (recording_lifecycle_->blocks_restart() || restart_request_ || !exit_.accepting_work() ||
        exit_.synchronous_call_active() || lifecycle_.active() || session_ || !overlays_.empty() ||
        (capture_ && capture_->busy()) || (preparation_ && preparation_->busy()) ||
        executor_.pending() ||
        (analyzer_ && (analyzer_->has_windows() || analyzer_->has_pending_work())) ||
        (pinned_ && pinned_->has_windows()) ||
        (updater_ && (updater_->barrier_active() || updater_->update_operation_active())))
      return UiRestartOutcome::busy;
    auto request = make_application_restart_request(language, language_runtime_);
    if (!shutdown_for_restart()) return UiRestartOutcome::cancelled;
    restart_request_ = std::move(request);
    return UiRestartOutcome::accepted;
  }

  void apply_capture_options() {
    const auto options = windows_capture_options_from_settings(settings_);
    if (capture_) capture_->set_capture_options(options);
    recording_port_->set_capture_options(options);
  }

  void initialize_recording() {
    recording_port_ = std::make_unique<WindowsRecordingPort>(files_, &recording_windows_);
    apply_capture_options();
    recording_port_->set_display_changed_handler([this] {
      QTimer::singleShot(0, &dispatch_context_, [weak = recording_displays_] {
        if (const auto watch = weak.lock()) watch->changed();
      });
    });
    recording_ = std::make_unique<RecordingOverlay>(*recording_port_, save_feedback_,
        [this](const RecordingFailure& failure) {
          if (!diagnostics_->detailed_logging())
            record_diagnostic_failure(diagnostics_.get(), "recording", failure.error);
          tray_->showMessage(QStringLiteral("SeriousShot"), recording_failure_message(failure),
                             QSystemTrayIcon::Warning);
        }, &activation_, RecordingHotkeyClockSample::now, &recording_windows_);
    recording_lifecycle_ = std::make_unique<QtRecordingLifecycle>(*recording_);
    recording_->set_diagnostics(diagnostics_);
    recording_->set_range_confirmed_handler([this](RecordingRange range) {
      SettingsPatch patch;
      patch.recording_range = range;
      const auto saved = store_->save(patch);
      if (!saved) {
        record_diagnostic_failure(diagnostics_.get(), "recording.range", saved.error());
        tray_->showMessage(QStringLiteral("SeriousShot"),
            qtTrId("settings.recording.save_failed").arg(QString::fromStdString(to_string(saved.error().code))),
            QSystemTrayIcon::Warning);
        return;
      }
      settings_.recording_range = range;
      settings_.revision = saved.value().revision;
    });
    recording_events_ = std::make_unique<WindowsRecordingSystemEvents>(
        recording_lifecycle_->interruption_handler(),
        [this](auto at) {
          if (const auto watch = recording_displays_.lock(); watch && recording_->busy())
            recording_->update_displays(watch->current(), at);
        });
    if (origin_ == WindowsLaunchOrigin::recording_smoke) return;
    recording_hotkey_.set_timestamped_handler([this](std::uint64_t tick) {
      request_recording(hotkey_time(tick));
    });
    for (const auto& candidate : recording_hotkey_candidates(settings_, input_, recording_defaults)) {
      const auto bound = recording_hotkey_.register_hotkey(candidate);
      if (bound) {
        active_recording_hotkey_ = bound.value().active_hotkey;
        if (settings_.legacy_recording_panel_hotkey || settings_.legacy_recording_toggle_hotkey) {
          SettingsPatch patch;
          patch.recording_hotkey = active_recording_hotkey_;
          const auto saved = store_->save(patch);
          if (!saved) record_diagnostic_failure(diagnostics_.get(), "recording.hotkey_migration", saved.error());
          else if (const auto current = store_->load()) settings_ = current.value();
        }
        break;
      }
      record_diagnostic_failure(diagnostics_.get(), "recording.hotkey", bound.error());
      if (bound.error().code != ErrorCode::hotkey_conflict) break;
    }
    if (active_recording_hotkey_.empty())
      tray_->showMessage(QStringLiteral("SeriousShot"), recording_shortcut_failure_message(),
                         QSystemTrayIcon::Warning);
    update_capture_action_text();
  }

  void request_recording(std::optional<HotkeyClock::time_point> pressed = {}) {
    if (!accepts_new_work() || exclusion_.blocks_recording(pressed)) return;
    auto open = [this] {
      if (recording_->busy()) return;
      resume_recording_selection();
      const SessionId session{next_session_++};
      auto watch = std::make_shared<RecordingDisplayWatch>();
      watch->service = displays_;
      watch->changed = [this] {
        if (const auto active = recording_displays_.lock(); active && recording_->selecting())
          recording_->update_displays(active->current(), RecordingClock::now());
      };
      recording_displays_ = watch;
      recording_->open(watch->current(), settings_, {session, window_catalog_.get(),
          [this, session] {
            auto displays = std::make_shared<std::vector<WindowsDisplayInfo>>();
            recording_screens(displays.get());
            window_catalog_->set_displays(std::move(displays), session, settings_window_token(settings_window_));
          }, [watch] { return watch->current(); }});
    };
    auto resume = [this] {
      if (settings_over_recording_ && settings_window_) settings_window_->hide();
      resume_recording_selection();
    };
    auto request = pressed ? recording_->prepare_hotkey(*pressed, open, resume)
                           : recording_->prepare_panel_request(open, resume);
    if (request) QTimer::singleShot(0, &dispatch_context_, [this, pressed, request = std::move(request)] {
      if (accepts_new_work() && !exclusion_.blocks_recording(pressed)) request();
    });
  }

  void resume_recording_selection() {
    if (!settings_over_recording_) return;
    settings_over_recording_ = false;
    recording_->set_settings_active(false);
  }

  bool initialize_language() {
    const auto loaded = language_runtime_.initialize(
        app_, settings_.ui_language, detect_system_ui_language);
    if (!loaded) {
      record_diagnostic_failure(diagnostics_.get(), "ui_language", loaded.error());
      std::cerr << "SeriousShot could not load its English interface resources.\n";
      print_error(loaded.error());
      if (smoke_folder_.isEmpty() && origin_ == WindowsLaunchOrigin::manual)
        QMessageBox::critical(nullptr, QStringLiteral("SeriousShot"),
                              QStringLiteral("SeriousShot could not load its English interface resources."));
      return false;
    }
    const auto &receipt = loaded.value();
    const auto name = [](UiLanguage language) {
      return language == UiLanguage::simplified_chinese ? "zh-CN" : "en";
    };
    const auto *catalog_error = receipt.catalog_error ? &*receipt.catalog_error : nullptr;
    record_diagnostic_stage(diagnostics_.get(), {}, {}, "ui_language",
        std::string("requested_") + name(receipt.requested_language),
        std::string("active_") + name(receipt.active_language), {}, catalog_error);
    if (catalog_error) {
      record_diagnostic_failure(diagnostics_.get(), "ui_language", *catalog_error);
      print_error(*catalog_error);
    }
    return true;
  }

  bool accepts_new_work() const {
    return exit_.accepting_work() && !(updater_ && updater_->barrier_active());
  }
  bool submit_export(UiCommand command,ExportSnapshot snapshot,
      ExportCompletionCoordinator::Completed completed,QWidget *source) {
    auto call=exit_.enter_call();
    if(!accepts_new_work()) {
      completed(ExportWorkflow::cancel(snapshot));
      return false;
    }
    auto anchor=SaveSuccessFeedback::capture(source);
    return completion_->submit(command,std::move(snapshot),
        [this,anchor=std::move(anchor),completed=std::move(completed)](auto result) mutable {
          save_feedback_.completed(result,std::move(anchor));
          completed(std::move(result));
        });
  }
  void open_analysis(ExportSnapshot snapshot,QtOverlayHost::AnalysisCompleted completed) {
    auto call=exit_.enter_call();
    if(!accepts_new_work()) {
      completed(Result<bool,Error>::failure({ErrorCode::operation_cancelled,
          "WindowsShell",Retryability::after_user_action,{{"reason",exit_.accepting_work()?"updater_barrier":"exit_requested"}}}));
      return;
    }
    analyzer_->open(std::move(snapshot),std::move(completed));
  }
  void finalize_exit(int code) {
    const auto confirmed = RecordingClock::now();
    (void)recording_hotkey_.unregister_hotkey();
    if (recording_lifecycle_) recording_lifecycle_->quit(
        settings_window_ ? &settings_window_->cast_join() : nullptr, confirmed, [this, code] { finish_exit(code); });
    else finish_exit(code);
  }

  void finish_exit(int code) {
    // Keep every accepted export's coordinator, ports and runtime alive while
    // drain publishes its completion callbacks. Those callbacks cannot admit
    // new work because the exit gate is already finalizing.
    executor_.drain();
    if(pinned_) pinned_->shutdown();
    (void)hotkey_.unregister_hotkey();
    if(tray_) tray_->hide();
    finish_capture();
    capture_delivery_->shell=nullptr;
    if(capture_runtime_)capture_runtime_->shutdown();
    if(preparation_)preparation_->shutdown();
    if(capture_)capture_->shutdown();
    if(analyzer_) analyzer_->shutdown();
    if(displays_) displays_->shutdown();
    app_.exit(code);
  }
  void update_capture_action_text() {
    if (recording_action_)
      recording_action_->setText(active_recording_hotkey_.empty() ? qtTrId("tray.recording")
          : qtTrId("tray.recording_with_shortcut").arg(QString::fromStdString(active_recording_hotkey_)));
    if(capture_action_) {
      capture_action_->setText(qtTrId("tray.capture_with_shortcut")
          .arg(QString::fromStdString(settings_.global_capture_hotkey)));
    }
  }
  void show_settings() {
    if(origin_ == WindowsLaunchOrigin::recording_smoke || !exit_.accepting_work() || settings_open_queued_) return;
    settings_open_queued_=true;
    // All entry points, including tray double-click, must finish menu/input
    // dispatch before restoring the window. Match the Mac shell's ordering.
    if(tray_menu_) tray_menu_->hide();
    QTimer::singleShot(0,&dispatch_context_,[this] {
      settings_open_queued_=false;
      show_settings_after_menu();
    });
  }
  void show_settings_after_menu() {
    if(!exit_.accepting_work()) return;
    if(updater_)updater_->allow_interactive_presentation();
    if(!settings_window_) {
      settings_window_=new SettingsWindow(*store_,hotkey_,folders_,input_,default_hotkey,diagnostics_folder_);
      settings_window_->cast_join().set_diagnostics(diagnostics_);
      settings_window_->set_window_activation_port(&activation_);
      settings_window_->set_language_runtime(language_runtime_);
      if (smoke_folder_.isEmpty()) settings_window_->set_restart_requester(
          [this](UiLanguage language) { return restart_application(language); });
      settings_window_->set_login_startup_port(&login_startup_);
      settings_window_->set_hidden_handler([this] {
        if (exit_.accepting_work()) resume_recording_selection();
      });
      settings_window_->set_recording_hotkey(recording_hotkey_, recording_defaults,
          active_recording_hotkey_, [this](const std::string& active) {
            active_recording_hotkey_ = active;
            update_capture_action_text();
          });
      settings_window_->set_applied([this](const SettingsSnapshot& settings){
        const bool enable_detail=!settings_.detailed_logging && settings.detailed_logging;
        settings_=settings;
        apply_capture_options();
        recording_->apply_settings(settings_);
        diagnostics_->set_detailed_logging(settings_.detailed_logging);
        recording_->set_diagnostics(diagnostics_);
        if(enable_detail){capture_->diagnostic_snapshot();preparation_->diagnostic_snapshot();}
        update_capture_action_text();
      });
    }
    if(updater_)updater_->attach(*settings_window_);
    if (recording_->busy()) {
      settings_over_recording_ = true;
      recording_->set_settings_active(true);
    }
    settings_window_->reload_and_show();
  }
  void report(const Error& error, bool log = true, bool capture_failure = false) {
    print_error(error);
    if(log) record_diagnostic_failure(diagnostics_.get(),"capture",error);
    const auto title = capture_failure ? qtTrId("tray.capture_failed")
        : /*% "SeriousShot operation failed" */ qtTrId("tray.operation_failed");
    //% "Allow screen capture in Windows Settings and try again."
    const auto guidance = qtTrId("tray.windows.capture_permission");
    const auto message = capture_failure
        ? capture_error_message(error, guidance, QString::fromStdString(settings_.global_capture_hotkey))
        : QString::fromStdString(to_string(error.code));
    tray_->showMessage(title, message, QSystemTrayIcon::Critical);
    if(!smoke_folder_.isEmpty()) QTimer::singleShot(0,&dispatch_context_,[this]{shutdown(1);});
  }
  void start_capture(std::optional<HotkeyClock::time_point> pressed = {}) {
    if (!accepts_new_work() || exclusion_.blocks_capture(pressed)) return;
    if(lifecycle_.active() || capture_->busy() || preparation_->busy()) {
      tray_->showMessage(QStringLiteral("SeriousShot"),capture_busy_message(lifecycle_.phase(),!lifecycle_.active() && (capture_->busy() || preparation_->busy())),QSystemTrayIcon::Information);return;
    }
    const SessionId session{next_session_++};
    if(!lifecycle_.begin(session)) return;
    history_navigation_ = std::make_shared<SelectionHistoryNavigation>(selection_history_);
    save_feedback_.set_capture_active(true);
    const auto runtime=capture_runtime_->handle();
    preparation_->prepare(session,[delivery=capture_delivery_,runtime,session](Result<WindowsPreparedCapture,Error> result) mutable {
      runtime->post([delivery,session,result=std::move(result)]() mutable {
        auto* shell=delivery->shell; // GUI thread only; background never reads UI pointers.
        if(!shell || !shell->lifecycle_.accepts(session) || !shell->accepts_new_work())return;
        if(!result){shell->report(result.error(),true,true);shell->finish_capture(session);return;}
        shell->prepared_capture_ready(session,std::move(result.value()));
      });
    });
  }
  void prepared_capture_ready(SessionId session,WindowsPreparedCapture prepared_capture) {
    auto displays=std::move(prepared_capture.displays);
    window_catalog_->set_displays(displays,session,settings_window_token(settings_window_));
    capture_->set_displays(displays,std::move(prepared_capture.borderless));
    const SelectionSnapshot initial{1,{}};
    std::vector<DisplayId> targets;
    std::vector<DisplayPreviewEndpoint> endpoints;
    auto input_recovery=std::make_shared<OverlayInputRecovery>();
      for(const auto& display:*displays) {
        QScreen* qt_screen=nullptr;
        for(auto* screen:QGuiApplication::screens()) {
          const auto* native_screen=screen->nativeInterface<QNativeInterface::QWindowsScreen>();
          if(native_screen && reinterpret_cast<std::uintptr_t>(native_screen->handle())==display.monitor) {qt_screen=screen;break;}
        }
      if(!qt_screen) {report({ErrorCode::display_configuration_changed,"WindowsShell",Retryability::after_recreate,{{"reason","qt_screen_not_found"}}},true,true);finish_capture();return;}
      auto* host=new QtOverlayHost(std::make_unique<WindowsQtOverlayWindow>(display),display.snapshot.id,initial,input_,input_recovery);
      host->setGeometry(qt_screen->geometry());
      const auto prepared=host->prepare_hidden_native_surface();
      if(!prepared) {host->deleteLater();report(prepared.error(),true,true);finish_capture();return;}
      host->windowHandle()->setScreen(qt_screen);
      host->set_text_rasterizer(rasterizer_,font_family_);
      host->set_background_clean_composition(executor_,windows_clean_composition());
      host->set_annotation_preview_optimization(true);
      host->set_diagnostics(diagnostics_);
      host->set_history_navigation(history_navigation_);
      host->set_finished([this,session] {finish_capture(session);});
      host->set_interaction_allowed([this,session](DisplayId id){return accepts_new_work() && lifecycle_.allows(session,id);});
      host->set_initial_gesture_changed([this,session](DisplayId id,bool begin) {
        return lifecycle_.initial_gesture(session,id,begin);
      });
      host->set_selection_established([this,session](DisplayId id) {
        if(!lifecycle_.lock(session,id)) return;
        for(auto& overlay:overlays_) if(overlay.host && overlay.display!=id) overlay.host->set_interaction_locked(true);
      });
      host->set_export_requested([this](UiCommand command,ExportSnapshot snapshot,QtOverlayHost::ExportCompleted completed,QWidget *source) {
        return submit_export(command,std::move(snapshot),exclusion_.track_screenshot_export([this,completed=std::move(completed)](auto result) mutable {
          if(!result) report(result.error(),false); // Shared completion already logged it.
          else if(const auto* file=std::get_if<FileReceipt>(&result.value().destination)) {
            std::cout<<"exported="<<file->exact_path<<" bytes="<<file->bytes_written<<'\n';
            if(!smoke_folder_.isEmpty()) smoke_completed();
          } else if((smoke_copy_ || smoke_sequence_) && std::holds_alternative<ClipboardReceipt>(result.value().destination)) {
            std::cout<<"clipboardExported=1\n";
            smoke_completed();
          }
          completed(std::move(result));
        }),source);
      },settings_);
      host->set_analysis_requested([this](auto snapshot,auto completed) {
        open_analysis(std::move(snapshot),std::move(completed));
      });
      host->set_pin_requested([this](auto snapshot,auto completed) {
        auto call=exit_.enter_call();
        if(!accepts_new_work()) {
          completed(Result<bool,Error>::failure({ErrorCode::operation_cancelled,
              "WindowsShell",Retryability::after_user_action,{{"reason",exit_.accepting_work()?"updater_barrier":"exit_requested"}}}));
          return;
        }
        pinned_->open(std::move(snapshot),[this,completed=std::move(completed)](auto result) mutable {
          const bool ready=result.has_value();
          completed(std::move(result));
          if(ready && smoke_pin()) QTimer::singleShot(500,&dispatch_context_,[this]{smoke_save_pin();});
        });
      });
      auto presenter=WindowsD3DPreviewPresenter::create(host->native_surface(),display,diagnostics_,host->native_magnifier_surface());
      if(!presenter) {host->deleteLater();report(presenter.error(),true,true);finish_capture();return;}
      host->set_magnifier_card(presenter.value());
      targets.push_back(display.snapshot.id);
      endpoints.push_back({display.snapshot.id,presenter.value()});
      overlays_.push_back({display.snapshot.id,host,presenter.value()});
    }
    catalog_=std::make_shared<WindowsDisplayCatalogPort>(displays);
    preview_=std::make_shared<MultiDisplayPreviewPresenterPort>(std::move(endpoints),capture_runtime_->handle());
    session_=std::make_shared<CaptureSession>(catalog_,capture_,preview_,window_catalog_,diagnostics_,capture_runtime_->handle());
    session_->begin({session,OperationId{1},FrameId{session.value},std::move(targets),initial},
        [this,session](Result<CaptureReadyPayload,Error> result) mutable {
      capture_runtime_->handle()->post([this,session,result=std::move(result)]() mutable {
        if(!lifecycle_.accepts(session)) return;
        if(!result) {report(result.error(),false,true);finish_capture(session);return;}
        if(!lifecycle_.ready(result.value().present_receipt)) {finish_capture(session);return;}
        capture_hotkey_pause_.suspend(hotkey_, input_, hotkey_.active_hotkey(), diagnostics_.get());
        recording_hotkey_pause_.suspend(recording_hotkey_, input_, recording_hotkey_.active_hotkey(), diagnostics_.get());
        auto sequence=std::make_shared<std::atomic_uint64_t>(result.value().present_receipt.operation_id.value+1U);
        std::vector<QtOverlayHost*> desktop_hosts;
        for(auto& overlay:overlays_) if(overlay.host) {
          overlay.host->activate_capture(result.value(),overlay.presenter,sequence);
          desktop_hosts.push_back(overlay.host.data());
        }
        DesktopOverlaySession::attach(desktop_hosts,diagnostics_.get(),session,
                                      result.value().present_receipt.operation_id);
        std::cout<<"captureReady=1 displays="<<overlays_.size()<<'\n';
        if(!smoke_folder_.isEmpty()) QTimer::singleShot(150,&dispatch_context_,[this]{smoke_check_magnifier();});
      });
    });
  }
  // Explicit diagnostic mode only. Exercise PNG save -> JPEG copy -> PNG copy
  // through the same settings workflow and fresh capture snapshots, in an
  // isolated directory. Normal startup and production logging are unchanged.
  void smoke_completed() {
    if(smoke_sequence_ && ++smoke_step_<3) {
      QTimer::singleShot(150,&dispatch_context_,[this] {
        const auto format=smoke_step_==1?SaveFormat::ultra_hdr_jpeg:SaveFormat::png_display_p3_dual_range;
        const auto changed=SettingsWorkflow::change_save_format(format,*store_);
        if(!changed) {report(changed.error());return;}
        const auto loaded=store_->load();
        if(!loaded) {report(loaded.error());return;}
        settings_=loaded.value();
        start_capture();
      });
    } else {
      smoke_exported_=true;QTimer::singleShot(50,&dispatch_context_,[this]{shutdown();});
    }
  }
  void smoke_check_magnifier(int attempt=0) {
    if(overlays_.empty() || !overlays_.front().host) {shutdown(1);return;}
    auto* host=overlays_.front().host.data();
    if(attempt==0) {
      const auto scale=host->devicePixelRatioF();
      SendMessageW(static_cast<HWND>(host->native_surface()),WM_MOUSEMOVE,0,
          MAKELPARAM(qRound(120*scale),qRound(120*scale)));
    }
    // Real pointer events may move the active magnifier to another display.
    for(const auto& overlay:overlays_)
      if(overlay.host && overlay.host->magnifier_preview().visible) {
        host=overlay.host.data();break;
      }
    const auto values=host->findChildren<QLabel*>("magnifierScalarValue");
    const bool has_numbers=values.size()==7 && std::all_of(values.begin(),values.end(),[](auto* label) {
      bool valid=false;label->text().toDouble(&valid);return valid;
    });
    if(host->magnifier_preview().visible && has_numbers) {
      std::cout<<"smokeMagnifierReadings=success";
      for(auto* value:values) std::cout<<' '<<value->text().toStdString();
      std::cout<<'\n';
      // Optional visual diagnostics only; normal captures retain exclusion.
      if(!qEnvironmentVariableIsSet("HDRSHOT_SMOKE_MAGNIFIER_IMAGES")) {
        smoke_select_and_save();return;
      }
      SetWindowDisplayAffinity(static_cast<HWND>(host->native_surface()),WDA_NONE);
      SetWindowDisplayAffinity(reinterpret_cast<HWND>(host->winId()),WDA_NONE);
      SetWindowDisplayAffinity(static_cast<HWND>(host->native_magnifier_surface()),WDA_NONE);
      QTimer::singleShot(300,&dispatch_context_,[this,guard=QPointer<QtOverlayHost>(host)] {
        if(!guard) {shutdown(1);return;}
        auto* panel=guard->findChild<QWidget*>("captureMagnifierPanel");
        if(!panel) {shutdown(1);return;}
        const auto scale=guard->devicePixelRatioF();
        RECT rect{};
        if(!GetWindowRect(static_cast<HWND>(guard->native_magnifier_surface()),&rect)) {shutdown(1);return;}
        // Desktop observation does not render the hidden Qt panel or read its backing store.
        const auto origin=guard->screen()->geometry().topLeft();
        guard->screen()->grabWindow(0).toImage().copy(QRect(
            rect.left-qRound(origin.x()*scale),rect.top-qRound(origin.y()*scale),
            rect.right-rect.left,rect.bottom-rect.top))
            .save(smoke_folder_+QStringLiteral("/magnifier-screen.png"));
        smoke_select_and_save();
      });
      return;
    }
    if(attempt>=100) {
      const auto counts=host->magnifier_counters();
      std::cerr<<"smokeMagnifierReadings=failed requested="<<counts.requested
        <<" readbacks="<<counts.readbacks<<" delivered="<<counts.delivered
        <<" visible="<<host->magnifier_preview().visible<<" labels="<<values.size()<<'\n';
      shutdown(1);return;
    }
    QTimer::singleShot(50,&dispatch_context_,[this,attempt]{smoke_check_magnifier(attempt+1);});
  }
  void smoke_select_and_save() {
    if(overlays_.empty() || !overlays_.front().host) {shutdown(1);return;}
    auto* host=overlays_.front().host.data();
    for(auto* child:host->children()) if(auto* editor=dynamic_cast<OverlayEditorWidget*>(child)) {
      const auto surface=static_cast<HWND>(host->native_surface());
      const auto scale=host->devicePixelRatioF();
      const auto point=[scale](int x,int y) {return MAKELPARAM(static_cast<int>(x*scale),static_cast<int>(y*scale));};
      SendMessageW(surface,WM_LBUTTONDOWN,MK_LBUTTON,point(80,80));
      SendMessageW(surface,WM_MOUSEMOVE,MK_LBUTTON,point(400,250));
      SendMessageW(surface,WM_LBUTTONUP,0,point(400,250));
      if(smoke_pin()) {
        auto *pin=editor->findChild<QToolButton *>("actionPinScreenshot");
        if(!pin || !pin->isVisible()) {shutdown(1);return;}
        pin->click();return;
      }
      const bool copy=smoke_copy_ || (smoke_sequence_ && smoke_step_>0);
      QKeyEvent save(QEvent::KeyPress,copy?Qt::Key_Return:Qt::Key_S,
          copy?Qt::NoModifier:Qt::ControlModifier);
      QApplication::sendEvent(editor,&save);return;
    }
    shutdown(1);
  }
  bool smoke_pin() const {
    return !smoke_folder_.isEmpty() && qEnvironmentVariableIsSet("HDRSHOT_SMOKE_PIN");
  }
  void smoke_save_pin() {
    if(!overlays_.empty() || !pinned_->has_windows() || !settings_window_ || !settings_window_->isVisible()) {
      std::cerr<<"smokePinnedLifecycle=failed\n";shutdown(1);return;
    }
    for(auto *widget:QApplication::topLevelWidgets()) {
      auto *pin=dynamic_cast<PinnedScreenshotWindow *>(widget);
      if(!pin || pin->is_closed())continue;
      if(pin->findChild<QLabel *>("pinStatus")->isVisible()) {
        std::cerr<<"smokePinnedPresentation=failed\n";shutdown(1);return;
      }
      std::cout<<"smokePinnedLifecycle=success settingsVisible=1\n";
      pin->source_view()->zoom_at({100,100},2.);
      pin->findChild<QToolButton *>("pinSave")->click();return;
    }
    shutdown(1);
  }
  void finish_capture(SessionId expected={}) {
    if(expected.value==0) expected=lifecycle_.id();
    if(!lifecycle_.finish(expected)) return;
    capture_released_at_ = GetTickCount64();
    exclusion_.screenshot_released();
    if(preparation_)preparation_->cancel(expected);
    if(session_) session_->cancel(expected,OperationId{1});
    for(auto& overlay:overlays_) if(overlay.host) {overlay.host->hide();overlay.host->deleteLater();}
    session_.reset();preview_.reset();overlays_.clear();catalog_.reset();
    history_navigation_.reset();
    if (exit_.accepting_work()) {
      if (!capture_hotkey_pause_.restore(hotkey_, settings_.global_capture_hotkey, diagnostics_.get()))
        tray_->showMessage(qtTrId("tray.windows.shortcut_unavailable"), qtTrId("tray.windows.change_shortcut"));
      if (!recording_hotkey_pause_.restore(recording_hotkey_, active_recording_hotkey_, diagnostics_.get())) {
        active_recording_hotkey_.clear();
        tray_->showMessage(QStringLiteral("SeriousShot"), recording_shortcut_failure_message());
      }
    }
    save_feedback_.set_capture_active(false);
    std::cout<<"captureSessionReturnedToResident=1\n";
  }
  QApplication& app_;
  QObject dispatch_context_;
  std::optional<QtApplicationRestartRequest>& restart_request_;
  QtUiLanguageRuntime language_runtime_;
  WindowsLaunchOrigin origin_;
  WindowsLoginStartupPort login_startup_{[] {
    WindowsLoginStartupContext context;
    if(update::isolated_testing(update::compiled_trust())) {
      context.item_basename=QStringLiteral("SeriousShot.Testing.T72.01a18db2.lnk");
      context.ownership_marker=QStringLiteral("SeriousShot Testing T72 01a18db2 managed login startup v1");
    }
    return context;
  }()};
  QString smoke_folder_;
  bool smoke_copy_{};
  bool smoke_sequence_{};
  unsigned smoke_step_{};
  bool smoke_exported_{};
  QSystemTrayIcon* tray_{};
  QMenu* tray_menu_{};
  QAction* capture_action_{};
  std::unique_ptr<update::Runtime> updater_;
  SettingsWindow* settings_window_{};
  bool settings_open_queued_{};
  bool require_idle_exit_{};
  WindowsExitCoordinator exit_;
  WindowsQtWindowActivation activation_;
  WindowsQtInputPlatformAdapter input_;
  WindowsGlobalHotkeyPort hotkey_;
  OverlayHotkeyPause capture_hotkey_pause_, recording_hotkey_pause_;
  std::optional<std::uint64_t> capture_released_at_;
  WindowsFileStorePort files_;
  WindowsClipboardPort clipboard_;
  WindowsFileDialogPort dialog_;
  WindowsClockPort clock_;
  QtFolderOpenerPort folders_;
  std::unique_ptr<QtSettingsStorePort> store_;
  SettingsSnapshot settings_;
  std::shared_ptr<DiagnosticsPort> diagnostics_;
  std::shared_ptr<WindowsDisplayStateService> displays_;
  std::string diagnostics_folder_;
  std::shared_ptr<FreeTypeTextRasterizerPort> rasterizer_;
  std::string font_family_;
  int font_id_{-1};
  WindowsLinearP3RangeProbe range_;
  std::unique_ptr<WindowsD3DExportPixelProcessor> pixels_;
  LibUltraHdrEncoder encoder_;
  QtExportTaskExecutor executor_;
  std::unique_ptr<ExportCompletionCoordinator> completion_;
  SaveSuccessFeedback save_feedback_{nullptr, {}, reveal_windows_saved_file};
  std::shared_ptr<SelectionHistory> selection_history_;
  std::shared_ptr<SelectionHistoryNavigation> history_navigation_;
  std::unique_ptr<WindowsQtAnalyzerController> analyzer_;
  std::unique_ptr<QtPinnedScreenshotController> pinned_;
  std::unique_ptr<QtCaptureRuntime> capture_runtime_;
  struct CaptureDelivery {WindowsApplicationShell* shell;};
  std::shared_ptr<CaptureDelivery> capture_delivery_=std::make_shared<CaptureDelivery>(CaptureDelivery{this});
  std::unique_ptr<WindowsCapturePreparationOwner> preparation_;
  CaptureInteractionSession lifecycle_;
  std::uint64_t next_session_{1};
  std::vector<Overlay> overlays_;
  std::shared_ptr<WindowsDisplayCatalogPort> catalog_;
  std::shared_ptr<WindowsWindowCatalogPort> window_catalog_=std::make_shared<WindowsWindowCatalogPort>();
  std::shared_ptr<WindowsCapturePort> capture_;
  std::shared_ptr<MultiDisplayPreviewPresenterPort> preview_;
  std::shared_ptr<CaptureSession> session_;
  QAction* recording_action_{};
  WindowsGlobalHotkeyPort recording_hotkey_;
  std::string active_recording_hotkey_;
  bool settings_over_recording_{};
  WindowsRecordingWindows recording_windows_;
  std::weak_ptr<RecordingDisplayWatch> recording_displays_;
  std::unique_ptr<WindowsRecordingPort> recording_port_;
  std::unique_ptr<RecordingOverlay> recording_;
  std::unique_ptr<QtRecordingLifecycle> recording_lifecycle_;
  std::unique_ptr<WindowsRecordingSystemEvents> recording_events_;
  QtCaptureRecordingExclusion exclusion_{
      [this](auto pressed) {
        return lifecycle_.active() || session_ || capture_->busy(pressed) || preparation_->busy(pressed);
      },
      [this](auto pressed) { return recording_ && recording_->busy(pressed); }};
};
}
int run_windows_cast_worker(int argc, char** argv);

int main(int argc,char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--cast-worker") {
    // Internal mode has a fixed entry point. Never forward a caller's script or search path.
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return 2;
    path.resize(length);
    const auto slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos || !SetCurrentDirectoryW((path.substr(0, slash + 1) + L"cast").c_str()))
      return 2;
    char isolated[] = "-I", no_cache[] = "-B", unbuffered[] = "-u", command[] = "-c";
    char worker[] = "import sys,runpy,os;sys.path[:0]=[os.getcwd(),os.path.abspath('packages')];"
                    "runpy.run_path('worker.py',run_name='__main__')";
    char* args[] = {argv[0], isolated, no_cache, unbuffered, command, worker, nullptr};
    return run_windows_cast_worker(6, args);
  }
  std::cout<<std::unitbuf;std::cerr<<std::unitbuf;
  std::vector<std::string_view> raw_arguments;
  for(int i=1;i<argc;++i)raw_arguments.emplace_back(argv[i]);
  const auto restart_launch=parse_application_restart_arguments(raw_arguments);
  if(!restart_launch){print_error(restart_launch.error());return 2;}
  if(restart_launch.value())raw_arguments.clear();
  const auto launch=parse_windows_launch_options(raw_arguments);
  if(!launch){print_error(launch.error());return 2;}
  const bool smoke_argument=argc>=2 &&
      (std::string_view(argv[1])=="--smoke" || std::string_view(argv[1])=="--smoke-copy" ||
       std::string_view(argv[1])=="--smoke-sequence");
  const auto arguments=smoke_argument?std::vector<std::string_view>{}:launch.value().capture_arguments;
  const auto command=parse_capture_command(arguments);
  if(!command) {print_error(command.error());std::cerr<<capture_command_help();return 2;}
  if(command.value().mode==CaptureCommandMode::help) {
    std::cout<<capture_command_help();return 0;
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  QApplication app(argc,argv);
  app.setOrganizationName(QStringLiteral("Overdrive"));
  app.setApplicationName(QStringLiteral("SeriousShot"));
  app.setApplicationDisplayName(QStringLiteral("SeriousShot"));
  app.setWindowIcon(windows_application_icon());
  app.setQuitOnLastWindowClosed(false);
  if(command.value().mode!=CaptureCommandMode::gui)
    return run_windows_capture_cli(app,command.value());
  const bool smoke_copy=argc==3 && std::string_view(argv[1])=="--smoke-copy";
  const bool smoke_sequence=argc==3 && std::string_view(argv[1])=="--smoke-sequence";
  const bool recording_smoke = launch.value().origin == WindowsLaunchOrigin::recording_smoke;
  const bool smoke=recording_smoke || smoke_copy || smoke_sequence || (argc==3 && std::string_view(argv[1])=="--smoke");
  QString smoke_folder;
  if (recording_smoke) {
    if (!launch.value().create_recording_smoke_folder()) {
      std::cerr << "--smoke-recording requires a new directory under an existing parent\n";
      return 2;
    }
    smoke_folder = launch.value().recording_smoke_folder;
  } else if (smoke) {
    smoke_folder = QFileInfo(QString::fromUtf8(argv[2])).absoluteFilePath();
    if (!QDir().mkpath(smoke_folder) || QFileInfo::exists(smoke_folder+QStringLiteral("/settings.ini"))) return 2;
  }
  const auto instance_name=update::isolated_testing(update::compiled_trust())?
      QStringLiteral("Local\\Overdrive.SeriousShot.Desktop.Testing"):
      QStringLiteral("Local\\Overdrive.SeriousShot.Desktop");
  WindowsQtWindowActivation restart_activation;
  const HANDLE instance=smoke?nullptr:CreateMutexW(nullptr,FALSE,reinterpret_cast<LPCWSTR>(instance_name.utf16()));
  if(!smoke && (!instance || GetLastError()==ERROR_ALREADY_EXISTS)) {
    const bool already_running=instance!=nullptr;
    if(instance) CloseHandle(instance);
    if(restart_launch.value()) {
      show_application_restart_failure(*restart_launch.value(),already_running,restart_activation);
      return 1;
    }
    return 0;
  }
  if(!smoke) {
    const auto recovery=update::windows_begin_startup_recovery({},launch.value().origin==WindowsLaunchOrigin::login);
    if(!recovery || recovery.value()) {
      if(!recovery)print_error(recovery.error());
      if(instance)CloseHandle(instance);
      if(!recovery && restart_launch.value())
        show_application_restart_failure(*restart_launch.value(),false,restart_activation);
      return recovery?0:1;
    }
  }
  std::optional<QtApplicationRestartRequest> restart_request;
  int result=1;
  bool startup_ready=false;
  { WindowsApplicationShell shell(app,restart_request,smoke_folder,smoke_copy,smoke_sequence,launch.value().origin);
    if(shell.initialize()) {startup_ready=true;result=app.exec();} }
  if(instance) CloseHandle(instance);
  if(restart_request) return relaunch_application(*restart_request,restart_activation);
  if(restart_launch.value() && !startup_ready)
    show_application_restart_failure(*restart_launch.value(),false,restart_activation);
  return result;
}

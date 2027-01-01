#include "platform/qt/qt_application_restart.hpp"
#include "platform/ui_language.hpp"
#include "platform/qt/qt_recording_lifecycle.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "platform/macos/macos_login_startup_port.hpp"
#include "platform/macos/macos_launch_origin.hpp"
#include "platform/macos/macos_quit_filter.hpp"
#include "platform/macos/update/macos_sparkle.hpp"
#include "platform/qt/qt_gui_instance_guard.hpp"
#include "platform/macos/macos_magnifier_card_presenter.hpp"
#include "platform/qt/update/qt_update_runtime.hpp"
#include "platform/qt/update/application_paths.hpp"
#include "application/export_completion_coordinator.hpp"
#include "platform/macos/macos_qt_analyzer_controller.hpp"
#include "platform/macos/macos_qt_pinned_screenshot.hpp"
#include "platform/macos/macos_qt_save_feedback_window.hpp"
#include "platform/macos/macos_capture_cli.hpp"
#include "platform/macos/macos_qt_overlay_window.hpp"
#include "platform/macos/macos_qt_overlay_text_input.hpp"
#include "platform/macos/macos_qt_nonactivating_window.hpp"
#include "platform/macos/macos_qt_status_menu.hpp"
#include "ui/qt/qt_overlay_host.hpp"
#include "platform/qt/qt_selection_history.hpp"
#include "ui/qt/overlay_hotkey_pause.hpp"
#include "platform/macos/macos_qt_window_activation.hpp"
#include "platform/qt/qt_export_task_executor.hpp"
#include "application/capture_session.hpp"
#include "platform/macos/macos_window_catalog.hpp"
#include "application/capture_interaction_session.hpp"
#include "ui/qt/capture_error_message.hpp"
#include "platform/qt/qt_capture_runtime.hpp"
#include "platform/qt/qt_capture_recording_exclusion.hpp"
#include "application/export_workflow.hpp"
#include "application/multi_display_preview_presenter.hpp"
#include "application/settings_workflow.hpp"
#include "adapters/shared/libultrahdr_encoder.hpp"
#include "domain/annotation/annotation_document.hpp"
#include "domain/geometry/selection_model.hpp"
#include "platform/macos/macos_capture_ports.hpp"
#include "platform/macos/macos_export_ports.hpp"
#include "platform/macos/macos_global_hotkey_port.hpp"
#include "platform/macos/macos_recording_port.hpp"
#include "ui/qt/recording_overlay.hpp"
#include "ui/qt/cast_join.hpp"
#include "platform/macos/macos_metal_export_pixel_processor.hpp"
#include "platform/macos/macos_qt_input_platform_adapter.hpp"
#include "platform/macos/macos_preview_presenter_port.hpp"
#include "platform/freetype/freetype_text_rasterizer_port.hpp"
#include "ports/annotation_font_contract.hpp"
#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "core/build_metadata.hpp"
#include "platform/qt/qt_folder_opener_port.hpp"
#include "platform/qt/qt_settings_store_port.hpp"
#include "ui/qt/overlay_editor_widget.hpp"
#include "ui/qt/settings_window.hpp"
#include "ui/qt/save_success_feedback.hpp"

#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <QApplication>
#include <QCursor>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QIcon>
#include <QKeyEvent>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPixmap>
#include <QPointer>
#include <QResizeEvent>
#include <QScreen>
#include <QStandardPaths>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>
#include <QWindow>
#include <QtGui/qscreen_platform.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <limits>
#include <optional>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

constexpr const char* kDefaultGlobalHotkey = "Command+Shift+2";

std::optional<std::uint64_t> settings_window_token(QWidget* window) {
  if (!window || !window->isWindow() || !window->isVisible() || window->isMinimized() ||
      QGuiApplication::platformName() != "cocoa" || !window->internalWinId()) return {};
  NSView* view = (__bridge NSView*)(void*)window->internalWinId();
  if (!view || ![view isKindOfClass:NSView.class] || !view.window) return {};
  const auto number = view.window.windowNumber;
  if (number <= 0 || static_cast<unsigned long long>(number) >
      std::numeric_limits<CGWindowID>::max()) return {};
  return static_cast<std::uint64_t>(number);
}

std::uint32_t display_id(NSScreen* screen) {
  const auto key = NSDeviceDescriptionKey(@"NSScreenNumber");
  NSNumber* number = screen.deviceDescription[key];
  return number == nil ? 0U : number.unsignedIntValue;
}

QScreen* find_qt_screen(const std::uint32_t target_display_id) {
  for (QScreen* screen : QGuiApplication::screens()) {
    auto* cocoa = screen->nativeInterface<QNativeInterface::QCocoaScreen>();
    if (cocoa != nullptr && display_id(cocoa->nativeScreen()) == target_display_id) {
      return screen;
    }
  }
  return nullptr;
}

void print_error(const hdrshot::Error& error) {
  std::cerr << hdrshot::to_string(error.code);
  for (const auto& [key, value] : error.safe_context) {
    std::cerr << ' ' << key << '=' << value;
  }
  std::cerr << '\n';
}

using QtOverlayHost = hdrshot::QtOverlayHost;

struct DisplayOverlayRuntime {
  hdrshot::DisplayId display_id{};
  QtOverlayHost* host{};
  std::shared_ptr<hdrshot::MacMetalEdrPresenter> native_presenter;
  std::shared_ptr<hdrshot::MacPreviewPresenterPort> preview;
};

const hdrshot::RecordingHotkeyDefaults recording_hotkey_defaults{
    "Command+Shift+9", "Command+Shift+8"};

class MacApplicationShell final {
 public:
  MacApplicationShell(QApplication& app,
      std::optional<hdrshot::QtApplicationRestartRequest>& restart_request)
      : app_(app), restart_request_(restart_request),
        hotkey_(std::make_unique<hdrshot::MacGlobalHotkeyPort>()),
        export_executor_(dispatch_context_),
        save_feedback_(nullptr, hdrshot::configure_macos_save_feedback_window, hdrshot::reveal_macos_saved_file),
        clipboard_(std::make_shared<hdrshot::MacClipboardPort>()),
        file_store_(std::make_shared<hdrshot::PosixFileStorePort>()),
        file_dialog_(std::make_shared<hdrshot::MacFileDialogPort>()),
        clock_(std::make_shared<hdrshot::MacClockPort>()),
        folder_opener_(std::make_unique<hdrshot::QtFolderOpenerPort>()) {}

  ~MacApplicationShell() {
    shutting_down_ = true;
    app_.removeEventFilter(&quit_filter_);
    if (recording_lock_observer_) [NSDistributedNotificationCenter.defaultCenter removeObserver:recording_lock_observer_];
    if (recording_sleep_observer_) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:recording_sleep_observer_];
    if (recording_app_observer_) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:recording_app_observer_];
    if (recording_display_observer_) [NSNotificationCenter.defaultCenter removeObserver:recording_display_observer_];
    updater_.reset();
    recording_lifecycle_.reset();
    if (tray_menu_) tray_menu_->hide();
    tray_menu_panel_.reset();
    if (settings_window_) settings_window_->hide();
    settings_activation_.detach();
    delete settings_window_;
    if (tray_) tray_->setContextMenu(nullptr);
    delete tray_;
    delete tray_menu_;
  }

  [[nodiscard]] bool initialize() {
    const auto paths = hdrshot::update::application_paths(
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation),
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) +
            QStringLiteral("/settings.ini"),
        QStandardPaths::writableLocation(QStandardPaths::PicturesLocation) +
            QStringLiteral("/SeriousShot"),
        hdrshot::update::compiled_trust());
    diagnostics_folder_ = QDir(paths.data).filePath(QStringLiteral("logs")).toStdString();
    auto session_log = std::make_shared<hdrshot::QtSessionDiagnosticsPort>(diagnostics_folder_);
    const auto log_started = session_log->start(std::string(hdrshot::build_timestamp()), "macOS");
    if (!log_started) print_error(log_started.error());
    diagnostics_ = std::move(session_log);
    save_feedback_.set_diagnostics(diagnostics_.get());
    selection_history_ = hdrshot::open_selection_history(paths.data, diagnostics_);
    capture_ = std::make_shared<hdrshot::MacCapturePort>(diagnostics_);
    settings_store_ = std::make_unique<hdrshot::QtSettingsStorePort>(
        paths.config.toStdString(), kDefaultGlobalHotkey, paths.pictures.toStdString());
    const auto loaded = settings_store_->load();
    if (!loaded) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "startup", loaded.error());
      std::cerr << "Settings load failed: ";
      print_error(loaded.error());
      return false;
    }
    settings_ = loaded.value();
    diagnostics_->set_detailed_logging(settings_.detailed_logging);
    if (!initialize_language()) return false;
    record_runtime_environment();
    auto export_processor = hdrshot::MacMetalExportPixelProcessor::create();
    if (!export_processor) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "startup", export_processor.error());
      std::cerr << "Metal export processor creation failed: ";
      print_error(export_processor.error());
      return false;
    }
    export_pixel_processor_ =
        std::shared_ptr<hdrshot::MacMetalExportPixelProcessor>(
            std::move(export_processor.value()));
    ultra_hdr_encoder_ = std::make_shared<hdrshot::LibUltraHdrEncoder>();

    constexpr const char* font_identity = hdrshot::annotation_font::identity;
    const auto font_path = QCoreApplication::applicationDirPath() +
        QStringLiteral("/assets/fonts/NotoSansSC-VF.ttf");
    text_rasterizer_ = std::make_shared<hdrshot::FreeTypeTextRasterizerPort>(
        font_path.toStdString(), font_identity);
    const auto font_id = QFontDatabase::addApplicationFont(font_path);
    const auto families = QFontDatabase::applicationFontFamilies(font_id);
    if (font_id < 0 || families.isEmpty()) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "startup",
          hdrshot::Error{hdrshot::ErrorCode::invalid_input, "font", hdrshot::Retryability::never, {}});
      std::cerr << "Qt text editor font registration failed path="
                << font_path.toStdString() << '\n';
      return false;
    }
    text_editor_font_family_ = families.front().toStdString();

    completion_ = std::make_unique<hdrshot::ExportCompletionCoordinator>(
        hdrshot::ExportCompletionPorts{
            *file_store_, *file_dialog_, *clipboard_, *clock_, export_executor_,
            text_rasterizer_.get(), export_pixel_processor_.get(),
            export_pixel_processor_.get(), ultra_hdr_encoder_.get(), export_pixel_processor_.get()},
        [this](bool active, hdrshot::DisplayId display) {
          set_capture_overlays_system_dialog_active(active, display);
        }, hdrshot::ExportCompletionCoordinator::Event{}, diagnostics_.get());
    analyzer_ = std::make_unique<hdrshot::MacQtAnalyzerController>(dispatch_context_,
        [this](auto command, auto snapshot, auto completed, QWidget *source) {
          return request_export(command, std::move(snapshot), std::move(completed), source);
        }, [this] { return settings_; }, [this](std::string preferences) {
          const auto saved = hdrshot::SettingsWorkflow::save_analyzer_preferences(
              std::move(preferences), settings_, *settings_store_);
          if (!saved) hdrshot::record_diagnostic_failure(
              diagnostics_.get(), "analysis.preferences", saved.error());
        }, diagnostics_);
    pinned_ = std::make_unique<hdrshot::QtPinnedScreenshotController>(
        dispatch_context_, hdrshot::prepare_macos_pinned_screenshot,
        hdrshot::make_macos_pinned_window_port(),
        [this](auto command, auto snapshot, auto completed, QWidget *source) {
          return request_export(command, std::move(snapshot), std::move(completed), source);
        }, [this](auto snapshot, auto completed) {
          analyzer_->open(std::move(snapshot), std::move(completed));
        }, [this] { return settings_; }, diagnostics_);
    create_tray();
    hotkey_->set_timestamped_handler([this](double event_time) {
      const auto press = hdrshot::mac_hotkey_press_time(event_time);
      if (!press || !capture_trigger_allowed(*press)) return;
      hdrshot::record_diagnostic_stage(diagnostics_.get(), {}, {},
          "trigger", "hotkey_callback", "received", {{"source", "hotkey"}});
      if (report_busy_capture_trigger("hotkey")) return;
      capture_runtime_.handle()->post([this, pressed = *press] {
        start_capture("hotkey", pressed);
      });
    });
    const auto registered = hotkey_->register_hotkey(settings_.global_capture_hotkey);
    if (!registered) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "hotkey", registered.error());
      std::cerr << "Global hotkey registration failed: ";
      print_error(registered.error());
      tray_->showMessage(
          /*% "SeriousShot shortcut unavailable" */ qtTrId("tray.macos.shortcut_unavailable"),
          /*% "Open Settings from the menu bar and change the capture shortcut." */ qtTrId("tray.macos.change_shortcut"),
          QSystemTrayIcon::Warning,
          5000);
    } else {
      hotkey_registered_ = true;
    }

    initialize_recording();
    std::cout << "appShellReady=1 hotkey=" << settings_.global_capture_hotkey
              << " settingsPath=" << paths.config.toStdString() << '\n';
    auto update_native = hdrshot::update::native_installer();
    auto update_identity = hdrshot::update::runtime_identity(update_native->install_identity());
    updater_ = std::make_unique<hdrshot::update::Runtime>(
        std::move(update_identity), std::move(update_native), [this] { return restart_busy(); },
        [this] { return shutdown(true); }, nullptr, hdrshot::update::make_macos_sparkle_driver());
    updater_->set_interactive_presentation_enabled(false);
    updater_->start();
    return true;
  }

  void launch_ready(hdrshot::MacLaunchOrigin origin) {
    std::cout << "launchOrigin=" << (origin == hdrshot::MacLaunchOrigin::login ? "login" : "manual") << '\n';
    if (origin == hdrshot::MacLaunchOrigin::manual) show_settings();
  }

  bool shutdown(bool require_idle = false) {
    if (shutting_down_ || close_confirmation_active_ || (updater_ && updater_->quit_blocked()))
      return false;
    close_confirmation_active_ = true;
    const auto confirm = [this] { return !analyzer_ || analyzer_->close_windows(); };
    const bool can_close = recording_lifecycle_
        ? recording_lifecycle_->confirm_exit(require_idle, confirm) : confirm();
    close_confirmation_active_ = false;
    if (!can_close) return false;
    const auto confirmed_at = hdrshot::RecordingClock::now();
    shutting_down_ = true;
    if (recording_lifecycle_) {
      recording_lifecycle_->quit(settings_window_ ? &settings_window_->cast_join() : nullptr, confirmed_at, [this] {
        recording_shutdown_ready_ = true;
        complete_shutdown();
      });
    } else {
      recording_shutdown_ready_ = true;
    }
    // Dismiss the popup while Qt can still handle the native panel losing key.
    if (tray_menu_) tray_menu_->hide();
    recording_activation_.cancel_pending_mouse_stop_focus();
    if (hotkey_registered_ && !capture_hotkey_pause_.paused()) {
      const auto unregistered = hotkey_->unregister_hotkey();
      if (!unregistered) {
        std::cerr << "Global hotkey unregister failed: ";
        print_error(unregistered.error());
      }
      hotkey_registered_ = false;
    }
    if (tray_ != nullptr) {
      tray_->hide();
    }
    finish_capture({}, true);
    if (pinned_) pinned_->shutdown();
    if (analyzer_) analyzer_->shutdown();
    export_executor_.drain();
    export_shutdown_ready_ = true;
    complete_shutdown();
    return true;
  }

 private:
  void complete_shutdown() {
    if (!recording_shutdown_ready_ || !export_shutdown_ready_) return;
    quit_filter_.queue_exit();
  }

  void initialize_recording() {
    recording_port_ = hdrshot::make_macos_recording_port(*file_store_, &recording_exclusions_);
    recording_ = std::make_unique<hdrshot::RecordingOverlay>(*recording_port_, save_feedback_,
        [this](const hdrshot::RecordingFailure& failure) {
          // Detailed mode already has one validated result with its attempt,
          // including the distinction between a saved prefix and a failure.
          if (!diagnostics_->detailed_logging())
            hdrshot::record_diagnostic_failure(diagnostics_.get(), "recording", failure.error);
          if (tray_) tray_->showMessage(QStringLiteral("SeriousShot"),
              hdrshot::recording_failure_message(failure), QSystemTrayIcon::Warning);
        }, &recording_activation_, hdrshot::RecordingHotkeyClockSample::now, &recording_windows_);
    recording_lifecycle_ = std::make_unique<hdrshot::QtRecordingLifecycle>(*recording_);
    recording_->set_diagnostics(diagnostics_);
    recording_->set_range_confirmed_handler([this](hdrshot::RecordingRange range) {
      hdrshot::SettingsPatch patch;
      patch.recording_range = range;
      const auto saved = settings_store_->save(patch);
      if (!saved) {
        hdrshot::record_diagnostic_failure(diagnostics_.get(), "recording.range", saved.error());
        if (tray_) tray_->showMessage(QStringLiteral("SeriousShot"),
            qtTrId("settings.recording.save_failed").arg(QString::fromStdString(hdrshot::to_string(saved.error().code))),
            QSystemTrayIcon::Warning);
        return;
      }
      settings_.recording_range = range;
      settings_.revision = saved.value().revision;
    });
    recording_hotkey_.set_timestamped_handler([this](double event_time) {
      const auto press = hdrshot::mac_hotkey_press_time(event_time);
      if (!press || !recording_trigger_allowed(*press)) return;
      dispatch_recording_request(recording_->prepare_hotkey(*press,
          [this] { open_recording(); }, [this] { return_from_recording_settings(); }), *press);
    });
    for (const auto& candidate : hdrshot::recording_hotkey_candidates(settings_, input_platform_, recording_hotkey_defaults)) {
      const auto bound = recording_hotkey_.register_hotkey(candidate);
      if (bound) {
        active_recording_hotkey_ = bound.value().active_hotkey;
        migrate_recording_hotkey();
        break;
      }
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "recording.hotkey", bound.error());
      if (bound.error().code != hdrshot::ErrorCode::hotkey_conflict) break;
    }
    if (active_recording_hotkey_.empty() && tray_)
      tray_->showMessage(QStringLiteral("SeriousShot"), hdrshot::recording_shortcut_failure_message(),
          QSystemTrayIcon::Warning);
    app_.installEventFilter(&quit_filter_);
    const auto seal_recording = recording_lifecycle_->interruption_handler();
    void (^interrupt)(NSNotification*) = ^(NSNotification*) {
      seal_recording(hdrshot::RecordingClock::now());
    };
    recording_lock_observer_ = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"com.apple.screenIsLocked" object:nil queue:nil usingBlock:interrupt];
    recording_sleep_observer_ = [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:nil usingBlock:interrupt];
    recording_app_observer_ = [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceDidActivateApplicationNotification object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification* event) {
          NSRunningApplication* active = event.userInfo[NSWorkspaceApplicationKey];
          if (recording_->recording()) recording_activation_.remember_other_application(active.processIdentifier);
        }];
    recording_display_observer_ = [NSNotificationCenter.defaultCenter
        addObserverForName:NSApplicationDidChangeScreenParametersNotification object:NSApp queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification*) {
          const auto at = hdrshot::RecordingClock::now();
          if (recording_->busy()) recording_->update_displays(recording_screens(), at);
        }];
  }

  void migrate_recording_hotkey() {
    if (!settings_.legacy_recording_panel_hotkey && !settings_.legacy_recording_toggle_hotkey) return;
    hdrshot::SettingsPatch patch;
    patch.recording_hotkey = active_recording_hotkey_;
    const auto saved = settings_store_->save(patch);
    if (!saved) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "recording.hotkey_migration", saved.error());
      return;
    }
    if (const auto current = settings_store_->load()) settings_ = current.value();
  }

  static std::vector<hdrshot::RecordingScreen> recording_screens() {
    std::vector<hdrshot::RecordingScreen> screens;
    for (NSScreen* native in NSScreen.screens) {
      const auto id = display_id(native);
      if (!id) continue;
      auto* screen = find_qt_screen(id);
      const auto bounds = screen ? screen->geometry() : QRect{};
      const auto quartz_bounds = CGDisplayBounds(id);
      const auto backing = [native convertRectToBacking:NSMakeRect(0, 0,
          native.frame.size.width, native.frame.size.height)];
      const hdrshot::PixelSize capture_size{static_cast<int>(backing.size.width), static_cast<int>(backing.size.height)};
      auto mode_size = capture_size;
      if (auto mode = CGDisplayCopyDisplayMode(id)) {
        mode_size = {static_cast<int>(CGDisplayModeGetPixelWidth(mode)),
                     static_cast<int>(CGDisplayModeGetPixelHeight(mode))};
        CGDisplayModeRelease(mode);
      }
      screens.push_back({screen, {{id},
          {static_cast<double>(bounds.x()), static_cast<double>(bounds.y()),
           static_cast<double>(bounds.width()), static_cast<double>(bounds.height())},
          native.backingScaleFactor,
          capture_size, hdrshot::RecordingScreen::range_from_current_edr(
              native.maximumExtendedDynamicRangeColorComponentValue)}, 0, mode_size,
          hdrshot::LogicalRect{quartz_bounds.origin.x, quartz_bounds.origin.y,
                              quartz_bounds.size.width, quartz_bounds.size.height}});
    }
    return screens;
  }

  void resume_recording_selection() {
    if (!settings_over_recording_) return;
    settings_over_recording_ = false;
    recording_activation_.remember_desktop_focus(std::nullopt);
    recording_->set_settings_active(false);
  }

  void return_from_recording_settings() {
    if (!settings_over_recording_) return;
    if (settings_window_) settings_window_->hide();
    resume_recording_selection();
  }

  [[nodiscard]] bool recording_trigger_allowed(
      std::optional<hdrshot::HotkeyClock::time_point> pressed = {}) const {
    return !shutting_down_ && !close_confirmation_active_ &&
        !capture_recording_exclusion_.blocks_recording(pressed) && !(updater_ && updater_->barrier_active());
  }

  void dispatch_recording_request(std::function<void()> request,
      std::optional<hdrshot::HotkeyClock::time_point> pressed = {}) {
    if (!request) return;
    QTimer::singleShot(0, &dispatch_context_, [this, request = std::move(request), pressed] {
      if (recording_trigger_allowed(pressed)) request();
    });
  }

  void open_recording(std::optional<int> menu_focus = {}) {
    if (recording_->busy()) return;
    resume_recording_selection();
    recording_activation_.remember_desktop_focus(menu_focus);
    const hdrshot::SessionId session{next_session_id_++};
    recording_->open(recording_screens(), settings_, {session, window_catalog_.get(), [this, session] {
      window_catalog_->set_session(session, settings_window_token(settings_window_));
    }, recording_screens});
  }

  bool restart_busy() const {
    // Include capture teardown, outstanding screenshot publication on the UI
    // thread, recording finalization and pending analyzer/pin preparations.
    return shutting_down_ || close_confirmation_active_ || restart_request_ ||
        (recording_lifecycle_ && recording_lifecycle_->blocks_restart()) ||
        capture_recording_exclusion_.blocks_recording() || capture_recording_exclusion_.blocks_capture() ||
        export_executor_.pending() ||
        (analyzer_ && (analyzer_->has_windows() || analyzer_->has_pending_work())) ||
        (pinned_ && pinned_->has_windows());
  }

  hdrshot::UiRestartOutcome restart_application(hdrshot::UiLanguage language) {
    if (!updater_)
      return hdrshot::UiRestartOutcome::busy;
    return updater_->request_language_restart([this, language] {
      auto request = hdrshot::make_application_restart_request(language, language_runtime_);
      if (!shutdown(true)) return false;
      restart_request_ = std::move(request);
      return true;
    });
  }

  bool initialize_language() {
    const auto loaded = language_runtime_.initialize(
        app_, settings_.ui_language, hdrshot::detect_system_ui_language);
    if (!loaded) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "ui_language", loaded.error());
      std::cerr << "SeriousShot could not load its English interface resources.\n";
      print_error(loaded.error());
      QMessageBox::critical(nullptr, QStringLiteral("SeriousShot"),
                            QStringLiteral("SeriousShot could not load its English interface resources."));
      return false;
    }
    const auto &receipt = loaded.value();
    const auto name = [](hdrshot::UiLanguage language) {
      return language == hdrshot::UiLanguage::simplified_chinese ? "zh-CN" : "en";
    };
    const auto *catalog_error = receipt.catalog_error ? &*receipt.catalog_error : nullptr;
    hdrshot::record_diagnostic_stage(diagnostics_.get(), {}, {}, "ui_language",
        std::string("requested_") + name(receipt.requested_language),
        std::string("active_") + name(receipt.active_language), {}, catalog_error);
    if (catalog_error) {
      hdrshot::record_diagnostic_failure(diagnostics_.get(), "ui_language", *catalog_error);
      print_error(*catalog_error);
    }
    return true;
  }

  void create_tray() {
    tray_ = new QSystemTrayIcon(
        QIcon::fromTheme(
            QStringLiteral("camera-photo"),
            app_.style()->standardIcon(QStyle::SP_ComputerIcon)),
        &dispatch_context_);
    tray_->setToolTip(QStringLiteral("SeriousShot"));
    tray_menu_ = new hdrshot::MacStatusMenu();
    tray_menu_->setAttribute(Qt::WA_ShowWithoutActivating);
    capture_action_ = tray_menu_->addAction(QString());
    QObject::connect(capture_action_, &QAction::triggered, &dispatch_context_, [this] { start_capture("menu"); });
    //% "Open recording panel"
    recording_action_ = tray_menu_->addAction(qtTrId("tray.recording"));
    QObject::connect(recording_action_, &QAction::triggered, &dispatch_context_, [this] {
      if (!recording_trigger_allowed()) return;
      const auto order = recording_menu_focus_;
      dispatch_recording_request(recording_->prepare_panel_request(
          [this, order] { open_recording(order); }, [this] { return_from_recording_settings(); }));
    });
    auto* settings_action = tray_menu_->addAction(/*% "Settings…" */ qtTrId("tray.settings"));
    QObject::connect(settings_action, &QAction::triggered, &dispatch_context_, [this] {
      show_settings();
    });
    tray_menu_->addSeparator();
    auto* quit_action = tray_menu_->addAction(/*% "Quit SeriousShot" */ qtTrId("tray.quit"));
    QObject::connect(quit_action, &QAction::triggered, &dispatch_context_, [this] { shutdown(); });
    // On macOS the native context-menu path opens on mouse-down. During the
    // first accessory-app activation that same event can also deactivate and
    // immediately close the newly created menu. Finish the status-item click
    // first, then open the existing QMenu from the queued activation signal.
    QObject::connect(
        tray_, &QSystemTrayIcon::activated, &dispatch_context_,
        [this](const QSystemTrayIcon::ActivationReason reason) {
      if (reason != QSystemTrayIcon::Trigger &&
          reason != QSystemTrayIcon::Context) {
        return;
      }
      QTimer::singleShot(0, &dispatch_context_, [this] { show_tray_menu(); });
    });
    tray_menu_->ensurePolished();
    tray_menu_->adjustSize();
    update_capture_action_text();
    tray_->show();
  }

  void show_tray_menu() {
    if (shutting_down_ || close_confirmation_active_ || tray_menu_ == nullptr || tray_menu_->isVisible()) {
      return;
    }
    //% "Open recording panel"
    const auto title = qtTrId("tray.recording");
    //% "Open recording panel (%1)"
    const auto shortcut_title = qtTrId("tray.recording_with_shortcut");
    recording_action_->setText(active_recording_hotkey_.empty() ? title
        : shortcut_title.arg(QString::fromStdString(active_recording_hotkey_)));
    const auto tray_geometry = tray_->geometry();
    const auto position = tray_geometry.isEmpty()
        ? QCursor::pos()
        : QPoint(tray_geometry.left(), tray_geometry.bottom() + 1);
    recording_menu_focus_ = recording_activation_.desktop_focus();
    if (QGuiApplication::platformName() == QStringLiteral("cocoa") &&
        (!tray_menu_panel_ || !tray_menu_panel_->owns(*tray_menu_))) {
      tray_menu_panel_ = std::make_unique<hdrshot::MacQtNonactivatingWindow>(*tray_menu_,
          hdrshot::MacQtNonactivatingWindow::Role::popup);
    }
    // Cocoa's Qt backend closes popups when its current first responder
    // loses key status. Release the Settings view before registering the menu.
    auto restore_settings_responder = settings_activation_.suspend_for_menu();
    tray_menu_->popup(position);
    if (restore_settings_responder) {
      if (tray_menu_->isVisible()) {
        QObject::connect(tray_menu_, &QMenu::aboutToHide, &dispatch_context_,
            [this, restore = std::move(restore_settings_responder)] {
          if (!shutting_down_) QTimer::singleShot(0, &dispatch_context_, restore);
        }, Qt::SingleShotConnection);
      } else {
        restore_settings_responder();
      }
    }
    if (tray_menu_panel_) tray_menu_panel_->focus(*tray_menu_);
  }

  void show_settings() {
    if (shutting_down_ || close_confirmation_active_ || settings_open_queued_) return;
    recording_activation_.cancel_pending_mouse_stop_focus();
    settings_open_queued_ = true;
    // Let QMenu release its focus before giving keyboard input to Settings.
    if (tray_menu_ != nullptr) tray_menu_->hide();
    QTimer::singleShot(0, &dispatch_context_, [this] {
      settings_open_queued_ = false;
      show_settings_after_menu();
    });
  }

  void show_settings_after_menu() {
    if (shutting_down_ || close_confirmation_active_) return;
    if (updater_) updater_->allow_interactive_presentation();
    if (settings_window_ == nullptr) {
      settings_window_ = new hdrshot::SettingsWindow(
          *settings_store_,
          *hotkey_,
          *folder_opener_,
          input_platform_,
          kDefaultGlobalHotkey,
          diagnostics_folder_);
      settings_window_->cast_join().set_diagnostics(diagnostics_);
      settings_window_->set_language_runtime(language_runtime_);
      recording_activation_.set_settings_window(settings_window_);
      settings_window_->set_hidden_handler([this] {
        if (!shutting_down_) resume_recording_selection();
      });
      settings_window_->set_restart_requester([this](hdrshot::UiLanguage language) {
        return restart_application(language);
      });
      settings_window_->set_login_startup_port(&login_startup_);
      settings_window_->set_recording_hotkey(recording_hotkey_, recording_hotkey_defaults,
          active_recording_hotkey_, [this](const std::string& active) { active_recording_hotkey_ = active; });
      settings_window_->set_applied(
          [this](const hdrshot::SettingsSnapshot& settings) {
        settings_ = settings;
        recording_->apply_settings(settings_);
        diagnostics_->set_detailed_logging(settings_.detailed_logging);
        if (recording_) recording_->set_diagnostics(diagnostics_);
        if (capture_) capture_->diagnostic_snapshot();
        if (catalog_) catalog_->diagnostic_snapshot();
        record_runtime_environment();
        update_capture_action_text();
      });
      QObject::connect(
          settings_window_, &QObject::destroyed, &dispatch_context_,
          [this] { settings_window_ = nullptr; });
    }
    if(updater_)updater_->attach(*settings_window_);
    settings_window_->set_window_activation_port(&settings_activation_);
    if (recording_->busy()) {
      recording_activation_.remember_desktop_focus(0);
      settings_over_recording_ = true;
      recording_->set_settings_active(true);
    }
    settings_window_->reload_and_show();
  }

  void record_runtime_environment() {
    if (!diagnostics_ || !diagnostics_->detailed_logging()) return;
    const auto version = NSProcessInfo.processInfo.operatingSystemVersion;
    hdrshot::record_diagnostic_stage(diagnostics_.get(), {}, {}, "runtime", "environment", "observed",
        {{"osVersion", std::to_string(version.majorVersion) + "." +
             std::to_string(version.minorVersion) + "." + std::to_string(version.patchVersion)},
         {"api", "captureImageWithFilter"}, {"requestedSpace", "ExtendedDisplayP3"}});
  }

  void notify_capture_failure(const hdrshot::Error& error, hdrshot::SessionId session = {}, hdrshot::OperationId operation = {}) {
    if (!tray_) return;
    //% "SeriousShot capture failed"
    const auto title = qtTrId("tray.capture_failed");
    //% "Allow SeriousShot under System Settings → Privacy & Security → Screen & System Audio Recording. Press the capture shortcut or choose “Capture” to retry. SeriousShot captures the screen without recording audio."
    const auto guidance = qtTrId("tray.macos.capture_permission");
    tray_->showMessage(title, hdrshot::capture_error_message(
        error, guidance, QString::fromStdString(settings_.global_capture_hotkey)),
        QSystemTrayIcon::Critical, 10000);
    hdrshot::record_diagnostic_stage(diagnostics_.get(), session, operation,
        "capture", "notification_requested", "submitted", {}, nullptr, true);
  }

  void record_capture_event(
      const hdrshot::SessionId session_id,
      const hdrshot::OperationId operation_id,
      std::string stage,
      std::string outcome,
      const hdrshot::Error* error = nullptr) {
    hdrshot::record_diagnostic_stage(diagnostics_.get(), session_id, operation_id,
        "capture", stage, outcome, {}, error);
    if (error && outcome == "failure") notify_capture_failure(*error, session_id, operation_id);
  }

  void update_capture_action_text() {
    if (capture_action_ != nullptr) {
      capture_action_->setText(
          /*% "Capture (%1)" */ qtTrId("tray.capture_with_shortcut")
              .arg(QString::fromStdString(settings_.global_capture_hotkey)));
    }
  }

  void report_background_export_result(const QtOverlayHost::ExportResult& result) {
    if (!result) {
      tray_->showMessage(
          /*% "SeriousShot background export failed" */ qtTrId("tray.background_export_failed"),
          /*% "Error: %1. Capture the screen again and retry." */ qtTrId("tray.background_export_retry")
              .arg(QString::fromStdString(hdrshot::to_string(result.error().code))),
          QSystemTrayIcon::Critical,
          5000);
      return;
    }
  }


  bool request_export(
      const hdrshot::UiCommand command, hdrshot::ExportSnapshot snapshot,
      QtOverlayHost::ExportCompleted completed, QWidget *source) {
    if (shutting_down_ || (updater_ && updater_->barrier_active())) {
      completed(hdrshot::ExportWorkflow::cancel(snapshot));
      return false;
    }
    auto anchor = hdrshot::SaveSuccessFeedback::capture(source);
    return completion_->submit(command, std::move(snapshot),
        [this, anchor = std::move(anchor), completed = std::move(completed)](QtOverlayHost::ExportResult result) mutable {
          report_background_export_result(result);
          save_feedback_.completed(result, std::move(anchor));
          completed(std::move(result));
        });
  }

  void set_capture_overlays_system_dialog_active(
      const bool active,
      const hdrshot::DisplayId owner_display_id) {
    for (auto& overlay : display_overlays_) {
      if (overlay.host != nullptr) {
        overlay.host->set_system_dialog_active(
            active,
            !active && overlay.display_id == owner_display_id);
      }
    }
  }

  [[nodiscard]] bool capture_trigger_allowed(
      std::optional<hdrshot::HotkeyClock::time_point> pressed = {}) const {
    return !shutting_down_ && !close_confirmation_active_ &&
        !capture_recording_exclusion_.blocks_capture(pressed) && !(updater_ && updater_->barrier_active());
  }

  [[nodiscard]] bool report_busy_capture_trigger(const char* source) {
    const bool active = capture_lifecycle_.active();
    const bool draining = !active && capture_ && capture_->busy();
    if (!active && !draining) return false;

    const auto phase = capture_lifecycle_.phase();
    const auto requested_session = active ? capture_lifecycle_.id() : hdrshot::SessionId{next_session_id_};
    hdrshot::record_diagnostic_stage(diagnostics_.get(), requested_session, hdrshot::OperationId{1},
        "trigger", "received", "ignored",
        {{"source", source}, {"reason", draining ? "capture_draining" :
          phase == hdrshot::UiPhase::capturing ? "preparing" : "user_trigger"}});
    tray_->showMessage(QStringLiteral("SeriousShot"), hdrshot::capture_busy_message(phase, !active),
        QSystemTrayIcon::Information, 2000);
    return true;
  }

  void start_capture(const char* source = "app",
      std::optional<hdrshot::HotkeyClock::time_point> pressed = {}) {
    if (!capture_trigger_allowed(pressed) || report_busy_capture_trigger(source)) return;
    const auto requested_session = hdrshot::SessionId{next_session_id_};
    hdrshot::record_diagnostic_stage(diagnostics_.get(), requested_session, hdrshot::OperationId{1},
        "trigger", "received", "accepted", {{"source", source}, {"reason", "user_trigger"}});
    const auto screens = NSScreen.screens;
    if (screens.count == 0) {
      const hdrshot::Error error{hdrshot::ErrorCode::capture_failed, "MacApplicationShell",
          hdrshot::Retryability::after_user_action, {{"reason", "no_available_screen"}}};
      record_capture_event(requested_session, hdrshot::OperationId{1}, "screens", "failure", &error);
      return;
    }
    const auto session_id = hdrshot::SessionId{next_session_id_++};
    if (!capture_lifecycle_.begin(session_id)) return;
    recording_activation_.cancel_pending_mouse_stop_focus();
    save_feedback_.set_capture_active(true);
    const auto operation_id = hdrshot::OperationId{1};
    const auto initial_selection = hdrshot::SelectionSnapshot{
        1,
        {},
    };
    std::vector<hdrshot::DisplayId> targets;
    std::vector<hdrshot::DisplayPreviewEndpoint> endpoints;
    display_overlays_.clear();
    auto input_recovery = std::make_shared<hdrshot::OverlayInputRecovery>();
    overlay_text_input_ = std::make_shared<hdrshot::MacQtOverlayTextInput>();
    auto navigation = std::make_shared<hdrshot::SelectionHistoryNavigation>(selection_history_);
    for (NSScreen* screen in screens) {
      const auto native_display_id = display_id(screen);
      QScreen* qt_screen = find_qt_screen(native_display_id);
      if (native_display_id == 0U || qt_screen == nullptr) {
        hdrshot::record_diagnostic_stage(diagnostics_.get(), session_id, operation_id,
            "overlay", "screen_mapping", "ignored",
            {{"displayId", std::to_string(native_display_id)}, {"reason", "qt_screen_unavailable"}});
        continue;
      }
      auto* host = new QtOverlayHost(
          std::make_unique<hdrshot::MacQtOverlayWindow>((__bridge void*)screen, overlay_text_input_),
          hdrshot::DisplayId{native_display_id},
          initial_selection,
          input_platform_, input_recovery);
      host->windowHandle()->setScreen(qt_screen);
      host->setGeometry(qt_screen->geometry());
      const auto prepared = host->prepare_hidden_native_surface();
      if (!prepared) {
        record_capture_event(session_id, operation_id, "surface_prepare", "failure", &prepared.error());
        host->deleteLater(); finish_capture(); return;
      }
      host->set_diagnostics(diagnostics_);
      host->set_history_navigation(navigation);
      host->set_text_rasterizer(text_rasterizer_, text_editor_font_family_);
      host->set_background_clean_composition(export_executor_, export_pixel_processor_);
      host->set_annotation_preview_optimization(true);
      host->set_finished([this, session_id] { finish_capture(session_id); });
      host->set_interaction_allowed(
          [this, session_id](const hdrshot::DisplayId activated) {
            return capture_lifecycle_.allows(session_id, activated);
          });
      host->set_initial_gesture_changed(
          [this, session_id](const hdrshot::DisplayId display, bool begin) {
            return capture_lifecycle_.initial_gesture(session_id, display, begin);
          });
      host->set_selection_established(
          [this, session_id](const hdrshot::DisplayId selected) {
            (void)lock_target_display(session_id, selected);
          });
      host->set_export_requested(
          [this](
              const hdrshot::UiCommand command,
              hdrshot::ExportSnapshot snapshot,
              QtOverlayHost::ExportCompleted completed, QWidget *source) -> bool {
            return request_export(command, std::move(snapshot),
                capture_recording_exclusion_.track_screenshot_export(std::move(completed)), source);
          },
          settings_);
      host->set_pin_requested([this](auto snapshot, auto completed) {
        pinned_->open(std::move(snapshot), std::move(completed));
      });
      host->set_analysis_requested([this](auto snapshot, auto completed) {
        analyzer_->open(std::move(snapshot), std::move(completed));
      });

      auto created = hdrshot::MacMetalEdrPresenter::create();
      if (!created) {
        std::cerr << "Presenter creation failed displayId=" << native_display_id << ' ';
        print_error(created.error());
        record_capture_event(session_id, operation_id, "presenter_create", "failure", &created.error());
        host->deleteLater();
        finish_capture();
        return;
      }
      auto native_presenter = std::shared_ptr<hdrshot::MacMetalEdrPresenter>(
          std::move(created.value()));
      const auto surface_range =
          screen.maximumExtendedDynamicRangeColorComponentValue > 1.0
          ? hdrshot::MacMetalSurfaceRange::edr
          : hdrshot::MacMetalSurfaceRange::sdr;
      auto configured = native_presenter->configure_target_layer(
          host->native_surface(), surface_range);
      if (!configured) {
        std::cerr << "Metal layer configuration failed displayId="
                  << native_display_id << ' ';
        print_error(configured.error());
        record_capture_event(session_id, operation_id, "layer_configure", "failure", &configured.error());
        host->deleteLater();
        finish_capture();
        return;
      }
      hdrshot::record_diagnostic_stage(diagnostics_.get(), session_id, operation_id,
          "overlay", "layer_configured", "success", {
              {"displayId", std::to_string(native_display_id)},
              {"surface", surface_range == hdrshot::MacMetalSurfaceRange::edr ? "edr" : "sdr"},
              {"requestedSpace", "ExtendedLinearDisplayP3"}, {"requestedFormat", "RGBA16Float"},
              {"currentEDR", std::to_string(screen.maximumExtendedDynamicRangeColorComponentValue)},
              {"potentialEDR", std::to_string(screen.maximumPotentialExtendedDynamicRangeColorComponentValue)}});
      auto card_created = hdrshot::MacMetalEdrPresenter::create();
      if (!card_created) {
        record_capture_event(session_id, operation_id, "card_create", "failure", &card_created.error());
        host->deleteLater(); finish_capture(); return;
      }
      auto card_presenter = std::shared_ptr<hdrshot::MacMetalEdrPresenter>(std::move(card_created.value()));
      auto card_configured = card_presenter->configure_target_layer(host->native_magnifier_surface(), surface_range);
      if (!card_configured) {
        record_capture_event(session_id, operation_id, "card_configure", "failure", &card_configured.error());
        host->deleteLater(); finish_capture(); return;
      }
      host->set_magnifier_card(std::make_shared<hdrshot::MacMagnifierCardPresenter>(
          std::move(card_presenter),host->native_magnifier_surface(),surface_range));
      auto preview = std::make_shared<hdrshot::MacPreviewPresenterPort>(
          native_presenter,
          host->native_surface(),
          static_cast<double>(screen.maximumExtendedDynamicRangeColorComponentValue));
      targets.push_back(hdrshot::DisplayId{native_display_id});
      endpoints.push_back(hdrshot::DisplayPreviewEndpoint{
          hdrshot::DisplayId{native_display_id}, preview});
      display_overlays_.push_back(DisplayOverlayRuntime{
          hdrshot::DisplayId{native_display_id},
          host,
          std::move(native_presenter),
          std::move(preview),
      });
      std::cout << "overlayDisplayPrepared displayId=" << native_display_id
                << " currentMaximumEDR="
                << screen.maximumExtendedDynamicRangeColorComponentValue
                << " maximumPotentialEDR="
                << screen.maximumPotentialExtendedDynamicRangeColorComponentValue
                << " surfacePolicy="
                << (surface_range == hdrshot::MacMetalSurfaceRange::edr ? "edr" : "sdr")
                << '\n';
    }
    if (display_overlays_.empty()) {
      const hdrshot::Error error{hdrshot::ErrorCode::presenter_failed, "MacApplicationShell",
          hdrshot::Retryability::after_user_action, {{"reason", "no_overlay_surface"}}};
      record_capture_event(session_id, operation_id, "surface_prepare", "failure", &error);
      finish_capture();
      return;
    }
    multi_preview_ = std::make_shared<hdrshot::MultiDisplayPreviewPresenterPort>(
        std::move(endpoints), capture_runtime_.handle());
    catalog_ = std::make_shared<hdrshot::MacDisplayCatalogPort>(diagnostics_);
    capture_session_ = std::make_shared<hdrshot::CaptureSession>(
        catalog_, capture_, multi_preview_, window_catalog_, diagnostics_, capture_runtime_.handle());
    window_catalog_->set_session(session_id, settings_window_token(settings_window_));
    capture_session_->begin(
        hdrshot::BeginCaptureRequest{
            session_id,
            operation_id,
            hdrshot::FrameId{session_id.value},
            std::move(targets),
            initial_selection,
        },
        [this, session_id, operation_id](
            hdrshot::Result<hdrshot::CaptureReadyPayload, hdrshot::Error> result) mutable {
      capture_runtime_.handle()->post(
          [this, session_id, operation_id, result = std::move(result)]() mutable {
            if (!capture_lifecycle_.accepts(session_id)) return;
            if (!result) {
              hdrshot::record_diagnostic_stage(diagnostics_.get(), session_id, operation_id,
                  "capture", "prepare_overlay", "failure", {}, &result.error(), true);
              std::cerr << "CaptureSession failed: ";
              print_error(result.error());
              notify_capture_failure(result.error(), session_id, operation_id);
              finish_capture(session_id);
              return;
            }
            auto payload = std::move(result.value());
            if (!capture_lifecycle_.ready(payload.present_receipt)) {
              finish_capture(session_id);
              return;
            }
            const auto all_targets_present = std::all_of(
                display_overlays_.begin(), display_overlays_.end(),
                [&payload](const DisplayOverlayRuntime& overlay) {
                  return std::any_of(
                      payload.frozen_desktop->canonical_segments.begin(),
                      payload.frozen_desktop->canonical_segments.end(),
                      [&overlay](const hdrshot::CanonicalFrameSegment& segment) {
                        return segment.display_id == overlay.display_id;
                      });
                });
            if (!all_targets_present) {
              const auto error = hdrshot::Error{
                  hdrshot::ErrorCode::display_configuration_changed,
                  "MacApplicationShell",
                  hdrshot::Retryability::same_input,
                  {{"reason", "incomplete_multi_display_frame"}},
              };
              record_capture_event(
                  session_id, operation_id, "prepare_overlay", "failure", &error);
              std::cerr << "CaptureSession returned an incomplete multi-display frame\n";
              finish_capture(session_id);
              return;
            }
            if (hotkey_registered_)
              capture_hotkey_pause_.suspend(*hotkey_, input_platform_, settings_.global_capture_hotkey, diagnostics_.get());
            recording_hotkey_pause_.suspend(recording_hotkey_, input_platform_, active_recording_hotkey_, diagnostics_.get());
            auto operation_sequence = std::make_shared<std::atomic<std::uint64_t>>(
                payload.present_receipt.operation_id.value + 1U);
            std::vector<hdrshot::QtOverlayHost*> desktop_hosts;
            for (auto& overlay : display_overlays_) {
              if (overlay.host != nullptr) {
                desktop_hosts.push_back(overlay.host);
                overlay.host->activate_capture(
                    payload, overlay.preview, operation_sequence);
                hdrshot::record_diagnostic_stage(diagnostics_.get(), session_id, operation_id,
                    "overlay", "shown", "success", {{"displayId", std::to_string(overlay.display_id.value)}});
              }
            }
            hdrshot::DesktopOverlaySession::attach(desktop_hosts, diagnostics_.get(),
                                                  session_id, operation_id);
          });
    });
  }

  [[nodiscard]] bool lock_target_display(
      const hdrshot::SessionId session_id, const hdrshot::DisplayId display_id) {
    if (!capture_lifecycle_.lock(session_id, display_id)) return false;
    for (auto& overlay : display_overlays_) {
      if (overlay.display_id != display_id && overlay.host != nullptr) {
        overlay.host->set_interaction_locked(true);
      }
    }
    std::cout << "selectionTargetLocked displayId=" << display_id.value << '\n';
    return true;
  }

  void finish_capture(hdrshot::SessionId expected = {}, bool shutting_down = false) {
    if (expected.value == 0) expected = capture_lifecycle_.id();
    if (!capture_lifecycle_.finish(expected) && !shutting_down) return;
    // A host normally decided this before hiding. Cover setup failure and
    // shutdown as well without undoing an explicit analyzer handoff.
    if (auto input = std::move(overlay_text_input_)) input->finish(false);
    // Invalidate before cancellation can queue callbacks. Native resources are
    // then released; stale callbacks cannot close a newer session.
    capture_session_.reset(); // owner-thread detach invalidates/cancels before any surface teardown
    if (shutting_down) {
      capture_runtime_.shutdown();
      if (capture_) capture_->shutdown();
    }
    for (auto& overlay : display_overlays_) {
      if (overlay.host != nullptr) {
        overlay.host->hide();
        overlay.host->deleteLater();
        overlay.host = nullptr;
      }
    }
    multi_preview_.reset();
    display_overlays_.clear();
    catalog_.reset();
    if (!shutting_down && !shutting_down_) {
      if (!capture_hotkey_pause_.restore(*hotkey_, settings_.global_capture_hotkey, diagnostics_.get())) {
        hotkey_registered_ = false;
        tray_->showMessage(qtTrId("tray.macos.shortcut_unavailable"), qtTrId("tray.macos.change_shortcut"));
      }
      if (!recording_hotkey_pause_.restore(recording_hotkey_, active_recording_hotkey_, diagnostics_.get())) {
        active_recording_hotkey_.clear();
        tray_->showMessage(QStringLiteral("SeriousShot"), hdrshot::recording_shortcut_failure_message());
      }
    }
    save_feedback_.set_capture_active(false);
    capture_recording_exclusion_.screenshot_released();
    std::cout << "captureSessionReturnedToResident=1\n";
  }

  hdrshot::MacLoginStartupPort login_startup_;
  QApplication& app_;
  QObject dispatch_context_;
  std::optional<hdrshot::QtApplicationRestartRequest>& restart_request_;
  hdrshot::QtUiLanguageRuntime language_runtime_;
  hdrshot::QtCaptureRuntime capture_runtime_;
  QSystemTrayIcon* tray_{};
  QMenu* tray_menu_{};
  std::unique_ptr<hdrshot::MacQtNonactivatingWindow> tray_menu_panel_;
  QAction* capture_action_{};
  QAction* recording_action_{};
  int recording_menu_focus_{};
  std::unique_ptr<hdrshot::update::Runtime> updater_;
  hdrshot::SettingsWindow* settings_window_{};
  hdrshot::MacQtSettingsWindowActivation settings_activation_;
  hdrshot::MacQtRecordingWindowActivation recording_activation_;
  hdrshot::MacRecordingWindowExclusions recording_exclusions_;
  hdrshot::MacQtRecordingWindows recording_windows_{recording_exclusions_, [this](auto at) {
    if (recording_) recording_->border_lost(at);
  }};
  bool settings_open_queued_{};
  bool shutting_down_{};
  bool close_confirmation_active_{};
  std::unique_ptr<hdrshot::QtSettingsStorePort> settings_store_;
  std::shared_ptr<hdrshot::DiagnosticsPort> diagnostics_;
  std::unique_ptr<hdrshot::MacGlobalHotkeyPort> hotkey_;
  hdrshot::MacQtInputPlatformAdapter input_platform_;
  hdrshot::SettingsSnapshot settings_{};
  hdrshot::QtExportTaskExecutor export_executor_;
  std::unique_ptr<hdrshot::ExportCompletionCoordinator> completion_;
  hdrshot::SaveSuccessFeedback save_feedback_;
  std::shared_ptr<hdrshot::SelectionHistory> selection_history_;
  std::unique_ptr<hdrshot::MacQtAnalyzerController> analyzer_;
  std::unique_ptr<hdrshot::QtPinnedScreenshotController> pinned_;
  bool hotkey_registered_{};
  hdrshot::OverlayHotkeyPause capture_hotkey_pause_, recording_hotkey_pause_;
  bool recording_shutdown_ready_{};
  bool export_shutdown_ready_{};
  bool settings_over_recording_{};
  hdrshot::CaptureInteractionSession capture_lifecycle_;
  std::uint64_t next_session_id_{1};
  std::shared_ptr<hdrshot::MacClipboardPort> clipboard_;
  std::shared_ptr<hdrshot::PosixFileStorePort> file_store_;
  std::shared_ptr<hdrshot::MacFileDialogPort> file_dialog_;
  std::shared_ptr<hdrshot::MacClockPort> clock_;
  std::unique_ptr<hdrshot::QtFolderOpenerPort> folder_opener_;
  std::string diagnostics_folder_;
  std::shared_ptr<hdrshot::TextRasterizerPort> text_rasterizer_;
  std::shared_ptr<hdrshot::MacMetalExportPixelProcessor> export_pixel_processor_;
  std::shared_ptr<hdrshot::LibUltraHdrEncoder> ultra_hdr_encoder_;
  std::string text_editor_font_family_;
  std::vector<DisplayOverlayRuntime> display_overlays_;
  std::shared_ptr<hdrshot::MacQtOverlayTextInput> overlay_text_input_;
  std::shared_ptr<hdrshot::MacDisplayCatalogPort> catalog_;
  // Reuse across sessions so an unresponsive OS metadata query cannot spawn
  // an additional worker for every subsequent capture; those fall back manual.
  std::shared_ptr<hdrshot::MacWindowCatalogPort> window_catalog_ =
      std::make_shared<hdrshot::MacWindowCatalogPort>();
  std::shared_ptr<hdrshot::MacCapturePort> capture_;
  std::shared_ptr<hdrshot::MultiDisplayPreviewPresenterPort> multi_preview_;
  std::shared_ptr<hdrshot::CaptureSession> capture_session_;
  hdrshot::MacGlobalHotkeyPort recording_hotkey_;
  std::string active_recording_hotkey_;
  hdrshot::MacQuitFilter quit_filter_{[this] { shutdown(); }};
  id recording_lock_observer_{nil};
  id recording_sleep_observer_{nil};
  id recording_display_observer_{};
  id recording_app_observer_{};
  std::unique_ptr<hdrshot::RecordingPort> recording_port_;
  std::unique_ptr<hdrshot::RecordingOverlay> recording_;
  std::unique_ptr<hdrshot::QtRecordingLifecycle> recording_lifecycle_;
  hdrshot::QtCaptureRecordingExclusion capture_recording_exclusion_{
      [this](auto pressed) { return capture_lifecycle_.active() || capture_session_ ||
                              (capture_ && capture_->busy(pressed)); },
      [this](auto pressed) { return recording_ && recording_->busy(pressed); }};
};

}  // namespace

int main(int argc, char** argv) {
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;
  std::vector<std::string_view> arguments;
  for (int index = 1; index < argc; ++index) arguments.emplace_back(argv[index]);
  const auto restart_launch = hdrshot::parse_application_restart_arguments(arguments);
  if (!restart_launch) { print_error(restart_launch.error()); return 2; }
  if (restart_launch.value()) arguments.clear();
  const auto command = hdrshot::parse_capture_command(arguments);
  if (!command) {
    print_error(command.error());
    std::cerr << hdrshot::capture_command_help();
    return 2;
  }
  if (command.value().mode == hdrshot::CaptureCommandMode::help) {
    std::cout << hdrshot::capture_command_help();
    return 0;
  }
  // Qt 6.11.2 Cocoa activates the process at launch by default. The menu-bar
  // app owns its activation policy so the first nonactivating Settings window
  // can stay above the user's current app when the status menu opens.
  if (command.value().mode == hdrshot::CaptureCommandMode::gui)
    qputenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1");
  hdrshot::MacLaunchOriginObserver launch_origin;
  QApplication app(argc, argv);
  QApplication::setOrganizationName(QStringLiteral("Overdrive"));
  // SeriousShot is the stable release storage identity. Pre-release HDRShot /
  // XDRShot configuration is intentionally not migrated.
  QApplication::setApplicationName(QStringLiteral("SeriousShot"));
  QApplication::setApplicationDisplayName(QStringLiteral("SeriousShot"));
  app.setQuitOnLastWindowClosed(false);
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

  if (command.value().mode != hdrshot::CaptureCommandMode::gui)
    return hdrshot::run_macos_capture_cli(app, command.value());

  std::optional<hdrshot::QtApplicationRestartRequest> restart_request;
  bool startup_ready = false;
  bool already_running = false;
  const auto run_gui = [&] {
    hdrshot::QtGuiInstanceGuard instance_guard(
        QDir(hdrshot::update::testing_namespace(
                 QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation),
                 hdrshot::update::compiled_trust()))
            .filePath(QStringLiteral("gui-instance.lock")));
    if (instance_guard.status() == hdrshot::GuiInstanceStatus::already_running) {
      std::cout << "guiInstanceAlreadyRunning=1\n";
      already_running = true;
      return 0;
    }
    if (instance_guard.status() != hdrshot::GuiInstanceStatus::owned) {
      std::cerr << instance_guard.diagnostic().toStdString() << '\n';
      return 1;
    }
    MacApplicationShell shell(app, restart_request);
    if (!shell.initialize()) return 1;
    startup_ready = true;
    launch_origin.when_ready([&shell](hdrshot::MacLaunchOrigin origin) { shell.launch_ready(origin); });
    const int result = app.exec();
    launch_origin.when_ready({});
    return result;
  };
  const int result = run_gui();
  // The shell and its queued-callback context are gone, and the lock is released.
  hdrshot::MacQtWindowActivation activation;
  if (restart_request) return hdrshot::relaunch_application(*restart_request, activation);
  if (restart_launch.value() && !startup_ready) {
    hdrshot::show_application_restart_failure(*restart_launch.value(), already_running, activation);
    return 1;
  }
  return result;
}

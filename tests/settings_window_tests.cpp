#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#include "platform/windows/windows_login_startup_port.hpp"
#include <QTemporaryDir>
#include <QFile>
#include <QFileInfo>
#endif
#include <QTimer>
#include <QGroupBox>
#include "ui/qt/settings_window.hpp"
#include "ui/qt/ui_language_runtime.hpp"
#include "ui/qt/analysis_readings.hpp"
#include "core/build_metadata.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include "qt_test_input_platform_adapter.hpp"
#include "test_support.hpp"

#include <QApplication>
#include <QDateTime>
#include <QUrl>
#include <QEvent>
#include <QElapsedTimer>
#include <QThread>
#include <QFont>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QKeyEvent>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QComboBox>
#include <QCommonStyle>
#include <QCheckBox>
#include <QMouseEvent>
#include <QMessageBox>
#include <QGridLayout>
#include <QPushButton>
#include <QPalette>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyleHints>
#include <QStyleOptionButton>
#include <QWindow>
#include <QVBoxLayout>
#include <QTabWidget>

#include <cstdio>
#include <string>
#include <utility>

namespace {

using namespace hdrshot;

class MemorySettingsStore final : public SettingsStorePort {
 public:
  SettingsSnapshot snapshot{5, 0, "Command+Option+8", "/Pictures/SeriousShot"};
  bool fail_next_save{};
  bool fail_next_load{};
  int save_attempts{};
  int load_attempts{};

  Result<SettingsSnapshot, Error> load() override {
    ++load_attempts;
    if (std::exchange(fail_next_load, false)) {
      return Result<SettingsSnapshot, Error>::failure(
          Error{ErrorCode::permission_denied, "MemorySettingsStore", Retryability::after_user_action, {}});
    }
    return Result<SettingsSnapshot, Error>::success(snapshot);
  }

  Result<SettingsReceipt, Error> save(const SettingsPatch& patch) override {
    ++save_attempts;
    if (fail_next_save) {
      fail_next_save = false;
      return Result<SettingsReceipt, Error>::failure(Error{
          ErrorCode::permission_denied,
          "MemorySettingsStore",
          Retryability::after_user_action,
          {},
      });
    }
    if (patch.recording_hotkey) snapshot.recording_hotkey = *patch.recording_hotkey;
    if (patch.recording_chroma) snapshot.recording_chroma = *patch.recording_chroma;
    if (patch.recording_frame_rate) snapshot.recording_frame_rate = *patch.recording_frame_rate;
    if (patch.recording_quality) snapshot.recording_quality = *patch.recording_quality;
    if (patch.recording_sdr_gamut) snapshot.recording_sdr_gamut = *patch.recording_sdr_gamut;
    if (patch.ui_language) snapshot.ui_language = *patch.ui_language;
    if (patch.detailed_logging) snapshot.detailed_logging = *patch.detailed_logging;
    if (patch.analysis_defaults) snapshot.analysis_defaults = *patch.analysis_defaults;
    if (patch.pinned_screenshot_defaults)
      snapshot.pinned_screenshot_defaults = *patch.pinned_screenshot_defaults;
    if (patch.global_capture_hotkey.has_value()) {
      snapshot.global_capture_hotkey = *patch.global_capture_hotkey;
    }
    if (patch.default_save_folder.has_value()) {
      snapshot.default_save_folder = *patch.default_save_folder;
    }
    if (patch.save_format.has_value()) {
      snapshot.save_format = *patch.save_format;
    }
    if (patch.pq_diffuse_white.has_value()) {
      snapshot.pq_diffuse_white = *patch.pq_diffuse_white;
    }
    if (patch.windows_scrgb_gain) snapshot.windows_scrgb_gain = *patch.windows_scrgb_gain;
    if (patch.windows_capture_gain_enabled)
      snapshot.windows_capture_gain_enabled = *patch.windows_capture_gain_enabled;
    if (patch.windows_capture_bypass_sdr_white_enabled)
      snapshot.windows_capture_bypass_sdr_white_enabled =
          *patch.windows_capture_bypass_sdr_white_enabled;
    if (patch.hdr_pq_precision.has_value()) {
      snapshot.hdr_pq_precision = *patch.hdr_pq_precision;
    }
    if (patch.ultra_hdr_jpeg_quality.has_value()) {
      snapshot.ultra_hdr_jpeg_quality = *patch.ultra_hdr_jpeg_quality;
    }
    if (patch.enter_completion_action.has_value()) {
      snapshot.enter_completion_action = *patch.enter_completion_action;
    }
    if (patch.double_click_completion_action.has_value()) {
      snapshot.double_click_completion_action = *patch.double_click_completion_action;
    }
    if (patch.initial_settings_presented.has_value()) {
      snapshot.initial_settings_presented = *patch.initial_settings_presented;
    }
    ++snapshot.revision;
    return Result<SettingsReceipt, Error>::success(SettingsReceipt{snapshot.revision});
  }
};

class MemoryGlobalHotkey final : public GlobalHotkeyPort {
 public:
  bool fail_next{};
  void set_trigger_handler(HotkeyTriggerHandler handler) override {
    handler_ = std::move(handler);
  }
  Result<HotkeyReceipt, Error> register_hotkey(std::string hotkey) override {
    if (std::exchange(fail_next, false)) return Result<HotkeyReceipt, Error>::failure(Error{ErrorCode::hotkey_conflict, "test", Retryability::after_user_action, {}});
    active_ = std::move(hotkey);
    return Result<HotkeyReceipt, Error>::success(HotkeyReceipt{active_});
  }
  Result<HotkeyReceipt, Error> replace_hotkey(std::string hotkey) override {
    if (std::exchange(fail_next, false)) return Result<HotkeyReceipt, Error>::failure(Error{ErrorCode::hotkey_conflict, "test", Retryability::after_user_action, {}});
    active_ = std::move(hotkey);
    return Result<HotkeyReceipt, Error>::success(HotkeyReceipt{active_});
  }
  Result<HotkeyReceipt, Error> unregister_hotkey() override {
    active_.clear();
    return Result<HotkeyReceipt, Error>::success(HotkeyReceipt{});
  }

  [[nodiscard]] const std::string& active() const noexcept { return active_; }

 private:
  HotkeyTriggerHandler handler_;
  std::string active_;
};

class MemoryFolderOpener final : public FolderOpenerPort {
 public:
  Result<OpenFolderReceipt, Error> open_folder(
      const OpenFolderRequest& request) override {
    requests.push_back(request);
    return Result<OpenFolderReceipt, Error>::success(OpenFolderReceipt{request.exact_path});
  }

  std::vector<OpenFolderRequest> requests;
};

struct Fixture {
  static inline QtUiLanguageRuntime* language_runtime{};

  Fixture() {
    window.set_language_runtime(*language_runtime);
  }

  MemorySettingsStore store;
  MemoryGlobalHotkey hotkey;
  MemoryFolderOpener folder_opener;
  hdrshot::test::TestInputPlatformAdapter input_platform;
  SettingsWindow window{
      store,
      hotkey,
      folder_opener,
      input_platform,
      "Command+Shift+2",
      "/Application Support/SeriousShot/logs"};
};

class MemoryLoginStartup final : public LoginStartupPort {
 public:
  LoginStartupSnapshot snapshot{LoginStartupState::disabled,"/stable/SeriousShot.app",{},true,false,true,{},"平台授权说明"};
  int reads{}, writes{}, opened{};
  bool fail_query{}, fail_write{};
  std::function<void()> on_open;
  Result<LoginStartupSnapshot,Error> query() override {
    ++reads;
    if (fail_query) return Result<LoginStartupSnapshot,Error>::failure(
      Error{ErrorCode::permission_denied,"fixture",Retryability::after_user_action,{{"description","原始查询错误"},{"domain","FixtureDomain"},{"native_code","42"}}});
    return Result<LoginStartupSnapshot,Error>::success(snapshot);
  }
  Result<bool,Error> set_enabled(bool enabled) override {
    ++writes;snapshot.state=enabled?LoginStartupState::enabled:LoginStartupState::disabled;
    snapshot.can_enable=!enabled;snapshot.can_disable=enabled;
    if(fail_write)return Result<bool,Error>::failure(
      Error{ErrorCode::permission_denied,"fixture",Retryability::after_user_action,{{"description","操作已改变系统但返回错误"},{"domain","FixtureDomain"},{"native_code","99"}}});
    return Result<bool,Error>::success(true);
  }
  Result<bool,Error> open_system_settings() override {++opened;if(on_open)on_open();return Result<bool,Error>::success(true);}
};
QMessageBox* login_dialog(Fixture& f) {for(auto* d:f.window.findChildren<QMessageBox*>("loginStartupResultDialog"))if(d->isVisible())return d;return nullptr;}
void windows_fresh_missing_startup_succeeds_without_dialog() {
#ifdef Q_OS_WIN
  QTemporaryDir root(QDir::tempPath()+"/T72UI-XXXXXX");HDRSHOT_CHECK(root.isValid());
  const auto executable=root.path()+"/stable/SeriousShot.exe";
  const auto directory=root.path()+"/Startup";
  HDRSHOT_CHECK(QDir().mkpath(QFileInfo(executable).absolutePath()) && QDir().mkpath(directory));
  HDRSHOT_CHECK(QFile::copy(QCoreApplication::applicationFilePath(),executable));
  WindowsLoginStartupContext context;
  context.startup_directory=[&]{return Result<QString,Error>::success(directory);};
  context.current_executable=[&]{return executable;};
  context.approval=[] {return WindowsStartupApprovalRead{WindowsStartupApproval::missing_no_override,{}};};
  WindowsLoginStartupPort native(context);
  struct Counting final:LoginStartupPort {
    WindowsLoginStartupPort& native;int writes{},opened{};
    explicit Counting(WindowsLoginStartupPort& port):native(port){}
    Result<LoginStartupSnapshot,Error> query() override{return native.query();}
    Result<bool,Error> set_enabled(bool enabled) override{++writes;return native.set_enabled(enabled);}
    Result<bool,Error> open_system_settings() override{++opened;return Result<bool,Error>::success(true);}
  } port(native);
  Fixture f;f.window.set_login_startup_port(&port);f.window.reload_and_show();QApplication::processEvents();
  auto* checkbox=f.window.findChild<QCheckBox*>("loginStartupCheckBox");HDRSHOT_CHECK(checkbox && !checkbox->isChecked());
  checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(checkbox->isChecked() && native.query().value().state==LoginStartupState::enabled);
  HDRSHOT_CHECK(port.writes==1 && port.opened==0 && login_dialog(f)==nullptr && f.store.save_attempts==0);
  f.window.refresh_login_startup();HDRSHOT_CHECK(port.writes==1 && checkbox->isChecked());
  checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(!checkbox->isChecked() && QDir(directory).entryList(QDir::Files).empty());
  checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(checkbox->isChecked() && port.writes==3 && port.opened==0 && login_dialog(f)==nullptr);
  HDRSHOT_CHECK(native.set_enabled(false).has_value());
#endif
}
void login_startup_success_and_signal_blocking() {
  MemoryLoginStartup port;Fixture f;
  f.window.reload_and_show();QApplication::processEvents();
  auto* checkbox=f.window.findChild<QCheckBox*>("loginStartupCheckBox");
  HDRSHOT_CHECK(checkbox && !checkbox->isVisible());
  f.window.set_login_startup_port(&port);QApplication::processEvents();
  HDRSHOT_CHECK(checkbox->isVisible() && !checkbox->isChecked() && port.writes==0);
  const auto before=port.reads;checkbox->click();
  HDRSHOT_CHECK(checkbox->isChecked() && port.reads==before+2 && port.writes==1);
  HDRSHOT_CHECK(login_dialog(f)==nullptr);
  f.window.refresh_login_startup();HDRSHOT_CHECK(port.writes==1);
  checkbox->click();HDRSHOT_CHECK(!checkbox->isChecked() && port.writes==2);
  HDRSHOT_CHECK(f.store.save_attempts==0 && login_dialog(f)==nullptr);
}
void login_startup_permission_roundtrip_requires_explicit_retry() {
  MemoryLoginStartup port;port.snapshot.state=LoginStartupState::requires_approval;port.snapshot.can_enable=false;port.snapshot.can_disable=true;
  Fixture f;f.window.set_login_startup_port(&port);f.window.reload_and_show();QApplication::processEvents();
  auto* checkbox=f.window.findChild<QCheckBox*>("loginStartupCheckBox");
  const auto before=port.reads;checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(!checkbox->isChecked() && port.writes==0 && port.reads==before+1);
  auto* dialog=login_dialog(f);HDRSHOT_CHECK(dialog && dialog->isVisible());
  HDRSHOT_CHECK(dialog->text()==QStringLiteral("平台授权说明"));
  QPushButton* settings=nullptr;for(auto* b:dialog->findChildren<QPushButton*>())if(b->text()==QStringLiteral("打开系统设置"))settings=b;
  HDRSHOT_CHECK(settings);
  const QPointer<QMessageBox> guarded_dialog(dialog);
  port.on_open=[&]{HDRSHOT_CHECK(!guarded_dialog || !guarded_dialog->isVisible());port.snapshot.state=LoginStartupState::enabled;port.snapshot.can_disable=true;};
  settings->click();QApplication::processEvents();QApplication::processEvents();
  HDRSHOT_CHECK(port.opened==1 && port.writes==0);
#ifndef Q_OS_WIN
  HDRSHOT_CHECK(!checkbox->isChecked());
#endif
  const auto return_reads=port.reads;
  QEvent activate(QEvent::WindowActivate);QApplication::sendEvent(&f.window,&activate);
#ifdef Q_OS_WIN
  HDRSHOT_CHECK(checkbox->isChecked() && port.reads==return_reads+1 && port.writes==0);
  f.window.findChild<QCheckBox*>("detailedLoggingCheckBox")->click();
  HDRSHOT_CHECK(checkbox->isChecked() && port.writes==0);
  port.snapshot.state=LoginStartupState::blocked;
  QApplication::sendEvent(&f.window,&activate);
  HDRSHOT_CHECK(!checkbox->isChecked() && port.writes==0);
  port.snapshot.state=LoginStartupState::enabled;
  QApplication::sendEvent(&f.window,&activate);
  HDRSHOT_CHECK(checkbox->isChecked() && port.writes==0);
#else
  HDRSHOT_CHECK(port.reads==return_reads);
  HDRSHOT_CHECK(!checkbox->isChecked() && port.writes==0);
  f.window.findChild<QCheckBox*>("detailedLoggingCheckBox")->click();
  HDRSHOT_CHECK(!checkbox->isChecked() && port.writes==0);
  const auto retry_reads=port.reads;checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(checkbox->isChecked() && port.reads==retry_reads+1 && port.writes==0);
#endif
  HDRSHOT_CHECK(login_dialog(f)==nullptr);
  // A normally closed/reopened page reads true OS state without carrying the
  // recovery-session display flag to a future settings session.
  port.snapshot.state=LoginStartupState::requires_approval;port.snapshot.can_enable=false;
  f.window.refresh_login_startup();checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(login_dialog(f));login_dialog(f)->reject();QApplication::processEvents();
  f.window.hide();port.snapshot.state=LoginStartupState::enabled;
  f.window.reload_and_show();QApplication::processEvents();
  HDRSHOT_CHECK(checkbox->isChecked() && port.writes==0);
}
void login_startup_unknown_and_late_failure_preserve_truth() {
  MemoryLoginStartup port;port.fail_query=true;Fixture f;f.window.set_login_startup_port(&port);
  f.window.reload_and_show();QApplication::processEvents();auto* checkbox=f.window.findChild<QCheckBox*>("loginStartupCheckBox");
  HDRSHOT_CHECK(checkbox->isEnabled() && checkbox->toolTip().contains(QStringLiteral("无法确认")));
  checkbox->click();QApplication::processEvents();HDRSHOT_CHECK(port.writes==0 && !checkbox->isChecked());
  HDRSHOT_CHECK(login_dialog(f) && login_dialog(f)->text().contains(QStringLiteral("FixtureDomain")));
  login_dialog(f)->reject();QApplication::processEvents();port.fail_query=false;port.fail_write=true;
  checkbox->click();QApplication::processEvents();
  HDRSHOT_CHECK(port.writes==1 && checkbox->isChecked());
  HDRSHOT_CHECK(login_dialog(f)->text().contains(QStringLiteral("99")));
  login_dialog(f)->reject();QApplication::processEvents();
}
void fixed_shortcut_groups_use_natural_columns() {
  Fixture f;f.window.reload_and_show(); f.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(1); QApplication::processEvents();
  for(int col=0;col<3;++col){auto* group=f.window.findChild<QWidget*>("fixedShortcutGroup"+QString::number(col));
    HDRSHOT_CHECK(group);auto* grid=qobject_cast<QGridLayout*>(group->layout());HDRSHOT_CHECK(grid&&grid->horizontalSpacing()==12);
  }
  for(const auto pair:{std::pair{1,3},std::pair{2,4}}){
    auto* a=f.window.findChild<QLabel*>("fixedOperation"+QString::number(pair.first));
    auto* b=f.window.findChild<QLabel*>("fixedOperation"+QString::number(pair.second));
    auto* ak=f.window.findChild<QLabel*>("fixedShortcut"+QString::number(pair.first));
    auto* bk=f.window.findChild<QLabel*>("fixedShortcut"+QString::number(pair.second));
    HDRSHOT_CHECK(a->width()==b->width() && ak->width()==bk->width());
    HDRSHOT_CHECK(a->alignment()==Qt::AlignCenter && b->alignment()==Qt::AlignCenter);
    HDRSHOT_CHECK(ak->mapToGlobal(QPoint{}).x()-a->mapToGlobal(QPoint{}).x()-a->width()==12);
    HDRSHOT_CHECK(a->width()==std::max(a->sizeHint().width(),b->sizeHint().width()));
    HDRSHOT_CHECK(ak->width()==std::max(ak->sizeHint().width(),bk->sizeHint().width()));
  }
}

void recording_hotkey_migrates_without_displacing_capture() {
  Fixture f;
  SettingsSnapshot settings;
  settings.global_capture_hotkey = "Command+Shift+2";
  const RecordingHotkeyDefaults defaults{"Command+Shift+9", "Command+Shift+8"};
  const auto resolve = [&] { return recording_hotkey_candidates(settings, f.input_platform, defaults); };
  HDRSHOT_CHECK((resolve() == std::vector<std::string>{"Command+Shift+9"}));
  settings.legacy_recording_toggle_hotkey = "Command+Shift+6";
  HDRSHOT_CHECK((resolve() == std::vector<std::string>{"Command+Shift+6", "Command+Shift+9"}));
  settings.legacy_recording_panel_hotkey = "Command+Shift+2";
  HDRSHOT_CHECK(resolve().front() == "Command+Shift+6");
  settings.legacy_recording_panel_hotkey = defaults.combined;
  HDRSHOT_CHECK(resolve().front() == "Command+Shift+6");
  settings.legacy_recording_panel_hotkey = "Command+Shift+4";
  HDRSHOT_CHECK((resolve() == std::vector<std::string>{"Command+Shift+4", "Command+Shift+6", "Command+Shift+9"}));
  settings.recording_hotkey = "Shift+Command+3";
  HDRSHOT_CHECK((resolve() == std::vector<std::string>{"Command+Shift+3"}));
  settings.recording_hotkey = "invalid";
  HDRSHOT_CHECK(resolve().front() == "Command+Shift+4");
  settings.legacy_recording_panel_hotkey.reset();
  settings.legacy_recording_toggle_hotkey = defaults.legacy_toggle;
  HDRSHOT_CHECK((resolve() == std::vector<std::string>{"Command+Shift+9", "Command+Shift+8"}));
  settings.legacy_recording_toggle_hotkey.reset();
  settings.global_capture_hotkey = defaults.combined;
  HDRSHOT_CHECK(resolve().empty());
}

void recording_settings_tabs_preferences_and_hotkey_recovery() {
  Fixture f; MemoryGlobalHotkey recorder;
  std::string active;
  f.window.set_recording_hotkey(recorder, {"Command+Shift+3", "Command+Shift+8"}, {}, [&](const auto& shortcut) { active = shortcut; });
  f.window.reload_and_show();
  auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs && tabs->count() == 5);
  HDRSHOT_CHECK(tabs->tabText(0) == "通用" && tabs->tabText(1) == "截图" && tabs->tabText(2) == "录屏" && tabs->tabText(3) == "分析" && tabs->tabText(4) == "贴图");
  tabs->setCurrentIndex(2); QApplication::processEvents();
  auto* chroma = f.window.findChild<QComboBox*>("recordingChromaCombo");
  auto* fps = f.window.findChild<QComboBox*>("recordingFrameRateCombo");
  auto* quality = f.window.findChild<QComboBox*>("recordingQualityCombo");
  auto* gamut = f.window.findChild<QComboBox*>("recordingSdrGamutCombo");
  auto* folder = f.window.findChild<QLabel*>("recordingFolderLabel");
  HDRSHOT_CHECK(chroma && fps && quality && gamut && folder);
  auto* file_type = f.window.findChild<QLabel*>("recordingFileTypeLabel");
  HDRSHOT_CHECK(file_type && file_type->text() == "MP4（H.265 硬编码）");
  HDRSHOT_CHECK(folder->text() == "/Pictures/SeriousShot/Recordings");
  chroma->setCurrentIndex(chroma->findData(int(RecordingChromaPreference::prefer_444)));
  fps->setCurrentIndex(fps->findData(120));
  quality->setCurrentIndex(quality->findData(int(RecordingQuality::high)));
  gamut->setCurrentIndex(gamut->findData(int(RecordingSdrGamut::display_p3)));
  HDRSHOT_CHECK(f.store.snapshot.recording_chroma == RecordingChromaPreference::prefer_444);
  HDRSHOT_CHECK(f.store.snapshot.recording_frame_rate == RecordingFrameRate::fps_120);
  HDRSHOT_CHECK(f.store.snapshot.recording_quality == RecordingQuality::high);
  HDRSHOT_CHECK(f.store.snapshot.recording_sdr_gamut == RecordingSdrGamut::display_p3);
  f.store.fail_next_save = true;
  quality->setCurrentIndex(quality->findData(int(RecordingQuality::low)));
  HDRSHOT_CHECK(f.store.snapshot.recording_quality == RecordingQuality::high);
  HDRSHOT_CHECK(quality->currentData().toInt() == int(RecordingQuality::high));
  auto* reset = f.window.findChild<QPushButton*>("resetRecordingHotkeyButton");
  HDRSHOT_CHECK(reset);
  recorder.fail_next = true; reset->click();
  HDRSHOT_CHECK(recorder.active().empty() && !f.store.snapshot.recording_hotkey);
  f.store.fail_next_save = true; reset->click();
  HDRSHOT_CHECK(recorder.active().empty() && !f.store.snapshot.recording_hotkey);
  reset->click();
  HDRSHOT_CHECK(recorder.active() == "Command+Shift+3" && f.store.snapshot.recording_hotkey == "Command+Shift+3");
  HDRSHOT_CHECK(active == "Command+Shift+3");
  HDRSHOT_CHECK(f.window.findChildren<QKeySequenceEdit*>("recordingHotkeyEdit").size() == 1);
}

void recording_hdr_gamut_is_fixed_below_sdr_gamut() {
  Fixture f;
  const bool chinese = Fixture::language_runtime->active_language() == UiLanguage::simplified_chinese;
  f.window.reload_and_show();
  auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs);
  tabs->setCurrentIndex(2);
  QApplication::processEvents();

  auto* sdr_gamut = f.window.findChild<QComboBox*>("recordingSdrGamutCombo");
  auto* hdr_gamut = f.window.findChild<QLabel*>("recordingHdrGamutLabel");
  auto* file_type = f.window.findChild<QLabel*>("recordingFileTypeLabel");
  auto* folder = f.window.findChild<QLabel*>("recordingFolderLabel");
  HDRSHOT_CHECK(sdr_gamut && hdr_gamut && file_type && folder);
  HDRSHOT_CHECK(hdr_gamut->isVisible() && file_type->isVisible() && folder->isVisible());

  auto* form = qobject_cast<QFormLayout*>(sdr_gamut->parentWidget()->layout());
  HDRSHOT_CHECK(form);
  int sdr_row = -1;
  QFormLayout::ItemRole sdr_role{};
  form->getWidgetPosition(sdr_gamut, &sdr_row, &sdr_role);
  HDRSHOT_CHECK(sdr_row >= 0 && sdr_role == QFormLayout::FieldRole);
  const auto field_at = [form](int row) {
    const auto* item = form->itemAt(row, QFormLayout::FieldRole);
    return item ? item->widget() : nullptr;
  };
  HDRSHOT_CHECK(field_at(sdr_row + 1) == hdr_gamut);
  HDRSHOT_CHECK(field_at(sdr_row + 2) == file_type);
  HDRSHOT_CHECK(field_at(sdr_row + 3) == folder);
  auto* label = qobject_cast<QLabel*>(form->labelForField(hdr_gamut));
  HDRSHOT_CHECK(label && label->text() == (chinese ? QStringLiteral("HDR 色域") : QStringLiteral("HDR gamut")));
  HDRSHOT_CHECK(hdr_gamut->x() == file_type->x());
  HDRSHOT_CHECK(hdr_gamut->text() == "BT.2020");
  HDRSHOT_CHECK(hdr_gamut->textInteractionFlags() == Qt::NoTextInteraction);
  HDRSHOT_CHECK(hdr_gamut->focusPolicy() == Qt::NoFocus);
  HDRSHOT_CHECK(file_type->text() == (chinese ? QStringLiteral("MP4（H.265 硬编码）")
                                             : QStringLiteral("MP4 (H.265 hardware encoding)")));
  HDRSHOT_CHECK(folder->text() == "/Pictures/SeriousShot/Recordings");
  HDRSHOT_CHECK(sdr_gamut->count() == 2 && sdr_gamut->currentText() == "BT.709");
  HDRSHOT_CHECK(f.store.save_attempts == 0);

  for (const auto gamut : {RecordingSdrGamut::display_p3, RecordingSdrGamut::bt709}) {
    const int index = sdr_gamut->findData(int(gamut));
    HDRSHOT_CHECK(index >= 0 && index != sdr_gamut->currentIndex());
    const int saves_before = f.store.save_attempts;
    sdr_gamut->setCurrentIndex(index);
    HDRSHOT_CHECK(f.store.snapshot.recording_sdr_gamut == gamut);
    HDRSHOT_CHECK(f.store.save_attempts == saves_before + 1);
    HDRSHOT_CHECK(hdr_gamut->text() == "BT.2020");

    f.window.close();
    f.window.reload_and_show();
    tabs->setCurrentIndex(2);
    QApplication::processEvents();
    HDRSHOT_CHECK(sdr_gamut->currentData().toInt() == int(gamut));
    HDRSHOT_CHECK(hdr_gamut->isVisible() && hdr_gamut->text() == "BT.2020");
    HDRSHOT_CHECK(f.store.save_attempts == saves_before + 1);
  }
}

void reset_button_restores_default_and_applies_immediately() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* edit = fixture.window.findChild<QKeySequenceEdit*>(QStringLiteral("globalHotkeyEdit"));
  auto* reset = fixture.window.findChild<QPushButton*>(
      QStringLiteral("resetGlobalHotkeyButton"));
  HDRSHOT_CHECK(edit != nullptr);
  HDRSHOT_CHECK(reset != nullptr);
  const auto expected = fixture.input_platform.display_global_hotkey("Command+Shift+2");
  HDRSHOT_CHECK(expected.has_value());
  HDRSHOT_CHECK(edit->keySequence() != expected.value());

  reset->click();

  HDRSHOT_CHECK(edit->keySequence() == expected.value());
  HDRSHOT_CHECK(fixture.store.snapshot.global_capture_hotkey == "Command+Shift+2");
  HDRSHOT_CHECK(fixture.hotkey.active() == "Command+Shift+2");
}

void editor_records_only_after_explicit_click_focus_and_drops_focus_on_deactivate() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* edit = fixture.window.findChild<QKeySequenceEdit*>(QStringLiteral("globalHotkeyEdit"));
  HDRSHOT_CHECK(edit != nullptr);
  HDRSHOT_CHECK(edit->focusPolicy() == Qt::NoFocus);
  HDRSHOT_CHECK(edit->testAttribute(Qt::WA_TransparentForMouseEvents));
  HDRSHOT_CHECK(QApplication::focusWidget() != edit);

  auto* customize = fixture.window.findChild<QPushButton*>(
      QStringLiteral("customizeGlobalHotkeyButton"));
  HDRSHOT_CHECK(customize != nullptr);
  customize->click();
  QApplication::processEvents();
  if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_NATIVE")) {
    // Native activation arrives asynchronously. Observe normal focus events;
    // never set focus or inject recording state to satisfy the assertion.
    QElapsedTimer activation_deadline;
    activation_deadline.start();
    while (QApplication::focusWidget() != edit && activation_deadline.elapsed() < 1500) {
      QApplication::processEvents();
      QThread::msleep(5);
    }
  }
  HDRSHOT_CHECK(QApplication::focusWidget() == edit);
  HDRSHOT_CHECK(edit->focusPolicy() == Qt::StrongFocus);
  QEvent deactivate(QEvent::WindowDeactivate);
  QApplication::sendEvent(&fixture.window, &deactivate);
  HDRSHOT_CHECK(QApplication::focusWidget() != edit);

  const auto unchanged = edit->keySequence();
  QKeyEvent unrelated_key(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier);
  QApplication::sendEvent(&fixture.window, &unrelated_key);
  HDRSHOT_CHECK(edit->keySequence() == unchanged);
}

void custom_button_is_the_only_entry_to_recording_and_command_round_trips() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* edit = fixture.window.findChild<QKeySequenceEdit*>(QStringLiteral("globalHotkeyEdit"));
  auto* customize = fixture.window.findChild<QPushButton*>(
      QStringLiteral("customizeGlobalHotkeyButton"));
  auto* folder = fixture.window.findChild<QLineEdit*>(
      QStringLiteral("defaultSaveFolderEdit"));
  HDRSHOT_CHECK(edit != nullptr);
  HDRSHOT_CHECK(customize != nullptr);
  HDRSHOT_CHECK(folder != nullptr);
  HDRSHOT_CHECK(fixture.window.findChild<QPushButton*>(
                    QStringLiteral("applySettingsButton")) == nullptr);

  const auto original = edit->keySequence();
  QKeyEvent accidental(QEvent::KeyPress, Qt::Key_2,
      Qt::ControlModifier | Qt::ShiftModifier);
  QApplication::sendEvent(&fixture.window, &accidental);
  HDRSHOT_CHECK(edit->keySequence() == original);

  customize->click();
  QApplication::processEvents();
  QKeyEvent command_shift_2(QEvent::KeyPress, Qt::Key_2,
      Qt::ControlModifier | Qt::ShiftModifier);
  QApplication::sendEvent(edit, &command_shift_2);
  QKeyEvent command_shift_2_release(QEvent::KeyRelease, Qt::Key_2,
      Qt::ControlModifier | Qt::ShiftModifier);
  QApplication::sendEvent(edit, &command_shift_2_release);
  QApplication::processEvents();
  const auto canonical = fixture.input_platform.canonical_global_hotkey(
      edit->keySequence());
  HDRSHOT_CHECK(canonical.has_value());
  HDRSHOT_CHECK(canonical.value() == "Command+Shift+2");
  HDRSHOT_CHECK(edit->focusPolicy() == Qt::NoFocus);
  HDRSHOT_CHECK(fixture.store.snapshot.global_capture_hotkey == "Command+Shift+2");
  HDRSHOT_CHECK(fixture.hotkey.active() == "Command+Shift+2");

  customize->click();
  QApplication::processEvents();
  HDRSHOT_CHECK(edit->keySequence().isEmpty());
  QMouseEvent outside(
      QEvent::MouseButtonPress, QPointF(2, 2), QPointF(2, 2), QPointF(2, 2),
      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(folder, &outside);
  HDRSHOT_CHECK(edit->keySequence() != QKeySequence{});
  HDRSHOT_CHECK(edit->focusPolicy() == Qt::NoFocus);
}

void general_rows_are_wide_aligned_and_folder_actions_are_explicit() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* hotkey = fixture.window.findChild<QKeySequenceEdit*>(QStringLiteral("globalHotkeyEdit"));
  auto* folder = fixture.window.findChild<QLineEdit*>(QStringLiteral("defaultSaveFolderEdit"));
  auto* customize = fixture.window.findChild<QPushButton*>(
      QStringLiteral("customizeGlobalHotkeyButton"));
  auto* reset = fixture.window.findChild<QPushButton*>(
      QStringLiteral("resetGlobalHotkeyButton"));
  auto* choose = fixture.window.findChild<QPushButton*>(
      QStringLiteral("chooseDefaultSaveFolderButton"));
  auto* open = fixture.window.findChild<QPushButton*>(
      QStringLiteral("openDefaultSaveFolderButton"));
  auto* open_logs = fixture.window.findChild<QPushButton*>(
      QStringLiteral("openLogsFolderButton"));
  auto* build_timestamp = fixture.window.findChild<QLabel*>(
      QStringLiteral("buildIdentityLabel"));
  auto* format = fixture.window.findChild<QComboBox*>(QStringLiteral("saveFormatCombo"));
  auto* diffuse_white = fixture.window.findChild<QComboBox*>(
      QStringLiteral("pqDiffuseWhiteCombo"));
  auto* precision = fixture.window.findChild<QComboBox*>(
      QStringLiteral("hdrPqPrecisionCombo"));
  auto* ultra_hdr_quality = fixture.window.findChild<QComboBox*>(
      QStringLiteral("ultraHdrJpegQualityCombo"));
  auto* enter_action = fixture.window.findChild<QComboBox*>(
      QStringLiteral("enterCompletionActionCombo"));
  auto* double_click_action = fixture.window.findChild<QComboBox*>(
      QStringLiteral("doubleClickCompletionActionCombo"));
  auto* author = fixture.window.findChild<QLabel*>(QStringLiteral("authorLabel"));
  auto* description = fixture.window.findChild<QLabel*>(
      QStringLiteral("settingsDescriptionLabel"));
  auto* general_label = fixture.window.findChild<QLabel*>(
      QStringLiteral("generalSectionLabel"));
  auto* fixed_label = fixture.window.findChild<QLabel*>(
      QStringLiteral("fixedOperationsSectionLabel"));
  auto* general_container = fixture.window.findChild<QGroupBox*>(
      QStringLiteral("generalSettingsContainer"));
  auto* fixed_container = fixture.window.findChild<QGroupBox*>(
      QStringLiteral("fixedOperationsContainer"));
  HDRSHOT_CHECK(hotkey != nullptr && folder != nullptr && customize != nullptr);
  HDRSHOT_CHECK(reset != nullptr && choose != nullptr && open != nullptr);
  HDRSHOT_CHECK(open_logs != nullptr && format != nullptr && diffuse_white != nullptr &&
                precision != nullptr && ultra_hdr_quality != nullptr &&
                enter_action != nullptr &&
                double_click_action != nullptr);
  HDRSHOT_CHECK(build_timestamp != nullptr);
  HDRSHOT_CHECK(author != nullptr && author->text() == QStringLiteral("by OverDrive"));
  HDRSHOT_CHECK(description == nullptr && general_label != nullptr && fixed_label != nullptr);
  auto* title = fixture.window.findChild<QLabel*>("settingsTitleLabel");
  HDRSHOT_CHECK(title && title->text() == QStringLiteral("SeriousShot"));
  auto* tabs = fixture.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs && tabs->y() - title->geometry().bottom() <= 20);
  HDRSHOT_CHECK(general_container != nullptr && fixed_container != nullptr);
  HDRSHOT_CHECK(fixture.window.findChild<QWidget*>(
                    QStringLiteral("completionActionSeparator")) == nullptr);
  HDRSHOT_CHECK(fixture.window.windowTitle() == QStringLiteral("SeriousShot 设置"));
  const auto title_x = title->mapTo(&fixture.window, QPoint{}).x();
  HDRSHOT_CHECK(general_label->mapTo(&fixture.window, QPoint{}).x() >= title_x);
  HDRSHOT_CHECK(tabs->widget(0)->isAncestorOf(general_container));
  HDRSHOT_CHECK(tabs->widget(1)->isAncestorOf(fixed_container));
  HDRSHOT_CHECK(general_label->font().pointSizeF() == fixture.window.font().pointSizeF());
  HDRSHOT_CHECK(fixed_label->font().pointSizeF() == fixture.window.font().pointSizeF());
  HDRSHOT_CHECK(general_label->geometry().bottom() < general_container->geometry().top());
  HDRSHOT_CHECK(fixed_label->geometry().bottom() < fixed_container->geometry().top());
  tabs->setCurrentIndex(1); QApplication::processEvents();
  HDRSHOT_CHECK(hotkey->width() >= 160);
  HDRSHOT_CHECK(folder->width() >= 160);
  HDRSHOT_CHECK(
      hotkey->mapTo(&fixture.window, QPoint{hotkey->width(), 0}).x() <=
      customize->mapTo(&fixture.window, QPoint{}).x());
  HDRSHOT_CHECK(
      folder->mapTo(&fixture.window, QPoint{folder->width(), 0}).x() <=
      choose->mapTo(&fixture.window, QPoint{}).x());
  HDRSHOT_CHECK(customize->width() == choose->width());
  HDRSHOT_CHECK(reset->width() == open->width());

  HDRSHOT_CHECK(format->currentText() ==
                QStringLiteral("PNG（SDR：Display P3 ICC；HDR：Display P3 PQ）"));
  HDRSHOT_CHECK(diffuse_white->currentText() == QStringLiteral("203 nit"));
  HDRSHOT_CHECK(diffuse_white->toolTip().contains(QStringLiteral("只影响 HDR")));
  HDRSHOT_CHECK(precision->currentText() == QStringLiteral("小体积（10-bit PQ，默认）"));
  HDRSHOT_CHECK(precision->toolTip().contains(QStringLiteral("16-bit RGB")));
  HDRSHOT_CHECK(!ultra_hdr_quality->isVisible());
  HDRSHOT_CHECK(
      ultra_hdr_quality->currentText() == QStringLiteral("均衡（95，默认）"));
  HDRSHOT_CHECK(enter_action->currentText() == QStringLiteral("复制到剪贴板"));
  HDRSHOT_CHECK(double_click_action->currentText() == QStringLiteral("复制到剪贴板"));
  HDRSHOT_CHECK(folder->toolTip() == folder->text());
  HDRSHOT_CHECK(build_timestamp->text().startsWith(QStringLiteral("版本 ") +
      QString::fromLatin1(hdrshot::product_version().data(), static_cast<qsizetype>(hdrshot::product_version().size()))));
  HDRSHOT_CHECK(!build_timestamp->text().contains(QStringLiteral("构建时间")));
  const auto timestamp = QDateTime::fromString(QString::fromLatin1(
      hdrshot::source_commit_timestamp().data(), static_cast<qsizetype>(hdrshot::source_commit_timestamp().size())), Qt::ISODate);
  HDRSHOT_CHECK(build_timestamp->toolTip().contains(timestamp.isValid()
      ? timestamp.toUTC().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss 'UTC'")) : QStringLiteral("未知")));
  HDRSHOT_CHECK(build_timestamp->toolTip().contains(QStringLiteral("含未提交修改")) == hdrshot::source_modified());
  // Cocoa has separate native class palettes: QLabel WindowText is opaque,
  // while a plain QWidget's WindowText can use system alpha. Compare label peers
  // in every group, and prohibit an explicit identity override.
  HDRSHOT_CHECK(!build_timestamp->testAttribute(Qt::WA_SetPalette));
  for (const auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
    HDRSHOT_CHECK(build_timestamp->palette().color(group, QPalette::WindowText) ==
                  author->palette().color(group, QPalette::WindowText));
  }
  HDRSHOT_CHECK(
      build_timestamp->mapTo(&fixture.window, QPoint{}).x() <
      open_logs->mapTo(&fixture.window, QPoint{}).x());

  open->click();
  open_logs->click();
  HDRSHOT_CHECK(fixture.folder_opener.requests.size() == 2);
  HDRSHOT_CHECK(fixture.folder_opener.requests[0].exact_path == "/Pictures/SeriousShot");
  HDRSHOT_CHECK(fixture.folder_opener.requests[1].exact_path ==
                "/Application Support/SeriousShot/logs");
}

void completion_actions_and_precision_apply_immediately() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* enter_action = fixture.window.findChild<QComboBox*>(
      QStringLiteral("enterCompletionActionCombo"));
  auto* double_click_action = fixture.window.findChild<QComboBox*>(
      QStringLiteral("doubleClickCompletionActionCombo"));
  auto* precision = fixture.window.findChild<QComboBox*>(
      QStringLiteral("hdrPqPrecisionCombo"));
  HDRSHOT_CHECK(enter_action != nullptr && double_click_action != nullptr &&
                precision != nullptr);

  enter_action->setCurrentIndex(enter_action->findData(
      static_cast<int>(CompletionAction::save_default)));
  HDRSHOT_CHECK(
      fixture.store.snapshot.enter_completion_action == CompletionAction::save_default);
  HDRSHOT_CHECK(
      fixture.store.snapshot.double_click_completion_action ==
      CompletionAction::copy_to_clipboard);

  double_click_action->setCurrentIndex(double_click_action->findData(
      static_cast<int>(CompletionAction::save_as)));
  HDRSHOT_CHECK(
      fixture.store.snapshot.double_click_completion_action == CompletionAction::save_as);

  precision->setCurrentIndex(precision->findData(
      static_cast<int>(HdrPqPrecision::bits_16)));
  HDRSHOT_CHECK(fixture.store.snapshot.hdr_pq_precision == HdrPqPrecision::bits_16);
}

void windows_capture_compatibility_controls_are_transactional() {
#ifdef Q_OS_WIN
  Fixture fixture;
  fixture.store.snapshot.windows_capture_gain_enabled = false;
  fixture.store.snapshot.windows_capture_bypass_sdr_white_enabled = false;
  fixture.store.snapshot.windows_scrgb_gain = 0.5;
  int notifications = 0;
  fixture.window.set_applied([&](const SettingsSnapshot&) { ++notifications; });
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* gain = fixture.window.findChild<QLineEdit*>("windowsScRgbGainEdit");
  auto* parent = fixture.window.findChild<QCheckBox*>(
      "windowsCaptureCompatibilityCheckBox");
  auto* gain_check = fixture.window.findChild<QCheckBox*>(
      "windowsCaptureGainCheckBox");
  auto* bypass = fixture.window.findChild<QCheckBox*>(
      "windowsCaptureBypassSdrWhiteCheckBox");
  auto* help = fixture.window.findChild<QLabel*>(
      "windowsCaptureCompatibilityHelp");
  HDRSHOT_CHECK(gain && parent && gain_check && bypass && help);
  HDRSHOT_CHECK(parent->text().isEmpty());
  HDRSHOT_CHECK(parent->accessibleName()==QStringLiteral("Win 10 截图亮度兼容"));
  auto* row=parent->parentWidget();
  auto* form=qobject_cast<QFormLayout*>(row->parentWidget()->layout());
  HDRSHOT_CHECK(form);
  auto* label=qobject_cast<QLabel*>(form->labelForField(row));
  HDRSHOT_CHECK(label && label->text()==QStringLiteral("Win 10 截图亮度兼容"));
  HDRSHOT_CHECK(gain_check->text() == QStringLiteral("scRGB gain ="));
  HDRSHOT_CHECK(help->text() == QStringLiteral(
      "异常时可开启"));
  HDRSHOT_CHECK(parent->checkState() == Qt::Unchecked);
  HDRSHOT_CHECK(!gain_check->isEnabled() && !bypass->isEnabled() && !gain->isEnabled());
  HDRSHOT_CHECK(gain->text() == "0.5");

  const auto click_once = [&](QCheckBox* control) {
    const auto saves = fixture.store.save_attempts;
    const auto notices = notifications;
    control->click();
    HDRSHOT_CHECK(fixture.store.save_attempts == saves + 1);
    HDRSHOT_CHECK(notifications == notices + 1);
  };
  click_once(parent);
  HDRSHOT_CHECK(parent->checkState() == Qt::Checked);
  HDRSHOT_CHECK(gain_check->isChecked() && bypass->isChecked());
  HDRSHOT_CHECK(gain_check->isEnabled() && bypass->isEnabled() && gain->isEnabled());
  click_once(gain_check);
  HDRSHOT_CHECK(parent->checkState() == Qt::PartiallyChecked);
  HDRSHOT_CHECK(!gain_check->isChecked() && bypass->isChecked() && !gain->isEnabled());
  click_once(gain_check);
  HDRSHOT_CHECK(parent->checkState() == Qt::Checked);
  click_once(bypass);
  HDRSHOT_CHECK(parent->checkState() == Qt::PartiallyChecked);
  click_once(gain_check);
  HDRSHOT_CHECK(parent->checkState() == Qt::Unchecked);
  HDRSHOT_CHECK(!gain_check->isEnabled() && !bypass->isEnabled());
  click_once(parent);
  HDRSHOT_CHECK(parent->checkState() == Qt::Checked);
  click_once(parent);
  HDRSHOT_CHECK(parent->checkState() == Qt::Unchecked);
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 0.5);

  fixture.store.snapshot.windows_capture_gain_enabled = true;
  fixture.store.snapshot.windows_capture_bypass_sdr_white_enabled = false;
  fixture.window.reload_and_show();
  HDRSHOT_CHECK(parent->checkState() == Qt::PartiallyChecked);
  click_once(parent);
  HDRSHOT_CHECK(parent->checkState() == Qt::Checked);
  HDRSHOT_CHECK(gain_check->isChecked() && bypass->isChecked());

  gain->setFocus();
  gain->setText("1.0");
  gain->clearFocus();
  QApplication::processEvents();
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 1.0);
  HDRSHOT_CHECK(gain_check->isChecked() && parent->checkState() == Qt::Checked);
  click_once(parent);
  click_once(parent);
  HDRSHOT_CHECK(gain->text() == "1.0");
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 1.0);
  gain->setFocus();
  gain->setText("2.5");
  QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(gain, &escape);
  HDRSHOT_CHECK(gain->text() == "1.0");
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 1.0);

  fixture.store.fail_next_save = true;
  const auto before_failure = notifications;
  bypass->click();
  HDRSHOT_CHECK(parent->checkState() == Qt::Checked && bypass->isChecked());
  HDRSHOT_CHECK(notifications == before_failure);
  gain->setFocus();
  gain->setText("nan");
  bypass->click();
  HDRSHOT_CHECK(gain->text() == "1.0" && bypass->isChecked());
  HDRSHOT_CHECK(notifications == before_failure);
  fixture.store.snapshot.windows_capture_gain_enabled = false;
  fixture.store.snapshot.windows_capture_bypass_sdr_white_enabled = true;
  fixture.window.reload_and_show();
  HDRSHOT_CHECK(parent->checkState() == Qt::PartiallyChecked);
  HDRSHOT_CHECK(!gain_check->isChecked() && bypass->isChecked());
  HDRSHOT_CHECK(!gain->isEnabled());
  fixture.store.snapshot.windows_scrgb_gain = 1.1234567890123;
  fixture.window.reload_and_show();
  click_once(parent);
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 1.1234567890123);
#else
  Fixture fixture;
  HDRSHOT_CHECK(fixture.window.findChild<QLineEdit*>("windowsScRgbGainEdit") == nullptr);
  HDRSHOT_CHECK(fixture.window.findChild<QCheckBox*>("windowsCaptureCompatibilityCheckBox") == nullptr);
#endif
}

void windows_capture_click_commits_pending_gain_once() {
#ifdef Q_OS_WIN
  Fixture fixture;
  fixture.store.snapshot.windows_capture_gain_enabled = true;
  fixture.store.snapshot.windows_capture_bypass_sdr_white_enabled = true;
  fixture.store.snapshot.windows_scrgb_gain = 0.5;
  int notifications = 0;
  fixture.window.set_applied([&](const SettingsSnapshot&) { ++notifications; });
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* gain = fixture.window.findChild<QLineEdit*>("windowsScRgbGainEdit");
  auto* bypass = fixture.window.findChild<QCheckBox*>(
      "windowsCaptureBypassSdrWhiteCheckBox");
  auto* scroll = fixture.window.findChild<QScrollArea*>(
      "screenshotSettingsScrollArea");
  auto* tabs = fixture.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(gain && bypass && scroll && tabs);
  tabs->setCurrentIndex(1);
  QApplication::processEvents();
  HDRSHOT_CHECK(gain->isVisible() && bypass->isVisible() && scroll->isAncestorOf(bypass));
  scroll->ensureWidgetVisible(bypass);
  QApplication::processEvents();
  gain->setFocus();
  HDRSHOT_CHECK(gain->hasFocus());
  gain->setText("1.274008");
  const auto saves = fixture.store.save_attempts;
  const QPoint local{8, bypass->height() / 2};
  const QPoint window_local = bypass->mapTo(&fixture.window, local);
  const QPoint global = bypass->mapToGlobal(local);
  QMouseEvent press(QEvent::MouseButtonPress, QPointF(window_local), QPointF(global),
      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(fixture.window.windowHandle(), &press);
  HDRSHOT_CHECK(!gain->hasFocus());
  HDRSHOT_CHECK(fixture.store.save_attempts == saves);
  QMouseEvent release(QEvent::MouseButtonRelease, QPointF(window_local), QPointF(global),
      Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(fixture.window.windowHandle(), &release);
  QApplication::processEvents();
  HDRSHOT_CHECK(fixture.store.save_attempts == saves + 1);
  HDRSHOT_CHECK(notifications == 1);
  HDRSHOT_CHECK(fixture.store.snapshot.windows_scrgb_gain == 1.274008);
  HDRSHOT_CHECK(fixture.store.snapshot.windows_capture_gain_enabled);
  HDRSHOT_CHECK(!fixture.store.snapshot.windows_capture_bypass_sdr_white_enabled);
  HDRSHOT_CHECK(gain->text() == "1.274008");
#endif
}

void failed_auto_apply_restores_the_last_valid_snapshot() {
  Fixture fixture;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* enter_action = fixture.window.findChild<QComboBox*>(
      QStringLiteral("enterCompletionActionCombo"));
  HDRSHOT_CHECK(enter_action != nullptr);
  HDRSHOT_CHECK(
      fixture.store.snapshot.enter_completion_action ==
      CompletionAction::copy_to_clipboard);

  fixture.store.fail_next_save = true;
  enter_action->setCurrentIndex(enter_action->findData(
      static_cast<int>(CompletionAction::save_default)));
  HDRSHOT_CHECK(
      fixture.store.snapshot.enter_completion_action ==
      CompletionAction::copy_to_clipboard);
  HDRSHOT_CHECK(
      enter_action->currentData().toInt() ==
      static_cast<int>(CompletionAction::copy_to_clipboard));
}

void save_format_switches_only_the_relevant_quality_rows() {
  Fixture fixture;
  SettingsSnapshot applied = fixture.store.snapshot;
  fixture.window.set_applied([&](const SettingsSnapshot& snapshot) { applied = snapshot; });
  fixture.window.reload_and_show();
  fixture.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(1);
  QApplication::processEvents();
  QApplication::processEvents();
  auto* format = fixture.window.findChild<QComboBox*>(QStringLiteral("saveFormatCombo"));
  auto* diffuse_white = fixture.window.findChild<QComboBox*>(
      QStringLiteral("pqDiffuseWhiteCombo"));
  auto* precision = fixture.window.findChild<QComboBox*>(
      QStringLiteral("hdrPqPrecisionCombo"));
  auto* quality = fixture.window.findChild<QComboBox*>(
      QStringLiteral("ultraHdrJpegQualityCombo"));
  HDRSHOT_CHECK(
      format != nullptr && diffuse_white != nullptr && precision != nullptr &&
      quality != nullptr);
  const auto png_position = format->mapTo(&fixture.window, QPoint{});
  const auto png_width = format->width();
  const auto png_viewport_width = fixture.window.findChild<QScrollArea*>("screenshotSettingsScrollArea")->viewport()->width();
  auto* format_scroll = fixture.window.findChild<QScrollArea*>("screenshotSettingsScrollArea");

  format->setCurrentIndex(format->findData(
      static_cast<int>(SaveFormat::ultra_hdr_jpeg)));
  // The next capture reads this callback snapshot immediately, without another event turn.
  HDRSHOT_CHECK(applied.save_format == SaveFormat::ultra_hdr_jpeg);
  QApplication::processEvents();
  HDRSHOT_CHECK(fixture.store.snapshot.save_format == SaveFormat::ultra_hdr_jpeg);
  HDRSHOT_CHECK(format->currentText() == QStringLiteral("JPEG（ISO 21496-1 + XMP）"));
  HDRSHOT_CHECK(!diffuse_white->isVisible());
  HDRSHOT_CHECK(!precision->isVisible());
  HDRSHOT_CHECK(quality->isVisible());
  HDRSHOT_CHECK(format->mapTo(&fixture.window, QPoint{}) == png_position);
  HDRSHOT_CHECK(format->width() == png_width);
  HDRSHOT_CHECK(quality->mapTo(&fixture.window, QPoint{}).x() == png_position.x());

  quality->setCurrentIndex(quality->findData(
      static_cast<int>(UltraHdrJpegQuality::compact)));
  HDRSHOT_CHECK(
      fixture.store.snapshot.ultra_hdr_jpeg_quality ==
      UltraHdrJpegQuality::compact);
  format->setCurrentIndex(format->findData(
      static_cast<int>(SaveFormat::png_display_p3_dual_range)));
  HDRSHOT_CHECK(applied.save_format == SaveFormat::png_display_p3_dual_range);
  QApplication::processEvents();
  HDRSHOT_CHECK(diffuse_white->isVisible());
  HDRSHOT_CHECK(precision->isVisible());
  HDRSHOT_CHECK(!quality->isVisible());
  HDRSHOT_CHECK(format->mapTo(&fixture.window, QPoint{}) == png_position);
  HDRSHOT_CHECK(format_scroll);
  HDRSHOT_CHECK(format->width() - png_width ==
      format_scroll->viewport()->width() - png_viewport_width);
  HDRSHOT_CHECK(
      fixture.store.snapshot.ultra_hdr_jpeg_quality ==
      UltraHdrJpegQuality::compact);
}

void screenshot_sections_keep_exact_gaps_while_scrolling() {
  Fixture fixture;
  auto& window = fixture.window;
  window.reload_and_show();
  window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(1);
  QApplication::processEvents();
  const bool english = Fixture::language_runtime->active_language() == UiLanguage::english;
  auto* scroll = window.findChild<QScrollArea*>("screenshotSettingsScrollArea");
  auto* capture = window.findChild<QGroupBox*>("screenshotSettingsContainer");
  auto* shortcuts = window.findChild<QGroupBox*>("fixedOperationsContainer");
  auto* first = window.findChild<QLabel*>("screenshotSectionLabel");
  auto* second = window.findChild<QLabel*>("fixedOperationsSectionLabel");
  auto* format = window.findChild<QComboBox*>("saveFormatCombo");
  auto* status = window.findChild<QLabel*>("settingsStatusLabel");
  auto* precision = window.findChild<QComboBox*>("hdrPqPrecisionCombo");
  auto* quality = window.findChild<QComboBox*>("ultraHdrJpegQualityCombo");
  HDRSHOT_CHECK(scroll && capture && shortcuts && first && second && format && status);
  HDRSHOT_CHECK(precision && quality);
  HDRSHOT_CHECK(first->text() == (english ? "Screenshot" : "截图"));
  HDRSHOT_CHECK(second->text() == (english ? "Capture shortcuts" : "截图界面固定操作"));
  auto* content = scroll->widget();
  auto* bar = scroll->verticalScrollBar();
  for (const QWidget* child : std::array<QWidget*, 4>{first, capture, second, shortcuts})
    HDRSHOT_CHECK(content->isAncestorOf(child) && child->isVisible());
  const auto gap = [content](const QWidget* above, const QWidget* below) {
    return below->mapTo(content, QPoint{}).y() -
           above->mapTo(content, QPoint(0, above->height())).y();
  };

  // Measure the actual production default and minimum before lowering the
  // minimum height for the original 860-wide scroll stress fixtures.
  const auto minimum = window.minimumSize();
  QList<QSize> sizes{window.size(), minimum};
  for (int height : {770, 730, 480})
    if (!sizes.contains(QSize(860, height))) sizes.append(QSize(860, height));
  for (const QSize size : sizes) {
    if (size.height() < minimum.height())
      window.setMinimumHeight(480);
    window.resize(size);
    int previous_range = -1;
    for (const auto target : {SaveFormat::ultra_hdr_jpeg, SaveFormat::png_display_p3_dual_range,
                              SaveFormat::ultra_hdr_jpeg, SaveFormat::png_display_p3_dual_range}) {
      format->setCurrentIndex(format->findData(int(target)));
      HDRSHOT_CHECK(fixture.store.snapshot.save_format == target);
      const auto success = status->text();
      HDRSHOT_CHECK(status->isVisible() && !success.isEmpty());
      enum class Message { success, error, hidden };
      for (const auto message : {Message::success, Message::error, Message::hidden}) {
        if (message == Message::error) {
          // A rejected change must restore the same visible format rows.
          fixture.store.fail_next_save = true;
          const auto other = target == SaveFormat::ultra_hdr_jpeg
              ? SaveFormat::png_display_p3_dual_range : SaveFormat::ultra_hdr_jpeg;
          format->setCurrentIndex(format->findData(int(other)));
          HDRSHOT_CHECK(!status->text().isEmpty() && status->text() != success);
        } else if (message == Message::hidden) {
          status->hide();
        }
        for (int i = 0; i < 6; ++i) QApplication::processEvents();
        HDRSHOT_CHECK(window.size() == size && status->isVisible() == (message != Message::hidden));
        HDRSHOT_CHECK(format->currentData().toInt() == int(target));
        HDRSHOT_CHECK(precision->isVisible() == (target == SaveFormat::png_display_p3_dual_range));
        HDRSHOT_CHECK(quality->isVisible() == (target == SaveFormat::ultra_hdr_jpeg));
        HDRSHOT_CHECK(first->height() >= first->minimumSizeHint().height());
        HDRSHOT_CHECK(second->height() >= second->minimumSizeHint().height());
        const int top = gap(first, capture);
        const int between = gap(capture, second);
        const int bottom = gap(second, shortcuts);
        if (previous_range < 0)
          std::printf("screenshot %dx%d dpr=%.2f palette=%s gaps=%d/%d/%d DIP\n",
                      window.width(), window.height(), window.devicePixelRatioF(),
                      window.palette().color(QPalette::Window).lightness() < 128 ? "dark" : "light",
                      top, between, bottom);
        HDRSHOT_CHECK(top == 6 && between == 18 && bottom == 6);
        HDRSHOT_CHECK(capture->height() >= capture->minimumSizeHint().height());
        HDRSHOT_CHECK(shortcuts->height() >= shortcuts->minimumSizeHint().height());
        if (size.height() == 480) {
          HDRSHOT_CHECK(bar->maximum() > 0);
          if (message == Message::success && previous_range >= 0) {
            if (target == SaveFormat::png_display_p3_dual_range)
              HDRSHOT_CHECK(bar->maximum() > previous_range);
            else
              HDRSHOT_CHECK(bar->maximum() < previous_range);
          }
        }
        if (message == Message::success) previous_range = bar->maximum();
        bar->setValue(bar->maximum());
        for (int i = 0; i < 3; ++i) QApplication::processEvents();
        HDRSHOT_CHECK(shortcuts->mapTo(scroll->viewport(), QPoint{}).y() >= 0);
        HDRSHOT_CHECK(shortcuts->mapTo(scroll->viewport(), QPoint(0, shortcuts->height())).y()
                      <= scroll->viewport()->height());
        auto* page = scroll->parentWidget();
        HDRSHOT_CHECK(page->height() - shortcuts->mapTo(page, QPoint(0, shortcuts->height())).y()
                      >= page->layout()->contentsMargins().bottom());
        bar->setValue(0);
      }
    }
  }
}

void saved_reading_names_are_localized_and_all_chips_are_reachable() {
  const bool english = Fixture::language_runtime->active_language() == UiLanguage::english;
  const QString edr = english ? "Linear P3 · EDR" : "线性 P3 · EDR";
  Fixture fixture;
  auto& window = fixture.window;
  auto& defaults = fixture.store.snapshot.analysis_defaults;
  defaults.magnifier.selected.fill(true);
  defaults.analyzer.selected.fill(true);
  window.reload_and_show();
  window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(3);
  window.resize(window.minimumSize());
  for (int i = 0; i < 6; ++i) QApplication::processEvents();
  HDRSHOT_CHECK(window.size() == window.minimumSize());
  HDRSHOT_CHECK(fixture.store.save_attempts == 0);
  auto* scroll = window.findChild<QScrollArea*>("analysisSettingsScrollArea");
  HDRSHOT_CHECK(scroll && scroll->horizontalScrollBar()->maximum() == 0);
  const auto check_selector = [&](const QString& name, int count) {
    auto* chips = window.findChild<QWidget*>(name + "Chips");
    HDRSHOT_CHECK(chips);
    std::vector<QRect> previous;
    for (int i = 0; i < count; ++i) {
      auto* option = window.findChild<QCheckBox*>(name + "Option" + QString::number(i));
      auto* chip = chips->findChild<QWidget*>(name + "Chip" + QString::number(i));
      HDRSHOT_CHECK(option && option->isChecked() && chip && chip->isVisible());
      const auto* label = chip->findChild<QLabel*>();
      HDRSHOT_CHECK(label && label->text() == option->text());
      if (!i) HDRSHOT_CHECK(label->text() == edr);
      HDRSHOT_CHECK(label->width() >= label->sizeHint().width());
      HDRSHOT_CHECK(label->height() >= label->sizeHint().height());
      HDRSHOT_CHECK(chips->rect().contains(chip->geometry()));
      for (const auto& rect : previous) HDRSHOT_CHECK(!rect.intersects(chip->geometry()));
      previous.push_back(chip->geometry());
      scroll->ensureWidgetVisible(chip);
      QApplication::processEvents();
      const QRect visible(chip->mapTo(scroll->viewport(), QPoint{}), chip->size());
      HDRSHOT_CHECK(scroll->viewport()->rect().contains(visible));
    }
    HDRSHOT_CHECK(!window.findChild<QCheckBox*>(name + "Option" + QString::number(count)));
  };
  check_selector("magnifierReadings", 13);
  check_selector("analyzerReadings", 7);
  HDRSHOT_CHECK(window.findChild<QCheckBox*>("magnifierReadingsOption7")->text() ==
                (english ? "Linear YRGB / nit · BT.2020" : "线性 YRGB / nit · BT.2020"));

  const auto rows = magnifier_scalar_rows({}, defaults.magnifier);
  HDRSHOT_CHECK(!rows.empty() && rows.front().heading && rows.front().name == edr);
}

void iso_jpeg_label_preserves_existing_format_and_quality() {
  Fixture fixture;
  // No persisted enum/schema migration for a display-name change.
  fixture.store.snapshot.save_format = SaveFormat::ultra_hdr_jpeg;
  fixture.store.snapshot.ultra_hdr_jpeg_quality = UltraHdrJpegQuality::maximum;
  const auto revision = fixture.store.snapshot.revision;
  fixture.window.reload_and_show();
  QApplication::processEvents();
  auto* format = fixture.window.findChild<QComboBox*>(QStringLiteral("saveFormatCombo"));
  auto* quality = fixture.window.findChild<QComboBox*>(QStringLiteral("ultraHdrJpegQualityCombo"));
  HDRSHOT_CHECK(format && quality);
  HDRSHOT_CHECK(format->currentText() == QStringLiteral("JPEG（ISO 21496-1 + XMP）"));
  HDRSHOT_CHECK(format->currentData().toInt() == static_cast<int>(SaveFormat::ultra_hdr_jpeg));
  HDRSHOT_CHECK(quality->currentData().toInt() == static_cast<int>(UltraHdrJpegQuality::maximum));
  HDRSHOT_CHECK(fixture.store.snapshot.revision == revision);
}

void fresh_settings_window_ignores_legacy_presentation_flag_and_close_stays_closed() {
  for (const bool previously_presented : {false, true}) {
    for (int launch = 0; launch < 2; ++launch) {
      Fixture fixture;
      fixture.store.snapshot.initial_settings_presented = previously_presented;
      fixture.store.snapshot.revision = 42;
      fixture.store.snapshot.save_format = SaveFormat::ultra_hdr_jpeg;
      fixture.window.reload_and_show();
      QApplication::processEvents();
      HDRSHOT_CHECK(fixture.window.isVisible());
      HDRSHOT_CHECK(fixture.store.snapshot.revision == 42U);
      HDRSHOT_CHECK(fixture.store.snapshot.initial_settings_presented == previously_presented);
      HDRSHOT_CHECK(fixture.store.snapshot.save_format == SaveFormat::ultra_hdr_jpeg);
      fixture.window.close();
      QApplication::processEvents();
      HDRSHOT_CHECK(!fixture.window.isVisible());
    }
  }
}

void every_settings_open_uses_injected_window_activation() {
  class Activation final : public hdrshot::QtWindowActivationPort {
   public:
    int calls{};
    void activate(QWidget& window) override { ++calls; window.showNormal(); }
  } activation;
  Fixture fixture;
  fixture.window.set_window_activation_port(&activation);
  fixture.window.reload_and_show();
  HDRSHOT_CHECK(activation.calls == 1);
  HDRSHOT_CHECK(fixture.window.isVisible());
  fixture.window.hide();
  fixture.window.reload_and_show();
  HDRSHOT_CHECK(activation.calls == 2);
  HDRSHOT_CHECK(fixture.window.isVisible());
  // A resident reuses this window after close, capture hides and minimization.
  // None of those states should require a capture to make settings reopen.
  for(int cycle=0;cycle<3;++cycle) {
    fixture.window.close();
    fixture.window.reload_and_show();
    HDRSHOT_CHECK(fixture.window.isVisible());
    fixture.window.showMinimized();
    fixture.window.hide();
    fixture.window.reload_and_show();
    HDRSHOT_CHECK(fixture.window.isVisible());
    HDRSHOT_CHECK(!fixture.window.isMinimized());
  }
  HDRSHOT_CHECK(activation.calls == 8);
}

void detailed_logging_applies_and_rolls_back_on_failure() {
  Fixture fixture;
  bool active = false; int changes=0;
  fixture.window.set_applied([&](const SettingsSnapshot& settings) {
    active=settings.detailed_logging; ++changes;
  });
  fixture.window.reload_and_show(); QApplication::processEvents();
  auto* check=fixture.window.findChild<QCheckBox*>("detailedLoggingCheckBox");
  auto* logs=fixture.window.findChild<QPushButton*>("openLogsFolderButton");
  auto* build=fixture.window.findChild<QLabel*>("buildIdentityLabel");
  HDRSHOT_CHECK(check && logs && build);
  HDRSHOT_CHECK(!check->isChecked());
  HDRSHOT_CHECK(check->geometry().right() < logs->geometry().left());
  HDRSHOT_CHECK(build->geometry().bottom() < check->geometry().top());
  check->click();
  HDRSHOT_CHECK(active && fixture.store.snapshot.detailed_logging && changes==1);
  fixture.window.reload_and_show();
  HDRSHOT_CHECK(check->isChecked() && changes==1);
  fixture.store.fail_next_save=true;
  check->click();
  HDRSHOT_CHECK(check->isChecked() && active && changes==1);
  check->click();
  HDRSHOT_CHECK(!active && !fixture.store.snapshot.detailed_logging && changes==2);
}
void pinned_tab_does_not_fill_the_shared_tab_background() {
  Fixture f;
  f.window.reload_and_show();
  auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs);
  tabs->setCurrentIndex(4);
  QApplication::processEvents();
  for (const auto* name : {"generalSettingsScrollArea", "analysisSettingsScrollArea",
                           "pinnedScreenshotSettingsScrollArea"}) {
    auto* scroll = f.window.findChild<QScrollArea*>(name);
    HDRSHOT_CHECK(scroll && scroll->widget());
    HDRSHOT_CHECK(!scroll->autoFillBackground());
    HDRSHOT_CHECK(!scroll->viewport()->autoFillBackground());
    HDRSHOT_CHECK(!scroll->widget()->autoFillBackground());
  }
}

void pinned_tab_native_parent_background_matches_general() {
  // Render the actual parent hierarchy: a detached content grab loses the
  // native tab surface that exposed this regression on macOS.
  if (QGuiApplication::platformName() != QStringLiteral("cocoa")) return;
  const auto previous_scheme = QApplication::styleHints()->colorScheme();
  bool backgrounds_match = true;
  for (const auto scheme : {Qt::ColorScheme::Light, Qt::ColorScheme::Dark}) {
    QApplication::styleHints()->setColorScheme(scheme);
    Fixture f;
    f.window.reload_and_show();
    auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
    HDRSHOT_CHECK(tabs);
    const auto background = [&](int index, const char* name) {
      tabs->setCurrentIndex(index);
      QApplication::processEvents();
      auto* scroll = f.window.findChild<QScrollArea*>(name);
      HDRSHOT_CHECK(scroll && scroll->widget());
      const auto point = scroll->viewport()->mapTo(
          &f.window, QPoint(scroll->viewport()->width() - 4, 3));
      const auto image = f.window.grab().toImage();
      return image.pixelColor(QPoint(qRound(point.x() * image.devicePixelRatio()),
                                    qRound(point.y() * image.devicePixelRatio())));
    };
    const auto general = background(0, "generalSettingsScrollArea");
    const auto pinned = background(4, "pinnedScreenshotSettingsScrollArea");
    std::printf("native settings blank background scheme=%s general=%s pinned=%s\n",
        scheme == Qt::ColorScheme::Light ? "light" : "dark",
        general.name().toUtf8().constData(), pinned.name().toUtf8().constData());
    backgrounds_match = backgrounds_match && general == pinned;
  }
  QApplication::styleHints()->setColorScheme(previous_scheme);
  HDRSHOT_CHECK(backgrounds_match);
}

void pinned_tab_copy_and_minimum_layout_match_defaults_contract() {
  Fixture f;
  f.window.reload_and_show();
  auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs && tabs->tabText(4) == QStringLiteral("贴图"));
  tabs->setCurrentIndex(4);
  auto* title = f.window.findChild<QLabel*>("pinnedScreenshotSectionTitle");
  auto* group = f.window.findChild<QGroupBox*>("pinnedScreenshotSettingsContainer");
  auto* topmost = f.window.findChild<QCheckBox*>("pinnedScreenshotAlwaysOnTopCheckBox");
  auto* edge = f.window.findChild<QComboBox*>("pinnedScreenshotShortEdgeCombo");
  auto* hint = f.window.findChild<QLabel*>("pinnedScreenshotLogicalPixelHint");
  auto* note = f.window.findChild<QLabel*>("pinnedScreenshotDefaultsNote");
  auto* scroll = f.window.findChild<QScrollArea*>("pinnedScreenshotSettingsScrollArea");
  HDRSHOT_CHECK(title && group && topmost && edge && hint && note && scroll);
  HDRSHOT_CHECK(title->text() == QStringLiteral("新建贴图默认行为"));
  HDRSHOT_CHECK(topmost->text().isEmpty());
  HDRSHOT_CHECK(topmost->accessibleName() == QStringLiteral("默认置顶"));
  auto* form = qobject_cast<QFormLayout*>(group->layout());
  HDRSHOT_CHECK(form);
  auto* topmost_label = qobject_cast<QLabel*>(form->labelForField(topmost));
  auto* edge_label = qobject_cast<QLabel*>(form->labelForField(edge));
  HDRSHOT_CHECK(topmost_label && topmost_label->text() == QStringLiteral("默认置顶"));
  HDRSHOT_CHECK(edge_label && edge_label->text() == QStringLiteral("默认窗口短边"));
  HDRSHOT_CHECK(hint->text() == QStringLiteral("窗口尺寸使用逻辑像素（DIP），适应屏幕缩放。"));
  HDRSHOT_CHECK(note->text() == QStringLiteral("每张贴图创建后可单独调整大小和置顶状态。"));
  auto* section = scroll->widget()->layout()->itemAt(0)->layout();
  HDRSHOT_CHECK(section && section->spacing() == 6);
  const auto normal_size = f.window.size();
  for (const auto size : {normal_size, QSize(800, f.window.minimumHeight())}) {
    f.window.resize(size);
    QApplication::processEvents();
    HDRSHOT_CHECK(scroll->horizontalScrollBar()->maximum() == 0);
    HDRSHOT_CHECK(title->geometry().bottom() < group->geometry().top());
    HDRSHOT_CHECK(group->geometry().bottom() < note->geometry().top());
    for (auto* control : {static_cast<QWidget*>(topmost), static_cast<QWidget*>(edge)}) {
      HDRSHOT_CHECK(control->isVisible());
      HDRSHOT_CHECK(group->rect().contains(control->geometry()));
    }
  }
  HDRSHOT_CHECK(f.store.save_attempts == 0);
}

void pinned_tab_persists_future_defaults_and_rolls_back_both_controls() {
  Fixture f;
  int applied = 0;
  SettingsSnapshot observed;
  f.window.set_applied([&](const SettingsSnapshot& settings) { ++applied; observed = settings; });
  f.window.reload_and_show();
  QApplication::processEvents();
  auto* tabs = f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs && tabs->count() == 5 && tabs->tabText(4) == "贴图");
  tabs->setCurrentIndex(4);
  f.window.resize(f.window.minimumSize());
  QApplication::processEvents();
  auto* topmost = f.window.findChild<QCheckBox*>("pinnedScreenshotAlwaysOnTopCheckBox");
  auto* edge = f.window.findChild<QComboBox*>("pinnedScreenshotShortEdgeCombo");
  auto* scroll = f.window.findChild<QScrollArea*>("pinnedScreenshotSettingsScrollArea");
  HDRSHOT_CHECK(topmost && edge && scroll);
  HDRSHOT_CHECK(topmost->isChecked() && edge->count() == 8 && edge->currentData().toInt() == 500);
  HDRSHOT_CHECK(edge->currentText() == QStringLiteral("500 DIP（默认）"));
  HDRSHOT_CHECK(edge->itemText(0) == QStringLiteral("450 DIP"));
  HDRSHOT_CHECK(edge->findData(400) == -1);
  HDRSHOT_CHECK(f.store.save_attempts == 0 && applied == 0);
  HDRSHOT_CHECK(topmost->isVisible() && edge->isVisible());
  HDRSHOT_CHECK(scroll->horizontalScrollBar()->maximum() == 0);
  HDRSHOT_CHECK(f.window.findChild<QGroupBox*>("pinnedScreenshotSettingsContainer"));
  topmost->click();
  HDRSHOT_CHECK(!f.store.snapshot.pinned_screenshot_defaults.always_on_top);
  HDRSHOT_CHECK(applied == 1 && !observed.pinned_screenshot_defaults.always_on_top);
  for (int index = 0; index < edge->count(); ++index) {
    HDRSHOT_CHECK(edge->itemData(index).toInt() == 450 + index * 50);
    edge->setCurrentIndex(index);
    HDRSHOT_CHECK(f.store.snapshot.pinned_screenshot_defaults.short_edge == 450 + index * 50);
  }
  HDRSHOT_CHECK(applied == 9 && f.store.save_attempts == 9);
  const auto before = f.store.snapshot;
  f.store.fail_next_save = true;
  topmost->click();
  HDRSHOT_CHECK(!topmost->isChecked() && f.store.snapshot == before && applied == 9);
  f.store.fail_next_save = true;
  edge->setCurrentIndex(1);
  HDRSHOT_CHECK(edge->currentData().toInt() == 800 && f.store.snapshot == before && applied == 9);
  HDRSHOT_CHECK(f.window.findChild<QLabel*>("settingsStatusLabel")->text().contains("已恢复"));
  HDRSHOT_CHECK(f.store.snapshot.analysis_defaults == AnalysisDefaults{});
  HDRSHOT_CHECK(f.store.snapshot.save_format == SaveFormat::png_display_p3_dual_range);
  f.window.hide();
  f.window.reload_and_show();
  HDRSHOT_CHECK(!topmost->isChecked() && edge->currentData().toInt() == 800);
  HDRSHOT_CHECK(applied == 9 && f.store.save_attempts == 11);
}

void analysis_tab_defaults_are_shared_independent_and_rollback_immediately() {
  Fixture f;
  f.window.reload_and_show(); QApplication::processEvents();
  auto* tabs=f.window.findChild<QTabWidget*>("settingsTabs");
  HDRSHOT_CHECK(tabs && tabs->count()==5 && tabs->tabText(0)=="通用" && tabs->tabText(3)=="分析" && tabs->tabText(4)=="贴图");
  tabs->setCurrentIndex(3); QApplication::processEvents();
  for(const auto* name : {"analysisHdrSpaceCombo","analysisSdrSpaceCombo","analysisWhiteCombo","analysisBlurCombo","analysisSampleCombo","magnifierZoomCombo"})
    HDRSHOT_CHECK(f.window.findChildren<QComboBox*>(name).size()==1);
  auto* enabled=f.window.findChild<QCheckBox*>("magnifierEnabledCheck");
  auto* zoom=f.window.findChild<QComboBox*>("magnifierZoomCombo");
  auto* blur=f.window.findChild<QComboBox*>("analysisBlurCombo");
  auto* sample=f.window.findChild<QComboBox*>("analysisSampleCombo");
  HDRSHOT_CHECK(enabled->isChecked() && zoom->currentData().toInt()==8);
  HDRSHOT_CHECK(blur->currentData().toDouble()==0 && sample->currentData().toInt()==1);
  auto* magnifier=f.window.findChild<QCheckBox*>("magnifierReadingsOption0");
  auto* analyzer=f.window.findChild<QCheckBox*>("analyzerReadingsOption0");
  HDRSHOT_CHECK(magnifier->isChecked() && !analyzer->isChecked());
  magnifier->click(); HDRSHOT_CHECK(!f.store.snapshot.analysis_defaults.magnifier.selected[0]);
  HDRSHOT_CHECK(!analyzer->isChecked() && !f.store.snapshot.analysis_defaults.analyzer.selected[0]);
  f.store.fail_next_save=true;
  enabled->click();
  HDRSHOT_CHECK(enabled->isChecked() && f.store.snapshot.analysis_defaults.magnifier_enabled);
  f.store.fail_next_save=true;
  zoom->setCurrentIndex(3);
  HDRSHOT_CHECK(zoom->currentData().toInt()==8 && f.store.snapshot.analysis_defaults.magnifier_zoom==8);
  blur->setCurrentIndex(5); sample->setCurrentIndex(5);
  HDRSHOT_CHECK(f.store.snapshot.analysis_defaults.blur_sigma_px==8 && f.store.snapshot.analysis_defaults.sample_side==101);
  HDRSHOT_CHECK(f.window.findChild<QCheckBox*>("magnifierReadingsOption8")->text()=="L*a*b* · D65（SDR）");
  HDRSHOT_CHECK(!f.window.findChild<QCheckBox*>("magnifierReadingsOption13"));
  for(std::size_t i=0;i<MagnifierReadings::count;++i) {
    auto* option=f.window.findChild<QCheckBox*>("magnifierReadingsOption"+QString::number(i));
    HDRSHOT_CHECK(option && option->text()==magnifier_reading_names()[int(i)]);
    option->setChecked(false);
    HDRSHOT_CHECK(!f.store.snapshot.analysis_defaults.magnifier.selected[magnifier_reading_order[i]]);
    option->setChecked(true);
    HDRSHOT_CHECK(f.store.snapshot.analysis_defaults.magnifier.selected[magnifier_reading_order[i]]);
  }
  HDRSHOT_CHECK(f.window.findChildren<QWidget*>("magnifierReadingsChip12").size()==1);
  auto* scroll=f.window.findChild<QScrollArea*>("analysisSettingsScrollArea");
  HDRSHOT_CHECK(scroll && scroll->widgetResizable());
  // Explicitly lower the production minimum for this short-window stress
  // case; resize(480) alone is clamped to the platform's normal minimum.
  f.window.setMinimumHeight(480);
  f.window.resize(f.window.minimumWidth(),480); QApplication::processEvents();
  HDRSHOT_CHECK(f.window.height()==480);
  HDRSHOT_CHECK(scroll->verticalScrollBar()->maximum()>0);
  auto* last=f.window.findChild<QWidget*>("magnifierReadingsChip12");
  scroll->ensureWidgetVisible(last); QApplication::processEvents();
  HDRSHOT_CHECK(last->mapTo(scroll->viewport(),QPoint{}).y()>=0);
  HDRSHOT_CHECK(last->mapTo(scroll->viewport(),QPoint(0,last->height())).y()<=scroll->viewport()->height());
  const auto* chips=f.window.findChild<QWidget*>("magnifierReadingsChips");
  std::vector<QRect> previous;
  for(std::size_t i=0;i<MagnifierReadings::count;++i) {
    auto* chip=f.window.findChild<QWidget*>("magnifierReadingsChip"+QString::number(i));
    HDRSHOT_CHECK(chip && chips->rect().contains(chip->geometry()));
    const auto* label=chip->findChild<QLabel*>();
    HDRSHOT_CHECK(label && label->height()>=label->heightForWidth(label->width()));
    for(const auto& rect:previous) HDRSHOT_CHECK(!rect.intersects(chip->geometry()));
    previous.push_back(chip->geometry());
  }
}

void reading_selectors_preserve_theme_luminance_without_a_tint() {
  // Drive the native fill sample with a known tint, even on a gray desktop.
  struct TintedStyle final : QCommonStyle {
    void drawComplexControl(ComplexControl control, const QStyleOptionComplex* option,
                            QPainter* painter, const QWidget* widget) const override {
      if (control == CC_ComboBox)
        painter->fillRect(option->rect, option->palette.color(QPalette::Button));
      else
        QCommonStyle::drawComplexControl(control, option, painter, widget);
    }
  } style;
  Fixture fixture;
  fixture.window.reload_and_show();
  fixture.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(3);
  QApplication::processEvents();
  const auto surface = [](QWidget* widget) {
    QImage image(widget->size(), QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    widget->render(&image, QPoint(), QRegion(), QWidget::RenderFlags{});
    return image;
  };
  HDRSHOT_CHECK(reading_surface_color(QColor(255, 0, 0, 137)).rgba() == qRgba(127, 127, 127, 137));
  for (const auto* name : {"magnifierReadings", "analyzerReadings"}) {
    auto* selector = fixture.window.findChild<QWidget*>(name);
    HDRSHOT_CHECK(selector);
    const auto chips = selector->findChildren<QWidget*>(QRegularExpression(QString(name) + "Chip[0-9]+$"));
    HDRSHOT_CHECK(!chips.empty());
    auto* chip = chips.front();
    selector->setStyle(&style);
    for (bool dark : {true, false}) {
      auto palette = selector->palette();
      palette.setColor(QPalette::Button, QColor(dark ? "#44484f" : "#b8bec6"));
      palette.setColor(QPalette::Window, QColor(dark ? "#25282d" : "#e6eaf0"));
      palette.setColor(QPalette::WindowText, QColor(dark ? "#bdc7d3" : "#505d6c"));
      selector->setPalette(palette);
      chip->setPalette(palette);
      const auto background = surface(selector);
      const auto tag = surface(chip);
      HDRSHOT_CHECK(background.pixelColor(background.rect().center()) == QColor(dark ? "#484848" : "#bdbdbd"));
      HDRSHOT_CHECK(tag.pixelColor(tag.rect().center()) == QColor(dark ? "#282828" : "#eaeaea"));
      const auto edge = tag.pixelColor(tag.width() / 2, 0);
      HDRSHOT_CHECK(edge.red() == edge.green() && edge.green() == edge.blue());
      HDRSHOT_CHECK(edge != tag.pixelColor(tag.rect().center()));
    }
  }
}

void reading_selector_blank_area_opens_menu_and_chips_stay_independent() {
  Fixture fixture;
  fixture.window.reload_and_show();
  fixture.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(3);
  QApplication::processEvents();
  const auto press = [](QWidget* widget, QPoint point) {
    const auto global = widget->mapToGlobal(point);
    QMouseEvent event(QEvent::MouseButtonPress, QPointF(point), QPointF(global),
        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(widget, &event);
    QApplication::processEvents();
  };
  for (const auto* name : {"magnifierReadings", "analyzerReadings"}) {
    auto* selector = fixture.window.findChild<QWidget*>(name);
    auto* menu = selector->findChild<QMenu*>();
    HDRSHOT_CHECK(menu);
    press(selector, QPoint(2, 2));
    HDRSHOT_CHECK(menu->isVisible());
    menu->hide();
    auto* chips = selector->findChild<QWidget*>(QString(name) + "Chips");
    const QPoint blank(chips->width() - 1, chips->height() - 1);
    HDRSHOT_CHECK(chips->childAt(blank) == nullptr);
    press(chips, blank);
    HDRSHOT_CHECK(menu->isVisible());
    menu->hide();
    auto* chip = chips->findChildren<QWidget*>(
        QRegularExpression(QString(name) + "Chip[0-9]+"), Qt::FindDirectChildrenOnly).first();
    press(chip->findChild<QLabel*>(), QPoint(2, 2));
    HDRSHOT_CHECK(!menu->isVisible());
    const auto before = fixture.store.save_attempts;
    chip->findChild<QToolButton*>()->click();
    QApplication::processEvents();
    HDRSHOT_CHECK(fixture.store.save_attempts == before + 1 && !menu->isVisible());
  }
}

void pending_update_footer_opens_details() {
  Fixture fixture;
  fixture.window.reload_and_show();
  const bool english = Fixture::language_runtime->active_language() == UiLanguage::english;
  int opened{};
  fixture.window.set_update_opener([&] { ++opened; });
  auto* entry = fixture.window.findChild<QPushButton*>("checkUpdatesButton");
  update::View view;
  view.candidate.emplace();
  view.candidate->platform = "macos";
  for (auto phase : {update::Phase::preparing, update::Phase::installing}) {
    view.phase = phase;
    view.installation_pending = true;
    fixture.window.set_update_view(view, false);
    HDRSHOT_CHECK(entry && entry->isEnabled() && entry->isVisible());
    HDRSHOT_CHECK(entry->text() == (english ? "Update pending…" : "等待安装结果…"));
    entry->click();
    view.installation_pending = false;
    fixture.window.set_update_view(view, false);
    if (phase == update::Phase::preparing)
      HDRSHOT_CHECK(entry->text() == (english ? "Preparing update…" : "正在准备更新…"));
    else
      HDRSHOT_CHECK(entry->text() == (english ? "Restarting…" : "正在重启…"));
  }
  HDRSHOT_CHECK(opened == 2);
}

void update_footer_states() {
  Fixture fixture;fixture.window.reload_and_show();fixture.window.resize(800,730);
  int opened=0;fixture.window.set_update_opener([&]{++opened;});
  auto* entry=fixture.window.findChild<QPushButton*>("checkUpdatesButton");auto* identity=fixture.window.findChild<QLabel*>("buildIdentityLabel");
  HDRSHOT_CHECK(entry&&identity);HDRSHOT_CHECK(!fixture.window.findChild<QWidget*>("updatePanel"));
  HDRSHOT_CHECK(!fixture.window.findChild<QLabel*>("updateDetailLabel"));
  update::View view;update::Candidate c;c.version={0,1,5};view.candidate=c;view.detail="Very long errors belong only in the independent window";
  for(auto phase:{update::Phase::downloading,update::Phase::ready,update::Phase::download_failed,update::Phase::deferred}){
    view.phase=phase;view.received=42;view.total=100;fixture.window.set_update_view(view,true);QApplication::processEvents();
    HDRSHOT_CHECK(entry->text()==QStringLiteral("发现新版本 0.1.5 · 查看更新"));
    HDRSHOT_CHECK(identity->mapTo(&fixture.window,QPoint(identity->width(),0)).x()<entry->mapTo(&fixture.window,QPoint(0,0)).x());
    entry->click();
  }
  HDRSHOT_CHECK(opened==4);
  // Every displayed result delegates exactly once to the same runtime entry.
  for(auto phase:{update::Phase::idle,update::Phase::checking,update::Phase::check_failed}) {
    view.phase=phase;fixture.window.set_update_view(view,true);
    const auto before=opened;entry->click();HDRSHOT_CHECK(opened==before+1);
  }
}

}  // namespace

namespace {

void language_selection_saves_without_switching_the_running_language() {
  Fixture f;
  const auto active = Fixture::language_runtime->active_language();
  const auto chinese = active == UiLanguage::simplified_chinese;
  const auto target = chinese ? UiLanguage::english : UiLanguage::simplified_chinese;
  const auto title_text = chinese ? QStringLiteral("SeriousShot 设置") : QStringLiteral("SeriousShot Settings");
  const auto hint_text = chinese ? QStringLiteral("Restart SeriousShot to apply English.")
                                : QStringLiteral("重启 SeriousShot 后切换为简体中文。");

  f.window.resize(f.window.minimumSize());
  f.window.reload_and_show();
  QApplication::processEvents();
  auto* zh = f.window.findChild<QPushButton*>("settingsLanguageChineseButton");
  auto* en = f.window.findChild<QPushButton*>("settingsLanguageEnglishButton");
  auto* hint = f.window.findChild<QPushButton*>("settingsLanguageRestartHint");
  auto* title = f.window.findChild<QLabel*>("settingsTitleLabel");
  auto* status = f.window.findChild<QLabel*>("settingsStatusLabel");
  HDRSHOT_CHECK(zh && en && hint && title && status);
  auto* current = chinese ? zh : en;
  auto* other = chinese ? en : zh;
  HDRSHOT_CHECK(zh->text() == QStringLiteral("中") && en->text() == QStringLiteral("EN"));
  HDRSHOT_CHECK(zh->accessibleName() == (chinese ? QStringLiteral("简体中文") : QStringLiteral("Simplified Chinese")));
  HDRSHOT_CHECK(en->accessibleName() == (chinese ? QStringLiteral("英文") : QStringLiteral("English")));
  for (const auto* button : {zh, en}) {
    HDRSHOT_CHECK(button->isVisible() && button->isEnabled());
    HDRSHOT_CHECK(button->focusPolicy() & Qt::TabFocus);
    HDRSHOT_CHECK(std::abs(button->geometry().center().y() - title->geometry().center().y()) <= 2);
  }
  HDRSHOT_CHECK(current->isChecked() && !other->isChecked() && hint->isHidden());
  HDRSHOT_CHECK(!f.store.snapshot.ui_language && f.store.save_attempts == 0);

  current->click();
  HDRSHOT_CHECK(f.store.snapshot.ui_language == active && f.store.save_attempts == 1);
  HDRSHOT_CHECK(current->isChecked() && !other->isChecked() && hint->isHidden());
  current->click();
  HDRSHOT_CHECK(current->isChecked() && f.store.save_attempts == 1);

  f.store.fail_next_save = true;
  other->click();
  HDRSHOT_CHECK(current->isChecked() && !other->isChecked() && hint->isHidden());
  HDRSHOT_CHECK(f.store.snapshot.ui_language == active && f.store.snapshot.revision == 1);
  HDRSHOT_CHECK(status->isVisible() && status->text().contains(
      chinese ? QStringLiteral("界面语言保存失败") : QStringLiteral("Could not save the display language")));

  const auto loads = f.store.load_attempts;
  f.store.fail_next_load = true;
  other->click();
  QApplication::processEvents();
  HDRSHOT_CHECK(f.store.load_attempts == loads);
  HDRSHOT_CHECK(f.store.snapshot.ui_language == target && f.store.snapshot.revision == 2);
  HDRSHOT_CHECK(other->isChecked() && !current->isChecked() && hint->isVisible() && status->isHidden());
  HDRSHOT_CHECK(hint->text() == hint_text);
  HDRSHOT_CHECK(hint->geometry().right() < zh->geometry().left());
  HDRSHOT_CHECK(hint->width() >= hint->sizeHint().width());
  HDRSHOT_CHECK(f.window.windowTitle() == title_text);

  f.window.hide();
  f.window.reload_and_show();
  HDRSHOT_CHECK(status->isVisible() && status->text().contains(
      chinese ? QStringLiteral("设置读取失败") : QStringLiteral("Could not load settings")));
  HDRSHOT_CHECK(other->isChecked() && hint->isVisible() && hint->text() == hint_text);
  f.window.hide();
  f.window.reload_and_show();
  HDRSHOT_CHECK(other->isChecked() && hint->isVisible() && status->isHidden());
  Fixture opened_after_save;
  opened_after_save.store.snapshot = f.store.snapshot;
  opened_after_save.window.reload_and_show();
  HDRSHOT_CHECK(opened_after_save.window.windowTitle() == title_text);
  HDRSHOT_CHECK(opened_after_save.window.findChild<QPushButton*>("settingsLanguageRestartHint")->text() == hint_text);

  f.store.fail_next_save = true;
  current->click();
  HDRSHOT_CHECK(other->isChecked() && !current->isChecked());
  HDRSHOT_CHECK(hint->isVisible() && hint->text() == hint_text && status->isVisible());
  current->click();
  HDRSHOT_CHECK(current->isChecked() && !other->isChecked() && hint->isHidden());
  HDRSHOT_CHECK(f.store.snapshot.ui_language == active && f.store.snapshot.revision == 3);
  HDRSHOT_CHECK(Fixture::language_runtime->active_language() == active);
}

void language_buttons_keep_complete_labels_and_stable_insets_across_states() {
  Fixture f;
  f.window.reload_and_show();
  QApplication::processEvents();
  for (const auto* name : {"settingsLanguageChineseButton", "settingsLanguageEnglishButton"}) {
    auto* button = f.window.findChild<QPushButton*>(name);
    HDRSHOT_CHECK(button && button->isEnabled());
    std::optional<QRect> stable_content;
    for (bool checked : {false, true}) {
      for (bool focused : {false, true}) {
        button->setChecked(checked);
        if (focused) button->setFocus(Qt::TabFocusReason);
        else button->clearFocus();
        QApplication::processEvents();
        QStyleOptionButton option;
        option.initFrom(button);
        option.text = button->text();
        option.state |= checked ? QStyle::State_On : QStyle::State_Off;
        const auto content = button->style()->subElementRect(QStyle::SE_PushButtonContents, &option, button);
        const auto ink = button->fontMetrics().tightBoundingRect(button->text());
        HDRSHOT_CHECK(button->size() == QSize(36, 28));
        HDRSHOT_CHECK(content.width() >= button->fontMetrics().horizontalAdvance(button->text()));
        HDRSHOT_CHECK(content.width() >= ink.width() && content.height() >= ink.height());
        HDRSHOT_CHECK(button->rect().contains(content));
        if (stable_content) HDRSHOT_CHECK(content == *stable_content);
        else stable_content = content;
      }
    }
  }
}

void language_restart_confirmation_is_queued_targeted_and_recoverable() {
  Fixture f;
  const auto active = Fixture::language_runtime->active_language();
  const auto target = active == UiLanguage::english ? UiLanguage::simplified_chinese : UiLanguage::english;
  f.window.reload_and_show();
  auto* target_button = f.window.findChild<QPushButton*>(target == UiLanguage::english
      ? "settingsLanguageEnglishButton" : "settingsLanguageChineseButton");
  auto* current_button = f.window.findChild<QPushButton*>(active == UiLanguage::english
      ? "settingsLanguageEnglishButton" : "settingsLanguageChineseButton");
  auto* hint = f.window.findChild<QPushButton*>("settingsLanguageRestartHint");
  auto outcome = UiRestartOutcome::busy;
  int requested = 0;
  f.window.set_restart_requester([&](UiLanguage selected) {
    HDRSHOT_CHECK(selected == target);
    HDRSHOT_CHECK(QApplication::activeModalWidget() == nullptr);
    ++requested;
    return outcome;
  });
  const auto flush = [] {
    QApplication::processEvents();
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
  };
  target_button->click();
  const auto open = [&](bool keyboard = false) {
    if (keyboard) {
      hint->setFocus();
      QKeyEvent press(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
      QKeyEvent release(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
      QApplication::sendEvent(hint, &press);
      QApplication::sendEvent(hint, &release);
    } else hint->click();
    QApplication::processEvents();
    auto* dialog = f.window.findChild<QMessageBox*>("settingsLanguageRestartConfirmation");
    HDRSHOT_CHECK(dialog && !hint->isEnabled());
    std::printf("restartDialogTitle actual=[%s] requested=[%s]\n",
        dialog->windowTitle().toUtf8().constData(),
        Fixture::language_runtime->text(target, "language.restart.title").toUtf8().constData());
#ifdef Q_OS_MACOS
    // Qt documents that QMessageBox deliberately ignores window titles on macOS.
    HDRSHOT_CHECK(dialog->windowTitle().isEmpty());
#else
    HDRSHOT_CHECK(dialog->windowTitle() == Fixture::language_runtime->text(target, "language.restart.title"));
#endif
    HDRSHOT_CHECK(dialog->findChild<QPushButton*>("settingsRestartConfirmButton")->text() ==
        Fixture::language_runtime->text(target, "language.restart.action"));
    HDRSHOT_CHECK(dialog->text() == Fixture::language_runtime->text(target,
        target == UiLanguage::english ? "language.restart.confirm_en" : "language.restart.confirm_zh"));
    HDRSHOT_CHECK(dialog->defaultButton() == dialog->escapeButton());
    HDRSHOT_CHECK(dialog->escapeButton()->text() ==
        Fixture::language_runtime->text(target, "language.restart.cancel"));
    return dialog;
  };
  open(true)->reject();
  HDRSHOT_CHECK(requested == 0);
  flush();
  HDRSHOT_CHECK(hint->isEnabled() && requested == 0);
  auto* dialog = open();
  dialog->defaultButton()->click();
  flush();
  HDRSHOT_CHECK(hint->isEnabled() && requested == 0);
  dialog = open();
  dialog->findChild<QPushButton*>("settingsRestartConfirmButton")->click();
  HDRSHOT_CHECK(requested == 0); // finished must not reenter native shutdown.
  flush();
  HDRSHOT_CHECK(requested == 1 && hint->isEnabled());
  HDRSHOT_CHECK(f.window.findChild<QLabel*>("settingsStatusLabel")->text() ==
      Fixture::language_runtime->text(target, "language.restart.busy"));
  outcome = UiRestartOutcome::cancelled;
  open()->findChild<QPushButton*>("settingsRestartConfirmButton")->click();
  flush();
  HDRSHOT_CHECK(requested == 2 && hint->isEnabled());
  dialog = open();
  current_button->click(); // Preference changed before the queued confirmation runs.
  dialog->findChild<QPushButton*>("settingsRestartConfirmButton")->click();
  flush();
  HDRSHOT_CHECK(requested == 2 && hint->isHidden());
  target_button->click();
  outcome = UiRestartOutcome::accepted;
  open()->findChild<QPushButton*>("settingsRestartConfirmButton")->click();
  flush();
  HDRSHOT_CHECK(requested == 3 && !hint->isEnabled());
  hint->click();
  flush();
  HDRSHOT_CHECK(requested == 3);
}

void incomplete_restart_catalog_disables_action_and_explains_resource_error() {
  const auto active = Fixture::language_runtime->active_language();
  const auto target = active == UiLanguage::english ? UiLanguage::simplified_chinese : UiLanguage::english;
  UiLanguageCatalogPaths paths;
  QString& target_path = target == UiLanguage::english ? paths.english : paths.simplified_chinese;
  QFile original(target_path);
  HDRSHOT_CHECK(original.open(QIODevice::ReadOnly));
  auto data = original.readAll();
  HDRSHOT_CHECK(data.contains("language.restart.title"));
  // Same-width key replacement leaves the QM structure and all other messages intact.
  data.replace("language.restart.title", "language.restart.xttle");
  QTemporaryDir temporary;
  HDRSHOT_CHECK(temporary.isValid());
  target_path = temporary.filePath("partial.qm");
  QFile partial(target_path);
  HDRSHOT_CHECK(partial.open(QIODevice::WriteOnly));
  HDRSHOT_CHECK(partial.write(data) == data.size());
  partial.close();
  QtUiLanguageRuntime runtime(paths);
  HDRSHOT_CHECK(static_cast<bool>(runtime.initialize(*QCoreApplication::instance(), active, [=] { return active; })));
  HDRSHOT_CHECK(!runtime.restart_available(target));
  HDRSHOT_CHECK(runtime.text(target, "language.restart.action").size() > 0);
  Fixture f;
  f.window.set_language_runtime(runtime);
  f.window.reload_and_show();
  int requested = 0;
  f.window.set_restart_requester([&](UiLanguage) { ++requested; return UiRestartOutcome::accepted; });
  f.window.findChild<QPushButton*>(target == UiLanguage::english
      ? "settingsLanguageEnglishButton" : "settingsLanguageChineseButton")->click();
  auto* hint = f.window.findChild<QPushButton*>("settingsLanguageRestartHint");
  HDRSHOT_CHECK(hint->isVisible() && !hint->isEnabled());
  HDRSHOT_CHECK(hint->text() == "Language resources unavailable.");
  hint->click();
  QApplication::processEvents();
  HDRSHOT_CHECK(requested == 0);
  HDRSHOT_CHECK(!f.window.findChild<QMessageBox*>("settingsLanguageRestartConfirmation"));
}

void login_dialog_localizes_known_message_and_retains_original_system_details() {
  Fixture f;
  MemoryLoginStartup port;
  port.snapshot.state = LoginStartupState::invalid_target;
  port.snapshot.can_enable = false;
  port.snapshot.diagnostic = "应用签名验证失败，请重新安装完整应用后重试（-42）。";
  port.snapshot.diagnostic_text = {"settings.login.macos.signature_invalid", "-42"};
  f.window.set_login_startup_port(&port);
  f.window.reload_and_show();
  auto* checkbox = f.window.findChild<QCheckBox*>("loginStartupCheckBox");
  HDRSHOT_CHECK(checkbox && checkbox->isVisible());
  checkbox->click();
  QApplication::processEvents();

  auto* dialog = login_dialog(f);
  HDRSHOT_CHECK(dialog);
  const auto chinese = Fixture::language_runtime->active_language() == UiLanguage::simplified_chinese;
  HDRSHOT_CHECK(dialog->text() == (chinese
      ? QStringLiteral("应用签名验证失败，请重新安装完整应用后重试（-42）。\n当前应用：/stable/SeriousShot.app")
      : QStringLiteral("Signature verification failed. Reinstall the complete app and try again (-42).\nCurrent app: /stable/SeriousShot.app")));
  HDRSHOT_CHECK(port.writes == 0);
  dialog->reject();
  QApplication::processEvents();

  port.fail_query = true;
  checkbox->click();
  QApplication::processEvents();
  dialog = login_dialog(f);
  HDRSHOT_CHECK(dialog);
  HDRSHOT_CHECK(dialog->text().contains(chinese
      ? QStringLiteral("原始查询错误\nFixtureDomain（42）")
      : QStringLiteral("原始查询错误\nFixtureDomain (42)")));
  dialog->reject();
  QApplication::processEvents();
}

}  // namespace

int main(int argc, char** argv) {
#ifdef Q_OS_WIN
  constexpr auto native_platform="windows";
#else
  constexpr auto native_platform="cocoa";
#endif
  qputenv("QT_QPA_PLATFORM",qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_NATIVE")?native_platform:"offscreen");
  QApplication application(argc, argv);
  const bool english_regression = argc >= 2 && std::string_view(argv[1]) == "--english-language-regression";
  const auto expected_language = english_regression ? UiLanguage::english : UiLanguage::simplified_chinese;
  QtUiLanguageRuntime language_runtime;
  const auto initialization = language_runtime.initialize(application, expected_language, [=] { return expected_language; });
  HDRSHOT_CHECK(initialization && initialization.value().active_language == expected_language);
  Fixture::language_runtime = &language_runtime;
  if(qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_LIGHT")) {
    application.styleHints()->setColorScheme(Qt::ColorScheme::Light);
    QApplication::processEvents();
  }
  if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_DARK")) {
    auto palette = application.palette();
    palette.setColor(QPalette::Window, QColor(30, 30, 30));
    palette.setColor(QPalette::WindowText, QColor(240, 240, 240));
    palette.setColor(QPalette::Base, QColor(42, 42, 42));
    palette.setColor(QPalette::AlternateBase, QColor(50, 50, 50));
    palette.setColor(QPalette::Text, QColor(240, 240, 240));
    palette.setColor(QPalette::Button, QColor(48, 48, 48));
    palette.setColor(QPalette::ButtonText, QColor(240, 240, 240));
    application.setPalette(palette);
  }
  if (english_regression) {
    return hdrshot::test::run({
        {"English pending update entry still opens details", pending_update_footer_opens_details},
        {"reading selector surfaces follow theme luminance without a tint", reading_selectors_preserve_theme_luminance_without_a_tint},
        {"screenshot sections keep 6/18/6 DIP gaps while scrolling", screenshot_sections_keep_exact_gaps_while_scrolling},
        {"localized reading names and selected chips fit minimum width", saved_reading_names_are_localized_and_all_chips_are_reachable},
        {"English recording settings show fixed BT.2020 below SDR gamut", recording_hdr_gamut_is_fixed_below_sdr_gamut},
        {"language buttons keep complete labels and stable state geometry", language_buttons_keep_complete_labels_and_stable_insets_across_states},
        {"restart confirmation uses target language and safe queued callback", language_restart_confirmation_is_queued_targeted_and_recoverable},
        {"partial restart catalog disables action with resource error", incomplete_restart_catalog_disables_action_and_explains_resource_error},
        {"English settings retain startup language while saving a preference", language_selection_saves_without_switching_the_running_language},
        {"English login dialog preserves native diagnostic fields", login_dialog_localizes_known_message_and_retains_original_system_details},
    });
  }
  if (argc >= 2 && std::string_view(argv[1]) == "--pinned-settings-regression") {
    return hdrshot::test::run({
        {"pinned tab content and viewport preserve shared background", pinned_tab_does_not_fill_the_shared_tab_background},
        {"pinned tab native parent blank background matches general", pinned_tab_native_parent_background_matches_general},
        {"pinned tab copy and minimum layout match defaults contract", pinned_tab_copy_and_minimum_layout_match_defaults_contract},
        {"pinned tab defaults persist immediately and roll back failed changes", pinned_tab_persists_future_defaults_and_rolls_back_both_controls},
    });
  }
  const auto screenshot_path = qgetenv("HDRSHOT_SETTINGS_SCREENSHOT");
  if (!screenshot_path.isEmpty()) {
    const int font_id = QFontDatabase::addApplicationFont(
        QCoreApplication::applicationDirPath() +
        QStringLiteral("/assets/fonts/NotoSansSC-VF.ttf"));
    if (font_id >= 0) {
      const auto families = QFontDatabase::applicationFontFamilies(font_id);
      if (!families.isEmpty()) application.setFont(QFont(families.front(), 10));
    }
    Fixture fixture;
#ifdef Q_OS_WIN
    fixture.store.snapshot.windows_scrgb_gain = 0.5;
#endif
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_ULTRAHDR")) {
      fixture.store.snapshot.save_format = SaveFormat::ultra_hdr_jpeg;
    }
    fixture.window.reload_and_show();
    QApplication::processEvents();
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_PINNED")) {
      fixture.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(4);
      QApplication::processEvents();
    }
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_ANALYSIS")) {
      fixture.window.findChild<QTabWidget*>("settingsTabs")->setCurrentIndex(3);
      QApplication::processEvents();
    }
    if(qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_ALL_READINGS")){
      for(std::size_t i=0;i<MagnifierReadings::count;++i)fixture.window.findChild<QCheckBox*>("magnifierReadingsOption"+QString::number(i))->setChecked(true);
      for(int i=0;i<7;++i)fixture.window.findChild<QCheckBox*>("analyzerReadingsOption"+QString::number(i))->setChecked(true);
      QApplication::processEvents();
    }
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_MINIMUM")) {
      fixture.window.resize(fixture.window.minimumSize());
      QApplication::processEvents();
    }
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_SHORT")) {
      fixture.window.setMinimumHeight(480);
      fixture.window.resize(fixture.window.minimumWidth(),480);
      QApplication::processEvents();
      HDRSHOT_CHECK(fixture.window.height()==480);
    }
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_SHOW_COMPATIBILITY")) {
      auto* scroll = fixture.window.findChild<QScrollArea*>("generalSettingsScrollArea");
      auto* option = fixture.window.findChild<QCheckBox*>(
          "windowsCaptureBypassSdrWhiteCheckBox");
      if (scroll != nullptr && option != nullptr) {
        scroll->ensureWidgetVisible(option, 0, 8);
        QApplication::processEvents();
      }
    }
    QApplication::processEvents();
    const auto scroll_to_bottom=[&] {
      if(!qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_BOTTOM"))return;
      QApplication::processEvents();
      auto* scroll=fixture.window.findChild<QScrollArea*>(
          qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_PINNED") ? "pinnedScreenshotSettingsScrollArea" :
          qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_ANALYSIS") ? "analysisSettingsScrollArea" : "generalSettingsScrollArea");
      HDRSHOT_CHECK(scroll);
      scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
      QApplication::processEvents();
      HDRSHOT_CHECK(scroll->verticalScrollBar()->value()==scroll->verticalScrollBar()->maximum());
    };
    scroll_to_bottom();
    if (qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_REPORT_SCROLL")) {
      auto* scroll = fixture.window.findChild<QScrollArea*>("generalSettingsScrollArea");
      if (scroll != nullptr) {
        std::printf("settings_size=%dx%d general_scroll_max=%d general_scroll_visible=%d\n",
            fixture.window.width(), fixture.window.height(),
            scroll->verticalScrollBar()->maximum(),
            scroll->verticalScrollBar()->isVisible() ? 1 : 0);
      }
      auto* analysis_scroll=fixture.window.findChild<QScrollArea*>("analysisSettingsScrollArea");
      if(analysis_scroll)
        std::printf("analysis_scroll_max=%d analysis_scroll_visible=%d platform=%s dpr=%.2f\n",
            analysis_scroll->verticalScrollBar()->maximum(),
            analysis_scroll->verticalScrollBar()->isVisible()?1:0,
            QGuiApplication::platformName().toUtf8().constData(),fixture.window.devicePixelRatioF());
    }
    if (!fixture.window.grab().save(QString::fromUtf8(screenshot_path))) {
      return 1;
    }
    if(qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_ANALYSIS")){
      auto* scroll=fixture.window.findChild<QScrollArea*>("analysisSettingsScrollArea");
      if(!scroll->widget()->grab().save(QString::fromUtf8(screenshot_path)+".full.png"))return 1;
    }
    if(qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_MAGNIFIER_MENU")) {
      auto* menu=fixture.window.findChild<QToolButton*>("magnifierReadingsButton")->menu();
      menu->popup(fixture.window.mapToGlobal(QPoint(20,20)));QApplication::processEvents();
      HDRSHOT_CHECK(menu->actions().size()==13);
      if(!menu->grab().save(QString::fromUtf8(screenshot_path)+".menu.png"))return 1;
      menu->hide();
    }
    // Also inspect the only locally colored text in Settings in both palettes.
    auto* logging = fixture.window.findChild<QCheckBox*>("detailedLoggingCheckBox");
    logging->click();
    QApplication::processEvents();
    scroll_to_bottom();
    if (!fixture.window.grab().save(QString::fromUtf8(screenshot_path) + ".success.png"))
      return 1;
    fixture.store.fail_next_save = true;
    logging->click();
    QApplication::processEvents();
    scroll_to_bottom();
    if (!fixture.window.grab().save(QString::fromUtf8(screenshot_path) + ".error.png"))
      return 1;
    if(qEnvironmentVariableIsSet("HDRSHOT_SETTINGS_NATIVE"))return 0;
  }
  if(argc>=3 && std::string_view(argv[1])=="--update-ui-probe") {
    Fixture fixture;fixture.window.setWindowTitle(QStringLiteral("SeriousShot 更新界面隔离验证"));
    const QString output=QString::fromUtf8(argv[2]);QDir().mkpath(output);
    fixture.window.set_update_opener([]{});fixture.window.reload_and_show();fixture.window.resize(800,730);
    if(argc>=4&&std::string_view(argv[3])=="dark") application.styleHints()->setColorScheme(Qt::ColorScheme::Dark);
    else application.styleHints()->setColorScheme(Qt::ColorScheme::Light);
    auto step=std::make_shared<int>(0);auto* timer=new QTimer(&fixture.window);
    QObject::connect(timer,&QTimer::timeout,&fixture.window,[&,step]{
      update::View view;update::Candidate c;c.version={0,1,5};view.candidate=c;view.total=100;view.received=42;
      const std::array<update::Phase,5> phases{update::Phase::downloading,update::Phase::deferred,update::Phase::check_failed,update::Phase::manual_pending,update::Phase::ready};
      view.phase=phases[static_cast<size_t>(*step%5)];view.busy=view.phase==update::Phase::ready;view.detail=view.phase==update::Phase::check_failed?"更新源请求失败：网络暂时不可用或服务器限流。请稍后检查更新；已知的新版本与已下载的安装包仍保留，可以在网络恢复后继续安装。":"安装包已校验";
      fixture.window.set_update_view(view,true);QApplication::processEvents();
      fixture.window.grab().save(output+QString("/native-widget-%1.png").arg(*step));++*step;
    });timer->start(2500);QTimer::singleShot(15500,&application,&QCoreApplication::quit);return application.exec();
  }
  return hdrshot::test::run({
      {"language buttons keep complete labels and stable state geometry", language_buttons_keep_complete_labels_and_stable_insets_across_states},
        {"restart confirmation uses target language and safe queued callback", language_restart_confirmation_is_queued_targeted_and_recoverable},
      {"partial restart catalog disables action with resource error", incomplete_restart_catalog_disables_action_and_explains_resource_error},
      {"Chinese settings retain startup language while saving a preference", language_selection_saves_without_switching_the_running_language},
      {"Chinese login dialog preserves native diagnostic fields", login_dialog_localizes_known_message_and_retains_original_system_details},
      {"Windows missing override enables directly through native adapter and UI",windows_fresh_missing_startup_succeeds_without_dialog},
      {"login startup success uses system state without local bool",login_startup_success_and_signal_blocking},
      {"login permission return follows platform refresh policy with zero registration",login_startup_permission_roundtrip_requires_explicit_retry},
      {"login unknown and late write failure preserve system truth",login_startup_unknown_and_late_failure_preserve_truth},
      {"fixed shortcut groups use natural columns and 12px",fixed_shortcut_groups_use_natural_columns},
      {"screenshot sections keep 6/18/6 DIP gaps while scrolling", screenshot_sections_keep_exact_gaps_while_scrolling},
      {"localized reading names and selected chips fit minimum width", saved_reading_names_are_localized_and_all_chips_are_reachable},
      {"reading selector surfaces follow theme luminance without a tint", reading_selectors_preserve_theme_luminance_without_a_tint},
      {"reading selector blank hit area and independent chips", reading_selector_blank_area_opens_menu_and_chips_stay_independent},
      {"pinned tab content and viewport preserve shared background", pinned_tab_does_not_fill_the_shared_tab_background},
      {"pinned tab native parent blank background matches general", pinned_tab_native_parent_background_matches_general},
      {"pinned tab copy and minimum layout match defaults contract", pinned_tab_copy_and_minimum_layout_match_defaults_contract},
      {"pinned tab defaults persist immediately and roll back failed changes", pinned_tab_persists_future_defaults_and_rolls_back_both_controls},
      {"analysis defaults, separate readings, bounded scroll and error rollback", analysis_tab_defaults_are_shared_independent_and_rollback_immediately},
      {"update footer dynamic states preserve layout and actions", update_footer_states},
      {"Chinese pending update entry still opens details", pending_update_footer_opens_details},
      {"detailed log checkbox autosaves and restores on error", detailed_logging_applies_and_rolls_back_on_failure},
      {"fresh settings opens with either legacy flag and close stays closed", fresh_settings_window_ignores_legacy_presentation_flag_and_close_stays_closed},
      {"settings opens through injected platform activation", every_settings_open_uses_injected_window_activation},
      {"recording shortcut migration preserves capture", recording_hotkey_migrates_without_displacing_capture},
      {"recording tabs, field persistence and unbound hotkey recovery", recording_settings_tabs_preferences_and_hotkey_recovery},
      {"Chinese recording settings show fixed BT.2020 below SDR gamut", recording_hdr_gamut_is_fixed_below_sdr_gamut},
      {"settings reset button applies default", reset_button_restores_default_and_applies_immediately},
      {"hotkey editor requires explicit active focus", editor_records_only_after_explicit_click_focus_and_drops_focus_on_deactivate},
      {"custom button gates hotkey recording", custom_button_is_the_only_entry_to_recording_and_command_round_trips},
      {"settings general rows are wide and aligned", general_rows_are_wide_aligned_and_folder_actions_are_explicit},
      {"completion actions and precision auto apply", completion_actions_and_precision_apply_immediately},
      {"Windows capture compatibility UI persists each state change once", windows_capture_compatibility_controls_are_transactional},
      {"Windows checkbox click commits pending gain once", windows_capture_click_commits_pending_gain_once},
      {"save format switches relevant rows", save_format_switches_only_the_relevant_quality_rows},
      {"ISO JPEG label preserves stored format and quality", iso_jpeg_label_preserves_existing_format_and_quality},
      {"failed auto apply restores snapshot", failed_auto_apply_restores_the_last_valid_snapshot},
  });
}

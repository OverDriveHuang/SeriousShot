#include "application/settings_workflow.hpp"
#include "platform/qt/qt_settings_store_port.hpp"
#include "test_support.hpp"
#include "ui/qt/analysis_readings.hpp"
#include "ui/qt/analysis_defaults_json.hpp"
#include "ui/qt/ui_language_runtime.hpp"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QTemporaryDir>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#include <optional>
#include <string>
#include <limits>
#include <vector>

namespace {

QByteArray ini_bytes(const QString& path) {
  QFile file(path);
  HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
  return file.readAll();
}

bool raw_language_matches(const QSettings& raw, const QString& expected) {
  return expected.isNull() ? !raw.contains("uiLanguage")
      : raw.contains("uiLanguage") && raw.value("uiLanguage").toString() == expected;
}

void ui_language_is_optional_and_only_changes_on_a_language_patch() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  for (unsigned int schema = 1; schema <= 5; ++schema) {
    const auto path = directory.filePath(QString::number(schema) + ".ini");
    {
      QSettings raw(path, QSettings::IniFormat);
      raw.setValue("schemaVersion", schema);
      raw.setValue("globalCaptureHotkey", "Ctrl+Alt+9");
      raw.sync();
      HDRSHOT_CHECK(raw.status() == QSettings::NoError);
    }
    QtSettingsStorePort store(path.toStdString(), "Ctrl+Shift+2", "/Pictures");
    HDRSHOT_CHECK(!store.load().value().ui_language);
    HDRSHOT_CHECK(SettingsWorkflow::change_detailed_logging(true, store).has_value());
    QSettings raw(path, QSettings::IniFormat);
    HDRSHOT_CHECK(!raw.contains("uiLanguage"));
    HDRSHOT_CHECK(raw.value("schemaVersion").toUInt() == 5);
    HDRSHOT_CHECK(raw.value("globalCaptureHotkey").toString() == "Ctrl+Alt+9");
    for (const auto& invalid : {QStringLiteral(""), QStringLiteral("zh-Hant"), QStringLiteral("EN")}) {
      raw.setValue("uiLanguage", invalid);
      raw.sync();
      HDRSHOT_CHECK(!store.load().value().ui_language);
      HDRSHOT_CHECK(SettingsWorkflow::mark_initial_settings_presented(store).has_value());
      HDRSHOT_CHECK(raw_language_matches(raw, invalid));
    }
    for (const auto language : {UiLanguage::simplified_chinese, UiLanguage::english}) {
      const auto before = store.load().value();
      const auto saved = SettingsWorkflow::change_ui_language(language, store);
      HDRSHOT_CHECK(saved && saved.value().settings_revision == before.revision + 1);
      auto expected = before;
      expected.ui_language = language;
      ++expected.revision;
      QtSettingsStorePort reopened(path.toStdString(), "ignored", "ignored");
      HDRSHOT_CHECK(reopened.load().value() == expected);
      HDRSHOT_CHECK(raw_language_matches(raw, language == UiLanguage::simplified_chinese
          ? QStringLiteral("zh-CN") : QStringLiteral("en")));
    }
  }
}

void ui_language_rejects_invalid_and_combined_patches_without_mutating() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  QtSettingsStorePort store(path.toStdString(), "Ctrl+Shift+2", "/Pictures");
  HDRSHOT_CHECK(SettingsWorkflow::change_ui_language(UiLanguage::simplified_chinese, store).has_value());
  const auto before = ini_bytes(path);
  const auto snapshot = store.load().value();
  const auto rejected = [&](const SettingsPatch& patch) {
    const auto result = store.save(patch);
    HDRSHOT_CHECK(!result && result.error().code == ErrorCode::invalid_input);
    HDRSHOT_CHECK(ini_bytes(path) == before);
    HDRSHOT_CHECK(store.load().value() == snapshot);
  };
  for (const auto assign : {
       +[](SettingsPatch& patch) { patch.detailed_logging = false; },
       +[](SettingsPatch& patch) { patch.recording_range = RecordingRange::sdr; },
       +[](SettingsPatch& patch) { patch.cast_preference = CastPreference::quality; },
       +[](SettingsPatch& patch) { patch.cast_frame_rate = CastFrameRate::fps_60; },
       +[](SettingsPatch& patch) { patch.pq_diffuse_white = PqDiffuseWhite::nits_100; },
       +[](SettingsPatch& patch) { patch.analysis_defaults = AnalysisDefaults{}; },
       +[](SettingsPatch& patch) { patch.pinned_screenshot_defaults = PinnedScreenshotDefaults{}; },
       +[](SettingsPatch& patch) { patch.windows_capture_bypass_sdr_white_enabled = false; }}) {
    SettingsPatch patch;
    patch.ui_language = UiLanguage::english;
    assign(patch);
    rejected(patch);
  }
  SettingsPatch invalid;
  invalid.ui_language = static_cast<UiLanguage>(-1);
  rejected(invalid);
}

class ScopedIniWriteBlock {
 public:
  ScopedIniWriteBlock(const QString& file, const QString& directory) {
#ifdef Q_OS_WIN
    (void)directory;
    // QSettings can read, but its atomic rename cannot replace this open file.
    handle_ = CreateFileW(reinterpret_cast<LPCWSTR>(file.utf16()), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    HDRSHOT_CHECK(handle_ != INVALID_HANDLE_VALUE);
#else
    (void)file;
    directory_ = directory;
    HDRSHOT_CHECK(QFile::setPermissions(directory_, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
#endif
  }
  ~ScopedIniWriteBlock() {
#ifdef Q_OS_WIN
    CloseHandle(handle_);
#else
    QFile::setPermissions(directory_, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
#endif
  }
  ScopedIniWriteBlock(const ScopedIniWriteBlock&) = delete;
  ScopedIniWriteBlock& operator=(const ScopedIniWriteBlock&) = delete;

 private:
#ifdef Q_OS_WIN
  HANDLE handle_{INVALID_HANDLE_VALUE};
#else
  QString directory_;
#endif
};

void failed_ui_language_write_cannot_leak_into_the_next_save() {
  using namespace hdrshot;
  for (const auto& [prior, prior_revision] :
       {std::pair{QString{}, 41}, std::pair{QStringLiteral("invalid"), 41},
        std::pair{QStringLiteral("zh-CN"), 41}, std::pair{QString{}, 0}}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    const auto path = directory.filePath("settings.ini");
    {
      QSettings raw(path, QSettings::IniFormat);
      raw.setValue("unrelatedKey", "original");
      if (prior_revision) raw.setValue("revision", prior_revision);
      if (!prior.isNull()) raw.setValue("uiLanguage", prior);
      raw.sync();
      HDRSHOT_CHECK(raw.status() == QSettings::NoError);
    }
    const auto bytes_before = ini_bytes(path);
    QtSettingsStorePort store(path.toStdString(), "Ctrl+Shift+2", "/Pictures");
    {
      const ScopedIniWriteBlock write_block(path, directory.path());
      const auto failed = SettingsWorkflow::change_ui_language(UiLanguage::english, store);
      HDRSHOT_CHECK(!failed && failed.error().code == ErrorCode::permission_denied);
      HDRSHOT_CHECK(failed.error().safe_context.at("qtStatus") ==
          std::to_string(QSettings::AccessError));
      HDRSHOT_CHECK(ini_bytes(path) == bytes_before);
      const QSettings second_instance(path, QSettings::IniFormat);
      HDRSHOT_CHECK(raw_language_matches(second_instance, prior));
      HDRSHOT_CHECK(second_instance.contains("revision") == (prior_revision != 0));
      HDRSHOT_CHECK(second_instance.value("revision").toInt() == prior_revision);
    }
    const auto unrelated = SettingsWorkflow::change_detailed_logging(true, store);
    HDRSHOT_CHECK(unrelated && unrelated.value().settings_revision ==
        static_cast<std::uint64_t>(prior_revision + 1));
    const auto independent_read = [&](const QString& expected_language, const int revision) {
      const QStringList args{"--verify-ini", path,
          expected_language.isNull() ? QStringLiteral("<absent>") : expected_language,
          QString::number(revision)};
      HDRSHOT_CHECK(QProcess::execute(QCoreApplication::applicationFilePath(), args) == 0);
    };
    independent_read(prior, prior_revision + 1);
    HDRSHOT_CHECK(SettingsWorkflow::change_ui_language(UiLanguage::english, store).has_value());
    independent_read(QStringLiteral("en"), prior_revision + 2);
  }
}

void pinned_defaults_roundtrip_and_invalid_patch_is_atomic() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini").toStdString();
  hdrshot::QtSettingsStorePort store(path, "Command+Shift+2", "/Pictures");
  HDRSHOT_CHECK(store.load().value().pinned_screenshot_defaults == hdrshot::PinnedScreenshotDefaults{});
  HDRSHOT_CHECK(store.load().value().pinned_screenshot_defaults.short_edge == 500);
  for (int edge = 450; edge <= 800; edge += 50) {
    const hdrshot::PinnedScreenshotDefaults chosen{edge % 100 == 0, edge};
    hdrshot::SettingsPatch patch;
    patch.pinned_screenshot_defaults = chosen;
    HDRSHOT_CHECK(store.save(patch).has_value());
    hdrshot::QtSettingsStorePort reopened(path, "ignored", "ignored");
    HDRSHOT_CHECK(reopened.load().value().pinned_screenshot_defaults == chosen);
  }
  const auto before = store.load().value();
  for (const int bad : {-1, 399, 400, 425, 801}) {
    hdrshot::SettingsPatch patch;
    patch.pinned_screenshot_defaults = hdrshot::PinnedScreenshotDefaults{false, bad};
    patch.default_save_folder = "/Changed";
    HDRSHOT_CHECK(!store.save(patch));
    HDRSHOT_CHECK(store.load().value() == before);
  }
  hdrshot::SettingsPatch unrelated;
  unrelated.detailed_logging = true;
  unrelated.analysis_defaults = hdrshot::AnalysisDefaults{};
  HDRSHOT_CHECK(store.save(unrelated).has_value());
  HDRSHOT_CHECK(store.load().value().pinned_screenshot_defaults == before.pinned_screenshot_defaults);
}

void pinned_defaults_migrate_missing_and_recover_corrupt_fields_independently() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  QSettings raw(path, QSettings::IniFormat);
  raw.setValue("schemaVersion", 1);
  raw.setValue("globalCaptureHotkey", "Command+Option+9");
  raw.sync();
  hdrshot::QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
  HDRSHOT_CHECK(store.load().value().pinned_screenshot_defaults == hdrshot::PinnedScreenshotDefaults{});
  HDRSHOT_CHECK(store.load().value().pinned_screenshot_defaults.short_edge == 500);
  raw.setValue("pinnedScreenshotAlwaysOnTop", false);
  raw.setValue("pinnedScreenshotShortEdge", 400);
  raw.sync();
  const auto legacy=store.load();
  HDRSHOT_CHECK(legacy.has_value());
  HDRSHOT_CHECK(!legacy.value().pinned_screenshot_defaults.always_on_top);
  HDRSHOT_CHECK(legacy.value().pinned_screenshot_defaults.short_edge == 450);
  HDRSHOT_CHECK(legacy.value().global_capture_hotkey == "Command+Option+9");
  hdrshot::SettingsPatch persist_legacy;
  persist_legacy.pinned_screenshot_defaults=legacy.value().pinned_screenshot_defaults;
  HDRSHOT_CHECK(store.save(persist_legacy).has_value());
  raw.sync();
  HDRSHOT_CHECK(raw.value("pinnedScreenshotShortEdge").toInt() == 450);
  for (const auto* malformed : {"", "true-ish", "0", "1", "2"}) {
    raw.setValue("pinnedScreenshotAlwaysOnTop", malformed);
    raw.setValue("pinnedScreenshotShortEdge", 650);
    raw.sync();
    const auto loaded = store.load();
    HDRSHOT_CHECK(loaded.has_value());
    HDRSHOT_CHECK(loaded.value().pinned_screenshot_defaults.always_on_top);
    HDRSHOT_CHECK(loaded.value().pinned_screenshot_defaults.short_edge == 650);
    HDRSHOT_CHECK(loaded.value().global_capture_hotkey == "Command+Option+9");
  }
  for (const auto* malformed : {"", "400.5", "NaN", "399", "425", "801", "9999999999999999999999"}) {
    raw.setValue("pinnedScreenshotAlwaysOnTop", false);
    raw.setValue("pinnedScreenshotShortEdge", malformed);
    raw.sync();
    const auto loaded = store.load();
    HDRSHOT_CHECK(loaded.has_value());
    HDRSHOT_CHECK(!loaded.value().pinned_screenshot_defaults.always_on_top);
    HDRSHOT_CHECK(loaded.value().pinned_screenshot_defaults.short_edge == 500);
  }
}

void defaults_and_patches_persist_across_instances() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath(QStringLiteral("settings.ini")).toStdString();
  hdrshot::QtSettingsStorePort first(path, "Command+Shift+2", "/Pictures/SeriousShot");
  const auto defaults = first.load();
  HDRSHOT_CHECK(defaults.has_value());
  HDRSHOT_CHECK(defaults.value().revision == 0);
  HDRSHOT_CHECK(defaults.value().global_capture_hotkey == "Command+Shift+2");
  HDRSHOT_CHECK(defaults.value().default_save_folder == "/Pictures/SeriousShot");
  HDRSHOT_CHECK(
      defaults.value().save_format == hdrshot::SaveFormat::png_display_p3_dual_range);
  HDRSHOT_CHECK(
      defaults.value().pq_diffuse_white == hdrshot::PqDiffuseWhite::nits_203);
  HDRSHOT_CHECK(
      defaults.value().hdr_pq_precision == hdrshot::HdrPqPrecision::bits_10);
  HDRSHOT_CHECK(
      defaults.value().ultra_hdr_jpeg_quality ==
      hdrshot::UltraHdrJpegQuality::balanced);
  HDRSHOT_CHECK(
      defaults.value().enter_completion_action ==
      hdrshot::CompletionAction::copy_to_clipboard);
  HDRSHOT_CHECK(
      defaults.value().double_click_completion_action ==
      hdrshot::CompletionAction::copy_to_clipboard);
  HDRSHOT_CHECK(!defaults.value().initial_settings_presented);
  HDRSHOT_CHECK(!defaults.value().detailed_logging);
#ifdef Q_OS_WIN
  HDRSHOT_CHECK(defaults.value().windows_scrgb_gain == 0.5);
#else
  HDRSHOT_CHECK(defaults.value().windows_scrgb_gain == 1.0);
#endif
  HDRSHOT_CHECK(!defaults.value().windows_capture_gain_enabled);
  HDRSHOT_CHECK(!defaults.value().windows_capture_bypass_sdr_white_enabled);

  hdrshot::SettingsPatch hotkey;
  hotkey.global_capture_hotkey = "Command+Option+2";
  const auto first_saved = first.save(hotkey);
  HDRSHOT_CHECK(first_saved.has_value());
  HDRSHOT_CHECK(first_saved.value().revision == 1);

  hdrshot::SettingsPatch folder;
  folder.default_save_folder = "/Screenshots";
  const auto second_saved = first.save(folder);
  HDRSHOT_CHECK(second_saved.has_value());
  HDRSHOT_CHECK(second_saved.value().revision == 2);

  hdrshot::SettingsPatch format;
  format.save_format = hdrshot::SaveFormat::ultra_hdr_jpeg;
  format.pq_diffuse_white = hdrshot::PqDiffuseWhite::nits_100;
  format.hdr_pq_precision = hdrshot::HdrPqPrecision::bits_10;
  format.ultra_hdr_jpeg_quality = hdrshot::UltraHdrJpegQuality::maximum;
  format.enter_completion_action = hdrshot::CompletionAction::save_default;
  format.double_click_completion_action = hdrshot::CompletionAction::save_as;
  format.initial_settings_presented = true;
  format.detailed_logging = true;
#ifdef Q_OS_WIN
  format.windows_scrgb_gain = 0.5;
  format.windows_capture_gain_enabled = true;
  format.windows_capture_bypass_sdr_white_enabled = true;
#endif
  const auto third_saved = first.save(format);
  HDRSHOT_CHECK(third_saved.has_value());
  HDRSHOT_CHECK(third_saved.value().revision == 3);

  hdrshot::QtSettingsStorePort reopened(path, "ignored", "ignored");
  const auto loaded = reopened.load();
  HDRSHOT_CHECK(loaded.has_value());
  HDRSHOT_CHECK(loaded.value().revision == 3);
  HDRSHOT_CHECK(loaded.value().global_capture_hotkey == "Command+Option+2");
  HDRSHOT_CHECK(loaded.value().default_save_folder == "/Screenshots");
  HDRSHOT_CHECK(
      loaded.value().save_format == hdrshot::SaveFormat::ultra_hdr_jpeg);
  HDRSHOT_CHECK(loaded.value().pq_diffuse_white == hdrshot::PqDiffuseWhite::nits_100);
  HDRSHOT_CHECK(loaded.value().hdr_pq_precision == hdrshot::HdrPqPrecision::bits_10);
  HDRSHOT_CHECK(
      loaded.value().ultra_hdr_jpeg_quality ==
      hdrshot::UltraHdrJpegQuality::maximum);
  HDRSHOT_CHECK(
      loaded.value().enter_completion_action == hdrshot::CompletionAction::save_default);
  HDRSHOT_CHECK(
      loaded.value().double_click_completion_action == hdrshot::CompletionAction::save_as);
  HDRSHOT_CHECK(loaded.value().initial_settings_presented);
  HDRSHOT_CHECK(loaded.value().detailed_logging);
#ifdef Q_OS_WIN
  HDRSHOT_CHECK(loaded.value().windows_scrgb_gain == 0.5);
  HDRSHOT_CHECK(loaded.value().windows_capture_gain_enabled);
  HDRSHOT_CHECK(loaded.value().windows_capture_bypass_sdr_white_enabled);
  QSettings raw(QString::fromStdString(path), QSettings::IniFormat);
  HDRSHOT_CHECK(raw.value("windowsCaptureCompatibilityVersion").toInt() == 1);
  HDRSHOT_CHECK(raw.value("windowsCaptureGainEnabled").toBool());
  HDRSHOT_CHECK(raw.value("windowsCaptureBypassSdrWhiteEnabled").toBool());
  HDRSHOT_CHECK(raw.value("windowsScRgbGain").toDouble() == 0.5);
#endif
  hdrshot::SettingsPatch quiet;
  quiet.detailed_logging = false;
  HDRSHOT_CHECK(reopened.save(quiet).has_value());
  HDRSHOT_CHECK(!first.load().value().detailed_logging);
}

void invalid_windows_gain_never_commits() {
#ifdef Q_OS_WIN
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini").toStdString();
  hdrshot::QtSettingsStorePort store(path, "Control+Shift+2", "/Pictures");
  auto before = store.load().value();
  for (const double invalid : {-0.01, 3.01, std::numeric_limits<double>::infinity(),
      std::numeric_limits<double>::quiet_NaN()}) {
    hdrshot::SettingsPatch patch;
    patch.windows_scrgb_gain = invalid;
    HDRSHOT_CHECK(!store.save(patch));
    HDRSHOT_CHECK(store.load().value() == before);
  }
  QSettings damaged(QString::fromStdString(path), QSettings::IniFormat);
  damaged.setValue("windowsScRgbGain", "nan");
  damaged.sync();
  HDRSHOT_CHECK(!store.load());
#endif
}

void legacy_windows_gain_migrates_without_enabling_bypass() {
#ifdef Q_OS_WIN
  for (const double legacy_gain : {0.0, 0.5, 1.0, 1.274008, 3.0}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    const auto path = directory.filePath("settings.ini");
    {
      QSettings legacy(path, QSettings::IniFormat);
      legacy.setValue("schemaVersion", 5);
      legacy.setValue("windowsScRgbGain", legacy_gain);
      legacy.sync();
    }
    hdrshot::QtSettingsStorePort store(path.toStdString(), "Control+Shift+2", "/Pictures");
    const auto loaded = store.load();
    HDRSHOT_CHECK(loaded.has_value());
    HDRSHOT_CHECK(loaded.value().windows_capture_gain_enabled == (legacy_gain != 1.0));
    HDRSHOT_CHECK(!loaded.value().windows_capture_bypass_sdr_white_enabled);
    HDRSHOT_CHECK(loaded.value().windows_scrgb_gain ==
        (legacy_gain == 1.0 ? 0.5 : legacy_gain));
    hdrshot::SettingsPatch other;
    other.detailed_logging = true;
    HDRSHOT_CHECK(store.save(other).has_value());
    const auto reopened = store.load();
    HDRSHOT_CHECK(reopened.has_value());
    HDRSHOT_CHECK(reopened.value().windows_capture_gain_enabled ==
        loaded.value().windows_capture_gain_enabled);
    HDRSHOT_CHECK(reopened.value().windows_scrgb_gain == loaded.value().windows_scrgb_gain);
    QSettings raw(path, QSettings::IniFormat);
    HDRSHOT_CHECK(raw.value("windowsCaptureCompatibilityVersion").toInt() == 1);
    HDRSHOT_CHECK(raw.value("windowsCaptureBypassSdrWhiteEnabled").toString() == "false");
  }
#endif
}

void windows_compatibility_preserves_independent_options() {
#ifdef Q_OS_WIN
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini").toStdString();
  hdrshot::QtSettingsStorePort store(path, "Control+Shift+2", "/Pictures");
  hdrshot::SettingsPatch patch;
  patch.windows_capture_gain_enabled = false;
  patch.windows_capture_bypass_sdr_white_enabled = true;
  patch.windows_scrgb_gain = 1.274008;
  const auto first = store.save(patch);
  HDRSHOT_CHECK(first.has_value());
  HDRSHOT_CHECK(first.value().revision == 1);
  hdrshot::QtSettingsStorePort reopened(path, "Control+Shift+2", "/Pictures");
  const auto loaded = reopened.load();
  HDRSHOT_CHECK(loaded.has_value());
  HDRSHOT_CHECK(!loaded.value().windows_capture_gain_enabled);
  HDRSHOT_CHECK(loaded.value().windows_capture_bypass_sdr_white_enabled);
  HDRSHOT_CHECK(loaded.value().windows_scrgb_gain == 1.274008);
  patch.windows_capture_gain_enabled = true;
  patch.windows_capture_bypass_sdr_white_enabled = false;
  patch.windows_scrgb_gain = 0.0;
  const auto second = reopened.save(patch);
  HDRSHOT_CHECK(second.has_value());
  HDRSHOT_CHECK(second.value().revision == 2);
  const auto reloaded = store.load();
  HDRSHOT_CHECK(reloaded.has_value());
  HDRSHOT_CHECK(reloaded.value().windows_capture_gain_enabled);
  HDRSHOT_CHECK(!reloaded.value().windows_capture_bypass_sdr_white_enabled);
  HDRSHOT_CHECK(reloaded.value().windows_scrgb_gain == 0.0);
#endif
}

#ifdef Q_OS_WIN
void sparse_windows_edits_preserve_newer_ini_settings() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  QtSettingsStorePort first(path.toStdString(), "Control+Shift+2", "/Pictures");
  auto expected = first.load().value();
  // A second writer saved a gain more precise than the editor's 12 decimal places.
  QtSettingsStorePort second(path.toStdString(), "Control+Shift+2", "/Pictures");
  SettingsPatch newer;
  newer.pq_diffuse_white = expected.pq_diffuse_white = PqDiffuseWhite::nits_100;
  newer.windows_scrgb_gain = expected.windows_scrgb_gain = 1.274008123456789;
  newer.windows_capture_bypass_sdr_white_enabled = expected.windows_capture_bypass_sdr_white_enabled = true;
  HDRSHOT_CHECK(second.save(newer).value().revision == ++expected.revision);

  const auto verify = [&](const auto& saved) {
    ++expected.revision;
    HDRSHOT_CHECK(saved && saved.value().settings_revision == expected.revision);
    // Read the committed bytes under a fresh path, outside QSettings' shared cache.
    const auto copy = directory.filePath(QString::number(expected.revision) + ".ini");
    HDRSHOT_CHECK(QFile::copy(path, copy));
    QtSettingsStorePort reopened(copy.toStdString(), "unused", "/unused");
    HDRSHOT_CHECK(reopened.load().value() == expected);
  };
  expected.windows_capture_gain_enabled = true;
  verify(SettingsWorkflow::change_windows_capture_compatibility(
      true, std::nullopt, std::nullopt, first));
  expected.windows_capture_bypass_sdr_white_enabled = false;
  verify(SettingsWorkflow::change_windows_capture_compatibility(
      std::nullopt, false, std::nullopt, second));
  expected.windows_scrgb_gain = 0.0;
  verify(SettingsWorkflow::change_windows_capture_compatibility(
      std::nullopt, std::nullopt, 0.0, first));
}
#endif

void malformed_windows_compatibility_fails_without_writing() {
#ifdef Q_OS_WIN
  struct BadSetting { const char* key; const char* value; const char* field; };
  for (const auto bad : {
      BadSetting{"windowsCaptureCompatibilityVersion", "2", "windowsCaptureCompatibilityVersion"},
      BadSetting{"windowsCaptureGainEnabled", "yes", "windowsCaptureGainEnabled"},
      BadSetting{"windowsCaptureBypassSdrWhiteEnabled", "2", "windowsCaptureBypassSdrWhiteEnabled"},
      BadSetting{"windowsScRgbGain", "NaN", "windowsScRgbGain"},
      BadSetting{"windowsScRgbGain", "3.1", "windowsScRgbGain"}}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    const auto path = directory.filePath("settings.ini");
    {
      QSettings raw(path, QSettings::IniFormat);
      raw.setValue("windowsCaptureCompatibilityVersion", 1);
      raw.setValue("windowsCaptureGainEnabled", true);
      raw.setValue("windowsCaptureBypassSdrWhiteEnabled", false);
      raw.setValue("windowsScRgbGain", 0.5);
      raw.setValue(bad.key, bad.value);
      raw.sync();
    }
    hdrshot::QtSettingsStorePort store(path.toStdString(), "Control+Shift+2", "/Pictures");
    const auto loaded = store.load();
    HDRSHOT_CHECK(!loaded);
    HDRSHOT_CHECK(loaded.error().code == hdrshot::ErrorCode::settings_corrupt);
    HDRSHOT_CHECK(loaded.error().safe_context.at("field") == bad.field);
    hdrshot::SettingsPatch patch;
    patch.detailed_logging = true;
    HDRSHOT_CHECK(!store.save(patch));
    QSettings raw(path, QSettings::IniFormat);
    HDRSHOT_CHECK(!raw.contains("detailedLogging"));
  }
  for (const auto missing_key : {"windowsCaptureGainEnabled",
      "windowsCaptureBypassSdrWhiteEnabled", "windowsScRgbGain"}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    const auto path = directory.filePath("settings.ini");
    {
      QSettings raw(path, QSettings::IniFormat);
      raw.setValue("windowsCaptureCompatibilityVersion", 1);
      raw.setValue("windowsCaptureGainEnabled", true);
      raw.setValue("windowsCaptureBypassSdrWhiteEnabled", false);
      raw.setValue("windowsScRgbGain", 0.5);
      raw.remove(missing_key);
      raw.sync();
    }
    hdrshot::QtSettingsStorePort store(path.toStdString(), "Control+Shift+2", "/Pictures");
    const auto loaded = store.load();
    HDRSHOT_CHECK(!loaded);
    HDRSHOT_CHECK(loaded.error().code == hdrshot::ErrorCode::settings_corrupt);
    HDRSHOT_CHECK(loaded.error().safe_context.at("field") == missing_key);
  }
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  {
    QSettings raw(path, QSettings::IniFormat);
    raw.setValue("windowsCaptureGainEnabled", true);
    raw.sync();
  }
  hdrshot::QtSettingsStorePort store(path.toStdString(), "Control+Shift+2", "/Pictures");
  const auto partial = store.load();
  HDRSHOT_CHECK(!partial);
  HDRSHOT_CHECK(partial.error().safe_context.at("field") ==
      "windowsCaptureCompatibilityVersion");
#endif
}

void schema_one_migrates_old_format_and_defaults_diffuse_white() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto qpath = directory.filePath(QStringLiteral("settings.ini"));
  QSettings settings(qpath, QSettings::IniFormat);
  settings.setValue(QStringLiteral("schemaVersion"), 1);
  settings.setValue(QStringLiteral("saveFormat"), QStringLiteral("png_hdr_sdr"));
  settings.sync();

  hdrshot::QtSettingsStorePort store(
      qpath.toStdString(), "Command+Shift+2", "/Pictures/SeriousShot");
  const auto loaded = store.load();
  HDRSHOT_CHECK(loaded.has_value());
  HDRSHOT_CHECK(loaded.value().schema_version == 5U);
  HDRSHOT_CHECK(
      loaded.value().save_format == hdrshot::SaveFormat::png_display_p3_dual_range);
  HDRSHOT_CHECK(loaded.value().pq_diffuse_white == hdrshot::PqDiffuseWhite::nits_203);
  HDRSHOT_CHECK(loaded.value().hdr_pq_precision == hdrshot::HdrPqPrecision::bits_10);
  HDRSHOT_CHECK(
      loaded.value().ultra_hdr_jpeg_quality ==
      hdrshot::UltraHdrJpegQuality::balanced);
  HDRSHOT_CHECK(loaded.value().initial_settings_presented);
}

void schema_two_defaults_hdr_pq_precision() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto qpath = directory.filePath(QStringLiteral("settings.ini"));
  QSettings settings(qpath, QSettings::IniFormat);
  settings.setValue(QStringLiteral("schemaVersion"), 2);
  settings.setValue(QStringLiteral("saveFormat"),
                    QStringLiteral("png_display_p3_dual_range"));
  settings.setValue(QStringLiteral("pqDiffuseWhiteNits"), 100U);
  settings.sync();

  hdrshot::QtSettingsStorePort store(
      qpath.toStdString(), "Command+Shift+2", "/Pictures/SeriousShot");
  const auto loaded = store.load();
  HDRSHOT_CHECK(loaded.has_value());
  HDRSHOT_CHECK(loaded.value().schema_version == 5U);
  HDRSHOT_CHECK(loaded.value().pq_diffuse_white == hdrshot::PqDiffuseWhite::nits_100);
  HDRSHOT_CHECK(loaded.value().hdr_pq_precision == hdrshot::HdrPqPrecision::bits_10);
  HDRSHOT_CHECK(
      loaded.value().ultra_hdr_jpeg_quality ==
      hdrshot::UltraHdrJpegQuality::balanced);
  HDRSHOT_CHECK(loaded.value().initial_settings_presented);
}

void unsupported_schema_fails_explicitly() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto qpath = directory.filePath(QStringLiteral("settings.ini"));
  QSettings settings(qpath, QSettings::IniFormat);
  settings.setValue(QStringLiteral("schemaVersion"), 99);
  settings.sync();

  hdrshot::QtSettingsStorePort store(
      qpath.toStdString(), "Command+Shift+2", "/Pictures/SeriousShot");
  const auto loaded = store.load();
  HDRSHOT_CHECK(!loaded.has_value());
  HDRSHOT_CHECK(loaded.error().code == hdrshot::ErrorCode::settings_corrupt);
}

void analyzer_preferences_are_independent_bounded_and_preserved() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini").toStdString();
  hdrshot::QtSettingsStorePort store(path,"Command+Shift+2","/Pictures");
  HDRSHOT_CHECK(store.load().value().analyzer_preferences_json.empty());
  hdrshot::SettingsPatch analysis;
  analysis.analyzer_preferences_json = R"({"version":1,"white":100,"ratios":[0.7,0.4,0.6,0.5]})";
  HDRSHOT_CHECK(store.save(analysis).has_value());
  const auto first = store.load().value();
  HDRSHOT_CHECK(first.pq_diffuse_white == hdrshot::PqDiffuseWhite::nits_203);
  hdrshot::SettingsPatch other;
  other.save_format = hdrshot::SaveFormat::ultra_hdr_jpeg;
  HDRSHOT_CHECK(store.save(other).has_value());
  hdrshot::QtSettingsStorePort reopened(path,"Command+Shift+2","/Pictures");
  HDRSHOT_CHECK(reopened.load().value().analyzer_preferences_json == *analysis.analyzer_preferences_json);
  const auto before = reopened.load().value();
  analysis.analyzer_preferences_json = std::string(65537,'x');
  analysis.pq_diffuse_white = hdrshot::PqDiffuseWhite::nits_100;
  HDRSHOT_CHECK(!reopened.save(analysis));
  HDRSHOT_CHECK(reopened.load().value() == before);
  QSettings damaged(QString::fromStdString(path), QSettings::IniFormat);
  damaged.setValue("analyzerPreferences", QString(65537, QChar('x')));
  damaged.sync();
  HDRSHOT_CHECK(reopened.load().has_value());
  HDRSHOT_CHECK(reopened.load().value().analyzer_preferences_json.empty());
  HDRSHOT_CHECK(reopened.load().value().save_format == before.save_format);
}

void scalar_readings_are_separate_precise_and_deduplicated() {
  hdrshot::MagnifierReadings all;all.selected.fill(true);
  auto r=hdrshot::magnifier_readout({2,.25,.125},203,false);
  auto rows=hdrshot::magnifier_scalar_rows(r,all);
  HDRSHOT_CHECK(std::count_if(rows.begin(),rows.end(),[](const auto& x){return x.value=="--";})==13);
  hdrshot::AnalyzerReadings fields;fields.selected.fill(true);
  auto readout=hdrshot::analysis::make_readout({2,2,2},{1,1,1},1,0,{hdrshot::analysis::WorkingSpace::display_p3_sdr,203,0});
  const auto sdr=hdrshot::analyzer_reading_rows(readout,fields,hdrshot::analysis::WorkingSpace::display_p3_sdr);
  HDRSHOT_CHECK(sdr.filter("L*a*b*").size()==1 && sdr.filter("ITP").empty() && !sdr.join("\n").contains("--"));
  HDRSHOT_CHECK(std::isfinite(readout.encoded_luma));HDRSHOT_CHECK_NEAR(readout.encoded_luma,1,1e-12);
}

void analyzer_group_selection_and_saved_ids_cover_every_combination() {
  using namespace hdrshot;
  using Space = analysis::WorkingSpace;
  using Kind = AnalyzerReadingKind;
  using Mode = AnalyzerReadingMode;
  const auto defaults = AnalyzerReadings{};
  HDRSHOT_CHECK(defaults.selected[2] &&
                std::count(defaults.selected.begin(), defaults.selected.end(), true) == 1);
  for (unsigned mask = 0; mask < 128; ++mask) {
    QJsonArray flags;
    for (unsigned i = 0; i < 7; ++i) flags.append(bool(mask & (1u << i)));
    const auto json = QJsonDocument(QJsonObject{{"version", 2}, {"analyzer", flags}});
    const auto saved = analysis_defaults_from_json(QString::fromUtf8(json.toJson()));
    const auto& f = saved.analyzer.selected;
    for (std::size_t i = 0; i < f.size(); ++i)
      HDRSHOT_CHECK(f[i] == bool(mask & (1u << i)));
    HDRSHOT_CHECK(analysis_defaults_from_json(analysis_defaults_json(saved)) == saved);
    for (const auto space : {Space::srgb_sdr, Space::display_p3_sdr, Space::display_p3_pq, Space::bt2020_pq}) {
      const bool hdr = space == Space::display_p3_pq || space == Space::bt2020_pq;
      for (const auto mode : {Mode::hover, Mode::fixed}) {
        const auto groups = analyzer_reading_groups({}, saved.analyzer, space, mode);
        std::vector<Kind> kinds;
        QStringList channels;
        for (const auto& group : groups) {
          kinds.push_back(group.kind);
          if (group.kind == Kind::working_rgb || group.kind == Kind::luma)
            HDRSHOT_CHECK(group.unit == (hdr ? "PQ" : "sRGB"));
          for (const auto& channel : group.channels) {
            channels << channel.name;
            HDRSHOT_CHECK(channel.value == "--");
          }
        }
        std::vector<Kind> expected;
        if (f[0]) expected.push_back(Kind::source_linear);
        if (f[1]) expected.push_back(Kind::working_rgb);
        if (f[2] || (!mask && mode == Mode::fixed)) expected.push_back(Kind::linear_nits);
        if (f[3] && !f[1]) expected.push_back(Kind::luma);
        if (hdr && f[4]) expected.push_back(Kind::itp);
        if (hdr && f[5]) expected.push_back(Kind::ictcp);
        if (!hdr && (f[4] || f[5])) expected.push_back(Kind::lab);
        if (f[6]) expected.push_back(Kind::hue_chroma);
        HDRSHOT_CHECK(kinds == expected);
        HDRSHOT_CHECK(channels.count("Y′") == int(f[3]));
        HDRSHOT_CHECK(channels.count("R′") == int(f[1]));
        HDRSHOT_CHECK(channels.count("L*") == int(!hdr && (f[4] || f[5])));
        HDRSHOT_CHECK(channels.count("I") == (hdr ? int(f[4]) + int(f[5]) : 0));
      }
    }
  }
}

void analyzer_numbers_are_rounded_once_per_surface() {
  using namespace hdrshot;
  using Space = analysis::WorkingSpace;
  using Mode = AnalyzerReadingMode;
  AnalyzerReadings fields;
  fields.selected.fill(true);
  analysis::Readout r;
  r.valid_count = 1;
  r.source_rgb_edr = {1.012345, -0.000049, -0.000051};
  r.encoded_luma = 0.413248;
  r.signal_rgb = {0.476567, 0.401956, 0.331199};
  r.y_nits = 40.64839;
  r.work_rgb_nits = {72.37009, 31.115898, 14.75518};
  r.perceptual = {0.42078, -0.042239, 0.08286};
  r.hue_degrees = 116.343576;
  r.chroma = 0.095071;
  const auto hover = analyzer_reading_groups(r, fields, Space::display_p3_pq);
  HDRSHOT_CHECK(hover.size() == 6);
  const auto row = [](const AnalyzerReadingGroup& group) {
    QStringList cells;
    for (const auto& c : group.channels) cells << c.name + "=" + c.value;
    return cells.join(" ");
  };
  HDRSHOT_CHECK(row(hover[0]) == "R=1.0123 G=0.0000 B=-0.0001");
  HDRSHOT_CHECK(row(hover[1]) == "Y′=0.4132 R′=0.4766 G′=0.4020 B′=0.3312");
  HDRSHOT_CHECK(row(hover[2]) == "Y=40.6484 R=72.3701 G=31.1159 B=14.7552");
  HDRSHOT_CHECK(row(hover[3]) == "I=0.4208 T=-0.0422 P=0.0829");
  HDRSHOT_CHECK(row(hover[4]) == "I=0.4208 Ct=-0.0845 Cp=0.0829");
  HDRSHOT_CHECK(hover[5].heading() == "TP" && row(hover[5]) == "Hue=116.3436° Chroma=0.0951");
  const auto fixed = analyzer_reading_groups(r, fields, Space::display_p3_pq, Mode::fixed);
  HDRSHOT_CHECK(fixed.size() == 6);
  for (std::size_t i : {0u, 1u, 3u, 4u}) HDRSHOT_CHECK(row(fixed[i]) == row(hover[i]));
  HDRSHOT_CHECK(row(fixed[2]) == "Y=40.65 R=72.37 G=31.12 B=14.76");
  HDRSHOT_CHECK(row(fixed[5]) == "Hue=116.3° Chroma=0.0951");
  const auto text = analyzer_reading_rows(fixed);
  HDRSHOT_CHECK(text == analyzer_reading_rows(r, fields, Space::display_p3_pq, true));
  HDRSHOT_CHECK(text.contains("Y · nit   40.65") && text.contains("Y′   0.4132"));
  HDRSHOT_CHECK(text.contains("Hue / Chroma · TP   116.3° / 0.0951"));
  HDRSHOT_CHECK(analyzer_reading_rows(hover).contains("Hue / Chroma · TP   116.3436° / 0.0951"));
  r.perceptual = {41.19779, -0.00017, 0.00123};
  r.hue_degrees.reset();
  r.chroma = 0;
  const auto lab = analyzer_reading_groups(r, fields, Space::display_p3_sdr);
  const auto card = analyzer_reading_groups(r, fields, Space::display_p3_sdr, Mode::fixed);
  HDRSHOT_CHECK(lab.size() == 5 && card.size() == 5);
  HDRSHOT_CHECK(lab[3].heading() == "Lab · D65" && row(lab[3]) == "L*=41.1978 a*=-0.0002 b*=0.0012");
  HDRSHOT_CHECK(row(card[3]) == "L*=41.20 a*=0.00 b*=0.00");
  HDRSHOT_CHECK(card[4].heading() == "a*b*" && row(card[4]) == "Hue=— Chroma=0.0000");
  r.hue_degrees = std::numeric_limits<double>::quiet_NaN();
  HDRSHOT_CHECK(row(analyzer_reading_groups(r, fields, Space::display_p3_sdr).back()) ==
                "Hue=-- Chroma=0.0000");
}

void magnifier_all_thirteen_groups_preserve_individual_four_place_values() {
  using namespace hdrshot;
  HDRSHOT_CHECK(reading_number(-0.) == "0.0000");
  HDRSHOT_CHECK(reading_number(-0.001, 1) == "0.0");
  HDRSHOT_CHECK(reading_number(1., 4, false) == "--");
  HDRSHOT_CHECK(reading_number(std::numeric_limits<double>::infinity()) == "--");
  HDRSHOT_CHECK(reading_number(1234567.) == "1234567.0000");
  HDRSHOT_CHECK(reading_number(12345678.) == "1.2346e+07");
  const QStringList expected_headings{
      "线性 P3 · EDR", "Y′R′G′B′ / P3-sRGB（SDR）", "Y′R′G′B′ / sRGB-sRGB（SDR）",
      "Y′R′G′B′ / P3-PQ", "Y′R′G′B′ / BT.2020-PQ", "线性 YRGB / nit · P3",
      "线性 YRGB / nit · sRGB", "线性 YRGB / nit · BT.2020", "L*a*b* · D65（SDR）",
      "ITP", "ICtCp", "Hue / Chroma · a*b*（SDR）", "Hue / Chroma · TP"};
  MagnifierReadings fields;
  fields.selected.fill(true);
  MagnifierReadout r;
  r.valid = r.sdr = r.itp_valid = true;
  r.source = {1.09, -0.002563, -0.00001};
  r.srgb_y = 0.123459;
  r.srgb_sdr_y = 0.23456;
  r.pq_y = 0.34567;
  r.bt2020_pq_y = 0.45678;
  r.y_nits = 40.64839;
  r.srgb_y_nits = 40.64849;
  r.bt2020_y_nits = 40.64859;
  r.nits = {10000., -2249.40178, 1234567.};
  r.lab = {41.19779, 12.43966, -0.00002};
  r.itp = {0.42078, -0.042239, 0.08286};
  r.lab_hue = 116.343576;
  r.lab_chroma = 0.095071;
  QStringList headings;
  std::vector<QStringList> groups;
  for (const auto& scalar : magnifier_scalar_rows(r, fields)) {
    if (scalar.heading) {
      headings << scalar.name;
      groups.emplace_back();
    } else {
      HDRSHOT_CHECK(!groups.empty());
      groups.back() << scalar.name + "=" + scalar.value;
    }
  }
  HDRSHOT_CHECK(headings == expected_headings);
  HDRSHOT_CHECK(groups[0].join(" ") == "R=1.0900 G=-0.0026 B=0.0000");
  const QStringList lumas{"0.1235", "0.2346", "0.3457", "0.4568"};
  for (std::size_t i = 1; i <= 4; ++i)
    HDRSHOT_CHECK(groups[i].join(" ") == "Y′=" + lumas[qsizetype(i - 1)] +
                  " R′=0.0000 G′=0.0000 B′=0.0000");
  HDRSHOT_CHECK(groups[5].join(" ") == "Y=40.6484 R=10000.0000 G=-2249.4018 B=1234567.0000");
  HDRSHOT_CHECK(groups[6].join(" ") == "Y=40.6485 R=0.0000 G=0.0000 B=0.0000");
  HDRSHOT_CHECK(groups[7].join(" ") == "Y=40.6486 R=0.0000 G=0.0000 B=0.0000");
  HDRSHOT_CHECK(groups[8].join(" ") == "L*=41.1978 a*=12.4397 b*=0.0000");
  HDRSHOT_CHECK(groups[9].join(" ") == "I=0.4208 T=-0.0422 P=0.0829");
  HDRSHOT_CHECK(groups[10].join(" ") == "I=0.4208 Ct=-0.0845 Cp=0.0829");
  HDRSHOT_CHECK(groups[11].join(" ") == "Hue a*b* · °=116.3436 Chroma a*b*=0.0951");
  HDRSHOT_CHECK(groups[12].join(" ") == "Hue TP · °=— Chroma TP=0.0000");
  for (const auto& scalar : magnifier_scalar_rows({}, fields))
    HDRSHOT_CHECK(scalar.heading || scalar.value == "--");
}

void verify_saved_readings(QCoreApplication& app, const QString& path, bool english) {
  using namespace hdrshot;
  QtSettingsStorePort store(path.toStdString(), "Ctrl+Shift+2", "/Pictures");
  const auto loaded = store.load();
  const auto expected = english ? UiLanguage::english : UiLanguage::simplified_chinese;
  HDRSHOT_CHECK(loaded && loaded.value().ui_language == expected);
  QtUiLanguageRuntime language;
  const auto init = language.initialize(app, loaded.value().ui_language, {});
  HDRSHOT_CHECK(init && init.value().active_language == expected && !init.value().catalog_error);
  const auto& d = loaded.value().analysis_defaults;
  const QString edr = english ? "Linear P3 · EDR" : "线性 P3 · EDR";
  HDRSHOT_CHECK(magnifier_reading_names().front() == edr && analyzer_reading_names().front() == edr);
  const auto rows = magnifier_scalar_rows({}, d.magnifier);
  HDRSHOT_CHECK(rows.size() == 9 && rows[0].name == edr && rows[4].name ==
                (english ? "Linear YRGB / nit · BT.2020" : "线性 YRGB / nit · BT.2020"));
  analysis::Readout sample;
  sample.valid_count = 1;
  sample.source_rgb_edr = {1.12, -0.002563, -0.00001};
  const auto groups = analyzer_reading_groups(sample, d.analyzer, analysis::WorkingSpace::srgb_sdr,
                                              AnalyzerReadingMode::fixed);
  HDRSHOT_CHECK(groups.size() == 3 && groups.front().heading() == edr);
  HDRSHOT_CHECK(groups.front().title + " " + groups.front().unit == edr);
  HDRSHOT_CHECK(groups[1].heading() == (english ? "Working · sRGB" : "工作 · sRGB"));
  HDRSHOT_CHECK(groups[2].heading() == (english ? "Linear · nit" : "线性 · nit"));
  HDRSHOT_CHECK(analyzer_reading_rows(groups).first() == edr + "   1.1200 / -0.0026 / 0.0000");
}

void saved_readings_keep_ids_and_order_across_language_restarts() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  QtSettingsStorePort store(path.toStdString(), "Ctrl+Shift+2", "/Pictures");
  SettingsPatch patch;
  auto& d = patch.analysis_defaults.emplace();
  d.magnifier.selected.fill(false);
  d.magnifier.selected[0] = d.magnifier.selected[12] = true;
  d.analyzer.selected = {true, true, true, false, false, false, false};
  HDRSHOT_CHECK(store.save(patch).has_value());
  for (const bool english : {false, true}) {
    const auto target = english ? UiLanguage::english : UiLanguage::simplified_chinese;
    HDRSHOT_CHECK(SettingsWorkflow::change_ui_language(target, store).has_value());
    const QStringList args{"--verify-readings", path, english ? "en" : "zh-CN"};
    HDRSHOT_CHECK(QProcess::execute(QCoreApplication::applicationFilePath(), args) == 0);
    const auto after = store.load();
    HDRSHOT_CHECK(after && after.value().analysis_defaults == d);
  }
}

void magnifier_storage_ids_and_menu_order_are_compatible() {
  using namespace hdrshot;
  constexpr std::array<std::size_t, 13> storage_ids{0, 1, 9, 2, 10, 3, 11, 12, 4, 5, 6, 7, 8};
  HDRSHOT_CHECK(magnifier_reading_order == storage_ids);
  HDRSHOT_CHECK(magnifier_reading_names().size() == 13);
  for (int old_id = 0; old_id < 9; ++old_id) {
    QJsonArray flags;
    for (int i = 0; i < 9; ++i) flags.append(i == old_id);
    const auto json = QString::fromUtf8(QJsonDocument(QJsonObject{
        {"version", 2}, {"white", 100}, {"magnifier", flags}}).toJson());
    const auto old = analysis_defaults_from_json(json);
    HDRSHOT_CHECK(old.reference_white_nits == 100);
    for (int i = 0; i < 13; ++i)
      HDRSHOT_CHECK(old.magnifier.selected[i] == (i == old_id));
    const auto migrated = analysis_defaults_from_json(analysis_defaults_json(old));
    HDRSHOT_CHECK(migrated == old);
  }
  for (std::size_t id = 0; id < MagnifierReadings::count; ++id) {
    AnalysisDefaults chosen;
    chosen.magnifier.selected.fill(false);
    chosen.magnifier.selected[id] = true;
    HDRSHOT_CHECK(analysis_defaults_from_json(analysis_defaults_json(chosen)) == chosen);
    const auto menu = magnifier_menu_selection(chosen.magnifier);
    HDRSHOT_CHECK(std::count(menu.begin(), menu.end(), true) == 1);
    HDRSHOT_CHECK(magnifier_readings_from_menu(menu) == chosen.magnifier);
    for (std::size_t i = 0; i < menu.size(); ++i)
      HDRSHOT_CHECK(menu[i] == (magnifier_reading_order[i] == id));
  }
  const auto defaults = magnifier_menu_selection(MagnifierReadings{});
  HDRSHOT_CHECK(defaults[0] && defaults[5]);
  HDRSHOT_CHECK(std::count(defaults.begin(), defaults.end(), true) == 2);
  for (std::size_t menu : {2u, 4u, 6u, 7u}) {
    MagnifierReadings only;
    only.selected.fill(false);
    only.selected[magnifier_reading_order[menu]] = true;
    const auto rows = magnifier_scalar_rows(magnifier_readout({.3, .4, .2}, 203, false), only);
    HDRSHOT_CHECK(rows.size() == 5 && rows[0].heading);
    HDRSHOT_CHECK(rows[0].name == magnifier_reading_names()[int(menu)]);
    HDRSHOT_CHECK(rows[1].name == (menu < 5 ? "Y′" : "Y"));
    HDRSHOT_CHECK(rows[2].name == (menu < 5 ? "R′" : "R"));
    for (std::size_t i = 1; i < rows.size(); ++i)
      HDRSHOT_CHECK(!rows[i].heading && rows[i].value != "--");
  }
}

void analysis_defaults_roundtrip_migration_and_local_isolation() {
  QTemporaryDir directory;
  const auto path=directory.filePath("settings.ini");
  {
    QSettings old(path,QSettings::IniFormat);
    old.setValue("schemaVersion",5);
    old.setValue("globalCaptureHotkey","Command+Option+9");
    old.setValue("detailedLogging",true);
    old.setValue("analyzerPreferences",R"({"version":1,"white":100,"blur":4,"sampleSize":31,"readings":[true,false,false,true,true],"vectorGain":2.5})");
    old.sync();
  }
  hdrshot::QtSettingsStorePort store(path.toStdString(),"Command+Shift+2","/Pictures");
  const auto first=store.load(); HDRSHOT_CHECK(first.has_value());
  const auto migrated=first.value().analysis_defaults;
  HDRSHOT_CHECK(migrated==hdrshot::AnalysisDefaults{});
  auto chosen=migrated;
  chosen.magnifier_enabled=false; chosen.magnifier_zoom=16;
  chosen.hdr_space=hdrshot::analysis::WorkingSpace::bt2020_pq;
  chosen.sdr_space=hdrshot::analysis::WorkingSpace::srgb_sdr;
  chosen.analyzer.selected={true,true,false,true,true,true,true};
  chosen.magnifier.selected.fill(true);
  hdrshot::SettingsPatch patch;patch.analysis_defaults=chosen;
  HDRSHOT_CHECK(store.save(patch).has_value());
  hdrshot::QtSettingsStorePort reopened(path.toStdString(),"ignored","ignored");
  HDRSHOT_CHECK(reopened.load().value().analysis_defaults==chosen);
  hdrshot::SettingsPatch local;
  local.analyzer_preferences_json=R"({"version":1,"white":203,"blur":0,"sampleSize":1,"readings":[false,false,true,false,false],"vectorGain":1.5})";
  HDRSHOT_CHECK(reopened.save(local).has_value());
  const auto after=reopened.load().value();
  HDRSHOT_CHECK(after.analysis_defaults==chosen);
  HDRSHOT_CHECK(after.global_capture_hotkey=="Command+Option+9" && after.detailed_logging);
  HDRSHOT_CHECK(after.analyzer_preferences_json==*local.analyzer_preferences_json);
  const auto before=after;
  chosen.sample_side=2; patch.analysis_defaults=chosen;
  patch.detailed_logging=false;
  HDRSHOT_CHECK(!reopened.save(patch));
  HDRSHOT_CHECK(reopened.load().value()==before); // all fields roll back
}

void analysis_corrupt_values_recover_without_legacy_reentry() {
  QTemporaryDir directory;
  const auto path=directory.filePath("settings.ini");
  QSettings raw(path,QSettings::IniFormat);
  raw.setValue("analyzerPreferences",R"({"version":1,"white":100,"blur":4,"sampleSize":31})");
  raw.setValue("analysisDefaults",R"({"version":1,"white":80,"blur":3,"sampleSize":2,"zoom":0,"hdrSpace":0,"sdrSpace":3})");
  raw.sync();
  hdrshot::QtSettingsStorePort store(path.toStdString(),"Command+Shift+2","/Pictures");
  HDRSHOT_CHECK(store.load().has_value());
  HDRSHOT_CHECK(store.load().value().analysis_defaults==hdrshot::AnalysisDefaults{});
  raw.setValue("analysisDefaults","{broken"); raw.sync();
  HDRSHOT_CHECK(store.load().value().analysis_defaults==hdrshot::AnalysisDefaults{});
}

bool raw_range_matches(const QSettings& raw, const QString& expected) {
  return expected.isNull() ? !raw.contains("recording/range")
      : raw.contains("recording/range") && raw.value("recording/range").toString() == expected;
}

void failed_recording_range_write_cannot_leak_into_gamut_save() {
  using namespace hdrshot;
  for (const auto& [prior, revision] : {std::pair{QString{}, 0}, std::pair{QString{}, 42},
           std::pair{QStringLiteral("SDR"), 42}, std::pair{QStringLiteral("hdr"), 42}}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    const auto path = directory.filePath("settings.ini");
    {
      QSettings raw(path, QSettings::IniFormat);
      raw.setValue("unrelatedKey", "original");
      if (!prior.isNull()) raw.setValue("recording/range", prior);
      if (revision) raw.setValue("revision", revision);
      raw.sync();
      HDRSHOT_CHECK(raw.status() == QSettings::NoError);
    }
    const auto before = ini_bytes(path);
    QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
    const auto initial = store.load().value();
    HDRSHOT_CHECK(initial.recording_sdr_gamut == RecordingSdrGamut::bt709);
    HDRSHOT_CHECK((prior == "hdr" ? initial.recording_range == RecordingRange::hdr : !initial.recording_range));
    SettingsPatch range;
    range.recording_range = RecordingRange::sdr;
    {
      const ScopedIniWriteBlock blocked(path, directory.path());
      const auto failed = store.save(range);
      HDRSHOT_CHECK(!failed && failed.error().code == ErrorCode::permission_denied);
      HDRSHOT_CHECK(failed.error().safe_context.at("qtStatus") == std::to_string(QSettings::AccessError));
      HDRSHOT_CHECK(ini_bytes(path) == before);
      const QSettings second(path, QSettings::IniFormat);
      HDRSHOT_CHECK(raw_range_matches(second, prior));
      HDRSHOT_CHECK(second.contains("revision") == (revision != 0));
      HDRSHOT_CHECK(second.value("revision").toInt() == revision);
    }
    const auto independent_read = [&](const QString& expected, int expected_revision) {
      const QStringList args{"--verify-range", path, expected.isNull() ? QStringLiteral("<absent>") : expected,
                             QString::number(expected_revision)};
      HDRSHOT_CHECK(QProcess::execute(QCoreApplication::applicationFilePath(), args) == 0);
    };
    SettingsPatch gamut;
    gamut.recording_sdr_gamut = RecordingSdrGamut::display_p3;
    HDRSHOT_CHECK(store.save(gamut).value().revision == static_cast<std::uint64_t>(revision + 1));
    independent_read(prior, revision + 1);
    HDRSHOT_CHECK(store.save(range).value().revision == static_cast<std::uint64_t>(revision + 2));
    independent_read(QStringLiteral("sdr"), revision + 2);
  }
}

void recording_settings_roundtrip_and_independent_recovery() {
  using namespace hdrshot;
  QTemporaryDir directory;
  const auto path = directory.filePath("settings.ini");
  QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
  auto initial = store.load();
  HDRSHOT_CHECK(initial && !initial.value().recording_hotkey);
  HDRSHOT_CHECK(initial.value().recording_chroma == RecordingChromaPreference::fixed_420);
  HDRSHOT_CHECK(initial.value().recording_frame_rate == RecordingFrameRate::fps_30);
  HDRSHOT_CHECK(initial.value().recording_quality == RecordingQuality::medium);
  HDRSHOT_CHECK(initial.value().recording_sdr_gamut == RecordingSdrGamut::bt709);
  HDRSHOT_CHECK(!initial.value().recording_range);
  SettingsPatch patch;
  patch.recording_hotkey = "Command+Shift+3";
  patch.recording_chroma = RecordingChromaPreference::prefer_444;
  patch.recording_frame_rate = RecordingFrameRate::fps_120;
  patch.recording_quality = RecordingQuality::high;
  patch.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  HDRSHOT_CHECK(store.save(patch).has_value());
  QtSettingsStorePort reopened(path.toStdString(), "unused", "/Pictures");
  const auto saved = reopened.load();
  HDRSHOT_CHECK(saved && saved.value().recording_hotkey == patch.recording_hotkey);
  HDRSHOT_CHECK(saved.value().recording_chroma == *patch.recording_chroma);
  HDRSHOT_CHECK(saved.value().recording_frame_rate == *patch.recording_frame_rate);
  HDRSHOT_CHECK(saved.value().recording_quality == *patch.recording_quality);
  HDRSHOT_CHECK(saved.value().recording_sdr_gamut == *patch.recording_sdr_gamut);
  HDRSHOT_CHECK(!saved.value().recording_range);
  {
    QSettings raw(path, QSettings::IniFormat);
    HDRSHOT_CHECK(!raw.contains("recording/range"));
    HDRSHOT_CHECK(raw.value("recording/sdrGamut").toString() == "display_p3");
    auto revision = saved.value().revision;
    for (auto range : {RecordingRange::sdr, RecordingRange::hdr}) {
      SettingsPatch mode;
      mode.recording_range = range;
      HDRSHOT_CHECK(store.save(mode).value().revision == ++revision);
      const auto read = QtSettingsStorePort(path.toStdString(), "unused", "/Pictures").load();
      HDRSHOT_CHECK(read && read.value().recording_range == range && read.value().revision == revision);
      HDRSHOT_CHECK(read.value().recording_sdr_gamut == RecordingSdrGamut::display_p3);
      raw.sync();
      HDRSHOT_CHECK(raw_range_matches(raw, range == RecordingRange::hdr ? "hdr" : "sdr"));
      HDRSHOT_CHECK(raw.value("recording/sdrGamut").toString() == "display_p3");
      HDRSHOT_CHECK(raw.value("schemaVersion").toUInt() == 5);
    }
    SettingsPatch gamut;
    gamut.recording_sdr_gamut = RecordingSdrGamut::bt709;
    HDRSHOT_CHECK(store.save(gamut).value().revision == ++revision);
    const auto read = reopened.load();
    HDRSHOT_CHECK(read && read.value().recording_sdr_gamut == RecordingSdrGamut::bt709);
    HDRSHOT_CHECK(read.value().recording_range == RecordingRange::hdr);
    raw.sync();
    HDRSHOT_CHECK(raw_range_matches(raw, "hdr") && raw.value("recording/sdrGamut") == "bt709");
    raw.remove("recording/sdrGamut");
    raw.sync();
    const auto legacy = reopened.load();
    HDRSHOT_CHECK(legacy && legacy.value().recording_sdr_gamut == RecordingSdrGamut::bt709);
    HDRSHOT_CHECK(legacy.value().recording_range == RecordingRange::hdr && !raw.contains("recording/sdrGamut"));
    SettingsPatch invalid;
    invalid.recording_range = static_cast<RecordingRange>(-1);
    invalid.recording_sdr_gamut = RecordingSdrGamut::display_p3;
    const auto bytes = ini_bytes(path);
    HDRSHOT_CHECK(!store.save(invalid) && ini_bytes(path) == bytes);
  }
  {
    QSettings raw(path, QSettings::IniFormat);
    raw.remove("recording/hotkey");
    raw.setValue("recording/panelHotkey", " ");
    raw.setValue("recording/toggleHotkey", "Command+Shift+4");
    raw.setValue("recording/chroma", "bad");
    raw.setValue("recording/frameRate", "bad");
    raw.setValue("recording/quality", "bad");
    raw.setValue("recording/sdrGamut", "bad");
    raw.setValue("unrelatedKey", "original");
    raw.sync();
  }
  const auto broken = reopened.load();
  HDRSHOT_CHECK(broken && !broken.value().recording_hotkey && !broken.value().legacy_recording_panel_hotkey);
  HDRSHOT_CHECK(broken.value().legacy_recording_toggle_hotkey == "Command+Shift+4");
  HDRSHOT_CHECK(broken.value().recording_chroma == RecordingChromaPreference::fixed_420);
  HDRSHOT_CHECK(broken.value().recording_frame_rate == RecordingFrameRate::fps_30);
  HDRSHOT_CHECK(broken.value().recording_quality == RecordingQuality::medium);
  HDRSHOT_CHECK(broken.value().recording_sdr_gamut == RecordingSdrGamut::bt709);
  SettingsPatch quality; quality.recording_quality = RecordingQuality::low;
  HDRSHOT_CHECK(reopened.save(quality).has_value());
  QSettings raw(path, QSettings::IniFormat);
  HDRSHOT_CHECK(raw.value("recording/chroma").toString() == "bad");
  HDRSHOT_CHECK(raw.value("recording/frameRate").toString() == "bad");
  HDRSHOT_CHECK(raw.value("recording/sdrGamut").toString() == "bad");
  HDRSHOT_CHECK(raw.value("recording/quality").toString() == "low");
  HDRSHOT_CHECK(raw.value("unrelatedKey").toString() == "original");
  SettingsPatch invalid; invalid.recording_frame_rate = static_cast<RecordingFrameRate>(45);
  invalid.detailed_logging = true;
  HDRSHOT_CHECK(!reopened.save(invalid));
  HDRSHOT_CHECK(!reopened.load().value().detailed_logging);
  SettingsPatch mixed; mixed.ui_language = UiLanguage::english; mixed.recording_quality = RecordingQuality::low;
  HDRSHOT_CHECK(!reopened.save(mixed));
  HDRSHOT_CHECK(reopened.save(patch).has_value());
  raw.sync();
  HDRSHOT_CHECK(raw.value("recording/hotkey").toString() == "Command+Shift+3");
  HDRSHOT_CHECK(!raw.contains("recording/panelHotkey") && !raw.contains("recording/toggleHotkey"));
}

void cast_preferences_are_independent_and_recover_per_field() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("settings.ini");
  QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
  const auto initial = store.load().value();
  HDRSHOT_CHECK(initial.cast_preference == CastPreference::smooth);
  HDRSHOT_CHECK(initial.cast_frame_rate == CastFrameRate::fps_30);
  SettingsPatch recording;
  recording.recording_chroma = RecordingChromaPreference::prefer_444;
  recording.recording_frame_rate = RecordingFrameRate::fps_120;
  recording.recording_quality = RecordingQuality::high;
  recording.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  HDRSHOT_CHECK(store.save(recording).has_value());
  QSettings raw(path, QSettings::IniFormat);
  HDRSHOT_CHECK(raw.value("schemaVersion").toInt() == 5);
  HDRSHOT_CHECK(!raw.contains("cast/preference") && !raw.contains("cast/frameRate"));
  auto expected = store.load().value();
  HDRSHOT_CHECK(expected.cast_preference == CastPreference::smooth);
  HDRSHOT_CHECK(expected.cast_frame_rate == CastFrameRate::fps_30);
  const auto verify = [&](const SettingsPatch& patch) {
    const auto saved = store.save(patch);
    ++expected.revision;
    HDRSHOT_CHECK(saved && saved.value().revision == expected.revision);
    QtSettingsStorePort reopened(path.toStdString(), "ignored", "ignored");
    HDRSHOT_CHECK(reopened.load().value() == expected);
    raw.sync();
    HDRSHOT_CHECK(raw.value("cast/preference") ==
        (expected.cast_preference == CastPreference::quality ? "quality" : "smooth"));
    HDRSHOT_CHECK(raw.value("cast/frameRate").toInt() == static_cast<int>(expected.cast_frame_rate));
  };
  SettingsPatch mixed;
  mixed.cast_preference = expected.cast_preference = CastPreference::quality;
  mixed.cast_frame_rate = expected.cast_frame_rate = CastFrameRate::fps_60;
  mixed.recording_range = expected.recording_range = RecordingRange::hdr;
  verify(mixed);
  for (const auto preference : {CastPreference::smooth, CastPreference::quality}) {
    SettingsPatch priority;
    priority.cast_preference = expected.cast_preference = preference;
    verify(priority);
    for (const auto fps : {CastFrameRate::fps_30, CastFrameRate::fps_60}) {
      SettingsPatch limit;
      limit.cast_frame_rate = expected.cast_frame_rate = fps;
      verify(limit);
    }
  }
  SettingsPatch movie;
  movie.recording_quality = expected.recording_quality = RecordingQuality::low;
  movie.recording_frame_rate = expected.recording_frame_rate = RecordingFrameRate::fps_30;
  verify(movie);
  SettingsPatch language;
  language.ui_language = expected.ui_language = UiLanguage::english;
  verify(language);
  for (bool invalid_fps : {false, true}) {
    SettingsPatch invalid;
    invalid.recording_range = RecordingRange::sdr;
    invalid.cast_frame_rate = invalid_fps ? static_cast<CastFrameRate>(120) : CastFrameRate::fps_30;
    invalid.cast_preference = invalid_fps ? CastPreference::smooth : static_cast<CastPreference>(-1);
    const auto before = ini_bytes(path);
    const auto saved = store.save(invalid);
    HDRSHOT_CHECK(!saved && saved.error().code == ErrorCode::invalid_input);
    HDRSHOT_CHECK(ini_bytes(path) == before && store.load().value() == expected);
  }
  raw.setValue("cast/preference", "bad");
  raw.sync();
  expected.cast_preference = CastPreference::smooth;
  HDRSHOT_CHECK(store.load().value() == expected);
  raw.setValue("cast/preference", "quality");
  expected.cast_preference = CastPreference::quality;
  expected.cast_frame_rate = CastFrameRate::fps_30;
  for (auto bad : {"120", "60.0", "60fps", "", "-1"}) {
    raw.setValue("cast/frameRate", bad);
    raw.sync();
    HDRSHOT_CHECK(store.load().value() == expected);
  }
  mixed.recording_quality = expected.recording_quality = RecordingQuality::medium;
  mixed.cast_frame_rate = expected.cast_frame_rate = CastFrameRate::fps_60;
  verify(mixed);
}

void shared_reference_white_uses_only_the_original_screenshot_key() {
  using namespace hdrshot;
  constexpr auto low = PqDiffuseWhite::nits_100;
  constexpr auto standard = PqDiffuseWhite::nits_203;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  for (unsigned schema = 1; schema <= 5; ++schema) {
    const auto path = directory.filePath(QString::number(schema) + ".ini");
    QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
    QSettings raw(path, QSettings::IniFormat);
    raw.setValue("schemaVersion", schema);
    raw.setValue("revision", 41);
    raw.setValue("unrelatedKey", "original");
    if (schema > 1) raw.setValue("pqDiffuseWhiteNits", schema == 3 ? 203 : 100);
    raw.setValue("cast/hdrReferenceWhiteNits", schema == 1 ? 100 : 203);
    raw.setValue("recording/hdrReferenceWhiteNits", "bad");
    raw.setValue("windowsScRgbGain", 0.25);
    raw.sync();
    HDRSHOT_CHECK(raw.status() == QSettings::NoError);
    const auto before = ini_bytes(path);
    auto expected = store.load().value();
    HDRSHOT_CHECK(expected.schema_version == 5 && expected.revision == 41);
    HDRSHOT_CHECK(expected.pq_diffuse_white == (schema == 1 || schema == 3 ? standard : low));
#ifdef Q_OS_WIN
    HDRSHOT_CHECK(expected.windows_scrgb_gain == 0.25 && expected.windows_capture_gain_enabled);
    HDRSHOT_CHECK(!expected.windows_capture_bypass_sdr_white_enabled);
#endif
    HDRSHOT_CHECK(ini_bytes(path) == before);
    SettingsPatch video;
    video.recording_range = expected.recording_range = RecordingRange::hdr;
    video.cast_frame_rate = expected.cast_frame_rate = CastFrameRate::fps_60;
    HDRSHOT_CHECK(store.save(video).value().revision == ++expected.revision);
    raw.sync();
    HDRSHOT_CHECK(raw.value("schemaVersion").toUInt() == schema);
    HDRSHOT_CHECK(raw.contains("pqDiffuseWhiteNits") == (schema > 1));
    HDRSHOT_CHECK(!raw.contains("windowsCaptureCompatibilityVersion"));
    HDRSHOT_CHECK(store.load().value() == expected);

    for (const auto white : {low, low, standard, standard}) {
      const auto saved = SettingsWorkflow::change_pq_diffuse_white(white, store);
      expected.pq_diffuse_white = white;
      ++expected.revision;
      HDRSHOT_CHECK(saved && saved.value().settings_revision == expected.revision);
      QtSettingsStorePort reopened(path.toStdString(), "unused", "/unused");
      HDRSHOT_CHECK(reopened.load().value() == expected);
      raw.sync();
      HDRSHOT_CHECK(raw.value("schemaVersion").toUInt() == 5);
      HDRSHOT_CHECK(raw.value("pqDiffuseWhiteNits").toInt() == static_cast<int>(white));
      HDRSHOT_CHECK(raw.value("cast/hdrReferenceWhiteNits").toInt() == (schema == 1 ? 100 : 203));
      HDRSHOT_CHECK(raw.value("recording/hdrReferenceWhiteNits") == "bad");
      HDRSHOT_CHECK(raw.value("unrelatedKey") == "original");
      if (schema == 5) {
        const QStringList args{"--verify-white", path, QString::number(static_cast<int>(white)),
                               QString::number(expected.revision)};
        HDRSHOT_CHECK(QProcess::execute(QCoreApplication::applicationFilePath(), args) == 0);
      }
    }
  }
}

void shared_reference_white_rejects_corruption_and_invalid_patches_atomically() {
  using namespace hdrshot;
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto path = directory.filePath("white.ini");
  QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
  QSettings raw(path, QSettings::IniFormat);
  raw.setValue("pqDiffuseWhiteNits", 100);
  raw.setValue("recording/hdrReferenceWhiteNits", 203);
  raw.setValue("cast/hdrReferenceWhiteNits", "bad");
  raw.sync();
  const auto expected = store.load().value();
  HDRSHOT_CHECK(expected.pq_diffuse_white == PqDiffuseWhite::nits_100);
  const auto before = ini_bytes(path);
  SettingsPatch mixed;
  mixed.cast_preference = CastPreference::quality;
  mixed.recording_quality = RecordingQuality::high;
  for (const int bad : {0, 101, 65535}) {
    mixed.pq_diffuse_white = static_cast<PqDiffuseWhite>(bad);
    const auto saved = store.save(mixed);
    HDRSHOT_CHECK(!saved && saved.error().code == ErrorCode::invalid_input);
    HDRSHOT_CHECK(saved.error().safe_context.at("field") == "pqDiffuseWhiteNits");
    HDRSHOT_CHECK(ini_bytes(path) == before && store.load().value() == expected);
  }
  const auto fresh_path = directory.filePath("new/settings.ini");
  QtSettingsStorePort fresh(fresh_path.toStdString(), "Command+Shift+2", "/Pictures");
  mixed.pq_diffuse_white = static_cast<PqDiffuseWhite>(0);
  const auto invalid = fresh.save(mixed);
  HDRSHOT_CHECK(!invalid && invalid.error().code == ErrorCode::invalid_input);
  HDRSHOT_CHECK(!QFileInfo::exists(directory.filePath("new")));
  mixed.pq_diffuse_white = PqDiffuseWhite::nits_100;
  HDRSHOT_CHECK(fresh.save(mixed).value().revision == 1);
  const auto first = fresh.load().value();
  HDRSHOT_CHECK(first.pq_diffuse_white == PqDiffuseWhite::nits_100);
  HDRSHOT_CHECK(first.cast_preference == CastPreference::quality);
  HDRSHOT_CHECK(first.recording_quality == RecordingQuality::high);
  const QSettings created(fresh_path, QSettings::IniFormat);
  HDRSHOT_CHECK(!created.contains("cast/hdrReferenceWhiteNits"));
  HDRSHOT_CHECK(!created.contains("recording/hdrReferenceWhiteNits"));
  mixed.pq_diffuse_white = PqDiffuseWhite::nits_203;
  for (const auto bad : {"", "101", "100.0", "100nit", "-1", "65636", "4294967396"}) {
    raw.setValue("pqDiffuseWhiteNits", bad);
    raw.sync();
    const auto corrupt = ini_bytes(path);
    const auto read = store.load();
    HDRSHOT_CHECK(!read && read.error().code == ErrorCode::settings_corrupt);
    HDRSHOT_CHECK(read.error().safe_context.at("field") == "pqDiffuseWhiteNits");
    const auto saved = store.save(mixed);
    HDRSHOT_CHECK(!saved && saved.error().code == ErrorCode::settings_corrupt);
    HDRSHOT_CHECK(ini_bytes(path) == corrupt);
  }
}

void failed_cast_writes_do_not_leak_into_recording_or_later_saves() {
  using namespace hdrshot;
  SettingsPatch priority, limit, white, mixed;
  priority.cast_preference = CastPreference::quality;
  limit.cast_frame_rate = CastFrameRate::fps_60;
  white.pq_diffuse_white = PqDiffuseWhite::nits_100;
  mixed = white;
  mixed.cast_preference = priority.cast_preference;
  mixed.cast_frame_rate = limit.cast_frame_rate;
  mixed.recording_range = RecordingRange::sdr;
  mixed.recording_quality = RecordingQuality::low;
  for (const auto& patch : {priority, limit, white, mixed}) {
    for (bool existing : {false, true}) {
      QTemporaryDir directory;
      HDRSHOT_CHECK(directory.isValid());
      const auto path = directory.filePath("settings.ini");
      {
        QSettings raw(path, QSettings::IniFormat);
        raw.setValue("unrelatedKey", "original");
        if (existing) {
          raw.setValue("cast/preference", "old-value");
          raw.setValue("cast/frameRate", 30);
          raw.setValue("recording/range", "hdr");
          raw.setValue("pqDiffuseWhiteNits", 203);
          raw.setValue("cast/hdrReferenceWhiteNits", 203);
          raw.setValue("recording/hdrReferenceWhiteNits", 203);
          raw.setValue("revision", 41);
        }
        raw.sync();
        HDRSHOT_CHECK(raw.status() == QSettings::NoError);
      }
      QtSettingsStorePort store(path.toStdString(), "Command+Shift+2", "/Pictures");
      const auto before = store.load().value();
      const auto bytes = ini_bytes(path);
      {
        const ScopedIniWriteBlock blocked(path, directory.path());
        const auto failed = store.save(patch);
        HDRSHOT_CHECK(!failed && failed.error().code == ErrorCode::permission_denied);
        HDRSHOT_CHECK(failed.error().safe_context.at("qtStatus") == std::to_string(QSettings::AccessError));
        HDRSHOT_CHECK(ini_bytes(path) == bytes);
        const auto blocked_read = store.load();
        HDRSHOT_CHECK(blocked_read ? blocked_read.value() == before
                                   : blocked_read.error().code == ErrorCode::permission_denied);
        const QSettings second(path, QSettings::IniFormat);
        HDRSHOT_CHECK(second.contains("revision") == existing);
        HDRSHOT_CHECK(second.contains("cast/preference") == existing);
        HDRSHOT_CHECK(second.contains("cast/frameRate") == existing);
        HDRSHOT_CHECK(second.contains("pqDiffuseWhiteNits") == existing);
        HDRSHOT_CHECK(second.value("pqDiffuseWhiteNits", 203).toInt() == 203);
        HDRSHOT_CHECK(second.contains("cast/hdrReferenceWhiteNits") == existing);
        HDRSHOT_CHECK(second.contains("recording/hdrReferenceWhiteNits") == existing);
        HDRSHOT_CHECK(!second.contains("recording/quality"));
      }
      const auto recovered = store.load();
      HDRSHOT_CHECK(recovered && recovered.value() == before);
      SettingsPatch movie;
      movie.recording_frame_rate = RecordingFrameRate::fps_120;
      const auto saved = store.save(movie);
      HDRSHOT_CHECK(saved && saved.value().revision == before.revision + 1);
      const QStringList args{"--verify-cast-rollback", path, existing ? "existing" : "absent"};
      HDRSHOT_CHECK(QProcess::execute(QCoreApplication::applicationFilePath(), args) == 0);
      HDRSHOT_CHECK(store.save(limit).value().revision == before.revision + 2);
      HDRSHOT_CHECK(store.load().value().cast_frame_rate == CastFrameRate::fps_60);
    }
  }
}

void invalid_completion_action_fails_explicitly() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  const auto qpath = directory.filePath(QStringLiteral("settings.ini"));
  QSettings settings(qpath, QSettings::IniFormat);
  settings.setValue(QStringLiteral("schemaVersion"), 4);
  settings.setValue(
      QStringLiteral("enterCompletionAction"), QStringLiteral("delete_everything"));
  settings.sync();

  hdrshot::QtSettingsStorePort store(
      qpath.toStdString(), "Command+Shift+2", "/Pictures/SeriousShot");
  const auto loaded = store.load();
  HDRSHOT_CHECK(!loaded.has_value());
  HDRSHOT_CHECK(loaded.error().code == hdrshot::ErrorCode::settings_corrupt);
  HDRSHOT_CHECK(loaded.error().safe_context.at("field") == "enterCompletionAction");
}

}  // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  const auto args = app.arguments();
  if (args.size() == 4 && args[1] == "--verify-readings") {
    return hdrshot::test::run({{"readings from a saved language and selection",
        [&] { verify_saved_readings(app, args[2], args[3] == "en"); }}});
  }
  if (args.size() == 5 && args[1] == "--verify-white") {
    hdrshot::QtSettingsStorePort store(args[2].toStdString(), "unused", "/unused");
    const auto loaded = store.load();
    return loaded && static_cast<int>(loaded.value().pq_diffuse_white) == args[3].toInt() &&
        loaded.value().revision == args[4].toULongLong() ? 0 : 1;
  }
  if (args.size() == 4 && args[1] == "--verify-cast-rollback") {
    const QSettings raw(args[2], QSettings::IniFormat);
    const bool prior = args[3] == "existing";
    return raw.value("revision").toInt() == (prior ? 42 : 1) &&
        raw.value("pqDiffuseWhiteNits").toInt() == 203 &&
        (prior ? raw.value("cast/preference") == "old-value" &&
                     raw.value("cast/hdrReferenceWhiteNits").toInt() == 203 &&
                     raw.value("recording/hdrReferenceWhiteNits").toInt() == 203 &&
                     raw.value("cast/frameRate").toInt() == 30 && raw.value("recording/range") == "hdr"
               : !raw.contains("cast/preference") && !raw.contains("cast/frameRate") &&
                     !raw.contains("cast/hdrReferenceWhiteNits") && !raw.contains("recording/hdrReferenceWhiteNits") &&
                     !raw.contains("recording/range")) &&
        !raw.contains("recording/quality") && raw.value("recording/frameRate").toInt() == 120 &&
        raw.value("unrelatedKey") == "original" ? 0 : 1;
  }
  if (args.size() == 5 && args[1] == "--verify-range") {
    const QSettings raw(args[2], QSettings::IniFormat);
    const auto expected = args[3] == "<absent>" ? QString{} : args[3];
    return raw_range_matches(raw, expected) && raw.value("revision").toInt() == args[4].toInt() &&
        raw.value("recording/sdrGamut") == "display_p3" && raw.value("unrelatedKey") == "original" ? 0 : 1;
  }
  if (args.size() == 5 && args[1] == "--verify-ini") {
    const QSettings raw(args[2], QSettings::IniFormat);
    const auto expected = args[3] == "<absent>" ? QString{} : args[3];
    return raw_language_matches(raw, expected) && raw.value("revision").toInt() == args[4].toInt() &&
        raw.value("detailedLogging").toBool() && raw.value("unrelatedKey") == "original" ? 0 : 1;
  }
  hdrshot::QtUiLanguageRuntime language;
  const auto localized = language.initialize(app, hdrshot::UiLanguage::simplified_chinese,
      [] { return hdrshot::UiLanguage::english; });
  HDRSHOT_CHECK(localized && !localized.value().catalog_error);
  using hdrshot::test::TestCase;
  return hdrshot::test::run(std::vector<TestCase>{
      {"recording settings roundtrip and independent recovery", recording_settings_roundtrip_and_independent_recovery},
      {"cast preferences and frame rate are independent, including mixed patches", cast_preferences_are_independent_and_recover_per_field},
      {"shared HDR white keeps the original screenshot setting", shared_reference_white_uses_only_the_original_screenshot_key},
      {"invalid HDR white never commits a partial patch", shared_reference_white_rejects_corruption_and_invalid_patches_atomically},
      {"failed cast writes cannot leak into a later recording change", failed_cast_writes_do_not_leak_into_recording_or_later_saves},
      {"failed recording range and revision do not leak into a gamut save", failed_recording_range_write_cannot_leak_into_gamut_save},
      {"language preference is optional and changed only by a language patch", ui_language_is_optional_and_only_changes_on_a_language_patch},
      {"invalid and mixed language patches leave every key intact", ui_language_rejects_invalid_and_combined_patches_without_mutating},
      {"failed language and revision do not leak into a later save", failed_ui_language_write_cannot_leak_into_the_next_save},
      {"pinned defaults roundtrip and invalid patches are atomic", pinned_defaults_roundtrip_and_invalid_patch_is_atomic},
      {"pinned defaults migrate old config and recover corrupt fields independently", pinned_defaults_migrate_missing_and_recover_corrupt_fields_independently},
      {"scalar readings preserve precision, separate components, deduplicate I and reject nonfinite", scalar_readings_are_separate_precise_and_deduplicated},
      {"analyzer groups follow all seven persisted switches", analyzer_group_selection_and_saved_ids_cover_every_combination},
      {"hover and fixed precision come from unrounded readings", analyzer_numbers_are_rounded_once_per_surface},
      {"magnifier has 13 headings and full four-place channels", magnifier_all_thirteen_groups_preserve_individual_four_place_values},
      {"saved readings survive language restart with translated headings and copy", saved_readings_keep_ids_and_order_across_language_restarts},
      {"magnifier keeps all old storage IDs and maps 13 menu groups independently", magnifier_storage_ids_and_menu_order_are_compatible},
      {"defaults migrate once, persist independently and reject invalid patch", analysis_defaults_roundtrip_migration_and_local_isolation},
      {"corrupt defaults recover without reimporting local preferences", analysis_corrupt_values_recover_without_legacy_reentry},
      {"Analyzer preferences independent and bounded", analyzer_preferences_are_independent_bounded_and_preserved},
      {"Qt settings defaults and persistence", defaults_and_patches_persist_across_instances},
      {"Qt settings rejects invalid Windows gain", invalid_windows_gain_never_commits},
      {"Qt settings migrates legacy Windows gain", legacy_windows_gain_migrates_without_enabling_bypass},
      {"Qt settings keeps Windows compatibility options independent", windows_compatibility_preserves_independent_options},
#ifdef Q_OS_WIN
      {"Sparse Windows edits preserve newer INI settings", sparse_windows_edits_preserve_newer_ini_settings},
#endif
      {"Qt settings rejects malformed Windows compatibility", malformed_windows_compatibility_fails_without_writing},
      {"Qt settings migrates schema one", schema_one_migrates_old_format_and_defaults_diffuse_white},
      {"Qt settings migrates schema two", schema_two_defaults_hdr_pq_precision},
      {"Qt settings rejects unsupported schema", unsupported_schema_fails_explicitly},
      {"Qt settings rejects invalid completion action", invalid_completion_action_fails_explicitly},
  });
}

#include "platform/qt/qt_settings_store_port.hpp"
#include "ui/qt/analysis_defaults_json.hpp"

#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QString>

#include <map>
#include <utility>

namespace hdrshot {
namespace {

Error settings_error(
    const ErrorCode code,
    const Retryability retryability,
    std::map<std::string, std::string> context = {}) {
  return Error{code, "QtSettingsStorePort", retryability, std::move(context)};
}

Result<bool, Error> check_status(const QSettings& settings, const std::string& path) {
  if (settings.status() == QSettings::NoError) {
    return Result<bool, Error>::success(true);
  }
  const auto code = settings.status() == QSettings::AccessError
      ? ErrorCode::permission_denied
      : ErrorCode::settings_corrupt;
  return Result<bool, Error>::failure(settings_error(
      code,
      Retryability::after_user_action,
      {{"path", path}, {"qtStatus", std::to_string(static_cast<int>(settings.status()))}}));
}

const auto ui_language_key = QStringLiteral("uiLanguage");
const auto recording_range_key = QStringLiteral("recording/range");
const auto cast_preference_key = QStringLiteral("cast/preference");
const auto cast_frame_rate_key = QStringLiteral("cast/frameRate");
const auto revision_key = QStringLiteral("revision");

std::optional<UiLanguage> parse_ui_language(const QString& value) {
  if (value == QStringLiteral("zh-CN")) return UiLanguage::simplified_chinese;
  if (value == QStringLiteral("en")) return UiLanguage::english;
  return std::nullopt;
}

bool has_general_changes(const SettingsPatch& patch) {
  return patch.recording_hotkey ||
      patch.recording_chroma || patch.recording_frame_rate || patch.recording_quality ||
      patch.recording_sdr_gamut || patch.analysis_defaults || patch.pinned_screenshot_defaults ||
      patch.global_capture_hotkey || patch.default_save_folder || patch.save_format ||
      patch.pq_diffuse_white || patch.hdr_pq_precision || patch.ultra_hdr_jpeg_quality ||
      patch.enter_completion_action || patch.double_click_completion_action ||
      patch.initial_settings_presented || patch.detailed_logging ||
      patch.analyzer_preferences_json || patch.windows_scrgb_gain ||
      patch.windows_capture_gain_enabled || patch.windows_capture_bypass_sdr_white_enabled;
}

bool has_changes_except_language_and_range(const SettingsPatch& patch) {
  return patch.cast_preference || patch.cast_frame_rate || has_general_changes(patch);
}

Result<SettingsReceipt, Error> save_preferences(
    QSettings& settings, const std::string& path, QVariantMap changes,
    const std::uint64_t revision) {
  changes.insert(revision_key, static_cast<qulonglong>(revision));
  QVariantMap previous;
  for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
    if (settings.contains(it.key())) previous.insert(it.key(), settings.value(it.key()));
  }
  const auto read_status = check_status(settings, path);
  if (!read_status) return Result<SettingsReceipt, Error>::failure(read_status.error());

  for (const auto& [key, value] : changes.asKeyValueRange()) {
    if (value.isValid()) settings.setValue(key, value);
    else settings.remove(key);  // Migrated legacy shortcuts.
  }
  settings.sync();
  const auto write_status = check_status(settings, path);
  if (!write_status) {
    // Pending INI edits are shared across QSettings instances. Undo every key of
    // a mixed patch, including the revision, before a later sync can persist it.
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
      if (previous.contains(it.key())) settings.setValue(it.key(), previous.value(it.key()));
      else settings.remove(it.key());
    }
    return Result<SettingsReceipt, Error>::failure(write_status.error());
  }
  return Result<SettingsReceipt, Error>::success({revision});
}

Result<SettingsReceipt, Error> save_single_preference(
    QSettings& settings, const std::string& path, const QString& key, const QVariant& value,
    const std::uint64_t revision) {
  return save_preferences(settings, path, {{key, value}}, revision);
}

QString save_format_key(const SaveFormat value) {
  switch (value) {
    case SaveFormat::png_display_p3_dual_range:
      return QStringLiteral("png_display_p3_dual_range");
    case SaveFormat::ultra_hdr_jpeg:
      return QStringLiteral("ultra_hdr_jpeg");
  }
  return {};
}

Result<SaveFormat, Error> parse_save_format(const QString& value) {
  if (value == QStringLiteral("png_display_p3_dual_range") ||
      value == QStringLiteral("png_hdr_sdr")) {
    return Result<SaveFormat, Error>::success(
        SaveFormat::png_display_p3_dual_range);
  }
  if (value == QStringLiteral("ultra_hdr_jpeg")) {
    return Result<SaveFormat, Error>::success(SaveFormat::ultra_hdr_jpeg);
  }
  return Result<SaveFormat, Error>::failure(settings_error(
      ErrorCode::settings_corrupt,
      Retryability::after_user_action,
      {{"field", "saveFormat"}}));
}

Result<PqDiffuseWhite, Error> parse_pq_diffuse_white(const unsigned int value) {
  if (value == 100U) {
    return Result<PqDiffuseWhite, Error>::success(PqDiffuseWhite::nits_100);
  }
  if (value == 203U) {
    return Result<PqDiffuseWhite, Error>::success(PqDiffuseWhite::nits_203);
  }
  return Result<PqDiffuseWhite, Error>::failure(settings_error(
      ErrorCode::settings_corrupt,
      Retryability::after_user_action,
      {{"field", "pqDiffuseWhiteNits"}}));
}

Result<HdrPqPrecision, Error> parse_hdr_pq_precision(const unsigned int value) {
  if (value == 10U) {
    return Result<HdrPqPrecision, Error>::success(HdrPqPrecision::bits_10);
  }
  if (value == 12U) {
    return Result<HdrPqPrecision, Error>::success(HdrPqPrecision::bits_12);
  }
  if (value == 16U) {
    return Result<HdrPqPrecision, Error>::success(HdrPqPrecision::bits_16);
  }
  return Result<HdrPqPrecision, Error>::failure(settings_error(
      ErrorCode::settings_corrupt,
      Retryability::after_user_action,
      {{"field", "hdrPqPrecisionBits"}}));
}

Result<UltraHdrJpegQuality, Error> parse_ultra_hdr_jpeg_quality(
    const unsigned int value) {
  switch (value) {
    case 85U:
      return Result<UltraHdrJpegQuality, Error>::success(
          UltraHdrJpegQuality::compact);
    case 95U:
      return Result<UltraHdrJpegQuality, Error>::success(
          UltraHdrJpegQuality::balanced);
    case 100U:
      return Result<UltraHdrJpegQuality, Error>::success(
          UltraHdrJpegQuality::maximum);
    default:
      return Result<UltraHdrJpegQuality, Error>::failure(settings_error(
          ErrorCode::settings_corrupt,
          Retryability::after_user_action,
          {{"field", "ultraHdrJpegQuality"}}));
  }
}

QString completion_action_key(const CompletionAction value) {
  switch (value) {
    case CompletionAction::copy_to_clipboard:
      return QStringLiteral("copy_to_clipboard");
    case CompletionAction::save_default:
      return QStringLiteral("save_default");
    case CompletionAction::save_as:
      return QStringLiteral("save_as");
  }
  return {};
}

Result<CompletionAction, Error> parse_completion_action(
    const QString& value,
    const std::string& field) {
  if (value == QStringLiteral("copy_to_clipboard")) {
    return Result<CompletionAction, Error>::success(
        CompletionAction::copy_to_clipboard);
  }
  if (value == QStringLiteral("save_default")) {
    return Result<CompletionAction, Error>::success(CompletionAction::save_default);
  }
  if (value == QStringLiteral("save_as")) {
    return Result<CompletionAction, Error>::success(CompletionAction::save_as);
  }
  return Result<CompletionAction, Error>::failure(settings_error(
      ErrorCode::settings_corrupt,
      Retryability::after_user_action,
      {{"field", field}}));
}

PinnedScreenshotDefaults pinned_defaults_from_settings(const QSettings& settings) {
  PinnedScreenshotDefaults defaults;
  // Parse explicitly: QVariant::toBool would turn arbitrary nonempty strings on.
  const auto topmost = settings.value(QStringLiteral("pinnedScreenshotAlwaysOnTop")).toString();
  if (topmost == QStringLiteral("true")) defaults.always_on_top = true;
  else if (topmost == QStringLiteral("false")) defaults.always_on_top = false;
  bool parsed = false;
  const auto edge_text = settings.value(QStringLiteral("pinnedScreenshotShortEdge")).toString();
  const int saved_edge = edge_text.toInt(&parsed);
  // Legacy 400 cannot be honored for portrait windows with a 450-wide toolbar.
  const int edge = saved_edge == 400 ? minimum_pinned_screenshot_short_edge : saved_edge;
  if (parsed && valid_pinned_screenshot_defaults({defaults.always_on_top, edge})) {
    defaults.short_edge = edge;
  }
  return defaults;
}

#ifdef Q_OS_WIN
Result<bool, Error> parse_windows_bool(const QSettings& settings, const QString& key) {
  if (settings.contains(key)) {
    const auto value = settings.value(key).toString();
    if (value == QStringLiteral("true")) return Result<bool, Error>::success(true);
    if (value == QStringLiteral("false")) return Result<bool, Error>::success(false);
  }
  return Result<bool, Error>::failure(settings_error(
      ErrorCode::settings_corrupt, Retryability::after_user_action,
      {{"field", key.toStdString()}}));
}
#endif

}  // namespace

QtSettingsStorePort::QtSettingsStorePort(
    std::string exact_path,
    std::string default_hotkey,
    std::string default_save_folder)
    : exact_path_(std::move(exact_path)),
      default_hotkey_(std::move(default_hotkey)),
      default_save_folder_(std::move(default_save_folder)) {}

Result<SettingsSnapshot, Error> QtSettingsStorePort::load() {
  if (exact_path_.empty() || default_hotkey_.empty() || default_save_folder_.empty()) {
    return Result<SettingsSnapshot, Error>::failure(settings_error(
        ErrorCode::invalid_input,
        Retryability::never,
        {{"reason", "missing_settings_contract"}}));
  }
  const bool existing_configuration =
      QFileInfo(QString::fromStdString(exact_path_)).exists();
  QSettings settings(QString::fromStdString(exact_path_), QSettings::IniFormat);
  const auto checked = check_status(settings, exact_path_);
  if (!checked) {
    return Result<SettingsSnapshot, Error>::failure(checked.error());
  }
  const auto schema = settings.value(QStringLiteral("schemaVersion"), 1).toUInt();
  if (schema != 1U && schema != 2U && schema != 3U && schema != 4U &&
      schema != 5U) {
    return Result<SettingsSnapshot, Error>::failure(settings_error(
        ErrorCode::settings_corrupt,
        Retryability::after_user_action,
        {{"path", exact_path_}, {"schemaVersion", std::to_string(schema)}}));
  }
  const auto save_format = parse_save_format(
      settings.value(QStringLiteral("saveFormat"), QStringLiteral("png_hdr_sdr")).toString());
  if (!save_format) {
    return Result<SettingsSnapshot, Error>::failure(save_format.error());
  }
  // Parse the INI text before narrowing so an oversized value cannot wrap to 100 or 203.
  const auto pq_diffuse_white = parse_pq_diffuse_white(
      settings.value(QStringLiteral("pqDiffuseWhiteNits"), 203U).toString().toUInt());
  if (!pq_diffuse_white) {
    return Result<SettingsSnapshot, Error>::failure(pq_diffuse_white.error());
  }
  const auto hdr_pq_precision = parse_hdr_pq_precision(
      settings.value(QStringLiteral("hdrPqPrecisionBits"), 10U).toUInt());
  if (!hdr_pq_precision) {
    return Result<SettingsSnapshot, Error>::failure(hdr_pq_precision.error());
  }
  const auto ultra_hdr_jpeg_quality = parse_ultra_hdr_jpeg_quality(
      settings.value(QStringLiteral("ultraHdrJpegQuality"), 95U).toUInt());
  if (!ultra_hdr_jpeg_quality) {
    return Result<SettingsSnapshot, Error>::failure(
        ultra_hdr_jpeg_quality.error());
  }
  const auto enter_completion_action = parse_completion_action(
      settings.value(
          QStringLiteral("enterCompletionAction"),
          QStringLiteral("copy_to_clipboard")).toString(),
      "enterCompletionAction");
  if (!enter_completion_action) {
    return Result<SettingsSnapshot, Error>::failure(
        enter_completion_action.error());
  }
  const auto double_click_completion_action = parse_completion_action(
      settings.value(
          QStringLiteral("doubleClickCompletionAction"),
          QStringLiteral("copy_to_clipboard")).toString(),
      "doubleClickCompletionAction");
  if (!double_click_completion_action) {
    return Result<SettingsSnapshot, Error>::failure(
        double_click_completion_action.error());
  }
  const auto analyzer_text = settings.value(QStringLiteral("analyzerPreferences"), QString()).toString();
  std::string analyzer_preferences;
  if (analyzer_text.size() <= 65536) {
    analyzer_preferences = analyzer_text.toStdString();
    if (analyzer_preferences.size() > 65536U) analyzer_preferences.clear();
  }
  double windows_gain = 1.0;
  bool windows_gain_enabled = false;
  bool windows_bypass_sdr_white_enabled = false;
#ifdef Q_OS_WIN
  const auto version_key = QStringLiteral("windowsCaptureCompatibilityVersion");
  const auto gain_enabled_key = QStringLiteral("windowsCaptureGainEnabled");
  const auto bypass_key = QStringLiteral("windowsCaptureBypassSdrWhiteEnabled");
  const auto gain_key = QStringLiteral("windowsScRgbGain");
  if (!settings.contains(version_key)) {
    if (settings.contains(gain_enabled_key) || settings.contains(bypass_key))
      return Result<SettingsSnapshot, Error>::failure(settings_error(
          ErrorCode::settings_corrupt, Retryability::after_user_action,
          {{"field", "windowsCaptureCompatibilityVersion"}}));
    windows_gain = 0.5;
    if (settings.contains(gain_key)) {
      bool gain_parsed = false;
      const double legacy_gain = settings.value(gain_key).toDouble(&gain_parsed);
      if (!gain_parsed || !valid_windows_scrgb_gain(legacy_gain))
        return Result<SettingsSnapshot, Error>::failure(settings_error(
            ErrorCode::settings_corrupt, Retryability::after_user_action,
            {{"field", "windowsScRgbGain"}}));
      if (legacy_gain != 1.0) {
        windows_gain = legacy_gain;
        windows_gain_enabled = true;
      }
    }
  } else {
    if (settings.value(version_key).toString() != QStringLiteral("1"))
      return Result<SettingsSnapshot, Error>::failure(settings_error(
          ErrorCode::settings_corrupt, Retryability::after_user_action,
          {{"field", "windowsCaptureCompatibilityVersion"}}));
    const auto gain_enabled = parse_windows_bool(settings, gain_enabled_key);
    if (!gain_enabled) return Result<SettingsSnapshot, Error>::failure(gain_enabled.error());
    const auto bypass = parse_windows_bool(settings, bypass_key);
    if (!bypass) return Result<SettingsSnapshot, Error>::failure(bypass.error());
    if (!settings.contains(gain_key))
      return Result<SettingsSnapshot, Error>::failure(settings_error(
          ErrorCode::settings_corrupt, Retryability::after_user_action,
          {{"field", "windowsScRgbGain"}}));
    bool gain_parsed = false;
    windows_gain = settings.value(gain_key).toDouble(&gain_parsed);
    if (!gain_parsed || !valid_windows_scrgb_gain(windows_gain))
      return Result<SettingsSnapshot, Error>::failure(settings_error(
          ErrorCode::settings_corrupt, Retryability::after_user_action,
          {{"field", "windowsScRgbGain"}}));
    windows_gain_enabled = gain_enabled.value();
    windows_bypass_sdr_white_enabled = bypass.value();
  }
#endif
  auto result = SettingsSnapshot{
      5,
      settings.value(QStringLiteral("revision"), 0).toULongLong(),
      settings.value(
          QStringLiteral("globalCaptureHotkey"),
          QString::fromStdString(default_hotkey_)).toString().toStdString(),
      settings.value(
          QStringLiteral("defaultSaveFolder"),
          QString::fromStdString(default_save_folder_)).toString().toStdString(),
      save_format.value(),
      pq_diffuse_white.value(),
      hdr_pq_precision.value(),
      ultra_hdr_jpeg_quality.value(),
      enter_completion_action.value(),
      double_click_completion_action.value(),
      settings.value(
          QStringLiteral("initialSettingsPresented"),
          existing_configuration).toBool(),
      settings.value(QStringLiteral("detailedLogging"), false).toBool(),
      std::move(analyzer_preferences),
      windows_gain,
      windows_gain_enabled,
      windows_bypass_sdr_white_enabled,
      analysis_defaults_from_json(settings.value("analysisDefaults").toString(),analyzer_text),
      pinned_defaults_from_settings(settings),
      parse_ui_language(settings.value(ui_language_key).toString()),
  };
  const auto hotkey = settings.value("recording/hotkey").toString();
  if (!hotkey.trimmed().isEmpty()) result.recording_hotkey = hotkey.toStdString();
  const auto panel = settings.value("recording/panelHotkey").toString();
  const auto toggle = settings.value("recording/toggleHotkey").toString();
  if (!panel.trimmed().isEmpty()) result.legacy_recording_panel_hotkey = panel.toStdString();
  if (!toggle.trimmed().isEmpty()) result.legacy_recording_toggle_hotkey = toggle.toStdString();
  const auto chroma = settings.value("recording/chroma").toString();
  if (chroma == "prefer_444") result.recording_chroma = RecordingChromaPreference::prefer_444;
  const auto fps = settings.value("recording/frameRate").toString();
  if (fps == "60") result.recording_frame_rate = RecordingFrameRate::fps_60;
  else if (fps == "120") result.recording_frame_rate = RecordingFrameRate::fps_120;
  const auto quality = settings.value("recording/quality").toString();
  if (quality == "low") result.recording_quality = RecordingQuality::low;
  else if (quality == "high") result.recording_quality = RecordingQuality::high;
  if (settings.value("recording/sdrGamut").toString() == "display_p3")
    result.recording_sdr_gamut = RecordingSdrGamut::display_p3;
  const auto range = settings.value(recording_range_key).toString();
  if (range == "hdr") result.recording_range = RecordingRange::hdr;
  else if (range == "sdr") result.recording_range = RecordingRange::sdr;
  if (settings.value(cast_preference_key).toString() == "quality")
    result.cast_preference = CastPreference::quality;
  if (settings.value(cast_frame_rate_key).toString() == "60")
    result.cast_frame_rate = CastFrameRate::fps_60;
  const auto final_status = check_status(settings, exact_path_);
  if (!final_status) return Result<SettingsSnapshot, Error>::failure(final_status.error());
  return Result<SettingsSnapshot, Error>::success(std::move(result));
}

Result<SettingsReceipt, Error> QtSettingsStorePort::save(const SettingsPatch& patch) {
  if (patch.cast_preference && !valid_cast_preference(*patch.cast_preference))
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "cast/preference"}}));
  if (patch.cast_frame_rate && !valid_cast_frame_rate(*patch.cast_frame_rate))
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "cast/frameRate"}}));
  if (patch.pq_diffuse_white && !valid_hdr_reference_white(*patch.pq_diffuse_white))
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "pqDiffuseWhiteNits"}}));
  if (patch.ui_language && (!valid_ui_language(*patch.ui_language) || patch.recording_range ||
                            has_changes_except_language_and_range(patch))) {
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "uiLanguage"}}));
  }
  if (patch.pinned_screenshot_defaults &&
      !valid_pinned_screenshot_defaults(*patch.pinned_screenshot_defaults)) {
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never,
        {{"field", "pinned_screenshot_defaults"}}));
  }
  if (patch.analysis_defaults && !valid_analysis_defaults(*patch.analysis_defaults))
    return Result<SettingsReceipt, Error>::failure(settings_error(ErrorCode::invalid_input,Retryability::never,{{"field","analysisDefaults"}}));
  if (patch.windows_scrgb_gain && !valid_windows_scrgb_gain(*patch.windows_scrgb_gain))
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "windowsScRgbGain"}}));
  if (patch.analyzer_preferences_json && patch.analyzer_preferences_json->size() > 65536U)
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "analyzerPreferences"}}));
  if ((patch.recording_hotkey && QString::fromStdString(*patch.recording_hotkey).trimmed().isEmpty()) ||
      (patch.recording_range && *patch.recording_range != RecordingRange::hdr && *patch.recording_range != RecordingRange::sdr) ||
      (patch.recording_chroma && *patch.recording_chroma != RecordingChromaPreference::fixed_420 && *patch.recording_chroma != RecordingChromaPreference::prefer_444) ||
      (patch.recording_frame_rate && *patch.recording_frame_rate != RecordingFrameRate::fps_30 && *patch.recording_frame_rate != RecordingFrameRate::fps_60 && *patch.recording_frame_rate != RecordingFrameRate::fps_120) ||
      (patch.recording_quality && *patch.recording_quality != RecordingQuality::low && *patch.recording_quality != RecordingQuality::medium && *patch.recording_quality != RecordingQuality::high) ||
      (patch.recording_sdr_gamut && *patch.recording_sdr_gamut != RecordingSdrGamut::bt709 && *patch.recording_sdr_gamut != RecordingSdrGamut::display_p3))
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::invalid_input, Retryability::never, {{"field", "recording"}}));
  const auto current = load();
  if (!current) {
    return Result<SettingsReceipt, Error>::failure(current.error());
  }
  const QFileInfo file_info(QString::fromStdString(exact_path_));
  if (!QDir().mkpath(file_info.absolutePath())) {
    return Result<SettingsReceipt, Error>::failure(settings_error(
        ErrorCode::permission_denied,
        Retryability::after_user_action,
        {{"path", exact_path_}, {"reason", "parent_directory_unavailable"}}));
  }
  QSettings settings(QString::fromStdString(exact_path_), QSettings::IniFormat);
  if (patch.ui_language) {
    return save_single_preference(settings, exact_path_, ui_language_key,
        *patch.ui_language == UiLanguage::simplified_chinese ? QStringLiteral("zh-CN") : QStringLiteral("en"),
        current.value().revision + 1U);
  }
  const auto revision = current.value().revision + 1U;
  QVariantMap changes;
  if (patch.recording_range)
    changes.insert(recording_range_key, *patch.recording_range == RecordingRange::hdr ? "hdr" : "sdr");
  if (patch.cast_preference)
    changes.insert(cast_preference_key, *patch.cast_preference == CastPreference::quality ? "quality" : "smooth");
  if (patch.cast_frame_rate)
    changes.insert(cast_frame_rate_key, static_cast<int>(*patch.cast_frame_rate));
  if (!changes.empty() && !has_general_changes(patch)) {
    if (changes.size() == 1)
      return save_single_preference(settings, exact_path_, changes.firstKey(), changes.first(), revision);
    return save_preferences(settings, exact_path_, std::move(changes), revision);
  }
  changes.insert(QStringLiteral("schemaVersion"), 5);
  changes.insert(
      QStringLiteral("globalCaptureHotkey"),
      QString::fromStdString(patch.global_capture_hotkey.value_or(
          current.value().global_capture_hotkey)));
  changes.insert(
      QStringLiteral("defaultSaveFolder"),
      QString::fromStdString(patch.default_save_folder.value_or(
          current.value().default_save_folder)));
  changes.insert(
      QStringLiteral("saveFormat"),
      save_format_key(patch.save_format.value_or(current.value().save_format)));
  changes.insert(
      QStringLiteral("pqDiffuseWhiteNits"),
      static_cast<unsigned int>(patch.pq_diffuse_white.value_or(
          current.value().pq_diffuse_white)));
  changes.insert(
      QStringLiteral("hdrPqPrecisionBits"),
      static_cast<unsigned int>(patch.hdr_pq_precision.value_or(
          current.value().hdr_pq_precision)));
  changes.insert(
      QStringLiteral("ultraHdrJpegQuality"),
      static_cast<unsigned int>(patch.ultra_hdr_jpeg_quality.value_or(
          current.value().ultra_hdr_jpeg_quality)));
  changes.insert(
      QStringLiteral("enterCompletionAction"),
      completion_action_key(patch.enter_completion_action.value_or(
          current.value().enter_completion_action)));
  changes.insert(
      QStringLiteral("doubleClickCompletionAction"),
      completion_action_key(patch.double_click_completion_action.value_or(
          current.value().double_click_completion_action)));
  changes.insert(
      QStringLiteral("initialSettingsPresented"),
      patch.initial_settings_presented.value_or(
          current.value().initial_settings_presented));
  changes.insert(QStringLiteral("detailedLogging"),
      patch.detailed_logging.value_or(current.value().detailed_logging));
  changes.insert("analysisDefaults", analysis_defaults_json(patch.analysis_defaults.value_or(current.value().analysis_defaults)));
  const auto pinned = patch.pinned_screenshot_defaults.value_or(
      current.value().pinned_screenshot_defaults);
  changes.insert(QStringLiteral("pinnedScreenshotAlwaysOnTop"), pinned.always_on_top);
  changes.insert(QStringLiteral("pinnedScreenshotShortEdge"), pinned.short_edge);
  changes.insert(QStringLiteral("analyzerPreferences"), QString::fromStdString(
      patch.analyzer_preferences_json.value_or(current.value().analyzer_preferences_json)));
#ifdef Q_OS_WIN
  changes.insert(QStringLiteral("windowsCaptureCompatibilityVersion"), 1);
  changes.insert(QStringLiteral("windowsCaptureGainEnabled"),
      patch.windows_capture_gain_enabled.value_or(
          current.value().windows_capture_gain_enabled));
  changes.insert(QStringLiteral("windowsCaptureBypassSdrWhiteEnabled"),
      patch.windows_capture_bypass_sdr_white_enabled.value_or(
          current.value().windows_capture_bypass_sdr_white_enabled));
  changes.insert(QStringLiteral("windowsScRgbGain"),
      patch.windows_scrgb_gain.value_or(current.value().windows_scrgb_gain));
#endif
  if (patch.recording_hotkey) {
    changes.insert("recording/hotkey", QString::fromStdString(*patch.recording_hotkey));
    changes.insert("recording/panelHotkey", QVariant{});
    changes.insert("recording/toggleHotkey", QVariant{});
  }
  if (patch.recording_chroma) changes.insert("recording/chroma", *patch.recording_chroma == RecordingChromaPreference::prefer_444 ? "prefer_444" : "fixed_420");
  if (patch.recording_frame_rate) changes.insert("recording/frameRate", static_cast<int>(*patch.recording_frame_rate));
  if (patch.recording_quality) changes.insert("recording/quality", *patch.recording_quality == RecordingQuality::low ? "low" : *patch.recording_quality == RecordingQuality::high ? "high" : "medium");
  if (patch.recording_sdr_gamut) changes.insert("recording/sdrGamut", *patch.recording_sdr_gamut == RecordingSdrGamut::display_p3 ? "display_p3" : "bt709");
  return save_preferences(settings, exact_path_, std::move(changes), revision);
}

}  // namespace hdrshot

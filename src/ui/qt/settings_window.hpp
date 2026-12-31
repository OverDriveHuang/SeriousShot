#pragma once
#include "ui/qt/reading_selector.hpp"

#include "application/settings_workflow.hpp"
#include "application/login_startup_workflow.hpp"
#include "domain/update/update_policy.hpp"
#include "ports/system_shell_port.hpp"
#include "ui/qt/qt_input_platform_adapter.hpp"
#include "ui/qt/qt_window_activation_port.hpp"

#include <QKeySequence>
#include <QWidget>
#include <QPointer>

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

class QEvent;
class QObject;
class QLabel;
class QKeySequenceEdit;
class QLineEdit;
class QPushButton;
class QComboBox;
class QFormLayout;
class QCheckBox;
class QUrl;
class QMessageBox;

namespace hdrshot {

class QtUiLanguageRuntime;
class CastJoin;
enum class UiRestartOutcome { accepted, busy, cancelled };

struct RecordingHotkeyDefaults {
  std::string combined;
  std::string legacy_toggle;
};

[[nodiscard]] std::vector<std::string> recording_hotkey_candidates(
    const SettingsSnapshot&, const QtInputPlatformAdapter&, const RecordingHotkeyDefaults&);

class SettingsWindow final : public QWidget {
 public:
  using Applied = std::function<void(const SettingsSnapshot&)>;

  SettingsWindow(
      SettingsStorePort& settings_store,
      GlobalHotkeyPort& hotkey_port,
      FolderOpenerPort& folder_opener,
      QtInputPlatformAdapter& input_platform,
      std::string default_global_hotkey,
      std::string diagnostics_folder,
      QWidget* parent = nullptr);

  void reload_and_show();
  CastJoin& cast_join() const { return *cast_join_; }
  void set_recording_hotkey(GlobalHotkeyPort&, RecordingHotkeyDefaults defaults, std::string active,
      std::function<void(const std::string&)> binding_changed = {});
  void set_language_runtime(QtUiLanguageRuntime& runtime);
  void set_restart_requester(std::function<UiRestartOutcome(UiLanguage)> callback);
  void set_login_startup_port(LoginStartupPort* port);
  void refresh_login_startup();
  void set_update_opener(std::function<void()> open);
  QtWindowActivationPort* window_activation_port() const {return activation_;}
  void set_update_view(const update::View&, bool manual);
  void set_applied(Applied callback);
  void set_hidden_handler(std::function<void()> callback);
  void set_window_activation_port(QtWindowActivationPort* port) { activation_ = port; }

 protected:
  bool event(QEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

 private:
  void render_language_choice();
  void persist_ui_language(UiLanguage language);
  void confirm_language_restart();
  void choose_folder();
  void persist_login_startup(bool enabled);
  void render_login_startup();
  void show_login_startup_result();
  void build_recording_tab(QWidget*);
  void persist_recording_hotkey(const std::string& canonical);
  void finish_recording_editor(bool save);
  void persist_recording_preference(std::size_t field);
  void persist_sharing_preference(const SettingsPatch& patch);
  void build_analysis_tab(QWidget*);
  void build_pinned_screenshot_tab(QWidget*);
  void persist_pinned_screenshot_defaults();
  void persist_analysis_defaults();
  QCheckBox* pinned_always_on_top_check_{};
  QComboBox* pinned_short_edge_combo_{};
  QCheckBox* magnifier_enabled_{};
  std::array<QComboBox*,6> analysis_combos_{};
  ReadingSelector* magnifier_readings_{};
  ReadingSelector* analyzer_readings_{};
  void open_folder(const std::string& folder, const QString& label);
  void restore_controls_from_snapshot();
  void accept_loaded_settings(const SettingsSnapshot& loaded);
  void finish_saved_change(const QString& success_message);
  void persist_hotkey(const std::string& canonical_hotkey);
  void persist_save_format();
  void persist_pq_diffuse_white();
  void persist_windows_scrgb_gain();
  void persist_windows_capture_compatibility(
      std::optional<bool> gain_enabled, std::optional<bool> bypass_sdr_white_enabled);
  void persist_hdr_pq_precision();
  void persist_ultra_hdr_jpeg_quality();
  void persist_enter_completion_action();
  void persist_double_click_completion_action();
  void show_status(const QString& text, bool error);
  void start_hotkey_recording();
  void finish_hotkey_recording(bool keep_new_sequence);
  void update_format_specific_controls();
  void update_general_label_width();

  CastJoin* cast_join_{};
  SettingsStorePort& settings_store_;
  GlobalHotkeyPort& hotkey_port_;
  FolderOpenerPort& folder_opener_;
  QtInputPlatformAdapter& input_platform_;
  std::string default_global_hotkey_;
  std::string diagnostics_folder_;
  SettingsSnapshot snapshot_{};
  QtUiLanguageRuntime* language_runtime_{};
  QPushButton* chinese_language_button_{};
  QPushButton* english_language_button_{};
  QPushButton* language_restart_hint_{};
  std::function<UiRestartOutcome(UiLanguage)> restart_requester_;
  QPointer<QMessageBox> restart_dialog_;
  bool restart_pending_{};
  Applied applied_;
  bool pending_settings_application_{};
  std::function<void()> hidden_handler_;
  LoginStartupPort* login_startup_port_{};
  LoginStartupSnapshot login_startup_snapshot_;
  std::optional<Error> login_startup_error_;
  bool login_startup_pending_{};
  bool awaiting_login_startup_user_retry_{};
  QPointer<QMessageBox> login_startup_dialog_;
  QCheckBox* login_startup_check_{};
  QKeySequenceEdit* hotkey_edit_{};
  QPushButton* customize_hotkey_button_{};
  QComboBox* enter_completion_combo_{};
  QComboBox* double_click_completion_combo_{};
  QLineEdit* folder_edit_{};
  QComboBox* save_format_combo_{};
  QComboBox* pq_diffuse_white_combo_{};
  QLineEdit* windows_scrgb_gain_edit_{};
  QCheckBox* windows_capture_compatibility_check_{};
  QCheckBox* windows_capture_gain_check_{};
  QCheckBox* windows_capture_bypass_sdr_white_check_{};
  QComboBox* hdr_pq_precision_combo_{};
  QComboBox* ultra_hdr_jpeg_quality_combo_{};
  QFormLayout* general_form_{};
  QFormLayout* capture_output_form_{};
  QFormLayout* screenshot_form_{};
  GlobalHotkeyPort* recording_port_{};
  RecordingHotkeyDefaults recording_defaults_;
  std::string active_recording_hotkey_;
  std::function<void(const std::string&)> recording_binding_changed_;
  QKeySequenceEdit* recording_edit_{};
  QPushButton* recording_customize_{};
  QPushButton* recording_reset_{};
  std::array<QComboBox*, 4> recording_combos_{};
  QLabel* recording_folder_{};
  bool recording_editor_active_{};
  QCheckBox* detailed_logging_check_{};
  QLabel* status_label_{};
  QPushButton* update_entry_{};
  std::function<void()> update_opener_;
  QKeySequence hotkey_before_recording_;
  bool recording_hotkey_{};
  bool loading_controls_{};
  bool suppress_gain_editing_finished_{};
  QtWindowActivationPort* activation_{};
};

}  // namespace hdrshot

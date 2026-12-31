#pragma once

#include "ports/export_ports.hpp"
#include "ui/qt/cast_player.hpp"

#include <QWidget>
#include <functional>
#include <memory>
#include <utility>

class QComboBox;
class QGridLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QTabWidget;
class QVBoxLayout;

namespace hdrshot {

class DiagnosticsPort;

class CastJoin final : public QWidget {
 public:
  enum class Stage {
    ready, connecting, pending, deferred, approved, watching, left, unreachable, wrong_key, ended,
    cancelled, declined, removed, expired, interrupted, unsupported, identity, incompatible
  };
  using Invitation = std::pair<QString, QString>; // Canonical invitation, host IP.

  explicit CastJoin(QTabWidget& tabs, QMargins margins);
  void set_diagnostics(std::weak_ptr<DiagnosticsPort> port) { diagnostics_ = std::move(port); }
  [[nodiscard]] std::weak_ptr<DiagnosticsPort> diagnostics() const { return diagnostics_; }
  void settings_hidden();
  void focus_entry();
  void set_sharing_settings(CastPreference preference, CastFrameRate frame_rate);
  Stage stage() const { return stage_; }
  // Deliver only events for the current connection on the UI thread.
  void display(Stage next);
  // Media can pause before or after the first frame without changing admission.
  void set_suspended(bool suspended, QString cause = {});

  std::function<void(const SettingsPatch&)> save_sharing;
  std::function<Invitation(const QString&)> parse_invitation;
  std::function<void(QString, QString)> request;
  std::function<void()> cancel, focus_viewer, restore_settings;
  std::function<QString()> read_clipboard;

 protected:
  bool eventFilter(QObject*, QEvent*) override;
  void changeEvent(QEvent*) override;

 private:
  void build_sharing_settings(QVBoxLayout& layout);
  void refresh_sharing_details();
  void paste_invitation();
  void begin();
  void withdraw();
  void refresh();
  bool waiting() const;
  bool editable() const;
  bool can_rejoin() const;

  QTabWidget& tabs_;
  std::weak_ptr<DiagnosticsPort> diagnostics_;
  QScrollArea* scroll_{};
  QGridLayout* form_{};
  QGridLayout* sharing_{};
  QComboBox *preference_{}, *frame_rate_{};
  QLabel *preference_hint_{}, *bitrate_{}, *bitrate_hint_{};
  QLineEdit *input_{}, *name_{};
  QPushButton *paste_{}, *submit_{}, *rejoin_{}, *leave_{};
  QLabel *summary_{}, *hint_{}, *status_label_{}, *status_{};
  Stage stage_{Stage::ready};
  Invitation target_, previous_;
  QString interrupted_host_, pause_cause_;
  bool blank_clipboard_{}, auto_hidden_{}, suspended_{};
};

class CastTransport;
// Production uses the platform player and transport. Synthetic checks can
// supply a silent player and an in-memory peer without opening a socket.
using CastConnect = std::function<void(CastTransport&, QString, QString)>;
void bind_cast_join(CastJoin& join, decltype(&make_cast_player) player = make_cast_player,
                    CastConnect start = {});

}  // namespace hdrshot

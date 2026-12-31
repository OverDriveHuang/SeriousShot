#include "ui/qt/cast_join.hpp"
#include "domain/analysis/math.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QProxyStyle>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStyleFactory>
#include <QStyleOption>
#include <QSysInfo>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace hdrshot {
namespace {

class CastInputStyle final : public QProxyStyle {
 public:
  using QProxyStyle::QProxyStyle;

  void drawPrimitive(PrimitiveElement element, const QStyleOption* option,
                     QPainter* painter, const QWidget* widget) const override {
    QProxyStyle::drawPrimitive(element, option, painter, widget);
    if (element != PE_PanelLineEdit) return;
    // Windows 11 can fill the panel from the system theme instead of Base.
    // Keep its frame and focus underline. QLineEdit draws all text afterwards.
    const auto content = subElementRect(SE_LineEditContents, option, widget)
                             .intersected(option->rect.adjusted(2, 2, -2, -2));
    painter->fillRect(content, option->palette.base());
  }
};

void match_input_panel(QLineEdit& field) {
  auto* style = field.style();
  if (!style->inherits("QWindows11Style") &&
      style->objectName().compare(QStringLiteral("windows11"), Qt::CaseInsensitive) != 0) return;
  // QProxyStyle takes ownership. Only adopt an instance owned by this field,
  // never the application style or one shared by other controls.
  auto* local = style->parent() == &field ? style : QStyleFactory::create(QStringLiteral("windows11"));
  if (!local) return;
  auto* panel = new CastInputStyle(local);
  panel->setParent(&field);
  field.setStyle(panel);
}

double prompt_contrast(QColor ink, QColor base) {
  using namespace analysis_math_double;
  const auto channel = [alpha = ink.alphaF()](float foreground, float background) {
    return srgb_decode(background + alpha * (foreground - background));
  };
  const double text = xyz_from_rgb(a3(channel(ink.redF(), base.redF()),
      channel(ink.greenF(), base.greenF()), channel(ink.blueF(), base.blueF())), 0u).y;
  const double paper = xyz_from_rgb(a3(srgb_decode(base.redF()), srgb_decode(base.greenF()),
      srgb_decode(base.blueF())), 0u).y;
  return (std::max(text, paper) + 0.05) / (std::min(text, paper) + 0.05);
}

void update_prompt_palette(QLineEdit& field) {
  // PlaceholderText is independent of Text. Recheck the inherited role on
  // each theme change so a temporary fallback cannot mask a readable theme.
  QPalette fallback;
  fallback.setResolveMask(0);
  if (field.testAttribute(Qt::WA_SetPalette)) field.setPalette(fallback);
  const auto colors = field.palette();
  for (const auto group : {QPalette::Active, QPalette::Inactive}) {
    const auto base = colors.color(group, QPalette::Base);
    const auto ratio = prompt_contrast(colors.color(group, QPalette::PlaceholderText), base);
    if (ratio >= 4.5) continue;
    auto prompt = colors.color(group, QPalette::Text);
    prompt.setAlphaF(0.68F);
    if (prompt_contrast(prompt, base) < 4.5) prompt = colors.color(group, QPalette::Text);
    if (prompt_contrast(prompt, base) > ratio) fallback.setColor(group, QPalette::PlaceholderText, prompt);
  }
  if (fallback.resolveMask()) field.setPalette(fallback);
}

QGridLayout* add_group(QVBoxLayout& layout, const char* id, const QString& text) {
  auto* box = new QGroupBox(layout.parentWidget());
  box->setObjectName(id);
  layout.addWidget(box);
  auto* grid = new QGridLayout(box);
  grid->setContentsMargins(18, 12, 18, 14);
  grid->setHorizontalSpacing(18);
  grid->setVerticalSpacing(0);
  grid->setColumnStretch(1, 1);
  auto* title = new QLabel(text, box);
  auto heading = title->font();
  heading.setWeight(QFont::DemiBold);
  title->setFont(heading);
  box->setAccessibleName(text);
  grid->addWidget(title, 0, 0, 1, 3);
  grid->setRowMinimumHeight(1, 14);
  grid->setRowMinimumHeight(4, 14);
  return grid;
}

QLabel* add_note(QGridLayout& grid, int row) {
  auto* label = new QLabel(grid.parentWidget());
  label->setTextFormat(Qt::PlainText);
  auto font = label->font();
  if (font.pointSizeF() > 1) font.setPointSizeF(font.pointSizeF() - 1);
  label->setFont(font);
  label->setWordWrap(true);
  label->setContentsMargins(0, 4, 0, 0);
  grid.addWidget(label, row, 1, 1, 2);
  return label;
}

}  // namespace

CastJoin::CastJoin(QTabWidget& tabs, QMargins margins) : QWidget(&tabs), tabs_(tabs) {
  setObjectName("castJoin");
  auto* root = new QVBoxLayout(this);
  root->setContentsMargins(margins);
  scroll_ = new QScrollArea(this);
  scroll_->setObjectName("castSettingsScrollArea");
  scroll_->setWidgetResizable(true);
  scroll_->setFrameShape(QFrame::NoFrame);
  scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  auto* content = new QWidget(scroll_);
  auto* layout = new QVBoxLayout(content);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(18);
  scroll_->setWidget(content);
  content->setAutoFillBackground(false);
  scroll_->setAutoFillBackground(false);
  scroll_->viewport()->setAutoFillBackground(false);
  root->addWidget(scroll_);
  form_ = add_group(*layout, "castJoinGroup", /*% "Join a share" */ qtTrId("cast.join.title"));
  auto* box = form_->parentWidget();
  const bool english = qtTrId("settings.tab.cast") == QStringLiteral("Cast");

  auto control = [&](int row, const char* id, const QString& action) {
    auto* button = new QPushButton(action, box);
    button->setObjectName(id);
    button->setFixedWidth(english ? 136 : 100);
    button->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    form_->addWidget(button, row, 2, Qt::AlignVCenter);
    return button;
  };
  auto field = [&](int row, const char* id, const QString& text) {
    auto* label = new QLabel(text, box);
    auto* edit = new QLineEdit(box);
    edit->setObjectName(id);
    edit->setMinimumHeight(28);
    edit->setTextMargins(5, 0, 5, 0);
    edit->setAccessibleName(text);
    match_input_panel(*edit);
    update_prompt_palette(*edit);
    label->setBuddy(edit);
    form_->addWidget(label, row, 0);
    form_->addWidget(edit, row, 1, Qt::AlignVCenter);
    return edit;
  };
  input_ = field(2, "castInvitation", /*% "Invitation" */ qtTrId("cast.join.invitation"));
  input_->setEchoMode(QLineEdit::Password);
  input_->setPlaceholderText(/*% "Paste an invitation or session key" */ qtTrId("cast.join.placeholder"));
  input_->setClearButtonEnabled(true);
  input_->setAcceptDrops(false);
  paste_ = control(2, "castPaste", /*% "Paste" */ qtTrId("cast.join.paste"));
  name_ = field(5, "castName", /*% "My name" */ qtTrId("cast.join.name"));
  name_->setMaxLength(64);
  name_->setText(QSysInfo::machineHostName().trimmed());
  name_->setPlaceholderText(/*% "Enter your name" */ qtTrId("cast.join.name_prompt"));
  name_->setAccessibleDescription(/*% "Required. Defaults to your computer name." */ qtTrId("cast.join.name_help"));
  submit_ = control(5, "castSubmit", {});
  summary_ = add_note(*form_, 3);
  summary_->setObjectName("castSummary");
  hint_ = add_note(*form_, 6);
  status_label_ = new QLabel(box);
  status_ = new QLabel(box);
  status_->setObjectName("castStatus");
  status_->setTextFormat(Qt::PlainText);
  status_->setWordWrap(true);
  form_->addWidget(status_label_, 8, 0);
  form_->addWidget(status_, 8, 1);
  rejoin_ = control(8, "castRejoin", /*% "Rejoin" */ qtTrId("cast.join.rejoin"));
  rejoin_->setToolTip(/*% "Restore the last invitation and connect now" */ qtTrId("cast.join.rejoin_help"));
  rejoin_->setAutoDefault(false);
  // A suspended viewer can still be brought to the front via the main button.
  // Rejoin is only available when disconnected, so its cell is free to leave.
  leave_ = control(8, "castLeave", /*% "Leave" */ qtTrId("cast.viewer.leave"));
  leave_->setAutoDefault(false);
  leave_->setFocusPolicy(Qt::StrongFocus);
  leave_->hide();
  build_sharing_settings(*layout);
  layout->addStretch(1);
  for (auto* control : QList<QWidget*>{input_, paste_, name_, submit_, rejoin_, leave_,
                                       preference_, frame_rate_})
    control->installEventFilter(this);

  connect(&tabs_, &QTabWidget::currentChanged, this, [this] {
    refresh();
    if (tabs_.currentWidget() == this) focus_entry();
  });
  connect(paste_, &QPushButton::clicked, this, &CastJoin::paste_invitation);
  connect(input_, &QLineEdit::textChanged, this, [this](const QString& text) {
    auto next = parse_invitation ? parse_invitation(text.trimmed()) : Invitation{};
    if (next.first.isEmpty() || next.second.isEmpty()) next = {};
    if (target_ != next || next.first.isEmpty()) stage_ = Stage::ready;
    target_ = std::move(next);
    blank_clipboard_ = false;
    refresh();
  });
  connect(name_, &QLineEdit::textChanged, this, &CastJoin::refresh);
  connect(rejoin_, &QPushButton::clicked, this, [this] {
    if (!can_rejoin() || name_->text().trimmed().isEmpty()) return;
    input_->setText(previous_.first);
    begin();
  });
  connect(submit_, &QPushButton::clicked, this, [this] {
    if (stage_ == Stage::watching) {
      if (focus_viewer) focus_viewer();
    } else if (waiting()) withdraw();
    else begin();
  });
  connect(leave_, &QPushButton::clicked, this, [this] {
    if (stage_ == Stage::watching && suspended_) withdraw();
  });
  for (auto* edit : {input_, name_})
    connect(edit, &QLineEdit::returnPressed, this, &CastJoin::begin);
  refresh();
}

void CastJoin::build_sharing_settings(QVBoxLayout& layout) {
  sharing_ = add_group(layout, "castSharingGroup", /*% "Sharing" */ qtTrId("settings.cast.title"));
  auto* box = sharing_->parentWidget();
  auto combo = [&](int row, const char* id, const QString& text) {
    auto* label = new QLabel(text, box);
    auto* field = new QComboBox(box);
    field->setObjectName(id);
    field->setFocusPolicy(Qt::StrongFocus);
    field->setAccessibleName(text);
    label->setBuddy(field);
    sharing_->addWidget(label, row, 0);
    sharing_->addWidget(field, row, 1, 1, 2, Qt::AlignLeft | Qt::AlignVCenter);
    return field;
  };
  preference_ = combo(2, "castPreferenceCombo", /*% "Priority" */ qtTrId("settings.cast.preference"));
  preference_->addItem(/*% "Prioritize motion (default)" */ qtTrId("settings.cast.smooth"),
                       static_cast<int>(CastPreference::smooth));
  preference_->addItem(/*% "Prioritize quality" */ qtTrId("settings.cast.quality"),
                       static_cast<int>(CastPreference::quality));
  preference_hint_ = add_note(*sharing_, 3);
  preference_hint_->setObjectName("castPreferenceHint");
  frame_rate_ = combo(5, "castFrameRateCombo", /*% "Frame rate" */ qtTrId("settings.cast.fps"));
  frame_rate_->addItem(/*% "Up to 30 fps (default)" */ qtTrId("settings.cast.fps_30"),
                       static_cast<int>(CastFrameRate::fps_30));
  frame_rate_->addItem(/*% "Up to 60 fps" */ qtTrId("settings.cast.fps_60"),
                       static_cast<int>(CastFrameRate::fps_60));
  sharing_->setRowMinimumHeight(6, 14);
  const int width = std::max({214, preference_->sizeHint().width(), frame_rate_->sizeHint().width()});
  for (auto* field : {preference_, frame_rate_}) field->setMinimumWidth(width);
  sharing_->addWidget(new QLabel(/*% "Video bitrate" */ qtTrId("settings.cast.bitrate"), box), 7, 0);
  bitrate_ = new QLabel(box);
  bitrate_->setObjectName("castVideoBitrate");
  bitrate_->setWordWrap(true);
  bitrate_->setTextFormat(Qt::PlainText);
  sharing_->addWidget(bitrate_, 7, 1, 1, 2);
  bitrate_hint_ = add_note(*sharing_, 8);
  bitrate_hint_->setObjectName("castBitrateHint");
  connect(preference_, &QComboBox::currentIndexChanged, this, [this](int index) {
    if (index < 0) return;
    refresh_sharing_details();
    SettingsPatch patch;
    patch.cast_preference = static_cast<CastPreference>(preference_->currentData().toInt());
    if (save_sharing) save_sharing(patch);
  });
  connect(frame_rate_, &QComboBox::currentIndexChanged, this, [this](int index) {
    if (index < 0) return;
    SettingsPatch patch;
    patch.cast_frame_rate = static_cast<CastFrameRate>(frame_rate_->currentData().toInt());
    if (save_sharing) save_sharing(patch);
  });
  refresh_sharing_details();
}

void CastJoin::set_sharing_settings(CastPreference preference, CastFrameRate frame_rate) {
  const QSignalBlocker block_priority(preference_);
  const QSignalBlocker block_rate(frame_rate_);
  preference_->setCurrentIndex(std::max(0, preference_->findData(static_cast<int>(preference))));
  frame_rate_->setCurrentIndex(std::max(0, frame_rate_->findData(static_cast<int>(frame_rate))));
  refresh_sharing_details();
}

void CastJoin::refresh_sharing_details() {
  const bool quality = preference_->currentData().toInt() == static_cast<int>(CastPreference::quality);
  const auto hint = quality
      ? /*% "Send fewer frames when bandwidth drops to keep text and details clear." */ qtTrId("settings.cast.quality_help")
      : /*% "Keep motion smooth when bandwidth drops. Best for demos and video." */ qtTrId("settings.cast.smooth_help");
  preference_hint_->setText(hint);
  preference_->setAccessibleDescription(hint);
  bitrate_->setText(/*% "Automatic  ·  1080p  %1 Mbps  ·  4K  %2 Mbps" */
      qtTrId("settings.cast.automatic").arg(quality ? 8 : 4).arg(quality ? 16 : 8));
}

bool CastJoin::eventFilter(QObject* object, QEvent* event) {
  if (event->type() == QEvent::StyleChange && (object == input_ || object == name_))
    match_input_panel(*static_cast<QLineEdit*>(object));
  if (event->type() == QEvent::FocusIn) {
    if (auto* field = qobject_cast<QWidget*>(object)) scroll_->ensureWidgetVisible(field, 0, 12);
  }
  if (object == input_ && event->type() == QEvent::KeyPress &&
      static_cast<QKeyEvent*>(event)->matches(QKeySequence::Paste)) {
    paste_invitation();
    return true;
  }
  if (object == input_ && event->type() == QEvent::ContextMenu) input_->selectAll();
  return QWidget::eventFilter(object, event);
}

void CastJoin::changeEvent(QEvent* event) {
  QWidget::changeEvent(event);
  if (event->type() == QEvent::PaletteChange && input_ && name_) {
    // Qt notifies the page before propagating the palette to its descendants.
    QMetaObject::invokeMethod(this, [this] {
      update_prompt_palette(*input_);
      update_prompt_palette(*name_);
    }, Qt::QueuedConnection);
  }
  if ((event->type() == QEvent::PaletteChange || event->type() == QEvent::FontChange)
      && bitrate_hint_) refresh();
}

void CastJoin::focus_entry() {
  if (editable()) input_->setFocus();
  else submit_->setFocus();
}

void CastJoin::paste_invitation() {
  if (!editable()) return;
  input_->setFocus();
  const auto text = (read_clipboard ? read_clipboard() : QApplication::clipboard()->text()).trimmed();
  blank_clipboard_ = text.isEmpty();
  if (!blank_clipboard_) {
    input_->setText(text);
    input_->deselect();
    input_->end(false);
  }
  refresh();
}

bool CastJoin::waiting() const {
  return stage_ == Stage::connecting || stage_ == Stage::pending ||
      stage_ == Stage::deferred || stage_ == Stage::approved;
}

bool CastJoin::editable() const { return !waiting() && stage_ != Stage::watching; }

bool CastJoin::can_rejoin() const {
  return editable() && !previous_.first.isEmpty();
}

void CastJoin::begin() {
  const auto name = name_->text().trimmed();
  if (!editable() || name.isEmpty() || target_.first.isEmpty() || !request) return;
  display(Stage::connecting);
  request(target_.first, name);
}

void CastJoin::withdraw() {
  const auto next = stage_ == Stage::approved || stage_ == Stage::watching ? Stage::left : Stage::cancelled;
  if (cancel) cancel();
  display(next);
}

void CastJoin::settings_hidden() {
  if (waiting()) withdraw();
  else if (stage_ == Stage::watching) auto_hidden_ = false;
}

void CastJoin::set_suspended(bool suspended, QString cause) {
  if (stage_ != Stage::approved && stage_ != Stage::watching) return;
  if (!suspended) cause.clear();
  if (suspended_ == suspended && pause_cause_ == cause) return;
  suspended_ = suspended;
  pause_cause_ = std::move(cause);
  refresh();
}

void CastJoin::display(Stage next) {
  const bool watching = stage_ == Stage::watching;
  if (next == Stage::pending && stage_ != Stage::connecting && stage_ != Stage::deferred) return;
  if (next == Stage::deferred && stage_ != Stage::connecting && stage_ != Stage::pending) return;
  if (next == Stage::approved && (!waiting() || stage_ == Stage::approved)) return;
  if (next == Stage::watching && (!waiting() || suspended_ || stage_ == Stage::deferred)) return;
  suspended_ = false;
  pause_cause_.clear();
  if (next == Stage::watching) previous_ = target_;
  if (next == Stage::interrupted) interrupted_host_ = target_.second;
  if (target_ == previous_ && (next == Stage::removed || next == Stage::declined ||
      next == Stage::wrong_key || next == Stage::ended)) previous_ = {};
  if (next == Stage::ended || next == Stage::left || next == Stage::interrupted)
    input_->clear();
  stage_ = next;
  blank_clipboard_ = false;
  refresh();
  if (next == Stage::watching) {
    // The synchronous hide notification also runs for a deliberate user close.
    window()->hide();
    auto_hidden_ = true;
  } else if (watching) {
    const bool restore = std::exchange(auto_hidden_, false);
    if (restore && !window()->isVisible() && restore_settings &&
        QApplication::applicationState() == Qt::ApplicationActive) restore_settings();
  }
  if (isVisible() && editable()) focus_entry();
}

void CastJoin::refresh() {
  const bool empty = name_->text().trimmed().isEmpty();
  const bool valid = !target_.first.isEmpty();
  const bool bad = !valid && !input_->text().isEmpty();
  input_->setEnabled(editable());
  name_->setEnabled(editable());
  paste_->setEnabled(editable());
  submit_->setDefault(tabs_.currentWidget() == this && !waiting() && !suspended_);
  submit_->setEnabled(!editable() || (valid && !empty));
  auto explain = [this](QLabel* label, const QString& text, bool important) {
    auto colors = palette();
    auto color = colors.color(QPalette::WindowText);
    if (!important) color.setAlphaF(0.72F);
    colors.setColor(QPalette::WindowText, color);
    label->setPalette(colors);
    label->setText(text);
  };
  QString summary = valid ? /*% "Host IP  %1" */ qtTrId("cast.join.host").arg(target_.second)
      : bad ? /*% "Paste the full invitation. Check the IP and key length." */ qtTrId("cast.join.invalid")
            : /*% "An invitation includes the host IP and session key." */ qtTrId("cast.join.description");
  if (blank_clipboard_ && valid)
    summary += /*% "    Clipboard empty. Current invitation kept." */ qtTrId("cast.join.kept");
  if (blank_clipboard_ && input_->text().isEmpty())
    summary = /*% "Clipboard is empty. Copy an invitation first." */ qtTrId("cast.join.empty");
  explain(summary_, summary, valid || bad || blank_clipboard_);
  explain(hint_, empty ? /*% "Enter a name to connect." */ qtTrId("cast.join.required")
                       : /*% "The host will see this name and your IP address." */ qtTrId("cast.join.privacy"), empty);
  explain(preference_hint_, preference_hint_->text(), false);
  explain(bitrate_hint_,
      /*% "Estimates per viewer for motion on a fast connection. Actual rates vary with available bandwidth." */
      qtTrId("settings.cast.bitrate_help"), false);
  rejoin_->setVisible(can_rejoin());
  rejoin_->setEnabled(can_rejoin() && !empty);
  leave_->setVisible(stage_ == Stage::watching && suspended_);

  QString action = /*% "Connect" */ qtTrId("cast.join.connect");
  QString label, detail;
  switch (stage_) {
    case Stage::ready:
      if (can_rejoin()) {
        label = /*% "Last share" */ qtTrId("cast.join.last");
        detail = previous_.second;
      }
      break;
    case Stage::connecting:
      label = /*% "Trying" */ qtTrId("cast.join.trying");
      detail = /*% "Contacting the host…" */ qtTrId("cast.join.contact");
      action = /*% "Cancel" */ qtTrId("cast.join.cancel");
      break;
    case Stage::pending:
      label = /*% "Waiting" */ qtTrId("cast.join.waiting");
      detail = /*% "Request sent. Closing Settings cancels it." */ qtTrId("cast.join.sent");
      action = /*% "Cancel request" */ qtTrId("cast.join.withdraw");
      break;
    case Stage::deferred:
      label = /*% "Waiting" */ qtTrId("cast.join.waiting");
      detail = /*% "The host needs more bandwidth. Your request is still pending." */ qtTrId("cast.join.deferred");
      action = /*% "Cancel request" */ qtTrId("cast.join.withdraw");
      break;
    case Stage::approved:
      label = /*% "Approved" */ qtTrId("cast.join.approved");
      detail = /*% "Waiting for the first frame. Closing Settings will disconnect you." */ qtTrId("cast.join.first_frame");
      action = /*% "Leave" */ qtTrId("cast.viewer.leave");
      break;
    case Stage::watching:
      label = /*% "Viewing" */ qtTrId("cast.join.viewing");
      detail = /*% "Closing Settings won’t stop playback." */ qtTrId("cast.join.active");
      action = /*% "Show viewer" */ qtTrId("cast.join.show");
      break;
    case Stage::left:
      label = /*% "Left" */ qtTrId("cast.join.left");
      detail = previous_.first.isEmpty()
          ? /*% "You can request access again." */ qtTrId("cast.join.left_early")
          : /*% "Last host IP  %1" */ qtTrId("cast.join.last_ip").arg(previous_.second);
      break;
    case Stage::unreachable:
      label = /*% "Failed" */ qtTrId("cast.join.failed");
      detail = /*% "Check that the devices can reach each other and the host is still sharing." */ qtTrId("cast.join.network");
      action = /*% "Retry" */ qtTrId("cast.join.retry");
      break;
    case Stage::wrong_key:
      label = /*% "Key" */ qtTrId("cast.join.key");
      detail = /*% "The key doesn’t match this share. Ask the host to send the current invitation." */ qtTrId("cast.join.mismatch");
      break;
    case Stage::ended:
      label = /*% "Ended" */ qtTrId("cast.join.ended");
      detail = /*% "The host stopped sharing. Ask them to start a new share and send you an invitation." */ qtTrId("cast.join.stopped");
      break;
    case Stage::cancelled:
      label = /*% "Stopped" */ qtTrId("cast.join.cancelled");
      detail = /*% "Request cancelled. You can ask again." */ qtTrId("cast.join.again");
      break;
    case Stage::declined:
      label = /*% "Declined" */ qtTrId("cast.join.declined");
      detail = /*% "The host declined your request. Contact the host first." */ qtTrId("cast.join.decline_help");
      break;
    case Stage::removed:
      label = /*% "Removed" */ qtTrId("cast.join.removed");
      detail = /*% "The host removed you. Contact them before requesting access again." */ qtTrId("cast.join.remove_help");
      break;
    case Stage::expired:
      label = /*% "No reply" */ qtTrId("cast.join.expired");
      detail = /*% "Your request expired. Check with the host before trying again." */ qtTrId("cast.join.timeout");
      action = /*% "Request again" */ qtTrId("cast.join.ask");
      break;
    case Stage::interrupted:
      label = /*% "Offline" */ qtTrId("cast.join.offline");
      detail = /*% "Lost connection to %1. Check your network." */ qtTrId("cast.join.lost").arg(interrupted_host_);
      break;
    case Stage::unsupported:
      label = /*% "Playback" */ qtTrId("cast.join.unsupported");
      detail = /*% "This device cannot play this video format. Ask the host to change the settings." */ qtTrId("cast.join.decoder");
      break;
    case Stage::incompatible:
      label = /*% "Incompatible" */ qtTrId("cast.join.incompatible");
      detail = /*% "Both devices need compatible sharing components. Check the SeriousShot version and installation on both devices." */ qtTrId("cast.join.protocol");
      break;
    case Stage::identity:
      label = /*% "Identity" */ qtTrId("cast.join.identity");
      detail = /*% "Could not verify the host. Confirm the invitation with the host." */ qtTrId("cast.join.unverified");
      break;
  }
  if (suspended_) {
    label = /*% "Paused" */ qtTrId("cast.join.paused");
    if (!pause_cause_.isEmpty()) {
      detail = stage_ == Stage::approved
          ? /*% "%1. Waiting to resume. Closing Settings will disconnect you." */
              qtTrId("cast.join.pause_cause_early").arg(pause_cause_)
          : /*% "%1. Audio and video will resume automatically." */
              qtTrId("cast.join.pause_cause").arg(pause_cause_);
    } else detail = stage_ == Stage::approved
        ? /*% "Low bandwidth. Waiting to resume. Closing Settings will disconnect you." */
            qtTrId("cast.join.suspended_early")
        : /*% "Low bandwidth. Audio and video will resume when bandwidth recovers." */
            qtTrId("cast.join.suspended");
  }
  form_->setRowMinimumHeight(7, label.isEmpty() ? 0 : 14);
  if (submit_->text() != action) submit_->setDown(false);
  submit_->setText(action);
  status_label_->setText(label);
  status_label_->setVisible(!label.isEmpty());
  status_->setText(detail);
  status_->setVisible(!detail.isEmpty());
  // Keep both groups on the same label and control columns in either language.
  int label_width = qtTrId("settings.tab.cast") == QStringLiteral("Cast") ? 68 : 0;
  for (const auto* grid : {form_, sharing_}) {
    for (int row = 2; row < grid->rowCount(); ++row) {
      auto* item = grid->itemAtPosition(row, 0);
      if (item && item->widget()) label_width = std::max(label_width, item->widget()->sizeHint().width());
    }
  }
  form_->setColumnMinimumWidth(0, label_width);
  sharing_->setColumnMinimumWidth(0, label_width);
  // The shared label column can wrap the status onto another line. Invalidate
  // the group's cached height in the outer layout before its next layout pass.
  if (status_->isVisible()) form_->parentWidget()->updateGeometry();
}

}  // namespace hdrshot

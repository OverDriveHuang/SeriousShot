#include "ui/qt/cast_host.hpp"
#include "ui/qt/qt_window_activation_port.hpp"
#include "ui/qt/recording_toolbar_grip.hpp"
#include "ui/qt/toolbar_style.hpp"
#include <QKeyEvent>
#include <QMouseEvent>
#include <atomic>
#include <utility>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>

namespace hdrshot {
static bool dark() { return qApp->palette().color(QPalette::Window).lightness() < 128; }
QFrame* cast_separator(QWidget *parent) {
    auto *line=new QFrame(parent);
    line->setProperty("toolbarSeparator",true);
    line->setFixedSize(toolbar_style::separator_width,toolbar_style::separator_height);
    return line;
}
void describe(QToolButton *b,QString name){ b->setToolTip(name);b->setAccessibleName(name); }
enum class Mark {cast,stop};
class DrawButton final:public QToolButton {
    Mark mark;
public:
    DrawButton(Mark m,QWidget *p,QString tip):QToolButton(p),mark(m) {
        setFixedSize(toolbar_style::button_size,toolbar_style::button_size);
        describe(this,tip);setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        if(m==Mark::cast||m==Mark::stop) {
            setObjectName(m==Mark::cast?"castStart":"castStop");
            setStyleSheet("QToolButton {background:#F5A619;border:1px solid #DB8A08;border-radius:7px;padding:0;}"
                          "QToolButton:hover {background:#FFB937;} QToolButton:pressed {background:#DF910B;}"
                          "QToolButton:focus {border:2px solid #33220B;}"
                          "QToolButton:disabled {background:#9D9D9D;border-color:#9A9A9A;}");
        }
    }
    void paintEvent(QPaintEvent *e) override {
        QToolButton::paintEvent(e);
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);
        p.translate(width()/2.,height()/2.);
        if(isDown()){p.translate(2,2);p.scale(.85,.85);}
        p.translate(-12,-12);
        QColor c("#33220B");
        if(!isEnabled())c.setAlpha(100);
        p.setPen(QPen(c,1.8,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));p.setBrush(Qt::NoBrush);
        QPainterPath a;
        if(mark==Mark::cast){
            a.moveTo(2,8);a.lineTo(2,6);a.quadTo(2,4,4,4);a.lineTo(20,4);
            a.quadTo(22,4,22,6);a.lineTo(22,18);a.quadTo(22,20,20,20);a.lineTo(14,20);
            a.moveTo(2,11);a.cubicTo(7,11,11,15,11,20);
            a.moveTo(2,15.5);a.cubicTo(4.5,15.5,6.5,17.5,6.5,20);p.drawPath(a);
            p.setBrush(c);p.setPen(Qt::NoPen);p.drawEllipse(QPointF(2.6,19.5),1.55,1.55);
        }else if(mark==Mark::stop){
            p.setBrush(c);p.setPen(Qt::NoPen);p.drawRoundedRect(QRectF(5,5,14,14),2,2);
         }
    }
};
QToolButton *tool(QWidget *p,QString label,int w=0) {
    auto *b=new QToolButton(p);b->setText(label);b->setAccessibleName(label);
    b->setCursor(Qt::PointingHandCursor);b->setFixedHeight(toolbar_style::button_size);
    b->setFocusPolicy(Qt::StrongFocus);
    if(w)b->setFixedWidth(w);
    else b->setMinimumWidth(b->fontMetrics().horizontalAdvance(label)+22);
    return b;
}
static void style_action(QPushButton& button, bool deny = false) {
  const bool night = dark();
  button.setFocusPolicy(Qt::StrongFocus);
  button.setCursor(Qt::PointingHandCursor);
  button.setFixedHeight(28);
  if (deny) {
    auto font = button.font();
    font.setWeight(QFont::Medium);
    button.setFont(font);
  }
  button.setStyleSheet(QStringLiteral(
      "QPushButton { border-radius:7px; border:1px solid %1; background:%2; color:%3; padding:0 9px; }"
      "QPushButton:hover {background:%4;} QPushButton:pressed {background:%5;}"
      "QPushButton:focus {border:2px solid %3; outline:none;}"
      "QPushButton:disabled {background:%6; color:%7;}")
      .arg(night ? "#565656" : "#CDCDCD", night ? "#383838" : "#FFFFFF",
           deny ? (night ? "#FF6B6B" : "#D43D3D") : (night ? "#F6F6F6" : "#272727"),
           deny ? (night ? "#60383E" : "#F8DEDE") : (night ? "#525252" : "#E6E6E6"),
           deny ? (night ? "#803D45" : "#EFBFC2") : (night ? "#676767" : "#BEBEBE"),
           night ? "#303030" : "#EDEDED", night ? "#ADADAD" : "#696969"));
}

constexpr int popup_gap = 8;

struct Popup:QFrame {
    static constexpr int inset_x = 16, inset_y = 13, spacing = 10;
    QVBoxLayout *list;
    QLabel *address{}, *copy_hint{};
    QPushButton* copy_button{};
    Popup():QFrame(nullptr,Qt::Tool|Qt::FramelessWindowHint|Qt::WindowStaysOnTopHint){
        setAttribute(Qt::WA_QuitOnClose, false);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_MacAlwaysShowToolWindow);
        auto *outer=new QVBoxLayout(this);outer->setContentsMargins(0,0,0,0);
        auto *body=new QFrame(this);body->setObjectName("castPopup");outer->addWidget(body);
        body->setStyleSheet(QString("QFrame#castPopup {background:%1;border:1px solid %2;border-radius:10px;}"
              "QLabel {background:transparent;color:%3;} QLabel[minor='true'] {color:%4;}"
              "QFrame[divider='true'] {background:%2;border:none;}")
              .arg(dark()?"#282828":"#F7F7F7",dark()?"#515151":"#CDCDCD",
                   dark()?"#F5F5F5":"#252525",dark()?"#C1C1C1":"#5F5F5F"));
        list = new QVBoxLayout(body);
        list->setContentsMargins(inset_x, inset_y, inset_x, inset_y);
        list->setSpacing(spacing);
    }
    void fit_invitation(int room) {
        // A centred two-row bar can leave less than the normal invitation height.
        // Recover the natural height so moving away restores the original padding.
        ensurePolished();
        // At fractional or high DPI the single-line hint can round below
        // the polished font height. Reserve that pixel before trimming gaps.
        for (auto* label : findChildren<QLabel*>()) label->setMinimumHeight(label->fontMetrics().height());
        const int gaps = list->count() - 1;
        const int normal = sizeHint().height() + 2 * (inset_y - list->contentsMargins().top()) +
                           gaps * (spacing - list->spacing());
        const int spaces = gaps + 2;
        const int trim = std::clamp((normal - room + spaces - 1) / spaces, 0, spacing);
        if (list->spacing() == spacing - trim) return;
        list->setContentsMargins(inset_x, inset_y - trim, inset_x, inset_y - trim);
        list->setSpacing(spacing - trim);
    }
    QSize chrome() const {
        ensurePolished();
        const auto margins = list->parentWidget()->contentsMargins() + list->contentsMargins();
        return {margins.left() + margins.right(), margins.top() + margins.bottom()};
    }
    QLabel* label(const QString& text, bool bold = false, bool minor = false) {
        auto* result = new QLabel;
        result->setTextFormat(Qt::PlainText);
        result->setText(text);
        result->setProperty("minor", minor);
        auto font = result->font();
        font.setBold(bold);
        // Follow the platform font and accessibility scaling. A fixed 12 pt
        // address otherwise appears larger than the name on a 9 pt desktop.
        if (minor && font.pointSizeF() > 9) font.setPointSizeF(std::max(9., font.pointSizeF() - 1.));
        if (minor && font.pixelSize() > 12) font.setPixelSize(font.pixelSize() - 1);
        result->setFont(font);
        return result;
    }
    QHBoxLayout *line(){
        auto *r=new QHBoxLayout; r->setSpacing(10);list->addLayout(r);return r;
    }
    void divider(){
        auto *l=new QFrame;l->setProperty("divider",true);l->setFixedHeight(1);list->addWidget(l);
    }
};

QToolButton* make_share_button(QWidget* parent) {
  return new DrawButton(Mark::cast, parent, /*% "Start sharing" */ qtTrId("cast.host.start"));
}

CastHost::CastHost(QtRecordingWindowPort* windows, QtWindowActivationPort* activation)
    : QFrame(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint),
      windows_(windows), activation_(activation), best_effort_(windows && windows->cast_exclusion_best_effort()) {
  setObjectName("castToolbar");
  setAttribute(Qt::WA_QuitOnClose, false);
  setAttribute(Qt::WA_ShowWithoutActivating);
  setAttribute(Qt::WA_MacAlwaysShowToolWindow);
  setAttribute(Qt::WA_TranslucentBackground);
  auto* outer = new QHBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  auto* panel = new QFrame(this);
  outer->addWidget(panel);
  panel->setObjectName("editorToolbar");
  panel->setStyleSheet(recording_toolbar_style(dark()));
  bar_layout_ = new QBoxLayout(QBoxLayout::LeftToRight, panel);
  bar_layout_->setContentsMargins(toolbar_style::horizontal_margin, toolbar_style::vertical_margin,
                                  toolbar_style::horizontal_margin, toolbar_style::vertical_margin);
  bar_layout_->setSpacing(toolbar_style::spacing);
  status_row_ = new QHBoxLayout;
  controls_row_ = new QHBoxLayout;
  for (auto* row : {status_row_, controls_row_}) {
    row->setSpacing(toolbar_style::spacing);
    bar_layout_->addLayout(row);
  }
  grip_ = new RecordingToolbarGrip(panel);
  grip_->setObjectName("castToolbarGrip");
  grip_->origin = [this] { return bar_frame_.topLeft(); };
  grip_->moved = [this](QPoint origin) {
    if (isVisible() && (bar_ticket_ || best_effort_)) place_bar(QRect(origin, bar_frame_.size()), true);
  };
  status_row_->addWidget(grip_);
  auto* divider = cast_separator(panel);
  divider->setObjectName("castGripSeparator");
  status_row_->addWidget(divider);
  stop_button_ = new DrawButton(Mark::stop, panel, /*% "Stop sharing" */ qtTrId("cast.host.stop"));
  // Native tooltips are separate windows outside the protection set.
  stop_button_->setToolTip({});
  connect(stop_button_, &QToolButton::clicked, this, [this] { finish(false); });
  status_row_->addWidget(stop_button_);
  status_row_->addWidget(cast_separator(panel));
  scope_ = new QLabel(panel);
  scope_->setContentsMargins(4, 0, 3, 0);
  status_row_->addWidget(scope_);
  status_row_->addWidget(cast_separator(panel));
  duration_ = new QLabel(panel);
  duration_->setContentsMargins(4, 0, 5, 0);
  status_row_->addWidget(duration_);
  audio_ = new RecordingAudioButtons(panel);
  audio_->requested = [this](RecordingAudioAction action) {
    if (!stopped_ && action.scope == session_scope_ && audio_requested) audio_requested(action);
  };
  audio_->hint_changed = [this] { update_status(); };
  controls_row_->addWidget(audio_);
  controls_row_->addWidget(cast_separator(panel));
  controls_row_->addStretch();
  const auto title = /*% "Invite" */ qtTrId("cast.host.invite");
  english_ = title == "Invite";
  invite_button_ = tool(panel, title, english_ ? 70 : 56);
  people_ = tool(panel, {}, english_ ? 98 : 84);
  pending_ = tool(panel, {}, english_ ? 98 : 84);
  pending_->setStyleSheet("QToolButton {background:#F5A619;border:1px solid #F5A619;border-radius:7px;color:#33220B;}"
                          "QToolButton:focus {border:2px solid #33220B;}"
                          "QToolButton:hover {background:#FFB937;} QToolButton:pressed {background:#DC920F;}");
  invite_button_->setCheckable(true);
  people_->setCheckable(true);
  for (auto* button : {invite_button_, people_, pending_}) controls_row_->addWidget(button);
  connect(invite_button_, &QToolButton::clicked, this, [this] { show_page(page_ == 1 ? 0 : 1); });
  connect(people_, &QToolButton::clicked, this, [this] { show_page(page_ == 2 ? 0 : 2); });
  connect(pending_, &QToolButton::clicked, this, [this] {
    if (page_ != 2 || !scroll_) return show_page(2);
    list_position_ = {};
    scroll_->verticalScrollBar()->setValue(0);
  });
  collapse_.setTimerType(Qt::PreciseTimer);
  collapse_.setSingleShot(true);
  transport_.event_received = [this](const auto& message) { event_from_worker(message); };
  connect(&timer_, &QTimer::timeout, this, [this] {
    if (best_effort_) {
      if (stopped_ || source->closed()) return;
      const QPointer<CastHost> alive(this);
      check_controls();
      if (!alive || stopped_ || source->closed() || !elapsed_.isValid()) return;
    }
    if (clock_.expired(elapsed_.elapsed())) finish(false);
    else refresh();
  });
}

CastHost::~CastHost() {
  shutdown();
  audio_->hint_changed = {};
}

bool CastHost::process_running() const {
  return transport_.process_running();
}

bool CastHost::exclude_control(QWidget& widget, CastWindowRole role) {
  const bool bar = role == CastWindowRole::bar;
  auto& slot = bar ? bar_ticket_ : popup_ticket_;
  const QPointer<CastHost> alive(this);
  const QPointer<QWidget> owner(&widget);
  const QPointer<QWindow> handle = widget.windowHandle();
  const auto current = [&] {
    return alive && owner && !stopped_ && !source->closed() && screen_ && handle &&
        widget.windowHandle() == handle && handle->screen() == screen_ && widget.internalWinId() &&
        (bar || popup_.get() == owner.data());
  };
  if (!current()) return false;
  if (slot) {
    // A valid registration owns the native retries, even if exclusion failed.
    if (slot->native_id == widget.internalWinId()) return true;
    const auto stale = std::exchange(slot, {});
    windows_->unregister_cast_window(*stale);
    if (!current() || slot) return false;
  }
  static std::atomic_uint64_t next{};
  const CastWindowRegistration ticket{session_scope_, attempt_, display_, role, &widget,
                                      std::uintptr_t(widget.internalWinId()), ++next};
  slot = ticket;
  const bool registered = windows_->register_cast_window(ticket, [alive, ticket, bar] {
    if (!alive || alive->stopped_) return;
    auto& binding = bar ? alive->bar_ticket_ : alive->popup_ticket_;
    if (binding != ticket) return;
    if (alive->best_effort_) binding.reset();  // Retired by the adapter. Retry on the next tick.
    else alive->finish(true, QStringLiteral("cast_protection"));
  });
  if (!alive) return false;
  if (!registered) {
    if (slot == ticket) slot.reset();
    return false;
  }
  // Registration can dispatch loss, stop, or even a replacement popup.
  if (slot != ticket) {
    windows_->unregister_cast_window(ticket);
    return false;
  }
  return current() && widget.internalWinId() == ticket.native_id && protect_(&widget) &&
         current() && slot == ticket && widget.internalWinId() == ticket.native_id;
}

bool CastHost::stop_available() const {
  return screen_ && isWindow() && isVisible() && !isMinimized() && internalWinId() &&
         windowHandle() && windowHandle()->isVisible() && stop_button_ && stop_button_->window() == this &&
         stop_button_->isVisible() && stop_button_->isEnabled();
}

void CastHost::check_controls() {
  if (!stop_available()) return finish(true, QStringLiteral("cast_protection"));
  const QPointer<CastHost> alive(this);
  exclude_control(*this, CastWindowRole::bar);
  if (!alive || stopped_ || source->closed()) return;
  if (popup_ && popup_->isVisible())
    exclude_control(*popup_, page_ == 1 ? CastWindowRole::invite : CastWindowRole::list);
  if (alive && !stopped_ && !stop_available()) finish(true, QStringLiteral("cast_protection"));
}

bool CastHost::present(QWidget& widget, CastWindowRole role, QRect geometry) {
  if (stopped_ || !windows_ || !screen_ || !session_scope_ || !attempt_.value || !display_.value ||
      !geometry.isValid() || widget.isVisible()) return false;
  const bool bar = role == CastWindowRole::bar;
  auto& slot = bar ? bar_ticket_ : popup_ticket_;
  if (slot) return false;
  const QPointer<CastHost> alive(this);
  const QPointer<QWidget> owner(&widget);
  const auto current = [&] {
    return alive && owner && !stopped_ && screen_ && !source->closed() && (bar || popup_.get() == owner.data());
  };
  widget.winId();
  if (!current() || !widget.windowHandle()) return false;
  widget.windowHandle()->setScreen(screen_);
  if (!current()) return false;
  if (activation_) {
    activation_->prepare_cast_window(widget);
    if (!current()) return false;
    activation_->set_overlay_geometry(widget, geometry);
  } else {
    widget.setGeometry(geometry);
  }
  if (!current() || slot) return false;
  const QPointer<QWindow> handle = widget.windowHandle();
  if (!handle || handle->screen() != screen_ || !widget.internalWinId() || widget.isVisible()) return false;
  const bool excluded = exclude_control(widget, role);
  const auto usable = [&] {
    if (!current() || !widget.windowHandle() || !widget.internalWinId() ||
        widget.windowHandle()->screen() != screen_) return false;
    return best_effort_ || (excluded && handle && widget.windowHandle() == handle && slot &&
                            widget.internalWinId() == slot->native_id);
  };
  if (!usable() || widget.isVisible()) return false;
  widget.show();
  if (usable() && widget.isVisible()) widget.raise();
  if (usable() && widget.isVisible() && (!best_effort_ || stop_available())) return true;
  if (owner) owner->hide();
  return false;
}

void CastHost::withdraw(QWidget& widget, std::optional<CastWindowRegistration>& slot) {
  const auto ticket = std::exchange(slot, {});
  widget.hide();
  if (ticket && windows_) windows_->unregister_cast_window(*ticket);
}

bool CastHost::prepare_bar(const RecordingSessionState& state, QScreen* screen, QRect selection) {
  if (started_ || !screen || !state.first_frame || !state.attempt || !state.audio_scope) return false;
  const auto& mode = state.first_frame->resolved;
  if (mode.target != RecordingTarget::cast || mode.chroma != RecordingChroma::yuv420 ||
      (mode.format.range == RecordingRange::sdr && mode.format.sdr_gamut != RecordingSdrGamut::bt709))
    return false;
  started_ = true;
  screen_ = screen;
  display_ = mode.selection.display.id;
  session_scope_ = state.audio_scope;
  attempt_ = *state.attempt;
  area_ = screen->availableGeometry().intersected(screen->geometry()).adjusted(6, 6, -6, -6);
  selection_ = selection;
  const auto size = mode.selection.local_pixels;
  format_ = QStringLiteral("%1 × %2  ·  %3").arg(size.width).arg(size.height)
      .arg(mode.format.range == RecordingRange::hdr ? "HDR" : "SDR");
  audio_->display(state, dark());
  arrange_bar();
  refresh();
  if (!present(*this, CastWindowRole::bar, bar_frame_)) return false;
  if (best_effort_) timer_.start(250);  // Stop must work even before the worker is ready.
  return true;
}

void CastHost::update_session(const RecordingSessionState& state, QScreen* screen, QRect selection) {
  if (stopped_ || source->closed() || !state.first_frame) return;
  if (started_) {
    if (state.audio_scope != session_scope_ || state.attempt != attempt_) return;
    if (!screen || screen != screen_ || state.first_frame->resolved.selection.display.id != display_)
      return finish(true, QStringLiteral("cast_protection"));
    audio_->display(state, dark());
    const auto area = screen->availableGeometry().intersected(screen->geometry()).adjusted(6, 6, -6, -6);
    if (area_ != area || selection != selection_) {
      grip_->cancel_drag();
      area_ = area;
      selection_ = selection;
      arrange_bar();
      refresh();
      if (stopped_ || source->closed()) return;
      if (page_ == 2) update_list();
      else place_popup();
    }
    return;
  }
  if (!prepare_bar(state, screen, selection)) return finish(true, QStringLiteral("cast_protection"));
  // The queue was configured by the native sender before its protected IDR.
  // Only the mixer publishes audio revisions, including an initially silent one.
  const auto& mode = state.first_frame->resolved;
  const auto size = mode.selection.local_pixels;
  const bool hdr = mode.format.range == RecordingRange::hdr;
  transport_.host({{size.width, size.height}, hdr ? 10 : 8, 420, hdr ? "pq" : "709",
                   false, true, true}, source);
}

bool CastHost::has_requests() const {
  return std::ranges::any_of(guests_, [](const Guest& guest) { return !guest.watching; });
}

void CastHost::event_from_worker(const QJsonObject& message) {
  if (stopped_ || !started_) return;
  const auto op = message["op"].toString();
  if (op == "end") {
    const auto reason = message["reason"].toString();
    if (reason == "unsafe_audio") return finish(true, QStringLiteral("cast_unsafe_audio"));
    if (reason == "incompatible") return finish(true, QStringLiteral("cast_incompatible"));
    if (reason == "unsupported" && live()) return finish(true, QStringLiteral("cast_video_unsupported"));
    return finish(true, QStringLiteral("cast_network"));
  }
  if (source->closed()) return;
  if (op == "ready") {
    if (live()) return;
    invite_ = message["invite"].toString();
    if (invite_.isEmpty()) return finish(true);
    elapsed_.start();
    timer_.start(250);
    refresh();
    show_page(1);
    if (!stopped_ && ready) ready();
    return;
  }
  if (!live()) return;
  if (op == "invitation") {
    // A new admission address does not start a new capture or reset guests.
    // Keep the protected native popup, focus and manual toolbar placement.
    invite_ = message["invite"].toString();
    if (page_ == 1 && popup_) {
      auto* box = static_cast<Popup*>(popup_.get());
      box->address->setText(parse_cast_invitation(invite_).second);
      box->copy_hint->setText(qtTrId("cast.host.copy_hint"));
      box->copy_button->setText(qtTrId("cast.host.copy"));
      place_popup();
    }
    return;
  }
  const auto now = elapsed_.elapsed();
  if (clock_.expired(now)) return finish(false);
  const auto id = message["id"].toString();
  if (op == "audio_unavailable" || op == "audio_available") {
    audio_unavailable_ = op == "audio_unavailable";
    update_status();
    return;
  }
  const bool stream_event = op == "paused" || op == "resumed";
  const auto update_stream = [&](qint64& generation, QString& paused) {
    const auto next = message["generation"].toInteger();
    if (next <= generation) return false;
    generation = next;
    paused = op == "paused" ? message["reason"].toString(QStringLiteral("bandwidth")) : QString{};
    return true;
  };
  if (id.isEmpty()) {
    if (stream_event && update_stream(media_generation_, paused_)) {
      update_status();
      if (page_ == 2) update_list();
    }
    return;
  }
  const bool pending_before = has_requests();
  auto guest = std::ranges::find(guests_, id, &Guest::id);
  if (op == "request") {
    if (guest != guests_.end()) return;
    guests_.append({id, message["name"].toString(), message["ip"].toString()});
  } else {
    if (guest == guests_.end()) return;
    if (op == "left") {
      guests_.erase(guest);
    } else if (op == "joined" && !guest->watching) {
      guest->watching = true;
      guest->decided = guest->deferred = guest->denying = false;
    } else if ((op == "deferred" || op == "pending") && !guest->watching) {
      const bool deferred = op == "deferred";
      if (deferred == guest->deferred) return;
      guest->deferred = deferred;
      // Capacity feedback resets an approval. It must not re-enable the
      // buttons after Deny was sent but before its matching left event.
      if (!guest->denying) guest->decided = false;
    } else if (stream_event && guest->watching) {
      if (!update_stream(guest->generation, guest->paused)) return;
    } else {
      return;
    }
  }
  clock_.audience(std::ranges::any_of(guests_, &Guest::watching), now);
  refresh();
  if (stopped_ || source->closed()) return;
  if (op == "request") {
    cancel_collapse();
    if (page_ != 2) show_page(2);
    else update_list();
  } else if (page_ == 2) {
    update_list();
    if (pending_before && !has_requests()) arm_collapse(1500);
  }
}

static QString pause_reason(const QString& reason) {
  if (reason == "decoder") return /*% "Decoder busy" */ qtTrId("cast.host.paused_decoder");
  if (reason == "encoder") return /*% "Encoder busy" */ qtTrId("cast.host.paused_encoder");
  return /*% "Low bandwidth" */ qtTrId("cast.host.paused_bandwidth");
}

void CastHost::update_status() {
  if (!started_ || stopped_) return;
  auto text = audio_->hint();
  if (text.isEmpty() && audio_unavailable_) {
    //% "Audio not sent"
    text = qtTrId("cast.host.audio_unavailable");
  }
  if (text.isEmpty()) {
    const auto paused = std::ranges::count_if(guests_, [](const auto& guest) { return !guest.paused.isEmpty(); });
    if (!paused_.isEmpty() || (paused && paused == std::ranges::count_if(guests_, &Guest::watching))) {
      //% "Stream paused"
      text = qtTrId("cast.host.paused");
    } else if (paused) {
      //% "%1 paused"
      text = qtTrId("cast.host.partly_paused").arg(paused);
    }
  }
  scope_->setText(text.isEmpty() ? format_ : text);
  scope_->setAccessibleDescription(audio_unavailable_
      ? /*% "Viewers can’t hear you. Turn audio off and back on to retry." */ qtTrId("cast.host.audio_retry")
      : format_);
}

void CastHost::arrange_bar() {
  // Reserve room for the maximum normal captions, including the hidden
  // request button. Only a change in the usable display can wrap the bar.
  // The same widgets and native protection remain in place in both layouts.
  ensurePolished();
  const auto scope = scope_->fontMetrics();
  const int status_width = 10 + std::max({scope.horizontalAdvance(format_),
      scope.horizontalAdvance(qtTrId("cast.host.audio_unavailable")),
      scope.horizontalAdvance(qtTrId("cast.host.paused")),
      scope.horizontalAdvance(qtTrId("cast.host.partly_paused").arg(888)),
      scope.horizontalAdvance(qtTrId("recording.audio.waiting"))});
  const auto clock = duration_->fontMetrics();
  const int clock_width = 11 + std::max({clock.horizontalAdvance(qtTrId("cast.host.time").arg("88:88:88")),
      clock.horizontalAdvance(qtTrId("cast.host.idle").arg("88:88")),
      clock.horizontalAdvance(qtTrId("cast.host.preparing"))});
  const int count_width = std::max({english_ ? 98 : 84,
      pending_->fontMetrics().horizontalAdvance(qtTrId("cast.host.requests").arg(88)) + 12,
      people_->fontMetrics().horizontalAdvance(qtTrId("cast.host.viewers").arg(88)) + 12});
  const int invite_width = std::max(english_ ? 70 : 56,
      invite_button_->fontMetrics().horizontalAdvance(invite_button_->text()) + 12);
  const int chrome = 2 * (toolbar_style::horizontal_margin + 1);
  const int info = status_width + clock_width + 2 * toolbar_style::button_size +
                   3 * toolbar_style::separator_width + 6 * toolbar_style::spacing;
  const int controls = audio_->width() + toolbar_style::separator_width + invite_width +
                       2 * count_width + 4 * toolbar_style::spacing;
  const bool stacked = chrome + info + toolbar_style::spacing + controls > area_.width();
  bar_layout_->setDirection(stacked ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
  bar_layout_->parentWidget()->setMinimumWidth(stacked ? chrome + std::max(info, controls) : 0);
  const auto alignment = stacked ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter;
  scope_->setAlignment(alignment);
  scope_->setMinimumWidth(status_width);
  scope_->setMaximumWidth(stacked ? QWIDGETSIZE_MAX : status_width);
  duration_->setAlignment(alignment);
  duration_->setMinimumWidth(clock_width);
  invite_button_->setFixedWidth(invite_width);
  people_->setFixedWidth(count_width);
  pending_->setFixedWidth(count_width);
  bar_layout_->invalidate();
  layout()->invalidate();
}

void CastHost::refresh() {
  const auto n = std::ranges::count_if(guests_, &Guest::watching);
  const auto requests = guests_.size() - n;
  people_->setText((n == 1 ? /*% "%1 viewer" */ qtTrId("cast.host.viewer")
                            : /*% "%1 viewers" */ qtTrId("cast.host.viewers")).arg(n));
  pending_->setText((requests == 1 ? /*% "%1 request" */ qtTrId("cast.host.request")
                                   : /*% "%1 requests" */ qtTrId("cast.host.requests")).arg(requests));
  for (auto* b : {people_, pending_}) b->setAccessibleName(b->text());
  const bool anchors_changed = pending_->isHidden() != (requests == 0);
  if (anchors_changed) {
    pending_->setVisible(requests > 0);
    bar_layout_->invalidate();
    layout()->invalidate();
  }
  invite_button_->setEnabled(live());
  people_->setEnabled(live());
  const auto seconds = live() ? clock_.seconds(elapsed_.elapsed()) : 0;
  const auto two = [](qint64 v) { return QString::number(v).rightJustified(2, '0'); };
  const auto time = (seconds >= 3600 ? two(seconds / 3600) + ":" : QString()) +
      two(seconds / 60 % 60) + ":" + two(seconds % 60);
  duration_->setText(!live() ? /*% "Preparing…" */ qtTrId("cast.host.preparing")
      : (n ? /*% "Shared %1" */ qtTrId("cast.host.time")
           : /*% "Ends in %1" */ qtTrId("cast.host.idle")).arg(time));
  update_status();
  // Flush the previous orientation's top-level minimum before changing the
  // native frame. Otherwise Qt clamps the first move to the old wide size.
  bar_layout_->activate();
  layout()->activate();
  const auto size = sizeHint();
  int y = selection_.top() - size.height() - 10;
  if (y < area_.top()) y = selection_.bottom() + 10;
  if (y + size.height() > area_.bottom()) y = area_.top();
  const auto origin = manual_origin_ && screen_ ? screen_->geometry().topLeft() + *manual_origin_
                                               : QPoint(selection_.center().x() - size.width()/2, y);
  place_bar(QRect(origin, size), false, anchors_changed);
}

void CastHost::place_bar(QRect frame, bool dragged, bool anchors_changed) {
  if (stopped_ || !screen_ || source->closed() || !area_.isValid()) return;
  frame.moveLeft(std::clamp(frame.left(), area_.left(),
                            std::max(area_.left(), area_.right() - frame.width() + 1)));
  frame.moveTop(std::clamp(frame.top(), area_.top(),
                           std::max(area_.top(), area_.bottom() - frame.height() + 1)));
  // Even a drag beyond an already clamped edge sets a new preferred position.
  // Changes to the controls or work area only clamp it temporarily.
  if (dragged) manual_origin_ = frame.topLeft() - screen_->geometry().topLeft();
  if (frame == bar_frame_) {
    if (anchors_changed) place_popup();
    return;
  }
  // The embedded Qt view can report its old origin after its native panel moves.
  bar_frame_ = frame;
  const QPointer<CastHost> alive(this);
  const auto ticket = bar_ticket_;
  const auto revision = page_revision_;
  if (activation_ && (ticket || (best_effort_ && isVisible()))) activation_->set_overlay_geometry(*this, frame);
  else setGeometry(frame);
  if (!alive || stopped_ || revision != page_revision_ || frame != bar_frame_) return;
  if (!best_effort_ && (!ticket || ticket != bar_ticket_ || internalWinId() != ticket->native_id)) return;
  place_popup();
}

void CastHost::decide(const QString& id, const QString& action) {
  if (stopped_ || !live() || source->closed() || clock_.expired(elapsed_.elapsed()) ||
      (action != "allow" && action != "deny" && action != "remove")) return;
  for (auto& guest : guests_) {
    if (guest.id != id || guest.decided || guest.watching != (action == "remove") ||
        (guest.deferred && action == "allow")) continue;
    guest.decided = true;
    guest.denying = action == "deny";
    if (scroll_) {
      for (auto* button : scroll_->findChildren<QPushButton*>())
        if (button->property("ticket").toString() == id) button->setEnabled(false);
      // Defer rebuilding a row while its button is dispatching clicked().
      QTimer::singleShot(0, this, [this, revision = list_revision_] {
        if (!stopped_ && revision == list_revision_ && page_ == 2) update_list();
      });
    }
    transport_.send({{"op", action}, {"id", id}});
    return;
  }
}

void CastHost::cancel_collapse() {
  collapse_.stop();
  collapse_.disconnect(this);
  ++timer_revision_;
  deadline_ = {};
}

void CastHost::arm_collapse(int delay) {
  cancel_collapse();
  if (page_ != 2 || !live() || stopped_ || has_requests()) return;
  deadline_ = {session_scope_, page_revision_, timer_revision_, elapsed_.elapsed() + delay};
  connect(&collapse_, &QTimer::timeout, this, [this, deadline = deadline_] {
    expire(deadline, elapsed_.elapsed());
  });
  collapse_.start(delay);
}

void CastHost::expire(Deadline deadline, qint64 now) {
  if (stopped_ || !live() || page_ != 2 || deadline.scope != session_scope_ ||
      deadline.page != page_revision_ || deadline.revision != timer_revision_ || has_requests()) return;
  if (now < deadline.at) {
    collapse_.start(int(deadline.at - now));
    return;
  }
  dismiss_page();
}

bool CastHost::eventFilter(QObject* object, QEvent* event) {
  if (!popup_ || stopped_) return false;
  auto* target = qobject_cast<QWidget*>(object);
  if (!target) return false;
  const auto type = event->type();
  const bool inside = target->window() == popup_.get();
  if (type == QEvent::MouseButtonPress && !inside && target->window() != this) {
    dismiss_page();
    return false;
  }
  if (type == QEvent::KeyPress && (inside || target->window() == this) &&
      static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
    dismiss_page();
    return true;
  }
  if (inside && page_ == 2) {
    if (type == QEvent::FocusIn && scroll_ && scroll_->isAncestorOf(target) &&
        target->property("ticket").isValid()) {
      list_position_ = {};
      scroll_->ensureWidgetVisible(target->parentWidget(), 0, 3);
    }
    if (!has_requests() && (type == QEvent::KeyPress || type == QEvent::MouseButtonPress ||
        type == QEvent::MouseMove || type == QEvent::Wheel || type == QEvent::MouseButtonRelease))
      arm_collapse(5000);
  }
  if (object == popup_.get() && type == QEvent::Close) {
    dismiss_page();
    return true;
  }
  return false;
}

void CastHost::dismiss_page() {
  cancel_collapse();
  ++page_revision_;
  ++list_revision_;
  page_ = 0;
  invite_button_->setChecked(false);
  people_->setChecked(false);
  scroll_ = nullptr;
  list_position_ = {};
  if (auto* previous = popup_.release()) {
    qApp->removeEventFilter(this);
    if (activation_) activation_->watch_outside_menu_clicks({});
    withdraw(*previous, popup_ticket_);
    previous->deleteLater();
  }
}

void CastHost::show_page(int page) {
  // Withdrawing the old native window may dispatch another page request.
  const auto revision = page_revision_ + 1;
  dismiss_page();
  if (!page || stopped_ || !live() || source->closed() || revision != page_revision_) return;
  page_ = page;
  invite_button_->setChecked(page == 1);
  people_->setChecked(page == 2);
  auto* box = new Popup;
  popup_.reset(box);
  if (page == 1) {
    box->setObjectName(QStringLiteral("castInvitation"));
    const auto title = /*% "Invite viewers" */ qtTrId("cast.host.title");
    box->setAccessibleName(title);
    box->list->addWidget(box->label(title, true));
    auto row = [&](QString caption, QString text) {
      auto* line = box->line();
      line->addWidget(box->label(caption, false, true));
      line->addStretch();
      auto* value = box->label(text);
      line->addWidget(value);
      return value;
    };
    box->address = row(/*% "Host IP" */ qtTrId("cast.host.ip"), parse_cast_invitation(invite_).second);
    row(/*% "Session key" */ qtTrId("cast.host.key"), "••••  ••••  ••••");
    box->divider();
    auto* line = box->line();
    auto* hint = box->label(/*% "Copies both IP and key" */ qtTrId("cast.host.copy_hint"), false, true);
    line->addWidget(hint);
    line->addStretch();
    auto* copy = new QPushButton(/*% "Copy invitation" */ qtTrId("cast.host.copy"));
    box->copy_button = copy;
    box->copy_hint = hint;
    style_action(*copy);
    copy->setMinimumWidth(english_ ? 140 : 100);
    line->addWidget(copy);
    connect(copy, &QPushButton::clicked, this, [this, revision] {
      if (stopped_ || page_ != 1 || revision != page_revision_ || !live() || source->closed()) return;
      const QPointer<CastHost> alive(this);
      if (!transport_.invitation_current()) {
        if (alive && !stopped_ && revision == page_revision_) show_copy_result(false);
        return;
      }
      const auto text = invite_;
      auto* clipboard = QApplication::clipboard();
      clipboard->setText(text);
      const bool copied = clipboard->text() == text;
      if (!alive || stopped_ || revision != page_revision_ || invite_ != text) return;
      show_copy_result(copied);
    });
  } else {
    box->setObjectName(QStringLiteral("castAudience"));
    box->setAccessibleName(qtTrId("cast.host.watching"));
    scroll_ = new QScrollArea;
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setStyleSheet(QStringLiteral(
        "QScrollArea, QScrollArea > QWidget > QWidget {background:transparent;}"
        "QScrollBar:vertical {width:9px; border:0; background:transparent;}"
        "QScrollBar::handle:vertical {background:%1;min-height:22px; border-radius:4px;}"
        "QScrollBar::handle:vertical:hover {background:%2;}"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {height:0;}"
        "QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {background:transparent;}")
        .arg(dark() ? "#696969" : "#BEBEBE", dark() ? "#878787" : "#909090"));
    scroll_->setWidgetResizable(true);
    box->list->addWidget(scroll_);
    update_list();
  }
  if (stopped_ || revision != page_revision_ || popup_.get() != box) return;
  const bool shown = present(*box, page == 1 ? CastWindowRole::invite : CastWindowRole::list, popup_geometry());
  if (stopped_ || revision != page_revision_ || popup_.get() != box) return;
  if (!shown) {
    if (best_effort_ && !source->closed() && stop_available()) return dismiss_page();
    return finish(true, QStringLiteral("cast_protection"));
  }
  qApp->installEventFilter(this);
  if (activation_) {
    activation_->watch_outside_menu_clicks([guard = QPointer(this), revision] {
      if (guard && revision == guard->page_revision_) guard->dismiss_page();
    });
  }
  if (page == 2) arm_collapse(5000);
}

void CastHost::update_list() {
  if (page_ != 2 || !popup_ || !scroll_) return;
  const auto revision = ++list_revision_;
  const auto* vertical = scroll_->verticalScrollBar();
  // Follow the bottom during a drag, but keep the pixel offset when replacing
  // rows. A temporary clamp (even to zero) is not a new scroll preference.
  const bool at_bottom = list_position_.bottom && vertical->maximum() > 0;
  const int position = vertical->value() != list_position_.applied || at_bottom
      ? vertical->value() : list_position_.preferred;
  auto* focus = QApplication::focusWidget();
  const bool restore_focus = focus && scroll_->isAncestorOf(focus);
  const auto focused_id = restore_focus ? focus->property("ticket").toString() : QString{};
  const auto focused_action = restore_focus ? focus->objectName() : QString{};
  auto* box = static_cast<Popup*>(popup_.get());
  auto* contents = new QWidget;
  auto* rows = new QVBoxLayout(contents);
  rows->setContentsMargins(0, 0, 5, 0);
  rows->setSpacing(10);
  const auto chrome = box->chrome();
  const int scroll_width = scroll_->verticalScrollBar()->sizeHint().width();
  const int row_width = area_.width() - chrome.width() - rows->contentsMargins().right() - scroll_width;
  if (guests_.empty()) rows->addWidget(box->label(/*% "No viewers yet" */ qtTrId("cast.host.empty")));
  QPushButton* restore = nullptr;
  QPushButton* first = nullptr;
  for (const bool watching : {false, true}) {
    bool header = false;
    for (const auto& guest : std::as_const(guests_)) {
      if (guest.watching != watching) continue;
      if (!header) {
        rows->addWidget(box->label(watching ? /*% "Watching" */ qtTrId("cast.host.watching")
                                             : /*% "Join requests" */ qtTrId("cast.host.pending"), false, true));
        header = true;
      }
      auto* entry = new QWidget(contents);
      rows->addWidget(entry);
      auto* line = new QHBoxLayout(entry);
      line->setSpacing(rows->spacing());
      line->setContentsMargins(0, 0, 0, 0);
      auto* who = new QVBoxLayout;
      line->addLayout(who, 1);
      who->setSpacing(2);
      auto* name = box->label(guest.name, true);
      name->setAccessibleName(guest.name);
      who->addWidget(name);
      who->addWidget(box->label(guest.ip, false, true));
      const auto reason = guest.paused.isEmpty() ? paused_ : guest.paused;
      QString state;
      if (guest.decided) state = /*% "Waiting for confirmation" */ qtTrId("cast.host.confirming");
      else if (guest.deferred) state = /*% "Waiting for bandwidth" */ qtTrId("cast.host.deferred");
      else if (watching && !reason.isEmpty())
        state = /*% "Paused · %1" */ qtTrId("cast.host.paused_reason").arg(pause_reason(reason));
      if (!state.isEmpty()) who->addWidget(box->label(state, false, true));
      auto* actions = new QHBoxLayout;
      line->addLayout(actions);
      actions->setSpacing(10);
      auto add = [&](const QString& title, const QString& action, int width) {
        auto* button = new QPushButton(title);
        button->setObjectName(action);
        button->setProperty("ticket", guest.id);
        button->setAccessibleName(title + QStringLiteral("  ") + guest.name);
        button->setAccessibleDescription(guest.ip + QStringLiteral("  ") + state);
        style_action(*button, action == "deny");
        button->setMinimumWidth(std::max(width, button->fontMetrics().horizontalAdvance(title) + 24));
        button->setEnabled(!guest.decided && !(guest.deferred && action == "allow"));
        if (button->isEnabled()) {
          if (!first) first = button;
          if (guest.id == focused_id && action == focused_action) restore = button;
        }
        actions->addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, revision, id = guest.id, action] {
          if (revision == list_revision_ && page_ == 2) decide(id, action);
        });
      };
      if (watching) add(/*% "Remove" */ qtTrId("cast.host.remove"), "remove", 80);
      else {
        add(/*% "Deny" */ qtTrId("cast.host.deny"), "deny", english_ ? 76 : 70);
        add(/*% "Allow" */ qtTrId("cast.host.allow"), "allow", english_ ? 86 : 98);
      }
      // Leave room for the actual buttons even if a later request adds a
      // scrollbar. Only names elide. Never truncate an address or status.
      entry->ensurePolished();
      const int left = row_width - actions->sizeHint().width() - line->spacing();
      name->setText(name->fontMetrics().elidedText(guest.name, Qt::ElideMiddle, std::clamp(left - 2, 1, 164)));
      if (who->sizeHint().width() > left) {
        line->setDirection(QBoxLayout::TopToBottom);
        line->setSpacing(4);
        name->setText(name->fontMetrics().elidedText(guest.name, Qt::ElideMiddle, std::max(1, row_width - 2)));
      }
    }
  }
  scroll_->setWidget(contents);
  contents->ensurePolished();
  rows->activate();
  box->setMouseTracking(true);
  for (auto* widget : box->findChildren<QWidget*>()) widget->setMouseTracking(true);
  contents->show();
  // setWidget can reset the scrollbar. Seed placement with that actual value
  // so it restores the saved offset without following newly appended rows.
  list_position_ = {position, vertical->value(), false, {}};
  const QPointer<CastHost> alive(this);
  place_popup();
  // Moving the native panel can synchronously dismiss or replace the list.
  if (!alive || stopped_ || revision != list_revision_ || popup_.get() != box || !scroll_) return;
  list_position_.bottom = position > 0 && position == vertical->maximum();
  if (restore_focus && first && box->isActiveWindow()) {
    auto* target = restore ? restore : first;
    const auto saved = list_position_;
    target->setFocus(Qt::OtherFocusReason);
    if (!alive || revision != list_revision_ || !scroll_) return;
    // FocusIn resets the offset for keyboard navigation. Restoring the same
    // action on the same request should instead retain its scroll preference.
    if (restore && QApplication::focusWidget() == target) {
      list_position_ = saved;
      list_position_.focus = target;
    }
    scroll_->ensureWidgetVisible(target->parentWidget(), 0, 3);
  }
}

void CastHost::show_copy_result(bool copied) {
  if (page_ != 1 || !popup_) return;
  auto* box = static_cast<Popup*>(popup_.get());
  box->copy_button->setText(copied ? /*% "Copied" */ qtTrId("cast.host.copied") : qtTrId("cast.host.copy"));
  box->copy_hint->setText(copied ? qtTrId("cast.host.copy_hint")
                                 : /*% "Copy failed. Try again." */ qtTrId("cast.host.copy_failed"));
  place_popup();
}

QRect CastHost::popup_geometry() {
  auto* box = static_cast<Popup*>(popup_.get());
  const int room = std::max(area_.bottom() - bar_frame_.bottom(), bar_frame_.top() - area_.top()) - popup_gap;
  if (scroll_) {
    // Fit the existing viewport as the bar moves. Leave the rows and approvals intact.
    const auto chrome = box->chrome();
    const int capacity = std::max(1, room - chrome.height());
    const auto* contents = scroll_->widget();
    const int height = contents->sizeHint().height();
    const int scrollbar = height > capacity ? scroll_->verticalScrollBar()->sizeHint().width() : 0;
    scroll_->setMinimumWidth(std::min(std::max(1, area_.width() - chrome.width()),
                                      contents->minimumSizeHint().width() + scrollbar));
    scroll_->setFixedHeight(std::min(capacity, height));
  } else {
    box->fit_invitation(room);
  }
  // The inner layout's hint is cached across page updates. Size both layers
  // synchronously or the last row can fall outside the top-level frame.
  box->list->invalidate();
  box->list->activate();
  box->layout()->invalidate();
  box->layout()->activate();
  const auto size = box->sizeHint().expandedTo({english_ ? 435 : 385, 1}).boundedTo(area_.size());
  const auto* anchor = page_ == 1 ? invite_button_ : people_;
  const auto x = bar_frame_.left() + anchor->mapTo(this, QPoint{}).x() + anchor->width() - size.width();
  auto top = bar_frame_.bottom() + 1 + popup_gap;
  if (top + size.height() - 1 > area_.bottom()) top = bar_frame_.top() - popup_gap - size.height();
  return QRect({std::clamp(x, area_.left(), std::max(area_.left(), area_.right() - size.width() + 1)),
                std::max(area_.top(), top)}, size);
}

void CastHost::place_popup() {
  if (stopped_ || !screen_ || !popup_ || source->closed()) return;
  if (best_effort_ ? !popup_->isVisible() : (!bar_ticket_ || !popup_ticket_)) return;
  const QPointer<CastHost> alive(this);
  const auto ticket = popup_ticket_;
  const auto revision = list_revision_;
  auto* vertical = scroll_ ? scroll_->verticalScrollBar() : nullptr;
  // A larger viewport may clamp the scroll range all the way to zero. Only
  // adopt changes made between placements, not the last layout's clamp.
  if (vertical && vertical->value() != list_position_.applied) {
    list_position_.preferred = vertical->value();
    list_position_.bottom = vertical->value() > 0 && vertical->value() == vertical->maximum();
    auto* focus = QApplication::focusWidget();
    list_position_.focus = focus && scroll_->isAncestorOf(focus) && focus->property("ticket").isValid() &&
        !focus->visibleRegion().isEmpty() ? focus : nullptr;
  }
  const auto frame = popup_geometry();
  if (activation_) activation_->set_overlay_geometry(*popup_, frame);
  else popup_->setGeometry(frame);
  if (!alive || stopped_ || revision != list_revision_ || ticket != popup_ticket_ || !scroll_) return;
  vertical->setValue(list_position_.bottom ? vertical->maximum() : list_position_.preferred);
  auto* focus = list_position_.focus.data();
  if (focus && focus == QApplication::focusWidget())
    scroll_->ensureWidgetVisible(focus->parentWidget(), 0, 3);
  list_position_.applied = vertical->value();
}

void CastHost::closeEvent(QCloseEvent* event) {
  finish(false);
  event->accept();
}

void CastHost::finish(bool failed, QString reason) {
  if (stopped_) return;
  if (failed) failure_ = reason.isEmpty() ? QStringLiteral("cast_network") : reason;
  shutdown();
  // Native loss may arrive inside registration or event dispatch. The queue
  // is already closed. Let the host return before the owner tears it down.
  QTimer::singleShot(0, this, [this, failed] { if (stop) stop(failed); });
}

void CastHost::shutdown() {
  if (stopped_) return;
  stopped_ = true;
  grip_->cancel_drag();
  source->close();
  timer_.stop();
  dismiss_page();
  withdraw(*this, bar_ticket_);
  transport_.stop();
  invite_.clear();
  guests_.clear();
}
}  // namespace hdrshot

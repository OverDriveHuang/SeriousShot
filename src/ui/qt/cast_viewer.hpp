#pragma once

#include "ui/qt/cast_view_layout.hpp"

#include <QTimer>
#include <QWidget>
#include <functional>

class QLabel;
class QToolButton;
class QMouseEvent;

namespace hdrshot {

class CastViewer final : public QWidget {
 public:
  CastViewer(QSize video_pixels, bool has_audio, bool can_map);
  QWidget* surface() const { return surface_; }
  CastViewLayout view_layout() const { return layout_; }
  // GUI thread. Install before replaying the initial layout, clear before retirement.
  void set_viewport_query(std::function<QSize()> query);
  void set_has_audio(bool);
  void set_can_map(bool);
  // Return the localized cause for the settings page. Keep window and mute state.
  QString set_suspended(bool suspended, const QString& reason = {});
  void focus_viewer();

  std::function<void(const CastViewLayout&)> view_layout_changed;
  std::function<void(bool)> mute_changed, mapping_changed;
  // Stop playback synchronously and defer deletion until closeEvent returns.
  std::function<void()> leave;

 protected:
  bool eventFilter(QObject*, QEvent*) override;
  void showEvent(QShowEvent*) override;
  void resizeEvent(QResizeEvent*) override;
  void closeEvent(QCloseEvent*) override;
  void changeEvent(QEvent*) override;

 private:
  void refresh_theme();
  int toolbar_top() const;
  void watch_work_area();
  bool over_toolbar(QPointF position) const;
  void track_overlay(QPointF position, bool may_reveal);
  void update_overlay_timer();
  void layout_toolbar();
  void layout_view();
  void toggle_collapsed();
  CastViewLayout measure_picture() const;
  void update_picture(bool force = false);
  void publish_picture(CastViewLayout next, bool force = false);
  void place_picture(const CastViewLayout& base, double scale, QPointF pan);
  void zoom_to(const CastViewLayout& base, QPointF anchor, double scale);
  bool mouse(QWidget*, QMouseEvent*);
  enum class Drag { none, move, pan, resize };

  const QSize pixels_;
  CastViewLayout layout_;
  std::function<QSize()> viewport_query_;
  QWidget *viewport_{}, *surface_{}, *toolbar_{}, *grip_{};
  QWidget *after_zoom_{}, *before_window_{};
  QWidget *before_tone_{}, *before_mute_{}, *before_pin_{};
  QLabel *live_{}, *pause_{};
  QToolButton *fit_{}, *actual_{}, *full_{}, *tone_{}, *mute_{};
  QToolButton *pin_{}, *collapse_{}, *expand_{}, *close_{};
  QTimer reveal_timer_, hide_timer_, screen_timer_;
  QMetaObject::Connection work_area_changed_;
  bool has_audio_, can_map_;
  bool collapsed_{}, fit_mode_{true}, closed_{};
  bool pointer_down_{}, outside_{}, overlay_hovered_{};
  QRect normal_;
  QSize expanded_;
  double pixel_scale_{1.};  // Display pixels per source pixel outside Fit.
  QPointF pan_;
  Drag drag_{Drag::none};
  Qt::Edges edges_;
  QPoint origin_;
  QRect original_;
  QPointF original_pan_;
};

}  // namespace hdrshot

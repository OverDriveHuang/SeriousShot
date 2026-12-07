#pragma once

#include "ports/recording_port.hpp"
#include "test_support.hpp"

#include <QApplication>
#include <QComboBox>
#include <QListView>
#include <QMouseEvent>
#include <QTimer>

namespace hdrshot::recording_test {

class RecordingBackend final : public RecordingPort {
 public:
  void resolve(RecordingQuery query, ResolveCompletion completion) override {
    if (defer_queries) {
      pending.emplace_back(query, std::move(completion));
      return;
    }
    const auto chroma = query.format.chroma_preference == RecordingChromaPreference::prefer_444
        ? RecordingChroma::yuv444 : RecordingChroma::yuv420;
    const bool permission_needed = query.audio.microphone && !microphone_allowed;
    QTimer::singleShot(0, qApp, [query, completion = std::move(completion), chroma, permission_needed] {
      if (permission_needed) {
        completion(query.id, Result<ResolvedRecording, Error>::failure(
            {ErrorCode::permission_denied, "test", Retryability::after_user_action,
             {{"reason", "microphone_permission_required"}}}));
        return;
      }
      answer(query, completion, chroma);
    });
  }

  static void answer(const RecordingQuery& query, const ResolveCompletion& completion, RecordingChroma chroma) {
    auto aligned = query.selection;
    aligned.local_pixels.width &= ~1;
    aligned.local_pixels.height &= ~1;
    completion(query.id, Result<ResolvedRecording, Error>::success({aligned, query.format, chroma, {}, query.audio}));
  }

  void start(RecordingRequest next, EventHandler handler) override {
    request = std::move(next);
    update = std::move(handler);
    if (on_start) on_start();
  }
  void stop_or_cancel(RecordingStop stop) override {
    stopped = stop;
    if (confirm_stops && stop.version) update(stop.attempt, RecordingStopCutoffInstalled{stop.version});
  }
  RecordingPortCapabilities capabilities() const override { return offered; }
  bool request_audio_permission(RecordingAudioSource source, PermissionCompletion completion) override {
    HDRSHOT_CHECK(source == RecordingAudioSource::microphone);
    ++permission_requests;
    permission = std::move(completion);
    return true;
  }
  bool set_paused(RecordingPauseCommand command) override {
    pause_commands.push_back(command);
    return true;
  }

  RecordingPortCapabilities offered;
  bool confirm_stops{true};
  bool microphone_allowed{true};
  int permission_requests{};
  PermissionCompletion permission;
  std::vector<RecordingPauseCommand> pause_commands;
  std::function<void()> on_start;

  bool defer_queries{};
  std::vector<std::pair<RecordingQuery, ResolveCompletion>> pending;
  std::optional<RecordingRequest> request;
  EventHandler update;
  std::optional<RecordingStop> stopped;
};

inline void mouse(QWidget* widget, QEvent::Type type, QPoint point, Qt::MouseButton button,
           Qt::MouseButtons buttons) {
  QMouseEvent event(type, point, widget->mapToGlobal(point), button, buttons, Qt::NoModifier);
  QApplication::sendEvent(widget, &event);
}

inline QWidget* top_level(const char* name) {
  for (auto* widget : QApplication::topLevelWidgets()) {
    if (widget->objectName() == QLatin1String(name)) return widget;
  }
  return nullptr;
}

inline void click_audio_row(QListView& list, int row) {
  const auto point = list.visualRect(list.model()->index(row, 0)).center();
  mouse(list.viewport(), QEvent::MouseButtonPress, point, Qt::LeftButton, Qt::LeftButton);
  mouse(list.viewport(), QEvent::MouseButtonRelease, point, Qt::LeftButton, Qt::NoButton);
  qApp->processEvents();
}

inline void drag(QWidget* surface, QPoint from, QPoint to) {
  mouse(surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
  mouse(surface, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
  QApplication::processEvents();
}

inline QRect global_rect(QWidget* widget) {
  return {widget->mapToGlobal(QPoint{}), widget->size()};
}

inline QListView* visible_menu(QWidget* toolbar) {
  QListView* visible = nullptr;
  for (auto* list : toolbar->findChildren<QListView*>("annotationSizePopupView")) {
    if (!list->isVisible()) continue;
    HDRSHOT_CHECK(!visible);
    visible = list;
  }
  return visible;
}

inline QListView* check_open_menu(QWidget* toolbar, QComboBox* owner) {
  auto* list = visible_menu(toolbar);
  HDRSHOT_CHECK(list && list->model() == owner->model() && list->model()->rowCount() == 2);
  HDRSHOT_CHECK(!list->isWindow() && list->window() == toolbar && !QApplication::activePopupWidget());
  auto* menu = list->parentWidget();
  HDRSHOT_CHECK(menu && !menu->isWindow() && menu->window() == toolbar);
  const auto viewport = list->viewport()->rect();
  const auto first = list->visualRect(list->model()->index(0, 0));
  const auto second = list->visualRect(list->model()->index(1, 0));
  HDRSHOT_CHECK(first.isValid() && second.isValid() && second.top() > first.bottom());
  if (!viewport.contains(first) || !viewport.contains(second))
    qWarning() << owner->objectName() << "menu" << menu->geometry() << "viewport" << viewport
               << "rows" << first << second;
  HDRSHOT_CHECK(viewport.contains(first) && viewport.contains(second));
  HDRSHOT_CHECK(viewport.height() < first.height() + 2 * second.height());
  for (int row = 0; row < owner->count(); ++row)
    HDRSHOT_CHECK(viewport.width() >= list->fontMetrics().horizontalAdvance(owner->itemText(row)));
  return list;
}

}  // namespace hdrshot::recording_test

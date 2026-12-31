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
      (query.target == RecordingTarget::movie ? pending : cast_pending).emplace_back(query, std::move(completion));
      return;
    }
    const auto chroma = query.format.chroma_preference == RecordingChromaPreference::prefer_444
        ? RecordingChroma::yuv444 : RecordingChroma::yuv420;
    QTimer::singleShot(0, qApp, [query, completion = std::move(completion), chroma] {
      answer(query, completion, chroma);
    });
  }

  static void answer(const RecordingQuery& query, const ResolveCompletion& completion, RecordingChroma chroma) {
    auto aligned = query.selection;
    aligned.local_pixels.width &= ~1;
    aligned.local_pixels.height &= ~1;
    completion(query.id, Result<ResolvedRecording, Error>::success({aligned, query.format, chroma, {}, query.audio, query.target, query.cast_settings}));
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
  struct Source {
    RecordingSourceCommand command;
    SourceHandler handler;
    std::uint64_t sequence{};
    std::shared_ptr<RecordingSourceIdentity> identity{std::make_shared<RecordingSourceIdentity>()};
  };
  void publish(std::size_t index, RecordingSourcePhase phase, float peak = 0.f,
               RecordingSourceError error = RecordingSourceError::none,
               std::optional<SessionId> attempt = {}, RecordingClock::time_point at = RecordingClock::now()) {
    auto& source = sources.at(index);
    auto command = source.command;
    auto callback = source.handler;
    if (phase == RecordingSourcePhase::failed) source.identity->invalidate_retry();
    callback({command.scope, command.source, command.generation,
              attempt ? attempt : command.attempt, ++source.sequence, phase, at, peak, error, source.identity});
  }
  bool set_audio_source(RecordingSourceCommand command, SourceHandler handler) override {
    if (!admit_sources) return false;
    sources.push_back({command, std::move(handler)});
    if (!defer_sources && command.enabled) publish(sources.size() - 1, RecordingSourcePhase::active);
    return true;
  }
  bool close_audio_scope(RecordingAudioScope scope, SourceReleased done) override {
    retired.push_back(scope);
    if (defer_release) releases.push_back(std::move(done));
    else done();
    return true;
  }
  bool set_paused(RecordingPauseCommand command) override {
    pause_commands.push_back(command);
    return true;
  }

  RecordingPortCapabilities offered;
  bool confirm_stops{true};
  bool defer_sources{}, defer_release{}, admit_sources{true};
  std::vector<Source> sources;
  std::vector<RecordingAudioScope> retired;
  std::vector<SourceReleased> releases;
  std::vector<RecordingPauseCommand> pause_commands;
  std::function<void()> on_start;

  bool defer_queries{};
  std::vector<std::pair<RecordingQuery, ResolveCompletion>> pending, cast_pending;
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

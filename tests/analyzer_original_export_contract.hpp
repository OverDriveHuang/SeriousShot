#pragma once

#include "original_export_fixture.hpp"
#include "application/export_completion_coordinator.hpp"
#include "ui/qt/analyzer_window.hpp"
#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QThread>
#include <QToolButton>

namespace hdrshot::test {

// Exercise the actual platform controller, including its menu callbacks and
// report path. Only the final file/clipboard handoff is replaced.
template<class Controller>
void analyzer_original_export() {
  SettingsSnapshot settings;
  int submissions = 0;
  bool reject_path = false;
  std::weak_ptr<const ImageMemoryReservation> ticket;
  std::optional<ExportSnapshot> pending;
  ExportCompletionCoordinator::Completed finish;
  Controller controller(*qApp, [&](UiCommand command, ExportSnapshot snapshot,
                                     auto completed, QWidget *) {
    ++submissions;
    ticket = snapshot.memory_reservation;
    if (command == UiCommand::save_default && snapshot.composed_hdr.has_value()) {
      HDRSHOT_CHECK(!ticket.expired());
      if (reject_path)
        completed(ExportCompletionCoordinator::Outcome::failure(
            {ErrorCode::invalid_input, "path_failure", Retryability::after_user_action, {}}));
      else
        completed(ExportWorkflow::cancel(snapshot));
      return false;
    }
    pending = std::move(snapshot);
    finish = std::move(completed);
    return true;
  }, [&] { return settings; }, [](std::string) {}, nullptr);
  auto wait = [](auto ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 12000) {
      QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
      QThread::msleep(5);
    }
    HDRSHOT_CHECK(ready());
  };
  auto image = compact_original(24577, false);
  std::optional<bool> opened;
  controller.open(image.original, [&](auto result) { opened = result && result.value(); });
  wait([&] { return opened.has_value(); });
  HDRSHOT_CHECK(*opened);
  QPointer<AnalyzerWindow> window;
  for (auto *widget : QApplication::topLevelWidgets())
    if (auto *candidate = dynamic_cast<AnalyzerWindow *>(widget)) window = candidate;
  HDRSHOT_CHECK(window && window->isVisible());
  auto *status = window->findChild<QLabel *>("analyzerStatus");
  auto action = [&](const char *button, const char *name) {
    auto *target = window->findChild<QToolButton *>(button);
    HDRSHOT_CHECK(target && target->menu());
    for (auto *item : target->menu()->actions())
      if (item->text() == qtTrId(name)) return item;
    return static_cast<QAction *>(nullptr);
  };
  auto *save = action("analyzerSave", "analyzer.save_original");
  auto *copy = action("analyzerCopy", "analyzer.copy_original");
  auto *report = action("analyzerSave", "analyzer.save_analysis");
  HDRSHOT_CHECK(status && save && copy && report);
  settings.save_format = SaveFormat::ultra_hdr_jpeg;
  save->trigger();
  copy->trigger();
  HDRSHOT_CHECK(!submissions && status->isVisible() && window->isVisible());
  HDRSHOT_CHECK(status->text().contains(qtTrId("capture.export.jpeg_limit")
      .arg(24577).arg(16).arg(24576)));
  HDRSHOT_CHECK(status->text().contains("24577 × 16") && status->text().contains("24576"));
  HDRSHOT_CHECK(status->text().contains("超出 JPEG") && status->text().contains("PNG"));
  settings.save_format = SaveFormat::png_display_p3_dual_range;
  save->trigger();
  HDRSHOT_CHECK(submissions == 1 && ticket.expired());
  HDRSHOT_CHECK(status->isHidden() || status->property("displayError").toBool());
  const auto display = status->isHidden() ? QString{} : status->text();
  HDRSHOT_CHECK(!display.contains("24577 × 16"));
  reject_path = true;
  save->trigger();
  HDRSHOT_CHECK(submissions == 2 && ticket.expired());
  const auto path_error = qtTrId("analyzer.error.module_code")
      .arg("path_failure", QString::fromStdString(to_string(ErrorCode::invalid_input)));
  HDRSHOT_CHECK(status->isVisible() && status->text() ==
                (display.isEmpty() ? path_error : display + QLatin1Char('\n') + path_error));
  HDRSHOT_CHECK(status->text().contains("path_failure") && status->text().contains("invalid_input"));
  const auto failure = status->text();
  reject_path = false;
  save->trigger();
  HDRSHOT_CHECK(submissions == 3 && ticket.expired() && window->isVisible());
  HDRSHOT_CHECK(status->isVisible() && status->text() == failure);
  copy->trigger();
  HDRSHOT_CHECK(submissions == 4 && pending && !ticket.expired());
  HDRSHOT_CHECK(pending->composed_hdr == false && pending->save_format == settings.save_format);
  HDRSHOT_CHECK(pending->frozen_desktop == image.original.frozen_desktop);
  save->trigger();
  HDRSHOT_CHECK(submissions == 4 && status->isVisible() && status->text() == failure);
  finish(ExportCompletionCoordinator::Outcome::success({}));
  pending.reset();
  HDRSHOT_CHECK(ticket.expired() && status->isHidden() == display.isEmpty());
  if (!display.isEmpty())
    HDRSHOT_CHECK(status->property("displayError").toBool() && status->text() == display);

  // Reports have their own dimensions and must remain available under JPEG.
  settings.save_format = SaveFormat::ultra_hdr_jpeg;
  wait([&] {
    if (!pending) report->trigger();
    return pending.has_value();
  });
  HDRSHOT_CHECK(submissions == 5 && !pending->memory_reservation && !pending->composed_hdr);
  HDRSHOT_CHECK(pending->save_format == settings.save_format &&
                pending->selection.desktop_rect.width < 24576);
  finish(ExportCompletionCoordinator::Outcome::success({}));
  controller.shutdown();
}

}  // namespace hdrshot::test

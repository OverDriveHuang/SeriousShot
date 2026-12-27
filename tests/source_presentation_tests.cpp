#include "ui/qt/analyzer_window.hpp"
#include "ui/qt/pinned_screenshot_window.hpp"
#include "ui/qt/source_presentation_controller.hpp"
#include "platform/cpu/cpu_analysis_port.hpp"
#include "test_support.hpp"
#include <QApplication>
#include <QEventLoop>
#include <QExposeEvent>
#include <QMouseEvent>
#include <QLabel>
#include <QMenu>
#include <QPlatformSurfaceEvent>
#include <QTimer>
#include <QToolButton>
#include <QWindow>
#include <algorithm>
#include <cmath>

using namespace hdrshot;
namespace {
void wait(int milliseconds = 85) {
  QEventLoop loop;
  QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
  loop.exec();
}
analysis::Input input() {
  auto source = make_cpu_analysis_source({180,112}, analysis::FloatImage(180*112,{.2f,.3f,.4f,1.f}));
  HDRSHOT_CHECK(source.has_value());
  return {source.value(),1,false};
}
void equal_geometry(const analysis::SourceView &a, const analysis::SourceView &b) {
  HDRSHOT_CHECK(a.target_size == b.target_size);
  HDRSHOT_CHECK_NEAR(a.scale,b.scale,1e-9);
  HDRSHOT_CHECK_NEAR(a.offset_x,b.offset_x,1e-9);
  HDRSHOT_CHECK_NEAR(a.offset_y,b.offset_y,1e-9);
}
void matches_widget(const analysis::SourceView &frame, const AnalyzerSourceView &source) {
  const auto dpr = source.devicePixelRatioF();
  HDRSHOT_CHECK(frame.target_size.width == int(std::lround(source.width()*dpr)));
  HDRSHOT_CHECK(frame.target_size.height == int(std::lround(source.height()*dpr)));
  HDRSHOT_CHECK_NEAR(frame.scale,source.effective_scale()*dpr,1e-9);
  HDRSHOT_CHECK_NEAR(frame.offset_x,source.image_rect().x()*dpr,1e-9);
  HDRSHOT_CHECK_NEAR(frame.offset_y,source.image_rect().y()*dpr,1e-9);
}
struct Hosts {
  analysis::Input image = input();
  std::vector<analysis::SourceView> analyzer_frames, pin_frames;
  int analyses{};
  AnalyzerWindow analyzer{image};
  PinnedScreenshotWindow pin{image,{}};
  Hosts() {
    analyzer.set_request_handler([this](auto) { ++analyses; });
    analyzer.set_present_handler([this](auto frame, auto handle) {
      HDRSHOT_CHECK(handle != 0);
      analyzer_frames.push_back(std::move(frame));
    });
    pin.present_requested = [this](auto frame, auto handle) {
      HDRSHOT_CHECK(handle != 0);
      pin_frames.push_back(std::move(frame));
    };
    analyzer.show();
    pin.show();
    wait(260);
    HDRSHOT_CHECK(!analyzer_frames.empty() && !pin_frames.empty());
  }
};
void display_error_recovery_preserves_other_errors() {
  Hosts hosts;
  auto *analyzer_status=hosts.analyzer.findChild<QLabel *>("analyzerStatus");
  auto *pin_status=hosts.pin.findChild<QLabel *>("pinStatus");
  HDRSHOT_CHECK(analyzer_status && pin_status);
  hosts.analyzer.show_display_error("display unavailable");
  hosts.pin.show_display_error("display unavailable");
  HDRSHOT_CHECK(!analyzer_status->isHidden() && !pin_status->isHidden());
  hosts.analyzer.set_export_busy(false);
  HDRSHOT_CHECK(!analyzer_status->isHidden());
  hosts.analyzer.clear_display_error();
  hosts.pin.clear_display_error();
  HDRSHOT_CHECK(analyzer_status->isHidden() && pin_status->isHidden());
  hosts.analyzer.show_display_error("display unavailable");
  hosts.pin.show_display_error("display unavailable");
  hosts.analyzer.show_error("export failed");
  hosts.pin.show_error("export failed");
  hosts.analyzer.clear_display_error();
  hosts.pin.clear_display_error();
  HDRSHOT_CHECK(!analyzer_status->isHidden() && !pin_status->isHidden());
  HDRSHOT_CHECK(analyzer_status->text()=="export failed" && pin_status->text()=="export failed");
}
void binding_does_not_acknowledge_a_frame() {
  Hosts hosts;
  auto check = [](auto &window, const char *name) {
    auto *status = window.template findChild<QLabel *>(name);
    HDRSHOT_CHECK(status);
    window.show_display_error("frame");
    window.set_display_binding_error("target");
    HDRSHOT_CHECK(status->text().contains("frame") && status->text().contains("target"));
    window.set_display_binding_error({});
    HDRSHOT_CHECK(status->text() == "frame" && status->property("displayError").toBool());
    window.set_display_binding_error("target");
    window.clear_display_error();
    HDRSHOT_CHECK(status->text() == "target" && status->property("displayError").toBool());
    window.set_preflight_error("size");
    window.set_display_binding_error({});
    HDRSHOT_CHECK(status->text() == "size" && !status->property("displayError").toBool());
    window.set_preflight_error({});
    HDRSHOT_CHECK(status->isHidden());
  };
  check(hosts.analyzer, "analyzerStatus");
  check(hosts.pin, "pinStatus");
}
void preflight_and_display_recover_independently() {
  Hosts hosts;
  auto check = [](auto &window, const char *name) {
    auto *status = window.template findChild<QLabel *>(name);
    HDRSHOT_CHECK(status);
    window.show_display_error("presenter");
    window.set_preflight_error("preflight");
    HDRSHOT_CHECK(status->isVisible() && status->text().contains("presenter") &&
                  status->text().contains("preflight"));
    window.clear_display_error();
    HDRSHOT_CHECK(status->isVisible() && status->text() == "preflight");
    window.show_display_error("presenter");
    window.set_preflight_error({});
    HDRSHOT_CHECK(status->isVisible() && status->text() == "presenter");
    window.clear_display_error();
    HDRSHOT_CHECK(status->isHidden());
    window.set_preflight_error("preflight");
    window.show_error("new failure");
    window.set_preflight_error({});
    HDRSHOT_CHECK(status->isVisible() && status->text() == "new failure");
  };
  check(hosts.analyzer, "analyzerStatus");
  check(hosts.pin, "pinStatus");
  auto *status = hosts.analyzer.findChild<QLabel *>("analyzerStatus");
  hosts.analyzer.set_export_busy(true);
  hosts.analyzer.show_error("while exporting");
  hosts.analyzer.set_export_busy(false);
  hosts.analyzer.export_submission_rejected();
  HDRSHOT_CHECK(status->isVisible() && status->text() == "while exporting");
  hosts.analyzer.set_export_busy(true);
  hosts.analyzer.set_export_busy(false);
  hosts.analyzer.export_submission_rejected();
  HDRSHOT_CHECK(status->isHidden());
  hosts.analyzer.set_export_busy(true);
  hosts.analyzer.export_submission_rejected();
  HDRSHOT_CHECK(status->isVisible() && status->text() == qtTrId("analyzer.error.queue_export"));
}
void analyzer_delivery_recovery() {
  Hosts hosts;
  auto &window = hosts.analyzer;
  auto *status = window.findChild<QLabel *>("analyzerStatus");
  auto *save = window.findChild<QToolButton *>("analyzerSave");
  auto *copy = window.findChild<QToolButton *>("analyzerCopy");
  HDRSHOT_CHECK(status && save && copy && save->menu() && !save->menu()->actions().empty());
  int exports = 0;
  window.set_export_handler([&](auto action, auto) {
    HDRSHOT_CHECK(action == analysis::ExportAction::save_original);
    ++exports;
    window.set_export_busy(true);
  });
  window.show_display_error("DISPLAY_FAILED");
  window.set_preflight_error("JPEG too large");
  window.set_preflight_error({});
  save->menu()->actions().back()->trigger();
  window.finish_export(false);
  window.show_error("FILE_WRITE_FAILED");
  HDRSHOT_CHECK(exports == 1 && status->isVisible() && status->text().contains("DISPLAY_FAILED") &&
                status->text().contains("FILE_WRITE_FAILED") && !status->text().contains("JPEG"));
  const auto both = status->text();
  save->click();
  window.finish_export(false);  // Synchronous Save As cancellation.
  window.export_submission_rejected();
  HDRSHOT_CHECK(exports == 2 && status->text() == both);
  save->click();
  window.export_submission_rejected();  // Rejected without a completion.
  HDRSHOT_CHECK(exports == 3 && status->text() == both);
  save->click();
  save->click();
  copy->click();
  HDRSHOT_CHECK(exports == 4 && save->isEnabled() && copy->isEnabled());
  window.finish_export(true);
  HDRSHOT_CHECK(window.isVisible() && status->isVisible() && status->text() == "DISPLAY_FAILED");
  HDRSHOT_CHECK(status->property("displayError").toBool());
  window.clear_display_error();
  HDRSHOT_CHECK(status->isHidden());

  window.show_error("FILE_WRITE_FAILED");
  save->click();
  window.show_display_error("DISPLAY_FAILED");
  window.clear_display_error();
  HDRSHOT_CHECK(status->isVisible() && status->text() == "FILE_WRITE_FAILED");
  window.set_preflight_error("JPEG too large");
  window.finish_export(true);
  HDRSHOT_CHECK(status->isVisible() && status->text() == "JPEG too large");
  window.set_preflight_error({});
  HDRSHOT_CHECK(exports == 5 && status->isHidden() && window.isVisible());
  window.set_export_handler({});
}
void host_geometry_and_options() {
  Hosts hosts;
  // The offscreen screen can clamp the analyzer below the pin's 400px
  // minimum width on first show. Give both actual surfaces a comparable size.
  hosts.analyzer.resize(1400,900);
  wait();
  auto *source = hosts.analyzer.source_widget();
  hosts.pin.resize(source->size());
  wait();
  HDRSHOT_CHECK(hosts.pin.source_view()->size() == source->size());
  for (const auto transform : {AnalyzerSourceTransform{},
                               AnalyzerSourceTransform{false,1.,{13.25,-7.5}},
                               AnalyzerSourceTransform{false,3.75,{-61.5,24.25}}}) {
    source->set_transform(transform);
    hosts.pin.source_view()->set_transform(transform);
    wait();
    const auto analyzer = hosts.analyzer.source_view();
    const auto pin = hosts.pin.presentation_view();
    equal_geometry(analyzer,pin);
    equal_geometry(hosts.analyzer_frames.back(),hosts.pin_frames.back());
    matches_widget(hosts.analyzer_frames.back(),*source);
    HDRSHOT_CHECK(analyzer.settings == pin.settings);
    HDRSHOT_CHECK(!analyzer.operation_overlay && !pin.operation_overlay);
    HDRSHOT_CHECK(bool(hosts.analyzer_frames.back().operation_overlay));
    HDRSHOT_CHECK(!hosts.pin_frames.back().operation_overlay);
  }
}
void optional_marks_clear_and_preserve_report_contract() {
  analysis::SourceView latest;
  int frames = 0;
  AnalyzerWindow window(input());
  auto *source = window.source_widget();
  window.set_present_handler([&](auto frame, auto) {
    latest = std::move(frame);
    ++frames;
  }, EmptyOverlayPolicy::omit);
  window.resize(1280, 800);
  window.show();
  wait(260);
  HDRSHOT_CHECK(frames > 0 && !latest.operation_overlay);
  HDRSHOT_CHECK(source->presentation_overlay_bytes() == 0);
  const auto hover = [&] {
    const auto point = source->local_at({90, 56});
    QMouseEvent move(QEvent::MouseMove, point, point, point, Qt::NoButton,
                     Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(source->presentation_widget(), &move);
  };
  const int before_hover = frames;
  for (int i = 0; i < 100; ++i)
    hover();
  wait();
  HDRSHOT_CHECK(source->transient_visible() && frames == before_hover);
  HDRSHOT_CHECK(source->presentation_overlay_bytes() == 0);

  const auto has_alpha = [](const analysis::UiImage &image) {
    for (std::size_t i = 3; i < image.rgba.size(); i += 4)
      if (image.rgba[i]) return true;
    return false;
  };
  for (int mark = 0; mark < 3; ++mark) {
    const auto before = frames;
    if (mark == 0)
      source->set_mask(AnalyzerSourceMask{QRectF(45, 30, 90, 50), true});
    else if (mark == 1)
      source->set_pins({{1, {90, 56}, 1}});
    else {
      source->set_tools(true, false, false);
      hover();
    }
    wait();
    matches_widget(latest, *source);
    HDRSHOT_CHECK(frames > before && latest.operation_overlay);
    const auto &marks = *latest.operation_overlay;
    HDRSHOT_CHECK(marks.size == latest.target_size && has_alpha(marks));
    const auto bitmap = source->presentation_overlay(source->devicePixelRatioF());
    HDRSHOT_CHECK(std::size_t(bitmap.sizeInBytes()) == marks.rgba.size());
    HDRSHOT_CHECK(std::equal(marks.rgba.begin(), marks.rgba.end(), bitmap.constBits()));
    const auto cached = latest.operation_overlay;
    const auto refresh = frames;
    window.refresh_presentation();
    wait();
    HDRSHOT_CHECK(frames > refresh && latest.operation_overlay == cached);
    auto report = window.report_plan();
    HDRSHOT_CHECK(!report.source_view.operation_overlay);
    HDRSHOT_CHECK(has_alpha(report.overlay) == (mark != 2));
    wait();
    HDRSHOT_CHECK(latest.operation_overlay && latest.operation_overlay->rgba == cached->rgba);
    const auto clearing = frames;
    if (mark == 0)
      source->set_mask({});
    else if (mark == 1)
      source->set_pins({});
    else {
      QEvent leave(QEvent::Leave);
      QApplication::sendEvent(source->presentation_widget(), &leave);
    }
    wait();
    HDRSHOT_CHECK(frames > clearing && !latest.operation_overlay);
    matches_widget(latest, *source);
    HDRSHOT_CHECK(!has_alpha(window.report_plan().overlay));
    wait();
    HDRSHOT_CHECK(!latest.operation_overlay);
  }

  auto *native = source->presentation_surface()->windowHandle();
  HDRSHOT_CHECK(native);
  const auto previous = frames;
  QPlatformSurfaceEvent destroyed(QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
  QApplication::sendEvent(native, &destroyed);
  QEvent dpr(QEvent::DevicePixelRatioChange);
  QApplication::sendEvent(native, &dpr);
  source->zoom_at({35, 30}, 1.2);
  QPlatformSurfaceEvent created(QPlatformSurfaceEvent::SurfaceCreated);
  QApplication::sendEvent(native, &created);
  wait();
  HDRSHOT_CHECK(frames > previous && !latest.operation_overlay);
  matches_widget(latest, *source);

  // A consumer re-attached with the default policy still gets an RGBA bitmap.
  window.set_present_handler([&](auto frame, auto) { latest = std::move(frame); });
  wait();
  HDRSHOT_CHECK(latest.operation_overlay && !has_alpha(*latest.operation_overlay));
}

void batched_refresh_has_no_analysis_or_idle_work() {
  Hosts hosts;
  const auto analyses = hosts.analyses;
  const auto revision = hosts.analyzer.current_request().revision;
  const auto old_analyzer = hosts.analyzer_frames.size(), old_pin = hosts.pin_frames.size();
  for (int i = 0; i < 120; ++i) {
    hosts.analyzer.refresh_presentation();
    hosts.pin.refresh_presentation();
  }
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == old_analyzer);
  HDRSHOT_CHECK(hosts.pin_frames.size() == old_pin);
  wait();
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == old_analyzer+1);
  HDRSHOT_CHECK(hosts.pin_frames.size() == old_pin+1);
  wait(230); // Includes the analyzer's refinement interval.
  HDRSHOT_CHECK(hosts.analyses == analyses);
  HDRSHOT_CHECK(hosts.analyzer.current_request().revision == revision);
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == old_analyzer+1);
  HDRSHOT_CHECK(hosts.pin_frames.size() == old_pin+1);
  QTimer continuous;
  continuous.setInterval(2);
  QObject::connect(&continuous,&QTimer::timeout,&hosts.analyzer,[&] {
    hosts.analyzer.refresh_presentation();
    hosts.pin.refresh_presentation();
  });
  continuous.start();
  wait(100);
  continuous.stop();
  // A trailing-edge debounce would starve every frame until input stopped.
  HDRSHOT_CHECK(hosts.analyzer_frames.size() >= old_analyzer+3);
  HDRSHOT_CHECK(hosts.pin_frames.size() >= old_pin+3);
  HDRSHOT_CHECK(hosts.analyses == analyses);
}
void hidden_dirty_uses_latest_view_on_show() {
  Hosts hosts;
  hosts.analyzer.hide();
  hosts.pin.hide();
  const auto old_analyzer = hosts.analyzer_frames.size(), old_pin = hosts.pin_frames.size();
  hosts.analyzer.source_widget()->set_transform({false,2.75,{31.,-27.}});
  hosts.pin.source_view()->set_transform({false,4.25,{-18.,19.}});
  hosts.analyzer.refresh_presentation();
  hosts.pin.refresh_presentation();
  wait();
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == old_analyzer);
  HDRSHOT_CHECK(hosts.pin_frames.size() == old_pin);
  hosts.analyzer.show();
  hosts.pin.show();
  wait();
  HDRSHOT_CHECK(hosts.analyzer_frames.size() > old_analyzer);
  HDRSHOT_CHECK(hosts.pin_frames.size() > old_pin);
  matches_widget(hosts.analyzer_frames.back(),*hosts.analyzer.source_widget());
  matches_widget(hosts.pin_frames.back(),*hosts.pin.source_view());
}
void native_child_events_represent_both_hosts() {
  Hosts hosts;
  for (bool analyzer : {false,true}) {
    auto *source = analyzer ? hosts.analyzer.source_widget() : hosts.pin.source_view();
    auto &frames = analyzer ? hosts.analyzer_frames : hosts.pin_frames;
    QWidget *owner = analyzer ? static_cast<QWidget *>(&hosts.analyzer) : &hosts.pin;
    auto *surface = source->presentation_surface();
    auto *native = surface->windowHandle();
    HDRSHOT_CHECK(native && owner->windowHandle());
    const auto before = frames.size();
    const auto analyses = hosts.analyses;
    // Real QWindow event routes; these tests never use grab()/render() to
    // accidentally force presentation while checking stale-frame recovery.
    QExposeEvent expose(QRegion(surface->rect()));
    QApplication::sendEvent(native,&expose);
    QApplication::sendEvent(owner->windowHandle(),&expose);
    QEvent dpr(QEvent::DevicePixelRatioChange);
    QApplication::sendEvent(native,&dpr);
    QApplication::sendEvent(surface,&dpr);
    wait();
    HDRSHOT_CHECK(frames.size() == before+1);
    matches_widget(frames.back(),*source);
    HDRSHOT_CHECK(hosts.analyses == analyses);
    const auto before_destroy = frames.size();
    QPlatformSurfaceEvent destroyed(QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed);
    QApplication::sendEvent(native,&destroyed);
    if (analyzer) hosts.analyzer.refresh_presentation(); else hosts.pin.refresh_presentation();
    wait();
    HDRSHOT_CHECK(frames.size() == before_destroy);
    QPlatformSurfaceEvent created(QPlatformSurfaceEvent::SurfaceCreated);
    QApplication::sendEvent(native,&created);
    wait();
    HDRSHOT_CHECK(frames.size() == before_destroy+1);
    matches_widget(frames.back(),*source);
  }
}
void close_cancel_keeps_refresh_and_accepted_close_stops_it() {
  Hosts hosts;
  hosts.analyzer.set_close_confirmation([] { return false; });
  HDRSHOT_CHECK(!hosts.analyzer.close());
  const auto before_cancel = hosts.analyzer_frames.size();
  hosts.analyzer.refresh_presentation();
  wait();
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == before_cancel+1);
  hosts.analyzer.refresh_presentation();
  hosts.pin.refresh_presentation();
  hosts.analyzer.set_close_confirmation([] { return true; });
  HDRSHOT_CHECK(hosts.analyzer.close());
  HDRSHOT_CHECK(hosts.pin.close());
  const auto closed_analyzer = hosts.analyzer_frames.size(), closed_pin = hosts.pin_frames.size();
  hosts.analyzer.refresh_presentation();
  hosts.pin.refresh_presentation();
  wait();
  HDRSHOT_CHECK(hosts.analyzer_frames.size() == closed_analyzer);
  HDRSHOT_CHECK(hosts.pin_frames.size() == closed_pin);
  int calls_after_destroy = 0;
  auto *window = new PinnedScreenshotWindow(hosts.image,{});
  window->present_requested = [&](auto,auto) { ++calls_after_destroy; };
  window->show();
  window->refresh_presentation();
  delete window;
  wait();
  HDRSHOT_CHECK(calls_after_destroy == 0);
}
void pending_updates_during_submit_are_not_lost() {
  QWidget owner;
  auto *source = new AnalyzerSourceView(&owner);
  owner.resize(401,301);
  source->setGeometry(owner.rect());
  source->set_source_size({180,112});
  std::vector<analysis::SourceView> frames;
  bool inject = false;
  auto *controller = new SourcePresentationController(owner,*source,[] {
    SourcePresentationOptions options;
    options.settings.reference_white_nits = 100.;
    options.false_color = true;
    options.mask = {true,analysis::MaskShape::ellipse,{3.,4.,25.,26.}};
    options.mask_outside_factor = .4;
    return options;
  },[&](auto frame,auto) {
    frames.push_back(std::move(frame));
    if (inject) {
      inject = false;
      source->set_transform({false,2.,{11.,12.}});
    }
    return true;
  });
  source->view_changed = [controller] { controller->request_present(); };
  owner.show();
  wait();
  HDRSHOT_CHECK(!frames.empty());
  frames.clear();
  inject = true;
  controller->request_present();
  wait();
  HDRSHOT_CHECK(frames.size() == 2);
  matches_widget(frames.back(),*source);
  HDRSHOT_CHECK(frames.back().settings.reference_white_nits == 100.);
  HDRSHOT_CHECK(frames.back().false_color && frames.back().mask.enabled);
  HDRSHOT_CHECK(frames.back().mask.shape == analysis::MaskShape::ellipse);
  HDRSHOT_CHECK(frames.back().mask_outside_factor == .4);
  source->view_changed = {};
  controller->stop();
}
}
int main(int argc,char **argv) {
  QApplication app(argc,argv);
  app.setQuitOnLastWindowClosed(false);
  return test::run({
    {"display recovery clears its own error without clearing another failure",display_error_recovery_preserves_other_errors},
    {"monitor binding and frame delivery recover independently",binding_does_not_acknowledge_a_frame},
    {"preflight, display and export failures recover independently",preflight_and_display_recover_independently},
    {"analyzer retry preserves outstanding display and preflight errors",analyzer_delivery_recovery},
    {"two host geometry and independent display options",host_geometry_and_options},
    {"optional marks, clear and report contract",optional_marks_clear_and_preserve_report_contract},
    {"same batch merges without analysis or idle polling",batched_refresh_has_no_analysis_or_idle_work},
    {"hidden dirty view replays latest geometry on show",hidden_dirty_uses_latest_view_on_show},
    {"native child expose DPR and surface recreation",native_child_events_represent_both_hosts},
    {"cancel close retains refresh and accepted close cancels pending callback",close_cancel_keeps_refresh_and_accepted_close_stops_it},
    {"refresh during submission presents the latest view",pending_updates_during_submit_are_not_lost}
  });
}

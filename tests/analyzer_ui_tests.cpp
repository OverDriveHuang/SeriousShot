#include "ui/qt/ui_language_runtime.hpp"
#include "domain/analysis/engine.hpp"
#include "domain/color/extended_p3_mapper.hpp"
#include "test_support.hpp"
#include "ui/qt/analyzer_layout.hpp"
#include "ui/qt/analyzer_control_style.hpp"
#include "ui/qt/analyzer_scope_plot.hpp"
#include "ui/qt/analyzer_swatch_panel.hpp"
#include "ui/qt/analyzer_window.hpp"
#include "ui/qt/analyzer_reading_grid.hpp"

#include <QApplication>
#ifdef __APPLE__
#include "macos_native_ui_test_support.hpp"
#endif
#include <QAbstractItemView>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QGuiApplication>
#include <QDateTime>
#include <QDir>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QJsonDocument>
#include <QJsonObject>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QTimer>
#include <QTemporaryFile>
#include <QScreen>
#include <QWindow>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QNativeGestureEvent>
#include <QTouchEvent>
#include <QPainter>
#include <QPointer>
#include <QPointingDevice>
#include <QScrollArea>
#include <QScrollBar>
#include <QToolButton>
#include <QStyleOptionToolButton>
#include <QMenu>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <exception>
#include <iostream>
#include <limits>

namespace {
using namespace hdrshot;
class FixtureSource final : public LinearSource {
public:
  PixelSize size_px() const override { return {180, 112}; }
  std::size_t byte_count() const override { return 180 * 112 * 16; }
  Result<bool, Error> wait_until_ready() const override {
    return Result<bool, Error>::success(true);
  }
  Result<LinearFloatPixels, Error> read_region(PixelRect) const override {
    return Result<LinearFloatPixels, Error>::failure(
        analysis::analysis_error("UI fixture has no readback"));
  }
};
void events() {
  for (int i = 0; i < 5; ++i)
    QApplication::processEvents();
}
void wait_events(int milliseconds) {
  QEventLoop loop;
  QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
  loop.exec();
  events();
}
void mouse(QWidget *target, QEvent::Type type, QPointF local,
           Qt::MouseButton button, Qt::MouseButtons buttons) {
  QMouseEvent e(type, local, QPointF(target->mapToGlobal(local.toPoint())),
                button, buttons, Qt::NoModifier);
  QApplication::sendEvent(target, &e);
  events();
}
void click(QWidget *target, QPointF local) {
  const QPoint global = target->mapToGlobal(local.toPoint());
  QPointer<QWidget> alive(target);
  mouse(target, QEvent::MouseButtonPress, local, Qt::LeftButton,
        Qt::LeftButton);
  // A press handler can replace the card (pair creation does this on the next
  // event turn). Never send a release through a stale test pointer.
  target = alive ? alive.data() : QApplication::widgetAt(global);
  if (target)
    mouse(target, QEvent::MouseButtonRelease,
          target->mapFromGlobal(global), Qt::LeftButton, Qt::NoButton);
}
void drag(QWidget *target, QPointF from, QPointF to) {
  mouse(target, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
  mouse(target, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
  mouse(target, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
}
void key(QWidget *target, int key,
         Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
  QKeyEvent event(QEvent::KeyPress, key, modifiers);
  QApplication::sendEvent(target, &event);
  events();
}
void wheel(QWidget *target, QPointF local, int delta, QPoint pixels = {}) {
  QWheelEvent event(local, QPointF(target->mapToGlobal(local.toPoint())),
                    pixels, QPoint(0, delta), Qt::NoButton, Qt::NoModifier,
                    Qt::NoScrollPhase, false);
  QApplication::sendEvent(target, &event);
  events();
}
template <class T> T *child(AnalyzerWindow &window, const char *name) {
  auto *value = dynamic_cast<T *>(window.findChild<QWidget *>(name));
  HDRSHOT_CHECK(value);
  return value;
}

struct Fixture {
  analysis::FloatImage pixels;
  analysis::Settings cached_settings;
  analysis::FloatImage work;
  int requests{}, work_preparations{};
  analysis::ResultRef last_result;
  AnalyzerWindow window;
  explicit Fixture(bool hdr = true, std::string preferences = {}, const AnalysisDefaults* defaults = nullptr)
      : window({std::make_shared<FixtureSource>(), 1, hdr},
               std::move(preferences), nullptr, defaults) {
    pixels.resize(180 * 112);
    for (int y = 0; y < 112; ++y)
      for (int x = 0; x < 180; ++x) {
        const float u = float(x) / 179, v = float(y) / 111;
        const int band = std::min(5, x / 30);
        const std::array<std::array<float, 3>, 6> colors{{{1, .1f, .07f},
                                                          {1, .8f, .07f},
                                                          {.1f, 1, .12f},
                                                          {.04f, .7f, 1},
                                                          {.15f, .1f, 1},
                                                          {1, .06f, .7f}}};
        const float level = hdr ? (.005f + 6.f * std::pow(1.f - v, 2.f))
                                : (.005f + .995f * (1 - v));
        auto rgb = colors[std::size_t(band)];
        if (y > 84) {
          rgb = {1, 1, 1};
        }
        for (auto &c : rgb)
          c *= y > 84 ? (hdr ? 6.f : 1.f) * u * u : level;
        pixels[std::size_t(y * 180 + x)] = {rgb[0], rgb[1], rgb[2], 1};
      }
    window.set_request_handler([this](analysis::Request request) {
      ++requests;
      if (work.empty() || cached_settings != request.settings) {
        auto next =
            analysis::prepare_work({180, 112}, pixels, request.settings);
        HDRSHOT_CHECK(next.has_value());
        work = std::move(next.value());
        cached_settings = request.settings;
        ++work_preparations;
      }
      auto result = analysis::analyze_cpu({180, 112}, pixels, work, request);
      HDRSHOT_CHECK(result.has_value());
      last_result =
          std::make_shared<analysis::ResultData>(std::move(result.value()));
      window.accept_result(last_result);
    });
    window.set_close_confirmation([] { return true; });
    window.show();
    events();
    display_fixture();
  }
  ~Fixture() {
    // Failure unwinding must not leave a presenter/request callback referring
    // to a test's already-destroyed local counters while native children hide.
    window.set_present_handler({});
    window.set_request_handler({});
    window.set_preferences_changed({});
    window.hide();
  }
  void display_fixture(bool false_color = false) {
    QImage image(180, 112, QImage::Format_RGB32);
    const bool sdr =
        !analysis::is_hdr(window.current_request().settings.working_space);
    for (int y = 0; y < 112; ++y)
      for (int x = 0; x < 180; ++x) {
        analysis::Rgb rgb{pixels[std::size_t(y * 180 + x)][0],
                          pixels[std::size_t(y * 180 + x)][1],
                          pixels[std::size_t(y * 180 + x)][2]};
        if (sdr)
          for (auto &v : rgb)
            v = std::clamp(v, 0., 1.);
        std::array<float, 3> display;
        if (false_color) {
          const auto readout =
              analysis::make_readout(rgb,
                                     {work[std::size_t(y * 180 + x)][0],
                                      work[std::size_t(y * 180 + x)][1],
                                      work[std::size_t(y * 180 + x)][2]},
                                     1, 0, window.current_request().settings);
          const auto p3 = analysis_math::false_color_rgb(
              float(readout.y_nits /
                    window.current_request().settings.reference_white_nits));
          display = analysis::display_srgb(
              {p3.x, p3.y, p3.z}, analysis::WorkingSpace::display_p3_pq);
        } else
          display = analysis::display_srgb(
              rgb, analysis::WorkingSpace::display_p3_pq);
        image.setPixelColor(
            x, y, QColor::fromRgbF(display[0], display[1], display[2]));
      }
    window.set_fixture_image(image);
    events();
  }
  void add_samples() {
    window.add_swatch({20, 20}, 1);
    window.add_swatch({85, 42}, 31);
    window.add_swatch({150, 85}, 101);
    events();
  }
};

void new_inputs_and_preferences() {
  Fixture first;
  HDRSHOT_CHECK(first.window.current_request().settings.working_space ==
                analysis::WorkingSpace::display_p3_pq);
  child<QComboBox>(first.window, "analyzerReferenceWhite")->setCurrentIndex(1);
  child<QComboBox>(first.window, "analyzerBlur")->setCurrentIndex(1);
  child<QComboBox>(first.window, "analyzerHistogramMode")->setCurrentIndex(2);
  child<QCheckBox>(first.window, "analyzerVisible2")->setChecked(false);
  events();
  auto stored = first.window.preferences_json();
  HDRSHOT_CHECK(stored.find("samples") == std::string::npos &&
                stored.find("pixels") == std::string::npos);
  Fixture next(false, stored);
  HDRSHOT_CHECK(next.window.current_request().settings.working_space ==
                analysis::WorkingSpace::display_p3_sdr);
  HDRSHOT_CHECK(next.window.current_request().settings.reference_white_nits ==
                203);
  HDRSHOT_CHECK(next.window.current_request().settings.blur_sigma_px == 0);
  HDRSHOT_CHECK(!next.window.current_request().scopes.vector_visible);
  HDRSHOT_CHECK(next.window.current_request().samples.empty());
  Fixture malformed(true, "{broken");
  HDRSHOT_CHECK(
      malformed.window.current_request().settings.reference_white_nits == 203);
}

void global_defaults_enter_real_windows_without_local_writeback(bool english) {
  AnalysisDefaults d;
  d.hdr_space=analysis::WorkingSpace::bt2020_pq; d.sdr_space=analysis::WorkingSpace::srgb_sdr;
  d.reference_white_nits=100; d.blur_sigma_px=2; d.sample_side=101;
  d.analyzer.selected={false,false,true,false,false,true,false};
  Fixture hdr(true,R"({"version":1,"white":203,"blur":8,"sampleSize":3,"vectorGain":2.5})",&d);
  Fixture sdr(false,{},&d);
  HDRSHOT_CHECK(hdr.window.current_request().settings==analysis_settings(d,true));
  HDRSHOT_CHECK(sdr.window.current_request().settings==analysis_settings(d,false));
  HDRSHOT_CHECK(child<QComboBox>(hdr.window,"analyzerSampleSize")->currentText().contains("101"));
  hdr.window.source_widget()->hover_changed(QPointF(48,38)); events();
  auto* readout=child<AnalyzerReadingGrid>(hdr.window,"analyzerHoverReadout");
  HDRSHOT_CHECK(readout->text().contains("Y · nit") && readout->text().contains("ICtCp I / Ct / Cp"));
  HDRSHOT_CHECK(readout->text().contains("R / G / B · nit") &&
                !readout->text().contains("ITP I / T / P") &&
                !readout->text().contains("Y′"));
  // Linear YRGB includes all four channels. Adding P3 must not enable ITP or Y′.
  child<QCheckBox>(hdr.window,"analyzerReading0")->click(); events();
  HDRSHOT_CHECK(readout->text().startsWith(english ? "Linear P3 · EDR   " : "线性 P3 · EDR   "));
  HDRSHOT_CHECK(readout->text().contains("R / G / B · nit") &&
                !readout->text().contains("ITP I / T / P") &&
                !readout->text().contains("Y′"));
  child<QComboBox>(hdr.window,"analyzerReferenceWhite")->setCurrentIndex(0);
  child<QComboBox>(hdr.window,"analyzerBlur")->setCurrentIndex(0); events();
  const auto prefs=hdr.window.preferences_json();
  const auto object=QJsonDocument::fromJson(QByteArray::fromStdString(prefs)).object();
  HDRSHOT_CHECK(!object.contains("white") && !object.contains("blur") && !object.contains("sampleSize") && !object.contains("readings"));
  Fixture next(true,prefs,&d);
  HDRSHOT_CHECK(next.window.current_request().settings==analysis_settings(d,true));
  HDRSHOT_CHECK(sdr.window.current_request().settings==analysis_settings(d,false));
  HDRSHOT_CHECK(d.reference_white_nits==100 && d.blur_sigma_px==2);
}

void localized_source_footer_and_hover_copy(bool english) {
  Fixture f;
  const QString name = english ? "Linear P3 · EDR" : "线性 P3 · EDR";
  auto *source = f.window.source_widget();
  auto *coord = child<QLabel>(f.window, "analyzerReadingCoordinates");
  const auto initial = source->geometry();
  HDRSHOT_CHECK(coord->text() == name + "　 180 × 112");
  const int height = coord->height();
  source->hover_changed(QPointF(42, 35));
  events();
  HDRSHOT_CHECK(coord->text() == name + "　 42, 35 · 1×1 / 1 px");
  HDRSHOT_CHECK(coord->height() == height && source->geometry() == initial);
  const auto tooltip = child<QWidget>(f.window, "analyzerHoverReadout")->toolTip();
  HDRSHOT_CHECK(tooltip.contains("Y · nit"));
  auto *grid = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
  grid->setFocus(Qt::TabFocusReason);
  key(grid, Qt::Key_A, Qt::ControlModifier);
  HDRSHOT_CHECK(grid->selected_text() == tooltip);
  const auto selected = grid->grab().toImage();
  const auto title = grid->cell_geometry(0, 0).bounds.topLeft() + QPoint(2, 1);
  HDRSHOT_CHECK(selected.pixelColor(title * selected.devicePixelRatio()) == QColor("#6b6b6b"));
  key(grid, Qt::Key_C, Qt::ControlModifier);
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() == tooltip);
  source->hover_changed({});
  events();
  HDRSHOT_CHECK(coord->text() == name + "　 180 × 112");
  HDRSHOT_CHECK(coord->height() == height && source->geometry() == initial);
}

void comparison_grid_columns_and_report(bool english) {
  using Kind = AnalyzerReadingKind;
  const auto name = english ? QString("Linear P3 · EDR") : QString("线性 P3 · EDR");
  const auto title = english ? QString("Mask mean · 100 px") : QString("Mask 平均 · 100 px");
  for (bool hdr : {false, true}) {
    Fixture f(hdr);
    auto *panel = child<QWidget>(f.window, "analyzerSourcePanel");
    auto *source = f.window.source_widget();
    auto *split = child<AnalyzerSplitPane>(f.window, "analyzerTopSplit");
    auto *hover = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
    auto *mask = child<AnalyzerReadingGrid>(f.window, "analyzerMaskReadout");
    auto *heading = child<QLabel>(f.window, "analyzerMaskTitle");
    auto *coord = child<QLabel>(f.window, "analyzerReadingCoordinates");
    const auto toggle = [&](int i, bool on) {
      auto *box = child<QCheckBox>(f.window, qPrintable(QString("analyzerReading%1").arg(i)));
      box->setChecked(on);
    };
    source->mask_changed(AnalyzerSourceMask{QRectF(40, 38, 10, 10), false});
    source->hover_changed(QPointF(45, 42));
    events();
    HDRSHOT_CHECK(heading->isVisible() && heading->text() == title);
    for (bool all : {false, true}) {
      if (all)
        for (int i = 0; i < 7; ++i)
          toggle(i, true);
      events();
      for (int width : {535, 355}) {
        split->set_ratio(double(width) / (split->width() - 12));
        events();
        HDRSHOT_CHECK(panel->width() == width);
        HDRSHOT_CHECK(hover->width() == mask->width());
        HDRSHOT_CHECK(hover->height() == mask->height());
        HDRSHOT_CHECK(hover->y() >= source->geometry().bottom() + 1);
        HDRSHOT_CHECK(hover->geometry().bottom() < coord->y());
        HDRSHOT_CHECK(coord->geometry().bottom() < heading->y());
        HDRSHOT_CHECK(heading->geometry().bottom() < mask->y());
        HDRSHOT_CHECK(panel->rect().contains(mask->geometry()));
        HDRSHOT_CHECK(coord->text().startsWith(name));
        HDRSHOT_CHECK(coord->fontMetrics().horizontalAdvance(coord->text()) <=
                      coord->contentsRect().width());
        auto measured = std::make_shared<analysis::ResultData>(*f.last_result);
        auto &local = measured->samples.at(0).mean;
        local.source_rgb_edr = {.35, -.00001, .9};
        local.work_rgb_nits = {10000., -1234.56, .125};
        local.signal_rgb = {.5, -.0321, .8123};
        local.y_nits = 40.64836;
        local.hue_degrees = 116.34356;
        local.chroma = .1;
        local.perceptual = {51.86415, -.0422, .0852};
        measured->mask_mean = local;
        measured->mask_mean.valid_count = 100;
        measured->mask_mean.hue_degrees.reset();
        measured->mask_mean.chroma = 0.;
        f.window.accept_result(measured);
        const int rows = all ? (hdr ? 6 : 5) : 1;
        HDRSHOT_CHECK(hover->height() == rows * hover->row_height() + 4);
        for (auto *grid : {hover, mask}) {
          const auto &groups = grid->groups();
          HDRSHOT_CHECK(int(groups.size()) == rows);
          HDRSHOT_CHECK(grid->toolTip() == grid->text() && grid->accessibleName() == grid->text());
          const int nit = all ? 2 : 0;
          const auto &n = groups[std::size_t(nit)];
          HDRSHOT_CHECK(n.kind == Kind::linear_nits && n.channels.size() == 4);
          HDRSHOT_CHECK(n.channels[0].value == "40.6484" && n.channels[1].value == "10000.0000");
          HDRSHOT_CHECK(n.channels[2].value == "-1234.5600" && n.channels[3].value == "0.1250");
          if (!all)
            continue;
          HDRSHOT_CHECK(groups[0].heading() == name && groups[0].channels[1].value == "0.0000");
          HDRSHOT_CHECK(groups[1].unit == (hdr ? "PQ" : "sRGB") && groups[1].channels[0].name == "Y′");
          HDRSHOT_CHECK(groups[3].kind == (hdr ? Kind::itp : Kind::lab));
          HDRSHOT_CHECK(groups[3].channels[1].value == "-0.0422");
          if (hdr)
            HDRSHOT_CHECK(groups[4].kind == Kind::ictcp && groups[4].channels[1].value == "-0.0844");
          HDRSHOT_CHECK(groups.back().kind == Kind::hue_chroma);
          HDRSHOT_CHECK(groups.back().channels[0].value == (grid == hover ? "116.3436°" : "—"));
          HDRSHOT_CHECK(groups.back().channels[1].value == (grid == hover ? "0.1000" : "0.0000"));
          const int line = grid->cell_geometry(1, 1).bounds.left();
          const auto merged = grid->cell_geometry(0, 0).bounds;
          HDRSHOT_CHECK(merged.right() == grid->cell_geometry(1, 1).bounds.right());
          const QImage image = grid->grab().toImage();
          const auto at = [&](int row) {
            return image.pixelColor(qRound(line * image.devicePixelRatio()),
                qRound((grid->cell_geometry(row, 0).bounds.top() + 1) * image.devicePixelRatio()));
          };
          HDRSHOT_CHECK(at(0) == analyzer_grid_style::base && at(1) == analyzer_grid_style::rule);
          for (int col = 1; col <= 4; ++col) {
            const auto reference = hover->cell_geometry(2, col);
            for (int row = col == 1 ? 1 : 0; row < 3; ++row) {
              const auto cell = grid->cell_geometry(row, col - int(!row));
              HDRSHOT_CHECK(cell.bounds.x() == reference.bounds.x());
              HDRSHOT_CHECK(cell.number.right() == reference.number.right());
              HDRSHOT_CHECK(cell.decimal_x == reference.decimal_x);
              HDRSHOT_CHECK(cell.label.right() < cell.number.left() &&
                            cell.number.left() < cell.decimal_x);
            }
          }
        }
        const auto dir = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
        if (!dir.isEmpty()) {
          QDir().mkpath(dir);
          const auto suffix = QString("_grid_%1_%2_%3.png").arg(hdr ? "hdr" : "sdr").arg(width).arg(rows);
          HDRSHOT_CHECK(panel->grab().save(dir + "/" +
              QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz") + suffix));
        }
        const auto before = source->geometry();
        const auto live = hover->text();
        const auto report = f.window.report_plan();
        HDRSHOT_CHECK(source->geometry() == before && hover->text() == live);
        HDRSHOT_CHECK(report.source_rect.height == qRound(before.height() * f.window.devicePixelRatioF()));
        const QImage page(report.underlay.rgba.data(), report.underlay.size.width,
                          report.underlay.size.height, QImage::Format_RGBA8888);
        const auto dpr = f.window.devicePixelRatioF();
        const auto crop = [&](QWidget *widget, const QImage &image) {
          const QPointF origin = QPointF(widget->mapTo(&f.window, QPoint())) * dpr;
          return image.copy(QRect(origin.toPoint(), (QSizeF(widget->size()) * dpr).toSize()));
        };
        const auto render = [&] {
          QImage screen(page.size(), QImage::Format_RGBA8888);
          screen.setDevicePixelRatio(dpr);
          screen.fill(Qt::transparent);
          QPainter painter(&screen);
          f.window.render(&painter);
          painter.end();
          return screen;
        };
        const auto screen = render();
        HDRSHOT_CHECK(crop(mask, page) == crop(mask, screen));
        HDRSHOT_CHECK(crop(heading, page) == crop(heading, screen));
        HDRSHOT_CHECK(crop(hover, page) != crop(hover, screen));
        source->hover_changed({});
        const auto idle = render();
        HDRSHOT_CHECK(crop(hover, page) == crop(hover, idle));
        HDRSHOT_CHECK(crop(coord, page) == crop(coord, idle));
        source->hover_changed(QPointF(45, 42));
        events();
        HDRSHOT_CHECK(source->geometry() == before);
      }
    }
    toggle(3, false);
    for (auto *grid : {hover, mask}) {
      HDRSHOT_CHECK(grid->groups().at(1).channels.size() == 3);
      HDRSHOT_CHECK(grid->cell_geometry(1, 1).bounds.x() == grid->cell_geometry(2, 2).bounds.x());
      HDRSHOT_CHECK(!grid->text().contains("Y′"));
    }
    toggle(3, true);
    toggle(1, false);
    for (auto *grid : {hover, mask}) {
      HDRSHOT_CHECK(grid->groups().at(1).kind == Kind::linear_nits);
      HDRSHOT_CHECK(grid->groups().at(2).kind == Kind::luma && grid->text().count("Y′") == 1);
    }
    toggle(0, false);
    HDRSHOT_CHECK(hover->groups().front().kind == Kind::linear_nits &&
                  mask->groups().front().kind == Kind::linear_nits && coord->text().startsWith(name));
    for (int i = 0; i < 7; ++i)
      toggle(i, false);
    events();
    HDRSHOT_CHECK(hover->isHidden() && mask->isHidden() && hover->text().isEmpty() &&
                  mask->text().isEmpty() && hover->height() == 0 && mask->height() == 0);
    HDRSHOT_CHECK(heading->isVisible() && heading->text() == title &&
                  coord->isVisible() && coord->text().startsWith(name));
  }
}

void mask_and_hover_use_independent_linear_means(bool english) {
  AnalysisDefaults d;
  d.analyzer.selected.fill(true);
  Fixture f(false, {}, &d);
  auto *source = f.window.source_widget();
  auto *hover = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
  auto *mask = child<AnalyzerReadingGrid>(f.window, "analyzerMaskReadout");
  auto *heading = child<QLabel>(f.window, "analyzerMaskTitle");
  auto *coord = child<QLabel>(f.window, "analyzerReadingCoordinates");
  const auto invalid = english ? "No valid samples" : "无有效样本";
  // Two black and two white pixels. The nonlinear mean must come from
  // encoding 0.5, rather than averaging the two endpoint codes.
  f.pixels[0] = f.pixels[180] = {0, 0, 0, 1};
  f.pixels[1] = f.pixels[181] = {1, 1, 1, 1};
  f.work.clear();
  source->mask_changed(AnalyzerSourceMask{QRectF(0, 0, 2, 2), false});
  source->hover_changed(QPointF(0, 0));
  events();
  const auto mean = mask->text();
  HDRSHOT_CHECK(heading->text().endsWith(" · 4 px"));
  HDRSHOT_CHECK(mask->groups().at(0).channels.at(0).value == "0.5000");
  HDRSHOT_CHECK(mask->groups().at(1).channels.at(1).value == "0.7354");
  HDRSHOT_CHECK(hover->groups().at(1).channels.at(1).value == "0.0000");
  source->hover_changed(QPointF(1, 0));
  events();
  HDRSHOT_CHECK(hover->groups().at(1).channels.at(1).value == "1.0000" && mask->text() == mean);
  child<QComboBox>(f.window, "analyzerSampleSize")->setCurrentIndex(1);
  source->hover_changed(QPointF(2, 0));
  events();
  HDRSHOT_CHECK(coord->text().endsWith("2, 0 · 3×3 / 2 px") && mask->text() == mean);
  HDRSHOT_CHECK(hover->groups().at(0).channels.at(0).value == "1.0000");
  source->hover_changed(QPointF(8, 8));
  events();
  HDRSHOT_CHECK(hover->text() == invalid && coord->text().endsWith("/ 0 px") && mask->text() == mean);
  source->hover_changed({});
  events();
  HDRSHOT_CHECK(hover->text().isEmpty() && coord->text().endsWith("180 × 112") && mask->text() == mean);
  drag(mask, mask->cell_geometry(0, 1).bounds.center(), mask->cell_geometry(0, 2).bounds.center());
  HDRSHOT_CHECK(mask->selected_text() == "0.5000\t0.5000");
  const auto selected = mask->grab().toImage();
  const auto cell_fill = [&](int row, int col) {
    const auto point = mask->cell_geometry(row, col).bounds.topLeft() + QPoint(3, 1);
    return selected.pixelColor(point * selected.devicePixelRatio());
  };
  HDRSHOT_CHECK(cell_fill(0, 0) == QColor("#252525"));
  HDRSHOT_CHECK(cell_fill(0, 1) == QColor("#6b6b6b"));
  HDRSHOT_CHECK(cell_fill(0, 2) == QColor("#6b6b6b"));
  HDRSHOT_CHECK(cell_fill(0, 3) == QColor("#252525"));
  HDRSHOT_CHECK(cell_fill(1, 0) == QColor("#343434"));
  key(mask, Qt::Key_C, Qt::ControlModifier);
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() == mask->selected_text());
  source->mask_changed(AnalyzerSourceMask{QRectF(1, 0, 1, 2), false});
  HDRSHOT_CHECK(mask->text() == "—" && !heading->text().contains("4 px"));
  HDRSHOT_CHECK(mask->selected_text().isEmpty());
  events();
  HDRSHOT_CHECK(heading->text().endsWith(" · 2 px") && mask->groups().at(0).channels.at(0).value == "1.0000");
  source->mask_changed(AnalyzerSourceMask{QRectF(.1, .1, .1, .1), false});
  events();
  HDRSHOT_CHECK(mask->text() == invalid && heading->text().endsWith(" · 0 px"));
  child<QToolButton>(f.window, "analyzerTool3")->click();
  events();
  HDRSHOT_CHECK(mask->isHidden() && heading->isHidden() && mask->text().isEmpty());
}

void comparison_readouts_follow_one_completion() {
  AnalysisDefaults d;
  d.analyzer.selected.fill(true);
  Fixture f(true, {}, &d);
  auto *source = f.window.source_widget();
  auto *hover = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
  auto *mask = child<AnalyzerReadingGrid>(f.window, "analyzerMaskReadout");
  auto *title = child<QLabel>(f.window, "analyzerMaskTitle");
  auto *coord = child<QLabel>(f.window, "analyzerReadingCoordinates");
  source->mask_changed(AnalyzerSourceMask{QRectF(20, 20, 80, 40), false});
  source->hover_changed(QPointF(45, 42));
  events();
  const auto initial = f.last_result;
  const auto input = hover->groups().at(0).channels[0].value;
  const auto original_mask = mask->text();
  const auto original_hover = hover->text();
  HDRSHOT_CHECK(title->text().endsWith("3200 px"));
  analysis::Request pending;
  f.window.set_request_handler([&](auto request) { pending = request; });
  const auto completed = [&](const analysis::Request &request) {
    auto work = analysis::prepare_work({180, 112}, f.pixels, request.settings);
    HDRSHOT_CHECK(work.has_value());
    auto result = analysis::analyze_cpu({180, 112}, f.pixels, work.value(), request);
    HDRSHOT_CHECK(result.has_value());
    return std::make_shared<analysis::ResultData>(std::move(result.value()));
  };
  source->hover_changed(QPointF(83, 42));
  events();
  const auto earlier = completed(pending);
  source->hover_changed(QPointF(45, 42));
  events();
  const auto latest = completed(pending);
  HDRSHOT_CHECK(coord->text().contains("45, 42") && hover->text() == original_hover);
  f.window.accept_result(earlier);
  HDRSHOT_CHECK(coord->text().contains("83, 42") && hover->text() != original_hover);
  f.window.accept_result(latest);
  f.window.accept_result(earlier);
  HDRSHOT_CHECK(coord->text().contains("45, 42") && hover->text() == original_hover);
  auto *sample = child<QComboBox>(f.window, "analyzerSampleSize");
  sample->setCurrentIndex(1);
  events();
  const auto three = completed(pending);
  sample->setCurrentIndex(0);
  events();
  f.window.accept_result(three);
  HDRSHOT_CHECK(hover->text() == "—" && coord->text().endsWith("180 × 112"));
  HDRSHOT_CHECK(mask->text() == original_mask);
  auto wrong = completed(pending);
  wrong->samples.front().request.respect_mask = false;
  f.window.accept_result(wrong);
  HDRSHOT_CHECK(hover->text() == "—" && mask->text() == original_mask);
  f.window.accept_result(completed(pending));
  HDRSHOT_CHECK(hover->text() == original_hover);
  source->hover_changed({});
  source->hover_changed(QPointF(45, 42));
  HDRSHOT_CHECK(coord->text().endsWith("180 × 112") && hover->text() == "—");
  events();
  f.window.accept_result(completed(pending));
  HDRSHOT_CHECK(hover->text() == original_hover);

  auto *space = child<QComboBox>(f.window, "analyzerWorkingSpace");
  space->setCurrentIndex(3);
  events();
  const auto wide = completed(pending);
  space->setCurrentIndex(1);
  child<QComboBox>(f.window, "analyzerReferenceWhite")->setCurrentIndex(1);
  events();
  const auto sdr = completed(pending);
  f.window.accept_result(wide);
  f.window.accept_result(initial);
  HDRSHOT_CHECK(mask->text() == "—" && hover->text() == "—");
  HDRSHOT_CHECK(mask->height() == hover->height() && hover->height() == 5 * hover->row_height() + 4);
  HDRSHOT_CHECK(!title->text().contains("3200") && coord->text().endsWith("180 × 112"));
  f.window.accept_result(sdr);
  HDRSHOT_CHECK(hover->groups().at(0).channels[0].value == input);
  HDRSHOT_CHECK(mask->groups().at(3).kind == AnalyzerReadingKind::lab);
  HDRSHOT_CHECK(title->text().endsWith("3200 px") && coord->text().contains("45, 42"));
  child<QComboBox>(f.window, "analyzerBlur")->setCurrentIndex(1);
  HDRSHOT_CHECK(mask->text() == "—" && hover->text() == "—");
  events();
  f.window.accept_result(completed(pending));
  HDRSHOT_CHECK(hover->text() != "—" && mask->text() != "—");
  const auto canvas = source->geometry();
  source->gesture_changed(true);
  source->mask_changed(AnalyzerSourceMask{QRectF(10, 12, 10, 20), false});
  HDRSHOT_CHECK(mask->text() == "—" && !title->text().contains("3200"));
  HDRSHOT_CHECK(hover->text().isEmpty() && source->geometry() == canvas);
  events();
  const auto stale_mask = completed(pending);
  source->mask_changed(AnalyzerSourceMask{QRectF(12, 14, 10, 10), false});
  events();
  f.window.accept_result(stale_mask);
  HDRSHOT_CHECK(mask->text() == "—" && !title->text().contains("200"));
  f.window.accept_result(completed(pending));
  HDRSHOT_CHECK(title->text().endsWith("100 px") && mask->text() != "—");
  source->gesture_changed(false);
  events();
  f.window.accept_result(completed(pending));
  HDRSHOT_CHECK(coord->text().endsWith("45, 42 · 1×1 / 0 px"));
  HDRSHOT_CHECK(title->text().endsWith("100 px") && source->geometry() == canvas);
  // Export immediately, before the queued layout pass from a menu toggle.
  child<QCheckBox>(f.window, "analyzerReading6")->setChecked(false);
  const auto plan = f.window.report_plan();
  events();
  HDRSHOT_CHECK(plan.source_rect.height == qRound(source->height() * f.window.devicePixelRatioF()));
}

void comparison_tables_fit_small_screen_with_false_color() {
  auto *screen = QGuiApplication::screens().at(1);
  AnalysisDefaults d;
  d.analyzer.selected.fill(true);
  AnalyzerWindow window({std::make_shared<FixtureSource>(), 1, true}, {}, nullptr, &d);
  window.move(screen->availableGeometry().topLeft());
  (void)window.winId();
  window.windowHandle()->setScreen(screen);
  window.show();
  events();
  window.resize(920, 640);
  child<QComboBox>(window, "analyzerSourceMode")->setCurrentIndex(1);
  window.source_widget()->mask_changed(AnalyzerSourceMask{QRectF(0, 0, 100, 50), false});
  auto *split = child<AnalyzerSplitPane>(window, "analyzerTopSplit");
  split->set_ratio(.01);
  events();
  auto *panel = child<QWidget>(window, "analyzerSourcePanel");
  auto *grid = child<AnalyzerReadingGrid>(window, "analyzerMaskReadout");
  std::cout << "READING_LAYOUT window=" << window.width() << 'x' << window.height()
            << " panel=" << panel->width() << 'x' << panel->height()
            << " canvas=" << window.source_widget()->height() << " mean_end="
            << grid->geometry().bottom() << " row=" << grid->row_height() << std::endl;
  const auto dir = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
  if (!dir.isEmpty()) {
    QDir().mkpath(dir);
    HDRSHOT_CHECK(panel->grab().save(dir + "/" +
        QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz") + "_small_screen.png"));
  }
  HDRSHOT_CHECK(window.height() <= screen->availableGeometry().height() - 32);
  HDRSHOT_CHECK(panel->rect().contains(grid->geometry()));
  HDRSHOT_CHECK(window.source_widget()->height() >= 50);
  HDRSHOT_CHECK(grid->row_height() >= grid->fontMetrics().height());
  window.hide();
}

void comparison_tables_fit_constrained_source() {
  AnalysisDefaults d;
  d.analyzer.selected.fill(true);
  d.sample_side = 101;
  Fixture f(true, {}, &d);
  auto &window = f.window;
  auto *panel = child<QWidget>(window, "analyzerSourcePanel");
  auto *source = window.source_widget();
  auto *hover = child<AnalyzerReadingGrid>(window, "analyzerHoverReadout");
  auto *mean = child<AnalyzerReadingGrid>(window, "analyzerMaskReadout");
  auto *coordinate = child<QLabel>(window, "analyzerReadingCoordinates");
  auto *title = child<QLabel>(window, "analyzerMaskTitle");
  auto *status = child<QLabel>(window, "analyzerStatus");
  window.add_swatch({44, 40}, 101);
  window.add_swatch({68, 43}, 11);
  child<QComboBox>(window, "analyzerSourceMode")->setCurrentIndex(1);
  source->mask_changed(AnalyzerSourceMask{QRectF(0, 0, 180, 112), false});
  source->hover_changed(QPointF(76, 52));
  for (const auto *name : {"analyzerTopSplit", "analyzerBottomSplit", "analyzerMainSplit"})
    child<AnalyzerSplitPane>(window, name)->set_ratio(.01);
  events();
  // Exercise the actual client sizes after the screen cap, independently of
  // the offscreen plugin's desktop size and the test's scale factor.
  window.setMinimumHeight(640);
  for (bool invalid : {false, true}) {
    if (invalid) {
      f.pixels.front()[0] = std::numeric_limits<float>::quiet_NaN();
      f.work.clear();
      source->hover_changed(QPointF(77, 52));
    }
    for (int height : {656, 688, 826}) {
      window.resize(920, height);
      events();
      HDRSHOT_CHECK(window.size() == QSize(920, height));
      HDRSHOT_CHECK(status->isVisible() == invalid);
      HDRSHOT_CHECK(hover->groups().size() == 6 && mean->groups().size() == 6);
      HDRSHOT_CHECK(panel->width() == 350);
      std::cout << "READING_CONSTRAINED height=" << height << " invalid=" << invalid
                << " panel=" << panel->height() << " canvas=" << source->height()
                << " mean_end=" << mean->geometry().bottom() << std::endl;
      HDRSHOT_CHECK(source->height() >= 15);
      HDRSHOT_CHECK(hover->geometry().bottom() < coordinate->y());
      HDRSHOT_CHECK(coordinate->geometry().bottom() < title->y());
      HDRSHOT_CHECK(title->geometry().bottom() < mean->y());
      HDRSHOT_CHECK(panel->contentsRect().contains(mean->geometry()));
      HDRSHOT_CHECK(hover->row_height() >= hover->fontMetrics().height());
      HDRSHOT_CHECK(mean->row_height() >= mean->fontMetrics().height());
      int bottom = -1;
      for (int i = 0; i < panel->layout()->count(); ++i) {
        auto *widget = panel->layout()->itemAt(i)->widget();
        HDRSHOT_CHECK(widget->isVisible() && widget->y() > bottom);
        bottom = widget->geometry().bottom();
      }
    }
  }
}

void fixed_grid_uses_actual_channel_counts() {
  AnalyzerReadings fields;
  fields.selected.fill(true);
  analysis::Readout sample;
  sample.valid_count = 1;
  sample.y_nits = 40.64836;
  sample.work_rgb_nits = {10000., -1234.56, .125};
  sample.hue_degrees = 190.; // Exercise digits in the Hue row, not the undefined-hue dash.
  const auto groups = analyzer_reading_groups(sample, fields,
      analysis::WorkingSpace::display_p3_pq, AnalyzerReadingMode::fixed);
  AnalyzerReadingGrid primary(AnalyzerReadingGrid::Layout::primary);
  AnalyzerReadingGrid fixed(AnalyzerReadingGrid::Layout::fixed);
  for (int w : {215, 272, 292, 503}) {
    primary.resize(w, 36);
    for (const auto &group : groups) {
      primary.set_groups({group});
      const auto first_cell = primary.cell_geometry(0, 1);
      HDRSHOT_CHECK(first_cell.label.bottom() <= first_cell.number.top());
      HDRSHOT_CHECK(first_cell.number.left() < first_cell.decimal_x && first_cell.decimal_x < first_cell.number.right());
      HDRSHOT_CHECK(primary.cell_geometry(0, int(group.channels.size())).bounds.right() == w - 1);
      HDRSHOT_CHECK(!primary.grab().isNull());
      // Render the stacked text without the parent's background. Skip the
      // vertical rule at the start of each channel.
      for (const auto scale : {1.25, 1.75, 2.}) {
        QImage ink(qRound(w * scale), qRound(primary.height() * scale), QImage::Format_ARGB32_Premultiplied);
        ink.setDevicePixelRatio(scale);
        ink.fill(Qt::transparent);
        primary.render(&ink, {}, {}, QWidget::DrawChildren);
        for (int col = 1; col <= int(group.channels.size()); ++col) {
          const auto bounds = primary.cell_geometry(0, col).bounds;
          int first = ink.height(), last = -1;
          for (int y = 0; y < ink.height(); ++y)
            for (int x = qRound((bounds.left() + 2) * scale); x < qRound(bounds.right() * scale); ++x) {
              if (qAlpha(ink.pixel(x, y)) < 64) continue;
              first = std::min(first, y);
              last = std::max(last, y);
            }
          HDRSHOT_CHECK(first > 0 && first < ink.height() / 2 && last > ink.height() / 2 && last < ink.height() - 1);
          if (std::abs(first - (ink.height() - 1 - last)) > qCeil(2 * scale))
            std::cerr << "primary " << group.channels[std::size_t(col - 1)].name.toStdString()
                      << ' ' << group.channels[std::size_t(col - 1)].value.toStdString() << " w=" << w
                      << " scale=" << scale << " margins=" << first << '/' << ink.height() - 1 - last << '\n';
          HDRSHOT_CHECK(std::abs(first - (ink.height() - 1 - last)) <= qCeil(2 * scale));
        }
      }
    }
    fixed.resize(w, 144);
    fixed.set_groups({groups.begin() + 1, groups.end()});
    HDRSHOT_CHECK(fixed.groups().at(1).channels.at(0).value == "40.65");
    for (int col = 1; col <= 4; ++col) {
      const auto a = fixed.cell_geometry(0, col);
      const auto b = fixed.cell_geometry(1, col);
      HDRSHOT_CHECK(a.decimal_x == b.decimal_x && a.number.left() < a.decimal_x);
    }
    HDRSHOT_CHECK(fixed.cell_geometry(0, 1).bounds.width() < fixed.cell_geometry(2, 1).bounds.width());
    HDRSHOT_CHECK(fixed.cell_geometry(2, 1).bounds.width() < fixed.cell_geometry(4, 1).bounds.width());
    HDRSHOT_CHECK(!fixed.grab().isNull());
  }
  fixed.set_groups({});
  HDRSHOT_CHECK(fixed.height() == 0 && fixed.text().isEmpty());
}

void bounded_layout_and_visibility() {
  Fixture f;
  f.add_samples();
  for (const auto size :
       {QSize(920, 640), QSize(1280, 720), QSize(1440, 900)}) {
    f.window.resize(size);
    events();
    for (int bits = 0; bits < 8; ++bits) {
      for (int i = 0; i < 3; ++i)
        child<QCheckBox>(
            f.window, QString("analyzerVisible%1").arg(i).toUtf8().constData())
            ->setChecked(bits & (1 << i));
      events();
      HDRSHOT_CHECK(f.window.size() == size);
      auto *source = child<QWidget>(f.window, "analyzerSourcePanel");
      auto *amplitude = child<QWidget>(f.window, "analyzerAmplitudeSplit");
      if (bits & 3)
        HDRSHOT_CHECK(source->height() == amplitude->height());
      if ((bits & 3) == 3)
        HDRSHOT_CHECK(
            child<QWidget>(f.window, "analyzerWavePanel")->width() ==
            child<QWidget>(f.window, "analyzerHistogramPanel")->width());
      for (const auto name : {"analyzerSourcePanel", "analyzerWavePanel",
                              "analyzerHistogramPanel", "analyzerVectorPanel",
                              "analyzerSwatchesPanel"}) {
        auto *p = child<QWidget>(f.window, name);
        if (!p->isVisible())
          continue;
        const QRect r(p->mapTo(&f.window, QPoint()), p->size());
        HDRSHOT_CHECK(f.window.rect().contains(r));
        HDRSHOT_CHECK(r.width() > 0 && r.height() > 0);
      }
      HDRSHOT_CHECK(f.window.findChildren<QScrollArea *>().size() == 1);
    }
  }
  f.window.clear_swatches();
  for (int i = 0; i < 3; ++i)
    child<QCheckBox>(f.window,
                     QString("analyzerVisible%1").arg(i).toUtf8().constData())
        ->setChecked(false);
  events();
  for (const auto name : {"analyzerMainSplit", "analyzerTopSplit",
                          "analyzerBottomSplit", "analyzerAmplitudeSplit"})
    HDRSHOT_CHECK(
        !child<AnalyzerSplitPane>(f.window, name)->handle()->isVisible());
}

void independent_splitters_cancel_and_keyboard() {
  Fixture f;
  f.add_samples();
  auto *top = child<AnalyzerSplitPane>(f.window, "analyzerTopSplit");
  auto *bottom = child<AnalyzerSplitPane>(f.window, "analyzerBottomSplit");
  const double before = bottom->ratio();
  key(top->handle(), Qt::Key_Right, Qt::ShiftModifier);
  HDRSHOT_CHECK_NEAR(bottom->ratio(), before, 1e-9);
  const auto start = top->ratio();
  mouse(top->handle(), QEvent::MouseButtonPress, top->handle()->rect().center(),
        Qt::LeftButton, Qt::LeftButton);
  mouse(top->handle(), QEvent::MouseMove, QPointF(65, 20), Qt::NoButton,
        Qt::LeftButton);
  key(top->handle(), Qt::Key_Escape);
  HDRSHOT_CHECK_NEAR(top->ratio(), start, 1e-9);
  key(bottom->handle(), Qt::Key_Home);
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchesPanel")->width() >=
                260);
  key(bottom->handle(), Qt::Key_End);
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerVectorPanel")->width() >=
                280);
  HDRSHOT_CHECK(f.window.isVisible());
}

void source_gestures_and_tool_composition() {
  Fixture f;
  auto *source = f.window.source_widget();
  const auto p = source->local_at({70, 50});
  mouse(source, QEvent::MouseMove, p, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(source->transient_visible());
  click(source, p);
  HDRSHOT_CHECK(f.window.current_request().samples.size() == 1); // hover only
  child<QToolButton>(f.window, "analyzerTool1")->click();
  events();
  click(source, p);
  const auto pinned_request = f.window.current_request();
  HDRSHOT_CHECK(std::count_if(pinned_request.samples.begin(),
                              pinned_request.samples.end(),
                              [](const auto &s) { return s.id != 0; }) == 1);
  child<QToolButton>(f.window, "analyzerTool2")->click();
  events();
  const auto count = f.window.current_request().samples.size();
  drag(source, source->local_at({35, 25}), source->local_at({100, 75}));
  HDRSHOT_CHECK(f.window.current_request().mask.enabled);
  HDRSHOT_CHECK(f.window.current_request().samples.size() == count);
  HDRSHOT_CHECK(!child<QToolButton>(f.window, "analyzerTool1")->isChecked());
  child<QToolButton>(f.window, "analyzerTool0")->click();
  events();
  HDRSHOT_CHECK(!child<QToolButton>(f.window, "analyzerTool1")->isChecked());
  HDRSHOT_CHECK(!child<QToolButton>(f.window, "analyzerTool2")->isChecked());
  const auto mask = f.window.current_request().mask;
  drag(source, p, p + QPointF(20, 10));
  HDRSHOT_CHECK(f.window.current_request().mask == mask);
  HDRSHOT_CHECK(!source->transform().fit);
  const auto anchor = source->source_at(p);
  wheel(source, p, 120);
  HDRSHOT_CHECK_NEAR(source->source_at(p).x(), anchor.x(), 1e-6);
  HDRSHOT_CHECK_NEAR(source->source_at(p).y(), anchor.y(), 1e-6);
  const auto pan = source->transform().pan;
  wheel(source, p, 0, QPoint(12, -8));
  HDRSHOT_CHECK(source->transform().pan == pan + QPointF(12, -8));
}

void sample_sizes_and_fixed_mask_independence() {
  Fixture f;
  child<QToolButton>(f.window, "analyzerTool1")->click();
  auto *samples = child<QComboBox>(f.window, "analyzerSampleSize");
  const std::array<int, 6> sizes{1, 3, 5, 11, 31, 101};
  for (int i = 0; i < 6; ++i) {
    samples->setCurrentIndex(i);
    events();
    click(f.window.source_widget(),
          f.window.source_widget()->local_at({90, 55}));
  }
  events();
  const auto r = f.window.current_request();
  int n = 0;
  for (const auto &s : r.samples)
    if (s.id) {
      HDRSHOT_CHECK(s.side == std::uint32_t(sizes[std::size_t(n++)]));
      HDRSHOT_CHECK(!s.respect_mask);
    }
  HDRSHOT_CHECK(n == 6);
  const auto bounds = f.window.source_widget()->sample_bounds({0, 0}, 101);
  HDRSHOT_CHECK(bounds == QRectF(0, 0, 51, 51));
}

std::vector<analysis::SampleRequest> fixed_samples(const AnalyzerWindow &window) {
  auto samples = window.current_request().samples;
  std::erase_if(samples, [](const auto &s) { return s.id == 0; });
  return samples;
}

void picker_hits_visible_marks_only() {
  AnalyzerSourceView source;
  source.resize(320, 240);
  source.set_source_size({201, 201});
  source.set_transform({false, 1., {}});
  source.set_tools(true, false, false);
  source.show();
  auto *surface = source.presentation_surface();
  events();
  const QPointF center(160, 120);
  const auto check = [&](QPointF point, Qt::CursorShape expected) {
    mouse(surface, QEvent::MouseMove, point, Qt::NoButton, Qt::NoButton);
    HDRSHOT_CHECK(source.cursor().shape() == expected);
    HDRSHOT_CHECK(surface->cursor().shape() == expected);
  };
  source.set_pins({{42, {100, 100}, 1}});
  const auto retained = source.retained_overlay(2.);
  check(center + QPointF(0, -13), Qt::SizeAllCursor); // hollow cap
  check(center + QPointF(0, 3), Qt::SizeAllCursor);
  check(center + QPointF(0, 3.01), Qt::CrossCursor);
  const double label_right = 9 + source.fontMetrics().horizontalAdvance("#42") + 6;
  check(center + QPointF(label_right + .1, -11), Qt::CrossCursor);
  check(center + QPointF(label_right - .1, -11), Qt::SizeAllCursor);
  // Compare the cap, far from the ordinary picker cross at the label.
  const QRect cap(310, 201, 20, 20);
  HDRSHOT_CHECK(source.presentation_overlay(2.).copy(cap) != retained.copy(cap));
  HDRSHOT_CHECK(source.retained_overlay(2.) == retained);
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(surface, &leave);
  HDRSHOT_CHECK(source.cursor().shape() == Qt::CrossCursor);
  HDRSHOT_CHECK(source.presentation_overlay(2.) == retained);

  // The ordinary yellow box remains through exactly four DIPs. A true
  // drag only previews the original pin, even when over another pin.
  source.set_sample_size(31);
  source.set_pins({{42, {100, 100}, 1}, {43, {110, 100}, 1}});
  int moves = 0;
  source.pin_moved = [&](std::uint64_t id, QPoint pixel) {
    HDRSHOT_CHECK(id == 42);
    ++moves;
    source.set_pins({{id, pixel, 1}, {43, {110, 100}, 1}});
  };
  mouse(surface, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
  HDRSHOT_CHECK(QWidget::mouseGrabber() == &source);
  QEvent child_ungrab(QEvent::UngrabMouse);
  QApplication::sendEvent(surface, &child_ungrab);
  HDRSHOT_CHECK(source.dragging());
  mouse(&source, QEvent::MouseMove, center + QPointF(4, 0), Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(moves == 0 && source.presentation_overlay(1.).pixelColor(164, 135).alpha());
  const auto end = center + QPointF(10, 0);
  mouse(&source, QEvent::MouseMove, end, Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(!source.presentation_overlay(1.).pixelColor(170, 135).alpha());
  const QRect crossing(165, 101, 10, 10);
  HDRSHOT_CHECK(source.presentation_overlay(1.).copy(crossing) !=
                source.retained_overlay(1.).copy(crossing));
  const auto cached = source.presentation_overlay(1.).cacheKey();
  mouse(&source, QEvent::MouseMove, end + QPointF(.1, 0), Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(source.presentation_overlay(1.).cacheKey() == cached);
  mouse(&source, QEvent::MouseButtonRelease, end, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(moves == 1 && source.presentation_overlay(1.).pixelColor(170, 135).alpha());
  source.pin_moved = {};
  source.set_pins({{42, {100, 100}, 1}});
  mouse(surface, QEvent::MouseButtonPress, center, Qt::LeftButton, Qt::LeftButton);
  HDRSHOT_CHECK(source.dragging() && source.cursor().shape() == Qt::SizeAllCursor);
  source.hide(); // No intervening Leave or release.
  HDRSHOT_CHECK(!source.dragging() && !source.transient_visible());
  source.show();
  HDRSHOT_CHECK(!source.transient_visible() && source.cursor().shape() == Qt::CrossCursor);
  check(center, Qt::SizeAllCursor);
  source.set_transform({false, 1., {0, -122.5}});
  check({160, 0}, Qt::CrossCursor); // needle including its dark stroke is offscreen
  source.set_pins({{1, {100, 100}, 31}});
  source.set_transform({false, 1., {0, -107}});
  check({160, 0}, Qt::CrossCursor); // cropped top is not a new edge
  check({175.5, 0}, Qt::SizeAllCursor);
  source.set_pins({{1, {100, 100}, 101}});
  source.set_transform({false, 4., {}});
  check(center, Qt::CrossCursor); // all four edges outside
  source.set_transform({false, 1., {}});
  check(center + QPointF(53.5, 0), Qt::SizeAllCursor);
  check(center + QPointF(53.51, 0), Qt::CrossCursor);

  // At 2x the source extends past every viewport edge. Points on the right
  // and bottom boundaries are outside even when a pin is within reach.
  source.set_transform({false, 2., {}});
  source.set_pins({{1, {179, 100}, 1}, {2, {100, 159}, 1}});
  int added = 0;
  source.pin_requested = [&](QPointF, int) { ++added; };
  for (auto edge : {QPointF(320, 120), QPointF(160, 240)}) {
    const auto inside = edge - QPointF(.25, .25);
    check(inside, Qt::SizeAllCursor);
    HDRSHOT_CHECK(source.transient_visible());
    check(edge, Qt::CrossCursor);
    HDRSHOT_CHECK(!source.transient_visible());
    mouse(surface, QEvent::MouseButtonPress, inside, Qt::LeftButton, Qt::LeftButton);
    mouse(&source, QEvent::MouseButtonRelease, edge, Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(!source.transient_visible() && added == 0);
  }
  click(surface, {0, 0});
  HDRSHOT_CHECK(added == 1);
  source.pin_requested = {};
}

void picker_drag_sizes_threshold_and_overlap() {
  Fixture f;
  f.window.set_request_handler({});
  auto *source = f.window.source_widget();
  auto *surface = source->presentation_surface();
  child<QToolButton>(f.window, "analyzerTool1")->click();
  source->set_transform({false, 1.25, {.25, -.125}});
  const auto center = source->local_at({90.5, 55.5});
  std::uint64_t id = 0;
  for (const int side : {1, 3, 5, 11, 31, 101}) {
    f.window.clear_swatches();
    f.window.add_swatch({90, 55}, side);
    ++id;
    const auto from = side == 1 ? center + QPointF(15, -10)
                                : center + QPointF(1, 1) * (.625 * side);
    const auto to = from + QPointF(11., -8.);
    mouse(surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    mouse(source, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
    const auto preview = fixed_samples(f.window);
    HDRSHOT_CHECK(preview.size() == 1 && preview[0].id == id);
    HDRSHOT_CHECK(preview[0].x == 99 && preview[0].y == 49);
    HDRSHOT_CHECK(preview[0].side == std::uint32_t(side) && !preview[0].respect_mask);
    // The final position may only arrive with the button release.
    mouse(source, QEvent::MouseButtonRelease, from + QPointF(17., 9.),
          Qt::LeftButton, Qt::NoButton);
    const auto saved = fixed_samples(f.window);
    HDRSHOT_CHECK(saved.size() == 1 && saved[0].x == 104 && saved[0].y == 62);
  }
  drag(surface, source->local_at({155, 62.5}), {-1000, -1000});
  auto fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 1 && fixed[0].x == 0 && fixed[0].y == 0);
  HDRSHOT_CHECK(fixed[0].side == 101 && source->sample_bounds({0, 0}, 101) == QRectF(0, 0, 51, 51));
  // Grab the visible number above the image. The original centre stays at
  // the clipped corner, independent of the visible 51x51 rectangle's centre.
  const auto label = source->local_at({0, 0}) + QPointF(5, -10);
  drag(surface, label, label + QPointF(25, 5));
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed[0].x == 20 && fixed[0].y == 4);
  drag(surface, source->local_at({71, 55}), {3000, 3000});
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed[0].x == 179 && fixed[0].y == 111);

  f.window.clear_swatches();
  source->set_transform({false, 64., {.125, -.25}});
  const auto high = source->local_at({90.5, 55.5});
  f.window.add_swatch({90, 55}, 1);
  drag(surface, high, high + QPointF(5, 0)); // latched, still inside original pixel
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 1 && fixed[0].x == 90);
  drag(surface, high, high + QPointF(32., -32.));
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 1 && fixed[0].x == 91 && fixed[0].y == 55);

  f.window.clear_swatches();
  source->set_transform({false, 1., {}});
  const auto p = source->local_at({90.5, 55.5});
  f.window.add_swatch({90, 55}, 1);
  child<QComboBox>(f.window, "analyzerSampleSize")->setCurrentIndex(3);
  const auto release_only = [&](QPointF from, double dx) {
    mouse(surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
    mouse(source, QEvent::MouseButtonRelease, from + QPointF(dx, 0),
          Qt::LeftButton, Qt::NoButton);
  };
  release_only(p, 4.01);
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 1 && fixed[0].x == 94);
  release_only(p + QPointF(4, 0), 4.);
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 2 && fixed[1].x == 98 && fixed[1].side == 11);
  release_only(p - QPointF(40, 0), 10.); // no hit at press
  HDRSHOT_CHECK(fixed_samples(f.window).size() == 2);

  f.window.clear_swatches();
  f.window.add_swatch({90, 55}, 31);
  f.window.add_swatch({92, 55}, 31);
  drag(surface, p + QPointF(15.5, 0), p + QPointF(25.5, 0)); // nearest, not last
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed[0].x == 100 && fixed[1].x == 92);
  f.window.add_swatch({100, 55}, 31);
  drag(surface, p + QPointF(25.5, 0), p + QPointF(15.5, 0));
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 3 && fixed[0].x == 100 && fixed[2].x == 90);
  // The third label covers the last box's left side, and takes priority.
  f.window.add_swatch({90, 31}, 31);
  drag(surface, p + QPointF(-15.5, -24), p + QPointF(-15.5, -14));
  fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed[2].y == 65 && fixed[3].y == 31);
}

void picker_drag_recovers_after_interruption() {
  Fixture f;
  f.window.set_request_handler({});
  auto *source = f.window.source_widget();
  auto *surface = source->presentation_surface();
  auto *picker = child<QToolButton>(f.window, "analyzerTool1");
  picker->click();
  f.window.add_swatch({90, 55}, 1);
  source->set_transform({false, 2., {}});
  const auto p = source->local_at({90.5, 55.5});
  const auto q = p + QPointF(40, 20);
  int confirmations = 0;
  f.window.set_close_confirmation([&] { ++confirmations; return false; });
  const auto preview = [&] {
    mouse(surface, QEvent::MouseButtonPress, p, Qt::LeftButton, Qt::LeftButton);
    mouse(source, QEvent::MouseMove, q, Qt::NoButton, Qt::LeftButton);
    const auto moved = fixed_samples(f.window);
    HDRSHOT_CHECK(moved.size() == 1 && moved[0].x == 110 && moved[0].y == 65);
    HDRSHOT_CHECK(source->cursor().shape() == Qt::SizeAllCursor);
  };
  const auto rolled_back = [&] {
    HDRSHOT_CHECK(!source->dragging());
    mouse(surface, QEvent::MouseButtonRelease, q, Qt::LeftButton, Qt::NoButton);
    const auto fixed = fixed_samples(f.window);
    HDRSHOT_CHECK(fixed.size() == 1 && fixed[0].x == 90 && fixed[0].y == 55);
    HDRSHOT_CHECK(source->cursor().shape() != Qt::SizeAllCursor);
  };
  preview();
  key(surface, Qt::Key_Escape);
  rolled_back();
  HDRSHOT_CHECK(confirmations == 0);
  for (auto type : {QEvent::UngrabMouse, QEvent::WindowDeactivate}) {
    preview();
    QEvent interrupted(type);
    QApplication::sendEvent(source, &interrupted);
    rolled_back();

    // The last reported position falls on the original cap after rollback,
    // but Leave makes that position stale before the interruption arrives.
    mouse(surface, QEvent::MouseButtonPress, p, Qt::LeftButton, Qt::LeftButton);
    mouse(source, QEvent::MouseMove, p - QPointF(0, 8), Qt::NoButton, Qt::LeftButton);
    HDRSHOT_CHECK(fixed_samples(f.window).at(0).y == 51);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(surface, &leave);
    HDRSHOT_CHECK(source->dragging());
    QApplication::sendEvent(source, &interrupted);
    events();
    rolled_back();
    HDRSHOT_CHECK(!source->transient_visible());
    const auto request = f.window.current_request();
    HDRSHOT_CHECK(std::none_of(request.samples.begin(), request.samples.end(),
                               [](const auto &s) { return s.id == 0; }));
    mouse(surface, QEvent::MouseMove, p, Qt::NoButton, Qt::NoButton);
    HDRSHOT_CHECK(source->transient_visible() && source->cursor().shape() == Qt::SizeAllCursor);
  }
  mouse(surface, QEvent::MouseButtonPress, p, Qt::LeftButton, Qt::LeftButton);
  mouse(source, QEvent::MouseMove, p - QPointF(0, 8), Qt::NoButton, Qt::LeftButton);
  key(surface, Qt::Key_Escape);
  HDRSHOT_CHECK(fixed_samples(f.window).at(0).y == 55 && confirmations == 0);
  HDRSHOT_CHECK(source->transient_visible() && source->cursor().shape() == Qt::SizeAllCursor);
  child<QToolButton>(f.window, "analyzerTool2")->click();
  HDRSHOT_CHECK(source->cursor().shape() == Qt::CrossCursor);
  picker->click();
  HDRSHOT_CHECK(source->cursor().shape() == Qt::SizeAllCursor);
  preview();
  child<QToolButton>(f.window, "analyzerTool0")->click();
  rolled_back();
  HDRSHOT_CHECK(source->cursor().shape() == Qt::OpenHandCursor);
  picker->click();
  preview();
  QNativeGestureEvent begin(Qt::BeginNativeGesture, QPointingDevice::primaryPointingDevice(),
                            2, q, q, source->mapToGlobal(q.toPoint()), 0, {});
  QApplication::sendEvent(surface, &begin);
  rolled_back();
  HDRSHOT_CHECK(!source->transient_visible());
  mouse(surface, QEvent::MouseMove, p, Qt::NoButton, Qt::NoButton);
  preview();
  mouse(source, QEvent::MouseMove, p, Qt::NoButton, Qt::LeftButton);
  mouse(source, QEvent::MouseButtonRelease, p, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(fixed_samples(f.window).size() == 1);
  preview();
  f.window.clear_swatches();
  HDRSHOT_CHECK(!source->dragging());
  mouse(source, QEvent::MouseButtonRelease, q, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(fixed_samples(f.window).empty());

  f.window.add_swatch({90, 55}, 1);
  drag(surface, p, q);
  key(surface, Qt::Key_Escape);
  HDRSHOT_CHECK(confirmations == 1 && fixed_samples(f.window).at(0).x == 110);

  // A close request cancels a live gesture before any confirmation.
  mouse(surface, QEvent::MouseButtonPress, q, Qt::LeftButton, Qt::LeftButton);
  mouse(source, QEvent::MouseMove, p, Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(!f.window.close());
  HDRSHOT_CHECK(!source->dragging() && confirmations == 1 &&
                fixed_samples(f.window).at(0).x == 110);

  // Destroy a native-child owner with a preview and grab still outstanding.
  auto closing = std::make_unique<AnalyzerWindow>(
      analysis::Input{std::make_shared<FixtureSource>(), 1, true});
  closing->show();
  child<QToolButton>(*closing, "analyzerTool1")->click();
  closing->add_swatch({90, 55}, 1);
  QPointer<AnalyzerSourceView> active = closing->source_widget();
  auto *native = active->presentation_surface();
  events();
  const auto start = active->local_at({90.5, 55.5});
  mouse(native, QEvent::MouseButtonPress, start, Qt::LeftButton, Qt::LeftButton);
  mouse(active, QEvent::MouseMove, start + QPointF(30, 0), Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(active->dragging() && fixed_samples(*closing).at(0).x > 90);
  closing.reset();
  events();
  HDRSHOT_CHECK(!active && !QWidget::mouseGrabber());
}

void picker_drag_preserves_pairs_and_restores_stationary_hover() {
  Fixture f;
  f.window.resize(1280, 1000);
  f.add_samples();
  auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
  for (auto id : {"analyzerSwatchPairHandle1", "analyzerSwatchPairHandle3"}) {
    auto *handle = child<QToolButton>(f.window, id);
    click(handle, handle->rect().center());
    auto *card = child<QWidget>(f.window, "analyzerSwatch2");
    click(card, card->rect().center());
  }
  const auto pairs = panel->pair_model().pairs();
  HDRSHOT_CHECK(pairs.size() == 2);
  child<QToolButton>(f.window, "analyzerTool1")->click();
  auto *source = f.window.source_widget();
  auto *surface = source->presentation_surface();
  source->set_transform({false, 2., {}});
  wait_events(250);
  auto *bar = child<QScrollArea>(f.window, "analyzerSwatchScroll")->verticalScrollBar();
  bar->setValue(bar->maximum() / 2);
  const int scroll_offset = bar->value();
  QPointer<QWidget> original_card = child<QWidget>(f.window, "analyzerSwatch2");
  QPointer<QWidget> original_pair = child<QWidget>(f.window, "analyzerSwatchPairRow1_2");
  QPointer<QToolButton> original_copy = child<QToolButton>(f.window, "analyzerCopySwatch2");
  const auto before = f.last_result;
  const auto from = source->local_at({101, 42.5}); // right edge of #2
  const auto to = from + QPointF(60, 18);
  mouse(surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
  mouse(source, QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
  const auto preview = f.last_result;
  HDRSHOT_CHECK(original_card && original_pair && original_copy);
  HDRSHOT_CHECK(bar->value() == scroll_offset);
  original_copy->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text().startsWith("#2 · 115, 51 · 31×31\nY · nit"));
  HDRSHOT_CHECK(!QGuiApplication::clipboard()->text().contains("Δ"));
  HDRSHOT_CHECK(preview->samples.size() == 3 && preview->revision > before->revision);
  const auto pending = panel->pair_model().evaluate(f.window.current_request(), before);
  HDRSHOT_CHECK(pending.size() == 2 && pending[0].state == analysis::PairState::pending &&
                pending[1].state == analysis::PairState::pending);
  const auto ready = panel->pair_model().evaluate(f.window.current_request(), preview);
  HDRSHOT_CHECK(ready[0].value && ready[1].value);
  HDRSHOT_CHECK(!pending[0].value && !pending[1].value);
  mouse(surface, QEvent::MouseButtonRelease, to, Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(panel->pair_model().pairs() == pairs);
  const auto fixed = fixed_samples(f.window);
  HDRSHOT_CHECK(fixed.size() == 3 && fixed[1].id == 2 && fixed[1].side == 31 &&
                fixed[1].x == 115 && fixed[1].y == 51 && !fixed[1].respect_mask);
  HDRSHOT_CHECK(f.last_result->revision > preview->revision);
  HDRSHOT_CHECK(std::any_of(f.last_result->samples.begin(), f.last_result->samples.end(),
      [](const auto &s) { return !s.request.id && s.request.x == 131 &&
                                 s.request.y == 51 && s.request.respect_mask; }));
  HDRSHOT_CHECK(source->cursor().shape() == Qt::SizeAllCursor);
  const auto held = source->retained_overlay(1.);
  HDRSHOT_CHECK(held != source->presentation_overlay(1.));
  const auto report = f.window.report_plan();
  const QImage overlay(report.overlay.rgba.data(), report.overlay.size.width,
                       report.overlay.size.height, QImage::Format_RGBA8888);
  const auto area = report.source_rect;
  HDRSHOT_CHECK(overlay.copy(area.x, area.y, area.width, area.height) ==
                source->retained_overlay(source->devicePixelRatioF()));

  // Same statistics and coordinates but a different mask policy cannot export.
  int exported = 0;
  f.window.set_export_handler([&](auto, auto) { ++exported; });
  auto wrong = std::make_shared<analysis::ResultData>(*f.last_result);
  for (auto &s : wrong->samples)
    if (s.request.id == 2)
      s.request.respect_mask = true;
  f.window.accept_result(wrong);
  HDRSHOT_CHECK(original_card && original_pair && original_copy);
  original_copy->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() == "#2 · 115, 51 · 31×31\n—");
  HDRSHOT_CHECK(child<QLabel>(f.window, "analyzerSwatchPairValue1_2")->text() == "—");
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairComponents2_3")
                    ->accessibleName().count("—") == 4);
  auto *save = child<QToolButton>(f.window, "analyzerSave");
  save->click();
  HDRSHOT_CHECK(exported == 0);
  f.window.accept_result(f.last_result);
  save->click();
  HDRSHOT_CHECK(exported == 1);
}

void all_modes_and_colorize() {
  Fixture f;
  auto *kind = child<QComboBox>(f.window, "analyzerWaveKind");
  kind->setCurrentIndex(1);
  events();
  HDRSHOT_CHECK(child<QCheckBox>(f.window, "analyzerColorize")->isHidden());
  child<QComboBox>(f.window, "analyzerWaveMode")->setCurrentIndex(1);
  events();
  HDRSHOT_CHECK(f.window.current_request().scopes.wave_mode ==
                analysis::WaveMode::parade_intensity_rgb);
  kind->setCurrentIndex(0);
  events();
  HDRSHOT_CHECK(child<QCheckBox>(f.window, "analyzerColorize")->isVisible());
  auto *hist = child<QComboBox>(f.window, "analyzerHistogramMode");
  HDRSHOT_CHECK(hist->count() == 6);
  for (int i = 0; i < 6; ++i) {
    hist->setCurrentIndex(i);
    events();
    HDRSHOT_CHECK(
        f.last_result->scopes.histogram_mode ==
        static_cast<analysis::HistogramMode>(hist->itemData(i).toInt()));
  }
  child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(0);
  events();
  HDRSHOT_CHECK(hist->count() == 4);
  auto *vector = child<QComboBox>(f.window, "analyzerVectorMode");
  HDRSHOT_CHECK(vector->itemText(0).contains("Lab"));
  vector->setCurrentIndex(1);
  events();
  HDRSHOT_CHECK(f.last_result->vector_calibration.x_label == "Cb");
}

void references_validate_enter_and_stay_open() {
  Fixture f;
  child<QToolButton>(f.window, "analyzerReferences1")->click();
  events();
  auto *input = child<QLineEdit>(f.window, "analyzerRefValue1");
  auto *popup = qobject_cast<QWidget *>(input->parent());
  input->setText("10001");
  key(input, Qt::Key_Return);
  HDRSHOT_CHECK(f.window.preferences_json().find("10001") == std::string::npos);
  input->setText("203.5");
  key(input, Qt::Key_Return);
  HDRSHOT_CHECK(f.window.preferences_json().find("203.5") != std::string::npos);
  input->setText("1000");
  child<QToolButton>(f.window, "analyzerAddReference1")->click();
  events();
  wheel(f.window.histogram_plot(), QPointF(100, 50), 120);
  HDRSHOT_CHECK(popup->isVisible());
  child<QToolButton>(f.window, "analyzerScopeFit1")->click();
  events();
  HDRSHOT_CHECK(popup->isVisible());
  auto removes = popup->findChildren<QToolButton *>("analyzerDeleteReference");
  HDRSHOT_CHECK(removes.size() == 2);
  for (auto *remove : removes) {
    HDRSHOT_CHECK(remove->height() >= 28);
    HDRSHOT_CHECK(remove->parentWidget()->rect().contains(remove->geometry()));
    const QRect bounds(remove->mapTo(popup, QPoint()), remove->size());
    if (!popup->rect().contains(bounds))
      std::cerr << "REFERENCE_GEOMETRY popup=" << popup->width() << 'x' << popup->height()
                << " button=" << bounds.x() << ',' << bounds.y() << ',' << bounds.width() << ',' << bounds.height() << '\n';
    HDRSHOT_CHECK(popup->rect().contains(bounds));
  }
  const auto screenshot_dir = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
  if (!screenshot_dir.isEmpty()) {
    QDir().mkpath(screenshot_dir);
    const auto path = screenshot_dir + "/" +
        QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz") +
        "_reference_two_rows.png";
    HDRSHOT_CHECK(popup->grab().save(path));
    std::cout << "[SCREENSHOT] " << path.toStdString() << '\n';
  }
  removes.front()->click();
  events();
  HDRSHOT_CHECK(popup->isVisible());
  key(input, Qt::Key_Escape);
  HDRSHOT_CHECK(!popup->isVisible());
  HDRSHOT_CHECK(f.window.isVisible());
}

void report_keeps_visible_geometry_and_source_hole() {
  Fixture f;
  for (int i = 0; i < 12; ++i)
    f.window.add_swatch({double(10 + i * 10), 40}, i % 2 ? 31 : 1);
  events();
  auto *source = f.window.source_widget();
  source->zoom_at(source->rect().center(), 2);
  const auto before = source->transform();
  auto *scroll = child<QScrollArea>(f.window, "analyzerSwatchScroll");
  scroll->verticalScrollBar()->setValue(85);
  events();
  const int offset = scroll->verticalScrollBar()->value();
  const QSize size = source->size();
  const auto plan = f.window.report_plan();
  HDRSHOT_CHECK(plan.source_view.scale ==
                source->effective_scale() * source->devicePixelRatioF());
  HDRSHOT_CHECK(source->size() == size);
  HDRSHOT_CHECK(source->transform().pan == before.pan);
  HDRSHOT_CHECK(source->transform().scale == before.scale);
  HDRSHOT_CHECK(scroll->verticalScrollBar()->value() == offset);
  const auto hole =
      std::size_t(plan.source_rect.y + plan.source_rect.height / 2) *
          std::size_t(plan.underlay.size.width) +
      std::size_t(plan.source_rect.x + plan.source_rect.width / 2);
  HDRSHOT_CHECK(plan.underlay.rgba[hole * 4 + 3] == 0);
  HDRSHOT_CHECK(plan.overlay.rgba.size() == plan.underlay.rgba.size());
  HDRSHOT_CHECK(std::any_of(plan.overlay.rgba.begin(), plan.overlay.rgba.end(),
                            [](std::uint8_t c) { return c != 0; }));
}

void invalid_warning_keeps_export_viewports() {
  AnalysisDefaults d;
  d.analyzer.selected.fill(true);
  Fixture f(true, {}, &d);
  auto &window = f.window;
  window.resize(1280, 1050);
  auto *source = window.source_widget();
  auto *status = child<QLabel>(window, "analyzerStatus");
  auto *scroll = child<QScrollArea>(window, "analyzerSwatchScroll");
  auto *bar = scroll->verticalScrollBar();
  f.pixels.front()[0] = std::numeric_limits<float>::quiet_NaN();
  f.work.clear();
  for (int i = 1; i <= 8; ++i)
    window.add_swatch({double(i * 10), 35}, 11);
  source->mask_changed(AnalyzerSourceMask{QRectF(0, 0, 137, 70), false});
  source->hover_changed(QPointF(103, 23));
  events();
  source->set_transform({false, 2., QPointF(-110., -22.)});
  wait_events(300);
  HDRSHOT_CHECK(f.last_result->invalid_count == 1 && status->isVisible());
  const auto warning = status->text();
  HDRSHOT_CHECK(!warning.isEmpty() && bar->maximum() > 0);
  for (bool copy : {false, true}) {
    bar->setValue(copy ? bar->maximum() : bar->maximum() / 2);
    events();
    const auto rect = source->geometry();
    const auto view = window.source_view();
    const auto viewport = scroll->viewport()->geometry();
    const int offset = bar->value(), limit = bar->maximum();
    const auto unchanged = [&] {
      return status->isVisible() && status->text() == warning &&
             source->geometry() == rect && scroll->viewport()->geometry() == viewport &&
             bar->value() == offset && bar->maximum() == limit;
    };
    int exports = 0;
    bool matches = false;
    window.set_export_handler([&](analysis::ExportAction action, analysis::ReportPlan plan) {
      ++exports;
      window.set_export_busy(true);
      matches = action == (copy ? analysis::ExportAction::copy_analysis
                                : analysis::ExportAction::save_analysis) &&
                plan.source_rect.height == view.target_size.height &&
                plan.source_rect.width == view.target_size.width &&
                plan.source_view.offset_x == view.offset_x &&
                plan.source_view.offset_y == view.offset_y &&
                plan.source_view.scale == view.scale && unchanged();
    });
    child<QToolButton>(window, copy ? "analyzerCopy" : "analyzerSave")->click();
    HDRSHOT_CHECK(exports == 1 && matches);
    window.set_export_busy(false);
    HDRSHOT_CHECK(unchanged());
    wait_events(220);
    HDRSHOT_CHECK(unchanged());
    window.set_export_handler({});
  }
}

void transient_status_stays_out_of_reports() {
  Fixture f;
  auto &window = f.window;
  window.resize(1280, 1050);
  auto *source = window.source_widget();
  auto *status = child<QLabel>(window, "analyzerStatus");
  auto *copy = child<QToolButton>(window, "analyzerCopy");
  wait_events(300);
  HDRSHOT_CHECK(status->isHidden());
  analysis::Request held;
  window.set_request_handler([&](auto request) { held = std::move(request); });
  std::optional<analysis::ReportPlan> report;
  window.set_export_handler([&](auto, auto plan) {
    window.set_export_busy(true);
    report = std::move(plan);
  });
  // Read the actual rendered row. A successful delivery must not imprint
  // transient text even if that text is still needed in the live window.
  const auto export_row = [&] {
    const auto rect = status->geometry();
    const auto canvas = source->geometry();
    const auto view = window.source_view();
    const qreal scale = window.devicePixelRatioF();
    report.reset();
    copy->click();
    HDRSHOT_CHECK(report.has_value());
    HDRSHOT_CHECK(source->geometry() == canvas && status->geometry() == rect);
    HDRSHOT_CHECK(report->source_rect.height == view.target_size.height);
    HDRSHOT_CHECK(report->source_view.scale == view.scale &&
                  report->source_view.offset_y == view.offset_y);
    const auto &page = report->underlay;
    QImage image(page.rgba.data(), page.size.width, page.size.height, QImage::Format_RGBA8888);
    auto row = image.copy(qRound(rect.x() * scale), qRound(rect.y() * scale),
                          qRound(rect.width() * scale), qRound(rect.height() * scale));
    HDRSHOT_CHECK(!row.isNull());
    return row;
  };
  const auto check_row = [](const QImage &row, bool warning) {
    int ink = 0;
    for (int y = 0; y < row.height(); ++y)
      for (int x = 0; x < row.width(); ++x) {
        const auto pixel = row.pixelColor(x, y);
        HDRSHOT_CHECK(pixel.red() <= pixel.green() + 10);
        ink += pixel.green() > 100;
      }
    HDRSHOT_CHECK(warning ? ink > 20 : ink == 0);
  };
  window.add_swatch({10, 10}, 11);
  wait_events(220);
  copy->click();
  wait_events(220);
  HDRSHOT_CHECK(!report && status->isVisible() &&
                status->text() == qtTrId("analyzer.updating"));
  child<QToolButton>(window, "analyzerClearSwatches")->click();
  wait_events(220);
  check_row(export_row(), false);
  window.set_export_busy(false);

  const auto complete = [&] {
    auto work = analysis::prepare_work({180, 112}, f.pixels, held.settings);
    HDRSHOT_CHECK(work.has_value());
    auto result = analysis::analyze_cpu({180, 112}, f.pixels, work.value(), held);
    HDRSHOT_CHECK(result.has_value());
    window.accept_result(std::make_shared<analysis::ResultData>(std::move(result.value())));
    events();
  };
  complete();
  HDRSHOT_CHECK(status->isHidden());
  // A hover-only failure leaves the earlier, compatible statistics usable.
  source->hover_changed(QPointF(72, 40));
  events();
  window.accept_error(held.revision, "Hover failed");
  events();
  check_row(export_row(), false);
  window.set_export_busy(false);
  HDRSHOT_CHECK(status->isVisible() && status->text() == "Hover failed");
  complete();
  HDRSHOT_CHECK(status->isHidden());
  window.show_error("Copy failed");
  events();
  check_row(export_row(), false);
  HDRSHOT_CHECK(status->isVisible() && status->text() == "Copy failed");
  window.set_export_busy(false);
  HDRSHOT_CHECK(status->isHidden());

  // Retry after the host reports a delivery failure. The existing sample
  // warning belongs in the report, while the previous error does not.
  f.pixels.front()[0] = std::numeric_limits<float>::quiet_NaN();
  source->hover_changed(QPointF(78, 40));
  events();
  complete();
  HDRSHOT_CHECK(status->isVisible() && !status->property("error").toBool());
  const auto warning = status->text();
  check_row(export_row(), true);
  window.set_export_busy(false);
  window.show_error("Copy failed");
  events();
  check_row(export_row(), true);
  HDRSHOT_CHECK(status->isVisible() && status->text() == "Copy failed");
  window.set_export_busy(false);
  HDRSHOT_CHECK(status->isVisible() && status->text() == warning);
  window.set_export_handler({});
  window.set_request_handler({});
}

void display_errors_stay_on_screen_without_changing_reports() {
  Fixture f;
  f.add_samples();
  auto *source = f.window.source_widget();
  source->zoom_at(source->rect().center(), 2);
  source->setFocus();
  wait_events(220);
  auto *status = child<QLabel>(f.window, "analyzerStatus");
  HDRSHOT_CHECK(status->isHidden());
  const QString error = "Display target query failed\n"
                        "Controlled non-ICC failure; frozen analysis remains valid";
  f.window.show_display_error(error);
  wait_events(220);
  HDRSHOT_CHECK(status->isVisible());
  // Compare reports of the same completed analysis and view: the live error
  // row can itself resize plots before export, so settle that work first.
  status->hide();
  events();
  const auto baseline = f.window.report_plan();
  HDRSHOT_CHECK(status->isHidden());
  HDRSHOT_CHECK(status->property("displayError").toBool());
  status->show();
  events();
  int exported = 0;
  f.window.set_export_handler([&](analysis::ExportAction action,
                                 analysis::ReportPlan plan) {
    ++exported;
    HDRSHOT_CHECK(action == analysis::ExportAction::save_analysis ||
                  action == analysis::ExportAction::copy_analysis);
    HDRSHOT_CHECK(plan.underlay.size == baseline.underlay.size);
    HDRSHOT_CHECK(plan.underlay.rgba == baseline.underlay.rgba);
    HDRSHOT_CHECK(plan.overlay.rgba == baseline.overlay.rgba);
    HDRSHOT_CHECK(plan.source_rect == baseline.source_rect);
    HDRSHOT_CHECK(plan.source_view.scale == baseline.source_view.scale);
    HDRSHOT_CHECK(plan.source_view.offset_x == baseline.source_view.offset_x);
    HDRSHOT_CHECK(plan.source_view.offset_y == baseline.source_view.offset_y);
  });
  HDRSHOT_CHECK(status->isVisible());
  const QRect live_geometry = source->geometry();
  const auto live_view = f.window.source_view();
  const auto transform = source->transform();
  const auto revision = f.window.current_request().revision;
  const int requests = f.requests;
  const auto check_live_state = [&] {
    HDRSHOT_CHECK(status->isVisible());
    HDRSHOT_CHECK(status->text() == error);
    HDRSHOT_CHECK(status->property("displayError").toBool());
    HDRSHOT_CHECK(status->property("error").toBool());
    HDRSHOT_CHECK(source->geometry() == live_geometry);
    HDRSHOT_CHECK(source->transform().pan == transform.pan);
    HDRSHOT_CHECK(source->transform().scale == transform.scale);
    HDRSHOT_CHECK(source->transform().fit == transform.fit);
    HDRSHOT_CHECK(f.window.source_view().scale == live_view.scale);
    HDRSHOT_CHECK(f.window.current_request().revision == revision);
    HDRSHOT_CHECK(f.requests == requests);
  };
  for (const auto *name : {"analyzerSave", "analyzerCopy"}) {
    child<QToolButton>(f.window, name)->click();
    check_live_state();
    // Catch a delayed refinement caused by temporary report-only resizing.
    wait_events(220);
    check_live_state();
    f.window.set_export_busy(true);
    f.window.set_export_busy(false);
    check_live_state();
  }
  HDRSHOT_CHECK(exported == 2);

  // Explicitly hidden display errors must remain hidden after direct callers.
  status->hide();
  events();
  const auto hidden = f.window.report_plan();
  HDRSHOT_CHECK(hidden.underlay.rgba == baseline.underlay.rgba);
  HDRSHOT_CHECK(status->isHidden());
  HDRSHOT_CHECK(status->property("displayError").toBool());
  f.window.clear_display_error();
  HDRSHOT_CHECK(status->isHidden());
  HDRSHOT_CHECK(!status->property("error").toBool());
}

void report_export_keeps_control_styles() {
  Fixture f;
  wait_events(250);
  struct Probe final : QObject {
    int changes{};
    bool eventFilter(QObject *object, QEvent *event) override {
      if (event->type() == QEvent::StyleChange || event->type() == QEvent::PaletteChange) {
        ++changes;
        std::cout << "export-control-change " << object->objectName().toStdString()
                  << " event=" << int(event->type()) << '\n';
      }
      return false;
    }
  } probe;
  for (auto *control : f.window.findChildren<QToolButton *>())
    control->installEventFilter(&probe);
  for (auto *control : f.window.findChildren<QComboBox *>())
    control->installEventFilter(&probe);
  int exported = 0;
  f.window.set_export_handler([&](auto, auto) { ++exported; f.window.set_export_busy(true); });
  for (const auto *name : {"analyzerSave", "analyzerCopy"}) {
    const int previous = exported;
    child<QToolButton>(f.window, name)->click();
    events();
    HDRSHOT_CHECK(exported == previous + 1);
    HDRSHOT_CHECK(child<QToolButton>(f.window, "analyzerSave")->isEnabled());
    HDRSHOT_CHECK(child<QToolButton>(f.window, "analyzerCopy")->isEnabled());
    for (const auto *other : {"analyzerSave", "analyzerCopy"}) {
      auto *button = child<QToolButton>(f.window, other);
      button->click();
      for (auto *action : button->menu()->actions()) action->trigger();
    }
    HDRSHOT_CHECK(exported == previous + 1);
    HDRSHOT_CHECK(child<QToolButton>(f.window, "analyzerSave")->text() == "保存分析图");
    f.window.set_export_busy(false);
  }
  HDRSHOT_CHECK(exported == 2);
  HDRSHOT_CHECK(probe.changes == 0);
}

int press_content_pixels(const QImage &image) {
  int count = 0;
  for (int y = 0; y < image.height(); ++y)
    for (int x = 0; x < image.width(); ++x) {
      const QColor c = image.pixelColor(x, y);
      if ((c.red() > 180 && c.green() > 180 && c.blue() > 180) ||
          (c.red() > 180 && c.green() < 120 && c.blue() < 130)) ++count;
    }
  return count;
}
void analyzer_press_feedback_contract() {
  Fixture f;
  auto *button = child<QToolButton>(f.window, "analyzerSourceFit");
  const auto geometry = button->geometry();
  const QImage before = button->grab().toImage();
  mouse(button, QEvent::MouseButtonPress, button->rect().center(), Qt::LeftButton, Qt::LeftButton);
  HDRSHOT_CHECK(button->isDown());
  const QImage down = button->grab().toImage();
  std::cout << "press-content before=" << press_content_pixels(before)
            << " down=" << press_content_pixels(down) << '\n';
  HDRSHOT_CHECK(press_content_pixels(down) < press_content_pixels(before) * .9);
  HDRSHOT_CHECK(button->geometry() == geometry);
  mouse(button, QEvent::MouseButtonRelease, button->rect().center(), Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(!button->isDown());
  HDRSHOT_CHECK(button->grab().toImage() == before);

  f.add_samples();
  const QString artifact_folder = qEnvironmentVariable("HDRSHOT_ANALYZER_PRESS_ARTIFACTS");
  if (!artifact_folder.isEmpty()) HDRSHOT_CHECK(QDir().mkpath(artifact_folder));
  for (const auto *name : {"analyzerSave", "analyzerCopy", "analyzerTool0", "analyzerTool1",
       "analyzerTool2", "analyzerTool3", "analyzerSourceFit", "analyzerScopeFit0",
       "analyzerScopeFit1", "analyzerScopeFit2", "analyzerReferences0", "analyzerReferences1",
       "analyzerClearSwatches", "analyzerCopySwatch1", "analyzerRemoveSwatch1",
       "analyzerSwatchPairHandle1"}) {
    auto *control = child<QToolButton>(f.window, name);
    HDRSHOT_CHECK(dynamic_cast<analyzer_control_style::PressToolButton *>(control));
    const auto rect = control->geometry();
    const auto normal = control->grab().toImage();
    const bool checked = control->isChecked();
    std::cout << "press-check " << name << " visible=" << control->isVisible() << '\n';
    if (!control->isEnabled()) {
      mouse(control, QEvent::MouseButtonPress, control->rect().center(), Qt::LeftButton, Qt::LeftButton);
      HDRSHOT_CHECK(!control->isDown() && control->grab().toImage() == normal);
      continue;
    }
    mouse(control, QEvent::MouseButtonPress, control->rect().center(), Qt::LeftButton, Qt::LeftButton);
    HDRSHOT_CHECK(control->isDown());
    const auto pressed = control->grab().toImage();
    if (!artifact_folder.isEmpty()) {
      HDRSHOT_CHECK(normal.save(artifact_folder + "/" + name + "_before.png"));
      HDRSHOT_CHECK(pressed.save(artifact_folder + "/" + name + "_pressed.png"));
    }
    HDRSHOT_CHECK(pressed != normal);
    HDRSHOT_CHECK(control->geometry() == rect && control->isChecked() == checked);
    QEvent cancel(QEvent::UngrabMouse); QApplication::sendEvent(control, &cancel);
    mouse(control, QEvent::MouseButtonRelease, control->rect().center(), Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(!control->isDown());
    HDRSHOT_CHECK(control->grab().toImage() == normal);
  }
  for (const auto *name : {"analyzerSave", "analyzerCopy", "analyzerTool1", "analyzerTool2"}) {
    auto *control = child<QToolButton>(f.window, name);
    QStyleOptionToolButton option; option.initFrom(control); option.rect = control->rect();
    option.features = QStyleOptionToolButton::MenuButtonPopup | QStyleOptionToolButton::HasMenu;
    const auto arrow = control->style()->subControlRect(QStyle::CC_ToolButton, &option,
                                                       QStyle::SC_ToolButtonMenu, control);
    const auto normal = control->grab().toImage();
    QImage pressed;
    QTimer::singleShot(30, control, [&] { pressed = control->grab().toImage(); control->menu()->hide(); });
    mouse(control, QEvent::MouseButtonPress, arrow.center(), Qt::LeftButton, Qt::LeftButton);
    mouse(control, QEvent::MouseButtonRelease, arrow.center(), Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(!pressed.isNull());
    const auto dpr = control->devicePixelRatioF();
    const QRect arrow_pixels(int(arrow.x()*dpr), int(arrow.y()*dpr), int(arrow.width()*dpr), int(arrow.height()*dpr));
    const QRect main_pixels(0, 0, int(arrow.x()*dpr), normal.height());
    std::cout << "arrow-check " << name << " content=" << press_content_pixels(normal.copy(arrow_pixels))
              << "->" << press_content_pixels(pressed.copy(arrow_pixels)) << '\n';
    HDRSHOT_CHECK(pressed.copy(arrow_pixels) != normal.copy(arrow_pixels));
    HDRSHOT_CHECK(press_content_pixels(pressed.copy(main_pixels)) == press_content_pixels(normal.copy(main_pixels)));
    HDRSHOT_CHECK(!control->isDown());
    if (!artifact_folder.isEmpty()) HDRSHOT_CHECK(pressed.save(artifact_folder + "/" + name + "_arrow_pressed.png"));
  }
  const auto check_dynamic_press = [&](QToolButton *control) {
    HDRSHOT_CHECK(control && dynamic_cast<analyzer_control_style::PressToolButton *>(control));
    std::cout << "dynamic-press " << control->objectName().toStdString()
              << " enabled=" << control->isEnabled() << " visible=" << control->isVisible() << '\n';
    const auto normal = control->grab().toImage();
    const auto geometry = control->geometry();
    mouse(control, QEvent::MouseButtonPress, control->rect().center(), Qt::LeftButton, Qt::LeftButton);
    HDRSHOT_CHECK(control->isDown());
    HDRSHOT_CHECK(control->grab().toImage() != normal);
    QEvent cancel(QEvent::UngrabMouse); QApplication::sendEvent(control, &cancel);
    mouse(control, QEvent::MouseButtonRelease, control->rect().center(), Qt::LeftButton, Qt::NoButton);
    HDRSHOT_CHECK(!control->isDown() && control->geometry() == geometry);
    HDRSHOT_CHECK(control->grab().toImage() == normal);
  };
  click(child<QToolButton>(f.window, "analyzerSwatchPairHandle1"),
        child<QToolButton>(f.window, "analyzerSwatchPairHandle1")->rect().center());
  click(child<QToolButton>(f.window, "analyzerSwatchPairHandle2"),
        child<QToolButton>(f.window, "analyzerSwatchPairHandle2")->rect().center());
  wait_events(500);
  check_dynamic_press(child<QToolButton>(f.window, "analyzerUnlinkSwatchPair1_2"));
  for (int i = 0; i < 2; ++i) {
    const auto suffix = QString::number(i);
    auto *entry = f.window.findChild<QToolButton *>("analyzerReferences" + suffix);
    entry->click(); events();
    auto *add = f.window.findChild<QToolButton *>("analyzerAddReference" + suffix);
    auto *clear = f.window.findChild<QToolButton *>("analyzerClearRefs" + suffix);
    check_dynamic_press(add); check_dynamic_press(clear);
    for (int n = 0; n < 6; ++n) {
      f.window.findChild<QLineEdit *>("analyzerRefValue" + suffix)->setText(QString::number(100 + n * 10));
      add->click(); events();
    }
    auto *panel = add->parentWidget();
    check_dynamic_press(panel->findChild<QToolButton *>("analyzerDeleteReference"));
    auto *previous = panel->findChild<QToolButton *>("analyzerRefPrevious");
    check_dynamic_press(previous);
    previous->click(); events();
    check_dynamic_press(panel->findChild<QToolButton *>("analyzerRefNext"));
    check_dynamic_press(panel->findChild<QToolButton *>("analyzerDeleteReference"));
    entry->click(); events();
  }
  // Held feedback is screen-only: reporting does not mutate live down state.
  button->setFocus(); events();
  const auto baseline = f.window.report_plan();
  mouse(button, QEvent::MouseButtonPress, button->rect().center(), Qt::LeftButton, Qt::LeftButton);
  const auto held_report = f.window.report_plan();
  HDRSHOT_CHECK(button->isDown());
  HDRSHOT_CHECK(held_report.underlay.rgba == baseline.underlay.rgba);
  QEvent cancel(QEvent::UngrabMouse); QApplication::sendEvent(button, &cancel);
  QKeyEvent press(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
  QApplication::sendEvent(button, &press); events();
  HDRSHOT_CHECK(button->isDown());
  button->setEnabled(false); HDRSHOT_CHECK(!button->isDown());
  button->setEnabled(true);
  QKeyEvent release(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
  QApplication::sendEvent(button, &release); events();
}

void native_analyzer_press_feedback() {
  const QString folder = qEnvironmentVariable("HDRSHOT_ANALYZER_PRESS_NATIVE");
  HDRSHOT_CHECK(QDir().mkpath(folder));
  Fixture f;
  f.window.setWindowFlag(Qt::WindowStaysOnTopHint); f.window.show();
  f.add_samples();
  child<QToolButton>(f.window, "analyzerTool1")->click();
  int index = 0;
  for (auto *screen : QGuiApplication::screens()) {
    f.window.move(screen->availableGeometry().topLeft() + QPoint(25, 25));
    f.window.raise(); f.window.activateWindow();
    QCursor::setPos(screen->availableGeometry().bottomRight() - QPoint(5, 5));
    wait_events(500);
    for (const auto *name : {"analyzerSave", "analyzerCopy", "analyzerSourceFit", "analyzerTool1",
                            "analyzerClearSwatches", "analyzerSwatchPairHandle1"}) {
      auto *control = child<QToolButton>(f.window, name);
      const auto capture = [&] {
        const auto pos = control->mapToGlobal(QPoint()) - screen->geometry().topLeft();
        return screen->grabWindow(0, pos.x(), pos.y(), control->width(), control->height()).toImage();
      };
      const auto before = capture();
      HDRSHOT_CHECK(!before.isNull() && press_content_pixels(before)>40);
      const auto prefix = folder + QString("/%1_%2").arg(++index).arg(name);
      HDRSHOT_CHECK(before.save(prefix + "_before.png"));
      mouse(control, QEvent::MouseButtonPress, control->rect().center(), Qt::LeftButton, Qt::LeftButton);
      wait_events(60);
      HDRSHOT_CHECK(control->isDown());
      const auto pressed = capture();
      HDRSHOT_CHECK(pressed.save(prefix + "_pressed.png"));
      HDRSHOT_CHECK(pressed != before);
      // Split-button arrow and static border remain untouched; visible content shrinks.
      std::cout << "native-press screen=" << screen->name().toStdString()
                << " dpr=" << screen->devicePixelRatio() << " button=" << name
                << " content=" << press_content_pixels(before) << "->" << press_content_pixels(pressed) << '\n';
      QEvent cancel(QEvent::UngrabMouse); QApplication::sendEvent(control, &cancel);
      mouse(control, QEvent::MouseButtonRelease, control->rect().center(), Qt::LeftButton, Qt::NoButton);
      wait_events(60);
      const auto restored = capture();
      HDRSHOT_CHECK(restored.save(prefix + "_restored.png"));
      HDRSHOT_CHECK(restored == before);
    }
#ifdef __APPLE__
    QWidget other; other.setWindowTitle("Native focus cancellation baseline"); other.resize(300,100);
    for (const auto *name : {"analyzerSourceFit", "analyzerSave"}) {
      auto *control=child<QToolButton>(f.window,name);
      HDRSHOT_CHECK(test::native_make_key(f.window)); wait_events(80);
      int actions=0;
      const auto connection=QObject::connect(control,&QToolButton::clicked,[&]{++actions;});
      const auto point=QPoint(8,control->height()/2);
      const auto capture_native=[&] {
        const auto pos=control->mapToGlobal(QPoint())-screen->geometry().topLeft();
        return screen->grabWindow(0,pos.x(),pos.y(),control->width(),control->height()).toImage();
      };
      const auto native_before=capture_native();
      HDRSHOT_CHECK(!native_before.isNull() && press_content_pixels(native_before)>40);
      test::native_mouse(*control,point,true); wait_events(60);
      HDRSHOT_CHECK(control->isDown() && actions==0);
      const auto native_held=capture_native();
      HDRSHOT_CHECK(!native_held.isNull() && native_held!=native_before);
      HDRSHOT_CHECK(native_before.save(folder+"/appkit_"+name+"_before.png"));
      HDRSHOT_CHECK(native_held.save(folder+"/appkit_"+name+"_held.png"));
      test::native_mouse(*control,point,false); wait_events(60);
      HDRSHOT_CHECK(!control->isDown() && actions==1);
      control->setFocus(); events();
      test::native_space(*control,true); wait_events(60);
      HDRSHOT_CHECK(control->isDown() && actions==1);
      test::native_space(*control,false); wait_events(60);
      HDRSHOT_CHECK(!control->isDown() && actions==2);
      test::native_mouse(*control,point,true); HDRSHOT_CHECK(control->isDown());
      other.show(); HDRSHOT_CHECK(test::native_make_key(other)); wait_events(60);
      HDRSHOT_CHECK(!control->isDown());
      HDRSHOT_CHECK(test::native_make_key(f.window));
      test::native_mouse(*control,point,false); wait_events(60);
      HDRSHOT_CHECK(!control->isDown() && actions==2);
      other.hide();
      QObject::disconnect(connection);
      std::cout << "appkit-input button=" << name << " mouse/space/deactivate-cancel=pass" << std::endl;
    }
    QCursor::setPos(screen->availableGeometry().bottomRight()-QPoint(5,5)); wait_events(80);
#endif
    for (const auto *name : {"analyzerSave", "analyzerTool1"}) {
      auto *control = child<QToolButton>(f.window, name);
      QStyleOptionToolButton option; option.initFrom(control); option.rect = control->rect();
      option.features = QStyleOptionToolButton::MenuButtonPopup | QStyleOptionToolButton::HasMenu;
      const auto arrow = control->style()->subControlRect(QStyle::CC_ToolButton, &option,
                                                         QStyle::SC_ToolButtonMenu, control);
      const auto capture = [&] {
        const auto pos = control->mapToGlobal(QPoint()) - screen->geometry().topLeft();
        return screen->grabWindow(0, pos.x(), pos.y(), control->width(), control->height()).toImage();
      };
      const auto normal = capture();
      HDRSHOT_CHECK(!normal.isNull() && press_content_pixels(normal)>40);
      std::cout << "arrow-before button=" << name << " focus=" << control->hasFocus()
                << " underMouse=" << control->underMouse() << " focusWidget=" << QApplication::focusWidget() << std::endl;
      QImage pressed;
      QTimer::singleShot(80, control, [&] { pressed = capture(); control->menu()->hide(); });
      mouse(control, QEvent::MouseButtonPress, arrow.center(), Qt::LeftButton, Qt::LeftButton);
      mouse(control, QEvent::MouseButtonRelease, arrow.center(), Qt::LeftButton, Qt::NoButton);
      QElapsedTimer restoration; restoration.start();
      wait_events(60);
      HDRSHOT_CHECK(!pressed.isNull() && pressed != normal);
      const auto restored = capture();
      HDRSHOT_CHECK(!restored.isNull() && restored.size()==normal.size());
      const auto diagnostic = folder + QString("/%1_%2_arrow").arg(index + 1).arg(name);
      normal.save(diagnostic + "_before.png"); pressed.save(diagnostic + "_pressed.png");
      restored.save(diagnostic + "_restored.png");
      std::cout << "arrow-restore button=" << name << " down=" << control->isDown()
                << " menu=" << control->menu()->isVisible() << " focus=" << control->hasFocus()
                << " active=" << f.window.isActiveWindow() << " equal=" << (restored == normal)
                << " activePopup=" << QApplication::activePopupWidget() << std::endl;
      HDRSHOT_CHECK(!control->isDown());
      HDRSHOT_CHECK(!control->menu()->isVisible());
      QRect difference; int different = 0;
      for (int y=0;y<normal.height();++y) for(int x=0;x<normal.width();++x)
        if(normal.pixel(x,y)!=restored.pixel(x,y)) { difference |= QRect(x,y,1,1); ++different; }
      std::cout << "arrow-pixels count=" << different << " bounds=" << difference.x() << ',' << difference.y()
                << ',' << difference.width() << ',' << difference.height() << " underMouse=" << control->underMouse() << std::endl;
#ifdef __APPLE__
      // Cocoa's menu shadow fades after QMenu::hide(): the button is already
      // up while desktop pixels below its midpoint still contain that shadow.
      // Demand the exact baseline for two consecutive samples, within 400 ms.
      int stable=restored==normal ? 1 : 0;
      while(stable<2 && restoration.elapsed()<400) {
        wait_events(20);
        const auto later=capture();
        stable=later==normal ? stable+1 : 0;
        if(stable==2) later.save(diagnostic+QString("_stable_%1ms.png").arg(restoration.elapsed()));
      }
      std::cout << "arrow-exact-restoration ms=" << restoration.elapsed() << " stable=" << stable << std::endl;
      HDRSHOT_CHECK(stable==2 && restoration.elapsed()<400);
#else
      HDRSHOT_CHECK(restored==normal);
#endif
      const auto prefix = folder + QString("/%1_%2_arrow").arg(++index).arg(name);
      HDRSHOT_CHECK(normal.save(prefix + "_before.png"));
      HDRSHOT_CHECK(pressed.save(prefix + "_pressed.png"));
      std::cout << "native-arrow screen=" << screen->name().toStdString()
                << " dpr=" << screen->devicePixelRatio() << " button=" << name << '\n';
    }
  }
}

void native_export_buttons_stay_stable() {
  const QString folder = qEnvironmentVariable("HDRSHOT_ANALYZER_EXPORT_NATIVE");
  HDRSHOT_CHECK(QDir().mkpath(folder));
  Fixture f;
  // Keep the test surface visible even when another desktop app is topmost.
  f.window.setWindowFlag(Qt::WindowStaysOnTopHint);
  f.window.show();
  int exported = 0;
  f.window.set_export_handler([&](auto, auto) { ++exported; f.window.set_export_busy(true); });
  int index = 0;
  for (auto *screen : QGuiApplication::screens()) {
    f.window.move(screen->availableGeometry().topLeft() + QPoint(25, 25));
    f.window.raise();
    f.window.activateWindow();
    QCursor::setPos(screen->availableGeometry().bottomRight() - QPoint(5, 5));
    wait_events(500);
    const auto window_rect = f.window.frameGeometry();
    std::cout << "native-window " << window_rect.x() << ',' << window_rect.y()
              << ' ' << window_rect.width() << 'x' << window_rect.height()
              << " active=" << f.window.isActiveWindow() << '\n';
    screen->grabWindow(0).save(folder + QString("/screen_%1.png").arg(index));
    QList<QToolButton *> controls;
    for (auto *control : f.window.findChildren<QToolButton *>())
      if (control->isVisible()) controls.push_back(control);
    const auto capture = [&](QWidget *control) {
      const auto pos = control->mapToGlobal(QPoint()) - screen->geometry().topLeft();
      return screen->grabWindow(0, pos.x(), pos.y(), control->width(), control->height()).toImage();
    };
    for (const auto *name : {"analyzerSave", "analyzerCopy"}) {
      QList<QImage> baseline;
      for (auto *control : controls) baseline.push_back(capture(control));
      auto *button = child<QToolButton>(f.window, name);
      HDRSHOT_CHECK(capture(button).save(folder + QString("/%1_before.png").arg(++index)));
      button->click();
      // Screen reads do not call QWidget::render/grab or request repaint.
      for (int frame = 0; frame < 12; ++frame) {
        wait_events(16);
        for (int i = 0; i < controls.size(); ++i) {
          const auto current = capture(controls[i]);
          if (current != baseline[i]) {
            std::cout << "changed-control=" << controls[i]->objectName().toStdString()
                      << " frame=" << frame << '\n';
            baseline[i].save(folder + "/changed-before.png");
            current.save(folder + "/changed-after.png");
          }
          HDRSHOT_CHECK(current == baseline[i]);
        }
      }
      HDRSHOT_CHECK(capture(button).save(folder + QString("/%1_busy.png").arg(index)));
      f.window.set_export_busy(false);
      wait_events(50);
      for (int i = 0; i < controls.size(); ++i)
        HDRSHOT_CHECK(capture(controls[i]) == baseline[i]);
      std::cout << "native-export-stable screen=" << screen->name().toStdString()
                << " dpr=" << screen->devicePixelRatio() << " action=" << name
                << " controls=" << controls.size() << " frames=12\n";
    }
  }
  HDRSHOT_CHECK(exported == index);
}

void stale_results_and_close_confirmation() {
  Fixture f;
  const auto original = f.last_result;
  child<QComboBox>(f.window, "analyzerReferenceWhite")->setCurrentIndex(1);
  events();
  const auto latest = f.last_result;
  f.window.accept_result(original);
  HDRSHOT_CHECK(f.window.current_request().revision == latest->revision);
  f.window.accept_error(original->revision, "迟到错误");
  HDRSHOT_CHECK(!child<QLabel>(f.window, "analyzerStatus")->isVisible());
  f.window.accept_error(latest->revision, "当前计算错误");
  HDRSHOT_CHECK(child<QLabel>(f.window, "analyzerStatus")->isVisible());
  child<QComboBox>(f.window, "analyzerBlur")->setCurrentIndex(1);
  events();
  HDRSHOT_CHECK(!child<QLabel>(f.window, "analyzerStatus")->isVisible());
  f.window.set_close_confirmation([] { return false; });
  HDRSHOT_CHECK(!f.window.close());
  HDRSHOT_CHECK(f.window.isVisible());
  Fixture another;
  f.window.set_close_confirmation([] { return true; });
  HDRSHOT_CHECK(f.window.close());
  HDRSHOT_CHECK(another.window.isVisible());
}

void close_dialog_stays_dark_with_light_and_dark_application_palettes() {
  struct RestorePalette {
    QPalette saved = QApplication::palette();
    ~RestorePalette() { QApplication::setPalette(saved); }
  } restore;
  for (bool dark : {false, true}) {
    auto palette = restore.saved;
    palette.setColor(QPalette::Window, dark ? QColor("#181818") : QColor("#fafafa"));
    palette.setColor(QPalette::WindowText, dark ? Qt::white : Qt::black);
    palette.setColor(QPalette::Button, dark ? QColor("#303030") : QColor("#eeeeee"));
    palette.setColor(QPalette::ButtonText, dark ? Qt::white : Qt::black);
    palette.setColor(QPalette::Highlight, QColor("#0066ff"));
    palette.setColor(QPalette::Accent, QColor("#0066ff"));
    QApplication::setPalette(palette);
    // Escape/Continue retain analysis; Enter and explicit End close it.
    for (int action = 0; action < 4; ++action) {
      Fixture f;
      f.window.set_close_confirmation({});
      std::exception_ptr failure;
      bool visited = false;
      QTimer::singleShot(0, &f.window, [&] {
        auto *box = f.window.findChild<QMessageBox *>("analyzerCloseConfirmation");
        try {
          HDRSHOT_CHECK(box);
          visited = true;
          HDRSHOT_CHECK(box->testOption(QMessageBox::Option::DontUseNativeDialog));
          HDRSHOT_CHECK(box->defaultButton()->text() == QStringLiteral("关闭分析 · Enter"));
          HDRSHOT_CHECK(box->escapeButton()->text() == QStringLiteral("继续分析 · Esc"));
          HDRSHOT_CHECK(box->escapeButton() != box->defaultButton());
          auto check_dark = [&] {
            auto *gain = child<QLineEdit>(f.window, "analyzerVectorGain");
            auto *check = child<QCheckBox>(f.window, "analyzerVisible0");
            for (auto group : {QPalette::Active, QPalette::Inactive}) {
              HDRSHOT_CHECK(gain->palette().color(group, QPalette::Highlight) == QColor("#6b6b6b"));
              HDRSHOT_CHECK(gain->palette().color(group, QPalette::HighlightedText) == Qt::white);
              HDRSHOT_CHECK(check->palette().color(group, QPalette::Accent) == QColor("#6b6b6b"));
            }
            const auto image = box->grab().toImage();
            HDRSHOT_CHECK(image.pixelColor(2, 2) == QColor("#212121"));
            auto *label = box->findChild<QLabel *>("qt_msgbox_label");
            HDRSHOT_CHECK(label);
            HDRSHOT_CHECK(label->palette().color(QPalette::WindowText) == QColor("#ebebeb"));
            QPushButton *end = nullptr;
            for (auto *button : box->buttons()) {
              const bool destructive = box->buttonRole(button) == QMessageBox::DestructiveRole;
              HDRSHOT_CHECK(button->palette().color(QPalette::ButtonText) == QColor(destructive ? analyzer_control_style::danger_foreground : "#ebebeb"));
              HDRSHOT_CHECK(button->palette().color(QPalette::Button) == QColor(destructive ? analyzer_control_style::danger_normal : "#343434"));
              if (destructive) end = qobject_cast<QPushButton *>(button);
            }
            HDRSHOT_CHECK(end && end == box->defaultButton());
            auto *keep = box->escapeButton();
            HDRSHOT_CHECK(end != keep);
            const auto end_rect = QRect(end->mapTo(box, QPoint()), end->size());
            const auto keep_rect = QRect(keep->mapTo(box, QPoint()), keep->size());
            const int gap = std::max(end_rect.left() - keep_rect.right() - 1,
                                     keep_rect.left() - end_rect.right() - 1);
            HDRSHOT_CHECK(gap >= 16);
            HDRSHOT_CHECK(end_rect.size() == keep_rect.size());
            HDRSHOT_CHECK(end_rect.width() >= 184);
            HDRSHOT_CHECK(end_rect.left() < keep_rect.left());
          };
          check_dark();
          if (action == 0) {
            const auto folder = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
            if (!folder.isEmpty()) {
              HDRSHOT_CHECK(QDir().mkpath(folder));
              HDRSHOT_CHECK(box->grab().save(folder + (dark ? "/close_dialog_dark.png" : "/close_dialog_light.png")));
            }
            // A system/application palette change must not undo the fixed theme.
            auto changed = palette;
            changed.setColor(QPalette::Window, dark ? Qt::white : Qt::black);
            changed.setColor(QPalette::WindowText, dark ? Qt::black : Qt::white);
            QApplication::setPalette(changed);
            events();
            check_dark();
            QWidget ordinary_window;
            HDRSHOT_CHECK(ordinary_window.palette().color(QPalette::Window) == changed.color(QPalette::Window));
            HDRSHOT_CHECK(ordinary_window.palette().color(QPalette::Highlight) == changed.color(QPalette::Highlight));
            HDRSHOT_CHECK(ordinary_window.palette().color(QPalette::Accent) == changed.color(QPalette::Accent));
            key(box, Qt::Key_Escape);
          } else if (action == 1) {
            box->escapeButton()->click();
          } else if (action == 2) {
            // Focusing Continue must not turn it into an implicit Enter default.
            box->escapeButton()->setFocus();
            key(box, Qt::Key_Return);
          } else {
            for (auto *button : box->buttons())
              if (box->buttonRole(button) == QMessageBox::DestructiveRole)
                button->click();
          }
        } catch (...) {
          failure = std::current_exception();
          if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
            modal->reject();
        }
      });
      const bool closed = f.window.close();
      if (failure) std::rethrow_exception(failure);
      HDRSHOT_CHECK(visited);
      HDRSHOT_CHECK(closed == (action >= 2));
      HDRSHOT_CHECK(f.window.isVisible() == (action < 2));
    }
  }
}

void gamut_report_matches_visible_scope() {
  Fixture f;
  for (int space = 0; space < 4; ++space) {
    child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(space);
    events();
    auto *plot = f.window.vectorscope_plot();
    plot->fit();
    wheel(plot, plot->rect().center(), 120);
    const auto view = f.window.current_request().scopes.vector_zoom;
    const QPoint origin = plot->mapTo(&f.window, QPoint());
    const double dpr = plot->devicePixelRatioF();
    // Use the same RGBA raster target and parent-window origin as export.
    // QPixmap grab uses different font AA; comparing it bit-for-bit would
    // test that raster backend difference rather than gamut/view preservation.
    const QRect pixels(int(std::lround(origin.x() * dpr)), int(std::lround(origin.y() * dpr)),
                       int(std::lround(plot->width() * dpr)), int(std::lround(plot->height() * dpr)));
    QImage surface(int(std::lround(f.window.width() * dpr)),
                   int(std::lround(f.window.height() * dpr)), QImage::Format_RGBA8888);
    surface.setDevicePixelRatio(dpr);
    surface.fill(Qt::transparent);
    { QPainter painter(&surface); f.window.render(&painter); }
    const auto visible = surface.copy(pixels);
    const auto plan = f.window.report_plan();
    QImage report(plan.underlay.rgba.data(), plan.underlay.size.width,
                  plan.underlay.size.height, QImage::Format_RGBA8888);
    auto crop = report.copy(pixels);
    crop.setDevicePixelRatio(visible.devicePixelRatio());
    if (crop != visible) {
      QRect changed;
      int pixels = 0;
      for (int y = 0; y < crop.height(); ++y)
        for (int x = 0; x < crop.width(); ++x)
          if (crop.pixel(x, y) != visible.pixel(x, y)) {
            changed = changed.united(QRect(x, y, 1, 1));
            ++pixels;
          }
      std::cout << "report diff space=" << space << " pixels=" << pixels << " bounds="
                << changed.x() << ',' << changed.y() << ',' << changed.width() << ',' << changed.height() << '\n';
      const auto dir = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
      if (!dir.isEmpty()) {
        crop.save(dir + "/report_difference.png");
        visible.save(dir + "/window_difference.png");
      }
    }
    HDRSHOT_CHECK(crop == visible);
    HDRSHOT_CHECK(f.window.current_request().scopes.vector_zoom == view);
  }
}

void pending_controls_cannot_export_mixed_report() {
  Fixture f;
  int exported = 0;
  f.window.set_export_handler(
      [&](analysis::ExportAction, analysis::ReportPlan) { ++exported; });
  child<QComboBox>(f.window, "analyzerBlur")->setCurrentIndex(1);
  // Deliberately do not drain the event queue between edit and export.
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 0);
  events();
  QEventLoop refinement;
  QTimer::singleShot(220, &refinement, &QEventLoop::quit);
  refinement.exec();
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 1);
}

void marker_states_are_not_implicit_full_image_means() {
  Fixture f;
  f.add_samples();
  auto *plot = f.window.vectorscope_plot();
  const auto baseline = plot->grab().toImage();
  HDRSHOT_CHECK(f.last_result->mask_mean.valid_count > 0);
  auto no_mean = std::make_shared<analysis::ResultData>(*f.last_result);
  no_mean->mask_mean.valid_count = 0;
  plot->set_result(no_mean, false);
  HDRSHOT_CHECK(plot->grab().toImage() == baseline);
  plot->set_result(f.last_result, false);
  plot->set_mask_enabled(true);
  HDRSHOT_CHECK(plot->grab().toImage() != baseline);
  plot->set_mask_enabled(false);
  auto hover = std::make_shared<analysis::ResultData>(*f.last_result);
  HDRSHOT_CHECK(!hover->samples.empty());
  hover->samples.front().request.id = 0;
  plot->set_transient_hidden(false);
  plot->set_result(hover, false);
  HDRSHOT_CHECK(plot->grab().toImage() != baseline);
  plot->set_transient_hidden(true);
  HDRSHOT_CHECK(plot->grab().toImage() == baseline);
}

void pending_settings_do_not_relabel_old_results() {
  Fixture f;
  f.add_samples();
  analysis::Request pending;
  f.window.set_request_handler(
      [&](analysis::Request value) { pending = value; });
  events();
  HDRSHOT_CHECK(!f.window.vectorscope_plot()->is_pending());
  child<QToolButton>(f.window, "analyzerTool1")->click();
  mouse(f.window.source_widget(), QEvent::MouseMove,
        f.window.source_widget()->local_at({60, 40}), Qt::NoButton,
        Qt::NoButton);
  // Hover only does not invalidate already matched statistics.
  HDRSHOT_CHECK(!f.window.vectorscope_plot()->is_pending());
  child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(1);
  HDRSHOT_CHECK(f.window.vectorscope_plot()->is_pending());
  HDRSHOT_CHECK(f.window.waveform_plot()->is_pending());
  auto *primary = child<AnalyzerReadingGrid>(f.window, "analyzerSwatchPrimary1");
  HDRSHOT_CHECK(primary->isVisible() && primary->groups().size() == 1);
  HDRSHOT_CHECK(primary->groups()[0].kind == AnalyzerReadingKind::linear_nits);
  for (const auto &channel : primary->groups()[0].channels)
    HDRSHOT_CHECK(channel.value == "—");
  child<QToolButton>(f.window, "analyzerCopySwatch1")->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() == "#1 · 20, 20 · 1×1\n—");
  events();
  f.window.accept_result(f.last_result);
  HDRSHOT_CHECK(primary->groups()[0].channels[0].value == "—");
  HDRSHOT_CHECK(f.window.vectorscope_plot()->is_pending());
  auto work = analysis::prepare_work({180, 112}, f.pixels, pending.settings);
  HDRSHOT_CHECK(work.has_value());
  auto next =
      analysis::analyze_cpu({180, 112}, f.pixels, work.value(), pending);
  HDRSHOT_CHECK(next.has_value());
  f.window.accept_result(
      std::make_shared<analysis::ResultData>(std::move(next.value())));
  events();
  HDRSHOT_CHECK(!f.window.vectorscope_plot()->is_pending());
  HDRSHOT_CHECK(primary->groups()[0].channels[0].value != "—");
  child<QComboBox>(f.window, "analyzerBlur")->setCurrentIndex(1);
  HDRSHOT_CHECK(primary->groups()[0].channels[0].value == "—");
  HDRSHOT_CHECK(f.window.vectorscope_plot()->is_pending());
}

void tools_are_exclusive_and_repeat_is_noop() {
  Fixture f(true, R"({"version":1,"picker":true,"maskArmed":true})");
  for (int tool : {2, 1, 0, 1, 2}) {
    auto *button = child<QToolButton>(f.window, ("analyzerTool" + QString::number(tool)).toUtf8().constData());
    button->click();
    events();
    const int requests = f.requests;
    for (int repeat = 0; repeat < 3; ++repeat)
      button->click();
    events();
    HDRSHOT_CHECK(f.requests == requests);
    for (int other = 0; other < 3; ++other)
      HDRSHOT_CHECK(child<QToolButton>(f.window, ("analyzerTool" + QString::number(other)).toUtf8().constData())->isChecked() == (other == tool));
  }
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerToolSeparator0")->isVisible());
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerToolSeparator1")->isVisible());
}

void picker_options_activate_tool_and_hue_names() {
  Fixture f;
  auto *picker = child<QToolButton>(f.window, "analyzerTool1");
  auto *mask = child<QToolButton>(f.window, "analyzerTool2");
  auto *size = child<QComboBox>(f.window, "analyzerSampleSize");
  mask->click();
  size->setCurrentIndex((size->currentIndex()+1)%size->count());
  HDRSHOT_CHECK(picker->isChecked() && !mask->isChecked());
  mask->click();
  child<QCheckBox>(f.window, "analyzerReading0")->click();
  HDRSHOT_CHECK(picker->isChecked() && !mask->isChecked());
  auto *hist = child<QComboBox>(f.window, "analyzerHistogramMode");
  HDRSHOT_CHECK(hist->itemText(hist->findData(int(analysis::HistogramMode::hue))) == "Hue TP");
  const double before = f.window.histogram_plot()->plot_rect().height();
  hist->setCurrentIndex(hist->findData(int(analysis::HistogramMode::hue)));
  HDRSHOT_CHECK(f.window.histogram_plot()->plot_rect().height() >= before + 17.);
  child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(1);
  HDRSHOT_CHECK(hist->currentText() == "Hue a*b*");
}
void lagged_hover_keeps_completed_markers_until_replaced() {
  Fixture f;
  child<QComboBox>(f.window, "analyzerSampleSize")->setCurrentIndex(5);
  events(); // Exercise the largest region, not only its 1x1 mean marker.
  analysis::Request pending;
  f.window.set_request_handler([&](auto r) { pending = r; });
  auto *source = f.window.source_widget();
  auto *readout = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
  const auto complete = [&](const analysis::Request &r) {
    auto next = analysis::analyze_cpu({180, 112}, f.pixels, f.work, r);
    HDRSHOT_CHECK(next.has_value());
    f.window.accept_result(std::make_shared<analysis::ResultData>(std::move(next.value())));
    events();
  };
  const auto images = [&] {
    return std::array<QImage, 3>{f.window.waveform_plot()->grab().toImage(),
        f.window.histogram_plot()->grab().toImage(), f.window.vectorscope_plot()->grab().toImage()};
  };
  source->hover_changed(QPointF(48, 38)); events(); complete(pending);
  auto held = images();
  auto held_text = readout->text();
  HDRSHOT_CHECK(!held_text.isEmpty() && held_text != "—");
  // Deliberately one completed result behind a moving cursor. No frame may
  // clear markers/values just because it is not at the newest requested point.
  for (int i = 0; i < 12; ++i) {
    source->hover_changed(QPointF(52+i*2, 40+i)); events();
    HDRSHOT_CHECK(images() == held);
    HDRSHOT_CHECK(readout->text() == held_text);
    const auto older = pending;
    source->hover_changed(QPointF(53+i*2, 41+i)); events();
    HDRSHOT_CHECK(images() == held);
    complete(older);
    HDRSHOT_CHECK(!f.window.waveform_plot()->is_pending());
    HDRSHOT_CHECK(readout->text() != "—");
    const auto next = images();
    HDRSHOT_CHECK(next != held);
    held = next; held_text = readout->text();
  }
  // Leaving still clears transient content; delayed completion cannot restore it.
  const auto late = pending;
  source->hover_changed(std::nullopt); events();
  const auto cleared = images();
  HDRSHOT_CHECK(cleared != held && readout->text().isEmpty());
  complete(late);
  HDRSHOT_CHECK(images() == cleared && readout->text().isEmpty());
}
void vector_pan_defers_detail_and_report_checks_center() {
  Fixture f;
  auto *plot = f.window.vectorscope_plot();
  auto options = f.window.current_request().scopes;
  options.vector_zoom = 10.;
  plot->set_options(options); plot->options_changed(options);
  QEventLoop settle; QTimer::singleShot(210, &settle, &QEventLoop::quit); settle.exec();
  events();
  const auto prior = f.window.current_request();
  analysis::Request pending;
  f.window.set_request_handler([&](auto r) { pending = r; });
  const QPointF center = plot->plot_rect().center();
  wheel(plot, center, 0, {50, 20});
  HDRSHOT_CHECK(f.window.current_request().scopes.vector_pan != prior.scopes.vector_pan);
  HDRSHOT_CHECK(analysis::same_statistics_request(prior, f.window.current_request()));
  HDRSHOT_CHECK(!plot->is_pending());
  QTimer::singleShot(210, &settle, &QEventLoop::quit); settle.exec(); events();
  HDRSHOT_CHECK(!analysis::same_vector_detail_request(prior, pending));
  HDRSHOT_CHECK(pending.scopes.vector_detail_width == prior.scopes.vector_detail_width);
  auto next = analysis::analyze_cpu({180,112}, f.pixels, f.work, pending);
  HDRSHOT_CHECK(next.has_value());
  auto stale = std::make_shared<analysis::ResultData>(next.value());
  stale->vector_detail_center = {};
  f.window.accept_result(stale);
  int exports = 0;
  f.window.set_export_handler([&](auto, auto) { ++exports; });
  child<QToolButton>(f.window, "analyzerSave")->click(); events();
  HDRSHOT_CHECK(exports == 0);
  f.window.accept_result(std::make_shared<analysis::ResultData>(std::move(next.value())));
  events();
  child<QToolButton>(f.window, "analyzerSave")->click(); events();
  HDRSHOT_CHECK(exports == 1);
  plot->fit();
  HDRSHOT_CHECK((f.window.current_request().scopes.vector_pan == std::array<double,2>{}));
}
void native_surface_hover_and_interrupted_gesture_recover() {
  Fixture f;
  auto *source = f.window.source_widget();
  auto *surface = source->presentation_surface();
  HDRSHOT_CHECK(surface->hasMouseTracking());
  const auto p = source->local_at({70, 50});
  const auto phased_wheel = [&](Qt::ScrollPhase phase, QPoint angle = {}) {
    QWheelEvent event(p, surface->mapToGlobal(p.toPoint()), {}, angle,
                      Qt::NoButton, Qt::NoModifier, phase, false);
    QApplication::sendEvent(surface, &event);
  };
  phased_wheel(Qt::ScrollBegin);
  phased_wheel(Qt::ScrollEnd);
  HDRSHOT_CHECK(source->transform().fit);
  const double original_scale = source->effective_scale();
  phased_wheel(Qt::ScrollBegin);
  phased_wheel(Qt::ScrollUpdate, {0, 80});
  phased_wheel(Qt::ScrollEnd);
  HDRSHOT_CHECK_NEAR(source->effective_scale(), original_scale, 1e-9);
  HDRSHOT_CHECK(source->transform().pan == QPointF(0, 10));
  source->fit();
  mouse(surface, QEvent::MouseMove, p, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout")->text().contains("Y · nit"));
  child<QToolButton>(f.window, "analyzerTool1")->click();
  QNativeGestureEvent begin(Qt::BeginNativeGesture, QPointingDevice::primaryPointingDevice(), 2,
                            p, p, source->mapToGlobal(p.toPoint()), 0, {});
  QApplication::sendEvent(surface, &begin);
  // A synthesized move during the active gesture must keep the picker hidden.
  const QPointF next = source->local_at({105, 65});
  QMouseEvent synthesized(QEvent::MouseMove, next, next,
                          QPointF(surface->mapToGlobal(next.toPoint())),
                          Qt::NoButton, Qt::NoButton, Qt::NoModifier,
                          Qt::MouseEventSynthesizedByQt);
  QApplication::sendEvent(surface, &synthesized);
  HDRSHOT_CHECK(!source->transient_visible());
  // A missing native End must recover on the next genuine no-button move,
  // without requiring the click that used to restore hover.
  const auto fixed_count = [&] {
    const auto &samples = f.window.current_request().samples;
    return std::count_if(samples.begin(), samples.end(),
                         [](const auto &sample) { return sample.id != 0; });
  };
  const auto before_recovery = fixed_count();
  mouse(surface, QEvent::MouseMove, next, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(source->transient_visible());
  HDRSHOT_CHECK(fixed_count() == before_recovery);
  QEventLoop recovery;
  QTimer::singleShot(30, &recovery, &QEventLoop::quit);
  recovery.exec();
  const auto &recovered_samples = f.window.current_request().samples;
  const QPointF recovered_source = source->source_at(next);
  HDRSHOT_CHECK(std::any_of(recovered_samples.begin(), recovered_samples.end(),
                            [&](const auto &sample) {
                              return sample.id == 0 &&
                                     sample.x == int(std::floor(recovered_source.x())) &&
                                     sample.y == int(std::floor(recovered_source.y()));
                            }));
  HDRSHOT_CHECK(child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout")->text().contains("Y · nit"));
  // Wheel streams can lose ScrollEnd by the same route.
  phased_wheel(Qt::ScrollBegin);
  HDRSHOT_CHECK(!source->transient_visible());
  mouse(surface, QEvent::MouseMove, p, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(source->transient_visible());
  // A real two-finger touch stream remains active through mouse moves until
  // Qt delivers TouchEnd, even if its preceding native Begin lost End.
  QApplication::sendEvent(surface, &begin);
  const QList<QEventPoint> contacts{
      {1, QEventPoint::State::Pressed, p, surface->mapToGlobal(p.toPoint())},
      {2, QEventPoint::State::Pressed, p + QPointF(20, 0),
       surface->mapToGlobal((p + QPointF(20, 0)).toPoint())}};
  QTouchEvent touch_begin(QEvent::TouchBegin,
                          QPointingDevice::primaryPointingDevice(),
                          Qt::NoModifier, contacts);
  QApplication::sendEvent(source, &touch_begin);
  mouse(surface, QEvent::MouseMove, next, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(!source->transient_visible());
  const QList<QEventPoint> released{
      {1, QEventPoint::State::Released, p, surface->mapToGlobal(p.toPoint())},
      {2, QEventPoint::State::Released, p + QPointF(20, 0),
       surface->mapToGlobal((p + QPointF(20, 0)).toPoint())}};
  QTouchEvent touch_end(QEvent::TouchEnd,
                        QPointingDevice::primaryPointingDevice(),
                        Qt::NoModifier, released);
  QApplication::sendEvent(source, &touch_end);
  // Directly injected QEventPoint positions default to (0,0) in the offscreen
  // plugin, so the End itself may leave hover empty; the next ordinary move
  // proves the touch gate has been released.
  mouse(surface, QEvent::MouseMove, next, Qt::NoButton, Qt::NoButton);
  HDRSHOT_CHECK(source->transient_visible());
  // A click after recovery still adds exactly one pin.
  click(surface, p);
  const auto request = f.window.current_request();
  HDRSHOT_CHECK(std::count_if(request.samples.begin(), request.samples.end(), [](const auto &s) { return s.id != 0; }) == 1);
  child<QToolButton>(f.window, "analyzerTool2")->click();
  const QSize size = source->size();
  const QRectF image = source->image_rect();
  const auto from = source->local_at({35, 25});
  mouse(surface, QEvent::MouseButtonPress, from, Qt::LeftButton, Qt::LeftButton);
  for (int i = 0; i < 6; ++i) {
    mouse(source, QEvent::MouseMove, from + QPointF(10 + i * 5, 10 + i * 3), Qt::NoButton, Qt::LeftButton);
    HDRSHOT_CHECK(source->size() == size);
    HDRSHOT_CHECK(source->image_rect() == image);
  }
  mouse(source, QEvent::MouseButtonRelease, from + QPointF(35, 25), Qt::LeftButton, Qt::NoButton);
  HDRSHOT_CHECK(f.window.current_request().mask.enabled);
}

void scope_gain_commits_only_enter_and_never_analyzes() {
  Fixture f;
  auto *gain = child<QLineEdit>(f.window, "analyzerVectorGain");
  const int requests = f.requests;
  gain->setText("2.25");
  events();
  HDRSHOT_CHECK_NEAR(f.window.vectorscope_plot()->display_gain(), 1., 1e-9);
  HDRSHOT_CHECK_NEAR(f.window.waveform_plot()->display_gain(), 1., 1e-9);
  child<QComboBox>(f.window, "analyzerBlur")->setFocus();
  events();
  HDRSHOT_CHECK_NEAR(f.window.vectorscope_plot()->display_gain(), 1., 1e-9);
  key(gain, Qt::Key_Return);
  HDRSHOT_CHECK_NEAR(f.window.vectorscope_plot()->display_gain(), 2.25, 1e-9);
  HDRSHOT_CHECK_NEAR(f.window.waveform_plot()->display_gain(), 2.25, 1e-9);
  HDRSHOT_CHECK_NEAR(f.window.histogram_plot()->display_gain(), 1., 1e-9);
  HDRSHOT_CHECK(f.requests == requests);
  for (const auto text : {"0", "3.001", "not a number", "nan"}) {
    gain->setText(text);
    key(gain, Qt::Key_Return);
    HDRSHOT_CHECK_NEAR(f.window.vectorscope_plot()->display_gain(), 2.25, 1e-9);
    HDRSHOT_CHECK_NEAR(f.window.waveform_plot()->display_gain(), 2.25, 1e-9);
  }
  gain->setText("0.1");
  key(gain, Qt::Key_Return);
  HDRSHOT_CHECK_NEAR(f.window.vectorscope_plot()->display_gain(), .1, 1e-9);
  gain->setText("3");
  key(gain, Qt::Key_Return);
  gain->setText("1.4"); // draft never becomes the exported or persisted value
  const auto plan = f.window.report_plan();
  HDRSHOT_CHECK(!plan.underlay.rgba.empty());
  HDRSHOT_CHECK(gain->text() == "1.4");
  Fixture restored(true, f.window.preferences_json());
  HDRSHOT_CHECK_NEAR(restored.window.vectorscope_plot()->display_gain(), 3., 1e-9);
  HDRSHOT_CHECK_NEAR(restored.window.waveform_plot()->display_gain(), 3., 1e-9);
  HDRSHOT_CHECK_NEAR(restored.window.histogram_plot()->display_gain(), 1., 1e-9);
  HDRSHOT_CHECK(f.requests == requests);
}

void preferences_reset_views_without_pixels_or_stale_close_write() {
  Fixture f;
  f.window.resize(1150, 740);
  wheel(f.window.waveform_plot(), {100, 80}, 120);
  wheel(f.window.histogram_plot(), {100, 80}, 120);
  wheel(f.window.vectorscope_plot(), {100, 80}, 120);
  events();
  const auto before = f.window.current_request();
  auto stored = f.window.preferences_json();
  auto json = QJsonDocument::fromJson(QByteArray::fromStdString(stored)).object();
  HDRSHOT_CHECK(json.value("windowWidth").toInt() == 1150);
  HDRSHOT_CHECK(json.value("windowHeight").toInt() == 740);
  for (const auto *key : {"waveZoom", "wavePan", "histogramZoom", "histogramPan", "vectorZoom"})
    HDRSHOT_CHECK(!json.contains(key));
  // Simulate old persisted settings. New windows ignore only image-view keys.
  json["waveZoom"] = 8.; json["wavePan"] = .4;
  json["histogramZoom"] = 16.; json["histogramPan"] = .3;
  json["vectorZoom"] = 4.;
  json["blur"] = .5;
  f.window.add_swatch({40, 20}, 31);
  f.window.source_widget()->zoom_at({100, 80}, 2);
  Fixture restored(false, QJsonDocument(json).toJson().toStdString());
  HDRSHOT_CHECK(restored.window.source_widget()->transform().fit);
  HDRSHOT_CHECK(restored.window.current_request().samples.empty());
  HDRSHOT_CHECK(!restored.window.current_request().mask.enabled);
  HDRSHOT_CHECK(restored.window.current_request().scopes.amplitude_view == analysis::AxisView{});
  HDRSHOT_CHECK(restored.window.current_request().scopes.histogram_view == analysis::AxisView{});
  HDRSHOT_CHECK_NEAR(restored.window.current_request().scopes.vector_zoom, 1., 1e-9);
  HDRSHOT_CHECK_NEAR(restored.window.current_request().settings.blur_sigma_px, 0., 1e-9);
  HDRSHOT_CHECK(f.window.current_request().scopes.amplitude_view == before.scopes.amplitude_view);
  HDRSHOT_CHECK(f.window.current_request().scopes.histogram_view == before.scopes.histogram_view);
  HDRSHOT_CHECK_NEAR(f.window.current_request().scopes.vector_zoom, before.scopes.vector_zoom, 1e-9);
  Fixture next(true, restored.window.preferences_json());
  HDRSHOT_CHECK(next.window.current_request().scopes.amplitude_view == analysis::AxisView{});
  HDRSHOT_CHECK(next.window.current_request().scopes.histogram_view == analysis::AxisView{});
  HDRSHOT_CHECK(next.window.current_request().scopes.vector_zoom == 1.);
  int writes = 0;
  f.window.set_preferences_changed([&](std::string) { ++writes; });
  // Closing an older window must not replace another window's newer options.
  f.window.set_close_confirmation([] { return true; });
  f.window.close();
  HDRSHOT_CHECK(writes == 0);
}

void view_changes_coalesce_present_and_defer_refinement() {
  Fixture f;
  int presents = 0;
  f.window.set_present_handler([&](auto, auto) { ++presents; });
  const int requests = f.requests;
  for (int i = 0; i < 80; ++i)
    f.window.source_widget()->zoom_at({100, 80}, 1.001);
  HDRSHOT_CHECK(presents == 0);
  HDRSHOT_CHECK(f.requests == requests);
  QEventLoop loop;
  QTimer::singleShot(40, &loop, &QEventLoop::quit);
  loop.exec();
  HDRSHOT_CHECK(presents >= 1 && presents <= 2);
  int dispatched = 0;
  f.window.set_request_handler([&](auto) { ++dispatched; });
  events();
  const int baseline = dispatched;
  wheel(f.window.waveform_plot(), {100, 80}, 120);
  wheel(f.window.histogram_plot(), {100, 80}, 120);
  wheel(f.window.vectorscope_plot(), {100, 80}, 120);
  HDRSHOT_CHECK(dispatched == baseline);
  HDRSHOT_CHECK(!f.window.waveform_plot()->is_pending());
  HDRSHOT_CHECK(!f.window.vectorscope_plot()->is_pending());
  const auto current = f.window.current_request();
  QTimer::singleShot(220, &loop, &QEventLoop::quit);
  loop.exec();
  HDRSHOT_CHECK(dispatched <= baseline + 1);
  HDRSHOT_CHECK(f.window.current_request().scopes.wave_height >= current.scopes.wave_height);
  f.window.set_present_handler({});
}

void native_pan_pinch_and_cancel_preserve_source_coordinates() {
  Fixture f;
  f.add_samples();
  auto *source = f.window.source_widget();
  const QPointF local = source->local_at({70, 50});
  const auto gesture = [&](Qt::NativeGestureType type, double value = 0.,
                           QPointF delta = {}) {
    QNativeGestureEvent event(
        type, QPointingDevice::primaryPointingDevice(), 2, local, local,
        source->mapToGlobal(local.toPoint()), value, delta);
    QApplication::sendEvent(source, &event);
    events();
  };
  const auto start = source->transform();
  const auto anchor = source->source_at(local);
  const double scale = source->effective_scale();
  const QSize gesture_size = source->size();
  const auto geometry_dump = [&] {
    QStringList rows;
    for (auto *widget : source->parentWidget()->findChildren<QWidget *>(QString(), Qt::FindDirectChildrenOnly))
      rows << QString("%1:%2,%3,%4,%5 hidden%6").arg(widget->objectName())
                  .arg(widget->x()).arg(widget->y()).arg(widget->width()).arg(widget->height()).arg(widget->isHidden());
    return QString("window%1x%2 panel%3x%4 ")
               .arg(f.window.width()).arg(f.window.height())
               .arg(source->parentWidget()->width()).arg(source->parentWidget()->height()) + rows.join(";");
  };
  const auto geometry_before = geometry_dump();
  const auto pinned = f.window.current_request().samples.size();
  gesture(Qt::BeginNativeGesture);
  HDRSHOT_CHECK(!source->transient_visible());
  gesture(Qt::ZoomNativeGesture, .25);
  if (std::abs(source->source_at(local).y() - anchor.y()) > 1e-6)
    std::cerr << "GESTURE_GEOMETRY before=" << gesture_size.width() << 'x' << gesture_size.height()
              << " after=" << source->width() << 'x' << source->height()
              << " pan=" << start.pan.x() << ',' << start.pan.y() << "->"
              << source->transform().pan.x() << ',' << source->transform().pan.y()
              << " local=" << local.x() << ',' << local.y() << '\n'
              << "BEFORE " << geometry_before.toStdString() << '\n'
              << "AFTER " << geometry_dump().toStdString() << '\n';
  HDRSHOT_CHECK_NEAR(source->effective_scale(), scale * 1.25, 1e-6);
  HDRSHOT_CHECK_NEAR(source->source_at(local).x(), anchor.x(), 1e-6);
  HDRSHOT_CHECK_NEAR(source->source_at(local).y(), anchor.y(), 1e-6);
  const auto pan = source->transform().pan;
  gesture(Qt::PanNativeGesture, 0., {12, -9});
  HDRSHOT_CHECK(source->transform().pan == pan + QPointF(12, -9));
  key(source, Qt::Key_Escape);
  HDRSHOT_CHECK(source->transform().fit == start.fit);
  HDRSHOT_CHECK(source->transform().pan == start.pan);
  HDRSHOT_CHECK(f.window.isVisible());
  // End commits the second gesture, while escape restored the first.
  gesture(Qt::BeginNativeGesture);
  gesture(Qt::ZoomNativeGesture, .5);
  gesture(Qt::EndNativeGesture);
  HDRSHOT_CHECK_NEAR(source->effective_scale(), scale * 1.5, 1e-6);
  HDRSHOT_CHECK(f.window.current_request().samples.size() <= pinned + 1);
  HDRSHOT_CHECK(!f.window.current_request().mask.enabled);
}

void same_resolution_pan_refines_and_report_rejects_old_detail() {
  Fixture f;
  QEventLoop loop;
  const auto settle = [&] {
    QTimer::singleShot(240, &loop, &QEventLoop::quit);
    loop.exec();
  };
  settle();
  auto options = f.window.current_request().scopes;
  options.amplitude_view = {8., .2};
  f.window.waveform_plot()->options_changed(options);
  settle();
  const auto prior = f.window.current_request();
  HDRSHOT_CHECK(prior.scopes.wave_detail_width > 0);
  HDRSHOT_CHECK(f.last_result->waveform_detail_view == prior.scopes.amplitude_view);
  const int preparations = f.work_preparations;
  int dispatched = 0;
  analysis::Request pending;
  f.window.set_request_handler([&](analysis::Request request) {
    ++dispatched;
    pending = std::move(request);
  });
  events();
  const int baseline = dispatched;
  options = prior.scopes;
  options.amplitude_view.pan = .3;
  f.window.waveform_plot()->options_changed(options);
  events();
  HDRSHOT_CHECK(dispatched == baseline);
  HDRSHOT_CHECK(!f.window.waveform_plot()->is_pending());
  settle();
  HDRSHOT_CHECK(dispatched == baseline + 1);
  HDRSHOT_CHECK(analysis::same_statistics_request(prior, pending));
  HDRSHOT_CHECK(!analysis::same_detail_request(prior, pending));
  HDRSHOT_CHECK(pending.scopes.wave_detail_width == prior.scopes.wave_detail_width);
  HDRSHOT_CHECK(pending.scopes.wave_detail_height == prior.scopes.wave_detail_height);
  HDRSHOT_CHECK(f.work_preparations == preparations);
  int exported = 0;
  f.window.set_export_handler([&](auto, auto) { ++exported; });
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 0);
  auto result = analysis::analyze_cpu({180, 112}, f.pixels, f.work, pending);
  HDRSHOT_CHECK(result.has_value());
  f.window.accept_result(std::make_shared<analysis::ResultData>(std::move(result.value())));
  events();
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 1);
}

void capped_vector_viewport_refines_and_report_rejects_uncovered_result() {
  Fixture f;
  const auto settle = [&] {
    QEventLoop loop;
    QTimer::singleShot(240, &loop, &QEventLoop::quit);
    loop.exec(); events();
  };
  // A standalone production plot is free of the offscreen screen-size clamp.
  auto *plot = f.window.vectorscope_plot();
  struct RestoreParent {
    QWidget *plot, *parent;
    ~RestoreParent() { plot->setParent(parent); }
  } restore{plot, plot->parentWidget()};
  plot->setParent(nullptr);
  plot->resize(2200, 240);
  plot->show();
  auto options = f.window.current_request().scopes;
  options.vector_zoom = 20.;
  plot->options_changed(options);
  settle();
  const auto prior = f.window.current_request();
  HDRSHOT_CHECK(prior.scopes.vector_viewport_width > 2048);
  HDRSHOT_CHECK(prior.scopes.vector_detail_width == 2048);
  const auto extents = analysis::vector_domain_extents(prior.settings, prior.scopes.vector_mode,
      unsigned(std::ceil(plot->plot_rect().width() * plot->devicePixelRatioF())),
      unsigned(std::ceil(plot->plot_rect().height() * plot->devicePixelRatioF())));
  HDRSHOT_CHECK_NEAR(f.last_result->vector_detail_x_extent * 20., extents[0], 1e-12);
  HDRSHOT_CHECK_NEAR(f.last_result->vector_detail_y_extent * 20., extents[1], 1e-12);
  analysis::Request pending;
  f.window.set_request_handler([&](auto request) { pending = request; });
  plot->resize(2500, 240);
  settle();
  HDRSHOT_CHECK(pending.scopes.vector_detail_width == prior.scopes.vector_detail_width);
  HDRSHOT_CHECK(pending.scopes.vector_detail_height == prior.scopes.vector_detail_height);
  HDRSHOT_CHECK(analysis::same_statistics_request(prior, pending));
  HDRSHOT_CHECK(!analysis::same_vector_detail_request(prior, pending));
  int exported = 0;
  f.window.set_export_handler([&](auto, auto) { ++exported; });
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 0);
  // Also reject an otherwise current result produced with the old capped aspect.
  auto result = analysis::analyze_cpu({180, 112}, f.pixels, f.work, pending);
  HDRSHOT_CHECK(result.has_value());
  auto stale = std::make_shared<analysis::ResultData>(result.value());
  const auto old = analysis::vector_domain_extents(pending.settings, pending.scopes.vector_mode,
      pending.scopes.vector_detail_width, pending.scopes.vector_detail_height);
  stale->vector_detail_x_extent = old[0] / pending.scopes.vector_zoom;
  stale->vector_detail_y_extent = old[1] / pending.scopes.vector_zoom;
  f.window.accept_result(stale); events();
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 0);
  f.window.accept_result(std::make_shared<analysis::ResultData>(std::move(result.value()))); events();
  child<QToolButton>(f.window, "analyzerSave")->click();
  HDRSHOT_CHECK(exported == 1);
}

void wave_mode_switch_replans_detail_resolution() {
  Fixture f;
  auto options = f.window.current_request().scopes;
  options.amplitude_view = {20., .2};
  f.window.waveform_plot()->options_changed(options);
  for (int kind : {1, 0}) {
    child<QComboBox>(f.window, "analyzerWaveKind")->setCurrentIndex(kind);
    events();
    const auto &o = f.window.current_request().scopes;
    const int lanes = o.wave_mode == analysis::WaveMode::parade_intensity_rgb ? 4
                    : o.wave_mode == analysis::WaveMode::parade_rgb ? 3 : 1;
    const auto expected = std::clamp(int(std::ceil(f.window.waveform_plot()->plot_rect().width() *
        f.window.waveform_plot()->devicePixelRatioF() / lanes)), 16, 2048);
    HDRSHOT_CHECK(o.wave_detail_width == unsigned(expected));
  }
}
void small_screen_restore_clamps_without_replacing_large_preference() {
  const auto screens = QGuiApplication::screens();
  HDRSHOT_CHECK(screens.size() >= 2);
  QScreen *small = screens[1];
  HDRSHOT_CHECK(small->availableGeometry().width() < screens[0]->availableGeometry().width());
  AnalyzerWindow window({std::make_shared<FixtureSource>(), 1, true},
                        R"({"version":1,"windowWidth":6000,"windowHeight":4000})");
  window.set_close_confirmation([] { return true; });
  // setScreen does not move a window within a virtual desktop. Establish the
  // small-screen position before native creation and its geometry-based routing.
  window.move(small->availableGeometry().topLeft());
  (void)window.winId();
  window.windowHandle()->setScreen(small);
  window.show();
  events();
  const auto available = small->availableGeometry();
  HDRSHOT_CHECK(window.screen() == small);
  HDRSHOT_CHECK(window.width() <= available.width());
  HDRSHOT_CHECK(window.height() <= available.height() - 32);
  HDRSHOT_CHECK(available.contains(window.geometry()));
  const auto saved = QJsonDocument::fromJson(
      QByteArray::fromStdString(window.preferences_json())).object();
  HDRSHOT_CHECK(saved.value("windowWidth").toInt() == 6000);
  HDRSHOT_CHECK(saved.value("windowHeight").toInt() == 4000);
  HDRSHOT_CHECK(window.source_widget()->transform().fit);
  HDRSHOT_CHECK(window.current_request().samples.empty());
  window.close();
}

void newly_visible_vector_checks_its_first_full_domain() {
  Fixture f(true, R"({"version":1,"vectorVisible":false})");
  QEventLoop loop;
  const auto settle = [&] {
    QTimer::singleShot(240, &loop, &QEventLoop::quit);
    loop.exec();
  };
  settle();
  // Do not let an incidental splitter resize conceal the missing result-domain
  // invalidation: this test specifically covers the newly available grid.
  for (auto *plot : {f.window.waveform_plot(), f.window.histogram_plot(),
                     f.window.vectorscope_plot()})
    plot->surface_resized = {};
  int requests = 0;
  analysis::Request latest;
  f.window.set_request_handler([&](analysis::Request request) {
    ++requests;
    latest = request;
    auto result = analysis::analyze_cpu({180, 112}, f.pixels, f.work, request);
    HDRSHOT_CHECK(result.has_value());
    if (request.scopes.vector_visible) {
      // Synthetic wide-domain metadata makes the refinement need deterministic
      // without changing source pixels or lowering the production sample count.
      result.value().vector_grid_x_extent = 16.;
      result.value().vector_grid_y_extent = 16.;
    }
    f.window.accept_result(std::make_shared<analysis::ResultData>(std::move(result.value())));
  });
  events();
  const int baseline = requests;
  child<QCheckBox>(f.window, "analyzerVisible2")->setChecked(true);
  events();
  HDRSHOT_CHECK(requests == baseline + 1);
  HDRSHOT_CHECK(latest.scopes.vector_zoom == 1.);
  HDRSHOT_CHECK(latest.scopes.vector_detail_width == 0);
  settle();
  HDRSHOT_CHECK(requests >= baseline + 2);
  HDRSHOT_CHECK(latest.scopes.vector_detail_width > 0);
  HDRSHOT_CHECK(latest.scopes.vector_detail_height > 0);
  HDRSHOT_CHECK(latest.scopes.vector_zoom == 1.);
}

void combo_indicators_render_and_style_is_local() {
  auto *application_style = qApp->style();
  Fixture f;
  HDRSHOT_CHECK(qApp->style() == application_style);
  for (auto *combo : f.window.findChildren<QComboBox *>()) {
    if (!combo->isVisible())
      continue;
    const auto image = combo->grab().toImage();
    const double ratio = combo->devicePixelRatioF();
    int light = 0;
    for (int y = int((combo->height() * .5 - 5) * ratio);
         y < int((combo->height() * .5 + 5) * ratio); ++y)
      for (int x = int((combo->width() - 16) * ratio);
           x < int((combo->width() - 4) * ratio); ++x) {
        const auto color = image.pixelColor(x, y);
        if (color.red() > 150 && color.green() > 150 && color.blue() > 150)
          ++light;
      }
    HDRSHOT_CHECK(light >= 6);
  }
}

void headers_center_controls_and_split_icons() {
  Fixture f;
  for (const QSize size : {QSize(1280, 720), QSize(920, 640), QSize(1440, 900)}) {
    f.window.resize(size);
    events();
    int pairs = 0;
    for (auto *box : f.window.findChildren<QWidget *>()) {
      auto *layout = dynamic_cast<AnalyzerFlowLayout *>(box->layout());
      if (!layout || !box->isVisible()) continue;
      for (int a = 0; a < layout->count(); ++a) {
        const auto *first = layout->itemAt(a);
        if (first->isEmpty()) continue;
        for (int b = a + 1; b < layout->count(); ++b) {
          const auto *second = layout->itemAt(b);
          if (second->isEmpty()) continue;
          const QRect x = first->geometry(), y = second->geometry();
          if (x.top() <= y.bottom() && y.top() <= x.bottom()) {
            HDRSHOT_CHECK(std::abs(x.center().y() - y.center().y()) <= 1);
            ++pairs;
          }
        }
      }
    }
    HDRSHOT_CHECK(pairs >= 12);
  }
  for (const char *name : {"analyzerTool1", "analyzerTool2"}) {
    auto *b = child<QToolButton>(f.window, name);
    QStyleOptionToolButton option;
    option.initFrom(b);
    option.rect = b->rect();
    option.features = QStyleOptionToolButton::MenuButtonPopup | QStyleOptionToolButton::HasMenu;
    const auto menu = b->style()->subControlRect(QStyle::CC_ToolButton, &option, QStyle::SC_ToolButtonMenu, b);
    const QRect main(0, 0, menu.left(), b->height());
    HDRSHOT_CHECK(menu.width() >= 12);
    const auto image = b->grab().toImage();
    const double dpr = b->devicePixelRatioF();
    QRect ink;
    for (int y = int(4 * dpr); y < int((b->height() - 4) * dpr); ++y)
      for (int x = int(3 * dpr); x < int((menu.left() - 2) * dpr); ++x) {
        auto c = image.pixelColor(x, y);
        if (c.red() > 160 && c.green() > 160 && c.blue() > 160)
          ink = ink.united(QRect(x, y, 1, 1));
      }
    HDRSHOT_CHECK(!ink.isEmpty());
    std::cout << "ICON " << name << " center=" << ink.center().x()/dpr << ',' << ink.center().y()/dpr << " main=" << main.center().x() << ',' << main.center().y() << '\n';
    HDRSHOT_CHECK(std::abs(ink.center().x() / dpr - main.center().x()) <= 2.5);
    HDRSHOT_CHECK(std::abs(ink.center().y() / dpr - main.center().y()) <= 2.5);
  }
}

void popup_hover_is_visible_for_all_combos() {
  Fixture f;
  int checked = 0;
  for (auto *c : f.window.findChildren<QComboBox *>()) {
    if (!c->isVisible() || !c->isEnabled() || c->count() < 2) continue;
    c->showPopup();
    events();
    auto *view = c->view();
    const int first = c->currentIndex() == 0 ? 1 : 0;
    const QModelIndex item = c->model()->index(first, c->modelColumn(), c->rootModelIndex());
    view->scrollTo(item);
    events();
    const QRect rect = view->visualRect(item);
    const QPoint location(rect.right() - 10, rect.center().y());
    const auto sample = [&] {
      auto image = view->viewport()->grab().toImage();
      return image.pixelColor(int(location.x()*image.devicePixelRatio()), int(location.y()*image.devicePixelRatio()));
    };
    const QColor before = sample();
    mouse(view->viewport(), QEvent::MouseMove, location, Qt::NoButton, Qt::NoButton);
    const QColor after = sample();
    std::cout << "HOVER " << c->objectName().toStdString() << ' ' << before.name().toStdString() << " -> " << after.name().toStdString() << '\n';
    HDRSHOT_CHECK(after != before);
    HDRSHOT_CHECK(after.blue() > before.blue() + 25);
    HDRSHOT_CHECK(before == QColor("#343434") && after == QColor("#6b6b6b"));
    const auto directory = qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
    if (!directory.isEmpty() && c->objectName() == "analyzerWorkingSpace") {
      QDir().mkpath(directory);
      const auto path = directory + "/" + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz") + "_popup_hover.png";
      HDRSHOT_CHECK(view->window()->grab().save(path));
      std::cout << "[SCREENSHOT] " << path.toStdString() << '\n';
    }
    c->hidePopup();
    ++checked;
  }
  HDRSHOT_CHECK(checked >= 7);
  for (const char *name : {"analyzerSave", "analyzerTool2"}) {
    auto *b = child<QToolButton>(f.window, name);
    auto *menu = b->menu();
    HDRSHOT_CHECK(menu != nullptr && !menu->actions().empty());
    menu->popup(b->mapToGlobal(QPoint(0,b->height())));
    events();
    menu->setActiveAction(nullptr);
    const auto item = menu->actionGeometry(menu->actions().first());
    const QPoint at(item.right()-8,item.center().y());
    const auto sample = [&] { const auto image = menu->grab().toImage(); return image.pixelColor(int(at.x()*image.devicePixelRatio()),int(at.y()*image.devicePixelRatio())); };
    const auto before = sample();
    mouse(menu,QEvent::MouseMove,at,Qt::NoButton,Qt::NoButton);
    const auto after = sample();
    HDRSHOT_CHECK(after.blue() > before.blue()+25);
    HDRSHOT_CHECK(before == QColor("#343434") && after == QColor("#6b6b6b"));
    menu->hide();
  }
}

void operation_overlay_is_transparent_and_tracks_tools() {
  Fixture f;
  auto *source = f.window.source_widget();
  const double dpr = source->devicePixelRatioF();
  // No fixture pixels may leak into the operation-only bitmap.
  source->set_fixture_image({});
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(source, &leave);
  auto empty = source->presentation_overlay(dpr);
  for (int y=0; y<empty.height(); ++y)
    for (int x=0; x<empty.width(); ++x)
      HDRSHOT_CHECK(empty.pixelColor(x,y).alpha()==0);
  HDRSHOT_CHECK(empty.cacheKey() == source->presentation_overlay(dpr).cacheKey());
  analysis::SourceView presented;
  f.window.set_present_handler([&](auto view, auto surface) {
    HDRSHOT_CHECK(surface != 0);
    presented = std::move(view);
  });
  wait_events(70);
  child<QToolButton>(f.window,"analyzerTool1")->click();
  mouse(source,QEvent::MouseMove,source->local_at({60,40}),Qt::NoButton,Qt::NoButton);
  auto hover = source->presentation_overlay(dpr);
  HDRSHOT_CHECK(hover != empty);
  HDRSHOT_CHECK(source->retained_overlay(dpr) == empty);
  wait_events(70);
  HDRSHOT_CHECK(bool(presented.operation_overlay));
  const auto has_marks = [](const analysis::UiImage &image) {
    for (std::size_t i = 3; i < image.rgba.size(); i += 4)
      if (image.rgba[i]) return true;
    return false;
  };
  HDRSHOT_CHECK(has_marks(*presented.operation_overlay));
  HDRSHOT_CHECK(!f.window.source_view().operation_overlay);
  const auto report = f.window.report_plan();
  HDRSHOT_CHECK(!report.source_view.operation_overlay);
  HDRSHOT_CHECK(!has_marks(report.overlay));
  HDRSHOT_CHECK(report.source_view.target_size == presented.target_size);
  HDRSHOT_CHECK(report.source_view.scale == presented.scale);
  // Report rasterization temporarily changes overlay mode. The next display
  // frame restores the live picker while the report remains retained-only.
  wait_events(70);
  HDRSHOT_CHECK(presented.operation_overlay && has_marks(*presented.operation_overlay));
  f.window.set_present_handler({});
  QApplication::sendEvent(source,&leave);
  HDRSHOT_CHECK(source->presentation_overlay(dpr) == empty);
  f.window.add_swatch({60,40},1);
  events();
  HDRSHOT_CHECK(source->presentation_overlay(dpr) != empty);
  HDRSHOT_CHECK(source->presentation_overlay(dpr) == source->retained_overlay(dpr));
}

void false_color_display_never_changes_statistics() {
  Fixture f;
  f.add_samples();
  child<QToolButton>(f.window, "analyzerTool2")->click();
  drag(f.window.source_widget(), f.window.source_widget()->local_at({35, 25}),
       f.window.source_widget()->local_at({120, 82}));
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(f.window.source_widget(), &leave);
  events();
  const auto before = f.last_result;
  const auto assert_same_statistics = [&] {
    const auto after = f.last_result;
    HDRSHOT_CHECK(before->valid_count == after->valid_count);
    HDRSHOT_CHECK(before->mask_mean.valid_count ==
                  after->mask_mean.valid_count);
    HDRSHOT_CHECK(before->mask_mean.work_rgb_edr ==
                  after->mask_mean.work_rgb_edr);
    HDRSHOT_CHECK(before->mask_mean.intensity == after->mask_mean.intensity);
    HDRSHOT_CHECK(before->vectorscope.counts == after->vectorscope.counts);
    for (std::size_t channel = 0; channel < 4; ++channel) {
      HDRSHOT_CHECK(before->waveform[channel].counts ==
                    after->waveform[channel].counts);
      HDRSHOT_CHECK(before->histograms[channel].counts ==
                    after->histograms[channel].counts);
    }
    for (const auto &fixed : before->samples) {
      if (!fixed.request.id)
        continue;
      const auto found = std::find_if(
          after->samples.begin(), after->samples.end(), [&](const auto &value) {
            return value.request.id == fixed.request.id;
          });
      HDRSHOT_CHECK(found != after->samples.end());
      HDRSHOT_CHECK(fixed.mean.valid_count == found->mean.valid_count);
      HDRSHOT_CHECK(fixed.mean.work_rgb_edr == found->mean.work_rgb_edr);
      HDRSHOT_CHECK(fixed.mean.y_nits == found->mean.y_nits);
    }
  };
  child<QComboBox>(f.window, "analyzerSourceMode")->setCurrentIndex(1);
  events();
  assert_same_statistics();
  child<QComboBox>(f.window, "analyzerSourceMode")->setCurrentIndex(0);
  events();
  assert_same_statistics();
}

void rgb_histogram_overlap_is_order_independent_color() {
  AnalyzerScopePlot plot(AnalyzerScopePlot::Kind::histogram);
  plot.resize(600, 260);
  auto result = std::make_shared<analysis::ResultData>();
  result->valid_count = 100;
  result->settings.working_space = analysis::WorkingSpace::srgb_sdr;
  result->scopes.histogram_mode = analysis::HistogramMode::rgb;
  result->histograms[1].counts = {100, 100, 100, 0};
  result->histograms[2].counts = {100, 100, 40, 0};
  result->histograms[3].counts = {100, 0, 10, 0};
  for (auto &histogram : result->histograms)
    histogram.maximum = 100;
  plot.set_options(result->scopes);
  plot.set_result(result);
  plot.set_pending(false);
  const auto pixels = plot.grab().toImage();
  const auto rect = plot.plot_rect();
  const double ratio = plot.devicePixelRatioF();
  const auto color_at = [&](double x, double height) {
    return pixels.pixelColor(
        int((rect.left() + x * rect.width()) * ratio),
        int((rect.bottom() - height * rect.height()) * ratio));
  };
  // Equal RGB is neutral, RG-only is yellow. Unequal heights retain the red
  // upper, yellow middle and neutral lower sections; blue never paints over
  // the entire taller red/green bars.
  HDRSHOT_CHECK(color_at(.125, .5) == QColor(145, 145, 145));
  HDRSHOT_CHECK(color_at(.375, .5) == QColor(145, 145, 0));
  HDRSHOT_CHECK(color_at(.625, .8) == QColor(145, 0, 0));
  HDRSHOT_CHECK(color_at(.625, .5) == QColor(145, 145, 0));
  HDRSHOT_CHECK(color_at(.625, .2) == QColor(145, 145, 145));
}

void vector_target_labels_stay_inside_visible_edges() {
  QFont font = qApp->font();
  font.setPixelSize(11);
  const QFontMetrics metrics(font);
  for (const QSize size : {QSize(480, 120), QSize(280, 240), QSize(900, 220)}) {
    const QRectF rect(QPointF(9, 9), QSizeF(size));
    for (auto space : {analysis::WorkingSpace::srgb_sdr,
                       analysis::WorkingSpace::display_p3_pq}) {
      for (double zoom : {1., 4.}) {
        const auto calibration = analysis::vector_calibration(
            {space, 203, 0}, analysis::VectorMode::ycbcr,
            std::uint32_t(size.width()), std::uint32_t(size.height()), zoom);
        HDRSHOT_CHECK(calibration.full_targets.size() == 6);
        for (const auto &target : calibration.full_targets) {
          const auto projected =
              analysis::project_vector(target.position, calibration, zoom);
          const QPointF point(rect.left() + projected[0] * rect.width(),
                              rect.bottom() - projected[1] * rect.height());
          const QSizeF text(
              metrics.horizontalAdvance(QString::fromStdString(target.label)) +
                  2,
              metrics.height());
          const auto bounds =
              analyzer_vector_target_label_bounds(rect, point, text);
          if (rect.contains(point)) {
            HDRSHOT_CHECK(!bounds.isEmpty());
            HDRSHOT_CHECK(rect.contains(bounds));
          } else
            HDRSHOT_CHECK(bounds.isEmpty());
        }
      }
    }
    for (auto point : {rect.topLeft(), rect.topRight(), rect.bottomLeft(),
                       rect.bottomRight()})
      HDRSHOT_CHECK(rect.contains(
          analyzer_vector_target_label_bounds(rect, point, {12, 14})));
    HDRSHOT_CHECK(analyzer_vector_target_label_bounds(
                      rect, rect.bottomRight() + QPointF(1, 1), {12, 14})
                      .isEmpty());
  }
}

void swatch_pairs_use_real_clicks_and_local_updates() {
  Fixture f;
  const bool dpr2 = QApplication::primaryScreen()->devicePixelRatio() > 1.5;
  f.window.resize(1280, dpr2 ? 1000 : 1400);
  events();
  f.add_samples();
  // The DPR-dependent resize schedules a 160 ms scope refinement. Let its
  // follow-up result settle before asserting that pair gestures add no work.
  wait_events(500);
  const int requests_before = f.requests;
  auto *handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  auto *card2 = child<QWidget>(f.window, "analyzerSwatch2");
  mouse(card2, QEvent::MouseButtonPress, card2->rect().center(),
        Qt::RightButton, Qt::RightButton);
  mouse(card2, QEvent::MouseButtonRelease, card2->rect().center(),
        Qt::RightButton, Qt::NoButton);
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow1_2").empty());
  click(card2, card2->rect().center());
  events();
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow1_2"));

  // Real pointer drag from #2's handle onto #3's card. The target card must
  // receive the transient highlight while the drag is in progress.
  if (dpr2) {
    auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
    auto *scroll = panel->findChild<QScrollArea *>("analyzerSwatchScroll");
    HDRSHOT_CHECK(scroll);
    scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
    events();
  }
  auto *handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  auto *card3 = child<QWidget>(f.window, "analyzerSwatch3");
  const QPoint drop_global = card3->mapToGlobal(card3->rect().center());
  const QPoint drop_local = handle2->mapFromGlobal(drop_global);
  mouse(handle2, QEvent::MouseButtonPress, handle2->rect().center(),
        Qt::LeftButton, Qt::LeftButton);
  QCursor::setPos(drop_global);
  mouse(handle2, QEvent::MouseMove, drop_local, Qt::NoButton, Qt::LeftButton);
  HDRSHOT_CHECK(card3->property("swatchPairTarget").toBool());
  mouse(handle2, QEvent::MouseButtonRelease, drop_local, Qt::LeftButton,
        Qt::NoButton);
  // The completed pair schedules a card rebuild. Reacquire its replacement
  // after mouse() has processed queued events rather than reading the deleted
  // pre-drop card pointer.
  card3 = child<QWidget>(f.window, "analyzerSwatch3");
  HDRSHOT_CHECK(!card3->property("swatchPairTarget").toBool());
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow2_3").size() == 1);
  events();

  // Pair #1→#3 independently; all three explicit pairs coexist.
  auto *handle1_again = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1_again, handle1_again->rect().center());
  card3 = child<QWidget>(f.window, "analyzerSwatch3");
  click(card3, card3->rect().center());
  events();
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow2_3"));
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow1_3"));
  HDRSHOT_CHECK(f.requests == requests_before);

  auto *primary = child<AnalyzerReadingGrid>(f.window, "analyzerSwatchPrimary1");
  HDRSHOT_CHECK(primary->text().contains("Y · nit"));
  HDRSHOT_CHECK(primary->text().contains("R / G / B · nit"));
  for(const auto* name : {"analyzerReading4","analyzerReading5","analyzerReading6"}) child<QCheckBox>(f.window,name)->setChecked(true);
  auto *rest = child<AnalyzerReadingGrid>(f.window, "analyzerSwatchReadout1");
  HDRSHOT_CHECK(rest->text().contains("Hue / Chroma · TP"));
  QPointer<QWidget> stable_handle =
      child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  const auto value_before =
      child<QLabel>(f.window, "analyzerSwatchPairValue1_2")->text();
  auto refreshed = std::make_shared<analysis::ResultData>(*f.last_result);
  // A pointer gesture may insert the transient hover sample (id 0) first.
  // Change the fixed source of this pair, regardless of result ordering.
  const auto fixed =
      std::find_if(refreshed->samples.begin(), refreshed->samples.end(),
                   [](const auto &sample) { return sample.request.id == 1; });
  HDRSHOT_CHECK(fixed != refreshed->samples.end());
  fixed->mean.perceptual[0] += .1;
  f.window.accept_result(refreshed);
  events();
  HDRSHOT_CHECK(child<QLabel>(f.window, "analyzerSwatchPairValue1_2")->text() != value_before);
  HDRSHOT_CHECK(!stable_handle.isNull());
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairHandle1") == stable_handle.data());

  // Save images while all three pairs are present, with immutable evidence
  // names that describe the captured state.
  const QString dir = qEnvironmentVariable("HDRSHOT_SWATCH_PAIR_SCREENSHOT_DIR");
  if (!dir.isEmpty()) {
    QDir().mkpath(dir);
    const auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz");
    HDRSHOT_CHECK(f.window.grab().save(dir + "/" + stamp + "_hdr_3pairs_before_unlink.png"));
    auto *swatch_panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
    auto *swatch_scroll = swatch_panel->findChild<QScrollArea *>("analyzerSwatchScroll");
    HDRSHOT_CHECK(swatch_scroll);
    swatch_scroll->verticalScrollBar()->setValue(
        swatch_scroll->verticalScrollBar()->maximum());
    events();
    HDRSHOT_CHECK(f.window.grab().save(dir + "/" + stamp + "_window_swatches_3pairs_bottom.png"));
    swatch_scroll->verticalScrollBar()->setValue(0);
    const auto plan = f.window.report_plan();
    QImage report(plan.underlay.rgba.data(), plan.underlay.size.width,
                  plan.underlay.size.height, QImage::Format_RGBA8888);
    HDRSHOT_CHECK(report.save(dir + "/" + stamp + "_report_3pairs.png"));
    child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(0);
    events();
    HDRSHOT_CHECK(f.window.grab().save(dir + "/" + stamp + "_sdr_3pairs.png"));
  }

  // Unordered duplicate leaves the original source direction and row count.
  auto *handle3 = child<QToolButton>(f.window, "analyzerSwatchPairHandle3");
  click(handle3, handle3->rect().center());
  card2 = child<QWidget>(f.window, "analyzerSwatch2");
  click(card2, card2->rect().center());
  events();
  HDRSHOT_CHECK(f.window.findChildren<QFrame *>("analyzerSwatchPairRow1_2").size() == 1);
  auto *unlink = child<QToolButton>(f.window, "analyzerUnlinkSwatchPair1_2");
  HDRSHOT_CHECK(unlink->text() == "解除" && !unlink->icon().isNull());
  unlink->click();
  events();
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow1_2").empty());
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow1_3"));

  auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
  auto *pending_handle = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(pending_handle, pending_handle->rect().center());
  const auto hidden_report = f.window.report_plan();
  HDRSHOT_CHECK(panel->cancel_pair_gesture()); // The report hid only transients.
  (void)hidden_report;
  click(child<QToolButton>(f.window, "analyzerSwatchPairHandle1"),
        child<QToolButton>(f.window, "analyzerSwatchPairHandle1")->rect().center());
  key(child<QToolButton>(f.window, "analyzerSwatchPairHandle1"), Qt::Key_Escape);
  click(child<QWidget>(f.window, "analyzerSwatch2"),
        child<QWidget>(f.window, "analyzerSwatch2")->rect().center());
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow1_2").empty());

  click(child<QToolButton>(f.window, "analyzerSwatchPairHandle1"),
        child<QToolButton>(f.window, "analyzerSwatchPairHandle1")->rect().center());
  f.window.hide(); // Hiding cancels the live click-to-pair gesture.
  HDRSHOT_CHECK(!panel->cancel_pair_gesture());
  f.window.show();
  events();
  click(child<QWidget>(f.window, "analyzerSwatch2"),
        child<QWidget>(f.window, "analyzerSwatch2")->rect().center());
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow1_2").empty());
  HDRSHOT_CHECK(f.window.findChildren<QWidget *>("analyzerSwatchPairRow1_3").size() == 1);
}

void swatch_handles_click_drag_and_curve() {
  Fixture f;
  const bool dpr2 = QApplication::primaryScreen()->devicePixelRatio() > 1.5;
  f.window.resize(1280, dpr2 ? 1000 : 1400);
  events();
  f.add_samples();
  wait_events(500);
  const int requests_before = f.requests;
  auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
  auto *scroll = panel->findChild<QScrollArea *>("analyzerSwatchScroll");
  const auto scroll_top = [&] {
    scroll->verticalScrollBar()->setValue(0);
    events();
  };
  const auto scroll_bottom = [&] {
    scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
    events();
  };
  auto *handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  HDRSHOT_CHECK(handle1->toolTip().contains("Δ"));
  HDRSHOT_CHECK(!handle1->icon().isNull());
  click(handle1, handle1->rect().center());
  auto *handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  click(handle2, handle2->rect().center());
  events();
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow1_2"));

  scroll_bottom();
  handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  auto *handle3 = child<QToolButton>(f.window, "analyzerSwatchPairHandle3");
  const QPoint destination = handle3->mapToGlobal(handle3->rect().center());
  const QPoint local = handle2->mapFromGlobal(destination);
  mouse(handle2, QEvent::MouseButtonPress, handle2->rect().center(),
        Qt::LeftButton, Qt::LeftButton);
  mouse(handle2, QEvent::MouseMove, local, Qt::NoButton, Qt::LeftButton);
  mouse(handle2, QEvent::MouseButtonRelease, local, Qt::LeftButton, Qt::NoButton);
  events();
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow2_3"));

  scroll_top();
  handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  scroll_bottom();
  handle3 = child<QToolButton>(f.window, "analyzerSwatchPairHandle3");
  click(handle3, handle3->rect().center());
  events();
  HDRSHOT_CHECK(child<QWidget>(f.window, "analyzerSwatchPairRow1_3"));
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 3);
  HDRSHOT_CHECK(f.requests == requests_before);

  // Reversed clicks must keep the existing pair count and direction.
  handle3 = child<QToolButton>(f.window, "analyzerSwatchPairHandle3");
  click(handle3, handle3->rect().center());
  scroll_top();
  handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 3);

  // Hovering a result row paints a viewport clipped curved connection.
  scroll_bottom();
  auto *row = child<QWidget>(f.window, "analyzerSwatchPairRow2_3");
  QEvent enter(QEvent::Enter);
  QApplication::sendEvent(row, &enter);
  events();
  auto *overlay = child<QWidget>(f.window, "analyzerSwatchTransientOverlay");
  const QImage curve = overlay->grab().toImage();
  const QPoint source_port = overlay->mapFromGlobal(
      child<QToolButton>(f.window, "analyzerSwatchPairHandle2")
          ->mapToGlobal(QPoint(27, 14)));
  bool bends_into_gutter = false;
  for (int y = 0; y < curve.height(); ++y)
    for (int x = int(std::lround((source_port.x() + 5) * curve.devicePixelRatio()));
         x < curve.width(); ++x) {
      const auto color = curve.pixelColor(x, y);
      // The translucent overlay is premultiplied. Allow rounding when
      // recovering the neutral #bfbfbf stroke from partially covered pixels.
      if (color.alpha() > 100 && std::abs(color.red() - 191) <= 2 &&
          color.red() == color.green() && color.green() == color.blue())
        bends_into_gutter = true;
    }
  HDRSHOT_CHECK(bends_into_gutter);
  const auto report = f.window.report_plan();
  (void)report;
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 3);
}

void deleted_swatches_leave_no_source_or_report_marks() {
  Fixture f;
  f.window.resize(1280, 1400);
  events();
  f.add_samples();
  auto *source = f.window.source_widget();
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(source, &leave);
  const double dpr = source->devicePixelRatioF();
  const auto old_result = f.last_result;
  analysis::SourceView presented;
  int present_count = 0;
  f.window.set_present_handler([&](analysis::SourceView view, std::uintptr_t) {
    presented = std::move(view);
    ++present_count;
  });
  const auto maximum_alpha = [&](const QImage &image, QPointF source_point) {
    const QPointF local = source->local_at(source_point) * dpr;
    int maximum = 0;
    for (int dy = -2; dy <= 2; ++dy)
      for (int dx = -2; dx <= 2; ++dx) {
        const int x = int(std::lround(local.x())) + dx;
        const int y = int(std::lround(local.y())) + dy;
        if (x >= 0 && y >= 0 && x < image.width() && y < image.height())
          maximum = std::max(maximum, image.pixelColor(x, y).alpha());
      }
    return maximum;
  };
  const std::array<std::pair<int, QPointF>, 3> marks{{
      {2, {70, 42}}, {1, {20.5, 13.5}}, {3, {100, 90}}}};
  for (const auto &[id, point] : marks) {
    HDRSHOT_CHECK(maximum_alpha(source->retained_overlay(dpr), point) > 0);
    auto *remove = child<QToolButton>(
        f.window, QString("analyzerRemoveSwatch%1").arg(id).toUtf8().constData());
    const QPointF center = remove->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, center,
                      QPointF(remove->mapToGlobal(center.toPoint())),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(remove, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, center,
                        QPointF(remove->mapToGlobal(center.toPoint())),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(remove, &release);
    events();
    f.window.accept_result(old_result); // an older completed request cannot revive a pin
    events();
    const auto current = f.window.current_request();
    HDRSHOT_CHECK(std::none_of(current.samples.begin(), current.samples.end(),
                               [id](const auto &sample) { return sample.id == std::uint64_t(id); }));
    HDRSHOT_CHECK(maximum_alpha(source->retained_overlay(dpr), point) == 0);
    HDRSHOT_CHECK(maximum_alpha(source->presentation_overlay(dpr), point) == 0);
    const auto report = f.window.report_plan();
    QImage report_image(report.overlay.rgba.data(), report.overlay.size.width,
                        report.overlay.size.height, QImage::Format_RGBA8888);
    const QPointF report_point = source->local_at(point) * dpr +
                                 QPointF(report.source_rect.x, report.source_rect.y);
    HDRSHOT_CHECK(report_image.pixelColor(int(std::lround(report_point.x())),
                                          int(std::lround(report_point.y()))).alpha() == 0);
    QEventLoop delivery;
    QTimer::singleShot(30, &delivery, &QEventLoop::quit);
    delivery.exec();
    HDRSHOT_CHECK(present_count > 0 && presented.operation_overlay);
    QImage native_marks(presented.operation_overlay->rgba.data(),
                        presented.operation_overlay->size.width,
                        presented.operation_overlay->size.height,
                        QImage::Format_RGBA8888);
    HDRSHOT_CHECK(maximum_alpha(native_marks, point) == 0);
  }
}

void swatch_rebuild_preserves_scroll_after_layout() {
  Fixture themed_window;
  analysis::Request request;
  auto result = std::make_shared<analysis::ResultData>();
  result->settings = request.settings;
  for (std::uint64_t id = 1; id <= 12; ++id) {
    analysis::SampleRequest sample{id, int(id * 3), 20, 3, false};
    request.samples.push_back(sample);
    analysis::SampleResult value;
    value.request = sample;
    value.mean.valid_count = 9;
    value.mean.perceptual = {.2 * double(id), .02 * double(id), -.01 * double(id)};
    value.mean.display_rgb = {.2f, .5f, .4f};
    result->samples.push_back(value);
  }
  const auto full_request = request;
  const auto full_result = *result;
  for (const int width : {320, 480}) {
  request = full_request;
  *result = full_result;
  AnalyzerSwatchPanel panel(&themed_window.window);
  panel.setGeometry(0, 0, width, 360);
  panel.set_samples_and_result(request, result);
  panel.show();
  panel.raise();
  events();
  auto *bar = panel.findChild<QScrollArea *>("analyzerSwatchScroll")->verticalScrollBar();
  HDRSHOT_CHECK(bar->maximum() > 300);
  const auto settle_at = [&](int value) {
    bar->setValue(value);
    events();
    return bar->value();
  };
  const auto pair = [&](int source, int target) {
    auto *first = panel.findChild<QToolButton *>(
        "analyzerSwatchPairHandle" + QString::number(source));
    click(first, first->rect().center());
    auto *second = panel.findChild<QToolButton *>(
        "analyzerSwatchPairHandle" + QString::number(target));
    click(second, second->rect().center());
    events();
  };
  const int middle = settle_at(bar->maximum() / 2);
  pair(5, 6);
  events();
  HDRSHOT_CHECK(bar->value() == middle);
  auto *unlink = panel.findChild<QToolButton *>("analyzerUnlinkSwatchPair5_6");
  HDRSHOT_CHECK(unlink);
  unlink->click();
  events();
  HDRSHOT_CHECK(bar->value() == middle);
  const int bottom = settle_at(bar->maximum());
  pair(10, 11);
  events();
  HDRSHOT_CHECK(bar->value() == bottom);
  unlink = panel.findChild<QToolButton *>("analyzerUnlinkSwatchPair10_11");
  HDRSHOT_CHECK(unlink);
  unlink->click();
  events();
  HDRSHOT_CHECK(bar->value() == std::min(bottom, bar->maximum()));

  // Replacing the card set can shorten the range; retain the nearest valid
  // position after all posted layout work has run.
  request.samples.resize(3);
  result->samples.resize(3);
  panel.set_samples_and_result(request, result);
  events();
  HDRSHOT_CHECK(bar->value() == std::min(bottom, bar->maximum()));

  // A new user movement in the same turn wins over the queued restore.
  request = full_request;
  *result = full_result;
  bool direct_scrolled = false;
  const auto direct_connection = QObject::connect(
      bar, &QScrollBar::rangeChanged, &panel, [&](int, int maximum) {
        if (!direct_scrolled && maximum >= 37) {
          direct_scrolled = true;
          bar->setValue(37);
        }
      });
  panel.set_samples_and_result(request, result);
  events();
  QObject::disconnect(direct_connection);
  HDRSHOT_CHECK(direct_scrolled);
  HDRSHOT_CHECK(bar->value() == 37);
  // Change the range deliberately: side changes alone now reuse the card.
  request.samples.push_back({19, 8, 5, 5, false});
  result->samples.push_back(result->samples.front());
  result->samples.back().request = request.samples.back();
  int user_position = -1;
  const auto wheel_connection = QObject::connect(
      bar, &QScrollBar::rangeChanged, &panel, [&](int, int maximum) {
        if (user_position >= 0 || maximum <= 37)
          return;
        auto *viewport = panel.findChild<QScrollArea *>("analyzerSwatchScroll")->viewport();
        const QPoint local(10, 10);
        QWheelEvent user_wheel(QPointF(local), QPointF(viewport->mapToGlobal(local)),
                               {}, QPoint(0, -120), Qt::NoButton, Qt::NoModifier,
                               Qt::NoScrollPhase, false);
        QApplication::sendEvent(viewport, &user_wheel);
        user_position = bar->value();
      });
  panel.set_samples_and_result(request, result);
  events();
  QObject::disconnect(wheel_connection);
  HDRSHOT_CHECK(user_position > 0 && user_position != 37);
  HDRSHOT_CHECK(bar->value() == user_position);
  }
}

void swatch_pair_success_feedback_lifecycle() {
  Fixture f;
  f.window.resize(1280, 1400);
  events();
  f.add_samples();
  const int requests_before = f.requests;
  auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
  const QString directory = qEnvironmentVariable("HDRSHOT_PAIR_SUCCESS_SCREENSHOT_DIR");
  const auto capture = [&](const QString &phase) {
    if (directory.isEmpty())
      return;
    QDir().mkpath(directory);
    const auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz");
    HDRSHOT_CHECK(f.window.grab().save(directory + "/" + stamp + "_" + phase + ".png"));
  };
  const auto opacity = [&](const QString &suffix) {
    auto *row = f.window.findChild<QFrame *>("analyzerSwatchPairRow" + suffix);
    HDRSHOT_CHECK(row);
    auto *effect = qobject_cast<QGraphicsOpacityEffect *>(row->graphicsEffect());
    return effect ? effect->opacity() : 1.0;
  };
  auto *handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  auto *handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  click(handle2, handle2->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 1);
  HDRSHOT_CHECK(opacity("1_2") < .2);
  HDRSHOT_CHECK(f.requests == requests_before);
  capture("click_hold");

  wait_events(240);
  HDRSHOT_CHECK(opacity("1_2") > .05 && opacity("1_2") < .9);
  capture("click_mid");
  auto *row = child<QFrame>(f.window, "analyzerSwatchPairRow1_2");
  const QPoint row_point = row->mapTo(&f.window, QPoint(2, 2));
  const auto report = f.window.report_plan();
  QImage report_image(report.underlay.rgba.data(), report.underlay.size.width,
                      report.underlay.size.height, QImage::Format_RGBA8888);
  const int dpr = int(std::lround(f.window.devicePixelRatioF()));
  HDRSHOT_CHECK(report_image.pixelColor(row_point.x() * dpr, row_point.y() * dpr) ==
                QColor("#232323"));
  wait_events(260);
  HDRSHOT_CHECK_NEAR(opacity("1_2"), 1.0, .001);
  capture("click_final");

  // A second pair starts its own local feedback. Removing its endpoint while
  // it runs must clear the row and its animation state.
  if (f.window.devicePixelRatioF() > 1.5) {
    auto *scroll = panel->findChild<QScrollArea *>("analyzerSwatchScroll");
    scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
    events();
  }
  const int requests_before_second_pair = f.requests;
  handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  auto *handle3 = child<QToolButton>(f.window, "analyzerSwatchPairHandle3");
  click(handle2, handle2->rect().center());
  click(handle3, handle3->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 2);
  HDRSHOT_CHECK(opacity("2_3") < .2);
  HDRSHOT_CHECK(f.requests == requests_before_second_pair);
  capture("drag_hold");
  child<QToolButton>(f.window, "analyzerRemoveSwatch3")->click();
  events();
  HDRSHOT_CHECK(f.window.findChildren<QFrame *>("analyzerSwatchPairRow2_3").empty());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 1);
  const int requests_after_deletion = f.requests;

  // Self selection and reversed duplicate are unsuccessful: no new fade.
  handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  click(handle2, handle2->rect().center());
  handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 1);
  HDRSHOT_CHECK_NEAR(opacity("1_2"), 1.0, .001);
  HDRSHOT_CHECK(f.requests == requests_after_deletion);
}

void inspect_fixed_card_widths(Fixture &f, bool english) {
  auto request = f.window.current_request();
  auto samples = std::make_shared<analysis::ResultData>(*f.last_result);
  auto &a = samples->samples.at(0).mean;
  auto &b = samples->samples.at(1).mean;
  const auto one = a.source_rgb_edr, two = b.source_rgb_edr;
  AnalyzerReadings fields;
  fields.selected.fill(true);
  AnalyzerSwatchPanel panel(&f.window);
  panel.set_copy_icon(child<QToolButton>(f.window, "analyzerCopySwatch1")->icon());
  panel.set_samples_and_result(request, samples, fields);
  panel.resize(535, 540);
  panel.show();
  panel.raise();
  for (const auto *name : {"analyzerSwatchPairHandle1", "analyzerSwatchPairHandle2"})
    panel.findChild<QToolButton *>(name)->click();
  wait_events(510);
  auto *value = panel.findChild<QLabel *>("analyzerSwatchPairValue1_2");
  auto *components = panel.findChild<QWidget *>("analyzerSwatchPairComponents1_2");
  auto *unlink = panel.findChild<QToolButton *>("analyzerUnlinkSwatchPair1_2");
  auto *scroll = panel.findChild<QScrollArea *>("analyzerSwatchScroll");
  auto grid = [&](const char *name) {
    auto *g = dynamic_cast<AnalyzerReadingGrid *>(panel.findChild<QWidget *>(name));
    HDRSHOT_CHECK(g);
    return g;
  };
  auto *p = grid("analyzerSwatchPrimary1"), *q = grid("analyzerSwatchPrimary2");
  auto *table = grid("analyzerSwatchReadout2");
  const auto capture = [&](QString state, int width) {
    panel.resize(width, 540);
    events();
    HDRSHOT_CHECK(scroll->horizontalScrollBar()->maximum() == 0);
    HDRSHOT_CHECK(scroll->verticalScrollBar()->maximum() == 0);
    const auto local_rect = [&](QWidget *widget) {
      return QRect(widget->mapTo(&panel, QPoint()), widget->size());
    };
    const auto title = local_rect(panel.findChild<QWidget *>("analyzerSwatchLabel2"));
    const auto copy = local_rect(panel.findChild<QToolButton *>("analyzerCopySwatch2"));
    const auto main = local_rect(q);
    HDRSHOT_CHECK(main.left() == local_rect(p).left() && main.width() == p->width());
    if (width == 535) {
      HDRSHOT_CHECK(title.right() < main.left() && main.right() < copy.left());
    } else {
      HDRSHOT_CHECK(title.bottom() < main.top() && title.left() == main.left());
    }
    HDRSHOT_CHECK(local_rect(value).right() < local_rect(unlink).left());
    HDRSHOT_CHECK(local_rect(value).bottom() < local_rect(components).top());
    HDRSHOT_CHECK(panel.rect().contains(local_rect(unlink)) && panel.rect().contains(local_rect(components)));
    for (int i = 1; i <= int(p->groups().front().channels.size()); ++i)
      HDRSHOT_CHECK(p->cell_geometry(0, i).decimal_x == q->cell_geometry(0, i).decimal_x);
    if (table->isVisible()) {
      auto image = table->grab().toImage();
      const auto at = [&](int x, int y) {
        return image.pixelColor(qRound(x * image.devicePixelRatio()), qRound(y * image.devicePixelRatio()));
      };
      for (int j = 0; j < int(table->groups().size()); ++j) {
        const int y = table->cell_geometry(j, 0).bounds.top() + 1;
        HDRSHOT_CHECK(at(1, y) == (j % 2 ? analyzer_grid_style::alternate : analyzer_grid_style::base));
        for (int i = 1; i <= int(table->groups()[std::size_t(j)].channels.size()); ++i) {
          const auto cell = table->cell_geometry(j, i);
          HDRSHOT_CHECK(at(cell.bounds.left(), y) == analyzer_grid_style::rule);
          HDRSHOT_CHECK(cell.label.right() < cell.number.left() && cell.number.left() < cell.decimal_x);
        }
      }
    }
    const auto dir = qEnvironmentVariable("HDRSHOT_SWATCH_PAIR_SCREENSHOT_DIR");
    if (!dir.isEmpty()) {
      QDir().mkpath(dir);
      const auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz");
      HDRSHOT_CHECK(panel.grab().save(dir + "/" + stamp + (english ? "_en_" : "_zh_") +
                                      state + "_" + QString::number(width) + ".png"));
    }
  };
  for (bool hdr : {false, true}) {
    samples->settings.working_space = request.settings.working_space = hdr
        ? analysis::WorkingSpace::display_p3_pq : analysis::WorkingSpace::display_p3_sdr;
    a = analysis::make_readout(one, one, 1, 0, samples->settings);
    b = analysis::make_readout(two, two, 1, 0, samples->settings);
    panel.set_samples_and_result(request, samples, fields);
    for (int width : {320, 355, 535})
      capture(hdr ? "hdr" : "sdr", width);
  }
  const analysis::Rgb cyan{.05, .9, 1.1}, pink{10000. / 203., .1, 1.};
  a = analysis::make_readout(cyan, cyan, 1, 0, samples->settings);
  b = analysis::make_readout(pink, pink, 1, 0, samples->settings);
  panel.set_samples_and_result(request, samples, fields);
  HDRSHOT_CHECK(value->text() == "406.33");
  HDRSHOT_CHECK(components->accessibleName().simplified() == "ΔI +215.73 ΔH -283.90 (-173.6°) ΔC +194.85");
  capture("long_all", 320);
  panel.resize(320, 270);
  events();
  HDRSHOT_CHECK(scroll->verticalScrollBar()->maximum() > 0);
  HDRSHOT_CHECK(scroll->horizontalScrollBar()->maximum() == 0);
  scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
  HDRSHOT_CHECK(unlink->mapTo(scroll->viewport(), unlink->rect().bottomRight()).x() <
                scroll->viewport()->width());
  HDRSHOT_CHECK(table->cell_geometry(0, 2).decimal_x == table->cell_geometry(1, 2).decimal_x);
  HDRSHOT_CHECK(table->cell_geometry(1, 2).decimal_x ==
                grid("analyzerSwatchReadout1")->cell_geometry(1, 2).decimal_x);
  fields.selected[0] = false;
  panel.set_samples_and_result(request, samples, fields);
  capture("encoded", 535);
  panel.set_samples_and_result(request, samples);
  HDRSHOT_CHECK(q->groups().front().channels[1].value == "10000.00");
  for (int width : {320, 355, 535})
    capture("long", width);

  a.perceptual = {.35, .0984807753, -.0173648178};
  b.perceptual = {.349999, .0984807753, .0173648178};
  panel.set_samples_and_result(request, samples);
  HDRSHOT_CHECK(components->accessibleName().simplified() == "ΔI 0.00 ΔH +25.01 (+20.0°) ΔC 0.00");
  a.perceptual = {.35, .0001, 0};
  panel.set_samples_and_result(request, samples);
  HDRSHOT_CHECK(components->accessibleName().contains("(—)") && value->text() != "—");
  a.valid_count = 0;
  panel.set_samples_and_result(request, samples);
  HDRSHOT_CHECK(value->text() == "—" && value->toolTip() ==
                (english ? "No valid paired samples" : "配对样本无有效值"));
  HDRSHOT_CHECK(components->accessibleName().count("—") == 4);
  const auto fixed = request.samples;
  for (int key = 0; key < 4; ++key) {
    request.samples = fixed;
    auto &sample = request.samples[1];
    if (key == 0) ++sample.x;
    if (key == 1) ++sample.y;
    if (key == 2) sample.side = 5;
    if (key == 3) sample.respect_mask = true;
    panel.set_samples_and_result(request, samples);
    HDRSHOT_CHECK(value->toolTip() == (english ? "Waiting for current samples" : "配对结果等待当前采样完成"));
    HDRSHOT_CHECK(q->groups().front().channels[0].value == "—");
    HDRSHOT_CHECK(q == grid("analyzerSwatchPrimary2"));
  }
}

void fixed_card_report_after_scrollbar_change() {
  AnalysisDefaults settings;
  settings.analyzer.selected.fill(true);
  Fixture f(true, {}, &settings);
  auto &win = f.window;
  win.add_swatch({42, 35}, 11);
  win.add_swatch({116, 26}, 5);
  events();
  child<QToolButton>(win, "analyzerSwatchPairHandle1")->click();
  child<QToolButton>(win, "analyzerSwatchPairHandle2")->click();
  win.resize(1280, 1150);
  child<AnalyzerSplitPane>(win, "analyzerMainSplit")->set_ratio(.58);
  auto *bottom = child<AnalyzerSplitPane>(win, "analyzerBottomSplit");
  bottom->set_ratio(500. / (bottom->width() - 12));
  events();
  auto *scroll = child<QScrollArea>(win, "analyzerSwatchScroll");
  auto *bar = scroll->verticalScrollBar();
  auto *viewport = scroll->viewport();
  const auto fragment = [&] {
    const auto plan = win.report_plan();
    const QImage page(plan.underlay.rgba.data(), plan.underlay.size.width,
                      plan.underlay.size.height, QImage::Format_RGBA8888);
    const auto scale = win.devicePixelRatioF();
    return page.copy(QRect((QPointF(viewport->mapTo(&win, QPoint())) * scale).toPoint(),
                           (QSizeF(viewport->size()) * scale).toSize()));
  };
  // Removing the first group frees enough space to drop the scrollbar.
  // When the viewport crosses 495 DIP, each header loses its second line.
  child<QCheckBox>(win, "analyzerReading6")->setChecked(false);
  child<QCheckBox>(win, "analyzerReading5")->setChecked(false);
  events();
  bar->setValue(bar->maximum());
  child<QCheckBox>(win, "analyzerReading0")->setChecked(false);
  const auto immediate = fragment();
  const auto position = bar->value();
  const auto range = bar->maximum();
  events();
  HDRSHOT_CHECK(immediate == fragment());
  HDRSHOT_CHECK(position == bar->value() && range == bar->maximum());
}

void fixed_cards_and_pairs(bool english) {
  fixed_card_report_after_scrollbar_change();
  using Kind = AnalyzerReadingKind;
  AnalysisDefaults settings;
  settings.analyzer.selected.fill(true);
  Fixture f(true, {}, &settings);
  auto &win = f.window;
  // Two pixels from the approved comparison, converted from linear sRGB to P3.
  const auto put_pixel = [&](int x, int y, double r, double g, double b) {
    using namespace analysis_math_double;
    auto rgb = rgb_from_xyz(xyz_from_rgb(a3(r, g, b), 0), 1);
    f.pixels[std::size_t(y * 180 + x)] = {float(rgb.x), float(rgb.y), float(rgb.z), 1};
  };
  put_pixel(20, 20, .50, .08, .025);
  put_pixel(45, 42, .40, .155, .06);
  f.work.clear();
  win.add_swatch({20, 20}, 1);
  win.add_swatch({45, 42}, 1);
  events();
  inspect_fixed_card_widths(f, english);
  const auto pair = [&](bool reverse) {
    child<QToolButton>(win, reverse ? "analyzerSwatchPairHandle2" : "analyzerSwatchPairHandle1")->click();
    child<QToolButton>(win, reverse ? "analyzerSwatchPairHandle1" : "analyzerSwatchPairHandle2")->click();
  };
  pair(false);
  // Do not dispatch the deferred pair rebuild before requesting the report.
  const auto immediate = win.report_plan();
  auto *row = child<QFrame>(win, "analyzerSwatchPairRow1_2");
  HDRSHOT_CHECK(row->parentWidget() == child<QWidget>(win, "analyzerSwatch2"));
  auto *total = child<QLabel>(win, "analyzerSwatchPairValue1_2");
  auto *terms = child<QWidget>(win, "analyzerSwatchPairComponents1_2");
  HDRSHOT_CHECK(total->text() == "52.63" && total->font().bold());
  HDRSHOT_CHECK(terms->accessibleName().simplified() == "ΔI +12.05 ΔH +15.03 (+9.6°) ΔC -48.98");
  auto *primary = child<AnalyzerReadingGrid>(win, "analyzerSwatchPrimary2");
  auto *rest = child<AnalyzerReadingGrid>(win, "analyzerSwatchReadout2");
  auto *copy = child<QToolButton>(win, "analyzerCopySwatch2");
  auto *bar = child<QScrollArea>(win, "analyzerSwatchScroll")->verticalScrollBar();
  const auto check_primary = [&](Kind kind, std::size_t cells) {
    for (auto *grid : {primary, child<AnalyzerReadingGrid>(win, "analyzerSwatchPrimary1")}) {
      HDRSHOT_CHECK(grid->isVisible() && grid->groups().size() == 1);
      HDRSHOT_CHECK(grid->groups().front().kind == kind);
      HDRSHOT_CHECK(grid->groups().front().channels.size() == cells);
    }
  };
  const auto toggle = [&](int i, bool on) {
    child<QCheckBox>(win, QString("analyzerReading%1").arg(i).toUtf8().constData())->setChecked(on);
  };
  events();
  check_primary(Kind::source_linear, 3);
  HDRSHOT_CHECK(primary->groups().front().heading() == (english ? "Linear P3 · EDR" : "线性 P3 · EDR"));
  HDRSHOT_CHECK(rest->groups().size() == 5 && rest->groups().at(1).channels[0].value == "40.65");
  copy->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() ==
                "#2 · 45, 42 · 1×1\n" + primary->text() + "\n" + rest->text());
  HDRSHOT_CHECK(!QGuiApplication::clipboard()->text().contains("Δ"));

  // Compare the scrolled card fragment including the full pair during the
  // success fade with a stable report of the same unmodified result.
  bar->setValue(bar->maximum() - 3);
  const int offset = bar->value();
  const auto fragment = [&](const QImage &page) {
    auto *viewport = child<QScrollArea>(win, "analyzerSwatchScroll")->viewport();
    auto scale = win.devicePixelRatioF();
    return page.copy(QRect((QPointF(viewport->mapTo(&win, QPoint())) * scale).toPoint(),
                          (QSizeF(viewport->size()) * scale).toSize()));
  };
  const auto crop = [&](const analysis::ReportPlan &plan) {
    return fragment(QImage(plan.underlay.rgba.data(), plan.underlay.size.width,
                           plan.underlay.size.height, QImage::Format_RGBA8888));
  };
  HDRSHOT_CHECK(immediate.source_rect.width > 0 && offset > 0);
  const auto during = crop(win.report_plan());
  wait_events(510);
  HDRSHOT_CHECK(bar->value() == offset && during == crop(win.report_plan()));
  QImage live(immediate.underlay.size.width, immediate.underlay.size.height, QImage::Format_RGBA8888);
  live.setDevicePixelRatio(win.devicePixelRatioF());
  live.fill(Qt::transparent);
  QPainter painter(&live);
  win.render(&painter);
  painter.end();
  HDRSHOT_CHECK(fragment(live) == during);
  child<QToolButton>(win, "analyzerSwatchPairHandle2")->click();
  HDRSHOT_CHECK(crop(win.report_plan()) == during);
  HDRSHOT_CHECK(child<AnalyzerSwatchPanel>(win, "analyzerSwatchPanel")->cancel_pair_gesture());

  toggle(0, false);
  const auto changed = crop(win.report_plan());
  events();
  HDRSHOT_CHECK(changed == crop(win.report_plan()));
  check_primary(Kind::working_rgb, 4);
  HDRSHOT_CHECK(primary->groups().front().channels.front().name == "Y′");
  toggle(1, false);
  check_primary(Kind::linear_nits, 4);
  toggle(1, true);
  check_primary(Kind::working_rgb, 4);
  toggle(0, true);
  check_primary(Kind::source_linear, 3);
  win.resize(1280, 1080);
  events();
  for (int i = 0; i < 7; ++i)
    toggle(i, false);
  const auto fallback = crop(win.report_plan());
  events();
  HDRSHOT_CHECK(fallback == crop(win.report_plan()));
  check_primary(Kind::linear_nits, 4);
  HDRSHOT_CHECK(rest->isHidden() && rest->height() == 0 && rest->text().isEmpty());
  HDRSHOT_CHECK(!child<QCheckBox>(win, "analyzerReading2")->isChecked());
  copy->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() ==
                "#2 · 45, 42 · 1×1\nY · nit   40.65\nR / G / B · nit   72.37 / 33.12 / 14.76");
  toggle(3, true);
  check_primary(Kind::luma, 1);
  toggle(1, true);
  check_primary(Kind::working_rgb, 4);
  toggle(3, false);
  check_primary(Kind::working_rgb, 3);
  for (int i = 6; i >= 0; --i)
    toggle(i, true);
  events();

  const auto old = f.last_result;
  analysis::Request pending;
  win.set_request_handler([&](analysis::Request request) { pending = request; });
  auto *space = child<QComboBox>(win, "analyzerWorkingSpace");
  space->setCurrentIndex(3);
  events();
  HDRSHOT_CHECK(total->text() == "—" && terms->accessibleName().startsWith("ΔI —"));
  space->setCurrentIndex(1);
  events();
  win.accept_result(old);
  HDRSHOT_CHECK(rest->groups().size() == 4 && rest->groups().at(2).kind == Kind::lab);
  HDRSHOT_CHECK(rest->groups()[0].unit == "sRGB" && primary->groups()[0].channels[0].value == "—");
  HDRSHOT_CHECK(total->text() == "—" && terms->accessibleName().simplified() == "ΔL — ΔH — (—) ΔC —");
  copy->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text() == "#2 · 45, 42 · 1×1\n—");
  auto work = analysis::prepare_work({180, 112}, f.pixels, pending.settings);
  auto result = analysis::analyze_cpu({180, 112}, f.pixels, work.value(), pending);
  win.accept_result(std::make_shared<analysis::ResultData>(std::move(result.value())));
  HDRSHOT_CHECK(total->text() == "10.84");
  HDRSHOT_CHECK(terms->accessibleName().simplified() == "ΔL +4.20 ΔH +7.46 (+13.3°) ΔC -6.65");
  child<QToolButton>(win, "analyzerUnlinkSwatchPair1_2")->click();
  const auto unlinked = crop(win.report_plan());
  HDRSHOT_CHECK(!win.findChild<QWidget *>("analyzerSwatchPairRow1_2"));
  events();
  HDRSHOT_CHECK(unlinked == crop(win.report_plan()));
  pair(true);
  events();
  row = child<QFrame>(win, "analyzerSwatchPairRow1_2");
  HDRSHOT_CHECK(row->parentWidget() == child<QWidget>(win, "analyzerSwatch1"));
  HDRSHOT_CHECK(child<QLabel>(win, "analyzerSwatchPairValue1_2")->text() == "10.84");
  HDRSHOT_CHECK(child<QWidget>(win, "analyzerSwatchPairComponents1_2")->accessibleName().simplified() ==
                "ΔL -4.20 ΔH -7.46 (-13.3°) ΔC +6.65");
}

void swatch_pair_rows_fit_narrow_viewports() {
  const QString dir = qEnvironmentVariable("HDRSHOT_SWATCH_PAIR_SCREENSHOT_DIR");
  Fixture themed_window;
  themed_window.window.resize(1280, 1000);
  themed_window.add_samples();
  events();
  analysis::Request request;
  request.settings.working_space = analysis::WorkingSpace::display_p3_pq;
  auto result = std::make_shared<analysis::ResultData>();
  result->settings = request.settings;
  for (const std::uint64_t id : {1ULL, 2ULL, 3ULL}) {
    analysis::SampleRequest sample{id, int(id * 10), int(id * 5), 3, false};
    request.samples.push_back(sample);
    analysis::SampleResult value;
    value.request = sample;
    value.mean.valid_count = 9;
    value.mean.y_nits = 18.0 + double(id);
    value.mean.perceptual = {.25 * double(id), .01 * double(id), -.02 * double(id)};
    value.mean.display_rgb = {float(id) / 3.f, .25f, .5f};
    result->samples.push_back(value);
  }
  // Keep this panel under the production window: the broad QWidget and
  // QToolButton rules must cascade exactly as they do in the application.
  AnalyzerSwatchPanel panel(&themed_window.window);
  panel.set_copy_icon(child<QToolButton>(themed_window.window,
                                        "analyzerCopySwatch1")->icon());
  panel.raise();
  AnalyzerReadings fields;
  fields.selected[4] = fields.selected[5] = true;
  panel.set_samples_and_result(request, result, fields);
  for (const auto size : {QSize(320, 820), QSize(355, 820), QSize(480, 820),
                          QSize(535, 820), QSize(640, 820)}) {
    panel.resize(size);
    panel.show();
    events();
    if (qEnvironmentVariableIsSet("HDRSHOT_EXPECT_DPR2")) {
      const double dpr = panel.devicePixelRatioF();
      HDRSHOT_CHECK_NEAR(dpr, 2.0, .01);
      const auto captured = panel.grab();
      HDRSHOT_CHECK(captured.size() ==
                    QSize(qRound(size.width() * dpr),
                          qRound(size.height() * dpr)));
    }
    auto *handle1 = panel.findChild<QToolButton *>("analyzerSwatchPairHandle1");
    auto *card2 = panel.findChild<QWidget *>("analyzerSwatch2");
    click(handle1, handle1->rect().center());
    click(card2, card2->rect().center());
    auto *handle1_again = panel.findChild<QToolButton *>("analyzerSwatchPairHandle1");
    auto *card3 = panel.findChild<QWidget *>("analyzerSwatch3");
    click(handle1_again, handle1_again->rect().center());
    click(card3, card3->rect().center());
    auto *handle2 = panel.findChild<QToolButton *>("analyzerSwatchPairHandle2");
    card3 = panel.findChild<QWidget *>("analyzerSwatch3");
    click(handle2, handle2->rect().center());
    click(card3, card3->rect().center());
    events();
    wait_events(500); // Stable-state pixel assertions below exclude success feedback.

    auto *scroll = panel.findChild<QScrollArea *>("analyzerSwatchScroll");
    HDRSHOT_CHECK(scroll);
    HDRSHOT_CHECK(scroll->horizontalScrollBar()->maximum() == 0);
    for (const std::uint64_t id : {1ULL, 2ULL, 3ULL}) {
      auto *card = panel.findChild<QFrame *>("analyzerSwatch" + QString::number(id));
      auto *readout = dynamic_cast<AnalyzerReadingGrid *>(
          panel.findChild<QWidget *>("analyzerSwatchReadout" + QString::number(id)));
      auto *copy = panel.findChild<QToolButton *>("analyzerCopySwatch" + QString::number(id));
      auto *handle = panel.findChild<QToolButton *>("analyzerSwatchPairHandle" + QString::number(id));
      auto *remove = panel.findChild<QToolButton *>("analyzerRemoveSwatch" + QString::number(id));
      HDRSHOT_CHECK(card && readout && copy && handle && remove);
      HDRSHOT_CHECK(card->width() <= scroll->viewport()->width());
      HDRSHOT_CHECK(readout->isVisible() && readout->height() == readout->row_height() * 2);
      HDRSHOT_CHECK(readout->text().contains("ITP I / T / P") &&
                    readout->text().contains("ICtCp I / Ct / Cp"));
      HDRSHOT_CHECK(readout->toolTip().startsWith("Y · nit") &&
                    readout->toolTip().endsWith(readout->text()));
      HDRSHOT_CHECK(copy->geometry().right() < handle->geometry().left());
      const QSize button_size(analyzer_control_style::icon_button_side,
                              analyzer_control_style::icon_button_side);
      HDRSHOT_CHECK(copy->size() == button_size);
      HDRSHOT_CHECK(handle->size() == button_size);
      HDRSHOT_CHECK(remove->size() == button_size);
      HDRSHOT_CHECK(copy->geometry().center().y() == handle->geometry().center().y());
      HDRSHOT_CHECK(handle->geometry().center().y() == remove->geometry().center().y());
      HDRSHOT_CHECK(!copy->accessibleName().isEmpty());
    }
    for (const auto *name : {"1_2", "1_3", "2_3"}) {
      auto *pair_row = panel.findChild<QFrame *>("analyzerSwatchPairRow" + QString(name));
      HDRSHOT_CHECK(pair_row && pair_row->isVisible());
      HDRSHOT_CHECK(pair_row->width() <= scroll->viewport()->width());
      HDRSHOT_CHECK(panel.findChild<QLabel *>("analyzerPairColorA_" + QString(name))->size() == QSize(20, 20));
      HDRSHOT_CHECK(panel.findChild<QLabel *>("analyzerPairColorB_" + QString(name))->size() == QSize(20, 20));
      HDRSHOT_CHECK(panel.findChild<QToolButton *>("analyzerUnlinkSwatchPair" + QString(name))->isVisible());
      auto *line = panel.findChild<QWidget *>("analyzerSwatchPairResultLine" + QString(name));
      auto *endpoints = panel.findChild<QWidget *>("analyzerSwatchPairEndpoints" + QString(name));
      auto *metric = panel.findChild<QLabel *>("analyzerSwatchPairMetric" + QString(name));
      auto *separator = panel.findChild<QWidget *>("analyzerSwatchPairSeparator" + QString(name));
      auto *unlink = panel.findChild<QToolButton *>("analyzerUnlinkSwatchPair" + QString(name));
      const auto top = unlink->mapTo(line, QPoint());
      HDRSHOT_CHECK(unlink->height() == analyzer_control_style::icon_button_side);
      const QImage unlink_image = unlink->grab().toImage();
      int content_left = unlink_image.width();
      int content_right = -1;
      for (int y = 2; y < unlink_image.height() - 2; ++y)
        for (int x = 2; x < unlink_image.width() - 2; ++x) {
          const QColor pixel = unlink_image.pixelColor(x, y);
          if (pixel.red() > 140 && pixel.red() > pixel.green() + 65 &&
              pixel.red() > pixel.blue() + 65) {
            content_left = std::min(content_left, x);
            content_right = std::max(content_right, x);
          }
        }
      HDRSHOT_CHECK(content_right >= content_left);
      const int left_space = content_left;
      const int right_space = unlink_image.width() - content_right - 1;
      HDRSHOT_CHECK(std::abs(left_space - right_space) <=
                    qRound(3 * unlink->devicePixelRatioF()));
      HDRSHOT_CHECK(separator && separator->width() == 1 && separator->height() == 16);
      HDRSHOT_CHECK(top.y() >= 0 && top.y() + unlink->height() <= line->height());
      HDRSHOT_CHECK(std::abs(top.y() * 2 + unlink->height() - line->height()) <= 2);
      HDRSHOT_CHECK(unlink->mapTo(pair_row, QPoint()).x() + unlink->width() <= pair_row->width());
      const int gap = separator->mapTo(pair_row, QPoint()).x() -
                      (endpoints->mapTo(pair_row, QPoint()).x() + endpoints->width());
      HDRSHOT_CHECK(gap >= 0 && gap <= 32);
      HDRSHOT_CHECK(metric->mapTo(pair_row, QPoint()).x() <=
                    separator->mapTo(pair_row, QPoint()).x() + separator->width() + 8);
      HDRSHOT_CHECK(metric->mapTo(line, QPoint()).y() < endpoints->geometry().bottom());
      auto *components = panel.findChild<QWidget *>("analyzerSwatchPairComponents" + QString(name));
      HDRSHOT_CHECK(components && components->isVisible() &&
                    components->geometry().top() > line->geometry().bottom());
      HDRSHOT_CHECK(components->accessibleName().contains("ΔH"));
      const QImage screenshot = panel.grab().toImage();
      const auto pixel_at = [&](const QPoint &point) {
        return screenshot.pixelColor(qRound(point.x() * panel.devicePixelRatioF()),
                                     qRound(point.y() * panel.devicePixelRatioF()));
      };
      const QColor row_background = pixel_at(pair_row->mapTo(&panel, QPoint(2, 2)));
      HDRSHOT_CHECK(row_background == QColor("#232323"));
      for (auto *label : pair_row->findChildren<QLabel *>()) {
        if (label->objectName().startsWith("analyzerPairColor"))
          continue;
        const QPoint corner = label->mapTo(&panel,
                                          QPoint(label->width() - 1, label->height() - 1));
        HDRSHOT_CHECK(pixel_at(corner) == row_background);
      }
    }
    if (!dir.isEmpty()) {
      QDir().mkpath(dir);
      const auto stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz");
      HDRSHOT_CHECK(panel.grab().save(dir + "/" + stamp + "_panel_" + QString::number(size.width()) + "px.png"));
      HDRSHOT_CHECK(themed_window.window.grab().save(
          dir + "/" + stamp + "_themed_window_" + QString::number(size.width()) + "px.png"));
    }
    panel.set_transient_hidden(true);
    HDRSHOT_CHECK(panel.findChildren<QWidget *>("analyzerSwatchPairRow1_2").size() == 1);
    panel.set_transient_hidden(false);
    for (const auto *suffix : {"1_2", "1_3", "2_3"}) {
      auto *unlink = panel.findChild<QToolButton *>(
          "analyzerUnlinkSwatchPair" + QString(suffix));
      HDRSHOT_CHECK(unlink);
      unlink->click();
      events();
    }
  }
  panel.hide();
}

void swatch_itp_copy_and_danger_buttons() {
  Fixture f;
  f.add_samples();
  for(const auto* name : {"analyzerReading4","analyzerReading5","analyzerReading6"}) child<QCheckBox>(f.window,name)->setChecked(true);
  events();
  auto *readout = child<AnalyzerReadingGrid>(f.window, "analyzerSwatchReadout1");
  HDRSHOT_CHECK(readout->text().contains("ITP I / T / P"));
  HDRSHOT_CHECK(readout->text().contains("ICtCp I / Ct / Cp"));
  HDRSHOT_CHECK(readout->toolTip() ==
                child<AnalyzerReadingGrid>(f.window, "analyzerSwatchPrimary1")->text() +
                "\n" + readout->text());
  f.window.source_widget()->hover_changed(QPointF(20, 20));
  events();
  auto *hover = child<AnalyzerReadingGrid>(f.window, "analyzerHoverReadout");
  HDRSHOT_CHECK(hover->text().contains("ITP I / T / P"));
  HDRSHOT_CHECK(hover->text().contains("ICtCp I / Ct / Cp"));
  HDRSHOT_CHECK(hover->toolTip() == hover->text());
  auto *copy = child<QToolButton>(f.window, "analyzerCopySwatch1");
  copy->click();
  const QString copied = QGuiApplication::clipboard()->text();
  HDRSHOT_CHECK(copied == child<QWidget>(f.window, "analyzerSwatchLabel1")->accessibleName() +
                              "\n" + child<AnalyzerReadingGrid>(f.window, "analyzerSwatchPrimary1")->text() +
                              "\n" + readout->text());
  HDRSHOT_CHECK(copied.contains("#1 · 20, 20 · 1×1"));
  HDRSHOT_CHECK(copied.contains("ICtCp I / Ct / Cp"));
  HDRSHOT_CHECK(QGuiApplication::clipboard()->mimeData()->hasText());
  HDRSHOT_CHECK(!QGuiApplication::clipboard()->mimeData()->hasImage());
  auto *panel = child<AnalyzerSwatchPanel>(f.window, "analyzerSwatchPanel");
  auto *handle1 = child<QToolButton>(f.window, "analyzerSwatchPairHandle1");
  click(handle1, handle1->rect().center());
  auto *copy2 = child<QToolButton>(f.window, "analyzerCopySwatch2");
  click(copy2, copy2->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().empty());
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text().startsWith("#2 ·"));
  auto *handle2 = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  click(handle2, handle2->rect().center());
  HDRSHOT_CHECK(panel->pair_model().pairs().size() == 1);
  HDRSHOT_CHECK(panel->pair_model().pairs().front().source_id == 1);
  HDRSHOT_CHECK(panel->pair_model().pairs().front().target_id == 2);
  auto *clear = child<QToolButton>(f.window, "analyzerClearSwatches");
  auto *remove = child<QToolButton>(f.window, "analyzerRemoveSwatch1");
  auto *current_copy = child<QToolButton>(f.window, "analyzerCopySwatch1");
  auto *current_handle = child<QToolButton>(f.window, "analyzerSwatchPairHandle2");
  const QSize expected_button(analyzer_control_style::icon_button_side,
                       analyzer_control_style::icon_button_side);
  HDRSHOT_CHECK(current_copy->size() == expected_button);
  HDRSHOT_CHECK(current_handle->size() == expected_button);
  HDRSHOT_CHECK(remove->size() == expected_button);
  HDRSHOT_CHECK(current_copy->geometry().center().y() == current_handle->geometry().center().y());
  HDRSHOT_CHECK(current_handle->geometry().center().y() == remove->geometry().center().y());
  HDRSHOT_CHECK(clear->size() == expected_button);
  for (auto *danger : {clear, remove,
                       child<QToolButton>(f.window, "analyzerUnlinkSwatchPair1_2")}) {
    HDRSHOT_CHECK(danger->property("analyzerDanger").toBool());
    for (const auto *color : {analyzer_control_style::danger_normal,
                              analyzer_control_style::danger_hover,
                              analyzer_control_style::danger_pressed,
                              analyzer_control_style::danger_border,
                              analyzer_control_style::danger_foreground})
      HDRSHOT_CHECK(danger->styleSheet().contains(color));
  }
  child<QCheckBox>(f.window,"analyzerReading5")->setChecked(false);
  child<QComboBox>(f.window, "analyzerWorkingSpace")->setCurrentIndex(0);
  child<QCheckBox>(f.window,"analyzerReading5")->setChecked(true);
  events();
  readout = child<AnalyzerReadingGrid>(f.window, "analyzerSwatchReadout1");
  HDRSHOT_CHECK(readout->text().contains("L*a*b* · D65"));
  HDRSHOT_CHECK(!readout->text().contains("ICtCp I / Ct / Cp"));
  child<QToolButton>(f.window, "analyzerCopySwatch1")->click();
  HDRSHOT_CHECK(QGuiApplication::clipboard()->text().contains("L*a*b* · D65"));
}

void danger_palette_matches_linear_display_p3_reference() {
  const QColor base(analyzer_control_style::danger_foreground);
  const auto linear_p3 = ExtendedP3Mapper::annotation_linear_display_p3(
      static_cast<std::uint32_t>(base.rgb() & 0x00FFFFFFU));
  const std::array<float, 3> reference_p3{0.752F, 0.109F, 0.077F};
  for (int i = 0; i < 3; ++i)
    HDRSHOT_CHECK_NEAR(linear_p3[std::size_t(i)],
                       reference_p3[std::size_t(i)],
                       0.003F);
  HDRSHOT_CHECK(QColor(analyzer_control_style::danger_normal) == QColor("#343434"));
  HDRSHOT_CHECK(QColor(analyzer_control_style::danger_hover) == QColor("#474747"));
  HDRSHOT_CHECK(QColor(analyzer_control_style::danger_border) == QColor("#515151"));
  HDRSHOT_CHECK(QColor(analyzer_control_style::danger_pressed) == QColor("#2a2a2a"));
  HDRSHOT_CHECK(QColor(analyzer_control_style::danger_pressed).lightness() <
                QColor(analyzer_control_style::danger_normal).lightness());
}

void visual_artifacts() {
  const QString directory =
      qEnvironmentVariable("HDRSHOT_ANALYZER_SCREENSHOT_DIR");
  if (directory.isEmpty())
    return;
  HDRSHOT_CHECK(QDir().mkpath(directory));
  const QString stamp =
      QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz");
  const auto save = [&](Fixture &f, QString name) {
    events();
    const QString path = directory + "/" + stamp + "_" + name + "_" +
                         QString::number(f.window.devicePixelRatioF(), 'f', 0) +
                         "x.png";
    HDRSHOT_CHECK(f.window.grab().save(path));
    std::cout << "[SCREENSHOT] " << path.toStdString() << '\n';
  };
  Fixture f;
  f.add_samples();
  save(f, "hdr_default_1280x720");
  for(const auto* name : {"analyzerReading4","analyzerReading5","analyzerReading6"}) child<QCheckBox>(f.window,name)->setChecked(true);
  save(f, "hdr_itp_ct_cp_swatches_1280x720");
  const auto hdr_plan = f.window.report_plan();
  QImage hdr_report(hdr_plan.underlay.rgba.data(), hdr_plan.underlay.size.width,
                    hdr_plan.underlay.size.height, QImage::Format_RGBA8888);
  HDRSHOT_CHECK(hdr_report.save(directory + "/" + stamp + "_hdr_itp_report_underlay.png"));
  child<QToolButton>(f.window, "analyzerTool1")->click();
  mouse(f.window.source_widget(), QEvent::MouseMove,
        f.window.source_widget()->local_at({60, 40}), Qt::NoButton,
        Qt::NoButton);
  save(f, "hdr_actual_hover_1280x720");
  child<QComboBox>(f.window, "analyzerSampleSize")->setCurrentIndex(5);
  auto *hist_mode = child<QComboBox>(f.window, "analyzerHistogramMode");
  hist_mode->setCurrentIndex(hist_mode->findData(int(analysis::HistogramMode::hue)));
  auto *gain = child<QLineEdit>(f.window, "analyzerVectorGain");
  gain->setText("2"); key(gain, Qt::Key_Return); events();
  save(f, "hdr_roi_101_gain2_highlight4_hue_tp");
  auto view = f.window.current_request().scopes;
  view.vector_zoom = 10.; view.vector_pan = {-.04, .03};
  f.window.vectorscope_plot()->options_changed(view);
  QEventLoop refine; QTimer::singleShot(220, &refine, &QEventLoop::quit); refine.exec(); events();
  save(f, "hdr_vector_10x_panned_refined");
  f.window.vectorscope_plot()->fit();
  QEvent leave(QEvent::Leave);
  QApplication::sendEvent(f.window.source_widget(), &leave);
  child<QToolButton>(f.window, "analyzerTool0")->click();
  f.window.resize(920, 640);
  events();
  save(f, "hdr_minimum_920x640");
  f.window.resize(1440, 900);
  events();
  child<QComboBox>(f.window, "analyzerHistogramMode")->setCurrentIndex(2);
  child<QComboBox>(f.window, "analyzerWaveKind")->setCurrentIndex(1);
  child<QComboBox>(f.window, "analyzerWaveMode")->setCurrentIndex(1);
  child<QComboBox>(f.window, "analyzerVectorMode")->setCurrentIndex(1);
  events();
  save(f, "hdr_parade_adobe_ycbcr_1440x900");
  child<QToolButton>(f.window, "analyzerTool1")->click();
  child<QToolButton>(f.window, "analyzerTool2")->click();
  events();
  drag(f.window.source_widget(), f.window.source_widget()->local_at({35, 25}),
       f.window.source_widget()->local_at({120, 82}));
  QApplication::sendEvent(f.window.source_widget(), &leave);
  save(f, "hdr_mask_no_hover");
  child<QComboBox>(f.window, "analyzerSourceMode")->setCurrentIndex(1);
  events();
  f.display_fixture(true);
  save(f, "false_color_mask");
  child<QToolButton>(f.window, "analyzerReferences1")->click();
  events();
  save(f, "reference_editor");
  Fixture sdr(false);
  sdr.add_samples();
  save(sdr, "sdr_p3_lab");
  child<QComboBox>(sdr.window, "analyzerHistogramMode")->setCurrentIndex(3);
  events();
  save(sdr, "sdr_hue");
  const auto plan = f.window.report_plan();
  QImage underlay(plan.underlay.rgba.data(), plan.underlay.size.width,
                  plan.underlay.size.height, QImage::Format_RGBA8888);
  HDRSHOT_CHECK(
      underlay.save(directory + "/" + stamp + "_report_underlay.png"));
  QImage overlay(plan.overlay.rgba.data(), plan.overlay.size.width,
                 plan.overlay.size.height, QImage::Format_RGBA8888);
  HDRSHOT_CHECK(overlay.save(directory + "/" + stamp + "_report_overlay.png"));
}
} // namespace
int main(int argc, char **argv) {
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;
  // Qt's offscreen default is only 800×800 physical pixels. At scale 2 that
  // becomes a 400×400 logical screen and silently changes these UI fixtures.
  // Configure real room for a 1280×720 logical window at both tested DPRs,
  // plus a second smaller screen for an independent restoration/clamp test.
  // Qt source: src/plugins/platforms/offscreen/qoffscreenintegration.cpp.
  QTemporaryFile platform_config(QDir::currentPath() + "/analyzer-screen-XXXXXX.json");
  if (!platform_config.open())
    qFatal("Cannot create offscreen test-screen configuration");
  platform_config.write(R"({"screens":[
    {"name":"analyzer-main","x":0,"y":0,"width":3840,"height":2160,"dpr":1},
    {"name":"analyzer-small","x":3840,"y":0,"width":1920,"height":1440,"dpr":1}
  ]})");
  platform_config.flush();
  // Qt splits platform arguments on ':'. A Windows drive prefix would be
  // interpreted as another option, so use a same-directory relative filename.
  if (!qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_EXPORT_NATIVE") &&
      !qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_PRESS_NATIVE"))
    qputenv("QT_QPA_PLATFORM", "offscreen:configfile=" +
        QDir::current().relativeFilePath(platform_config.fileName()).toUtf8());
  QApplication app(argc, argv);
  const bool english = app.arguments().contains("--english");
  hdrshot::QtUiLanguageRuntime language;
  const auto locale = english ? hdrshot::UiLanguage::english
                              : hdrshot::UiLanguage::simplified_chinese;
  const auto initialized = language.initialize(app, locale, {});
  if (!initialized || initialized.value().active_language != locale)
    qFatal("Unable to initialize the requested test translations");
  const auto localized_counts = [english] {
    Fixture f;
    auto *status = child<QLabel>(f.window, "analyzerStatus");
    HDRSHOT_CHECK(f.window.windowTitle() ==
                  (english ? "SeriousShot · Image Analysis" : "SeriousShot · 图像分析"));
    HDRSHOT_CHECK(status->isHidden());
    constexpr std::uint64_t wide_count = 4294967297;
    const auto accept_count = [&](std::uint64_t count) {
      auto result = std::make_shared<analysis::ResultData>(*f.last_result);
      result->invalid_count = count;
      f.window.accept_result(result);
    };
    accept_count(1);
    HDRSHOT_CHECK(!status->isHidden());
    HDRSHOT_CHECK(status->text() == (english ? "Non-finite sample excluded: 1"
                                            : "1 个非有限样本未参与分析"));
    accept_count(wide_count);
    const QString expected = english ? "Non-finite samples excluded: 4294967297"
                                     : "4294967297 个非有限样本未参与分析";
    HDRSHOT_CHECK(status->text() == expected);
    f.window.show_display_error("fixture native error");
    f.window.clear_display_error();
    HDRSHOT_CHECK(status->text() == expected);
    accept_count(0);
    HDRSHOT_CHECK(status->isHidden());
  };
  if (english)
    return hdrshot::test::run({{"English analyzer title and wide sample counts", localized_counts},
        {"English fixed cards and pairs", [] { fixed_cards_and_pairs(true); }},
        {"English fixed grid primary and channel counts", fixed_grid_uses_actual_channel_counts},
       {"English delayed comparison readouts", comparison_readouts_follow_one_completion},
       {"English small screen mask and false color", comparison_tables_fit_small_screen_with_false_color},
       {"English constrained source with cards and warning", comparison_tables_fit_constrained_source},
       {"English invalid warning keeps both report viewports", invalid_warning_keeps_export_viewports},
       {"English transient errors stay out of reports", transient_status_stays_out_of_reports},
       {"English comparison columns and report", [] { comparison_grid_columns_and_report(true); }},
       {"English independent mask and hover linear means", [] { mask_and_hover_use_independent_linear_means(true); }},
       {"English coordinate name and live copy", [] { localized_source_footer_and_hover_copy(true); }},
        {"English picker name in selected readings", [] { global_defaults_enter_real_windows_without_local_writeback(true); }},
        {"English picker pairs and stationary release", picker_drag_preserves_pairs_and_restores_stationary_hover}});

  app.setFont(QFont("Arial", 10));
#ifdef __APPLE__
  if((qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_PRESS_NATIVE") ||
      qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_EXPORT_NATIVE")) && !hdrshot::test::native_desktop_ready()) return 77;
#endif
  if (qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_PRESS_NATIVE"))
    return hdrshot::test::run({{"native analyzer local press feedback", native_analyzer_press_feedback}});
  if (qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_EXPORT_NATIVE"))
    return hdrshot::test::run({{"native export buttons stay stable", native_export_buttons_stay_stable}});
  if(qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_VISUAL_ONLY")){
    if(qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_DARK")){auto pal=app.palette();pal.setColor(QPalette::Window,QColor("#25272c"));pal.setColor(QPalette::WindowText,Qt::white);app.setPalette(pal);}
    return hdrshot::test::run({{"native production-window visual artifacts",visual_artifacts}});
  }
  std::cout << "TEST_SCREEN logical=" << app.primaryScreen()->size().width()
            << 'x' << app.primaryScreen()->size().height()
            << " dpr=" << app.primaryScreen()->devicePixelRatio() << '\n';
  if (qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_DISPLAY_ERROR_ONLY"))
    return hdrshot::test::run(
        {{"display errors stay on screen without changing reports",
          display_errors_stay_on_screen_without_changing_reports}});
  if (qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_EXPORT_STYLE_ONLY"))
    return hdrshot::test::run({{"export preserves live control styles", report_export_keeps_control_styles}});
  if (qEnvironmentVariableIsSet("HDRSHOT_ANALYZER_PRESS_ONLY"))
    return hdrshot::test::run({{"analyzer press shrinks content and restores", analyzer_press_feedback_contract}});
  if (qEnvironmentVariableIsSet("HDRSHOT_SWATCH_PAIR_ONLY"))
    return hdrshot::test::run(
        {{"Chinese fixed cards and pairs", [] { fixed_cards_and_pairs(false); }},
         {"swatch pairing uses real click events and local updates",
          swatch_pairs_use_real_clicks_and_local_updates},
         {"swatch handles click, drag and curved links",
          swatch_handles_click_drag_and_curve},
         {"deleted swatches clear source, native overlay and report marks",
          deleted_swatches_leave_no_source_or_report_marks},
         {"swatch rebuild keeps scroll and respects a new wheel event",
          swatch_rebuild_preserves_scroll_after_layout},
         {"swatch pair success feedback click drag report and deletion",
          swatch_pair_success_feedback_lifecycle},
         {"swatch pair rows fit 320/355/480/535/640 logical-pixel panels",
          swatch_pair_rows_fit_narrow_viewports},
         {"swatch HDR ITP copy and danger actions",
          swatch_itp_copy_and_danger_buttons},
         {"danger palette matches linear Display P3 reference",
          danger_palette_matches_linear_display_p3_reference}});
  return hdrshot::test::run(
      {{"Chinese analyzer title and wide sample counts", localized_counts},
       {"Chinese fixed cards and pairs", [] { fixed_cards_and_pairs(false); }},
       {"Chinese fixed grid primary and channel counts", fixed_grid_uses_actual_channel_counts},
       {"Chinese delayed comparison readouts", comparison_readouts_follow_one_completion},
       {"Chinese small screen mask and false color", comparison_tables_fit_small_screen_with_false_color},
       {"Chinese constrained source with cards and warning", comparison_tables_fit_constrained_source},
       {"Chinese invalid warning keeps both report viewports", invalid_warning_keeps_export_viewports},
       {"Chinese transient errors stay out of reports", transient_status_stays_out_of_reports},
       {"Chinese comparison columns and report", [] { comparison_grid_columns_and_report(false); }},
       {"Chinese independent mask and hover linear means", [] { mask_and_hover_use_independent_linear_means(false); }},
       {"Chinese coordinate name and live copy", [] { localized_source_footer_and_hover_copy(false); }},
       {"global defaults initialize real windows and local toggles stay independent", [] { global_defaults_enter_real_windows_without_local_writeback(false); }},
       {"new source defaults and safe preference restore",
        new_inputs_and_preferences},
       {"bounded three-size eight-visibility layout",
        bounded_layout_and_visibility},
       {"four independent splitters and cancel",
        independent_splitters_cancel_and_keyboard},
       {"source gestures and mask picker composition",
        source_gestures_and_tool_composition},
       {"six source sample sizes and fixed independence",
        sample_sizes_and_fixed_mask_independence},
       {"picker visible marks, cursor and retained geometry", picker_hits_visible_marks_only},
       {"picker threshold, offset, clipped bounds and stacked pins", picker_drag_sizes_threshold_and_overlap},
       {"picker interruption, cancellation and Esc after commit", picker_drag_recovers_after_interruption},
       {"picker pairs, preview, stationary release and report", picker_drag_preserves_pairs_and_restores_stationary_hover},
       {"all scope modes and local controls", all_modes_and_colorize},
       {"reference input validation and persistent editor",
        references_validate_enter_and_stay_open},
       {"visible report geometry and transparent source hole",
        report_keeps_visible_geometry_and_source_hole},
       {"display errors stay on screen without changing reports",
        display_errors_stay_on_screen_without_changing_reports},
       {"perceptual gamut report matches current visible scope", gamut_report_matches_visible_scope},
       {"export preserves live control styles", report_export_keeps_control_styles},
       {"analyzer press shrinks content and restores", analyzer_press_feedback_contract},
       {"stale result and independent close confirmation",
        stale_results_and_close_confirmation},
       {"close dialog stays dark without leaking into system windows",
        close_dialog_stays_dark_with_light_and_dark_application_palettes},
       {"pending control edits cannot export mixed report",
        pending_controls_cannot_export_mixed_report},
       {"explicit mask and hover marker states",
        marker_states_are_not_implicit_full_image_means},
       {"pending settings never relabel old numerical results",
        pending_settings_do_not_relabel_old_results},
       {"exclusive tools stay selected on repeated clicks", tools_are_exclusive_and_repeat_is_noop},
       {"picker options activate picker and hue mode names carry the plane", picker_options_activate_tool_and_hue_names},
       {"moving cursor retains lagged valid highlighters instead of flashing", lagged_hover_keeps_completed_markers_until_replaced},
       {"vector pan refines after settling and rejects stale-center reports", vector_pan_defers_detail_and_report_checks_center},
       {"native surface hover and interrupted gesture recovery", native_surface_hover_and_interrupted_gesture_recover},
       {"shared scope gain Enter-only display contract", scope_gain_commits_only_enter_and_never_analyzes},
       {"new windows Fit while options and existing views survive", preferences_reset_views_without_pixels_or_stale_close_write},
       {"view changes use bounded presentation and idle refinement", view_changes_coalesce_present_and_defer_refinement},
       {"native source pan pinch and gesture cancellation",
        native_pan_pinch_and_cancel_preserve_source_coordinates},
       {"same-size pan refines and report rejects old detail",
        same_resolution_pan_refines_and_report_rejects_old_detail},
       {"capped Vector viewport covers true domain and rejects incomplete reports",
        capped_vector_viewport_refines_and_report_rejects_uncovered_result},
       {"Wave/Parade mode changes replan per-lane detail resolution",
        wave_mode_switch_replans_detail_resolution},
       {"small-screen restoration keeps preferred size",
        small_screen_restore_clamps_without_replacing_large_preference},
       {"newly shown Vector refines its first full domain",
        newly_visible_vector_checks_its_first_full_domain},
       {"all combo indicators render with window-local style",
        combo_indicators_render_and_style_is_local},
       {"header centers and split-tool icon placement", headers_center_controls_and_split_icons},
       {"all combo popups visibly follow hover", popup_hover_is_visible_for_all_combos},
       {"operation bitmap alpha, tools and retained separation", operation_overlay_is_transparent_and_tracks_tools},
       {"false color never changes measurements or scopes",
        false_color_display_never_changes_statistics},
       {"RGB histogram neutral and pairwise overlap pixels",
        rgb_histogram_overlap_is_order_independent_color},
       {"vector target edge text bounds without offscreen labels",
        vector_target_labels_stay_inside_visible_edges},
       {"swatch pairing uses real click events and local updates",
        swatch_pairs_use_real_clicks_and_local_updates},
       {"swatch handles click, drag and curved links",
        swatch_handles_click_drag_and_curve},
       {"deleted swatches clear source, native overlay and report marks",
        deleted_swatches_leave_no_source_or_report_marks},
       {"swatch rebuild keeps scroll and respects a new wheel event",
        swatch_rebuild_preserves_scroll_after_layout},
       {"swatch pair success feedback click drag report and deletion",
        swatch_pair_success_feedback_lifecycle},
       {"swatch pair rows fit 320/355/480/535/640 logical-pixel panels",
        swatch_pair_rows_fit_narrow_viewports},
       {"swatch HDR ITP copy and danger actions",
         swatch_itp_copy_and_danger_buttons},
       {"danger palette matches linear Display P3 reference",
         danger_palette_matches_linear_display_p3_reference},
       {"native production-window visual artifacts", visual_artifacts}});
}

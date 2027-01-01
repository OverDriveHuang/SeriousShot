#include "ui/qt/ui_language_runtime.hpp"
#include "ui/qt/qt_overlay_host.hpp"
#include "ui/qt/capture_error_message.hpp"
#include "application/capture_interaction_session.hpp"
#include "application/desktop_composite.hpp"
#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "platform/windows/windows_overlay_input.hpp"
#include "domain/annotation/annotation_allocation_checkpoint.hpp"
#include "qt_test_input_platform_adapter.hpp"
#include "test_support.hpp"
#include <QApplication>
#include <QComboBox>
#include <QListView>
#include <QTemporaryDir>
#include <QLineEdit>
#include <QInputMethodEvent>
#include <QToolButton>
#include <QElapsedTimer>
#include <QThread>
#include <QImage>
#include <QStyle>
#include <fstream>
#include <condition_variable>
#include <chrono>
#include <future>
#include <limits>

using namespace hdrshot;
namespace {
class Window final : public QtOverlayWindowPort {
 public:
  int prepares{}, fronts{}, dialogs{}, resizes{}, recoveries{}, card_moves{}, card_shows{}, card_hides{};
  QPointer<QWidget> host;
  int text_requests{}, text_editor_requests{};
  bool visible_at_finish{};
  std::vector<bool> analyzer_handoffs;
  QRect card_rect;
  void move_magnifier(QWidget&,const QRect& r) override {++card_moves;card_rect=r;}
  void show_magnifier() override {++card_shows;}
  void hide_magnifier() override {++card_hides;}
  std::function<void()> interrupted;
  void prepare(QWidget&) override { ++prepares; }
  void configure(QWidget& widget, bool) override { host = &widget; ++fronts; }
  void resize(QWidget&) override { ++resizes; }
  void set_system_dialog_active(QWidget&, bool, bool) override { ++dialogs; }
  void* native_surface() const override { return nullptr; }
  void set_input_interrupted(std::function<void()> callback) override { interrupted = std::move(callback); }
  void restore_input_focus(QWidget&) override { ++recoveries; }
  void prepare_text_input(QWidget& widget) override {
    if (host != &widget || !widget.isVisible()) return;
    ++text_requests;
    if (widget.findChild<QLineEdit*>("annotationTextEditor")) ++text_editor_requests;
  }
  void finish_text_input(bool handoff_to_analyzer) override {
    visible_at_finish = host && host->isVisible();
    analyzer_handoffs.push_back(handoff_to_analyzer);
  }
};
class Presenter final : public PreviewPresenterPort {
 public:
  int frames{};
  std::optional<PresentPreviewRequest> last;
  void cancel(SessionId, OperationId) override {}
  void present(const PresentPreviewRequest& request, Completion done) override {
    ++frames;
    last = request;
    done(Result<PresentReceipt, Error>::success(PresentReceipt{
        request.model.session_id, request.operation_id, request.model.frozen_desktop->frame_id,
        request.model.display_generation, request.model.selection.revision,
        request.model.annotation_document.revision, request.model.initial_highlight.revision}));
  }
};

class GatedPixelSource final : public LinearSource {
 public:
  PixelSize size_px() const override{return {1000,600};}
  std::size_t byte_count() const override{return 1000*600*16;}
  Result<bool,Error> wait_until_ready() const override {++waits;return Result<bool,Error>::success(true);}
  Result<LinearFloatPixels,Error> read_region(PixelRect r) const override {
    std::unique_lock lock(mutex);regions.push_back(r);entered.notify_all();
    if(block_first && regions.size()==1) release.wait(lock,[&]{return released;});
    return Result<LinearFloatPixels,Error>::success(LinearFloatPixels{float(r.x),float(r.y),4.F,1.F});
  }
  void unblock(){std::lock_guard lock(mutex);released=true;release.notify_all();}
  bool await_first(){std::unique_lock lock(mutex);return entered.wait_for(lock,std::chrono::seconds(2),[&]{return !regions.empty();});}
  mutable std::mutex mutex;mutable std::condition_variable entered,release;
  mutable std::vector<PixelRect> regions;mutable std::atomic<int> waits{};
  bool block_first{true},released{};
};
class ReadoutPixelSource final : public LinearSource {
 public:
  explicit ReadoutPixelSource(LinearFloatPixels pixels) : pixels_(std::move(pixels)) {}
  PixelSize size_px() const override { return {1, 1}; }
  std::size_t byte_count() const override { return 4 * sizeof(float); }
  Result<bool, Error> wait_until_ready() const override {
    return Result<bool, Error>::success(true);
  }
  Result<LinearFloatPixels, Error> read_region(PixelRect rect) const override {
    HDRSHOT_CHECK((rect == PixelRect{0, 0, 1, 1}));
    return Result<LinearFloatPixels, Error>::success(pixels_);
  }
 private:
  LinearFloatPixels pixels_;
};
void sampler_frozen_sdr_provenance_reaches_scalar_rows() {
  struct Case {
    analysis::Rgb source;
    bool frozen_sdr, tolerance;
    DisplayDynamicRange range;
    bool valid, sdr;
  };
  const auto first_hdr = std::nextafter(kCaptureSdrMaximumEdr,
      std::numeric_limits<float>::infinity());
  const std::vector<Case> cases{
    {{1.0001456, .9998814, 1.0002469}, true, false, DisplayDynamicRange::sdr, true, true},
    {{1.0040311, .8, .2}, true, false, DisplayDynamicRange::sdr, true, true},
    {{1.0040311, .8, .2}, false, false, DisplayDynamicRange::sdr, true, false},
    {{1.0001456, .9998814, 1.0002469}, false, true, DisplayDynamicRange::hdr, true, true},
    {{kCaptureSdrMaximumEdr, .5, .2}, false, true, DisplayDynamicRange::hdr, true, true},
    {{first_hdr, .5, .2}, false, true, DisplayDynamicRange::hdr, true, false},
    {{2, .5, .2}, false, true, DisplayDynamicRange::hdr, true, false},
    // A contradictory hand-built segment cannot override HDR pixels.
    {{2, .5, .2}, true, true, DisplayDynamicRange::hdr, true, false},
    {{-.1, .3, .7}, true, false, DisplayDynamicRange::sdr, true, true},
    {{std::numeric_limits<double>::quiet_NaN(), .3, .7}, true, false,
        DisplayDynamicRange::sdr, false, false},
  };
  MagnifierReadings fields;
  fields.selected.fill(false);
  for (int i : {1, 4, 7, 9}) fields.selected[i] = true;
  for (bool native : {false, true}) for (const auto& test : cases) {
    auto frozen = std::make_shared<FrozenDesktop>();
    CanonicalFrameSegment segment;
    segment.display_id = {7}; segment.size_px = {1, 1};
    segment.pixel_format = PixelFormat::rgba32_float;
    segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear,
                        AlphaMode::opaque, 0};
    segment.display_dynamic_range = test.range;
    segment.capture_frozen_sdr = test.frozen_sdr;
    segment.capture_sdr_tolerance = test.tolerance;
    LinearFloatPixels pixels{float(test.source[0]), float(test.source[1]),
                             float(test.source[2]), 1};
    if (native) segment.linear_source = std::make_shared<ReadoutPixelSource>(pixels);
    else segment.rgba_float = pixels;
    frozen->canonical_segments.push_back(std::move(segment));
    auto completion = std::make_shared<std::promise<MagnifierSampleResult>>();
    auto ready = completion->get_future();
    MagnifierSampler sampler;
    sampler.submit({frozen, {7}, {0, 0}, 1, 203},
        [completion](auto result) { completion->set_value(std::move(result)); });
    HDRSHOT_CHECK(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto result = ready.get();
    HDRSHOT_CHECK(result.readout.valid == test.valid);
    HDRSHOT_CHECK(result.readout.sdr == test.sdr);
    if (test.valid) {
      for (int c = 0; c < 3; ++c)
        HDRSHOT_CHECK(result.readout.source[c] == pixels[c]);
      const auto strict = magnifier_readout(result.readout.source, 203, false);
      HDRSHOT_CHECK(result.readout.nits == strict.nits && result.readout.pq == strict.pq);
    }
    for (const auto& row : magnifier_scalar_rows(result.readout, fields))
      if (!row.heading) HDRSHOT_CHECK((row.value != "--") == (test.valid && test.sdr));
  }
}
// Compare the actual label with an unclipped reference on a larger canvas.
// A prefix, minus, dash or trailing zero that overhangs the cell must fail.
void check_label_ink(QLabel *label, double dpr, int pad, const QString &expected) {
  QImage actual(qRound((label->width()+16)*dpr), qRound((label->height()+16)*dpr),
                QImage::Format_ARGB32_Premultiplied);
  actual.setDevicePixelRatio(dpr);
  actual.fill(Qt::transparent);
  QImage reference = actual.copy();
  label->render(&actual, {8,8}, {}, QWidget::DrawChildren);
  QPainter p(&reference);
  p.setFont(label->font());
  p.setPen(label->palette().color(QPalette::WindowText));
  p.drawText(QRectF(8 + pad, 8, label->width() - 2*pad, label->height()),
             int(label->alignment()) | Qt::TextDontClip, expected);
  p.end();
  if (actual != reference)
    std::cerr << "glyph mismatch dpr=" << dpr << " width=" << label->width()
              << " value=" << label->text().toStdString() << " pad=" << pad << '\n';
  HDRSHOT_CHECK(actual == reference);
}

QStringList expected_magnifier_titles() {
  const bool en = qApp->arguments().contains("--english-language-regression");
  return {en ? "Linear P3 · EDR" : "线性 P3 · EDR",
          en ? "Y′R′G′B′ / P3-sRGB (SDR)" : "Y′R′G′B′ / P3-sRGB（SDR）",
          en ? "Y′R′G′B′ / sRGB-sRGB (SDR)" : "Y′R′G′B′ / sRGB-sRGB（SDR）",
          "Y′R′G′B′ / P3-PQ", "Y′R′G′B′ / BT.2020-PQ",
          en ? "Linear YRGB / nit · P3" : "线性 YRGB / nit · P3",
          en ? "Linear YRGB / nit · sRGB" : "线性 YRGB / nit · sRGB",
          en ? "Linear YRGB / nit · BT.2020" : "线性 YRGB / nit · BT.2020",
          en ? "L*a*b* · D65 (SDR)" : "L*a*b* · D65（SDR）", "ITP", "ICtCp",
          en ? "Hue / Chroma · a*b* (SDR)" : "Hue / Chroma · a*b*（SDR）",
          "Hue / Chroma · TP"};
}

void magnifier_grid_headings_and_columns() {
  const auto titles = expected_magnifier_titles();
  for (bool all : {false, true}) for (int width : {162, 163, 164, 165, 200, 202, 208, 216, 219, 220, 221}) {
    QWidget parent;
    CaptureMagnifierPanel panel(&parent);
    if (!all) panel.setFont(QFont(panel.font().family(), 16));
    MagnifierReadings fields;
    fields.selected.fill(all);
    if (!all) fields.selected[9] = true;
    const int text_height = panel.text_height(fields, width);
    panel.resize(width, CaptureMagnifierPanel::header_height() + width + text_height);
    panel.show_sample({1, 2}, magnifier_readout({.2, .5, .1}, 203, false), fields, width, 8, false);
    HDRSHOT_CHECK(panel.text_height(fields) == text_height);
    const auto headings = panel.findChildren<QLabel*>("magnifierGroupHeading");
    const auto channels = panel.findChildren<QLabel*>("magnifierChannel");
    const auto values = panel.findChildren<QLabel*>("magnifierScalarValue");
    const auto* content = panel.findChild<QWidget*>("captureMagnifierReadings");
    HDRSHOT_CHECK(content && content->size() == QSize(width, text_height));
    HDRSHOT_CHECK(content->geometry().bottom() == panel.rect().bottom());
    HDRSHOT_CHECK(headings.size() == (all ? 13 : 1));
    HDRSHOT_CHECK(values.size() == (all ? 44 : 4) && channels.size() == values.size());
    if (!all) HDRSHOT_CHECK(headings.front()->height() > 19);
    if (all && width == 220) {
      std::cerr << "magnifier qpa=" << QApplication::platformName().toStdString()
                << " style=" << qApp->style()->metaObject()->className()
                << " language=" << (qApp->arguments().contains("--english-language-regression") ? "en" : "zh_CN")
                << " logical_dpi=" << panel.logicalDpiX() << 'x' << panel.logicalDpiY()
                << " dpr=" << panel.devicePixelRatioF() << '\n';
      for (const auto *label : {headings.front(), channels.front(), values.front()}) {
        const auto resolved = label->fontInfo();
        std::cerr << label->objectName().toStdString() << " family=" << resolved.family().toStdString()
                  << " pt=" << resolved.pointSizeF() << " px=" << resolved.pixelSize() << '\n';
      }
    }
    const int inset = values.back()->geometry().right() - channels.back()->geometry().right();
    HDRSHOT_CHECK(inset >= 2 && inset <= 7);
    if (width >= panel.minimum_grid_width()) HDRSHOT_CHECK(inset == 7);
    int n = 0, bottom = -1;
    for (int i = 0; i < headings.size(); ++i) {
      auto *label = headings[i];
      HDRSHOT_CHECK(label->font().pointSizeF() == std::max(9., panel.font().pointSizeF()-1));
      HDRSHOT_CHECK(label->text() == titles[all ? i : 2]);
      HDRSHOT_CHECK(label->wordWrap() && label->height() >= label->heightForWidth(label->width()));
      HDRSHOT_CHECK(label->y() > bottom && content->rect().contains(label->geometry()));
      const QFontMetricsF fm(label->font(), label);
      if (fm.horizontalAdvance(label->text()) <= label->width()) {
        check_label_ink(label,2.,0,label->text());
      } else if (all && i >= 1 && i <= 7) {
        const auto parts = label->text().split(i <= 4 ? "/ " : "· ");
        HDRSHOT_CHECK(parts.size() == 2);
        const auto first = parts[0] + (i <= 4 ? "/" : "·");
        if (fm.horizontalAdvance(first) <= label->width() && fm.horizontalAdvance(parts[1]) <= label->width())
          check_label_ink(label,2.,0,first + '\n' + parts[1]);
      }
      if (!all || (i >= 1 && i <= 7)) {
        HDRSHOT_CHECK(channels[n]->text() == (i <= 4 ? "Y′" : "Y"));
        HDRSHOT_CHECK(label->geometry().right() < channels[n]->x());
        HDRSHOT_CHECK(channels[n]->geometry().right() < values[n]->x());
        HDRSHOT_CHECK(label->y() == channels[n]->y() && label->y() == values[n]->y());
        ++n;
      }
      const int count = i >= 11 ? 2 : 3;
      int right = -1;
      for (int c = 0; c < count; ++c, ++n) {
        HDRSHOT_CHECK(channels[n]->font().pointSizeF() == panel.font().pointSizeF());
        // A centered pair can still lose the descender of Cp if the title
        // is shifted down within a box without reserving a complete line.
        const auto *channel = channels[n];
        HDRSHOT_CHECK(channel->contentsRect().height() >= qCeil(QFontMetricsF(channel->font(), channel).height()));
        HDRSHOT_CHECK(channel->height() >= channel->heightForWidth(channel->width()));
        HDRSHOT_CHECK(channels[n]->y() > label->geometry().bottom());
        HDRSHOT_CHECK(channels[n]->geometry().bottom() < values[n]->y());
        HDRSHOT_CHECK(values[n]->x() == right + (c ? 2 : 1));
        HDRSHOT_CHECK(values[n]->geometry().right() - channels[n]->geometry().right() == inset);
        if (count == 3 && all) {
          HDRSHOT_CHECK(values[n]->x() == values[c]->x());
          HDRSHOT_CHECK(values[n]->width() == values[c]->width());
        }
        right = values[n]->geometry().right();
        bottom = values[n]->geometry().bottom();
      }
      HDRSHOT_CHECK(right == width - 1);
    }
    HDRSHOT_CHECK(n == values.size() && bottom == text_height - 1);
    for (const auto *label : values) {
      HDRSHOT_CHECK(label->text() != "--");
      HDRSHOT_CHECK(content->rect().contains(label->geometry()));
      const auto fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
      HDRSHOT_CHECK(label->font().pointSizeF() == fixed.pointSizeF());
      HDRSHOT_CHECK(label->fontInfo().family() == QFontInfo(fixed).family());
    }
    if (all) {
      HDRSHOT_CHECK(channels[40]->text() == "Hue a*b* · °" && channels[42]->text() == "Hue TP · °");
      panel.show_sample({3,4}, magnifier_readout({.5,.5,.5},203,false),fields,width,8,false);
      HDRSHOT_CHECK(values[40]->text() == "—" && values[42]->text() == "—");
      panel.show_sample({5,6}, magnifier_readout({0,10000./203,0},203,false),fields,width,8,false);
      HDRSHOT_CHECK(values[3]->text() == "--" && values[40]->text() == "--");
      HDRSHOT_CHECK(values[21]->text() == "10000.0000" && values[24]->text() == "-2249.4018");
      HDRSHOT_CHECK(values[25]->text() == "10420.5695");
    }
  }
}

void magnifier_stacked_ink_margins() {
  QWidget parent;
  CaptureMagnifierPanel panel(&parent);
  MagnifierReadings fields;
  fields.selected.fill(true);
  const int width = panel.minimum_grid_width();
  const int height = panel.text_height(fields, width);
  panel.resize(width, CaptureMagnifierPanel::header_height() + height);
  auto sample = magnifier_readout({.0001, .55, .76234}, 203, false);
  sample.source[2] = -1e308; // Wrap in just one column.
  panel.show_sample({1, 2}, sample, fields, 0, 8, false);
  auto *grid = panel.findChild<QWidget*>("captureMagnifierReadings");
  HDRSHOT_CHECK(grid);
  const auto headings = grid->findChildren<QLabel*>("magnifierGroupHeading");
  const auto values = grid->findChildren<QLabel*>("magnifierScalarValue");
  const qreal scale = panel.devicePixelRatioF();
  QImage image(qRound(width * scale), qRound(height * scale), QImage::Format_ARGB32_Premultiplied);
  image.setDevicePixelRatio(scale);
  image.fill(Qt::transparent);
  grid->render(&image);
  // Measure the ink of each label/value pair, excluding the grid rules and
  // the single-line Y or Y-prime reading embedded in the heading.
  const auto background = grid->palette().color(QPalette::Window);
  int checked = 0;
  for (int i = 0; i < headings.size(); ++i) {
    const int start = headings[i]->geometry().bottom() + 2;
    const int end = i + 1 < headings.size() ? headings[i + 1]->y() : height;
    const int top = qRound(start * scale), bottom = qRound(end * scale);
    for (auto *value : values) {
      if (value->y() < start || value->y() >= end) continue;
      const int left = qRound((value->x() + 1) * scale);
      const int right = qRound(value->geometry().right() * scale);
      int first = bottom, last = top - 1;
      for (int y = top; y < bottom; ++y) for (int x = left; x < right; ++x) {
        if (std::abs(qGreen(image.pixel(x, y)) - background.green()) <= 22) continue;
        first = std::min(first, y);
        last = std::max(last, y);
      }
      HDRSHOT_CHECK(first > top && first < qRound(value->y() * scale));
      HDRSHOT_CHECK(last < bottom - 1 && last >= qRound(value->y() * scale));
      const int above = first - top, below = bottom - 1 - last;
      if (std::abs(above - below) > qCeil(2 * scale))
        std::cerr << "stacked cell " << checked << " margins=" << above << '/' << below << '\n';
      HDRSHOT_CHECK(std::abs(above - below) <= qCeil(2 * scale));
      ++checked;
    }
  }
  HDRSHOT_CHECK(checked == 37);
}

void magnifier_fixed_geometry_and_number_ink() {
  QWidget parent;
  CaptureMagnifierPanel panel(&parent);
  MagnifierReadings fields;
  const auto fixed = QFontDatabase::systemFont(QFontDatabase::FixedFont);
  const QFontMetricsF fm(fixed, &panel);
  const int digits = qCeil(std::max(fm.horizontalAdvance("10000.0000"),
                                     fm.horizontalAdvance("-2249.4018")));
  const int minimum = panel.minimum_grid_width();
  HDRSHOT_CHECK((minimum - 2) / 3 >= digits + 2 + 7);
  std::cerr << "magnifier " << QFontInfo(fixed).family().toStdString() << ' '
            << fixed.pointSizeF() << "pt, ten digits=" << fm.horizontalAdvance("-2249.4018") << '\n';
  for (double dpr : {1.,1.25,1.5,1.75,2.}) for (int zoom : {4,8,12,16}) {
    const int side = magnifier_odd_pixels(int(220*dpr),zoom)*zoom;
    const int width = qCeil(side/dpr);
    panel.resize(width, 28+width+panel.text_height(fields,width));
    panel.show_sample({1,2},{},fields,width,zoom,false,side/dpr);
    const auto values = panel.findChildren<QLabel*>("magnifierScalarValue");
    const auto channels = panel.findChildren<QLabel*>("magnifierChannel");
    HDRSHOT_CHECK(values.size() == 7 && channels.size() == 7);
    // Check the actual painted digits against the caption edge, including Y.
    const int pad = values[0]->geometry().right() - channels[0]->geometry().right();
    HDRSHOT_CHECK(pad >= 2 && pad <= 7);
    if (width >= minimum) HDRSHOT_CHECK(pad == 7);
    const int span = values[0]->width();
    if (span >= digits + 4) HDRSHOT_CHECK(span - pad - 2 >= digits);
    std::vector<QRect> rects;
    for (auto *v : values) rects.push_back(v->geometry());
    auto pressure = magnifier_readout({.5,.5,.5},203,false);
    pressure.nits = {-2249.4018,10000.,10420.5695};
    pressure.y_nits = -123456.;
    pressure.source = {1234567., -10000., -1e308};
    panel.show_sample({3,4},pressure,fields,width,zoom,false,side/dpr);
    HDRSHOT_CHECK(panel.findChildren<QLabel*>("magnifierScalarValue") == values);
    const QStringList expected{"1234567.0000","-10000.0000","-1.0000e+308","-123456.0000",
                               "-2249.4018","10000.0000","10420.5695"};
    for (int i = 0; i < 7; ++i) {
      auto *v = values[i];
      HDRSHOT_CHECK(v->geometry() == rects[std::size_t(i)] && v->text() == expected[i]);
      bool parsed = false;
      v->text().toDouble(&parsed);
      HDRSHOT_CHECK(parsed);
      auto painted = expected[i];
      if (fm.horizontalAdvance(painted) > v->width() - pad - 2)
        painted.insert(painted.contains('e') ? painted.indexOf('e') : painted.indexOf('.'), '\n');
      check_label_ink(v, dpr, pad, painted);
    }
    QImage ui(qRound(width*dpr),qRound(panel.height()*dpr),QImage::Format_ARGB32_Premultiplied);
    ui.setDevicePixelRatio(dpr);
    ui.fill(Qt::transparent);
    panel.render(&ui);
    const int top = qRound(28*dpr);
    for (int y = 0; y < ui.height(); ++y) for (int x = 0; x < ui.width(); ++x) {
      if (x >= side || y < top || y >= top + side)
        HDRSHOT_CHECK(qAlpha(ui.pixel(x,y)) == 255);
      if (x >= 4 && x < side-4 && y >= top+4 && y < top+side-4)
        HDRSHOT_CHECK(qAlpha(ui.pixel(x,y)) == 0);
    }
  }
  fields.selected.fill(true);
  panel.show_sample({0,0},magnifier_readout({.5,.5,.5},203,false),fields,panel.width(),8,false);
  const auto values = panel.findChildren<QLabel*>("magnifierScalarValue");
  const auto channels = panel.findChildren<QLabel*>("magnifierChannel");
  const int hue_pad = values[40]->geometry().right() - channels[40]->geometry().right();
  check_label_ink(values[40], 2., hue_pad, "—");
}
FrozenDesktopRef magnifier_source(const std::shared_ptr<LinearSource>& pixel,double scale=1) {
  auto frozen=std::make_shared<FrozenDesktop>();frozen->frame_id={31};frozen->display_generation=9;
  CanonicalFrameSegment s;s.display_id={7};s.desktop_frame_points={-800,-400,1000/scale,600/scale};s.point_pixel_scale=scale;s.size_px={1000,600};s.pixel_format=PixelFormat::rgba32_float;s.encoding={ColorPrimaries::display_p3,TransferFunction::linear,AlphaMode::opaque,0};s.linear_source=pixel;frozen->canonical_segments.push_back(std::move(s));return frozen;
}
// Every read waits for its own permit. Only tests control latency/failure;
// production sampling and its latest-pending queue remain unchanged.
class SteppedPixelSource final : public LinearSource {
 public:
  PixelSize size_px() const override { return {1000,600}; }
  std::size_t byte_count() const override { return 1000*600*16; }
  Result<bool,Error> wait_until_ready() const override { return Result<bool,Error>::success(true); }
  Result<LinearFloatPixels,Error> read_region(PixelRect rect) const override {
    std::unique_lock lock(mutex_);
    const auto index = ++entered_;
    changed_.notify_all();
    changed_.wait(lock,[&]{return open_ || permits_.size() >= index;});
    if (!open_ && !permits_[index-1])
      return Result<LinearFloatPixels,Error>::failure({ErrorCode::presenter_failed,"gated readback",Retryability::same_input,{}});
    return Result<LinearFloatPixels,Error>::success({float(rect.x)/1000.F,float(rect.y)/1000.F,.4F,1.F});
  }
  bool await_read(std::size_t count) {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock,std::chrono::seconds(2),[&]{return entered_ >= count;});
  }
  void permit(bool success=true) {
    std::lock_guard lock(mutex_);permits_.push_back(success);changed_.notify_all();
  }
  void unblock_all() {
    std::lock_guard lock(mutex_);open_=true;changed_.notify_all();
  }
 private:
  mutable std::mutex mutex_;
  mutable std::condition_variable changed_;
  mutable std::size_t entered_{};
  std::vector<bool> permits_;
  bool open_{};
};
void host_pending_readings_have_one_bounded_grace(bool use_card) {
  struct Card final : MagnifierCardPresenterPort {
    std::optional<MagnifierCardFrame> last;
    void present_card(MagnifierCardFrame frame,Completion done) override {
      const auto revision=frame.revision;last=std::move(frame);
      done(Result<std::uint64_t,Error>::success(revision));
    }
    void invalidate_card(std::uint64_t) override {}
  };
  test::TestInputPlatformAdapter input;
  const auto pixels=std::make_shared<SteppedPixelSource>();
  struct ReleaseOnExit {
    std::shared_ptr<SteppedPixelSource> pixels;
    ~ReleaseOnExit(){pixels->unblock_all();}
  } release{pixels};
  auto native=std::make_unique<Window>();auto* window=native.get();
  QtOverlayHost host(std::move(native),{7},{1,{}},input);host.resize(1000,600);
  auto card=std::make_shared<Card>();
  if(use_card)host.set_magnifier_card(card);
  auto presenter=std::make_shared<Presenter>();
  SettingsSnapshot settings;
  settings.analysis_defaults.magnifier.selected.fill(false);
  settings.analysis_defaults.magnifier.selected[0]=true;
  host.set_export_requested({},settings);
  host.activate_capture({magnifier_source(pixels),{{1},{1},{31},9,1,0}},presenter,
      std::make_shared<std::atomic<std::uint64_t>>(2));
  auto* editor=host.findChild<QWidget*>("overlayEditor");HDRSHOT_CHECK(editor);
  auto* panel=host.findChild<QWidget*>("captureMagnifierPanel");HDRSHOT_CHECK(panel);
  const auto move=[&](PixelPoint point) {
    const QPointF at(point.x,point.y);
    QMouseEvent event(QEvent::MouseMove,at,at,QPointF(editor->mapToGlobal(at.toPoint())),Qt::NoButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(editor,&event);
  };
  const auto values=[&] {
    QStringList result;
    for(const auto* label:panel->findChildren<QLabel*>("magnifierScalarValue"))result << label->text();
    return result;
  };
  const auto expected=[&](PixelPoint point) {
    const auto readout=magnifier_readout({float(point.x)/1000.F,float(point.y)/1000.F,.4F},203,false);
    QStringList result;
    for(const auto& row:magnifier_scalar_rows(readout,settings.analysis_defaults.magnifier))
      if(!row.heading)result << row.value;
    return result;
  };
  const auto blank=[&] {
    const auto text=values();return !text.empty() && std::all_of(text.begin(),text.end(),[](const auto& v){return v=="--";});
  };
  const auto spin=[&](auto predicate) {
    QElapsedTimer timer;timer.start();
    while(!predicate() && timer.elapsed()<2000){QApplication::processEvents();QThread::msleep(1);}
    return predicate();
  };
  const auto process_for=[&](int ms) {
    QElapsedTimer timer;timer.start();
    while(timer.elapsed()<ms){QApplication::processEvents();QThread::msleep(1);}
  };
  const auto at=[&](PixelPoint point) {
    HDRSHOT_CHECK(host.magnifier_preview().visible && host.magnifier_preview().center==point);
    bool coordinates=false;
    for(const auto* label:panel->findChildren<QLabel*>())
      coordinates |= label->text()==QString("%1, %2").arg(point.x).arg(point.y);
    HDRSHOT_CHECK(coordinates);
    if(use_card) {
      HDRSHOT_CHECK(card->last && card->last->image.center==point);
      HDRSHOT_CHECK(card->last->revision==host.magnifier_preview().revision);
      HDRSHOT_CHECK(window->card_rect==panel->geometry());
    } else HDRSHOT_CHECK(presenter->last->model.magnifier.center==point);
  };
  move({123,87});HDRSHOT_CHECK(pixels->await_read(1));HDRSHOT_CHECK(blank());at({123,87});
  pixels->permit();HDRSHOT_CHECK(spin([&]{return values()==expected({123,87});}));
  const auto first=values();
  move({200,100});HDRSHOT_CHECK(pixels->await_read(2));
  HDRSHOT_CHECK(values()==first);at({200,100});
  process_for(15);HDRSHOT_CHECK(values()==first);
  pixels->permit();HDRSHOT_CHECK(spin([&]{return values()==expected({200,100});}));
  process_for(110);HDRSHOT_CHECK(values()==expected({200,100})); // replacement cancels expiry

  move({300,100});HDRSHOT_CHECK(pixels->await_read(3));
  HDRSHOT_CHECK(values()==expected({200,100}));
  // Requests keep arriving faster than the grace interval. A restarted timer
  // would leave old digits visible here indefinitely.
  QElapsedTimer motion;motion.start();PixelPoint latest{300,100};
  int moves=0;
  while(motion.elapsed()<130) {
    latest={310+moves++,120};move(latest);process_for(5);
  }
  HDRSHOT_CHECK(moves>2 && blank());at(latest);
  const auto expired_position=panel->geometry();
  process_for(20);HDRSHOT_CHECK(blank() && panel->geometry()==expired_position);at(latest);
  pixels->permit();HDRSHOT_CHECK(pixels->await_read(4)); // obsolete third request is discarded
  process_for(5);HDRSHOT_CHECK(blank());at(latest);
  pixels->permit();
  HDRSHOT_CHECK(spin([&]{return host.magnifier_counters().in_flight==0;}));
  process_for(5);HDRSHOT_CHECK(blank()); // current success alone cannot unlatch moving digits
  std::size_t read=4;
  for(int i=0;i<6;++i) {
    latest={400+i*3,140};move(latest);HDRSHOT_CHECK(pixels->await_read(++read));
    const auto delivered=host.magnifier_counters().delivered;
    pixels->permit();
    HDRSHOT_CHECK(spin([&]{return host.magnifier_counters().delivered>delivered;}));
    process_for(5);HDRSHOT_CHECK(blank());at(latest);
  }
  // Only the last point's cached result may return after 50ms stationary.
  HDRSHOT_CHECK(spin([&]{return values()==expected(latest);}));at(latest);
  process_for(100);HDRSHOT_CHECK(values()==expected(latest));

  move({500,100});HDRSHOT_CHECK(pixels->await_read(++read));
  HDRSHOT_CHECK(values()==expected(latest));
  pixels->permit(false);HDRSHOT_CHECK(spin(blank));at({500,100});
  move({550,100});HDRSHOT_CHECK(pixels->await_read(++read));HDRSHOT_CHECK(blank());
  pixels->permit();HDRSHOT_CHECK(spin([&]{return values()==expected({550,100});}));

  move({570,100});HDRSHOT_CHECK(pixels->await_read(++read));
  process_for(110);HDRSHOT_CHECK(blank()); // already stationary >50ms, but no current result
  const auto delivered=host.magnifier_counters().delivered;
  pixels->permit();
  HDRSHOT_CHECK(spin([&]{return host.magnifier_counters().delivered>delivered;}));
  process_for(5);HDRSHOT_CHECK(values()==expected({570,100})); // no additional settling delay

  move({600,100});HDRSHOT_CHECK(pixels->await_read(++read));HDRSHOT_CHECK(!blank());
  host.set_system_dialog_active(true);HDRSHOT_CHECK(!host.magnifier_preview().visible);
  const auto hidden_shows=window->card_shows;
  process_for(110);HDRSHOT_CHECK(!host.magnifier_preview().visible && window->card_shows==hidden_shows);
  host.set_system_dialog_active(false);
  move({700,100});HDRSHOT_CHECK(blank());at({700,100});
  pixels->permit();HDRSHOT_CHECK(pixels->await_read(++read));
  process_for(5);HDRSHOT_CHECK(blank()); // late hidden request cannot seed the reopened panel
  pixels->permit();HDRSHOT_CHECK(spin([&]{return values()==expected({700,100});}));
  process_for(110);HDRSHOT_CHECK(values()==expected({700,100}));at({700,100});

  move({750,100});HDRSHOT_CHECK(pixels->await_read(++read));HDRSHOT_CHECK(!blank());
  // Re-activation invalidates both queued sampling and old initial callbacks.
  // Two activations before the event loop also leave an obsolete initial timer.
  for(std::uint64_t session : {2U,3U})
    host.activate_capture({magnifier_source(pixels),{{session},{1},{31},9,1,0}},presenter,
        std::make_shared<std::atomic<std::uint64_t>>(2));
  editor=host.findChildren<QWidget*>("overlayEditor").back();
  panel=host.findChildren<QWidget*>("captureMagnifierPanel").back();
  move({780,120});HDRSHOT_CHECK(blank());at({780,120});
  pixels->permit();HDRSHOT_CHECK(pixels->await_read(++read));
  process_for(5);HDRSHOT_CHECK(blank());
  pixels->permit();HDRSHOT_CHECK(spin([&]{return values()==expected({780,120});}));
  process_for(110);HDRSHOT_CHECK(values()==expected({780,120}));at({780,120});

  move({800,100});HDRSHOT_CHECK(pixels->await_read(++read));
  QKeyEvent escape(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);QApplication::sendEvent(&host,&escape);
  pixels->permit();process_for(110);HDRSHOT_CHECK(!host.magnifier_preview().visible && !host.isVisible());
}
void tiny_sampler_coalesces_stale_results_and_releases_cancelled_owners() {
  auto pixels=std::make_shared<GatedPixelSource>();auto frozen=magnifier_source(pixels);
  MagnifierSampler sampler;
  std::mutex delivered_mutex;std::vector<MagnifierSampleResult> delivered;
  const auto done=[&](auto result){std::lock_guard lock(delivered_mutex);delivered.push_back(std::move(result));};
  sampler.submit({frozen,{7},{10,20},1,203},done);
  const bool entered=pixels->await_first();
  if(!entered)pixels->unblock(); HDRSHOT_CHECK(entered);
  for(std::uint64_t r=2;r<=100;++r) sampler.submit({frozen,{7},{int(r),40},r,203},done);
  const auto busy=sampler.counters();
  pixels->unblock(); // unblock before any assertion can unwind fixture references
  HDRSHOT_CHECK(busy.in_flight==1 && busy.pending==1 && busy.readbacks==1 && busy.requested==100);
  const auto drained=[&]{std::lock_guard lock(delivered_mutex);return delivered.size()==1 && sampler.counters().in_flight==0 && sampler.counters().pending==0;};
  QElapsedTimer timer;timer.start();while(!drained() && timer.elapsed()<2000) QThread::msleep(1);
  HDRSHOT_CHECK(drained());
  {std::lock_guard lock(delivered_mutex);HDRSHOT_CHECK(delivered.size()==1);HDRSHOT_CHECK(delivered[0].revision==100 && delivered[0].point==(PixelPoint{100,40}));HDRSHOT_CHECK(delivered[0].readout.source==(analysis::Rgb{100,40,4}));}
  HDRSHOT_CHECK(pixels->regions.size()==2 && pixels->waits==0);
  for(const auto r:pixels->regions)HDRSHOT_CHECK(r.width==1 && r.height==1);
  for(bool close : {false,true}) {
    auto blocked=std::make_shared<GatedPixelSource>();auto owner=magnifier_source(blocked);
    std::weak_ptr<const FrozenDesktop> weak=owner;std::atomic<int> callbacks{};
    MagnifierSampler cancelled;
    cancelled.submit({owner,{7},{1,2},1,203},[&](auto){++callbacks;});
    const bool began=blocked->await_first();if(!began)blocked->unblock();HDRSHOT_CHECK(began);
    cancelled.submit({owner,{7},{3,4},2,203},[&](auto){++callbacks;});
    if(close)cancelled.close();else cancelled.invalidate();
    owner.reset();blocked->unblock();timer.restart();
    while((cancelled.counters().in_flight || !weak.expired()) && timer.elapsed()<2000) QThread::msleep(1);
    HDRSHOT_CHECK(!cancelled.counters().in_flight && callbacks==0 && weak.expired());
    HDRSHOT_CHECK(blocked->regions.size()==1 && cancelled.counters().pending==0);
  }
}

void host_magnifier_pairs_physical_coordinates_and_off_does_no_work() {
  hdrshot::test::TestInputPlatformAdapter input;
  for(double scale : {1.,1.25,1.5,2.}) for(bool enabled : {false,true}) {
    auto native=std::make_unique<Window>();
    QtOverlayHost host(std::move(native),{7},{1,{}},input);
    host.resize(int(1000/scale),int(600/scale));
    auto pixels=std::make_shared<GatedPixelSource>();pixels->block_first=enabled;
    const auto frozen=magnifier_source(pixels,scale);
    SettingsSnapshot settings;settings.analysis_defaults.magnifier_enabled=enabled;
    host.set_export_requested({},settings);
    auto presenter=std::make_shared<Presenter>();
    host.activate_capture({frozen,{{1},{1},{31},9,1,0}},presenter,std::make_shared<std::atomic<std::uint64_t>>(2));
    auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));HDRSHOT_CHECK(editor);
    const auto spin=[&](auto predicate){QElapsedTimer t;t.start();while(!predicate() && t.elapsed()<1500){QApplication::processEvents();QThread::msleep(1);}return predicate();};
    const auto move=[&](QPointF at){QMouseEvent event(QEvent::MouseMove,at,at,QPointF(editor->mapToGlobal(at.toPoint())),Qt::NoButton,Qt::NoButton,Qt::NoModifier);QApplication::sendEvent(editor,&event);};
    const QPointF point{123.,87.};move(point);
    const PixelPoint expected{int(std::floor(123*scale)),int(std::floor(87*scale))};
    if(enabled) {
      const bool immediate=host.magnifier_preview().visible && host.magnifier_preview().center==expected;
      const bool sampling=pixels->await_first();pixels->unblock();
      HDRSHOT_CHECK(immediate && sampling);
      HDRSHOT_CHECK(spin([&]{return host.magnifier_preview().visible && host.magnifier_preview().center==expected;}));
      const auto preview=host.magnifier_preview();HDRSHOT_CHECK(valid_magnifier_preview(preview,{1000,600}));
      auto* panel=dynamic_cast<CaptureMagnifierPanel*>(host.findChild<QWidget*>("captureMagnifierPanel"));HDRSHOT_CHECK(panel && panel->isVisible());
      HDRSHOT_CHECK_NEAR(panel->x()*scale,preview.viewport.x,.51);
      HDRSHOT_CHECK_NEAR((panel->y()+CaptureMagnifierPanel::header_height())*scale,preview.viewport.y,.51);
      HDRSHOT_CHECK(std::abs(panel->width()*scale-preview.viewport.width)<scale+0.01);
      const auto values=panel->findChildren<QLabel*>("magnifierScalarValue");HDRSHOT_CHECK(values.size()>=4);
      for(const auto* value:values) HDRSHOT_CHECK(value->width()>=value->fontMetrics().horizontalAdvance(value->text()));
      HDRSHOT_CHECK(presenter->last->model.magnifier.center==expected);
      HDRSHOT_CHECK(spin([&]{return host.magnifier_counters().delivered>0;}));
      const auto before=host.magnifier_counters().readbacks;
      for(int i=0;i<50;++i)move(point);
      QApplication::processEvents();QThread::msleep(10);QApplication::processEvents();
      HDRSHOT_CHECK(host.magnifier_counters().readbacks==before);
      host.set_system_dialog_active(true);QApplication::processEvents();
      HDRSHOT_CHECK(!host.magnifier_preview().visible);
      const auto stopped=host.magnifier_counters().readbacks;
      move({100,100});QApplication::processEvents();HDRSHOT_CHECK(host.magnifier_counters().readbacks==stopped);
    } else {
      for(int i=0;i<20;++i)move({double(i+100),80});
      QApplication::processEvents();
      HDRSHOT_CHECK(host.magnifier_counters().requested==0 && host.magnifier_counters().readbacks==0);
      HDRSHOT_CHECK(!host.magnifier_preview().visible && pixels->regions.empty());
    }
  }
}

void magnifier_hole_excludes_existing_annotation_during_selection_resize() {
  hdrshot::test::TestInputPlatformAdapter input;
  QtOverlayHost host(std::make_unique<Window>(),{7},{1,{0,0,1000,600}},input);
  host.resize(1000,600);
  auto pixels=std::make_shared<GatedPixelSource>();pixels->block_first=false;
  host.activate_capture({magnifier_source(pixels),{{1},{1},{31},9,1,0}},
      std::make_shared<Presenter>(),std::make_shared<std::atomic<std::uint64_t>>(2));
  auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
  HDRSHOT_CHECK(editor);
  const auto mouse=[&](QEvent::Type type,QPointF at,Qt::MouseButton button,Qt::MouseButtons buttons){
    QMouseEvent event(type,at,at,QPointF(editor->mapToGlobal(at.toPoint())),button,buttons,Qt::NoModifier);
    QApplication::sendEvent(editor,&event);
  };
  host.findChild<QToolButton*>("toolRectangle")->click();
  mouse(QEvent::MouseButtonPress,{180,180},Qt::LeftButton,Qt::LeftButton);
  mouse(QEvent::MouseMove,{300,300},Qt::NoButton,Qt::LeftButton);
  mouse(QEvent::MouseButtonRelease,{300,300},Qt::LeftButton,Qt::NoButton);
  HDRSHOT_CHECK(editor->annotations().objects.size()==1);
  host.findChild<QToolButton*>("toolSelect")->click();
  const auto painted=[&] {
    QImage image(editor->size(),QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);
    QPainter painter(&image);editor->render(&painter,QPoint(),QRegion(),QWidget::RenderFlags{});
    return image;
  };
  HDRSHOT_CHECK(painted().pixelColor(240,180).alpha()>0);
  mouse(QEvent::MouseButtonPress,{0,300},Qt::LeftButton,Qt::LeftButton);
  mouse(QEvent::MouseMove,{120,300},Qt::NoButton,Qt::LeftButton);
  const auto preview=host.magnifier_preview();
  HDRSHOT_CHECK(preview.visible);
  const QRect hole(preview.viewport.x,preview.viewport.y,preview.viewport.width,preview.viewport.height);
  HDRSHOT_CHECK(hole.contains(240,180));
  const auto excluded=painted();
  for(int y=hole.top()+2;y<hole.bottom()-1;++y)
    for(int x=hole.left()+2;x<hole.right()-1;++x)
      HDRSHOT_CHECK(excluded.pixelColor(x,y).alpha()==0);
  host.set_system_dialog_active(true);
  HDRSHOT_CHECK(!host.magnifier_preview().visible);
  HDRSHOT_CHECK(painted().pixelColor(240,180).alpha()>0);
}

void magnifier_capture_defaults_are_frozen_and_next_session_reads_new_defaults() {
  hdrshot::test::TestInputPlatformAdapter input;
  SettingsSnapshot settings;
  settings.analysis_defaults.magnifier_zoom=4;
  settings.analysis_defaults.reference_white_nits=100;
  for(int session=0;session<3;++session) {
    const auto expected=settings.analysis_defaults;
    QtOverlayHost host(std::make_unique<Window>(),{7},{1,{}},input);
    host.resize(1000,600);
    host.set_export_requested({},settings);
    auto pixels=std::make_shared<GatedPixelSource>();pixels->block_first=false;
    host.activate_capture({magnifier_source(pixels),{{1},{1},{31},9,1,0}},
        std::make_shared<Presenter>(),std::make_shared<std::atomic<std::uint64_t>>(2));
    auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor);
    // A default change after creation belongs to the next capture, including
    // readings and reference white; ordinary pointer motion cannot reload it.
    settings.analysis_defaults.magnifier_zoom=16;
    settings.analysis_defaults.reference_white_nits=203;
    settings.analysis_defaults.magnifier.selected.fill(false);
    settings.analysis_defaults.magnifier.selected[3]=true;
    settings.analysis_defaults.magnifier_enabled=session==0;
    for(const QPointF at:{QPointF(10,20),QPointF(11,21)}) {
      QMouseEvent event(QEvent::MouseMove,at,at,QPointF(editor->mapToGlobal(at.toPoint())),Qt::NoButton,Qt::NoButton,Qt::NoModifier);
      QApplication::sendEvent(editor,&event);
      if(!expected.magnifier_enabled) {
        HDRSHOT_CHECK(!host.magnifier_preview().visible && host.magnifier_counters().requested==0);
        continue;
      }
      HDRSHOT_CHECK(host.magnifier_preview().zoom==expected.magnifier_zoom);
      std::vector<QString> values;
      for(const auto& row:magnifier_scalar_rows(magnifier_readout({at.x(),at.y(),4},expected.reference_white_nits,false),expected.magnifier))
        if(!row.heading)values.push_back(row.value);
      const auto correct=[&] {
        const auto actual=host.findChildren<QLabel*>("magnifierScalarValue");
        if(std::size_t(actual.size())!=values.size())return false;
        for(std::size_t i=0;i<values.size();++i)if(actual[qsizetype(i)]->text()!=values[i])return false;
        return true;
      };
      QElapsedTimer timer;timer.start();
      while(!correct() && timer.elapsed()<2000){QApplication::processEvents();QThread::msleep(1);}
      HDRSHOT_CHECK(correct());
    }
  }
}

void magnifier_late_readback_cannot_restore_hidden_cancelled_or_destroyed_host() {
  hdrshot::test::TestInputPlatformAdapter input;
  for(int action=0;action<4;++action) {
    auto host=std::make_unique<QtOverlayHost>(std::make_unique<Window>(),DisplayId{7},SelectionSnapshot{1,{}},input);
    host->resize(1000,600);
    auto pixels=std::make_shared<GatedPixelSource>();
    auto presenter=std::make_shared<Presenter>();
    auto frozen=magnifier_source(pixels);
    std::weak_ptr<const FrozenDesktop> weak_source=frozen;
    host->activate_capture({frozen,{{1},{1},{31},9,1,0}},presenter,
        std::make_shared<std::atomic<std::uint64_t>>(2));
    frozen.reset();
    auto* editor=dynamic_cast<OverlayEditorWidget*>(host->findChild<QWidget*>("overlayEditor"));
    const QPointF at(20,40);
    QMouseEvent event(QEvent::MouseMove,at,at,QPointF(editor->mapToGlobal(at.toPoint())),Qt::NoButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(editor,&event);
    const bool began=pixels->await_first();
    if(!began)pixels->unblock();HDRSHOT_CHECK(began);
    QApplication::processEvents();
    if(action==0)host->hide();
    if(action==1)host->set_interaction_locked(true);
    if(action==2){QKeyEvent escape(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);QApplication::sendEvent(host.get(),&escape);}
    if(action==3){host.reset();presenter->last.reset();}
    const bool hidden=!host || !host->magnifier_preview().visible;
    const auto frames=presenter->frames;
    pixels->unblock();
    QElapsedTimer timer;timer.start();
    const auto finished=[&]{return host ? host->magnifier_counters().in_flight==0 : weak_source.expired();};
    while(!finished() && timer.elapsed()<2000){QApplication::processEvents();QThread::msleep(1);}
    QApplication::processEvents();
    HDRSHOT_CHECK(finished());
    HDRSHOT_CHECK(hidden);
    HDRSHOT_CHECK(!host || (!host->magnifier_preview().visible && host->magnifier_counters().delivered==0));
    HDRSHOT_CHECK(presenter->frames==frames);
    std::lock_guard lock(pixels->mutex);HDRSHOT_CHECK(pixels->regions.size()==1);
  }
}

void session_target_lock_and_stale_finish_are_shared() {
  CaptureInteractionSession session;
  HDRSHOT_CHECK(session.begin(SessionId{1}));
  HDRSHOT_CHECK(!session.begin(SessionId{2}));
  HDRSHOT_CHECK(session.ready(PresentReceipt{SessionId{1}, OperationId{1}, FrameId{1}, 7, 1, 0}));
  HDRSHOT_CHECK(session.allows(SessionId{1}, DisplayId{7}));
  HDRSHOT_CHECK(session.allows(SessionId{1}, DisplayId{8}));
  HDRSHOT_CHECK(session.initial_gesture({1}, {7}, true));
  HDRSHOT_CHECK(!session.allows({1}, {8}));
  HDRSHOT_CHECK(!session.initial_gesture({1}, {8}, true));
  HDRSHOT_CHECK(!session.initial_gesture({2}, {7}, false));
  HDRSHOT_CHECK(session.initial_gesture({1}, {7}, false));
  HDRSHOT_CHECK(session.allows({1}, {8}));
  HDRSHOT_CHECK(session.lock(SessionId{1}, DisplayId{8}));
  HDRSHOT_CHECK(!session.allows(SessionId{1}, DisplayId{7}));
  HDRSHOT_CHECK(!session.lock(SessionId{1}, DisplayId{7}));
  HDRSHOT_CHECK(session.finish(SessionId{1}));
  HDRSHOT_CHECK(session.begin(SessionId{2}));
  HDRSHOT_CHECK(!session.finish(SessionId{1}));
  HDRSHOT_CHECK(!session.ready(PresentReceipt{SessionId{1}, OperationId{1}, FrameId{1}, 7, 1, 0}));
  HDRSHOT_CHECK(session.active());
}

void shared_host_snapshot_dialog_cancel_and_acceptance() {
  hdrshot::test::TestInputPlatformAdapter input;
  auto native = std::make_unique<Window>();
  auto* window = native.get();
  QtOverlayHost host(std::move(native), DisplayId{7}, SelectionSnapshot{1, {0, 0, 500, 300}}, input);
  host.resize(500, 300);
  host.prepare_hidden_native_surface();
  HDRSHOT_CHECK(window->prepares == 1);
  auto frozen = std::make_shared<FrozenDesktop>();
  frozen->frame_id = FrameId{3};
  frozen->display_generation = 9;
  CanonicalFrameSegment segment;
  segment.display_id = DisplayId{7};
  segment.size_px = {500, 300};
  segment.point_pixel_scale = 1;
  frozen->canonical_segments.push_back(segment);
  auto presenter = std::make_shared<Presenter>();
  int finishes = 0, exports = 0;
  host.set_finished([&] { ++finishes; });
  bool accept = false;
  QtOverlayHost::ExportCompleted publish;
  host.set_export_requested([&](UiCommand command, ExportSnapshot snapshot, auto done, QWidget *source) {
    HDRSHOT_CHECK(source == &host);
    ++exports;
    HDRSHOT_CHECK(command == UiCommand::save_as);
    HDRSHOT_CHECK(snapshot.frozen_desktop == frozen);
    HDRSHOT_CHECK(snapshot.target_display_id == DisplayId{7});
    HDRSHOT_CHECK(snapshot.selection.desktop_rect == (PixelRect{0, 0, 500, 300}));
    if (!accept) {
      host.set_system_dialog_active(true);
      host.set_system_dialog_active(false, true);
      ExportReceipt receipt;
      receipt.destination = UserCancelled{};
      done(Result<ExportReceipt, Error>::success(receipt));
    } else publish = std::move(done);
    return accept;
  }, SettingsSnapshot{});
  host.activate_capture(CaptureReadyPayload{frozen,
      PresentReceipt{SessionId{1}, OperationId{1}, FrameId{3}, 9, 1, 0}},
      presenter, std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();
  auto* button = host.findChild<QToolButton*>("actionSaveAs");
  HDRSHOT_CHECK(button != nullptr);
  button->click();
  HDRSHOT_CHECK(exports == 1 && finishes == 0 && host.isVisible());
  HDRSHOT_CHECK(window->dialogs == 2 && window->fronts == 1);
  HDRSHOT_CHECK(window->text_requests == 0 && window->analyzer_handoffs.empty());
  accept = true;
  button->click();
  HDRSHOT_CHECK(exports == 2 && finishes == 1 && !host.isVisible());
  HDRSHOT_CHECK(window->visible_at_finish && window->analyzer_handoffs == std::vector<bool>{false});
  ExportReceipt receipt;
  receipt.destination = FileReceipt{};
  publish(Result<ExportReceipt, Error>::success(receipt));
  HDRSHOT_CHECK(finishes == 1 && window->analyzer_handoffs.size() == 1);
}

void permission_error_uses_injected_guidance() {
  const Error error{ErrorCode::permission_denied, "test", Retryability::after_user_action, {}};
  HDRSHOT_CHECK(capture_error_message(error, QStringLiteral("platform permission instructions")) ==
      QStringLiteral("platform permission instructions"));
}

void first_capture_uses_current_format_snapshot() {
  hdrshot::test::TestInputPlatformAdapter input;
  SettingsSnapshot settings;
  for (const auto format : {SaveFormat::png_display_p3_dual_range,
                           SaveFormat::ultra_hdr_jpeg,
                           SaveFormat::png_display_p3_dual_range}) {
    settings.save_format = format;
    QtOverlayHost host(std::make_unique<Window>(), DisplayId{7},
        SelectionSnapshot{1, {0, 0, 500, 300}}, input);
    host.resize(500, 300);
    auto frozen = std::make_shared<FrozenDesktop>();
    frozen->frame_id = FrameId{3};
    frozen->display_generation = 9;
    CanonicalFrameSegment segment;
    segment.display_id = DisplayId{7};
    segment.size_px = {500, 300};
    segment.point_pixel_scale = 1;
    frozen->canonical_segments.push_back(segment);
    int exports = 0;
    host.set_export_requested([&](UiCommand command, ExportSnapshot snapshot, auto, QWidget *) {
      ++exports;
      HDRSHOT_CHECK(command == UiCommand::copy_and_close);
      HDRSHOT_CHECK(snapshot.save_format == format);
      return true;
    }, settings);
    // Later settings changes cannot mutate an already-created capture snapshot.
    settings.save_format = format == SaveFormat::ultra_hdr_jpeg
        ? SaveFormat::png_display_p3_dual_range : SaveFormat::ultra_hdr_jpeg;
    host.activate_capture(CaptureReadyPayload{frozen,
        PresentReceipt{SessionId{1}, OperationId{1}, FrameId{3}, 9, 1, 0}},
        std::make_shared<Presenter>(), std::make_shared<std::atomic<std::uint64_t>>(2));
    auto* copy = host.findChild<QToolButton*>("actionCopy");
    HDRSHOT_CHECK(copy != nullptr);
    copy->click();
    HDRSHOT_CHECK(exports == 1);
  }
}

void locked_non_target_host_still_allows_escape() {
  hdrshot::test::TestInputPlatformAdapter input;
  QtOverlayHost host(std::make_unique<Window>(), DisplayId{7},
      SelectionSnapshot{1, {0, 0, 500, 300}}, input);
  int finishes = 0;
  host.set_finished([&] { ++finishes; });
  host.set_interaction_locked(true);
  QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(&host, &escape);
  HDRSHOT_CHECK(finishes == 1);
}

void candidate_uses_native_presenter_and_commits_target_only_on_release() {
  hdrshot::test::TestInputPlatformAdapter input;
  QtOverlayHost host(std::make_unique<Window>(), {7}, {1, {}}, input);
  host.resize(500, 300);
  auto frozen = std::make_shared<FrozenDesktop>();
  frozen->frame_id = {3}; frozen->display_generation = 9;
  CanonicalFrameSegment segment;
  segment.display_id = {7}; segment.size_px = {500, 300}; segment.point_pixel_scale = 1;
  frozen->canonical_segments.push_back(segment);
  auto windows = std::make_shared<const WindowSnapshot>(WindowSnapshot{{1}, {1}, 9,
      {{10, {7}, {50, 50, 300, 150}, 0}}});
  auto presenter = std::make_shared<Presenter>();
  int locks = 0;
  host.set_selection_established([&](DisplayId id) { HDRSHOT_CHECK(id == DisplayId{7}); ++locks; });
  host.activate_capture({frozen, {{1}, {1}, {3}, 9, 1, 0}, windows},
      presenter, std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();
  auto* editor = dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
  HDRSHOT_CHECK(editor != nullptr);
  HDRSHOT_CHECK(editor->cursor().shape() == Qt::CrossCursor);
  editor->refresh_window_candidate({100, 100});
  HDRSHOT_CHECK(locks == 0 && presenter->last->model.selection.desktop_rect.empty());
  HDRSHOT_CHECK(preview_selection_rect(presenter->last->model) == (PixelRect{50, 50, 300, 150}));
  HDRSHOT_CHECK(presenter->last->model.frozen_desktop == frozen);
  const auto revision = presenter->last->model.initial_highlight.revision;
  QMouseEvent down(QEvent::MouseButtonPress, {100, 100}, {100, 100}, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(editor, &down);
  HDRSHOT_CHECK(locks == 0);
  QMouseEvent up(QEvent::MouseButtonRelease, {100, 100}, {100, 100}, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
  QApplication::sendEvent(editor, &up);
  HDRSHOT_CHECK(locks == 1);
  HDRSHOT_CHECK(presenter->last->model.selection.desktop_rect == (PixelRect{50, 50, 300, 150}));
  HDRSHOT_CHECK(presenter->last->model.initial_highlight.rect.empty());
  HDRSHOT_CHECK(presenter->last->model.initial_highlight.revision > revision);
}

// Real editor widgets, a shared freeze and unbounded input from the
// grabbing window. No dependence on the machine's current desktop topology.
struct DesktopFixture {
  enum class History { single, shifted, shifted_pair, corner, bridge };
  hdrshot::test::TestInputPlatformAdapter input;
  std::shared_ptr<OverlayInputRecovery> recovery=std::make_shared<OverlayInputRecovery>();
  QtOverlayHost left{std::make_unique<Window>(),{7},{1,{}},input,recovery};
  QtOverlayHost right{std::make_unique<Window>(),{8},{1,{}},input,recovery};
  std::unique_ptr<QtOverlayHost> third;
  std::shared_ptr<Presenter> views[3];
  OverlayEditorWidget* editors[3]{};
  std::shared_ptr<FrozenDesktop> frame=std::make_shared<FrozenDesktop>();
  std::optional<ExportSnapshot> exported;
  explicit DesktopFixture(bool windows=false,bool clean=false,History seed=History::single,
                          ExportTaskExecutorPort* background=nullptr,
                          std::shared_ptr<TextRasterizerPort> text={},QSize extent={500,300}) {
    frame->frame_id={30};
    frame->display_generation=9;
    std::vector<QtOverlayHost*> hosts{&left,&right};
    if (seed==History::bridge) {
      third=std::make_unique<QtOverlayHost>(std::make_unique<Window>(),DisplayId{9},SelectionSnapshot{1,{}},input,recovery);
      hosts.push_back(third.get());
    }
    for (std::size_t i=0;i<hosts.size();++i) {
      CanonicalFrameSegment s;
      s.display_id={std::uint64_t(7+i)};
      s.point_pixel_scale=windows ? (i ? 1.25 : 1.5) : (i ? 2. : 1.);
      const double left_edge=windows ? -extent.width()*s.point_pixel_scale : -double(extent.width());
      s.desktop_frame_points={i ? 0. : left_edge,0,double(extent.width()),double(extent.height())};
      s.desktop_origin_in_pixels=windows;
      s.display_identity=i?"right":"left";
      if (seed==History::bridge && i==1) s.desktop_frame_points.y=50;
      if (i==2) {
        s.desktop_frame_points.x=500;
        s.display_identity="third";
      }
      s.size_px={int(extent.width()*s.point_pixel_scale),int(extent.height()*s.point_pixel_scale)};
      if (clean || seed==History::shifted_pair) {
        if (seed==History::shifted_pair)
          s.encoding={ColorPrimaries::display_p3,TransferFunction::linear,AlphaMode::opaque,0};
        else s.encoding.transfer=TransferFunction::linear;
        s.pixel_format=PixelFormat::rgba32_float;
        s.rgba_float.resize(std::size_t(s.size_px.width)*std::size_t(s.size_px.height)*4,1.f);
      }
      frame->canonical_segments.push_back(s);
    }
    auto layout=DesktopLayout::from(*frame);
    HDRSHOT_CHECK(bool(layout));
    auto prior=seed==History::single ? layout.value().select({-300,20},{-180,100})
               : seed==History::bridge ? layout.value().select({-180,20},{650,180})
                                       : layout.value().select({-200,15},{200,280});
    HDRSHOT_CHECK(bool(prior));
    auto record=SelectionHistoryRegion::capture(layout.value(),prior.value());
    HDRSHOT_CHECK(bool(record));
    SelectionHistory::Regions records{*record};
    if (seed==History::shifted_pair) {
      const auto other=layout.value().select({-300,20},{-180,100}).value();
      records.push_back(SelectionHistoryRegion::capture(layout.value(),other).value());
    }
    if (seed==History::shifted || seed==History::shifted_pair)
      frame->canonical_segments[1].desktop_frame_points.y=50;
    if (seed==History::corner) frame->canonical_segments[1].desktop_frame_points.y=265;
    auto history=std::make_shared<SelectionHistory>(std::move(records));
    auto navigation=std::make_shared<SelectionHistoryNavigation>(history);
    auto sequence=std::make_shared<std::atomic<std::uint64_t>>(2);
    auto windows_snapshot=std::make_shared<const WindowSnapshot>(
        WindowSnapshot{{1},{1},9,{{1,{7},{50,40,300,140},0}}});
    for (std::size_t i=0;i<hosts.size();++i) {
      auto& host=*hosts[i];
      views[i]=std::make_shared<Presenter>();
      host.resize(extent);
      if (text) host.set_text_rasterizer(text, "fixture");
      host.set_history_navigation(navigation);
      if (background) {
        host.set_background_clean_composition(*background,std::make_shared<CpuCleanComposition>());
        host.set_annotation_preview_optimization(true);
      } else if (clean) host.set_clean_composition(std::make_shared<CpuCleanComposition>());
      host.set_export_requested([this](UiCommand,ExportSnapshot snap,auto,QWidget*){
        exported=std::move(snap);
        return false;
      },{});
      host.activate_capture({frame,{{1},{1},{30},9,1,0},windows_snapshot},views[i],sequence);
      editors[i]=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
      HDRSHOT_CHECK(editors[i]);
    }
    HDRSHOT_CHECK(DesktopOverlaySession::attach(hosts));
    QApplication::processEvents();
  }

  void key(int screen,int code,Qt::KeyboardModifiers mods=Qt::NoModifier) {
    QKeyEvent e(QEvent::KeyPress,code,mods);
    QApplication::sendEvent(editors[screen],&e);
  }
  void pointer(int screen,QEvent::Type type,QPointF at) {
    QMouseEvent event(type,at,at,type==QEvent::MouseMove?Qt::NoButton:Qt::LeftButton,
                      type==QEvent::MouseButtonRelease?Qt::NoButton:Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(editors[screen],&event);
  }
  void drag(int screen,QPointF from,QPointF to) {
    pointer(screen,QEvent::MouseButtonPress,from);
    pointer(screen,QEvent::MouseMove,to);
    pointer(screen,QEvent::MouseButtonRelease,to);
  }
};
void desktop_attachment_is_atomic_and_diagnosed() {
  for (bool overlap : {true,false}) {
    QTemporaryDir directory;
    HDRSHOT_CHECK(directory.isValid());
    QtSessionDiagnosticsPort log(directory.path().toStdString());
    HDRSHOT_CHECK(log.start("fixture","offscreen").has_value());
    log.set_detailed_logging(!overlap);
    test::TestInputPlatformAdapter input;
    QtOverlayHost left{std::make_unique<Window>(),{7},{1,{}},input};
    QtOverlayHost right{std::make_unique<Window>(),{8},{1,{}},input};
    auto frame=std::make_shared<FrozenDesktop>();
    frame->frame_id={11};
    frame->display_generation=12;
    const auto sequence=std::make_shared<std::atomic<std::uint64_t>>(2);
    for (int i=0;i<2;++i) {
      CanonicalFrameSegment s;
      s.display_id={std::uint64_t(7+i)};
      s.size_px={500,300};
      s.point_pixel_scale=1;
      s.desktop_frame_points={i==0 ? 0. : (overlap ? 499. : 500.),0,500,300};
      s.display_identity="not_for_diagnostics";
      frame->canonical_segments.push_back(s);
    }
    const PresentReceipt ready{{4},{1},{11},12,1,0};
    auto windows=std::make_shared<WindowSnapshot>();
    for (auto* host : {&left,&right}) {
      host->resize(500,300);
      host->activate_capture({frame,ready,windows},std::make_shared<Presenter>(),sequence);
    }
    HDRSHOT_CHECK(!DesktopOverlaySession::attach({&left,overlap ? &right : &left},&log,
                                                  ready.session_id,ready.operation_id));
    QFile file(QString::fromStdString(log.exact_path()));
    HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
    const auto lines=file.readAll();
    HDRSHOT_CHECK(!lines.contains("not_for_diagnostics"));
    if (overlap) {
      HDRSHOT_CHECK(lines.contains("overlay.desktop_attach failure"));
      HDRSHOT_CHECK(lines.contains("reason=ambiguous_display_overlap"));
    } else {
      HDRSHOT_CHECK(lines.contains("reason=display_host_mismatch"));
      HDRSHOT_CHECK(lines.contains("overlay.desktop_fallback single_display"));
    }
    int locks=0;
    std::optional<ExportSnapshot> exported;
    left.set_selection_established([&](DisplayId id) {
      HDRSHOT_CHECK(id==DisplayId{7});
      ++locks;
      right.set_interaction_locked(true);
    });
    left.set_export_requested([&](UiCommand,ExportSnapshot snap,auto,QWidget*) {
      exported=std::move(snap);
      return false;
    },{});
    auto* editor=left.findChild<QWidget*>("overlayEditor");
    HDRSHOT_CHECK(editor);
    QMouseEvent press(QEvent::MouseButtonPress,{80,60},{80,60},Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease,{590,240},{590,240},Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(editor,&press);
    QApplication::sendEvent(editor,&release);
    QKeyEvent enter(QEvent::KeyPress,Qt::Key_Return,Qt::NoModifier);
    QApplication::sendEvent(editor,&enter);
    HDRSHOT_CHECK(locks==1 && exported && !exported->selection_plan && !left.current_desktop_plan());
    HDRSHOT_CHECK(exported->target_display_id==DisplayId{7});
    HDRSHOT_CHECK(exported->selection.desktop_rect==(PixelRect{80,60,420,180}));
  }
}

void cross_screen_history_and_export() {
  DesktopFixture f;
  f.pointer(0,QEvent::MouseButtonPress,{400,30});
  f.pointer(0,QEvent::MouseMove,{600,230});
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(!f.left.current_desktop_plan());
  HDRSHOT_CHECK(preview_selection_rect(f.views[0]->last->model)==(PixelRect{400,30,100,200}));
  HDRSHOT_CHECK(preview_selection_rect(f.views[1]->last->model)==(PixelRect{0,60,200,400}));
  f.pointer(0,QEvent::MouseButtonRelease,{600,230});
  const auto plan=f.left.current_desktop_plan();
  HDRSHOT_CHECK(plan && plan==f.right.current_desktop_plan());
  HDRSHOT_CHECK(plan->size_px==(PixelSize{400,400}) && plan->pieces.size()==2);
  HDRSHOT_CHECK(f.right.findChild<QToolButton*>("actionCopy")->isVisible());
  HDRSHOT_CHECK(!f.left.findChild<QToolButton*>("actionCopy")->isVisible());
  f.key(0,Qt::Key_1);
  f.drag(1,{65,90},{-45,160});
  const auto drawn=f.editors[1]->annotations();
  HDRSHOT_CHECK(drawn.objects.size()==1);
  HDRSHOT_CHECK(drawn.objects[0].bounds==(PixelRect{110,120,220,140}));
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(f.left.current_desktop_plan()->pieces.size()==1);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
  HDRSHOT_CHECK(f.editors[0]->annotations().undo_available);
  f.key(0,Qt::Key_R,Qt::ShiftModifier);
  HDRSHOT_CHECK(f.left.current_desktop_plan()->size_px==plan->size_px);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects==drawn.objects);
  f.left.findChild<QToolButton*>("actionCopy")->click();
  HDRSHOT_CHECK(f.exported && f.exported->selection_plan);
  HDRSHOT_CHECK(f.exported->selection.desktop_rect==plan->canvas());
  HDRSHOT_CHECK(f.exported->annotations.objects==drawn.objects);
  HDRSHOT_CHECK(f.exported->annotation_render_plan->ordered_layers.size()==1);
  HDRSHOT_CHECK(!f.exported->clean_content);
}

void desktop_release_without_move_and_edge_adjustment() {
  DesktopFixture f;
  f.pointer(1,QEvent::MouseButtonPress,{90,225});
  f.pointer(1,QEvent::MouseButtonRelease,{-90,25});
  auto plan=f.left.current_desktop_plan();
  HDRSHOT_CHECK(plan && plan->size_px==(PixelSize{360,400}));
  f.drag(0,{410,100},{390,100});
  plan=f.right.current_desktop_plan();
  HDRSHOT_CHECK(plan && plan->size_px==(PixelSize{400,400}));
  HDRSHOT_CHECK(plan->bounds.x==-110);
  HDRSHOT_CHECK(plan->pieces[0].source_px.width==110);
  DesktopFixture g;
  g.drag(1,{10,40},{490,210});
  g.drag(1,{484,125},{499,125});
  const auto clipped=g.right.current_desktop_plan();
  HDRSHOT_CHECK(clipped && clipped->bounds==LogicalRect({10,40,490,170}));
  HDRSHOT_CHECK(clipped->size_px==(PixelSize{980,340}));
  DesktopFixture h;
  h.drag(0,{300,40},{450,210});
  h.drag(0,{450,125},{550,125});
  const auto grown=h.left.current_desktop_plan();
  HDRSHOT_CHECK(grown && grown->pieces.size()==2 && grown->size_px==(PixelSize{500,340}));
  HDRSHOT_CHECK(grown->find({8})->source_px==(PixelRect{0,80,100,340}));
}

void desktop_resize_offset_history() {
  DesktopFixture f(false,false,DesktopFixture::History::shifted);
  f.key(0,Qt::Key_R);
  const auto check_mask=[&](int left_width) {
    const auto plan=f.left.current_desktop_plan();
    HDRSHOT_CHECK(plan && plan->pieces.size()==2);
    HDRSHOT_CHECK(plan->size_px==(PixelSize{2*left_width+400,630}));
    HDRSHOT_CHECK(plan->find({7})->source_px==(PixelRect{500-left_width,15,left_width,265}));
    HDRSHOT_CHECK(plan->find({8})->source_px==(PixelRect{0,30,400,530}));
    HDRSHOT_CHECK(plan->find({7})->destination_px==(PixelRect{0,0,2*left_width,530}));
    HDRSHOT_CHECK(plan->find({8})->destination_px==(PixelRect{2*left_width,100,400,530}));
  };
  check_mask(200);
  f.pointer(0,QEvent::MouseButtonPress,{300,100});
  f.pointer(0,QEvent::MouseButtonRelease,{301,100});
  check_mask(199);
  f.pointer(0,QEvent::MouseButtonPress,{301,100});
  f.pointer(0,QEvent::MouseMove,{325,100});
  check_mask(175);
  f.pointer(0,QEvent::MouseButtonRelease,{301,100});
  check_mask(199);
  f.drag(0,{301,100},{291,100});
  check_mask(209);
  f.left.findChild<QToolButton*>("actionCopy")->click();
  HDRSHOT_CHECK(f.exported && f.exported->selection_plan);
  HDRSHOT_CHECK(f.exported->selection_plan->pieces==f.left.current_desktop_plan()->pieces);
}

void desktop_history_top_edge_across_gestures(bool revisit) {
  for (bool windows : {true,false}) {
    DesktopFixture f(windows,false,revisit ? DesktopFixture::History::shifted_pair
                                           : DesktopFixture::History::shifted);
    const double dpr=windows ? 1.5 : 1.;
    const auto left=[&](double x,double y){return QPointF{500+x/dpr,y/dpr};};
    f.drag(0,left(-150,90),left(150,240));
    const auto manual=f.left.current_desktop_plan();
    HDRSHOT_CHECK(manual && manual->pieces.size()==2);
    f.key(0,Qt::Key_R);
    const auto original=f.left.current_desktop_plan();
    HDRSHOT_CHECK(original && original->bounds==(LogicalRect{-200,15,400,315}));
    const int right_scale=windows ? 1 : 2;
    const PixelRect right_source{0,15*right_scale,200*right_scale,265*right_scale};
    HDRSHOT_CHECK(original->find({8}) && original->find({8})->source_px==right_source);
    // Stop exactly on the masked edge, or move past it before changing history.
    const double top=revisit ? 90. : 65.;
    f.drag(0,left(-90,15),left(-90,top));
    const auto narrowed=f.left.current_desktop_plan();
    HDRSHOT_CHECK(narrowed && narrowed->bounds==(LogicalRect{-200,top,400,330-top}));
    HDRSHOT_CHECK(narrowed->find({8}) && narrowed->find({8})->bounds.y==top);
    if (revisit) {
      f.key(1,Qt::Key_R);
      HDRSHOT_CHECK(f.left.current_desktop_plan()->pieces.size()==1);
      f.key(0,Qt::Key_R,Qt::ShiftModifier);
      const auto back=f.left.current_desktop_plan();
      HDRSHOT_CHECK(back && back->revision>narrowed->revision && back->bounds==narrowed->bounds);
      HDRSHOT_CHECK(back->pieces==narrowed->pieces);
    }
    // A second press must not make the excluded top strip on the right exportable.
    f.drag(0,left(-90,top),left(-90,15));
    const auto expanded=f.left.current_desktop_plan();
    HDRSHOT_CHECK(expanded && expanded->bounds==original->bounds);
    f.key(0,Qt::Key_Return);
    HDRSHOT_CHECK(f.exported && f.exported->selection_plan && f.exported->selection_plan->find({8}));
    HDRSHOT_CHECK(f.exported->selection_plan->find({8})->source_px==right_source);
    HDRSHOT_CHECK(f.exported->selection_plan->pieces==original->pieces);
    HDRSHOT_CHECK(expanded->pieces==original->pieces);
    HDRSHOT_CHECK(preview_selection_rect(f.views[1]->last->model)==right_source);
    if (revisit) {
      // Both displays contain white. At desktop y=64 the right side must
      // still be background, and at y=65 it must start sampling the source.
      const auto composite=DesktopComposite::open(*f.exported);
      HDRSHOT_CHECK(composite.has_value());
      const auto band=composite.value().band(50*right_scale-1);
      HDRSHOT_CHECK(band && band.value().size_px.height>=2);
      const auto& pixels=band.value().rgba_float;
      const auto stride=std::size_t(band.value().size_px.width)*4;
      const auto seam=std::size_t(200*right_scale)*4;
      HDRSHOT_CHECK(pixels[seam-4]==1.F && pixels[seam]==0.F && pixels[seam+stride]==1.F);
    }
    f.key(0,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(f.left.current_desktop_plan()->pieces==manual->pieces);
    f.drag(0,left(-90,90),left(-90,15));
    const auto fresh=DesktopLayout::from(*f.frame).value().select({-150,15},{150,240}).value();
    HDRSHOT_CHECK(f.left.current_desktop_plan()->pieces==fresh.pieces);
    HDRSHOT_CHECK(f.left.current_desktop_plan()->find({8})->source_px.y==0);
  }
}

void desktop_history_restores_removed_piece() {
  DesktopFixture f(false,false,DesktopFixture::History::shifted);
  f.key(0,Qt::Key_R);
  const auto original=f.left.current_desktop_plan();
  HDRSHOT_CHECK(original && original->pieces.size()==2);
  f.drag(0,{300,150},{530,150});
  const auto right=f.right.current_desktop_plan();
  HDRSHOT_CHECK(right && right->pieces.size()==1 && right->bounds.x==30 && right->find({8}));
  f.drag(1,{30,100},{-200,100});
  HDRSHOT_CHECK(f.left.current_desktop_plan()->pieces==original->pieces);
  f.drag(0,{300,150},{280,150});
  const auto extended=f.left.current_desktop_plan();
  HDRSHOT_CHECK(extended && extended->find({7}) && extended->find({8}));
  HDRSHOT_CHECK(extended->find({7})->source_px==(PixelRect{280,15,220,265}));
  HDRSHOT_CHECK(extended->find({8})->source_px==original->find({8})->source_px);
}

void restored_mask_does_not_accept_invisible_strokes() {
  for (bool windows : {false,true}) for (auto tool : {Qt::Key_3,Qt::Key_6}) {
    DesktopFixture f(windows,true,DesktopFixture::History::shifted);
    f.drag(0,{140,4},{710,294});
    f.key(1,Qt::Key_R);
    f.key(1,tool);
    QApplication::processEvents();
    const auto plan=f.left.current_desktop_plan();
    HDRSHOT_CHECK(plan && plan->find({8}) && plan->find({8})->source_px.y>8);
    f.drag(1,{70,3},{120,6});
    QApplication::processEvents();
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.empty());
    HDRSHOT_CHECK(!f.editors[1]->annotations().undo_available);
    f.key(1,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(f.left.current_desktop_plan()!=plan);
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.empty());
    f.key(1,Qt::Key_R);
    f.key(1,tool);
    f.drag(1,{70,40},{120,43});
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==1);
    HDRSHOT_CHECK(f.editors[1]->annotations().undo_available);
  }
}
void ungrab_on_host_cancels_the_active_editor() {
  for (bool cross : {false,true}) for (auto tool : {Qt::Key_1,Qt::Key_6})
  for (bool late : {false,true}) {
    DesktopFixture f(true);
    f.drag(0,{150,20},cross ? QPointF{780,240} : QPointF{480,240});
    f.key(0,tool);
    f.pointer(0,QEvent::MouseButtonPress,{220,70});
    f.pointer(0,QEvent::MouseMove,{410,170});
    QApplication::processEvents();
    const auto original=f.left.current_desktop_plan();
    QEvent event(QEvent::UngrabMouse);
    QApplication::sendEvent(&f.left,&event);
    if (late) f.pointer(0,QEvent::MouseButtonRelease,{410,170});
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
    f.key(1,Qt::Key_R);
    HDRSHOT_CHECK(f.left.current_desktop_plan()!=original);
  }
}
void desktop_disconnected_history_keeps_current_selection() {
  DesktopFixture f(false,false,DesktopFixture::History::corner);
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(!f.left.current_desktop_plan());
  f.drag(0,{200,20},{400,240});
  f.key(0,Qt::Key_1);
  f.drag(0,{230,80},{320,150});
  const auto original=f.left.current_desktop_plan();
  const auto drawn=f.editors[0]->annotations();
  HDRSHOT_CHECK(original && drawn.objects.size()==1);
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(f.left.current_desktop_plan()==original);
  f.key(0,Qt::Key_R,Qt::ShiftModifier);
  HDRSHOT_CHECK(f.left.current_desktop_plan()==original && f.editors[0]->annotations().objects==drawn.objects);
}

void desktop_resize_restores_hidden_annotations() {
  DesktopFixture f(false,false,DesktopFixture::History::shifted);
  f.drag(0,{45,5},{490,299});
  f.key(0,Qt::Key_1);
  f.drag(0,{128,75},{212,155});   // Revealed by expanding left.
  f.drag(0,{371,245},{424,291});  // Crosses the masked strip below the left piece.
  f.key(0,Qt::Key_A);
  const auto drawn=f.editors[0]->annotations();
  HDRSHOT_CHECK(drawn.objects.size()==2);
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
  f.pointer(0,QEvent::MouseButtonPress,{300,105});
  f.pointer(0,QEvent::MouseMove,{100,105});
  const auto& visible=f.editors[0]->annotations().objects;
  HDRSHOT_CHECK(visible.size()==1 && visible[0].id==drawn.objects[0].id);
  f.pointer(0,QEvent::MouseButtonRelease,{300,105});
  HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds.x==-200);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
  f.drag(0,{300,105},{301,105});
  HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds.x==-199);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
  f.key(0,Qt::Key_Return);
  HDRSHOT_CHECK(f.exported && f.exported->annotations.objects.empty());
  HDRSHOT_CHECK(f.exported->annotation_render_plan->ordered_layers.empty());
  f.key(0,Qt::Key_R,Qt::ShiftModifier);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects==drawn.objects);
}

void desktop_resize_distinguishes_history_from_manual() {
  DesktopFixture f(false,false,DesktopFixture::History::bridge);
  f.drag(0,{320,20},{1150,180});
  const auto manual=f.left.current_desktop_plan();
  HDRSHOT_CHECK(manual && manual->pieces.size()==3);
  f.key(0,Qt::Key_R);
  f.key(0,Qt::Key_R);
  f.key(0,Qt::Key_R,Qt::ShiftModifier);  // Back to a historical selection.
  const auto restored=f.left.current_desktop_plan();
  HDRSHOT_CHECK(restored && restored->pieces==manual->pieces && restored->revision>manual->revision);
  f.drag(0,{370,180},{370,45});
  // Taking focus on the other display can republish an identical plan.
  HDRSHOT_CHECK(*f.left.current_desktop_plan()==*restored);
  f.key(0,Qt::Key_R,Qt::ShiftModifier);  // Back to the original manual selection.
  f.drag(0,{370,180},{370,45});
  const auto adjusted=f.left.current_desktop_plan();
  const auto fresh=DesktopLayout::from(*f.frame).value().select({-180,20},{650,45}).value();
  HDRSHOT_CHECK(adjusted && adjusted->pieces.size()==2 && adjusted->pieces==fresh.pieces);
}

void desktop_rotation_band_outside_selection() {
  for (bool spanning : {false,true}) {
    DesktopFixture f;
    if (spanning) f.drag(0,{400,10},{920,282});
    else f.drag(1,{50,10},{420,282});
    f.key(1,Qt::Key_1);
    f.drag(1,{160,80},{400,150});
    f.key(1,Qt::Key_A);
    auto* editor=f.editors[1];
    HDRSHOT_CHECK(editor->annotations().objects.size()==1);
    f.pointer(1,QEvent::MouseMove,{475,115});
    HDRSHOT_CHECK(editor->cursor().shape()!=Qt::BitmapCursor);
    f.pointer(1,QEvent::MouseMove,{430,115});
    HDRSHOT_CHECK(editor->cursor().shape()==Qt::BitmapCursor);
    f.drag(1,{430,115},{410,135});
    const auto angle=editor->annotations().objects.front().transform.rotation_radians;
    HDRSHOT_CHECK(angle>0.15 && angle<0.16);
  }
}

void desktop_passive_annotation_handles() {
  const auto handle_drawn=[](QWidget* editor,QPoint point) {
    QImage image(editor->size(),QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    editor->render(&image,QPoint(),QRegion(),QWidget::DrawWindowBackground);
    int light=0;
    for (int y=point.y()-4;y<=point.y()+4;++y) for (int x=point.x()-4;x<=point.x()+4;++x) {
      const auto p=image.pixelColor(x,y);
      if (p.alpha()>220 && p.red()>220 && p.green()>225 && p.blue()>230) ++light;
    }
    return light>6;
  };
  for (bool windows : {false,true}) {
    DesktopFixture f(windows);
    f.drag(0,{200,20},{750,220});
    f.key(1,Qt::Key_4);
    const QPoint start{120,120}, end=windows ? QPoint{-120,120} : QPoint{-100,100};
    const QPoint on_left{400,100};
    f.drag(1,start,end);
    f.key(1,Qt::Key_A);
    const auto& drawn=f.editors[1]->annotations();
    HDRSHOT_CHECK(drawn.objects.size()==1 && drawn.selected_object_id==drawn.objects[0].id);
    const auto id=drawn.objects[0].id;
    const auto original=drawn.objects[0];
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
    HDRSHOT_CHECK(handle_drawn(f.editors[1],start));
    HDRSHOT_CHECK(handle_drawn(f.editors[0],on_left));
    HDRSHOT_CHECK(!f.left.findChild<QToolButton*>("deleteSelectedAnnotation")->isVisible());
    f.pointer(0,QEvent::MouseMove,on_left);
    HDRSHOT_CHECK(f.editors[0]->cursor().shape()==Qt::CrossCursor);
    // A pending transform must update the far end before the mouse is up.
    f.pointer(1,QEvent::MouseButtonPress,start);
    f.pointer(1,QEvent::MouseMove,{-48,180});
    HDRSHOT_CHECK(handle_drawn(f.editors[0],windows ? QPoint{460,150} : QPoint{452,180}));
    f.pointer(1,QEvent::MouseMove,{170,180});
    HDRSHOT_CHECK(handle_drawn(f.editors[0],on_left));
    HDRSHOT_CHECK(!handle_drawn(f.editors[0],windows ? QPoint{460,150} : QPoint{452,180}));
    f.pointer(1,QEvent::MouseButtonRelease,{170,180});
    f.drag(0,on_left,{360,140});
    const auto& edited=f.editors[0]->annotations();
    HDRSHOT_CHECK(edited.objects.size()==1 && edited.objects[0].id==id);
    HDRSHOT_CHECK(edited.objects[0].arrow_geometry->end!=original.arrow_geometry->end);
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.empty());
    HDRSHOT_CHECK(handle_drawn(f.editors[1],{170,180}));
    HDRSHOT_CHECK(!f.right.findChild<QToolButton*>("actionCopy")->isVisible());
    f.key(1,Qt::Key_R);
    HDRSHOT_CHECK(!handle_drawn(f.editors[1],{170,180}));
    f.key(1,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(handle_drawn(f.editors[1],{170,180}));
    f.key(0,Qt::Key_Return);
    HDRSHOT_CHECK(f.exported && f.exported->annotations.objects.size()==1 &&
                  f.exported->annotations.objects[0].id==id);
  }
}

#include "desktop_annotation_gestures_031.inc"

void desktop_passive_rotation_and_occlusion() {
  DesktopFixture f;
  f.drag(0,{185,10},{840,262});
  f.key(1,Qt::Key_1);
  f.drag(1,{130,80},{-130,180});
  f.drag(1,{-180,105},{-142,155});
  f.key(1,Qt::Key_A);
  f.drag(1,{90,110},{90,110});
  HDRSHOT_CHECK(f.editors[1]->annotations().selected_object_id==ObjectId{1});
  f.pointer(0,QEvent::MouseMove,{366,130});
  HDRSHOT_CHECK(f.editors[0]->cursor().shape()==Qt::SizeHorCursor);
  f.pointer(0,QEvent::MouseMove,{346,95});
  HDRSHOT_CHECK(f.editors[0]->cursor().shape()==Qt::BitmapCursor);
  f.pointer(0,QEvent::MouseMove,{346,130});
  HDRSHOT_CHECK(f.editors[0]->cursor().shape()!=Qt::BitmapCursor);
  f.drag(0,{346,130},{346,130});
  HDRSHOT_CHECK(f.editors[0]->annotations().selected_object_id==ObjectId{2});
}

void desktop_brush_reuse_and_hidden_undo() {
  DesktopFixture f;
  f.drag(1,{10,20},{210,220});
  f.key(1,Qt::Key_6);
  f.drag(1,{30,60},{130,100});
  HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==1);
  f.key(1,Qt::Key_R);
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty());
  f.left.findChild<QToolButton*>("actionUndo")->click();
  f.key(0,Qt::Key_R,Qt::ShiftModifier);
  HDRSHOT_CHECK(f.editors[1]->annotations().objects.empty());
  f.right.findChild<QToolButton*>("actionRedo")->click();
  HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==1);
  // A fresh stroke reaching the right edge is clipped, not hidden.
  f.key(1,Qt::Key_6);
  f.drag(1,{140,100},{240,165});
  HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==2);
}
void desktop_native_linear_preview_and_masked_double_click() {
  DesktopFixture f(false,true);
  f.drag(0,{400,30},{600,230});
  f.key(1,Qt::Key_6);
  QMouseEvent outside(QEvent::MouseMove,{350,220},{350,220},Qt::NoButton,Qt::NoButton,Qt::NoModifier);
  QApplication::sendEvent(f.editors[1],&outside);
  HDRSHOT_CHECK(f.editors[1]->cursor().shape()==Qt::ArrowCursor);
  f.drag(1,{60,100},{-80,100});
  HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==1);
  for (int i=0;i<2;++i) {
    const auto& preview=f.views[i]->last->model;
    HDRSHOT_CHECK(preview.clean_content && preview.clean_content->display_id==DisplayId{std::uint64_t(7+i)});
    HDRSHOT_CHECK(!preview.clean_content->owned.empty());
    HDRSHOT_CHECK(preview.overlay_style.selection_border_width_px==0);
  }
  f.key(1,Qt::Key_A);
  f.pointer(1,QEvent::MouseButtonDblClick,{300,260});
  HDRSHOT_CHECK(!f.exported);
  f.pointer(1,QEvent::MouseButtonDblClick,{30,80});
  HDRSHOT_CHECK(f.exported && f.exported->selection_plan && !f.exported->clean_content);
}
void desktop_shortcuts_during_pointer_gestures() {
  for (const int screen : {0,1}) {
    DesktopFixture f(true);
    f.drag(0,{200,10},{430,200});
    auto original=f.left.current_desktop_plan();
    HDRSHOT_CHECK(original && original->bounds.x==-450.);
    // Either blank space inside the selection or an unrelated monitor.
    f.pointer(screen,QEvent::MouseButtonPress,{285,85});
    f.pointer(screen,QEvent::MouseMove,{295,95});
    f.key(1-screen,Qt::Key_R);
    HDRSHOT_CHECK(f.left.current_desktop_plan()==original);
    f.pointer(screen,QEvent::MouseButtonRelease,{295,95});
    f.key(screen,Qt::Key_R);
    auto recalled=f.left.current_desktop_plan();
    HDRSHOT_CHECK(recalled && recalled->bounds.x==-300.);
    f.pointer(screen,QEvent::MouseButtonPress,{285,85});
    f.key(screen,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(f.left.current_desktop_plan()==recalled);
    QEvent ungrab(QEvent::UngrabMouse);
    QApplication::sendEvent(f.editors[screen],&ungrab);
    f.key(1-screen,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds==original->bounds);
  }
}

void desktop_toolbar_holds_current_selection() {
  enum class End { release, lost_button, lost_editor, deactivate };
  for (auto end : {End::release,End::lost_button,End::lost_editor,End::deactivate}) {
    DesktopFixture f(true,false,DesktopFixture::History::single,nullptr,{},{1280,720});
    f.left.activateWindow();
    f.left.setFocus();
    QApplication::processEvents();
    f.drag(0,{980,10},{1210,100./1.5});
    const auto original=f.left.current_desktop_plan();
    HDRSHOT_CHECK(original && original->pieces.front().source_px.x==1470);
    auto* copy=f.left.findChild<QToolButton*>("actionCopy");
    auto* rectangle=f.left.findChild<QToolButton*>("toolRectangle");
    HDRSHOT_CHECK(copy && copy->isVisible() && rectangle && !rectangle->isChecked());
    copy->setFocus(Qt::MouseFocusReason);
    const auto point=copy->mapToGlobal(copy->rect().center());
    HDRSHOT_CHECK(f.left.childAt(f.left.mapFromGlobal(point))==copy);
    auto pointer=[&](QEvent::Type type) {
      QMouseEvent mouse(type,copy->mapFromGlobal(point),f.left.mapFromGlobal(point),point,
                        type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                        type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
                        Qt::NoModifier);
      QApplication::sendEvent(copy,&mouse);
    };
    pointer(QEvent::MouseButtonPress);
    HDRSHOT_CHECK(copy->isDown());
    QKeyEvent history(QEvent::KeyPress,Qt::Key_R,Qt::NoModifier);
    QApplication::sendEvent(copy,&history);
    f.key(1,Qt::Key_1);
    QApplication::processEvents();
    HDRSHOT_CHECK(f.left.current_desktop_plan()==original && !rectangle->isChecked());
    if (end==End::deactivate) {
      QEvent interrupted(QEvent::ApplicationDeactivate);
      QApplication::sendEvent(qApp,&interrupted);
      HDRSHOT_CHECK(!copy->isDown() && f.recovery->pending());
      f.key(1,Qt::Key_R);
      pointer(QEvent::MouseButtonRelease);
      HDRSHOT_CHECK(!f.exported && f.left.current_desktop_plan()==original);
      f.pointer(1,QEvent::MouseButtonPress,{80,80});
      f.pointer(1,QEvent::MouseButtonRelease,{80,80});
      HDRSHOT_CHECK(!f.recovery->pending() && !f.recovery->swallowing());
    } else if (end!=End::release) {
      QEvent ungrab(QEvent::UngrabMouse);
      if (end==End::lost_button) QApplication::sendEvent(copy,&ungrab);
      else QApplication::sendEvent(f.editors[0],&ungrab);
      HDRSHOT_CHECK(!copy->isDown() && !f.exported);
    } else {
      pointer(QEvent::MouseButtonRelease);
      HDRSHOT_CHECK(f.exported && f.exported->selection.desktop_rect==original->pieces.front().source_px);
    }
    f.key(1,Qt::Key_R);
    HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds.x==-300.);
    if (end==End::lost_button || end==End::lost_editor) {
      // Some platforms still deliver the tail of the cancelled gesture.
      pointer(QEvent::MouseMove);
      pointer(QEvent::MouseButtonRelease);
      HDRSHOT_CHECK(!f.exported && !copy->isDown());
    }
    f.key(0,Qt::Key_R,Qt::ShiftModifier);
    HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds==original->bounds);
  }
}

void desktop_popup_release_does_not_block_history() {
  DesktopFixture f(true,false,DesktopFixture::History::single,nullptr,{},{1280,720});
  f.left.activateWindow();
  f.editors[0]->setFocus();
  QApplication::processEvents();
  f.drag(0,{980,10},{1210,100./1.5});
  f.key(0,Qt::Key_1);
  auto* sizes=f.left.findChild<QComboBox*>();
  HDRSHOT_CHECK(sizes && sizes->isVisible() && sizes->count()>1);
  const auto dispatch=[](QWidget* target,QEvent::Type type,QPoint local) {
    QMouseEvent mouse(type,local,target->mapTo(target->window(),local),target->mapToGlobal(local),
                      Qt::LeftButton,type==QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton,
                      Qt::NoModifier);
    QApplication::sendEvent(target,&mouse);
  };
  sizes->setFocus();
  dispatch(sizes,QEvent::MouseButtonPress,sizes->rect().center());
  QApplication::processEvents();
  auto* popup=QApplication::activePopupWidget();
  HDRSHOT_CHECK(popup && popup->objectName()=="annotationSizePopup");
  auto* list=popup->findChild<QListView*>();
  HDRSHOT_CHECK(list);
  // The top-level popup takes the opening release from the combo box.
  const int row=(sizes->currentIndex()+1)%sizes->count();
  const auto point=list->visualRect(list->model()->index(row,0)).center();
  dispatch(list->viewport(),QEvent::MouseButtonRelease,point);
  dispatch(list->viewport(),QEvent::MouseButtonPress,point);
  dispatch(list->viewport(),QEvent::MouseButtonRelease,point);
  QApplication::processEvents();
  HDRSHOT_CHECK(sizes->currentIndex()==row && !QApplication::activePopupWidget());
  f.left.activateWindow();
  f.editors[0]->setFocus();
  QApplication::processEvents();
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(f.left.current_desktop_plan()->bounds.x==-300.);
}

void desktop_completion_from_host_focus() {
  for (const bool save : {false,true}) {
    DesktopFixture f(true);
    f.right.activateWindow();
    f.right.setFocus();
    QApplication::processEvents();
    HDRSHOT_CHECK(QApplication::focusWidget()==&f.right);
    int attempts=0;
    f.left.set_export_requested([&](UiCommand command,ExportSnapshot snapshot,auto,QWidget*){
      ++attempts;
      HDRSHOT_CHECK(command==(save ? UiCommand::save_default : UiCommand::copy_and_close));
      f.exported=std::move(snapshot);
      return false;
    },{});
    QKeyEvent history(QEvent::KeyPress,Qt::Key_R,Qt::NoModifier);
    QApplication::sendEvent(&f.right,&history);
    HDRSHOT_CHECK(f.left.current_desktop_plan() && !f.exported);
    QKeyEvent unmapped(QEvent::KeyPress,Qt::Key_P,Qt::NoModifier);
    QApplication::sendEvent(&f.right,&unmapped);
    HDRSHOT_CHECK(!f.exported && !unmapped.isAccepted());
    QKeyEvent complete(QEvent::KeyPress,save ? Qt::Key_S : Qt::Key_Return,
                       save ? Qt::ControlModifier : Qt::NoModifier);
    QApplication::sendEvent(&f.right,&complete);
    HDRSHOT_CHECK(f.exported && attempts==1);
    HDRSHOT_CHECK(f.exported->target_display_id==DisplayId{7});
  }
}

void windows_seam_at_manual_threshold() {
  // The straight line is split 1/8 + 7/8 by the seam. In doubles,
  // 10 * (.125 / 1.25 + .875 / 1.25) may be 7.999999999999999.
  for (bool reverse : {false,true}) for (bool candidate : {false,true})
  for (double dy : {5., 5.99999, 6., 7.}) {
    test::TestInputPlatformAdapter input;
    QtOverlayHost left{std::make_unique<Window>(),{7},{1,{}},input};
    QtOverlayHost right{std::make_unique<Window>(),{8},{1,{}},input};
    auto frame=std::make_shared<FrozenDesktop>();
    frame->frame_id={30};
    frame->display_generation=9;
    for (int i : {0,1}) {
      CanonicalFrameSegment s;
      s.display_id={std::uint64_t(7+i)};
      s.desktop_origin_in_pixels=true;
      s.point_pixel_scale=1.25;
      s.desktop_frame_points={i ? 0. : -625.,0.,500.,300.};
      s.size_px={625,375};
      frame->canonical_segments.push_back(s);
    }
    const auto sequence=std::make_shared<std::atomic<std::uint64_t>>(2);
    const auto windows=std::make_shared<const WindowSnapshot>(WindowSnapshot{
        {1},{1},9,{{1,{7},{325,40,300,210},0},{2,{8},{0,40,300,210},1}}});
    for (auto *h : {&left,&right}) {
      h->resize(500,300);
      h->activate_capture({frame,{{1},{1},{30},9,1,0},candidate ? windows : nullptr},
                          std::make_shared<Presenter>(),sequence);
    }
    HDRSHOT_CHECK(DesktopOverlaySession::attach({&left,&right}));
    auto *source=(reverse ? right : left).findChild<QWidget*>("overlayEditor");
    auto mouse=[&](QEvent::Type type,QPointF point) {
      const auto dip=point/1.25;
      QMouseEvent event(type,dip,dip,Qt::LeftButton,
          type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,Qt::NoModifier);
      QApplication::sendEvent(source,&event);
    };
    QPointF start{reverse ? -1. : 624.,125.};
    QPointF finish=start+QPointF{8.,dy};
    if (reverse) std::swap(start,finish);
    mouse(QEvent::MouseButtonPress,start);
    mouse(QEvent::MouseButtonRelease,finish);
    const auto plan=left.current_desktop_plan();
    if (dy>=6.) {
      HDRSHOT_CHECK(plan && plan->pieces.size()==2);
      HDRSHOT_CHECK(plan->size_px==(PixelSize{8,int(dy)}));
    } else if (candidate) {
      HDRSHOT_CHECK(plan && plan->size_px==(PixelSize{300,210}));
    } else HDRSHOT_CHECK(!plan);
  }
}

void windows_toolbar_last_pixel_does_not_draw() {
  for (double scale : {1.,1.25,1.5,1.75,2.}) {
    test::TestInputPlatformAdapter input;
    QtOverlayHost host{std::make_unique<Window>(),{7},{1,{}},input};
    auto frame=std::make_shared<FrozenDesktop>();
    frame->frame_id={30};
    frame->display_generation=9;
    CanonicalFrameSegment segment;
    segment.display_id={7};
    segment.desktop_origin_in_pixels=true;
    segment.point_pixel_scale=scale;
    segment.desktop_frame_points={-1280.*scale,0.,1280.,720.};
    segment.size_px={int(1280*scale),int(720*scale)};
    frame->canonical_segments.push_back(segment);
    int copies=0;
    host.set_export_requested([&](UiCommand command,ExportSnapshot,auto,QWidget*) {
      if (command==UiCommand::copy_and_close) ++copies;
      return false;
    },{});
    host.resize(1280,720);
    host.activate_capture({frame,{{1},{1},{30},9,1,0},{}},std::make_shared<Presenter>(),
                          std::make_shared<std::atomic<std::uint64_t>>(2));
    HDRSHOT_CHECK(DesktopOverlaySession::attach({&host}));
    QApplication::processEvents();
    auto *editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor);
    auto send=[&](QWidget *target,QEvent::Type type,QPointF point) {
      const auto local=windows_overlay_target_position(host,*target,point,true);
      QMouseEvent event(type,local,point,host.mapToGlobal(point),Qt::LeftButton,
          type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,Qt::NoModifier);
      QApplication::sendEvent(target,&event);
    };
    send(editor,QEvent::MouseButtonPress,{4,4});
    send(editor,QEvent::MouseButtonRelease,{1276,716});
    QKeyEvent key(QEvent::KeyPress,Qt::Key_6,Qt::NoModifier);
    QApplication::sendEvent(editor,&key);
    QApplication::processEvents();
    for (const auto *name : {"editorToolbar","propertyBar"}) {
      auto *bar=host.findChild<QWidget*>(name);
      HDRSHOT_CHECK(bar && bar->isVisible());
      const auto margin=bar->mapTo(&host,QPointF{1.,1.});
      send(bar,QEvent::MouseButtonPress,margin);
      send(bar,QEvent::MouseButtonRelease,margin);
      HDRSHOT_CHECK(editor->annotations().objects.empty());
    }
    auto *button=host.findChild<QToolButton*>("actionCopy");
    HDRSHOT_CHECK(button && button->isVisible());
    const QRect r(button->mapTo(&host,QPoint{}),button->size());
    const QPointF point{(qCeil((r.right()+1.)*scale)-1)/scale,
                        (qCeil((r.bottom()+1.)*scale)-1)/scale};
    auto *target=windows_overlay_input_target(host,nullptr,point,true);
    HDRSHOT_CHECK(target==button);
    target->setFocus(Qt::MouseFocusReason);
    send(target,QEvent::MouseButtonPress,point);
    HDRSHOT_CHECK(button->isDown());
    send(target,QEvent::MouseButtonRelease,point);
    HDRSHOT_CHECK(copies==1 && editor->annotations().objects.empty());
  }
}

void windows_offset_seam_uses_exact_release_display() {
  // At 175%, 460 / DPR * DPR is just below 460. With a -560 px
  // origin that would wrongly put the cursor outside the second display.
  for (bool stacked : {false,true}) for (bool at_edge : {false,true}) {
    test::TestInputPlatformAdapter input;
    QtOverlayHost first{std::make_unique<Window>(),{7},{1,{}},input};
    QtOverlayHost second{std::make_unique<Window>(),{8},{1,{}},input};
    auto frame=std::make_shared<FrozenDesktop>();
    frame->frame_id={30};
    frame->display_generation=9;
    const auto transpose=[&](double x,double y) { return stacked ? QPointF{x,y} : QPointF{y,x}; };
    const auto add=[&](DisplayId id,double dpr,QPointF origin,QPoint extent) {
      CanonicalFrameSegment s;
      s.display_id=id;
      s.desktop_origin_in_pixels=true;
      s.size_px={extent.x(),extent.y()};
      s.point_pixel_scale=dpr;
      s.desktop_frame_points={origin.x(),origin.y(),extent.x()/dpr,extent.y()/dpr};
      frame->canonical_segments.push_back(s);
    };
    add({7},1.75,transpose(-560,-315),transpose(560,315).toPoint());
    add({8},1.25,transpose(-100,0),transpose(320,180).toPoint());
    const auto sequence=std::make_shared<std::atomic<std::uint64_t>>(2);
    std::optional<ExportSnapshot> exported;
    for (auto* host : {&first,&second}) {
      const auto& segment=frame->canonical_segments[host==&first ? 0 : 1];
      host->resize(int(segment.desktop_frame_points.width),int(segment.desktop_frame_points.height));
      host->set_export_requested([&](UiCommand,ExportSnapshot snapshot,auto,QWidget*) {
        exported=std::move(snapshot);
        return false;
      },{});
      host->activate_capture({frame,{{1},{1},{30},9,1,0}},std::make_shared<Presenter>(),sequence);
    }
    HDRSHOT_CHECK(DesktopOverlaySession::attach({&first,&second}));
    auto* editor=first.findChild<QWidget*>("overlayEditor");
    const auto send=[&](QEvent::Type type,QPointF offset) {
      const auto dip=offset/1.75;
      QMouseEvent event(type,dip,dip,type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                        type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,Qt::NoModifier);
      QApplication::sendEvent(editor,&event);
    };
    send(QEvent::MouseButtonPress,transpose(540,210));
    const auto end=transpose(at_edge ? 460. : 459.75,415);
    send(QEvent::MouseMove,end);
    HDRSHOT_CHECK(second.magnifier_preview().visible==at_edge);
    send(QEvent::MouseButtonRelease,end);
    const auto plan=first.current_desktop_plan();
    HDRSHOT_CHECK(plan && plan->pieces.size()==2);
    HDRSHOT_CHECK(second.findChild<QToolButton*>("actionCopy")->isVisible()==at_edge);
    QKeyEvent enter(QEvent::KeyPress,Qt::Key_Return,Qt::NoModifier);
    QApplication::sendEvent(editor,&enter);
    HDRSHOT_CHECK(exported && exported->selection_plan==plan);
    HDRSHOT_CHECK(exported->target_display_id==(at_edge ? DisplayId{8} : DisplayId{7}));
  }
}

void windows_candidate_uses_native_pixel_boundaries() {
  for (const double scale : {1.,1.25,1.5,1.75,2.}) {
    hdrshot::test::TestInputPlatformAdapter input;
    QtOverlayHost host{std::make_unique<Window>(),{7},{1,{}},input};
    auto frame=std::make_shared<FrozenDesktop>();
    frame->frame_id={30};
    frame->display_generation=9;
    CanonicalFrameSegment s;
    s.display_id={7};
    s.point_pixel_scale=scale;
    s.desktop_frame_points={-2560.,0.,2560/scale,1440/scale};
    s.desktop_origin_in_pixels=true;
    s.size_px={2560,1440};
    frame->canonical_segments.push_back(s);
    host.resize(qRound(2560/scale),qRound(1440/scale));
    const PixelRect bounds{100,100,300,200};
    auto windows=std::make_shared<const WindowSnapshot>(
        WindowSnapshot{{1},{1},9,{{1,{7},bounds,0}}});
    host.activate_capture({frame,{{1},{1},{30},9,1,0},windows},std::make_shared<Presenter>(),
                          std::make_shared<std::atomic<std::uint64_t>>(2));
    HDRSHOT_CHECK(DesktopOverlaySession::attach({&host}));
    auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor);
    for (int x : {99,100,399,400}) for (int y : {99,100,299,300}) {
      editor->refresh_window_candidate({x/scale,y/scale});
      const bool inside=x>=100 && x<400 && y>=100 && y<300;
      HDRSHOT_CHECK(editor->initial_highlight().rect==(inside ? bounds : PixelRect{}));
    }
  }
}

void desktop_shortcuts_and_mixed_dpi() {
  DesktopFixture f(true);
  f.editors[0]->refresh_window_candidate({105,90});
  f.key(0,Qt::Key_R);
  HDRSHOT_CHECK(f.left.current_desktop_plan() && f.left.current_desktop_plan()->size_px==(PixelSize{120,80}));
  DesktopFixture g(true);
  g.drag(0,{300,40},{700,240});
  auto plan=g.right.current_desktop_plan();
  HDRSHOT_CHECK(plan && plan->size_px==(PixelSize{600,300}) && plan->scale==1);
  g.key(1,Qt::Key_1);
  g.drag(1,{50,100},{150,180});
  g.drag(0,{340,90},{440,160});
  const auto& objects=g.editors[0]->annotations().objects;
  HDRSHOT_CHECK(objects.size()==2);
  HDRSHOT_CHECK(objects[0].fixed_pixels_per_dip==1.25 && objects[1].fixed_pixels_per_dip==1.5);
  g.key(0,Qt::Key_A);
  g.key(0,Qt::Key_R);
  g.key(0,Qt::Key_R,Qt::ShiftModifier);
  HDRSHOT_CHECK(g.editors[0]->annotations().objects.size()==2);
}

struct RecoveryFixture {
  hdrshot::test::TestInputPlatformAdapter input;
  Window* native{};
  std::unique_ptr<QtOverlayHost> host;
  OverlayEditorWidget* editor{};
  int finishes{}, exports{}, locks{};
  explicit RecoveryFixture(std::shared_ptr<OverlayInputRecovery> recovery = std::make_shared<OverlayInputRecovery>(),
                           bool selected = false, DisplayId display = {7}) {
    auto port = std::make_unique<Window>();
    native = port.get();
    host = std::make_unique<QtOverlayHost>(std::move(port), display,
        SelectionSnapshot{1, selected ? PixelRect{0, 0, 500, 300} : PixelRect{}}, input, recovery);
    host->resize(500, 300);
    host->set_finished([this] { ++finishes; });
    host->set_selection_established([this](DisplayId) { ++locks; });
    host->set_export_requested([this](UiCommand, ExportSnapshot, auto, QWidget *) { ++exports; return false; }, {});
    auto frozen = std::make_shared<FrozenDesktop>();
    frozen->frame_id = {3}; frozen->display_generation = 9;
    CanonicalFrameSegment segment;
    segment.display_id = display; segment.size_px = {500, 300}; segment.point_pixel_scale = 1;
    frozen->canonical_segments.push_back(segment);
    auto windows = std::make_shared<const WindowSnapshot>(WindowSnapshot{{1}, {1}, 9,
        {{10, display, {50, 50, 300, 150}, 0}}});
    host->activate_capture({frozen, {{1}, {1}, {3}, 9, 1, 0}, windows},
        std::make_shared<Presenter>(), std::make_shared<std::atomic<std::uint64_t>>(2));
    QApplication::processEvents();
    editor = dynamic_cast<OverlayEditorWidget*>(host->findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor != nullptr);
  }
  void pointer(QWidget* target, QEvent::Type type, QPointF point = {100, 100}) {
    const bool move = type == QEvent::MouseMove;
    QMouseEvent event(type, point, point, target->mapToGlobal(point),
        move ? Qt::NoButton : Qt::LeftButton,
        type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(target, &event);
  }
  void click(QWidget* target, QPointF point = {100, 100}) {
    pointer(target, QEvent::MouseButtonPress, point);
    pointer(target, QEvent::MouseButtonRelease, point);
  }
};
void locked_initial_editor_does_not_offer_crosshair() {
  RecoveryFixture f;
  HDRSHOT_CHECK(f.editor->cursor().shape() == Qt::CrossCursor);
  f.host->set_interaction_locked(true);
  HDRSHOT_CHECK(!f.editor->isVisible());
  HDRSHOT_CHECK(f.editor->cursor().shape() == Qt::ArrowCursor);
  f.host->set_interaction_locked(false);
  HDRSHOT_CHECK(f.editor->isVisible());
  HDRSHOT_CHECK(f.editor->cursor().shape() == Qt::CrossCursor);
}

void recovery_press_drag_release_cannot_select_and_next_click_can() {
  RecoveryFixture f;
  f.editor->refresh_window_candidate({100, 100});
  f.native->interrupted();
  // The native OS may deliver activation BEFORE our mouse press. History wins.
  QEvent active(QEvent::WindowActivate); QApplication::sendEvent(f.host.get(), &active);
  f.pointer(f.editor, QEvent::MouseButtonPress);
  HDRSHOT_CHECK(f.native->recoveries == 1 && f.locks == 0);
  f.pointer(f.editor, QEvent::MouseMove, {250, 150});
  f.pointer(f.editor, QEvent::MouseButtonRelease, {250, 150});
  HDRSHOT_CHECK(f.editor->selection().desktop_rect.empty() && f.locks == 0 && f.exports == 0);
  HDRSHOT_CHECK(!f.editor->initial_highlight().rect.empty());
  HDRSHOT_CHECK(f.editor->cursor().shape() == Qt::CrossCursor);
  f.click(f.editor);
  HDRSHOT_CHECK(f.locks == 1 && f.exports == 0);
}
void next_system_double_click_is_ordinary_press_not_export() {
  for (const bool selected : {false, true}) {
    RecoveryFixture f(std::make_shared<OverlayInputRecovery>(), selected);
    f.native->interrupted();
    f.click(f.editor);
    f.pointer(f.editor, QEvent::MouseButtonDblClick);
    f.pointer(f.editor, QEvent::MouseButtonRelease);
    HDRSHOT_CHECK(!f.editor->selection().desktop_rect.empty() && f.exports == 0);
    f.click(f.editor, {220, 160});
    f.pointer(f.editor, QEvent::MouseButtonDblClick, {220, 160});
    HDRSHOT_CHECK(f.exports == 1);
  }
}
void recovery_is_shared_across_screens_and_escape_remains_cancel() {
  auto recovery = std::make_shared<OverlayInputRecovery>();
  RecoveryFixture a(recovery, false, {7}), b(recovery, false, {8});
  a.native->interrupted(); b.native->interrupted();
  a.click(a.editor);
  b.click(b.editor);
  HDRSHOT_CHECK(a.locks == 0 && b.locks == 1);
  HDRSHOT_CHECK(a.native->recoveries == 1 && b.native->recoveries == 0);
  QKeyEvent escape(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(b.editor, &escape);
  HDRSHOT_CHECK(b.finishes == 1);
}
void first_recovery_click_on_copy_button_does_not_fire_action() {
  RecoveryFixture f(std::make_shared<OverlayInputRecovery>(), true);
  auto* copy = f.host->findChild<QToolButton*>("actionCopy");
  HDRSHOT_CHECK(copy != nullptr);
  f.native->interrupted();
  f.click(copy, copy->rect().center());
  HDRSHOT_CHECK(f.exports == 0);
  f.click(copy, copy->rect().center());
  HDRSHOT_CHECK(f.exports == 1);
}
void normal_leave_focus_transfer_and_save_dialog_do_not_arm_recovery() {
  RecoveryFixture f;
  QEvent leave(QEvent::Leave); QApplication::sendEvent(f.editor, &leave);
  QEvent inactive(QEvent::WindowDeactivate); QApplication::sendEvent(f.host.get(), &inactive);
  QEvent active(QEvent::WindowActivate); QApplication::sendEvent(f.host.get(), &active);
  f.host->set_system_dialog_active(true);
  f.native->interrupted();
  f.host->set_system_dialog_active(false, true);
  f.click(f.editor);
  HDRSHOT_CHECK(f.locks == 1 && f.native->recoveries == 0);
}
void application_deactivation_enters_same_recovery_gate() {
  RecoveryFixture f;
  QEvent inactive(QEvent::ApplicationDeactivate); QApplication::sendEvent(qApp, &inactive);
  QEvent active(QEvent::ApplicationActivate); QApplication::sendEvent(qApp, &active);
  f.click(f.editor);
  HDRSHOT_CHECK(f.locks == 0 && f.native->recoveries == 1);
  f.click(f.editor);
  HDRSHOT_CHECK(f.locks == 1);
}
void recovery_preserves_pending_text_and_cancels_uncommitted_drawing() {
  {
    RecoveryFixture f(std::make_shared<OverlayInputRecovery>(), true);
    f.host->findChild<QToolButton*>("toolText")->click();
    f.click(f.editor);
    auto* text = f.host->findChild<QLineEdit*>();
    HDRSHOT_CHECK(text != nullptr);
    text->setText(QStringLiteral("unfinished"));
    const auto prepared = f.native->text_editor_requests;
    QFocusEvent focus_out(QEvent::FocusOut, Qt::OtherFocusReason);
    QApplication::sendEvent(text, &focus_out);
    HDRSHOT_CHECK(f.native->recoveries == 0);
    f.native->interrupted();
    f.click(f.editor, {400, 100});
    HDRSHOT_CHECK(f.native->recoveries == 1 && f.exports == 0);
    HDRSHOT_CHECK(f.native->text_editor_requests > prepared);
    HDRSHOT_CHECK(f.host->findChild<QLineEdit*>() == text);
    HDRSHOT_CHECK(text->text() == QStringLiteral("unfinished"));
    HDRSHOT_CHECK(f.editor->annotations().objects.empty());
  }
  {
    RecoveryFixture f(std::make_shared<OverlayInputRecovery>(), true);
    f.host->findChild<QToolButton*>("toolRectangle")->click();
    f.pointer(f.editor, QEvent::MouseButtonPress);
    f.pointer(f.editor, QEvent::MouseMove, {200, 130});
    f.native->interrupted();
    f.pointer(f.editor, QEvent::MouseButtonRelease, {200, 130});
    HDRSHOT_CHECK(f.editor->annotations().objects.empty());
    f.click(f.editor); // restore only
    HDRSHOT_CHECK(f.editor->annotations().objects.empty());
    f.pointer(f.editor, QEvent::MouseButtonPress);
    f.pointer(f.editor, QEvent::MouseMove, {200, 130});
    f.pointer(f.editor, QEvent::MouseButtonRelease, {200, 130});
    HDRSHOT_CHECK(f.editor->annotations().objects.size() == 1);
    HDRSHOT_CHECK(f.native->text_requests == 0);
  }
}
class DeferredPresenter final : public PreviewPresenterPort {
 public:
  std::vector<PresentPreviewRequest> requests;
  std::vector<Completion> completions;
  void present(const PresentPreviewRequest& r, Completion c) override { requests.push_back(r); completions.push_back(std::move(c)); }
  void cancel(SessionId, OperationId) override {}
};
class CountingText final : public TextRasterizerPort {
 public:
  int calls{};
  Result<TextMetrics,Error> measure(const TextMeasureRequest&) override {
    return Result<TextMetrics,Error>::success({{60,24},"fixture"});
  }
  Result<TextCoverageMask,Error> rasterize(const TextRasterRequest& r) override {
    ++calls;
    return Result<TextCoverageMask,Error>::success({r.object_id,r.mask_size_px,
        std::vector<std::uint8_t>(static_cast<std::size_t>(r.mask_size_px.width*r.mask_size_px.height),128),"fixture"});
  }
};
void desktop_text_input_stays_visible_at_seam() {
  auto text=std::make_shared<CountingText>();
  DesktopFixture f(true,false,DesktopFixture::History::single,nullptr,text);
  f.drag(0,{200,10},{890,220});
  f.key(0,Qt::Key_5);
  const QPointF near_seam(749./1.5,99./1.5);
  f.drag(0,near_seam,near_seam);
  auto* edit=f.left.findChild<QLineEdit*>("annotationTextEditor");
  HDRSHOT_CHECK(edit && edit->isVisible() && edit->width()==320);
  HDRSHOT_CHECK(f.editors[0]->rect().contains(edit->geometry()));
  const auto before=f.left.current_desktop_plan();
  QKeyEvent type(QEvent::KeyPress,Qt::Key_R,Qt::NoModifier,QStringLiteral("r"));
  QApplication::sendEvent(edit,&type);
  HDRSHOT_CHECK(edit->text()==QStringLiteral("r") && f.left.current_desktop_plan()==before);
  QKeyEvent accept(QEvent::KeyPress,Qt::Key_Return,Qt::NoModifier);
  QApplication::sendEvent(edit,&accept);
  const auto& items=f.editors[0]->annotations().objects;
  HDRSHOT_CHECK(items.size()==1 && items.front().text=="r" && !f.exported);
  // The original click was one native pixel before the seam (450,0).
  HDRSHOT_CHECK(items.front().bounds.x==449 && items.front().bounds.y==84);
}

void desktop_text_escape_031() {
  for (bool via_host : {false, true}) for (bool with_text : {false, true}) {
    DesktopFixture f(true, false, DesktopFixture::History::single, nullptr,
                     std::make_shared<CountingText>(), {500, 400});
    auto* owner = f.editors[0];
    QWidget* target = via_host ? static_cast<QWidget*>(&f.left) : owner;
    // Releasing on the left makes it the owner even before a text click.
    f.drag(1, {300, 24}, {-360, 264});
    const auto plan = f.left.current_desktop_plan();
    HDRSHOT_CHECK(plan && plan->pieces.size() == 2);
    f.key(0, Qt::Key_5);
    HDRSHOT_CHECK(owner->findChild<QToolButton*>("toolText")->isChecked());
    if (with_text) {
      f.drag(0, {260, 90}, {260, 90});
      auto* edit = f.left.findChild<QLineEdit*>("annotationTextEditor");
      HDRSHOT_CHECK(edit && edit->isVisible());
      edit->setText(QStringLiteral("saved"));
      QKeyEvent accept(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
      QApplication::sendEvent(edit, &accept);
      QKeyEvent release(QEvent::KeyRelease, Qt::Key_Return, Qt::NoModifier);
      QApplication::sendEvent(owner, &release);
      const auto saved = owner->annotations();
      HDRSHOT_CHECK(saved.selected_object_id && saved.objects.size() == 1);
      send_escape_to(target);
      send_escape_to(f.editors[1], true);
      send_escape_to(&f.right, true);
      send_escape_to(target, false, QEvent::KeyRelease);
      HDRSHOT_CHECK(owner->annotations().objects == saved.objects && owner->annotations().undo_available);
      HDRSHOT_CHECK(f.left.current_desktop_plan() && *f.left.current_desktop_plan() == *plan);
    }
    HDRSHOT_CHECK(f.left.isVisible() && f.right.isVisible() && !f.exported);
    HDRSHOT_CHECK(owner->findChild<QToolButton*>("toolText")->isChecked());
    HDRSHOT_CHECK(!owner->editing_text() && !owner->annotations().selected_object_id);
    send_escape_to(target);
    HDRSHOT_CHECK(!f.left.isVisible() && !f.exported);
  }
}

void held_key_cannot_confirm_or_cancel_another_layer() {
  for (int code : {Qt::Key_Escape, Qt::Key_Return, Qt::Key_Enter}) {
    auto text = std::make_shared<CountingText>();
    DesktopFixture f(true, false, DesktopFixture::History::single, nullptr, text);
    f.drag(0, {200, 10}, {890, 220});
    f.key(0, Qt::Key_5);
    f.drag(0, {260, 90}, {260, 90});
    auto* edit = f.left.findChild<QLineEdit*>("annotationTextEditor");
    HDRSHOT_CHECK(edit && edit->isVisible());
    edit->setText(QStringLiteral("test"));
    auto send = [code](QWidget* target, bool repeat, QEvent::Type type = QEvent::KeyPress) {
      QKeyEvent event(type, code, Qt::NoModifier, QString{}, repeat);
      QApplication::sendEvent(target, &event);
    };
    send(edit, false);
    HDRSHOT_CHECK(!f.editors[0]->editing_text());
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.size() == (code == Qt::Key_Escape ? 0u : 1u));
    send(f.editors[0], true);
    send(&f.right, true);
    HDRSHOT_CHECK(!f.exported && f.left.isVisible() && f.right.isVisible());
    send(f.editors[0], false, QEvent::KeyRelease);
    send(f.editors[0], false);
    if (code == Qt::Key_Escape) {
      HDRSHOT_CHECK(!f.left.isVisible() && !f.exported);
    } else {
      HDRSHOT_CHECK(f.exported.has_value());
    }
  }
}

void across_seam_text_decorations_follow_editing() {
  struct PaintCounter final : QObject {
    int count{};
    bool eventFilter(QObject*, QEvent* event) override {
      if (event->type() == QEvent::Paint) ++count;
      return false;
    }
  } counter;
  auto text = std::make_shared<CountingText>();
  DesktopFixture f(false, false, DesktopFixture::History::single, nullptr, text, {500, 400});
  f.left.activateWindow();
  f.left.setFocus();
  QApplication::processEvents();
  f.drag(0, {200, 10}, {890, 220});
  f.key(0, Qt::Key_5);
  f.drag(0, {456, 90}, {456, 90});
  auto* line = f.left.findChild<QLineEdit*>("annotationTextEditor");
  HDRSHOT_CHECK(line && line->isVisible());
  line->setText(QStringLiteral("test"));
  QKeyEvent accept(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
  QApplication::sendEvent(line, &accept);
  auto* owner = f.editors[0];
  const auto box = owner->annotations().objects.front().bounds;
  HDRSHOT_CHECK(box.x < 600 && box.right() > 600);
  f.key(0, Qt::Key_1);
  const QPointF point(473., 90. + box.height / 4.);
  f.drag(0, point, point);
  HDRSHOT_CHECK(owner->annotations().selected_object_id && !owner->editing_text());
  HDRSHOT_CHECK(f.editors[1]->isVisible());
  f.editors[1]->installEventFilter(&counter);
  const auto flush_paint = [] {
    QEventLoop loop;
    QTimer::singleShot(40, &loop, &QEventLoop::quit);
    loop.exec();
  };
  flush_paint();
  if (f.recovery->pending()) {
    f.drag(0, point, point);
    HDRSHOT_CHECK(!owner->editing_text() && owner->annotations().selected_object_id);
    flush_paint();
  }
  const int calls = text->calls;
  counter.count = 0;
  HDRSHOT_CHECK(owner->annotations().selected_object_id.has_value());
  HDRSHOT_CHECK(!owner->childAt(point.toPoint()));
  HDRSHOT_CHECK(!f.recovery->pending() && !f.recovery->swallowing());
  f.drag(0, point, point);
  HDRSHOT_CHECK(owner->editing_text());
  flush_paint();
  HDRSHOT_CHECK(owner->editing_text());
  HDRSHOT_CHECK(counter.count > 0);
  counter.count = 0;
  auto* active = f.left.findChild<QLineEdit*>("annotationTextEditor");
  HDRSHOT_CHECK(active && active->isVisible());
  QKeyEvent cancel(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
  QApplication::sendEvent(active, &cancel);
  flush_paint();
  HDRSHOT_CHECK(!owner->editing_text());
  HDRSHOT_CHECK(counter.count > 0);
  HDRSHOT_CHECK(text->calls == calls);
  HDRSHOT_CHECK(owner->annotations().selected_object_id.has_value());
}

void desktop_composing_text_owns_cross_screen_click() {
  for (bool commit_before_release : {false, true}) {
    auto text = std::make_shared<CountingText>();
    DesktopFixture f(true, false, DesktopFixture::History::single, nullptr, text);
    f.drag(0, {200, 10}, {890, 220});
    f.key(0, Qt::Key_5);
    f.drag(0, {260, 90}, {260, 90});
    auto* edit = f.left.findChild<QLineEdit*>("annotationTextEditor");
    HDRSHOT_CHECK(edit && edit->isVisible());
    QInputMethodEvent preedit(QStringLiteral("zhong"), {});
    QApplication::sendEvent(edit, &preedit);
    const auto commit = [&] {
      QInputMethodEvent event;
      event.setCommitString(QStringLiteral("中"));
      QApplication::sendEvent(edit, &event);
    };
    f.pointer(1, QEvent::MouseButtonPress, {50, 90});
    if (commit_before_release) commit();
    f.pointer(1, QEvent::MouseMove, {120, 110});
    f.pointer(1, QEvent::MouseButtonRelease, {120, 110});
    if (!commit_before_release) commit();
    HDRSHOT_CHECK(f.editors[0]->editing_text() && !f.editors[1]->editing_text());
    HDRSHOT_CHECK(edit->text() == QStringLiteral("中"));
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.empty() && !f.exported);
    f.drag(1, {50, 90}, {120, 110});
    f.pointer(1, QEvent::MouseButtonDblClick, {50, 90});
    f.pointer(1, QEvent::MouseButtonRelease, {50, 90});
    HDRSHOT_CHECK(!f.editors[0]->editing_text() && !f.editors[1]->editing_text());
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.size() == 1);
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.front().text == "中");
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.empty() && !f.exported);
  }
}

struct CleanTasks final : ExportTaskExecutorPort {
  std::vector<std::function<void()>> builds,callbacks;
  int build_count{}, callback_count{};
  void background(std::function<void()> f) override{++build_count;builds.push_back(std::move(f));}
  void main_thread(std::function<void()> f) override{++callback_count;callbacks.push_back(std::move(f));}
  void drain() {
    while(!builds.empty() || !callbacks.empty()) {
      auto work=std::move(builds);builds.clear();for(auto& f:work)f();
      auto done=std::move(callbacks);callbacks.clear();
      std::reverse(done.begin(),done.end());for(auto& f:done)f();
    }
  }
};
class HoverCard final : public MagnifierCardPresenterPort {
 public:
  std::vector<MagnifierCardFrame> frames;
  std::uint64_t invalidated{};
  void present_card(MagnifierCardFrame frame, Completion done) override {
    frames.push_back(std::move(frame));
    done(Result<std::uint64_t, Error>::success(frames.back().revision));
  }
  void invalidate_card(std::uint64_t generation) override { invalidated=generation; }
};

void desktop_drag_owns_delayed_hover_callbacks() {
  // Queue real clean-cache completions before the press, then deliver them in
  // reverse order with and without a valid rectangle on the desktop.
  enum class Arrival { pressed, outside, dragging, empty, released, interrupted };
  for (auto when : {Arrival::pressed, Arrival::outside, Arrival::dragging, Arrival::empty,
                    Arrival::released, Arrival::interrupted}) {
    for (bool fail : {false,true}) {
      CleanTasks tasks;
      DesktopFixture f(true,true,DesktopFixture::History::single,&tasks);
      f.editors[0]->refresh_window_candidate({100,90});
      HDRSHOT_CHECK(f.editors[0]->initial_highlight().kind==PreviewHighlightKind::window_candidate);
      auto builds=std::move(tasks.builds);
      tasks.builds.clear();
      HDRSHOT_CHECK(builds.size()==2);
      for (auto& build:builds) {
        if (fail) annotation_allocation_failure=AnnotationAllocationStage::clean_snapshot;
        build();
        HDRSHOT_CHECK(annotation_allocation_failure==AnnotationAllocationStage::none);
      }
      auto callbacks=std::move(tasks.callbacks);
      tasks.callbacks.clear();
      HDRSHOT_CHECK(callbacks.size()>=2);
      const auto x=when==Arrival::pressed ? 100. : when==Arrival::outside ? -40. : 300.;
      f.pointer(0,QEvent::MouseButtonPress,{x,40});
      if (when!=Arrival::pressed && when!=Arrival::outside)
        f.pointer(0,QEvent::MouseMove,{700,240});
      if (when==Arrival::empty || when==Arrival::released)
        f.pointer(0,QEvent::MouseMove,{700,40});
      if (when==Arrival::released) f.pointer(0,QEvent::MouseButtonRelease,{700,40});
      if (when==Arrival::interrupted) {
        QEvent ungrab(QEvent::UngrabMouse);
        QApplication::sendEvent(f.editors[0],&ungrab);
      }
      const int frames[]={f.views[0]->frames,f.views[1]->frames};
      std::reverse(callbacks.begin(),callbacks.end());
      for (auto& callback:callbacks) callback();
      for (int i=0;i<2;++i) {
        HDRSHOT_CHECK(f.views[i]->frames==frames[i]);
        HDRSHOT_CHECK(!f.editors[i]->findChild<QLabel*>("exportStatus")->isVisible());
        HDRSHOT_CHECK(f.views[i]->last.has_value());
        const auto& model=f.views[i]->last->model;
        HDRSHOT_CHECK(model.selection.desktop_rect.empty());
        if (when==Arrival::pressed && i==0) {
          HDRSHOT_CHECK(model.initial_highlight.kind==PreviewHighlightKind::window_candidate);
          HDRSHOT_CHECK(preview_selection_rect(model)==(PixelRect{50,40,300,140}));
        } else if (when==Arrival::dragging) {
          HDRSHOT_CHECK(preview_selection_rect(model)==(PixelRect{i ? 0 : 450,60,300,300}));
          HDRSHOT_CHECK(model.overlay_style.selection_border_width_px==0);
        } else HDRSHOT_CHECK(preview_selection_rect(model).empty());
      }
      HDRSHOT_CHECK(!f.left.current_desktop_plan());
      if (when!=Arrival::released && when!=Arrival::interrupted)
        f.pointer(0,QEvent::MouseButtonRelease,{700,40});
      QApplication::processEvents();
      tasks.drain();
      HDRSHOT_CHECK(!f.left.magnifier_preview().visible && !f.right.magnifier_preview().visible);
      HDRSHOT_CHECK(!f.left.current_desktop_plan());
      f.editors[0]->refresh_window_candidate({100,90});
      tasks.drain();
      HDRSHOT_CHECK(f.views[0]->last->model.initial_highlight.rect==(PixelRect{50,40,300,140}));
      f.pointer(0,QEvent::MouseButtonPress,{100,90});
      f.pointer(0,QEvent::MouseButtonRelease,{100,90});
      tasks.drain();
      HDRSHOT_CHECK(f.left.current_desktop_plan() &&
                    f.views[0]->last->model.selection.desktop_rect==(PixelRect{50,40,300,140}));
    }
  }
}

void desktop_async_preview_tracks_the_current_gesture() {
  for (bool windows : {false,true}) for (auto tool : {Qt::Key_1,Qt::Key_3,Qt::Key_6}) {
    CleanTasks tasks;
    DesktopFixture f(windows,true,DesktopFixture::History::single,&tasks);
    tasks.drain();
    f.drag(0,{150,20},{780,240});
    tasks.drain();
    f.key(0,tool);
    const auto move=[&](QPointF to) {
      f.pointer(0,QEvent::MouseMove,to);
      QApplication::processEvents();
    };
    const auto build=[&] {
      HDRSHOT_CHECK(tasks.builds.size()==2);
      for (auto& job:std::exchange(tasks.builds,{})) job();
    };
    const auto publish=[&](int expected) {
      const int before[]={f.views[0]->frames,f.views[1]->frames};
      HDRSHOT_CHECK(tasks.callbacks.size()>=2);
      for (auto& done:std::exchange(tasks.callbacks,{})) done();
      for (int i : {0,1}) HDRSHOT_CHECK(f.views[i]->frames==before[i]+expected);
    };
    f.pointer(0,QEvent::MouseButtonPress,{220,70});
    move({555,85});
    std::uint64_t last[2]{};
    for (int k=1;k<=8;++k) {
      build();
      // The next move reaches the UI before either completed frame.
      move({double(555+k*15),double(85+k*10)});
      publish(1);
      for (int i : {0,1}) {
        const auto clean=f.views[i]->last->model.clean_content;
        HDRSHOT_CHECK(clean && !clean->owned.empty());
        // After crossing the seam a growing brush can reuse the left half.
        if (i || tool!=Qt::Key_6) HDRSHOT_CHECK(clean->content_revision>last[i]);
        last[i]=clean->content_revision;
      }
    }
    build();
    move({685,175});
    build();
    std::reverse(tasks.callbacks.begin(),tasks.callbacks.end());
    publish(1);

    // Cancel without committing the stroke, then start another gesture.
    move({690,180});
    build();
    const auto revision=f.editors[0]->annotations().revision;
    f.editors[0]->interrupt_pointer_gesture();
    HDRSHOT_CHECK(f.editors[0]->annotations().revision==revision);
    for (int i : {0,1}) HDRSHOT_CHECK(!f.views[i]->last->model.clean_content);
    f.pointer(0,QEvent::MouseButtonPress,{230,80});
    move({640,160});
    // Brush explicitly clears selection on press. Shapes keep the same revision.
    HDRSHOT_CHECK(f.editors[0]->annotations().revision==revision+(tool==Qt::Key_6 ? 1U : 0U));
    publish(0);
    build();
    if (tool==Qt::Key_3) {
      // A repeated press advances the epoch without an intervening clear.
      f.pointer(0,QEvent::MouseButtonPress,{240,90});
      move({625,150});
      publish(0);
      build();
      // An empty projection retires earlier ink on just that display.
      move({410,145});
      HDRSHOT_CHECK(!f.views[1]->last->model.clean_content);
      move({645,165});
      const auto before=f.views[1]->frames;
      for (auto& done:std::exchange(tasks.callbacks,{})) done();
      HDRSHOT_CHECK(f.views[1]->frames==before && !f.views[1]->last->model.clean_content);
      build();
    }
    f.pointer(0,QEvent::MouseButtonRelease,{690,180});
    publish(0);
    tasks.drain();
    HDRSHOT_CHECK(f.editors[0]->annotations().objects.size()==1);
    for (int i : {0,1}) {
      const auto clean=f.views[i]->last->model.clean_content;
      HDRSHOT_CHECK(clean && !clean->owned.empty());
    }
  }
}

void desktop_async_preview_orders_failures_with_successes() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  auto log=std::make_shared<QtSessionDiagnosticsPort>(directory.path().toStdString());
  HDRSHOT_CHECK(log->start("fixture","offscreen").has_value());
  CleanTasks tasks;
  DesktopFixture f(true,true,DesktopFixture::History::single,&tasks);
  f.left.set_diagnostics(log);
  f.right.set_diagnostics(log);
  tasks.drain();
  f.drag(0,{150,20},{780,240});
  tasks.drain();
  f.key(0,Qt::Key_3);
  f.pointer(0,QEvent::MouseButtonPress,{220,70});
  const auto compose=[&](QPointF to,bool fail) {
    f.pointer(0,QEvent::MouseMove,to);
    QApplication::processEvents();
    HDRSHOT_CHECK(tasks.builds.size()==2);
    for (auto& build:std::exchange(tasks.builds,{})) {
      if (fail) annotation_allocation_failure=AnnotationAllocationStage::clean_snapshot;
      build();
      HDRSHOT_CHECK(annotation_allocation_failure==AnnotationAllocationStage::none);
    }
    return std::exchange(tasks.callbacks,{});
  };
  const auto expect_ignored=[&](auto& pending) {
    const int before[]={f.views[0]->frames,f.views[1]->frames};
    for (auto& done:pending) done();
    for (int i : {0,1}) HDRSHOT_CHECK(f.views[i]->frames==before[i]);
  };
  auto stale_success=compose({560,95},false);
  const auto epoch=f.editors[0]->annotation_preview_epoch();
  for (auto& done:compose({590,120},true)) done();
  expect_ignored(stale_success);
  QApplication::processEvents();
  HDRSHOT_CHECK(f.editors[0]->annotation_preview_epoch()==epoch);
  HDRSHOT_CHECK(f.editors[0]->findChild<QLabel*>("exportStatus")->isVisible());
  HDRSHOT_CHECK(!f.editors[1]->findChild<QLabel*>("exportStatus")->isVisible());
  for (int i : {0,1}) HDRSHOT_CHECK(!f.views[i]->last->model.clean_content);
  HDRSHOT_CHECK(tasks.builds.size()==2);
  tasks.drain();
  for (int i : {0,1}) HDRSHOT_CHECK(f.views[i]->last->model.clean_content!=nullptr);
  auto stale_failure=compose({630,150},true);
  auto newer=compose({665,190},false);
  expect_ignored(stale_failure);
  HDRSHOT_CHECK(tasks.builds.empty());
  for (auto& done:newer) done();
  QFile file(QString::fromStdString(log->exact_path()));
  HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
  HDRSHOT_CHECK(file.readAll().count("overlay.clean_content failure code=state_inconsistent reason=allocation_failed")==2);
  f.pointer(0,QEvent::MouseButtonRelease,{680,195});
  tasks.drain();
  HDRSHOT_CHECK(f.editors[0]->annotations().objects.size()==1);
}

void desktop_async_preview_retries_only_the_failed_piece() {
  enum class Outcome { recovered, persistent, reselected, edited, closed };
  for (bool windows : {false,true}) for (int failed : {0,1}) {
    for (auto outcome : {Outcome::recovered,Outcome::persistent,Outcome::reselected,
                         Outcome::edited,Outcome::closed}) {
      CleanTasks tasks;
      DesktopFixture f(windows,true,DesktopFixture::History::single,&tasks);
      tasks.drain();
      f.drag(0,{150,20},{780,240});
      tasks.drain();
      f.key(0,Qt::Key_3);
      f.drag(0,{220,70},{680,180});
      QApplication::processEvents();
      const auto plan=f.left.current_desktop_plan();
      HDRSHOT_CHECK(plan && plan->pieces.size()==2 && f.editors[0]->annotations().objects.size()==1);
      auto jobs=std::exchange(tasks.builds,{});
      HDRSHOT_CHECK(jobs.size()==2);
      for (std::size_t i=0;i<jobs.size();++i) {
        if (i==std::size_t(failed)) annotation_allocation_failure=AnnotationAllocationStage::clean_snapshot;
        jobs[i]();
        HDRSHOT_CHECK(annotation_allocation_failure==AnnotationAllocationStage::none);
      }
      for (auto& done:std::exchange(tasks.callbacks,{})) done();
      const auto& bad=*f.views[failed];
      const auto& good=*f.views[1-failed];
      const auto original=good.last->model.clean_content;
      HDRSHOT_CHECK(original && !original->owned.empty());
      HDRSHOT_CHECK(!bad.last->model.clean_content);
      HDRSHOT_CHECK(bad.last->model.selection.desktop_rect==plan->find(DisplayId{std::uint64_t(7+failed)})->source_px);
      HDRSHOT_CHECK(tasks.builds.size()==1);
      // Inspect the editor layer alone, away from handles and the crop outline.
      // Check the submitted underlay and the retry queue before any repaint.
      const auto temporary_ink=[&] {
        auto* editor=f.editors[failed];
        const QPoint at=failed ? (windows ? QPoint{108,190} : QPoint{90,158}) : QPoint{360,103};
        QImage image(editor->size(),QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        editor->render(&image,QPoint(),QRegion(),QWidget::DrawWindowBackground);
        for (int y=at.y()-5;y<=at.y()+5;++y) for (int x=at.x()-5;x<=at.x()+5;++x)
          if (qAlpha(image.pixel(x,y))) return true;
        return false;
      };
      HDRSHOT_CHECK(temporary_ink());
      if (outcome==Outcome::persistent) annotation_allocation_failure=AnnotationAllocationStage::clean_snapshot;
      for (auto& retry:std::exchange(tasks.builds,{})) retry();
      HDRSHOT_CHECK(annotation_allocation_failure==AnnotationAllocationStage::none);
      auto pending=std::exchange(tasks.callbacks,{});
      HDRSHOT_CHECK(pending.size()==1);
      if (outcome==Outcome::reselected) {
        f.key(0,Qt::Key_R);
        HDRSHOT_CHECK(f.left.current_desktop_plan()!=plan && f.left.current_desktop_plan()->pieces.size()==1);
      } else if (outcome==Outcome::edited) {
        f.left.findChild<QToolButton*>("actionUndo")->click();
        HDRSHOT_CHECK(f.left.current_desktop_plan()==plan && f.editors[0]->annotations().objects.empty());
      } else if (outcome==Outcome::closed) {
        f.left.findChild<QToolButton*>("actionCancel")->click();
        HDRSHOT_CHECK(!f.left.isVisible());
      }
      const int before=bad.frames;
      pending.front()();
      if (outcome==Outcome::reselected || outcome==Outcome::edited || outcome==Outcome::closed) {
        HDRSHOT_CHECK(bad.frames==before);
        tasks.drain();
        continue;
      }
      QApplication::processEvents();
      HDRSHOT_CHECK(tasks.builds.empty() && tasks.callbacks.empty());
      HDRSHOT_CHECK(good.last->model.clean_content==original);
      const auto clean=bad.last->model.clean_content;
      if (outcome==Outcome::persistent) {
        HDRSHOT_CHECK(!clean && temporary_ink());
      } else {
        HDRSHOT_CHECK(clean && clean->display_id==DisplayId{std::uint64_t(7+failed)} && !clean->owned.empty());
        HDRSHOT_CHECK(!temporary_ink());
      }
    }
  }
}

void escape_during_desktop_resize_keeps_capture_cancel() {
  for (bool via_host : {false, true}) {
    int finished = 0;
    DesktopFixture f(true, true);
    f.left.set_finished([&] { ++finished; });
    f.right.set_finished([&] { ++finished; });
    f.drag(0, {300, 40}, {700, 240});
    f.key(1, Qt::Key_1);
    f.drag(1, {100, 110}, {170, 180});
    f.key(1, Qt::Key_A);
    f.pointer(0, QEvent::MouseButtonPress, {300, 100});
    f.pointer(0, QEvent::MouseMove, {560, 100});
    HDRSHOT_CHECK(f.right.current_desktop_plan()->pieces.size() == 1);
    HDRSHOT_CHECK(f.editors[1]->annotations().selected_object_id.has_value());
    if (via_host) send_escape_to(&f.left);
    else send_escape_to(f.editors[0]);
    HDRSHOT_CHECK(finished == 1 && !f.exported);
  }
}

void desktop_resize_ends_magnifier_on_all_displays() {
  enum class Mode { ready, delayed, failed, card, failed_card, persistent };
  for (bool interrupted : {false,true}) for (auto mode : {Mode::ready,Mode::delayed,Mode::failed,
                                                         Mode::card,Mode::failed_card,Mode::persistent}) {
    CleanTasks tasks;
    DesktopFixture f(true,true,DesktopFixture::History::single,&tasks);
    const auto card=std::make_shared<HoverCard>();
    const bool use_card=mode==Mode::card || mode==Mode::failed_card || mode==Mode::persistent;
    if (use_card) {
      f.left.set_magnifier_card(std::make_shared<HoverCard>());
      f.right.set_magnifier_card(card);
    }
    tasks.drain();
    f.drag(0,{300,40},{700,240});
    f.key(1,Qt::Key_1);
    f.drag(1,{100,110},{170,180});
    f.key(1,Qt::Key_A);
    tasks.drain();
    const auto marks=f.editors[1]->annotations();
    HDRSHOT_CHECK(marks.objects.size()==1);
    f.pointer(0,QEvent::MouseButtonPress,{300,100});
    tasks.drain();
    f.pointer(0,QEvent::MouseMove,{560,100});
    if (mode==Mode::ready) tasks.drain();
    HDRSHOT_CHECK(!f.left.magnifier_preview().visible && f.right.magnifier_preview().visible);
    if (use_card) HDRSHOT_CHECK(!card->frames.empty());
    else HDRSHOT_CHECK(f.views[1]->last->model.magnifier.visible);
    const auto resized=f.right.current_desktop_plan();
    HDRSHOT_CHECK(resized && resized->pieces.size()==1);
    if (interrupted) {
      QEvent ungrab(QEvent::UngrabMouse);
      QApplication::sendEvent(f.editors[0],&ungrab);
    } else {
      // Same endpoint as the move. No further layout change is needed.
      f.pointer(0,QEvent::MouseButtonRelease,{560,100});
    }
    HDRSHOT_CHECK(!f.views[1]->last->model.magnifier.visible);
    if (use_card) HDRSHOT_CHECK(card->invalidated>card->frames.back().generation);
    if (mode==Mode::failed || mode==Mode::failed_card || mode==Mode::persistent) {
      QApplication::processEvents();
      const auto fail_one_build=[&] {
        HDRSHOT_CHECK(tasks.builds.size()==1);
        annotation_allocation_failure=AnnotationAllocationStage::clean_snapshot;
        auto job=std::move(tasks.builds.front());
        tasks.builds.clear();
        job();
        HDRSHOT_CHECK(annotation_allocation_failure==AnnotationAllocationStage::none);
        auto callbacks=std::move(tasks.callbacks);
        tasks.callbacks.clear();
        for (auto& callback:callbacks) callback();
      };
      fail_one_build();
      if (mode==Mode::persistent) {
        fail_one_build();
        HDRSHOT_CHECK(tasks.builds.empty());
      }
      tasks.drain();
      HDRSHOT_CHECK(f.editors[1]->findChild<QLabel*>("exportStatus")->isVisible());
      HDRSHOT_CHECK(!f.views[1]->last->model.magnifier.visible);
    }
    QApplication::processEvents();
    tasks.drain();
    HDRSHOT_CHECK(!f.left.magnifier_preview().visible && !f.right.magnifier_preview().visible);
    HDRSHOT_CHECK(!f.views[0]->last->model.magnifier.visible && !f.views[1]->last->model.magnifier.visible);
    HDRSHOT_CHECK(f.right.current_desktop_plan()==resized);
    const auto& model=f.views[1]->last->model;
    HDRSHOT_CHECK(resized->pieces.front().source_px==(PixelRect{90,60,210,300}));
    HDRSHOT_CHECK(model.selection.desktop_rect==resized->pieces.front().source_px);
    if (mode==Mode::persistent) HDRSHOT_CHECK(!model.clean_content);
    else HDRSHOT_CHECK(model.clean_content && !model.clean_content->owned.empty());
    HDRSHOT_CHECK(f.editors[1]->annotations().objects.size()==1 &&
                  f.editors[1]->annotations().objects[0].id==marks.objects[0].id);
    const auto visible=model.selection.desktop_rect;
    f.key(0,Qt::Key_Return);
    tasks.drain();
    HDRSHOT_CHECK(f.exported && f.exported->selection.desktop_rect==visible);
    HDRSHOT_CHECK(f.exported->clean_content && !f.exported->clean_content->owned.empty());
    // Grab the west edge below the selected rectangle's rotation band.
    f.drag(1,{72,249},{40,249});
    tasks.drain();
    HDRSHOT_CHECK(f.right.current_desktop_plan()->bounds.x==50);
    HDRSHOT_CHECK(f.views[1]->last->model.selection.desktop_rect==(PixelRect{50,60,250,300}));
  }
}

// Match the native underlay's physical -> global -> target-local forwarding.
// A coordinate ramp in GatedPixelSource makes the readback independently
// observable in the red and green labels after the sampler has settled.
void magnifier_forwarded_physical_edges() {
  test::TestInputPlatformAdapter input;
  for (double scale : {1.25, 1.5, 1.75, 2., 3.}) for (int origin : {0,-1920,1920,1919}) {
    QtOverlayHost host(std::make_unique<Window>(),{7},{1,{}},input);
    host.move(origin,-origin);
    host.resize(qRound(1000/scale),qRound(600/scale));
    auto card = std::make_shared<HoverCard>();
    host.set_magnifier_card(card);
    auto pixels = std::make_shared<GatedPixelSource>();
    pixels->block_first = false;
    host.activate_capture({magnifier_source(pixels,scale),{{1},{1},{31},9,1,0}},
                          std::make_shared<Presenter>(),std::make_shared<std::atomic<std::uint64_t>>(2));
    QApplication::processEvents();
    auto *editor = dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor);
    // Model an offset sibling receiving a grabbed move beyond its own bounds.
    // No system mouse grab or input is needed.
    QWidget child(&host);
    child.setGeometry(13, 17, 10, 10);
    child.setMouseTracking(true);
    const auto send = [&](double x, double y, QWidget *receiver = nullptr,
                          QEvent::Type type = QEvent::MouseMove, bool held = false) {
      const QPointF local(x/scale,y/scale);
      auto *target = receiver ? receiver : host.childAt(local.toPoint());
      if (!target) target = &host;
      const auto global = QPointF(host.mapToGlobal(QPoint{})) + local;
      QMouseEvent event(type,global-QPointF(target->mapToGlobal(QPoint{})),local,global,
                        type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                        held || target == &child ? Qt::LeftButton : Qt::NoButton,Qt::NoModifier);
      QApplication::sendEvent(target,&event);
    };
    const auto outside = [&](double x, double y) {
      const auto requests = host.magnifier_counters().requested;
      send(x,y,&child);
      HDRSHOT_CHECK(!host.magnifier_preview().visible && host.magnifier_counters().requested == requests);
    };
    const auto check_reading = [&](int x, int y) {
      const PixelPoint expected{x,y};
      HDRSHOT_CHECK(host.magnifier_preview().visible && host.magnifier_preview().center == expected);
      const auto values = host.findChildren<QLabel*>("magnifierScalarValue");
      HDRSHOT_CHECK(values.size() == 7);
      auto settled = [&] {
        return values[0]->text() == QString::number(x)+".0000" &&
               values[1]->text() == QString::number(y)+".0000";
      };
      QElapsedTimer timer;
      timer.start();
      while (!settled() && timer.elapsed() < 2000) {
        QApplication::processEvents();
        QThread::msleep(1);
      }
      HDRSHOT_CHECK(settled() && host.magnifier_preview().center == expected);
      HDRSHOT_CHECK(!card->frames.empty());
      const auto &image = card->frames.back().image;
      const auto &v = image.viewport;
      HDRSHOT_CHECK(image.center == expected && image.revision == host.magnifier_preview().revision);
      HDRSHOT_CHECK(magnifier_texel(image,{v.x+v.width/2,v.y+v.height/2}) == expected);
    };
    const auto check = [&](int x, int y, QWidget *target = nullptr) {
      card->frames.clear();
      const auto requests = host.magnifier_counters().requested;
      send(x,y,target);
      const PixelPoint expected{x,y};
      HDRSHOT_CHECK(host.magnifier_preview().visible && host.magnifier_preview().center == expected);
      send(x,y,target);
      HDRSHOT_CHECK(host.magnifier_counters().requested == requests + 1);
      check_reading(x,y);
    };
    outside(-.25,30);
    check(0,0);
    check(61,100,editor);
    check(62,100,editor);
    check(998,100);
    check(999,100);
    outside(1000,100);
    check(150,599,&host);
    outside(150,600);
    check(999,599,&child);
    outside(50,-.25);
    check(0,599);
    send(32.-.001,32.-.001);
    HDRSHOT_CHECK(host.magnifier_preview().center == (PixelPoint{31,31}));
    check(32,32);
    // Press handling runs after the editor updates its selection. A newer
    // drag must win, even if its pixel was already displayed and deduped.
    check(61,100);
    const auto before = host.magnifier_counters().requested;
    send(62,100,editor,QEvent::MouseButtonPress,true);
    if (origin == 1920) send(177,190,editor,QEvent::MouseMove,true);
    if (origin == -1920) send(61,100,editor,QEvent::MouseMove,true);
    QApplication::processEvents();
    if (origin == 1920) check_reading(177,190);
    else if (origin == -1920) check_reading(61,100);
    else check_reading(62,100);
    HDRSHOT_CHECK(host.magnifier_counters().requested == before + (origin == -1920 ? 0u : 1u));
    send(300,220,editor,QEvent::MouseButtonRelease);
    QApplication::processEvents();
    HDRSHOT_CHECK(!editor->selection().desktop_rect.empty() && !host.magnifier_preview().visible);
  }
}

void magnifier_host_zoom_and_edges() {
  test::TestInputPlatformAdapter input;
  for (double scale : {1., 1.25, 1.5, 1.75, 2.}) for (int zoom : {4,8,12,16})
    for (PixelSize size : {PixelSize{1000,600}, PixelSize{477,501}, PixelSize{341,420}}) {
      auto native = std::make_unique<Window>();
      auto *window = native.get();
      QtOverlayHost host(std::move(native),{7},{1,{}},input);
      host.resize(qRound(size.width/scale), qRound(size.height/scale));
      SettingsSnapshot settings;
      auto& defaults = settings.analysis_defaults;
      defaults.magnifier_zoom = zoom;
      if (size.width == 477) defaults.magnifier.selected.fill(true);
      if (size.width == 341) {
        defaults.magnifier.selected[1] = true;
        defaults.magnifier.selected[5] = true;
      }
      host.set_export_requested({},settings);
      auto card = std::make_shared<HoverCard>();
      host.set_magnifier_card(card);
      auto frozen = std::make_shared<FrozenDesktop>();
      frozen->frame_id = {31};
      frozen->display_generation = 9;
      CanonicalFrameSegment segment;
      segment.display_id = {7};
      segment.size_px = size;
      segment.desktop_frame_points = {0,0,size.width/scale,size.height/scale};
      segment.point_pixel_scale = scale;
      segment.encoding = {ColorPrimaries::display_p3,TransferFunction::linear,AlphaMode::opaque,0};
      segment.rgba_float.assign(std::size_t(size.width*size.height)*4, .5F);
      frozen->canonical_segments.push_back(std::move(segment));
      host.activate_capture({frozen,{{1},{1},{31},9,1,0}},std::make_shared<Presenter>(),
                            std::make_shared<std::atomic<std::uint64_t>>(2));
      auto *editor = host.findChild<QWidget*>("overlayEditor");
      auto *panel = dynamic_cast<CaptureMagnifierPanel*>(host.findChild<QWidget*>("captureMagnifierPanel"));
      HDRSHOT_CHECK(editor && panel);
      const auto screen = editor->rect();
      const auto backing = host.devicePixelRatioF();
      // A native top-level window may round outwards at fractional DPR.
      // Exercise all four sampleable corners, then any extra edge separately.
      const auto sampleable = screen.intersected(
          QRect(0, 0, qCeil(size.width / scale), qCeil(size.height / scale)));
      const auto move_to = [&](QPoint point) {
        QMouseEvent move(QEvent::MouseMove,point,point,editor->mapToGlobal(point),
                         Qt::NoButton,Qt::NoButton,Qt::NoModifier);
        QApplication::sendEvent(editor,&move);
      };
      for (auto point : {sampleable.topLeft(), sampleable.bottomRight(), sampleable.topRight(),
                         sampleable.bottomLeft(), sampleable.center()}) {
        move_to(point);
        const auto rect = window->card_rect;
        HDRSHOT_CHECK(!card->frames.empty() && screen.contains(rect));
        HDRSHOT_CHECK(rect == panel->geometry() && rect.height() >= rect.width()+28);
        HDRSHOT_CHECK(rect.height() <= screen.height()-8);
        const auto &first = card->frames.front(), &last = card->frames.back();
        HDRSHOT_CHECK(first.size_px == last.size_px && first.generation == last.generation);
        HDRSHOT_CHECK(qRound(rect.x()*backing) + last.size_px.width <= qRound(size.width/scale*backing));
        HDRSHOT_CHECK(qRound(rect.y()*backing) + last.size_px.height <= qRound(size.height/scale*backing));
        auto preview = host.magnifier_preview();
        HDRSHOT_CHECK(valid_magnifier_preview(preview,size) && preview.visible && preview.zoom == zoom);
        HDRSHOT_CHECK(preview.center == (PixelPoint{int(std::floor(point.x()*scale)),
                                                    int(std::floor(point.y()*scale))}));
        HDRSHOT_CHECK(preview.viewport.width == preview.viewport.height);
        HDRSHOT_CHECK(rect.width() == qCeil(preview.viewport.width/scale));
        if (size.width == 1000) {
          const int nominal = magnifier_odd_pixels(int(220*scale),zoom)*zoom;
          HDRSHOT_CHECK(rect.width() >= panel->minimum_grid_width());
          // The host may have grown the panel for a wider system font.
          auto *number = panel->findChild<QLabel*>("magnifierScalarValue");
          auto *channel = panel->findChild<QLabel*>("magnifierChannel");
          HDRSHOT_CHECK(number && channel);
          HDRSHOT_CHECK(number->geometry().right() - channel->geometry().right() == 7);
          check_label_ink(number, backing, 7, number->text());
          HDRSHOT_CHECK(preview.viewport.width == nominal ||
                        (preview.viewport.width > nominal &&
                         qCeil((preview.viewport.width-2*zoom)/scale) < panel->minimum_grid_width()));
        }
        const auto &v = last.image.viewport;
        HDRSHOT_CHECK(v.x == 0 && v.y == qRound(28*backing) && v.width == v.height);
        HDRSHOT_CHECK(v.width <= preview.viewport.width && last.image.center == preview.center);
        auto local = last.image;
        local.center = {};
        HDRSHOT_CHECK(valid_magnifier_preview(local,last.size_px));
        HDRSHOT_CHECK(magnifier_texel(last.image,{v.width/2,v.y+v.height/2}) == preview.center);
      }
      for (auto point : {screen.bottomRight(), screen.topRight(), screen.bottomLeft()}) {
        if (sampleable.contains(point)) continue;
        move_to(sampleable.center());
        HDRSHOT_CHECK(host.magnifier_preview().visible);
        move_to(point);
        HDRSHOT_CHECK(!host.magnifier_preview().visible);
      }
    }
}

void async_clean_uses_latest_window_hover() {
  for (int scenario = 0; scenario < 5; ++scenario) {
    test::TestInputPlatformAdapter input;
    CleanTasks tasks;
    QtOverlayHost host(std::make_unique<Window>(), {7}, {1, {}}, input);
    host.resize(500, 300);
    auto source = std::make_shared<FrozenDesktop>();
    source->frame_id = {3}; source->display_generation = 9;
    CanonicalFrameSegment segment;
    segment.display_id = {7}; segment.size_px = {500, 300}; segment.point_pixel_scale = 1;
    segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear, AlphaMode::opaque, 0};
    segment.rgba_float.assign(500 * 300 * 4, .5F);
    source->canonical_segments.push_back(std::move(segment));
    auto windows = std::make_shared<WindowSnapshot>();
    windows->candidates = {{1, {7}, {0, 0, 200, 300}, 0},
                           {2, {7}, {200, 0, 200, 300}, 1}};
    auto presenter = std::make_shared<Presenter>();
    auto card = std::make_shared<HoverCard>();
    host.set_background_clean_composition(tasks, std::make_shared<CpuCleanComposition>());
    host.set_annotation_preview_optimization(true);
    host.set_magnifier_card(card);
    host.activate_capture({source, {{1}, {1}, {3}, 9, 1, 0}, windows}, presenter,
                          std::make_shared<std::atomic<std::uint64_t>>(2));
    auto* editor = dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
    HDRSHOT_CHECK(editor && tasks.builds.size() == 1 && tasks.callbacks.empty());
    auto build = std::move(tasks.builds.front()); tasks.builds.clear(); build();
    HDRSHOT_CHECK(tasks.callbacks.size() == 1 && tasks.builds.empty());
    auto callback = std::move(tasks.callbacks.front()); tasks.callbacks.clear();
    const auto builds = tasks.build_count, callbacks = tasks.callback_count;
    const auto move = [&](QPointF p) {
      QMouseEvent event(QEvent::MouseMove, p, p, QPointF(editor->mapToGlobal(p.toPoint())),
                        Qt::NoButton, Qt::NoButton, Qt::NoModifier);
      QApplication::sendEvent(editor, &event);
    };
    if (scenario == 4) callback();
    move({100, 100});
    if (scenario == 1 || scenario == 3) move({250, 100});
    if (scenario == 2) move({450, 100});
    if (scenario == 3) move({100, 100});
    const auto expected = editor->initial_highlight();
    const auto expected_rect = scenario == 1 ? PixelRect{200, 0, 200, 300} :
                               scenario == 2 ? PixelRect{} : PixelRect{0, 0, 200, 300};
    HDRSHOT_CHECK(expected.rect == expected_rect);
    HDRSHOT_CHECK(expected.kind == (scenario == 2 ? PreviewHighlightKind::none :
                                                   PreviewHighlightKind::window_candidate));
    HDRSHOT_CHECK(tasks.builds.empty() && tasks.callbacks.empty());
    HDRSHOT_CHECK(tasks.build_count == builds && tasks.callback_count == callbacks);
    const int before = presenter->frames;
    if (scenario != 4) {
      HDRSHOT_CHECK(before == 0);
      callback();
      HDRSHOT_CHECK(presenter->frames == before + 1);
    }
    HDRSHOT_CHECK(presenter->last && presenter->last->model.clean_content);
    HDRSHOT_CHECK(presenter->last->model.initial_highlight == expected);
    HDRSHOT_CHECK(presenter->last->model.selection.desktop_rect.empty());
    HDRSHOT_CHECK(tasks.builds.empty() && tasks.callbacks.empty());
    if (scenario == 0 || scenario == 4) {
      const int backgrounds = presenter->frames;
      const auto card_count = card->frames.size();
      move({101, 100});
      HDRSHOT_CHECK(card->frames.size() > card_count);
      HDRSHOT_CHECK(card->frames.back().image.center == (PixelPoint{101, 100}));
      HDRSHOT_CHECK(presenter->frames == backgrounds);
      move({250, 100});
      HDRSHOT_CHECK(presenter->last->model.initial_highlight == editor->initial_highlight());
      HDRSHOT_CHECK(editor->initial_highlight().rect == (PixelRect{200, 0, 200, 300}));
      move({100, 100});
      HDRSHOT_CHECK(presenter->last->model.initial_highlight == editor->initial_highlight());
      HDRSHOT_CHECK(editor->initial_highlight().rect == (PixelRect{0, 0, 200, 300}));
      HDRSHOT_CHECK(presenter->frames == backgrounds + 2);
      HDRSHOT_CHECK(tasks.builds.empty() && tasks.callbacks.empty());
      HDRSHOT_CHECK(tasks.build_count == builds && tasks.callback_count == callbacks);
    }
  }
}
// Deterministic scheduling: a newer input arrives before the old build
// callback.
void continuous_annotation_results_publish_within_their_gesture(
    const char *tool) {
  test::TestInputPlatformAdapter input;
  CleanTasks tasks;
  QtOverlayHost host(std::make_unique<Window>(), {7}, {1, {0, 0, 500, 300}},
                     input);
  host.resize(500, 300);
  auto source = std::make_shared<FrozenDesktop>();
  source->frame_id = {3};
  source->display_generation = 9;
  CanonicalFrameSegment segment;
  segment.display_id = {7};
  segment.size_px = {500, 300};
  segment.encoding = {ColorPrimaries::display_p3, TransferFunction::linear,
                      AlphaMode::opaque, 0};
  segment.rgba_float.assign(500 * 300 * 4, .5F);
  source->canonical_segments.push_back(std::move(segment));
  auto presenter = std::make_shared<Presenter>();
  host.set_background_clean_composition(
      tasks, std::make_shared<CpuCleanComposition>());
  host.set_annotation_preview_optimization(true);
  host.activate_capture({source, {{1}, {1}, {3}, 9, 1, 0}}, presenter,
                        std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();
  tasks.drain();
  auto* editor = dynamic_cast<OverlayEditorWidget*>(
      host.findChild<QWidget*>("overlayEditor"));
  HDRSHOT_CHECK(editor);
  const auto mouse = [&](QEvent::Type type, QPointF point) {
    QMouseEvent e(
        type, point, point,
        type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
        type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,
        Qt::NoModifier);
    QApplication::sendEvent(editor, &e);
  };
  const auto build = [&] {
    auto work = std::move(tasks.builds);
    tasks.builds.clear();
    for (auto& f : work) f();
  };
  const auto publish = [&] {
    auto work = std::move(tasks.callbacks);
    tasks.callbacks.clear();
    for (auto& f : work) f();
  };
  host.findChild<QToolButton *>(tool)->click();
  mouse(QEvent::MouseButtonPress, {60, 60});
  mouse(QEvent::MouseMove, {130, 100});
  QApplication::processEvents();
  const auto before = presenter->frames;
  for (int i = 0; i < 8; ++i) {
    build();
    mouse(QEvent::MouseMove, {double(150 + i * 20), double(110 + i * 8)});
    QApplication::processEvents();
    publish();
    HDRSHOT_CHECK(presenter->frames == before + i + 1);
    HDRSHOT_CHECK(!presenter->last->model.clean_content->owned.empty());
  }
  // Reverse callback order: older same-gesture completion cannot replace newer.
  build();
  mouse(QEvent::MouseMove, {340, 200});
  QApplication::processEvents();
  build();
  const auto previous = presenter->frames;
  std::reverse(tasks.callbacks.begin(), tasks.callbacks.end());
  publish();
  HDRSHOT_CHECK(presenter->frames == previous + 1);
  // Interrupt with unchanged document revision: old transient result is
  // invalid.
  mouse(QEvent::MouseMove, {360, 220});
  QApplication::processEvents();
  build();
  const auto epoch = editor->annotation_preview_epoch();
  editor->interrupt_pointer_gesture();
  HDRSHOT_CHECK(editor->annotation_preview_epoch() > epoch);
  const auto stopped = presenter->frames;
  publish();
  HDRSHOT_CHECK(presenter->frames == stopped);
  tasks.drain();
  HDRSHOT_CHECK(presenter->last->model.clean_content->owned.empty());
  // A new gesture in the same uncommitted document is a separate epoch.
  mouse(QEvent::MouseButtonPress, {60, 60});
  mouse(QEvent::MouseMove, {150, 120});
  QApplication::processEvents();
  build();
  if (std::string(tool) == "toolBrush")
    editor->interrupt_pointer_gesture();
  mouse(QEvent::MouseButtonPress, {80, 70});
  const auto restarted = presenter->frames;
  publish();
  HDRSHOT_CHECK(presenter->frames == restarted);
  mouse(QEvent::MouseButtonRelease, {380, 230});
  tasks.drain();
  HDRSHOT_CHECK(editor->annotations().objects.size() == 1);
  HDRSHOT_CHECK(presenter->last->model.annotation_document.revision ==
                editor->annotations().revision);
  HDRSHOT_CHECK(!presenter->last->model.clean_content->owned.empty());
  if (std::string(tool) == "toolBrush") {
    const auto &object = editor->annotations().objects.front();
    HDRSHOT_CHECK(object.kind == AnnotationKind::brush);
    HDRSHOT_CHECK(object.brush_geometry->path->points.back() ==
                  (StrokePoint{380, 230}));
    // Hover-only cursor updates must not schedule another clean task.
    const auto builds = tasks.builds.size();
    const auto frames = presenter->frames;
    for (int i = 0; i < 20; ++i) {
      mouse(QEvent::MouseMove, {double(200 + i), 150});
      QApplication::processEvents();
    }
    HDRSHOT_CHECK(tasks.builds.size() == builds);
    HDRSHOT_CHECK(presenter->frames == frames);
  }
}

void background_publication_ignores_old_document_and_closed_host() {
  test::TestInputPlatformAdapter input;CleanTasks tasks;
  QtOverlayHost host(std::make_unique<Window>(),{7},{1,{0,0,500,300}},input);host.resize(500,300);
  auto source=std::make_shared<FrozenDesktop>();source->frame_id={3};source->display_generation=9;
  CanonicalFrameSegment segment;segment.display_id={7};segment.size_px={500,300};
  segment.encoding={ColorPrimaries::display_p3,TransferFunction::linear,AlphaMode::opaque,0};
  segment.rgba_float.assign(500*300*4,.5F);source->canonical_segments.push_back(std::move(segment));
  auto presenter=std::make_shared<Presenter>();
  host.set_background_clean_composition(tasks,std::make_shared<CpuCleanComposition>());
  host.set_annotation_preview_optimization(true);
  host.activate_capture({source,{{1},{1},{3},9,1,0}},presenter,std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();tasks.drain();
  auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));HDRSHOT_CHECK(editor);
  const auto draw=[&] {
    host.findChild<QToolButton*>("toolRectangle")->click();
    QMouseEvent press(QEvent::MouseButtonPress,QPointF(80,80),QPointF(80,80),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease,QPointF(200,180),QPointF(200,180),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(editor,&press);QApplication::sendEvent(editor,&release);
  };
  const auto build_only=[&] {auto builds=std::move(tasks.builds);tasks.builds.clear();for(auto& task:builds)task();};
  draw();HDRSHOT_CHECK(editor->annotations().objects.size()==1);build_only();
  HDRSHOT_CHECK(!tasks.callbacks.empty()); // Old nonempty composition ready, unpublished.
  host.findChild<QToolButton*>("actionUndo")->click();
  const auto revision=editor->annotations().revision;HDRSHOT_CHECK(editor->annotations().objects.empty());
  build_only();tasks.drain(); // Publish newest first, then the old success.
  HDRSHOT_CHECK(presenter->last->model.annotation_document.revision==revision);
  HDRSHOT_CHECK(presenter->last->model.clean_content && presenter->last->model.clean_content->owned.empty());
  draw();build_only();const auto before=presenter->frames;
  host.findChild<QToolButton*>("actionCancel")->click();
  tasks.drain();HDRSHOT_CHECK(!host.isVisible() && presenter->frames==before);
}
void card_geometry_content_and_late_callbacks_are_separate() {
  struct Card final : MagnifierCardPresenterPort {
    std::vector<MagnifierCardFrame> frames;
    std::vector<Completion> callbacks;
    void present_card(MagnifierCardFrame f,Completion c) override {frames.push_back(std::move(f));callbacks.push_back(std::move(c));}
    void invalidate_card(std::uint64_t) override {}
  };
  test::TestInputPlatformAdapter input;
  auto native=std::make_unique<Window>();auto* window=native.get();
  QtOverlayHost host(std::move(native),{7},{1,{}},input);host.resize(1000,600);
  auto card=std::make_shared<Card>();auto preview=std::make_shared<Presenter>();host.set_magnifier_card(card);
  auto pixels=std::make_shared<GatedPixelSource>();pixels->block_first=false;
  host.activate_capture({magnifier_source(pixels),{{1},{1},{31},9,1,0}},preview,std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();
  auto* editor=host.findChild<QWidget*>("overlayEditor");HDRSHOT_CHECK(editor);
  const auto move=[&](int x,int y) {
    const QPointF at(x,y);QMouseEvent event(QEvent::MouseMove,at,at,QPointF(editor->mapToGlobal(at.toPoint())),Qt::NoButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(editor,&event);
  };
  move(123,87);QApplication::processEvents();
  auto* panel=host.findChild<QWidget*>("captureMagnifierPanel");HDRSHOT_CHECK(panel && !panel->isVisible());
  // A neutral edge cannot catch an R/B swap. Paint a test-only RGB marker
  // over the coordinate bar and verify both in the uploaded frame.
  QWidget marker(panel);
  marker.setGeometry(1, 1, 6, 6);
  auto marker_palette = marker.palette();
  marker_palette.setColor(QPalette::Window, QColor("#bbc2cc"));
  marker.setPalette(marker_palette);
  marker.setAutoFillBackground(true);
  marker.show();
  const int backgrounds=preview->frames;const int moves=window->card_moves;
  for(int i=0;i<30;++i)move(130+i,90+i);
  HDRSHOT_CHECK(window->card_moves==moves+30 && window->card_shows==0);
  HDRSHOT_CHECK(preview->frames==backgrounds && !preview->last->model.magnifier.visible);
  const auto geometry=window->card_rect;
  const auto& frame=card->frames.back();
  HDRSHOT_CHECK(frame.image.center==(PixelPoint{159,119}));
  HDRSHOT_CHECK(frame.ui_rgba.size()==std::size_t(frame.size_px.width)*frame.size_px.height*4);
  HDRSHOT_CHECK(frame.image.viewport.x==0 && frame.image.viewport.y>0);
  const auto center=(std::size_t(frame.image.viewport.y+frame.image.viewport.height/2)*
      std::size_t(frame.size_px.width)+std::size_t(frame.image.viewport.width/2))*4;
  HDRSHOT_CHECK(frame.ui_rgba[center+3]==0); // Native HDR image must remain uncovered.
  bool rgba_marker=false, neutral_edge=false;
  for(std::size_t i=0;i<frame.ui_rgba.size();i+=4) {
    rgba_marker |= frame.ui_rgba[i]==0xbb && frame.ui_rgba[i+1]==0xc2 &&
        frame.ui_rgba[i+2]==0xcc && frame.ui_rgba[i+3]==255;
    neutral_edge |= frame.ui_rgba[i]==0xc1 && frame.ui_rgba[i+1]==0xc1 &&
        frame.ui_rgba[i+2]==0xc1 && frame.ui_rgba[i+3]==255;
  }
  HDRSHOT_CHECK(rgba_marker && neutral_edge);
  auto local=frame.image;local.center={0,0};HDRSHOT_CHECK(valid_magnifier_preview(local,frame.size_px));
  // The event loop may deliver another sample and reallocate both vectors.
  // Save the completion and revision of the same frame before pumping it.
  const auto late_callback = card->callbacks.back();
  const auto late_revision = frame.revision;
  // An older complete frame can show at the latest geometry, without moving it.
  card->callbacks.front()(Result<std::uint64_t,Error>::success(card->frames.front().revision));
  QApplication::processEvents();HDRSHOT_CHECK(window->card_rect==geometry && window->card_shows>0);
  host.set_system_dialog_active(true);const auto shows=window->card_shows;
  late_callback(Result<std::uint64_t,Error>::success(late_revision));
  QApplication::processEvents();HDRSHOT_CHECK(window->card_shows==shows && !host.magnifier_preview().visible);
}
void panel_reuses_controls_and_invalidates_layout_and_theme() {
  QWidget parent;CaptureMagnifierPanel panel(&parent);MagnifierReadings fields;
  panel.resize(216,700);panel.show_sample({1,2},{},fields,216,8,false);
  const auto values=panel.findChildren<QLabel*>("magnifierScalarValue");HDRSHOT_CHECK(!values.empty());
  QPointer<QLabel> first=values.front();
  panel.show_sample({2,3},magnifier_readout({.5,.5,.5},203,false),fields,216,8,false);
  HDRSHOT_CHECK(panel.findChildren<QLabel*>("magnifierScalarValue")==values);
  HDRSHOT_CHECK(values.front()->text()!="--");
  fields.selected.fill(true);panel.show_sample({2,3},{},fields,216,8,false);
  HDRSHOT_CHECK(!first);const auto headings=panel.findChildren<QLabel*>("magnifierGroupHeading");
  HDRSHOT_CHECK(!headings.empty());
  panel.resize(180,900);auto font=panel.font();font.setPointSize(17);panel.setFont(font);
  auto palette=panel.palette();palette.setColor(QPalette::Window,QColor("#101010"));panel.setPalette(palette);
  panel.show_sample({4,5},{},fields,180,16,false);
  HDRSHOT_CHECK(panel.findChildren<QLabel*>("magnifierGroupHeading")==headings);
  HDRSHOT_CHECK(headings.front()->height()>=19 && headings.front()->font().pointSizeF()>=16);
  QImage image(panel.size(),QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);panel.render(&image);
  const auto check_palette = [&](QColor title, QColor rule, QColor text, QColor channel) {
    auto *grid = panel.findChild<QWidget*>("captureMagnifierReadings");
    HDRSHOT_CHECK(grid);
    const int y = grid->y();
    HDRSHOT_CHECK(image.pixelColor(1, y) == title);
    HDRSHOT_CHECK(image.pixelColor(1, y + headings.front()->height()) == rule);
    HDRSHOT_CHECK(grid->palette().color(QPalette::WindowText) == text);
    HDRSHOT_CHECK(grid->palette().color(QPalette::Text) == channel);
    HDRSHOT_CHECK(grid->palette().color(QPalette::Window) == image.pixelColor(1, 1));
  };
  HDRSHOT_CHECK(image.pixelColor(1,1)==QColor("#282828"));
  check_palette(QColor("#393939"), QColor("#4f4f4f"), QColor("#ececec"), QColor("#c6c6c6"));
  palette.setColor(QPalette::Window,QColor("#eeeeee"));panel.setPalette(palette);
  panel.show_sample({4,5},{},fields,180,16,false);panel.render(&image);
  HDRSHOT_CHECK(image.pixelColor(1,1)==QColor("#fafafa"));
  check_palette(QColor("#eaeaea"), QColor("#cccccc"), QColor("#252525"), QColor("#5c5c5c"));
}
void pending_text_exports_final_clean_revision_without_present_completion(bool analyze = false, bool background = false, bool pin = false) {
  test::TestInputPlatformAdapter input;
  auto native = std::make_unique<Window>();
  auto* window = native.get();
  QtOverlayHost host(std::move(native),{7},{1,{0,0,500,300}},input);
  host.resize(500,300);
  auto source=std::make_shared<FrozenDesktop>();source->frame_id={3};source->display_generation=9;
  CanonicalFrameSegment segment;segment.display_id={7};segment.size_px={500,300};
  segment.encoding={ColorPrimaries::display_p3,TransferFunction::linear,AlphaMode::opaque,0};
  segment.rgba_float.assign(500*300*4,2.0F);source->canonical_segments.push_back(std::move(segment));
  auto text=std::make_shared<CountingText>();auto presenter=std::make_shared<DeferredPresenter>();
  CleanTasks tasks;
  host.set_text_rasterizer(text,"fixture");
  if (background) {
    host.set_background_clean_composition(
        tasks, std::make_shared<CpuCleanComposition>());
    host.set_annotation_preview_optimization(true);
  } else
    host.set_clean_composition(std::make_shared<CpuCleanComposition>());
  std::optional<ExportSnapshot> accepted; int export_count=0;
  host.set_export_requested([&](UiCommand,ExportSnapshot snapshot,auto done,QWidget *) {
    accepted=std::move(snapshot);++export_count;
    ExportReceipt receipt;receipt.destination=UserCancelled{};
    done(Result<ExportReceipt,Error>::success(receipt));return false;
  },SettingsSnapshot{});
  auto prepare_action = [&](ExportSnapshot snapshot,QtOverlayHost::AnalysisCompleted done) {
    accepted=std::move(snapshot);++export_count;
    done(Result<bool,Error>::failure({ErrorCode::presenter_failed,"fixture",Retryability::same_input,{}}));
  };
  if(analyze) host.set_analysis_requested(prepare_action);
  if(pin) host.set_pin_requested(prepare_action);
  host.activate_capture({source,{{1},{1},{3},9,1,0}},presenter,std::make_shared<std::atomic<std::uint64_t>>(2));
  QApplication::processEvents();
  auto* editor=dynamic_cast<OverlayEditorWidget*>(host.findChild<QWidget*>("overlayEditor"));
  HDRSHOT_CHECK(editor!=nullptr);
  HDRSHOT_CHECK(window->text_requests == 0);
  host.findChild<QToolButton*>("toolText")->click();
  HDRSHOT_CHECK(window->text_requests > 0 && window->text_editor_requests == 0);
  QMouseEvent press(QEvent::MouseButtonPress,QPointF(80,80),QPointF(80,80),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);
  QApplication::sendEvent(editor,&press);
  QMouseEvent release(QEvent::MouseButtonRelease,QPointF(150,110),QPointF(150,110),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);
  QApplication::sendEvent(editor,&release);
  auto* field=host.findChild<QLineEdit*>("annotationTextEditor");HDRSHOT_CHECK(field!=nullptr);
  HDRSHOT_CHECK(window->text_editor_requests > 0);
  field->setText("final text");
  HDRSHOT_CHECK(text->calls==0);
  host.findChild<QToolButton*>(pin ? "actionPinScreenshot" : analyze ? "actionAnalyze" : "actionCopy")->click();
  if(background) {HDRSHOT_CHECK(!accepted && !editor->isEnabled());tasks.drain();}
  HDRSHOT_CHECK(accepted.has_value() && text->calls==1);
  HDRSHOT_CHECK(accepted->annotations.objects.size()==1 && accepted->clean_content!=nullptr);
  HDRSHOT_CHECK(accepted->clean_document_revision==accepted->annotations.revision);
  HDRSHOT_CHECK(!accepted->clean_content->owned.empty());
  const auto content=accepted->clean_content;
  host.findChild<QToolButton*>(pin ? "actionPinScreenshot" : analyze ? "actionAnalyze" : "actionCopy")->click();
  if(background) tasks.drain();
  HDRSHOT_CHECK(accepted->clean_content==content && text->calls==1 && export_count==2);
  HDRSHOT_CHECK(window->analyzer_handoffs.empty());
  // Every screen refresh is still pending; export nevertheless owns final content.
  HDRSHOT_CHECK(!presenter->completions.empty());
  if(analyze || pin) {
    HDRSHOT_CHECK(host.isVisible() && editor->isEnabled());
    int finished=0;
    QtOverlayHost::AnalysisCompleted done;
    host.set_finished([&] { ++finished; });
    auto deferred = [&](ExportSnapshot,QtOverlayHost::AnalysisCompleted callback) { done=std::move(callback); };
    if(pin) host.set_pin_requested(deferred); else host.set_analysis_requested(deferred);
    host.findChild<QToolButton*>(pin ? "actionPinScreenshot" : "actionAnalyze")->click();
    HDRSHOT_CHECK(finished==0 && !editor->isEnabled());
    if(background) tasks.drain();
    HDRSHOT_CHECK(window->analyzer_handoffs.empty());
    done(Result<bool,Error>::success(true));
    HDRSHOT_CHECK(finished==1 && !host.isVisible());
    HDRSHOT_CHECK(window->visible_at_finish && window->analyzer_handoffs == std::vector<bool>{analyze});
    done(Result<bool,Error>::success(true));
    HDRSHOT_CHECK(finished == 1 && window->analyzer_handoffs.size() == 1);
  } else {
    HDRSHOT_CHECK(editor->annotations().selected_object_id.has_value());
    send_escape_to(&host);
    HDRSHOT_CHECK(host.isVisible() && !editor->annotations().selected_object_id);
    HDRSHOT_CHECK(editor->annotations().objects == accepted->annotations.objects && export_count == 2);
    HDRSHOT_CHECK(window->analyzer_handoffs.empty());
    send_escape_to(&host, false, QEvent::KeyRelease);
    send_escape_to(&host);
    HDRSHOT_CHECK(!host.isVisible() && window->visible_at_finish);
    HDRSHOT_CHECK(window->analyzer_handoffs == std::vector<bool>{false});
  }
}

}
int main(int argc, char** argv) {
  QApplication app(argc, argv);
  hdrshot::QtUiLanguageRuntime language_runtime;
  const bool english = app.arguments().contains("--english-language-regression");
  const auto language = english ? hdrshot::UiLanguage::english : hdrshot::UiLanguage::simplified_chinese;
  const auto initialization = language_runtime.initialize(app, language, [=] { return language; });
  HDRSHOT_CHECK(initialization && initialization.value().active_language == language &&
                !initialization.value().catalog_error);
  if(app.arguments().contains("--magnifier-native-raster")) {
#ifdef Q_OS_MACOS
    if(QApplication::platformName()!="cocoa" ||
        QByteArray(app.style()->metaObject()->className())!="QMacStyle") {
      std::fprintf(stderr,"Native raster regression requires cocoa and QMacStyle\n");
      return 1;
    }
    static int context_warnings=0;
    const auto previous=qInstallMessageHandler([](QtMsgType type,const QMessageLogContext& context,const QString& message) {
      if(QByteArray(context.category)=="qt.widgets.styles.macos" &&
          message.contains("invalid (nullptr) graphics context")) ++context_warnings;
      std::fprintf(stderr,"%s: %s\n",context.category,qPrintable(message));
      if(type==QtFatalMsg) std::abort();
    });
#elif defined(Q_OS_WIN)
    if (QApplication::platformName() != "windows") {
      std::fprintf(stderr, "Native raster regression requires the windows platform plugin\n");
      return 1;
    }
#else
    std::fprintf(stderr, "No native magnifier raster fixture for this platform\n");
    return 1;
#endif
    const auto result=hdrshot::test::run({
      {"native magnifier titles, channels and grid boundaries", magnifier_grid_headings_and_columns},
      {"native stacked channel and number ink margins", magnifier_stacked_ink_margins},
      {"native fixed geometry and unclipped number glyphs", magnifier_fixed_geometry_and_number_ink},
      {"native physical pixel forwarding and settled readings", magnifier_forwarded_physical_edges},
      {"native zoom, small displays and screen edges", magnifier_host_zoom_and_edges},
      {"native card raster and straight RGBA payload",card_geometry_content_and_late_callbacks_are_separate},
      {"native labels, separator and theme refresh",panel_reuses_controls_and_invalidates_layout_and_theme}});
#ifdef Q_OS_MACOS
    qInstallMessageHandler(previous);
    std::printf("platform=cocoa style=QMacStyle dpr=%.2f invalid_context_warnings=%d\n",
        app.devicePixelRatio(),context_warnings);
    return result || context_warnings ? 1 : 0;
#else
    return result;
#endif
  }
  const auto screenshot=qEnvironmentVariable("HDRSHOT_MAGNIFIER_SCREENSHOT");
  if(!screenshot.isEmpty()){
    if(qEnvironmentVariableIsSet("HDRSHOT_MAGNIFIER_DARK")){auto pal=app.palette();pal.setColor(QPalette::Window,QColor("#25282d"));pal.setColor(QPalette::WindowText,Qt::white);app.setPalette(pal);}
    else if(qEnvironmentVariableIsSet("HDRSHOT_MAGNIFIER_LIGHT")){auto pal=app.palette();pal.setColor(QPalette::Window,QColor("#efefef"));pal.setColor(QPalette::WindowText,Qt::black);app.setPalette(pal);}
    QWidget parent;CaptureMagnifierPanel panel(&parent);MagnifierReadings fields;
    if(qEnvironmentVariableIsSet("HDRSHOT_MAGNIFIER_ALL"))fields.selected.fill(true);
    if(qEnvironmentVariableIsSet("HDRSHOT_MAGNIFIER_SRGB_ONLY")){fields.selected.fill(false);fields.selected[9]=true;}
    panel.resize(216,CaptureMagnifierPanel::header_height()+216+panel.text_height(fields,216));
    analysis::Rgb rgb{.5,.3,.1};const auto rgb_path=qEnvironmentVariable("HDRSHOT_MAGNIFIER_NATIVE_RGB");if(!rgb_path.isEmpty()){std::ifstream file(rgb_path.toStdString());for(auto& c:rgb)file>>c;HDRSHOT_CHECK(file.good());}
    panel.show_sample({159,240},magnifier_readout(rgb,203,false),fields,216,8);
    parent.resize(panel.size());parent.show();QApplication::processEvents();
    std::printf("magnifier_size=%dx%d platform=%s dpr=%.2f\n",panel.width(),panel.height(),QGuiApplication::platformName().toUtf8().constData(),panel.devicePixelRatioF());
    for(const auto* h:panel.findChildren<QLabel*>("magnifierGroupHeading"))
      std::printf("heading=%s geometry=%dx%d natural_height=%d\n",h->text().toUtf8().constData(),h->width(),h->height(),h->heightForWidth(h->width()));
    auto pixels=panel.grab();const auto native_path=qEnvironmentVariable("HDRSHOT_MAGNIFIER_NATIVE_IMAGE");
    if(!native_path.isEmpty()){QImage native(native_path);HDRSHOT_CHECK(!native.isNull());QPainter paint(&pixels);paint.drawImage(QRect(0,CaptureMagnifierPanel::header_height(),216,216),native);}
    HDRSHOT_CHECK(pixels.save(screenshot));return 0;
  }
  return hdrshot::test::run(
      {{"shared desktop exports restored annotations",cross_screen_history_and_export},
       {"desktop release without move and adjustments",desktop_release_without_move_and_edge_adjustment},
       {"desktop offset history keeps masked strips when resized",desktop_resize_offset_history},
       {"history excludes masked rows after separate drags",[]{desktop_history_top_edge_across_gestures(false);}},
       {"history restores adjusted frame and original mask on Shift+R",[]{desktop_history_top_edge_across_gestures(true);}},
       {"history preserves masked rows when a whole piece returns",desktop_history_restores_removed_piece},
       {"desktop disconnected history keeps current selection",desktop_disconnected_history_keeps_current_selection},
       {"desktop resize rechecks hidden marks on each proposal",desktop_resize_restores_hidden_annotations},
       {"passive views paint selected arrow handles and hand over editing",desktop_passive_annotation_handles},
       {"passive views honor rotation handles and occluding objects",desktop_passive_rotation_and_occlusion},
       {"direct gestures and Alt preserve cross-display drag ownership",desktop_annotation_gestures_031},
       {"invalid display groups record a reason and keep single-screen export",desktop_attachment_is_atomic_and_diagnosed},
       {"desktop adjustment follows origin across R and Shift+R",desktop_resize_distinguishes_history_from_manual},
       {"rotation outside single and spanning crops",desktop_rotation_band_outside_selection},
       {"Retina brush, hidden undo and clipped caps",desktop_brush_reuse_and_hidden_undo},
       {"per-display linear preview and masked double click",desktop_native_linear_preview_and_masked_double_click},
       {"history from hover and Windows stroke origins",desktop_shortcuts_and_mixed_dpi},
       {"history waits for release or ungrab on every monitor",desktop_shortcuts_during_pointer_gestures},
       {"history masks reject invisible strokes",restored_mask_does_not_accept_invisible_strokes},
       {"host capture loss cancels strokes before a late release",ungrab_on_host_cancels_the_active_editor},
       {"held toolbar actions cannot switch the copy target or tool",desktop_toolbar_holds_current_selection},
       {"size popup takes release without locking history",desktop_popup_release_does_not_block_history},
       {"history then completion when the host has focus",desktop_completion_from_host_focus},
       {"Windows candidates retain exact native edges",windows_candidate_uses_native_pixel_boundaries},
       {"Windows 175% negative origins retain first-row and first-column hits",windows_offset_seam_uses_exact_release_display},
       {"Windows 125% seam respects the exact 8 DIP threshold",windows_seam_at_manual_threshold},
       {"Windows toolbar boundary pixels cannot draw on the canvas",windows_toolbar_last_pixel_does_not_draw},
       {"temporary text input fits without moving the annotation",desktop_text_input_stays_visible_at_seam},
       {"preedit and confirmation consume cross-screen clicks",desktop_composing_text_owns_cross_screen_click},
       {"Escape clears text selection then exits the idle text tool",desktop_text_escape_031},
       {"held keys cannot act on the next layer",held_key_cannot_confirm_or_cancel_another_layer},
       {"edit and cancel repaint the passive screen",across_seam_text_decorations_follow_editing},
       {"desktop drag rejects late hover success and failure",desktop_drag_owns_delayed_hover_callbacks},
       {"cross-screen previews keep up with motion within one gesture",desktop_async_preview_tracks_the_current_gesture},
       {"cross-screen composition failures cannot resurrect older previews",desktop_async_preview_orders_failures_with_successes},
       {"cross-screen preview retries one failed piece and drops stale results",desktop_async_preview_retries_only_the_failed_piece},
       {"desktop resize clears both magnifiers with delayed annotations",desktop_resize_ends_magnifier_on_all_displays},
       {"Escape during cross-screen crop resize cancels capture", escape_during_desktop_resize_keeps_capture_cancel},
       {"async clean publishes latest window hover", async_clean_uses_latest_window_hover},
       {"pending readings retain briefly, expire through motion, "
        "replace/fail/hide safely (panel)",
        [] { host_pending_readings_have_one_bounded_grace(false); }},
       {"pending readings retain briefly, expire through motion, "
        "replace/fail/hide safely (card)",
        [] { host_pending_readings_have_one_bounded_grace(true); }},
       {"continuous annotation publishes monotonic snapshots with gesture "
        "barriers",
        [] {
          continuous_annotation_results_publish_within_their_gesture(
              "toolArrow");
        }},
       {"continuous brush prefixes epochs and cursor-only stability",
        [] {
          continuous_annotation_results_publish_within_their_gesture(
              "toolBrush");
        }},
       {"background old document/closed host publication is ignored",
        background_publication_ignores_old_document_and_closed_host},
       {"single card geometry, isolated background and stale completion",
        card_geometry_content_and_late_callbacks_are_separate},
       {"magnifier control reuse with layout and theme invalidation",
        panel_reuses_controls_and_invalidates_layout_and_theme},
       {"background exact text export retains requested document",
        [] {
          pending_text_exports_final_clean_revision_without_present_completion(
              false, true);
        }},
       {"background exact pin commits text, retains failure and hands off once",
        [] {
          pending_text_exports_final_clean_revision_without_present_completion(
              false, true, true);
        }},
       {"background exact analysis retains requested document",
        [] {
          pending_text_exports_final_clean_revision_without_present_completion(
              true, true);
        }},
       {"frozen SDR capture sampler keeps SDR scalar rows with strict "
        "ordinary/HDR inputs",
        sampler_frozen_sdr_provenance_reaches_scalar_rows},
       {"all magnifier titles, channels and grid boundaries", magnifier_grid_headings_and_columns},
       {"stacked channel and number ink margins", magnifier_stacked_ink_margins},
       {"physical pixel forwarding and settled readings", magnifier_forwarded_physical_edges},
       {"zoom, small displays and screen edges", magnifier_host_zoom_and_edges},
       {"fixed geometry and unclipped number glyphs", magnifier_fixed_geometry_and_number_ink},
       {"host DPR mapping and paired native viewport, same-pixel dedup, off "
        "zero work",
        host_magnifier_pairs_physical_coordinates_and_off_does_no_work},
       {"magnifier image hole excludes annotation and restores on hide",
        magnifier_hole_excludes_existing_annotation_during_selection_resize},
       {"capture defaults freeze white/readings and refresh each new session",
        magnifier_capture_defaults_are_frozen_and_next_session_reads_new_defaults},
       {"delayed readback cannot restore hidden, cancelled or destroyed host",
        magnifier_late_readback_cannot_restore_hidden_cancelled_or_destroyed_host},
       {"tiny sampler bounds, latest completion and cancellation lifetime",
        tiny_sampler_coalesces_stale_results_and_releases_cancelled_owners},
       {"pending text exports final clean revision before async screen "
        "completion",
        [] {
          pending_text_exports_final_clean_revision_without_present_completion();
        }},
       {"analysis commits text, retains failures, waits for ROI handoff",
        [] {
          pending_text_exports_final_clean_revision_without_present_completion(
              true);
        }},
       {"shared target lock and late session callbacks",
        session_target_lock_and_stale_finish_are_shared},
       {"locked initial editor never offers crosshair",
        locked_initial_editor_does_not_offer_crosshair},
       {"recovery consumes full gesture then next click selects",
        recovery_press_drag_release_cannot_select_and_next_click_can},
       {"recovery does not pair into completion double click",
        next_system_double_click_is_ordinary_press_not_export},
       {"multi-display recovery is consumed once and Esc cancels",
        recovery_is_shared_across_screens_and_escape_remains_cancel},
       {"recovery click cannot activate copy child control",
        first_recovery_click_on_copy_button_does_not_fire_action},
       {"internal focus transfers and dialogs do not consume normal click",
        normal_leave_focus_transfer_and_save_dialog_do_not_arm_recovery},
       {"application deactivation uses shared recovery gate",
        application_deactivation_enters_same_recovery_gate},
       {"recovery preserves pending text and discards interrupted drag",
        recovery_preserves_pending_text_and_cancels_uncommitted_drawing},
       {"candidate uses native renderer; release locks target",
        candidate_uses_native_presenter_and_commits_target_only_on_release},
       {"shared host owns completion lifecycle",
        shared_host_snapshot_dialog_cancel_and_acceptance},
       {"first capture reads current format and freezes it",
        first_capture_uses_current_format_snapshot},
       {"non-target display permits cancellation",
        locked_non_target_host_still_allows_escape},
       {"permission explanation from platform",
        permission_error_uses_injected_guidance}});
}

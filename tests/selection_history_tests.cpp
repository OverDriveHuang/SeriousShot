#include "platform/qt/qt_selection_history.hpp"
#include "qt_test_input_platform_adapter.hpp"
#include "test_support.hpp"
#include "ui/qt/overlay_hotkey_pause.hpp"
#include "ui/qt/qt_overlay_host.hpp"

#include <QApplication>
#include <QFile>
#include <QTemporaryDir>
#include <QToolButton>

namespace {
using namespace hdrshot;
using Published = Result<ExportReceipt, Error>;

CanonicalFrameSegment segment(std::uint64_t id, std::string identity, double x, int scale = 1) {
  CanonicalFrameSegment result;
  result.display_id = DisplayId{id};
  result.display_identity = std::move(identity);
  result.desktop_frame_points = {x, 0, 100, 100};
  result.size_px = {100 * scale, 100 * scale};
  result.point_pixel_scale = scale;
  return result;
}

struct Capture {
  std::shared_ptr<FrozenDesktop> frame = std::make_shared<FrozenDesktop>();
  ExportSnapshot snapshot;
  SelectionPlan plan;
  explicit Capture(double x) {
    frame->frame_id = FrameId{42};
    frame->display_generation = 123;
    frame->canonical_segments = {segment(10, "left", -100), segment(20, "right", 0, 2)};
    snapshot.frozen_desktop = frame;
    snapshot.selection.revision = 7;
    snapshot.annotations.revision = 9;
    snapshot.default_folder = "private-folder";
    frame->canonical_segments[0].rgba_half = {123, 456};
    plan = layout().select({x, 1}, {x + 10, 40}, 7).value();
  }
  DesktopLayout layout() const { return DesktopLayout::from(*frame).value(); }
  std::shared_ptr<SelectionHistoryPublication> request(
      const std::shared_ptr<SelectionHistory>& history, UiCommand action = UiCommand::save_default) {
    SelectionHistoryNavigation navigation(history);
    return navigation.publication(action, snapshot, &plan);
  }
  static Published saved() {
    return Published::success({FileReceipt{"private-file.png", 123}, FrameId{42}, 7, 9});
  }
};

void publication_requires_matching_receipt() {
  auto history = std::make_shared<SelectionHistory>();
  Capture capture(-8);
  auto late = capture.request(history);
  auto cancelled = Capture::saved();
  cancelled.value().destination = UserCancelled{};
  capture.request(history, UiCommand::save_as)->published(cancelled);
  capture.request(history)->published(Published::failure({}));
  capture.request(history, UiCommand::copy_and_close)->published(Capture::saved());
  auto copied = Capture::saved();
  copied.value().destination = ClipboardReceipt{102, {"image/png"}};
  capture.request(history, UiCommand::save_as)->published(copied);
  auto stale = Capture::saved();
  ++stale.value().source_selection_revision;
  capture.request(history)->published(stale);
  capture.request(history, UiCommand::pin_screenshot)->opened(Result<bool, Error>::success(false));
  capture.request(history, UiCommand::analyze)->opened(Result<bool, Error>::failure({}));
  capture.request(history, UiCommand::undo)->opened(Result<bool, Error>::success(true));
  HDRSHOT_CHECK(history->regions().empty());
  late->published(Capture::saved());
  late->published(Capture::saved());
  HDRSHOT_CHECK(history->regions().size() == 1);
  HDRSHOT_CHECK(history->regions()[0].pieces.size() == 2);
  capture.request(history, UiCommand::copy_and_close)->published(copied);
  capture.request(history, UiCommand::save_as)->published(Capture::saved());
  for (auto action : {UiCommand::pin_screenshot, UiCommand::analyze})
    capture.request(history, action)->opened(Result<bool, Error>::success(true));
  HDRSHOT_CHECK(history->regions().size() == 5);
}

void out_of_order_and_frozen_session() {
  auto history = std::make_shared<SelectionHistory>();
  std::vector<std::shared_ptr<SelectionHistoryPublication>> pending;
  for (int i = 0; i < 8; ++i) pending.push_back(Capture(i).request(history));
  pending[4]->published(Capture::saved());
  SelectionHistoryNavigation browsing(history);
  for (auto i : {6u, 3u, 7u, 2u, 0u, 5u, 1u}) pending[i]->published(Capture::saved());
  HDRSHOT_CHECK(history->regions().size() == 5);
  for (std::size_t i = 0; i < 5; ++i)
    HDRSHOT_CHECK(history->regions()[i].bounds.x == static_cast<double>(7 - i));
  auto now = Capture(50);
  for (int i = 0; i < 3; ++i)
    HDRSHOT_CHECK(browsing.navigate(false, now.layout(), nullptr, [](SelectionPlan plan) {
      return plan.bounds.x == 4;
    }));
}

void cyclic_navigation_and_return_to_temporary() {
  auto history = std::make_shared<SelectionHistory>();
  for (int x : {3, -50, 18}) Capture(x).request(history)->published(Capture::saved());
  SelectionHistoryNavigation navigation(history);
  Capture now(71);
  auto layout = now.layout();
  layout.displays.erase(layout.displays.begin());  // Skip disconnected left-only selection.
  const auto step = [&](bool back, int expected) {
    HDRSHOT_CHECK(navigation.navigate(back, layout, &now.plan, [&](SelectionPlan plan) {
      HDRSHOT_CHECK(plan.revision == now.plan.revision + 1);
      now.plan = std::move(plan);
      return true;
    }));
    HDRSHOT_CHECK(now.plan.bounds.x == expected);
  };
  HDRSHOT_CHECK(!navigation.navigate(false, layout, &now.plan, [](SelectionPlan) { return false; }));
  HDRSHOT_CHECK(!navigation.current_from_history());
  step(false, 18);
  HDRSHOT_CHECK(navigation.current_from_history());
  step(false, 3);
  step(false, 18);
  step(true, 3);
  step(false, 18);
  step(true, 3);
  step(true, 18);
  HDRSHOT_CHECK(navigation.current_from_history());
  step(true, 71);
  HDRSHOT_CHECK(!navigation.current_from_history());
  HDRSHOT_CHECK(!navigation.navigate(true, layout, &now.plan, [](SelectionPlan) { return true; }));
  layout.displays.clear();
  HDRSHOT_CHECK(!navigation.navigate(false, layout, &now.plan, [](SelectionPlan) { return true; }));
  HDRSHOT_CHECK(history->regions().size() == 3 && history->regions()[0].bounds.x == 18);
}

void failed_navigation_preserves_current_and_return_path() {
  auto history = std::make_shared<SelectionHistory>();
  Capture(20).request(history)->published(Capture::saved());
  Capture(-5).request(history)->published(Capture::saved());
  Capture now(-60);
  auto layout = now.layout();
  layout.displays[1].bounds.y = 10;
  SelectionHistoryNavigation navigation(history);
  const auto manual = now.plan;
  auto apply = [&](SelectionPlan plan) { now.plan = std::move(plan); return true; };
  const auto reject = [&](bool back, double x) {
    const auto before = now.plan;
    HDRSHOT_CHECK(navigation.resize_base());
    const auto base = *navigation.resize_base();
    bool attempted = false;
    HDRSHOT_CHECK(!navigation.navigate(back, layout, &now.plan, [&](SelectionPlan plan) {
      attempted = true;
      HDRSHOT_CHECK(plan.bounds.x == x && plan.revision == before.revision + 1);
      return false;
    }));
    HDRSHOT_CHECK(attempted && now.plan == before && navigation.current_from_history());
    HDRSHOT_CHECK(navigation.resize_base() && *navigation.resize_base() == base);
  };
  HDRSHOT_CHECK(navigation.navigate(false, layout, &now.plan, apply));
  const auto original = now.plan;
  HDRSHOT_CHECK(original.pieces.size() == 2 && original.bounds.x == -5);
  now.plan = layout.resize(original, {-5, 15, 10, 35}, original.revision + 1).value();
  const auto adjusted = now.plan;
  reject(false, 20);
  reject(true, -60);
  HDRSHOT_CHECK(navigation.navigate(false, layout, &now.plan, apply));
  HDRSHOT_CHECK(now.plan.bounds.x == 20);
  reject(true, -5);
  HDRSHOT_CHECK(navigation.navigate(true, layout, &now.plan, apply));
  HDRSHOT_CHECK(now.plan.pieces == adjusted.pieces && now.plan.bounds == adjusted.bounds);
  HDRSHOT_CHECK(navigation.current_from_history());
  HDRSHOT_CHECK(navigation.resize_base() && *navigation.resize_base() == original);
  HDRSHOT_CHECK(navigation.navigate(true, layout, &now.plan, apply));
  HDRSHOT_CHECK(now.plan.pieces == manual.pieces && !navigation.current_from_history());
  HDRSHOT_CHECK(!navigation.resize_base());
  HDRSHOT_CHECK(!navigation.navigate(true, layout, &now.plan, apply));
}

void history_requires_connected_surviving_pieces() {
  Capture capture(-5);
  const auto original = capture.layout();
  const auto region = SelectionHistoryRegion::capture(original, capture.plan).value();
  capture.frame->canonical_segments.push_back(segment(30, "third", 100));
  const auto outside = capture.layout();
  HDRSHOT_CHECK(region.restore(outside, 7) == capture.plan);
  auto& screens = capture.frame->canonical_segments;
  std::swap(screens[1].desktop_frame_points.x, screens[2].desktop_frame_points.x);
  const auto inserted = capture.layout();
  HDRSHOT_CHECK(!region.restore(inserted, 8));
  // The middle screen sorts last by ID. Reaching the far screen needs two edges.
  const auto chain = inserted.select({-5, 1}, {105, 40}, 9).value();
  const auto three = SelectionHistoryRegion::capture(inserted, chain).value();
  HDRSHOT_CHECK(three.restore(inserted, 9) == chain);
  auto gap = inserted;
  gap.displays.pop_back();
  HDRSHOT_CHECK(!three.restore(gap, 10));
  const auto rejoined = three.restore(original, 10);
  HDRSHOT_CHECK(rejoined && rejoined->pieces.size() == 2);
  gap.displays.erase(gap.displays.begin());
  const auto remaining = region.restore(gap, 10);
  HDRSHOT_CHECK(remaining && remaining->pieces.size() == 1 && remaining->bounds.x == 100);

  auto shifted = original;
  for (double y : {39., 40., 38.875}) {
    shifted.displays[1].bounds.y = y;
    // Corner, separated clips on adjacent displays, then positive logical
    // overlap too narrow to include a single output center at 2x.
    HDRSHOT_CHECK(!region.restore(shifted, 11));
  }
  shifted.displays[1].bounds.y = 38.5;
  HDRSHOT_CHECK(region.restore(shifted, 11).has_value());  // One output row.
  shifted.displays[1].bounds.x = .125;
  HDRSHOT_CHECK(!region.restore(shifted, 11));  // A real gap rounded away on the canvas.
}

void navigation_skips_disconnected_records_without_deleting_them() {
  Capture capture(-5);
  const auto original = capture.layout();
  capture.frame->canonical_segments[1].desktop_frame_points.x = 100;
  capture.frame->canonical_segments.push_back(segment(30, "third", 0));
  const auto inserted = capture.layout();
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  Capture(-5).request(open_selection_history(directory.path()))->published(Capture::saved());
  auto history = open_selection_history(directory.path());
  auto current = inserted.select({-50, 1}, {-10, 40}, 12).value();
  auto apply = [&](SelectionPlan plan) { current = std::move(plan); return true; };
  SelectionHistoryNavigation only_invalid(history);
  HDRSHOT_CHECK(!only_invalid.navigate(false, inserted, &current, apply));
  HDRSHOT_CHECK(!only_invalid.navigate(true, inserted, &current, apply));
  HDRSHOT_CHECK(current.revision == 12 && history->regions().size() == 1);
  auto restarted = open_selection_history(directory.path());
  HDRSHOT_CHECK(restarted->regions().size() == 1 && restarted->regions()[0].restore(original, 7) == capture.plan);
  Capture(-40).request(history)->published(Capture::saved());
  Capture(-5).request(history)->published(Capture::saved());
  SelectionHistoryNavigation browsing(history);
  HDRSHOT_CHECK(browsing.navigate(false, inserted, &current, apply));
  HDRSHOT_CHECK(current.bounds.x == -40 && current.revision == 13);
  HDRSHOT_CHECK(browsing.navigate(true, inserted, &current, apply));
  HDRSHOT_CHECK(current.bounds.x == -50 && current.revision == 14);
  HDRSHOT_CHECK(!browsing.navigate(true, inserted, &current, apply));
  HDRSHOT_CHECK(history->regions().size() == 3);
}

void fractional_seams_and_translated_half_pixel_endpoints() {
  auto left = segment(10, "left", -1457);
  auto right = segment(20, "right", 143, 2);
  left.desktop_frame_points.width = right.desktop_frame_points.width = 1600;
  left.size_px.width = 1600;
  right.size_px.width = 3200;
  FrozenDesktop desktop;
  desktop.canonical_segments = {left, right};
  auto layout = DesktopLayout::from(desktop).value();
  auto shifted = layout;
  for (auto& display : shifted.displays) display.bounds.x += 1847;
  for (auto [a,b] : {std::pair{-884.3333333333334, 1019.}, std::pair{-1351.57, 301.18}}) {
    const auto plan = layout.select({a, 1}, {b, 40}, 42).value();
    const auto region = SelectionHistoryRegion::capture(layout, plan).value();
    for (const auto* target : {&layout, &shifted}) {
      const auto restored = region.restore(*target, 43);
      HDRSHOT_CHECK(restored && restored->size_px == plan.size_px && restored->pieces.size() == 2);
      for (std::size_t i = 0; i < 2; ++i)
        HDRSHOT_CHECK(restored->pieces[i].destination_px == plan.pieces[i].destination_px);
    }
  }
}

void persisted_geometry_only_and_screen_matching() {
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  Capture capture(-3.25);
  std::weak_ptr<FrozenDesktop> original;
  {
    auto history = open_selection_history(directory.path());
    auto temporary = Capture(-3.25);
    original = temporary.frame;
    temporary.request(history)->published(Capture::saved());
  }
  HDRSHOT_CHECK(original.expired());
  auto restarted = open_selection_history(directory.path());
  HDRSHOT_CHECK(restarted->regions().size() == 1);
  const auto& region = restarted->regions().front();
  HDRSHOT_CHECK(region.pieces.size() == 2 && !region.runtime_generation);
  HDRSHOT_CHECK(!region.pieces[0].runtime_id.value);
  auto layout = capture.layout();
  ++layout.display_generation;
  layout.frame_id = FrameId{99};
  for (auto& display : layout.displays) {
    display.bounds.x += 120;
    display.display_id.value += 1;
  }
  const auto translated = region.restore(layout, 42);
  HDRSHOT_CHECK(translated && translated->size_px == capture.plan.size_px);
  HDRSHOT_CHECK(translated->frame_id.value == 99 && translated->revision == 42);
  HDRSHOT_CHECK(translated->bounds.x == 116.75 && translated->pieces.size() == 2);
  for (std::size_t i = 0; i < 2; ++i)
    HDRSHOT_CHECK(translated->pieces[i].source_px == capture.plan.pieces[i].source_px);
  layout.displays.pop_back();
  const auto cropped = region.restore(layout, 43);
  HDRSHOT_CHECK(cropped && cropped->pieces.size() == 1 && cropped->scale == 1);
  HDRSHOT_CHECK(cropped->size_px.width == 3 && cropped->size_px.height == 39);
  auto impostor = layout.displays.front();
  impostor.display_id = DisplayId{20};
  impostor.bounds.x += 100;
  impostor.display_identity = "new-screen";
  layout.displays.push_back(impostor);
  HDRSHOT_CHECK(region.restore(layout, 44)->pieces.size() == 1);
  layout.displays.back().display_identity = "left";  // Identity collision.
  HDRSHOT_CHECK(!region.restore(layout, 45));
  HDRSHOT_CHECK(region.restore(capture.layout(), 46)->pieces.size() == 2);
  QFile file(directory.filePath("selection-history.json"));
  HDRSHOT_CHECK(file.open(QIODevice::ReadOnly));
  const auto bytes = file.readAll();
  HDRSHOT_CHECK(!bytes.contains("private-") && !bytes.contains("rgba") && !bytes.contains("annotation"));
  file.close();
  HDRSHOT_CHECK(file.open(QIODevice::WriteOnly));
  file.write("{bad");
  file.close();
  HDRSHOT_CHECK(open_selection_history(directory.path())->regions().empty());
}

void unknown_identity_never_matches_after_restart() {
  Capture capture(10);
  capture.frame->canonical_segments[1].display_identity.clear();
  auto layout = capture.layout();
  auto region = SelectionHistoryRegion::capture(layout, capture.plan);
  HDRSHOT_CHECK(region && region->restore(layout, 8));
  ++layout.display_generation;
  HDRSHOT_CHECK(!region->restore(layout, 9));
  QTemporaryDir directory;
  HDRSHOT_CHECK(directory.isValid());
  capture.request(open_selection_history(directory.path()))->published(Capture::saved());
  auto loaded = open_selection_history(directory.path());
  HDRSHOT_CHECK(!loaded->regions().front().restore(capture.layout(), 10));
}

class GlobalKeys final : public GlobalHotkeyPort {
 public:
  int released{}, registered{};
  std::string key;
  void set_trigger_handler(HotkeyTriggerHandler) override {}
  Result<HotkeyReceipt, Error> register_hotkey(std::string binding) override {
    ++registered;
    key = std::move(binding);
    return Result<HotkeyReceipt, Error>::success({key});
  }
  Result<HotkeyReceipt, Error> replace_hotkey(std::string binding) override {
    return register_hotkey(std::move(binding));
  }
  Result<HotkeyReceipt, Error> unregister_hotkey() override {
    ++released;
    key.clear();
    return Result<HotkeyReceipt, Error>::success({});
  }
};

void conflicting_global_shortcut_is_paused_once() {
  GlobalKeys port;
  OverlayHotkeyPause pause;
  hdrshot::test::TestInputPlatformAdapter input;
  pause.suspend(port, input, "Command+Shift+2", nullptr);
  HDRSHOT_CHECK(!pause.paused() && !port.released);
  for (const auto* binding : {"Shift+R", "Command+S", "Command+Option+S",
                              "Command+A", "Command+C", "Command+V", "Command+X", "Shift+A", "Shift+2"}) {
    pause.suspend(port, input, binding, nullptr);
    pause.suspend(port, input, binding, nullptr);
    HDRSHOT_CHECK(pause.paused() && port.released == port.registered + 1);
    HDRSHOT_CHECK(pause.restore(port, binding, nullptr));
    HDRSHOT_CHECK(pause.restore(port, binding, nullptr));
    HDRSHOT_CHECK(!pause.paused() && port.key == binding && port.released == port.registered);
  }
}

class Window final : public QtOverlayWindowPort {
 public:
  void prepare(QWidget&) override {}
  void configure(QWidget&, bool) override {}
  void resize(QWidget&) override {}
  void set_system_dialog_active(QWidget&, bool, bool) override {}
  void* native_surface() const override { return nullptr; }
};

class Presenter final : public PreviewPresenterPort {
 public:
  void cancel(SessionId, OperationId) override {}
  void present(const PresentPreviewRequest& request, Completion done) override {
    done(Result<PresentReceipt, Error>::success({
        request.model.session_id, request.operation_id, request.model.frozen_desktop->frame_id,
        request.model.display_generation, request.model.selection.revision,
        request.model.annotation_document.revision, request.model.initial_highlight.revision}));
  }
};

void publication_outlives_overlay() {
  auto history = std::make_shared<SelectionHistory>();
  auto seed = Capture(10);
  seed.request(history)->published(Capture::saved());
  QtOverlayHost::ExportCompleted publish;
  ExportReceipt receipt;
  {
    hdrshot::test::TestInputPlatformAdapter input;
    auto frame = std::make_shared<FrozenDesktop>();
    frame->frame_id = FrameId{99};
    frame->display_generation = 222;
    auto display = segment(1, "right", 0, 2);
    display.size_px = {1600, 1000};
    display.desktop_frame_points = {0, 0, 800, 500};
    frame->canonical_segments.push_back(display);
    QtOverlayHost host(std::make_unique<Window>(), DisplayId{1}, {1, {}}, input);
    host.resize(800, 500);
    host.set_history_navigation(std::make_shared<SelectionHistoryNavigation>(history));
    host.set_export_requested([&](UiCommand action, ExportSnapshot snapshot,
                                  QtOverlayHost::ExportCompleted completed, QWidget*) {
      HDRSHOT_CHECK(action == UiCommand::copy_and_close);
      publish = std::move(completed);
      receipt = ExportReceipt{ClipboardReceipt{100, {"image/png"}}, snapshot.frozen_desktop->frame_id,
                              snapshot.selection.revision, snapshot.annotations.revision};
      return true;
    }, {});
    host.activate_capture({frame, {{1}, {1}, {99}, 222, 1, 0}},
                          std::make_shared<Presenter>(), std::make_shared<std::atomic_uint64_t>(2));
    HDRSHOT_CHECK(DesktopOverlaySession::attach({&host}));
    QApplication::processEvents();
    auto* editor = host.findChild<QWidget*>("overlayEditor");
    HDRSHOT_CHECK(editor != nullptr);
    QKeyEvent select(QEvent::KeyPress, Qt::Key_R, Qt::NoModifier);
    QApplication::sendEvent(editor, &select);
    HDRSHOT_CHECK(host.current_desktop_plan() && host.current_desktop_plan()->bounds.x == 10);
    QKeyEvent arrow(QEvent::KeyPress, Qt::Key_4, Qt::NoModifier);
    host.set_system_dialog_active(true);
    QApplication::sendEvent(editor, &arrow);
    HDRSHOT_CHECK(host.findChild<QToolButton*>("toolSelect")->isChecked());
    host.set_system_dialog_active(false);
    host.setFocus();
    QApplication::sendEvent(&host, &arrow);
    HDRSHOT_CHECK(host.findChild<QToolButton*>("toolArrow")->isChecked());
    editor->setFocus();
    QKeyEvent copy(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(editor, &copy);
    HDRSHOT_CHECK(publish && !host.isVisible() && history->regions().size() == 1);
  }
  publish(Published::success(receipt));
  HDRSHOT_CHECK(history->regions().size() == 2);
  HDRSHOT_CHECK(history->regions().front().pieces[0].display_pixels.width == 1600);
}

}  // namespace

int main(int argc, char** argv) {
  qputenv("QT_QPA_PLATFORM", "offscreen");
  QApplication app(argc, argv);
  return hdrshot::test::run({
      {"only matching successful publications", publication_requires_matching_receipt},
      {"five newest by capture order, fixed session", out_of_order_and_frozen_session},
      {"cycle, skip missing screens and return to temporary region", cyclic_navigation_and_return_to_temporary},
      {"failed history application leaves navigation intact", failed_navigation_preserves_current_and_return_path},
      {"history requires connected surviving pieces", history_requires_connected_surviving_pieces},
      {"skip without deleting history", navigation_skips_disconnected_records_without_deleting_them},
      {"fractional seams and translated half-pixel endpoints", fractional_seams_and_translated_half_pixel_endpoints},
      {"persistent geometry, translation, unplug and identity collisions", persisted_geometry_only_and_screen_matching},
      {"runtime-only IDs never survive restart", unknown_identity_never_matches_after_restart},
      {"pause and restore conflicting global chords", conflicting_global_shortcut_is_paused_once},
      {"overlay routes R and publishes after destruction", publication_outlives_overlay},
  });
}

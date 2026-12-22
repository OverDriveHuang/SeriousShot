#pragma once

#include "test_support.hpp"
#include "ui/qt/analyzer_source_view.hpp"
#include "ui/qt/analyzer_window.hpp"

#include <QCoreApplication>
#include <QToolButton>
#include <algorithm>

namespace hdrshot::test {

// Native test hosts own their windows. Send input only to the test surface,
// keeping the system pointer and all other applications out of the fixture.
enum class DragStep { press, move, release };

template <typename Deliver>
void check_native_picker_drag(AnalyzerWindow &window, const Deliver &deliver) {
  auto *tool = window.findChild<QToolButton *>("analyzerTool1");
  HDRSHOT_CHECK(tool);
  tool->click();
  window.add_swatch({4, 3}, 3);
  const auto fixed = [](const auto &s) { return s.id != 0; };
  const auto initial = window.current_request();
  const auto added = std::find_if(initial.samples.rbegin(), initial.samples.rend(), fixed);
  HDRSHOT_CHECK(added != initial.samples.rend());
  const auto id = added->id;
  QCoreApplication::processEvents();
  auto *source = window.source_widget();
  const auto before = std::count_if(initial.samples.begin(), initial.samples.end(), fixed);
  const auto expect = [&](int x, int y) {
    const auto request = window.current_request();
    HDRSHOT_CHECK(std::count_if(request.samples.begin(), request.samples.end(), fixed) == before);
    HDRSHOT_CHECK(std::any_of(request.samples.begin(), request.samples.end(),
        [&](const auto &s) {
          return s.id == id && s.x == x && s.y == y && s.side == 3 && !s.respect_mask;
        }));
  };
  // The mouse starts on the right edge, not the centre of the 3x3 box.
  // Both a live update and the last delta on button-up must use this offset.
  deliver(DragStep::press, source->local_at({6., 3.5}));
  QCoreApplication::processEvents();
  HDRSHOT_CHECK(source->dragging());
  deliver(DragStep::move, source->local_at({10., 3.5}));
  QCoreApplication::processEvents();
  expect(8, 3);
  deliver(DragStep::release, source->local_at({12., 4.5}));
  QCoreApplication::processEvents();
  HDRSHOT_CHECK(!source->dragging());
  expect(10, 4);
}

} // namespace hdrshot::test

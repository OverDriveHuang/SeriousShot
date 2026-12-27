#pragma once

#include <QWidget>
#include <QAbstractButton>
#include <QtMath>
#include <cmath>
#include <limits>

namespace hdrshot {

// The virtual screen uses signed 16-bit coordinates. While captured, the
// offset from the original HWND may wrap even though both endpoints fit.
inline int windows_overlay_client_coordinate(int origin, int offset) {
  return static_cast<qint16>(origin + offset) - origin;
}

inline QPoint windows_overlay_input_cell(const QWidget &host, QPointF local, bool inside_client) {
  // Dividing by a fractional DPR can put an integral DIP one representable
  // value below its boundary, e.g. 35 px at 112 DPI. A true neighbouring
  // physical pixel is much farther away. Only quantize control hits here.
  const auto cell = [](qreal value) {
    return qFloor(std::nextafter(value, std::numeric_limits<qreal>::infinity()));
  };
  QPoint index(cell(local.x()), cell(local.y()));
  if (inside_client && !host.size().isEmpty()) {
    index.setX(qBound(0, index.x(), host.width() - 1));
    index.setY(qBound(0, index.y(), host.height() - 1));
  }
  return index;
}

inline QWidget *windows_overlay_input_target(QWidget &host, QWidget *grabbed,
                                             QPointF local, bool inside_client) {
  if (grabbed) return grabbed;
  if (!inside_client || host.size().isEmpty()) return &host;
  // A native pixel at the right or bottom edge can round to the Qt extent.
  // The drawing canvas keeps its original position.
  const auto index = windows_overlay_input_cell(host, local, inside_client);
  if (auto *child = host.childAt(index)) return child;
  return &host;
}

inline QPointF windows_overlay_target_position(QWidget &host, QWidget &target,
                                                QPointF local, bool inside_client) {
  // Use the same coordinate space as childAt, also for a grabbed button.
  const auto origin = target.mapTo(&host, QPoint{});
  if (!qobject_cast<QAbstractButton *>(&target)) return local - QPointF(origin);
  // QAbstractButton rounds event.position() before hitButton. Match the
  // half-open cell used by childAt on both press and release. Outside the
  // HWND an existing grab must be able to disarm, including at -0.25 DIP.
  const auto relative = windows_overlay_input_cell(host, local, inside_client) - origin;
  // A rounded-up Qt extent can include the first native pixel outside the
  // right/bottom edge. A grabbed button must still see that release as a miss.
  if (!inside_client && target.rect().contains(relative)) return {-1., -1.};
  return QPointF(relative);
}

} // namespace hdrshot

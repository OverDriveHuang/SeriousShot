#pragma once

#include "domain/geometry/selection_model.hpp"

#include <QRectF>
#include <Qt>

#include <cmath>
#include <optional>

namespace hdrshot {

inline std::optional<SelectionAdjustment> selection_edge_at(const QRectF& selection_rect, QPointF point) {
  if (selection_rect.isEmpty()) return std::nullopt;
  constexpr double tolerance = 8.0;
  const auto extended = selection_rect.adjusted(-tolerance, -tolerance, tolerance, tolerance);
  if (!extended.contains(point)) {
    return std::nullopt;
  }
  const bool near_left = std::abs(point.x() - selection_rect.left()) <= tolerance;
  const bool near_right = std::abs(point.x() - selection_rect.right()) <= tolerance;
  const bool near_top = std::abs(point.y() - selection_rect.top()) <= tolerance;
  const bool near_bottom = std::abs(point.y() - selection_rect.bottom()) <= tolerance;
  if (near_left && near_top) return SelectionAdjustment::north_west;
  if (near_right && near_top) return SelectionAdjustment::north_east;
  if (near_right && near_bottom) return SelectionAdjustment::south_east;
  if (near_left && near_bottom) return SelectionAdjustment::south_west;
  if (near_top) return SelectionAdjustment::north;
  if (near_right) return SelectionAdjustment::east;
  if (near_bottom) return SelectionAdjustment::south;
  if (near_left) return SelectionAdjustment::west;
  return std::nullopt;
}

inline Qt::CursorShape selection_resize_cursor(SelectionAdjustment adjustment) {
  switch (adjustment) {
    case SelectionAdjustment::north:
    case SelectionAdjustment::south: return Qt::SizeVerCursor;
    case SelectionAdjustment::east:
    case SelectionAdjustment::west: return Qt::SizeHorCursor;
    case SelectionAdjustment::north_west:
    case SelectionAdjustment::south_east: return Qt::SizeFDiagCursor;
    case SelectionAdjustment::north_east:
    case SelectionAdjustment::south_west: return Qt::SizeBDiagCursor;
  }
  return Qt::CrossCursor;
}

}  // namespace hdrshot

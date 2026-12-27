#pragma once

#include "core/frame.hpp"

#include <optional>
#include <vector>

namespace hdrshot {

// One system coordinate space per capture. macOS uses points. Windows uses
// signed native desktop pixels, regardless of the Qt window's UI scale.
struct DesktopPoint {
  double x{}, y{};
  friend bool operator==(const DesktopPoint&, const DesktopPoint&) = default;
};

struct DesktopDisplay {
  DisplayId display_id{};
  LogicalRect bounds{};
  PixelSize size_px{};
  double scale_x{}, scale_y{}, ui_scale{};
  std::string display_identity{};

  [[nodiscard]] DesktopPoint to_desktop(DesktopPoint local_px) const;
  [[nodiscard]] DesktopPoint to_local(DesktopPoint desktop) const;
};

struct DesktopClip {
  DisplayId display_id{};
  LogicalRect bounds{};  // System coordinates, before rasterization.
};

struct SelectionPiece {
  DisplayId display_id{};
  LogicalRect bounds{};
  PixelRect source_px{};       // Smallest display-local ROI containing the samples.
  PixelRect destination_px{};  // Half-open canvas coordinates.
  bool left{}, top{}, right{}, bottom{};
  friend bool operator==(const SelectionPiece&, const SelectionPiece&) = default;
};

struct SelectionPlan {
  FrameId frame_id{};
  DisplayGeneration display_generation{};
  SelectionRevision revision{};
  LogicalRect bounds{};
  double scale{};
  PixelSize size_px{};
  std::vector<SelectionPiece> pieces;

  [[nodiscard]] PixelRect canvas() const { return {0, 0, size_px.width, size_px.height}; }
  [[nodiscard]] const SelectionPiece* find(DisplayId id) const;
  // Paths must follow shared edges in both system coordinates and output pixels.
  [[nodiscard]] bool edge_connected() const;
  [[nodiscard]] DesktopPoint to_canvas(DesktopPoint desktop) const;
  [[nodiscard]] DesktopPoint to_desktop(DesktopPoint canvas_px) const;
  [[nodiscard]] PixelPoint sample(const DesktopDisplay& display, PixelPoint canvas_px) const;
  friend bool operator==(const SelectionPlan&, const SelectionPlan&) = default;
};

struct DesktopLayout {
  FrameId frame_id{};
  DisplayGeneration display_generation{};
  std::vector<DesktopDisplay> displays;
  bool desktop_origin_in_pixels{};

  [[nodiscard]] static Result<DesktopLayout, Error> from(const FrozenDesktop& desktop);
  [[nodiscard]] const DesktopDisplay* find(DisplayId id) const;
  [[nodiscard]] const DesktopDisplay* hit(DesktopPoint point) const;
  [[nodiscard]] double distance_dip(DesktopPoint a, DesktopPoint b) const;
  [[nodiscard]] Result<SelectionPlan, Error> select(
      DesktopPoint a, DesktopPoint b, SelectionRevision revision = {}) const;
  // Resize a restored selection, retaining its interior mask and connectivity.
  // Ordinary rectangular adjustments use select() like a fresh drag.
  [[nodiscard]] Result<SelectionPlan, Error> resize(
      const SelectionPlan& base, LogicalRect requested, SelectionRevision revision = {}) const;
  // Only supplied clips may contribute. Preserve the original sampling phase
  // when the caller can prove a common translation of all participating screens.
  [[nodiscard]] Result<SelectionPlan, Error> restore(
      const std::vector<DesktopClip>& clips, std::optional<LogicalRect> requested,
      SelectionRevision revision = {}) const;
};

}  // namespace hdrshot

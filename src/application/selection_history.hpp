#pragma once

#include "application/export_workflow.hpp"
#include "application/input_mapper.hpp"
#include "domain/geometry/desktop_layout.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace hdrshot {

// Only desktop geometry survives a capture. Runtime IDs are deliberately
// omitted from the on-disk representation and never used across generations.
struct SelectionHistoryPiece {
  std::string identity;
  LogicalRect display_bounds{};
  PixelSize display_pixels{};
  LogicalRect bounds{};
  DisplayId runtime_id{};
};

struct SelectionHistoryRegion {
  LogicalRect bounds{};
  std::vector<SelectionHistoryPiece> pieces;
  DisplayGeneration runtime_generation{};

  [[nodiscard]] static std::optional<SelectionHistoryRegion> capture(
      const DesktopLayout& layout, const SelectionPlan& plan);
  [[nodiscard]] std::optional<SelectionPlan> restore(
      const DesktopLayout& layout, SelectionRevision revision) const;
};

// Owned by the resident application, called only on the GUI thread. Each new
// session takes a copy before any delayed publication from a previous session.
class SelectionHistory {
 public:
  using Regions = std::vector<SelectionHistoryRegion>;
  using Persist = std::function<void(const Regions&)>;
  static constexpr std::size_t capacity = 5;
  explicit SelectionHistory(Regions initial = {}, Persist persist = {});
  [[nodiscard]] const Regions& regions() const { return regions_; }

 private:
  friend class SelectionHistoryNavigation;
  friend class SelectionHistoryPublication;
  void insert(std::uint64_t sequence, SelectionHistoryRegion region);
  Regions regions_;
  std::vector<std::uint64_t> sequences_;
  std::uint64_t next_sequence_{};
  Persist persist_;
};

// A callback may outlive its widget. It keeps no frozen image, annotation or
// export path alive. Only the initial overlay can issue this receipt handler.
class SelectionHistoryPublication {
 public:
  void published(const Result<ExportReceipt, Error>& result);
  void opened(const Result<bool, Error>& result);

 private:
  friend class SelectionHistoryNavigation;
  std::shared_ptr<SelectionHistory> history_;
  std::uint64_t sequence_{};
  UiCommand command_{};
  SelectionHistoryRegion region_;
  FrameId frame_{};
  SelectionRevision selection_{};
  DocumentRevision document_{};
};

class SelectionHistoryNavigation {
 public:
  explicit SelectionHistoryNavigation(std::shared_ptr<SelectionHistory> history);
  [[nodiscard]] std::shared_ptr<SelectionHistoryPublication> publication(
      UiCommand command, const ExportSnapshot& snapshot, const SelectionPlan* plan) const;
  bool navigate(bool back, const DesktopLayout& layout, const SelectionPlan* current,
                const std::function<bool(SelectionPlan)>& apply);
  [[nodiscard]] bool current_from_history() const { return resize_base_ != nullptr; }
  // The first restoration defines the mask across separate drags. A manual
  // selection has no such constraint, including after returning with Shift+R.
  [[nodiscard]] const SelectionPlan* resize_base() const { return resize_base_.get(); }

 private:
  struct Visit {
    SelectionPlan plan;
    std::size_t next{};
    std::shared_ptr<const SelectionPlan> resize_base;
  };
  std::shared_ptr<SelectionHistory> history_;
  SelectionHistory::Regions snapshot_;
  std::uint64_t sequence_{};
  std::size_t next_{};
  std::shared_ptr<const SelectionPlan> resize_base_;
  std::vector<Visit> visits_;
};

}  // namespace hdrshot

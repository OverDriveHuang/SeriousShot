#include "application/selection_history.hpp"

#include <algorithm>
#include <utility>

namespace hdrshot {
namespace {

const DesktopDisplay* unique_display(const DesktopLayout& layout, const std::string& identity) {
  if (identity.empty()) return nullptr;
  const DesktopDisplay* match = nullptr;
  for (const auto& display : layout.displays) {
    if (display.display_identity != identity) continue;
    if (match) return nullptr;
    match = &display;
  }
  return match;
}

LogicalRect translated(LogicalRect rect, DesktopPoint offset) {
  rect.x += offset.x;
  rect.y += offset.y;
  return rect;
}

}  // namespace

std::optional<SelectionHistoryRegion> SelectionHistoryRegion::capture(
    const DesktopLayout& layout, const SelectionPlan& plan) {
  if (plan.frame_id != layout.frame_id || plan.display_generation != layout.display_generation ||
      plan.pieces.empty() || plan.size_px.width < 2 || plan.size_px.height < 2) return {};
  SelectionHistoryRegion region{plan.bounds, {}, layout.display_generation};
  for (const auto& piece : plan.pieces) {
    const auto* display = layout.find(piece.display_id);
    if (!display) return {};
    const auto identity = unique_display(layout, display->display_identity)
        ? display->display_identity : std::string{};
    region.pieces.push_back({identity, display->bounds, display->size_px, piece.bounds, piece.display_id});
  }
  return region;
}

std::optional<SelectionPlan> SelectionHistoryRegion::restore(
    const DesktopLayout& layout, SelectionRevision revision) const {
  std::vector<DesktopClip> clips;
  std::optional<DesktopPoint> translation;
  bool unchanged = true;
  for (const auto& piece : pieces) {
    const auto* display = unique_display(layout, piece.identity);
    if (piece.identity.empty() && runtime_generation && runtime_generation == layout.display_generation)
      display = layout.find(piece.runtime_id);
    if (!display) {
      unchanged = false;
      continue;
    }
    const DesktopPoint offset{display->bounds.x - piece.display_bounds.x,
                              display->bounds.y - piece.display_bounds.y};
    if (display->bounds.width != piece.display_bounds.width ||
        display->bounds.height != piece.display_bounds.height ||
        display->size_px != piece.display_pixels || (translation && *translation != offset))
      unchanged = false;
    translation = offset;
    clips.push_back({display->display_id, translated(piece.bounds, offset)});
  }
  if (clips.empty()) return {};
  // A common translation preserves fractional sampling origins. Otherwise
  // restore() clips each surviving piece and recomputes density and extents.
  auto plan = layout.restore(clips, unchanged ? std::optional{translated(bounds, *translation)}
                                              : std::nullopt, revision);
  // Check surviving clips after rasterization. Adjacent displays alone do not
  // guarantee that their restored contents meet on the new desktop.
  if (!plan || !plan.value().edge_connected()) return {};
  return std::move(plan.value());
}

SelectionHistory::SelectionHistory(Regions initial, Persist persist)
    : regions_(std::move(initial)), persist_(std::move(persist)) {
  if (regions_.size() > capacity) regions_.resize(capacity);
  next_sequence_ = regions_.size();
  for (auto i = next_sequence_; i > 0; --i) sequences_.push_back(i);
}

void SelectionHistory::insert(std::uint64_t sequence, SelectionHistoryRegion region) {
  const auto it = std::lower_bound(sequences_.begin(), sequences_.end(), sequence, std::greater<>{});
  const auto index = it - sequences_.begin();
  if ((it != sequences_.end() && *it == sequence) ||
      (it == sequences_.end() && sequences_.size() == capacity)) return;
  sequences_.insert(it, sequence);
  regions_.insert(regions_.begin() + index, std::move(region));
  if (regions_.size() > capacity) {
    regions_.pop_back();
    sequences_.pop_back();
  }
  if (persist_) persist_(regions_);
}

SelectionHistoryNavigation::SelectionHistoryNavigation(std::shared_ptr<SelectionHistory> history)
    : history_(std::move(history)), snapshot_(history_->regions()), sequence_(++history_->next_sequence_) {}

std::shared_ptr<SelectionHistoryPublication> SelectionHistoryNavigation::publication(
    UiCommand command, const ExportSnapshot& snapshot, const SelectionPlan* plan) const {
  if (!plan || !snapshot.frozen_desktop) return {};
  const auto layout = DesktopLayout::from(*snapshot.frozen_desktop);
  if (!layout) return {};
  auto region = SelectionHistoryRegion::capture(layout.value(), *plan);
  if (!region) return {};
  auto pending = std::make_shared<SelectionHistoryPublication>();
  pending->history_ = history_;
  pending->sequence_ = sequence_;
  pending->command_ = command;
  pending->frame_ = snapshot.frozen_desktop->frame_id;
  pending->selection_ = snapshot.selection.revision;
  pending->document_ = snapshot.annotations.revision;
  pending->region_ = std::move(*region);
  return pending;
}

void SelectionHistoryPublication::published(const Result<ExportReceipt, Error>& result) {
  const auto owner = std::move(history_);
  if (!owner || !result) return;
  const auto& receipt = result.value();
  if (receipt.source_frame_id != frame_ || receipt.source_selection_revision != selection_ ||
      receipt.source_document_revision != document_) return;
  if (command_ == UiCommand::copy_and_close) {
    const auto* copy = std::get_if<ClipboardReceipt>(&receipt.destination);
    if (!copy || !copy->bytes_written) return;
  } else if (command_ == UiCommand::save_default || command_ == UiCommand::save_as) {
    const auto* file = std::get_if<FileReceipt>(&receipt.destination);
    if (!file || file->exact_path.empty() || !file->bytes_written) return;
  } else return;
  owner->insert(sequence_, std::move(region_));
}

void SelectionHistoryPublication::opened(const Result<bool, Error>& result) {
  const auto owner = std::move(history_);
  if (owner && result && result.value() &&
      (command_ == UiCommand::pin_screenshot || command_ == UiCommand::analyze))
    owner->insert(sequence_, std::move(region_));
}

bool SelectionHistoryNavigation::navigate(
    bool back, const DesktopLayout& layout, const SelectionPlan* current,
    const std::function<bool(SelectionPlan)>& apply) {
  if (!apply) return false;
  const auto revision = current ? current->revision + 1 : 1;
  if (back) {
    if (visits_.empty()) return false;
    auto plan = visits_.back().plan;
    plan.revision = revision;
    if (!apply(std::move(plan))) return false;
    next_ = visits_.back().next;
    resize_base_ = std::move(visits_.back().resize_base);
    visits_.pop_back();
    return true;
  }
  for (std::size_t i = 0; i < snapshot_.size(); ++i) {
    const auto index = (next_ + i) % snapshot_.size();
    auto plan = snapshot_[index].restore(layout, revision);
    if (!plan) continue;
    // The callback can replace and release the current plan.
    std::optional<Visit> previous;
    if (current) previous = Visit{*current, next_, resize_base_};
    auto restored = std::make_shared<const SelectionPlan>(std::move(*plan));
    if (!apply(*restored)) return false;
    if (previous) visits_.push_back(std::move(*previous));
    next_ = (index + 1) % snapshot_.size();
    resize_base_ = std::move(restored);
    return true;
  }
  return false;
}

}  // namespace hdrshot

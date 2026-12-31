#pragma once

#include "windows_cast_admission.hpp"
#include "windows_recording_video_detail.hpp"

#include <array>
#include <utility>

namespace hdrshot::windows_recording_video_detail {

inline bool valid_capture_time(std::int64_t ticks, CaptureTime received, CaptureTime floor = {}) noexcept {
  return !capture_time_rejection(ticks, received, floor);
}

inline CaptureRejection primary_discard(std::int64_t stamp, std::int64_t through,
                                        CaptureTime received, CaptureTime floor) noexcept {
  if (stamp <= through) return {CastMetric::win_reject_superseded};
  return capture_time_rejection(stamp, received, floor);
}

struct RefreshProfile {
  bool border{}, cursor{};
  bool operator==(const RefreshProfile&) const = default;
};

template<class Session>
std::optional<RefreshProfile> read_profile(Session& session) noexcept {
  try {
    return RefreshProfile{session.IsBorderRequired(), session.IsCursorCaptureEnabled()};
  } catch (...) {
    return {};
  }
}

// Only the new session can be configured. A driver that ignores the setter
// must never get a second StartCapture with a different border/cursor policy.
template<class Session>
bool copy_profile(Session& session, RefreshProfile wanted, bool borderless_allowed) noexcept {
  try {
    const auto actual = read_profile(session);
    if (!actual || (!wanted.border && !borderless_allowed)) return false;
    if (actual->border != wanted.border) {
      if (wanted.border) return false;
      session.IsBorderRequired(false);
    }
    if (actual->cursor != wanted.cursor) session.IsCursorCaptureEnabled(wanted.cursor);
    return read_profile(session) == wanted;
  } catch (...) {
    return false;
  }
}

// A recycled monitor handle and unchanged dimensions do not prove that
// this is the monitor the user selected. Without an original target name
// the optional second session must remain disabled.
inline bool matches_selected_display(const DisplaySnapshot& selected, const WindowsDisplayInfo& current,
                                     bool supplemental) noexcept {
  if (!current.monitor || selected.id.value != current.monitor || selected.id != current.snapshot.id ||
      selected.capture_size_px != current.snapshot.capture_size_px) return false;
  if (selected.display_identity.empty()) return !supplemental;
  return selected.display_identity == current.snapshot.display_identity;
}

inline bool same_refresh_display(const WindowsDisplayInfo& a, const WindowsDisplayInfo& b,
                                 PixelRect roi) noexcept {
  return a.monitor && a.monitor == b.monitor && a.snapshot.id.value == a.monitor &&
         !a.snapshot.display_identity.empty() && a.snapshot == b.snapshot &&
         a.dxgi_adapter_low == b.dxgi_adapter_low && a.dxgi_adapter_high == b.dxgi_adapter_high &&
         a.target_adapter_low == b.target_adapter_low && a.target_adapter_high == b.target_adapter_high &&
         a.target_id == b.target_id && a.device_name == b.device_name &&
         a.color_space == b.color_space && a.bits_per_color == b.bits_per_color &&
         a.advanced_color_mode == b.advanced_color_mode && a.sdr_white_level == b.sdr_white_level &&
         contains_roi(b.snapshot.capture_size_px, roi);
}

// One outstanding shot. Setup failure consumes the same interval as an
// unanswered request, so even an indefinitely static source can recover.
struct RefreshRequest {
  std::uint64_t generation{}, revision{};
  CaptureTime source_floor{}, lower{}, expires{};
  bool claim(const CastVideoPlan& p, CaptureTime floor, CaptureTime now) noexcept {
    constexpr auto lifetime = std::chrono::milliseconds(500);
    if (!p.generation || !p.admission_revision || p.admission_revision > p.revision ||
        p.suspended || p.probe || p.generation < generation || p.admission_revision < revision ||
        floor <= CaptureTime{} || floor > now || now > CaptureTime::max() - lifetime) return false;
    if (p.admission_revision == revision &&
        (generation != p.generation || source_floor != floor || now < expires)) return false;
    generation = p.generation;
    revision = p.admission_revision;
    source_floor = floor;
    lower = now;  // Only the supplemental pool needs this attempt's lower bound.
    expires = now + lifetime;
    return true;
  }
  bool current(const CastVideoPlan& p, CaptureTime now) const noexcept {
    return revision && generation == p.generation && revision == p.admission_revision && revision <= p.revision &&
           !p.probe && !p.suspended && now >= lower && now < expires;
  }
  CaptureRejection rejection(std::int64_t source, CaptureTime received, CaptureTime now) const noexcept {
    if (!revision) return {CastMetric::win_reject_gate};
    if (auto why = capture_time_rejection(source, received, lower)) return why;
    if (received > now) return {CastMetric::win_reject_clock};
    if (now >= expires) return {CastMetric::win_reject_expired};
    return {};
  }
  bool accepts(std::int64_t source, CaptureTime received, CaptureTime now) const noexcept {
    return !rejection(source, received, now);
  }
  bool accepts(const CastVideoPlan& plan, const windows_cast::CaptureEvidence& evidence, std::int64_t source,
               CaptureTime received, CaptureTime now) const noexcept {
    return current(plan, now) && accepts(source, received, now) &&
           evidence.matches(plan, capture_point(source), received, source_floor);
  }
};

struct RetainedSurface {
  std::uint64_t generation{}, revision{};
  bool operator==(const RetainedSurface&) const = default;
  std::optional<std::uint64_t> lookup(std::uint64_t wanted, bool idle) const noexcept {
    if (!idle || !generation || wanted != generation) return {};
    return revision;
  }
  bool matches(const CastVideoPlan& plan, std::uint64_t mark, bool reusable) const noexcept {
    return generation && generation == plan.generation && mark == revision &&
           (mark == plan.admission_revision ||
            (mark && mark < plan.admission_revision && reusable));
  }
};

// Preserve the actual source evidence across encoder retries and static IDRs.
// Only the first hardware acceptance of this original counts as a submission.
struct FrozenSurfaceCapture {
  CastVideoPlan plan;
  windows_cast::CaptureEvidence evidence;
  std::int64_t first_pts;
  bool submitted{};

  [[nodiscard]] bool matches(RetainedSurface surface, const CastVideoPlan& current) const {
    return surface.generation == plan.generation && surface.generation == current.generation &&
           surface.revision && surface.revision == plan.admission_revision &&
           surface.revision < current.admission_revision && evidence.matches(plan);
  }
};

// Conversion uses a single texture registered with the encoder. Crossing
// an admission boundary may overwrite it before async output is accepted.
// Preserve a copy per outstanding origin, never one copy per picture.
template<class Image>
class ProtectedHistory {
 public:
  template<class Sender>
  void prune(const Sender& sender, std::uint64_t generation) {
    auto accepted = [&](RetainedSurface id) {
      return id.generation == generation && id.revision && sender.accepted_capture(generation, id.revision);
    };
    if (accepted_.id.generation && !accepted(accepted_.id)) accepted_ = {};
    for (auto& slot : pending_) {
      if (!slot.id.generation) continue;
      if (accepted(slot.id)) {
        accepted_ = std::move(slot);
        slot = {};
      } else if (slot.id.generation != generation || slot.id.revision < accepted_.id.revision ||
                 !sender.pending_capture(generation, slot.id.revision)) {
        slot = {};
      }
    }
  }

  template<class Sender, class Copy>
  bool preserve(const Sender& sender, RetainedSurface old, RetainedSurface next, Copy copy) {
    if (old == next) return true;
    prune(sender, next.generation);
    if (!old.revision || old.generation != next.generation) return true;
    Entry* target{};
    if (sender.accepted_capture(old.generation, old.revision)) {
      target = &accepted_;
    } else if (sender.pending_capture(old.generation, old.revision)) {
      for (auto& slot : pending_) {
        if (slot.id == old) { target = &slot; break; }
        if (!target && !slot.id.generation) target = &slot;
      }
      if (!target) return false;
    } else {
      return true;
    }
    auto image = copy();
    if (!image) return false;
    *target = {old, std::move(image)};
    return true;
  }

  template<class Sender>
  std::optional<std::uint64_t> select(const Sender& sender, RetainedSurface front,
                                      const CastVideoPlan& plan, bool idle) {
    prune(sender, plan.generation);
    if (!idle || !plan.generation) return {};
    const auto reusable = [&](RetainedSurface id) {
      return id.generation == plan.generation && id.revision < plan.admission_revision &&
             sender.reusable_capture(plan, id.revision);
    };
    if (front == RetainedSurface{plan.generation, plan.admission_revision} || reusable(front))
      return front.revision;
    if (reusable(accepted_.id)) return accepted_.id.revision;
    for (const auto& slot : pending_) {
      if (reusable(slot.id)) return slot.id.revision;
    }
    return {};
  }

  template<class Sender>
  Image restore(const Sender& sender, const CastVideoPlan& plan, RetainedSurface id) const {
    if (id.generation != plan.generation || !sender.reusable_capture(plan, id.revision)) return {};
    if (id == accepted_.id) return accepted_.image;
    for (const auto& slot : pending_) {
      if (id == slot.id) return slot.image;
    }
    return {};
  }

 private:
  struct Entry {
    RetainedSurface id;
    Image image{};
  };
  Entry accepted_;
  std::array<Entry, 8> pending_{};  // Sender admits at most eight pending inputs.
};

template<class Inbox, class Session, class Pool>
void retire_refresh(Inbox& inbox, Session& session, Pool& pool) noexcept {
  inbox.close();
  try { if (session) session.Close(); } catch (...) {}
  try { if (pool) pool.Close(); } catch (...) {}
}

}  // namespace hdrshot::windows_recording_video_detail

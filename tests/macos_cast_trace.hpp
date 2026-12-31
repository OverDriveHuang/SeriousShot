#pragma once

#include "ports/cast_trace.hpp"
#include <array>
#include <atomic>

namespace hdrshot::test {

// The native probes run on worker, UI and VT callback threads. The test
// observer records only the same fixed counters exposed by the port.
struct TraceTotals : CastTrace {
  std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(CastMetric::count)> values{};
  std::atomic<bool> enabled{true};
  std::atomic<std::uint64_t> paired_rejections{};
  std::atomic<std::uint64_t> mismatched_batches{};
  void batch(std::initializer_list<CastPoint> points) noexcept override {
    using M = CastMetric;
    int total{}, cause{}, stale{}, replaced{}, source{}, display{}, both{};
    for (auto [metric, value, op] : points) {
      if (op != CastOp::add || value != 1) continue;
      total += metric == M::capture_reject;
      cause += metric >= M::mac_reject_pts_nonnumeric && metric <= M::mac_reject_no_bound;
      stale += metric == M::stale;
      stale -= metric >= M::mac_stale_retry && metric <= M::mac_stale_defer_bound;
      replaced += metric == M::replaced;
      replaced -= metric >= M::mac_replace_pending && metric <= M::mac_replace_newer;
      source += (metric >= M::source_ahead_le1ms && metric <= M::source_ahead_gt100ms) ||
                metric == M::source_ahead_invalid;
      display += (metric >= M::mac_display_ahead_le1ms && metric <= M::mac_display_ahead_gt100ms) ||
                 metric == M::mac_display_ahead_invalid;
      both += metric == M::mac_both_ahead;
    }
    if (active() && total && cause) ++paired_rejections;
    if (active() && (total != cause || stale || replaced || source > 1 || display > 1 ||
                     both != (source && display))) ++mismatched_batches;
    CastTrace::batch(points);
  }
  bool active() const noexcept override { return enabled.load(); }
  std::uint64_t operator[](CastMetric metric) const { return values[static_cast<std::size_t>(metric)].load(); }
  void add(CastMetric metric, std::uint64_t n) noexcept override {
    if (active()) values[static_cast<std::size_t>(metric)].fetch_add(n);
  }
  void last(CastMetric metric, std::uint64_t n) noexcept override {
    if (active()) values[static_cast<std::size_t>(metric)].store(n);
  }
  void peak(CastMetric metric, std::uint64_t n) noexcept override {
    if (!active()) return;
    auto& value = values[static_cast<std::size_t>(metric)];
    auto prior = value.load();
    while (prior < n && !value.compare_exchange_weak(prior, n)) {}
  }
};

}  // namespace hdrshot::test

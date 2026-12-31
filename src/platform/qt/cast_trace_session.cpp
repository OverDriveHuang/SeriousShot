#include "platform/qt/cast_trace_session.hpp"
#include "platform/qt/cast_trace_fields.hpp"

#include <QThreadPool>
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <limits>
#include <mutex>
#include <utility>

namespace hdrshot {
namespace {
using U64 = std::uint64_t;
using M = CastMetric;
using namespace cast_fields;
constexpr U64 second = 1'000'000;
constexpr U64 max_json = (U64{1} << 53) - 1;
constexpr std::size_t index(M m) { return static_cast<std::size_t>(m); }
static_assert(wire_count <= native_count);

template <class Clock>
U64 time_us() noexcept {
  return static_cast<U64>(std::chrono::duration_cast<std::chrono::microseconds>(
      Clock::now().time_since_epoch()).count());
}

bool number(const QJsonValue& value, U64& out) {
  const auto n = value.toInteger(-1);
  if (n < 0 || static_cast<U64>(n) > max_json) return false;
  out = static_cast<U64>(n);
  return true;
}

bool gauge(CastPoint point) {
  if (point.op != CastOp::last) return false;
  const auto m = point.metric;
  return m == M::queue_depth || (m >= M::plan_fps && m <= M::rebuild) ||
         (m >= M::applied_fps && m <= M::apply_status) || (m >= M::width && m <= M::bits);
}

struct Values {
  std::array<U64, native_count> data{};
  std::bitset<native_count> seen;
  void put(CastPoint p) noexcept {
    const auto i = index(p.metric);
    seen.set(i);
    auto& v = data[i];
    switch (p.op) {
      case CastOp::add: v += std::min(p.value, std::numeric_limits<U64>::max() - v); break;
      case CastOp::peak: v = std::max(v, p.value); break;
      case CastOp::last: v = p.value; break;
    }
  }
};

struct Row {
  Values values;
  U64 epoch{}, sec{}, span_ms{}, missing{}, sequence{};
  U64 wire_state{}, wire_gap{}, wire_invalid{}, wire_sec{}, wire_lag_ms{};
  bool tail{}, wire{};
};

struct Destination {
  std::weak_ptr<DiagnosticsPort> port;
  std::shared_ptr<const DiagnosticsPort::DetailRevision> revision;
  bool sending;
  U64 attempt;
  // Only the single consumer touches the receipt. Gaps include a full queue
  // or a failed write without inventing a zero-rate second.
  U64 written_epoch{}, written_sequence{};

  void write(const Row& row) {
    if (revision->load() != row.epoch) return;
    auto log = port.lock();
    if (!log) return;
    DiagnosticEvent event{};
    event.detail_only = true;
    event.session_id = {attempt};
    event.operation_id = {row.epoch};
    event.subsystem = "cast";
    event.stage = row.wire ? "wire" : sending ? "tx" : "rx";
    event.outcome = row.tail ? "tail" : "second";
    auto& fields = event.safe_context;
    fields["sec"] = std::to_string(row.sec);
    fields["span_ms"] = std::to_string(row.span_ms);
    fields["missing"] = std::to_string(row.missing);
    const U64 prior = written_epoch == row.epoch ? written_sequence : 0;
    fields["log_lost"] = std::to_string(row.sequence - prior - 1);
    if (sending && !row.wire) {
      fields["wire_state"] = std::to_string(row.wire_state);
      fields["wire_gap"] = std::to_string(row.wire_gap);
      fields["wire_invalid"] = std::to_string(row.wire_invalid);
      fields["wire_sec"] = std::to_string(row.wire_sec);
      fields["wire_lag_ms"] = std::to_string(row.wire_lag_ms);
    }
    for (std::size_t i = 0; i < (row.wire ? wire_count : native_count); ++i) {
      if (row.values.seen[i])
        fields[row.wire ? wire[i] : native[i]] = std::to_string(row.values.data[i]);
    }
    if (revision->load() == row.epoch && log->record(event)) {
      written_epoch = row.epoch;
      written_sequence = row.sequence;
    }
  }
};

// A single bounded mailbox across attempts. Neither the capture callbacks nor
// the GUI pump ever call record(), wait for a writer, or join it at stop.
class Mailbox {
  struct Entry { std::shared_ptr<Destination> target; Row row; };
  std::mutex lock_;
  std::array<Entry, 16> queue_{};
  std::size_t first_{}, size_{};
  bool running_{};

  void drain() {
    for (;;) {
      Entry entry;
      {
        std::scoped_lock lock(lock_);
        if (!size_) {
          running_ = false;
          return;
        }
        entry = std::move(queue_[first_]);
        first_ = (first_ + 1) % queue_.size();
        --size_;
      }
      try {
        entry.target->write(entry.row);
      } catch (...) {
        // Observability must not fail the application or strand the mailbox.
      }
    }
  }
 public:
  static void post(const std::shared_ptr<Destination>& target, const Row& row) {
    static auto shared = std::make_shared<Mailbox>();
    auto& box = *shared;
    {
      std::scoped_lock lock(box.lock_);
      if (box.size_ == box.queue_.size()) {
        if (!row.tail) return;
        // Prefer an explicit tail. Displace the newest unsealed row, whose
        // sequence gap can be detected on the next write for that attempt.
        auto offset = box.size_;
        const auto slot = [&](std::size_t i) { return (box.first_ + i) % box.queue_.size(); };
        while (offset && box.queue_[slot(offset - 1)].row.tail) --offset;
        if (!offset) return;  // Bounded even across many rapid start/stop cycles.
        for (auto n = offset; n < box.size_; ++n)
          box.queue_[slot(n - 1)] = std::move(box.queue_[slot(n)]);
        --box.size_;
      }
      box.queue_[(box.first_ + box.size_) % box.queue_.size()] = {target, row};
      ++box.size_;
      if (std::exchange(box.running_, true)) return;
    }
    QThreadPool::globalInstance()->start([keep = shared] { keep->drain(); });
  }
};
}  // namespace

struct CastTraceSession::State {
  Clock wall, monotonic;
  std::shared_ptr<Destination> sink;
  std::atomic<bool> closed{};
  U64 sealed_at{};
  bool published{};
  std::mutex lock;
  Values gauges;
  std::array<Values, 8> ring{};
  U64 epoch{}, origin{}, started{}, newest{}, next{};

  // Owned by the Qt thread. Route rebinding has independent serial numbers.
  U64 posted_epoch{}, posted{}, serial{}, outstanding{}, requested_epoch{}, requested_at{};
  U64 support{}, sample_epoch{}, last_sample{}, gaps{}, invalid{};

  State(Clock w, Clock m, std::shared_ptr<Destination> target)
      : wall(w), monotonic(m), sink(std::move(target)) {
    // Even a completely idle source must produce a visible zero count.
    if (sink->sending) {
      for (auto key : {M::capture, M::complete, M::replaced, M::picked, M::refresh, M::convert,
                       M::submit, M::submitted, M::encoded, M::encoded_bytes, M::idr, M::sink_in,
                       M::queue_in, M::queue_reject, M::queue_evict, M::queue_out, M::pipe_write})
        gauges.put({key, 0});
    } else {
      for (auto key : {M::received, M::received_bytes, M::rx_queue, M::decode, M::decoded, M::selected,
#ifdef _WIN32
                       M::presented
#else
                       M::render_submit
#endif
                      }) gauges.put({key, 0});
    }
    const U64 initial = sink->revision->load();
    if (initial & 1) advance(initial);
  }

  void open_second(U64 sec) noexcept {
    auto& slot = ring[sec % ring.size()];
    slot = gauges;
    if (gauges.seen[index(M::queue_depth)])
      slot.put({M::queue_peak, gauges.data[index(M::queue_depth)], CastOp::peak});
  }

  // The only sample timestamp is taken under this short lock. Native threads
  // cannot reopen a published second. At most eight empty seconds are filled.
  U64 advance(U64 revision) noexcept {
    const auto now = monotonic();
    if (revision != epoch) {
      epoch = revision;
      origin = now;
      started = wall();
      next = newest = started / second;
      open_second(newest);
    }
    const U64 current = started + (now - origin);
    const U64 sec = current / second;
    if (sec > newest + ring.size()) newest = sec - ring.size();
    while (newest < sec) open_second(++newest);
    return current;
  }

  void post(Row& row) {
    if (row.epoch != posted_epoch) {
      posted_epoch = row.epoch;
      posted = 0;
    }
    row.sequence = ++posted;
    Mailbox::post(sink, row);
  }
};

std::shared_ptr<CastTraceSession> CastTraceSession::create(std::weak_ptr<DiagnosticsPort> port,
                                                           bool sending) {
  const auto target = port.lock();
  if (!target) return {};
  auto revision = target->detail_revision();
  if (!revision) return {};
  return std::shared_ptr<CastTraceSession>(new CastTraceSession(
      std::move(port), std::move(revision), sending, time_us<std::chrono::system_clock>,
      time_us<std::chrono::steady_clock>));
}

CastTraceSession::CastTraceSession(std::weak_ptr<DiagnosticsPort> port,
    std::shared_ptr<const DiagnosticsPort::DetailRevision> revision, bool sending,
    Clock wall, Clock monotonic) {
  static std::atomic<U64> attempts{};
  state_ = std::make_unique<State>(wall, monotonic, std::make_shared<Destination>(
      Destination{std::move(port), std::move(revision), sending, ++attempts}));
}
CastTraceSession::~CastTraceSession() = default;

bool CastTraceSession::active() const noexcept {
  return !state_->closed.load() && (state_->sink->revision->load() & 1);
}
void CastTraceSession::add(M key, U64 value) noexcept { batch({{key, value}}); }
void CastTraceSession::peak(M key, U64 value) noexcept { batch({{key, value, CastOp::peak}}); }
void CastTraceSession::last(M key, U64 value) noexcept { batch({{key, value, CastOp::last}}); }

void CastTraceSession::batch(std::initializer_list<CastPoint> points) noexcept {
  auto& s = *state_;
  const auto revision = s.sink->revision->load();
  if (s.closed.load() || (!(revision & 1) && std::none_of(points.begin(), points.end(), gauge))) return;
  std::scoped_lock lock(s.lock);
  if (s.closed.load()) return;
  const bool collect = (revision & 1) && s.sink->revision->load() == revision;
  if (collect) s.advance(revision);
  for (auto point : points) {
    if (index(point.metric) >= native_count) continue;
    // Keep only current plan/depth state across mode changes, never counters.
    if (gauge(point)) s.gauges.put(point);
    if (collect) s.ring[s.newest % s.ring.size()].put(point);
  }
}

void CastTraceSession::seal() noexcept {
  auto& s = *state_;
  std::scoped_lock lock(s.lock);
  if (s.closed.exchange(true)) return;
  const auto revision = s.sink->revision->load();
  if (revision & 1) s.sealed_at = s.advance(revision);
}

void CastTraceSession::tick() { publish(false); }
void CastTraceSession::close() {
  seal();
  publish(true);
}

void CastTraceSession::publish(bool closing) {
  auto& s = *state_;
  if (s.published) return;
  std::array<Row, 8> rows;
  std::size_t count{};
  {
    std::scoped_lock lock(s.lock);
    closing = closing || s.closed.load();
    s.published = closing;
    const auto epoch = s.sink->revision->load();
    if (!(epoch & 1) || (closing && epoch != s.epoch)) return;
    const auto now = closing ? s.sealed_at : s.advance(epoch);
    const auto oldest = s.newest >= s.ring.size() ? s.newest - s.ring.size() + 1 : 0;
    const auto start = std::max(s.next, oldest);
    for (auto sec = start; sec < s.newest + (closing ? 1 : 0); ++sec) {
      auto& row = rows[count++];
      row.epoch = epoch;
      row.sec = sec;
      row.values = s.ring[sec % s.ring.size()];
      row.missing = sec - s.next;
      s.next = sec + 1;
      row.tail = sec == s.newest;
      const auto from = std::max(s.started, sec * second);
      const auto until = row.tail ? now : (sec + 1) * second;
      row.span_ms = (until - from) / 1000;
    }
  }
  for (std::size_t i = 0; i < count; ++i) {
    auto& row = rows[i];
    // A previous epoch's unreturned request still occupies the only slot.
    const bool current = s.sample_epoch == row.epoch;
    const auto cutoff = closing ? s.origin + (s.sealed_at - s.started) : s.monotonic();
    row.wire_lag_ms = s.outstanding && cutoff >= s.requested_at ? (cutoff - s.requested_at) / 1000 : 0;
    row.wire_sec = current ? s.last_sample : 0;
    row.wire_state = row.wire_lag_ms >= 2000 ? 4 : row.wire_sec ? 3 : s.support;
    row.wire_gap = current ? s.gaps : 0;
    row.wire_invalid = current ? s.invalid : 0;
    s.post(row);
  }
}

void CastTraceSession::ready(const QJsonValue& capability) {
  // Older workers treat an unknown command as fatal.
  state_->support = capability.toInteger(-1) == 1 ? 2 : 1;
}

QJsonObject CastTraceSession::request(const QString& session, bool pipe_available) {
  auto& s = *state_;
  if (s.closed.load() || !s.sink->sending || session.isEmpty() || s.support != 2 ||
      !pipe_available || s.outstanding || s.serial >= max_json) return {};
  const U64 revision = s.sink->revision->load();
  const U64 desired = (revision & 1) ? revision : 0;
  const U64 now = s.monotonic();
  if (desired == s.requested_epoch && (!desired || now - s.requested_at < second / 2)) return {};
  s.requested_epoch = desired;
  s.requested_at = now;
  s.outstanding = ++s.serial;
  return {{"op", "trace"}, {"session", session}, {"serial", static_cast<qint64>(s.serial)},
          {"epoch", static_cast<qint64>(desired)}};
}

void CastTraceSession::receive(const QString& session, const QJsonObject& response) {
  auto& s = *state_;
  U64 serial{};
  if (s.closed.load() || !s.outstanding || response["op"] != "trace" || response["session"] != session ||
      !number(response["serial"], serial) || serial != s.outstanding) return;
  s.outstanding = 0;
  Row row;
  if (!s.requested_epoch || s.sink->revision->load() != s.requested_epoch ||
      !number(response["epoch"], row.epoch) || row.epoch != s.requested_epoch) return;
  if (s.sample_epoch != row.epoch) {
    s.sample_epoch = row.epoch;
    s.last_sample = s.gaps = s.invalid = 0;
  }
  const auto sample = response["sample"].toObject();
  if (response.size() == 5 && response["sample"].isObject() && sample.isEmpty()) return;
  auto valid = [&] {
    if (response.size() != 5 || sample.size() != wire_count + 3 ||
        !number(sample["sec"], row.sec) || !number(sample["span_ms"], row.span_ms) ||
        !number(sample["missing"], row.missing) || row.sec <= s.last_sample ||
        !row.span_ms || row.span_ms > 1000) return false;
    for (std::size_t i = 0; i < wire_count; ++i) {
      if (!number(sample[wire[i]], row.values.data[i])) return false;
      row.values.seen.set(i);
    }
    return true;
  };
  if (!valid()) {
    ++s.invalid;  // A subsequent jump in sec reports lost seconds separately.
    return;
  }
  if (s.last_sample) row.missing = std::max(row.missing, row.sec - s.last_sample - 1);
  s.gaps += row.missing;
  s.last_sample = row.sec;
  row.wire = true;
  s.post(row);
}
}  // namespace hdrshot

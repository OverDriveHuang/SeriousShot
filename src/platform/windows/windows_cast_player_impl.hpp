#pragma once

#include "platform/windows/windows_cast_audio.hpp"
#include "platform/windows/windows_cast_moonlight_playout.hpp"
#include "platform/windows/windows_cast_playback.hpp"
#include "platform/windows/windows_cast_video.hpp"

#include <QEvent>
#include <QLoggingCategory>
#include <QPlatformSurfaceEvent>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>

namespace hdrshot::windows_cast {

Q_DECLARE_LOGGING_CATEGORY(cast_playout)

// Production supplies Video. The worker tests use an in-memory output to
// exercise the same ownership, presentation gate and retirement sequence.
template<class Output>
class Player final : public QObject, public CastPlayer {
 public:
  Player(QWidget* surface, HWND hwnd, CastMedia media, CastPlaybackEvents events,
         Audio::Driver driver = {}, std::optional<std::chrono::milliseconds> split_lead = {})
      : surface_(surface), hwnd_(hwnd), media_(std::move(media)), events_(std::move(events)),
        audio_(std::move(driver)), play_(media_, split_lead, events_.trace),
        playout_wake_(split_lead.has_value()) {
    if (play_.capable) audio_.schedule(-1, {}, play_.split_lead.has_value());
    surface->installEventFilter(this);
    connect(&watch_, &QTimer::timeout, this, [this] {
      if (!surface_ || !IsWindow(hwnd_) || !audio_.healthy()) fail();
    });
    watch_.start(100);
    worker_ = std::thread([this] { render(); });
  }

  ~Player() override {
    if (surface_) surface_->removeEventFilter(this);
    shutdown();
    // Direct users without a receiver must still keep the HWND alive. In the
    // normal receiver path retire() has already moved both threads away.
    if (worker_.joinable()) worker_.join();
  }

  void retire(std::function<void()> released) override {
    if (*retired_) return;
    *retired_ = true;
    if (surface_) surface_->removeEventFilter(this);
    shutdown();
    QThreadPool::globalInstance()->start(
        [video = std::move(worker_), audio = audio_.retire(),
         done = std::move(released)]() mutable {
          if (video.joinable()) video.join();
          if (audio.joinable()) audio.join();
          done();
        });
  }

  void video(qint64 pts, bool key, QByteArray bytes) override {
    if (closed_) return;
    bool accepted;
    {
      std::lock_guard lock(mutex_);
      const auto clock = play_.queue.clock_pts();
      accepted = play_.video(pts, key, std::move(bytes), VideoQueue::Clock::now());
      if (play_.capable && clock != play_.queue.clock_pts())
        audio_.schedule(play_.queue.clock_pts(), play_.queue.anchor(), play_.split_lead.has_value());
    }
    if (!accepted) return fail();
    wake_workers();
  }

  void audio(qint64 pts, QByteArray pcm) override {
    if (closed_) return;
    if (!play_.allow_audio(pts, pcm.size()) || !audio_.push(pts, pcm)) return fail();
    std::lock_guard lock(mutex_);
    play_.queue.audio_received(pts, pcm.size() / 4, VideoQueue::Clock::now());
  }

  bool set_playback_state(const CastPlaybackState& state) override {
    if (closed_) return false;
    {
      std::lock_guard lock(mutex_);
      const auto change = play_.apply(state, &audio_);
      if (change == Playback::Change::invalid) return false;
      if (change == Playback::Change::none) return true;
      if (change == Playback::Change::generation) {
        refresh_ = true;
        presented_.store(0);
      }
    }
    wake_workers();
    return true;
  }

  QSize native_viewport() const override {
    RECT bounds{};
    if (closed_ || !surface_ || reinterpret_cast<HWND>(surface_->internalWinId()) != hwnd_ ||
        !GetClientRect(hwnd_, &bounds)) return {};
    const QSize pixels(int(bounds.right - bounds.left), int(bounds.bottom - bounds.top));
    return pixels.isEmpty() ? QSize{} : pixels;
  }

  void set_view_layout(const CastViewLayout& layout) override {
    if (closed_ || !layout.valid() || layout.source != media_.size) return;
    {
      std::lock_guard lock(mutex_);
      if (requested_.valid() && (layout.instance != requested_.instance ||
                                 layout.revision <= requested_.revision)) return;
      requested_ = layout;
      if (front_) front_->next = {};
    }
    wake_workers();
  }

  CastViewLayout applied_view_layout() const override {
    if (closed_) return {};
    std::lock_guard lock(mutex_);
    return front_ && eligible(front_->ticket) ? front_->applied : CastViewLayout{};
  }

  CastPlaybackStats playback_stats() const override {
    if (closed_) return {};
    std::unique_lock lock(mutex_, std::try_to_lock);
    // A skipped sample must not renew a viewer's stable-playback lease.
    if (!lock.owns_lock()) return {};
    return play_.snapshot();
  }

  void mute(bool muted) override {
    if (!closed_) audio_.mute(muted);
  }

  std::uint64_t presented() const { return presented_.load(); }

  void mapping(bool enabled) override {
    if (closed_) return;
    {
      std::lock_guard lock(mutex_);
      map_ = enabled && media_.color == "pq";
      refresh_ = true;
    }
    wake_workers();
  }

 protected:
  bool eventFilter(QObject* obj, QEvent* event) override {
    if (obj == surface_ && !closed_) {
      const auto type = event->type();
      if (type == QEvent::Resize) {
        {
          std::lock_guard lock(mutex_);
          if (front_) front_->next = {};
        }
        wake_workers();
      }
      if (type == QEvent::Destroy ||
          (type == QEvent::PlatformSurface &&
           static_cast<QPlatformSurfaceEvent*>(event)->surfaceEventType() ==
               QPlatformSurfaceEvent::SurfaceAboutToBeDestroyed) ||
          (type == QEvent::WinIdChange && reinterpret_cast<HWND>(surface_->internalWinId()) != hwnd_)) {
        fail();
      }
    }
    return false;
  }

 private:
  // Even the last non-blocking DXGI submission can be inside a slow driver.
  // Stop without acquiring its lock. Stop-aware waits cannot miss this signal.
  void shutdown() {
    if (std::exchange(closed_, true)) return;
    watch_.stop();
    stop_.request_stop();
    playout_wake_.notify();
    wake_.notify_all();
    audio_.mute(true);
  }

  void wake_workers() {
    if (play_.split_lead) {
      playout_wake_.notify();
      wake_.notify_all();
    }
    else wake_.notify_one();
  }

  template<class Callback>
  void post(Callback callback) {
    QMetaObject::invokeMethod(this, [retired = retired_, call = std::move(callback)] {
      if (!*retired) call();  // GUI thread only. Never dereference a retired owner.
    }, Qt::QueuedConnection);
  }

  void fail() {
    if (closed_) return;
    const auto generation = play_.state.generation;
    shutdown();
    post([this, generation] {
      if (media_.dynamic) {
        auto callback = events_.failed_generation;
        if (callback) callback(generation);
      } else {
        auto callback = events_.failed;
        if (callback) callback();
      }
    });
  }

  void render() noexcept {
    // The existing mock and native MFT path keep single-thread ownership.
    if constexpr (requires(Output& output) { typename Output::FramePtr; output.moonlight(); }) {
      if (play_.split_lead) return render_split();
    }
    render_serial();
  }

  using Clock = VideoQueue::Clock;
  // A front belongs to a single output and sync group, from the first
  // successful Present until the render worker revokes it. A staged image
  // (including a future, busy or occluded frame) cannot grant eligibility.
  struct Front {
    Playback::Ticket ticket;
    quint64 id;
    CastViewLayout applied{};
    Clock::time_point next{};
    bool queued{};
  };

  // Called under mutex_. SSC1 has generation zero and still needs a sync group.
  bool eligible(Playback::Ticket ticket) const {
    return !stop_.stop_requested() && play_.current(ticket) &&
           (play_.split_lead ? play_.can_present(ticket) : play_.can_present(ticket.generation));
  }

  Clock::time_point layout_deadline() const {
    return front_ && eligible(front_->ticket) ? front_->next : Clock::time_point::max();
  }

  void forget_front() {
    std::lock_guard lock(mutex_);
    front_.reset();
  }

  void notify_first(quint64 id) {
    if (closed_) return;
    quint64 generation;
    {
      std::lock_guard lock(mutex_);
      if (!front_ || front_->id != id || !eligible(front_->ticket) || !front_->applied.valid()) return;
      generation = front_->ticket.generation;
      if (first_generation_notified_ == generation) return;
      first_generation_notified_ = generation;
    }
    if (media_.dynamic) {
      auto callback = events_.first_frame_generation;
      if (callback) callback(generation);
    } else {
      auto callback = events_.first_frame;
      if (callback) callback();
    }
  }

  // Record the submission under the same lock as the media validity check.
  // A concurrent decoder failure can revoke, but never recreate, this front.
  void record_front(Playback::Ticket ticket, bool submitted) {
    if (submitted && !front_ && eligible(ticket)) front_.emplace(Front{ticket, ++next_front_});
    // Standalone HWND clients have no GUI layout stream. Recheck native
    // size on their ordinary polls even when a hidden Qt resize was deferred.
    if (front_ && !requested_.valid() && front_->applied.valid() &&
        front_->next == Clock::time_point::max()) front_->next = {};
  }

  // At most one geometry transaction per pass. Consume the wake before
  // unlocking so a newer request arriving in Commit cannot get lost.
  void compose(Output& output, Playback::Ticket ticket) {
    using namespace std::chrono_literals;
    CastViewLayout requested;
    quint64 id;
    {
      std::lock_guard lock(mutex_);
      if (!eligible(ticket)) return;
      if (!front_ || front_->ticket != ticket || front_->next > Clock::now()) return;
      front_->next = Clock::time_point::max();
      id = front_->id;
      requested = requested_;
    }
    const PresentationGate gate{mutex_, [this, id, ticket] {
      return front_ && front_->id == id && eligible(ticket);
    }};
    CastViewLayout applied;
    if (!output.compose(requested, gate, applied)) throw std::runtime_error("HEVC composition");
    {
      std::lock_guard lock(mutex_);
      if (!gate.current()) return;
      if (!applied.valid()) {
        // A transient native extent mismatch doesn't consume the Present.
        front_->next = std::min(front_->next, Clock::now() + 16ms);
        return;
      }
      front_->applied = applied;
      if (std::exchange(front_->queued, true)) return;
    }
    post([this, id] { notify_first(id); });
  }

  template<class Frames>
  struct DecodeLane {
    Frames frames;
    Playback::Ticket ticket;
    std::optional<VideoQueue::Clock::time_point> decoding_due;
    std::optional<VideoQueue::Clock::time_point> catch_up_until;
    std::uint64_t revision{};
    bool failed{};
    bool rebuild{};
  };

  template<class Frames>
  void seal_split_failure(Output& output, DecodeLane<Frames>& lane, quint64 generation,
                          bool may_rebuild, Playback::Ticket failed_ticket, CastMetric error) {
    const bool rebuild = may_rebuild && output.device_lost();
    {
      std::lock_guard lock(mutex_);
      if (stop_.stop_requested() || !play_.active(generation) || lane.failed) return;
      if (play_.trace && lane.ticket == failed_ticket && play_.current(failed_ticket))
        play_.trace->add(error);
      lane.failed = true;
      front_.reset();
      lane.rebuild = rebuild;
      if (rebuild) play_.lose_reference(true);
    }
    wake_workers();
    if (!rebuild) post_generation_failure(generation);
  }

  template<class Frames>
  void decode_split(Output& output, DecodeLane<Frames>& lane, quint64 generation,
                    bool may_rebuild, std::stop_token stop) noexcept {
    const auto done = [&] {
      return stop.stop_requested() || stop_.stop_requested() || !play_.active(generation) || lane.failed;
    };
    const auto valid = [&](Playback::Ticket ticket) {
      return lane.ticket == ticket && play_.current(ticket);
    };
    std::optional<Playback::Ticket> decoder_ticket;
    Playback::Ticket decoding;
    try {
      for (;;) {
        VideoQueue::Packet packet{};
        Playback::Ticket ticket;
        {
          std::unique_lock lock(mutex_);
          wake_.wait(lock, stop, [&] {
            return done() || (valid(lane.ticket) && !lane.frames.full() && !play_.queue.empty());
          });
          if (done()) return;
          ticket = lane.ticket;
          packet = play_.queue.pop();
          lane.decoding_due = packet.due;
        }
        if (decoder_ticket != ticket) {
          if (!packet.key) throw std::runtime_error("HEVC sync without IDR");
          if (decoder_ticket) output.reset_decode();
          decoder_ticket = ticket;
          std::lock_guard lock(mutex_);
          if (done()) return;
          if (!valid(ticket)) continue;
        }
        decoding = ticket;
        if (play_.trace) play_.trace->add(CastMetric::decode);
        const auto decoded = output.decode_frame(packet.pts, packet.key, packet.bytes);
        using Status = typename Output::DecodeStatus;
        if (decoded.status == Status::fatal) throw std::runtime_error("HEVC decode");
        if (decoded.frames.size() > 1) throw std::runtime_error("HEVC access unit returned multiple pictures");
        decoding = {};
        {
          std::lock_guard lock(mutex_);
          if (done()) return;
          lane.decoding_due.reset();
          ++lane.revision;
          if (!valid(ticket)) continue;
          if (decoded.status == Status::need_key) {
            play_.lose_reference();
          } else if (!decoded.frames.empty()) {
            const auto& frame = decoded.frames.front();
            if (frame && play_.mark_decoded(ticket, frame->pts_us)) {
              if (play_.trace)
                play_.trace->batch({{CastMetric::decoded},
                                    {frame->hardware ? CastMetric::hardware : CastMetric::software},
                                    {CastMetric::decoded_pts_us, static_cast<std::uint64_t>(frame->pts_us),
                                     CastOp::last}});
              auto& queue = play_.queue;
              const auto now = VideoQueue::Clock::now();
              // Preserve the source clock when a cold decoder has already
              // missed whole slots. Drain validated successors without
              // flooding DXGI with a burst of overdue pictures.
              if (queue.awaiting_decode() && !queue.empty() && queue.due() <= now)
                lane.catch_up_until = now + moonlight_catch_up_window;
              const auto due = queue.decoded_due(frame->pts_us, now);
              audio_.decoded(frame->pts_us, queue.anchor());
              if (due) lane.frames.push(frame, *due);
            }
          }
        }
        wake_workers();
      }
    } catch (...) {
      if (!stop.stop_requested())
        seal_split_failure(output, lane, generation, may_rebuild, decoding, CastMetric::decode_error);
    }
  }

  bool show_split(Output& output, quint64 generation, bool may_rebuild) {
    using Frames = MoonlightFrames<typename Output::FramePtr>;
    DecodeLane<Frames> lane;
    {
      std::lock_guard lock(mutex_);
      lane.ticket = play_.ticket();
    }
    std::jthread decoder([&](std::stop_token token) {
      decode_split(output, lane, generation, may_rebuild, token);
    });
    Playback::Ticket rendering;
    try {
      present_split(output, lane, generation, rendering);
    } catch (...) {
      // Report while the GUI is still available, before joining a driver
      // call already in progress on the decoder worker.
      seal_split_failure(output, lane, generation, may_rebuild, rendering, CastMetric::render_error);
    }
    // Revoke GUI callbacks and isolate the surface before a potentially
    // blocking decoder join. A failed device is torn down after the join.
    forget_front();
    if (!output.conceal() && !stop_.stop_requested())
      seal_split_failure(output, lane, generation, may_rebuild, rendering, CastMetric::render_error);
    decoder.request_stop();
    decoder.join();
    return lane.rebuild;
  }

  template<class Frames>
  void present_split(Output& output, DecodeLane<Frames>& lane, quint64 generation,
                     Playback::Ticket& rendering) {
    using namespace std::chrono_literals;
    const auto stop = stop_.get_token();
    PlayoutWake::Timer timer(playout_wake_);
    // Busy/occluded can retry the same image without another selection.
    qint64 staged_pts{-1}, submitted_pts{-1};
    std::optional<bool> reported;
    auto poll = VideoQueue::Clock::now();
    for (;;) {
      typename Frames::Storage discarded;
      typename Output::FramePtr selected;
      Playback::Ticket ticket;
      std::size_t skipped{};
      bool mapping{};
      bool reset{};
      bool drain_only{};
      bool layout_only{};
      {
        std::unique_lock lock(mutex_);
        const auto inactive = [&] {
          return stop.stop_requested() || !play_.active(generation) || lane.failed;
        };
        if (inactive()) return;
        ticket = play_.ticket();
        const auto now = VideoQueue::Clock::now();
        if (lane.ticket != ticket) {
          front_.reset();
          discarded = lane.frames.clear();
          lane.ticket = ticket;
          lane.catch_up_until.reset();
          lane.decoding_due.reset();
          reported.reset();
          staged_pts = submitted_pts = -1;
          reset = true;
        } else {
          const bool overdue_input = (!play_.queue.empty() && play_.queue.due() <= now) ||
                                    (lane.decoding_due && *lane.decoding_due <= now);
          const bool catching_up = lane.catch_up_until && now < *lane.catch_up_until && overdue_input;
          if (catching_up) {
            lane.frames.prune(now, discarded, skipped);
            drain_only = skipped > 0;
          } else {
            selected = lane.frames.select(now, discarded, skipped);
            if (!overdue_input) lane.catch_up_until.reset();
            else if (lane.catch_up_until && selected)
              lane.catch_up_until = now + moonlight_catch_up_window;
          }
          if ((!selected && !refresh_ && now < poll && !drain_only) ||
              (catching_up && !drain_only)) {
            const auto layout = layout_deadline();
            if (layout > now) {
              const auto media = catching_up ? *lane.catch_up_until :
                  lane.frames.empty() ? poll : std::min(poll, lane.frames.due());
              const auto deadline = std::min(media, layout);
              const auto revision = lane.revision;
              const auto received = play_.stats.received_pts_us;
              if (!timer.wait_until(lock, deadline))
                wake_.wait_until(lock, stop, deadline, [&] {
                  return inactive() || ticket != play_.ticket() || revision != lane.revision ||
                         received != play_.stats.received_pts_us || (!catching_up && refresh_) ||
                         layout_deadline() <= Clock::now();
                });
              continue;
            }
            layout_only = true;
          }
          mapping = map_;
          if (!drain_only && !layout_only) refresh_ = false;
          if (selected) {
            play_.mark_selected(selected->pts_us);
            staged_pts = selected->pts_us;
            if (play_.trace) {
              const CastPoint pts{CastMetric::selected_pts_us, static_cast<std::uint64_t>(staged_pts),
                                  CastOp::last};
              if (skipped)
                play_.trace->batch({{CastMetric::selected}, pts, {CastMetric::late_drop, skipped}});
              else
                play_.trace->batch({{CastMetric::selected}, pts});
            }
          } else if (skipped && play_.trace) {
            play_.trace->add(CastMetric::late_drop, skipped);
          }
        }
      }
      if (selected || reset || drain_only) wake_.notify_all();
      for (std::size_t index = 0; index < skipped; ++index) {
        qCDebug(cast_playout) << "Skipped expired video PTS" << discarded[index].frame->pts_us;
      }
      discarded = {};
      rendering = ticket;
      if (drain_only || layout_only) {
        compose(output, ticket);
        continue;
      }
      if (reset) {
        output.discard_staged();
        if (!output.conceal()) throw std::runtime_error("HEVC conceal");
        continue;
      }
      const PresentationGate gate{mutex_, [this, &lane, ticket] {
        return !stop_.stop_requested() && !lane.failed && play_.can_present(ticket);
      }};
      const auto previous = output.presented();
      if ((selected && !output.stage_frame(selected)) || !output.refresh(mapping, gate))
        throw std::runtime_error("HEVC presentation");
      poll = VideoQueue::Clock::now() + 100ms;
      const auto count = output.presented();
      using Status = typename Output::PresentStatus;
      const auto status = output.last_present_status();
      if (status == Status::busy || status == Status::occluded)
        qCDebug(cast_playout) << "Video presentation unavailable"
                            << (status == Status::busy ? "busy" : "occluded")
                            << (selected ? selected->pts_us : -1);
      {
        std::lock_guard lock(mutex_);
        if (stop.stop_requested()) return;
        if (lane.failed || !play_.current(ticket)) continue;
        if (play_.trace && staged_pts >= 0) {
          if (status == Status::submitted && count > previous) {
            play_.trace->add(staged_pts == submitted_pts ? CastMetric::redraw : CastMetric::presented);
            submitted_pts = staged_pts;
          } else if (status == Status::busy) {
            play_.trace->add(CastMetric::busy);
          } else if (status == Status::occluded) {
            play_.trace->add(CastMetric::occluded);
          } else if (status == Status::rejected) {
            play_.trace->add(CastMetric::gate_drop);
            staged_pts = -1;
          }
        }
        record_front(ticket, status == Status::submitted && count > previous);
        presented_.store(count);
      }
      const bool can_map = output.can_map();
      if (reported != can_map) {
        reported = can_map;
        post([this, can_map, ticket] {
          if (!live_ticket(ticket)) return;
          auto callback = events_.can_map;
          if (callback) callback(can_map);
        });
      }
      compose(output, ticket);
    }
  }

  bool live_ticket(Playback::Ticket ticket) {
    if (closed_) return false;
    std::lock_guard lock(mutex_);
    return split_failed_generation_ != ticket.generation && play_.current(ticket);
  }

  void post_generation_failure(quint64 generation) {
    {
      std::lock_guard lock(mutex_);
      if (stop_.stop_requested() || !play_.active(generation) || split_failed_generation_ == generation)
        return;
      split_failed_generation_ = generation;
    }
    post([this, generation] {
      if (!closed_ && play_.active(generation)) fail();
    });
  }

  void render_split() noexcept {
    const auto stop = stop_.get_token();
    quint64 rebuilt_generation{};
    for (;;) {
      quint64 generation{};
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, stop, [&] {
          return play_.active(play_.state.generation);
        });
        if (stop.stop_requested()) return;
        generation = play_.state.generation;
      }
      std::unique_ptr<Output> output;
      bool rebuild{};
      try {
        output = std::make_unique<Output>(hwnd_, media_);
        if (stop.stop_requested()) return;
        if (!output->moonlight()) throw std::runtime_error("Moonlight playback unavailable");
        rebuild = show_split(*output, generation, rebuilt_generation != generation);
      } catch (...) {
        if (stop.stop_requested()) return;
        post_generation_failure(generation);
      }
      output.reset();
      if (rebuild) {
        rebuilt_generation = generation;
        continue;
      }
      std::unique_lock lock(mutex_);
      wake_.wait(lock, stop, [&] { return !play_.active(generation); });
      if (stop.stop_requested()) return;
    }
  }

  void render_serial() noexcept {
    using namespace std::chrono_literals;
    const auto stop = stop_.get_token();
    std::unique_ptr<Output> output;
    std::optional<bool> reported;
    Playback::Ticket owner;
    auto poll = Clock::now();
    auto& queue = play_.queue;
    for (;;) {
      quint64 generation{};
      try {
        std::optional<VideoQueue::Packet> packet;
        Playback::Ticket ticket;
        bool mapping;
        {
          std::unique_lock lock(mutex_);
          const auto changed = [&] { return output && owner != play_.ticket(); };
          wake_.wait_until(lock, stop, std::min(poll, layout_deadline()), [&] {
            return refresh_ || !queue.empty() || changed() || layout_deadline() <= Clock::now();
          });
          if (stop.stop_requested()) return;
          ticket = play_.ticket();
          generation = ticket.generation;
          if (changed()) {
            front_.reset();
            lock.unlock();
            output->discard_staged();
            if (owner.generation != generation) {
              output.reset();
              reported.reset();
            } else if (!output->conceal()) {
              throw std::runtime_error("HEVC conceal");
            }
            owner = ticket;
            continue;
          }
          if (!refresh_ && queue.empty() && Clock::now() < poll) {
            lock.unlock();
            if (output) compose(*output, ticket);
            continue;
          }
          mapping = map_;
          refresh_ = false;
          poll = Clock::now() + 250ms;
          if (!play_.active(generation)) continue;
          if (!queue.empty()) packet = queue.pop();
        }
        // Legacy clients expect can_map before the first packet. A dynamic
        // generation only starts a new transform on its first IDR.
        if (!output) {
          if (!packet && media_.dynamic) continue;
          output = std::make_unique<Output>(hwnd_, media_);
          if (stop.stop_requested()) return;
          owner = ticket;
        }
        if (packet) {
          const auto previous = output->decoded_pts();
          if (!output->stage(packet->pts, packet->key, packet->bytes))
            throw std::runtime_error("HEVC stage");
          const auto decoded = output->decoded_pts();
          if (decoded == previous) {
            compose(*output, ticket);
            continue;
          }
          std::unique_lock lock(mutex_);
          if (stop.stop_requested()) return;
          if (!play_.current(ticket)) continue;
          play_.stats.decoded_pts_us = decoded;
          const auto due = queue.decoded_due(decoded, Clock::now());
          if (!due) {
            lock.unlock();
            output->discard_staged();
            compose(*output, ticket);
            continue;
          }
          if (play_.capable) audio_.decoded(decoded, queue.anchor());
          // Keep the staged packet and its original absolute deadline. Only
          // move the previously submitted picture while waiting for this one.
          while (!stop.stop_requested() && play_.current(ticket) && Clock::now() < *due) {
            if (layout_deadline() <= Clock::now()) {
              lock.unlock();
              compose(*output, ticket);
              lock.lock();
            } else {
              wake_.wait_until(lock, stop, std::min(*due, layout_deadline()), [&] {
                return !play_.current(ticket) || layout_deadline() <= Clock::now();
              });
            }
          }
          if (stop.stop_requested()) return;
          if (!play_.current(ticket)) continue;
          play_.stats.selected_pts_us = decoded;
          mapping = map_;
          refresh_ = false;
        }
        const PresentationGate gate{mutex_, [this, ticket] { return eligible(ticket); }};
        const auto previous = output->presented();
        if (!output->refresh(mapping, gate)) throw std::runtime_error("HEVC presentation");
        const auto count = output->presented();
        poll = Clock::now() + 250ms;
        {
          std::lock_guard lock(mutex_);
          if (stop.stop_requested()) return;
          if (!play_.active(generation) || play_.ticket() != ticket) continue;
          record_front(ticket, count > previous);
          presented_.store(count);
        }
        const bool can_map = output->can_map();
        if (reported != can_map) {
          reported = can_map;
          post([this, can_map, generation] {
            auto callback = events_.can_map;
            if (!closed_ && play_.active(generation) && callback) callback(can_map);
          });
        }
        compose(*output, ticket);
      } catch (...) {
        forget_front();
        if (stop.stop_requested()) return;
        post([this, generation] {
          if (!closed_ && play_.active(generation)) fail();
        });
        // Device teardown can block. Notify the owner before waiting for it.
        output.reset();
        // A failure queued just before a generation change must not kill the
        // new decoder, but do not accept more frames of a failed generation.
        std::unique_lock lock(mutex_);
        wake_.wait(lock, stop, [&] { return !play_.active(generation); });
        if (stop.stop_requested()) return;
      }
    }
  }

  QPointer<QWidget> surface_;
  HWND hwnd_;
  const CastMedia media_;
  CastPlaybackEvents events_;
  QTimer watch_;
  windows_cast::Audio audio_;
  bool closed_{};
  std::atomic<std::uint64_t> presented_{};
  mutable std::mutex mutex_;
  std::condition_variable_any wake_;
  std::stop_source stop_;
  const std::shared_ptr<bool> retired_ = std::make_shared<bool>(false);
  bool map_{windows_cast::default_mapping};
  bool refresh_{true};
  Playback play_;
  PlayoutWake playout_wake_;
  // Protected by mutex_. Geometry changes never set refresh_.
  CastViewLayout requested_;
  std::optional<Front> front_;
  quint64 next_front_{};
  std::optional<quint64> first_generation_notified_;  // GUI thread only.
  quint64 split_failed_generation_{};  // Protected by mutex_.
  std::thread worker_;
};

}  // namespace hdrshot::windows_cast

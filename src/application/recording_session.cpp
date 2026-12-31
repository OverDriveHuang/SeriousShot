#include "application/recording_session.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hdrshot {
namespace {

Error recording_error(ErrorCode code, const char* reason) {
  return {code, "RecordingSession", Retryability::after_user_action, {{"reason", reason}}};
}

constexpr std::array audio_sources{RecordingAudioSource::system, RecordingAudioSource::microphone};

constexpr auto source_index(RecordingAudioSource source) {
  return static_cast<std::size_t>(source);
}

bool matches_query(const ResolvedRecording& mode, const RecordingQuery& query) {
  const auto& resolved = mode.selection;
  const auto& actual = resolved.local_pixels;
  const auto& requested = query.selection.local_pixels;
  // Native encoders can align the requested rectangle inward for chroma.
  return mode.format == query.format && mode.audio == RecordingAudioSelection{} &&
      mode.target == query.target && mode.cast_settings == query.cast_settings &&
      (mode.chroma == RecordingChroma::yuv420 || (mode.chroma == RecordingChroma::yuv444 &&
          mode.format.chroma_preference == RecordingChromaPreference::prefer_444)) &&
      resolved.display == query.selection.display && resolved.generation == query.selection.generation &&
      !actual.empty() && actual.x >= requested.x && actual.y >= requested.y &&
      actual.right() <= requested.right() && actual.bottom() <= requested.bottom();
}

bool matches_frozen_request(const ResolvedRecording& actual, const ResolvedRecording& frozen,
                            bool allow_fallback) {
  return actual.selection == frozen.selection && actual.format == frozen.format &&
      actual.target == frozen.target && actual.cast_settings == frozen.cast_settings &&
      (actual.chroma == frozen.chroma || (allow_fallback && frozen.chroma == RecordingChroma::yuv444 &&
          actual.chroma == RecordingChroma::yuv420));
}

auto find_protection(RecordingSessionState& state, RecordingProtectionGeneration generation) {
  return std::ranges::find(state.protection, generation, &RecordingProtectionState::generation);
}

}  // namespace

std::chrono::nanoseconds RecordingSessionState::elapsed_at(RecordingClock::time_point now) const {
  if (phase != RecordingPhase::recording || paused || now <= elapsed_at_time) return elapsed;
  return elapsed + std::chrono::duration_cast<std::chrono::nanoseconds>(now - elapsed_at_time);
}

bool RecordingSessionState::show_saving_at(RecordingClock::time_point now) const {
  return phase == RecordingPhase::saving && stop && stop_cutoff_installed &&
      now - stop->at >= recording_saving_hint_delay;
}

RecordingSession::RecordingSession(
    RecordingPort& port, StateChanged changed, Finished finished)
    : port_(port), changed_(std::move(changed)), finished_(std::move(finished)) {}

RecordingSession::~RecordingSession() {
  lifetime_.reset();
  route_->bind({});
  const auto now = RecordingClock::now();
  if (gate_) gate_->close(now);
  cancel_pending_query(RecordingTarget::movie);
  cancel_pending_query(RecordingTarget::cast);
  if (state_.attempt && port_started_ && !released_ && !finished_attempt_ && !state_.stop) {
    RecordingStop stop{*state_.attempt, RecordingStopReason::quit, now, ++stop_version_};
    stop.confirmed_pause = confirmed_pause_;
    for (const auto& protection : state_.protection) {
      if (!protection.drained) stop.protection_generations.push_back(protection.generation);
    }
    port_.stop_or_cancel(std::move(stop));
  }
  if (gate_ && !close_requested_) (void)port_.close_audio_scope(gate_->scope, [] {});
}

RecordingAudioScope RecordingInterruptRoute::interrupt(RecordingClock::time_point at) const {
  std::shared_ptr<RecordingScopeGate> gate;
  {
    std::lock_guard lock(mutex_);
    gate = gate_.lock();
  }
  if (!gate) return 0;
  gate->interrupt(at);
  return gate->scope;
}

void RecordingInterruptRoute::bind(const std::shared_ptr<RecordingScopeGate>& gate) {
  std::lock_guard lock(mutex_);
  gate_ = gate;
}

bool RecordingSession::busy() const {
  return state_.phase != RecordingPhase::idle || retiring_scope_ || dispatching_close_ ||
      source_commands_in_flight_;
}

void RecordingSession::begin_scope() {
  static std::atomic<RecordingAudioScope> next_scope{};
  state_.audio_scope = ++next_scope;
  gate_ = std::make_shared<RecordingScopeGate>(state_.audio_scope);
  route_->bind(gate_);
  source_admitted_ = close_requested_ = close_unsupported_ = discard_selection_ = false;
  changing_selection_ = false;
  state_.phase = RecordingPhase::selecting;
  state_.capabilities = port_.capabilities();
  requested_sources_ = {};
  source_operations_ = {};
  port_.prepare_audio_scope(gate_);
}

void RecordingSession::close_scope(RecordingClock::time_point at) {
  if (!gate_) return;
  gate_->close(at);
  if (close_requested_) return;
  close_requested_ = true;
  // Register before calling a port which may acknowledge an empty scope inline.
  const auto scope = retiring_scope_ = gate_->scope;
  dispatching_close_ = true;
  const auto accepted = port_.close_audio_scope(scope, [this, lifetime = std::weak_ptr{lifetime_}, scope] {
    if (!lifetime.expired()) scope_released(scope);
  });
  close_unsupported_ = !accepted;
  if (!accepted && !source_admitted_ && !source_commands_in_flight_) retiring_scope_ = 0;
  dispatching_close_ = false;
}

void RecordingSession::scope_released(RecordingAudioScope scope) {
  if (!scope || scope != retiring_scope_) return;
  retiring_scope_ = 0;
  if (dispatching_close_ || source_commands_in_flight_) return;
  if (state_.attempt) {
    finish_if_released();
  } else {
    notify();
    complete_quit();
  }
}

bool RecordingSession::open() {
  if (busy() || quitting_) return false;
  state_ = {};
  identities_ = {};
  begin_scope();
  notify();
  return true;
}

void RecordingSession::cancel_pending_query(RecordingTarget target) {
  const auto pending = std::exchange(pending_queries_[static_cast<std::size_t>(target)], {});
  if (pending.dispatched) port_.cancel_resolve(pending.query->id);
}

void RecordingSession::select(
    std::optional<RecordingSelection> selection, RecordingFormat format, Edit edit) {
  if (state_.phase != RecordingPhase::selecting || !gate_->open() || quitting_) return;
  const bool preview = edit == Edit::resizing && !selection;
  if (preview && resize_origin_) return;
  const bool moved = state_.selection != selection || resize_origin_.has_value();
  if (starting_retry_ && moved) {
    // A port can change the selection inline while reacquiring the first
    // retained device. Retire the whole scope before another source starts.
    dismiss();
    return;
  }
  if (!moved) {
    set_format(format);
    return;
  }
  const auto revision = ++selection_revision_;
  const auto scope = state_.audio_scope;
  // Closing a source can apply newer preferences inline. Keep those changes
  // and resolve only once, after committing the destination rectangle.
  changing_selection_ = true;
  format_ = format;
  if (preview && state_.selection && !state_.selection->local_pixels.empty())
    resize_origin_ = state_.selection;
  // Retain only the original display for closing a live source while the ROI is absent.
  const auto& origin = resize_origin_ ? resize_origin_ : state_.selection;
  if (origin) {
    clear_capabilities(true, true);
    const bool same_display = selection && !selection->local_pixels.empty() &&
        selection->display.id == origin->display.id;
    const bool keep = !resize_origin_ ? same_display : preview ||
        (edit == Edit::resized && same_display && selection->generation == origin->generation);
    for (const auto source : audio_sources) {
      const auto index = source_index(source);
      const auto& lane = state_.sources[index];
      const bool healthy = lane.phase == RecordingSourcePhase::active && identities_[index] &&
                           identities_[index]->retry_valid();
      if (lane.retry_selected || (lane.desired && (!keep || (resize_origin_ && !healthy)))) {
        set_audio_enabled(source, false, RecordingClock::now());
        // The close can synchronously commit or cancel this drag in the same scope.
        if (revision != selection_revision_ || scope != state_.audio_scope ||
            state_.phase != RecordingPhase::selecting || !gate_->open()) return;
      }
    }
  }
  if (!preview) resize_origin_.reset();
  state_.selection = std::move(selection);
  changing_selection_ = false;
  request_capability(true, true);
}

void RecordingSession::set_format(RecordingFormat format) {
  set_preferences(format, cast_preference_, cast_frame_rate_);
}

void RecordingSession::set_preferences(
    RecordingFormat format, CastPreference preference, CastFrameRate frame_rate) {
  if (!valid_cast_preference(preference) || !valid_cast_frame_rate(frame_rate)) {
    preference = cast_preference_;
    frame_rate = cast_frame_rate_;
  }
  const bool movie = format != format_;
  const bool cast = format.range != format_.range || format.hdr_reference_white != format_.hdr_reference_white ||
      preference != cast_preference_ || frame_rate != cast_frame_rate_;
  if (!movie && !cast) return;
  format_ = format;
  cast_preference_ = preference;
  cast_frame_rate_ = frame_rate;
  if (state_.phase == RecordingPhase::selecting && !changing_selection_) request_capability(movie, cast);
}

void RecordingSession::clear_capabilities(bool movie, bool cast) {
  if (movie) {
    state_.capability_query.reset();
    state_.resolved.reset();
    state_.capability_error.reset();
  }
  if (cast) {
    state_.cast_capability_query.reset();
    state_.cast_resolved.reset();
    state_.cast_capability_error.reset();
  }
}

void RecordingSession::request_capability(bool movie, bool cast) {
  if (!gate_->open()) return;
  // Retire both affected snapshots and reserve their replacements before
  // calling the port. Even cancellation can complete another query inline.
  const auto scope = state_.audio_scope;
  clear_capabilities(movie, cast);
  std::array<PendingQuery, 2> retired{};
  if (movie) retired[0] = std::exchange(pending_queries_[0], {});
  if (cast) retired[1] = std::exchange(pending_queries_[1], {});
  const bool selected = state_.selection && !state_.selection->local_pixels.empty();
  std::array<std::optional<RecordingQuery>, 2> next{};
  if (movie && selected) {
    if (valid_hdr_reference_white(format_.hdr_reference_white))
      next[0] = RecordingQuery{{++query_.value}, *state_.selection, format_};
    else
      state_.capability_error = recording_error(ErrorCode::invalid_input, "hdr_reference_white");
  }
  if (cast && selected) {
    const RecordingCastSettings settings{cast_preference_, cast_frame_rate_, format_.hdr_reference_white};
    if (valid_hdr_reference_white(settings.hdr_reference_white))
      next[1] = RecordingQuery{{++query_.value}, *state_.selection,
          cast_format(format_.range, settings), {}, RecordingTarget::cast, settings};
    else
      state_.cast_capability_error = recording_error(ErrorCode::invalid_input, "hdr_reference_white");
  }
  for (const auto& query : next) {
    if (query) pending_queries_[static_cast<std::size_t>(query->target)].query = *query;
  }
  for (const auto& old : retired) {
    if (old.dispatched) port_.cancel_resolve(old.query->id);
  }
  if (scope != state_.audio_scope || state_.phase != RecordingPhase::selecting || !gate_->open()) return;
  notify();
  for (const auto& query : next) {
    if (scope != state_.audio_scope || state_.phase != RecordingPhase::selecting || !gate_->open()) return;
    if (!query) continue;
    auto& pending = pending_queries_[static_cast<std::size_t>(query->target)];
    if (pending.query != query) continue;
    pending.dispatched = true;
    query_target(*query);
  }
}

void RecordingSession::query_target(RecordingQuery query) {
  port_.resolve(query, [this, lifetime = std::weak_ptr{lifetime_}, query, started = RecordingClock::now()](
      OperationId id, Result<ResolvedRecording, Error> result) {
    if (lifetime.expired() || state_.phase != RecordingPhase::selecting || !gate_->open() ||
        id != query.id) return;
    auto& pending = pending_queries_[static_cast<std::size_t>(query.target)];
    if (pending.query != query || changing_selection_) return;
    pending = {};
    const auto movie = query.target == RecordingTarget::movie;
    auto& error = movie ? state_.capability_error : state_.cast_capability_error;
    if (!result) {
      diagnostics_.probe(id, started, result.error());
      error = std::move(result.error());
    } else if (!matches_query(result.value(), query)) {
      error = recording_error(ErrorCode::state_inconsistent, "resolved_recording_mismatch");
    } else {
      (movie ? state_.resolved : state_.cast_resolved) = std::move(result.value());
      (movie ? state_.capability_query : state_.cast_capability_query) = id;
    }
    notify();
  });
}

void RecordingSession::clear_peaks() {
  for (auto& lane : state_.sources) lane.peak = 0;
}

bool RecordingSession::set_audio_enabled(
    RecordingAudioSource source, bool enabled, RecordingClock::time_point at) {
  if (starting_retry_ || source_index(source) >= state_.sources.size() ||
      (state_.phase != RecordingPhase::selecting && state_.phase != RecordingPhase::recording) ||
      (enabled && resize_origin_) || (!state_.selection && !resize_origin_) ||
      (state_.selection && state_.selection->local_pixels.empty()) || quitting_ || !gate_->open()) return false;
  auto& lane = state_.sources[source_index(source)];
  if (lane.retry_selected) {
    if (enabled) return false;
    lane.retry_selected = false;
    identities_[source_index(source)].reset();
    notify();
    return true;
  }
  if (enabled == lane.desired) return false;
  return command_source(source, enabled, at, false);
}

bool RecordingSession::command_source(
    RecordingAudioSource source, bool enabled, RecordingClock::time_point at, bool retry) {
  const auto index = source_index(source);
  auto& lane = state_.sources[index];
  const auto generation = lane.generation + 1;
  lane = {enabled, false, enabled ? RecordingSourcePhase::waiting_permission : RecordingSourcePhase::off,
          generation, RecordingSourceError::none, 0.f, at};
  // A previous identity is only a comparison key. This generation must
  // present its own token even when the native endpoint has not changed.
  auto previous = std::exchange(identities_[index], {});
  const auto scope = state_.audio_scope;
  RecordingSourceCommand command{scope, source, generation, state_.attempt, enabled,
      at, (state_.selection ? state_.selection : resize_origin_)->display,
      gate_, retry, retry ? std::move(previous) : nullptr};
  const bool supported = state_.capabilities.audio.includes(source);
  auto& operations = source_operations_[index];
  if (!operations.empty() && !operations.back().ended) operations.back().ended = at;
  if (enabled) {
    if (operations.size() == 16) operations.pop_front();
    operations.push_back({generation, OperationId{++query_.value}, at, state_.attempt});
    if (state_.attempt) requested_sources_[index].push_back(generation);
  }
  // An inline callback can issue another command or dismiss the scope before
  // we know if the port actually took ownership. Do not guess on either path.
  ++source_commands_in_flight_;
  const auto admitted = supported && port_.set_audio_source(std::move(command),
      [this, lifetime = std::weak_ptr{lifetime_}, scope, source, generation](RecordingSourceUpdate update) {
        if (!lifetime.expired() && update.scope == scope && update.source == source &&
            update.generation == generation) source_update(update);
      });
  --source_commands_in_flight_;
  source_admitted_ = source_admitted_ || admitted;
  if (close_requested_ && !source_commands_in_flight_) {
    if (close_unsupported_ && !source_admitted_) retiring_scope_ = 0;
    if (state_.attempt) finish_if_released();
    else if (!retiring_scope_) {
      notify();
      complete_quit();
    }
    return admitted;
  }
  if (scope != state_.audio_scope || lane.generation != generation || !gate_->open()) return admitted;
  if (!admitted && !lane.sequence && enabled) {
    lane.desired = false;
    lane.phase = RecordingSourcePhase::failed;
    lane.error = supported ? RecordingSourceError::unavailable : RecordingSourceError::unsupported;
    if (state_.attempt) requested_sources_[index].pop_back();
    auto& operation = operations.back();
    operation.ended = operation.started;  // No native observation is admissible.
    diagnostics_.source(operation.id, operation.started, {scope, source, generation, state_.attempt,
        0, 1, RecordingClock::now(), lane.error, {RecordingSourceStage::command}});
  }
  if (!lane.sequence && !starting_retry_) notify();
  return admitted;
}

void RecordingSession::source_fact(const RecordingSourceFact& fact) {
  const auto index = source_index(fact.source);
  if (index >= source_operations_.size() || !fact.scope || fact.scope != state_.audio_scope ||
      !fact.sequence || !fact.instance || fact.at > RecordingClock::now() ||
      (fact.attempt && (fact.attempt != state_.attempt ||
          !std::ranges::binary_search(requested_sources_[index], fact.generation)))) return;
  auto& operations = source_operations_[index];
  const auto operation = std::ranges::find(operations, fact.generation, &SourceOperation::generation);
  if (operation == operations.end() || fact.at < operation->started ||
      (operation->ended && fact.at >= *operation->ended) ||
      (state_.stop && fact.at >= state_.stop->at) ||
      (operation->attempt && fact.attempt != operation->attempt)) return;
  const SourceOperation::Key key{fact.attempt, fact.instance, fact.sequence};
  if (std::ranges::find(operation->seen, key) != operation->seen.end()) return;
  const auto free = std::ranges::find(operation->seen, 0, &SourceOperation::Key::sequence);
  if (free == operation->seen.end()) return;
  *free = key;
  diagnostics_.source(operation->id, operation->started, fact);
}

void RecordingSession::source_update(const RecordingSourceUpdate& update) {
  const auto index = source_index(update.source);
  if (index >= state_.sources.size() || update.scope != state_.audio_scope || !gate_ ||
      (state_.attempt && (finished_attempt_ || released_)) ||
      (update.attempt && update.attempt != state_.attempt)) return;
  // A queued preview observation can arrive after start, or be carried by
  // the new attempt's snapshot. Only the snapshot controls the current UI.
  if (update.fact) {
    const auto& fact = *update.fact;
    if (fact.scope != update.scope || fact.source != update.source || fact.generation != update.generation ||
        (fact.attempt && fact.attempt != update.attempt)) return;
    source_fact(fact);
  }
  if (!gate_->open() || update.attempt != state_.attempt || (state_.phase != RecordingPhase::selecting &&
      state_.phase != RecordingPhase::starting && state_.phase != RecordingPhase::recording)) return;
  auto& lane = state_.sources[index];
  if (lane.generation != update.generation || !lane.desired || update.sequence <= lane.sequence) return;
  const bool failed = update.phase == RecordingSourcePhase::failed || update.phase == RecordingSourcePhase::off;
  if (!failed && ((!std::isfinite(update.peak) && update.phase == RecordingSourcePhase::active) ||
      (lane.sequence && update.at < lane.at) ||
      (lane.sequence && lane.phase == RecordingSourcePhase::active && update.phase != RecordingSourcePhase::active)))
    return;
  if (failed) {
    lane.desired = false;
    lane.phase = RecordingSourcePhase::failed;
    lane.error = update.error == RecordingSourceError::none ? RecordingSourceError::unavailable : update.error;
    identities_[index].reset();
    if (!update.fact && !state_.attempt) {
      const bool denied = lane.error == RecordingSourceError::permission_denied;
      auto error = recording_error(denied ? ErrorCode::permission_denied : ErrorCode::capture_failed,
          denied ? "audio_source_permission" : "audio_source_unavailable");
      error.safe_context["source"] = index ? "microphone" : "system";
      const auto& operation = source_operations_[index].back();
      diagnostics_.probe(operation.id, operation.started, error);
    }
  } else {
    lane.phase = update.phase;
    if (update.phase == RecordingSourcePhase::active && !identities_[index] &&
        update.identity && update.identity->bind_once()) identities_[index] = update.identity;
  }
  lane.sequence = update.sequence;
  lane.at = update.at;
  const bool visible = state_.phase == RecordingPhase::selecting ||
      (state_.phase == RecordingPhase::recording && !state_.paused && update.at >= state_.elapsed_at_time);
  lane.peak = visible && lane.phase == RecordingSourcePhase::active ? std::clamp(update.peak, 0.f, 1.f) : 0.f;
  if (!starting_retry_) notify();
}

bool RecordingSession::start(std::string output_directory,
    std::optional<RecordingClock::time_point> first_frame_deadline,
    std::optional<OperationId> expected_query, std::shared_ptr<CastSink> cast) {
  const auto& resolved = cast ? state_.cast_resolved : state_.resolved;
  const auto& query = cast ? state_.cast_capability_query : state_.capability_query;
  if (state_.phase != RecordingPhase::selecting || changing_selection_ || resize_origin_ || !resolved || !query ||
      (expected_query && expected_query != query) || (output_directory.empty() != bool(cast)) ||
      quitting_ || starting_retry_ || source_commands_in_flight_ || !gate_->open()) return false;
  const auto scope = state_.audio_scope;
  const auto target_query = *query;
  // Reacquire only healthy sources retained for this exact selection. No
  // automatic preview or permission request occurs on a return to selection.
  starting_retry_ = true;
  for (const auto source : audio_sources) {
    if (scope != state_.audio_scope || !gate_->open()) break;
    const auto index = source_index(source);
    auto& lane = state_.sources[index];
    if (!lane.retry_selected) continue;
    if (!identities_[index] || !identities_[index]->retry_valid()) {
      lane.retry_selected = false;
      identities_[index].reset();
      continue;
    }
    command_source(source, true, RecordingClock::now(), true);
  }
  starting_retry_ = false;
  if (scope != state_.audio_scope || !gate_->open() || state_.phase != RecordingPhase::selecting ||
      query != target_query || !resolved || quitting_) return false;
  if (cast && !gate_->bind_cast(cast)) return false;
  casting_ = bool(cast);
  cast_ready_ = false;
  state_.resolved = *resolved;
  state_.capability_query = target_query;
  state_.capability_error.reset();
  // Freeze the requested lanes once, after retry checks. Live changes remain
  // on their own generation and cannot rewrite this attempt's initial intent.
  state_.resolved->audio = {state_.sources[0].desired, state_.sources[1].desired};
  state_.attempt = SessionId{++last_attempt_.value};
  state_.phase = RecordingPhase::starting;
  cancel_pending_query(RecordingTarget::movie);
  cancel_pending_query(RecordingTarget::cast);
  startup_timeout_.reset();
  confirmed_pause_.reset();
  attempt_contract_error_.reset();
  state_.startup_wait_expired = false;
  first_frame_deadline_ = first_frame_deadline;
  stop_version_ = dispatched_stop_version_ = pause_sequence_ = 0;
  port_started_ = dispatched_startup_timeout_ = finished_attempt_ = released_ = published_ = false;
  RecordingRequest request{last_attempt_, *state_.resolved, std::move(output_directory),
                           first_frame_deadline, target_query};
  request.cast = std::move(cast);
  request.audio_scope = scope;
  request.scope_gate = gate_;
  for (std::size_t index = 0; index < state_.sources.size(); ++index) {
    auto& lane = state_.sources[index];
    request.source_generation[index] = lane.generation;
    lane.sequence = 0;  // The port must post a fresh, attempt-bound snapshot.
    if (lane.desired) requested_sources_[index].push_back(lane.generation);
  }
  clear_peaks();
  const auto attempt = request.attempt;
  diagnostics_.begin(request);
  notify();
  port_.start(std::move(request),
      [this, lifetime = std::weak_ptr{lifetime_}](SessionId id, RecordingEvent update) {
        if (!lifetime.expired()) event(id, std::move(update));
      });
  // An observer can request a stop before the port has installed this attempt.
  if (attempt == state_.attempt) {
    port_started_ = true;
    dispatch_stop();
  }
  return true;
}

bool RecordingSession::set_paused(bool paused, RecordingClock::time_point at) {
  if (casting_ || state_.phase != RecordingPhase::recording || !gate_->open() || !port_started_ || released_ ||
      state_.pending_pause || paused == state_.paused) return false;
  const RecordingPauseCommand command{*state_.attempt, ++pause_sequence_, paused, at};
  state_.pause_error.reset();
  if (!state_.capabilities.pause) {
    state_.pause_error = recording_error(ErrorCode::unsupported_encoding, "pause_unsupported");
    notify();
    return false;
  }
  state_.pending_pause = command;
  const bool sent = port_.set_paused(command);
  if (state_.attempt == command.attempt && state_.pending_pause &&
      state_.pending_pause->sequence == command.sequence) {
    if (!sent) {
      state_.pending_pause.reset();
      state_.pause_error = recording_error(ErrorCode::unsupported_encoding, "pause_unsupported");
    }
    notify();
  }
  return sent;
}

bool RecordingSession::hold_protection(SessionId attempt, RecordingProtectionGeneration generation) {
  if (attempt != state_.attempt || !state_.capabilities.window_protection ||
      released_ || state_.phase == RecordingPhase::saving || find_protection(state_, generation) != state_.protection.end()) return false;
  state_.protection.push_back({generation});
  return true;
}

bool RecordingSession::stop(RecordingStopReason reason, RecordingClock::time_point at) {
  if (!state_.attempt && state_.phase == RecordingPhase::selecting &&
      reason != RecordingStopReason::startup_timeout)
    return interrupt(state_.audio_scope, reason, at);
  if (!state_.attempt || finished_attempt_ || released_) return false;
  // The native observer may have sealed this scope before its GUI notification.
  // A user click or quit in that window must already carry the earlier cutoff.
  if (reason != RecordingStopReason::startup_timeout) {
    if (const auto cutoff = gate_->cutoff()) at = std::min(at, *cutoff);
  }
  if (state_.stop && state_.stop->at <= at) return false;
  const auto attempt = *state_.attempt;
  if (reason == RecordingStopReason::startup_timeout) {
    if (startup_timeout_ || state_.first_frame) return false;
    startup_timeout_ = RecordingStop{attempt, reason, at};
    // A frame may already have been accepted while its notification is still queued.
    state_.startup_wait_expired = true;
    dispatch_stop();
    if (attempt == state_.attempt && state_.startup_wait_expired && !finished_attempt_) notify();
    return true;
  }

  RecordingStop update{attempt, reason, at, ++stop_version_};
  update.confirmed_pause = confirmed_pause_;
  for (const auto& protection : state_.protection) {
    if (!protection.drained) update.protection_generations.push_back(protection.generation);
  }
  state_.stop = std::move(update);
  state_.stop_cutoff_installed = false;
  enter_saving(at);
  gate_->close(at);
  dispatch_stop();
  return true;
}

void RecordingSession::dispatch_stop() {
  if (!port_started_ || !state_.attempt || finished_attempt_ || released_) return;
  const auto attempt = *state_.attempt;
  if (startup_timeout_ && !dispatched_startup_timeout_ &&
      (!state_.stop || startup_timeout_->at < state_.stop->at)) {
    dispatched_startup_timeout_ = true;
    diagnostics_.stop(*startup_timeout_);
    port_.stop_or_cancel(*startup_timeout_);
  }
  if (attempt != state_.attempt || finished_attempt_ || released_ ||
      !state_.stop || dispatched_stop_version_ == state_.stop->version) return;
  const auto version = state_.stop->version;
  dispatched_stop_version_ = version;
  diagnostics_.stop(*state_.stop);
  port_.stop_or_cancel(*state_.stop);
  if (attempt == state_.attempt && state_.stop->version == version && !finished_attempt_) {
    close_scope(state_.stop->at);
    notify();
    finish_if_released();
  }
}

void RecordingSession::enter_saving(RecordingClock::time_point at) {
  state_.elapsed = state_.elapsed_at(at);
  state_.phase = RecordingPhase::saving;
  clear_peaks();
  state_.pending_pause.reset();
  state_.pause_error.reset();
}

bool RecordingSession::interrupt(
    RecordingAudioScope scope, RecordingStopReason reason, RecordingClock::time_point at) {
  if (!scope || scope != state_.audio_scope || !gate_ || reason == RecordingStopReason::startup_timeout)
    return false;
  gate_->interrupt(at);
  discard_selection_ = true;
  if (!state_.attempt) {
    dismiss();
    return true;
  }
  return stop(reason, *gate_->cutoff());
}

void RecordingSession::dismiss() {
  if (state_.phase != RecordingPhase::selecting) return;
  const auto now = RecordingClock::now();
  gate_->close(now);
  route_->bind({});
  cancel_pending_query(RecordingTarget::movie);
  cancel_pending_query(RecordingTarget::cast);
  identities_ = {};
  resize_origin_.reset();
  state_ = {};
  close_scope(now);
  gate_.reset();
  notify();
  complete_quit();
}

void RecordingSession::finish_before_quit(
    std::function<void()> ready, RecordingClock::time_point at) {
  if (quitting_) return;
  quitting_ = std::move(ready);
  if (state_.phase == RecordingPhase::selecting) {
    dismiss();
    return;
  }
  if (state_.attempt) {
    stop(RecordingStopReason::quit, at);
    return;
  }
  complete_quit();
}

void RecordingSession::event(SessionId attempt, RecordingEvent update) {
  if (attempt != state_.attempt) return;
  // An inline event proves the attempt is already registered in the port.
  port_started_ = true;
  if (const auto* drained = std::get_if<RecordingProtectionDrained>(&update)) {
    const auto protection = find_protection(state_, drained->generation);
    if (protection != state_.protection.end() && !protection->drained) {
      protection->drained = true;
      protection->ready = false;
      ++drain_notifications_;
      notify();
      --drain_notifications_;
    }
    return;
  }
  if (std::holds_alternative<RecordingReleased>(update)) {
    if (released_ || drain_notifications_ || std::ranges::any_of(state_.protection, [](const auto& protection) {
          return !protection.drained;
        })) return;
    released_ = true;
    // A result may still be queued. Retain exclusive ownership until it arrives,
    // but do not let a stale level or a new command reacquire a released input.
    if (!close_requested_) {
      clear_peaks();
      close_scope(state_.stop ? state_.stop->at : RecordingClock::now());
    }
    finish_if_released();
    return;
  }
  if (finished_attempt_) return;
  if (const auto* diagnostic = std::get_if<RecordingDiagnostic>(&update)) {
    if (released_) return;
    if (diagnostic->source_fact) {
      const auto& fact = *diagnostic->source_fact;
      if ((!fact.attempt || fact.attempt == attempt) && fact.source == diagnostic->source &&
          fact.generation == diagnostic->source_generation)
        source_fact(fact);
      return;
    }
    if (diagnostic->source) {
      const auto index = source_index(*diagnostic->source);
      if (index >= requested_sources_.size()) return;
      const auto& requests = requested_sources_[index];
      if (requests.empty() || (diagnostic->source_generation &&
          !std::ranges::binary_search(requests, *diagnostic->source_generation))) return;
    }
    diagnostics_.observe(*diagnostic);
    return;
  }

  if (const auto* receipt = std::get_if<RecordingReceipt>(&update)) {
    const auto& mode = *state_.resolved;
    if (attempt_contract_error_ || casting_ ||
        !matches_frozen_request(receipt->resolved, mode, !state_.first_frame) ||
        (receipt->used_audio.system && requested_sources_[0].empty()) ||
        (receipt->used_audio.microphone && requested_sources_[1].empty())) {
      RecordingFailure failure{attempt_contract_error_.value_or(
          recording_error(ErrorCode::state_inconsistent, "recording_receipt_mismatch")), receipt->exact_path};
      update = std::move(failure);
    }
  } else if (std::holds_alternative<RecordingCancelled>(update) && attempt_contract_error_) {
    update = RecordingFailure{*attempt_contract_error_, {}};
  }

  if (std::holds_alternative<RecordingReceipt>(update) ||
      std::holds_alternative<RecordingFailure>(update) ||
      std::holds_alternative<RecordingCancelled>(update)) {
    finished_attempt_ = true;
    diagnostics_.finish(update);
    published_ = std::holds_alternative<RecordingReceipt>(update);
    state_.stop_cutoff_installed = false;
    const auto at = state_.stop ? state_.stop->at : RecordingClock::now();
    enter_saving(at);
    delivering_result_ = true;
    close_scope(at);
    notify();
    if (finished_) finished_(update);
    delivering_result_ = false;
    finish_if_released();
    return;
  }

  if (const auto* cutoff = std::get_if<RecordingStopCutoffInstalled>(&update)) {
    if (state_.stop && state_.stop->version == cutoff->version &&
        dispatched_stop_version_ == cutoff->version && !state_.stop_cutoff_installed) {
      state_.stop_cutoff_installed = true;
      diagnostics_.stop(*state_.stop, true);
      notify();
    }
    return;
  }
  if (released_) return;
  if (const auto* interrupted = std::get_if<RecordingInterrupted>(&update)) {
    diagnostics_.interrupted(*interrupted);
    if (state_.stop && (!interrupted->at || state_.stop->at <= *interrupted->at)) return;
    state_.interruption = interrupted->interruption;
    if (interrupted->at) {
      stop(RecordingStopReason::interrupted, *interrupted->at);
    } else if (state_.phase != RecordingPhase::saving) {
      const auto at = RecordingClock::now();
      enter_saving(at);
      close_scope(at);
      notify();
    }
    return;
  }
  if (const auto* first = std::get_if<RecordingFirstFrame>(&update)) {
    if (first_frame_deadline_ && first->accepted_at >= *first_frame_deadline_) {
      stop(RecordingStopReason::startup_timeout, *first_frame_deadline_);
      return;
    }
    if (state_.phase != RecordingPhase::starting || !gate_->open()) return;
    const auto& mode = *state_.resolved;
    if (!matches_frozen_request(first->resolved, mode, true)) {
      attempt_contract_error_ = recording_error(ErrorCode::state_inconsistent, "recording_first_frame_mismatch");
      stop(RecordingStopReason::interrupted, first->accepted_at);
      return;
    }
    startup_timeout_.reset();
    state_.startup_wait_expired = false;
    state_.phase = RecordingPhase::recording;
    state_.first_frame = *first;
    state_.first_frame->resolved.audio = mode.audio;
    state_.resolved = state_.first_frame->resolved;
    clear_peaks();
    state_.elapsed_at_time = first->timeline_at.value_or(first->accepted_at);
    notify();
    return;
  }
  if (state_.phase == RecordingPhase::saving) return;

  if (const auto* ready = std::get_if<RecordingProtectionReady>(&update)) {
    const auto protection = find_protection(state_, ready->generation);
    if (protection != state_.protection.end() && !protection->ready && !protection->drained) {
      protection->ready = true;
      notify();
    }
    return;
  }
  if (const auto* applied = std::get_if<RecordingPauseApplied>(&update)) {
    apply_pause(*applied);
  } else if (const auto* rejected = std::get_if<RecordingPauseRejected>(&update)) {
    if (state_.pending_pause && state_.pending_pause->sequence == rejected->sequence) {
      state_.pending_pause.reset();
      state_.pause_error = rejected->error;
      notify();
    }
  }
}

void RecordingSession::apply_pause(const RecordingPauseApplied& applied) {
  const auto& pending = state_.pending_pause;
  if (!pending || pending->sequence != applied.sequence || pending->paused != applied.paused ||
      applied.at < pending->at || applied.at < state_.elapsed_at_time ||
      applied.elapsed < state_.elapsed || (!applied.paused && applied.elapsed != state_.elapsed)) return;
  if (applied.paused) {
    confirmed_pause_ = RecordingPauseBoundary{applied.sequence, applied.at, applied.elapsed};
  } else {
    confirmed_pause_.reset();
  }
  state_.paused = applied.paused;
  state_.pending_pause.reset();
  state_.elapsed_at_time = applied.at;
  state_.elapsed = applied.elapsed;
  clear_peaks();
  notify();
}

void RecordingSession::finish_if_released() {
  if (!finished_attempt_ || !released_ || delivering_result_ || !close_requested_ ||
      dispatching_close_ || source_commands_in_flight_ || retiring_scope_ || !state_.attempt) return;
  const auto selection = state_.selection;
  const auto sources = state_.sources;
  const bool done = published_ || quitting_ || cast_ready_ || discard_selection_ || gate_->interrupted();
  route_->bind({});
  gate_.reset();
  state_ = {};
  if (done) {
    identities_ = {};
    notify();
    complete_quit();
    return;
  }
  begin_scope();
  state_.selection = selection;
  for (std::size_t index = 0; index < sources.size(); ++index) {
    // A native disconnect can precede its queued GUI failure notification.
    const bool healthy = sources[index].desired && sources[index].phase == RecordingSourcePhase::active &&
                         identities_[index] && identities_[index]->retry_valid();
    state_.sources[index].retry_selected = healthy;
    if (!healthy) identities_[index].reset();
  }
  request_capability(true, true);
}

void RecordingSession::notify() const {
  if (changed_) changed_(state_);
}

void RecordingSession::complete_quit() {
  if (busy() || !quitting_) return;
  auto ready = std::exchange(quitting_, {});
  if (ready) ready();
}

}  // namespace hdrshot

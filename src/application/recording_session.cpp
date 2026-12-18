#include "application/recording_session.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hdrshot {
namespace {

Error recording_error(ErrorCode code, const char* reason) {
  return {code, "RecordingSession", Retryability::after_user_action, {{"reason", reason}}};
}

bool matches_query(const ResolvedRecording& mode, const RecordingQuery& query) {
  const auto& resolved = mode.selection;
  const auto& actual = resolved.local_pixels;
  const auto& requested = query.selection.local_pixels;
  // Native encoders can align the requested rectangle inward for chroma.
  return mode.format == query.format && mode.audio == query.audio &&
      resolved.display == query.selection.display && resolved.generation == query.selection.generation &&
      !actual.empty() && actual.x >= requested.x && actual.y >= requested.y &&
      actual.right() <= requested.right() && actual.bottom() <= requested.bottom();
}

bool matches_frozen_request(const ResolvedRecording& actual, const ResolvedRecording& frozen) {
  return actual.selection == frozen.selection && actual.format == frozen.format && actual.audio == frozen.audio;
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
  cancel_pending_query();
}

void RecordingSession::cancel_pending_query() {
  if (!pending_query_) return;
  const auto id = pending_query_->id;
  pending_query_.reset();  // Discard even an inline completion during cancellation.
  port_.cancel_resolve(id);
}

bool RecordingSession::open() {
  if (state_.phase != RecordingPhase::idle || quitting_) return false;
  state_.phase = RecordingPhase::selecting;
  state_.capabilities = port_.capabilities();
  state_.audio = audio_ = {};
  notify();
  return true;
}

void RecordingSession::select(
    std::optional<RecordingSelection> selection, RecordingFormat format) {
  select(std::move(selection), format, audio_);
}

void RecordingSession::select(std::optional<RecordingSelection> selection,
    RecordingFormat format, RecordingAudioSelection audio) {
  if (state_.phase != RecordingPhase::selecting ||
      (state_.selection == selection && format_ == format && audio_ == audio)) return;
  state_.selection = std::move(selection);
  format_ = format;
  state_.audio = audio_ = audio;
  if (state_.requesting_permission && !audio.includes(*state_.requesting_permission)) {
    // The OS prompt can outlive this selection and even a subsequent request.
    ++permission_.value;
    state_.requesting_permission.reset();
  }
  if (state_.audio_permission && !audio.includes(state_.audio_permission->source))
    state_.audio_permission.reset();
  request_capability();
}

void RecordingSession::set_format(RecordingFormat format) {
  if (format_ == format) return;
  format_ = format;
  if (state_.phase == RecordingPhase::selecting) request_capability();
}

void RecordingSession::set_audio(RecordingAudioSelection audio) {
  select(state_.selection, format_, audio);
}

bool RecordingSession::request_audio_permission(RecordingAudioSource source) {
  if (state_.phase != RecordingPhase::selecting || state_.requesting_permission ||
      !state_.capabilities.audio.includes(source) || quitting_) return false;
  const OperationId operation{++permission_.value};
  state_.requesting_permission = source;
  state_.audio_permission.reset();
  const OperationId probe{++query_.value};
  cancel_pending_query();
  state_.capability_query.reset();
  state_.capability_error.reset();
  state_.resolved.reset();
  const bool requested = port_.request_audio_permission(
      source, [this, lifetime = std::weak_ptr{lifetime_}, operation, source, probe,
               started = RecordingClock::now()](RecordingAudioPermission result) {
        if (lifetime.expired() || operation != permission_ || source != state_.requesting_permission ||
            state_.phase != RecordingPhase::selecting || result.source != source) return;
        state_.requesting_permission.reset();
        if (probe == query_ && result.error) diagnostics_.probe(probe, started, *result.error);
        state_.audio_permission = std::move(result);
        request_capability();
      });
  if (operation == permission_ && state_.requesting_permission) {
    if (requested) {
      notify();
    } else {
      state_.requesting_permission.reset();
      state_.audio_permission = {source, RecordingAudioStatus::unavailable};
      request_capability();
    }
  }
  return requested;
}

void RecordingSession::request_capability() {
  ++query_.value;
  cancel_pending_query();
  state_.capability_query.reset();
  state_.resolved.reset();
  state_.capability_error.reset();
  if (state_.selection && !state_.selection->local_pixels.empty() && !state_.requesting_permission) {
    const auto support = state_.capabilities.audio;
    const auto& permission = state_.audio_permission;
    if ((audio_.system && !support.system) || (audio_.microphone && !support.microphone)) {
      state_.capability_error = recording_error(ErrorCode::unsupported_encoding, "audio_source_unsupported");
    } else if (permission && audio_.includes(permission->source) &&
               permission->status != RecordingAudioStatus::available) {
      state_.capability_error = permission->status == RecordingAudioStatus::unavailable
          ? recording_error(ErrorCode::capture_failed, "audio_source_unavailable")
          : recording_error(ErrorCode::permission_denied, "audio_source_permission");
    } else {
      const RecordingQuery query{query_, *state_.selection, format_, audio_};
      pending_query_ = query;
      port_.resolve(query,
          [this, lifetime = std::weak_ptr{lifetime_}, query, started = RecordingClock::now()](
              OperationId id, Result<ResolvedRecording, Error> result) {
            if (lifetime.expired() || state_.phase != RecordingPhase::selecting ||
                id != query.id || pending_query_ != query) return;
            pending_query_.reset();
            if (!result) {
              diagnostics_.probe(id, started, result.error());
              state_.capability_error = std::move(result.error());
            } else if (!matches_query(result.value(), query)) {
              state_.capability_error =
                  recording_error(ErrorCode::state_inconsistent, "resolved_recording_mismatch");
            } else {
              state_.resolved = std::move(result.value());
              state_.capability_query = id;
            }
            notify();
          });
      if (pending_query_ != query) return;
    }
  }
  notify();
}

bool RecordingSession::start(std::string output_directory,
    std::optional<RecordingClock::time_point> first_frame_deadline,
    std::optional<OperationId> expected_query) {
  if (state_.phase != RecordingPhase::selecting || !state_.resolved ||
      !state_.capability_query || (expected_query && expected_query != state_.capability_query) ||
      output_directory.empty() || quitting_) return false;
  ++last_attempt_.value;
  state_.attempt = last_attempt_;
  state_.phase = RecordingPhase::starting;
  startup_timeout_.reset();
  confirmed_pause_.reset();
  attempt_contract_error_.reset();
  state_.startup_wait_expired = false;
  first_frame_deadline_ = first_frame_deadline;
  stop_version_ = dispatched_stop_version_ = pause_sequence_ = 0;
  port_started_ = dispatched_startup_timeout_ = finished_attempt_ = released_ = published_ = false;
  RecordingRequest request{last_attempt_, *state_.resolved, std::move(output_directory),
                           first_frame_deadline, *state_.capability_query};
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
  if (state_.phase != RecordingPhase::recording || !port_started_ || released_ ||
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
  if (!state_.attempt || finished_attempt_ || released_ || (state_.stop && state_.stop->at <= at)) return false;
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
  if (attempt == state_.attempt && state_.stop->version == version && !finished_attempt_) notify();
}

void RecordingSession::enter_saving(RecordingClock::time_point at) {
  state_.elapsed = state_.elapsed_at(at);
  state_.phase = RecordingPhase::saving;
  state_.pending_pause.reset();
  state_.pause_error.reset();
}

void RecordingSession::dismiss() {
  if (state_.phase != RecordingPhase::selecting) return;
  ++permission_.value;
  cancel_pending_query();
  state_ = {};
  notify();
}

void RecordingSession::finish_before_quit(
    std::function<void()> ready, RecordingClock::time_point at) {
  if (quitting_) return;
  quitting_ = std::move(ready);
  dismiss();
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
    if (drain_notifications_ || std::ranges::any_of(state_.protection, [](const auto& protection) {
          return !protection.drained;
        })) return;
    released_ = true;
    finish_if_released();
    return;
  }
  if (finished_attempt_) return;
  if (const auto* diagnostic = std::get_if<RecordingDiagnostic>(&update)) {
    if (!released_ && (!diagnostic->source || state_.audio.includes(*diagnostic->source)))
      diagnostics_.observe(*diagnostic);
    return;
  }

  if (const auto* receipt = std::get_if<RecordingReceipt>(&update)) {
    const auto& mode = *state_.resolved;
    if (attempt_contract_error_ || !matches_frozen_request(receipt->resolved, mode)) {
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
    enter_saving(state_.stop ? state_.stop->at : RecordingClock::now());
    delivering_result_ = true;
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
      enter_saving(RecordingClock::now());
      notify();
    }
    return;
  }
  if (const auto* first = std::get_if<RecordingFirstFrame>(&update)) {
    if (first_frame_deadline_ && first->accepted_at >= *first_frame_deadline_) {
      stop(RecordingStopReason::startup_timeout, *first_frame_deadline_);
      return;
    }
    if (state_.phase != RecordingPhase::starting) return;
    const auto& mode = *state_.resolved;
    if (!matches_frozen_request(first->resolved, mode)) {
      attempt_contract_error_ = recording_error(ErrorCode::state_inconsistent, "recording_first_frame_mismatch");
      stop(RecordingStopReason::interrupted, first->accepted_at);
      return;
    }
    startup_timeout_.reset();
    state_.startup_wait_expired = false;
    state_.phase = RecordingPhase::recording;
    state_.first_frame = *first;
    state_.resolved = first->resolved;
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
  } else if (const auto* level = std::get_if<RecordingAudioLevel>(&update)) {
    record_audio_level(*level);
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
  notify();
}

void RecordingSession::record_audio_level(const RecordingAudioLevel& level) {
  if (state_.phase != RecordingPhase::recording || state_.paused ||
      level.at < state_.elapsed_at_time || !state_.audio.includes(level.source) ||
      !std::isfinite(level.peak)) return;
  auto& current = state_.audio_levels[level.source == RecordingAudioSource::system ? 0 : 1];
  if (current && current->at >= level.at) return;
  current = level;
  current->peak = level.status == RecordingAudioStatus::available ? std::clamp(level.peak, 0.f, 1.f) : 0.f;
  notify();
}

void RecordingSession::finish_if_released() {
  if (!finished_attempt_ || !released_ || delivering_result_) return;
  const auto selection = state_.selection;
  const auto permission = state_.audio_permission;
  state_ = {};
  if (published_ || quitting_) {
    notify();
  } else {
    state_.phase = RecordingPhase::selecting;
    state_.selection = selection;
    state_.capabilities = port_.capabilities();
    state_.audio = audio_;
    state_.audio_permission = permission;
    request_capability();
  }
  if (quitting_) complete_quit();
}

void RecordingSession::notify() const {
  if (changed_) changed_(state_);
}

void RecordingSession::complete_quit() {
  auto ready = std::exchange(quitting_, {});
  if (ready) ready();
}

}  // namespace hdrshot

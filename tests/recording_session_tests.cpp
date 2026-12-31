#include "application/recording_session.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

using namespace hdrshot;
using namespace std::chrono_literals;

namespace {

void check(bool condition, const char* what) {
  if (condition) return;
  std::cerr << what << '\n';
  std::exit(1);
}

constexpr auto system_source = RecordingAudioSource::system;
constexpr auto mic_source = RecordingAudioSource::microphone;

bool all_sources_off(const RecordingSessionState& state) {
  return std::ranges::all_of(state.sources, [](const RecordingSourceState& lane) {
    return !lane.desired && !lane.retry_selected && lane.phase == RecordingSourcePhase::off &&
           lane.error == RecordingSourceError::none && lane.peak == 0.f;
  });
}

class ManualRecordingPort final : public RecordingPort {
 public:
  void resolve(RecordingQuery query, ResolveCompletion complete) override {
    queries.push_back({std::move(query), std::move(complete)});
    if (resolve_inline) allow(queries.size() - 1);
  }
  void cancel_resolve(OperationId id) override {
    cancelled_queries.push_back(id);
    if (on_cancel) std::exchange(on_cancel, {})();
  }

  void start(RecordingRequest request, EventHandler events) override {
    requests.push_back(std::move(request));
    handler = std::move(events);
  }

  void stop_or_cancel(RecordingStop stop) override { stops.push_back(stop); }

  RecordingPortCapabilities capabilities() const override { return features; }

  bool set_audio_source(RecordingSourceCommand command, SourceHandler complete) override {
    commands.emplace_back(std::move(command), std::move(complete));
    tokens.push_back(std::make_shared<RecordingSourceIdentity>());
    const auto result = admit;
    if (on_source) std::exchange(on_source, {})();
    return result;
  }

  bool close_audio_scope(RecordingAudioScope scope, SourceReleased release) override {
    closes.push_back(scope);
    if (!accept_close) return false;
    if (inline_release) release();
    else releases.push_back(std::move(release));
    return true;
  }

  void source(std::size_t index, std::optional<SessionId> attempt, std::uint64_t sequence,
              RecordingSourcePhase phase, RecordingClock::time_point at, float peak = 0.f,
              RecordingSourceError error = {}, std::shared_ptr<const RecordingSourceIdentity> identity = {}) {
    const auto [command, complete] = commands.at(index);
    complete({command.scope, command.source, command.generation, attempt,
              sequence, phase, at, peak, error, std::move(identity)});
  }

  void active(std::size_t index, std::optional<SessionId> attempt = {}, std::uint64_t sequence = 1,
              RecordingClock::time_point at = {}, float peak = 0.f) {
    source(index, attempt, sequence, RecordingSourcePhase::active, at, peak, {}, tokens.at(index));
  }

  bool admit{true}, accept_close{true}, inline_release{true};
  bool resolve_inline{};
  std::function<void()> on_source, on_cancel;
  std::vector<std::pair<RecordingSourceCommand, SourceHandler>> commands;
  std::vector<std::shared_ptr<const RecordingSourceIdentity>> tokens;
  std::vector<RecordingAudioScope> closes;
  std::vector<SourceReleased> releases;

  bool set_paused(RecordingPauseCommand command) override {
    pauses.push_back(command);
    return true;
  }

  void allow(std::size_t index) {
    const auto query = queries.at(index).first;
    const auto chroma = query.format.chroma_preference == RecordingChromaPreference::prefer_444
        ? RecordingChroma::yuv444 : RecordingChroma::yuv420;
    reply(index, {query.selection, query.format, chroma, {}, query.audio, query.target, query.cast_settings});
  }

  void reply(std::size_t index, ResolvedRecording resolved) {
    const auto [query, complete] = queries.at(index);
    complete(query.id, Result<ResolvedRecording, Error>::success(std::move(resolved)));
  }

  RecordingPortCapabilities features{{true, true}, true, true};
  std::vector<RecordingPauseCommand> pauses;

  std::vector<std::pair<RecordingQuery, ResolveCompletion>> queries;
  std::vector<OperationId> cancelled_queries;
  std::vector<RecordingRequest> requests;
  std::vector<RecordingStop> stops;
  EventHandler handler;
};

void cancellation_during_start_notification_is_sent_after_registration(const RecordingSelection& selection) {
  ManualRecordingPort port;
  RecordingSession* session_ptr = nullptr;
  const auto now = RecordingClock::now();
  RecordingSession session(port, [&](const RecordingSessionState& state) {
    if (state.phase == RecordingPhase::saving && state.stop)
      check(port.stops.size() == 1 && port.stops.front().at == now - 1ms,
            "S02: startup reentry hides only after forwarding the earliest cached stop");
    if (state.phase == RecordingPhase::starting) {
      session_ptr->stop(RecordingStopReason::user, now);
      session_ptr->stop(RecordingStopReason::display_changed, now - 1ms);
      check(port.requests.empty() && port.stops.empty(), "stop must wait until the port owns the attempt");
    }
  }, {});
  session_ptr = &session;
  check(session.open(), "open for reentrant cancel");
  session.select(selection, {});
  port.allow(0);
  check(session.start("/tmp", now + 6s), "start for reentrant cancel");
  check(port.requests.size() == 1 && port.stops.size() == 1 &&
        port.stops.front().attempt == port.requests.front().attempt &&
        port.stops.front().reason == RecordingStopReason::display_changed, "send earliest registered stop once");
  port.handler(port.requests.front().attempt, RecordingCancelled{});
  port.handler(port.requests.front().attempt, RecordingReleased{});
  check(session.state().phase == RecordingPhase::selecting, "reentrant cancel leaves selection available");
}

void stop_cutoff_is_routed_before_saving_notification(const RecordingSelection& selection) {
  ManualRecordingPort port;
  const auto at = RecordingClock::time_point{} + 10s;
  bool saving = false;
  RecordingSession session(port, [&](const RecordingSessionState& state) {
    if (state.phase == RecordingPhase::saving) {
      check(port.stops.size() == 1 && port.stops.front().at == at,
            "S05: the port must receive the exact cutoff before the UI hides");
      saving = true;
    }
  }, {});
  check(session.open(), "open for stop notification ordering");
  session.select(selection, {});
  port.allow(0);
  check(session.start("/tmp"), "start for stop notification ordering");
  const auto request = port.requests.front();
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, 0ns, at - 1s});
  check(session.stop(RecordingStopReason::user, at) && saving, "notify saving after dispatch");
}

void quit_during_timeout_can_stop_a_recording_with_an_accepted_frame(const RecordingSelection& selection) {
  ManualRecordingPort port;
  RecordingSession session(port, {}, {});
  check(session.open(), "open for quit during provisional timeout");
  session.select(selection, {});
  port.allow(0);
  const auto deadline = RecordingClock::now() + 6s;
  check(session.start("/tmp", deadline), "start for quit during timeout");
  const auto request = port.requests.front();
  session.stop(RecordingStopReason::startup_timeout, deadline);
  check(session.state().phase == RecordingPhase::starting && session.state().startup_wait_expired,
        "provisional timeout preserves the starting overlay");
  bool quit = false;
  session.finish_before_quit([&] { quit = true; }, deadline + 10ms);
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, 0ns, deadline - 1ms});
  check(port.stops.size() == 2 && port.stops.back().reason == RecordingStopReason::quit &&
        session.state().phase == RecordingPhase::saving, "real quit is routed while startup timeout is provisional");
  port.handler(request.attempt, RecordingReceipt{request.resolved, 11ms, "/tmp/quit.mp4"});
  port.handler(request.attempt, RecordingReleased{});
  check(quit, "quit completes after the accepted frame is saved");
}

void source_selection_and_deferred_start_share_a_snapshot(const RecordingSelection& original) {
  constexpr auto now = RecordingClock::time_point{};
  constexpr RecordingAudioSelection silent{};
  constexpr RecordingAudioSelection both{true, true};
  RecordingFormat sdr;
  sdr.range = RecordingRange::sdr;
  sdr.chroma_preference = RecordingChromaPreference::prefer_444;
  auto selection = original;
  selection.local_pixels.x += 80;

  for (const bool old_query_first : {false, true}) {
    ManualRecordingPort port;
    std::vector<RecordingEvent> outcomes;
    RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
    check(session.open(), "S01: open for source selection");
    session.select(original, {});
    check(port.queries.size() == 2 && port.queries.front().first.audio == silent &&
              port.queries.back().first.audio == silent && port.commands.empty(),
          "S01: capability resolution for both targets never opens an audio device");
    port.allow(0);
    const auto old_query = session.state().capability_query;
    check(old_query && session.set_audio_enabled(system_source, true, now), "S01: start system preview");
    port.active(0, {}, 1, now, .6f);
    check(session.state().capability_query == old_query && session.state().sources[0].peak == .6f &&
              port.queries.size() == 2, "S01: live preview leaves video approval untouched");
    session.select(selection, sdr);
    check(session.set_audio_enabled(mic_source, true, now), "S01: second preview before video");
    if (old_query_first) {
      port.allow(0);
      check(!session.state().resolved, "S01: old reply cannot enable a pending selection");
    }
    port.allow(2);
    if (!old_query_first) port.allow(0);
    const auto current_query = session.state().capability_query;
    check(current_query && current_query != old_query && !session.start("/tmp", {}, old_query),
          "S01: old deferred start must be rejected");
    check(port.requests.empty() && port.commands.size() == 2, "S01: no implicit permission or start");
    check(session.start("/tmp", now + 6s, old_query_first ? current_query : std::nullopt),
          "S01: pending mic cannot block start");
    const auto request = port.requests.front();
    check(port.requests.size() == 1 && request.capability_query == current_query &&
              request.resolved.audio == both && request.resolved.selection == selection &&
              request.resolved.format == sdr && request.audio_scope == port.commands[0].first.scope &&
              request.source_generation == std::array<std::uint64_t, 2>{1, 1} &&
              request.scope_gate == port.commands[0].first.scope_gate && session.state().sources[0].peak == 0.f,
          "S01: start freezes selected video and source generations and clears preview peaks");
    port.active(1);
    check(session.state().sources[1].phase == RecordingSourcePhase::waiting_permission &&
              !session.set_audio_enabled(mic_source, false, now),
          "S01: preview callbacks and user changes cannot cross handover");
    auto actual = request.resolved;
    actual.chroma = RecordingChroma::yuv420;
    actual.audio.microphone = false;
    actual.fallback = Error{ErrorCode::unsupported_encoding, "test", Retryability::never, {}};
    port.handler(request.attempt, RecordingFirstFrame{actual, 0ns, now});
    check(session.state().resolved->chroma == RecordingChroma::yuv420 &&
              session.state().resolved->audio == both && session.state().resolved->fallback,
          "S01: legal fallback and pending source do not alter the frozen intent");
    port.active(1, request.attempt, 1, now + 1ms, .5f);
    check(session.state().sources[1].peak == .5f, "S01: attempt-bound authorization activates only itself");
    port.handler(request.attempt, RecordingReceipt{actual, 1s, "/tmp/unchanged.mp4", {}, both});
    port.handler(request.attempt, RecordingReleased{});
    check(outcomes.size() == 1 && std::get<RecordingReceipt>(outcomes.front()).used_audio == both,
          "S01: the verified receipt can differ from the instantaneous source selection");
  }

  ManualRecordingPort port;
  RecordingSession session(port, {}, {});
  check(session.open(), "S01: open before permission");
  session.select(selection, sdr);
  check(session.set_audio_enabled(mic_source, true, now) &&
            !session.set_audio_enabled(mic_source, true, now) && port.commands.size() == 1,
        "S01: permission works while video capability is pending and is issued once");
  port.allow(0);
  port.source(0, {}, 1, RecordingSourcePhase::failed, now, 1.f, RecordingSourceError::permission_denied);
  check(session.state().selection == selection && !session.state().capability_error &&
            session.state().sources[1].error == RecordingSourceError::permission_denied &&
            !session.state().sources[1].desired && session.state().sources[1].peak == 0.f,
        "S01: permission refusal belongs only to the microphone");
  port.active(0, {}, 2, now + 2s, .9f);
  check(session.state().sources[1].phase == RecordingSourcePhase::failed &&
            session.set_audio_enabled(mic_source, true, now + 7s),
        "S01: even a later authorization cannot reopen a failed generation, explicit retry can");
  port.active(1, {}, 1, now + 8s);
  check(session.start("/tmp", now + 13s) && port.queries.size() == 2, "S01: retry needs no video re-probe");
  check(port.requests.front().first_frame_deadline == now + 13s &&
            port.requests.front().resolved.audio == RecordingAudioSelection{false, true},
        "S01: first-frame deadline belongs to the actual start");
}

void source_callbacks_cannot_claim_another_command(const RecordingSelection& selection) {
  constexpr auto at = RecordingClock::time_point{} + 1s;
  ManualRecordingPort port;
  unsigned notifications{};
  RecordingSession session(port, [&](const auto&) { ++notifications; }, {});
  check(session.open(), "binding: open");
  session.select(selection, {});
  port.allow(0);
  port.allow(1);
  check(all_sources_off(session.state()) && port.commands.empty() &&
            session.set_audio_enabled(system_source, true, at) && session.set_audio_enabled(mic_source, true, at),
        "binding: selecting and resolving both targets cannot request audio");
  const auto& lanes = session.state().sources;
  const auto [old_mic, old_reply] = port.commands.at(1);
  check(lanes[0].generation == lanes[1].generation &&
            lanes[0].phase == RecordingSourcePhase::waiting_permission &&
            lanes[1].phase == RecordingSourcePhase::waiting_permission,
        "binding: independent permission requests can have the same generation");
  const auto before = notifications;
  old_reply({old_mic.scope, system_source, lanes[0].generation, {}, 1, RecordingSourcePhase::active, at, .8f});
  port.commands[0].second({old_mic.scope, mic_source, old_mic.generation, {}, 1, RecordingSourcePhase::failed,
                           at, 0.f, RecordingSourceError::permission_denied});
  check(notifications == before && !lanes[0].sequence && !lanes[1].sequence,
        "binding: neither a grant nor a refusal may cross between two pending sources");
  port.active(0, {}, 1, at, .5f);
  check(session.set_audio_enabled(mic_source, false, at) && session.set_audio_enabled(mic_source, true, at),
        "binding: explicitly replace the microphone request");
  old_reply({old_mic.scope, mic_source, lanes[1].generation, {}, 1, RecordingSourcePhase::active, at, .9f});
  check(lanes[1].phase == RecordingSourcePhase::waiting_permission && !lanes[1].sequence,
        "binding: relabeling an old grant with the latest generation must fail");
  port.source(3, {}, 1, RecordingSourcePhase::failed, at, 0.f, RecordingSourceError::permission_denied);
  check(session.start("/tmp") && port.commands.size() == 4 &&
            port.requests.back().resolved.audio == RecordingAudioSelection{true, false},
        "binding: only the surviving source is requested at startup");
  const auto request = port.requests.back();
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, at});
  check(session.set_audio_enabled(mic_source, true, at), "binding: explicit in-recording retry");
  port.active(4, request.attempt, 1, at, .25f);
  check(lanes[1].desired && lanes[1].peak == .25f && !session.state().resolved->audio.microphone &&
            !session.state().first_frame->resolved.audio.microphone,
        "binding: live changes cannot rewrite the frozen initial request or the first frame");
}

void invalid_source_snapshots_and_unsupported_operations_fail(const RecordingSelection& selection) {
  ManualRecordingPort port;
  port.features = {};
  RecordingSession session(port, {}, {});
  check(session.open(), "S01: open on a legacy backend");
  session.select(selection, {});
  check(!session.set_audio_enabled(mic_source, true, {}) && port.commands.empty() &&
            session.state().sources[1].error == RecordingSourceError::unsupported &&
            !session.state().capability_error, "S01: unsupported sources fail explicitly without blocking video");
  auto adjusted = selection;
  ++adjusted.local_pixels.x;
  --adjusted.local_pixels.width;
  port.reply(0, {adjusted, {}, RecordingChroma::yuv420, {}, {false, true}});
  check(!session.start("/tmp"), "S01: a video-only query cannot enable a device");
  session.set_format(RecordingFormat{RecordingRange::sdr});
  port.reply(2, {adjusted, {RecordingRange::sdr}, RecordingChroma::yuv420, {}});
  check(session.start("/tmp"), "S01: inward native pixel adjustment remains supported");
  const auto request = port.requests.front();
  check(!session.hold_protection(request.attempt, 7) && session.state().protection.empty(),
        "S05: a legacy port cannot reserve a protection generation it will never drain");
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, {}});
  check(!session.set_paused(true, {}) && port.pauses.empty() && session.state().pause_error &&
            !session.state().pending_pause && session.state().phase == RecordingPhase::recording,
        "S03: unsupported pause stays in recording");

  ManualRecordingPort audio_port;
  std::vector<RecordingEvent> outcomes;
  RecordingSession audio_session(audio_port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
  check(audio_session.open(), "S01: open audio backend for drift test");
  audio_session.select(selection, {});
  check(audio_session.set_audio_enabled(system_source, true, {}), "S01: select only system source");
  audio_port.allow(0);
  check(audio_session.start("/tmp"), "S01: start for drift test");
  const auto audio_request = audio_port.requests.front();
  auto dropped = audio_request.resolved;
  dropped.audio.system = false;
  audio_port.handler(audio_request.attempt, RecordingFirstFrame{dropped, 0ns, {}});
  check(audio_session.state().phase == RecordingPhase::recording && audio_session.state().first_frame &&
            audio_port.stops.empty(), "S01: a failed source must not stop the attempt");
  audio_port.handler(audio_request.attempt, RecordingReceipt{dropped, 1s, "/tmp/source-drift.mp4", {}, {true, true}});
  audio_port.handler(audio_request.attempt, RecordingReleased{});
  check(outcomes.size() == 1 && std::holds_alternative<RecordingFailure>(outcomes.front()),
        "S01: a receipt claiming a never-requested source cannot report success");
}

void frozen_rectangle_cannot_shrink_at_first_frame_or_receipt(const RecordingSelection& selection) {
  for (const bool shrink_first : {true, false}) {
    ManualRecordingPort port;
    std::vector<RecordingEvent> outcomes;
    RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
    check(session.open(), "S01: open to test selection freezing");
    auto unaligned = selection;
    ++unaligned.local_pixels.x;
    --unaligned.local_pixels.width;
    RecordingFormat format;
    format.chroma_preference = RecordingChromaPreference::prefer_444;
    session.select(unaligned, format);
    auto aligned = unaligned;
    ++aligned.local_pixels.x;
    --aligned.local_pixels.width;
    port.reply(0, {aligned, format, RecordingChroma::yuv444, {}});
    check(session.start("/tmp"), "S01: resolve may align the requested rectangle inward");
    const auto request = port.requests.front();
    auto first = request.resolved;
    first.chroma = RecordingChroma::yuv420;
    if (shrink_first) first.selection.local_pixels.width -= 2;
    port.handler(request.attempt, RecordingFirstFrame{first, {}, {}});
    if (shrink_first) {
      check(session.state().phase == RecordingPhase::saving && !session.state().first_frame &&
                port.stops.size() == 1, "S01: first frame cannot shrink the frozen selection");
    } else {
      check(session.state().phase == RecordingPhase::recording,
            "S01: the same frozen rectangle still allows chroma fallback");
      first.selection.local_pixels.width -= 2;
    }
    port.handler(request.attempt, RecordingReceipt{first, 1s, "/tmp/shrunk.mp4"});
    port.handler(request.attempt, RecordingReleased{});
    check(outcomes.size() == 1 && std::holds_alternative<RecordingFailure>(outcomes.front()) &&
              std::get<RecordingFailure>(outcomes.front()).recovery_path == "/tmp/shrunk.mp4",
          "S01: a receipt shrinking the frozen selection must preserve the path as a failure");
  }
}

void first_frame_deadline_boundaries_and_retry(const RecordingSelection& selection) {
  constexpr auto deadline = RecordingClock::time_point{} + 6s;
  for (const auto delta : {-1ns, 0ns, 1ns}) {
    for (const bool explicit_stop : {false, true}) {
      ManualRecordingPort port;
      RecordingSession session(port, {}, {});
      check(session.open(), "S02: open for the exact six-second deadline");
      session.select(selection, {});
      check(session.set_audio_enabled(system_source, true, {}) && session.set_audio_enabled(mic_source, true, {}),
            "S02: choose two sources");
      port.active(0);
      port.active(1);
      port.allow(0);
      check(session.start("/tmp", deadline), "S02: arm the six-second deadline");
      const auto request = port.requests.front();
      if (explicit_stop) session.stop(RecordingStopReason::user, deadline + 100ms);
      else session.stop(RecordingStopReason::startup_timeout, deadline);
      port.handler(request.attempt, RecordingFirstFrame{request.resolved, 2s, deadline + delta});
      const auto& state = session.state();
      if (explicit_stop) {
        check(state.phase == RecordingPhase::saving && !state.first_frame &&
                  port.stops.size() == (delta < 0ns ? 1u : 2u) &&
                  port.stops.back().reason == (delta < 0ns ? RecordingStopReason::user
                                                          : RecordingStopReason::startup_timeout),
              "S02: explicit stop cannot start the UI or validate a frame at or after the deadline");
      } else if (delta < 0ns) {
        check(state.phase == RecordingPhase::recording && state.first_frame->source_pts == 2s &&
                  !state.startup_wait_expired,
              "S02: accepted T0 before deadline beats provisional timeout");
        check(session.stop(RecordingStopReason::user, deadline + 1ms) && port.stops.size() == 2 &&
                  port.stops.back().reason == RecordingStopReason::user,
              "S02: user stop is still routed after the delayed first-frame notification");
      } else {
        check(state.phase == RecordingPhase::starting && !state.first_frame && state.startup_wait_expired,
              "S02: deadline equality and later are rejected");
        port.handler(request.attempt, RecordingCancelled{});
        port.handler(request.attempt, RecordingReleased{});
        check(session.state().phase == RecordingPhase::selecting && session.state().selection == selection &&
                  session.state().sources[0].retry_selected && session.state().sources[1].retry_selected &&
                  !session.state().sources[0].desired && !session.state().sources[1].desired &&
                  port.queries.back().first.format.range == initial_recording_range,
              "S02: cancellation and release preserve the original choices");
      }
    }
  }
}

void new_panel_resets_audio_before_notifying(const RecordingSelection& selection) {
  for (const auto audio : {RecordingAudioSelection{true, true}, {true, false}, {false, true}}) {
    ManualRecordingPort port;
    unsigned first{};
    RecordingSession session(port, [&](const auto& state) {
      if (state.phase == RecordingPhase::selecting && !state.selection) {
        ++first;
        check(all_sources_off(state), "new panel's very first notification is silent");
      }
    }, {});
    check(session.open(), "open a fresh selection");
    session.select(selection, {});
    for (const auto source : {system_source, mic_source})
      if (audio.includes(source)) check(session.set_audio_enabled(source, true, {}), "select source");
    check(!session.open() && session.state().sources[0].desired == audio.system &&
              session.state().sources[1].desired == audio.microphone, "redundant open keeps current choices");
    port.allow(0);
    check(session.start("/tmp"), "start with selected audio");
    const auto request = port.requests.back();
    port.handler(request.attempt, RecordingReceipt{request.resolved, 1s, "saved.mp4"});
    port.handler(request.attempt, RecordingReleased{});
    check(session.open() && first == 2, "a new panel must send a fresh initial state");
    session.select(selection, {});
    check(port.queries.back().first.audio == RecordingAudioSelection{}, "first query also starts silent");
    check(session.set_audio_enabled(mic_source, true, {}), "queue permission");
    session.dismiss();
    check(session.open(), "open after dismiss");
    port.active(port.commands.size() - 1);
    check(all_sources_off(session.state()) && session.state().sources[1].sequence == 0,
          "a dismissed panel cannot restore sources or permission state");
  }
}

void removing_microphone_retires_its_permission_request(const RecordingSelection& selection) {
  for (const bool reopen : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "open before microphone permission cancellation");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, {}) && session.set_audio_enabled(mic_source, true, {}),
          "begin both permission requests independently");
    port.active(0);
    check(session.set_audio_enabled(mic_source, false, {}) && !session.state().sources[1].desired &&
              session.state().sources[0].phase == RecordingSourcePhase::active && port.queries.size() == 2 &&
              !session.start("/tmp"), "removing the microphone retains the pending video queries");
    port.allow(0);
    if (!reopen) {
      port.source(1, {}, 1, RecordingSourcePhase::failed, {}, 0, RecordingSourceError::permission_denied);
      check(session.state().sources[1].phase == RecordingSourcePhase::off && session.start("/tmp") &&
                port.requests.back().resolved.audio == RecordingAudioSelection{true, false},
            "late refusal cannot invalidate a ready system-only recording");
      continue;
    }
    check(session.set_audio_enabled(mic_source, true, {}), "new generation for the same microphone");
    port.active(1);
    port.active(2);
    check(session.state().sources[1].phase == RecordingSourcePhase::waiting_permission &&
              port.queries.size() == 2 && session.state().sources[1].generation == 3,
          "a late grant or close cannot satisfy a newer request for the same source");
    port.active(3);
    check(session.start("/tmp") && port.requests.back().resolved.audio == RecordingAudioSelection{true, true},
          "only the fresh grant activates the dual-source recording");
  }
}

void only_current_probes_can_report_errors(const RecordingSelection& selection) {
  struct Sink final : DiagnosticsPort {
    bool detailed_logging() const override { return enabled; }
    Result<DiagnosticReceipt, Error> record(const DiagnosticEvent& event) override {
      events.push_back(event);
      return Result<DiagnosticReceipt, Error>::success({});
    }
    bool enabled{true};
    std::vector<DiagnosticEvent> events;
  } sink;
  ManualRecordingPort port;
  const auto failure = [] {
    return Error{ErrorCode::permission_denied, "fixture", Retryability::after_user_action,
        {{"reason", "microphone_permission_denied"}, {"api", "capture_activate"},
         {"hresult", "2147942405"}, {"source", "microphone"}, {"detail", "secret_device"},
         {"observedTicks", std::to_string(RecordingClock::now().time_since_epoch().count())}}};
  };
  const auto fail = [&](std::size_t index, const Error& error) {
    const auto& [query, complete] = port.queries.at(index);
    complete(query.id, Result<ResolvedRecording, Error>::failure(error));
  };
  {
    RecordingSession session(port, {}, {});
    session.set_diagnostics(&sink);
    check(session.open(), "open selection for audio probe");
    session.select(selection, {});
    auto movie = RecordingFormat{};
    movie.quality = RecordingQuality::high;
    session.set_format(movie);
    check(port.cancelled_queries == std::vector{port.queries[0].first.id},
          "changing movie quality unsubscribes only the pending movie border request");
    fail(0, failure());
    check(sink.events.empty() && !session.state().capability_error, "ignore cancelled probe");
    fail(2, failure());
    fail(2, failure());
    check(sink.events.size() == 1 && sink.events.front().stage == "probe" &&
              sink.events.front().session_id == SessionId{} &&
              sink.events.front().operation_id == port.queries[2].first.id &&
              sink.events.front().safe_context.at("hresult") == "2147942405" &&
              !sink.events.front().safe_context.contains("detail"),
          "only the current resolve failure is recorded, once, outside an attempt");
    check(session.set_audio_enabled(mic_source, true, RecordingClock::now()) &&
              port.cancelled_queries.size() == 1, "permission leaves the pending video query intact");
    port.source(0, {}, 1, RecordingSourcePhase::failed, RecordingClock::now(), 0,
                RecordingSourceError::permission_denied);
    check(sink.events.size() == 2 && sink.events.back().stage == "probe" &&
              sink.events.back().operation_id != sink.events.front().operation_id &&
              port.queries.size() == 3 && session.state().sources[1].error == RecordingSourceError::permission_denied,
          "permission errors still have their own probe ID");
    check(session.set_audio_enabled(mic_source, true, RecordingClock::now()), "retry permission probe");
    port.active(1);
    session.set_format({RecordingRange::sdr});
    sink.enabled = false;
    session.set_diagnostics(&sink);
    const auto stale = failure();
    std::this_thread::sleep_for(1ms);  // Distinct clock ticks around re-enabling logging.
    sink.enabled = true;
    session.set_diagnostics(&sink);
    fail(3, stale);
    check(sink.events.size() == 2 && session.state().capability_error, "old fault affects the UI only");
    session.select({}, {});
    session.select(selection, {});
    session.select({}, {});
    check(port.cancelled_queries.back() == port.queries.at(6).first.id, "clearing ROI cancels both resolves");
    session.select(selection, {});
    session.dismiss();
    check(port.cancelled_queries.back() == port.queries.at(8).first.id, "dismiss cancels both resolves");
    check(session.open(), "reopen panel after cancelled resolve");
    session.select(selection, {});
    fail(7, failure());
    port.allow(9);
    check(session.start("/tmp") && sink.events.size() == 3 && sink.events.back().stage == "start" &&
              sink.events.back().safe_context.at("seq") == "1" &&
              !sink.events.back().safe_context.contains("firstFaultSeq"), "no probe leaks into an attempt");
    const auto attempt = port.requests.front().attempt;
    port.handler(attempt, RecordingCancelled{});
    port.handler(attempt, RecordingReleased{});
  }
  check(port.cancelled_queries.size() == 10 && port.cancelled_queries.back() == port.queries.at(12).first.id,
        "teardown cancels the pending retry");
  fail(11, failure());
  fail(12, failure());
  check(sink.events.size() == 4 && sink.events.back().stage == "result",
        "callbacks after teardown cannot write to the sink");
}

void source_observations_keep_the_original_owner_and_time(const RecordingSelection& selection) {
  struct Sink final : DiagnosticsPort {
    bool detailed_logging() const override { return enabled; }
    Result<DiagnosticReceipt, Error> record(const DiagnosticEvent& event) override {
      events.push_back(event);
      return Result<DiagnosticReceipt, Error>::success({});
    }
    bool enabled{true};
    std::vector<DiagnosticEvent> events;
  };
  using Phase = RecordingSourcePhase;
  using Problem = RecordingSourceError;
  using Stage = RecordingSourceStage;
  using Api = RecordingSourceApi;
  {
    Sink sink;
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    session.set_diagnostics(&sink);
    check(session.open(), "source command refusal: open");
    session.select(selection, {});
    port.allow(0);
    check(session.set_audio_enabled(system_source, true, RecordingClock::now()), "healthy system lane");
    port.active(0);
    port.admit = false;
    check(!session.set_audio_enabled(mic_source, true, RecordingClock::now()) &&
          sink.events.size() == 1 && sink.events.back().stage == "source" &&
          sink.events.back().outcome == "failure" && !sink.events.back().safe_context.contains("sourceInstance"),
          "a denied preview command has no native instance");
    check(session.start("/tmp"), "synchronous refusal must not prevent a healthy system-only start");
    const auto request = port.requests.back();
    const auto id = request.attempt;
    check(request.resolved.audio == RecordingAudioSelection{true, false} && request.source_generation[1] == 1,
          "a rejected generation is retained only for alignment");
    port.handler(id, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    check(!session.set_audio_enabled(mic_source, true, RecordingClock::now()) &&
          sink.events.size() == 3 && sink.events.back().session_id == id &&
          sink.events.back().safe_context.at("seq") == "2" && sink.events.back().stage == "source" &&
          !sink.events.back().safe_context.contains("firstFaultSeq"), "refusal doesn't create a media fault");
    for (auto generation : {1u, 2u})
      port.handler(id, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault, .source = mic_source,
          .source_generation = generation});
    port.handler(id, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault, .source = system_source,
        .source_generation = 1});
    check(sink.events.size() == 4 && sink.events.back().safe_context.at("firstFaultSeq") == "3",
          "neither refusal grants a request or claims the first genuine media fault");
    port.handler(id, RecordingReceipt{request.resolved, 1s, "fixture", {}, {true, false}});
    port.handler(id, RecordingReleased{});
    check(!session.busy() && sink.events.back().outcome == "saved", "system-only recording can finish normally");
  }
  for (bool bound_first : {false, true}) for (bool toggled : {false, true}) {
    Sink sink;
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    session.set_diagnostics(&sink);
    check(session.open(), "source facts: open");
    session.select(selection, {});
    port.allow(0);
    const auto start = RecordingClock::now();
    check(session.set_audio_enabled(mic_source, true, start), "source facts: request preview");
    const auto scope = session.state().audio_scope;
    if (toggled) {
      sink.enabled = false;
      session.set_diagnostics(&sink);
    }
    const RecordingSourceFact preview{scope, mic_source, 1, {}, 4, 1, RecordingClock::now(),
        Problem::unavailable, {.stage = Stage::bind, .api = Api::audio_unit,
            .os_status = -10879, .device_match = false, .aggregate = true}};
    if (toggled) {
      std::this_thread::sleep_for(1ms);
      sink.enabled = true;
      session.set_diagnostics(&sink);
    }
    check(session.start("/tmp"), "source facts: bind before preview delivery");
    const auto request = port.requests.back();
    const auto id = request.attempt;
    const auto deliver = [&](bool bound) {
      port.commands.at(0).second({scope, mic_source, 1, bound ? std::optional{id} : std::nullopt,
          1, Phase::failed, RecordingClock::now(), 0, preview.error, {}, preview});
    };
    deliver(bound_first);
    check(session.state().sources[1].desired != bound_first, "only bound snapshot changes the button");
    deliver(!bound_first);
    deliver(true);
    check(!session.state().sources[1].desired && session.state().sources[1].phase == Phase::failed &&
          sink.events.size() == (toggled ? 1u : 2u), "no duplicate or disabled preview logging");
    if (!toggled) {
      const auto& event = sink.events.back();
      check(event.session_id == SessionId{} && event.operation_id != request.capability_query &&
          event.stage == "source" && event.outcome == "failure" &&
          event.safe_context.at("sourceOperation") == std::to_string(event.operation_id.value) &&
          event.safe_context.at("observedNs") == std::to_string(
              std::chrono::duration_cast<std::chrono::nanoseconds>(preview.at - start).count()) &&
          !event.safe_context.contains("firstFaultSeq"), "preview belongs to original command and clock");
    }
    port.handler(id, RecordingFirstFrame{request.resolved, {}, RecordingClock::now()});
    const auto send = [&](std::size_t index, const RecordingSourceFact& fact, std::uint64_t seq) {
      port.commands.at(index).second({scope, mic_source, fact.generation, id, seq,
          fact.error == Problem::none ? Phase::active : Phase::failed,
          RecordingClock::now(), 0, fact.error, {}, fact});
    };
    check(session.set_audio_enabled(mic_source, true, RecordingClock::now()), "open in recording");
    const RecordingSourceFact failed{scope, mic_source, 2, id, 5, 1, RecordingClock::now(),
        Problem::permission_denied, {.stage = Stage::permission, .api = Api::av_capture, .authorized = false}};
    send(1, failed, 1);
    check(sink.events.back().safe_context.at("firstFaultSeq") == "2" &&
          sink.events.back().safe_context.at("reason") == "audio_source_permission" &&
          sink.events.back().safe_context.at("authorized") == "0" &&
          sink.events.back().session_id == id && sink.events.back().operation_id == request.capability_query,
          "a failed open before activation still gets the first fault");
    check(session.set_audio_enabled(mic_source, true, RecordingClock::now()), "explicit retry");
    const auto now = RecordingClock::now();
    RecordingSourceFact fact{scope, mic_source, 3, id, 6, 1, now, Problem::none, {Stage::active}};
    send(2, fact, 1);
    check(sink.events.back().outcome == "active", "activation is not a packet");
    fact.detail.stage = Stage::first_packet;
    ++fact.sequence;
    send(2, fact, 2);
    send(2, fact, 3);
    check(sink.events.back().outcome == "first_packet" && sink.events.back().safe_context.at("seq") == "4" &&
          session.state().sources[1].phase == Phase::active && session.state().sources[1].peak == 0.f,
          "a silent packet is logged once, independent of level updates");
    const auto before = sink.events.size();
    fact.detail = {.stage = Stage::running, .api = Api::core_audio, .exception = true};
    fact.error = Problem::disconnected;
    ++fact.sequence;
    const auto media = [&](const RecordingSourceFact& observation) {
      port.handler(id, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault,
          .source = mic_source, .at = now + 3s, .source_generation = 3, .source_fact = observation});
    };
    auto other = fact;
    ++other.scope;
    media(other);
    other = fact;
    other.attempt = SessionId{id.value + 1};
    media(other);
    other = fact;
    ++other.generation;
    media(other);
    check(sink.events.size() == before, "invalid ownership cannot claim a key");
    if (bound_first) media(fact);
    send(2, fact, 4);
    if (!bound_first) media(fact);
    port.active(2, id, 5, now + 3s, 1.f);
    check(sink.events.size() == before + 1 && sink.events.back().safe_context.at("exception") == "1" &&
          sink.events.back().safe_context.at("observedNs") == sink.events[before - 1].safe_context.at("observedNs") &&
          sink.events.back().safe_context.at("firstFaultSeq") == "2" &&
          session.state().sources[1].phase == Phase::failed && session.state().sources[1].peak == 0.f,
          "media/GUI duplicates use the unadjusted failure time and never revive a failed lane");
    port.admit = false;
    check(!session.set_audio_enabled(mic_source, true, RecordingClock::now()) &&
          sink.events.back().safe_context.at("phase") == "command", "synchronous refusal is logged");
    const auto count = sink.events.size();
    port.handler(id, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::fault,
        .source = mic_source, .source_generation = 4});
    media(fact);
    check(sink.events.size() == count && port.stops.empty(), "a refused lane grants no media request");
    port.handler(id, RecordingCancelled{});
    port.handler(id, RecordingReleased{});
  }
}

void diagnostic_facts_are_scoped_and_nonterminal(const RecordingSelection& selection) {
  struct Sink final : DiagnosticsPort {
    bool detailed_logging() const override { return true; }
    Result<DiagnosticReceipt, Error> record(const DiagnosticEvent& event) override {
      events.push_back(event);
      if (event.stage == "fault") return Result<DiagnosticReceipt, Error>::failure({});
      return Result<DiagnosticReceipt, Error>::success({});
    }
    std::vector<DiagnosticEvent> events;
  } sink;
  ManualRecordingPort port;
  int outcomes = 0;
  RecordingSession session(port, {}, [&](const RecordingEvent&) {
    check(sink.events.back().stage == "result", "result logged before completion callback");
    ++outcomes;
  });
  session.set_diagnostics(&sink);
  check(session.open(), "diagnostics open");
  session.select(selection, {});
  check(session.set_audio_enabled(system_source, true, {}), "diagnostics select");
  port.allow(0);
  check(session.start("/tmp"), "diagnostics start");
  const auto request = port.requests.front();
  const auto id = request.attempt;
  const auto now = RecordingClock::now();
  constexpr auto system = RecordingAudioSource::system;
  constexpr auto fault = RecordingDiagnostic::Kind::fault;
  port.handler(id, RecordingFirstFrame{request.resolved, 0ns, now});
  port.handler(SessionId{id.value + 1}, RecordingDiagnostic{fault, system, "source_timeout"});
  port.handler(id, RecordingDiagnostic{fault, RecordingAudioSource::microphone, "ingress_full"});
  port.handler(id, RecordingDiagnostic{.kind = fault, .source = system, .reason = "source_timeout",
                                       .source_generation = request.source_generation[0] + 1});
  port.handler(id, RecordingDiagnostic{.kind = fault, .source = system, .reason = "pcm_copy",
                                       .source_generation = request.source_generation[0]});
  port.source(0, id, 1, RecordingSourcePhase::failed, now, 1.f, RecordingSourceError::disconnected);
  check(sink.events.size() == 2 && sink.events.back().safe_context.at("reason") == "pcm_copy" &&
            session.state().sources[0].peak == 0 && !session.state().sources[0].desired &&
            session.state().phase == RecordingPhase::recording && port.stops.empty(),
        "old or unselected events ignored, failed logging and audio fault cannot stop");
  port.handler(id, RecordingDiagnostic{RecordingDiagnostic::Kind::recovered, system, "source_resumed"});
  check(sink.events.back().safe_context.at("dropped") == "1", "log write failure is accounted for");
  check(session.stop(RecordingStopReason::user, now + 2s), "explicit user stop");
  port.handler(id, RecordingDiagnostic{.kind = RecordingDiagnostic::Kind::cleanup, .source = system,
                                       .reason = "stream_stop", .source_generation = request.source_generation[0]});
  const RecordingInterruption interruption{std::nullopt, {ErrorCode::capture_failed, "test",
      Retryability::never, {{"reason","recording_media_stalled"}}}};
  port.handler(id, RecordingReceipt{request.resolved, 1s, "private", interruption});
  port.handler(id, RecordingDiagnostic{fault, system, "clock_delta"});
  port.handler(id, RecordingCancelled{});
  check(outcomes == 1 && sink.events.size() == 6 && sink.events[3].stage == "stop" &&
            sink.events[4].stage == "cleanup" && sink.events.back().outcome == "partial" &&
            sink.events.back().safe_context.at("firstFaultSeq") == "2",
        "first issue, user stop, cleanup and single partial result stay distinct");
  for (const auto& event : sink.events)
    check(event.session_id == id && event.operation_id == request.capability_query && event.detail_only,
          "one attempt and query for all diagnostic events");
}

void pause_confirmations_and_levels_use_the_matching_boundary(const RecordingSelection& selection) {
  constexpr auto t0 = RecordingClock::time_point{} + 2s;
  constexpr RecordingProtectionGeneration generation = 7;
  constexpr auto system = RecordingAudioSource::system;
  ManualRecordingPort port;
  std::vector<RecordingEvent> outcomes;
  RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
  check(session.open(), "S03: open for pause testing");
  session.select(selection, {});
  check(session.set_audio_enabled(system, true, {}), "S03: choose system");
  port.allow(0);
  check(session.start("/tmp"), "S03: start with one audio source");
  const auto request = port.requests.front();
  check(session.hold_protection(request.attempt, generation), "S03: record the protection generation");
  port.handler(request.attempt, RecordingProtectionReady{generation});
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, 9s, t0 + 1s, t0});
  check(session.state().elapsed_at(t0 + 2s) == 2s, "S03: time interpolates from mapped media T0");
  port.active(0, request.attempt, 1, t0 + 4s, .5f);
  port.active(0, request.attempt, 2, t0 + 3s, .25f);
  port.commands[0].second({request.audio_scope, mic_source, request.source_generation[0], request.attempt,
                           3, RecordingSourcePhase::active, t0 + 4s, .75f});
  const auto& sources = session.state().sources;
  check(outcomes.empty() && sources[0].peak == .5f && sources[0].sequence == 1 &&
            sources[1].phase == RecordingSourcePhase::off && sources[1].peak == 0.f && !sources[1].sequence,
        "S03: a backward timestamp and a misrouted update cannot change either meter");
  check(session.set_paused(true, t0 + 5s), "S03: request pause");
  const auto pause = port.pauses.front();
  check(!session.set_paused(true, t0 + 5s + 1ms) && !session.set_paused(false, t0 + 5s + 2ms),
        "S03: neither a duplicate nor an opposite command can supersede the unconfirmed action");
  check(port.pauses.size() == 1 && session.state().pending_pause->sequence == pause.sequence,
        "S03: just one command remains in flight");
  port.handler(SessionId{request.attempt.value + 1}, RecordingPauseApplied{pause.sequence, true, t0 + 5s, 5s});
  port.handler(request.attempt, RecordingPauseApplied{pause.sequence - 1, true, t0 + 5s, 5s});
  check(!session.state().paused && session.state().elapsed_at(t0 + 6s) == 6s,
        "S03: stale or delayed confirmation cannot preempt a running timer");
  port.handler(request.attempt, RecordingPauseApplied{pause.sequence, true, t0 + 5s + 1ns, 5s + 1ns});
  port.handler(request.attempt, RecordingPauseApplied{pause.sequence, true, t0 + 6s, 6s});
  port.active(0, request.attempt, 3, t0 + 6s, .25f);
  check(session.state().paused && !session.state().pending_pause && !session.open() &&
            session.state().elapsed_at(t0 + 7s) == 5s + 1ns &&
            session.state().sources[0].peak == 0.f,
        "S03: matching pause freezes length and ownership and clears the meter");
  check(session.set_paused(false, t0 + 7s), "S03: request resume");
  const auto resume = port.pauses.back();
  port.handler(request.attempt, RecordingPauseApplied{resume.sequence, false, t0 + 6s, 5s + 1ns, generation});
  port.handler(request.attempt, RecordingPauseApplied{resume.sequence + 1, false, t0 + 8s, 5s + 1ns, generation});
  check(session.state().elapsed_at(t0 + 8s) == 5s + 1ns && session.state().pending_pause && session.state().paused,
        "S03: a stale frame or a different request cannot resume");
  port.handler(request.attempt, RecordingPauseRejected{resume.sequence,
      {ErrorCode::capture_failed, "test", Retryability::same_input, {}}});
  check(session.state().pause_error && !session.state().pending_pause && session.state().paused,
        "S03: bounded resume failure leaves pause available for retry");
  check(session.set_paused(false, t0 + 8s), "S03: retry resume");
  const auto retry = port.pauses.back();
  port.handler(request.attempt, RecordingPauseApplied{retry.sequence, false, t0 + 8s, 5s + 1ns});
  port.active(0, request.attempt, 4, t0 + 7s, .35f);
  check(!session.state().paused && !session.state().pending_pause &&
            session.state().elapsed_at(t0 + 9s) == 6s + 1ns &&
            session.state().sources[0].peak == 0.f,
        "S03: resumes at the confirmed boundary even when no exclusion generation is available");
  port.active(0, request.attempt, 5, t0 + 8s, 0.f);
  check(sources[0].phase == RecordingSourcePhase::active && sources[0].sequence == 5 &&
            sources[0].at == t0 + 8s && sources[0].peak == 0.f, "S03: real silence is a valid level");
  check(session.set_paused(true, t0 + 9s), "S03: request a second pause");
  port.handler(request.attempt, RecordingPauseApplied{port.pauses.back().sequence, true, t0 + 9s, 6s + 1ns});
  check(session.set_paused(false, t0 + 10s), "S03: request a second resume");
  port.handler(request.attempt, RecordingProtectionDrained{generation});
  port.handler(request.attempt, RecordingPauseApplied{port.pauses.back().sequence, false, t0 + 10s, 6s + 1ns, generation});
  check(session.state().elapsed_at(t0 + 11s) == 7s + 1ns && outcomes.empty(),
        "S03: a retired exclusion generation does not invalidate a confirmed media boundary");
}

void stop_wins_in_each_running_substate(const RecordingSelection& selection) {
  constexpr auto t0 = RecordingClock::time_point{};
  for (int substate = 0; substate < 4; ++substate) {
    ManualRecordingPort port;
    std::vector<RecordingEvent> outcomes;
    bool quit = false;
    RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
    check(session.open(), "S03: open for each stop substate");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, {}), "S03: select system");
    port.allow(0);
    check(session.start("/tmp"), "S03: start for each stop substate");
    const auto request = port.requests.front();
    port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, t0});
    port.active(0, request.attempt, 1, t0, .75f);
    check(session.state().sources[0].peak == .75f, "S03: a valid level precedes stop");
    if (substate >= 1) check(session.set_paused(true, t0 + 1s), "S03: pause pending");
    if (substate >= 2) {
      port.handler(request.attempt, RecordingPauseApplied{port.pauses.back().sequence, true, t0 + 1s, 1s});
      check(session.state().paused && !session.open(), "S03: pause still owns session");
    }
    if (substate == 3) check(session.set_paused(false, t0 + 2s), "S03: resume pending");
    if (substate >= 2) session.finish_before_quit([&] { quit = true; }, t0 + 3s);
    else check(session.stop(RecordingStopReason::user, t0 + 3s), "S03: user can stop");
    if (substate != 0) {
      const auto command = port.pauses.back();
      port.handler(request.attempt, RecordingPauseApplied{command.sequence, command.paused, t0 + 3s, 3s});
    }
    port.active(0, request.attempt, 2, t0 + 3s, .5f);
    port.source(0, request.attempt, 3, RecordingSourcePhase::failed, t0 + 4s, 0.f,
                RecordingSourceError::permission_denied);
    const auto& lane = session.state().sources[0];
    check(session.state().phase == RecordingPhase::saving && !session.state().pending_pause &&
              lane.sequence == 1 && lane.peak == 0.f && lane.error == RecordingSourceError::none &&
              !session.open() && !quit,
          "S03: late nonterminal events cannot revive controls or release ownership");
    const auto elapsed = session.state().elapsed_at(t0 + 4s);
    check(elapsed == (substate >= 2 ? 1s : 3s), "S03: pending resume stops at the last effective interval");
    port.handler(request.attempt, RecordingCancelled{});
    check(outcomes.size() == 1 && !session.open() && !quit, "S03: result alone cannot unlock");
    port.handler(request.attempt, RecordingReleased{});
    if (substate >= 2) check(quit, "S03: quit completes after both terminal events");
    else check(session.state().phase == RecordingPhase::selecting, "S03: cancelled attempt releases to selection");
  }
}

void stop_command_carries_boundary_when_resume_ack_is_queued(const RecordingSelection& selection) {
  constexpr auto t0 = RecordingClock::time_point{} + 1s;
  constexpr auto pause_at = t0 + 2s + 1ns;
  constexpr auto pause_elapsed = 2s + 1ns;
  constexpr auto stop_at = t0 + 5s;
  const auto source_samples = std::array{t0 + 1s, pause_at - 1ns, pause_at, t0 + 4s, stop_at};
  for (const bool resume_ack_delivered : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "S07: open for queued resume acknowledgement");
    session.select(selection, {});
    port.allow(0);
    check(session.start("/tmp"), "S07: start first effective segment");
    const auto attempt = port.requests.front().attempt;
    port.handler(attempt, RecordingFirstFrame{port.requests.front().resolved, {}, t0});
    check(session.set_paused(true, t0 + 2s), "S07: request pause before already accepted media ends");
    const auto pause_sequence = port.pauses.back().sequence;
    port.handler(attempt, RecordingPauseApplied{pause_sequence, true, pause_at, pause_elapsed});
    check(session.set_paused(false, t0 + 3s), "S07: request a current frame to resume");
    const RecordingPauseApplied queued_resume{port.pauses.back().sequence, false, t0 + 4s, pause_elapsed};
    if (resume_ack_delivered) port.handler(attempt, queued_resume);
    check(session.stop(RecordingStopReason::user, stop_at), "S07: stop after the port applied resume");
    const auto& command = port.stops.back();
    check(command.at == stop_at, "S07: media cap cannot overwrite the actual stop event time");
    if (!resume_ack_delivered) {
      check(command.confirmed_pause && command.confirmed_pause->sequence == pause_sequence &&
                command.confirmed_pause->at == pause_at && command.confirmed_pause->elapsed == pause_elapsed,
            "S07: stop transports the confirmed pause boundary before the queued resume ACK");
      const auto cutoff = std::min(command.at, command.confirmed_pause->at);
      check(std::ranges::count_if(source_samples, [=](auto sample) { return sample < cutoff; }) == 2,
            "S07: the stop command excludes the pause boundary and already resumed source samples");
      port.handler(attempt, queued_resume);
      const auto earlier = t0 + 1s;
      check(session.stop(RecordingStopReason::display_changed, earlier),
            "S07: an earlier stop is still delivered");
      const auto& updated = port.stops.back();
      check(updated.at == earlier && updated.confirmed_pause && updated.confirmed_pause->at == pause_at,
            "S07: a new cutoff version preserves the last GUI-confirmed pause");
    } else {
      check(!command.confirmed_pause, "S07: a confirmed resumed segment is not truncated at the old pause");
    }
  }
}

void cutoff_confirmation_controls_the_delayed_hint(const RecordingSelection& selection) {
  constexpr auto at = RecordingClock::time_point{} + 10s;
  for (const bool completes_before_hint : {true, false}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "S05: open for cutoff confirmation");
    session.select(selection, {});
    port.allow(0);
    check(session.start("/tmp"), "S05: start for cutoff confirmation");
    const auto request = port.requests.front();
    port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, at - 1s});
    check(session.stop(RecordingStopReason::user, at), "S05: stop for cutoff confirmation");
    const auto stop = port.stops.back();
    check(!session.state().show_saving_at(at + 999ms), "S05: elapsed time alone cannot display the hint");
    port.handler(request.attempt, RecordingStopCutoffInstalled{stop.version});
    check(!session.state().show_saving_at(at + 350ms - 1ns), "S05: even a confirmed cut cannot show the hint early");
    if (completes_before_hint) {
      port.handler(request.attempt, RecordingCancelled{});
      check(!session.state().show_saving_at(at + 350ms), "S05: already completed never shows a hint");
      continue;
    }
    check(session.state().show_saving_at(at + 350ms), "S05: exact 350 ms and installed cutoff both required");
    check(session.stop(RecordingStopReason::display_changed, at - 1ms), "S05: submit earlier cutoff");
    const auto updated = port.stops.back();
    check(updated.version == stop.version + 1 && !session.state().show_saving_at(at + 500ms),
          "S05: earlier cutoff invalidates the old confirmation");
    port.handler(request.attempt, RecordingStopCutoffInstalled{stop.version});
    check(!session.state().show_saving_at(at + 500ms), "S05: delayed old confirmation cannot reactivate the hint");
    port.handler(request.attempt, RecordingStopCutoffInstalled{updated.version});
    check(session.state().show_saving_at(at + 500ms), "S05: latest confirmation permits the hint");
  }
}

void protection_drains_before_release_in_both_result_orders(const RecordingSelection& selection) {
  constexpr auto now = RecordingClock::time_point{};
  for (const bool result_first : {false, true}) {
    ManualRecordingPort port;
    std::vector<RecordingEvent> outcomes;
    bool release_during_drain = false;
    RecordingSession session(port, [&](const RecordingSessionState& state) {
      if (state.attempt && state.protection.size() == 2 && state.protection[1].drained &&
          !release_during_drain) {
        release_during_drain = true;
        port.handler(*state.attempt, RecordingReleased{});
      }
    }, [&](const RecordingEvent& event) { outcomes.push_back(event); });
    check(session.open(), "S05: open for protection lifecycle");
    session.select(selection, {});
    check(session.set_audio_enabled(mic_source, true, {}), "S05: select mic");
    port.allow(0);
    check(session.start("/tmp"), "S05: start for protection lifecycle");
    const auto request = port.requests.front();
    check(session.hold_protection(request.attempt, 10) && session.hold_protection(request.attempt, 11) &&
              !session.hold_protection(request.attempt, 10), "S05: one registration per generation");
    port.handler(request.attempt, RecordingProtectionReady{12});
    port.handler(request.attempt, RecordingProtectionReady{10});
    port.handler(request.attempt, RecordingProtectionReady{11});
    check(session.state().protection.size() == 2 && session.state().protection[0].ready &&
              session.state().protection[1].ready, "S05: readiness belongs only to a held generation");
    port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
    check(session.set_paused(true, now + 500ms), "S05: pause before device interruption");
    port.handler(request.attempt, RecordingPauseApplied{
        port.pauses.back().sequence, true, now + 500ms, 500ms});
    const RecordingInterruption interruption{RecordingAudioSource::microphone,
        {ErrorCode::capture_failed, "test", Retryability::after_recreate, {}}};
    port.handler(request.attempt, RecordingInterrupted{interruption, now + 1s});
    check(session.state().phase == RecordingPhase::saving && session.state().interruption &&
              session.state().interruption->source == interruption.source &&
              session.state().elapsed_at(now + 1s) == 500ms &&
              port.stops.back().reason == RecordingStopReason::interrupted &&
              port.stops.back().protection_generations == std::vector<RecordingProtectionGeneration>{10, 11},
          "S05: paused device interruption freezes the existing prefix and preserves both generations");
    const RecordingReceipt receipt{request.resolved, 500ms, "/tmp/prefix.mp4", interruption};
    if (result_first) port.handler(request.attempt, receipt);
    port.handler(request.attempt, RecordingReleased{});
    port.handler(SessionId{request.attempt.value + 1}, RecordingProtectionDrained{10});
    port.handler(request.attempt, RecordingProtectionDrained{12});
    check(!session.state().protection[0].drained && !session.state().protection[1].drained && !session.open(),
          "S05: wrong attempt, unknown generation and premature release cannot unlock");
    port.handler(request.attempt, RecordingProtectionDrained{10});
    port.handler(request.attempt, RecordingProtectionDrained{10});
    check(session.state().protection[0].drained && !session.state().protection[1].drained && !session.open(),
          "S05: only the real generation becomes safe to revoke");
    port.handler(request.attempt, RecordingProtectionDrained{11});
    check(release_during_drain && !session.open(),
          "S05: release during the last UI drain callback is premature");
    if (!result_first) {
      const auto version = port.stops.back().version;
      check(session.stop(RecordingStopReason::user, now) && port.stops.back().version == version + 1 &&
                port.stops.back().protection_generations.empty() &&
                session.state().protection[0].drained && session.state().protection[1].drained,
            "S05: earlier cutoff recomputes without reviving drained protection");
    }
    port.handler(request.attempt, RecordingReleased{});
    if (!result_first) {
      check(!session.open() && outcomes.empty(), "S05: release alone cannot unlock");
      port.handler(request.attempt, receipt);
    }
    check(outcomes.size() == 1 && std::get<RecordingReceipt>(outcomes.front()).interruption->source ==
              RecordingAudioSource::microphone && session.open(),
          "S05: valid prefix receipt retains its interruption cause and release unlocks");
  }
}

class TestCastSink final : public CastSink {
 public:
  void close() override { ++closes; }
  std::atomic<unsigned> closes{};
};

void edge_resize_keeps_only_live_previews(const RecordingSelection& selection) {
  using Edit = RecordingSession::Edit;
  {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "resize: non-gesture control");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, {}), "resize: request pending");
    auto update = selection;
    ++update.local_pixels.width;
    session.select(update, {});
    port.active(0);
    check(session.state().sources[0].phase == RecordingSourcePhase::active && port.commands.size() == 1,
          "resize: direct valid update preserves ordinary pending authorization");
  }
  for (const bool commit : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "resize: reentrant open");
    session.select(selection, {});
    port.allow(0);
    port.allow(1);
    check(session.set_audio_enabled(system_source, true, {}) &&
          session.set_audio_enabled(mic_source, true, {}), "resize: system pending, mic active");
    port.active(1);
    auto next = selection;
    ++next.local_pixels.width;
    port.on_source = [&] {
      if (commit) session.select(next, {}, Edit::resized);
      else session.select({}, {});
    };
    session.select({}, {}, Edit::resizing);
    if (commit) {
      check(session.state().selection == next && port.queries.size() == 4 &&
            session.state().sources[1].desired && session.set_audio_enabled(mic_source, false, {}) &&
            all_sources_off(session.state()), "resize: inline commit wins and mic remains closeable");
    } else {
      check(!session.state().selection && all_sources_off(session.state()),
            "resize: inline cancellation retires both");
    }
    check(port.commands.size() == 4 && !port.commands[2].first.enabled &&
          !port.commands[3].first.enabled, "resize: each source closed exactly once");
  }
  enum class Case { movie, cast, revoked, pending, empty, other, generation, replace, interrupt };
  for (auto test : {Case::movie, Case::cast, Case::revoked, Case::pending, Case::empty, Case::other,
                    Case::generation, Case::replace, Case::interrupt}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "resize: open");
    session.select(selection, {});
    port.allow(0);
    port.allow(1);
    check(session.set_audio_enabled(system_source, true, {}) &&
          session.set_audio_enabled(mic_source, true, {}), "resize: preview both");
    port.active(0);
    if (test != Case::pending) port.active(1);
    auto sink = std::make_shared<TestCastSink>();
    session.select({}, {}, Edit::resizing);
    session.select({}, {}, Edit::resizing);
    check(!session.state().selection && !session.state().resolved && !session.state().cast_resolved &&
          !session.start("/tmp") && !session.start("", {}, {}, sink) &&
          !session.set_audio_enabled(mic_source, true, {}), "resize: no start or acquisition");
    if (test == Case::interrupt) {
      check(session.interrupt(session.state().audio_scope, RecordingStopReason::interrupted, {}) &&
            port.closes.size() == 1 && session.open() && all_sources_off(session.state()),
            "resize: interrupt retires old preview");
      continue;
    }
    if (test == Case::revoked) port.tokens[1]->invalidate_retry();
    if (test == Case::pending) port.active(1);
    auto next = selection;
    if (test != Case::movie) ++next.local_pixels.width;
    if (test == Case::other) next.display.id = DisplayId{99};
    if (test == Case::generation) ++next.generation;
    if (test == Case::empty) session.select({}, {}, Edit::resized);
    else session.select(next, {}, test == Case::replace ? Edit::replace : Edit::resized);
    if (test == Case::empty || test == Case::other || test == Case::generation || test == Case::replace) {
      check(all_sources_off(session.state()) && port.commands.size() == 4 &&
            !port.commands[2].first.enabled && !port.commands[3].first.enabled,
            "resize: abandoning or replacing closes both");
      continue;
    }
    check(!session.start("/tmp") && !session.start("", {}, {}, sink), "resize: must revalidate both");
    port.allow(2);
    port.allow(3);
    const bool dual = test == Case::movie || test == Case::cast;
    check((test == Case::cast ? session.start("", {}, {}, sink) : session.start("/tmp")) &&
          port.requests.back().resolved.audio == RecordingAudioSelection{true, dual} &&
          port.commands.size() == (dual ? 2u : 3u), "resize: never reopen or inherit invalid audio");
  }
}

void target_queries_are_independent(const RecordingSelection& selection) {
  ManualRecordingPort port;
  RecordingSession session(port, {}, {});
  check(session.open(), "cast split: open");
  RecordingFormat format{RecordingRange::sdr, RecordingSdrGamut::display_p3,
                         RecordingChromaPreference::prefer_444, RecordingFrameRate::fps_120,
                         RecordingQuality::high};
  session.select(selection, format);
  const auto movie = port.queries[0].first, cast = port.queries[1].first;
  check(movie.id != cast.id && movie.target == RecordingTarget::movie && !movie.cast_settings &&
            movie.format == format && cast.target == RecordingTarget::cast &&
            cast.cast_settings == RecordingCastSettings{} &&
            cast.format == RecordingFormat{RecordingRange::sdr} && port.commands.empty(),
        "cast split: silent, 420 / 709 / 30 by default, independent from movie 444 / P3 / 120");
  const RecordingCastSettings quality{CastPreference::quality, CastFrameRate::fps_60};
  session.set_preferences(format, quality.preference, quality.frame_rate);
  check(port.queries.size() == 3 && port.cancelled_queries == std::vector{cast.id} &&
            port.queries[2].first.format.frame_rate == RecordingFrameRate::fps_60 &&
            port.queries[2].first.cast_settings == quality, "cast split: update cast only");
  port.allow(1);
  check(!session.state().cast_resolved, "cast split: old cast completion cannot revive");
  port.allow(2);
  const auto cast_id = session.state().cast_capability_query;
  format.quality = RecordingQuality::low;
  session.set_format(format);
  check(port.cancelled_queries == std::vector{cast.id, movie.id} && port.queries.size() == 4 &&
            port.queries[3].first.format == format && session.state().cast_capability_query == cast_id,
        "cast split: change movie independently");
  port.allow(0);
  check(!session.state().resolved, "cast split: stale movie completion cannot revive");
  auto sink = std::make_shared<TestCastSink>();
  check(!session.start("", {}, cast_id) && !session.start("/tmp", {}, cast_id, sink) &&
            !session.start("", {}, movie.id, sink) && !session.start("/tmp", {}, cast_id),
        "cast split: directory, sink, and query must all identify the same target");
  port.queries[3].second(port.queries[3].first.id, Result<ResolvedRecording, Error>::failure({}));
  check(session.state().capability_error && !session.state().cast_capability_error &&
            session.start("", {}, cast_id, sink), "cast split: movie failure cannot block cast");
  const auto request = port.requests.front();
  check(request.output_directory.empty() && request.cast == sink && request.resolved.cast_settings == quality &&
            request.resolved.target == RecordingTarget::cast && request.capability_query == cast_id &&
            session.state().resolved->target == RecordingTarget::cast && !session.state().capability_error,
        "cast split: freeze cast as the running target");
  session.set_preferences(format, CastPreference::smooth, CastFrameRate::fps_30);
  check(session.state().resolved->cast_settings == quality && port.queries.size() == 4,
        "cast split: changing preferences in flight cannot mutate the running target");
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, {}});
  session.cast_ready();
  check(!session.set_paused(true, {}) && session.set_audio_enabled(mic_source, true, {}),
        "cast split: no movie pause but allow live audio");
  port.active(0, request.attempt, 1, {}, 1.4f);
  check(session.state().sources[1].peak == 1.f, "cast split: clamp native meter");
  const auto route = session.interrupt_route();
  RecordingAudioScope interrupted{};
  const auto at = RecordingClock::now();
  std::thread native([&] { interrupted = route->interrupt(at); });
  native.join();
  check(interrupted == request.audio_scope && !request.scope_gate->open() &&
            request.scope_gate->cutoff() == at && sink->closes == 1 && port.stops.empty() &&
            !session.set_audio_enabled(system_source, true, at),
        "cast split: native event seals submissions before the GUI processes stop");
  check(session.interrupt(interrupted, RecordingStopReason::interrupted, at + 10ms) &&
            port.stops.back().at == at, "cast split: propagate earliest native cutoff");
  port.handler(request.attempt, RecordingCancelled{});
  port.handler(request.attempt, RecordingReleased{});
  check(!session.busy() && !route->interrupt(at), "cast split: late callbacks cannot reach a new session");

  for (int bad = 0; bad < 6; ++bad) {
    ManualRecordingPort malformed;
    RecordingSession strict(malformed, {}, {});
    check(strict.open(), "cast contract: open");
    strict.select(selection, {});
    const auto q = malformed.queries[1].first;
    auto mode = ResolvedRecording{q.selection, q.format, RecordingChroma::yuv420, {}, {}, q.target, q.cast_settings};
    if (bad == 0) mode.target = RecordingTarget::movie;
    if (bad == 1) mode.cast_settings.reset();
    if (bad == 2) mode.chroma = RecordingChroma::yuv444;
    if (bad == 3) mode.format.frame_rate = RecordingFrameRate::fps_120;
    if (bad == 4) mode.format.hdr_reference_white = PqDiffuseWhite::nits_100;
    if (bad == 5) mode.cast_settings->hdr_reference_white = PqDiffuseWhite::nits_100;
    malformed.reply(1, mode);
    malformed.allow(0);
    check(strict.state().cast_capability_error && !strict.state().cast_resolved &&
              !strict.start("", {}, {}, sink) && strict.start("/tmp"),
          "cast contract: reject wrong target/settings/chroma/rate/white without blocking movie");
  }
}

void shared_white_survives_inline_changes(const RecordingSelection& selection) {
  RecordingFormat low;
  low.hdr_reference_white = PqDiffuseWhite::nits_100;
  auto next = selection;
  next.display.id = DisplayId{99};
  auto sink = std::make_shared<TestCastSink>();
  {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "white: open for inline source retirement");
    session.select(selection, {});
    port.allow(0);
    port.allow(1);
    check(session.set_audio_enabled(system_source, true, {}), "white: enable source on previous display");
    port.on_source = [&] {
      session.set_preferences(low, CastPreference::quality, CastFrameRate::fps_60);
      check(port.queries.size() == 2 && !session.state().resolved && !session.state().cast_resolved &&
                !session.start("/tmp") && !session.start("", {}, {}, sink),
            "white: changing settings while closing a source cannot reuse the previous selection");
    };
    session.select(next, {});
    check(session.state().selection == next && port.queries.size() == 4 &&
              port.queries[2].first.selection == next && port.queries[2].first.format == low &&
              port.queries[3].first.selection == next &&
              port.queries[3].first.format.hdr_reference_white == low.hdr_reference_white &&
              port.queries[3].first.cast_settings == RecordingCastSettings{
                  CastPreference::quality, CastFrameRate::fps_60, low.hdr_reference_white},
          "white: the destination and latest inline preferences both survive source retirement");
  }
  for (const bool move : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "white: open for cancellation reentry");
    session.select(selection, {});
    port.on_cancel = [&] {
      port.allow(1);
      check(!session.state().cast_resolved && !session.start("", {}, {}, sink),
            "white: cancellation of the movie invalidates the pending cast first");
      if (move) session.select(next, low);
      else session.set_preferences({}, CastPreference::quality, CastFrameRate::fps_60);
    };
    session.select(selection, low);
    check(port.queries.size() == 4 &&
              port.cancelled_queries == std::vector{port.queries[0].first.id, port.queries[1].first.id},
          "white: only issued queries are cancelled and only the final replacements are sent");
    port.allow(2);
    port.allow(3);
    const auto& state = session.state();
    check(state.selection == (move ? next : selection) && state.resolved && state.cast_resolved &&
              state.cast_resolved->cast_settings &&
              state.resolved->format == (move ? low : RecordingFormat{}) &&
              state.cast_resolved->format.hdr_reference_white == state.resolved->format.hdr_reference_white &&
              state.cast_resolved->cast_settings->frame_rate ==
                  (move ? CastFrameRate::fps_30 : CastFrameRate::fps_60),
          "white: cancellation cannot overwrite the reentrant rectangle or preferences");
  }
  {
    ManualRecordingPort port;
    port.resolve_inline = true;
    bool checked{};
    RecordingSession session(port, [&](const RecordingSessionState& state) {
      if (checked || !state.resolved || state.resolved->format != low) return;
      checked = true;
      check(!state.cast_resolved && !session.start("", {}, {}, sink),
            "white: synchronous movie approval cannot start an old cast");
    }, {});
    check(session.open(), "white: open for synchronous approval");
    session.select(selection, {});
    session.set_preferences(low, static_cast<CastPreference>(99), CastFrameRate::fps_60);
    session.set_preferences(low, CastPreference::quality, static_cast<CastFrameRate>(99));
    check(checked && port.queries.size() == 4 && session.state().cast_resolved &&
              session.state().cast_resolved->cast_settings == RecordingCastSettings{
                  CastPreference::smooth, CastFrameRate::fps_30, low.hdr_reference_white},
          "white: invalid cast options cannot override valid options or suppress a shared update");
  }
}

void shared_white_is_validated_and_frozen(const RecordingSelection& selection) {
  for (const bool cast : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "white: open");
    RecordingFormat movie;
    movie.chroma_preference = RecordingChromaPreference::prefer_444;
    session.select(selection, movie);
    const auto update = [&](PqDiffuseWhite white) {
      movie.hdr_reference_white = white;
      session.set_format(movie);
    };
    const auto& state = session.state();
    const auto& query = cast ? state.cast_capability_query : state.capability_query;
    const auto target = cast ? 1u : 0u;
    port.allow(1 - target);
    update(static_cast<PqDiffuseWhite>(101));
    port.allow(target);
    check(!state.capability_query && !state.cast_capability_query && port.queries.size() == 2 &&
              state.capability_error && state.capability_error->code == ErrorCode::invalid_input &&
              state.cast_capability_error && state.cast_capability_error->code == ErrorCode::invalid_input &&
              !session.start("/tmp") && !session.start("", {}, {}, std::make_shared<TestCastSink>()),
          "white: invalid shared input retires both targets, even if the old reply arrives");
    update(PqDiffuseWhite::nits_100);
    update(PqDiffuseWhite::nits_203);
    update(PqDiffuseWhite::nits_100);
    update(PqDiffuseWhite::nits_100);
    for (auto index : {2u, 3u, 4u, 5u}) port.allow(index);
    check(!state.capability_query && !state.cast_capability_query &&
              !state.capability_error && !state.cast_capability_error && port.queries.size() == 8,
          "white: even an identical superseded query cannot authorize start");
    port.allow(6 + target);
    const auto current = port.queries[6 + target].first.id;
    check(query == current && (cast ? session.start("", {}, current, std::make_shared<TestCastSink>())
                                    : session.start("/tmp", {}, current)), "white: latest query starts");
    const auto request = port.requests.front();
    update(PqDiffuseWhite::nits_203);
    auto first = request.resolved;
    first.chroma = RecordingChroma::yuv420;  // Permitted movie fallback.
    port.handler(request.attempt, RecordingFirstFrame{first, {}, {}});
    check(state.phase == RecordingPhase::recording && state.resolved && port.queries.size() == 8 &&
              state.resolved->format.hdr_reference_white == PqDiffuseWhite::nits_100 &&
              (!cast || (state.resolved->cast_settings &&
                         state.resolved->cast_settings->hdr_reference_white == PqDiffuseWhite::nits_100)),
          "white: changing preferences during startup cannot alter the frozen first frame");
    if (!cast) {
      check(session.set_paused(true, {}), "white: request pause");
      port.handler(request.attempt, RecordingPauseApplied{port.pauses.back().sequence, true, {}, {}});
      check(state.paused, "white: paused");
    }
    update(PqDiffuseWhite::nits_100);
    update(PqDiffuseWhite::nits_203);
    if (!cast) {
      check(session.set_paused(false, {}), "white: request resume");
      port.handler(request.attempt, RecordingPauseApplied{port.pauses.back().sequence, false, {}, {}});
    }
    check(!state.paused && state.resolved->format == request.resolved.format &&
              state.resolved->cast_settings == request.resolved.cast_settings && port.queries.size() == 8,
          "white: running and resumed attempts keep their original snapshots");
    port.handler(request.attempt, RecordingCancelled{});
    port.handler(request.attempt, RecordingReleased{});
    check(state.phase == RecordingPhase::selecting && port.queries.size() == 10 &&
              port.queries[8].first.format.hdr_reference_white == PqDiffuseWhite::nits_203 &&
              port.queries[9].first.format.hdr_reference_white == PqDiffuseWhite::nits_203 &&
              port.queries[9].first.cast_settings->hdr_reference_white == PqDiffuseWhite::nits_203,
          "white: retry probes both targets with the updated value");
    port.allow(8 + target);
    check((cast ? session.start("", {}, {}, std::make_shared<TestCastSink>()) : session.start("/tmp")) &&
              port.requests.back().resolved.format.hdr_reference_white == PqDiffuseWhite::nits_203,
          "white: the retry freezes the new value");
  }
}

void scope_retirement_and_reentry(const RecordingSelection& selection) {
  const auto at = RecordingClock::now();
  ManualRecordingPort port;
  port.inline_release = false;
  RecordingSession session(port, {}, {});
  const auto route = session.interrupt_route();
  check(session.open(), "scope: open");
  session.select(selection, {});
  check(session.set_audio_enabled(system_source, true, at) &&
            session.set_audio_enabled(mic_source, true, at), "scope: open two independent sources");
  port.active(0, {}, 1, at, .8f);
  auto gate = port.commands[0].first.scope_gate;
  std::thread native([&] { check(route->interrupt(at) == gate->scope, "scope: native lock before start"); });
  native.join();
  port.active(1, {}, 1, at + 1ms, .7f);
  port.allow(0);
  check(!gate->open() && !session.state().resolved && session.state().sources[1].peak == 0.f &&
            !session.start("/tmp"), "scope: no late permission, level or capability after interruption");
  check(session.interrupt(gate->scope, RecordingStopReason::interrupted, at) &&
            port.closes == std::vector{gate->scope} && port.cancelled_queries.size() == 2 &&
            session.state().phase == RecordingPhase::idle && session.busy() && !session.open(),
        "scope: interruption without attempt cancels both queries and blocks until actual retirement");
  auto release = port.releases[0];
  release();
  check(!session.busy() && session.open(), "scope: released selection unlocks");
  const auto next = session.state().audio_scope;
  session.select(selection, {});
  release();
  port.active(1, {}, 2, at + 2ms, .7f);
  check(!session.interrupt(gate->scope, RecordingStopReason::interrupted, at) && session.busy() &&
            next != gate->scope && session.state().audio_scope == next && all_sources_off(session.state()),
        "scope: duplicate retirement, stale dismiss and old permission cannot affect another selection");
  check(session.set_audio_enabled(mic_source, true, at), "scope: wait for mic");
  unsigned ready{};
  session.finish_before_quit([&] { ++ready; }, at);
  session.finish_before_quit([&] { ++ready; }, at);
  check(!ready && session.busy() && !session.open() && port.releases.size() == 2,
        "scope: quit waits for actual device retirement");
  port.releases[1]();
  port.releases[1]();
  check(ready == 1 && !session.busy(), "scope: exit callback exactly once");

  for (const bool admit : {false, true}) {
    ManualRecordingPort inline_port;
    inline_port.accept_close = false;
    inline_port.admit = admit;
    RecordingSession reentrant(inline_port, {}, {});
    check(reentrant.open(), "scope: reentrant open");
    reentrant.select(selection, {});
    bool exited{};
    inline_port.on_source = [&] {
      reentrant.finish_before_quit([&] { exited = true; }, at);
      check(!exited && reentrant.busy(), "scope: wait for the synchronous admission result");
    };
    check(reentrant.set_audio_enabled(system_source, true, at) == admit && exited != admit &&
              reentrant.busy() == admit && inline_port.closes.size() == 1,
          "scope: failure without ownership unblocks, accepted command without retirement stays blocked");
  }

  ManualRecordingPort nested;
  nested.admit = false;
  nested.inline_release = false;
  RecordingSession reentrant(nested, {}, {});
  check(reentrant.open(), "scope: nested source open");
  reentrant.select(selection, {});
  nested.on_source = [&] {
    nested.admit = true;
    check(reentrant.set_audio_enabled(mic_source, true, at), "scope: second source admitted inline");
    nested.active(1);
  };
  check(!reentrant.set_audio_enabled(system_source, true, at) &&
            reentrant.state().sources[0].phase == RecordingSourcePhase::failed &&
            reentrant.state().sources[1].phase == RecordingSourcePhase::active,
        "scope: immediate failure cannot overwrite nested admission");
  reentrant.dismiss();
  check(reentrant.busy(), "scope: nested ownership blocks reopening");
  nested.releases.front()();
  check(!reentrant.busy(), "scope: nested admission released");
}

void retry_keeps_only_healthy_intent(const RecordingSelection& selection) {
  const auto at = RecordingClock::now();
  for (const bool failure : {false, true}) {
    ManualRecordingPort port;
    port.inline_release = false;
    RecordingSession session(port, {}, {});
    check(session.open(), "retry: open");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, at) &&
              session.set_audio_enabled(mic_source, true, at), "retry: choose both");
    const auto token = std::make_shared<RecordingSourceIdentity>();
    port.source(0, {}, 1, RecordingSourcePhase::active, at, .7f, {}, token);
    if (!failure) port.active(1, {}, 1, at, .5f);
    port.allow(0);
    check(session.start("/tmp"), "retry: start original");
    const auto request = port.requests.front();
    if (failure) {
      port.source(1, request.attempt, 1, RecordingSourcePhase::failed, at, 1.f, RecordingSourceError::disconnected);
      port.handler(request.attempt, RecordingFailure{{ErrorCode::capture_failed, "test", Retryability::same_input, {}}, {}});
    } else {
      check(session.stop(RecordingStopReason::user, at), "retry: explicit startup cancel");
      port.handler(request.attempt, RecordingCancelled{});
    }
    port.handler(request.attempt, RecordingReleased{});
    check(session.state().phase == RecordingPhase::saving && session.busy() && !session.open() &&
              port.releases.size() == 1 && port.closes.size() == 1,
          "retry: terminal plus release still waits for actual device cleanup");
    port.releases.front()();
    const auto& state = session.state();
    check(state.phase == RecordingPhase::selecting && state.selection == selection &&
              state.audio_scope != request.audio_scope && state.sources[0].retry_selected &&
              state.sources[1].retry_selected == !failure && !state.sources[0].desired &&
              state.sources[0].phase == RecordingSourcePhase::off && state.sources[0].peak == 0.f &&
              port.commands.size() == 2, "retry: only healthy choices retained without devices");
    port.active(0, request.attempt, 2, at + 1s, .8f);
    if (!failure) check(session.set_audio_enabled(mic_source, false, at), "retry: cancel retained mic");
    port.allow(2);
    check(port.commands.size() == 2 && session.start("/tmp") && port.commands.size() == 3 &&
              port.commands.back().first.retry && port.commands.back().first.identity == token &&
              port.commands.back().first.scope == state.audio_scope &&
              port.commands.back().first.source == system_source &&
              port.requests.back().resolved.audio == RecordingAudioSelection{true, false},
          "retry: explicit start rechecks only retained identity, never a new default mic");
    const auto second = port.requests.back();
    port.active(2, second.attempt);
    check(session.stop(RecordingStopReason::user, at), "retry: second cancel");
    port.releases.back()();
    port.handler(second.attempt, RecordingReleased{});
    check(session.state().phase == RecordingPhase::saving, "retry: scope and release cannot replace result");
    port.handler(second.attempt, RecordingCancelled{});
    auto other = selection;
    other.local_pixels.x += 2;
    session.select(other, {});
    check(!session.state().sources[0].retry_selected && port.commands.size() == 3,
          "retry: different selection clears the retained choice");
  }
}

void selection_change_during_retry_retires_the_scope(const RecordingSelection& selection) {
  for (const bool clear : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "retry selection: open");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, {}) &&
          session.set_audio_enabled(mic_source, true, {}), "retry selection: choose both");
    port.active(0);
    port.active(1);
    port.allow(0);
    check(session.start("/tmp"), "retry selection: original start");
    const auto attempt = port.requests.front().attempt;
    check(session.stop(RecordingStopReason::user, RecordingClock::now()), "retry selection: cancel");
    port.handler(attempt, RecordingCancelled{});
    port.handler(attempt, RecordingReleased{});
    check(session.state().sources[0].retry_selected && session.state().sources[1].retry_selected &&
          port.commands.size() == 2, "retry selection: both retained without reacquisition");
    port.allow(2);
    const auto scope = session.state().audio_scope;
    port.inline_release = false;
    port.on_source = [&] {
      auto next = selection;
      ++next.local_pixels.width;
      if (clear) session.select({}, {});
      else session.select(next, {});
    };
    check(!session.start("/tmp") && port.requests.size() == 1 && port.commands.size() == 3 &&
          port.commands.back().first.retry && port.commands.back().first.source == system_source &&
          !port.commands.back().first.scope_gate->open() && port.closes.size() == 2 &&
          port.closes.back() == scope && port.releases.size() == 1 &&
          session.state().phase == RecordingPhase::idle && !session.open(),
          "retry selection: inline change seals scope before mic or a new start");
    port.releases.front()();
    check(session.open(), "retry selection: wait for actual retirement");
    port.active(2);
    check(all_sources_off(session.state()) && port.commands.size() == 3,
          "retry selection: stale input cannot reopen audio");
  }
}

void retry_rechecks_native_health(const RecordingSelection& selection) {
  struct MicIdentity final : RecordingSourceIdentity {
    int endpoint{42};
  };
  enum class Case { queued_failure, during_release, before_retry, unidentified, other_lane,
                    changed_device, healthy, reused };
  const auto at = RecordingClock::now();
  for (const auto test : {Case::queued_failure, Case::during_release, Case::before_retry,
                          Case::unidentified, Case::other_lane, Case::changed_device, Case::healthy, Case::reused}) {
    ManualRecordingPort port;
    port.inline_release = false;
    RecordingSession session(port, {}, {});
    check(session.open(), "health: open");
    session.select(selection, {});
    check(session.set_audio_enabled(system_source, true, at) &&
              session.set_audio_enabled(mic_source, true, at), "health: select both");
    port.active(0);
    port.tokens[1] = std::make_shared<MicIdentity>();
    if (test == Case::unidentified) port.tokens[1].reset();
    if (test == Case::other_lane) port.tokens[1] = port.tokens[0];
    port.active(1);
    port.allow(0);
    check(session.start("/tmp"), "health: start original");
    const auto first = port.requests.back().attempt;
    const auto mic = port.tokens[1];
    const auto disconnect = [&] {
      std::thread native([mic] { mic->invalidate_retry(); });
      native.join();
      check(!mic->retry_valid(), "health: failure closes native retry before queued GUI delivery");
    };
    if (test == Case::queued_failure) disconnect();
    check(session.state().sources[1].phase == RecordingSourcePhase::active &&
              session.stop(RecordingStopReason::user, at), "health: GUI still sees the old active mic");
    port.handler(first, RecordingCancelled{});
    port.handler(first, RecordingReleased{});
    if (test == Case::during_release) disconnect();
    port.releases.front()();
    const bool retained = test != Case::queued_failure && test != Case::during_release &&
                          test != Case::unidentified && test != Case::other_lane;
    check(session.state().sources[0].retry_selected && session.state().sources[1].retry_selected == retained &&
              port.commands.size() == 2, "health: retirement drops a disconnected or unidentified mic only");
    if (test == Case::before_retry) disconnect();
    port.allow(2);
    const bool recheck = retained && test != Case::before_retry;
    check(session.start("/tmp") && port.commands.size() == (recheck ? 4u : 3u) &&
              port.commands[2].first.identity == port.tokens[0] &&
              port.requests.back().resolved.audio == RecordingAudioSelection{true, recheck},
          "health: explicit retry omits a mic invalidated after returning to selection");
    const auto second = port.requests.back().attempt;
    port.active(2, second);
    if (recheck) {
      const auto& command = port.commands[3].first;
      check(command.retry && command.identity == mic && command.identity->retry_valid() &&
                command.scope != port.commands[1].first.scope, "health: native port must recheck original mic");
      const int default_endpoint = test == Case::changed_device ? 43 : 42;
      const auto previous = std::dynamic_pointer_cast<const MicIdentity>(command.identity);
      check(bool(previous), "health: retained identity carries the original platform endpoint");
      if (default_endpoint != previous->endpoint) {
        port.tokens[3]->invalidate_retry();
        port.source(3, second, 1, RecordingSourcePhase::failed, at, 0.f, RecordingSourceError::disconnected);
        check(session.state().sources[1].error == RecordingSourceError::disconnected &&
                  !session.state().sources[1].desired && port.commands.size() == 4,
              "health: changed default cannot trigger fallback to another microphone");
      } else {
        port.tokens[3] = test == Case::reused ? mic : std::make_shared<MicIdentity>();
        port.active(3, second);
        if (test == Case::healthy) disconnect();
      }
    }
    port.source(1, first, 2, RecordingSourcePhase::failed, at, 0.f, RecordingSourceError::disconnected);
    check(session.state().sources[0].phase == RecordingSourcePhase::active &&
              session.state().sources[1].desired == (test == Case::healthy || test == Case::reused),
          "health: a late GUI failure cannot affect a different source or a new generation");
    check(session.stop(RecordingStopReason::user, at), "health: cancel retry");
    port.handler(second, RecordingCancelled{});
    port.handler(second, RecordingReleased{});
    port.releases.back()();
    check(session.state().sources[0].retry_selected &&
              session.state().sources[1].retry_selected == (test == Case::healthy) &&
              !session.state().sources[0].desired && !session.state().sources[1].desired,
          "health: only a fresh healthy identity can be retained on the next cancellation");
  }
}

void release_and_native_stop_close_before_late_events(const RecordingSelection& selection) {
  constexpr auto now = RecordingClock::time_point{} + 10s;
  for (const bool release_first : {true, false}) {
    ManualRecordingPort port;
    port.inline_release = false;
    RecordingSession session(port, {}, {});
    check(session.open(), "scope: open before early release");
    session.select(selection, {});
    port.allow(0);
    check(session.start("/tmp"), "scope: silent start before early release");
    const auto request = port.requests.front();
    port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, now});
    check(session.set_audio_enabled(system_source, true, now + 1s), "scope: activate after first frame");
    port.active(0, request.attempt, 1, now + 1s, .7f);
    if (release_first) {
      port.handler(request.attempt, RecordingReleased{});
      port.handler(request.attempt, RecordingReleased{});
      check(!request.scope_gate->open() && port.closes == std::vector{request.audio_scope} &&
                session.busy() && !session.open() && !session.set_audio_enabled(mic_source, true, now + 3s),
            "scope: early release closes admissions, but does not substitute for the result");
    } else {
      const auto route = session.interrupt_route();
      const auto scope = route->interrupt(now + 2s);
      check(session.stop(RecordingStopReason::user, now + 3s) && port.stops.size() == 1 &&
                port.stops.front().at == now + 2s, "scope: native cutoff wins even before queued GUI interrupt");
      session.interrupt(scope, RecordingStopReason::interrupted, now + 2s);
      check(port.stops.size() == 1, "scope: queued GUI event may not loosen or duplicate the cutoff");
    }
    port.active(0, request.attempt, 2, now + 4s, 1.f);
    check(session.state().sources[0].peak == 0.f, "scope: sealed attempt has no lingering or late level");
    port.releases.front()();
    check(session.busy() && !session.open(), "scope: early device retirement cannot unlock before result");
    if (!release_first) port.handler(request.attempt, RecordingReleased{});
    port.handler(request.attempt, RecordingReceipt{request.resolved, 2s, "sample.mp4", {}, {true, false}});
    check(!session.busy() && port.closes.size() == 1, "scope: one release and one result complete the attempt");
  }
}

void live_source_changes_keep_the_video_and_receipt(const RecordingSelection& selection) {
  constexpr auto now = RecordingClock::time_point{} + 10s;
  ManualRecordingPort port;
  std::vector<RecordingEvent> results;
  RecordingSession session(port, {}, [&](const RecordingEvent& event) { results.push_back(event); });
  check(session.open(), "dynamic: open");
  session.select(selection, {});
  port.allow(0);
  check(session.start("/tmp"), "dynamic: silent movie start");
  const auto request = port.requests.front();
  const auto attempt = request.attempt;
  port.handler(attempt, RecordingFirstFrame{request.resolved, {}, now});
  check(session.set_audio_enabled(mic_source, true, now + 1s) && port.commands[0].first.attempt == attempt &&
            session.set_audio_enabled(system_source, true, now + 2s), "dynamic: add both sources to the same attempt");
  port.source(0, attempt, 1, RecordingSourcePhase::opening, now + 1s);
  port.active(0, attempt, 2, now + 2s, .5f);
  port.active(1, attempt, 1, now + 2s, .25f);
  port.active(0, attempt, 2, now + 3s, 1.f);
  port.active(0, SessionId{attempt.value + 1}, 3, now + 3s, .9f);
  port.active(0, attempt, 4, now + 3s, std::numeric_limits<float>::quiet_NaN());
  check(session.state().sources[0].peak == .25f && session.state().sources[1].peak == .5f,
        "dynamic: duplicate, nonfinite and wrong-attempt levels cannot contaminate either lane");
  check(session.set_audio_enabled(mic_source, false, now + 3s) &&
            session.state().sources[1].phase == RecordingSourcePhase::off &&
            session.state().sources[0].peak == .25f && session.set_paused(true, now + 4s),
        "dynamic: immediate single-lane cutoff and pause");
  port.handler(attempt, RecordingPauseApplied{port.pauses.back().sequence, true, now + 4s, 4s});
  check(session.set_audio_enabled(mic_source, true, now + 5s) &&
            session.set_audio_enabled(system_source, false, now + 5s), "dynamic: swap sources during pause");
  port.active(3, attempt, 1, now + 5s, .8f);
  port.active(0, attempt, 19, now + 6s, .9f);
  check(session.state().sources[1].phase == RecordingSourcePhase::active &&
            session.state().sources[1].peak == 0.f && session.state().elapsed_at(now + 20s) == 4s,
        "dynamic: paused activation changes intent without samples or elapsed time");
  check(session.set_paused(false, now + 6s), "dynamic: resume");
  port.handler(attempt, RecordingPauseApplied{port.pauses.back().sequence, false, now + 7s, 4s});
  port.active(3, attempt, 2, now + 6s, .8f);
  check(session.state().sources[1].peak == 0.f, "dynamic: a paused sample cannot populate the resumed meter");
  port.active(3, attempt, 3, now + 8s, .4f);
  check(session.state().sources[1].peak == .4f, "dynamic: only current post-resume samples may move the meter");
  port.source(3, attempt, 4, RecordingSourcePhase::failed, now + 9s, 1.f, RecordingSourceError::disconnected);
  port.active(3, attempt, 5, now + 9s, 1.f);
  check(!session.state().sources[1].desired && session.state().sources[1].phase == RecordingSourcePhase::failed &&
            !session.state().sources[0].desired && session.state().elapsed_at(now + 10s) == 7s &&
            port.requests.size() == 1 && port.stops.empty() && port.queries.size() == 2,
        "dynamic: hardware loss cannot reopen a lane, stop video, reset time or trigger a new query");
  check(session.stop(RecordingStopReason::user, now + 10s), "dynamic: stop after both lanes closed");
  port.handler(attempt, RecordingReceipt{request.resolved, 7s, "sample.mp4", {}, {true, true}});
  port.handler(attempt, RecordingReleased{});
  check(results.size() == 1 && std::holds_alternative<RecordingReceipt>(results.front()) &&
            std::get<RecordingReceipt>(results.front()).used_audio == RecordingAudioSelection{true, true} &&
            !session.busy(), "dynamic: verified movie can retain two used sources despite silent start and end");
}

}  // namespace

int main() {
  ManualRecordingPort port;
  std::vector<RecordingEvent> outcomes;
  RecordingSession session(port, {}, [&outcomes](const auto& event) { outcomes.push_back(event); });
  const RecordingSelection selection{{DisplayId{2}, {}, 2., {1280, 800}}, 3, {18, 22, 640, 480}};
  release_and_native_stop_close_before_late_events(selection);
  live_source_changes_keep_the_video_and_receipt(selection);
  edge_resize_keeps_only_live_previews(selection);
  target_queries_are_independent(selection);
  shared_white_survives_inline_changes(selection);
  shared_white_is_validated_and_frozen(selection);
  scope_retirement_and_reentry(selection);
  retry_keeps_only_healthy_intent(selection);
  selection_change_during_retry_retires_the_scope(selection);
  retry_rechecks_native_health(selection);
  cancellation_during_start_notification_is_sent_after_registration(selection);
  stop_cutoff_is_routed_before_saving_notification(selection);
  quit_during_timeout_can_stop_a_recording_with_an_accepted_frame(selection);
  source_selection_and_deferred_start_share_a_snapshot(selection);
  source_callbacks_cannot_claim_another_command(selection);
  invalid_source_snapshots_and_unsupported_operations_fail(selection);
  frozen_rectangle_cannot_shrink_at_first_frame_or_receipt(selection);
  first_frame_deadline_boundaries_and_retry(selection);
  new_panel_resets_audio_before_notifying(selection);
  removing_microphone_retires_its_permission_request(selection);
  only_current_probes_can_report_errors(selection);
  source_observations_keep_the_original_owner_and_time(selection);
  diagnostic_facts_are_scoped_and_nonterminal(selection);
  pause_confirmations_and_levels_use_the_matching_boundary(selection);
  stop_wins_in_each_running_substate(selection);
  stop_command_carries_boundary_when_resume_ack_is_queued(selection);
  cutoff_confirmation_controls_the_delayed_hint(selection);
  protection_drains_before_release_in_both_result_orders(selection);
  RecordingFormat format;
  check(session.open() && !session.open(), "existing panel reserves selection");
  session.select(selection, format);
  format.range = RecordingRange::sdr;
  session.select(selection, format);
  port.allow(0);
  check(!session.start("/tmp"), "stale HDR query may not enable start");
  port.allow(2);
  port.allow(0);
  check(session.start("/tmp"), "latest SDR query enables start");
  auto request = port.requests.back();
  check(request.resolved.format.range == RecordingRange::sdr, "start freezes latest format");
  const auto now = RecordingClock::now();
  session.stop(RecordingStopReason::user, now);
  session.stop(RecordingStopReason::display_changed, now - 5ms);
  session.stop(RecordingStopReason::quit, now + 5ms);
  check(port.stops.size() == 2 && port.stops.back().at == now - 5ms, "earliest stop wins");
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, 10ms, now - 8ms});
  check(session.state().phase == RecordingPhase::saving && !session.state().first_frame,
        "late first-frame delivery cannot restart UI timer during stop");
  port.handler(request.attempt, RecordingReceipt{request.resolved, 3ms, "/tmp/a.mp4"});
  check(outcomes.size() == 1 && !session.open(), "publication does not imply release");
  port.handler(request.attempt, RecordingReleased{});
  check(session.open(), "publication and release allow new recording");
  session.select(selection, format);
  port.allow(4);
  check(session.start("/tmp"), "start a second attempt on the same rectangle");
  const auto second = port.requests.back().attempt;
  check(second != request.attempt, "restart generates a new attempt ID");
  port.handler(request.attempt, RecordingReleased{});
  session.stop(RecordingStopReason::startup_timeout, now + 10s);
  port.handler(second, RecordingReleased{});
  check(session.state().phase == RecordingPhase::starting, "release cannot imply an outcome");
  port.handler(second, RecordingCancelled{});
  check(session.state().phase == RecordingPhase::selecting && session.state().selection == selection,
        "cancel retains selection for another capability query");
  port.allow(6);
  check(session.start("/tmp"), "retry after zero-frame cancellation");
  const auto third = port.requests.back().attempt;
  bool quit = false;
  session.finish_before_quit([&quit] { quit = true; }, now + 20s);
  port.handler(third, RecordingCancelled{});
  check(!quit, "quit must wait for release");
  port.handler(third, RecordingReleased{});
  check(quit, "quit resumes after terminal event and release");
}

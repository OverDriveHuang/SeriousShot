#include "application/recording_session.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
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

class ManualRecordingPort final : public RecordingPort {
 public:
  void resolve(RecordingQuery query, ResolveCompletion complete) override {
    queries.push_back({std::move(query), std::move(complete)});
  }
  void cancel_resolve(OperationId id) override { cancelled_queries.push_back(id); }

  void start(RecordingRequest request, EventHandler events) override {
    requests.push_back(std::move(request));
    handler = std::move(events);
  }

  void stop_or_cancel(RecordingStop stop) override { stops.push_back(stop); }

  RecordingPortCapabilities capabilities() const override { return features; }

  bool request_audio_permission(RecordingAudioSource source, PermissionCompletion complete) override {
    permissions.push_back({source, std::move(complete)});
    return true;
  }

  bool set_paused(RecordingPauseCommand command) override {
    pauses.push_back(command);
    return true;
  }

  void allow(std::size_t index) {
    const auto query = queries.at(index).first;
    reply(index, {query.selection, query.format, RecordingChroma::yuv444, {}, query.audio});
  }

  void reply(std::size_t index, ResolvedRecording resolved) {
    const auto [query, complete] = queries.at(index);
    complete(query.id, Result<ResolvedRecording, Error>::success(std::move(resolved)));
  }

  RecordingPortCapabilities features{{true, true}, true, true};
  std::vector<std::pair<RecordingAudioSource, PermissionCompletion>> permissions;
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
  constexpr RecordingAudioSelection system{true, false};
  constexpr RecordingAudioSelection microphone{false, true};
  constexpr RecordingAudioSelection both{true, true};
  constexpr RecordingFormat hdr{};
  RecordingFormat sdr = hdr;
  sdr.range = RecordingRange::sdr;
  auto selection = original;
  selection.local_pixels.x += 80;

  for (const bool old_query_first : {false, true}) {
    ManualRecordingPort port;
    std::vector<RecordingEvent> outcomes;
    RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
    check(session.open(), "S01: open for source selection");
    session.select(original, hdr);
    check(port.queries.back().first.audio == silent, "S01: legacy selection defaults to silent");
    session.set_audio(system);
    port.allow(1);
    const auto old_query = session.state().capability_query;
    check(old_query && port.queries.back().first.audio == system, "S01: system snapshot");
    session.select(selection, sdr, both);
    if (old_query_first) {
      port.allow(1);
      check(!session.state().resolved, "S01: old reply cannot enable a pending selection");
    }
    port.allow(2);
    if (!old_query_first) port.allow(1);
    const auto current_query = session.state().capability_query;
    check(current_query && current_query != old_query && !session.start("/tmp", {}, old_query),
          "S01: old deferred start must be rejected");
    check(port.requests.empty() && port.permissions.empty(), "S01: no implicit permission or start");
    check(session.start("/tmp", now + 6s, old_query_first ? current_query : std::nullopt),
          "S01: either legal entry starts once");
    const auto request = port.requests.front();
    check(port.requests.size() == 1 && request.capability_query == current_query &&
              request.resolved.audio == both && request.resolved.selection == selection &&
              request.resolved.format == sdr, "S01: start freezes all fields");
    auto actual = request.resolved;
    actual.chroma = RecordingChroma::yuv420;
    actual.fallback = Error{ErrorCode::unsupported_encoding, "test", Retryability::never, {}};
    port.handler(request.attempt, RecordingFirstFrame{actual, 0ns, now});
    check(session.state().resolved->chroma == RecordingChroma::yuv420 &&
              session.state().resolved->audio == both && session.state().resolved->fallback,
          "S01: chroma alone can fall back");
    port.handler(request.attempt, RecordingReceipt{actual, 1s, "/tmp/unchanged.mp4"});
    port.handler(request.attempt, RecordingReleased{});
    check(outcomes.size() == 1 && std::get<RecordingReceipt>(outcomes.front()).resolved.audio == both,
          "S01: receipt carries the same sources");
  }

  ManualRecordingPort port;
  RecordingSession session(port, {}, {});
  check(session.open(), "S01: open before permission");
  session.select(selection, sdr, microphone);
  check(session.request_audio_permission(RecordingAudioSource::microphone) &&
            !session.request_audio_permission(RecordingAudioSource::microphone),
        "S01: explicit permission works while capability is pending and is issued once");
  port.allow(0);
  check(!session.start("/tmp", now + 6s), "S01: opening waits for permission without starting its clock");
  auto complete = port.permissions.front().second;
  complete({RecordingAudioSource::microphone, RecordingAudioStatus::permission_denied});
  check(session.state().audio == microphone && session.state().selection == selection &&
            session.state().capability_error && port.queries.size() == 1 && !session.start("/tmp"),
        "S01: refusal preserves source and selection");
  check(session.request_audio_permission(RecordingAudioSource::microphone),
        "S01: explicit authorization can be retried");
  complete = port.permissions.back().second;
  complete({RecordingAudioSource::microphone, RecordingAudioStatus::available});
  port.allow(1);
  check(session.start("/tmp", now + 13s), "S01: permission resolved after six seconds can still start");
  check(port.requests.front().first_frame_deadline == now + 13s &&
            port.requests.front().resolved.audio == microphone,
        "S01: first-frame deadline belongs to the actual start");
}

void invalid_source_snapshots_and_unsupported_operations_fail(const RecordingSelection& selection) {
  ManualRecordingPort port;
  port.features = {};
  RecordingSession session(port, {}, {});
  check(session.open(), "S01: open on a legacy backend");
  session.select(selection, {}, {true, true});
  check(session.state().capability_error && port.queries.empty() && !session.start("/tmp") &&
            !session.request_audio_permission(RecordingAudioSource::microphone) && port.permissions.empty(),
        "S01: unsupported sources are reported without a silent fallback or prompt");
  session.set_audio({});
  auto adjusted = selection;
  ++adjusted.local_pixels.x;
  --adjusted.local_pixels.width;
  port.reply(0, {adjusted, {}, RecordingChroma::yuv420, {}, {false, true}});
  check(!session.start("/tmp"), "S01: even the matching query ID cannot accept wrong source fields");
  session.set_format(RecordingFormat{RecordingRange::sdr});
  port.reply(1, {adjusted, {RecordingRange::sdr}, RecordingChroma::yuv420, {}});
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
  audio_session.select(selection, {}, {true, true});
  audio_port.allow(0);
  check(audio_session.start("/tmp"), "S01: start dual-source attempt for drift test");
  const auto audio_request = audio_port.requests.front();
  auto dropped = audio_request.resolved;
  dropped.audio.microphone = false;
  audio_port.handler(audio_request.attempt, RecordingFirstFrame{dropped, 0ns, {}});
  check(audio_session.state().phase == RecordingPhase::saving && !audio_session.state().first_frame &&
            audio_port.stops.size() == 1, "S01: re-resolve dropping a source must stop the attempt");
  audio_port.handler(audio_request.attempt, RecordingReceipt{dropped, 1s, "/tmp/source-drift.mp4"});
  audio_port.handler(audio_request.attempt, RecordingReleased{});
  check(outcomes.size() == 1 && std::holds_alternative<RecordingFailure>(outcomes.front()),
        "S01: a receipt missing a requested source cannot report success");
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
    session.select(unaligned, {});
    auto aligned = unaligned;
    ++aligned.local_pixels.x;
    --aligned.local_pixels.width;
    port.reply(0, {aligned, {}, RecordingChroma::yuv444, {}});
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
      session.select(selection, {}, {true, true});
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
                  session.state().audio == RecordingAudioSelection{true, true} &&
                  port.queries.back().first.format.range == initial_recording_range,
              "S02: cancellation and release preserve the original choices");
      }
    }
  }
}

void new_panel_resets_audio_before_notifying(const RecordingSelection& selection) {
  for (const auto audio : {RecordingAudioSelection{true, true}, {true, false}, {false, true}}) {
    ManualRecordingPort port;
    std::vector<RecordingAudioSelection> first;
    RecordingSession session(port, [&](const auto& state) {
      if (state.phase == RecordingPhase::selecting && !state.selection) first.push_back(state.audio);
    }, {});
    check(session.open(), "open a fresh selection");
    session.select(selection, {}, audio);
    check(!session.open() && session.state().audio == audio, "redundant open keeps current choices");
    port.allow(0);
    check(session.start("/tmp"), "start with selected audio");
    const auto request = port.requests.back();
    port.handler(request.attempt, RecordingReceipt{request.resolved, 1s, "saved.mp4"});
    port.handler(request.attempt, RecordingReleased{});
    check(session.open() && first.size() == 2 && first.back() == RecordingAudioSelection{},
          "new panel's very first notification is silent");
    session.select(selection, {});
    check(port.queries.back().first.audio == RecordingAudioSelection{}, "first query also starts silent");
    session.set_audio(audio);
    check(session.request_audio_permission(RecordingAudioSource::microphone), "queue permission");
    session.dismiss();
    check(session.open(), "open after dismiss");
    port.permissions.back().second({RecordingAudioSource::microphone, RecordingAudioStatus::available});
    check(session.state().audio == RecordingAudioSelection{} && !session.state().audio_permission,
          "a dismissed panel cannot restore sources or permission state");
  }
}

void removing_microphone_retires_its_permission_request(const RecordingSelection& selection) {
  constexpr auto mic = RecordingAudioSource::microphone;
  constexpr RecordingAudioSelection both{true, true};
  constexpr RecordingAudioSelection system{true, false};
  for (const bool via_select : {false, true}) {
    ManualRecordingPort port;
    RecordingSession session(port, {}, {});
    check(session.open(), "open before microphone permission cancellation");
    session.select(selection, {}, both);
    check(session.request_audio_permission(mic), "begin microphone permission request");
    const auto stale = port.permissions.front().second;
    if (via_select) session.select(selection, {}, system);
    else session.set_audio(system);
    check(!session.state().requesting_permission && !session.state().audio_permission &&
              port.queries.size() == 2 && port.queries.back().first.audio == system &&
              !session.start("/tmp"),
          "removing the microphone immediately checks the remaining source");
    port.allow(1);
    if (!via_select) {
      stale({mic, RecordingAudioStatus::permission_denied});
      check(!session.state().audio_permission && port.queries.size() == 2 && session.start("/tmp") &&
                port.requests.back().resolved.audio == system,
            "late refusal cannot invalidate a ready system-only recording");
      continue;
    }

    session.set_audio(both);
    check(session.request_audio_permission(mic), "a new request can use the same microphone");
    stale({mic, RecordingAudioStatus::available});
    check(session.state().requesting_permission == mic && !session.state().audio_permission &&
              port.queries.size() == 3 && !session.start("/tmp"),
          "a late grant cannot satisfy a newer request for the same source");
    port.permissions.back().second({mic, RecordingAudioStatus::available});
    check(port.queries.size() == 4 && !session.start("/tmp"), "the current grant still requires a fresh check");
    port.allow(3);
    check(session.start("/tmp") && port.requests.back().resolved.audio == both,
          "only the fresh check authorizes the dual-source recording");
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
  constexpr auto mic = RecordingAudioSource::microphone;
  {
    RecordingSession session(port, {}, {});
    session.set_diagnostics(&sink);
    check(session.open(), "open selection for audio probe");
    session.select(selection, {}, {false, true});
    session.set_audio({true, true});
    check(port.cancelled_queries == std::vector{port.queries[0].first.id},
          "changing the source unsubscribes the pending border request");
    fail(0, failure());
    check(sink.events.empty() && !session.state().capability_error, "ignore cancelled probe");
    fail(1, failure());
    fail(1, failure());
    check(sink.events.size() == 1 && sink.events.front().stage == "probe" &&
              sink.events.front().session_id == SessionId{} &&
              sink.events.front().operation_id == port.queries[1].first.id &&
              sink.events.front().safe_context.at("hresult") == "2147942405" &&
              !sink.events.front().safe_context.contains("detail"),
          "only the current resolve failure is recorded, once, outside an attempt");
    session.set_format({RecordingRange::sdr});
    check(session.request_audio_permission(mic) &&
              port.cancelled_queries.back() == port.queries[2].first.id, "permission cancels pending resolve");
    port.permissions.back().second({mic, RecordingAudioStatus::permission_denied, failure()});
    check(sink.events.size() == 2 && sink.events.back().stage == "probe" &&
              sink.events.back().operation_id != sink.events.front().operation_id &&
              port.queries.size() == 3 && session.state().capability_error,
          "short-circuited permission errors still have their own probe ID");
    check(session.request_audio_permission(mic), "retry permission probe");
    port.permissions.back().second({mic, RecordingAudioStatus::available});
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
    check(port.cancelled_queries.back() == port.queries.at(4).first.id, "clearing ROI cancels resolve");
    session.select(selection, {});
    session.dismiss();
    check(port.cancelled_queries.back() == port.queries.at(5).first.id, "dismiss cancels resolve");
    check(session.open(), "reopen panel after cancelled resolve");
    session.select(selection, {});
    fail(5, failure());
    port.allow(6);
    check(session.start("/tmp") && sink.events.size() == 3 && sink.events.back().stage == "start" &&
              sink.events.back().safe_context.at("seq") == "1" &&
              !sink.events.back().safe_context.contains("firstFaultSeq"), "no probe leaks into an attempt");
    const auto attempt = port.requests.front().attempt;
    port.handler(attempt, RecordingCancelled{});
    port.handler(attempt, RecordingReleased{});
  }
  check(port.cancelled_queries.size() == 5 && port.cancelled_queries.back() == port.queries.at(7).first.id,
        "teardown cancels the pending retry");
  fail(7, failure());
  check(sink.events.size() == 4 && sink.events.back().stage == "result",
        "callback after teardown cannot write to the sink");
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
  session.select(selection, {}, {true, false});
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
  port.handler(id, RecordingDiagnostic{fault, system, "pcm_copy"});
  port.handler(id, RecordingAudioLevel{system, RecordingAudioStatus::unavailable, 1.f, now});
  check(sink.events.size() == 2 && session.state().audio_levels[0]->peak == 0 &&
            session.state().phase == RecordingPhase::recording && port.stops.empty(),
        "old or unselected events ignored, failed logging and audio fault cannot stop");
  port.handler(id, RecordingDiagnostic{RecordingDiagnostic::Kind::recovered, system, "source_resumed"});
  check(sink.events.back().safe_context.at("dropped") == "1", "log write failure is accounted for");
  check(session.stop(RecordingStopReason::user, now + 2s), "explicit user stop");
  port.handler(id, RecordingDiagnostic{RecordingDiagnostic::Kind::cleanup, system, "stream_stop"});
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
  constexpr auto available = RecordingAudioStatus::available;
  ManualRecordingPort port;
  std::vector<RecordingEvent> outcomes;
  RecordingSession session(port, {}, [&](const RecordingEvent& event) { outcomes.push_back(event); });
  check(session.open(), "S03: open for pause testing");
  session.select(selection, {}, {true, false});
  port.allow(0);
  check(session.start("/tmp"), "S03: start with one audio source");
  const auto request = port.requests.front();
  check(session.hold_protection(request.attempt, generation), "S03: record the protection generation");
  port.handler(request.attempt, RecordingProtectionReady{generation});
  port.handler(request.attempt, RecordingFirstFrame{request.resolved, 9s, t0 + 1s, t0});
  check(session.state().elapsed_at(t0 + 2s) == 2s, "S03: time interpolates from mapped media T0");
  port.handler(request.attempt, RecordingAudioLevel{system, available, .5f, t0 + 4s});
  port.handler(request.attempt, RecordingAudioLevel{system, available, .25f, t0 + 3s});
  port.handler(request.attempt, RecordingAudioLevel{RecordingAudioSource::microphone, available, .75f, t0 + 4s});
  check(outcomes.empty() && session.state().audio_levels[0]->peak == .5f &&
            !session.state().audio_levels[1], "S03: ordered selected-source levels remain nonterminal");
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
  port.handler(request.attempt, RecordingAudioLevel{system, available, .25f, t0 + 6s});
  check(session.state().paused && !session.state().pending_pause && !session.open() &&
            session.state().elapsed_at(t0 + 7s) == 5s + 1ns &&
            session.state().audio_levels[0]->peak == .5f,
        "S03: matching pause freezes length, meter and ownership");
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
  port.handler(request.attempt, RecordingAudioLevel{system, available, .35f, t0 + 7s});
  check(!session.state().paused && !session.state().pending_pause &&
            session.state().elapsed_at(t0 + 9s) == 6s + 1ns &&
            session.state().audio_levels[0]->peak == .5f,
        "S03: resumes at the confirmed boundary even when no exclusion generation is available");
  port.handler(request.attempt, RecordingAudioLevel{system, available, 0.f, t0 + 8s});
  check(session.state().audio_levels[0]->peak == 0.f, "S03: real silence is a valid level");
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
    session.select(selection, {}, {true, false});
    port.allow(0);
    check(session.start("/tmp"), "S03: start for each stop substate");
    const auto request = port.requests.front();
    port.handler(request.attempt, RecordingFirstFrame{request.resolved, {}, t0});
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
    port.handler(request.attempt, RecordingAudioLevel{RecordingAudioSource::system,
        RecordingAudioStatus::available, .5f, t0 + 3s});
    check(session.state().phase == RecordingPhase::saving && !session.state().pending_pause &&
              !session.state().audio_levels[0] && !session.open() && !quit,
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
    session.select(selection, {}, {false, true});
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

}  // namespace

int main() {
  ManualRecordingPort port;
  std::vector<RecordingEvent> outcomes;
  RecordingSession session(port, {}, [&outcomes](const auto& event) { outcomes.push_back(event); });
  const RecordingSelection selection{{DisplayId{2}, {}, 2., {1280, 800}}, 3, {18, 22, 640, 480}};
  cancellation_during_start_notification_is_sent_after_registration(selection);
  stop_cutoff_is_routed_before_saving_notification(selection);
  quit_during_timeout_can_stop_a_recording_with_an_accepted_frame(selection);
  source_selection_and_deferred_start_share_a_snapshot(selection);
  invalid_source_snapshots_and_unsupported_operations_fail(selection);
  frozen_rectangle_cannot_shrink_at_first_frame_or_receipt(selection);
  first_frame_deadline_boundaries_and_retry(selection);
  new_panel_resets_audio_before_notifying(selection);
  removing_microphone_retires_its_permission_request(selection);
  only_current_probes_can_report_errors(selection);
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
  port.allow(1);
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
  port.allow(2);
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
  port.allow(3);
  check(session.start("/tmp"), "retry after zero-frame cancellation");
  const auto third = port.requests.back().attempt;
  bool quit = false;
  session.finish_before_quit([&quit] { quit = true; }, now + 20s);
  port.handler(third, RecordingCancelled{});
  check(!quit, "quit must wait for release");
  port.handler(third, RecordingReleased{});
  check(quit, "quit resumes after terminal event and release");
}

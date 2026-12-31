#pragma once

#include "ports/diagnostics_port.hpp"
#include "ports/recording_port.hpp"

#include <charconv>

namespace hdrshot {

namespace recording_source_log {
inline constexpr const char* stages[]{
    "command", "permission", "default_input", "device_alive", "identity", "bind", "hardware_format",
    "client_format", "listener", "callback", "initialize", "start", "health", "active", "first_packet",
    "running", "stopped"};
inline constexpr const char* apis[]{"", "AVCaptureDevice", "CoreAudio", "AudioUnit", "AudioUnitRender"};
inline constexpr const char* reasons[]{"", "audio_source_unsupported", "audio_source_permission",
    "audio_source_disconnected", "audio_source_unavailable", "audio_source_interrupted"};
static_assert(std::size(stages) == static_cast<std::size_t>(RecordingSourceStage::stopped) + 1);
static_assert(std::size(apis) == static_cast<std::size_t>(RecordingSourceApi::audio_render) + 1);
static_assert(std::size(reasons) == static_cast<std::size_t>(RecordingSourceError::interrupted) + 1);
}  // namespace recording_source_log

// Owned by the GUI session. The recording worker never touches the sink.
// Sequence numbers describe delivery order, observedNs the native event time.
class RecordingDiagnostics {
 public:
  void attach(DiagnosticsPort* port) {
    const bool enabled = port && port->detailed_logging();
    if (port_ == port && enabled_ == enabled) return;
    port_ = port;
    enabled_ = enabled;
    since_ = RecordingClock::now();
    first_fault_ = dropped_ = probe_dropped_ = 0;
    update_interval();
  }

  // Capability checks have no recording attempt. Never advance an attempt's
  // sequence or attribute a failed permission check to the next recording.
  void probe(OperationId operation, RecordingClock::time_point started, const Error& error) noexcept {
    if (!enabled_) return;
    try {
      if (!port_->detailed_logging()) return;
      const auto now = RecordingClock::now();
      auto observed = now;
      if (const auto it = error.safe_context.find("observedTicks"); it != error.safe_context.end()) {
        const auto& text = it->second;
        RecordingClock::duration::rep ticks{};
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, ticks);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return;
        observed = RecordingClock::time_point{RecordingClock::duration{ticks}};
        if (observed < started || observed < since_ || observed > now) return;
      } else if (started < since_) {
        return;  // Unknown occurrence time across a logging boundary.
      }
      DiagnosticEvent event{};
      event.detail_only = true;
      event.operation_id = operation;
      event.subsystem = "recording";
      event.stage = "probe";
      event.outcome = "failure";
      add_error(event, error);
      auto& fields = event.safe_context;
      fields["phase"] = "probe";
      if (const auto it = error.safe_context.find("probeReason"); it != error.safe_context.end())
        fields["reason"] = it->second;
      fields["seq"] = "1";
      fields["observedNs"] = std::to_string(
          std::chrono::duration_cast<std::chrono::nanoseconds>(observed - started).count());
      if (started < since_) fields["incomplete"] = "1";
      if (probe_dropped_) fields["dropped"] = std::to_string(probe_dropped_);
      if (!port_->record(event)) ++probe_dropped_;
    } catch (...) {
      ++probe_dropped_;
    }
  }

  void begin(RecordingRequest& request) {
    if (port_) {
      interval_ = std::make_shared<std::atomic<RecordingClock::duration::rep>>();
      update_interval();
      request.diagnostic_since = interval_;
    }
    attempt_ = request.attempt;
    operation_ = request.capability_query;
    start_ = RecordingClock::now();
    seq_ = first_fault_ = dropped_ = 0;
    write("start", "requested", start_);
  }

  void source(OperationId operation, RecordingClock::time_point started, const RecordingSourceFact& fact) noexcept {
    using namespace recording_source_log;
    const auto phase = static_cast<std::size_t>(fact.detail.stage);
    const auto api = static_cast<std::size_t>(fact.detail.api);
    const auto error = static_cast<std::size_t>(fact.error);
    if (!enabled_ || fact.at < since_ || fact.at < started || fact.at > RecordingClock::now() ||
        (fact.attempt && (fact.attempt != attempt_ || fact.at < start_)) ||
        phase >= std::size(stages) || api >= std::size(apis) || error >= std::size(reasons)) return;
    const bool first = fact.detail.stage == RecordingSourceStage::first_packet;
    if (!error && !first && fact.detail.stage != RecordingSourceStage::active) return;
    const SourceObservation observation{operation, started, fact};
    // A synchronous refusal never owned a native instance. It must not
    // establish a recording's first media fault or imply attempted capture.
    const bool fault = fact.attempt && fact.instance && error;
    const auto outcome = error ? (fault ? "observed" : "failure") : (first ? "first_packet" : "active");
    write(fault ? "fault" : "source", outcome,
          fact.at, nullptr, nullptr, nullptr, {}, {}, &observation);
  }

  void observe(const RecordingDiagnostic& fact) {
    using Kind = RecordingDiagnostic::Kind;
    if (fact.at < since_) return;
    switch (fact.kind) {
      case Kind::fault: write("fault", "observed", fact.at, &fact); break;
      case Kind::recovered: write("recovered", "available", fact.at, &fact); break;
      case Kind::gap: write("gap", "submitted", fact.at, &fact); break;
      case Kind::cleanup: write("cleanup", "failure", fact.at, &fact); break;
      case Kind::summary: write("summary", "observed", fact.at, &fact); break;
      case Kind::fatal:
        write(fact.cutoff ? "backend_stop" : "backend_failure", "failure", fact.at, &fact);
        break;
      case Kind::backend_finish:
      case Kind::effective_cutoff:
        if (fact.stop && fact.stop->attempt == attempt_)
          write(fact.kind == Kind::backend_finish ? "backend_finish" : "effective_cutoff",
                trigger(fact.stop->reason), fact.at, nullptr, nullptr, &*fact.stop, fact.duration, fact.cutoff);
        break;
    }
  }

  void stop(const RecordingStop& stop, bool installed = false) {
    if (start_ < since_ && stop.at < since_) return;
    write(installed ? "cutoff_installed" : (stop.version ? "stop" : "provisional"),
          trigger(stop.reason), RecordingClock::now(), nullptr, nullptr, &stop);
  }

  void interrupted(const RecordingInterrupted& event) {
    if (!event.interruption || event.observed_at < since_) return;
    const RecordingDiagnostic fact{.source = event.interruption->source, .at = event.observed_at, .cutoff = event.at};
    write("interruption", "observed", fact.at, &fact, &event.interruption->error);
  }

  void finish(const RecordingEvent& event) {
    const auto now = RecordingClock::now();
    // A terminal event may repeat a fault from a previous logging interval
    // without its observation timestamp. Keep outcome and duration only in
    // that case. Current-interval faults have their own timestamped events.
    const bool complete = start_ >= since_;
    if (const auto* receipt = std::get_if<RecordingReceipt>(&event)) {
      const auto& cause = receipt->interruption;
      const RecordingDiagnostic fact{.source = cause ? cause->source : std::nullopt};
      write("result", cause ? "partial" : "saved", now, complete ? &fact : nullptr,
            complete && cause ? &cause->error : nullptr, nullptr, receipt->duration);
    } else if (const auto* failure = std::get_if<RecordingFailure>(&event)) {
      const auto& ctx = failure->error.safe_context;
      const bool publish = ctx.contains("operation") && ctx.at("operation") == "publish";
      const auto* outcome = !failure->recovery_path || failure->recovery_path->empty() ? "failed" :
          (publish && failure->verified_duration ? "publish_failed_retained" : "recovery_path");
      write("result", outcome, now, nullptr, complete ? &failure->error : nullptr, nullptr,
            failure->verified_duration);
    } else {
      write("result", "cancelled", now);
    }
  }

 private:
  struct SourceObservation {
    OperationId operation;
    RecordingClock::time_point started;
    const RecordingSourceFact& fact;
  };

  static void add_source(DiagnosticEvent& event, const SourceObservation& observation) {
    using namespace recording_source_log;
    const auto& [operation, started, fact] = observation;
    const auto& detail = fact.detail;
    auto& fields = event.safe_context;
    fields["source"] = fact.source == RecordingAudioSource::system ? "system" : "microphone";
    fields["scope"] = std::to_string(fact.scope);
    fields["sourceOperation"] = std::to_string(operation.value);
    fields["sourceGeneration"] = std::to_string(fact.generation);
    if (fact.instance) fields["sourceInstance"] = std::to_string(fact.instance);
    fields["sourceSeq"] = std::to_string(fact.sequence);
    fields["sourceNs"] = std::to_string(
        std::chrono::duration_cast<std::chrono::nanoseconds>(fact.at - started).count());
    fields["phase"] = stages[static_cast<std::size_t>(detail.stage)];
    if (detail.api != RecordingSourceApi::none) fields["api"] = apis[static_cast<std::size_t>(detail.api)];
    if (fact.error != RecordingSourceError::none) {
      event.error_code = to_string(fact.error == RecordingSourceError::permission_denied
          ? ErrorCode::permission_denied : ErrorCode::capture_failed);
      fields["reason"] = reasons[static_cast<std::size_t>(fact.error)];
    }
    if (detail.os_status) {
      fields["nativeDomain"] = "OSStatus";
      fields["nativeCode"] = std::to_string(*detail.os_status);
    }
    if (detail.device_match) fields["deviceMatch"] = *detail.device_match ? "1" : "0";
    if (detail.aggregate) fields["aggregate"] = *detail.aggregate ? "1" : "0";
    if (detail.format_valid) fields["formatValid"] = *detail.format_valid ? "1" : "0";
    if (detail.authorized) fields["authorized"] = *detail.authorized ? "1" : "0";
    if (detail.exception) fields["exception"] = "1";
  }

  static const char* trigger(RecordingStopReason reason) {
    switch (reason) {
      case RecordingStopReason::user: return "user";
      case RecordingStopReason::startup_timeout: return "startup_timeout";
      case RecordingStopReason::display_changed: return "display_changed";
      case RecordingStopReason::interrupted: return "interrupted";
      case RecordingStopReason::quit: return "quit";
    }
    return "unknown";
  }

  static void add_error(DiagnosticEvent& event, const Error& error) {
    event.error_code = to_string(error.code);
    event.error_origin = error.origin;
    auto& fields = event.safe_context;
    const auto& context = error.safe_context;
    for (const auto* key : {"reason", "source", "api", "nativeCode", "nativeDomain", "hresult"}) {
      if (const auto it = context.find(key); it != context.end()) fields.try_emplace(key, it->second);
    }
    if (context.contains("operation") && context.at("operation") == "publish") {
      fields["phase"] = "publish";
      fields["operation"] = "publish";
    }
    if (const auto it = context.find("native_error"); it != context.end()) fields["nativeCode"] = it->second;
  }

  void update_interval() {
    if (interval_) interval_->store((enabled_ ? since_ : RecordingClock::time_point::max()).time_since_epoch().count());
  }

  std::string relative(RecordingClock::time_point time) const {
    return std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(time - start_).count());
  }

  void write(const char* stage, const char* outcome, RecordingClock::time_point at,
             const RecordingDiagnostic* fact = nullptr, const Error* error = nullptr,
             const RecordingStop* stop = nullptr,
             std::optional<std::chrono::nanoseconds> duration = {},
             std::optional<RecordingClock::time_point> cutoff = {},
             const SourceObservation* source = nullptr) noexcept {
    if (!enabled_) return;
    const bool preview = source && !source->fact.attempt;
    auto& dropped = preview ? probe_dropped_ : dropped_;
    try {
      if (!port_->detailed_logging()) return;
      DiagnosticEvent event{};
      event.detail_only = true;
      event.session_id = preview ? SessionId{} : attempt_;
      event.operation_id = preview ? source->operation : operation_;
      event.subsystem = "recording";
      event.stage = stage;
      event.outcome = outcome;
      auto& fields = event.safe_context;
      if (source) add_source(event, *source);
      fields["seq"] = std::to_string(preview ? source->fact.sequence : ++seq_);
      fields["observedNs"] = preview ? fields.at("sourceNs") : relative(at);
      if ((preview ? source->started : start_) < since_) fields["incomplete"] = "1";
      // Interleaving the two ingress FIFOs can deliver the earliest fault
      // second. A tie keeps the lower sequence, the final result is authoritative.
      if (!preview && (!first_fault_ || at < first_fault_at_) &&
          (event.stage == "fault" || event.stage == "cleanup" ||
           (fact && fact->kind == RecordingDiagnostic::Kind::fatal) || error)) {
        first_fault_at_ = at;
        first_fault_ = seq_;
      }
      if (!preview && first_fault_) fields["firstFaultSeq"] = std::to_string(first_fault_);
      if (dropped) fields["dropped"] = std::to_string(dropped);
      if (fact) {
        if (fact->cutoff) fields["cutoffNs"] = relative(*fact->cutoff);
        if (fact->error_code) event.error_code = to_string(*fact->error_code);
        if (fact->source) fields["source"] = *fact->source == RecordingAudioSource::system
            ? "system" : "microphone";
        if (!fact->reason.empty()) fields["reason"] = fact->reason;
        if (!fact->phase.empty()) fields["phase"] = fact->phase;
        if (!fact->api.empty()) fields["api"] = fact->api;
        if (fact->reason == "audio_render" && fact->source == RecordingAudioSource::microphone) {
          fields["api"] = "AudioUnitRender";
          if (fact->native_code) fields["nativeDomain"] = "OSStatus";
        }
        event.error_origin = fact->origin;
        const auto add = [&](const char* key, auto value) {
          if (value) fields[key] = std::to_string(*value);
        };
        add("observed", fact->observed);
        add("expected", fact->expected);
        add("limit", fact->limit);
        add("nativeCode", fact->native_code);
        add("firstFrame", fact->first_frame);
        add("endFrame", fact->end_frame);
        add("count", fact->count);
        add("hresult", fact->hresult);
        add("generation", fact->generation);
        add("sourceGeneration", fact->source_generation);
        add("flags", fact->flags);
        add("prevPosition", fact->prev_position);
        add("position", fact->position);
        add("prevFrames", fact->prev_frames);
        add("frames", fact->frames);
        add("rateHz", fact->rate_hz);
        add("captureCapacityFrames", fact->capture_capacity_frames);
        add("renderCapacityFrames", fact->render_capacity_frames);
        add("queuedPackets", fact->queued_packets);
        add("maxPackets", fact->max_packets);
        add("queuedFrames", fact->queued_frames);
        add("maxFrames", fact->max_frames);
        add("qpcDeltaNs", fact->qpc_delta_ns);
        add("pollTargetNs", fact->poll_target_ns);
        add("pollIntervalNs", fact->poll_interval_ns);
      }
      if (error) add_error(event, *error);
      if (stop) {
        fields["version"] = std::to_string(stop->version);
        fields["cutoffNs"] = relative(cutoff.value_or(stop->at));
        if (stop->confirmed_pause) fields["pauseNs"] = relative(stop->confirmed_pause->at);
      }
      if (duration) fields["durationNs"] = std::to_string(duration->count());
      if (!port_->record(event)) ++dropped;
    } catch (...) {
      ++dropped;  // I/O failures must not change the recording outcome.
    }
  }

  DiagnosticsPort* port_{};
  std::shared_ptr<std::atomic<RecordingClock::duration::rep>> interval_;
  bool enabled_{};
  SessionId attempt_{};
  OperationId operation_{};
  RecordingClock::time_point since_{}, start_{}, first_fault_at_{};
  std::uint64_t seq_{}, first_fault_{}, dropped_{}, probe_dropped_{};
};

}  // namespace hdrshot

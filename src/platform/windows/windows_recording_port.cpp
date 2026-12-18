#include "platform/windows/windows_recording_port.hpp"

#include "platform/qt/qt_recording_file.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_recording_recovery.hpp"
#include "platform/windows/windows_recording_trace.hpp"
#include "platform/windows/windows_recording_candidate.hpp"
#include "platform/windows/windows_recording_video.hpp"
#include "platform/windows/windows_recording_window.hpp"

#include <QObject>
#include <QThreadPool>
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <roapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <charconv>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace hdrshot {
namespace {

using namespace std::chrono_literals;
using namespace windows_recording;
using recording_media::Source;
using recording_media::Time;
using Point = RecordingClock::time_point;
using Resolution = Result<ResolvedRecording, Error>;

Time ticks(Point time) {
  return std::chrono::duration_cast<Time>(time.time_since_epoch());
}

Error failure(std::string reason, std::string detail = {}, ErrorCode code = ErrorCode::capture_failed) {
  Error error{code, "WindowsRecordingPort", Retryability::after_recreate, {{"reason", std::move(reason)}}};
  if (!detail.empty()) error.safe_context.emplace("detail", std::move(detail));
  return error;
}

RecordingInterruption input_failure(const AudioInterruption& problem) {
  const bool microphone = problem.source == Source::microphone;
  const bool denied = problem.state == recording_media::SourceState::unauthorized;
  return {microphone ? RecordingAudioSource::microphone : RecordingAudioSource::system,
          failure(microphone ? (denied ? "microphone_permission_denied" : "microphone_input")
                             : "system_audio_input", problem.detail,
                  denied ? ErrorCode::permission_denied : ErrorCode::capture_failed)};
}

// All recording workers (including the AAC writer) start inside MediaRuntime.
// Check both delay-loaded DLLs before the first MF call. Keep successful loads
// for the process lifetime, even if a probe finishes while another worker starts.
void require_media_foundation() {
  static const auto platform = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static const auto read_write = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static const bool available = platform && read_write &&
      GetProcAddress(platform, "MFStartup") && GetProcAddress(platform, "MFShutdown") &&
      GetProcAddress(platform, "MFCreateAttributes") && GetProcAddress(platform, "MFCreateMediaType") &&
      GetProcAddress(platform, "MFCreateSample") && GetProcAddress(platform, "MFCreateMemoryBuffer") &&
      GetProcAddress(read_write, "MFCreateSourceReaderFromURL") &&
      GetProcAddress(read_write, "MFCreateSinkWriterFromURL");
  if (!available) throw std::runtime_error("Windows Media Foundation unavailable");
}

class MediaRuntime {
 public:
  MediaRuntime() {
    require_media_foundation();
    const auto apartment = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(apartment)) throw std::runtime_error("RoInitialize: " + std::to_string(apartment));
    const auto startup = MFStartup(MF_VERSION);
    if (FAILED(startup)) {
      RoUninitialize();
      throw std::runtime_error("MFStartup: " + std::to_string(startup));
    }
  }
  ~MediaRuntime() {
    MFShutdown();
    RoUninitialize();
  }
  MediaRuntime(const MediaRuntime&) = delete;
  MediaRuntime& operator=(const MediaRuntime&) = delete;
};

// Open the completed container independently of the muxer. Request the native
// compressed samples so verification does not depend on a system HEVC decoder.
std::optional<Error> verify_movie(const QString& file, const ResolvedRecording& actual,
                                  std::span<const recording_media::Track> audio, Time duration) {
  using Microsoft::WRL::ComPtr;
  // Verification can fail even if the native calls succeeded. Preserve an
  // HRESULT only for a failing API, never for an application-level mismatch.
  const auto invalid = [](std::string detail, HRESULT hr = S_OK, const char* api = "",
                          std::source_location origin = std::source_location::current()) {
    const auto observed = RecordingClock::now();
    auto error = failure("recording_verify", std::move(detail), ErrorCode::path_not_writable);
    error.safe_context["observedTicks"] = std::to_string(observed.time_since_epoch().count());
    error.origin = origin;
    if (FAILED(hr)) {
      error.safe_context["api"] = api;
      error.safe_context["hresult"] = std::to_string(static_cast<std::uint32_t>(hr));
    }
    return error;
  };
  ComPtr<IMFSourceReader> reader;
  auto hr = MFCreateSourceReaderFromURL(file.toStdWString().c_str(), nullptr, &reader);
  if (FAILED(hr)) return invalid("open", hr, "MFCreateSourceReaderFromURL");
  PROPVARIANT length{};
  hr = reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &length);
  const auto reported = length.vt == VT_UI8 ? length.uhVal.QuadPart : 0;
  PropVariantClear(&length);
  if (FAILED(hr) || !reported || std::abs(static_cast<LONGLONG>(reported) - duration.count() / 100) > 10000)
    return invalid("duration", hr, "IMFSourceReader.GetPresentationAttribute");
  const auto& area = actual.selection.local_pixels;
  // MF enumerates alternate tracks in its own order. Enable them all before
  // reading any packet or the reader can skip a not-yet-selected stream.
  hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), TRUE);
  if (FAILED(hr)) return invalid("stream selection", hr, "IMFSourceReader.SetStreamSelection");
  std::vector<unsigned> expected_channels;
  for (const auto& track : audio) expected_channels.push_back(track.channels);
  bool found_video = false;
  for (DWORD index = 0; index <= audio.size(); ++index) {
    ComPtr<IMFMediaType> type;
    hr = reader->GetNativeMediaType(index, 0, &type);
    if (FAILED(hr)) return invalid("missing stream", hr, "IMFSourceReader.GetNativeMediaType");
    GUID subtype{};
    hr = type->GetGUID(MF_MT_SUBTYPE, &subtype);
    if (FAILED(hr)) return invalid("codec", hr, "IMFAttributes.GetGUID");
    if (subtype == MFVideoFormat_HEVC && !found_video) {
      found_video = true;
      UINT32 width{}, height{};
      hr = MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);
      if (FAILED(hr)) return invalid("frame size", hr, "MFGetAttributeSize");
      // HEVC surfaces may include alignment padding, e.g. 416x256 for a
      // 400x240 recording. The minimum display aperture is the visible ROI.
      MFVideoArea aperture{};
      UINT32 size{};
      hr = type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&aperture),
                         sizeof(aperture), &size);
      if (SUCCEEDED(hr)) {
        if (size != sizeof(aperture) || aperture.OffsetX.value || aperture.OffsetY.value ||
            aperture.OffsetX.fract || aperture.OffsetY.fract ||
            aperture.Area.cx != area.width || aperture.Area.cy != area.height ||
            width < static_cast<UINT>(area.width) || height < static_cast<UINT>(area.height))
          return invalid("visible frame size");
      } else if (hr != MF_E_ATTRIBUTENOTFOUND) {
        return invalid("display aperture", hr, "IMFAttributes.GetBlob");
      } else if (width != static_cast<UINT>(area.width) || height != static_cast<UINT>(area.height)) {
        return invalid("frame size");
      }
    } else {
      if (subtype != MFAudioFormat_AAC) return invalid("audio format");
      UINT32 channels{}, rate{};
      hr = type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
      if (FAILED(hr)) return invalid("channel count", hr, "IMFAttributes.GetUINT32");
      hr = type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
      if (FAILED(hr)) return invalid("sample rate", hr, "IMFAttributes.GetUINT32");
      const auto match = std::ranges::find(expected_channels, channels);
      if (match == expected_channels.end() || rate != audio_sample_rate) return invalid("audio format");
      expected_channels.erase(match);
    }
    ComPtr<IMFSample> sample;
    DWORD flags{}, bytes{};
    hr = reader->ReadSample(index, 0, nullptr, &flags, nullptr, &sample);
    if (FAILED(hr)) return invalid("read sample", hr, "IMFSourceReader.ReadSample");
    if (!sample) return invalid("empty stream");
    hr = sample->GetTotalLength(&bytes);
    if (FAILED(hr)) return invalid("sample length", hr, "IMFSample.GetTotalLength");
    if (!bytes) return invalid("empty stream");
  }
  ComPtr<IMFMediaType> extra;
  hr = reader->GetNativeMediaType(static_cast<DWORD>(audio.size() + 1), 0, &extra);
  if (FAILED(hr) && hr != MF_E_INVALIDSTREAMNUMBER)
    return invalid("stream count", hr, "IMFSourceReader.GetNativeMediaType");
  if (hr != MF_E_INVALIDSTREAMNUMBER || !found_video || !expected_channels.empty())
    return invalid("stream count");
  return {};
}

// Commands can arrive while the worker is in WGC, the encoder, or a file write.
// The provisional timeout is independent of a user's authoritative stop.
struct Commands {
  std::mutex mutex;
  // Construct on the recorder worker so a handle allocation failure is
  // delivered as a recording error. Commands issued earlier remain latched.
  std::optional<WakeSignal> wake;
  std::optional<RecordingStop> stop;
  std::optional<RecordingPauseCommand> pause;
  std::function<void()> stop_ingress;
  bool timeout{};
  bool abandoned{};
  bool published{};

  void notify_locked() const noexcept {
    if (wake) wake->notify();
  }
};

using MakeAudio = std::function<std::unique_ptr<AudioCapture>(std::uint64_t, recording_media::Selection)>;
using Kind = RecordingDiagnostic::Kind;

struct Attempt {
  RecordingRequest request;
  RecordingPort::EventHandler events;
  std::optional<RecordingProtectionGeneration> generation;
  QObject& gui;
  FileStorePort& files;
  Commands commands;
  WindowsBorderlessAccess border;
  MakeAudio make_audio;
  std::unique_ptr<AudioCapture> capture;
  // Both barriers run only on the GUI thread. Nested event loops can
  // dispatch the join notification while the drain handler is still active.
  bool delivered{}, joined{};
  void barrier(bool& arrived) {
    arrived = true;
    if (delivered && joined) events(request.attempt, RecordingReleased{});
  }

  void post(RecordingEvent event) const {
    QMetaObject::invokeMethod(&gui,
        [callback = events, id = request.attempt, event = std::move(event)]() mutable {
          callback(id, std::move(event));
        }, Qt::QueuedConnection);
  }

  std::optional<RecordingEvent> before_first_frame() {
    std::lock_guard lock(commands.mutex);
    if (commands.abandoned || commands.stop) return RecordingCancelled{};
    if (commands.timeout || RecordingClock::now() >= *request.first_frame_deadline)
      return RecordingFailure{failure("first_frame_timeout"), {}};
    return {};
  }
};

class Recorder {
 public:
  explicit Recorder(Attempt& attempt)
      : attempt_(attempt), request_(attempt.request), commands_(attempt.commands),
        sources_{request_.resolved.audio.system, request_.resolved.audio.microphone},
        // Ingress counts device samples (up to 192 kHz), before resampling to 48 kHz.
        audio_(request_.attempt.value, sources_, audio_sample_rate, {192000 * 4, 4096}),
        capture_(attempt.capture),
        trace_(request_, [this](RecordingDiagnostic fact) { attempt_.post(std::move(fact)); }),
        inputs_(request_.attempt.value, audio_, timeline_, [this](RecordingEvent event) {
          if (auto* fact = std::get_if<RecordingDiagnostic>(&event)) trace_.note(std::move(*fact));
          else attempt_.post(std::move(event));
        }) {}

  ~Recorder() {
    try {
      close_inputs();
      if (!summarized_) trace_.flush(0);
    } catch (...) {
      // Failing to emit a diagnostic cannot invalidate the media result.
    }
  }

  RecordingEvent run() {
    if (auto end = attempt_.before_first_frame()) return *end;
    auto target = output_.prepare(attempt_.files, request_.output_directory);
    if (!target) return RecordingFailure{target.error(), {}};
    const auto path = std::filesystem::path(target.value().toStdWString());
    RecordingDiagnostic border{.kind = Kind::summary};
    auto opened = WindowsRecordingVideo::open(request_, path, wake_, attempt_.border, &border);
    if (!border.reason.empty()) trace_.note(std::move(border));
    if (auto end = attempt_.before_first_frame()) return *end;
    if (!opened) return RecordingFailure{opened.error(), {}};
    video_ = std::move(opened.value());
    {
      std::lock_guard lock(commands_.mutex);
      commands_.wake = wake_;
      commands_.stop_ingress = video_->stop_ingress();
      if (commands_.stop || commands_.abandoned) return RecordingCancelled{};
    }
    AudioWriter::EncodingOptions options;
    options.on_pcm_failure = [signal = wake_] { signal.notify(); };
    writer_ = std::make_unique<AudioWriter>(path, audio_.tracks(), std::move(options));
    if (!audio_.tracks().empty()) {
      capture_ = attempt_.make_audio(request_.attempt.value, sources_);
      capture_->open();
      if (capture_->failure()) {
        auto issue = input_failure(*capture_->failure());
        if (auto fact = capture_->first_fault()) annotate(issue, *fact);
        if (auto end = attempt_.before_first_frame()) return *end;
        return RecordingFailure{issue.error, {}};
      }
      if (auto end = attempt_.before_first_frame()) return *end;
      // A frame already sitting in the WGC pool can predate the first device packet.
      earliest_frame_ = RecordingClock::now();
    }
    if (attempt_.generation) attempt_.post(RecordingProtectionReady{*attempt_.generation});
    return capture_loop();
  }

 private:
  RecordingEvent capture_loop() {
    for (;;) {
      if (!timeline_.origin()) {
        if (auto end = attempt_.before_first_frame()) return *end;
      }
      if (auto stop = read_commands()) {
        if (!timeline_.origin()) return RecordingCancelled{};
        return finish(*stop);
      }
      if (auto issue = pump_audio()) return interrupt(*issue);
      auto frame = video_->poll_frame();
      if (!frame) return interrupt({{}, frame.error()});
      if (frame.value()) {
        if (auto result = accept_frame(*frame.value())) return *result;
      }
      if (resume_ && RecordingClock::now() - resume_->at >= 1500ms) {
        attempt_.post(RecordingPauseRejected{resume_->sequence, failure("recording_resume_frame")});
        resume_.reset();
      }
      // Notifications can coalesce. Return to the command and audio checks
      // after every frame, including a frame skipped by the VFR limit.
      if (frame.value()) continue;
      std::optional<Point> deadline;
      if (!timeline_.origin()) deadline = request_.first_frame_deadline;
      if (resume_) deadline = resume_->at + 1500ms;
      if (capture_ && (!deadline || next_audio_ < *deadline)) deadline = next_audio_;
      const auto before = RecordingClock::now();
      wake_.wait(deadline);
      trace_.measure(false, before);
    }
  }

  std::optional<RecordingStop> read_commands() {
    std::optional<RecordingPauseCommand> command;
    {
      std::lock_guard lock(commands_.mutex);
      if (commands_.abandoned)
        return RecordingStop{request_.attempt, RecordingStopReason::quit, RecordingClock::now()};
      if (commands_.stop) return commands_.stop;
      command = std::exchange(commands_.pause, std::nullopt);
    }
    if (!command) return {};
    if (!command->paused) {
      resume_ = *command;
    } else {
      const auto boundary = std::max(ticks(command->at), committed_);
      if (timeline_.pause(boundary, committed_)) {
        attempt_.post(RecordingPauseApplied{command->sequence, true, Point{boundary},
                                           timeline_.elapsed(boundary), attempt_.generation});
      } else {
        attempt_.post(RecordingPauseRejected{command->sequence, failure("recording_pause")});
      }
    }
    return {};
  }

  std::optional<RecordingEvent> accept_frame(Point at) {
    if (at < earliest_frame_) return {};
    const auto source = ticks(at);
    const bool first = !timeline_.origin();
    if (first) {
      if (auto end = attempt_.before_first_frame()) return end;
      timeline_.start(source);
    } else if (resume_) {
      if (!timeline_.resume(ticks(resume_->at), source)) return {};
    }
    const auto pts = timeline_.map(source);
    if (!pts || !timeline_.recording() || (last_pts_ && *pts < *last_pts_ + 100ns)) return {};
    if (!first && !resume_ && *pts < next_slot_) return {};

    const bool reset_levels = first || resume_.has_value();
    if (auto error = submit(*pts, source, reset_levels)) {
      if (first) return RecordingFailure{*error, {}};
      return interrupt({{}, *error});
    }
    if (first) {
      {
        std::lock_guard lock(commands_.mutex);
        if (commands_.abandoned || (commands_.stop && commands_.stop->at <= first_accepted_))
          return RecordingCancelled{};
      }
      if (first_accepted_ >= *request_.first_frame_deadline)
        return RecordingFailure{failure("first_frame_timeout"), {}};
      if (auto issue = startup_fault(first_accepted_)) return RecordingFailure{issue->error, {}};
      trace_.accepted = first_accepted_;
      trace_.phase = "capture";
      attempt_.post(RecordingFirstFrame{video_->actual_spec(), source, first_accepted_, at});
    } else if (resume_) {
      attempt_.post(RecordingPauseApplied{resume_->sequence, false, at, *pts, attempt_.generation});
      resume_.reset();
    }
    if (reset_levels) inputs_.begin_segment();
    return {};
  }

  std::optional<Error> submit(Time pts, Time source, bool reset_cadence) {
    const auto before = RecordingClock::now();
    auto submitted = video_->submit_frame(pts);
    trace_.measure(true, before);
    if (!submitted) {
      if (video_->may_delay_output()) failed_input_ = FailedInput{source, submitted.error()};
      return submitted.error();
    }
    if (!last_pts_) first_accepted_ = submitted.value();
    writer_->note_video_pts(pts);
    last_pts_ = pts;
    committed_ = std::max(committed_, source + 100ns);
    // Keep the cadence anchored at the first frame of each active interval.
    // Re-anchoring on every jittery input frame would halve throughput at 60 Hz.
    if (reset_cadence) next_slot_ = pts;
    const auto period = std::chrono::duration_cast<Time>(1s) /
                        static_cast<int>(request_.resolved.format.frame_rate);
    next_slot_ += period * ((pts - next_slot_) / period + 1);
    return {};
  }

  void write_available(Time through) {
    if (pcm_failure_) return;
    for (;;) {
      if (auto error = writer_->pcm_error()) {
        pcm_failure_ = failure("recording_media_stalled", *error);
        return;
      }
      // This worker is the only producer. Reserve room before pull advances
      // the shared timeline's PCM cursor. A full queue alone isn't overflow.
      auto room = writer_->writable_frames();
      if (!room) return;  // Wait for the writer or its stall watchdog.
      auto batch = audio_.pull(timeline_, through, std::min<std::size_t>(room, 4096));
      if (!batch) {
        if (audio_.missing_sample()) pcm_failure_ = failure("recording_audio_continuity");
        return;
      }
      const auto end = batch->source_sample_end;
      try {
        auto gaps = std::move(batch->gaps);
        writer_->write(std::move(*batch));
        trace_.gaps(gaps, timeline_);
      } catch (const std::exception& error) {
        pcm_failure_ = failure("recording_media_stalled", error.what());
        return;
      }
      committed_ = std::max(committed_, end);
    }
  }

  void close_inputs() {
    if (!capture_ || inputs_closed_) return;
    inputs_closed_ = true;
    capture_->close();
    for (auto& fact : capture_->take_cleanup()) trace_.note(std::move(fact));
  }

  void annotate(RecordingInterruption& issue, const RecordingDiagnostic& fact) {
    auto& error = issue.error;
    if (fact.hresult) error.safe_context["hresult"] = std::to_string(*fact.hresult);
    if (fact.origin) error.origin = *fact.origin;
    if (!fact.api.empty()) error.safe_context["api"] = fact.api;
    trace_.note(fact);
  }

  std::optional<RecordingInterruption> startup_fault(Point accepted) {
    if (!capture_) return {};
    auto fact = capture_->first_fault();
    if (!fact || fact->at > accepted) return {};
    using State = recording_media::SourceState;
    auto issue = input_failure({fact->source == RecordingAudioSource::microphone ? Source::microphone :
                                Source::system, fact->hresult == static_cast<std::uint32_t>(E_ACCESSDENIED)
                                  ? State::unauthorized : State::interrupted, {}});
    annotate(issue, *fact);
    return issue;
  }

  std::optional<RecordingInterruption> pump_audio() {
    if (!capture_) return {};
    const auto now = RecordingClock::now();
    if (now < next_audio_) return {};
    next_audio_ = now + capture_->service_interval();
    if (!timeline_.origin()) {
      if (auto issue = startup_fault(now)) return issue;
    }
    const auto through = ticks(resume_ ? std::min(now, resume_->at) : now);
    inputs_.pump(*capture_, now, through, false);
    if (timeline_.origin()) write_available(through);
    if (pcm_failure_) {
      pcm_reported_ = true;
      return RecordingInterruption{{}, *pcm_failure_};
    }
    return {};
  }

  RecordingDiagnostic failure_fact(const Error& error) const {
    const auto& fields = error.safe_context;
    const auto reason = fields.find("reason");
    RecordingDiagnostic fact{.reason = reason == fields.end() ? "recording_write" : reason->second,
                             .error_code = error.code, .origin = error.origin};
    auto number = [&](const char* key, auto& out) {
      const auto it = fields.find(key);
      if (it == fields.end()) return false;
      const auto& value = it->second;
      const auto end = value.data() + value.size();
      const auto read = std::from_chars(value.data(), end, out);
      return read.ec == std::errc{} && read.ptr == end;
    };
    RecordingClock::duration::rep observed{};
    if (number("observedTicks", observed)) fact.at = Point{RecordingClock::duration{observed}};
    std::uint32_t code{};
    if (number("hresult", code)) fact.hresult = code;
    if (const auto api = fields.find("api"); api != fields.end()) fact.api = api->second;
    return fact;
  }

  void cleanup(const Error& error, std::optional<RecordingDiagnostic> original = {}) {
    auto fact = original ? std::move(*original) : failure_fact(error);
    fact.kind = Kind::cleanup;
    trace_.note(std::move(fact));
    if (!interruption_) interruption_ = RecordingInterruption{{}, error};
  }

  RecordingEvent interrupt(RecordingInterruption issue) {
    if (!last_pts_) return RecordingFailure{issue.error, {}};
    auto original = pcm_reported_ ? writer_->pcm_fault() : std::optional<RecordingDiagnostic>{};
    auto fact = original ? std::move(*original) : failure_fact(issue.error);
    const auto at = RecordingClock::now();
    fact.kind = Kind::fatal;
    fact.cutoff = at;
    const auto observed = fact.at;
    trace_.note(std::move(fact));
    interruption_ = std::move(issue);
    attempt_.post(RecordingInterrupted{interruption_, at, observed});
    return finish({request_.attempt, RecordingStopReason::interrupted, at});
  }

  Time install_cutoff(const RecordingStop& stop) {
    auto at = ticks(stop.at);
    if (stop.confirmed_pause) at = std::min(at, ticks(stop.confirmed_pause->at));
    timeline_.stop(at);
    if (capture_) capture_->set_cutoff(*timeline_.cutoff());
    trace_.note({.kind = Kind::effective_cutoff, .cutoff = Point{*timeline_.cutoff()}, .stop = stop});
    if (stop.version) attempt_.post(RecordingStopCutoffInstalled{stop.version});
    return *timeline_.cutoff();
  }

  RecordingEvent finish(RecordingStop stop) {
    trace_.finishing = RecordingClock::now();
    trace_.phase = "finish";
    trace_.note({.kind = Kind::backend_finish, .cutoff = stop.at, .stop = stop});
    if (capture_) capture_->set_cutoff(ticks(stop.at));
    video_->stop_ingress()();
    if (stop.at <= first_accepted_) return RecordingCancelled{};
    // Admit only frames already waiting at the cutoff, in source order. A
    // pending resume has no confirmed active interval and cannot add a tail.
    if (!failed_input_ && timeline_.recording()) {
      for (int i = 0; i < 3; ++i) {
        auto frame = video_->poll_frame();
        if (!frame) {
          cleanup(frame.error());
          break;
        }
        if (!frame.value() || *frame.value() >= stop.at) break;
        const auto source = ticks(*frame.value());
        const auto pts = timeline_.map(source);
        if (!pts || *pts < next_slot_) continue;
        if (auto error = submit(*pts, source, false)) {
          cleanup(*error);
          break;
        }
      }
    }
    video_->close_capture();
    // Paused stops, a full three-frame drain, or a simultaneous writer
    // failure can bypass poll() after an asynchronous capture fault.
    if (auto queued = video_->take_capture_failure()) cleanup(*queued);
    if (failed_input_) {
      // A write failure can leave the MF sink partially advanced. Do not
      // resubmit the pending packet. An encoder failure still has a prefix.
      if (failed_input_->error.code == ErrorCode::path_not_writable)
        return RecordingFailure{failed_input_->error, {}};
      // A timed-out input was never entered into the accepted PTS list.
      // Do not turn the time spent waiting for the driver into a still frame.
      timeline_.stop(failed_input_->source);
    }
    auto cutoff = install_cutoff(stop);
    if (!timeline_.recorded_end(cutoff)) return RecordingCancelled{};
    // An earlier stop can arrive during device drain, PCM I/O or AAC.
    // Recheck before diagnosing missing samples against an obsolete cutoff.
    auto refresh_cutoff = [&] {
      std::lock_guard lock(commands_.mutex);
      if (commands_.abandoned) return false;
      if (commands_.stop && commands_.stop->version > stop.version) {
        stop = *commands_.stop;
        cutoff = install_cutoff(stop);
      }
      return stop.at > first_accepted_ && timeline_.recorded_end(cutoff).has_value();
    };
    if (capture_) {
      // Device grace is independent of PCM backpressure. Stop ingress first,
      // then finish pending transfers and spool every active output sample.
      const auto deadline = RecordingClock::now() + 500ms;
      for (;;) {
        if (!refresh_cutoff()) return RecordingCancelled{};
        inputs_.pump(*capture_, RecordingClock::now(), cutoff, true);
        write_available(cutoff);
        if (writer_->accepted_frames() >= audio_.target_frames(timeline_, cutoff) ||
            pcm_failure_ || RecordingClock::now() >= deadline) break;
        wake_.wait(std::min(deadline, RecordingClock::now() + capture_->service_interval()));
      }
      close_inputs();
      for (;;) {
        if (!refresh_cutoff()) return RecordingCancelled{};
        inputs_.pump(*capture_, RecordingClock::now(), cutoff, true);
        if (!pcm_failure_ && !inputs_.pending()) inputs_.seal_gaps(cutoff);
        write_available(cutoff);
        if (pcm_failure_ || writer_->accepted_frames() >= audio_.target_frames(timeline_, cutoff)) break;
        wake_.wait(RecordingClock::now() + 2ms);
      }
      audio_.seal(request_.attempt.value);
      writer_->drain();
      if (!refresh_cutoff()) return RecordingCancelled{};
      if (auto error = writer_->pcm_error()) pcm_failure_ = failure("recording_media_stalled", *error);
      if (pcm_failure_ && !pcm_reported_) cleanup(*pcm_failure_, writer_->pcm_fault());
      if (writer_->written_frames() < audio_.target_frames(timeline_, cutoff)) {
        if (!interruption_) interruption_ = RecordingInterruption{{}, failure("recording_audio_continuity")};
        const auto proof = audio_.progress(timeline_, cutoff);
        if (!proof.common_through || !writer_->written_frames()) return RecordingFailure{interruption_->error, {}};
        cutoff = *proof.common_through;
        if (auto missing = audio_.missing_sample()) cutoff = std::min(cutoff, missing->source_time);
        timeline_.stop(cutoff);
      }
    }

    const auto actual = video_->actual_spec();
    auto finalized = video_->finish(timeline_.elapsed(cutoff));
    if (!finalized) {
      cleanup(finalized.error());
      return RecordingFailure{failed_input_ && finalized.error().code == ErrorCode::capture_failed
                                  ? failed_input_->error : finalized.error(), {}};
    }
    if (failed_input_ || finalized.value().drain_failure) {
      if (finalized.value().drain_failure) cleanup(*finalized.value().drain_failure);
      writer_->retain_video_prefix(finalized.value().samples, timeline_);
      cutoff = *timeline_.cutoff();
    }
    video_.reset();
    auto available = writer_->written_frames();
    bool retrying = false;
    MovieCandidate candidate(output_);
    for (;;) {
      if (!refresh_cutoff()) return RecordingCancelled{};
      auto duration = timeline_.elapsed(cutoff);
      auto count = audio_.target_frames(timeline_, cutoff);
      if (available < count) {
        count = available;
        duration = std::chrono::seconds(count / audio_sample_rate) +
                   Time{static_cast<Time::rep>((count % audio_sample_rate) * 1'000'000'000 / audio_sample_rate)};
      }
      if (duration < 100ns) return RecordingCancelled{};
      if (!candidate.reuse_or_discard(duration, count)) {
        const auto output = output_.prepare_trimmed_path();
        if (auto error = writer_->finish(output.toStdWString(), duration, count)) {
          if (!retrying && writer_->recoverable_frames()) {
            retrying = true;
            available = writer_->recoverable_frames();
            cleanup(failure("recording_media_stalled", *error), writer_->encoding_fault());
            continue;
          }
          auto failed = failure("recording_finalize", *error, ErrorCode::path_not_writable);
          cleanup(failed, writer_->encoding_fault());
          return RecordingFailure{failed, {}};
        }
        if (auto error = verify_movie(output, actual, audio_.tracks(), duration)) {
          cleanup(*error);
          return RecordingFailure{*error, {}};
        }
        candidate.verified(output, duration, count);
      }

      // A newer stop must still be installed and acknowledged, even when a
      // pause or a recovered audio prefix leaves the effective movie unchanged.
      {
        std::lock_guard lock(commands_.mutex);
        if (commands_.abandoned) return RecordingCancelled{};
        if (commands_.stop && commands_.stop->version > stop.version) continue;
        commands_.published = true;
      }
      trace_.note({.kind = Kind::effective_cutoff, .cutoff = Point{cutoff}, .stop = stop, .duration = duration});
      auto result = output_.publish(candidate.path());
      if (!result) {
        const auto& error = result.error().error;
        const auto native = error.safe_context.find("native_error");
        RecordingDiagnostic fact{.kind = Kind::cleanup, .reason = "publish", .error_code = error.code,
                                 .phase = "publish", .api = "MoveFileExW", .origin = error.origin};
        if (native != error.safe_context.end()) {
          const auto& value = native->second;
          int raw{};
          if (std::from_chars(value.data(), value.data() + value.size(), raw).ec == std::errc{})
            fact.native_code = static_cast<std::uint32_t>(raw);
        }
        trace_.note(std::move(fact));
      }
      trace_.flush(count);
      summarized_ = true;
      if (!result) {
        auto error = result.error();
        error.verified_duration = duration;
        return error;
      }
      return RecordingReceipt{actual, duration, std::move(result.value()), interruption_};
    }
  }

  Attempt& attempt_;
  const RecordingRequest& request_;
  Commands& commands_;
  WakeSignal wake_;
  recording_media::Selection sources_;
  recording_media::Timeline timeline_;
  recording_media::Audio audio_;
  QtRecordingFile output_;
  std::unique_ptr<WindowsRecordingVideo> video_;
  std::unique_ptr<AudioCapture>& capture_;
  RecordingTrace trace_;
  RecordingInputs inputs_;
  bool pcm_reported_{}, inputs_closed_{}, summarized_{};
  std::unique_ptr<AudioWriter> writer_;
  std::optional<RecordingPauseCommand> resume_;
  std::optional<RecordingInterruption> interruption_;
  std::optional<Error> pcm_failure_;
  struct FailedInput {
    Time source;
    Error error;
  };
  std::optional<FailedInput> failed_input_;
  Point first_accepted_{};
  std::optional<Time> last_pts_;
  Time next_slot_{};
  Time committed_{};
  Point earliest_frame_{};
  Point next_audio_{};
};

RecordingEvent record(Attempt& attempt) {
  try {
    MediaRuntime runtime;
    return Recorder(attempt).run();
  } catch (const std::exception& error) {
    return RecordingFailure{failure("recording_write", error.what()), {}};
  } catch (...) {
    return RecordingFailure{failure("recording_write"), {}};
  }
}

Error probe_error(RecordingAudioSource source, RecordingAudioStatus status, const RecordingDiagnostic& fact) {
  const bool denied = status == RecordingAudioStatus::permission_denied;
  const bool microphone = source == RecordingAudioSource::microphone;
  auto error = failure(microphone ? (denied ? "microphone_permission_denied" : "microphone_input")
                                  : "system_audio_input", {},
                       denied ? ErrorCode::permission_denied : ErrorCode::capture_failed);
  auto& fields = error.safe_context;
  if (!fact.api.empty()) fields["api"] = fact.api;
  if (!fact.reason.empty()) fields["probeReason"] = fact.reason;
  if (fact.hresult) fields["hresult"] = std::to_string(*fact.hresult);
  if (fact.origin) error.origin = *fact.origin;
  fields["source"] = microphone ? "microphone" : "system";
  fields["observedTicks"] = std::to_string(fact.at.time_since_epoch().count());
  return error;
}

Resolution resolve_mode(const RecordingQuery& query) {
  // A later source or video probe can fail after an earlier input recovered.
  // Tell the toolbar which previous errors are now known to be obsolete.
  RecordingAudioSelection checked;
  const auto failed = [&](Error error) {
    if (checked.system) error.safe_context["systemAudioAvailable"] = "true";
    if (checked.microphone) error.safe_context["microphoneAvailable"] = "true";
    return Resolution::failure(std::move(error));
  };
  try {
    MediaRuntime runtime;
    for (const auto source : {RecordingAudioSource::system, RecordingAudioSource::microphone}) {
      if (!query.audio.includes(source)) continue;
      RecordingDiagnostic fact;
      const auto status = probe_audio_source(source, &fact);
      if (status != RecordingAudioStatus::available) return failed(probe_error(source, status, fact));
      if (source == RecordingAudioSource::system) checked.system = true;
      else checked.microphone = true;
    }
    auto video = WindowsRecordingVideo::resolve(query);
    if (!video) return failed(video.error());
    return video;
  } catch (const std::exception& error) {
    return failed(failure("recording_resolve", error.what()));
  } catch (...) {
    return failed(failure("recording_resolve"));
  }
}

}  // namespace

struct WindowsRecordingPort::State {
  FileStorePort& files;
  const WindowsRecordingWindows* windows;
  QObject gui;
  QThreadPool probes;
  QThreadPool access;
  std::function<WindowsBorderlessAccess()> prepare_borderless;
  MakeAudio make_audio;
  std::function<void()> display_changed;
  std::optional<OperationId> query;
  std::shared_ptr<std::atomic_bool> cancelled;
  WindowsBorderlessAccess border{};
  QThreadPool recordings;
  std::shared_ptr<Attempt> current;

  State(FileStorePort& store, const WindowsRecordingWindows* protection) : files(store), windows(protection) {
    probes.setMaxThreadCount(1);
    access.setMaxThreadCount(1);
    recordings.setMaxThreadCount(1);
  }
  ~State() {
    if (current) {
      std::lock_guard lock(current->commands.mutex);
      current->commands.abandoned = true;
      current->commands.notify_locked();
    }
    if (cancelled) cancelled->store(true);
    probes.clear();
    recordings.waitForDone();
    probes.waitForDone();
    access.clear();
    access.waitForDone();
  }
};

WindowsRecordingPort::WindowsRecordingPort(FileStorePort& store, const WindowsRecordingWindows* windows,
    std::function<WindowsBorderlessAccess()> prepare_borderless, MakeAudio make_audio)
    : state_(std::make_unique<State>(store, windows)) {
  state_->prepare_borderless = prepare_borderless ? std::move(prepare_borderless) : windows_prepare_borderless_access;
  state_->make_audio = make_audio ? std::move(make_audio) :
      [](std::uint64_t id, recording_media::Selection selection) {
        return std::make_unique<AudioCapture>(id, selection);
      };
}
WindowsRecordingPort::~WindowsRecordingPort() = default;

RecordingPortCapabilities WindowsRecordingPort::capabilities() const {
  return {{true, true}, true, state_->windows != nullptr};
}

void WindowsRecordingPort::resolve(RecordingQuery query, ResolveCompletion complete) {
  if (state_->query) cancel_resolve(*state_->query);
  state_->query = query.id;
  auto cancelled = state_->cancelled = std::make_shared<std::atomic_bool>(false);
  auto* state = state_.get();
  state->probes.start([query = std::move(query), complete = std::move(complete), state, cancelled] {
    if (cancelled->load()) return;
    auto result = resolve_mode(query);
    if (cancelled->load()) return;
    const bool success = static_cast<bool>(result);
    auto deliver = [state, cancelled, complete, id = query.id, result = std::move(result)](
                       WindowsBorderlessAccess border) mutable {
      QMetaObject::invokeMethod(&state->gui,
          [state, cancelled, complete, id, result = std::move(result), border = std::move(border)]() mutable {
            if (cancelled->load()) return;
            state->border = std::move(border);
            const bool changed = !result && result.error().code == ErrorCode::display_configuration_changed;
            const auto refresh = state->display_changed;
            complete(id, std::move(result));
            if (changed && refresh && !cancelled->load()) refresh();
          }, Qt::QueuedConnection);
    };
    if (!success) return deliver({});
    // Waiting for consent must not serialize microphone capability probes
    // behind a system dialog, or consume the first-frame deadline.
    state->access.start([state, cancelled, deliver = std::move(deliver)]() mutable {
      if (cancelled->load()) return;
      WindowsBorderlessAccess border;
      try {
        MediaRuntime runtime;
        if (!cancelled->load()) border = state->prepare_borderless();
      } catch (...) {
        border.source = WindowsBorderlessAccess::Source::exception;
      }
      if (!cancelled->load()) deliver(std::move(border));
    });
  });
}

void WindowsRecordingPort::cancel_resolve(OperationId id) {
  if (state_->query != id) return;
  state_->cancelled->store(true);
  state_->query.reset();
  state_->border = {};
}

void WindowsRecordingPort::set_display_changed_handler(std::function<void()> handler) {
  state_->display_changed = std::move(handler);
}

bool WindowsRecordingPort::request_audio_permission(RecordingAudioSource source, PermissionCompletion done) {
  auto* gui = &state_->gui;
  state_->probes.start([gui, source, done = std::move(done)] {
    RecordingDiagnostic fact;
    auto status = RecordingAudioStatus::unavailable;
    try {
      MediaRuntime runtime;
      status = probe_audio_source(source, &fact);
    } catch (...) {
      // The endpoint is unavailable if its native runtime cannot be initialized.
    }
    RecordingAudioPermission outcome{source, status};
    if (status != RecordingAudioStatus::available) outcome.error = probe_error(source, status, fact);
    QMetaObject::invokeMethod(gui, [done, outcome] { done(outcome); }, Qt::QueuedConnection);
  });
  return true;
}

void WindowsRecordingPort::start(RecordingRequest request, EventHandler events) {
  if (!request.first_frame_deadline)
    request.first_frame_deadline = RecordingClock::now() + recording_first_frame_timeout;
  const auto id = request.attempt;
  const auto generation = state_->windows ? state_->windows->generation(id) : std::nullopt;
  auto border = state_->query == request.capability_query ? state_->border : WindowsBorderlessAccess{};
  auto attempt = std::shared_ptr<Attempt>(new Attempt{
      std::move(request), std::move(events), generation, state_->gui, state_->files, {}, std::move(border), state_->make_audio, {}});
  state_->current = attempt;
  state_->recordings.start([attempt] {
    auto outcome = record(*attempt);
    {
      // The GUI keeps the most recent attempt. Detach its callback and
      // native wake handles before delivering the release notification.
      auto& commands = attempt->commands;
      std::lock_guard lock(commands.mutex);
      commands.published = true;
      commands.stop_ingress = {};
      commands.wake.reset();
    }
    // Protection drains before the result. Native audio teardown can
    // finish independently while a delayed endpoint call is unwinding.
    QMetaObject::invokeMethod(&attempt->gui, [attempt, outcome = std::move(outcome)]() mutable {
      const auto id = attempt->request.attempt;
      if (attempt->generation) attempt->events(id, RecordingProtectionDrained{*attempt->generation});
      attempt->events(id, std::move(outcome));
      attempt->barrier(attempt->delivered);
    }, Qt::QueuedConnection);
    // A stalled device must not hold up publication. Its owning thread
    // releases COM before the same GUI channel receives the release.
    attempt->capture.reset();
    QMetaObject::invokeMethod(&attempt->gui, [attempt] { attempt->barrier(attempt->joined); },
                              Qt::QueuedConnection);
  });
}

void WindowsRecordingPort::stop_or_cancel(RecordingStop stop) {
  const auto& current = state_->current;
  if (!current || current->request.attempt != stop.attempt) return;
  auto& commands = current->commands;
  std::lock_guard lock(commands.mutex);
  if (commands.published) return;
  if (stop.reason == RecordingStopReason::startup_timeout) {
    commands.timeout = true;
  } else if (!commands.stop || stop.at < commands.stop->at) {
    commands.stop = std::move(stop);
    if (commands.stop_ingress) commands.stop_ingress();
  }
  commands.notify_locked();
}

bool WindowsRecordingPort::set_paused(RecordingPauseCommand command) {
  const auto& current = state_->current;
  if (!current || current->request.attempt != command.attempt) return false;
  auto& commands = current->commands;
  std::lock_guard lock(commands.mutex);
  if (commands.stop || commands.published || commands.pause) return false;
  commands.pause = command;
  commands.notify_locked();
  return true;
}

}  // namespace hdrshot

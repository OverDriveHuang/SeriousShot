#include "platform/windows/windows_recording_port.hpp"

#include "platform/qt/qt_recording_file.hpp"
#include "platform/windows/windows_capture.hpp"
#include "platform/windows/windows_recording_sources.hpp"
#include "platform/windows/windows_recording_timeline.hpp"
#include "platform/windows/windows_cast_admission.hpp"
#include "platform/windows/windows_cast_mix.hpp"
#include "platform/windows/windows_cast_protection.hpp"
#include "platform/windows/windows_recording_trace.hpp"
#include "platform/windows/windows_recording_candidate.hpp"
#include "platform/windows/windows_recording_video.hpp"
#include "platform/windows/windows_recording_window.hpp"
#include "platform/windows/windows_cast_sender.hpp"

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

using ClientFactory = AudioCapture::ClientFactory;
using Kind = RecordingDiagnostic::Kind;

struct Attempt {
  RecordingRequest request;
  RecordingPort::EventHandler events;
  std::optional<RecordingProtectionGeneration> generation;
  QObject& gui;
  FileStorePort& files;
  Commands commands;
  WindowsBorderlessAccess border;
  std::shared_ptr<AudioSources> inputs;
  const WindowsCaptureOptions capture_options;
  windows_cast::Mix mix;
  std::atomic<std::shared_ptr<WakeSignal>> audio_wake;
  bool bound{true};
  std::shared_ptr<windows_cast::Sender> live;
  std::atomic_bool protection_lost{};

  void lose_protection() {
    protection_lost.store(true);
    if (request.scope_gate) request.scope_gate->interrupt(RecordingClock::now());
    live->lose_protection();
    std::lock_guard lock(commands.mutex);
    if (commands.stop_ingress) commands.stop_ingress();
    commands.notify_locked();
  }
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
    if (protection_lost.load()) return RecordingFailure{failure("cast_protection"), {}};
    std::lock_guard lock(commands.mutex);
    if (commands.abandoned || commands.stop) return RecordingCancelled{};
    if (request.scope_gate && !request.scope_gate->open()) return RecordingCancelled{};
    if (!bound) return RecordingFailure{failure("recording_audio_scope"), {}};
    if (commands.timeout || RecordingClock::now() >= *request.first_frame_deadline)
      return RecordingFailure{failure("first_frame_timeout"), {}};
    return {};
  }
};

class Recorder {
 public:
  explicit Recorder(Attempt& attempt)
      : attempt_(attempt), request_(attempt.request), commands_(attempt.commands),
        audio_(request_.attempt.value, audio_sample_rate, {192000 * 4, 4096}),
        inputs_(attempt.inputs),
        trace_(request_, [this](RecordingDiagnostic fact) { attempt_.post(std::move(fact)); }) {}

  ~Recorder() {
    if (attempt_.live) attempt_.live->close();
    try {
      attempt_.audio_wake.store(nullptr);
      if (!summarized_) trace_.flush(0);
    } catch (...) {
      // Failing to emit a diagnostic cannot invalidate the media result.
    }
  }

  RecordingEvent run() {
    if (auto end = attempt_.before_first_frame()) return *end;
    std::filesystem::path path;
    if (bool(attempt_.live) != (request_.resolved.target == RecordingTarget::cast) ||
        (attempt_.live && (!request_.output_directory.empty() || !request_.resolved.cast_settings)))
      return RecordingFailure{failure("recording_target"), {}};
    if (attempt_.live) {
      attempt_.live->require_protection();
    } else {
      auto target = output_.emplace().prepare(attempt_.files, request_.output_directory);
      if (!target) return RecordingFailure{target.error(), {}};
      path = std::filesystem::path(target.value().toStdWString());
    }
    RecordingDiagnostic border{.kind = Kind::summary};
    auto opened = WindowsRecordingVideo::open(request_, path, wake_, attempt_.border, &border,
                                              attempt_.live.get(), attempt_.capture_options);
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
    if (!attempt_.live) {
      AudioWriter::EncodingOptions options;
      options.on_pcm_failure = [signal = wake_] { signal.notify(); };
      writer_ = std::make_unique<AudioWriter>(path, std::move(options));
    }
    attempt_.audio_wake.store(std::make_shared<WakeSignal>(wake_));
    if (attempt_.generation) attempt_.post(RecordingProtectionReady{*attempt_.generation});
    return capture_loop();
  }

 private:
  RecordingEvent capture_loop() {
    for (;;) {
      if (attempt_.protection_lost.load()) return interrupt({{}, failure("cast_protection")});
      if (!first_accepted_) {
        if (auto end = attempt_.before_first_frame()) return *end;
      }
      if (auto stop = read_commands()) {
        if (!first_accepted_) return RecordingCancelled{};
        return finish(*stop);
      }
      if (request_.scope_gate && !request_.scope_gate->open()) {
        if (attempt_.live) video_->cancel_refresh();
        // The interrupt gate closes synchronously, before the versioned GUI
        // command arrives. Never spin on the static-image refresh deadline.
        wake_.wait(RecordingClock::now() + 10ms);
        continue;
      }
      if (auto issue = pump_audio()) return interrupt(*issue);
      std::optional<CastVideoPlan> plan;
      if (attempt_.live) {
        if (auto error = video_->take_capture_failure()) return interrupt({{}, *error});
        plan = attempt_.live->freeze(resume_.has_value());
        if (!plan) {
          video_->cancel_refresh();
          wake_.wait(next_audio_);
          continue;
        }
        if (!admission_.observe(*plan, [] { return RecordingClock::now(); }, attempt_.live->trace().get()))
          return interrupt({{}, failure("cast_source_clock")});
        if (plan->suspended && !plan->probe) {
          video_->update_idle(*plan);
        } else {
          const auto now = RecordingClock::now();
          cadence_.configure(plan->fps, now, resume_.has_value() || plan->generation != cadence_generation_);
          cadence_generation_ = plan->generation;
          if (!cadence_.ready(now)) {
            // Leave early images in the bounded WGC queue. Re-check the plan,
            // audio and stop gates on every wake, even on an idle desktop.
            auto until = std::min(next_audio_, cadence_.next);
            if (!first_accepted_) until = std::min(until, *request_.first_frame_deadline);
            wake_.wait(until);
            continue;
          }
        }
      }
      auto frame = video_->poll_frame(plan ? admission_.floor() : Point{}, plan && plan->suspended);
      if (!frame) return interrupt({{}, frame.error()});
      // Check both raw stamps before any cadence alignment. Stale arrivals
      // must not starve the one-shot refresh or an existing viewer.
      std::optional<windows_cast::CaptureEvidence> evidence;
      if (frame.value() && plan && !plan->suspended) {
        evidence = admission_.verify(video_->frame_original_at(), video_->frame_received_at(),
                                     RecordingClock::now(), video_->frame_sequence());
        if (!evidence && attempt_.live->trace()) attempt_.live->trace()->add(CastMetric::win_pick_evidence);
      }
      if (frame.value() && (!plan || evidence)) {
        if (auto result = accept_frame(*frame.value(), false, plan, plan ? plan->admission_revision : 0,
                                       evidence ? &*evidence : nullptr))
          return *result;
      }
      if (resume_ && RecordingClock::now() - resume_->at >= 1500ms) {
        attempt_.post(RecordingPauseRejected{resume_->sequence, failure("recording_resume_frame")});
        resume_.reset();
      }
      // A regular recording drains each notification. Sharing also checks
      // for an idle surface after rejecting a delayed or superseded image.
      if (!plan && frame.value()) continue;
      std::optional<Point> deadline;
      if (resume_) deadline = resume_->at + 1500ms;
      if (plan && !resume_ && (!plan->suspended || plan->probe)) {
        const auto retained = video_->retained_revision(*plan);
        const bool waiting = !plan->suspended && plan->admission_revision &&
                             retained != plan->admission_revision;
        const auto due = cadence_.refresh_due(*plan, waiting);
        const auto now = RecordingClock::now();
        if (now < due && video_->has_surface() && (waiting || retained || plan->probe)) {
          deadline = due;
        } else {
          // An idle, still-current ROI may satisfy another approval without
          // relabelling any previous submission. A new generation needs its
          // own picture, even if the old desktop looks identical.
          const auto renewal = video_->renewal(*plan, admission_);
          if (waiting && !renewal && (!request_.scope_gate || request_.scope_gate->open()) &&
              attempt_.live->eligible(*plan)) {
            video_->request_refresh(*plan, admission_.floor());
          }
          const auto tag = renewal ? std::optional{plan->admission_revision} :
              plan->probe ? std::optional<std::uint64_t>{0} :
              admission_.repeat(retained, [&](auto, auto marker) {
                return video_->has_frozen_capture(*plan, marker) || attempt_.live->reusable_capture(*plan, marker);
              });
          if (tag && (renewal || (last_pts_ && timeline_.recording())) && video_->has_surface() &&
              now >= due && cadence_.ready(now)) {
            if (auto end = accept_frame(now, true, plan, *tag, renewal ? &*renewal : nullptr)) return *end;
          }
        }
      }
      if (frame.value()) continue;
      if (!first_accepted_ && (!deadline || *request_.first_frame_deadline < *deadline))
        deadline = request_.first_frame_deadline;
      if (!deadline || next_audio_ < *deadline) deadline = next_audio_;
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
        audio_.refresh_levels(timeline_);
        attempt_.post(RecordingPauseApplied{command->sequence, true, Point{boundary},
                                           timeline_.elapsed(boundary), attempt_.generation});
      } else {
        attempt_.post(RecordingPauseRejected{command->sequence, failure("recording_pause")});
      }
    }
    return {};
  }

  std::optional<RecordingEvent> accept_frame(Point at, bool repeat, const std::optional<CastVideoPlan>& plan,
                                               std::uint64_t capture_revision,
                                               const windows_cast::CaptureEvidence* evidence = nullptr) {
    auto* metrics = attempt_.live ? attempt_.live->trace().get() : nullptr;
    const windows_cast::FrameTiming timing(metrics, repeat);
    if (request_.scope_gate && !request_.scope_gate->open()) {
      timing.blocked(CastMetric::win_pick_scope);
      return {};
    }
    const auto selected_at = attempt_.live ? RecordingClock::now() : Point{};
    if (attempt_.live && timeline_.recording() && !resume_) at = cadence_.presentation(at, metrics);
    const auto source = ticks(at);
    const bool first_input = !timeline_.origin();
    const bool starting = !first_accepted_;
    if (starting) {
      if (auto end = attempt_.before_first_frame()) {
        timing.blocked(CastMetric::win_pick_start);
        return end;
      }
    }
    if (first_input) {
      timeline_.start(source);
    } else if (resume_) {
      if (!timeline_.resume(ticks(resume_->at), source)) {
        timing.blocked(CastMetric::win_pick_timeline);
        return {};
      }
    }
    auto pts = timeline_.map(source);
    const auto resolution = attempt_.live ? 1us : 100ns;
    if (!pts || !timeline_.recording()) {
      timing.blocked(CastMetric::win_pick_timeline);
      return {};
    }
    if (plan && capture_revision && capture_revision == plan->admission_revision) {
      // An older same-source picture is permitted, but the new submission
      // also establishes the viewer's audio floor. Use the active timeline
      // (excluding pauses) and round up before the encoder truncates to us.
      const auto boundary = timeline_.elapsed(ticks(admission_.observed()));
      *pts = windows_cast::LiveCadence::after_approval(*pts, boundary);
    }
    if (last_pts_ && *pts < *last_pts_ + resolution) {
      timing.blocked(CastMetric::win_pick_resolution);
      return {};
    }
    if (!plan && !first_input && !resume_ && *pts < next_slot_) {
      timing.before_slot(next_slot_, *pts);
      return {};
    }

    const bool reset_cadence = first_input || resume_.has_value();
    if (resume_ && attempt_.live) {
      attempt_.live->resume(std::chrono::duration_cast<std::chrono::microseconds>(*pts).count());
    }
    timing.submitting(*pts);
    if (auto error = submit(*pts, source, reset_cadence, repeat, plan, capture_revision, evidence, selected_at)) {
      if (starting) return RecordingFailure{*error, {}};
      return interrupt({{}, *error});
    }
    if (attempt_.live && last_pts_ != pts) {
      // Superseded before encoder admission. Do not anchor a new media
      // timeline or advance the refresh clock for a skipped input.
      if (first_input) timeline_ = {};
      return {};
    }
    if (starting) {
      // QSV can accept input without producing output. Keep the original
      // source clock and startup deadline, including on a static refresh.
      if (!first_accepted_) return {};
      {
        std::lock_guard lock(commands_.mutex);
        if (commands_.abandoned || (commands_.stop && commands_.stop->at <= *first_accepted_))
          return RecordingCancelled{};
      }
      if (*first_accepted_ >= *request_.first_frame_deadline)
        return RecordingFailure{failure("first_frame_timeout"), {}};
      if (request_.scope_gate && !request_.scope_gate->open() &&
          request_.scope_gate->cutoff().value_or(*first_accepted_) <= *first_accepted_) return RecordingCancelled{};
      trace_.accepted = *first_accepted_;
      trace_.phase = "capture";
      const auto origin = *timeline_.origin();
      attempt_.post(RecordingFirstFrame{video_->actual_spec(), origin, *first_accepted_, Point{origin}});
    } else if (resume_) {
      attempt_.post(RecordingPauseApplied{resume_->sequence, false, at, *pts, attempt_.generation});
      resume_.reset();
    }
    if (starting || reset_cadence) audio_.refresh_levels(timeline_);
    return {};
  }

  std::optional<Error> submit(Time pts, Time source, bool reset_cadence, bool repeat = false,
                              const std::optional<CastVideoPlan>& plan = {}, std::uint64_t capture_revision = 0,
                              const windows_cast::CaptureEvidence* evidence = nullptr, Point selected_at = {}) {
    const auto before = RecordingClock::now();
    auto submitted = video_->submit_frame(pts, repeat, plan, capture_revision, evidence);
    trace_.measure(true, before);
    if (!submitted) {
      if (video_->may_delay_output()) failed_input_ = FailedInput{source, submitted.error()};
      return submitted.error();
    }
    if (attempt_.live && submitted.value() == Point{}) return {};
    if (!first_accepted_)
      first_accepted_ = attempt_.live ? attempt_.live->first_idr_at() : std::optional{submitted.value()};
    if (writer_) writer_->note_video_pts(pts);
    last_pts_ = pts;
    committed_ = std::max(committed_, source + (attempt_.live ? 1us : 100ns));
    if (attempt_.live) {
      cadence_.committed(selected_at, submitted.value());
      return {};
    }
    // Local movies keep their own source-clock schedule.
    if (reset_cadence) next_slot_ = pts;
    const auto period = std::chrono::duration_cast<Time>(1s) /
                        static_cast<int>(request_.resolved.format.frame_rate);
    next_slot_ += period * ((pts - next_slot_) / period + 1);
    return {};
  }

  void write_available(Time through) {
    if (pcm_failure_) return;
    if (attempt_.live) {
      auto& sender = *attempt_.live;
      auto& mix = attempt_.mix;
      windows_cast::Mix::Ticket ticket;
      if (!inputs_->snapshot([&](auto mask, auto ids, Point at) {
            mix.update(sender, mask, ids, timeline_.elapsed(ticks(at)));
            ticket = mix.freeze(sender);
          })) return;
      // Consume even while suspended. Do not let old samples accumulate for
      // a new source generation. Keep commands and the picture lane responsive.
      for (int i = 0; i != 16; ++i) {
        (void)audio_.advance_silent_through(timeline_, through);
        auto batch = audio_.pull(timeline_, through, cast_max_audio_frames);
        if (!batch) {
          if (audio_.missing_sample()) pcm_failure_ = failure("recording_audio_continuity");
          return;
        }
        windows_cast::Mix::Packet packet;
        const auto capture_floor = recording_media::cast_capture_floor_us(timeline_, *batch);
        if (inputs_->submit(*batch, [&] { mix.begin(sender, ticket, *batch, capture_floor, packet); }) &&
            packet.generation) {
          windows_cast::Mix::convert(*batch, packet);
          (void)inputs_->submit(*batch, [&] { mix.commit(sender, packet); });
        }
        trace_.gaps(batch->gaps, timeline_);
        committed_ = std::max(committed_, batch->source_sample_end);
      }
      return;
    }
    for (int i = 0; i != 16; ++i) {
      if (auto error = writer_->pcm_error()) {
        pcm_failure_ = failure("recording_media_stalled", *error);
        return;
      }
      try {
        const auto cursor = audio_.advance_silent_through(timeline_, through);
        writer_->advance_silence(cursor);
        commit_silence(timeline_, through, cursor, committed_);
        const auto room = writer_->writable_frames();
        if (!room) return;
        auto batch = audio_.pull(timeline_, through, std::min<std::size_t>(room, 4096));
        if (!batch) {
          if (audio_.missing_sample()) pcm_failure_ = failure("recording_audio_continuity");
          return;
        }
        const auto end = batch->source_sample_end;
        auto gaps = std::move(batch->gaps);
        writer_->write(std::move(*batch));
        trace_.gaps(gaps, timeline_);
        committed_ = std::max(committed_, end);
      } catch (const std::exception& error) {
        pcm_failure_ = failure("recording_media_stalled", error.what());
        return;
      }
    }
  }

  void collect(Point now, Time through, bool finishing) {
    inputs_->pump(audio_, timeline_, now, through, finishing, [this](RecordingEvent event) {
      if (auto* fact = std::get_if<RecordingDiagnostic>(&event)) trace_.note(std::move(*fact));
      else attempt_.post(std::move(event));
    });
    if (first_accepted_) write_available(through);
  }

  std::optional<RecordingInterruption> pump_audio() {
    const auto now = RecordingClock::now();
    if (now < next_audio_) return {};
    next_audio_ = now + 10ms;
    const auto through = ticks(resume_ ? std::min(now, resume_->at) : now);
    collect(now, through, false);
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
    if (attempt_.live) {
      attempt_.live->close();
      if (first_accepted_) {
        const auto now = RecordingClock::now();
        attempt_.post(RecordingInterrupted{issue, now, now});
        install_cutoff({request_.attempt, RecordingStopReason::interrupted, now});
      }
      return RecordingFailure{issue.error, {}};
    }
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
    timeline_.stop(limited_cutoff(at, request_.scope_gate));
    trace_.note({.kind = Kind::effective_cutoff, .cutoff = Point{*timeline_.cutoff()}, .stop = stop});
    if (stop.version) attempt_.post(RecordingStopCutoffInstalled{stop.version});
    return *timeline_.cutoff();
  }

  RecordingEvent finish(RecordingStop stop) {
    trace_.finishing = RecordingClock::now();
    trace_.phase = "finish";
    trace_.note({.kind = Kind::backend_finish, .cutoff = stop.at, .stop = stop});
    if (request_.scope_gate) request_.scope_gate->close(stop.at);
    inputs_->close();
    video_->stop_ingress()();
    if (attempt_.live) {
      attempt_.live->close();
      install_cutoff(stop);
      video_->close_capture();
      if (auto error = video_->take_capture_failure()) return RecordingFailure{*error, {}};
      if (stop.reason == RecordingStopReason::display_changed ||
          stop.reason == RecordingStopReason::interrupted)
        return RecordingFailure{failure("cast_interrupted"), {}};
      return RecordingCancelled{};
    }
    if (limited_cutoff(ticks(stop.at), request_.scope_gate) <= ticks(*first_accepted_))
      return RecordingCancelled{};
    // Admit only frames already waiting at the cutoff, in source order. A
    // pending resume has no confirmed active interval and cannot add a tail.
    if (!failed_input_ && timeline_.recording()) {
      for (int i = 0; i < 3; ++i) {
        auto frame = video_->poll_frame();
        if (!frame) {
          cleanup(frame.error());
          break;
        }
        if (!frame.value() || ticks(*frame.value()) >= limited_cutoff(ticks(stop.at), request_.scope_gate)) break;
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
      const auto effective = limited_cutoff(cutoff, request_.scope_gate);
      if (effective < cutoff) {
        timeline_.stop(effective);
        cutoff = *timeline_.cutoff();
      }
      return cutoff > ticks(*first_accepted_) && timeline_.recorded_end(cutoff).has_value();
    };
    // AudioSources owns the bounded device tail. It may still contribute
    // enable/disable boundaries even if no track existed at the first frame.
    {
      for (;;) {
        if (!refresh_cutoff()) return RecordingCancelled{};
        collect(RecordingClock::now(), cutoff, true);
        if (pcm_failure_ || (!inputs_->pending() &&
            writer_->accepted_frames() >= audio_.target_frames(timeline_, cutoff))) break;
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
    MovieCandidate candidate(*output_);
    for (;;) {
      if (!refresh_cutoff()) return RecordingCancelled{};
      if (available < audio_.target_frames(timeline_, cutoff)) {
        writer_->retain_audio_prefix(available, timeline_);
        cutoff = *timeline_.cutoff();
      }
      const auto used = audio_.used_through(timeline_, cutoff);
      const auto duration = timeline_.elapsed(cutoff);
      const auto count = audio_.target_frames(timeline_, cutoff);
      if (duration < 100ns) return RecordingCancelled{};
      if (count > available) return RecordingFailure{failure("recording_audio_continuity"), {}};
      if (!candidate.reuse_or_discard(duration, count, used)) {
        const auto output = output_->prepare_trimmed_path();
        // A delayed interruption can invalidate the entire AAC pass, even
        // before its first packet. Do not fail a shorter, silent recording
        // on the basis of an obsolete track. Retry only a different layout
        // or duration, never the same failed candidate.
        const auto changed = [&] {
          if (!refresh_cutoff()) return true;
          return duration != timeline_.elapsed(cutoff) || used != audio_.used_through(timeline_, cutoff);
        };
        if (auto error = writer_->finish(output.toStdWString(), duration, count, used)) {
          if (changed()) {
            output_->discard_trimmed(output);
            continue;
          }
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
        if (auto error = verify_movie(output, actual, recording_media::tracks_for(used), duration)) {
          if (changed()) {
            output_->discard_trimmed(output);
            continue;
          }
          cleanup(*error);
          return RecordingFailure{*error, {}};
        }
        candidate.verified(output, duration, count, used);
      }

      // A newer stop must still be installed and acknowledged, even when a
      // pause or a recovered audio prefix leaves the effective movie unchanged.
      {
        std::lock_guard lock(commands_.mutex);
        if (commands_.abandoned) return RecordingCancelled{};
        if (commands_.stop && commands_.stop->version > stop.version) continue;
        if (limited_cutoff(cutoff, request_.scope_gate) < cutoff) continue;
        commands_.published = true;
      }
      trace_.note({.kind = Kind::effective_cutoff, .cutoff = Point{cutoff}, .stop = stop, .duration = duration});
      auto result = output_->publish(candidate.path());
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
      return RecordingReceipt{actual, duration, std::move(result.value()), interruption_,
                              {used.system, used.microphone}};
    }
  }

  Attempt& attempt_;
  const RecordingRequest& request_;
  Commands& commands_;
  WakeSignal wake_;
  recording_media::Timeline timeline_;
  recording_media::Audio audio_;
  std::optional<QtRecordingFile> output_;
  std::unique_ptr<WindowsRecordingVideo> video_;
  const std::shared_ptr<AudioSources>& inputs_;
  RecordingTrace trace_;
  bool pcm_reported_{}, summarized_{};
  std::unique_ptr<AudioWriter> writer_;
  std::optional<RecordingPauseCommand> resume_;
  std::optional<RecordingInterruption> interruption_;
  std::optional<Error> pcm_failure_;
  struct FailedInput {
    Time source;
    Error error;
  };
  std::optional<FailedInput> failed_input_;
  std::optional<Point> first_accepted_;
  std::optional<Time> last_pts_;
  Time next_slot_{};
  Time committed_{};
  Point next_audio_{};
  windows_cast::LiveCadence cadence_;
  std::uint64_t cadence_generation_{};
  windows_cast::CaptureAdmission admission_;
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

Resolution resolve_mode(RecordingQuery query, WindowsCaptureOptions options) {
  try {
    MediaRuntime runtime;
    // Device checks belong to explicit per-source commands, never to a format
    // change or selecting a rectangle.
    query.audio = {};
    return WindowsRecordingVideo::resolve(query, options);
  } catch (const std::exception& error) {
    return Resolution::failure(failure("recording_resolve", error.what()));
  } catch (...) {
    return Resolution::failure(failure("recording_resolve"));
  }
}

struct VideoQuery {
  std::optional<OperationId> id;
  std::shared_ptr<std::atomic_bool> cancelled;
  WindowsBorderlessAccess border{};
  void cancel() {
    if (cancelled) cancelled->store(true);
    id.reset();
    border = {};
  }
};

}  // namespace

struct WindowsRecordingPort::State {
  FileStorePort& files;
  const WindowsRecordingWindows* windows;
  QObject gui;
  WindowsCaptureOptions capture_options{};
  QThreadPool probes;
  QThreadPool access;
  std::function<WindowsBorderlessAccess()> prepare_borderless;
  ClientFactory client;
  std::shared_ptr<AudioSources> sources;
  RecordingAudioScope scope{};
  std::function<void()> display_changed;
  std::array<VideoQuery, 2> queries;
  std::mutex encoder;

  VideoQuery& query(RecordingTarget target) {
    return queries[target == RecordingTarget::cast ? 1 : 0];
  }

  std::shared_ptr<AudioSources> ensure_sources(RecordingAudioScope id) {
    // A new scope cannot dislodge an endpoint whose last driver call is
    // still in flight. close_audio_scope releases this slot on the GUI.
    if (sources) return id == scope ? sources : nullptr;
    if (!id || id <= scope) return {};
    scope = id;
    sources = std::make_shared<AudioSources>(id, [receiver = &gui](std::function<void()> run) {
      QMetaObject::invokeMethod(receiver, std::move(run), Qt::QueuedConnection);
    }, client);
    return sources;
  }

  QThreadPool recordings;
  std::shared_ptr<Attempt> current;

  State(FileStorePort& store, const WindowsRecordingWindows* protection) : files(store), windows(protection) {
    probes.setMaxThreadCount(1);
    access.setMaxThreadCount(1);
    recordings.setMaxThreadCount(1);
  }
  ~State() {
    if (current) {
      if (current->live) current->live->close();
      std::lock_guard lock(current->commands.mutex);
      current->commands.abandoned = true;
      current->commands.notify_locked();
    }
    if (sources) sources->close();
    for (auto& mode : queries) mode.cancel();
    probes.clear();
    recordings.waitForDone();
    probes.waitForDone();
    access.clear();
    access.waitForDone();
  }
};

WindowsRecordingPort::WindowsRecordingPort(FileStorePort& store, const WindowsRecordingWindows* windows,
    std::function<WindowsBorderlessAccess()> prepare_borderless, ClientFactory client)
    : state_(std::make_unique<State>(store, windows)) {
  state_->prepare_borderless = prepare_borderless ? std::move(prepare_borderless) : windows_prepare_borderless_access;
  state_->client = std::move(client);
}
WindowsRecordingPort::~WindowsRecordingPort() = default;

RecordingPortCapabilities WindowsRecordingPort::capabilities() const {
  return {{true, true}, true, state_->windows != nullptr};
}

void WindowsRecordingPort::set_capture_options(WindowsCaptureOptions options) {
  if (valid_windows_scrgb_gain(options.gain)) state_->capture_options = options;
}

void WindowsRecordingPort::resolve(RecordingQuery query, ResolveCompletion complete) {
  const auto options = state_->capture_options;
  auto& slot = state_->query(query.target);
  slot.cancel();
  slot.id = query.id;
  auto cancelled = slot.cancelled = std::make_shared<std::atomic_bool>(false);
  auto* state = state_.get();
  state->probes.start([query = std::move(query), complete = std::move(complete), state, cancelled, options] {
    if (cancelled->load()) return;
    std::unique_lock encoder(state->encoder);
    if (cancelled->load()) return;
    auto result = resolve_mode(query, options);
    encoder.unlock();
    if (cancelled->load()) return;
    const bool success = static_cast<bool>(result);
    auto deliver = [state, cancelled, complete, target = query.target, id = query.id, result = std::move(result)](
                       WindowsBorderlessAccess border) mutable {
      QMetaObject::invokeMethod(&state->gui,
          [state, cancelled, complete, target, id, result = std::move(result), border = std::move(border)]() mutable {
            if (cancelled->load()) return;
            state->query(target).border = std::move(border);
            const bool changed = !result && result.error().code == ErrorCode::display_configuration_changed;
            const auto refresh = state->display_changed;
            complete(id, std::move(result));
            if (changed && refresh && !cancelled->load()) refresh();
          }, Qt::QueuedConnection);
    };
    if (!success) return deliver({});
    // Neither target may overwrite the other's prepared access or cancellation.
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
  for (auto& slot : state_->queries)
    if (slot.id == id) slot.cancel();
}

void WindowsRecordingPort::set_display_changed_handler(std::function<void()> handler) {
  state_->display_changed = std::move(handler);
}

bool WindowsRecordingPort::set_audio_source(RecordingSourceCommand command, SourceHandler handler) {
  if (!command.scope || !command.scope_gate || command.scope_gate->scope != command.scope ||
      !command.scope_gate->open() || (command.enabled && !handler)) return false;
  if (state_->sources && command.scope < state_->scope) return false;
  if (command.enabled && !state_->client &&
      !WindowsRecordingSystemEvents::can_preview(command.display)) return false;
  auto inputs = state_->ensure_sources(command.scope);
  return inputs && inputs->set(std::move(command), std::move(handler));
}

bool WindowsRecordingPort::close_audio_scope(RecordingAudioScope scope, SourceReleased released) {
  if (state_->sources && state_->scope == scope) {
    state_->sources->close([state = state_.get(), scope, released = std::move(released)] {
      if (state->scope == scope) state->sources.reset();
      if (released) released();
    });
  } else if (released) {
    released();
  }
  return true;
}

void WindowsRecordingPort::start(RecordingRequest request, EventHandler events) {
  const auto options = state_->capture_options;
  if (!request.first_frame_deadline)
    request.first_frame_deadline = RecordingClock::now() + recording_first_frame_timeout;
  const auto id = request.attempt;
  const auto generation = state_->windows ? state_->windows->generation(id) : std::nullopt;
  auto& query = state_->query(request.resolved.target);
  auto border = query.id == request.capability_query ? query.border : WindowsBorderlessAccess{};
  for (auto& slot : state_->queries) slot.cancel();
  // Older silent callers carry no preview scope. Never infer permission to
  // capture audio from a Selection or from a static preference.
  const bool legacy = !request.scope_gate && !request.audio_scope;
  if (legacy) {
    request.audio_scope = request.attempt.value;
    request.scope_gate = std::make_shared<RecordingScopeGate>(request.audio_scope);
  }
  auto inputs = legacy ? nullptr : state_->ensure_sources(request.audio_scope);
  const bool eligible = legacy || bool(inputs);
  if (!inputs) inputs = std::make_shared<AudioSources>(request.audio_scope,
      [receiver = &state_->gui](std::function<void()> run) {
        QMetaObject::invokeMethod(receiver, std::move(run), Qt::QueuedConnection);
      });
  auto attempt = std::shared_ptr<Attempt>(new Attempt{
      std::move(request), std::move(events), generation, state_->gui, state_->files, {},
      std::move(border), std::move(inputs), options});
  if (attempt->request.cast) {
    attempt->live = std::make_shared<windows_cast::Sender>(attempt->request.cast);
    auto lost = [weak = std::weak_ptr<Attempt>(attempt)] {
      if (auto owner = weak.lock()) owner->lose_protection();
    };
    if (!generation || !state_->windows ||
        !state_->windows->begin_cast_protection(id, lost, attempt->request.audio_scope)) {
      lost();
    } else {
      auto probe = state_->windows->cast_probe(id);
      if (!probe) lost();
      else attempt->live->set_protection_probe(std::move(probe));
    }
  }
  state_->current = attempt;
  const auto weak = std::weak_ptr<Attempt>(attempt);
  attempt->bound = eligible && attempt->inputs->bind(attempt->request, [weak] {
    if (auto owner = weak.lock(); owner && owner->live) owner->mix.revoke(*owner->live);
  }, [weak] {
    if (auto owner = weak.lock()) {
      if (auto wake = owner->audio_wake.load()) wake->notify();
    }
  });
  state_->recordings.start([attempt, state = state_.get()] {
    std::unique_lock encoder(state->encoder);
    auto outcome = record(*attempt);
    encoder.unlock();
    if (attempt->live) attempt->live->close();
    for (auto& fact : attempt->inputs->finish_media()) attempt->post(std::move(fact));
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
    // The outcome and source retirement are two independent GUI barriers.
    // Never join a stalled endpoint on the GUI thread.
    attempt->inputs->close([weak = std::weak_ptr<Attempt>(attempt)] {
      if (const auto active = weak.lock()) active->barrier(active->joined);
    });
  });
}

void WindowsRecordingPort::stop_or_cancel(RecordingStop stop) {
  const auto& current = state_->current;
  if (!current || current->request.attempt != stop.attempt) return;
  if (stop.reason != RecordingStopReason::startup_timeout) {
    if (current->request.scope_gate) current->request.scope_gate->close(stop.at);
    if (current->live) current->live->close();
    current->inputs->close();
  }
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
  if (current->live && command.paused) current->live->pause();
  commands.pause = command;
  commands.notify_locked();
  return true;
}

}  // namespace hdrshot

#include "platform/qt/qt_session_diagnostics_port.hpp"
#include "platform/qt/cast_trace_fields.hpp"
#include "application/recording_diagnostics.hpp"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRegularExpression>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <string_view>
#include <vector>
#include <utility>

namespace hdrshot {
namespace {
Error log_error(const char* reason) {
  return {ErrorCode::path_not_writable, "QtSessionDiagnosticsPort",
          Retryability::after_user_action, {{"reason", reason}}};
}

// Fixed-size, single-line tokens only: never persist paths, free-form context,
// pixel data or annotation text even if a caller accidentally supplies them.
QByteArray token(const std::string& value, int limit = 64) {
  auto text = QString::fromStdString(value).left(limit);
  text.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.:+-]")),
               QStringLiteral("_"));
  return text.isEmpty() ? QByteArray("unknown") : text.toLatin1();
}
std::string field(const DiagnosticEvent& event, const char* key) {
  const auto it = event.safe_context.find(key);
  return it == event.safe_context.end() ? std::string{} : it->second;
}
QByteArray now() {
  return QDateTime::currentDateTime().toString(
      QStringLiteral("yyyy-MM-ddTHH:mm:ss.zzz")).toLatin1();
}
// Native codes have integer semantics. Reject partial parses, whitespace,
// exponents and overflow instead of coercing arbitrary context to a code.
template<class Integer>
std::optional<Integer> native_integer(const std::string& text) {
  if (text.empty() || text.size() > 20) return {};
  Integer value{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return {};
  return value;
}
QByteArray cast_fields_for_log(const DiagnosticEvent& event) {
  QByteArray line;
  const auto append = [&](const char* key) {
    if (const auto n = native_integer<std::uint64_t>(field(event, key))) {
      line += ' ';
      line += key;
      line += '=';
      line += QByteArray::number(static_cast<qulonglong>(*n));
    }
  };
  for (const auto* key : {"sec", "span_ms", "missing", "log_lost"}) append(key);
  if (event.stage == "wire") {
    for (const auto* key : cast_fields::wire) append(key);
  } else {
    const bool tx = event.stage == "tx";
    if (tx) {
      append("wire_state");
      append("wire_gap");
      append("wire_invalid");
      append("wire_sec");
      append("wire_lag_ms");
    } else {
      for (const auto* key : {"width", "height", "bits", "generation", "suspended", "await_key"}) append(key);
    }
    const auto end = tx ? cast_fields::rx_begin : cast_fields::native_count;
    for (std::size_t i = tx ? 0 : cast_fields::rx_begin; i < end; ++i)
      append(cast_fields::native[i]);
  }
  return line;
}

bool recording_publish(const DiagnosticEvent& event) {
  return event.subsystem == "recording" && field(event, "operation") == "publish";
}
QByteArray native_fields(const DiagnosticEvent& event) {
  QByteArray out;
  if (const auto code = native_integer<std::uint32_t>(field(event, "hresult"))) {
    out += " hresult=0x" + QByteArray::number(*code, 16).rightJustified(8, '0').toUpper();
  }
  auto value = field(event, "nativeCode");
  if (event.subsystem == "recording" && field(event, "nativeDomain") == "OSStatus") {
    if (const auto code = native_integer<std::int32_t>(value))
      out += " nativeCode=" + QByteArray::number(*code);
    return out;
  }
  if (recording_publish(event) && value.empty()) value = field(event, "native_error");
#ifdef _WIN32
  // QtRecordingFile historically stored the DWORD as a signed int.
  if (recording_publish(event) || (event.subsystem == "recording" &&
      (field(event, "nativeDomain") == "Win32" || field(event, "api") == "MoveFileExW"))) {
    if (const auto code = native_integer<std::uint32_t>(value))
      out += " nativeCode=" + QByteArray::number(*code);
    else if (const auto legacy = native_integer<std::int32_t>(value))
      out += " nativeCode=" + QByteArray::number(static_cast<std::uint32_t>(*legacy));
    return out;
  }
#endif
  if (const auto code = native_integer<std::int64_t>(value))
    out += " nativeCode=" + QByteArray::number(static_cast<qlonglong>(*code));
  return out;
}
bool owned_log(const QFileInfo& info) {
  static const QRegularExpression pattern(
      QStringLiteral("^runtime-[0-9]{8}-[0-9]{6}-[0-9]{3}(?:-[0-9]+)?\\.log$"));
  return info.isFile() && !info.isSymLink() &&
      (info.fileName() == QStringLiteral("runtime.jsonl") ||
       pattern.match(info.fileName()).hasMatch());
}

bool recording_reason(std::string_view value) {
  // Recording errors may also contain device names and localized text.
  // Even a syntactically valid token is not necessarily a reason code.
  static constexpr std::string_view allowed[]{
      "packet_unreadable", "packet_not_ready", "packet_format", "packet_time", "pcm_copy",
      "nonfinite", "device_position", "clock_delta", "future_clock", "clock_regression",
      "ingress_full", "pcm_rejected", "source_timeout", "microphone_input", "system_audio_input",
      "microphone_permission_denied", "microphone_permission_required", "source_resumed",
      "gap_expired", "gap_capacity", "gap_final", "source_unavailable", "source_available",
      "diagnostics_omitted", "candidate_clock", "candidate_pixel_format", "vt_first_status",
      "vt_first_dropped", "vt_first_not_ready", "vt_first_pts", "vt_first_non_sync",
      "writer_first_append", "vt_first_timeout", "startup_snapshot_output", "window_exclusion",
      "recording_audio_continuity", "recording_media_stalled", "recording_audio_finalize",
      "stream_stop", "stream_stop_timeout", "stream_output_remove", "hevc_drain",
      "recording_audio_queue", "recording_first_sync", "recording_first_frame_mismatch",
      "recording_receipt_mismatch", "first_frame_timeout", "display_changed", "display_filter",
      "display_lookup", "display_scale_changed", "hardware_hevc_unavailable", "hevc_open",
      "hevc_output", "hevc_submit", "metal_conversion", "metal_setup", "mp4_trim",
      "mp4_trim_duration", "mp4_verify", "screen_capture", "screen_stream_stopped", "stream_output",
      "stream_start", "writer_open", "writer_append", "writer_finish", "recording_finalize",
      "recording_pause", "recording_resolve", "recording_resume_frame", "recording_verify",
      "recording_write", "selection_out_of_bounds", "selection_too_small", "codec", "duration", "open",
      // Fixed stage codes from windows_recording_video.cpp. Its detail field is free-form.
      "capture_arrival", "capture_closed", "capture_frame", "capture_start", "capture_target_closed",
      "capture_texture", "chroma_444", "current_format", "display_size", "encode_frame", "encoder_drain",
      "intel_hevc_unavailable", "invalid_frame", "video_finalize", "video_no_samples", "video_open",
      "video_write", "display_range", "wasapi", "data_discontinuity", "first_packet_timeout", "video_submit", "media_wait",
      "publish", "audio_render",
      "wgc_unmatched", "wgc_unavailable", "wgc_denied", "wgc_async", "wgc_timeout", "wgc_access_error",
      "wgc_set_error", "wgc_read_error", "wgc_border_on", "wgc_border_off"};
  return std::ranges::find(allowed, value) != std::end(allowed) ||
      (!value.empty() && std::ranges::find(recording_source_log::reasons, value) !=
          std::end(recording_source_log::reasons));
}

bool recording_api(std::string_view value) {
  static constexpr std::string_view allowed[]{
      "com_initialize", "enumerator", "default_device", "capture_activate", "mix_format",
      "format_support", "capture_initialize", "capture_service", "device_period", "capture_size",
      "render_activate", "render_initialize", "render_size", "render_service", "render_start",
      "capture_start", "render_padding", "render_get_buffer", "render_release_buffer",
      "capture_get_buffer", "capture_release_buffer", "capture_stop", "render_stop",
      "GraphicsCaptureSession.IsBorderRequired.set", "GraphicsCaptureSession.IsBorderRequired.get",
      "GraphicsCaptureAccess.GetActivationFactory", "GraphicsCaptureAccess.RequestAccessAsync",
      "GraphicsCaptureAccess.wait_for", "GraphicsCaptureAccess.GetResults", "GraphicsCaptureAccess.Cancel",
      "MFCreateSourceReaderFromURL", "IMFSourceReader.GetPresentationAttribute",
      "IMFSourceReader.SetStreamSelection", "IMFSourceReader.GetNativeMediaType", "IMFSourceReader.ReadSample",
      "IMFAttributes.GetGUID", "MFGetAttributeSize", "IMFAttributes.GetBlob", "IMFAttributes.GetUINT32",
      "IMFSample.GetTotalLength", "MoveFileExW"};
  return std::ranges::find(allowed, value) != std::end(allowed) ||
      (!value.empty() && std::ranges::find(recording_source_log::apis, value) !=
          std::end(recording_source_log::apis));
}

QByteArray recording_token(std::string_view value, std::initializer_list<std::string_view> allowed) {
  if (std::ranges::find(allowed, value) == allowed.end()) return "unknown";
  return QByteArray(value.data(), static_cast<qsizetype>(value.size()));
}

QByteArray error_token(const DiagnosticEvent& event) {
  if (event.subsystem != "recording") return token(event.error_code);
  return recording_token(event.error_code, {
      "invalid_input", "object_not_found", "precondition_failed", "invalid_color_contract",
      "metadata_conflict", "png_encoding_failed", "ultra_hdr_encoding_failed", "unsupported_encoding",
      "clipboard_rejected", "path_already_exists", "path_not_writable", "storage_full", "dialog_failed",
      "settings_corrupt", "hotkey_conflict", "permission_denied", "state_inconsistent", "capture_failed",
      "presenter_failed", "operation_cancelled", "display_configuration_changed", "unsupported_pixel_format",
      "font_unavailable"});
}

QByteArray recording_fields(const DiagnosticEvent& event) {
  QByteArray out;
  const auto source = field(event, "source");
  if (source == "system" || source == "microphone")
    out += " source=" + QByteArray::fromStdString(source);
  const auto reason = field(event, "reason");
  if (recording_reason(reason)) out += " reason=" + QByteArray::fromStdString(reason);
  auto domain = field(event, "nativeDomain");
  auto api = field(event, "api");
#ifdef _WIN32
  if ((recording_publish(event) || api == "MoveFileExW") &&
      (event.safe_context.contains("nativeCode") || event.safe_context.contains("native_error"))) {
    domain = "Win32";
    api = "MoveFileExW";
  }
#endif
  if (domain == "Win32" || domain == "OSStatus" || domain == "NSOSStatusErrorDomain" || domain == "NSPOSIXErrorDomain" ||
      domain == "NSCocoaErrorDomain" || domain == "SCStreamErrorDomain" || domain == "AVFoundationErrorDomain")
    out += " nativeDomain=" + QByteArray::fromStdString(domain);
  const auto phase = field(event, "phase");
  if (phase == "probe" || phase == "startup" || phase == "capture" || phase == "finish" || phase == "publish" ||
      std::ranges::find(recording_source_log::stages, phase) != std::end(recording_source_log::stages))
    out += " phase=" + QByteArray::fromStdString(phase);
  if (recording_api(api)) out += " api=" + QByteArray::fromStdString(api);
  const auto add_unsigned = [&](const char* key) {
    if (const auto n = native_integer<std::uint64_t>(field(event, key)))
      out += QByteArray(" ") + key + '=' + QByteArray::number(static_cast<qulonglong>(*n));
  };
  add_unsigned("seq");
  add_unsigned("firstFaultSeq");
  for (const char* key : {"observedNs", "observed", "expected", "limit", "cutoffNs", "pauseNs", "qpcDeltaNs"}) {
    if (const auto n = native_integer<std::int64_t>(field(event, key)))
      out += QByteArray(" ") + key + '=' + QByteArray::number(static_cast<qlonglong>(*n));
  }
  for (const char* key : {"firstFrame", "endFrame", "count", "version", "dropped", "generation",
                          "scope", "sourceOperation", "sourceGeneration", "sourceInstance", "sourceSeq",
                          "prevPosition", "position", "queuedPackets", "maxPackets", "queuedFrames", "maxFrames"})
    add_unsigned(key);
  for (const char* key : {"deviceMatch", "aggregate", "formatValid", "authorized", "exception"}) {
    const auto value = field(event, key);
    if (value == "0" || value == "1") out += QByteArray(" ") + key + '=' + value.front();
  }
  for (const char* key : {"flags", "prevFrames", "frames", "rateHz", "captureCapacityFrames", "renderCapacityFrames"}) {
    if (const auto n = native_integer<std::uint32_t>(field(event, key)))
      out += QByteArray(" ") + key + '=' + QByteArray::number(*n);
  }
  for (const char* key : {"durationNs", "pollTargetNs", "pollIntervalNs", "sourceNs"}) {
    if (const auto n = native_integer<std::int64_t>(field(event, key)); n && *n >= 0)
      out += QByteArray(" ") + key + '=' + QByteArray::number(static_cast<qlonglong>(*n));
  }
  if (field(event, "incomplete") == "1") out += " incomplete=1";
  return out;
}

QByteArray general_fields(const DiagnosticEvent& event) {
  QByteArray out;
  // Numeric allowlist: arbitrary context never becomes user text in a log.
  static const std::vector<std::string> numbers{
      "displayId", "displayCount", "width", "height", "x", "y",
      "logicalWidth", "logicalHeight", "scale", "currentEDR", "potentialEDR",
      "stride", "bitmapInfo", "bitsPerComponent", "bitsPerPixel", "elapsedMs",
      "diffuseWhite", "precision", "quality", "dimFactor", "uiWhite",
      "borderWidth", "maximumLinear", "maxCLL", "maxFALL",
      "linearizationPasses", "sourceBytes", "contentBuilds", "contentCacheHits", "composedPixels", "cleanBytes",
      "clippedPixels", "clippedChannels", "encodeMs", "publishMs", "queuedMs", "pending", "received", "epoch", "generation", "batchElapsedMs", "sinceProgressMs"};
  static const std::vector<std::string> codes{
      "source", "api", "nativeDomain", "requestedSpace", "returnedSpace", "requestedFormat", "preset", "osVersion",
      "format", "range", "transfer", "surface", "reason", "opaque", "cursor", "sourceStorage"};
  for (const auto& key : numbers) {
    const auto it = event.safe_context.find(key);
    if (it == event.safe_context.end() || it->second.size() > 32) continue;
    bool ok = false;
    const auto v = QString::fromStdString(it->second).toDouble(&ok);
    if (ok && std::isfinite(v))
      out += ' ' + QByteArray::fromStdString(key) + '=' + token(it->second, 32);
  }
  for (const auto& key : codes) {
    const auto it = event.safe_context.find(key);
    if (it == event.safe_context.end()) continue;
    const auto& value = it->second;
    if (!value.empty() && value.size() <= 64 &&
        value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
            std::string::npos)
      out += ' ' + QByteArray::fromStdString(key) + '=' + QByteArray::fromStdString(value);
  }
  return out;
}

QByteArray detailed_fields(const DiagnosticEvent& event) {
  auto out = event.subsystem == "recording" ? recording_fields(event) : general_fields(event);
  if (event.error_origin) {
    const auto location = *event.error_origin;
    std::string file(location.file_name());
    std::replace(file.begin(), file.end(), '\\', '/'); // MSVC source locations.
    std::string relative;
    for (const auto* root : {"/src/", "/tools/", "/tests/"}) {
      const auto pos = file.rfind(root);
      if (pos != std::string::npos) { relative = file.substr(pos + 1); break; }
    }
    if (!relative.empty()) {
      out += " at=" + QByteArray::fromStdString(relative) + ':' +
          QByteArray::number(location.line()) + " function=" + token(location.function_name(), 240);
    }
  }
  return native_fields(event) + out;
}
}  // namespace

QtSessionDiagnosticsPort::QtSessionDiagnosticsPort(std::string directory)
    : directory_(std::move(directory)) {}

const char* QtSessionDiagnosticsPort::write_line(const QByteArray& line) {
  if (!file_->isOpen() || file_->write(line) != line.size()) return "write_failed";
  return file_->flush() ? nullptr : "flush_failed";
}

Result<DiagnosticReceipt, Error> QtSessionDiagnosticsPort::append(const QByteArray& line) {
  if (cast_writing_) {
    if (deferred_.size() + line.size() > 64 * 1024) {
      ++lost_;
      return Result<DiagnosticReceipt, Error>::failure(log_error("write_queue_full"));
    }
    deferred_ += line;
    ++deferred_count_;
    return Result<DiagnosticReceipt, Error>::success({++sequence_, true});
  }
  // A failed deferred write can include the marker that disabled detailed
  // logging. Report that loss even if no further cast interval is published.
  const auto* error = lost_ ? write_line(now() + " logging lost=" +
      QByteArray::number(static_cast<qulonglong>(lost_)) + '\n' + line) : write_line(line);
  if (error) return Result<DiagnosticReceipt, Error>::failure(log_error(error));
  lost_ = 0;
  return Result<DiagnosticReceipt, Error>::success({++sequence_});
}

Result<DiagnosticReceipt, Error> QtSessionDiagnosticsPort::append_cast(
    QByteArray line, QMutexLocker<QMutex>& lock) {
  if (cast_writing_) return Result<DiagnosticReceipt, Error>::failure(log_error("write_busy"));
  // Admission, epoch checks, and the mode marker's position in the stream are
  // atomic. Only the background consumer touches QFile until the FIFO drains.
  const auto receipt = ++sequence_;
  cast_writing_ = true;
  const char* status = nullptr;
  std::uint64_t pending{};
  for (;;) {
    if (lost_) {
      line.prepend(now() + " logging lost=" + QByteArray::number(static_cast<qulonglong>(lost_)) + '\n');
    }
    const auto reported = std::exchange(lost_, 0);
    lock.unlock();
    const char* error = write_line(line);
    lock.relock();
    if (!pending) status = error;
    if (error) lost_ += pending + reported;
    if (deferred_.isEmpty()) break;
    line.clear();
    line.swap(deferred_);
    pending = std::exchange(deferred_count_, 0);
  }
  cast_writing_ = false;
  if (status) return Result<DiagnosticReceipt, Error>::failure(log_error(status));
  return Result<DiagnosticReceipt, Error>::success({receipt});
}

Result<DiagnosticReceipt, Error> QtSessionDiagnosticsPort::start(
    const std::string& build, const std::string& platform) {
  const QMutexLocker lock(&mutex_);
  if (cast_writing_ || file_->isOpen() || directory_.empty()) {
    return Result<DiagnosticReceipt, Error>::failure(log_error("invalid_start"));
  }
  const QDir directory(QString::fromStdString(directory_));
  if (!QDir().mkpath(directory.absolutePath())) {
    return Result<DiagnosticReceipt, Error>::failure(log_error("directory_unavailable"));
  }
  const auto stem = QStringLiteral("runtime-") + QDateTime::currentDateTime().toString(
      QStringLiteral("yyyyMMdd-HHmmss-zzz"));
  static std::atomic_uint64_t launch_sequence{};
  for (int collision = 0; collision < 1000; ++collision) {
    const auto suffix = QStringLiteral("-%1").arg(
        static_cast<qulonglong>(launch_sequence.fetch_add(1)), 6, 10, QLatin1Char('0'));
    file_->setFileName(directory.filePath(stem + suffix + QStringLiteral(".log")));
    if (file_->open(QIODevice::WriteOnly | QIODevice::NewOnly)) break;
    if (!QFileInfo::exists(file_->fileName())) {
      return Result<DiagnosticReceipt, Error>::failure(log_error("create_failed"));
    }
  }
  if (!file_->isOpen()) {
    return Result<DiagnosticReceipt, Error>::failure(log_error("name_exhausted"));
  }
  file_name_ = file_->fileName().toStdString();
  const auto started = append(now() + " start SeriousShot build=" + token(build) +
                              " platform=" + token(platform) + '\n');
  if (!started) {
    file_->close();
    (void)file_->remove();  // Only the failed new file; all previous logs stay.
    return started;
  }

  // Pin the current file even if the wall clock moved backwards. Of the
  // previous owned logs keep the most recently written one. Never follow links.
  bool kept_previous = false;
  auto previous = directory.entryInfoList(QDir::Files | QDir::NoSymLinks);
  std::sort(previous.begin(), previous.end(), [](const QFileInfo& a, const QFileInfo& b) {
    const bool legacy_a = a.fileName() == QStringLiteral("runtime.jsonl");
    const bool legacy_b = b.fileName() == QStringLiteral("runtime.jsonl");
    if (legacy_a != legacy_b) return !legacy_a;
    return a.lastModified() == b.lastModified() ? a.fileName() > b.fileName() :
        a.lastModified() > b.lastModified();
  });
  for (const auto& info : previous) {
    if (!owned_log(info) || info.absoluteFilePath() == QFileInfo(*file_).absoluteFilePath()) continue;
    if (!kept_previous) { kept_previous = true; continue; }
    if (!QFile::remove(info.absoluteFilePath())) {
      return Result<DiagnosticReceipt, Error>::failure(log_error("cleanup_failed"));
    }
  }
  return started;
}

Result<DiagnosticReceipt, Error> QtSessionDiagnosticsPort::record(const DiagnosticEvent& event) {
  QMutexLocker lock(&mutex_);
  if (event.subsystem == "cast") {
    // Recheck after taking the same lock as set_detailed_logging. No fallback to
    // general_fields, command, error source location or any user-supplied text.
    if (!detailed_ || !event.detail_only || event.operation_id.value != detail_revision_->load() ||
        (event.stage != "tx" && event.stage != "rx" && event.stage != "wire") ||
        (event.outcome != "second" && event.outcome != "tail"))
      return Result<DiagnosticReceipt, Error>::success({sequence_});
    return append_cast(now() + " cast." + QByteArray::fromStdString(event.stage) +
                  ' ' + QByteArray::fromStdString(event.outcome) + " attempt=" +
                  QByteArray::number(static_cast<qulonglong>(event.session_id.value)) +
                  " epoch=" + QByteArray::number(static_cast<qulonglong>(event.operation_id.value)) +
                  cast_fields_for_log(event) + '\n', lock);
  }
  if (!detailed_ && event.detail_only) return Result<DiagnosticReceipt, Error>::success({sequence_});
  const bool export_result = event.subsystem == "export" && event.stage == "complete" &&
      (event.outcome == "success" || event.outcome == "failure" || event.outcome == "cancelled");
  if (!detailed_ && !export_result && event.outcome != "failure") {
    return Result<DiagnosticReceipt, Error>::success({sequence_});
  }
  QByteArray line = now() + ' ';
  if (detailed_) {
    line += "session=" + QByteArray::number(event.session_id.value) +
        " op=" + QByteArray::number(event.operation_id.value) + ' ';
    if (event.subsystem == "recording") {
      line += "recording." + recording_token(event.stage, {
          "probe", "start", "fault", "recovered", "gap", "cleanup", "summary", "backend_stop",
          "backend_failure", "backend_finish", "effective_cutoff", "cutoff_installed", "stop", "provisional",
          "interruption", "result", "source"}) + ' ' + recording_token(event.outcome, {
          "requested", "observed", "available", "submitted", "failure", "user", "startup_timeout",
          "display_changed", "interrupted", "quit", "partial", "saved", "failed",
          "publish_failed_retained", "recovery_path", "cancelled", "active", "first_packet"});
    } else {
      line += token(event.subsystem) + '.' + token(event.stage) + ' ' +
          token(event.outcome) + " command=" + token(event.command, 24) +
          " bytes=" + QByteArray::number(event.bytes);
    }
    if (!event.error_code.empty()) line += " code=" + error_token(event);
    return append(line + detailed_fields(event) + '\n');
  }
  if (export_result) {
    const auto format = field(event, "format");
    const auto range = field(event, "range");
    bool valid_ms = false;
    const auto ms = QString::fromStdString(field(event, "elapsedMs")).toULongLong(&valid_ms);
    line += token(event.command, 16) + ' ' +
        (format == "PNG" || format == "JPEG" ? QByteArray::fromStdString(format) : QByteArray("unknown")) + ' ' +
        (range == "HDR" || range == "SDR" ? QByteArray::fromStdString(range) : QByteArray("unknown")) + ' ' +
        (valid_ms ? QByteArray::number(ms) + "ms" : QByteArray("unknown")) + ' ';
  } else {
    line += token(event.subsystem, 24) + ' ';
  }
  line += event.outcome == "success" ? QByteArray("ok") : token(event.outcome, 12);
  if (event.outcome == "failure") {
    line += " code=" + error_token(event);
    const auto reason = field(event, "reason");
    // Stable reason-code tokens only, not OS error descriptions or user text.
    if ((event.subsystem != "recording" || recording_reason(reason)) && !reason.empty() && reason.size() <= 64 &&
        reason.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos)
      line += " reason=" + QByteArray::fromStdString(reason);
    line += native_fields(event);
  }
  return append(line + '\n');
}

std::string QtSessionDiagnosticsPort::exact_path() const {
  const QMutexLocker lock(&mutex_);
  return file_name_;
}

void QtSessionDiagnosticsPort::set_detailed_logging(bool enabled) {
  const QMutexLocker lock(&mutex_);
  if (detailed_ == enabled) return;
  detailed_ = enabled;
  detail_revision_->fetch_add(1, std::memory_order_release);
  if (cast_writing_ || file_->isOpen())
    (void)append(now() + " logging mode=" + (enabled ? "detailed\n" : "simple\n"));
}

bool QtSessionDiagnosticsPort::detailed_logging() const {
  return (detail_revision_->load(std::memory_order_acquire) & 1) != 0;
}
}  // namespace hdrshot

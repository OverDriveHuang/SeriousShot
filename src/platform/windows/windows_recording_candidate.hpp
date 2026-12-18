#pragma once

#include "application/recording_media.hpp"
#include "platform/qt/qt_recording_file.hpp"

namespace hdrshot::windows_recording {

// Scoped to one finalization. The staged HEVC, PCM, track layout and resolved
// output format are fixed before entering the loop. Only these two inputs to
// AudioWriter::finish can change when a newer stop is installed.
class MovieCandidate {
 public:
  explicit MovieCandidate(QtRecordingFile& file) : file_(file) {}

  [[nodiscard]] bool reuse_or_discard(recording_media::Time duration, recording_media::FrameIndex frames) {
    if (path_.isEmpty()) return false;
    if (duration == duration_ && frames == frames_) return true;

    // The writer and verifier have both closed the obsolete movie. Even if
    // deletion is denied, never publish it or truncate it on the next attempt.
    file_.discard_trimmed(path_);
    path_.clear();
    return false;
  }

  void verified(const QString& path, recording_media::Time duration, recording_media::FrameIndex frames) {
    path_ = path;
    duration_ = duration;
    frames_ = frames;
  }

  const QString& path() const { return path_; }

 private:
  QtRecordingFile& file_;
  QString path_;
  recording_media::Time duration_{};
  recording_media::FrameIndex frames_{};
};

}  // namespace hdrshot::windows_recording

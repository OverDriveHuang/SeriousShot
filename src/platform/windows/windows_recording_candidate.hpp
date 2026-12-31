#pragma once

#include "application/recording_media.hpp"
#include "platform/qt/qt_recording_file.hpp"

namespace hdrshot::windows_recording {

// The same rounded frame count can represent different active sources at an
// earlier stop. Never publish a movie verified for another track layout.
class MovieCandidate {
 public:
  explicit MovieCandidate(QtRecordingFile& file) : file_(file) {}

  [[nodiscard]] bool reuse_or_discard(recording_media::Time duration, recording_media::FrameIndex frames,
                                      recording_media::Selection used = {}) {
    if (path_.isEmpty()) return false;
    if (duration == duration_ && frames == frames_ && used == used_) return true;

    // The writer and verifier have both closed the obsolete movie. Even if
    // deletion is denied, never publish it or truncate it on the next attempt.
    file_.discard_trimmed(path_);
    path_.clear();
    return false;
  }

  void verified(const QString& path, recording_media::Time duration, recording_media::FrameIndex frames,
                recording_media::Selection used = {}) {
    path_ = path;
    duration_ = duration;
    frames_ = frames;
    used_ = used;
  }

  const QString& path() const { return path_; }

 private:
  QtRecordingFile& file_;
  QString path_;
  recording_media::Time duration_{};
  recording_media::FrameIndex frames_{};
  recording_media::Selection used_{};
};

}  // namespace hdrshot::windows_recording

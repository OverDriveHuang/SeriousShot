#pragma once

#include <QByteArray>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>

namespace hdrshot::windows_cast {

// The GUI owns lifetime and feeds PCM. The render thread only calls decoded().
class Audio {
 public:
  Audio();
  // A driver runs on the worker until the stop event is signalled. Pull returns
  // the number of frames copied and pads the rest with silence. Tests inject a
  // memory driver, so they never instantiate a real output endpoint.
  using Pull = std::function<unsigned(void* output, unsigned frames)>;
  using Driver = std::function<bool(void* stop_event, const Pull&)>;
  // The endpoint may be preempted between filling and publishing a buffer.
  // Tests exercise that gap without opening an output device.
  using Submit = std::function<unsigned(void*, unsigned, unsigned, std::chrono::microseconds,
                                        const std::function<void()>&)>;
  using Endpoint = std::function<bool(void* stop_event, const Submit&)>;
  using Clock = std::chrono::steady_clock;
  using Now = std::function<Clock::time_point()>;
  explicit Audio(Driver driver);
  Audio(Driver driver, Now now);
  Audio(Endpoint endpoint, Now now);
  ~Audio();
  Audio(const Audio&) = delete;
  Audio& operator=(const Audio&) = delete;

  // Revoke immediately. The receiver joins this thread away from the GUI
  // before releasing the hidden surface. No output is permitted afterwards.
  [[nodiscard]] std::thread retire();

  // A negative PTS arms buffering before the first video key arrives.
  void schedule(qint64 pts_us, Clock::time_point due, bool follow_audible_clock = false);
  void decoded(qint64 pts_us, Clock::time_point adjusted = {});
  [[nodiscard]] bool push(qint64 pts_us, const QByteArray& stereo_s16le_48000);
  void mute(bool muted);
  // Discard a superseded mix and any driver padding without changing local
  // mute. Only a new video generation invalidates the common playout anchor.
  void clear_mix(bool new_generation);
  // For a continuous source only. Refusal synchronously revokes the old mix.
  [[nodiscard]] bool switch_mix(qint64 cut_us);
  [[nodiscard]] bool healthy() const;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
  std::thread worker_;
  bool request_locked();
};

}  // namespace hdrshot::windows_cast

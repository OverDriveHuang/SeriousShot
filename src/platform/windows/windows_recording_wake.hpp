#pragma once

#include "ports/recording_port.hpp"

#include <memory>
#include <optional>

namespace hdrshot::windows_recording {

// One recording attempt, one waiting worker. Callback copies keep the handles
// alive. Notifications coalesce, so recheck all queues and commands on wake.
class WakeSignal final {
 public:
  WakeSignal();
  void notify() const noexcept;
  void wait(std::optional<RecordingClock::time_point> deadline) const;

 private:
  struct State;
  std::shared_ptr<State> state_;
};

}  // namespace hdrshot::windows_recording

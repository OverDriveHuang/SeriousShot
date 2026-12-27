#include "platform/windows/windows_frame_feedback.hpp"
#include "test_support.hpp"

using namespace hdrshot;

namespace {
void recovery_requires_a_committed_frame() {
  WindowsFrameFeedback events;
  HDRSHOT_CHECK(!events.finish(events.begin(), true));  // no idle notifications
  const auto failure = events.begin();
  HDRSHOT_CHECK(events.finish(failure, false));
  HDRSHOT_CHECK(!events.accept(failure, true));
  HDRSHOT_CHECK(events.accept(failure, false));
  HDRSHOT_CHECK(!events.accept(failure, false));
  const auto retry = events.begin();
  HDRSHOT_CHECK(!events.accept(retry, true));
  HDRSHOT_CHECK(events.finish(retry, true));
  HDRSHOT_CHECK(events.accept(retry, true));
  HDRSHOT_CHECK(!events.accept(retry, true));
  HDRSHOT_CHECK(!events.finish(events.begin(), true));
}
void delayed_events_cannot_clear_a_newer_failure() {
  WindowsFrameFeedback events;
  events.rejected();
  const auto late = events.begin();
  HDRSHOT_CHECK(events.finish(late, true));
  events.rejected();
  HDRSHOT_CHECK(!events.accept(late, true));
  const auto pending = events.begin();
  const auto failure = events.begin();
  HDRSHOT_CHECK(!events.finish(pending, true));
  HDRSHOT_CHECK(events.finish(failure, false));
  const auto retry = events.begin();
  HDRSHOT_CHECK(!events.accept(failure, false));
  HDRSHOT_CHECK(events.finish(retry, true));
  HDRSHOT_CHECK(events.accept(retry, true));
}
void a_new_target_needs_its_own_success() {
  WindowsFrameFeedback first, second;
  first.rejected();
  const auto frame = first.begin();
  HDRSHOT_CHECK(first.finish(frame, true));
  first.invalidate();  // monitor change before Qt consumes the completion
  HDRSHOT_CHECK(!first.accept(frame, true));
  HDRSHOT_CHECK(!second.finish(second.begin(), true));
  const auto old = first.begin();
  first.invalidate();  // surface destroyed during rendering
  HDRSHOT_CHECK(!first.finish(old, true));
  const auto current = first.begin();
  HDRSHOT_CHECK(first.finish(current, true));
  HDRSHOT_CHECK(first.accept(current, true));
}
}  // namespace

int main() {
  return test::run({
      {"a submission alone cannot clear a frame error", recovery_requires_a_committed_frame},
      {"queued completions do not acknowledge newer errors", delayed_events_cannot_clear_a_newer_failure},
      {"surface generation and independent windows", a_new_target_needs_its_own_success},
  });
}

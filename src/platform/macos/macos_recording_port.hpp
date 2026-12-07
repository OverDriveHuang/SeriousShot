#pragma once

#include "ports/recording_port.hpp"
#include <atomic>
#include <mutex>
#include <span>

namespace hdrshot {

struct MacRecordingWindowIdentity {
  DisplayId display;
  std::uint32_t number{};
  std::uintptr_t native_instance{};

  friend bool operator==(const MacRecordingWindowIdentity&, const MacRecordingWindowIdentity&) = default;
};

// Tracks one capture's current native identities until the media producer drains.
class MacRecordingWindowProtection {
 public:
  const SessionId attempt;
  const DisplayId display;
  const RecordingProtectionGeneration generation;

  [[nodiscard]] bool ready() const { return ready_.load(); }
  bool mark_ready() const { return !ready_.exchange(true); }
  [[nodiscard]] std::vector<MacRecordingWindowIdentity> windows() const;

 private:
  mutable std::mutex mutex_;
  mutable std::atomic<bool> ready_{};
  std::vector<MacRecordingWindowIdentity> windows_;

  MacRecordingWindowProtection(SessionId, DisplayId, RecordingProtectionGeneration,
                               std::vector<MacRecordingWindowIdentity>);
  friend class MacRecordingWindowExclusions;
};

// GUI-side registration and optional prefetch of the already-visible selection.
class MacRecordingWindowExclusions {
 public:
  MacRecordingWindowExclusions();
  void set_selection_window(std::optional<MacRecordingWindowIdentity>);
  void set_available_windows(std::span<const MacRecordingWindowIdentity>);
  [[nodiscard]] std::optional<RecordingProtectionGeneration> prepare(
      SessionId, DisplayId, std::span<const MacRecordingWindowIdentity>);
  void update_windows(SessionId, RecordingProtectionGeneration, std::span<const MacRecordingWindowIdentity>);
  void drain(SessionId, RecordingProtectionGeneration);
  [[nodiscard]] std::shared_ptr<const MacRecordingWindowProtection> protection(SessionId) const;

 private:
  struct State;
  std::shared_ptr<State> state_;
  friend std::unique_ptr<RecordingPort> make_macos_recording_port(
      FileStorePort&, const MacRecordingWindowExclusions*);
};

[[nodiscard]] std::unique_ptr<RecordingPort> make_macos_recording_port(
    FileStorePort& files, const MacRecordingWindowExclusions* exclusions = nullptr);
}

#pragma once
#include "core/error.hpp"
#include "core/result.hpp"
#include <QString>
#include <string_view>
#include <vector>
namespace hdrshot {
enum class WindowsLaunchOrigin { manual, login, recording_smoke };
struct WindowsLaunchOptions {
  WindowsLaunchOrigin origin{WindowsLaunchOrigin::manual};
  std::vector<std::string_view> capture_arguments;
  QString recording_smoke_folder;
  [[nodiscard]] bool create_recording_smoke_folder() const;
};
Result<WindowsLaunchOptions, Error> parse_windows_launch_options(const std::vector<std::string_view>& args);
}

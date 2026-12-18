#include "platform/windows/windows_launch_options.hpp"
#include <QDir>
#include <QFileInfo>
#include <algorithm>
namespace hdrshot {
bool WindowsLaunchOptions::create_recording_smoke_folder() const {
  // Do not reuse a profile, even if the directory is empty.
  return origin == WindowsLaunchOrigin::recording_smoke && !recording_smoke_folder.isEmpty() &&
      QDir().mkdir(recording_smoke_folder);
}
Result<WindowsLaunchOptions, Error> parse_windows_launch_options(const std::vector<std::string_view>& args) {
  WindowsLaunchOptions result;
  if (std::find(args.begin(), args.end(), "--smoke-recording") != args.end()) {
    if (args.size() != 2 || args.front() != "--smoke-recording" || args[1].starts_with('-') ||
        args[1].find_first_not_of(" \t\r\n") == std::string_view::npos)
      return Result<WindowsLaunchOptions, Error>::failure({ErrorCode::invalid_input, "WindowsLaunch",
          Retryability::after_user_action, {{"reason", "invalid_recording_smoke_arguments"}}});
    result.origin = WindowsLaunchOrigin::recording_smoke;
    result.recording_smoke_folder = QFileInfo(QString::fromUtf8(args[1].data(),
        static_cast<qsizetype>(args[1].size()))).absoluteFilePath();
    return Result<WindowsLaunchOptions, Error>::success(std::move(result));
  }
  bool login=false;
  for(std::size_t i=0;i<args.size();++i) {
    if(args[i]=="--login-startup") {
      if(login) return Result<WindowsLaunchOptions,Error>::failure({ErrorCode::invalid_input,"WindowsLaunch",Retryability::after_user_action,{{"reason","--login-startup 不能重复或与截图、帮助、smoke 参数混用。"}}});
      login=true;
    } else if(args[i]=="--update-receipt" && i+2<args.size()) i+=2;
    else result.capture_arguments.push_back(args[i]);
  }
  if(login && !result.capture_arguments.empty()) return Result<WindowsLaunchOptions,Error>::failure({ErrorCode::invalid_input,"WindowsLaunch",Retryability::after_user_action,{{"reason","--login-startup 只能单独用于登录启动。"}}});
  result.origin=login?WindowsLaunchOrigin::login:WindowsLaunchOrigin::manual;
  return Result<WindowsLaunchOptions,Error>::success(std::move(result));
}
}

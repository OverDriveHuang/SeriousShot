#include "platform/windows/windows_launch_options.hpp"
#include "test_support.hpp"
#include <QFileInfo>
#include <QTemporaryDir>
using namespace hdrshot;
int main() {
  HDRSHOT_CHECK(parse_windows_launch_options({}).value().origin==WindowsLaunchOrigin::manual);
  HDRSHOT_CHECK(parse_windows_launch_options({"--login-startup"}).value().origin==WindowsLaunchOrigin::login);
  HDRSHOT_CHECK(parse_windows_launch_options({"--login-startup","--update-receipt","receipt","nonce"}).value().capture_arguments.empty());
  HDRSHOT_CHECK(parse_windows_launch_options({"--help"}).value().capture_arguments==std::vector<std::string_view>{"--help"});
  HDRSHOT_CHECK(parse_windows_launch_options({"--capture","--output","a.png"}).value().origin==WindowsLaunchOrigin::manual);
  for(const auto flag:{"--login-startup","--help","--capture","--smoke","--smoke-copy","--smoke-sequence","--update-receipt"})
    HDRSHOT_CHECK(!parse_windows_launch_options({"--login-startup",flag}));
  HDRSHOT_CHECK(parse_windows_launch_options({"--smoke","folder"}).value().capture_arguments.size()==2);
  HDRSHOT_CHECK(parse_windows_launch_options({"--update-receipt","path","nonce"}).value().capture_arguments.empty());

  for (const auto &args : std::vector<std::vector<std::string_view>>{
           {"--smoke-recording"}, {"--smoke-recording", ""}, {"--smoke-recording", "  "},
           {"--smoke-recording", "--help"}, {"--smoke-recording", "dir", "--capture"},
           {"--smoke", "--smoke-recording"}, {"--login-startup", "--smoke-recording", "dir"},
           {"--smoke-recording", "dir", "--update-receipt", "path", "nonce"},
           {"--update-receipt", "--smoke-recording", "nonce"}})
    HDRSHOT_CHECK(!parse_windows_launch_options(args));

  QTemporaryDir parent;
  HDRSHOT_CHECK(parent.isValid());
  const auto root = parent.filePath(QStringLiteral("fresh folder"));
  const auto path = root.toStdString();
  const auto launch = parse_windows_launch_options({"--smoke-recording", path});
  HDRSHOT_CHECK(launch && launch.value().origin == WindowsLaunchOrigin::recording_smoke);
  HDRSHOT_CHECK(launch.value().capture_arguments.empty());
  HDRSHOT_CHECK(launch.value().recording_smoke_folder == root && !QFileInfo::exists(root));
  HDRSHOT_CHECK(launch.value().create_recording_smoke_folder());
  HDRSHOT_CHECK(QFileInfo(root).isDir());
  HDRSHOT_CHECK(!launch.value().create_recording_smoke_folder());
  HDRSHOT_CHECK(!parse_windows_launch_options({}).value().create_recording_smoke_folder());
}

#include "platform/windows/windows_qt_save_feedback.hpp"
#include <QDir>
#include <windows.h>
#include <shlobj.h>
#include <memory>
#include <type_traits>

namespace hdrshot {
namespace {
struct ComScope {
  HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  ~ComScope() { if (SUCCEEDED(status)) CoUninitialize(); }
};

Error shell_error(const char *api, HRESULT hr,
                  std::source_location origin = std::source_location::current()) {
  return {ErrorCode::dialog_failed, "windows_save_feedback", Retryability::after_user_action,
          {{"api", api}, {"hresult", std::to_string(static_cast<std::uint32_t>(hr))},
           {"reason", "file_reveal_failed"}}, origin};
}
} // namespace

std::optional<Error> reveal_windows_saved_file(const QString &path) {
  ComScope com;
  if (FAILED(com.status) && com.status != RPC_E_CHANGED_MODE)
    return shell_error("CoInitializeEx", com.status);
  const auto native_path = QDir::toNativeSeparators(path).toStdWString();
  PIDLIST_ABSOLUTE raw = nullptr;
  const HRESULT parsed = SHParseDisplayName(native_path.c_str(), nullptr, &raw, 0, nullptr);
  if (parsed != S_OK) return shell_error("SHParseDisplayName", parsed);
  const std::unique_ptr<std::remove_pointer_t<PIDLIST_ABSOLUTE>, decltype(&CoTaskMemFree)>
      item(raw, &CoTaskMemFree);
  // cidl=0 takes the fully qualified PIDL of the file, not its parent.
  const HRESULT opened = SHOpenFolderAndSelectItems(item.get(), 0, nullptr, 0);
  if (opened != S_OK) return shell_error("SHOpenFolderAndSelectItems", opened);
  return {};
}
} // namespace hdrshot

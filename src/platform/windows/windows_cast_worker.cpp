#include <windows.h>

#include <array>
#include <filesystem>
#include <string>
#include <string_view>

namespace {
namespace fs = std::filesystem;
constexpr DWORD search = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
using PythonMain = int(__cdecl*)(int, wchar_t**);

bool pipe_handle(DWORD id) {
  return GetFileType(GetStdHandle(id)) == FILE_TYPE_PIPE;
}
}  // namespace

// Dedicated child of the GUI process. No Qt, singleton, settings, or updates.
// The parent uses the same launch vector on both platforms. Never evaluate
// caller-supplied code or load an interpreter from PATH / the calling directory.
int run_windows_cast_worker(int argc, char** argv) try {
  if (argc != 6 || std::string_view(argv[1]) != "-I" || std::string_view(argv[2]) != "-B" ||
      std::string_view(argv[3]) != "-u" || std::string_view(argv[4]) != "-c" ||
      !pipe_handle(STD_INPUT_HANDLE) || !pipe_handle(STD_OUTPUT_HANDLE)) return 64;

  std::wstring executable(32768, L'\0');
  const auto size = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
  if (!size || size >= executable.size()) return 65;
  executable.resize(size);
  const auto home = fs::path(executable).parent_path() / L"cast";
  if (!fs::equivalent(home, fs::current_path()) || !fs::is_regular_file(home / L"python312._pth") ||
      !fs::is_regular_file(home / L"worker.py") || !fs::is_regular_file(home / L"python312.zip") ||
      !fs::is_directory(home / L"packages")) return 65;
  if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS) ||
      !AddDllDirectory(home.c_str()) || !AddDllDirectory((home / L"DLLs").c_str())) return 66;
  const auto library = LoadLibraryExW((home / L"python312.dll").c_str(), nullptr, search);
  if (!library || !LoadLibraryExW((home / L"python3.dll").c_str(), nullptr, search)) return 66;
  const auto entry = GetProcAddress(library, "Py_Main");
  if (!entry) return 66;

  // python312._pth pins the stdlib, extension modules and approved wheels.
  // Bind the program to the sibling worker even if arbitrary text follows -c.
  wchar_t isolated[] = L"-I", no_cache[] = L"-B", unbuffered[] = L"-u", command[] = L"-c";
  wchar_t program[] =
      L"import sys,runpy,os\n"
      L"root=os.getcwd()\n"
      L"expected=[os.path.join(root,p) for p in ('python312.zip','DLLs','packages')]\n"
      L"if (not sys.flags.isolated or not sys.flags.no_site or "
      L"list(map(os.path.normcase,sys.path))!=list(map(os.path.normcase,expected))): "
      L"raise SystemExit(67)\n"
      L"sys.path.insert(0,root)\n"
      L"runpy.run_path('worker.py',run_name='__main__')\n";
  std::array<wchar_t*, 7> args{executable.data(), isolated, no_cache, unbuffered, command, program, nullptr};
  // Python extension modules can run finalizers on exit. Keep both DLLs loaded
  // for the lifetime of this short-lived process.
  return reinterpret_cast<PythonMain>(entry)(6, args.data());
} catch (...) {
  return 65;
}

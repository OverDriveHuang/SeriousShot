// Standalone, outbound-only synthetic test launcher. Link directly with
// src/platform/windows/windows_cast_worker.cpp, outside all app directories.
// The unchanged launcher resolves only this test binary's sibling cast tree.
#include <string_view>

int run_windows_cast_worker(int argc, char** argv);

int main(int argc, char** argv) {
  if (argc != 2 || std::string_view(argv[1]) != "--quiet-join") return 64;
  char isolated[] = "-I", no_cache[] = "-B", unbuffered[] = "-u", command[] = "-c", unused[] = "";
  char* args[]{argv[0], isolated, no_cache, unbuffered, command, unused};
  return run_windows_cast_worker(6, args);
}

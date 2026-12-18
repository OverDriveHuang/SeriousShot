#include "platform/windows/windows_analysis_backend.hpp"
#include "platform/windows/windows_d3d.hpp"
#include "test_support.hpp"
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <iomanip>
#include <thread>
#include <vector>

using namespace hdrshot;
using winrt::com_ptr;

namespace {
// Count real compiler invocations independently of the cache statistics.
// The same test source can link against a pre-cache build with
// /DHDRSHOT_SHADER_BASELINE. Only the test executable intercepts D3DCompile.
decltype(&D3DCompile) system_compiler{};
std::atomic<unsigned> compiler_calls{};
std::atomic<bool> hold_compiler{}, fail_compile{};
} // namespace

extern "C" HRESULT WINAPI D3DCompile(
    LPCVOID data, SIZE_T bytes, LPCSTR name, const D3D_SHADER_MACRO *defines,
    ID3DInclude *include, LPCSTR entry, LPCSTR target, UINT flags, UINT flags2,
    ID3DBlob **code, ID3DBlob **messages) {
  ++compiler_calls;
  while (hold_compiler) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  if (fail_compile) return E_FAIL;
  return system_compiler(data, bytes, name, defines, include, entry, target,
                         flags, flags2, code, messages);
}

namespace {
double construct_backend() {
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  auto backend = make_windows_analysis_backend();
  const auto elapsed = Clock::now() - start;
  HDRSHOT_CHECK(backend.has_value());
  HDRSHOT_CHECK(backend.value().port && backend.value().presenter);
  return std::chrono::duration<double, std::milli>(elapsed).count();
} // Destroy both components before starting the next measurement.

void measure_backend() {
  const double cold = construct_backend();
  const auto first = compiler_calls.load();
  const double reopen = construct_backend();
  const auto second = compiler_calls.load() - first;
  std::size_t hits{}, entries{}, resident{}, peak{}, evictions{};
#ifndef HDRSHOT_SHADER_BASELINE
  const auto stats = windows_shader_cache().stats();
  hits = stats.hits;
  entries = stats.entries;
  resident = stats.bytes;
  peak = stats.peak_bytes;
  evictions = stats.evictions;
#endif
  std::cout << std::fixed << std::setprecision(6)
            << "cold_ms=" << cold << " reopen_ms=" << reopen
            << " cold_compiles=" << first << " reopen_compiles=" << second
            << " hits=" << hits << " entries=" << entries
            << " resident_bytes=" << resident << " peak_bytes=" << peak
            << " evictions=" << evictions << '\n';
  HDRSHOT_CHECK(first == 7);
#ifdef HDRSHOT_SHADER_BASELINE
  HDRSHOT_CHECK(second == 7);
#else
  HDRSHOT_CHECK(second == 0 && hits == 7 && entries == 7);
  HDRSHOT_CHECK(resident > 0 && resident == peak && evictions == 0);
#endif
}

#ifndef HDRSHOT_SHADER_BASELINE
constexpr char shader[] = R"(
#ifndef VALUE
#define VALUE 2
#endif
float4 main() : SV_Target { return VALUE; }
float4 other() : SV_Target { return 3; }
)";
constexpr WindowsShaderRequest base{shader, "main", "ps_5_0"};

void compare_reference(const WindowsShaderRequest &q, const WindowsShaderCode &actual) {
  com_ptr<ID3DBlob> reference;
  winrt::check_hresult(system_compiler(q.source.data(), q.source.size(), q.name,
      q.macros, q.include, q.entry, q.target, q.flags, q.flags2, reference.put(), nullptr));
  HDRSHOT_CHECK(reference->GetBufferSize() == actual->GetBufferSize());
  HDRSHOT_CHECK(std::memcmp(reference->GetBufferPointer(), actual->GetBufferPointer(),
                            actual->GetBufferSize()) == 0);
}

void distinct_requests() {
  WindowsShaderCache cache;
  const auto before = compiler_calls.load();
  unsigned count{};
  auto check = [&](WindowsShaderRequest q) {
    const auto first = cache.compile(q);
    auto source = std::string(q.source); // Identical contents at another address.
    q.source = source;
    const auto hit = cache.compile(q);
    ++count;
    HDRSHOT_CHECK(compiler_calls == before + count);
    HDRSHOT_CHECK(cache.stats().hits == count);
    HDRSHOT_CHECK(first == hit);
    compare_reference(q, hit);
  };
  check(base);
  auto q = base;
  q.name = nullptr;
  check(q);
  q.name = "";
  check(q);
  q = base;
  q.entry = "other";
  check(q);
  q = base;
  q.target = "ps_4_0";
  check(q);
  q = base;
  q.flags |= D3DCOMPILE_SKIP_OPTIMIZATION;
  check(q);
  q = base;
  q.flags2 = D3DCOMPILE_EFFECT_CHILD_EFFECT;
  check(q);
  q = base;
  std::string changed(shader);
  changed[changed.find("VALUE 2") + 6] = '5';
  q.source = changed;
  check(q);
  // Length-delimited source must not be truncated at an embedded zero.
  changed = std::string(shader) + "// suffix";
  changed[changed.size() - 2] = '\0';
  q.source = changed;
  check(q);
  changed.back() = 'y';
  check(q);
  const D3D_SHADER_MACRO a[]{{"VALUE","7"},{"Z","1"},{}};
  const D3D_SHADER_MACRO b[]{{"Z","1"},{"VALUE","7"},{}};
  const D3D_SHADER_MACRO c[]{{"Z","1"},{"VALUE","8"},{}};
  q = base;
  for (auto defs : {a, b, c}) {
    q.macros = defs;
    check(q);
  }
  q = base;
  q.include = D3D_COMPILE_STANDARD_FILE_INCLUDE;
  for (unsigned i = 1; i <= 2; ++i) {
    compare_reference(q, cache.compile(q));
    HDRSHOT_CHECK(compiler_calls == before + count + i);
  }
  HDRSHOT_CHECK(cache.stats().entries == count);
  HDRSHOT_CHECK(cache.stats().bypasses == 2);
}

void concurrent_requests(bool fail) {
  WindowsShaderCache cache;
  const auto before = compiler_calls.load();
  constexpr unsigned threads = 8;
  std::array<WindowsShaderCode, threads> results{};
  std::array<HRESULT, threads> errors{};
  // Hold the compiler until all seven peers have joined this in-flight request.
  hold_compiler = true;
  fail_compile = fail;
  std::vector<std::jthread> workers;
  for (unsigned i = 0; i < threads; ++i) {
    workers.emplace_back([&, i] {
      try {
        results[i] = cache.compile(base);
      } catch (const winrt::hresult_error &e) {
        errors[i] = e.code();
      }
    });
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (cache.stats().waits < threads - 1 && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  hold_compiler = false;
  workers.clear();
  fail_compile = false;
  HDRSHOT_CHECK(cache.stats().waits == threads - 1);
  HDRSHOT_CHECK(compiler_calls == before + 1);
  for (unsigned i = 0; i < threads; ++i) {
    HDRSHOT_CHECK(errors[i] == (fail ? E_FAIL : S_OK));
    HDRSHOT_CHECK(results[i] == results[0]);
  }
  HDRSHOT_CHECK(cache.stats().entries == (fail ? 0u : 1u));
  const auto retry = cache.compile(base);
  compare_reference(base, retry);
  HDRSHOT_CHECK(compiler_calls == before + (fail ? 2 : 1));
  HDRSHOT_CHECK(cache.compile(base) == retry);
}

void capacity() {
  WindowsShaderCache cache;
  const auto original = cache.compile(base);
  for (unsigned i = 0; i < 64; ++i) {
    auto q = base;
    const std::string name = std::to_string(i);
    q.name = name.c_str();
    cache.compile(q);
  }
  HDRSHOT_CHECK(cache.stats().entries == 64 && cache.stats().evictions == 1);
  const auto before = compiler_calls.load();
  compare_reference(base, original); // Retained by a caller after eviction.
  compare_reference(base, cache.compile(base));
  HDRSHOT_CHECK(compiler_calls == before + 1);

  WindowsShaderCache large;
  constexpr std::size_t limit = 8 * 1024 * 1024;
  auto padded = [&](std::size_t bytes, char pad) {
    auto q = base;
    std::string text = std::string(shader) + "\n//";
    text.resize(bytes, pad);
    q.source = text;
    large.compile(q);
  };
  padded(limit / 2, 'a');
  padded(limit / 2, 'b');
  auto stats = large.stats();
  HDRSHOT_CHECK(stats.entries == 1 && stats.evictions == 1);
  HDRSHOT_CHECK(stats.bytes > limit / 2 && stats.peak_bytes <= limit);
  std::cout << "capacity_entries=" << cache.stats().entries << " peak_bytes=" << stats.peak_bytes
            << " entry_evictions=" << cache.stats().evictions << " byte_evictions=" << stats.evictions << '\n';
  const auto prior = compiler_calls.load();
  for (int i = 0; i < 2; ++i) {
    padded(limit - 180, 'c'); // Fits by source alone but not with bytecode.
    padded(limit + 1, 'd');
  }
  HDRSHOT_CHECK(compiler_calls == prior + 4);
  HDRSHOT_CHECK(large.stats().bypasses == 4);
  HDRSHOT_CHECK(large.stats().bytes == stats.bytes && large.stats().evictions == 1);
}

void device_recreation() {
  WindowsD3DDevice first, second;
  HDRSHOT_CHECK(first.device.get() != second.device.get());
  const auto before = compiler_calls.load();
  for (auto *gpu : {&first, &second}) {
    const auto bytes = gpu->compile(shader, "main", "ps_5_0");
    compare_reference(base, bytes);
    com_ptr<ID3D11PixelShader> resource;
    winrt::check_hresult(gpu->device->CreatePixelShader(
        bytes->GetBufferPointer(), bytes->GetBufferSize(), nullptr, resource.put()));
    com_ptr<ID3D11Device> owner;
    resource->GetDevice(owner.put());
    HDRSHOT_CHECK(owner.get() == gpu->device.get());
  }
  HDRSHOT_CHECK(compiler_calls == before + 1);
}

int run_tests() {
  return test::run({
      {"full compiler inputs and bytecode parity", distinct_requests},
      {"concurrent successful request", [] { concurrent_requests(false); }},
      {"concurrent failure then retry", [] { concurrent_requests(true); }},
      {"entry and byte limits", capacity},
      {"per-device shader resources", device_recreation},
  });
}
#endif
} // namespace

int main(int argc, char **argv) {
  const auto dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!dll) return 2;
  system_compiler = std::bit_cast<decltype(system_compiler)>(GetProcAddress(dll, "D3DCompile"));
  if (!system_compiler) return 2;
  if (argc == 2 && std::string_view(argv[1]) == "--backend")
    return test::run({{"analysis backend construction and recreation", measure_backend}});
#ifndef HDRSHOT_SHADER_BASELINE
  if (argc == 1) return run_tests();
#endif
  return 2;
}
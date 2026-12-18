#pragma once
#include <d3dcompiler.h>
#include <winrt/base.h>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace hdrshot {
struct WindowsShaderRequest {
  std::string_view source;
  const char *entry, *target;
  const char *name = "SeriousShot Windows shader";
  UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_IEEE_STRICTNESS;
  UINT flags2 = 0;
  const D3D_SHADER_MACRO *macros = nullptr;
  ID3DInclude *include = nullptr;
};

// ID3DBlob exposes writable memory even through a const com_ptr. Only expose
// the two read operations used to create resources on each caller's device.
class WindowsShaderBytecode {
  winrt::com_ptr<ID3DBlob> blob_;

public:
  explicit WindowsShaderBytecode(const WindowsShaderRequest &q) {
    winrt::com_ptr<ID3DBlob> diagnostics;
    const auto hr = D3DCompile(q.source.data(), q.source.size(), q.name, q.macros,
        q.include, q.entry, q.target, q.flags, q.flags2, blob_.put(), diagnostics.put());
    if (FAILED(hr) && diagnostics)
      std::cerr.write(static_cast<const char *>(diagnostics->GetBufferPointer()),
                      static_cast<std::streamsize>(diagnostics->GetBufferSize()));
    winrt::check_hresult(hr);
  }
  const void *GetBufferPointer() const { return blob_->GetBufferPointer(); }
  SIZE_T GetBufferSize() const { return blob_->GetBufferSize(); }
};
using WindowsShaderCode = std::shared_ptr<const WindowsShaderBytecode>;

class WindowsShaderCache {
public:
  struct Stats {
    std::size_t hits{}, waits{}, compiles{}, bypasses{}, evictions{};
    std::size_t entries{}, bytes{}, peak_bytes{};
  };

  Stats stats() const {
    std::scoped_lock lock(mutex_);
    auto result = stats_;
    result.entries = ready_.size();
    return result;
  }

  WindowsShaderCode compile(const WindowsShaderRequest &q) {
    auto key = make_key(q);
    std::unique_lock lock(mutex_);
    if (!key) {
      ++stats_.bypasses;
      ++stats_.compiles;
      lock.unlock();
      return std::make_shared<WindowsShaderBytecode>(q);
    }
    for (auto it = ready_.begin(); it != ready_.end(); ++it) {
      if (it->key == *key) {
        ++stats_.hits;
        ready_.splice(ready_.begin(), ready_, it);
        return it->code;
      }
    }
    for (const auto &pending : pending_) {
      if (pending->key == *key) {
        ++stats_.waits;
        auto job = pending;
        job->done.wait(lock, [&] { return job->code || job->failure; });
        if (job->failure) std::rethrow_exception(job->failure);
        return job->code;
      }
    }

    // A pending key borrows this caller's storage only until publication.
    // Different shaders can compile concurrently. Nothing device-specific
    // or dependent on the caller's memory is retained after completion.
    auto job = std::make_shared<Job>();
    job->key = *key;
    auto slot = pending_.insert(pending_.end(), job);
    ++stats_.compiles;
    lock.unlock();
    WindowsShaderCode code;
    try {
      code = std::make_shared<WindowsShaderBytecode>(q);
    } catch (...) {
      lock.lock();
      pending_.erase(slot);
      job->key = {};
      job->failure = std::current_exception();
      job->done.notify_all();
      throw;
    }

    lock.lock();
    pending_.erase(slot);
    job->key = {};
    job->code = code;
    job->done.notify_all();
    if (code->GetBufferSize() > max_bytes - key->size()) {
      ++stats_.bypasses;
      return code;
    }
    const auto bytes = key->size() + code->GetBufferSize();
    while (ready_.size() >= max_entries || stats_.bytes > max_bytes - bytes) {
      const auto &last = ready_.back();
      stats_.bytes -= last.key.size() + last.code->GetBufferSize();
      ready_.pop_back();
      ++stats_.evictions;
    }
    try {
      ready_.push_front({std::move(*key), code});
    } catch (const std::bad_alloc &) {
      ++stats_.bypasses;
      return code;
    }
    stats_.bytes += bytes;
    stats_.peak_bytes = std::max(stats_.peak_bytes, stats_.bytes);
    return code;
  }

private:
  static constexpr std::size_t max_entries = 64;
  static constexpr std::size_t max_bytes = 8 * 1024 * 1024;
  struct Entry {
    std::string key;
    WindowsShaderCode code;
  };
  struct Job {
    std::string_view key;
    std::condition_variable done;
    WindowsShaderCode code;
    std::exception_ptr failure;
  };
  mutable std::mutex mutex_;
  std::list<Entry> ready_;
  std::list<std::shared_ptr<Job>> pending_;
  Stats stats_;

  static std::optional<std::string> make_key(const WindowsShaderRequest &q) {
    // Include callbacks can read mutable files. Encode fixed-width flags,
    // nullable C strings and ordered macros, followed by all source bytes.
    if (q.include || q.source.size() > max_bytes) return {};
    std::string key;
    key.append(reinterpret_cast<const char *>(&q.flags), sizeof(q.flags));
    key.append(reinterpret_cast<const char *>(&q.flags2), sizeof(q.flags2));
    auto field = [&](const char *text) {
      const auto bytes = text ? std::strlen(text) + 1 : 0;
      if (bytes >= max_bytes - key.size()) return false;
      key.push_back(text ? '\1' : '\0');
      if (text) key.append(text, bytes);
      return true;
    };
    if (!field(q.name) || !field(q.entry) || !field(q.target)) return {};
    for (auto p = q.macros; p && p->Name; ++p)
      if (!field(p->Name) || !field(p->Definition)) return {};
    if (!field(nullptr) || q.source.size() > max_bytes - key.size()) return {};
    key.append(q.source);
    return key;
  }
};

inline WindowsShaderCache &windows_shader_cache() {
  static WindowsShaderCache cache;
  return cache;
}
} // namespace hdrshot
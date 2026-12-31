#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace hdrshot::windows_cast {

using Bytes = std::vector<std::uint8_t>;
using View = std::span<const std::uint8_t>;
using SpsValidator = std::function<void(View)>;

struct AccessUnit {
  Bytes bytes;
  bool idr{};
};

// One instance per local hardware encoder. One fixed single-layer parameter
// set chain. Never combine changed headers with a previously cached chain.
class HevcAccessUnits {
 public:
  explicit HevcAccessUnits(std::size_t max_bytes) : limit_(max_bytes) {}

  AccessUnit push(View input, const SpsValidator& validate_sps = {}, bool sunshine = false) {
    check(!input.empty() && input.size() <= limit_);
    View aud;
    std::array<View, 3> headers{};
    std::vector<View> payloads;
    int picture = -1;
    bool suffix = false;
    unsigned count{};
    split(input, [&](View nal) {
      check(++count <= 1024);
      check(nal.size() >= 3 && !(nal[0] & 0x81) && !(nal[1] & 0xf8) && (nal[1] & 7));
      const int type = nal[0] >> 1;
      if (type == 35) {
        check(aud.empty() && payloads.empty() && std::ranges::all_of(headers, &View::empty));
        aud = nal;
      } else if (type >= 32 && type <= 34) {
        auto& saved = headers[type - 32];
        check(picture < 0 && saved.empty() && nal.size() <= 65535);
        saved = nal;
      } else {
        if (type < 32) {
          const bool idr = type == 19 || type == 20;
          check(!suffix && (type <= 9 || idr || (!sunshine && type >= 16 && type <= 21)));
          const bool first_slice = (nal[2] & 0x80) != 0;
          check(picture < 0 ? first_slice : (!first_slice && picture == type));
          picture = type;
        } else {
          check(type <= 40);
          if (type == 39) check(picture < 0);
          if (type == 40) check(picture >= 0);
          if (picture >= 0) suffix = true;
        }
        payloads.push_back(nal);
      }
    });
    const bool idr = picture == 19 || picture == 20;
    const bool first = cache_[0].empty();
    check(picture >= 0 && (!first || idr));
    for (std::size_t i = 0; i < headers.size(); ++i) {
      if (first) check(!headers[i].empty());
      else if (!headers[i].empty()) check(std::ranges::equal(headers[i], cache_[i]));
    }
    if (validate_sps) {
      const auto sps = idr && headers[1].empty() ? View{cache_[1]} : headers[1];
      if (!sps.empty()) validate_sps(sps.subspan(2));
    }

    AccessUnit result{{}, idr};
    result.bytes.reserve(input.size());
    auto append = [&](View nal) {
      const auto remaining = limit_ - result.bytes.size();
      check(remaining >= 4 && nal.size() <= remaining - 4);
      result.bytes.insert(result.bytes.end(), {0, 0, 0, 1});
      result.bytes.insert(result.bytes.end(), nal.begin(), nal.end());
    };
    if (!aud.empty()) append(aud);
    for (std::size_t i = 0; i < headers.size(); ++i) {
      if (!headers[i].empty()) append(headers[i]);
      else if (idr) append(cache_[i]);
    }
    for (auto nal : payloads) append(nal);
    if (first) {
      std::array<Bytes, 3> complete;
      for (std::size_t i = 0; i < headers.size(); ++i)
        complete[i].assign(headers[i].begin(), headers[i].end());
      cache_ = std::move(complete);
    }
    return result;
  }

 private:
  static void check(bool condition) {
    if (!condition) throw std::runtime_error("Invalid HEVC access unit or changed parameter sets");
  }

  template <class Fn>
  static void split(View data, Fn consume) {
    std::size_t begin = 0;
    for (std::size_t i = 2; i < data.size(); ++i) {
      if (data[i] != 1 || data[i - 1] || data[i - 2]) continue;
      auto end = i - 2;
      while (end > begin && !data[end - 1]) --end;
      if (!begin) check(end == 0);
      else {
        check(end > begin);
        consume(data.subspan(begin, end - begin));
      }
      begin = i + 1;
      i += 2;
    }
    check(begin != 0 && begin < data.size());
    auto end = data.size();
    while (end > begin && !data[end - 1]) --end;
    consume(data.subspan(begin, end - begin));
  }

  std::size_t limit_;
  std::array<Bytes, 3> cache_{};
};

}  // namespace hdrshot::windows_cast

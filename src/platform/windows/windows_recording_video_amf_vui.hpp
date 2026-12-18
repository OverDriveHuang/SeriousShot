#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace hdrshot::windows_recording_video_detail {

struct HevcPicture {
  unsigned width, height, depth;
};

// AMF 1.4.26 emits a VUI with the requested colors but omits chroma_loc_info.
// Both encoders may omit chroma_loc_info. Parse the HEVC SPS up to that field;
// refuse unfamiliar syntax instead of guessing an offset inside a packet.
class AmfSps {
 public:
  explicit AmfSps(std::span<const std::uint8_t> payload) {
    unsigned zeros = 0;
    for (auto byte : payload) {
      if (zeros == 2 && byte == 3) {
        zeros = 0;
        continue;
      }
      for (int i = 7; i >= 0; --i) bits_.push_back((byte >> i) & 1);
      zeros = byte ? 0 : zeros + 1;
    }
  }

  std::vector<std::uint8_t> centered(int primaries, int transfer, int matrix,
                                     const HevcPicture* qsv = nullptr) {
    skip(4);
    const auto layers = read(3);  // sps_max_sub_layers_minus1
    require(layers == 0 || (qsv && layers <= 6));
    skip(1 + 96);  // temporal nesting and general profile_tier_level
    if (layers) {
      unsigned extra = 0;
      for (int i = 0; i < layers; ++i) {
        if (read(1)) extra += 88;  // sub_layer_profile_present_flag
        if (read(1)) extra += 8;   // sub_layer_level_present_flag
      }
      require(read(2 * (8 - layers)) == 0);  // reserved_zero_2bits
      skip(extra);
    }
    ue();
    require(ue() == 1);     // 4:2:0
    const auto width = ue();
    const auto height = ue();
    unsigned left = 0, right = 0, top = 0, bottom = 0;
    if (read(1)) {
      left = ue();
      right = ue();
      top = ue();
      bottom = ue();
    }
    const auto luma = ue() + 8;
    const auto chroma = ue() + 8;
    if (qsv) {
      // HEVC conformance window offsets are in chroma samples for 4:2:0.
      require(!left && !top && width == qsv->width + 2 * right &&
              height == qsv->height + 2 * bottom && luma == qsv->depth && chroma == qsv->depth);
    }
    const auto poc = ue() + 4;
    require(poc <= 16);
    const int ordering = read(1) ? layers + 1 : 1;
    skip_codes(3 * ordering + 6);  // ordering, coding and transform block sizes
    if (read(1)) require(!read(1));  // no explicit scaling list
    skip(2);
    if (read(1)) {          // PCM
      skip(8);
      skip_codes(2);
      skip(1);
    }
    short_term_sets(qsv != nullptr);
    if (read(1)) {
      const auto count = ue();
      require(count <= 32);
      skip(count * (poc + 1));
    }
    skip(2);
    require(read(1));  // vui_parameters_present_flag
    if (read(1) && read(8) == 255) skip(32);
    if (read(1)) skip(1);
    require(read(1));  // video_signal_type_present_flag
    skip(3);
    require(!read(1) && read(1));  // limited, with colour_description
    require(read(8) == primaries && read(8) == transfer && read(8) == matrix);
    const auto begin = pos_;
    if (read(1)) skip_codes(2);
    // Six more VUI flags, sps_extension_present_flag and rbsp_stop_one_bit.
    if (qsv) require(bits_.size() - pos_ >= 8 &&
                     std::find(bits_.begin() + pos_ + 7, bits_.end(), 1) != bits_.end());
    // chroma_loc_info_present_flag and ue(1) for top and bottom fields.
    bits_.erase(bits_.begin() + begin, bits_.begin() + pos_);
    bits_.insert(bits_.begin() + begin, {1, 0, 1, 0, 0, 1, 0});
    while (!bits_.empty() && !bits_.back()) bits_.pop_back();
    bits_.resize((bits_.size() + 7) / 8 * 8);
    std::vector<std::uint8_t> result;
    unsigned zeros = 0;
    pos_ = 0;
    while (pos_ < bits_.size()) {
      const auto byte = static_cast<std::uint8_t>(read(8));
      if (zeros == 2 && byte <= 3) {
        result.push_back(3);
        zeros = 0;
      }
      result.push_back(byte);
      zeros = byte ? 0 : zeros + 1;
    }
    return result;
  }

 private:
  static void require(bool ok) {
    if (!ok) throw std::runtime_error("Unsupported HEVC sequence header");
  }
  void short_term_sets(bool qsv) {
    const auto sets = ue();
    require(sets <= 64);
    std::vector<int> previous;
    for (unsigned i = 0; i < sets; ++i) {
      std::vector<int> deltas;
      if (i && read(1)) {
        // Within an SPS prediction always references the preceding set.
        // A zero delta is excluded from NumDeltaPocs for the next prediction.
        require(qsv);
        const int sign = read(1) ? -1 : 1;
        const auto distance = ue();
        require(distance <= 32767);
        const auto shift = sign * (static_cast<int>(distance) + 1);
        for (std::size_t j = 0; j <= previous.size(); ++j) {
          if (!read(1) && !read(1)) continue;  // !used_by_curr_pic && !use_delta
          const int delta = shift + (j < previous.size() ? previous[j] : 0);
          if (delta) deltas.push_back(delta);
        }
        // HEVC indexes negative deltas nearest first, then positive nearest first.
        std::sort(deltas.begin(), deltas.end(), [](int a, int b) {
          if ((a < 0) != (b < 0)) return a < 0;
          return a < 0 ? a > b : a < b;
        });
      } else {
        const auto negative = ue();
        const auto positive = ue();
        require(negative <= 16 && positive <= 16);
        int delta = 0;
        for (unsigned j = 0; j < negative + positive; ++j) {
          if (j == negative) delta = 0;
          const auto distance = ue();
          skip(1);
          if (qsv) {
            require(distance <= 32767);
            delta += (j < negative ? -1 : 1) * (static_cast<int>(distance) + 1);
            deltas.push_back(delta);
          }
        }
      }
      require(deltas.size() <= 16);
      previous.swap(deltas);
    }
  }
  void skip(std::size_t n) {
    require(n <= bits_.size() - pos_);
    pos_ += n;
  }
  int read(unsigned n) {
    int value = 0;
    while (n--) {
      require(pos_ < bits_.size());
      value = value * 2 + bits_[pos_++];
    }
    return value;
  }
  unsigned ue() {
    unsigned zeros = 0;
    while (!read(1)) require(++zeros <= 24);
    return (1u << zeros) - 1 + read(zeros);
  }
  void skip_codes(unsigned count) {
    while (count--) ue();
  }
  std::vector<std::uint8_t> bits_;
  std::size_t pos_{};
};

// AMF supplies Annex B access units. Leave every other NAL, including all
// compressed picture bytes, as received from the hardware.
inline std::vector<std::uint8_t> center_amf_headers(std::span<const std::uint8_t> data,
                                                     int primaries, int transfer, int matrix) {
  auto start_code = [&](std::size_t offset) {
    for (auto i = offset; i + 2 < data.size(); ++i)
      if (!data[i] && !data[i + 1] && data[i + 2] == 1) return i;
    return data.size();
  };
  std::vector<std::uint8_t> output;
  std::size_t copied = 0;
  for (auto i = start_code(0); i + 5 < data.size();) {
    const auto type = (data[i + 3] >> 1) & 63;
    if (type < 32) break;
    const auto end = start_code(i + 5);
    if (type == 33) {
      auto stop = end;
      while (stop > i + 5 && !data[stop - 1]) --stop;
      auto payload = AmfSps(data.subspan(i + 5, stop - i - 5)).centered(primaries, transfer, matrix);
      output.insert(output.end(), data.begin() + copied, data.begin() + i + 5);
      output.insert(output.end(), payload.begin(), payload.end());
      copied = stop;
    }
    i = end;
  }
  if (copied) output.insert(output.end(), data.begin() + copied, data.end());
  return output;
}

// oneVPL returns one Annex B access unit per output. The first picture must
// be independently decodable. Keep picture bytes, SEI and start codes intact.
inline std::vector<std::uint8_t> center_qsv_headers(std::span<const std::uint8_t> data,
                                                    int primaries, int transfer, int matrix,
                                                    HevcPicture expected, bool first, bool& key) {
  key = false;
  auto check = [](bool valid) {
    if (!valid) throw std::runtime_error("Invalid QSV HEVC access unit");
  };
  auto start_code = [&](std::size_t offset) {
    for (auto i = offset; i + 2 < data.size(); ++i)
      if (!data[i] && !data[i + 1] && data[i + 2] == 1) return i;
    return data.size();
  };
  std::vector<std::uint8_t> output;
  std::size_t copied = 0;
  bool vps = false, sps = false, pps = false;
  int picture = -1;
  auto i = start_code(0);
  check(std::all_of(data.begin(), data.begin() + i, [](auto b) { return b == 0; }));
  while (i < data.size()) {
    const auto end = start_code(i + 3);
    auto stop = end;
    while (stop > i + 5 && !data[stop - 1]) --stop;
    check(stop > i + 5);
    // forbidden_zero_bit, single layer, nonzero nuh_temporal_id_plus1.
    check(!(data[i + 3] & 0x81) && !(data[i + 4] & 0xf8) && (data[i + 4] & 7));
    const int type = data[i + 3] >> 1;
    if (type < 32) {
      check(type <= 9 || (type >= 16 && type <= 21));
      const bool first_slice = (data[i + 5] & 0x80) != 0;
      check(picture < 0 ? first_slice : !first_slice && picture == type);
      picture = type;
    } else if (type <= 34) {
      check(picture < 0);
      if (type == 32) vps = true;
      if (type == 34) pps = true;
      if (type == 33) {
        const auto size = stop - i - 5;
        check(size <= 65535);  // parameter set length field in hvcC
        auto payload = AmfSps(data.subspan(i + 5, size)).centered(primaries, transfer, matrix, &expected);
        check(payload.size() + 2 <= 65535);
        output.insert(output.end(), data.begin() + copied, data.begin() + i + 5);
        output.insert(output.end(), payload.begin(), payload.end());
        copied = stop;
        sps = true;
      }
    }
    i = end;
  }
  const bool idr = picture == 19 || picture == 20;
  check(picture >= 0 && (!first || (vps && sps && pps && idr)));
  if (copied) output.insert(output.end(), data.begin() + copied, data.end());
  key = idr;
  return output;
}

}  // namespace hdrshot::windows_recording_video_detail

#include "platform/windows/windows_recording_mp4.hpp"
#include "platform/windows/windows_recording_audio.hpp"

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace hdrshot::windows_recording {
namespace {
// Only the non-fragmented, no-reordering, single-stream intermediates produced
// by this backend are accepted. Keep the codec sample entries byte-for-byte.
using Path = std::filesystem::path;
using namespace recording_media;
using View = std::string_view;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
constexpr U32 movie_scale = 10'000'000;

void require(bool ok, const char* what = "Invalid MP4 sample table") {
  if (!ok) throw std::runtime_error(what);
}
U64 number(View data, size_t at, size_t width = 4) {
  require(at <= data.size() && width <= data.size() - at);
  U64 value{};
  for (size_t i = 0; i < width; ++i) value = (value << 8) | static_cast<unsigned char>(data[at + i]);
  return value;
}
View child(View data, View kind, bool optional = false) {
  while (!data.empty()) {
    auto length = number(data, 0);
    require(length >= 8 && length <= data.size(), "Invalid MP4 box");
    if (data.substr(4, 4) == kind) return data.substr(8, length - 8);
    data.remove_prefix(length);
  }
  if (!optional) throw std::runtime_error("Missing MP4 box " + std::string(kind));
  return {};
}

struct Boxes {
  std::string data;
  void put(U64 value, size_t width = 4) {
    for (size_t i = width; i > 0; --i) data += static_cast<char>(value >> ((i - 1) * 8));
  }
  void zeros(size_t n) { data.append(n, '\0'); }
  void box(View name, auto emit) {
    auto offset = data.size();
    zeros(4);
    data += name;
    emit();
    auto size = data.size() - offset;
    require(size <= UINT32_MAX, "MP4 metadata too large");
    for (size_t i = 0; i < 4; ++i) data[offset + i] = static_cast<char>(size >> (24 - i * 8));
  }
  void copy(View name, View payload) {
    box(name, [&] { data += payload; });
  }
  void matrix() {
    put(0x10000);
    zeros(12);
    put(0x10000);
    zeros(12);
    put(0x40000000);
  }
};

struct Sample {
  U64 at;
  U32 size;
  U32 delta;
};
struct Stream {
  std::ifstream file;
  std::string metadata;
  std::optional<Track> track;
  std::vector<Sample> samples;
  std::vector<U32> sync;
  U32 scale{};
  U64 duration{};
  size_t cursor{};
  U64 pts{};
  U64 file_size{};

  void load(const Path& path) {
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(path, std::ios::binary);
    file_size = std::filesystem::file_size(path);
    for (U64 offset = 0; file_size - offset >= 8;) {
      std::string header(16, '\0');
      file.seekg(offset);
      file.read(header.data(), 8);
      auto bytes = number(header, 0);
      size_t size = 8;
      if (bytes == 1) {
        file.read(header.data() + 8, 8);
        bytes = number(header, 8, 8);
        size = 16;
      }
      require(bytes >= size && bytes <= file_size - offset, "Invalid MP4 intermediate");
      if (header.substr(4, 4) == "moov") {
        require(bytes <= UINT32_MAX);
        metadata.resize(bytes - size);
        file.read(metadata.data(), metadata.size());
        return;
      }
      offset += bytes;
    }
    throw std::runtime_error("Missing MP4 movie header");
  }

  void parse(U64 movie_ticks, FrameIndex frames, std::span<const Time> video_pts) {
    auto trak = child(metadata, "trak");
    auto media = child(trak, "mdia");
    auto mdhd = child(media, "mdhd");
    auto table = child(child(media, "minf"), "stbl");
    auto entry = child(table, "stsd");
    require(number(entry, 4) == 1);
    auto codec = entry.substr(12, 4);
    require(track ? codec == "mp4a" : codec == "hvc1" || codec == "hev1", "Unexpected MP4 codec");
    auto composition = child(table, "ctts", true);
    if (!composition.empty()) {
      for (size_t i = 0; i < number(composition, 4); ++i)
        require(number(composition, 12 + i * 8) == 0, "Reordered HEVC stream");
    }
    auto sizes = child(table, "stsz");
    auto runs = child(table, "stsc");
    auto times = child(table, "stts");
    auto offsets = child(table, "stco", true);
    const size_t width = offsets.empty() ? 8 : 4;
    if (width == 8) offsets = child(table, "co64");
    auto count = number(sizes, 8);
    const auto fixed = number(sizes, 4);
    require(count && count <= file_size && number(runs, 4) && number(runs, 8) == 1);
    const auto source_scale = number(mdhd, mdhd.at(0) == 1 ? 20 : 12);
    require(source_scale && source_scale <= 1'000'000'000);
    scale = track ? audio_sample_rate : static_cast<U32>(source_scale);
    // The MF sink can round timestamps to 1/30000 s. Production supplies
    // the accepted no-B access units' original timestamps in the same order.
    if (!track && !video_pts.empty()) {
      require(video_pts.size() == count, "HEVC access unit count mismatch");
      scale = movie_scale;
      U64 longest = 0;
      for (size_t i = 0; i < video_pts.size(); ++i) {
        U64 start = video_pts[i].count() / 100;
        if (start >= movie_ticks) break;
        U64 end = i + 1 < video_pts.size() ? video_pts[i + 1].count() / 100 : movie_ticks;
        longest = std::max(longest, std::min(movie_ticks, end) - start);
      }
      while (longest > UINT32_MAX) {
        scale /= 10;
        longest = (longest + 9) / 10;
      }
    }
    duration = track
                   ? frames
                   : (movie_ticks / movie_scale) * scale + (movie_ticks % movie_scale) * scale / movie_scale;
    require(duration > 0, "MP4 cutoff before first sample");
    U64 elapsed = 0;
    size_t run = 0, time_run = 0, remaining = 0;
    U64 delta{};
    for (size_t chunk = 1; chunk <= number(offsets, 4) && elapsed < duration; ++chunk) {
      if (run + 1 < number(runs, 4) && number(runs, 8 + 12 * (run + 1)) == chunk) ++run;
      auto at = number(offsets, 8 + (chunk - 1) * width, width);
      auto per_chunk = number(runs, 12 + run * 12);
      require(per_chunk && number(runs, 16 + run * 12) == 1);
      for (size_t k = 0; k < per_chunk && elapsed < duration; ++k) {
        size_t i = samples.size();
        require(i < count);
        auto bytes = fixed ? fixed : number(sizes, 12 + i * 4);
        require(bytes && at <= file_size && bytes <= file_size - at);
        if (track) {
          // MF rounds stts to its mux time base. Each AAC-LC frame actually
          // carries 1024 samples. Expose exactly the requested PCM prefix.
          delta = 1024;
        } else if (!video_pts.empty()) {
          const auto next = i + 1 < count
                                ? static_cast<U64>(video_pts[i + 1].count() / 100) / (movie_scale / scale)
                                : duration;
          require(next > elapsed, "Non-increasing HEVC PTS");
          delta = next - elapsed;
        } else if (!remaining) {
          require(time_run < number(times, 4));
          remaining = number(times, 8 + time_run * 8);
          delta = number(times, 12 + time_run * 8);
          ++time_run;
          require(remaining);
        }
        if (!track && video_pts.empty()) --remaining;
        auto length = std::min(delta, duration - elapsed);
        if (i + 1 == count && !track) length = duration - elapsed;
        require(length && length <= UINT32_MAX, "Invalid MP4 frame duration");
        samples.push_back({at, static_cast<U32>(bytes), static_cast<U32>(length)});
        at += bytes;
        elapsed += length;
      }
    }
    require(elapsed == duration, "Missing media samples at cutoff");
    auto keys = child(table, "stss", true);
    if (!keys.empty()) {
      for (size_t i = 0; i < number(keys, 4); ++i) {
        auto index = number(keys, 8 + 4 * i);
        if (index <= samples.size()) sync.push_back(static_cast<U32>(index));
      }
      require(!sync.empty() && sync.front() == 1, "Missing initial HEVC sync frame");
    }
  }

  void emit(Boxes& out, U32 id, U64 movie_ticks) const {
    auto trak = child(metadata, "trak");
    auto tkhd = child(trak, "tkhd");
    auto media = child(trak, "mdia");
    auto minf = child(media, "minf");
    auto table = child(minf, "stbl");
    auto name = track ? track->name : "Video";
    out.box("trak", [&] {
      out.box("tkhd", [&] {
        out.put(track && !track->is_default ? 0x01000002 : 0x01000003);
        out.zeros(16);
        out.put(id);
        out.zeros(4);
        out.put(movie_ticks, 8);
        out.zeros(10);
        out.put(track && track->in_alternate_group ? 1 : 0, 2);
        out.put(track ? 0x100 : 0, 2);
        out.zeros(2);
        out.matrix();
        out.data += tkhd.substr(tkhd.size() - 8);
      });
      out.box("mdia", [&] {
        out.box("mdhd", [&] {
          out.put(0x01000000);
          out.zeros(16);
          out.put(scale);
          out.put(duration, 8);
          out.put(0x55c40000);  // und
        });
        out.box("hdlr", [&] {
          out.zeros(8);
          out.data += track ? "soun" : "vide";
          out.zeros(12);
          out.data += name;
          out.zeros(1);
        });
        out.box("minf", [&] {
          auto kind = track ? "smhd" : "vmhd";
          out.copy(kind, child(minf, kind));
          out.copy("dinf", child(minf, "dinf"));
          out.box("stbl", [&] {
            out.copy("stsd", child(table, "stsd"));
            out.box("stts", [&] {
              out.zeros(4);
              std::vector<std::pair<U32, U32>> entries;
              for (auto& sample : samples) {
                if (entries.empty() || entries.back().second != sample.delta)
                  entries.emplace_back(0, sample.delta);
                ++entries.back().first;
              }
              out.put(entries.size());
              for (auto [count, length] : entries) {
                out.put(count);
                out.put(length);
              }
            });
            if (!sync.empty())
              out.box("stss", [&] {
                out.zeros(4);
                out.put(sync.size());
                for (auto index : sync) out.put(index);
              });
            out.box("stsc", [&] {
              out.zeros(4);
              out.put(1);
              out.put(1);
              out.put(1);
              out.put(1);
            });
            out.box("stsz", [&] {
              out.zeros(8);
              out.put(samples.size());
              for (auto& sample : samples) out.put(sample.size);
            });
            out.box("co64", [&] {
              out.zeros(4);
              out.put(samples.size());
              for (auto& sample : samples) out.put(sample.at, 8);
            });
          });
        });
      });
      if (track) out.box("udta", [&] { out.copy("name", name); });
    });
  }
};
}  // namespace

void verify_mp4_layout(const Path& destination, Time duration, FrameIndex frames, std::span<const Track> tracks) {
  Stream file;
  file.load(destination);
  View movie(file.metadata);
  const auto ticks = static_cast<U64>(duration.count() / 100);
  auto mvhd = child(movie, "mvhd");
  require(number(mvhd, 0, 1) == 1 && number(mvhd, 20) == movie_scale && number(mvhd, 24, 8) == ticks,
          "MP4 movie clock mismatch");
  // MF may reorder alternate tracks and reports only their channel counts.
  // Check the actual track order, flags, names and playable PCM tail on disk.
  size_t index{};
  while (!movie.empty()) {
    const auto size = number(movie, 0);
    require(size >= 8 && size <= movie.size());
    const auto kind = movie.substr(4, 4);
    const auto data = movie.substr(8, size - 8);
    movie.remove_prefix(size);
    if (kind != "trak") continue;
    require(index <= tracks.size(), "Unexpected MP4 track");
    const auto* track = index ? &tracks[index - 1] : nullptr;
    const auto tkhd = child(data, "tkhd");
    require(number(tkhd, 0) == (track && !track->is_default ? 0x01000002 : 0x01000003) &&
            number(tkhd, 28, 8) == ticks && number(tkhd, 46, 2) == (track && track->in_alternate_group),
            "MP4 track flags or duration mismatch");
    const auto media = child(data, "mdia");
    const auto handler = child(media, "hdlr");
    const View name = track ? track->name : "Video";
    require(handler.size() == 25 + name.size() && handler.substr(8, 4) == (track ? "soun" : "vide") &&
            handler.substr(24, name.size()) == name && handler.back() == '\0', "MP4 track name or order mismatch");
    if (track) {
      const auto mdhd = child(media, "mdhd");
      require(number(mdhd, 0, 1) == 1 && number(mdhd, 20) == audio_sample_rate &&
              number(mdhd, 24, 8) == frames, "AAC duration mismatch");
      const auto times = child(child(child(media, "minf"), "stbl"), "stts");
      const auto whole = frames / 1024;
      const auto tail = frames % 1024;
      require(number(times, 4) == (whole ? 1u : 0u) + (tail ? 1u : 0u) &&
              (!whole || (number(times, 8) == whole && number(times, 12) == 1024)) &&
              (!tail || (number(times, whole ? 16 : 8) == 1 && number(times, whole ? 20 : 12) == tail)),
              "AAC packet duration mismatch");
    }
    ++index;
  }
  require(index == tracks.size() + 1, "Missing MP4 track");
}

void assemble_mp4(const Path& video, const Path& destination, Time duration, FrameIndex frames,
                  std::span<const Track> tracks, std::span<const Path> aac, std::span<const Time> video_pts) {
  require(duration.count() >= 100 && tracks.size() == aac.size(), "Invalid MP4 duration or tracks");
  const U64 ticks = duration.count() / 100;
  std::vector<Stream> streams(tracks.size() + 1);
  U64 bytes = 16;
  for (size_t i = 0; i < streams.size(); ++i) {
    auto& stream = streams[i];
    if (i) stream.track = tracks[i - 1];
    stream.load(i ? aac[i - 1] : video);
    stream.parse(ticks, frames, video_pts);
    for (auto& sample : stream.samples) bytes += sample.size;
  }
  Boxes out;
  out.box("ftyp", [&] {
    out.data += "isom";
    out.put(512);
    out.data += "isomiso6mp41";
  });
  out.put(1);
  out.data += "mdat";
  out.put(bytes, 8);
  require(!std::filesystem::exists(destination) || !std::filesystem::equivalent(video, destination),
          "Video path reused");
  std::ofstream file;
  file.exceptions(std::ios::badbit | std::ios::failbit);
  file.open(destination, std::ios::binary | std::ios::trunc);
  file.write(out.data.data(), out.data.size());
  U64 position = out.data.size();
  std::vector<char> buffer(256 * 1024);
  for (;;) {
    Stream* next = nullptr;
    for (auto& stream : streams) {
      if (stream.cursor == stream.samples.size()) continue;
      if (!next ||
          static_cast<double>(stream.pts) / stream.scale < static_cast<double>(next->pts) / next->scale)
        next = &stream;
    }
    if (!next) break;
    auto& sample = next->samples[next->cursor++];
    next->file.seekg(sample.at);
    for (size_t left = sample.size; left;) {
      auto chunk = std::min(left, buffer.size());
      next->file.read(buffer.data(), chunk);
      file.write(buffer.data(), chunk);
      left -= chunk;
    }
    sample.at = position;
    position += sample.size;
    next->pts += sample.delta;
  }
  out.data.clear();
  out.box("moov", [&] {
    out.box("mvhd", [&] {
      out.put(0x01000000);
      out.zeros(16);
      out.put(movie_scale);
      out.put(ticks, 8);
      out.put(0x10000);
      out.put(0x100, 2);
      out.zeros(10);
      out.matrix();
      out.zeros(24);
      out.put(streams.size() + 1);
    });
    for (size_t i = 0; i < streams.size(); ++i) streams[i].emit(out, static_cast<U32>(i + 1), ticks);
  });
  file.write(out.data.data(), out.data.size());
  file.close();
}
}  // namespace hdrshot::windows_recording

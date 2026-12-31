#pragma once

#include <d3d11.h>
#include <vpl/mfxvideo.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>

namespace hdrshot::qsv {

// oneVPL uses whole decimal kbit/s. Never negotiate a different cast budget.
unsigned cast_kbps(unsigned bps);

constexpr unsigned surface_extent(unsigned visible) { return (visible + 15u) & ~15u; }

enum class Backend { unsupported, nvidia, amd, intel };
constexpr Backend backend(unsigned vendor) {
  switch (vendor) {
    case 0x10de: return Backend::nvidia;
    case 0x1002: return Backend::amd;
    case 0x8086: return Backend::intel;
    default: return Backend::unsupported;
  }
}

struct Format {
  unsigned width, height, fps;
  bool hdr, p3;
  int quality;
  unsigned target_kbps{}, peak_kbps{};  // Zero for recording (CQP).
  bool manual_gop{};
  int primaries() const { return hdr ? 9 : p3 ? 12 : 1; }
  int transfer() const { return hdr ? 16 : 13; }
  int matrix() const { return hdr ? 9 : 1; }
};

struct Parameters {
  explicit Parameters(Format format);
  // ExtParam points into this object. Keep each query and result independent.
  Parameters(const Parameters&) = delete;
  Parameters& operator=(const Parameters&) = delete;
  bool matches(Format format) const;
  mfxVideoParam video{};
  mfxExtVideoSignalInfo signal{};
  mfxExtHEVCParam hevc{};
  mfxExtBuffer* extensions[2]{};
};

struct Sink {
  std::function<void()> accepted;
  std::function<void(void*, std::size_t, std::int64_t, bool)> stage;
  bool force_idr{};
};

// One operation in flight. The encoder may accept input with no output yet.
// The two API entry points can be replaced by deterministic driver fixtures.
class Stream {
 public:
  Stream(Format format, mfxSession session, mfxU32 buffer_size,
         decltype(&MFXVideoENCODE_EncodeFrameAsync) encode,
         decltype(&MFXVideoCORE_SyncOperation) sync);
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;
  void send(mfxFrameSurface1& surface, std::int64_t pts, const Sink& sink);
  void finish(const Sink& sink);

 private:
  bool submit(mfxFrameSurface1* input, std::int64_t pts, const Sink& sink);
  Format format_;
  mfxSession session_;
  decltype(&MFXVideoENCODE_EncodeFrameAsync) encode_;
  decltype(&MFXVideoCORE_SyncOperation) sync_;
  std::vector<mfxU8> bytes_;
  mfxU8* aligned_{};
  mfxU32 capacity_{};
  mfxBitstream stream_{};
  mfxEncodeCtrl control_{};
  struct Stamp {
    mfxU64 token;
    std::int64_t pts;
  };
  std::deque<Stamp> pending_;
  std::int64_t last_ = -1;
  mfxU64 token_{};
  bool first_ = true;
  bool closed_ = false;
};

struct Unavailable : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class Encoder {
 public:
  Encoder(ID3D11Device* device, Format format);
  ~Encoder();
  void send(ID3D11Texture2D* texture, std::int64_t pts, const Sink& sink);
  void change(unsigned target_kbps, unsigned peak_kbps, const Sink& sink);
  void finish(const Sink& sink);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hdrshot::qsv

#include <platform/windows/windows_recording_qsv.hpp>
#include <platform/windows/windows_recording_video_amf_vui.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iostream>
#include <thread>
#include <vector>

namespace {
using namespace hdrshot::qsv;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
constexpr Format sdr{512, 256, 60, false, false, 1};

void require(bool ok, const char* message) {
  if (!ok) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

template <typename Fn>
void must_fail(Fn fn, const char* message) {
  try {
    fn();
  } catch (const std::exception&) {
    return;
  }
  require(false, message);
}

void parameters() {
  require(backend(0x8086) == Backend::intel && backend(0x10de) == Backend::nvidia &&
              backend(0x1002) == Backend::amd && backend(0x1414) == Backend::unsupported &&
              backend(0) == Backend::unsupported,
          "select by actual display adapter vendor");
  for (const auto f : {sdr, Format{402, 242, 30, false, true, 0}, Format{1920, 1080, 120, true, false, 2}}) {
    Parameters p(f);
    const auto& m = p.video.mfx;
    const auto& frame = m.FrameInfo;
    require(p.matches(f), "requested settings must pass their own negotiation check");
    require(p.video.IOPattern == MFX_IOPATTERN_IN_VIDEO_MEMORY && m.CodecId == MFX_CODEC_HEVC &&
                m.CodecProfile == (f.hdr ? MFX_PROFILE_HEVC_MAIN10 : MFX_PROFILE_HEVC_MAIN) &&
                m.GopRefDist == 1 && m.RateControlMethod == MFX_RATECONTROL_CQP,
            "hardware surfaces, HEVC profile and no B frames");
    require(frame.FourCC == static_cast<mfxU32>(f.hdr ? MFX_FOURCC_P010 : MFX_FOURCC_NV12) &&
                frame.ChromaFormat == MFX_CHROMAFORMAT_YUV420 && frame.Shift == (f.hdr ? 1 : 0) &&
                frame.BitDepthLuma == (f.hdr ? 10 : 8) && frame.BitDepthChroma == frame.BitDepthLuma,
            "P010 carries HDR in the upper ten bits, SDR uses NV12");
    require(frame.FrameRateExtN == f.fps && frame.FrameRateExtD == 1 &&
                frame.Width == ((f.width + 15u) & ~15u) && frame.Height == ((f.height + 15u) & ~15u) &&
                p.hevc.PicWidthInLumaSamples == ((f.width + 7u) & ~7u) &&
                p.hevc.PicHeightInLumaSamples == ((f.height + 7u) & ~7u) &&
                !frame.CropX && !frame.CropY && frame.CropW == f.width && frame.CropH == f.height,
            "preserve visible aperture independently of HEVC and surface alignment");
    require(p.signal.ColourDescriptionPresent == 1 && !p.signal.VideoFullRange &&
                p.signal.ColourPrimaries == (f.hdr ? 9 : f.p3 ? 12 : 1) &&
                p.signal.TransferCharacteristics == (f.hdr ? 16 : 13) &&
                p.signal.MatrixCoefficients == (f.hdr ? 9 : 1),
            "limited-range 709, P3 and PQ colour descriptions");
    bool signal = false, hevc = false;
    for (unsigned i = 0; i < p.video.NumExtParam; ++i) {
      const auto* entry = p.video.ExtParam[i];
      signal |= entry == &p.signal.Header && entry->BufferId == MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
      hevc |= entry == &p.hevc.Header && entry->BufferId == MFX_EXTBUFF_HEVC_PARAM;
    }
    require(signal && hevc, "attach both typed extension buffers to encoder");
    p.signal.VideoFullRange = 1;
    require(!p.matches(f), "reject full-range override");
    p.signal.VideoFullRange = 0;
    p.video.mfx.FrameInfo.CropW -= 2;
    require(!p.matches(f), "reject driver crop change");
  }
  Parameters low({512, 256, 60, false, false, 0}), normal(sdr), high({512, 256, 60, false, false, 2});
  require(low.video.mfx.QPI > normal.video.mfx.QPI && normal.video.mfx.QPI > high.video.mfx.QPI &&
              low.video.mfx.QPP > normal.video.mfx.QPP && normal.video.mfx.QPP > high.video.mfx.QPP,
          "higher quality reduces I and P quantizers");
  normal.video.mfx.GopRefDist = 3;
  require(!normal.matches(sdr), "reject B frame negotiation");
  normal.video.mfx.GopRefDist = 1;
  normal.video.mfx.QPI = 0;
  require(!normal.matches(sdr), "reject default I quality");
  normal.video.mfx.QPI = normal.video.mfx.QPP;
  normal.video.mfx.QPP = low.video.mfx.QPP;
  require(!normal.matches(sdr), "reject a silently changed quality tier");
  normal.video.mfx.QPP = normal.video.mfx.QPI;
  normal.hevc.PicHeightInLumaSamples += 8;
  require(!normal.matches(sdr), "reject changed coded height");
  Parameters pq({512, 256, 60, true, false, 1});
  require(pq.video.mfx.QPP == normal.video.mfx.QPP + 12, "Main10 oneVPL QP offset");

  constexpr Format cast{1920, 1080, 60, true, false, 1, 4000, 5000};
  Parameters live(cast);
  auto& rate = live.video.mfx;
  require(live.matches(cast) && rate.RateControlMethod == MFX_RATECONTROL_VBR &&
              rate.TargetKbps == 4000 && rate.MaxKbps == 5000, "cast negotiates bounded VBR");
  rate.TargetKbps = 2000;
  rate.MaxKbps = 2500;
  require(!live.matches(cast), "changed bandwidth must fail");
  rate.BRCParamMultiplier = 2;
  require(live.matches(cast), "equivalent scaled bandwidth");
  rate.MaxKbps = 2499;
  require(!live.matches(cast), "scaled peak must still match exactly");
  rate.MaxKbps = 2500;
  rate.BRCParamMultiplier = 65535;
  require(!live.matches(cast), "a large multiplier cannot truncate the readback");
  rate.BRCParamMultiplier = 2;
  rate.RateControlMethod = MFX_RATECONTROL_CQP;
  require(!live.matches(cast), "no silent cast fallback to movie quality");
  must_fail([] { Parameters bad({512, 256, 60, false, false, 1, 4000, 3500}); },
            "QSV peak must cover target");
  require(cast_kbps(6'666'000) == 6666 && cast_kbps(32'000'000) == 32000 &&
              cast_kbps(65'535'000) == 65535, "decimal kbit/s has no hidden rounding");
  for (const auto bps : {0u, 999u, 6'666'664u, 65'536'000u})
    must_fail([bps] { (void)cast_kbps(bps); }, "reject unrepresentable cast budget");
  must_fail([] { Parameters bad({512, 256, 60, false, false, 1, 4000, 65536}); },
            "reject overflow before conversion to mfxU16");
}

// The 512x256 limited-range SPS is the same fixture used by the AMF test.
// Only the SPS is parsed. Surrounding NALs are sentinels for framing and copy bounds.
Bytes first_packet(bool centered, bool include_sps = true) {
  Bytes result{0, 0, 0, 1, 0x40, 1, 0x80};
  if (include_sps) {
    result.insert(result.end(), {
        0, 0, 0, 1, 0x42, 1, 1, 1, 0x60, 0, 0, 3, 0, 0xb0, 0, 0, 3, 0,
        0, 3, 0, 0xba, 0xa0, 4, 2, 1, 1, 0x72, 0xe4, 0x90, 0xa5, 0x64,
        0xb8, 0xff, 0xc0, 0, 0x40, 0, 0x5a, 0x80, 0x86, 0x80});
    if (centered)
      result.insert(result.end(), {0xd2, 8, 0, 0, 3, 0, 8, 0, 0, 3, 0, 0xf6, 0x20});
    else
      result.insert(result.end(), {0x82, 0, 0, 3, 0, 2, 0, 0, 3, 0, 0x3d, 0x88});
  }
  result.insert(result.end(), {0, 0, 0, 1, 0x44, 1, 0x80, 0, 0, 0, 1, 0x26, 1, 0xaf});
  return result;
}

const Bytes next_packet{0, 0, 0, 1, 2, 1, 0xc0};
enum class Behavior { busy_once, delayed, reorder, fail_sync, never_ready, bad_offset, empty,
                      missing_sps, no_output, b_frame, sync_timeout };

// Only the two driver calls are simulated. Parameters, bitstream allocation,
// submission retries, timestamp accounting, SPS handling and draining are production code.
struct Driver {
  Behavior behavior;
  unsigned calls{}, admissions{}, synced{};
  std::deque<mfxU64> queue;
  std::vector<std::int64_t> times;
  std::vector<bool> keyframes;
  std::vector<mfxU16> input_types;
  std::vector<Bytes> packets;
  mfxBitstream* pending{};
  explicit Driver(Behavior b) : behavior(b) {}

  mfxSession session() { return reinterpret_cast<mfxSession>(this); }
  Sink sink() {
    return {[this] { ++admissions; },
            [this](void* data, std::size_t n, std::int64_t pts, bool key) {
              require(data && n, "no invalid packets reach the writer");
              auto* first = static_cast<const std::uint8_t*>(data);
              packets.emplace_back(first, first + n);
              times.push_back(pts);
              keyframes.push_back(key);
            }};
  }
  static mfxStatus MFX_CDECL encode(mfxSession session, mfxEncodeCtrl* control, mfxFrameSurface1* surface,
                                    mfxBitstream* bits, mfxSyncPoint* point) {
    auto& d = *reinterpret_cast<Driver*>(session);
    require(reinterpret_cast<std::uintptr_t>(bits->Data) % 32 == 0, "32-byte bitstream alignment");
    ++d.calls;
    *point = nullptr;
    if (d.behavior == Behavior::never_ready || (d.behavior == Behavior::busy_once && d.calls == 1))
      return MFX_WRN_DEVICE_BUSY;
    if (surface) {
      d.input_types.push_back(control ? control->FrameType : mfxU16{});
      d.queue.push_back(surface->Data.TimeStamp);
      if ((d.behavior == Behavior::delayed || d.behavior == Behavior::reorder) && d.queue.size() == 1)
        return MFX_ERR_MORE_DATA;
    }
    if (d.queue.empty() || d.behavior == Behavior::no_output) return MFX_ERR_MORE_DATA;
    require(!d.pending, "previous sync must complete before storage is reused");
    d.pending = bits;
    *point = reinterpret_cast<mfxSyncPoint>(&d);
    return MFX_ERR_NONE;
  }
  static mfxStatus MFX_CDECL sync(mfxSession session, mfxSyncPoint point, mfxU32) {
    auto& d = *reinterpret_cast<Driver*>(session);
    require(d.pending && point == reinterpret_cast<mfxSyncPoint>(&d), "wait for returned sync point");
    require(d.admissions > d.synced, "encoder admission precedes waiting for output");
    if (d.behavior == Behavior::fail_sync) return MFX_ERR_DEVICE_FAILED;
    if (d.behavior == Behavior::sync_timeout) {
      std::this_thread::sleep_for(20ms);
      return MFX_WRN_IN_EXECUTION;
    }
    auto& bs = *d.pending;
    d.pending = nullptr;
    const bool first = d.synced++ == 0;
    bs.TimeStamp = d.behavior == Behavior::reorder ? d.queue.back() : d.queue.front();
    d.queue.pop_front();
    bs.FrameType = static_cast<mfxU16>(first ? MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_I | MFX_FRAMETYPE_REF
                                           : MFX_FRAMETYPE_P | MFX_FRAMETYPE_REF);
    const auto packet = first ? first_packet(false, d.behavior != Behavior::missing_sps) : next_packet;
    if (d.behavior == Behavior::b_frame) bs.FrameType = MFX_FRAMETYPE_B;
    require(bs.Data && bs.MaxLength >= 7 + packet.size(), "driver output buffer");
    std::fill_n(bs.Data, 7, 0xcc);
    std::copy(packet.begin(), packet.end(), bs.Data + 7);
    bs.DataOffset = d.behavior == Behavior::bad_offset ? bs.MaxLength - 1 : 7;
    bs.DataLength = d.behavior == Behavior::empty ? 0 : static_cast<mfxU32>(packet.size());
    return MFX_ERR_NONE;
  }
};

void successful_stream(Behavior mode, bool manual_gop = false) {
  Driver d(mode);
  auto format = sdr;
  format.manual_gop = manual_gop;
  Stream stream(format, d.session(), 4096, Driver::encode, Driver::sync);
  const auto sink = d.sink();
  mfxFrameSurface1 a{}, b{};
  stream.send(a, 0, sink);
  require(d.admissions == 1, "busy retries must not double count admissions");
  if (mode == Behavior::delayed)
    require(d.packets.empty() && !d.synced, "MORE_DATA accepts a frame without producing a packet");
  else
    require(d.calls == 2 && d.packets.size() == 1, "busy retry delivers first frame exactly once");
  // This PTS is deliberately not an exact number of 90 kHz ticks.
  stream.send(b, 166667, sink);
  if (mode == Behavior::delayed) require(d.packets.size() == 1, "one delayed frame remains");
  stream.finish(sink);
  require(d.admissions == 2 && d.synced == 2 && d.queue.empty() && !d.pending,
          "flush delayed packets without new admissions");
  require(d.times == std::vector<std::int64_t>{0, 166667} &&
              d.keyframes == std::vector<bool>{true, false},
          "retain exact media timestamps and IDR flags");
  require(d.packets == std::vector<Bytes>{first_packet(true), next_packet},
          "respect data offset, center SPS chroma and preserve picture bytes");
  const auto predicted = static_cast<mfxU16>(manual_gop ? MFX_FRAMETYPE_P | MFX_FRAMETYPE_REF : 0);
  require(d.input_types == std::vector<mfxU16>{MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF, predicted},
          "closed GOP explicitly controls each submitted frame without changing legacy input");
}

void reset_at_nonzero_pts() {
  Driver d(Behavior::delayed);
  auto cast = sdr;
  cast.target_kbps = cast.peak_kbps = 2000;
  Stream stream(cast, d.session(), 4096, Driver::encode, Driver::sync);
  mfxFrameSurface1 first{};
  const auto sink = d.sink();
  stream.send(first, 12500000, sink);
  require(d.times.empty(), "driver withholds first cast packet");
  stream.finish(sink);
  require(d.times == std::vector<std::int64_t>{12500000} && d.keyframes.front(),
          "cast replacement session continues the original clock");
  Driver other(Behavior::delayed);
  Stream movie(sdr, other.session(), 4096, Driver::encode, Driver::sync);
  must_fail([&] { movie.send(first, 12500000, other.sink()); }, "movie must still begin at zero");
}

// Real x265 SPS samples from 402x242 testsrc2 (with a conformance window).
// Other NALs are sentinels. Pixel equality is checked separately by decoding.
void color_headers() {
  using hdrshot::windows_recording_video_detail::center_qsv_headers;
  struct Sample { int primaries, transfer, matrix; unsigned depth; Bytes sps; };
  const Sample samples[] = {
      {1, 13, 1, 8,
       {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x3c, 0xa0, 0x0d, 0x08, 0x04, 0x07, 0x11,
        0x11, 0x96, 0xe9, 0x29, 0x30, 0xbc, 0x05, 0xa8, 0x08, 0x68, 0x08, 0x20,
        0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03, 0xc1}},
      {12, 13, 1, 8,
       {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x3c, 0xa0, 0x0d, 0x08, 0x04, 0x07, 0x11,
        0x11, 0x96, 0xe9, 0x29, 0x30, 0xbc, 0x05, 0xa8, 0x60, 0x68, 0x08, 0x20,
        0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03, 0xc1}},
      {9, 16, 9, 10,
       {0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x03, 0x00, 0x3c, 0xa0, 0x0d, 0x08, 0x04, 0x07, 0x11,
        0x10, 0xd9, 0x6e, 0x92, 0x93, 0x0b, 0xc0, 0x5a, 0x84, 0x88, 0x04, 0x82,
        0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x3c, 0x10}}};
  for (const auto& s : samples) {
    Bytes unit{0, 0, 1, 0x40, 1, 0x80, 0, 0, 1};
    unit.insert(unit.end(), s.sps.begin(), s.sps.end());
    unit.insert(unit.end(), {0, 0, 1, 0x44, 1, 0x80, 0, 0, 1, 0x26, 1, 0x81});
    bool key = false;
    auto normalize = [&](unsigned w, unsigned h, unsigned depth, int primaries) {
      return center_qsv_headers(unit, primaries, s.transfer, s.matrix, {w, h, depth}, true, key);
    };
    auto result = normalize(402, 242, s.depth, s.primaries);
    require(!result.empty() && key, "real SPS and IDR recognized");
    unit = result;
    require(normalize(402, 242, s.depth, s.primaries) == result, "centering is idempotent");
    must_fail([&] { normalize(400, 242, s.depth, s.primaries); }, "wrong width");
    must_fail([&] { normalize(402, 240, s.depth, s.primaries); }, "wrong height");
    must_fail([&] { normalize(402, 242, 18 - s.depth, s.primaries); }, "wrong depth");
    must_fail([&] { normalize(402, 242, s.depth, s.primaries == 1 ? 12 : 1); }, "wrong primaries");
    unit.back() = 0x01;
    must_fail([&] { normalize(402, 242, s.depth, s.primaries); }, "first slice required");
  }
}

void interrupted(bool during_drain) {
  Driver d(Behavior::delayed);
  Stream stream(sdr, d.session(), 1024, Driver::encode, Driver::sync);
  const auto sink = d.sink();
  mfxFrameSurface1 a{}, b{}, c{};
  stream.send(a, 0, sink);
  stream.send(b, 166667, sink);
  d.behavior = Behavior::fail_sync;
  must_fail([&] {
    if (during_drain) stream.finish(sink);
    else stream.send(c, 333333, sink);
  }, "report the original failure");
  const auto calls = d.calls;
  stream.finish(sink);
  require(d.calls == calls && d.pending && d.times == std::vector<std::int64_t>{0},
          "retain the complete prefix without reusing an outstanding operation");
}

void failures() {
  for (auto mode : {Behavior::fail_sync, Behavior::bad_offset, Behavior::empty, Behavior::missing_sps,
                    Behavior::no_output, Behavior::reorder, Behavior::never_ready,
                    Behavior::sync_timeout, Behavior::b_frame}) {
    Driver d(mode);
    Stream stream(sdr, d.session(), 4096, Driver::encode, Driver::sync);
    const auto sink = d.sink();
    mfxFrameSurface1 a{}, b{};
    auto start = std::chrono::steady_clock::now();
    must_fail([&] {
      stream.send(a, 0, sink);
      if (mode == Behavior::reorder) stream.send(b, 166667, sink);
      stream.finish(sink);
    }, "damaged, reordered, missing or timed out driver output must fail");
    require(d.packets.empty(), "invalid first packet must never be staged");
    if (mode == Behavior::never_ready)
      require(d.calls > 1 && !d.admissions && std::chrono::steady_clock::now() - start < 5s,
              "bound device-busy retries and do not accept the input");
  }
}
}  // namespace

int main() {
  parameters();
  reset_at_nonzero_pts();
  color_headers();
  must_fail([] { Encoder missing(nullptr, sdr); }, "reject missing D3D11 device");
  successful_stream(Behavior::busy_once);
  successful_stream(Behavior::delayed);
  successful_stream(Behavior::delayed, true);
  interrupted(false);
  interrupted(true);
  failures();
}

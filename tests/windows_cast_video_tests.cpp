#include "platform/windows/windows_cast_video_pixels.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
using namespace hdrshot;
using namespace windows_cast::video_detail;

// Two synthetic 96x72 fixed-colour pictures per sequence (Annex B x265,
// zero latency, no B, repeat headers, no encoder SEI). Expected Y/Cb/Cr
// values below were independently decoded with FFmpeg.
constexpr auto stream_pq_420_0 = "0000000140010c01ffff02200000030090000003000003001eba02400000000142010102200000030090000003000003001ea0308147cad96e92930b9a848804d208000003000800000301e040000000014401c07183120000012801add91ce0d1166fa309cd5680077082508dde8a971f";
constexpr auto stream_pq_420_1 = "000000010201d0097887b7a42452d1b8b9c1a8973c4a7ba8b4b66431f53180";
constexpr auto stream_709_420_0 = "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea0308147cb96e92930b9a808680d2080000003008000001e04000000014401c07183120000012801add930e0c7a617a881ffc0d293808ff7a012c479888c8c6596e080";
constexpr auto stream_709_420_1 = "000000010201d00978836de7259556cbc1fb1494ad8d42ba1ba7b579d4";
constexpr auto stream_p3_420_0 = "0000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea0308147cb96e92930b9a860680f08000003000800000301e040000000014401c07183120000012801add930e0c7a617a881ffc0d293808ff7a012c479888c8c6596e080";
constexpr auto stream_p3_420_1 = "000000010201d00978836de7259556cbc1fb1494ad8d42ba1ba7b579d4";
constexpr auto stream_pq_444_0 = "0000000140010c01ffff0408000003009c0800000300001eba0240000000014201010408000003009c0800000300001e90061028f896cb7494985cd424402784000003000400000300f020000000014401c070306031200000012801add91ce0d1166fa309cd5680077082508dde8a971f";
constexpr auto stream_pq_444_1 = "000000010201d0097887b7a42452d1b8b9c1a8973c4a7ba8b4b66431f53180";
constexpr auto stream_709_444_0 = "0000000140010c01ffff0408000003009e0800000300001eba0240000000014201010408000003009e0800000300001e90061028f89cb7494985cd4043407840000003004000000f02000000014401c070306031200000012801add930e0c7a617a881ffc0d293808ff7a012c479888c8c6596e080";
constexpr auto stream_709_444_1 = "000000010201d00978836de7259556cbc1fb1494ad8d42ba1ba7b579d4";

struct Example {
  const char* name;
  bool full;
  const char* idr;
  const char* delta;
  CastMedia media() const {
    const auto colour = QString::fromLatin1(name);
    return {QSize(96, 72), colour == QStringLiteral("pq") ? 10 : 8,
            full ? 444 : 420, colour, false};
  }
};

constexpr Example examples[]{
    {"709", false, stream_709_420_0, stream_709_420_1},
    {"p3",  false, stream_p3_420_0, stream_p3_420_1},
    {"pq",  false, stream_pq_420_0, stream_pq_420_1},
    {"709", true, stream_709_444_0, stream_709_444_1},
    {"pq",  true, stream_pq_444_0, stream_pq_444_1}};

template<class F> void reject(F check) {
  try { check(); }
  catch (const std::runtime_error&) { return; }
  throw std::runtime_error("malformed cast unit accepted");
}

void bad_headers() {
  const auto idr = QByteArray::fromHex(examples[0].idr);
  const auto format = Format(examples[0].media());
  const auto validate = [](const QByteArray& b, const Format& f, bool first, bool key) {
    return validate_access_unit({reinterpret_cast<const std::uint8_t*>(b.constData()),
                                 static_cast<size_t>(b.size())}, f, first, key);
  };
  require(validate(idr, format, true, true) == true);
  reject([&] { validate(idr, format, true, false); });
  reject([&] { validate(idr, Format(examples[1].media()), true, true); });
  reject([&] { validate(idr, Format(examples[2].media()), true, true); });
  reject([&] { validate(idr, Format(examples[3].media()), true, true); });
  reject([&] { validate(idr.left(12), format, true, true); });
  reject([&] { validate(QByteArray::fromHex("0000012801af"), format, false, true); });
  reject([&] { validate(QByteArray::fromHex(examples[0].delta), format, true, false); });
  reject([&] { validate(idr + idr, format, true, true); });
  auto wrong = examples[0].media();
  wrong.size.setWidth(94);
  reject([&] { validate(idr, Format(wrong), true, true); });
}

void storage_lifetime() {
  MediaRuntime runtime;
  OutputStorage storage;
  constexpr DWORD flags = MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE | MFT_OUTPUT_STREAM_WHOLE_SAMPLES;
  constexpr MFT_OUTPUT_STREAM_INFO info{flags, 4096, 0};
  auto first = storage.prepare(info);
  check_hresult(first.sample->SetSampleTime(777));
  check_hresult(first.sample->SetSampleDuration(111));
  check_hresult(first.sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE));
  check_hresult(first.sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE));
  check_hresult(first.buffer->SetCurrentLength(64));
  // Hold references in this test only to make address comparisons unambiguous.
  const auto original = first.buffer;
  require(storage.prepare(info).buffer.get() != original.get());
  storage.reclaim(first, first.sample.get(), info);
  require(!first.sample && !first.buffer);
  auto next = storage.prepare(info);
  require(next.buffer.get() == original.get());
  DWORD length{}, sample_flags{};
  UINT32 attributes{};
  LONGLONG value{};
  check_hresult(next.buffer->GetCurrentLength(&length));
  check_hresult(next.sample->GetSampleFlags(&sample_flags));
  check_hresult(next.sample->GetCount(&attributes));
  require(!length && !sample_flags && !attributes);
  require(next.sample->GetSampleTime(&value) == MF_E_NO_SAMPLE_TIMESTAMP);
  require(next.sample->GetSampleDuration(&value) == MF_E_NO_SAMPLE_DURATION);
  storage.reclaim(next, nullptr, info);
  require(storage.prepare(info).buffer.get() != original.get());
  check_hresult(next.sample->RemoveAllBuffers());
  auto other = storage.prepare(info);
  check_hresult(next.sample->AddBuffer(other.buffer.get()));
  storage.reclaim(next, next.sample.get(), info);
  auto fresh = storage.prepare(info);
  require(fresh.buffer.get() != original.get() && fresh.buffer.get() != other.buffer.get());

  auto remember = [&](MFT_OUTPUT_STREAM_INFO spec) {
    auto out = storage.prepare(spec);
    auto buffer = out.buffer;
    storage.reclaim(out, out.sample.get(), spec);
    return buffer;
  };
  auto prior = remember(info);
  require(remember({flags, 8192, 0}).get() != prior.get());
  prior = remember(info);
  require(remember({flags, 4096, MF_16_BYTE_ALIGNMENT}).get() != prior.get());
  prior = remember(info);
  require(remember({flags | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES, 4096, 0}).get() != prior.get());
  prior = remember(info);
  auto provided = storage.prepare({MFT_OUTPUT_STREAM_PROVIDES_SAMPLES, 0, 0});
  require(!provided.sample && !provided.buffer);
  require(remember(info).get() != prior.get());
  constexpr MFT_OUTPUT_STREAM_INFO variable{0, 4096, 0};
  prior = remember(variable);
  require(remember(variable).get() != prior.get());
  prior = remember(info);
  // STREAM_CHANGE invalidates storage even for identical byte counts.
  storage.reset();
  require(remember(info).get() != prior.get());
  reject([&] { storage.prepare({flags, 0, 0}); });
  reject([&] { storage.prepare({flags, 256u * 1024u * 1024u + 1, 0}); });
}

void interrupted_upload() {
  const auto& example = examples[0];
  struct UploadError {};
  int seen{};
  try {
    Decoder decoder(Format{example.media()});
    auto fail = [&](const Picture& frame) {
      require(frame.pts_us == 0);
      ++seen;
      throw UploadError{};
    };
    decoder.push(0, true, QByteArray::fromHex(example.idr), fail);
    decoder.drain(fail);
  } catch (const UploadError&) {
    require(seen == 1);
    return;
  }
  throw std::runtime_error("missing upload failure");
}

struct Offscreen {
  WindowsD3DDevice gpu;
  com_ptr<ID3D11Texture2D> target, readback;
  com_ptr<ID3D11RenderTargetView> view;

  Offscreen() {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 96;
    desc.Height = 72;
    desc.ArraySize = desc.SampleDesc.Count = desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, target.put()));
    check_hresult(gpu.device->CreateRenderTargetView(target.get(), nullptr, view.put()));
    desc.BindFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, readback.put()));
  }

  std::shared_ptr<const WindowsDisplayTransform> display(unsigned mode) {
    WindowsDisplayInfo info{};
    info.advanced_color_mode = mode;
    info.source_white = {mode == 2, 200};
    if (mode == 0) {
      WindowsIccProfile::Curve curve;
      curve.type = 0;
      curve.parameters[0] = 2.2f;
      constexpr std::array<float, 9> identity{1,0,0, 0,1,0, 0,0,1};
      info.icc_profile = std::make_shared<const WindowsIccProfile>(
          "cast-synthetic-p3-gamma22", std::array{curve, curve, curve}, identity, identity);
    }
    const auto transform = WindowsDisplayTransform::create(gpu.device.get(), info);
    require(bool(transform) && transform.value()->effective_mode() == mode);
    return transform.value();
  }

  std::array<float, 4> draw(Pixels& pixels, bool hdr, bool mapping, unsigned column = 0) {
    return draw(pixels, *display(hdr ? 2 : 1), mapping, column);
  }

  std::array<float, 4> draw(Pixels& pixels, const WindowsDisplayTransform& transform,
                            bool mapping, unsigned column = 0) {
    pixels.draw(transform, mapping, view.get());
    gpu.context->CopyResource(readback.get(), target.get());
    D3D11_MAPPED_SUBRESOURCE data{};
    check_hresult(gpu.context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &data));
    std::array<float, 4> value{};
    std::memcpy(value.data(), static_cast<const std::uint8_t*>(data.pData) +
                                  column * sizeof(value), sizeof(value));
    gpu.context->Unmap(readback.get(), 0);
    require(value[3] == 1 && std::isfinite(value[0] + value[1] + value[2]));
    return value;
  }
};

// Exercise the actual P010 upload and shader even on systems without an HEVC MFT.
void rwtmo_vectors(Offscreen& screen) {
  Pixels pixels(screen.gpu, Format(examples[2].media()));
  std::array<std::uint16_t, 96 * 108> samples{};
  const auto upload = [&](unsigned y, unsigned cb, unsigned cr) {
    std::fill_n(samples.begin(), 96 * 72, static_cast<std::uint16_t>(y << 6));
    for (size_t i = 96 * 72; i < samples.size(); i += 2) {
      samples[i] = static_cast<std::uint16_t>(cb << 6);
      samples[i + 1] = static_cast<std::uint16_t>(cr << 6);
    }
    pixels.upload({reinterpret_cast<const std::uint8_t*>(samples.data()), 192, 72, true, 0});
  };
  // Independent ST 2084 luminance and Skia RWTMO (1000/203) neutral references.
  struct Neutral { unsigned y; float nits, relative; };
  constexpr Neutral neutrals[]{
      {64, 0, 0}, {509, 99.912798f, .2460906f}, {572, 201.490078f, .4962810f},
      {573, 203.702958f, .5017236f}, {636, 401.454938f, .7417761f},
      {722, 993.730759f, .9983437f}, {723, 1004.191904f, 1}, {724, 1014.762441f, 1},
      {763, 1526.160289f, 1}, {940, 10000, 1}};
  using RGB = std::array<float, 3>;
  for (unsigned mode : {0u, 1u, 2u}) {
    const auto display = screen.display(mode);
    // Mode 0 takes linear P3 through the synthetic ICC. Modes 1/2 use
    // independent BT.2020 -> BT.709 reference values, before SDR clipping.
    const auto expected = [&](RGB nits, RGB relative, bool mapping) {
      if (mode == 2 || !mapping) {
        relative = nits;
        for (auto& v : relative) v /= mode == 2 ? 80.f : 203.f;
      }
      if (mode == 0) relative = display->reference_cpu(relative);
      if (mode != 2) for (auto& v : relative) v = std::clamp(v, 0.f, 1.f);
      return relative;
    };
    const auto check = [&](unsigned y, unsigned cb, unsigned cr, RGB nits, RGB relative) {
      upload(y, cb, cr);
      const auto plain = screen.draw(pixels, *display, false);
      const auto mapped = screen.draw(pixels, *display, true);
      const auto off = expected(nits, relative, false);
      const auto on = expected(nits, relative, true);
      float error{};
      for (int c = 0; c < 3; ++c) {
        error = std::max(error, std::abs(plain[c] - off[c]));
        error = std::max(error, std::abs(mapped[c] - on[c]));
      }
      std::printf("P010 %u/%u/%u mode=%u off=(%.7f %.7f %.7f) on=(%.7f %.7f %.7f) maxError=%.7f\n",
                  y, cb, cr, mode, plain[0], plain[1], plain[2], mapped[0], mapped[1], mapped[2], error);
      require(error < (mode == 2 ? .015f : .0005f));
      if (mode == 2) require(plain == mapped);
      return mapped;
    };
    RGB previous{-1, -1, -1};
    for (const auto [y, n, s] : neutrals) {
      const auto rgb = check(y, 512, 512, {n,n,n}, {s,s,s});
      for (int c = 0; c < 3; ++c) {
        if (mode != 2 && y >= 723) require(std::abs(rgb[c] - 1.f) < .00001f);
        if (mode == 2 || y <= 723) require(rgb[c] > previous[c]);
        previous[c] = rgb[c];
      }
    }
    // Y/Cb/Cr 509/550/584 maps to linear BT.2020 (.6648118,.1238529,.4609143).
    // The non-neutral result separates maxRGB gain from a luminance shoulder.
    if (mode == 0)
      check(509, 550, 584, {391.174086f,40.058095f,220.616388f}, {.82997842f,.08499373f,.46809555f});
    else
      check(509, 550, 584, {470.154179f,25.291226f,231.465442f}, {.99755540f,.05366197f,.49111464f});

    std::array<std::uint8_t, 96 * 108> sdr{};
    sdr.fill(128);
    for (const auto& example : {examples[0], examples[1]}) {
      Pixels source(screen.gpu, Format(example.media()));
      source.upload({sdr.data(), 96, 72, true, 0});
      require(screen.draw(source, *display, false) == screen.draw(source, *display, true));
    }
  }
  std::puts("PASS cast GPU RWTMO vectors, synthetic ICC / SDR / HDR, SDR input unchanged");
}

void verify_pixel(const Picture& frame, const Format& f, unsigned index) {
  require(frame.pts_us == index * 16667);
  const unsigned u = f.ten ? 512 : 87, v = f.ten ? 512 : 144;
  for (unsigned row : {0u, 71u}) {
    // The second compressed PQ picture decodes to 763 at the top and
    // 764 at the bottom in both reference streams, despite uniform input.
    const unsigned y = f.ten ? (index ? (row ? 764 : 763) : 724) : (index ? 209 : 200);
    auto* ptr = frame.data + frame.pitch * row;
    if (f.full_chroma) {
      std::uint32_t pixel{};
      std::memcpy(&pixel, ptr, 4);
      const auto expected = f.ten ? u | (y << 10) | (v << 20) : v | (u << 8) | (y << 16);
      require((pixel & (f.ten ? 0x3fffffff : 0xffffff)) == expected);
    } else {
      require(frame.centered == !f.p3);
      const auto* uv = frame.data + (frame.storage_height + row / 2) * frame.pitch;
      if (f.ten) {
        const auto load = [](const unsigned char* p) { return (p[0] | unsigned(p[1]) << 8) >> 6; };
        require(load(ptr) == y && load(uv) == u && load(uv + 2) == v);
      } else {
        require(ptr[0] == y && uv[0] == u && uv[1] == v);
      }
    }
  }
}

// New x265 instances, 60 Hz, ultrafast/zerolatency, level-idc=3.0,
// constrained-intra=1, weightp=1, chromaloc=1. All three parameter sets
// change. Each new sequence has two neutral frames (FFmpeg reference).
constexpr auto rebuilt_709 = "0000000140010c01ffff01600000030090000003000003005aba02400000000142010101600000030090000003000003005aa0308147cb96e92930b9a808680d2080000003008000001e04000000014401c07bd0890000012801ade0d117ffdf62e645dd7f6ef7f33380";
constexpr auto rebuilt_pq = "0000000140010c01ffff02200000030090000003000003005aba02400000000142010102200000030090000003000003005aa0308147cad96e92930b9a848804d208000003000800000301e040000000014401c07bd0890000012801ade0d117ffdf62e645dd7f6ef7f33380";
constexpr auto rebuilt_p3 = "0000000140010c01ffff01600000030090000003000003005aba02400000000142010101600000030090000003000003005aa0308147cb96e92930b9a860680d2080000003008000001e04000000014401c07bd0890000012801ade0d117ffdf62e645dd7f6ef7f33380";
constexpr auto rebuilt_709_ten = "0000000140010c01ffff02200000030090000003000003005aba02400000000142010102200000030090000003000003005aa0308147cad96e92930b9a808680d208000003000800000301e040000000014401c07bd0890000012801ade0d117ffdf62e645dd7f6ef7f33380";
constexpr auto rebuilt_709_wide = "0000000140010c01ffff01600000030090000003000003005aba02400000000142010101600000030090000003000003005aa0388147cb96e92930b9a808680d2080000003008000001e04000000014401c07bd0890000012801ade0d117ffdf62e67a426085806e800044c0";

QByteArray parameter_set(const QByteArray& idr, int type) {
  const auto prefix = QByteArray::fromHex("000001");
  const auto start = idr.indexOf(prefix + char(type << 1));
  require(start >= 0);
  auto end = idr.indexOf(prefix, start + 5);
  while (end > start + 5 && !idr.at(end - 1)) --end;
  require(end > start + 5);
  return idr.mid(start + 5, end - start - 5);
}

void encoder_restart(const Example& original, const char* idr, const char* delta) {
  const auto first = QByteArray::fromHex(original.idr);
  const auto second = QByteArray::fromHex(idr);
  for (int type : {32, 33, 34})
    require(parameter_set(first, type) != parameter_set(second, type));

  const Format format(original.media());
  Decoder decoder(format);
  unsigned count{};
  auto receive = [&](const Picture& frame) {
    require(count < 4 && frame.pts_us == count * 16667 && frame.centered);
    if (count < 2) {
      verify_pixel(frame, format, count);
    } else {
      const auto sample = [&](const std::uint8_t* p) -> unsigned {
        return format.ten ? (p[0] | unsigned(p[1]) << 8) >> 6 : p[0];
      };
      const unsigned bytes = format.ten ? 2 : 1;
      const unsigned scale = format.ten ? 4 : 1;
      for (unsigned y = 0; y < 72; ++y) {
        const auto* row = frame.data + y * frame.pitch;
        const auto* uv = frame.data + (frame.storage_height + y / 2) * frame.pitch;
        for (unsigned x = 0; x < 96; ++x) {
          require(sample(row + x * bytes) == (count == 2 ? 50 : 70) * scale);
          require(sample(uv + x * bytes) == 128 * scale);
        }
      }
    }
    ++count;
  };
  decoder.push(0, true, first, receive);
  decoder.push(16667, false, QByteArray::fromHex(original.delta), receive);
  if (!format.ten) {
    // Each IDR is valid in isolation. Only one negotiated attribute differs.
    // Reject before MFT input and leave the timestamp available for the valid IDR.
    auto incompatible = [&](const char* hex, CastMedia actual) {
      const auto packet = QByteArray::fromHex(hex);
      require(validate_access_unit({reinterpret_cast<const std::uint8_t*>(packet.constData()),
                                    static_cast<size_t>(packet.size())}, Format(actual), true, true) == true);
      reject([&] { decoder.push(33334, true, packet, [](const Picture&) {}); });
    };
    incompatible(rebuilt_p3, examples[1].media());
    auto ten = original.media();
    ten.bits = 10;
    incompatible(rebuilt_709_ten, ten);
    auto wide = original.media();
    wide.size.setWidth(112);
    incompatible(rebuilt_709_wide, wide);
  }
  // Same decoder, no generation reset, flush or drain between the two encoders.
  decoder.push(33334, true, second, receive);
  decoder.push(50001, false, QByteArray::fromHex(delta), receive);
  decoder.drain(receive);
  require(count == 4);
  std::printf("PASS %s encoder restart, changed VPS/SPS/PPS, 4 MFT frames\n", original.name);
}

void run(const Example& sample, Offscreen& screen) {
  const auto format = Format(sample.media());
  Decoder decoder(format);
  Pixels pixels(screen.gpu, format);
  unsigned count{};
  auto receive = [&](const Picture& frame) {
    verify_pixel(frame, format, count);
    pixels.upload(frame);
    const auto plain = screen.draw(pixels, false, false);
    const auto mapped = screen.draw(pixels, false, true);
    if (format.pq) {
      const auto hdr = screen.draw(pixels, true, false);
      const auto hdr_mapped = screen.draw(pixels, true, true);
      // ST 2084 reference for codes 724 and 763, converted to scRGB at 80 nits.
      const auto reference = count ? 19.077004f : 12.684531f;
      // Both neutral frames exceed the shared 1000 nit peak.
      require(hdr == hdr_mapped);
      for (int c = 0; c < 3; ++c) {
        require(std::abs(hdr[c] - reference) < .015f);
        require(plain[c] == 1 && std::abs(mapped[c] - 1.f) < .00001f);
      }
    } else {
      // Independent limited-range 709 matrix, sRGB EOTF and optional P3
      // conversion to D65 scRGB. Distinguish the two SDR primaries explicitly.
      static constexpr float reference[][2][3]{
          {{.895687f, .675726f, .214543f}, {.985873f, .752509f, .254624f}},
          {{.945165f, .666475f, .164901f}, {1.f, .742694f, .201112f}}};
      require(plain == mapped && count < 2);
      for (int c = 0; c < 3; ++c)
        require(std::abs(plain[c] - reference[format.p3][count][c]) < .0001f);
    }
    ++count;
  };
  decoder.push(0, true, QByteArray::fromHex(sample.idr), receive);
  decoder.push(16667, false, QByteArray::fromHex(sample.delta), receive);
  decoder.drain(receive);
  decoder.drain(receive);
  require(count == 2);
  reject([&] { decoder.push(33333, true, QByteArray::fromHex(sample.idr), receive); });
  std::printf("PASS %s %u / %u MFT decode + offscreen render\n",
              sample.name, format.ten ? 10 : 8, format.full_chroma ? 444 : 420);
}

void chroma_positions(Offscreen& screen) {
  // A single horizontal Cb step. The second luma sample interpolates
  // 25% of the step for center siting, 50% for left siting.
  const Format format(examples[0].media());
  Pixels pixels(screen.gpu, format);
  std::array<std::uint8_t, 96 * 108> bytes{};
  bytes.fill(128);
  for (unsigned row = 72; row < 108; ++row) bytes[row * 96 + 2] = 176;
  for (bool centered : {false, true}) {
    pixels.upload({bytes.data(), 96, 72, centered, 0});
    const auto rgb = screen.draw(pixels, false, false, 1);
    const auto cb = centered ? 12.f : 24.f;
    const auto blue = 112.f / 219.f + 1.8556f * cb / 224.f;
    require(std::abs(rgb[2] - std::pow((blue + .055f) / 1.055f, 2.4f)) < .0001f);
  }
}
}  // namespace

int main(int argc, char** argv) {
  try {
    require(argc == 1 || (argc == 2 && std::strcmp(argv[1], "--rwtmo") == 0));
    Offscreen screen;
    rwtmo_vectors(screen);
    if (argc == 2) return 0;
    bad_headers();
    storage_lifetime();
    interrupted_upload();
    encoder_restart(examples[0], rebuilt_709, "000000010201d00978a4982e20dc9a8202");
    encoder_restart(examples[2], rebuilt_pq, "000000010201d00978a4982e21f0998774");
    chroma_positions(screen);
    for (const auto& sample : examples) run(sample, screen);
  } catch (const DecoderUnavailable&) {
    std::puts("System HEVC decoder unavailable for this format");
    return 77;
  } catch (const winrt::hresult_error& error) {
    std::fprintf(stderr, "Video HRESULT %08x\n", static_cast<unsigned>(error.code()));
    return 1;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}

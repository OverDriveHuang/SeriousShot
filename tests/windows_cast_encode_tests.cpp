// Exercise the same private converter, hardware APIs and pre-mux tap as the
// Windows recorder. No extra exported source path in the application binary.
#include "platform/windows/windows_recording_video.cpp"
#include "platform/windows/windows_cast_video_bitstream.hpp"
#include "windows_cast_source.hpp"

#include <QCoreApplication>
#include <QtEndian>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iostream>
#include <source_location>
#include <string_view>

namespace hdrshot {
namespace {
constexpr int resume_frame = 47;

struct Trial {
  int seconds{};  // Nonzero emits a fixed-duration external stream.
  int height{720};
  bool adaptive{};
  int ceiling{60};
  CastPreference preference{CastPreference::smooth};
  bool ssc2{}, dynamic{}, moonlight{}, selected_adapter{}, rate_switches{};
  static constexpr std::array switched_rates{60, 15, 30};
  bool nvenc_only() const { return height > 720; }
  bool pause_and_resume() const { return !seconds && !adaptive && !moonlight; }
  int fps() const { return seconds || moonlight ? ceiling : 30; }
  int frames() const { return rate_switches ? 105 : adaptive ? 180 : seconds ? seconds * fps() : moonlight ? fps() + 6 : 75; }
  int rate_segment(int frame) const { return frame < 60 ? 0 : frame < 75 ? 1 : 2; }
  bool static_joins() const { return moonlight && !seconds; }
  int last_change() const { return rate_switches ? 61 : 42; }
  int last_join() const { return rate_switches ? 67 : 54; }
  int shared_idr() const { return rate_switches ? 75 : 60; }
  std::uint64_t held_marker(int frame) const {
    return frame < last_join() ? 3u : rate_switches ? 5u : 4u;
  }
  Ticks stamp(int frame) const {
    if (!rate_switches) return Ticks(frame) * 10'000'000 / fps();
    const auto segment = rate_segment(frame);
    constexpr std::array starts{0, 60, 75};
    return segment * 10'000'000LL + (frame - starts[segment]) * 10'000'000LL / switched_rates[segment];
  }
};

void verify(bool ok, std::source_location at = std::source_location::current()) {
  if (!ok) throw std::runtime_error(std::string("Unexpected synthetic encoder output at line ") +
                                    std::to_string(at.line()) + " in " + at.function_name());
}

// Manual test only. Write the test driver's I/V + PTS records, not a wire
// packet. The driver supplies generation and session information separately.
// The parent drains the pipe and paces delivery against the original PTS.
void write_pipe(std::span<const std::uint8_t> data) {
  const auto pipe = GetStdHandle(STD_OUTPUT_HANDLE);
  while (!data.empty()) {
    DWORD written{};
    if (!WriteFile(pipe, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) || !written)
      throw std::runtime_error("Synthetic video pipe closed");
    data = data.subspan(written);
  }
}

struct Tap final : CastSink {
  struct Trace final : CastTrace {
    std::uint64_t attempts{}, accepted{}, units{}, errors{}, ahead{};
    std::uint64_t apply_block{}, post_plan{}, post_gate{}, stage_race{}, stage_error{};
    std::uint64_t retries{}, retry_submits{}, refreshes{}, paired_retries{}, paired_refreshes{};
    bool active() const noexcept override { return true; }
    void add(CastMetric m, std::uint64_t n) noexcept override {
      if (m == CastMetric::submit) attempts += n;
      if (m == CastMetric::submitted) accepted += n;
      if (m == CastMetric::source_ahead_submit) ahead += n;
      if (m == CastMetric::encoded) units += n;
      if (m == CastMetric::encoder_error) errors += n;
      if (m == CastMetric::win_apply_block) apply_block += n;
      if (m == CastMetric::win_post_plan) post_plan += n;
      if (m == CastMetric::win_post_gate) post_gate += n;
      if (m == CastMetric::win_stage_race) stage_race += n;
      if (m == CastMetric::win_stage_error) stage_error += n;
      if (m == CastMetric::win_retry_try) retries += n;
      if (m == CastMetric::win_retry_submit) retry_submits += n;
      if (m == CastMetric::refresh) refreshes += n;
    }
    void batch(std::initializer_list<CastPoint> values) noexcept override {
      const auto before = attempts, old_retries = retry_submits, old_refreshes = refreshes;
      CastTrace::batch(values);
      if (attempts != before) {
        paired_retries += retry_submits - old_retries;
        paired_refreshes += refreshes - old_refreshes;
      }
    }
    void peak(CastMetric, std::uint64_t) noexcept override {}
    void last(CastMetric, std::uint64_t) noexcept override {}
  };
  std::shared_ptr<Trace> diagnostics = std::make_shared<Trace>();
  std::shared_ptr<CastTrace> trace() const noexcept override { return diagnostics; }
  Tap(const CastMedia& media, Trial trial) : expected(media), mode(trial), got_idr(mode.frames()) {}
  windows_cast::video_detail::Format expected;
  Trial mode;
  int last{-1}, keys{}, count{}, closed{};
  std::vector<bool> got_idr;
  CastVideoPlan plan{};
  std::vector<CastVideoApplied> applied;
  std::vector<std::uint8_t> first_unit;
  std::vector<std::int64_t> idr_pts;
  std::array<unsigned, 6> counts{};
  std::array<std::size_t, 6> sizes{};

  bool configure_video(int width, int height, CastPreference preference, CastFrameRate fps) override {
    verify(!plan.revision && static_cast<unsigned>(width) == expected.width &&
           static_cast<unsigned>(height) == expected.height && static_cast<int>(fps) == mode.fps());
    verify(preference == mode.preference);
    unsigned rate = height == 2160 ? 8'000'000 : height == 1080 ? 4'000'000 :
                    height == 720 ? 2'666'000 : 2'000'000;
    if (preference == CastPreference::quality) rate *= 2;
    plan = {1, rate, rate, mode.fps(), false, true, 1};
    plan.moonlight = mode.moonlight && mode.seconds;
    return true;
  }
  CastVideoPlan video_plan() const override { return plan; }
  void video_applied(const CastVideoApplied& result) override { applied.push_back(result); }

  bool video(const CastVideoPlan& submitted, std::int64_t pts, bool key,
             std::span<const std::uint8_t> packet, std::uint64_t capture_revision) override {
    verify(capture_revision == submitted.admission_revision);
    const auto index = mode.rate_switches ? last + 1 : static_cast<int>((pts * mode.fps() + 500000) / 1000000);
    verify(!closed && index > last && index < mode.frames() && pts == mode.stamp(index) / 10);
    if (mode.adaptive) {
      const auto step = index / 30;
      verify(submitted.revision == unsigned(step + 1) && submitted.generation == plan.generation &&
             submitted.probe == (step == 4) && step != 3);
      verify(index % 30 || key);
      ++counts[step];
      sizes[step] += packet.size();
    } else {
      const auto expected_revision = mode.static_joins() ?
          2u + (mode.rate_switches ? static_cast<unsigned>(mode.rate_segment(index)) : 0u) +
          (index >= 30 ? 1u : 0u) + (index >= mode.last_join() ? 1u : 0u) : mode.moonlight ? 2u : 1u;
      verify(submitted.revision == expected_revision && submitted.generation == 1 &&
             !submitted.probe && submitted.moonlight == mode.moonlight);
      if (mode.rate_switches) verify(submitted.fps == Trial::switched_rates[mode.rate_segment(index)]);
    }
    // A delayed QSV frame from before pause must not cross the new boundary.
    if (!mode.adaptive)
      verify(index == last + 1 || (mode.pause_and_resume() && index == resume_frame && last >= resume_frame - 9));
    auto centered = windows_cast::video_detail::validate_access_unit(packet, expected, count == 0, key);
    if (mode.moonlight) verify(key == (mode.stamp(index) % 10'000'000 == 0));
    // Check the output's own frozen marker, including delayed QSV callbacks.
    // The rate change at frame 75 advances the plan, not the admission.
    if (mode.static_joins() && index >= mode.last_change() && index <= mode.shared_idr())
      verify(capture_revision == mode.held_marker(index) && key == (index == mode.shared_idr()));
    if (mode.moonlight && !mode.seconds && !count) first_unit.assign(packet.begin(), packet.end());
    if (key) {
      verify(expected.full_chroma || centered.value_or(false));
      got_idr[index] = true;
      if (mode.rate_switches) idr_pts.push_back(pts);
      ++keys;
      plan.request_idr = false;
    }
    if (mode.seconds) {
      if (mode.nvenc_only() && key != (index % mode.fps() == 0))
        throw std::runtime_error("NVENC output requires one IDR per second");
      verify(index % mode.fps() || key);
      std::array<std::uint8_t, 13> header{};
      qToBigEndian<quint32>(static_cast<quint32>(packet.size() + 9), header.data());
      header[4] = key ? 'I' : 'V';
      qToBigEndian<qint64>(pts, header.data() + 5);
      write_pipe(header);
      write_pipe(packet);
    }
    last = index;
    ++count;
    return true;  // Probes count as accepted local output, never remote media.
  }

  void audio(std::uint64_t, std::uint64_t, std::int64_t, std::int64_t, std::span<const std::int16_t>) override {
    throw std::runtime_error("Unexpected synthetic audio");
  }
  void close() override { ++closed; }
};

// Stop before the driver in each case. A pause between the two checks makes
// stage_input return no value, while an invalid capture tag must still throw.
void check_encoder_rejections() {
  auto tap = std::make_shared<Tap>(CastMedia{{960, 540}, 8, 420, QStringLiteral("709")}, Trial{});
  windows_cast::Sender sender(tap);
  EncoderSet encoder(ResolvedRecording{});
  encoder.writer.live = &sender;
  const auto plan = sender.configure(960, 540, CastPreference::smooth, CastFrameRate::fps_30);
  encoder.attempted = plan.revision;
  const auto& metrics = *tap->diagnostics;
  verify(!encoder.encode_converted(0, std::nullopt));
  encoder.blocked = true;
  verify(!encoder.encode_converted(0, plan));
  encoder.blocked = false;
  sender.pause();
  verify(!encoder.encode_converted(0, plan));
  sender.resume(0);
  verify(!encoder.encode_converted(0, plan, 0, [] { return false; }, nullptr,
                                   EncoderSet::InputOrigin::retry));
  verify(metrics.apply_block == 2 && metrics.post_plan == 1 && metrics.post_gate == 1 &&
         metrics.retries == 1 && !metrics.retry_submits && !metrics.refreshes);
  verify(!encoder.encode_converted(0, plan, 0, [&] { sender.pause(); return true; }));
  verify(metrics.stage_race == 1 && !metrics.stage_error && !encoder.blocked && tap->applied.empty());
  sender.resume(0);
  bool threw{};
  try {
    encoder.encode_converted(1'000'000, plan, 1);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  verify(threw && encoder.blocked && tap->applied.size() == 1 &&
         tap->applied.front().status == CastVideoStatus::encoder_failed);
  verify(metrics.stage_error == 1 && metrics.stage_race == 1 && !metrics.attempts && !metrics.errors);
}

void check_retained_capture() {
  EncoderSet encoder(ResolvedRecording{});
  windows_cast::CaptureAdmission admission;
  CastVideoPlan plan{1, 2'000'000, 2'000'000, 30, false, true, 1};
  auto now = RecordingClock::time_point{1s};
  auto observe = [&] { verify(admission.observe(plan, [&] { return now; })); };
  observe();
  const auto initial = admission.verify(now + 4824us, now, now, 1);
  verify(initial && initial->effective() == now);
  encoder.retain(plan, 0, &*initial);
  verify(encoder.renewal(plan, admission).has_value());
  now += 100ms;
  plan.revision = plan.generation = plan.admission_revision = 2;
  plan.moonlight = true;
  observe();
  verify(!encoder.renewal(plan, admission));  // Local preflight.
  const auto first = admission.verify(now + 100ns, now, now, 2);
  verify(first && first->ahead());
  encoder.retain(plan, 1'000'000, &*first);
  now += 400ms;
  plan.admission_revision = ++plan.revision;
  observe();
  const auto renewed = encoder.renewal(plan, admission);
  if (windows_cast::moonlight_continuity(plan)) {
    verify(renewed && renewed->sequence() == first->sequence() && renewed->original() == first->original() &&
           renewed->received() == first->received() && renewed->matches(plan));
    verify(encoder.retained.revision == 2 && !encoder.pixels->submitted);
  } else verify(!renewed);
  // An earlier ROI restored from history cannot overtake a later picture,
  // even when the later conversion did not reach the encoder.
  verify(admission.verify(now, now, now, 3).has_value());
  verify(!encoder.renewal(plan, admission));
  ++plan.generation;
  ++plan.revision;
  plan.admission_revision = 0;
  plan.suspended = plan.probe = true;
  observe();
  verify(!encoder.renewal(plan, admission));
}

// Read back only the test's in-memory chart. Compare active Y and UV
// rows, not driver-specific row padding. No capture session is created.
using Rows = std::vector<std::uint8_t>;

// Compact only the written region of each row. The RAW buffer pitch belongs
// to the shader. For a texture, Map supplies the pitch across both planes.
Rows read_rows(ID3D11DeviceContext* context, ID3D11Resource* image, ID3D11Resource* staging,
               UINT bytes, UINT rows, UINT pitch = 0) {
  Rows result(bytes * rows);
  context->CopyResource(staging, image);
  D3D11_MAPPED_SUBRESOURCE buffer{};
  check_hresult(context->Map(staging, 0, D3D11_MAP_READ, 0, &buffer));
  if (!pitch) pitch = buffer.RowPitch;
  if (pitch >= bytes) {
    for (UINT y = 0; y < rows; ++y) {
      auto* src = static_cast<const std::uint8_t*>(buffer.pData) + y * pitch;
      std::copy_n(src, bytes, result.data() + y * bytes);
    }
  }
  context->Unmap(staging, 0);
  verify(pitch >= bytes);
  return result;
}

Rows read_texture(ID3D11Device* device, ID3D11DeviceContext* context,
                  ID3D11Texture2D* image, const Format& format, bool padded) {
  D3D11_TEXTURE2D_DESC desc{};
  image->GetDesc(&desc);
  verify(!format.planar() && desc.Format == format.texture());
  verify(desc.Width == (padded ? qsv::surface_extent(format.w) : format.w) &&
         desc.Height == (padded ? qsv::surface_extent(format.h) : format.h));
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  com_ptr<ID3D11Texture2D> readback;
  check_hresult(device->CreateTexture2D(&desc, nullptr, readback.put()));
  return read_rows(context, image, readback.get(), desc.Width * (format.full ? 4u : format.hdr ? 2u : 1u),
                   format.full ? desc.Height : desc.Height * 3 / 2);
}

Rows read_planar(ID3D11Device* device, ID3D11DeviceContext* context,
                 const Converter& converter, const Format& format) {
  D3D11_BUFFER_DESC desc{};
  converter.planes->GetDesc(&desc);
  const auto pitch = converter.pitch;
  verify(format.planar() && pitch == ((format.w * 2 + 255) & ~255u) && pitch > format.w * 2 &&
         desc.ByteWidth == pitch * format.h * 3 && (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS));
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = desc.MiscFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  com_ptr<ID3D11Buffer> readback;
  check_hresult(device->CreateBuffer(&desc, nullptr, readback.put()));
  return read_rows(context, converter.planes.get(), readback.get(), format.w * 2, format.h * 3, pitch);
}

using Yuv = std::array<int, 3>;

Yuv sample10(const Rows& rows, UINT width, UINT height, bool planar, UINT x, UINT y) {
  const auto sample = [&](UINT index) {
    const int word = rows.at(index * 2) | (rows.at(index * 2 + 1) << 8);
    verify((word & 63) == 0);
    return word >> 6;
  };
  const UINT pixels = width * height, i = y * width + x;
  if (planar) return {sample(i), sample(pixels + i), sample(2 * pixels + i)};
  const UINT uv = pixels + (y / 2) * width + (x & ~1u);
  return {sample(i), sample(uv), sample(uv + 1)};
}

void check_codes(Yuv actual, Yuv expected, std::source_location at = std::source_location::current()) {
  for (int i = 0; i < 3; ++i) {
    if (std::abs(actual[i] - expected[i]) > 1) {
      std::cerr << "channel " << i << " read " << actual[i] << " expected " << expected[i] << '\n';
      verify(false, at);
    }
  }
}

void verify_refresh_copy(ID3D11Device* device, ID3D11DeviceContext* context, Converter& converter,
                         ID3D11Texture2D* raw, const Format& format, std::uint16_t gray = 0,
                         bool zero_gain = false) {
  auto* registered = converter.texture.get();
  const auto read = [&](ID3D11Texture2D* image) {
    return read_texture(device, context, image, format, converter.pad_edges);
  };
  const auto original = read(registered);
  const auto backup = converter.backup_surface(device, context);
  verify(backup && read(backup.get()) == original);
  auto candidate = converter.candidate_surface(device);
  D3D11_TEXTURE2D_DESC input{};
  raw->GetDesc(&input);
  std::vector<std::uint16_t> fill(input.Width * input.Height * 4u, gray);
  context->UpdateSubresource(raw, 0, nullptr, fill.data(), input.Width * 8, 0);
  candidate.run(device, context, raw, format);
  const auto replacement = read(candidate.texture.get());
  verify((zero_gain ? original == replacement : original != replacement) && read(registered) == original);
  if (gray) {
    // Main chart x=2 and the new uniform frame have identical raw gray.
    const UINT w = converter.pad_edges ? qsv::surface_extent(format.w) : format.w;
    const UINT h = converter.pad_edges ? qsv::surface_extent(format.h) : format.h;
    verify(sample10(replacement, w, h, false, 0, 0) == sample10(original, w, h, false, 2, 0));
  }
  converter.replace_surface(context, candidate.texture.get());
  verify(read(registered) == replacement);
  converter.replace_surface(context, backup.get());
  verify(registered == converter.texture.get() && read(registered) == original);
}

int neutral_pq(double nits) {
  const double p = std::pow(std::min(nits / 10000., 1.), 2610. / 16384.);
  const double e = std::pow((3424. + 2413. * 32 * p) / (4096. + 2392. * 32 * p), 2523. / 32.);
  return 64 + static_cast<int>(std::lround(876 * e));
}

// Each pair is a solid patch except the last, which exposes reversed words
// in packed pairs. Shift every two lines so an incorrect pitch changes data.
UINT patch(UINT x, UINT y, bool planar) {
  const UINT index = (x / 2 + y / 2) % 8;
  return index != 7 ? index : (x & 1) ? 4u : planar ? 3u : 0u;
}

struct CaptureCase {
  WindowsCaptureOptions options;
  double expected_scale;
};

Rows white_chart(ID3D11Device* device, ID3D11DeviceContext* context, const ResolvedRecording& mode,
                 WindowsDisplayInfo display, bool padded = false, const CaptureCase* capture = nullptr) {
  const Format f(mode);
  const auto roi = mode.selection.local_pixels;
  const bool high = display.sdr_white_level == 4000;
  const auto one = static_cast<std::uint16_t>(high ? 0x4400 : display.source_white.hdr_active ? 0x4000 : 0x3c00);
  // FP16 powers of two relative to the input desktop white, plus black and a clipped 128x highlight.
  std::array<int, 7> levels{one - 1024, one, one + 1024, one, 0, one + 7168, one - 2048};
  // Fixed scRGB, including the historical 2.0 white and FP16(204/80).
  constexpr std::array<double, 7> raw{.25, 2., 4., 2.55078125, 0., .5, 1.};
  if (capture) levels = {0x3400, 0x4000, 0x4400, 0x411a, 0, 0x3800, 0x3c00};
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = f.w + 16;
  desc.Height = f.h + 16;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  std::vector<std::uint16_t> rgba(desc.Width * desc.Height * 4u, 0x3c00);
  for (UINT y = 0; y < f.h; ++y) {
    for (UINT x = 0; x < f.w; ++x) {
      const auto index = patch(x, y, f.planar());
      auto* pixel = rgba.data() + ((y + roi.y) * desc.Width + x + roi.x) * 4;
      std::fill_n(pixel, 3, static_cast<std::uint16_t>(levels[index]));
      if (!capture && index == 3) {
        pixel[1] = static_cast<std::uint16_t>(levels[0]);
        pixel[2] = static_cast<std::uint16_t>(levels[6]);
      }
    }
  }
  D3D11_SUBRESOURCE_DATA initial{rgba.data(), desc.Width * 8, 0};
  com_ptr<ID3D11Texture2D> source;
  check_hresult(device->CreateTexture2D(&desc, &initial, source.put()));
  Converter converter;
  converter.create(device, f, display, roi, padded, capture ? capture->options : WindowsCaptureOptions{});
  converter.run(device, context, source.get(), f);
  const auto rows = f.planar() ? read_planar(device, context, converter, f)
                               : read_texture(device, context, converter.texture.get(), f, padded);
  const UINT w = padded ? qsv::surface_extent(f.w) : f.w;
  const UINT h = padded ? qsv::surface_extent(f.h) : f.h;
  const int r = static_cast<int>(mode.format.hdr_reference_white);
  const Yuv color = r == 100 ? Yuv{461,481,532} : Yuv{522,479,533};
  const auto srgb = [](double x) { return x <= .0031308 ? 12.92 * x : 1.055 * std::pow(x, 1. / 2.4) - .055; };
  constexpr std::array<double, 7> edr{.5, 1., 2., 0., 0., 128., .25};
  for (UINT y = 0; y < h; ++y) {
    for (UINT x = 0; x < w; ++x) {
      const auto index = patch(std::min(x, f.w - 1), std::min(y, f.h - 1), f.planar());
      const auto linear = capture ? raw[index] * capture->expected_scale : edr[index];
      if (f.hdr) {
        const auto got = sample10(rows, w, h, f.planar(), x, y);
        check_codes(got, !capture && index == 3 ? color : Yuv{neutral_pq(linear * r), 512, 512});
        if (!capture && index < 3) verify(std::abs(got[0] - neutral_pq(linear * 160)) > 1);
      } else if (capture || index != 3) {
        const auto value = display.advanced_color_mode == 0 ? std::pow(srgb(std::min(linear, 1.)), 1.8)
                                                            : std::min(linear, 1.);
        const UINT i = y * w + x, uv = w * h + y / 2 * w + (x & ~1u);
        const auto actual = f.full ? Yuv{rows.at(i*4+2), rows.at(i*4+1), rows.at(i*4)}
                                   : Yuv{rows.at(i), rows.at(uv), rows.at(uv+1)};
        const int expected = 16 + static_cast<int>(std::lround(219 * srgb(value)));
        check_codes(actual, {expected, 128, 128});
        if (capture && !x && !y && !display.advanced_color_mode && capture->expected_scale == .5) {
          const auto after = 16 + std::lround(219 * srgb(std::pow(srgb(raw[0]), 1.8) * .5));
          verify(std::abs(actual[0] - after) > 1);
          std::cout << "Legacy gamma1.8 C=.25 gain=.5 Y8=" << actual[0]
                    << " before OETF/ICC=" << expected << " after ICC=" << after << '\n';
        }
      }
    }
  }
  if (f.hdr) {
    if (mode.target == RecordingTarget::cast)
      verify_refresh_copy(device, context, converter, source.get(), f, static_cast<std::uint16_t>(levels[1]),
                          capture && capture->expected_scale == 0);
    std::cout << (mode.target == RecordingTarget::cast ? "cast" : "movie")
              << (f.planar() ? " 444" : padded ? " 420 simulated QSV padding" : " 420")
              << " W=" << display.source_white.sdr_white_nits << " R=" << r;
    if (capture) std::cout << " gain=" << (capture->options.gain_enabled ? capture->options.gain : 1.)
                           << " bypass=" << capture->options.bypass_sdr_white_enabled << " C=.25/2/4";
    std::cout << " Y10";
    for (UINT x : {0u, 2u, 4u}) std::cout << ' ' << sample10(rows, w, h, f.planar(), x, 0)[0];
    std::cout << (capture ? " C=2.55078125" : " color");
    for (int c : sample10(rows, w, h, f.planar(), 6, 0)) std::cout << ' ' << c;
    std::cout << '\n';
  }
  return rows;
}

auto capture_cases(double normal) {
  return std::array{
      CaptureCase{{false, false, .5}, normal}, CaptureCase{{true, false, .5}, normal * .5},
      CaptureCase{{false, true, .5}, 1.}, CaptureCase{{true, true, .5}, .5},
      CaptureCase{{true, false, 1.25}, normal * 1.25}, CaptureCase{{true, true, 0.}, 0.}};
}

void reference_white_tests(ID3D11Device* device, ID3D11DeviceContext* context) {
  ResolvedRecording cast{};
  cast.selection.local_pixels = {4, 4, 134, 10}; // 268 written bytes vs 512-byte planar pitch
  cast.target = RecordingTarget::cast;
  cast.cast_settings.emplace();
  const auto set_white = [&](RecordingRange range, PqDiffuseWhite r) {
    cast.cast_settings->hdr_reference_white = r;
    cast.format = cast_format(range, *cast.cast_settings);
  };
  WindowsDisplayInfo display{};
  display.advanced_color_mode = 2;
  for (auto r : {PqDiffuseWhite::nits_203, PqDiffuseWhite::nits_100}) {
    set_white(RecordingRange::hdr, r);
    Rows baseline;
    for (const UINT raw : {2000u, 4000u}) {
      display.sdr_white_level = raw;
      display.source_white = {true, raw * .08};
      const auto main = white_chart(device, context, cast, display);
      if (baseline.empty()) baseline = main;
      else verify(baseline == main);
      white_chart(device, context, cast, display, true);
      ResolvedRecording movie{};
      movie.selection = cast.selection;
      movie.format.hdr_reference_white = r;
      movie.format.chroma_preference = RecordingChromaPreference::prefer_444;
      movie.chroma = RecordingChroma::yuv444;
      white_chart(device, context, movie, display);
      fallback_to_420(movie, failure(ErrorCode::unsupported_encoding, "synthetic_444_fallback"));
      verify(movie.fallback && movie.chroma == RecordingChroma::yuv420);
      verify(white_chart(device, context, movie, display) == main);
    }
    for (const UINT raw : {2550u, 4000u}) {
      display.sdr_white_level = raw;
      display.source_white = {true, raw * .08};
      // R203 at C=2, W204: 551/489/637/573. At C=4, W320: 573/510/703/637.
      for (const auto& test : capture_cases(raw == 2550 ? 80. / 204. : .25)) {
        const auto main = white_chart(device, context, cast, display, false, &test);
        ResolvedRecording movie{};
        movie.selection = cast.selection;
        movie.format.hdr_reference_white = r;
        movie.format.chroma_preference = RecordingChromaPreference::prefer_444;
        movie.chroma = RecordingChroma::yuv444;
        white_chart(device, context, movie, display, false, &test);
        fallback_to_420(movie, failure(ErrorCode::unsupported_encoding, "synthetic_444_fallback"));
        verify(movie.fallback && movie.chroma == RecordingChroma::yuv420);
        verify(white_chart(device, context, movie, display, false, &test) == main);
      }
    }
  }
  display.sdr_white_level = 0;
  display.source_white = {true, 0.};
  try {
    Converter converter;
    converter.create(device, Format(cast), display, cast.selection.local_pixels, false, {true, true, .5});
    verify(false);
  } catch (const Error& error) {
    verify(error.code == ErrorCode::invalid_color_contract);
  }
  for (const UINT mode : {0u, 1u, 2u}) {
    display = {};
    display.advanced_color_mode = mode;
    if (mode == 2) {
      display.sdr_white_level = 2000;
      display.source_white = {true, 160.};
    } else if (!mode) {
      WindowsIccProfile::Curve gamma{};
      gamma.type = 0;
      gamma.parameters[0] = 1.8f;
      constexpr std::array<float, 9> identity{1,0,0, 0,1,0, 0,0,1};
      display.icc_profile = std::make_shared<const WindowsIccProfile>(
          "synthetic-p3-gamma18", std::array{gamma, gamma, gamma}, identity, identity);
    }
    Rows sdr, p3;
    for (auto r : {PqDiffuseWhite::nits_203, PqDiffuseWhite::nits_100}) {
      set_white(RecordingRange::sdr, r);
      auto nv12 = white_chart(device, context, cast, display, true);
      ResolvedRecording movie{};
      movie.selection = cast.selection;
      movie.format = cast.format;
      movie.format.sdr_gamut = RecordingSdrGamut::display_p3;
      movie.format.chroma_preference = RecordingChromaPreference::prefer_444;
      movie.chroma = RecordingChroma::yuv444;
      auto ayuv = white_chart(device, context, movie, display);
      if (sdr.empty()) {
        sdr = std::move(nv12);
        p3 = std::move(ayuv);
      } else verify(nv12 == sdr && ayuv == p3);
    }
    if (mode == 2) {
      display.sdr_white_level = 4000;
      display.source_white = {true, 320.};
    }
    // Include low gray patches so saturation cannot conceal gain applied after the ICC TRC.
    for (const auto& test : capture_cases(mode == 2 ? .25 : 1.))
      white_chart(device, context, cast, display, true, &test);
    std::cout << "SDR mode " << mode << " padded NV12 + P3 AYUV independent of R\n";
  }
}

int hdr_reference_white() {
  com_ptr<IDXGIFactory1> factory;
  check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
  for (UINT index = 0;; ++index) {
    com_ptr<IDXGIAdapter1> adapter;
    const auto status = factory->EnumAdapters1(index, adapter.put());
    if (status == DXGI_ERROR_NOT_FOUND) throw std::runtime_error("No hardware D3D11 converter device");
    check_hresult(status);
    DXGI_ADAPTER_DESC1 desc{};
    check_hresult(adapter->GetDesc1(&desc));
    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, device.put(), nullptr, context.put())) ||
        device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) continue;
    std::cout << "D3D11 converter " << QString::fromWCharArray(desc.Description).toStdString() << '\n';
    reference_white_tests(device.get(), context.get());
    return 0;
  }
}

constexpr unsigned strip = 64, step = 4, marker_width = 20;

// Linear FP16 scRGB, with a neutral ramp, three gently tinted bands and a
// moving marker. Update only the marker strip after the first frame.
void chart(std::vector<std::uint16_t>& rgba, const Format& f, unsigned frame, bool can_skip, bool redraw) {
  const auto marker = (frame * step) % f.w;
  // Redraw both the old and new marker. The first frame and the 720p
  // wraparound need the full row, including pixels on the opposite edge.
  const bool local = !redraw && !can_skip && marker >= step && marker + marker_width <= f.w;
  const auto left = local ? marker - step : 0u;
  const auto right = local ? marker + marker_width : f.w;
  for (unsigned y = frame && !redraw ? f.h - strip : 0; y < f.h; ++y) {
    auto* pixel = rgba.data() + ((y + 4) * (f.w + 8) + 4 + left) * 4;
    for (unsigned x = left; x < right; ++x, pixel += 4) {
      const auto ramp = 0x2800u + x * (f.hdr ? 0x1800u : 0x1400u) / f.w;
      for (unsigned c = 0; c < 3; ++c) {
        const auto value = y / 160 == c ? ramp : ramp - 0x300u;
        const auto stripe = (x + f.w - marker) % f.w < marker_width ? 0x3c00u : 0x3400u;
        pixel[c] = static_cast<std::uint16_t>(y >= f.h - strip ? stripe : value);
      }
    }
  }
}

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
void reject_sps_at_writer(const CastMedia& media, Trial mode, const Writer& encoded, windows_cast::Bytes data) {
  // The real encoder output already passed the same Writer/Sender path.
  // Corrupt only the sequence payload, retaining valid Annex B boundaries.
  const auto start = [&](std::size_t i) {
    for (; i + 4 < data.size(); ++i) {
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) return i;
    }
    return data.size();
  };
  for (auto i = start(0); i < data.size(); i = start(i + 4)) {
    if ((data[i + 4] >> 1) != 33) continue;
    const auto end = start(i + 4);
    verify(i + 6 < end);
    data.erase(data.begin() + i + 6, data.begin() + end);
    data.insert(data.begin() + i + 6, 0x80);

    auto tap = std::make_shared<Tap>(media, mode);
    windows_cast::Sender sender(tap);
    (void)sender.configure(media.size.width(), media.size.height(), mode.preference,
                           mode.fps() == 60 ? CastFrameRate::fps_60 : CastFrameRate::fps_30);
    tap->plan.revision = tap->plan.admission_revision = 2;
    tap->plan.moonlight = true;
    const auto plan = *sender.freeze();
    windows_cast::CaptureAdmission admission;
    const auto stamp = RecordingClock::time_point{std::chrono::seconds{1}};
    verify(admission.observe(plan, [&] { return stamp; }));
    const auto evidence = admission.verify(stamp, stamp, stamp);
    verify(evidence && sender.stage_input(0, plan, plan.target_bps, plan.peak_bps, 2, &*evidence) == true);
    Writer tested;
    tested.live = &sender;
    tested.validate_sps = encoded.validate_sps;
    verify(bool(tested.validate_sps));
    try {
      tested.stage(data.data(), data.size(), 0, true);
    } catch (const std::runtime_error& error) {
      verify(std::string_view(error.what()).starts_with("Unsupported or inconsistent cast video"));
      verify(!tap->count && !tested.samples && !sender.first_idr_at());
      return;
    }
    break;
  }
  throw std::runtime_error("Invalid encoder SPS reached the cast sink");
}
#endif

void run(ID3D11Device* device, ID3D11DeviceContext* context, qsv::Backend backend,
         const QString& color, int chroma, Trial mode = {}) {
  ResolvedRecording resolved{};
  resolved.selection.local_pixels = {4, 4, mode.seconds ? mode.height * 16 / 9 : 960,
                                    mode.seconds ? mode.height : 540};
  resolved.chroma = chroma == 444 ? RecordingChroma::yuv444 : RecordingChroma::yuv420;
  resolved.format.range = color == QStringLiteral("pq") ? RecordingRange::hdr : RecordingRange::sdr;
  resolved.format.sdr_gamut = color == QStringLiteral("p3") ? RecordingSdrGamut::display_p3
                                                            : RecordingSdrGamut::bt709;
  resolved.format.frame_rate = mode.fps() == 60 ? RecordingFrameRate::fps_60 : RecordingFrameRate::fps_30;
  resolved.target = RecordingTarget::cast;
  resolved.cast_settings = RecordingCastSettings{
      mode.preference, mode.fps() == 60 ? CastFrameRate::fps_60 : CastFrameRate::fps_30};
  const bool check_white = (mode.rate_switches || mode.adaptive) && resolved.format.range == RecordingRange::hdr;
  if (check_white)
    resolved.format.hdr_reference_white = resolved.cast_settings->hdr_reference_white = PqDiffuseWhite::nits_100;
  const Format format(resolved);
  WindowsDisplayInfo synthetic{};
  const bool compatibility = check_white && mode.rate_switches;
  synthetic.source_white = {true, compatibility ? 320. : check_white ? 160. : 203.};
  if (check_white) synthetic.sdr_white_level = compatibility ? 4000 : 2000;
  synthetic.advanced_color_mode = 2;
  const QSize size(static_cast<int>(format.w), static_cast<int>(format.h));
  const CastMedia media{size, format.hdr ? 10 : 8, chroma, color, false};
  std::unique_ptr<windows_cast::test_source::Source> session;
  std::shared_ptr<Tap> tap;
  std::shared_ptr<CastSink> sink;
  if (mode.ssc2) {
    session = std::make_unique<windows_cast::test_source::Source>(mode.dynamic);
    sink = session->queue;
  } else sink = tap = std::make_shared<Tap>(media, mode);
  windows_cast::Sender sender(sink);
  auto warmup = session ? std::make_shared<CastQueue>() : nullptr;
  std::optional<windows_cast::Sender> preflight;
  if (session) preflight.emplace(warmup);
  EncoderSet encoder(resolved);
  encoder.device.copy_from(device);
  encoder.converter.create(device, format, synthetic, resolved.selection.local_pixels,
                           backend == qsv::Backend::intel, {compatibility, compatibility, .5});
  // Preserve the old converter/encoder checks for P3 and 4:4:4. Those
  // formats are not offered through the SSC2 product selection.
  const bool live = chroma == 420 && color != QStringLiteral("p3");
  encoder.open_encoder(backend, preflight ? &*preflight : live ? &sender : nullptr);
  if (!live) {
    encoder.writer.live = &sender;
    encoder.configured = sender.configure(size.width(), size.height(), CastPreference::smooth,
                                          resolved.cast_settings->frame_rate);
    encoder.attempted = 1;
  }
  auto& writer = encoder.writer;
  std::string sps_rejection;
  if (mode.moonlight) {
    tap->plan.revision = tap->plan.admission_revision = 2;
    tap->plan.moonlight = true;
  }
  if (mode.selected_adapter) {
    verify(bool(writer.validate_sps));
    writer.validate_sps = [check_sps = writer.validate_sps, expected = tap->expected,
                           &sps_rejection](windows_cast::View sps) {
      try {
        check_sps(sps);
      } catch (const std::runtime_error&) {
        sps_rejection = "SPS format or VUI rejected";
        try {
          if (!windows_cast::video_detail::Sequence(sps).check(expected))
            sps_rejection = "SPS chroma location is Left or unsignaled, expected Center";
        } catch (const std::runtime_error&) {
          // Keep the format/VUI classification and the production exception.
        }
        throw;
      }
    };
  }

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = format.w + 8;
  desc.Height = format.h + 8;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  com_ptr<ID3D11Texture2D> source;
  check_hresult(device->CreateTexture2D(&desc, nullptr, source.put()));
  std::vector<std::uint16_t> rgba(desc.Width * desc.Height * 4u, 0x3c00);
  std::uint64_t capture_revision{};
  std::uint64_t expected_refreshes{}, expected_ahead{};
  std::optional<windows_cast::CaptureEvidence> held;
  std::uint64_t prior_ahead{}, prior_refreshes{}, prior_accepted{};
  windows_cast::CaptureAdmission admission;
  windows_cast::LiveCadence cadence;
  const auto draw = [&](int n) {
    const bool resuming = mode.pause_and_resume() && n == resume_frame;
    if (mode.rate_switches) {
      if (n == 60 || n == 75) {
        ++tap->plan.revision;
        tap->plan.fps = Trial::switched_rates[mode.rate_segment(n)];
      }
    }
    if (mode.static_joins() && (n == 30 || n == mode.last_join()))
      tap->plan.admission_revision = ++tap->plan.revision;
    if (mode.adaptive) {
      // Identical motion each second. Change bitrate, then FPS, pause, trial
      // encode locally after replacing the encoder, and resume the stream.
      if (n == 30) tap->plan = {2, 1'000'000, 1'000'000, 30, false, true, 1, false, false, 2};
      if (n == 60) tap->plan = {3, 1'000'000, 1'000'000, 15, false, true, 1, false, false, 3};
      if (n == 90) tap->plan = {4, 0, 0, 0, true, false, 2};
      if (n == 120) tap->plan = {5, 1'000'000, 1'000'000, 15, true, true, 3, true, true};
      if (n == 150) tap->plan = {6, 2'000'000, 2'000'000, 30, false, true, 4, false, false, 6};
    } else if (resuming) {
      sender.pause();
      sender.resume(mode.stamp(n) / 10);
    }
    const auto frozen = encoder.writer.live->freeze();
    verify(frozen.has_value());
    const auto pts = mode.stamp(n);
    const auto wall = mode.dynamic ? RecordingClock::now() :
        RecordingClock::time_point{std::chrono::nanoseconds{pts * 100}};
    if (frozen->suspended && !frozen->probe) {
      verify(!encoder.apply(*frozen) && !sender.source_generation());
      cadence = {};
      return;
    }
    cadence.configure(frozen->fps, wall, resuming);
    if (!cadence.ready(wall)) {
      verify(mode.ssc2 || (mode.adaptive && n >= 60 && n < 150 && n % 2));
      return;
    }
    // CTest repeats the last converted surface between refreshes, as on an
    // unchanged desktop. The manual chart has a moving marker every frame.
    // The last approval is 200 ms (fixed) or 400 ms (switched) after
    // conversion. Keep the same ROI through the next scheduled shared IDR.
    const auto marker_revision = frozen->suspended ? 0 : frozen->admission_revision;
    const bool redraw = capture_revision != marker_revision;
    const bool final_roi = mode.static_joins() && n >= mode.last_change() && n <= mode.shared_idr();
    const bool hold = (mode.static_joins() && n > 24 && n <= 30) || (final_roi && n > mode.last_change());
    const bool refresh = !hold && (mode.adaptive || mode.seconds || n % 3 == 0 || resuming ||
                                   (final_roi && n == mode.last_change()));
    if (mode.seconds) {
      chart(rgba, format, static_cast<unsigned>(n), mode.dynamic, redraw);
    } else if (mode.adaptive) {
      unsigned pattern = n % 30 + 1;
      for (unsigned y = 0; y < desc.Height; ++y) {
        for (unsigned x = 0; x < desc.Width; ++x) {
          const auto offset = (x + desc.Width * y) * 4;
          pattern = pattern * 1664525u + 1013904223u;
          const auto gray = (y < 48 ? pattern >> 20 : (x * 5 + y * 3 + (n % 30) * 43) & 4095);
          rgba[offset] = rgba[offset + 1] = rgba[offset + 2] = static_cast<std::uint16_t>(0x2c00 + gray);
        }
      }
    } else if (refresh) {
      for (unsigned y = 0; y < desc.Height; ++y) {
        for (unsigned x = 0; x < desc.Width; ++x) {
          const auto offset = (x + desc.Width * y) * 4;
          rgba[offset] = (x / 120) % 2 ? 0x3c00 : 0;
          rgba[offset + 1] = (x / 240) % 2 ? 0x3c00 : 0;
          rgba[offset + 2] = ((x + unsigned(n) * 8) / 180) % 2 ? 0x4400 : 0;
        }
      }
    }
    if (refresh) {
      if (check_white) {
        // Reserve the first 2x2 in the ROI for a constant EDR 1 neutral.
        for (UINT y : {4u, 5u})
          for (UINT x : {4u, 5u}) std::fill_n(rgba.data() + (y * desc.Width + x) * 4, 3, 0x4000);
      }
      if (mode.nvenc_only() && n > 0 && !mode.dynamic && !redraw) {
        // The six-second 1080p/2160p marker never wraps. Include its previous
        // position to erase the trailing edge. The source ROI starts at (4,4).
        const auto marker = static_cast<UINT>(n) * step;
        verify(marker + marker_width <= format.w);
        const D3D11_BOX box{4 + marker - step, 4 + format.h - strip, 0,
                            4 + marker + marker_width, 4 + format.h, 1};
        const auto* origin = rgba.data() + (box.top * desc.Width + box.left) * 4;
        context->UpdateSubresource(source.get(), 0, &box, origin, desc.Width * 8, 0);
      } else if (mode.dynamic && n > 0 && !redraw) {
        // A late source frame may have been skipped. Update the entire
        // moving strip, including wrap-around, without resending the ramp.
        const D3D11_BOX box{4, 4 + format.h - strip, 0, 4 + format.w, 4 + format.h, 1};
        const auto* origin = rgba.data() + (box.top * desc.Width + box.left) * 4;
        context->UpdateSubresource(source.get(), 0, &box, origin, desc.Width * 8, 0);
      } else {
        context->UpdateSubresource(source.get(), 0, nullptr, rgba.data(), desc.Width * 8, 0);
      }
      encoder.converter.run(device, context, source.get(), format);
    }
    if (refresh || final_roi) {
      // encode_converted applies the frozen plan *after* conversion. Inspect
      // both sides, including the held texture across the second switch.
      if (check_white && (mode.rate_switches ? (n == 57 || n == 60 || n == 63 || n == 72 || n == 75 || n == 78)
                                            : (n == 59 || n == 60 || n == 62 || n == 88 || n == 120 || n == 122 ||
                                               n == 148 || n == 150 || n == 151))) {
        const bool padded = encoder.converter.pad_edges;
        const auto rows = read_texture(device, context, encoder.converter.texture.get(), format, padded);
        const auto codes = sample10(rows, padded ? qsv::surface_extent(format.w) : format.w,
                                    padded ? qsv::surface_extent(format.h) : format.h, false, 0, 0);
        check_codes(codes, {509, 512, 512});
        std::cout << (compatibility ? "W320 bypass gain=.5" : "W160") << " R100 frame " << n
                  << " configured " << encoder.configured.revision
                  << " plan " << frozen->revision << " Y10 " << codes[0] << '\n';
      }
      if (!n && !mode.seconds && !mode.adaptive && live)
        verify_refresh_copy(device, context, encoder.converter, source.get(), format);
      if (refresh) capture_revision = marker_revision;
    }
    std::optional<windows_cast::CaptureEvidence> evidence;
    const bool cold = mode.pause_and_resume() && live && n == 0;
    if (cold || windows_cast::moonlight_continuity(*frozen)) {
      const auto stamp = RecordingClock::time_point{1s + std::chrono::microseconds{pts / 10}};
      verify(admission.observe(*frozen, [&] { return stamp; }));
      if (refresh) {
        evidence = admission.verify(stamp + 4824us, stamp, stamp);
        verify(evidence && evidence->ahead() && evidence->effective() == stamp);
        ++expected_ahead;
        encoder.retain(*frozen, pts, &*evidence);
      } else if (redraw) {
        evidence = encoder.renewal(*frozen, admission);
        verify(evidence && evidence->matches(*frozen) && evidence->ahead() &&
               stamp - evidence->received() == (n == 30 ? 100ms : mode.rate_switches ? 400ms : 200ms) &&
               admission.valid_pts(1s, std::chrono::nanoseconds{pts * 100}));
        capture_revision = marker_revision;
      }
    }
    if (final_roi && n == mode.last_change()) {
      verify(refresh && evidence);
      held = evidence;
      prior_ahead = tap->diagnostics->ahead;
      prior_refreshes = tap->diagnostics->refreshes;
      prior_accepted = tap->diagnostics->accepted;
    }
    const auto encode = [&] {
      using Origin = EncoderSet::InputOrigin;
      auto origin = refresh ? Origin::converted : Origin::repeat;
      if (!refresh) ++expected_refreshes;
      if (cold || (mode.static_joins() && n == 3)) {
        // A fresh verified conversion lost its final gate. Retry that exact
        // surface before the next ordinary static repeat, without re-tagging.
        verify(refresh && evidence);
        verify(!encoder.encode_retained(pts, *frozen, [] { return false; }));
        evidence = encoder.renewal(*frozen, admission);
        verify(evidence && !encoder.pixels->submitted);
        origin = Origin::retry;
      }
      const auto* renewed = origin != Origin::converted && evidence ? &*evidence : nullptr;
      const bool sent = cold || windows_cast::moonlight_continuity(*frozen)
          ? encoder.encode_retained(pts, *frozen, {}, origin, renewed)
          : encoder.encode_converted(pts, frozen, capture_revision, {}, nullptr, origin);
      if (sent) {
        cadence.committed(wall, mode.dynamic ? RecordingClock::now() : wall);
        if (cold || mode.static_joins())
          verify(encoder.pixels->submitted && encoder.retained.revision == marker_revision &&
                 !encoder.renewal(*frozen, admission));
        if (final_roi) {
          const auto& proof = encoder.pixels->evidence;
          const auto repeats = static_cast<std::uint64_t>(n - mode.last_change());
          const auto& measured = *tap->diagnostics;
          verify(held && proof.sequence() == held->sequence() && proof.original() == held->original() &&
                 proof.received() == held->received() && proof.matches(*frozen) &&
                 marker_revision == mode.held_marker(n) && (renewed != nullptr) == (n == mode.last_join()));
          verify(measured.ahead == prior_ahead + 1 && measured.refreshes == prior_refreshes + repeats &&
                 measured.accepted == prior_accepted + 1 + repeats);
        }
      }
      return sent;
    };
    if (!mode.selected_adapter) {
      encode();
    } else {
      sps_rejection.clear();
      const auto where = "while submitting input frame " + std::to_string(n) +
                         " at PTS " + std::to_string(pts / 10) + " us";
      bool accepted{};
      try {
        accepted = encode();
      } catch (const std::runtime_error& error) {
        const auto sps = sps_rejection.empty() ? std::string{} : sps_rejection + ". ";
        throw std::runtime_error(where + " " + sps + error.what());
      }
      if (!accepted) {
        if (!sps_rejection.empty()) throw std::runtime_error(where + " " + sps_rejection);
        if (encoder.blocked) throw std::runtime_error(where + " encoder or Annex B rejected the output");
        throw std::runtime_error(where + " synthetic frame missed encoder admission");
      }
    }
    if (mode.adaptive && n >= 90 && n < 150) verify(!sender.source_generation());
  };
  if (session) {
    draw(0);
    verify(preflight->first_idr_at().has_value());
    encoder.drain();
    encoder.retire();
    encoder.writer = {};
    cadence = {};
    encoder.open_encoder(backend, &sender);
    session->start(sender, *warmup, media);
    preflight.reset();
    session->play(sender, mode.fps(), mode.seconds, draw);
    encoder.drain();
    sender.close();
    return;
  }
  for (int n = 0; n < mode.frames(); ++n) draw(n);
  encoder.drain();
  sender.close();
  const auto& metrics = *tap->diagnostics;
  verify(metrics.attempts == writer.samples && metrics.accepted == writer.samples &&
         metrics.units == writer.samples && metrics.ahead == expected_ahead && !metrics.errors);
  const auto expected_retries = mode.static_joins() || (mode.pause_and_resume() && live) ? 1u : 0u;
  verify(metrics.retries == expected_retries && metrics.retry_submits == expected_retries &&
         metrics.paired_retries == expected_retries && metrics.post_gate == expected_retries);
  verify(metrics.refreshes == expected_refreshes && metrics.paired_refreshes == expected_refreshes &&
         !metrics.stage_race && !metrics.stage_error);
  const auto name = encoder.nvidia ? "NVENC" : encoder.intel ? "QSV" : "AMF";
  if (mode.adaptive) {
    verify(tap->closed == 1 && !writer.writer && !writer.pending && !encoder.blocked);
    verify(tap->counts == std::array<unsigned, 6>{30, 30, 15, 0, 15, 30});
    verify(tap->applied.size() == 6 && writer.samples == 120);
    for (unsigned i = 0; i < 6; ++i) {
      const auto& ack = tap->applied[i];
      verify(ack.revision == i + 1);
      if (i == 3) verify(ack.status == CastVideoStatus::suspended && ack.first_pts_us == -1);
      else verify(ack.status == CastVideoStatus::applied && ack.first_pts_us == i * 1000000 &&
                  ack.target_bps == (i == 0 || i == 5 ? 2'000'000u : 1'000'000u));
    }
    std::cout << name << " " << color.toStdString() << " bitrate per source second";
    for (const auto bytes : tap->sizes) std::cout << ' ' << bytes * 8;
    std::cout << '\n';
    verify(tap->sizes[2] < tap->sizes[0] && tap->sizes[5] > tap->sizes[2]);
    return;
  }
  if (mode.static_joins()) {
    const auto applied_frames = mode.rate_switches ? std::vector{0, 30, 60, 67, 75} : std::vector{0, 30, 54};
    verify(tap->applied.size() == applied_frames.size());
    for (std::size_t i = 0; i < applied_frames.size(); ++i) {
      const auto& ack = tap->applied[i];
      verify(ack.revision == i + 2 && ack.generation == 1 && ack.status == CastVideoStatus::applied &&
             ack.first_pts_us == mode.stamp(applied_frames[i]) / 10);
    }
  } else {
    verify(tap->applied.size() == 1 && tap->applied[0].status == CastVideoStatus::applied &&
           tap->applied[0].first_pts_us == 0);
  }
  verify(!writer.writer && !writer.pending && writer.samples == static_cast<std::size_t>(mode.frames()));
  verify(tap->closed == 1 && tap->last == mode.frames() - 1 && tap->got_idr[0]);
  if (mode.seconds) verify(tap->count == mode.frames());
  else if (mode.moonlight) {
    verify(tap->count == mode.frames());
    if (mode.rate_switches) verify(tap->idr_pts == std::vector<std::int64_t>{0, 1'000'000, 2'000'000});
    else verify(tap->got_idr[mode.fps()]);
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    reject_sps_at_writer(media, mode, writer, tap->first_unit);
#endif
  } else verify(tap->got_idr[30] && tap->got_idr[resume_frame]);
  auto& log = mode.seconds ? std::cerr : std::cout;
  if (mode.nvenc_only()) log << format.w << 'x' << format.h << " @ " << format.fps << " Hz ";
  log << name << " " << color.toStdString() << "/" << chroma << " frames=" << tap->count
      << " IDRs=" << tap->keys << '\n';
  if (mode.rate_switches) {
    log << "SSC2 IDR PTS us";
    for (const auto pts : tap->idr_pts) log << ' ' << pts;
    log << '\n';
  }
}

// Use the actual Windows Sender -> shared CastQueue boundary. The packet
// payloads exercise Annex B framing only. No network or device is involved.
void check_admission_queue() {
  using Access = CastTransportTestAccess;
  constexpr std::array<std::uint8_t, 28> image{
      0,0,0,1,64,1,128, 0,0,0,1,66,1,128, 0,0,0,1,68,1,128, 0,0,0,1,38,1,128};
  auto queue = std::make_shared<CastQueue>();
  windows_cast::Sender sender(queue);
  CastQueue warmup;
  const auto rate = CastFrameRate::fps_30;
  verify(warmup.configure_video(1920, 1080, CastPreference::smooth, rate));
  verify(warmup.video(warmup.video_plan(), 0, true, image, 0));
  (void)sender.configure(1920, 1080, CastPreference::smooth, rate);
  verify(!Access::prepare(warmup, *queue, {{1920,1080}, 8, 420, "709", false}).isEmpty());
  sender.audio_state(1, 0, 3);
  auto ack = Access::controls(*queue);
  verify(ack.size() == 1 && ack[0]["op"] == "audio_state");
  ack[0]["op"] = "audio_ack";
  verify(Access::input(*queue, ack[0]));
  auto change = [&](int revision, bool request) {
    verify(Access::input(*queue, {{"op", "video_plan"}, {"revision", revision},
        {"generation", 2}, {"fps", 30}, {"target_bps", 2'000'000}, {"peak_bps", 2'000'000},
        {"request_idr", request}, {"suspended", false}, {"probe", false}, {"rebuild", false}}));
  };
  auto stage = [&](qint64 us, quint64 tag) {
    auto p = sender.freeze().value();
    verify(sender.stage_input(us * 10, p, p.target_bps, p.peak_bps, tag).value());
  };
  auto output = [&](qint64 us, quint64 tag) {
    sender.video(us * 10, image);
    const auto packet = queue->take_local();
    verify(packet.size() == 53 && packet[0] == 'i' && qFromBigEndian<qint64>(packet.data() + 1) == us &&
           qFromBigEndian<quint64>(packet.data() + 17) == tag);
    verify(sender.accepted_capture(2, tag));
  };
  change(2, true);
  stage(0, 2);
  output(0, 2);
  change(3, true);
  const std::array<std::int16_t, 960> samples{};
  for (qint64 us = 0; us < 13'000'000; us += 10'000) {
    if (us && !(us % 500'000)) {
      change(3 + int(us / 500'000), us == 9'000'000);
      stage(us, 2);
      output(us, 2);
      verify(queue->video_plan().request_idr); // old frame proved only encoder settings
    }
    const auto floor = std::max<qint64>(0, us - 5'000);
    sender.audio(2, 1, us, floor, samples);
    const auto packet = queue->take_local();
    verify(packet.size() == 1954 && packet[0] == 'a' && packet[9] == 'A' &&
           qFromBigEndian<qint64>(packet.data() + 1) == floor &&
           qFromBigEndian<qint64>(packet.data() + 10) == us);
  }
  const auto marker = queue->video_plan().admission_revision;
  verify(marker == 21);
  stage(13'000'000, marker);
  change(29, true);
  stage(13'500'000, 2); // QSV still has the new IDR pending
  output(13'000'000, marker);
  sender.video(135'000'000, image);
  verify(queue->take_local().isEmpty() && queue->video_plan().request_idr);
  stage(13'550'000, 29);
  output(13'550'000, 29);
  verify(!queue->video_plan().request_idr && !sender.accepted_capture(2, marker));
  // The last new viewer cannot move the audio barrier for the first viewer.
  sender.audio(2, 1, 13'540'000, 13'530'000, samples);
  verify(queue->take_local().size() == 1954 && !queue->closed());
  sender.close();
  verify(queue->closed() && queue->take_local().isEmpty());
  std::cout << "PASS Sender + CastQueue, 26 tagged IDRs, 1300 continuous PCM, delayed IDR promotion\n";
}

int synthetic_cast(const QString& color_filter = {}, Trial mode = {}) {
  com_ptr<IDXGIFactory1> factory;
  check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
  using Adapter = std::pair<qsv::Backend, com_ptr<IDXGIAdapter1>>;
  std::vector<Adapter> adapters;
  for (UINT index = 0;; ++index) {
    com_ptr<IDXGIAdapter1> adapter;
    auto hr = factory->EnumAdapters1(index, adapter.put());
    if (hr == DXGI_ERROR_NOT_FOUND) break;
    check_hresult(hr);
    DXGI_ADAPTER_DESC1 desc{};
    check_hresult(adapter->GetDesc1(&desc));
    const auto backend = qsv::backend(desc.VendorId);
    if (backend == qsv::Backend::unsupported || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
    if (mode.nvenc_only() && backend != qsv::Backend::nvidia) continue;
    adapters.emplace_back(backend, std::move(adapter));
  }
  if (mode.seconds) {
    std::stable_partition(adapters.begin(), adapters.end(), [](const Adapter& entry) {
      return entry.first == qsv::Backend::nvidia;
    });
  }
  int passed{};
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
  bool moon_sdr{}, moon_pq{};
#endif
  for (const auto& [backend, adapter] : adapters) {
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                 nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put())))
      continue;
    context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    if (mode.seconds) {
      // Only one encoder may own the stream. Never append a restarted stream
      // after a partial failure on the first device.
      run(device.get(), context.get(), backend, color_filter, 420, mode);
      return 0;
    }
    for (int chroma : {420, 444}) {
      if (chroma == 444 && backend != qsv::Backend::nvidia) continue;
      for (const auto& color : {QStringLiteral("709"), QStringLiteral("p3"), QStringLiteral("pq")}) {
        try {
          run(device.get(), context.get(), backend, color, chroma);
          if (chroma == 420 && color != QStringLiteral("p3") && backend != qsv::Backend::intel)
            run(device.get(), context.get(), backend, color, chroma, {.adaptive = true});
          ++passed;
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
          if (chroma == 420 && color != QStringLiteral("p3")) {
            auto& tested = color == QStringLiteral("pq") ? moon_pq : moon_sdr;
            if (!tested) {
              run(device.get(), context.get(), backend, color, chroma, {.moonlight = true});
              tested = true;
            }
          }
#endif
        } catch (const qsv::Unavailable&) {
          std::cout << "QSV hardware unavailable\n";
        } catch (const Error& error) {
          if (error.code != ErrorCode::unsupported_encoding) throw;
          std::cout << "HEVC hardware unavailable\n";
        }
      }
    }
  }
  if (mode.nvenc_only()) throw std::runtime_error("NVENC required but no NVIDIA D3D11 device was available");
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
  if (passed && !(moon_sdr && moon_pq)) throw std::runtime_error("Both SSC2 HEVC encoder profiles are required");
#endif
  return passed ? 0 : 77;
}

#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
int moon_adapter(qsv::Backend requested, std::string_view vendor, bool rate_switches) {
  com_ptr<IDXGIFactory1> factory;
  check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
  for (UINT index = 0;; ++index) {
    com_ptr<IDXGIAdapter1> adapter;
    const auto status = factory->EnumAdapters1(index, adapter.put());
    if (status == DXGI_ERROR_NOT_FOUND) break;
    check_hresult(status);
    DXGI_ADAPTER_DESC1 desc{};
    check_hresult(adapter->GetDesc1(&desc));
    if (qsv::backend(desc.VendorId) != requested || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;

    std::cout << "SSC2 adapter " << index << " " << QString::fromWCharArray(desc.Description).toStdString()
              << " PCI " << std::hex << desc.VendorId << ':' << desc.DeviceId << std::dec << " 960x540 420 ";
    if (rate_switches) std::cout << "105 frames at 60, 15 and 30 Hz\n";
    else std::cout << "66 frames at 60 Hz\n";
    std::cout << std::flush;
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                    nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
    context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);

    int passed{};
    for (const auto& color : {QStringLiteral("709"), QStringLiteral("pq")}) {
      const auto profile = color.toStdString();
      try {
        run(device.get(), context.get(), requested, color, 420, {.moonlight = true, .selected_adapter = true,
            .rate_switches = rate_switches});
        std::cout << "PASS SSC2 " << profile << '\n';
        ++passed;
      } catch (const Error& error) {
        std::cerr << "FAIL SSC2 " << profile << " " << error.module << '\n';
      } catch (const winrt::hresult_error& error) {
        std::cerr << "FAIL SSC2 " << profile << " D3D HRESULT " << std::hex << error.code().value << std::dec << '\n';
      } catch (const std::exception& error) {
        std::cerr << "FAIL SSC2 " << profile << " " << error.what() << '\n';
      }
    }
    return passed == 2 ? 0 : 1;
  }
  std::cout << "No hardware adapter found for " << vendor << '\n';
  return 77;
}
#endif
}  // namespace
}  // namespace hdrshot

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string_view(argv[1]) == "--hdr-reference-white")
      return hdrshot::hdr_reference_white();
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--admission-queue")) {
      QCoreApplication app(argc, argv);
      hdrshot::check_encoder_rejections();
      hdrshot::check_retained_capture();
      hdrshot::check_admission_queue();
      return argc == 1 ? hdrshot::synthetic_cast() : 0;
    }
    const auto usage = [] {
      std::cerr << "Expected --hdr-reference-white, --ssc2 <864|1080|2160> <pq|709> <30|60> <smooth|quality> <seconds> <dynamic|fixed>, "
                   "--matrix-pipe <pq|709> <720|1080|2160> <30|60> <smooth|quality>, "
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
                   "--moon-pipe <pq|709> 2160 <30|60> <smooth|quality>, --moon-adapter <amd|intel|nvidia>, "
                   "--moon-rate <amd|intel|nvidia>, "
#endif
                   "piped stdout and --synthetic-pipe <pq|709|p3> <1..10> (720p) "
                   "or --synthetic-pipe <pq|709> 6 <1080|2160> (NVENC only)\n";
      return 64;
    };
#if defined(HDRSHOT_CAST_MOONLIGHT) && HDRSHOT_CAST_MOONLIGHT
    const std::string_view option = argc == 3 ? argv[1] : "";
    const bool rate_switches = option == "--moon-rate";
    if (option == "--moon-adapter" || rate_switches) {
      const std::string_view vendor(argv[2]);
      using Backend = hdrshot::qsv::Backend;
      const auto backend = vendor == "amd" ? Backend::amd : vendor == "intel" ? Backend::intel :
                           vendor == "nvidia" ? Backend::nvidia : Backend::unsupported;
      if (backend == Backend::unsupported) return usage();
      QCoreApplication app(argc, argv);
      return hdrshot::moon_adapter(backend, vendor, rate_switches);
    }
#endif
    if (argc == 8 && std::string_view(argv[1]) == "--ssc2" &&
        GetFileType(GetStdHandle(STD_INPUT_HANDLE)) == FILE_TYPE_PIPE &&
        GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_PIPE) {
      QCoreApplication app(argc, argv);
      const std::string_view height(argv[2]), fps(argv[4]), preference(argv[5]), duration(argv[6]), mode(argv[7]);
      const auto color = QString::fromLatin1(argv[3]);
      int seconds{};
      const auto parsed = std::from_chars(duration.data(), duration.data() + duration.size(), seconds);
      if (parsed.ec != std::errc{} || parsed.ptr != duration.data() + duration.size() ||
          (height != "864" && height != "1080" && height != "2160") ||
          (color != "709" && color != "pq") || (fps != "30" && fps != "60") ||
          (preference != "smooth" && preference != "quality") ||
          (mode != "fixed" && mode != "dynamic") || seconds < 1 || seconds > 180 ||
          (mode == "fixed" && (height == "864" || fps != "60" || seconds != 6))) return usage();
      return hdrshot::synthetic_cast(color, {.seconds = seconds,
          .height = height == "2160" ? 2160 : height == "1080" ? 1080 : 864,
          .ceiling = fps == "60" ? 60 : 30,
          .preference = preference == "quality" ? hdrshot::CastPreference::quality : hdrshot::CastPreference::smooth,
          .ssc2 = true, .dynamic = mode == "dynamic"});
    }
    const bool moon_pipe = argc == 6 && std::string_view(argv[1]) == "--moon-pipe";
    if (argc == 6 && (std::string_view(argv[1]) == "--matrix-pipe" || moon_pipe) &&
        GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_PIPE) {
#if !defined(HDRSHOT_CAST_MOONLIGHT) || !HDRSHOT_CAST_MOONLIGHT
      if (moon_pipe) return usage();
#endif
      const auto color = QString::fromLatin1(argv[2]);
      const std::string_view height(argv[3]), fps(argv[4]), preference(argv[5]);
      if ((color != "709" && color != "pq") || (height != "720" && height != "1080" && height != "2160") ||
          (moon_pipe && height != "2160") || (fps != "30" && fps != "60") ||
          (preference != "smooth" && preference != "quality")) return usage();
      return hdrshot::synthetic_cast(color, {.seconds = moon_pipe ? 3 : 2,
          .height = height == "2160" ? 2160 : height == "1080" ? 1080 : 720,
          .ceiling = fps == "60" ? 60 : 30,
          .preference = preference == "quality" ? hdrshot::CastPreference::quality : hdrshot::CastPreference::smooth,
          .moonlight = moon_pipe});
    }
    if ((argc != 4 && argc != 5) || std::string_view(argv[1]) != "--synthetic-pipe" ||
        GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) != FILE_TYPE_PIPE)
      return usage();
    const auto color = QString::fromLatin1(argv[2]);
    const std::string_view text(argv[3]);
    int seconds{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || seconds < 1 || seconds > 10 ||
        (color != "pq" && color != "p3" && color != "709"))
      return usage();
    if (argc == 5) {
      const std::string_view height(argv[4]);
      if (seconds != 6 || color == "p3" || (height != "1080" && height != "2160")) return usage();
      return hdrshot::synthetic_cast(color, {seconds, height == "1080" ? 1080 : 2160});
    }
    return hdrshot::synthetic_cast(color, {seconds});
  } catch (const hdrshot::Error& error) {
    if (argc == 5) std::cerr << "NVENC test failed in ";
    std::cerr << error.module << '\n';
  } catch (const winrt::hresult_error& error) {
    std::cerr << "D3D HRESULT " << std::hex << error.code().value << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
  return 1;
}

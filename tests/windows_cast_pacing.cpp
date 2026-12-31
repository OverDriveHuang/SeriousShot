// Manual offline test. Synthetic FP16 -> production converter, cadence,
// encoder and Sender -> in-memory access units -> native MFT. No WGC,
// socket, desktop window, audio, application or media file is involved.
#include "platform/windows/windows_recording_video.cpp"
#include "windows_cast_pacing_chart.hpp"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <array>
#include <cstdio>
#include <string_view>

namespace hdrshot::pacing {
namespace decoder = windows_cast::video_detail;

void check(bool ok, const char* reason) {
  if (!ok) throw std::runtime_error(reason);
}

struct Cell {
  int height, fps;
  bool pq, quality, refresh;
  int width() const { return height * 16 / 9; }
  int target() const {
    const int base = height == 864 ? 3'200'000 : height == 1080 ? 4'000'000 : 8'000'000;
    return quality ? 2 * base : base;
  }
  int tick(int index) const { return index < 2 ? 60 * index : 120 + (index - 2) * (120 / fps); }
  int frames() const { return 2 + fps * 2; }
};

struct Packet {
  qint64 pts;
  bool key;
  QByteArray bytes;
};

struct Tap final : CastSink {
  explicit Tap(Cell settings) : cell(settings) {}
  Cell cell;
  CastVideoPlan plan{};
  std::vector<Packet> packets;
  int applied{}, closed{}, inputs{}, submitted{};
  std::size_t stored{};

  bool configure_video(int w, int h, CastPreference preference, CastFrameRate rate) override {
    check(!plan.revision && w == cell.width() && h == cell.height && int(rate) == cell.fps &&
          (preference == CastPreference::quality) == cell.quality, "Unexpected encoder configuration");
    // Take the actual aligned reference plan without arming a transport.
    CastQueue initial;
    check(initial.configure_video(w, h, preference, rate), "Initial budget unavailable");
    plan = initial.video_plan();
    check(plan.target_bps == unsigned(cell.target()) && plan.peak_bps == plan.target_bps,
          "Reference bitrate mismatch");
    return true;
  }
  CastVideoPlan video_plan() const override { return plan; }
  bool video(const CastVideoPlan& frozen, std::int64_t pts, bool key,
             std::span<const std::uint8_t> bytes, std::uint64_t origin) override {
    const int index = int(packets.size());
    check(!closed && index < cell.frames() && frozen == plan && origin == 2,
          "Unexpected packet, generation or origin");
    const int tick = cell.tick(index);
    check(pts == tick * 1'000'000LL / 120, "Wrong 120 Hz source slot or encoder PTS");
    check(tick % (cell.refresh ? 60 : 120) || key, "Missing periodic IDR");
    check(!bytes.empty() && bytes.size() <= cast_max_video_bytes &&
          stored + bytes.size() <= 64u * 1024 * 1024, "Access unit or cell exceeds storage bound");
    stored += bytes.size();
    packets.push_back({pts, key, QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size()))});
    if (key) plan.request_idr = false;
    return true;
  }
  void video_applied(const CastVideoApplied& ack) override {
    check(!closed && !applied && ack.status == CastVideoStatus::applied &&
          ack.revision == plan.revision && ack.generation == plan.generation &&
          ack.fps == plan.fps && ack.target_bps == plan.target_bps && ack.peak_bps == plan.peak_bps &&
          ack.first_pts_us == 0 && packets.size() == 1 && packets.front().key,
          "Drop, failed reconfiguration or invalid first IDR acknowledgement");
    ++applied;
  }
  void close() override { ++closed; }
};

struct Hardware {
  qsv::Backend backend;
  com_ptr<ID3D11Device> device;
  com_ptr<ID3D11DeviceContext> context;
  explicit Hardware(qsv::Backend selected) : backend(selected) {
    com_ptr<IDXGIFactory1> factory;
    check_hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()));
    for (UINT i = 0;; ++i) {
      com_ptr<IDXGIAdapter1> adapter;
      const auto hr = factory->EnumAdapters1(i, adapter.put());
      if (hr == DXGI_ERROR_NOT_FOUND) return;
      check_hresult(hr);
      DXGI_ADAPTER_DESC1 desc{};
      check_hresult(adapter->GetDesc1(&desc));
      if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || qsv::backend(desc.VendorId) != backend) continue;
      check_hresult(D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
          nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
      context.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
      return;
    }
  }
};

void encode(Hardware& gpu, const std::shared_ptr<Tap>& tap, QJsonObject& result) {
  const auto cell = tap->cell;
  ResolvedRecording spec{};
  spec.selection.local_pixels = {0, 0, cell.width(), cell.height};
  spec.target = RecordingTarget::cast;
  spec.chroma = RecordingChroma::yuv420;
  spec.cast_settings = RecordingCastSettings{cell.quality ? CastPreference::quality : CastPreference::smooth,
                                             static_cast<CastFrameRate>(cell.fps)};
  spec.format = cast_format(cell.pq ? RecordingRange::hdr : RecordingRange::sdr, *spec.cast_settings);
  WindowsDisplayInfo display{};
  display.source_white = {true, 203.};
  display.advanced_color_mode = 2;
  auto device = gpu.device.get();
  auto context = gpu.context.get();
  windows_cast::Sender sender(tap);
  EncoderSet encoder(spec);
  encoder.device.copy_from(device);
  const auto& f = encoder.format;
  Chart chart(device, f.w, f.h, f.hdr);
  encoder.converter.create(device, f, display, spec.selection.local_pixels);
  encoder.open_encoder(gpu.backend, &sender);
  // Model first admission after configuration. No admission changes on
  // repeat. The optional half-second request only refreshes the same GOP.
  tap->plan.revision = tap->plan.generation = tap->plan.admission_revision = 2;
  std::uint64_t origin{};
  windows_cast::LiveCadence cadence;
  QElapsedTimer elapsed;
  elapsed.start();
  for (int tick = 0; tick < 360; ++tick) {
    if (tick < 120 && tick != 0 && tick != 60) continue;
    ++tap->inputs;
    if (cell.refresh && tick % 60 == 0) tap->plan.request_idr = true;
    const auto frozen = sender.freeze();
    check(frozen.has_value(), "Sender closed during matrix");
    // Offer every candidate to the production scheduler before conversion.
    // Only the input clock is simulated. The elapsed timer covers GPU work.
    const auto pts = tick * 10'000'000LL / 120;
    const RecordingClock::time_point wall{std::chrono::nanoseconds(pts * 100)};
    cadence.configure(frozen->fps, wall);
    const bool ready = cadence.ready(wall);
    check(ready == (tick % (120 / cell.fps) == 0), "Cadence admitted the wrong input slot");
    if (!ready) continue;
    if (tick != 60) {
      auto image = chart.draw(context, unsigned(tick), f.h);
      encoder.converter.run(device, context, image, f);
      origin = frozen->admission_revision;
    }
    check(encoder.encode_converted(pts, frozen, origin), "Scheduled input lost after conversion");
    cadence.committed(wall, wall);
    ++tap->submitted;
  }
  encoder.drain();
  result["encode_elapsed_us"] = elapsed.nsecsElapsed() / 1000;
  check(!encoder.writer.pending && !encoder.writer.writer && !encoder.blocked &&
        encoder.writer.samples == tap->packets.size() && sender.first_idr_at().has_value(),
        "Unexpected file writer, unreported media or missing first IDR");
  encoder.retire();
  sender.close();
  check(tap->inputs == 242 && tap->submitted == cell.frames() && tap->closed == 1 && tap->applied == 1 &&
        int(tap->packets.size()) == cell.frames(), "Incomplete encode or retirement");
}

// Each quality run immediately follows the same source at the smooth
// reference bitrate. Revisit the same tick and digit even when now correct.
using ProbeSlots = std::array<unsigned, 240>;
bool decode(const Tap& tap, QJsonObject& result, ProbeSlots& previous) {
  const auto cell = tap.cell;
  const CastMedia media{{cell.width(), cell.height}, cell.pq ? 10 : 8, 420,
                        cell.pq ? QStringLiteral("pq") : QStringLiteral("709"), false, true, true};
  const decoder::Format format(media);
  int decoded{}, markers{}, glyphs{}, digits{}, strokes{}, independent{};
  std::array<int, 3> counts{}, keys{};
  std::array<qint64, 3> bits{};
  QJsonArray bytes, stamps, idrs, probes;
  if (!cell.quality) previous.fill(0);
  QElapsedTimer elapsed;
  elapsed.start();
  {
    decoder::Decoder continuous(format);
    auto receive = [&](const decoder::Picture& picture) {
      check(decoded < cell.frames() && picture.centered && picture.pts_us == tap.packets[decoded].pts,
            "Missing, misordered or non-centered output");
      const auto tick = cell.tick(decoded++);
      const Readback read{picture, cell.pq};
      markers += read.marker() != (tick < 120 ? 0 : tick);
      ++counts[tick / 120];
      if (tick >= 120 && tick < 240) {
        glyphs += 10;
        read.digits(cell.width(), cell.height, tick, digits, strokes,
                    [&](int slot, int digit, int expected, int actual, int x, int y, const auto& samples) {
          const unsigned flag = 1u << slot;
          const bool control = cell.quality && (previous[tick] & flag);
          if (!control && expected == actual) return;
          if (!cell.quality) previous[tick] |= flag;
          // At most ten compact records per scrolling frame (600 per cell).
          // Only the seven luma samples used by the original decision.
          probes.append(QJsonArray{tick, decoded - 1, slot, digit, expected, actual, expected ^ actual,
                                   x, y, control, samples[0], samples[1], samples[2], samples[3],
                                   samples[4], samples[5], samples[6]});
        });
      }
    };
    for (const auto& packet : tap.packets) {
      const auto second = int(packet.pts / 1'000'000);
      keys[second] += packet.key;
      bits[second] += packet.bytes.size() * 8;
      bytes.append(qint64(packet.bytes.size()));
      stamps.append(packet.pts);
      if (packet.key) idrs.append(packet.pts);
      continuous.push(packet.pts, packet.key, packet.bytes, receive);
    }
    continuous.drain(receive);
  }
  result["decode_elapsed_us"] = elapsed.nsecsElapsed() / 1000;
  result["decoded"] = QJsonArray{counts[0], counts[1], counts[2]};
  result["keys"] = QJsonArray{keys[0], keys[1], keys[2]};
  result["bits"] = QJsonArray{bits[0], bits[1], bits[2]};
  result["frame_bytes"] = bytes;
  result["pts_us"] = stamps;
  result["idr_pts_us"] = idrs;
  result["marker_errors"] = markers;
  result["glyphs"] = glyphs;
  result["glyph_errors"] = digits;
  result["stroke_errors"] = strokes;
  if (!probes.isEmpty()) {
    result["glyph_columns"] = "tick120,frame0,slot0,digit,expected,actual,xor,x,y,control,Ya,Yb,Yc,Yd,Ye,Yf,Yg";
    result["glyph_rule"] = "Y<112; bits 0..6 top,upper-right,lower-right,bottom,lower-left,upper-left,middle";
    result["glyph_probes"] = probes;
  }
  elapsed.restart();
  // Each independently advertised access point must decode with no prior
  // references. Drain explicitly because the MFT can hold the last output.
  for (int i = 0; i < cell.frames(); ++i) {
    const auto& packet = tap.packets[i];
    if (!packet.key) continue;
    decoder::Decoder late(format);
    int got{};
    auto receive = [&](const decoder::Picture& picture) {
      const auto tick = cell.tick(i);
      check(!got && picture.centered && picture.pts_us == packet.pts &&
            Readback{picture, cell.pq}.marker() == (tick < 120 ? 0 : tick), "Independent IDR decode failed");
      ++got;
    };
    late.push(packet.pts, true, packet.bytes, receive);
    late.drain(receive);
    check(got == 1, "No independent IDR picture");
    result["independent_idrs"] = ++independent;
  }
  result["independent_elapsed_us"] = elapsed.nsecsElapsed() / 1000;
  check(counts == std::array<int, 3>{2, cell.fps, cell.fps} && glyphs == cell.fps * 10,
        "Wrong static, scrolling or motion count");
  check(!markers, "Decoded 12-bit source marker mismatch");
  // A damaged glyph is a quality failure. The decoded stream is intact,
  // so keep measuring the other cells and fail the matrix at the end.
  return !digits && !strokes;
}

void output(QJsonObject row, const QString& status, const QString& reason = {}) {
  row["status"] = status;
  if (!reason.isEmpty()) row["reason"] = reason;
  std::puts(QJsonDocument(row).toJson(QJsonDocument::Compact).constData());
  std::fflush(stdout);
}

int matrix(const QString& name, bool refresh, bool only_4k) {
  QJsonObject result{{"backend", name}, {"refresh_500", refresh}, {"simulated_hz", 120}};
  try {
    Hardware gpu(name == "nvenc" ? qsv::Backend::nvidia : qsv::Backend::amd);
    if (!gpu.device) {
      output(result, "unavailable", "Requested D3D11 adapter absent");
      return 77;
    }
    const auto common = result;
    bool quality_failure{};
    ProbeSlots previous{};
    for (int h : {864, 1080, 2160}) {
      if (only_4k && h != 2160) continue;
      for (int fps : {30, 60})
        for (bool pq : {false, true})
          for (bool quality : {false, true}) {
            const Cell cell{h, fps, pq, quality, refresh};
            result = common;
            result["height"] = h;
            result["width"] = cell.width();
            result["fps"] = fps;
            result["pq"] = pq;
            result["quality"] = quality;
            result["target"] = cell.target();
            auto tap = std::make_shared<Tap>(cell);
            encode(gpu, tap, result);
            result["inputs"] = tap->inputs;
            result["submitted"] = tap->submitted;
            result["applied"] = tap->applied;
            result["dropped"] = tap->submitted - int(tap->packets.size());
            if (decode(*tap, result, previous)) {
              output(result, "pass");
            } else {
              quality_failure = true;
              output(result, "fail", "Decoded seven-segment stroke mismatch");
            }
          }
    }
    return quality_failure ? 1 : 0;
  } catch (const decoder::DecoderUnavailable&) {
    output(result, "unavailable", "Native HEVC MFT or required output format absent");
    return 77;
  } catch (const Error& error) {
    const bool unsupported = error.code == ErrorCode::unsupported_encoding;
    auto reason = QString::fromStdString(error.module);
    for (const auto& [key, value] : error.safe_context)
      reason += QString::fromStdString(" " + key + "=" + value);
    output(result, unsupported ? "unavailable" : "fail", reason);
    if (unsupported) return 77;
  } catch (const winrt::hresult_error& error) {
    output(result, "fail", QString("HRESULT 0x%1").arg(quint32(error.code().value), 8, 16, QChar('0')));
  } catch (const std::exception& error) {
    output(result, "fail", QString::fromUtf8(error.what()));
  }
  return 1;
}
}  // namespace hdrshot::pacing

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  const auto args = app.arguments();
  const bool refresh = args.contains("--refresh-500");
  const bool only_4k = args.contains("--4k-only");
  if (args.size() == 3 + int(refresh) + int(only_4k) && args[1] == "--matrix" &&
      (args[2] == "nvenc" || args[2] == "amf"))
    return hdrshot::pacing::matrix(args[2], refresh, only_4k);
  std::fputs("Expected --matrix nvenc|amf [--refresh-500] [--4k-only]\n", stderr);
  return 64;
}

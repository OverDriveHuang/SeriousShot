#include "platform/windows/windows_cast_video.hpp"
#include "platform/windows/windows_cast_video_moonlight.hpp"
#include "platform/windows/windows_cast_video_test.hpp"

#include <QFile>
#include <QtEndian>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string_view>
#include <thread>

namespace {
using namespace hdrshot;
using namespace windows_cast;
using namespace windows_cast::video_detail;
using Status = Video::DecodeStatus;
using Present = Video::PresentStatus;

struct Example {
  QSize size;
  bool pq, centered;
  const char* idr;
  const char* p;
  unsigned y, u, v;

  CastMedia media() const {
    return {size, pq ? 10 : 8, 420, pq ? QStringLiteral("pq") : QStringLiteral("709"),
            false, true, true, true};
  }
};

// Synthetic fixed-colour x265 AUs. The 256x160 sequences allow the hardware
// test to run on drivers that cannot configure very small HEVC surfaces.
const Example sdr{{256, 160}, false, true,
    "000000014601100000000140010c01ffff01600000030090000003000003003cba02400000000142010101600000030090000003000003003ca008080a165ba4a4c2f016a021a034820000030002000003007810000000014401c07181120000012801ade0c7a617a881ffc0d293808fbc3c8fae11db50000003000003000003002c2000",
    "0000014601300000010201d0097882f09c8000043c", 200, 87, 144};
const Example pq{{256, 160}, true, true,
    "000000014601100000000140010c01ffff02200000030090000003000003003cba02400000000142010102200000030090000003000003003ca008080a1365ba4a4c2f016a1220134820000003002000000781000000014401c07181120000012801ade0d1166fa309cc8bbaebb69c62800000030000030000085800",
    "0000014601300000010201d0097887c09980001890", 724, 512, 512};
// A separate PQ frame uses a horizontal Cb step (408 to 600) and a
// vertical Cr step (580 to 460) at constant 724 luma before compression.
constexpr auto pq_spatial =
    "000000014601100000000140010c01ffff02200000030090000003000003003cba02400000000142010102200000030090000003000003003ca008080a1365ba4a4c2f016a1220134820000003002000000781000000014401c07181120000012801ac13e0e7de5ffc58fffffe66efb2f1540a345f32be05c8fca92edf15a0bb0490080000c776d8707fcc3891972dc146f4c43e5b7001d700000302a60624";
// Same cropped picture with three distinct chroma-location declarations:
// explicit Center (1), explicit Left (0), and no location flag.
const Example cropped_center{{96, 66}, false, true,
    "000000014601100000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea0308147c465ba4a4c2f016a021a034820000003002000000781000000014401c07181120000012801ade0c7a617a881ffc0d293808fbc3c929bc6dc4f70",
    nullptr, 200, 87, 144};
const Example left{{96, 66}, false, false,
    "000000014601100000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea0308147c465ba4a4c2f016a021a03c20000030002000003007810000000014401c07181120000012801ade0c7a617a881ffc0d293808fbc3c929bc6dc4f70",
    nullptr, 200, 87, 144};
const Example implicit_left{{96, 66}, false, false,
    "000000014601100000000140010c01ffff01600000030090000003000003001eba02400000000142010101600000030090000003000003001ea0308147c465ba4a4c2f016a021a0208000003000800000301e040000000014401c07181120000012801ade0c7a617a881ffc0d293808fbc3c929bc6dc4f70",
    nullptr, 200, 87, 144};

struct HiddenWindow {
  HWND hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"Cast synthetic test",
                              WS_POPUP, 0, 0, 128, 96, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  HiddenWindow() { require(hwnd && !IsWindowVisible(hwnd)); }
  ~HiddenWindow() { DestroyWindow(hwnd); }
};

std::optional<bool> validated(const QByteArray& bytes, const Format& format) {
  return validate_access_unit({reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                               static_cast<size_t>(bytes.size())}, format, true, true);
}

void check_yuv(const Example& example, const std::uint8_t* data, size_t pitch, unsigned storage_height) {
  const auto load = [&](const std::uint8_t* sample) {
    if (!example.pq) return static_cast<unsigned>(sample[0]);
    require((sample[0] & 63) == 0);
    return (sample[0] | static_cast<unsigned>(sample[1]) << 8) >> 6;
  };
  const unsigned bytes = example.pq ? 2 : 1;
  for (const unsigned row : {0u, static_cast<unsigned>(example.size.height() - 1)}) {
    for (const unsigned column : {0u, static_cast<unsigned>(example.size.width() - 1)}) {
      const auto* uv = data + (storage_height + row / 2) * pitch + column / 2 * bytes * 2;
      require(load(data + row * pitch + column * bytes) == example.y &&
              load(uv) == example.u && load(uv + bytes) == example.v);
    }
  }
}

void check_readback(const WindowsD3DDevice& gpu, const Example& example, const DecodedPicture& picture) {
  require(picture.hardware && picture.sampled && picture.software.empty());
  auto* copied = picture.sampled->texture.get();
  D3D11_TEXTURE2D_DESC desc{};
  copied->GetDesc(&desc);
  desc.BindFlags = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  com_ptr<ID3D11Texture2D> staging;
  check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, staging.put()));
  picture.sampled->copy_from(gpu.context.get(), *picture.hardware);
  gpu.context->CopyResource(staging.get(), copied);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  check_hresult(gpu.context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
  try {
    check_yuv(example, static_cast<const std::uint8_t*>(mapped.pData), mapped.RowPitch, desc.Height);
  } catch (...) {
    gpu.context->Unmap(staging.get(), 0);
    throw;
  }
  gpu.context->Unmap(staging.get(), 0);
}

void native_spatial_draw(WindowsD3DDevice& gpu) {
  const Format format(pq.media());
  const auto bytes = QByteArray::fromHex(pq_spatial);
  const auto location = validated(bytes, format);
  auto lock = gpu.context.as<ID3D11Multithread>();
  lock->SetMultithreadProtected(TRUE);
  MoonlightDecoder hardware(format, gpu, lock.get(), true);
  MoonlightDecoder software(format, gpu, lock.get(), false);
  auto native = hardware.push(0, true, bytes, location);
  auto packed = software.push(0, true, bytes, location);
  require(native.size() == 1 && packed.size() == 1);
  const auto& surface = native.front();
  const auto& pixels = packed.front();
  require(surface.hardware && surface.sampled && pixels.centered && surface.centered && !pixels.software.empty());

  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = format.width;
  desc.Height = format.height;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  com_ptr<ID3D11Texture2D> rendered, readback;
  com_ptr<ID3D11RenderTargetView> view;
  check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, rendered.put()));
  check_hresult(gpu.device->CreateRenderTargetView(rendered.get(), nullptr, view.put()));
  desc.BindFlags = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, readback.put()));

  Pixels renderer(gpu, format);
  renderer.upload({pixels.software.data(), format.width * 2, format.height, pixels.centered, pixels.pts});
  surface.sampled->copy_from(gpu.context.get(), *surface.hardware);
  // Probe both interiors and the Center-sited interpolation across the two
  // steps. Each side of the comparison uses the production pixel shader.
  constexpr std::array<POINT, 8> spots{{{20, 20}, {200, 20}, {20, 140}, {200, 140},
                                       {127, 65}, {128, 65}, {75, 79}, {75, 80}}};
  using Pixel = std::array<float, 4>;
  const auto read = [&](const WindowsDisplayTransform& display, bool mapped, const PlanarCopy* source) {
    renderer.draw(display, mapped, view.get(), source ? source->y.get() : nullptr,
                  source ? source->uv.get() : nullptr);
    gpu.context->CopyResource(readback.get(), rendered.get());
    D3D11_MAPPED_SUBRESOURCE map{};
    check_hresult(gpu.context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &map));
    std::array<Pixel, spots.size()> values{};
    for (size_t i = 0; i < spots.size(); ++i) {
      const auto* row = static_cast<const std::uint8_t*>(map.pData) + size_t(spots[i].y) * map.RowPitch;
      std::memcpy(values[i].data(), row + size_t(spots[i].x) * sizeof(Pixel), sizeof(Pixel));
    }
    gpu.context->Unmap(readback.get(), 0);
    return values;
  };
  for (const bool hdr : {true, false}) {
    WindowsDisplayInfo info{};
    info.advanced_color_mode = hdr ? 2 : 1;
    info.source_white = {hdr, 200};
    const auto display = WindowsDisplayTransform::create(gpu.device.get(), info);
    require(bool(display));
    const auto compare = [&](bool mapping) {
      const auto native_rgb = read(*display.value(), mapping, surface.sampled.get());
      const auto software_rgb = read(*display.value(), mapping, nullptr);
      for (size_t i = 0; i < native_rgb.size(); ++i) {
        require(native_rgb[i][3] == 1.0f && software_rgb[i][3] == 1.0f);
        for (size_t channel = 0; channel < 3; ++channel) {
          require(std::isfinite(native_rgb[i][channel]));
          require(std::abs(native_rgb[i][channel] - software_rgb[i][channel]) < 0.0002f);
        }
      }
      return native_rgb;
    };
    const auto plain = compare(false);
    const auto native_rgb = compare(true);
    // Cb changes blue horizontally and Cr changes red vertically, even
    // through RWTMO. HDR output remains extended linear scRGB.
    require(std::abs(native_rgb[0][2] - native_rgb[1][2]) > 0.02f);
    require(std::abs(native_rgb[0][0] - native_rgb[2][0]) > 0.02f);
    if (hdr) {
      require(native_rgb[0][0] > 1.0f && native_rgb == plain);
    } else {
      // The upper-left patch has a clipped red but an unsaturated mapped green.
      require(native_rgb[0][1] > .02f && plain[0][1] - native_rgb[0][1] > .02f);
      for (const auto& pixel : native_rgb)
        require(pixel[0] <= 1.f && pixel[1] <= 1.f && pixel[2] <= 1.f);
    }
    std::printf("PQ spatial %s (20,20) off=(%.7f %.7f %.7f) on=(%.7f %.7f %.7f)\n",
                hdr ? "HDR" : "SDR", plain[0][0], plain[0][1], plain[0][2],
                native_rgb[0][0], native_rgb[0][1], native_rgb[0][2]);
  }
  std::puts("D3D11VA spatial PQ: original P010 SRVs match software YUV in the production HDR and SDR draws");
}

void native_decode(const WindowsD3DDevice& gpu, const Example& example, bool hardware) {
  const Format format(example.media());
  auto lock = gpu.context.try_as<ID3D11Multithread>();
  if (hardware) {
    require(bool(lock));
    lock->SetMultithreadProtected(TRUE);
  }
  MoonlightDecoder decoder(format, gpu, lock.get(), hardware);
  const auto bytes = QByteArray::fromHex(example.idr);
  auto pictures = decoder.push(33333, true, bytes, validated(bytes, format));
  require(pictures.size() == 1);
  const auto& picture = pictures.front();
  require(picture.pts == 33333 && picture.centered == example.centered &&
          picture.coded_width >= format.width && picture.coded_height >= format.height);
  if (&example == &cropped_center) require(picture.coded_height > format.height);
  if (hardware) check_readback(gpu, example, picture);
  else {
    require(!picture.hardware && !picture.sampled);
    check_yuv(example, picture.software.data(), format.width * (format.ten ? 2 : 1), format.height);
  }
  if (example.p) {
    auto next = decoder.push(50000, false, QByteArray::fromHex(example.p), {});
    require(next.size() == 1 && next.front().pts == 50000 && bool(next.front().hardware) == hardware);
  }
}

void chroma_contract(HWND hwnd) {
  const auto reject_left = [&](const Example& example) {
    const auto bytes = QByteArray::fromHex(example.idr);
    require(validated(bytes, Format(example.media())) == false);
    Video viewer(hwnd, example.media());
    require(viewer.moonlight() && viewer.decode_frame(0, true, bytes).status == Status::need_key);
    require(!viewer.failed() && !viewer.device_lost());
  };
  reject_left(left);
  reject_left(implicit_left);
  auto compatibility_media = left.media();
  compatibility_media.moonlight = false;
  try {
    Video viewer(hwnd, compatibility_media);
    require(!viewer.moonlight());
  } catch (const DecoderUnavailable&) {
    std::puts("Legacy Media Foundation decoder unavailable on this host");
    return;
  }
  for (const auto* example : {&left, &implicit_left}) {
    Decoder decoder(Format(example->media()));
    unsigned count{};
    const auto check = [&](const Picture& picture) {
      require(picture.pts_us == 0 && !picture.centered);
      check_yuv(*example, picture.data, picture.pitch, picture.storage_height);
      ++count;
    };
    decoder.push(0, true, QByteArray::fromHex(example->idr), check);
    decoder.drain(check);
    require(count == 1);
  }
  std::puts("Negotiated Center rejects explicit and implicit Left; legacy Media Foundation preserves cropped Left");
}

void validate_and_fallback(HWND hwnd, bool hardware_available) {
  MoonlightVideoTest config;
  config.reject_hardware_start = hardware_available;
  auto video = config.open(hwnd, sdr.media());
  const auto idr = QByteArray::fromHex(sdr.idr);
  const auto delta = QByteArray::fromHex(sdr.p);
  require(video->moonlight() && !video->failed());
  require(video->decode_frame(0, false, delta).status == Status::need_key);
  require(video->decode_frame(0, true, idr.left(20)).status == Status::need_key);
  require(video->decode_frame(0, true, QByteArray::fromHex(pq.idr)).status == Status::need_key);
  require(video->decode_frame(-1, true, idr).status == Status::need_key);
  require(video->decode_frame(0, false, idr).status == Status::need_key);
  auto first = video->decode_frame(0, true, idr);
  require(first.status == Status::ok && first.frames.size() == 1 &&
          first.frames.front()->pts_us == 0 && !first.frames.front()->hardware);
  auto next = video->decode_frame(16667, false, delta);
  require(next.status == Status::ok && next.frames.size() == 1 && next.frames.front()->pts_us == 16667);
  require(video->decode_frame(16667, false, delta).status == Status::need_key);
  video->reset_decode();
  require(video->decode_frame(0, false, delta).status == Status::need_key);
  require(video->decode_frame(0, true, idr).status == Status::ok &&
          !video->failed() && !video->device_lost());
}

void decode_failures(HWND hwnd, bool hardware_available) {
  MoonlightVideoTest config;
  MoonlightVideoTest::DecodeInjection next;
  unsigned submits{};
  config.before_send_packet = [&](bool) {
    ++submits;
    return std::exchange(next, {});
  };
  const auto idr = QByteArray::fromHex(sdr.idr);
  const auto delta = QByteArray::fromHex(sdr.p);
  auto video = config.open(hwnd, sdr.media());
  const auto check_idr = [&](qint64 pts, bool hardware) {
    const auto found = video->decode_frame(pts, true, idr);
    require(found.status == Status::ok && found.frames.size() == 1 &&
            found.frames.front()->hardware == hardware);
  };

  check_idr(0, hardware_available);
  next = {AVERROR_INVALIDDATA, false};
  require(video->decode_frame(16667, false, delta).status == Status::need_key && !video->failed());
  check_idr(33333, hardware_available);

  if (hardware_available) {
    next = {AVERROR(ENOTSUP), true};
    require(video->decode_frame(50000, false, delta).status == Status::need_key && !video->failed());
    const auto before = submits;
    check_idr(66667, false);
    require(submits == before + 1);
  }
  video.reset();

  for (const auto fault : {AVERROR(ENOMEM), AVERROR(EAGAIN), AVERROR(EINVAL), AVERROR_EXTERNAL}) {
    const auto trial = config.open(hwnd, sdr.media());
    next = {fault, false};
    const auto before = submits;
    const auto result = trial->decode_frame(0, true, idr);
    require(result.status == Status::fatal && result.frames.empty() && submits == before + 1);
    require(trial->failed() && !trial->device_lost());
  }
}

void refresh_device_loss(HWND hwnd) {
  MoonlightVideoTest config;
  bool removed = false;
  config.device_status = [&] { return removed ? DXGI_ERROR_DEVICE_REMOVED : S_OK; };
  auto video = config.open(hwnd, sdr.media());
  config.display_transform = [&] {
    removed = true;
    return false;
  };
  require(!video->refresh(false) && video->failed() && video->device_lost());
}

void gpu_flights(HWND hwnd, bool hardware_available) {
  MoonlightVideoTest config;
  ULONGLONG time = 50;
  bool current = false, complete = false;
  unsigned draws{}, submits{};
  HRESULT next_present = DXGI_ERROR_WAS_STILL_DRAWING;
  HRESULT query_error = S_OK;
  HRESULT reported_device = S_OK;
  config.now = [&] { return time; };
  config.drawn = [&] { ++draws; };
  config.present = [&] { ++submits; return next_present; };
  config.completion = [&] { return FAILED(query_error) ? query_error : complete ? S_OK : S_FALSE; };
  config.device_status = [&] { return reported_device; };
  std::mutex mutex;
  const PresentationGate gate{mutex, [&] { return current; }};
  auto video = config.open(hwnd, pq.media());
  auto output = video->decode_frame(0, true, QByteArray::fromHex(pq.idr));
  require(output.status == Status::ok && output.frames.size() == 1 &&
          output.frames.front()->hardware == hardware_available);
  auto frame = output.frames.front();
  require(video->stage_frame(frame) && video->refresh(false, gate));
  require(video->last_present_status() == Present::rejected && !draws && !submits && !config.pending(*video));

  current = true;
  config.drawn = [&] { ++draws; current = false; };
  require(video->stage_frame(frame) && video->refresh(false, gate));
  require(video->last_present_status() == Present::rejected && draws == 1 && !submits && config.pending(*video) == 1);
  video->discard_staged();
  require(config.pending(*video) == 1);
  current = true;
  config.drawn = [&] { ++draws; };
  require(video->stage_frame(frame) && video->refresh(false, gate));
  require(video->last_present_status() == Present::busy && !video->presented() && config.pending(*video) == 2);
  next_present = DXGI_STATUS_OCCLUDED;
  require(video->refresh(false, gate) && video->last_present_status() == Present::occluded && !video->presented());
  next_present = S_OK;
  require(video->refresh(false, gate) && video->last_present_status() == Present::submitted && video->presented() == 1);
  require(video->refresh(false, gate) && video->last_present_status() == Present::idle && video->presented() == 1);
  complete = true;
  const auto drain_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (config.pending(*video) && std::chrono::steady_clock::now() < drain_end) {
    require(video->refresh(false, gate));
    Sleep(1);
  }
  require(!config.pending(*video));

  complete = false;
  next_present = DXGI_ERROR_WAS_STILL_DRAWING;
  require(video->stage_frame(frame));
  for (unsigned at = 0; at < max_gpu_frames; ++at) require(video->refresh(false, gate));
  const auto before = draws;
  require(video->refresh(false, gate) && draws == before && config.pending(*video) == max_gpu_frames);
  time += gpu_completion_timeout_ms;
  require(!video->refresh(false, gate) && video->failed() &&
          !video->device_lost() && config.pending(*video) == max_gpu_frames);
  // A later removal during retirement must not replace timeout as the first failure.
  query_error = DXGI_ERROR_DEVICE_REMOVED;
  require(!video->refresh(false, gate) && !video->device_lost());
  const std::weak_ptr<const Video::Frame> retained = frame;
  frame.reset();
  output.frames.clear();
  require(!retained.expired());
  video.reset();
  require(retained.expired());

  time = 50;
  query_error = S_OK;
  video = config.open(hwnd, pq.media());
  output = video->decode_frame(0, true, QByteArray::fromHex(pq.idr));
  require(output.status == Status::ok && output.frames.size() == 1);
  require(video->stage_frame(output.frames.front()) && video->refresh(false, gate));
  query_error = DXGI_ERROR_DEVICE_REMOVED;
  require(!video->refresh(false, gate) && video->failed() &&
          video->device_lost() && config.pending(*video) == 1);
  require(video->decode_frame(0, true, QByteArray::fromHex(pq.idr)).status == Status::fatal);
  require(!video->stage_frame(output.frames.front()));
  video.reset();
  output.frames.clear();

  query_error = S_OK;
  next_present = E_FAIL;
  video = config.open(hwnd, pq.media());
  output = video->decode_frame(0, true, QByteArray::fromHex(pq.idr));
  require(output.status == Status::ok && output.frames.size() == 1);
  require(video->stage_frame(output.frames.front()));
  require(!video->refresh(false, gate) && video->failed() && !video->device_lost());
  complete = true;
  video.reset();
  output.frames.clear();

  reported_device = DXGI_ERROR_DEVICE_RESET;
  video = config.open(hwnd, pq.media());
  output = video->decode_frame(0, true, QByteArray::fromHex(pq.idr));
  require(output.status == Status::fatal && output.frames.empty());
  require(video->failed() && video->device_lost());
}

void composition_layout() {
  // Real hidden HWND, swap chain, DComp surface, tree and commits. Inject the
  // Present result so this test never depends on visibility or desktop capture.
  HiddenWindow window;
  MoonlightVideoTest config;
  config.software_device_only = true;
  unsigned draws{}, presents{};
  HRESULT result = S_OK;
  config.drawn = [&] { ++draws; };
  config.present = [&] { ++presents; return result; };
  auto video = config.open(window.hwnd, sdr.media());
  const auto decoded = video->decode_frame(0, true, QByteArray::fromHex(sdr.idr));
  require(decoded.frames.size() == 1);
  const auto& frame = decoded.frames.front();
  std::mutex mutex;
  const PresentationGate gate{mutex, [] { return true; }};
  const QSize viewport(128, 96);
  const auto fit = CastViewLayout::fit(sdr.size, viewport);
  const auto zoom = CastViewLayout::resolve(sdr.size, viewport, 1.25, false, 1., {12, -8}, 5, 9);
  CastViewLayout applied = fit;
  require(video->stage_frame(frame) && video->compose(zoom, gate, applied) && !applied.valid());
  require(!config.applied(*video).valid() && !draws && !presents);
  require(video->refresh(false, gate) && video->presented() == 1 && !config.applied(*video).valid());
  const auto mismatch = CastViewLayout::fit(sdr.size, {130, 96});
  require(video->compose(mismatch, gate, applied) && !applied.valid());
  require(video->compose(CastViewLayout::fit({512, 320}, viewport), gate, applied) && !applied.valid());
  require(video->compose(CastViewLayout::fit(sdr.size, {129, 95}), gate, applied) && applied == fit);
  require(applied.target == QRectF(0, 8, 128, 80));
  require(video->compose(zoom, gate, applied) && applied == zoom && zoom.target.left() < 0.);
  require(video->compose(zoom, gate, applied) && applied == config.applied(*video));
  require(draws == 1 && presents == 1 && video->last_present_status() == Present::submitted);
  require(video->refresh(false, gate) && config.applied(*video) == zoom && presents == 1);

  // A changed layout neither submits the staged frame nor consumes its retry.
  require(video->stage_frame(frame) && video->compose({}, gate, applied) && applied == fit);
  result = DXGI_ERROR_WAS_STILL_DRAWING;
  require(video->refresh(false, gate) && video->compose(zoom, gate, applied) && applied == zoom);
  require(video->last_present_status() == Present::busy && draws == 2 && presents == 2);
  result = DXGI_STATUS_OCCLUDED;
  require(video->refresh(false, gate) && video->compose(fit, gate, applied) && applied == fit);
  require(video->last_present_status() == Present::occluded && draws == 3 && presents == 3);
  result = S_OK;
  require(video->refresh(false, gate) && video->presented() == 2 && draws == 4 && presents == 4);

  // Lose the ticket after preparing the transform, at final commit admission.
  unsigned checks{};
  const PresentationGate revoked{mutex, [&] { return ++checks == 1; }};
  require(video->compose(zoom, revoked, applied) && checks == 2 && !applied.valid());
  require(!config.applied(*video).valid() && video->compose(fit, gate, applied) && !applied.valid());
  require(video->conceal() && video->conceal() && video->refresh(false, gate) && presents == 4);
  require(video->stage_frame(frame) && video->refresh(false) && config.applied(*video) == fit);
  require(SetWindowPos(window.hwnd, nullptr, 0, 0, 160, 100,
                       SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE) != FALSE);
  require(video->refresh(false) && config.applied(*video) == CastViewLayout::fit(sdr.size, {160, 100}));
  require(draws == 5 && presents == 5 && video->presented() == 3);
  // A decoder-side failure must not short-circuit isolation before join.
  video->reset_decode();
  config.device_status = [] { return DXGI_ERROR_DEVICE_RESET; };
  require(video->decode_frame(33333, true, QByteArray::fromHex(sdr.idr)).status == Status::fatal);
  require(video->failed() && video->device_lost() && config.applied(*video).valid());
  require(video->conceal() && !config.applied(*video).valid() && video->device_lost());
  require(!video->compose({}, gate, applied) && !applied.valid() && video->failed());
  std::puts("Hidden DComp: first bind, zoom, deferred size, busy, occlusion, lost admission and idle fit");
}

void native_device_matrix() {
  WindowsD3DDevice gpu;
  com_ptr<IDXGIAdapter> adapter;
  check_hresult(gpu.device.as<IDXGIDevice>()->GetAdapter(adapter.put()));
  DXGI_ADAPTER_DESC adapter_id{};
  check_hresult(adapter->GetDesc(&adapter_id));
  std::printf("Windows D3D11 test adapter vendor=0x%04X device=0x%04X\n",
              adapter_id.VendorId, adapter_id.DeviceId);
  for (const auto* fixture : {&sdr, &pq, &cropped_center}) native_decode(gpu, *fixture, false);
  std::puts("Software HEVC: SDR 1/13/1 Center and cropped Center, PQ 9/16/9 Center, original YUV verified");

  std::unique_ptr<WindowsD3DDevice> hardware;
  try {
    hardware = std::make_unique<WindowsD3DDevice>(D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                                  D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
  } catch (const winrt::hresult_error&) {
    std::puts("D3D11 video device unavailable on this adapter; hardware subcases not exercised");
  }
  const auto supports = [&](const Example& example) {
    return hardware && supports_hevc(*hardware, Format(example.media()));
  };
  for (const auto* fixture : {&sdr, &pq}) {
    if (supports(*fixture)) native_decode(*hardware, *fixture, true);
    else std::printf("D3D11VA %s %dx%d unavailable\n", fixture->pq ? "Main10" : "Main",
                     fixture->size.width(), fixture->size.height());
  }
  if (supports(sdr)) std::puts("D3D11VA Main SDR 1/13/1 native slice and copied YUV verified");
  if (supports(pq)) {
    std::puts("D3D11VA Main10 PQ 9/16/9 native slice and copied YUV verified");
    native_spatial_draw(*hardware);
  }
  HiddenWindow window;
  chroma_contract(window.hwnd);
  validate_and_fallback(window.hwnd, supports(sdr));
  decode_failures(window.hwnd, supports(sdr));
  refresh_device_loss(window.hwnd);
  gpu_flights(window.hwnd, supports(pq));
  composition_layout();
}

// Optional replay of the task-owned synthetic fixture generated by fixture.py.
// The standard unit test never requires a file outside its sources.
void replay_fixture(const char* path, bool hdr) {
  QFile input(QString::fromLocal8Bit(path));
  require(input.open(QIODevice::ReadOnly));
  HiddenWindow window;
  auto media = (hdr ? pq : sdr).media();
  media.size = QSize(3840, 2160);
  MoonlightVideoTest probe;
  auto video = probe.open(window.hwnd, media);
  require(video->moonlight());
  using Clock = std::chrono::steady_clock;
  auto start = Clock::now();
  unsigned received{}, decoded{}, hardware{}, busy{}, occluded{};
  while (!input.atEnd()) {
    const auto header = input.read(12);
    require(header.size() == 12);
    const auto bytes = qFromLittleEndian<quint32>(header.constData());
    const auto ticks = qFromLittleEndian<quint32>(header.constData() + 4);
    const auto key = qFromLittleEndian<quint32>(header.constData() + 8);
    require(bytes && bytes <= 32 * 1024 * 1024 && key <= 1);
    const auto unit = input.read(bytes);
    require(unit.size() == bytes);
    const qint64 pts = (qint64(ticks) * 1000 + 45) / 90;
    if (!received) require(!pts && key);
    ++received;
    auto output = video->decode_frame(pts, key != 0, unit);
    require(output.status == Status::ok);
    for (const auto& picture : output.frames) {
      ++decoded;
      hardware += picture->hardware;
      if (decoded == 1) start = Clock::now();
      std::this_thread::sleep_until(start + std::chrono::microseconds(picture->pts_us));
      require(video->stage_frame(picture) && video->refresh(false));
      busy += video->last_present_status() == Present::busy;
      occluded += video->last_present_status() == Present::occluded;
    }
  }
  video->discard_staged();
  const auto deadline = Clock::now() + std::chrono::milliseconds(gpu_completion_timeout_ms);
  while (probe.pending(*video) && Clock::now() < deadline) {
    require(video->refresh(false));
    Sleep(1);
  }
  std::printf("4K %s received=%u decoded=%u hardware=%u PresentOK=%llu busy=%u occluded=%u GPU pending=%zu\n",
              hdr ? "PQ" : "SDR", received, decoded, hardware,
              static_cast<unsigned long long>(video->presented()), busy, occluded, probe.pending(*video));
  require(received && received == decoded && !probe.pending(*video));
}

}  // namespace

int main(int argc, char** argv) {
  try {
    WindowsD3DDevice ready;
  } catch (const winrt::hresult_error&) {
    std::puts("D3D11 adapter unavailable");
    return 77;
  }
  try {
    if (argc == 1) native_device_matrix();
    else if (argc == 2 && std::string_view(argv[1]) == "--composition-layout") composition_layout();
    else {
      require(argc == 4 && std::string_view(argv[1]) == "--offline-fixture");
      const std::string_view format(argv[3]);
      require(format == "pq" || format == "sdr");
      replay_fixture(argv[2], format == "pq");
    }
    return 0;
  } catch (const HardwareDecodeUnavailable&) {
    std::puts("Advertised D3D11VA decoder could not return a native sampleable surface");
  } catch (const BadDecodedPicture&) {
    std::puts("Decoder rejected a reference synthetic picture");
  } catch (const FfmpegFailure& error) {
    std::printf("Windows cast %s failed: FFmpeg %d\n", error.operation, error.status);
  } catch (const winrt::hresult_error& error) {
    std::printf("Windows cast video test failed: 0x%08lX\n", static_cast<unsigned long>(error.code().value));
  } catch (const std::exception& error) {
    std::puts(error.what());
  }
  return 1;
}

#include "platform/windows/windows_cast_video.hpp"
#include "platform/windows/windows_cast_video_layout.hpp"
#include "platform/windows/windows_cast_video_pixels.hpp"
#ifdef HDRSHOT_CAST_MOONLIGHT
#include "platform/windows/windows_cast_moonlight_playout.hpp"
#include "platform/windows/windows_cast_video_moonlight.hpp"
#include "platform/windows/windows_cast_video_test.hpp"
#include <QDebug>
#include <future>
#endif

#include <array>
#include <atomic>
#include <charconv>
#include <string>

namespace hdrshot::windows_cast {

using namespace video_detail;

namespace {

bool new_path(const CastMedia& media) {
#ifdef HDRSHOT_CAST_MOONLIGHT
  return supports_moonlight_playout(media);
#else
  (void)media;
  return false;
#endif
}

struct VideoApartment {
  explicit VideoApartment(bool initialize) : owns(initialize) {
    if (owns) check_hresult(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
  }
  ~VideoApartment() { if (owns) CoUninitialize(); }
  const bool owns;
};

#ifdef HDRSHOT_CAST_MOONLIGHT
std::future<Pixels::ShaderCode> start_cast_shader_compile(bool enabled) {
  if (!enabled) return {};
  try {
    return std::async(std::launch::async, Pixels::compile_shaders);
  } catch (...) {
    // The render worker can still compile synchronously if the task cannot start.
    return {};
  }
}

bool is_device_loss(HRESULT status) {
  return status == DXGI_ERROR_DEVICE_REMOVED || status == DXGI_ERROR_DEVICE_RESET ||
         status == DXGI_ERROR_DEVICE_HUNG || status == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

WindowsD3DDevice new_video_device(const Format& format, bool& hardware,
                                   const MoonlightVideoTest* test) {
  if (!test || !test->software_device_only) {
    try {
      WindowsD3DDevice video(D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
      if (supports_hevc(video, format) && video.context.try_as<ID3D11Multithread>()) {
        hardware = true;
        return video;
      }
    } catch (const winrt::hresult_error&) {
      // A working BGRA renderer can still consume software-decoded YUV.
    }
  }
  return WindowsD3DDevice{};
}
#endif

}  // namespace

#ifdef HDRSHOT_CAST_MOONLIGHT
struct Video::Frame::Payload {
  std::shared_ptr<const int> identity;
  DecodedPicture picture;
};
#endif

struct Video::Impl {
  enum class Failure { none, ordinary, device_lost };
  HWND surface;
  Format format;
  const bool use_moonlight;
  VideoApartment apartment;
  std::unique_ptr<Decoder> decoder;
#ifdef HDRSHOT_CAST_MOONLIGHT
  const MoonlightVideoTest* test;
  bool hardware{};
  bool reported_bad_decode{};
  // Start before device creation. If construction fails before get(), the
  // future joins this device-independent work on the render worker.
  std::future<Pixels::ShaderCode> shader_compile;
#endif
  WindowsD3DDevice gpu;
  Pixels pixels;
  com_ptr<IDXGISwapChain3> chain;
  com_ptr<ID3D11RenderTargetView> target;
  VideoLayout layout;
  std::shared_ptr<const WindowsDisplayTransform> transform;
  HMONITOR monitor{};
  ULONGLONG next_query{};
  std::string profile;
  std::uint32_t white{};
  std::uint64_t shown{};
  qint64 decoded{-1};
  bool has_picture{}, mapping{}, dirty{};
  std::atomic<Failure> failure{Failure::none};
  PresentStatus last_present{PresentStatus::idle};
#ifdef HDRSHOT_CAST_MOONLIGHT
  struct GpuFlight {
    com_ptr<ID3D11Query> query;
    FramePtr input;
    ULONGLONG submitted_at{};
  };
  com_ptr<ID3D11Multithread> context_lock;
  std::unique_ptr<MoonlightDecoder> moon_decoder;
  std::shared_ptr<const int> identity;
  FramePtr staged;
  std::shared_ptr<PlanarCopy> sampled;
  std::array<GpuFlight, max_gpu_frames> flights;
  size_t first_flight{}, flight_count{};
#endif

  Impl(HWND hwnd, const CastMedia& media, const MoonlightVideoTest* test_hooks)
      : surface(hwnd), format(media), use_moonlight(new_path(media)), apartment(use_moonlight),
        decoder(use_moonlight ? nullptr : std::make_unique<Decoder>(format)),
#ifdef HDRSHOT_CAST_MOONLIGHT
        test(test_hooks),
        shader_compile(start_cast_shader_compile(use_moonlight)),
        gpu(use_moonlight ? new_video_device(format, hardware, test) : WindowsD3DDevice{}),
        pixels(gpu, format, shader_compile.valid() ? shader_compile.get() : Pixels::compile_shaders()) {
#else
        pixels(gpu, format) {
#endif
#ifndef HDRSHOT_CAST_MOONLIGHT
    (void)test_hooks;
#else
    if (use_moonlight) {
      identity = std::make_shared<const int>(0);
      if (hardware) {
        context_lock = gpu.context.as<ID3D11Multithread>();
        context_lock->SetMultithreadProtected(TRUE);
      }
      const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
      for (auto& flight : flights)
        check_hresult(gpu.device->CreateQuery(&query, flight.query.put()));
    }
#endif
    require(surface && IsWindow(surface));
    com_ptr<IDXGIAdapter> adapter;
    auto device = gpu.device.as<IDXGIDevice>();
    check_hresult(device->GetAdapter(adapter.put()));
    com_ptr<IDXGIFactory2> factory;
    check_hresult(adapter->GetParent(IID_PPV_ARGS(factory.put())));
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = format.width;
    desc.Height = format.height;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    com_ptr<IDXGISwapChain1> base;
    check_hresult(factory->CreateSwapChainForComposition(gpu.device.get(), &desc, nullptr, base.put()));
    chain = base.as<IDXGISwapChain3>();
    check_hresult(chain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
    com_ptr<ID3D11Texture2D> buffer;
    check_hresult(chain->GetBuffer(0, IID_PPV_ARGS(buffer.put())));
    check_hresult(gpu.device->CreateRenderTargetView(buffer.get(), nullptr, target.put()));
    layout.open(surface, media.size, device.get(), chain.get());
    update(false);
  }

  ~Impl() {
#ifdef HDRSHOT_CAST_MOONLIGHT
    if (use_moonlight) {
      // The player joins the decode worker first. A timed-out surface is
      // released only after its decoder is dead and the context is retired.
      moon_decoder.reset();
      staged.reset();
      drain_gpu();
    }
#endif
    // Never WaitForCommitCompletion or send synchronous messages to the GUI
    // thread. It may be joining this worker while tearing down the child.
    layout.detach();
    gpu.context->ClearState();
  }

  void discard() {
    has_picture = false;
#ifdef HDRSHOT_CAST_MOONLIGHT
    staged.reset();
    sampled.reset();
#endif
  }

  [[nodiscard]] bool failed() const { return failure.load() != Failure::none; }

  bool record_failure(Failure reason) {
    auto expected = Failure::none;
    return failure.compare_exchange_strong(expected, reason);
  }

#ifdef HDRSHOT_CAST_MOONLIGHT
  [[nodiscard]] HRESULT device_status() const {
    const auto actual = gpu.device->GetDeviceRemovedReason();
    if (FAILED(actual)) return actual;
    return test && test->device_status ? test->device_status() : actual;
  }

  void record_hresult(const char* operation, HRESULT status) {
    const auto device = device_status();
    const bool lost = is_device_loss(status) ||
        (status != HRESULT_FROM_WIN32(ERROR_TIMEOUT) && is_device_loss(device));
    if (record_failure(lost ? Failure::device_lost : Failure::ordinary)) {
      qWarning("Windows cast %s failed (0x%08lX, device 0x%08lX)", operation,
               static_cast<unsigned long>(status), static_cast<unsigned long>(device));
    }
  }

  [[nodiscard]] ULONGLONG clock_ms() const {
    return test && test->now ? test->now() : GetTickCount64();
  }

  void poll_gpu() {
    check_hresult(device_status());
    while (flight_count) {
      auto& flight = flights[first_flight];
      BOOL ready{};
      HRESULT status{};
      {
        const ContextGuard guard(context_lock.get());
        status = test && test->completion ? test->completion() : S_OK;
        if (status == S_OK)
          status = gpu.context->GetData(flight.query.get(), &ready, sizeof(ready),
                                        D3D11_ASYNC_GETDATA_DONOTFLUSH);
      }
      check_hresult(status);
      if (!ready) {
        if (clock_ms() - flight.submitted_at >= gpu_completion_timeout_ms)
          check_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        return;
      }
      if (flight.input && test && test->gpu_completed) test->gpu_completed(flight.input->pts_us);
      flight.input.reset();
      first_flight = (first_flight + 1) % flights.size();
      --flight_count;
    }
  }

  void flush_gpu() {
    const ContextGuard guard(context_lock.get());
    gpu.context->Flush();
  }

  void drain_gpu() noexcept {
    if (!flight_count) return;
    flush_gpu();
    const auto start = GetTickCount64();
    try {
      while (flight_count && GetTickCount64() - start < gpu_completion_timeout_ms) {
        poll_gpu();
        if (flight_count) Sleep(1);
      }
    } catch (const winrt::hresult_error&) {
      // The context is about to be cleared and nobody can reuse its decode pool.
    }
  }

  [[nodiscard]] DecodeResult decode(qint64 pts, bool key, const QByteArray& bytes) {
    if (failed()) return {DecodeStatus::fatal, {}};
    std::optional<bool> chroma;
    try {
      require(pts >= 0);
      chroma = validate_access_unit({reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                                     static_cast<size_t>(bytes.size())}, format, !moon_decoder, key);
      // The Sunshine-compatible profile signals Center explicitly. The
      // shared parser also returns false for valid legacy Left or absent VUI
      // chroma location, both of which this negotiated path must reject.
      require(!chroma || *chroma);
    } catch (const std::runtime_error&) {
      moon_decoder.reset();
      return {DecodeStatus::need_key, {}};
    }

    const auto receive = [&]() {
      if (!moon_decoder) {
        check_hresult(device_status());
        if (hardware && test && test->reject_hardware_start)
          throw HardwareDecodeUnavailable{"test D3D11VA start", AVERROR(ENOTSUP)};
        moon_decoder = std::make_unique<MoonlightDecoder>(format, gpu, context_lock.get(), hardware, test);
      }
      DecodeResult result;
      for (auto& picture : moon_decoder->push(pts, key, bytes, chroma)) {
        auto output = std::make_shared<Frame>();
        output->pts_us = picture.pts;
        output->coded_width = picture.coded_width;
        output->coded_height = picture.coded_height;
        output->centered = picture.centered;
        output->hardware = bool(picture.hardware);
        output->payload = std::make_shared<Frame::Payload>(
            Frame::Payload{identity, std::move(picture)});
        result.frames.push_back(std::move(output));
      }
      if (failed()) return DecodeResult{DecodeStatus::fatal, {}};
      return result;
    };

    try {
      try {
        return receive();
      } catch (const HardwareDecodeUnavailable& error) {
        check_hresult(device_status());
        if (failed()) return {DecodeStatus::fatal, {}};
        qInfo("Windows cast switches D3D11VA to software HEVC (%s, code %d)",
              error.operation, error.status);
        hardware = false;
        moon_decoder.reset();
        if (key) return receive();
        return {DecodeStatus::need_key, {}};
      }
    } catch (const BadDecodedPicture& error) {
      const auto device = device_status();
      if (is_device_loss(device)) {
        record_hresult("HEVC decode", device);
        return {DecodeStatus::fatal, {}};
      }
      if (error.status && !reported_bad_decode) {
        qWarning("Windows cast rejects a damaged HEVC picture (FFmpeg %d)", error.status);
        reported_bad_decode = true;
      }
      moon_decoder.reset();
      return {DecodeStatus::need_key, {}};
    } catch (const FfmpegFailure& error) {
      const auto device = device_status();
      const auto reason = is_device_loss(device) ? Failure::device_lost : Failure::ordinary;
      if (record_failure(reason)) qWarning("Windows cast %s failed (FFmpeg %d, device 0x%08lX)",
          error.operation, error.status, static_cast<unsigned long>(device));
    } catch (const winrt::hresult_error& error) {
      record_hresult("HEVC decode", error.code().value);
    } catch (const std::exception& error) {
      if (record_failure(Failure::ordinary)) qWarning("Windows cast HEVC setup failed (%s)", error.what());
    }
    return {DecodeStatus::fatal, {}};
  }

  void upload_moonlight(const Frame::Payload& frame) {
    const auto& picture = frame.picture;
    sampled = picture.sampled;
    if (!picture.hardware) {
      pixels.upload({picture.software.data(), format.width * (format.ten ? 2u : 1u),
                     format.height, picture.centered, picture.pts});
      return;
    }
    sampled->copy_from(gpu.context.get(), *picture.hardware);
    pixels.chroma_centered(picture.centered);
  }

  bool stage_moonlight(const FramePtr& frame) {
    if (failed() || !use_moonlight || !frame || !frame->payload ||
        frame->payload->identity != identity) return false;
    decoded = frame->pts_us;
    staged = frame;
    has_picture = dirty = true;
    return true;
  }

  void present_moonlight(const PresentationGate* gate) {
    if (gate && !gate->valid()) {
      discard();
      last_present = PresentStatus::rejected;
      return;
    }
    if (flight_count == flights.size()) {
      last_present = PresentStatus::busy;
      return;
    }
    {
      const ContextGuard guard(context_lock.get());
      if (failed()) return;
      if (gate && !gate->valid()) {
        discard();
        last_present = PresentStatus::rejected;
        return;
      }
      auto& flight = flights[(first_flight + flight_count) % flights.size()];
      flight.submitted_at = clock_ms();
      flight.input = std::exchange(staged, {});
      const auto end = [&] {
        gpu.context->End(flight.query.get());
        ++flight_count;
      };
      try {
        if (flight.input) upload_moonlight(*flight.input->payload);
        pixels.draw(*transform, mapping, target.get(),
                    sampled ? sampled->y.get() : nullptr, sampled ? sampled->uv.get() : nullptr);
      } catch (...) {
        // The draw can report device removal after recording the copy.
        end();
        gpu.context->Flush();
        throw;
      }
      end();
    }
    if (test && test->drawn) test->drawn();

    if (failed()) {
      flush_gpu();
      return;
    }
    const auto submit = [&] {
      return test && test->present ? test->present() : chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
    };
    HRESULT status{};
    if (gate) {
      PresentationGate::Admission admission(gate->mutex);
      if (failed()) {
        admission.unlock();
        flush_gpu();
        return;
      }
      if (!gate->current()) {
        admission.unlock();
        discard();
        flush_gpu();
        last_present = PresentStatus::rejected;
        return;
      }
      admission.unlock();
      status = submit();
    } else {
      status = submit();
    }
    if (status != S_OK || (test && test->present)) flush_gpu();
    if (status == DXGI_ERROR_WAS_STILL_DRAWING || status == DXGI_STATUS_OCCLUDED) {
      last_present = status == DXGI_ERROR_WAS_STILL_DRAWING ? PresentStatus::busy : PresentStatus::occluded;
      return;
    }
    check_hresult(status);
    if (status == S_OK) submitted();
  }
#endif

  bool can_map() const {
    return format.pq && transform && transform->effective_mode() != 2;
  }

  void update(bool requested) {
    require(IsWindow(surface));
    const auto viewer = display_window(surface);
    require(viewer != nullptr);
    const auto next = MonitorFromWindow(viewer, MONITOR_DEFAULTTONEAREST);
    require(next != nullptr);
    const auto now = GetTickCount64();
#ifdef HDRSHOT_CAST_MOONLIGHT
    const bool test_display_update = use_moonlight && test && test->display_transform;
#else
    constexpr bool test_display_update = false;
#endif
    if (monitor != next || now >= next_query || test_display_update) {
      auto state = windows_query_display_state(reinterpret_cast<std::uintptr_t>(next));
      require(bool(state));
      const auto& display = state.value();
      const auto hash = display.icc_profile ? display.icc_profile->sha256 : std::string{};
      if (test_display_update || !transform || monitor != next || hash != profile || white != display.sdr_white_level ||
          transform->effective_mode() != display.advanced_color_mode) {
        auto result = WindowsDisplayTransform::create(gpu.device.get(), display);
#ifdef HDRSHOT_CAST_MOONLIGHT
        if (test_display_update) require(test->display_transform());
        if (use_moonlight && !result) {
          const auto& context = result.error().safe_context;
          const auto code = context.find("hresult");
          if (code != context.end()) {
            const auto& value = code->second;
            const auto* end = value.data() + value.size();
            std::uint32_t hresult{};
            const auto parsed = std::from_chars(value.data(), end, hresult);
            if (parsed.ec == std::errc{} && parsed.ptr == end)
              check_hresult(static_cast<HRESULT>(hresult));
          }
        }
#endif
        require(bool(result));
        transform = std::move(result.value());
        monitor = next;
        profile = hash;
        white = display.sdr_white_level;
        dirty = true;
      }
      next_query = now + 1000;
    }
    const auto effective = apply_mapping(can_map(), requested);
    if (mapping != effective) {
      mapping = effective;
      dirty = true;
    }
  }

  void submitted() {
    ++shown;
    dirty = false;
    last_present = PresentStatus::submitted;
    layout.submitted();
  }

  void present(const PresentationGate* gate = nullptr) {
    if (!dirty || !has_picture || layout.client_size().isEmpty()) return;
#ifdef HDRSHOT_CAST_MOONLIGHT
    if (use_moonlight) {
      present_moonlight(gate);
      return;
    }
#endif
    HRESULT hr{};
    auto draw = [&] { pixels.draw(*transform, mapping, target.get()); };
    auto submit = [&] { hr = chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT); };
    if (!gate) {
      draw();
      submit();
    } else if (!gate->draw_and_present(draw, [&](PresentationGate::Admission admission) {
                 admission.unlock();
                 submit();
               })) {
      discard();
      last_present = PresentStatus::rejected;
      return;
    }
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) {
      last_present = hr == DXGI_ERROR_WAS_STILL_DRAWING ? PresentStatus::busy : PresentStatus::occluded;
      return;
    }
    check_hresult(hr);
    if (hr == S_OK) submitted();
  }

  void receive(const Picture& frame, bool immediate = true) {
    decoded = frame.pts_us;
    pixels.upload(frame);
    has_picture = true;
    dirty = true;
    if (immediate) present();
  }

  template<class Action>
  bool render_checked(Action action, bool isolating = false) {
    // A failed decoder still owns this output until join. Its first error
    // stays recorded, but the render worker must still cover the old visual.
    if (!isolating && failed()) return false;
    try {
      action();
      if (isolating || !failed()) return true;
#ifdef HDRSHOT_CAST_MOONLIGHT
    } catch (const winrt::hresult_error& error) {
      if (failed()) return false;
      if (use_moonlight) record_hresult("renderer", error.code().value);
      else record_failure(Failure::ordinary);
#endif
    } catch (...) {
      if (failed()) return false;
#ifdef HDRSHOT_CAST_MOONLIGHT
      // Display transform creation can return a typed Result rather than
      // throwing the DXGI error. Verify the device before closing this path.
      const auto device = use_moonlight ? device_status() : S_OK;
      if (is_device_loss(device)) record_hresult("renderer refresh", device);
      else
#endif
        record_failure(Failure::ordinary);
    }
    last_present = PresentStatus::failed;
    return false;
  }

  template<class Action>
  bool process(bool requested, Action action, const PresentationGate* gate = nullptr) {
    return render_checked([&] {
      last_present = PresentStatus::idle;
#ifdef HDRSHOT_CAST_MOONLIGHT
      if (use_moonlight) poll_gpu();
#endif
      update(requested);
      action();
      present(gate);
      // Direct Video users have no Player to bind their first picture or
      // re-fit a paused picture after a resize. Guarded paths bind separately.
      if (!gate) (void)layout.compose({}, nullptr);
    });
  }
};

Video::Video(HWND surface, const CastMedia& media) : Video(surface, media, nullptr) {}
Video::Video(HWND surface, const CastMedia& media, const MoonlightVideoTest* test)
    : impl_(std::make_unique<Impl>(surface, media, test)) {}
Video::~Video() = default;
bool Video::moonlight() const { return impl_->use_moonlight; }
bool Video::failed() const { return impl_->failed(); }
bool Video::device_lost() const { return impl_->failure.load() == Impl::Failure::device_lost; }
Video::PresentStatus Video::last_present_status() const { return impl_->last_present; }
Video::DecodeResult Video::decode_frame(qint64 pts_us, bool key, const QByteArray& annex_b) {
#ifdef HDRSHOT_CAST_MOONLIGHT
  if (impl_->use_moonlight) return impl_->decode(pts_us, key, annex_b);
#else
  (void)pts_us;
  (void)key;
  (void)annex_b;
#endif
  return {DecodeStatus::fatal, {}};
}
void Video::reset_decode() {
#ifdef HDRSHOT_CAST_MOONLIGHT
  impl_->moon_decoder.reset();
#endif
}
bool Video::stage_frame(const FramePtr& frame) {
#ifdef HDRSHOT_CAST_MOONLIGHT
  return impl_->stage_moonlight(frame);
#else
  (void)frame;
  return false;
#endif
}
void Video::discard_staged() { impl_->discard(); }
bool Video::stage(qint64 pts_us, bool key, const QByteArray& annex_b) {
  if (impl_->failed() || !impl_->decoder) return false;
  try {
    impl_->decoder->push(pts_us, key, annex_b, [this](const Picture& p) { impl_->receive(p, false); });
    return true;
  } catch (...) {
    impl_->record_failure(Impl::Failure::ordinary);
    return false;
  }
}
bool Video::push(qint64 pts_us, bool key, const QByteArray& annex_b, bool mapping) {
  if (!impl_->decoder) return false;
  return impl_->process(mapping, [&] {
    impl_->decoder->push(pts_us, key, annex_b, [this](const Picture& p) { impl_->receive(p); });
  });
}
bool Video::refresh(bool mapping) { return impl_->process(mapping, [] {}); }
bool Video::refresh(bool mapping, const PresentationGate& gate) {
  return impl_->process(mapping, [] {}, &gate);
}
bool Video::compose(const CastViewLayout& requested, const PresentationGate& gate,
                    CastViewLayout& applied) {
  CastViewLayout next;
  const bool ok = impl_->render_checked([&] { next = impl_->layout.compose(requested, &gate); });
  applied = ok ? next : CastViewLayout{};
  return ok;
}
bool Video::conceal() {
  impl_->discard();
  return impl_->render_checked([&] { impl_->layout.conceal(); }, true);
}
bool Video::can_map() const { return impl_->can_map(); }
std::uint64_t Video::presented() const { return impl_->shown; }
qint64 Video::decoded_pts() const { return impl_->decoded; }
bool Video::drain(bool mapping) {
  if (!impl_->decoder) return false;
  return impl_->process(mapping, [&] {
    impl_->decoder->drain([this](const Picture& p) { impl_->receive(p); });
  });
}

#ifdef HDRSHOT_CAST_MOONLIGHT
size_t MoonlightVideoTest::pending(const Video& video) const { return video.impl_->flight_count; }
CastViewLayout MoonlightVideoTest::applied(const Video& video) const { return video.impl_->layout.applied(); }
#endif

}  // namespace hdrshot::windows_cast

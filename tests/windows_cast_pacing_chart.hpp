#pragma once

#include "platform/windows/windows_cast_video_decoder.hpp"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <array>
#include <cmath>

namespace hdrshot::pacing {

// The matrix in macos_cast_pacing.mm starts in limited-range YUV. Start
// here in linear FP16 to exercise the production Windows color conversion.
// Use neutral grays whose expected video codes are the same on both paths.
class Chart {
  struct Constants {
    unsigned width, tick, padding[2];
    float background, ink, motion, zero;
    float one, unused[3];
  } values_{};
  winrt::com_ptr<ID3D11Texture2D> texture_;
  winrt::com_ptr<ID3D11UnorderedAccessView> view_;
  winrt::com_ptr<ID3D11ComputeShader> paint_;
  winrt::com_ptr<ID3D11Buffer> constants_;

  static constexpr char source[] = R"hlsl(
RWTexture2D<float4> result : register(u0);
cbuffer Settings : register(b0) {
  uint width, tick;
  uint2 pad;
  float background, ink, motion, zero, one;
};
static const uint segments[10] = {63, 6, 91, 79, 102, 109, 125, 7, 127, 111};
float level(uint x, uint y) {
  if (y < 32 && x < 384)
    return ((tick >> (x / 32)) & 1) ? one : zero;
  if (y < 32 || tick < 120) return background;
  if (tick >= 240) {
    uint start = ((tick / 2) * 83 + (y / 128) * 42) % (width - 96);
    return x >= start && x < start + 96 ? motion : background;
  }
  if (x < 32) return background;
  uint origin = 32 + ((x - 32) / 384) * 384;
  uint offset = x - origin;
  if (origin + 160 >= width || offset >= 160) return background;
  uint u = offset % 16;
  uint scroll = y + (tick / 2) * 2;
  uint v = scroll % 30;
  if (u >= 10 || v >= 18) return background;
  uint mask = segments[(scroll / 30 + origin / 32 + (offset / 16) * 3) % 10];
  uint stroke = 0;
  if (v < 2 || (v >= 8 && v < 10) || v >= 16) stroke = v < 2 ? 1 : v < 10 ? 64 : 8;
  else if (u < 2) stroke = v < 8 ? 32 : 16;
  else if (u >= 8) stroke = v < 8 ? 2 : 4;
  return (mask & stroke) ? ink : background;
}
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
  float c = level(id.x, id.y);
  result[id.xy] = float4(c, c, c, 1);
}
)hlsl";

 public:
  Chart(ID3D11Device* device, unsigned width, unsigned height, bool pq) {
    // Match the synthetic HDR display with 203-nit SDR white in encode().
    const auto gray = [pq](double code) {
      const double v = (code - 16.) / 219.;
      if (!pq) return float(203. / 80. * std::pow((v + .055) / 1.055, 2.4));
      const double p = std::pow(v, 32. / 2523.);
      return float(10000. / 80. * std::pow((p - 3424. / 4096.) / (2413. / 128. - 2392. / 128. * p),
                                             16384. / 2610.));
    };
    values_ = {width, 0, {}, gray(183), gray(40), gray(48), gray(32), gray(208), {}};
    winrt::com_ptr<ID3DBlob> code, errors;
    const auto status = D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0",
                                   0, 0, code.put(), errors.put());
    if (FAILED(status) && errors)
      throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
    winrt::check_hresult(status);
    winrt::check_hresult(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                                     nullptr, paint_.put()));
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(Constants);
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    winrt::check_hresult(device->CreateBuffer(&buffer, nullptr, constants_.put()));
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, texture_.put()));
    winrt::check_hresult(device->CreateUnorderedAccessView(texture_.get(), nullptr, view_.put()));
  }

  ID3D11Texture2D* draw(ID3D11DeviceContext* context, unsigned tick, unsigned height) {
    values_.tick = tick;
    context->UpdateSubresource(constants_.get(), 0, nullptr, &values_, 0, 0);
    auto buffer = constants_.get();
    auto view = view_.get();
    context->CSSetShader(paint_.get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &buffer);
    context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
    context->Dispatch(values_.width / 8, height / 8, 1);
    view = nullptr;
    context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
    return texture_.get();
  }
};

// Decoder callbacks borrow one locked picture. Read only visible luma
// samples, using the high byte of P010 for the common 8-bit thresholds.
struct Readback {
  const windows_cast::video_detail::Picture& picture;
  bool ten;
  int y(int x, int row) const {
    return picture.data[row * picture.pitch + (ten ? 2 * x + 1 : x)];
  }
  int marker() const {
    int value{};
    for (int bit = 0; bit < 12; ++bit)
      if (y(16 + bit * 32, 16) > 120) value |= 1 << bit;
    return value;
  }
  template<class Observe>
  void digits(int width, int height, int tick, int& wrong_digits, int& wrong_strokes, Observe observe) const {
    // Same central group, bit order, seven single-pixel probes and strict
    // Y < 112 test as missed_digits() in macos_cast_pacing.mm. Each mask
    // mismatch counts once per digit, even if several probes disagree.
    constexpr int masks[] = {63, 6, 91, 79, 102, 109, 125, 7, 127, 111};
    constexpr int dx[] = {5, 9, 9, 5, 1, 1, 5}, dy[] = {1, 5, 12, 16, 12, 5, 8};
    const int line = (height / 2 + tick + 29) / 30;
    const int top = line * 30 - tick;
    const int left = 32 + 384 * ((width / 2 - 32) / 384);
    for (int d = 0; d < 10; ++d) {
      const int digit = (line + left / 32 + d * 3) % 10;
      const int mask = masks[digit];
      int missed{}, actual{};
      std::array<int, 7> samples{};
      for (int bit = 0; bit < 7; ++bit) {
        samples[bit] = y(left + 16 * d + dx[bit], top + dy[bit]);
        const bool dark = samples[bit] < 112;
        if (dark) actual |= 1 << bit;
        missed += dark != bool(mask & (1 << bit));
      }
      wrong_digits += missed != 0;
      wrong_strokes += missed;
      observe(d, digit, mask, actual, left + 16 * d, top, samples);
    }
  }
};
}  // namespace hdrshot::pacing

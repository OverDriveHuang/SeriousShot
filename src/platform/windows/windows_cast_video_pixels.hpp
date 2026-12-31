#pragma once
#include "platform/windows/windows_cast_video_decoder.hpp"
#include "platform/windows/windows_d3d.hpp"
#include "platform/windows/windows_display_transform.hpp"
#include <string>

namespace hdrshot::windows_cast::video_detail {

inline constexpr char video_shader[] =
#include "platform/cast_rwtmo.inc"
R"HLSL(
Texture2D<float> planeY : register(t0);
Texture2D<float2> planeUV : register(t1);
Texture2D<uint> plane444 : register(t2);
cbuffer CastParams : register(b0) {
  uint depth10, fullChroma, pq, p3;
  uint centered, mapping, width, height;
};
float4 vertex(uint i : SV_VertexID) : SV_Position {
  return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1);
}
float2 sample420(int2 p) {
  return planeUV.Load(int3(clamp(p, int2(0,0), int2(width/2-1,height/2-1)),0));
}
float3 unpack_codes(int2 p) {
  if (fullChroma) {
    uint word = plane444.Load(int3(p,0));
    if (depth10) return float3((word>>10)&1023, word&1023, (word>>20)&1023);
    return float3((word>>16)&255, (word>>8)&255, word&255);
  }
  // Left and centred chroma differ by a half luma pixel. Interpolate in
  // FP32 so the chroma calculation is independent of hardware filter precision.
  float2 location = float2(p)*0.5 - float2(centered ? 0.25 : 0, 0.25);
  int2 base = int2(floor(location));
  float2 t = frac(location);
  float2 a = lerp(sample420(base),sample420(base+int2(1,0)),t.x);
  float2 b = lerp(sample420(base+int2(0,1)),sample420(base+int2(1,1)),t.x);
  return float3(planeY.Load(int3(p,0)),lerp(a,b,t.y))*(depth10 ? 65535.0/64.0 : 255.0);
}
float3 inverse_pq(float3 rgb) {
  float3 a = pow(saturate(rgb),32.0/2523.0);
  return 10000*pow(max(a-3424.0/4096.0,0)/(2413.0/128.0-2392.0/128.0*a),16384.0/2610.0);
}
float3 linear_video(float3 encoded) {
  if (!pq) {
    float3 rgb = float3(windows_srgb_eotf(encoded.r), windows_srgb_eotf(encoded.g),
                        windows_srgb_eotf(encoded.b));
    if (p3) return rgb;
    return mul(float3x3(.82246197,.17753803,0, .0331942,.9668058,0,
                        .01708263,.07239744,.91051993),rgb);
  }
  float3 nits = inverse_pq(encoded);
  float3 relative;
  if (windows_display_mode == 2) {
    // windows_present_p3 applies the SDR white scale to relative P3. Cancel
    // that scale for an absolute PQ signal so scRGB 1.0 remains 80 cd/m².
    relative = nits / (80*windows_display_white_scale);
  } else {
    relative = mapping ? cast_rwtmo_sdr(nits) : nits / 203;
  }
  return mul(float3x3(1.34357825,-.28217967,-.06139858,
                      -.06529745,1.07578792,-.01049047,
                      .00282179,-.01959849,1.01677670),relative);
}
float4 pixel(float4 pos : SV_Position) : SV_Target {
  float3 codes = unpack_codes(int2(pos.xy));
  float3 yuv = depth10 ? (codes-float3(64,512,512))/float3(876,896,896)
                       : (codes-float3(16,128,128))/float3(219,224,224);
  float kr = pq ? .2627 : .2126;
  float kb = pq ? .0593 : .0722;
  float r = yuv.x+2*(1-kr)*yuv.z;
  float b = yuv.x+2*(1-kb)*yuv.y;
  float g = (yuv.x-kr*r-kb*b)/(1-kr-kb);
  float3 p = linear_video(saturate(float3(r,g,b)));
  float3 rgb = windows_present_p3(p);
  return float4(windows_display_mode == 2 ? rgb : saturate(rgb),1);
}
)HLSL";

class Pixels {
  struct Plane {
    com_ptr<ID3D11Texture2D> texture;
    com_ptr<ID3D11ShaderResourceView> resource;
  };
  WindowsD3DDevice& gpu_;
  Format format_;
  Plane luma_, chroma_, packed_;
  bool centered_{};
  com_ptr<ID3D11VertexShader> vertex_;
  com_ptr<ID3D11PixelShader> pixel_;
  com_ptr<ID3D11Buffer> constants_;

  Plane plane(unsigned w, unsigned h, DXGI_FORMAT format) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Plane result{};
    check_hresult(gpu_.device->CreateTexture2D(&desc, nullptr, result.texture.put()));
    result.resource = gpu_.srv(result.texture);
    return result;
  }

 public:
  struct ShaderCode {
    WindowsShaderCode vertex, pixel;
  };

  static ShaderCode compile_shaders() {
    const auto source = std::string(WindowsIccGpuTransform::hlsl_source()) +
        std::string(WindowsDisplayTransform::hlsl_source()) + video_shader;
    auto& cache = windows_shader_cache();
    return {cache.compile({source.c_str(), "vertex", "vs_5_0"}),
            cache.compile({source.c_str(), "pixel", "ps_5_0"})};
  }

  Pixels(WindowsD3DDevice& gpu, const Format& f, const ShaderCode& code = compile_shaders())
      : gpu_(gpu), format_(f) {
    const auto& vs = code.vertex;
    const auto& ps = code.pixel;
    check_hresult(gpu_.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(),
                                                   nullptr, vertex_.put()));
    check_hresult(gpu_.device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(),
                                                  nullptr, pixel_.put()));
    constants_ = gpu_.buffer(32, D3D11_BIND_CONSTANT_BUFFER);
    if (f.full_chroma) {
      packed_ = plane(f.width, f.height, DXGI_FORMAT_R32_UINT);
    } else {
      luma_ = plane(f.width, f.height, f.ten ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM);
      chroma_ = plane(f.width / 2, f.height / 2,
                      f.ten ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM);
    }
  }

  void upload(const Picture& frame) {
    centered_ = frame.centered;
    if (format_.full_chroma) {
      gpu_.context->UpdateSubresource(packed_.texture.get(), 0, nullptr, frame.data, frame.pitch, 0);
    } else {
      gpu_.context->UpdateSubresource(luma_.texture.get(), 0, nullptr, frame.data, frame.pitch, 0);
      const auto* uv = frame.data + size_t(frame.storage_height) * frame.pitch;
      gpu_.context->UpdateSubresource(chroma_.texture.get(), 0, nullptr, uv, frame.pitch, 0);
    }
  }

  void draw(const WindowsDisplayTransform& display, bool mapping, ID3D11RenderTargetView* target,
            ID3D11ShaderResourceView* copied_y = nullptr, ID3D11ShaderResourceView* copied_uv = nullptr) {
    const auto& f = format_;
    const UINT params[]{f.ten, f.full_chroma, f.pq, f.p3, centered_, mapping, f.width, f.height};
    auto* ctx = gpu_.context.get();
    ctx->UpdateSubresource(constants_.get(), 0, nullptr, params, 0, 0);
    auto* cb = constants_.get();
    ctx->PSSetConstantBuffers(0, 1, &cb);
    display.bind_ps(ctx);
    ID3D11ShaderResourceView* views[]{copied_y ? copied_y : luma_.resource.get(),
                                    copied_uv ? copied_uv : chroma_.resource.get(), packed_.resource.get()};
    ctx->PSSetShaderResources(0, 3, views);
    ctx->VSSetShader(vertex_.get(), nullptr, 0);
    ctx->PSSetShader(pixel_.get(), nullptr, 0);
    const D3D11_VIEWPORT viewport{0, 0, static_cast<float>(f.width), static_cast<float>(f.height), 0, 1};
    ctx->RSSetViewports(1, &viewport);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->OMSetRenderTargets(1, &target, nullptr);
    ctx->Draw(3, 0);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* clear[3]{};
    ctx->PSSetShaderResources(0, 3, clear);
    check_hresult(gpu_.device->GetDeviceRemovedReason());
  }

  void chroma_centered(bool centered) { centered_ = centered; }
};

}  // namespace hdrshot::windows_cast::video_detail

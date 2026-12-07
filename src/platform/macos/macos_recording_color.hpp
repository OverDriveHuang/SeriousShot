#pragma once

// The two output planes are video range. HDR input is the Canonical P3/PQ
// full-range 4:4:4 surface, with BT.709 YCbCr coefficients.
inline constexpr auto macos_recording_shader = R"metal(
#include <metal_stdlib>
using namespace metal;

constant float m1 = 2610.0 / 16384;
constant float m2 = 2523.0 / 32;
constant float c1 = 3424.0 / 4096;
constant float c2 = 2413.0 / 128;
constant float c3 = 2392.0 / 128;

float3 inversePQ(float3 color) {
    float3 p = pow(clamp(color, 0.0, 1.0), float3(1.0 / m2));
    return pow(max(p - c1, 0.0) / (c2 - c3 * p), float3(1.0 / m1));
}

float3 pq(float3 color) {
    float3 p = pow(clamp(color, 0.0, 1.0), float3(m1));
    return pow((c1 + c2 * p) / (1.0 + c3 * p), float3(m2));
}

float3 srgb(float3 color) {
    color = clamp(color, 0.0, 1.0);
    return select(1.055 * powr(color, float3(1.0 / 2.4)) - .055,
                  12.92 * color, color <= .0031308);
}

float3 components(float3 rgb, float3 weights) {
    float y = dot(rgb, weights);
    return float3(y, (rgb.b - y) / (2.0 * (1.0 - weights.b)),
                  (rgb.r - y) / (2.0 * (1.0 - weights.r)));
}

kernel void sdr(texture2d<half, access::read> source [[texture(0)]],
                texture2d<float, access::write> yPlane [[texture(1)]],
                texture2d<float, access::write> uvPlane [[texture(2)]],
                constant uint& step [[buffer(0)]],
                uint2 uv [[thread_position_in_grid]]) {
    float2 chroma = 0;
    for (uint dy = 0; dy < step; ++dy) {
        for (uint dx = 0; dx < step; ++dx) {
            uint2 xy = step * uv + uint2(dx, dy);
            float3 yuv = components(srgb(float3(source.read(xy).rgb)), float3(.2126, .7152, .0722));
            yPlane.write(float4(round(16 + 219 * yuv.x) / 255.0, 0, 0, 1), xy);
            chroma += yuv.yz;
        }
    }
    uvPlane.write(float4(round(128 + 224 * chroma / float(step * step)) / 255.0, 0, 1), uv);
}

kernel void hdr(texture2d<float, access::read> yIn [[texture(0)]],
                texture2d<float, access::read> uvIn [[texture(1)]],
                texture2d<float, access::write> yPlane [[texture(2)]],
                texture2d<float, access::write> uvPlane [[texture(3)]],
                constant uint& step [[buffer(0)]],
                uint2 uv [[thread_position_in_grid]]) {
    const float units = 65535.0 / 64.0;
    float2 chroma = 0;
    for (uint dy = 0; dy < step; ++dy) {
        for (uint dx = 0; dx < step; ++dx) {
            uint2 xy = step * uv + uint2(dx, dy);
            uint yWord = uint(round(yIn.read(xy).r * 65535.0));
            uint2 cWord = uint2(round(uvIn.read(xy).rg * 65535.0));
            float y = float(yWord >> 6) / 1023.0;
            float2 c = (float2(cWord >> 6) - 512) / 1023.0;
            float3 rgb = inversePQ(float3(y + 1.5748 * c.y,
                y - 0.187324 * c.x - 0.468124 * c.y, y + 1.8556 * c.x));
            float3 mapped = pq(float3(dot(rgb, float3(.753833, .198597, .047570)),
                                       dot(rgb, float3(.045744, .941777, .012479)),
                                       dot(rgb, float3(-.001210, .017602, .983608))));
            float3 yuv = components(mapped, float3(.2627, .6780, .0593));
            yPlane.write(float4(round(64 + 876 * yuv.x) / units, 0, 0, 1), xy);
            chroma += yuv.yz;
        }
    }
    uvPlane.write(float4(round(512 + 896 * chroma / float(step * step)) / units, 0, 1), uv);
}
)metal";

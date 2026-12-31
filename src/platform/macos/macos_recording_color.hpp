#pragma once

// Both paths write video-range planes. HDR starts from non-linear Extended
// Display P3. Preserve the signed, unbounded components until the PQ step.
inline constexpr auto macos_recording_shader = R"metal(
#include <metal_stdlib>
using namespace metal;

constant float m1 = 2610.0 / 16384;
constant float m2 = 2523.0 / 32;
constant float c1 = 3424.0 / 4096;
constant float c2 = 2413.0 / 128;
constant float c3 = 2392.0 / 128;

float3 linearP3(float3 encoded) {
    float3 a = abs(encoded);
    float3 magnitude = select(powr((a + .055) / 1.055, float3(2.4)),
                              a / 12.92, a <= .04045);
    return copysign(magnitude, encoded);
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

kernel void hdr(texture2d<half, access::read> source [[texture(0)]],
                texture2d<float, access::write> yPlane [[texture(1)]],
                texture2d<float, access::write> uvPlane [[texture(2)]],
                constant uint& step [[buffer(0)]],
                constant float& referenceWhite [[buffer(1)]],
                uint2 uv [[thread_position_in_grid]]) {
    const float units = 65535.0 / 64.0;
    float2 chroma = 0;
    for (uint dy = 0; dy < step; ++dy) {
        for (uint dx = 0; dx < step; ++dx) {
            uint2 xy = step * uv + uint2(dx, dy);
            float3 rgb = linearP3(float3(source.read(xy).rgb));
            float3 bt2020(dot(rgb, float3(.753833, .198597, .047570)),
                          dot(rgb, float3(.045744, .941777, .012479)),
                          dot(rgb, float3(-.001210, .017602, .983608)));
            float3 yuv = components(pq(bt2020 * (referenceWhite / 10000.0)), float3(.2627, .6780, .0593));
            yPlane.write(float4(round(64 + 876 * yuv.x) / units, 0, 0, 1), xy);
            chroma += yuv.yz;
        }
    }
    uvPlane.write(float4(round(512 + 896 * chroma / float(step * step)) / units, 0, 1), uv);
}
)metal";

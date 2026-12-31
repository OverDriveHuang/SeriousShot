// Fixed specialization of Skia's PopulateUsingRwtmo / EvaluateGainCurve,
// src/codec/SkHdrAgtm.cpp @ d256d1a363553d7360e03aa4b0826c7e08e6de9d.
// Copyright 2025 Google LLC. See assets/licenses/Skia-RWTMO-LICENSE.txt.
// The cast viewers include this literal directly in their MSL and HLSL.
R"rwtmo(
// 203 nit white, 1000 nit peak, SDR target (0 stops).
// Each knot stores maxRGB relative to white, log2 gain and its slope.
#ifdef __METAL_VERSION__
constant float3 cast_rwtmo_knots[8] = {
#else
static const float3 cast_rwtmo_knots[8] = {
#endif
  float3(1.0f, -1.0f, 0.0f),
  float3(1.2393083342f, -1.0712474245f, -0.4397726572f),
  float3(1.5858047653f, -1.2355308908f, -0.4781378435f),
  float3(2.0394892933f, -1.4412839164f, -0.4253000426f),
  float3(2.6003619182f, -1.6607143419f, -0.3596341742f),
  float3(3.2684226400f, -1.8803608988f, -0.3012338843f),
  float3(4.0436714587f, -2.0943227294f, -0.2536171435f),
  float3(4.9261083744f, -2.3004483675f, -0.2158025999f)
};

float cast_rwtmo_gain(float x) {
  if (x <= 1.0f) return 0.5f;
  if (x >= 1000.0f / 203.0f) return 1.0f / x;
  uint i = 0u;
  while (i < 6u && x >= cast_rwtmo_knots[i+1u].x) ++i;
  float3 a = cast_rwtmo_knots[i], b = cast_rwtmo_knots[i+1u];
  float width = b.x - a.x, t = (x-a.x) / width;
  float left = width * a.z, right = width * b.z, delta = b.y - a.y;
  float logGain = a.y + t*(left + t*(3.0f*delta - 2.0f*left - right +
                                     t*(left + right - 2.0f*delta)));
  return exp2(logGain);
}

// Linear BT.2020 in nits -> linear BT.2020 relative to SDR white.
// Apply one gain to all channels before the viewer's display transform.
float3 cast_rwtmo_sdr(float3 nits) {
  float3 relative = nits / 203.0f;
  return relative * cast_rwtmo_gain(max(max(relative.r, relative.g), relative.b));
}
)rwtmo"

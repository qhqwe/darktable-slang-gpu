/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    Single-source Khronos Slang common library for Metal (macOS) and Vulkan (Windows/Linux).
    All images use linear float4 storage buffers so 300MP+ images bypass 2D texture dimension caps.
*/

#pragma once

static const float DT_PI = 3.14159265358979323846f;
static const float DT_2PI = 6.28318530717958647692f;
static const float DT_FLT_MIN = 1.17549435e-38f;

inline float clipf(float x) { return clamp(x, 0.0f, 1.0f); }
inline float4 clip4(float4 v) { return clamp(v, float4(0.0f), float4(1.0f)); }

inline float safe_pow(float a, float b)
{
  return (a > 0.0f) ? pow(a, b) : 0.0f;
}

inline float4 safe_pow4(float4 a, float4 b)
{
  return float4(safe_pow(a.x, b.x), safe_pow(a.y, b.y), safe_pow(a.z, b.z), safe_pow(a.w, b.w));
}

inline float4 safe_pow4s(float4 a, float b)
{
  return float4(safe_pow(a.x, b), safe_pow(a.y, b), safe_pow(a.z, b), safe_pow(a.w, b));
}

inline float4 dt_exp10_4(float4 x)
{
  /* 10^x = exp(x * ln(10)) */
  return exp(x * 2.30258509299404568402f);
}

inline float4 dt_log10_4(float4 x)
{
  return log(max(x, float4(1e-30f))) * 0.43429448190325182765f;
}

inline float dt_hypot(float a, float b)
{
  return sqrt(a * a + b * b);
}

inline float4 dt_hypot4(float4 a, float4 b)
{
  return sqrt(a * a + b * b);
}

inline float dt_cbrt(float x)
{
  return (x >= 0.0f) ? pow(x, 1.0f / 3.0f) : -pow(-x, 1.0f / 3.0f);
}

inline float4 dt_cbrt4(float4 x)
{
  return float4(dt_cbrt(x.x), dt_cbrt(x.y), dt_cbrt(x.z), dt_cbrt(x.w));
}

/* Linear buffer 2D pixel helpers */
inline float4 read_pixel_clamped(StructuredBuffer<float4> buf, int x, int y, int width, int height, int stride)
{
  int cx = clamp(x, 0, width - 1);
  int cy = clamp(y, 0, height - 1);
  return buf[(uint)cy * (uint)stride + (uint)cx];
}

inline float4 read_pixel_zero(StructuredBuffer<float4> buf, int x, int y, int width, int height, int stride)
{
  if(x < 0 || y < 0 || x >= width || y >= height) return float4(0.0f);
  return buf[(uint)y * (uint)stride + (uint)x];
}

/* Tetrahedral interpolation in a level^3 color LUT (3 floats per node, R varying fastest).
   Matches darktable data/kernels/lut3d.h and LittleCMS2 tetrahedral interpolation. */
inline float4 dt_lut3d_tetrahedral(float4 rgb, StructuredBuffer<float> clut, int level)
{
  const int level2 = level * level;

  float4 rgbd = clamp(rgb, float4(0.0f), float4(1.0f)) * float(level - 1);
  int3 rgbi = clamp(int3(rgbd.xyz), int3(0), int3(level - 2));

  float3 d = rgbd.xyz - float3(rgbi);

  const int color = rgbi.x + rgbi.y * level + rgbi.z * level2;
  const int i000 = color * 3;
  const int i100 = i000 + 3;
  const int i010 = (color + level) * 3;
  const int i110 = i010 + 3;
  const int i001 = (color + level2) * 3;
  const int i101 = i001 + 3;
  const int i011 = (color + level + level2) * 3;
  const int i111 = i011 + 3;

  const float4 c000 = float4(clut[i000], clut[i000 + 1], clut[i000 + 2], 0.0f);
  const float4 c100 = float4(clut[i100], clut[i100 + 1], clut[i100 + 2], 0.0f);
  const float4 c010 = float4(clut[i010], clut[i010 + 1], clut[i010 + 2], 0.0f);
  const float4 c110 = float4(clut[i110], clut[i110 + 1], clut[i110 + 2], 0.0f);
  const float4 c001 = float4(clut[i001], clut[i001 + 1], clut[i001 + 2], 0.0f);
  const float4 c101 = float4(clut[i101], clut[i101 + 1], clut[i101 + 2], 0.0f);
  const float4 c011 = float4(clut[i011], clut[i011 + 1], clut[i011 + 2], 0.0f);
  const float4 c111 = float4(clut[i111], clut[i111 + 1], clut[i111 + 2], 0.0f);

  if(d.x > d.y)
  {
    if(d.y > d.z)
      return (1.0f - d.x) * c000 + (d.x - d.y) * c100 + (d.y - d.z) * c110 + d.z * c111;
    else if(d.x > d.z)
      return (1.0f - d.x) * c000 + (d.x - d.z) * c100 + (d.z - d.y) * c101 + d.y * c111;
    else
      return (1.0f - d.z) * c000 + (d.z - d.x) * c001 + (d.x - d.y) * c101 + d.y * c111;
  }
  else
  {
    if(d.z > d.y)
      return (1.0f - d.z) * c000 + (d.z - d.y) * c001 + (d.y - d.x) * c011 + d.x * c111;
    else if(d.z > d.x)
      return (1.0f - d.y) * c000 + (d.y - d.z) * c010 + (d.z - d.x) * c011 + d.x * c111;
    else
      return (1.0f - d.y) * c000 + (d.y - d.x) * c010 + (d.x - d.z) * c110 + d.z * c111;
  }
}

/* 1D linear LUT lookup with unbounded power extrapolation above 1.0 (matches dt_iop_eval_exp) */
inline float lookup_1d_unbounded(StructuredBuffer<float> table, int base_offset, int table_size,
                                 float x, float3 unbounded_coeffs)
{
  if(x < 0.0f) return table[base_offset];
  const bool has_exp = (unbounded_coeffs.x > 0.0f && unbounded_coeffs.y > 0.0f);
  const float xm = has_exp ? (1.0f / unbounded_coeffs.x) : 1.0f;
  if(x >= xm)
  {
    if(has_exp)
      return unbounded_coeffs.y * safe_pow(x * unbounded_coeffs.x, unbounded_coeffs.z);
    return table[base_offset + table_size - 1];
  }
  if(x >= 1.0f) return table[base_offset + table_size - 1];
  float f = x * float(table_size - 1);
  int idx = clamp(int(f), 0, table_size - 2);
  float frac = f - float(idx);
  return lerp(table[base_offset + idx], table[base_offset + idx + 1], frac);
}

/* CIE XYZ (D50) <-> CIE Lab */
inline float4 lab_f(float4 x)
{
  const float epsilon = 216.0f / 24389.0f;
  const float kappa = 24389.0f / 27.0f;
  const float inv116 = 1.0f / 116.0f;
  float4 lin = (kappa * x + 16.0f) * inv116;
  float4 cb = dt_cbrt4(x);
  return float4(
    x.x > epsilon ? cb.x : lin.x,
    x.y > epsilon ? cb.y : lin.y,
    x.z > epsilon ? cb.z : lin.z,
    0.0f);
}

inline float4 XYZ_to_Lab(float4 xyz)
{
  const float4 d50i = float4(1.0f / 0.9642f, 1.0f, 1.0f / 0.8249f, 1.0f);
  float4 f = lab_f(xyz * d50i);
  return float4(116.0f * f.y - 16.0f,
                500.0f * (f.x - f.y),
                200.0f * (f.y - f.z),
                xyz.w);
}

inline float4 lab_f_inv(float4 x)
{
  const float epsilon = 0.20689655172413796f;
  const float ikappa = 27.0f / 24389.0f;
  float4 cube = x * x * x;
  float4 lin = (116.0f * x - 16.0f) * ikappa;
  return float4(
    x.x > epsilon ? cube.x : lin.x,
    x.y > epsilon ? cube.y : lin.y,
    x.z > epsilon ? cube.z : lin.z,
    0.0f);
}

inline float4 Lab_to_XYZ(float4 Lab)
{
  const float4 d50 = float4(0.9642f, 1.0f, 0.8249f, 0.0f);
  float4 f;
  f.y = (Lab.x + 16.0f) * (1.0f / 116.0f);
  f.x = Lab.y * (1.0f / 500.0f) + f.y;
  f.z = Lab.z * (-1.0f / 200.0f) + f.y;
  f.w = 0.0f;
  float4 res = d50 * lab_f_inv(f);
  res.w = Lab.w;
  return res;
}

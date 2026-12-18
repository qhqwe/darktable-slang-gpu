/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    rgbcurve: Manual R/G/B and automatic RGB tone curve with color preservation norms.
*/

#include "common.slang"

struct RgbCurveParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int table_size;
  int autoscale;       /* 0 = linked/auto RGB, 1 = independent R,G,B */
  int preserve_colors; /* 0 = none, 1 = max RGB, 2 = luminance, 3 = power norm, 4 = euclidean */
  int _pad;
  float4 coeffs_r; /* xyz = unbounded extrapolation coeffs */
  float4 coeffs_g;
  float4 coeffs_b;
  float4 lum_weights; /* working RGB luminance weights (row 1 of RGB->XYZ) */
};

[[vk::binding(0, 0)]] ConstantBuffer<RgbCurveParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);
/* Concatenated 3 * table_size float LUT: [R table | G table | B table] */
[[vk::binding(3, 0)]] StructuredBuffer<float> tables : register(t3);

inline float compute_rgb_norm(float3 rgb, int mode, float3 lum_w)
{
  float3 c = max(rgb, float3(0.0f));
  if(mode == 1) return max(c.x, max(c.y, c.z)); /* DT_RGB_NORM_MAX */
  if(mode == 2) return max(0.0f, dot(c, lum_w)); /* DT_RGB_NORM_LUMINANCE */
  if(mode == 3) /* DT_RGB_NORM_POWER */
  {
    const float num = c.x * c.x * c.x + c.y * c.y * c.y + c.z * c.z * c.z;
    const float den = c.x * c.x + c.y * c.y + c.z * c.z;
    return (den > 1e-12f) ? (num / den) : 0.0f;
  }
  if(mode == 4) return sqrt(c.x * c.x + c.y * c.y + c.z * c.z); /* DT_RGB_NORM_NORM */
  if(mode == 6) return c.x + c.y + c.z; /* DT_RGB_NORM_SUM */
  return (c.x + c.y + c.z) / 3.0f; /* DT_RGB_NORM_AVERAGE */
}

[shader("compute")]
[numthreads(16, 16, 1)]
void rgbcurve(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  float4 pixel = img_in[(uint)y * (uint)p.in_stride + (uint)x];

  if(p.autoscale == 1)
  {
    pixel.x = lookup_1d_unbounded(tables, 0, p.table_size, pixel.x, p.coeffs_r.xyz);
    pixel.y = lookup_1d_unbounded(tables, p.table_size, p.table_size, pixel.y, p.coeffs_g.xyz);
    pixel.z = lookup_1d_unbounded(tables, 2 * p.table_size, p.table_size, pixel.z, p.coeffs_b.xyz);
  }
  else
  {
    if(p.preserve_colors == 0)
    {
      pixel.x = lookup_1d_unbounded(tables, 0, p.table_size, pixel.x, p.coeffs_r.xyz);
      pixel.y = lookup_1d_unbounded(tables, 0, p.table_size, pixel.y, p.coeffs_r.xyz);
      pixel.z = lookup_1d_unbounded(tables, 0, p.table_size, pixel.z, p.coeffs_r.xyz);
    }
    else
    {
      const float lum = compute_rgb_norm(pixel.xyz, p.preserve_colors, p.lum_weights.xyz);
      float ratio = 1.0f;
      if(lum > 0.0f)
      {
        const float curve_lum = lookup_1d_unbounded(tables, 0, p.table_size, lum, p.coeffs_r.xyz);
        ratio = curve_lum / lum;
      }
      pixel.xyz *= ratio;
    }
  }

  img_out[(uint)y * (uint)p.out_stride + (uint)x] = pixel;
}

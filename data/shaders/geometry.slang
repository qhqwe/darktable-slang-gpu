/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    geometry: crop, flip/90-deg rotate, and ashift perspective/arbitrary rotation (bilinear/bicubic/Lanczos2/Lanczos3).
*/

#include "common.slang"

struct CropFlipParams
{
  int out_width;
  int out_height;
  int in_width;
  int in_height;
  int in_stride;
  int out_stride;
  int swap_xy;
  int bx;
  int sx;
  int by;
  int sy;
  int _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<CropFlipParams> pcf : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);

[shader("compute")]
[numthreads(16, 16, 1)]
void crop_flip(uint3 tid : SV_DispatchThreadID)
{
  const int i = (int)tid.x;
  const int j = (int)tid.y;
  if(i >= pcf.out_width || j >= pcf.out_height) return;

  const int x = clamp(pcf.bx + pcf.sx * (pcf.swap_xy != 0 ? j : i), 0, pcf.in_width - 1);
  const int y = clamp(pcf.by + pcf.sy * (pcf.swap_xy != 0 ? i : j), 0, pcf.in_height - 1);
  img_out[(uint)j * (uint)pcf.out_stride + (uint)i] = img_in[(uint)y * (uint)pcf.in_stride + (uint)x];
}

struct AshiftParams
{
  int out_width;
  int out_height;
  int in_width;
  int in_height;
  int in_stride;
  int out_stride;
  int roi_in_x;
  int roi_in_y;
  int roi_out_x;
  int roi_out_y;
  int interp_mode; /* 0 = bilinear, 1 = bicubic (Catmull-Rom), 2 = Lanczos2, 3 = Lanczos3 */
  int _pad;
  float in_scale;
  float out_scale;
  float clip_x;
  float clip_y;
  float4 h_row0; /* 3x3 homography matrix */
  float4 h_row1;
  float4 h_row2;
};

[[vk::binding(0, 0)]] ConstantBuffer<AshiftParams> pa : register(b0);

inline float lanczos_w(float x, float a)
{
  float ax = abs(x);
  if(ax < 1e-6f) return 1.0f;
  if(ax >= a) return 0.0f;
  float pix = DT_PI * ax;
  return (sin(pix) / pix) * (sin(pix / a) / (pix / a));
}

inline float bicubic_w(float x)
{
  float ax = abs(x);
  if(ax <= 1.0f) return (1.5f * ax - 2.5f) * ax * ax + 1.0f;
  if(ax < 2.0f) return ((-0.5f * ax + 2.5f) * ax - 4.0f) * ax + 2.0f;
  return 0.0f;
}

inline float interp_weight(float d, int mode)
{
  if(mode == 0) return max(0.0f, 1.0f - abs(d));
  if(mode == 1) return bicubic_w(d);
  if(mode == 2) return lanczos_w(d, 2.0f);
  return lanczos_w(d, 3.0f);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void ashift_warp(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pa.out_width || y >= pa.out_height) return;

  const float3 pout = float3(
    (float(pa.roi_out_x + x) + pa.clip_x) / pa.out_scale,
    (float(pa.roi_out_y + y) + pa.clip_y) / pa.out_scale,
    1.0f);

  const float hx = dot(pa.h_row0.xyz, pout);
  const float hy = dot(pa.h_row1.xyz, pout);
  const float hw = dot(pa.h_row2.xyz, pout);

  const float rx = (hx / hw) * pa.in_scale - float(pa.roi_in_x);
  const float ry = (hy / hw) * pa.in_scale - float(pa.roi_in_y);

  const int rad = (pa.interp_mode == 0) ? 1 : (pa.interp_mode == 3 ? 3 : 2);
  const int ix = (int)floor(rx);
  const int iy = (int)floor(ry);

  float4 accum = float4(0.0f);
  float wsum = 0.0f;

  for(int dy = -rad + 1; dy <= rad; dy++)
  {
    const float wy = interp_weight(ry - float(iy + dy), pa.interp_mode);
    for(int dx = -rad + 1; dx <= rad; dx++)
    {
      const float wx = interp_weight(rx - float(ix + dx), pa.interp_mode);
      const float w = wx * wy;
      if(w != 0.0f)
      {
        accum += w * read_pixel_clamped(img_in, ix + dx, iy + dy, pa.in_width, pa.in_height, pa.in_stride);
        wsum += w;
      }
    }
  }

  float4 res = (wsum > 1e-6f) ? (accum / wsum) : float4(0.0f);
  img_out[(uint)y * (uint)pa.out_stride + (uint)x] = res;
}

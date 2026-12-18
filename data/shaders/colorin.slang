/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    colorin: Input ICC color management.
    - colorin_clut: GPU-accelerated LittleCMS2 baked 3D LUT ICC profile (ideal for reversal film scanner ICCs!)
    - colorin_matrix: Fast 3x3 matrix + 1D shaper LUT to working RGB or CIE Lab.
*/

#include "common.slang"

struct ColorInClutParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int level; /* e.g., 33 or 65 for high-precision reversal film 3D LUT ICC */
  int _pad0;
  int _pad1;
  int _pad2;
  float4 corr; /* channel correction multipliers */
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorInClutParams> pc : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float> clut : register(t3);

[shader("compute")]
[numthreads(16, 16, 1)]
void colorin_clut(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pc.width || y >= pc.height) return;

  const float4 raw = img_in[(uint)y * (uint)pc.in_stride + (uint)x];
  float4 pixel = dt_lut3d_tetrahedral(clip4(pc.corr * raw), clut, pc.level);
  pixel.w = raw.w;
  img_out[(uint)y * (uint)pc.out_stride + (uint)x] = pixel;
}

struct ColorInMatrixParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int output_is_rgb; /* 1 = output linear working RGB, 0 = output CIE Lab */
  int has_lut;       /* 1 = apply 1D input shaper LUTs before matrix */
  int lut_size;
  int blue_mapping;
  float4 corr;
  float4 mat_row0; /* camera->XYZ or camera->workRGB row 0 */
  float4 mat_row1;
  float4 mat_row2;
  float4 unbounded_r; /* xyz = (c0, c1, c2) */
  float4 unbounded_g;
  float4 unbounded_b;
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorInMatrixParams> pm : register(b0);
[[vk::binding(4, 0)]] StructuredBuffer<float> lut_rgb : register(t4);

[shader("compute")]
[numthreads(16, 16, 1)]
void colorin_matrix(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pm.width || y >= pm.height) return;

  const float4 raw = img_in[(uint)y * (uint)pm.in_stride + (uint)x];
  float4 pixel = pm.corr * raw;
  float3 cam = pixel.xyz;

  if(pm.has_lut != 0 && pm.lut_size > 1)
  {
    cam.x = lookup_1d_unbounded(lut_rgb, 0, pm.lut_size, cam.x, pm.unbounded_r.xyz);
    cam.y = lookup_1d_unbounded(lut_rgb, pm.lut_size, pm.lut_size, cam.y, pm.unbounded_g.xyz);
    cam.z = lookup_1d_unbounded(lut_rgb, 2 * pm.lut_size, pm.lut_size, cam.z, pm.unbounded_b.xyz);
  }

  if(pm.blue_mapping != 0)
  {
    const float YY = cam.x + cam.y + cam.z;
    if(YY > 0.0f)
    {
      const float zz = cam.z / YY;
      const float bound_z = 0.5f;
      const float bound_Y = 0.8f;
      const float amount = 0.11f;
      if(zz > bound_z)
      {
        const float t = ((zz - bound_z) / (1.0f - bound_z)) * min(1.0f, YY / bound_Y);
        cam.y += t * amount;
        cam.z -= t * amount;
      }
    }
  }

  float4 mapped = float4(
    dot(pm.mat_row0.xyz, cam),
    dot(pm.mat_row1.xyz, cam),
    dot(pm.mat_row2.xyz, cam),
    raw.w);

  if(pm.output_is_rgb == 0)
  {
    mapped = XYZ_to_Lab(mapped);
  }

  img_out[(uint)y * (uint)pm.out_stride + (uint)x] = mapped;
}

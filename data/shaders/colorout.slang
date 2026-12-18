/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    colorout: Output / display / soft-proofing ICC color management.
    - colorout_clut: GPU tetrahedral 3D LUT interpolation of LittleCMS2 output ICC transform.
    - colorout_matrix: Fast Lab -> XYZ -> output RGB matrix + 1D TRC shaper LUT.
*/

#include "common.slang"

struct ColorOutClutParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int level;
  int clip;
  int input_is_rgb; /* 0 = Lab input (standard darktable colorout), 1 = linear RGB [0..1] */
  int _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorOutClutParams> pc : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float> clut : register(t3);

[shader("compute")]
[numthreads(16, 16, 1)]
void colorout_clut(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pc.width || y >= pc.height) return;

  const float4 inp = img_in[(uint)y * (uint)pc.in_stride + (uint)x];
  float4 coord;
  if(pc.input_is_rgb != 0)
  {
    coord = clip4(inp);
  }
  else
  {
    coord = clip4(float4(inp.x / 100.0f, (inp.y + 128.0f) / 255.0f, (inp.z + 128.0f) / 255.0f, 0.0f));
  }

  float4 pixel = dt_lut3d_tetrahedral(coord, clut, pc.level);
  if(pc.clip != 0)
  {
    pixel.xyz = clip4(pixel).xyz;
  }
  pixel.w = inp.w;
  img_out[(uint)y * (uint)pc.out_stride + (uint)x] = pixel;
}

struct ColorOutMatrixParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int has_lut;
  int lut_size;
  int clip;
  int _pad;
  float4 mat_row0; /* XYZ -> output RGB */
  float4 mat_row1;
  float4 mat_row2;
  float4 unbounded_r;
  float4 unbounded_g;
  float4 unbounded_b;
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorOutMatrixParams> pm : register(b0);
[[vk::binding(4, 0)]] StructuredBuffer<float> lut_rgb : register(t4);

[shader("compute")]
[numthreads(16, 16, 1)]
void colorout_matrix(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pm.width || y >= pm.height) return;

  const float4 Lab = img_in[(uint)y * (uint)pm.in_stride + (uint)x];
  const float4 xyz = Lab_to_XYZ(Lab);

  float3 rgb = float3(
    dot(pm.mat_row0.xyz, xyz.xyz),
    dot(pm.mat_row1.xyz, xyz.xyz),
    dot(pm.mat_row2.xyz, xyz.xyz));

  if(pm.has_lut != 0 && pm.lut_size > 1)
  {
    rgb.x = lookup_1d_unbounded(lut_rgb, 0, pm.lut_size, rgb.x, pm.unbounded_r.xyz);
    rgb.y = lookup_1d_unbounded(lut_rgb, pm.lut_size, pm.lut_size, rgb.y, pm.unbounded_g.xyz);
    rgb.z = lookup_1d_unbounded(lut_rgb, 2 * pm.lut_size, pm.lut_size, rgb.z, pm.unbounded_b.xyz);
  }

  if(pm.clip != 0)
  {
    rgb = clamp(rgb, float3(0.0f), float3(1.0f));
  }

  img_out[(uint)y * (uint)pm.out_stride + (uint)x] = float4(rgb, Lab.w);
}

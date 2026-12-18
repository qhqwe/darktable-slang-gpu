/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    colorspaces: GPU-resident RGB <-> Lab working profile transitions so consecutive
    film pipeline modules (e.g., negadoctor RGB -> sharpen Lab -> colorbalancergb RGB)
    never round-trip through CPU host memory.
*/

#include "common.slang"

struct ColorspaceParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  float4 mat_row0; /* RGB->XYZ (for rgb_to_lab) or XYZ->RGB (for lab_to_rgb) */
  float4 mat_row1;
  float4 mat_row2;
};

[[vk::binding(0, 0)]] ConstantBuffer<ColorspaceParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);

[shader("compute")]
[numthreads(16, 16, 1)]
void rgb_to_lab(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const float4 rgb = img_in[(uint)y * (uint)p.in_stride + (uint)x];
  const float4 xyz = float4(
    dot(p.mat_row0.xyz, rgb.xyz),
    dot(p.mat_row1.xyz, rgb.xyz),
    dot(p.mat_row2.xyz, rgb.xyz),
    rgb.w);
  img_out[(uint)y * (uint)p.out_stride + (uint)x] = XYZ_to_Lab(xyz);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void lab_to_rgb(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const float4 lab = img_in[(uint)y * (uint)p.in_stride + (uint)x];
  const float4 xyz = Lab_to_XYZ(lab);
  const float4 rgb = float4(
    dot(p.mat_row0.xyz, xyz.xyz),
    dot(p.mat_row1.xyz, xyz.xyz),
    dot(p.mat_row2.xyz, xyz.xyz),
    lab.w);
  img_out[(uint)y * (uint)p.out_stride + (uint)x] = rgb;
}

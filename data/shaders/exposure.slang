/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    exposure: black point offset & linear exposure gain (used for RAW & reversal film calibration).
*/

#include "common.slang"

struct ExposureParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  float black;
  float scale;
  float2 _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<ExposureParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);

[shader("compute")]
[numthreads(16, 16, 1)]
void exposure(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  float4 pixel = img_in[(uint)y * (uint)p.in_stride + (uint)x];
  pixel.xyz = (pixel.xyz - float3(p.black)) * p.scale;
  img_out[(uint)y * (uint)p.out_stride + (uint)x] = pixel;
}

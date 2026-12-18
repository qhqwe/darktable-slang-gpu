/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    sharpen: Separable Gaussian blur + Unsharp Mask (USM) on Lab L channel.
*/

#include "common.slang"

struct SharpenBlurParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int rad;
  int _pad0;
  int _pad1;
  int _pad2;
};

[[vk::binding(0, 0)]] ConstantBuffer<SharpenBlurParams> pb : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float> weights : register(t3);

[shader("compute")]
[numthreads(16, 16, 1)]
void sharpen_hblur(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pb.width || y >= pb.height) return;

  float4 pixel = img_in[(uint)y * (uint)pb.in_stride + (uint)x];
  if(x >= pb.rad && x < pb.width - pb.rad)
  {
    float sum = 0.0f;
    for(int i = -pb.rad; i <= pb.rad; i++)
    {
      sum += img_in[(uint)y * (uint)pb.in_stride + (uint)(x + i)].x * weights[pb.rad + i];
    }
    pixel.x = sum;
  }
  img_out[(uint)y * (uint)pb.out_stride + (uint)x] = pixel;
}

[shader("compute")]
[numthreads(16, 16, 1)]
void sharpen_vblur(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pb.width || y >= pb.height) return;

  float4 pixel = img_in[(uint)y * (uint)pb.in_stride + (uint)x];
  if(y >= pb.rad && y < pb.height - pb.rad)
  {
    float sum = 0.0f;
    for(int i = -pb.rad; i <= pb.rad; i++)
    {
      sum += img_in[(uint)(y + i) * (uint)pb.in_stride + (uint)x].x * weights[pb.rad + i];
    }
    pixel.x = sum;
  }
  img_out[(uint)y * (uint)pb.out_stride + (uint)x] = pixel;
}

struct SharpenMixParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  float sharpen;
  float thrs;
  int rad;
  int _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<SharpenMixParams> pm : register(b0);
[[vk::binding(4, 0)]] StructuredBuffer<float4> img_blurred : register(t4);

[shader("compute")]
[numthreads(16, 16, 1)]
void sharpen_mix(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pm.width || y >= pm.height) return;

  float4 pixel = img_in[(uint)y * (uint)pm.in_stride + (uint)x];
  if(x >= pm.rad && y >= pm.rad && x < pm.width - pm.rad && y < pm.height - pm.rad)
  {
    const float blurred_x = img_blurred[(uint)y * (uint)pm.in_stride + (uint)x].x;
    const float delta = pixel.x - blurred_x;
    const float mag = max(0.0f, abs(delta) - pm.thrs);
    const float amount = pm.sharpen * (delta >= 0.0f ? mag : -mag);
    pixel.x += amount;
  }
  img_out[(uint)y * (uint)pm.out_stride + (uint)x] = pixel;
}

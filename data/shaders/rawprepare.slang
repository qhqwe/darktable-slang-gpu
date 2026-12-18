/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    rawprepare: 16-bit scanner RAW (4-channel linear RGB or 1-channel Bayer/mono)
    black/white point normalization & crop offset.
*/

#include "common.slang"

struct RawPrepareParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int crop_x;
  int crop_y;
  int is_u16_input; /* 1 = packed uint16 input, 0 = float input */
  int _pad;
  float4 sub;
  float4 div;
  float4 rdiv;
};

[[vk::binding(0, 0)]] ConstantBuffer<RawPrepareParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in_f4 : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out_f4 : register(u2);

[shader("compute")]
[numthreads(16, 16, 1)]
void rawprepare_4f(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint in_idx = (uint)(y + p.crop_y) * (uint)p.in_stride + (uint)(x + p.crop_x);
  const float4 pix = img_in_f4[in_idx];

  /* Exact compensated division matching darktable basic.cl rawprepare_4f */
  const float4 n = pix - p.sub;
  const float4 q = n * p.rdiv;
  const float4 rem = fma(-q, p.div, n);
  float4 oval = fma(rem, p.rdiv, q);
  oval.w = 0.0f;

  img_out_f4[(uint)y * (uint)p.out_stride + (uint)x] = oval;
}

/* 16-bit unsigned integer 4-channel linear scanner RAW direct-to-float4 normalization
   (unpacks 2 uint32 = 4x uint16 per pixel directly on GPU, halving PCIe bandwidth on 300MP scans!) */
[[vk::binding(3, 0)]] StructuredBuffer<uint2> img_in_u16x4 : register(t3);

[shader("compute")]
[numthreads(16, 16, 1)]
void rawprepare_4u16(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint in_idx = (uint)(y + p.crop_y) * (uint)p.in_stride + (uint)(x + p.crop_x);
  const uint2 packed = img_in_u16x4[in_idx];
  const float4 pix = float4(
    float(packed.x & 0xFFFFu),
    float((packed.x >> 16) & 0xFFFFu),
    float(packed.y & 0xFFFFu),
    float((packed.y >> 16) & 0xFFFFu));

  const float4 n = pix - p.sub;
  const float4 q = n * p.rdiv;
  const float4 rem = fma(-q, p.div, n);
  float4 oval = fma(rem, p.rdiv, q);
  oval.w = 0.0f;

  img_out_f4[(uint)y * (uint)p.out_stride + (uint)x] = oval;
}

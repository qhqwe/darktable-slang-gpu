/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    O(1) Deriche recursive Gaussian blur (column pass + groupshared bank-conflict-free transpose)
    and bilinear 4-channel image resize for Metal (macOS) and Vulkan (Windows/Linux).
*/

#include "common.slang"

struct GaussianColumnParams
{
  uint width;
  uint height;
  float a0;
  float a1;
  float a2;
  float a3;
  float b1;
  float b2;
  float coefp;
  float coefn;
  float2 _pad;
  float4 clamp_min;
  float4 clamp_max;
};

[[vk::binding(0, 0)]] ConstantBuffer<GaussianColumnParams> pg : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> buf_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> buf_out : register(u2);

[shader("compute")]
[numthreads(64, 1, 1)]
void gaussian_column_4c(uint3 tid : SV_DispatchThreadID)
{
  const uint x = tid.x;
  if(x >= pg.width) return;

  /* Forward causal pass */
  float4 xp = clamp(buf_in[x], pg.clamp_min, pg.clamp_max);
  float4 yb = xp * pg.coefp;
  float4 yp = yb;

  for(int y = 0; y < (int)pg.height; y++)
  {
    const uint idx = (uint)y * pg.width + x;
    const float4 xc = clamp(buf_in[idx], pg.clamp_min, pg.clamp_max);
    const float4 yc = (pg.a0 * xc) + (pg.a1 * xp) - (pg.b1 * yp) - (pg.b2 * yb);
    xp = xc;
    yb = yp;
    yp = yc;
    buf_out[idx] = yc;
  }

  /* Backward anti-causal pass */
  float4 xn = clamp(buf_in[(pg.height - 1u) * pg.width + x], pg.clamp_min, pg.clamp_max);
  float4 xa = xn;
  float4 yn = xn * pg.coefn;
  float4 ya = yn;

  for(int y = (int)pg.height - 1; y >= 0; y--)
  {
    const uint idx = (uint)y * pg.width + x;
    const float4 xc = clamp(buf_in[idx], pg.clamp_min, pg.clamp_max);
    const float4 yc = (pg.a2 * xn) + (pg.a3 * xa) - (pg.b1 * yn) - (pg.b2 * ya);
    xa = xn;
    xn = xc;
    ya = yn;
    yn = yc;
    buf_out[idx] = buf_out[idx] + yc;
  }
}

struct TransposeParams
{
  uint width;
  uint height;
  uint _pad0;
  uint _pad1;
};

[[vk::binding(0, 0)]] ConstantBuffer<TransposeParams> pt : register(b0);

groupshared float4 tile_shared[16][17]; /* +1 padding eliminates shared memory bank conflicts */

[shader("compute")]
[numthreads(16, 16, 1)]
void gaussian_transpose_4c(uint3 gid : SV_GroupID, uint3 ltid : SV_GroupThreadID)
{
  uint x = gid.x * 16u + ltid.x;
  uint y = gid.y * 16u + ltid.y;

  if(x < pt.width && y < pt.height)
  {
    tile_shared[ltid.y][ltid.x] = buf_in[y * pt.width + x];
  }

  GroupMemoryBarrierWithGroupSync();

  x = gid.y * 16u + ltid.x;
  y = gid.x * 16u + ltid.y;

  if(x < pt.height && y < pt.width)
  {
    buf_out[y * pt.height + x] = tile_shared[ltid.x][ltid.y];
  }
}

struct ResizeParams
{
  int in_width;
  int in_height;
  int out_width;
  int out_height;
};

[[vk::binding(0, 0)]] ConstantBuffer<ResizeParams> pr : register(b0);

[shader("compute")]
[numthreads(16, 16, 1)]
void bilinear_resize_4c(uint3 tid : SV_DispatchThreadID)
{
  const int ox = (int)tid.x;
  const int oy = (int)tid.y;
  if(ox >= pr.out_width || oy >= pr.out_height) return;

  /* Exact coordinate convention matching darktable common/bilinear.h interpolate_bilinear() */
  const float fx = (pr.out_width > 1)
    ? (float(ox) * float(pr.in_width - 1) / float(pr.out_width - 1))
    : 0.0f;
  const float fy = (pr.out_height > 1)
    ? (float(oy) * float(pr.in_height - 1) / float(pr.out_height - 1))
    : 0.0f;

  const int x0 = clamp((int)floor(fx), 0, pr.in_width - 1);
  const int y0 = clamp((int)floor(fy), 0, pr.in_height - 1);
  const int x1 = min(x0 + 1, pr.in_width - 1);
  const int y1 = min(y0 + 1, pr.in_height - 1);

  const float wx = fx - float(x0);
  const float wy = fy - float(y0);

  const float4 p00 = buf_in[(uint)y0 * (uint)pr.in_width + (uint)x0];
  const float4 p10 = buf_in[(uint)y0 * (uint)pr.in_width + (uint)x1];
  const float4 p01 = buf_in[(uint)y1 * (uint)pr.in_width + (uint)x0];
  const float4 p11 = buf_in[(uint)y1 * (uint)pr.in_width + (uint)x1];

  const float4 top = lerp(p00, p10, wx);
  const float4 bot = lerp(p01, p11, wx);
  buf_out[(uint)oy * (uint)pr.out_width + (uint)ox] = lerp(top, bot, wy);
}

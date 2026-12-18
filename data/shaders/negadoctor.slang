/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    negadoctor: Film negative inversion & paper print densitometry.
    Exact port of darktable data/kernels/negadoctor.cl -> single-source Khronos Slang.
*/

#include "common.slang"

struct NegadoctorParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  float4 Dmin;
  float4 wb_high;
  float4 offset;
  float exposure;
  float black;
  float gamma;
  float soft_clip;
  float soft_clip_comp;
  float3 _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<NegadoctorParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);

[shader("compute")]
[numthreads(16, 16, 1)]
void negadoctor(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const float4 i = img_in[(uint)y * (uint)p.in_stride + (uint)x];

  /* Convert transmission to optical density using Dmin as fulcrum (-32 EV threshold) */
  float4 o = -dt_log10_4(p.Dmin / max(i, float4(2.3283064365386963e-10f)));

  /* Correct density in log space */
  o = p.wb_high * o + p.offset;

  /* Print density on paper: ((1 - 10^corrected_D + black) * exposure)^gamma */
  o = -(float4(p.exposure) * dt_exp10_4(o) + float4(p.black));
  o = safe_pow4s(max(o, float4(0.0f)), p.gamma);

  /* Soft highlight compression (OpenEXR shoulder) */
  float4 sc = float4(p.soft_clip);
  float4 scc = float4(p.soft_clip_comp);
  float4 compressed = sc + (float4(1.0f) - exp(-(o - sc) / scc)) * scc;
  o = float4(
    o.x > p.soft_clip ? compressed.x : o.x,
    o.y > p.soft_clip ? compressed.y : o.y,
    o.z > p.soft_clip ? compressed.z : o.z,
    i.w);

  img_out[(uint)y * (uint)p.out_stride + (uint)x] = o;
}

/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    cacorrectrgb ("chromatic aberrations"): Exact port of data/kernels/cacorrectrgb.cl
    to single-source Khronos Slang for Metal (macOS) and Vulkan (Windows/Linux).
*/

#include "common.slang"

static const float CACORRECT_MAX_EV_DIFF = 2.0f;

struct CaCorrectParams
{
  int width;
  int height;
  int guide;
  int mode;
  float safety;
  float3 _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<CaCorrectParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> buf1 : register(t1);
[[vk::binding(2, 0)]] StructuredBuffer<float4> buf2 : register(t2);
[[vk::binding(3, 0)]] StructuredBuffer<float4> buf3 : register(t3);
[[vk::binding(4, 0)]] StructuredBuffer<float4> buf4 : register(t4);
[[vk::binding(5, 0)]] RWStructuredBuffer<float4> out1 : register(u5);
[[vk::binding(6, 0)]] RWStructuredBuffer<float4> out2 : register(u6);

inline float get_ch(float4 v, int c)
{
  if(c == 0) return v.x;
  if(c == 1) return v.y;
  if(c == 2) return v.z;
  return v.w;
}

inline void set_ch(inout float4 v, int c, float val)
{
  if(c == 0) v.x = val;
  else if(c == 1) v.y = val;
  else if(c == 2) v.z = val;
  else v.w = val;
}

/* 1. Initial higher/lower manifold separation: buf1=in, buf2=blurred_in -> out1=high, out2=low */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_manifolds(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 pin = buf1[idx];
  const float4 avg = buf2[idx];

  const float pixelg = max(get_ch(pin, p.guide), 1e-6f);
  const float avgg = get_ch(avg, p.guide);
  float weighth = (pixelg >= avgg) ? 1.0f : 0.0f;
  float weightl = (pixelg <= avgg) ? 1.0f : 0.0f;

  const int c0 = (p.guide + 1) % 3;
  const int c1 = (p.guide + 2) % 3;
  const float ld0 = log2(max(get_ch(pin, c0), 1e-6f) / pixelg);
  const float ld1 = log2(max(get_ch(pin, c1), 1e-6f) / pixelg);
  const float maxlogdiff = max(abs(ld0), abs(ld1));
  if(maxlogdiff > CACORRECT_MAX_EV_DIFF)
  {
    const float cw = CACORRECT_MAX_EV_DIFF / maxlogdiff;
    weightl *= cw;
    weighth *= cw;
  }

  float4 high = float4(0.0f);
  float4 low = float4(0.0f);
  set_ch(high, c0, ld0 * weighth);
  set_ch(low,  c0, ld0 * weightl);
  set_ch(high, c1, ld1 * weighth);
  set_ch(low,  c1, ld1 * weightl);
  set_ch(high, p.guide, pixelg * weighth);
  set_ch(low,  p.guide, pixelg * weightl);
  high.w = weighth;
  low.w = weightl;

  out1[idx] = high;
  out2[idx] = low;
}

inline float4 normalize_manifold(float4 blurred, float4 m, int guide)
{
  const float weight = max(m.w, 1e-2f);
  const float mg = get_ch(m, guide) / weight;
  set_ch(m, guide, mg);

  const int c0 = (guide + 1) % 3;
  const int c1 = (guide + 2) % 3;
  set_ch(m, c0, exp2(get_ch(m, c0) / weight) * mg);
  set_ch(m, c1, exp2(get_ch(m, c1) / weight) * mg);

  if(weight < 0.05f)
  {
    const float w = (weight - 0.01f) / (0.05f - 0.01f);
    m = w * m + (1.0f - w) * blurred;
  }
  return m;
}

/* 2. Normalize manifolds: buf1=blurred_in, buf2=blurred_high, buf3=blurred_low -> out1=high, out2=low */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_normalize(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 avg = buf1[idx];
  out1[idx] = normalize_manifold(avg, buf2[idx], p.guide);
  out2[idx] = normalize_manifold(avg, buf3[idx], p.guide);
}

/* 3. Refine manifolds ("very large chromatic aberration"):
      buf1=in, buf2=higher, buf3=lower, buf4=blurred_in -> out1=manifold_high, out2=manifold_low */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_refine(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 pin = buf1[idx];
  const float4 high = buf2[idx];
  const float4 low = buf3[idx];
  const float4 avg = buf4[idx];

  const float pixelg = log2(max(get_ch(pin, p.guide), 1e-6f));
  const float highg = log2(max(get_ch(high, p.guide), 1e-6f));
  const float lowg = log2(max(get_ch(low, p.guide), 1e-6f));
  const float avgg = log2(max(get_ch(avg, p.guide), 1e-6f));

  const int c0 = (p.guide + 1) % 3;
  const int c1 = (p.guide + 2) % 3;
  const bool near_low = abs(pixelg - lowg) < abs(pixelg - highg);

  float w = 1.0f;
  [unroll]
  for(int kc = 0; kc < 2; kc++)
  {
    const int c = (kc == 0) ? c0 : c1;
    const float pixel = log2(max(get_ch(pin, c), 1e-6f));
    const float highc = log2(max(get_ch(high, c), 1e-6f));
    const float lowc = log2(max(get_ch(low, c), 1e-6f));

    const float dist_ll = abs(pixelg - lowg - pixel + lowc);
    const float dist_hh = abs(pixelg - highg - pixel + highc);
    const float dist_lh = abs((pixelg - pixel) - (highg - lowc));
    const float dist_hl = abs((pixelg - pixel) - (lowg - highc));

    const float dist_good = near_low ? dist_ll : dist_hh;
    const float dist_bad = near_low ? dist_hl : dist_lh;
    w *= (0.2f + 1.0f / max(dist_good, 0.1f)) / (0.2f + 1.0f / max(dist_bad, 0.1f));
  }

  const float ld0 = log2(max(get_ch(pin, c0), 1e-6f)) - pixelg;
  const float ld1 = log2(max(get_ch(pin, c1), 1e-6f)) - pixelg;
  const float maxlogdiff = max(abs(ld0), abs(ld1));
  if(maxlogdiff > CACORRECT_MAX_EV_DIFF)
    w *= CACORRECT_MAX_EV_DIFF / maxlogdiff;

  float4 m = float4(0.0f);
  set_ch(m, c0, ld0 * w);
  set_ch(m, c1, ld1 * w);
  set_ch(m, p.guide, max(get_ch(pin, p.guide), 0.0f) * w);
  m.w = w;

  if(pixelg > avgg)
  {
    out1[idx] = m;
    out2[idx] = float4(0.0f);
  }
  else
  {
    out1[idx] = float4(0.0f);
    out2[idx] = m;
  }
}

/* 4. Apply correction: buf1=in, buf2=higher, buf3=lower -> out1=corrected */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_apply(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 pin = buf1[idx];
  const float4 high = buf2[idx];
  const float4 low = buf3[idx];

  const float high_guide = max(get_ch(high, p.guide), 1e-6f);
  const float low_guide = max(get_ch(low, p.guide), 1e-6f);
  const float log_high = log2(high_guide);
  const float log_low = log2(low_guide);
  const float dist_lh = log_high - log_low;
  const float pixelg = max(get_ch(pin, p.guide), 0.0f);
  const float log_pixg = log2(min(max(pixelg, low_guide), high_guide));

  float weight_low = abs(log_high - log_pixg) / max(dist_lh, 1e-6f);
  if(dist_lh < 0.25f)
  {
    const float w = dist_lh / 0.25f;
    weight_low = weight_low * w + 0.5f * (1.0f - w);
  }
  const float weight_high = max(1.0f - weight_low, 0.0f);

  float4 o = float4(0.0f);
  const int c0 = (p.guide + 1) % 3;
  const int c1 = (p.guide + 2) % 3;
  [unroll]
  for(int kc = 0; kc < 2; kc++)
  {
    const int c = (kc == 0) ? c0 : c1;
    const float pixelc = max(get_ch(pin, c), 0.0f);
    const float rh = max(get_ch(high, c) / high_guide, 0.0f);
    const float rl = max(get_ch(low, c) / low_guide, 0.0f);
    const float ratio = safe_pow(rl, weight_low) * safe_pow(rh, weight_high);
    const float outp = pixelg * ratio;
    const float val = (p.mode == 1) ? min(outp, pixelc) : ((p.mode == 2) ? max(outp, pixelc) : outp);
    set_ch(o, c, val);
  }
  set_ch(o, p.guide, pixelg);
  o.w = pin.w;
  out1[idx] = o;
}

/* 5. Prepare artifact reduction buffer: buf1=in, buf2=corrected -> out1=in_out */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_artifacts_prepare(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 pin = buf1[idx];
  const float4 pout = buf2[idx];
  const int c0 = (p.guide + 1) % 3;
  const int c1 = (p.guide + 2) % 3;
  out1[idx] = float4(get_ch(pin, c0), get_ch(pout, c0), get_ch(pin, c1), get_ch(pout, c1));
}

/* 6. Artifact suppression blend: buf1=in, buf2=corrected, buf3=blurred_in_out -> out1=out */
[shader("compute")]
[numthreads(16, 16, 1)]
void cacorrectrgb_artifacts(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const uint idx = (uint)y * (uint)p.width + (uint)x;
  const float4 pin = buf1[idx];
  float4 o = buf2[idx];
  const float4 avg = buf3[idx];

  const float avg_in0 = log2(max(avg.x, 1e-6f));
  const float avg_out0 = log2(max(avg.y, 1e-6f));
  const float avg_in1 = log2(max(avg.z, 1e-6f));
  const float avg_out1 = log2(max(avg.w, 1e-6f));
  const float w = exp(-max(abs(avg_out0 - avg_in0), 0.01f) * p.safety)
                * exp(-max(abs(avg_out1 - avg_in1), 0.01f) * p.safety);

  const int c0 = (p.guide + 1) % 3;
  const int c1 = (p.guide + 2) % 3;
  set_ch(o, c0, max(1.0f - w, 0.0f) * max(get_ch(pin, c0), 0.0f) + w * max(get_ch(o, c0), 0.0f));
  set_ch(o, c1, max(1.0f - w, 0.0f) * max(get_ch(pin, c1), 0.0f) + w * max(get_ch(o, c1), 0.0f));
  out1[idx] = o;
}

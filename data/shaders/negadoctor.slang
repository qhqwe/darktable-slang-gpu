/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    negadoctor: Film negative inversion, Kodak Cineon Hurter-Driffield printing density
    (direct Contrast + Exposure grading with linear Cineon shadow toe)
    & Epson broadband single-light-source RGB de-crosstalk.
    Single-source Khronos Slang for Metal (macOS) and Vulkan (Windows/Linux).
*/

#include "common.slang"

struct NegadoctorParams
{
  int width;
  int height;
  int in_stride;
  int out_stride;
  int engine;
  int is_color;
  int _pad0;
  int _pad1;
  float4 Dmin;
  float4 wb_high;
  float4 offset;
  float4 mat_r0;
  float4 mat_r1;
  float4 mat_r2;
  float exposure;
  float black;
  float gamma;
  float soft_clip;
  float soft_clip_comp;
  float red_tail_eps;
  float _reserved0;
  float highlight_desat;
};

[[vk::binding(0, 0)]] ConstantBuffer<NegadoctorParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> img_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> img_out : register(u2);

/* Physical Hurter-Driffield / Kodak Cineon S-curve carrier with non-zero linear shadow toe:
   w(u) = u^3.55 + 0.038 * u  (w(0) = 0, w(1) = 1.038)
   L0(u) = (1.6936416f * w) / (w + 0.720f)
   - L0(0.00) = 0.000 (pure black film border)
   - L0(0.11) = 0.011 (~10.5% sRGB: preserves deep tree shadow foliage detail without crushing to 0)
   - L0(0.50) = 0.200 (~48.4% sRGB: Kodak LAD mid-gray, preserving rich greens)
   - L0(0.75) = 0.583 (~78.9% sRGB: punchy upper midtones)
   - L0(1.00) = 1.000 with smooth S-shoulder above 1.0 */
inline float cineon_hd_base(float u)
{
  if(u <= 0.0f) return 0.0f;
  const float uc = min(u, 2.2f);
  const float w = safe_pow(uc, 3.55f) + 0.038f * uc;
  return (1.6936416f * w) / (w + 0.720f);
}

inline float4 cineon_hd_base4(float4 u)
{
  return float4(cineon_hd_base(u.x), cineon_hd_base(u.y), cineon_hd_base(u.z), 0.0f);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void negadoctor(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= p.width || y >= p.height) return;

  const float4 i = img_in[(uint)y * (uint)p.in_stride + (uint)x];

  /* In B&W film mode (is_color == 0), convert RGB scan transmittance to pure monochrome luminance
     before optical density conversion so tinted/stained film bases never produce blue/colored casts. */
  float4 clamped;
  if(p.is_color == 0)
  {
    const float Y_in = max(0.2126f * i.x + 0.7152f * i.y + 0.0722f * i.z, 2.3283064365386963e-10f);
    clamped = float4(Y_in, Y_in, Y_in, max(i.w, 2.3283064365386963e-10f));
  }
  else
  {
    clamped = max(i, float4(2.3283064365386963e-10f));
  }

  /* 1. Positive optical density above film base Dmin, with Epson >705nm deep-red
        Cyan-transparent spectral leakage compensation in high-density (overexposed) Red */
  float4 ratio = p.Dmin / clamped;
  if(p.is_color != 0 && p.red_tail_eps > 0.0f)
  {
    const float tR = clamped.x / max(p.Dmin.x, 1e-5f);
    if(tR < 1.0f)
    {
      const float om = 1.0f - tR;
      const float pull = (p.red_tail_eps * om * om) / (tR + 0.035f);
      ratio.x /= max(0.35f, 1.0f - pull);
    }
  }
  const float4 d_raw = dt_log10_4(ratio);

  /* 2. Epson broadband single-source RGB de-crosstalk & colored-coupler slope matrix */
  const float4 d_corr = float4(
    dot(p.mat_r0.xyz, d_raw.xyz),
    dot(p.mat_r1.xyz, d_raw.xyz),
    dot(p.mat_r2.xyz, d_raw.xyz),
    d_raw.w);

  float4 o;
  if(p.engine != 0)
  {
    /* 3a. Kodak Cineon + Direct Contrast & Exposure grading:
           - black < 0 clips shadow toe tighter; black > 0 opens shadow detail while keeping L=0 pure black
           - gamma pivots contrast directly around 0.200 LAD mid-gray with a single slider
           - exposure scales overall linear brightness */
    float4 u = p.wb_high * d_corr - p.offset;
    if(p.black < 0.0f)
      u = max(u + float4(0.22f * p.black), float4(0.0f));
    float4 L = cineon_hd_base4(u);
    const float pivot = 0.200f;
    L = float4(pivot) * safe_pow4s(L * (1.0f / pivot), p.gamma);
    if(p.black > 0.0f)
      L = L * (float4(1.0f) + float4(1.8f * p.black) * max(float4(1.0f) - L, float4(0.0f)));
    o = max(L * p.exposure, float4(0.0f));
  }
  else
  {
    /* 3b. Classic negadoctor virtual paper simulation */
    const float4 cde = -p.wb_high * d_corr + p.offset;
    const float4 pl = max(-(float4(p.exposure) * dt_exp10_4(cde) + float4(p.black)), float4(0.0f));
    o = safe_pow4s(pl, p.gamma);
  }

  /* 4. Highlight compression (65% hue-preserving max-norm + 35% per-channel in Cineon mode) */
  const float scc = max(p.soft_clip_comp, 1e-4f);
  const float4 sc4 = float4(p.soft_clip);
  const float4 scc4 = float4(scc);
  const float4 comp_ch_raw = sc4 + (float4(1.0f) - exp(-(o - sc4) / scc4)) * scc4;
  const float3 comp_ch = float3(
    o.x > p.soft_clip ? comp_ch_raw.x : o.x,
    o.y > p.soft_clip ? comp_ch_raw.y : o.y,
    o.z > p.soft_clip ? comp_ch_raw.z : o.z);

  if(p.engine != 0)
  {
    const float peak = max(o.x, max(o.y, o.z));
    float3 comp_norm = o.xyz;
    if(peak > p.soft_clip)
    {
      const float peak_c = p.soft_clip + (1.0f - exp(-(peak - p.soft_clip) / scc)) * scc;
      comp_norm = o.xyz * (peak_c / max(peak, 1e-6f));
    }
    o = float4(0.65f * comp_norm + 0.35f * comp_ch, i.w);
  }
  else
  {
    o = float4(comp_ch, i.w);
  }

  /* 5. C^2-smooth Hermite highlight clean-white roll-off (decoupled from 0.92 soft_clip in Cineon) */
  if(p.is_color != 0 && p.highlight_desat > 0.0f)
  {
    const float Y = 0.2126f * o.x + 0.7152f * o.y + 0.0722f * o.z;
    const float hi_start = (p.engine != 0) ? 0.45f : (0.62f * p.soft_clip);
    if(Y > hi_start)
    {
      const float hi_end = (p.engine != 0) ? 0.93f : (p.soft_clip + 0.72f * scc);
      const float hi_span = max(hi_end - hi_start, 1e-4f);
      const float uh = clamp((Y - hi_start) / hi_span, 0.0f, 1.0f);
      const float t = uh * uh * (3.0f - 2.0f * uh) * p.highlight_desat;
      o.x = lerp(o.x, Y, t);
      o.y = lerp(o.y, Y, t);
      o.z = lerp(o.z, Y, t);
    }
  }

  /* Guarantee strictly monochrome R==G==B output in B&W film mode */
  if(p.is_color == 0)
  {
    o.y = o.x;
    o.z = o.x;
  }

  img_out[(uint)y * (uint)p.out_stride + (uint)x] = o;
}

/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    irdust (iSRD-style Infrared Dust & Scratch Removal):
    1. Sub-pixel bilinear IR alignment (shift_x, shift_y) & Beer-Lambert Red->IR crosstalk removal
    2. Multi-scale background & Anti-Newton's-Ring symmetric interference fringe suppression
    3. Dual-threshold hysteresis & soft morphological dilation mask
    4. 8-directional edge-guided ray inpainting, masked harmonic diffusion & local film grain synthesis
*/

#include "common.slang"

struct IrDustParams
{
  int width;
  int height;
  int display_mode;     /* 0 = repaired image, 1 = red defect mask overlay, 2 = clean IR channel */
  int max_steps;        /* max ray-march steps in current ROI pixels */
  float shift_x;        /* sub-pixel IR X offset in current ROI pixels */
  float shift_y;        /* sub-pixel IR Y offset in current ROI pixels */
  float crosstalk_alpha;/* Beer-Lambert Red -> IR log crosstalk slope */
  float log_r_ref;      /* reference mean log(R) */
  float newton_weight;  /* 0..1 anti-Newton's-ring suppression */
  float thresh_high;    /* core defect log-density threshold */
  float thresh_low;     /* connected tail log-density threshold */
  float expand_radius;  /* morphological dilation radius in current ROI pixels */
  float grain_amount;   /* 0..1 film grain synthesis strength */
  int tile_x0;          /* global tile origin X for seamless grain */
  int tile_y0;          /* global tile origin Y for seamless grain */
  int dilate_axis;      /* 0 = horizontal, 1 = vertical */
  float shadow_protect; /* 0..1 dense reversal shadow detail protection */
};

[[vk::binding(0, 0)]] ConstantBuffer<IrDustParams> p : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> buf1 : register(t1);
[[vk::binding(2, 0)]] StructuredBuffer<float4> buf2 : register(t2);
[[vk::binding(3, 0)]] StructuredBuffer<float4> buf3 : register(t3);
[[vk::binding(4, 0)]] StructuredBuffer<float4> buf4 : register(t4);
[[vk::binding(5, 0)]] RWStructuredBuffer<float4> out1 : register(u5);

inline float sample_ir_bilinear(StructuredBuffer<float4> img, float fx, float fy, int w, int h)
{
  float cx = clamp(fx, 0.0f, float(w - 1));
  float cy = clamp(fy, 0.0f, float(h - 1));
  int x0 = int(floor(cx));
  int y0 = int(floor(cy));
  int x1 = min(x0 + 1, w - 1);
  int y1 = min(y0 + 1, h - 1);
  float tx = cx - float(x0);
  float ty = cy - float(y0);

  float v00 = img[uint(y0) * uint(w) + uint(x0)].w;
  float v10 = img[uint(y0) * uint(w) + uint(x1)].w;
  float v01 = img[uint(y1) * uint(w) + uint(x0)].w;
  float v11 = img[uint(y1) * uint(w) + uint(x1)].w;

  return lerp(lerp(v00, v10, tx), lerp(v01, v11, tx), ty);
}

inline float hash_u32_to_norm(uint n)
{
  n = (n ^ 61u) ^ (n >> 16u);
  n *= 9u;
  n = n ^ (n >> 4u);
  n *= 0x27d4eb2du;
  n = n ^ (n >> 15u);
  return float(n & 0x00FFFFFFu) * (1.0f / 16777215.0f);
}

/* Band-limited ~1.2px film-like Gaussian micro-grain per channel */
inline float3 film_grain_3c(int gx, int gy)
{
  float3 acc = float3(0.0f);
  const float wts[3] = { 0.25f, 0.50f, 0.25f };
  for(int dy = -1; dy <= 1; dy++)
  {
    for(int dx = -1; dx <= 1; dx++)
    {
      uint ux = uint(max(gx + dx, 0));
      uint uy = uint(max(gy + dy, 0));
      uint base = uy * 131071u + ux * 8191u;
      /* Approx zero-mean Gaussian from difference of two uniforms, rescaled for 3x3 filter norm */
      float n0 = hash_u32_to_norm(base + 17u) - hash_u32_to_norm(base + 53u);
      float n1 = hash_u32_to_norm(base + 97u) - hash_u32_to_norm(base + 193u);
      float n2 = hash_u32_to_norm(base + 389u) - hash_u32_to_norm(base + 769u);
      float wt = wts[dy + 1] * wts[dx + 1];
      acc += wt * float3(n0, n1, n2);
    }
  }
  /* Variance normalization so output has unit std-dev (~1.0 RMS) */
  return acc * 4.6f;
}

/* 1. Sub-pixel IR shift + Beer-Lambert Red->IR log crosstalk removal */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_prepare(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 pix = buf1[idx];
  const float ir_shifted = sample_ir_bilinear(buf1, float(x) + p.shift_x, float(y) + p.shift_y, p.width, p.height);

  const float log_ir = log(max(ir_shifted, 1.0e-4f));
  /* 5-tap cross PSF match on log(R) mirrors ~880nm IR optical/bilinear softening at sharp edges,
     preventing 1-px crosstalk overshoot slits along high-contrast red edges */
  const float lr_c = log(max(pix.x, 1.0e-4f));
  const float lr_l = log(max(buf1[uint(y) * uint(p.width) + uint(max(x - 1, 0))].x, 1.0e-4f));
  const float lr_r = log(max(buf1[uint(y) * uint(p.width) + uint(min(x + 1, p.width - 1))].x, 1.0e-4f));
  const float lr_u = log(max(buf1[uint(max(y - 1, 0)) * uint(p.width) + uint(x)].x, 1.0e-4f));
  const float lr_d = log(max(buf1[uint(min(y + 1, p.height - 1)) * uint(p.width) + uint(x)].x, 1.0e-4f));
  const float log_r = 0.50f * lr_c + 0.125f * (lr_l + lr_r + lr_u + lr_d);
  const float log_ir_clean = log_ir - p.crosstalk_alpha * (log_r - p.log_r_ref);
  const float ir_vis = clamp(exp(log_ir_clean), 0.0f, 1.5f);
  const float luma = 0.2126f * pix.x + 0.7152f * pix.y + 0.0722f * pix.z;

  out1[idx] = float4(log_ir_clean, log_ir_clean, ir_vis, luma);
}

/* 2. Compute positive interference crest energy & raw dust optical-density dip */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_newton_prep(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 feat     = buf1[idx];
  const float4 ir_tiny  = buf2[idx];
  const float4 bg_med   = buf3[idx];
  const float4 bg_broad = buf4[idx];

  /* Use pure broad background so wide out-of-focus dust blobs never sink their own baseline */
  const float l_bg = bg_broad.x;
  /* Noise-deadzoned positive interference crest: ignores +/-1% scanner IR noise, catches Newton's rings */
  const float pos_crest = max(0.0f, (ir_tiny.x - bg_broad.x) - 0.012f);
  /* Keep 90% unblurred feat.x so 1-px thin curved hairs keep full optical-density dip */
  const float l_sig = 0.90f * feat.x + 0.10f * ir_tiny.x;
  const float d_raw = max(0.0f, l_bg - l_sig);

  out1[idx] = float4(pos_crest, d_raw, feat.z, feat.w);
}

/* 3. Cancel symmetric Newton's ring troughs & compute core + candidate hysteresis masks */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_mask_seed(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 nr_buf   = buf1[idx];
  const float4 ring_env = buf2[idx];

  const float luma = nr_buf.w;
  /* Dense reversal shadow & dark-ridge protection (e.g. RVP/Velvia dark towers & mountain ridges):
     when RGB is dark (< 0.18), smoothly raise effective threshold to reject residual dye crosstalk */
  const float dark_factor = 1.0f - smoothstep(0.01f, 0.18f, luma);
  const float shadow_pen = p.shadow_protect * 0.42f * dark_factor;
  const float d_clean = max(0.0f, nr_buf.y - (4.5f * p.newton_weight) * ring_env.x - shadow_pen);
  const float m_core = smoothstep(p.thresh_high * 0.85f, p.thresh_high * 1.15f, d_clean);
  const float m_cand = smoothstep(p.thresh_low * 0.85f, max(p.thresh_high, p.thresh_low * 1.05f), d_clean);

  out1[idx] = float4(m_core, m_cand, nr_buf.z, d_clean);
}

/* 4. Connected 5x5 hysteresis propagation for faint hair & scratch tails */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_hysteresis(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 cur = buf1[idx];
  float m = cur.x;
  const float cand = cur.y;

  if(cand > 1.0e-3f && m < cand)
  {
    float nbr_max = 0.0f;
    for(int dy = -2; dy <= 2; dy++)
    {
      int ny = clamp(y + dy, 0, p.height - 1);
      for(int dx = -2; dx <= 2; dx++)
      {
        int nx = clamp(x + dx, 0, p.width - 1);
        nbr_max = max(nbr_max, buf1[uint(ny) * uint(p.width) + uint(nx)].x);
      }
    }
    if(nbr_max > 0.20f)
      m = max(m, cand * min(1.0f, nbr_max * 1.25f));
  }

  out1[idx] = float4(m, cand, cur.z, cur.w);
}

/* 5. Separable soft morphological dilation & feathering */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_dilate(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 cur = buf1[idx];
  const float r = p.expand_radius;
  if(r <= 0.05f)
  {
    out1[idx] = cur;
    return;
  }

  const int irad = min(int(ceil(r + 1.0f)), 16);
  float best = cur.x;
  for(int k = -irad; k <= irad; k++)
  {
    int nx = (p.dilate_axis == 0) ? clamp(x + k, 0, p.width - 1) : x;
    int ny = (p.dilate_axis == 1) ? clamp(y + k, 0, p.height - 1) : y;
    float mv = buf1[uint(ny) * uint(p.width) + uint(nx)].x;
    float dist = abs(float(k));
    float falloff = clamp(1.0f - max(0.0f, dist - r + 0.65f) / 1.15f, 0.0f, 1.0f);
    best = max(best, mv * falloff);
  }

  out1[idx] = float4(best, cur.y, cur.z, cur.w);
}

/* 6. 8-Directional Edge-Guided Ray Inpainting + local grain RMS estimation */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_inpaint_rays(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float3 orig_rgb = buf1[idx].xyz;
  const float4 mdata = buf2[idx];
  const float m = clipf(mdata.x);

  /* Preview modes: 2 = clean IR channel, 1 = red defect highlight overlay (PASSTHRU display-encoded) */
  if(p.display_mode == 2)
  {
    float v = sqrt(clamp(mdata.z, 0.0f, 1.0f));
    out1[idx] = float4(v, v, v, 0.0f);
    return;
  }
  if(p.display_mode == 1)
  {
    float alpha = clamp(m * 0.88f, 0.0f, 0.88f);
    float3 bg = sqrt(clamp(orig_rgb, float3(0.0f), float3(1.0f))) * 0.75f;
    float3 mark = float3(1.0f, 0.05f, 0.12f);
    out1[idx] = float4(lerp(bg, mark, alpha), 0.0f);
    return;
  }

  if(m <= 1.0e-4f)
  {
    out1[idx] = float4(orig_rgb, 0.0f);
    return;
  }

  const int dirs_x[8] = { 1, 0, 1,  1, 2, 1,  2, -1 };
  const int dirs_y[8] = { 0, 1, 1, -1, 1, 2, -1,  2 };
  const float dir_len[8] = { 1.0f, 1.0f, 1.41421356f, 1.41421356f,
                             2.23606798f, 2.23606798f, 2.23606798f, 2.23606798f };

  const int max_s = max(p.max_steps, 4);
  float3 sum_rgb = float3(0.0f);
  float sum_w = 0.0f;

  float3 grain_mean = float3(0.0f);
  float3 grain_m2 = float3(0.0f);
  float grain_cnt = 0.0f;

  float3 fallback_rgb = float3(0.0f);
  float fallback_w = 0.0f;

  for(int d = 0; d < 8; d++)
  {
    const int dx = dirs_x[d];
    const int dy = dirs_y[d];
    const float ulen = dir_len[d];
    const int lim = max(2, int(float(max_s) / ulen + 0.5f));

    bool found_p = false;
    float3 cp = orig_rgb;
    float dp = float(max_s);
    float wp_clean = 0.0f;

    for(int s = 1; s <= lim; s++)
    {
      int nx = x + dx * s;
      int ny = y + dy * s;
      if(nx < 0 || ny < 0 || nx >= p.width || ny >= p.height) break;
      uint nidx = uint(ny) * uint(p.width) + uint(nx);
      float nm = buf2[nidx].x;
      float3 nc = buf1[nidx].xyz;
      if(nm < 0.85f)
      {
        float fw = (1.0f - nm) / (float(s) * ulen);
        fallback_rgb += nc * fw;
        fallback_w += fw;
      }
      if(nm < 0.15f)
      {
        found_p = true;
        cp = nc;
        dp = float(s) * ulen;
        wp_clean = 1.0f - nm;
        break;
      }
    }

    bool found_n = false;
    float3 cn = orig_rgb;
    float dn = float(max_s);
    float wn_clean = 0.0f;

    for(int s = 1; s <= lim; s++)
    {
      int nx = x - dx * s;
      int ny = y - dy * s;
      if(nx < 0 || ny < 0 || nx >= p.width || ny >= p.height) break;
      uint nidx = uint(ny) * uint(p.width) + uint(nx);
      float nm = buf2[nidx].x;
      float3 nc = buf1[nidx].xyz;
      if(nm < 0.85f)
      {
        float fw = (1.0f - nm) / (float(s) * ulen);
        fallback_rgb += nc * fw;
        fallback_w += fw;
      }
      if(nm < 0.15f)
      {
        found_n = true;
        cn = nc;
        dn = float(s) * ulen;
        wn_clean = 1.0f - nm;
        break;
      }
    }

    if(found_p && found_n)
    {
      float span = dp + dn;
      float3 interp = (dn * cp + dp * cn) / max(span, 1.0e-4f);
      float3 diff = cp - cn;
      float3 avg  = 0.5f * (cp + cn);
      float rel_diff2 = dot(diff, diff) / (dot(avg, avg) + 1.0e-4f);
      /* Directions aligned with edges have tiny rel_diff2 -> quartic Cauchy weight preserves razor-sharp edges */
      float edge_cost = rel_diff2 + 1.0e-3f;
      float w = (wp_clean * wn_clean) / (span * sqrt(span) * edge_cost * edge_cost);
      sum_rgb += interp * w;
      sum_w += w;

      /* Welford online variance across clean anchor samples for local film grain matching */
      grain_cnt += 1.0f;
      float3 delta1 = cp - grain_mean;
      grain_mean += delta1 / grain_cnt;
      grain_m2 += delta1 * (cp - grain_mean);

      grain_cnt += 1.0f;
      float3 delta2 = cn - grain_mean;
      grain_mean += delta2 / grain_cnt;
      grain_m2 += delta2 * (cn - grain_mean);
    }
    else if(found_p)
    {
      float w = (0.15f * wp_clean) / (dp * dp + 1.0f);
      sum_rgb += cp * w;
      sum_w += w;
    }
    else if(found_n)
    {
      float w = (0.15f * wn_clean) / (dn * dn + 1.0f);
      sum_rgb += cn * w;
      sum_w += w;
    }
  }

  float3 repaired = orig_rgb;
  if(sum_w > 1.0e-12f)
    repaired = sum_rgb / sum_w;
  else if(fallback_w > 1.0e-12f)
    repaired = fallback_rgb / fallback_w;

  float grain_rms = 0.0f;
  if(grain_cnt >= 4.0f)
  {
    float3 var = max(grain_m2 / (grain_cnt - 1.0f), float3(0.0f));
    /* Clamp variance to micro-grain regime so real macro edges don't inject huge noise */
    float luma_std = sqrt(0.2126f * var.x + 0.7152f * var.y + 0.0722f * var.z);
    float luma_ref = max(0.2126f * repaired.x + 0.7152f * repaired.y + 0.0722f * repaired.z, 1.0e-3f);
    grain_rms = min(luma_std, 0.045f * luma_ref);
  }

  out1[idx] = float4(repaired, grain_rms);
}

/* 7. Masked 3x3 harmonic diffusion pass to eliminate ray micro-streaks inside wide defects */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_harmonic_smooth(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 cur = buf1[idx];
  if(p.display_mode != 0)
  {
    out1[idx] = cur;
    return;
  }

  const float m = buf2[idx].x;
  if(m <= 0.05f)
  {
    out1[idx] = cur;
    return;
  }

  const float k_w[3] = { 0.5f, 1.0f, 0.5f };
  const float3 center_rgb = cur.xyz;
  const float inv_sigma_r2 = 1.0f / (0.012f * (dot(center_rgb, center_rgb) + 1.0e-4f));
  float3 acc = float3(0.0f);
  float wsum = 0.0f;
  for(int dy = -1; dy <= 1; dy++)
  {
    int ny = clamp(y + dy, 0, p.height - 1);
    for(int dx = -1; dx <= 1; dx++)
    {
      int nx = clamp(x + dx, 0, p.width - 1);
      float3 s_rgb = buf1[uint(ny) * uint(p.width) + uint(nx)].xyz;
      float3 d_rgb = s_rgb - center_rgb;
      float rw = (dx == 0 && dy == 0) ? 1.0f : exp(-dot(d_rgb, d_rgb) * inv_sigma_r2);
      float wt = k_w[dy + 1] * k_w[dx + 1] * rw;
      acc += wt * s_rgb;
      wsum += wt;
    }
  }
  float3 sm = acc / wsum;
  out1[idx] = float4(lerp(cur.xyz, sm, 0.65f * clipf(m)), cur.w);
}

/* 8. Final blend with variance-preserving real film patch-grain transfer & clean w = 0.0 output */
[shader("compute")]
[numthreads(16, 16, 1)]
void irdust_finalize(uint3 tid : SV_DispatchThreadID)
{
  const int x = int(tid.x);
  const int y = int(tid.y);
  if(x >= p.width || y >= p.height) return;

  const uint idx = uint(y) * uint(p.width) + uint(x);
  const float4 rep = buf1[idx];
  if(p.display_mode != 0)
  {
    out1[idx] = float4(rep.xyz, 0.0f);
    return;
  }

  const float3 orig_rgb = buf2[idx].xyz;
  const float m = clipf(buf3[idx].x);
  if(m <= 1.0e-4f)
  {
    out1[idx] = float4(orig_rgb, 0.0f);
    return;
  }

  float3 final_rep = rep.xyz;
  if(p.grain_amount > 1.0e-3f)
  {
    /* Sample real high-pass film grain (exact dye-cloud size, R/G/B grain color & scanner PSF)
       from coherent clean donor offsets outside the defect, blended with L2 variance preservation */
    const int D = max(14, min(p.max_steps + 4, 48));
    const int ox_arr[8] = {  D, -D,  0,  0,  D, -D,  D, -D };
    const int oy_arr[8] = {  0,  0,  D, -D,  D, -D, -D,  D };
    const float inv_color_tol = 1.0f / (0.045f * (dot(rep.xyz, rep.xyz) + 2.0e-3f));

    float3 sum_grain = float3(0.0f);
    float sum_w2 = 0.0f;
    float sum_w  = 0.0f;

    for(int k = 0; k < 8; k++)
    {
      const int sx = x + ox_arr[k];
      const int sy = y + oy_arr[k];
      if(sx < 4 || sy < 4 || sx >= p.width - 4 || sy >= p.height - 4) continue;

      const uint sidx = uint(sy) * uint(p.width) + uint(sx);
      if(buf3[sidx].x > 0.05f) continue;

      /* Verify donor 5x5 neighborhood is also defect-free and compute 9x9 strided local mean
         so chunky 3-5 px 6400-dpi film dye clouds stay 100% intact in the high-pass residual */
      float3 mean_rgb = float3(0.0f);
      float m_cnt = 0.0f;
      bool clean_patch = true;
      for(int dy = -4; dy <= 4; dy += 2)
      {
        for(int dx = -4; dx <= 4; dx += 2)
        {
          const uint nidx = uint(sy + dy) * uint(p.width) + uint(sx + dx);
          if(buf3[nidx].x > 0.10f)
          {
            clean_patch = false;
            break;
          }
          mean_rgb += buf2[nidx].xyz;
          m_cnt += 1.0f;
        }
        if(!clean_patch) break;
      }
      if(!clean_patch || m_cnt < 1.0f) continue;

      mean_rgb /= m_cnt;
      const float3 donor_rgb = buf2[sidx].xyz;
      const float3 real_grain = donor_rgb - mean_rgb;
      const float3 cdiff = mean_rgb - rep.xyz;
      /* Prefer donor patches with matching local brightness/color (e.g. sky->sky, shadow->shadow) */
      const float w = exp(-dot(cdiff, cdiff) * inv_color_tol) + 1.0e-3f;

      sum_grain += w * real_grain;
      sum_w     += w;
      sum_w2    += w * w;
    }

    if(sum_w > 1.0e-4f && sum_w2 > 1.0e-8f)
    {
      /* L2 normalization (1 / sqrt(sum w^2)) preserves exact native film grain RMS! */
      const float3 transferred_grain = sum_grain / sqrt(sum_w2);
      final_rep = max(float3(0.0f), final_rep + transferred_grain * p.grain_amount);
    }
    else if(rep.w > 0.0f)
    {
      /* Fallback if near border and all 8 donor patches hit defects */
      const float3 g = film_grain_3c(p.tile_x0 + x, p.tile_y0 + y);
      final_rep = max(float3(0.0f), final_rep + g * (p.grain_amount * rep.w));
    }
  }

  out1[idx] = float4(lerp(orig_rgb, final_rep, m), 0.0f);
}

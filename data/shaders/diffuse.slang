/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    diffuse ("Diffuse or Sharpen"): À-trous B-spline wavelets + 4th-order anisotropic PDE solver.
    Exact port of darktable data/kernels/bspline.cl + data/kernels/diffuse.cl -> Khronos Slang.
*/

#include "common.slang"

struct BsplineParams
{
  int width;
  int height;
  int stride;
  int mult;
};

[[vk::binding(0, 0)]] ConstantBuffer<BsplineParams> pb : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> buf_in : register(t1);
[[vk::binding(2, 0)]] RWStructuredBuffer<float4> buf_out : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float4> buf_detail : register(t3);
[[vk::binding(4, 0)]] RWStructuredBuffer<float4> buf_hf : register(u4);

static const float BSPLINE_W[5] = { 1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f };

[shader("compute")]
[numthreads(16, 16, 1)]
void blur_2D_Bspline_horizontal(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pb.width || y >= pb.height) return;

  float4 acc = float4(0.0f);
  [unroll]
  for(int ii = 0; ii < 5; ii++)
  {
    const int xx = clamp(pb.mult * (ii - 2) + x, 0, pb.width - 1);
    acc += BSPLINE_W[ii] * buf_in[(uint)y * (uint)pb.stride + (uint)xx];
  }
  buf_out[(uint)y * (uint)pb.stride + (uint)x] = max(acc, float4(0.0f));
}

[shader("compute")]
[numthreads(16, 16, 1)]
void blur_2D_Bspline_vertical(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pb.width || y >= pb.height) return;

  float4 acc = float4(0.0f);
  [unroll]
  for(int jj = 0; jj < 5; jj++)
  {
    const int yy = clamp(pb.mult * (jj - 2) + y, 0, pb.height - 1);
    acc += BSPLINE_W[jj] * buf_in[(uint)yy * (uint)pb.stride + (uint)x];
  }
  buf_out[(uint)y * (uint)pb.stride + (uint)x] = max(acc, float4(0.0f));
}

[shader("compute")]
[numthreads(16, 16, 1)]
void blur_2D_Bspline_vertical_detail(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pb.width || y >= pb.height) return;

  float4 acc = float4(0.0f);
  [unroll]
  for(int jj = 0; jj < 5; jj++)
  {
    const int yy = clamp(pb.mult * (jj - 2) + y, 0, pb.height - 1);
    acc += BSPLINE_W[jj] * buf_in[(uint)yy * (uint)pb.stride + (uint)x];
  }
  const float4 lf = max(acc, float4(0.0f));
  const uint idx = (uint)y * (uint)pb.stride + (uint)x;
  buf_out[idx] = lf;
  buf_hf[idx] = buf_detail[idx] - lf;
}

/* Diffuse PDE solver */
struct DiffusePdeParams
{
  int width;
  int height;
  int stride;
  int has_mask;
  float4 anisotropy;
  int4 isotropy_type;
  float regularization;
  float variance_threshold;
  float current_radius_square;
  int mult;
  float4 ABCD;
  float strength;
  float3 _pad;
};

[[vk::binding(0, 0)]] ConstantBuffer<DiffusePdeParams> pd : register(b0);
[[vk::binding(1, 0)]] StructuredBuffer<float4> tex_HF : register(t1);
[[vk::binding(2, 0)]] StructuredBuffer<float4> tex_LF : register(t2);
[[vk::binding(3, 0)]] StructuredBuffer<uint> tex_mask : register(t3);
[[vk::binding(4, 0)]] RWStructuredBuffer<float4> tex_out : register(u4);

inline void find_gradient(float4 pixels[9], out float4 xy[2])
{
  xy[0] = (pixels[7] - pixels[1]) * 0.5f;
  xy[1] = (pixels[5] - pixels[3]) * 0.5f;
}

inline void build_aniso_matrix(float4 a00, float4 a01, float4 a11, out float4 kern[9])
{
  const float4 b11 = a01 * 0.5f;
  const float4 b13 = -b11;
  const float4 b22 = -2.0f * (a00 + a11);
  kern[0] = b11; kern[1] = a11; kern[2] = b13;
  kern[3] = a00; kern[4] = b22; kern[5] = a00;
  kern[6] = b13; kern[7] = a11; kern[8] = b11;
}

inline void compute_kern(float4 c2, float4 cs, float4 c_sq, float4 s_sq, int itype, out float4 kern[9])
{
  if(itype == 1) /* DT_ISOTROPY_ISOPHOTE */
  {
    float4 a00 = c_sq + c2 * s_sq;
    float4 a11 = c2 * c_sq + s_sq;
    float4 a01 = (c2 - 1.0f) * cs;
    build_aniso_matrix(a00, a01, a11, kern);
  }
  else if(itype == 2) /* DT_ISOTROPY_GRADIENT */
  {
    float4 a00 = c2 * c_sq + s_sq;
    float4 a11 = c_sq + c2 * s_sq;
    float4 a01 = (1.0f - c2) * cs;
    build_aniso_matrix(a00, a01, a11, kern);
  }
  else /* DT_ISOTROPY_ISOTROPE */
  {
    kern[0] = float4(0.25f); kern[1] = float4(0.5f);  kern[2] = float4(0.25f);
    kern[3] = float4(0.5f);  kern[4] = float4(-3.0f); kern[5] = float4(0.5f);
    kern[6] = float4(0.25f); kern[7] = float4(0.5f);  kern[8] = float4(0.25f);
  }
}

[shader("compute")]
[numthreads(16, 16, 1)]
void diffuse_pde(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pd.width || y >= pd.height) return;

  const uint idx = (uint)y * (uint)pd.stride + (uint)x;
  const uint opacity = (pd.has_mask != 0) ? tex_mask[idx] : 1u;

  float4 out_pix;
  if(opacity != 0u)
  {
    const float reg_factor = pd.regularization * pd.current_radius_square / 9.0f;

    const int jn[3] = { clamp(x - pd.mult, 0, pd.width - 1), x, clamp(x + pd.mult, 0, pd.width - 1) };
    const int in_[3] = { clamp(y - pd.mult, 0, pd.height - 1), y, clamp(y + pd.mult, 0, pd.height - 1) };

    float4 nHF[9];
    float4 nLF[9];
    [unroll]
    for(int ii = 0; ii < 3; ii++)
    {
      [unroll]
      for(int jj = 0; jj < 3; jj++)
      {
        const uint nidx = (uint)in_[jj] * (uint)pd.stride + (uint)jn[ii];
        nHF[3 * ii + jj] = tex_HF[nidx];
        nLF[3 * ii + jj] = tex_LF[nidx];
      }
    }

    float4 grad[2];
    float4 lapl[2];
    find_gradient(nLF, grad);
    find_gradient(nHF, lapl);

    const float4 mag_g = dt_hypot4(grad[0], grad[1]);
    grad[0] = select(mag_g != float4(0.0f), grad[0] / max(mag_g, float4(DT_FLT_MIN)), float4(1.0f));
    grad[1] = select(mag_g != float4(0.0f), grad[1] / max(mag_g, float4(DT_FLT_MIN)), float4(0.0f));

    const float4 mag_l = dt_hypot4(lapl[0], lapl[1]);
    lapl[0] = select(mag_l != float4(0.0f), lapl[0] / max(mag_l, float4(DT_FLT_MIN)), float4(1.0f));
    lapl[1] = select(mag_l != float4(0.0f), lapl[1] / max(mag_l, float4(DT_FLT_MIN)), float4(0.0f));

    const float4 c2_0 = exp(-mag_g * pd.anisotropy.x);
    const float4 c2_1 = exp(-mag_l * pd.anisotropy.y);
    const float4 c2_2 = exp(-mag_g * pd.anisotropy.z);
    const float4 c2_3 = exp(-mag_l * pd.anisotropy.w);

    float4 k0[9], k1[9], k2[9], k3[9];
    compute_kern(c2_0, grad[0] * grad[1], grad[0] * grad[0], grad[1] * grad[1], pd.isotropy_type.x, k0);
    compute_kern(c2_1, lapl[0] * lapl[1], lapl[0] * lapl[0], lapl[1] * lapl[1], pd.isotropy_type.y, k1);
    compute_kern(c2_2, grad[0] * grad[1], grad[0] * grad[0], grad[1] * grad[1], pd.isotropy_type.z, k2);
    compute_kern(c2_3, lapl[0] * lapl[1], lapl[0] * lapl[0], lapl[1] * lapl[1], pd.isotropy_type.w, k3);

    float4 d0 = float4(0.0f), d1 = float4(0.0f), d2 = float4(0.0f), d3 = float4(0.0f);
    float4 variance = float4(0.0f);
    [unroll]
    for(int k = 0; k < 9; k++)
    {
      d0 += k0[k] * nLF[k];
      d1 += k1[k] * nLF[k];
      d2 += k2[k] * nHF[k];
      d3 += k3[k] * nHF[k];
      variance += nHF[k] * nHF[k];
    }

    variance = float4(pd.variance_threshold) + variance * reg_factor;
    float4 acc = d0 * pd.ABCD.x + d1 * pd.ABCD.y + d2 * pd.ABCD.z + d3 * pd.ABCD.w;
    const float4 hf = tex_HF[idx];
    const float4 lf = tex_LF[idx];
    acc = hf * pd.strength + acc / variance;
    out_pix = max(acc + lf, float4(0.0f));
    out_pix.w = lf.w;
  }
  else
  {
    out_pix = tex_HF[idx] + tex_LF[idx];
  }

  tex_out[idx] = out_pix;
}

struct BuildMaskParams
{
  int width;
  int height;
  int stride;
  float threshold;
};

[[vk::binding(0, 0)]] ConstantBuffer<BuildMaskParams> pm : register(b0);
[[vk::binding(5, 0)]] RWStructuredBuffer<uint> mask_out : register(u5);

[shader("compute")]
[numthreads(16, 16, 1)]
void build_mask(uint3 tid : SV_DispatchThreadID)
{
  const int x = (int)tid.x;
  const int y = (int)tid.y;
  if(x >= pm.width || y >= pm.height) return;

  const uint idx = (uint)y * (uint)pm.stride + (uint)x;
  const float4 pix = buf_in[idx];
  mask_out[idx] = (pix.x > pm.threshold || pix.y > pm.threshold || pix.z > pm.threshold) ? 1u : 0u;
}

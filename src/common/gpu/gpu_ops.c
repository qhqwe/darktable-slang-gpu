/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    Host dispatch implementations for Slang-compiled film pipeline operators.
*/

#include "gpu_ops.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

dt_gpu_status_t dt_gpu_op_rawprepare_4f(dt_gpu_ctx_t *ctx,
                                        dt_gpu_image_t *in_img,
                                        dt_gpu_image_t *out_img,
                                        const dt_gpu_rawprepare_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "rawprepare", "rawprepare_4f");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_rawprepare_params_t p = *params;
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_rawprepare_4u16(dt_gpu_ctx_t *ctx,
                                          dt_gpu_buffer_t *in_u16_buf,
                                          dt_gpu_image_t *out_img,
                                          const dt_gpu_rawprepare_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "rawprepare", "rawprepare_4u16");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_rawprepare_params_t p = *params;
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.is_u16_input = 1;

  const dt_gpu_binding_t b[2] = {
    { 2, out_img->buffer, 0 },
    { 3, in_u16_buf, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_exposure(dt_gpu_ctx_t *ctx,
                                   dt_gpu_image_t *in_img,
                                   dt_gpu_image_t *out_img,
                                   float black,
                                   float scale)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "exposure", "exposure");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_exposure_params_t p = { 0 };
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.black = black;
  p.scale = scale;

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_colorin_clut(dt_gpu_ctx_t *ctx,
                                       dt_gpu_image_t *in_img,
                                       dt_gpu_image_t *out_img,
                                       dt_gpu_buffer_t *clut_buf,
                                       int32_t level,
                                       const float corr[4])
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "colorin", "colorin_clut");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_colorin_clut_params_t p = { 0 };
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.level = level;
  for(int i = 0; i < 4; i++) p.corr[i] = corr ? corr[i] : 1.0f;

  const dt_gpu_binding_t b[3] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
    { 3, clut_buf, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 3);
}

dt_gpu_status_t dt_gpu_op_colorout_clut(dt_gpu_ctx_t *ctx,
                                        dt_gpu_image_t *in_img,
                                        dt_gpu_image_t *out_img,
                                        dt_gpu_buffer_t *clut_buf,
                                        int32_t level,
                                        bool clip,
                                        bool input_is_rgb)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "colorout", "colorout_clut");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_colorout_clut_params_t p = { 0 };
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.level = level;
  p.clip = clip ? 1 : 0;
  p.input_is_rgb = input_is_rgb ? 1 : 0;

  const dt_gpu_binding_t b[3] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
    { 3, clut_buf, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 3);
}

dt_gpu_status_t dt_gpu_op_negadoctor(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const dt_gpu_negadoctor_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "negadoctor", "negadoctor");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_negadoctor_params_t p = *params;
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

typedef struct _sharpen_blur_ubo_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t rad, _p0, _p1, _p2;
} _sharpen_blur_ubo_t;

typedef struct _sharpen_mix_ubo_t
{
  int32_t width, height, in_stride, out_stride;
  float sharpen, thrs;
  int32_t rad, _pad;
} _sharpen_mix_ubo_t;

dt_gpu_status_t dt_gpu_op_sharpen(dt_gpu_ctx_t *ctx,
                                  dt_gpu_image_t *in_img,
                                  dt_gpu_image_t *out_img,
                                  dt_gpu_image_t *scratch_a,
                                  dt_gpu_image_t *scratch_b,
                                  const dt_gpu_sharpen_params_t *params)
{
  dt_gpu_kernel_t *kh = dt_gpu_kernel_load(ctx, "sharpen", "sharpen_hblur");
  dt_gpu_kernel_t *kv = dt_gpu_kernel_load(ctx, "sharpen", "sharpen_vblur");
  dt_gpu_kernel_t *km = dt_gpu_kernel_load(ctx, "sharpen", "sharpen_mix");
  if(!kh || !kv || !km) return DT_GPU_ERR_SHADER_LOAD;

  int32_t rad = (int32_t)ceilf(2.5f * params->radius);
  if(rad < 1) rad = 1;
  if(rad > 64) rad = 64;
  const int32_t mat_len = 2 * rad + 1;

  float *weights = (float *)calloc((size_t)mat_len, sizeof(float));
  if(!weights) return DT_GPU_ERR_OOM;

  const float sigma2 = 2.0f * params->radius * params->radius;
  float wsum = 0.0f;
  for(int i = -rad; i <= rad; i++)
  {
    float w = expf(-(float)(i * i) / (sigma2 > 1e-6f ? sigma2 : 1e-6f));
    weights[rad + i] = w;
    wsum += w;
  }
  for(int i = 0; i < mat_len; i++) weights[i] /= wsum;

  dt_gpu_buffer_t *wbuf = dt_gpu_buffer_alloc(ctx, (size_t)mat_len * sizeof(float), DT_GPU_MEM_HOST_SHARED);
  if(!wbuf)
  {
    free(weights);
    return DT_GPU_ERR_OOM;
  }
  dt_gpu_buffer_upload(ctx, wbuf, weights, (size_t)mat_len * sizeof(float), 0);
  free(weights);

  _sharpen_blur_ubo_t pb = {
    (int32_t)out_img->width, (int32_t)out_img->height,
    (int32_t)in_img->stride_pixels, (int32_t)scratch_a->stride_pixels,
    rad, 0, 0, 0
  };
  const dt_gpu_binding_t bh[3] = {
    { 1, in_img->buffer, 0 },
    { 2, scratch_a->buffer, 0 },
    { 3, wbuf, 0 },
  };
  dt_gpu_status_t st = dt_gpu_dispatch_2d(ctx, kh, out_img->width, out_img->height, 16, 16, &pb, sizeof(pb), bh, 3);
  if(st != DT_GPU_OK) goto done;

  pb.in_stride = (int32_t)scratch_a->stride_pixels;
  pb.out_stride = (int32_t)scratch_b->stride_pixels;
  const dt_gpu_binding_t bv[3] = {
    { 1, scratch_a->buffer, 0 },
    { 2, scratch_b->buffer, 0 },
    { 3, wbuf, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, kv, out_img->width, out_img->height, 16, 16, &pb, sizeof(pb), bv, 3);
  if(st != DT_GPU_OK) goto done;

  _sharpen_mix_ubo_t pm = {
    (int32_t)out_img->width, (int32_t)out_img->height,
    (int32_t)in_img->stride_pixels, (int32_t)out_img->stride_pixels,
    params->amount, params->threshold, rad, 0
  };
  const dt_gpu_binding_t bm[3] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
    { 4, scratch_b->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, km, out_img->width, out_img->height, 16, 16, &pm, sizeof(pm), bm, 3);

done:
  /* Synchronize before freeing temporary weight buffer if caller is not keeping it alive */
  dt_gpu_sync(ctx);
  dt_gpu_buffer_free(ctx, wbuf);
  return st;
}

typedef struct _bspline_ubo_t
{
  int32_t width, height, stride, mult;
} _bspline_ubo_t;

typedef struct _diffuse_pde_ubo_t
{
  int32_t width, height, stride, has_mask;
  float anisotropy[4];
  int32_t isotropy_type[4];
  float regularization;
  float variance_threshold;
  float current_radius_square;
  int32_t mult;
  float ABCD[4];
  float strength;
  float _pad[3];
} _diffuse_pde_ubo_t;

dt_gpu_status_t dt_gpu_op_diffuse(dt_gpu_ctx_t *ctx,
                                  dt_gpu_image_t *in_img,
                                  dt_gpu_image_t *out_img,
                                  dt_gpu_image_t *scratch_hf,
                                  dt_gpu_image_t *scratch_lf,
                                  dt_gpu_image_t *scratch_tmp,
                                  const dt_gpu_diffuse_params_t *params)
{
  dt_gpu_kernel_t *k_bh = dt_gpu_kernel_load(ctx, "diffuse", "blur_2D_Bspline_horizontal");
  dt_gpu_kernel_t *k_bvd = dt_gpu_kernel_load(ctx, "diffuse", "blur_2D_Bspline_vertical_detail");
  dt_gpu_kernel_t *k_pde = dt_gpu_kernel_load(ctx, "diffuse", "diffuse_pde");
  if(!k_bh || !k_bvd || !k_pde) return DT_GPU_ERR_SHADER_LOAD;

  /* Dummy 1-uint mask buffer for unmasked execution */
  dt_gpu_buffer_t *dummy_mask = dt_gpu_buffer_alloc(ctx, 16, DT_GPU_MEM_HOST_SHARED);
  if(!dummy_mask) return DT_GPU_ERR_OOM;

  const int32_t iters = params->iterations > 0 ? params->iterations : 1;
  dt_gpu_image_t *cur_in = in_img;
  dt_gpu_image_t *cur_out = out_img;
  dt_gpu_status_t st = DT_GPU_OK;

  for(int32_t it = 0; it < iters; it++)
  {
    const int32_t mult = 1 << (it % 4);
    const float radius = (float)(params->radius_center > 0 ? params->radius_center : 1) * (float)mult;

    /* 1. Horizontal B-spline blur: cur_in -> scratch_tmp */
    _bspline_ubo_t pb = { (int32_t)out_img->width, (int32_t)out_img->height, (int32_t)cur_in->stride_pixels, mult };
    const dt_gpu_binding_t b1[2] = {
      { 1, cur_in->buffer, 0 },
      { 2, scratch_tmp->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_bh, out_img->width, out_img->height, 16, 16, &pb, sizeof(pb), b1, 2);
    if(st != DT_GPU_OK) break;

    /* 2. Fused vertical B-spline + HF detail extraction: scratch_tmp + cur_in -> scratch_lf & scratch_hf */
    const dt_gpu_binding_t b2[4] = {
      { 1, scratch_tmp->buffer, 0 },
      { 2, scratch_lf->buffer, 0 },
      { 3, cur_in->buffer, 0 },
      { 4, scratch_hf->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_bvd, out_img->width, out_img->height, 16, 16, &pb, sizeof(pb), b2, 4);
    if(st != DT_GPU_OK) break;

    /* 3. Anisotropic 4th-order PDE update: scratch_hf + scratch_lf -> cur_out */
    _diffuse_pde_ubo_t pd = { 0 };
    pd.width = (int32_t)out_img->width;
    pd.height = (int32_t)out_img->height;
    pd.stride = (int32_t)out_img->stride_pixels;
    pd.has_mask = 0;
    memcpy(pd.anisotropy, params->anisotropy, sizeof(pd.anisotropy));
    memcpy(pd.isotropy_type, params->isotropy_type, sizeof(pd.isotropy_type));
    pd.regularization = params->regularization;
    pd.variance_threshold = params->variance_threshold;
    pd.current_radius_square = radius * radius;
    pd.mult = mult;
    memcpy(pd.ABCD, params->ABCD, sizeof(pd.ABCD));
    pd.strength = params->strength;

    const dt_gpu_binding_t b3[4] = {
      { 1, scratch_hf->buffer, 0 },
      { 2, scratch_lf->buffer, 0 },
      { 3, dummy_mask, 0 },
      { 4, cur_out->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_pde, out_img->width, out_img->height, 16, 16, &pd, sizeof(pd), b3, 4);
    if(st != DT_GPU_OK) break;

    /* Iteration 0 reads in_img -> writes out_img.
       Subsequent iterations read out_img in steps 1-2 (writing scratch_tmp/lf/hf)
       and overwrite out_img in step 3 (which only reads scratch_hf/lf) — zero aliasing, zero extra VRAM! */
    cur_in = out_img;
    cur_out = out_img;
  }

  dt_gpu_sync(ctx);
  dt_gpu_buffer_free(ctx, dummy_mask);
  return st;
}

dt_gpu_status_t dt_gpu_op_crop_flip(dt_gpu_ctx_t *ctx,
                                    dt_gpu_image_t *in_img,
                                    dt_gpu_image_t *out_img,
                                    const dt_gpu_crop_flip_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "geometry", "crop_flip");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_crop_flip_params_t p = *params;
  p.out_width = (int32_t)out_img->width;
  p.out_height = (int32_t)out_img->height;
  p.in_width = (int32_t)in_img->width;
  p.in_height = (int32_t)in_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_ashift(dt_gpu_ctx_t *ctx,
                                 dt_gpu_image_t *in_img,
                                 dt_gpu_image_t *out_img,
                                 const dt_gpu_ashift_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "geometry", "ashift_warp");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_ashift_params_t p = *params;
  p.out_width = (int32_t)out_img->width;
  p.out_height = (int32_t)out_img->height;
  p.in_width = (int32_t)in_img->width;
  p.in_height = (int32_t)in_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_colorbalancergb(dt_gpu_ctx_t *ctx,
                                          dt_gpu_image_t *in_img,
                                          dt_gpu_image_t *out_img,
                                          dt_gpu_buffer_t *gamut_lut_buf,
                                          const dt_gpu_colorbalancergb_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "colorbalancergb", "colorbalancergb");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_colorbalancergb_params_t p = *params;
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[3] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
    { 3, gamut_lut_buf, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 3);
}

dt_gpu_status_t dt_gpu_op_rgbcurve(dt_gpu_ctx_t *ctx,
                                   dt_gpu_image_t *in_img,
                                   dt_gpu_image_t *out_img,
                                   dt_gpu_buffer_t *tables_buf,
                                   const dt_gpu_rgbcurve_params_t *params)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "rgbcurve", "rgbcurve");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_rgbcurve_params_t p = *params;
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;

  const dt_gpu_binding_t b[3] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
    { 3, tables_buf, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 3);
}

dt_gpu_status_t dt_gpu_op_rgb_to_lab(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const float mat_rgb_to_xyz[9])
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "colorspaces", "rgb_to_lab");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_colorspace_params_t p = { 0 };
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.mat_row0[0] = mat_rgb_to_xyz[0]; p.mat_row0[1] = mat_rgb_to_xyz[1]; p.mat_row0[2] = mat_rgb_to_xyz[2];
  p.mat_row1[0] = mat_rgb_to_xyz[3]; p.mat_row1[1] = mat_rgb_to_xyz[4]; p.mat_row1[2] = mat_rgb_to_xyz[5];
  p.mat_row2[0] = mat_rgb_to_xyz[6]; p.mat_row2[1] = mat_rgb_to_xyz[7]; p.mat_row2[2] = mat_rgb_to_xyz[8];

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

dt_gpu_status_t dt_gpu_op_lab_to_rgb(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const float mat_xyz_to_rgb[9])
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "colorspaces", "lab_to_rgb");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  dt_gpu_colorspace_params_t p = { 0 };
  p.width = (int32_t)out_img->width;
  p.height = (int32_t)out_img->height;
  p.in_stride = (int32_t)in_img->stride_pixels;
  p.out_stride = (int32_t)out_img->stride_pixels;
  p.mat_row0[0] = mat_xyz_to_rgb[0]; p.mat_row0[1] = mat_xyz_to_rgb[1]; p.mat_row0[2] = mat_xyz_to_rgb[2];
  p.mat_row1[0] = mat_xyz_to_rgb[3]; p.mat_row1[1] = mat_xyz_to_rgb[4]; p.mat_row1[2] = mat_xyz_to_rgb[5];
  p.mat_row2[0] = mat_xyz_to_rgb[6]; p.mat_row2[1] = mat_xyz_to_rgb[7]; p.mat_row2[2] = mat_xyz_to_rgb[8];

  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &p, sizeof(p), b, 2);
}

typedef struct _gauss_col_ubo_t
{
  uint32_t width, height;
  float a0, a1, a2, a3, b1, b2, coefp, coefn;
  float _pad[2];
  float clamp_min[4];
  float clamp_max[4];
} _gauss_col_ubo_t;

typedef struct _transpose_ubo_t
{
  uint32_t width, height, _p0, _p1;
} _transpose_ubo_t;

typedef struct _resize_ubo_t
{
  int32_t in_width, in_height, out_width, out_height;
} _resize_ubo_t;

typedef struct _cacorrect_ubo_t
{
  int32_t width, height, guide, mode;
  float safety;
  float _pad[3];
} _cacorrect_ubo_t;

dt_gpu_status_t dt_gpu_op_bilinear_resize_4c(dt_gpu_ctx_t *ctx,
                                             dt_gpu_image_t *in_img,
                                             dt_gpu_image_t *out_img)
{
  dt_gpu_kernel_t *k = dt_gpu_kernel_load(ctx, "gaussian", "bilinear_resize_4c");
  if(!k) return DT_GPU_ERR_SHADER_LOAD;

  _resize_ubo_t pr = {
    (int32_t)in_img->width, (int32_t)in_img->height,
    (int32_t)out_img->width, (int32_t)out_img->height
  };
  const dt_gpu_binding_t b[2] = {
    { 1, in_img->buffer, 0 },
    { 2, out_img->buffer, 0 },
  };
  return dt_gpu_dispatch_2d(ctx, k, out_img->width, out_img->height, 16, 16, &pr, sizeof(pr), b, 2);
}

dt_gpu_status_t dt_gpu_op_gaussian_blur_4c(dt_gpu_ctx_t *ctx,
                                           dt_gpu_image_t *in_img,
                                           dt_gpu_image_t *out_img,
                                           dt_gpu_image_t *scratch_a,
                                           dt_gpu_image_t *scratch_b,
                                           float sigma,
                                           const float clamp_min[4],
                                           const float clamp_max[4])
{
  dt_gpu_kernel_t *kc = dt_gpu_kernel_load(ctx, "gaussian", "gaussian_column_4c");
  dt_gpu_kernel_t *kt = dt_gpu_kernel_load(ctx, "gaussian", "gaussian_transpose_4c");
  if(!kc || !kt) return DT_GPU_ERR_SHADER_LOAD;

  const float s = sigma > 0.1f ? sigma : 0.1f;
  const float alpha = 1.695f / s;
  const float ema = expf(-alpha);
  const float ema2 = expf(-2.0f * alpha);
  const float b1 = -2.0f * ema;
  const float b2 = ema2;
  const float k_val = (1.0f - ema) * (1.0f - ema) / (1.0f + (2.0f * alpha * ema) - ema2);
  const float a0 = k_val;
  const float a1 = k_val * (alpha - 1.0f) * ema;
  const float a2 = k_val * (alpha + 1.0f) * ema;
  const float a3 = -k_val * ema2;
  const float coefp = (a0 + a1) / (1.0f + b1 + b2);
  const float coefn = (a2 + a3) / (1.0f + b1 + b2);

  const uint32_t w = in_img->width;
  const uint32_t h = in_img->height;

  _gauss_col_ubo_t pg = { 0 };
  pg.width = w; pg.height = h;
  pg.a0 = a0; pg.a1 = a1; pg.a2 = a2; pg.a3 = a3;
  pg.b1 = b1; pg.b2 = b2; pg.coefp = coefp; pg.coefn = coefn;
  for(int c = 0; c < 4; c++)
  {
    pg.clamp_min[c] = clamp_min[c];
    pg.clamp_max[c] = clamp_max[c];
  }

  /* 1. Vertical recursive pass: in_img (w x h) -> scratch_a (w x h) */
  const dt_gpu_binding_t b_v1[2] = { { 1, in_img->buffer, 0 }, { 2, scratch_a->buffer, 0 } };
  dt_gpu_status_t st = dt_gpu_dispatch_1d(ctx, kc, w, 64, &pg, sizeof(pg), b_v1, 2);
  if(st != DT_GPU_OK) return st;

  /* 2. Transpose: scratch_a (w x h) -> scratch_b (h x w) */
  _transpose_ubo_t pt1 = { w, h, 0, 0 };
  const dt_gpu_binding_t b_t1[2] = { { 1, scratch_a->buffer, 0 }, { 2, scratch_b->buffer, 0 } };
  st = dt_gpu_dispatch_2d(ctx, kt, w, h, 16, 16, &pt1, sizeof(pt1), b_t1, 2);
  if(st != DT_GPU_OK) return st;

  /* 3. Horizontal recursive pass (as columns of transposed h x w): scratch_b -> scratch_a */
  pg.width = h; pg.height = w;
  const dt_gpu_binding_t b_v2[2] = { { 1, scratch_b->buffer, 0 }, { 2, scratch_a->buffer, 0 } };
  st = dt_gpu_dispatch_1d(ctx, kc, h, 64, &pg, sizeof(pg), b_v2, 2);
  if(st != DT_GPU_OK) return st;

  /* 4. Transpose back: scratch_a (h x w) -> out_img (w x h) */
  _transpose_ubo_t pt2 = { h, w, 0, 0 };
  const dt_gpu_binding_t b_t2[2] = { { 1, scratch_a->buffer, 0 }, { 2, out_img->buffer, 0 } };
  return dt_gpu_dispatch_2d(ctx, kt, h, w, 16, 16, &pt2, sizeof(pt2), b_t2, 2);
}

dt_gpu_status_t dt_gpu_op_cacorrectrgb(dt_gpu_ctx_t *ctx,
                                       dt_gpu_image_t *in_img,
                                       dt_gpu_image_t *out_img,
                                       const dt_gpu_cacorrectrgb_params_t *params)
{
  dt_gpu_kernel_t *k_man = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_manifolds");
  dt_gpu_kernel_t *k_norm = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_normalize");
  dt_gpu_kernel_t *k_ref = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_refine");
  dt_gpu_kernel_t *k_app = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_apply");
  dt_gpu_kernel_t *k_aprep = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_artifacts_prepare");
  dt_gpu_kernel_t *k_art = dt_gpu_kernel_load(ctx, "cacorrectrgb", "cacorrectrgb_artifacts");
  if(!k_man || !k_norm || !k_ref || !k_app || !k_aprep || !k_art)
    return DT_GPU_ERR_SHADER_LOAD;

  const uint32_t w = in_img->width;
  const uint32_t h = in_img->height;
  const float downsize = fminf(3.0f, params->sigma);
  const uint32_t ds_w = (uint32_t)(w / downsize);
  const uint32_t ds_h = (uint32_t)(h / downsize);
  if(ds_w < 2 || ds_h < 2) return DT_GPU_ERR_INVALID_ARG;

  const float ds_sigma = params->sigma / downsize;
  const float ds_sigma2 = params->sigma2 / downsize;
  const float cmax[4] = { 1e30f, 1e30f, 1e30f, 1e30f };
  const float cmin_m[4] = { -1e30f, -1e30f, -1e30f, 0.0f };
  const float cmin_a[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

  dt_gpu_image_t *ds_in = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_blur = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_hi = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_lo = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_hi2 = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_lo2 = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_ga = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ds_gb = dt_gpu_image_alloc(ctx, ds_w, ds_h, 16, DT_GPU_MEM_DEVICE_PRIVATE);

  dt_gpu_image_t *corrected = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *hi = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *lo = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ga = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *gb = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);

  dt_gpu_status_t st = DT_GPU_ERR_OOM;
  if(!ds_in || !ds_blur || !ds_hi || !ds_lo || !ds_hi2 || !ds_lo2 || !ds_ga || !ds_gb
     || !corrected || !hi || !lo || !ga || !gb)
    goto cleanup;

  /* Batch all ~30 passes into a single Metal/Vulkan command buffer with in-flight memory barriers */
  dt_gpu_begin_batch(ctx);

  /* 1. Downsample input */
  st = dt_gpu_op_bilinear_resize_4c(ctx, in_img, ds_in);
  if(st != DT_GPU_OK) goto cleanup;

  /* 2. Initial manifold estimation on downscaled image */
  const float first_sigma = params->refine_manifolds ? ds_sigma2 : ds_sigma;
  st = dt_gpu_op_gaussian_blur_4c(ctx, ds_in, ds_blur, ds_ga, ds_gb, first_sigma, cmin_m, cmax);
  if(st != DT_GPU_OK) goto cleanup;

  _cacorrect_ubo_t p_ds = { (int32_t)ds_w, (int32_t)ds_h, params->guide_channel, params->mode, params->safety, { 0 } };
  const dt_gpu_binding_t b_man[4] = {
    { 1, ds_in->buffer, 0 }, { 2, ds_blur->buffer, 0 },
    { 5, ds_hi->buffer, 0 }, { 6, ds_lo->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_man, ds_w, ds_h, 16, 16, &p_ds, sizeof(p_ds), b_man, 4);
  if(st != DT_GPU_OK) goto cleanup;

  st = dt_gpu_op_gaussian_blur_4c(ctx, ds_hi, ds_hi, ds_ga, ds_gb, first_sigma, cmin_m, cmax);
  if(st != DT_GPU_OK) goto cleanup;
  st = dt_gpu_op_gaussian_blur_4c(ctx, ds_lo, ds_lo, ds_ga, ds_gb, first_sigma, cmin_m, cmax);
  if(st != DT_GPU_OK) goto cleanup;

  const dt_gpu_binding_t b_norm[5] = {
    { 1, ds_blur->buffer, 0 }, { 2, ds_hi->buffer, 0 }, { 3, ds_lo->buffer, 0 },
    { 5, ds_hi2->buffer, 0 }, { 6, ds_lo2->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_norm, ds_w, ds_h, 16, 16, &p_ds, sizeof(p_ds), b_norm, 5);
  if(st != DT_GPU_OK) goto cleanup;

  /* 3. Optional manifold refinement ("very large chromatic aberration") */
  if(params->refine_manifolds)
  {
    st = dt_gpu_op_gaussian_blur_4c(ctx, ds_in, ds_blur, ds_ga, ds_gb, ds_sigma, cmin_m, cmax);
    if(st != DT_GPU_OK) goto cleanup;

    const dt_gpu_binding_t b_ref[6] = {
      { 1, ds_in->buffer, 0 }, { 2, ds_hi2->buffer, 0 }, { 3, ds_lo2->buffer, 0 }, { 4, ds_blur->buffer, 0 },
      { 5, ds_hi->buffer, 0 }, { 6, ds_lo->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_ref, ds_w, ds_h, 16, 16, &p_ds, sizeof(p_ds), b_ref, 6);
    if(st != DT_GPU_OK) goto cleanup;

    st = dt_gpu_op_gaussian_blur_4c(ctx, ds_hi, ds_hi, ds_ga, ds_gb, ds_sigma, cmin_m, cmax);
    if(st != DT_GPU_OK) goto cleanup;
    st = dt_gpu_op_gaussian_blur_4c(ctx, ds_lo, ds_lo, ds_ga, ds_gb, ds_sigma, cmin_m, cmax);
    if(st != DT_GPU_OK) goto cleanup;

    st = dt_gpu_dispatch_2d(ctx, k_norm, ds_w, ds_h, 16, 16, &p_ds, sizeof(p_ds), b_norm, 5);
    if(st != DT_GPU_OK) goto cleanup;
  }

  /* 4. Upscale manifolds & apply geometric-mean chromatic aberration correction */
  st = dt_gpu_op_bilinear_resize_4c(ctx, ds_hi2, hi);
  if(st != DT_GPU_OK) goto cleanup;
  st = dt_gpu_op_bilinear_resize_4c(ctx, ds_lo2, lo);
  if(st != DT_GPU_OK) goto cleanup;

  _cacorrect_ubo_t p_full = { (int32_t)w, (int32_t)h, params->guide_channel, params->mode, params->safety, { 0 } };
  const dt_gpu_binding_t b_app[4] = {
    { 1, in_img->buffer, 0 }, { 2, hi->buffer, 0 }, { 3, lo->buffer, 0 },
    { 5, corrected->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_app, w, h, 16, 16, &p_full, sizeof(p_full), b_app, 4);
  if(st != DT_GPU_OK) goto cleanup;

  /* 5. Artifact suppression (reuse hi & lo buffers!) */
  const dt_gpu_binding_t b_aprep[3] = {
    { 1, in_img->buffer, 0 }, { 2, corrected->buffer, 0 },
    { 5, hi->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_aprep, w, h, 16, 16, &p_full, sizeof(p_full), b_aprep, 3);
  if(st != DT_GPU_OK) goto cleanup;

  st = dt_gpu_op_gaussian_blur_4c(ctx, hi, lo, ga, gb, params->sigma, cmin_a, cmax);
  if(st != DT_GPU_OK) goto cleanup;

  const dt_gpu_binding_t b_art[4] = {
    { 1, in_img->buffer, 0 }, { 2, corrected->buffer, 0 }, { 3, lo->buffer, 0 },
    { 5, out_img->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_art, w, h, 16, 16, &p_full, sizeof(p_full), b_art, 4);

cleanup:
  dt_gpu_end_batch(ctx, true);
  dt_gpu_image_free(ctx, ds_in); dt_gpu_image_free(ctx, ds_blur);
  dt_gpu_image_free(ctx, ds_hi); dt_gpu_image_free(ctx, ds_lo);
  dt_gpu_image_free(ctx, ds_hi2); dt_gpu_image_free(ctx, ds_lo2);
  dt_gpu_image_free(ctx, ds_ga); dt_gpu_image_free(ctx, ds_gb);
  dt_gpu_image_free(ctx, corrected); dt_gpu_image_free(ctx, hi); dt_gpu_image_free(ctx, lo);
  dt_gpu_image_free(ctx, ga); dt_gpu_image_free(ctx, gb);
  return st;
}

typedef struct _irdust_ubo_t
{
  int32_t width;
  int32_t height;
  int32_t display_mode;
  int32_t max_steps;
  float shift_x;
  float shift_y;
  float crosstalk_alpha;
  float log_r_ref;
  float newton_weight;
  float thresh_high;
  float thresh_low;
  float expand_radius;
  float grain_amount;
  int32_t tile_x0;
  int32_t tile_y0;
  int32_t dilate_axis;
} _irdust_ubo_t;

dt_gpu_status_t dt_gpu_op_irdust(dt_gpu_ctx_t *ctx,
                                 dt_gpu_image_t *in_img,
                                 dt_gpu_image_t *out_img,
                                 const dt_gpu_irdust_params_t *params)
{
  if(!ctx || !in_img || !out_img || !params) return DT_GPU_ERR_INVALID_ARG;

  dt_gpu_kernel_t *k_prep   = dt_gpu_kernel_load(ctx, "irdust", "irdust_prepare");
  dt_gpu_kernel_t *k_nr     = dt_gpu_kernel_load(ctx, "irdust", "irdust_newton_prep");
  dt_gpu_kernel_t *k_seed   = dt_gpu_kernel_load(ctx, "irdust", "irdust_mask_seed");
  dt_gpu_kernel_t *k_hyst   = dt_gpu_kernel_load(ctx, "irdust", "irdust_hysteresis");
  dt_gpu_kernel_t *k_dil    = dt_gpu_kernel_load(ctx, "irdust", "irdust_dilate");
  dt_gpu_kernel_t *k_rays   = dt_gpu_kernel_load(ctx, "irdust", "irdust_inpaint_rays");
  dt_gpu_kernel_t *k_smooth = dt_gpu_kernel_load(ctx, "irdust", "irdust_harmonic_smooth");
  dt_gpu_kernel_t *k_fin    = dt_gpu_kernel_load(ctx, "irdust", "irdust_finalize");
  if(!k_prep || !k_nr || !k_seed || !k_hyst || !k_dil || !k_rays || !k_smooth || !k_fin)
    return DT_GPU_ERR_SHADER_LOAD;

  const uint32_t w = in_img->width;
  const uint32_t h = in_img->height;
  if(w < 2 || h < 2) return DT_GPU_ERR_INVALID_ARG;

  const float cmin_any[4] = { -1e30f, -1e30f, -1e30f, -1e30f };
  const float cmin_pos[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
  const float cmax_any[4] = { 1e30f, 1e30f, 1e30f, 1e30f };

  dt_gpu_image_t *feat     = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ir_tiny  = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *bg_med   = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *bg_broad = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *ga       = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *gb       = dt_gpu_image_alloc(ctx, w, h, 16, DT_GPU_MEM_DEVICE_PRIVATE);

  dt_gpu_status_t st = DT_GPU_ERR_OOM;
  if(!feat || !ir_tiny || !bg_med || !bg_broad || !ga || !gb)
    goto cleanup;

  _irdust_ubo_t ubo = {
    .width           = (int32_t)w,
    .height          = (int32_t)h,
    .display_mode    = params->display_mode,
    .max_steps       = params->max_steps,
    .shift_x         = params->shift_x,
    .shift_y         = params->shift_y,
    .crosstalk_alpha = params->crosstalk_alpha,
    .log_r_ref       = params->log_r_ref,
    .newton_weight   = params->newton_weight,
    .thresh_high     = params->thresh_high,
    .thresh_low      = params->thresh_low,
    .expand_radius   = params->expand_radius,
    .grain_amount    = params->grain_amount,
    .tile_x0         = params->tile_x0,
    .tile_y0         = params->tile_y0,
    .dilate_axis     = 0,
  };

  dt_gpu_begin_batch(ctx);

  /* 1. Sub-pixel IR shift + Beer-Lambert Red->IR log crosstalk removal */
  const dt_gpu_binding_t b_prep[2] = { { 1, in_img->buffer, 0 }, { 5, feat->buffer, 0 } };
  st = dt_gpu_dispatch_2d(ctx, k_prep, w, h, 16, 16, &ubo, sizeof(ubo), b_prep, 2);
  if(st != DT_GPU_OK) goto cleanup;

  /* 2. Multi-scale Gaussian blurs (tiny pre-denoise, medium Newton tracking, broad background) */
  st = dt_gpu_op_gaussian_blur_4c(ctx, feat, ir_tiny, ga, gb, params->sigma_tiny, cmin_any, cmax_any);
  if(st != DT_GPU_OK) goto cleanup;
  st = dt_gpu_op_gaussian_blur_4c(ctx, feat, bg_med, ga, gb, params->sigma_med, cmin_any, cmax_any);
  if(st != DT_GPU_OK) goto cleanup;
  st = dt_gpu_op_gaussian_blur_4c(ctx, feat, bg_broad, ga, gb, params->sigma_broad, cmin_any, cmax_any);
  if(st != DT_GPU_OK) goto cleanup;

  /* 3. Positive interference crest & raw dust optical-density dip -> ga (nr_buf) */
  const dt_gpu_binding_t b_nr[5] = {
    { 1, feat->buffer, 0 }, { 2, ir_tiny->buffer, 0 },
    { 3, bg_med->buffer, 0 }, { 4, bg_broad->buffer, 0 },
    { 5, ga->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_nr, w, h, 16, 16, &ubo, sizeof(ubo), b_nr, 5);
  if(st != DT_GPU_OK) goto cleanup;

  /* 4. Smooth positive Newton's-ring crest envelope: ga (nr_buf) -> feat (ring_env) */
  st = dt_gpu_op_gaussian_blur_4c(ctx, ga, feat, ir_tiny, gb, params->sigma_ring, cmin_pos, cmax_any);
  if(st != DT_GPU_OK) goto cleanup;

  /* 5. Seed core & hysteresis candidate masks -> bg_med */
  const dt_gpu_binding_t b_seed[3] = {
    { 1, ga->buffer, 0 }, { 2, feat->buffer, 0 }, { 5, bg_med->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_seed, w, h, 16, 16, &ubo, sizeof(ubo), b_seed, 3);
  if(st != DT_GPU_OK) goto cleanup;

  /* 6. Connected 5x5 hysteresis propagation (2 ping-pong passes) */
  const dt_gpu_binding_t b_h1[2] = { { 1, bg_med->buffer, 0 }, { 5, bg_broad->buffer, 0 } };
  st = dt_gpu_dispatch_2d(ctx, k_hyst, w, h, 16, 16, &ubo, sizeof(ubo), b_h1, 2);
  if(st != DT_GPU_OK) goto cleanup;

  const dt_gpu_binding_t b_h2[2] = { { 1, bg_broad->buffer, 0 }, { 5, bg_med->buffer, 0 } };
  st = dt_gpu_dispatch_2d(ctx, k_hyst, w, h, 16, 16, &ubo, sizeof(ubo), b_h2, 2);
  if(st != DT_GPU_OK) goto cleanup;

  /* 7. Separable soft morphological dilation (H then V) -> final mask in bg_med */
  ubo.dilate_axis = 0;
  st = dt_gpu_dispatch_2d(ctx, k_dil, w, h, 16, 16, &ubo, sizeof(ubo), b_h1, 2);
  if(st != DT_GPU_OK) goto cleanup;

  ubo.dilate_axis = 1;
  st = dt_gpu_dispatch_2d(ctx, k_dil, w, h, 16, 16, &ubo, sizeof(ubo), b_h2, 2);
  if(st != DT_GPU_OK) goto cleanup;

  /* 8. 8-Directional edge-guided ray inpainting + grain RMS -> bg_broad */
  const dt_gpu_binding_t b_rays[3] = {
    { 1, in_img->buffer, 0 }, { 2, bg_med->buffer, 0 }, { 5, bg_broad->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_rays, w, h, 16, 16, &ubo, sizeof(ubo), b_rays, 3);
  if(st != DT_GPU_OK) goto cleanup;

  /* 9. Masked harmonic diffusion inside repaired patches (2 ping-pong passes) */
  if(params->display_mode == 0)
  {
    const dt_gpu_binding_t b_s1[3] = {
      { 1, bg_broad->buffer, 0 }, { 2, bg_med->buffer, 0 }, { 5, feat->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_smooth, w, h, 16, 16, &ubo, sizeof(ubo), b_s1, 3);
    if(st != DT_GPU_OK) goto cleanup;

    const dt_gpu_binding_t b_s2[3] = {
      { 1, feat->buffer, 0 }, { 2, bg_med->buffer, 0 }, { 5, bg_broad->buffer, 0 },
    };
    st = dt_gpu_dispatch_2d(ctx, k_smooth, w, h, 16, 16, &ubo, sizeof(ubo), b_s2, 3);
    if(st != DT_GPU_OK) goto cleanup;
  }

  /* 10. Final grain synthesis & blend -> out_img (w = 0.0f) */
  const dt_gpu_binding_t b_fin[4] = {
    { 1, bg_broad->buffer, 0 }, { 2, in_img->buffer, 0 },
    { 3, bg_med->buffer, 0 }, { 5, out_img->buffer, 0 },
  };
  st = dt_gpu_dispatch_2d(ctx, k_fin, w, h, 16, 16, &ubo, sizeof(ubo), b_fin, 4);

cleanup:
  dt_gpu_end_batch(ctx, true);
  dt_gpu_image_free(ctx, feat);
  dt_gpu_image_free(ctx, ir_tiny);
  dt_gpu_image_free(ctx, bg_med);
  dt_gpu_image_free(ctx, bg_broad);
  dt_gpu_image_free(ctx, ga);
  dt_gpu_image_free(ctx, gb);
  return st;
}

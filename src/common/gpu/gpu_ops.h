/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    Typed host-side dispatch wrappers for the Slang-compiled film pipeline kernels.
    Usable both inside darktable IOP modules and in standalone precision/300MP benchmarks.
*/

#pragma once

#include "gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 16-byte aligned parameter blocks matching Slang ConstantBuffers byte-for-byte */

typedef struct dt_gpu_rawprepare_params_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t crop_x, crop_y, is_u16_input, _pad;
  float sub[4];
  float div[4];
  float rdiv[4];
} dt_gpu_rawprepare_params_t;

typedef struct dt_gpu_exposure_params_t
{
  int32_t width, height, in_stride, out_stride;
  float black, scale, _pad[2];
} dt_gpu_exposure_params_t;

typedef struct dt_gpu_colorin_clut_params_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t level, _pad0, _pad1, _pad2;
  float corr[4];
} dt_gpu_colorin_clut_params_t;

typedef struct dt_gpu_colorout_clut_params_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t level, clip, input_is_rgb, _pad;
} dt_gpu_colorout_clut_params_t;

typedef struct dt_gpu_negadoctor_params_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t engine, is_color, _pad0, _pad1;
  float Dmin[4];
  float wb_high[4];
  float offset[4];
  float mat_r0[4];
  float mat_r1[4];
  float mat_r2[4];
  float exposure;
  float black;
  float gamma;
  float soft_clip;
  float soft_clip_comp;
  float red_tail_eps;
  float _reserved0;
  float highlight_desat;
} dt_gpu_negadoctor_params_t;

typedef struct dt_gpu_sharpen_params_t
{
  float radius;
  float amount;
  float threshold;
} dt_gpu_sharpen_params_t;

typedef struct dt_gpu_diffuse_params_t
{
  int32_t iterations;
  int32_t radius_center;
  int32_t radius_span;
  float anisotropy[4];
  int32_t isotropy_type[4];
  float regularization;
  float variance_threshold;
  float ABCD[4];
  float strength;
} dt_gpu_diffuse_params_t;

typedef struct dt_gpu_crop_flip_params_t
{
  int32_t out_width, out_height, in_width, in_height;
  int32_t in_stride, out_stride, swap_xy, bx;
  int32_t sx, by, sy, _pad;
} dt_gpu_crop_flip_params_t;

typedef struct dt_gpu_ashift_params_t
{
  int32_t out_width, out_height, in_width, in_height;
  int32_t in_stride, out_stride, roi_in_x, roi_in_y;
  int32_t roi_out_x, roi_out_y, interp_mode, _pad;
  float in_scale, out_scale, clip_x, clip_y;
  float h_row0[4];
  float h_row1[4];
  float h_row2[4];
} dt_gpu_ashift_params_t;

typedef struct dt_gpu_colorbalancergb_params_t
{
  int32_t width, height, in_stride, out_stride;
  float mat_in_0[4], mat_in_1[4], mat_in_2[4];
  float mat_out_0[4], mat_out_1[4], mat_out_2[4];
  float shadows_weight, highlights_weight, midtones_weight, mask_grey_fulcrum;
  float hue_rot[4];
  float chroma_global, vibrance, brilliance_global, saturation_global;
  float chroma[4];
  float global_offset[4];
  float shadows[4];
  float highlights[4];
  float midtones[4];
  float brilliance[4];
  float saturation[4];
  float white_fulcrum, midtones_Y, grey_fulcrum, contrast;
  float L_white;
  int32_t saturation_formula, _pad0, _pad1;
} dt_gpu_colorbalancergb_params_t;

typedef struct dt_gpu_rgbcurve_params_t
{
  int32_t width, height, in_stride, out_stride;
  int32_t table_size, autoscale, preserve_colors, _pad;
  float coeffs_r[4];
  float coeffs_g[4];
  float coeffs_b[4];
  float lum_weights[4];
} dt_gpu_rgbcurve_params_t;

typedef struct dt_gpu_colorspace_params_t
{
  int32_t width, height, in_stride, out_stride;
  float mat_row0[4];
  float mat_row1[4];
  float mat_row2[4];
} dt_gpu_colorspace_params_t;

/* Dispatch APIs (all can be called inside dt_gpu_begin_batch / dt_gpu_end_batch for zero-sync chaining) */

dt_gpu_status_t dt_gpu_op_rawprepare_4f(dt_gpu_ctx_t *ctx,
                                        dt_gpu_image_t *in_img,
                                        dt_gpu_image_t *out_img,
                                        const dt_gpu_rawprepare_params_t *params);

dt_gpu_status_t dt_gpu_op_rawprepare_4u16(dt_gpu_ctx_t *ctx,
                                          dt_gpu_buffer_t *in_u16_buf,
                                          dt_gpu_image_t *out_img,
                                          const dt_gpu_rawprepare_params_t *params);

dt_gpu_status_t dt_gpu_op_exposure(dt_gpu_ctx_t *ctx,
                                   dt_gpu_image_t *in_img,
                                   dt_gpu_image_t *out_img,
                                   float black,
                                   float scale);

dt_gpu_status_t dt_gpu_op_colorin_clut(dt_gpu_ctx_t *ctx,
                                       dt_gpu_image_t *in_img,
                                       dt_gpu_image_t *out_img,
                                       dt_gpu_buffer_t *clut_buf,
                                       int32_t level,
                                       const float corr[4]);

dt_gpu_status_t dt_gpu_op_colorout_clut(dt_gpu_ctx_t *ctx,
                                        dt_gpu_image_t *in_img,
                                        dt_gpu_image_t *out_img,
                                        dt_gpu_buffer_t *clut_buf,
                                        int32_t level,
                                        bool clip,
                                        bool input_is_rgb);

dt_gpu_status_t dt_gpu_op_negadoctor(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const dt_gpu_negadoctor_params_t *params);

dt_gpu_status_t dt_gpu_op_sharpen(dt_gpu_ctx_t *ctx,
                                  dt_gpu_image_t *in_img,
                                  dt_gpu_image_t *out_img,
                                  dt_gpu_image_t *scratch_a,
                                  dt_gpu_image_t *scratch_b,
                                  const dt_gpu_sharpen_params_t *params);

dt_gpu_status_t dt_gpu_op_diffuse(dt_gpu_ctx_t *ctx,
                                  dt_gpu_image_t *in_img,
                                  dt_gpu_image_t *out_img,
                                  dt_gpu_image_t *scratch_hf,
                                  dt_gpu_image_t *scratch_lf,
                                  dt_gpu_image_t *scratch_tmp,
                                  const dt_gpu_diffuse_params_t *params);

dt_gpu_status_t dt_gpu_op_crop_flip(dt_gpu_ctx_t *ctx,
                                    dt_gpu_image_t *in_img,
                                    dt_gpu_image_t *out_img,
                                    const dt_gpu_crop_flip_params_t *params);

dt_gpu_status_t dt_gpu_op_ashift(dt_gpu_ctx_t *ctx,
                                 dt_gpu_image_t *in_img,
                                 dt_gpu_image_t *out_img,
                                 const dt_gpu_ashift_params_t *params);

dt_gpu_status_t dt_gpu_op_colorbalancergb(dt_gpu_ctx_t *ctx,
                                          dt_gpu_image_t *in_img,
                                          dt_gpu_image_t *out_img,
                                          dt_gpu_buffer_t *gamut_lut_buf,
                                          const dt_gpu_colorbalancergb_params_t *params);

dt_gpu_status_t dt_gpu_op_rgbcurve(dt_gpu_ctx_t *ctx,
                                   dt_gpu_image_t *in_img,
                                   dt_gpu_image_t *out_img,
                                   dt_gpu_buffer_t *tables_buf,
                                   const dt_gpu_rgbcurve_params_t *params);

dt_gpu_status_t dt_gpu_op_rgb_to_lab(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const float mat_rgb_to_xyz[9]);

dt_gpu_status_t dt_gpu_op_lab_to_rgb(dt_gpu_ctx_t *ctx,
                                     dt_gpu_image_t *in_img,
                                     dt_gpu_image_t *out_img,
                                     const float mat_xyz_to_rgb[9]);

typedef struct dt_gpu_cacorrectrgb_params_t
{
  float sigma;
  float sigma2;
  int32_t guide_channel;  /* 0=R, 1=G, 2=B */
  int32_t mode;           /* 0=standard, 1=darken, 2=brighten */
  bool refine_manifolds;  /* "very large chromatic aberration" */
  float safety;
} dt_gpu_cacorrectrgb_params_t;

dt_gpu_status_t dt_gpu_op_bilinear_resize_4c(dt_gpu_ctx_t *ctx,
                                             dt_gpu_image_t *in_img,
                                             dt_gpu_image_t *out_img);

dt_gpu_status_t dt_gpu_op_gaussian_blur_4c(dt_gpu_ctx_t *ctx,
                                           dt_gpu_image_t *in_img,
                                           dt_gpu_image_t *out_img,
                                           dt_gpu_image_t *scratch_a,
                                           dt_gpu_image_t *scratch_b,
                                           float sigma,
                                           const float clamp_min[4],
                                           const float clamp_max[4]);

dt_gpu_status_t dt_gpu_op_cacorrectrgb(dt_gpu_ctx_t *ctx,
                                       dt_gpu_image_t *in_img,
                                       dt_gpu_image_t *out_img,
                                       const dt_gpu_cacorrectrgb_params_t *params);

typedef struct dt_gpu_irdust_params_t
{
  int32_t display_mode;     /* 0 = repaired result, 1 = red defect overlay, 2 = clean IR channel */
  int32_t max_steps;        /* max ray-march radius in current ROI pixels */
  float shift_x;            /* sub-pixel IR X offset in current ROI pixels */
  float shift_y;            /* sub-pixel IR Y offset in current ROI pixels */
  float crosstalk_alpha;    /* Beer-Lambert Red -> IR log crosstalk slope */
  float log_r_ref;          /* reference mean log(R) */
  float newton_weight;      /* 0..1 anti-Newton's-ring suppression */
  float thresh_high;        /* core defect log-density threshold */
  float thresh_low;         /* connected tail log-density threshold */
  float expand_radius;      /* morphological dilation radius in current ROI pixels */
  float grain_amount;       /* 0..1.5 film grain restoration strength */
  float shadow_protect;     /* 0..1 dense reversal shadow detail protection (RVP/Velvia/Kodachrome) */
  float sigma_tiny;         /* pre-denoise Gaussian sigma */
  float sigma_med;          /* medium Newton-tracking Gaussian sigma */
  float sigma_broad;        /* broad background Gaussian sigma */
  float sigma_ring;         /* positive fringe envelope Gaussian sigma */
  int32_t tile_x0;          /* global tile origin X */
  int32_t tile_y0;          /* global tile origin Y */
} dt_gpu_irdust_params_t;

dt_gpu_status_t dt_gpu_op_irdust(dt_gpu_ctx_t *ctx,
                                 dt_gpu_image_t *in_img,
                                 dt_gpu_image_t *out_img,
                                 const dt_gpu_irdust_params_t *params);

#ifdef __cplusplus
}
#endif

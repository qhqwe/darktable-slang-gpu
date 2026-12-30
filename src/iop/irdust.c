/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * irdust — SilverFast iSRD-style 64-bit RGBI Infrared Dust & Scratch Removal
 *
 * Three-stage physical pipeline operating in linear scanner space right after
 * rawprepare (iop_order = 1.5f), preserving all 4 channels (R, G, B, IR):
 *   Stage 1: Sub-pixel bilinear IR alignment (shift_x, shift_y) and automatic +
 *            manual Beer-Lambert Red-to-IR dye crosstalk decoupling.
 *   Stage 2: Multi-scale optical density defect detection with dedicated
 *            Anti-Newton's-Ring thin-film interference suppression (cancelling
 *            symmetric oscillatory IR fringes from glass-mounted scanning while
 *            retaining one-sided dust/scratch absorption dips), dual-threshold
 *            hysteresis scratch-tail tracking, and soft morphological feathering.
 *   Stage 3: 8-directional edge-guided ray-marching inpainting, masked harmonic
 *            diffusion, and local emulsion film-grain synthesis.
 */

#include "common/extra_optimizations.h"

#include "bauhaus/bauhaus.h"
#include "common/darktable.h"
#include "common/gaussian.h"
#include "common/image.h"
#include "common/math.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/imageop_math.h"
#include "develop/pixelpipe.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "gui/presets.h"
#include "iop/iop_api.h"
#ifdef HAVE_DT_GPU
#include "common/gpu/gpu_ops.h"
#endif

#include <gtk/gtk.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

DT_MODULE_INTROSPECTION(2, dt_iop_irdust_params_t)

typedef enum dt_iop_irdust_display_t
{
  DT_IRDUST_DISPLAY_RESULT = 0,
  DT_IRDUST_DISPLAY_MASK   = 1,
  DT_IRDUST_DISPLAY_IR     = 2
} dt_iop_irdust_display_t;

typedef struct dt_iop_irdust_params_t
{
  float sensitivity;        // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 55.0 $DESCRIPTION: "detection sensitivity"
  float mask_expand;        // $MIN: 0.0 $MAX: 6.0   $DEFAULT: 1.5  $DESCRIPTION: "edge expansion"
  float max_radius;         // $MIN: 2.0 $MAX: 48.0  $DEFAULT: 16.0 $DESCRIPTION: "maximum defect size"
  float newton_suppression; // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "anti-Newton's rings"
  float shift_x;            // $MIN: -8.0 $MAX: 8.0  $DEFAULT: 0.0  $DESCRIPTION: "IR horizontal offset (X)"
  float shift_y;            // $MIN: -8.0 $MAX: 8.0  $DEFAULT: 0.0  $DESCRIPTION: "IR vertical offset (Y)"
  gboolean auto_crosstalk;  // $DEFAULT: TRUE $DESCRIPTION: "automatic red-leakage compensation"
  float crosstalk;          // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "red-leakage fine tune"
  float grain_restore;      // $MIN: 0.0 $MAX: 150.0 $DEFAULT: 85.0 $DESCRIPTION: "film grain restoration"
  float shadow_protect;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 30.0 $DESCRIPTION: "dark detail protection"
} dt_iop_irdust_params_t;

typedef dt_iop_irdust_params_t dt_iop_irdust_data_t;

typedef struct dt_iop_irdust_gui_data_t
{
  GtkWidget *status_label;
  GtkWidget *preview_combo;
  GtkWidget *sensitivity;
  GtkWidget *mask_expand;
  GtkWidget *max_radius;
  GtkWidget *newton_suppression;
  GtkWidget *shift_x;
  GtkWidget *shift_y;
  GtkWidget *auto_crosstalk;
  GtkWidget *crosstalk;
  GtkWidget *shadow_protect;
  GtkWidget *grain_restore;
  dt_iop_irdust_display_t display_mode;
} dt_iop_irdust_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  (void)self;
  if(old_version == 1)
  {
    typedef struct dt_iop_irdust_params_v1_t
    {
      float sensitivity;
      float mask_expand;
      float max_radius;
      float newton_suppression;
      float shift_x;
      float shift_y;
      gboolean auto_crosstalk;
      float crosstalk;
      float grain_restore;
    } dt_iop_irdust_params_v1_t;

    const dt_iop_irdust_params_v1_t *o = (const dt_iop_irdust_params_v1_t *)old_params;
    dt_iop_irdust_params_t *n = calloc(1, sizeof(dt_iop_irdust_params_t));
    n->sensitivity        = o->sensitivity;
    n->mask_expand        = o->mask_expand;
    n->max_radius         = o->max_radius;
    n->newton_suppression = o->newton_suppression;
    n->shift_x            = o->shift_x;
    n->shift_y            = o->shift_y;
    n->auto_crosstalk     = o->auto_crosstalk;
    n->crosstalk          = o->crosstalk;
    n->grain_restore      = o->grain_restore;
    n->shadow_protect     = 30.0f;

    *new_params = n;
    *new_params_size = (int32_t)sizeof(dt_iop_irdust_params_t);
    *new_version = 2;
    return 0;
  }
  return 1;
}

const char *name()
{
  return _("infrared dust removal (iSRD)");
}

const char *aliases()
{
  return _("dust|scratch|infrared|isrd|ice|scanner|film|newton");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(
      self,
      _("remove dust, hairs and scratches from 64-bit RGBI film scans using the infrared channel,\n"
        "with sub-pixel IR alignment, anti-Newton's-ring glass-mount suppression and grain synthesis"),
      _("corrective"),
      _("linear, raw or RGB, scene-referred"),
      _("linear, raw or RGB"),
      _("linear, raw or RGB, scene-referred"));
}

int default_group()
{
  return IOP_GROUP_CORRECT | IOP_GROUP_TECHNICAL;
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_ALLOW_TILING;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  (void)self;
  if(piece && piece->dsc_in.cst != IOP_CS_RAW)
    return IOP_CS_RGB;
  if(pipe && (!dt_image_is_raw(&pipe->image) || pipe->dsc.filters == 0u))
    return IOP_CS_RGB;
  return IOP_CS_RAW;
}

typedef struct _irdust_runtime_cfg_t
{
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
  float shadow_protect;
  float sigma_tiny;
  float sigma_med;
  float sigma_broad;
  float sigma_ring;
  uint32_t halo;
} _irdust_runtime_cfg_t;

static inline float _irdust_sample_ir_bilinear(const float *const restrict img,
                                               const float fx,
                                               const float fy,
                                               const int width,
                                               const int height)
{
  const float cx = CLAMP(fx, 0.0f, (float)(width - 1));
  const float cy = CLAMP(fy, 0.0f, (float)(height - 1));
  const int x0 = (int)floorf(cx);
  const int y0 = (int)floorf(cy);
  const int x1 = MIN(x0 + 1, width - 1);
  const int y1 = MIN(y0 + 1, height - 1);
  const float tx = cx - (float)x0;
  const float ty = cy - (float)y0;

  const float v00 = img[((size_t)y0 * (size_t)width + (size_t)x0) * 4 + 3];
  const float v10 = img[((size_t)y0 * (size_t)width + (size_t)x1) * 4 + 3];
  const float v01 = img[((size_t)y1 * (size_t)width + (size_t)x0) * 4 + 3];
  const float v11 = img[((size_t)y1 * (size_t)width + (size_t)x1) * 4 + 3];

  const float top = v00 + (v10 - v00) * tx;
  const float bot = v01 + (v11 - v01) * tx;
  return top + (bot - top) * ty;
}

static inline float _irdust_smoothstep(const float edge0, const float edge1, const float val)
{
  const float denom = fmaxf(edge1 - edge0, 1.0e-6f);
  const float t = CLAMP((val - edge0) / denom, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

static inline float _irdust_hash_u32_to_norm(uint32_t n)
{
  n = (n ^ 61u) ^ (n >> 16u);
  n *= 9u;
  n = n ^ (n >> 4u);
  n *= 0x27d4eb2du;
  n = n ^ (n >> 15u);
  return (float)(n & 0x00FFFFFFu) * (1.0f / 16777215.0f);
}

static inline void _irdust_film_grain_3c(const int gx, const int gy, float out_g[3])
{
  float acc0 = 0.0f, acc1 = 0.0f, acc2 = 0.0f;
  const float wts[3] = { 0.25f, 0.50f, 0.25f };
  for(int dy = -1; dy <= 1; dy++)
  {
    for(int dx = -1; dx <= 1; dx++)
    {
      const uint32_t ux = (uint32_t)MAX(gx + dx, 0);
      const uint32_t uy = (uint32_t)MAX(gy + dy, 0);
      const uint32_t base = uy * 131071u + ux * 8191u;
      const float n0 = _irdust_hash_u32_to_norm(base + 17u) - _irdust_hash_u32_to_norm(base + 53u);
      const float n1 = _irdust_hash_u32_to_norm(base + 97u) - _irdust_hash_u32_to_norm(base + 193u);
      const float n2 = _irdust_hash_u32_to_norm(base + 389u) - _irdust_hash_u32_to_norm(base + 769u);
      const float wt = wts[dy + 1] * wts[dx + 1];
      acc0 += wt * n0;
      acc1 += wt * n1;
      acc2 += wt * n2;
    }
  }
  out_g[0] = acc0 * 4.6f;
  out_g[1] = acc1 * 4.6f;
  out_g[2] = acc2 * 4.6f;
}

static void _irdust_compute_spatial_cfg(const dt_iop_irdust_data_t *const d,
                                        const dt_dev_pixelpipe_iop_t *const piece,
                                        const dt_iop_roi_t *const roi_in,
                                        const int32_t display_mode,
                                        _irdust_runtime_cfg_t *out_cfg)
{
  memset(out_cfg, 0, sizeof(*out_cfg));
  const float roi_scale = CLAMP(roi_in->scale / fmaxf(piece->iscale, 1.0e-4f), 0.04f, 4.0f);

  out_cfg->display_mode = display_mode;
  out_cfg->shift_x = d->shift_x * roi_scale;
  out_cfg->shift_y = d->shift_y * roi_scale;
  out_cfg->expand_radius = (d->mask_expand > 0.05f) ? fmaxf(d->mask_expand * roi_scale, 0.35f) : 0.0f;

  const float max_rad_roi = fmaxf(d->max_radius * roi_scale, 2.5f);
  out_cfg->max_steps = CLAMP((int32_t)ceilf(max_rad_roi * 1.75f + out_cfg->expand_radius + 2.0f), 4, 80);

  out_cfg->sigma_tiny  = fmaxf(0.60f * roi_scale, 0.45f);
  out_cfg->sigma_broad = CLAMP(max_rad_roi * 2.50f, 4.0f, 64.0f);
  out_cfg->sigma_med   = CLAMP(out_cfg->sigma_broad * 0.38f, 1.6f, 20.0f);
  out_cfg->sigma_ring  = CLAMP(out_cfg->sigma_broad * 1.25f, 5.0f, 64.0f);

  const float sens = CLAMP(d->sensitivity * 0.01f, 0.0f, 1.0f);
  if(sens <= 1.0e-3f)
  {
    out_cfg->thresh_high = 10.0f;
    out_cfg->thresh_low  = 10.0f;
  }
  else
  {
    /* Calibrated to scanner IR noise floor (~1.0%): 55% default catches ~3.0% thin curved hairs & soft out-of-focus halos */
    out_cfg->thresh_high = 0.0085f * powf(18.0f, 1.0f - sens);
    out_cfg->thresh_low  = out_cfg->thresh_high * 0.36f;
  }

  out_cfg->newton_weight = CLAMP(d->newton_suppression * 0.01f, 0.0f, 1.0f);
  out_cfg->grain_amount  = CLAMP(d->grain_restore * 0.01f, 0.0f, 1.5f);
  out_cfg->shadow_protect = CLAMP(d->shadow_protect * 0.01f, 0.0f, 1.0f);
  out_cfg->log_r_ref     = -1.2f;
  out_cfg->crosstalk_alpha = CLAMP(d->crosstalk * 0.004f, -0.50f, 0.65f);

  const uint32_t h_calc = (uint32_t)ceilf(out_cfg->sigma_ring * 2.2f) + (uint32_t)out_cfg->max_steps + 8u;
  out_cfg->halo = CLAMP(h_calc, 32u, 224u);
}

/*
 * Fast strided pre-analysis over the input buffer:
 *   1. Verifies that an active 4th infrared channel is actually present
 *      (ignoring 3-ch scans with w == 0 and standard opaque RGBA with flat w == 1).
 *   2. Estimates trimmed Beer-Lambert Red-to-IR dye crosstalk slope (alpha_auto)
 *      and reference mean log(R), immune to dust blackouts and film borders.
 */
static gboolean _irdust_analyze_ir_and_crosstalk(const float *const restrict in,
                                                 const int width,
                                                 const int height,
                                                 const dt_iop_irdust_data_t *const d,
                                                 _irdust_runtime_cfg_t *cfg)
{
  if(width < 4 || height < 4) return FALSE;

  const int step_x = MAX(1, width / 256);
  const int step_y = MAX(1, height / 256);

  float ir_min = 1.0e30f;
  float ir_max = -1.0e30f;
  double sum_lr = 0.0;
  double sum_lir = 0.0;
  size_t count1 = 0;

  DT_OMP_FOR(reduction(min : ir_min) reduction(max : ir_max) reduction(+ : sum_lr, sum_lir, count1) collapse(2))
  for(int y = 0; y < height; y += step_y)
  {
    for(int x = 0; x < width; x += step_x)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      const float r_val = in[idx + 0];
      const float ir_raw = in[idx + 3];
      ir_min = fminf(ir_min, ir_raw);
      ir_max = fmaxf(ir_max, ir_raw);

      if(r_val > 0.001f && r_val < 0.96f && ir_raw > 0.05f)
      {
        const float ir_s = _irdust_sample_ir_bilinear(in, (float)x + cfg->shift_x, (float)y + cfg->shift_y, width, height);
        if(ir_s > 0.05f)
        {
          sum_lr  += (double)logf(r_val);
          sum_lir += (double)logf(ir_s);
          count1  += 1;
        }
      }
    }
  }

  /* Reject 3-channel RGB (w == 0) and flat opaque RGBA (w == 1.0 everywhere) */
  if(ir_max <= 1.0e-4f || (ir_max - ir_min <= 1.0e-4f && ir_min >= 0.9995f))
    return FALSE;

  float mean_lr  = -1.2f;
  float mean_lir = -0.2f;
  if(count1 >= 32)
  {
    mean_lr  = (float)(sum_lr / (double)count1);
    mean_lir = (float)(sum_lir / (double)count1);
  }
  cfg->log_r_ref = mean_lr;

  float alpha_auto = 0.0f;
  if(d->auto_crosstalk && count1 >= 64)
  {
    double cov_r_ir = 0.0;
    double var_r = 0.0;
    size_t count2 = 0;
    const float ir_floor = ir_max * 0.25f;

    DT_OMP_FOR(reduction(+ : cov_r_ir, var_r, count2) collapse(2))
    for(int y = 0; y < height; y += step_y)
    {
      for(int x = 0; x < width; x += step_x)
      {
        const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
        const float r_val = in[idx + 0];
        if(r_val <= 0.001f || r_val >= 0.96f) continue;

        const float ir_s = _irdust_sample_ir_bilinear(in, (float)x + cfg->shift_x, (float)y + cfg->shift_y, width, height);
        if(ir_s <= ir_floor) continue;

        const float lr  = logf(r_val);
        const float lir = logf(ir_s);
        /* Trim deep dust drops so physical defects never bias dye crosstalk slope */
        if(lir < mean_lir - 0.18f) continue;

        const double dr  = (double)(lr - mean_lr);
        const double dir = (double)(lir - mean_lir);
        cov_r_ir += dr * dir;
        var_r    += dr * dr;
        count2   += 1;
      }
    }

    if(count2 >= 64 && var_r > 1.0e-2)
      alpha_auto = CLAMP((float)(cov_r_ir / var_r), 0.0f, 0.45f);
  }

  cfg->crosstalk_alpha = CLAMP(alpha_auto + d->crosstalk * 0.004f, -0.50f, 0.65f);
  return TRUE;
}

static void _irdust_passthrough_clean_w(const float *const restrict in,
                                        float *const restrict out,
                                        const size_t npixels)
{
  DT_OMP_FOR()
  for(size_t k = 0; k < npixels * 4; k += 4)
  {
    out[k + 0] = in[k + 0];
    out[k + 1] = in[k + 1];
    out[k + 2] = in[k + 2];
    out[k + 3] = 0.0f;
  }
}

static int32_t _irdust_query_display_mode(dt_iop_module_t *self,
                                          dt_dev_pixelpipe_t *pipe)
{
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  if(self->dev && self->dev->gui_attached && g && dt_pipe_is_full(pipe))
  {
    dt_iop_gui_enter_critical_section(self);
    const int32_t dm = (int32_t)g->display_mode;
    dt_iop_gui_leave_critical_section(self);
    return dm;
  }
  return (int32_t)DT_IRDUST_DISPLAY_RESULT;
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  (void)self;
  (void)roi_out;
  const dt_iop_irdust_data_t *const d = (const dt_iop_irdust_data_t *)piece->data;
  _irdust_runtime_cfg_t cfg;
  _irdust_compute_spatial_cfg(d, piece, roi_in, 0, &cfg);

  /* in + out + 4 scratch 4c buffers + dt_gaussian internal temp */
  tiling->factor    = 7.5f;
  tiling->factor_cl = 7.5f;
  tiling->maxbuf    = 1.0f;
  tiling->maxbuf_cl = 1.0f;
  tiling->overhead  = 0;
  tiling->overlap   = (int)cfg.halo;
  tiling->align     = 16;
}

static void _irdust_cpu_hysteresis_pass(const float *const restrict src,
                                        float *const restrict dst,
                                        const int width,
                                        const int height)
{
  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      float m = src[idx + 0];
      const float cand = src[idx + 1];

      if(cand > 1.0e-3f && m < cand)
      {
        float nbr_max = 0.0f;
        for(int dy = -2; dy <= 2; dy++)
        {
          const int ny = CLAMP(y + dy, 0, height - 1);
          for(int dx = -2; dx <= 2; dx++)
          {
            const int nx = CLAMP(x + dx, 0, width - 1);
            const float nm = src[((size_t)ny * (size_t)width + (size_t)nx) * 4 + 0];
            if(nm > nbr_max) nbr_max = nm;
          }
        }
        if(nbr_max > 0.20f)
          m = fmaxf(m, cand * fminf(1.0f, nbr_max * 1.25f));
      }

      dst[idx + 0] = m;
      dst[idx + 1] = cand;
      dst[idx + 2] = src[idx + 2];
      dst[idx + 3] = src[idx + 3];
    }
  }
}

static void _irdust_cpu_dilate_pass(const float *const restrict src,
                                    float *const restrict dst,
                                    const int width,
                                    const int height,
                                    const float radius,
                                    const int axis)
{
  if(radius <= 0.05f)
  {
    memcpy(dst, src, (size_t)width * (size_t)height * 4 * sizeof(float));
    return;
  }

  const int irad = MIN((int)ceilf(radius + 1.0f), 16);
  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      float best = src[idx + 0];
      for(int k = -irad; k <= irad; k++)
      {
        const int nx = (axis == 0) ? CLAMP(x + k, 0, width - 1) : x;
        const int ny = (axis == 1) ? CLAMP(y + k, 0, height - 1) : y;
        const float mv = src[((size_t)ny * (size_t)width + (size_t)nx) * 4 + 0];
        const float dist = fabsf((float)k);
        const float falloff = CLAMP(1.0f - fmaxf(0.0f, dist - radius + 0.65f) / 1.15f, 0.0f, 1.0f);
        const float cand = mv * falloff;
        if(cand > best) best = cand;
      }
      dst[idx + 0] = best;
      dst[idx + 1] = src[idx + 1];
      dst[idx + 2] = src[idx + 2];
      dst[idx + 3] = src[idx + 3];
    }
  }
}

static void _irdust_cpu_harmonic_smooth(const float *const restrict src_rep,
                                        const float *const restrict mask_buf,
                                        float *const restrict dst_rep,
                                        const int width,
                                        const int height)
{
  const float k_w[3] = { 0.5f, 1.0f, 0.5f };
  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      const float m = mask_buf[idx + 0];
      if(m <= 0.05f)
      {
        dst_rep[idx + 0] = src_rep[idx + 0];
        dst_rep[idx + 1] = src_rep[idx + 1];
        dst_rep[idx + 2] = src_rep[idx + 2];
        dst_rep[idx + 3] = src_rep[idx + 3];
        continue;
      }

      const float c0 = src_rep[idx + 0];
      const float c1 = src_rep[idx + 1];
      const float c2 = src_rep[idx + 2];
      const float inv_sigma_r2 = 1.0f / (0.012f * (c0 * c0 + c1 * c1 + c2 * c2 + 1.0e-4f));

      float acc0 = 0.0f, acc1 = 0.0f, acc2 = 0.0f, wsum = 0.0f;
      for(int dy = -1; dy <= 1; dy++)
      {
        const int ny = CLAMP(y + dy, 0, height - 1);
        for(int dx = -1; dx <= 1; dx++)
        {
          const int nx = CLAMP(x + dx, 0, width - 1);
          const size_t nidx = ((size_t)ny * (size_t)width + (size_t)nx) * 4;
          const float s0 = src_rep[nidx + 0], s1 = src_rep[nidx + 1], s2 = src_rep[nidx + 2];
          const float d0 = s0 - c0, d1 = s1 - c1, d2 = s2 - c2;
          const float rw = (dx == 0 && dy == 0) ? 1.0f : expf(-(d0 * d0 + d1 * d1 + d2 * d2) * inv_sigma_r2);
          const float wt = k_w[dy + 1] * k_w[dx + 1] * rw;
          acc0 += wt * s0;
          acc1 += wt * s1;
          acc2 += wt * s2;
          wsum += wt;
        }
      }
      const float blend = 0.65f * CLAMP(m, 0.0f, 1.0f);
      dst_rep[idx + 0] = src_rep[idx + 0] + (acc0 / wsum - src_rep[idx + 0]) * blend;
      dst_rep[idx + 1] = src_rep[idx + 1] + (acc1 / wsum - src_rep[idx + 1]) * blend;
      dst_rep[idx + 2] = src_rep[idx + 2] + (acc2 / wsum - src_rep[idx + 2]) * blend;
      dst_rep[idx + 3] = src_rep[idx + 3];
    }
  }
}

/* OpenMP CPU twin matching data/shaders/irdust.slang */
void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const float *const restrict in = (const float *)ivoid;
  float *const restrict out = (float *)ovoid;
  const int width = roi_out->width;
  const int height = roi_out->height;
  const size_t npixels = (size_t)width * (size_t)height;

  if(piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU)
  {
    _irdust_passthrough_clean_w(in, out, npixels);
    return;
  }

  const dt_iop_irdust_data_t *const d = (const dt_iop_irdust_data_t *)piece->data;
  const int32_t display_mode = _irdust_query_display_mode(self, piece->pipe);

  _irdust_runtime_cfg_t cfg;
  _irdust_compute_spatial_cfg(d, piece, roi_in, display_mode, &cfg);

  if(!_irdust_analyze_ir_and_crosstalk(in, width, height, d, &cfg)
     || (cfg.display_mode == 0 && d->sensitivity <= 0.1f))
  {
    _irdust_passthrough_clean_w(in, out, npixels);
    return;
  }

  if(cfg.display_mode != DT_IRDUST_DISPLAY_RESULT)
    piece->pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU;

  float *feat     = dt_alloc_align_float(npixels * 4);
  float *ir_tiny  = dt_alloc_align_float(npixels * 4);
  float *bg_med   = dt_alloc_align_float(npixels * 4);
  float *bg_broad = dt_alloc_align_float(npixels * 4);

  if(!feat || !ir_tiny || !bg_med || !bg_broad)
  {
    dt_free_align(feat);
    dt_free_align(ir_tiny);
    dt_free_align(bg_med);
    dt_free_align(bg_broad);
    _irdust_passthrough_clean_w(in, out, npixels);
    return;
  }

  /* 1. Sub-pixel IR shift + Beer-Lambert Red->IR log crosstalk removal */
  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      const float ir_shifted = _irdust_sample_ir_bilinear(in, (float)x + cfg.shift_x, (float)y + cfg.shift_y, width, height);
      const float log_ir = logf(fmaxf(ir_shifted, 1.0e-4f));
      const float lr_c = logf(fmaxf(in[idx + 0], 1.0e-4f));
      const float lr_l = logf(fmaxf(in[((size_t)y * (size_t)width + (size_t)MAX(x - 1, 0)) * 4 + 0], 1.0e-4f));
      const float lr_r = logf(fmaxf(in[((size_t)y * (size_t)width + (size_t)MIN(x + 1, width - 1)) * 4 + 0], 1.0e-4f));
      const float lr_u = logf(fmaxf(in[((size_t)MAX(y - 1, 0) * (size_t)width + (size_t)x) * 4 + 0], 1.0e-4f));
      const float lr_d = logf(fmaxf(in[((size_t)MIN(y + 1, height - 1) * (size_t)width + (size_t)x) * 4 + 0], 1.0e-4f));
      const float log_r = 0.50f * lr_c + 0.125f * (lr_l + lr_r + lr_u + lr_d);
      const float log_ir_clean = log_ir - cfg.crosstalk_alpha * (log_r - cfg.log_r_ref);
      const float ir_vis = CLAMP(expf(log_ir_clean), 0.0f, 1.5f);

      feat[idx + 0] = log_ir_clean;
      feat[idx + 1] = log_ir_clean;
      feat[idx + 2] = ir_vis;
      feat[idx + 3] = 0.2126f * in[idx + 0] + 0.7152f * in[idx + 1] + 0.0722f * in[idx + 2];
    }
  }

  /* 2. Multi-scale Gaussian blurs (tiny pre-denoise, broad background) */
  const dt_aligned_pixel_t cmax_any = { 1.0e9f, 1.0e9f, 1.0e9f, 1.0e9f };
  const dt_aligned_pixel_t cmin_any = { -1.0e9f, -1.0e9f, -1.0e9f, -1.0e9f };
  const dt_aligned_pixel_t cmin_pos = { 0.0f, 0.0f, 0.0f, 0.0f };

  dt_gaussian_t *g_tiny  = dt_gaussian_init(width, height, 4, cmax_any, cmin_any, cfg.sigma_tiny, DT_IOP_GAUSSIAN_ZERO);
  dt_gaussian_t *g_broad = dt_gaussian_init(width, height, 4, cmax_any, cmin_any, cfg.sigma_broad, DT_IOP_GAUSSIAN_ZERO);
  if(g_tiny)  { dt_gaussian_blur_4c(g_tiny, feat, ir_tiny);   dt_gaussian_free(g_tiny); }
  else memcpy(ir_tiny, feat, npixels * 4 * sizeof(float));
  if(g_broad) { dt_gaussian_blur_4c(g_broad, feat, bg_broad); dt_gaussian_free(g_broad); }
  else memcpy(bg_broad, feat, npixels * 4 * sizeof(float));

  /* 3. Positive interference crest & raw dust optical-density dip -> ir_tiny (reused as nr_buf) */
  DT_OMP_FOR()
  for(size_t k = 0; k < npixels * 4; k += 4)
  {
    const float l_bg = bg_broad[k + 0];
    const float pos_crest = fmaxf(0.0f, (ir_tiny[k + 0] - bg_broad[k + 0]) - 0.012f);
    const float l_sig = 0.90f * feat[k + 0] + 0.10f * ir_tiny[k + 0];
    const float d_raw = fmaxf(0.0f, l_bg - l_sig);

    ir_tiny[k + 0] = pos_crest;
    ir_tiny[k + 1] = d_raw;
    ir_tiny[k + 2] = feat[k + 2];
    ir_tiny[k + 3] = feat[k + 3];
  }

  /* 4. Smooth positive Newton's-ring crest envelope: ir_tiny -> feat (ring_env) */
  dt_gaussian_t *g_ring = dt_gaussian_init(width, height, 4, cmax_any, cmin_pos, cfg.sigma_ring, DT_IOP_GAUSSIAN_ZERO);
  if(g_ring) { dt_gaussian_blur_4c(g_ring, ir_tiny, feat); dt_gaussian_free(g_ring); }
  else memcpy(feat, ir_tiny, npixels * 4 * sizeof(float));

  /* 5. Cancel symmetric Newton's ring troughs & seed core/candidate hysteresis masks -> bg_med */
  const float nr_gain = 4.5f * cfg.newton_weight;
  const float hi_lo = cfg.thresh_high * 0.85f;
  const float hi_hi = cfg.thresh_high * 1.15f;
  const float lo_lo = cfg.thresh_low * 0.85f;
  const float lo_hi = fmaxf(cfg.thresh_high, cfg.thresh_low * 1.05f);

  DT_OMP_FOR()
  for(size_t k = 0; k < npixels * 4; k += 4)
  {
    const float dark_factor = 1.0f - _irdust_smoothstep(0.01f, 0.18f, ir_tiny[k + 3]);
    const float shadow_pen = cfg.shadow_protect * 0.42f * dark_factor;
    const float d_clean = fmaxf(0.0f, ir_tiny[k + 1] - nr_gain * feat[k + 0] - shadow_pen);
    bg_med[k + 0] = _irdust_smoothstep(hi_lo, hi_hi, d_clean);
    bg_med[k + 1] = _irdust_smoothstep(lo_lo, lo_hi, d_clean);
    bg_med[k + 2] = ir_tiny[k + 2];
    bg_med[k + 3] = d_clean;
  }

  /* 6. Connected 5x5 hysteresis propagation (4 ping-pong passes for long thin curved hairs) */
  for(int hp = 0; hp < 2; hp++)
  {
    _irdust_cpu_hysteresis_pass(bg_med, bg_broad, width, height);
    _irdust_cpu_hysteresis_pass(bg_broad, bg_med, width, height);
  }

  /* 7. Separable soft morphological dilation (H then V) -> final mask in bg_med */
  _irdust_cpu_dilate_pass(bg_med, bg_broad, width, height, cfg.expand_radius, 0);
  _irdust_cpu_dilate_pass(bg_broad, bg_med, width, height, cfg.expand_radius, 1);

  /* 8. 8-Directional edge-guided ray inpainting + local grain RMS -> bg_broad */
  const int dirs_x[8] = { 1, 0, 1,  1, 2, 1,  2, -1 };
  const int dirs_y[8] = { 0, 1, 1, -1, 1, 2, -1,  2 };
  const float dir_len[8] = { 1.0f, 1.0f, 1.41421356f, 1.41421356f,
                             2.23606798f, 2.23606798f, 2.23606798f, 2.23606798f };
  const int max_s = MAX(cfg.max_steps, 4);

  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      const float r0 = in[idx + 0];
      const float g0 = in[idx + 1];
      const float b0 = in[idx + 2];
      const float m  = CLAMP(bg_med[idx + 0], 0.0f, 1.0f);

      if(cfg.display_mode == DT_IRDUST_DISPLAY_IR)
      {
        const float v = sqrtf(CLAMP(bg_med[idx + 2], 0.0f, 1.0f));
        bg_broad[idx + 0] = v;
        bg_broad[idx + 1] = v;
        bg_broad[idx + 2] = v;
        bg_broad[idx + 3] = 0.0f;
        continue;
      }
      if(cfg.display_mode == DT_IRDUST_DISPLAY_MASK)
      {
        const float alpha = CLAMP(m * 0.88f, 0.0f, 0.88f);
        const float bgr = sqrtf(CLAMP(r0, 0.0f, 1.0f)) * 0.75f;
        const float bgg = sqrtf(CLAMP(g0, 0.0f, 1.0f)) * 0.75f;
        const float bgb = sqrtf(CLAMP(b0, 0.0f, 1.0f)) * 0.75f;
        bg_broad[idx + 0] = bgr + (1.00f - bgr) * alpha;
        bg_broad[idx + 1] = bgg + (0.05f - bgg) * alpha;
        bg_broad[idx + 2] = bgb + (0.12f - bgb) * alpha;
        bg_broad[idx + 3] = 0.0f;
        continue;
      }

      if(m <= 1.0e-4f)
      {
        bg_broad[idx + 0] = r0;
        bg_broad[idx + 1] = g0;
        bg_broad[idx + 2] = b0;
        bg_broad[idx + 3] = 0.0f;
        continue;
      }

      float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_w = 0.0f;
      float fb_r = 0.0f, fb_g = 0.0f, fb_b = 0.0f, fb_w = 0.0f;
      float gm_r = 0.0f, gm_g = 0.0f, gm_b = 0.0f;
      float gm2_r = 0.0f, gm2_g = 0.0f, gm2_b = 0.0f;
      float g_cnt = 0.0f;

      for(int dir = 0; dir < 8; dir++)
      {
        const int dx = dirs_x[dir];
        const int dy = dirs_y[dir];
        const float ulen = dir_len[dir];
        const int lim = MAX(2, (int)((float)max_s / ulen + 0.5f));

        gboolean found_p = FALSE;
        float cpr = r0, cpg = g0, cpb = b0;
        float dp = (float)max_s, wp_clean = 0.0f;

        for(int step = 1; step <= lim; step++)
        {
          const int nx = x + dx * step;
          const int ny = y + dy * step;
          if(nx < 0 || ny < 0 || nx >= width || ny >= height) break;
          const size_t nidx = ((size_t)ny * (size_t)width + (size_t)nx) * 4;
          const float nm = bg_med[nidx + 0];
          const float ncr = in[nidx + 0], ncg = in[nidx + 1], ncb = in[nidx + 2];
          if(nm < 0.85f)
          {
            const float fw = (1.0f - nm) / ((float)step * ulen);
            fb_r += ncr * fw; fb_g += ncg * fw; fb_b += ncb * fw; fb_w += fw;
          }
          if(nm < 0.15f)
          {
            found_p = TRUE;
            cpr = ncr; cpg = ncg; cpb = ncb;
            dp = (float)step * ulen;
            wp_clean = 1.0f - nm;
            break;
          }
        }

        gboolean found_n = FALSE;
        float cnr = r0, cng = g0, cnb = b0;
        float dn = (float)max_s, wn_clean = 0.0f;

        for(int step = 1; step <= lim; step++)
        {
          const int nx = x - dx * step;
          const int ny = y - dy * step;
          if(nx < 0 || ny < 0 || nx >= width || ny >= height) break;
          const size_t nidx = ((size_t)ny * (size_t)width + (size_t)nx) * 4;
          const float nm = bg_med[nidx + 0];
          const float ncr = in[nidx + 0], ncg = in[nidx + 1], ncb = in[nidx + 2];
          if(nm < 0.85f)
          {
            const float fw = (1.0f - nm) / ((float)step * ulen);
            fb_r += ncr * fw; fb_g += ncg * fw; fb_b += ncb * fw; fb_w += fw;
          }
          if(nm < 0.15f)
          {
            found_n = TRUE;
            cnr = ncr; cng = ncg; cnb = ncb;
            dn = (float)step * ulen;
            wn_clean = 1.0f - nm;
            break;
          }
        }

        if(found_p && found_n)
        {
          const float span = fmaxf(dp + dn, 1.0e-4f);
          const float ir_c = (dn * cpr + dp * cnr) / span;
          const float ig_c = (dn * cpg + dp * cng) / span;
          const float ib_c = (dn * cpb + dp * cnb) / span;
          const float df_r = cpr - cnr, df_g = cpg - cng, df_b = cpb - cnb;
          const float av_r = 0.5f * (cpr + cnr), av_g = 0.5f * (cpg + cng), av_b = 0.5f * (cpb + cnb);
          const float rel_diff2 = (df_r * df_r + df_g * df_g + df_b * df_b)
                                / (av_r * av_r + av_g * av_g + av_b * av_b + 1.0e-4f);
          const float edge_cost = rel_diff2 + 1.0e-3f;
          const float w = (wp_clean * wn_clean) / (span * sqrtf(span) * edge_cost * edge_cost);
          sum_r += ir_c * w;
          sum_g += ig_c * w;
          sum_b += ib_c * w;
          sum_w += w;

          g_cnt += 1.0f;
          const float d1r = cpr - gm_r, d1g = cpg - gm_g, d1b = cpb - gm_b;
          gm_r += d1r / g_cnt; gm_g += d1g / g_cnt; gm_b += d1b / g_cnt;
          gm2_r += d1r * (cpr - gm_r); gm2_g += d1g * (cpg - gm_g); gm2_b += d1b * (cpb - gm_b);

          g_cnt += 1.0f;
          const float d2r = cnr - gm_r, d2g = cng - gm_g, d2b = cnb - gm_b;
          gm_r += d2r / g_cnt; gm_g += d2g / g_cnt; gm_b += d2b / g_cnt;
          gm2_r += d2r * (cnr - gm_r); gm2_g += d2g * (cng - gm_g); gm2_b += d2b * (cnb - gm_b);
        }
        else if(found_p)
        {
          const float w = (0.15f * wp_clean) / (dp * dp + 1.0f);
          sum_r += cpr * w; sum_g += cpg * w; sum_b += cpb * w; sum_w += w;
        }
        else if(found_n)
        {
          const float w = (0.15f * wn_clean) / (dn * dn + 1.0f);
          sum_r += cnr * w; sum_g += cng * w; sum_b += cnb * w; sum_w += w;
        }
      }

      float rep_r = r0, rep_g = g0, rep_b = b0;
      if(sum_w > 1.0e-12f)
      {
        rep_r = sum_r / sum_w; rep_g = sum_g / sum_w; rep_b = sum_b / sum_w;
      }
      else if(fb_w > 1.0e-12f)
      {
        rep_r = fb_r / fb_w; rep_g = fb_g / fb_w; rep_b = fb_b / fb_w;
      }

      float grain_rms = 0.0f;
      if(g_cnt >= 4.0f)
      {
        const float vr = fmaxf(gm2_r / (g_cnt - 1.0f), 0.0f);
        const float vg = fmaxf(gm2_g / (g_cnt - 1.0f), 0.0f);
        const float vb = fmaxf(gm2_b / (g_cnt - 1.0f), 0.0f);
        const float luma_std = sqrtf(0.2126f * vr + 0.7152f * vg + 0.0722f * vb);
        const float luma_ref = fmaxf(0.2126f * rep_r + 0.7152f * rep_g + 0.0722f * rep_b, 1.0e-3f);
        grain_rms = fminf(luma_std, 0.045f * luma_ref);
      }

      bg_broad[idx + 0] = rep_r;
      bg_broad[idx + 1] = rep_g;
      bg_broad[idx + 2] = rep_b;
      bg_broad[idx + 3] = grain_rms;
    }
  }

  /* 9. Masked harmonic diffusion inside repaired patches (2 ping-pong passes) */
  if(cfg.display_mode == DT_IRDUST_DISPLAY_RESULT)
  {
    _irdust_cpu_harmonic_smooth(bg_broad, bg_med, feat, width, height);
    _irdust_cpu_harmonic_smooth(feat, bg_med, bg_broad, width, height);
  }

  /* 10. Final variance-preserving real film patch-grain transfer & blend -> out (w = 0.0f) */
  const int gx0 = roi_in->x;
  const int gy0 = roi_in->y;
  const int grain_D = MAX(14, MIN(cfg.max_steps + 4, 48));
  const int grain_ox[8] = {  grain_D, -grain_D,        0,        0,  grain_D, -grain_D,  grain_D, -grain_D };
  const int grain_oy[8] = {        0,        0,  grain_D, -grain_D,  grain_D, -grain_D, -grain_D,  grain_D };

  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < height; y++)
  {
    for(int x = 0; x < width; x++)
    {
      const size_t idx = ((size_t)y * (size_t)width + (size_t)x) * 4;
      if(cfg.display_mode != DT_IRDUST_DISPLAY_RESULT)
      {
        out[idx + 0] = bg_broad[idx + 0];
        out[idx + 1] = bg_broad[idx + 1];
        out[idx + 2] = bg_broad[idx + 2];
        out[idx + 3] = 0.0f;
        continue;
      }

      const float m = CLAMP(bg_med[idx + 0], 0.0f, 1.0f);
      if(m <= 1.0e-4f)
      {
        out[idx + 0] = in[idx + 0];
        out[idx + 1] = in[idx + 1];
        out[idx + 2] = in[idx + 2];
        out[idx + 3] = 0.0f;
        continue;
      }

      float rr = bg_broad[idx + 0];
      float rg = bg_broad[idx + 1];
      float rb = bg_broad[idx + 2];
      const float g_rms = bg_broad[idx + 3];

      if(cfg.grain_amount > 1.0e-3f)
      {
        const float inv_color_tol = 1.0f / (0.045f * (rr * rr + rg * rg + rb * rb + 2.0e-3f));
        float sum_gr = 0.0f, sum_gg = 0.0f, sum_gb = 0.0f;
        float sum_w = 0.0f, sum_w2 = 0.0f;

        for(int k = 0; k < 8; k++)
        {
          const int sx = x + grain_ox[k];
          const int sy = y + grain_oy[k];
          if(sx < 4 || sy < 4 || sx >= width - 4 || sy >= height - 4) continue;

          const size_t sidx = ((size_t)sy * (size_t)width + (size_t)sx) * 4;
          if(bg_med[sidx + 0] > 0.05f) continue;

          float mr = 0.0f, mg = 0.0f, mb = 0.0f, mcnt = 0.0f;
          gboolean clean_patch = TRUE;
          for(int dy = -4; dy <= 4; dy += 2)
          {
            for(int dx = -4; dx <= 4; dx += 2)
            {
              const size_t nidx = ((size_t)(sy + dy) * (size_t)width + (size_t)(sx + dx)) * 4;
              if(bg_med[nidx + 0] > 0.10f)
              {
                clean_patch = FALSE;
                break;
              }
              mr += in[nidx + 0];
              mg += in[nidx + 1];
              mb += in[nidx + 2];
              mcnt += 1.0f;
            }
            if(!clean_patch) break;
          }
          if(!clean_patch || mcnt < 1.0f) continue;

          mr /= mcnt; mg /= mcnt; mb /= mcnt;
          const float gr_r = in[sidx + 0] - mr;
          const float gr_g = in[sidx + 1] - mg;
          const float gr_b = in[sidx + 2] - mb;
          const float cdr = mr - rr, cdg = mg - rg, cdb = mb - rb;
          const float w = expf(-(cdr * cdr + cdg * cdg + cdb * cdb) * inv_color_tol) + 1.0e-3f;

          sum_gr += w * gr_r;
          sum_gg += w * gr_g;
          sum_gb += w * gr_b;
          sum_w  += w;
          sum_w2 += w * w;
        }

        if(sum_w > 1.0e-4f && sum_w2 > 1.0e-8f)
        {
          const float inv_l2 = cfg.grain_amount / sqrtf(sum_w2);
          rr = fmaxf(0.0f, rr + sum_gr * inv_l2);
          rg = fmaxf(0.0f, rg + sum_gg * inv_l2);
          rb = fmaxf(0.0f, rb + sum_gb * inv_l2);
        }
        else if(g_rms > 0.0f)
        {
          float gr[3];
          _irdust_film_grain_3c(gx0 + x, gy0 + y, gr);
          const float amp = cfg.grain_amount * g_rms;
          rr = fmaxf(0.0f, rr + gr[0] * amp);
          rg = fmaxf(0.0f, rg + gr[1] * amp);
          rb = fmaxf(0.0f, rb + gr[2] * amp);
        }
      }

      out[idx + 0] = in[idx + 0] + (rr - in[idx + 0]) * m;
      out[idx + 1] = in[idx + 1] + (rg - in[idx + 1]) * m;
      out[idx + 2] = in[idx + 2] + (rb - in[idx + 2]) * m;
      out[idx + 3] = 0.0f;
    }
  }

  dt_free_align(feat);
  dt_free_align(ir_tiny);
  dt_free_align(bg_med);
  dt_free_align(bg_broad);
}

#ifdef HAVE_DT_GPU
typedef struct _irdust_gpu_tile_ctx_t
{
  dt_gpu_irdust_params_t gp;
  int32_t roi_x0;
  int32_t roi_y0;
} _irdust_gpu_tile_ctx_t;

static dt_gpu_status_t _irdust_gpu_tile(dt_gpu_ctx_t *ctx,
                                        dt_gpu_image_t *tile_in,
                                        dt_gpu_image_t *tile_out,
                                        const dt_gpu_tile_rect_t *rect,
                                        void *user_data)
{
  const _irdust_gpu_tile_ctx_t *tctx = (const _irdust_gpu_tile_ctx_t *)user_data;
  dt_gpu_irdust_params_t local_p = tctx->gp;
  local_p.tile_x0 = tctx->roi_x0 + (rect ? (int32_t)rect->in_x : 0);
  local_p.tile_y0 = tctx->roi_y0 + (rect ? (int32_t)rect->in_y : 0);
  return dt_gpu_op_irdust(ctx, tile_in, tile_out, &local_p);
}

int process_gpu(dt_iop_module_t *self,
                dt_dev_pixelpipe_iop_t *piece,
                const void *const ivoid,
                void *const ovoid,
                const dt_iop_roi_t *const roi_in,
                const dt_iop_roi_t *const roi_out)
{
  if(piece->colors != 4) return DT_GPU_ERR_UNAVAILABLE;

  const float *const restrict in = (const float *)ivoid;
  float *const restrict out = (float *)ovoid;
  const int width = roi_out->width;
  const int height = roi_out->height;
  const size_t npixels = (size_t)width * (size_t)height;

  if(piece->pipe->mask_display == DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU)
  {
    _irdust_passthrough_clean_w(in, out, npixels);
    return DT_GPU_OK;
  }

  const dt_iop_irdust_data_t *const d = (const dt_iop_irdust_data_t *)piece->data;
  const int32_t display_mode = _irdust_query_display_mode(self, piece->pipe);

  _irdust_runtime_cfg_t cfg;
  _irdust_compute_spatial_cfg(d, piece, roi_in, display_mode, &cfg);

  if(!_irdust_analyze_ir_and_crosstalk(in, width, height, d, &cfg)
     || (cfg.display_mode == 0 && d->sensitivity <= 0.1f))
  {
    _irdust_passthrough_clean_w(in, out, npixels);
    return DT_GPU_OK;
  }

  if(cfg.display_mode != DT_IRDUST_DISPLAY_RESULT)
    piece->pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_PASSTHRU;

  _irdust_gpu_tile_ctx_t tctx = { 0 };
  tctx.roi_x0             = roi_in->x;
  tctx.roi_y0             = roi_in->y;
  tctx.gp.display_mode    = cfg.display_mode;
  tctx.gp.max_steps       = cfg.max_steps;
  tctx.gp.shift_x         = cfg.shift_x;
  tctx.gp.shift_y         = cfg.shift_y;
  tctx.gp.crosstalk_alpha = cfg.crosstalk_alpha;
  tctx.gp.log_r_ref       = cfg.log_r_ref;
  tctx.gp.newton_weight   = cfg.newton_weight;
  tctx.gp.thresh_high     = cfg.thresh_high;
  tctx.gp.thresh_low      = cfg.thresh_low;
  tctx.gp.expand_radius   = cfg.expand_radius;
  tctx.gp.grain_amount    = cfg.grain_amount;
  tctx.gp.shadow_protect  = cfg.shadow_protect;
  tctx.gp.sigma_tiny      = cfg.sigma_tiny;
  tctx.gp.sigma_med       = cfg.sigma_med;
  tctx.gp.sigma_broad     = cfg.sigma_broad;
  tctx.gp.sigma_ring      = cfg.sigma_ring;

  dt_gpu_tile_config_t tile_cfg = { 0 };
  tile_cfg.img_width     = (uint32_t)width;
  tile_cfg.img_height    = (uint32_t)height;
  tile_cfg.in_bpp        = 16;
  tile_cfg.out_bpp       = 16;
  tile_cfg.buffer_factor = 8.5f; /* in + out + 6 device-private float4 buffers */
  tile_cfg.overlap       = cfg.halo;
  tile_cfg.align         = 16;

  const size_t row_bytes = (size_t)roi_in->width * 16;
  return (int)dt_gpu_run_tiled_2d(darktable.gpu, &tile_cfg, ivoid, row_bytes, ovoid, row_bytes,
                                  _irdust_gpu_tile, &tctx, NULL);
}
#endif

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_irdust_params_t *p = (const dt_iop_irdust_params_t *)p1;
  dt_iop_irdust_data_t *d = (dt_iop_irdust_data_t *)piece->data;
  *d = *p;

  /* Never run on 1-channel Bayer / X-Trans camera sensor mosaic buffers */
  if(pipe->dsc.filters != 0u)
    piece->enabled = FALSE;

  /* No OpenCL kernel exists; GPU runs via Khronos Slang Metal/Vulkan process_gpu */
  piece->process_cl_ready = FALSE;

  const int32_t dm = _irdust_query_display_mode(self, pipe);
  piece->extra_hash = (dm != (int32_t)DT_IRDUST_DISPLAY_RESULT)
                        ? dt_hash(DT_INITHASH, &dm, sizeof(dm))
                        : 0;
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  (void)self;
  (void)pipe;
  piece->data = calloc(1, sizeof(dt_iop_irdust_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  (void)self;
  (void)pipe;
  free(piece->data);
  piece->data = NULL;
}

void init_presets(dt_iop_module_so_t *self)
{
  dt_database_start_transaction(darktable.db);

  dt_gui_presets_add_generic(
      _("color negative (standard)"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 55.0f,
        .mask_expand        = 1.5f,
        .max_radius         = 16.0f,
        .newton_suppression = 35.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 0.0f,
        .grain_restore      = 85.0f,
        .shadow_protect     = 15.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_gui_presets_add_generic(
      _("cinema film (ECN-2)"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 50.0f,
        .mask_expand        = 1.5f,
        .max_radius         = 16.0f,
        .newton_suppression = 40.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 10.0f,
        .grain_restore      = 90.0f,
        .shadow_protect     = 35.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_gui_presets_add_generic(
      _("reversal slide (thin / normal, e.g. RDP3)"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 52.0f,
        .mask_expand        = 1.5f,
        .max_radius         = 16.0f,
        .newton_suppression = 45.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 5.0f,
        .grain_restore      = 85.0f,
        .shadow_protect     = 45.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_gui_presets_add_generic(
      _("reversal slide (dense / RVP / Velvia / Kodachrome)"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 48.0f,
        .mask_expand        = 1.4f,
        .max_radius         = 14.0f,
        .newton_suppression = 50.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 15.0f,
        .grain_restore      = 85.0f,
        .shadow_protect     = 80.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_gui_presets_add_generic(
      _("glass mount (strong anti-Newton's rings)"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 52.0f,
        .mask_expand        = 1.5f,
        .max_radius         = 16.0f,
        .newton_suppression = 85.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 0.0f,
        .grain_restore      = 85.0f,
        .shadow_protect     = 35.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_gui_presets_add_generic(
      _("fine micro-dust & hairs"), self->op, self->version(),
      &(dt_iop_irdust_params_t){
        .sensitivity        = 70.0f,
        .mask_expand        = 1.8f,
        .max_radius         = 22.0f,
        .newton_suppression = 50.0f,
        .shift_x            = 0.0f,
        .shift_y            = 0.0f,
        .auto_crosstalk     = TRUE,
        .crosstalk          = 0.0f,
        .grain_restore      = 95.0f,
        .shadow_protect     = 30.0f,
      },
      sizeof(dt_iop_irdust_params_t), TRUE, DEVELOP_BLEND_CS_NONE);

  dt_database_release_transaction(darktable.db);
}

static void _irdust_update_status_banner(dt_iop_module_t *self)
{
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  if(!g || !g->status_label || !self->dev) return;

  const gboolean has_ir = (self->dev->image_storage.flags & DT_IMAGE_HAS_IR) != 0;
  if(has_ir)
  {
    gtk_label_set_text(
        GTK_LABEL(g->status_label),
        _("✓ infrared layer detected (not for B&W film)"));
  }
  else
  {
    gtk_label_set_text(
        GTK_LABEL(g->status_label),
        _("file does not contain an infrared layer"));
  }
}

static void _irdust_preview_mode_changed(GtkWidget *widget, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  if(!g) return;

  const int sel = CLAMP(dt_bauhaus_combobox_get(widget), 0, 2);
  dt_iop_gui_enter_critical_section(self);
  const gboolean changed = ((int)g->display_mode != sel);
  g->display_mode = (dt_iop_irdust_display_t)sel;
  dt_iop_gui_leave_critical_section(self);

  if(changed && self->enabled && self->dev)
    dt_dev_reprocess_center(self->dev, self->iop_order);
}

void gui_focus(dt_iop_module_t *self, gboolean in)
{
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  if(!g) return;

  if(!in)
  {
    dt_iop_gui_enter_critical_section(self);
    const gboolean was_preview = (g->display_mode != DT_IRDUST_DISPLAY_RESULT);
    g->display_mode = DT_IRDUST_DISPLAY_RESULT;
    dt_iop_gui_leave_critical_section(self);

    if(was_preview)
    {
      ++darktable.gui->reset;
      dt_bauhaus_combobox_set(g->preview_combo, (int)DT_IRDUST_DISPLAY_RESULT);
      --darktable.gui->reset;
      if(self->dev)
        dt_dev_reprocess_center(self->dev, self->iop_order);
    }
  }
}

void gui_reset(dt_iop_module_t *self)
{
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  if(!g) return;

  dt_iop_gui_enter_critical_section(self);
  const gboolean was_preview = (g->display_mode != DT_IRDUST_DISPLAY_RESULT);
  g->display_mode = DT_IRDUST_DISPLAY_RESULT;
  dt_iop_gui_leave_critical_section(self);

  ++darktable.gui->reset;
  dt_bauhaus_combobox_set(g->preview_combo, (int)DT_IRDUST_DISPLAY_RESULT);
  --darktable.gui->reset;

  if(was_preview && self->dev)
  {
    if(self->dev->full.pipe)
    {
      const uint32_t ord = (self->iop_order < 0) ? 0u : (uint32_t)self->iop_order;
      if(ord < self->dev->full.pipe->cache_obsolete_order)
        self->dev->full.pipe->cache_obsolete_order = ord;
    }
    dt_dev_pixelpipe_screen_cache_clear(self->dev->image_storage.id);
  }
}

void gui_update(dt_iop_module_t *self)
{
  dt_iop_irdust_gui_data_t *g = (dt_iop_irdust_gui_data_t *)self->gui_data;
  dt_iop_irdust_params_t *p = (dt_iop_irdust_params_t *)self->params;
  if(!g || !p) return;

  dt_bauhaus_toggle_set(g->auto_crosstalk, p->auto_crosstalk);
  dt_bauhaus_combobox_set(g->preview_combo, (int)g->display_mode);
  _irdust_update_status_banner(self);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_irdust_gui_data_t *g = IOP_GUI_ALLOC(irdust);
  g->display_mode = DT_IRDUST_DISPLAY_RESULT;

  self->widget = dt_gui_vbox();

  g->status_label = gtk_label_new("");
  gtk_label_set_line_wrap(GTK_LABEL(g->status_label), TRUE);
  gtk_label_set_line_wrap_mode(GTK_LABEL(g->status_label), PANGO_WRAP_WORD_CHAR);
  gtk_label_set_xalign(GTK_LABEL(g->status_label), 0.0f);
  gtk_widget_set_margin_bottom(g->status_label, DT_PIXEL_APPLY_DPI(4));
  dt_gui_box_add(self->widget, g->status_label);

  DT_BAUHAUS_COMBOBOX_NEW_FULL(
      g->preview_combo, self, NULL, N_("preview mode"),
      _("choose live diagnostic view while tuning alignment, sensitivity and anti-Newton's-ring suppression\n"
        "(automatically returns to repaired image when leaving the module; never affects exports)"),
      0, _irdust_preview_mode_changed, self,
      N_("repaired image"),
      N_("highlight defects (red overlay)"),
      N_("infrared channel (cleaned)"));
  dt_gui_box_add(self->widget, g->preview_combo);

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "defect detection")));

  g->sensitivity = dt_bauhaus_slider_from_params(self, "sensitivity");
  dt_bauhaus_slider_set_format(g->sensitivity, "%");
  dt_bauhaus_slider_set_digits(g->sensitivity, 1);
  gtk_widget_set_tooltip_text(
      g->sensitivity,
      _("infrared optical-density threshold for detecting dust, hairs and scratches.\n"
        "higher values catch fainter micro-dust; lower values restrict repair to opaque defects"));

  g->mask_expand = dt_bauhaus_slider_from_params(self, "mask_expand");
  dt_bauhaus_slider_set_format(g->mask_expand, _(" px"));
  dt_bauhaus_slider_set_digits(g->mask_expand, 2);
  gtk_widget_set_tooltip_text(
      g->mask_expand,
      _("expand and feather the defect mask outward (in full-resolution scanner pixels)\n"
        "to cover diffraction halos around dust edges"));

  g->max_radius = dt_bauhaus_slider_from_params(self, "max_radius");
  dt_bauhaus_slider_set_format(g->max_radius, _(" px"));
  dt_bauhaus_slider_set_digits(g->max_radius, 1);
  dt_bauhaus_slider_set_soft_range(g->max_radius, 4.0f, 32.0f);
  gtk_widget_set_tooltip_text(
      g->max_radius,
      _("maximum expected dust radius or scratch width in scanner pixels.\n"
        "controls background estimation scale and directional ray-inpainting search range"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "glass mount & interference")));

  g->newton_suppression = dt_bauhaus_slider_from_params(self, "newton_suppression");
  dt_bauhaus_slider_set_format(g->newton_suppression, "%");
  dt_bauhaus_slider_set_digits(g->newton_suppression, 1);
  gtk_widget_set_tooltip_text(
      g->newton_suppression,
      _("suppress Newton's rings caused by glass-mounted scanning.\n"
        "narrow-band infrared LEDs create symmetric bright/dark interference fringes between glass and film;\n"
        "increasing this cancels oscillatory IR rings so they are not mistaken for scratches,\n"
        "while preserving one-sided real dust absorption dips"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "infrared alignment & crosstalk")));

  g->shift_x = dt_bauhaus_slider_from_params(self, "shift_x");
  dt_bauhaus_slider_set_format(g->shift_x, _(" px"));
  dt_bauhaus_slider_set_digits(g->shift_x, 2);
  dt_bauhaus_slider_set_soft_range(g->shift_x, -4.0f, 4.0f);
  gtk_widget_set_tooltip_text(
      g->shift_x,
      _("sub-pixel horizontal offset of the infrared pass relative to RGB.\n"
        "switch preview mode to 'highlight defects (red overlay)' to align red markers onto dust specks"));

  g->shift_y = dt_bauhaus_slider_from_params(self, "shift_y");
  dt_bauhaus_slider_set_format(g->shift_y, _(" px"));
  dt_bauhaus_slider_set_digits(g->shift_y, 2);
  dt_bauhaus_slider_set_soft_range(g->shift_y, -4.0f, 4.0f);
  gtk_widget_set_tooltip_text(
      g->shift_y,
      _("sub-pixel vertical offset of the infrared pass relative to RGB.\n"
        "useful on two-pass flatbed scanners where stepping motor backlash shifts the IR channel"));

  g->auto_crosstalk = dt_bauhaus_toggle_from_params(self, "auto_crosstalk");
  gtk_widget_set_tooltip_text(
      g->auto_crosstalk,
      _("automatically decouple cyan-dye red absorption leaking into the infrared channel\n"
        "(prevents dark shadows on Kodachrome or dense reversal film from triggering false repairs)"));

  g->crosstalk = dt_bauhaus_slider_from_params(self, "crosstalk");
  dt_bauhaus_slider_set_format(g->crosstalk, "%");
  dt_bauhaus_slider_set_digits(g->crosstalk, 1);
  dt_bauhaus_slider_set_soft_range(g->crosstalk, -50.0f, 50.0f);
  gtk_widget_set_tooltip_text(
      g->crosstalk,
      _("manual fine-tuning of Red-to-IR Beer-Lambert dye crosstalk removal.\n"
        "increase if dark cyan/shadow image details appear faintly in 'infrared channel (cleaned)' view"));

  g->shadow_protect = dt_bauhaus_slider_from_params(self, "shadow_protect");
  dt_bauhaus_slider_set_format(g->shadow_protect, "%");
  dt_bauhaus_slider_set_digits(g->shadow_protect, 1);
  gtk_widget_set_tooltip_text(
      g->shadow_protect,
      _("protect very dark structural details (e.g. radio towers, silhouettes on dense RVP / Velvia / Kodachrome slides)\n"
        "where heavy dye density absorbs near-infrared light and could otherwise be mistaken for dust"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "inpainting & grain")));

  g->grain_restore = dt_bauhaus_slider_from_params(self, "grain_restore");
  dt_bauhaus_slider_set_format(g->grain_restore, "%");
  dt_bauhaus_slider_set_digits(g->grain_restore, 1);
  gtk_widget_set_tooltip_text(
      g->grain_restore,
      _("synthesize matching local emulsion grain inside repaired dust and scratch patches\n"
        "so larger repairs blend seamlessly without looking overly smooth"));

  _irdust_update_status_banner(self);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on

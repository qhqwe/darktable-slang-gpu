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
 * dustspot — SilverFast SRDx-style manual dust / scratch / hair healing for film scans.
 *
 * The user clicks a dust speck (or drags along a scratch or hair) directly on the image
 * (Lightroom / Capture One style spot removal).  For every spot a clean source region is chosen
 * automatically from the surrounding image, the source texture is copied (integer pixel offset,
 * so film grain stays crisp) and its colour / brightness is matched to the ring around the
 * target with a per-channel logarithmic plane fit, then blended with a feathered edge.
 *
 * The module runs in the linear scanner space immediately before negadoctor, i.e. before any
 * flip / crop / split geometry, so spots survive film-strip splitting.  Spot positions are
 * stored normalised to the module input image.
 */

#include "common/extra_optimizations.h"

#include "bauhaus/bauhaus.h"
#include "common/darktable.h"
#include "common/image.h"
#include "common/math.h"
#include "common/mipmap_cache.h"
#include "control/conf.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/imageop_math.h"
#include "develop/pixelpipe.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gdk/gdkkeysyms.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DT_DUSTSPOT_MAX 1500
#define DS_STROKE_MAX 2048
#define DS_STRIP_VERTS_MAX 256
#define DS_BRUSH_MIN_PX 1.0f
#define DS_BRUSH_MAX_PX 300.0f
#define DS_BRUSH_DEF_PX 14.0f
#define DS_BRUSH_CONF_KEY "plugins/darkroom/dustspot/radius_px"
#define DS_LOG_EPS 1e-3f

static inline float _ds_log_ped(const float v)
{
  return logf(fmaxf(v, -0.5f * DS_LOG_EPS) + DS_LOG_EPS);
}

static inline float _ds_apply_gain(const float src_v, const float k)
{
  return fmaxf((fmaxf(src_v, -0.5f * DS_LOG_EPS) + DS_LOG_EPS) * k - DS_LOG_EPS, 0.0f);
}

DT_MODULE_INTROSPECTION(2, dt_iop_dustspot_params_t)

typedef enum dt_iop_dustspot_mode_t
{
  DT_DUSTSPOT_HEAL = 0,  // $DESCRIPTION: "heal"
  DT_DUSTSPOT_CLONE = 1, // $DESCRIPTION: "clone"
} dt_iop_dustspot_mode_t;

typedef struct dt_iop_dustspot_spot_t
{
  float x, y;   // target centre, normalised to the module input image
  float r;      // radius, fraction of the module input width
  float dx, dy; // source offset, normalised like x, y
  int group;    // circles of one brush stroke share the group id (> 0)
} dt_iop_dustspot_spot_t;

typedef struct dt_iop_dustspot_params_t
{
  dt_iop_dustspot_mode_t mode; // $DEFAULT: DT_DUSTSPOT_HEAL $DESCRIPTION: "mode"
  float feather;               // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "feather"
  float opacity;               // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 1.0 $DESCRIPTION: "opacity"
  int num_spots;               // $MIN: 0 $MAX: 1500 $DEFAULT: 0 $DESCRIPTION: "number of spots"
  dt_iop_dustspot_spot_t spot[DT_DUSTSPOT_MAX];
} dt_iop_dustspot_params_t;

typedef dt_iop_dustspot_params_t dt_iop_dustspot_data_t;

typedef enum ds_part_t
{
  DS_PART_NONE = 0,
  DS_PART_TARGET,
  DS_PART_EDGE,
  DS_PART_SOURCE
} ds_part_t;

typedef enum ds_drag_t
{
  DS_DRAG_NONE = 0,
  DS_DRAG_PENDING,
  DS_DRAG_STROKE,
  DS_DRAG_MOVE,
  DS_DRAG_SOURCE,
  DS_DRAG_RESIZE
} ds_drag_t;

typedef struct ds_snap_t
{
  float *buf;
  size_t cap;
  int w, h;
  dt_iop_roi_t roi;
  float iwidth, iheight;
  dt_imgid_t imgid;
  gboolean is_preview;
} ds_snap_t;

typedef struct ds_pt_t
{
  float x, y;
} ds_pt_t;

typedef struct dt_iop_dustspot_gui_data_t
{
  GtkWidget *mode;
  GtkWidget *feather;
  GtkWidget *opacity;
  GtkWidget *brush;
  GtkWidget *clear_btn;
  GtkWidget *count_lbl;

  int sel_group;
  int hover_idx;
  ds_part_t hover_part;
  ds_drag_t drag;
  gboolean drag_moved;
  int drag_idx;
  float press_nx, press_ny;
  float press_px, press_py;
  float brush_px;
  ds_pt_t stroke[DS_STROKE_MAX];
  int n_stroke;
  dt_iop_dustspot_params_t press_params;
  float cur_px, cur_py;
  gboolean cur_valid;

  ds_snap_t snap_prev;
  ds_snap_t snap_full;
} dt_iop_dustspot_gui_data_t;

typedef struct ds_circ_t
{
  float cx, cy, R; // absolute pixel coordinates at the roi scale
  int ox, oy;      // integer source offset in pixels
} ds_circ_t;

typedef struct ds_scr_t
{
  float cx, cy, R; // target in preview pixels
  float sx, sy;    // source centre in preview pixels
} ds_scr_t;

const char *name()
{
  return _("dust spot healing");
}

const char *aliases()
{
  return _("dust|spot|heal|clone|scratch|hair|srd");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(
      self,
      _("manually click dust specks or drag over scratches and hairs on film scans "
        "to fill them from the surrounding image texture"),
      _("corrective"),
      _("linear, RGB, scene-referred"),
      _("linear, RGB"),
      _("linear, RGB, scene-referred"));
}

int default_group()
{
  return IOP_GROUP_CORRECT | IOP_GROUP_TECHNICAL;
}

int flags()
{
  return IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_UNSAFE_COPY;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  (void)self;
  (void)pipe;
  (void)piece;
  return IOP_CS_RGB;
}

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
    typedef struct dt_iop_dustspot_params_v1_t
    {
      dt_iop_dustspot_mode_t mode;
      float feather;
      float opacity;
      int num_spots;
      dt_iop_dustspot_spot_t spot[300];
    } dt_iop_dustspot_params_v1_t;

    const dt_iop_dustspot_params_v1_t *o = (const dt_iop_dustspot_params_v1_t *)old_params;
    dt_iop_dustspot_params_t *n = calloc(1, sizeof(dt_iop_dustspot_params_t));
    if(!n) return 1;
    n->mode = o->mode;
    n->feather = o->feather;
    n->opacity = o->opacity;
    n->num_spots = CLAMP(o->num_spots, 0, 300);
    memcpy(n->spot, o->spot, sizeof(dt_iop_dustspot_spot_t) * (size_t)n->num_spots);

    *new_params = n;
    *new_params_size = sizeof(dt_iop_dustspot_params_t);
    *new_version = 2;
    return 0;
  }
  return 1;
}

/* ------------------------------------------------------------------------------------------
 * processing
 * ---------------------------------------------------------------------------------------- */

static inline float _ds_smooth(const float t0)
{
  const float t = CLAMP(t0, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

static gboolean _ds_map_spots_to_piece(dt_iop_module_t *self,
                                       dt_dev_pixelpipe_iop_t *piece,
                                       const dt_iop_roi_t *roi,
                                       const dt_iop_dustspot_spot_t *spots,
                                       const int n_tot,
                                       ds_circ_t *out)
{
  if(n_tot <= 0 || !piece || !piece->pipe || !roi || !out) return FALSE;
  const float iw = (float)piece->pipe->iwidth;
  const float ih = (float)piece->pipe->iheight;
  if(iw <= 0.0f || ih <= 0.0f) return FALSE;

  float *pts = dt_alloc_align_float(6 * (size_t)n_tot);
  if(!pts) return FALSE;

  for(int i = 0; i < n_tot; i++)
  {
    const dt_iop_dustspot_spot_t *sp = &spots[i];
    const float dr = fmaxf(sp->r, 1e-6f);
    pts[6 * i + 0] = sp->x * iw;
    pts[6 * i + 1] = sp->y * ih;
    pts[6 * i + 2] = (sp->x + dr) * iw;
    pts[6 * i + 3] = sp->y * ih;
    pts[6 * i + 4] = (sp->x + sp->dx) * iw;
    pts[6 * i + 5] = (sp->y + sp->dy) * ih;
  }

  gboolean ok = TRUE;
  if(self && self->dev)
    ok = dt_dev_distort_transform_plus(self->dev, piece->pipe, self->iop_order,
                                       DT_DEV_TRANSFORM_DIR_BACK_EXCL, pts, (size_t)3 * n_tot);

  if(ok)
  {
    const float sc = roi->scale;
    for(int i = 0; i < n_tot; i++)
    {
      const dt_iop_dustspot_spot_t *sp = &spots[i];
      const float dr = fmaxf(sp->r, 1e-6f);
      const float cx = pts[6 * i + 0] * sc;
      const float cy = pts[6 * i + 1] * sc;
      const float rx = pts[6 * i + 2] * sc;
      const float ry = pts[6 * i + 3] * sc;
      const float sx = pts[6 * i + 4] * sc;
      const float sy = pts[6 * i + 5] * sc;
      out[i].cx = cx;
      out[i].cy = cy;
      out[i].R = fmaxf(hypotf(rx - cx, ry - cy) * (sp->r / dr), 0.5f);
      out[i].ox = (int)lroundf(sx - cx);
      out[i].oy = (int)lroundf(sy - cy);
    }
  }

  dt_free_align(pts);
  return ok;
}

static int _ds_group_len(const dt_iop_dustspot_spot_t *spots, const int num_spots, const int i0)
{
  const int grp = spots[i0].group;
  int k = 1;
  while(i0 + k < num_spots && spots[i0 + k].group == grp) k++;
  return k;
}

static float _ds_seg_dist2(const float px,
                           const float py,
                           const float ax,
                           const float ay,
                           const float bx,
                           const float by,
                           float *out_t)
{
  const float abx = bx - ax, aby = by - ay;
  const float ab2 = abx * abx + aby * aby;
  float t = 0.0f;
  if(ab2 > 1e-8f)
    t = CLAMP(((px - ax) * abx + (py - ay) * aby) / ab2, 0.0f, 1.0f);
  if(out_t) *out_t = t;
  const float qx = ax + t * abx - px;
  const float qy = ay + t * aby - py;
  return qx * qx + qy * qy;
}

static float _ds_poly_dist_circ(const float px,
                                const float py,
                                const ds_circ_t *v,
                                const int K,
                                const float *cum_s,
                                float *out_s)
{
  if(K <= 0) return 1e9f;
  if(K == 1)
  {
    if(out_s) *out_s = 0.0f;
    return hypotf(px - v[0].cx, py - v[0].cy);
  }
  float best2 = 1e30f;
  float best_s = 0.0f;
  for(int j = 0; j < K - 1; j++)
  {
    float t = 0.0f;
    const float d2 = _ds_seg_dist2(px, py, v[j].cx, v[j].cy, v[j + 1].cx, v[j + 1].cy, &t);
    if(d2 < best2)
    {
      best2 = d2;
      if(cum_s && out_s) best_s = cum_s[j] + t * (cum_s[j + 1] - cum_s[j]);
    }
  }
  if(out_s) *out_s = best_s;
  return sqrtf(best2);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
  const dt_iop_dustspot_data_t *d = (const dt_iop_dustspot_data_t *)piece->data;
  if(!d || d->num_spots <= 0) return;

  const int n_tot = MIN(d->num_spots, DT_DUSTSPOT_MAX);
  ds_circ_t mapped[DT_DUSTSPOT_MAX];
  if(!_ds_map_spots_to_piece(self, piece, roi_out, d->spot, n_tot, mapped)) return;

  int rx0 = roi_out->x, ry0 = roi_out->y;
  int rx1 = roi_out->x + roi_out->width, ry1 = roi_out->y + roi_out->height;
  const int ox0 = rx0, oy0 = ry0, ox1 = rx1, oy1 = ry1;

  for(int i0 = 0; i0 < n_tot;)
  {
    const int K = _ds_group_len(d->spot, n_tot, i0);
    float gx0 = 1e30f, gy0 = 1e30f, gx1 = -1e30f, gy1 = -1e30f;
    float R_max = 0.5f;
    for(int j = 0; j < K; j++)
    {
      const ds_circ_t *c = &mapped[i0 + j];
      R_max = fmaxf(R_max, c->R);
      gx0 = fminf(gx0, c->cx);
      gy0 = fminf(gy0, c->cy);
      gx1 = fmaxf(gx1, c->cx);
      gy1 = fmaxf(gy1, c->cy);
    }
    const int mid = i0 + K / 2;
    const int ox = mapped[mid].ox;
    const int oy = mapped[mid].oy;
    const float pad = 1.55f * R_max + 2.0f;
    if(!(gx1 + pad < ox0 || gx0 - pad > ox1 || gy1 + pad < oy0 || gy0 - pad > oy1))
    {
      const float fit_ext = fmaxf(4.5f * R_max + pad, 48.0f);
      const int tx0 = MAX((int)floorf(gx0 - pad), ox0 - (int)ceilf(fit_ext));
      const int tx1 = MIN((int)ceilf(gx1 + pad), ox1 + (int)ceilf(fit_ext));
      const int ty0 = MAX((int)floorf(gy0 - pad), oy0 - (int)ceilf(fit_ext));
      const int ty1 = MIN((int)ceilf(gy1 + pad), oy1 + (int)ceilf(fit_ext));

      rx0 = MIN(rx0, MIN(tx0, tx0 + ox));
      ry0 = MIN(ry0, MIN(ty0, ty0 + oy));
      rx1 = MAX(rx1, MAX(tx1, tx1 + ox));
      ry1 = MAX(ry1, MAX(ty1, ty1 + oy));
    }
    i0 += K;
  }

  const float scwidth = piece->buf_in.width * roi_in->scale;
  const float scheight = piece->buf_in.height * roi_in->scale;
  roi_in->x = CLAMP(rx0, 0, (int)scwidth - 1);
  roi_in->y = CLAMP(ry0, 0, (int)scheight - 1);
  roi_in->width = CLAMP(rx1 - roi_in->x, 1, (int)scwidth - roi_in->x);
  roi_in->height = CLAMP(ry1 - roi_in->y, 1, (int)scheight - roi_in->y);
}

typedef struct ds_fit_t
{
  float a[3], b[3], c[3];
} ds_fit_t;

static void _ds_solve3(const double A[3][3], const double bv[3], double out[3], const int n_samples,
                       const double mean_y)
{
  const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1])
                   - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0])
                   + A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
  const double scale = (double)n_samples * (double)n_samples * (double)n_samples;
  if(n_samples < 12 || fabs(det) < 1e-9 * scale)
  {
    out[0] = mean_y;
    out[1] = out[2] = 0.0;
    return;
  }
  double m[3][3];
  for(int k = 0; k < 3; k++)
  {
    for(int r = 0; r < 3; r++)
      for(int q = 0; q < 3; q++) m[r][q] = (q == k) ? bv[r] : A[r][q];
    const double dk = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                    - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                    + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    out[k] = dk / det;
  }
}

typedef struct ds_ring_samp_t
{
  double u, v;
  double y[3];
  float lum;
} ds_ring_samp_t;

static int _ds_cmp_f(const void *a, const void *b)
{
  const float fa = *(const float *)a, fb = *(const float *)b;
  return (fa < fb) ? -1 : (fa > fb ? 1 : 0);
}

static void _ds_fit_ring(const float *in,
                         const dt_iop_roi_t *ri,
                         const ds_circ_t *c,
                         ds_fit_t *fit)
{
  memset(fit, 0, sizeof(*fit));
  const int wi = ri->width, hi = ri->height;
  const float rin = 1.08f * c->R, rout = 1.45f * c->R;
  const int step = MAX(1, (int)(c->R / 24.0f));
  const int x0 = (int)floorf(c->cx - rout), x1 = (int)ceilf(c->cx + rout);
  const int y0 = (int)floorf(c->cy - rout), y1 = (int)ceilf(c->cy + rout);

  ds_ring_samp_t samp[2400];
  float lums[2400];
  int n = 0;
  for(int yy = y0; yy <= y1 && n < 2400; yy += step)
  {
    for(int xx = x0; xx <= x1 && n < 2400; xx += step)
    {
      const float ddx = xx + 0.5f - c->cx, ddy = yy + 0.5f - c->cy;
      const float dist = sqrtf(ddx * ddx + ddy * ddy);
      if(dist < rin || dist > rout) continue;
      const int px = xx - ri->x, py = yy - ri->y;
      const int qx = px + c->ox, qy = py + c->oy;
      if(px < 0 || py < 0 || px >= wi || py >= hi || qx < 0 || qy < 0 || qx >= wi || qy >= hi) continue;
      const float *p = in + ((size_t)py * wi + px) * 4;
      const float *q = in + ((size_t)qy * wi + qx) * 4;
      samp[n].u = ddx / c->R;
      samp[n].v = ddy / c->R;
      double lsum = 0.0;
      for(int ch = 0; ch < 3; ch++)
      {
        const double yv = (double)_ds_log_ped(p[ch]) - (double)_ds_log_ped(q[ch]);
        samp[n].y[ch] = yv;
        lsum += yv;
      }
      samp[n].lum = (float)(lsum / 3.0);
      lums[n] = samp[n].lum;
      n++;
    }
  }

  gboolean use_robust = FALSE;
  float med = 0.0f, thr = 1e6f;
  if(n >= 16)
  {
    float sorted[2400];
    memcpy(sorted, lums, sizeof(float) * (size_t)n);
    qsort(sorted, (size_t)n, sizeof(float), _ds_cmp_f);
    med = sorted[n / 2];
    float dev[2400];
    for(int k = 0; k < n; k++) dev[k] = fabsf(lums[k] - med);
    qsort(dev, (size_t)n, sizeof(float), _ds_cmp_f);
    const float mad = dev[n / 2];
    thr = fmaxf(3.5f * 1.4826f * mad, 0.25f);
    int n_in = 0;
    for(int k = 0; k < n; k++)
      if(fabsf(samp[k].lum - med) <= thr) n_in++;
    if(n_in >= 12) use_robust = TRUE;
  }

  double S[3][3] = { { 0 } };
  double sy[3] = { 0 }, suy[3] = { 0 }, svy[3] = { 0 };
  int n_used = 0;
  for(int k = 0; k < n; k++)
  {
    if(use_robust && fabsf(samp[k].lum - med) > thr) continue;
    const double u = samp[k].u, v = samp[k].v;
    S[0][0] += 1.0;
    S[0][1] += u;
    S[0][2] += v;
    S[1][1] += u * u;
    S[1][2] += u * v;
    S[2][2] += v * v;
    for(int ch = 0; ch < 3; ch++)
    {
      const double yv = samp[k].y[ch];
      sy[ch] += yv;
      suy[ch] += u * yv;
      svy[ch] += v * yv;
    }
    n_used++;
  }
  S[1][0] = S[0][1];
  S[2][0] = S[0][2];
  S[2][1] = S[1][2];
  for(int ch = 0; ch < 3; ch++)
  {
    const double bv[3] = { sy[ch], suy[ch], svy[ch] };
    double sol[3];
    _ds_solve3(S, bv, sol, n_used, n_used > 0 ? sy[ch] / n_used : 0.0);
    fit->a[ch] = (float)CLAMP(sol[0], -1.6, 1.6);
    fit->b[ch] = (float)CLAMP(sol[1], -0.45, 0.45);
    fit->c[ch] = (float)CLAMP(sol[2], -0.45, 0.45);
  }
}

static void _ds_apply_circle(const float *in,
                             const dt_iop_roi_t *ri,
                             float *out,
                             const dt_iop_roi_t *ro,
                             const ds_circ_t *c,
                             const dt_iop_dustspot_mode_t mode,
                             const float feather,
                             const float opacity)
{
  ds_fit_t fit;
  if(mode == DT_DUSTSPOT_HEAL)
    _ds_fit_ring(in, ri, c, &fit);
  else
    memset(&fit, 0, sizeof(fit));

  const int yy0 = MAX(ro->y, (int)floorf(c->cy - c->R - 1.0f));
  const int yy1 = MIN(ro->y + ro->height - 1, (int)ceilf(c->cy + c->R + 1.0f));
  const int xx0 = MAX(ro->x, (int)floorf(c->cx - c->R - 1.0f));
  const int xx1 = MIN(ro->x + ro->width - 1, (int)ceilf(c->cx + c->R + 1.0f));
  if(yy1 < yy0 || xx1 < xx0) return;

  const float inner = (feather <= 0.001f) ? c->R : c->R * (1.0f - 0.6f * feather);
  const float span = fmaxf(c->R - inner, 1e-3f);
  const int wi = ri->width, hi = ri->height, wo = ro->width;

  for(int yy = yy0; yy <= yy1; yy++)
  {
    const int qy = yy + c->oy - ri->y;
    if(qy < 0 || qy >= hi) continue;
    for(int xx = xx0; xx <= xx1; xx++)
    {
      const float ddx = xx + 0.5f - c->cx, ddy = yy + 0.5f - c->cy;
      const float dist = sqrtf(ddx * ddx + ddy * ddy);
      float w;
      if(feather <= 0.001f)
        w = CLAMP(c->R + 0.5f - dist, 0.0f, 1.0f);
      else
        w = 1.0f - _ds_smooth((dist - inner) / span);
      if(w <= 0.0f) continue;
      const int qx = xx + c->ox - ri->x;
      if(qx < 0 || qx >= wi) continue;

      const float *src = in + ((size_t)qy * wi + qx) * 4;
      float *dst = out + ((size_t)(yy - ro->y) * wo + (xx - ro->x)) * 4;
      const float u = ddx / c->R, v = ddy / c->R;
      const float wo_ = w * opacity;
      for(int ch = 0; ch < 3; ch++)
      {
        if(mode == DT_DUSTSPOT_HEAL)
        {
          const float k = CLAMP(expf(fit.a[ch] + fit.b[ch] * u + fit.c[ch] * v), 0.2f, 5.0f);
          dst[ch] = dst[ch] * (1.0f - wo_) + _ds_apply_gain(src[ch], k) * wo_;
        }
        else
        {
          dst[ch] = dst[ch] * (1.0f - wo_) + src[ch] * wo_;
        }
      }
    }
  }
}

typedef struct ds_strip_samp_t
{
  float s;
  float u_lat;
  float y[3];
  float lum;
} ds_strip_samp_t;

static void _ds_apply_strip(const float *in,
                            const dt_iop_roi_t *ri,
                            float *out,
                            const dt_iop_roi_t *ro,
                            const ds_circ_t *v,
                            const int K,
                            const dt_iop_dustspot_mode_t mode,
                            const float feather,
                            const float opacity)
{
  if(K <= 0) return;
  float cum_s[DT_DUSTSPOT_MAX];
  cum_s[0] = 0.0f;
  for(int j = 1; j < K; j++)
    cum_s[j] = cum_s[j - 1] + hypotf(v[j].cx - v[j - 1].cx, v[j].cy - v[j - 1].cy);
  const float total_L = cum_s[K - 1];
  if(K == 1 || total_L < 1e-3f)
  {
    _ds_apply_circle(in, ri, out, ro, &v[0], mode, feather, opacity);
    return;
  }

  float gx0 = 1e30f, gy0 = 1e30f, gx1 = -1e30f, gy1 = -1e30f;
  for(int j = 0; j < K; j++)
  {
    gx0 = fminf(gx0, v[j].cx);
    gy0 = fminf(gy0, v[j].cy);
    gx1 = fmaxf(gx1, v[j].cx);
    gy1 = fmaxf(gy1, v[j].cy);
  }
  const float R = v[0].R;
  const int ox = v[K / 2].ox, oy = v[K / 2].oy;
  const float pad = 1.55f * R + 2.0f;
  if(gx1 + pad < ro->x || gx0 - pad > ro->x + ro->width
     || gy1 + pad < ro->y || gy0 - pad > ro->y + ro->height)
    return;

  const int wi = ri->width, hi = ri->height, wo = ro->width;
  const int n_bins = CLAMP((int)ceilf(total_L / fmaxf(2.5f * R, 8.0f)), 1, 32);
  float bin_gain[32][3];
  float bin_gn[32][3];
  memset(bin_gain, 0, sizeof(bin_gain));
  memset(bin_gn, 0, sizeof(bin_gn));

  if(mode == DT_DUSTSPOT_HEAL)
  {
    const float rin = 1.06f * R, rout = 1.55f * R;
    static const float lat_radii[3] = { 1.12f, 1.28f, 1.45f };
    const int n_stations = CLAMP((int)ceilf(total_L / fmaxf(0.35f * R, 1.0f)), 16, 768);
    const int max_samp = 6 * n_stations + 96;
    ds_strip_samp_t *samp = (ds_strip_samp_t *)malloc(sizeof(ds_strip_samp_t) * (size_t)max_samp);
    int ns = 0;

    if(samp)
    {
      int seg = 0;
      for(int st = 0; st <= n_stations && ns + 6 <= max_samp; st++)
      {
        const float target_s = ((float)st / (float)n_stations) * total_L;
        while(seg < K - 2 && cum_s[seg + 1] < target_s) seg++;
        const float seg_l = cum_s[seg + 1] - cum_s[seg];
        if(seg_l < 1e-6f) continue;
        const float t = CLAMP((target_s - cum_s[seg]) / seg_l, 0.0f, 1.0f);
        const float bx = v[seg].cx + t * (v[seg + 1].cx - v[seg].cx);
        const float by = v[seg].cy + t * (v[seg + 1].cy - v[seg].cy);
        const float tx = (v[seg + 1].cx - v[seg].cx) / seg_l;
        const float ty = (v[seg + 1].cy - v[seg].cy) / seg_l;
        const float nx_v = -ty, ny_v = tx;

        for(int side = -1; side <= 1; side += 2)
        {
          for(int rk = 0; rk < 3; rk++)
          {
            const float px_f = bx + (float)side * lat_radii[rk] * R * nx_v;
            const float py_f = by + (float)side * lat_radii[rk] * R * ny_v;
            float arc_s = 0.0f;
            const float dist = _ds_poly_dist_circ(px_f, py_f, v, K, cum_s, &arc_s);
            if(dist < rin || dist > rout) continue;
            const int px = (int)floorf(px_f) - ri->x;
            const int py = (int)floorf(py_f) - ri->y;
            const int qx = px + ox, qy = py + oy;
            if(px < 0 || py < 0 || px >= wi || py >= hi || qx < 0 || qy < 0 || qx >= wi || qy >= hi)
              continue;
            const float *psrc = in + ((size_t)py * wi + px) * 4;
            const float *qsrc = in + ((size_t)qy * wi + qx) * 4;
            float lsum = 0.0f;
            for(int ch = 0; ch < 3; ch++)
            {
              const float yv = _ds_log_ped(psrc[ch]) - _ds_log_ped(qsrc[ch]);
              samp[ns].y[ch] = yv;
              lsum += yv;
            }
            samp[ns].s = arc_s;
            samp[ns].u_lat = (float)side;
            samp[ns].lum = lsum / 3.0f;
            ns++;
          }
        }
      }

      // Endcaps at s = 0 and s = total_L
      for(int end_i = 0; end_i < 2; end_i++)
      {
        const float ex = (end_i == 0) ? v[0].cx : v[K - 1].cx;
        const float ey = (end_i == 0) ? v[0].cy : v[K - 1].cy;
        const float dir_x = (end_i == 0) ? (v[1].cx - v[0].cx) : (v[K - 1].cx - v[K - 2].cx);
        const float dir_y = (end_i == 0) ? (v[1].cy - v[0].cy) : (v[K - 1].cy - v[K - 2].cy);
        const float dlen = fmaxf(hypotf(dir_x, dir_y), 1e-6f);
        const float nx_e = -dir_y / dlen, ny_e = dir_x / dlen;
        for(int a = 0; a < 16 && ns + 3 <= max_samp; a++)
        {
          const float th = (float)a * (2.0f * (float)M_PI / 16.0f);
          const float ct = cosf(th), st_a = sinf(th);
          for(int rk = 0; rk < 3; rk++)
          {
            const float px_f = ex + lat_radii[rk] * R * ct;
            const float py_f = ey + lat_radii[rk] * R * st_a;
            float arc_s = 0.0f;
            const float dist = _ds_poly_dist_circ(px_f, py_f, v, K, cum_s, &arc_s);
            if(dist < rin || dist > rout) continue;
            const int px = (int)floorf(px_f) - ri->x;
            const int py = (int)floorf(py_f) - ri->y;
            const int qx = px + ox, qy = py + oy;
            if(px < 0 || py < 0 || px >= wi || py >= hi || qx < 0 || qy < 0 || qx >= wi || qy >= hi)
              continue;
            const float *psrc = in + ((size_t)py * wi + px) * 4;
            const float *qsrc = in + ((size_t)qy * wi + qx) * 4;
            float lsum = 0.0f;
            for(int ch = 0; ch < 3; ch++)
            {
              const float yv = _ds_log_ped(psrc[ch]) - _ds_log_ped(qsrc[ch]);
              samp[ns].y[ch] = yv;
              lsum += yv;
            }
            samp[ns].s = arc_s;
            samp[ns].u_lat = CLAMP(((px_f - ex) * nx_e + (py_f - ey) * ny_e) / fmaxf(R, 1.0f), -1.0f, 1.0f);
            samp[ns].lum = lsum / 3.0f;
            ns++;
          }
        }
      }

      float glob_y[3] = { 0.0f, 0.0f, 0.0f };
      if(ns > 0)
      {
        float *gvals = (float *)malloc(sizeof(float) * (size_t)ns);
        if(gvals)
        {
          for(int ch = 0; ch < 3; ch++)
          {
            for(int k = 0; k < ns; k++) gvals[k] = samp[k].y[ch];
            qsort(gvals, (size_t)ns, sizeof(float), _ds_cmp_f);
            glob_y[ch] = gvals[ns / 2];
          }
          free(gvals);
        }
      }

      float *bvals[3];
      float *pvals[3];
      float *nvals[3];
      for(int ch = 0; ch < 3; ch++)
      {
        bvals[ch] = (float *)malloc(sizeof(float) * (size_t)MAX(1, ns));
        pvals[ch] = (float *)malloc(sizeof(float) * (size_t)MAX(1, ns));
        nvals[ch] = (float *)malloc(sizeof(float) * (size_t)MAX(1, ns));
      }
      float *plum = (float *)malloc(sizeof(float) * (size_t)MAX(1, ns));
      float *nlum = (float *)malloc(sizeof(float) * (size_t)MAX(1, ns));

      gboolean bin_valid[32];
      memset(bin_valid, 0, sizeof(bin_valid));
      if(bvals[0] && bvals[1] && bvals[2] && pvals[0] && pvals[1] && pvals[2]
         && nvals[0] && nvals[1] && nvals[2] && plum && nlum)
      {
        for(int b = 0; b < n_bins; b++)
        {
          const float s_lo = (float)b * total_L / (float)n_bins;
          const float s_hi = (float)(b + 1) * total_L / (float)n_bins;
          int nb = 0, np = 0, nn = 0;
          for(int k = 0; k < ns; k++)
          {
            if(samp[k].s >= s_lo && (samp[k].s < s_hi || (b == n_bins - 1 && samp[k].s <= s_hi)))
            {
              for(int ch = 0; ch < 3; ch++) bvals[ch][nb] = samp[k].y[ch];
              nb++;
              if(samp[k].u_lat > 0.3f)
              {
                for(int ch = 0; ch < 3; ch++) pvals[ch][np] = samp[k].y[ch];
                plum[np] = samp[k].lum;
                np++;
              }
              else if(samp[k].u_lat < -0.3f)
              {
                for(int ch = 0; ch < 3; ch++) nvals[ch][nn] = samp[k].y[ch];
                nlum[nn] = samp[k].lum;
                nn++;
              }
            }
          }
          if(nb >= 3)
          {
            for(int ch = 0; ch < 3; ch++)
            {
              qsort(bvals[ch], (size_t)nb, sizeof(float), _ds_cmp_f);
              bin_gain[b][ch] = bvals[ch][nb / 2];
            }
            bin_valid[b] = TRUE;

            if(np >= 3 && nn >= 3)
            {
              qsort(plum, (size_t)np, sizeof(float), _ds_cmp_f);
              qsort(nlum, (size_t)nn, sizeof(float), _ds_cmp_f);
              if(fabsf(plum[np / 2] - nlum[nn / 2]) <= 0.85f)
              {
                for(int ch = 0; ch < 3; ch++)
                {
                  qsort(pvals[ch], (size_t)np, sizeof(float), _ds_cmp_f);
                  qsort(nvals[ch], (size_t)nn, sizeof(float), _ds_cmp_f);
                  const float slope = 0.5f * (pvals[ch][np / 2] - nvals[ch][nn / 2]);
                  bin_gn[b][ch] = CLAMP(slope, -0.35f, 0.35f);
                }
              }
            }
          }
        }
      }
      for(int ch = 0; ch < 3; ch++)
      {
        free(bvals[ch]);
        free(pvals[ch]);
        free(nvals[ch]);
      }
      free(plum);
      free(nlum);
      free(samp);

      for(int b = 0; b < n_bins; b++)
      {
        if(bin_valid[b]) continue;
        int lb = b - 1, rb = b + 1;
        while(lb >= 0 && !bin_valid[lb]) lb--;
        while(rb < n_bins && !bin_valid[rb]) rb++;
        if(lb >= 0 && rb < n_bins)
        {
          const float t = (float)(b - lb) / (float)(rb - lb);
          for(int ch = 0; ch < 3; ch++)
          {
            bin_gain[b][ch] = bin_gain[lb][ch] * (1.0f - t) + bin_gain[rb][ch] * t;
            bin_gn[b][ch] = bin_gn[lb][ch] * (1.0f - t) + bin_gn[rb][ch] * t;
          }
        }
        else if(lb >= 0)
          for(int ch = 0; ch < 3; ch++)
          {
            bin_gain[b][ch] = bin_gain[lb][ch];
            bin_gn[b][ch] = bin_gn[lb][ch];
          }
        else if(rb < n_bins)
          for(int ch = 0; ch < 3; ch++)
          {
            bin_gain[b][ch] = bin_gain[rb][ch];
            bin_gn[b][ch] = bin_gn[rb][ch];
          }
        else
          for(int ch = 0; ch < 3; ch++) bin_gain[b][ch] = glob_y[ch];
      }

      if(n_bins >= 3)
      {
        for(int pass = 0; pass < 2; pass++)
        {
          float tmp_g[32][3], tmp_n[32][3];
          memcpy(tmp_g, bin_gain, sizeof(tmp_g));
          memcpy(tmp_n, bin_gn, sizeof(tmp_n));
          for(int b = 0; b < n_bins; b++)
          {
            const int bm = MAX(0, b - 1), bp = MIN(n_bins - 1, b + 1);
            for(int ch = 0; ch < 3; ch++)
            {
              bin_gain[b][ch] = 0.25f * tmp_g[bm][ch] + 0.5f * tmp_g[b][ch] + 0.25f * tmp_g[bp][ch];
              bin_gn[b][ch] = 0.25f * tmp_n[bm][ch] + 0.5f * tmp_n[b][ch] + 0.25f * tmp_n[bp][ch];
            }
          }
        }
      }
      for(int b = 0; b < n_bins; b++)
        for(int ch = 0; ch < 3; ch++)
        {
          bin_gain[b][ch] = CLAMP(bin_gain[b][ch], -1.6f, 1.6f);
          bin_gn[b][ch] = CLAMP(bin_gn[b][ch], -0.35f, 0.35f);
        }
    }
  }

  const float inner = (feather <= 0.001f) ? R : R * (1.0f - 0.85f * CLAMP(feather, 0.0f, 1.0f));
  const float inv_span = (R > inner + 1e-4f) ? 1.0f / (R - inner) : 0.0f;
  const float op = CLAMP(opacity, 0.0f, 1.0f);
  const int yy0 = MAX(ro->y, (int)floorf(gy0 - R - 1.0f));
  const int yy1 = MIN(ro->y + ro->height - 1, (int)ceilf(gy1 + R + 1.0f));

  for(int yy = yy0; yy <= yy1; yy++)
  {
    const float fy = yy + 0.5f;
    int act[DT_DUSTSPOT_MAX];
    int n_act = 0;
    float row_x0 = 1e30f, row_x1 = -1e30f;
    for(int j = 0; j < K - 1; j++)
    {
      const float sy_min = fminf(v[j].cy, v[j + 1].cy) - R - 1.0f;
      const float sy_max = fmaxf(v[j].cy, v[j + 1].cy) + R + 1.0f;
      if(fy < sy_min || fy > sy_max) continue;
      act[n_act++] = j;
      row_x0 = fminf(row_x0, fminf(v[j].cx, v[j + 1].cx) - R - 1.0f);
      row_x1 = fmaxf(row_x1, fmaxf(v[j].cx, v[j + 1].cx) + R + 1.0f);
    }
    if(n_act == 0) continue;

    const int xx0 = MAX(ro->x, (int)floorf(row_x0));
    const int xx1 = MIN(ro->x + ro->width - 1, (int)ceilf(row_x1));
    for(int xx = xx0; xx <= xx1; xx++)
    {
      const float fx = xx + 0.5f;
      float best_d2 = 1e30f, best_s = 0.0f;
      int best_j = act[0];
      for(int a = 0; a < n_act; a++)
      {
        const int j = act[a];
        float t = 0.0f;
        const float d2 = _ds_seg_dist2(fx, fy, v[j].cx, v[j].cy, v[j + 1].cx, v[j + 1].cy, &t);
        if(d2 < best_d2)
        {
          best_d2 = d2;
          best_s = cum_s[j] + t * (cum_s[j + 1] - cum_s[j]);
          best_j = j;
        }
      }
      if(best_d2 >= (R + 0.5f) * (R + 0.5f)) continue;
      const float dist = sqrtf(best_d2);
      float w;
      if(feather <= 0.001f)
        w = CLAMP(R + 0.5f - dist, 0.0f, 1.0f);
      else if(dist <= inner)
        w = 1.0f;
      else
        w = 1.0f - _ds_smooth((dist - inner) * inv_span);
      w *= op;
      if(w <= 0.0f) continue;

      const int px = xx - ri->x, py = yy - ri->y;
      const int qx = px + ox, qy = py + oy;
      if(px < 0 || py < 0 || px >= wi || py >= hi || qx < 0 || qy < 0 || qx >= wi || qy >= hi)
        continue;

      const float *p_px = in + ((size_t)py * wi + px) * 4;
      const float *q_px = in + ((size_t)qy * wi + qx) * 4;
      float *o_px = out + ((size_t)(yy - ro->y) * wo + (xx - ro->x)) * 4;

      if(mode == DT_DUSTSPOT_HEAL)
      {
        const float seg_dx = v[best_j + 1].cx - v[best_j].cx;
        const float seg_dy = v[best_j + 1].cy - v[best_j].cy;
        const float seg_l = fmaxf(hypotf(seg_dx, seg_dy), 1e-6f);
        const float u_lat = CLAMP(((fx - v[best_j].cx) * (-seg_dy) + (fy - v[best_j].cy) * seg_dx)
                                  / (seg_l * fmaxf(R, 1.0f)), -1.0f, 1.0f);
        const float pos = (total_L > 1e-5f)
                              ? CLAMP(best_s / total_L * (float)n_bins - 0.5f, 0.0f, (float)(n_bins - 1))
                              : 0.0f;
        const int b0 = (int)floorf(pos);
        const int b1 = MIN(b0 + 1, n_bins - 1);
        const float bt = pos - (float)b0;
        for(int ch = 0; ch < 3; ch++)
        {
          const float lg_long = bin_gain[b0][ch] * (1.0f - bt) + bin_gain[b1][ch] * bt;
          const float lg_lat = bin_gn[b0][ch] * (1.0f - bt) + bin_gn[b1][ch] * bt;
          const float k = CLAMP(expf(lg_long + lg_lat * u_lat), 0.2f, 5.0f);
          o_px[ch] = o_px[ch] * (1.0f - w) + _ds_apply_gain(q_px[ch], k) * w;
        }
      }
      else
      {
        for(int ch = 0; ch < 3; ch++)
          o_px[ch] = o_px[ch] * (1.0f - w) + q_px[ch] * w;
      }
      o_px[3] = p_px[3];
    }
  }
}

static void _ds_capture_snapshots(dt_iop_module_t *self,
                                  dt_dev_pixelpipe_iop_t *piece,
                                  const float *in,
                                  const dt_iop_roi_t *roi_in)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g || !self->dev || !self->dev->gui_attached) return;
  ds_snap_t *snap = NULL;
  if(dt_pipe_is_preview(piece->pipe))
    snap = &g->snap_prev;
  else if(piece->pipe == self->dev->full.pipe && self->dev->gui_module == self)
    snap = &g->snap_full;
  if(!snap || roi_in->width <= 0 || roi_in->height <= 0) return;

  const size_t nfloats = (size_t)roi_in->width * roi_in->height * 4;
  dt_iop_gui_enter_critical_section(self);
  if(snap->cap < nfloats)
  {
    float *nb = (float *)dt_alloc_align_float(nfloats);
    if(nb)
    {
      dt_free_align(snap->buf);
      snap->buf = nb;
      snap->cap = nfloats;
    }
  }
  if(snap->buf && snap->cap >= nfloats)
  {
    memcpy(snap->buf, in, nfloats * sizeof(float));
    snap->w = roi_in->width;
    snap->h = roi_in->height;
    snap->roi = *roi_in;
    snap->iwidth = piece->pipe->iwidth;
    snap->iheight = piece->pipe->iheight;
    snap->imgid = piece->pipe->image.id;
    snap->is_preview = dt_pipe_is_preview(piece->pipe);
  }
  dt_iop_gui_leave_critical_section(self);
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const float *in = (const float *)ivoid;
  float *out = (float *)ovoid;
  dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
  _ds_capture_snapshots(self, piece, in, roi_in);

  const dt_iop_dustspot_data_t *d = (const dt_iop_dustspot_data_t *)piece->data;
  if(!d || d->num_spots <= 0) return;

  const int n_tot = MIN(d->num_spots, DT_DUSTSPOT_MAX);
  ds_circ_t mapped[DT_DUSTSPOT_MAX];
  if(!_ds_map_spots_to_piece(self, piece, roi_in, d->spot, n_tot, mapped)) return;

  for(int i0 = 0; i0 < n_tot;)
  {
    const int K = _ds_group_len(d->spot, n_tot, i0);
    if(K == 1)
    {
      const ds_circ_t *c = &mapped[i0];
      const float pad = 1.55f * c->R + 2.0f;
      if(!(c->cx + pad < roi_out->x || c->cx - pad > roi_out->x + roi_out->width
           || c->cy + pad < roi_out->y || c->cy - pad > roi_out->y + roi_out->height))
        _ds_apply_circle(in, roi_in, out, roi_out, c, d->mode, d->feather, d->opacity);
    }
    else
    {
      _ds_apply_strip(in, roi_in, out, roi_out, &mapped[i0], K, d->mode, d->feather, d->opacity);
    }
    i0 += K;
  }
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_dustspot_params_t *p = (const dt_iop_dustspot_params_t *)p1;
  dt_iop_dustspot_data_t *d = (dt_iop_dustspot_data_t *)piece->data;
  *d = *p;
  d->num_spots = CLAMP(d->num_spots, 0, DT_DUSTSPOT_MAX);

  if(pipe->dsc.filters != 0u || (d->num_spots == 0 && !(self->dev && self->dev->gui_attached)))
    piece->enabled = FALSE;
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  (void)self;
  (void)pipe;
  piece->data = calloc(1, sizeof(dt_iop_dustspot_data_t));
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

/* ------------------------------------------------------------------------------------------
 * GUI helpers
 * ---------------------------------------------------------------------------------------- */

static float _ds_full_width(dt_iop_module_t *self)
{
  if(self && self->dev && self->dev->preview_pipe && self->dev->preview_pipe->iwidth > 0)
  {
    const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
    const float iscale = (pp->iscale > 0.0f) ? pp->iscale : 1.0f;
    return fmaxf((float)pp->iwidth * iscale, 1.0f);
  }
  if(self && self->dev && self->dev->image_storage.width > 0)
    return (float)self->dev->image_storage.width;
  return 1.0f;
}

static gboolean _ds_ptr_to_norm(dt_iop_module_t *self,
                                const float pzx,
                                const float pzy,
                                float *nx,
                                float *ny)
{
  float wd = 0.0f, ht = 0.0f;
  if(!dt_dev_get_preview_size(self->dev, &wd, &ht)) return FALSE;
  const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
  if(pp->iwidth <= 0 || pp->iheight <= 0) return FALSE;
  float DT_ALIGNED_ARRAY pts[2] = { pzx * wd, pzy * ht };
  if(!dt_dev_distort_backtransform_plus(self->dev, self->dev->preview_pipe, 0.0,
                                        DT_DEV_TRANSFORM_DIR_ALL, pts, 1))
    return FALSE;
  *nx = pts[0] / (float)pp->iwidth;
  *ny = pts[1] / (float)pp->iheight;
  return TRUE;
}

static gboolean _ds_project(dt_iop_module_t *self,
                            const dt_iop_dustspot_params_t *p,
                            ds_scr_t *out)
{
  const int n = p->num_spots;
  if(n <= 0) return TRUE;
  const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
  const float iw = pp->iwidth, ih = pp->iheight;
  if(iw <= 0.0f || ih <= 0.0f) return FALSE;
  float *pts = dt_alloc_align_float(6 * (size_t)n);
  if(!pts) return FALSE;
  for(int i = 0; i < n; i++)
  {
    const dt_iop_dustspot_spot_t *s = &p->spot[i];
    const float dr = fmaxf(s->r, 1e-6f);
    pts[6 * i + 0] = s->x * iw;
    pts[6 * i + 1] = s->y * ih;
    pts[6 * i + 2] = (s->x + dr) * iw;
    pts[6 * i + 3] = s->y * ih;
    pts[6 * i + 4] = (s->x + s->dx) * iw;
    pts[6 * i + 5] = (s->y + s->dy) * ih;
  }
  const gboolean ok = dt_dev_distort_transform_plus(self->dev, self->dev->preview_pipe, 0.0,
                                                    DT_DEV_TRANSFORM_DIR_ALL, pts, (size_t)3 * n);
  if(ok)
  {
    for(int i = 0; i < n; i++)
    {
      const float dr = fmaxf(p->spot[i].r, 1e-6f);
      out[i].cx = pts[6 * i + 0];
      out[i].cy = pts[6 * i + 1];
      out[i].R = hypotf(pts[6 * i + 2] - pts[6 * i + 0], pts[6 * i + 3] - pts[6 * i + 1])
                 * (p->spot[i].r / dr);
      out[i].sx = pts[6 * i + 4];
      out[i].sy = pts[6 * i + 5];
    }
  }
  dt_free_align(pts);
  return ok;
}

static void _ds_update_label(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  const dt_iop_dustspot_params_t *p = (const dt_iop_dustspot_params_t *)self->params;
  if(!g || !p || !g->count_lbl) return;
  if(p->num_spots <= 0)
    gtk_label_set_text(GTK_LABEL(g->count_lbl), _("no spots yet"));
  else
  {
    int groups = 0, last = -1;
    for(int i = 0; i < p->num_spots; i++)
    {
      int seen = 0;
      for(int j = 0; j < i; j++)
        if(p->spot[j].group == p->spot[i].group) { seen = 1; break; }
      if(!seen) { groups++; last = p->spot[i].group; }
    }
    (void)last;
    gchar *txt = g_strdup_printf(_("%d spots healed"), groups);
    gtk_label_set_text(GTK_LABEL(g->count_lbl), txt);
    g_free(txt);
  }
}

static void _ds_commit(dt_iop_module_t *self)
{
  dt_dev_add_history_item(darktable.develop, self, TRUE);
  _ds_update_label(self);
  dt_control_queue_redraw_center();
}

static int _ds_next_group(const dt_iop_dustspot_params_t *p)
{
  int m = 0;
  for(int i = 0; i < p->num_spots; i++) m = MAX(m, p->spot[i].group);
  return m + 1;
}

static gboolean _ds_group_exists(const dt_iop_dustspot_params_t *p, const int group)
{
  for(int i = 0; i < p->num_spots; i++)
    if(p->spot[i].group == group) return TRUE;
  return FALSE;
}

static void _ds_delete_group(dt_iop_dustspot_params_t *p, const int group)
{
  int k = 0;
  for(int i = 0; i < p->num_spots; i++)
    if(p->spot[i].group != group) p->spot[k++] = p->spot[i];
  p->num_spots = k;
}

/* ------------------------------------------------------------------------------------------
 * automatic source selection
 * ---------------------------------------------------------------------------------------- */

static inline float _ds_logv(const float v)
{
  return _ds_log_ped(v);
}

static inline float _ds_sample(const ds_snap_t *s, const float x, const float y, const int ch)
{
  const float fx = CLAMP(x, 0.0f, (float)(s->w - 1) - 1e-3f);
  const float fy = CLAMP(y, 0.0f, (float)(s->h - 1) - 1e-3f);
  const int ix = (int)fx, iy = (int)fy;
  const float tx = fx - ix, ty = fy - iy;
  const float *p00 = s->buf + ((size_t)iy * s->w + ix) * 4;
  const float *p10 = p00 + 4;
  const float *p01 = p00 + (size_t)s->w * 4;
  const float *p11 = p01 + 4;
  const float a = _ds_logv(p00[ch]) * (1.0f - tx) + _ds_logv(p10[ch]) * tx;
  const float b = _ds_logv(p01[ch]) * (1.0f - tx) + _ds_logv(p11[ch]) * tx;
  return a * (1.0f - ty) + b * ty;
}

typedef struct ds_cand_circle_t
{
  float cx, cy, R;
} ds_cand_circle_t;

static gboolean _ds_snapshot_covers(const ds_snap_t *s,
                                    const dt_imgid_t imgid,
                                    const ds_cand_circle_t *c,
                                    const int n)
{
  if(!s->buf || s->w < 8 || s->h < 8 || s->imgid != imgid) return FALSE;
  for(int i = 0; i < n; i++)
  {
    if(c[i].cx < 0.0f || c[i].cy < 0.0f || c[i].cx >= (float)s->w || c[i].cy >= (float)s->h)
      return FALSE;
  }
  return TRUE;
}

static float _ds_cand_poly_dist(const float px,
                                const float py,
                                const ds_cand_circle_t *poly,
                                const int n_poly)
{
  if(n_poly <= 0) return 1e9f;
  if(n_poly == 1) return hypotf(px - poly[0].cx, py - poly[0].cy);
  float best2 = 1e30f;
  for(int j = 0; j < n_poly - 1; j++)
  {
    const float d2 = _ds_seg_dist2(px, py, poly[j].cx, poly[j].cy, poly[j + 1].cx, poly[j + 1].cy, NULL);
    if(d2 < best2) best2 = d2;
  }
  return sqrtf(best2);
}

static float _ds_score_offset(const ds_snap_t *s,
                              const ds_cand_circle_t *c,
                              const int n,
                              const ds_cand_circle_t *poly,
                              const int n_poly,
                              const float ox,
                              const float oy,
                              const gboolean heal,
                              const ds_cand_circle_t *others,
                              const int n_others)
{
  const float margin = 1.5f;
  int cnt = 0;
  double e_ring_acc = 0.0;
  double e_tone_acc = 0.0;
  double var_in_acc = 0.0, var_ring_acc = 0.0;
  int var_n = 0;
  float penalty = 0.0f;

  for(int i = 0; i < n; i++)
  {
    const float sx = c[i].cx + ox, sy = c[i].cy + oy;
    const float R = c[i].R;
    if(sx - 1.5f * R < margin || sy - 1.5f * R < margin
       || sx + 1.5f * R > s->w - 1 - margin || sy + 1.5f * R > s->h - 1 - margin)
      return 1e9f;
    if(_ds_cand_poly_dist(sx, sy, poly, n_poly) < 1.95f * R) return 1e9f;
    for(int j = 0; j < n_others; j++)
      if(hypotf(sx - others[j].cx, sy - others[j].cy) < R + others[j].R) return 1e9f;

    float ring_l[144];
    float dl_ch[3][144];
    int nr = 0;
    static const float radii[3] = { 1.15f, 1.35f, 1.6f };
    for(int a = 0; a < 48; a++)
    {
      const float th = (float)a * (2.0f * (float)M_PI / 48.0f);
      for(int k = 0; k < 3; k++)
      {
        const float qx = c[i].cx + radii[k] * R * cosf(th);
        const float qy = c[i].cy + radii[k] * R * sinf(th);
        if(_ds_cand_poly_dist(qx, qy, poly, n_poly) < 1.05f * R) continue;
        const float tx = qx + ox, ty = qy + oy;
        if(qx < 1 || qy < 1 || qx > s->w - 2 || qy > s->h - 2 || tx < 1 || ty < 1
           || tx > s->w - 2 || ty > s->h - 2)
          continue;
        float lm = 0.0f;
        for(int ch = 0; ch < 3; ch++)
        {
          const float sv = _ds_sample(s, tx, ty, ch);
          dl_ch[ch][nr] = _ds_sample(s, qx, qy, ch) - sv;
          lm += sv;
        }
        ring_l[nr] = lm / 3.0f;
        nr++;
        cnt++;
      }
    }

    if(nr >= 8)
    {
      float med_dl[3] = { 0.0f, 0.0f, 0.0f };
      for(int ch = 0; ch < 3; ch++)
      {
        float tmp[144];
        memcpy(tmp, dl_ch[ch], sizeof(float) * (size_t)nr);
        qsort(tmp, (size_t)nr, sizeof(float), _ds_cmp_f);
        med_dl[ch] = tmp[nr / 2];
        e_tone_acc += (double)med_dl[ch] * (double)med_dl[ch];
      }
      for(int k = 0; k < nr; k++)
      {
        double d2 = 0.0;
        for(int ch = 0; ch < 3; ch++)
        {
          const double d = heal ? (double)(dl_ch[ch][k] - med_dl[ch]) : (double)dl_ch[ch][k];
          d2 += d * d;
        }
        // Clamp extreme target-border outliers so a film border on one side of the
        // target ring doesn't dominate over tone matching.
        e_ring_acc += fmin(d2, 0.35);
      }

      // source cleanliness: texture variance & dust spikes inside the source disc vs its ring
      double mr = 0.0, vr = 0.0;
      for(int k = 0; k < nr; k++) mr += ring_l[k];
      mr /= nr;
      for(int k = 0; k < nr; k++) vr += (ring_l[k] - mr) * (ring_l[k] - mr);
      vr /= nr;
      float in_l[96];
      int ni = 0;
      static const float rr[3] = { 0.35f, 0.7f, 1.0f };
      for(int a = 0; a < 32; a++)
      {
        const float th = (float)a * (2.0f * (float)M_PI / 32.0f);
        for(int k = 0; k < 3; k++)
        {
          const float qx = sx + rr[k] * R * cosf(th), qy = sy + rr[k] * R * sinf(th);
          float lm = 0.0f;
          for(int ch = 0; ch < 3; ch++) lm += _ds_sample(s, qx, qy, ch);
          in_l[ni++] = lm / 3.0f;
        }
      }
      double mi = 0.0, vi = 0.0;
      for(int k = 0; k < ni; k++) mi += in_l[k];
      mi /= ni;
      for(int k = 0; k < ni; k++) vi += (in_l[k] - mi) * (in_l[k] - mi);
      vi /= ni;
      var_in_acc += vi;
      var_ring_acc += vr;
      var_n++;

      float sorted[96];
      memcpy(sorted, in_l, sizeof(float) * (size_t)ni);
      qsort(sorted, (size_t)ni, sizeof(float), _ds_cmp_f);
      const float med_in = sorted[ni / 2];
      float dev[96];
      for(int k = 0; k < ni; k++) dev[k] = fabsf(in_l[k] - med_in);
      qsort(dev, (size_t)ni, sizeof(float), _ds_cmp_f);
      const float mad_in = dev[ni / 2];
      if(dev[ni - 1] > 4.0f * mad_in + 0.04f) penalty += 1.0f;
    }
  }
  if(cnt < 24) return 1e9f;

  const double e_ring = e_ring_acc / cnt;
  const double e_tone = (var_n > 0) ? (e_tone_acc / var_n) : 0.0;
  const double e_clean = (var_n > 0) ? fmax(0.0, var_in_acc / var_n - 1.5 * var_ring_acc / var_n) : 0.0;
  const float R0 = fmaxf(c[0].R, 1.0f);
  const float e_dist = 0.015f * hypotf(ox, oy) / R0;
  float dir_pen = 0.0f;
  if(n_poly >= 2)
  {
    const float cdx = poly[n_poly - 1].cx - poly[0].cx;
    const float cdy = poly[n_poly - 1].cy - poly[0].cy;
    const float clen = hypotf(cdx, cdy);
    const float olen = hypotf(ox, oy);
    if(clen > 2.0f * R0 && olen > 1e-4f)
    {
      const float abs_cos = fabsf((cdx * ox + cdy * oy) / (clen * olen));
      if(abs_cos > 0.65f) dir_pen = 0.20f * (abs_cos - 0.65f) / 0.35f;
    }
  }
  return (float)(e_ring + 0.65 * e_tone + 0.6 * e_clean) + penalty * 0.5f + e_dist + dir_pen;
}

static gboolean _ds_map_probe_to_snap(dt_iop_module_t *self,
                                       const ds_snap_t *s,
                                       dt_dev_pixelpipe_t *pipe,
                                       const dt_iop_dustspot_spot_t *sp,
                                       const int n_sp,
                                       ds_cand_circle_t *out,
                                       const gboolean is_pipe_input)
{
  if(!s || n_sp <= 0 || s->iwidth <= 0.0f || s->iheight <= 0.0f) return FALSE;
  if(is_pipe_input || !pipe || !self || !self->dev)
  {
    const float sx = s->iwidth * s->roi.scale;
    const float sy = s->iheight * s->roi.scale;
    for(int i = 0; i < n_sp; i++)
    {
      out[i].cx = sp[i].x * sx - s->roi.x;
      out[i].cy = sp[i].y * sy - s->roi.y;
      out[i].R = fmaxf(sp[i].r * sx, 1.0f);
    }
    return TRUE;
  }

  float *pts = dt_alloc_align_float(4 * (size_t)n_sp);
  if(!pts) return FALSE;
  const float iw = s->iwidth;
  const float ih = s->iheight;
  for(int i = 0; i < n_sp; i++)
  {
    const float dr = fmaxf(sp[i].r, 1e-6f);
    pts[4 * i + 0] = sp[i].x * iw;
    pts[4 * i + 1] = sp[i].y * ih;
    pts[4 * i + 2] = (sp[i].x + dr) * iw;
    pts[4 * i + 3] = sp[i].y * ih;
  }
  const gboolean ok = dt_dev_distort_transform_plus(self->dev, pipe, self->iop_order,
                                                    DT_DEV_TRANSFORM_DIR_BACK_EXCL, pts, (size_t)2 * n_sp);
  if(ok)
  {
    const float sc = s->roi.scale;
    for(int i = 0; i < n_sp; i++)
    {
      const float dr = fmaxf(sp[i].r, 1e-6f);
      const float cx = pts[4 * i + 0] * sc - s->roi.x;
      const float cy = pts[4 * i + 1] * sc - s->roi.y;
      const float rx = pts[4 * i + 2] * sc - s->roi.x;
      const float ry = pts[4 * i + 3] * sc - s->roi.y;
      out[i].cx = cx;
      out[i].cy = cy;
      out[i].R = fmaxf(hypotf(rx - cx, ry - cy) * (sp[i].r / dr), 1.0f);
    }
  }
  dt_free_align(pts);
  return ok;
}

static gboolean _ds_search_snapshot_source(dt_iop_module_t *self,
                                           const ds_snap_t *snap,
                                           dt_dev_pixelpipe_t *snap_pipe,
                                           const gboolean is_pipe_input,
                                           const dt_iop_dustspot_params_t *p,
                                           const int first,
                                           const int n,
                                           float *out_dx,
                                           float *out_dy)
{
  ds_cand_circle_t poly[DS_STRIP_VERTS_MAX];
  const int n_poly = MIN(n, DS_STRIP_VERTS_MAX);
  if(!_ds_map_probe_to_snap(self, snap, snap_pipe, &p->spot[first], n_poly, poly, is_pipe_input))
    return FALSE;
  if(!_ds_snapshot_covers(snap, snap->imgid, poly, n_poly))
    return FALSE;

  ds_cand_circle_t circ[48];
  int m = 0;
  if(n_poly == 1)
  {
    circ[0] = poly[0];
    m = 1;
  }
  else
  {
    float cum_l[DS_STRIP_VERTS_MAX];
    cum_l[0] = 0.0f;
    for(int j = 1; j < n_poly; j++)
      cum_l[j] = cum_l[j - 1] + hypotf(poly[j].cx - poly[j - 1].cx, poly[j].cy - poly[j - 1].cy);
    const float poly_len = cum_l[n_poly - 1];
    m = CLAMP((int)ceilf(poly_len / fmaxf(1.2f * poly[0].R, 2.0f)) + 1, 2, 48);
    for(int i = 0; i < m; i++)
    {
      const float target_s = (m > 1) ? ((float)i / (float)(m - 1)) * poly_len : 0.0f;
      int seg = 0;
      while(seg < n_poly - 2 && cum_l[seg + 1] < target_s) seg++;
      const float seg_l = cum_l[seg + 1] - cum_l[seg];
      const float t = (seg_l > 1e-6f) ? CLAMP((target_s - cum_l[seg]) / seg_l, 0.0f, 1.0f) : 0.0f;
      circ[i].cx = poly[seg].cx + t * (poly[seg + 1].cx - poly[seg].cx);
      circ[i].cy = poly[seg].cy + t * (poly[seg + 1].cy - poly[seg].cy);
      circ[i].R = poly[0].R;
    }
  }

  ds_cand_circle_t others[DT_DUSTSPOT_MAX];
  int n_others = 0;
  if(first > 0)
  {
    if(_ds_map_probe_to_snap(self, snap, snap_pipe, p->spot, first, others, is_pipe_input))
      n_others += first;
  }
  const int after_idx = first + n;
  if(after_idx < p->num_spots)
  {
    const int rem = p->num_spots - after_idx;
    if(_ds_map_probe_to_snap(self, snap, snap_pipe, &p->spot[after_idx], rem, others + n_others, is_pipe_input))
      n_others += rem;
  }

  float rs = 1.0f;
  for(int i = 0; i < m; i++) rs = fmaxf(rs, circ[i].R);
  const gboolean heal = (p->mode == DT_DUSTSPOT_HEAL);
  static const float dists[6] = { 2.2f, 2.8f, 3.6f, 4.8f, 6.4f, 8.5f };
  float best = 1e9f, bx = 0.0f, by = 0.0f;
  gboolean found = FALSE;
  for(int di = 0; di < 6; di++)
  {
    const float d = fmaxf(dists[di] * rs, 3.0f);
    for(int a = 0; a < 32; a++)
    {
      const float th = (float)a * (2.0f * (float)M_PI / 32.0f);
      const float ox = d * cosf(th), oy = d * sinf(th);
      const float sc = _ds_score_offset(snap, circ, m, poly, n_poly, ox, oy, heal, others, n_others);
      if(sc < best)
      {
        best = sc;
        bx = ox;
        by = oy;
        found = TRUE;
      }
    }
  }
  if(!found || best >= 1e8f) return FALSE;

  if(is_pipe_input || !snap_pipe || !self || !self->dev)
  {
    const float sx = snap->iwidth * snap->roi.scale;
    const float sy = snap->iheight * snap->roi.scale;
    *out_dx = bx / sx;
    *out_dy = by / sy;
    return TRUE;
  }

  const dt_iop_dustspot_spot_t *mid_sp = &p->spot[first + n / 2];
  float DT_ALIGNED_ARRAY mid_pt[2] = { mid_sp->x * snap_pipe->iwidth, mid_sp->y * snap_pipe->iheight };
  if(dt_dev_distort_transform_plus(self->dev, snap_pipe, self->iop_order,
                                   DT_DEV_TRANSFORM_DIR_BACK_EXCL, mid_pt, 1))
  {
    float DT_ALIGNED_ARRAY src_pt[2] = {
      mid_pt[0] + bx / snap->roi.scale,
      mid_pt[1] + by / snap->roi.scale
    };
    if(dt_dev_distort_backtransform_plus(self->dev, snap_pipe, self->iop_order,
                                         DT_DEV_TRANSFORM_DIR_BACK_EXCL, src_pt, 1))
    {
      *out_dx = src_pt[0] / (float)snap_pipe->iwidth - mid_sp->x;
      *out_dy = src_pt[1] / (float)snap_pipe->iheight - mid_sp->y;
      return TRUE;
    }
  }
  return FALSE;
}

/* Finds a clean source offset (normalised) for the polyline [first, first+n) of p. */
static void _ds_find_source(dt_iop_module_t *self,
                            const dt_iop_dustspot_params_t *p,
                            const int first,
                            const int n,
                            float *out_dx,
                            float *out_dy)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  const dt_imgid_t imgid = self->dev->image_storage.id;
  const dt_iop_dustspot_spot_t *first_sp = &p->spot[first];
  const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
  const float iw = (pp && pp->iwidth > 0) ? (float)pp->iwidth : _ds_full_width(self);
  const float ih = (pp && pp->iheight > 0) ? (float)pp->iheight : iw;
  const float r_px = fmaxf(first_sp->r * iw, 2.0f);

  if(n >= 2)
  {
    const float tx = (p->spot[first + n - 1].x - first_sp->x) * iw;
    const float ty = (p->spot[first + n - 1].y - first_sp->y) * ih;
    const float len = hypotf(tx, ty);
    const float nx = (len > 1e-6f) ? -ty / len : 1.0f;
    const float ny = (len > 1e-6f) ? tx / len : 0.0f;
    const float off = 2.5f * r_px;
    const float cand_dx = (off * nx) / iw;
    const float cand_dy = (off * ny) / ih;
    if(first_sp->x + cand_dx >= 0.02f && first_sp->x + cand_dx <= 0.98f
       && first_sp->y + cand_dy >= 0.02f && first_sp->y + cand_dy <= 0.98f)
    {
      *out_dx = cand_dx;
      *out_dy = cand_dy;
    }
    else
    {
      *out_dx = -cand_dx;
      *out_dy = -cand_dy;
    }
  }
  else
  {
    const float cand_dx = (2.5f * r_px) / iw;
    *out_dx = (first_sp->x + cand_dx < 0.98f) ? cand_dx : -cand_dx;
    *out_dy = 0.0f;
  }
  if(!g || n <= 0) return;

  ds_snap_t cand_snaps[2] = { { 0 }, { 0 } };
  float *copies[2] = { NULL, NULL };

  dt_iop_gui_enter_critical_section(self);
  const ds_snap_t *choices[2] = { &g->snap_full, &g->snap_prev };
  for(int k = 0; k < 2; k++)
  {
    const ds_snap_t *cs = choices[k];
    if(!cs->buf || cs->w < 8 || cs->h < 8 || cs->imgid != imgid) continue;
    const size_t nf = (size_t)cs->w * cs->h * 4;
    copies[k] = (float *)malloc(nf * sizeof(float));
    if(copies[k])
    {
      memcpy(copies[k], cs->buf, nf * sizeof(float));
      cand_snaps[k] = *cs;
      cand_snaps[k].buf = copies[k];
    }
  }
  dt_iop_gui_leave_critical_section(self);

  gboolean ok = FALSE;
  for(int k = 0; k < 2 && !ok; k++)
  {
    if(!cand_snaps[k].buf) continue;
    dt_dev_pixelpipe_t *snap_pipe = cand_snaps[k].is_preview ? self->dev->preview_pipe : self->dev->full.pipe;
    ok = _ds_search_snapshot_source(self, &cand_snaps[k], snap_pipe, FALSE, p, first, n, out_dx, out_dy);
  }
  free(copies[0]);
  free(copies[1]);
  if(ok) return;

  if(self->dev->image_storage.buf_dsc.filters == 0u
     && self->dev->image_storage.buf_dsc.channels == 4
     && self->dev->image_storage.buf_dsc.datatype == TYPE_FLOAT)
  {
    dt_mipmap_buffer_t fbuf = { .size = DT_MIPMAP_NONE };
    dt_mipmap_cache_get(&fbuf, imgid, DT_MIPMAP_FULL, DT_MIPMAP_TESTLOCK, 'r');
    if(fbuf.buf && fbuf.width >= 8 && fbuf.height >= 8)
    {
      ds_snap_t local = { 0 };
      local.imgid = imgid;
      local.iwidth = fbuf.width;
      local.iheight = fbuf.height;
      local.roi.x = 0;
      local.roi.y = 0;
      local.roi.width = fbuf.width;
      local.roi.height = fbuf.height;
      local.roi.scale = 1.0f;
      local.w = fbuf.width;
      local.h = fbuf.height;
      local.buf = (float *)fbuf.buf;
      ok = _ds_search_snapshot_source(self, &local, NULL, TRUE, p, first, n, out_dx, out_dy);
    }
    dt_mipmap_cache_release(&fbuf);
    if(ok) return;
  }

  dt_mipmap_buffer_t mbuf = { .size = DT_MIPMAP_NONE };
  dt_mipmap_cache_get(&mbuf, imgid, DT_MIPMAP_F, DT_MIPMAP_TESTLOCK, 'r');
  if(mbuf.buf && mbuf.width >= 8 && mbuf.height >= 8)
  {
    ds_snap_t local = { 0 };
    local.imgid = imgid;
    local.iwidth = mbuf.width;
    local.iheight = mbuf.height;
    local.roi.x = 0;
    local.roi.y = 0;
    local.roi.width = mbuf.width;
    local.roi.height = mbuf.height;
    local.roi.scale = 1.0f;
    local.w = mbuf.width;
    local.h = mbuf.height;
    local.buf = (float *)mbuf.buf;
    _ds_search_snapshot_source(self, &local, NULL, TRUE, p, first, n, out_dx, out_dy);
  }
  dt_mipmap_cache_release(&mbuf);
}

/* ------------------------------------------------------------------------------------------
 * interaction
 * ---------------------------------------------------------------------------------------- */

static float _ds_brush_norm(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  return g->brush_px / _ds_full_width(self);
}

static void _ds_set_brush(dt_iop_module_t *self, const float px)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  g->brush_px = CLAMP(px, DS_BRUSH_MIN_PX, DS_BRUSH_MAX_PX);
  dt_conf_set_float(DS_BRUSH_CONF_KEY, g->brush_px);
  ++darktable.gui->reset;
  dt_bauhaus_slider_set(g->brush, g->brush_px);
  --darktable.gui->reset;
  dt_control_queue_redraw_center();
}

static float _ds_poly_dist_scr(const float mx,
                               const float my,
                               const ds_scr_t *scr,
                               const int K,
                               const gboolean source)
{
  if(K <= 0) return 1e9f;
  if(K == 1)
    return hypotf(mx - (source ? scr[0].sx : scr[0].cx), my - (source ? scr[0].sy : scr[0].cy));
  float best2 = 1e30f;
  for(int j = 0; j < K - 1; j++)
  {
    const float ax = source ? scr[j].sx : scr[j].cx;
    const float ay = source ? scr[j].sy : scr[j].cy;
    const float bx = source ? scr[j + 1].sx : scr[j + 1].cx;
    const float by = source ? scr[j + 1].sy : scr[j + 1].cy;
    const float d2 = _ds_seg_dist2(mx, my, ax, ay, bx, by, NULL);
    if(d2 < best2) best2 = d2;
  }
  return sqrtf(best2);
}

static void _ds_hit_test(dt_iop_module_t *self,
                         const float pzx,
                         const float pzy,
                         const float zoom_scale,
                         int *hit_idx,
                         ds_part_t *hit_part)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  const dt_iop_dustspot_params_t *p = (const dt_iop_dustspot_params_t *)self->params;
  *hit_idx = -1;
  *hit_part = DS_PART_NONE;
  if(p->num_spots <= 0) return;
  float wd = 0.0f, ht = 0.0f;
  if(!dt_dev_get_preview_size(self->dev, &wd, &ht)) return;
  ds_scr_t *scr = (ds_scr_t *)malloc(sizeof(ds_scr_t) * (size_t)p->num_spots);
  if(!scr) return;
  if(!_ds_project(self, p, scr))
  {
    free(scr);
    return;
  }
  const float mx = pzx * wd, my = pzy * ht;
  const float thr = DT_PIXEL_APPLY_DPI(7.0f) / fmaxf(zoom_scale, 1e-4f);

  // 1. source outline & target edge of the selected group
  if(g->sel_group > 0)
  {
    for(int i0 = 0; i0 < p->num_spots;)
    {
      const int K = _ds_group_len(p->spot, p->num_spots, i0);
      if(p->spot[i0].group == g->sel_group)
      {
        const float R = scr[i0].R;
        if(_ds_poly_dist_scr(mx, my, scr + i0, K, TRUE) <= fmaxf(R, thr))
        {
          *hit_idx = i0;
          *hit_part = DS_PART_SOURCE;
          free(scr);
          return;
        }
        if(fabsf(_ds_poly_dist_scr(mx, my, scr + i0, K, FALSE) - R) <= thr)
        {
          *hit_idx = i0;
          *hit_part = DS_PART_EDGE;
          free(scr);
          return;
        }
      }
      i0 += K;
    }
  }
  // 2. any target spot or strip (smallest relative distance)
  float best = 1e9f;
  for(int i0 = 0; i0 < p->num_spots;)
  {
    const int K = _ds_group_len(p->spot, p->num_spots, i0);
    const float d = _ds_poly_dist_scr(mx, my, scr + i0, K, FALSE);
    const float lim = fmaxf(scr[i0].R, thr);
    if(d <= lim && d / lim < best)
    {
      best = d / lim;
      *hit_idx = i0;
      *hit_part = DS_PART_TARGET;
    }
    i0 += K;
  }
  free(scr);
}

static void _ds_circle_distance_norm(dt_iop_module_t *self, const float ax, const float ay,
                                     const float bx, const float by, float *dist)
{
  const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
  *dist = hypotf((ax - bx) * pp->iwidth, (ay - by) * pp->iheight) / fmaxf(pp->iwidth, 1.0f);
}

int mouse_moved(dt_iop_module_t *self,
                const float pzx,
                const float pzy,
                const double pressure,
                const int which,
                const float zoom_scale)
{
  (void)pressure;
  (void)which;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  if(!g || !self->dev || self->dev->gui_module != self) return 0;

  g->cur_px = pzx;
  g->cur_py = pzy;
  g->cur_valid = (pzx >= 0.0f && pzx <= 1.0f && pzy >= 0.0f && pzy <= 1.0f);

  float nx = 0.0f, ny = 0.0f;
  const gboolean have_n = _ds_ptr_to_norm(self, pzx, pzy, &nx, &ny);

  if(g->drag != DS_DRAG_NONE && have_n)
  {
    float wd = 0.0f, ht = 0.0f;
    dt_dev_get_preview_size(self->dev, &wd, &ht);
    if(g->drag == DS_DRAG_PENDING)
    {
      const float mv = hypotf((pzx - g->press_px) * wd, (pzy - g->press_py) * ht) * zoom_scale;
      if(mv >= DT_PIXEL_APPLY_DPI(5.0f))
      {
        g->drag = DS_DRAG_STROKE;
        g->n_stroke = 0;
        g->stroke[g->n_stroke++] = (ds_pt_t){ g->press_nx, g->press_ny };
      }
    }
    if(g->drag == DS_DRAG_STROKE)
    {
      const ds_pt_t last = g->stroke[g->n_stroke - 1];
      float dist;
      _ds_circle_distance_norm(self, nx, ny, last.x, last.y, &dist);
      const float min_step = fmaxf(0.05f * _ds_brush_norm(self), 0.6f / _ds_full_width(self));
      if(dist >= min_step && g->n_stroke < DS_STROKE_MAX)
        g->stroke[g->n_stroke++] = (ds_pt_t){ nx, ny };
    }
    else if(g->drag == DS_DRAG_MOVE || g->drag == DS_DRAG_SOURCE || g->drag == DS_DRAG_RESIZE)
    {
      g->drag_moved = TRUE;
      const float ddx = nx - g->press_nx, ddy = ny - g->press_ny;
      const dt_iop_dustspot_params_t *pp = &g->press_params;
      const int grp = pp->spot[g->drag_idx].group;
      float resize_ratio = 1.0f;
      if(g->drag == DS_DRAG_RESIZE)
      {
        const dt_dev_pixelpipe_t *pipe_p = self->dev->preview_pipe;
        const float iw = fmaxf(pipe_p->iwidth, 1.0f), ih = fmaxf(pipe_p->iheight, 1.0f);
        int gi0 = 0;
        while(gi0 < pp->num_spots && pp->spot[gi0].group != grp) gi0++;
        const int gK = (gi0 < pp->num_spots) ? _ds_group_len(pp->spot, pp->num_spots, gi0) : 0;
        float d0 = 0.0f, d1 = 0.0f;
        if(gK == 1)
        {
          d0 = hypotf((g->press_nx - pp->spot[gi0].x) * iw, (g->press_ny - pp->spot[gi0].y) * ih);
          d1 = hypotf((nx - pp->spot[gi0].x) * iw, (ny - pp->spot[gi0].y) * ih);
        }
        else if(gK >= 2)
        {
          float b0 = 1e30f, b1 = 1e30f;
          for(int j = 0; j < gK - 1; j++)
          {
            const float ax = pp->spot[gi0 + j].x * iw, ay = pp->spot[gi0 + j].y * ih;
            const float bx = pp->spot[gi0 + j + 1].x * iw, by = pp->spot[gi0 + j + 1].y * ih;
            b0 = fminf(b0, _ds_seg_dist2(g->press_nx * iw, g->press_ny * ih, ax, ay, bx, by, NULL));
            b1 = fminf(b1, _ds_seg_dist2(nx * iw, ny * ih, ax, ay, bx, by, NULL));
          }
          d0 = sqrtf(b0);
          d1 = sqrtf(b1);
        }
        resize_ratio = (d0 > 1e-4f) ? d1 / d0 : 1.0f;
      }
      float eff_ddx = ddx, eff_ddy = ddy;
      if(g->drag == DS_DRAG_MOVE)
      {
        float min_ddx = -1e9f, max_ddx = 1e9f;
        float min_ddy = -1e9f, max_ddy = 1e9f;
        for(int i = 0; i < pp->num_spots && i < p->num_spots; i++)
        {
          if(pp->spot[i].group != grp) continue;
          min_ddx = fmaxf(min_ddx, -pp->spot[i].x);
          max_ddx = fminf(max_ddx, 1.0f - pp->spot[i].x);
          min_ddy = fmaxf(min_ddy, -pp->spot[i].y);
          max_ddy = fminf(max_ddy, 1.0f - pp->spot[i].y);
        }
        eff_ddx = CLAMP(ddx, min_ddx, max_ddx);
        eff_ddy = CLAMP(ddy, min_ddy, max_ddy);
      }
      for(int i = 0; i < pp->num_spots && i < p->num_spots; i++)
      {
        if(pp->spot[i].group != grp) continue;
        if(g->drag == DS_DRAG_MOVE)
        {
          p->spot[i].x = pp->spot[i].x + eff_ddx;
          p->spot[i].y = pp->spot[i].y + eff_ddy;
          p->spot[i].dx = pp->spot[i].dx - eff_ddx;
          p->spot[i].dy = pp->spot[i].dy - eff_ddy;
        }
        else if(g->drag == DS_DRAG_SOURCE)
        {
          p->spot[i].dx = pp->spot[i].dx + ddx;
          p->spot[i].dy = pp->spot[i].dy + ddy;
        }
        else
        {
          const float rmin = DS_BRUSH_MIN_PX * 0.5f / _ds_full_width(self);
          const float rmax = DS_BRUSH_MAX_PX * 4.0f / _ds_full_width(self);
          p->spot[i].r = CLAMP(pp->spot[i].r * resize_ratio, rmin, rmax);
        }
      }
    }
    dt_control_queue_redraw_center();
    return 1;
  }

  int hit = -1;
  ds_part_t part = DS_PART_NONE;
  _ds_hit_test(self, pzx, pzy, zoom_scale, &hit, &part);
  if(hit != g->hover_idx || part != g->hover_part)
  {
    g->hover_idx = hit;
    g->hover_part = part;
  }
  if(part == DS_PART_EDGE)
    dt_control_change_cursor("se-resize");
  else if(part == DS_PART_TARGET || part == DS_PART_SOURCE)
    dt_control_change_cursor("move");
  else if(g->cur_valid)
    dt_control_change_cursor("crosshair");
  else
    dt_control_change_cursor("default");
  dt_control_queue_redraw_center();
  return 0;
}

int mouse_leave(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g) return 0;
  g->cur_valid = FALSE;
  g->hover_idx = -1;
  g->hover_part = DS_PART_NONE;
  dt_control_queue_redraw_center();
  return 0;
}

int button_pressed(dt_iop_module_t *self,
                   const float pzx,
                   const float pzy,
                   const double pressure,
                   const int which,
                   const int type,
                   const uint32_t state,
                   const float zoom_scale)
{
  (void)pressure;
  (void)state;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  if(!g || !self->dev || self->dev->gui_module != self) return 0;
  if(type == GDK_2BUTTON_PRESS && which == GDK_BUTTON_PRIMARY) return 1;

  int hit = -1;
  ds_part_t part = DS_PART_NONE;
  _ds_hit_test(self, pzx, pzy, zoom_scale, &hit, &part);

  if(which == GDK_BUTTON_SECONDARY)
  {
    if(hit >= 0 && part != DS_PART_NONE)
    {
      _ds_delete_group(p, p->spot[hit].group);
      g->sel_group = -1;
      g->hover_idx = -1;
      g->hover_part = DS_PART_NONE;
      _ds_commit(self);
      return 1;
    }
    return 0;
  }
  if(which != GDK_BUTTON_PRIMARY) return 0;

  float nx = 0.0f, ny = 0.0f;
  const gboolean in_image = (pzx >= 0.0f && pzx <= 1.0f && pzy >= 0.0f && pzy <= 1.0f);
  if(!_ds_ptr_to_norm(self, pzx, pzy, &nx, &ny)) return 0;

  g->press_nx = nx;
  g->press_ny = ny;
  g->press_px = pzx;
  g->press_py = pzy;
  g->drag_moved = FALSE;

  if(hit >= 0 && part != DS_PART_NONE)
  {
    g->sel_group = p->spot[hit].group;
    g->drag_idx = hit;
    g->press_params = *p;
    g->drag = (part == DS_PART_SOURCE) ? DS_DRAG_SOURCE
            : (part == DS_PART_EDGE)   ? DS_DRAG_RESIZE
                                       : DS_DRAG_MOVE;
    dt_control_queue_redraw_center();
    return 1;
  }

  if(!in_image) return 0; // let the darkroom pan the canvas

  g->sel_group = -1;
  g->drag = DS_DRAG_PENDING;
  dt_control_queue_redraw_center();
  return 1;
}

static void _ds_append_circles(dt_iop_module_t *self,
                               const ds_pt_t *pts,
                               const int n_pts)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  const int room = DT_DUSTSPOT_MAX - p->num_spots;
  if(room <= 0)
  {
    dt_toast_log(_("maximum number of spots reached"));
    return;
  }
  const int n = MIN(n_pts, room);
  if(n < n_pts) dt_toast_log(_("maximum number of spots reached"));

  const int group = _ds_next_group(p);
  const int first = p->num_spots;
  const float r = _ds_brush_norm(self);
  for(int i = 0; i < n; i++)
  {
    dt_iop_dustspot_spot_t *s = &p->spot[p->num_spots++];
    s->x = CLAMP(pts[i].x, 0.0f, 1.0f);
    s->y = CLAMP(pts[i].y, 0.0f, 1.0f);
    s->r = r;
    s->dx = s->dy = 0.0f;
    s->group = group;
  }
  float dx = 0.0f, dy = 0.0f;
  _ds_find_source(self, p, first, n, &dx, &dy);
  for(int i = first; i < first + n; i++)
  {
    p->spot[i].dx = dx;
    p->spot[i].dy = dy;
  }
  g->sel_group = group;
  _ds_commit(self);
}

static int _ds_simplify_stroke(dt_iop_module_t *self,
                               const ds_pt_t *raw,
                               const int n_raw,
                               ds_pt_t *out,
                               const int max_out)
{
  if(n_raw <= 0 || max_out <= 0) return 0;
  if(n_raw == 1 || max_out == 1)
  {
    out[0] = raw[0];
    return 1;
  }
  const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
  const float fw = _ds_full_width(self);
  const float fh = (pp && pp->iwidth > 0 && pp->iheight > 0)
                       ? fw * ((float)pp->iheight / (float)pp->iwidth)
                       : fw;
  float total_l = 0.0f;
  for(int i = 1; i < n_raw; i++)
    total_l += hypotf((raw[i].x - raw[i - 1].x) * fw, (raw[i].y - raw[i - 1].y) * fh);
  if(total_l < 0.5f)
  {
    out[0] = raw[0];
    return 1;
  }

  const dt_iop_dustspot_gui_data_t *g = (const dt_iop_dustspot_gui_data_t *)self->gui_data;
  const float bpx = g ? g->brush_px : DS_BRUSH_DEF_PX;
  float eps = CLAMP(0.04f * bpx, 0.25f, 1.5f);
  uint8_t keep[DS_STROKE_MAX];
  int n_keep = 0;
  for(int pass = 0; pass < 7; pass++)
  {
    memset(keep, 0, (size_t)n_raw);
    keep[0] = 1;
    keep[n_raw - 1] = 1;
    int stk[128][2];
    int sp = 0;
    stk[sp][0] = 0;
    stk[sp][1] = n_raw - 1;
    sp++;
    while(sp > 0)
    {
      sp--;
      const int a = stk[sp][0], b = stk[sp][1];
      if(b <= a + 1) continue;
      const float ax = raw[a].x * fw, ay = raw[a].y * fh;
      const float bx = raw[b].x * fw, by = raw[b].y * fh;
      float max_d2 = -1.0f;
      int best_i = -1;
      for(int i = a + 1; i < b; i++)
      {
        const float d2 = _ds_seg_dist2(raw[i].x * fw, raw[i].y * fh, ax, ay, bx, by, NULL);
        if(d2 > max_d2)
        {
          max_d2 = d2;
          best_i = i;
        }
      }
      if(best_i >= 0 && max_d2 > eps * eps)
      {
        keep[best_i] = 1;
        if(sp + 2 <= 128)
        {
          if(best_i - a >= b - best_i)
          {
            stk[sp][0] = a;
            stk[sp][1] = best_i;
            sp++;
            stk[sp][0] = best_i;
            stk[sp][1] = b;
            sp++;
          }
          else
          {
            stk[sp][0] = best_i;
            stk[sp][1] = b;
            sp++;
            stk[sp][0] = a;
            stk[sp][1] = best_i;
            sp++;
          }
        }
      }
    }
    n_keep = 0;
    for(int i = 0; i < n_raw; i++)
      if(keep[i]) n_keep++;
    if(n_keep <= max_out) break;
    eps *= 1.5f;
  }

  if(n_keep <= max_out)
  {
    int k = 0;
    for(int i = 0; i < n_raw; i++)
      if(keep[i]) out[k++] = raw[i];
    return k;
  }

  int kept_idx[DS_STROKE_MAX];
  int nk = 0;
  for(int i = 0; i < n_raw; i++)
    if(keep[i]) kept_idx[nk++] = i;
  for(int j = 0; j < max_out; j++)
  {
    const int idx = (max_out > 1) ? (int)((float)j * (float)(nk - 1) / (float)(max_out - 1) + 0.5f) : 0;
    out[j] = raw[kept_idx[idx]];
  }
  return max_out;
}

int button_released(dt_iop_module_t *self,
                    const float pzx,
                    const float pzy,
                    const int which,
                    const uint32_t state,
                    const float zoom_scale)
{
  (void)state;
  (void)zoom_scale;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  if(!g || which != GDK_BUTTON_PRIMARY || g->drag == DS_DRAG_NONE) return 0;

  const ds_drag_t mode = g->drag;
  g->drag = DS_DRAG_NONE;

  if(mode == DS_DRAG_PENDING)
  {
    const ds_pt_t pt = { g->press_nx, g->press_ny };
    _ds_append_circles(self, &pt, 1);
  }
  else if(mode == DS_DRAG_STROKE)
  {
    if(g->n_stroke >= 1)
    {
      float end_nx = 0.0f, end_ny = 0.0f;
      if(_ds_ptr_to_norm(self, pzx, pzy, &end_nx, &end_ny) && g->n_stroke < DS_STROKE_MAX)
      {
        const ds_pt_t last = g->stroke[g->n_stroke - 1];
        if(end_nx != last.x || end_ny != last.y)
          g->stroke[g->n_stroke++] = (ds_pt_t){ end_nx, end_ny };
      }
      const int room = DT_DUSTSPOT_MAX - p->num_spots;
      const int max_out = MIN(DS_STRIP_VERTS_MAX, MAX(1, room));
      ds_pt_t simp[DS_STRIP_VERTS_MAX];
      const int n_simp = _ds_simplify_stroke(self, g->stroke, g->n_stroke, simp, max_out);
      g->n_stroke = 0;
      if(n_simp > 0) _ds_append_circles(self, simp, n_simp);
    }
  }
  else if(g->drag_moved)
  {
    _ds_commit(self);
  }
  g->n_stroke = 0;
  dt_control_queue_redraw_center();
  return 1;
}

int scrolled(dt_iop_module_t *self,
             const float pzx,
             const float pzy,
             const int up,
             const uint32_t state)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  if(!g || !self->dev || self->dev->gui_module != self) return 0;
  if(!dt_modifier_is(state, GDK_SHIFT_MASK)) return 0;
  if(pzx < 0.0f || pzx > 1.0f || pzy < 0.0f || pzy > 1.0f) return 0;

  const float f = up ? 1.1f : 1.0f / 1.1f;
  if(g->hover_idx >= 0 && g->hover_part != DS_PART_NONE && g->hover_idx < p->num_spots)
  {
    const int grp = p->spot[g->hover_idx].group;
    const float rmin = DS_BRUSH_MIN_PX * 0.5f / _ds_full_width(self);
    const float rmax = DS_BRUSH_MAX_PX * 4.0f / _ds_full_width(self);
    for(int i = 0; i < p->num_spots; i++)
      if(p->spot[i].group == grp) p->spot[i].r = CLAMP(p->spot[i].r * f, rmin, rmax);
    g->sel_group = grp;
    _ds_commit(self);
    return 1;
  }
  _ds_set_brush(self, g->brush_px * f);
  return 1;
}

static gboolean _ds_key_pressed(dt_iop_module_t *mod, const guint keyval)
{
  if(!mod || !mod->dev || mod->dev->gui_module != mod || !dt_iop_module_is(mod, "dustspot")) return FALSE;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)mod->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)mod->params;
  if(!g) return FALSE;

  if(keyval == GDK_KEY_BackSpace || keyval == GDK_KEY_Delete || keyval == GDK_KEY_KP_Delete)
  {
    if(g->sel_group > 0 && _ds_group_exists(p, g->sel_group))
    {
      _ds_delete_group(p, g->sel_group);
      g->sel_group = -1;
      g->hover_idx = -1;
      g->hover_part = DS_PART_NONE;
      _ds_commit(mod);
      return TRUE;
    }
    return FALSE;
  }
  if(keyval == GDK_KEY_bracketleft)
  {
    _ds_set_brush(mod, g->brush_px / 1.15f);
    return TRUE;
  }
  if(keyval == GDK_KEY_bracketright)
  {
    _ds_set_brush(mod, g->brush_px * 1.15f);
    return TRUE;
  }
  return FALSE;
}

gboolean canvas_overlay_active(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  return g && (g->hover_idx >= 0 || g->drag != DS_DRAG_NONE);
}

static void _ds_circle_path(cairo_t *cr, const float cx, const float cy, const double r_draw)
{
  cairo_new_sub_path(cr);
  cairo_arc(cr, cx, cy, fmax(r_draw, 1e-5), 0.0, 2.0 * M_PI);
}

static void _ds_stroke_ring(cairo_t *cr, const float cx, const float cy, const float R,
                            const double lw, const double cr_, const double cg, const double cb)
{
  const double r_draw = fmax((double)R, 0.35 * lw);
  const double lw_eff = fmin(lw, fmax(0.45 * lw, 0.85 * r_draw));
  _ds_circle_path(cr, cx, cy, r_draw);
  cairo_set_line_width(cr, lw_eff * 2.0);
  cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.55);
  cairo_stroke_preserve(cr);
  cairo_set_line_width(cr, lw_eff);
  cairo_set_source_rgba(cr, cr_, cg, cb, 0.95);
  cairo_stroke(cr);
}

static void _ds_draw_capsule(cairo_t *cr,
                             const float *xy,
                             const int K,
                             const float R,
                             const double lw,
                             const double cr_,
                             const double cg,
                             const double cb,
                             const gboolean dashed)
{
  if(K <= 0) return;
  if(K == 1)
  {
    cairo_save(cr);
    if(dashed)
    {
      double dash[2] = { 5.0 * lw, 4.0 * lw };
      cairo_set_dash(cr, dash, 2, 0.0);
    }
    _ds_stroke_ring(cr, xy[0], xy[1], R, lw, cr_, cg, cb);
    cairo_restore(cr);
    return;
  }

  const double r_draw = fmax((double)R, 0.35 * lw);
  const double lw_eff = fmin(lw, fmax(0.45 * lw, 0.85 * r_draw));

  float bx0 = xy[0], bx1 = xy[0], by0 = xy[1], by1 = xy[1];
  for(int j = 1; j < K; j++)
  {
    bx0 = fminf(bx0, xy[2 * j]);
    bx1 = fmaxf(bx1, xy[2 * j]);
    by0 = fminf(by0, xy[2 * j + 1]);
    by1 = fmaxf(by1, xy[2 * j + 1]);
  }
  const double pad = r_draw + 4.0 * lw_eff;
  double cx0 = 0.0, cy0 = 0.0, cx1 = 0.0, cy1 = 0.0;
  cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
  const double ix0 = fmax(cx0, (double)bx0 - pad);
  const double iy0 = fmax(cy0, (double)by0 - pad);
  const double ix1 = fmin(cx1, (double)bx1 + pad);
  const double iy1 = fmin(cy1, (double)by1 + pad);
  if(ix1 <= ix0 || iy1 <= iy0) return;

  cairo_save(cr);
  cairo_rectangle(cr, ix0, iy0, ix1 - ix0, iy1 - iy0);
  cairo_clip(cr);
  cairo_push_group(cr);

  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_new_path(cr);
  cairo_move_to(cr, xy[0], xy[1]);
  for(int j = 1; j < K; j++) cairo_line_to(cr, xy[2 * j], xy[2 * j + 1]);

  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_line_width(cr, 2.0 * r_draw + 2.6 * lw_eff);
  cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.55);
  cairo_stroke_preserve(cr);

  cairo_set_line_width(cr, 2.0 * r_draw + 1.0 * lw_eff);
  cairo_set_source_rgba(cr, cr_, cg, cb, 0.95);
  cairo_stroke_preserve(cr);

  const double inner_w = 2.0 * r_draw - 1.0 * lw_eff;
  if(inner_w > 0.0)
  {
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_set_line_width(cr, inner_w);
    cairo_stroke(cr);
  }
  else
    cairo_new_path(cr);

  if(dashed)
  {
    const double cell = fmax(4.5 * lw, 1e-3);
    cairo_rectangle_t ext = { 0.0, 0.0, 2.0 * cell, 2.0 * cell };
    cairo_surface_t *rec = cairo_recording_surface_create(CAIRO_CONTENT_ALPHA, &ext);
    cairo_t *mcr = cairo_create(rec);
    cairo_set_source_rgba(mcr, 0.0, 0.0, 0.0, 1.0);
    cairo_rectangle(mcr, 0.0, 0.0, cell, cell);
    cairo_rectangle(mcr, cell, cell, cell, cell);
    cairo_fill(mcr);
    cairo_destroy(mcr);
    cairo_pattern_t *pat = cairo_pattern_create_for_surface(rec);
    cairo_pattern_set_extend(pat, CAIRO_EXTEND_REPEAT);
    cairo_set_operator(cr, CAIRO_OPERATOR_DEST_OUT);
    cairo_set_source(cr, pat);
    cairo_paint(cr);
    cairo_pattern_destroy(pat);
    cairo_surface_destroy(rec);
  }

  cairo_pop_group_to_source(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
  cairo_paint(cr);
  cairo_restore(cr);
}

static void _ds_poly_mid(const float *xy, const int K, float *mx, float *my)
{
  if(K <= 1)
  {
    *mx = xy[0];
    *my = xy[1];
    return;
  }
  float cum[DT_DUSTSPOT_MAX];
  cum[0] = 0.0f;
  for(int j = 1; j < K; j++)
    cum[j] = cum[j - 1] + hypotf(xy[2 * j] - xy[2 * j - 2], xy[2 * j + 1] - xy[2 * j - 1]);
  const float half = 0.5f * cum[K - 1];
  int seg = 0;
  while(seg < K - 2 && cum[seg + 1] < half) seg++;
  const float seg_l = cum[seg + 1] - cum[seg];
  const float t = (seg_l > 1e-6f) ? CLAMP((half - cum[seg]) / seg_l, 0.0f, 1.0f) : 0.0f;
  *mx = xy[2 * seg] + t * (xy[2 * seg + 2] - xy[2 * seg]);
  *my = xy[2 * seg + 1] + t * (xy[2 * seg + 3] - xy[2 * seg + 1]);
}

void gui_post_expose(dt_iop_module_t *self,
                     cairo_t *cr,
                     const float width,
                     const float height,
                     const float pzx,
                     const float pzy,
                     const float zoom_scale)
{
  (void)width;
  (void)height;
  (void)pzx;
  (void)pzy;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  const dt_iop_dustspot_params_t *p = (const dt_iop_dustspot_params_t *)self->params;
  if(!g || !p || !self->dev || self->dev->gui_module != self) return;

  const double lw = DT_PIXEL_APPLY_DPI(1.5) / fmaxf(zoom_scale, 1e-4f);
  float wd = 0.0f, ht = 0.0f;
  if(!dt_dev_get_preview_size(self->dev, &wd, &ht)) return;

  if(p->num_spots > 0)
  {
    ds_scr_t *scr = (ds_scr_t *)malloc(sizeof(ds_scr_t) * (size_t)p->num_spots);
    if(scr && _ds_project(self, p, scr))
    {
      for(int i0 = 0; i0 < p->num_spots;)
      {
        const int K = _ds_group_len(p->spot, p->num_spots, i0);
        const gboolean sel = (p->spot[i0].group == g->sel_group);
        const gboolean hov = (g->hover_idx >= i0 && g->hover_idx < i0 + K);
        float xy[2 * DT_DUSTSPOT_MAX];
        for(int j = 0; j < K; j++)
        {
          xy[2 * j] = scr[i0 + j].cx;
          xy[2 * j + 1] = scr[i0 + j].cy;
        }
        if(sel)
          _ds_draw_capsule(cr, xy, K, scr[i0].R, lw * (hov ? 1.5 : 1.2), 1.0, 0.62, 0.12, FALSE);
        else
          _ds_draw_capsule(cr, xy, K, scr[i0].R, lw * (hov ? 1.5 : 1.0), 1.0, 1.0, 1.0, FALSE);
        i0 += K;
      }
      if(g->sel_group > 0)
      {
        for(int i0 = 0; i0 < p->num_spots;)
        {
          const int K = _ds_group_len(p->spot, p->num_spots, i0);
          if(p->spot[i0].group == g->sel_group)
          {
            float txy[2 * DT_DUSTSPOT_MAX], sxy[2 * DT_DUSTSPOT_MAX];
            for(int j = 0; j < K; j++)
            {
              txy[2 * j] = scr[i0 + j].cx;
              txy[2 * j + 1] = scr[i0 + j].cy;
              sxy[2 * j] = scr[i0 + j].sx;
              sxy[2 * j + 1] = scr[i0 + j].sy;
            }
            float mcx = 0.0f, mcy = 0.0f, msx = 0.0f, msy = 0.0f;
            _ds_poly_mid(txy, K, &mcx, &mcy);
            _ds_poly_mid(sxy, K, &msx, &msy);
            const float d = hypotf(mcx - msx, mcy - msy);
            if(d > scr[i0].R * 2.05f)
            {
              const float ux = (mcx - msx) / d;
              const float uy = (mcy - msy) / d;
              cairo_save(cr);
              cairo_set_source_rgba(cr, 1.0, 0.85, 0.5, 0.45);
              cairo_set_line_width(cr, lw);
              cairo_move_to(cr, msx + ux * scr[i0].R, msy + uy * scr[i0].R);
              cairo_line_to(cr, mcx - ux * scr[i0].R, mcy - uy * scr[i0].R);
              cairo_stroke(cr);
              cairo_restore(cr);
            }
            _ds_draw_capsule(cr, sxy, K, scr[i0].R, lw, 1.0, 0.85, 0.5, TRUE);
          }
          i0 += K;
        }
      }
      free(scr);
    }
    else
      free(scr);
  }

  if(g->drag == DS_DRAG_STROKE && g->n_stroke > 0)
  {
    const float iw = self->dev->preview_pipe->iwidth, ih = self->dev->preview_pipe->iheight;
    const float b_norm = _ds_brush_norm(self);
    const float dr = fmaxf(b_norm, 1e-6f);
    float *pts = dt_alloc_align_float(2 * ((size_t)g->n_stroke + 1));
    if(pts)
    {
      for(int i = 0; i < g->n_stroke; i++)
      {
        pts[2 * i] = g->stroke[i].x * iw;
        pts[2 * i + 1] = g->stroke[i].y * ih;
      }
      pts[2 * g->n_stroke] = (g->stroke[0].x + dr) * iw;
      pts[2 * g->n_stroke + 1] = g->stroke[0].y * ih;
      if(dt_dev_distort_transform_plus(self->dev, self->dev->preview_pipe, 0.0,
                                       DT_DEV_TRANSFORM_DIR_ALL, pts, (size_t)g->n_stroke + 1))
      {
        const float R = hypotf(pts[2 * g->n_stroke] - pts[0], pts[2 * g->n_stroke + 1] - pts[1])
                        * (b_norm / dr);
        _ds_draw_capsule(cr, pts, g->n_stroke, R, lw * 1.2, 1.0, 0.62, 0.12, FALSE);
      }
      dt_free_align(pts);
    }
  }
  else if(g->drag == DS_DRAG_NONE && g->cur_valid && g->hover_idx < 0
          && !self->dev->darkroom_skip_mouse_events)
  {
    const dt_dev_pixelpipe_t *pp = self->dev->preview_pipe;
    float nx = 0.0f, ny = 0.0f;
    if(_ds_ptr_to_norm(self, g->cur_px, g->cur_py, &nx, &ny))
    {
      const float b_norm = _ds_brush_norm(self);
      const float dr = fmaxf(b_norm, 1e-6f);
      float DT_ALIGNED_ARRAY rp[4] = {
        nx * pp->iwidth, ny * pp->iheight,
        (nx + dr) * pp->iwidth, ny * pp->iheight
      };
      if(dt_dev_distort_transform_plus(self->dev, self->dev->preview_pipe, 0.0,
                                       DT_DEV_TRANSFORM_DIR_ALL, rp, 2))
      {
        const float R_cur = hypotf(rp[2] - rp[0], rp[3] - rp[1]) * (b_norm / dr);
        const double circ = 2.0 * M_PI * fmax((double)R_cur, 0.35 * lw);
        const double dlen = fmin(3.0 * lw, fmax(circ / 8.0, 0.45 * lw));
        double dash[2] = { dlen, dlen };
        cairo_save(cr);
        cairo_set_dash(cr, dash, 2, 0.0);
        _ds_stroke_ring(cr, rp[0], rp[1], R_cur, lw, 1.0, 1.0, 1.0);
        cairo_restore(cr);
      }
    }
  }
}

void gui_focus(dt_iop_module_t *self, const gboolean in)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g) return;
  g->drag = DS_DRAG_NONE;
  g->n_stroke = 0;
  g->hover_idx = -1;
  g->hover_part = DS_PART_NONE;
  g->cur_valid = FALSE;
  if(!in)
  {
    g->sel_group = -1;
    if(self->dev) self->dev->darkroom_skip_mouse_events = FALSE;
  }
  dt_control_change_cursor("default");
  dt_control_queue_redraw_center();
}

void gui_reset(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g) return;
  g->sel_group = -1;
  g->hover_idx = -1;
  g->hover_part = DS_PART_NONE;
  g->drag = DS_DRAG_NONE;
}

void change_image(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g) return;
  dt_iop_gui_enter_critical_section(self);
  g->snap_prev.w = g->snap_prev.h = 0;
  g->snap_full.w = g->snap_full.h = 0;
  g->snap_prev.imgid = g->snap_full.imgid = NO_IMGID;
  dt_iop_gui_leave_critical_section(self);
  g->sel_group = -1;
  g->hover_idx = -1;
  g->drag = DS_DRAG_NONE;
}

void gui_update(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  const dt_iop_dustspot_params_t *p = (const dt_iop_dustspot_params_t *)self->params;
  if(!g || !p) return;
  if(g->sel_group > 0 && !_ds_group_exists(p, g->sel_group)) g->sel_group = -1;
  ++darktable.gui->reset;
  dt_bauhaus_slider_set(g->brush, g->brush_px);
  --darktable.gui->reset;
  _ds_update_label(self);
}

static void _ds_brush_changed(GtkWidget *w, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(!g) return;
  g->brush_px = CLAMP(dt_bauhaus_slider_get(w), DS_BRUSH_MIN_PX, DS_BRUSH_MAX_PX);
  dt_conf_set_float(DS_BRUSH_CONF_KEY, g->brush_px);
  dt_control_queue_redraw_center();
}

static void _ds_clear_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  (void)w;
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  dt_iop_dustspot_params_t *p = (dt_iop_dustspot_params_t *)self->params;
  if(!g || p->num_spots == 0) return;
  p->num_spots = 0;
  g->sel_group = -1;
  g->hover_idx = -1;
  _ds_commit(self);
  dt_toast_log(_("removed all dust spots"));
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = IOP_GUI_ALLOC(dustspot);
  g->sel_group = -1;
  g->hover_idx = -1;
  g->hover_part = DS_PART_NONE;
  g->drag = DS_DRAG_NONE;
  g->snap_prev.imgid = g->snap_full.imgid = NO_IMGID;
  g->brush_px = dt_conf_key_exists(DS_BRUSH_CONF_KEY)
                    ? dt_conf_get_float(DS_BRUSH_CONF_KEY)
                    : DS_BRUSH_DEF_PX;
  g->brush_px = CLAMP(g->brush_px, DS_BRUSH_MIN_PX, DS_BRUSH_MAX_PX);

  self->widget = dt_gui_vbox();
  gtk_widget_set_tooltip_text(
      self->widget,
      _("click a dust speck to heal it, drag to paint a healing strip\n"
        "hold Space + drag to pan the image, Shift+scroll or [ ] to resize\n"
        "drag a spot or strip to move it, drag its edge to resize it,\n"
        "drag the dashed source outline to choose another source\n"
        "right-click or Backspace/Delete removes the selected spot"));

  g->count_lbl = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(g->count_lbl), 0.0f);
  gtk_widget_set_margin_bottom(g->count_lbl, DT_PIXEL_APPLY_DPI(4));
  dt_gui_box_add(self->widget, g->count_lbl);

  g->mode = dt_bauhaus_combobox_from_params(self, "mode");
  gtk_widget_set_tooltip_text(
      g->mode,
      _("heal: copy texture and match the surrounding color and brightness\n"
        "clone: copy the source pixels unchanged"));

  g->brush = dt_bauhaus_slider_new_with_range(self, DS_BRUSH_MIN_PX, DS_BRUSH_MAX_PX, 1.0f, g->brush_px, 0);
  dt_bauhaus_widget_set_label(g->brush, NULL, N_("brush size"));
  dt_bauhaus_slider_set_format(g->brush, _(" px"));
  dt_bauhaus_slider_set_soft_range(g->brush, 2.0f, 80.0f);
  g_signal_connect(G_OBJECT(g->brush), "value-changed", G_CALLBACK(_ds_brush_changed), self);
  dt_gui_box_add(self->widget, g->brush);

  g->feather = dt_bauhaus_slider_from_params(self, "feather");
  dt_bauhaus_slider_set_factor(g->feather, 100.0f);
  dt_bauhaus_slider_set_format(g->feather, "%");
  dt_bauhaus_slider_set_digits(g->feather, 0);
  gtk_widget_set_tooltip_text(g->feather, _("softness of the spot edge"));

  g->opacity = dt_bauhaus_slider_from_params(self, "opacity");
  dt_bauhaus_slider_set_factor(g->opacity, 100.0f);
  dt_bauhaus_slider_set_format(g->opacity, "%");
  dt_bauhaus_slider_set_digits(g->opacity, 0);

  g->clear_btn = dt_iop_button_new(self, N_("clear all"), G_CALLBACK(_ds_clear_clicked), FALSE, 0, 0,
                                   NULL, 0, self->widget);
  gtk_widget_set_can_focus(g->clear_btn, FALSE);

  if(self->dev) self->dev->cropping_ext.dustspot_key_pressed = _ds_key_pressed;
  _ds_update_label(self);
}

void gui_cleanup(dt_iop_module_t *self)
{
  dt_iop_dustspot_gui_data_t *g = (dt_iop_dustspot_gui_data_t *)self->gui_data;
  if(self->dev)
  {
    self->dev->darkroom_skip_mouse_events = FALSE;
    if(self->dev->cropping_ext.dustspot_key_pressed == _ds_key_pressed)
      self->dev->cropping_ext.dustspot_key_pressed = NULL;
  }
  if(!g) return;
  dt_free_align(g->snap_prev.buf);
  dt_free_align(g->snap_full.buf);
  g->snap_prev.buf = g->snap_full.buf = NULL;
  g->snap_prev.cap = g->snap_full.cap = 0;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on

/*
    This file is part of darktable,
    Copyright (C) 2021-2026 darktable developers.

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

#include "bauhaus/bauhaus.h"
#include "common/collection.h"
#include "common/debug.h"
#include "common/dtdata.h"
#include "common/grouping.h"
#include "common/history.h"
#include "common/image_cache.h"
#include "common/imagebuf.h"
#include "common/interpolation.h"
#include "common/math.h"
#include "common/metadata.h"
#include "common/mipmap_cache.h"
#include "common/opencl.h"
#include "common/selection.h"
#include "common/undo.h"
#ifdef HAVE_DT_GPU
#include "common/gpu/gpu_ops.h"
#endif
#include "control/conf.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "dtgtk/expander.h"
#include "gui/accelerators.h"
#include "gui/color_picker_proxy.h"
#include "gui/gtk.h"
#include "gui/guides.h"
#include "gui/presets.h"
#include "iop/iop_api.h"
#include "views/view.h"

#include <gdk/gdkkeysyms.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

DT_MODULE_INTROSPECTION(3, dt_iop_crop_params_t)

#define MIN_CROP_SIZE 0.01f /* minimum crop width/height as fraction of image size */
#define DT_SPLIT_MAX_FRAMES 24

typedef struct dt_crop_split_box_t
{
  float x;
  float y;
  float w;
  float h;
  int rot_deg; /* extra per-frame rotation: 0, 90 (CW), 180, 270 (CCW) */
  dt_imgid_t source_imgid; /* existing virtual copy id when loaded from sequence, else NO_IMGID */
  gboolean dirty;          /* TRUE when created or modified in this split session */
} dt_crop_split_box_t;

/** flip guides H/V */
typedef enum dt_iop_crop_flip_t
{
  FLAG_FLIP_HORIZONTAL = 1 << 0,
  FLAG_FLIP_VERTICAL = 1 << 1
} dt_iop_crop_flip_t;

typedef struct dt_iop_crop_aspect_t
{
  char *name;
  int d, n;
} dt_iop_crop_aspect_t;

typedef struct dt_iop_crop_params_t
{
  float cx;    // $MIN: 0.0 $MAX: 1.0 $DESCRIPTION: "left"
  float cy;    // $MIN: 0.0 $MAX: 1.0 $DESCRIPTION: "top"
  float cw;    // $MIN: 0.0 $MAX: 1.0 $DESCRIPTION: "right"
  float ch;    // $MIN: 0.0 $MAX: 1.0 $DESCRIPTION: "bottom"
  int ratio_n; // $DEFAULT: -1
  int ratio_d; // $DEFAULT: -1
} dt_iop_crop_params_t;

typedef enum _grab_region_t
{
  GRAB_CENTER = 0,                                            // 0
  GRAB_LEFT = 1 << 0,                                         // 1
  GRAB_TOP = 1 << 1,                                          // 2
  GRAB_RIGHT = 1 << 2,                                        // 4
  GRAB_BOTTOM = 1 << 3,                                       // 8
  GRAB_TOP_LEFT = GRAB_TOP | GRAB_LEFT,                       // 3
  GRAB_TOP_RIGHT = GRAB_TOP | GRAB_RIGHT,                     // 6
  GRAB_BOTTOM_RIGHT = GRAB_BOTTOM | GRAB_RIGHT,               // 12
  GRAB_BOTTOM_LEFT = GRAB_BOTTOM | GRAB_LEFT,                 // 9
  GRAB_HORIZONTAL = GRAB_LEFT | GRAB_RIGHT,                   // 5
  GRAB_VERTICAL = GRAB_TOP | GRAB_BOTTOM,                     // 10
  GRAB_ALL = GRAB_LEFT | GRAB_TOP | GRAB_RIGHT | GRAB_BOTTOM, // 15
  GRAB_NONE = 1 << 4                                          // 16
} _grab_region_t;

typedef struct dt_iop_crop_gui_data_t
{
  GtkWidget *cx, *cy, *cw, *ch;
  GList *aspect_list;
  GtkWidget *aspect_presets;

  float button_down_zoom_x, button_down_zoom_y;

  /* current clip box */
  float clip_x, clip_y, clip_w, clip_h, handle_x, handle_y;
  /* last box before change */
  float prev_clip_x, prev_clip_y, prev_clip_w, prev_clip_h;
  /* maximum clip box */
  float clip_max_x, clip_max_y, clip_max_w, clip_max_h;
  dt_hash_t clip_max_pipe_hash;

  _grab_region_t cropping;
  gboolean shift_hold;
  gboolean ctrl_hold;
  gboolean preview_ready;
  double focus_time;
  dt_gui_collapsible_section_t cs;

  /* Unified Lightroom-style Crop + Rotate + Perspective + Strip-Splitter UI */
  GtkNotebook *notebook;
  GtkWidget *rot_slider;
  GtkWidget *straighten_btn;
  GtkWidget *persp_v_slider;
  GtkWidget *persp_h_slider;
  GtkWidget *auto_crop_chk;
  gboolean ashift_syncing;

  gboolean straighten_tool_active;
  gboolean straighten_dragging;
  gboolean right_btn_down;
  gboolean right_btn_dragged;
  float straighten_x0, straighten_y0, straighten_x1, straighten_y1;

  /* Linear full-strip preview snapshot captured in process() for auto-detect & per-frame auto-grade */
  float *preview_buf;
  size_t preview_cap;
  int preview_w;
  int preview_h;
  dt_imgid_t preview_imgid;
  gboolean preview_inverted_upstream;

  /* Film-strip multi-frame splitter state */
  gboolean split_mode;
  gboolean split_suppress_commit;
  gboolean split_pending_create;
  gboolean split_pending_autodetect;
  int split_hover_idx;
  _grab_region_t split_hover_grab;
  dt_crop_split_box_t split_boxes[DT_SPLIT_MAX_FRAMES];
  int split_count;
  int split_sel;
  _grab_region_t split_grab;
  gboolean split_creating;
  float split_create_x0, split_create_y0;
  float split_prev_x, split_prev_y, split_prev_w, split_prev_h;
  float split_handle_x, split_handle_y;
  float split_step_x, split_step_y;
  float split_pitch;
  float split_cross_delta;
  gboolean has_learned_step;
  gboolean split_link_size;
  gboolean split_auto_dmax;
  gboolean split_auto_wb_high;
  gboolean split_auto_offset;
  int split_aspect_idx;
  gboolean split_aspect_portrait;
  gboolean split_rot_syncing;
  gboolean split_aspect_syncing;
  dt_imgid_t split_detected_imgid;
  gboolean split_format_user_set;
  gboolean split_loaded_from_sequence;
  gboolean split_seq_modified;
  gboolean split_applying;

  GtkWidget *split_aspect;
  GtkWidget *split_rot_combo;
  GtkWidget *split_link_chk;
  GtkWidget *split_auto_dmax_chk;
  GtkWidget *split_auto_wb_high_chk;
  GtkWidget *split_auto_offset_chk;
  GtkWidget *split_exec_btn;
} dt_iop_crop_gui_data_t;

typedef struct dt_iop_crop_data_t
{
  float aspect;         // forced aspect ratio
  float cx, cy, cw, ch; // crop window
  int ratio_n;
  int ratio_d;
} dt_iop_crop_data_t;

const char *name()
{
  return _("crop & rotate");
}

const char *aliases()
{
  return _("reframe|distortion|rotate|orientation|flip|mirror|perspective|keystone|straighten|split|strip|film");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("change the framing"),
                                _("corrective or creative"),
                                _("linear, RGB, scene-referred"),
                                _("geometric, RGB"),
                                _("linear, RGB, scene-referred"));
}

int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}

int flags()
{
  return IOP_FLAGS_ALLOW_TILING | IOP_FLAGS_TILING_FULL_ROI
    | IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_ALLOW_FAST_PIPE
    | IOP_FLAGS_GUIDES_SPECIAL_DRAW | IOP_FLAGS_GUIDES_WIDGET | IOP_FLAGS_CROP_EXPOSER;
}

int operation_tags()
{
  return IOP_TAG_DISTORT | IOP_TAG_CROPPING;
}

int operation_tags_filter()
{
  // switch off watermark, it gets confused.
  return IOP_TAG_DECORATION;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  typedef struct dt_iop_crop_params_v1_t
  {
    float cx;
    float cy;
    float cw;
    float ch;
    int ratio_n;
    int ratio_d;
  } dt_iop_crop_params_v1_t;

  typedef struct dt_iop_crop_params_v2_t
  {
    float cx;
    float cy;
    float cw;
    float ch;
    int ratio_n;
    int ratio_d;
    gboolean aligned;
  } dt_iop_crop_params_v2_t;

  typedef struct dt_iop_crop_params_v3_t
  {
    float cx;
    float cy;
    float cw;
    float ch;
    int ratio_n;
    int ratio_d;
  } dt_iop_crop_params_v3_t;

  if(old_version == 1)
  {
    const dt_iop_crop_params_v1_t *o = (dt_iop_crop_params_v1_t *)old_params;
    dt_iop_crop_params_v2_t *n = malloc(sizeof(dt_iop_crop_params_v2_t));
    memcpy(n, o, sizeof(dt_iop_crop_params_v1_t));
    n->aligned = FALSE;

    *new_params = n;
    *new_params_size = sizeof(dt_iop_crop_params_v2_t);
    *new_version = 2;
    return 0;
  }
  else if(old_version == 2)
  {
    // recover from wrong params, see #19919
    const dt_iop_crop_params_v2_t *o = (dt_iop_crop_params_v2_t *)old_params;
    dt_iop_crop_params_t *n = malloc(sizeof(dt_iop_crop_params_v3_t));
    memcpy(n, o, sizeof(dt_iop_crop_params_v3_t));

    // Let's check for bad square crops because of bad edits with original image ratio
    if(self && self->dev && abs(n->ratio_d) == 1 && n->ratio_n == 0)
    {
      const float pwd = MAX(1.0f, self->dev->image_storage.p_width);
      const float pht = MAX(1.0f, self->dev->image_storage.p_height);
      const gboolean safe = pwd > 4.0f && pht > 4.0f;
      const float ratio = safe ? pwd / pht : 1.0f;

      const float landscape = (self->dev->image_storage.orientation & ORIENTATION_SWAP_XY) == 0;
      const float wd = landscape ? pwd : pht;
      const float ht = landscape ? pht : pwd;

      const float px = n->cx * wd;
      const float py = n->cy * ht;
      const float dx = (n->cw - n->cx) * wd;
      const float dy = (n->ch - n->cy) * ht;
      float new_dx = dx;
      float new_dy = dy;

      const gboolean correct = feqf(ratio, dx / dy, 0.01f) || feqf(ratio, dy / dx, 0.01f);
      const gboolean quadratic = feqf(dx, dy, 1.0f);
      const gboolean flipped = n->ratio_d < 0;
      if(!correct && safe)
      {
        if(landscape)
        {
          if(flipped)
          {
            new_dx = dy / ratio;
            n->cw = (new_dx + px) / wd;
          }
          else
          {
            new_dy = dx / ratio;
            n->ch = (new_dy + py) / ht;
          }
        }
        else
        { // portrait
          if(flipped)
          {
            new_dx = dy * ratio;
            n->cw = (new_dx +px) / wd;
          }
          else
          {
            new_dx = dy / ratio;
            n->cw = (new_dx + px) / wd;
          }
        }
        dt_print(DT_DEBUG_ALWAYS,
                 "WARNING: BAD CROP in [crop legacacy_params 2->3] ID=%d %s%s %s%s topleft=%d/%d %dx%d --> %dx%d (ratio=%.3f image %dx%d)",
                 self->dev->image_storage.id,
                 quadratic ? "quadratic " : "",
                 landscape ? "landscape" : "portrait",
                 flipped ? "flipped" : "unflipped",
                 o->aligned ? " aligned-mode" : "",
                 (int)px, (int)py, (int)dx, (int)dy, (int)new_dx, (int)new_dy,
                 ratio, (int)wd, (int)ht);
      }
      else
        dt_print(DT_DEBUG_PARAMS,
                 "[crop legacacy_params 2->3] 'original image' ratio was ok");
    }
    else
      dt_print(DT_DEBUG_PARAMS,
               "[crop legacy_params 2->3] unchanged ratio_d=%d ratio_n=%d",
               n->ratio_d, n->ratio_n);

    *new_params = n;
    *new_params_size = sizeof(dt_iop_crop_params_t);
    *new_version = 3;
    return 0;
  }

  return 1;
}

static gboolean _reduce_aligners(int *ialign_w, int *ialign_h)
{
  int align_w = MAX(1, abs(*ialign_w));
  int align_h = MAX(1, abs(*ialign_h));
  for(int i = 7; i > 1; i--)
  {
    while(align_w % i == 0 && align_h % i == 0)
    {
      align_w /= i;
      align_h /= i;
    }
  }
  *ialign_w = align_w;
  *ialign_h = align_h;
  return align_w <= 16
      && align_h <= 16
      && (align_w > 1 || align_h > 1);
}

static void _commit_box(dt_iop_module_t *self,
                        const gboolean enforce_history)
{
  if(DT_IN_GUI_UPDATE())
    return;
  if(self->dev->preview_pipe->status != DT_DEV_PIXELPIPE_VALID)
    return;

  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;

  dt_iop_gui_enter_critical_section(self);
  g->cropping = GRAB_CENTER;
  const dt_boundingbox_t old = { p->cx, p->cy, p->cw, p->ch };
  const float eps = 1e-6f; // threshold to avoid rounding errors
  if(!self->enabled)
  {
    // first time crop, if any data is stored in p, it's obsolete:
    p->cx = p->cy = 0.0f;
    p->cw = p->ch = 1.0f;
  }

  // we want value in iop space
  dt_dev_pixelpipe_t *fpipe = self->dev->full.pipe;
  const float wd = fpipe->processed_width;
  const float ht = fpipe->processed_height;
  dt_boundingbox_t points = { g->clip_x * wd,
                              g->clip_y * ht,
                             (g->clip_x + g->clip_w) * wd,
                             (g->clip_y + g->clip_h) * ht };
  dt_iop_gui_leave_critical_section(self);

  if(dt_dev_distort_backtransform_plus(self->dev, fpipe, self->iop_order,
                                       DT_DEV_TRANSFORM_DIR_FORW_EXCL, points, 2))
  {
    dt_dev_pixelpipe_iop_t *piece = dt_dev_distort_get_iop_pipe(self->dev, fpipe, self);
    if(piece)
    {
      if(piece->buf_out.width < 1 || piece->buf_out.height < 1)
        return;

      // Do we need to align on a given ratio?
      // excludes original image (portrait and landscape) and free
      if(p->ratio_d != 0 && p->ratio_n != 0)
      {
        const gboolean landscape = piece->buf_out.width >= piece->buf_out.height;
        const gboolean flipped = p->ratio_d < 0 ;
        const float rd = MAX(1, abs(p->ratio_d));
        const float rn = MAX(1, p->ratio_n);
        const float aspect = flipped  ? rn / rd : rd / rn;
        float width = points[2] - points[0];
        float height = points[3] - points[1];
        if(width > height)  height = landscape ? width / aspect : width * aspect;
        else                width  = landscape ? height * aspect : height / aspect;

        int align_w = flipped == landscape ? p->ratio_n : p->ratio_d;
        int align_h = flipped == landscape ? p->ratio_d : p->ratio_n;
        const gboolean exact = _reduce_aligners(&align_w, &align_h);
        const int dw = exact ? (int)width  % align_w : 0;
        const int dh = exact ? (int)height % align_h : 0;
        points[0] += (float)dw / 2.0f;
        points[1] += (float)dh / 2.0f;
        points[2] = points[0] + width - dw;
        points[3] = points[1] + height - dh;

        dt_print(DT_DEBUG_PIPE, "[commit crop] %s %s aspect=%.2f rn=%d rd=%+d aw=%d ah=%d dw=%d dh=%d size: %.3f x %.3f --> %.3f x %.3f",
            landscape ? "landscape" : "portrait",
            exact ? "exact" : "as is",
            aspect, p->ratio_n, p->ratio_d, align_w, align_h, dw, dh, width, height, points[2] - points[0], points[3] - points[1]);
      }

      // use possibly aspect corrected data and verify that the crop area stays in the image area
      p->cx = CLAMPF(points[0] / (float)piece->buf_out.width,   0.0f, 1.0f - MIN_CROP_SIZE);
      p->cy = CLAMPF(points[1] / (float)piece->buf_out.height,  0.0f, 1.0f - MIN_CROP_SIZE);
      p->cw = CLAMPF(points[2] / (float)piece->buf_out.width,   MIN_CROP_SIZE, 1.0f);
      p->ch = CLAMPF(points[3] / (float)piece->buf_out.height,  MIN_CROP_SIZE, 1.0f);

      if(enforce_history
         || !feqf(p->cx, old[0], eps)
         || !feqf(p->cy, old[1], eps)
         || !feqf(p->cw, old[2], eps)
         || !feqf(p->ch, old[3], eps))
        dt_dev_add_history_item(darktable.develop, self, TRUE);
    }
  }
}

static gboolean _set_max_clip(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;

  if(g->clip_max_pipe_hash == self->dev->preview_pipe->backbuf_hash) return TRUE;
  if(self->dev->preview_pipe->status != DT_DEV_PIXELPIPE_VALID) return TRUE;

  // we want to know the size of the actual buffer
  dt_dev_pixelpipe_t *fpipe = self->dev->full.pipe;
  const dt_dev_pixelpipe_iop_t *piece = dt_dev_distort_get_iop_pipe(self->dev, fpipe, self);
  if(!piece) return FALSE;

  const float wp = piece->buf_out.width;
  const float hp = piece->buf_out.height;
  float points[8] = { 0.0f, 0.0f, wp, hp, p->cx * wp, p->cy * hp, p->cw * wp, p->ch * hp };
  if(!dt_dev_distort_transform_plus(self->dev, fpipe, self->iop_order,
                                    DT_DEV_TRANSFORM_DIR_FORW_EXCL, points, 4))
    return FALSE;

  const float wd = fpipe->processed_width;
  const float ht = fpipe->processed_height;
  g->clip_max_x = MAX(points[0] / wd, 0.0f);
  g->clip_max_y = MAX(points[1] / ht, 0.0f);
  g->clip_max_w = MIN((points[2] - points[0]) / wd, 1.0f);
  g->clip_max_h = MIN((points[3] - points[1]) / ht, 1.0f);

  // if clipping values are not null, this is undistorted values...
  g->clip_x = MAX(points[4] / wd, g->clip_max_x);
  g->clip_y = MAX(points[5] / ht, g->clip_max_y);
  g->clip_w = MIN((points[6] - points[4]) / wd, g->clip_max_w);
  g->clip_h = MIN((points[7] - points[5]) / ht, g->clip_max_h);

  g->clip_max_pipe_hash = self->dev->preview_pipe->backbuf_hash;
  return TRUE;
}

// Compute the crop offset (left, top) that the pipeline actually uses for this piece.
// Use factor=1 (buf_in dimensions without scaling) so the resulting integer crop_left/crop_top
// exactly matches the roi_out.x/y produced by modify_roi_out during normal pipeline processing.
// This ensures the mask overlay aligns pixel-accurately with the actual image buffer.
// (A factor=100 scaling was previously used here to reduce float truncation error, but it
// produced non-integer offsets like 446.69 while the pipeline crops at integer pixel 446,
// causing a ~0.7 pixel misalignment visible as ~11 screen pixels at 1600% zoom.)
static void _get_crop_offset(dt_iop_module_t *self,
                              dt_dev_pixelpipe_iop_t *piece,
                              float *crop_left,
                              float *crop_top)
{
  dt_iop_roi_t roi_in = piece->buf_in, roi_out;
  self->modify_roi_out(self, piece, &roi_out, &roi_in);

  *crop_left = roi_out.x;
  *crop_top  = roi_out.y;
}

gboolean distort_transform(dt_iop_module_t *self,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *const restrict points,
                           size_t points_count)
{
  float crop_left, crop_top;
  _get_crop_offset(self, piece, &crop_left, &crop_top);

  if(crop_top <= 0.0f && crop_left <= 0.0f) return TRUE;

  float *const pts = DT_IS_ALIGNED(points);

  DT_OMP_FOR(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    pts[i] -= crop_left;
    pts[i + 1] -= crop_top;
  }

  return TRUE;
}

gboolean distort_backtransform(dt_iop_module_t *self,
                               dt_dev_pixelpipe_iop_t *piece,
                               float *const restrict points,
                               size_t points_count)
{
  float crop_left, crop_top;
  _get_crop_offset(self, piece, &crop_left, &crop_top);

  if(crop_top <= 0.0f && crop_left <= 0.0f) return TRUE;

  float *const pts = DT_IS_ALIGNED(points);

  DT_OMP_FOR(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    pts[i] += crop_left;
    pts[i + 1] += crop_top;
  }

  return TRUE;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  dt_iop_copy_image_roi(out, in, 1, roi_in, roi_out);
}

void modify_roi_out(dt_iop_module_t *self,
                    dt_dev_pixelpipe_iop_t *piece,
                    dt_iop_roi_t *roi_out,
                    const dt_iop_roi_t *roi_in)
{
  *roi_out = *roi_in;
  dt_iop_crop_data_t *d = piece->data;

  const float px = (float)roi_in->width * d->cx;
  const float py = (float)roi_in->height * d->cy;
  float odx = (float)roi_in->width * (d->cw - d->cx);
  float ody = (float)roi_in->height * (d->ch - d->cy);
  // write and ensure sane data
  roi_out->x = MAX(0, (int)px);
  roi_out->y = MAX(0, (int)py);
  roi_out->width = MAX(4, (int)odx);
  roi_out->height = MAX(4, (int)ody);

  const gboolean exporting = dt_pipe_is_export(piece->pipe) || dt_pipe_is_thumb(piece->pipe);
  const gboolean aligned = d->ratio_d != 0 && d->ratio_n != 0;
  if(!exporting || !aligned)
    return;

  odx = floorf(odx);
  ody = floorf(ody);
  // For exporting pipelines we do some extra work to ensure exact dimensions
  // if the aspect has been toggled it's presented here as negative
  const float aspect = d->aspect < 0.0f ? fabsf(1.0f / d->aspect) : d->aspect;
  const gboolean keep_aspect = aspect > 1e-5;
  const gboolean landscape = roi_in->width >= roi_in->height;

  float width = odx;
  float height = ody;
  // so lets possibly enforce the ratio using the larger side as reference
  if(keep_aspect)
  {
    if(odx > ody) height = floorf(landscape ? odx / aspect : odx * aspect);
    else          width  = floorf(landscape ? ody * aspect : ody / aspect);
  }

  int align_w = roi_out->width >= roi_out->height ? d->ratio_d : d->ratio_n;
  int align_h = roi_out->width >= roi_out->height ? d->ratio_n : d->ratio_d;
  const gboolean exact = _reduce_aligners(&align_w, &align_h);
  const int dw = exact ? (roi_out->width  % align_w) : 0;
  const int dh = exact ? (roi_out->height % align_h) : 0;
  roi_out->x += dw / 2;
  roi_out->y += dh / 2;
  roi_out->width = MAX(4, roi_out->width - dw);
  roi_out->height = MAX(4, roi_out->height - dh);
  dt_print_pipe(DT_DEBUG_PIPE | DT_DEBUG_VERBOSE,
    "crop aspects", piece->pipe, self, DT_DEVICE_NONE, roi_in, NULL,
    " %s%s%sAspect=%.3f. odx: %.1f ody: %.1f --> width: %.1f height: %.1f aligners=%d %d corr=%d %d",
    d->aspect < 0.0f ? "toggled " : "",
    keep_aspect ? "fixed " : "",
    landscape ? "landscape " : "portrait ",
    aspect, odx, ody, width, height,
    align_w, align_h, dw, dh);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  dt_iop_crop_data_t *d = piece->data;
  *roi_in = *roi_out;

  const float iw = piece->buf_in.width * roi_out->scale;
  const float ih = piece->buf_in.height * roi_out->scale;

  roi_in->x += iw * d->cx;
  roi_in->y += ih * d->cy;

  roi_in->x = CLAMP(roi_in->x, 0, (int)floorf(iw));
  roi_in->y = CLAMP(roi_in->y, 0, (int)floorf(ih));
}

static void _capture_preview_snapshot(dt_iop_module_t *self,
                                      dt_dev_pixelpipe_iop_t *piece,
                                      const float *const src,
                                      const dt_iop_roi_t *const roi_in)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !self->dev || !self->dev->gui_attached || !dt_pipe_is_preview(piece->pipe)
     || !src || !roi_in || roi_in->width <= 0 || roi_in->height <= 0)
    return;

  /* Reject sub-frame cropped ROIs: only capture uncropped full-strip snapshots */
  const dt_iop_crop_data_t *d = (const dt_iop_crop_data_t *)piece->data;
  if(!d || d->cx > 1e-4f || d->cy > 1e-4f || d->cw < 0.9999f || d->ch < 0.9999f
     || roi_in->x != 0 || roi_in->y != 0)
    return;

  const int w = roi_in->width;
  const int h = roi_in->height;
  const size_t nfloats = (size_t)w * h * 4;
  gboolean inverted_upstream = FALSE;
  if(piece->pipe && piece->pipe->nodes)
  {
    for(const GList *n = piece->pipe->nodes; n; n = g_list_next(n))
    {
      const dt_dev_pixelpipe_iop_t *np = (const dt_dev_pixelpipe_iop_t *)n->data;
      if(np == piece) break;
      if(np && np->enabled && np->module
         && (dt_iop_module_is(np->module, "negadoctor")
             || dt_iop_module_is(np->module, "invert")))
      {
        inverted_upstream = TRUE;
        break;
      }
    }
  }
  dt_iop_gui_enter_critical_section(self);
  if(g->preview_cap < nfloats)
  {
    float *nb = (float *)dt_alloc_align_float(nfloats);
    if(nb)
    {
      dt_free_align(g->preview_buf);
      g->preview_buf = nb;
      g->preview_cap = nfloats;
    }
  }
  if(g->preview_buf && g->preview_cap >= nfloats)
  {
    memcpy(g->preview_buf, src, nfloats * sizeof(float));
    g->preview_w = w;
    g->preview_h = h;
    g->preview_imgid = piece->pipe->image.id;
    g->preview_inverted_upstream = inverted_upstream;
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
  _capture_preview_snapshot(self, piece, (const float *)ivoid, roi_in);
  dt_iop_copy_image_roi(ovoid, ivoid, 4, roi_in, roi_out);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  if(self->gui_data && self->dev && self->dev->gui_attached && dt_pipe_is_preview(piece->pipe)
     && roi_in->width > 0 && roi_in->height > 0)
  {
    const size_t nfloats = (size_t)roi_in->width * roi_in->height * 4;
    float *tmp = (float *)dt_alloc_align_float(nfloats);
    if(tmp)
    {
      if(dt_opencl_copy_image_to_host(piece->pipe->devid, tmp, dev_in,
                                      roi_in->width, roi_in->height, sizeof(float) * 4) == CL_SUCCESS)
        _capture_preview_snapshot(self, piece, tmp, roi_in);
      dt_free_align(tmp);
    }
  }
  const size_t region[2] = { roi_out->width, roi_out->height };
  return dt_opencl_enqueue_copy_image(piece->pipe->devid, dev_in, dev_out, CLIMG_ORIGIN, CLIMG_ORIGIN, region);
}
#endif

#ifdef HAVE_DT_GPU
int process_gpu(dt_iop_module_t *self,
                dt_dev_pixelpipe_iop_t *piece,
                const void *const ivoid,
                void *const ovoid,
                const dt_iop_roi_t *const roi_in,
                const dt_iop_roi_t *const roi_out)
{
  _capture_preview_snapshot(self, piece, (const float *)ivoid, roi_in);
  /* Pure host-to-host ROI copy is faster directly via memcpy than a PCIe round-trip when
     not already GPU-resident; keep crop instant and zero-VRAM on 300MP images. */
  dt_iop_copy_image_roi(ovoid, ivoid, 4, roi_in, roi_out);
  return DT_GPU_OK;
}
#endif

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  dt_iop_crop_params_t *p = (dt_iop_crop_params_t *)p1;
  dt_iop_crop_data_t *d = piece->data;

  if(dt_iop_has_focus(self) && dt_pipe_is_basic(pipe))
  {
    d->cx = 0.0f;
    d->cy = 0.0f;
    d->cw = 1.0f;
    d->ch = 1.0f;
    d->aspect = 0.0f;
  }
  else
  {
    d->cx = CLAMPF(p->cx, 0.0f, 1.f - MIN_CROP_SIZE);
    d->cy = CLAMPF(p->cy, 0.0f, 1.f - MIN_CROP_SIZE);
    d->cw = CLAMPF(p->cw, MIN_CROP_SIZE, 1.0f);
    d->ch = CLAMPF(p->ch, MIN_CROP_SIZE, 1.0f);

    const int rd = p->ratio_d;
    const int rn = p->ratio_n;

    d->aspect = 0.0f;           // freehand
    if(rn == 0 && abs(rd) == 1) // original image ratio
    {
      const float pratio = dt_image_get_sensor_ratio(&self->dev->image_storage);
      d->aspect = rd > 0 ? pratio : -pratio;
    }
    else if(rn == 0) { }
    else                        // defined ratio
      d->aspect = (float)rd / (float)rn;
  }
  d->ratio_n = p->ratio_n;
  d->ratio_d = p->ratio_d;
  dt_print(DT_DEBUG_PARAMS, "[crop] commit ratio_d=%d ratio_n=%d", d->ratio_d, d->ratio_n);
}

static void _split_analyze_strip(dt_iop_module_t *self,
                                 const gboolean apply_boxes,
                                 const gboolean auto_select_format);

static void _event_preview_updated_callback(gpointer instance, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  if(!g)
    return; // seems that sometimes, g can be undefined for some reason...
  g->preview_ready = TRUE;
  DT_CONTROL_SIGNAL_DISCONNECT(_event_preview_updated_callback, self);

  // force max size to be recomputed
  g->clip_max_pipe_hash = DT_INVALID_HASH;

  if(g->split_mode && g->split_pending_autodetect)
  {
    g->split_pending_autodetect = FALSE;
    _split_analyze_strip(self, TRUE, !g->split_format_user_set);
  }
  else if(g->split_mode && !g->split_format_user_set && self->dev
          && g->split_detected_imgid != self->dev->image_storage.id)
  {
    _split_analyze_strip(self, FALSE, TRUE);
  }
}

static void _split_apply_boxes(dt_iop_module_t *self, const gboolean exit_ui);
static int _cmp_split_box_horiz(const void *a, const void *b);
static int _cmp_split_box_vert(const void *a, const void *b);

void gui_focus(dt_iop_module_t *self, gboolean in)
{
  darktable.develop->history_postpone_invalidate =
    in && dt_dev_modulegroups_test_activated(darktable.develop);

  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;
  const gboolean was_split_mode = g ? g->split_mode : FALSE;
  if(self->enabled)
  {
    // once the pipe is recomputed, we want to update final sizes
    DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_PREVIEW_PIPE_FINISHED, _event_preview_updated_callback);

    dt_iop_gui_enter_critical_section(self);
    if(in)
    {
      // got focus, grab stuff to gui:
      // need to get gui stuff for the first time for this image,
      g->clip_x = CLAMPF(p->cx, 0.0f, 1.f - MIN_CROP_SIZE);
      g->clip_y = CLAMPF(p->cy, 0.0f, 1.f - MIN_CROP_SIZE);
      g->clip_w = CLAMPF(p->cw - p->cx, MIN_CROP_SIZE, 1.0f - g->clip_x);
      g->clip_h = CLAMPF(p->ch - p->cy, MIN_CROP_SIZE, 1.0f - g->clip_y);
      g->preview_ready = FALSE;
      g->focus_time = dt_get_wtime();   // reset the alpha blending timer whenever we focus_in
    }
    else if(!was_split_mode && !g->split_suppress_commit && g->preview_ready)
    {
      // hack : commit_box use distort_transform routines with gui values to get params
      // but this values are accurate only if crop is the gui_module...
      // so we temporary put back gui_module to crop and revert once finished
      _commit_box(self, FALSE);
      g->clip_max_pipe_hash = DT_INVALID_HASH;
    }
    dt_iop_gui_leave_critical_section(self);
  }
  else if(in)
  {
    dt_iop_gui_enter_critical_section(self);
    g->preview_ready = TRUE;
    g->focus_time = dt_get_wtime();
    dt_iop_gui_leave_critical_section(self);
  }

  if(!in && g && was_split_mode && !g->split_applying)
  {
    if(g->split_loaded_from_sequence && g->split_seq_modified && g->split_count >= 1)
    {
      _split_apply_boxes(self, FALSE);
      return;
    }
    const gboolean prev_sup = g->split_suppress_commit;
    g->split_suppress_commit = TRUE;
    g->split_mode = FALSE;
    g->split_count = 0;
    g->split_sel = -1;
    g->split_loaded_from_sequence = FALSE;
    g->split_seq_modified = FALSE;
    g->split_pending_create = FALSE;
    g->split_creating = FALSE;
    g->split_grab = GRAB_NONE;
    g->split_hover_idx = -1;
    g->split_hover_grab = GRAB_NONE;
    if(g->notebook && gtk_notebook_get_current_page(g->notebook) != 0)
      gtk_notebook_set_current_page(g->notebook, 0);
    g->split_suppress_commit = prev_sup;
  }
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = malloc(sizeof(dt_iop_crop_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

static float _aspect_ratio_get(dt_iop_module_t *self, GtkWidget *combo)
{
  dt_iop_crop_params_t *p = self->params;

  // retrieve full image dimensions to calculate aspect ratio if
  // "original image" specified
  const char *text = dt_bauhaus_combobox_get_text(combo);
  if(text && !g_strcmp0(text, _("original image")))
  {
    const float wd = self->dev->image_storage.p_width;
    const float ht = self->dev->image_storage.p_height;

    if(!(wd > 0.0f && ht > 0.0f)) return 0.0f;

    const gboolean regular = (p->ratio_d > 0 && wd >= ht)
                          || (p->ratio_d < 0 && wd < ht);
    return regular ? wd / ht : ht / wd;
  }

  // we want to know the size of the actual buffer
  const dt_dev_pixelpipe_iop_t *piece = dt_dev_distort_get_iop_pipe(self->dev, self->dev->preview_pipe, self);
  if(!piece) return 0.0f;

  const int iwd = piece->buf_in.width, iht = piece->buf_in.height;

  if(p->ratio_d == 0 && p->ratio_n == 0) return -1.0f;
  float d = 1.0f, n = 1.0f;
  if(p->ratio_n == 0)
  {
    d = copysignf(iwd, p->ratio_d);
    n = iht;
  }
  else
  {
    d = p->ratio_d;
    n = p->ratio_n;
  }

  // make aspect ratios like 3:2 and 2:3 to be the same thing
  const float dn = copysignf(MAX(fabsf(d), fabsf(n)), d);
  const float nn = copysignf(MIN(fabsf(d), fabsf(n)), n);

  if(dn < 0)
    return -nn / dn;
  else
    return dn / nn;
}

static void _aspect_apply(dt_iop_module_t *self, _grab_region_t grab)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;

  int piwd, piht;
  dt_dev_get_processed_size(&darktable.develop->full, &piwd, &piht);
  const double iwd = piwd;
  const double iht = piht;

  // enforce aspect ratio.
  double aspect = _aspect_ratio_get(self, g->aspect_presets);

  // since one rarely changes between portrait and landscape by cropping,
  // long side of the crop box should match the long side of the image.
  if(iwd < iht && aspect != 0.0)
    aspect = 1.0 / aspect;

  if(aspect > 0.0)
  {
    // if only one side changed, force aspect by two adjacent in equal parts
    // 1 2 4 8 : x y w h
    double clip_x = MAX(iwd * g->clip_x / iwd, 0.0f);
    double clip_y = MAX(iht * g->clip_y / iht, 0.0f);
    double clip_w = MIN(iwd * g->clip_w / iwd, 1.0f);
    double clip_h = MIN(iht * g->clip_h / iht, 1.0f);

    // if we only modified one dim, respectively, we wanted these values:
    const double target_h = iwd * g->clip_w / (iht * aspect);
    const double target_w = iht * g->clip_h * aspect / iwd;
    // i.e. target_w/h = w/target_h = aspect
    // first fix aspect ratio:

    // corners: move two adjacent
    if(grab == GRAB_TOP_LEFT)
    {
      // move x y
      clip_x = clip_x + clip_w - (target_w + clip_w) * .5;
      clip_y = clip_y + clip_h - (target_h + clip_h) * .5;
      clip_w = (target_w + clip_w) * .5;
      clip_h = (target_h + clip_h) * .5;
    }
    else if(grab == GRAB_TOP_RIGHT) // move y w
    {
      clip_y = clip_y + clip_h - (target_h + clip_h) * .5;
      clip_w = (target_w + clip_w) * .5;
      clip_h = (target_h + clip_h) * .5;
    }
    else if(grab == GRAB_BOTTOM_RIGHT) // move w h
    {
      clip_w = (target_w + clip_w) * .5;
      clip_h = (target_h + clip_h) * .5;
    }
    else if(grab == GRAB_BOTTOM_LEFT) // move h x
    {
      clip_h = (target_h + clip_h) * .5;
      clip_x = clip_x + clip_w - (target_w + clip_w) * .5;
      clip_w = (target_w + clip_w) * .5;
    }
    else if(grab & GRAB_HORIZONTAL) // dragged either x or w (1 4)
    {
      // change h and move y, h equally
      const double off = target_h - clip_h;
      clip_h = clip_h + off;
      clip_y = clip_y - .5 * off;
    }
    else if(grab & GRAB_VERTICAL) // dragged either y or h (2 8)
    {
      // change w and move x, w equally
      const double off = target_w - clip_w;
      clip_w = clip_w + off;
      clip_x = clip_x - .5 * off;
    }
    // now fix outside boxes:
    if(clip_x < g->clip_max_x)
    {
      const double prev_clip_h = clip_h;
      clip_h *= (clip_w + clip_x - g->clip_max_x) / clip_w;
      clip_w = clip_w + clip_x - g->clip_max_x;
      clip_x = g->clip_max_x;
      if(grab & GRAB_TOP) clip_y += prev_clip_h - clip_h;
    }
    if(clip_y < g->clip_max_y)
    {
      const double prev_clip_w = clip_w;
      clip_w *= (clip_h + clip_y - g->clip_max_y) / clip_h;
      clip_h = clip_h + clip_y - g->clip_max_y;
      clip_y = g->clip_max_y;
      if(grab & GRAB_LEFT) clip_x += prev_clip_w - clip_w;
    }
    if(clip_x + clip_w > g->clip_max_x + g->clip_max_w)
    {
      const double prev_clip_h = clip_h;
      clip_h *= (g->clip_max_x + g->clip_max_w - clip_x) / clip_w;
      clip_w = g->clip_max_x + g->clip_max_w - clip_x;
      if(grab & GRAB_TOP) clip_y += prev_clip_h - clip_h;
    }
    if(clip_y + clip_h > g->clip_max_y + g->clip_max_h)
    {
      const double prev_clip_w = clip_w;
      clip_w *= (g->clip_max_y + g->clip_max_h - clip_y) / clip_h;
      clip_h = g->clip_max_y + g->clip_max_h - clip_y;
      if(grab & GRAB_LEFT) clip_x += prev_clip_w - clip_w;
    }
    g->clip_x = CLIP(clip_x);
    g->clip_y = CLIP(clip_y);
    g->clip_w = CLAMP(clip_w, 0.0, 1.0 - clip_x);
    g->clip_h = CLAMP(clip_h, 0.0, 1.0 - clip_y);
  }
}

void reload_defaults(dt_iop_module_t *self)
{
  const dt_image_t *img = &self->dev->image_storage;

  dt_iop_crop_params_t *dp = self->default_params;

  dp->cx = img->usercrop[1];
  dp->cy = img->usercrop[0];
  dp->cw = img->usercrop[3];
  dp->ch = img->usercrop[2];
  dp->ratio_n = dp->ratio_d = -1;

  self->default_enabled = TRUE;

  // A crop coming from the raw only preloads our parameters. An aspect ratio
  // dialed in on the camera though is a framing decision taken while
  // shooting, so reproduce it right away: center that ratio on the sensor
  // area we are handed and switch ourselves on. The intended framing is
  // applied but stays free to be moved around within the full frame.
  const gboolean has_usercrop = dp->cx > 0.0f || dp->cy > 0.0f
                             || dp->cw < 1.0f || dp->ch < 1.0f;

  const float iwd = img->p_width > 0 ? img->p_width : img->width;
  const float iht = img->p_height > 0 ? img->p_height : img->height;

  if(has_usercrop
     || img->camera_ratio_d < 1
     || img->camera_ratio_n < 1
     || iwd < 1.0f
     || iht < 1.0f)
    return;

  // p_width and p_height are still in sensor orientation here
  const float want = (float)img->camera_ratio_d / (float)img->camera_ratio_n;
  const float have = iwd / iht;

  float bx = 0.0f, by = 0.0f, bw = 1.0f, bh = 1.0f;
  if(want < have)       // narrower than the sensor, take off left and right
  {
    bw = want / have;
    bx = (1.0f - bw) * 0.5f;
  }
  else if(want > have)  // wider, take off top and bottom
  {
    bh = have / want;
    by = (1.0f - bh) * 0.5f;
  }

  // The ratio is the one we are handed already, either because the vendor
  // applied the crop to the raw data after all or because the value was read
  // as something it is not. Nothing to reproduce, and staying off is the safe
  // answer rather than adding a crop that does nothing.
  if(bw > 0.995f && bh > 0.995f)
    return;

  // flip runs before us, so follow the image into portrait. The box is
  // centered, which leaves the mirroring bits of the orientation a no-op.
  if(dt_image_orientation(img) & ORIENTATION_SWAP_XY)
  {
    float t;
    t = bx; bx = by; by = t;
    t = bw; bw = bh; bh = t;
  }

  dp->cx = bx;
  dp->cy = by;
  dp->cw = bx + bw;
  dp->ch = by + bh;
  dp->ratio_d = img->camera_ratio_d;
  dp->ratio_n = img->camera_ratio_n;

  self->default_enabled = TRUE;
}

static void _float_to_fract(const char *num, int *n, int *d)
{
  char tnum[100];
  gboolean sep_found = FALSE;
  char *p = (char *)num;
  int k = 0;

  *d = 1;

  while(*p)
  {
    if(sep_found) *d *= 10;

    // look for decimal sep
    if(!sep_found && ((*p == ',') || (*p == '.')))
    {
      sep_found = TRUE;
    }
    else if(*p < '0' || *p > '9')
    {
      *n = *d = 0;
      return;
    }
    else
    {
      tnum[k++] = *p;
    }

    p++;
  }

  tnum[k] = '\0';

  *n = atoi(tnum);
}

static void _event_aspect_presets_changed(GtkWidget *combo, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;
  const int which = dt_bauhaus_combobox_get(combo);
  int d = abs(p->ratio_d);
  int n = p->ratio_n;
  const char *text = dt_bauhaus_combobox_get_text(combo);
  if(which < 0)
  {
    if(text)
    {
      const char *c = text;
      const char *end = text + strlen(text);
      while(*c != ':' && *c != '/' && c < end) c++;
      if(c < end - 1)
      {
        // input the exact fraction
        c++;
        const int dd = atoi(text);
        const int nn = atoi(c);
        // some sanity check
        if(nn == 0 || dd == 0)
        {
          dt_control_log(_("invalid ratio format. it should be \"number:number\""));
          dt_bauhaus_combobox_set(combo, 0);
          return;
        }
        d = MAX(dd, nn);
        n = MIN(dd, nn);
      }
      else
      {
        // find the closest fraction from the input ratio
        int nn = 0, dd = 0;
        _float_to_fract(text, &nn, &dd);

        // some sanity check
        if(dd == 0 || nn == 0)
        {
          dt_control_log(_("invalid ratio format. it should be a positive number"));
          dt_bauhaus_combobox_set(combo, 0);
          return;
        }

        d = MAX(dd, nn);
        n = MIN(dd, nn);
      }

      // simplify the fraction with binary GCD -
      // https://en.wikipedia.org/wiki/Greatest_common_divisor search
      // g and d such that g is odd and gcd(nn, dd) = g × 2^d
      int e = 0;
      int nn = abs(n);
      int dd = abs(d);
      while((nn % 2 == 0) && (dd % 2 == 0))
      {
        nn /= 2;
        dd /= 2;
        e++;
      }
      while(nn != dd)
      {
        if(nn % 2 == 0)
          nn /= 2;
        else if(dd % 2 == 0)
          dd /= 2;
        else if(nn > dd)
          nn = (nn - dd) / 2;
        else
          dd = (dd - nn) / 2;
      }

      // reduce the fraction with the GCD
      n /= (nn * 1 << e);
      d /= (nn * 1 << e);
    }
  }
  else
  {
    d = n = 0;

    for(const GList *iter = g->aspect_list; iter; iter = g_list_next(iter))
    {
      const dt_iop_crop_aspect_t *aspect = iter->data;
      if(g_strcmp0(aspect->name, text) == 0)
      {
        d = aspect->d;
        n = aspect->n;
        break;
      }
    }
  }

  // now we save all that if it has changed
  if(d != abs(p->ratio_d) || n != p->ratio_n)
  {
    p->ratio_d = abs(d);
    p->ratio_n = n;

    dt_conf_set_int("plugins/darkroom/crop/ratio_d", abs(p->ratio_d));
    dt_conf_set_int("plugins/darkroom/crop/ratio_n", abs(p->ratio_n));
    if(DT_IN_GUI_UPDATE())
      return;
    _aspect_apply(self, GRAB_HORIZONTAL);
    dt_control_queue_redraw_center();
  }

  // Search if current aspect ratio matches something known
  int act = -1, i = 0;

  for(const GList *iter = g->aspect_list; iter; iter = g_list_next(iter))
  {
    const dt_iop_crop_aspect_t *aspect = iter->data;
    if((aspect->d == d) && (aspect->n == n))
    {
      act = i;
      break;
    }
    i++;
  }

  // Update combobox label
  DT_ENTER_GUI_UPDATE();

  if(act == -1)
  {
    // we got a custom ratio
    char str[128];
    snprintf(str, sizeof(str), "%d:%d %2.2f", abs(p->ratio_d), abs(p->ratio_n),
             (float)abs(p->ratio_d) / (float)abs(p->ratio_n));
    dt_bauhaus_combobox_set_text(g->aspect_presets, str);
  }
  else if(dt_bauhaus_combobox_get(g->aspect_presets) != act)
  {
    // we got a default ratio
    dt_bauhaus_combobox_set(g->aspect_presets, act);
  }

  DT_LEAVE_GUI_UPDATE();
  _commit_box(self, TRUE);
}

static void _update_sliders_and_limit(dt_iop_crop_gui_data_t *g)
{
  dt_bauhaus_slider_set(g->cx, g->clip_x);
  dt_bauhaus_slider_set(g->cy, g->clip_y);
  dt_bauhaus_slider_set(g->cw, g->clip_x + g->clip_w);
  dt_bauhaus_slider_set(g->ch, g->clip_y + g->clip_h);
  dt_bauhaus_slider_set_soft_max(g->cx, g->clip_x + g->clip_w - MIN_CROP_SIZE);
  dt_bauhaus_slider_set_soft_max(g->cy, g->clip_y + g->clip_h - MIN_CROP_SIZE);
  dt_bauhaus_slider_set_soft_min(g->ch, g->clip_y + MIN_CROP_SIZE);
  dt_bauhaus_slider_set_soft_min(g->cw, g->clip_x + MIN_CROP_SIZE);
}

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;

  DT_ENTER_GUI_UPDATE();

  if(w == g->cx)
  {
    g->clip_w = g->clip_x + g->clip_w - p->cx;
    g->clip_x = p->cx;
    _aspect_apply(self, GRAB_LEFT);
  }
  else if(w == g->cw)
  {
    g->clip_w = p->cw - g->clip_x;
    _aspect_apply(self, GRAB_RIGHT);
  }
  else if(w == g->cy)
  {
    g->clip_h = g->clip_y + g->clip_h - p->cy;
    g->clip_y = p->cy;
    _aspect_apply(self, GRAB_TOP);
  }
  else if(w == g->ch)
  {
    g->clip_h = p->ch - g->clip_y;
    _aspect_apply(self, GRAB_BOTTOM);
  }

  // update all sliders, as their values may have change to keep aspect ratio
  _update_sliders_and_limit(g);

  DT_LEAVE_GUI_UPDATE();
  _commit_box(self, TRUE);
}

static void _split_update_status(dt_iop_module_t *self);
static void _crop_upright_reset(GtkWidget *w, dt_iop_module_t *self);
static void _upsert_image_history_op(const dt_imgid_t imgid,
                                     const char *op,
                                     const int modversion,
                                     const void *params,
                                     const int params_size,
                                     const int enabled);
static void _split_delete_copy_with_sidecars(const dt_imgid_t rem_id);

typedef struct _dt_split_undo_hist_row_t
{
  int num;
  int module;
  char *operation;
  void *op_params;
  int op_params_len;
  int enabled;
  void *blendop_params;
  int blendop_params_len;
  int blendop_version;
  int multi_priority;
  char *multi_name;
  int multi_name_hand_edited;
} _dt_split_undo_hist_row_t;

typedef struct _dt_split_undo_mask_row_t
{
  int num;
  int formid;
  int form;
  char *name;
  int version;
  void *points;
  int points_len;
  int points_count;
  int source;
} _dt_split_undo_mask_row_t;

typedef struct _dt_split_undo_modord_row_t
{
  int version;
  char *iop_list;
} _dt_split_undo_modord_row_t;

typedef struct _dt_split_undo_frame_t
{
  int history_end;
  int flags;
  char *version_name;
  GArray *history;      // _dt_split_undo_hist_row_t
  GArray *masks;        // _dt_split_undo_mask_row_t
  gboolean has_modord;
  _dt_split_undo_modord_row_t modord;
  GArray *color_labels; // int
} _dt_split_undo_frame_t;

typedef struct _dt_split_shared_flag_t
{
  gint refcount;
  gint popped;
  gint cleared_by_switch;
} _dt_split_shared_flag_t;

static _dt_split_shared_flag_t *_split_shared_flag_new(void)
{
  _dt_split_shared_flag_t *f = g_new0(_dt_split_shared_flag_t, 1);
  f->refcount = 1;
  return f;
}

static _dt_split_shared_flag_t *_split_shared_flag_ref(_dt_split_shared_flag_t *f)
{
  if(f) g_atomic_int_inc(&f->refcount);
  return f;
}

static void _split_shared_flag_unref(_dt_split_shared_flag_t *f)
{
  if(f && g_atomic_int_dec_and_test(&f->refcount))
    g_free(f);
}

typedef struct _dt_split_undo_snap_t
{
  dt_imgid_t base_id;
  dt_imgid_t base_group_id;
  gboolean base_group_expanded;
  int curr_was_idx;
  int n_frames;
  _dt_split_undo_frame_t *frames;
  gboolean waiting_switch;
  gboolean is_pre_switch;
  dt_imgid_t target_id;
  dt_imgid_t deferred_del_id;
  double deadline;
  _dt_split_shared_flag_t *popped_flag;
} _dt_split_undo_snap_t;

static void _split_reset_undo_free(gpointer user_data)
{
  _dt_split_undo_snap_t *snap = (_dt_split_undo_snap_t *)user_data;
  if(!snap) return;
  if(snap->popped_flag)
  {
    if(snap->is_pre_switch && !g_atomic_int_get(&snap->popped_flag->popped))
      g_atomic_int_set(&snap->popped_flag->cleared_by_switch, 1);
    _split_shared_flag_unref(snap->popped_flag);
    snap->popped_flag = NULL;
  }
  if(snap->frames)
  {
    for(int i = 0; i < snap->n_frames; i++)
    {
      _dt_split_undo_frame_t *f = &snap->frames[i];
      g_free(f->version_name);
      g_free(f->modord.iop_list);
      if(f->history)
      {
        for(guint j = 0; j < f->history->len; j++)
        {
          _dt_split_undo_hist_row_t *hr = &g_array_index(f->history, _dt_split_undo_hist_row_t, j);
          g_free(hr->operation);
          g_free(hr->op_params);
          g_free(hr->blendop_params);
          g_free(hr->multi_name);
        }
        g_array_free(f->history, TRUE);
      }
      if(f->masks)
      {
        for(guint j = 0; j < f->masks->len; j++)
        {
          _dt_split_undo_mask_row_t *mr = &g_array_index(f->masks, _dt_split_undo_mask_row_t, j);
          g_free(mr->name);
          g_free(mr->points);
        }
        g_array_free(f->masks, TRUE);
      }
      if(f->color_labels)
        g_array_free(f->color_labels, TRUE);
    }
    g_free(snap->frames);
  }
  g_free(snap);
}

static void *_split_memdup(const void *src, const int len)
{
  if(!src || len <= 0) return NULL;
  void *dst = g_malloc((gsize)len);
  memcpy(dst, src, (size_t)len);
  return dst;
}

static _dt_split_undo_snap_t *_split_undo_snap_clone(const _dt_split_undo_snap_t *src)
{
  if(!src || src->n_frames <= 0) return NULL;
  _dt_split_undo_snap_t *dst = g_malloc0(sizeof(_dt_split_undo_snap_t));
  dst->base_id = src->base_id;
  dst->base_group_id = src->base_group_id;
  dst->base_group_expanded = src->base_group_expanded;
  dst->curr_was_idx = src->curr_was_idx;
  dst->n_frames = src->n_frames;
  dst->waiting_switch = FALSE;
  dst->is_pre_switch = FALSE;
  dst->target_id = NO_IMGID;
  dst->deferred_del_id = NO_IMGID;
  dst->deadline = 0.0;
  dst->popped_flag = NULL;
  dst->frames = g_malloc0((size_t)src->n_frames * sizeof(_dt_split_undo_frame_t));
  for(int i = 0; i < src->n_frames; i++)
  {
    const _dt_split_undo_frame_t *sf = &src->frames[i];
    _dt_split_undo_frame_t *df = &dst->frames[i];
    df->history_end = sf->history_end;
    df->flags = sf->flags;
    df->version_name = g_strdup(sf->version_name);
    df->has_modord = sf->has_modord;
    df->modord.version = sf->modord.version;
    df->modord.iop_list = g_strdup(sf->modord.iop_list);
    df->history = g_array_new(FALSE, TRUE, sizeof(_dt_split_undo_hist_row_t));
    if(sf->history)
    {
      for(guint j = 0; j < sf->history->len; j++)
      {
        const _dt_split_undo_hist_row_t *shr = &g_array_index(sf->history, _dt_split_undo_hist_row_t, j);
        _dt_split_undo_hist_row_t dhr = *shr;
        dhr.operation = g_strdup(shr->operation);
        dhr.op_params = _split_memdup(shr->op_params, shr->op_params_len);
        dhr.blendop_params = _split_memdup(shr->blendop_params, shr->blendop_params_len);
        dhr.multi_name = g_strdup(shr->multi_name);
        g_array_append_val(df->history, dhr);
      }
    }
    df->masks = g_array_new(FALSE, TRUE, sizeof(_dt_split_undo_mask_row_t));
    if(sf->masks)
    {
      for(guint j = 0; j < sf->masks->len; j++)
      {
        const _dt_split_undo_mask_row_t *smr = &g_array_index(sf->masks, _dt_split_undo_mask_row_t, j);
        _dt_split_undo_mask_row_t dmr = *smr;
        dmr.name = g_strdup(smr->name);
        dmr.points = _split_memdup(smr->points, smr->points_len);
        g_array_append_val(df->masks, dmr);
      }
    }
    df->color_labels = g_array_new(FALSE, TRUE, sizeof(int));
    if(sf->color_labels)
    {
      for(guint j = 0; j < sf->color_labels->len; j++)
      {
        int c = g_array_index(sf->color_labels, int, j);
        g_array_append_val(df->color_labels, c);
      }
    }
  }
  return dst;
}

static _dt_split_undo_snap_t *_split_snapshot_for_undo(const dt_imgid_t *existing,
                                                       const int K,
                                                       const dt_imgid_t curr_id)
{
  if(!existing || K < 1) return NULL;
  _dt_split_undo_snap_t *snap = g_malloc0(sizeof(_dt_split_undo_snap_t));
  snap->base_id = existing[0];
  snap->curr_was_idx = -1;
  snap->n_frames = K;
  snap->target_id = NO_IMGID;
  snap->deferred_del_id = NO_IMGID;
  snap->frames = g_malloc0((size_t)snap->n_frames * sizeof(_dt_split_undo_frame_t));

  const dt_image_t *bimg = dt_image_cache_get(existing[0], 'r');
  snap->base_group_id = bimg ? bimg->group_id : existing[0];
  dt_image_cache_read_release(bimg);
  snap->base_group_expanded = dt_grouping_is_group_expanded(snap->base_group_id);

  sqlite3 *db = dt_database_get(darktable.db);
  for(int i = 0; i < snap->n_frames; i++)
  {
    const dt_imgid_t fid = existing[i];
    if(fid == curr_id)
      snap->curr_was_idx = i;
    _dt_split_undo_frame_t *f = &snap->frames[i];
    f->history = g_array_new(FALSE, TRUE, sizeof(_dt_split_undo_hist_row_t));
    f->masks = g_array_new(FALSE, TRUE, sizeof(_dt_split_undo_mask_row_t));
    f->color_labels = g_array_new(FALSE, TRUE, sizeof(int));

    sqlite3_stmt *stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db, "SELECT history_end, flags FROM main.images WHERE id = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, fid);
    if(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    {
      f->history_end = sqlite3_column_int(stmt, 0);
      f->flags = sqlite3_column_int(stmt, 1);
    }
    if(stmt) sqlite3_finalize(stmt);

    GList *vn = dt_metadata_get(fid, "Xmp.darktable.version_name", NULL);
    if(vn)
    {
      f->version_name = g_strdup((const char *)vn->data);
      g_list_free_full(vn, g_free);
    }

    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "SELECT num, module, operation, op_params, enabled, blendop_params, blendop_version, "
      "multi_priority, multi_name, multi_name_hand_edited "
      "FROM main.history WHERE imgid = ?1 ORDER BY num ASC", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, fid);
    while(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    {
      _dt_split_undo_hist_row_t hr = { 0 };
      hr.num = sqlite3_column_int(stmt, 0);
      hr.module = sqlite3_column_int(stmt, 1);
      hr.operation = g_strdup((const char *)sqlite3_column_text(stmt, 2));
      const void *opb = sqlite3_column_blob(stmt, 3);
      hr.op_params_len = sqlite3_column_bytes(stmt, 3);
      hr.op_params = _split_memdup(opb, hr.op_params_len);
      hr.enabled = sqlite3_column_int(stmt, 4);
      const void *blb = sqlite3_column_blob(stmt, 5);
      hr.blendop_params_len = sqlite3_column_bytes(stmt, 5);
      hr.blendop_params = _split_memdup(blb, hr.blendop_params_len);
      hr.blendop_version = sqlite3_column_int(stmt, 6);
      hr.multi_priority = sqlite3_column_int(stmt, 7);
      hr.multi_name = g_strdup((const char *)sqlite3_column_text(stmt, 8));
      hr.multi_name_hand_edited = sqlite3_column_int(stmt, 9);
      g_array_append_val(f->history, hr);
    }
    if(stmt) sqlite3_finalize(stmt);

    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "SELECT num, formid, form, name, version, points, points_count, source "
      "FROM main.masks_history WHERE imgid = ?1 ORDER BY num ASC", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, fid);
    while(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    {
      _dt_split_undo_mask_row_t mr = { 0 };
      mr.num = sqlite3_column_int(stmt, 0);
      mr.formid = sqlite3_column_int(stmt, 1);
      mr.form = sqlite3_column_int(stmt, 2);
      mr.name = g_strdup((const char *)sqlite3_column_text(stmt, 3));
      mr.version = sqlite3_column_int(stmt, 4);
      const void *ptb = sqlite3_column_blob(stmt, 5);
      mr.points_len = sqlite3_column_bytes(stmt, 5);
      mr.points = _split_memdup(ptb, mr.points_len);
      mr.points_count = sqlite3_column_int(stmt, 6);
      mr.source = sqlite3_column_int(stmt, 7);
      g_array_append_val(f->masks, mr);
    }
    if(stmt) sqlite3_finalize(stmt);

    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "SELECT version, iop_list FROM main.module_order WHERE imgid = ?1 LIMIT 1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, fid);
    if(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    {
      f->has_modord = TRUE;
      f->modord.version = sqlite3_column_int(stmt, 0);
      f->modord.iop_list = g_strdup((const char *)sqlite3_column_text(stmt, 1));
    }
    if(stmt) sqlite3_finalize(stmt);

    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db, "SELECT color FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, fid);
    while(stmt && sqlite3_step(stmt) == SQLITE_ROW)
    {
      int col = sqlite3_column_int(stmt, 0);
      g_array_append_val(f->color_labels, col);
    }
    if(stmt) sqlite3_finalize(stmt);
  }
  return snap;
}

static void _split_restore_single_image_from_frame(const dt_imgid_t tid,
                                                   const _dt_split_undo_frame_t *f,
                                                   const gboolean unsplit_base)
{
  if(!dt_is_valid_imgid(tid) || !f) return;
  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  dt_database_start_transaction(darktable.db);

  DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  for(guint j = 0; f->history && j < f->history->len; j++)
  {
    const _dt_split_undo_hist_row_t *hr = &g_array_index(f->history, _dt_split_undo_hist_row_t, j);
    int hr_enabled = hr->enabled;
    if(unsplit_base && hr_enabled && g_strcmp0(hr->operation, "crop") == 0
       && hr->op_params && hr->op_params_len == (int)sizeof(dt_iop_crop_params_t))
    {
      const dt_iop_crop_params_t *cp = (const dt_iop_crop_params_t *)hr->op_params;
      if(cp->cx <= 1e-4f && cp->cy <= 1e-4f && cp->cw >= 0.9999f && cp->ch >= 0.9999f)
        hr_enabled = 0;
    }
    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
      "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, hr->num);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, hr->module);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 4, hr->operation ? hr->operation : "", -1, SQLITE_TRANSIENT);
    if(hr->op_params && hr->op_params_len > 0)
    {
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 5, hr->op_params, hr->op_params_len, SQLITE_TRANSIENT);
    }
    else
      sqlite3_bind_null(stmt, 5);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 6, hr_enabled);
    if(hr->blendop_params && hr->blendop_params_len > 0)
    {
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 7, hr->blendop_params, hr->blendop_params_len, SQLITE_TRANSIENT);
    }
    else
      sqlite3_bind_null(stmt, 7);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 8, hr->blendop_version);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 9, hr->multi_priority);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 10, hr->multi_name ? hr->multi_name : "", -1, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 11, hr->multi_name_hand_edited);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  for(guint j = 0; f->masks && j < f->masks->len; j++)
  {
    const _dt_split_undo_mask_row_t *mr = &g_array_index(f->masks, _dt_split_undo_mask_row_t, j);
    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO main.masks_history (imgid, num, formid, form, name, version, points, points_count, source) "
      "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, mr->num);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, mr->formid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 4, mr->form);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 5, mr->name ? mr->name : "", -1, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 6, mr->version);
    if(mr->points && mr->points_len > 0)
    {
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 7, mr->points, mr->points_len, SQLITE_TRANSIENT);
    }
    else
      sqlite3_bind_null(stmt, 7);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 8, mr->points_count);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 9, mr->source);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  if(f->has_modord)
  {
    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO main.module_order (imgid, version, iop_list) VALUES (?1, ?2, ?3)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, f->modord.version);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 3, f->modord.iop_list ? f->modord.iop_list : "", -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  for(guint j = 0; f->color_labels && j < f->color_labels->len; j++)
  {
    const int col = g_array_index(f->color_labels, int, j);
    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT OR IGNORE INTO main.color_labels (imgid, color) VALUES (?1, ?2)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, col);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(db,
    "UPDATE main.images SET history_end = ?2, flags = (?3 | 512 | 1024), aspect_ratio = 0.0 WHERE id = ?1",
    -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, f->history_end);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, f->flags);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  dt_database_release_transaction(darktable.db);

  dt_image_t *timg = dt_image_cache_get(tid, 'w');
  if(timg)
  {
    timg->aspect_ratio = 0.0f;
    timg->flags = f->flags | DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
    dt_image_cache_write_release(timg, DT_IMAGE_CACHE_RELAXED);
  }

  dt_metadata_set(tid, "Xmp.darktable.version_name", f->version_name ? f->version_name : "", FALSE);
  dt_history_hash_write_from_history(tid, DT_HISTORY_HASH_CURRENT);
  dt_dev_pixelpipe_screen_cache_clear(tid);
  dt_mipmap_cache_remove(tid);
  dt_image_update_final_size(tid);
  dt_image_cache_unset_change_timestamp(tid);
  dt_image_synch_xmp(tid);
}

static gboolean _split_reset_undo_restore_idle(gpointer user_data)
{
  _dt_split_undo_snap_t *snap = (_dt_split_undo_snap_t *)user_data;
  if(!snap || !dt_is_valid_imgid(snap->base_id) || snap->n_frames <= 0)
  {
    _split_reset_undo_free(snap);
    return G_SOURCE_REMOVE;
  }

  const dt_view_t *cv = darktable.view_manager ? dt_view_manager_get_current_view(darktable.view_manager) : NULL;
  const gboolean in_darkroom = (cv && (cv->view(cv) & DT_VIEW_DARKROOM) && darktable.develop);

  if(snap->waiting_switch)
  {
    if(in_darkroom && dt_is_valid_imgid(snap->deferred_del_id)
       && (darktable.develop->image_storage.id == snap->deferred_del_id
           || darktable.develop->requested_id != darktable.develop->image_storage.id))
    {
      if(dt_get_wtime() < snap->deadline)
        return G_SOURCE_CONTINUE;
      _split_reset_undo_free(snap);
      return G_SOURCE_REMOVE;
    }
    if(dt_is_valid_imgid(snap->deferred_del_id)
       && (!darktable.develop || darktable.develop->image_storage.id != snap->deferred_del_id))
    {
      _split_delete_copy_with_sidecars(snap->deferred_del_id);
      snap->deferred_del_id = NO_IMGID;
    }
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_METADATA_CHANGED, DT_METADATA_SIGNAL_NEW_VALUE);
    if(darktable.collection)
      dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, snap->base_id);
    dt_control_queue_redraw();
    if(snap->n_frames == 1)
      dt_toast_log(_("restored image before split"));
    else
      dt_toast_log(_("restored split sequence (%d frames)"), snap->n_frames - 1);
    _split_reset_undo_free(snap);
    return G_SOURCE_REMOVE;
  }

  sqlite3 *db = dt_database_get(darktable.db);
  const dt_imgid_t base_id = snap->base_id;
  const dt_imgid_t active_dr_id = in_darkroom ? darktable.develop->image_storage.id : NO_IMGID;

  /* 1. Find all current same-file images */
  dt_filmid_t film_id = NO_FILMID;
  char fname[PATH_MAX] = { 0 };
  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2(db, "SELECT film_id, filename FROM main.images WHERE id = ?1", -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, base_id);
  if(stmt && sqlite3_step(stmt) == SQLITE_ROW)
  {
    film_id = sqlite3_column_int(stmt, 0);
    const char *fn_txt = (const char *)sqlite3_column_text(stmt, 1);
    if(fn_txt) g_strlcpy(fname, fn_txt, sizeof(fname));
  }
  if(stmt) sqlite3_finalize(stmt);

  dt_imgid_t cur_existing[64];
  int M_cur = 0;
  if(dt_is_valid_filmid(film_id) && fname[0])
  {
    stmt = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);
    while(stmt && sqlite3_step(stmt) == SQLITE_ROW && M_cur < 64)
      cur_existing[M_cur++] = sqlite3_column_int(stmt, 0);
    if(stmt) sqlite3_finalize(stmt);
  }

  /* 2. Restore base_id from snap->frames[0] and delete current virtual copies */
  _split_restore_single_image_from_frame(base_id, &snap->frames[0], snap->n_frames == 1);

  for(int j = 0; j < M_cur; j++)
  {
    const dt_imgid_t cid = cur_existing[j];
    if(cid == base_id || !dt_is_valid_imgid(cid)) continue;
    if(in_darkroom && cid == active_dr_id)
    {
      dt_grouping_remove_from_group(cid);
      snap->deferred_del_id = cid;
    }
    else
    {
      _split_delete_copy_with_sidecars(cid);
    }
  }

  /* 3. Either restore unsplit single strip (n_frames == 1) or recreate pre-existing sequence (n_frames >= 2) */
  if(snap->n_frames >= 2)
  {
    const int n_copies = snap->n_frames - 1;
    dt_imgid_t *new_ids = g_malloc0((size_t)n_copies * sizeof(dt_imgid_t));
    for(int i = 0; i < n_copies; i++)
    {
      if(darktable.undo) dt_undo_disable_next(darktable.undo);
      const dt_imgid_t tid = dt_image_duplicate(base_id);
      new_ids[i] = tid;
      if(dt_is_valid_imgid(tid))
        _split_restore_single_image_from_frame(tid, &snap->frames[i + 1], FALSE);
    }
    dt_metadata_set(base_id, "Xmp.darktable.version_name",
                    snap->frames[0].version_name ? snap->frames[0].version_name : _("strip overview"), FALSE);
    dt_grouping_add_to_group(base_id, base_id);
    for(int i = 0; i < n_copies; i++)
      if(dt_is_valid_imgid(new_ids[i]))
        dt_grouping_add_to_group(base_id, new_ids[i]);
    dt_grouping_change_representative(base_id);
    dt_grouping_set_group_expanded(base_id, TRUE);
    dt_image_synch_xmp(base_id);

    snap->target_id = (snap->curr_was_idx >= 1 && snap->curr_was_idx < snap->n_frames
                       && dt_is_valid_imgid(new_ids[snap->curr_was_idx - 1]))
                      ? new_ids[snap->curr_was_idx - 1]
                      : base_id;
    g_free(new_ids);
  }
  else
  {
    const dt_imgid_t prev_gid = dt_grouping_remove_from_group(base_id);
    dt_grouping_set_group_expanded(prev_gid, FALSE);
    if(dt_is_valid_imgid(snap->base_group_id) && snap->base_group_id != base_id)
    {
      dt_grouping_add_to_group(snap->base_group_id, base_id);
      dt_grouping_set_group_expanded(snap->base_group_id, snap->base_group_expanded);
    }
    else
    {
      dt_grouping_set_group_expanded(base_id, FALSE);
    }
    dt_image_synch_xmp(base_id);
    snap->target_id = base_id;
  }

  /* 4. If Darkroom is viewing a different image (e.g. a deleted frame), switch back to target_id first */
  if(in_darkroom && dt_is_valid_imgid(snap->target_id) && active_dr_id != snap->target_id)
  {
    snap->waiting_switch = TRUE;
    snap->deadline = dt_get_wtime() + 30.0;
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_VIEWMANAGER_THUMBTABLE_ACTIVATE, snap->target_id);
    return G_SOURCE_CONTINUE;
  }

  if(in_darkroom && dt_is_valid_imgid(snap->target_id) && active_dr_id == snap->target_id)
  {
    dt_develop_t *dev = darktable.develop;
    if(darktable.undo) dt_undo_disable_next(darktable.undo);
    dt_pthread_mutex_lock(&dev->history_mutex);
    while(dev->history)
    {
      dt_dev_history_item_t *hist = dev->history->data;
      dt_dev_free_history_item(hist);
      dev->history = g_list_delete_link(dev->history, dev->history);
    }
    dev->history_end = 0;
    dt_pthread_mutex_unlock(&dev->history_mutex);

    dt_dev_read_history_ext(dev, snap->target_id, FALSE);
    dt_dev_pop_history_items(dev, dev->history_end);
    dt_dev_write_history(dev);
    dt_dev_zoom_move(&dev->full, DT_ZOOM_FIT, 0.0f, 0, -1.0f, -1.0f, TRUE);
    dt_dev_pixelpipe_rebuild(dev);
    dt_dev_invalidate_all(dev);
  }

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_METADATA_CHANGED, DT_METADATA_SIGNAL_NEW_VALUE);
  if(darktable.collection)
    dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, base_id);
  dt_control_queue_redraw();

  if(snap->n_frames == 1)
    dt_toast_log(_("restored image before split"));
  else
    dt_toast_log(_("restored split sequence (%d frames)"), snap->n_frames - 1);
  _split_reset_undo_free(snap);
  return G_SOURCE_REMOVE;
}

static void _split_reset_undo_pop(gpointer user_data,
                                  const dt_undo_type_t type,
                                  dt_undo_data_t data,
                                  const dt_undo_action_t action,
                                  GList **imgs)
{
  if(!(type & DT_UNDO_DEVELOP) && !(type & DT_UNDO_LIGHTTABLE)) return;
  if(action != DT_ACTION_UNDO) return;
  _dt_split_undo_snap_t *snap = (_dt_split_undo_snap_t *)data;
  if(snap && snap->popped_flag)
    g_atomic_int_set(&snap->popped_flag->popped, 1);
  _dt_split_undo_snap_t *clone = _split_undo_snap_clone(snap);
  if(clone)
  {
    clone->deadline = dt_get_wtime() + 30.0;
    g_timeout_add(10, _split_reset_undo_restore_idle, clone);
  }
}

static void _split_record_undo_item(_dt_split_undo_snap_t *snap)
{
  if(!snap || !darktable.undo)
  {
    _split_reset_undo_free(snap);
    return;
  }
  dt_undo_start_group(darktable.undo, DT_UNDO_DUPLICATE);
  dt_undo_record(darktable.undo, NULL, DT_UNDO_DUPLICATE, snap,
                 _split_reset_undo_pop, _split_reset_undo_free);
  dt_undo_end_group(darktable.undo);
}

typedef struct _dt_split_post_switch_undo_t
{
  dt_imgid_t target_id;
  _dt_split_undo_snap_t *undo_snap;
  _dt_split_shared_flag_t *popped_flag;
  double deadline;
} _dt_split_post_switch_undo_t;

static gboolean _split_record_undo_after_switch_idle(gpointer user_data)
{
  _dt_split_post_switch_undo_t *ctx = (_dt_split_post_switch_undo_t *)user_data;
  if(!ctx) return G_SOURCE_REMOVE;
  if(ctx->popped_flag && g_atomic_int_get(&ctx->popped_flag->popped))
  {
    _split_shared_flag_unref(ctx->popped_flag);
    _split_reset_undo_free(ctx->undo_snap);
    g_free(ctx);
    return G_SOURCE_REMOVE;
  }
  const dt_view_t *cv = darktable.view_manager ? dt_view_manager_get_current_view(darktable.view_manager) : NULL;
  const gboolean in_darkroom = (cv && (cv->view(cv) & DT_VIEW_DARKROOM) && darktable.develop);
  if(in_darkroom && darktable.develop)
  {
    const gboolean switched = (darktable.develop->image_storage.id == ctx->target_id)
                              && (darktable.develop->requested_id == ctx->target_id);
    const gboolean cleared = !ctx->popped_flag || g_atomic_int_get(&ctx->popped_flag->cleared_by_switch);
    if(!switched || !cleared)
    {
      if(dt_get_wtime() < ctx->deadline)
        return G_SOURCE_CONTINUE;
      if(ctx->popped_flag) _split_shared_flag_unref(ctx->popped_flag);
      _split_reset_undo_free(ctx->undo_snap);
      g_free(ctx);
      return G_SOURCE_REMOVE;
    }
  }
  else if(ctx->popped_flag && !g_atomic_int_get(&ctx->popped_flag->cleared_by_switch))
  {
    /* User left Darkroom before dt_undo_clear ran: pre-switch undo_snap is still live */
    _split_shared_flag_unref(ctx->popped_flag);
    _split_reset_undo_free(ctx->undo_snap);
    g_free(ctx);
    return G_SOURCE_REMOVE;
  }
  if(ctx->popped_flag) _split_shared_flag_unref(ctx->popped_flag);
  _split_record_undo_item(ctx->undo_snap);
  ctx->undo_snap = NULL;
  g_free(ctx);
  return G_SOURCE_REMOVE;
}

typedef struct _dt_crop_deferred_reset_t
{
  dt_imgid_t keep_id;
  dt_imgid_t del_id;
  _dt_split_undo_snap_t *undo_snap;
  gboolean activated;
  double deadline;
} _dt_crop_deferred_reset_t;

static gboolean _crop_deferred_reset_idle(gpointer user_data)
{
  _dt_crop_deferred_reset_t *ctx = (_dt_crop_deferred_reset_t *)user_data;
  if(!ctx || !darktable.develop)
  {
    if(ctx && ctx->undo_snap) _split_reset_undo_free(ctx->undo_snap);
    g_free(ctx);
    return G_SOURCE_REMOVE;
  }
  if(darktable.develop->image_storage.id == ctx->del_id
     || darktable.develop->requested_id != darktable.develop->image_storage.id)
  {
    if(!ctx->activated)
    {
      ctx->activated = TRUE;
      DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_VIEWMANAGER_THUMBTABLE_ACTIVATE, ctx->keep_id);
    }
    if(dt_get_wtime() < ctx->deadline)
      return G_SOURCE_CONTINUE;
    if(ctx->undo_snap) _split_reset_undo_free(ctx->undo_snap);
    g_free(ctx);
    return G_SOURCE_REMOVE;
  }
  _split_delete_copy_with_sidecars(ctx->del_id);
  if(ctx->undo_snap)
  {
    _split_record_undo_item(ctx->undo_snap);
    ctx->undo_snap = NULL;
  }
  if(darktable.collection)
    dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
  dt_control_queue_redraw();
  g_free(ctx);
  return G_SOURCE_REMOVE;
}

void gui_reset(dt_iop_module_t *self)
{
  /* reset aspect preset to default */
  dt_conf_set_int("plugins/darkroom/crop/ratio_d", 0);
  dt_conf_set_int("plugins/darkroom/crop/ratio_n", 0);

  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(g)
  {
    g->clip_x = 0.0f;
    g->clip_y = 0.0f;
    g->clip_w = 1.0f;
    g->clip_h = 1.0f;
    g->split_count = 0;
    g->split_sel = -1;
    g->split_pending_create = FALSE;
    g->split_pending_autodetect = FALSE;
    g->split_creating = FALSE;
    g->split_grab = GRAB_NONE;
    g->split_hover_idx = -1;
    g->split_hover_grab = GRAB_NONE;
    g->has_learned_step = FALSE;
    g->split_pitch = 0.0f;
    g->split_cross_delta = 0.0f;
    g->split_loaded_from_sequence = FALSE;
    g->split_seq_modified = FALSE;
    g->split_format_user_set = FALSE;
    g->split_detected_imgid = NO_IMGID;
    _split_update_status(self);
  }

  _crop_upright_reset(NULL, self);

  if(self && self->dev && dt_is_valid_imgid(self->dev->image_storage.id))
  {
    const dt_imgid_t curr_id = self->dev->image_storage.id;
    const dt_imgid_t film_id = self->dev->image_storage.film_id;
    const char *fname = self->dev->image_storage.filename;
    if(fname && fname[0])
    {
      sqlite3_stmt *stmt = NULL;
      dt_imgid_t existing[64];
      int K = 0;
      DT_DEBUG_SQLITE3_PREPARE_V2
        (dt_database_get(darktable.db),
         "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
         -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
      DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);
      while(stmt && sqlite3_step(stmt) == SQLITE_ROW && K < 64)
        existing[K++] = sqlite3_column_int(stmt, 0);
      if(stmt) sqlite3_finalize(stmt);

      if(K >= 2)
      {
        const dt_imgid_t base_id = existing[0];
        _dt_split_undo_snap_t *undo_snap = _split_snapshot_for_undo(existing, K, curr_id);
        for(int j = 1; j < K; j++)
        {
          if(existing[j] != curr_id)
            _split_delete_copy_with_sidecars(existing[j]);
        }

        const dt_iop_crop_params_t uncrop = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
        _upsert_image_history_op(base_id, "crop", 3, &uncrop, (int)sizeof(uncrop), 0);
        const dt_imgid_t prev_gid = dt_grouping_remove_from_group(base_id);
        dt_grouping_set_group_expanded(prev_gid, FALSE);
        dt_grouping_set_group_expanded(base_id, FALSE);
        dt_metadata_set(base_id, "Xmp.darktable.version_name", "", FALSE);
        dt_history_hash_write_from_history(base_id, DT_HISTORY_HASH_CURRENT);
        dt_dev_pixelpipe_screen_cache_clear(base_id);
        dt_mipmap_cache_remove(base_id);
        dt_image_update_final_size(base_id);
        dt_image_synch_xmp(base_id);

        if(curr_id != base_id)
        {
          dt_grouping_remove_from_group(curr_id);
          _dt_crop_deferred_reset_t *ctx = g_malloc0(sizeof(_dt_crop_deferred_reset_t));
          ctx->keep_id = base_id;
          ctx->del_id = curr_id;
          ctx->undo_snap = undo_snap;
          ctx->deadline = dt_get_wtime() + 30.0;
          g_timeout_add(20, _crop_deferred_reset_idle, ctx);
        }
        else
        {
          _split_record_undo_item(undo_snap);
          DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_METADATA_CHANGED, DT_METADATA_SIGNAL_NEW_VALUE);
          if(darktable.collection)
            dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
          DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, base_id);
          dt_toast_log(_("cleared split frames"));
        }
      }
    }
  }
}

void change_image(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  const gboolean prev_sup = g->split_suppress_commit;
  g->split_suppress_commit = TRUE;
  dt_iop_gui_enter_critical_section(self);
  g->preview_imgid = NO_IMGID;
  g->preview_inverted_upstream = FALSE;
  g->preview_w = 0;
  g->preview_h = 0;
  dt_iop_gui_leave_critical_section(self);
  g->split_mode = FALSE;
  g->split_count = 0;
  g->split_sel = -1;
  g->split_pending_create = FALSE;
  g->split_pending_autodetect = FALSE;
  g->split_creating = FALSE;
  g->split_grab = GRAB_NONE;
  g->split_hover_idx = -1;
  g->split_hover_grab = GRAB_NONE;
  g->has_learned_step = FALSE;
  g->split_pitch = 0.0f;
  g->split_cross_delta = 0.0f;
  g->split_detected_imgid = NO_IMGID;
  g->split_format_user_set = FALSE;
  g->split_loaded_from_sequence = FALSE;
  g->split_seq_modified = FALSE;
  g->split_applying = FALSE;
  if(g->notebook && gtk_notebook_get_current_page(g->notebook) != 0)
    gtk_notebook_set_current_page(g->notebook, 0);
  _split_update_status(self);
  g->split_suppress_commit = prev_sup;
}

void gui_update(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  dt_iop_crop_params_t *p = self->params;

  if(p->ratio_d == -1 && p->ratio_n == -1)
  {
    p->ratio_d = dt_conf_get_int("plugins/darkroom/crop/ratio_d");
    p->ratio_n = dt_conf_get_int("plugins/darkroom/crop/ratio_n");
  }

  const int d = abs(p->ratio_d), n = p->ratio_n;

  int act = -1;
  int i = 0;
  for(const GList *iter = g->aspect_list; iter; iter = g_list_next(iter))
  {
    const dt_iop_crop_aspect_t *aspect = iter->data;
    if((aspect->d == d) && (aspect->n == n))
    {
      act = i;
      break;
    }
    i++;
  }

  /* special handling the combobox when current act is already selected
     callback is not called, let do it our self then..
  */
  if(act == -1)
  {
    char str[128];
    snprintf(str, sizeof(str), "%d:%d %2.2f", abs(p->ratio_d), abs(p->ratio_n),
             (float)abs(p->ratio_d) / (float)abs(p->ratio_n));
    dt_bauhaus_combobox_set_text(g->aspect_presets, str);
  }
  if(dt_bauhaus_combobox_get(g->aspect_presets) == act)
    _event_aspect_presets_changed(g->aspect_presets, self);
  else
    dt_bauhaus_combobox_set(g->aspect_presets, act);

  // reset gui draw box to what we have in the parameters:
  g->clip_x = p->cx;
  g->clip_w = p->cw - p->cx;
  g->clip_y = p->cy;
  g->clip_h = p->ch - p->cy;

  dt_gui_update_collapsible_section(&g->cs);
  gui_changed(self, NULL, NULL);

  /* Sync unified Transform (ashift) sliders & Splitter status */
  if(self->dev && self->dev->cropping_ext.ashift_changed_notify)
    self->dev->cropping_ext.ashift_changed_notify(self);
}

static void _event_key_swap(dt_iop_module_t *self)
{
  dt_iop_crop_params_t *p = self->params;
  p->ratio_d = -p->ratio_d;

  int iwd, iht;
  dt_dev_get_processed_size(&darktable.develop->full, &iwd, &iht);
  const gboolean horizontal = (iwd >= iht) == (p->ratio_d < 0);

  _aspect_apply(self, horizontal ? GRAB_HORIZONTAL : GRAB_VERTICAL);
  dt_control_queue_redraw_center();
}

static void _event_aspect_flip(GtkWidget *button, dt_iop_module_t *self)
{
  _event_key_swap(self);
  _commit_box(self, TRUE);
}

static gint _aspect_ratio_cmp(const dt_iop_crop_aspect_t *a,
                              const dt_iop_crop_aspect_t *b)
{
  // want most square at the end, and the most non-square at the beginning

  if((a->d == 0 || a->d == 1) && a->n == 0) return -1;

  const float ad = MAX(a->d, a->n);
  const float an = MIN(a->d, a->n);
  const float bd = MAX(b->d, b->n);
  const float bn = MIN(b->d, b->n);
  const float aratio = ad / an;
  const float bratio = bd / bn;

  if(aratio < bratio) return -1;

  const float prec = 0.0003f;
  if(fabsf(aratio - bratio) < prec) return 0;

  return 1;
}

static gchar *_aspect_format(gchar *original,
                             const int adim,
                             const int bdim)
{
  // Special ratios:  freehand, original image
  if(bdim == 0)
    return g_strdup(original);
  else
    return g_strdup_printf("%s  %4.2f", original, (float)adim / (float)bdim);
}

static void _crop_handle_flip(dt_iop_module_t *self, const dt_image_orientation_t mode)
{
  dt_iop_crop_params_t *p = self ? self->params : NULL;
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!p) return;

  if(g && g->split_count > 0)
  {
    for(int i = 0; i < g->split_count; i++)
    {
      dt_crop_split_box_t *b = &g->split_boxes[i];
      float x0 = b->x, y0 = b->y, x1 = b->x + b->w, y1 = b->y + b->h;
      if(mode == ORIENTATION_FLIP_HORIZONTALLY)      { const float t = x0; x0 = 1.f - x1; x1 = 1.f - t; }
      else if(mode == ORIENTATION_FLIP_VERTICALLY)   { const float t = y0; y0 = 1.f - y1; y1 = 1.f - t; }
      else if(mode == ORIENTATION_ROTATE_CW_90_DEG)  { const float ox = x0, oy = y0, ox1 = x1; x0 = 1.f - y1; y1 = ox1; x1 = 1.f - oy; y0 = ox; }
      else if(mode == ORIENTATION_ROTATE_CCW_90_DEG) { const float ox = x0; x0 = y0; y0 = 1.f - x1; x1 = y1; y1 = 1.f - ox; }
      b->x = CLAMP(x0, 0.f, 1.f - MIN_CROP_SIZE);
      b->y = CLAMP(y0, 0.f, 1.f - MIN_CROP_SIZE);
      b->w = CLAMP(x1 - b->x, MIN_CROP_SIZE, 1.f - b->x);
      b->h = CLAMP(y1 - b->y, MIN_CROP_SIZE, 1.f - b->y);
    }
    g->has_learned_step = FALSE;
  }

  if(p->cx == 0.f && p->cy == 0.f && p->cw == 1.f && p->ch == 1.f)
  {
    dt_control_queue_redraw_center();
    return;
  }

  const float ocx = p->cx;
  const float ocy = p->cy;
  if(mode == ORIENTATION_FLIP_HORIZONTALLY)      {p->cx = 1.f-p->cw; p->cw = 1.f-ocx;}
  else if(mode == ORIENTATION_FLIP_VERTICALLY)   {p->cy = 1.f-p->ch; p->ch = 1.f-ocy;}
  else if(mode == ORIENTATION_ROTATE_CW_90_DEG)  {p->cx = 1.f-p->ch; p->ch = p->cw;     p->cw = 1.f-p->cy; p->cy = ocx;}
  else if(mode == ORIENTATION_ROTATE_CCW_90_DEG) {p->cx = p->cy;     p->cy = 1.f-p->cw; p->cw = p->ch;     p->ch = 1.f-ocx;}

  dt_iop_gui_update(self);
  dt_dev_add_history_item(darktable.develop, self, self->enabled);
}

/* ============================================================================
 * Unified Crop + Rotate + Perspective + Film-Strip Splitter Helpers
 * ========================================================================== */

static void _crop_ashift_changed_notify(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !self->dev || !self->dev->cropping_ext.ashift_module || !self->dev->cropping_ext.ashift_get)
    return;

  float rot = 0.0f, lv = 0.0f, lh = 0.0f, sh = 0.0f;
  gboolean auto_crop = TRUE;
  self->dev->cropping_ext.ashift_get(self->dev->cropping_ext.ashift_module, &rot, &lv, &lh, &sh, &auto_crop);

  g->ashift_syncing = TRUE;
  if(g->rot_slider)     dt_bauhaus_slider_set(g->rot_slider, rot);
  if(g->persp_v_slider) dt_bauhaus_slider_set(g->persp_v_slider, lv);
  if(g->persp_h_slider) dt_bauhaus_slider_set(g->persp_h_slider, lh);
  if(g->auto_crop_chk)  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->auto_crop_chk), auto_crop);
  g->ashift_syncing = FALSE;
}

static void _crop_orient_ccw_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_apply)
    self->dev->cropping_ext.flip_apply(self->dev->cropping_ext.flip_module, ORIENTATION_ROTATE_CCW_90_DEG);
}

static void _crop_orient_cw_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_apply)
    self->dev->cropping_ext.flip_apply(self->dev->cropping_ext.flip_module, ORIENTATION_ROTATE_CW_90_DEG);
}

static void _crop_flip_h_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_apply)
    self->dev->cropping_ext.flip_apply(self->dev->cropping_ext.flip_module, ORIENTATION_FLIP_HORIZONTALLY);
}

static void _crop_flip_v_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_apply)
    self->dev->cropping_ext.flip_apply(self->dev->cropping_ext.flip_module, ORIENTATION_FLIP_VERTICALLY);
}

static void _crop_transform_slider_changed(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->ashift_syncing || !self->dev
     || !self->dev->cropping_ext.ashift_module || !self->dev->cropping_ext.ashift_set)
    return;

  const float rot = dt_bauhaus_slider_get(g->rot_slider);
  const float lv  = dt_bauhaus_slider_get(g->persp_v_slider);
  const float lh  = dt_bauhaus_slider_get(g->persp_h_slider);
  const gboolean ac = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g->auto_crop_chk));
  self->dev->cropping_ext.ashift_set(self->dev->cropping_ext.ashift_module, rot, lv, lh, 0.0f, ac);
}

static void _crop_straighten_toggle_cb(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  g->straighten_tool_active = !g->straighten_tool_active;
  dt_bauhaus_widget_set_quad_active(g->rot_slider, g->straighten_tool_active);
  if(g->straighten_tool_active)
  {
    dt_iop_request_focus(self);
    dt_toast_log(_("drag a line across the horizon or film edge to straighten"));
  }
  dt_control_queue_redraw_center();
}

static void _crop_upright_level(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.ashift_module && self->dev->cropping_ext.ashift_auto_fit)
    self->dev->cropping_ext.ashift_auto_fit(self->dev->cropping_ext.ashift_module, 1);
}

static void _crop_upright_vertical(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.ashift_module && self->dev->cropping_ext.ashift_auto_fit)
    self->dev->cropping_ext.ashift_auto_fit(self->dev->cropping_ext.ashift_module, 2);
}

static void _crop_upright_full(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.ashift_module && self->dev->cropping_ext.ashift_auto_fit)
    self->dev->cropping_ext.ashift_auto_fit(self->dev->cropping_ext.ashift_module, 4);
}

static void _crop_upright_reset(GtkWidget *w, dt_iop_module_t *self)
{
  if(self->dev && self->dev->cropping_ext.ashift_module && self->dev->cropping_ext.ashift_auto_fit)
    self->dev->cropping_ext.ashift_auto_fit(self->dev->cropping_ext.ashift_module, 0);
}

/* --- Film-Strip Splitter Helpers --- */

/* Full-pipe canvas dimensions (matching darkroom.c's pzx/pzy & zoom_scale space) */
static void _split_get_canvas_size(const dt_iop_module_t *self, float *wd, float *ht)
{
  const dt_iop_crop_gui_data_t *g = self ? (const dt_iop_crop_gui_data_t *)self->gui_data : NULL;
  int procw = 0, proch = 0;
  if(self && self->dev && dt_dev_get_processed_size(&self->dev->full, &procw, &proch)
     && procw >= 1 && proch >= 1)
  {
    if(g && g->split_mode && g->preview_buf && g->preview_imgid == self->dev->image_storage.id
       && g->preview_w >= 32 && g->preview_h >= 32)
    {
      const float pr = (float)g->preview_w / (float)g->preview_h;
      const float fr = (float)procw / (float)proch;
      if(fabsf(pr - fr) > 0.06f * fmaxf(pr, fr))
      {
        *wd = (float)g->preview_w;
        *ht = (float)g->preview_h;
        return;
      }
    }
    *wd = (float)procw;
    *ht = (float)proch;
    return;
  }
  *wd = 1000.0f;
  *ht = 1000.0f;
  if(self && self->dev)
    dt_dev_get_preview_size(self->dev, wd, ht);
}

/* True full-pipe display scale & Darkroom viewport dimensions (independent of preview/proxy iscale) */
static void _split_get_screen_metrics(const dt_iop_module_t *self,
                                      float *wd, float *ht,
                                      float *true_scale,
                                      float *vp_w, float *vp_h)
{
  _split_get_canvas_size(self, wd, ht);
  *true_scale = 1.0f;
  *vp_w = 1600.0f;
  *vp_h = 1000.0f;
  if(self && self->dev)
  {
    dt_dev_viewport_t *port = &self->dev->full;
    if(port->width > 64)  *vp_w = (float)port->width;
    if(port->height > 64) *vp_h = (float)port->height;
    dt_dev_zoom_t zoom = DT_ZOOM_FIT;
    int closeup = 0;
    dt_dev_get_viewport_params(port, &zoom, &closeup, NULL, NULL);
    const float ts = dt_dev_get_zoom_scale(port, zoom, 1 << closeup, FALSE);
    if(ts > 1e-6f) *true_scale = ts;
  }
}

static void _split_get_aspect_ratio(const dt_iop_module_t *self,
                                    const dt_iop_crop_gui_data_t *g,
                                    const float img_wd,
                                    const float img_ht,
                                    float *out_ratio_wh)
{
  /* Physical (along_strip : cross_strip) frame proportions for each film format */
  static const int ratios[][2] = {
    { 0, 0 },   /* 0: freehand */
    { 3, 2 },   /* 1: 35mm full (36x24mm) */
    { 3, 4 },   /* 2: 35mm half (18x24mm) */
    { 65, 24 }, /* 3: XPan (65x24mm) */
    { 3, 4 },   /* 4: 120 6x4.5 (42x56mm along:cross) */
    { 1, 1 },   /* 5: 120 6x6 */
    { 7, 6 },   /* 6: 120 6x7 */
    { 3, 2 },   /* 7: 120 6x9 */
  };
  const int idx = CLAMP(g->split_aspect_idx, 0, (int)(sizeof(ratios) / sizeof(ratios[0])) - 1);
  if(ratios[idx][0] == 0)
  {
    *out_ratio_wh = 0.0f;
    return;
  }
  float along_over_cross = (float)ratios[idx][0] / (float)ratios[idx][1];
  if(g->split_aspect_portrait && ratios[idx][0] != ratios[idx][1])
    along_over_cross = 1.0f / along_over_cross;

  /* Convert physical strip orientation to image W/H pixel ratio */
  *out_ratio_wh = (img_wd >= img_ht) ? along_over_cross : (1.0f / along_over_cross);
}

static void _split_apply_aspect_to_box(const dt_iop_module_t *self,
                                       const dt_iop_crop_gui_data_t *g,
                                       dt_crop_split_box_t *b,
                                       const _grab_region_t grab,
                                       const float img_wd,
                                       const float img_ht)
{
  float r = 0.0f;
  _split_get_aspect_ratio(self, g, img_wd, img_ht, &r);
  if(r <= 0.0f || img_wd <= 1.0f || img_ht <= 1.0f) return;

  const float px_w = b->w * img_wd;
  const float px_h = b->h * img_ht;
  float new_w = b->w, new_h = b->h;

  if(grab == GRAB_TOP || grab == GRAB_BOTTOM)
    new_w = (px_h * r) / img_wd;
  else if(grab == GRAB_LEFT || grab == GRAB_RIGHT)
    new_h = (px_w / r) / img_ht;
  else
  {
    /* corners or initial drag: fit within current bounds */
    if(px_w / fmaxf(px_h, 1.0f) > r)
      new_w = (px_h * r) / img_wd;
    else
      new_h = (px_w / r) / img_ht;
  }

  if(new_w > 1.0f) { new_w = 1.0f; new_h = (img_wd / r) / img_ht; }
  if(new_h > 1.0f) { new_h = 1.0f; new_w = (img_ht * r) / img_wd; }
  new_w = CLAMP(new_w, MIN_CROP_SIZE, 1.0f);
  new_h = CLAMP(new_h, MIN_CROP_SIZE, 1.0f);

  if(grab & GRAB_LEFT) b->x = CLAMP(b->x + b->w - new_w, 0.0f, 1.0f - new_w);
  if(grab & GRAB_TOP)  b->y = CLAMP(b->y + b->h - new_h, 0.0f, 1.0f - new_h);
  b->w = new_w;
  b->h = new_h;
  b->x = CLAMP(b->x, 0.0f, 1.0f - b->w);
  b->y = CLAMP(b->y, 0.0f, 1.0f - b->h);
}

/* Anchor cross-strip dimension (film width) when changing format or flipping landscape<->portrait,
 * preventing monotonic box shrinkage on repeated orientation flips. */
static void _split_apply_format_preset_to_box(const dt_iop_module_t *self,
                                              const dt_iop_crop_gui_data_t *g,
                                              dt_crop_split_box_t *b,
                                              const float img_wd,
                                              const float img_ht)
{
  float r = 0.0f;
  _split_get_aspect_ratio(self, g, img_wd, img_ht, &r);
  if(r <= 0.0f || img_wd <= 1.0f || img_ht <= 1.0f) return;

  const float cx = b->x + 0.5f * b->w;
  const float cy = b->y + 0.5f * b->h;
  float new_w = b->w;
  float new_h = b->h;

  if(img_wd >= img_ht)
  {
    new_h = CLAMP(b->h, MIN_CROP_SIZE, 1.0f);
    new_w = (new_h * img_ht * r) / img_wd;
    if(new_w > 1.0f)
    {
      new_w = 1.0f;
      new_h = (img_wd / r) / img_ht;
    }
  }
  else
  {
    new_w = CLAMP(b->w, MIN_CROP_SIZE, 1.0f);
    new_h = (new_w * img_wd / r) / img_ht;
    if(new_h > 1.0f)
    {
      new_h = 1.0f;
      new_w = (img_ht * r) / img_wd;
    }
  }

  b->w = CLAMP(new_w, MIN_CROP_SIZE, 1.0f);
  b->h = CLAMP(new_h, MIN_CROP_SIZE, 1.0f);
  b->x = CLAMP(cx - 0.5f * b->w, 0.0f, 1.0f - b->w);
  b->y = CLAMP(cy - 0.5f * b->h, 0.0f, 1.0f - b->h);
}

static void _split_propagate_size(dt_iop_crop_gui_data_t *g, const int ref_idx)
{
  if(!g->split_link_size || ref_idx < 0 || ref_idx >= g->split_count) return;
  const float tw = g->split_boxes[ref_idx].w;
  const float th = g->split_boxes[ref_idx].h;
  for(int i = 0; i < g->split_count; i++)
  {
    if(i == ref_idx) continue;
    const float cx = g->split_boxes[i].x + 0.5f * g->split_boxes[i].w;
    const float cy = g->split_boxes[i].y + 0.5f * g->split_boxes[i].h;
    g->split_boxes[i].w = tw;
    g->split_boxes[i].h = th;
    g->split_boxes[i].x = CLAMP(cx - 0.5f * tw, 0.0f, 1.0f - tw);
    g->split_boxes[i].y = CLAMP(cy - 0.5f * th, 0.0f, 1.0f - th);
    g->split_boxes[i].dirty = TRUE;
  }
}

static int _rot_deg_to_combo_idx(const int rot_deg)
{
  const int r = ((rot_deg % 360) + 360) % 360;
  if(r == 270) return 1; /* left 90 */
  if(r == 90)  return 2; /* right 90 */
  if(r == 180) return 3; /* 180 */
  return 0;
}

static int _combo_idx_to_rot_deg(const int idx)
{
  if(idx == 1) return 270;
  if(idx == 2) return 90;
  if(idx == 3) return 180;
  return 0;
}

static const char *_rot_deg_short_label(const int rot_deg)
{
  const int r = ((rot_deg % 360) + 360) % 360;
  if(r == 270) return _("left 90°");
  if(r == 90)  return _("right 90°");
  if(r == 180) return "180°";
  return "0°";
}

static void _split_sync_rot_combo(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !g->split_rot_combo) return;
  const gboolean has_sel = (g->split_sel >= 0 && g->split_sel < g->split_count);
  const int deg = has_sel ? g->split_boxes[g->split_sel].rot_deg : 0;
  g->split_rot_syncing = TRUE;
  dt_bauhaus_combobox_set(g->split_rot_combo, _rot_deg_to_combo_idx(deg));
  gtk_widget_set_sensitive(g->split_rot_combo, has_sel);
  g->split_rot_syncing = FALSE;
}

static void _split_update_status(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;

  _split_sync_rot_combo(self);

  if(g->split_exec_btn)
    gtk_widget_set_sensitive(g->split_exec_btn,
                             g->split_count >= 1 || (g->split_loaded_from_sequence && g->split_seq_modified));
}

static void _split_aspect_changed(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  g->split_aspect_idx = dt_bauhaus_combobox_get(w);
  if(!g->split_aspect_syncing)
    g->split_format_user_set = TRUE;
  if(g->split_count > 0 && !g->split_aspect_syncing)
  {
    float wd = 1.0f, ht = 1.0f;
    _split_get_canvas_size(self, &wd, &ht);
    const int ref = (g->split_sel >= 0 && g->split_sel < g->split_count) ? g->split_sel : 0;
    _split_apply_format_preset_to_box(self, g, &g->split_boxes[ref], wd, ht);
    g->split_boxes[ref].dirty = TRUE;
    _split_propagate_size(g, ref);
    if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
    _split_update_status(self);
    dt_control_queue_redraw_center();
  }
}

static void _split_aspect_flip_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  g->split_format_user_set = TRUE;
  g->split_aspect_portrait = !g->split_aspect_portrait;
  dt_bauhaus_widget_set_quad_active(g->split_aspect, g->split_aspect_portrait);
  _split_aspect_changed(g->split_aspect, self);
}

static void _split_rot_combo_changed(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->split_rot_syncing || g->split_sel < 0 || g->split_sel >= g->split_count) return;
  g->split_boxes[g->split_sel].rot_deg = _combo_idx_to_rot_deg(dt_bauhaus_combobox_get(w));
  g->split_boxes[g->split_sel].dirty = TRUE;
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  _split_update_status(self);
  dt_control_queue_redraw_center();
}

static void _split_rot_reset_quad_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->split_sel < 0 || g->split_sel >= g->split_count) return;
  g->split_boxes[g->split_sel].rot_deg = 0;
  g->split_boxes[g->split_sel].dirty = TRUE;
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  _split_update_status(self);
  dt_control_queue_redraw_center();
}

static void _split_link_toggled(GtkToggleButton *btn, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(g) g->split_link_size = gtk_toggle_button_get_active(btn);
}

static void _split_auto_dmax_toggled(GtkToggleButton *btn, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(g)
  {
    g->split_auto_dmax = gtk_toggle_button_get_active(btn);
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_dmax", g->split_auto_dmax);
  }
}

static void _split_auto_wb_high_toggled(GtkToggleButton *btn, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(g)
  {
    g->split_auto_wb_high = gtk_toggle_button_get_active(btn);
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_wb_high", g->split_auto_wb_high);
  }
}

static void _split_auto_offset_toggled(GtkToggleButton *btn, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(g)
  {
    g->split_auto_offset = gtk_toggle_button_get_active(btn);
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_offset", g->split_auto_offset);
  }
}

static void _split_learn_pitch_from_anchor(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->split_count < 2) return;

  float wd = 1000.0f, ht = 300.0f;
  _split_get_canvas_size(self, &wd, &ht);
  const gboolean horiz = (wd >= ht);
  const dt_crop_split_box_t *b0 = &g->split_boxes[0];
  const dt_crop_split_box_t *b1 = &g->split_boxes[1];
  const float box_len = horiz ? b0->w : b0->h;
  const float p0 = horiz ? b0->x : b0->y;
  const float p1 = horiz ? b1->x : b1->y;
  const float c0 = horiz ? b0->y : b0->x;
  const float c1 = horiz ? b1->y : b1->x;
  const float dist = fabsf(p1 - p0);
  if(dist < 0.55f * box_len) return;

  const int steps = MAX(1, (int)roundf(dist / fmaxf(1.04f * box_len, 1e-4f)));
  const float cand_p = dist / (float)steps;
  if(cand_p >= 0.72f * box_len && cand_p <= 1.65f * box_len)
  {
    g->split_pitch = cand_p;
    const float sgn = (p1 >= p0) ? 1.0f : -1.0f;
    g->split_cross_delta = ((c1 - c0) / (float)steps) * sgn;
    g->split_step_x = horiz ? (sgn * cand_p) : g->split_cross_delta;
    g->split_step_y = horiz ? g->split_cross_delta : (sgn * cand_p);
    g->has_learned_step = TRUE;
  }
}

static void _split_clone_next_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !g->split_mode) return;
  if(g->split_count >= DT_SPLIT_MAX_FRAMES)
  {
    dt_toast_log(_("maximum %d frames reached"), DT_SPLIT_MAX_FRAMES);
    return;
  }

  float wd = 1000.0f, ht = 300.0f;
  _split_get_canvas_size(self, &wd, &ht);
  const gboolean horiz = (wd >= ht);

  if(g->split_count == 0)
  {
    dt_crop_split_box_t nb = { 0 };
    if(horiz)
    {
      nb.y = 0.06f;
      nb.h = 0.88f;
      nb.w = fminf(0.32f, (nb.h * ht * 1.5f) / fmaxf(wd, 1.0f));
      nb.x = 0.02f;
    }
    else
    {
      nb.x = 0.06f;
      nb.w = 0.88f;
      nb.h = fminf(0.32f, (nb.w * wd * 1.5f) / fmaxf(ht, 1.0f));
      nb.y = 0.02f;
    }
    _split_apply_aspect_to_box(self, g, &nb, horiz ? GRAB_VERTICAL : GRAB_HORIZONTAL, wd, ht);
    nb.rot_deg = 0;
    nb.source_imgid = NO_IMGID;
    nb.dirty = TRUE;
    g->split_boxes[g->split_count] = nb;
    g->split_sel = g->split_count;
    g->split_count++;
    if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
    _split_update_status(self);
    dt_control_queue_redraw_center();
    return;
  }

  if(!g->has_learned_step && g->split_count >= 2)
    _split_learn_pitch_from_anchor(self);

  const dt_crop_split_box_t *anchor = &g->split_boxes[0];
  const dt_crop_split_box_t *ref = (g->split_sel >= 0 && g->split_sel < g->split_count)
    ? &g->split_boxes[g->split_sel]
    : &g->split_boxes[g->split_count - 1];

  const float box_len   = horiz ? ref->w : ref->h;
  const float cross_len = horiz ? ref->h : ref->w;
  const float a_pos     = horiz ? anchor->x : anchor->y;
  const float a_cross   = horiz ? anchor->y : anchor->x;
  const float P = (g->has_learned_step && g->split_pitch >= 0.70f * box_len)
    ? g->split_pitch
    : (box_len + (horiz ? (0.045f * cross_len * ht / fmaxf(wd, 1.0f))
                        : (0.045f * cross_len * wd / fmaxf(ht, 1.0f))));
  const float cd = g->has_learned_step ? g->split_cross_delta : 0.0f;

  /* Follow current direction relative to Box 0 first; when that end is full, wrap cleanly to opposite side of Box 0 */
  int dir = 1;
  if(g->split_sel >= 1 && g->split_sel < g->split_count)
  {
    const float sel_pos = horiz ? g->split_boxes[g->split_sel].x : g->split_boxes[g->split_sel].y;
    if(sel_pos < a_pos - 0.10f * box_len) dir = -1;
  }
  else if(g->has_learned_step)
  {
    const float step_along = horiz ? g->split_step_x : g->split_step_y;
    if(step_along < 0.0f) dir = -1;
  }

  gboolean placed = FALSE;
  dt_crop_split_box_t nb = *ref;

  for(int pass = 0; pass < 2 && !placed; pass++)
  {
    const float sgn = (float)((pass == 0) ? dir : -dir);
    for(int m = 1; m <= DT_SPLIT_MAX_FRAMES; m++)
    {
      float cand_pos = a_pos + sgn * (float)m * P;
      if(m >= 2)
      {
        const float prev_exp = a_pos + sgn * (float)(m - 1) * P;
        float best_d = 0.35f * box_len;
        for(int i = 0; i < g->split_count; i++)
        {
          const float pi = horiz ? g->split_boxes[i].x : g->split_boxes[i].y;
          const float d = fabsf(pi - prev_exp);
          if(d < best_d)
          {
            best_d = d;
            cand_pos = pi + sgn * P;
          }
        }
      }

      if(cand_pos < -0.10f * box_len || cand_pos + box_len > 1.0f + 0.10f * box_len)
        break;
      const float clamped_pos = CLAMP(cand_pos, 0.0f, 1.0f - box_len);
      if(fabsf(clamped_pos - cand_pos) > 0.14f * box_len)
        break;

      gboolean occ = FALSE;
      for(int i = 0; i < g->split_count; i++)
      {
        const float pi = horiz ? g->split_boxes[i].x : g->split_boxes[i].y;
        if(fabsf(pi - clamped_pos) < 0.55f * box_len)
        {
          occ = TRUE;
          break;
        }
      }
      if(!occ)
      {
        const float clamped_cross = CLAMP(a_cross + sgn * (float)m * cd, 0.0f, 1.0f - cross_len);
        if(horiz)
        {
          nb.x = clamped_pos;
          nb.y = clamped_cross;
        }
        else
        {
          nb.x = clamped_cross;
          nb.y = clamped_pos;
        }
        placed = TRUE;
        break;
      }
    }
  }

  if(!placed)
  {
    dt_toast_log(_("all frame positions along this strip are already filled"));
    return;
  }

  nb.source_imgid = NO_IMGID;
  nb.dirty = TRUE;
  g->split_boxes[g->split_count] = nb;
  g->split_sel = g->split_count;
  g->split_count++;
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  _split_update_status(self);
  dt_control_queue_redraw_center();
}

static void _split_delete_box_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->split_sel < 0 || g->split_sel >= g->split_count) return;
  g->split_pending_create = FALSE;
  g->split_creating = FALSE;
  g->split_grab = GRAB_NONE;
  g->split_hover_idx = -1;
  g->split_hover_grab = GRAB_NONE;
  for(int i = g->split_sel; i < g->split_count - 1; i++)
    g->split_boxes[i] = g->split_boxes[i + 1];
  g->split_count--;
  if(g->split_sel >= g->split_count) g->split_sel = g->split_count - 1;
  if(g->split_count < 2)
  {
    g->has_learned_step = FALSE;
    g->split_pitch = 0.0f;
    g->split_cross_delta = 0.0f;
  }
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  _split_update_status(self);
  dt_control_queue_redraw_center();
}

static gboolean _crop_split_delete_selected_box(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !dt_iop_has_focus(self) || !g->split_mode)
    return FALSE;
  if(g->split_sel >= 0 && g->split_sel < g->split_count)
    _split_delete_box_clicked(NULL, self);
  /* Always consume Backspace/Delete while in split_mode so we never jump to previous image */
  return TRUE;
}

static void _split_execute_clicked(GtkWidget *w, dt_iop_module_t *self);

static gboolean _crop_split_confirm_execute(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !self->expanded || !dt_iop_has_focus(self) || !g->split_mode)
    return FALSE;
  if(g->split_count < 1 && !(g->split_loaded_from_sequence && g->split_seq_modified))
    return FALSE;
  if(g->split_creating || g->split_pending_create || g->split_grab != GRAB_NONE
     || (darktable.control && darktable.control->button_down))
    return FALSE;
  _split_execute_clicked(NULL, self);
  return TRUE;
}

static void _split_clear_all_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  g->split_count = 0;
  g->split_sel = -1;
  g->has_learned_step = FALSE;
  g->split_pitch = 0.0f;
  g->split_cross_delta = 0.0f;
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  _split_update_status(self);
  dt_control_queue_redraw_center();
}

static int _cmp_float_asc(const void *a, const void *b)
{
  const float fa = *(const float *)a, fb = *(const float *)b;
  return (fa < fb) ? -1 : (fa > fb ? 1 : 0);
}

typedef struct _split_col_stat_t
{
  float span;
  float med;
} _split_col_stat_t;

static int _cmp_col_stat_span(const void *a, const void *b)
{
  const float sa = ((const _split_col_stat_t *)a)->span;
  const float sb = ((const _split_col_stat_t *)b)->span;
  return (sa < sb) ? -1 : (sa > sb ? 1 : 0);
}

/* Multi-format + blank-slot-tolerant periodic comb strip analyzer
 * - Supports both un-inverted negative (color mask / B&W) and upstream-inverted positive / slide film strips.
 * - Classifies 135 vs 120 gauge and selects best matching format when auto_select_format=TRUE.
 * - Prevents oversized formats from overhanging strip ends or swallowing inter-frame gaps in box wings. */
static void _split_analyze_strip(dt_iop_module_t *self,
                                 const gboolean apply_boxes,
                                 const gboolean auto_select_format)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;

  dt_iop_gui_enter_critical_section(self);
  const dt_imgid_t curr_id = self->dev ? self->dev->image_storage.id : NO_IMGID;
  const int pw = g->preview_w;
  const int ph = g->preview_h;
  const dt_imgid_t p_imgid = g->preview_imgid;
  const gboolean inv_up = g->preview_inverted_upstream;
  const size_t nfloats = (size_t)pw * ph * 4;
  float *buf = NULL;
  if(g->preview_buf && dt_is_valid_imgid(curr_id) && p_imgid == curr_id && pw >= 32 && ph >= 32)
  {
    buf = (float *)malloc(nfloats * sizeof(float));
    if(buf) memcpy(buf, g->preview_buf, nfloats * sizeof(float));
  }
  dt_iop_gui_leave_critical_section(self);

  if(!buf)
  {
    if(apply_boxes && self->dev)
    {
      g->split_pending_autodetect = TRUE;
      if(!self->enabled && self->off)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(self->off), TRUE);
      DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_PREVIEW_PIPE_FINISHED, _event_preview_updated_callback);
      dt_dev_invalidate_preview(self->dev);
    }
    return;
  }

  float cw_chk = 0.0f, ch_chk = 0.0f;
  _split_get_canvas_size(self, &cw_chk, &ch_chk);
  if(ch_chk >= 1.0f && fabsf((float)pw / (float)ph - cw_chk / ch_chk) > 0.08f * fmaxf(cw_chk / ch_chk, 1.0f))
  {
    free(buf);
    if(apply_boxes && self->dev)
    {
      g->split_pending_autodetect = TRUE;
      DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_PREVIEW_PIPE_FINISHED, _event_preview_updated_callback);
      dt_dev_invalidate_preview(self->dev);
    }
    return;
  }

  const gboolean horiz = (pw >= ph);
  const int L = horiz ? pw : ph;
  const int T = horiz ? ph : pw;

  /* 0. Estimate film-base transmittance Dmin_est[3] & classify positive vs negative polarity */
  float dmin_est[3] = { 0.45f, 0.22f, 0.14f };
  {
    float *samp = (float *)malloc((size_t)(3 * 6144) * sizeof(float));
    int scnt[3] = { 0, 0, 0 };
    if(samp)
    {
      const int l0c = (int)(0.04f * L), l1c = (int)(0.96f * L);
      const int t0c = (int)(0.28f * T), t1c = (int)(0.72f * T);
      const int sl = MAX(1, (l1c - l0c) / 128), st = MAX(1, (t1c - t0c) / 48);
      for(int t = t0c; t < t1c; t += st)
      {
        for(int l = l0c; l < l1c; l += sl)
        {
          const float *px = buf + ((size_t)(horiz ? t : l) * pw + (horiz ? l : t)) * 4;
          const float vmax = fmaxf(px[0], fmaxf(px[1], px[2]));
          const float vmin = fminf(px[0], fminf(px[1], px[2]));
          if(vmax <= 0.0025f || (vmin >= 0.88f && px[2] >= 0.75f * px[0])) continue;
          for(int c = 0; c < 3; c++)
            if(scnt[c] < 6144) samp[c * 6144 + scnt[c]++] = CLAMP(px[c], 1e-4f, 1.20f);
        }
      }
      for(int c = 0; c < 3; c++)
      {
        if(scnt[c] >= 16)
        {
          qsort(samp + c * 6144, (size_t)scnt[c], sizeof(float), _cmp_float_asc);
          dmin_est[c] = samp[c * 6144 + (int)(0.99f * (scnt[c] - 1))];
        }
      }
      free(samp);
    }
  }

  gboolean is_positive = inv_up;
  if(!is_positive)
  {
    const gboolean is_color_mask = (dmin_est[0] > 1.28f * dmin_est[2] && dmin_est[0] > 0.16f);
    if(!is_color_mask)
    {
      float col_hi[180];
      _split_col_stat_t col_stats[180];
      int n_col = 0;
      const int l0s = (int)(0.06f * L), l1s = (int)(0.94f * L);
      const int ls_step = MAX(1, (l1s - l0s) / 180);
      const int t0s = (int)(0.22f * T), t1s = (int)(0.78f * T);
      const int ts_step = MAX(1, (t1s - t0s) / 24);
      for(int l = l0s; l < l1s && n_col < 180; l += ls_step)
      {
        float vs[32];
        int vc = 0;
        for(int t = t0s; t < t1s && vc < 32; t += ts_step)
        {
          const float *px = buf + ((size_t)(horiz ? t : l) * pw + (horiz ? l : t)) * 4;
          vs[vc++] = fmaxf(px[0], fmaxf(px[1], px[2]));
        }
        if(vc >= 4)
        {
          qsort(vs, (size_t)vc, sizeof(float), _cmp_float_asc);
          col_hi[n_col] = vs[CLAMP((int)(0.85f * (vc - 1)), 0, vc - 1)];
          col_stats[n_col].span = vs[CLAMP((int)(0.88f * (vc - 1)), 0, vc - 1)]
                                - vs[CLAMP((int)(0.12f * (vc - 1)), 0, vc - 1)];
          col_stats[n_col].med = vs[vc / 2];
          n_col++;
        }
      }
      if(n_col >= 16)
      {
        qsort(col_hi, (size_t)n_col, sizeof(float), _cmp_float_asc);
        qsort(col_stats, (size_t)n_col, sizeof(_split_col_stat_t), _cmp_col_stat_span);
        const int n_uni = MAX(3, (int)(0.08f * n_col));
        float uni_meds[32];
        const int n_u = MIN(n_uni, 32);
        for(int i = 0; i < n_u; i++) uni_meds[i] = col_stats[i].med;
        qsort(uni_meds, (size_t)n_u, sizeof(float), _cmp_float_asc);
        const float gap_med = uni_meds[n_u / 2];
        const float p90_all = col_hi[CLAMP((int)(0.90f * (n_col - 1)), 0, n_col - 1)];
        if(gap_med < 0.28f * fmaxf(p90_all, 0.10f) && gap_med < 0.12f)
          is_positive = TRUE;
      }
    }
  }

  float pos_dark_thr = 0.030f;
  if(is_positive)
  {
    float *all_v = (float *)malloc((size_t)3200 * sizeof(float));
    int n_av = 0;
    if(all_v)
    {
      const int l0a = (int)(0.05f * L), l1a = (int)(0.95f * L);
      const int t0a = (int)(0.25f * T), t1a = (int)(0.75f * T);
      const int sla = MAX(1, (l1a - l0a) / 180), sta = MAX(1, (t1a - t0a) / 16);
      for(int l = l0a; l < l1a; l += sla)
      {
        for(int t = t0a; t < t1a; t += sta)
        {
          if(n_av >= 3200) break;
          const float *px = buf + ((size_t)(horiz ? t : l) * pw + (horiz ? l : t)) * 4;
          all_v[n_av++] = fmaxf(px[0], fmaxf(px[1], px[2]));
        }
      }
      if(n_av >= 16)
      {
        qsort(all_v, (size_t)n_av, sizeof(float), _cmp_float_asc);
        const float p02 = all_v[CLAMP((int)(0.02f * (n_av - 1)), 0, n_av - 1)];
        const float p75 = all_v[CLAMP((int)(0.75f * (n_av - 1)), 0, n_av - 1)];
        pos_dark_thr = CLAMP(p02 + 0.032f * fmaxf(p75 - p02, 0.15f), 0.020f, 0.062f);
      }
      free(all_v);
    }
  }

  /* 1. Cross-strip active film band [t0, t1] with sprocket-hole & border fence detection */
  float *row_sig75_raw = (float *)calloc((size_t)T, sizeof(float));
  float *row_sig75     = (float *)calloc((size_t)T, sizeof(float));
  float *row_hole_raw  = (float *)calloc((size_t)T, sizeof(float));
  float *row_dark_raw  = (float *)calloc((size_t)T, sizeof(float));
  float *row_exp_raw   = (float *)calloc((size_t)T, sizeof(float));
  float *row_hole_sm   = (float *)calloc((size_t)T, sizeof(float));
  float *row_dark_sm   = (float *)calloc((size_t)T, sizeof(float));
  float *row_exp_sm    = (float *)calloc((size_t)T, sizeof(float));
  float *row_p05_min   = (float *)calloc((size_t)T, sizeof(float));
  int   *row_alt_raw   = (int *)calloc((size_t)T, sizeof(int));
  gboolean *t_clear    = (gboolean *)calloc((size_t)T, sizeof(gboolean));
  float row_vals[320];
  float row_mins[320];
  const int l_s0 = (int)(0.05f * L), l_s1 = (int)(0.95f * L);
  const int step_l = MAX(1, (l_s1 - l_s0) / 300);
  const float b_hole_thr = fmaxf(1.38f * dmin_est[2], 0.25f);
  const float pos_bright_thr = fmaxf(0.32f, pos_dark_thr * 4.0f);
  for(int t = 0; t < T; t++)
  {
    double sum_max = 0.0, sum_min = 0.0;
    int cnt = 0, dark_cnt = 0, hole_cnt = 0, exp_cnt = 0, vcnt = 0, mcnt = 0;
    int alt_cnt = 0, last_state = 0;
    for(int l = l_s0; l < l_s1; l += step_l)
    {
      const int x = horiz ? l : t;
      const int y = horiz ? t : l;
      const float *px = buf + ((size_t)y * pw + x) * 4;
      const float vmax = fmaxf(px[0], fmaxf(px[1], px[2]));
      const float vmin = fminf(px[0], fminf(px[1], px[2]));
      sum_max += vmax;
      sum_min += vmin;
      if(mcnt < 320) row_mins[mcnt++] = vmin;
      cnt++;
      if(is_positive)
      {
        const gboolean is_dark = (vmax <= pos_dark_thr);
        const gboolean is_bright = (vmin >= pos_bright_thr);
        if(is_dark)
        {
          dark_cnt++;
          if(last_state == 1) alt_cnt++;
          last_state = -1;
        }
        else if(is_bright)
        {
          hole_cnt++;
          if(last_state == -1) alt_cnt++;
          last_state = 1;
        }
        const float val = fminf(fmaxf(0.0f, vmax - 0.5f * pos_dark_thr) * 2.0f, 2.2f);
        if(vmax > pos_dark_thr * 1.30f) exp_cnt++;
        if(vcnt < 320) row_vals[vcnt++] = val;
      }
      else
      {
        const gboolean is_dark = (vmax < 0.0025f);
        const gboolean is_hole = (vmin > 0.880f)
          || (vmin > 0.30f && px[2] >= 0.68f * px[0] && px[2] > b_hole_thr);
        if(is_dark)
        {
          dark_cnt++;
          if(last_state == 1) alt_cnt++;
          last_state = -1;
        }
        else if(is_hole)
        {
          hole_cnt++;
          if(last_state == -1) alt_cnt++;
          last_state = 1;
        }
        else
        {
          float val = 0.0f;
          for(int c = 0; c < 3; c++)
          {
            const float d = fmaxf(0.0f, log10f(fmaxf(dmin_est[c], 0.04f) / fmaxf(px[c], 1e-4f)));
            if(d > val) val = d;
          }
          val = fminf(val, 2.2f);
          if(val >= 0.070f) exp_cnt++;
          if(vcnt < 320) row_vals[vcnt++] = val;
        }
      }
    }
    if(mcnt > 0)
    {
      qsort(row_mins, (size_t)mcnt, sizeof(float), _cmp_float_asc);
      row_p05_min[t] = row_mins[CLAMP((int)(0.05f * (mcnt - 1)), 0, mcnt - 1)];
    }
    row_alt_raw[t] = alt_cnt;
    if(cnt > 0)
    {
      row_hole_raw[t] = (float)hole_cnt / (float)cnt;
      row_dark_raw[t] = (float)dark_cnt / (float)cnt;
      row_exp_raw[t]  = (float)exp_cnt  / (float)cnt;
      const float mean_max = (float)(sum_max / cnt);
      const float mean_min = (float)(sum_min / cnt);
      gboolean ok_r = FALSE;
      if(is_positive)
      {
        const gboolean is_perf_row = (row_dark_raw[t] >= 0.22f && row_hole_raw[t] >= 0.10f && alt_cnt >= 10);
        ok_r = (vcnt >= 8 && !is_perf_row && row_dark_raw[t] < 0.56f && row_p05_min[t] < 0.85f);
      }
      else
      {
        ok_r = (vcnt >= 8 && mean_max >= 0.005f && mean_min <= 0.900f
                && row_hole_raw[t] <= 0.055f && row_dark_raw[t] <= 0.22f);
      }
      t_clear[t] = ok_r;
      if(ok_r && vcnt > 0)
      {
        qsort(row_vals, (size_t)vcnt, sizeof(float), _cmp_float_asc);
        row_sig75_raw[t] = row_vals[CLAMP((int)(0.75f * (vcnt - 1)), 0, vcnt - 1)];
      }
    }
  }

  const int rad_t = MAX(1, T / 180);
  for(int t = 0; t < T; t++)
  {
    double sd = 0.0, sh = 0.0, sk = 0.0, se = 0.0;
    int c = 0;
    const int a = MAX(0, t - rad_t), b = MIN(T - 1, t + rad_t);
    for(int k = a; k <= b; k++)
    {
      sd += row_sig75_raw[k];
      sh += row_hole_raw[k];
      sk += row_dark_raw[k];
      se += row_exp_raw[k];
      c++;
    }
    if(c > 0)
    {
      row_sig75[t]   = t_clear[t] ? (float)(sd / c) : 0.0f;
      row_hole_sm[t] = (float)(sh / c);
      row_dark_sm[t] = (float)(sk / c);
      row_exp_sm[t]  = (float)(se / c);
    }
  }
  free(row_sig75_raw);
  free(row_hole_raw);
  free(row_dark_raw);
  free(row_exp_raw);

  /* Compute center-band baseline hole fraction so non-sprocket negative film never false-triggers */
  float center_hole_base = 0.0f;
  {
    double sum_ch = 0.0;
    int cnt_ch = 0;
    const int tc0 = (int)(0.32f * T), tc1 = (int)(0.68f * T);
    for(int t = tc0; t < tc1; t++)
    {
      sum_ch += row_hole_sm[t];
      cnt_ch++;
    }
    if(cnt_ch > 0) center_hole_base = (float)(sum_ch / cnt_ch);
  }

  /* Detect outer perforation / plastic-holder fences scanning outward from strip center */
  int t_fence_top = 0, t_fence_bot = T;
  const int t_mid = T / 2;
  const int fence_lim_top = (int)(0.34f * T);
  const int fence_lim_bot = (int)(0.66f * T);
  for(int t = t_mid; t >= 0; t--)
  {
    if(t <= fence_lim_top)
    {
      if(is_positive)
      {
        const gboolean is_perf = (row_dark_sm[t] >= 0.22f && row_hole_sm[t] >= 0.10f && row_alt_raw[t] >= 10);
        if(!t_clear[t] || is_perf || row_dark_sm[t] >= 0.56f || row_p05_min[t] >= 0.85f)
        {
          t_fence_top = t + 1;
          break;
        }
      }
      else
      {
        const float net_hole = fmaxf(0.0f, row_hole_sm[t] - center_hole_base);
        if(net_hole >= 0.065f || row_dark_sm[t] >= 0.24f)
        {
          t_fence_top = t + 1;
          break;
        }
      }
    }
  }
  for(int t = t_mid; t < T; t++)
  {
    if(t >= fence_lim_bot)
    {
      if(is_positive)
      {
        const gboolean is_perf = (row_dark_sm[t] >= 0.22f && row_hole_sm[t] >= 0.10f && row_alt_raw[t] >= 10);
        if(!t_clear[t] || is_perf || row_dark_sm[t] >= 0.56f || row_p05_min[t] >= 0.85f)
        {
          t_fence_bot = t;
          break;
        }
      }
      else
      {
        const float net_hole = fmaxf(0.0f, row_hole_sm[t] - center_hole_base);
        if(net_hole >= 0.065f || row_dark_sm[t] >= 0.24f)
        {
          t_fence_bot = t;
          break;
        }
      }
    }
  }

  float *rtmp = (float *)malloc((size_t)T * sizeof(float));
  int rn = 0;
  for(int t = t_fence_top; t < t_fence_bot; t++) rtmp[rn++] = row_sig75[t];
  float r_base = 0.0f, r_peak = 0.1f;
  if(rn > 4)
  {
    qsort(rtmp, (size_t)rn, sizeof(float), _cmp_float_asc);
    r_base = rtmp[CLAMP((int)(0.10f * (rn - 1)), 0, rn - 1)];
    r_peak = rtmp[CLAMP((int)(0.85f * (rn - 1)), 0, rn - 1)];
  }
  free(rtmp);
  const float r_thresh = r_base + 0.14f * fmaxf(r_peak - r_base, 0.05f);

  gboolean *t_valid = (gboolean *)calloc((size_t)T, sizeof(gboolean));
  for(int t = t_fence_top; t < t_fence_bot; t++)
  {
    if(is_positive)
    {
      t_valid[t] = (t_clear[t] && row_dark_sm[t] < 0.56f
                    && (row_sig75[t] > r_thresh || row_exp_sm[t] >= 0.18f));
    }
    else
    {
      const float net_hole = fmaxf(0.0f, row_hole_sm[t] - center_hole_base);
      t_valid[t] = (t_clear[t] && net_hole < 0.065f && row_dark_sm[t] < 0.24f
                    && (row_sig75[t] > r_thresh || row_exp_sm[t] >= 0.20f));
    }
  }
  free(t_clear);
  free(row_sig75);
  free(row_hole_sm);
  free(row_dark_sm);
  free(row_exp_sm);
  free(row_p05_min);
  free(row_alt_raw);

  int t0 = t_mid, t1 = t_mid;
  if(!t_valid[t0])
  {
    for(int d = 1; d < T / 3; d++)
    {
      if(t0 - d >= t_fence_top && t_valid[t0 - d]) { t0 = t1 = t0 - d; break; }
      if(t1 + d < t_fence_bot  && t_valid[t1 + d]) { t0 = t1 = t1 + d; break; }
    }
  }
  const int lim0 = MAX(t_fence_top, (int)(0.012f * T));
  const int lim1 = MIN(t_fence_bot, (int)(0.988f * T));
  while(t0 > lim0 && (t_valid[t0 - 1] || (t0 - 2 >= lim0 && t_valid[t0 - 2]))) t0--;
  while(t1 < lim1 - 1 && (t_valid[t1 + 1] || (t1 + 2 < lim1 && t_valid[t1 + 2]))) t1++;
  free(t_valid);
  if(t1 - t0 < (int)(0.26f * T))
  {
    if(t_fence_bot - t_fence_top >= (int)(0.35f * T))
    {
      t0 = t_fence_top + (int)(0.02f * (t_fence_bot - t_fence_top));
      t1 = t_fence_bot - (int)(0.02f * (t_fence_bot - t_fence_top));
    }
    else
    {
      t0 = (int)(0.08f * T);
      t1 = (int)(0.92f * T);
    }
  }

  const int t_pad = MAX(1, (int)(0.010f * (t1 - t0)));
  t0 = CLAMP(t0 + t_pad, 0, T - 12);
  t1 = CLAMP(t1 - t_pad, t0 + 12, T);

  const int t_in0 = CLAMP(t0 + (int)(0.07f * (t1 - t0)), 0, T - 2);
  const int t_in1 = CLAMP(t1 - (int)(0.07f * (t1 - t0)), t_in0 + 1, T);

  /* 2. Trim opaque black plastic holder or pure white borders at both ends of L */
  int l_min = 0, l_max = L - 1;
  const int step_t = MAX(1, (t_in1 - t_in0) / 56);
  const float l_min_thr = is_positive ? (0.8f * pos_dark_thr) : 0.0025f;
  while(l_min < L / 4)
  {
    double smax = 0.0, smin = 0.0;
    int c = 0;
    for(int t = t_in0; t < t_in1; t += step_t)
    {
      const float *px = buf + ((size_t)(horiz ? t : l_min) * pw + (horiz ? l_min : t)) * 4;
      smax += fmaxf(px[0], fmaxf(px[1], px[2]));
      smin += fminf(px[0], fminf(px[1], px[2]));
      c++;
    }
    if(c > 0 && smax / c >= l_min_thr && smin / c <= 0.940) break;
    l_min++;
  }
  while(l_max > (3 * L) / 4)
  {
    double smax = 0.0, smin = 0.0;
    int c = 0;
    for(int t = t_in0; t < t_in1; t += step_t)
    {
      const float *px = buf + ((size_t)(horiz ? t : l_max) * pw + (horiz ? l_max : t)) * 4;
      smax += fmaxf(px[0], fmaxf(px[1], px[2]));
      smin += fminf(px[0], fminf(px[1], px[2]));
      c++;
    }
    if(c > 0 && smax / c >= l_min_thr && smin / c <= 0.940) break;
    l_max--;
  }
  if(l_max - l_min < L / 4) { l_min = 0; l_max = L - 1; }

  /* 3. Compute 92nd-percentile optical signal profile col_d92[l] across [t_in0..t_in1] */
  float *col_raw = (float *)calloc((size_t)L, sizeof(float));
  float *col_sm  = (float *)calloc((size_t)L, sizeof(float));
  float col_vals[64];
  for(int l = l_min; l <= l_max; l++)
  {
    int vcnt = 0;
    for(int t = t_in0; t < t_in1; t += step_t)
    {
      const float *px = buf + ((size_t)(horiz ? t : l) * pw + (horiz ? l : t)) * 4;
      const float vmax = fmaxf(px[0], fmaxf(px[1], px[2]));
      const float vmin = fminf(px[0], fminf(px[1], px[2]));
      if(vcnt < 64)
      {
        if(is_positive)
        {
          col_vals[vcnt++] = (vmin <= 0.97f)
            ? fminf(fmaxf(0.0f, vmax - 0.4f * pos_dark_thr) * 2.2f, 2.2f)
            : 0.0f;
        }
        else if(vmax < 0.0020f || vmin > 0.95f)
        {
          col_vals[vcnt++] = 0.0f;
        }
        else
        {
          float d_px = 0.0f;
          for(int c = 0; c < 3; c++)
          {
            const float dc = fmaxf(0.0f, log10f(fmaxf(dmin_est[c], 0.04f) / fmaxf(px[c], 1e-4f)));
            if(dc > d_px) d_px = dc;
          }
          col_vals[vcnt++] = fminf(d_px, 2.2f);
        }
      }
    }
    if(vcnt >= 4)
    {
      qsort(col_vals, (size_t)vcnt, sizeof(float), _cmp_float_asc);
      col_raw[l] = col_vals[CLAMP((int)(0.92f * (vcnt - 1)), 0, vcnt - 1)];
    }
  }
  free(buf);

  const int rad = MAX(1, L / 450);
  for(int l = l_min; l <= l_max; l++)
  {
    double s = 0.0;
    int c = 0;
    const int a = MAX(l_min, l - rad), b = MIN(l_max, l + rad);
    for(int k = a; k <= b; k++) { s += col_raw[k]; c++; }
    col_sm[l] = (c > 0) ? (float)(s / c) : 0.0f;
  }
  free(col_raw);

  /* 4. Normalize col_sm, trim unexposed film-base ends, and build prefix sums */
  int span_l = l_max - l_min + 1;
  float *sorted = (float *)malloc((size_t)span_l * sizeof(float));
  memcpy(sorted, col_sm + l_min, (size_t)span_l * sizeof(float));
  qsort(sorted, (size_t)span_l, sizeof(float), _cmp_float_asc);
  const float d_base = sorted[CLAMP((int)(0.06f * (span_l - 1)), 0, span_l - 1)];
  const float d_high = sorted[CLAMP((int)(0.88f * (span_l - 1)), 0, span_l - 1)];
  free(sorted);
  const float d_span = fmaxf(d_high - d_base, 0.08f);

  float *norm_d   = (float *)calloc((size_t)L, sizeof(float));
  for(int l = l_min; l <= l_max; l++)
    norm_d[l] = CLAMP((col_sm[l] - d_base) / d_span, 0.0f, 1.5f);
  free(col_sm);

  /* Trim unexposed film-base leader & trailer to the actual exposed strip span */
  {
    int l_act0 = l_min, l_act1 = l_max;
    while(l_act0 < l_max - 16 && !(norm_d[l_act0] >= 0.16f && norm_d[MIN(l_max, l_act0 + 1)] >= 0.16f))
      l_act0++;
    while(l_act1 > l_act0 + 16 && !(norm_d[l_act1] >= 0.16f && norm_d[MAX(l_act0, l_act1 - 1)] >= 0.16f))
      l_act1--;
    if(l_act1 - l_act0 >= (int)(0.30f * L))
    {
      l_min = l_act0;
      l_max = l_act1;
      span_l = l_max - l_min + 1;
    }
  }

  double *pref_d  = (double *)calloc((size_t)(L + 1), sizeof(double));
  double *pref_v  = (double *)calloc((size_t)(L + 1), sizeof(double));
  double *pref_act = (double *)calloc((size_t)(L + 1), sizeof(double));
  double *pref_sig = (double *)calloc((size_t)(L + 1), sizeof(double));
  for(int l = 0; l < L; l++)
  {
    const double a = (double)CLAMP(norm_d[l] / 0.18f, 0.0f, 1.0f);
    const double s = 0.72 * a + 0.28 * (double)CLAMP(norm_d[l], 0.0f, 1.2f);
    pref_d[l + 1]   = pref_d[l] + (double)norm_d[l];
    pref_act[l + 1] = pref_act[l] + a;
    pref_sig[l + 1] = pref_sig[l] + s;
    pref_v[l + 1]   = pref_v[l] + ((norm_d[l] < 0.13f) ? 1.0 : 0.0);
  }

  const float H_len = (float)(t1 - t0);
  /* Use full strip L / H_len for 120 vs 135 gauge so end-trimmed 135 strips keep 135 gauge */
  const float S_gauge = (float)L / fmaxf(H_len, 1.0f);
  const gboolean is_120 = (S_gauge < 4.45f);
  const double total_sig = pref_sig[l_max + 1] - pref_sig[l_min];

  /* 5. Evaluate candidate format (or user-selected format) using overhang-protected periodic comb */
  static const float fmt_along_over_cross[8] = {
    0.0f,          /* 0: freehand */
    1.5f,          /* 1: 135 full (3:2) */
    0.75f,         /* 2: 135 half (3:4) */
    65.0f / 24.0f, /* 3: XPan */
    0.75f,         /* 4: 120 6x4.5 */
    1.0f,          /* 5: 120 6x6 */
    1.21f,         /* 6: 120 6x7 (physical gate ~56x68..70mm) */
    1.5f,          /* 7: 120 6x9 */
  };

  int cand_idxs[8], n_cands = 0;
  if(auto_select_format)
  {
    if(is_120) { cand_idxs[0] = 4; cand_idxs[1] = 5; cand_idxs[2] = 6; cand_idxs[3] = 7; n_cands = 4; }
    else       { cand_idxs[0] = 1; cand_idxs[1] = 2; cand_idxs[2] = 3; n_cands = 3; }
  }
  else
  {
    cand_idxs[0] = CLAMP(g->split_aspect_idx, 0, 7);
    n_cands = 1;
  }

  double best_fmt_norm_score = -1e18;
  int best_fmt_idx = g->split_aspect_idx;
  int best_k = 0;
  float best_W = H_len * 1.5f;
  float best_x0 = (float)l_min;
  float best_pitch = best_W * 1.04f;
  const float min_gap_frac = is_120 ? 0.045f : 0.018f;

  for(int ci = 0; ci < n_cands; ci++)
  {
    const int fidx = cand_idxs[ci];
    float W_cand = 0.0f;
    if(fidx > 0)
    {
      float r_ac = fmt_along_over_cross[fidx];
      if(!auto_select_format && g->split_aspect_portrait && fidx != 5)
        r_ac = 1.0f / r_ac;
      W_cand = H_len * r_ac;
    }
    else
    {
      /* Freehand fallback: estimate median valley-to-valley width */
      int vpos[DT_SPLIT_MAX_FRAMES + 4], nv = 0;
      const int min_v_step = MAX(12, (int)(0.45f * H_len));
      int last_v = -min_v_step, in_val = 0, val_start = l_min;
      for(int l = l_min; l <= l_max; l++)
      {
        if(norm_d[l] < 0.16f) { if(!in_val) { in_val = 1; val_start = l; } }
        else if(in_val)
        {
          const int vc = (val_start + l - 1) / 2;
          if(vc - last_v >= min_v_step && nv < DT_SPLIT_MAX_FRAMES + 4) { vpos[nv++] = vc; last_v = vc; }
          in_val = 0;
        }
      }
      if(nv >= 2)
      {
        float diffs[DT_SPLIT_MAX_FRAMES + 4];
        for(int i = 0; i < nv - 1; i++) diffs[i] = (float)(vpos[i + 1] - vpos[i]);
        qsort(diffs, (size_t)(nv - 1), sizeof(float), _cmp_float_asc);
        W_cand = diffs[(nv - 1) / 2] * 0.94f;
      }
      if(W_cand < 0.45f * H_len) W_cand = 1.5f * H_len;
    }

    if(W_cand > (float)span_l * 1.03f || W_cand < 12.0f) continue;

    const float p_lo = W_cand + min_gap_frac * H_len;
    const float p_hi = W_cand + 0.220f * H_len;
    const int k_lo = CLAMP((int)floorf((float)span_l / (p_hi * 1.18f)), 1, DT_SPLIT_MAX_FRAMES);
    const int k_hi = CLAMP((int)ceilf(((float)span_l + 0.03f * W_cand) / fmaxf(W_cand, 1.0f)), k_lo, DT_SPLIT_MAX_FRAMES);

    double f_best = -1e18;
    int f_k = 0;
    float f_x0 = (float)l_min;
    float f_p = p_lo;

    for(int K = k_lo; K <= k_hi; K++)
    {
      const int n_p = (K == 1) ? 1 : 32;
      for(int pi = 0; pi < n_p; pi++)
      {
        const float P = (K == 1) ? W_cand : (p_lo + (p_hi - p_lo) * ((float)pi / (float)(n_p - 1)));
        const float span_k = (K - 1) * P + W_cand;
        if(span_k > (float)span_l + 0.03f * W_cand) continue;

        const float x_lo = fmaxf((float)l_min - 0.015f * W_cand, 0.0f);
        const float x_hi = fminf((float)(l_max + 1) - span_k + 0.015f * W_cand, (float)L - W_cand);
        if(x_hi < x_lo) continue;
        const float x_step = fmaxf(1.0f, 0.008f * W_cand);

        for(float x0 = x_lo; x0 <= x_hi + 0.01f; x0 += x_step)
        {
          double sum_in = 0.0, gap_contrast = 0.0, int_div_pen = 0.0, wing_v_pen = 0.0;
          int exp_cnt = 0;

          for(int k = 0; k < K; k++)
          {
            const float raw_x0 = x0 + k * P;
            const float raw_x1 = raw_x0 + W_cand;
            const int bx0 = CLAMP((int)roundf(raw_x0), 0, L - 2);
            const int bx1 = CLAMP((int)roundf(raw_x1), bx0 + 1, L);
            const int bw_i = bx1 - bx0;
            const double overhang = fmax(0.0, (double)l_min - (double)raw_x0)
                                  + fmax(0.0, (double)raw_x1 - (double)(l_max + 1));
            const double m_in = (pref_d[bx1] - pref_d[bx0]) / (double)bw_i;
            const double m_act = (pref_act[bx1] - pref_act[bx0]) / (double)bw_i;
            if(m_in >= 0.10 || m_act >= 0.32)
            {
              exp_cnt++;
              sum_in += (pref_sig[bx1] - pref_sig[bx0]);
              const int in0 = bx0 + (int)(0.10f * bw_i);
              const int in1 = bx1 - (int)(0.10f * bw_i);
              if(in1 > in0)
                int_div_pen += (pref_v[in1] - pref_v[in0]);
              const int wl0 = bx0 + (int)(0.01f * bw_i), wl1 = bx0 + (int)(0.12f * bw_i);
              const int wr0 = bx1 - (int)(0.12f * bw_i), wr1 = bx1 - (int)(0.01f * bw_i);
              if(wl1 > wl0) wing_v_pen += (pref_v[wl1] - pref_v[wl0]);
              if(wr1 > wr0) wing_v_pen += (pref_v[wr1] - pref_v[wr0]);
              wing_v_pen += overhang;
            }
            if(k < K - 1)
            {
              const int gx0 = bx1;
              const int gx1 = CLAMP((int)roundf(x0 + (k + 1) * P), gx0 + 1, L);
              const double m_gap = (pref_sig[gx1] - pref_sig[gx0]) / (double)(gx1 - gx0);
              const int fw = MAX(2, (int)(0.08f * W_cand));
              const int el0 = MAX(l_min, gx0 - fw);
              const int er1 = MIN(l_max + 1, gx1 + fw);
              const double fl_l = (gx0 > el0) ? ((pref_sig[gx0] - pref_sig[el0]) / (double)(gx0 - el0)) : 0.0;
              const double fl_r = (er1 > gx1) ? ((pref_sig[er1] - pref_sig[gx1]) / (double)(er1 - gx1)) : 0.0;
              gap_contrast += (0.5 * (fl_l + fl_r) - 2.2 * m_gap) * (double)W_cand;
            }
          }
          if(exp_cnt == 0) continue;

          const double uncov = fmax(0.0, total_sig - sum_in);
          const double div_wt = (fidx == 3) ? 3.4 : 1.8;
          const double sc = sum_in - 1.95 * uncov + 0.85 * gap_contrast
                          - div_wt * int_div_pen - 4.2 * wing_v_pen - 0.06 * K * (double)W_cand;
          if(sc > f_best)
          {
            f_best = sc;
            f_k = K;
            f_x0 = x0;
            f_p = P;
          }
        }
      }
    }

    const double norm_sc = f_best / fmax(1.0, (double)span_l);
    if(f_k > 0 && norm_sc > best_fmt_norm_score)
    {
      best_fmt_norm_score = norm_sc;
      best_fmt_idx = fidx;
      best_k = f_k;
      best_W = W_cand;
      best_x0 = f_x0;
      best_pitch = f_p;
    }
  }

  if(auto_select_format && best_fmt_idx > 0)
  {
    if(best_fmt_idx == 7 && best_k >= 3)
      best_fmt_idx = 1; /* 3+ frames of 3:2 is 135 full-frame, not 120 6x9 */
    g->split_aspect_syncing = TRUE;
    g->split_aspect_idx = best_fmt_idx;
    g->split_aspect_portrait = FALSE;
    if(g->split_aspect)
    {
      dt_bauhaus_combobox_set(g->split_aspect, best_fmt_idx);
      dt_bauhaus_widget_set_quad_active(g->split_aspect, FALSE);
    }
    g->split_aspect_syncing = FALSE;
    if(self->dev) g->split_detected_imgid = self->dev->image_storage.id;
  }

  if(!apply_boxes)
  {
    free(norm_d);
    free(pref_d);
    free(pref_v);
    free(pref_act);
    free(pref_sig);
    return;
  }

  /* 6. Symmetric valley-aware local refinement (+/- 12% W) keeping identical (W, H) & skipping blank slots */
  float box_l0[DT_SPLIT_MAX_FRAMES];
  gboolean box_keep[DT_SPLIT_MAX_FRAMES];
  if(best_k > 0)
  {
    const float max_shift = 0.12f * best_W;
    const float s_step = fmaxf(0.5f, 0.003f * best_W);
    float prev_kept_right = -1e9f;
    for(int k = 0; k < best_k; k++)
    {
      const float base_l = best_x0 + k * best_pitch;
      const float mid_l = base_l + 0.5f * best_W;
      int v_left = l_min, v_right = l_max + 1;
      const int max_half_scan = (int)(0.64f * best_W);
      for(int d_l = 1; d_l <= max_half_scan; d_l++)
      {
        const int idx = (int)roundf(mid_l) - d_l;
        if(idx <= l_min) { v_left = l_min; break; }
        if(norm_d[idx] < 0.13f && norm_d[MAX(l_min, idx - 1)] < 0.13f) { v_left = idx + 1; break; }
      }
      for(int d_r = 1; d_r <= max_half_scan; d_r++)
      {
        const int idx = (int)roundf(mid_l) + d_r;
        if(idx >= l_max) { v_right = l_max + 1; break; }
        if(norm_d[idx] < 0.13f && norm_d[MIN(l_max, idx + 1)] < 0.13f) { v_right = idx; break; }
      }
      const float gate_w = (float)(v_right - v_left);
      const gboolean has_sym_center = (gate_w >= 0.90f * best_W && gate_w <= 1.18f * best_W);
      const float sym_l = 0.5f * ((float)(v_left + v_right) - best_W);

      float best_l = CLAMP(base_l, 0.0f, (float)L - best_W);
      double best_local = -1e18;
      for(float d = -max_shift; d <= max_shift + 0.01f; d += s_step)
      {
        const float cand = base_l + d;
        if(cand < (float)l_min - 2.0f || cand + best_W > (float)(l_max + 1) + 2.0f) continue;
        if(cand < prev_kept_right) continue;
        const int bx0 = CLAMP((int)roundf(cand), 0, L - 1);
        const int bx1 = CLAMP((int)roundf(cand + best_W), bx0 + 1, L);
        const int bw_i = bx1 - bx0;
        const double in_act = (pref_act[bx1] - pref_act[bx0]) / (double)bw_i;
        const int vi0 = MIN(bx1, bx0 + 2), vi1 = MAX(vi0, bx1 - 2);
        const double in_val_frac = (vi1 > vi0) ? ((pref_v[vi1] - pref_v[vi0]) / (double)(vi1 - vi0)) : 0.0;
        const int margin = MAX(3, (int)(0.055f * best_W));
        const int lg0 = MAX(0, bx0 - margin), lg1 = bx0;
        const int rg0 = bx1, rg1 = MIN(L, bx1 + margin);
        const double out_l = (lg1 > lg0) ? (0.75 * (pref_act[lg1] - pref_act[lg0]) + 0.25 * (pref_d[lg1] - pref_d[lg0])) / (double)(lg1 - lg0) : 0.0;
        const double out_r = (rg1 > rg0) ? (0.75 * (pref_act[rg1] - pref_act[rg0]) + 0.25 * (pref_d[rg1] - pref_d[rg0])) / (double)(rg1 - rg0) : 0.0;
        const double edge_pen = 0.5 * (out_l + out_r) + 0.35 * fabs(out_l - out_r);
        const double rel_d = (double)d / fmax(1.0, (double)best_W);
        double sym_pen = 0.0;
        if(has_sym_center)
        {
          const double sym_d = ((double)cand - (double)sym_l) / fmax(1.0, (double)best_W);
          sym_pen = 0.45 * sym_d * sym_d;
        }
        const double sc = in_act - 3.5 * in_val_frac - 1.35 * edge_pen - 0.025 * rel_d * rel_d - sym_pen;
        if(sc > best_local)
        {
          best_local = sc;
          best_l = CLAMP(cand, 0.0f, (float)L - best_W);
        }
      }
      box_l0[k] = best_l;

      const int kx0 = CLAMP((int)roundf(best_l), 0, L - 1);
      const int kx1 = CLAMP((int)roundf(best_l + best_W), kx0 + 1, L);
      const double m_k = (pref_d[kx1] - pref_d[kx0]) / (double)(kx1 - kx0);
      float pk_k = 0.0f;
      for(int l = kx0; l < kx1; l++)
        if(norm_d[l] > pk_k) pk_k = norm_d[l];
      box_keep[k] = (best_k == 1 || m_k >= 0.09 || pk_k >= 0.26f);
      if(box_keep[k])
        prev_kept_right = best_l + best_W + 0.006f * best_W;
    }
  }
  free(norm_d);
  free(pref_d);
  free(pref_v);
  free(pref_act);
  free(pref_sig);

  g->split_count = 0;
  const float norm_w_len = CLAMP(best_W / (float)L, MIN_CROP_SIZE, 1.0f);
  const float norm_t0    = CLAMP((float)t0 / (float)T, 0.0f, 1.0f - MIN_CROP_SIZE);
  const float norm_h_len = CLAMP(H_len / (float)T, MIN_CROP_SIZE, 1.0f - norm_t0);

  float canvas_wd = 1000.0f, canvas_ht = 300.0f;
  _split_get_canvas_size(self, &canvas_wd, &canvas_ht);
  for(int k = 0; k < best_k && g->split_count < DT_SPLIT_MAX_FRAMES; k++)
  {
    if(!box_keep[k]) continue;
    dt_crop_split_box_t b = { 0 };
    const float pos_l = CLAMP(box_l0[k] / (float)L, 0.0f, 1.0f - norm_w_len);
    if(horiz)
    {
      b.x = pos_l;
      b.y = norm_t0;
      b.w = norm_w_len;
      b.h = norm_h_len;
    }
    else
    {
      b.x = norm_t0;
      b.y = pos_l;
      b.w = norm_h_len;
      b.h = norm_w_len;
    }
    _split_apply_format_preset_to_box(self, g, &b, canvas_wd, canvas_ht);
    b.source_imgid = NO_IMGID;
    b.dirty = TRUE;
    g->split_boxes[g->split_count++] = b;
  }

  g->split_sel = (g->split_count > 0) ? 0 : -1;
  if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
  if(best_k >= 2 && best_pitch > 0.0f)
  {
    g->split_pitch = best_pitch / (float)L;
    g->split_cross_delta = 0.0f;
    g->split_step_x = horiz ? g->split_pitch : 0.0f;
    g->split_step_y = horiz ? 0.0f : g->split_pitch;
    g->has_learned_step = TRUE;
  }
  else if(g->split_count >= 2)
  {
    _split_learn_pitch_from_anchor(self);
  }
  _split_update_status(self);
  dt_control_queue_redraw_center();
  dt_toast_log(_("detected %d frames on film strip"), g->split_count);
}

static void _split_auto_detect_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g) return;
  _split_analyze_strip(self, TRUE, !g->split_format_user_set);
}

static dt_image_orientation_t _rotate_orient_cw(dt_image_orientation_t orient, const int steps_cw)
{
  for(int s = 0; s < (steps_cw & 3); s++)
  {
    if(orient & ORIENTATION_SWAP_XY) orient ^= ORIENTATION_FLIP_X;
    else                             orient ^= ORIENTATION_FLIP_Y;
    orient ^= ORIENTATION_SWAP_XY;
  }
  return orient;
}

static int _orient_steps_cw(const dt_image_orientation_t base_orient,
                            const dt_image_orientation_t target_orient)
{
  for(int s = 0; s < 4; s++)
    if(_rotate_orient_cw(base_orient, s) == target_orient)
      return s;
  return 0;
}

static void _split_reload_from_group(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !self->dev) return;

  const dt_imgid_t curr_id = self->dev->image_storage.id;
  const dt_imgid_t film_id = self->dev->image_storage.film_id;
  const char *fname = self->dev->image_storage.filename;
  if(!dt_is_valid_imgid(curr_id) || !fname || !fname[0]) return;

  dt_image_orientation_t base_orient = dt_image_orientation(&self->dev->image_storage);
  if(self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_module->params)
  {
    const dt_image_orientation_t fo = *(const dt_image_orientation_t *)self->dev->cropping_ext.flip_module->params;
    if(fo != ORIENTATION_NULL) base_orient = fo;
  }

  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);

  dt_crop_split_box_t loaded[DT_SPLIT_MAX_FRAMES];
  int cnt = 0;
  int total_same_file = 0;
  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const dt_imgid_t id = sqlite3_column_int(stmt, 0);
    total_same_file++;
    if(cnt >= DT_SPLIT_MAX_FRAMES) continue;
    dt_iop_crop_params_t cp = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
    gboolean has_crop = FALSE;
    dt_image_orientation_t fo = base_orient;

    sqlite3_stmt *hs = NULL;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "SELECT h.operation, h.op_params, h.enabled FROM main.history h "
       "JOIN main.images i ON i.id = h.imgid "
       "WHERE h.imgid = ?1 AND h.num < i.history_end ORDER BY h.num ASC",
       -1, &hs, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(hs, 1, id);
    while(sqlite3_step(hs) == SQLITE_ROW)
    {
      const char *op = (const char *)sqlite3_column_text(hs, 0);
      const void *blob = sqlite3_column_blob(hs, 1);
      const int bytes = sqlite3_column_bytes(hs, 1);
      const int en = sqlite3_column_int(hs, 2);
      if(en && g_strcmp0(op, "crop") == 0 && bytes == (int)sizeof(dt_iop_crop_params_t))
      {
        memcpy(&cp, blob, sizeof(cp));
        has_crop = (cp.cx > 0.001f || cp.cy > 0.001f || cp.cw < 0.999f || cp.ch < 0.999f);
      }
      else if(en && g_strcmp0(op, "flip") == 0 && bytes >= (int)sizeof(dt_image_orientation_t))
      {
        const dt_image_orientation_t o = *(const dt_image_orientation_t *)blob;
        if(o != ORIENTATION_NULL) fo = o;
      }
    }
    sqlite3_finalize(hs);

    if(has_crop)
    {
      const int steps = _orient_steps_cw(base_orient, fo);
      /* Undo extra per-frame rotation back to strip orientation */
      float x0 = cp.cx, y0 = cp.cy, x1 = cp.cw, y1 = cp.ch;
      for(int s = 0; s < ((4 - steps) & 3); s++)
      {
        const float nx0 = 1.0f - y1, ny0 = x0, nx1 = 1.0f - y0, ny1 = x1;
        x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
      }
      loaded[cnt].x = CLAMP(x0, 0.0f, 0.99f);
      loaded[cnt].y = CLAMP(y0, 0.0f, 0.99f);
      loaded[cnt].w = CLAMP(x1 - x0, MIN_CROP_SIZE, 1.0f - loaded[cnt].x);
      loaded[cnt].h = CLAMP(y1 - y0, MIN_CROP_SIZE, 1.0f - loaded[cnt].y);
      loaded[cnt].rot_deg = steps * 90;
      loaded[cnt].source_imgid = id;
      loaded[cnt].dirty = FALSE;
      cnt++;
    }
  }
  sqlite3_finalize(stmt);

  g->split_loaded_from_sequence = (total_same_file >= 2 || cnt >= 1);
  g->split_seq_modified = FALSE;

  if(cnt > 0)
  {
    float wd = 1000.0f, ht = 300.0f;
    _split_get_canvas_size(self, &wd, &ht);
    qsort(loaded, (size_t)cnt, sizeof(dt_crop_split_box_t),
          (wd >= ht) ? _cmp_split_box_horiz : _cmp_split_box_vert);
    memcpy(g->split_boxes, loaded, (size_t)cnt * sizeof(dt_crop_split_box_t));
    g->split_count = cnt;
    int sel = 0;
    for(int i = 0; i < cnt; i++)
    {
      if(g->split_boxes[i].source_imgid == curr_id)
      {
        sel = i;
        break;
      }
    }
    g->split_sel = sel;
    if(cnt >= 2)
      _split_learn_pitch_from_anchor(self);
    _split_update_status(self);
    dt_control_queue_redraw_center();
  }
}

static int _cmp_split_box_horiz(const void *a, const void *b)
{
  const dt_crop_split_box_t *ba = (const dt_crop_split_box_t *)a;
  const dt_crop_split_box_t *bb = (const dt_crop_split_box_t *)b;
  const float ca = ba->x + 0.5f * ba->w, cb = bb->x + 0.5f * bb->w;
  return (ca < cb) ? -1 : (ca > cb ? 1 : 0);
}

static int _cmp_split_box_vert(const void *a, const void *b)
{
  const dt_crop_split_box_t *ba = (const dt_crop_split_box_t *)a;
  const dt_crop_split_box_t *bb = (const dt_crop_split_box_t *)b;
  const float ca = ba->y + 0.5f * ba->h, cb = bb->y + 0.5f * bb->h;
  return (ca < cb) ? -1 : (ca > cb ? 1 : 0);
}

static void _upsert_image_history_op(const dt_imgid_t imgid,
                                     const char *op,
                                     const int modversion,
                                     const void *params,
                                     const int params_size,
                                     const int enabled)
{
  sqlite3_stmt *stmt = NULL;
  int max_num = -1;
  int existing_num = -1;
  GByteArray *blend = NULL;
  int blend_ver = 13;

  /* Purge discarded undone history above history_end so we never update a dead row */
  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "DELETE FROM main.history WHERE imgid = ?1 "
     "AND num >= (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "DELETE FROM main.masks_history WHERE imgid = ?1 "
     "AND num >= (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (dt_database_get(darktable.db),
     "SELECT num, blendop_params, blendop_version FROM main.history "
     "WHERE imgid = ?1 AND operation = ?2 "
     "AND num < (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1) "
     "ORDER BY num DESC LIMIT 1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, op, -1, SQLITE_TRANSIENT);
  if(sqlite3_step(stmt) == SQLITE_ROW)
  {
    existing_num = sqlite3_column_int(stmt, 0);
    const void *bblob = sqlite3_column_blob(stmt, 1);
    const int bbytes = sqlite3_column_bytes(stmt, 1);
    if(bblob && bbytes > 0)
    {
      gpointer bcopy = g_malloc((gsize)bbytes);
      memcpy(bcopy, bblob, (size_t)bbytes);
      blend = g_byte_array_new_take(bcopy, (guint)bbytes);
    }
    blend_ver = sqlite3_column_int(stmt, 2);
  }
  sqlite3_finalize(stmt);

  if(existing_num >= 0)
  {
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "UPDATE main.history SET module = ?1, op_params = ?2, enabled = ?3 WHERE imgid = ?4 AND num = ?5",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, modversion);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 2, params, params_size, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, enabled);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 4, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 5, existing_num);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  else
  {
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "SELECT IFNULL(MAX(num), -1) FROM main.history WHERE imgid = ?1",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    if(sqlite3_step(stmt) == SQLITE_ROW) max_num = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    const int new_num = max_num + 1;

    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
       "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
       "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 0, '', 0)",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, imgid);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, new_num);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 3, modversion);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 4, op, -1, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 5, params, params_size, SQLITE_TRANSIENT);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 6, enabled);
    if(blend)
    {
      DT_DEBUG_SQLITE3_BIND_BLOB(stmt, 7, blend->data, blend->len, SQLITE_TRANSIENT);
    }
    else
    {
      sqlite3_bind_null(stmt, 7);
    }
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 8, blend_ver);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "UPDATE main.images SET history_end = MAX(history_end, ?1) WHERE id = ?2",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, new_num + 1);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, imgid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }
  if(blend) g_byte_array_unref(blend);
}

static void _split_delete_copy_with_sidecars(const dt_imgid_t rem_id)
{
  char ver_path[PATH_MAX] = { 0 };
  char datafile[PATH_MAX] = { 0 };
  dt_image_full_path(rem_id, ver_path, sizeof(ver_path), NULL);
  if(ver_path[0])
  {
    dt_image_path_append_version(rem_id, ver_path, sizeof(ver_path));
    dt_dtdata_path_for_image(ver_path, datafile, sizeof(datafile));
    g_strlcat(ver_path, ".xmp", sizeof(ver_path));
  }
  dt_image_remove(rem_id);
  if(ver_path[0] && g_file_test(ver_path, G_FILE_TEST_EXISTS))
    g_unlink(ver_path);
  if(datafile[0] && g_file_test(datafile, G_FILE_TEST_EXISTS))
    g_unlink(datafile);
}

static void _split_apply_boxes(dt_iop_module_t *self, const gboolean exit_ui)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || !self->dev || g->split_applying) return;

  const dt_imgid_t curr_id = self->dev->image_storage.id;
  const dt_imgid_t film_id = self->dev->image_storage.film_id;
  const char *fname = self->dev->image_storage.filename;
  if(!dt_is_valid_imgid(curr_id) || !fname || !fname[0]) return;

  if(g->split_count < 1)
  {
    if(!(exit_ui && g->split_loaded_from_sequence))
      return;

    g->split_applying = TRUE;
    sqlite3_stmt *stmt = NULL;
    dt_imgid_t existing[64];
    int K = 0;
    DT_DEBUG_SQLITE3_PREPARE_V2
      (dt_database_get(darktable.db),
       "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
    DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);
    while(sqlite3_step(stmt) == SQLITE_ROW && K < 64)
      existing[K++] = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);

    _dt_split_undo_snap_t *clear_undo_snap = _split_snapshot_for_undo(existing, K, curr_id);

    for(int j = 0; j < K; j++)
      if(existing[j] != curr_id)
        _split_delete_copy_with_sidecars(existing[j]);

    const dt_iop_crop_params_t uncrop = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
    _upsert_image_history_op(curr_id, "crop", 3, &uncrop, (int)sizeof(uncrop), 0);
    const dt_imgid_t prev_gid = dt_grouping_remove_from_group(curr_id);
    dt_grouping_set_group_expanded(prev_gid, FALSE);
    dt_grouping_set_group_expanded(curr_id, FALSE);

    dt_history_hash_write_from_history(curr_id, DT_HISTORY_HASH_CURRENT);
    dt_dev_pixelpipe_screen_cache_clear(curr_id);
    dt_mipmap_cache_remove(curr_id);
    dt_image_update_final_size(curr_id);
    dt_image_synch_xmp(curr_id);

    g->split_suppress_commit = TRUE;
    g->split_mode = FALSE;
    g->split_loaded_from_sequence = FALSE;
    g->split_seq_modified = FALSE;
    g->split_count = 0;
    g->split_sel = -1;
    if(g->notebook) gtk_notebook_set_current_page(g->notebook, 0);
    _split_update_status(self);

    dt_iop_color_picker_reset(NULL, FALSE);
    dt_iop_gui_set_expanded(self, FALSE, FALSE);
    dt_iop_request_focus(NULL);
    dt_conf_set_bool("plugins/darkroom/crop/expanded", FALSE);
    dt_conf_set_string("plugins/darkroom/active", "");

    dt_pthread_mutex_lock(&self->dev->history_mutex);
    while(self->dev->history)
    {
      dt_dev_history_item_t *hist = self->dev->history->data;
      dt_dev_free_history_item(hist);
      self->dev->history = g_list_delete_link(self->dev->history, self->dev->history);
    }
    self->dev->history_end = 0;
    dt_pthread_mutex_unlock(&self->dev->history_mutex);

    if(darktable.undo) dt_undo_disable_next(darktable.undo);
    dt_dev_read_history_ext(self->dev, curr_id, FALSE);
    dt_dev_pop_history_items(self->dev, self->dev->history_end);
    dt_dev_write_history(self->dev);
    g->clip_x = g->clip_y = 0.0f;
    g->clip_w = g->clip_h = 1.0f;
    g->split_suppress_commit = FALSE;

    dt_dev_zoom_move(&self->dev->full, DT_ZOOM_FIT, 0.0f, 0, -1.0f, -1.0f, TRUE);
    dt_dev_pixelpipe_rebuild(self->dev);
    dt_dev_invalidate_all(self->dev);
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_METADATA_CHANGED, DT_METADATA_SIGNAL_NEW_VALUE);
    dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, curr_id);
    dt_control_queue_redraw();
    g->split_applying = FALSE;
    _split_record_undo_item(clear_undo_snap);
    dt_toast_log(_("cleared split frames"));
    return;
  }

  g->split_applying = TRUE;

  /* 1. Sort boxes in natural strip order (#1 .. #N) */
  const int N = g->split_count;
  dt_crop_split_box_t boxes[DT_SPLIT_MAX_FRAMES];
  memcpy(boxes, g->split_boxes, (size_t)N * sizeof(dt_crop_split_box_t));
  float wd = 1000.0f, ht = 300.0f;
  _split_get_canvas_size(self, &wd, &ht);
  qsort(boxes, (size_t)N, sizeof(dt_crop_split_box_t),
        (wd >= ht) ? _cmp_split_box_horiz : _cmp_split_box_vert);

  /* Snapshot linear strip preview buffer + live auto checkboxes + base negadoctor params */
  float *lin_buf = NULL;
  int lin_w = 0, lin_h = 0;
  dt_iop_gui_enter_critical_section(self);
  if(g->preview_buf && !g->preview_inverted_upstream && g->preview_w >= 8 && g->preview_h >= 8)
  {
    lin_w = g->preview_w;
    lin_h = g->preview_h;
    const size_t nf = (size_t)lin_w * lin_h * 4;
    lin_buf = (float *)malloc(nf * sizeof(float));
    if(lin_buf) memcpy(lin_buf, g->preview_buf, nf * sizeof(float));
  }
  dt_iop_gui_leave_critical_section(self);

  if(g->split_auto_dmax_chk && GTK_IS_TOGGLE_BUTTON(g->split_auto_dmax_chk))
  {
    g->split_auto_dmax = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g->split_auto_dmax_chk));
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_dmax", g->split_auto_dmax);
  }
  if(g->split_auto_wb_high_chk && GTK_IS_TOGGLE_BUTTON(g->split_auto_wb_high_chk))
  {
    g->split_auto_wb_high = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g->split_auto_wb_high_chk));
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_wb_high", g->split_auto_wb_high);
  }
  if(g->split_auto_offset_chk && GTK_IS_TOGGLE_BUTTON(g->split_auto_offset_chk))
  {
    g->split_auto_offset = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(g->split_auto_offset_chk));
    dt_conf_set_bool("plugins/darkroom/crop/split_auto_offset", g->split_auto_offset);
  }

  /* Read current strip base orientation & negadoctor base params before writing history */
  dt_image_orientation_t base_orient = dt_image_orientation(&self->dev->image_storage);
  if(self->dev->cropping_ext.flip_module && self->dev->cropping_ext.flip_module->params)
  {
    const dt_image_orientation_t fo = *(const dt_image_orientation_t *)self->dev->cropping_ext.flip_module->params;
    if(fo != ORIENTATION_NULL) base_orient = fo;
  }

  gboolean has_base_neg = FALSE;
  int neg_ver = 4;
  int32_t neg_size = 0;
  _Alignas(16) unsigned char neg_base_blob[256] = { 0 };
  for(GList *iter = self->dev->iop; iter; iter = g_list_next(iter))
  {
    dt_iop_module_t *mod = (dt_iop_module_t *)iter->data;
    if(g_strcmp0(mod->op, "negadoctor") == 0 && mod->enabled && mod->params_size <= (int)sizeof(neg_base_blob))
    {
      has_base_neg = TRUE;
      neg_ver = mod->version();
      neg_size = mod->params_size;
      memcpy(neg_base_blob, mod->params, (size_t)neg_size);
      break;
    }
  }

  /* Truncate undone tail items & sync live negadoctor params into RAM history before writing SQLite */
  dt_pthread_mutex_lock(&self->dev->history_mutex);
  while(g_list_length(self->dev->history) > (guint)MAX(0, self->dev->history_end))
  {
    GList *last = g_list_last(self->dev->history);
    dt_dev_history_item_t *hist = last ? last->data : NULL;
    if(hist) dt_dev_free_history_item(hist);
    self->dev->history = g_list_delete_link(self->dev->history, last);
  }
  if(has_base_neg && neg_size > 0)
  {
    for(GList *l = g_list_last(self->dev->history); l; l = g_list_previous(l))
    {
      dt_dev_history_item_t *hist = (dt_dev_history_item_t *)l->data;
      if(hist && hist->module && g_strcmp0(hist->op_name, "negadoctor") == 0
         && hist->enabled && hist->params && hist->module->params_size == neg_size)
      {
        memcpy(hist->params, neg_base_blob, (size_t)neg_size);
        break;
      }
    }
  }
  dt_pthread_mutex_unlock(&self->dev->history_mutex);

  /* Flush current Darkroom history to SQLite so all new copies inherit strip's exact Dmin/ashift/style */
  self->dev->image_storage.flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
  dt_dev_write_history(self->dev);

  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "DELETE FROM main.history WHERE imgid = ?1 "
     "AND num >= (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, curr_id);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "UPDATE main.images SET flags = flags | 512 | 1024 WHERE id = ?1",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, curr_id);
  sqlite3_step(stmt);
  sqlite3_finalize(stmt);

  /* 2. Collect existing same-file virtual copies & snapshot their SQLite state into temp tables */
  dt_imgid_t pool[64];
  int K = 0;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 ORDER BY version ASC, id ASC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, film_id);
  DT_DEBUG_SQLITE3_BIND_TEXT(stmt, 2, fname, -1, SQLITE_TRANSIENT);
  while(sqlite3_step(stmt) == SQLITE_ROW && K < 64)
    pool[K++] = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);

  const gboolean ov_existed = (K >= 2 && dt_grouping_is_strip_overview(pool[0]));
  _dt_split_undo_snap_t *undo_snap = _split_snapshot_for_undo(pool, K, curr_id);

  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_hist_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_masks_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_modord_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_clabel_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_img_bak", NULL, NULL, NULL);

  gchar *in_clause = g_strdup_printf(
    "SELECT id FROM main.images WHERE film_id = %d AND filename = '%s'",
    film_id, fname);
  /* Use bound queries instead of raw string interpolation for filename safety */
  g_free(in_clause);

  DT_DEBUG_SQLITE3_EXEC(db,
    "CREATE TEMP TABLE dt_split_hist_bak AS "
    "SELECT * FROM main.history WHERE 0", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db,
    "CREATE TEMP TABLE dt_split_masks_bak AS "
    "SELECT * FROM main.masks_history WHERE 0", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db,
    "CREATE TEMP TABLE dt_split_modord_bak AS "
    "SELECT * FROM main.module_order WHERE 0", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db,
    "CREATE TEMP TABLE dt_split_clabel_bak AS "
    "SELECT * FROM main.color_labels WHERE 0", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db,
    "CREATE TEMP TABLE dt_split_img_bak AS "
    "SELECT id, history_end, flags FROM main.images WHERE 0", NULL, NULL, NULL);

  for(int j = 0; j < K; j++)
  {
    const dt_imgid_t sid = pool[j];
    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO temp.dt_split_hist_bak SELECT * FROM main.history WHERE imgid = ?1 "
      "AND num < (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO temp.dt_split_masks_bak SELECT * FROM main.masks_history WHERE imgid = ?1 "
      "AND num < (SELECT IFNULL(history_end, 0) FROM main.images WHERE id = ?1)", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO temp.dt_split_modord_bak SELECT * FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO temp.dt_split_clabel_bak SELECT * FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    DT_DEBUG_SQLITE3_PREPARE_V2(db,
      "INSERT INTO temp.dt_split_img_bak SELECT id, history_end, flags FROM main.images WHERE id = ?1", -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, sid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
  }

  /* Reserve pool[0] (version 0) as uncropped strip overview; expand pool so pool[1..M-1] holds >= N frames */
  int M = K;
  for(int i = K; i < N + 1 && M < 64; i++)
  {
    if(darktable.undo) dt_undo_disable_next(darktable.undo);
    const dt_imgid_t nid = dt_image_duplicate(curr_id);
    if(!dt_is_valid_imgid(nid)) break;
    pool[M++] = nid;
  }

  const dt_imgid_t overview_id = (M > 0) ? pool[0] : curr_id;

  /* Select N surviving frame IDs strictly from pool[1..M-1] */
  gboolean keep[64] = { FALSE };
  keep[0] = TRUE; /* pool[0] (strip overview) is always retained */
  int kept_cnt = 0;
  int p_curr = -1;
  for(int p = 0; p < M; p++)
    if(pool[p] == curr_id) { p_curr = p; break; }

  for(int i = 0; i < N; i++)
  {
    const dt_imgid_t sid = boxes[i].source_imgid;
    if(!dt_is_valid_imgid(sid) || sid == overview_id) continue;
    for(int p = 1; p < M; p++)
    {
      if(pool[p] == sid && !keep[p])
      {
        keep[p] = TRUE;
        kept_cnt++;
        break;
      }
    }
  }
  if(kept_cnt < N && p_curr >= 1 && !keep[p_curr])
  {
    keep[p_curr] = TRUE;
    kept_cnt++;
  }
  for(int p = 1; p < M && kept_cnt < N; p++)
  {
    if(!keep[p])
    {
      keep[p] = TRUE;
      kept_cnt++;
    }
  }
  if(p_curr >= 1 && !keep[p_curr])
  {
    /* User deleted the box belonging to curr_id: replace an adjacent kept slot with curr_id */
    int p_rep = -1;
    for(int p = p_curr + 1; p < M; p++)
      if(keep[p]) { p_rep = p; break; }
    if(p_rep < 1)
    {
      for(int p = p_curr - 1; p >= 1; p--)
        if(keep[p]) { p_rep = p; break; }
    }
    if(p_rep >= 1)
    {
      keep[p_rep] = FALSE;
      keep[p_curr] = TRUE;
    }
  }

  dt_imgid_t frame_ids[DT_SPLIT_MAX_FRAMES];
  int fn = 0;
  for(int p = 1; p < M && fn < N; p++)
    if(keep[p]) frame_ids[fn++] = pool[p];

  const dt_image_t *cimg = dt_image_cache_get(curr_id, 'r');
  dt_imgid_t old_group_id = cimg ? cimg->group_id : curr_id;
  dt_image_cache_read_release(cimg);
  if(!dt_is_valid_imgid(old_group_id)) old_group_id = curr_id;
  dt_imgid_t group_id = overview_id;

  /* 3. Populate each surviving frame_ids[i] from its source snapshot or base strip snapshot */
  for(int i = 0; i < fn; i++)
  {
    const dt_imgid_t tid = frame_ids[i];
    const dt_crop_split_box_t *b = &boxes[i];
    const gboolean from_existing = dt_is_valid_imgid(b->source_imgid);
    const dt_imgid_t snap_src = from_existing ? b->source_imgid : curr_id;

    if(!from_existing || tid != snap_src)
    {
      dt_database_start_transaction(darktable.db);
      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
        "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
        "SELECT ?1, num, module, operation, op_params, enabled, "
        "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited "
        "FROM temp.dt_split_hist_bak WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, snap_src);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.masks_history (imgid, num, formid, form, name, version, points, points_count, source) "
        "SELECT ?1, num, formid, form, name, version, points, points_count, source "
        "FROM temp.dt_split_masks_bak WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, snap_src);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "INSERT INTO main.module_order (imgid, version, iop_list) "
        "SELECT ?1, version, iop_list FROM temp.dt_split_modord_bak WHERE imgid = ?2", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, snap_src);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      if(from_existing)
      {
        DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.color_labels WHERE imgid = ?1", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db,
          "INSERT OR IGNORE INTO main.color_labels (imgid, color) "
          "SELECT ?1, color FROM temp.dt_split_clabel_bak WHERE imgid = ?2", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, snap_src);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
      }

      DT_DEBUG_SQLITE3_PREPARE_V2(db,
        "UPDATE main.images SET "
        "history_end = IFNULL((SELECT history_end FROM temp.dt_split_img_bak WHERE id = ?2), history_end), "
        "flags = IFNULL((SELECT flags | 512 | 1024 FROM temp.dt_split_img_bak WHERE id = ?2), flags | 512 | 1024), "
        "aspect_ratio = 0.0 "
        "WHERE id = ?1", -1, &stmt, NULL);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
      DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, snap_src);
      sqlite3_step(stmt);
      sqlite3_finalize(stmt);

      dt_database_release_transaction(darktable.db);
    }

    if(!from_existing || b->dirty)
    {
      float cx0 = b->x, cy0 = b->y, cx1 = b->x + b->w, cy1 = b->y + b->h;
      const int rot_steps = (b->rot_deg / 90) & 3;
      if(rot_steps != 0)
      {
        const dt_image_orientation_t fo = _rotate_orient_cw(base_orient, rot_steps);
        _upsert_image_history_op(tid, "flip", 2, &fo, (int)sizeof(fo), 1);
        for(int s = 0; s < rot_steps; s++)
        {
          const float nx0 = 1.0f - cy1, ny0 = cx0, nx1 = 1.0f - cy0, ny1 = cx1;
          cx0 = nx0; cy0 = ny0; cx1 = nx1; cy1 = ny1;
        }
      }
      else
      {
        _upsert_image_history_op(tid, "flip", 2, &base_orient, (int)sizeof(base_orient), 1);
      }

      const dt_iop_crop_params_t cp = {
        CLAMPF(cx0, 0.0f, 1.0f - MIN_CROP_SIZE),
        CLAMPF(cy0, 0.0f, 1.0f - MIN_CROP_SIZE),
        CLAMPF(cx1, MIN_CROP_SIZE, 1.0f),
        CLAMPF(cy1, MIN_CROP_SIZE, 1.0f),
        0, 0
      };
      _upsert_image_history_op(tid, "crop", 3, &cp, (int)sizeof(cp), 1);
    }

    const uint32_t auto_flags =
      (g->split_auto_dmax    ? DT_SPLIT_AUTO_DMAX    : 0)
      | (g->split_auto_wb_high ? DT_SPLIT_AUTO_WB_HIGH : 0)
      | (g->split_auto_offset  ? DT_SPLIT_AUTO_OFFSET  : 0);
    const gboolean apply_strip_neg = has_base_neg && (!from_existing || curr_id == overview_id);
    if(apply_strip_neg)
    {
      _Alignas(16) unsigned char neg_copy[256];
      memcpy(neg_copy, neg_base_blob, (size_t)neg_size);
      if(auto_flags != DT_SPLIT_AUTO_NONE && self->dev->cropping_ext.negadoctor_auto_box)
      {
        self->dev->cropping_ext.negadoctor_auto_box(&self->dev->image_storage, lin_buf, lin_w, lin_h,
                                                    b->x, b->y, b->x + b->w, b->y + b->h,
                                                    neg_copy, neg_size, auto_flags);
      }
      _upsert_image_history_op(tid, "negadoctor", neg_ver, neg_copy, neg_size, 1);
    }

    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "UPDATE main.images SET aspect_ratio = 0.0, flags = flags | 512 | 1024 WHERE id = ?1",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, tid);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    dt_image_t *timg = dt_image_cache_get(tid, 'w');
    if(timg)
    {
      timg->aspect_ratio = 0.0f;
      timg->flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
      dt_image_cache_write_release(timg, DT_IMAGE_CACHE_RELAXED);
    }

    char vname[64];
    snprintf(vname, sizeof(vname), _("frame %d"), i + 1);
    dt_metadata_set(tid, "Xmp.darktable.version_name", vname, FALSE);

    dt_history_hash_write_from_history(tid, DT_HISTORY_HASH_CURRENT);
    dt_dev_pixelpipe_screen_cache_clear(tid);
    dt_mipmap_cache_remove(tid);
    dt_image_update_final_size(tid);
    dt_image_cache_unset_change_timestamp(tid);
    dt_image_synch_xmp(tid);
  }
  free(lin_buf);

  /* Configure pool[0] as uncropped whole-strip overview master */
  if(dt_is_valid_imgid(overview_id))
  {
    if(ov_existed && overview_id != curr_id)
    {
      const dt_iop_crop_params_t uncrop = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
      _upsert_image_history_op(overview_id, "crop", 3, &uncrop, (int)sizeof(uncrop), 0);
    }
    else
    {
      if(overview_id != curr_id)
      {
        dt_database_start_transaction(darktable.db);
        DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.history WHERE imgid = ?1", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.masks_history WHERE imgid = ?1", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db,
          "INSERT INTO main.history (imgid, num, module, operation, op_params, enabled, "
          "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited) "
          "SELECT ?1, num, module, operation, op_params, enabled, "
          "blendop_params, blendop_version, multi_priority, multi_name, multi_name_hand_edited "
          "FROM temp.dt_split_hist_bak WHERE imgid = ?2", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, curr_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db,
          "INSERT INTO main.masks_history (imgid, num, formid, form, name, version, points, points_count, source) "
          "SELECT ?1, num, formid, form, name, version, points, points_count, source "
          "FROM temp.dt_split_masks_bak WHERE imgid = ?2", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, curr_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db, "DELETE FROM main.module_order WHERE imgid = ?1", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db,
          "INSERT INTO main.module_order (imgid, version, iop_list) "
          "SELECT ?1, version, iop_list FROM temp.dt_split_modord_bak WHERE imgid = ?2", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, curr_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);

        DT_DEBUG_SQLITE3_PREPARE_V2(db,
          "UPDATE main.images SET "
          "history_end = IFNULL((SELECT history_end FROM temp.dt_split_img_bak WHERE id = ?2), history_end), "
          "flags = IFNULL((SELECT flags | 512 | 1024 FROM temp.dt_split_img_bak WHERE id = ?2), flags | 512 | 1024), "
          "aspect_ratio = 0.0 "
          "WHERE id = ?1", -1, &stmt, NULL);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
        DT_DEBUG_SQLITE3_BIND_INT(stmt, 2, curr_id);
        sqlite3_step(stmt); sqlite3_finalize(stmt);
        dt_database_release_transaction(darktable.db);
      }

      _upsert_image_history_op(overview_id, "flip", 2, &base_orient, (int)sizeof(base_orient), 1);
      const dt_iop_crop_params_t uncrop = { 0.0f, 0.0f, 1.0f, 1.0f, 0, 0 };
      _upsert_image_history_op(overview_id, "crop", 3, &uncrop, (int)sizeof(uncrop), 0);
    }
    if(has_base_neg && curr_id == overview_id)
      _upsert_image_history_op(overview_id, "negadoctor", neg_ver, neg_base_blob, neg_size, 1);

    DT_DEBUG_SQLITE3_PREPARE_V2
      (db,
       "UPDATE main.images SET aspect_ratio = 0.0, flags = flags | 512 | 1024 WHERE id = ?1",
       -1, &stmt, NULL);
    DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, overview_id);
    sqlite3_step(stmt); sqlite3_finalize(stmt);

    dt_image_t *ov_img = dt_image_cache_get(overview_id, 'w');
    if(ov_img)
    {
      ov_img->aspect_ratio = 0.0f;
      ov_img->flags |= DT_IMAGE_AUTO_PRESETS_APPLIED | DT_IMAGE_NO_LEGACY_PRESETS;
      dt_image_cache_write_release(ov_img, DT_IMAGE_CACHE_RELAXED);
    }

    dt_metadata_set(overview_id, "Xmp.darktable.version_name", _("strip overview"), FALSE);
    dt_history_hash_write_from_history(overview_id, DT_HISTORY_HASH_CURRENT);
    dt_dev_pixelpipe_screen_cache_clear(overview_id);
    dt_mipmap_cache_remove(overview_id);
    dt_image_update_final_size(overview_id);
    dt_image_cache_unset_change_timestamp(overview_id);
    dt_image_synch_xmp(overview_id);
  }

  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_hist_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_masks_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_modord_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_clabel_bak", NULL, NULL, NULL);
  DT_DEBUG_SQLITE3_EXEC(db, "DROP TABLE IF EXISTS temp.dt_split_img_bak", NULL, NULL, NULL);

  /* Remove any surplus virtual copies (and their stale .xmp/.dtdata) when user deleted boxes */
  for(int p = 1; p < M; p++)
  {
    if(!keep[p] && pool[p] != curr_id)
      _split_delete_copy_with_sidecars(pool[p]);
  }

  /* Update grouping cleanly with overview_id (version 0) as group representative */
  if(fn >= 1)
  {
    dt_grouping_add_to_group(group_id, overview_id);
    for(int i = 0; i < fn; i++)
      dt_grouping_add_to_group(group_id, frame_ids[i]);
    dt_grouping_change_representative(group_id);
    if(darktable.gui)
    {
      darktable.gui->grouping = TRUE;
      dt_conf_set_bool("ui_last/grouping", TRUE);
      if(old_group_id != group_id)
        dt_grouping_set_group_expanded(old_group_id, FALSE);
      dt_grouping_set_group_expanded(group_id, TRUE);
    }
  }

  /* 4. Leave split mode without overwriting curr_id's new crop, reload active Darkroom frame */
  g->split_suppress_commit = TRUE;
  g->split_mode = FALSE;
  g->split_loaded_from_sequence = FALSE;
  g->split_seq_modified = FALSE;
  g->split_count = 0;
  g->split_sel = -1;
  g->split_pending_create = FALSE;
  g->split_creating = FALSE;
  g->split_grab = GRAB_NONE;
  g->split_hover_idx = -1;
  g->split_hover_grab = GRAB_NONE;
  if(g->notebook) gtk_notebook_set_current_page(g->notebook, 0);
  _split_update_status(self);

  if(exit_ui)
  {
    dt_iop_color_picker_reset(NULL, FALSE);
    dt_iop_gui_set_expanded(self, FALSE, FALSE);
    dt_iop_request_focus(NULL);
    dt_conf_set_bool("plugins/darkroom/crop/expanded", FALSE);
    dt_conf_set_string("plugins/darkroom/active", "");
  }

  /* Clear stale in-RAM history before dt_dev_read_history_ext so it does not append onto old items! */
  dt_pthread_mutex_lock(&self->dev->history_mutex);
  while(self->dev->history)
  {
    dt_dev_history_item_t *hist = self->dev->history->data;
    dt_dev_free_history_item(hist);
    self->dev->history = g_list_delete_link(self->dev->history, self->dev->history);
  }
  self->dev->history_end = 0;
  dt_pthread_mutex_unlock(&self->dev->history_mutex);

  if(darktable.undo) dt_undo_disable_next(darktable.undo);
  dt_dev_read_history_ext(self->dev, curr_id, FALSE);
  dt_dev_pop_history_items(self->dev, self->dev->history_end);
  dt_dev_write_history(self->dev);
  dt_image_update_final_size(curr_id);
  dt_mipmap_cache_remove(curr_id);
  if(self->params)
  {
    const dt_iop_crop_params_t *cp_now = (const dt_iop_crop_params_t *)self->params;
    g->clip_x = CLAMPF(cp_now->cx, 0.0f, 1.0f - MIN_CROP_SIZE);
    g->clip_y = CLAMPF(cp_now->cy, 0.0f, 1.0f - MIN_CROP_SIZE);
    g->clip_w = CLAMPF(cp_now->cw - cp_now->cx, MIN_CROP_SIZE, 1.0f - g->clip_x);
    g->clip_h = CLAMPF(cp_now->ch - cp_now->cy, MIN_CROP_SIZE, 1.0f - g->clip_y);
  }
  g->split_suppress_commit = FALSE;

  const gboolean will_switch_to_first_frame =
    (exit_ui && curr_id == overview_id && fn > 0 && dt_is_valid_imgid(frame_ids[0]) && frame_ids[0] != curr_id);
  if(!will_switch_to_first_frame)
  {
    dt_dev_zoom_move(&self->dev->full, DT_ZOOM_FIT, 0.0f, 0, -1.0f, -1.0f, TRUE);
    dt_dev_pixelpipe_rebuild(self->dev);
    dt_dev_invalidate_all(self->dev);
  }

  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_METADATA_CHANGED, DT_METADATA_SIGNAL_NEW_VALUE);
  dt_collection_update_query(darktable.collection, DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF, NULL);
  DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_DEVELOP_MIPMAP_UPDATED, curr_id);
  dt_control_queue_redraw();
  g->split_applying = FALSE;

  if(will_switch_to_first_frame)
  {
    if(undo_snap)
    {
      _dt_split_shared_flag_t *popped = _split_shared_flag_new();
      _dt_split_undo_snap_t *post_snap = _split_undo_snap_clone(undo_snap);
      undo_snap->popped_flag = _split_shared_flag_ref(popped);
      undo_snap->is_pre_switch = TRUE;
      _split_record_undo_item(undo_snap);
      if(post_snap)
      {
        post_snap->popped_flag = _split_shared_flag_ref(popped);
        _dt_split_post_switch_undo_t *ctx = g_malloc0(sizeof(_dt_split_post_switch_undo_t));
        ctx->target_id = frame_ids[0];
        ctx->undo_snap = post_snap;
        ctx->popped_flag = popped;
        ctx->deadline = dt_get_wtime() + 30.0;
        g_timeout_add(20, _split_record_undo_after_switch_idle, ctx);
      }
      else
      {
        _split_shared_flag_unref(popped);
      }
    }
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_VIEWMANAGER_THUMBTABLE_ACTIVATE, frame_ids[0]);
  }
  else
  {
    _split_record_undo_item(undo_snap);
  }
  if(exit_ui)
    dt_toast_log(_("split into %d frames (sequence grouped in filmstrip & lighttable)"), fn);
  else
    dt_toast_log(_("updated frame sequence (%d frames)"), fn);
}

static void _split_execute_clicked(GtkWidget *w, dt_iop_module_t *self)
{
  _split_apply_boxes(self, TRUE);
}

static void _crop_notebook_switched(GtkNotebook *nb, GtkWidget *page, guint page_num, dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self ? self->gui_data : NULL;
  if(!g || g->split_applying) return;
  const gboolean was_split = g->split_mode;
  g->split_mode = (page_num == 1);
  if(g->split_mode)
  {
    if(!self->enabled && self->off)
    {
      const gboolean prev_sup = g->split_suppress_commit;
      const gboolean prev_app = g->split_applying;
      g->split_suppress_commit = TRUE;
      g->split_applying = TRUE;
      gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(self->off), TRUE);
      g->split_applying = prev_app;
      g->split_suppress_commit = prev_sup;
    }
    g->split_mode = TRUE;
    dt_iop_request_focus(self);
    if(g->split_count == 0)
      _split_reload_from_group(self);
    if(self->dev)
    {
      DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_PREVIEW_PIPE_FINISHED, _event_preview_updated_callback);
      if(!was_split)
      {
        if(self->dev->preview_pipe)
          dt_dev_pixelpipe_cache_flush(self->dev->preview_pipe);
        dt_dev_invalidate_all(self->dev);
      }
    }
    if(!g->split_format_user_set && self->dev
       && g->split_detected_imgid != self->dev->image_storage.id)
      _split_analyze_strip(self, FALSE, TRUE);
    _split_update_status(self);
  }
  else if(was_split && g->split_loaded_from_sequence && g->split_seq_modified && g->split_count >= 1)
  {
    _split_apply_boxes(self, FALSE);
    return;
  }
  dt_control_queue_redraw_center();
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = IOP_GUI_ALLOC(crop);

  g->aspect_list = NULL;
  g->clip_x = g->clip_y = g->handle_x = g->handle_y = 0.0;
  g->clip_w = g->clip_h = 1.0;
  g->clip_max_x = g->clip_max_y = 0.0;
  g->clip_max_w = g->clip_max_h = 1.0;
  g->clip_max_pipe_hash = DT_INVALID_HASH;
  g->cropping = GRAB_CENTER;
  g->shift_hold = FALSE;
  g->ctrl_hold = FALSE;
  g->preview_ready = FALSE;
  g->split_hover_idx = -1;
  g->split_hover_grab = GRAB_NONE;
  g->split_detected_imgid = NO_IMGID;
  g->preview_imgid = NO_IMGID;
  g->preview_inverted_upstream = FALSE;

  dt_iop_crop_aspect_t aspects[] = {
    { _("freehand"), 0, 0 },
    { _("original image"), 1, 0 },
    { _("square"), 1, 1 },
    { _("10:8 in print"), 2445, 2032 },
    { _("5:4, 4x5, 8x10"), 5, 4 },
    { _("11x14"), 14, 11 },
    { _("45x35, portrait"), 45, 35 },
    { _("8.5x11, letter"), 110, 85 },
    { _("4:3, VGA, TV"), 4, 3 },
    { _("5x7"), 7, 5 },
    { _("ISO 216, DIN 476, A4"), 14142136, 10000000 },
    { _("3:2, 4x6, 35mm"), 3, 2 },
    { _("6:7, 120 6x7"), 7, 6 },
    { _("16:10, 8x5"), 16, 10 },
    { _("golden cut"), 16180340, 10000000 },
    { _("16:9, HDTV"), 16, 9 },
    { _("widescreen"), 185, 100 },
    { _("1.91:1"), 1080, 566 },
    { _("2:1, Univisium"), 2, 1 },
    { _("CinemaScope"), 235, 100 },
    { _("21:9"), 237, 100 },
    { _("anamorphic"), 239, 100 },
    { _("65:24, XPan"), 65, 24 },
    { _("3:1, panorama"), 300, 100 },
  };

  const int aspects_count = sizeof(aspects) / sizeof(dt_iop_crop_aspect_t);

  for(int i = 0; i < aspects_count; i++)
  {
    dt_iop_crop_aspect_t *aspect = g_malloc(sizeof(dt_iop_crop_aspect_t));
    aspect->name = _aspect_format(aspects[i].name, aspects[i].d, aspects[i].n);
    aspect->d = aspects[i].d;
    aspect->n = aspects[i].n;
    g->aspect_list = g_list_append(g->aspect_list, aspect);
  }

  // add custom presets from config to the list
  GSList *custom_aspects =
    dt_conf_all_string_entries("plugins/darkroom/clipping/extra_aspect_ratios");
  for(GSList *iter = custom_aspects; iter; iter = g_slist_next(iter))
  {
    dt_conf_string_entry_t *nv = iter->data;

    const char *c = nv->value;
    const char *end = nv->value + strlen(nv->value);
    while(*c != ':' && *c != '/' && c < end) c++;
    if(c < end - 1)
    {
      c++;
      int d = atoi(nv->value);
      int n = atoi(c);
      // some sanity check
      if(n == 0 || d == 0)
      {
        dt_print(DT_DEBUG_ALWAYS,
                 "invalid ratio format for `%s'. it should be \"number:number\"",
                 nv->key);
        dt_control_log
          (_("invalid ratio format for `%s'. it should be \"number:number\""),
           nv->key);
        continue;
      }
      dt_iop_crop_aspect_t *aspect = g_malloc(sizeof(dt_iop_crop_aspect_t));
      // aspects d/n must always be d>=n to be correctly applied
      aspect->d = d > n ? d : n;
      aspect->n = d > n ? n : d;
      aspect->name = _aspect_format(nv->key, aspect->d, aspect->n);
      g->aspect_list = g_list_append(g->aspect_list, aspect);
    }
    else
    {
      dt_print(DT_DEBUG_ALWAYS,
               "invalid ratio format for `%s'. it should be \"number:number\"",
               nv->key);
      dt_control_log
        (_("invalid ratio format for `%s'. it should be \"number:number\""),
         nv->key);
      continue;
    }
  }
  g_slist_free_full(custom_aspects, dt_conf_string_entry_free);


  g->aspect_list = g_list_sort(g->aspect_list, (GCompareFunc)_aspect_ratio_cmp);

  // remove duplicates from the aspect ratio list
  int d = ((dt_iop_crop_aspect_t *)g->aspect_list->data)->d + 1;
  int n = ((dt_iop_crop_aspect_t *)g->aspect_list->data)->n + 1;
  for(GList *iter = g->aspect_list; iter; iter = g_list_next(iter))
  {
    dt_iop_crop_aspect_t *aspect = iter->data;
    const int dd = MIN(aspect->d, aspect->n);
    const int nn = MAX(aspect->d, aspect->n);
    if(dd == d && nn == n)
    {
      // same as the last one, remove this entry
      g_free(aspect->name);
      GList *prev = g_list_previous(iter);
      g->aspect_list = g_list_delete_link(g->aspect_list, iter);
      // it should never be NULL as the 1st element can't be a
      // duplicate, but better safe than sorry
      iter = prev ? prev : g->aspect_list;
    }
    else
    {
      d = dd;
      n = nn;
    }
  }

  g->aspect_presets = dt_bauhaus_combobox_new(self);
  dt_bauhaus_combobox_set_editable(g->aspect_presets, 1);
  dt_bauhaus_widget_set_label(g->aspect_presets, NULL, N_("aspect"));

  for(GList *iter = g->aspect_list; iter; iter = g_list_next(iter))
  {
    const dt_iop_crop_aspect_t *aspect = iter->data;
    dt_bauhaus_combobox_add(g->aspect_presets, aspect->name);
  }

  dt_bauhaus_combobox_set(g->aspect_presets, 0);

  g_signal_connect(G_OBJECT(g->aspect_presets), "value-changed",
                   G_CALLBACK(_event_aspect_presets_changed), self);

  gtk_widget_set_tooltip_text
    (g->aspect_presets,
     _("set the aspect ratio\n"
       "the list is sorted: from most square to least square\n"
       "to enter custom aspect ratio open the combobox and type ratio in x:y"
       " or decimal format"));
  dt_bauhaus_widget_set_quad(g->aspect_presets,
                             self,
                             dtgtk_cairo_paint_aspectflip,
                             FALSE,
                             _event_aspect_flip,
                             _("flip crop orientation between horizontal and vertical"));

  GtkWidget *box_enabled = dt_gui_vbox(g->aspect_presets);

  // we put margins values under an expander
  dt_gui_new_collapsible_section
    (&g->cs,
     "plugins/darkroom/crop/expand_margins",
     _("margins"),
     GTK_BOX(box_enabled),
     DT_ACTION(self));

  self->widget = GTK_WIDGET(g->cs.container);

  g->cx = dt_bauhaus_slider_from_params(self, "cx");
  dt_bauhaus_slider_set_digits(g->cx, 4);
  dt_bauhaus_slider_set_format(g->cx, "%");
  gtk_widget_set_tooltip_text(g->cx,
                              _("the left margin cannot overlap with the right margin"));

  g->cw = dt_bauhaus_slider_from_params(self, "cw");
  dt_bauhaus_slider_set_digits(g->cw, 4);
  dt_bauhaus_slider_set_factor(g->cw, -100.0);
  dt_bauhaus_slider_set_offset(g->cw, 100.0);
  dt_bauhaus_slider_set_format(g->cw, "%");
  gtk_widget_set_tooltip_text(g->cw,
                              _("the right margin cannot overlap with the left margin"));

  g->cy = dt_bauhaus_slider_from_params(self, "cy");
  dt_bauhaus_slider_set_digits(g->cy, 4);
  dt_bauhaus_slider_set_format(g->cy, "%");
  gtk_widget_set_tooltip_text(g->cy,
                              _("the top margin cannot overlap with the bottom margin"));

  g->ch = dt_bauhaus_slider_from_params(self, "ch");
  dt_bauhaus_slider_set_digits(g->ch, 4);
  dt_bauhaus_slider_set_factor(g->ch, -100.0);
  dt_bauhaus_slider_set_offset(g->ch, 100.0);
  dt_bauhaus_slider_set_format(g->ch, "%");
  gtk_widget_set_tooltip_text(g->ch,
                              _("the bottom margin cannot overlap with the top margin"));

  /* Restore self->widget to margins container cleanly, then pack into Tab 0 of dt_ui_notebook */
  self->widget = GTK_WIDGET(g->cs.container);

  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);

  GtkWidget *tab0_box = self->widget = dt_ui_notebook_page(g->notebook, C_("tab", "crop & rotate"),
                                                            _("crop, rotate & perspective"));
  gtk_box_set_spacing(GTK_BOX(tab0_box), DT_PIXEL_APPLY_DPI(2));

  /* --- Section 1: Quick Orientation (90 deg Rotate + Flip, proxying flip.c) --- */
  dt_gui_box_add(tab0_box, dt_ui_section_label_new(C_("section", "orientation")));
  GtkWidget *orient_row = dt_gui_hbox();
  gtk_box_set_spacing(GTK_BOX(orient_row), DT_PIXEL_APPLY_DPI(4));
  GtkWidget *btn_ccw = dt_iop_button_new(self, N_("rotate 90° left"),
                                         G_CALLBACK(_crop_orient_ccw_clicked), FALSE, 0, 0,
                                         dtgtk_cairo_paint_refresh, 0, orient_row);
  GtkWidget *btn_cw  = dt_iop_button_new(self, N_("rotate 90° right"),
                                         G_CALLBACK(_crop_orient_cw_clicked), FALSE, 0, 0,
                                         dtgtk_cairo_paint_refresh, 1, orient_row);
  GtkWidget *btn_fh  = dt_iop_button_new(self, N_("flip horizontal"),
                                         G_CALLBACK(_crop_flip_h_clicked), FALSE, 0, 0,
                                         dtgtk_cairo_paint_flip, 1, orient_row);
  GtkWidget *btn_fv  = dt_iop_button_new(self, N_("flip vertical"),
                                         G_CALLBACK(_crop_flip_v_clicked), FALSE, 0, 0,
                                         dtgtk_cairo_paint_flip, 0, orient_row);
  gtk_widget_set_tooltip_text(btn_ccw, _("rotate 90 degrees counter-clockwise"));
  gtk_widget_set_tooltip_text(btn_cw,  _("rotate 90 degrees clockwise"));
  gtk_widget_set_tooltip_text(btn_fh,  _("flip horizontally"));
  gtk_widget_set_tooltip_text(btn_fv,  _("flip vertically"));
  dt_gui_box_add(tab0_box, orient_row);

  /* --- Section 2: Aspect & Framing (original crop.c controls) --- */
  dt_gui_box_add(tab0_box, dt_ui_section_label_new(C_("section", "framing")));
  dt_gui_box_add(tab0_box, box_enabled);

  /* --- Section 3: Straighten & Perspective (proxying ashift.c, Lightroom-style) --- */
  dt_gui_box_add(tab0_box, dt_ui_section_label_new(C_("section", "straighten & perspective")));

  g->rot_slider = dt_bauhaus_slider_new_with_range_and_feedback(self, -15.0f, 15.0f, 0.05f, 0.0f, 2, 1);
  dt_bauhaus_slider_set_hard_min(g->rot_slider, -45.0f);
  dt_bauhaus_slider_set_hard_max(g->rot_slider, 45.0f);
  dt_bauhaus_slider_set_format(g->rot_slider, "°");
  dt_bauhaus_slider_set_factor(g->rot_slider, -1.0f);
  dt_bauhaus_widget_set_label(g->rot_slider, NULL, N_("straighten angle"));
  gtk_widget_set_tooltip_text(g->rot_slider,
                              _("rotate image to straighten horizon or film border.\n"
                                "click the ruler icon or right-click drag on image to draw a level line."));
  dt_bauhaus_widget_set_quad(g->rot_slider, self, dtgtk_cairo_paint_linear_scale, TRUE,
                             _crop_straighten_toggle_cb,
                             _("draw straighten line on image (or right-click drag)"));
  g_signal_connect(G_OBJECT(g->rot_slider), "value-changed",
                   G_CALLBACK(_crop_transform_slider_changed), self);
  dt_gui_box_add(tab0_box, g->rot_slider);

  g->persp_v_slider = dt_bauhaus_slider_new_with_range_and_feedback(self, -1.0f, 1.0f, 0.01f, 0.0f, 2, 1);
  dt_bauhaus_slider_set_hard_min(g->persp_v_slider, -2.0f);
  dt_bauhaus_slider_set_hard_max(g->persp_v_slider, 2.0f);
  dt_bauhaus_slider_set_factor(g->persp_v_slider, 100.0f);
  dt_bauhaus_slider_set_digits(g->persp_v_slider, 1);
  dt_bauhaus_widget_set_label(g->persp_v_slider, NULL, N_("vertical perspective"));
  gtk_widget_set_tooltip_text(g->persp_v_slider, _("correct vertical keystone / lens tilt"));
  g_signal_connect(G_OBJECT(g->persp_v_slider), "value-changed",
                   G_CALLBACK(_crop_transform_slider_changed), self);
  dt_gui_box_add(tab0_box, g->persp_v_slider);

  g->persp_h_slider = dt_bauhaus_slider_new_with_range_and_feedback(self, -1.0f, 1.0f, 0.01f, 0.0f, 2, 1);
  dt_bauhaus_slider_set_hard_min(g->persp_h_slider, -2.0f);
  dt_bauhaus_slider_set_hard_max(g->persp_h_slider, 2.0f);
  dt_bauhaus_slider_set_factor(g->persp_h_slider, 100.0f);
  dt_bauhaus_slider_set_digits(g->persp_h_slider, 1);
  dt_bauhaus_widget_set_label(g->persp_h_slider, NULL, N_("horizontal perspective"));
  gtk_widget_set_tooltip_text(g->persp_h_slider, _("correct horizontal keystone / oblique camera angle"));
  g_signal_connect(G_OBJECT(g->persp_h_slider), "value-changed",
                   G_CALLBACK(_crop_transform_slider_changed), self);
  dt_gui_box_add(tab0_box, g->persp_h_slider);

  g->auto_crop_chk = gtk_check_button_new_with_label(_("constrain crop to image"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->auto_crop_chk), TRUE);
  gtk_widget_set_tooltip_text(g->auto_crop_chk,
                              _("automatically crop out black triangles created by rotation or perspective"));
  g_signal_connect(G_OBJECT(g->auto_crop_chk), "toggled",
                   G_CALLBACK(_crop_transform_slider_changed), self);
  dt_gui_box_add(tab0_box, g->auto_crop_chk);

  /* Lightroom Upright quick buttons */
  GtkWidget *upright_row = dt_gui_hbox();
  GtkWidget *btn_u_lvl = dt_iop_button_new(self, N_("auto level"), G_CALLBACK(_crop_upright_level), FALSE, 0, 0, NULL, 0, upright_row);
  GtkWidget *btn_u_ver = dt_iop_button_new(self, N_("auto vertical"), G_CALLBACK(_crop_upright_vertical), FALSE, 0, 0, NULL, 0, upright_row);
  GtkWidget *btn_u_all = dt_iop_button_new(self, N_("auto full"), G_CALLBACK(_crop_upright_full), FALSE, 0, 0, NULL, 0, upright_row);
  GtkWidget *btn_u_rst = dt_iop_button_new(self, N_("reset transform"), G_CALLBACK(_crop_upright_reset), FALSE, 0, 0, NULL, 0, upright_row);
  gtk_widget_set_tooltip_text(btn_u_lvl, _("automatically straighten horizontal/vertical lines"));
  gtk_widget_set_tooltip_text(btn_u_ver, _("automatically correct vertical perspective"));
  gtk_widget_set_tooltip_text(btn_u_all, _("automatically correct full perspective and level"));
  gtk_widget_set_tooltip_text(btn_u_rst, _("reset rotation and perspective to zero"));
  dt_gui_box_add(tab0_box, upright_row);

  /* --- Tab 1: Film-Strip Splitter (SilverFast + Lightroom Stack workflow) --- */
  GtkWidget *tab1_box = self->widget = dt_ui_notebook_page(g->notebook, N_("film strip split"),
                                                            _("split film strip into frame sequence"));
  gtk_box_set_spacing(GTK_BOX(tab1_box), DT_PIXEL_APPLY_DPI(4));
  dt_gui_box_add(tab1_box, dt_ui_section_label_new(C_("section", "strip framing")));

  g->split_aspect = dt_bauhaus_combobox_new(self);
  dt_bauhaus_widget_set_label(g->split_aspect, NULL, N_("frame format"));
  dt_bauhaus_combobox_add(g->split_aspect, _("freehand"));
  dt_bauhaus_combobox_add(g->split_aspect, _("35mm full (3:2)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("35mm half (3:4)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("XPan (65:24)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("120 6x4.5 (4:3)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("120 6x6 (1:1)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("120 6x7 (7:6)"));
  dt_bauhaus_combobox_add(g->split_aspect, _("120 6x9 (3:2)"));
  dt_bauhaus_combobox_set(g->split_aspect, 1);
  g->split_aspect_idx = 1;
  g->split_aspect_portrait = FALSE;
  g_signal_connect(G_OBJECT(g->split_aspect), "value-changed",
                   G_CALLBACK(_split_aspect_changed), self);
  dt_bauhaus_widget_set_quad(g->split_aspect, self, dtgtk_cairo_paint_aspectflip, FALSE,
                             _split_aspect_flip_clicked,
                             _("flip frame box orientation between landscape and portrait"));
  dt_gui_box_add(tab1_box, g->split_aspect);

  g->split_rot_combo = dt_bauhaus_combobox_new(self);
  dt_bauhaus_widget_set_label(g->split_rot_combo, NULL, N_("frame rotation"));
  dt_bauhaus_combobox_add(g->split_rot_combo, _("no rotation (0°)"));
  dt_bauhaus_combobox_add(g->split_rot_combo, _("rotate 90° left"));
  dt_bauhaus_combobox_add(g->split_rot_combo, _("rotate 90° right"));
  dt_bauhaus_combobox_add(g->split_rot_combo, _("rotate 180°"));
  dt_bauhaus_combobox_set(g->split_rot_combo, 0);
  gtk_widget_set_tooltip_text(g->split_rot_combo, _("rotate selected frame 0° / left 90° / right 90° / 180° when splitting"));
  g_signal_connect(G_OBJECT(g->split_rot_combo), "value-changed",
                   G_CALLBACK(_split_rot_combo_changed), self);
  dt_bauhaus_widget_set_quad(g->split_rot_combo, self, dtgtk_cairo_paint_refresh, FALSE,
                             _split_rot_reset_quad_clicked,
                             _("reset selected frame rotation to 0°"));
  dt_gui_box_add(tab1_box, g->split_rot_combo);

  GtkWidget *split_row1 = dt_gui_hbox();
  gtk_box_set_spacing(GTK_BOX(split_row1), DT_PIXEL_APPLY_DPI(4));
  GtkWidget *btn_auto_det = dt_iop_button_new(self, N_("auto-detect frames"),
                                              G_CALLBACK(_split_auto_detect_clicked), FALSE, 0, 0,
                                              NULL, 0, split_row1);
  GtkWidget *btn_clone = dt_iop_button_new(self, N_("+ duplicate next frame"),
                                           G_CALLBACK(_split_clone_next_clicked), FALSE, GDK_KEY_d, GDK_SHIFT_MASK,
                                           NULL, 0, split_row1);
  gtk_widget_set_tooltip_text(btn_auto_det, _("automatically detect frames along the film strip using optical-density valleys"));
  gtk_widget_set_tooltip_text(btn_clone, _("clone selected frame box using smart learned pitch (Shift+D)"));
  dt_gui_box_add(tab1_box, split_row1);

  GtkWidget *split_row2 = dt_gui_hbox();
  gtk_box_set_spacing(GTK_BOX(split_row2), DT_PIXEL_APPLY_DPI(4));
  GtkWidget *btn_del = dt_iop_button_new(self, N_("delete box"), G_CALLBACK(_split_delete_box_clicked), FALSE, 0, 0, NULL, 0, split_row2);
  GtkWidget *btn_clr = dt_iop_button_new(self, N_("clear all"), G_CALLBACK(_split_clear_all_clicked), FALSE, 0, 0, NULL, 0, split_row2);
  gtk_widget_set_tooltip_text(btn_del, _("delete selected frame box (Backspace / Delete)"));
  dt_gui_box_add(tab1_box, split_row2);

  g->split_link_size = TRUE;
  g->split_link_chk = gtk_check_button_new_with_label(_("link all frame box sizes"));
  gtk_widget_set_margin_top(g->split_link_chk, DT_PIXEL_APPLY_DPI(4));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->split_link_chk), TRUE);
  g_signal_connect(G_OBJECT(g->split_link_chk), "toggled", G_CALLBACK(_split_link_toggled), self);
  dt_gui_box_add(tab1_box, g->split_link_chk);

  g->split_auto_dmax = dt_conf_key_exists("plugins/darkroom/crop/split_auto_dmax")
    ? dt_conf_get_bool("plugins/darkroom/crop/split_auto_dmax") : TRUE;
  g->split_auto_wb_high = dt_conf_key_exists("plugins/darkroom/crop/split_auto_wb_high")
    ? dt_conf_get_bool("plugins/darkroom/crop/split_auto_wb_high") : TRUE;
  g->split_auto_offset = dt_conf_key_exists("plugins/darkroom/crop/split_auto_offset")
    ? dt_conf_get_bool("plugins/darkroom/crop/split_auto_offset") : TRUE;

  GtkWidget *auto_row = dt_gui_hbox();
  gtk_box_set_spacing(GTK_BOX(auto_row), DT_PIXEL_APPLY_DPI(4));
  GtkWidget *auto_lbl = gtk_label_new(_("auto fine-tune:"));
  gtk_label_set_xalign(GTK_LABEL(auto_lbl), 0.0f);
  gtk_box_pack_start(GTK_BOX(auto_row), auto_lbl, FALSE, FALSE, 0);

  g->split_auto_dmax_chk = gtk_check_button_new_with_label(_("Dmax"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->split_auto_dmax_chk), g->split_auto_dmax);
  gtk_widget_set_tooltip_text(g->split_auto_dmax_chk,
                              _("auto fine-tune Dmax inside an 8% safe inner margin of each frame box"));
  g_signal_connect(G_OBJECT(g->split_auto_dmax_chk), "toggled", G_CALLBACK(_split_auto_dmax_toggled), self);
  gtk_box_pack_start(GTK_BOX(auto_row), g->split_auto_dmax_chk, FALSE, FALSE, 0);

  g->split_auto_wb_high_chk = gtk_check_button_new_with_label(C_("split_auto", "highlights"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->split_auto_wb_high_chk), g->split_auto_wb_high);
  gtk_widget_set_tooltip_text(g->split_auto_wb_high_chk,
                              _("auto fine-tune highlight white balance inside an 8% safe inner margin of each frame box"));
  g_signal_connect(G_OBJECT(g->split_auto_wb_high_chk), "toggled", G_CALLBACK(_split_auto_wb_high_toggled), self);
  gtk_box_pack_start(GTK_BOX(auto_row), g->split_auto_wb_high_chk, FALSE, FALSE, 0);

  g->split_auto_offset_chk = gtk_check_button_new_with_label(_("shadow offset"));
  gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(g->split_auto_offset_chk), g->split_auto_offset);
  gtk_widget_set_tooltip_text(g->split_auto_offset_chk,
                              _("auto fine-tune shadow color offset inside an 8% safe inner margin of each frame box"));
  g_signal_connect(G_OBJECT(g->split_auto_offset_chk), "toggled", G_CALLBACK(_split_auto_offset_toggled), self);
  gtk_box_pack_start(GTK_BOX(auto_row), g->split_auto_offset_chk, FALSE, FALSE, 0);

  dt_gui_box_add(tab1_box, auto_row);

  g->split_exec_btn = dt_iop_button_new(self, N_("split into frame sequence"),
                                        G_CALLBACK(_split_execute_clicked), FALSE, 0, 0,
                                        NULL, 0, tab1_box);
  gtk_widget_set_margin_top(g->split_exec_btn, DT_PIXEL_APPLY_DPI(2));
  gtk_widget_set_margin_bottom(g->split_exec_btn, DT_PIXEL_APPLY_DPI(6));
  gtk_widget_set_tooltip_text(g->split_exec_btn,
                              _("create grouped zero-disk-space virtual copies for each box,\n"
                                "apply per-frame crop/rotation/Dmax, and stack in filmstrip (Enter)"));

  /* Prevent split-tab buttons/checkboxes from stealing Enter key focus after clicks */
  gtk_widget_set_can_focus(btn_auto_det, FALSE);
  gtk_widget_set_can_focus(btn_clone, FALSE);
  gtk_widget_set_can_focus(btn_del, FALSE);
  gtk_widget_set_can_focus(btn_clr, FALSE);
  gtk_widget_set_can_focus(g->split_link_chk, FALSE);
  gtk_widget_set_can_focus(g->split_auto_dmax_chk, FALSE);
  gtk_widget_set_can_focus(g->split_auto_wb_high_chk, FALSE);
  gtk_widget_set_can_focus(g->split_auto_offset_chk, FALSE);
  gtk_widget_set_can_focus(g->split_exec_btn, FALSE);

  /* Connect switch-page signal and expose dt_ui_notebook as self->widget */
  g_signal_connect(G_OBJECT(g->notebook), "switch-page", G_CALLBACK(_crop_notebook_switched), self);

  self->widget = GTK_WIDGET(g->notebook);
  _split_update_status(self);

  darktable.develop->cropping.flip_handler = self;
  darktable.develop->cropping.flip_callback = _crop_handle_flip;
  darktable.develop->cropping_ext.ashift_changed_notify = _crop_ashift_changed_notify;
  darktable.develop->cropping_ext.split_delete_selected_box = _crop_split_delete_selected_box;
  darktable.develop->cropping_ext.split_confirm_execute = _crop_split_confirm_execute;

  dt_shortcut_register(DT_ACTION(self->so), 0, 0, GDK_KEY_c, 0);
}

static void _aspect_free(gpointer data)
{
  dt_iop_crop_aspect_t *aspect = (dt_iop_crop_aspect_t *)data;
  g_free(aspect->name);
  aspect->name = NULL;
  g_free(aspect);
}

void gui_cleanup(dt_iop_module_t *self)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  if(self->dev && self->dev->cropping_ext.ashift_changed_notify == _crop_ashift_changed_notify)
    self->dev->cropping_ext.ashift_changed_notify = NULL;
  if(self->dev && self->dev->cropping_ext.split_delete_selected_box == _crop_split_delete_selected_box)
    self->dev->cropping_ext.split_delete_selected_box = NULL;
  if(self->dev && self->dev->cropping_ext.split_confirm_execute == _crop_split_confirm_execute)
    self->dev->cropping_ext.split_confirm_execute = NULL;
  dt_free_align(g->preview_buf);
  g->preview_buf = NULL;
  g->preview_cap = 0;
  g_list_free_full(g->aspect_list, _aspect_free);
  g->aspect_list = NULL;
}

static _grab_region_t _gui_get_grab(float pzx,
                                    float pzy,
                                    dt_iop_crop_gui_data_t *g,
                                    const float border,
                                    const float wd,
                                    const float ht)
{
  _grab_region_t grab = GRAB_NONE;
  if(!(pzx < g->clip_x
       || pzx > g->clip_x + g->clip_w
       || pzy < g->clip_y
       || pzy > g->clip_y + g->clip_h))
  {
    // we are inside the crop box
    grab = GRAB_CENTER;

    float h_border = border / wd;
    float v_border = border / ht;
    if(!(g->clip_x || g->clip_y || g->clip_w != 1.0f || g->clip_h != 1.0f))
      h_border = v_border = 0.45;

    if(pzx >= g->clip_x && pzx < g->clip_x + h_border && pzx - g->clip_x < 0.5 * g->clip_w)
      grab |= GRAB_LEFT; // left border
    else if(pzx <= g->clip_x + g->clip_w && pzx > (g->clip_w + g->clip_x) - h_border)
      grab |= GRAB_RIGHT; // right border

    if(pzy >= g->clip_y && pzy < g->clip_y + v_border && pzy - g->clip_y < 0.5 * g->clip_h)
      grab |= GRAB_TOP;  // top border
    else if(pzy <= g->clip_y + g->clip_h && pzy > (g->clip_h + g->clip_y) - v_border)
      grab |= GRAB_BOTTOM; // bottom border
  }
  return grab;
}

// draw guides and handles over the image
void gui_post_expose(dt_iop_module_t *self,
                     cairo_t *cr,
                     const float wd,
                     const float ht,
                     const float pzx,
                     const float pzy,
                     const float zoom_scale)
{
  dt_develop_t *dev = self->dev;
  dt_iop_crop_gui_data_t *g = self->gui_data;

  // is this expose enforced by another module in focus?
  const gboolean external = dev->gui_module != self;
  const gboolean dimmed = dt_iop_color_picker_is_visible(dev) || external;

  // we don't do anything if the image is not ready within crop module
  // and we don't have visualizing enforced by other modules
  if((dev->full.pipe->changed & DT_DEV_PIPE_REMOVE
          || self->dev->preview_pipe->loading)
      && !external)
    return;

  if(g->split_mode && !external)
  {
    /* cr is already scaled by zoom_scale (preview-pipe to screen pixels) in darkroom.c */
    const float render_scale = fmaxf(zoom_scale, 1e-4f);

    /* Dim outer strip & highlight all boxed frames via even-odd fill only when boxes exist */
    cairo_save(cr);
    if(g->split_count > 0)
    {
      cairo_set_source_rgba(cr, 0.12, 0.12, 0.12, 0.62);
      cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
      cairo_rectangle(cr, 0.0, 0.0, wd, ht);
      for(int i = 0; i < g->split_count; i++)
      {
        const dt_crop_split_box_t *b = &g->split_boxes[i];
        cairo_rectangle(cr, b->x * wd, b->y * ht, b->w * wd, b->h * ht);
      }
      cairo_fill(cr);
    }

    const double lw = DT_PIXEL_APPLY_DPI(1.5) / render_scale;
    for(int i = 0; i < g->split_count; i++)
    {
      const dt_crop_split_box_t *b = &g->split_boxes[i];
      const gboolean sel = (i == g->split_sel);
      const double box_scr_min = fmin(b->w * wd, b->h * ht) * render_scale;
      cairo_set_line_width(cr, sel ? lw * 1.25 : lw * 0.85);
      if(sel) cairo_set_source_rgba(cr, 1.0, 0.62, 0.12, 0.98);
      else    cairo_set_source_rgba(cr, 0.90, 0.95, 1.0, 0.85);
      cairo_rectangle(cr, b->x * wd, b->y * ht, b->w * wd, b->h * ht);
      cairo_stroke(cr);

      if(sel)
      {
        /* Subtle rule-of-thirds inside selected frame + corner brackets + mid-edge handles */
        cairo_set_line_width(cr, lw * 0.45);
        cairo_set_source_rgba(cr, 1.0, 0.62, 0.12, 0.40);
        for(int k = 1; k <= 2; k++)
        {
          cairo_move_to(cr, (b->x + b->w * k / 3.0) * wd, b->y * ht);
          cairo_line_to(cr, (b->x + b->w * k / 3.0) * wd, (b->y + b->h) * ht);
          cairo_move_to(cr, b->x * wd, (b->y + b->h * k / 3.0) * ht);
          cairo_line_to(cr, (b->x + b->w) * wd, (b->y + b->h * k / 3.0) * ht);
        }
        cairo_stroke(cr);

        const double x0 = b->x * wd, y0 = b->y * ht, x1 = (b->x + b->w) * wd, y1 = (b->y + b->h) * ht;
        const double cx = 0.5 * (x0 + x1), cy = 0.5 * (y0 + y1);
        const double c = CLAMP(0.13 * box_scr_min, DT_PIXEL_APPLY_DPI(7.0), DT_PIXEL_APPLY_DPI(15.0)) / render_scale;
        const double e_bar = CLAMP(0.09 * box_scr_min, DT_PIXEL_APPLY_DPI(5.0), DT_PIXEL_APPLY_DPI(11.0)) / render_scale;
        const _grab_region_t act_h = (g->split_grab != GRAB_NONE && g->split_grab != GRAB_ALL)
          ? g->split_grab
          : ((g->split_hover_idx == i) ? g->split_hover_grab : GRAB_NONE);

        const _grab_region_t corners[4] = { GRAB_TOP_LEFT, GRAB_TOP_RIGHT, GRAB_BOTTOM_LEFT, GRAB_BOTTOM_RIGHT };
        const double cx_arr[4] = { x0, x1, x0, x1 };
        const double cy_arr[4] = { y0, y0, y1, y1 };
        const double sx_arr[4] = {  1, -1,  1, -1 };
        const double sy_arr[4] = {  1,  1, -1, -1 };
        for(int k = 0; k < 4; k++)
        {
          const gboolean hot = (act_h == corners[k]);
          cairo_set_line_width(cr, hot ? lw * 2.1 : lw * 1.55);
          if(hot) cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
          else    cairo_set_source_rgba(cr, 1.0, 0.76, 0.26, 1.0);
          cairo_move_to(cr, cx_arr[k], cy_arr[k] + sy_arr[k] * c);
          cairo_line_to(cr, cx_arr[k], cy_arr[k]);
          cairo_line_to(cr, cx_arr[k] + sx_arr[k] * c, cy_arr[k]);
          cairo_stroke(cr);
        }

        /* Mid-edge handles (Top, Bottom, Left, Right) */
        const _grab_region_t edges[4] = { GRAB_TOP, GRAB_BOTTOM, GRAB_LEFT, GRAB_RIGHT };
        for(int k = 0; k < 4; k++)
        {
          const gboolean hot = (act_h == edges[k]);
          cairo_set_line_width(cr, hot ? lw * 2.1 : lw * 1.50);
          if(hot) cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
          else    cairo_set_source_rgba(cr, 1.0, 0.76, 0.26, 0.92);
          if(k == 0)      { cairo_move_to(cr, cx - e_bar, y0); cairo_line_to(cr, cx + e_bar, y0); }
          else if(k == 1) { cairo_move_to(cr, cx - e_bar, y1); cairo_line_to(cr, cx + e_bar, y1); }
          else if(k == 2) { cairo_move_to(cr, x0, cy - e_bar); cairo_line_to(cr, x0, cy + e_bar); }
          else            { cairo_move_to(cr, x1, cy - e_bar); cairo_line_to(cr, x1, cy + e_bar); }
          cairo_stroke(cr);
        }
      }

      /* Frame index badge (#1, #2, ...) */
      const double font_scr = CLAMP(0.10 * box_scr_min, DT_PIXEL_APPLY_DPI(9.0), DT_PIXEL_APPLY_DPI(11.5));
      PangoFontDescription *desc = dt_gui_get_font();
      pango_font_description_set_weight(desc, PANGO_WEIGHT_BOLD);
      pango_font_description_set_absolute_size(desc, font_scr * PANGO_SCALE / render_scale);
      PangoLayout *layout = pango_cairo_create_layout(cr);
      pango_layout_set_font_description(layout, desc);
      char badge[32];
      if(b->rot_deg != 0)
        snprintf(badge, sizeof(badge), "#%d (%s)", i + 1, _rot_deg_short_label(b->rot_deg));
      else
        snprintf(badge, sizeof(badge), "#%d", i + 1);
      pango_layout_set_text(layout, badge, -1);
      PangoRectangle ink;
      pango_layout_get_pixel_extents(layout, NULL, &ink);
      const double pad = CLAMP(0.025 * box_scr_min, DT_PIXEL_APPLY_DPI(2.0), DT_PIXEL_APPLY_DPI(3.5)) / render_scale;
      const double bx = b->x * wd + pad;
      const double by = b->y * ht + pad;
      if(sel) cairo_set_source_rgba(cr, 0.95, 0.55, 0.08, 0.92);
      else    cairo_set_source_rgba(cr, 0.15, 0.15, 0.18, 0.85);
      dt_gui_draw_rounded_rectangle(cr, ink.width + 2 * pad, ink.height + 2 * pad, bx, by);
      cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
      cairo_move_to(cr, bx + pad - ink.x, by + pad - ink.y);
      pango_cairo_show_layout(cr, layout);
      pango_font_description_free(desc);
      g_object_unref(layout);
    }
    cairo_restore(cr);
    return;
  }

  _aspect_apply(self, GRAB_HORIZONTAL | GRAB_VERTICAL);

  // draw cropping window
  const double fillc = dimmed ? 0.9 : 0.2;
  const double dashes = (dimmed ? 0.3 : 0.5) * DT_PIXEL_APPLY_DPI(5.0) / zoom_scale;
  const double effect = dimmed ? 0.6 : 1.0;

  if(_set_max_clip(self) && !dimmed)
  {
    cairo_set_source_rgba(cr, fillc, fillc, fillc, 1.0 - fillc);
    cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
    cairo_rectangle(cr, g->clip_max_x * wd, g->clip_max_y * ht,
                        g->clip_max_w * wd, g->clip_max_h * ht);
    cairo_rectangle(cr, g->clip_x * wd, g->clip_y * ht,
                        g->clip_w * wd, g->clip_h * ht);
    cairo_fill(cr);
  }

  if(g->clip_x > .0f || g->clip_y > .0f || g->clip_w < 1.0f || g->clip_h < 1.0f)
  {
    cairo_set_line_width(cr, dashes);
    cairo_rectangle(cr, g->clip_x * wd, g->clip_y * ht, g->clip_w * wd, g->clip_h * ht);
    dt_draw_set_color_overlay(cr, TRUE, effect);
    cairo_stroke(cr);
  }

  if(dimmed)
    return;

  // draw cropping window dimensions if first mouse button is pressed
  if(darktable.control->button_down && darktable.control->button_down_which == GDK_BUTTON_PRIMARY)
  {
    /* let's check for an exact dimension match using the ratio coeffs */
    dt_iop_crop_params_t *p = self->params;
    int procw, proch;
    dt_dev_get_processed_size(&dev->full, &procw, &proch);  // check for orientation ...

    const int width = floorf(procw * g->clip_w);
    const int height = floorf(proch * g->clip_h);

    int align_w = width >= height ? p->ratio_d : p->ratio_n;
    int align_h = width >= height ? p->ratio_n : p->ratio_d;
    const gboolean exact = _reduce_aligners(&align_w, &align_h);
    const int diff_w = exact ? (width  % align_w) : 0;
    const int diff_h = exact ? (height % align_h) : 0;

    dt_print(DT_DEBUG_EXPOSE | DT_DEBUG_VERBOSE,
      "[crop expose] proc %d x %d, %d x %d --> %d x %d, diff= %d %d",
      procw, proch, width, height, width - diff_w, height - diff_h, diff_w, diff_h);

    PangoLayout *layout;
    PangoRectangle ext;
    PangoFontDescription *desc = dt_gui_get_font();
    pango_font_description_set_weight(desc, PANGO_WEIGHT_BOLD);
    pango_font_description_set_absolute_size(desc, DT_PIXEL_APPLY_DPI(16) * PANGO_SCALE / zoom_scale);
    layout = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(layout, desc);

    char dimensions[64] = { '\0' };
    const double ratio = (double)(width - diff_w)/(height - diff_h);
    char ratio_str[15] = { '\0' };
    if(ratio<1)
      snprintf(ratio_str, sizeof(ratio_str), "(1 : %.2f)", (double)1/ratio);
    else if(ratio>1)
      snprintf(ratio_str, sizeof(ratio_str), "(%.2f : 1)", ratio);
    else
      snprintf(ratio_str, sizeof(ratio_str), "(1 : 1)");
    snprintf(dimensions, sizeof(dimensions), "%d x %d %s", width - diff_w, height - diff_h, ratio_str);

    pango_layout_set_text(layout, dimensions, -1);
    pango_layout_get_pixel_extents(layout, NULL, &ext);

    const double text_w = ext.width;
    const double text_h = DT_PIXEL_APPLY_DPI(16 + 2) / zoom_scale;
    const double margin = DT_PIXEL_APPLY_DPI(6) / zoom_scale;
    double xp = (g->clip_x + g->clip_w * .5f) * wd - text_w * .5f;
    double yp = (g->clip_y + g->clip_h * .5f) * ht - text_h * .5f;

    // ensure that the rendered string remains visible within the window bounds
    double x1, y1, x2, y2;
    cairo_clip_extents(cr, &x1, &y1, &x2, &y2);
    xp = CLAMP(xp, x1 + 2.0 * margin, x2 - text_w - 2.0 * margin);
    yp = CLAMP(yp, y1 + 2.0 * margin, y2 - text_h - 2.0 * margin);

    cairo_set_source_rgba(cr, .5, .5, .5, .9);
    dt_gui_draw_rounded_rectangle(cr, text_w + 2 * margin, text_h + 2 * margin, xp - margin, yp - margin);
    cairo_set_source_rgb(cr, .7, .7, .7);
    cairo_move_to(cr, xp, yp);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
  }

  cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(2.0) / zoom_scale);
  const double alpha = CLIP(1.0 - 0.5 * (dt_get_wtime() - g->focus_time));
  dt_draw_set_color_overlay(cr, TRUE, alpha);
  const double border = DT_PIXEL_APPLY_DPI(MIN(30.0, MIN(wd, ht) / 3.0)) / zoom_scale;

  cairo_move_to(cr, g->clip_x * wd + border, g->clip_y * ht);
  cairo_line_to(cr, g->clip_x * wd + border, (g->clip_y + g->clip_h) * ht);
  cairo_move_to(cr, (g->clip_x + g->clip_w) * wd - border, g->clip_y * ht);
  cairo_line_to(cr, (g->clip_x + g->clip_w) * wd - border, (g->clip_y + g->clip_h) * ht);
  cairo_move_to(cr, g->clip_x * wd, g->clip_y * ht + border);
  cairo_line_to(cr, (g->clip_x + g->clip_w) * wd, g->clip_y * ht + border);
  cairo_move_to(cr, g->clip_x * wd, (g->clip_y + g->clip_h) * ht - border);
  cairo_line_to(cr, (g->clip_x + g->clip_w) * wd, (g->clip_y + g->clip_h) * ht - border);
  cairo_stroke(cr);

  // draw crop area guides
  dt_guides_draw(cr,
                 g->clip_x * wd,
                 g->clip_y * ht,
                 g->clip_w * wd,
                 g->clip_h * ht,
                 zoom_scale);

  dt_draw_set_color_overlay(cr, TRUE, 1.0);

  const _grab_region_t grab = g->cropping
    ? g->cropping
    : _gui_get_grab(pzx, pzy, g, border, wd, ht);

  if(grab == GRAB_LEFT)
    cairo_rectangle(cr, g->clip_x * wd, g->clip_y * ht, border, g->clip_h * ht);
  if(grab == GRAB_TOP)
    cairo_rectangle(cr, g->clip_x * wd, g->clip_y * ht, g->clip_w * wd, border);
  if(grab == GRAB_TOP_LEFT)
    cairo_rectangle(cr, g->clip_x * wd, g->clip_y * ht, border, border);
  if(grab == GRAB_RIGHT)
    cairo_rectangle(cr, (g->clip_x + g->clip_w) * wd - border,
                    g->clip_y * ht, border, g->clip_h * ht);
  if(grab == GRAB_BOTTOM)
    cairo_rectangle(cr, g->clip_x * wd, (g->clip_y + g->clip_h) * ht - border,
                    g->clip_w * wd, border);
  if(grab == GRAB_BOTTOM_RIGHT)
    cairo_rectangle(cr, (g->clip_x + g->clip_w) * wd - border,
                    (g->clip_y + g->clip_h) * ht - border, border,
                    border);
  if(grab == GRAB_TOP_RIGHT)
    cairo_rectangle(cr, (g->clip_x + g->clip_w) * wd - border, g->clip_y * ht,
                    border, border);
  if(grab == GRAB_BOTTOM_LEFT)
    cairo_rectangle(cr, g->clip_x * wd, (g->clip_y + g->clip_h) * ht - border,
                    border, border);
  cairo_stroke(cr);

  /* Draw live straighten ruler line when drawing horizon / edge level line */
  if(g->straighten_dragging)
  {
    cairo_save(cr);
    cairo_set_line_width(cr, DT_PIXEL_APPLY_DPI(2.0) / zoom_scale);
    cairo_set_source_rgba(cr, 1.0, 0.78, 0.18, 0.95);
    cairo_arc(cr, g->straighten_x0 * wd, g->straighten_y0 * ht, DT_PIXEL_APPLY_DPI(4.0) / zoom_scale, 0.0, 2.0 * M_PI);
    cairo_stroke(cr);
    cairo_arc(cr, g->straighten_x1 * wd, g->straighten_y1 * ht, DT_PIXEL_APPLY_DPI(4.0) / zoom_scale, 0.0, 2.0 * M_PI);
    cairo_stroke(cr);
    cairo_move_to(cr, g->straighten_x0 * wd, g->straighten_y0 * ht);
    cairo_line_to(cr, g->straighten_x1 * wd, g->straighten_y1 * ht);
    cairo_stroke(cr);

    float dx = (g->straighten_x1 - g->straighten_x0) * wd;
    float dy = (g->straighten_y1 - g->straighten_y0) * ht;
    if(dx < 0) { dx = -dx; dy = -dy; }
    float ang = rad2degf(atan2f(dy, dx));
    if(ang > 45.0f) ang -= 90.0f;
    if(ang < -45.0f) ang += 90.0f;
    char ang_str[24];
    snprintf(ang_str, sizeof(ang_str), "%.2f°", ang);
    PangoFontDescription *desc = dt_gui_get_font();
    pango_font_description_set_weight(desc, PANGO_WEIGHT_BOLD);
    pango_font_description_set_absolute_size(desc, DT_PIXEL_APPLY_DPI(14) * PANGO_SCALE / zoom_scale);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(layout, desc);
    pango_layout_set_text(layout, ang_str, -1);
    PangoRectangle ink;
    pango_layout_get_pixel_extents(layout, NULL, &ink);
    const double pad = DT_PIXEL_APPLY_DPI(5) / zoom_scale;
    const double xp = g->straighten_x1 * wd + DT_PIXEL_APPLY_DPI(14) / zoom_scale;
    const double yp = g->straighten_y1 * ht - ink.height;
    cairo_set_source_rgba(cr, 0.12, 0.12, 0.14, 0.88);
    dt_gui_draw_rounded_rectangle(cr, ink.width + 2 * pad, ink.height + 2 * pad, xp - pad, yp - pad);
    cairo_set_source_rgb(cr, 1.0, 0.85, 0.3);
    cairo_move_to(cr, xp - ink.x, yp - ink.y);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(desc);
    g_object_unref(layout);
    cairo_restore(cr);
  }
}

static _grab_region_t _split_hit_box(const dt_iop_module_t *self,
                                    const dt_crop_split_box_t *b,
                                    const float pzx, const float pzy)
{
  float wd = 1000.0f, ht = 1000.0f, true_scale = 1.0f, vp_w = 1600.0f, vp_h = 1000.0f;
  _split_get_screen_metrics(self, &wd, &ht, &true_scale, &vp_w, &vp_h);

  const float img_scr_w = fmaxf(wd * true_scale, 1.0f);
  const float img_scr_h = fmaxf(ht * true_scale, 1.0f);

  /* Narrow border-straddling resize bands (~8-9px, capped at 8.5%-10% of box) and true L-bracket corners */
  const float in_x  = CLAMP(DT_PIXEL_APPLY_DPI(8.0f) / img_scr_w, 0.025f * b->w, 0.085f * b->w);
  const float in_y  = CLAMP(DT_PIXEL_APPLY_DPI(8.0f) / img_scr_h, 0.025f * b->h, 0.085f * b->h);
  const float out_x = CLAMP(DT_PIXEL_APPLY_DPI(9.0f) / img_scr_w, 0.030f * b->w, 0.100f * b->w);
  const float out_y = CLAMP(DT_PIXEL_APPLY_DPI(9.0f) / img_scr_h, 0.030f * b->h, 0.100f * b->h);
  const float cor_x = CLAMP(DT_PIXEL_APPLY_DPI(15.0f) / img_scr_w, 0.060f * b->w, 0.150f * b->w);
  const float cor_y = CLAMP(DT_PIXEL_APPLY_DPI(15.0f) / img_scr_h, 0.060f * b->h, 0.150f * b->h);

  const float x0 = b->x, y0 = b->y, x1 = b->x + b->w, y1 = b->y + b->h;
  if(pzx < x0 - out_x || pzx > x1 + out_x || pzy < y0 - out_y || pzy > y1 + out_y)
    return GRAB_NONE;

  const gboolean near_left   = (pzx >= x0 - out_x && pzx <= x0 + in_x);
  const gboolean near_right  = (pzx <= x1 + out_x && pzx >= x1 - in_x);
  const gboolean near_top    = (pzy >= y0 - out_y && pzy <= y0 + in_y);
  const gboolean near_bottom = (pzy <= y1 + out_y && pzy >= y1 - in_y);

  const gboolean arm_left   = (pzx >= x0 - out_x && pzx <= x0 + cor_x);
  const gboolean arm_right  = (pzx <= x1 + out_x && pzx >= x1 - cor_x);
  const gboolean arm_top    = (pzy >= y0 - out_y && pzy <= y0 + cor_y);
  const gboolean arm_bottom = (pzy <= y1 + out_y && pzy >= y1 - cor_y);

  /* 1. True L-shaped corners (must touch at least one border arm, never diagonal interior) */
  if((near_top && arm_left) || (near_left && arm_top))         return GRAB_TOP_LEFT;
  if((near_top && arm_right) || (near_right && arm_top))       return GRAB_TOP_RIGHT;
  if((near_bottom && arm_left) || (near_left && arm_bottom))   return GRAB_BOTTOM_LEFT;
  if((near_bottom && arm_right) || (near_right && arm_bottom)) return GRAB_BOTTOM_RIGHT;

  /* 2. Edges */
  if(near_left   && pzy >= y0 - out_y && pzy <= y1 + out_y) return GRAB_LEFT;
  if(near_right  && pzy >= y0 - out_y && pzy <= y1 + out_y) return GRAB_RIGHT;
  if(near_top    && pzx >= x0 - out_x && pzx <= x1 + out_x) return GRAB_TOP;
  if(near_bottom && pzx >= x0 - out_x && pzx <= x1 + out_x) return GRAB_BOTTOM;

  /* 3. Interior */
  if(pzx >= x0 && pzx <= x1 && pzy >= y0 && pzy <= y1)
    return GRAB_CENTER;
  return GRAB_NONE;
}

static void _split_find_hit(const dt_iop_module_t *self,
                            const dt_crop_split_box_t *boxes,
                            const int count,
                            const int sel,
                            const float pzx, const float pzy,
                            int *out_idx,
                            _grab_region_t *out_grab)
{
  *out_idx = -1;
  *out_grab = GRAB_NONE;

  _grab_region_t sel_hit = GRAB_NONE;
  if(sel >= 0 && sel < count)
  {
    sel_hit = _split_hit_box(self, &boxes[sel], pzx, pzy);
    if(sel_hit != GRAB_NONE && sel_hit != GRAB_CENTER)
    {
      *out_idx = sel;
      *out_grab = sel_hit;
      return;
    }
  }

  for(int i = count - 1; i >= 0; i--)
  {
    if(i == sel) continue;
    const _grab_region_t h = _split_hit_box(self, &boxes[i], pzx, pzy);
    if(h != GRAB_NONE && h != GRAB_CENTER)
    {
      *out_idx = i;
      *out_grab = h;
      return;
    }
  }

  if(sel_hit == GRAB_CENTER)
  {
    *out_idx = sel;
    *out_grab = GRAB_CENTER;
    return;
  }

  for(int i = count - 1; i >= 0; i--)
  {
    if(i == sel) continue;
    const _grab_region_t h = _split_hit_box(self, &boxes[i], pzx, pzy);
    if(h != GRAB_NONE)
    {
      *out_idx = i;
      *out_grab = h;
      return;
    }
  }
}

/* Anchor-pinned 4-quadrant box creation that tracks cursor 1:1 even under fixed aspect ratio */
static void _split_update_creating_box(const dt_iop_module_t *self,
                                       const dt_iop_crop_gui_data_t *g,
                                       dt_crop_split_box_t *b,
                                       const float ax, const float ay,
                                       const float pzx, const float pzy,
                                       const float wd, const float ht)
{
  const float dx_px = (pzx - ax) * wd;
  const float dy_px = (pzy - ay) * ht;
  const float sx = (dx_px >= 0.0f) ? 1.0f : -1.0f;
  const float sy = (dy_px >= 0.0f) ? 1.0f : -1.0f;
  const float raw_w_px = fabsf(dx_px);
  const float raw_h_px = fabsf(dy_px);
  const float max_w_px = ((sx > 0.0f) ? (1.0f - ax) : ax) * wd;
  const float max_h_px = ((sy > 0.0f) ? (1.0f - ay) : ay) * ht;

  float r = 0.0f;
  _split_get_aspect_ratio(self, g, wd, ht, &r);

  float w_px, h_px;
  if(r <= 0.0f)
  {
    w_px = CLAMP(raw_w_px, MIN_CROP_SIZE * wd, max_w_px);
    h_px = CLAMP(raw_h_px, MIN_CROP_SIZE * ht, max_h_px);
  }
  else
  {
    h_px = fmaxf(raw_w_px / r, raw_h_px);
    const float min_h = MIN_CROP_SIZE * fmaxf(ht, wd / r);
    const float max_h = fmaxf(min_h, fminf(max_w_px / r, max_h_px));
    h_px = CLAMP(h_px, min_h, max_h);
    w_px = h_px * r;
  }

  b->w = CLAMP(w_px / wd, MIN_CROP_SIZE, 1.0f);
  b->h = CLAMP(h_px / ht, MIN_CROP_SIZE, 1.0f);
  b->x = CLAMP((sx > 0.0f) ? ax : (ax - b->w), 0.0f, 1.0f - b->w);
  b->y = CLAMP((sy > 0.0f) ? ay : (ay - b->h), 0.0f, 1.0f - b->h);
}

/* Smooth anchor-pinned resize computed directly from initial box state (no incremental drift) */
static void _split_resize_existing_box(const dt_iop_module_t *self,
                                       const dt_iop_crop_gui_data_t *g,
                                       dt_crop_split_box_t *b,
                                       const _grab_region_t grab,
                                       const float pzx, const float pzy,
                                       const float wd, const float ht)
{
  const float x0 = g->split_prev_x, y0 = g->split_prev_y;
  const float x1 = x0 + g->split_prev_w, y1 = y0 + g->split_prev_h;
  const float dx = pzx - g->button_down_zoom_x;
  const float dy = pzy - g->button_down_zoom_y;

  float r = 0.0f;
  _split_get_aspect_ratio(self, g, wd, ht, &r);

  const gboolean has_lr = (grab & (GRAB_LEFT | GRAB_RIGHT)) != 0;
  const gboolean has_tb = (grab & (GRAB_TOP | GRAB_BOTTOM)) != 0;

  if(has_lr && has_tb)
  {
    const float ax = (grab & GRAB_LEFT) ? x1 : x0;
    const float ay = (grab & GRAB_TOP)  ? y1 : y0;
    const float sx = (grab & GRAB_LEFT) ? -1.0f : 1.0f;
    const float sy = (grab & GRAB_TOP)  ? -1.0f : 1.0f;
    const float tx = ((grab & GRAB_LEFT) ? x0 : x1) + dx;
    const float ty = ((grab & GRAB_TOP)  ? y0 : y1) + dy;
    const float raw_w_px = fmaxf(MIN_CROP_SIZE * wd, sx * (tx - ax) * wd);
    const float raw_h_px = fmaxf(MIN_CROP_SIZE * ht, sy * (ty - ay) * ht);
    const float max_w_px = ((sx > 0.0f) ? (1.0f - ax) : ax) * wd;
    const float max_h_px = ((sy > 0.0f) ? (1.0f - ay) : ay) * ht;

    float w_px, h_px;
    if(r <= 0.0f)
    {
      w_px = CLAMP(raw_w_px, MIN_CROP_SIZE * wd, max_w_px);
      h_px = CLAMP(raw_h_px, MIN_CROP_SIZE * ht, max_h_px);
    }
    else
    {
      /* Orthogonal projection onto aspect vector (r, 1) tracks cursor smoothly in both axes */
      h_px = (r * raw_w_px + raw_h_px) / (r * r + 1.0f);
      const float min_h = MIN_CROP_SIZE * fmaxf(ht, wd / r);
      const float max_h = fmaxf(min_h, fminf(max_w_px / r, max_h_px));
      h_px = CLAMP(h_px, min_h, max_h);
      w_px = h_px * r;
    }
    b->w = CLAMP(w_px / wd, MIN_CROP_SIZE, 1.0f);
    b->h = CLAMP(h_px / ht, MIN_CROP_SIZE, 1.0f);
    b->x = CLAMP((sx > 0.0f) ? ax : (ax - b->w), 0.0f, 1.0f - b->w);
    b->y = CLAMP((sy > 0.0f) ? ay : (ay - b->h), 0.0f, 1.0f - b->h);
  }
  else if(has_lr)
  {
    const float ax = (grab & GRAB_LEFT) ? x1 : x0;
    const float sx = (grab & GRAB_LEFT) ? -1.0f : 1.0f;
    const float tx = ((grab & GRAB_LEFT) ? x0 : x1) + dx;
    const float cy = 0.5f * (y0 + y1);
    const float max_w_px = ((sx > 0.0f) ? (1.0f - ax) : ax) * wd;
    float w_px = CLAMP(sx * (tx - ax) * wd, MIN_CROP_SIZE * wd, max_w_px);

    if(r <= 0.0f)
    {
      b->w = CLAMP(w_px / wd, MIN_CROP_SIZE, 1.0f);
      b->h = y1 - y0;
      b->x = CLAMP((sx > 0.0f) ? ax : (ax - b->w), 0.0f, 1.0f - b->w);
      b->y = y0;
    }
    else
    {
      float h_px = w_px / r;
      if(h_px > ht) { h_px = ht; w_px = h_px * r; }
      b->w = CLAMP(w_px / wd, MIN_CROP_SIZE, 1.0f);
      b->h = CLAMP(h_px / ht, MIN_CROP_SIZE, 1.0f);
      b->x = CLAMP((sx > 0.0f) ? ax : (ax - b->w), 0.0f, 1.0f - b->w);
      b->y = CLAMP(cy - 0.5f * b->h, 0.0f, 1.0f - b->h);
    }
  }
  else if(has_tb)
  {
    const float ay = (grab & GRAB_TOP) ? y1 : y0;
    const float sy = (grab & GRAB_TOP) ? -1.0f : 1.0f;
    const float ty = ((grab & GRAB_TOP) ? y0 : y1) + dy;
    const float cx = 0.5f * (x0 + x1);
    const float max_h_px = ((sy > 0.0f) ? (1.0f - ay) : ay) * ht;
    float h_px = CLAMP(sy * (ty - ay) * ht, MIN_CROP_SIZE * ht, max_h_px);

    if(r <= 0.0f)
    {
      b->h = CLAMP(h_px / ht, MIN_CROP_SIZE, 1.0f);
      b->w = x1 - x0;
      b->x = x0;
      b->y = CLAMP((sy > 0.0f) ? ay : (ay - b->h), 0.0f, 1.0f - b->h);
    }
    else
    {
      float w_px = h_px * r;
      if(w_px > wd) { w_px = wd; h_px = w_px / r; }
      b->w = CLAMP(w_px / wd, MIN_CROP_SIZE, 1.0f);
      b->h = CLAMP(h_px / ht, MIN_CROP_SIZE, 1.0f);
      b->x = CLAMP(cx - 0.5f * b->w, 0.0f, 1.0f - b->w);
      b->y = CLAMP((sy > 0.0f) ? ay : (ay - b->h), 0.0f, 1.0f - b->h);
    }
  }
}

int mouse_moved(dt_iop_module_t *self,
                const float pzx,
                const float pzy,
                const double pressure,
                const int which,
                const float zoom_scale)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;

  // we don't do anything if the image is not ready
  if(!g->preview_ready || self->dev->preview_pipe->loading) return 0;

  float wd, ht;
  dt_dev_get_preview_size(self->dev, &wd, &ht);

  if(g->split_mode)
  {
    float true_scale = 1.0f, vp_w = 1600.0f, vp_h = 1000.0f;
    _split_get_screen_metrics(self, &wd, &ht, &true_scale, &vp_w, &vp_h);
    if(darktable.control->button_down && darktable.control->button_down_which == GDK_BUTTON_PRIMARY)
    {
      if(g->split_pending_create)
      {
        const float short_img = fmaxf(fminf(wd, ht), 1.0f);
        const float drag_img_frac = hypotf((pzx - g->split_create_x0) * wd,
                                           (pzy - g->split_create_y0) * ht) / short_img;
        const float vp_ref = fmaxf(hypotf(vp_w, vp_h), 1.0f);
        const float drag_vp_frac = hypotf((pzx - g->split_create_x0) * wd * true_scale,
                                          (pzy - g->split_create_y0) * ht * true_scale) / vp_ref;
        const gboolean intentional_drag =
          (drag_img_frac >= 0.16f && drag_vp_frac >= 0.032f)
          || (drag_vp_frac >= 0.060f && drag_img_frac >= 0.07f);
        if(intentional_drag && g->split_count < DT_SPLIT_MAX_FRAMES)
        {
          g->split_pending_create = FALSE;
          g->split_creating = TRUE;
          g->split_grab = GRAB_BOTTOM_RIGHT;
          g->split_sel = g->split_count;
          g->split_boxes[g->split_count++] = (dt_crop_split_box_t){
            g->split_create_x0, g->split_create_y0, MIN_CROP_SIZE, MIN_CROP_SIZE, 0, NO_IMGID, TRUE
          };
          _split_update_creating_box(self, g, &g->split_boxes[g->split_sel],
                                     g->split_create_x0, g->split_create_y0, pzx, pzy, wd, ht);
          if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
          _split_update_status(self);
        }
        dt_control_change_cursor("crosshair");
        dt_control_queue_redraw_center();
        return 1;
      }

      if(g->split_sel >= 0 && g->split_sel < g->split_count && g->split_grab != GRAB_NONE)
      {
        dt_crop_split_box_t *b = &g->split_boxes[g->split_sel];
        if(g->split_creating)
        {
          _split_update_creating_box(self, g, b, g->split_create_x0, g->split_create_y0, pzx, pzy, wd, ht);
          b->dirty = TRUE;
          if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
        }
        else if(g->split_grab == GRAB_ALL)
        {
          const gboolean horiz = (wd >= ht);
          float nx = g->split_handle_x + (pzx - g->button_down_zoom_x);
          float ny = g->split_handle_y + (pzy - g->button_down_zoom_y);
          if(g->shift_hold)
          {
            if(horiz) ny = g->split_prev_y;
            else      nx = g->split_prev_x;
          }
          b->x = CLAMP(nx, 0.0f, 1.0f - b->w);
          b->y = CLAMP(ny, 0.0f, 1.0f - b->h);
          b->dirty = TRUE;
          if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
        }
        else
        {
          _split_resize_existing_box(self, g, b, g->split_grab, pzx, pzy, wd, ht);
          b->dirty = TRUE;
          _split_propagate_size(g, g->split_sel);
          if(g->split_loaded_from_sequence) g->split_seq_modified = TRUE;
        }
        dt_control_queue_redraw_center();
        return 1;
      }

      /* Drag started on outer grey canvas (not on a box or inside image): let Darkroom pan viewport */
      return 0;
    }

    int h_idx = -1;
    _grab_region_t hit = GRAB_NONE;
    _split_find_hit(self, g->split_boxes, g->split_count, g->split_sel, pzx, pzy, &h_idx, &hit);

    if(h_idx != g->split_hover_idx || hit != g->split_hover_grab)
    {
      g->split_hover_idx = h_idx;
      g->split_hover_grab = hit;
      dt_control_queue_redraw_center();
    }

    const gboolean in_image = (pzx >= 0.0f && pzx <= 1.0f && pzy >= 0.0f && pzy <= 1.0f);
    if(hit == GRAB_CENTER) dt_control_change_cursor("move");
    else if(hit == GRAB_LEFT) dt_control_change_cursor("w-resize");
    else if(hit == GRAB_RIGHT) dt_control_change_cursor("e-resize");
    else if(hit == GRAB_TOP) dt_control_change_cursor("n-resize");
    else if(hit == GRAB_BOTTOM) dt_control_change_cursor("s-resize");
    else if(hit == GRAB_TOP_LEFT) dt_control_change_cursor("nw-resize");
    else if(hit == GRAB_BOTTOM_RIGHT) dt_control_change_cursor("se-resize");
    else if(hit == GRAB_TOP_RIGHT) dt_control_change_cursor("ne-resize");
    else if(hit == GRAB_BOTTOM_LEFT) dt_control_change_cursor("sw-resize");
    else if(in_image) dt_control_change_cursor("crosshair");
    else dt_control_change_cursor("default");
    return 0;
  }

  /* Straighten ruler drag (either right-button drag or straighten tool toggle) */
  if(g->right_btn_down || (g->straighten_dragging && darktable.control->button_down))
  {
    const float dist = hypotf((pzx - g->straighten_x0) * wd, (pzy - g->straighten_y0) * ht) * zoom_scale;
    if(g->right_btn_down && dist > DT_PIXEL_APPLY_DPI(5.0f))
    {
      g->right_btn_dragged = TRUE;
      g->straighten_dragging = TRUE;
    }
    if(g->straighten_dragging)
    {
      g->straighten_x1 = pzx;
      g->straighten_y1 = pzy;
      dt_control_change_cursor("crosshair");
      dt_control_queue_redraw_center();
      return 1;
    }
  }

  const _grab_region_t grab =
    _gui_get_grab(pzx, pzy, g, DT_PIXEL_APPLY_DPI(30.0) / zoom_scale, wd, ht);

  _set_max_clip(self);

  if(darktable.control->button_down && darktable.control->button_down_which == GDK_BUTTON_PRIMARY)
  {
    // draw a light gray frame, to show it's not stored yet:
    // first mouse button, adjust cropping frame, but what do we do?
    const float bzx = g->button_down_zoom_x;
    const float bzy = g->button_down_zoom_y;

    if(g->cropping == GRAB_ALL)
    {
      /* moving the crop window */
      if(!g->shift_hold)
        g->clip_x = MIN(g->clip_max_w + g->clip_max_x - g->clip_w,
                        MAX(g->clip_max_x, g->handle_x + pzx - bzx));

      if(!g->ctrl_hold)
        g->clip_y = MIN(g->clip_max_h + g->clip_max_y - g->clip_h,
                        MAX(g->clip_max_y, g->handle_y + pzy - bzy));
    }
    else if(g->cropping == GRAB_NONE)
      return 0;
    else
    {
      /* changing the crop window */
      if(g->shift_hold)
      {
        /* the center is locked, scale crop radial with locked ratio */
        float ratio = 0.0f;
        if(g->cropping & GRAB_LEFT || g->cropping & GRAB_RIGHT)
        {
          float xx = (g->cropping & GRAB_LEFT) ? (pzx - bzx) : (bzx - pzx);
          ratio = (g->prev_clip_w - 2.0f * xx) / g->prev_clip_w;
        }
        if(g->cropping & GRAB_TOP || g->cropping & GRAB_BOTTOM)
        {
          float yy = (g->cropping & GRAB_TOP) ? (pzy - bzy) : (bzy - pzy);
          ratio = fmaxf(ratio,
                        (g->prev_clip_h - 2.0f * yy) / g->prev_clip_h);
        }

        // ensure we don't get too small crop size
        if(g->prev_clip_w * ratio < MIN_CROP_SIZE)
          ratio = MIN_CROP_SIZE / g->prev_clip_w;
        if(g->prev_clip_h * ratio < MIN_CROP_SIZE)
          ratio = MIN_CROP_SIZE / g->prev_clip_h;

        // ensure we don't have too big crop size
        if(g->prev_clip_w * ratio > g->clip_max_w)
          ratio = g->clip_max_w / g->prev_clip_w;
        if(g->prev_clip_h * ratio > g->clip_max_h)
          ratio = g->clip_max_h / g->prev_clip_h;

        // now that we are sure that the crop size is correct, we have to adjust top & left
        float nx = g->prev_clip_x - (g->prev_clip_w * ratio - g->prev_clip_w) / 2.0f;
        float ny = g->prev_clip_y - (g->prev_clip_h * ratio - g->prev_clip_h) / 2.0f;
        float nw = g->prev_clip_w * ratio;
        float nh = g->prev_clip_h * ratio;

        // move crop area to the right if needed
        nx = MAX(nx, g->clip_max_x);
        // move crop area to the left if needed
        nx = MIN(nx, g->clip_max_w + g->clip_max_x - nw);
        // move crop area to the bottom if needed
        ny = MAX(ny, g->clip_max_y);
        // move crop area to the top if needed
        ny = MIN(ny, g->clip_max_h + g->clip_max_y - nh);

        g->clip_x = nx;
        g->clip_y = ny;
        g->clip_w = nw;
        g->clip_h = nh;
      }
      else
      {
        if(g->cropping & GRAB_LEFT)
        {
          const float old_clip_x = g->clip_x;
          g->clip_x = MIN(MAX(g->clip_max_x, pzx - g->handle_x),
                            g->clip_x + g->clip_w - MIN_CROP_SIZE);
          g->clip_w = old_clip_x + g->clip_w - g->clip_x;
        }
        if(g->cropping & GRAB_TOP)
        {
          const float old_clip_y = g->clip_y;
          g->clip_y = MIN(MAX(g->clip_max_y, pzy - g->handle_y),
                            g->clip_y + g->clip_h - MIN_CROP_SIZE);
          g->clip_h = old_clip_y + g->clip_h - g->clip_y;
        }
        if(g->cropping & GRAB_RIGHT)
          g->clip_w = MAX(MIN_CROP_SIZE, MIN(g->clip_max_w + g->clip_max_x,
                                        pzx - g->clip_x - g->handle_x));
        if(g->cropping & GRAB_BOTTOM)
          g->clip_h = MAX(MIN_CROP_SIZE, MIN(g->clip_max_h + g->clip_max_y,
                                        pzy - g->clip_y - g->handle_y));
      }

      if(g->clip_x + g->clip_w > g->clip_max_w + g->clip_max_x)
        g->clip_w = g->clip_max_w + g->clip_max_x - g->clip_x;
      if(g->clip_y + g->clip_h > g->clip_max_h + g->clip_max_y)
        g->clip_h = g->clip_max_h + g->clip_max_y - g->clip_y;
    }

    _aspect_apply(self, g->cropping);

    // only update the sliders, not the dt_iop_cropping_params_t
    // structure, so that the call to dt_control_queue_redraw_center
    // below doesn't go rerun the pixelpipe because it thinks that the
    // image has changed when it actually hasn't, yet.  The actual
    // clipping parameters get set from the sliders when the iop loses
    // focus, at which time the final selected crop is applied.
    DT_ENTER_GUI_UPDATE();
    _update_sliders_and_limit(g);
    DT_LEAVE_GUI_UPDATE();

    dt_control_queue_redraw_center();
    return 1;
  }
  else if(grab)
  {
    // hover over active borders, no button pressed
    // change mouse pointer
    if(grab == GRAB_LEFT)
      dt_control_change_cursor("w-resize");
    else if(grab == GRAB_TOP)
      dt_control_change_cursor("n-resize");
    else if(grab == GRAB_RIGHT)
      dt_control_change_cursor("e-resize");
    else if(grab == GRAB_BOTTOM)
      dt_control_change_cursor("s-resize");
    else if(grab == GRAB_TOP_LEFT)
      dt_control_change_cursor("nw-resize");
    else if(grab == GRAB_TOP_RIGHT)
      dt_control_change_cursor("ne-resize");
    else if(grab == GRAB_BOTTOM_RIGHT)
      dt_control_change_cursor("se-resize");
    else if(grab == GRAB_BOTTOM_LEFT)
      dt_control_change_cursor("sw-resize");
    else if(grab == GRAB_NONE)
    {
      dt_control_hinter_message("");
      dt_control_change_cursor("default");
    }
    if(grab != GRAB_NONE)
      dt_control_hinter_message(_("<b>resize</b>: drag, <b>keep aspect ratio</b>: shift+drag"));
    dt_control_queue_redraw_center();
  }
  else
  {
    dt_control_change_cursor("move");
    g->cropping = GRAB_CENTER;
    dt_control_hinter_message(_("<b>move</b>: drag, <b>move vertically</b>: shift+drag, "
         "<b>move horizontally</b>: ctrl+drag"));
    dt_control_queue_redraw_center();
  }
  return 0;
}

int button_released(dt_iop_module_t *self,
                    const float x,
                    const float y,
                    const int which,
                    const uint32_t state,
                    const float zoom_scale)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  // we don't do anything if the image is not ready
  if(!g->preview_ready) return 0;

  if(g->split_mode)
  {
    if(!g->split_pending_create && !g->split_creating && g->split_grab == GRAB_NONE)
      return 0;

    float wd = 1.0f, ht = 1.0f;
    _split_get_canvas_size(self, &wd, &ht);
    g->split_pending_create = FALSE;

    if(g->split_creating && g->split_sel >= 0 && g->split_sel < g->split_count)
    {
      const dt_crop_split_box_t *b = &g->split_boxes[g->split_sel];
      const float short_img = fmaxf(fminf(wd, ht), 1.0f);
      if(fminf(b->w * wd, b->h * ht) < 0.16f * short_img)
      {
        g->split_count--;
        g->split_sel = g->split_count - 1;
      }
      else if(g->split_count == 2)
      {
        _split_learn_pitch_from_anchor(self);
      }
    }
    else if(!g->split_creating && g->split_grab == GRAB_ALL && g->split_sel >= 1 && g->split_sel < g->split_count)
    {
      if(g->split_count == 2 || !g->has_learned_step)
      {
        _split_learn_pitch_from_anchor(self);
      }
      else
      {
        /* Refine pitch when user drags adjacent frame #k relative to #(k-1) */
        const dt_crop_split_box_t *cur = &g->split_boxes[g->split_sel];
        const dt_crop_split_box_t *prv = &g->split_boxes[g->split_sel - 1];
        const gboolean horiz = (wd >= ht);
        const float box_len = horiz ? cur->w : cur->h;
        const float dist = fabsf(horiz ? (cur->x - prv->x) : (cur->y - prv->y));
        if(dist >= 0.72f * box_len && dist <= 1.65f * box_len)
        {
          g->split_pitch = dist;
          g->split_step_x = cur->x - prv->x;
          g->split_step_y = cur->y - prv->y;
          g->has_learned_step = TRUE;
        }
      }
    }
    g->split_creating = FALSE;
    g->split_grab = GRAB_NONE;
    g->shift_hold = FALSE;
    g->ctrl_hold = FALSE;
    dt_control_change_cursor("default");
    _split_update_status(self);
    dt_control_queue_redraw_center();
    return 1;
  }

  if(g->right_btn_down || g->straighten_dragging)
  {
    const gboolean was_straightening = g->straighten_dragging;
    const gboolean was_right_click = g->right_btn_down && !g->right_btn_dragged;
    g->right_btn_down = FALSE;
    g->right_btn_dragged = FALSE;
    g->straighten_dragging = FALSE;
    dt_control_change_cursor("default");

    if(was_straightening && self->dev && self->dev->cropping_ext.ashift_module && self->dev->cropping_ext.ashift_straighten_line)
    {
      float wd = 1.0f, ht = 1.0f;
      dt_dev_get_preview_size(self->dev, &wd, &ht);
      const float new_rot = self->dev->cropping_ext.ashift_straighten_line(
        self->dev->cropping_ext.ashift_module,
        g->straighten_x0, g->straighten_y0, x, y, wd, ht, zoom_scale);
      g->ashift_syncing = TRUE;
      if(g->rot_slider) dt_bauhaus_slider_set(g->rot_slider, new_rot);
      g->ashift_syncing = FALSE;
      if(g->straighten_tool_active)
      {
        g->straighten_tool_active = FALSE;
        dt_bauhaus_widget_set_quad_active(g->rot_slider, FALSE);
      }
      dt_control_queue_redraw_center();
      return 1;
    }
    if(was_right_click)
    {
      /* Right click without drag keeps original quick reset-crop behavior */
      g->clip_x = 0.0f;
      g->clip_y = 0.0f;
      g->clip_w = 1.0f;
      g->clip_h = 1.0f;
      _aspect_apply(self, GRAB_BOTTOM_RIGHT);
      gui_changed(self, NULL, NULL);
      return 1;
    }
  }

  /* reset internal ui states*/
  g->shift_hold = FALSE;
  g->ctrl_hold = FALSE;
  g->cropping = GRAB_CENTER;

  dt_control_change_cursor("default");

  // we save the crop into the params now so params are kept in synch with gui settings
  _commit_box(self, FALSE);
  return 1;
}

int button_pressed(dt_iop_module_t *self,
                   const float bzx,
                   const float bzy,
                   const double pressure,
                   const int which,
                   const int type,
                   const uint32_t state,
                   const float zoom_scale)
{
  dt_iop_crop_gui_data_t *g = self->gui_data;
  // we don't do anything if the image is not ready

  if(!g->preview_ready) return 0;

  // avoid unexpected back to lt mode:
  if(type == GDK_2BUTTON_PRESS && which == GDK_BUTTON_PRIMARY)
    return 1;

  if(g->split_mode)
  {
    int hit_idx = -1;
    _grab_region_t hit_grab = GRAB_NONE;
    _split_find_hit(self, g->split_boxes, g->split_count, g->split_sel, bzx, bzy, &hit_idx, &hit_grab);

    if(which == GDK_BUTTON_SECONDARY)
    {
      if(hit_idx >= 0)
      {
        g->split_sel = hit_idx;
        _split_delete_box_clicked(NULL, self);
      }
      return 1;
    }

    if(which == GDK_BUTTON_PRIMARY)
    {
      g->button_down_zoom_x = bzx;
      g->button_down_zoom_y = bzy;
      g->shift_hold = dt_modifiers_include(state, GDK_SHIFT_MASK);
      g->ctrl_hold = dt_modifiers_include(state, GDK_CONTROL_MASK);

      if(hit_idx >= 0)
      {
        g->split_sel = hit_idx;
        g->split_pending_create = FALSE;
        g->split_creating = FALSE;
        const dt_crop_split_box_t *b = &g->split_boxes[hit_idx];
        g->split_prev_x = b->x; g->split_prev_y = b->y;
        g->split_prev_w = b->w; g->split_prev_h = b->h;
        g->split_grab = (hit_grab == GRAB_CENTER) ? GRAB_ALL : hit_grab;
        if(g->split_grab == GRAB_ALL)
        {
          g->split_handle_x = b->x;
          g->split_handle_y = b->y;
        }
      }
      else if(bzx >= 0.0f && bzx <= 1.0f && bzy >= 0.0f && bzy <= 1.0f
              && g->split_count < DT_SPLIT_MAX_FRAMES)
      {
        /* Defer box creation until pointer drags intentionally, preventing stray click boxes */
        g->split_pending_create = TRUE;
        g->split_creating = FALSE;
        g->split_grab = GRAB_NONE;
        g->split_create_x0 = CLAMP(bzx, 0.0f, 1.0f);
        g->split_create_y0 = CLAMP(bzy, 0.0f, 1.0f);
      }
      else
      {
        /* Outside image grey area (and not on any border handle): allow Darkroom canvas pan */
        g->split_pending_create = FALSE;
        g->split_creating = FALSE;
        g->split_grab = GRAB_NONE;
        return 0;
      }
      _split_update_status(self);
      dt_control_queue_redraw_center();
      return 1;
    }
    return 0;
  }

  if(which == GDK_BUTTON_PRIMARY && g->straighten_tool_active)
  {
    g->straighten_dragging = TRUE;
    g->straighten_x0 = g->straighten_x1 = bzx;
    g->straighten_y0 = g->straighten_y1 = bzy;
    dt_control_change_cursor("crosshair");
    dt_control_queue_redraw_center();
    return 1;
  }

  if(which == GDK_BUTTON_PRIMARY)
  {
    float wd, ht;
    dt_dev_get_preview_size(self->dev, &wd, &ht);

    // switch module on already, other code depends in this:
    if(!self->enabled)
      dt_dev_add_history_item(darktable.develop, self, TRUE);

    g->button_down_zoom_x = bzx;
    g->button_down_zoom_y = bzy;

    /* update prev clip box with current */
    g->prev_clip_x = g->clip_x;
    g->prev_clip_y = g->clip_y;
    g->prev_clip_w = g->clip_w;
    g->prev_clip_h = g->clip_h;

    /* if shift is pressed, then lock crop on center */
    if(dt_modifiers_include(state, GDK_SHIFT_MASK)) g->shift_hold = TRUE;
    if(dt_modifiers_include(state, GDK_CONTROL_MASK)) g->ctrl_hold = TRUE;

    /* store grabbed area */

    g->cropping = _gui_get_grab(bzx, bzy, g, DT_PIXEL_APPLY_DPI(30.0) / zoom_scale, wd, ht);

    if(g->cropping == GRAB_CENTER)
    {
      g->cropping = GRAB_ALL;
      g->handle_x = g->clip_x;
      g->handle_y = g->clip_y;
    }
    else
    {
      if(g->cropping & GRAB_LEFT)   g->handle_x = bzx - g->clip_x;
      if(g->cropping & GRAB_TOP)    g->handle_y = bzy - g->clip_y;
      if(g->cropping & GRAB_RIGHT)  g->handle_x = bzx - (g->clip_w + g->clip_x);
      if(g->cropping & GRAB_BOTTOM) g->handle_y = bzy - (g->clip_h + g->clip_y);
    }

    return 1;
  }
  else if(which == GDK_BUTTON_SECONDARY)
  {
    g->right_btn_down = TRUE;
    g->right_btn_dragged = FALSE;
    g->straighten_x0 = g->straighten_x1 = bzx;
    g->straighten_y0 = g->straighten_y1 = bzy;
    return 1;
  }
  else
    return 0;
}

GSList *mouse_actions(dt_iop_module_t *self)
{
  GSList *lm = NULL;
  lm = dt_mouse_action_create_format(lm, DT_MOUSE_ACTION_LEFT_DRAG, 0,
                                     _("[%s on borders] crop"), self->name());
  lm = dt_mouse_action_create_format(lm, DT_MOUSE_ACTION_LEFT_DRAG, GDK_SHIFT_MASK,
                                     _("[%s on borders] crop keeping ratio"), self->name());
  return lm;
}

// #undef PHI
// #undef INVPHI

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on

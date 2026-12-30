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

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*dt_stitch_read_rows_cb)(void *row_ctx, int y0, int num_rows, float *dst);
typedef int (*dt_stitch_read_subrect_cb)(void *row_ctx, int x0, int y0, int sub_w, int sub_h, float *dst);
typedef int (*dt_stitch_write_rows_cb)(void *write_ctx, int y0, int num_rows, const float *rgb_rows);

typedef struct dt_stitch_tile_t
{
  const float *rgb;
  int width;
  int height;
  dt_stitch_read_rows_cb read_rows;
  dt_stitch_read_subrect_cb read_subrect;
  void *row_ctx;
} dt_stitch_tile_t;

typedef struct dt_stitch_opts_t
{
  int allow_rotation;
  float max_rotation_deg;
  int gain_comp;
} dt_stitch_opts_t;

typedef struct dt_stitch_xform_t
{
  double theta;
  double tx;
  double ty;
  double gain[3];
} dt_stitch_xform_t;

typedef int (*dt_stitch_cancel_cb)(void *user);
typedef void (*dt_stitch_progress_cb)(void *user, double frac);

/* Register overlapping tiles using phase correlation + NCC + global optimization + gain compensation.
 * Returns: 0 = ok, 1 = cancelled, 2 = could not register (failed_tile set, 0-based), 3 = out of memory. */
int dt_stitch_register(const dt_stitch_tile_t *t,
                       int n,
                       const dt_stitch_opts_t *o,
                       dt_stitch_xform_t *xf_out,
                       int *ref_out,
                       int *failed_tile,
                       dt_stitch_cancel_cb cc,
                       dt_stitch_progress_cb pc,
                       void *user);

/* Compute full-resolution canvas dimensions from solved transforms. */
void dt_stitch_canvas_size(const dt_stitch_tile_t *t,
                           int n,
                           const dt_stitch_xform_t *xf,
                           int *w,
                           int *h);

/* Stream stitched 3-channel float RGB image band-by-band to write_cb.
 * Returns: 0 = ok, 1 = cancelled, 3 = out of memory, 4 = I/O error. */
int dt_stitch_compose_stream(const dt_stitch_tile_t *t,
                             int n,
                             const dt_stitch_xform_t *xf,
                             int *out_w,
                             int *out_h,
                             dt_stitch_write_rows_cb write_cb,
                             void *write_ctx,
                             dt_stitch_cancel_cb cc,
                             dt_stitch_progress_cb pc,
                             void *user);

/* Compose stitched 3-channel float RGB image (*out allocated with malloc).
 * Returns: 0 = ok, 1 = cancelled, 3 = out of memory. */
int dt_stitch_compose(const dt_stitch_tile_t *t,
                      int n,
                      const dt_stitch_xform_t *xf,
                      float **out,
                      int *out_w,
                      int *out_h,
                      dt_stitch_cancel_cb cc,
                      dt_stitch_progress_cb pc,
                      void *user);

#ifdef __cplusplus
}
#endif

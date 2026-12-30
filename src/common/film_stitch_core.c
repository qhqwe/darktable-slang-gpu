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

#include "common/film_stitch_core.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _OPENMP
#include <omp.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define STITCH_MAX_TILES 12
#define STITCH_MAX_LINKS ((STITCH_MAX_TILES * (STITCH_MAX_TILES - 1)) / 2)

static int _next_pow2(int v, const int max_v)
{
  int p = 1;
  while(p < v && p < max_v) p <<= 1;
  return (p > max_v) ? max_v : p;
}

static inline double _clampd(const double v, const double lo, const double hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline int _clampi(const int v, const int lo, const int hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

static int _cmp_float(const void *a, const void *b)
{
  const float fa = *(const float *)a;
  const float fb = *(const float *)b;
  return (fa > fb) - (fa < fb);
}

/* --------------------------------------------------------------------------
 * Iterative in-place radix-2 complex FFT (float interleaved re, im)
 * -------------------------------------------------------------------------- */
static void _fft1d(float *data, const int n, const int inv)
{
  int j = 0;
  for(int i = 0; i < n; i++)
  {
    if(i < j)
    {
      const float tr = data[2 * i];
      const float ti = data[2 * i + 1];
      data[2 * i] = data[2 * j];
      data[2 * i + 1] = data[2 * j + 1];
      data[2 * j] = tr;
      data[2 * j + 1] = ti;
    }
    int m = n >> 1;
    while(m >= 1 && j >= m)
    {
      j -= m;
      m >>= 1;
    }
    j += m;
  }

  const double sign = inv ? 1.0 : -1.0;
  for(int len = 2; len <= n; len <<= 1)
  {
    const double ang = sign * 2.0 * M_PI / (double)len;
    const float wlen_r = (float)cos(ang);
    const float wlen_i = (float)sin(ang);
    const int half = len >> 1;
    for(int i = 0; i < n; i += len)
    {
      float wr = 1.0f;
      float wi = 0.0f;
      for(int k = 0; k < half; k++)
      {
        const int u_idx = 2 * (i + k);
        const int v_idx = 2 * (i + k + half);
        const float ur = data[u_idx];
        const float ui = data[u_idx + 1];
        const float vr = data[v_idx] * wr - data[v_idx + 1] * wi;
        const float vi = data[v_idx] * wi + data[v_idx + 1] * wr;
        data[u_idx] = ur + vr;
        data[u_idx + 1] = ui + vi;
        data[v_idx] = ur - vr;
        data[v_idx + 1] = ui - vi;
        const float nwr = wr * wlen_r - wi * wlen_i;
        wi = wr * wlen_i + wi * wlen_r;
        wr = nwr;
      }
    }
  }

  if(inv)
  {
    const float inv_n = 1.0f / (float)n;
    for(int i = 0; i < 2 * n; i++)
      data[i] *= inv_n;
  }
}

static int _fft2d(float *buf, const int w, const int h, const int inv)
{
  for(int y = 0; y < h; y++)
    _fft1d(buf + (size_t)y * w * 2, w, inv);

  float *col = (float *)malloc((size_t)h * 2 * sizeof(float));
  if(!col) return 0;

  for(int x = 0; x < w; x++)
  {
    for(int y = 0; y < h; y++)
    {
      const size_t idx = ((size_t)y * w + x) * 2;
      col[2 * y] = buf[idx];
      col[2 * y + 1] = buf[idx + 1];
    }
    _fft1d(col, h, inv);
    for(int y = 0; y < h; y++)
    {
      const size_t idx = ((size_t)y * w + x) * 2;
      buf[idx] = col[2 * y];
      buf[idx + 1] = col[2 * y + 1];
    }
  }

  free(col);
  return 1;
}

/* --------------------------------------------------------------------------
 * Separable sliding-window box blur
 * -------------------------------------------------------------------------- */
static void _box_blur_sep(const float *src,
                          float *dst,
                          float *tmp,
                          const int w,
                          const int h,
                          const int r)
{
  if(r <= 0)
  {
    if(dst != src) memcpy(dst, src, (size_t)w * h * sizeof(float));
    return;
  }

  for(int y = 0; y < h; y++)
  {
    const float *sr = src + (size_t)y * w;
    float *tr = tmp + (size_t)y * w;
    double acc = 0.0;
    int cnt = 0;
    for(int x = 0; x <= r && x < w; x++)
    {
      acc += (double)sr[x];
      cnt++;
    }
    for(int x = 0; x < w; x++)
    {
      tr[x] = (float)(acc / (double)cnt);
      if(x + r + 1 < w)
      {
        acc += (double)sr[x + r + 1];
        cnt++;
      }
      if(x - r >= 0)
      {
        acc -= (double)sr[x - r];
        cnt--;
      }
    }
  }

  for(int x = 0; x < w; x++)
  {
    double acc = 0.0;
    int cnt = 0;
    for(int y = 0; y <= r && y < h; y++)
    {
      acc += (double)tmp[(size_t)y * w + x];
      cnt++;
    }
    for(int y = 0; y < h; y++)
    {
      dst[(size_t)y * w + x] = (float)(acc / (double)cnt);
      if(y + r + 1 < h)
      {
        acc += (double)tmp[(size_t)(y + r + 1) * w + x];
        cnt++;
      }
      if(y - r >= 0)
      {
        acc -= (double)tmp[(size_t)(y - r) * w + x];
        cnt--;
      }
    }
  }
}

/* --------------------------------------------------------------------------
 * Dense linear solver (Gaussian elimination with partial pivoting)
 * -------------------------------------------------------------------------- */
static int _solve_linear(const int n, double *A, double *b, double *x)
{
  for(int i = 0; i < n; i++)
  {
    int piv = i;
    double best = fabs(A[i * n + i]);
    for(int r = i + 1; r < n; r++)
    {
      const double v = fabs(A[r * n + i]);
      if(v > best)
      {
        best = v;
        piv = r;
      }
    }
    if(best < 1e-12) return 0;

    if(piv != i)
    {
      for(int c = i; c < n; c++)
      {
        const double tmp = A[i * n + c];
        A[i * n + c] = A[piv * n + c];
        A[piv * n + c] = tmp;
      }
      const double tb = b[i];
      b[i] = b[piv];
      b[piv] = tb;
    }

    const double inv_diag = 1.0 / A[i * n + i];
    for(int r = i + 1; r < n; r++)
    {
      const double f = A[r * n + i] * inv_diag;
      if(fabs(f) < 1e-15) continue;
      for(int c = i; c < n; c++)
        A[r * n + c] -= f * A[i * n + c];
      b[r] -= f * b[i];
    }
  }

  for(int i = n - 1; i >= 0; i--)
  {
    double s = b[i];
    for(int c = i + 1; c < n; c++)
      s -= A[i * n + c] * x[c];
    x[i] = s / A[i * n + i];
  }
  return 1;
}

/* --------------------------------------------------------------------------
 * Active Film Content Box Detection (strips dark scanner borders & white glass)
 * -------------------------------------------------------------------------- */
typedef struct _active_box_t
{
  int x0, y0, x1, y1; /* half-open [x0, x1) x [y0, y1) in tile full-res pixels */
  int trimmed_l, trimmed_r, trimmed_t, trimmed_b;
} _active_box_t;

static void _set_full_box(const dt_stitch_tile_t *tile, _active_box_t *out)
{
  out->x0 = 0;
  out->y0 = 0;
  out->x1 = tile->width;
  out->y1 = tile->height;
  out->trimmed_l = 0;
  out->trimmed_r = 0;
  out->trimmed_t = 0;
  out->trimmed_b = 0;
}

static int _is_border_stat(const float p80,
                           const float p20,
                           const float dark_thr,
                           const int bright_glass,
                           const float inner_p80)
{
  if(p80 < dark_thr) return 1;
  if(bright_glass && p20 > 0.94f && p20 > inner_p80 * 1.8f) return 1;
  return 0;
}

static int _detect_active_box(const dt_stitch_tile_t *tile, _active_box_t *out)
{
  _set_full_box(tile, out);
  const int tw = tile->width;
  const int th = tile->height;
  if(tw < 32 || th < 32) return 1;

  const int max_d = tw > th ? tw : th;
  int step = (max_d + 1023) / 1024;
  if(step < 1) step = 1;

  const int pw = (tw + step - 1) / step;
  const int ph = (th + step - 1) / step;
  if(pw < 16 || ph < 16) return 1;

  float *luma = (float *)malloc((size_t)pw * ph * sizeof(float));
  if(!luma) return 0;

  if(tile->rgb)
  {
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
    for(int py = 0; py < ph; py++)
    {
      const int sy0 = py * step;
      const int sy1 = (sy0 + step < th) ? (sy0 + step) : th;
      for(int px = 0; px < pw; px++)
      {
        const int sx0 = px * step;
        const int sx1 = (sx0 + step < tw) ? (sx0 + step) : tw;
        double acc = 0.0;
        int cnt = 0;
        for(int sy = sy0; sy < sy1; sy++)
        {
          const float *row = tile->rgb + ((size_t)sy * tw + sx0) * 3;
          for(int sx = sx0; sx < sx1; sx++)
          {
            acc += (double)row[0] + (double)row[1] + (double)row[2];
            row += 3;
            cnt++;
          }
        }
        const float v = cnt > 0 ? (float)(acc / (3.0 * (double)cnt)) : 0.0f;
        luma[(size_t)py * pw + px] = v > 0.0f ? v : 0.0f;
      }
    }
  }
  else
  {
    if(!tile->read_rows)
    {
      free(luma);
      return 0;
    }
    float *strip = (float *)malloc((size_t)step * (size_t)tw * 3 * sizeof(float));
    if(!strip)
    {
      free(luma);
      return 0;
    }
    for(int py = 0; py < ph; py++)
    {
      const int sy0 = py * step;
      const int sy1 = (sy0 + step < th) ? (sy0 + step) : th;
      const int nrows = sy1 - sy0;
      if(tile->read_rows(tile->row_ctx, sy0, nrows, strip) != 0)
      {
        free(strip);
        free(luma);
        return 0;
      }
#ifdef _OPENMP
#pragma omp parallel for
#endif
      for(int px = 0; px < pw; px++)
      {
        const int sx0 = px * step;
        const int sx1 = (sx0 + step < tw) ? (sx0 + step) : tw;
        double acc = 0.0;
        int cnt = 0;
        for(int sy = 0; sy < nrows; sy++)
        {
          const float *row = strip + ((size_t)sy * tw + sx0) * 3;
          for(int sx = sx0; sx < sx1; sx++)
          {
            acc += (double)row[0] + (double)row[1] + (double)row[2];
            row += 3;
            cnt++;
          }
        }
        const float v = cnt > 0 ? (float)(acc / (3.0 * (double)cnt)) : 0.0f;
        luma[(size_t)py * pw + px] = v > 0.0f ? v : 0.0f;
      }
    }
    free(strip);
  }

  /* Interior 60% x 60% reference 80th percentile */
  const int ix0 = pw / 5;
  const int ix1 = pw - pw / 5;
  const int iy0 = ph / 5;
  const int iy1 = ph - ph / 5;
  const double inner_area = (double)(ix1 - ix0) * (double)(iy1 - iy0);
  int ss = 1;
  if(inner_area > 40000.0)
    ss = (int)ceil(sqrt(inner_area / 40000.0));
  if(ss < 1) ss = 1;

  const size_t max_samp = (size_t)(((ix1 - ix0) / ss + 2) * ((iy1 - iy0) / ss + 2));
  float *samp = (float *)malloc(max_samp * sizeof(float));
  if(!samp)
  {
    free(luma);
    return 0;
  }

  size_t ns = 0;
  for(int py = iy0; py < iy1; py += ss)
  {
    for(int px = ix0; px < ix1; px += ss)
      samp[ns++] = luma[(size_t)py * pw + px];
  }

  if(ns < 16)
  {
    free(samp);
    free(luma);
    return 1;
  }

  qsort(samp, ns, sizeof(float), _cmp_float);
  const float inner_p80 = samp[(size_t)((double)(ns - 1) * 0.80)];
  free(samp);

  if(inner_p80 < 1e-5f)
  {
    free(luma);
    return 1;
  }

  const int bright_glass = (inner_p80 < 0.65f) ? 1 : 0;

  /* Column stats over y in [ph/10 .. ph - ph/10) */
  const int y_lo = ph / 10;
  const int y_hi = ph - ph / 10;
  const int nh = y_hi - y_lo;
  float *col_buf = (float *)malloc((size_t)nh * sizeof(float));
  float *col_p80 = (float *)malloc((size_t)pw * sizeof(float));
  float *col_p20 = (float *)malloc((size_t)pw * sizeof(float));
  if(!col_buf || !col_p80 || !col_p20)
  {
    free(col_buf);
    free(col_p80);
    free(col_p20);
    free(luma);
    return 0;
  }

  for(int px = 0; px < pw; px++)
  {
    for(int k = 0; k < nh; k++)
      col_buf[k] = luma[(size_t)(y_lo + k) * pw + px];
    qsort(col_buf, (size_t)nh, sizeof(float), _cmp_float);
    col_p80[px] = col_buf[(size_t)((double)(nh - 1) * 0.80)];
    col_p20[px] = col_buf[(size_t)((double)(nh - 1) * 0.20)];
  }
  free(col_buf);

  const float dark_x_thr = inner_p80 * 0.48f;
  int ax0 = 0;
  int ax1 = pw - 1;
  const int max_l = pw / 3;
  const int min_r = (pw * 2) / 3;
  if(_is_border_stat(col_p80[0], col_p20[0], dark_x_thr, bright_glass, inner_p80))
  {
    float left_dark_thr = col_p80[0] * 2.5f;
    if(left_dark_thr < inner_p80 * 0.02f) left_dark_thr = inner_p80 * 0.02f;
    if(left_dark_thr > dark_x_thr) left_dark_thr = dark_x_thr;
    while(ax0 < max_l && _is_border_stat(col_p80[ax0], col_p20[ax0], left_dark_thr, bright_glass, inner_p80))
      ax0++;
  }
  if(_is_border_stat(col_p80[pw - 1], col_p20[pw - 1], dark_x_thr, bright_glass, inner_p80))
  {
    float right_dark_thr = col_p80[pw - 1] * 2.5f;
    if(right_dark_thr < inner_p80 * 0.02f) right_dark_thr = inner_p80 * 0.02f;
    if(right_dark_thr > dark_x_thr) right_dark_thr = dark_x_thr;
    while(ax1 > min_r && _is_border_stat(col_p80[ax1], col_p20[ax1], right_dark_thr, bright_glass, inner_p80))
      ax1--;
  }
  free(col_p80);
  free(col_p20);

  if(ax1 - ax0 < pw / 3)
  {
    ax0 = 0;
    ax1 = pw - 1;
  }

  const int trimmed_l_init = (ax0 > 2) ? 1 : 0;
  const int trimmed_r_init = (ax1 < pw - 3) ? 1 : 0;
  const int ax0_init = ax0;
  const int ax1_init = ax1;

  /* Band-aware slanted border refinement for slightly tilted scans */
  if(trimmed_l_init || trimmed_r_init)
  {
    const int n_bands = 3;
    const int band_h = nh / n_bands;
    const int max_bh = band_h + (nh % n_bands);
    const int max_shift = (int)((double)pw * 0.04);
    if(band_h >= 12)
    {
      float *bcol_buf = (float *)malloc((size_t)max_bh * sizeof(float));
      float *bcol_p80 = (float *)malloc((size_t)pw * sizeof(float));
      const int bi_w = ix1 - ix0;
      float *bsamp = (float *)malloc((size_t)bi_w * (size_t)max_bh * sizeof(float));
      if(bcol_buf && bcol_p80 && bsamp)
      {
        for(int b_idx = 0; b_idx < n_bands; b_idx++)
        {
          const int by0 = y_lo + b_idx * band_h;
          const int by1 = (b_idx == n_bands - 1) ? y_hi : (by0 + band_h);
          const int cur_bh = by1 - by0;
          if(cur_bh < 8) continue;

          size_t bns = 0;
          for(int py = by0; py < by1; py += 2)
          {
            const float *lr = luma + (size_t)py * pw;
            for(int px = ix0; px < ix1; px += 2)
              bsamp[bns++] = lr[px];
          }
          if(bns < 16) continue;
          qsort(bsamp, bns, sizeof(float), _cmp_float);
          const float band_p80 = bsamp[(size_t)((double)(bns - 1) * 0.80)];
          if(band_p80 < 0.003f) continue;

          for(int px = 0; px < pw; px++)
          {
            for(int b_y = 0; b_y < cur_bh; b_y++)
              bcol_buf[b_y] = luma[(size_t)(by0 + b_y) * pw + px];
            qsort(bcol_buf, (size_t)cur_bh, sizeof(float), _cmp_float);
            bcol_p80[px] = bcol_buf[(size_t)((double)(cur_bh - 1) * 0.80)];
          }

          const float bthr_cap = band_p80 * 0.35f;
          if(trimmed_l_init && bcol_p80[0] < bthr_cap)
          {
            float bl_thr = bcol_p80[0] * 2.5f;
            if(bl_thr < band_p80 * 0.03f) bl_thr = band_p80 * 0.03f;
            if(bl_thr > bthr_cap) bl_thr = bthr_cap;
            int bx0 = 0;
            while(bx0 < max_l && bcol_p80[bx0] < bl_thr) bx0++;
            const int cap_l = ax0_init + max_shift;
            if(bx0 > cap_l) bx0 = cap_l;
            if(bx0 > ax0) ax0 = bx0;
          }
          if(trimmed_r_init && bcol_p80[pw - 1] < bthr_cap)
          {
            float br_thr = bcol_p80[pw - 1] * 2.5f;
            if(br_thr < band_p80 * 0.03f) br_thr = band_p80 * 0.03f;
            if(br_thr > bthr_cap) br_thr = bthr_cap;
            int bx1 = pw - 1;
            while(bx1 > min_r && bcol_p80[bx1] < br_thr) bx1--;
            const int cap_r = ax1_init - max_shift;
            if(bx1 < cap_r) bx1 = cap_r;
            if(bx1 < ax1) ax1 = bx1;
          }
        }
      }
      free(bcol_buf);
      free(bcol_p80);
      free(bsamp);

      if(ax1 - ax0 < pw / 3)
      {
        ax0 = ax0_init;
        ax1 = ax1_init;
      }
    }
  }

  /* Row stats over x in [ax0 .. ax1] */
  const int nw = ax1 - ax0 + 1;
  float *row_buf = (float *)malloc((size_t)nw * sizeof(float));
  float *row_p80 = (float *)malloc((size_t)ph * sizeof(float));
  float *row_p20 = (float *)malloc((size_t)ph * sizeof(float));
  if(!row_buf || !row_p80 || !row_p20)
  {
    free(row_buf);
    free(row_p80);
    free(row_p20);
    free(luma);
    return 0;
  }

  for(int py = 0; py < ph; py++)
  {
    const float *lr = luma + (size_t)py * pw + ax0;
    memcpy(row_buf, lr, (size_t)nw * sizeof(float));
    qsort(row_buf, (size_t)nw, sizeof(float), _cmp_float);
    row_p80[py] = row_buf[(size_t)((double)(nw - 1) * 0.80)];
    row_p20[py] = row_buf[(size_t)((double)(nw - 1) * 0.20)];
  }
  free(row_buf);

  const float dark_y_thr = inner_p80 * 0.25f;
  int ay0 = 0;
  int ay1 = ph - 1;
  const int max_t = ph / 4;
  const int min_b = (ph * 3) / 4;
  if(_is_border_stat(row_p80[0], row_p20[0], dark_y_thr, bright_glass, inner_p80))
  {
    const float top_edge_p80 = row_p80[0];
    float top_dark_thr = top_edge_p80 * 1.8f;
    if(top_dark_thr < inner_p80 * 0.008f) top_dark_thr = inner_p80 * 0.008f;
    if(top_dark_thr > dark_y_thr) top_dark_thr = dark_y_thr;
    while(ay0 < max_t && _is_border_stat(row_p80[ay0], row_p20[ay0], top_dark_thr, bright_glass, inner_p80))
      ay0++;
  }
  if(_is_border_stat(row_p80[ph - 1], row_p20[ph - 1], dark_y_thr, bright_glass, inner_p80))
  {
    const float bot_edge_p80 = row_p80[ph - 1];
    float bot_dark_thr = bot_edge_p80 * 1.8f;
    if(bot_dark_thr < inner_p80 * 0.008f) bot_dark_thr = inner_p80 * 0.008f;
    if(bot_dark_thr > dark_y_thr) bot_dark_thr = dark_y_thr;
    while(ay1 > min_b && _is_border_stat(row_p80[ay1], row_p20[ay1], bot_dark_thr, bright_glass, inner_p80))
      ay1--;
  }
  free(row_p80);
  free(row_p20);
  free(luma);

  if(ay1 - ay0 < ph / 3)
  {
    ay0 = 0;
    ay1 = ph - 1;
  }

  const int trimmed_l = (ax0 > 2) ? 1 : 0;
  const int trimmed_r = (ax1 < pw - 3) ? 1 : 0;
  const int trimmed_t = (ay0 > 2) ? 1 : 0;
  const int trimmed_b = (ay1 < ph - 3) ? 1 : 0;

  int pad_x = (int)((double)pw * 0.008);
  if(pad_x < 2) pad_x = 2;
  int pad_y = (int)((double)ph * 0.008);
  if(pad_y < 2) pad_y = 2;

  if(trimmed_l) ax0 = _clampi(ax0 + pad_x, 0, pw / 2 - 1);
  if(trimmed_r) ax1 = _clampi(ax1 - pad_x, pw / 2, pw - 1);
  if(trimmed_t) ay0 = _clampi(ay0 + pad_y, 0, ph / 2 - 1);
  if(trimmed_b) ay1 = _clampi(ay1 - pad_y, ph / 2, ph - 1);

  out->trimmed_l = trimmed_l;
  out->trimmed_r = trimmed_r;
  out->trimmed_t = trimmed_t;
  out->trimmed_b = trimmed_b;

  out->x0 = trimmed_l ? _clampi(ax0 * step, 0, tw - 1) : 0;
  out->x1 = trimmed_r ? _clampi((ax1 + 1) * step, out->x0 + 1, tw) : tw;
  out->y0 = trimmed_t ? _clampi(ay0 * step, 0, th - 1) : 0;
  out->y1 = trimmed_b ? _clampi((ay1 + 1) * step, out->y0 + 1, th) : th;
  return 1;
}

/* --------------------------------------------------------------------------
 * Feature Proxies (band-pass DoG of adaptive log-luma, local-contrast normalized)
 * -------------------------------------------------------------------------- */
typedef struct _proxy_tile_t
{
  _active_box_t box;
  int cw, ch;
  float *cfeat;
  unsigned char *cmask;
  int cact;
  int fw, fh;
  float *ffeat;
  unsigned char *fmask;
  int fact;
  float *frgb;
  float fp90;
} _proxy_tile_t;

static void _free_proxies(_proxy_tile_t *proxies, const int n)
{
  if(!proxies) return;
  for(int i = 0; i < n; i++)
  {
    free(proxies[i].cfeat);
    free(proxies[i].cmask);
    free(proxies[i].ffeat);
    free(proxies[i].fmask);
    free(proxies[i].frgb);
  }
  free(proxies);
}

static int _build_feature_proxy(const dt_stitch_tile_t *src,
                                const _active_box_t *box,
                                const int scale,
                                const int want_rgb,
                                const int is_coarse,
                                int *out_w,
                                int *out_h,
                                float **out_feat,
                                unsigned char **out_mask,
                                int *out_act,
                                float **out_rgb,
                                float *out_p90)
{
  const int pw = (src->width + scale - 1) / scale;
  const int ph = (src->height + scale - 1) / scale;
  *out_w = pw;
  *out_h = ph;
  *out_feat = NULL;
  *out_mask = NULL;
  *out_act = 0;
  if(out_rgb) *out_rgb = NULL;
  if(out_p90) *out_p90 = 0.0f;

  const size_t total = (size_t)pw * ph;
  float *raw = (float *)calloc(total, sizeof(float));
  float *logl = (float *)malloc(total * sizeof(float));
  unsigned char *mask = (unsigned char *)calloc(total, 1);
  float *rgb = want_rgb ? (float *)malloc(total * 3 * sizeof(float)) : NULL;
  if(!raw || !logl || !mask || (want_rgb && !rgb))
  {
    free(raw);
    free(logl);
    free(mask);
    free(rgb);
    return 0;
  }

  int rx0 = box->x0 / scale;
  int rx1 = (box->x1 + scale - 1) / scale;
  int ry0 = box->y0 / scale;
  int ry1 = (box->y1 + scale - 1) / scale;

  const double inset_frac = is_coarse ? 0.02 : 0.015;
  int rpad_x = (int)((double)pw * inset_frac);
  int rpad_y = (int)((double)ph * inset_frac);
  const int min_pad = is_coarse ? 3 : 2;
  if(rpad_x < min_pad) rpad_x = min_pad;
  if(rpad_y < min_pad) rpad_y = min_pad;

  if(box->trimmed_l) rx0 += rpad_x;
  if(box->trimmed_r) rx1 -= rpad_x;
  if(box->trimmed_t) ry0 += rpad_y;
  if(box->trimmed_b) ry1 -= rpad_y;

  rx0 = _clampi(rx0, 0, pw - 2);
  rx1 = _clampi(rx1, rx0 + 1, pw);
  ry0 = _clampi(ry0, 0, ph - 2);
  ry1 = _clampi(ry1, ry0 + 1, ph);

  /* Downsample full RGB if requested, and linear luma everywhere */
  if(src->rgb)
  {
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
    for(int py = 0; py < ph; py++)
    {
      const int y0 = py * scale;
      const int y1 = (y0 + scale < src->height) ? (y0 + scale) : src->height;
      const int in_y = (py >= ry0 && py < ry1);
      for(int px = 0; px < pw; px++)
      {
        const int in_m = in_y && (px >= rx0 && px < rx1);
        if(!in_m && !want_rgb) continue;

        const int x0 = px * scale;
        const int x1 = (x0 + scale < src->width) ? (x0 + scale) : src->width;
        double sr = 0.0, sg = 0.0, sb = 0.0;
        int cnt = 0;
        for(int sy = y0; sy < y1; sy++)
        {
          const float *row = src->rgb + ((size_t)sy * src->width + x0) * 3;
          for(int sx = x0; sx < x1; sx++)
          {
            sr += (double)row[0];
            sg += (double)row[1];
            sb += (double)row[2];
            row += 3;
            cnt++;
          }
        }
        const float inv = cnt > 0 ? 1.0f / (float)cnt : 0.0f;
        const float rv = (float)sr * inv;
        const float gv = (float)sg * inv;
        const float bv = (float)sb * inv;
        const size_t idx = (size_t)py * pw + px;
        if(rgb)
        {
          rgb[3 * idx] = rv;
          rgb[3 * idx + 1] = gv;
          rgb[3 * idx + 2] = bv;
        }
        if(in_m)
        {
          float lv = (rv + gv + bv) * (1.0f / 3.0f);
          if(lv < 0.0f) lv = 0.0f;
          raw[idx] = lv;
          mask[idx] = 1;
        }
      }
    }
  }
  else
  {
    if(!src->read_rows)
    {
      free(raw);
      free(logl);
      free(mask);
      free(rgb);
      return 0;
    }
    float *strip = (float *)malloc((size_t)scale * (size_t)src->width * 3 * sizeof(float));
    if(!strip)
    {
      free(raw);
      free(logl);
      free(mask);
      free(rgb);
      return 0;
    }
    for(int py = 0; py < ph; py++)
    {
      const int in_y = (py >= ry0 && py < ry1);
      if(!in_y && !want_rgb) continue;
      const int y0 = py * scale;
      const int y1 = (y0 + scale < src->height) ? (y0 + scale) : src->height;
      const int nrows = y1 - y0;
      if(src->read_rows(src->row_ctx, y0, nrows, strip) != 0)
      {
        free(strip);
        free(raw);
        free(logl);
        free(mask);
        free(rgb);
        return 0;
      }
#ifdef _OPENMP
#pragma omp parallel for
#endif
      for(int px = 0; px < pw; px++)
      {
        const int in_m = in_y && (px >= rx0 && px < rx1);
        if(!in_m && !want_rgb) continue;

        const int x0 = px * scale;
        const int x1 = (x0 + scale < src->width) ? (x0 + scale) : src->width;
        double sr = 0.0, sg = 0.0, sb = 0.0;
        int cnt = 0;
        for(int sy = 0; sy < nrows; sy++)
        {
          const float *row = strip + ((size_t)sy * src->width + x0) * 3;
          for(int sx = x0; sx < x1; sx++)
          {
            sr += (double)row[0];
            sg += (double)row[1];
            sb += (double)row[2];
            row += 3;
            cnt++;
          }
        }
        const float inv = cnt > 0 ? 1.0f / (float)cnt : 0.0f;
        const float rv = (float)sr * inv;
        const float gv = (float)sg * inv;
        const float bv = (float)sb * inv;
        const size_t idx = (size_t)py * pw + px;
        if(rgb)
        {
          rgb[3 * idx] = rv;
          rgb[3 * idx + 1] = gv;
          rgb[3 * idx + 2] = bv;
        }
        if(in_m)
        {
          float lv = (rv + gv + bv) * (1.0f / 3.0f);
          if(lv < 0.0f) lv = 0.0f;
          raw[idx] = lv;
          mask[idx] = 1;
        }
      }
    }
    free(strip);
  }

  float vmax = 1e-4f;
  int act = 0;
  for(size_t k = 0; k < total; k++)
  {
    if(mask[k])
    {
      act++;
      if(raw[k] > vmax) vmax = raw[k];
    }
  }

  if(out_p90)
  {
    float p90 = vmax * 0.5f;
    if(act > 32)
    {
      const int step_s = (act > 20000) ? (act / 20000) : 1;
      float *sb = (float *)malloc((size_t)(act / step_s + 2) * sizeof(float));
      if(sb)
      {
        size_t sn = 0;
        int seen = 0;
        for(size_t k = 0; k < total; k++)
        {
          if(!mask[k]) continue;
          if((seen % step_s) == 0) sb[sn++] = raw[k];
          seen++;
        }
        if(sn > 0)
        {
          qsort(sb, sn, sizeof(float), _cmp_float);
          p90 = sb[(size_t)((double)(sn - 1) * 0.90)];
        }
        free(sb);
      }
    }
    *out_p90 = p90;
  }

  float eps = vmax * 0.005f;
  if(eps < 1e-5f) eps = 1e-5f;

  /* Clamp outside active box to nearest active interior pixel before blurring */
  for(int py = 0; py < ph; py++)
  {
    const int cy = _clampi(py, ry0, ry1 - 1);
    for(int px = 0; px < pw; px++)
    {
      const int cx = _clampi(px, rx0, rx1 - 1);
      const float v = raw[(size_t)cy * pw + cx];
      logl[(size_t)py * pw + px] = log2f((v > 0.0f ? v : 0.0f) + eps);
    }
  }
  free(raw);

  const int min_wh = pw < ph ? pw : ph;
  const int r_fine = 1;

  if(!is_coarse)
  {
    /* Fine stage: masked 3x3-smoothed adaptive log2(luma + eps) for unbiased sub-pixel peaks */
    float *tmp_f = (float *)malloc(total * sizeof(float));
    float *fluma = (float *)malloc(total * sizeof(float));
    if(!tmp_f || !fluma)
    {
      free(tmp_f);
      free(fluma);
      free(logl);
      free(mask);
      free(rgb);
      return 0;
    }
    _box_blur_sep(logl, fluma, tmp_f, pw, ph, r_fine);
    free(tmp_f);
    free(logl);
    for(size_t k = 0; k < total; k++)
    {
      if(!mask[k]) fluma[k] = 0.0f;
    }
    *out_feat = fluma;
    *out_mask = mask;
    *out_act = act;
    if(out_rgb) *out_rgb = rgb;
    return 1;
  }

  float *b1 = (float *)malloc(total * sizeof(float));
  float *b2 = (float *)malloc(total * sizeof(float));
  float *tmp = (float *)malloc(total * sizeof(float));
  float *dog = (float *)malloc(total * sizeof(float));
  float *dog2 = (float *)malloc(total * sizeof(float));
  if(!b1 || !b2 || !tmp || !dog || !dog2)
  {
    free(b1);
    free(b2);
    free(tmp);
    free(dog);
    free(dog2);
    free(logl);
    free(mask);
    free(rgb);
    return 0;
  }

  const int r_coarse = _clampi(min_wh / 20, 5, 14);

  _box_blur_sep(logl, b1, tmp, pw, ph, r_fine);
  _box_blur_sep(logl, b2, tmp, pw, ph, r_coarse);
  _box_blur_sep(b2, b2, tmp, pw, ph, r_coarse);
  free(logl);

  double var_sum = 0.0;
  for(size_t k = 0; k < total; k++)
  {
    if(mask[k])
    {
      const float dv = b1[k] - b2[k];
      dog[k] = dv;
      dog2[k] = dv * dv;
      var_sum += (double)dv * (double)dv;
    }
    else
    {
      dog[k] = 0.0f;
      dog2[k] = 0.0f;
    }
  }

  const float global_std = (act > 0) ? sqrtf((float)(var_sum / (double)act)) : 0.01f;
  const float std_floor = global_std * 0.5f + 1e-4f;

  _box_blur_sep(dog2, b1, tmp, pw, ph, r_coarse * 2);
  free(dog2);
  free(b2);
  free(tmp);

  for(size_t k = 0; k < total; k++)
  {
    if(mask[k])
    {
      const float lstd = sqrtf(b1[k] > 0.0f ? b1[k] : 0.0f);
      float v = dog[k] / (lstd + std_floor);
      if(v > 3.5f) v = 3.5f;
      else if(v < -3.5f) v = -3.5f;
      dog[k] = v;
    }
    else
    {
      dog[k] = 0.0f;
    }
  }
  free(b1);

  *out_feat = dog;
  *out_mask = mask;
  *out_act = act;
  if(out_rgb) *out_rgb = rgb;
  return 1;
}

/* Rotate masked feature image around its center by theta_rad (inverse map -theta).
 * Output pixel is valid only when all 4 bilinear source corners are valid. */
static void _rotate_feat_mask(const float *src,
                              const unsigned char *smask,
                              const int w,
                              const int h,
                              const double theta_rad,
                              float *dst,
                              unsigned char *dmask)
{
  const double cs = cos(theta_rad);
  const double sn = sin(theta_rad);
  const double cx = 0.5 * (double)(w - 1);
  const double cy = 0.5 * (double)(h - 1);

  for(int y = 0; y < h; y++)
  {
    const double dy = (double)y - cy;
    for(int x = 0; x < w; x++)
    {
      const double dx = (double)x - cx;
      const double sx = cs * dx + sn * dy + cx;
      const double sy = -sn * dx + cs * dy + cy;
      const size_t idx = (size_t)y * w + x;
      if(sx >= 0.0 && sx <= (double)(w - 1) && sy >= 0.0 && sy <= (double)(h - 1))
      {
        const int x0 = (int)floor(sx);
        const int y0 = (int)floor(sy);
        const int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
        const int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
        const size_t i00 = (size_t)y0 * w + x0;
        const size_t i10 = (size_t)y0 * w + x1;
        const size_t i01 = (size_t)y1 * w + x0;
        const size_t i11 = (size_t)y1 * w + x1;
        if(smask[i00] && smask[i10] && smask[i01] && smask[i11])
        {
          const float fx = (float)(sx - (double)x0);
          const float fy = (float)(sy - (double)y0);
          const float v0 = src[i00] + fx * (src[i10] - src[i00]);
          const float v1 = src[i01] + fx * (src[i11] - src[i01]);
          dst[idx] = v0 + fy * (v1 - v0);
          dmask[idx] = 1;
        }
        else
        {
          dst[idx] = 0.0f;
          dmask[idx] = 0;
        }
      }
      else
      {
        dst[idx] = 0.0f;
        dmask[idx] = 0;
      }
    }
  }
}

/* --------------------------------------------------------------------------
 * Padfield (2012) Exact Masked FFT Normalized Cross-Correlation
 * -------------------------------------------------------------------------- */
typedef struct _match_res_t
{
  int dx;
  int dy;
  double ncc;
  double score;
  double psr;
  int overlap_px;
} _match_res_t;

static void _pack_real(const float *src, const int w, const int h, const int P, const int Q, float *dst)
{
  memset(dst, 0, (size_t)P * Q * 2 * sizeof(float));
  for(int y = 0; y < h; y++)
  {
    const float *sr = src + (size_t)y * w;
    float *dr = dst + (size_t)y * P * 2;
    for(int x = 0; x < w; x++)
      dr[2 * x] = sr[x];
  }
}

static void _pack_sq(const float *src, const int w, const int h, const int P, const int Q, float *dst)
{
  memset(dst, 0, (size_t)P * Q * 2 * sizeof(float));
  for(int y = 0; y < h; y++)
  {
    const float *sr = src + (size_t)y * w;
    float *dr = dst + (size_t)y * P * 2;
    for(int x = 0; x < w; x++)
      dr[2 * x] = sr[x] * sr[x];
  }
}

static void _pack_mask(const unsigned char *m, const int w, const int h, const int P, const int Q, float *dst)
{
  memset(dst, 0, (size_t)P * Q * 2 * sizeof(float));
  for(int y = 0; y < h; y++)
  {
    const unsigned char *sr = m + (size_t)y * w;
    float *dr = dst + (size_t)y * P * 2;
    for(int x = 0; x < w; x++)
      dr[2 * x] = sr[x] ? 1.0f : 0.0f;
  }
}

static void _mul_conj(const float *A, const float *B, float *C, const size_t count)
{
  for(size_t k = 0; k < count; k++)
  {
    const float ar = A[2 * k];
    const float ai = A[2 * k + 1];
    const float br = B[2 * k];
    const float bi = -B[2 * k + 1];
    C[2 * k] = ar * br - ai * bi;
    C[2 * k + 1] = ar * bi + ai * br;
  }
}

static int _padfield_masked_ncc(const float *Fi,
                                const float *Fi2,
                                const float *Mi,
                                const int wi,
                                const int hi,
                                const int act_i,
                                const float *fj,
                                const unsigned char *mj,
                                const int wj,
                                const int hj,
                                const int act_j,
                                const int P,
                                const int Q,
                                _match_res_t *out)
{
  out->dx = 0;
  out->dy = 0;
  out->ncc = -1.0;
  out->score = -1.0;
  out->psr = 0.0;
  out->overlap_px = 0;

  const size_t pq = (size_t)P * Q;
  float *Fj = (float *)malloc(pq * 2 * sizeof(float));
  float *Fj2 = (float *)malloc(pq * 2 * sizeof(float));
  float *Mj = (float *)malloc(pq * 2 * sizeof(float));
  float *work = (float *)malloc(pq * 2 * sizeof(float));
  float *N_map = (float *)malloc(pq * sizeof(float));
  float *SI_map = (float *)malloc(pq * sizeof(float));
  float *SJ_map = (float *)malloc(pq * sizeof(float));
  float *SI2_map = (float *)malloc(pq * sizeof(float));
  float *SJ2_map = (float *)malloc(pq * sizeof(float));
  float *SIJ_map = (float *)malloc(pq * sizeof(float));
  if(!Fj || !Fj2 || !Mj || !work || !N_map || !SI_map || !SJ_map || !SI2_map || !SJ2_map || !SIJ_map)
  {
    free(Fj);
    free(Fj2);
    free(Mj);
    free(work);
    free(N_map);
    free(SI_map);
    free(SJ_map);
    free(SI2_map);
    free(SJ2_map);
    free(SIJ_map);
    return 0;
  }

  int ok = 1;
  _pack_real(fj, wj, hj, P, Q, Fj);
  ok = ok && _fft2d(Fj, P, Q, 0);
  _pack_sq(fj, wj, hj, P, Q, Fj2);
  ok = ok && _fft2d(Fj2, P, Q, 0);
  _pack_mask(mj, wj, hj, P, Q, Mj);
  ok = ok && _fft2d(Mj, P, Q, 0);

  if(ok)
  {
    _mul_conj(Mi, Mj, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) N_map[k] = work[2 * k];

    _mul_conj(Fi, Mj, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) SI_map[k] = work[2 * k];

    _mul_conj(Mi, Fj, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) SJ_map[k] = work[2 * k];

    _mul_conj(Fi2, Mj, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) SI2_map[k] = work[2 * k];

    _mul_conj(Mi, Fj2, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) SJ2_map[k] = work[2 * k];

    _mul_conj(Fi, Fj, work, pq);
    ok = ok && _fft2d(work, P, Q, 1);
    for(size_t k = 0; k < pq; k++) SIJ_map[k] = work[2 * k];
  }

  free(Fj);
  free(Fj2);
  free(Mj);
  free(work);

  if(!ok)
  {
    free(N_map);
    free(SI_map);
    free(SJ_map);
    free(SI2_map);
    free(SJ2_map);
    free(SIJ_map);
    return 0;
  }

  const int min_wi_wj = wi < wj ? wi : wj;
  const int min_hi_hj = hi < hj ? hi : hj;
  const int min_side = min_wi_wj < min_hi_hj ? min_wi_wj : min_hi_hj;
  const int min_span = _clampi(min_side / 10, 12, 24);

  const int min_act = act_i < act_j ? act_i : act_j;
  float min_ov = (float)min_act * 0.06f;
  if(min_ov < 300.0f) min_ov = 300.0f;
  const double K = (double)min_act * 0.05;

  double best_score = -1.0;
  double best_ncc = -1.0;
  int best_dx = 0;
  int best_dy = 0;
  int best_ov = 0;
  double ncc_sum = 0.0;
  double ncc_sq = 0.0;
  size_t ncc_cnt = 0;

  for(int y = 0; y < Q; y++)
  {
    const int dy = (y <= Q / 2) ? y : (y - Q);
    if(dy <= -hj + min_span || dy >= hi - min_span) continue;
    const size_t row_off = (size_t)y * P;
    for(int x = 0; x < P; x++)
    {
      const int dx = (x <= P / 2) ? x : (x - P);
      if(dx <= -wj + min_span || dx >= wi - min_span) continue;
      const size_t k = row_off + (size_t)x;
      const float N = N_map[k];
      if(N < min_ov) continue;
      const double inv_N = 1.0 / (double)N;
      const double si = (double)SI_map[k];
      const double sj = (double)SJ_map[k];
      const double vi = (double)SI2_map[k] - si * si * inv_N;
      const double vj = (double)SJ2_map[k] - sj * sj * inv_N;
      if(vi <= 1e-3 || vj <= 1e-3) continue;
      const double cov = (double)SIJ_map[k] - si * sj * inv_N;
      double ncc = cov / sqrt(vi * vj);
      if(ncc > 1.0) ncc = 1.0;
      else if(ncc < -1.0) ncc = -1.0;
      ncc_sum += ncc;
      ncc_sq += ncc * ncc;
      ncc_cnt++;
      const double sc = ncc * sqrt((double)N / ((double)N + K));
      if(sc > best_score)
      {
        best_score = sc;
        best_ncc = ncc;
        best_dx = dx;
        best_dy = dy;
        best_ov = (int)N;
      }
    }
  }

  double psr = 0.0;
  if(ncc_cnt > 100 && best_ncc > 0.0)
  {
    const double mean = ncc_sum / (double)ncc_cnt;
    const double var = ncc_sq / (double)ncc_cnt - mean * mean;
    const double sd = sqrt(var > 1e-12 ? var : 1e-12);
    psr = (best_ncc - mean) / sd;
  }

  free(N_map);
  free(SI_map);
  free(SJ_map);
  free(SI2_map);
  free(SJ2_map);
  free(SIJ_map);

  out->dx = best_dx;
  out->dy = best_dy;
  out->ncc = best_ncc;
  out->score = best_score;
  out->psr = psr;
  out->overlap_px = best_ov;
  return 1;
}

/* --------------------------------------------------------------------------
 * Masked Fine Sub-Pixel NCC Refinement
 * -------------------------------------------------------------------------- */
static double _compute_ncc_window(const float *li,
                                  const unsigned char *valid_i,
                                  const int wi,
                                  const int hi,
                                  const float *lj,
                                  const unsigned char *valid_j,
                                  const int wj,
                                  const int hj,
                                  const int dx,
                                  const int dy,
                                  const int wx0,
                                  const int wy0,
                                  const int wx1,
                                  const int wy1,
                                  const int max_samples,
                                  int *out_cnt)
{
  if(out_cnt) *out_cnt = 0;
  const int ow = wx1 - wx0;
  const int oh = wy1 - wy0;
  if(ow < 16 || oh < 16 || wy0 < 0 || wx0 < 0 || wy1 > hi || wx1 > wi) return -1.0;

  int step = 1;
  const double ov_area = (double)ow * (double)oh;
  if(max_samples > 0 && ov_area > (double)max_samples)
    step = (int)ceil(sqrt(ov_area / (double)max_samples));

  double sum_i = 0.0, sum_j = 0.0;
  double sum_ii = 0.0, sum_jj = 0.0, sum_ij = 0.0;
  int cnt = 0;

  for(int yi = wy0; yi < wy1; yi += step)
  {
    const int yj = yi - dy;
    if(yj < 0 || yj >= hj) continue;
    const float *ri = li + (size_t)yi * wi;
    const unsigned char *vi_row = valid_i ? (valid_i + (size_t)yi * wi) : NULL;
    const float *rj = lj + (size_t)yj * wj;
    const unsigned char *vj_row = valid_j ? (valid_j + (size_t)yj * wj) : NULL;
    for(int xi = wx0; xi < wx1; xi += step)
    {
      const int xj = xi - dx;
      if(xj < 0 || xj >= wj) continue;
      if((vi_row && !vi_row[xi]) || (vj_row && !vj_row[xj])) continue;
      const double a = (double)ri[xi];
      const double b = (double)rj[xj];
      sum_i += a;
      sum_j += b;
      sum_ii += a * a;
      sum_jj += b * b;
      sum_ij += a * b;
      cnt++;
    }
  }

  if(out_cnt) *out_cnt = cnt * step * step;
  if(cnt < 64) return -1.0;
  const double inv_n = 1.0 / (double)cnt;
  const double mi = sum_i * inv_n;
  const double mj = sum_j * inv_n;
  const double vi = sum_ii - sum_i * mi;
  const double vj = sum_jj - sum_j * mj;
  if(vi <= 1e-12 || vj <= 1e-12) return -1.0;
  const double cov = sum_ij - sum_i * mj;
  return cov / sqrt(vi * vj);
}

static double _compute_ncc(const float *li,
                           const unsigned char *valid_i,
                           const int wi,
                           const int hi,
                           const float *lj,
                           const unsigned char *valid_j,
                           const int wj,
                           const int hj,
                           const int dx,
                           const int dy,
                           const int max_samples,
                           int *out_cnt)
{
  if(out_cnt) *out_cnt = 0;
  const int x0 = dx > 0 ? dx : 0;
  const int y0 = dy > 0 ? dy : 0;
  const int x1 = (wi < wj + dx) ? wi : (wj + dx);
  const int y1 = (hi < hj + dy) ? hi : (hj + dy);

  const int ow = x1 - x0;
  const int oh = y1 - y0;
  if(ow < 16 || oh < 16) return -1.0;

  const double area_i = (double)wi * (double)hi;
  const double area_j = (double)wj * (double)hj;
  const double min_area = area_i < area_j ? area_i : area_j;
  if((double)ow * (double)oh < 0.04 * min_area) return -1.0;

  return _compute_ncc_window(li, valid_i, wi, hi, lj, valid_j, wj, hj,
                             dx, dy, x0, y0, x1, y1, max_samples, out_cnt);
}

/* Parabolic subpixel offset in [-0.5, 0.5] from f(-1), f(0), f(+1). */
static double _parabolic_peak(const double fm, const double f0, const double fp)
{
  const double denom = 2.0 * (fm - 2.0 * f0 + fp);
  if(fabs(denom) < 1e-12 || (fm - 2.0 * f0 + fp) >= 0.0) return 0.0;
  return _clampd((fm - fp) / denom, -0.5, 0.5);
}

static double _fine_search_shift(const float *li,
                                 const unsigned char *valid_i,
                                 const int wi,
                                 const int hi,
                                 const float *lj,
                                 const unsigned char *valid_j,
                                 const int wj,
                                 const int hj,
                                 const int cx_guess,
                                 const int cy_guess,
                                 const int rad,
                                 double *out_dx,
                                 double *out_dy,
                                 int *out_ov_px)
{
  const int span = 2 * rad + 1;
  double *grid = (double *)malloc((size_t)span * span * sizeof(double));
  if(!grid) return -1.0;

  double best = -1.0;
  int bx = 0, by = 0;
  int best_ov = 0;
  int cur_cx = cx_guess, cur_cy = cy_guess;
  const int margin = rad + 2;

  for(int pass = 0; pass < 48; pass++)
  {
    const int x0 = (cur_cx > 0 ? cur_cx : 0) + margin;
    const int y0 = (cur_cy > 0 ? cur_cy : 0) + margin;
    const int x1 = (wi < wj + cur_cx ? wi : wj + cur_cx) - margin;
    const int y1 = (hi < hj + cur_cy ? hi : hj + cur_cy) - margin;
    const int use_fixed = (x1 - x0 >= 16 && y1 - y0 >= 16);

    best = -1.0;
    bx = 0;
    by = 0;
    best_ov = 0;
    for(int oy = -rad; oy <= rad; oy++)
    {
      for(int ox = -rad; ox <= rad; ox++)
      {
        int ov_c = 0;
        const double v = use_fixed
          ? _compute_ncc_window(li, valid_i, wi, hi, lj, valid_j, wj, hj,
                                cur_cx + ox, cur_cy + oy, x0, y0, x1, y1, 800000, &ov_c)
          : _compute_ncc(li, valid_i, wi, hi, lj, valid_j, wj, hj,
                         cur_cx + ox, cur_cy + oy, 800000, &ov_c);
        grid[(oy + rad) * span + (ox + rad)] = v;
        if(v > best)
        {
          best = v;
          bx = ox;
          by = oy;
          best_ov = ov_c;
        }
      }
    }
    if((abs(bx) < rad && abs(by) < rad) || best < 0.0)
      break;
    cur_cx += bx;
    cur_cy += by;
    if(abs(cur_cx - cx_guess) > 64 || abs(cur_cy - cy_guess) > 64)
      break;
  }

  double subx = 0.0, suby = 0.0;
  double sub_boost = 0.0;
  if(bx > -rad && bx < rad)
  {
    const double fm = grid[(by + rad) * span + (bx - 1 + rad)];
    const double f0 = grid[(by + rad) * span + (bx + rad)];
    const double fp = grid[(by + rad) * span + (bx + 1 + rad)];
    if(fm > -0.5 && fp > -0.5)
    {
      subx = _parabolic_peak(fm, f0, fp);
      const double d2 = fm - 2.0 * f0 + fp;
      if(d2 < -1e-12) sub_boost += -(fp - fm) * (fp - fm) / (8.0 * d2);
    }
  }
  if(by > -rad && by < rad)
  {
    const double fm = grid[(by - 1 + rad) * span + (bx + rad)];
    const double f0 = grid[(by + rad) * span + (bx + rad)];
    const double fp = grid[(by + 1 + rad) * span + (bx + rad)];
    if(fm > -0.5 && fp > -0.5)
    {
      suby = _parabolic_peak(fm, f0, fp);
      const double d2 = fm - 2.0 * f0 + fp;
      if(d2 < -1e-12) sub_boost += -(fp - fm) * (fp - fm) / (8.0 * d2);
    }
  }

  *out_dx = (double)(cur_cx + bx) + subx;
  *out_dy = (double)(cur_cy + by) + suby;
  if(out_ov_px) *out_ov_px = best_ov;
  free(grid);
  return best + sub_boost;
}

/* --------------------------------------------------------------------------
 * Pairwise Link, MST & Global Optimization
 * -------------------------------------------------------------------------- */
typedef struct _stitch_link_t
{
  int i, j;         /* tile indices (0 <= i < j < n) */
  double theta_ij;  /* radians: R(theta_ij) * x_j + t_ij = x_i */
  double tx_ij;
  double ty_ij;
  double ncc;
  double score;
  double psr;
  double quality;
  int in_mst;
  int active;
} _stitch_link_t;

static int _cmp_link_desc(const void *a, const void *b)
{
  const _stitch_link_t *la = (const _stitch_link_t *)a;
  const _stitch_link_t *lb = (const _stitch_link_t *)b;
  if(lb->quality > la->quality) return 1;
  if(lb->quality < la->quality) return -1;
  if(lb->ncc > la->ncc) return 1;
  if(lb->ncc < la->ncc) return -1;
  return 0;
}

static int _uf_find(int *parent, int x)
{
  while(parent[x] != x)
  {
    parent[x] = parent[parent[x]];
    x = parent[x];
  }
  return x;
}

static int _is_connected(const int n,
                         const _stitch_link_t *links,
                         const int num_links,
                         const int ref,
                         int *out_first_unreach)
{
  int vis[STITCH_MAX_TILES] = { 0 };
  int queue[STITCH_MAX_TILES];
  int qh = 0, qt = 0;
  vis[ref] = 1;
  queue[qt++] = ref;

  while(qh < qt)
  {
    const int u = queue[qh++];
    for(int l = 0; l < num_links; l++)
    {
      if(!links[l].active) continue;
      int v = -1;
      if(links[l].i == u) v = links[l].j;
      else if(links[l].j == u) v = links[l].i;
      if(v >= 0 && !vis[v])
      {
        vis[v] = 1;
        queue[qt++] = v;
      }
    }
  }

  for(int i = 0; i < n; i++)
  {
    if(!vis[i])
    {
      if(out_first_unreach) *out_first_unreach = i;
      return 0;
    }
  }
  return 1;
}

static int _solve_global_theta(const int n,
                               const _stitch_link_t *links,
                               const int num_links,
                               const int ref,
                               double *theta_out)
{
  if(n <= 1)
  {
    theta_out[0] = 0.0;
    return 1;
  }

  int map[STITCH_MAX_TILES];
  int idx = 0;
  for(int i = 0; i < n; i++)
    map[i] = (i == ref) ? -1 : idx++;

  const int m = n - 1;
  double *A = (double *)calloc((size_t)m * m, sizeof(double));
  double *b = (double *)calloc((size_t)m, sizeof(double));
  double *sol = (double *)calloc((size_t)m, sizeof(double));
  if(!A || !b || !sol)
  {
    free(A);
    free(b);
    free(sol);
    return 0;
  }

  for(int l = 0; l < num_links; l++)
  {
    if(!links[l].active) continue;
    const int u = links[l].i;
    const int v = links[l].j;
    const double n2 = links[l].ncc * links[l].ncc;
    const double w = n2 * n2;
    const double target = links[l].theta_ij;

    const int mu = map[u];
    const int mv = map[v];
    if(mu >= 0 && mv >= 0)
    {
      A[mu * m + mu] += w;
      A[mv * m + mv] += w;
      A[mu * m + mv] -= w;
      A[mv * m + mu] -= w;
      b[mu] -= w * target;
      b[mv] += w * target;
    }
    else if(mv >= 0)
    {
      A[mv * m + mv] += w;
      b[mv] += w * target;
    }
    else if(mu >= 0)
    {
      A[mu * m + mu] += w;
      b[mu] -= w * target;
    }
  }

  const int ok = _solve_linear(m, A, b, sol);
  if(ok)
  {
    for(int i = 0; i < n; i++)
      theta_out[i] = (i == ref) ? 0.0 : sol[map[i]];
  }
  free(A);
  free(b);
  free(sol);
  return ok;
}

static int _solve_global_trans(const int n,
                               const _stitch_link_t *links,
                               const int num_links,
                               const int ref,
                               const double *theta,
                               double *tx_out,
                               double *ty_out)
{
  if(n <= 1)
  {
    tx_out[0] = ty_out[0] = 0.0;
    return 1;
  }

  int map[STITCH_MAX_TILES];
  int idx = 0;
  for(int i = 0; i < n; i++)
    map[i] = (i == ref) ? -1 : idx++;

  const int m = n - 1;
  double *Ax = (double *)calloc((size_t)m * m, sizeof(double));
  double *bx = (double *)calloc((size_t)m, sizeof(double));
  double *Ay = (double *)calloc((size_t)m * m, sizeof(double));
  double *by = (double *)calloc((size_t)m, sizeof(double));
  double *xx = (double *)calloc((size_t)m, sizeof(double));
  double *xy = (double *)calloc((size_t)m, sizeof(double));
  if(!Ax || !bx || !Ay || !by || !xx || !xy)
  {
    free(Ax);
    free(bx);
    free(Ay);
    free(by);
    free(xx);
    free(xy);
    return 0;
  }

  for(int l = 0; l < num_links; l++)
  {
    if(!links[l].active) continue;
    const int u = links[l].i;
    const int v = links[l].j;
    const double n2 = links[l].ncc * links[l].ncc;
    const double w = n2 * n2;

    const double ci = cos(theta[u]);
    const double si = sin(theta[u]);
    const double rx = ci * links[l].tx_ij - si * links[l].ty_ij;
    const double ry = si * links[l].tx_ij + ci * links[l].ty_ij;

    const int mu = map[u];
    const int mv = map[v];
    if(mu >= 0 && mv >= 0)
    {
      Ax[mu * m + mu] += w;
      Ax[mv * m + mv] += w;
      Ax[mu * m + mv] -= w;
      Ax[mv * m + mu] -= w;
      Ay[mu * m + mu] += w;
      Ay[mv * m + mv] += w;
      Ay[mu * m + mv] -= w;
      Ay[mv * m + mu] -= w;
      bx[mu] -= w * rx;
      bx[mv] += w * rx;
      by[mu] -= w * ry;
      by[mv] += w * ry;
    }
    else if(mv >= 0)
    {
      Ax[mv * m + mv] += w;
      Ay[mv * m + mv] += w;
      bx[mv] += w * rx;
      by[mv] += w * ry;
    }
    else if(mu >= 0)
    {
      Ax[mu * m + mu] += w;
      Ay[mu * m + mu] += w;
      bx[mu] -= w * rx;
      by[mu] -= w * ry;
    }
  }

  const int okx = _solve_linear(m, Ax, bx, xx);
  const int oky = _solve_linear(m, Ay, by, xy);
  if(okx && oky)
  {
    for(int i = 0; i < n; i++)
    {
      tx_out[i] = (i == ref) ? 0.0 : xx[map[i]];
      ty_out[i] = (i == ref) ? 0.0 : xy[map[i]];
    }
  }
  free(Ax);
  free(bx);
  free(Ay);
  free(by);
  free(xx);
  free(xy);
  return okx && oky;
}

/* --------------------------------------------------------------------------
 * Active-Masked Gain Compensation (Brown & Lowe 2007, dark-slide safe)
 * -------------------------------------------------------------------------- */
static void _compute_gains(const _proxy_tile_t *proxies,
                           const int n,
                           const int sf,
                           const _stitch_link_t *links,
                           const int num_links,
                           const int ref,
                           dt_stitch_xform_t *xf)
{
  const double sigmaN2 = 0.005 * 0.005;
  const double sigmaG2 = 0.2 * 0.2;

  for(int i = 0; i < n; i++)
    xf[i].gain[0] = xf[i].gain[1] = xf[i].gain[2] = 1.0;

  double sum_i[STITCH_MAX_LINKS][3];
  double sum_j[STITCH_MAX_LINKS][3];
  int cnts[STITCH_MAX_LINKS];

  for(int l = 0; l < num_links; l++)
  {
    cnts[l] = 0;
    for(int c = 0; c < 3; c++) sum_i[l][c] = sum_j[l][c] = 0.0;
    if(!links[l].active) continue;

    const int u = links[l].i;
    const int v = links[l].j;

    const double cu = cos(xf[u].theta), su = sin(xf[u].theta);
    const double cv = cos(xf[v].theta), sv = sin(xf[v].theta);
    const double inv_sf = 1.0 / (double)sf;

    const int fw_u = proxies[u].fw, fh_u = proxies[u].fh;
    const int fw_v = proxies[v].fw, fh_v = proxies[v].fh;
    const int step = (fw_u * fh_u > 2000000) ? 2 : 1;

    float lo_u = 0.04f * proxies[u].fp90;
    if(lo_u < 1e-4f) lo_u = 1e-4f;
    float lo_v = 0.04f * proxies[v].fp90;
    if(lo_v < 1e-4f) lo_v = 1e-4f;

    for(int yu = 0; yu < fh_u; yu += step)
    {
      const double y_full = ((double)yu + 0.5) * (double)sf;
      for(int xu = 0; xu < fw_u; xu += step)
      {
        if(!proxies[u].fmask[(size_t)yu * fw_u + xu]) continue;
        const double x_full = ((double)xu + 0.5) * (double)sf;
        const double xc = cu * x_full - su * y_full + xf[u].tx;
        const double yc = su * x_full + cu * y_full + xf[u].ty;

        const double dxv = xc - xf[v].tx;
        const double dyv = yc - xf[v].ty;
        const double x_v = cv * dxv + sv * dyv;
        const double y_v = -sv * dxv + cv * dyv;

        const int xfv = (int)floor(x_v * inv_sf);
        const int yfv = (int)floor(y_v * inv_sf);
        if(xfv < 0 || xfv >= fw_v || yfv < 0 || yfv >= fh_v) continue;
        if(!proxies[v].fmask[(size_t)yfv * fw_v + xfv]) continue;

        const float *pu = proxies[u].frgb + ((size_t)yu * fw_u + xu) * 3;
        const float *pv = proxies[v].frgb + ((size_t)yfv * fw_v + xfv) * 3;
        if(pu[0] <= lo_u || pu[0] >= 0.97f || pu[1] <= lo_u || pu[1] >= 0.97f
           || pu[2] <= lo_u || pu[2] >= 0.97f)
          continue;
        if(pv[0] <= lo_v || pv[0] >= 0.97f || pv[1] <= lo_v || pv[1] >= 0.97f
           || pv[2] <= lo_v || pv[2] >= 0.97f)
          continue;

        int bad_ratio = 0;
        for(int c = 0; c < 3; c++)
        {
          if(pu[c] > 2.2f * pv[c] || pv[c] > 2.2f * pu[c])
          {
            bad_ratio = 1;
            break;
          }
        }
        if(bad_ratio) continue;

        for(int c = 0; c < 3; c++)
        {
          sum_i[l][c] += (double)pu[c];
          sum_j[l][c] += (double)pv[c];
        }
        cnts[l]++;
      }
    }
  }

  for(int ch = 0; ch < 3; ch++)
  {
    double *A = (double *)calloc((size_t)n * n, sizeof(double));
    double *b = (double *)calloc((size_t)n, sizeof(double));
    double *g = (double *)calloc((size_t)n, sizeof(double));
    if(!A || !b || !g)
    {
      free(A);
      free(b);
      free(g);
      continue;
    }

    for(int i = 0; i < n; i++)
    {
      A[i * n + i] += 1.0 / sigmaG2;
      b[i] += 1.0 / sigmaG2;
    }

    for(int l = 0; l < num_links; l++)
    {
      if(!links[l].active || cnts[l] < 100) continue;
      const int u = links[l].i;
      const int v = links[l].j;
      const int min_act = proxies[u].fact < proxies[v].fact ? proxies[u].fact : proxies[v].fact;
      const double N = (double)cnts[l] / (double)(min_act > 0 ? min_act : 1);
      const double mi = sum_i[l][ch] / (double)cnts[l];
      const double mj = sum_j[l][ch] / (double)cnts[l];
      const double coeff = N / sigmaN2;

      A[u * n + u] += coeff * mi * mi;
      A[v * n + v] += coeff * mj * mj;
      A[u * n + v] -= coeff * mi * mj;
      A[v * n + u] -= coeff * mi * mj;
    }

    if(_solve_linear(n, A, b, g) && g[ref] > 1e-6)
    {
      const double inv_ref = 1.0 / g[ref];
      for(int i = 0; i < n; i++)
        xf[i].gain[ch] = _clampd(g[i] * inv_ref, 0.65, 1.55);
    }

    free(A);
    free(b);
    free(g);
  }
}

/* --------------------------------------------------------------------------
 * Public Registration API
 * -------------------------------------------------------------------------- */
int dt_stitch_register(const dt_stitch_tile_t *t,
                       int n,
                       const dt_stitch_opts_t *o,
                       dt_stitch_xform_t *xf_out,
                       int *ref_out,
                       int *failed_tile,
                       dt_stitch_cancel_cb cc,
                       dt_stitch_progress_cb pc,
                       void *user)
{
  if(!t || !xf_out || n < 2 || n > STITCH_MAX_TILES)
    return 2;

  dt_stitch_opts_t opts = { 0, 3.0f, 1 };
  if(o) opts = *o;
  if(opts.max_rotation_deg <= 0.0f) opts.max_rotation_deg = 3.0f;

  int max_dim = 1;
  for(int i = 0; i < n; i++)
  {
    if((!t[i].rgb && !t[i].read_rows) || t[i].width < 16 || t[i].height < 16) return 2;
    if(t[i].width > max_dim) max_dim = t[i].width;
    if(t[i].height > max_dim) max_dim = t[i].height;
  }

  int sc = (max_dim + 399) / 400;
  if(sc < 1) sc = 1;
  int sf = (max_dim + 3071) / 3072;
  if(sf < 1) sf = 1;

  _proxy_tile_t *proxies = (_proxy_tile_t *)calloc((size_t)n, sizeof(_proxy_tile_t));
  if(!proxies) return 3;

  for(int i = 0; i < n; i++)
  {
    if(cc && cc(user)) { _free_proxies(proxies, n); return 1; }
    if(!_detect_active_box(&t[i], &proxies[i].box))
    {
      _free_proxies(proxies, n);
      return 3;
    }
    if(!_build_feature_proxy(&t[i], &proxies[i].box, sc, 0, 1,
                             &proxies[i].cw, &proxies[i].ch,
                             &proxies[i].cfeat, &proxies[i].cmask, &proxies[i].cact,
                             NULL, NULL))
    {
      _free_proxies(proxies, n);
      return 3;
    }
    if(!_build_feature_proxy(&t[i], &proxies[i].box, sf, 1, 0,
                             &proxies[i].fw, &proxies[i].fh,
                             &proxies[i].ffeat, &proxies[i].fmask, &proxies[i].fact,
                             &proxies[i].frgb, &proxies[i].fp90))
    {
      _free_proxies(proxies, n);
      return 3;
    }
  }

  if(pc) pc(user, 0.1);

  _stitch_link_t links[STITCH_MAX_LINKS];
  int num_links = 0;
  const int total_pairs = (n * (n - 1)) / 2;
  int pair_idx = 0;

  for(int i = 0; i < n; i++)
  {
    for(int j = i + 1; j < n; j++)
    {
      if(cc && cc(user)) { _free_proxies(proxies, n); return 1; }
      pair_idx++;
      if(pc) pc(user, 0.1 + 0.7 * ((double)pair_idx / (double)total_pairs));

      const int wi = proxies[i].cw, hi = proxies[i].ch;
      const int wj = proxies[j].cw, hj = proxies[j].ch;
      const int P = _next_pow2(wi + wj, 2048);
      const int Q = _next_pow2(hi + hj, 2048);
      const size_t pq = (size_t)P * Q;

      float *Fi = (float *)malloc(pq * 2 * sizeof(float));
      float *Fi2 = (float *)malloc(pq * 2 * sizeof(float));
      float *Mi = (float *)malloc(pq * 2 * sizeof(float));
      if(!Fi || !Fi2 || !Mi)
      {
        free(Fi);
        free(Fi2);
        free(Mi);
        _free_proxies(proxies, n);
        return 3;
      }

      _pack_real(proxies[i].cfeat, wi, hi, P, Q, Fi);
      _pack_sq(proxies[i].cfeat, wi, hi, P, Q, Fi2);
      _pack_mask(proxies[i].cmask, wi, hi, P, Q, Mi);
      if(!_fft2d(Fi, P, Q, 0) || !_fft2d(Fi2, P, Q, 0) || !_fft2d(Mi, P, Q, 0))
      {
        free(Fi);
        free(Fi2);
        free(Mi);
        _free_proxies(proxies, n);
        return 3;
      }

      _match_res_t best_res;
      if(!_padfield_masked_ncc(Fi, Fi2, Mi, wi, hi, proxies[i].cact,
                               proxies[j].cfeat, proxies[j].cmask, wj, hj, proxies[j].cact,
                               P, Q, &best_res))
      {
        free(Fi);
        free(Fi2);
        free(Mi);
        _free_proxies(proxies, n);
        return 3;
      }
      double best_theta_deg = 0.0;

      if(opts.allow_rotation)
      {
        const double max_deg = (double)opts.max_rotation_deg;
        double coarse_degs[64];
        int n_degs = 0;
        for(double deg = -max_deg; deg <= max_deg + 1e-6 && n_degs < 64; deg += 0.5)
        {
          if(fabs(deg) < 1e-6) continue;
          coarse_degs[n_degs++] = deg;
        }

        _match_res_t cand_res[64];
        int cand_ok[64];
        memset(cand_ok, 0, sizeof(cand_ok));
        volatile int cancelled_p = 0;
        volatile int oom_p = 0;

#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(dynamic, 1)
#endif
        for(int d_idx = 0; d_idx < n_degs; d_idx++)
        {
          if(cancelled_p || oom_p) continue;
          if(cc && cc(user)) { cancelled_p = 1; continue; }
          const size_t jsz = (size_t)wj * hj;
          float *rfeat = (float *)malloc(jsz * sizeof(float));
          unsigned char *rmask = (unsigned char *)malloc(jsz);
          if(!rfeat || !rmask)
          {
            free(rfeat);
            free(rmask);
            oom_p = 1;
            continue;
          }
          _rotate_feat_mask(proxies[j].cfeat, proxies[j].cmask, wj, hj,
                            coarse_degs[d_idx] * M_PI / 180.0, rfeat, rmask);
          int ract = 0;
          for(size_t k = 0; k < jsz; k++) ract += rmask[k];
          if(_padfield_masked_ncc(Fi, Fi2, Mi, wi, hi, proxies[i].cact,
                                  rfeat, rmask, wj, hj, ract,
                                  P, Q, &cand_res[d_idx]))
            cand_ok[d_idx] = 1;
          else
            oom_p = 1;
          free(rfeat);
          free(rmask);
        }

        if(cancelled_p || oom_p)
        {
          free(Fi);
          free(Fi2);
          free(Mi);
          _free_proxies(proxies, n);
          return cancelled_p ? 1 : 3;
        }

        for(int d_idx = 0; d_idx < n_degs; d_idx++)
        {
          if(cand_ok[d_idx] && cand_res[d_idx].score > best_res.score)
          {
            best_res = cand_res[d_idx];
            best_theta_deg = coarse_degs[d_idx];
          }
        }

        /* Refine angle around best_theta_deg with 0.1 deg steps */
        const double center_deg = best_theta_deg;
        double ref_degs[16];
        int n_ref = 0;
        for(double deg = center_deg - 0.4; deg <= center_deg + 0.41 && n_ref < 16; deg += 0.1)
        {
          if(fabs(deg - center_deg) < 1e-6 || fabs(deg) > max_deg + 1e-6) continue;
          ref_degs[n_ref++] = deg;
        }

        _match_res_t ref_res[16];
        int ref_ok[16];
        memset(ref_ok, 0, sizeof(ref_ok));

#ifdef _OPENMP
#pragma omp parallel for num_threads(4) schedule(dynamic, 1)
#endif
        for(int d_idx = 0; d_idx < n_ref; d_idx++)
        {
          if(cancelled_p || oom_p) continue;
          if(cc && cc(user)) { cancelled_p = 1; continue; }
          const size_t jsz = (size_t)wj * hj;
          float *rfeat = (float *)malloc(jsz * sizeof(float));
          unsigned char *rmask = (unsigned char *)malloc(jsz);
          if(!rfeat || !rmask)
          {
            free(rfeat);
            free(rmask);
            oom_p = 1;
            continue;
          }
          _rotate_feat_mask(proxies[j].cfeat, proxies[j].cmask, wj, hj,
                            ref_degs[d_idx] * M_PI / 180.0, rfeat, rmask);
          int ract = 0;
          for(size_t k = 0; k < jsz; k++) ract += rmask[k];
          if(_padfield_masked_ncc(Fi, Fi2, Mi, wi, hi, proxies[i].cact,
                                  rfeat, rmask, wj, hj, ract,
                                  P, Q, &ref_res[d_idx]))
            ref_ok[d_idx] = 1;
          else
            oom_p = 1;
          free(rfeat);
          free(rmask);
        }

        if(cancelled_p || oom_p)
        {
          free(Fi);
          free(Fi2);
          free(Mi);
          _free_proxies(proxies, n);
          return cancelled_p ? 1 : 3;
        }

        for(int d_idx = 0; d_idx < n_ref; d_idx++)
        {
          if(ref_ok[d_idx] && ref_res[d_idx].score > best_res.score)
          {
            best_res = ref_res[d_idx];
            best_theta_deg = ref_degs[d_idx];
          }
        }
      }

      free(Fi);
      free(Fi2);
      free(Mi);

      if(best_res.ncc < 0.25 || best_res.score < 0.20
         || (best_res.psr < 3.5 && best_res.ncc < 0.55))
        continue;

      /* Fine-level masked sub-pixel refinement */
      const double ratio = (double)sc / (double)sf;
      const int fdx_guess = (int)llround((double)best_res.dx * ratio);
      const int fdy_guess = (int)llround((double)best_res.dy * ratio);
      const int frad = (int)ceil(ratio) + 3;

      double fine_dx = (double)fdx_guess;
      double fine_dy = (double)fdy_guess;
      double fine_ncc = best_res.ncc;
      double fine_theta_deg = best_theta_deg;
      int fine_ov_px = 0;

      if(!opts.allow_rotation)
      {
        fine_ncc = _fine_search_shift(proxies[i].ffeat, proxies[i].fmask, proxies[i].fw, proxies[i].fh,
                                      proxies[j].ffeat, proxies[j].fmask, proxies[j].fw, proxies[j].fh,
                                      fdx_guess, fdy_guess, frad, &fine_dx, &fine_dy, &fine_ov_px);
      }
      else
      {
        const size_t fjsz = (size_t)proxies[j].fw * proxies[j].fh;
        float *frot = (float *)malloc(fjsz * sizeof(float));
        unsigned char *fval = (unsigned char *)malloc(fjsz);
        if(!frot || !fval)
        {
          free(frot);
          free(fval);
          _free_proxies(proxies, n);
          return 3;
        }

        const double base_deg = best_theta_deg;
        static const double offs[15] = {
          -0.35, -0.30, -0.25, -0.20, -0.15, -0.10, -0.05, 0.0,
           0.05,  0.10,  0.15,  0.20,  0.25,  0.30,  0.35
        };
        double scores[15];
        double dxs[15], dys[15];
        int ovs[15];
        for(int k = 0; k < 15; k++)
        {
          scores[k] = -1.0;
          dxs[k] = (double)fdx_guess;
          dys[k] = (double)fdy_guess;
          ovs[k] = 0;
        }

        /* Evaluate center offset k = 7 (0.0 deg) first to lock shift */
        _rotate_feat_mask(proxies[j].ffeat, proxies[j].fmask, proxies[j].fw, proxies[j].fh,
                          base_deg * M_PI / 180.0, frot, fval);
        scores[7] = _fine_search_shift(proxies[i].ffeat, proxies[i].fmask, proxies[i].fw, proxies[i].fh,
                                       frot, fval, proxies[j].fw, proxies[j].fh,
                                       fdx_guess, fdy_guess, frad, &dxs[7], &dys[7], &ovs[7]);
        int best_k = 7;
        fine_ncc = scores[7];
        fine_dx = dxs[7];
        fine_dy = dys[7];
        fine_ov_px = ovs[7];
        fine_theta_deg = base_deg;

        const int gx_lock = (int)llround(dxs[7]);
        const int gy_lock = (int)llround(dys[7]);
        for(int k = 0; k < 15; k++)
        {
          if(k == 7) continue;
          const double deg = base_deg + offs[k];
          _rotate_feat_mask(proxies[j].ffeat, proxies[j].fmask, proxies[j].fw, proxies[j].fh,
                            deg * M_PI / 180.0, frot, fval);
          scores[k] = _fine_search_shift(proxies[i].ffeat, proxies[i].fmask, proxies[i].fw, proxies[i].fh,
                                         frot, fval, proxies[j].fw, proxies[j].fh,
                                         gx_lock, gy_lock, 4, &dxs[k], &dys[k], &ovs[k]);
          if(scores[k] > fine_ncc)
          {
            fine_ncc = scores[k];
            best_k = k;
            fine_dx = dxs[k];
            fine_dy = dys[k];
            fine_ov_px = ovs[k];
            fine_theta_deg = deg;
          }
        }

        if(best_k > 0 && best_k < 14)
        {
          const double sub_th = _parabolic_peak(scores[best_k - 1], scores[best_k], scores[best_k + 1]);
          const double cand_deg = base_deg + offs[best_k] + sub_th * 0.05;
          double cand_dx = fine_dx, cand_dy = fine_dy;
          int cand_ov = 0;
          _rotate_feat_mask(proxies[j].ffeat, proxies[j].fmask, proxies[j].fw, proxies[j].fh,
                            cand_deg * M_PI / 180.0, frot, fval);
          const double cand_ncc = _fine_search_shift(proxies[i].ffeat, proxies[i].fmask, proxies[i].fw, proxies[i].fh,
                                                     frot, fval, proxies[j].fw, proxies[j].fh,
                                                     (int)llround(fine_dx), (int)llround(fine_dy),
                                                     2, &cand_dx, &cand_dy, &cand_ov);
          if(cand_ncc > fine_ncc)
          {
            fine_ncc = cand_ncc;
            fine_theta_deg = cand_deg;
            fine_dx = cand_dx;
            fine_dy = cand_dy;
            fine_ov_px = cand_ov;
          }
        }

        free(frot);
        free(fval);
      }

      const int min_fact = proxies[i].fact < proxies[j].fact ? proxies[i].fact : proxies[j].fact;
      const int min_fine_ov = (int)(0.05 * (double)min_fact) > 400
        ? (int)(0.05 * (double)min_fact) : 400;
      if(fine_ov_px < min_fine_ov) continue;

      if((fine_ncc >= 0.45 && best_res.psr >= 4.5) || fine_ncc >= 0.65)
      {
        const double th = fine_theta_deg * M_PI / 180.0;
        const double cth = cos(th), sth = sin(th);
        const double cxj = 0.5 * (double)(t[j].width - 1);
        const double cyj = 0.5 * (double)(t[j].height - 1);
        const double dfx = fine_dx * (double)sf;
        const double dfy = fine_dy * (double)sf;

        const double ov_frac = (double)fine_ov_px / (double)(min_fact > 0 ? min_fact : 1);
        const double lscore = fine_ncc * sqrt(ov_frac / (ov_frac + 0.05));
        const double psr_w = best_res.psr >= 6.0 ? 1.0 : (best_res.psr > 0.0 ? best_res.psr / 6.0 : 0.0);

        links[num_links].i = i;
        links[num_links].j = j;
        links[num_links].theta_ij = th;
        links[num_links].tx_ij = cxj - (cth * cxj - sth * cyj) + dfx;
        links[num_links].ty_ij = cyj - (sth * cxj + cth * cyj) + dfy;
        links[num_links].ncc = fine_ncc > 1.0 ? 1.0 : fine_ncc;
        links[num_links].score = lscore;
        links[num_links].psr = best_res.psr;
        links[num_links].quality = lscore * psr_w;
        links[num_links].in_mst = 0;
        links[num_links].active = 0;
        num_links++;
      }
    }
  }

  /* Sort candidate links by descending quality and build MST via Kruskal */
  if(num_links > 1)
    qsort(links, (size_t)num_links, sizeof(_stitch_link_t), _cmp_link_desc);

  int parent[STITCH_MAX_TILES];
  for(int i = 0; i < n; i++) parent[i] = i;

  int mst_edges = 0;
  for(int l = 0; l < num_links; l++)
  {
    const int ru = _uf_find(parent, links[l].i);
    const int rv = _uf_find(parent, links[l].j);
    if(ru != rv)
    {
      parent[rv] = ru;
      links[l].in_mst = 1;
      links[l].active = 1;
      mst_edges++;
    }
  }

  if(mst_edges < n - 1)
  {
    /* Find largest connected component to report an unreachable tile */
    int comp_sz[STITCH_MAX_TILES] = { 0 };
    int best_root = _uf_find(parent, 0);
    for(int i = 0; i < n; i++)
    {
      const int r = _uf_find(parent, i);
      comp_sz[r]++;
      if(comp_sz[r] > comp_sz[best_root]) best_root = r;
    }
    int unreach = 0;
    for(int i = 0; i < n; i++)
    {
      if(_uf_find(parent, i) != best_root)
      {
        unreach = i;
        break;
      }
    }
    if(failed_tile) *failed_tile = unreach;
    _free_proxies(proxies, n);
    return 2;
  }

  /* Pick reference tile with largest sum of MST incident link qualities */
  double mst_q[STITCH_MAX_TILES] = { 0.0 };
  for(int l = 0; l < num_links; l++)
  {
    if(!links[l].in_mst) continue;
    mst_q[links[l].i] += links[l].quality;
    mst_q[links[l].j] += links[l].quality;
  }
  int ref = 0;
  for(int i = 1; i < n; i++)
    if(mst_q[i] > mst_q[ref]) ref = i;

  /* Propagate initial poses along MST from ref via BFS */
  double th_mst[STITCH_MAX_TILES] = { 0.0 };
  double tx_mst[STITCH_MAX_TILES] = { 0.0 };
  double ty_mst[STITCH_MAX_TILES] = { 0.0 };
  int vis[STITCH_MAX_TILES] = { 0 };
  int queue[STITCH_MAX_TILES];
  int qh = 0, qt = 0;
  vis[ref] = 1;
  queue[qt++] = ref;

  while(qh < qt)
  {
    const int cur = queue[qh++];
    for(int l = 0; l < num_links; l++)
    {
      if(!links[l].in_mst) continue;
      const int u = links[l].i;
      const int v = links[l].j;
      if(u == cur && !vis[v])
      {
        const double cu = cos(th_mst[u]);
        const double su = sin(th_mst[u]);
        th_mst[v] = th_mst[u] + links[l].theta_ij;
        tx_mst[v] = tx_mst[u] + (cu * links[l].tx_ij - su * links[l].ty_ij);
        ty_mst[v] = ty_mst[u] + (su * links[l].tx_ij + cu * links[l].ty_ij);
        vis[v] = 1;
        queue[qt++] = v;
      }
      else if(v == cur && !vis[u])
      {
        th_mst[u] = th_mst[v] - links[l].theta_ij;
        const double cu = cos(th_mst[u]);
        const double su = sin(th_mst[u]);
        tx_mst[u] = tx_mst[v] - (cu * links[l].tx_ij - su * links[l].ty_ij);
        ty_mst[u] = ty_mst[v] - (su * links[l].tx_ij + cu * links[l].ty_ij);
        vis[u] = 1;
        queue[qt++] = u;
      }
    }
  }

  /* Activate only non-MST cycle edges consistent with MST poses */
  const double dth_max = 0.5 * M_PI / 180.0;
  const double dpos_max = (8.0 > 0.01 * (double)max_dim) ? 8.0 : (0.01 * (double)max_dim);
  for(int l = 0; l < num_links; l++)
  {
    if(links[l].in_mst) continue;
    const int u = links[l].i;
    const int v = links[l].j;
    const double dth = fabs((th_mst[v] - th_mst[u]) - links[l].theta_ij);
    const double cu = cos(th_mst[u]);
    const double su = sin(th_mst[u]);
    const double rx = cu * links[l].tx_ij - su * links[l].ty_ij;
    const double ry = su * links[l].tx_ij + cu * links[l].ty_ij;
    const double dpos = hypot((tx_mst[v] - tx_mst[u]) - rx, (ty_mst[v] - ty_mst[u]) - ry);
    if(dth <= dth_max && dpos <= dpos_max)
      links[l].active = 1;
  }

  double theta[STITCH_MAX_TILES] = { 0.0 };
  double tx[STITCH_MAX_TILES] = { 0.0 };
  double ty[STITCH_MAX_TILES] = { 0.0 };
  const double err_thresh = (2.0 > 0.002 * (double)max_dim) ? 2.0 : (0.002 * (double)max_dim);

  for(;;)
  {
    if(!_solve_global_theta(n, links, num_links, ref, theta)
       || !_solve_global_trans(n, links, num_links, ref, theta, tx, ty))
    {
      if(failed_tile) *failed_tile = 0;
      _free_proxies(proxies, n);
      return 2;
    }

    int worst_l = -1;
    double worst_e = 0.0;
    for(int l = 0; l < num_links; l++)
    {
      if(!links[l].active || links[l].in_mst) continue;
      const int u = links[l].i;
      const int v = links[l].j;
      const double ci = cos(theta[u]), si = sin(theta[u]);
      const double rx = ci * links[l].tx_ij - si * links[l].ty_ij;
      const double ry = si * links[l].tx_ij + ci * links[l].ty_ij;
      const double ex = (tx[v] - tx[u]) - rx;
      const double ey = (ty[v] - ty[u]) - ry;
      const double e = hypot(ex, ey);
      if(e > err_thresh && e > worst_e)
      {
        links[l].active = 0;
        const int conn = _is_connected(n, links, num_links, ref, NULL);
        links[l].active = 1;
        if(conn)
        {
          worst_e = e;
          worst_l = l;
        }
      }
    }

    if(worst_l >= 0)
      links[worst_l].active = 0;
    else
      break;
  }

  for(int i = 0; i < n; i++)
  {
    xf_out[i].theta = theta[i];
    xf_out[i].tx = tx[i];
    xf_out[i].ty = ty[i];
    xf_out[i].gain[0] = xf_out[i].gain[1] = xf_out[i].gain[2] = 1.0;
  }

  if(opts.gain_comp)
    _compute_gains(proxies, n, sf, links, num_links, ref, xf_out);

  if(ref_out) *ref_out = ref;
  if(pc) pc(user, 1.0);
  _free_proxies(proxies, n);
  return 0;
}

/* --------------------------------------------------------------------------
 * Canvas bounds & Active-Masked Composition with DP Seam + Catmull-Rom
 * -------------------------------------------------------------------------- */
static void _compute_canvas_bounds(const dt_stitch_tile_t *t,
                                   const int n,
                                   const dt_stitch_xform_t *xf,
                                   double *out_min_x,
                                   double *out_min_y,
                                   int *out_w,
                                   int *out_h)
{
  double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
  for(int i = 0; i < n; i++)
  {
    const double cs = cos(xf[i].theta), sn = sin(xf[i].theta);
    const double xs[2] = { 0.0, (double)(t[i].width - 1) };
    const double ys[2] = { 0.0, (double)(t[i].height - 1) };
    for(int a = 0; a < 2; a++)
    {
      for(int b = 0; b < 2; b++)
      {
        const double px = cs * xs[a] - sn * ys[b] + xf[i].tx;
        const double py = sn * xs[a] + cs * ys[b] + xf[i].ty;
        if(px < minx) minx = px;
        if(px > maxx) maxx = px;
        if(py < miny) miny = py;
        if(py > maxy) maxy = py;
      }
    }
  }

  *out_min_x = minx;
  *out_min_y = miny;
  *out_w = (int)ceil(maxx - minx) + 1;
  *out_h = (int)ceil(maxy - miny) + 1;
}

void dt_stitch_canvas_size(const dt_stitch_tile_t *t,
                           int n,
                           const dt_stitch_xform_t *xf,
                           int *w,
                           int *h)
{
  double minx = 0.0, miny = 0.0;
  _compute_canvas_bounds(t, n, xf, &minx, &miny, w, h);
}

typedef struct _stitch_seam_t
{
  int i, j;
  int horiz;        /* 1: seam cuts along x (pos = y(x)); 0: cuts along y (pos = x(y)) */
  int low_tile;     /* tile owning coordinate < seam(axis) */
  int high_tile;
  double axis0;     /* full-res canvas start along long axis */
  double axis1;     /* full-res canvas end along long axis */
  double feather;   /* full-res feather half-width */
  int len;
  double step_scale;
  float *pos;       /* full-res canvas cross-axis coordinate of seam */
} _stitch_seam_t;

static void _free_seams(_stitch_seam_t *seams, const int count)
{
  if(!seams) return;
  for(int k = 0; k < count; k++) free(seams[k].pos);
  free(seams);
}

static inline double _smoothstep(const double u_in)
{
  const double u = _clampd(u_in, 0.0, 1.0);
  return u * u * (3.0 - 2.0 * u);
}

static void _catmull_rom_sample(const float *rgb,
                                const int w,
                                const int h,
                                const double sx,
                                const double sy,
                                float out[3])
{
  const double x = _clampd(sx, 0.0, (double)(w - 1));
  const double y = _clampd(sy, 0.0, (double)(h - 1));
  const int ix = (int)floor(x);
  const int iy = (int)floor(y);
  const double fx = x - (double)ix;
  const double fy = y - (double)iy;

  double wx[4], wy[4];
  const double fx2 = fx * fx, fx3 = fx2 * fx;
  wx[0] = -0.5 * fx + fx2 - 0.5 * fx3;
  wx[1] = 1.0 - 2.5 * fx2 + 1.5 * fx3;
  wx[2] = 0.5 * fx + 2.0 * fx2 - 1.5 * fx3;
  wx[3] = -0.5 * fx2 + 0.5 * fx3;

  const double fy2 = fy * fy, fy3 = fy2 * fy;
  wy[0] = -0.5 * fy + fy2 - 0.5 * fy3;
  wy[1] = 1.0 - 2.5 * fy2 + 1.5 * fy3;
  wy[2] = 0.5 * fy + 2.0 * fy2 - 1.5 * fy3;
  wy[3] = -0.5 * fy2 + 0.5 * fy3;

  double acc[3] = { 0.0, 0.0, 0.0 };
  for(int ky = -1; ky <= 2; ky++)
  {
    const int yy = _clampi(iy + ky, 0, h - 1);
    const double wyv = wy[ky + 1];
    for(int kx = -1; kx <= 2; kx++)
    {
      const int xx = _clampi(ix + kx, 0, w - 1);
      const double wv = wx[kx + 1] * wyv;
      const float *p = rgb + ((size_t)yy * w + xx) * 3;
      acc[0] += wv * (double)p[0];
      acc[1] += wv * (double)p[1];
      acc[2] += wv * (double)p[2];
    }
  }
  out[0] = (float)acc[0];
  out[1] = (float)acc[1];
  out[2] = (float)acc[2];
}

static void _pyr_down_3ch(const float *src,
                          const int sw,
                          const int sh,
                          float *dst,
                          const int dw,
                          const int dh,
                          float *tmp)
{
  /* tmp size: dw * sh * 3 */
  for(int y = 0; y < sh; y++)
  {
    const float *srow = src + (size_t)y * sw * 3;
    float *trow = tmp + (size_t)y * dw * 3;
    for(int dx = 0; dx < dw; dx++)
    {
      const int cx = dx * 2;
      const int x_m2 = _clampi(cx - 2, 0, sw - 1);
      const int x_m1 = _clampi(cx - 1, 0, sw - 1);
      const int x_0  = _clampi(cx,     0, sw - 1);
      const int x_p1 = _clampi(cx + 1, 0, sw - 1);
      const int x_p2 = _clampi(cx + 2, 0, sw - 1);
      for(int c = 0; c < 3; c++)
      {
        trow[3 * dx + c] =
          (srow[3 * x_m2 + c]
           + 4.0f * srow[3 * x_m1 + c]
           + 6.0f * srow[3 * x_0 + c]
           + 4.0f * srow[3 * x_p1 + c]
           + srow[3 * x_p2 + c]) * (1.0f / 16.0f);
      }
    }
  }

  for(int dy = 0; dy < dh; dy++)
  {
    const int cy = dy * 2;
    const float *r_m2 = tmp + (size_t)_clampi(cy - 2, 0, sh - 1) * dw * 3;
    const float *r_m1 = tmp + (size_t)_clampi(cy - 1, 0, sh - 1) * dw * 3;
    const float *r_0  = tmp + (size_t)_clampi(cy,     0, sh - 1) * dw * 3;
    const float *r_p1 = tmp + (size_t)_clampi(cy + 1, 0, sh - 1) * dw * 3;
    const float *r_p2 = tmp + (size_t)_clampi(cy + 2, 0, sh - 1) * dw * 3;
    float *drow = dst + (size_t)dy * dw * 3;
    const int row_len = dw * 3;
    for(int k = 0; k < row_len; k++)
    {
      drow[k] = (r_m2[k] + 4.0f * r_m1[k] + 6.0f * r_0[k] + 4.0f * r_p1[k] + r_p2[k])
                * (1.0f / 16.0f);
    }
  }
}

static void _pyr_down_1ch(const float *src,
                          const int sw,
                          const int sh,
                          float *dst,
                          const int dw,
                          const int dh,
                          float *tmp)
{
  for(int y = 0; y < sh; y++)
  {
    const float *srow = src + (size_t)y * sw;
    float *trow = tmp + (size_t)y * dw;
    for(int dx = 0; dx < dw; dx++)
    {
      const int cx = dx * 2;
      const int x_m2 = _clampi(cx - 2, 0, sw - 1);
      const int x_m1 = _clampi(cx - 1, 0, sw - 1);
      const int x_0  = _clampi(cx,     0, sw - 1);
      const int x_p1 = _clampi(cx + 1, 0, sw - 1);
      const int x_p2 = _clampi(cx + 2, 0, sw - 1);
      trow[dx] = (srow[x_m2] + 4.0f * srow[x_m1] + 6.0f * srow[x_0]
                  + 4.0f * srow[x_p1] + srow[x_p2]) * (1.0f / 16.0f);
    }
  }

  for(int dy = 0; dy < dh; dy++)
  {
    const int cy = dy * 2;
    const float *r_m2 = tmp + (size_t)_clampi(cy - 2, 0, sh - 1) * dw;
    const float *r_m1 = tmp + (size_t)_clampi(cy - 1, 0, sh - 1) * dw;
    const float *r_0  = tmp + (size_t)_clampi(cy,     0, sh - 1) * dw;
    const float *r_p1 = tmp + (size_t)_clampi(cy + 1, 0, sh - 1) * dw;
    const float *r_p2 = tmp + (size_t)_clampi(cy + 2, 0, sh - 1) * dw;
    float *drow = dst + (size_t)dy * dw;
    for(int x = 0; x < dw; x++)
    {
      drow[x] = (r_m2[x] + 4.0f * r_m1[x] + 6.0f * r_0[x] + 4.0f * r_p1[x] + r_p2[x])
                * (1.0f / 16.0f);
    }
  }
}

static void _pyr_up_3ch(const float *src,
                        const int sw,
                        const int sh,
                        float *dst,
                        const int dw,
                        const int dh,
                        float *tmp)
{
  /* tmp size: dw * sh * 3; exact Burt-Adelson expand preserves DC */
  for(int y = 0; y < sh; y++)
  {
    const float *srow = src + (size_t)y * sw * 3;
    float *trow = tmp + (size_t)y * dw * 3;
    for(int dx = 0; dx < dw; dx++)
    {
      const int sx = dx >> 1;
      if((dx & 1) == 0)
      {
        const int xm = _clampi(sx - 1, 0, sw - 1);
        const int x0 = _clampi(sx,     0, sw - 1);
        const int xp = _clampi(sx + 1, 0, sw - 1);
        for(int c = 0; c < 3; c++)
          trow[3 * dx + c] = (srow[3 * xm + c] + 6.0f * srow[3 * x0 + c] + srow[3 * xp + c]) * 0.125f;
      }
      else
      {
        const int x0 = _clampi(sx,     0, sw - 1);
        const int xp = _clampi(sx + 1, 0, sw - 1);
        for(int c = 0; c < 3; c++)
          trow[3 * dx + c] = (srow[3 * x0 + c] + srow[3 * xp + c]) * 0.5f;
      }
    }
  }

  const int row_len = dw * 3;
  for(int dy = 0; dy < dh; dy++)
  {
    const int sy = dy >> 1;
    float *drow = dst + (size_t)dy * dw * 3;
    if((dy & 1) == 0)
    {
      const float *rm = tmp + (size_t)_clampi(sy - 1, 0, sh - 1) * dw * 3;
      const float *r0 = tmp + (size_t)_clampi(sy,     0, sh - 1) * dw * 3;
      const float *rp = tmp + (size_t)_clampi(sy + 1, 0, sh - 1) * dw * 3;
      for(int k = 0; k < row_len; k++)
        drow[k] = (rm[k] + 6.0f * r0[k] + rp[k]) * 0.125f;
    }
    else
    {
      const float *r0 = tmp + (size_t)_clampi(sy,     0, sh - 1) * dw * 3;
      const float *rp = tmp + (size_t)_clampi(sy + 1, 0, sh - 1) * dw * 3;
      for(int k = 0; k < row_len; k++)
        drow[k] = (r0[k] + rp[k]) * 0.5f;
    }
  }
}

static void _bilinear_sample_clamped(const float *rgb,
                                     const int w,
                                     const int h,
                                     const double sx,
                                     const double sy,
                                     float out[3])
{
  const double cx = _clampd(sx, 0.0, (double)(w - 1));
  const double cy = _clampd(sy, 0.0, (double)(h - 1));
  const int x0 = (int)floor(cx);
  const int y0 = (int)floor(cy);
  const int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
  const int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
  const float fx = (float)(cx - (double)x0);
  const float fy = (float)(cy - (double)y0);
  const float *p00 = rgb + ((size_t)y0 * w + x0) * 3;
  const float *p10 = rgb + ((size_t)y0 * w + x1) * 3;
  const float *p01 = rgb + ((size_t)y1 * w + x0) * 3;
  const float *p11 = rgb + ((size_t)y1 * w + x1) * 3;
  for(int c = 0; c < 3; c++)
  {
    const float v0 = p00[c] + fx * (p10[c] - p00[c]);
    const float v1 = p01[c] + fx * (p11[c] - p01[c]);
    out[c] = v0 + fy * (v1 - v0);
  }
}

static void _eval_pixel_active_weights(const double x_c,
                                       const double y_c,
                                       const dt_stitch_tile_t *t,
                                       const int n,
                                       const _active_box_t *boxes,
                                       const double *cos_t,
                                       const double *sin_t,
                                       const double *shift_tx,
                                       const double *shift_ty,
                                       const double *ramp_px,
                                       const _stitch_seam_t *seams,
                                       const int num_seams,
                                       double *tx_pt,
                                       double *ty_pt,
                                       int *cov_full,
                                       int *cov_act,
                                       double *w_out,
                                       int *out_any_full,
                                       int *out_any_act,
                                       int normalize_act)
{
  int any_full = 0;
  int any_act = 0;

  for(int i = 0; i < n; i++)
  {
    const double dx = x_c - shift_tx[i];
    const double dy = y_c - shift_ty[i];
    const double sx = cos_t[i] * dx + sin_t[i] * dy;
    const double sy = -sin_t[i] * dx + cos_t[i] * dy;
    tx_pt[i] = sx;
    ty_pt[i] = sy;
    w_out[i] = 0.0;

    if(sx >= 1.0 && sx <= (double)(t[i].width - 2)
       && sy >= 1.0 && sy <= (double)(t[i].height - 2))
    {
      cov_full[i] = 1;
      any_full = 1;
      if(sx >= (double)boxes[i].x0 && sx <= (double)(boxes[i].x1 - 1)
         && sy >= (double)boxes[i].y0 && sy <= (double)(boxes[i].y1 - 1))
      {
        cov_act[i] = 1;
        any_act = 1;
      }
      else
      {
        cov_act[i] = 0;
      }
    }
    else
    {
      cov_full[i] = 0;
      cov_act[i] = 0;
    }
  }

  *out_any_full = any_full;
  *out_any_act = any_act;
  if(!any_act) return;

  double wsum = 0.0;
  for(int i = 0; i < n; i++)
  {
    if(!cov_act[i]) continue;
    double wi = 1.0;

    for(int s = 0; s < num_seams; s++)
    {
      const _stitch_seam_t *sm = &seams[s];
      if(sm->i != i && sm->j != i) continue;
      const int other = (sm->i == i) ? sm->j : sm->i;
      if(!cov_act[other]) continue;
      const double axis_v = sm->horiz ? x_c : y_c;
      if(axis_v < sm->axis0 || axis_v > sm->axis1) continue;
      const double cross_v = sm->horiz ? y_c : x_c;
      const int l_idx = _clampi((int)((axis_v - sm->axis0) * sm->step_scale), 0, sm->len - 1);
      const double seam_c = (double)sm->pos[l_idx];
      const double signed_d = (i == sm->low_tile) ? (seam_c - cross_v) : (cross_v - seam_c);
      wi *= _smoothstep(signed_d / sm->feather + 0.5);
    }

    const double rp = ramp_px[i];
    if(boxes[i].trimmed_l) wi *= _smoothstep((tx_pt[i] - (double)boxes[i].x0) / rp);
    if(boxes[i].trimmed_r) wi *= _smoothstep(((double)(boxes[i].x1 - 1) - tx_pt[i]) / rp);
    if(boxes[i].trimmed_t) wi *= _smoothstep((ty_pt[i] - (double)boxes[i].y0) / rp);
    if(boxes[i].trimmed_b) wi *= _smoothstep(((double)(boxes[i].y1 - 1) - ty_pt[i]) / rp);

    w_out[i] = wi;
    wsum += wi;
  }

  if(wsum < 1e-6)
  {
    wsum = 0.0;
    for(int i = 0; i < n; i++)
    {
      if(!cov_act[i]) continue;
      const double dx0 = tx_pt[i] - (double)boxes[i].x0;
      const double dx1 = (double)(boxes[i].x1 - 1) - tx_pt[i];
      const double dy0 = ty_pt[i] - (double)boxes[i].y0;
      const double dy1 = (double)(boxes[i].y1 - 1) - ty_pt[i];
      double md = dx0 < dx1 ? dx0 : dx1;
      if(dy0 < md) md = dy0;
      if(dy1 < md) md = dy1;
      w_out[i] = md > 1e-3 ? md : 1e-3;
      wsum += w_out[i];
    }
  }

  if(normalize_act && wsum > 0.0)
  {
    const double inv_w = 1.0 / wsum;
    for(int i = 0; i < n; i++) w_out[i] *= inv_w;
  }
}

static inline void _map_tile_sample(const float samp[3],
                                    const double gain[3],
                                    const int has_b,
                                    const double b_floor[3],
                                    const double r_floor[3],
                                    double out[3])
{
  for(int c = 0; c < 3; c++)
  {
    double v = has_b
      ? (r_floor[c] + gain[c] * ((double)samp[c] - b_floor[c]))
      : ((double)samp[c] * gain[c]);
    out[c] = v > 0.0 ? v : 0.0;
  }
}

static void _build_multiband_residual(const int cw,
                                      const int ch,
                                      const dt_stitch_tile_t *t,
                                      const _proxy_tile_t *proxies,
                                      const int sf,
                                      const int n,
                                      const dt_stitch_xform_t *xf,
                                      const _active_box_t *boxes,
                                      const int *has_border,
                                      const double border_floor[][3],
                                      const double ref_floor[3],
                                      const double *cos_t,
                                      const double *sin_t,
                                      const double *shift_tx,
                                      const double *shift_ty,
                                      const double *ramp_px,
                                      const _stitch_seam_t *seams,
                                      const int num_seams,
                                      float **out_sharp_lo,
                                      int *out_lw0,
                                      int *out_lh0,
                                      int *out_ds)
{
  *out_sharp_lo = NULL;
  *out_lw0 = 0;
  *out_lh0 = 0;
  *out_ds = 1;

  const int max_c = cw > ch ? cw : ch;
  int ds = (max_c + 1023) / 1024;
  if(ds < 1) ds = 1;
  const int lw0 = (cw + ds - 1) / ds;
  const int lh0 = (ch + ds - 1) / ds;
  if(lw0 < 16 || lh0 < 16) return;

  const int max_levels = 6;
  int lw[8], lh[8];
  lw[0] = lw0;
  lh[0] = lh0;
  int K = 1;
  while(K < max_levels && lw[K - 1] >= 16 && lh[K - 1] >= 16)
  {
    lw[K] = (lw[K - 1] + 1) / 2;
    lh[K] = (lh[K - 1] + 1) / 2;
    K++;
  }
  if(K < 2) return;

  float *acc_L[8] = { NULL };
  float *acc_W[8] = { NULL };
  float *Gi[8] = { NULL };
  float *Mi[8] = { NULL };
  float *sharp_lo = (float *)calloc((size_t)lw0 * lh0 * 3, sizeof(float));
  unsigned char *any_act_lo = (unsigned char *)calloc((size_t)lw0 * lh0, 1);
  float *up_buf = (float *)malloc((size_t)lw0 * lh0 * 3 * sizeof(float));
  float *tmp3 = (float *)malloc((size_t)lw0 * lh0 * 3 * sizeof(float));
  float *tmp1 = (float *)malloc((size_t)lw0 * lh0 * sizeof(float));
  int ok = (sharp_lo && any_act_lo && up_buf && tmp3 && tmp1);

  for(int k = 0; k < K && ok; k++)
  {
    const size_t sz = (size_t)lw[k] * lh[k];
    acc_L[k] = (float *)calloc(sz * 3, sizeof(float));
    acc_W[k] = (float *)calloc(sz, sizeof(float));
    Gi[k] = (float *)malloc(sz * 3 * sizeof(float));
    Mi[k] = (float *)malloc(sz * sizeof(float));
    if(!acc_L[k] || !acc_W[k] || !Gi[k] || !Mi[k]) ok = 0;
  }

  if(!ok)
  {
    for(int k = 0; k < K; k++)
    {
      free(acc_L[k]);
      free(acc_W[k]);
      free(Gi[k]);
      free(Mi[k]);
    }
    free(sharp_lo);
    free(any_act_lo);
    free(up_buf);
    free(tmp3);
    free(tmp1);
    return;
  }

  const size_t sz0 = (size_t)lw0 * lh0;
  for(int ti = 0; ti < n; ti++)
  {
    /* Build Gi[0] (clamped strictly to active box) and normalized seam weight Mi[0] */
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
    for(int ly = 0; ly < lh0; ly++)
    {
      const double yc = ((double)ly + 0.5) * (double)ds;
      for(int lx = 0; lx < lw0; lx++)
      {
        const double xc = ((double)lx + 0.5) * (double)ds;
        double tx_pt[STITCH_MAX_TILES], ty_pt[STITCH_MAX_TILES];
        int cov_full[STITCH_MAX_TILES], cov_act[STITCH_MAX_TILES];
        double ww[STITCH_MAX_TILES];
        int any_f = 0, any_a = 0;
        _eval_pixel_active_weights(xc, yc, t, n, boxes, cos_t, sin_t,
                                   shift_tx, shift_ty, ramp_px, seams, num_seams,
                                   tx_pt, ty_pt, cov_full, cov_act, ww,
                                   &any_f, &any_a, 1);

        const size_t idx = (size_t)ly * lw0 + lx;
        if(ti == 0) any_act_lo[idx] = any_a ? 1 : 0;

        const double csx = _clampd(tx_pt[ti], (double)boxes[ti].x0, (double)(boxes[ti].x1 - 1));
        const double csy = _clampd(ty_pt[ti], (double)boxes[ti].y0, (double)(boxes[ti].y1 - 1));
        float samp[3];
        if(t[ti].rgb)
        {
          _bilinear_sample_clamped(t[ti].rgb, t[ti].width, t[ti].height, csx, csy, samp);
        }
        else
        {
          const double pxs = _clampd((csx + 0.5) / (double)sf - 0.5, 0.0, (double)(proxies[ti].fw - 1));
          const double pys = _clampd((csy + 0.5) / (double)sf - 0.5, 0.0, (double)(proxies[ti].fh - 1));
          _bilinear_sample_clamped(proxies[ti].frgb, proxies[ti].fw, proxies[ti].fh, pxs, pys, samp);
        }
        double mapped[3];
        _map_tile_sample(samp, xf[ti].gain, has_border[ti], border_floor[ti], ref_floor, mapped);
        float *g0 = Gi[0] + idx * 3;
        g0[0] = (float)mapped[0];
        g0[1] = (float)mapped[1];
        g0[2] = (float)mapped[2];

        const float mw = any_a ? (float)ww[ti] : 0.0f;
        Mi[0][idx] = mw;
        if(any_a && mw > 0.0f)
        {
          sharp_lo[3 * idx + 0] += mw * g0[0];
          sharp_lo[3 * idx + 1] += mw * g0[1];
          sharp_lo[3 * idx + 2] += mw * g0[2];
        }
      }
    }

    for(int k = 1; k < K; k++)
    {
      _pyr_down_3ch(Gi[k - 1], lw[k - 1], lh[k - 1], Gi[k], lw[k], lh[k], tmp3);
      _pyr_down_1ch(Mi[k - 1], lw[k - 1], lh[k - 1], Mi[k], lw[k], lh[k], tmp1);
    }

    for(int k = 0; k < K - 1; k++)
    {
      _pyr_up_3ch(Gi[k + 1], lw[k + 1], lh[k + 1], up_buf, lw[k], lh[k], tmp3);
      const size_t szk = (size_t)lw[k] * lh[k];
      for(size_t idx = 0; idx < szk; idx++)
      {
        const float mw = Mi[k][idx];
        if(mw <= 1e-6f) continue;
        acc_W[k][idx] += mw;
        const float *gk = Gi[k] + idx * 3;
        const float *uk = up_buf + idx * 3;
        float *al = acc_L[k] + idx * 3;
        al[0] += mw * (gk[0] - uk[0]);
        al[1] += mw * (gk[1] - uk[1]);
        al[2] += mw * (gk[2] - uk[2]);
      }
    }

    const int kl = K - 1;
    const size_t szl = (size_t)lw[kl] * lh[kl];
    for(size_t idx = 0; idx < szl; idx++)
    {
      const float mw = Mi[kl][idx];
      if(mw <= 1e-6f) continue;
      acc_W[kl][idx] += mw;
      const float *gl = Gi[kl] + idx * 3;
      float *al = acc_L[kl] + idx * 3;
      al[0] += mw * gl[0];
      al[1] += mw * gl[1];
      al[2] += mw * gl[2];
    }
  }

  /* Normalize blended pyramid levels in-place */
  for(int k = 0; k < K; k++)
  {
    const size_t szk = (size_t)lw[k] * lh[k];
    for(size_t idx = 0; idx < szk; idx++)
    {
      const float wt = acc_W[k][idx];
      float *al = acc_L[k] + idx * 3;
      if(wt > 1e-6f)
      {
        const float inv = 1.0f / wt;
        al[0] *= inv;
        al[1] *= inv;
        al[2] *= inv;
      }
      else
      {
        al[0] = al[1] = al[2] = 0.0f;
      }
    }
  }

  /* Reconstruct blended low-res image from coarsest level down to level 0 */
  for(int k = K - 2; k >= 0; k--)
  {
    _pyr_up_3ch(acc_L[k + 1], lw[k + 1], lh[k + 1], up_buf, lw[k], lh[k], tmp3);
    const size_t szk = (size_t)lw[k] * lh[k] * 3;
    for(size_t j = 0; j < szk; j++)
      acc_L[k][j] += up_buf[j];
  }

  /* Low-frequency residual correction = recon - sharp_lo (stored in sharp_lo) */
  for(size_t idx = 0; idx < sz0; idx++)
  {
    float *corr = sharp_lo + idx * 3;
    if(any_act_lo[idx])
    {
      const float *rec = acc_L[0] + idx * 3;
      corr[0] = rec[0] - corr[0];
      corr[1] = rec[1] - corr[1];
      corr[2] = rec[2] - corr[2];
    }
    else
    {
      corr[0] = corr[1] = corr[2] = 0.0f;
    }
  }

  for(int k = 0; k < K; k++)
  {
    free(acc_L[k]);
    free(acc_W[k]);
    free(Gi[k]);
    free(Mi[k]);
  }
  free(any_act_lo);
  free(up_buf);
  free(tmp3);
  free(tmp1);

  *out_sharp_lo = sharp_lo;
  *out_lw0 = lw0;
  *out_lh0 = lh0;
  *out_ds = ds;
}

int dt_stitch_compose_stream(const dt_stitch_tile_t *t,
                             int n,
                             const dt_stitch_xform_t *xf,
                             int *out_w,
                             int *out_h,
                             dt_stitch_write_rows_cb write_cb,
                             void *write_ctx,
                             dt_stitch_cancel_cb cc,
                             dt_stitch_progress_cb pc,
                             void *user)
{
  if(!t || !xf || !out_w || !out_h || !write_cb || n < 2 || n > STITCH_MAX_TILES)
    return 3;

  double minx = 0.0, miny = 0.0;
  int cw = 0, ch = 0;
  _compute_canvas_bounds(t, n, xf, &minx, &miny, &cw, &ch);
  *out_w = cw;
  *out_h = ch;

  _active_box_t boxes[STITCH_MAX_TILES];
  double shift_tx[STITCH_MAX_TILES], shift_ty[STITCH_MAX_TILES];
  double cos_t[STITCH_MAX_TILES], sin_t[STITCH_MAX_TILES];
  double center_cx[STITCH_MAX_TILES], center_cy[STITCH_MAX_TILES];
  double abminx[STITCH_MAX_TILES], abminy[STITCH_MAX_TILES];
  double abmaxx[STITCH_MAX_TILES], abmaxy[STITCH_MAX_TILES];
  double ramp_px[STITCH_MAX_TILES];
  int has_border[STITCH_MAX_TILES] = { 0 };
  double border_floor[STITCH_MAX_TILES][3] = { { 0.0, 0.0, 0.0 } };
  int any_tile_has_border = 0;
  double ref_floor[3] = { 0.0, 0.0, 0.0 };

  int max_dim = 1;
  for(int i = 0; i < n; i++)
  {
    if(t[i].width > max_dim) max_dim = t[i].width;
    if(t[i].height > max_dim) max_dim = t[i].height;
    if(!_detect_active_box(&t[i], &boxes[i]))
    {
      return 3;
    }

    has_border[i] = (boxes[i].trimmed_l || boxes[i].trimmed_r
                     || boxes[i].trimmed_t || boxes[i].trimmed_b) ? 1 : 0;
    if(has_border[i])
    {
      const double full_area = (double)t[i].width * (double)t[i].height;
      const double act_area = (double)(boxes[i].x1 - boxes[i].x0) * (double)(boxes[i].y1 - boxes[i].y0);
      double outer_area = full_area - act_area;
      if(outer_area < 1.0) outer_area = 1.0;
      int bstep = (int)ceil(sqrt(outer_area / 8000.0));
      if(bstep < 1) bstep = 1;
      const size_t max_bs = 8000;
      float *bs[3];
      bs[0] = (float *)malloc(max_bs * sizeof(float));
      bs[1] = (float *)malloc(max_bs * sizeof(float));
      bs[2] = (float *)malloc(max_bs * sizeof(float));
      if(bs[0] && bs[1] && bs[2])
      {
        size_t bcnt = 0;
        float *brow = t[i].rgb ? NULL : (float *)malloc((size_t)t[i].width * 3 * sizeof(float));
        for(int by = 0; by < t[i].height && bcnt < max_bs; by += bstep)
        {
          const int y_out = (by < boxes[i].y0 || by >= boxes[i].y1);
          if(!y_out && boxes[i].x0 == 0 && boxes[i].x1 == t[i].width) continue;
          const float *row_ptr = t[i].rgb ? (t[i].rgb + (size_t)by * t[i].width * 3) : brow;
          if(!t[i].rgb)
          {
            if(!brow || !t[i].read_rows || t[i].read_rows(t[i].row_ctx, by, 1, brow) != 0)
              break;
          }
          for(int bx = 0; bx < t[i].width && bcnt < max_bs; bx += bstep)
          {
            if(!y_out && bx >= boxes[i].x0 && bx < boxes[i].x1) continue;
            const float *bp = row_ptr + (size_t)bx * 3;
            const float br = bp[0] > 0.0f ? bp[0] : 0.0f;
            const float bg = bp[1] > 0.0f ? bp[1] : 0.0f;
            const float bb = bp[2] > 0.0f ? bp[2] : 0.0f;
            if((br + bg + bb) * (1.0f / 3.0f) > 0.02f) continue;
            bs[0][bcnt] = br;
            bs[1][bcnt] = bg;
            bs[2][bcnt] = bb;
            bcnt++;
          }
        }
        /* Fallback to unfiltered outer pixels if fewer than 16 dark samples were found */
        if(bcnt < 16)
        {
          bcnt = 0;
          for(int by = 0; by < t[i].height && bcnt < max_bs; by += bstep)
          {
            const int y_out = (by < boxes[i].y0 || by >= boxes[i].y1);
            if(!y_out && boxes[i].x0 == 0 && boxes[i].x1 == t[i].width) continue;
            const float *row_ptr = t[i].rgb ? (t[i].rgb + (size_t)by * t[i].width * 3) : brow;
            if(!t[i].rgb)
            {
              if(!brow || !t[i].read_rows || t[i].read_rows(t[i].row_ctx, by, 1, brow) != 0)
                break;
            }
            for(int bx = 0; bx < t[i].width && bcnt < max_bs; bx += bstep)
            {
              if(!y_out && bx >= boxes[i].x0 && bx < boxes[i].x1) continue;
              const float *bp = row_ptr + (size_t)bx * 3;
              bs[0][bcnt] = bp[0] > 0.0f ? bp[0] : 0.0f;
              bs[1][bcnt] = bp[1] > 0.0f ? bp[1] : 0.0f;
              bs[2][bcnt] = bp[2] > 0.0f ? bp[2] : 0.0f;
              bcnt++;
            }
          }
        }
        free(brow);
        if(bcnt >= 16)
        {
          for(int bc = 0; bc < 3; bc++)
          {
            qsort(bs[bc], bcnt, sizeof(float), _cmp_float);
            border_floor[i][bc] = (double)bs[bc][(size_t)((double)(bcnt - 1) * 0.50)];
          }
          if(!any_tile_has_border)
          {
            for(int bc = 0; bc < 3; bc++) ref_floor[bc] = border_floor[i][bc];
            any_tile_has_border = 1;
          }
          else
          {
            for(int bc = 0; bc < 3; bc++)
            {
              if(border_floor[i][bc] < ref_floor[bc])
                ref_floor[bc] = border_floor[i][bc];
            }
          }
        }
        else
        {
          has_border[i] = 0;
        }
      }
      else
      {
        has_border[i] = 0;
      }
      free(bs[0]);
      free(bs[1]);
      free(bs[2]);
    }

    cos_t[i] = cos(xf[i].theta);
    sin_t[i] = sin(xf[i].theta);
    shift_tx[i] = xf[i].tx - minx;
    shift_ty[i] = xf[i].ty - miny;

    const double bx0 = (double)boxes[i].x0;
    const double bx1 = (double)(boxes[i].x1 - 1);
    const double by0 = (double)boxes[i].y0;
    const double by1 = (double)(boxes[i].y1 - 1);

    const double mx = 0.5 * (bx0 + bx1);
    const double my = 0.5 * (by0 + by1);
    center_cx[i] = cos_t[i] * mx - sin_t[i] * my + shift_tx[i];
    center_cy[i] = sin_t[i] * mx + cos_t[i] * my + shift_ty[i];

    const double bw_a = bx1 - bx0;
    const double bh_a = by1 - by0;
    const double min_ab = bw_a < bh_a ? bw_a : bh_a;
    ramp_px[i] = _clampd(0.02 * min_ab, 8.0, 48.0);

    abminx[i] = abminy[i] = 1e30;
    abmaxx[i] = abmaxy[i] = -1e30;
    const double xs[2] = { bx0, bx1 };
    const double ys[2] = { by0, by1 };
    for(int a = 0; a < 2; a++)
    {
      for(int b = 0; b < 2; b++)
      {
        const double px = cos_t[i] * xs[a] - sin_t[i] * ys[b] + shift_tx[i];
        const double py = sin_t[i] * xs[a] + cos_t[i] * ys[b] + shift_ty[i];
        if(px < abminx[i]) abminx[i] = px;
        if(px > abmaxx[i]) abmaxx[i] = px;
        if(py < abminy[i]) abminy[i] = py;
        if(py > abmaxy[i]) abmaxy[i] = py;
      }
    }
  }

  /* Build fine 3ch proxies for active-masked DP seam finding */
  int sf = (max_dim + 3071) / 3072;
  if(sf < 1) sf = 1;
  _proxy_tile_t *proxies = (_proxy_tile_t *)calloc((size_t)n, sizeof(_proxy_tile_t));
  if(!proxies)
    return 3;

  for(int i = 0; i < n; i++)
  {
    proxies[i].box = boxes[i];
    if(!_build_feature_proxy(&t[i], &boxes[i], sf, 1, 0,
                             &proxies[i].fw, &proxies[i].fh,
                             &proxies[i].ffeat, &proxies[i].fmask, &proxies[i].fact,
                             &proxies[i].frgb, &proxies[i].fp90))
    {
      _free_proxies(proxies, n);
      return 3;
    }
  }

  _stitch_seam_t *seams = (_stitch_seam_t *)calloc(STITCH_MAX_LINKS, sizeof(_stitch_seam_t));
  int num_seams = 0;
  if(!seams)
  {
    _free_proxies(proxies, n);
    return 3;
  }

  for(int i = 0; i < n; i++)
  {
    for(int j = i + 1; j < n; j++)
    {
      const double ox0 = abminx[i] > abminx[j] ? abminx[i] : abminx[j];
      const double oy0 = abminy[i] > abminy[j] ? abminy[i] : abminy[j];
      const double ox1 = abmaxx[i] < abmaxx[j] ? abmaxx[i] : abmaxx[j];
      const double oy1 = abmaxy[i] < abmaxy[j] ? abmaxy[i] : abmaxy[j];
      if(ox1 <= ox0 + 16.0 || oy1 <= oy0 + 16.0) continue;

      const double oarea = (ox1 - ox0) * (oy1 - oy0);
      const double ai = (double)(boxes[i].x1 - boxes[i].x0) * (double)(boxes[i].y1 - boxes[i].y0);
      const double aj = (double)(boxes[j].x1 - boxes[j].x0) * (double)(boxes[j].y1 - boxes[j].y0);
      const double min_a = ai < aj ? ai : aj;
      if(oarea < 0.01 * min_a) continue;

      const int fx0 = _clampi((int)floor(ox0 / sf), 0, cw / sf);
      const int fy0 = _clampi((int)floor(oy0 / sf), 0, ch / sf);
      const int fx1 = _clampi((int)ceil(ox1 / sf), fx0 + 1, cw / sf + 1);
      const int fy1 = _clampi((int)ceil(oy1 / sf), fy0 + 1, ch / sf + 1);
      const int fbw = fx1 - fx0;
      const int fbh = fy1 - fy0;
      if(fbw < 4 || fbh < 4) continue;

      const int horiz = (fbw >= fbh) ? 1 : 0;
      const int L = horiz ? fbw : fbh;
      const int M = horiz ? fbh : fbw;

      double *dp = (double *)malloc((size_t)L * M * sizeof(double));
      int *back = (int *)malloc((size_t)L * M * sizeof(int));
      float *pos = (float *)malloc((size_t)L * sizeof(float));
      if(!dp || !back || !pos)
      {
        free(dp);
        free(back);
        free(pos);
        continue;
      }

      const double inv_sf = 1.0 / (double)sf;
      const float min_p90 = proxies[i].fp90 < proxies[j].fp90 ? proxies[i].fp90 : proxies[j].fp90;
      double eps_ij = 0.01 * (double)min_p90;
      if(eps_ij < 1e-4) eps_ij = 1e-4;

      for(int l_idx = 0; l_idx < L; l_idx++)
      {
        for(int m_idx = 0; m_idx < M; m_idx++)
        {
          const int fx = horiz ? (fx0 + l_idx) : (fx0 + m_idx);
          const int fy = horiz ? (fy0 + m_idx) : (fy0 + l_idx);
          const double xc = ((double)fx + 0.5) * (double)sf;
          const double yc = ((double)fy + 0.5) * (double)sf;

          const double dxi = xc - shift_tx[i], dyi = yc - shift_ty[i];
          const double xi = cos_t[i] * dxi + sin_t[i] * dyi;
          const double yi = -sin_t[i] * dxi + cos_t[i] * dyi;

          const double dxj = xc - shift_tx[j], dyj = yc - shift_ty[j];
          const double xj = cos_t[j] * dxj + sin_t[j] * dyj;
          const double yj = -sin_t[j] * dxj + cos_t[j] * dyj;

          double cost = 1e6;
          if(xi >= (double)boxes[i].x0 && xi <= (double)(boxes[i].x1 - 1)
             && yi >= (double)boxes[i].y0 && yi <= (double)(boxes[i].y1 - 1)
             && xj >= (double)boxes[j].x0 && xj <= (double)(boxes[j].x1 - 1)
             && yj >= (double)boxes[j].y0 && yj <= (double)(boxes[j].y1 - 1))
          {
            const int pxi = _clampi((int)(xi * inv_sf), 0, proxies[i].fw - 1);
            const int pyi = _clampi((int)(yi * inv_sf), 0, proxies[i].fh - 1);
            const int pxj = _clampi((int)(xj * inv_sf), 0, proxies[j].fw - 1);
            const int pyj = _clampi((int)(yj * inv_sf), 0, proxies[j].fh - 1);
            const float *pi = proxies[i].frgb + ((size_t)pyi * proxies[i].fw + pxi) * 3;
            const float *pj = proxies[j].frgb + ((size_t)pyj * proxies[j].fw + pxj) * 3;
            double dc = 0.0;
            for(int c = 0; c < 3; c++)
            {
              const double vi = xf[i].gain[c] * (double)(pi[c] > 0.0f ? pi[c] : 0.0f);
              const double vj = xf[j].gain[c] * (double)(pj[c] > 0.0f ? pj[c] : 0.0f);
              dc += fabs(log2(vi + eps_ij) - log2(vj + eps_ij));
            }
            const double norm_m = ((double)m_idx - 0.5 * (double)(M - 1)) / (0.5 * (double)M + 1.0);
            cost = dc / 3.0 + 0.015 * norm_m * norm_m;
            if(m_idx < 3 || m_idx >= M - 3) cost += 1e3;
          }

          if(l_idx == 0)
          {
            dp[m_idx] = cost;
            back[m_idx] = m_idx;
          }
          else
          {
            int best_prev = m_idx;
            double best_val = dp[(size_t)(l_idx - 1) * M + m_idx];
            if(m_idx > 0 && dp[(size_t)(l_idx - 1) * M + (m_idx - 1)] < best_val)
            {
              best_val = dp[(size_t)(l_idx - 1) * M + (m_idx - 1)];
              best_prev = m_idx - 1;
            }
            if(m_idx + 1 < M && dp[(size_t)(l_idx - 1) * M + (m_idx + 1)] < best_val)
            {
              best_val = dp[(size_t)(l_idx - 1) * M + (m_idx + 1)];
              best_prev = m_idx + 1;
            }
            dp[(size_t)l_idx * M + m_idx] = best_val + cost;
            back[(size_t)l_idx * M + m_idx] = best_prev;
          }
        }
      }

      int cur = 0;
      double best_end = dp[(size_t)(L - 1) * M];
      for(int m_idx = 1; m_idx < M; m_idx++)
      {
        if(dp[(size_t)(L - 1) * M + m_idx] < best_end)
        {
          best_end = dp[(size_t)(L - 1) * M + m_idx];
          cur = m_idx;
        }
      }

      for(int l_idx = L - 1; l_idx >= 0; l_idx--)
      {
        const double cross_coord = ((double)((horiz ? fy0 : fx0) + cur) + 0.5) * (double)sf;
        pos[l_idx] = (float)cross_coord;
        cur = back[(size_t)l_idx * M + cur];
      }

      /* Smooth seam with moving average of 15 */
      float *spos = (float *)malloc((size_t)L * sizeof(float));
      if(spos)
      {
        for(int l_idx = 0; l_idx < L; l_idx++)
        {
          double sum = 0.0;
          int cnt = 0;
          for(int d = -7; d <= 7; d++)
          {
            const int q = _clampi(l_idx + d, 0, L - 1);
            sum += (double)pos[q];
            cnt++;
          }
          spos[l_idx] = (float)(sum / (double)cnt);
        }
        memcpy(pos, spos, (size_t)L * sizeof(float));
        free(spos);
      }

      free(dp);
      free(back);

      _stitch_seam_t *sm = &seams[num_seams++];
      sm->i = i;
      sm->j = j;
      sm->horiz = horiz;
      const double ci_cross = horiz ? center_cy[i] : center_cx[i];
      const double cj_cross = horiz ? center_cy[j] : center_cx[j];
      sm->low_tile = (ci_cross <= cj_cross) ? i : j;
      sm->high_tile = (sm->low_tile == i) ? j : i;
      sm->axis0 = (double)(horiz ? fx0 : fy0) * (double)sf;
      sm->axis1 = (double)(horiz ? fx1 : fy1) * (double)sf;
      const double minor_full = horiz ? (oy1 - oy0) : (ox1 - ox0);
      double feath = _clampd(0.08 * minor_full, 12.0, 80.0);
      if(feath > 0.40 * minor_full) feath = 0.40 * minor_full;
      if(feath < 4.0) feath = 4.0;
      sm->feather = feath;
      sm->len = L;
      sm->step_scale = 1.0 / (double)sf;
      sm->pos = pos;
    }
  }

  float *sharp_lo = NULL;
  int lw0 = 0, lh0 = 0, ds = 1;
  _build_multiband_residual(cw, ch, t, proxies, sf, n, xf, boxes,
                            has_border, border_floor, ref_floor,
                            cos_t, sin_t, shift_tx, shift_ty, ramp_px,
                            seams, num_seams,
                            &sharp_lo, &lw0, &lh0, &ds);

  _free_proxies(proxies, n);

  int band_h = 256;
  while(band_h > 16 && (size_t)band_h * (size_t)cw * 12u > (size_t)64u * 1024u * 1024u)
    band_h /= 2;
  if(band_h < 16) band_h = 16;

  float *band_buf = (float *)malloc((size_t)band_h * (size_t)cw * 3 * sizeof(float));
  if(!band_buf)
  {
    free(sharp_lo);
    _free_seams(seams, num_seams);
    return 3;
  }

  float *sub_buf[STITCH_MAX_TILES] = { NULL };
  size_t sub_cap[STITCH_MAX_TILES] = { 0 };
  const float *sub_ptr[STITCH_MAX_TILES] = { NULL };
  int sub_w[STITCH_MAX_TILES] = { 0 };
  int sub_h[STITCH_MAX_TILES] = { 0 };
  int sub_x0[STITCH_MAX_TILES] = { 0 };
  int sub_y0[STITCH_MAX_TILES] = { 0 };
  int sub_active[STITCH_MAX_TILES] = { 0 };

  const double inv_ds = 1.0 / (double)ds;
  int cancelled = 0;
  int io_err = 0;

  for(int y_band = 0; y_band < ch && !cancelled; y_band += band_h)
  {
    if(cc && cc(user))
    {
      cancelled = 1;
      break;
    }

    const int bh = (y_band + band_h <= ch) ? band_h : (ch - y_band);
    const int CHUNK_W = 2048;

    for(int x_chunk = 0; x_chunk < cw && !cancelled; x_chunk += CHUNK_W)
    {
      const int bw_chunk = (x_chunk + CHUNK_W <= cw) ? CHUNK_W : (cw - x_chunk);

      /* Single-threaded sub-window prefetch for disk-backed tiles */
      for(int i = 0; i < n; i++)
      {
        const double cxs[4] = {
          (double)x_chunk, (double)(x_chunk + bw_chunk - 1),
          (double)x_chunk, (double)(x_chunk + bw_chunk - 1)
        };
        const double cys[4] = {
          (double)y_band, (double)y_band,
          (double)(y_band + bh - 1), (double)(y_band + bh - 1)
        };
        double sx_min = 1e30, sx_max = -1e30, sy_min = 1e30, sy_max = -1e30;
        for(int k = 0; k < 4; k++)
        {
          const double ddx = cxs[k] - shift_tx[i];
          const double ddy = cys[k] - shift_ty[i];
          const double sx = cos_t[i] * ddx + sin_t[i] * ddy;
          const double sy = -sin_t[i] * ddx + cos_t[i] * ddy;
          if(sx < sx_min) sx_min = sx;
          if(sx > sx_max) sx_max = sx;
          if(sy < sy_min) sy_min = sy;
          if(sy > sy_max) sy_max = sy;
        }

        if(sx_max < 1.0 || sx_min > (double)(t[i].width - 2)
           || sy_max < 1.0 || sy_min > (double)(t[i].height - 2))
        {
          sub_active[i] = 0;
          continue;
        }

        sub_active[i] = 1;
        if(t[i].rgb)
        {
          sub_ptr[i] = t[i].rgb;
          sub_w[i] = t[i].width;
          sub_h[i] = t[i].height;
          sub_x0[i] = 0;
          sub_y0[i] = 0;
        }
        else
        {
          if(!t[i].read_subrect)
          {
            io_err = 1;
            cancelled = 1;
            break;
          }
          const int rx0 = _clampi((int)floor(sx_min) - 2, 0, t[i].width - 1);
          const int rx1 = _clampi((int)ceil(sx_max) + 3, rx0 + 1, t[i].width);
          const int ry0 = _clampi((int)floor(sy_min) - 2, 0, t[i].height - 1);
          const int ry1 = _clampi((int)ceil(sy_max) + 3, ry0 + 1, t[i].height);
          const int rw = rx1 - rx0;
          const int rh = ry1 - ry0;
          const size_t need = (size_t)rw * (size_t)rh * 3u;
          if(need > sub_cap[i])
          {
            float *nb = (float *)realloc(sub_buf[i], need * sizeof(float));
            if(!nb)
            {
              io_err = 1;
              cancelled = 1;
              break;
            }
            sub_buf[i] = nb;
            sub_cap[i] = need;
          }
          if(t[i].read_subrect(t[i].row_ctx, rx0, ry0, rw, rh, sub_buf[i]) != 0)
          {
            io_err = 1;
            cancelled = 1;
            break;
          }
          sub_ptr[i] = sub_buf[i];
          sub_w[i] = rw;
          sub_h[i] = rh;
          sub_x0[i] = rx0;
          sub_y0[i] = ry0;
        }
      }
      if(cancelled) break;

#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
      for(int dy_b = 0; dy_b < bh; dy_b++)
      {
        const int y = y_band + dy_b;
        const double fy_c = ((double)y + 0.5) * inv_ds - 0.5;
        const double cy_r = _clampd(fy_c, 0.0, (double)(lh0 - 1));
        const int ry0 = (int)floor(cy_r);
        const int ry1 = (ry0 + 1 < lh0) ? (ry0 + 1) : ry0;
        const float wy_r = (float)(cy_r - (double)ry0);

        for(int dx_b = 0; dx_b < bw_chunk; dx_b++)
        {
          const int x = x_chunk + dx_b;
          double tx_pt[STITCH_MAX_TILES], ty_pt[STITCH_MAX_TILES];
          int cov_full[STITCH_MAX_TILES];
          int cov_act[STITCH_MAX_TILES];
          double w[STITCH_MAX_TILES];
          int any_full = 0;
          int any_act = 0;

          _eval_pixel_active_weights((double)x, (double)y, t, n, boxes, cos_t, sin_t,
                                     shift_tx, shift_ty, ramp_px, seams, num_seams,
                                     tx_pt, ty_pt, cov_full, cov_act, w,
                                     &any_full, &any_act, 1);

          double out_c[3] = { 0.0, 0.0, 0.0 };
          if(any_act)
          {
            for(int i = 0; i < n; i++)
            {
              if(w[i] <= 0.0 || !sub_active[i]) continue;
              float samp[3];
              double mapped[3];
              _catmull_rom_sample(sub_ptr[i], sub_w[i], sub_h[i],
                                  tx_pt[i] - (double)sub_x0[i],
                                  ty_pt[i] - (double)sub_y0[i], samp);
              _map_tile_sample(samp, xf[i].gain, has_border[i], border_floor[i], ref_floor, mapped);
              for(int c = 0; c < 3; c++)
                out_c[c] += w[i] * mapped[c];
            }

            if(sharp_lo)
            {
              const double fx_c = ((double)x + 0.5) * inv_ds - 0.5;
              const double cx_r = _clampd(fx_c, 0.0, (double)(lw0 - 1));
              const int rx0 = (int)floor(cx_r);
              const int rx1 = (rx0 + 1 < lw0) ? (rx0 + 1) : rx0;
              const float wx_r = (float)(cx_r - (double)rx0);

              const float *p00 = sharp_lo + ((size_t)ry0 * lw0 + rx0) * 3;
              const float *p10 = sharp_lo + ((size_t)ry0 * lw0 + rx1) * 3;
              const float *p01 = sharp_lo + ((size_t)ry1 * lw0 + rx0) * 3;
              const float *p11 = sharp_lo + ((size_t)ry1 * lw0 + rx1) * 3;
              for(int c = 0; c < 3; c++)
              {
                const float v0 = p00[c] + wx_r * (p10[c] - p00[c]);
                const float v1 = p01[c] + wx_r * (p11[c] - p01[c]);
                out_c[c] += (double)(v0 + wy_r * (v1 - v0));
              }
            }
          }
          else if(any_full)
          {
            /* Outer film rebate / scanner border outside all active boxes:
             * extend seams smoothly and align each tile's black floor to ref_floor. */
            double ow_sum = 0.0;
            for(int i = 0; i < n; i++)
            {
              w[i] = 0.0;
              if(!cov_full[i]) continue;
              double o_wi = 1.0;
              for(int s = 0; s < num_seams; s++)
              {
                const _stitch_seam_t *sm = &seams[s];
                if(sm->i != i && sm->j != i) continue;
                const int o_other = (sm->i == i) ? sm->j : sm->i;
                if(!cov_full[o_other]) continue;
                const double o_axis_v = sm->horiz ? (double)x : (double)y;
                const double o_cross_v = sm->horiz ? (double)y : (double)x;
                const int o_l_idx = _clampi((int)((o_axis_v - sm->axis0) * sm->step_scale), 0, sm->len - 1);
                const double o_seam_c = (double)sm->pos[o_l_idx];
                const double o_signed_d = (i == sm->low_tile) ? (o_seam_c - o_cross_v) : (o_cross_v - o_seam_c);
                const double o_feath = (sm->feather * 2.0 > 64.0) ? (sm->feather * 2.0) : 64.0;
                o_wi *= _smoothstep(o_signed_d / o_feath + 0.5);
              }
              w[i] = o_wi;
              ow_sum += o_wi;
            }
            if(ow_sum < 1e-6)
            {
              ow_sum = 0.0;
              for(int i = 0; i < n; i++)
              {
                if(!cov_full[i]) continue;
                const double dx0 = tx_pt[i];
                const double dx1 = (double)(t[i].width - 1) - tx_pt[i];
                const double dy0 = ty_pt[i];
                const double dy1 = (double)(t[i].height - 1) - ty_pt[i];
                double md = dx0 < dx1 ? dx0 : dx1;
                if(dy0 < md) md = dy0;
                if(dy1 < md) md = dy1;
                w[i] = md > 1e-3 ? md : 1e-3;
                ow_sum += w[i];
              }
            }
            const double inv_w = 1.0 / ow_sum;
            for(int i = 0; i < n; i++)
            {
              if(w[i] <= 0.0 || !sub_active[i]) continue;
              float samp[3];
              double mapped[3];
              _catmull_rom_sample(sub_ptr[i], sub_w[i], sub_h[i],
                                  tx_pt[i] - (double)sub_x0[i],
                                  ty_pt[i] - (double)sub_y0[i], samp);
              _map_tile_sample(samp, xf[i].gain, has_border[i], border_floor[i], ref_floor, mapped);
              const double ww = w[i] * inv_w;
              for(int c = 0; c < 3; c++)
                out_c[c] += ww * mapped[c];
            }
          }
          else if(any_tile_has_border)
          {
            /* Uncovered rotated canvas corners match the shared outer scanner black floor */
            for(int c = 0; c < 3; c++)
              out_c[c] = ref_floor[c];
          }

          float *dst = band_buf + ((size_t)dy_b * cw + x) * 3;
          dst[0] = (float)(out_c[0] > 0.0 ? out_c[0] : 0.0);
          dst[1] = (float)(out_c[1] > 0.0 ? out_c[1] : 0.0);
          dst[2] = (float)(out_c[2] > 0.0 ? out_c[2] : 0.0);
        }
      }
    }

    if(!cancelled)
    {
      if(write_cb(write_ctx, y_band, bh, band_buf) != 0)
      {
        io_err = 1;
        cancelled = 1;
        break;
      }
      if(pc) pc(user, (double)(y_band + bh) / (double)ch);
    }
  }

  for(int i = 0; i < n; i++)
    free(sub_buf[i]);
  free(band_buf);
  free(sharp_lo);
  _free_seams(seams, num_seams);

  if(io_err) return 4;
  if(cancelled) return 1;
  if(pc) pc(user, 1.0);
  return 0;
}

typedef struct _mem_write_ctx_t
{
  float *canvas;
  int cw;
} _mem_write_ctx_t;

static int _mem_write_rows(void *ctx, int y0, int num_rows, const float *rgb_rows)
{
  const _mem_write_ctx_t *m = (const _mem_write_ctx_t *)ctx;
  memcpy(m->canvas + (size_t)y0 * (size_t)m->cw * 3u,
         rgb_rows,
         (size_t)num_rows * (size_t)m->cw * 3u * sizeof(float));
  return 0;
}

int dt_stitch_compose(const dt_stitch_tile_t *t,
                      int n,
                      const dt_stitch_xform_t *xf,
                      float **out,
                      int *out_w,
                      int *out_h,
                      dt_stitch_cancel_cb cc,
                      dt_stitch_progress_cb pc,
                      void *user)
{
  if(!t || !xf || !out || !out_w || !out_h || n < 2 || n > STITCH_MAX_TILES)
    return 3;

  double minx = 0.0, miny = 0.0;
  int cw = 0, ch = 0;
  _compute_canvas_bounds(t, n, xf, &minx, &miny, &cw, &ch);
  *out_w = cw;
  *out_h = ch;

  float *canvas = (float *)malloc((size_t)cw * (size_t)ch * 3u * sizeof(float));
  if(!canvas) return 3;

  _mem_write_ctx_t mctx = { canvas, cw };
  const int rc = dt_stitch_compose_stream(t, n, xf, out_w, out_h,
                                          _mem_write_rows, &mctx,
                                          cc, pc, user);
  if(rc != 0)
  {
    free(canvas);
    return rc;
  }

  *out = canvas;
  return 0;
}

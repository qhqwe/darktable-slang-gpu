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
    const float scale = 1.0f / (float)n;
    for(int i = 0; i < 2 * n; i++)
      data[i] *= scale;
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
 * Proxies
 * -------------------------------------------------------------------------- */
typedef struct _proxy_tile_t
{
  int cw, ch;
  float *cluma;
  int fw, fh;
  float *fluma;
  float *fluma_blur;
  float *frgb;
} _proxy_tile_t;

static void _free_proxies(_proxy_tile_t *p, const int n)
{
  if(!p) return;
  for(int i = 0; i < n; i++)
  {
    free(p[i].cluma);
    free(p[i].fluma);
    free(p[i].fluma_blur);
    free(p[i].frgb);
  }
  free(p);
}

static float *_box_blur_3x3(const float *src, const int w, const int h)
{
  float *dst = (float *)malloc((size_t)w * h * sizeof(float));
  if(!dst) return NULL;
  for(int y = 0; y < h; y++)
  {
    for(int x = 0; x < w; x++)
    {
      double acc = 0.0;
      int cnt = 0;
      for(int dy = -1; dy <= 1; dy++)
      {
        const int yy = y + dy;
        if(yy < 0 || yy >= h) continue;
        for(int dx = -1; dx <= 1; dx++)
        {
          const int xx = x + dx;
          if(xx < 0 || xx >= w) continue;
          acc += src[(size_t)yy * w + xx];
          cnt++;
        }
      }
      dst[(size_t)y * w + x] = (float)(acc / (double)cnt);
    }
  }
  return dst;
}

static void _build_box_proxy(const dt_stitch_tile_t *src,
                             const int scale,
                             const int want_rgb,
                             int *out_w,
                             int *out_h,
                             float **out_luma,
                             float **out_rgb)
{
  const int pw = (src->width + scale - 1) / scale;
  const int ph = (src->height + scale - 1) / scale;
  *out_w = pw;
  *out_h = ph;

  float *luma = (float *)malloc((size_t)pw * ph * sizeof(float));
  float *rgb = want_rgb ? (float *)malloc((size_t)pw * ph * 3 * sizeof(float)) : NULL;
  if(!luma || (want_rgb && !rgb))
  {
    free(luma);
    free(rgb);
    *out_luma = NULL;
    if(out_rgb) *out_rgb = NULL;
    return;
  }

#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
  for(int py = 0; py < ph; py++)
  {
    const int y0 = py * scale;
    const int y1 = (y0 + scale < src->height) ? (y0 + scale) : src->height;
    for(int px = 0; px < pw; px++)
    {
      const int x0 = px * scale;
      const int x1 = (x0 + scale < src->width) ? (x0 + scale) : src->width;
      double sr = 0.0, sg = 0.0, sb = 0.0;
      int cnt = 0;
      for(int y = y0; y < y1; y++)
      {
        const float *row = src->rgb + ((size_t)y * src->width + x0) * 3;
        for(int x = x0; x < x1; x++)
        {
          sr += row[0];
          sg += row[1];
          sb += row[2];
          row += 3;
          cnt++;
        }
      }
      const float inv = cnt > 0 ? 1.0f / (float)cnt : 0.0f;
      const float r = (float)sr * inv;
      const float g = (float)sg * inv;
      const float b = (float)sb * inv;
      const float m = (r + g + b) * (1.0f / 3.0f);
      luma[(size_t)py * pw + px] = log2f(m > 1e-4f ? m : 1e-4f);
      if(rgb)
      {
        const size_t oidx = ((size_t)py * pw + px) * 3;
        rgb[oidx] = r;
        rgb[oidx + 1] = g;
        rgb[oidx + 2] = b;
      }
    }
  }

  *out_luma = luma;
  if(out_rgb) *out_rgb = rgb;
}

/* Rotate luma image around its center by theta_rad (canvas->tile mapping uses -theta).
 * Pixels inside src get valid=1, outside get valid=0 and are filled with image mean. */
static int _rotate_luma(const float *src,
                        const int w,
                        const int h,
                        const double theta_rad,
                        float *dst,
                        unsigned char *valid)
{
  double sum = 0.0;
  const size_t total = (size_t)w * h;
  for(size_t k = 0; k < total; k++) sum += src[k];
  const float mean_val = total > 0 ? (float)(sum / (double)total) : 0.0f;

  const double c = cos(theta_rad);
  const double s = sin(theta_rad);
  const double cx = 0.5 * (double)(w - 1);
  const double cy = 0.5 * (double)(h - 1);

  for(int y = 0; y < h; y++)
  {
    const double dy = (double)y - cy;
    for(int x = 0; x < w; x++)
    {
      const double dx = (double)x - cx;
      /* Inverse map: src = R(-theta) * (dst - c) + c */
      const double sx = c * dx + s * dy + cx;
      const double sy = -s * dx + c * dy + cy;
      const size_t idx = (size_t)y * w + x;
      if(sx >= 0.0 && sx <= (double)(w - 1) && sy >= 0.0 && sy <= (double)(h - 1))
      {
        const int x0 = (int)floor(sx);
        const int y0 = (int)floor(sy);
        const int x1 = (x0 + 1 < w) ? (x0 + 1) : x0;
        const int y1 = (y0 + 1 < h) ? (y0 + 1) : y0;
        const float fx = (float)(sx - x0);
        const float fy = (float)(sy - y0);
        const float v00 = src[(size_t)y0 * w + x0];
        const float v10 = src[(size_t)y0 * w + x1];
        const float v01 = src[(size_t)y1 * w + x0];
        const float v11 = src[(size_t)y1 * w + x1];
        const float v0 = v00 + fx * (v10 - v00);
        const float v1 = v01 + fx * (v11 - v01);
        dst[idx] = v0 + fy * (v1 - v0);
        if(valid) valid[idx] = 1;
      }
      else
      {
        dst[idx] = mean_val;
        if(valid) valid[idx] = 0;
      }
    }
  }
  return 1;
}

static double _compute_ncc_window(const float *li,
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
                                  const int max_samples)
{
  (void)hi;
  const int ow = wx1 - wx0;
  const int oh = wy1 - wy0;
  if(ow < 16 || oh < 16) return -1.0;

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
    const float *rj = lj + (size_t)yj * wj;
    const unsigned char *vj = valid_j ? (valid_j + (size_t)yj * wj) : NULL;
    for(int xi = wx0; xi < wx1; xi += step)
    {
      const int xj = xi - dx;
      if(xj < 0 || xj >= wj) continue;
      if(vj && !vj[xj]) continue;
      const double a = ri[xi];
      const double b = rj[xj];
      sum_i += a;
      sum_j += b;
      sum_ii += a * a;
      sum_jj += b * b;
      sum_ij += a * b;
      cnt++;
    }
  }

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

/* Compute NCC over overlap where tile j shifted by (dx, dy) sits at x_i = x_j + dx, y_i = y_j + dy. */
static double _compute_ncc(const float *li,
                           const int wi,
                           const int hi,
                           const float *lj,
                           const unsigned char *valid_j,
                           const int wj,
                           const int hj,
                           const int dx,
                           const int dy,
                           const int max_samples)
{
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
  if((double)ow * (double)oh < 0.05 * min_area) return -1.0;

  int step = 1;
  const double ov_area = (double)ow * (double)oh;
  if(max_samples > 0 && ov_area > (double)max_samples)
    step = (int)ceil(sqrt(ov_area / (double)max_samples));

  double sum_i = 0.0, sum_j = 0.0;
  double sum_ii = 0.0, sum_jj = 0.0, sum_ij = 0.0;
  int cnt = 0;

  for(int yi = y0; yi < y1; yi += step)
  {
    const int yj = yi - dy;
    const float *ri = li + (size_t)yi * wi;
    const float *rj = lj + (size_t)yj * wj;
    const unsigned char *vj = valid_j ? (valid_j + (size_t)yj * wj) : NULL;
    for(int xi = x0; xi < x1; xi += step)
    {
      const int xj = xi - dx;
      if(vj && !vj[xj]) continue;
      const double a = ri[xi];
      const double b = rj[xj];
      sum_i += a;
      sum_j += b;
      sum_ii += a * a;
      sum_jj += b * b;
      sum_ij += a * b;
      cnt++;
    }
  }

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

static void _fill_fft_input(const float *img,
                            const unsigned char *valid,
                            const int w,
                            const int h,
                            const int P,
                            const int Q,
                            float *fft_buf)
{
  memset(fft_buf, 0, (size_t)P * Q * 2 * sizeof(float));

  double sum = 0.0;
  int cnt = 0;
  for(int y = 0; y < h; y++)
  {
    for(int x = 0; x < w; x++)
    {
      const size_t idx = (size_t)y * w + x;
      if(!valid || valid[idx])
      {
        sum += img[idx];
        cnt++;
      }
    }
  }
  const float mean_v = cnt > 0 ? (float)(sum / (double)cnt) : 0.0f;

  const double tx = (double)w * 0.04;
  const double ty = (double)h * 0.04;

  for(int y = 0; y < h; y++)
  {
    double wy = 1.0;
    if(ty > 1.0)
    {
      if((double)y < ty)
        wy = 0.5 * (1.0 - cos(M_PI * (double)y / ty));
      else if((double)(h - 1 - y) < ty)
        wy = 0.5 * (1.0 - cos(M_PI * (double)(h - 1 - y) / ty));
    }
    for(int x = 0; x < w; x++)
    {
      double wx = 1.0;
      if(tx > 1.0)
      {
        if((double)x < tx)
          wx = 0.5 * (1.0 - cos(M_PI * (double)x / tx));
        else if((double)(w - 1 - x) < tx)
          wx = 0.5 * (1.0 - cos(M_PI * (double)(w - 1 - x) / tx));
      }
      const size_t sidx = (size_t)y * w + x;
      const float val = (!valid || valid[sidx]) ? (img[sidx] - mean_v) : 0.0f;
      const size_t didx = ((size_t)y * P + x) * 2;
      fft_buf[didx] = val * (float)(wx * wy);
    }
  }
}

/* Phase correlation with pre-computed Fi (size P*Q*2) against lj. */
static double _phase_correlate_pair(const float *Fi,
                                    const float *li,
                                    const int wi,
                                    const int hi,
                                    const float *lj,
                                    const unsigned char *valid_j,
                                    const int wj,
                                    const int hj,
                                    const int P,
                                    const int Q,
                                    float *work_j,
                                    float *work_r,
                                    int *out_dx,
                                    int *out_dy)
{
  _fill_fft_input(lj, valid_j, wj, hj, P, Q, work_j);
  if(!_fft2d(work_j, P, Q, 0)) return -1.0;

  const size_t pq = (size_t)P * Q;
  for(size_t k = 0; k < pq; k++)
  {
    const float ar = Fi[2 * k];
    const float ai = Fi[2 * k + 1];
    const float br = work_j[2 * k];
    const float bi = -work_j[2 * k + 1]; /* conj(Fj) */
    const float pr = ar * br - ai * bi;
    const float pi = ar * bi + ai * br;
    const float mag = sqrtf(pr * pr + pi * pi) + 1e-9f;
    work_r[2 * k] = pr / mag;
    work_r[2 * k + 1] = pi / mag;
  }

  if(!_fft2d(work_r, P, Q, 1)) return -1.0;

  /* Find top 5 local maxima, suppressing 5x5 neighborhood around each picked peak. */
  int px[5] = { 0 }, py[5] = { 0 };
  double pv[5] = { -1e30, -1e30, -1e30, -1e30, -1e30 };
  unsigned char *sup = (unsigned char *)calloc(pq, 1);
  if(!sup) return -1.0;

  for(int p = 0; p < 5; p++)
  {
    int bx = 0, by = 0;
    double bv = -1e30;
    for(int y = 0; y < Q; y++)
    {
      for(int x = 0; x < P; x++)
      {
        const size_t idx = (size_t)y * P + x;
        if(sup[idx]) continue;
        const double v = work_r[2 * idx];
        if(v > bv)
        {
          bv = v;
          bx = x;
          by = y;
        }
      }
    }
    px[p] = bx;
    py[p] = by;
    pv[p] = bv;
    for(int dy = -2; dy <= 2; dy++)
    {
      const int yy = (by + dy + Q) % Q;
      for(int dx = -2; dx <= 2; dx++)
      {
        const int xx = (bx + dx + P) % P;
        sup[(size_t)yy * P + xx] = 1;
      }
    }
  }
  free(sup);

  double best_ncc = -1.0;
  int best_dx = 0, best_dy = 0;

  for(int p = 0; p < 5; p++)
  {
    if(pv[p] <= -1e29) continue;
    const int dxs[2] = { px[p], px[p] - P };
    const int dys[2] = { py[p], py[p] - Q };
    for(int ax = 0; ax < 2; ax++)
    {
      for(int ay = 0; ay < 2; ay++)
      {
        const double ncc = _compute_ncc(li, wi, hi, lj, valid_j, wj, hj,
                                        dxs[ax], dys[ay], 250000);
        if(ncc > best_ncc)
        {
          best_ncc = ncc;
          best_dx = dxs[ax];
          best_dy = dys[ay];
        }
      }
    }
  }

  *out_dx = best_dx;
  *out_dy = best_dy;

  /* Fallback for smooth / low-texture images where high-freq noise dominates whitened spectrum */
  if(best_ncc < 0.50)
  {
    for(int y = 0; y < Q; y++)
    {
      const double fy = (y <= Q / 2) ? (double)y / (double)Q : (double)(y - Q) / (double)Q;
      for(int x = 0; x < P; x++)
      {
        const double fx = (x <= P / 2) ? (double)x / (double)P : (double)(x - P) / (double)P;
        const float ar = Fi[2 * ((size_t)y * P + x)];
        const float ai = Fi[2 * ((size_t)y * P + x) + 1];
        const float br = work_j[2 * ((size_t)y * P + x)];
        const float bi = -work_j[2 * ((size_t)y * P + x) + 1];
        const float pr = ar * br - ai * bi;
        const float pi = ar * bi + ai * br;
        const float lp = expf(-(float)((fx * fx + fy * fy) / (2.0 * 0.20 * 0.20)));
        work_r[2 * ((size_t)y * P + x)] = pr * lp;
        work_r[2 * ((size_t)y * P + x) + 1] = pi * lp;
      }
    }
    if(_fft2d(work_r, P, Q, 1))
    {
      int lpx = 0, lpy = 0;
      double lbv = -1e30;
      for(int y = 0; y < Q; y++)
        for(int x = 0; x < P; x++)
        {
          const double v = work_r[2 * ((size_t)y * P + x)];
          if(v > lbv) { lbv = v; lpx = x; lpy = y; }
        }
      const int dxs[2] = { lpx, lpx - P };
      const int dys[2] = { lpy, lpy - Q };
      for(int ax = 0; ax < 2; ax++)
        for(int ay = 0; ay < 2; ay++)
        {
          const double ncc = _compute_ncc(li, wi, hi, lj, valid_j, wj, hj,
                                          dxs[ax], dys[ay], 250000);
          if(ncc > best_ncc)
          {
            best_ncc = ncc;
            *out_dx = dxs[ax];
            *out_dy = dys[ay];
          }
        }
    }
  }

  return best_ncc;
}

/* Parabolic subpixel offset in [-0.5, 0.5] from f(-1), f(0), f(+1). */
static double _parabolic_peak(const double fm, const double f0, const double fp)
{
  const double denom = 2.0 * (fm - 2.0 * f0 + fp);
  if(fabs(denom) < 1e-12 || (fm - 2.0 * f0 + fp) >= 0.0) return 0.0;
  return _clampd((fm - fp) / denom, -0.5, 0.5);
}

static double _fine_search_shift(const float *li,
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
                                 double *out_dy)
{
  const int span = 2 * rad + 1;
  double *grid = (double *)malloc((size_t)span * span * sizeof(double));
  if(!grid) return -1.0;

  double best = -1.0;
  int bx = 0, by = 0;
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
    bx = 0; by = 0;
    for(int oy = -rad; oy <= rad; oy++)
    {
      for(int ox = -rad; ox <= rad; ox++)
      {
        const double v = use_fixed
          ? _compute_ncc_window(li, wi, hi, lj, valid_j, wj, hj,
                                cur_cx + ox, cur_cy + oy, x0, y0, x1, y1, 1000000)
          : _compute_ncc(li, wi, hi, lj, valid_j, wj, hj,
                         cur_cx + ox, cur_cy + oy, 1000000);
        grid[(oy + rad) * span + (ox + rad)] = v;
        if(v > best)
        {
          best = v;
          bx = ox;
          by = oy;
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
  free(grid);
  return best + sub_boost;
}

/* --------------------------------------------------------------------------
 * Pairwise Link & Global Optimization
 * -------------------------------------------------------------------------- */
typedef struct _stitch_link_t
{
  int i, j;         /* tile indices (0 <= i < j < n) */
  double theta_ij;  /* radians: R(theta_ij) * x_j + t_ij = x_i */
  double tx_ij;
  double ty_ij;
  double ncc;
  int active;
} _stitch_link_t;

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
  double *x = (double *)calloc((size_t)m, sizeof(double));
  if(!A || !b || !x)
  {
    free(A); free(b); free(x);
    return 0;
  }

  for(int l = 0; l < num_links; l++)
  {
    if(!links[l].active) continue;
    const int u = links[l].i;
    const int v = links[l].j;
    const double w = links[l].ncc * links[l].ncc;
    const double target = links[l].theta_ij; /* theta_j - theta_i = +theta_ij */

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

  const int ok = _solve_linear(m, A, b, x);
  if(ok)
  {
    for(int i = 0; i < n; i++)
      theta_out[i] = (i == ref) ? 0.0 : x[map[i]];
  }
  free(A);
  free(b);
  free(x);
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
    free(Ax); free(bx); free(Ay); free(by); free(xx); free(xy);
    return 0;
  }

  for(int l = 0; l < num_links; l++)
  {
    if(!links[l].active) continue;
    const int u = links[l].i;
    const int v = links[l].j;
    const double w = links[l].ncc * links[l].ncc;

    /* T_j - T_i = R(theta_i) * t_ij */
    const double ci = cos(theta[u]);
    const double si = sin(theta[u]);
    const double rx = ci * links[l].tx_ij - si * links[l].ty_ij;
    const double ry = si * links[l].tx_ij + ci * links[l].ty_ij;

    const int mu = map[u];
    const int mv = map[v];
    if(mu >= 0 && mv >= 0)
    {
      Ax[mu * m + mu] += w; Ax[mv * m + mv] += w; Ax[mu * m + mv] -= w; Ax[mv * m + mu] -= w;
      Ay[mu * m + mu] += w; Ay[mv * m + mv] += w; Ay[mu * m + mv] -= w; Ay[mv * m + mu] -= w;
      bx[mu] -= w * rx; bx[mv] += w * rx;
      by[mu] -= w * ry; by[mv] += w * ry;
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
  free(Ax); free(bx); free(Ay); free(by); free(xx); free(xy);
  return okx && oky;
}

/* --------------------------------------------------------------------------
 * Gain compensation (Brown & Lowe 2007)
 * -------------------------------------------------------------------------- */
static void _compute_gains(const _proxy_tile_t *px,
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

    /* Map fine pixels of u into fine pixels of v */
    const double cu = cos(xf[u].theta), su = sin(xf[u].theta);
    const double cv = cos(xf[v].theta), sv = sin(xf[v].theta);
    const double inv_sf = 1.0 / (double)sf;

    const int fw_u = px[u].fw, fh_u = px[u].fh;
    const int fw_v = px[v].fw, fh_v = px[v].fh;
    const int step = (fw_u * fh_u > 2000000) ? 2 : 1;

    for(int yu = 0; yu < fh_u; yu += step)
    {
      const double y_full = ((double)yu + 0.5) * (double)sf;
      for(int xu = 0; xu < fw_u; xu += step)
      {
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

        const float *pu = px[u].frgb + ((size_t)yu * fw_u + xu) * 3;
        const float *pv = px[v].frgb + ((size_t)yfv * fw_v + xfv) * 3;
        if(pu[0] <= 0.003f || pu[0] >= 0.97f || pu[1] <= 0.003f || pu[1] >= 0.97f
           || pu[2] <= 0.003f || pu[2] >= 0.97f)
          continue;
        if(pv[0] <= 0.003f || pv[0] >= 0.97f || pv[1] <= 0.003f || pv[1] >= 0.97f
           || pv[2] <= 0.003f || pv[2] >= 0.97f)
          continue;

        for(int c = 0; c < 3; c++)
        {
          sum_i[l][c] += pu[c];
          sum_j[l][c] += pv[c];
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
      free(A); free(b); free(g);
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
      const int maxcnt = (px[u].fw * px[u].fh < px[v].fw * px[v].fh)
        ? (px[u].fw * px[u].fh) : (px[v].fw * px[v].fh);
      const double N = (double)cnts[l] / (double)(maxcnt > 0 ? maxcnt : 1);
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
        xf[i].gain[ch] = _clampd(g[i] * inv_ref, 0.6, 1.6);
    }

    free(A); free(b); free(g);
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
    if(!t[i].rgb || t[i].width < 16 || t[i].height < 16) return 2;
    if(t[i].width > max_dim) max_dim = t[i].width;
    if(t[i].height > max_dim) max_dim = t[i].height;
  }

  const int sc = (max_dim + 1023) / 1024 > 1 ? (max_dim + 1023) / 1024 : 1;
  const int sf = (max_dim + 4095) / 4096 > 1 ? (max_dim + 4095) / 4096 : 1;

  _proxy_tile_t *px = (_proxy_tile_t *)calloc((size_t)n, sizeof(_proxy_tile_t));
  if(!px) return 3;

  for(int i = 0; i < n; i++)
  {
    if(cc && cc(user)) { _free_proxies(px, n); return 1; }
    _build_box_proxy(&t[i], sc, 0, &px[i].cw, &px[i].ch, &px[i].cluma, NULL);
    _build_box_proxy(&t[i], sf, 1, &px[i].fw, &px[i].fh, &px[i].fluma, &px[i].frgb);
    if(!px[i].cluma || !px[i].fluma || !px[i].frgb)
    {
      _free_proxies(px, n);
      return 3;
    }
    px[i].fluma_blur = _box_blur_3x3(px[i].fluma, px[i].fw, px[i].fh);
    if(!px[i].fluma_blur)
    {
      _free_proxies(px, n);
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
      if(cc && cc(user)) { _free_proxies(px, n); return 1; }
      pair_idx++;
      if(pc) pc(user, 0.1 + 0.7 * ((double)pair_idx / (double)total_pairs));

      const int max_cw = px[i].cw > px[j].cw ? px[i].cw : px[j].cw;
      const int max_ch = px[i].ch > px[j].ch ? px[i].ch : px[j].ch;
      const int P = _next_pow2(max_cw, 2048);
      const int Q = _next_pow2(max_ch, 2048);
      const size_t pq = (size_t)P * Q;

      float *Fi = (float *)malloc(pq * 2 * sizeof(float));
      float *work_j = (float *)malloc(pq * 2 * sizeof(float));
      float *work_r = (float *)malloc(pq * 2 * sizeof(float));
      if(!Fi || !work_j || !work_r)
      {
        free(Fi); free(work_j); free(work_r);
        _free_proxies(px, n);
        return 3;
      }

      _fill_fft_input(px[i].cluma, NULL, px[i].cw, px[i].ch, P, Q, Fi);
      if(!_fft2d(Fi, P, Q, 0))
      {
        free(Fi); free(work_j); free(work_r);
        _free_proxies(px, n);
        return 3;
      }

      double best_theta_deg = 0.0;
      int best_cdx = 0, best_cdy = 0;
      double best_ncc = _phase_correlate_pair(Fi, px[i].cluma, px[i].cw, px[i].ch,
                                              px[j].cluma, NULL, px[j].cw, px[j].ch,
                                              P, Q, work_j, work_r, &best_cdx, &best_cdy);

      if(opts.allow_rotation)
      {
        const size_t jsz = (size_t)px[j].cw * px[j].ch;
        float *rot_j = (float *)malloc(jsz * sizeof(float));
        unsigned char *val_j = (unsigned char *)malloc(jsz);
        if(!rot_j || !val_j)
        {
          free(rot_j); free(val_j);
          free(Fi); free(work_j); free(work_r);
          _free_proxies(px, n);
          return 3;
        }

        const double max_deg = (double)opts.max_rotation_deg;
        for(double deg = -max_deg; deg <= max_deg + 1e-6; deg += 0.5)
        {
          if(fabs(deg) < 1e-6) continue;
          _rotate_luma(px[j].cluma, px[j].cw, px[j].ch, deg * M_PI / 180.0, rot_j, val_j);
          int dx_t = 0, dy_t = 0;
          const double ncc_t = _phase_correlate_pair(Fi, px[i].cluma, px[i].cw, px[i].ch,
                                                     rot_j, val_j, px[j].cw, px[j].ch,
                                                     P, Q, work_j, work_r, &dx_t, &dy_t);
          if(ncc_t > best_ncc)
          {
            best_ncc = ncc_t;
            best_theta_deg = deg;
            best_cdx = dx_t;
            best_cdy = dy_t;
          }
        }

        /* Refine angle around best_theta_deg with 0.1 deg steps */
        const double center_deg = best_theta_deg;
        for(double deg = center_deg - 0.4; deg <= center_deg + 0.41; deg += 0.1)
        {
          if(fabs(deg - center_deg) < 1e-6 || fabs(deg) > max_deg + 1e-6) continue;
          _rotate_luma(px[j].cluma, px[j].cw, px[j].ch, deg * M_PI / 180.0, rot_j, val_j);
          int dx_t = 0, dy_t = 0;
          const double ncc_t = _phase_correlate_pair(Fi, px[i].cluma, px[i].cw, px[i].ch,
                                                     rot_j, val_j, px[j].cw, px[j].ch,
                                                     P, Q, work_j, work_r, &dx_t, &dy_t);
          if(ncc_t > best_ncc)
          {
            best_ncc = ncc_t;
            best_theta_deg = deg;
            best_cdx = dx_t;
            best_cdy = dy_t;
          }
        }

        free(rot_j);
        free(val_j);
      }

      free(Fi);
      free(work_j);
      free(work_r);

      if(best_ncc < 0.20) continue;

      /* Fine-level refinement */
      const double ratio = (double)sc / (double)sf;
      const int fdx_guess = (int)llround((double)best_cdx * ratio);
      const int fdy_guess = (int)llround((double)best_cdy * ratio);
      const int frad = (int)ceil(ratio) + 2;

      double fine_dx = (double)fdx_guess, fine_dy = (double)fdy_guess;
      double fine_ncc = best_ncc;
      double fine_theta_deg = best_theta_deg;

      if(!opts.allow_rotation || fabs(best_theta_deg) < 1e-6)
      {
        fine_ncc = _fine_search_shift(px[i].fluma_blur, px[i].fw, px[i].fh,
                                      px[j].fluma_blur, NULL, px[j].fw, px[j].fh,
                                      fdx_guess, fdy_guess, frad, &fine_dx, &fine_dy);
      }

      if(opts.allow_rotation)
      {
        const size_t fjsz = (size_t)px[j].fw * px[j].fh;
        float *frot = (float *)malloc(fjsz * sizeof(float));
        unsigned char *fval = (unsigned char *)malloc(fjsz);
        if(!frot || !fval)
        {
          free(frot); free(fval);
          _free_proxies(px, n);
          return 3;
        }

        const double base_deg = best_theta_deg;
        static const double offs[9] = { -0.20, -0.15, -0.10, -0.05, 0.0, 0.05, 0.10, 0.15, 0.20 };
        double scores[9];
        double dxs[9], dys[9];
        int best_k = 4;

        for(int k = 0; k < 9; k++)
        {
          const double deg = base_deg + offs[k];
          _rotate_luma(px[j].fluma_blur, px[j].fw, px[j].fh, deg * M_PI / 180.0, frot, fval);
          const int rad_k = (k == 4) ? frad : 2;
          const int gx = (k == 4) ? fdx_guess : (int)llround(dxs[4]);
          const int gy = (k == 4) ? fdy_guess : (int)llround(dys[4]);
          /* evaluate k=4 first if needed; do simple loop ordering below */
          (void)rad_k; (void)gx; (void)gy;
          scores[k] = _fine_search_shift(px[i].fluma_blur, px[i].fw, px[i].fh,
                                         frot, fval, px[j].fw, px[j].fh,
                                         fdx_guess, fdy_guess, frad, &dxs[k], &dys[k]);
          if(scores[k] > fine_ncc)
          {
            fine_ncc = scores[k];
            best_k = k;
            fine_dx = dxs[k];
            fine_dy = dys[k];
            fine_theta_deg = deg;
          }
        }

        if(best_k > 0 && best_k < 8)
        {
          const double sub_th = _parabolic_peak(scores[best_k - 1], scores[best_k], scores[best_k + 1]);
          const double cand_deg = base_deg + offs[best_k] + sub_th * 0.05;
          double cand_dx = fine_dx, cand_dy = fine_dy;
          _rotate_luma(px[j].fluma_blur, px[j].fw, px[j].fh, cand_deg * M_PI / 180.0, frot, fval);
          const double cand_ncc = _fine_search_shift(px[i].fluma_blur, px[i].fw, px[i].fh,
                                                     frot, fval, px[j].fw, px[j].fh,
                                                     (int)llround(fine_dx), (int)llround(fine_dy),
                                                     1, &cand_dx, &cand_dy);
          if(cand_ncc > fine_ncc)
          {
            fine_ncc = cand_ncc;
            fine_theta_deg = cand_deg;
            fine_dx = cand_dx;
            fine_dy = cand_dy;
          }
        }

        free(frot);
        free(fval);
      }

      if(fine_ncc >= 0.30)
      {
        const double th = fine_theta_deg * M_PI / 180.0;
        const double cth = cos(th), sth = sin(th);
        const double cxj = 0.5 * (double)(t[j].width - 1);
        const double cyj = 0.5 * (double)(t[j].height - 1);
        const double dfx = fine_dx * (double)sf;
        const double dfy = fine_dy * (double)sf;

        links[num_links].i = i;
        links[num_links].j = j;
        links[num_links].theta_ij = th;
        links[num_links].tx_ij = cxj - (cth * cxj - sth * cyj) + dfx;
        links[num_links].ty_ij = cyj - (sth * cxj + cth * cyj) + dfy;
        links[num_links].ncc = fine_ncc;
        links[num_links].active = 1;
        num_links++;
      }
    }
  }

  /* Pick reference tile with largest sum of link NCC */
  double ncc_sum[STITCH_MAX_TILES] = { 0.0 };
  for(int l = 0; l < num_links; l++)
  {
    ncc_sum[links[l].i] += links[l].ncc;
    ncc_sum[links[l].j] += links[l].ncc;
  }
  int ref = 0;
  for(int i = 1; i < n; i++)
    if(ncc_sum[i] > ncc_sum[ref]) ref = i;

  int unreach = -1;
  if(!_is_connected(n, links, num_links, ref, &unreach))
  {
    if(failed_tile) *failed_tile = unreach >= 0 ? unreach : 0;
    _free_proxies(px, n);
    return 2;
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
      _free_proxies(px, n);
      return 2;
    }

    int worst_l = -1;
    double worst_e = 0.0;
    for(int l = 0; l < num_links; l++)
    {
      if(!links[l].active) continue;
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
        /* Only drop if graph remains connected */
        _stitch_link_t tmp_active = links[l];
        (void)tmp_active;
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
    _compute_gains(px, n, sf, links, num_links, ref, xf_out);

  if(ref_out) *ref_out = ref;
  if(pc) pc(user, 1.0);
  _free_proxies(px, n);
  return 0;
}

/* --------------------------------------------------------------------------
 * Canvas bounds & Composition with DP minimum-error seam + Catmull-Rom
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
    const double c = cos(xf[i].theta), s = sin(xf[i].theta);
    const double xs[2] = { 0.0, (double)(t[i].width - 1) };
    const double ys[2] = { 0.0, (double)(t[i].height - 1) };
    for(int a = 0; a < 2; a++)
    {
      for(int b = 0; b < 2; b++)
      {
        const double px = c * xs[a] - s * ys[b] + xf[i].tx;
        const double py = s * xs[a] + c * ys[b] + xf[i].ty;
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

static inline double _smoothstep(const double t)
{
  const double u = _clampd(t, 0.0, 1.0);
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
      acc[0] += wv * p[0];
      acc[1] += wv * p[1];
      acc[2] += wv * p[2];
    }
  }
  out[0] = (float)acc[0];
  out[1] = (float)acc[1];
  out[2] = (float)acc[2];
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

  float *canvas = (float *)malloc((size_t)cw * ch * 3 * sizeof(float));
  if(!canvas) return 3;

  /* Precompute shifted transforms so min corner is (0,0) */
  double shift_tx[STITCH_MAX_TILES], shift_ty[STITCH_MAX_TILES];
  double cos_t[STITCH_MAX_TILES], sin_t[STITCH_MAX_TILES];
  double center_cx[STITCH_MAX_TILES], center_cy[STITCH_MAX_TILES];

  int max_dim = 1;
  for(int i = 0; i < n; i++)
  {
    if(t[i].width > max_dim) max_dim = t[i].width;
    if(t[i].height > max_dim) max_dim = t[i].height;
    cos_t[i] = cos(xf[i].theta);
    sin_t[i] = sin(xf[i].theta);
    shift_tx[i] = xf[i].tx - minx;
    shift_ty[i] = xf[i].ty - miny;
    const double mx = 0.5 * (double)(t[i].width - 1);
    const double my = 0.5 * (double)(t[i].height - 1);
    center_cx[i] = cos_t[i] * mx - sin_t[i] * my + shift_tx[i];
    center_cy[i] = sin_t[i] * mx + cos_t[i] * my + shift_ty[i];
  }

  /* Build fine 3ch proxies for DP seam finding */
  const int sf = (max_dim + 4095) / 4096 > 1 ? (max_dim + 4095) / 4096 : 1;
  _proxy_tile_t *px = (_proxy_tile_t *)calloc((size_t)n, sizeof(_proxy_tile_t));
  if(!px) { free(canvas); return 3; }

  for(int i = 0; i < n; i++)
  {
    _build_box_proxy(&t[i], sf, 1, &px[i].fw, &px[i].fh, &px[i].fluma, &px[i].frgb);
    if(!px[i].fluma || !px[i].frgb)
    {
      _free_proxies(px, n);
      free(canvas);
      return 3;
    }
  }

  /* Tile bounding boxes in full-res canvas coordinates */
  double bminx[STITCH_MAX_TILES], bminy[STITCH_MAX_TILES];
  double bmaxx[STITCH_MAX_TILES], bmaxy[STITCH_MAX_TILES];
  for(int i = 0; i < n; i++)
  {
    bminx[i] = bminy[i] = 1e30;
    bmaxx[i] = bmaxy[i] = -1e30;
    const double xs[2] = { 0.0, (double)(t[i].width - 1) };
    const double ys[2] = { 0.0, (double)(t[i].height - 1) };
    for(int a = 0; a < 2; a++)
      for(int b = 0; b < 2; b++)
      {
        const double x = cos_t[i] * xs[a] - sin_t[i] * ys[b] + shift_tx[i];
        const double y = sin_t[i] * xs[a] + cos_t[i] * ys[b] + shift_ty[i];
        if(x < bminx[i]) bminx[i] = x;
        if(x > bmaxx[i]) bmaxx[i] = x;
        if(y < bminy[i]) bminy[i] = y;
        if(y > bmaxy[i]) bmaxy[i] = y;
      }
  }

  /* Compute minimum-error DP seams for overlapping tile pairs */
  _stitch_seam_t *seams = (_stitch_seam_t *)calloc(STITCH_MAX_LINKS, sizeof(_stitch_seam_t));
  int num_seams = 0;
  if(!seams)
  {
    _free_proxies(px, n);
    free(canvas);
    return 3;
  }

  for(int i = 0; i < n; i++)
  {
    for(int j = i + 1; j < n; j++)
    {
      const double ox0 = bminx[i] > bminx[j] ? bminx[i] : bminx[j];
      const double oy0 = bminy[i] > bminy[j] ? bminy[i] : bminy[j];
      const double ox1 = bmaxx[i] < bmaxx[j] ? bmaxx[i] : bmaxx[j];
      const double oy1 = bmaxy[i] < bmaxy[j] ? bmaxy[i] : bmaxy[j];
      if(ox1 <= ox0 + 16.0 || oy1 <= oy0 + 16.0) continue;

      const double oarea = (ox1 - ox0) * (oy1 - oy0);
      const double ai = (double)t[i].width * (double)t[i].height;
      const double aj = (double)t[j].width * (double)t[j].height;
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
        free(dp); free(back); free(pos);
        continue;
      }

      const double inv_sf = 1.0 / (double)sf;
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
          if(xi >= 2.0 && xi <= (double)(t[i].width - 3)
             && yi >= 2.0 && yi <= (double)(t[i].height - 3)
             && xj >= 2.0 && xj <= (double)(t[j].width - 3)
             && yj >= 2.0 && yj <= (double)(t[j].height - 3))
          {
            const int pxi = _clampi((int)(xi * inv_sf), 0, px[i].fw - 1);
            const int pyi = _clampi((int)(yi * inv_sf), 0, px[i].fh - 1);
            const int pxj = _clampi((int)(xj * inv_sf), 0, px[j].fw - 1);
            const int pyj = _clampi((int)(yj * inv_sf), 0, px[j].fh - 1);
            const float *pi = px[i].frgb + ((size_t)pyi * px[i].fw + pxi) * 3;
            const float *pj = px[j].frgb + ((size_t)pyj * px[j].fw + pxj) * 3;
            double dc = 0.0;
            for(int c = 0; c < 3; c++)
              dc += fabs(xf[i].gain[c] * (double)pi[c] - xf[j].gain[c] * (double)pj[c]);
            cost = dc / 3.0;
            if(m_idx < 4 || m_idx >= M - 4) cost += 1e3;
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
            sum += pos[q];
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
      sm->feather = _clampd(0.15 * minor_full, 24.0, 400.0);
      sm->len = L;
      sm->step_scale = 1.0 / (double)sf;
      sm->pos = pos;
    }
  }

  _free_proxies(px, n);

  volatile int cancelled = 0;
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
  for(int y = 0; y < ch; y++)
  {
    if(cancelled) continue;
    if((y & 63) == 0)
    {
      if(cc && cc(user)) cancelled = 1;
#ifdef _OPENMP
      if(omp_get_thread_num() == 0 && pc)
        pc(user, (double)y / (double)ch);
#else
      if(pc) pc(user, (double)y / (double)ch);
#endif
    }

    for(int x = 0; x < cw; x++)
    {
      double tx_pt[STITCH_MAX_TILES], ty_pt[STITCH_MAX_TILES];
      int cov[STITCH_MAX_TILES];
      double w[STITCH_MAX_TILES];
      int any_cov = 0;
      double wsum = 0.0;

      for(int i = 0; i < n; i++)
      {
        const double dx = (double)x - shift_tx[i];
        const double dy = (double)y - shift_ty[i];
        const double sx = cos_t[i] * dx + sin_t[i] * dy;
        const double sy = -sin_t[i] * dx + cos_t[i] * dy;
        tx_pt[i] = sx;
        ty_pt[i] = sy;

        if(sx >= 1.0 && sx <= (double)(t[i].width - 2)
           && sy >= 1.0 && sy <= (double)(t[i].height - 2))
        {
          cov[i] = 1;
          any_cov = 1;
          double wi = 1.0;
          for(int s = 0; s < num_seams; s++)
          {
            const _stitch_seam_t *sm = &seams[s];
            if(sm->i != i && sm->j != i) continue;
            const double axis_v = sm->horiz ? (double)x : (double)y;
            if(axis_v < sm->axis0 || axis_v > sm->axis1) continue;
            const double cross_v = sm->horiz ? (double)y : (double)x;
            const int l_idx = _clampi((int)((axis_v - sm->axis0) * sm->step_scale), 0, sm->len - 1);
            const double seam_c = (double)sm->pos[l_idx];
            const double signed_d = (i == sm->low_tile) ? (seam_c - cross_v) : (cross_v - seam_c);
            wi *= _smoothstep(signed_d / sm->feather + 0.5);
          }
          w[i] = wi;
          wsum += wi;
        }
        else
        {
          cov[i] = 0;
          w[i] = 0.0;
        }
      }

      double out_c[3] = { 0.0, 0.0, 0.0 };
      if(any_cov && wsum >= 1e-6)
      {
        const double inv_w = 1.0 / wsum;
        for(int i = 0; i < n; i++)
        {
          if(w[i] <= 0.0) continue;
          float samp[3];
          _catmull_rom_sample(t[i].rgb, t[i].width, t[i].height, tx_pt[i], ty_pt[i], samp);
          const double ww = w[i] * inv_w;
          for(int c = 0; c < 3; c++)
            out_c[c] += ww * (double)samp[c] * xf[i].gain[c];
        }
      }
      else if(any_cov)
      {
        double fb_sum = 0.0;
        for(int i = 0; i < n; i++)
        {
          if(!cov[i]) continue;
          const double dx0 = tx_pt[i];
          const double dx1 = (double)(t[i].width - 1) - tx_pt[i];
          const double dy0 = ty_pt[i];
          const double dy1 = (double)(t[i].height - 1) - ty_pt[i];
          double md = dx0 < dx1 ? dx0 : dx1;
          if(dy0 < md) md = dy0;
          if(dy1 < md) md = dy1;
          w[i] = md > 1e-3 ? md : 1e-3;
          fb_sum += w[i];
        }
        const double inv_w = 1.0 / fb_sum;
        for(int i = 0; i < n; i++)
        {
          if(w[i] <= 0.0) continue;
          float samp[3];
          _catmull_rom_sample(t[i].rgb, t[i].width, t[i].height, tx_pt[i], ty_pt[i], samp);
          const double ww = w[i] * inv_w;
          for(int c = 0; c < 3; c++)
            out_c[c] += ww * (double)samp[c] * xf[i].gain[c];
        }
      }
      else
      {
        int best_i = 0;
        double best_d2 = 1e30;
        for(int i = 0; i < n; i++)
        {
          const double cx_clamp = _clampd(tx_pt[i], 0.0, (double)(t[i].width - 1));
          const double cy_clamp = _clampd(ty_pt[i], 0.0, (double)(t[i].height - 1));
          const double ddx = tx_pt[i] - cx_clamp;
          const double ddy = ty_pt[i] - cy_clamp;
          const double d2 = ddx * ddx + ddy * ddy;
          if(d2 < best_d2)
          {
            best_d2 = d2;
            best_i = i;
          }
        }
        float samp[3];
        _catmull_rom_sample(t[best_i].rgb, t[best_i].width, t[best_i].height,
                            tx_pt[best_i], ty_pt[best_i], samp);
        for(int c = 0; c < 3; c++)
          out_c[c] = (double)samp[c] * xf[best_i].gain[c];
      }

      float *dst = canvas + ((size_t)y * cw + x) * 3;
      dst[0] = (float)(out_c[0] > 0.0 ? out_c[0] : 0.0);
      dst[1] = (float)(out_c[1] > 0.0 ? out_c[1] : 0.0);
      dst[2] = (float)(out_c[2] > 0.0 ? out_c[2] : 0.0);
    }
  }

  _free_seams(seams, num_seams);

  if(cancelled)
  {
    free(canvas);
    return 1;
  }

  if(pc) pc(user, 1.0);
  *out = canvas;
  return 0;
}

/*
    This file is part of darktable,
    Copyright (C) 2020-2026 darktable developers.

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

#include "common.h"

static inline float _cineon_hd_base(const float u)
{
  if(u <= 0.0f) return 0.0f;
  const float uc = fmin(u, 2.2f);
  const float w = dtcl_pow(uc, 3.55f) + 0.038f * uc;
  return (1.6936416f * w) / (w + 0.720f);
}

kernel void
negadoctor(read_only image2d_t in, write_only image2d_t out, int width, int height,
           const float4 Dmin, const float4 wb_high, const float4 offset,
           const float4 mat_r0, const float4 mat_r1, const float4 mat_r2,
           const float exposure, const float black, const float gamma,
           const float soft_clip, const float soft_clip_comp,
           const float red_tail_eps, const float _reserved0,
           const float highlight_desat, const int engine, const int is_color)
{
  const unsigned int x = get_global_id(0);
  const unsigned int y = get_global_id(1);

  if(x >= width || y >= height) return;

  const float4 i = readpixel(in, x, y);
  float4 clamped;
  if(is_color == 0)
  {
    const float Y_in = fmax(0.2126f * i.x + 0.7152f * i.y + 0.0722f * i.z, 2.3283064365386963e-10f);
    clamped = (float4)(Y_in, Y_in, Y_in, fmax(i.w, 2.3283064365386963e-10f));
  }
  else
  {
    clamped = fmax(i, (float4)2.3283064365386963e-10f);
  }

  float4 ratio = Dmin / clamped;
  if(is_color != 0 && red_tail_eps > 0.0f)
  {
    const float tR = clamped.x / fmax(Dmin.x, 1e-5f);
    if(tR < 1.0f)
    {
      const float om = 1.0f - tR;
      const float pull = (red_tail_eps * om * om) / (tR + 0.035f);
      ratio.x /= fmax(0.35f, 1.0f - pull);
    }
  }

  const float4 d_raw = dtcl_log10(ratio);
  const float4 d_corr = (float4)(
    d_raw.x * mat_r0.x + d_raw.y * mat_r0.y + d_raw.z * mat_r0.z,
    d_raw.x * mat_r1.x + d_raw.y * mat_r1.y + d_raw.z * mat_r1.z,
    d_raw.x * mat_r2.x + d_raw.y * mat_r2.y + d_raw.z * mat_r2.z,
    d_raw.w);

  float4 o;
  if(engine != 0)
  {
    float4 u = wb_high * d_corr - offset;
    if(black < 0.0f) u = fmax(u + (float4)(0.22f * black), (float4)0.0f);
    float4 L = (float4)(_cineon_hd_base(u.x), _cineon_hd_base(u.y), _cineon_hd_base(u.z), 0.0f);
    L = (float4)0.200f * dtcl_pow(fmax(L * 5.0f, (float4)0.0f), gamma);
    if(black > 0.0f)
      L = L * ((float4)1.0f + (float4)(1.8f * black) * fmax((float4)1.0f - L, (float4)0.0f));
    o = fmax(L * exposure, (float4)0.0f);
  }
  else
  {
    o = -wb_high * d_corr + offset;
    o = -((float4)exposure * dtcl_exp10(o) + (float4)black);
    o = dtcl_pow(fmax(o, (float4)0.0f), gamma);
  }

  const float scc = fmax(soft_clip_comp, 1e-4f);
  const float4 comp_ch = (o > (float4)soft_clip)
    ? soft_clip + ((float4)1.0f - dtcl_exp(-(o - (float4)soft_clip) / (float4)scc)) * (float4)scc
    : o;

  if(engine != 0)
  {
    const float peak = fmax(o.x, fmax(o.y, o.z));
    float4 comp_norm = o;
    if(peak > soft_clip)
    {
      const float peak_c = soft_clip + (1.0f - dtcl_exp(-(peak - soft_clip) / scc)) * scc;
      comp_norm = o * (peak_c / fmax(peak, 1e-6f));
    }
    o = 0.65f * comp_norm + 0.35f * comp_ch;
  }
  else
  {
    o = comp_ch;
  }

  if(is_color != 0 && highlight_desat > 0.0f)
  {
    const float scc_hi = fmax(soft_clip_comp, 1e-4f);
    const float Y = 0.2126f * o.x + 0.7152f * o.y + 0.0722f * o.z;
    const float hi_start = (engine != 0) ? 0.45f : (0.62f * soft_clip);
    if(Y > hi_start)
    {
      const float hi_end = (engine != 0) ? 0.93f : (soft_clip + 0.72f * scc_hi);
      const float hi_span = fmax(hi_end - hi_start, 1e-4f);
      const float uh = clamp((Y - hi_start) / hi_span, 0.0f, 1.0f);
      const float t = uh * uh * (3.0f - 2.0f * uh) * highlight_desat;
      o.x = (1.0f - t) * o.x + t * Y;
      o.y = (1.0f - t) * o.y + t * Y;
      o.z = (1.0f - t) * o.z + t * Y;
    }
  }

  if(is_color == 0)
  {
    o.y = o.x;
    o.z = o.x;
  }

  o.w = i.w;
  write_imagef(out, (int2)(x, y), o);
}

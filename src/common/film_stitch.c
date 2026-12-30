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

#include "common/film_stitch.h"
#include "common/film_stitch_core.h"

#include "common/collection.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/exif.h"
#include "common/file_location.h"
#include "common/film.h"
#include "common/grouping.h"
#include "common/history.h"
#include "common/image.h"
#include "common/image_cache.h"
#include "common/iop_order.h"
#include "common/mipmap_cache.h"
#include "common/selection.h"
#include "control/control.h"
#include "control/jobs.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/pixelpipe_hb.h"
#include "imageio/imageio_dng.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <math.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tiffio.h>

typedef struct _stitch_disk_tile_t
{
  FILE *fp;
  char *path;
  int width;
  int height;
} _stitch_disk_tile_t;

static inline int _stitch_fseek64(FILE *fp, const uint64_t off)
{
#ifdef _WIN32
  return _fseeki64(fp, (__int64)off, SEEK_SET);
#else
  return fseeko(fp, (off_t)off, SEEK_SET);
#endif
}

static int _disk_read_rows(void *ctx, int y0, int num_rows, float *dst)
{
  const _stitch_disk_tile_t *dt = (const _stitch_disk_tile_t *)ctx;
  if(!dt || !dt->fp || !dst || y0 < 0 || num_rows <= 0 || y0 + num_rows > dt->height)
    return 1;
  const uint64_t off = (uint64_t)y0 * (uint64_t)dt->width * 3ULL * (uint64_t)sizeof(float);
  if(_stitch_fseek64(dt->fp, off) != 0)
    return 1;
  const size_t nfloats = (size_t)num_rows * (size_t)dt->width * 3u;
  return (fread(dst, sizeof(float), nfloats, dt->fp) == nfloats) ? 0 : 1;
}

static int _disk_read_subrect(void *ctx, int x0, int y0, int sub_w, int sub_h, float *dst)
{
  const _stitch_disk_tile_t *dt = (const _stitch_disk_tile_t *)ctx;
  if(!dt || !dt->fp || !dst || x0 < 0 || y0 < 0 || sub_w <= 0 || sub_h <= 0
     || x0 + sub_w > dt->width || y0 + sub_h > dt->height)
    return 1;

  if(x0 == 0 && sub_w == dt->width)
    return _disk_read_rows(ctx, y0, sub_h, dst);

  const size_t row_floats = (size_t)sub_w * 3u;
  for(int dy = 0; dy < sub_h; dy++)
  {
    const uint64_t off = ((uint64_t)(y0 + dy) * (uint64_t)dt->width + (uint64_t)x0)
                         * 3ULL * (uint64_t)sizeof(float);
    if(_stitch_fseek64(dt->fp, off) != 0)
      return 1;
    if(fread(dst + (size_t)dy * row_floats, sizeof(float), row_floats, dt->fp) != row_floats)
      return 1;
  }
  return 0;
}

static void _disk_tile_cleanup(_stitch_disk_tile_t *dt)
{
  if(!dt) return;
  if(dt->fp)
  {
    fclose(dt->fp);
    dt->fp = NULL;
  }
  if(dt->path)
  {
    g_unlink(dt->path);
    g_free(dt->path);
    dt->path = NULL;
  }
  dt->width = 0;
  dt->height = 0;
}

#define STITCH_MAX_TILES 12

typedef struct _stitch_meta_t
{
  dt_imgid_t id;
  dt_filmid_t film_id;
  char *filename;
  char *maker;
  char *model;
  gboolean is_raw;
  int est_w;
  int est_h;
} _stitch_meta_t;

static void _stitch_meta_free(gpointer data)
{
  _stitch_meta_t *m = (_stitch_meta_t *)data;
  if(!m) return;
  g_free(m->filename);
  g_free(m->maker);
  g_free(m->model);
  g_free(m);
}

static gint _cmp_stitch_meta(gconstpointer a, gconstpointer b)
{
  const _stitch_meta_t *ma = (const _stitch_meta_t *)a;
  const _stitch_meta_t *mb = (const _stitch_meta_t *)b;
  const int fc = g_strcmp0(ma->filename, mb->filename);
  if(fc != 0) return fc;
  return (ma->id < mb->id) ? -1 : (ma->id > mb->id ? 1 : 0);
}

gboolean dt_film_stitch_validate(GList **imgs, gchar **err_msg)
{
  if(!imgs) return FALSE;
  if(err_msg) *err_msg = NULL;

  GList *filtered = NULL;
  for(GList *l = *imgs; l; l = g_list_next(l))
  {
    const dt_imgid_t id = GPOINTER_TO_INT(l->data);
    if(!dt_is_valid_imgid(id)) continue;
    if(dt_grouping_is_strip_overview(id)) continue;
    filtered = g_list_prepend(filtered, l->data);
  }
  g_list_free(*imgs);
  *imgs = NULL;

  const guint cnt = g_list_length(filtered);
  if(cnt < 2)
  {
    g_list_free(filtered);
    if(err_msg) *err_msg = g_strdup(_("select at least two scans to stitch"));
    return FALSE;
  }
  if(cnt > STITCH_MAX_TILES)
  {
    g_list_free(filtered);
    if(err_msg) *err_msg = g_strdup(_("at most 12 scans can be stitched at once"));
    return FALSE;
  }

  GList *metas = NULL;
  for(GList *l = filtered; l; l = g_list_next(l))
  {
    const dt_imgid_t id = GPOINTER_TO_INT(l->data);
    const dt_image_t *im = dt_image_cache_get(id, 'r');
    if(!im) continue;
    _stitch_meta_t *m = g_malloc0(sizeof(_stitch_meta_t));
    m->id = id;
    m->film_id = im->film_id;
    m->filename = g_strdup(im->filename);
    m->maker = g_strdup(im->camera_maker);
    m->model = g_strdup(im->camera_model);
    m->is_raw = dt_image_is_raw(im);
    m->est_w = im->width > 0 ? im->width : im->p_width;
    m->est_h = im->height > 0 ? im->height : im->p_height;
    dt_image_cache_read_release(im);
    metas = g_list_prepend(metas, m);
  }
  g_list_free(filtered);

  metas = g_list_sort(metas, _cmp_stitch_meta);

  const _stitch_meta_t *first = (const _stitch_meta_t *)metas->data;
  for(GList *l = metas; l; l = g_list_next(l))
  {
    const _stitch_meta_t *m = (const _stitch_meta_t *)l->data;
    if(m->is_raw != first->is_raw)
    {
      g_list_free_full(metas, _stitch_meta_free);
      if(err_msg)
        *err_msg = g_strdup(_("all scans must come from the same scanner or camera and file type"));
      return FALSE;
    }
    if(first->is_raw
       && (g_strcmp0(m->maker, first->maker) != 0 || g_strcmp0(m->model, first->model) != 0))
    {
      g_list_free_full(metas, _stitch_meta_free);
      if(err_msg)
        *err_msg = g_strdup(_("all scans must come from the same scanner or camera and file type"));
      return FALSE;
    }
  }

  for(GList *la = metas; la; la = g_list_next(la))
  {
    const _stitch_meta_t *ma = (const _stitch_meta_t *)la->data;
    for(GList *lb = g_list_next(la); lb; lb = g_list_next(lb))
    {
      const _stitch_meta_t *mb = (const _stitch_meta_t *)lb->data;
      if(ma->film_id == mb->film_id && g_strcmp0(ma->filename, mb->filename) == 0)
      {
        g_list_free_full(metas, _stitch_meta_free);
        if(err_msg)
          *err_msg = g_strdup(_("copies or split frames of the same file cannot be stitched"));
        return FALSE;
      }
    }
  }

  GList *sorted_ids = NULL;
  for(GList *l = metas; l; l = g_list_next(l))
  {
    const _stitch_meta_t *m = (const _stitch_meta_t *)l->data;
    sorted_ids = g_list_prepend(sorted_ids, GINT_TO_POINTER(m->id));
  }
  *imgs = g_list_reverse(sorted_ids);
  g_list_free_full(metas, _stitch_meta_free);
  return TRUE;
}

typedef struct _stitch_cb_ctx_t
{
  struct _dt_job_t *job;
  double base;
  double span;
} _stitch_cb_ctx_t;

static int _stitch_cancel_cb(void *user)
{
  const _stitch_cb_ctx_t *ctx = (const _stitch_cb_ctx_t *)user;
  if(!ctx || !ctx->job) return 0;
  return (dt_control_job_get_state(ctx->job) == DT_JOB_STATE_CANCELLED) ? 1 : 0;
}

static void _stitch_progress_cb(void *user, double frac)
{
  const _stitch_cb_ctx_t *ctx = (const _stitch_cb_ctx_t *)user;
  if(!ctx || !ctx->job) return;
  const double v = CLAMP(ctx->base + ctx->span * frac, 0.0, 1.0);
  dt_control_job_set_progress(ctx->job, v);
}

static float _read_tile_dpi(const char *path)
{
  if(!path || !path[0]) return 0.0f;

  TIFFErrorHandler old_w = TIFFSetWarningHandler(NULL);
  TIFFErrorHandler old_e = TIFFSetErrorHandler(NULL);

#ifdef _WIN32
  wchar_t *wpath = g_utf8_to_utf16(path, -1, NULL, NULL, NULL);
  TIFF *tif = wpath ? TIFFOpenW(wpath, "r") : NULL;
  g_free(wpath);
#else
  TIFF *tif = TIFFOpen(path, "r");
#endif

  float xres = 0.0f;
  uint16_t unit = RESUNIT_INCH;
  if(tif)
  {
    float main_xres = 0.0f;
    uint16_t main_unit = RESUNIT_INCH;
    if(TIFFGetField(tif, TIFFTAG_XRESOLUTION, &main_xres) && main_xres > 0.0f)
    {
      xres = main_xres;
      if(TIFFGetField(tif, TIFFTAG_RESOLUTIONUNIT, &main_unit))
        unit = main_unit;
    }

    uint16_t nsub = 0;
    uint64_t *suboffs = NULL;
    if(TIFFGetField(tif, TIFFTAG_SUBIFD, &nsub, &suboffs) && nsub > 0 && suboffs)
    {
      if(TIFFSetSubDirectory(tif, suboffs[0]))
      {
        float sub_xres = 0.0f;
        uint16_t sub_unit = RESUNIT_INCH;
        if(TIFFGetField(tif, TIFFTAG_XRESOLUTION, &sub_xres) && sub_xres > 0.0f)
        {
          xres = sub_xres;
          unit = RESUNIT_INCH;
          if(TIFFGetField(tif, TIFFTAG_RESOLUTIONUNIT, &sub_unit))
            unit = sub_unit;
        }
      }
    }
    TIFFClose(tif);
  }

  TIFFSetWarningHandler(old_w);
  TIFFSetErrorHandler(old_e);

  if(xres > 0.0f && unit == RESUNIT_CENTIMETER)
    xres *= 2.54f;

  return (xres >= 50.0f && xres <= 20000.0f) ? xres : 0.0f;
}

static int _load_tile_source(const dt_imgid_t imgid,
                              const double scale,
                              const gboolean disk_backed,
                              float **out_rgb,
                              _stitch_disk_tile_t *out_disk,
                              int *out_w,
                              int *out_h)
{
  dt_develop_t dev;
  dt_dev_init(&dev, FALSE);
  dt_dev_load_image(&dev, imgid);

  dt_mipmap_buffer_t mbuf;
  dt_mipmap_cache_get(&mbuf, imgid, DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
  if(!mbuf.buf || !mbuf.width || !mbuf.height)
  {
    dt_mipmap_cache_release(&mbuf);
    dt_dev_cleanup(&dev);
    return 1;
  }

  const int iw = mbuf.width;
  const int ih = mbuf.height;

  dt_dev_pixelpipe_t pipe;
  if(!dt_dev_pixelpipe_init_export(&pipe, iw, ih, IMAGEIO_FLOAT, FALSE))
  {
    dt_mipmap_cache_release(&mbuf);
    dt_dev_cleanup(&dev);
    return 1;
  }

  dt_ioppr_resync_modules_order(&dev);
  dt_dev_pixelpipe_set_input(&pipe, &dev, (float *)mbuf.buf, iw, ih, mbuf.iscale);
  dt_dev_pixelpipe_create_nodes(&pipe, &dev);
  dt_dev_pixelpipe_synch_all(&pipe, &dev);

  if(!pipe.nodes)
  {
    dt_dev_pixelpipe_cleanup(&pipe);
    dt_mipmap_cache_release(&mbuf);
    dt_dev_cleanup(&dev);
    return 1;
  }

  gboolean flip_was_enabled = FALSE;
  dt_dev_pixelpipe_iop_t *flip_piece = NULL;
  for(GList *n = pipe.nodes; n; n = g_list_next(n))
  {
    dt_dev_pixelpipe_iop_t *piece = (dt_dev_pixelpipe_iop_t *)n->data;
    if(piece && piece->module && dt_iop_module_is(piece->module, "flip"))
    {
      flip_piece = piece;
      flip_was_enabled = piece->enabled;
      break;
    }
  }

  dt_dev_pixelpipe_disable_after(&pipe, "demosaic");
  for(GList *n = pipe.nodes; n; n = g_list_next(n))
  {
    dt_dev_pixelpipe_iop_t *piece = (dt_dev_pixelpipe_iop_t *)n->data;
    if(!piece || !piece->module) continue;
    if(dt_iop_module_is(piece->module, "temperature")
       || dt_iop_module_is(piece->module, "rawdenoise"))
      piece->enabled = FALSE;
  }
  if(flip_piece)
    flip_piece->enabled = flip_was_enabled;

  dt_dev_pixelpipe_get_dimensions(&pipe, &dev, iw, ih,
                                  &pipe.processed_width,
                                  &pipe.processed_height);
  const int pw = pipe.processed_width;
  const int ph = pipe.processed_height;

  dt_dev_pixelpipe_process_no_gamma(&pipe, &dev, 0, 0, pw, ph, 1.0f);

  if(!pipe.backbuf || !pipe.backbuf_width || !pipe.backbuf_height)
  {
    dt_dev_pixelpipe_cleanup(&pipe);
    dt_mipmap_cache_release(&mbuf);
    dt_dev_cleanup(&dev);
    return 1;
  }

  const int bw = pipe.backbuf_width;
  const int bh = pipe.backbuf_height;
  const float *rgba = (const float *)pipe.backbuf;

  if(scale >= 0.999)
  {
    if(!disk_backed)
    {
      float *rgb = (float *)malloc((size_t)bw * bh * 3 * sizeof(float));
      if(!rgb)
      {
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 3;
      }
      const size_t total = (size_t)bw * bh;
      for(size_t k = 0; k < total; k++)
      {
        rgb[3 * k] = rgba[4 * k];
        rgb[3 * k + 1] = rgba[4 * k + 1];
        rgb[3 * k + 2] = rgba[4 * k + 2];
      }
      *out_rgb = rgb;
      *out_w = bw;
      *out_h = bh;
    }
    else
    {
      char tmpdir[PATH_MAX] = { 0 };
      dt_loc_get_tmp_dir(tmpdir, sizeof(tmpdir));
      char *tpath = g_strdup_printf("%s" G_DIR_SEPARATOR_S "dt_stitch_%d_%llu.bin",
                                    tmpdir, (int)imgid,
                                    (unsigned long long)g_get_monotonic_time());
      FILE *fp = tpath ? g_fopen(tpath, "w+b") : NULL;
      const int strip_h = 64;
      float *strip = (float *)malloc((size_t)strip_h * (size_t)bw * 3u * sizeof(float));
      if(!fp || !strip)
      {
        free(strip);
        if(fp) fclose(fp);
        if(tpath) g_unlink(tpath);
        g_free(tpath);
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 3;
      }
      int io_ok = 1;
      for(int y0 = 0; y0 < bh && io_ok; y0 += strip_h)
      {
        const int nh = (y0 + strip_h <= bh) ? strip_h : (bh - y0);
        const size_t px_cnt = (size_t)nh * (size_t)bw;
        const float *src_p = rgba + (size_t)y0 * (size_t)bw * 4u;
        for(size_t k = 0; k < px_cnt; k++)
        {
          strip[3 * k] = src_p[4 * k];
          strip[3 * k + 1] = src_p[4 * k + 1];
          strip[3 * k + 2] = src_p[4 * k + 2];
        }
        if(fwrite(strip, sizeof(float), px_cnt * 3u, fp) != px_cnt * 3u)
          io_ok = 0;
      }
      free(strip);
      if(!io_ok || fflush(fp) != 0)
      {
        fclose(fp);
        g_unlink(tpath);
        g_free(tpath);
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 1;
      }
      out_disk->fp = fp;
      out_disk->path = tpath;
      out_disk->width = bw;
      out_disk->height = bh;
      *out_rgb = NULL;
      *out_w = bw;
      *out_h = bh;
    }
  }
  else
  {
    const int dw = MAX(16, (int)lround((double)bw * scale));
    const int dh = MAX(16, (int)lround((double)bh * scale));
    const double sx_ratio = (double)bw / (double)dw;
    const double sy_ratio = (double)bh / (double)dh;
    if(!disk_backed)
    {
      float *rgb = (float *)malloc((size_t)dw * dh * 3 * sizeof(float));
      if(!rgb)
      {
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 3;
      }
      DT_OMP_FOR()
      for(int y = 0; y < dh; y++)
      {
        const int sy0 = CLAMP((int)floor((double)y * sy_ratio), 0, bh - 1);
        const int sy1 = CLAMP((int)ceil((double)(y + 1) * sy_ratio), sy0 + 1, bh);
        for(int x = 0; x < dw; x++)
        {
          const int sx0 = CLAMP((int)floor((double)x * sx_ratio), 0, bw - 1);
          const int sx1 = CLAMP((int)ceil((double)(x + 1) * sx_ratio), sx0 + 1, bw);
          double acc[3] = { 0.0, 0.0, 0.0 };
          int cnt = 0;
          for(int sy = sy0; sy < sy1; sy++)
          {
            const float *row = rgba + ((size_t)sy * bw + sx0) * 4;
            for(int sx = sx0; sx < sx1; sx++)
            {
              acc[0] += row[0];
              acc[1] += row[1];
              acc[2] += row[2];
              row += 4;
              cnt++;
            }
          }
          const float inv = cnt > 0 ? 1.0f / (float)cnt : 0.0f;
          float *dst = rgb + ((size_t)y * dw + x) * 3;
          dst[0] = (float)acc[0] * inv;
          dst[1] = (float)acc[1] * inv;
          dst[2] = (float)acc[2] * inv;
        }
      }
      *out_rgb = rgb;
      *out_w = dw;
      *out_h = dh;
    }
    else
    {
      char tmpdir[PATH_MAX] = { 0 };
      dt_loc_get_tmp_dir(tmpdir, sizeof(tmpdir));
      char *tpath = g_strdup_printf("%s" G_DIR_SEPARATOR_S "dt_stitch_%d_%llu.bin",
                                    tmpdir, (int)imgid,
                                    (unsigned long long)g_get_monotonic_time());
      FILE *fp = tpath ? g_fopen(tpath, "w+b") : NULL;
      const int strip_h = 64;
      float *strip = (float *)malloc((size_t)strip_h * (size_t)dw * 3u * sizeof(float));
      if(!fp || !strip)
      {
        free(strip);
        if(fp) fclose(fp);
        if(tpath) g_unlink(tpath);
        g_free(tpath);
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 3;
      }
      int io_ok = 1;
      for(int y0 = 0; y0 < dh && io_ok; y0 += strip_h)
      {
        const int nh = (y0 + strip_h <= dh) ? strip_h : (dh - y0);
        DT_OMP_FOR()
        for(int dy = 0; dy < nh; dy++)
        {
          const int y = y0 + dy;
          const int sy0 = CLAMP((int)floor((double)y * sy_ratio), 0, bh - 1);
          const int sy1 = CLAMP((int)ceil((double)(y + 1) * sy_ratio), sy0 + 1, bh);
          for(int x = 0; x < dw; x++)
          {
            const int sx0 = CLAMP((int)floor((double)x * sx_ratio), 0, bw - 1);
            const int sx1 = CLAMP((int)ceil((double)(x + 1) * sx_ratio), sx0 + 1, bw);
            double acc[3] = { 0.0, 0.0, 0.0 };
            int cnt = 0;
            for(int sy = sy0; sy < sy1; sy++)
            {
              const float *row = rgba + ((size_t)sy * bw + sx0) * 4;
              for(int sx = sx0; sx < sx1; sx++)
              {
                acc[0] += row[0];
                acc[1] += row[1];
                acc[2] += row[2];
                row += 4;
                cnt++;
              }
            }
            const float inv = cnt > 0 ? 1.0f / (float)cnt : 0.0f;
            float *dst = strip + ((size_t)dy * dw + x) * 3;
            dst[0] = (float)acc[0] * inv;
            dst[1] = (float)acc[1] * inv;
            dst[2] = (float)acc[2] * inv;
          }
        }
        const size_t nfloats = (size_t)nh * (size_t)dw * 3u;
        if(fwrite(strip, sizeof(float), nfloats, fp) != nfloats)
          io_ok = 0;
      }
      free(strip);
      if(!io_ok || fflush(fp) != 0)
      {
        fclose(fp);
        g_unlink(tpath);
        g_free(tpath);
        dt_dev_pixelpipe_cleanup(&pipe);
        dt_mipmap_cache_release(&mbuf);
        dt_dev_cleanup(&dev);
        return 1;
      }
      out_disk->fp = fp;
      out_disk->path = tpath;
      out_disk->width = dw;
      out_disk->height = dh;
      *out_rgb = NULL;
      *out_w = dw;
      *out_h = dh;
    }
  }

  dt_dev_pixelpipe_cleanup(&pipe);
  dt_mipmap_cache_release(&mbuf);
  dt_dev_cleanup(&dev);
  dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_FULL);
  return 0;
}

typedef struct _tiff_stream_ctx_t
{
  TIFF *tif;
  uint16_t *row16;
  int w;
  int h;
  gboolean is_hdr;
} _tiff_stream_ctx_t;

static int _tiff_stream_write_band(void *wctx,
                                   int y0,
                                   int num_rows,
                                   const float *rgb_rows)
{
  _tiff_stream_ctx_t *t = (_tiff_stream_ctx_t *)wctx;
  if(!t || !t->tif || !rgb_rows) return 1;
  for(int dy = 0; dy < num_rows; dy++)
  {
    const int y = y0 + dy;
    if(y < 0 || y >= t->h) continue;
    const float *src = rgb_rows + (size_t)dy * (size_t)t->w * 3u;
    if(t->is_hdr)
    {
      if(TIFFWriteScanline(t->tif, (tdata_t)src, (uint32_t)y, 0) < 0)
        return 1;
    }
    else
    {
      const int nvals = t->w * 3;
      for(int k = 0; k < nvals; k++)
      {
        const float v = CLAMP(src[k], 0.0f, 1.0f);
        t->row16[k] = (uint16_t)lroundf(v * 65535.0f);
      }
      if(TIFFWriteScanline(t->tif, t->row16, (uint32_t)y, 0) < 0)
        return 1;
    }
  }
  return 0;
}

typedef struct _dng_stream_produce_ctx_t
{
  const dt_stitch_tile_t *tiles;
  int n;
  const dt_stitch_xform_t *xforms;
  int *ow;
  int *oh;
  _stitch_cb_ctx_t *cb_ctx;
  int compose_rc;
} _dng_stream_produce_ctx_t;

static int _dng_stream_producer(void *pctx,
                                dt_imageio_dng_write_band_fn write_band,
                                void *wctx)
{
  _dng_stream_produce_ctx_t *d = (_dng_stream_produce_ctx_t *)pctx;
  d->compose_rc = dt_stitch_compose_stream(d->tiles, d->n, d->xforms,
                                           d->ow, d->oh,
                                           (dt_stitch_write_rows_cb)write_band, wctx,
                                           _stitch_cancel_cb, _stitch_progress_cb, d->cb_ctx);
  return (d->compose_rc == 0) ? 0 : 1;
}

static int _write_stitched_tiff_stream(const char *filename,
                                       const dt_stitch_tile_t *tiles,
                                       const int n,
                                       const dt_stitch_xform_t *xforms,
                                       int *ow,
                                       int *oh,
                                       const dt_image_t *ref_img,
                                       const float out_dpi,
                                       const void *exif_blob,
                                       const int exif_len,
                                       _stitch_cb_ctx_t *cb_ctx,
                                       int *out_compose_rc)
{
  const int w = *ow;
  const int h = *oh;
  const gboolean is_hdr = ref_img && ((ref_img->flags & DT_IMAGE_HDR) != 0);
  const uint16_t bps = is_hdr ? 32 : 16;
  const uint64_t est_bytes = (uint64_t)w * (uint64_t)h * 3ULL * (uint64_t)(bps / 8);
  const gboolean is_bigtiff = (est_bytes > 3500000000ULL);
  const char *open_mode = is_bigtiff ? "wb8" : "wb";

#ifdef _WIN32
  wchar_t *wfilename = g_utf8_to_utf16(filename, -1, NULL, NULL, NULL);
  TIFF *tif = wfilename ? TIFFOpenW(wfilename, open_mode) : NULL;
  g_free(wfilename);
#else
  TIFF *tif = TIFFOpen(filename, open_mode);
#endif
  if(!tif) return 1;

  TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, (uint32_t)w);
  TIFFSetField(tif, TIFFTAG_IMAGELENGTH, (uint32_t)h);
  TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
  TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, bps);
  TIFFSetField(tif, TIFFTAG_SAMPLEFORMAT, is_hdr ? SAMPLEFORMAT_IEEEFP : SAMPLEFORMAT_UINT);
  TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
  TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
  TIFFSetField(tif, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
  TIFFSetField(tif, TIFFTAG_ROWSPERSTRIP, (uint32_t)(h < 64 ? h : 64));

  if(out_dpi > 0.0f)
  {
    TIFFSetField(tif, TIFFTAG_XRESOLUTION, out_dpi);
    TIFFSetField(tif, TIFFTAG_YRESOLUTION, out_dpi);
    TIFFSetField(tif, TIFFTAG_RESOLUTIONUNIT, (uint16_t)RESUNIT_INCH);
  }

  if(ref_img && ref_img->camera_maker[0])
    TIFFSetField(tif, TIFFTAG_MAKE, ref_img->camera_maker);
  if(ref_img && ref_img->camera_model[0])
    TIFFSetField(tif, TIFFTAG_MODEL, ref_img->camera_model);

  if(ref_img && ref_img->profile && ref_img->profile_size > 0)
    TIFFSetField(tif, TIFFTAG_ICCPROFILE, (uint32_t)ref_img->profile_size, ref_img->profile);

  uint16_t *row16 = is_hdr ? NULL : (uint16_t *)malloc((size_t)w * 3 * sizeof(uint16_t));
  if(!is_hdr && !row16)
  {
    TIFFClose(tif);
    return 1;
  }

  _tiff_stream_ctx_t tctx = { tif, row16, w, h, is_hdr };
  const int cmp_rc = dt_stitch_compose_stream(tiles, n, xforms, ow, oh,
                                              _tiff_stream_write_band, &tctx,
                                              _stitch_cancel_cb, _stitch_progress_cb, cb_ctx);
  if(out_compose_rc) *out_compose_rc = cmp_rc;
  free(row16);
  TIFFClose(tif);

  if(cmp_rc == 0 && !is_bigtiff && exif_blob && exif_len > 0)
    dt_exif_write_blob((uint8_t *)exif_blob, (uint32_t)exif_len, filename, 1);

  return (cmp_rc == 0) ? 0 : 1;
}

static void _copy_ref_history_to_stitched(const dt_imgid_t ref_id, const dt_imgid_t new_id)
{
  static const char *const excluded_ops[] = {
    "rawprepare", "highlights", "demosaic", "irdust", "invert",
    "rawdenoise", "hotpixels", "cacorrect",
    "flip", "crop", "clipping", "ashift", "lens",
    "dustspot", "spots", "retouch", "liquify",
    NULL
  };

  sqlite3 *db = dt_database_get(darktable.db);
  sqlite3_stmt *stmt = NULL;
  DT_DEBUG_SQLITE3_PREPARE_V2
    (db,
     "SELECT h.num, h.operation FROM main.history AS h"
     " JOIN main.images AS i ON i.id = h.imgid"
     " WHERE h.imgid = ?1 AND h.num < IFNULL(i.history_end, 0)"
     " ORDER BY h.num DESC",
     -1, &stmt, NULL);
  DT_DEBUG_SQLITE3_BIND_INT(stmt, 1, ref_id);

  GList *ops = NULL;
  while(sqlite3_step(stmt) == SQLITE_ROW)
  {
    const int num = sqlite3_column_int(stmt, 0);
    const char *op = (const char *)sqlite3_column_text(stmt, 1);
    gboolean skip = FALSE;
    for(int k = 0; excluded_ops[k]; k++)
    {
      if(g_strcmp0(op, excluded_ops[k]) == 0)
      {
        skip = TRUE;
        break;
      }
    }
    if(!skip)
      ops = g_list_append(ops, GINT_TO_POINTER(num));
  }
  sqlite3_finalize(stmt);

  if(ops)
  {
    dt_history_copy_and_paste_on_image(ref_id, new_id, TRUE, ops, TRUE, FALSE, TRUE);
    g_list_free(ops);
  }
}

int32_t dt_film_stitch_execute(struct _dt_job_t *job,
                               GList *imgs,
                               const dt_film_stitch_params_t *p)
{
  if(!imgs || !p) return 1;

  const double scale = (p->scale_idx == 1) ? 0.75 : ((p->scale_idx == 2) ? 0.50 : 1.0);
  const int n = (int)g_list_length(imgs);
  if(n < 2 || n > STITCH_MAX_TILES) return 1;

  dt_imgid_t ids[STITCH_MAX_TILES];
  int idx = 0;
  for(GList *l = imgs; l && idx < STITCH_MAX_TILES; l = g_list_next(l))
    ids[idx++] = GPOINTER_TO_INT(l->data);

  /* Read per-tile DPI to normalize mixed-DPI strip scans to common physical scale */
  float tile_dpi[STITCH_MAX_TILES] = { 0.0f };
  double tile_scale[STITCH_MAX_TILES];
  gboolean all_dpi_valid = TRUE;
  float min_dpi = 0.0f;
  float max_dpi = 0.0f;
  for(int i = 0; i < n; i++)
  {
    tile_scale[i] = scale;
    char tpath[PATH_MAX] = { 0 };
    gboolean tcache = TRUE;
    dt_image_full_path(ids[i], tpath, sizeof(tpath), &tcache);
    tile_dpi[i] = _read_tile_dpi(tpath);
    if(tile_dpi[i] <= 0.0f)
    {
      all_dpi_valid = FALSE;
    }
    else if(i == 0 || min_dpi <= 0.0f)
    {
      min_dpi = tile_dpi[i];
      max_dpi = tile_dpi[i];
    }
    else
    {
      if(tile_dpi[i] < min_dpi) min_dpi = tile_dpi[i];
      if(tile_dpi[i] > max_dpi) max_dpi = tile_dpi[i];
    }
  }

  float out_dpi = 0.0f;
  if(all_dpi_valid && min_dpi > 0.0f)
  {
    if(max_dpi / min_dpi > 1.01f)
    {
      for(int i = 0; i < n; i++)
        tile_scale[i] = scale * ((double)min_dpi / (double)tile_dpi[i]);
    }
    out_dpi = min_dpi * (float)scale;
  }

  /* Pre-load tile byte estimate: use disk-backed streaming tiles when > 256 MB */
  size_t est_tile_bytes = 0;
  gboolean is_raw = FALSE;
  for(int i = 0; i < n; i++)
  {
    const dt_image_t *im = dt_image_cache_get(ids[i], 'r');
    if(im)
    {
      if(i == 0) is_raw = dt_image_is_raw(im);
      const size_t w = (size_t)MAX(1, im->width > 0 ? im->width : im->p_width);
      const size_t h = (size_t)MAX(1, im->height > 0 ? im->height : im->p_height);
      const size_t sw = (size_t)llround((double)w * tile_scale[i]);
      const size_t sh = (size_t)llround((double)h * tile_scale[i]);
      est_tile_bytes += sw * sh * 12u;
      dt_image_cache_read_release(im);
    }
  }

  const gboolean use_disk = (est_tile_bytes > (size_t)256u * 1024u * 1024u);
  if(use_disk)
  {
    char tmpdir[PATH_MAX] = { 0 };
    dt_loc_get_tmp_dir(tmpdir, sizeof(tmpdir));
    GFile *tf = g_file_new_for_path(tmpdir);
    if(tf)
    {
      GFileInfo *fi = g_file_query_filesystem_info(tf, G_FILE_ATTRIBUTE_FILESYSTEM_FREE, NULL, NULL);
      if(fi)
      {
        if(g_file_info_has_attribute(fi, G_FILE_ATTRIBUTE_FILESYSTEM_FREE))
        {
          const guint64 free_bytes = g_file_info_get_attribute_uint64(fi, G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
          const guint64 need_bytes = (guint64)est_tile_bytes + 512ULL * 1024ULL * 1024ULL;
          if(free_bytes < need_bytes)
          {
            g_object_unref(fi);
            g_object_unref(tf);
            dt_control_log(_("not enough temporary disk space to stitch"));
            return 1;
          }
        }
        g_object_unref(fi);
      }
      g_object_unref(tf);
    }
  }

  float *tile_bufs[STITCH_MAX_TILES] = { NULL };
  _stitch_disk_tile_t disk_tiles[STITCH_MAX_TILES];
  dt_stitch_tile_t tiles[STITCH_MAX_TILES];
  memset(disk_tiles, 0, sizeof(disk_tiles));
  memset(tiles, 0, sizeof(tiles));

  for(int i = 0; i < n; i++)
  {
    if(job && dt_control_job_get_state(job) == DT_JOB_STATE_CANCELLED)
      goto cleanup;

    int tw = 0, th = 0;
    const int rc = _load_tile_source(ids[i], tile_scale[i], use_disk,
                                     &tile_bufs[i], &disk_tiles[i], &tw, &th);
    if(rc != 0 || (!use_disk && !tile_bufs[i]) || (use_disk && !disk_tiles[i].fp))
    {
      if(rc == 3)
        dt_control_log(_("not enough memory to stitch, choose a smaller output size"));
      else
        dt_control_log(_("could not write stitched image"));
      goto cleanup;
    }
    tiles[i].rgb = tile_bufs[i];
    tiles[i].width = tw;
    tiles[i].height = th;
    if(use_disk)
    {
      tiles[i].read_rows = _disk_read_rows;
      tiles[i].read_subrect = _disk_read_subrect;
      tiles[i].row_ctx = &disk_tiles[i];
    }
    if(job) dt_control_job_set_progress(job, 0.5 * ((double)(i + 1) / (double)n));
  }

  dt_stitch_opts_t opts = {
    .allow_rotation = p->allow_rotation ? 1 : 0,
    .max_rotation_deg = 3.0f,
    .gain_comp = p->gain_comp ? 1 : 0
  };
  dt_stitch_xform_t xforms[STITCH_MAX_TILES];
  int ref_idx = 0;
  int failed_tile = -1;
  _stitch_cb_ctx_t cb_ctx = { job, 0.5, 0.2 };
  const int reg_rc = dt_stitch_register(tiles, n, &opts, xforms, &ref_idx, &failed_tile,
                                        _stitch_cancel_cb, _stitch_progress_cb, &cb_ctx);
  if(reg_rc != 0)
  {
    if(reg_rc == 2)
      dt_control_log(_("frame %d could not be aligned with the others, check the overlap"), failed_tile + 1);
    else if(reg_rc == 3)
      dt_control_log(_("not enough memory to stitch, choose a smaller output size"));
    goto cleanup;
  }

  int ow = 0, oh = 0;
  dt_stitch_canvas_size(tiles, n, xforms, &ow, &oh);

  /* Build output path next to first tile */
  char out_path[PATH_MAX] = { 0 };
  gboolean from_cache = TRUE;
  dt_image_full_path(ids[0], out_path, sizeof(out_path), &from_cache);
  char *ext = out_path + strlen(out_path);
  while(ext > out_path && *ext != '.' && *ext != '/' && *ext != '\\') ext--;
  if(*ext != '.') ext = out_path + strlen(out_path);
  const size_t rem = sizeof(out_path) - (size_t)(ext - out_path);
  const char *suf = is_raw ? "-stitch.dng" : "-stitch.tif";
  g_strlcpy(ext, suf, rem);
  for(int seq = 1; g_file_test(out_path, G_FILE_TEST_EXISTS); seq++)
    snprintf(ext, rem, is_raw ? "-stitch_%02d.dng" : "-stitch_%02d.tif", seq);

  const dt_imgid_t ref_id = ids[CLAMP(ref_idx, 0, n - 1)];
  char ref_path[PATH_MAX] = { 0 };
  gboolean ref_cache = TRUE;
  dt_image_full_path(ref_id, ref_path, sizeof(ref_path), &ref_cache);

  /* Warm up FULL mipmap so raw metadata on ref_id is populated */
  if(is_raw)
  {
    dt_mipmap_buffer_t warmup;
    dt_mipmap_cache_get(&warmup, ref_id, DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
    dt_mipmap_cache_release(&warmup);
  }

  uint8_t *exif_blob = NULL;
  const int exif_len = dt_exif_read_blob(&exif_blob, ref_path, ref_id, FALSE, ow, oh, is_raw);

  cb_ctx.base = 0.7;
  cb_ctx.span = 0.25;

  const dt_image_t *ref_img = dt_image_cache_get(ref_id, 'r');
  int write_rc = 1;
  int cmp_rc = 0;
  if(ref_img)
  {
    if(is_raw)
    {
      _dng_stream_produce_ctx_t pctx = { tiles, n, xforms, &ow, &oh, &cb_ctx, 0 };
      write_rc = dt_imageio_dng_write_linear_stream(out_path, ow, oh, ref_img, exif_blob, exif_len,
                                                    _dng_stream_producer, &pctx);
      cmp_rc = pctx.compose_rc;
    }
    else
    {
      write_rc = _write_stitched_tiff_stream(out_path, tiles, n, xforms, &ow, &oh,
                                             ref_img, out_dpi, exif_blob, exif_len,
                                             &cb_ctx, &cmp_rc);
    }
    dt_image_cache_read_release(ref_img);
  }
  free(exif_blob);

  for(int i = 0; i < n; i++)
  {
    free(tile_bufs[i]);
    tile_bufs[i] = NULL;
    _disk_tile_cleanup(&disk_tiles[i]);
  }

  if(write_rc != 0)
  {
    g_unlink(out_path);
    if(cmp_rc == 3)
      dt_control_log(_("not enough memory to stitch, choose a smaller output size"));
    else if(cmp_rc != 1)
      dt_control_log(_("could not write stitched image"));
    goto cleanup;
  }

  gchar *dir = g_path_get_dirname(out_path);
  dt_film_t film;
  const dt_filmid_t filmid = dt_film_new(&film, dir);
  const dt_imgid_t new_id = dt_image_import(filmid, out_path, TRUE, TRUE);
  g_free(dir);

  if(dt_is_valid_imgid(new_id))
  {
    if(p->copy_history)
      _copy_ref_history_to_stitched(ref_id, new_id);

    dt_collection_update_query(darktable.collection,
                               DT_COLLECTION_CHANGE_RELOAD, DT_COLLECTION_PROP_UNDEF,
                               g_list_prepend(NULL, GINT_TO_POINTER(new_id)));
    DT_CONTROL_SIGNAL_RAISE(DT_SIGNAL_FILMROLLS_CHANGED);
    dt_selection_select_single(darktable.selection, new_id);
    dt_control_queue_redraw_center();
  }

  gchar *bname = g_path_get_basename(out_path);
  dt_control_log(_("stitched %d scans into `%s'"), n, bname);
  g_free(bname);
  if(job) dt_control_job_set_progress(job, 1.0);

cleanup:
  for(int i = 0; i < n; i++)
  {
    free(tile_bufs[i]);
    _disk_tile_cleanup(&disk_tiles[i]);
  }
  return 0;
}

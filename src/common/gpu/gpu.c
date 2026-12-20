/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.
*/

#include "gpu_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t _align_down_u32(uint32_t v, uint32_t align)
{
  if(align <= 1) return v;
  return (v / align) * align;
}

const char *dt_gpu_status_str(dt_gpu_status_t status)
{
  switch(status)
  {
    case DT_GPU_OK: return "OK";
    case DT_GPU_ERR_UNAVAILABLE: return "GPU backend unavailable";
    case DT_GPU_ERR_INVALID_ARG: return "Invalid argument";
    case DT_GPU_ERR_OOM: return "Out of GPU memory";
    case DT_GPU_ERR_SHADER_LOAD: return "Failed to load/compile shader";
    case DT_GPU_ERR_DISPATCH: return "Compute dispatch failed";
    case DT_GPU_ERR_SYNC: return "GPU synchronization failed";
    case DT_GPU_ERR_INTERNAL: return "Internal GPU backend error";
    default: return "Unknown GPU error";
  }
}

const char *dt_gpu_backend_name(dt_gpu_backend_type_t backend)
{
  switch(backend)
  {
    case DT_GPU_BACKEND_METAL: return "Metal";
    case DT_GPU_BACKEND_VULKAN: return "Vulkan";
    case DT_GPU_BACKEND_AUTO: return "Auto";
    default: return "None";
  }
}

static const dt_gpu_backend_vtable_t *_select_vtable(dt_gpu_backend_type_t preferred)
{
  if(preferred == DT_GPU_BACKEND_NONE) return NULL;

#ifdef __APPLE__
  if(preferred == DT_GPU_BACKEND_AUTO || preferred == DT_GPU_BACKEND_METAL)
  {
    return dt_gpu_metal_get_vtable();
  }
#endif

#if defined(DT_GPU_ENABLE_VULKAN) || defined(_WIN32) || defined(__linux__)
  if(preferred == DT_GPU_BACKEND_AUTO || preferred == DT_GPU_BACKEND_VULKAN)
  {
    return dt_gpu_vulkan_get_vtable();
  }
#endif

  return NULL;
}

dt_gpu_ctx_t *dt_gpu_init(const char *shader_dir, dt_gpu_backend_type_t preferred)
{
  const dt_gpu_backend_vtable_t *vt = _select_vtable(preferred);
  if(!vt) return NULL;

  dt_gpu_ctx_t *ctx = (dt_gpu_ctx_t *)calloc(1, sizeof(dt_gpu_ctx_t));
  if(!ctx) return NULL;

  ctx->vtable = vt;
  if(shader_dir)
  {
    snprintf(ctx->shader_dir, sizeof(ctx->shader_dir), "%s", shader_dir);
  }

  ctx->backend_ctx = vt->init(ctx->shader_dir, &ctx->info);
  if(!ctx->backend_ctx)
  {
    free(ctx);
    return NULL;
  }

  /* Legacy Intel iGPU / low-VRAM protection (e.g. HD 4000 / Iris on older MacBook Pros):
   * conservatively cap GPU tiling VRAM budget to <= 512 MB so the OS compositor never stalls. */
  if(dt_gpu_is_legacy_igpu(ctx))
  {
    const uint64_t safe_cap = 512ULL * 1024ULL * 1024ULL;
    if(ctx->info.available_vram > safe_cap)
      ctx->info.available_vram = safe_cap;
    fprintf(stderr, "[dt_gpu] legacy iGPU protection active on '%s' (VRAM tile budget capped to %.0f MB)\n",
            ctx->info.name, (double)ctx->info.available_vram / (1024.0 * 1024.0));
  }

  return ctx;
}

void dt_gpu_shutdown(dt_gpu_ctx_t *ctx)
{
  if(!ctx) return;

  if(ctx->vtable && ctx->backend_ctx)
  {
    ctx->vtable->sync(ctx->backend_ctx);
    for(uint32_t i = 0; i < ctx->kernel_count; i++)
    {
      if(ctx->kernel_cache[i])
      {
        if(ctx->kernel_cache[i]->impl)
          ctx->vtable->kernel_free(ctx->backend_ctx, ctx->kernel_cache[i]->impl);
        free(ctx->kernel_cache[i]);
      }
    }
    ctx->vtable->shutdown(ctx->backend_ctx);
  }

  free(ctx->pack_scratch);
  free(ctx);
}

bool dt_gpu_is_ready(const dt_gpu_ctx_t *ctx)
{
  return ctx && ctx->vtable && ctx->backend_ctx;
}

static uint64_t _dt_gpu_simulated_vram_cap_bytes(void)
{
  const char *env = getenv("DT_SIMULATE_AVAIL_VRAM_MB");
  if(env && env[0])
  {
    const long mb = atol(env);
    if(mb > 0) return (uint64_t)mb * 1024ULL * 1024ULL;
  }
  return 0;
}

bool dt_gpu_is_legacy_igpu(const dt_gpu_ctx_t *ctx)
{
  if(!dt_gpu_is_ready(ctx)) return false;
  if(strstr(ctx->info.name, "Intel") != NULL || strstr(ctx->info.name, "intel") != NULL)
    return true;
  if(!ctx->info.unified_memory && ctx->info.total_vram > 0
     && ctx->info.total_vram <= (2ULL * 1024ULL * 1024ULL * 1024ULL))
    return true;
  return false;
}

dt_gpu_status_t dt_gpu_get_device_info(const dt_gpu_ctx_t *ctx, dt_gpu_device_info_t *out_info)
{
  if(!dt_gpu_is_ready(ctx) || !out_info) return DT_GPU_ERR_INVALID_ARG;
  *out_info = ctx->info;
  const uint64_t cap = _dt_gpu_simulated_vram_cap_bytes();
  if(cap > 0)
  {
    if(out_info->total_vram > cap) out_info->total_vram = cap;
    const uint64_t live = (uint64_t)ctx->current_mem_bytes;
    out_info->available_vram = (cap > live) ? (cap - live) : 0;
  }
  return DT_GPU_OK;
}

dt_gpu_buffer_t *dt_gpu_buffer_alloc(dt_gpu_ctx_t *ctx, size_t size_bytes, dt_gpu_memory_mode_t mode)
{
  if(!dt_gpu_is_ready(ctx) || size_bytes == 0) return NULL;
  const uint64_t cap = _dt_gpu_simulated_vram_cap_bytes();
  if(cap > 0 && ((uint64_t)ctx->current_mem_bytes + (uint64_t)size_bytes > cap))
    return NULL;
  dt_gpu_buffer_t *buf = ctx->vtable->buffer_alloc(ctx->backend_ctx, size_bytes, mode);
  if(buf)
  {
    ctx->current_mem_bytes += buf->size_bytes;
    if(ctx->current_mem_bytes > ctx->peak_mem_bytes)
      ctx->peak_mem_bytes = ctx->current_mem_bytes;
  }
  return buf;
}

dt_gpu_buffer_t *dt_gpu_buffer_wrap_host(dt_gpu_ctx_t *ctx, void *host_ptr, size_t size_bytes)
{
  if(!dt_gpu_is_ready(ctx) || !host_ptr || size_bytes == 0) return NULL;
  dt_gpu_buffer_t *buf = ctx->vtable->buffer_wrap_host(ctx->backend_ctx, host_ptr, size_bytes);
  if(buf && !buf->zero_copy)
  {
    ctx->current_mem_bytes += buf->size_bytes;
    if(ctx->current_mem_bytes > ctx->peak_mem_bytes)
      ctx->peak_mem_bytes = ctx->current_mem_bytes;
  }
  return buf;
}

void dt_gpu_buffer_free(dt_gpu_ctx_t *ctx, dt_gpu_buffer_t *buf)
{
  if(!dt_gpu_is_ready(ctx) || !buf) return;
  if(!buf->zero_copy)
  {
    if(ctx->current_mem_bytes >= buf->size_bytes)
      ctx->current_mem_bytes -= buf->size_bytes;
    else
      ctx->current_mem_bytes = 0;
  }
  ctx->vtable->buffer_free(ctx->backend_ctx, buf);
}

size_t dt_gpu_buffer_size(const dt_gpu_buffer_t *buf)
{
  return buf ? buf->size_bytes : 0;
}

bool dt_gpu_buffer_is_zero_copy(const dt_gpu_buffer_t *buf)
{
  return buf ? buf->zero_copy : false;
}

dt_gpu_status_t dt_gpu_buffer_upload(dt_gpu_ctx_t *ctx,
                                     dt_gpu_buffer_t *dst,
                                     const void *host_src,
                                     size_t size_bytes,
                                     size_t dst_offset)
{
  if(!dt_gpu_is_ready(ctx) || !dst || !host_src || size_bytes == 0) return DT_GPU_ERR_INVALID_ARG;
  if(dst_offset + size_bytes > dst->size_bytes) return DT_GPU_ERR_INVALID_ARG;
  return ctx->vtable->buffer_upload(ctx->backend_ctx, dst, host_src, size_bytes, dst_offset);
}

dt_gpu_status_t dt_gpu_buffer_download(dt_gpu_ctx_t *ctx,
                                       dt_gpu_buffer_t *src,
                                       void *host_dst,
                                       size_t size_bytes,
                                       size_t src_offset)
{
  if(!dt_gpu_is_ready(ctx) || !src || !host_dst || size_bytes == 0) return DT_GPU_ERR_INVALID_ARG;
  if(src_offset + size_bytes > src->size_bytes) return DT_GPU_ERR_INVALID_ARG;
  return ctx->vtable->buffer_download(ctx->backend_ctx, src, host_dst, size_bytes, src_offset);
}

dt_gpu_image_t *dt_gpu_image_alloc(dt_gpu_ctx_t *ctx,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t bpp,
                                   dt_gpu_memory_mode_t mode)
{
  if(!dt_gpu_is_ready(ctx) || width == 0 || height == 0 || bpp == 0) return NULL;

  const size_t total_bytes = (size_t)width * (size_t)height * (size_t)bpp;
  dt_gpu_buffer_t *buf = dt_gpu_buffer_alloc(ctx, total_bytes, mode);
  if(!buf) return NULL;

  dt_gpu_image_t *img = (dt_gpu_image_t *)calloc(1, sizeof(dt_gpu_image_t));
  if(!img)
  {
    dt_gpu_buffer_free(ctx, buf);
    return NULL;
  }

  img->buffer = buf;
  img->width = width;
  img->height = height;
  img->stride_pixels = width;
  img->bpp = bpp;
  return img;
}

void dt_gpu_image_free(dt_gpu_ctx_t *ctx, dt_gpu_image_t *img)
{
  if(!img) return;
  if(img->buffer) dt_gpu_buffer_free(ctx, img->buffer);
  free(img);
}

static uint8_t *_ensure_pack_scratch(dt_gpu_ctx_t *ctx, size_t needed)
{
  if(ctx->pack_scratch_cap >= needed) return ctx->pack_scratch;
  uint8_t *new_buf = (uint8_t *)realloc(ctx->pack_scratch, needed);
  if(!new_buf) return NULL;
  ctx->pack_scratch = new_buf;
  ctx->pack_scratch_cap = needed;
  return ctx->pack_scratch;
}

dt_gpu_status_t dt_gpu_image_upload_rect(dt_gpu_ctx_t *ctx,
                                         dt_gpu_image_t *dst_tile,
                                         const void *host_base,
                                         size_t host_row_bytes,
                                         uint32_t src_x,
                                         uint32_t src_y,
                                         uint32_t width,
                                         uint32_t height)
{
  if(!dt_gpu_is_ready(ctx) || !dst_tile || !host_base) return DT_GPU_ERR_INVALID_ARG;
  if(width > dst_tile->width || height > dst_tile->height) return DT_GPU_ERR_INVALID_ARG;

  const size_t tile_row_bytes = (size_t)width * (size_t)dst_tile->bpp;
  const size_t total_bytes = tile_row_bytes * (size_t)height;

  /* Fast contiguous path when source is full width with matching stride */
  if(src_x == 0 && host_row_bytes == tile_row_bytes && dst_tile->stride_pixels == width)
  {
    const uint8_t *src_ptr = (const uint8_t *)host_base + (size_t)src_y * host_row_bytes;
    return dt_gpu_buffer_upload(ctx, dst_tile->buffer, src_ptr, total_bytes, 0);
  }

  uint8_t *packed = _ensure_pack_scratch(ctx, total_bytes);
  if(!packed) return DT_GPU_ERR_OOM;

  const uint8_t *src_bytes = (const uint8_t *)host_base
                           + (size_t)src_y * host_row_bytes
                           + (size_t)src_x * (size_t)dst_tile->bpp;

  for(uint32_t y = 0; y < height; y++)
  {
    memcpy(packed + (size_t)y * tile_row_bytes,
           src_bytes + (size_t)y * host_row_bytes,
           tile_row_bytes);
  }

  return dt_gpu_buffer_upload(ctx, dst_tile->buffer, packed, total_bytes, 0);
}

dt_gpu_status_t dt_gpu_image_download_rect(dt_gpu_ctx_t *ctx,
                                           dt_gpu_image_t *src_tile,
                                           void *host_base,
                                           size_t host_row_bytes,
                                           uint32_t dst_x,
                                           uint32_t dst_y,
                                           uint32_t tile_src_x,
                                           uint32_t tile_src_y,
                                           uint32_t width,
                                           uint32_t height)
{
  if(!dt_gpu_is_ready(ctx) || !src_tile || !host_base) return DT_GPU_ERR_INVALID_ARG;
  if(tile_src_x + width > src_tile->width || tile_src_y + height > src_tile->height)
    return DT_GPU_ERR_INVALID_ARG;

  const size_t tile_stride_bytes = (size_t)src_tile->stride_pixels * (size_t)src_tile->bpp;
  const size_t copy_row_bytes = (size_t)width * (size_t)src_tile->bpp;

  /* Fast contiguous path when copying the entire tile directly into contiguous host rows */
  if(tile_src_x == 0 && dst_x == 0 && width == src_tile->stride_pixels && host_row_bytes == copy_row_bytes)
  {
    uint8_t *dst_ptr = (uint8_t *)host_base + (size_t)dst_y * host_row_bytes;
    return dt_gpu_buffer_download(ctx,
                                  src_tile->buffer,
                                  dst_ptr,
                                  copy_row_bytes * (size_t)height,
                                  (size_t)tile_src_y * tile_stride_bytes);
  }

  /* Download the contiguous band of rows covering [tile_src_y, tile_src_y + height) */
  const size_t band_bytes = tile_stride_bytes * (size_t)height;
  uint8_t *packed = _ensure_pack_scratch(ctx, band_bytes);
  if(!packed) return DT_GPU_ERR_OOM;

  dt_gpu_status_t st = dt_gpu_buffer_download(ctx,
                                              src_tile->buffer,
                                              packed,
                                              band_bytes,
                                              (size_t)tile_src_y * tile_stride_bytes);
  if(st != DT_GPU_OK) return st;

  uint8_t *dst_bytes = (uint8_t *)host_base
                     + (size_t)dst_y * host_row_bytes
                     + (size_t)dst_x * (size_t)src_tile->bpp;
  const size_t tile_x_off = (size_t)tile_src_x * (size_t)src_tile->bpp;

  for(uint32_t y = 0; y < height; y++)
  {
    memcpy(dst_bytes + (size_t)y * host_row_bytes,
           packed + (size_t)y * tile_stride_bytes + tile_x_off,
           copy_row_bytes);
  }

  return DT_GPU_OK;
}

dt_gpu_kernel_t *dt_gpu_kernel_load(dt_gpu_ctx_t *ctx,
                                    const char *shader_name,
                                    const char *entry_name)
{
  if(!dt_gpu_is_ready(ctx) || !shader_name || !entry_name) return NULL;

  for(uint32_t i = 0; i < ctx->kernel_count; i++)
  {
    dt_gpu_kernel_t *k = ctx->kernel_cache[i];
    if(k && strcmp(k->shader_name, shader_name) == 0 && strcmp(k->entry_name, entry_name) == 0)
      return k->impl ? k : NULL;
  }

  if(ctx->kernel_count >= DT_GPU_KERNEL_CACHE_CAP) return NULL;

  void *impl = ctx->vtable->kernel_load(ctx->backend_ctx, ctx->shader_dir, shader_name, entry_name);

  /* Cache both successes AND failures (impl == NULL) so missing/unsupported shaders
     never re-hit the filesystem or Vulkan/Metal driver on every subsequent frame. */
  dt_gpu_kernel_t *k = (dt_gpu_kernel_t *)calloc(1, sizeof(dt_gpu_kernel_t));
  if(!k)
  {
    if(impl) ctx->vtable->kernel_free(ctx->backend_ctx, impl);
    return NULL;
  }
  k->impl = impl;
  snprintf(k->shader_name, sizeof(k->shader_name), "%s", shader_name);
  snprintf(k->entry_name, sizeof(k->entry_name), "%s", entry_name);

  ctx->kernel_cache[ctx->kernel_count++] = k;
  return impl ? k : NULL;
}

dt_gpu_status_t dt_gpu_begin_batch(dt_gpu_ctx_t *ctx)
{
  if(!dt_gpu_is_ready(ctx)) return DT_GPU_ERR_INVALID_ARG;
  return ctx->vtable->begin_batch(ctx->backend_ctx);
}

dt_gpu_status_t dt_gpu_dispatch_2d(dt_gpu_ctx_t *ctx,
                                   dt_gpu_kernel_t *kernel,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t local_x,
                                   uint32_t local_y,
                                   const void *params,
                                   size_t params_size,
                                   const dt_gpu_binding_t *bindings,
                                   uint32_t num_bindings)
{
  if(!dt_gpu_is_ready(ctx) || !kernel || width == 0 || height == 0) return DT_GPU_ERR_INVALID_ARG;
  if(num_bindings > DT_GPU_MAX_BINDINGS || params_size > DT_GPU_MAX_PARAMS_SIZE)
    return DT_GPU_ERR_INVALID_ARG;

  if(local_x == 0) local_x = 16;
  if(local_y == 0) local_y = 16;

  const uint32_t groups_x = (width + local_x - 1) / local_x;
  const uint32_t groups_y = (height + local_y - 1) / local_y;

  return ctx->vtable->dispatch(ctx->backend_ctx,
                               kernel->impl,
                               groups_x, groups_y, 1,
                               local_x, local_y, 1,
                               params, params_size,
                               bindings, num_bindings);
}

dt_gpu_status_t dt_gpu_dispatch_1d(dt_gpu_ctx_t *ctx,
                                   dt_gpu_kernel_t *kernel,
                                   uint32_t count,
                                   uint32_t local_x,
                                   const void *params,
                                   size_t params_size,
                                   const dt_gpu_binding_t *bindings,
                                   uint32_t num_bindings)
{
  if(!dt_gpu_is_ready(ctx) || !kernel || count == 0) return DT_GPU_ERR_INVALID_ARG;
  if(num_bindings > DT_GPU_MAX_BINDINGS || params_size > DT_GPU_MAX_PARAMS_SIZE)
    return DT_GPU_ERR_INVALID_ARG;

  if(local_x == 0) local_x = 256;
  const uint32_t groups_x = (count + local_x - 1) / local_x;

  return ctx->vtable->dispatch(ctx->backend_ctx,
                               kernel->impl,
                               groups_x, 1, 1,
                               local_x, 1, 1,
                               params, params_size,
                               bindings, num_bindings);
}

dt_gpu_status_t dt_gpu_end_batch(dt_gpu_ctx_t *ctx, bool wait_complete)
{
  if(!dt_gpu_is_ready(ctx)) return DT_GPU_ERR_INVALID_ARG;
  return ctx->vtable->end_batch(ctx->backend_ctx, wait_complete);
}

dt_gpu_status_t dt_gpu_sync(dt_gpu_ctx_t *ctx)
{
  if(!dt_gpu_is_ready(ctx)) return DT_GPU_ERR_INVALID_ARG;
  return ctx->vtable->sync(ctx->backend_ctx);
}

dt_gpu_status_t dt_gpu_compute_tile_plan(const dt_gpu_ctx_t *ctx,
                                         const dt_gpu_tile_config_t *cfg,
                                         dt_gpu_tile_plan_t *out_plan)
{
  if(!dt_gpu_is_ready(ctx) || !cfg || !out_plan) return DT_GPU_ERR_INVALID_ARG;
  if(cfg->img_width == 0 || cfg->img_height == 0) return DT_GPU_ERR_INVALID_ARG;

  memset(out_plan, 0, sizeof(*out_plan));

  const uint32_t max_bpp = cfg->in_bpp > cfg->out_bpp ? cfg->in_bpp : cfg->out_bpp;
  const float factor = cfg->buffer_factor > 2.0f ? cfg->buffer_factor : 2.0f;
  const uint32_t align = cfg->align > 0 ? cfg->align : 16;

  /* Safe VRAM budget: leave generous headroom for macOS WindowServer / Windows DWM so
     the desktop never stutters during 200MP-300MP batch exports or thumbnail rendering. */
  uint64_t budget = cfg->budget_override;
  if(budget == 0)
  {
    const double vram_frac = ctx->info.unified_memory ? 0.55 : 0.45;
    budget = (uint64_t)((double)ctx->info.available_vram * vram_frac);
  }
  if(budget <= cfg->fixed_overhead + (1ULL * 1024ULL * 1024ULL))
    return DT_GPU_ERR_OOM;

  const uint64_t usable_budget = budget - cfg->fixed_overhead;
  uint64_t single_buf_limit = (uint64_t)((double)usable_budget / (double)factor);
  if(ctx->info.max_buffer_size > 0 && single_buf_limit > (uint64_t)((double)ctx->info.max_buffer_size * 0.85))
  {
    single_buf_limit = (uint64_t)((double)ctx->info.max_buffer_size * 0.85);
  }
  /* On discrete PCIe GPUs, cap individual tile buffers at 256 MB (unless budget_override is set)
     so each GPU submission stays short (~20-60ms) and never stalls desktop compositing. */
  if(cfg->budget_override == 0 && !ctx->info.unified_memory)
  {
    const uint64_t discrete_tile_cap = 256ULL * 1024ULL * 1024ULL;
    if(single_buf_limit > discrete_tile_cap)
      single_buf_limit = discrete_tile_cap;
  }

  const uint64_t full_single_bytes = (uint64_t)cfg->img_width * (uint64_t)cfg->img_height * (uint64_t)max_bpp;
  if(full_single_bytes <= single_buf_limit)
  {
    out_plan->tiles_x = 1;
    out_plan->tiles_y = 1;
    out_plan->tile_width = cfg->img_width;
    out_plan->tile_height = cfg->img_height;
    out_plan->max_tile_in_w = cfg->img_width;
    out_plan->max_tile_in_h = cfg->img_height;
    out_plan->est_peak_vram = (uint64_t)((double)full_single_bytes * (double)factor) + cfg->fixed_overhead;
    out_plan->needs_tiling = false;
    return DT_GPU_OK;
  }

  /* Compute max pixels per tile (including halo) */
  const uint64_t max_tile_pixels = single_buf_limit / (uint64_t)max_bpp;
  if(max_tile_pixels < 64ULL * 64ULL) return DT_GPU_ERR_OOM;

  /* Choose near-square tiles to minimize overlap halo waste on 300MP+ images */
  uint32_t max_side = (uint32_t)floor(sqrt((double)max_tile_pixels));
  max_side = _align_down_u32(max_side, align);

  /* Ensure interior width/height is meaningfully larger than 2 * overlap */
  const uint32_t halo2 = 2 * cfg->overlap;
  if(max_side <= halo2 + align) return DT_GPU_ERR_OOM;

  uint32_t tile_w = max_side;
  uint32_t tile_h = max_side;

  /* Prefer full-width horizontal strips whenever a full row fits with reasonable height:
     horizontal strips are 100% contiguous in host RAM, eliminating pack_scratch allocation
     and CPU row-by-row memcpy completely! */
  {
    const uint64_t strip_h_raw = max_tile_pixels / (uint64_t)cfg->img_width;
    const uint32_t min_useful_h = halo2 + (cfg->overlap > 0 ? (halo2 > 256 ? halo2 : 256) : 64);
    if(strip_h_raw >= (uint64_t)min_useful_h)
    {
      tile_w = cfg->img_width;
      uint32_t h_cand = (strip_h_raw > (uint64_t)cfg->img_height) ? cfg->img_height : (uint32_t)strip_h_raw;
      tile_h = (h_cand >= cfg->img_height) ? cfg->img_height : _align_down_u32(h_cand, align);
    }
  }

  const uint32_t inner_w = (tile_w >= cfg->img_width) ? cfg->img_width : _align_down_u32(tile_w - halo2, align);
  const uint32_t inner_h = (tile_h >= cfg->img_height) ? cfg->img_height : _align_down_u32(tile_h - halo2, align);
  if(inner_w == 0 || inner_h == 0) return DT_GPU_ERR_OOM;

  out_plan->tiles_x = (cfg->img_width + inner_w - 1) / inner_w;
  out_plan->tiles_y = (cfg->img_height + inner_h - 1) / inner_h;
  out_plan->tile_width = inner_w;
  out_plan->tile_height = inner_h;
  out_plan->max_tile_in_w = (out_plan->tiles_x == 1) ? cfg->img_width : (inner_w + halo2);
  out_plan->max_tile_in_h = (out_plan->tiles_y == 1) ? cfg->img_height : (inner_h + halo2);
  if(out_plan->max_tile_in_w > cfg->img_width) out_plan->max_tile_in_w = cfg->img_width;
  if(out_plan->max_tile_in_h > cfg->img_height) out_plan->max_tile_in_h = cfg->img_height;

  const uint64_t tile_bytes = (uint64_t)out_plan->max_tile_in_w * (uint64_t)out_plan->max_tile_in_h * (uint64_t)max_bpp;
  out_plan->est_peak_vram = (uint64_t)((double)tile_bytes * (double)factor) + cfg->fixed_overhead;
  out_plan->needs_tiling = (out_plan->tiles_x > 1 || out_plan->tiles_y > 1);
  return DT_GPU_OK;
}

dt_gpu_status_t dt_gpu_run_tiled_2d(dt_gpu_ctx_t *ctx,
                                    const dt_gpu_tile_config_t *cfg,
                                    const void *host_in,
                                    size_t host_in_row_bytes,
                                    void *host_out,
                                    size_t host_out_row_bytes,
                                    dt_gpu_tile_fn_t tile_fn,
                                    void *user_data,
                                    dt_gpu_tile_plan_t *out_plan)
{
  if(!dt_gpu_is_ready(ctx) || !cfg || !host_in || !host_out || !tile_fn)
    return DT_GPU_ERR_INVALID_ARG;

  dt_gpu_tile_plan_t plan;
  dt_gpu_status_t st = dt_gpu_compute_tile_plan(ctx, cfg, &plan);
  if(st != DT_GPU_OK) return st;
  if(out_plan) *out_plan = plan;

  /* Reuse one input + one output tile buffer across all tiles to avoid allocator fragmentation */
  dt_gpu_image_t *tile_in = dt_gpu_image_alloc(ctx, plan.max_tile_in_w, plan.max_tile_in_h,
                                               cfg->in_bpp, DT_GPU_MEM_DEVICE_PRIVATE);
  dt_gpu_image_t *tile_out = dt_gpu_image_alloc(ctx, plan.max_tile_in_w, plan.max_tile_in_h,
                                                cfg->out_bpp, DT_GPU_MEM_DEVICE_PRIVATE);
  if(!tile_in || !tile_out)
  {
    dt_gpu_image_free(ctx, tile_in);
    dt_gpu_image_free(ctx, tile_out);
    return DT_GPU_ERR_OOM;
  }

  for(uint32_t ty = 0; ty < plan.tiles_y; ty++)
  {
    for(uint32_t tx = 0; tx < plan.tiles_x; tx++)
    {
      const uint32_t out_x = tx * plan.tile_width;
      const uint32_t out_y = ty * plan.tile_height;
      const uint32_t out_w = (out_x + plan.tile_width > cfg->img_width)
                                 ? (cfg->img_width - out_x)
                                 : plan.tile_width;
      const uint32_t out_h = (out_y + plan.tile_height > cfg->img_height)
                                 ? (cfg->img_height - out_y)
                                 : plan.tile_height;

      const uint32_t in_x = (out_x > cfg->overlap) ? (out_x - cfg->overlap) : 0;
      const uint32_t in_y = (out_y > cfg->overlap) ? (out_y - cfg->overlap) : 0;
      uint32_t in_x_end = out_x + out_w + cfg->overlap;
      uint32_t in_y_end = out_y + out_h + cfg->overlap;
      if(in_x_end > cfg->img_width) in_x_end = cfg->img_width;
      if(in_y_end > cfg->img_height) in_y_end = cfg->img_height;

      dt_gpu_tile_rect_t rect;
      rect.in_x = in_x;
      rect.in_y = in_y;
      rect.in_w = in_x_end - in_x;
      rect.in_h = in_y_end - in_y;
      rect.out_x = out_x;
      rect.out_y = out_y;
      rect.out_w = out_w;
      rect.out_h = out_h;
      rect.valid_off_x = out_x - in_x;
      rect.valid_off_y = out_y - in_y;

      /* Set active logical dimensions on reused tile wrappers (tight row packing for current tile) */
      tile_in->width = rect.in_w;
      tile_in->height = rect.in_h;
      tile_in->stride_pixels = rect.in_w;

      tile_out->width = rect.in_w;
      tile_out->height = rect.in_h;
      tile_out->stride_pixels = rect.in_w;

      st = dt_gpu_image_upload_rect(ctx, tile_in, host_in, host_in_row_bytes,
                                    rect.in_x, rect.in_y, rect.in_w, rect.in_h);
      if(st != DT_GPU_OK) goto cleanup;

      st = dt_gpu_begin_batch(ctx);
      if(st != DT_GPU_OK) goto cleanup;

      st = tile_fn(ctx, tile_in, tile_out, &rect, user_data);
      if(st != DT_GPU_OK)
      {
        dt_gpu_end_batch(ctx, true);
        goto cleanup;
      }

      st = dt_gpu_end_batch(ctx, true);
      if(st != DT_GPU_OK) goto cleanup;

      st = dt_gpu_image_download_rect(ctx, tile_out, host_out, host_out_row_bytes,
                                      rect.out_x, rect.out_y,
                                      rect.valid_off_x, rect.valid_off_y,
                                      rect.out_w, rect.out_h);
      if(st != DT_GPU_OK) goto cleanup;
    }
  }

cleanup:
  dt_gpu_image_free(ctx, tile_in);
  dt_gpu_image_free(ctx, tile_out);
  /* Release large transient row-packing scratch so 200MP+ ops never hold idle RAM */
  if(ctx->pack_scratch_cap > (64ULL * 1024ULL * 1024ULL))
  {
    free(ctx->pack_scratch);
    ctx->pack_scratch = NULL;
    ctx->pack_scratch_cap = 0;
  }
  return st;
}

void dt_gpu_get_memory_stats(const dt_gpu_ctx_t *ctx,
                             uint64_t *out_current_bytes,
                             uint64_t *out_peak_bytes)
{
  if(!ctx) return;
  if(out_current_bytes) *out_current_bytes = ctx->current_mem_bytes;
  if(out_peak_bytes) *out_peak_bytes = ctx->peak_mem_bytes;
}

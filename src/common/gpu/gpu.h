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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DT_GPU_MAX_BINDINGS 8
#define DT_GPU_MAX_PARAMS_SIZE 4096

typedef enum dt_gpu_backend_type_t
{
  DT_GPU_BACKEND_AUTO = 0,
  DT_GPU_BACKEND_NONE = 1,
  DT_GPU_BACKEND_METAL = 2,
  DT_GPU_BACKEND_VULKAN = 3
} dt_gpu_backend_type_t;

typedef enum dt_gpu_memory_mode_t
{
  /* Best GPU bandwidth (MTLResourceStorageModePrivate on discrete GPUs,
     MTLResourceStorageModeShared on Apple Silicon UMA; VK DEVICE_LOCAL on Vulkan). */
  DT_GPU_MEM_DEVICE_PRIVATE = 0,
  /* CPU + GPU coherent shared memory (staging / small LUTs / UMA). */
  DT_GPU_MEM_HOST_SHARED = 1,
  /* Zero-copy wrap of a page-aligned host allocation on UMA (falls back to staging on discrete). */
  DT_GPU_MEM_HOST_NOCOPY = 2
} dt_gpu_memory_mode_t;

typedef enum dt_gpu_status_t
{
  DT_GPU_OK = 0,
  DT_GPU_ERR_UNAVAILABLE = -1,
  DT_GPU_ERR_INVALID_ARG = -2,
  DT_GPU_ERR_OOM = -3,
  DT_GPU_ERR_SHADER_LOAD = -4,
  DT_GPU_ERR_DISPATCH = -5,
  DT_GPU_ERR_SYNC = -6,
  DT_GPU_ERR_INTERNAL = -7
} dt_gpu_status_t;

typedef struct dt_gpu_device_info_t
{
  dt_gpu_backend_type_t backend;
  char name[256];
  char vendor[64];
  bool unified_memory;
  uint64_t total_vram;
  uint64_t available_vram;
  uint64_t max_buffer_size;
  uint32_t max_threadgroup_x;
  uint32_t max_threadgroup_y;
  uint32_t max_threadgroup_z;
  uint32_t max_threadgroup_mem;
} dt_gpu_device_info_t;

typedef struct dt_gpu_ctx_t dt_gpu_ctx_t;
typedef struct dt_gpu_buffer_t dt_gpu_buffer_t;
typedef struct dt_gpu_kernel_t dt_gpu_kernel_t;

typedef struct dt_gpu_image_t
{
  dt_gpu_buffer_t *buffer;
  uint32_t width;
  uint32_t height;
  uint32_t stride_pixels; /* pixels per row (>= width) */
  uint32_t bpp;           /* bytes per pixel (e.g. 16 for RGBA32F, 4 for R32F, 2 for R16U, 1 for R8U) */
} dt_gpu_image_t;

/* Resource binding for slots 1..8 (slot 0 is reserved for ConstantBuffer params). */
typedef struct dt_gpu_binding_t
{
  uint32_t slot; /* 1..8 matching [[vk::binding(slot, 0)]] and Metal [[buffer(slot)]] */
  dt_gpu_buffer_t *buffer;
  size_t offset;
} dt_gpu_binding_t;

/* 300MP+ memory-budgeted tiling plan */
typedef struct dt_gpu_tile_config_t
{
  uint32_t img_width;
  uint32_t img_height;
  uint32_t in_bpp;
  uint32_t out_bpp;
  float buffer_factor;     /* total equivalent full-tile buffers live concurrently (e.g. 2.5 for basic, 8.0 for diffuse) */
  uint64_t fixed_overhead; /* constant LUT/scratch bytes independent of tile size */
  uint32_t overlap;        /* halo border pixels required on each side */
  uint32_t align;          /* tile dimension alignment (e.g. 16 or 32) */
  uint64_t budget_override;/* 0 = auto from device available_vram * 0.70 */
} dt_gpu_tile_config_t;

typedef struct dt_gpu_tile_plan_t
{
  uint32_t tiles_x;
  uint32_t tiles_y;
  uint32_t tile_width;     /* interior good tile width */
  uint32_t tile_height;    /* interior good tile height */
  uint32_t max_tile_in_w;  /* max tile width including overlap */
  uint32_t max_tile_in_h;  /* max tile height including overlap */
  uint64_t est_peak_vram;
  bool needs_tiling;
} dt_gpu_tile_plan_t;

typedef struct dt_gpu_tile_rect_t
{
  uint32_t in_x, in_y, in_w, in_h;       /* region in full input image (with halo) */
  uint32_t out_x, out_y, out_w, out_h;   /* valid interior region in full output image */
  uint32_t valid_off_x, valid_off_y;     /* offset of valid interior inside tile buffer */
} dt_gpu_tile_rect_t;

/* Callback invoked per tile by dt_gpu_run_tiled_2d(). */
typedef dt_gpu_status_t (*dt_gpu_tile_fn_t)(dt_gpu_ctx_t *ctx,
                                            dt_gpu_image_t *tile_in,
                                            dt_gpu_image_t *tile_out,
                                            const dt_gpu_tile_rect_t *rect,
                                            void *user_data);

/* Lifecycle */
dt_gpu_ctx_t *dt_gpu_init(const char *shader_dir, dt_gpu_backend_type_t preferred);
void dt_gpu_shutdown(dt_gpu_ctx_t *ctx);
bool dt_gpu_is_ready(const dt_gpu_ctx_t *ctx);
dt_gpu_status_t dt_gpu_get_device_info(const dt_gpu_ctx_t *ctx, dt_gpu_device_info_t *out_info);
bool dt_gpu_is_legacy_igpu(const dt_gpu_ctx_t *ctx);
const char *dt_gpu_status_str(dt_gpu_status_t status);
const char *dt_gpu_backend_name(dt_gpu_backend_type_t backend);

/* Buffer management */
dt_gpu_buffer_t *dt_gpu_buffer_alloc(dt_gpu_ctx_t *ctx, size_t size_bytes, dt_gpu_memory_mode_t mode);
dt_gpu_buffer_t *dt_gpu_buffer_wrap_host(dt_gpu_ctx_t *ctx, void *host_ptr, size_t size_bytes);
void dt_gpu_buffer_free(dt_gpu_ctx_t *ctx, dt_gpu_buffer_t *buf);
size_t dt_gpu_buffer_size(const dt_gpu_buffer_t *buf);
bool dt_gpu_buffer_is_zero_copy(const dt_gpu_buffer_t *buf);
dt_gpu_status_t dt_gpu_buffer_upload(dt_gpu_ctx_t *ctx,
                                     dt_gpu_buffer_t *dst,
                                     const void *host_src,
                                     size_t size_bytes,
                                     size_t dst_offset);
dt_gpu_status_t dt_gpu_buffer_download(dt_gpu_ctx_t *ctx,
                                       dt_gpu_buffer_t *src,
                                       void *host_dst,
                                       size_t size_bytes,
                                       size_t src_offset);

/* Linear 2D image helpers (no 16,384 px texture dimension wall!) */
dt_gpu_image_t *dt_gpu_image_alloc(dt_gpu_ctx_t *ctx,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t bpp,
                                   dt_gpu_memory_mode_t mode);
void dt_gpu_image_free(dt_gpu_ctx_t *ctx, dt_gpu_image_t *img);

/* Upload a 2D rectangle from a large host image into a GPU tile image. */
dt_gpu_status_t dt_gpu_image_upload_rect(dt_gpu_ctx_t *ctx,
                                         dt_gpu_image_t *dst_tile,
                                         const void *host_base,
                                         size_t host_row_bytes,
                                         uint32_t src_x,
                                         uint32_t src_y,
                                         uint32_t width,
                                         uint32_t height);

/* Download a 2D interior rectangle from a GPU tile image back into a large host image. */
dt_gpu_status_t dt_gpu_image_download_rect(dt_gpu_ctx_t *ctx,
                                           dt_gpu_image_t *src_tile,
                                           void *host_base,
                                           size_t host_row_bytes,
                                           uint32_t dst_x,
                                           uint32_t dst_y,
                                           uint32_t tile_src_x,
                                           uint32_t tile_src_y,
                                           uint32_t width,
                                           uint32_t height);

/* Kernels (Slang-compiled Metal .metallib/.metal or Vulkan .spv) */
dt_gpu_kernel_t *dt_gpu_kernel_load(dt_gpu_ctx_t *ctx,
                                    const char *shader_name,
                                    const char *entry_name);

/* Command recording & dispatch */
dt_gpu_status_t dt_gpu_begin_batch(dt_gpu_ctx_t *ctx);
dt_gpu_status_t dt_gpu_dispatch_2d(dt_gpu_ctx_t *ctx,
                                   dt_gpu_kernel_t *kernel,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t local_x,
                                   uint32_t local_y,
                                   const void *params,
                                   size_t params_size,
                                   const dt_gpu_binding_t *bindings,
                                   uint32_t num_bindings);
dt_gpu_status_t dt_gpu_dispatch_1d(dt_gpu_ctx_t *ctx,
                                   dt_gpu_kernel_t *kernel,
                                   uint32_t count,
                                   uint32_t local_x,
                                   const void *params,
                                   size_t params_size,
                                   const dt_gpu_binding_t *bindings,
                                   uint32_t num_bindings);
dt_gpu_status_t dt_gpu_end_batch(dt_gpu_ctx_t *ctx, bool wait_complete);
dt_gpu_status_t dt_gpu_sync(dt_gpu_ctx_t *ctx);

/* 300MP+ tiling planner & executor */
dt_gpu_status_t dt_gpu_compute_tile_plan(const dt_gpu_ctx_t *ctx,
                                         const dt_gpu_tile_config_t *cfg,
                                         dt_gpu_tile_plan_t *out_plan);

dt_gpu_status_t dt_gpu_run_tiled_2d(dt_gpu_ctx_t *ctx,
                                    const dt_gpu_tile_config_t *cfg,
                                    const void *host_in,
                                    size_t host_in_row_bytes,
                                    void *host_out,
                                    size_t host_out_row_bytes,
                                    dt_gpu_tile_fn_t tile_fn,
                                    void *user_data,
                                    dt_gpu_tile_plan_t *out_plan);

/* Memory telemetry */
void dt_gpu_get_memory_stats(const dt_gpu_ctx_t *ctx,
                             uint64_t *out_current_bytes,
                             uint64_t *out_peak_bytes);

#ifdef __cplusplus
}
#endif

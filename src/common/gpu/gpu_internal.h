/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.
*/

#pragma once

#include "gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DT_GPU_KERNEL_CACHE_CAP 256

struct dt_gpu_buffer_t
{
  void *impl;
  size_t size_bytes;
  dt_gpu_memory_mode_t mode;
  bool zero_copy;
};

struct dt_gpu_kernel_t
{
  void *impl;
  char shader_name[128];
  char entry_name[128];
};

typedef struct dt_gpu_backend_vtable_t
{
  dt_gpu_backend_type_t type;
  void *(*init)(const char *shader_dir, dt_gpu_device_info_t *out_info);
  void (*shutdown)(void *backend_ctx);

  dt_gpu_buffer_t *(*buffer_alloc)(void *backend_ctx, size_t size_bytes, dt_gpu_memory_mode_t mode);
  dt_gpu_buffer_t *(*buffer_wrap_host)(void *backend_ctx, void *host_ptr, size_t size_bytes);
  void (*buffer_free)(void *backend_ctx, dt_gpu_buffer_t *buf);
  dt_gpu_status_t (*buffer_upload)(void *backend_ctx,
                                   dt_gpu_buffer_t *dst,
                                   const void *host_src,
                                   size_t size_bytes,
                                   size_t dst_offset);
  dt_gpu_status_t (*buffer_download)(void *backend_ctx,
                                     dt_gpu_buffer_t *src,
                                     void *host_dst,
                                     size_t size_bytes,
                                     size_t src_offset);

  void *(*kernel_load)(void *backend_ctx, const char *shader_dir, const char *shader_name, const char *entry_name);
  void (*kernel_free)(void *backend_ctx, void *kernel_impl);

  dt_gpu_status_t (*begin_batch)(void *backend_ctx);
  dt_gpu_status_t (*dispatch)(void *backend_ctx,
                              void *kernel_impl,
                              uint32_t grid_x,
                              uint32_t grid_y,
                              uint32_t grid_z,
                              uint32_t local_x,
                              uint32_t local_y,
                              uint32_t local_z,
                              const void *params,
                              size_t params_size,
                              const dt_gpu_binding_t *bindings,
                              uint32_t num_bindings);
  dt_gpu_status_t (*end_batch)(void *backend_ctx, bool wait_complete);
  dt_gpu_status_t (*sync)(void *backend_ctx);
} dt_gpu_backend_vtable_t;

struct dt_gpu_ctx_t
{
  const dt_gpu_backend_vtable_t *vtable;
  void *backend_ctx;
  dt_gpu_device_info_t info;
  char shader_dir[1024];

  dt_gpu_kernel_t *kernel_cache[DT_GPU_KERNEL_CACHE_CAP];
  uint32_t kernel_count;

  uint64_t current_mem_bytes;
  uint64_t peak_mem_bytes;

  /* Reusable host row-packing scratch buffer for strided 2D tile upload/download */
  uint8_t *pack_scratch;
  size_t pack_scratch_cap;
};

#ifdef __APPLE__
const dt_gpu_backend_vtable_t *dt_gpu_metal_get_vtable(void);
#endif

#if defined(DT_GPU_ENABLE_VULKAN) || defined(_WIN32) || defined(__linux__)
const dt_gpu_backend_vtable_t *dt_gpu_vulkan_get_vtable(void);
#endif

#ifdef __cplusplus
}
#endif

/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.
*/

#ifdef __APPLE__

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/vm_page_size.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_internal.h"

typedef struct dt_metal_ctx_t
{
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;

  /* Active batch state */
  id<MTLCommandBuffer> batch_cmd;
  id<MTLComputeCommandEncoder> batch_enc;
  uint32_t batch_dispatch_count;
  id<MTLCommandBuffer> last_submitted;

  /* Reusable staging buffer for discrete GPUs (Intel Mac AMD/Intel) */
  id<MTLBuffer> staging_buf;
  size_t staging_cap;

  bool unified_memory;
  size_t page_size;
} dt_metal_ctx_t;

typedef struct dt_metal_buf_t
{
  id<MTLBuffer> mtl_buf;
  bool is_private;
} dt_metal_buf_t;

typedef struct dt_metal_kernel_t
{
  id<MTLComputePipelineState> pso;
  id<MTLLibrary> library;
} dt_metal_kernel_t;

static id<MTLDevice> _pick_best_metal_device(void)
{
  NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
  id<MTLDevice> best = nil;

  /* Prefer discrete high-performance GPU (e.g., AMD Radeon Pro on Intel Mac)
     or Apple Silicon integrated UMA GPU. Avoid headless/low-power fallback if a faster GPU exists. */
  for(id<MTLDevice> dev in devices)
  {
    if(!best)
    {
      best = dev;
      continue;
    }
    if(best.isLowPower && !dev.isLowPower)
    {
      best = dev;
    }
    else if(best.isLowPower == dev.isLowPower
            && dev.recommendedMaxWorkingSetSize > best.recommendedMaxWorkingSetSize)
    {
      best = dev;
    }
  }

  if(!best) best = MTLCreateSystemDefaultDevice();
  return best;
}

#define DT_METAL_STAGING_MAX_CHUNK (64ULL * 1024ULL * 1024ULL)

static id<MTLBuffer> _ensure_staging(dt_metal_ctx_t *m, size_t needed)
{
  if(needed > DT_METAL_STAGING_MAX_CHUNK) needed = DT_METAL_STAGING_MAX_CHUNK;
  if(m->staging_buf && m->staging_cap >= needed) return m->staging_buf;

  /* Grow in 8 MB increments, capped at 64 MB so wired RAM stays tiny and WindowServer never stutters */
  const size_t gran = 8ULL * 1024ULL * 1024ULL;
  size_t alloc_size = ((needed + gran - 1) / gran) * gran;
  if(alloc_size > DT_METAL_STAGING_MAX_CHUNK) alloc_size = DT_METAL_STAGING_MAX_CHUNK;

  m->staging_buf = [m->device newBufferWithLength:alloc_size
                                          options:MTLResourceStorageModeShared];
  if(!m->staging_buf)
  {
    m->staging_buf = [m->device newBufferWithLength:needed
                                            options:MTLResourceStorageModeShared];
    m->staging_cap = m->staging_buf ? needed : 0;
  }
  else
  {
    m->staging_cap = alloc_size;
  }
  return m->staging_buf;
}

static void *_metal_init(const char *shader_dir, dt_gpu_device_info_t *out_info)
{
  (void)shader_dir;
  @autoreleasepool
  {
    id<MTLDevice> dev = _pick_best_metal_device();
    if(!dev) return NULL;

    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if(!queue) return NULL;

    dt_metal_ctx_t *m = new dt_metal_ctx_t();
    memset(m, 0, sizeof(*m));
    m->device = dev;
    m->queue = queue;
    m->unified_memory = dev.hasUnifiedMemory ? true : false;
    m->page_size = (size_t)vm_page_size;

    if(out_info)
    {
      memset(out_info, 0, sizeof(*out_info));
      out_info->backend = DT_GPU_BACKEND_METAL;
      snprintf(out_info->name, sizeof(out_info->name), "%s", dev.name.UTF8String);
      snprintf(out_info->vendor, sizeof(out_info->vendor), "%s",
               m->unified_memory ? "Apple/UMA" : "Apple/Discrete");
      out_info->unified_memory = m->unified_memory;
      out_info->total_vram = (uint64_t)dev.recommendedMaxWorkingSetSize;
      out_info->available_vram = out_info->total_vram;
      out_info->max_buffer_size = (uint64_t)dev.maxBufferLength;
      MTLSize tg = dev.maxThreadsPerThreadgroup;
      out_info->max_threadgroup_x = (uint32_t)tg.width;
      out_info->max_threadgroup_y = (uint32_t)tg.height;
      out_info->max_threadgroup_z = (uint32_t)tg.depth;
      out_info->max_threadgroup_mem = (uint32_t)dev.maxThreadgroupMemoryLength;
    }

    return m;
  }
}

static dt_gpu_status_t _metal_sync(void *backend_ctx)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m) return DT_GPU_ERR_INVALID_ARG;

  @autoreleasepool
  {
    if(m->batch_enc)
    {
      [m->batch_enc endEncoding];
      m->batch_enc = nil;
    }
    if(m->batch_cmd)
    {
      [m->batch_cmd commit];
      m->last_submitted = m->batch_cmd;
      m->batch_cmd = nil;
      m->batch_dispatch_count = 0;
    }
    if(m->last_submitted)
    {
      [m->last_submitted waitUntilCompleted];
      MTLCommandBufferStatus st = m->last_submitted.status;
      NSError *err = m->last_submitted.error;
      m->last_submitted = nil;
      if(st == MTLCommandBufferStatusError)
      {
        fprintf(stderr, "[dt_gpu/metal] command buffer error: %s\n",
                err ? err.localizedDescription.UTF8String : "unknown");
        return DT_GPU_ERR_SYNC;
      }
    }
    return DT_GPU_OK;
  }
}

static void _metal_shutdown(void *backend_ctx)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m) return;

  @autoreleasepool
  {
    _metal_sync(m);
    m->staging_buf = nil;
    m->queue = nil;
    m->device = nil;
    delete m;
  }
}

static dt_gpu_buffer_t *_metal_buffer_alloc(void *backend_ctx, size_t size_bytes, dt_gpu_memory_mode_t mode)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m || size_bytes == 0) return NULL;

  @autoreleasepool
  {
    /* On Apple Silicon UMA, StorageModeShared gives full GPU speed AND zero-copy CPU access.
       On discrete Intel Mac GPUs (e.g., AMD W6600M), StorageModePrivate gives full VRAM bandwidth. */
    const bool use_private = (!m->unified_memory && mode == DT_GPU_MEM_DEVICE_PRIVATE);
    MTLResourceOptions opts = use_private ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared;

    id<MTLBuffer> mtl_buf = [m->device newBufferWithLength:size_bytes options:opts];
    if(!mtl_buf) return NULL;

    dt_metal_buf_t *mb = new dt_metal_buf_t();
    mb->mtl_buf = mtl_buf;
    mb->is_private = use_private;

    dt_gpu_buffer_t *buf = (dt_gpu_buffer_t *)calloc(1, sizeof(dt_gpu_buffer_t));
    if(!buf)
    {
      mb->mtl_buf = nil;
      delete mb;
      return NULL;
    }
    buf->impl = mb;
    buf->size_bytes = size_bytes;
    buf->mode = mode;
    buf->zero_copy = false;
    return buf;
  }
}

static dt_gpu_status_t _metal_buffer_upload(void *backend_ctx,
                                            dt_gpu_buffer_t *dst,
                                            const void *host_src,
                                            size_t size_bytes,
                                            size_t dst_offset);

static dt_gpu_buffer_t *_metal_buffer_wrap_host(void *backend_ctx, void *host_ptr, size_t size_bytes)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m || !host_ptr || size_bytes == 0) return NULL;

  @autoreleasepool
  {
    /* Zero-copy host wrapping requires UMA + page-aligned pointer & size */
    const uintptr_t addr = (uintptr_t)host_ptr;
    const bool page_aligned = ((addr % m->page_size) == 0) && ((size_bytes % m->page_size) == 0);

    if(m->unified_memory && page_aligned)
    {
      id<MTLBuffer> mtl_buf = [m->device newBufferWithBytesNoCopy:host_ptr
                                                           length:size_bytes
                                                          options:MTLResourceStorageModeShared
                                                      deallocator:nil];
      if(mtl_buf)
      {
        dt_metal_buf_t *mb = new dt_metal_buf_t();
        mb->mtl_buf = mtl_buf;
        mb->is_private = false;

        dt_gpu_buffer_t *buf = (dt_gpu_buffer_t *)calloc(1, sizeof(dt_gpu_buffer_t));
        if(!buf)
        {
          mb->mtl_buf = nil;
          delete mb;
          return NULL;
        }
        buf->impl = mb;
        buf->size_bytes = size_bytes;
        buf->mode = DT_GPU_MEM_HOST_NOCOPY;
        buf->zero_copy = true;
        return buf;
      }
    }

    /* Fallback for discrete GPU or unaligned host memory: allocate normal GPU buffer and upload */
    dt_gpu_buffer_t *buf = _metal_buffer_alloc(backend_ctx, size_bytes, DT_GPU_MEM_DEVICE_PRIVATE);
    if(!buf) return NULL;

    dt_metal_buf_t *mb = (dt_metal_buf_t *)buf->impl;
    if(!mb->is_private)
    {
      memcpy(mb->mtl_buf.contents, host_ptr, size_bytes);
    }
    else
    {
      if(_metal_buffer_upload(m, buf, host_ptr, size_bytes, 0) != DT_GPU_OK)
      {
        mb->mtl_buf = nil;
        delete mb;
        free(buf);
        return NULL;
      }
    }
    return buf;
  }
}

static void _metal_buffer_free(void *backend_ctx, dt_gpu_buffer_t *buf)
{
  (void)backend_ctx;
  if(!buf) return;
  @autoreleasepool
  {
    dt_metal_buf_t *mb = (dt_metal_buf_t *)buf->impl;
    if(mb)
    {
      mb->mtl_buf = nil;
      delete mb;
    }
    free(buf);
  }
}

static dt_gpu_status_t _metal_buffer_upload(void *backend_ctx,
                                            dt_gpu_buffer_t *dst,
                                            const void *host_src,
                                            size_t size_bytes,
                                            size_t dst_offset)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  dt_metal_buf_t *mb = (dt_metal_buf_t *)dst->impl;

  @autoreleasepool
  {
    /* Ensure any pending GPU reads/writes complete before touching host-visible or staging memory */
    if(m->batch_cmd || m->last_submitted) _metal_sync(m);

    if(!mb->is_private)
    {
      memcpy((uint8_t *)mb->mtl_buf.contents + dst_offset, host_src, size_bytes);
      return DT_GPU_OK;
    }

    size_t offset = 0;
    while(offset < size_bytes)
    {
      const size_t rem = size_bytes - offset;
      const size_t chunk = (rem > DT_METAL_STAGING_MAX_CHUNK) ? DT_METAL_STAGING_MAX_CHUNK : rem;
      id<MTLBuffer> stg = _ensure_staging(m, chunk);
      if(!stg) return DT_GPU_ERR_OOM;

      memcpy(stg.contents, (const uint8_t *)host_src + offset, chunk);

      id<MTLCommandBuffer> cmd = [m->queue commandBuffer];
      id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
      [blit copyFromBuffer:stg sourceOffset:0 toBuffer:mb->mtl_buf destinationOffset:(dst_offset + offset) size:chunk];
      [blit endEncoding];
      [cmd commit];
      [cmd waitUntilCompleted];
      if(cmd.status == MTLCommandBufferStatusError) return DT_GPU_ERR_SYNC;

      offset += chunk;
    }
    return DT_GPU_OK;
  }
}

static dt_gpu_status_t _metal_buffer_download(void *backend_ctx,
                                              dt_gpu_buffer_t *src,
                                              void *host_dst,
                                              size_t size_bytes,
                                              size_t src_offset)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  dt_metal_buf_t *mb = (dt_metal_buf_t *)src->impl;

  @autoreleasepool
  {
    if(m->batch_cmd || m->last_submitted) _metal_sync(m);

    if(!mb->is_private)
    {
      memcpy(host_dst, (const uint8_t *)mb->mtl_buf.contents + src_offset, size_bytes);
      return DT_GPU_OK;
    }

    size_t offset = 0;
    while(offset < size_bytes)
    {
      const size_t rem = size_bytes - offset;
      const size_t chunk = (rem > DT_METAL_STAGING_MAX_CHUNK) ? DT_METAL_STAGING_MAX_CHUNK : rem;
      id<MTLBuffer> stg = _ensure_staging(m, chunk);
      if(!stg) return DT_GPU_ERR_OOM;

      id<MTLCommandBuffer> cmd = [m->queue commandBuffer];
      id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
      [blit copyFromBuffer:mb->mtl_buf sourceOffset:(src_offset + offset) toBuffer:stg destinationOffset:0 size:chunk];
      [blit endEncoding];
      [cmd commit];
      [cmd waitUntilCompleted];
      if(cmd.status == MTLCommandBufferStatusError) return DT_GPU_ERR_SYNC;

      memcpy((uint8_t *)host_dst + offset, stg.contents, chunk);
      offset += chunk;
    }
    return DT_GPU_OK;
  }
}

static id<MTLLibrary> _try_load_metallib(id<MTLDevice> dev, const char *path)
{
  NSString *nsPath = [NSString stringWithUTF8String:path];
  if(![[NSFileManager defaultManager] fileExistsAtPath:nsPath]) return nil;
  NSError *err = nil;
  id<MTLLibrary> lib = nil;
#if defined(__MAC_11_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_11_0
  if(@available(macOS 11.0, *))
  {
    NSURL *url = [NSURL fileURLWithPath:nsPath];
    lib = [dev newLibraryWithURL:url error:&err];
  }
  else
#endif
  {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    lib = [dev newLibraryWithFile:nsPath error:&err];
#pragma clang diagnostic pop
  }
  if(!lib && err)
  {
    fprintf(stderr, "[dt_gpu/metal] failed to load metallib %s: %s\n",
            path, err.localizedDescription.UTF8String);
  }
  return lib;
}

static id<MTLLibrary> _try_compile_msl(id<MTLDevice> dev, const char *path)
{
  NSString *nsPath = [NSString stringWithUTF8String:path];
  if(![[NSFileManager defaultManager] fileExistsAtPath:nsPath]) return nil;
  NSError *err = nil;
  NSString *src = [NSString stringWithContentsOfFile:nsPath encoding:NSUTF8StringEncoding error:&err];
  if(!src) return nil;

  MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
#if defined(__MAC_15_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= __MAC_15_0
  if(@available(macOS 15.0, *))
  {
    opts.mathMode = MTLMathModeSafe; /* Preserve IEEE-754 precision for color science */
  }
  else
#endif
  {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
  }
  id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
  if(!lib && err)
  {
    fprintf(stderr, "[dt_gpu/metal] MSL compile error (%s): %s\n",
            path, err.localizedDescription.UTF8String);
  }
  return lib;
}

static void *_metal_kernel_load(void *backend_ctx,
                                const char *shader_dir,
                                const char *shader_name,
                                const char *entry_name)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m || !shader_dir || !shader_name || !entry_name) return NULL;

  @autoreleasepool
  {
    char path[1536];
    id<MTLLibrary> lib = nil;

    /* Search order:
       1. <dir>/<shader>.<entry>.metallib
       2. <dir>/<shader>.metallib
       3. <dir>/<shader>.<entry>.metal
       4. <dir>/<shader>.metal */
    snprintf(path, sizeof(path), "%s/%s.%s.metallib", shader_dir, shader_name, entry_name);
    lib = _try_load_metallib(m->device, path);

    if(!lib)
    {
      snprintf(path, sizeof(path), "%s/%s.metallib", shader_dir, shader_name);
      lib = _try_load_metallib(m->device, path);
    }
    if(!lib)
    {
      snprintf(path, sizeof(path), "%s/%s.%s.metal", shader_dir, shader_name, entry_name);
      lib = _try_compile_msl(m->device, path);
    }
    if(!lib)
    {
      snprintf(path, sizeof(path), "%s/%s.metal", shader_dir, shader_name);
      lib = _try_compile_msl(m->device, path);
    }

    if(!lib)
    {
      fprintf(stderr, "[dt_gpu/metal] shader not found for %s::%s in %s\n",
              shader_name, entry_name, shader_dir);
      return NULL;
    }

    NSString *fnName = [NSString stringWithUTF8String:entry_name];
    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
    if(!fn)
    {
      fprintf(stderr, "[dt_gpu/metal] entry point '%s' not found in %s\n", entry_name, shader_name);
      return NULL;
    }

    NSError *err = nil;
    id<MTLComputePipelineState> pso = [m->device newComputePipelineStateWithFunction:fn error:&err];
    if(!pso)
    {
      fprintf(stderr, "[dt_gpu/metal] pipeline creation failed for %s::%s: %s\n",
              shader_name, entry_name, err ? err.localizedDescription.UTF8String : "unknown");
      return NULL;
    }

    dt_metal_kernel_t *k = new dt_metal_kernel_t();
    k->pso = pso;
    k->library = lib;
    return k;
  }
}

static void _metal_kernel_free(void *backend_ctx, void *kernel_impl)
{
  (void)backend_ctx;
  if(!kernel_impl) return;
  @autoreleasepool
  {
    dt_metal_kernel_t *k = (dt_metal_kernel_t *)kernel_impl;
    k->pso = nil;
    k->library = nil;
    delete k;
  }
}

static dt_gpu_status_t _metal_begin_batch(void *backend_ctx)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m) return DT_GPU_ERR_INVALID_ARG;

  @autoreleasepool
  {
    if(m->batch_cmd) return DT_GPU_OK; /* already inside batch */
    m->batch_cmd = [m->queue commandBuffer];
    if(!m->batch_cmd) return DT_GPU_ERR_INTERNAL;
    m->batch_enc = [m->batch_cmd computeCommandEncoder];
    if(!m->batch_enc)
    {
      m->batch_cmd = nil;
      return DT_GPU_ERR_INTERNAL;
    }
    m->batch_dispatch_count = 0;
    return DT_GPU_OK;
  }
}

static dt_gpu_status_t _metal_dispatch(void *backend_ctx,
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
                                       uint32_t num_bindings)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  dt_metal_kernel_t *k = (dt_metal_kernel_t *)kernel_impl;
  if(!m || !k) return DT_GPU_ERR_INVALID_ARG;

  @autoreleasepool
  {
    const bool ephemeral_batch = (m->batch_cmd == nil);
    if(ephemeral_batch)
    {
      dt_gpu_status_t st = _metal_begin_batch(m);
      if(st != DT_GPU_OK) return st;
    }

    if(m->batch_dispatch_count > 0)
    {
      /* Ensure prior compute writes are visible to subsequent compute passes in the same batch */
      [m->batch_enc memoryBarrierWithScope:MTLBarrierScopeBuffers];
    }

    [m->batch_enc setComputePipelineState:k->pso];

    /* Slot 0: Uniform ConstantBuffer params */
    if(params && params_size > 0)
    {
      [m->batch_enc setBytes:params length:params_size atIndex:0];
    }

    /* Slots 1..8: Storage Buffers */
    for(uint32_t i = 0; i < num_bindings; i++)
    {
      if(!bindings[i].buffer) return DT_GPU_ERR_INVALID_ARG;
      dt_metal_buf_t *mb = (dt_metal_buf_t *)bindings[i].buffer->impl;
      [m->batch_enc setBuffer:mb->mtl_buf offset:bindings[i].offset atIndex:bindings[i].slot];
    }

    MTLSize threadgroups = MTLSizeMake(grid_x, grid_y, grid_z);
    MTLSize threadsPerGroup = MTLSizeMake(local_x, local_y, local_z);
    [m->batch_enc dispatchThreadgroups:threadgroups threadsPerThreadgroup:threadsPerGroup];
    m->batch_dispatch_count++;

    if(ephemeral_batch)
    {
      [m->batch_enc endEncoding];
      m->batch_enc = nil;
      [m->batch_cmd commit];
      m->last_submitted = m->batch_cmd;
      m->batch_cmd = nil;
      m->batch_dispatch_count = 0;
    }

    return DT_GPU_OK;
  }
}

static dt_gpu_status_t _metal_end_batch(void *backend_ctx, bool wait_complete)
{
  dt_metal_ctx_t *m = (dt_metal_ctx_t *)backend_ctx;
  if(!m) return DT_GPU_ERR_INVALID_ARG;

  @autoreleasepool
  {
    if(m->batch_enc)
    {
      [m->batch_enc endEncoding];
      m->batch_enc = nil;
    }
    if(m->batch_cmd)
    {
      [m->batch_cmd commit];
      m->last_submitted = m->batch_cmd;
      m->batch_cmd = nil;
      m->batch_dispatch_count = 0;
    }
    if(wait_complete)
    {
      return _metal_sync(m);
    }
    return DT_GPU_OK;
  }
}

static const dt_gpu_backend_vtable_t _metal_vtable = {
  .type = DT_GPU_BACKEND_METAL,
  .init = _metal_init,
  .shutdown = _metal_shutdown,
  .buffer_alloc = _metal_buffer_alloc,
  .buffer_wrap_host = _metal_buffer_wrap_host,
  .buffer_free = _metal_buffer_free,
  .buffer_upload = _metal_buffer_upload,
  .buffer_download = _metal_buffer_download,
  .kernel_load = _metal_kernel_load,
  .kernel_free = _metal_kernel_free,
  .begin_batch = _metal_begin_batch,
  .dispatch = _metal_dispatch,
  .end_batch = _metal_end_batch,
  .sync = _metal_sync,
};

const dt_gpu_backend_vtable_t *dt_gpu_metal_get_vtable(void)
{
  return &_metal_vtable;
}

#endif /* __APPLE__ */

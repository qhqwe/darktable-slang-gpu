/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.
*/

#if defined(DT_GPU_ENABLE_VULKAN) || defined(_WIN32) || defined(__linux__)

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <dlfcn.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_internal.h"

#define DT_VK_UBO_RING_SIZE (4U * 1024U * 1024U) /* 4 MB uniform ring per batch */
#define DT_VK_MAX_SETS_PER_BATCH 512U

typedef struct dt_vk_fn_t
{
  PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
  PFN_vkCreateInstance vkCreateInstance;
  PFN_vkDestroyInstance vkDestroyInstance;
  PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;
  PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties;
  PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
  PFN_vkGetPhysicalDeviceMemoryProperties2 vkGetPhysicalDeviceMemoryProperties2;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties;
  PFN_vkCreateDevice vkCreateDevice;
  PFN_vkDestroyDevice vkDestroyDevice;
  PFN_vkGetDeviceQueue vkGetDeviceQueue;
  PFN_vkCreateBuffer vkCreateBuffer;
  PFN_vkDestroyBuffer vkDestroyBuffer;
  PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
  PFN_vkAllocateMemory vkAllocateMemory;
  PFN_vkFreeMemory vkFreeMemory;
  PFN_vkBindBufferMemory vkBindBufferMemory;
  PFN_vkMapMemory vkMapMemory;
  PFN_vkUnmapMemory vkUnmapMemory;
  PFN_vkCreateCommandPool vkCreateCommandPool;
  PFN_vkDestroyCommandPool vkDestroyCommandPool;
  PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers;
  PFN_vkFreeCommandBuffers vkFreeCommandBuffers;
  PFN_vkResetCommandBuffer vkResetCommandBuffer;
  PFN_vkBeginCommandBuffer vkBeginCommandBuffer;
  PFN_vkEndCommandBuffer vkEndCommandBuffer;
  PFN_vkCmdCopyBuffer vkCmdCopyBuffer;
  PFN_vkCmdBindPipeline vkCmdBindPipeline;
  PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets;
  PFN_vkCmdDispatch vkCmdDispatch;
  PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier;
  PFN_vkQueueSubmit vkQueueSubmit;
  PFN_vkQueueWaitIdle vkQueueWaitIdle;
  PFN_vkCreateFence vkCreateFence;
  PFN_vkDestroyFence vkDestroyFence;
  PFN_vkWaitForFences vkWaitForFences;
  PFN_vkResetFences vkResetFences;
  PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout;
  PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout;
  PFN_vkCreatePipelineLayout vkCreatePipelineLayout;
  PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout;
  PFN_vkCreateDescriptorPool vkCreateDescriptorPool;
  PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool;
  PFN_vkResetDescriptorPool vkResetDescriptorPool;
  PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets;
  PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets;
  PFN_vkCreateShaderModule vkCreateShaderModule;
  PFN_vkDestroyShaderModule vkDestroyShaderModule;
  PFN_vkCreateComputePipelines vkCreateComputePipelines;
  PFN_vkDestroyPipeline vkDestroyPipeline;
} dt_vk_fn_t;

typedef struct dt_vk_buf_t
{
  VkBuffer buffer;
  VkDeviceMemory memory;
  void *mapped;
  bool host_visible;
} dt_vk_buf_t;

typedef struct dt_vk_kernel_t
{
  VkShaderModule module;
  VkPipeline pipeline;
} dt_vk_kernel_t;

typedef struct dt_vk_ctx_t
{
#ifdef _WIN32
  HMODULE loader_lib;
#else
  void *loader_lib;
#endif
  dt_vk_fn_t fn;

  VkInstance instance;
  VkPhysicalDevice phys;
  VkDevice device;
  uint32_t queue_family;
  VkQueue queue;

  VkPhysicalDeviceProperties props;
  VkPhysicalDeviceMemoryProperties mem_props;
  uint32_t ubo_align;

  VkCommandPool cmd_pool;
  VkCommandBuffer batch_cmd;
  VkCommandBuffer copy_cmd;
  VkFence fence;
  bool batch_recording;
  uint32_t batch_dispatches;

  VkDescriptorSetLayout dsl;
  VkPipelineLayout pipe_layout;
  VkDescriptorPool desc_pool;

  /* Ring buffer for slot 0 Uniform ConstantBuffer params */
  dt_vk_buf_t ubo_ring;
  uint32_t ubo_offset;

  /* Reusable host-visible staging buffer for DEVICE_LOCAL DMA */
  dt_vk_buf_t staging;
  size_t staging_cap;
} dt_vk_ctx_t;

#define LOAD_INST_FN(v, name) \
  do { (v)->fn.name = (PFN_##name)(v)->fn.vkGetInstanceProcAddr((v)->instance, #name); \
       if(!(v)->fn.name) return false; } while(0)

static bool _vk_load_library(dt_vk_ctx_t *v)
{
#ifdef _WIN32
  v->loader_lib = LoadLibraryA("vulkan-1.dll");
  if(!v->loader_lib) return false;
  v->fn.vkGetInstanceProcAddr =
      (PFN_vkGetInstanceProcAddr)GetProcAddress(v->loader_lib, "vkGetInstanceProcAddr");
#elif defined(__APPLE__)
  {
    const char *lib_env = getenv("DT_VULKAN_LIBRARY");
    if(lib_env && lib_env[0]) v->loader_lib = dlopen(lib_env, RTLD_NOW | RTLD_LOCAL);
  }
  if(!v->loader_lib) v->loader_lib = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
  if(!v->loader_lib) v->loader_lib = dlopen("libMoltenVK.dylib", RTLD_NOW | RTLD_LOCAL);
  if(!v->loader_lib) return false;
  v->fn.vkGetInstanceProcAddr =
      (PFN_vkGetInstanceProcAddr)dlsym(v->loader_lib, "vkGetInstanceProcAddr");
#else
  v->loader_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if(!v->loader_lib) return false;
  v->fn.vkGetInstanceProcAddr =
      (PFN_vkGetInstanceProcAddr)dlsym(v->loader_lib, "vkGetInstanceProcAddr");
#endif
  if(!v->fn.vkGetInstanceProcAddr) return false;
  v->fn.vkCreateInstance =
      (PFN_vkCreateInstance)v->fn.vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
  return v->fn.vkCreateInstance != NULL;
}

static bool _vk_load_functions(dt_vk_ctx_t *v)
{
  LOAD_INST_FN(v, vkDestroyInstance);
  LOAD_INST_FN(v, vkEnumeratePhysicalDevices);
  LOAD_INST_FN(v, vkGetPhysicalDeviceProperties);
  LOAD_INST_FN(v, vkGetPhysicalDeviceMemoryProperties);
  v->fn.vkGetPhysicalDeviceMemoryProperties2 =
      (PFN_vkGetPhysicalDeviceMemoryProperties2)v->fn.vkGetInstanceProcAddr(
          v->instance, "vkGetPhysicalDeviceMemoryProperties2");
  LOAD_INST_FN(v, vkGetPhysicalDeviceQueueFamilyProperties);
  LOAD_INST_FN(v, vkCreateDevice);
  LOAD_INST_FN(v, vkDestroyDevice);
  LOAD_INST_FN(v, vkGetDeviceQueue);
  LOAD_INST_FN(v, vkCreateBuffer);
  LOAD_INST_FN(v, vkDestroyBuffer);
  LOAD_INST_FN(v, vkGetBufferMemoryRequirements);
  LOAD_INST_FN(v, vkAllocateMemory);
  LOAD_INST_FN(v, vkFreeMemory);
  LOAD_INST_FN(v, vkBindBufferMemory);
  LOAD_INST_FN(v, vkMapMemory);
  LOAD_INST_FN(v, vkUnmapMemory);
  LOAD_INST_FN(v, vkCreateCommandPool);
  LOAD_INST_FN(v, vkDestroyCommandPool);
  LOAD_INST_FN(v, vkAllocateCommandBuffers);
  LOAD_INST_FN(v, vkFreeCommandBuffers);
  LOAD_INST_FN(v, vkResetCommandBuffer);
  LOAD_INST_FN(v, vkBeginCommandBuffer);
  LOAD_INST_FN(v, vkEndCommandBuffer);
  LOAD_INST_FN(v, vkCmdCopyBuffer);
  LOAD_INST_FN(v, vkCmdBindPipeline);
  LOAD_INST_FN(v, vkCmdBindDescriptorSets);
  LOAD_INST_FN(v, vkCmdDispatch);
  LOAD_INST_FN(v, vkCmdPipelineBarrier);
  LOAD_INST_FN(v, vkQueueSubmit);
  LOAD_INST_FN(v, vkQueueWaitIdle);
  LOAD_INST_FN(v, vkCreateFence);
  LOAD_INST_FN(v, vkDestroyFence);
  LOAD_INST_FN(v, vkWaitForFences);
  LOAD_INST_FN(v, vkResetFences);
  LOAD_INST_FN(v, vkCreateDescriptorSetLayout);
  LOAD_INST_FN(v, vkDestroyDescriptorSetLayout);
  LOAD_INST_FN(v, vkCreatePipelineLayout);
  LOAD_INST_FN(v, vkDestroyPipelineLayout);
  LOAD_INST_FN(v, vkCreateDescriptorPool);
  LOAD_INST_FN(v, vkDestroyDescriptorPool);
  LOAD_INST_FN(v, vkResetDescriptorPool);
  LOAD_INST_FN(v, vkAllocateDescriptorSets);
  LOAD_INST_FN(v, vkUpdateDescriptorSets);
  LOAD_INST_FN(v, vkCreateShaderModule);
  LOAD_INST_FN(v, vkDestroyShaderModule);
  LOAD_INST_FN(v, vkCreateComputePipelines);
  LOAD_INST_FN(v, vkDestroyPipeline);
  return true;
}

static uint32_t _vk_find_mem_type(const dt_vk_ctx_t *v, uint32_t type_bits, VkMemoryPropertyFlags req)
{
  for(uint32_t i = 0; i < v->mem_props.memoryTypeCount; i++)
  {
    if((type_bits & (1U << i)) && (v->mem_props.memoryTypes[i].propertyFlags & req) == req)
      return i;
  }
  return UINT32_MAX;
}

static bool _vk_create_raw_buf(dt_vk_ctx_t *v,
                               size_t size,
                               VkBufferUsageFlags usage,
                               VkMemoryPropertyFlags mem_flags,
                               bool map_persistent,
                               dt_vk_buf_t *out)
{
  memset(out, 0, sizeof(*out));
  VkBufferCreateInfo bci = { 0 };
  bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bci.size = (VkDeviceSize)size;
  bci.usage = usage;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

  if(v->fn.vkCreateBuffer(v->device, &bci, NULL, &out->buffer) != VK_SUCCESS)
    return false;

  VkMemoryRequirements req;
  v->fn.vkGetBufferMemoryRequirements(v->device, out->buffer, &req);

  uint32_t mem_idx = _vk_find_mem_type(v, req.memoryTypeBits, mem_flags);
  if(mem_idx == UINT32_MAX)
  {
    v->fn.vkDestroyBuffer(v->device, out->buffer, NULL);
    out->buffer = VK_NULL_HANDLE;
    return false;
  }

  VkMemoryAllocateInfo mai = { 0 };
  mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = mem_idx;

  if(v->fn.vkAllocateMemory(v->device, &mai, NULL, &out->memory) != VK_SUCCESS)
  {
    v->fn.vkDestroyBuffer(v->device, out->buffer, NULL);
    out->buffer = VK_NULL_HANDLE;
    return false;
  }

  if(v->fn.vkBindBufferMemory(v->device, out->buffer, out->memory, 0) != VK_SUCCESS)
  {
    v->fn.vkFreeMemory(v->device, out->memory, NULL);
    v->fn.vkDestroyBuffer(v->device, out->buffer, NULL);
    memset(out, 0, sizeof(*out));
    return false;
  }

  out->host_visible = (mem_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
  if(map_persistent && out->host_visible)
  {
    if(v->fn.vkMapMemory(v->device, out->memory, 0, (VkDeviceSize)size, 0, &out->mapped) != VK_SUCCESS)
    {
      v->fn.vkFreeMemory(v->device, out->memory, NULL);
      v->fn.vkDestroyBuffer(v->device, out->buffer, NULL);
      memset(out, 0, sizeof(*out));
      return false;
    }
  }
  return true;
}

static void _vk_destroy_raw_buf(dt_vk_ctx_t *v, dt_vk_buf_t *b)
{
  if(!b) return;
  if(b->mapped && b->memory)
    v->fn.vkUnmapMemory(v->device, b->memory);
  if(b->buffer)
    v->fn.vkDestroyBuffer(v->device, b->buffer, NULL);
  if(b->memory)
    v->fn.vkFreeMemory(v->device, b->memory, NULL);
  memset(b, 0, sizeof(*b));
}

#define DT_VK_STAGING_MAX_CHUNK (64ULL * 1024ULL * 1024ULL)

static bool _vk_ensure_staging(dt_vk_ctx_t *v, size_t needed)
{
  if(needed > DT_VK_STAGING_MAX_CHUNK) needed = DT_VK_STAGING_MAX_CHUNK;
  if(v->staging.buffer && v->staging_cap >= needed) return true;
  _vk_destroy_raw_buf(v, &v->staging);
  v->staging_cap = 0;

  const size_t gran = 16ULL * 1024ULL * 1024ULL;
  const size_t alloc_size = ((needed + gran - 1) / gran) * gran;

  const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

  if(_vk_create_raw_buf(v, alloc_size, usage, flags, true, &v->staging))
  {
    v->staging_cap = alloc_size;
    return true;
  }
  if(_vk_create_raw_buf(v, needed, usage, flags, true, &v->staging))
  {
    v->staging_cap = needed;
    return true;
  }
  return false;
}

static void _vk_shutdown(void *backend_ctx);

static void *_vk_init(const char *shader_dir, dt_gpu_device_info_t *out_info)
{
  (void)shader_dir;
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)calloc(1, sizeof(dt_vk_ctx_t));
  if(!v) return NULL;

  if(!_vk_load_library(v))
  {
    free(v);
    return NULL;
  }

  VkApplicationInfo app = { 0 };
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.pApplicationName = "darktable";
  app.applicationVersion = VK_MAKE_VERSION(5, 8, 0);
  app.pEngineName = "dt_gpu";
  app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
  app.apiVersion = VK_API_VERSION_1_2;

  VkInstanceCreateInfo ici = { 0 };
  ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ici.pApplicationInfo = &app;

  if(v->fn.vkCreateInstance(&ici, NULL, &v->instance) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  if(!_vk_load_functions(v))
  {
    _vk_shutdown(v);
    return NULL;
  }

  uint32_t dev_count = 0;
  v->fn.vkEnumeratePhysicalDevices(v->instance, &dev_count, NULL);
  if(dev_count == 0)
  {
    _vk_shutdown(v);
    return NULL;
  }

  VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_count, sizeof(VkPhysicalDevice));
  v->fn.vkEnumeratePhysicalDevices(v->instance, &dev_count, devs);

  VkPhysicalDevice best_dev = VK_NULL_HANDLE;
  uint32_t best_qf = UINT32_MAX;
  int best_score = -1;

  for(uint32_t i = 0; i < dev_count; i++)
  {
    uint32_t qf_count = 0;
    v->fn.vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qf_count, NULL);
    VkQueueFamilyProperties *qfs = (VkQueueFamilyProperties *)calloc(qf_count, sizeof(VkQueueFamilyProperties));
    v->fn.vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qf_count, qfs);

    /* Prefer a dedicated Compute-only queue family so heavy image compute
       never contends with Windows DWM / GTK3 UI rendering on the graphics queue. */
    uint32_t compute_qf = UINT32_MAX;
    for(uint32_t q = 0; q < qf_count; q++)
    {
      if((qfs[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT))
      {
        compute_qf = q;
        break;
      }
    }
    if(compute_qf == UINT32_MAX)
    {
      for(uint32_t q = 0; q < qf_count; q++)
      {
        if(qfs[q].queueFlags & VK_QUEUE_COMPUTE_BIT)
        {
          compute_qf = q;
          break;
        }
      }
    }
    free(qfs);

    if(compute_qf == UINT32_MAX) continue;

    VkPhysicalDeviceProperties props;
    v->fn.vkGetPhysicalDeviceProperties(devs[i], &props);
    int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 100
              : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 50
              : 10;
    if(score > best_score)
    {
      best_score = score;
      best_dev = devs[i];
      best_qf = compute_qf;
    }
  }
  free(devs);

  if(best_dev == VK_NULL_HANDLE)
  {
    _vk_shutdown(v);
    return NULL;
  }

  v->phys = best_dev;
  v->queue_family = best_qf;
  v->fn.vkGetPhysicalDeviceProperties(v->phys, &v->props);
  v->fn.vkGetPhysicalDeviceMemoryProperties(v->phys, &v->mem_props);
  v->ubo_align = (uint32_t)v->props.limits.minUniformBufferOffsetAlignment;
  if(v->ubo_align < 64) v->ubo_align = 64;

  const float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = { 0 };
  qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  qci.queueFamilyIndex = v->queue_family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;

  VkDeviceCreateInfo dci = { 0 };
  dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;

  if(v->fn.vkCreateDevice(v->phys, &dci, NULL, &v->device) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  v->fn.vkGetDeviceQueue(v->device, v->queue_family, 0, &v->queue);

  /* Command pool & buffers */
  VkCommandPoolCreateInfo cpci = { 0 };
  cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpci.queueFamilyIndex = v->queue_family;
  if(v->fn.vkCreateCommandPool(v->device, &cpci, NULL, &v->cmd_pool) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  VkCommandBufferAllocateInfo cbai = { 0 };
  cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cbai.commandPool = v->cmd_pool;
  cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cbai.commandBufferCount = 2;
  VkCommandBuffer cbs[2];
  if(v->fn.vkAllocateCommandBuffers(v->device, &cbai, cbs) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }
  v->batch_cmd = cbs[0];
  v->copy_cmd = cbs[1];

  VkFenceCreateInfo fci = { 0 };
  fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if(v->fn.vkCreateFence(v->device, &fci, NULL, &v->fence) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  /* Descriptor Set 0 layout: binding 0 = Uniform Buffer, bindings 1..8 = Storage Buffers */
  VkDescriptorSetLayoutBinding bindings[1 + DT_GPU_MAX_BINDINGS];
  memset(bindings, 0, sizeof(bindings));
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  for(uint32_t i = 1; i <= DT_GPU_MAX_BINDINGS; i++)
  {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }

  VkDescriptorSetLayoutCreateInfo dslci = { 0 };
  dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  dslci.bindingCount = 1 + DT_GPU_MAX_BINDINGS;
  dslci.pBindings = bindings;
  if(v->fn.vkCreateDescriptorSetLayout(v->device, &dslci, NULL, &v->dsl) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  VkPipelineLayoutCreateInfo plci = { 0 };
  plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  plci.setLayoutCount = 1;
  plci.pSetLayouts = &v->dsl;
  if(v->fn.vkCreatePipelineLayout(v->device, &plci, NULL, &v->pipe_layout) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  VkDescriptorPoolSize pool_sizes[2] = {
    { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, DT_VK_MAX_SETS_PER_BATCH },
    { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, DT_VK_MAX_SETS_PER_BATCH * DT_GPU_MAX_BINDINGS },
  };
  VkDescriptorPoolCreateInfo dpci = { 0 };
  dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  dpci.maxSets = DT_VK_MAX_SETS_PER_BATCH;
  dpci.poolSizeCount = 2;
  dpci.pPoolSizes = pool_sizes;
  if(v->fn.vkCreateDescriptorPool(v->device, &dpci, NULL, &v->desc_pool) != VK_SUCCESS)
  {
    _vk_shutdown(v);
    return NULL;
  }

  if(!_vk_create_raw_buf(v, DT_VK_UBO_RING_SIZE,
                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         true, &v->ubo_ring))
  {
    _vk_shutdown(v);
    return NULL;
  }

  /* Populate device info & total VRAM */
  uint64_t total_vram = 0;
  for(uint32_t h = 0; h < v->mem_props.memoryHeapCount; h++)
  {
    if(v->mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
      total_vram += v->mem_props.memoryHeaps[h].size;
  }

  if(out_info)
  {
    memset(out_info, 0, sizeof(*out_info));
    out_info->backend = DT_GPU_BACKEND_VULKAN;
    snprintf(out_info->name, sizeof(out_info->name), "%s", v->props.deviceName);
    snprintf(out_info->vendor, sizeof(out_info->vendor), "Vulkan 0x%04x", v->props.vendorID);
    out_info->unified_memory = (v->props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    out_info->total_vram = total_vram;
    out_info->available_vram = total_vram;
    out_info->max_buffer_size = (uint64_t)v->props.limits.maxStorageBufferRange;
    if(out_info->max_buffer_size == 0) out_info->max_buffer_size = total_vram / 2;
    out_info->max_threadgroup_x = v->props.limits.maxComputeWorkGroupSize[0];
    out_info->max_threadgroup_y = v->props.limits.maxComputeWorkGroupSize[1];
    out_info->max_threadgroup_z = v->props.limits.maxComputeWorkGroupSize[2];
    out_info->max_threadgroup_mem = v->props.limits.maxComputeSharedMemorySize;
  }

  return v;
}

static dt_gpu_status_t _vk_sync(void *backend_ctx)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  if(!v) return DT_GPU_ERR_INVALID_ARG;

  if(v->batch_recording)
  {
    v->fn.vkEndCommandBuffer(v->batch_cmd);
    v->batch_recording = false;
    if(v->batch_dispatches > 0)
    {
      VkSubmitInfo si = { 0 };
      si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &v->batch_cmd;
      v->fn.vkResetFences(v->device, 1, &v->fence);
      if(v->fn.vkQueueSubmit(v->queue, 1, &si, v->fence) != VK_SUCCESS)
        return DT_GPU_ERR_SYNC;
      v->fn.vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX);
    }
    v->batch_dispatches = 0;
    v->ubo_offset = 0;
    v->fn.vkResetDescriptorPool(v->device, v->desc_pool, 0);
  }
  else
  {
    v->fn.vkQueueWaitIdle(v->queue);
  }
  return DT_GPU_OK;
}

static void _vk_shutdown(void *backend_ctx)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  if(!v) return;

  if(v->device)
  {
    v->fn.vkQueueWaitIdle(v->queue);
    _vk_destroy_raw_buf(v, &v->staging);
    _vk_destroy_raw_buf(v, &v->ubo_ring);
    if(v->desc_pool) v->fn.vkDestroyDescriptorPool(v->device, v->desc_pool, NULL);
    if(v->pipe_layout) v->fn.vkDestroyPipelineLayout(v->device, v->pipe_layout, NULL);
    if(v->dsl) v->fn.vkDestroyDescriptorSetLayout(v->device, v->dsl, NULL);
    if(v->fence) v->fn.vkDestroyFence(v->device, v->fence, NULL);
    if(v->cmd_pool) v->fn.vkDestroyCommandPool(v->device, v->cmd_pool, NULL);
    v->fn.vkDestroyDevice(v->device, NULL);
  }
  if(v->instance) v->fn.vkDestroyInstance(v->instance, NULL);
  if(v->loader_lib)
  {
#ifdef _WIN32
    FreeLibrary(v->loader_lib);
#else
    dlclose(v->loader_lib);
#endif
  }
  free(v);
}

static dt_gpu_buffer_t *_vk_buffer_alloc(void *backend_ctx, size_t size_bytes, dt_gpu_memory_mode_t mode)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  if(!v || size_bytes == 0) return NULL;

  dt_vk_buf_t *vb = (dt_vk_buf_t *)calloc(1, sizeof(dt_vk_buf_t));
  if(!vb) return NULL;

  const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                 | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                                 | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

  VkMemoryPropertyFlags flags = (mode == DT_GPU_MEM_HOST_SHARED)
      ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
      : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

  bool ok = _vk_create_raw_buf(v, size_bytes, usage, flags, (mode == DT_GPU_MEM_HOST_SHARED), vb);
  if(!ok && mode == DT_GPU_MEM_DEVICE_PRIVATE)
  {
    /* Fallback to host-visible if device-local heap is exhausted */
    flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ok = _vk_create_raw_buf(v, size_bytes, usage, flags, true, vb);
  }
  if(!ok)
  {
    free(vb);
    return NULL;
  }

  dt_gpu_buffer_t *buf = (dt_gpu_buffer_t *)calloc(1, sizeof(dt_gpu_buffer_t));
  if(!buf)
  {
    _vk_destroy_raw_buf(v, vb);
    free(vb);
    return NULL;
  }
  buf->impl = vb;
  buf->size_bytes = size_bytes;
  buf->mode = mode;
  buf->zero_copy = false;
  return buf;
}

static dt_gpu_status_t _vk_buffer_upload(void *backend_ctx,
                                         dt_gpu_buffer_t *dst,
                                         const void *host_src,
                                         size_t size_bytes,
                                         size_t dst_offset)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  dt_vk_buf_t *vb = (dt_vk_buf_t *)dst->impl;

  if(v->batch_recording) _vk_sync(v);

  if(vb->mapped)
  {
    memcpy((uint8_t *)vb->mapped + dst_offset, host_src, size_bytes);
    return DT_GPU_OK;
  }

  size_t offset = 0;
  while(offset < size_bytes)
  {
    const size_t rem = size_bytes - offset;
    const size_t chunk = (rem > DT_VK_STAGING_MAX_CHUNK) ? DT_VK_STAGING_MAX_CHUNK : rem;
    if(!_vk_ensure_staging(v, chunk)) return DT_GPU_ERR_OOM;
    memcpy(v->staging.mapped, (const uint8_t *)host_src + offset, chunk);

    v->fn.vkResetCommandBuffer(v->copy_cmd, 0);
    VkCommandBufferBeginInfo bi = { 0 };
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    v->fn.vkBeginCommandBuffer(v->copy_cmd, &bi);

    VkBufferCopy region = { 0, (VkDeviceSize)(dst_offset + offset), (VkDeviceSize)chunk };
    v->fn.vkCmdCopyBuffer(v->copy_cmd, v->staging.buffer, vb->buffer, 1, &region);
    v->fn.vkEndCommandBuffer(v->copy_cmd);

    VkSubmitInfo si = { 0 };
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &v->copy_cmd;
    v->fn.vkResetFences(v->device, 1, &v->fence);
    if(v->fn.vkQueueSubmit(v->queue, 1, &si, v->fence) != VK_SUCCESS)
      return DT_GPU_ERR_SYNC;
    v->fn.vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX);
    offset += chunk;
  }
  return DT_GPU_OK;
}

static dt_gpu_buffer_t *_vk_buffer_wrap_host(void *backend_ctx, void *host_ptr, size_t size_bytes)
{
  dt_gpu_buffer_t *buf = _vk_buffer_alloc(backend_ctx, size_bytes, DT_GPU_MEM_DEVICE_PRIVATE);
  if(!buf) return NULL;
  if(_vk_buffer_upload(backend_ctx, buf, host_ptr, size_bytes, 0) != DT_GPU_OK)
  {
    dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
    _vk_destroy_raw_buf(v, (dt_vk_buf_t *)buf->impl);
    free(buf->impl);
    free(buf);
    return NULL;
  }
  return buf;
}

static void _vk_buffer_free(void *backend_ctx, dt_gpu_buffer_t *buf)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  if(!buf) return;
  if(buf->impl)
  {
    _vk_destroy_raw_buf(v, (dt_vk_buf_t *)buf->impl);
    free(buf->impl);
  }
  free(buf);
}

static dt_gpu_status_t _vk_buffer_download(void *backend_ctx,
                                           dt_gpu_buffer_t *src,
                                           void *host_dst,
                                           size_t size_bytes,
                                           size_t src_offset)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  dt_vk_buf_t *vb = (dt_vk_buf_t *)src->impl;

  if(v->batch_recording) _vk_sync(v);

  if(vb->mapped)
  {
    memcpy(host_dst, (const uint8_t *)vb->mapped + src_offset, size_bytes);
    return DT_GPU_OK;
  }

  size_t offset = 0;
  while(offset < size_bytes)
  {
    const size_t rem = size_bytes - offset;
    const size_t chunk = (rem > DT_VK_STAGING_MAX_CHUNK) ? DT_VK_STAGING_MAX_CHUNK : rem;
    if(!_vk_ensure_staging(v, chunk)) return DT_GPU_ERR_OOM;

    v->fn.vkResetCommandBuffer(v->copy_cmd, 0);
    VkCommandBufferBeginInfo bi = { 0 };
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    v->fn.vkBeginCommandBuffer(v->copy_cmd, &bi);

    VkBufferCopy region = { (VkDeviceSize)(src_offset + offset), 0, (VkDeviceSize)chunk };
    v->fn.vkCmdCopyBuffer(v->copy_cmd, vb->buffer, v->staging.buffer, 1, &region);
    v->fn.vkEndCommandBuffer(v->copy_cmd);

    VkSubmitInfo si = { 0 };
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &v->copy_cmd;
    v->fn.vkResetFences(v->device, 1, &v->fence);
    if(v->fn.vkQueueSubmit(v->queue, 1, &si, v->fence) != VK_SUCCESS)
      return DT_GPU_ERR_SYNC;
    v->fn.vkWaitForFences(v->device, 1, &v->fence, VK_TRUE, UINT64_MAX);

    memcpy((uint8_t *)host_dst + offset, v->staging.mapped, chunk);
    offset += chunk;
  }
  return DT_GPU_OK;
}

static uint8_t *_read_file_bytes(const char *path, size_t *out_size)
{
  FILE *f = NULL;
#ifdef _WIN32
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
  if(wlen > 0)
  {
    wchar_t *wpath = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if(wpath)
    {
      MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, wlen);
      f = _wfopen(wpath, L"rb");
      free(wpath);
    }
  }
  if(!f) f = fopen(path, "rb");
#else
  f = fopen(path, "rb");
#endif
  if(!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  if(sz <= 0)
  {
    fclose(f);
    return NULL;
  }
  fseek(f, 0, SEEK_SET);
  uint8_t *data = (uint8_t *)malloc((size_t)sz);
  if(!data || fread(data, 1, (size_t)sz, f) != (size_t)sz)
  {
    free(data);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_size = (size_t)sz;
  return data;
}

static void *_vk_kernel_load(void *backend_ctx,
                             const char *shader_dir,
                             const char *shader_name,
                             const char *entry_name)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  char path[1536];
  size_t spv_size = 0;

  snprintf(path, sizeof(path), "%s/%s.%s.spv", shader_dir, shader_name, entry_name);
  uint8_t *spv = _read_file_bytes(path, &spv_size);
  if(!spv)
  {
    snprintf(path, sizeof(path), "%s/%s.spv", shader_dir, shader_name);
    spv = _read_file_bytes(path, &spv_size);
  }
  if(!spv || (spv_size % 4) != 0)
  {
    free(spv);
    fprintf(stderr, "[dt_gpu/vulkan] SPIR-V shader not found for %s::%s in %s\n",
            shader_name, entry_name, shader_dir);
    return NULL;
  }

  VkShaderModuleCreateInfo smci = { 0 };
  smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  smci.codeSize = spv_size;
  smci.pCode = (const uint32_t *)spv;

  VkShaderModule mod = VK_NULL_HANDLE;
  VkResult res = v->fn.vkCreateShaderModule(v->device, &smci, NULL, &mod);
  free(spv);
  if(res != VK_SUCCESS) return NULL;

  VkComputePipelineCreateInfo cpci = { 0 };
  cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  cpci.stage.module = mod;
  cpci.stage.pName = entry_name;
  cpci.layout = v->pipe_layout;

  VkPipeline pipe = VK_NULL_HANDLE;
  if(v->fn.vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
  {
    /* Defensive fallback for SPIR-V modules compiled with default "main" entry point */
    cpci.stage.pName = "main";
    if(v->fn.vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
    {
      fprintf(stderr, "[dt_gpu/vulkan] vkCreateComputePipelines failed for %s::%s\n",
              shader_name, entry_name);
      v->fn.vkDestroyShaderModule(v->device, mod, NULL);
      return NULL;
    }
  }

  dt_vk_kernel_t *k = (dt_vk_kernel_t *)calloc(1, sizeof(dt_vk_kernel_t));
  k->module = mod;
  k->pipeline = pipe;
  return k;
}

static void _vk_kernel_free(void *backend_ctx, void *kernel_impl)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  dt_vk_kernel_t *k = (dt_vk_kernel_t *)kernel_impl;
  if(!k) return;
  if(k->pipeline) v->fn.vkDestroyPipeline(v->device, k->pipeline, NULL);
  if(k->module) v->fn.vkDestroyShaderModule(v->device, k->module, NULL);
  free(k);
}

static dt_gpu_status_t _vk_begin_batch(void *backend_ctx)
{
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  if(v->batch_recording) return DT_GPU_OK;

  v->fn.vkResetCommandBuffer(v->batch_cmd, 0);
  v->fn.vkResetDescriptorPool(v->device, v->desc_pool, 0);
  v->ubo_offset = 0;
  v->batch_dispatches = 0;

  VkCommandBufferBeginInfo bi = { 0 };
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if(v->fn.vkBeginCommandBuffer(v->batch_cmd, &bi) != VK_SUCCESS)
    return DT_GPU_ERR_INTERNAL;

  v->batch_recording = true;
  return DT_GPU_OK;
}

static dt_gpu_status_t _vk_dispatch(void *backend_ctx,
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
  (void)local_x; (void)local_y; (void)local_z;
  dt_vk_ctx_t *v = (dt_vk_ctx_t *)backend_ctx;
  dt_vk_kernel_t *k = (dt_vk_kernel_t *)kernel_impl;

  const bool ephemeral = !v->batch_recording;
  if(ephemeral)
  {
    dt_gpu_status_t st = _vk_begin_batch(v);
    if(st != DT_GPU_OK) return st;
  }

  /* Flush automatically if ring or descriptor pool is nearly full */
  const uint32_t aligned_sz = (uint32_t)(((params_size > 0 ? params_size : 16) + v->ubo_align - 1) / v->ubo_align)
                            * v->ubo_align;
  if(v->ubo_offset + aligned_sz > DT_VK_UBO_RING_SIZE || v->batch_dispatches + 1 >= DT_VK_MAX_SETS_PER_BATCH)
  {
    _vk_sync(v);
    _vk_begin_batch(v);
  }

  if(v->batch_dispatches > 0)
  {
    VkMemoryBarrier mb = { 0 };
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    v->fn.vkCmdPipelineBarrier(v->batch_cmd,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 1, &mb, 0, NULL, 0, NULL);
  }

  VkDescriptorSetAllocateInfo dsai = { 0 };
  dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  dsai.descriptorPool = v->desc_pool;
  dsai.descriptorSetCount = 1;
  dsai.pSetLayouts = &v->dsl;

  VkDescriptorSet ds = VK_NULL_HANDLE;
  if(v->fn.vkAllocateDescriptorSets(v->device, &dsai, &ds) != VK_SUCCESS)
    return DT_GPU_ERR_DISPATCH;

  VkWriteDescriptorSet writes[1 + DT_GPU_MAX_BINDINGS];
  VkDescriptorBufferInfo buf_infos[1 + DT_GPU_MAX_BINDINGS];
  uint32_t wcount = 0;

  /* Slot 0: Uniform Buffer */
  if(params && params_size > 0)
  {
    memcpy((uint8_t *)v->ubo_ring.mapped + v->ubo_offset, params, params_size);
    buf_infos[wcount].buffer = v->ubo_ring.buffer;
    buf_infos[wcount].offset = v->ubo_offset;
    buf_infos[wcount].range = params_size;

    memset(&writes[wcount], 0, sizeof(VkWriteDescriptorSet));
    writes[wcount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wcount].dstSet = ds;
    writes[wcount].dstBinding = 0;
    writes[wcount].descriptorCount = 1;
    writes[wcount].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[wcount].pBufferInfo = &buf_infos[wcount];
    wcount++;
    v->ubo_offset += aligned_sz;
  }

  /* Slots 1..8: Storage Buffers */
  for(uint32_t i = 0; i < num_bindings; i++)
  {
    dt_vk_buf_t *vb = (dt_vk_buf_t *)bindings[i].buffer->impl;
    buf_infos[wcount].buffer = vb->buffer;
    buf_infos[wcount].offset = bindings[i].offset;
    buf_infos[wcount].range = VK_WHOLE_SIZE;

    memset(&writes[wcount], 0, sizeof(VkWriteDescriptorSet));
    writes[wcount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[wcount].dstSet = ds;
    writes[wcount].dstBinding = bindings[i].slot;
    writes[wcount].descriptorCount = 1;
    writes[wcount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[wcount].pBufferInfo = &buf_infos[wcount];
    wcount++;
  }

  v->fn.vkUpdateDescriptorSets(v->device, wcount, writes, 0, NULL);
  v->fn.vkCmdBindPipeline(v->batch_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k->pipeline);
  v->fn.vkCmdBindDescriptorSets(v->batch_cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                v->pipe_layout, 0, 1, &ds, 0, NULL);
  v->fn.vkCmdDispatch(v->batch_cmd, grid_x, grid_y, grid_z);
  v->batch_dispatches++;

  if(ephemeral) return _vk_sync(v);
  return DT_GPU_OK;
}

static dt_gpu_status_t _vk_end_batch(void *backend_ctx, bool wait_complete)
{
  (void)wait_complete;
  return _vk_sync(backend_ctx);
}

static const dt_gpu_backend_vtable_t _vk_vtable = {
  .type = DT_GPU_BACKEND_VULKAN,
  .init = _vk_init,
  .shutdown = _vk_shutdown,
  .buffer_alloc = _vk_buffer_alloc,
  .buffer_wrap_host = _vk_buffer_wrap_host,
  .buffer_free = _vk_buffer_free,
  .buffer_upload = _vk_buffer_upload,
  .buffer_download = _vk_buffer_download,
  .kernel_load = _vk_kernel_load,
  .kernel_free = _vk_kernel_free,
  .begin_batch = _vk_begin_batch,
  .dispatch = _vk_dispatch,
  .end_batch = _vk_end_batch,
  .sync = _vk_sync,
};

const dt_gpu_backend_vtable_t *dt_gpu_vulkan_get_vtable(void)
{
  return &_vk_vtable;
}

#endif /* DT_GPU_ENABLE_VULKAN || _WIN32 || __linux__ */

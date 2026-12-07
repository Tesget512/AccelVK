/*
 * AccelVK Clean-Room macOS WSI (VK_KHR_surface + VK_EXT_metal_surface + VK_KHR_swapchain)
 *
 * Uses IOSurface + QuartzCore (CALayer.contents) ONLY — ZERO Metal.framework dependency,
 * zero MTLCommandQueue / MTLBlitCommandEncoder. All 3D rendering and image-to-buffer
 * blits execute 100% on Mesa RADV + ACO over IOAccelerator.
 *
 * SPDX-License-Identifier: MIT
 */

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CALayer.h>
#import <QuartzCore/CATransaction.h>
#import <dispatch/dispatch.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "radv_device.h"
#include "radv_entrypoints.h"
#include "radv_image.h"
#include "radv_instance.h"
#include "radv_physical_device.h"
#include "radv_queue.h"

#include "util/u_math.h"
#include "vk_fence.h"
#include "vk_object.h"
#include "vk_semaphore.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "vulkan/vk_icd.h"

#define RADV_MACOS_WSI_MAX_IMAGES 8u
#define RADV_MACOS_WSI_IOSURFACE_POOL 6u
#define RADV_MACOS_WSI_FENCE_TIMEOUT_NS (5ULL * 1000000000ULL)

struct radv_macos_surface {
   /* Must be first member for Khronos Vulkan Loader ICD compatibility */
   VkIcdSurfaceMetal icd;
   CALayer *layer;
};

struct radv_macos_swapchain_image {
   VkImage image;
   VkDeviceMemory memory;
   VkBuffer readback_buf;
   VkDeviceMemory readback_mem;
   void *readback_ptr;
   VkCommandPool cmd_pool;
   VkCommandBuffer copy_cmd;
   VkFence copy_fence;
};

struct radv_macos_present_box {
   atomic_int refcount;
   pthread_mutex_t mtx;
   IOSurfaceRef pending_surf;
   bool scheduled;
   bool destroyed;
};

static struct radv_macos_present_box *
present_box_create(void)
{
   struct radv_macos_present_box *b = calloc(1, sizeof(*b));
   if (!b)
      return NULL;
   atomic_init(&b->refcount, 1);
   pthread_mutex_init(&b->mtx, NULL);
   return b;
}

static void
present_box_unref(struct radv_macos_present_box *b)
{
   if (!b)
      return;
   if (atomic_fetch_sub(&b->refcount, 1) == 1) {
      if (b->pending_surf)
         CFRelease(b->pending_surf);
      pthread_mutex_destroy(&b->mtx);
      free(b);
   }
}

struct radv_macos_swapchain {
   struct vk_object_base base;
   struct radv_device *device;
   struct radv_macos_surface *surface;
   CALayer *parent_layer;
   CALayer *content_layer;
   pthread_mutex_t lock;
   struct radv_macos_present_box *present_box;
   VkFormat format;
   VkExtent2D extent;
   uint32_t stride;
   uint32_t image_count;
   uint32_t next_acquire_idx;
   bool needs_rb_swap;
   bool is_a2b10g10r10;
   struct radv_macos_swapchain_image images[RADV_MACOS_WSI_MAX_IMAGES];
   IOSurfaceRef iosurface_pool[RADV_MACOS_WSI_IOSURFACE_POOL];
   uint32_t iosurface_pool_count;
   uint32_t next_pool_idx;
   IOSurfaceRef last_presented_surf;

   /* Optional zero-overhead telemetry / lossless frame dump (env-gated) */
   uint32_t sc_id;
   bool stats_enabled;
   bool debug_slots;
   uint32_t debug_acquire_count;
   uint32_t debug_present_count;
   uint64_t present_count;
   uint64_t first_present_ns;
   uint64_t last_present_ns;
   uint64_t last_report_ns;
   uint64_t report_frames;
   double min_dt_ms;
   double max_dt_ms;
   const char *dump_dir;
   const char *dump_trigger;
   uint64_t dump_start;
   uint64_t dump_count;
   uint64_t dump_stride;
   uint64_t dumped_frames;
};

static atomic_uint g_next_sc_id = 1;

static uint64_t
wsi_monotonic_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

VK_DEFINE_NONDISP_HANDLE_CASTS(radv_macos_swapchain, base, VkSwapchainKHR,
                               VK_OBJECT_TYPE_SWAPCHAIN_KHR)

static uint32_t
find_mem_type(const struct radv_physical_device *pdev, uint32_t type_bits,
              VkMemoryPropertyFlags req)
{
   const VkPhysicalDeviceMemoryProperties *mp = &pdev->memory_properties;
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
      if ((type_bits & (1u << i)) && ((mp->memoryTypes[i].propertyFlags & req) == req))
         return i;
   }
   return UINT32_MAX;
}

static void
query_layer_pixel_size(CALayer *layer, uint32_t *out_w, uint32_t *out_h)
{
   @autoreleasepool {
      if (!layer) {
         *out_w = 0;
         *out_h = 0;
         return;
      }
      CGSize sz = layer.bounds.size;
      CGFloat scale = layer.contentsScale;
      if (scale <= 0.0)
         scale = 1.0;
      uint32_t w = (uint32_t)(sz.width * scale + 0.5);
      uint32_t h = (uint32_t)(sz.height * scale + 0.5);
      *out_w = w;
      *out_h = h;
   }
}

static IOSurfaceRef
create_bgra_iosurface(uint32_t width, uint32_t height, uint32_t stride)
{
   @autoreleasepool {
      uint32_t bpe = 4u;
      uint32_t alloc_size = stride * height;
      uint32_t pix_fmt = 'BGRA'; /* kCVPixelFormatType_32BGRA */
      NSDictionary *props = @{
         (NSString *)kIOSurfaceWidth : @(width),
         (NSString *)kIOSurfaceHeight : @(height),
         (NSString *)kIOSurfaceBytesPerElement : @(bpe),
         (NSString *)kIOSurfaceBytesPerRow : @(stride),
         (NSString *)kIOSurfaceAllocSize : @(alloc_size),
         (NSString *)kIOSurfacePixelFormat : @(pix_fmt),
      };
      return IOSurfaceCreate((CFDictionaryRef)props);
   }
}

/* Instance / Surface Entrypoints */

VKAPI_ATTR VkResult VKAPI_CALL
radv_CreateMetalSurfaceEXT(VkInstance _instance,
                           const VkMetalSurfaceCreateInfoEXT *pCreateInfo,
                           const VkAllocationCallbacks *pAllocator,
                           VkSurfaceKHR *pSurface)
{
   VK_FROM_HANDLE(radv_instance, instance, _instance);
   if (!pCreateInfo || !pCreateInfo->pLayer)
      return VK_ERROR_INITIALIZATION_FAILED;

   struct radv_macos_surface *surf =
      vk_zalloc2(&instance->vk.alloc, pAllocator, sizeof(*surf), 8,
                 VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!surf)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   surf->icd.base.platform = VK_ICD_WSI_PLATFORM_METAL;
   surf->icd.pLayer = pCreateInfo->pLayer;
   surf->layer = (CALayer *)pCreateInfo->pLayer;
   CFRetain((CFTypeRef)surf->layer);

   *pSurface = VkIcdSurfaceBase_to_handle(&surf->icd.base);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
radv_DestroySurfaceKHR(VkInstance _instance, VkSurfaceKHR _surface,
                       const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(radv_instance, instance, _instance);
   if (_surface == VK_NULL_HANDLE)
      return;

   struct radv_macos_surface *surf = (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(_surface);
   if (surf->layer)
      CFRelease((CFTypeRef)surf->layer);
   vk_free2(&instance->vk.alloc, pAllocator, surf);
}

/* Physical Device Surface Queries */

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
                                        uint32_t queueFamilyIndex,
                                        VkSurfaceKHR surface,
                                        VkBool32 *pSupported)
{
   (void)physicalDevice;
   (void)queueFamilyIndex;
   (void)surface;
   *pSupported = VK_TRUE;
   return VK_SUCCESS;
}

static void
fill_surface_caps(const struct radv_physical_device *pdev,
                  const struct radv_macos_surface *surf,
                  VkSurfaceCapabilitiesKHR *caps)
{
   uint32_t w = 0, h = 0;
   query_layer_pixel_size(surf ? surf->layer : NULL, &w, &h);
   if (w == 0 || h == 0) {
      w = UINT32_MAX;
      h = UINT32_MAX;
   }

   caps->minImageCount = 2;
   caps->maxImageCount = RADV_MACOS_WSI_MAX_IMAGES;
   caps->currentExtent.width = w;
   caps->currentExtent.height = h;
   caps->minImageExtent.width = 1;
   caps->minImageExtent.height = 1;
   caps->maxImageExtent.width = pdev->vk.properties.maxImageDimension2D;
   caps->maxImageExtent.height = pdev->vk.properties.maxImageDimension2D;
   caps->maxImageArrayLayers = 1;
   caps->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->supportedCompositeAlpha =
      VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
   caps->supportedUsageFlags =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
      VK_IMAGE_USAGE_TRANSFER_DST_BIT |
      VK_IMAGE_USAGE_SAMPLED_BIT |
      VK_IMAGE_USAGE_STORAGE_BIT;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice,
                                             VkSurfaceKHR _surface,
                                             VkSurfaceCapabilitiesKHR *pSurfaceCapabilities)
{
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   struct radv_macos_surface *surf = (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(_surface);
   fill_surface_caps(pdev, surf, pSurfaceCapabilities);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice,
                                              const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
                                              VkSurfaceCapabilities2KHR *pSurfaceCapabilities)
{
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   struct radv_macos_surface *surf =
      (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(pSurfaceInfo->surface);
   fill_surface_caps(pdev, surf, &pSurfaceCapabilities->surfaceCapabilities);
   return VK_SUCCESS;
}

static const VkSurfaceFormatKHR kMacOSSurfaceFormats[] = {
   { VK_FORMAT_B8G8R8A8_UNORM,           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_B8G8R8A8_SRGB,            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_UNORM,           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_SRGB,            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
};

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
                                        VkSurfaceKHR surface,
                                        uint32_t *pSurfaceFormatCount,
                                        VkSurfaceFormatKHR *pSurfaceFormats)
{
   (void)physicalDevice;
   (void)surface;
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormatKHR, out, pSurfaceFormats, pSurfaceFormatCount);
   for (unsigned i = 0; i < ARRAY_SIZE(kMacOSSurfaceFormats); i++) {
      vk_outarray_append_typed(VkSurfaceFormatKHR, &out, f) {
         *f = kMacOSSurfaceFormats[i];
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physicalDevice,
                                         const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
                                         uint32_t *pSurfaceFormatCount,
                                         VkSurfaceFormat2KHR *pSurfaceFormats)
{
   (void)physicalDevice;
   (void)pSurfaceInfo;
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormat2KHR, out, pSurfaceFormats, pSurfaceFormatCount);
   for (unsigned i = 0; i < ARRAY_SIZE(kMacOSSurfaceFormats); i++) {
      vk_outarray_append_typed(VkSurfaceFormat2KHR, &out, f) {
         f->surfaceFormat = kMacOSSurfaceFormats[i];
      }
   }
   return vk_outarray_status(&out);
}

static const VkPresentModeKHR kMacOSPresentModes[] = {
   VK_PRESENT_MODE_FIFO_KHR,
   VK_PRESENT_MODE_IMMEDIATE_KHR,
   VK_PRESENT_MODE_MAILBOX_KHR,
};

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
                                             VkSurfaceKHR surface,
                                             uint32_t *pPresentModeCount,
                                             VkPresentModeKHR *pPresentModes)
{
   (void)physicalDevice;
   (void)surface;
   VK_OUTARRAY_MAKE_TYPED(VkPresentModeKHR, out, pPresentModes, pPresentModeCount);
   for (unsigned i = 0; i < ARRAY_SIZE(kMacOSPresentModes); i++) {
      vk_outarray_append_typed(VkPresentModeKHR, &out, m) {
         *m = kMacOSPresentModes[i];
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetDeviceGroupPresentCapabilitiesKHR(VkDevice device,
                                          VkDeviceGroupPresentCapabilitiesKHR *pCapabilities)
{
   (void)device;
   memset(pCapabilities->presentMask, 0, sizeof(pCapabilities->presentMask));
   pCapabilities->presentMask[0] = 0x1;
   pCapabilities->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetDeviceGroupSurfacePresentModesKHR(VkDevice device, VkSurfaceKHR surface,
                                          VkDeviceGroupPresentModeFlagsKHR *pModes)
{
   (void)device;
   (void)surface;
   *pModes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
   return VK_SUCCESS;
}

/* Swapchain Lifecycle & Presentation */

static void
destroy_swapchain_image(struct radv_device *device, struct radv_macos_swapchain_image *img)
{
   VkDevice vk_dev = radv_device_to_handle(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   if (img->copy_fence != VK_NULL_HANDLE)
      disp->DestroyFence(vk_dev, img->copy_fence, NULL);
   if (img->cmd_pool != VK_NULL_HANDLE)
      disp->DestroyCommandPool(vk_dev, img->cmd_pool, NULL);
   if (img->readback_mem != VK_NULL_HANDLE) {
      if (img->readback_ptr)
         disp->UnmapMemory(vk_dev, img->readback_mem);
      disp->FreeMemory(vk_dev, img->readback_mem, NULL);
   }
   if (img->readback_buf != VK_NULL_HANDLE)
      disp->DestroyBuffer(vk_dev, img->readback_buf, NULL);
   if (img->memory != VK_NULL_HANDLE)
      disp->FreeMemory(vk_dev, img->memory, NULL);
   if (img->image != VK_NULL_HANDLE)
      disp->DestroyImage(vk_dev, img->image, NULL);
   memset(img, 0, sizeof(*img));
}

static void
detach_content_layer(CALayer *sub)
{
   if (!sub)
      return;
   @autoreleasepool {
      CFRetain((CFTypeRef)sub);
      void (^detach_blk)(void) = ^{
         [CATransaction begin];
         [CATransaction setDisableActions:YES];
         sub.contents = nil;
         [sub removeFromSuperlayer];
         [CATransaction commit];
         CFRelease((CFTypeRef)sub);
      };
      if ([NSThread isMainThread]) {
         detach_blk();
      } else {
         dispatch_async(dispatch_get_main_queue(), detach_blk);
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_CreateSwapchainKHR(VkDevice _device,
                        const VkSwapchainCreateInfoKHR *pCreateInfo,
                        const VkAllocationCallbacks *pAllocator,
                        VkSwapchainKHR *pSwapchain)
{
   VK_FROM_HANDLE(radv_device, device, _device);
   const struct radv_physical_device *pdev = radv_device_physical(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   struct radv_macos_surface *surf =
      (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(pCreateInfo->surface);
   if (!surf || !surf->layer)
      return VK_ERROR_SURFACE_LOST_KHR;

   if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE && device->ws)
      device->ws->bo_wait_for_idle(device->ws, NULL);

   struct radv_macos_swapchain *sc =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*sc), VK_OBJECT_TYPE_SWAPCHAIN_KHR);
   if (!sc)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   sc->device = device;
   sc->surface = surf;
   sc->parent_layer = surf->layer;
   CFRetain((CFTypeRef)sc->parent_layer);
   pthread_mutex_init(&sc->lock, NULL);
   sc->present_box = present_box_create();
   if (!sc->present_box) {
      CFRelease((CFTypeRef)sc->parent_layer);
      pthread_mutex_destroy(&sc->lock);
      vk_object_free(&device->vk, pAllocator, sc);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* Create an isolated plain CALayer sublayer to host IOSurface contents so we never
    * overwrite winemac.so's CAMetalLayer.contents directly or disturb WindowServer.
    */
   @autoreleasepool {
      CALayer *parent = sc->parent_layer;
      CALayer *sub = [[CALayer alloc] init];
      sub.opaque = YES;
      sub.contentsGravity = kCAGravityResize;
      sub.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
      CGFloat scale = parent.contentsScale;
      sub.contentsScale = (scale > 0.0) ? scale : 1.0;
      sub.frame = parent.bounds;
      sc->content_layer = sub; /* +1 retain from alloc/init */

      CFRetain((CFTypeRef)parent);
      CFRetain((CFTypeRef)sub);
      void (^attach_sublayer)(void) = ^{
         [CATransaction begin];
         [CATransaction setDisableActions:YES];
         sub.frame = parent.bounds;
         [parent addSublayer:sub];
         [CATransaction commit];
         CFRelease((CFTypeRef)sub);
         CFRelease((CFTypeRef)parent);
      };
      if ([NSThread isMainThread]) {
         attach_sublayer();
      } else {
         dispatch_async(dispatch_get_main_queue(), attach_sublayer);
      }
   }

   sc->format = pCreateInfo->imageFormat;
   sc->extent = pCreateInfo->imageExtent;
   if (sc->extent.width == 0 || sc->extent.height == 0)
      query_layer_pixel_size(surf->layer, &sc->extent.width, &sc->extent.height);
   if (sc->extent.width == 0)
      sc->extent.width = 640;
   if (sc->extent.height == 0)
      sc->extent.height = 480;

   /* 64-byte aligned row stride so bufferRowLength (in pixels) is exact multiple of 16 */
   sc->stride = align(sc->extent.width * 4u, 64u);
   sc->image_count = CLAMP(pCreateInfo->minImageCount, 2u, RADV_MACOS_WSI_MAX_IMAGES);
   sc->next_acquire_idx = 0;
   sc->needs_rb_swap = (sc->format == VK_FORMAT_R8G8B8A8_UNORM || sc->format == VK_FORMAT_R8G8B8A8_SRGB);
   sc->is_a2b10g10r10 = (sc->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32);

   sc->sc_id = atomic_fetch_add(&g_next_sc_id, 1u);
   const char *stats_env = getenv("ACCELVK_WSI_STATS");
   sc->stats_enabled = (stats_env && stats_env[0] == '1');
   const char *dbg_slots_env = getenv("ACCELVK_WSI_DEBUG_SLOTS");
   sc->debug_slots = (dbg_slots_env && dbg_slots_env[0] == '1');
   sc->min_dt_ms = 1e9;
   sc->max_dt_ms = 0.0;
   sc->dump_dir = getenv("ACCELVK_WSI_DUMP_DIR");
   if (sc->dump_dir && sc->dump_dir[0] != '\0') {
      sc->dump_trigger = getenv("ACCELVK_WSI_DUMP_TRIGGER");
      if (sc->dump_trigger && sc->dump_trigger[0] == '\0')
         sc->dump_trigger = NULL;
      const char *ds = getenv("ACCELVK_WSI_DUMP_START");
      const char *dc = getenv("ACCELVK_WSI_DUMP_COUNT");
      const char *dt = getenv("ACCELVK_WSI_DUMP_STRIDE");
      sc->dump_start = ds ? strtoull(ds, NULL, 10) : 1u;
      sc->dump_count = dc ? strtoull(dc, NULL, 10) : 0u;
      sc->dump_stride = dt ? MAX2(1ULL, strtoull(dt, NULL, 10)) : 1u;
   } else {
      sc->dump_dir = NULL;
      sc->dump_trigger = NULL;
   }
   if (sc->stats_enabled) {
      fprintf(stderr, "radv-wsi-macos: created swapchain#%u %ux%u fmt=%d images=%u old=%p\n",
              sc->sc_id, sc->extent.width, sc->extent.height, (int)sc->format, sc->image_count,
              (void *)(uintptr_t)pCreateInfo->oldSwapchain);
   }

   const VkImageFormatListCreateInfo *fmt_list =
      vk_find_struct_const(pCreateInfo->pNext, IMAGE_FORMAT_LIST_CREATE_INFO);

   VkResult result = VK_SUCCESS;

   /* Decoupled IOSurface presentation pool (6 buffers) to avoid CPU-write vs WindowServer scanout races */
   sc->iosurface_pool_count = RADV_MACOS_WSI_IOSURFACE_POOL;
   sc->next_pool_idx = 0;
   sc->last_presented_surf = NULL;
   for (uint32_t i = 0; i < sc->iosurface_pool_count; i++) {
      sc->iosurface_pool[i] = create_bgra_iosurface(sc->extent.width, sc->extent.height, sc->stride);
      if (!sc->iosurface_pool[i]) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }
   }

   uint32_t gfx_qf = 0;
   for (uint32_t i = 0; i < pdev->num_queues; i++) {
      if (pdev->vk_queue_to_radv[i] == RADV_QUEUE_GENERAL) {
         gfx_qf = i;
         break;
      }
   }

   for (uint32_t i = 0; i < sc->image_count; i++) {
      struct radv_macos_swapchain_image *img = &sc->images[i];

      /* 1. RADV OPTIMAL-tiled Swapchain VkImage (DEVICE_LOCAL VRAM) */
      VkImageCreateInfo ici = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .pNext = fmt_list,
         .flags = (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
                     ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT
                     : 0,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = sc->format,
         .extent = { sc->extent.width, sc->extent.height, 1 },
         .mipLevels = 1,
         .arrayLayers = pCreateInfo->imageArrayLayers ? pCreateInfo->imageArrayLayers : 1,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = pCreateInfo->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
         .sharingMode = pCreateInfo->imageSharingMode,
         .queueFamilyIndexCount = pCreateInfo->queueFamilyIndexCount,
         .pQueueFamilyIndices = pCreateInfo->pQueueFamilyIndices,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      };
      result = disp->CreateImage(_device, &ici, NULL, &img->image);
      if (result != VK_SUCCESS)
         goto fail;

      VkMemoryRequirements img_req;
      disp->GetImageMemoryRequirements(_device, img->image, &img_req);
      uint32_t vram_idx = find_mem_type(pdev, img_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (vram_idx == UINT32_MAX) {
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         goto fail;
      }
      VkMemoryAllocateInfo img_mai = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = img_req.size,
         .memoryTypeIndex = vram_idx,
      };
      result = disp->AllocateMemory(_device, &img_mai, NULL, &img->memory);
      if (result != VK_SUCCESS)
         goto fail;
      result = disp->BindImageMemory(_device, img->image, img->memory, 0);
      if (result != VK_SUCCESS)
         goto fail;

      /* 2. Linear HOST_VISIBLE|HOST_COHERENT readback staging buffer matching IOSurface stride */
      VkDeviceSize buf_bytes = (VkDeviceSize)sc->stride * sc->extent.height;
      VkBufferCreateInfo bci = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = buf_bytes,
         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      result = disp->CreateBuffer(_device, &bci, NULL, &img->readback_buf);
      if (result != VK_SUCCESS)
         goto fail;

      VkMemoryRequirements buf_req;
      disp->GetBufferMemoryRequirements(_device, img->readback_buf, &buf_req);
      uint32_t host_idx = find_mem_type(pdev, buf_req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (host_idx == UINT32_MAX) {
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         goto fail;
      }
      VkMemoryAllocateInfo buf_mai = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = buf_req.size,
         .memoryTypeIndex = host_idx,
      };
      result = disp->AllocateMemory(_device, &buf_mai, NULL, &img->readback_mem);
      if (result != VK_SUCCESS)
         goto fail;
      result = disp->BindBufferMemory(_device, img->readback_buf, img->readback_mem, 0);
      if (result != VK_SUCCESS)
         goto fail;
      result = disp->MapMemory(_device, img->readback_mem, 0, buf_bytes, 0, &img->readback_ptr);
      if (result != VK_SUCCESS)
         goto fail;

      /* 3. Pre-recorded present copy command buffer (PRESENT_SRC -> TRANSFER_SRC -> copy -> PRESENT_SRC) */
      VkCommandPoolCreateInfo cpci = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
         .queueFamilyIndex = gfx_qf,
      };
      result = disp->CreateCommandPool(_device, &cpci, NULL, &img->cmd_pool);
      if (result != VK_SUCCESS)
         goto fail;

      VkCommandBufferAllocateInfo cbai = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
         .commandPool = img->cmd_pool,
         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
         .commandBufferCount = 1,
      };
      result = disp->AllocateCommandBuffers(_device, &cbai, &img->copy_cmd);
      if (result != VK_SUCCESS)
         goto fail;

      VkCommandBufferBeginInfo cbbi = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      };
      result = disp->BeginCommandBuffer(img->copy_cmd, &cbbi);
      if (result != VK_SUCCESS)
         goto fail;

      VkImageMemoryBarrier to_src = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img->image,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      };
      disp->CmdPipelineBarrier(img->copy_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);

      VkBufferImageCopy region = {
         .bufferOffset = 0,
         .bufferRowLength = sc->stride / 4u,
         .bufferImageHeight = sc->extent.height,
         .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
         .imageOffset = { 0, 0, 0 },
         .imageExtent = { sc->extent.width, sc->extent.height, 1 },
      };
      disp->CmdCopyImageToBuffer(img->copy_cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 img->readback_buf, 1, &region);

      VkImageMemoryBarrier to_present = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img->image,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      };
      VkMemoryBarrier host_bar = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      };
      disp->CmdPipelineBarrier(img->copy_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                               0, 1, &host_bar, 0, NULL, 1, &to_present);

      result = disp->EndCommandBuffer(img->copy_cmd);
      if (result != VK_SUCCESS)
         goto fail;

      VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
      result = disp->CreateFence(_device, &fci, NULL, &img->copy_fence);
      if (result != VK_SUCCESS)
         goto fail;
   }

   *pSwapchain = radv_macos_swapchain_to_handle(sc);
   return VK_SUCCESS;

fail:
   for (uint32_t i = 0; i < sc->image_count; i++)
      destroy_swapchain_image(device, &sc->images[i]);
   for (uint32_t i = 0; i < RADV_MACOS_WSI_IOSURFACE_POOL; i++) {
      if (sc->iosurface_pool[i]) {
         CFRelease(sc->iosurface_pool[i]);
         sc->iosurface_pool[i] = NULL;
      }
   }
   if (sc->present_box) {
      pthread_mutex_lock(&sc->present_box->mtx);
      sc->present_box->destroyed = true;
      if (sc->present_box->pending_surf) {
         CFRelease(sc->present_box->pending_surf);
         sc->present_box->pending_surf = NULL;
      }
      pthread_mutex_unlock(&sc->present_box->mtx);
      present_box_unref(sc->present_box);
   }
   detach_content_layer(sc->content_layer);
   if (sc->content_layer)
      CFRelease((CFTypeRef)sc->content_layer);
   if (sc->parent_layer)
      CFRelease((CFTypeRef)sc->parent_layer);
   pthread_mutex_destroy(&sc->lock);
   vk_object_free(&device->vk, pAllocator, sc);
   return result;
}

VKAPI_ATTR void VKAPI_CALL
radv_DestroySwapchainKHR(VkDevice _device, VkSwapchainKHR _swapchain,
                         const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(radv_device, device, _device);
   if (_swapchain == VK_NULL_HANDLE)
      return;

   VK_FROM_HANDLE(radv_macos_swapchain, sc, _swapchain);
   if (device->ws)
      device->ws->bo_wait_for_idle(device->ws, NULL);

   if (sc->present_box) {
      pthread_mutex_lock(&sc->present_box->mtx);
      sc->present_box->destroyed = true;
      if (sc->present_box->pending_surf) {
         CFRelease(sc->present_box->pending_surf);
         sc->present_box->pending_surf = NULL;
      }
      pthread_mutex_unlock(&sc->present_box->mtx);
      present_box_unref(sc->present_box);
      sc->present_box = NULL;
   }

   if (sc->stats_enabled && sc->present_count > 1 && sc->last_present_ns > sc->first_present_ns) {
      double total_s = (double)(sc->last_present_ns - sc->first_present_ns) / 1e9;
      double avg_fps = (double)(sc->present_count - 1) / total_s;
      fprintf(stderr, "radv-wsi-macos: destroy swapchain %ux%u frames=%llu avg_fps=%.2f min_dt=%.2fms max_dt=%.2fms\n",
              sc->extent.width, sc->extent.height, (unsigned long long)sc->present_count,
              avg_fps, sc->min_dt_ms, sc->max_dt_ms);
   }

   detach_content_layer(sc->content_layer);
   for (uint32_t i = 0; i < sc->image_count; i++)
      destroy_swapchain_image(device, &sc->images[i]);
   for (uint32_t i = 0; i < RADV_MACOS_WSI_IOSURFACE_POOL; i++) {
      if (sc->iosurface_pool[i]) {
         CFRelease(sc->iosurface_pool[i]);
         sc->iosurface_pool[i] = NULL;
      }
   }
   if (sc->content_layer)
      CFRelease((CFTypeRef)sc->content_layer);
   if (sc->parent_layer)
      CFRelease((CFTypeRef)sc->parent_layer);
   pthread_mutex_destroy(&sc->lock);
   vk_object_free(&device->vk, pAllocator, sc);
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetSwapchainImagesKHR(VkDevice _device, VkSwapchainKHR _swapchain,
                           uint32_t *pSwapchainImageCount, VkImage *pSwapchainImages)
{
   (void)_device;
   VK_FROM_HANDLE(radv_macos_swapchain, sc, _swapchain);
   VK_OUTARRAY_MAKE_TYPED(VkImage, out, pSwapchainImages, pSwapchainImageCount);
   for (uint32_t i = 0; i < sc->image_count; i++) {
      vk_outarray_append_typed(VkImage, &out, img) {
         *img = sc->images[i].image;
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_AcquireNextImage2KHR(VkDevice _device, const VkAcquireNextImageInfoKHR *pAcquireInfo,
                          uint32_t *pImageIndex)
{
   VK_FROM_HANDLE(radv_device, device, _device);
   VK_FROM_HANDLE(radv_macos_swapchain, sc, pAcquireInfo->swapchain);

   pthread_mutex_lock(&sc->lock);
   uint32_t idx = sc->next_acquire_idx;
   sc->next_acquire_idx = (idx + 1u) % sc->image_count;
   uint32_t dbg_acq = 0;
   bool log_acq = sc->debug_slots && sc->extent.width >= 800u && sc->debug_acquire_count < 30u;
   if (log_acq)
      dbg_acq = ++sc->debug_acquire_count;
   pthread_mutex_unlock(&sc->lock);
   *pImageIndex = idx;

   if (log_acq) {
      fprintf(stderr, "radv-wsi-slot: acquire#%u sc#%u img_idx=%u sem=%p fence=%p\n",
              dbg_acq, sc->sc_id, idx,
              (void *)(uintptr_t)pAcquireInfo->semaphore,
              (void *)(uintptr_t)pAcquireInfo->fence);
   }

   if (pAcquireInfo->semaphore != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(vk_semaphore, sem, pAcquireInfo->semaphore);
      struct vk_sync *sync = vk_semaphore_get_active_sync(sem);
      if (sync) {
         VkResult r = vk_sync_signal(&device->vk, sync, 0);
         if (r != VK_SUCCESS)
            return r;
      }
   }
   if (pAcquireInfo->fence != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(vk_fence, fence, pAcquireInfo->fence);
      struct vk_sync *sync = vk_fence_get_active_sync(fence);
      if (sync) {
         VkResult r = vk_sync_signal(&device->vk, sync, 0);
         if (r != VK_SUCCESS)
            return r;
      }
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                         VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex)
{
   VkAcquireNextImageInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR,
      .swapchain = swapchain,
      .timeout = timeout,
      .semaphore = semaphore,
      .fence = fence,
      .deviceMask = 1,
   };
   return radv_AcquireNextImage2KHR(device, &info, pImageIndex);
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_QueuePresentKHR(VkQueue _queue, const VkPresentInfoKHR *pPresentInfo)
{
   VK_FROM_HANDLE(radv_queue, queue, _queue);
   struct radv_device *device = radv_queue_device(queue);
   VkDevice vk_dev = radv_device_to_handle(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   VkPipelineStageFlags stack_stages[8];
   VkPipelineStageFlags *wait_stages = stack_stages;
   if (pPresentInfo->waitSemaphoreCount > ARRAY_SIZE(stack_stages)) {
      wait_stages = malloc(pPresentInfo->waitSemaphoreCount * sizeof(*wait_stages));
      if (!wait_stages)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   for (uint32_t i = 0; i < pPresentInfo->waitSemaphoreCount; i++)
      wait_stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

   VkResult overall = VK_SUCCESS;

   for (uint32_t s = 0; s < pPresentInfo->swapchainCount; s++) {
      VK_FROM_HANDLE(radv_macos_swapchain, sc, pPresentInfo->pSwapchains[s]);
      uint32_t img_idx = pPresentInfo->pImageIndices[s];
      if (img_idx >= sc->image_count) {
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = VK_ERROR_OUT_OF_DATE_KHR;
         overall = VK_ERROR_OUT_OF_DATE_KHR;
         continue;
      }

      struct radv_macos_swapchain_image *img = &sc->images[img_idx];

      /* 1. Reset fence unconditionally and submit pre-recorded GPU copy waiting on all render-finished semaphores */
      uint64_t t_copy0 = sc->debug_slots ? wsi_monotonic_ns() : 0;
      disp->ResetFences(vk_dev, 1, &img->copy_fence);
      VkSubmitInfo si = {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = (s == 0) ? pPresentInfo->waitSemaphoreCount : 0,
         .pWaitSemaphores = (s == 0) ? pPresentInfo->pWaitSemaphores : NULL,
         .pWaitDstStageMask = (s == 0) ? wait_stages : NULL,
         .commandBufferCount = 1,
         .pCommandBuffers = &img->copy_cmd,
      };
      VkResult res = disp->QueueSubmit(_queue, 1, &si, img->copy_fence);
      if (res == VK_SUCCESS)
         res = disp->WaitForFences(vk_dev, 1, &img->copy_fence, VK_TRUE, RADV_MACOS_WSI_FENCE_TIMEOUT_NS);
      disp->ResetFences(vk_dev, 1, &img->copy_fence);
      uint64_t t_copy1 = sc->debug_slots ? wsi_monotonic_ns() : 0;

      if (res != VK_SUCCESS) {
         fprintf(stderr, "radv-wsi-macos: present copy submit/wait failed: VkResult=%d\n", (int)res);
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = res;
         overall = res;
         continue;
      }

      /* 2. Pick a free IOSurface from decoupled pool (!IOSurfaceIsInUse and not pending/active)
       *    so CPU writes never race with WindowServer scanout/compositing.
       */
      IOSurfaceRef target_surf = NULL;
      for (int attempt = 0; attempt < 32 && !target_surf; attempt++) {
         IOSurfaceRef pending = NULL;
         if (sc->present_box) {
            pthread_mutex_lock(&sc->present_box->mtx);
            pending = sc->present_box->pending_surf;
            pthread_mutex_unlock(&sc->present_box->mtx);
         }
         pthread_mutex_lock(&sc->lock);
         for (uint32_t k = 0; k < sc->iosurface_pool_count; k++) {
            uint32_t pool_idx = (sc->next_pool_idx + k) % sc->iosurface_pool_count;
            IOSurfaceRef cand = sc->iosurface_pool[pool_idx];
            if (cand && cand != pending && cand != sc->last_presented_surf && !IOSurfaceIsInUse(cand)) {
               target_surf = cand;
               sc->next_pool_idx = (pool_idx + 1u) % sc->iosurface_pool_count;
               break;
            }
         }
         pthread_mutex_unlock(&sc->lock);
         if (!target_surf)
            usleep(500);
      }
      if (!target_surf) {
         pthread_mutex_lock(&sc->lock);
         uint32_t pool_idx = sc->next_pool_idx;
         sc->next_pool_idx = (pool_idx + 1u) % sc->iosurface_pool_count;
         target_surf = sc->iosurface_pool[pool_idx];
         pthread_mutex_unlock(&sc->lock);
      }

      /* Copy linear buffer into selected free BGRA8 IOSurface */
      IOSurfaceLock(target_surf, 0, NULL);
      uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(target_surf);
      const uint8_t *src = (const uint8_t *)img->readback_ptr;
      size_t total_bytes = (size_t)sc->stride * sc->extent.height;
      if (sc->is_a2b10g10r10) {
         for (uint32_t y = 0; y < sc->extent.height; y++) {
            const uint32_t *srow = (const uint32_t *)(src + (size_t)y * sc->stride);
            uint8_t *drow = dst + (size_t)y * sc->stride;
            for (uint32_t x = 0; x < sc->extent.width; x++) {
               uint32_t p = srow[x];
               drow[x * 4 + 0] = (uint8_t)((p >> 22) & 0xFFu); /* B */
               drow[x * 4 + 1] = (uint8_t)((p >> 12) & 0xFFu); /* G */
               drow[x * 4 + 2] = (uint8_t)((p >>  2) & 0xFFu); /* R */
               drow[x * 4 + 3] = 0xFFu;
            }
         }
      } else if (!sc->needs_rb_swap) {
         memcpy(dst, src, total_bytes);
      } else {
         for (uint32_t y = 0; y < sc->extent.height; y++) {
            const uint8_t *srow = src + (size_t)y * sc->stride;
            uint8_t *drow = dst + (size_t)y * sc->stride;
            for (uint32_t x = 0; x < sc->extent.width; x++) {
               drow[x * 4 + 0] = srow[x * 4 + 2];
               drow[x * 4 + 1] = srow[x * 4 + 1];
               drow[x * 4 + 2] = srow[x * 4 + 0];
               drow[x * 4 + 3] = srow[x * 4 + 3];
            }
         }
      }

      /* Optional lossless native-res swapchain frame capture (env-gated, zero cost when unset) */
      uint64_t frame_num = 0;
      pthread_mutex_lock(&sc->lock);
      sc->present_count++;
      frame_num = sc->present_count;
      uint64_t now_ns = wsi_monotonic_ns();
      if (sc->stats_enabled) {
         if (sc->present_count == 1) {
            sc->first_present_ns = now_ns;
            sc->last_report_ns = now_ns;
         } else {
            double dt_ms = (double)(now_ns - sc->last_present_ns) / 1e6;
            if (dt_ms < sc->min_dt_ms)
               sc->min_dt_ms = dt_ms;
            if (dt_ms > sc->max_dt_ms)
               sc->max_dt_ms = dt_ms;
            sc->report_frames++;
            double win_s = (double)(now_ns - sc->last_report_ns) / 1e9;
            if (win_s >= 1.0) {
               fprintf(stderr, "radv-wsi-macos: frame=%llu fps=%.2f dt_last=%.2fms (%ux%u)\n",
                       (unsigned long long)sc->present_count, (double)sc->report_frames / win_s,
                       dt_ms, sc->extent.width, sc->extent.height);
               sc->last_report_ns = now_ns;
               sc->report_frames = 0;
            }
         }
         sc->last_present_ns = now_ns;
      }
      bool do_dump = false;
      uint64_t dump_idx = 0;
      uint32_t dbg_pres = 0;
      bool log_pres = sc->debug_slots && sc->extent.width >= 800u && sc->debug_present_count < 30u;
      if (log_pres)
         dbg_pres = ++sc->debug_present_count;
      if (sc->dump_dir && sc->dump_count > 0 && sc->dumped_frames < sc->dump_count) {
         bool active = sc->dump_trigger ? (access(sc->dump_trigger, F_OK) == 0)
                                        : (frame_num >= sc->dump_start);
         if (active && ((frame_num % sc->dump_stride) == 0)) {
            do_dump = true;
            dump_idx = sc->dumped_frames++;
         }
      }
      pthread_mutex_unlock(&sc->lock);

      if (log_pres) {
         struct radv_image *rimg = radv_image_from_handle(img->image);
         uint64_t img_va = rimg ? rimg->bindings[0].addr : 0;
         uint32_t fnv = 2166136261u;
         uint32_t nz = 0;
         size_t step = MAX2((size_t)4, total_bytes / 256u) & ~((size_t)3u);
         uint32_t samples = 0;
         for (size_t off = 0; off + 4 <= total_bytes && samples < 256u; off += step, samples++) {
            uint32_t px = *(const uint32_t *)(dst + off);
            if ((px & 0x00FFFFFFu) != 0)
               nz++;
            fnv ^= px;
            fnv *= 16777619u;
         }
         fprintf(stderr, "radv-wsi-slot: present#%u frame=%llu sc#%u img_idx=%u wait_sems=%u img_va=0x%llx copy_ms=%.2f nz=%u/%u hash=0x%08x\n",
                 dbg_pres, (unsigned long long)frame_num, sc->sc_id, img_idx,
                 (s == 0) ? pPresentInfo->waitSemaphoreCount : 0u,
                 (unsigned long long)img_va, (double)(t_copy1 - t_copy0) / 1e6,
                 nz, samples, fnv);
      }

      if (do_dump) {
         char path[512];
         snprintf(path, sizeof(path), "%s/sc%u_f%05llu_%ux%u_s%u.bgra",
                  sc->dump_dir, sc->sc_id, (unsigned long long)dump_idx,
                  sc->extent.width, sc->extent.height, sc->stride);
         FILE *fp = fopen(path, "wb");
         if (fp) {
            fwrite(dst, 1, total_bytes, fp);
            fclose(fp);
         }
      }
      IOSurfaceUnlock(target_surf, 0, NULL);

      pthread_mutex_lock(&sc->lock);
      sc->last_presented_surf = target_surf;
      pthread_mutex_unlock(&sc->lock);

      /* 3. Update private plain CALayer sublayer with coalesced main-thread CATransaction */
      @autoreleasepool {
         CALayer *sub = sc->content_layer;
         CALayer *parent = sc->parent_layer;
         if ([NSThread isMainThread]) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (parent)
               sub.frame = parent.bounds;
            sub.contents = (id)target_surf;
            [CATransaction commit];
         } else {
            struct radv_macos_present_box *box = sc->present_box;
            bool schedule_blk = false;
            pthread_mutex_lock(&box->mtx);
            if (!box->destroyed) {
               if (box->pending_surf)
                  CFRelease(box->pending_surf);
               box->pending_surf = target_surf;
               CFRetain(box->pending_surf);
               if (!box->scheduled) {
                  box->scheduled = true;
                  atomic_fetch_add(&box->refcount, 1);
                  schedule_blk = true;
               }
            }
            pthread_mutex_unlock(&box->mtx);

            if (schedule_blk) {
               CFRetain((CFTypeRef)sub);
               CFRetain((CFTypeRef)parent);
               dispatch_async(dispatch_get_main_queue(), ^{
                  IOSurfaceRef to_show = NULL;
                  pthread_mutex_lock(&box->mtx);
                  box->scheduled = false;
                  if (!box->destroyed && box->pending_surf) {
                     to_show = box->pending_surf;
                     box->pending_surf = NULL;
                  }
                  pthread_mutex_unlock(&box->mtx);

                  if (to_show) {
                     [CATransaction begin];
                     [CATransaction setDisableActions:YES];
                     sub.frame = parent.bounds;
                     sub.contents = (id)to_show;
                     [CATransaction commit];
                     CFRelease(to_show);
                  }
                  CFRelease((CFTypeRef)parent);
                  CFRelease((CFTypeRef)sub);
                  present_box_unref(box);
               });
            }
         }
      }

      if (pPresentInfo->pResults)
         pPresentInfo->pResults[s] = VK_SUCCESS;
   }

   if (wait_stages != stack_stages)
      free(wait_stages);
   return overall;
}

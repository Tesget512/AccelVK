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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_device.h"
#include "radv_entrypoints.h"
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

#define RADV_MACOS_WSI_MAX_IMAGES 4u
#define RADV_MACOS_WSI_FENCE_TIMEOUT_NS (2ULL * 1000000000ULL)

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
   IOSurfaceRef iosurface;
   VkCommandPool cmd_pool;
   VkCommandBuffer copy_cmd;
   VkFence copy_fence;
};

struct radv_macos_swapchain {
   struct vk_object_base base;
   struct radv_device *device;
   struct radv_macos_surface *surface;
   VkFormat format;
   VkExtent2D extent;
   uint32_t stride;
   uint32_t image_count;
   uint32_t next_acquire_idx;
   bool needs_rb_swap;
   struct radv_macos_swapchain_image images[RADV_MACOS_WSI_MAX_IMAGES];
};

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
   { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_B8G8R8A8_SRGB,  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_SRGB,  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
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
   if (img->iosurface)
      CFRelease(img->iosurface);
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

   struct radv_macos_swapchain *sc =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*sc), VK_OBJECT_TYPE_SWAPCHAIN_KHR);
   if (!sc)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   sc->device = device;
   sc->surface = surf;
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

   uint32_t gfx_qf = 0;
   for (uint32_t i = 0; i < pdev->num_queues; i++) {
      if (pdev->vk_queue_to_radv[i] == RADV_QUEUE_GENERAL) {
         gfx_qf = i;
         break;
      }
   }

   VkResult result = VK_SUCCESS;
   for (uint32_t i = 0; i < sc->image_count; i++) {
      struct radv_macos_swapchain_image *img = &sc->images[i];

      /* 1. RADV OPTIMAL-tiled Swapchain VkImage (DEVICE_LOCAL VRAM) */
      VkImageCreateInfo ici = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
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

      /* 3. Linear BGRA8 IOSurface for zero-Metal CALayer presentation */
      img->iosurface = create_bgra_iosurface(sc->extent.width, sc->extent.height, sc->stride);
      if (!img->iosurface) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }

      /* 4. Pre-recorded present copy command buffer (PRESENT_SRC -> TRANSFER_SRC -> copy -> PRESENT_SRC) */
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

   for (uint32_t i = 0; i < sc->image_count; i++)
      destroy_swapchain_image(device, &sc->images[i]);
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

   uint32_t idx = sc->next_acquire_idx;
   sc->next_acquire_idx = (idx + 1u) % sc->image_count;
   *pImageIndex = idx;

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
      wait_stages[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;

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

      /* 1. Submit pre-recorded GPU copy waiting on the app's render-finished semaphores */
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
      if (res == VK_SUCCESS)
         disp->ResetFences(vk_dev, 1, &img->copy_fence);

      if (res != VK_SUCCESS) {
         fprintf(stderr, "radv-wsi-macos: present copy submit/wait failed: VkResult=%d\n", (int)res);
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = res;
         overall = res;
         continue;
      }

      /* 2. Copy linear buffer into BGRA8 IOSurface */
      IOSurfaceLock(img->iosurface, 0, NULL);
      uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(img->iosurface);
      const uint8_t *src = (const uint8_t *)img->readback_ptr;
      size_t total_bytes = (size_t)sc->stride * sc->extent.height;
      if (!sc->needs_rb_swap) {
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
      IOSurfaceUnlock(img->iosurface, 0, NULL);

      /* 3. Hand IOSurface to QuartzCore CALayer for WindowServer compositing (zero Metal) */
      @autoreleasepool {
         CALayer *layer = sc->surface->layer;
         IOSurfaceRef surf = img->iosurface;
         CFRetain(surf);
         CFRetain((CFTypeRef)layer);
         void (^apply_present)(void) = ^{
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            layer.contents = (id)surf;
            [CATransaction commit];
            CFRelease(surf);
            CFRelease((CFTypeRef)layer);
         };
         if ([NSThread isMainThread]) {
            apply_present();
         } else {
            dispatch_async(dispatch_get_main_queue(), apply_present);
         }
      }

      if (pPresentInfo->pResults)
         pPresentInfo->pResults[s] = VK_SUCCESS;
   }

   if (wait_stages != stack_stages)
      free(wait_stages);
   return overall;
}

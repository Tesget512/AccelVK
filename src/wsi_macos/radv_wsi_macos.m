/*
 * AccelVK Clean-Room macOS WSI (VK_KHR_surface + VK_EXT_metal_surface + VK_KHR_swapchain)
 *
 * Uses zero-copy GPU-direct IOSurface (imported via IOAccelResourceCreate) + QuartzCore
 * (isolated plain CALayer sublayer) ONLY — ZERO Metal.framework dependency, zero
 * MTLCommandQueue / MTLBlitCommandEncoder, zero CPU readback / unpack / memcpy.
 * All 3D rendering and format-converting blits execute 100% on Mesa RADV + ACO over IOAccelerator.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CALayer.h>
#import <QuartzCore/CATransaction.h>
#import <dispatch/dispatch.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "radv_device.h"
#include "radv_device_memory.h"
#include "radv_entrypoints.h"
#include "radv_image.h"
#include "radv_instance.h"
#include "radv_physical_device.h"
#include "radv_queue.h"
#include "radv_cmd_buffer.h"
#include "meta/radv_meta.h"
#include "winsys/ioaccel/radv_ioaccel_winsys.h"

#include "util/u_math.h"
#include "vk_fence.h"
#include "vk_object.h"
#include "vk_semaphore.h"
#include "vk_sync.h"
#include "vk_util.h"
#include "vulkan/vk_icd.h"

#define RADV_MACOS_WSI_MAX_IMAGES     8u
#define RADV_MACOS_WSI_IOSURFACE_POOL 6u
#define RADV_MACOS_WSI_PRESENT_Q_CAP  16u
#define RADV_MACOS_WSI_FENCE_TIMEOUT_NS (5ULL * 1000000000ULL)

struct radv_macos_surface_state {
   atomic_int refcount;
   pthread_mutex_t mtx;
   CALayer *content_layer;
   uint64_t active_sc_gen;
   bool destroyed;
};

struct radv_macos_surface {
   /* Must be first member for Khronos Vulkan Loader ICD compatibility */
   VkIcdSurfaceMetal icd;
   CALayer *layer;
   struct radv_macos_surface_state *state;
};

struct radv_macos_iosurf_slot {
   IOSurfaceRef surf;
   VkImage linear_img;
   struct radv_device_memory *linear_mem;
   VkFence blit_fence;
   bool in_flight;
};

struct radv_macos_swapchain_image {
   VkImage image;
   VkDeviceMemory memory;
   VkCommandPool cmd_pool;
   VkCommandBuffer blit_cmds[RADV_MACOS_WSI_IOSURFACE_POOL];
   uint64_t submitted_seq;
   uint64_t completed_seq;
};

struct radv_macos_present_item {
   uint32_t img_idx;
   uint32_t pool_idx;
   uint64_t seq;
   uint64_t present_id;
   uint64_t submit_ns;
   VkPresentModeKHR present_mode;
   VkFence present_fence;
};

struct radv_macos_present_box {
   atomic_int refcount;
   pthread_mutex_t mtx;
   IOSurfaceRef pending_surf;
   IOSurfaceRef displayed_surf;
   struct radv_macos_surface_state *surf_state;
   uint64_t sc_gen;
   bool opaque;
   bool wants_edr;
   bool edr_applied;
   bool applied_edr;
   bool scheduled;
   bool destroyed;
};

/* Independent CVDisplayLink VSync pacer (callback NEVER touches sc->lock or box->mtx) */
struct radv_macos_vsync {
   CVDisplayLinkRef link;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   uint64_t vblank_seq;
   uint64_t last_fallback_ns;
   bool active;
   bool stopped;
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static CVReturn
wsi_display_link_cb(CVDisplayLinkRef displayLink,
                    const CVTimeStamp *inNow,
                    const CVTimeStamp *inOutputTime,
                    CVOptionFlags flagsIn,
                    CVOptionFlags *flagsOut,
                    void *ctx)
{
   (void)displayLink;
   (void)inNow;
   (void)inOutputTime;
   (void)flagsIn;
   (void)flagsOut;
   struct radv_macos_vsync *vs = (struct radv_macos_vsync *)ctx;
   pthread_mutex_lock(&vs->mtx);
   vs->vblank_seq++;
   pthread_cond_broadcast(&vs->cond);
   pthread_mutex_unlock(&vs->mtx);
   return kCVReturnSuccess;
}

static void
wsi_vsync_ensure_started(struct radv_macos_vsync *vs)
{
   if (vs->active || vs->link || vs->stopped)
      return;

   CVDisplayLinkRef dl = NULL;
   if (CVDisplayLinkCreateWithActiveCGDisplays(&dl) == kCVReturnSuccess && dl) {
      if (CVDisplayLinkSetOutputCallback(dl, wsi_display_link_cb, vs) == kCVReturnSuccess &&
          CVDisplayLinkStart(dl) == kCVReturnSuccess) {
         vs->link = dl;
         vs->active = true;
      } else {
         CVDisplayLinkRelease(dl);
      }
   }
}

static void
wsi_vsync_init(struct radv_macos_vsync *vs, bool enable_fifo)
{
   memset(vs, 0, sizeof(*vs));
   pthread_mutex_init(&vs->mtx, NULL);
   pthread_cond_init(&vs->cond, NULL);
   if (enable_fifo)
      wsi_vsync_ensure_started(vs);
}

static void
wsi_vsync_signal_stop(struct radv_macos_vsync *vs)
{
   pthread_mutex_lock(&vs->mtx);
   vs->stopped = true;
   pthread_cond_broadcast(&vs->cond);
   pthread_mutex_unlock(&vs->mtx);
}

static void
wsi_vsync_destroy(struct radv_macos_vsync *vs)
{
   wsi_vsync_signal_stop(vs);
   if (vs->link) {
      /* Stop outside vs->mtx so any in-flight CVDisplayLink callback finishes without deadlock */
      CVDisplayLinkStop(vs->link);
      CVDisplayLinkRelease(vs->link);
      vs->link = NULL;
   }
   vs->active = false;
   pthread_cond_destroy(&vs->cond);
   pthread_mutex_destroy(&vs->mtx);
}
#pragma clang diagnostic pop

static struct radv_macos_present_box *
present_box_create(struct radv_macos_surface_state *surf_state, uint64_t sc_gen,
                   bool opaque, bool wants_edr)
{
   struct radv_macos_present_box *b = calloc(1, sizeof(*b));
   if (!b)
      return NULL;
   atomic_init(&b->refcount, 1);
   pthread_mutex_init(&b->mtx, NULL);
   b->surf_state = surf_state;
   if (surf_state)
      atomic_fetch_add(&surf_state->refcount, 1);
   b->sc_gen = sc_gen;
   b->opaque = opaque;
   b->wants_edr = wants_edr;
   return b;
}

static struct radv_macos_surface_state *
surface_state_create(void)
{
   struct radv_macos_surface_state *st = calloc(1, sizeof(*st));
   if (!st)
      return NULL;
   atomic_init(&st->refcount, 1);
   pthread_mutex_init(&st->mtx, NULL);
   return st;
}

static void
surface_state_unref(struct radv_macos_surface_state *st)
{
   if (!st)
      return;
   if (atomic_fetch_sub(&st->refcount, 1) == 1) {
      if (st->content_layer)
         CFRelease((CFTypeRef)st->content_layer);
      pthread_mutex_destroy(&st->mtx);
      free(st);
   }
}

static void
present_box_unref(struct radv_macos_present_box *b)
{
   if (!b)
      return;
   if (atomic_fetch_sub(&b->refcount, 1) == 1) {
      if (b->pending_surf)
         CFRelease(b->pending_surf);
      if (b->displayed_surf)
         CFRelease(b->displayed_surf);
      surface_state_unref(b->surf_state);
      pthread_mutex_destroy(&b->mtx);
      free(b);
   }
}

struct radv_macos_swapchain {
   struct vk_object_base base;
   struct radv_device *device;
   struct radv_macos_surface *surface;
   struct radv_macos_surface_state *surf_state;
   uint64_t sc_gen;
   CALayer *parent_layer;
   CALayer *content_layer;
   pthread_mutex_t lock;
   pthread_cond_t seq_cond;
   pthread_cond_t pool_cond;
   pthread_cond_t present_q_cond;
   pthread_cond_t present_id_cond;
   struct radv_macos_present_box *present_box;
   VkFormat format;
   VkFormat linear_format;
   VkColorSpaceKHR color_space;
   VkPresentModeKHR present_mode;
   VkCompositeAlphaFlagBitsKHR composite_alpha;
   uint32_t iosurf_pixfmt;
   uint32_t iosurf_bpe;
   bool wants_edr;
   VkExtent2D extent;
   uint32_t created_layer_w;
   uint32_t created_layer_h;
   CGFloat created_scale;
   bool had_nonzero_layer_bounds;
   uint32_t stride;
   uint64_t iosurf_alloc_size;
   uint32_t image_count;
   uint32_t next_acquire_idx;
   bool use_direct_copy;
   bool retired;
   struct radv_macos_swapchain_image images[RADV_MACOS_WSI_MAX_IMAGES];
   struct radv_macos_iosurf_slot iosurf_slots[RADV_MACOS_WSI_IOSURFACE_POOL];
   uint32_t iosurface_pool_count;
   uint32_t next_pool_idx;
   IOSurfaceRef last_presented_surf;

   /* Ordered asynchronous background presentation thread */
   struct radv_macos_vsync vsync;
   uint64_t last_vblank_seq;
   pthread_t present_thread;
   bool present_thread_started;
   bool present_thread_stop;
   bool present_lost;
   uint64_t completed_present_id;
   struct radv_macos_present_item present_q[RADV_MACOS_WSI_PRESENT_Q_CAP];
   uint32_t present_q_head;
   uint32_t present_q_tail;
   uint32_t present_q_count;

   /* Optional zero-overhead telemetry / lossless frame dump (env-gated) */
   uint32_t sc_id;
   bool stats_enabled;
   bool perf_stats_enabled;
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
   double perf_wait_fence_ms;
   double perf_present_submit_ms;
   double perf_acquire_wait_ms;
   uint64_t perf_frames;
   uint64_t perf_acquires;
   uint64_t perf_last_report_ns;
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
query_layer_pixel_size_and_scale(CALayer *layer, uint32_t *out_w, uint32_t *out_h, CGFloat *out_scale)
{
   @autoreleasepool {
      if (!layer) {
         *out_w = 0;
         *out_h = 0;
         if (out_scale)
            *out_scale = 1.0;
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
      if (out_scale)
         *out_scale = scale;
   }
}

static void
query_layer_pixel_size(CALayer *layer, uint32_t *out_w, uint32_t *out_h)
{
   query_layer_pixel_size_and_scale(layer, out_w, out_h, NULL);
}

static uint64_t
wsi_vsync_wait_next(struct radv_macos_vsync *vs, uint64_t last_seq)
{
   if (vs->active) {
      /* Wait for next hardware display VBlank (50 ms safety fallback for headless/asleep display) */
      uint64_t deadline_ns = wsi_monotonic_ns() + 50000000ULL;
      pthread_mutex_lock(&vs->mtx);
      while (vs->vblank_seq <= last_seq && !vs->stopped) {
         uint64_t now_ns = wsi_monotonic_ns();
         if (now_ns >= deadline_ns)
            break;
         uint64_t rem_ns = deadline_ns - now_ns;
         struct timespec rel_ts = {
            .tv_sec = (time_t)(rem_ns / 1000000000ULL),
            .tv_nsec = (long)(rem_ns % 1000000000ULL),
         };
         if (pthread_cond_timedwait_relative_np(&vs->cond, &vs->mtx, &rel_ts) == ETIMEDOUT &&
             wsi_monotonic_ns() >= deadline_ns)
            break;
      }
      uint64_t cur = vs->vblank_seq;
      pthread_mutex_unlock(&vs->mtx);
      return cur;
   }

   /* Headless fallback: pace FIFO at 60 Hz (16.667 ms) on monotonic clock */
   const uint64_t period_ns = 16666667ULL;
   uint64_t now_ns = wsi_monotonic_ns();
   if (vs->last_fallback_ns == 0) {
      vs->last_fallback_ns = now_ns;
      return last_seq + 1;
   }
   uint64_t target_ns = vs->last_fallback_ns + period_ns;
   if (target_ns > now_ns) {
      uint64_t wait_ns = target_ns - now_ns;
      pthread_mutex_lock(&vs->mtx);
      if (!vs->stopped) {
         struct timespec rel_ts = {
            .tv_sec = (time_t)(wait_ns / 1000000000ULL),
            .tv_nsec = (long)(wait_ns % 1000000000ULL),
         };
         pthread_cond_timedwait_relative_np(&vs->cond, &vs->mtx, &rel_ts);
      }
      pthread_mutex_unlock(&vs->mtx);
      now_ns = wsi_monotonic_ns();
   }
   vs->last_fallback_ns = now_ns;
   return last_seq + 1;
}

static CFStringRef
wsi_cg_colorspace_name(VkColorSpaceKHR cs, uint32_t pixfmt, bool *out_wants_edr)
{
   bool edr = false;
   CFStringRef name = NULL;
   switch (cs) {
   case VK_COLOR_SPACE_HDR10_ST2084_EXT:
      name = kCGColorSpaceITUR_2100_PQ;
      edr = true;
      break;
   case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
      name = kCGColorSpaceExtendedLinearSRGB;
      edr = true;
      break;
   case VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT:
      name = kCGColorSpaceExtendedSRGB;
      edr = true;
      break;
   case VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT:
      name = kCGColorSpaceDisplayP3;
      edr = false;
      break;
   case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:
   default:
      /* Leave default 8-bit BGRA8 untagged (standard sRGB pass-through); tag 10-bit/FP16 explicitly */
      if (pixfmt == 'RGhA') {
         name = kCGColorSpaceExtendedLinearSRGB;
         edr = true;
      } else if (pixfmt == 'l10r') {
         name = kCGColorSpaceSRGB;
      }
      break;
   }
   if (out_wants_edr)
      *out_wants_edr = edr;
   return name;
}

static void
wsi_choose_iosurface_format(VkFormat fmt, VkColorSpaceKHR cs,
                            VkFormat *out_linear_fmt, bool *out_direct_copy,
                            uint32_t *out_pixfmt, uint32_t *out_bpe, bool *out_wants_edr)
{
   switch (fmt) {
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      *out_linear_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
      *out_direct_copy = true;
      *out_pixfmt = 'RGhA'; /* kCVPixelFormatType_64RGBAHalf */
      *out_bpe = 8u;
      break;
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      *out_linear_fmt = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
      *out_direct_copy = true;
      *out_pixfmt = 'l10r'; /* kCVPixelFormatType_ARGB2101010LEPacked */
      *out_bpe = 4u;
      break;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      /* Preserve full 10-bit precision via A2B10G10R10 -> A2R10G10B10 ('l10r') blit */
      *out_linear_fmt = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
      *out_direct_copy = false;
      *out_pixfmt = 'l10r';
      *out_bpe = 4u;
      break;
   case VK_FORMAT_B8G8R8A8_SRGB:
   case VK_FORMAT_R8G8B8A8_SRGB:
      *out_linear_fmt = VK_FORMAT_B8G8R8A8_SRGB;
      *out_direct_copy = (fmt == VK_FORMAT_B8G8R8A8_SRGB);
      *out_pixfmt = 'BGRA';
      *out_bpe = 4u;
      break;
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_UNORM:
   default:
      *out_linear_fmt = VK_FORMAT_B8G8R8A8_UNORM;
      *out_direct_copy = (fmt == VK_FORMAT_B8G8R8A8_UNORM);
      *out_pixfmt = 'BGRA';
      *out_bpe = 4u;
      break;
   }
   wsi_cg_colorspace_name(cs, *out_pixfmt, out_wants_edr);
}

static IOSurfaceRef
create_wsi_iosurface(uint32_t width, uint32_t height, uint32_t stride, uint64_t alloc_size,
                     uint32_t pix_fmt, uint32_t bpe, VkColorSpaceKHR cs)
{
   @autoreleasepool {
      NSDictionary *props = @{
         (NSString *)kIOSurfaceWidth : @(width),
         (NSString *)kIOSurfaceHeight : @(height),
         (NSString *)kIOSurfaceBytesPerElement : @(bpe),
         (NSString *)kIOSurfaceBytesPerRow : @(stride),
         (NSString *)kIOSurfaceAllocSize : @(alloc_size),
         (NSString *)kIOSurfacePixelFormat : @(pix_fmt),
      };
      IOSurfaceRef surf = IOSurfaceCreate((CFDictionaryRef)props);
      if (!surf)
         return NULL;

      CFStringRef cs_name = wsi_cg_colorspace_name(cs, pix_fmt, NULL);
      if (cs_name) {
         CGColorSpaceRef cgcs = CGColorSpaceCreateWithName(cs_name);
         if (cgcs) {
            CFPropertyListRef plist = CGColorSpaceCopyPropertyList(cgcs);
            if (plist) {
               IOSurfaceSetValue(surf, kIOSurfaceColorSpace, plist);
               CFRelease(plist);
            }
            CGColorSpaceRelease(cgcs);
         }
      }
      return surf;
   }
}

static VkResult
wsi_check_swapchain_geometry(struct radv_macos_swapchain *sc)
{
   if (sc->retired || sc->present_thread_stop)
      return VK_ERROR_OUT_OF_DATE_KHR;
   if (!sc->parent_layer)
      return VK_ERROR_SURFACE_LOST_KHR;

   uint32_t cur_w = 0, cur_h = 0;
   CGFloat cur_scale = 1.0;
   query_layer_pixel_size_and_scale(sc->parent_layer, &cur_w, &cur_h, &cur_scale);
   if (cur_w == 0 || cur_h == 0)
      return sc->had_nonzero_layer_bounds ? VK_ERROR_OUT_OF_DATE_KHR : VK_SUCCESS;

   if (!sc->had_nonzero_layer_bounds) {
      sc->had_nonzero_layer_bounds = true;
      sc->created_layer_w = cur_w;
      sc->created_layer_h = cur_h;
      sc->created_scale = cur_scale;
      if (cur_w != sc->extent.width || cur_h != sc->extent.height)
         return VK_SUBOPTIMAL_KHR;
      return VK_SUCCESS;
   }
   if (cur_w != sc->created_layer_w || cur_h != sc->created_layer_h ||
       fabs(cur_scale - sc->created_scale) > 0.01) {
      return VK_SUBOPTIMAL_KHR;
   }
   return VK_SUCCESS;
}

static void
apply_layer_present_on_main(CALayer *parent, CALayer *sub,
                            struct radv_macos_present_box *box,
                            IOSurfaceRef to_show)
{
   struct radv_macos_surface_state *st = box->surf_state;
   bool is_current = true;
   if (st) {
      pthread_mutex_lock(&st->mtx);
      is_current = (!st->destroyed && st->active_sc_gen == box->sc_gen);
      pthread_mutex_unlock(&st->mtx);
   }
   if (!is_current) {
      CFRelease(to_show);
      return;
   }

   [CATransaction begin];
   [CATransaction setDisableActions:YES];
   if (sub.superlayer != parent)
      [parent addSublayer:sub];
   BOOL want_opaque = box->opaque ? YES : NO;
   if (sub.opaque != want_opaque)
      sub.opaque = want_opaque;
   /* Cache EDR selector lookup once and apply only on first present or state change. */
   if (!box->edr_applied || box->applied_edr != box->wants_edr) {
      static SEL edr_sel = NULL;
      static dispatch_once_t edr_once;
      dispatch_once(&edr_once, ^{
         edr_sel = NSSelectorFromString(@"setWantsExtendedDynamicRangeContent:");
      });
      if (edr_sel && [sub respondsToSelector:edr_sel]) {
         [sub setValue:(box->wants_edr ? @YES : @NO)
                forKey:@"wantsExtendedDynamicRangeContent"];
      }
      box->edr_applied = true;
      box->applied_edr = box->wants_edr;
   }
   CGRect pb = parent.bounds;
   if (!CGRectEqualToRect(sub.frame, pb))
      sub.frame = pb;
   CGFloat ps = parent.contentsScale;
   if (ps > 0.0 && fabs(sub.contentsScale - ps) > 0.01)
      sub.contentsScale = ps;
   sub.contents = (id)to_show;
   [CATransaction commit];

   IOSurfaceRef old_displayed = NULL;
   pthread_mutex_lock(&box->mtx);
   if (!box->destroyed) {
      if (box->displayed_surf != to_show) {
         old_displayed = box->displayed_surf;
         box->displayed_surf = to_show;
         to_show = NULL;
      }
   }
   pthread_mutex_unlock(&box->mtx);

   if (old_displayed)
      CFRelease(old_displayed);
   if (to_show)
      CFRelease(to_show);
}

static void
schedule_layer_present(struct radv_macos_swapchain *sc, IOSurfaceRef target_surf)
{
   @autoreleasepool {
      CALayer *sub = sc->content_layer;
      CALayer *parent = sc->parent_layer;
      struct radv_macos_present_box *box = sc->present_box;
      if (!sub || !parent || !box)
         return;

      if ([NSThread isMainThread]) {
         bool destroyed = false;
         pthread_mutex_lock(&box->mtx);
         destroyed = box->destroyed;
         pthread_mutex_unlock(&box->mtx);
         if (!destroyed) {
            CFRetain(target_surf);
            apply_layer_present_on_main(parent, sub, box, target_surf);
         }
         return;
      }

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

            if (to_show)
               apply_layer_present_on_main(parent, sub, box, to_show);
            CFRelease((CFTypeRef)parent);
            CFRelease((CFTypeRef)sub);
            present_box_unref(box);
         });
      }
   }
}

static void *
present_thread_main(void *arg)
{
   pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
   pthread_setname_np("accelvk.wsi.present");

   struct radv_macos_swapchain *sc = (struct radv_macos_swapchain *)arg;
   struct radv_device *device = sc->device;
   VkDevice vk_dev = radv_device_to_handle(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   while (true) {
      pthread_mutex_lock(&sc->lock);
      while (sc->present_q_count == 0 && !sc->present_thread_stop)
         pthread_cond_wait(&sc->present_q_cond, &sc->lock);
      if (sc->present_q_count == 0 && sc->present_thread_stop) {
         pthread_mutex_unlock(&sc->lock);
         break;
      }
      struct radv_macos_present_item item = sc->present_q[sc->present_q_head];
      sc->present_q_head = (sc->present_q_head + 1u) % RADV_MACOS_WSI_PRESENT_Q_CAP;
      sc->present_q_count--;
      pthread_mutex_unlock(&sc->lock);

      struct radv_macos_iosurf_slot *slot = &sc->iosurf_slots[item.pool_idx];

      bool fprof = radv_ioaccel_frame_prof_enabled();
      uint64_t fprof_bw0 = 0;
      if (fprof) {
         radv_ioaccel_prof_set_in_wsi_blit_wait(true);
         fprof_bw0 = radv_ioaccel_prof_now_ns();
      }
      uint64_t t_wf0 = sc->perf_stats_enabled ? wsi_monotonic_ns() : 0;
      VkResult res = disp->WaitForFences(vk_dev, 1, &slot->blit_fence, VK_TRUE,
                                         RADV_MACOS_WSI_FENCE_TIMEOUT_NS);
      if (fprof) {
         uint64_t fprof_bw_ns = radv_ioaccel_prof_now_ns() - fprof_bw0;
         radv_ioaccel_prof_set_in_wsi_blit_wait(false);
         radv_ioaccel_prof_record_wsi_blit_wait(fprof_bw_ns);
      }
      uint64_t t_wf1 = sc->perf_stats_enabled ? wsi_monotonic_ns() : 0;

      /* Signal VK_KHR_swapchain_maintenance1 / VK_EXT_swapchain_maintenance1 present fence
       * as soon as the GPU blit (and all client wait semaphores) have completed.
       */
      if (item.present_fence != VK_NULL_HANDLE) {
         VK_FROM_HANDLE(vk_fence, pfence, item.present_fence);
         struct vk_sync *psync = vk_fence_get_active_sync(pfence);
         if (psync) {
            VkResult pf_res = vk_sync_signal(&device->vk, psync, 0);
            if (pf_res != VK_SUCCESS && res == VK_SUCCESS)
               res = pf_res;
         }
      }

      /* In VK_PRESENT_MODE_FIFO_KHR, pace frame presentation to real display VBlank
       * (CVDisplayLink callback runs on its own lock, never holding sc->lock).
       * Wait BEFORE releasing completed_seq / completed_present_id so FIFO frames never
       * drop at box->pending_surf and AcquireNextImage/WaitForPresent align with VBlank.
       */
      if (item.present_mode == VK_PRESENT_MODE_FIFO_KHR && res == VK_SUCCESS) {
         pthread_mutex_lock(&sc->lock);
         bool skip_vsync = sc->present_thread_stop || sc->retired;
         pthread_mutex_unlock(&sc->lock);
         if (!skip_vsync) {
            wsi_vsync_ensure_started(&sc->vsync);
            uint64_t fprof_vs0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
            sc->last_vblank_seq = wsi_vsync_wait_next(&sc->vsync, sc->last_vblank_seq);
            if (fprof)
               radv_ioaccel_prof_record_wsi_vsync_wait(radv_ioaccel_prof_now_ns() - fprof_vs0);
         }
      }

      /* Release swapchain image slot immediately so AcquireNextImage can reuse it */
      pthread_mutex_lock(&sc->lock);
      if (item.seq > sc->images[item.img_idx].completed_seq)
         sc->images[item.img_idx].completed_seq = item.seq;
      pthread_cond_broadcast(&sc->seq_cond);

      bool stopping = sc->present_thread_stop || sc->retired;
      uint64_t frame_num = 0;
      bool do_dump = false;
      uint64_t dump_idx = 0;

      if (res == VK_SUCCESS && !stopping) {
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
         if (sc->perf_stats_enabled && sc->extent.width >= 800u) {
            sc->perf_wait_fence_ms += (double)(t_wf1 - t_wf0) / 1e6;
            sc->perf_frames++;
            if (sc->perf_last_report_ns == 0)
               sc->perf_last_report_ns = now_ns;
            double pwin = (double)(now_ns - sc->perf_last_report_ns) / 1e9;
            if (pwin >= 2.0 && sc->perf_frames > 0) {
               double acq_ms = sc->perf_acquires ? (sc->perf_acquire_wait_ms / (double)sc->perf_acquires) : 0.0;
               fprintf(stderr,
                       "radv-perf-wsi: fps=%.2f async_wait_fence_ms=%.2f present_submit_ms=%.2f acquire_wait_ms=%.2f cpu_unpack_memcpy_ms=0.00 (n=%llu)\n",
                       (double)sc->perf_frames / pwin,
                       sc->perf_wait_fence_ms / (double)sc->perf_frames,
                       sc->perf_present_submit_ms / (double)sc->perf_frames,
                       acq_ms,
                       (unsigned long long)sc->perf_frames);
               sc->perf_wait_fence_ms = 0.0;
               sc->perf_present_submit_ms = 0.0;
               sc->perf_acquire_wait_ms = 0.0;
               sc->perf_frames = 0;
               sc->perf_acquires = 0;
               sc->perf_last_report_ns = now_ns;
            }
         }
         if (sc->dump_dir && sc->dump_count > 0 && sc->dumped_frames < sc->dump_count) {
            bool active = sc->dump_trigger ? (access(sc->dump_trigger, F_OK) == 0)
                                           : (frame_num >= sc->dump_start);
            if (active && ((frame_num % sc->dump_stride) == 0)) {
               do_dump = true;
               dump_idx = sc->dumped_frames++;
            }
         }
      }
      pthread_mutex_unlock(&sc->lock);

      if (res != VK_SUCCESS) {
         fprintf(stderr, "radv-wsi-macos: async blit fence wait failed: VkResult=%d\n", (int)res);
      } else if (!stopping) {
         if (do_dump) {
            IOSurfaceLock(slot->surf, kIOSurfaceLockReadOnly, NULL);
            const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(slot->surf);
            if (base) {
               char path[512];
               snprintf(path, sizeof(path), "%s/sc%u_f%05llu_%ux%u_s%u.bgra",
                        sc->dump_dir, sc->sc_id, (unsigned long long)dump_idx,
                        sc->extent.width, sc->extent.height, sc->stride);
               FILE *fp = fopen(path, "wb");
               if (fp) {
                  uint32_t row_bytes = sc->extent.width * sc->iosurf_bpe;
                  if (sc->stride == row_bytes) {
                     fwrite(base, 1, (size_t)sc->stride * sc->extent.height, fp);
                  } else {
                     for (uint32_t y = 0; y < sc->extent.height; y++)
                        fwrite(base + (size_t)y * sc->stride, 1, row_bytes, fp);
                  }
                  fclose(fp);
               }
            }
            IOSurfaceUnlock(slot->surf, kIOSurfaceLockReadOnly, NULL);
         }

         schedule_layer_present(sc, slot->surf);
      }

      pthread_mutex_lock(&sc->lock);
      if (res == VK_SUCCESS && !stopping) {
         sc->last_presented_surf = slot->surf;
         if (item.present_id > sc->completed_present_id) {
            sc->completed_present_id = item.present_id;
            pthread_cond_broadcast(&sc->present_id_cond);
         }
      } else if (res != VK_SUCCESS) {
         sc->present_lost = true;
         pthread_cond_broadcast(&sc->present_id_cond);
      }
      slot->in_flight = false;
      pthread_cond_broadcast(&sc->pool_cond);
      pthread_mutex_unlock(&sc->lock);
   }

   return NULL;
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
   surf->state = surface_state_create();
   if (!surf->state) {
      CFRelease((CFTypeRef)surf->layer);
      vk_free2(&instance->vk.alloc, pAllocator, surf);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *pSurface = VkIcdSurfaceBase_to_handle(&surf->icd.base);
   return VK_SUCCESS;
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

VKAPI_ATTR void VKAPI_CALL
radv_DestroySurfaceKHR(VkInstance _instance, VkSurfaceKHR _surface,
                       const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(radv_instance, instance, _instance);
   if (_surface == VK_NULL_HANDLE)
      return;

   struct radv_macos_surface *surf = (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(_surface);
   if (surf->state) {
      CALayer *sub = nil;
      pthread_mutex_lock(&surf->state->mtx);
      surf->state->destroyed = true;
      sub = surf->state->content_layer;
      surf->state->content_layer = nil;
      pthread_mutex_unlock(&surf->state->mtx);
      if (sub) {
         detach_content_layer(sub);
         CFRelease((CFTypeRef)sub);
      }
      surface_state_unref(surf->state);
      surf->state = NULL;
   }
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
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   (void)surface;
   *pSupported = (queueFamilyIndex < pdev->num_queues &&
                  pdev->vk_queue_to_radv[queueFamilyIndex] == RADV_QUEUE_GENERAL)
                    ? VK_TRUE
                    : VK_FALSE;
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

static const VkPresentModeKHR kMacOSPresentModes[] = {
   VK_PRESENT_MODE_FIFO_KHR,
   VK_PRESENT_MODE_IMMEDIATE_KHR,
   VK_PRESENT_MODE_MAILBOX_KHR,
};

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice,
                                              const VkPhysicalDeviceSurfaceInfo2KHR *pSurfaceInfo,
                                              VkSurfaceCapabilities2KHR *pSurfaceCapabilities)
{
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   struct radv_macos_surface *surf =
      (struct radv_macos_surface *)VkIcdSurfaceBase_from_handle(pSurfaceInfo->surface);
   fill_surface_caps(pdev, surf, &pSurfaceCapabilities->surfaceCapabilities);

   const VkSurfacePresentModeKHR *present_mode =
      vk_find_struct_const(pSurfaceInfo->pNext, SURFACE_PRESENT_MODE_KHR);

   vk_foreach_struct(sType, ext, pSurfaceCapabilities->pNext) {
      switch (sType) {
      case VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR: {
         VkSurfaceProtectedCapabilitiesKHR *prot = ext;
         prot->supportsProtected = VK_FALSE;
         break;
      }
      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR: {
         VkSurfacePresentScalingCapabilitiesKHR *scaling = ext;
         scaling->supportedPresentScaling = 0;
         scaling->supportedPresentGravityX = 0;
         scaling->supportedPresentGravityY = 0;
         scaling->minScaledImageExtent = pSurfaceCapabilities->surfaceCapabilities.minImageExtent;
         scaling->maxScaledImageExtent = pSurfaceCapabilities->surfaceCapabilities.maxImageExtent;
         break;
      }
      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR: {
         /* All supported macOS WSI present modes share the same IOSurface pool
          * and can switch dynamically in-place without recreating the swapchain.
          */
         VkSurfacePresentModeCompatibilityKHR *compat = ext;
         if (!compat->pPresentModes) {
            compat->presentModeCount = ARRAY_SIZE(kMacOSPresentModes);
         } else {
            uint32_t cap = compat->presentModeCount;
            uint32_t written = 0;
            if (present_mode && cap > 0) {
               compat->pPresentModes[written++] = present_mode->presentMode;
            }
            for (unsigned i = 0; i < ARRAY_SIZE(kMacOSPresentModes) && written < cap; i++) {
               if (present_mode && kMacOSPresentModes[i] == present_mode->presentMode)
                  continue;
               compat->pPresentModes[written++] = kMacOSPresentModes[i];
            }
            compat->presentModeCount = written;
         }
         break;
      }
      default:
         break;
      }
   }
   return VK_SUCCESS;
}

static const VkSurfaceFormatKHR kMacOSSurfaceFormats[] = {
   /* Default 8-bit SDR (zero-copy direct BGRA8 pass-through) */
   { VK_FORMAT_B8G8R8A8_UNORM,           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_B8G8R8A8_SRGB,            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_UNORM,           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_R8G8B8A8_SRGB,            VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   /* 10-bit SDR / Display P3 / HDR10 ('l10r' IOSurface pass-through) */
   { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT },
   { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT },
   { VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   { VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT },
   { VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT },
   /* FP16 Extended / HDR ('RGhA' IOSurface direct pass-through) */
   { VK_FORMAT_R16G16B16A16_SFLOAT,      VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT },
   { VK_FORMAT_R16G16B16A16_SFLOAT,      VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT },
   { VK_FORMAT_R16G16B16A16_SFLOAT,      VK_COLOR_SPACE_HDR10_ST2084_EXT },
   { VK_FORMAT_R16G16B16A16_SFLOAT,      VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
};

VKAPI_ATTR VkResult VKAPI_CALL
radv_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
                                        VkSurfaceKHR surface,
                                        uint32_t *pSurfaceFormatCount,
                                        VkSurfaceFormatKHR *pSurfaceFormats)
{
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   const struct radv_instance *instance = radv_physical_device_instance(pdev);
   bool ext_cs = instance->vk.enabled_extensions.EXT_swapchain_colorspace;
   (void)surface;
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormatKHR, out, pSurfaceFormats, pSurfaceFormatCount);
   for (unsigned i = 0; i < ARRAY_SIZE(kMacOSSurfaceFormats); i++) {
      if (!ext_cs && kMacOSSurfaceFormats[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
         continue;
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
   VK_FROM_HANDLE(radv_physical_device, pdev, physicalDevice);
   const struct radv_instance *instance = radv_physical_device_instance(pdev);
   bool ext_cs = instance->vk.enabled_extensions.EXT_swapchain_colorspace;
   (void)pSurfaceInfo;
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormat2KHR, out, pSurfaceFormats, pSurfaceFormatCount);
   for (unsigned i = 0; i < ARRAY_SIZE(kMacOSSurfaceFormats); i++) {
      if (!ext_cs && kMacOSSurfaceFormats[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
         continue;
      vk_outarray_append_typed(VkSurfaceFormat2KHR, &out, f) {
         f->surfaceFormat = kMacOSSurfaceFormats[i];
      }
   }
   return vk_outarray_status(&out);
}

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
destroy_iosurf_slot(struct radv_device *device, struct radv_macos_iosurf_slot *slot)
{
   VkDevice vk_dev = radv_device_to_handle(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   if (slot->blit_fence != VK_NULL_HANDLE)
      disp->DestroyFence(vk_dev, slot->blit_fence, NULL);
   if (slot->linear_img != VK_NULL_HANDLE)
      disp->DestroyImage(vk_dev, slot->linear_img, NULL);
   if (slot->linear_mem) {
      if (slot->linear_mem->bo) {
         device->ws->buffer_destroy(device->ws, slot->linear_mem->bo);
         slot->linear_mem->bo = NULL;
      }
      vk_device_memory_destroy(&device->vk, NULL, &slot->linear_mem->vk);
      slot->linear_mem = NULL;
   }
   if (slot->surf)
      CFRelease(slot->surf);
   memset(slot, 0, sizeof(*slot));
}

static void
destroy_swapchain_image(struct radv_device *device, struct radv_macos_swapchain_image *img)
{
   VkDevice vk_dev = radv_device_to_handle(device);
   const struct vk_device_dispatch_table *disp = &device->vk.dispatch_table;

   if (img->cmd_pool != VK_NULL_HANDLE)
      disp->DestroyCommandPool(vk_dev, img->cmd_pool, NULL);
   if (img->memory != VK_NULL_HANDLE)
      disp->FreeMemory(vk_dev, img->memory, NULL);
   if (img->image != VK_NULL_HANDLE)
      disp->DestroyImage(vk_dev, img->image, NULL);
   memset(img, 0, sizeof(*img));
}

static void
retire_old_swapchain(struct radv_macos_swapchain *old_sc)
{
   if (!old_sc)
      return;

   wsi_vsync_signal_stop(&old_sc->vsync);
   pthread_mutex_lock(&old_sc->lock);
   old_sc->retired = true;
   old_sc->present_thread_stop = true;
   pthread_cond_broadcast(&old_sc->present_q_cond);
   pthread_cond_broadcast(&old_sc->seq_cond);
   pthread_cond_broadcast(&old_sc->pool_cond);
   pthread_cond_broadcast(&old_sc->present_id_cond);
   pthread_mutex_unlock(&old_sc->lock);

   if (old_sc->present_box) {
      pthread_mutex_lock(&old_sc->present_box->mtx);
      old_sc->present_box->destroyed = true;
      if (old_sc->present_box->pending_surf) {
         CFRelease(old_sc->present_box->pending_surf);
         old_sc->present_box->pending_surf = NULL;
      }
      if (old_sc->present_box->displayed_surf) {
         CFRelease(old_sc->present_box->displayed_surf);
         old_sc->present_box->displayed_surf = NULL;
      }
      pthread_mutex_unlock(&old_sc->present_box->mtx);
   }
   if (old_sc->present_thread_started) {
      pthread_join(old_sc->present_thread, NULL);
      old_sc->present_thread_started = false;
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
   if (!surf || !surf->layer || !surf->state)
      return VK_ERROR_SURFACE_LOST_KHR;

   if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(radv_macos_swapchain, old_sc, pCreateInfo->oldSwapchain);
      retire_old_swapchain(old_sc);
   }

   struct radv_macos_swapchain *sc =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*sc), VK_OBJECT_TYPE_SWAPCHAIN_KHR);
   if (!sc)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   sc->device = device;
   sc->surface = surf;
   sc->surf_state = surf->state;
   atomic_fetch_add(&sc->surf_state->refcount, 1);
   sc->parent_layer = surf->layer;
   CFRetain((CFTypeRef)sc->parent_layer);
   pthread_mutex_init(&sc->lock, NULL);
   pthread_cond_init(&sc->seq_cond, NULL);
   pthread_cond_init(&sc->pool_cond, NULL);
   pthread_cond_init(&sc->present_q_cond, NULL);
   pthread_cond_init(&sc->present_id_cond, NULL);

   sc->format = pCreateInfo->imageFormat;
   sc->color_space = pCreateInfo->imageColorSpace;
   sc->present_mode = pCreateInfo->presentMode;
   sc->composite_alpha = pCreateInfo->compositeAlpha ? pCreateInfo->compositeAlpha
                                                     : VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
   wsi_choose_iosurface_format(sc->format, sc->color_space,
                               &sc->linear_format, &sc->use_direct_copy,
                               &sc->iosurf_pixfmt, &sc->iosurf_bpe, &sc->wants_edr);

   /* Acquire or reuse the surface's persistent plain CALayer sublayer without
    * attaching an empty opaque layer or clearing the previous swapchain's frame.
    * Attachment to parent_layer happens atomically on the first completed present.
    */
   @autoreleasepool {
      CALayer *parent = sc->parent_layer;
      pthread_mutex_lock(&sc->surf_state->mtx);
      sc->sc_gen = ++sc->surf_state->active_sc_gen;
      if (!sc->surf_state->content_layer) {
         CALayer *sub = [[CALayer alloc] init];
         sub.opaque = (sc->composite_alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? YES : NO;
         sub.contentsGravity = kCAGravityResize;
         sub.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
         sub.actions = @{
            @"contents" : [NSNull null],
            @"bounds" : [NSNull null],
            @"position" : [NSNull null],
            @"frame" : [NSNull null],
            @"sublayers" : [NSNull null],
         };
         CGFloat scale = parent.contentsScale;
         sub.contentsScale = (scale > 0.0) ? scale : 1.0;
         sub.frame = parent.bounds;
         sc->surf_state->content_layer = sub; /* +1 retain owned by surf_state */
      }
      sc->content_layer = sc->surf_state->content_layer;
      CFRetain((CFTypeRef)sc->content_layer);
      pthread_mutex_unlock(&sc->surf_state->mtx);
   }

   sc->present_box = present_box_create(
      sc->surf_state, sc->sc_gen,
      sc->composite_alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      sc->wants_edr);
   if (!sc->present_box) {
      CFRelease((CFTypeRef)sc->content_layer);
      CFRelease((CFTypeRef)sc->parent_layer);
      surface_state_unref(sc->surf_state);
      pthread_cond_destroy(&sc->present_id_cond);
      pthread_cond_destroy(&sc->present_q_cond);
      pthread_cond_destroy(&sc->pool_cond);
      pthread_cond_destroy(&sc->seq_cond);
      pthread_mutex_destroy(&sc->lock);
      vk_object_free(&device->vk, pAllocator, sc);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   bool wants_fifo = (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR);
   const VkSwapchainPresentModesCreateInfoKHR *modes_ci =
      vk_find_struct_const(pCreateInfo->pNext, SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR);
   if (modes_ci && modes_ci->pPresentModes) {
      for (uint32_t i = 0; i < modes_ci->presentModeCount; i++) {
         if (modes_ci->pPresentModes[i] == VK_PRESENT_MODE_FIFO_KHR) {
            wants_fifo = true;
            break;
         }
      }
   }
   wsi_vsync_init(&sc->vsync, wants_fifo);

   uint32_t init_layer_w = 0, init_layer_h = 0;
   CGFloat init_scale = 1.0;
   query_layer_pixel_size_and_scale(surf->layer, &init_layer_w, &init_layer_h, &init_scale);
   sc->created_layer_w = init_layer_w;
   sc->created_layer_h = init_layer_h;
   sc->created_scale = init_scale;
   sc->had_nonzero_layer_bounds = (init_layer_w > 0 && init_layer_h > 0);

   sc->extent = pCreateInfo->imageExtent;
   if (sc->extent.width == 0 || sc->extent.height == 0)
      query_layer_pixel_size(surf->layer, &sc->extent.width, &sc->extent.height);
   if (sc->extent.width == 0)
      sc->extent.width = 640;
   if (sc->extent.height == 0)
      sc->extent.height = 480;

   sc->image_count = CLAMP(pCreateInfo->minImageCount, 2u, RADV_MACOS_WSI_MAX_IMAGES);
   sc->next_acquire_idx = 0;

   sc->sc_id = atomic_fetch_add(&g_next_sc_id, 1u);
   const char *stats_env = getenv("ACCELVK_WSI_STATS");
   sc->stats_enabled = (stats_env && stats_env[0] == '1');
   const char *perf_env = getenv("ACCELVK_PERF_STATS");
   sc->perf_stats_enabled = (perf_env && perf_env[0] == '1');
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

   VkResult result = VK_SUCCESS;

   /* Query exact RADV linear image rowPitch and allocation size for zero-copy IOSurface backing */
   VkImageCreateInfo lin_ici = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = sc->linear_format,
      .extent = { sc->extent.width, sc->extent.height, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_LINEAR,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkImage probe_img = VK_NULL_HANDLE;
   result = disp->CreateImage(_device, &lin_ici, NULL, &probe_img);
   if (result != VK_SUCCESS)
      goto fail;

   VkMemoryRequirements lin_req;
   disp->GetImageMemoryRequirements(_device, probe_img, &lin_req);
   VkImageSubresource lin_subres = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .arrayLayer = 0 };
   VkSubresourceLayout lin_layout;
   memset(&lin_layout, 0, sizeof(lin_layout));
   disp->GetImageSubresourceLayout(_device, probe_img, &lin_subres, &lin_layout);
   disp->DestroyImage(_device, probe_img, NULL);

   sc->stride = lin_layout.rowPitch ? (uint32_t)lin_layout.rowPitch
                                    : align(sc->extent.width * sc->iosurf_bpe, 256u);
   sc->iosurf_alloc_size = align64(MAX2(lin_req.size, (uint64_t)sc->stride * sc->extent.height), 4096ULL);

   uint32_t host_idx = find_mem_type(pdev, lin_req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   if (host_idx == UINT32_MAX)
      host_idx = find_mem_type(pdev, lin_req.memoryTypeBits, 0);
   if (host_idx == UINT32_MAX) {
      result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      goto fail;
   }

   if (sc->stats_enabled) {
      fprintf(stderr,
              "radv-wsi-macos: created swapchain#%u %ux%u fmt=%d lin_fmt=%d cs=%d mode=%d pixfmt=0x%08x edr=%d stride=%u images=%u zerocopy=1 old=%p\n",
              sc->sc_id, sc->extent.width, sc->extent.height, (int)sc->format, (int)sc->linear_format,
              (int)sc->color_space, (int)sc->present_mode, sc->iosurf_pixfmt, sc->wants_edr ? 1 : 0,
              sc->stride, sc->image_count, (void *)(uintptr_t)pCreateInfo->oldSwapchain);
   }

   /* Decoupled 6-buffer zero-copy GPU-direct IOSurface pool */
   sc->iosurface_pool_count = RADV_MACOS_WSI_IOSURFACE_POOL;
   sc->next_pool_idx = 0;
   sc->last_presented_surf = NULL;
   for (uint32_t p = 0; p < sc->iosurface_pool_count; p++) {
      struct radv_macos_iosurf_slot *slot = &sc->iosurf_slots[p];
      slot->surf = create_wsi_iosurface(sc->extent.width, sc->extent.height,
                                        sc->stride, sc->iosurf_alloc_size,
                                        sc->iosurf_pixfmt, sc->iosurf_bpe, sc->color_space);
      if (!slot->surf) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }

      uint32_t sid = IOSurfaceGetID(slot->surf);
      uint64_t surf_sz = MAX2(sc->iosurf_alloc_size, (uint64_t)IOSurfaceGetAllocSize(slot->surf));
      struct radeon_winsys_bo *bo = NULL;
      result = radv_ioaccel_winsys_import_iosurface(device->ws, sid, surf_sz, &bo);
      if (result != VK_SUCCESS || !bo) {
         if (result == VK_SUCCESS)
            result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         goto fail;
      }

      result = disp->CreateImage(_device, &lin_ici, NULL, &slot->linear_img);
      if (result != VK_SUCCESS) {
         device->ws->buffer_destroy(device->ws, bo);
         goto fail;
      }

      VkMemoryAllocateInfo mai = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = bo->size,
         .memoryTypeIndex = host_idx,
      };
      struct radv_device_memory *mem = vk_device_memory_create(&device->vk, &mai, NULL, sizeof(*mem));
      if (!mem) {
         device->ws->buffer_destroy(device->ws, bo);
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }
      mem->bo = bo;
      mem->alloc_size = bo->size;
      mem->heap_index = pdev->memory_properties.memoryTypes[host_idx].heapIndex;
      slot->linear_mem = mem;

      result = disp->BindImageMemory(_device, slot->linear_img, radv_device_memory_to_handle(mem), 0);
      if (result != VK_SUCCESS)
         goto fail;

      VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
      result = disp->CreateFence(_device, &fci, NULL, &slot->blit_fence);
      if (result != VK_SUCCESS)
         goto fail;
      slot->in_flight = false;
   }

   const VkImageFormatListCreateInfo *fmt_list =
      vk_find_struct_const(pCreateInfo->pNext, IMAGE_FORMAT_LIST_CREATE_INFO);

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

      /* 2. Pre-recorded GPU-direct blit/copy command buffers for each IOSurface pool slot */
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
         .commandBufferCount = sc->iosurface_pool_count,
      };
      result = disp->AllocateCommandBuffers(_device, &cbai, img->blit_cmds);
      if (result != VK_SUCCESS)
         goto fail;

      for (uint32_t p = 0; p < sc->iosurface_pool_count; p++) {
         VkCommandBuffer cb = img->blit_cmds[p];
         VkImage dst_img = sc->iosurf_slots[p].linear_img;
         VkCommandBufferBeginInfo cbbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
         };
         result = disp->BeginCommandBuffer(cb, &cbbi);
         if (result != VK_SUCCESS)
            goto fail;

         VkImageMemoryBarrier pre_bars[2] = {
            {
               .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               /* Color swapchain images can be produced by color attachments, shader stores,
                * or transfer ops; avoid ALL_COMMANDS_BIT / MEMORY_WRITE_BIT which also drag in
                * unnecessary VS/DB/XFB flushes on every present.
                */
               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_SHADER_WRITE_BIT |
                                VK_ACCESS_TRANSFER_WRITE_BIT,
               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = img->image,
               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            },
            {
               .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .srcAccessMask = 0,
               .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = dst_img,
               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            },
         };
         disp->CmdPipelineBarrier(cb,
                                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre_bars);

         if (sc->composite_alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
            /* Enforce VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR in a single GPU pass by forcing
             * source alpha to 1.0 via hardware texture descriptor swizzle (DST_SEL_W = 1).
             * macOS WindowServer ignores CALayer.opaque for IOSurface formats with alpha
             * ('BGRA', 'l10r', 'RGhA') and runs premultiplied unpremultiply/repremultiply
             * during kIOSurfaceColorSpace conversion, turning alpha=0 pixels pure black.
             */
            VkImageBlit2 blit_region = {
               .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
               .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .srcOffsets = {
                  { 0, 0, 0 },
                  { (int32_t)sc->extent.width, (int32_t)sc->extent.height, 1 },
               },
               .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .dstOffsets = {
                  { 0, 0, 0 },
                  { (int32_t)sc->extent.width, (int32_t)sc->extent.height, 1 },
               },
            };
            radv_meta_blit_image_opaque(radv_cmd_buffer_from_handle(cb),
                                        radv_image_from_handle(img->image),
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        radv_image_from_handle(dst_img),
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &blit_region);
         } else if (sc->use_direct_copy) {
            VkImageCopy copy_region = {
               .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .srcOffset = { 0, 0, 0 },
               .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .dstOffset = { 0, 0, 0 },
               .extent = { sc->extent.width, sc->extent.height, 1 },
            };
            disp->CmdCopyImage(cb, img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy_region);
         } else {
            VkImageBlit blit_region = {
               .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .srcOffsets = {
                  { 0, 0, 0 },
                  { (int32_t)sc->extent.width, (int32_t)sc->extent.height, 1 },
               },
               .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
               .dstOffsets = {
                  { 0, 0, 0 },
                  { (int32_t)sc->extent.width, (int32_t)sc->extent.height, 1 },
               },
            };
            disp->CmdBlitImage(cb, img->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit_region,
                               VK_FILTER_NEAREST);
         }

         /* Only retain VK_ACCESS_HOST_READ_BIT / VK_PIPELINE_STAGE_HOST_BIT when the optional
          * CPU PNG frame dumper (ACCELVK_WSI_DUMP_DIR) is active. Normal presentation hands the
          * IOSurface to WindowServer for GPU composition after slot->blit_fence completes;
          * srcStageMask=TRANSFER_BIT + srcAccessMask=TRANSFER_WRITE_BIT already completes and
          * flushes the blit writes without emitting redundant ALL_COMMANDS / HOST barriers.
          */
         const bool need_host_read = (sc->dump_dir != NULL);
         VkImageMemoryBarrier post_bars[2] = {
            {
               .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
               .dstAccessMask = 0,
               .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = img->image,
               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            },
            {
               .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
               .dstAccessMask = need_host_read ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_HOST_READ_BIT) : 0,
               .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               .newLayout = VK_IMAGE_LAYOUT_GENERAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = dst_img,
               .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            },
         };
         disp->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  need_host_read
                                     ? (VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT)
                                     : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                  0, 0, NULL, 0, NULL, 2, post_bars);

         result = disp->EndCommandBuffer(cb);
         if (result != VK_SUCCESS)
            goto fail;
      }
   }

   pthread_attr_t pt_attr;
   pthread_attr_init(&pt_attr);
   pthread_attr_setstacksize(&pt_attr, 8 * 1024 * 1024);
   pthread_attr_set_qos_class_np(&pt_attr, QOS_CLASS_USER_INTERACTIVE, 0);
   int pt_rc = pthread_create(&sc->present_thread, &pt_attr, present_thread_main, sc);
   pthread_attr_destroy(&pt_attr);
   if (pt_rc != 0) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail;
   }
   sc->present_thread_started = true;

   if (radv_ioaccel_frame_prof_enabled()) {
      radv_ioaccel_prof_record_swapchain(sc->sc_id, sc->extent.width, sc->extent.height,
                                         sc->format, sc->present_mode, sc->image_count);
   }

   *pSwapchain = radv_macos_swapchain_to_handle(sc);
   return VK_SUCCESS;

fail:
   wsi_vsync_destroy(&sc->vsync);
   for (uint32_t i = 0; i < sc->image_count; i++)
      destroy_swapchain_image(device, &sc->images[i]);
   for (uint32_t p = 0; p < RADV_MACOS_WSI_IOSURFACE_POOL; p++)
      destroy_iosurf_slot(device, &sc->iosurf_slots[p]);
   if (sc->present_box) {
      pthread_mutex_lock(&sc->present_box->mtx);
      sc->present_box->destroyed = true;
      if (sc->present_box->pending_surf) {
         CFRelease(sc->present_box->pending_surf);
         sc->present_box->pending_surf = NULL;
      }
      if (sc->present_box->displayed_surf) {
         CFRelease(sc->present_box->displayed_surf);
         sc->present_box->displayed_surf = NULL;
      }
      pthread_mutex_unlock(&sc->present_box->mtx);
      present_box_unref(sc->present_box);
   }
   if (sc->content_layer)
      CFRelease((CFTypeRef)sc->content_layer);
   if (sc->parent_layer)
      CFRelease((CFTypeRef)sc->parent_layer);
   surface_state_unref(sc->surf_state);
   pthread_cond_destroy(&sc->present_id_cond);
   pthread_cond_destroy(&sc->present_q_cond);
   pthread_cond_destroy(&sc->pool_cond);
   pthread_cond_destroy(&sc->seq_cond);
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

   /* Stop and join async present thread so all pending blit fences drain cleanly */
   wsi_vsync_signal_stop(&sc->vsync);
   pthread_mutex_lock(&sc->lock);
   sc->present_thread_stop = true;
   pthread_cond_broadcast(&sc->present_q_cond);
   pthread_cond_broadcast(&sc->seq_cond);
   pthread_cond_broadcast(&sc->pool_cond);
   pthread_cond_broadcast(&sc->present_id_cond);
   pthread_mutex_unlock(&sc->lock);

   if (sc->present_thread_started) {
      pthread_join(sc->present_thread, NULL);
      sc->present_thread_started = false;
   }
   if (radv_ioaccel_frame_prof_enabled())
      radv_ioaccel_prof_flush("swapchain_destroy");
   wsi_vsync_destroy(&sc->vsync);

   if (device->ws)
      device->ws->bo_wait_for_idle(device->ws, NULL);

   if (sc->present_box) {
      pthread_mutex_lock(&sc->present_box->mtx);
      sc->present_box->destroyed = true;
      if (sc->present_box->pending_surf) {
         CFRelease(sc->present_box->pending_surf);
         sc->present_box->pending_surf = NULL;
      }
      if (sc->present_box->displayed_surf) {
         CFRelease(sc->present_box->displayed_surf);
         sc->present_box->displayed_surf = NULL;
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

   for (uint32_t i = 0; i < sc->image_count; i++)
      destroy_swapchain_image(device, &sc->images[i]);
   for (uint32_t p = 0; p < RADV_MACOS_WSI_IOSURFACE_POOL; p++)
      destroy_iosurf_slot(device, &sc->iosurf_slots[p]);
   if (sc->content_layer)
      CFRelease((CFTypeRef)sc->content_layer);
   if (sc->parent_layer)
      CFRelease((CFTypeRef)sc->parent_layer);
   surface_state_unref(sc->surf_state);
   pthread_cond_destroy(&sc->present_id_cond);
   pthread_cond_destroy(&sc->present_q_cond);
   pthread_cond_destroy(&sc->pool_cond);
   pthread_cond_destroy(&sc->seq_cond);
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

   VkResult geom_res = wsi_check_swapchain_geometry(sc);
   if (geom_res != VK_SUCCESS && geom_res != VK_SUBOPTIMAL_KHR)
      return geom_res;

   bool fprof = radv_ioaccel_frame_prof_enabled();
   uint64_t fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
   uint64_t t_acq0 = sc->perf_stats_enabled ? wsi_monotonic_ns() : 0;
   pthread_mutex_lock(&sc->lock);
   if (sc->retired || sc->present_thread_stop) {
      pthread_mutex_unlock(&sc->lock);
      return VK_ERROR_OUT_OF_DATE_KHR;
   }
   if (sc->present_lost) {
      pthread_mutex_unlock(&sc->lock);
      return VK_ERROR_DEVICE_LOST;
   }
   uint32_t idx = sc->next_acquire_idx;

   /* Wait only for the target swapchain image's previous GPU blit to complete (safe slot reuse) */
   struct radv_macos_swapchain_image *img = &sc->images[idx];
   if (img->completed_seq < img->submitted_seq) {
      uint64_t timeout = pAcquireInfo->timeout;
      if (timeout == 0) {
         pthread_mutex_unlock(&sc->lock);
         return VK_NOT_READY;
      }
      bool infinite = (timeout == UINT64_MAX);
      uint64_t start_ns = infinite ? 0 : wsi_monotonic_ns();
      uint64_t deadline_ns = (!infinite && timeout <= UINT64_MAX - start_ns)
                                ? (start_ns + timeout)
                                : UINT64_MAX;

      while (img->completed_seq < img->submitted_seq &&
             !sc->retired && !sc->present_thread_stop && !sc->present_lost) {
         uint64_t rem_ns;
         if (infinite) {
            rem_ns = RADV_MACOS_WSI_FENCE_TIMEOUT_NS;
         } else {
            uint64_t now_ns = wsi_monotonic_ns();
            if (now_ns >= deadline_ns)
               break;
            rem_ns = MIN2(deadline_ns - now_ns, RADV_MACOS_WSI_FENCE_TIMEOUT_NS);
         }
         struct timespec rel_ts = {
            .tv_sec = (time_t)(rem_ns / 1000000000ULL),
            .tv_nsec = (long)(rem_ns % 1000000000ULL),
         };
         pthread_cond_timedwait_relative_np(&sc->seq_cond, &sc->lock, &rel_ts);
         if (!infinite && wsi_monotonic_ns() >= deadline_ns)
            break;
      }

      if (sc->retired || sc->present_thread_stop) {
         pthread_mutex_unlock(&sc->lock);
         return VK_ERROR_OUT_OF_DATE_KHR;
      }
      if (sc->present_lost) {
         pthread_mutex_unlock(&sc->lock);
         return VK_ERROR_DEVICE_LOST;
      }
      if (img->completed_seq < img->submitted_seq) {
         pthread_mutex_unlock(&sc->lock);
         if (fprof)
            radv_ioaccel_prof_record_wsi_acq(radv_ioaccel_prof_now_ns() - fprof_t0);
         return VK_TIMEOUT;
      }
   }
   sc->next_acquire_idx = (idx + 1u) % sc->image_count;
   if (sc->perf_stats_enabled && sc->extent.width >= 800u) {
      sc->perf_acquire_wait_ms += (double)(wsi_monotonic_ns() - t_acq0) / 1e6;
      sc->perf_acquires++;
   }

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
   if (fprof)
      radv_ioaccel_prof_record_wsi_acq(radv_ioaccel_prof_now_ns() - fprof_t0);
   return geom_res;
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

   const VkPresentIdKHR *present_ids =
      vk_find_struct_const(pPresentInfo->pNext, PRESENT_ID_KHR);
   const VkSwapchainPresentModeInfoKHR *present_mode_info =
      vk_find_struct_const(pPresentInfo->pNext, SWAPCHAIN_PRESENT_MODE_INFO_KHR);
   const VkSwapchainPresentFenceInfoKHR *present_fence_info =
      vk_find_struct_const(pPresentInfo->pNext, SWAPCHAIN_PRESENT_FENCE_INFO_KHR);

   VkResult overall = VK_SUCCESS;
   bool waited_sems = false;

   for (uint32_t s = 0; s < pPresentInfo->swapchainCount; s++) {
      VK_FROM_HANDLE(radv_macos_swapchain, sc, pPresentInfo->pSwapchains[s]);
      uint32_t img_idx = pPresentInfo->pImageIndices[s];
      uint64_t present_id = 0;
      if (present_ids && present_ids->pPresentIds && s < present_ids->swapchainCount)
         present_id = present_ids->pPresentIds[s];
      VkFence present_fence = VK_NULL_HANDLE;
      if (present_fence_info && present_fence_info->pFences && s < present_fence_info->swapchainCount)
         present_fence = present_fence_info->pFences[s];
      bool has_new_mode = (present_mode_info && present_mode_info->pPresentModes &&
                           s < present_mode_info->swapchainCount);
      VkPresentModeKHR req_mode = has_new_mode ? present_mode_info->pPresentModes[s]
                                               : (sc ? sc->present_mode : VK_PRESENT_MODE_FIFO_KHR);
      VkResult geom_res = sc ? wsi_check_swapchain_geometry(sc) : VK_ERROR_OUT_OF_DATE_KHR;
      if (!sc || img_idx >= sc->image_count ||
          (geom_res != VK_SUCCESS && geom_res != VK_SUBOPTIMAL_KHR)) {
         VkResult err = (!sc || img_idx >= sc->image_count) ? VK_ERROR_OUT_OF_DATE_KHR : geom_res;
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = err;
         if (overall == VK_SUCCESS || overall == VK_SUBOPTIMAL_KHR)
            overall = err;
         continue;
      }

      bool fprof = radv_ioaccel_frame_prof_enabled();
      uint64_t fprof_p0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      uint64_t t_sub0 = sc->perf_stats_enabled ? wsi_monotonic_ns() : 0;

      /* 1. Pick a free zero-copy IOSurface pool slot (!in_flight && !IOSurfaceIsInUse
       *    && != pending && != displayed && != last_presented_surf) so GPU writes never
       *    race WindowServer or an in-flight main-queue CATransaction.
       */
      int chosen_pool = -1;
      for (int attempt = 0; attempt < 32 && chosen_pool < 0; attempt++) {
         IOSurfaceRef pending = NULL;
         IOSurfaceRef displayed = NULL;
         if (sc->present_box) {
            pthread_mutex_lock(&sc->present_box->mtx);
            pending = sc->present_box->pending_surf;
            displayed = sc->present_box->displayed_surf;
            pthread_mutex_unlock(&sc->present_box->mtx);
         }
         pthread_mutex_lock(&sc->lock);
         for (uint32_t k = 0; k < sc->iosurface_pool_count; k++) {
            uint32_t pool_idx = (sc->next_pool_idx + k) % sc->iosurface_pool_count;
            struct radv_macos_iosurf_slot *cand = &sc->iosurf_slots[pool_idx];
            if (!cand->in_flight && cand->surf &&
                cand->surf != pending && cand->surf != displayed &&
                cand->surf != sc->last_presented_surf &&
                !IOSurfaceIsInUse(cand->surf)) {
               cand->in_flight = true;
               sc->next_pool_idx = (pool_idx + 1u) % sc->iosurface_pool_count;
               chosen_pool = (int)pool_idx;
               break;
            }
         }
         pthread_mutex_unlock(&sc->lock);
         if (chosen_pool < 0)
            usleep(500);
      }

      /* Fallback: wait for a non-in-flight pool slot that is not queued or currently
       * displayed by WindowServer so we never tear/flash the visible IOSurface.
       */
      if (chosen_pool < 0) {
         uint64_t deadline_ns = wsi_monotonic_ns() + RADV_MACOS_WSI_FENCE_TIMEOUT_NS;
         while (chosen_pool < 0) {
            IOSurfaceRef pending = NULL;
            IOSurfaceRef displayed = NULL;
            if (sc->present_box) {
               pthread_mutex_lock(&sc->present_box->mtx);
               pending = sc->present_box->pending_surf;
               displayed = sc->present_box->displayed_surf;
               pthread_mutex_unlock(&sc->present_box->mtx);
            }
            pthread_mutex_lock(&sc->lock);
            if (sc->present_thread_stop) {
               pthread_mutex_unlock(&sc->lock);
               break;
            }
            for (uint32_t k = 0; k < sc->iosurface_pool_count; k++) {
               uint32_t pool_idx = (sc->next_pool_idx + k) % sc->iosurface_pool_count;
               struct radv_macos_iosurf_slot *cand = &sc->iosurf_slots[pool_idx];
               if (!cand->in_flight && cand->surf &&
                   cand->surf != pending && cand->surf != displayed &&
                   cand->surf != sc->last_presented_surf) {
                  cand->in_flight = true;
                  sc->next_pool_idx = (pool_idx + 1u) % sc->iosurface_pool_count;
                  chosen_pool = (int)pool_idx;
                  break;
               }
            }
            if (chosen_pool < 0) {
               uint64_t now_ns = wsi_monotonic_ns();
               if (now_ns >= deadline_ns) {
                  pthread_mutex_unlock(&sc->lock);
                  break;
               }
               uint64_t rem_ns = deadline_ns - now_ns;
               struct timespec rel_ts = {
                  .tv_sec = (time_t)(rem_ns / 1000000000ULL),
                  .tv_nsec = (long)(rem_ns % 1000000000ULL),
               };
               if (pthread_cond_timedwait_relative_np(&sc->pool_cond, &sc->lock, &rel_ts) == ETIMEDOUT &&
                   wsi_monotonic_ns() >= deadline_ns) {
                  pthread_mutex_unlock(&sc->lock);
                  break;
               }
            }
            pthread_mutex_unlock(&sc->lock);
         }
      }

      if (chosen_pool < 0) {
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = VK_ERROR_DEVICE_LOST;
         overall = VK_ERROR_DEVICE_LOST;
         continue;
      }

      struct radv_macos_swapchain_image *img = &sc->images[img_idx];
      struct radv_macos_iosurf_slot *slot = &sc->iosurf_slots[chosen_pool];

      /* 2. Submit pre-recorded GPU-direct blit/copy to IOSurface asynchronously (NO WaitForFences!) */
      disp->ResetFences(vk_dev, 1, &slot->blit_fence);
      bool attach_waits = (!waited_sems && pPresentInfo->waitSemaphoreCount > 0);
      VkSubmitInfo si = {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = attach_waits ? pPresentInfo->waitSemaphoreCount : 0,
         .pWaitSemaphores = attach_waits ? pPresentInfo->pWaitSemaphores : NULL,
         .pWaitDstStageMask = attach_waits ? wait_stages : NULL,
         .commandBufferCount = 1,
         .pCommandBuffers = &img->blit_cmds[chosen_pool],
      };
      VkResult res = disp->QueueSubmit(_queue, 1, &si, slot->blit_fence);
      if (attach_waits && res == VK_SUCCESS)
         waited_sems = true;
      if (res != VK_SUCCESS) {
         fprintf(stderr, "radv-wsi-macos: present blit QueueSubmit failed: VkResult=%d\n", (int)res);
         pthread_mutex_lock(&sc->lock);
         slot->in_flight = false;
         pthread_cond_broadcast(&sc->pool_cond);
         pthread_mutex_unlock(&sc->lock);
         if (pPresentInfo->pResults)
            pPresentInfo->pResults[s] = res;
         overall = res;
         continue;
      }

      /* 3. Hand off to ordered async present thread and return immediately to the app */
      uint64_t t_sub1 = sc->perf_stats_enabled ? wsi_monotonic_ns() : 0;
      pthread_mutex_lock(&sc->lock);
      while (sc->present_q_count >= RADV_MACOS_WSI_PRESENT_Q_CAP && !sc->present_thread_stop)
         pthread_cond_wait(&sc->pool_cond, &sc->lock);
      if (has_new_mode) {
         if (sc->stats_enabled && sc->present_mode != req_mode) {
            fprintf(stderr, "radv-wsi-macos: swapchain#%u dynamic present mode %d -> %d\n",
                    sc->sc_id, (int)sc->present_mode, (int)req_mode);
         }
         sc->present_mode = req_mode;
      }
      uint64_t seq = ++img->submitted_seq;
      struct radv_macos_present_item *it = &sc->present_q[sc->present_q_tail];
      it->img_idx = img_idx;
      it->pool_idx = (uint32_t)chosen_pool;
      it->seq = seq;
      it->present_id = present_id;
      it->submit_ns = t_sub1;
      it->present_mode = sc->present_mode;
      it->present_fence = present_fence;
      sc->present_q_tail = (sc->present_q_tail + 1u) % RADV_MACOS_WSI_PRESENT_Q_CAP;
      sc->present_q_count++;
      if (sc->perf_stats_enabled && sc->extent.width >= 800u)
         sc->perf_present_submit_ms += (double)(t_sub1 - t_sub0) / 1e6;
      pthread_cond_signal(&sc->present_q_cond);
      pthread_mutex_unlock(&sc->lock);
      if (fprof) {
         uint64_t fprof_p1 = radv_ioaccel_prof_now_ns();
         radv_ioaccel_prof_on_present(device->ws ? radv_ioaccel_winsys(device->ws) : NULL,
                                      sc->sc_id, sc->extent.width, sc->extent.height,
                                      sc->format, sc->present_mode, sc->image_count,
                                      fprof_p1 - fprof_p0, fprof_p1);
      }

      if (pPresentInfo->pResults)
         pPresentInfo->pResults[s] = geom_res;
      if (geom_res == VK_SUBOPTIMAL_KHR && overall == VK_SUCCESS)
         overall = VK_SUBOPTIMAL_KHR;
   }

   /* If every swapchain in pPresentInfo was skipped/errored, still consume waitSemaphores per spec */
   if (!waited_sems && pPresentInfo->waitSemaphoreCount > 0) {
      VkSubmitInfo wsi_wait = {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = pPresentInfo->waitSemaphoreCount,
         .pWaitSemaphores = pPresentInfo->pWaitSemaphores,
         .pWaitDstStageMask = wait_stages,
      };
      disp->QueueSubmit(_queue, 1, &wsi_wait, VK_NULL_HANDLE);
   }

   if (wait_stages != stack_stages)
      free(wait_stages);
   return overall;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_WaitForPresentKHR(VkDevice _device, VkSwapchainKHR _swapchain,
                       uint64_t presentId, uint64_t timeout)
{
   (void)_device;
   VK_FROM_HANDLE(radv_macos_swapchain, sc, _swapchain);
   if (!sc)
      return VK_ERROR_OUT_OF_DATE_KHR;

   if (presentId == 0)
      return VK_SUCCESS;

   pthread_mutex_lock(&sc->lock);
   if (sc->completed_present_id >= presentId) {
      pthread_mutex_unlock(&sc->lock);
      return VK_SUCCESS;
   }
   if (sc->present_thread_stop) {
      pthread_mutex_unlock(&sc->lock);
      return VK_ERROR_OUT_OF_DATE_KHR;
   }
   if (sc->present_lost) {
      pthread_mutex_unlock(&sc->lock);
      return VK_ERROR_DEVICE_LOST;
   }
   if (timeout == 0) {
      pthread_mutex_unlock(&sc->lock);
      return VK_TIMEOUT;
   }

   bool infinite = (timeout == UINT64_MAX);
   uint64_t start_ns = infinite ? 0 : wsi_monotonic_ns();
   uint64_t deadline_ns = (!infinite && timeout <= UINT64_MAX - start_ns)
                             ? (start_ns + timeout)
                             : UINT64_MAX;

   while (sc->completed_present_id < presentId &&
          !sc->present_thread_stop && !sc->present_lost) {
      uint64_t rem_ns;
      if (infinite) {
         rem_ns = RADV_MACOS_WSI_FENCE_TIMEOUT_NS;
      } else {
         uint64_t now_ns = wsi_monotonic_ns();
         if (now_ns >= deadline_ns)
            break;
         rem_ns = MIN2(deadline_ns - now_ns, RADV_MACOS_WSI_FENCE_TIMEOUT_NS);
      }

      struct timespec rel_ts = {
         .tv_sec = (time_t)(rem_ns / 1000000000ULL),
         .tv_nsec = (long)(rem_ns % 1000000000ULL),
      };

      pthread_cond_timedwait_relative_np(&sc->present_id_cond, &sc->lock, &rel_ts);
   }

   VkResult res;
   if (sc->completed_present_id >= presentId)
      res = VK_SUCCESS;
   else if (sc->present_thread_stop)
      res = VK_ERROR_OUT_OF_DATE_KHR;
   else if (sc->present_lost)
      res = VK_ERROR_DEVICE_LOST;
   else
      res = VK_TIMEOUT;

   pthread_mutex_unlock(&sc->lock);
   return res;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_ReleaseSwapchainImagesKHR(VkDevice _device,
                               const VkReleaseSwapchainImagesInfoKHR *pReleaseInfo)
{
   (void)_device;
   if (!pReleaseInfo || pReleaseInfo->swapchain == VK_NULL_HANDLE)
      return VK_ERROR_OUT_OF_DATE_KHR;
   VK_FROM_HANDLE(radv_macos_swapchain, sc, pReleaseInfo->swapchain);
   if (!sc || sc->retired || sc->present_thread_stop)
      return VK_ERROR_OUT_OF_DATE_KHR;
   for (uint32_t i = 0; i < pReleaseInfo->imageIndexCount; i++) {
      if (pReleaseInfo->pImageIndices[i] >= sc->image_count)
         return VK_ERROR_OUT_OF_DATE_KHR;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
radv_ReleaseSwapchainImagesEXT(VkDevice _device,
                               const VkReleaseSwapchainImagesInfoKHR *pReleaseInfo)
{
   return radv_ReleaseSwapchainImagesKHR(_device, pReleaseInfo);
}

/*
 * AccelVK Clean-Room IOAccelerator Winsys Core (macOS x86_64)
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "radv_ioaccel_winsys.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "ac_linux_drm.h"
#include "addrlib/src/amdgpu_asic_addr.h"
#include "util/u_math.h"
#include "util/u_memory.h"

_Static_assert(sizeof(radv_ioaccel_new_rsrc_args_t) == RADV_IOACCEL_NEW_RESOURCE_ARGS_SIZE,
               "radv_ioaccel_new_rsrc_args_t size mismatch");
_Static_assert(sizeof(radv_ioaccel_submit_args_t) == 32, "submit args size mismatch");
_Static_assert(sizeof(radv_ioaccel_seglist_hdr_t) == 0x10, "seglist hdr size mismatch");
_Static_assert(sizeof(radv_ioaccel_kcmd_range_t) == 8, "kcmd range size mismatch");
_Static_assert(sizeof(radv_ioaccel_seg_rsrc_hdr_t) == 0x18, "seg rsrc hdr size mismatch");
_Static_assert(sizeof(radv_ioaccel_rsrc_group_t) == 0x58, "rsrc group size mismatch");
_Static_assert(sizeof(radv_ioaccel_kcmd_event_t) == 0x18, "kcmd event size mismatch");
_Static_assert(sizeof(radv_ioaccel_mtlevent_t) == 0x18, "mtlevent size mismatch");

/* =========================================================================
 * Zero-Overhead Slow-Frame Profiler (env: ACCELVK_FRAME_PROF=<log_path>)
 * Default disabled: hot paths execute a single static bool check (no locks,
 * no clock_gettime, no I/O).
 * ========================================================================= */

#define ACCELVK_PROF_BO_SMALL_LIMIT   (4ULL * 1024ULL * 1024ULL)
#define ACCELVK_PROF_SLOW_FRAME_NS    33000000ULL
#define ACCELVK_PROF_FLUSH_INTERVAL   300ULL
#define ACCELVK_PROF_MAX_FRAMES       262144u
#define ACCELVK_PROF_MAX_SWAPCHAINS   32u

bool g_accelvk_frame_prof_enabled = false;
static _Thread_local bool g_prof_tls_in_wsi_blit_wait = false;

struct accelvk_prof_sc_info {
   uint32_t sc_id;
   uint32_t width;
   uint32_t height;
   VkFormat format;
   VkPresentModeKHR present_mode;
   uint32_t image_count;
};

struct accelvk_prof_frame {
   uint64_t frame_idx;
   double frame_ms;
   uint32_t submit_cnt;
   double submit_ms;
   double submit_max_ms;
   uint32_t bp_wait_cnt;
   double bp_wait_ms;
   double bp_wait_max_ms;
   uint32_t sync_wait_cnt;
   double sync_wait_ms;
   double sync_wait_max_ms;
   uint32_t bo_kern_le4m_cnt;
   double bo_kern_le4m_ms;
   uint32_t bo_kern_gt4m_cnt;
   double bo_kern_gt4m_mb;
   double bo_kern_gt4m_ms;
   double bo_kern_gt4m_max_ms;
   uint32_t bo_destroy_kern_cnt;
   double bo_destroy_kern_ms;
   double wsi_acq_ms;
   double wsi_pres_ms;
   double wsi_blit_wait_ms;
   double wsi_vsync_ms;
   uint32_t pso_cnt;
   double pso_ms;
   float vram_mib;
   float vram_vis_mib;
   float gart_mib;
   uint32_t bo_count;
   uint32_t sc_width;
   uint32_t sc_height;
   VkFormat sc_format;
   VkPresentModeKHR sc_present_mode;
   uint32_t sc_image_count;
   bool is_slow;
};

struct accelvk_prof_snapshot {
   struct accelvk_prof_frame *frames;
   size_t frame_count;
   uint64_t total_frames;
   uint64_t slow_frames;
   uint64_t total_frame_ns;
   bool frames_truncated;
   struct accelvk_prof_sc_info active_sc;
   struct accelvk_prof_sc_info swapchains[ACCELVK_PROF_MAX_SWAPCHAINS];
   uint32_t swapchain_count;
   uint64_t pre_submits;
   uint64_t pre_bp_wait_ns;
   uint64_t pre_pso_cnt;
   uint64_t pre_pso_ns;
   uint64_t pre_bo_le4m_cnt;
   uint64_t pre_bo_gt4m_cnt;
   uint64_t pre_bo_gt4m_bytes;
};

struct accelvk_prof_state {
   char log_path[1024];

   /* Lock-free per-frame live accumulators (swapped to 0 on vkQueuePresentKHR) */
   atomic_uint_fast32_t cur_submit_cnt;
   atomic_uint_fast64_t cur_submit_ns;
   atomic_uint_fast64_t cur_submit_max_ns;
   atomic_uint_fast32_t cur_bp_wait_cnt;
   atomic_uint_fast64_t cur_bp_wait_ns;
   atomic_uint_fast64_t cur_bp_wait_max_ns;

   atomic_uint_fast32_t cur_sync_wait_cnt;
   atomic_uint_fast64_t cur_sync_wait_ns;
   atomic_uint_fast64_t cur_sync_wait_max_ns;

   atomic_uint_fast32_t cur_bo_le4m_cnt;
   atomic_uint_fast64_t cur_bo_le4m_ns;
   atomic_uint_fast32_t cur_bo_gt4m_cnt;
   atomic_uint_fast64_t cur_bo_gt4m_bytes;
   atomic_uint_fast64_t cur_bo_gt4m_ns;
   atomic_uint_fast64_t cur_bo_gt4m_max_ns;

   atomic_uint_fast32_t cur_bo_destroy_cnt;
   atomic_uint_fast64_t cur_bo_destroy_ns;

   atomic_uint_fast64_t cur_wsi_acq_ns;
   atomic_uint_fast64_t cur_wsi_blit_wait_ns;
   atomic_uint_fast64_t cur_wsi_vsync_ns;

   atomic_uint_fast32_t cur_pso_cnt;
   atomic_uint_fast64_t cur_pso_ns;

   /* Frame history state (touched only on present / swapchain create / flush) */
   pthread_mutex_t mtx;
   uint32_t last_sc_id;
   uint64_t last_present_ns;
   uint64_t total_frames;
   uint64_t slow_frames;
   uint64_t total_frame_ns;
   struct accelvk_prof_frame *frames;
   size_t frame_count;
   size_t frame_cap;
   bool frames_truncated;

   struct accelvk_prof_sc_info active_sc;
   struct accelvk_prof_sc_info swapchains[ACCELVK_PROF_MAX_SWAPCHAINS];
   uint32_t swapchain_count;

   uint64_t pre_submits;
   uint64_t pre_bp_wait_ns;
   uint64_t pre_pso_cnt;
   uint64_t pre_pso_ns;
   uint64_t pre_bo_le4m_cnt;
   uint64_t pre_bo_gt4m_cnt;
   uint64_t pre_bo_gt4m_bytes;

   dispatch_queue_t flush_dq;
   bool async_flush_queued;
   uint64_t last_sync_flushed_frames;

   /* Independent file-I/O lock (never acquired while holding mtx) */
   pthread_mutex_t flush_io_mtx;
   uint64_t last_written_frames;
   bool exiting;
};

static struct accelvk_prof_state g_prof = {
   .mtx = PTHREAD_MUTEX_INITIALIZER,
   .flush_io_mtx = PTHREAD_MUTEX_INITIALIZER,
};

static inline void
prof_atomic_max_u64(atomic_uint_fast64_t *dst, uint64_t val)
{
   uint64_t cur = atomic_load_explicit(dst, memory_order_relaxed);
   while (val > cur &&
          !atomic_compare_exchange_weak_explicit(dst, &cur, val,
                                                 memory_order_relaxed,
                                                 memory_order_relaxed)) {
   }
}

__attribute__((constructor))
static void
accelvk_frame_prof_init(void)
{
   const char *path = getenv("ACCELVK_FRAME_PROF");
   if (!path || path[0] == '\0') {
      g_accelvk_frame_prof_enabled = false;
      return;
   }
   strncpy(g_prof.log_path, path, sizeof(g_prof.log_path) - 1u);
   g_prof.log_path[sizeof(g_prof.log_path) - 1u] = '\0';
   g_accelvk_frame_prof_enabled = true;
}

__attribute__((destructor))
static void
accelvk_frame_prof_fini(void)
{
   if (!g_accelvk_frame_prof_enabled)
      return;
   radv_ioaccel_prof_flush("exit");
   pthread_mutex_lock(&g_prof.flush_io_mtx);
   g_prof.exiting = true;
   pthread_mutex_unlock(&g_prof.flush_io_mtx);
}

void
radv_ioaccel_prof_set_in_wsi_blit_wait(bool in_wait)
{
   g_prof_tls_in_wsi_blit_wait = in_wait;
}

bool
radv_ioaccel_prof_in_wsi_blit_wait(void)
{
   return g_prof_tls_in_wsi_blit_wait;
}

void
radv_ioaccel_prof_record_submit(uint64_t elapsed_ns, uint64_t bp_wait_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_submit_cnt, 1u, memory_order_relaxed);
   atomic_fetch_add_explicit(&g_prof.cur_submit_ns, elapsed_ns, memory_order_relaxed);
   prof_atomic_max_u64(&g_prof.cur_submit_max_ns, elapsed_ns);
   if (bp_wait_ns > 0) {
      atomic_fetch_add_explicit(&g_prof.cur_bp_wait_cnt, 1u, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_prof.cur_bp_wait_ns, bp_wait_ns, memory_order_relaxed);
      prof_atomic_max_u64(&g_prof.cur_bp_wait_max_ns, bp_wait_ns);
   }
}

void
radv_ioaccel_prof_record_sync_wait(uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_sync_wait_cnt, 1u, memory_order_relaxed);
   atomic_fetch_add_explicit(&g_prof.cur_sync_wait_ns, elapsed_ns, memory_order_relaxed);
   prof_atomic_max_u64(&g_prof.cur_sync_wait_max_ns, elapsed_ns);
}

void
radv_ioaccel_prof_record_bo_create_kern(uint64_t alloc_size, uint64_t elapsed_ns)
{
   if (alloc_size <= ACCELVK_PROF_BO_SMALL_LIMIT) {
      atomic_fetch_add_explicit(&g_prof.cur_bo_le4m_cnt, 1u, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_prof.cur_bo_le4m_ns, elapsed_ns, memory_order_relaxed);
   } else {
      atomic_fetch_add_explicit(&g_prof.cur_bo_gt4m_cnt, 1u, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_prof.cur_bo_gt4m_bytes, alloc_size, memory_order_relaxed);
      atomic_fetch_add_explicit(&g_prof.cur_bo_gt4m_ns, elapsed_ns, memory_order_relaxed);
      prof_atomic_max_u64(&g_prof.cur_bo_gt4m_max_ns, elapsed_ns);
   }
}

void
radv_ioaccel_prof_record_bo_destroy_kern(uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_bo_destroy_cnt, 1u, memory_order_relaxed);
   atomic_fetch_add_explicit(&g_prof.cur_bo_destroy_ns, elapsed_ns, memory_order_relaxed);
}

void
radv_ioaccel_prof_record_wsi_acq(uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_wsi_acq_ns, elapsed_ns, memory_order_relaxed);
}

void
radv_ioaccel_prof_record_wsi_blit_wait(uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_wsi_blit_wait_ns, elapsed_ns, memory_order_relaxed);
}

void
radv_ioaccel_prof_record_wsi_vsync_wait(uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_wsi_vsync_ns, elapsed_ns, memory_order_relaxed);
}

void
radv_ioaccel_prof_record_pso(uint32_t count, uint64_t elapsed_ns)
{
   atomic_fetch_add_explicit(&g_prof.cur_pso_cnt, count, memory_order_relaxed);
   atomic_fetch_add_explicit(&g_prof.cur_pso_ns, elapsed_ns, memory_order_relaxed);
}

void
radv_ioaccel_prof_record_swapchain(uint32_t sc_id, uint32_t width, uint32_t height,
                                   VkFormat format, VkPresentModeKHR present_mode,
                                   uint32_t image_count)
{
   pthread_mutex_lock(&g_prof.mtx);
   struct accelvk_prof_sc_info info = {
      .sc_id = sc_id,
      .width = width,
      .height = height,
      .format = format,
      .present_mode = present_mode,
      .image_count = image_count,
   };
   if (g_prof.swapchain_count < ACCELVK_PROF_MAX_SWAPCHAINS)
      g_prof.swapchains[g_prof.swapchain_count++] = info;
   g_prof.active_sc = info;
   pthread_mutex_unlock(&g_prof.mtx);
}

static const char *
prof_format_name(VkFormat fmt)
{
   switch (fmt) {
   case VK_FORMAT_B8G8R8A8_UNORM:          return "B8G8R8A8_UNORM";
   case VK_FORMAT_B8G8R8A8_SRGB:           return "B8G8R8A8_SRGB";
   case VK_FORMAT_R8G8B8A8_UNORM:          return "R8G8B8A8_UNORM";
   case VK_FORMAT_R8G8B8A8_SRGB:           return "R8G8B8A8_SRGB";
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM";
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10_UNORM";
   case VK_FORMAT_R16G16B16A16_SFLOAT:     return "R16G16B16A16_SFLOAT";
   default:                                return "OTHER";
   }
}

static const char *
prof_format_short(VkFormat fmt)
{
   switch (fmt) {
   case VK_FORMAT_B8G8R8A8_UNORM:          return "BGRA8U";
   case VK_FORMAT_B8G8R8A8_SRGB:           return "BGRA8S";
   case VK_FORMAT_R8G8B8A8_UNORM:          return "RGBA8U";
   case VK_FORMAT_R8G8B8A8_SRGB:           return "RGBA8S";
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10";
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10";
   case VK_FORMAT_R16G16B16A16_SFLOAT:     return "RGBA16F";
   default:                                return "FMT";
   }
}

static const char *
prof_present_mode_name(VkPresentModeKHR mode)
{
   switch (mode) {
   case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMMEDIATE";
   case VK_PRESENT_MODE_MAILBOX_KHR:      return "MAILBOX";
   case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
   case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
   default:                               return "OTHER";
   }
}

static const char *
prof_present_mode_short(VkPresentModeKHR mode)
{
   switch (mode) {
   case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMM";
   case VK_PRESENT_MODE_MAILBOX_KHR:      return "MBX";
   case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
   case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFOR";
   default:                               return "PM";
   }
}

static int
prof_cmp_double_asc(const void *a, const void *b)
{
   double da = *(const double *)a;
   double db = *(const double *)b;
   return (da < db) ? -1 : ((da > db) ? 1 : 0);
}

static int
prof_cmp_frame_desc(const void *a, const void *b)
{
   const struct accelvk_prof_frame *fa = (const struct accelvk_prof_frame *)a;
   const struct accelvk_prof_frame *fb = (const struct accelvk_prof_frame *)b;
   if (fa->frame_ms > fb->frame_ms)
      return -1;
   if (fa->frame_ms < fb->frame_ms)
      return 1;
   return (fa->frame_idx < fb->frame_idx) ? -1 : ((fa->frame_idx > fb->frame_idx) ? 1 : 0);
}

static double
prof_percentile(const double *sorted, size_t n, double p)
{
   if (n == 0)
      return 0.0;
   if (n == 1)
      return sorted[0];
   double idx = (p / 100.0) * (double)(n - 1u);
   size_t lo = (size_t)idx;
   size_t hi = (lo + 1u < n) ? (lo + 1u) : lo;
   double frac = idx - (double)lo;
   return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

static void
prof_print_metric_row(FILE *fp, const char *name, double *buf, size_t n)
{
   double sum = 0.0;
   for (size_t i = 0; i < n; i++)
      sum += buf[i];
   qsort(buf, n, sizeof(double), prof_cmp_double_asc);
   double mean = sum / (double)n;
   double p50 = prof_percentile(buf, n, 50.0);
   double p95 = prof_percentile(buf, n, 95.0);
   double p99 = prof_percentile(buf, n, 99.0);
   double vmax = buf[n - 1u];
   fprintf(fp, "%-22s | %10.3f | %10.3f | %10.3f | %10.3f | %10.3f | %12.3f\n",
           name, mean, p50, p95, p99, vmax, sum);
}

static struct accelvk_prof_snapshot *
prof_snapshot_create_locked(void)
{
   if (g_prof.frame_count == 0)
      return NULL;
   struct accelvk_prof_snapshot *snap = calloc(1, sizeof(*snap));
   if (!snap)
      return NULL;
   snap->frames = malloc(g_prof.frame_count * sizeof(*snap->frames));
   if (!snap->frames) {
      free(snap);
      return NULL;
   }
   memcpy(snap->frames, g_prof.frames, g_prof.frame_count * sizeof(*snap->frames));
   snap->frame_count = g_prof.frame_count;
   snap->total_frames = g_prof.total_frames;
   snap->slow_frames = g_prof.slow_frames;
   snap->total_frame_ns = g_prof.total_frame_ns;
   snap->frames_truncated = g_prof.frames_truncated;
   snap->active_sc = g_prof.active_sc;
   snap->swapchain_count = g_prof.swapchain_count;
   memcpy(snap->swapchains, g_prof.swapchains,
          g_prof.swapchain_count * sizeof(g_prof.swapchains[0]));
   snap->pre_submits = g_prof.pre_submits;
   snap->pre_bp_wait_ns = g_prof.pre_bp_wait_ns;
   snap->pre_pso_cnt = g_prof.pre_pso_cnt;
   snap->pre_pso_ns = g_prof.pre_pso_ns;
   snap->pre_bo_le4m_cnt = g_prof.pre_bo_le4m_cnt;
   snap->pre_bo_gt4m_cnt = g_prof.pre_bo_gt4m_cnt;
   snap->pre_bo_gt4m_bytes = g_prof.pre_bo_gt4m_bytes;
   return snap;
}

static void
prof_snapshot_free(struct accelvk_prof_snapshot *snap)
{
   if (!snap)
      return;
   free(snap->frames);
   free(snap);
}

static void
prof_write_snapshot_io_locked(struct accelvk_prof_snapshot *snap, const char *reason)
{
   if (!snap || snap->frame_count == 0 || g_prof.log_path[0] == '\0')
      return;

   char tmp_path[1088];
   snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", g_prof.log_path, (int)getpid());
   FILE *fp = fopen(tmp_path, "w");
   if (!fp) {
      fprintf(stderr, "radv-ioaccel: ACCELVK_FRAME_PROF fopen(%s) failed: %s\n",
              tmp_path, strerror(errno));
      return;
   }

   size_t n = snap->frame_count;
   double *vals = malloc(n * sizeof(double));
   double elapsed_s = (double)snap->total_frame_ns / 1e9;
   double avg_fps = (elapsed_s > 0.0) ? ((double)snap->total_frames / elapsed_s) : 0.0;
   double slow_pct = (snap->total_frames > 0)
                        ? (100.0 * (double)snap->slow_frames / (double)snap->total_frames)
                        : 0.0;

   fprintf(fp, "=== AccelVK Slow-Frame Profiler Report (ACCELVK_FRAME_PROF) ===\n");
   fprintf(fp, "pid=%d proc=%s flush_reason=%s clock=CLOCK_MONOTONIC_RAW slow_threshold_ms=33.0 max_gfx_inflight=%u\n",
           (int)getpid(), getprogname() ? getprogname() : "unknown", reason ? reason : "unknown",
           radv_ioaccel_get_max_gfx_inflight());
   fprintf(fp, "total_frames=%llu sampled_frames=%zu%s slow_frames_gt33ms=%llu (%.2f%%) elapsed_s=%.3f avg_fps=%.2f\n",
           (unsigned long long)snap->total_frames, n,
           snap->frames_truncated ? " (capped)" : "",
           (unsigned long long)snap->slow_frames, slow_pct, elapsed_s, avg_fps);
   fprintf(fp, "active_swapchain: sc#%u %ux%u format=%s(%d) presentMode=%s(%d) imageCount=%u\n",
           snap->active_sc.sc_id, snap->active_sc.width, snap->active_sc.height,
           prof_format_name(snap->active_sc.format), (int)snap->active_sc.format,
           prof_present_mode_name(snap->active_sc.present_mode), (int)snap->active_sc.present_mode,
           snap->active_sc.image_count);
   if (snap->swapchain_count > 0) {
      fprintf(fp, "swapchains_created=%u:\n", snap->swapchain_count);
      for (uint32_t i = 0; i < snap->swapchain_count; i++) {
         const struct accelvk_prof_sc_info *sc = &snap->swapchains[i];
         fprintf(fp, "  sc#%u: %ux%u format=%s(%d) presentMode=%s(%d) imageCount=%u\n",
                 sc->sc_id, sc->width, sc->height,
                 prof_format_name(sc->format), (int)sc->format,
                 prof_present_mode_name(sc->present_mode), (int)sc->present_mode,
                 sc->image_count);
      }
   }
   fprintf(fp, "pre_first_present: submits=%llu bp_wait=%.2f ms pso=%llu (%.2f ms) bo_kern_le4m=%llu bo_kern_gt4m=%llu (%.2f MiB)\n",
           (unsigned long long)snap->pre_submits,
           (double)snap->pre_bp_wait_ns / 1e6,
           (unsigned long long)snap->pre_pso_cnt, (double)snap->pre_pso_ns / 1e6,
           (unsigned long long)snap->pre_bo_le4m_cnt,
           (unsigned long long)snap->pre_bo_gt4m_cnt,
           (double)snap->pre_bo_gt4m_bytes / (1024.0 * 1024.0));
   fprintf(fp, "notes: pso_cnt/pso_ms hooked in Mesa RADV CreateGraphicsPipelines+CreateComputePipelines; "
               "submit_ms covers full submit_ib_chunk (bp_wait+snapshot+shmem+cq_submit); "
               "bp_wait_ms is the GFX in-flight backpressure wait subset of submit_ms; "
               "sync_wait_ms covers blocking radv_ioaccel_sync_wait calls excluding WSI internal blit fence waits "
               "(reported in wsi_blit_wait_ms); multi-thread sums (sync_wait_ms/pso_ms/submit_ms) can exceed frame_ms.\n\n");

   if (vals) {
      fprintf(fp, "--- Global Statistics (N = %zu frames) ---\n", n);
      fprintf(fp, "%-22s | %10s | %10s | %10s | %10s | %10s | %12s\n",
              "Metric", "Mean", "p50", "p95", "p99", "Max", "Total");
      fprintf(fp, "-----------------------+------------+------------+------------+------------+------------+-------------\n");

#define PROF_EMIT_STAT(label, field_expr)                      \
      do {                                                     \
         for (size_t _i = 0; _i < n; _i++)                     \
            vals[_i] = (double)(snap->frames[_i].field_expr);  \
         prof_print_metric_row(fp, label, vals, n);            \
      } while (0)

      PROF_EMIT_STAT("frame_ms", frame_ms);
      PROF_EMIT_STAT("submit_cnt", submit_cnt);
      PROF_EMIT_STAT("submit_ms", submit_ms);
      PROF_EMIT_STAT("submit_max_ms", submit_max_ms);
      PROF_EMIT_STAT("bp_wait_cnt", bp_wait_cnt);
      PROF_EMIT_STAT("bp_wait_ms", bp_wait_ms);
      PROF_EMIT_STAT("bp_wait_max_ms", bp_wait_max_ms);
      PROF_EMIT_STAT("sync_wait_cnt", sync_wait_cnt);
      PROF_EMIT_STAT("sync_wait_ms", sync_wait_ms);
      PROF_EMIT_STAT("sync_wait_max_ms", sync_wait_max_ms);
      PROF_EMIT_STAT("bo_kern_le4m_cnt", bo_kern_le4m_cnt);
      PROF_EMIT_STAT("bo_kern_le4m_ms", bo_kern_le4m_ms);
      PROF_EMIT_STAT("bo_kern_gt4m_cnt", bo_kern_gt4m_cnt);
      PROF_EMIT_STAT("bo_kern_gt4m_mb", bo_kern_gt4m_mb);
      PROF_EMIT_STAT("bo_kern_gt4m_ms", bo_kern_gt4m_ms);
      PROF_EMIT_STAT("bo_kern_gt4m_max_ms", bo_kern_gt4m_max_ms);
      PROF_EMIT_STAT("bo_destroy_kern_cnt", bo_destroy_kern_cnt);
      PROF_EMIT_STAT("bo_destroy_kern_ms", bo_destroy_kern_ms);
      PROF_EMIT_STAT("wsi_acq_ms", wsi_acq_ms);
      PROF_EMIT_STAT("wsi_pres_ms", wsi_pres_ms);
      PROF_EMIT_STAT("wsi_blit_wait_ms", wsi_blit_wait_ms);
      PROF_EMIT_STAT("wsi_vsync_ms", wsi_vsync_ms);
      PROF_EMIT_STAT("pso_cnt", pso_cnt);
      PROF_EMIT_STAT("pso_ms", pso_ms);
      PROF_EMIT_STAT("vram_mib", vram_mib);
      PROF_EMIT_STAT("vram_vis_mib", vram_vis_mib);
      PROF_EMIT_STAT("gart_mib", gart_mib);
      PROF_EMIT_STAT("bo_list_cnt", bo_count);
#undef PROF_EMIT_STAT
      free(vals);
   }

   /* Slow-frame (>33ms) memory & BO summary */
   size_t slow_n = 0;
   double s_vram_sum = 0.0, s_vram_max = 0.0;
   double s_vvis_sum = 0.0, s_vvis_max = 0.0;
   double s_gart_sum = 0.0, s_gart_max = 0.0;
   double s_bo_sum = 0.0;
   uint32_t s_bo_max = 0;
   for (size_t i = 0; i < n; i++) {
      if (!snap->frames[i].is_slow)
         continue;
      slow_n++;
      s_vram_sum += snap->frames[i].vram_mib;
      s_vvis_sum += snap->frames[i].vram_vis_mib;
      s_gart_sum += snap->frames[i].gart_mib;
      s_bo_sum += (double)snap->frames[i].bo_count;
      if (snap->frames[i].vram_mib > s_vram_max) s_vram_max = snap->frames[i].vram_mib;
      if (snap->frames[i].vram_vis_mib > s_vvis_max) s_vvis_max = snap->frames[i].vram_vis_mib;
      if (snap->frames[i].gart_mib > s_gart_max) s_gart_max = snap->frames[i].gart_mib;
      if (snap->frames[i].bo_count > s_bo_max) s_bo_max = snap->frames[i].bo_count;
   }
   fprintf(fp, "\n--- Slow-Frame (> 33.0 ms) Memory & Active Parent BO Snapshot ---\n");
   if (slow_n > 0) {
      fprintf(fp, "count=%zu (%.2f%%) | VRAM_MiB mean=%.1f max=%.1f | VRAM_VIS_MiB mean=%.1f max=%.1f | "
                  "GART_MiB mean=%.1f max=%.1f | bo_list_cnt mean=%.1f max=%u\n",
              slow_n, 100.0 * (double)slow_n / (double)n,
              s_vram_sum / (double)slow_n, s_vram_max,
              s_vvis_sum / (double)slow_n, s_vvis_max,
              s_gart_sum / (double)slow_n, s_gart_max,
              s_bo_sum / (double)slow_n, s_bo_max);
   } else {
      fprintf(fp, "count=0 (no frames > 33.0 ms)\n");
   }

   /* Top 30 slowest frames sorted by frame_ms descending */
   qsort(snap->frames, n, sizeof(*snap->frames), prof_cmp_frame_desc);
   size_t top_k = MIN2(n, (size_t)30u);
   fprintf(fp, "\n--- Top %zu Slowest Frames (sorted by frame_ms desc) ---\n", top_k);
   fprintf(fp, "%4s %7s %8s %5s %7s %7s %7s %5s %8s %8s %5s %7s %5s %7s %7s %7s %7s %7s %7s %8s %5s %8s %7s %6s %7s %6s %s\n",
           "rank", "frame", "frame_ms",
           "sub_n", "sub_ms", "sub_max", "bp_ms",
           "sw_n", "sw_ms", "sw_max",
           "le4_n", "le4_ms",
           "gt4_n", "gt4_mb", "gt4_ms", "gt4_max",
           "bdel_ms",
           "acq_ms", "pres_ms", "blitw_ms",
           "pso_n", "pso_ms",
           "vram_mb", "vvis_m", "gart_mb", "bo_cnt", "swapchain");
   for (size_t i = 0; i < top_k; i++) {
      const struct accelvk_prof_frame *f = &snap->frames[i];
      fprintf(fp,
              "%4zu %7llu %8.2f %5u %7.2f %7.2f %7.2f %5u %8.2f %8.2f %5u %7.2f %5u %7.1f %7.2f %7.2f %7.2f %7.2f %7.2f %8.2f %5u %8.2f %7.1f %6.1f %7.1f %6u %ux%u/%s/%s/%ui%s\n",
              i + 1u,
              (unsigned long long)f->frame_idx,
              f->frame_ms,
              f->submit_cnt, f->submit_ms, f->submit_max_ms, f->bp_wait_ms,
              f->sync_wait_cnt, f->sync_wait_ms, f->sync_wait_max_ms,
              f->bo_kern_le4m_cnt, f->bo_kern_le4m_ms,
              f->bo_kern_gt4m_cnt, f->bo_kern_gt4m_mb, f->bo_kern_gt4m_ms, f->bo_kern_gt4m_max_ms,
              f->bo_destroy_kern_ms,
              f->wsi_acq_ms, f->wsi_pres_ms, f->wsi_blit_wait_ms,
              f->pso_cnt, f->pso_ms,
              f->vram_mib, f->vram_vis_mib, f->gart_mib, f->bo_count,
              f->sc_width, f->sc_height,
              prof_format_short(f->sc_format),
              prof_present_mode_short(f->sc_present_mode),
              f->sc_image_count,
              f->is_slow ? "*" : "");
   }

   fflush(fp);
   fclose(fp);
   rename(tmp_path, g_prof.log_path);
   g_prof.last_written_frames = snap->total_frames;
}

void
radv_ioaccel_prof_flush(const char *reason)
{
   if (!g_accelvk_frame_prof_enabled)
      return;

   pthread_mutex_lock(&g_prof.mtx);
   if (g_prof.frame_count == 0 ||
       (g_prof.last_sync_flushed_frames == g_prof.total_frames && g_prof.last_sync_flushed_frames > 0)) {
      pthread_mutex_unlock(&g_prof.mtx);
      return;
   }
   struct accelvk_prof_snapshot *snap = prof_snapshot_create_locked();
   if (snap)
      g_prof.last_sync_flushed_frames = g_prof.total_frames;
   pthread_mutex_unlock(&g_prof.mtx);

   if (!snap)
      return;

   pthread_mutex_lock(&g_prof.flush_io_mtx);
   prof_write_snapshot_io_locked(snap, reason);
   pthread_mutex_unlock(&g_prof.flush_io_mtx);
   prof_snapshot_free(snap);
}

void
radv_ioaccel_prof_on_present(struct radv_ioaccel_winsys *ws, uint32_t sc_id,
                             uint32_t width, uint32_t height,
                             VkFormat format, VkPresentModeKHR present_mode,
                             uint32_t image_count, uint64_t wsi_pres_ns,
                             uint64_t present_end_ns)
{
   /* Harvest lock-free live accumulators into local variables */
   uint32_t submit_cnt = atomic_exchange_explicit(&g_prof.cur_submit_cnt, 0u, memory_order_relaxed);
   uint64_t submit_ns = atomic_exchange_explicit(&g_prof.cur_submit_ns, 0ULL, memory_order_relaxed);
   uint64_t submit_max_ns = atomic_exchange_explicit(&g_prof.cur_submit_max_ns, 0ULL, memory_order_relaxed);
   uint32_t bp_cnt = atomic_exchange_explicit(&g_prof.cur_bp_wait_cnt, 0u, memory_order_relaxed);
   uint64_t bp_ns = atomic_exchange_explicit(&g_prof.cur_bp_wait_ns, 0ULL, memory_order_relaxed);
   uint64_t bp_max_ns = atomic_exchange_explicit(&g_prof.cur_bp_wait_max_ns, 0ULL, memory_order_relaxed);

   uint32_t sw_cnt = atomic_exchange_explicit(&g_prof.cur_sync_wait_cnt, 0u, memory_order_relaxed);
   uint64_t sw_ns = atomic_exchange_explicit(&g_prof.cur_sync_wait_ns, 0ULL, memory_order_relaxed);
   uint64_t sw_max_ns = atomic_exchange_explicit(&g_prof.cur_sync_wait_max_ns, 0ULL, memory_order_relaxed);

   uint32_t bo_le4m_cnt = atomic_exchange_explicit(&g_prof.cur_bo_le4m_cnt, 0u, memory_order_relaxed);
   uint64_t bo_le4m_ns = atomic_exchange_explicit(&g_prof.cur_bo_le4m_ns, 0ULL, memory_order_relaxed);
   uint32_t bo_gt4m_cnt = atomic_exchange_explicit(&g_prof.cur_bo_gt4m_cnt, 0u, memory_order_relaxed);
   uint64_t bo_gt4m_bytes = atomic_exchange_explicit(&g_prof.cur_bo_gt4m_bytes, 0ULL, memory_order_relaxed);
   uint64_t bo_gt4m_ns = atomic_exchange_explicit(&g_prof.cur_bo_gt4m_ns, 0ULL, memory_order_relaxed);
   uint64_t bo_gt4m_max_ns = atomic_exchange_explicit(&g_prof.cur_bo_gt4m_max_ns, 0ULL, memory_order_relaxed);

   uint32_t bo_del_cnt = atomic_exchange_explicit(&g_prof.cur_bo_destroy_cnt, 0u, memory_order_relaxed);
   uint64_t bo_del_ns = atomic_exchange_explicit(&g_prof.cur_bo_destroy_ns, 0ULL, memory_order_relaxed);

   uint64_t wsi_acq_ns = atomic_exchange_explicit(&g_prof.cur_wsi_acq_ns, 0ULL, memory_order_relaxed);
   uint64_t wsi_bw_ns = atomic_exchange_explicit(&g_prof.cur_wsi_blit_wait_ns, 0ULL, memory_order_relaxed);
   uint64_t wsi_vs_ns = atomic_exchange_explicit(&g_prof.cur_wsi_vsync_ns, 0ULL, memory_order_relaxed);

   uint32_t pso_cnt = atomic_exchange_explicit(&g_prof.cur_pso_cnt, 0u, memory_order_relaxed);
   uint64_t pso_ns = atomic_exchange_explicit(&g_prof.cur_pso_ns, 0ULL, memory_order_relaxed);

   struct accelvk_prof_snapshot *async_snap = NULL;
   dispatch_queue_t async_dq = NULL;

   pthread_mutex_lock(&g_prof.mtx);
   g_prof.active_sc.sc_id = sc_id;
   g_prof.active_sc.width = width;
   g_prof.active_sc.height = height;
   g_prof.active_sc.format = format;
   g_prof.active_sc.present_mode = present_mode;
   g_prof.active_sc.image_count = image_count;

   /* First present on a swapchain establishes frame-boundary baseline without polluting frame #1 */
   if (g_prof.last_present_ns == 0 || g_prof.last_sc_id != sc_id) {
      g_prof.pre_submits += submit_cnt;
      g_prof.pre_bp_wait_ns += bp_ns;
      g_prof.pre_pso_cnt += pso_cnt;
      g_prof.pre_pso_ns += pso_ns;
      g_prof.pre_bo_le4m_cnt += bo_le4m_cnt;
      g_prof.pre_bo_gt4m_cnt += bo_gt4m_cnt;
      g_prof.pre_bo_gt4m_bytes += bo_gt4m_bytes;
      g_prof.last_sc_id = sc_id;
      g_prof.last_present_ns = present_end_ns;
      pthread_mutex_unlock(&g_prof.mtx);
      return;
   }

   uint64_t frame_ns = (present_end_ns > g_prof.last_present_ns)
                          ? (present_end_ns - g_prof.last_present_ns)
                          : 0ULL;
   g_prof.last_present_ns = present_end_ns;
   g_prof.total_frames++;
   g_prof.total_frame_ns += frame_ns;
   bool is_slow = (frame_ns > ACCELVK_PROF_SLOW_FRAME_NS);
   if (is_slow)
      g_prof.slow_frames++;

   if (g_prof.frame_count < ACCELVK_PROF_MAX_FRAMES) {
      if (g_prof.frame_count == g_prof.frame_cap) {
         size_t new_cap = g_prof.frame_cap ? MIN2(g_prof.frame_cap * 2u, (size_t)ACCELVK_PROF_MAX_FRAMES) : 4096u;
         struct accelvk_prof_frame *nf = realloc(g_prof.frames, new_cap * sizeof(*nf));
         if (nf) {
            g_prof.frames = nf;
            g_prof.frame_cap = new_cap;
         }
      }
      if (g_prof.frame_count < g_prof.frame_cap) {
         struct accelvk_prof_frame *f = &g_prof.frames[g_prof.frame_count++];
         f->frame_idx = g_prof.total_frames;
         f->frame_ms = (double)frame_ns / 1e6;
         f->submit_cnt = submit_cnt;
         f->submit_ms = (double)submit_ns / 1e6;
         f->submit_max_ms = (double)submit_max_ns / 1e6;
         f->bp_wait_cnt = bp_cnt;
         f->bp_wait_ms = (double)bp_ns / 1e6;
         f->bp_wait_max_ms = (double)bp_max_ns / 1e6;
         f->sync_wait_cnt = sw_cnt;
         f->sync_wait_ms = (double)sw_ns / 1e6;
         f->sync_wait_max_ms = (double)sw_max_ns / 1e6;
         f->bo_kern_le4m_cnt = bo_le4m_cnt;
         f->bo_kern_le4m_ms = (double)bo_le4m_ns / 1e6;
         f->bo_kern_gt4m_cnt = bo_gt4m_cnt;
         f->bo_kern_gt4m_mb = (double)bo_gt4m_bytes / (1024.0 * 1024.0);
         f->bo_kern_gt4m_ms = (double)bo_gt4m_ns / 1e6;
         f->bo_kern_gt4m_max_ms = (double)bo_gt4m_max_ns / 1e6;
         f->bo_destroy_kern_cnt = bo_del_cnt;
         f->bo_destroy_kern_ms = (double)bo_del_ns / 1e6;
         f->wsi_acq_ms = (double)wsi_acq_ns / 1e6;
         f->wsi_pres_ms = (double)wsi_pres_ns / 1e6;
         f->wsi_blit_wait_ms = (double)wsi_bw_ns / 1e6;
         f->wsi_vsync_ms = (double)wsi_vs_ns / 1e6;
         f->pso_cnt = pso_cnt;
         f->pso_ms = (double)pso_ns / 1e6;
         if (ws) {
            f->vram_mib = (float)atomic_load_explicit(&ws->allocated_vram, memory_order_relaxed) / (1024.0f * 1024.0f);
            f->vram_vis_mib = (float)atomic_load_explicit(&ws->allocated_vram_vis, memory_order_relaxed) / (1024.0f * 1024.0f);
            f->gart_mib = (float)atomic_load_explicit(&ws->allocated_gtt, memory_order_relaxed) / (1024.0f * 1024.0f);
            f->bo_count = atomic_load_explicit(&ws->bo_count_atomic, memory_order_relaxed);
         } else {
            f->vram_mib = 0.0f;
            f->vram_vis_mib = 0.0f;
            f->gart_mib = 0.0f;
            f->bo_count = 0u;
         }
         f->sc_width = width;
         f->sc_height = height;
         f->sc_format = format;
         f->sc_present_mode = present_mode;
         f->sc_image_count = image_count;
         f->is_slow = is_slow;
      }
   } else {
      g_prof.frames_truncated = true;
   }

   if ((g_prof.total_frames % ACCELVK_PROF_FLUSH_INTERVAL) == 0ULL && !g_prof.async_flush_queued) {
      if (!g_prof.flush_dq) {
         dispatch_queue_attr_t qa = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
         g_prof.flush_dq = dispatch_queue_create("accelvk.prof.flush", qa);
      }
      if (g_prof.flush_dq) {
         async_snap = prof_snapshot_create_locked();
         if (async_snap) {
            g_prof.async_flush_queued = true;
            async_dq = g_prof.flush_dq;
         }
      }
   }
   pthread_mutex_unlock(&g_prof.mtx);

   if (async_snap && async_dq) {
      dispatch_async(async_dq, ^{
         pthread_mutex_lock(&g_prof.flush_io_mtx);
         if (!g_prof.exiting && async_snap->total_frames > g_prof.last_written_frames)
            prof_write_snapshot_io_locked(async_snap, "periodic_300");
         pthread_mutex_unlock(&g_prof.flush_io_mtx);
         prof_snapshot_free(async_snap);
         pthread_mutex_lock(&g_prof.mtx);
         g_prof.async_flush_queued = false;
         pthread_mutex_unlock(&g_prof.mtx);
      });
   }
}

bool
radv_ioaccel_api_load(radv_ioaccel_api_t *api)
{
   memset(api, 0, sizeof(*api));
   api->lib = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator", RTLD_NOW);
   if (!api->lib) {
      fprintf(stderr, "radv-ioaccel: dlopen IOAccelerator failed: %s\n", dlerror());
      return false;
   }

#define LOAD_SYM(field, type, name)                                                         \
   do {                                                                                     \
      api->field = (type)dlsym(api->lib, name);                                             \
      if (!api->field) {                                                                    \
         fprintf(stderr, "radv-ioaccel: dlsym(%s) failed\n", name);                         \
         dlclose(api->lib);                                                                 \
         memset(api, 0, sizeof(*api));                                                      \
         return false;                                                                      \
      }                                                                                     \
   } while (0)

   LOAD_SYM(dev_create, pfn_IOAccelDeviceCreate, "IOAccelDeviceCreate");
   LOAD_SYM(dev_connect, pfn_IOAccelDeviceGetConnect, "IOAccelDeviceGetConnect");
   LOAD_SYM(dev_get_config64, pfn_IOAccelDeviceGetConfig64, "IOAccelDeviceGetConfig64");
   LOAD_SYM(sh_create, pfn_IOAccelSharedCreate, "IOAccelSharedCreate");
   LOAD_SYM(sh_connect, pfn_IOAccelSharedGetConnect, "IOAccelSharedGetConnect");
   LOAD_SYM(shmem_new, pfn_IOAccelSharedCreateDeviceShmem, "IOAccelSharedCreateDeviceShmem");
   LOAD_SYM(shmem_del, pfn_IOAccelSharedDestroyDeviceShmem, "IOAccelSharedDestroyDeviceShmem");
   LOAD_SYM(res_create, pfn_IOAccelResourceCreate, "IOAccelResourceCreate");
   LOAD_SYM(res_gpuva, pfn_IOAccelResourceGetGPUVA, "IOAccelResourceGetGPUVirtualAddress");
   LOAD_SYM(res_cpu, pfn_IOAccelResourceGetDataBytes, "IOAccelResourceGetDataBytes");
   LOAD_SYM(res_cshared, pfn_IOAccelResourceGetClientShared, "IOAccelResourceGetClientShared");
   LOAD_SYM(cq_create, pfn_IOAccelCommandQueueCreateWithQoS, "IOAccelCommandQueueCreateWithQoS");
   LOAD_SYM(cq_setdq, pfn_IOAccelCommandQueueSetDispatchQueue, "IOAccelCommandQueueSetDispatchQueue");
   LOAD_SYM(cq_submit, pfn_IOAccelCommandQueueSubmitCommandBuffers, "IOAccelCommandQueueSubmitCommandBuffers");
#undef LOAD_SYM

   return true;
}

void
radv_ioaccel_api_unload(radv_ioaccel_api_t *api)
{
   if (api->lib)
      dlclose(api->lib);
   memset(api, 0, sizeof(*api));
}

static enum radv_ioaccel_driver_family
classify_ioaccel_service(io_service_t svc, char *out_class, size_t out_class_sz)
{
   io_name_t cls_name = {0};
   IOObjectGetClass(svc, cls_name);
   if (out_class && out_class_sz > 0) {
      strncpy(out_class, cls_name, out_class_sz - 1);
      out_class[out_class_sz - 1] = '\0';
   }
   if (strstr(cls_name, "AMDRadeonX6000"))
      return RADV_IOACCEL_DRV_X6000;
   if (strstr(cls_name, "AMDRadeonX5000"))
      return RADV_IOACCEL_DRV_X5000;
   if (strstr(cls_name, "AMDRadeonX4000"))
      return RADV_IOACCEL_DRV_X4000;
   return RADV_IOACCEL_DRV_UNKNOWN;
}

struct radv_ioaccel_pci_chip_desc {
   uint16_t pci_min;
   uint16_t pci_max;
   uint32_t family;
   uint32_t external_rev;
   uint32_t gfx_major;
   uint32_t gfx_minor;
   uint32_t sdma_major;
   uint32_t sdma_minor;
   uint32_t vram_type;
   uint32_t tcc_per_32bit_ch;
   uint32_t default_channels;
   const char *arch_name;
};

static const struct radv_ioaccel_pci_chip_desc kAmdPciChips[] = {
   /* RDNA2 (GFX10.3 / SDMA 5.2, AMDRadeonX6000.kext) */
   { 0x73a0u, 0x73bfu, FAMILY_NV, 0x28u, 10, 3, 5, 2, AMDGPU_VRAM_TYPE_GDDR6, 2, 8, "Navi 21 (RDNA2)" },
   { 0x73d0u, 0x73dfu, FAMILY_NV, 0x32u, 10, 3, 5, 2, AMDGPU_VRAM_TYPE_GDDR6, 2, 6, "Navi 22 (RDNA2)" },
   { 0x73e0u, 0x73ffu, FAMILY_NV, 0x3cu, 10, 3, 5, 2, AMDGPU_VRAM_TYPE_GDDR6, 2, 4, "Navi 23 (RDNA2)" },
   { 0x7420u, 0x743fu, FAMILY_NV, 0x46u, 10, 3, 5, 2, AMDGPU_VRAM_TYPE_GDDR6, 2, 2, "Navi 24 (RDNA2)" },

   /* RDNA1 (GFX10.1 / SDMA 5.0, AMDRadeonX6000.kext — experimental, pending hardware verification) */
   { 0x7310u, 0x731fu, FAMILY_NV, 0x01u, 10, 1, 5, 0, AMDGPU_VRAM_TYPE_GDDR6, 2, 8, "Navi 10 (RDNA1)" },
   { 0x7360u, 0x736fu, FAMILY_NV, 0x0au, 10, 1, 5, 0, AMDGPU_VRAM_TYPE_HBM,   2, 8, "Navi 12 (RDNA1)" },
   { 0x7340u, 0x734fu, FAMILY_NV, 0x14u, 10, 1, 5, 0, AMDGPU_VRAM_TYPE_GDDR6, 2, 4, "Navi 14 (RDNA1)" },

   /* Vega (GFX9.0 / SDMA 4.0, AMDRadeonX5000.kext — stub descriptor only) */
   { 0x6860u, 0x687fu, FAMILY_AI, 0x01u,  9, 0, 4, 0, AMDGPU_VRAM_TYPE_HBM,   2, 8, "Vega 10 (GFX9)" },
   { 0x66a0u, 0x66afu, FAMILY_AI, 0x28u,  9, 0, 4, 0, AMDGPU_VRAM_TYPE_HBM,   2, 8, "Vega 20 (GFX9)" },

   /* Polaris (GFX8.0 / SDMA 3.0, AMDRadeonX4000.kext — stub descriptor only) */
   { 0x67c0u, 0x67dfu, FAMILY_VI, 0x50u,  8, 0, 3, 0, AMDGPU_VRAM_TYPE_GDDR5, 1, 8, "Polaris 10 (GFX8)" },
   { 0x67e0u, 0x67ffu, FAMILY_VI, 0x5au,  8, 0, 3, 0, AMDGPU_VRAM_TYPE_GDDR5, 1, 4, "Polaris 11 (GFX8)" },
   { 0x6980u, 0x699fu, FAMILY_VI, 0x64u,  8, 0, 3, 0, AMDGPU_VRAM_TYPE_GDDR5, 1, 4, "Polaris 12 (GFX8)" },
};

static const struct radv_ioaccel_pci_chip_desc *
lookup_pci_chip_desc(uint16_t pci_id)
{
   for (unsigned i = 0; i < ARRAY_SIZE(kAmdPciChips); i++) {
      if (pci_id >= kAmdPciChips[i].pci_min && pci_id <= kAmdPciChips[i].pci_max)
         return &kAmdPciChips[i];
   }
   return NULL;
}

static VkResult x6000_query_hw_info(const radv_ioaccel_api_t *api, io_service_t svc, CFTypeRef dev,
                                    bool cache_compat, struct radeon_winsys_info *ws_info);

static VkResult
x5000_query_hw_info_stub(const radv_ioaccel_api_t *api, io_service_t svc, CFTypeRef dev,
                         bool cache_compat, struct radeon_winsys_info *ws_info)
{
   (void)api;
   (void)svc;
   (void)dev;
   (void)cache_compat;
   (void)ws_info;
   fprintf(stderr, "radv-ioaccel: detected AMDRadeonX5000 (Vega/GFX9) — backend is currently an "
                   "experimental stub pending on-device ABI verification.\n");
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}

static VkResult
x4000_query_hw_info_stub(const radv_ioaccel_api_t *api, io_service_t svc, CFTypeRef dev,
                         bool cache_compat, struct radeon_winsys_info *ws_info)
{
   (void)api;
   (void)svc;
   (void)dev;
   (void)cache_compat;
   (void)ws_info;
   fprintf(stderr, "radv-ioaccel: detected AMDRadeonX4000 (Polaris/GFX8) — backend is currently an "
                   "experimental stub pending on-device ABI verification.\n");
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}

static void
stub_init_restore_ib(struct radv_ioaccel_winsys *ws)
{
   (void)ws;
}

static const struct radv_ioaccel_backend_ops kBackendX6000 = {
   .name = "AMDRadeonX6000",
   .drv_family = RADV_IOACCEL_DRV_X6000,
   .supported = true,
   .query_hw_info = x6000_query_hw_info,
   .init_restore_ib = radv_ioaccel_cs_init_restore_ib,
};

static const struct radv_ioaccel_backend_ops kBackendX5000Stub = {
   .name = "AMDRadeonX5000 (Vega stub)",
   .drv_family = RADV_IOACCEL_DRV_X5000,
   .supported = false,
   .query_hw_info = x5000_query_hw_info_stub,
   .init_restore_ib = stub_init_restore_ib,
};

static const struct radv_ioaccel_backend_ops kBackendX4000Stub = {
   .name = "AMDRadeonX4000 (Polaris stub)",
   .drv_family = RADV_IOACCEL_DRV_X4000,
   .supported = false,
   .query_hw_info = x4000_query_hw_info_stub,
   .init_restore_ib = stub_init_restore_ib,
};

static const struct radv_ioaccel_backend_ops *
backend_for_driver_family(enum radv_ioaccel_driver_family fam)
{
   switch (fam) {
   case RADV_IOACCEL_DRV_X6000:
      return &kBackendX6000;
   case RADV_IOACCEL_DRV_X5000:
      return &kBackendX5000Stub;
   case RADV_IOACCEL_DRV_X4000:
      return &kBackendX4000Stub;
   default:
      return NULL;
   }
}

static bool
parse_gpu_index_env(uint32_t *out_idx)
{
   const char *env = getenv("ACCELVK_GPU_INDEX");
   if (!env || env[0] == '\0')
      return false;
   char *end = NULL;
   unsigned long val = strtoul(env, &end, 10);
   if (end == env || *end != '\0')
      return false;
   *out_idx = (uint32_t)val;
   return true;
}

/* Enumerate AMD IOAccelerator services; supports multi-GPU / eGPU and ACCELVK_GPU_INDEX. */
static io_service_t
open_amd_ioaccelerator_service(uint32_t logical_index,
                               const struct radv_ioaccel_backend_ops **out_backend)
{
   io_iterator_t iter = 0;
   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &iter) != kIOReturnSuccess)
      return 0;

   uint32_t env_idx = 0;
   bool forced_idx = parse_gpu_index_env(&env_idx);
   uint32_t target_idx = forced_idx ? env_idx : logical_index;

   io_service_t found = 0;
   const struct radv_ioaccel_backend_ops *found_backend = NULL;
   uint32_t amd_idx = 0;
   io_service_t svc = 0;

   while ((svc = IOIteratorNext(iter)) != 0) {
      enum radv_ioaccel_driver_family fam = classify_ioaccel_service(svc, NULL, 0);
      const struct radv_ioaccel_backend_ops *ops = backend_for_driver_family(fam);
      if (ops && (ops->supported || forced_idx)) {
         if (amd_idx == target_idx) {
            found = svc;
            found_backend = ops;
            break;
         }
         amd_idx++;
      }
      IOObjectRelease(svc);
   }
   IOObjectRelease(iter);
   if (out_backend)
      *out_backend = found_backend;
   return found;
}

uint32_t
radv_ioaccel_winsys_count_devices(void)
{
   io_iterator_t iter = 0;
   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &iter) != kIOReturnSuccess)
      return 0;

   uint32_t total = 0;
   io_service_t svc = 0;
   while ((svc = IOIteratorNext(iter)) != 0) {
      enum radv_ioaccel_driver_family fam = classify_ioaccel_service(svc, NULL, 0);
      const struct radv_ioaccel_backend_ops *ops = backend_for_driver_family(fam);
      if (ops && ops->supported)
         total++;
      IOObjectRelease(svc);
   }
   IOObjectRelease(iter);

   uint32_t env_idx = 0;
   if (parse_gpu_index_env(&env_idx))
      return (env_idx < total) ? 1u : 0u;
   return total;
}

static void
read_ioreg_model_name(io_service_t svc, char *dst, size_t dst_size)
{
   snprintf(dst, dst_size, "AMD Radeon (IOAccelerator)");
   CFTypeRef prop = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("model"), kCFAllocatorDefault,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
   if (!prop)
      return;

   if (CFGetTypeID(prop) == CFDataGetTypeID()) {
      CFIndex len = CFDataGetLength((CFDataRef)prop);
      if (len > 0) {
         size_t copy_len = (size_t)len < dst_size - 1 ? (size_t)len : dst_size - 1;
         memcpy(dst, CFDataGetBytePtr((CFDataRef)prop), copy_len);
         dst[copy_len] = '\0';
      }
   } else if (CFGetTypeID(prop) == CFStringGetTypeID()) {
      CFStringGetCString((CFStringRef)prop, dst, (CFIndex)dst_size, kCFStringEncodingUTF8);
   }
   CFRelease(prop);
}

static bool
cfdict_get_u64(CFDictionaryRef dict, CFStringRef key, uint64_t *out)
{
   if (!dict || !key || !out)
      return false;
   CFTypeRef val = CFDictionaryGetValue(dict, key);
   if (!val || CFGetTypeID(val) != CFNumberGetTypeID())
      return false;
   int64_t v = 0;
   if (!CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &v) || v < 0)
      return false;
   *out = (uint64_t)v;
   return true;
}

static void
read_ioreg_pci_bus_info(io_service_t svc, struct radeon_info *info)
{
   io_registry_entry_t cur = svc;
   IOObjectRetain(cur);
   for (unsigned depth = 0; depth < 8; depth++) {
      if (IOObjectConformsTo(cur, "IOPCIDevice")) {
         CFTypeRef reg = IORegistryEntryCreateCFProperty(cur, CFSTR("reg"), kCFAllocatorDefault, 0);
         if (reg) {
            if (CFGetTypeID(reg) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)reg) >= 4) {
               uint32_t phys_hi = 0;
               memcpy(&phys_hi, CFDataGetBytePtr((CFDataRef)reg), sizeof(phys_hi));
               info->pci.domain = 0;
               info->pci.bus = (phys_hi >> 16) & 0xFFu;
               info->pci.dev = (phys_hi >> 11) & 0x1Fu;
               info->pci.func = (phys_hi >> 8) & 0x07u;
               info->pci.valid = true;
            }
            CFRelease(reg);
         }
         break;
      }
      io_registry_entry_t parent = 0;
      if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != kIOReturnSuccess || !parent)
         break;
      IOObjectRelease(cur);
      cur = parent;
   }
   IOObjectRelease(cur);
}

static void
read_ioreg_fw_versions(io_service_t svc, struct radeon_info *info)
{
   CFTypeRef prop = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("SWIP_Firmware_Info"),
                                                    kCFAllocatorDefault,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
   if (!prop)
      return;
   if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
      CFDictionaryRef dict = (CFDictionaryRef)prop;
      uint64_t v = 0;
      if (cfdict_get_u64(dict, CFSTR("ME Version"), &v) && v > 0)
         info->me_fw_version = (uint32_t)v;
      if (cfdict_get_u64(dict, CFSTR("MEC Version"), &v) && v > 0)
         info->mec_fw_version = (uint32_t)v;
      if (cfdict_get_u64(dict, CFSTR("PFP Version"), &v) && v > 0)
         info->pfp_fw_version = (uint32_t)v;
      if (cfdict_get_u64(dict, CFSTR("SDMA Version"), &v) && v > 0)
         info->sdma_fw_version = (uint32_t)v;
   }
   CFRelease(prop);
}

static uint64_t
read_ioreg_gart_size(io_service_t svc)
{
   uint64_t gart_bytes = 0;
   CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
   if (prop) {
      if (CFGetTypeID(prop) == CFDictionaryGetTypeID())
         cfdict_get_u64((CFDictionaryRef)prop, CFSTR("gartSizeBytes"), &gart_bytes);
      CFRelease(prop);
   }

   uint64_t hw_memsize = 0;
   size_t len = sizeof(hw_memsize);
   if (sysctlbyname("hw.memsize", &hw_memsize, &len, NULL, 0) != 0)
      hw_memsize = 0;

   uint64_t cap = (hw_memsize >= 512ULL * 1024ULL * 1024ULL) ? (hw_memsize / 2ULL)
                                                             : (4ULL * 1024ULL * 1024ULL * 1024ULL);
   if (gart_bytes == 0)
      gart_bytes = cap;
   else if (hw_memsize > 0 && gart_bytes > cap)
      gart_bytes = cap;

   if (gart_bytes < 256ULL * 1024ULL * 1024ULL)
      gart_bytes = 256ULL * 1024ULL * 1024ULL;
   return gart_bytes;
}

/* Process-wide per-GPU memory accounting & 300 ms TTL PerformanceStatistics cache
 * backing VK_EXT_memory_budget (zero IOKit serialization on hot path).
 */
#define RADV_IOACCEL_MAX_GPUS       8u
#define RADV_IOACCEL_BUDGET_TTL_NS  (300ULL * 1000000ULL)

struct radv_ioaccel_gpu_budget_cache {
   pthread_mutex_t mtx;
   io_service_t svc;
   atomic_uint_fast64_t proc_vram;
   atomic_uint_fast64_t proc_vram_vis;
   atomic_uint_fast64_t proc_gtt;
   atomic_uint_fast64_t proc_res_vram; /* live kernel-resident Private VRAM BOs (active + cached) */
   atomic_uint_fast64_t proc_res_gart; /* live kernel-resident SysMem/GART BOs (GTT + VRAM_VIS, active + cached) */
   atomic_uint_fast64_t cached_ns;
   atomic_uint_fast64_t other_vram_used;
   atomic_uint_fast64_t other_gart_used;
   atomic_bool refresh_in_flight;
};

static struct radv_ioaccel_gpu_budget_cache g_budget_cache[RADV_IOACCEL_MAX_GPUS] = {
   [0] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [1] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [2] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [3] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [4] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [5] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [6] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
   [7] = { .mtx = PTHREAD_MUTEX_INITIALIZER },
};

static inline struct radv_ioaccel_gpu_budget_cache *
budget_cache_for_gpu(uint32_t gpu_index)
{
   return &g_budget_cache[gpu_index < RADV_IOACCEL_MAX_GPUS ? gpu_index : 0u];
}

static mach_timebase_info_data_t g_winsys_tb = {0, 0};

static void
winsys_init_timebase_once(void)
{
   mach_timebase_info(&g_winsys_tb);
   if (g_winsys_tb.denom == 0) {
      g_winsys_tb.numer = 1;
      g_winsys_tb.denom = 1;
   }
}

static inline uint64_t
winsys_mach_ticks_to_ns(uint64_t ticks)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;
   pthread_once(&once, winsys_init_timebase_once);
   if (g_winsys_tb.numer == g_winsys_tb.denom)
      return ticks;
   return (uint64_t)(((__uint128_t)ticks * g_winsys_tb.numer) / g_winsys_tb.denom);
}

static inline uint64_t
winsys_mono_ns(void)
{
   return winsys_mach_ticks_to_ns(mach_continuous_time());
}

static void
budget_cache_refresh(struct radv_ioaccel_gpu_budget_cache *c, uint32_t gpu_index)
{
   pthread_mutex_lock(&c->mtx);
   uint64_t now_ns = winsys_mono_ns();
   uint64_t last_ns = atomic_load_explicit(&c->cached_ns, memory_order_relaxed);
   if (last_ns == 0 || now_ns < last_ns || (now_ns - last_ns) >= RADV_IOACCEL_BUDGET_TTL_NS) {
      if (!c->svc)
         c->svc = open_amd_ioaccelerator_service(gpu_index, NULL);
      uint64_t sys_vram = 0;
      uint64_t sys_gart = 0;
      bool got_vram = false;
      bool got_gart = false;
      if (c->svc) {
         CFTypeRef prop = IORegistryEntryCreateCFProperty(c->svc, CFSTR("PerformanceStatistics"),
                                                          kCFAllocatorDefault, 0);
         if (prop) {
            if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
               CFDictionaryRef dict = (CFDictionaryRef)prop;
               uint64_t v = 0;
               if (cfdict_get_u64(dict, CFSTR("inUseVidMemoryBytes"), &v)) {
                  sys_vram = v;
                  got_vram = true;
               }
               if (cfdict_get_u64(dict, CFSTR("gartUsedBytes"), &v) ||
                   cfdict_get_u64(dict, CFSTR("inUseSysMemoryBytes"), &v)) {
                  sys_gart = v;
                  got_gart = true;
               }
            }
            CFRelease(prop);
         }
      }
      /* IOAccelerator resources are demand-paged into PerformanceStatistics on first
       * cq_submit ResourceGroup inclusion, so subtract only this process's kernel-resident
       * live BOs (active + cached) to isolate external (WindowServer/other apps) usage.
       */
      uint64_t spv_res = atomic_load_explicit(&c->proc_res_vram, memory_order_acquire);
      uint64_t spg_res = atomic_load_explicit(&c->proc_res_gart, memory_order_acquire);
      if (got_vram) {
         uint64_t other_vram = (sys_vram > spv_res) ? (sys_vram - spv_res) : 0;
         atomic_store_explicit(&c->other_vram_used, other_vram, memory_order_relaxed);
      }
      if (got_gart) {
         uint64_t other_gart = (sys_gart > spg_res) ? (sys_gart - spg_res) : 0;
         atomic_store_explicit(&c->other_gart_used, other_gart, memory_order_relaxed);
      }
      atomic_store_explicit(&c->cached_ns, now_ns ? now_ns : 1ULL, memory_order_release);
   }
   pthread_mutex_unlock(&c->mtx);
}

void
radv_ioaccel_winsys_query_heap_info(uint32_t gpu_index, struct radeon_winsys_heap_info *heap_info)
{
   memset(heap_info, 0, sizeof(*heap_info));
   struct radv_ioaccel_gpu_budget_cache *c = budget_cache_for_gpu(gpu_index);

   uint64_t now_ns = winsys_mono_ns();
   uint64_t last_ns = atomic_load_explicit(&c->cached_ns, memory_order_acquire);
   if (last_ns == 0) {
      /* Initial synchronous read populates external usage before first memory budget query. */
      budget_cache_refresh(c, gpu_index);
   } else if (now_ns < last_ns || (now_ns - last_ns) >= RADV_IOACCEL_BUDGET_TTL_NS) {
      /* Refresh external IORegistry usage asynchronously off render threads; process-local
       * proc_vram / proc_vram_vis / proc_gtt below are always real-time atomics.
       */
      if (!atomic_exchange_explicit(&c->refresh_in_flight, true, memory_order_acq_rel)) {
         dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            budget_cache_refresh(c, gpu_index);
            atomic_store_explicit(&c->refresh_in_flight, false, memory_order_release);
         });
      }
   }

   uint64_t pv = atomic_load_explicit(&c->proc_vram, memory_order_relaxed);
   uint64_t pvv = atomic_load_explicit(&c->proc_vram_vis, memory_order_relaxed);
   uint64_t pg = atomic_load_explicit(&c->proc_gtt, memory_order_relaxed);
   uint64_t ov = atomic_load_explicit(&c->other_vram_used, memory_order_relaxed);
   uint64_t og = atomic_load_explicit(&c->other_gart_used, memory_order_relaxed);

   heap_info->allocated_vram = pv;
   heap_info->vram_usage = ov + pv;
   heap_info->allocated_vram_vis = pvv;
   heap_info->vram_vis_usage = pvv;
   heap_info->allocated_gtt = pg;
   heap_info->gtt_usage = og + pg + pvv;
}

void
radv_ioaccel_winsys_mark_bos_resident(struct radv_ioaccel_winsys *ws, uint64_t submitted_gen)
{
   if (atomic_load_explicit(&ws->unsubmitted_bo_count, memory_order_acquire) == 0)
      return;

   uint64_t added_vram = 0;
   uint64_t added_gart = 0;
   uint32_t marked = 0;

   pthread_mutex_lock(&ws->bo_list_mtx);
   if (atomic_load_explicit(&ws->unsubmitted_bo_count, memory_order_relaxed) > 0) {
      list_for_each_entry(struct radv_ioaccel_bo, bo, &ws->bo_list, global_link) {
         if (!bo->kernel_resident && bo->bo_gen <= submitted_gen) {
            bo->kernel_resident = true;
            marked++;
            if (bo->is_vram)
               added_vram += bo->alloc_size;
            else
               added_gart += bo->alloc_size;
         }
      }
      if (marked > 0)
         atomic_fetch_sub_explicit(&ws->unsubmitted_bo_count, marked, memory_order_release);
   }
   pthread_mutex_unlock(&ws->bo_list_mtx);

   struct radv_ioaccel_gpu_budget_cache *bc = budget_cache_for_gpu(ws->gpu_index);
   if (added_vram > 0)
      atomic_fetch_add_explicit(&bc->proc_res_vram, added_vram, memory_order_release);
   if (added_gart > 0)
      atomic_fetch_add_explicit(&bc->proc_res_gart, added_gart, memory_order_release);
}

bool
radv_ioaccel_winsys_query_cpu_gpu_times(struct radeon_winsys *_ws,
                                        uint64_t *out_cpu_mach_ns,
                                        uint64_t *out_gpu_ticks)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   if (!ws || !ws->dev)
      return false;
   io_connect_t conn = ws->api.dev_connect(ws->dev);
   uint64_t out[2] = {0, 0};
   size_t out_sz = sizeof(out);
   IOReturn kr = IOConnectCallStructMethod(conn, 0x101u, NULL, 0, out, &out_sz);
   if (kr != kIOReturnSuccess || out_sz < sizeof(out))
      return false;
   if (out_cpu_mach_ns)
      *out_cpu_mach_ns = winsys_mach_ticks_to_ns(out[0]);
   if (out_gpu_ticks)
      *out_gpu_ticks = out[1];
   return true;
}

bool
radv_ioaccel_winsys_is_device_lost(struct radeon_winsys *_ws)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   return ws ? atomic_load_explicit(&ws->device_lost, memory_order_acquire) : false;
}

/* Dynamically probe kernel-assigned GPU VA aperture using a transient 4 KiB SysMem BO. */
static uint32_t
probe_address32_hi(const radv_ioaccel_api_t *api, CFTypeRef dev)
{
   uint32_t addr32_hi = 0x00000004u; /* safe X6000 fallback */
   CFTypeRef sh = api->sh_create(dev);
   if (!sh)
      return addr32_hi;

   radv_ioaccel_new_rsrc_args_t a;
   memset(&a, 0, sizeof(a));
   a.type = 0x00u;
   a.cache_mode = 0x00u;
   a.plane_width = 1;
   a.plane_height = 1;
   a.plane_bpe = 1;
   a.faces = 1;
   a.mipmaps = 1;
   a.usage = 1;
   a.flags = 0x40u;
   a.sys_mem_size = 4096u;
   a.sys_mem_size2 = 4096u;
   a.amd_buf_flags = 0x1000u;

   CFTypeRef res = api->res_create(sh, &a, sizeof(a));
   if (res) {
      uint64_t va = api->res_gpuva(res);
      uint32_t hi = (uint32_t)(va >> 32);
      if (va != 0 && hi != 0)
         addr32_hi = hi;
      CFRelease(res);
   }
   CFRelease(sh);
   return addr32_hi;
}

static VkResult
x6000_query_hw_info(const radv_ioaccel_api_t *api, io_service_t svc, CFTypeRef dev,
                    bool cache_compat, struct radeon_winsys_info *ws_info)
{
   uint8_t raw[RADV_IOACCEL_HW_INFO_SIZE];
   memset(raw, 0, sizeof(raw));
   size_t raw_sz = sizeof(raw);
   io_connect_t conn = api->dev_connect(dev);
   IOReturn kr = IOConnectCallStructMethod(conn, 0x100u, NULL, 0, raw, &raw_sz);
   if (kr != kIOReturnSuccess || raw_sz < 0x124u) {
      fprintf(stderr, "radv-ioaccel: getHardwareInfo (sel 0x100) failed: 0x%x (size=%zu)\n", kr, raw_sz);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   uint32_t cfg_u0 = 0, cfg_u1 = 0, cfg_u4 = 0;
   uint64_t cfg_vram = 0, cfg_u3 = 0;
   api->dev_get_config64(dev, &cfg_u0, &cfg_u1, &cfg_vram, &cfg_u3, &cfg_u4);

   uint32_t probed_addr32_hi = probe_address32_hi(api, dev);

   char marketing_name[256];
   read_ioreg_model_name(svc, marketing_name, sizeof(marketing_name));

   /* Parse empirically verified sel 0x100 fields (see docs/GATE3A_WINSYS_ABI.md).
    * cu_masks spans +0x028..+0x068 (8 x uint64_t = 64 bytes), supporting up to
    * 4 SE x 2 SA = 8 Shader Arrays (required for Navi 21 RX 6800/6900).
    */
   uint16_t pci_id = 0, pci_rev = 0;
   uint32_t raw_chip_rev = 0, max_se = 0, max_sa_per_se = 0, reported_num_cu = 0, rb_mask = 0;
   uint32_t mem_channels = 0, vram_bit_width = 0, gb_addr_cfg = 0;
   uint64_t num_rb = 0, cu_per_sh = 0, cu_masks[8] = {0};
   uint64_t ref_clk_10khz = 0, sys_clk_10khz = 0, mem_clk_10khz = 0;

   memcpy(&pci_id, raw + 0x000, sizeof(pci_id));
   memcpy(&pci_rev, raw + 0x002, sizeof(pci_rev));
   memcpy(&raw_chip_rev, raw + 0x008, sizeof(raw_chip_rev));
   memcpy(&num_rb, raw + 0x018, sizeof(num_rb));
   memcpy(&cu_per_sh, raw + 0x020, sizeof(cu_per_sh));
   memcpy(cu_masks, raw + 0x028, sizeof(cu_masks));
   memcpy(&max_se, raw + 0x088, sizeof(max_se));
   memcpy(&max_sa_per_se, raw + 0x090, sizeof(max_sa_per_se));
   memcpy(&reported_num_cu, raw + 0x094, sizeof(reported_num_cu));
   memcpy(&rb_mask, raw + 0x098, sizeof(rb_mask));
   memcpy(&gb_addr_cfg, raw + 0x0a0, sizeof(gb_addr_cfg));
   memcpy(&ref_clk_10khz, raw + 0x0c0, sizeof(ref_clk_10khz));
   memcpy(&sys_clk_10khz, raw + 0x0c8, sizeof(sys_clk_10khz));
   memcpy(&mem_clk_10khz, raw + 0x0d0, sizeof(mem_clk_10khz));
   memcpy(&mem_channels, raw + 0x0e8, sizeof(mem_channels));
   memcpy(&vram_bit_width, raw + 0x0ec, sizeof(vram_bit_width));

   const struct radv_ioaccel_pci_chip_desc *chip = lookup_pci_chip_desc(pci_id);

   if (max_se == 0 || max_se > 4)
      max_se = 2;
   if (max_sa_per_se == 0 || max_sa_per_se > 2)
      max_sa_per_se = 2;
   if (num_rb == 0)
      num_rb = 8;
   if (rb_mask == 0)
      rb_mask = (uint32_t)((1ULL << MIN2(num_rb, 31ULL)) - 1ULL);
   if (cfg_vram == 0)
      cfg_vram = 8ULL * 1024ULL * 1024ULL * 1024ULL;
   if (mem_channels == 0)
      mem_channels = chip ? chip->default_channels : 6u;
   if (vram_bit_width == 0)
      vram_bit_width = mem_channels * 32u;

   struct radeon_info *info = &ws_info->base;
   info->is_amdgpu = true;
   info->drm_major = 3;
   info->drm_minor = 60;
   info->drm_patchlevel = 0;

   struct drm_amdgpu_info_device dev_info;
   memset(&dev_info, 0, sizeof(dev_info));
   dev_info.device_id = pci_id;
   dev_info.pci_rev = pci_rev;
   dev_info.family = chip ? chip->family : FAMILY_NV;
   dev_info.external_rev = chip ? chip->external_rev : (raw_chip_rev ? raw_chip_rev : 0x32u);
   dev_info.chip_rev = 0;
   dev_info.num_shader_engines = max_se;
   dev_info.num_shader_arrays_per_engine = max_sa_per_se;
   dev_info.num_cu_per_sh = (uint32_t)cu_per_sh;
   dev_info.num_rb_pipes = (uint32_t)num_rb;
   dev_info.enabled_rb_pipes_mask = rb_mask;
   dev_info.enabled_rb_pipes_mask_hi = 0;
   for (uint32_t se = 0; se < max_se; se++) {
      for (uint32_t sa = 0; sa < max_sa_per_se; sa++) {
         uint32_t flat = se * max_sa_per_se + sa;
         if (flat < ARRAY_SIZE(cu_masks))
            dev_info.cu_bitmap[se][sa] = (uint32_t)cu_masks[flat];
      }
   }
   dev_info.gpu_counter_freq = ref_clk_10khz ? (uint32_t)(ref_clk_10khz * 10u) : 100000u; /* kHz */
   dev_info.max_engine_clock = sys_clk_10khz ? (uint64_t)sys_clk_10khz * 10ULL : 2500000ULL; /* kHz */
   dev_info.max_memory_clock = mem_clk_10khz ? (uint64_t)mem_clk_10khz * 10ULL : 1000000ULL; /* kHz */
   dev_info.vram_type = chip ? chip->vram_type : AMDGPU_VRAM_TYPE_GDDR6;
   dev_info.vram_bit_width = vram_bit_width;

   uint32_t tcc_per_ch = chip ? chip->tcc_per_32bit_ch : 2u;
   if (dev_info.vram_type == AMDGPU_VRAM_TYPE_GDDR6 && vram_bit_width >= 64u)
      dev_info.num_tcc_blocks = (vram_bit_width / 32u) * tcc_per_ch;
   else
      dev_info.num_tcc_blocks = mem_channels * tcc_per_ch;
   dev_info.tcc_disabled_mask = 0;
   dev_info.pte_fragment_size = 2u * 1024u * 1024u;
   dev_info.gart_page_size = 4096u;
   dev_info.virtual_address_alignment = 4096u;
   dev_info.virtual_address_max = 1ULL << 40;
   dev_info.high_va_offset = 0;
   dev_info.high_va_max = 0;
   dev_info.sqc_inst_cache_size = 32;
   dev_info.sqc_data_cache_size = 16;
   dev_info.num_sqc_per_wgp = 1;
   dev_info.pcie_gen = 4;
   dev_info.pcie_num_lanes = 16;
   dev_info.ids_flags = AMDGPU_IDS_FLAGS_CONFORMANT_TRUNC_COORD;

   uint32_t gfx_maj = chip ? chip->gfx_major : 10u;
   uint32_t gfx_min = chip ? chip->gfx_minor : 3u;
   uint32_t sdma_maj = chip ? chip->sdma_major : 5u;
   uint32_t sdma_min = chip ? chip->sdma_minor : 2u;

   /* Populate GFX, Compute, SDMA IP info per architecture generation */
   struct drm_amdgpu_info_hw_ip gfx_ip = {
      .hw_ip_version_major = gfx_maj,
      .hw_ip_version_minor = gfx_min,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };
   struct drm_amdgpu_info_hw_ip compute_ip = {
      .hw_ip_version_major = gfx_maj,
      .hw_ip_version_minor = gfx_min,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };
   struct drm_amdgpu_info_hw_ip sdma_ip = {
      .hw_ip_version_major = sdma_maj,
      .hw_ip_version_minor = sdma_min,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };

   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_GFX, &gfx_ip);
   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_COMPUTE, &compute_ip);
   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_SDMA, &sdma_ip);
   info->ip[AMD_IP_GFX].num_instances = 1;
   info->ip[AMD_IP_COMPUTE].num_instances = 1;
   info->ip[AMD_IP_SDMA].num_instances = 1;

   /* AMDRadeonX6000.kext expects 64-byte (16 DW) aligned IBs */
   info->ip[AMD_IP_GFX].ib_pad_dw_mask = 0xf;
   info->ip[AMD_IP_COMPUTE].ib_pad_dw_mask = 0xf;
   info->ip[AMD_IP_SDMA].ib_pad_dw_mask = 0xf;

   info->me_fw_version = 100;
   info->me_fw_feature = 46;
   info->mec_fw_version = 100;
   info->mec_fw_feature = 46;
   info->pfp_fw_version = 100;
   info->pfp_fw_feature = 46;
   info->sdma_fw_version = 100;
   info->sdma_fw_feature = 46;
   read_ioreg_fw_versions(svc, info);
   read_ioreg_pci_bus_info(svc, info);

   /* Dynamically probed GPU VA high 32-bit aperture (0x00000004 on AMDRadeonX6000) */
   info->address32_hi = probed_addr32_hi;

   if (!ac_identify_chip(info, &dev_info))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   strncpy(info->marketing_name, marketing_name, sizeof(info->marketing_name) - 1);
   info->marketing_name[sizeof(info->marketing_name) - 1] = '\0';

   uint64_t gart_size = read_ioreg_gart_size(svc);

   struct drm_amdgpu_memory_info meminfo;
   memset(&meminfo, 0, sizeof(meminfo));
   meminfo.vram.total_heap_size = cfg_vram;
   meminfo.cpu_accessible_vram.total_heap_size = 256ULL * 1024ULL * 1024ULL;
   meminfo.gtt.total_heap_size = gart_size;

   ac_fill_memory_info(info, &dev_info, &meminfo);

   info->has_timeline_syncobj = true;  /* Native IOAccelMTLEvent 64-bit timeline support */
   info->has_vm_always_valid = true;   /* All live parent BOs are listed in IOAccelResourceGroup */
   info->spi_cu_en = ~0u;              /* Enable all active CUs in ac_apply_cu_en() (VS/GS/NGG/PS/Compute) */
   info->spi_cu_en_has_effect = false;

   ac_fill_hw_info(info, &dev_info);
   info->se_tile_repeat = 32u * info->max_se;

   struct amdgpu_gpu_info amdinfo;
   memset(&amdinfo, 0, sizeof(amdinfo));
   /* Validate GFX10/GFX10.3 GB_ADDR_CONFIG queried from sel 0x100 +0x0a0
    * (e.g. Navi 22 RX 6750 GRE reports 0x00000344: 16 pipes, 256B interleave,
    * max_compressed_frags=2, 8 packers). Fall back to per-generation synthesis only
    * if the kernel field is absent or outside valid GFX10 AddrLib invariants.
    */
   if (gb_addr_cfg == 0 || ((gb_addr_cfg >> 3) & 0x7u) != 0 || (gb_addr_cfg & 0x7u) > 6 ||
       (gb_addr_cfg >> 11) != 0) {
      uint32_t num_sa = max_se * max_sa_per_se;
      uint32_t num_sa_log2 = util_logbase2(MAX2(num_sa, 1u));
      uint32_t num_pipes = util_next_power_of_two(MAX2(dev_info.num_tcc_blocks, (uint32_t)num_rb));
      if (info->gfx_level >= GFX10_3) {
         uint32_t num_pkrs_log2 = (chip && chip->external_rev == 0x46u)
                                     ? num_sa_log2
                                     : (num_sa_log2 + 1u);
         uint32_t num_pipes_log2 = MAX2(num_pkrs_log2, util_logbase2(MAX2(num_pipes, 1u)));
         gb_addr_cfg = (num_pipes_log2 & 0x7u) | (0u << 3) | (1u << 6) | ((num_pkrs_log2 & 0x7u) << 8);
      } else {
         /* GFX10.1 (RDNA1 Navi 10/12/14): NUM_PKRS field is unused (0) */
         uint32_t num_pipes_log2 = util_logbase2(MAX2(num_pipes, 1u));
         gb_addr_cfg = (num_pipes_log2 & 0x7u) | (0u << 3) | (1u << 6);
      }
   }
   amdinfo.gb_addr_cfg = gb_addr_cfg;
   ac_fill_tiling_info(info, &amdinfo);

   ac_fill_feature_info(info, &dev_info);
   info->has_userptr = false;
   info->has_sparse = false;
   info->has_sparse_image_3d = false;
   info->has_sparse_image_standard_3d = false;
   info->has_sparse_unaligned_mip_size = false;
   info->has_kernelq_reg_shadowing = false;
   /* Shared macOS [00] HWChannel: GFX has no kernel context shadow restore across VMIDs;
    * never emit PKT3_CLEAR_STATE so we do not wipe WindowServer/Metal persistent registers.
    */
   info->has_clear_state = false;
   info->kernel_has_modifiers = false;

   ac_fill_bug_info(info);
   ac_fill_tess_info(info);
   ac_fill_compiler_info(info, &dev_info, cache_compat);

   info->discardable_allows_big_page = false;
   info->scratch_wavesize_granularity_shift = 10;
   info->scratch_wavesize_granularity = 1024;
   const unsigned max_waves_per_tg = 32;
   info->max_scratch_waves =
      MAX2(32 * info->max_good_cu_per_sa * info->max_sa_per_se * info->num_se, max_waves_per_tg);
   info->has_scratch_base_registers = false;
   info->max_gflops = 128 * info->num_cu * info->max_gpu_freq_mhz / 1000;
   info->memory_bandwidth_gbps = DIV_ROUND_UP(info->memory_freq_mhz_effective * info->memory_bus_width / 8, 1000);
   info->pcie_gen = dev_info.pcie_gen;
   info->pcie_num_lanes = dev_info.pcie_num_lanes;
   info->pcie_bandwidth_mbps = (uint32_t)(info->pcie_num_lanes * 1.970 * 1024);
   info->instr_prefetch_distance = 3;

   info->max_submitted_ibs[AMD_IP_GFX] = 192;
   info->max_submitted_ibs[AMD_IP_COMPUTE] = 124;
   info->max_submitted_ibs[AMD_IP_SDMA] = 50;

   ws_info->fence_sync_type = radv_ioaccel_fence_sync_type;
   ws_info->syncobj_sync_type = radv_ioaccel_sync_type;
   ws_info->global_priority_mask = BITFIELD_BIT(RADEON_CTX_PRIORITY_MEDIUM);

   const char *info_log = getenv("ACCELVK_INFO_LOG");
   if (info_log && info_log[0] == '1') {
      fprintf(stderr,
              "radv-ioaccel: probed %s [pci=0x%04x rev=0x%02x ext_rev=0x%02x gfx=%u.%u sdma=%u.%u] "
              "bus=%u:%02x:%02x.%u fw(me=%u mec=%u pfp=%u sdma=%u) "
              "se=%u sa=%u cu=%u (reported=%u) tcc=%u rb=%u gb_addr_cfg=0x%08x addr32_hi=0x%08x vram=%lluMiB gart=%lluMiB\n",
              chip ? chip->arch_name : marketing_name, pci_id, pci_rev, dev_info.external_rev,
              gfx_maj, gfx_min, sdma_maj, sdma_min,
              info->pci.domain, info->pci.bus, info->pci.dev, info->pci.func,
              info->me_fw_version, info->mec_fw_version, info->pfp_fw_version, info->sdma_fw_version,
              info->max_se, info->max_sa_per_se,
              info->num_cu, reported_num_cu, info->num_tcc_blocks, info->max_render_backends,
              info->gb_addr_config, info->address32_hi,
              (unsigned long long)(cfg_vram / (1024ULL * 1024ULL)),
              (unsigned long long)(gart_size / (1024ULL * 1024ULL)));
   }

   return VK_SUCCESS;
}

VkResult
radv_ioaccel_winsys_query_info_idx(uint32_t gpu_index, bool cache_compat,
                                   struct radeon_winsys_info *ws_info)
{
   memset(ws_info, 0, sizeof(*ws_info));

   radv_ioaccel_api_t api;
   if (!radv_ioaccel_api_load(&api))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   const struct radv_ioaccel_backend_ops *backend = NULL;
   io_service_t svc = open_amd_ioaccelerator_service(gpu_index, &backend);
   if (!svc || !backend) {
      if (svc)
         IOObjectRelease(svc);
      radv_ioaccel_api_unload(&api);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   CFTypeRef dev = api.dev_create(svc);
   if (!dev) {
      IOObjectRelease(svc);
      radv_ioaccel_api_unload(&api);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   VkResult res = backend->query_hw_info(&api, svc, dev, cache_compat, ws_info);

   CFRelease(dev);
   IOObjectRelease(svc);
   radv_ioaccel_api_unload(&api);
   return res;
}

VkResult
radv_ioaccel_winsys_query_info(bool cache_compat, struct radeon_winsys_info *ws_info)
{
   return radv_ioaccel_winsys_query_info_idx(0u, cache_compat, ws_info);
}

IOReturn
radv_ioaccel_mtlevent_create(struct radv_ioaccel_winsys *ws, radv_ioaccel_mtlevent_t *out_ev)
{
   memset(out_ev, 0, sizeof(*out_ev));
   uint64_t options = 0;
   size_t out_sz = sizeof(*out_ev);
   io_connect_t conn = ws->api.sh_connect(ws->shared);
   return IOConnectCallStructMethod(conn, 13u, &options, sizeof(options), out_ev, &out_sz);
}

IOReturn
radv_ioaccel_mtlevent_destroy(struct radv_ioaccel_winsys *ws, const radv_ioaccel_mtlevent_t *ev)
{
   io_connect_t conn = ws->api.sh_connect(ws->shared);
   uint64_t scalar = ev->event_name;
   return IOConnectCallScalarMethod(conn, 14u, &scalar, 1u, NULL, NULL);
}

bool
radv_ioaccel_mtlevent_acquire(struct radv_ioaccel_winsys *ws,
                              radv_ioaccel_mtlevent_t *out_ev,
                              uint64_t *out_last_val)
{
   pthread_mutex_lock(&ws->mtlevent_pool_mtx);
   if (ws->mtlevent_pool_count > 0) {
      radv_ioaccel_mtlevent_pool_entry_t e = ws->mtlevent_pool[ws->mtlevent_pool_head];
      ws->mtlevent_pool_head = (ws->mtlevent_pool_head + 1u) % RADV_IOACCEL_MTLEVENT_POOL_MAX;
      ws->mtlevent_pool_count--;
      pthread_mutex_unlock(&ws->mtlevent_pool_mtx);
      *out_ev = e.ev;
      *out_last_val = e.last_val;
      return true;
   }
   pthread_mutex_unlock(&ws->mtlevent_pool_mtx);

   if (radv_ioaccel_mtlevent_create(ws, out_ev) == kIOReturnSuccess) {
      *out_last_val = 0;
      return true;
   }
   return false;
}

void
radv_ioaccel_mtlevent_release(struct radv_ioaccel_winsys *ws,
                              const radv_ioaccel_mtlevent_t *ev,
                              uint64_t last_val)
{
   if (!ws || !ev || ev->event_name == 0)
      return;

   if (!atomic_load_explicit(&ws->device_lost, memory_order_acquire) &&
       last_val < (UINT64_MAX - 1024ULL)) {
      pthread_mutex_lock(&ws->mtlevent_pool_mtx);
      if (ws->mtlevent_pool_count < RADV_IOACCEL_MTLEVENT_POOL_MAX) {
         uint32_t tail = (ws->mtlevent_pool_head + ws->mtlevent_pool_count) % RADV_IOACCEL_MTLEVENT_POOL_MAX;
         ws->mtlevent_pool[tail].ev = *ev;
         ws->mtlevent_pool[tail].last_val = last_val;
         ws->mtlevent_pool_count++;
         pthread_mutex_unlock(&ws->mtlevent_pool_mtx);
         return;
      }
      pthread_mutex_unlock(&ws->mtlevent_pool_mtx);
   }

   radv_ioaccel_mtlevent_destroy(ws, ev);
}

/* Buffer management */

static void radv_ioaccel_bo_cache_purge(struct radv_ioaccel_winsys *ws);
static void radv_ioaccel_slab_cache_purge(struct radv_ioaccel_winsys *ws);
static bool radv_ioaccel_bo_wait_for_idle(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo);
static void radv_ioaccel_reap_deferred_bos(struct radv_ioaccel_winsys *ws, bool force_all);

uint64_t
radv_ioaccel_submit_seq_begin(struct radv_ioaccel_winsys *ws,
                              struct radv_ioaccel_submit_payload *payload)
{
   pthread_mutex_lock(&ws->retire_mtx);
   uint64_t seq = atomic_load_explicit(&ws->submit_seq, memory_order_relaxed) + 1u;
   payload->submit_seq = seq;
   list_addtail(&payload->inflight_link, &ws->inflight_payloads);
   list_addtail(&payload->inflight_ip_link, &ws->inflight_payloads_ip[payload->ip]);
   atomic_store_explicit(&ws->submit_seq, seq, memory_order_release);
   pthread_mutex_unlock(&ws->retire_mtx);
   return seq;
}

void
radv_ioaccel_submit_seq_complete(struct radv_ioaccel_winsys *ws,
                                 struct radv_ioaccel_submit_payload *payload)
{
   pthread_mutex_lock(&ws->retire_mtx);
   enum amd_ip_type ip = payload->ip;
   uint64_t cur_submit_seq = atomic_load_explicit(&ws->submit_seq, memory_order_relaxed);
   list_del(&payload->inflight_link);
   list_del(&payload->inflight_ip_link);
   uint64_t safe_seq = list_is_empty(&ws->inflight_payloads)
                          ? cur_submit_seq
                          : (list_first_entry(&ws->inflight_payloads,
                                              struct radv_ioaccel_submit_payload,
                                              inflight_link)->submit_seq - 1u);
   atomic_store_explicit(&ws->completed_seq, safe_seq, memory_order_release);
   uint64_t safe_ip_seq = list_is_empty(&ws->inflight_payloads_ip[ip])
                             ? cur_submit_seq
                             : (list_first_entry(&ws->inflight_payloads_ip[ip],
                                                 struct radv_ioaccel_submit_payload,
                                                 inflight_ip_link)->submit_seq - 1u);
   atomic_store_explicit(&ws->completed_seq_ip[ip], safe_ip_seq, memory_order_release);
   pthread_mutex_unlock(&ws->retire_mtx);
}

static inline void
bo_account_move_to_cache(struct radv_ioaccel_winsys *ws, const struct radv_ioaccel_bo *bo)
{
   struct radv_ioaccel_gpu_budget_cache *bc = budget_cache_for_gpu(ws->gpu_index);
   if (bo->is_vram) {
      atomic_fetch_sub(&ws->allocated_vram, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_vram, bo->alloc_size);
      atomic_fetch_add(&ws->cached_vram, bo->alloc_size);
   } else if (bo->is_vram_vis) {
      atomic_fetch_sub(&ws->allocated_vram_vis, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_vram_vis, bo->alloc_size);
      atomic_fetch_add(&ws->cached_vram_vis, bo->alloc_size);
   } else {
      atomic_fetch_sub(&ws->allocated_gtt, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_gtt, bo->alloc_size);
      atomic_fetch_add(&ws->cached_gtt, bo->alloc_size);
   }
}

static inline void
bo_account_move_from_cache(struct radv_ioaccel_winsys *ws, const struct radv_ioaccel_bo *bo)
{
   struct radv_ioaccel_gpu_budget_cache *bc = budget_cache_for_gpu(ws->gpu_index);
   if (bo->is_vram) {
      atomic_fetch_sub(&ws->cached_vram, bo->alloc_size);
      atomic_fetch_add(&ws->allocated_vram, bo->alloc_size);
      atomic_fetch_add(&bc->proc_vram, bo->alloc_size);
   } else if (bo->is_vram_vis) {
      atomic_fetch_sub(&ws->cached_vram_vis, bo->alloc_size);
      atomic_fetch_add(&ws->allocated_vram_vis, bo->alloc_size);
      atomic_fetch_add(&bc->proc_vram_vis, bo->alloc_size);
   } else {
      atomic_fetch_sub(&ws->cached_gtt, bo->alloc_size);
      atomic_fetch_add(&ws->allocated_gtt, bo->alloc_size);
      atomic_fetch_add(&bc->proc_gtt, bo->alloc_size);
   }
}

static inline bool
bo_cache_classify(uint64_t alloc_size, uint64_t align_req, uint64_t address,
                  bool is_vram, bool is_vram_vis, bool is_32bit, bool use_wc,
                  enum radeon_bo_flag flags,
                  uint8_t *out_class, uint8_t *out_bucket, uint64_t *out_bucket_size)
{
   /* Medium/large 64-bit VRAM BOs are served by segregated slab pools with zero idle
    * caching; never retain idle VRAM BOs in bo_cache to protect 12 GiB VRAM headroom.
    */
   if (address != 0 || is_vram || is_32bit || is_vram_vis)
      return false;
   if (flags & (RADEON_FLAG_REPLAYABLE | RADEON_FLAG_IMPLICIT_SYNC))
      return false;
   if (alloc_size <= RADV_IOACCEL_SLAB_MAX_ALLOC || alloc_size > RADV_IOACCEL_BO_CACHE_MAX_SIZE)
      return false;
   if (align_req > RADV_IOACCEL_SLAB_MAX_ALIGN)
      return false;

   uint8_t b = 0;
   uint64_t bsz = 512ULL * 1024ULL;
   while (bsz < alloc_size && b + 1u < RADV_IOACCEL_BO_CACHE_NUM_SIZES) {
      bsz <<= 1;
      b++;
   }
   if (bsz < alloc_size)
      return false;

   *out_class = use_wc ? RADV_IOACCEL_BO_CACHE_GTT_WC : RADV_IOACCEL_BO_CACHE_GTT_WB;
   *out_bucket = b;
   *out_bucket_size = bsz;
   return true;
}

struct radv_ioaccel_slab_pool_cfg {
   uint64_t slab_size;
   uint64_t min_alloc;
   uint64_t max_alloc;
   uint32_t max_cached;
   enum radeon_bo_domain parent_domain;
   enum radeon_bo_flag parent_flags;
};

static const struct radv_ioaccel_slab_pool_cfg kSlabPoolCfg[RADV_IOACCEL_SLAB_NUM_POOLS] = {
   [RADV_IOACCEL_SLAB_CS_IB] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_GTT_WB] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_GTT_WC] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_GTT_WC,
   },
   [RADV_IOACCEL_SLAB_GTT_32] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT,
   },
   [RADV_IOACCEL_SLAB_GTT_32_WC] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT | RADEON_FLAG_GTT_WC,
   },
   [RADV_IOACCEL_SLAB_VRAM_64] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_NO_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_VRAM_32] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_NO_CPU_ACCESS | RADEON_FLAG_32BIT,
   },
   [RADV_IOACCEL_SLAB_VRAM_VIS] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS,
      .max_cached = 1u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_GTT_WC_MED] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT_MED,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_GTT_WC,
   },
   [RADV_IOACCEL_SLAB_GTT_WB_MED] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_GTT_WB_MED,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_VRAM_64_MED] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT_MED,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_NO_CPU_ACCESS,
   },
   [RADV_IOACCEL_SLAB_GTT_32_WC_MED] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT_MED,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_GTT,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT | RADEON_FLAG_GTT_WC,
   },
   [RADV_IOACCEL_SLAB_VRAM_32_MED] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_32BIT_MED,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_NO_CPU_ACCESS | RADEON_FLAG_32BIT,
   },
   [RADV_IOACCEL_SLAB_VRAM_VIS_32] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_VVIS_32,
      .min_alloc = 4096ULL,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS32,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT,
   },
   [RADV_IOACCEL_SLAB_VRAM_64_LARGE] = {
      .slab_size = RADV_IOACCEL_SLAB_SIZE_64BIT_LARGE,
      .min_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_MED,
      .max_alloc = RADV_IOACCEL_SLAB_MAX_ALLOC_VRAM_LG,
      .max_cached = 0u,
      .parent_domain = RADEON_DOMAIN_VRAM,
      .parent_flags = RADEON_FLAG_NO_CPU_ACCESS,
   },
};

static inline uint64_t
slab_pool_parent_size(const struct radv_ioaccel_winsys *ws, uint8_t pool_id)
{
   if (pool_id == RADV_IOACCEL_SLAB_CS_IB && ws->large_gtt_slab_enabled)
      return RADV_IOACCEL_SLAB_SIZE_CS_IB_LARGE;
   if (pool_id == RADV_IOACCEL_SLAB_GTT_32 && ws->large_slab_enabled)
      return RADV_IOACCEL_SLAB_SIZE_32BIT_MED;
   if (pool_id == RADV_IOACCEL_SLAB_GTT_WC_MED && ws->large_gtt_slab_enabled)
      return RADV_IOACCEL_SLAB_SIZE_64BIT_LARGE;
   return kSlabPoolCfg[pool_id].slab_size;
}

static inline uint64_t
slab_pool_max_alloc(const struct radv_ioaccel_winsys *ws, uint8_t pool_id)
{
   if (pool_id == RADV_IOACCEL_SLAB_CS_IB && ws->large_slab_enabled)
      return RADV_IOACCEL_SLAB_MAX_ALLOC_CS_IB;
   if (pool_id == RADV_IOACCEL_SLAB_GTT_WC_MED && ws->large_gtt_slab_enabled)
      return RADV_IOACCEL_SLAB_MAX_ALLOC_GTT_LG;
   return kSlabPoolCfg[pool_id].max_alloc;
}

static inline bool
slab_select_pool(const struct radv_ioaccel_winsys *ws, uint64_t sub_size, uint64_t sub_align,
                 uint64_t address, bool is_vram, bool is_vram_vis, bool is_32bit, bool use_wc,
                 enum radeon_bo_flag flags, unsigned priority, uint8_t *out_pool_id)
{
   if (address != 0 || (flags & (RADEON_FLAG_REPLAYABLE | RADEON_FLAG_IMPLICIT_SYNC)))
      return false;
   if (sub_align > RADV_IOACCEL_SLAB_MAX_ALIGN)
      return false;

   if (is_vram) {
      if (is_32bit) {
         if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC) {
            *out_pool_id = RADV_IOACCEL_SLAB_VRAM_32;
            return true;
         }
         if (ws->large_slab_enabled && sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_MED) {
            *out_pool_id = RADV_IOACCEL_SLAB_VRAM_32_MED;
            return true;
         }
         return false;
      }
      if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC) {
         *out_pool_id = RADV_IOACCEL_SLAB_VRAM_64;
         return true;
      }
      if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_MED) {
         *out_pool_id = RADV_IOACCEL_SLAB_VRAM_64_MED;
         return true;
      }
      if (ws->large_vram_slab_enabled && sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_VRAM_LG) {
         *out_pool_id = RADV_IOACCEL_SLAB_VRAM_64_LARGE;
         return true;
      }
      return false;
   }

   if (is_vram_vis) {
      if (is_32bit) {
         if (ws->large_slab_enabled && sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS32) {
            *out_pool_id = RADV_IOACCEL_SLAB_VRAM_VIS_32;
            return true;
         }
         return false;
      }
      if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS) {
         *out_pool_id = RADV_IOACCEL_SLAB_VRAM_VIS;
         return true;
      }
      return false;
   }

   if (is_32bit) {
      if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC) {
         *out_pool_id = use_wc ? RADV_IOACCEL_SLAB_GTT_32_WC : RADV_IOACCEL_SLAB_GTT_32;
         return true;
      }
      if (ws->large_slab_enabled && use_wc && sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_MED) {
         *out_pool_id = RADV_IOACCEL_SLAB_GTT_32_WC_MED;
         return true;
      }
      return false;
   }

   if (priority == RADV_BO_PRIORITY_CS) {
      uint64_t cs_max = ws->large_slab_enabled ? RADV_IOACCEL_SLAB_MAX_ALLOC_CS_IB
                                               : RADV_IOACCEL_SLAB_MAX_ALLOC;
      if (sub_size <= cs_max) {
         *out_pool_id = RADV_IOACCEL_SLAB_CS_IB;
         return true;
      }
      return false;
   }

   if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC) {
      *out_pool_id = use_wc ? RADV_IOACCEL_SLAB_GTT_WC : RADV_IOACCEL_SLAB_GTT_WB;
      return true;
   }
   if (use_wc) {
      uint64_t wc_max = ws->large_gtt_slab_enabled ? RADV_IOACCEL_SLAB_MAX_ALLOC_GTT_LG
                                                   : RADV_IOACCEL_SLAB_MAX_ALLOC_MED;
      if (sub_size <= wc_max) {
         *out_pool_id = RADV_IOACCEL_SLAB_GTT_WC_MED;
         return true;
      }
   } else if (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC_MED) {
      *out_pool_id = RADV_IOACCEL_SLAB_GTT_WB_MED;
      return true;
   }
   return false;
}

static void
vma_heap_free_locked(struct radv_ioaccel_winsys *ws, uint8_t heap_id, uint64_t addr, uint64_t size)
{
   if (heap_id == RADV_IOACCEL_VMA_32BIT)
      util_vma_heap_free(&ws->va_heap_32bit, addr, size);
   else if (heap_id == RADV_IOACCEL_VMA_64BIT)
      util_vma_heap_free(&ws->va_heap_64bit, addr, size);
}

static VkResult
radv_ioaccel_buffer_create_raw(struct radv_ioaccel_winsys *ws, uint64_t size, unsigned alignment,
                               enum radeon_bo_domain domain, enum radeon_bo_flag flags,
                               uint64_t address, struct radv_ioaccel_bo **out_bo)
{
   if (size == 0)
      size = 4096;
   uint64_t alloc_size = align64(size, 4096u);

   /* Pure device-local VRAM without CPU access -> Private VRAM BO (type=0x40).
    * Everything that may be CPU-mapped (CS IBs, descriptors, upload buffers,
    * host-visible storage buffers) -> Shared SysMem BO (type=0x00).
    */
   bool is_vram = (domain == RADEON_DOMAIN_VRAM) && (flags & RADEON_FLAG_NO_CPU_ACCESS) &&
                  !(flags & RADEON_FLAG_CPU_ACCESS);
   bool is_vram_vis = (domain == RADEON_DOMAIN_VRAM) && !is_vram;
   bool is_32bit = (flags & RADEON_FLAG_32BIT) != 0;
   uint64_t align_req = MAX2(util_next_power_of_two64(MAX2((uint64_t)alignment, 1ULL)), 4096ULL);

   uint64_t va_hint = address;
   uint8_t vma_heap_id = RADV_IOACCEL_VMA_NONE;
   uint64_t vma_size = 0;
   if (va_hint == 0) {
      if (is_32bit) {
         uint64_t vma_align = align_req;
         vma_size = align64(alloc_size, vma_align);
         pthread_mutex_lock(&ws->va_mtx);
         va_hint = util_vma_heap_alloc(&ws->va_heap_32bit, vma_size, vma_align);
         pthread_mutex_unlock(&ws->va_mtx);
         if (va_hint != 0)
            vma_heap_id = RADV_IOACCEL_VMA_32BIT;
      } else if (alignment > 4096u || alloc_size >= 1048576ULL) {
         uint64_t vma_align = MAX2(align_req, 65536ULL);
         vma_size = align64(alloc_size, vma_align);
         pthread_mutex_lock(&ws->va_mtx);
         va_hint = util_vma_heap_alloc(&ws->va_heap_64bit, vma_size, vma_align);
         pthread_mutex_unlock(&ws->va_mtx);
         if (va_hint != 0)
            vma_heap_id = RADV_IOACCEL_VMA_64BIT;
      }
   }

   radv_ioaccel_new_rsrc_args_t a;
   memset(&a, 0, sizeof(a));
   bool use_wc = !is_vram && (((flags & RADEON_FLAG_GTT_WC) != 0) || is_vram_vis);
   a.type = is_vram ? 0x40u : 0x00u;
   a.cache_mode = use_wc ? 0x400u : 0x00u;
   a.plane_width = 1;
   a.plane_height = 1;
   a.plane_bpe = 1;
   a.faces = 1;
   a.mipmaps = 1;
   a.usage = 1;
   a.sys_mem_size = alloc_size;
   a.sys_mem_size2 = alloc_size;
   a.amd_buf_flags = 0x1000u;

   if (is_vram) {
      a.flags = 0x2470u;
      a.vid_mem_size = alloc_size;
      a.vid_mem_size2 = alloc_size;
      a.amd_storage_cls = 0x04u;
      a.amd_vid_mem_size = alloc_size;
      a.amd_is_vram = 1u;
   } else {
      a.flags = 0x0040u;
   }

   if (va_hint != 0) {
      a.gpu_va_hint = va_hint;
      a.gpu_va_len = alloc_size;
   }

   bool fprof = radv_ioaccel_frame_prof_enabled();
   uint64_t fprof_kern_ns = 0;
   uint64_t fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
   CFTypeRef ref = ws->api.res_create(ws->shared, &a, sizeof(a));
   if (fprof)
      fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   if (!ref && use_wc) {
      /* Kernel rejected WC cache_mode 0x400; fall back to default WB 0x00 */
      a.cache_mode = 0x00u;
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (!ref && atomic_load_explicit(&ws->deferred_free_count_atomic, memory_order_acquire) > 0) {
      radv_ioaccel_reap_deferred_bos(ws, false);
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (!ref && atomic_load_explicit(&ws->deferred_free_count_atomic, memory_order_acquire) > 0) {
      radv_ioaccel_bo_wait_for_idle(&ws->base, NULL);
      radv_ioaccel_reap_deferred_bos(ws, false);
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (!ref && ws->bo_cache_count > 0) {
      /* Purge idle BO reuse cache on memory pressure and retry before failing */
      radv_ioaccel_bo_cache_purge(ws);
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (!ref) {
      /* Purge idle empty slabs on memory pressure and retry before failing */
      radv_ioaccel_slab_cache_purge(ws);
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (!ref && va_hint != 0 && address == 0) {
      /* Fallback without explicit VA hint if hint collided or was rejected */
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
         vma_heap_id = RADV_IOACCEL_VMA_NONE;
      }
      a.gpu_va_hint = 0;
      a.gpu_va_len = 0;
      fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
      if (fprof)
         fprof_kern_ns += radv_ioaccel_prof_now_ns() - fprof_t0;
   }
   if (fprof)
      radv_ioaccel_prof_record_bo_create_kern(alloc_size, fprof_kern_ns);
   if (!ref) {
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      fprintf(stderr, "radv-ioaccel: IOAccelResourceCreate failed (size=%llu is_vram=%d is_32bit=%d hint=0x%llx)\n",
              (unsigned long long)alloc_size, is_vram, is_32bit, (unsigned long long)va_hint);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   uint64_t gpu_va = ws->api.res_gpuva(ref);
   void *cpu_ptr = ws->api.res_cpu(ref);
   uint8_t *cshared = (uint8_t *)ws->api.res_cshared(ref, NULL);
   uint32_t rsrc_id = cshared ? *(const uint32_t *)(cshared + 0x100) : 0;

   if (!gpu_va || !rsrc_id || (!is_vram && !cpu_ptr)) {
      fprintf(stderr, "radv-ioaccel: invalid resource attrs va=0x%llx id=%u cpu=%p\n",
              (unsigned long long)gpu_va, rsrc_id, cpu_ptr);
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      CFRelease(ref);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   /* Guardrails: enforce 32-bit address32_hi aperture, explicit replay address, and alignment */
   uint32_t expected_hi = ws->info.address32_hi ? ws->info.address32_hi : 0x4u;
   bool bad_32bit = is_32bit && ((uint32_t)(gpu_va >> 32) != expected_hi);
   bool bad_replay = (address != 0) && (gpu_va != address);
   bool bad_align = (align_req > 4096ULL) && ((gpu_va & (align_req - 1ULL)) != 0);
   if (bad_32bit || bad_replay || bad_align) {
      fprintf(stderr,
              "radv-ioaccel: VMA guardrail rejected BO va=0x%llx (is_32bit=%d exp_hi=0x%x req_addr=0x%llx align=%llu)\n",
              (unsigned long long)gpu_va, is_32bit, expected_hi,
              (unsigned long long)address, (unsigned long long)align_req);
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      CFRelease(ref);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   struct radv_ioaccel_bo *bo = calloc(1, sizeof(*bo));
   if (!bo) {
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      CFRelease(ref);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   bo->base.va = gpu_va;
   bo->base.size = size;
   bo->base.is_local = false;
   bo->base.vram_no_cpu_access = is_vram;
   bo->base.use_global_list = true;
   bo->base.initial_domain = is_vram ? RADEON_DOMAIN_VRAM : RADEON_DOMAIN_GTT;
   bo->base.obj_id = rsrc_id;

   bo->ref = ref;
   bo->cpu_ptr = cpu_ptr;
   bo->rsrc_id = rsrc_id;
   bo->alloc_size = alloc_size;
   bo->is_vram = is_vram;
   bo->is_vram_vis = is_vram_vis;
   bo->used_wc = (a.cache_mode == 0x400u);
   bo->vma_heap_id = vma_heap_id;
   bo->vma_addr = (vma_heap_id != RADV_IOACCEL_VMA_NONE) ? va_hint : 0;
   bo->vma_size = (vma_heap_id != RADV_IOACCEL_VMA_NONE) ? vma_size : 0;

   struct radv_ioaccel_gpu_budget_cache *bc = budget_cache_for_gpu(ws->gpu_index);
   if (is_vram) {
      atomic_fetch_add(&ws->allocated_vram, alloc_size);
      atomic_fetch_add(&bc->proc_vram, alloc_size);
   } else if (is_vram_vis) {
      atomic_fetch_add(&ws->allocated_vram_vis, alloc_size);
      atomic_fetch_add(&bc->proc_vram_vis, alloc_size);
   } else {
      atomic_fetch_add(&ws->allocated_gtt, alloc_size);
      atomic_fetch_add(&bc->proc_gtt, alloc_size);
   }

   pthread_mutex_lock(&ws->bo_list_mtx);
   ws->bo_list_gen++;
   bo->bo_gen = ws->bo_list_gen;
   atomic_init(&bo->snap_idx, UINT32_MAX);
   bo->kernel_resident = false;
   list_addtail(&bo->global_link, &ws->bo_list);
   ws->bo_count++;
   atomic_store_explicit(&ws->bo_count_atomic, ws->bo_count, memory_order_relaxed);
   atomic_store_explicit(&ws->bo_list_gen_atomic, ws->bo_list_gen, memory_order_seq_cst);
   atomic_fetch_add_explicit(&ws->unsubmitted_bo_count, 1, memory_order_release);
   pthread_mutex_unlock(&ws->bo_list_mtx);

   *out_bo = bo;
   return VK_SUCCESS;
}

static void
radv_ioaccel_buffer_destroy_raw(struct radv_ioaccel_winsys *ws, struct radv_ioaccel_bo *bo)
{
   bool fprof = radv_ioaccel_frame_prof_enabled();
   uint64_t fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;

   pthread_mutex_lock(&ws->bo_list_mtx);
   list_del(&bo->global_link);
   ws->bo_count--;
   atomic_store_explicit(&ws->bo_count_atomic, ws->bo_count, memory_order_relaxed);
   ws->bo_list_gen++;
   atomic_store_explicit(&ws->bo_list_gen_atomic, ws->bo_list_gen, memory_order_seq_cst);
   bool was_resident = bo->kernel_resident;
   if (!was_resident)
      atomic_fetch_sub_explicit(&ws->unsubmitted_bo_count, 1, memory_order_relaxed);
   pthread_mutex_unlock(&ws->bo_list_mtx);

   /* RCU-style grace period: wait for any in-progress cq_submit that may have snapshotted
    * this BO's resource_id before unlink, then CFRelease outside all locks (zero dead BO pinning).
    */
   if (atomic_load_explicit(&ws->active_submits, memory_order_seq_cst) > 0) {
      pthread_rwlock_wrlock(&ws->bo_destroy_rwlock);
      pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
   }

   struct radv_ioaccel_gpu_budget_cache *bc = budget_cache_for_gpu(ws->gpu_index);
   if (bo->in_bo_cache || bo->in_slab_cache) {
      if (bo->is_vram) {
         atomic_fetch_sub(&ws->cached_vram, bo->alloc_size);
      } else if (bo->is_vram_vis) {
         atomic_fetch_sub(&ws->cached_vram_vis, bo->alloc_size);
      } else {
         atomic_fetch_sub(&ws->cached_gtt, bo->alloc_size);
      }
   } else if (bo->is_vram) {
      atomic_fetch_sub(&ws->allocated_vram, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_vram, bo->alloc_size);
   } else if (bo->is_vram_vis) {
      atomic_fetch_sub(&ws->allocated_vram_vis, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_vram_vis, bo->alloc_size);
   } else {
      atomic_fetch_sub(&ws->allocated_gtt, bo->alloc_size);
      atomic_fetch_sub(&bc->proc_gtt, bo->alloc_size);
   }

   if (bo->vma_heap_id != RADV_IOACCEL_VMA_NONE) {
      pthread_mutex_lock(&ws->va_mtx);
      vma_heap_free_locked(ws, bo->vma_heap_id, bo->vma_addr, bo->vma_size);
      pthread_mutex_unlock(&ws->va_mtx);
   }

   if (bo->ref)
      CFRelease(bo->ref);
   if (was_resident) {
      if (bo->is_vram)
         atomic_fetch_sub_explicit(&bc->proc_res_vram, bo->alloc_size, memory_order_release);
      else
         atomic_fetch_sub_explicit(&bc->proc_res_gart, bo->alloc_size, memory_order_release);
   }
   free(bo);
   if (fprof)
      radv_ioaccel_prof_record_bo_destroy_kern(radv_ioaccel_prof_now_ns() - fprof_t0);
}

static void
radv_ioaccel_bo_cache_purge(struct radv_ioaccel_winsys *ws)
{
   struct list_head to_free;
   list_inithead(&to_free);

   pthread_mutex_lock(&ws->bo_cache_mtx);
   list_for_each_entry_safe(struct radv_ioaccel_bo, bo, &ws->bo_cache_lru, cache_lru_link) {
      list_del(&bo->cache_bucket_link);
      list_del(&bo->cache_lru_link);
      list_addtail(&bo->cache_lru_link, &to_free);
   }
   ws->bo_cache_bytes = 0;
   ws->bo_cache_count = 0;
   pthread_mutex_unlock(&ws->bo_cache_mtx);

   list_for_each_entry_safe(struct radv_ioaccel_bo, bo, &to_free, cache_lru_link) {
      list_del(&bo->cache_lru_link);
      radv_ioaccel_buffer_destroy_raw(ws, bo);
   }
}

static void
radv_ioaccel_slab_cache_purge(struct radv_ioaccel_winsys *ws)
{
   struct list_head to_free;
   list_inithead(&to_free);

   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++) {
      pthread_mutex_lock(&ws->slab_mtx[p]);
      if (ws->slab_empty_count[p] == 0)
         goto unlock_pool;
      list_for_each_entry_safe(struct radv_ioaccel_slab, slab, &ws->slab_pools[p], link) {
         if (slab->active_allocs == 0) {
            list_del(&slab->link);
            if (ws->slab_pool_count[p] > 0)
               ws->slab_pool_count[p]--;
            if (ws->slab_empty_count[p] > 0)
               ws->slab_empty_count[p]--;
            list_addtail(&slab->link, &to_free);
         }
      }
unlock_pool:
      pthread_mutex_unlock(&ws->slab_mtx[p]);
   }

   list_for_each_entry_safe(struct radv_ioaccel_slab, slab, &to_free, link) {
      list_del(&slab->link);
      util_vma_heap_finish(&slab->sub_heap);
      radv_ioaccel_buffer_destroy_raw(ws, slab->parent_bo);
      free(slab);
   }
}

static VkResult
radv_ioaccel_buffer_create(struct radeon_winsys *_ws, uint64_t size, unsigned alignment,
                           enum radeon_bo_domain domain, enum radeon_bo_flag flags, unsigned priority,
                           uint64_t address, struct radeon_winsys_bo **out_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);

   radv_ioaccel_reap_deferred_bos(ws, false);

   if (size == 0)
      size = 4096;
   uint64_t alloc_size = align64(size, 4096u);
   uint64_t sub_align = MAX2(util_next_power_of_two64(MAX2((uint64_t)alignment, 1ULL)), 4096ULL);
   uint64_t sub_size = align64(alloc_size, sub_align);

   bool is_vram = (domain == RADEON_DOMAIN_VRAM) && (flags & RADEON_FLAG_NO_CPU_ACCESS) &&
                  !(flags & RADEON_FLAG_CPU_ACCESS);
   bool is_vram_vis = (domain == RADEON_DOMAIN_VRAM) && !is_vram;
   bool is_32bit = (flags & RADEON_FLAG_32BIT) != 0;
   bool use_wc = !is_vram && (((flags & RADEON_FLAG_GTT_WC) != 0) || is_vram_vis);

   uint8_t pool_id = 0;
   bool can_suballoc = slab_select_pool(ws, sub_size, sub_align, address, is_vram, is_vram_vis,
                                        is_32bit, use_wc, flags, priority, &pool_id);

   if (can_suballoc) {
      const struct radv_ioaccel_slab_pool_cfg *cfg = &kSlabPoolCfg[pool_id];
      enum radeon_bo_domain parent_domain = cfg->parent_domain;
      enum radeon_bo_flag parent_flags = cfg->parent_flags;
      uint64_t slab_size = slab_pool_parent_size(ws, pool_id);

      struct radv_ioaccel_slab *picked_slab = NULL;
      uint64_t sub_va = 0;

      pthread_mutex_lock(&ws->slab_mtx[pool_id]);
      uint32_t to_scan = ws->slab_pool_count[pool_id];
      for (uint32_t scanned = 0; scanned < to_scan && !list_is_empty(&ws->slab_pools[pool_id]); scanned++) {
         struct radv_ioaccel_slab *slab = list_first_entry(&ws->slab_pools[pool_id], struct radv_ioaccel_slab, link);
         sub_va = (slab->sub_heap.free_size >= sub_size)
                     ? util_vma_heap_alloc(&slab->sub_heap, sub_size, sub_align)
                     : 0;
         if (sub_va != 0) {
            if (slab->active_allocs == 0) {
               if (ws->slab_empty_count[pool_id] > 0)
                  ws->slab_empty_count[pool_id]--;
               if (slab->parent_bo->in_slab_cache) {
                  slab->parent_bo->in_slab_cache = false;
                  bo_account_move_from_cache(ws, slab->parent_bo);
               }
            }
            slab->active_allocs++;
            if (slab->sub_heap.free_size < cfg->min_alloc) {
               list_del(&slab->link);
               list_addtail(&slab->link, &ws->slab_pools[pool_id]);
            }
            picked_slab = slab;
            break;
         }
         /* Rotate exhausted/fragmented slab to pool tail so future lookups stay O(1) */
         list_del(&slab->link);
         list_addtail(&slab->link, &ws->slab_pools[pool_id]);
      }
      pthread_mutex_unlock(&ws->slab_mtx[pool_id]);

      if (!picked_slab) {
         struct radv_ioaccel_bo *parent_bo = NULL;
         VkResult pres = radv_ioaccel_buffer_create_raw(ws, slab_size, RADV_IOACCEL_SLAB_MAX_ALIGN,
                                                        parent_domain, parent_flags, 0, &parent_bo);
         if (pres == VK_SUCCESS && parent_bo) {
            struct radv_ioaccel_slab *slab = calloc(1, sizeof(*slab));
            if (slab) {
               slab->parent_bo = parent_bo;
               slab->slab_size = slab_size;
               slab->pool_id = pool_id;
               util_vma_heap_init(&slab->sub_heap, parent_bo->base.va, slab_size);
               slab->sub_heap.alloc_high = false;
               sub_va = util_vma_heap_alloc(&slab->sub_heap, sub_size, sub_align);
               if (sub_va != 0) {
                  slab->active_allocs = 1;
                  pthread_mutex_lock(&ws->slab_mtx[pool_id]);
                  list_add(&slab->link, &ws->slab_pools[pool_id]);
                  ws->slab_pool_count[pool_id]++;
                  pthread_mutex_unlock(&ws->slab_mtx[pool_id]);
                  picked_slab = slab;
               } else {
                  util_vma_heap_finish(&slab->sub_heap);
                  free(slab);
                  radv_ioaccel_buffer_destroy_raw(ws, parent_bo);
               }
            } else {
               radv_ioaccel_buffer_destroy_raw(ws, parent_bo);
            }
         }
      }

      if (picked_slab) {
         struct radv_ioaccel_bo *sub = calloc(1, sizeof(*sub));
         if (!sub) {
            struct radv_ioaccel_slab *slab_to_free = NULL;
            pthread_mutex_lock(&ws->slab_mtx[pool_id]);
            util_vma_heap_free(&picked_slab->sub_heap, sub_va, sub_size);
            picked_slab->active_allocs--;
            if (picked_slab->active_allocs == 0) {
               if (ws->slab_empty_count[pool_id] < cfg->max_cached) {
                  ws->slab_empty_count[pool_id]++;
                  if (!picked_slab->parent_bo->in_slab_cache) {
                     picked_slab->parent_bo->in_slab_cache = true;
                     bo_account_move_to_cache(ws, picked_slab->parent_bo);
                  }
               } else {
                  list_del(&picked_slab->link);
                  if (ws->slab_pool_count[pool_id] > 0)
                     ws->slab_pool_count[pool_id]--;
                  slab_to_free = picked_slab;
               }
            }
            pthread_mutex_unlock(&ws->slab_mtx[pool_id]);
            if (slab_to_free) {
               util_vma_heap_finish(&slab_to_free->sub_heap);
               radv_ioaccel_buffer_destroy_raw(ws, slab_to_free->parent_bo);
               free(slab_to_free);
            }
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }

         struct radv_ioaccel_bo *pbo = picked_slab->parent_bo;
         uint64_t offset = sub_va - pbo->base.va;
         sub->base.va = sub_va;
         sub->base.size = size;
         sub->base.is_local = false;
         sub->base.vram_no_cpu_access = is_vram;
         sub->base.use_global_list = true;
         sub->base.initial_domain = is_vram ? RADEON_DOMAIN_VRAM : RADEON_DOMAIN_GTT;
         sub->base.obj_id = pbo->rsrc_id;

         sub->ref = NULL;
         sub->cpu_ptr = pbo->cpu_ptr ? ((uint8_t *)pbo->cpu_ptr + offset) : NULL;
         sub->rsrc_id = pbo->rsrc_id;
         sub->alloc_size = sub_size;
         sub->is_vram = is_vram;
         sub->is_vram_vis = is_vram_vis;
         sub->vma_heap_id = RADV_IOACCEL_VMA_NONE;
         sub->parent_slab = picked_slab;
         sub->slab_sub_size = sub_size;

         *out_bo = &sub->base;
         return VK_SUCCESS;
      }
   }

   /* Power-of-two reuse bucket cache for transient (256 KiB, 4 MiB] BOs */
   uint8_t cache_cls = RADV_IOACCEL_BO_CACHE_NONE;
   uint8_t cache_bucket = 0;
   uint64_t bucket_size = 0;
   if (!can_suballoc &&
       bo_cache_classify(alloc_size, sub_align, address, is_vram, is_vram_vis, is_32bit, use_wc, flags,
                         &cache_cls, &cache_bucket, &bucket_size)) {
      struct radv_ioaccel_bo *hit = NULL;
      pthread_mutex_lock(&ws->bo_cache_mtx);
      struct list_head *bhead = &ws->bo_cache_buckets[cache_cls - 1u][cache_bucket];
      if (!list_is_empty(bhead)) {
         hit = list_first_entry(bhead, struct radv_ioaccel_bo, cache_bucket_link);
         list_del(&hit->cache_bucket_link);
         list_del(&hit->cache_lru_link);
         hit->in_bo_cache = false;
         ws->bo_cache_bytes -= hit->alloc_size;
         ws->bo_cache_count--;
      }
      pthread_mutex_unlock(&ws->bo_cache_mtx);

      if (hit) {
         bo_account_move_from_cache(ws, hit);
         hit->base.size = size;
         *out_bo = &hit->base;
         return VK_SUCCESS;
      }

      struct radv_ioaccel_bo *raw_bo = NULL;
      VkResult res = radv_ioaccel_buffer_create_raw(ws, bucket_size,
                                                    MAX2(alignment, RADV_IOACCEL_SLAB_MAX_ALIGN),
                                                    domain, flags, 0, &raw_bo);
      if (res != VK_SUCCESS)
         return res;
      raw_bo->base.size = size;
      if (cache_cls != RADV_IOACCEL_BO_CACHE_GTT_WC || raw_bo->used_wc) {
         raw_bo->cache_class = cache_cls;
         raw_bo->cache_bucket = cache_bucket;
      }
      *out_bo = &raw_bo->base;
      return VK_SUCCESS;
   }

   struct radv_ioaccel_bo *raw_bo = NULL;
   VkResult res = radv_ioaccel_buffer_create_raw(ws, size, alignment, domain, flags, address, &raw_bo);
   if (res != VK_SUCCESS)
      return res;
   *out_bo = &raw_bo->base;
   return VK_SUCCESS;
}

VkResult
radv_ioaccel_winsys_import_iosurface(struct radeon_winsys *_ws,
                                     uint32_t iosurface_id,
                                     uint64_t alloc_size,
                                     struct radeon_winsys_bo **out_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   if (!ws || !iosurface_id || !alloc_size || !out_bo)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   radv_ioaccel_new_rsrc_args_t args;
   memset(&args, 0, sizeof(args));
   args.type = 0x82u; /* IOSurface-backed linear resource */
   args.cache_mode = 0x00u;
   args.plane_width = 1;
   args.plane_height = 1;
   args.plane_bpe = 1;
   args.faces = 1;
   args.mipmaps = 1;
   args.samples = 0;
   args.usage = 1;
   args.flags = 0;
   args.client_addr = (uint64_t)iosurface_id; /* +0x40: IOSurfaceID, +0x44..+0x4f: plane 0 */
   args.amd_buf_flags = 0x1000u;

   CFTypeRef ref = ws->api.res_create(ws->shared, &args, sizeof(args));
   if (!ref) {
      fprintf(stderr, "radv-ioaccel: IOAccelResourceCreate(IOSurface id=%u size=%llu) failed\n",
              iosurface_id, (unsigned long long)alloc_size);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   uint64_t gpu_va = ws->api.res_gpuva(ref);
   uint8_t *cshared = (uint8_t *)ws->api.res_cshared(ref, NULL);
   uint32_t rsrc_id = cshared ? *(const uint32_t *)(cshared + 0x100) : 0;

   if (!gpu_va || !rsrc_id) {
      fprintf(stderr, "radv-ioaccel: imported IOSurface id=%u invalid attrs va=0x%llx rid=%u\n",
              iosurface_id, (unsigned long long)gpu_va, rsrc_id);
      CFRelease(ref);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   struct radv_ioaccel_bo *bo = calloc(1, sizeof(*bo));
   if (!bo) {
      CFRelease(ref);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   bo->base.va = gpu_va;
   bo->base.size = alloc_size;
   bo->base.is_local = false;
   bo->base.vram_no_cpu_access = false;
   bo->base.use_global_list = true;
   bo->base.initial_domain = RADEON_DOMAIN_GTT;
   bo->base.obj_id = rsrc_id;

   bo->ref = ref;
   bo->cpu_ptr = NULL;
   bo->rsrc_id = rsrc_id;
   bo->alloc_size = alloc_size;
   bo->is_vram = false;
   bo->vma_heap_id = RADV_IOACCEL_VMA_NONE;
   bo->vma_addr = 0;
   bo->vma_size = 0;

   atomic_fetch_add(&ws->allocated_gtt, alloc_size);
   atomic_fetch_add(&budget_cache_for_gpu(ws->gpu_index)->proc_gtt, alloc_size);

   pthread_mutex_lock(&ws->bo_list_mtx);
   ws->bo_list_gen++;
   bo->bo_gen = ws->bo_list_gen;
   atomic_init(&bo->snap_idx, UINT32_MAX);
   bo->kernel_resident = false;
   list_addtail(&bo->global_link, &ws->bo_list);
   ws->bo_count++;
   atomic_store_explicit(&ws->bo_count_atomic, ws->bo_count, memory_order_relaxed);
   atomic_store_explicit(&ws->bo_list_gen_atomic, ws->bo_list_gen, memory_order_seq_cst);
   atomic_fetch_add_explicit(&ws->unsubmitted_bo_count, 1, memory_order_release);
   pthread_mutex_unlock(&ws->bo_list_mtx);

   *out_bo = &bo->base;
   return VK_SUCCESS;
}

bool
radv_ioaccel_shmem_acquire(struct radv_ioaccel_winsys *ws, uint32_t min_bytes,
                           void **out_va, uint32_t *out_size, uint32_t *out_id,
                           bool *out_pool_hit)
{
   pthread_mutex_lock(&ws->shmem_pool_mtx);
   int best_idx = -1;
   uint32_t best_sz = UINT32_MAX;
   uint32_t max_acceptable = min_bytes * 2u;
   if (max_acceptable < min_bytes)
      max_acceptable = UINT32_MAX;

   for (uint32_t i = 0; i < ws->shmem_pool_count; i++) {
      uint32_t sz = ws->shmem_pool[i].size;
      if (sz >= min_bytes && sz <= max_acceptable && sz < best_sz) {
         best_sz = sz;
         best_idx = (int)i;
         if (sz == min_bytes)
            break;
      }
   }

   if (best_idx >= 0) {
      radv_ioaccel_shmem_entry_t e = ws->shmem_pool[best_idx];
      ws->shmem_pool[best_idx] = ws->shmem_pool[--ws->shmem_pool_count];
      pthread_mutex_unlock(&ws->shmem_pool_mtx);
      *out_va = e.va;
      *out_size = e.size;
      *out_id = e.id;
      if (out_pool_hit)
         *out_pool_hit = true;
      return true;
   }
   pthread_mutex_unlock(&ws->shmem_pool_mtx);

   if (out_pool_hit)
      *out_pool_hit = false;
   return ws->api.shmem_new(ws->shared, min_bytes, out_va, out_size, out_id) == kIOReturnSuccess;
}

void
radv_ioaccel_shmem_release(struct radv_ioaccel_winsys *ws, uint32_t id,
                           void *va, uint32_t size)
{
   if (!id)
      return;
   if (va && size >= 4096u && size <= 256u * 1024u) {
      pthread_mutex_lock(&ws->shmem_pool_mtx);
      if (ws->shmem_pool_count < RADV_IOACCEL_SHMEM_POOL_MAX) {
         ws->shmem_pool[ws->shmem_pool_count].id = id;
         ws->shmem_pool[ws->shmem_pool_count].va = va;
         ws->shmem_pool[ws->shmem_pool_count].size = size;
         ws->shmem_pool_count++;
         pthread_mutex_unlock(&ws->shmem_pool_mtx);
         return;
      }
      pthread_mutex_unlock(&ws->shmem_pool_mtx);
   }
   ws->api.shmem_del(ws->shared, id);
}

struct radv_ioaccel_submit_payload *
radv_ioaccel_payload_acquire(struct radv_ioaccel_winsys *ws)
{
   pthread_mutex_lock(&ws->payload_pool_mtx);
   if (ws->payload_pool_count > 0) {
      struct radv_ioaccel_submit_payload *p = ws->payload_pool[--ws->payload_pool_count];
      pthread_mutex_unlock(&ws->payload_pool_mtx);
      return p;
   }
   pthread_mutex_unlock(&ws->payload_pool_mtx);
   return calloc(1, sizeof(struct radv_ioaccel_submit_payload));
}

void
radv_ioaccel_payload_release(struct radv_ioaccel_winsys *ws, struct radv_ioaccel_submit_payload *p)
{
   if (!p)
      return;
   pthread_mutex_lock(&ws->payload_pool_mtx);
   if (ws->payload_pool_count < RADV_IOACCEL_PAYLOAD_POOL_MAX) {
      ws->payload_pool[ws->payload_pool_count++] = p;
      pthread_mutex_unlock(&ws->payload_pool_mtx);
      return;
   }
   pthread_mutex_unlock(&ws->payload_pool_mtx);
   if (p->comp_block)
      Block_release(p->comp_block);
   free(p);
}

static void
radv_ioaccel_buffer_destroy_immediate(struct radv_ioaccel_winsys *ws, struct radv_ioaccel_bo *bo)
{
   if (bo->parent_slab) {
      struct radv_ioaccel_slab *slab = bo->parent_slab;
      struct radv_ioaccel_slab *slab_to_free = NULL;
      uint8_t pool_id = slab->pool_id;
      const struct radv_ioaccel_slab_pool_cfg *cfg = &kSlabPoolCfg[pool_id];

      pthread_mutex_lock(&ws->slab_mtx[pool_id]);
      uint64_t prev_free = slab->sub_heap.free_size;
      util_vma_heap_free(&slab->sub_heap, bo->base.va, bo->slab_sub_size);
      if (slab->active_allocs > 0)
         slab->active_allocs--;
      if (slab->active_allocs == 0) {
         if (ws->slab_empty_count[pool_id] < cfg->max_cached) {
            ws->slab_empty_count[pool_id]++;
            if (!slab->parent_bo->in_slab_cache) {
               slab->parent_bo->in_slab_cache = true;
               bo_account_move_to_cache(ws, slab->parent_bo);
            }
            list_del(&slab->link);
            list_add(&slab->link, &ws->slab_pools[pool_id]);
         } else {
            list_del(&slab->link);
            if (ws->slab_pool_count[pool_id] > 0)
               ws->slab_pool_count[pool_id]--;
            slab_to_free = slab;
         }
      } else {
         uint64_t promote_thresh = MAX2(65536ULL, slab_pool_max_alloc(ws, pool_id));
         if (prev_free < promote_thresh && slab->sub_heap.free_size >= cfg->min_alloc) {
            list_del(&slab->link);
            list_add(&slab->link, &ws->slab_pools[pool_id]);
         }
      }
      pthread_mutex_unlock(&ws->slab_mtx[pool_id]);

      free(bo);
      if (slab_to_free) {
         util_vma_heap_finish(&slab_to_free->sub_heap);
         radv_ioaccel_buffer_destroy_raw(ws, slab_to_free->parent_bo);
         free(slab_to_free);
      }
      return;
   }

   if (bo->cache_class != RADV_IOACCEL_BO_CACHE_NONE &&
       !atomic_load_explicit(&ws->device_lost, memory_order_relaxed)) {
      bo_account_move_to_cache(ws, bo);

      struct list_head evict_list;
      list_inithead(&evict_list);

      pthread_mutex_lock(&ws->bo_cache_mtx);
      bo->in_bo_cache = true;
      list_add(&bo->cache_bucket_link, &ws->bo_cache_buckets[bo->cache_class - 1u][bo->cache_bucket]);
      list_add(&bo->cache_lru_link, &ws->bo_cache_lru);
      ws->bo_cache_bytes += bo->alloc_size;
      ws->bo_cache_count++;

      while ((ws->bo_cache_bytes > RADV_IOACCEL_BO_CACHE_MAX_BYTES ||
              ws->bo_cache_count > RADV_IOACCEL_BO_CACHE_MAX_COUNT) &&
             !list_is_empty(&ws->bo_cache_lru)) {
         struct radv_ioaccel_bo *victim = list_last_entry(&ws->bo_cache_lru, struct radv_ioaccel_bo, cache_lru_link);
         list_del(&victim->cache_bucket_link);
         list_del(&victim->cache_lru_link);
         ws->bo_cache_bytes -= victim->alloc_size;
         ws->bo_cache_count--;
         list_addtail(&victim->cache_lru_link, &evict_list);
      }
      pthread_mutex_unlock(&ws->bo_cache_mtx);

      list_for_each_entry_safe(struct radv_ioaccel_bo, victim, &evict_list, cache_lru_link) {
         list_del(&victim->cache_lru_link);
         radv_ioaccel_buffer_destroy_raw(ws, victim);
      }
      return;
   }

   radv_ioaccel_buffer_destroy_raw(ws, bo);
}

static void
radv_ioaccel_reap_deferred_bos(struct radv_ioaccel_winsys *ws, bool force_all)
{
   if (!force_all && atomic_load_explicit(&ws->deferred_free_count_atomic, memory_order_acquire) == 0)
      return;

   struct list_head ready;
   list_inithead(&ready);

   pthread_mutex_lock(&ws->deferred_free_mtx);
   uint64_t done_seq = atomic_load_explicit(&ws->completed_seq, memory_order_acquire);
   list_for_each_entry_safe(struct radv_ioaccel_bo, bo, &ws->deferred_free_list, deferred_link) {
      if (!force_all && bo->retire_seq > done_seq)
         break;
      list_del(&bo->deferred_link);
      if (ws->deferred_free_count > 0)
         ws->deferred_free_count--;
      if (ws->deferred_free_bytes >= bo->alloc_size)
         ws->deferred_free_bytes -= bo->alloc_size;
      else
         ws->deferred_free_bytes = 0;
      list_addtail(&bo->deferred_link, &ready);
   }
   atomic_store_explicit(&ws->deferred_free_count_atomic, ws->deferred_free_count, memory_order_release);
   pthread_mutex_unlock(&ws->deferred_free_mtx);

   list_for_each_entry_safe(struct radv_ioaccel_bo, bo, &ready, deferred_link) {
      list_del(&bo->deferred_link);
      radv_ioaccel_buffer_destroy_immediate(ws, bo);
   }
}

static void
radv_ioaccel_buffer_destroy(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   struct radv_ioaccel_bo *bo = radv_ioaccel_bo(_bo);

   radv_ioaccel_reap_deferred_bos(ws, false);

   uint64_t done_seq = atomic_load_explicit(&ws->completed_seq, memory_order_acquire);
   uint64_t sub_seq = atomic_load_explicit(&ws->submit_seq, memory_order_acquire);
   if (done_seq == sub_seq ||
       (atomic_load_explicit(&ws->device_lost, memory_order_acquire) &&
        atomic_load_explicit(&ws->global_inflight_count, memory_order_acquire) == 0)) {
      radv_ioaccel_buffer_destroy_immediate(ws, bo);
      return;
   }

   pthread_mutex_lock(&ws->deferred_free_mtx);
   sub_seq = atomic_load_explicit(&ws->submit_seq, memory_order_acquire);
   done_seq = atomic_load_explicit(&ws->completed_seq, memory_order_acquire);
   if (sub_seq <= done_seq ||
       (atomic_load_explicit(&ws->device_lost, memory_order_acquire) &&
        atomic_load_explicit(&ws->global_inflight_count, memory_order_acquire) == 0)) {
      pthread_mutex_unlock(&ws->deferred_free_mtx);
      radv_ioaccel_buffer_destroy_immediate(ws, bo);
      return;
   }
   bo->retire_seq = sub_seq;
   list_addtail(&bo->deferred_link, &ws->deferred_free_list);
   ws->deferred_free_count++;
   ws->deferred_free_bytes += bo->alloc_size;
   atomic_store_explicit(&ws->deferred_free_count_atomic, ws->deferred_free_count, memory_order_release);
   pthread_mutex_unlock(&ws->deferred_free_mtx);
}

static void *
radv_ioaccel_buffer_map(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                        bool use_fixed_addr, void *fixed_addr)
{
   (void)_ws;
   (void)use_fixed_addr;
   (void)fixed_addr;
   struct radv_ioaccel_bo *bo = radv_ioaccel_bo(_bo);
   return bo->cpu_ptr;
}

static void
radv_ioaccel_buffer_unmap(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool replace)
{
   (void)_ws;
   (void)_bo;
   (void)replace;
}

static VkResult
radv_ioaccel_buffer_make_resident(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool resident)
{
   (void)_ws;
   (void)_bo;
   (void)resident;
   /* All live BOs are automatically included in IOAccelResourceGroup lists on submission */
   return VK_SUCCESS;
}

static void
radv_ioaccel_buffer_set_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                                 struct radeon_bo_metadata *md)
{
   (void)_ws;
   (void)_bo;
   (void)md;
}

static void
radv_ioaccel_buffer_get_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                                 struct radeon_bo_metadata *md)
{
   (void)_ws;
   (void)_bo;
   memset(md, 0, sizeof(*md));
}

static VkResult
radv_ioaccel_buffer_from_ptr(struct radeon_winsys *_ws, void *pointer, uint64_t size, unsigned priority,
                             struct radeon_winsys_bo **out_bo)
{
   (void)_ws;
   (void)pointer;
   (void)size;
   (void)priority;
   (void)out_bo;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult
radv_ioaccel_buffer_from_fd(struct radeon_winsys *_ws, int fd, unsigned priority,
                            struct radeon_winsys_bo **out_bo, uint64_t *alloc_size)
{
   (void)_ws;
   (void)fd;
   (void)priority;
   (void)out_bo;
   (void)alloc_size;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static bool
radv_ioaccel_buffer_get_fd(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, int *fd)
{
   (void)_ws;
   (void)_bo;
   (void)fd;
   return false;
}

static bool
radv_ioaccel_buffer_get_flags_from_fd(struct radeon_winsys *_ws, int fd, enum radeon_bo_domain *domains,
                                      enum radeon_bo_flag *flags)
{
   (void)_ws;
   (void)fd;
   (void)domains;
   (void)flags;
   return false;
}

static VkResult
radv_ioaccel_buffer_virtual_bind(struct radeon_winsys *_ws, struct radeon_winsys_bo *parent, uint64_t offset,
                                 uint64_t size, struct radeon_winsys_bo *bo, uint64_t bo_offset)
{
   (void)_ws;
   (void)parent;
   (void)offset;
   (void)size;
   (void)bo;
   (void)bo_offset;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static bool
radv_ioaccel_bo_wait_for_idle(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   (void)_bo;

   if (atomic_load_explicit(&ws->global_inflight_count, memory_order_acquire) == 0)
      return true;

   uint64_t deadline_ns = winsys_mono_ns() + RADV_IOACCEL_WAIT_TIMEOUT_NS;
   bool ok = true;

   pthread_mutex_lock(&ws->global_inflight_mtx);
   atomic_fetch_add_explicit(&ws->global_inflight_waiters, 1, memory_order_seq_cst);
   while (atomic_load_explicit(&ws->global_inflight_count, memory_order_seq_cst) > 0) {
      uint64_t now_ns = winsys_mono_ns();
      if (now_ns >= deadline_ns) {
         fprintf(stderr, "radv-ioaccel: bo_wait_for_idle TIMEOUT (global_inflight=%llu)\n",
                 (unsigned long long)atomic_load_explicit(&ws->global_inflight_count, memory_order_relaxed));
         atomic_store_explicit(&ws->device_lost, true, memory_order_release);
         ok = false;
         break;
      }
      uint64_t rem_ns = deadline_ns - now_ns;
      struct timespec rel_ts = {
         .tv_sec = (time_t)(rem_ns / 1000000000ULL),
         .tv_nsec = (long)(rem_ns % 1000000000ULL),
      };
      int rc = pthread_cond_timedwait_relative_np(&ws->global_inflight_cond, &ws->global_inflight_mtx, &rel_ts);
      if (rc == ETIMEDOUT &&
          atomic_load_explicit(&ws->global_inflight_count, memory_order_seq_cst) > 0 &&
          winsys_mono_ns() >= deadline_ns) {
         fprintf(stderr, "radv-ioaccel: bo_wait_for_idle TIMEOUT (global_inflight=%llu)\n",
                 (unsigned long long)atomic_load_explicit(&ws->global_inflight_count, memory_order_relaxed));
         atomic_store_explicit(&ws->device_lost, true, memory_order_release);
         ok = false;
         break;
      }
   }
   atomic_fetch_sub_explicit(&ws->global_inflight_waiters, 1, memory_order_seq_cst);
   pthread_mutex_unlock(&ws->global_inflight_mtx);
   return ok;
}

/* Context management */

static bool radv_ioaccel_ctx_wait_idle(struct radeon_winsys_ctx *_ctx, enum amd_ip_type ip, int ring_index);

bool
radv_ioaccel_ctx_ensure_cq(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip)
{
   if (ip >= AMD_NUM_IP_TYPES)
      return false;
   if (atomic_load_explicit(&ctx->cq_ready[ip], memory_order_acquire))
      return true;

   struct radv_ioaccel_winsys *ws = ctx->ws;
   const char *label = (ip == AMD_IP_GFX)     ? "com.accelvk.radv.gfx"
                     : (ip == AMD_IP_COMPUTE) ? "com.accelvk.radv.compute"
                                              : "com.accelvk.radv.sdma";

   pthread_mutex_lock(&ctx->cq_init_mtx);
   if (!ctx->cq[ip]) {
      CFTypeRef cq = ws->api.cq_create(ws->shared, 2);
      if (!cq) {
         pthread_mutex_unlock(&ctx->cq_init_mtx);
         return false;
      }
      dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
         DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
      dispatch_queue_t dq = dispatch_queue_create(label, attr);
      if (!dq) {
         CFRelease(cq);
         pthread_mutex_unlock(&ctx->cq_init_mtx);
         return false;
      }
      ws->api.cq_setdq(cq, dq);
      ctx->cq[ip] = cq;
      ctx->dq[ip] = dq;
      atomic_store_explicit(&ctx->cq_ready[ip], true, memory_order_release);
   }
   pthread_mutex_unlock(&ctx->cq_init_mtx);
   return true;
}

static VkResult
radv_ioaccel_ctx_create(struct radeon_winsys *_ws, enum radeon_ctx_priority priority,
                        struct radeon_winsys_ctx **out_ctx)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   (void)priority;

   struct radv_ioaccel_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   ctx->ws = ws;
   pthread_mutex_init(&ctx->cq_init_mtx, NULL);
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      atomic_init(&ctx->cq_ready[ip], false);
      pthread_mutex_init(&ctx->inflight_mtx[ip], NULL);
      pthread_cond_init(&ctx->inflight_cond[ip], NULL);
      atomic_init(&ctx->inflight_count[ip], 0);
      atomic_init(&ctx->inflight_waiters[ip], 0);
      pthread_mutex_init(&ctx->scratch[ip].mtx, NULL);
   }

   *out_ctx = (struct radeon_winsys_ctx *)ctx;
   return VK_SUCCESS;
}

static void
radv_ioaccel_ctx_destroy(struct radeon_winsys_ctx *_ctx)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   if (!ctx)
      return;

   /* Drain all in-flight submissions before destroying ctx / mutex / cond (prevents UAF in blk_comp) */
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      if (atomic_load_explicit(&ctx->cq_ready[ip], memory_order_acquire))
         radv_ioaccel_ctx_wait_idle(_ctx, (enum amd_ip_type)ip, 0);
   }

   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      if (ctx->cq[ip])
         CFRelease(ctx->cq[ip]);
      if (ctx->dq[ip]) {
         /* Ensure the final blk_comp on this serial queue has completely returned before freeing ctx */
         dispatch_sync(ctx->dq[ip], ^{});
         dispatch_release(ctx->dq[ip]);
      }
      pthread_mutex_destroy(&ctx->scratch[ip].mtx);
      free(ctx->scratch[ip].rsrc_ids);
      free(ctx->scratch[ip].rsrc_groups);
      pthread_cond_destroy(&ctx->inflight_cond[ip]);
      pthread_mutex_destroy(&ctx->inflight_mtx[ip]);
   }
   pthread_mutex_destroy(&ctx->cq_init_mtx);
   free(ctx);
}

static bool
radv_ioaccel_ctx_wait_idle(struct radeon_winsys_ctx *_ctx, enum amd_ip_type ip, int ring_index)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   (void)ring_index;
   if (ip >= AMD_NUM_IP_TYPES)
      return true;

   if (atomic_load_explicit(&ctx->inflight_count[ip], memory_order_acquire) == 0)
      return true;

   uint64_t deadline_ns = winsys_mono_ns() + RADV_IOACCEL_WAIT_TIMEOUT_NS;
   bool ok = true;

   pthread_mutex_lock(&ctx->inflight_mtx[ip]);
   atomic_fetch_add_explicit(&ctx->inflight_waiters[ip], 1, memory_order_seq_cst);
   while (atomic_load_explicit(&ctx->inflight_count[ip], memory_order_seq_cst) > 0) {
      uint64_t now_ns = winsys_mono_ns();
      if (now_ns >= deadline_ns) {
         fprintf(stderr, "radv-ioaccel: ctx_wait_idle TIMEOUT on ip=%d (inflight=%llu)\n",
                 (int)ip, (unsigned long long)atomic_load_explicit(&ctx->inflight_count[ip], memory_order_relaxed));
         atomic_store_explicit(&ctx->ws->device_lost, true, memory_order_release);
         ok = false;
         break;
      }
      uint64_t rem_ns = deadline_ns - now_ns;
      struct timespec rel_ts = {
         .tv_sec = (time_t)(rem_ns / 1000000000ULL),
         .tv_nsec = (long)(rem_ns % 1000000000ULL),
      };
      int rc = pthread_cond_timedwait_relative_np(&ctx->inflight_cond[ip], &ctx->inflight_mtx[ip], &rel_ts);
      if (rc == ETIMEDOUT &&
          atomic_load_explicit(&ctx->inflight_count[ip], memory_order_seq_cst) > 0 &&
          winsys_mono_ns() >= deadline_ns) {
         fprintf(stderr, "radv-ioaccel: ctx_wait_idle TIMEOUT on ip=%d (inflight=%llu)\n",
                 (int)ip, (unsigned long long)atomic_load_explicit(&ctx->inflight_count[ip], memory_order_relaxed));
         atomic_store_explicit(&ctx->ws->device_lost, true, memory_order_release);
         ok = false;
         break;
      }
   }
   atomic_fetch_sub_explicit(&ctx->inflight_waiters[ip], 1, memory_order_seq_cst);
   pthread_mutex_unlock(&ctx->inflight_mtx[ip]);
   return ok;
}

static int
radv_ioaccel_ctx_set_pstate(struct radeon_winsys_ctx *_ctx, uint32_t pstate, uint64_t timeout)
{
   (void)_ctx;
   (void)pstate;
   (void)timeout;
   return 0;
}

/* Misc winsys queries */

static uint64_t
radv_ioaccel_query_value(struct radeon_winsys *_ws, enum radeon_value_id value)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   switch (value) {
   case RADEON_ALLOCATED_VRAM:
      return (uint64_t)atomic_load(&ws->allocated_vram);
   case RADEON_VRAM_USAGE: {
      struct radeon_winsys_heap_info hi;
      radv_ioaccel_winsys_query_heap_info(ws->gpu_index, &hi);
      return hi.vram_usage;
   }
   case RADEON_ALLOCATED_VRAM_VIS:
      return (uint64_t)atomic_load(&ws->allocated_vram_vis);
   case RADEON_VRAM_VIS_USAGE: {
      struct radeon_winsys_heap_info hi;
      radv_ioaccel_winsys_query_heap_info(ws->gpu_index, &hi);
      return hi.vram_vis_usage;
   }
   case RADEON_ALLOCATED_GTT:
      return (uint64_t)atomic_load(&ws->allocated_gtt);
   case RADEON_GTT_USAGE: {
      struct radeon_winsys_heap_info hi;
      radv_ioaccel_winsys_query_heap_info(ws->gpu_index, &hi);
      return hi.gtt_usage;
   }
   case RADEON_TIMESTAMP: {
      uint64_t gpu_ticks = 0;
      if (radv_ioaccel_winsys_query_cpu_gpu_times(_ws, NULL, &gpu_ticks))
         return gpu_ticks;
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec) / 10ULL;
   }
   default:
      return 0;
   }
}

static bool
radv_ioaccel_read_registers(struct radeon_winsys *_ws, unsigned reg_offset, unsigned num_registers,
                            uint32_t *out)
{
   (void)_ws;
   (void)reg_offset;
   memset(out, 0, num_registers * sizeof(uint32_t));
   return false;
}

static bool
radv_ioaccel_query_gpuvm_fault(struct radeon_winsys *_ws, struct radv_winsys_gpuvm_fault_info *fault_info)
{
   (void)_ws;
   memset(fault_info, 0, sizeof(*fault_info));
   return false;
}

static enum radeon_bo_domain
radv_ioaccel_cs_domain(const struct radeon_winsys *_ws)
{
   (void)_ws;
   return RADEON_DOMAIN_GTT;
}

static void
radv_ioaccel_dump_bo_ranges(struct radeon_winsys *_ws, FILE *file)
{
   (void)_ws;
   (void)file;
}

static void
radv_ioaccel_dump_bo_log(struct radeon_winsys *_ws, FILE *file)
{
   (void)_ws;
   (void)file;
}

static int
radv_ioaccel_get_fd(struct radeon_winsys *_ws)
{
   (void)_ws;
   return -1;
}

static struct util_sync_provider *
radv_ioaccel_get_sync_provider(struct radeon_winsys *_ws)
{
   (void)_ws;
   return NULL;
}

static int
radv_ioaccel_reserve_vmid(struct radeon_winsys *_ws)
{
   (void)_ws;
   return 0;
}

static void
radv_ioaccel_unreserve_vmid(struct radeon_winsys *_ws)
{
   (void)_ws;
}

static void
radv_ioaccel_winsys_destroy(struct radeon_winsys *_ws)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   if (!ws)
      return;

   if (radv_ioaccel_frame_prof_enabled())
      radv_ioaccel_prof_flush("winsys_destroy");

   radv_ioaccel_bo_wait_for_idle(_ws, NULL);
   radv_ioaccel_cs_fini_restore_ib(ws);
   radv_ioaccel_reap_deferred_bos(ws, true);
   radv_ioaccel_bo_cache_purge(ws);

   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++) {
      list_for_each_entry_safe(struct radv_ioaccel_slab, slab, &ws->slab_pools[p], link) {
         list_del(&slab->link);
         util_vma_heap_finish(&slab->sub_heap);
         radv_ioaccel_buffer_destroy_raw(ws, slab->parent_bo);
         free(slab);
      }
      ws->slab_empty_count[p] = 0;
   }

   pthread_mutex_lock(&ws->shmem_pool_mtx);
   for (uint32_t i = 0; i < ws->shmem_pool_count; i++) {
      if (ws->shmem_pool[i].id)
         ws->api.shmem_del(ws->shared, ws->shmem_pool[i].id);
   }
   ws->shmem_pool_count = 0;
   pthread_mutex_unlock(&ws->shmem_pool_mtx);

   pthread_mutex_lock(&ws->payload_pool_mtx);
   for (uint32_t i = 0; i < ws->payload_pool_count; i++) {
      if (ws->payload_pool[i]->comp_block)
         Block_release(ws->payload_pool[i]->comp_block);
      free(ws->payload_pool[i]);
   }
   ws->payload_pool_count = 0;
   pthread_mutex_unlock(&ws->payload_pool_mtx);

   pthread_mutex_lock(&ws->mtlevent_pool_mtx);
   for (uint32_t i = 0; i < ws->mtlevent_pool_count; i++) {
      uint32_t idx = (ws->mtlevent_pool_head + i) % RADV_IOACCEL_MTLEVENT_POOL_MAX;
      if (ws->mtlevent_pool[idx].ev.event_name != 0)
         radv_ioaccel_mtlevent_destroy(ws, &ws->mtlevent_pool[idx].ev);
   }
   ws->mtlevent_pool_head = 0;
   ws->mtlevent_pool_count = 0;
   pthread_mutex_unlock(&ws->mtlevent_pool_mtx);

   if (ws->shared)
      CFRelease(ws->shared);
   if (ws->dev)
      CFRelease(ws->dev);
   if (ws->svc)
      IOObjectRelease(ws->svc);
   radv_ioaccel_api_unload(&ws->api);

   pthread_mutex_destroy(&ws->payload_pool_mtx);
   pthread_mutex_destroy(&ws->mtlevent_pool_mtx);
   pthread_mutex_destroy(&ws->deferred_free_mtx);
   pthread_mutex_destroy(&ws->retire_mtx);
   pthread_mutex_destroy(&ws->shmem_pool_mtx);
   pthread_cond_destroy(&ws->global_inflight_cond);
   pthread_mutex_destroy(&ws->global_inflight_mtx);
   pthread_mutex_destroy(&ws->bo_cache_mtx);
   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++)
      pthread_mutex_destroy(&ws->slab_mtx[p]);
   util_vma_heap_finish(&ws->va_heap_64bit);
   util_vma_heap_finish(&ws->va_heap_32bit);
   pthread_mutex_destroy(&ws->va_mtx);
   pthread_rwlock_destroy(&ws->bo_destroy_rwlock);
   free(ws->bo_snap_ids);
   free(ws->bo_snap_groups);
   pthread_mutex_destroy(&ws->bo_list_mtx);
   free(ws);
}

VkResult
radv_ioaccel_winsys_create_idx(uint32_t gpu_index, const struct radeon_info *info,
                               struct radeon_winsys **out_ws)
{
   struct radv_ioaccel_winsys *ws = calloc(1, sizeof(*ws));
   if (!ws)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   ws->info = *info;
   ws->gpu_index = gpu_index;
   atomic_init(&ws->allocated_vram, 0);
   atomic_init(&ws->allocated_vram_vis, 0);
   atomic_init(&ws->allocated_gtt, 0);
   atomic_init(&ws->cached_vram, 0);
   atomic_init(&ws->cached_vram_vis, 0);
   atomic_init(&ws->cached_gtt, 0);
   atomic_init(&ws->device_lost, false);
   pthread_mutex_init(&ws->bo_list_mtx, NULL);
   list_inithead(&ws->bo_list);
   atomic_init(&ws->bo_count_atomic, 0);
   atomic_init(&ws->unsubmitted_bo_count, 0);
   ws->bo_list_gen = 1;
   atomic_init(&ws->bo_list_gen_atomic, 1);
   ws->bo_snap_gen = 0;
   pthread_rwlock_init(&ws->bo_destroy_rwlock, NULL);
   atomic_init(&ws->active_submits, 0);
   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++) {
      pthread_mutex_init(&ws->slab_mtx[p], NULL);
      list_inithead(&ws->slab_pools[p]);
   }
   const char *no_large_slab = getenv("ACCELVK_NO_LARGE_SLAB");
   ws->large_slab_enabled = !(no_large_slab && no_large_slab[0] == '1');
   ws->large_vram_slab_enabled =
      ws->large_slab_enabled && (ws->info.vram_size_kb >= 6u * 1024u * 1024u);
   ws->large_gtt_slab_enabled =
      ws->large_slab_enabled && (ws->info.gart_size_kb >= 4u * 1024u * 1024u);
   pthread_mutex_init(&ws->bo_cache_mtx, NULL);
   list_inithead(&ws->bo_cache_lru);
   for (unsigned c = 0; c < RADV_IOACCEL_BO_CACHE_NUM_CLASSES; c++) {
      for (unsigned b = 0; b < RADV_IOACCEL_BO_CACHE_NUM_SIZES; b++)
         list_inithead(&ws->bo_cache_buckets[c][b]);
   }
   pthread_mutex_init(&ws->va_mtx, NULL);

   /* Derive 32-bit and 64-bit VMA apertures dynamically from probed info->address32_hi
    * (e.g. address32_hi=0x4 -> 32-bit [0x4_80000000, +2 GiB), 64-bit [0x8_00000000, +96 GiB)).
    */
   uint64_t addr32_base = (((uint64_t)(ws->info.address32_hi ? ws->info.address32_hi : 0x4u)) << 32) +
                          0x80000000ULL;
   uint64_t addr64_base = MAX2(0x0000000800000000ULL,
                               (((uint64_t)(ws->info.address32_hi ? ws->info.address32_hi : 0x4u) + 4ULL) << 32));
   util_vma_heap_init(&ws->va_heap_32bit, addr32_base, 0x7FFF0000ULL);
   ws->va_heap_32bit.alloc_high = false;
   util_vma_heap_init(&ws->va_heap_64bit, addr64_base, 0x1800000000ULL);
   ws->va_heap_64bit.alloc_high = false;
   pthread_mutex_init(&ws->global_inflight_mtx, NULL);
   pthread_cond_init(&ws->global_inflight_cond, NULL);
   atomic_init(&ws->global_inflight_count, 0);
   atomic_init(&ws->global_inflight_waiters, 0);
   pthread_mutex_init(&ws->shmem_pool_mtx, NULL);
   pthread_mutex_init(&ws->payload_pool_mtx, NULL);
   pthread_mutex_init(&ws->mtlevent_pool_mtx, NULL);
   pthread_mutex_init(&ws->retire_mtx, NULL);
   list_inithead(&ws->inflight_payloads);
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      list_inithead(&ws->inflight_payloads_ip[ip]);
      atomic_init(&ws->completed_seq_ip[ip], 0);
   }
   atomic_init(&ws->submit_seq, 0);
   atomic_init(&ws->completed_seq, 0);
   pthread_mutex_init(&ws->deferred_free_mtx, NULL);
   list_inithead(&ws->deferred_free_list);
   atomic_init(&ws->deferred_free_count_atomic, 0);

   if (!radv_ioaccel_api_load(&ws->api))
      goto fail;

   ws->svc = open_amd_ioaccelerator_service(gpu_index, &ws->backend);
   if (!ws->svc || !ws->backend || !ws->backend->supported)
      goto fail;

   ws->dev = ws->api.dev_create(ws->svc);
   if (!ws->dev)
      goto fail;

   ws->shared = ws->api.sh_create(ws->dev);
   if (!ws->shared)
      goto fail;

   ws->base.destroy = radv_ioaccel_winsys_destroy;
   ws->base.query_value = radv_ioaccel_query_value;
   ws->base.read_registers = radv_ioaccel_read_registers;
   ws->base.query_gpuvm_fault = radv_ioaccel_query_gpuvm_fault;
   ws->base.buffer_create = radv_ioaccel_buffer_create;
   ws->base.buffer_destroy = radv_ioaccel_buffer_destroy;
   ws->base.buffer_map = radv_ioaccel_buffer_map;
   ws->base.buffer_unmap = radv_ioaccel_buffer_unmap;
   ws->base.buffer_from_ptr = radv_ioaccel_buffer_from_ptr;
   ws->base.buffer_from_fd = radv_ioaccel_buffer_from_fd;
   ws->base.buffer_get_fd = radv_ioaccel_buffer_get_fd;
   ws->base.buffer_get_flags_from_fd = radv_ioaccel_buffer_get_flags_from_fd;
   ws->base.buffer_set_metadata = radv_ioaccel_buffer_set_metadata;
   ws->base.buffer_get_metadata = radv_ioaccel_buffer_get_metadata;
   ws->base.buffer_virtual_bind = radv_ioaccel_buffer_virtual_bind;
   ws->base.buffer_make_resident = radv_ioaccel_buffer_make_resident;
   ws->base.all_bos_resident = true;
   {
      const char *full_flush_env = getenv("ACCELVK_FULL_PREAMBLE_FLUSH");
      const bool force_full_flush = (full_flush_env && full_flush_env[0] == '1');
      /* On AMDRadeonX6000.kext (GFX10/10.3 RDNA1+RDNA2), AMDSWScheduler::advance enforces every
       * KCMD_WAIT_EVENT as a hard EOP barrier (waiting for producer post-IB RELEASE_MEM
       * CACHE_FLUSH_AND_INV_TS_EVENT + GLV/GL1/GL2 WB+INV before queuing the consumer IB),
       * so RADV initial_preamble_cs (keeping full ICACHE/SMEM/VMEM/GL1/GL2/GLM invalidation)
       * does not need redundant VS/PS/CS_PARTIAL_FLUSH stalls unless ACCELVK_FULL_PREAMBLE_FLUSH=1.
       */
      if (!force_full_flush && ws->backend->drv_family == RADV_IOACCEL_DRV_X6000) {
         ws->base.wait_sync_guarantees_eop = true;
      }
   }
   ws->base.ctx_create = radv_ioaccel_ctx_create;
   ws->base.ctx_destroy = radv_ioaccel_ctx_destroy;
   ws->base.ctx_wait_idle = radv_ioaccel_ctx_wait_idle;
   ws->base.ctx_set_pstate = radv_ioaccel_ctx_set_pstate;
   ws->base.cs_domain = radv_ioaccel_cs_domain;
   ws->base.dump_bo_ranges = radv_ioaccel_dump_bo_ranges;
   ws->base.dump_bo_log = radv_ioaccel_dump_bo_log;
   ws->base.bo_wait_for_idle = radv_ioaccel_bo_wait_for_idle;
   ws->base.get_fd = radv_ioaccel_get_fd;
   ws->base.get_sync_provider = radv_ioaccel_get_sync_provider;
   ws->base.reserve_vmid = radv_ioaccel_reserve_vmid;
   ws->base.unreserve_vmid = radv_ioaccel_unreserve_vmid;

   radv_ioaccel_cs_init_functions(ws);
   if (ws->backend->init_restore_ib)
      ws->backend->init_restore_ib(ws);

   *out_ws = &ws->base;
   return VK_SUCCESS;

fail:
   radv_ioaccel_winsys_destroy(&ws->base);
   return VK_ERROR_INITIALIZATION_FAILED;
}

VkResult
radv_ioaccel_winsys_create(const struct radeon_info *info, struct radeon_winsys **out_ws)
{
   return radv_ioaccel_winsys_create_idx(0u, info, out_ws);
}

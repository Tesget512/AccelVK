/*
 * AccelVK Clean-Room IOAccelerator vk_sync Implementation (macOS x86_64)
 *
 * Binary vk_sync backed by pthread_mutex/cond (CPU wait/signal) + lazy
 * IOAccelMTLEvent (sel=13/14) for GPU-to-GPU cross-queue ordering.
 * Mesa's vk_sync_timeline automatically wraps this for timeline semaphores.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "radv_ioaccel_winsys.h"

#include <errno.h>
#include <stdlib.h>
#include <time.h>

#include "util/os_time.h"
#include "vk_device.h"

static struct radv_ioaccel_sync_state *
sync_state_alloc(bool is_timeline, uint64_t initial_value)
{
   struct radv_ioaccel_sync_state *st = calloc(1, sizeof(*st));
   if (!st)
      return NULL;

   atomic_init(&st->refcount, 1);
   pthread_mutex_init(&st->mtx, NULL);
   pthread_cond_init(&st->cond, NULL);
   list_inithead(&st->waiter_list);
   st->waiter_count = 0;
   st->pending_waiter_count = 0;
   atomic_init(&st->ws, NULL);
   atomic_init(&st->has_ev_ready, false);
   st->is_timeline = is_timeline;
   if (is_timeline) {
      st->value = initial_value;
      st->pending_value = initial_value;
      atomic_init(&st->fast_value, initial_value);
      atomic_init(&st->fast_pending_value, initial_value);
      atomic_init(&st->fast_signaled, false);
      atomic_init(&st->fast_pending, false);
   } else {
      st->signaled = (initial_value != 0);
      atomic_init(&st->fast_signaled, initial_value != 0);
      atomic_init(&st->fast_pending, false);
      atomic_init(&st->fast_value, 0);
      atomic_init(&st->fast_pending_value, 0);
   }
   return st;
}

static VkResult radv_ioaccel_sync_init(struct vk_device *device, struct vk_sync *base, uint64_t initial_value);

struct radv_ioaccel_sync_state *
radv_ioaccel_sync_get_state_ref(struct vk_sync *base)
{
   if (!base || !base->type || base->type->init != radv_ioaccel_sync_init)
      return NULL;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync_state *st = s->state;
   if (st)
      atomic_fetch_add(&st->refcount, 1);
   return st;
}

void
radv_ioaccel_sync_state_unref(struct radv_ioaccel_sync_state *st)
{
   if (!st)
      return;
   if (atomic_fetch_sub(&st->refcount, 1) == 1) {
      struct radv_ioaccel_winsys *ws = atomic_load_explicit(&st->ws, memory_order_acquire);
      if (st->has_ev && ws)
         radv_ioaccel_mtlevent_release(ws, &st->ev, st->ev_val);
      pthread_cond_destroy(&st->cond);
      pthread_mutex_destroy(&st->mtx);
      free(st);
   }
}

static inline bool
sync_is_ready_locked(const struct radv_ioaccel_sync_state *st, uint64_t wait_value,
                     enum vk_sync_wait_flags wait_flags)
{
   bool pending_ok = (wait_flags & VK_SYNC_WAIT_PENDING) != 0;
   if (st->is_timeline) {
      if (wait_value == 0)
         return true;
      return pending_ok ? (st->pending_value >= wait_value) : (st->value >= wait_value);
   }
   return pending_ok ? (st->signaled || st->ev_pending) : st->signaled;
}

/* Wake waiters only when at least one waiter's target condition is now satisfied.
 * Eliminates spurious __psynch_cvbroad syscalls from mark_pending (when no waiter uses
 * VK_SYNC_WAIT_PENDING) and from intermediate timeline increments below every waiter target.
 */
static inline void
sync_wake_locked(struct radv_ioaccel_sync_state *st, bool only_pending_changed)
{
   if (st->waiter_count == 0)
      return;
   if (only_pending_changed && st->pending_waiter_count == 0)
      return;

   bool any_ready = false;
   list_for_each_entry(struct radv_ioaccel_sync_waiter, w, &st->waiter_list, link) {
      if (only_pending_changed && !w->pending_ok)
         continue;
      if (sync_is_ready_locked(st, w->wait_value, w->pending_ok ? VK_SYNC_WAIT_PENDING : 0)) {
         any_ready = true;
         break;
      }
   }
   if (!any_ready)
      return;

   if (st->waiter_count == 1)
      pthread_cond_signal(&st->cond);
   else
      pthread_cond_broadcast(&st->cond);
}

void
radv_ioaccel_sync_state_signal_cpu(struct radv_ioaccel_sync_state *st, uint64_t value)
{
   pthread_mutex_lock(&st->mtx);
   if (st->is_timeline) {
      if (value > st->value) {
         st->value = value;
         atomic_store_explicit(&st->fast_value, st->value, memory_order_release);
      }
      if (value > st->pending_value) {
         st->pending_value = value;
         atomic_store_explicit(&st->fast_pending_value, st->pending_value, memory_order_release);
      }
   } else {
      st->gen++;
      st->signaled = true;
      st->ev_pending = false;
      atomic_store_explicit(&st->fast_signaled, true, memory_order_release);
      atomic_store_explicit(&st->fast_pending, false, memory_order_release);
   }
   sync_wake_locked(st, false);
   pthread_mutex_unlock(&st->mtx);
}

void
radv_ioaccel_sync_state_mark_pending(struct radv_ioaccel_sync_state *st, uint64_t target_gen_or_val)
{
   pthread_mutex_lock(&st->mtx);
   if (st->is_timeline) {
      if (target_gen_or_val > st->pending_value) {
         st->pending_value = target_gen_or_val;
         atomic_store_explicit(&st->fast_pending_value, st->pending_value, memory_order_release);
         sync_wake_locked(st, true);
      }
   } else {
      if (st->gen == target_gen_or_val && !st->signaled) {
         st->ev_pending = true;
         atomic_store_explicit(&st->fast_pending, true, memory_order_release);
         sync_wake_locked(st, true);
      }
   }
   pthread_mutex_unlock(&st->mtx);
}

void
radv_ioaccel_sync_state_signal_gpu_complete(struct radv_ioaccel_sync_state *st, uint64_t target_gen_or_val)
{
   pthread_mutex_lock(&st->mtx);
   if (st->is_timeline) {
      if (target_gen_or_val > st->value) {
         st->value = target_gen_or_val;
         atomic_store_explicit(&st->fast_value, st->value, memory_order_release);
         if (st->value > st->pending_value) {
            st->pending_value = st->value;
            atomic_store_explicit(&st->fast_pending_value, st->pending_value, memory_order_release);
         }
         sync_wake_locked(st, false);
      }
   } else {
      if (st->gen == target_gen_or_val) {
         st->signaled = true;
         st->ev_pending = false;
         atomic_store_explicit(&st->fast_signaled, true, memory_order_release);
         atomic_store_explicit(&st->fast_pending, false, memory_order_release);
         sync_wake_locked(st, false);
      }
   }
   pthread_mutex_unlock(&st->mtx);
}

bool
radv_ioaccel_sync_state_ensure_event(struct radv_ioaccel_sync_state *st, struct radv_ioaccel_winsys *ws)
{
   if (atomic_load_explicit(&st->has_ev_ready, memory_order_acquire))
      return true;
   if (!ws)
      return false;

   /* Acquire/create kernel MTLEvent outside st->mtx so ioctl never stalls concurrent waiters */
   radv_ioaccel_mtlevent_t ev;
   uint64_t ev_val = 0;
   if (!radv_ioaccel_mtlevent_acquire(ws, &ev, &ev_val))
      return false;

   bool destroy_dup = false;
   pthread_mutex_lock(&st->mtx);
   if (!st->has_ev) {
      st->ev = ev;
      st->ev_val = ev_val;
      atomic_store_explicit(&st->ws, ws, memory_order_release);
      st->has_ev = true;
      atomic_store_explicit(&st->has_ev_ready, true, memory_order_release);
   } else {
      destroy_dup = true;
   }
   bool ok = st->has_ev;
   pthread_mutex_unlock(&st->mtx);
   if (destroy_dup)
      radv_ioaccel_mtlevent_release(ws, &ev, ev_val);
   return ok;
}

static VkResult
radv_ioaccel_sync_init(struct vk_device *device, struct vk_sync *base, uint64_t initial_value)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   bool is_timeline = (base->flags & VK_SYNC_IS_TIMELINE) != 0;
   s->state = sync_state_alloc(is_timeline, initial_value);
   return s->state ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void
radv_ioaccel_sync_finish(struct vk_device *device, struct vk_sync *base)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   radv_ioaccel_sync_state_unref(s->state);
   s->state = NULL;
}

static VkResult
radv_ioaccel_sync_signal(struct vk_device *device, struct vk_sync *base, uint64_t value)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   radv_ioaccel_sync_state_signal_cpu(s->state, value);
   return VK_SUCCESS;
}

static VkResult
radv_ioaccel_sync_get_value(struct vk_device *device, struct vk_sync *base, uint64_t *value)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync_state *st = s->state;
   if (st->is_timeline)
      *value = atomic_load_explicit(&st->fast_value, memory_order_acquire);
   else
      *value = atomic_load_explicit(&st->fast_signaled, memory_order_acquire) ? 1u : 0u;
   return VK_SUCCESS;
}

static VkResult
radv_ioaccel_sync_reset(struct vk_device *device, struct vk_sync *base)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   pthread_mutex_lock(&s->state->mtx);
   s->state->gen++;
   s->state->signaled = false;
   s->state->ev_pending = false;
   atomic_store_explicit(&s->state->fast_signaled, false, memory_order_release);
   atomic_store_explicit(&s->state->fast_pending, false, memory_order_release);
   pthread_mutex_unlock(&s->state->mtx);
   return VK_SUCCESS;
}

static VkResult
radv_ioaccel_sync_move(struct vk_device *device, struct vk_sync *dst_base, struct vk_sync *src_base)
{
   (void)device;
   struct radv_ioaccel_sync *dst = container_of(dst_base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync *src = container_of(src_base, struct radv_ioaccel_sync, base);

   struct radv_ioaccel_sync_state *fresh = sync_state_alloc(false, 0);
   if (!fresh)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   radv_ioaccel_sync_state_unref(dst->state);
   dst->state = src->state;
   src->state = fresh;
   return VK_SUCCESS;
}

static inline bool
sync_is_ready_atomic(const struct radv_ioaccel_sync_state *st, uint64_t wait_value,
                     enum vk_sync_wait_flags wait_flags)
{
   bool pending_ok = (wait_flags & VK_SYNC_WAIT_PENDING) != 0;
   if (st->is_timeline) {
      if (wait_value == 0)
         return true;
      uint64_t cur = pending_ok ? atomic_load_explicit(&st->fast_pending_value, memory_order_acquire)
                                : atomic_load_explicit(&st->fast_value, memory_order_acquire);
      return cur >= wait_value;
   }
   if (atomic_load_explicit(&st->fast_signaled, memory_order_acquire))
      return true;
   return pending_ok && atomic_load_explicit(&st->fast_pending, memory_order_acquire);
}

static VkResult
radv_ioaccel_sync_wait(struct vk_device *device, struct vk_sync *base, uint64_t wait_value,
                       enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync_state *st = s->state;

   /* Lock-free fast path for already-signaled syncs and timeout=0 polls */
   if (sync_is_ready_atomic(st, wait_value, wait_flags))
      return VK_SUCCESS;
   if (abs_timeout_ns == 0) {
      struct radv_ioaccel_winsys *ws = atomic_load_explicit(&st->ws, memory_order_acquire);
      if (ws && atomic_load_explicit(&ws->device_lost, memory_order_acquire))
         return VK_ERROR_DEVICE_LOST;
      return VK_TIMEOUT;
   }

   pthread_mutex_lock(&st->mtx);
   if (sync_is_ready_locked(st, wait_value, wait_flags)) {
      pthread_mutex_unlock(&st->mtx);
      return VK_SUCCESS;
   }

   struct radv_ioaccel_winsys *ws_check = atomic_load_explicit(&st->ws, memory_order_acquire);
   if (ws_check && atomic_load_explicit(&ws_check->device_lost, memory_order_acquire)) {
      pthread_mutex_unlock(&st->mtx);
      return VK_ERROR_DEVICE_LOST;
   }

   bool pending_ok = (wait_flags & VK_SYNC_WAIT_PENDING) != 0;
   struct radv_ioaccel_sync_waiter waiter = {
      .wait_value = wait_value,
      .pending_ok = pending_ok,
   };
   list_addtail(&waiter.link, &st->waiter_list);
   st->waiter_count++;
   if (pending_ok)
      st->pending_waiter_count++;
   bool fprof = radv_ioaccel_frame_prof_enabled() && !radv_ioaccel_prof_in_wsi_blit_wait();
   uint64_t fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
   VkResult res = VK_SUCCESS;

   /* Mesa passes abs_timeout_ns on os_time_get_nano() (CLOCK_MONOTONIC) clock;
    * wait with monotonic relative timeout (immune to CLOCK_REALTIME wall-clock jumps).
    */
   while (!sync_is_ready_locked(st, wait_value, wait_flags)) {
      struct radv_ioaccel_winsys *ws_cur = atomic_load_explicit(&st->ws, memory_order_acquire);
      if (ws_cur && atomic_load_explicit(&ws_cur->device_lost, memory_order_acquire)) {
         res = VK_ERROR_DEVICE_LOST;
         break;
      }
      uint64_t rel_ns;
      if (abs_timeout_ns == UINT64_MAX) {
         rel_ns = RADV_IOACCEL_WAIT_TIMEOUT_NS;
      } else {
         int64_t now_ns = os_time_get_nano();
         if ((uint64_t)now_ns >= abs_timeout_ns) {
            res = VK_TIMEOUT;
            break;
         }
         rel_ns = abs_timeout_ns - (uint64_t)now_ns;
         if (rel_ns > RADV_IOACCEL_WAIT_TIMEOUT_NS)
            rel_ns = RADV_IOACCEL_WAIT_TIMEOUT_NS;
      }

      struct timespec rel_ts = {
         .tv_sec = (time_t)(rel_ns / 1000000000ULL),
         .tv_nsec = (long)(rel_ns % 1000000000ULL),
      };

      int rc = pthread_cond_timedwait_relative_np(&st->cond, &st->mtx, &rel_ts);
      if (rc == ETIMEDOUT && !sync_is_ready_locked(st, wait_value, wait_flags)) {
         if (abs_timeout_ns != UINT64_MAX && (uint64_t)os_time_get_nano() >= abs_timeout_ns) {
            res = VK_TIMEOUT;
            break;
         }
         /* For infinite waits (e.g. vkd3d-proton timeline fence workers), continue waiting. */
      }
   }

   list_del(&waiter.link);
   st->waiter_count--;
   if (pending_ok)
      st->pending_waiter_count--;
   pthread_mutex_unlock(&st->mtx);
   if (fprof)
      radv_ioaccel_prof_record_sync_wait(radv_ioaccel_prof_now_ns() - fprof_t0);
   return res;
}

/* CPU-only binary sync type selected for VkFence and vkQueueWaitIdle.
 * Omitting VK_SYNC_FEATURE_GPU_WAIT prevents VkFence signals from allocating or emitting
 * kernel IOAccelMTLEvent KCMD_SIGNAL_EVENT commands on submit; completion is delivered
 * deterministically via the IOAccelCommandQueue notify_2 completion block (blk_comp).
 * VkSemaphore (binary and timeline) requires VK_SYNC_FEATURE_GPU_WAIT and therefore
 * continues to select radv_ioaccel_sync_type below.
 */
const struct vk_sync_type radv_ioaccel_fence_sync_type = {
   .size = sizeof(struct radv_ioaccel_sync),
   .features = VK_SYNC_FEATURE_BINARY |
               VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL |
               VK_SYNC_FEATURE_WAIT_PENDING,
   .init = radv_ioaccel_sync_init,
   .finish = radv_ioaccel_sync_finish,
   .signal = radv_ioaccel_sync_signal,
   .reset = radv_ioaccel_sync_reset,
   .move = radv_ioaccel_sync_move,
   .wait = radv_ioaccel_sync_wait,
};

const struct vk_sync_type radv_ioaccel_sync_type = {
   .size = sizeof(struct radv_ioaccel_sync),
   .features = VK_SYNC_FEATURE_BINARY |
               VK_SYNC_FEATURE_TIMELINE |
               VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_GPU_MULTI_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL |
               VK_SYNC_FEATURE_WAIT_PENDING,
   .init = radv_ioaccel_sync_init,
   .finish = radv_ioaccel_sync_finish,
   .signal = radv_ioaccel_sync_signal,
   .get_value = radv_ioaccel_sync_get_value,
   .reset = radv_ioaccel_sync_reset,
   .move = radv_ioaccel_sync_move,
   .wait = radv_ioaccel_sync_wait,
};

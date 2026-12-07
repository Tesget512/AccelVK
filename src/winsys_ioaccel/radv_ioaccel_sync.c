/*
 * AccelVK Clean-Room IOAccelerator vk_sync Implementation (macOS x86_64)
 *
 * Binary vk_sync backed by pthread_mutex/cond (CPU wait/signal) + lazy
 * IOAccelMTLEvent (sel=13/14) for GPU-to-GPU cross-queue ordering.
 * Mesa's vk_sync_timeline automatically wraps this for timeline semaphores.
 *
 * SPDX-License-Identifier: MIT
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
   st->is_timeline = is_timeline;
   st->last_sig_ip = -1;
   if (is_timeline) {
      st->value = initial_value;
      st->flushed_pending_value = initial_value;
      st->pending_value = initial_value;
   } else {
      st->signaled = (initial_value != 0);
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
      if (st->has_ev && st->ws)
         radv_ioaccel_mtlevent_destroy(st->ws, &st->ev);
      pthread_cond_destroy(&st->cond);
      pthread_mutex_destroy(&st->mtx);
      free(st);
   }
}

void
radv_ioaccel_sync_state_signal_cpu(struct radv_ioaccel_sync_state *st, uint64_t value)
{
   pthread_mutex_lock(&st->mtx);
   if (st->is_timeline) {
      if (value > st->value)
         st->value = value;
      if (value > st->flushed_pending_value)
         st->flushed_pending_value = value;
      if (value > st->pending_value)
         st->pending_value = value;
   } else {
      st->gen++;
      st->signaled = true;
      st->ev_pending = false;
   }
   pthread_cond_broadcast(&st->cond);
   pthread_mutex_unlock(&st->mtx);
}

void
radv_ioaccel_sync_state_mark_pending(struct radv_ioaccel_sync_state *st, uint64_t target_gen_or_val)
{
   pthread_mutex_lock(&st->mtx);
   if (st->is_timeline) {
      if (target_gen_or_val > st->pending_value) {
         st->pending_value = target_gen_or_val;
         pthread_cond_broadcast(&st->cond);
      }
   } else {
      if (st->gen == target_gen_or_val && !st->signaled) {
         st->ev_pending = true;
         pthread_cond_broadcast(&st->cond);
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
         if (st->value > st->flushed_pending_value)
            st->flushed_pending_value = st->value;
         if (st->value > st->pending_value)
            st->pending_value = st->value;
         pthread_cond_broadcast(&st->cond);
      }
   } else {
      if (st->gen == target_gen_or_val) {
         st->signaled = true;
         st->ev_pending = false;
         pthread_cond_broadcast(&st->cond);
      }
   }
   pthread_mutex_unlock(&st->mtx);
}

bool
radv_ioaccel_sync_state_ensure_event(struct radv_ioaccel_sync_state *st, struct radv_ioaccel_winsys *ws)
{
   pthread_mutex_lock(&st->mtx);
   if (!st->has_ev && ws) {
      if (radv_ioaccel_mtlevent_create(ws, &st->ev) == kIOReturnSuccess) {
         st->ws = ws;
         st->has_ev = true;
      }
   }
   bool ok = st->has_ev;
   pthread_mutex_unlock(&st->mtx);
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
   pthread_mutex_lock(&st->mtx);
   bool need_flush = st->is_timeline
                        ? (st->deferred_unflushed > 0 && st->flushed_pending_value <= st->value)
                        : (st->deferred_unflushed > 0 && !st->signaled);
   if (need_flush && st->ws) {
      struct radv_ioaccel_winsys *ws = st->ws;
      pthread_mutex_unlock(&st->mtx);
      radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_CPU_WAIT);
      pthread_mutex_lock(&st->mtx);
   }
   *value = st->is_timeline ? st->value : (st->signaled ? 1u : 0u);
   pthread_mutex_unlock(&st->mtx);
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

static VkResult
radv_ioaccel_sync_wait(struct vk_device *device, struct vk_sync *base, uint64_t wait_value,
                       enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   (void)device;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync_state *st = s->state;

   pthread_mutex_lock(&st->mtx);
   if (sync_is_ready_locked(st, wait_value, wait_flags)) {
      pthread_mutex_unlock(&st->mtx);
      return VK_SUCCESS;
   }

   /* Flush deferred same-queue batches ONLY if the specific wait target is still buffered
    * (timeline wait_value > flushed_pending_value, or unsignaled deferred binary sync).
    * Waiting on an already-flushed older frame's timeline point will NOT break the current
    * frame's coalescing batch!
    */
   bool need_flush = st->is_timeline
                        ? (st->deferred_unflushed > 0 && wait_value > st->flushed_pending_value)
                        : (st->deferred_unflushed > 0 && !st->signaled);
   if (!(wait_flags & VK_SYNC_WAIT_PENDING) && need_flush && st->ws) {
      struct radv_ioaccel_winsys *ws = st->ws;
      pthread_mutex_unlock(&st->mtx);
      radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_CPU_WAIT);
      pthread_mutex_lock(&st->mtx);
      if (sync_is_ready_locked(st, wait_value, wait_flags)) {
         pthread_mutex_unlock(&st->mtx);
         return VK_SUCCESS;
      }
   }

   if (abs_timeout_ns == 0) {
      pthread_mutex_unlock(&st->mtx);
      return VK_TIMEOUT;
   }

   /* Mesa passes abs_timeout_ns on os_time_get_nano() (CLOCK_MONOTONIC) clock;
    * convert remaining delta to CLOCK_REALTIME for pthread_cond_timedwait.
    */
   while (!sync_is_ready_locked(st, wait_value, wait_flags)) {
      int64_t now_ns = os_time_get_nano();
      uint64_t rel_ns;
      if (abs_timeout_ns == UINT64_MAX) {
         rel_ns = RADV_IOACCEL_WAIT_TIMEOUT_NS;
      } else if ((uint64_t)now_ns >= abs_timeout_ns) {
         pthread_mutex_unlock(&st->mtx);
         return VK_TIMEOUT;
      } else {
         rel_ns = abs_timeout_ns - (uint64_t)now_ns;
         if (rel_ns > RADV_IOACCEL_WAIT_TIMEOUT_NS)
            rel_ns = RADV_IOACCEL_WAIT_TIMEOUT_NS;
      }

      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      uint64_t total_ns = (uint64_t)ts.tv_nsec + rel_ns;
      ts.tv_sec += (time_t)(total_ns / 1000000000ULL);
      ts.tv_nsec = (long)(total_ns % 1000000000ULL);

      int rc = pthread_cond_timedwait(&st->cond, &st->mtx, &ts);
      if (rc == ETIMEDOUT && !sync_is_ready_locked(st, wait_value, wait_flags)) {
         if (abs_timeout_ns != UINT64_MAX && (uint64_t)os_time_get_nano() >= abs_timeout_ns) {
            pthread_mutex_unlock(&st->mtx);
            return VK_TIMEOUT;
         }
         /* For infinite waits (e.g. vkd3d-proton timeline fence workers), continue waiting. */
      }
   }

   pthread_mutex_unlock(&st->mtx);
   return VK_SUCCESS;
}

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

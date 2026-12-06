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
sync_state_alloc(bool signaled)
{
   struct radv_ioaccel_sync_state *st = calloc(1, sizeof(*st));
   if (!st)
      return NULL;

   atomic_init(&st->refcount, 1);
   pthread_mutex_init(&st->mtx, NULL);
   pthread_cond_init(&st->cond, NULL);
   st->signaled = signaled;
   return st;
}

struct radv_ioaccel_sync_state *
radv_ioaccel_sync_get_state_ref(struct vk_sync *base)
{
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
radv_ioaccel_sync_state_signal_cpu(struct radv_ioaccel_sync_state *st)
{
   pthread_mutex_lock(&st->mtx);
   st->gen++;
   st->signaled = true;
   st->ev_pending = false;
   pthread_cond_broadcast(&st->cond);
   pthread_mutex_unlock(&st->mtx);
}

void
radv_ioaccel_sync_state_signal_gpu_complete(struct radv_ioaccel_sync_state *st, uint64_t target_gen)
{
   pthread_mutex_lock(&st->mtx);
   if (st->gen == target_gen) {
      st->signaled = true;
      st->ev_pending = false;
      pthread_cond_broadcast(&st->cond);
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
   s->state = sync_state_alloc(initial_value != 0);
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
   (void)value;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   radv_ioaccel_sync_state_signal_cpu(s->state);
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

   struct radv_ioaccel_sync_state *fresh = sync_state_alloc(false);
   if (!fresh)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   radv_ioaccel_sync_state_unref(dst->state);
   dst->state = src->state;
   src->state = fresh;
   return VK_SUCCESS;
}

static VkResult
radv_ioaccel_sync_wait(struct vk_device *device, struct vk_sync *base, uint64_t wait_value,
                       enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   (void)device;
   (void)wait_value;
   (void)wait_flags;
   struct radv_ioaccel_sync *s = container_of(base, struct radv_ioaccel_sync, base);
   struct radv_ioaccel_sync_state *st = s->state;

   pthread_mutex_lock(&st->mtx);
   if (st->signaled) {
      pthread_mutex_unlock(&st->mtx);
      return VK_SUCCESS;
   }

   if (abs_timeout_ns == 0) {
      pthread_mutex_unlock(&st->mtx);
      return VK_TIMEOUT;
   }

   /* Mesa passes abs_timeout_ns on os_time_get_nano() (CLOCK_MONOTONIC) clock;
    * convert remaining delta to CLOCK_REALTIME for pthread_cond_timedwait.
    */
   while (!st->signaled) {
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
      if (rc == ETIMEDOUT && !st->signaled) {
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
               VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_GPU_MULTI_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL,
   .init = radv_ioaccel_sync_init,
   .finish = radv_ioaccel_sync_finish,
   .signal = radv_ioaccel_sync_signal,
   .reset = radv_ioaccel_sync_reset,
   .move = radv_ioaccel_sync_move,
   .wait = radv_ioaccel_sync_wait,
};

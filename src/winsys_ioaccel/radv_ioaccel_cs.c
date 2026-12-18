/*
 * AccelVK Clean-Room IOAccelerator Command Stream & Submission (macOS x86_64)
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "radv_ioaccel_winsys.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RADV_IOACCEL_MAX_GFX_INFLIGHT       64u
#define RADV_IOACCEL_MIN_GFX_INFLIGHT       12u
#define RADV_IOACCEL_MAX_GFX_INFLIGHT_CLAMP 128u

#include "ac_cmdbuf_cp.h"
#include "sid.h"
#include "util/u_math.h"
#include "util/u_memory.h"

static uint32_t g_max_gfx_inflight = RADV_IOACCEL_MAX_GFX_INFLIGHT;

static void
init_max_gfx_inflight_once(void)
{
   const char *env = getenv("RADV_IOACCEL_MAX_GFX_INFLIGHT");
   if (!env || env[0] == '\0')
      return;
   char *end = NULL;
   errno = 0;
   long val = strtol(env, &end, 10);
   if (end == env || (end && *end != '\0'))
      return;
   if (errno == ERANGE)
      val = (val < 0) ? (long)RADV_IOACCEL_MIN_GFX_INFLIGHT : (long)RADV_IOACCEL_MAX_GFX_INFLIGHT_CLAMP;
   if (val < (long)RADV_IOACCEL_MIN_GFX_INFLIGHT)
      val = (long)RADV_IOACCEL_MIN_GFX_INFLIGHT;
   else if (val > (long)RADV_IOACCEL_MAX_GFX_INFLIGHT_CLAMP)
      val = (long)RADV_IOACCEL_MAX_GFX_INFLIGHT_CLAMP;
   g_max_gfx_inflight = (uint32_t)val;
}

uint32_t
radv_ioaccel_get_max_gfx_inflight(void)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;
   pthread_once(&once, init_max_gfx_inflight_once);
   return g_max_gfx_inflight;
}

#define RADV_IOACCEL_INLINE_CS_IBS 2u

struct radv_ioaccel_ib {
   struct radv_ioaccel_bo *bo; /* owned by CS if owned == true */
   void *cpu_ptr;              /* cached bo->cpu_ptr to avoid cold BO chase on reset/chain */
   uint64_t va;
   uint32_t cdw;
   uint32_t max_dw;            /* cached (bo->alloc_size / 4) - 16 */
   bool owned;
   bool chained_from_prev;     /* GPU jumps here via CHAIN=1 from previous IB */
   bool has_chain_slot;        /* last 4 DWs reserved as PKT3(PKT3_NOP, 2, 0) chain slot */
};

struct radv_ioaccel_cs {
   struct ac_cmdbuf base;
   struct radv_ioaccel_winsys *ws;
   enum amd_ip_type hw_ip;
   bool is_secondary;
   bool chain_ib;
   struct radv_ioaccel_cs *chained_to;
   VkResult status;

   struct radv_ioaccel_bo *ib_buffer;
   struct radv_ioaccel_ib *ib_buffers;
   struct radv_ioaccel_ib inline_ibs[RADV_IOACCEL_INLINE_CS_IBS];
   unsigned num_ib_buffers;
   unsigned max_num_ib_buffers;

   uint32_t *last_cp_dma_header;
   atomic_uint_fast64_t last_submit_seq;
};

static inline struct radv_ioaccel_cs *
radv_ioaccel_cs(struct ac_cmdbuf *base)
{
   return (struct radv_ioaccel_cs *)base;
}

static uint32_t
ip_to_ioaccel_channel(enum amd_ip_type ip)
{
   switch (ip) {
   case AMD_IP_GFX:
      return RADV_IOACCEL_CHANNEL_GFX;
   case AMD_IP_COMPUTE:
      return RADV_IOACCEL_CHANNEL_COMPUTE;
   case AMD_IP_SDMA:
      return RADV_IOACCEL_CHANNEL_SDMA0;
   default:
      return RADV_IOACCEL_CHANNEL_GFX;
   }
}

static void
cs_add_ib_entry(struct radv_ioaccel_cs *cs, struct radv_ioaccel_bo *bo, bool owned,
                bool chained_from_prev, bool has_chain_slot, uint64_t va, uint32_t cdw,
                void *cpu_ptr, uint32_t max_dw)
{
   if (cs->num_ib_buffers == cs->max_num_ib_buffers) {
      unsigned new_max = MAX2(4u, cs->max_num_ib_buffers * 2u);
      struct radv_ioaccel_ib *arr;
      if (cs->ib_buffers == cs->inline_ibs) {
         arr = malloc(new_max * sizeof(*arr));
         if (arr && cs->num_ib_buffers > 0)
            memcpy(arr, cs->inline_ibs, cs->num_ib_buffers * sizeof(*arr));
      } else {
         arr = realloc(cs->ib_buffers, new_max * sizeof(*arr));
      }
      if (!arr) {
         cs->status = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }
      cs->ib_buffers = arr;
      cs->max_num_ib_buffers = new_max;
   }
   cs->ib_buffers[cs->num_ib_buffers].bo = bo;
   cs->ib_buffers[cs->num_ib_buffers].cpu_ptr = cpu_ptr;
   cs->ib_buffers[cs->num_ib_buffers].va = va;
   cs->ib_buffers[cs->num_ib_buffers].cdw = cdw;
   cs->ib_buffers[cs->num_ib_buffers].max_dw = max_dw;
   cs->ib_buffers[cs->num_ib_buffers].owned = owned;
   cs->ib_buffers[cs->num_ib_buffers].chained_from_prev = chained_from_prev;
   cs->ib_buffers[cs->num_ib_buffers].has_chain_slot = has_chain_slot;
   cs->num_ib_buffers++;
}

static inline void
cs_patch_chain(struct radv_ioaccel_ib *src_ib, uint64_t next_va, uint32_t next_cdw, bool pre_en)
{
   uint32_t *buf = (uint32_t *)src_ib->cpu_ptr;
   buf[src_ib->cdw - 4] = PKT3(PKT3_INDIRECT_BUFFER, 2, 0);
   buf[src_ib->cdw - 3] = (uint32_t)(next_va & 0xFFFFFFFFu);
   buf[src_ib->cdw - 2] = (uint32_t)(next_va >> 32);
   buf[src_ib->cdw - 1] = (1u << 20) /* CHAIN */ | (1u << 23) /* VALID */ |
                          (pre_en ? (1u << 21) : 0u) | (next_cdw & 0xFFFFFu);
}

static inline void
cs_clear_chain(struct radv_ioaccel_ib *src_ib)
{
   uint32_t *buf = (uint32_t *)src_ib->cpu_ptr;
   buf[src_ib->cdw - 4] = PKT3(PKT3_NOP, 2, 0);
   buf[src_ib->cdw - 3] = 0u;
   buf[src_ib->cdw - 2] = 0u;
   buf[src_ib->cdw - 1] = 0u;
}

static VkResult
cs_alloc_new_ib(struct radv_ioaccel_cs *cs, uint32_t ib_size_bytes)
{
   struct radeon_winsys *ws = &cs->ws->base;
   uint32_t ib_align = MAX2(cs->ws->info.ip[cs->hw_ip].ib_alignment, 256u);
   ib_size_bytes = align(ib_size_bytes, 4096u);

   struct radeon_winsys_bo *bo = NULL;
   VkResult res = ws->buffer_create(ws, ib_size_bytes, ib_align, RADEON_DOMAIN_GTT,
                                    RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING,
                                    RADV_BO_PRIORITY_CS, 0, &bo);
   if (res != VK_SUCCESS)
      return res;

   struct radv_ioaccel_bo *ibo = radv_ioaccel_bo(bo);
   cs->ib_buffer = ibo;
   cs->base.buf = (uint32_t *)ibo->cpu_ptr;
   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->base.max_dw = (uint32_t)(ib_size_bytes / 4u) - 16u;
   cs->last_cp_dma_header = NULL;
   return VK_SUCCESS;
}

static void
cs_emit_nops(struct radv_ioaccel_cs *cs, unsigned num_dw)
{
   if (num_dw == 0)
      return;

   if (cs->hw_ip == AMD_IP_GFX || cs->hw_ip == AMD_IP_COMPUTE) {
      if (num_dw == 1) {
         cs->base.buf[cs->base.cdw++] = PKT3_NOP_PAD; /* 0xFFFF1000 */
      } else {
         cs->base.buf[cs->base.cdw++] = PKT3(PKT3_NOP, num_dw - 2, 0);
         for (unsigned i = 1; i < num_dw; i++)
            cs->base.buf[cs->base.cdw++] = 0u;
      }
   } else {
      for (unsigned i = 0; i < num_dw; i++)
         cs->base.buf[cs->base.cdw++] = SDMA_NOP_PAD; /* 0x00000000 */
   }
}

static void
radv_ioaccel_cs_pad(struct ac_cmdbuf *_cs, unsigned leave_dw_space)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   uint32_t pad_mask = cs->ws->info.ip[cs->hw_ip].ib_pad_dw_mask;
   if (pad_mask < 0xf)
      pad_mask = 0xf; /* 64-byte alignment */

   uint32_t unaligned = (cs->base.cdw + leave_dw_space) & pad_mask;
   if (unaligned) {
      cs_emit_nops(cs, pad_mask + 1u - unaligned);
   } else if (cs->base.cdw == 0 && leave_dw_space == 0) {
      cs_emit_nops(cs, pad_mask + 1u);
   }
}

static struct ac_cmdbuf *
radv_ioaccel_cs_create(struct radeon_winsys *_ws, enum amd_ip_type ip_type, bool is_secondary)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   struct radv_ioaccel_cs *cs = calloc(1, sizeof(*cs));
   if (!cs)
      return NULL;

   cs->ws = ws;
   cs->hw_ip = ip_type;
   cs->is_secondary = is_secondary;
   cs->chain_ib = !is_secondary && (ip_type == AMD_IP_GFX || ip_type == AMD_IP_COMPUTE);
   cs->chained_to = NULL;
   cs->status = VK_SUCCESS;
   cs->ib_buffers = cs->inline_ibs;
   cs->max_num_ib_buffers = RADV_IOACCEL_INLINE_CS_IBS;

   /* Initial 64 KiB IB chunk */
   if (cs_alloc_new_ib(cs, 64u * 1024u) != VK_SUCCESS) {
      free(cs);
      return NULL;
   }
   return &cs->base;
}

static void
radv_ioaccel_cs_destroy(struct ac_cmdbuf *_cs)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   if (!cs)
      return;

   if (cs->ib_buffer)
      cs->ws->base.buffer_destroy(&cs->ws->base, &cs->ib_buffer->base);

   for (unsigned i = 0; i < cs->num_ib_buffers; i++) {
      if (cs->ib_buffers[i].owned && cs->ib_buffers[i].bo)
         cs->ws->base.buffer_destroy(&cs->ws->base, &cs->ib_buffers[i].bo->base);
   }
   if (cs->ib_buffers != cs->inline_ibs)
      free(cs->ib_buffers);
   free(cs);
}

static void
radv_ioaccel_cs_reset(struct ac_cmdbuf *_cs)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);

   cs->base.cdw = 0;
   cs->base.reserved_dw = 0;
   cs->chained_to = NULL;
   cs->status = VK_SUCCESS;
   cs->last_cp_dma_header = NULL;

   uint64_t last_seq = atomic_load_explicit(&cs->last_submit_seq, memory_order_acquire);
   bool in_flight = false;
   if (last_seq != 0) {
      uint64_t done_seq = atomic_load_explicit(&cs->ws->completed_seq_ip[cs->hw_ip], memory_order_acquire);
      in_flight = (last_seq > done_seq) &&
                  !atomic_load_explicit(&cs->ws->device_lost, memory_order_acquire);
   }

   /* Fast path for the common single-IB finalized CS after GPU retirement:
    * reuse the inline IB entry directly using cached cpu_ptr/max_dw without chasing
    * the cold struct radv_ioaccel_bo cache line or running two cleanup loops.
    */
   if (!in_flight && !cs->ib_buffer && cs->num_ib_buffers == 1 &&
       cs->ib_buffers[0].owned && cs->ib_buffers[0].bo) {
      cs->ib_buffer = cs->ib_buffers[0].bo;
      cs->base.buf = (uint32_t *)cs->ib_buffers[0].cpu_ptr;
      cs->base.max_dw = cs->ib_buffers[0].max_dw;
      cs->num_ib_buffers = 0;
      if (last_seq != 0)
         atomic_store_explicit(&cs->last_submit_seq, 0, memory_order_release);
      return;
   }

   /* Keep one owned IB buffer for reuse only when previous GPU submission has retired */
   void *reused_cpu_ptr = NULL;
   uint32_t reused_max_dw = 0;
   if (!cs->ib_buffer && !in_flight) {
      for (int i = (int)cs->num_ib_buffers - 1; i >= 0; i--) {
         if (cs->ib_buffers[i].owned && cs->ib_buffers[i].bo) {
            cs->ib_buffer = cs->ib_buffers[i].bo;
            reused_cpu_ptr = cs->ib_buffers[i].cpu_ptr;
            reused_max_dw = cs->ib_buffers[i].max_dw;
            cs->ib_buffers[i].owned = false;
            cs->ib_buffers[i].bo = NULL;
            break;
         }
      }
   }

   for (unsigned i = 0; i < cs->num_ib_buffers; i++) {
      if (cs->ib_buffers[i].owned && cs->ib_buffers[i].bo)
         cs->ws->base.buffer_destroy(&cs->ws->base, &cs->ib_buffers[i].bo->base);
   }
   cs->num_ib_buffers = 0;
   if (in_flight && cs->ib_buffer) {
      cs->ws->base.buffer_destroy(&cs->ws->base, &cs->ib_buffer->base);
      cs->ib_buffer = NULL;
   }
   if (!in_flight && last_seq != 0)
      atomic_store_explicit(&cs->last_submit_seq, 0, memory_order_release);

   if (!cs->ib_buffer) {
      if (cs_alloc_new_ib(cs, 64u * 1024u) != VK_SUCCESS)
         cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   } else if (reused_cpu_ptr) {
      cs->base.buf = (uint32_t *)reused_cpu_ptr;
      cs->base.max_dw = reused_max_dw;
   } else {
      cs->base.buf = (uint32_t *)cs->ib_buffer->cpu_ptr;
      cs->base.max_dw = (uint32_t)(cs->ib_buffer->alloc_size / 4u) - 16u;
   }
}

static VkResult
radv_ioaccel_cs_finalize(struct ac_cmdbuf *_cs)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);

   if (cs->ib_buffer) {
      bool has_chain_slot = false;
      if (cs->chain_ib) {
         /* Pad leaving 4 DWs at the 64B boundary for GFX10.3 IB1 CHAIN=1 slot */
         radv_ioaccel_cs_pad(_cs, 4);
         cs_emit_nops(cs, 4);
         has_chain_slot = true;
      } else {
         radv_ioaccel_cs_pad(_cs, 0);
      }

      /* If previous owned IB in this CS has a chain slot, chain it to this new IB.
       * On shared macOS GFX ring, always set PRE_ENA (bit 21) so WindowServer can preempt long chains.
       */
      bool chained = false;
      if (cs->chain_ib && cs->num_ib_buffers > 0) {
         struct radv_ioaccel_ib *prev = &cs->ib_buffers[cs->num_ib_buffers - 1];
         if (prev->owned && prev->has_chain_slot && cs->base.cdw <= 0xFFFFFu) {
            cs_patch_chain(prev, cs->ib_buffer->base.va, cs->base.cdw, cs->hw_ip == AMD_IP_GFX);
            chained = true;
         }
      }

      cs_add_ib_entry(cs, cs->ib_buffer, true, chained, has_chain_slot,
                      cs->ib_buffer->base.va, cs->base.cdw,
                      cs->base.buf, cs->base.max_dw);
      cs->ib_buffer = NULL;
   }

   cs->chained_to = NULL;
   return cs->status;
}

static void
radv_ioaccel_cs_grow(struct ac_cmdbuf *_cs, size_t min_size)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   if (cs->status != VK_SUCCESS) {
      cs->base.cdw = 0;
      return;
   }

   radv_ioaccel_cs_finalize(_cs);

   uint64_t new_size = MAX2((uint64_t)(min_size + 32u) * 4ULL, (uint64_t)(cs->base.max_dw + 16u) * 8ULL);
   /* Keep single IB <= 2 MiB (512K DWs < 20-bit IB1 CHAIN size field) */
   new_size = MIN2(new_size, 2ULL * 1024ULL * 1024ULL);
   if (cs_alloc_new_ib(cs, (uint32_t)new_size) != VK_SUCCESS) {
      cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      cs->base.cdw = 0;
   }
}

static bool
radv_ioaccel_cs_chain(struct ac_cmdbuf *_cs, struct ac_cmdbuf *_next_cs, bool pre_en)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   struct radv_ioaccel_cs *next_cs = radv_ioaccel_cs(_next_cs);

   if (!cs->chain_ib || !next_cs->chain_ib || cs->hw_ip != next_cs->hw_ip)
      return false;
   if (cs->num_ib_buffers == 0 || next_cs->num_ib_buffers == 0)
      return false;

   struct radv_ioaccel_ib *tail = &cs->ib_buffers[cs->num_ib_buffers - 1];
   struct radv_ioaccel_ib *head = &next_cs->ib_buffers[0];
   if (!tail->owned || !tail->has_chain_slot || !head->bo || head->cdw == 0 || head->cdw > 0xFFFFFu)
      return false;

   /* Do not chain if next_cs has multiple unchained top-level IBs (e.g. from secondaries) */
   for (unsigned i = 1; i < next_cs->num_ib_buffers; i++) {
      if (!next_cs->ib_buffers[i].chained_from_prev)
         return false;
   }

   /* On macOS shared GFX ring, force PRE_ENA (bit 21) on chained IB1 links to allow preemption */
   cs_patch_chain(tail, head->va, head->cdw, pre_en || (cs->hw_ip == AMD_IP_GFX));
   cs->chained_to = next_cs;
   return true;
}

static void
radv_ioaccel_cs_unchain(struct ac_cmdbuf *_cs)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   if (!cs->chained_to || cs->num_ib_buffers == 0)
      return;

   struct radv_ioaccel_ib *tail = &cs->ib_buffers[cs->num_ib_buffers - 1];
   if (tail->owned && tail->has_chain_slot)
      cs_clear_chain(tail);
   cs->chained_to = NULL;
}

static void
radv_ioaccel_cs_add_buffer(struct ac_cmdbuf *cs, struct radeon_winsys_bo *bo)
{
   (void)cs;
   (void)bo;
   /* All live winsys BOs are resident in the global BO list on submit */
}

static void
radv_ioaccel_cs_execute_secondary(struct ac_cmdbuf *_parent, struct ac_cmdbuf *_child, bool allow_ib2)
{
   (void)allow_ib2;
   struct radv_ioaccel_cs *parent = radv_ioaccel_cs(_parent);
   struct radv_ioaccel_cs *child = radv_ioaccel_cs(_child);

   /* Flush parent's current IB if non-empty, append child IBs, allocate fresh parent IB */
   if (parent->ib_buffer && parent->base.cdw > 0) {
      radv_ioaccel_cs_finalize(_parent);
      if (cs_alloc_new_ib(parent, 64u * 1024u) != VK_SUCCESS) {
         parent->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         return;
      }
   }

   for (unsigned i = 0; i < child->num_ib_buffers; i++) {
      cs_add_ib_entry(parent, child->ib_buffers[i].bo, false,
                      child->ib_buffers[i].chained_from_prev, false,
                      child->ib_buffers[i].va, child->ib_buffers[i].cdw,
                      child->ib_buffers[i].cpu_ptr, child->ib_buffers[i].max_dw);
   }
}

static void
radv_ioaccel_cs_execute_ib(struct ac_cmdbuf *_cs, struct radeon_winsys_bo *_bo,
                           const uint64_t va, const uint32_t cdw, const bool predicate)
{
   struct radv_ioaccel_cs *cs = radv_ioaccel_cs(_cs);
   const uint64_t target_va = _bo ? _bo->va : va;
   if (cs->status != VK_SUCCESS)
      return;

   ac_emit_cp_indirect_buffer(&cs->base, target_va, cdw, 0, predicate);
}

static void
radv_ioaccel_cs_set_last_cp_dma_header(struct ac_cmdbuf *_cs, uint32_t *ib_ptr)
{
   radv_ioaccel_cs(_cs)->last_cp_dma_header = ib_ptr;
}

static uint32_t *
radv_ioaccel_cs_get_last_cp_dma_header(struct ac_cmdbuf *_cs)
{
   return radv_ioaccel_cs(_cs)->last_cp_dma_header;
}

static void
radv_ioaccel_cs_dump(struct ac_cmdbuf *cs, FILE *file, const int *trace_ids, int trace_id_count,
                     enum radv_cs_dump_type type)
{
   (void)cs;
   (void)file;
   (void)trace_ids;
   (void)trace_id_count;
   (void)type;
}

static void
radv_ioaccel_cs_annotate(struct ac_cmdbuf *cs, const char *marker)
{
   (void)cs;
   (void)marker;
}

/* Submission helper: collect all IBs from preamble/main/postamble CS arrays */

struct submit_ib_desc {
   uint32_t channel_idx;
   uint64_t va;
   uint32_t cdw;
   uint32_t rsrc_id;
   struct radv_ioaccel_bo *parent_bo; /* live parent BO on ws->bo_list for O(1) snap_idx hint */
};

#define RADV_IOACCEL_INLINE_IBS   16u
#define RADV_IOACCEL_INLINE_SYNCS 8u

static bool
append_cs_list(struct ac_cmdbuf **list, unsigned count, struct submit_ib_desc **out_ibs,
               struct submit_ib_desc *stack_ibs, unsigned *out_num, unsigned *out_cap)
{
   for (unsigned i = 0; i < count; i++) {
      if (!list[i])
         continue;
      struct radv_ioaccel_cs *cs = radv_ioaccel_cs(list[i]);
      uint32_t ch = ip_to_ioaccel_channel(cs->hw_ip);
      for (unsigned j = 0; j < cs->num_ib_buffers; j++) {
         struct radv_ioaccel_ib *ib = &cs->ib_buffers[j];
         if (!ib->bo || ib->cdw == 0 || ib->chained_from_prev)
            continue;
         if (*out_num == *out_cap) {
            unsigned nc = MAX2(RADV_IOACCEL_INLINE_IBS * 2u, (*out_cap) * 2u);
            struct submit_ib_desc *n_ibs;
            if (*out_ibs == stack_ibs) {
               n_ibs = malloc(nc * sizeof(**out_ibs));
               if (n_ibs)
                  memcpy(n_ibs, stack_ibs, (*out_num) * sizeof(**out_ibs));
            } else {
               n_ibs = realloc(*out_ibs, nc * sizeof(**out_ibs));
            }
            if (!n_ibs)
               return false;
            *out_ibs = n_ibs;
            *out_cap = nc;
         }
         (*out_ibs)[*out_num].channel_idx = ch;
         (*out_ibs)[*out_num].va = ib->va;
         (*out_ibs)[*out_num].cdw = ib->cdw;
         (*out_ibs)[*out_num].rsrc_id = ib->bo->rsrc_id;
         (*out_ibs)[*out_num].parent_bo = ib->bo->parent_slab ? ib->bo->parent_slab->parent_bo : ib->bo;
         (*out_num)++;
      }
   }
   return true;
}

static const radv_ioaccel_fence_block_t kNoopSchedBlock = ^(uint64_t t1, uint64_t t2, uint32_t st) {
   (void)t1;
   (void)t2;
   (void)st;
};

static bool
cs_perf_enabled(void)
{
   static int cached = -1;
   if (cached < 0) {
      const char *e = getenv("ACCELVK_PERF_STATS");
      cached = (e && e[0] == '1') ? 1 : 0;
   }
   return cached == 1;
}

static bool
sync_ws_bo_snapshot_locked(struct radv_ioaccel_winsys *ws)
{
   if (ws->bo_snap_gen == ws->bo_list_gen)
      return true;

   uint32_t cnt = ws->bo_count;
   uint32_t num_groups = (cnt + 5u) / 6u;
   if (cnt > ws->bo_snap_cap) {
      uint32_t nc = MAX2(cnt + 128u, ws->bo_snap_cap * 2u);
      uint32_t *n_ids = realloc(ws->bo_snap_ids, nc * sizeof(uint32_t));
      if (!n_ids)
         return false;
      ws->bo_snap_ids = n_ids;
      ws->bo_snap_cap = nc;
   }
   if (num_groups > ws->bo_snap_group_cap) {
      uint32_t ngc = MAX2(num_groups + 32u, ws->bo_snap_group_cap * 2u);
      radv_ioaccel_rsrc_group_t *n_grps = realloc(ws->bo_snap_groups, ngc * sizeof(*n_grps));
      if (!n_grps)
         return false;
      ws->bo_snap_groups = n_grps;
      ws->bo_snap_group_cap = ngc;
   }

   uint32_t idx = 0;
   uint32_t g = 0, slot = 0;
   bool perf = cs_perf_enabled();
   uint32_t hist_vram_le4m = 0, hist_vram_gt4m = 0, hist_vvis = 0, hist_gtt_le4m = 0, hist_gtt_gt4m = 0;
   uint32_t hist_32bit = 0, hist_cached = 0;
   list_for_each_entry(struct radv_ioaccel_bo, bo, &ws->bo_list, global_link) {
      if (slot == 0)
         memset(&ws->bo_snap_groups[g], 0, sizeof(radv_ioaccel_rsrc_group_t));
      ws->bo_snap_ids[idx] = bo->rsrc_id;
      ws->bo_snap_groups[g].resource_id[slot] = bo->rsrc_id;
      ws->bo_snap_groups[g].resource_size[slot] = bo->alloc_size;
      ws->bo_snap_groups[g].resource_flags[slot] = 0x09u;
      atomic_store_explicit(&bo->snap_idx, idx, memory_order_relaxed);
      if (perf) {
         if (bo->vma_heap_id == RADV_IOACCEL_VMA_32BIT)
            hist_32bit++;
         if (bo->in_bo_cache || bo->in_slab_cache)
            hist_cached++;
         if (bo->is_vram) {
            if (bo->alloc_size <= (4u * 1024u * 1024u))
               hist_vram_le4m++;
            else
               hist_vram_gt4m++;
         } else if (bo->is_vram_vis) {
            hist_vvis++;
         } else {
            if (bo->alloc_size <= (4u * 1024u * 1024u))
               hist_gtt_le4m++;
            else
               hist_gtt_gt4m++;
         }
      }
      idx++;
      slot++;
      if (slot == 6u) {
         ws->bo_snap_groups[g].count = 6u;
         ws->bo_snap_groups[g].next_group = (g + 1u < num_groups) ? (uint16_t)(g + 1u) : 0xFFFFu;
         g++;
         slot = 0;
      }
   }
   if (slot > 0) {
      ws->bo_snap_groups[g].count = (uint16_t)slot;
      ws->bo_snap_groups[g].next_group = 0xFFFFu;
      g++;
   }
   ws->bo_snap_count = idx;
   ws->bo_snap_num_groups = g;
   ws->bo_snap_gen = ws->bo_list_gen;
   if (perf) {
      static uint64_t last_hist_gen = 0;
      if (ws->bo_snap_gen >= last_hist_gen + 32u || last_hist_gen == 0) {
         last_hist_gen = ws->bo_snap_gen;
         fprintf(stderr,
                 "radv-perf-bo: total=%u (groups=%u) vram<=4M=%u vram>4M=%u vvis=%u gtt<=4M=%u gtt>4M=%u va32=%u cached=%u\n",
                 idx, g, hist_vram_le4m, hist_vram_gt4m, hist_vvis,
                 hist_gtt_le4m, hist_gtt_gt4m, hist_32bit, hist_cached);
      }
   }
   return true;
}

static uint64_t
cs_mono_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void
cs_perf_record(uint32_t rsrc_count, uint64_t bp_ns, uint64_t snap_ns, uint64_t shmem_ns,
               uint64_t cq_ns, uint64_t total_ns, bool pool_hit, bool is_empty_sync,
               enum amd_ip_type ip, uint32_t wait_ev_count, uint32_t sig_ev_count,
               uint32_t ib_count, bool skipped_nop)
{
   static pthread_mutex_t pmtx = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t last_ns = 0, count = 0, empty_count = 0, rsrc_sum = 0, hits = 0;
   static uint64_t bp_sum = 0, snap_sum = 0, shmem_sum = 0, cq_sum = 0, tot_sum = 0;
   static uint64_t ip_cnt[3] = {0, 0, 0}, ip_nop[3] = {0, 0, 0};
   static uint64_t nop_skip_cnt = 0, wait_ev_sum = 0, sig_ev_sum = 0, ib_sum = 0;
   static uint64_t nop_wait_only = 0, nop_sig_only = 0, nop_both = 0;

   uint64_t now = cs_mono_ns();
   pthread_mutex_lock(&pmtx);
   if (last_ns == 0)
      last_ns = now;
   uint32_t ip_idx = (ip == AMD_IP_COMPUTE) ? 1u : (ip == AMD_IP_SDMA ? 2u : 0u);
   if (is_empty_sync)
      empty_count++;
   if (skipped_nop)
      nop_skip_cnt++;
   if (rsrc_count > 0) {
      count++;
      ip_cnt[ip_idx]++;
      if (is_empty_sync) {
         ip_nop[ip_idx]++;
         if (wait_ev_count > 0 && sig_ev_count > 0)
            nop_both++;
         else if (wait_ev_count > 0)
            nop_wait_only++;
         else
            nop_sig_only++;
      } else {
         ib_sum += ib_count;
      }
      wait_ev_sum += wait_ev_count;
      sig_ev_sum += sig_ev_count;
      rsrc_sum += rsrc_count;
      if (pool_hit)
         hits++;
      bp_sum += bp_ns;
      snap_sum += snap_ns;
      shmem_sum += shmem_ns;
      cq_sum += cq_ns;
      tot_sum += total_ns;
   }
   double win = (double)(now - last_ns) / 1e9;
   if (win >= 2.0 && count > 0) {
      fprintf(stderr,
              "radv-perf-cs: submits/s=%.1f empty_submits/s=%.1f avg_rsrc=%.1f shmem_alloc_ms=%.3f bo_snap_ms=%.3f cq_submit_ms=%.3f bp_wait_ms=%.3f total_ms=%.3f pool_hit=%.0f%% (n=%llu | ip=%llu/%llu/%llu nop=%llu/%llu/%llu skip=%llu nop_w/s/b=%llu/%llu/%llu wev=%llu sev=%llu avg_ib=%.1f)\n",
              (double)count / win,
              (double)empty_count / win,
              (double)rsrc_sum / (double)count,
              (double)shmem_sum / 1e6 / (double)count,
              (double)snap_sum / 1e6 / (double)count,
              (double)cq_sum / 1e6 / (double)count,
              (double)bp_sum / 1e6 / (double)count,
              (double)tot_sum / 1e6 / (double)count,
              (double)hits * 100.0 / (double)count,
              (unsigned long long)count,
              (unsigned long long)ip_cnt[0], (unsigned long long)ip_cnt[1], (unsigned long long)ip_cnt[2],
              (unsigned long long)ip_nop[0], (unsigned long long)ip_nop[1], (unsigned long long)ip_nop[2],
              (unsigned long long)nop_skip_cnt,
              (unsigned long long)nop_wait_only, (unsigned long long)nop_sig_only, (unsigned long long)nop_both,
              (unsigned long long)wait_ev_sum, (unsigned long long)sig_ev_sum,
              (count > (ip_nop[0] + ip_nop[1] + ip_nop[2]))
                 ? (double)ib_sum / (double)(count - ip_nop[0] - ip_nop[1] - ip_nop[2])
                 : 0.0);
      last_ns = now;
      count = 0;
      empty_count = 0;
      rsrc_sum = 0;
      hits = 0;
      bp_sum = snap_sum = shmem_sum = cq_sum = tot_sum = 0;
      ip_cnt[0] = ip_cnt[1] = ip_cnt[2] = 0;
      ip_nop[0] = ip_nop[1] = ip_nop[2] = 0;
      nop_skip_cnt = wait_ev_sum = sig_ev_sum = ib_sum = 0;
      nop_wait_only = nop_sig_only = nop_both = 0;
   }
   pthread_mutex_unlock(&pmtx);
}

static VkResult
submit_ib_chunk(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip,
                const struct submit_ib_desc *ibs, uint32_t ib_count,
                uint32_t wait_ev_count, const radv_ioaccel_mtlevent_t *wait_evs, const uint64_t *wait_vals,
                uint32_t sig_ev_count, const radv_ioaccel_mtlevent_t *sig_evs, const uint64_t *sig_vals,
                uint32_t cpu_sig_count, struct radv_ioaccel_sync_state **cpu_sig_states,
                const uint64_t *cpu_sig_gens, bool is_nop_sync, uint64_t *out_submit_seq)
{
   struct radv_ioaccel_winsys *ws = ctx->ws;
   if (atomic_load_explicit(&ws->device_lost, memory_order_acquire))
      return VK_ERROR_DEVICE_LOST;
   bool fprof = radv_ioaccel_frame_prof_enabled();
   uint64_t fprof_t0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
   bool perf = cs_perf_enabled();
   uint64_t t_all0 = perf ? cs_mono_ns() : 0;

   /* Backpressure on real GFX work (ip=0) so in-flight submissions never pile up and
    * starve WindowServer preemption or trip Apple's 6-second watchdog.
    * Pure-sync NOP relays carry zero GPU draw load and bypass backpressure stalls.
    */
   uint32_t max_gfx_inflight = radv_ioaccel_get_max_gfx_inflight();
   uint64_t t_bp0 = perf ? t_all0 : 0;
   uint64_t fprof_bp_ns = 0;
   if (ip == AMD_IP_GFX && !is_nop_sync &&
       atomic_load_explicit(&ctx->inflight_count[AMD_IP_GFX], memory_order_acquire) >= max_gfx_inflight) {
      uint64_t fprof_bp0 = fprof ? radv_ioaccel_prof_now_ns() : 0;
      uint64_t deadline_ns = cs_mono_ns() + RADV_IOACCEL_GFX_BACKPRESSURE_TIMEOUT_NS;
      pthread_mutex_lock(&ctx->inflight_mtx[AMD_IP_GFX]);
      atomic_fetch_add_explicit(&ctx->inflight_waiters[AMD_IP_GFX], 1, memory_order_seq_cst);
      while (atomic_load_explicit(&ctx->inflight_count[AMD_IP_GFX], memory_order_seq_cst) >=
             max_gfx_inflight) {
         if (atomic_load_explicit(&ws->device_lost, memory_order_acquire)) {
            atomic_fetch_sub_explicit(&ctx->inflight_waiters[AMD_IP_GFX], 1, memory_order_seq_cst);
            pthread_mutex_unlock(&ctx->inflight_mtx[AMD_IP_GFX]);
            return VK_ERROR_DEVICE_LOST;
         }
         uint64_t now_ns = cs_mono_ns();
         if (now_ns >= deadline_ns) {
            fprintf(stderr, "radv-ioaccel: GFX backpressure TIMEOUT (inflight=%llu, max=%u), tripping device_lost\n",
                    (unsigned long long)atomic_load_explicit(&ctx->inflight_count[AMD_IP_GFX], memory_order_relaxed),
                    max_gfx_inflight);
            atomic_store_explicit(&ws->device_lost, true, memory_order_release);
            atomic_fetch_sub_explicit(&ctx->inflight_waiters[AMD_IP_GFX], 1, memory_order_seq_cst);
            pthread_mutex_unlock(&ctx->inflight_mtx[AMD_IP_GFX]);
            return VK_ERROR_DEVICE_LOST;
         }
         uint64_t rem_ns = deadline_ns - now_ns;
         struct timespec rel_ts = {
            .tv_sec = (time_t)(rem_ns / 1000000000ULL),
            .tv_nsec = (long)(rem_ns % 1000000000ULL),
         };
         if (pthread_cond_timedwait_relative_np(&ctx->inflight_cond[AMD_IP_GFX],
                                                &ctx->inflight_mtx[AMD_IP_GFX], &rel_ts) == ETIMEDOUT &&
             atomic_load_explicit(&ctx->inflight_count[AMD_IP_GFX], memory_order_seq_cst) >=
                max_gfx_inflight &&
             cs_mono_ns() >= deadline_ns) {
            fprintf(stderr, "radv-ioaccel: GFX backpressure TIMEOUT (inflight=%llu, max=%u), tripping device_lost\n",
                    (unsigned long long)atomic_load_explicit(&ctx->inflight_count[AMD_IP_GFX], memory_order_relaxed),
                    max_gfx_inflight);
            atomic_store_explicit(&ws->device_lost, true, memory_order_release);
            atomic_fetch_sub_explicit(&ctx->inflight_waiters[AMD_IP_GFX], 1, memory_order_seq_cst);
            pthread_mutex_unlock(&ctx->inflight_mtx[AMD_IP_GFX]);
            return VK_ERROR_DEVICE_LOST;
         }
      }
      atomic_fetch_sub_explicit(&ctx->inflight_waiters[AMD_IP_GFX], 1, memory_order_seq_cst);
      pthread_mutex_unlock(&ctx->inflight_mtx[AMD_IP_GFX]);
      if (fprof)
         fprof_bp_ns = radv_ioaccel_prof_now_ns() - fprof_bp0;
   }
   uint64_t t_bp1 = perf ? cs_mono_ns() : 0;

   /* Hold bo_destroy_rwlock (rd) across snapshot + cq_submit so buffer_destroy_raw cannot
    * CFRelease any live parent BO before cq_submit finishes. Allows concurrent GFX/Compute/SDMA
    * submits with zero per-BO CFRetain/CFRelease and zero missed/omitted parent BOs.
    */
   uint64_t t_snap0 = t_bp1;
   pthread_rwlock_rdlock(&ws->bo_destroy_rwlock);
   atomic_fetch_add_explicit(&ws->active_submits, 1, memory_order_seq_cst);

   struct radv_ioaccel_submit_scratch *scratch = &ctx->scratch[ip];
   pthread_mutex_lock(&scratch->mtx);
   /* Fast path: when bo_list_gen_atomic matches scratch->cached_bo_gen, skip ws->bo_list_mtx.
    * Safe because active_submits++ (seq_cst) precedes this seq_cst load while buffer_destroy_raw
    * stores bo_list_gen_atomic (seq_cst) before checking active_submits and taking bo_destroy_rwlock wrlock.
    */
   if (scratch->cached_bo_gen != atomic_load_explicit(&ws->bo_list_gen_atomic, memory_order_seq_cst)) {
      pthread_mutex_lock(&ws->bo_list_mtx);
      if (scratch->cached_bo_gen != ws->bo_list_gen) {
         if (!sync_ws_bo_snapshot_locked(ws)) {
            pthread_mutex_unlock(&ws->bo_list_mtx);
            pthread_mutex_unlock(&scratch->mtx);
            atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
            pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }
         uint32_t cnt = ws->bo_snap_count;
         uint32_t ngrp = ws->bo_snap_num_groups;
         if (cnt > scratch->rsrc_cap) {
            uint32_t nc = MAX2(cnt + 128u, scratch->rsrc_cap * 2u);
            uint32_t *n_ids = realloc(scratch->rsrc_ids, nc * sizeof(uint32_t));
            if (!n_ids) {
               pthread_mutex_unlock(&ws->bo_list_mtx);
               pthread_mutex_unlock(&scratch->mtx);
               atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
               pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
               return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            scratch->rsrc_ids = n_ids;
            scratch->rsrc_cap = nc;
         }
         if (ngrp > scratch->group_cap) {
            uint32_t ngc = MAX2(ngrp + 32u, scratch->group_cap * 2u);
            radv_ioaccel_rsrc_group_t *n_grps = realloc(scratch->rsrc_groups, ngc * sizeof(*n_grps));
            if (!n_grps) {
               pthread_mutex_unlock(&ws->bo_list_mtx);
               pthread_mutex_unlock(&scratch->mtx);
               atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
               pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
               return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            scratch->rsrc_groups = n_grps;
            scratch->group_cap = ngc;
         }
         if (cnt > 0) {
            memcpy(scratch->rsrc_ids, ws->bo_snap_ids, cnt * sizeof(uint32_t));
            memcpy(scratch->rsrc_groups, ws->bo_snap_groups, ngrp * sizeof(radv_ioaccel_rsrc_group_t));
         }
         scratch->rsrc_count = cnt;
         scratch->num_groups = ngrp;
         scratch->cached_bo_gen = ws->bo_snap_gen;
      }
      pthread_mutex_unlock(&ws->bo_list_mtx);
   }
   uint32_t rsrc_count = scratch->rsrc_count;
   uint32_t num_groups = scratch->num_groups;
   uint64_t submitted_bo_gen = scratch->cached_bo_gen;
   uint64_t t_snap1 = perf ? cs_mono_ns() : 0;

   if (rsrc_count == 0) {
      pthread_mutex_unlock(&scratch->mtx);
      atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
      pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   uint32_t seg_block_len = (uint32_t)(sizeof(radv_ioaccel_seglist_hdr_t) +
                                       sizeof(radv_ioaccel_seg_rsrc_hdr_t) +
                                       num_groups * sizeof(radv_ioaccel_rsrc_group_t));

   uint32_t seg_needed = seg_block_len;
   if (wait_ev_count > 0)
      seg_needed += (uint32_t)(sizeof(radv_ioaccel_seglist_hdr_t) + wait_ev_count * sizeof(radv_ioaccel_kcmd_range_t));
   if (sig_ev_count > 0)
      seg_needed += (uint32_t)(sizeof(radv_ioaccel_seglist_hdr_t) + sig_ev_count * sizeof(radv_ioaccel_kcmd_range_t));

   uint32_t kcmd_needed = (uint32_t)(wait_ev_count * sizeof(radv_ioaccel_kcmd_event_t) +
                                     sizeof(radv_ioaccel_kcmd_set_channel_t) +
                                     ib_count * sizeof(radv_ioaccel_kcmd_submit_ib_t) +
                                     sig_ev_count * sizeof(radv_ioaccel_kcmd_event_t));

   uint32_t kcmd_shmem_bytes = MAX2(4096u, align(kcmd_needed + 64u, 4096u));
   uint32_t seg_shmem_bytes = MAX2(4096u, align(seg_needed + 64u, 4096u));

   void *kcmd_va = NULL, *seg_va = NULL;
   uint32_t kcmd_sz = 0, seg_sz = 0, kcmd_id = 0, seg_id = 0;
   bool kcmd_hit = false, seg_hit = false;
   uint64_t t_sh0 = perf ? cs_mono_ns() : 0;

   if (!radv_ioaccel_shmem_acquire(ws, kcmd_shmem_bytes, &kcmd_va, &kcmd_sz, &kcmd_id, &kcmd_hit) ||
       !radv_ioaccel_shmem_acquire(ws, seg_shmem_bytes, &seg_va, &seg_sz, &seg_id, &seg_hit)) {
      if (kcmd_id)
         radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
      if (seg_id)
         radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
      pthread_mutex_unlock(&scratch->mtx);
      atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
      pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* All bytes in [0, koff) and [0, soff) are packed structs explicitly initialized below
    * (including zero-padded tail slots inside scratch->rsrc_groups). Skipping full-buffer
    * bzero eliminates double-touching device shmem on every submit.
    */
   uint64_t t_sh1 = perf ? cs_mono_ns() : 0;

   uint8_t *kp = (uint8_t *)kcmd_va;
   uint8_t *sp = (uint8_t *)seg_va;
   uint32_t koff = 0, soff = 0;

   /* Optional Wait Event block */
   if (wait_ev_count > 0) {
      radv_ioaccel_seglist_hdr_t *wh = (radv_ioaccel_seglist_hdr_t *)(sp + soff);
      wh->seglist_id = 0;
      wh->count = wait_ev_count;
      wh->flags_or_len = 0x40000001u;
      soff += sizeof(*wh);

      for (uint32_t i = 0; i < wait_ev_count; i++) {
         uint32_t start = koff;
         radv_ioaccel_kcmd_event_t *kw = (radv_ioaccel_kcmd_event_t *)(kp + koff);
         kw->type = RADV_IOACCEL_KCMD_WAIT_EVENT;
         kw->size = sizeof(*kw);
         kw->event_name = wait_evs[i].event_name;
         kw->reserved = 0;
         kw->value = wait_vals[i];
         koff += sizeof(*kw);

         radv_ioaccel_kcmd_range_t *wr = (radv_ioaccel_kcmd_range_t *)(sp + soff);
         wr->start_offset = start;
         wr->end_offset = koff;
         soff += sizeof(*wr);
      }
   }

   /* Main GPU Segment block */
   uint32_t gpu_kstart = koff;
   radv_ioaccel_kcmd_set_channel_t *k_ch = (radv_ioaccel_kcmd_set_channel_t *)(kp + koff);
   k_ch->type = 0x10000u;
   k_ch->size = sizeof(*k_ch);
   k_ch->channel_idx = ibs[0].channel_idx;
   k_ch->ext_noop_offset = 0;
   koff += sizeof(*k_ch);

   for (uint32_t i = 0; i < ib_count; i++) {
      radv_ioaccel_kcmd_submit_ib_t *k_sub = (radv_ioaccel_kcmd_submit_ib_t *)(kp + koff);
      k_sub->type = 0x10001u;
      k_sub->size = sizeof(*k_sub);
      k_sub->ib_gpu_addr = ibs[i].va;
      k_sub->ib_size_dwords = ibs[i].cdw;
      k_sub->resource_id = ibs[i].rsrc_id;
      k_sub->flags = 0;
      koff += sizeof(*k_sub);
   }
   uint32_t gpu_kend = koff;

   radv_ioaccel_seglist_hdr_t *sh = (radv_ioaccel_seglist_hdr_t *)(sp + soff);
   sh->seglist_id = 0;
   sh->count = 1u;
   sh->flags_or_len = (sig_ev_count == 0) ? (0x80000000u | seg_block_len) : seg_block_len;
   soff += sizeof(*sh);

   radv_ioaccel_seg_rsrc_hdr_t *rh = (radv_ioaccel_seg_rsrc_hdr_t *)(sp + soff);
   rh->kernel_command_id = 0;
   rh->kcmd_start_offset = gpu_kstart;
   rh->kcmd_end_offset = gpu_kend;
   rh->total_resources = rsrc_count;
   rh->resource_group_count = num_groups;
   soff += sizeof(*rh);

   radv_ioaccel_rsrc_group_t *dst_groups = (radv_ioaccel_rsrc_group_t *)(sp + soff);
   memcpy(dst_groups, scratch->rsrc_groups, num_groups * sizeof(radv_ioaccel_rsrc_group_t));
   soff += num_groups * sizeof(radv_ioaccel_rsrc_group_t);

   /* Mark IB BOs with flags=0x0 while preserving flags=0x09 on every other live parent BO.
    * Fast path verifies parent_bo->snap_idx in O(1); linear scan acts as a safe fallback.
    */
   uint32_t patched_ids[16];
   uint32_t patched_cnt = 0;
   for (uint32_t k = 0; k < ib_count; k++) {
      uint32_t ib_rid = ibs[k].rsrc_id;
      bool seen = false;
      for (uint32_t p = 0; p < patched_cnt; p++) {
         if (patched_ids[p] == ib_rid) {
            seen = true;
            break;
         }
      }
      if (seen)
         continue;
      if (patched_cnt < ARRAY_SIZE(patched_ids))
         patched_ids[patched_cnt++] = ib_rid;
      struct radv_ioaccel_bo *pbo = ibs[k].parent_bo;
      uint32_t hint = pbo ? atomic_load_explicit(&pbo->snap_idx, memory_order_relaxed) : UINT32_MAX;
      if (hint < rsrc_count && scratch->rsrc_ids[hint] == ib_rid) {
         dst_groups[hint / 6u].resource_flags[hint % 6u] = 0x0u;
      } else {
         for (uint32_t idx = 0; idx < rsrc_count; idx++) {
            if (scratch->rsrc_ids[idx] == ib_rid) {
               dst_groups[idx / 6u].resource_flags[idx % 6u] = 0x0u;
               break;
            }
         }
      }
   }
   pthread_mutex_unlock(&scratch->mtx);

   /* Optional Signal Event block */
   if (sig_ev_count > 0) {
      radv_ioaccel_seglist_hdr_t *sgh = (radv_ioaccel_seglist_hdr_t *)(sp + soff);
      sgh->seglist_id = 0;
      sgh->count = sig_ev_count;
      sgh->flags_or_len = 0xC0000001u;
      soff += sizeof(*sgh);

      for (uint32_t i = 0; i < sig_ev_count; i++) {
         uint32_t start = koff;
         radv_ioaccel_kcmd_event_t *ks = (radv_ioaccel_kcmd_event_t *)(kp + koff);
         ks->type = RADV_IOACCEL_KCMD_SIGNAL_EVENT;
         ks->size = sizeof(*ks);
         ks->event_name = sig_evs[i].event_name;
         ks->reserved = 0;
         ks->value = sig_vals[i];
         koff += sizeof(*ks);

         radv_ioaccel_kcmd_range_t *sgr = (radv_ioaccel_kcmd_range_t *)(sp + soff);
         sgr->start_offset = start;
         sgr->end_offset = koff;
         soff += sizeof(*sgr);
      }
   }

   /* Zero a small 16-byte safety guard past koff/soff in case kernel parsers read a sentinel */
   if (koff + 16u <= kcmd_sz)
      memset(kp + koff, 0, 16u);
   if (soff + 16u <= seg_sz)
      memset(sp + soff, 0, 16u);

   struct radv_ioaccel_submit_payload *payload = radv_ioaccel_payload_acquire(ws);
   if (!payload) {
      radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
      radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
      atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
      pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   payload->ctx = ctx;
   payload->ip = ip;
   payload->kcmd_id = kcmd_id;
   payload->kcmd_va = kcmd_va;
   payload->kcmd_sz = kcmd_sz;
   payload->seg_id = seg_id;
   payload->seg_va = seg_va;
   payload->seg_sz = seg_sz;
   payload->signal_count = cpu_sig_count;
   payload->signal_states = NULL;
   payload->signal_gens = NULL;
   if (cpu_sig_count > 0) {
      if (cpu_sig_count <= RADV_IOACCEL_PAYLOAD_INLINE_SIGS) {
         payload->signal_states = payload->inline_states;
         payload->signal_gens = payload->inline_gens;
      } else {
         payload->signal_states = malloc(cpu_sig_count * sizeof(*payload->signal_states));
         payload->signal_gens = malloc(cpu_sig_count * sizeof(*payload->signal_gens));
         if (!payload->signal_states || !payload->signal_gens) {
            free(payload->signal_states);
            free(payload->signal_gens);
            radv_ioaccel_payload_release(ws, payload);
            radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
            radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
            atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
            pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }
      }
      for (uint32_t i = 0; i < cpu_sig_count; i++)
         atomic_fetch_add(&cpu_sig_states[i]->refcount, 1);
      memcpy(payload->signal_states, cpu_sig_states, cpu_sig_count * sizeof(*payload->signal_states));
      memcpy(payload->signal_gens, cpu_sig_gens, cpu_sig_count * sizeof(*payload->signal_gens));
   }

   /* Lazily allocate one reusable heap completion block per pooled payload.
    * Block_copy(payload->comp_block) then only bumps the block refcount (zero malloc/free per submit),
    * while ioAccelCommandQueueBlockFenceCallback releases that extra ref after invocation.
    */
   if (!payload->comp_block) {
      payload->comp_block = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
         (void)t1;
         (void)t2;
         struct radv_ioaccel_ctx *c = payload->ctx;
         struct radv_ioaccel_winsys *cws = c->ws;
         enum amd_ip_type cip = payload->ip;
         if (st != 0) {
            fprintf(stderr, "radv-ioaccel: GPU submission completed with error status=0x%x on ip=%d\n",
                    st, (int)cip);
            atomic_store_explicit(&cws->device_lost, true, memory_order_release);
         }

         for (uint32_t i = 0; i < payload->signal_count; i++) {
            radv_ioaccel_sync_state_signal_gpu_complete(payload->signal_states[i], payload->signal_gens[i]);
            radv_ioaccel_sync_state_unref(payload->signal_states[i]);
         }
         if (payload->signal_states != payload->inline_states)
            free(payload->signal_states);
         if (payload->signal_gens != payload->inline_gens)
            free(payload->signal_gens);

         radv_ioaccel_shmem_release(cws, payload->kcmd_id, payload->kcmd_va, payload->kcmd_sz);
         radv_ioaccel_shmem_release(cws, payload->seg_id, payload->seg_va, payload->seg_sz);
         radv_ioaccel_submit_seq_complete(cws, payload);
         radv_ioaccel_payload_release(cws, payload);

         atomic_fetch_sub_explicit(&c->inflight_count[cip], 1, memory_order_seq_cst);
         if (atomic_load_explicit(&c->inflight_waiters[cip], memory_order_seq_cst) > 0) {
            pthread_mutex_lock(&c->inflight_mtx[cip]);
            pthread_cond_broadcast(&c->inflight_cond[cip]);
            pthread_mutex_unlock(&c->inflight_mtx[cip]);
         }

         uint64_t prev_g = atomic_fetch_sub_explicit(&cws->global_inflight_count, 1, memory_order_seq_cst);
         if (prev_g == 1 && atomic_load_explicit(&cws->global_inflight_waiters, memory_order_seq_cst) > 0) {
            pthread_mutex_lock(&cws->global_inflight_mtx);
            pthread_cond_broadcast(&cws->global_inflight_cond);
            pthread_mutex_unlock(&cws->global_inflight_mtx);
         }
      });
   }
   radv_ioaccel_fence_block_t blk_comp = payload->comp_block ? Block_copy(payload->comp_block) : NULL;
   if (!blk_comp) {
      /* Guard against OOM in Block_copy so we never submit notify_2 == 0 and stall inflight tracking */
      for (uint32_t i = 0; i < payload->signal_count; i++)
         radv_ioaccel_sync_state_unref(payload->signal_states[i]);
      if (payload->signal_states != payload->inline_states)
         free(payload->signal_states);
      if (payload->signal_gens != payload->inline_gens)
         free(payload->signal_gens);
      payload->signal_count = 0;
      payload->signal_states = NULL;
      payload->signal_gens = NULL;
      radv_ioaccel_payload_release(ws, payload);
      radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
      radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
      atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
      pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   atomic_fetch_add_explicit(&ws->global_inflight_count, 1, memory_order_seq_cst);
   atomic_fetch_add_explicit(&ctx->inflight_count[ip], 1, memory_order_seq_cst);

   radv_ioaccel_submit_args_t sub;
   sub.version = 0;
   sub.count = 1;
   sub.cmds[0].kcmd_shmem_id = kcmd_id;
   sub.cmds[0].seglist_shmem_id = seg_id;
   sub.cmds[0].notify_1 = (uint64_t)(uintptr_t)kNoopSchedBlock;
   sub.cmds[0].notify_2 = (uint64_t)(uintptr_t)blk_comp;

   uint64_t my_seq = radv_ioaccel_submit_seq_begin(ws, payload);
   if (out_submit_seq)
      *out_submit_seq = my_seq;

   uint64_t t_cq0 = perf ? cs_mono_ns() : 0;
   IOReturn kr = ws->api.cq_submit(ctx->cq[ip], &sub);
   uint64_t t_cq1 = perf ? cs_mono_ns() : 0;
   atomic_fetch_sub_explicit(&ws->active_submits, 1, memory_order_seq_cst);
   pthread_rwlock_unlock(&ws->bo_destroy_rwlock);
   if (kr == kIOReturnSuccess)
      radv_ioaccel_winsys_mark_bos_resident(ws, submitted_bo_gen);
   if (fprof)
      radv_ioaccel_prof_record_submit(radv_ioaccel_prof_now_ns() - fprof_t0, fprof_bp_ns);
   for (uint32_t i = 0; i < cpu_sig_count; i++) {
      if (kr == kIOReturnSuccess)
         radv_ioaccel_sync_state_mark_pending(cpu_sig_states[i], cpu_sig_gens[i]);
   }
   if (perf && kr == kIOReturnSuccess) {
      cs_perf_record(rsrc_count, t_bp1 - t_bp0, t_snap1 - t_snap0,
                     t_sh1 - t_sh0, t_cq1 - t_cq0, t_cq1 - t_all0, kcmd_hit && seg_hit,
                     is_nop_sync, ip, wait_ev_count, sig_ev_count, ib_count, false);
   }
   if (kr != kIOReturnSuccess) {
      fprintf(stderr, "radv-ioaccel: IOAccelCommandQueueSubmitCommandBuffers failed: 0x%x\n", kr);
      atomic_store_explicit(&ws->device_lost, true, memory_order_release);
      Block_release(blk_comp);
      radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
      radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
      for (uint32_t i = 0; i < payload->signal_count; i++)
         radv_ioaccel_sync_state_unref(payload->signal_states[i]);
      if (payload->signal_states != payload->inline_states)
         free(payload->signal_states);
      if (payload->signal_gens != payload->inline_gens)
         free(payload->signal_gens);
      radv_ioaccel_submit_seq_complete(ws, payload);
      radv_ioaccel_payload_release(ws, payload);

      atomic_fetch_sub_explicit(&ctx->inflight_count[ip], 1, memory_order_seq_cst);
      if (atomic_load_explicit(&ctx->inflight_waiters[ip], memory_order_seq_cst) > 0) {
         pthread_mutex_lock(&ctx->inflight_mtx[ip]);
         pthread_cond_broadcast(&ctx->inflight_cond[ip]);
         pthread_mutex_unlock(&ctx->inflight_mtx[ip]);
      }

      uint64_t prev_g = atomic_fetch_sub_explicit(&ws->global_inflight_count, 1, memory_order_seq_cst);
      if (prev_g == 1 && atomic_load_explicit(&ws->global_inflight_waiters, memory_order_seq_cst) > 0) {
         pthread_mutex_lock(&ws->global_inflight_mtx);
         pthread_cond_broadcast(&ws->global_inflight_cond);
         pthread_mutex_unlock(&ws->global_inflight_mtx);
      }
      return VK_ERROR_DEVICE_LOST;
   }

   return VK_SUCCESS;
}

static VkResult
radv_ioaccel_cs_submit(struct radeon_winsys_ctx *_ctx, const struct radv_winsys_submit_info *submit,
                       uint32_t wait_count, const struct vk_sync_wait *waits, uint32_t signal_count,
                       const struct vk_sync_signal *signals)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   struct radv_ioaccel_winsys *ws = ctx->ws;
   if (atomic_load_explicit(&ws->device_lost, memory_order_acquire))
      return VK_ERROR_DEVICE_LOST;
   enum amd_ip_type ip = submit->ip_type;
   if (ip != AMD_IP_GFX && ip != AMD_IP_COMPUTE && ip != AMD_IP_SDMA)
      ip = AMD_IP_GFX;
   if (!radv_ioaccel_ctx_ensure_cq(ctx, ip))
      return VK_ERROR_INITIALIZATION_FAILED;

   /* Collect IBs: initial preambles -> main CS array -> postambles */
   struct submit_ib_desc ibs_stack[RADV_IOACCEL_INLINE_IBS];
   struct submit_ib_desc *ibs = ibs_stack;
   unsigned num_ibs = 0, cap_ibs = RADV_IOACCEL_INLINE_IBS;
   if (!append_cs_list(submit->initial_preamble_cs, submit->initial_preamble_count, &ibs, ibs_stack, &num_ibs, &cap_ibs) ||
       !append_cs_list(submit->cs_array, submit->cs_count, &ibs, ibs_stack, &num_ibs, &cap_ibs) ||
       !append_cs_list(submit->postamble_cs, submit->postamble_count, &ibs, ibs_stack, &num_ibs, &cap_ibs)) {
      if (ibs != ibs_stack)
         free(ibs);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* Empty submission handling:
    * - Pure vkQueueWaitIdle (wait_count == 0 && signal_count == 0): drain queue via ctx_wait_idle().
    * - Pure sync relay (wait_count > 0 || signal_count > 0, e.g. D3D12 Queue::Signal/Wait for
    *   UE5 / FSR3 cross-queue timeline handoff): enqueue an asynchronous 16-DW NOP IB carrying
    *   all GPU wait/signal MTLEvents without draining the queue or appending gfx_restore_ib.
    */
   bool is_nop_sync = false;
   struct submit_ib_desc nop_ib_desc;
   if (num_ibs == 0) {
      if (wait_count == 0 && signal_count == 0) {
         if (ibs != ibs_stack)
            free(ibs);
         if (!ws->base.ctx_wait_idle(_ctx, ip, submit->queue_index))
            return VK_ERROR_DEVICE_LOST;
         return VK_SUCCESS;
      }

      struct radv_ioaccel_bo *nop_bo = (ip == AMD_IP_SDMA) ? ws->nop_ib_sdma : ws->nop_ib_gfx;
      if (nop_bo) {
         if (ibs != ibs_stack)
            free(ibs);
         nop_ib_desc.channel_idx = ip_to_ioaccel_channel(ip);
         nop_ib_desc.va = nop_bo->base.va;
         nop_ib_desc.cdw = 16u;
         nop_ib_desc.rsrc_id = nop_bo->rsrc_id;
         nop_ib_desc.parent_bo = nop_bo->parent_slab ? nop_bo->parent_slab->parent_bo : nop_bo;
         ibs = &nop_ib_desc;
         num_ibs = 1;
         cap_ibs = 1;
         is_nop_sync = true;
      } else {
         if (ibs != ibs_stack)
            free(ibs);
         for (uint32_t i = 0; i < wait_count; i++) {
            struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(waits[i].sync);
            if (st) {
               uint64_t deadline_ns = cs_mono_ns() + RADV_IOACCEL_WAIT_TIMEOUT_NS;
               pthread_mutex_lock(&st->mtx);
               struct radv_ioaccel_sync_waiter waiter = {
                  .wait_value = st->is_timeline ? waits[i].wait_value : 1u,
                  .pending_ok = false,
               };
               list_addtail(&waiter.link, &st->waiter_list);
               st->waiter_count++;
               if (st->is_timeline) {
                  uint64_t wv = waits[i].wait_value;
                  while (wv > 0 && st->value < wv) {
                     uint64_t now_ns = cs_mono_ns();
                     if (now_ns >= deadline_ns)
                        break;
                     uint64_t rem_ns = deadline_ns - now_ns;
                     struct timespec rel_ts = {
                        .tv_sec = (time_t)(rem_ns / 1000000000ULL),
                        .tv_nsec = (long)(rem_ns % 1000000000ULL),
                     };
                     if (pthread_cond_timedwait_relative_np(&st->cond, &st->mtx, &rel_ts) == ETIMEDOUT &&
                         cs_mono_ns() >= deadline_ns)
                        break;
                  }
               } else {
                  uint64_t wait_gen = st->gen;
                  while (!st->signaled && st->gen == wait_gen) {
                     uint64_t now_ns = cs_mono_ns();
                     if (now_ns >= deadline_ns)
                        break;
                     uint64_t rem_ns = deadline_ns - now_ns;
                     struct timespec rel_ts = {
                        .tv_sec = (time_t)(rem_ns / 1000000000ULL),
                        .tv_nsec = (long)(rem_ns % 1000000000ULL),
                     };
                     if (pthread_cond_timedwait_relative_np(&st->cond, &st->mtx, &rel_ts) == ETIMEDOUT &&
                         cs_mono_ns() >= deadline_ns)
                        break;
                  }
               }
               list_del(&waiter.link);
               st->waiter_count--;
               pthread_mutex_unlock(&st->mtx);
               radv_ioaccel_sync_state_unref(st);
            }
         }
         if (!ws->base.ctx_wait_idle(_ctx, ip, submit->queue_index))
            return VK_ERROR_DEVICE_LOST;
         for (uint32_t i = 0; i < signal_count; i++) {
            struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(signals[i].sync);
            if (st) {
               radv_ioaccel_sync_state_signal_cpu(st, signals[i].signal_value);
               radv_ioaccel_sync_state_unref(st);
            }
         }
         return VK_SUCCESS;
      }
   }

   /* Prepare GPU Wait Events for unsignaled waits that have a live pending GPU MTLEvent */
   radv_ioaccel_mtlevent_t wait_evs_stack[RADV_IOACCEL_INLINE_SYNCS];
   uint64_t wait_vals_stack[RADV_IOACCEL_INLINE_SYNCS];
   radv_ioaccel_mtlevent_t *wait_evs = wait_evs_stack;
   uint64_t *wait_vals = wait_vals_stack;
   uint32_t wait_ev_count = 0;
   if (wait_count > 0) {
      if (wait_count > RADV_IOACCEL_INLINE_SYNCS) {
         wait_evs = calloc(wait_count, sizeof(*wait_evs));
         wait_vals = calloc(wait_count, sizeof(*wait_vals));
         if (!wait_evs || !wait_vals) {
            free(wait_evs);
            free(wait_vals);
            if (!is_nop_sync && ibs != ibs_stack)
               free(ibs);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }
      }
      for (uint32_t i = 0; i < wait_count; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(waits[i].sync);
         if (!st)
            continue;
         pthread_mutex_lock(&st->mtx);
         if (st->is_timeline) {
            uint64_t wv = waits[i].wait_value;
            if (wv > 0 && st->value < wv && st->has_ev && st->pending_value >= wv) {
               uint64_t target_ev = st->ev_val;
               uint64_t best_val = UINT64_MAX;
               for (uint32_t k = 0; k < st->tl_count; k++) {
                  uint32_t idx = (st->tl_head + RADV_IOACCEL_TIMELINE_HIST - 1u - k) % RADV_IOACCEL_TIMELINE_HIST;
                  if (st->tl_vals[idx] >= wv && st->tl_vals[idx] < best_val) {
                     best_val = st->tl_vals[idx];
                     target_ev = st->tl_evs[idx];
                  }
               }
               if (target_ev > 0) {
                  wait_evs[wait_ev_count] = st->ev;
                  wait_vals[wait_ev_count] = target_ev;
                  wait_ev_count++;
               }
            }
         } else if (!st->signaled && st->has_ev && st->ev_pending && st->ev_val > 0) {
            wait_evs[wait_ev_count] = st->ev;
            wait_vals[wait_ev_count] = st->ev_val;
            wait_ev_count++;
         }
         pthread_mutex_unlock(&st->mtx);
         radv_ioaccel_sync_state_unref(st);
      }
   }

   /* Pure-sync submission fast path when all wait syncs are already satisfied:
    * - If there are no signals, skip the kernel submit trap completely.
    * - If there are signals AND this IP's IOAccelCommandQueue has zero in-flight work,
    *   every prior submission on this queue has already retired on the GPU, so we can
    *   signal the sync states on the CPU immediately without an IOAccelMTLEvent or kernel trap.
    */
   if (is_nop_sync && wait_ev_count == 0 &&
       (signal_count == 0 ||
        atomic_load_explicit(&ctx->inflight_count[ip], memory_order_acquire) == 0)) {
      for (uint32_t i = 0; i < signal_count; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(signals[i].sync);
         if (st) {
            radv_ioaccel_sync_state_signal_cpu(st, signals[i].signal_value);
            radv_ioaccel_sync_state_unref(st);
         }
      }
      if (cs_perf_enabled())
         cs_perf_record(0, 0, 0, 0, 0, 0, true, true, ip, 0, 0, 0, true);
      if (wait_evs != wait_evs_stack) free(wait_evs);
      if (wait_vals != wait_vals_stack) free(wait_vals);
      return VK_SUCCESS;
   }

   /* Prepare GPU Signal Events + generation/timeline-tagged CPU completion state refs */
   radv_ioaccel_mtlevent_t sig_evs_stack[RADV_IOACCEL_INLINE_SYNCS];
   uint64_t sig_vals_stack[RADV_IOACCEL_INLINE_SYNCS];
   struct radv_ioaccel_sync_state *cpu_sig_states_stack[RADV_IOACCEL_INLINE_SYNCS];
   uint64_t cpu_sig_gens_stack[RADV_IOACCEL_INLINE_SYNCS];
   radv_ioaccel_mtlevent_t *sig_evs = sig_evs_stack;
   uint64_t *sig_vals = sig_vals_stack;
   uint32_t sig_ev_count = 0;
   struct radv_ioaccel_sync_state **cpu_sig_states = cpu_sig_states_stack;
   uint64_t *cpu_sig_gens = cpu_sig_gens_stack;
   uint32_t cpu_sig_count = 0;

   if (signal_count > 0) {
      if (signal_count > RADV_IOACCEL_INLINE_SYNCS) {
         sig_evs = calloc(signal_count, sizeof(*sig_evs));
         sig_vals = calloc(signal_count, sizeof(*sig_vals));
         cpu_sig_states = calloc(signal_count, sizeof(*cpu_sig_states));
         cpu_sig_gens = calloc(signal_count, sizeof(*cpu_sig_gens));
         if (!sig_evs || !sig_vals || !cpu_sig_states || !cpu_sig_gens) {
            if (wait_evs != wait_evs_stack) free(wait_evs);
            if (wait_vals != wait_vals_stack) free(wait_vals);
            free(sig_evs);
            free(sig_vals);
            free(cpu_sig_states);
            free(cpu_sig_gens);
            if (!is_nop_sync && ibs != ibs_stack)
               free(ibs);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }
      }
      for (uint32_t i = 0; i < signal_count; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(signals[i].sync);
         if (!st)
            continue;
         /* Only GPU-waitable syncs (VkSemaphore binary/timeline) need a kernel IOAccelMTLEvent
          * KCMD_SIGNAL_EVENT. CPU-only VkFence / vkQueueWaitIdle syncs omit VK_SYNC_FEATURE_GPU_WAIT
          * and are signaled deterministically by the IOAccelCommandQueue completion block (blk_comp).
          */
         const bool needs_gpu_ev =
            (signals[i].sync->type->features & VK_SYNC_FEATURE_GPU_WAIT) != 0;
         if (needs_gpu_ev) {
            radv_ioaccel_sync_state_ensure_event(st, ws);
         } else if (!atomic_load_explicit(&st->ws, memory_order_acquire)) {
            /* Attach ws so CPU waits on VkFence still detect ws->device_lost cleanly. */
            atomic_store_explicit(&st->ws, ws, memory_order_release);
         }
         pthread_mutex_lock(&st->mtx);
         uint64_t target_tag;
         if (st->is_timeline) {
            target_tag = signals[i].signal_value;
            if (needs_gpu_ev && st->has_ev && target_tag > 0) {
               st->ev_val++;
               uint32_t slot = st->tl_head;
               st->tl_vals[slot] = target_tag;
               st->tl_evs[slot] = st->ev_val;
               st->tl_head = (slot + 1u) % RADV_IOACCEL_TIMELINE_HIST;
               if (st->tl_count < RADV_IOACCEL_TIMELINE_HIST)
                  st->tl_count++;
               sig_evs[sig_ev_count] = st->ev;
               sig_vals[sig_ev_count] = st->ev_val;
               sig_ev_count++;
            }
         } else {
            st->gen++;
            target_tag = st->gen;
            st->signaled = false;
            st->ev_pending = false;
            atomic_store_explicit(&st->fast_signaled, false, memory_order_release);
            atomic_store_explicit(&st->fast_pending, false, memory_order_release);
            if (needs_gpu_ev && st->has_ev) {
               st->ev_val++;
               sig_evs[sig_ev_count] = st->ev;
               sig_vals[sig_ev_count] = st->ev_val;
               sig_ev_count++;
            }
         }
         pthread_mutex_unlock(&st->mtx);
         cpu_sig_states[cpu_sig_count] = st; /* ref owned by cs_submit until cleanup */
         cpu_sig_gens[cpu_sig_count] = target_tag;
         cpu_sig_count++;
      }
   }

   if (is_nop_sync && wait_ev_count == 0 && sig_ev_count == 0 && cpu_sig_count == 0) {
      if (cs_perf_enabled())
         cs_perf_record(0, 0, 0, 0, 0, 0, true, true, ip, 0, 0, 0, true);
      if (wait_evs != wait_evs_stack) free(wait_evs);
      if (wait_vals != wait_vals_stack) free(wait_vals);
      if (sig_evs != sig_evs_stack) free(sig_evs);
      if (sig_vals != sig_vals_stack) free(sig_vals);
      if (cpu_sig_states != cpu_sig_states_stack) free(cpu_sig_states);
      if (cpu_sig_gens != cpu_sig_gens_stack) free(cpu_sig_gens);
      return VK_SUCCESS;
   }

   /* Append pre-recorded GFX10.3 Apple/Metal state-restore postamble IB at the tail of every
    * real GFX submission so shared [00] HWChannel: GFX never leaks RADV-dirty persistent registers
    * (e.g. SPI_INTERP_CONTROL_0, TA_BC_BASE_ADDR, VGT_SHADER_STAGES_EN) into WindowServer.
    * Pure-sync NOP submissions touch zero GPU registers and intentionally omit gfx_restore_ib.
    */
   if (!is_nop_sync && ip == AMD_IP_GFX && num_ibs > 0 && ws->gfx_restore_ib &&
       ibs[num_ibs - 1].channel_idx == RADV_IOACCEL_CHANNEL_GFX) {
      if (num_ibs == cap_ibs) {
         unsigned nc = MAX2(RADV_IOACCEL_INLINE_IBS * 2u, cap_ibs * 2u);
         struct submit_ib_desc *n_ibs;
         if (ibs == ibs_stack) {
            n_ibs = malloc(nc * sizeof(*ibs));
            if (n_ibs)
               memcpy(n_ibs, ibs_stack, num_ibs * sizeof(*ibs));
         } else {
            n_ibs = realloc(ibs, nc * sizeof(*ibs));
         }
         if (!n_ibs) {
            for (uint32_t i = 0; i < cpu_sig_count; i++)
               radv_ioaccel_sync_state_unref(cpu_sig_states[i]);
            if (wait_evs != wait_evs_stack) free(wait_evs);
            if (wait_vals != wait_vals_stack) free(wait_vals);
            if (sig_evs != sig_evs_stack) free(sig_evs);
            if (sig_vals != sig_vals_stack) free(sig_vals);
            if (cpu_sig_states != cpu_sig_states_stack) free(cpu_sig_states);
            if (cpu_sig_gens != cpu_sig_gens_stack) free(cpu_sig_gens);
            if (ibs != ibs_stack) free(ibs);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }
         ibs = n_ibs;
         cap_ibs = nc;
      }
      ibs[num_ibs].channel_idx = RADV_IOACCEL_CHANNEL_GFX;
      ibs[num_ibs].va = ws->gfx_restore_ib->base.va;
      ibs[num_ibs].cdw = ws->gfx_restore_ib_cdw;
      ibs[num_ibs].rsrc_id = ws->gfx_restore_ib->rsrc_id;
      ibs[num_ibs].parent_bo = ws->gfx_restore_ib->parent_slab
                                  ? ws->gfx_restore_ib->parent_slab->parent_bo
                                  : ws->gfx_restore_ib;
      num_ibs++;
   }

   /* Safety guard: reject mixed-channel concurrent gang submissions (e.g. RADV_QUEUE_TRANSFER
    * SDMA+ACE gang fallback) before touching IOAccelCommandQueue, since serial execution of
    * two cross-waiting rings on one IOAccelCommandQueue would deadlock WAIT_REG_MEM.
    */
   for (unsigned i = 1; i < num_ibs; i++) {
      if (ibs[i].channel_idx != ibs[0].channel_idx) {
         fprintf(stderr,
                 "radv-ioaccel: ERROR: unsupported mixed-channel gang submit (ip=%d ch0=%u ch[%u]=%u num_ibs=%u)\n",
                 (int)ip, ibs[0].channel_idx, i, ibs[i].channel_idx, num_ibs);
         for (uint32_t k = 0; k < cpu_sig_count; k++)
            radv_ioaccel_sync_state_unref(cpu_sig_states[k]);
         if (wait_evs != wait_evs_stack) free(wait_evs);
         if (wait_vals != wait_vals_stack) free(wait_vals);
         if (sig_evs != sig_evs_stack) free(sig_evs);
         if (sig_vals != sig_vals_stack) free(sig_vals);
         if (cpu_sig_states != cpu_sig_states_stack) free(cpu_sig_states);
         if (cpu_sig_gens != cpu_sig_gens_stack) free(cpu_sig_gens);
         if (ibs != ibs_stack) free(ibs);
         return VK_ERROR_DEVICE_LOST;
      }
   }

   /* Submit same-channel IBs atomically in one cq_submit (up to 16 top-level IB1s;
    * with IB1 CHAIN=1 enabled, GFX/Compute frames collapse to <= 4 top-level IB1s).
    */
   VkResult res = VK_SUCCESS;
   uint64_t max_seq = 0;
   for (unsigned off = 0; off < num_ibs; ) {
      uint32_t ch = ibs[off].channel_idx;
      unsigned cnt = 1;
      while (cnt < 16 && off + cnt < num_ibs && ibs[off + cnt].channel_idx == ch)
         cnt++;

      bool is_first = (off == 0);
      bool is_last = (off + cnt == num_ibs);
      uint64_t chunk_seq = 0;

      res = submit_ib_chunk(ctx, ip, ibs + off, cnt,
                            is_first ? wait_ev_count : 0, wait_evs, wait_vals,
                            is_last ? sig_ev_count : 0, sig_evs, sig_vals,
                            is_last ? cpu_sig_count : 0, cpu_sig_states, cpu_sig_gens,
                            is_nop_sync, &chunk_seq);
      if (chunk_seq > max_seq)
         max_seq = chunk_seq;
      if (res != VK_SUCCESS)
         break;
      off += cnt;
   }

   if (max_seq > 0 && !is_nop_sync) {
      for (unsigned i = 0; i < submit->initial_preamble_count; i++) {
         if (submit->initial_preamble_cs && submit->initial_preamble_cs[i])
            atomic_store_explicit(&radv_ioaccel_cs(submit->initial_preamble_cs[i])->last_submit_seq, max_seq, memory_order_release);
      }
      for (unsigned i = 0; i < submit->cs_count; i++) {
         if (submit->cs_array && submit->cs_array[i])
            atomic_store_explicit(&radv_ioaccel_cs(submit->cs_array[i])->last_submit_seq, max_seq, memory_order_release);
      }
      for (unsigned i = 0; i < submit->postamble_count; i++) {
         if (submit->postamble_cs && submit->postamble_cs[i])
            atomic_store_explicit(&radv_ioaccel_cs(submit->postamble_cs[i])->last_submit_seq, max_seq, memory_order_release);
      }
   }

   for (uint32_t i = 0; i < cpu_sig_count; i++)
      radv_ioaccel_sync_state_unref(cpu_sig_states[i]);

   if (wait_evs != wait_evs_stack) free(wait_evs);
   if (wait_vals != wait_vals_stack) free(wait_vals);
   if (sig_evs != sig_evs_stack) free(sig_evs);
   if (sig_vals != sig_vals_stack) free(sig_vals);
   if (cpu_sig_states != cpu_sig_states_stack) free(cpu_sig_states);
   if (cpu_sig_gens != cpu_sig_gens_stack) free(cpu_sig_gens);
   if (!is_nop_sync && ibs != ibs_stack)
      free(ibs);
   return res;
}

static inline void
emit_restore_ctx1(uint32_t *buf, uint32_t *cdw, uint32_t reg, uint32_t val)
{
   buf[(*cdw)++] = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
   buf[(*cdw)++] = (reg - SI_CONTEXT_REG_OFFSET) >> 2;
   buf[(*cdw)++] = val;
}

static inline void
emit_restore_ctx2(uint32_t *buf, uint32_t *cdw, uint32_t reg, uint32_t v0, uint32_t v1)
{
   buf[(*cdw)++] = PKT3(PKT3_SET_CONTEXT_REG, 2, 0);
   buf[(*cdw)++] = (reg - SI_CONTEXT_REG_OFFSET) >> 2;
   buf[(*cdw)++] = v0;
   buf[(*cdw)++] = v1;
}

static inline void
emit_restore_sh1(uint32_t *buf, uint32_t *cdw, uint32_t reg, uint32_t val)
{
   buf[(*cdw)++] = PKT3(PKT3_SET_SH_REG, 1, 0);
   buf[(*cdw)++] = (reg - SI_SH_REG_OFFSET) >> 2;
   buf[(*cdw)++] = val;
}

static inline void
emit_restore_ucfg1(uint32_t *buf, uint32_t *cdw, uint32_t reg, uint32_t val)
{
   buf[(*cdw)++] = PKT3(PKT3_SET_UCONFIG_REG, 1, 0);
   buf[(*cdw)++] = (reg - CIK_UCONFIG_REG_OFFSET) >> 2;
   buf[(*cdw)++] = val;
}

static void
emit_restore_common_gfx10(uint32_t *buf, uint32_t *cdw, bool is_gfx10_3)
{
   /* Restore persistent GFX10/GFX10.3 context registers that RADV modifies (in gfx_init or draws)
    * but AMDRadeonX6000MTLDriver RenderEncoder/Pipeline/Blt paths do not re-emit per pass.
    * NOTE: TA_BC_BASE_ADDR/_HI are intentionally NOT touched (skipped in ac_cmdbuf.c on __APPLE__)
    * so Metal's one-time border-color table pointer is preserved intact.
    */
   emit_restore_ctx1(buf, cdw, R_028000_DB_RENDER_CONTROL, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028020_DB_DEPTH_BOUNDS_MIN, 0x00000000u, 0x3F800000u); /* 0.0f, 1.0f */
   emit_restore_ctx1(buf, cdw, R_028038_DB_DFSM_CONTROL, 0x00000002u); /* PUNCHOUT_MODE(FORCE_OFF) */
   if (is_gfx10_3) {
      emit_restore_ctx1(buf, cdw, R_028064_DB_VRS_OVERRIDE_CNTL, 0x00000000u);
      emit_restore_ctx1(buf, cdw, R_028848_PA_CL_VRS_CNTL, 0x00000000u);
   }
   emit_restore_ctx1(buf, cdw, R_028234_PA_SU_HARDWARE_SCREEN_OFFSET, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028424_CB_DCC_CONTROL, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_0286D4_SPI_INTERP_CONTROL_0, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028828_PA_SU_LINE_STIPPLE_SCALE, 0x00000000u);
   if (is_gfx10_3)
      emit_restore_ctx1(buf, cdw, R_02882C_PA_SU_PRIM_FILTER_CNTL, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028A0C_PA_SC_LINE_STIPPLE, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028A40_VGT_GS_MODE, 0x00000000u, 0x00000000u); /* + VGT_GS_ONCHIP_CNTL */
   emit_restore_ctx1(buf, cdw, R_028A94_VGT_MULTI_PRIM_IB_RESET_EN, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028AA0_VGT_INSTANCE_STEP_RATE_0, 0x00000001u, 0x00000001u);
   emit_restore_ctx1(buf, cdw, R_028B54_VGT_SHADER_STAGES_EN, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028B94_VGT_STRMOUT_CONFIG, 0x00000000u, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028BD4_PA_SC_CENTROID_PRIORITY_0, 0x00000000u, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028BDC_PA_SC_LINE_CNTL, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028C40_PA_SC_SHADER_CONTROL, 0x00000000u);
   emit_restore_ctx1(buf, cdw, R_028C4C_PA_SC_CONSERVATIVE_RASTERIZATION_CNTL, 0x00000000u);
   emit_restore_ctx2(buf, cdw, R_028C58_VGT_VERTEX_REUSE_BLOCK_CNTL, 0x0000000Eu, 0x00000010u);

   /* Restore SH registers modified by RADV dynamic pipeline/compute binds */
   emit_restore_sh1(buf, cdw, R_00B004_SPI_SHADER_PGM_RSRC4_PS, 0x0000FFFFu);
   emit_restore_sh1(buf, cdw, R_00B118_SPI_SHADER_PGM_RSRC3_VS, 0x003FFFFFu);
   emit_restore_sh1(buf, cdw, R_00B204_SPI_SHADER_PGM_RSRC4_GS, 0x0000FFFFu);
   emit_restore_sh1(buf, cdw, R_00B21C_SPI_SHADER_PGM_RSRC3_GS, 0x003FFFFFu);
   buf[(*cdw)++] = PKT3(PKT3_SET_SH_REG, 3, 0);
   buf[(*cdw)++] = (R_00B810_COMPUTE_START_X - SI_SH_REG_OFFSET) >> 2;
   buf[(*cdw)++] = 0x00000000u;
   buf[(*cdw)++] = 0x00000000u;
   buf[(*cdw)++] = 0x00000000u;
   emit_restore_sh1(buf, cdw, R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE, 0x00000000u);

   /* Restore UCONFIG registers modified by RADV draws / NGG */
   emit_restore_ucfg1(buf, cdw, R_030968_VGT_INSTANCE_BASE_ID, 0x00000000u);
   if (is_gfx10_3) {
      emit_restore_ucfg1(buf, cdw, R_030980_GE_PC_ALLOC, 0x00000000u);
      emit_restore_ucfg1(buf, cdw, R_030988_GE_USER_VGPR_EN, 0x00000000u);
      emit_restore_ucfg1(buf, cdw, R_03098C_GE_VRS_RATE, 0x00000000u);
   } else {
      /* On GFX10.1 (RDNA1), 0x30980 is GE_USER_VGPR_EN and 0x30988 does not exist */
      emit_restore_ucfg1(buf, cdw, R_030980_GE_USER_VGPR_EN, 0x00000000u);
   }
}

void
radv_ioaccel_cs_init_restore_ib(struct radv_ioaccel_winsys *ws)
{
   /* Dispatch Metal shared-ring state-restore postamble IB by GPU architecture generation */
   if (ws->info.gfx_level == GFX10_3 || ws->info.gfx_level == GFX10) {
      struct radeon_winsys_bo *rbo = NULL;
      VkResult res = ws->base.buffer_create(&ws->base, 4096u, 256u, RADEON_DOMAIN_GTT,
                                            RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING,
                                            RADV_BO_PRIORITY_CS, 0, &rbo);
      if (res == VK_SUCCESS && rbo) {
         struct radv_ioaccel_bo *bo = radv_ioaccel_bo(rbo);
         uint32_t *buf = (uint32_t *)bo->cpu_ptr;
         if (buf) {
            uint32_t cdw = 0;
            emit_restore_common_gfx10(buf, &cdw, ws->info.gfx_level == GFX10_3);
            while (cdw & 0xfu)
               buf[cdw++] = PKT3_NOP_PAD;
            ws->gfx_restore_ib = bo;
            ws->gfx_restore_ib_cdw = cdw;
         } else {
            ws->base.buffer_destroy(&ws->base, rbo);
         }
      }
   } else {
      /* GFX9 (Vega) / GFX8 (Polaris) restore postamble intentionally left unpopulated
       * until on-device X5000/X4000 verification establishes exact Metal register sets.
       */
      ws->gfx_restore_ib = NULL;
      ws->gfx_restore_ib_cdw = 0;
   }

   /* Pre-allocate permanent reusable 64-byte (16-DW) NOP IBs for pure-sync (num_ibs == 0)
    * async MTLEvent submissions (GFX/Compute use PKT3_NOP; SDMA uses 0x00000000).
    */
   struct radeon_winsys_bo *nop_gfx_rbo = NULL;
   if (ws->base.buffer_create(&ws->base, 4096u, 256u, RADEON_DOMAIN_GTT,
                              RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING,
                              RADV_BO_PRIORITY_CS, 0, &nop_gfx_rbo) == VK_SUCCESS && nop_gfx_rbo) {
      struct radv_ioaccel_bo *nbo = radv_ioaccel_bo(nop_gfx_rbo);
      uint32_t *nbuf = (uint32_t *)nbo->cpu_ptr;
      if (nbuf) {
         nbuf[0] = PKT3(PKT3_NOP, 14, 0);
         for (uint32_t i = 1; i < 16u; i++)
            nbuf[i] = 0u;
         ws->nop_ib_gfx = nbo;
      } else {
         ws->base.buffer_destroy(&ws->base, nop_gfx_rbo);
      }
   }

   struct radeon_winsys_bo *nop_sdma_rbo = NULL;
   if (ws->base.buffer_create(&ws->base, 4096u, 256u, RADEON_DOMAIN_GTT,
                              RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING,
                              RADV_BO_PRIORITY_CS, 0, &nop_sdma_rbo) == VK_SUCCESS && nop_sdma_rbo) {
      struct radv_ioaccel_bo *nbo = radv_ioaccel_bo(nop_sdma_rbo);
      uint32_t *nbuf = (uint32_t *)nbo->cpu_ptr;
      if (nbuf) {
         for (uint32_t i = 0; i < 16u; i++)
            nbuf[i] = SDMA_NOP_PAD; /* 0x00000000 */
         ws->nop_ib_sdma = nbo;
      } else {
         ws->base.buffer_destroy(&ws->base, nop_sdma_rbo);
      }
   }
}

void
radv_ioaccel_cs_fini_restore_ib(struct radv_ioaccel_winsys *ws)
{
   if (ws->nop_ib_sdma) {
      ws->base.buffer_destroy(&ws->base, &ws->nop_ib_sdma->base);
      ws->nop_ib_sdma = NULL;
   }
   if (ws->nop_ib_gfx) {
      ws->base.buffer_destroy(&ws->base, &ws->nop_ib_gfx->base);
      ws->nop_ib_gfx = NULL;
   }
   if (ws->gfx_restore_ib) {
      ws->base.buffer_destroy(&ws->base, &ws->gfx_restore_ib->base);
      ws->gfx_restore_ib = NULL;
      ws->gfx_restore_ib_cdw = 0;
   }
}

void
radv_ioaccel_cs_init_functions(struct radv_ioaccel_winsys *ws)
{
   ws->base.cs_create = radv_ioaccel_cs_create;
   ws->base.cs_destroy = radv_ioaccel_cs_destroy;
   ws->base.cs_reset = radv_ioaccel_cs_reset;
   ws->base.cs_chain = radv_ioaccel_cs_chain;
   ws->base.cs_unchain = radv_ioaccel_cs_unchain;
   ws->base.cs_finalize = radv_ioaccel_cs_finalize;
   ws->base.cs_grow = radv_ioaccel_cs_grow;
   ws->base.cs_set_last_cp_dma_header = radv_ioaccel_cs_set_last_cp_dma_header;
   ws->base.cs_get_last_cp_dma_header = radv_ioaccel_cs_get_last_cp_dma_header;
   ws->base.cs_submit = radv_ioaccel_cs_submit;
   ws->base.cs_add_buffer = radv_ioaccel_cs_add_buffer;
   ws->base.cs_execute_secondary = radv_ioaccel_cs_execute_secondary;
   ws->base.cs_execute_ib = radv_ioaccel_cs_execute_ib;
   ws->base.cs_dump = radv_ioaccel_cs_dump;
   ws->base.cs_annotate = radv_ioaccel_cs_annotate;
   ws->base.cs_pad = radv_ioaccel_cs_pad;
}

/*
 * AccelVK Clean-Room IOAccelerator Command Stream & Submission (macOS x86_64)
 *
 * SPDX-License-Identifier: MIT
 */

#include "radv_ioaccel_winsys.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RADV_IOACCEL_MAX_GFX_INFLIGHT 12u

#include "ac_cmdbuf_cp.h"
#include "sid.h"
#include "util/u_math.h"
#include "util/u_memory.h"

struct radv_ioaccel_ib {
   struct radv_ioaccel_bo *bo; /* owned by CS if owned == true */
   bool owned;
   bool chained_from_prev;     /* GPU jumps here via CHAIN=1 from previous IB */
   bool has_chain_slot;        /* last 4 DWs reserved as PKT3(PKT3_NOP, 2, 0) chain slot */
   uint64_t va;
   uint32_t cdw;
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
   unsigned num_ib_buffers;
   unsigned max_num_ib_buffers;

   uint32_t *last_cp_dma_header;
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
                bool chained_from_prev, bool has_chain_slot, uint64_t va, uint32_t cdw)
{
   if (cs->num_ib_buffers == cs->max_num_ib_buffers) {
      unsigned new_max = MAX2(4u, cs->max_num_ib_buffers * 2u);
      struct radv_ioaccel_ib *arr = realloc(cs->ib_buffers, new_max * sizeof(*arr));
      if (!arr) {
         cs->status = VK_ERROR_OUT_OF_HOST_MEMORY;
         return;
      }
      cs->ib_buffers = arr;
      cs->max_num_ib_buffers = new_max;
   }
   cs->ib_buffers[cs->num_ib_buffers].bo = bo;
   cs->ib_buffers[cs->num_ib_buffers].owned = owned;
   cs->ib_buffers[cs->num_ib_buffers].chained_from_prev = chained_from_prev;
   cs->ib_buffers[cs->num_ib_buffers].has_chain_slot = has_chain_slot;
   cs->ib_buffers[cs->num_ib_buffers].va = va;
   cs->ib_buffers[cs->num_ib_buffers].cdw = cdw;
   cs->num_ib_buffers++;
}

static inline void
cs_patch_chain(struct radv_ioaccel_ib *src_ib, uint64_t next_va, uint32_t next_cdw, bool pre_en)
{
   uint32_t *buf = (uint32_t *)src_ib->bo->cpu_ptr;
   buf[src_ib->cdw - 4] = PKT3(PKT3_INDIRECT_BUFFER, 2, 0);
   buf[src_ib->cdw - 3] = (uint32_t)(next_va & 0xFFFFFFFFu);
   buf[src_ib->cdw - 2] = (uint32_t)(next_va >> 32);
   buf[src_ib->cdw - 1] = (1u << 20) /* CHAIN */ | (1u << 23) /* VALID */ |
                          (pre_en ? (1u << 21) : 0u) | (next_cdw & 0xFFFFFu);
}

static inline void
cs_clear_chain(struct radv_ioaccel_ib *src_ib)
{
   uint32_t *buf = (uint32_t *)src_ib->bo->cpu_ptr;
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

   /* Keep one owned IB buffer for reuse */
   if (!cs->ib_buffer) {
      for (int i = (int)cs->num_ib_buffers - 1; i >= 0; i--) {
         if (cs->ib_buffers[i].owned && cs->ib_buffers[i].bo) {
            cs->ib_buffer = cs->ib_buffers[i].bo;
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

   if (!cs->ib_buffer) {
      if (cs_alloc_new_ib(cs, 64u * 1024u) != VK_SUCCESS)
         cs->status = VK_ERROR_OUT_OF_DEVICE_MEMORY;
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
                      cs->ib_buffer->base.va, cs->base.cdw);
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
                      child->ib_buffers[i].va, child->ib_buffers[i].cdw);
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

static void
append_cs_list(struct ac_cmdbuf **list, unsigned count, struct radv_ioaccel_ib_desc **out_ibs,
               unsigned *out_num, unsigned *out_cap)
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
            unsigned nc = MAX2(8u, (*out_cap) * 2u);
            *out_ibs = realloc(*out_ibs, nc * sizeof(**out_ibs));
            *out_cap = nc;
         }
         (*out_ibs)[*out_num].channel_idx = ch;
         (*out_ibs)[*out_num].va = ib->va;
         (*out_ibs)[*out_num].cdw = ib->cdw;
         (*out_ibs)[*out_num].rsrc_id = ib->bo->rsrc_id;
         (*out_num)++;
      }
   }
}

static bool
cs_coalesce_enabled(void)
{
   static int cached = -1;
   if (cached < 0) {
      const char *e = getenv("ACCELVK_NO_COALESCE");
      cached = (e && e[0] == '1') ? 0 : 1;
   }
   return cached == 1;
}

struct submit_completion_payload {
   struct radv_ioaccel_ctx *ctx;
   enum amd_ip_type ip;
   uint32_t kcmd_id;
   void *kcmd_va;
   uint32_t kcmd_sz;
   uint32_t seg_id;
   void *seg_va;
   uint32_t seg_sz;
   uint32_t signal_count;
   struct radv_ioaccel_sync_state **signal_states;
   uint64_t *signal_gens;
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

static uint64_t
cs_mono_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void
cs_perf_record_submit_profile(enum amd_ip_type ip, bool is_empty_sync, uint32_t ib_count,
                              bool has_preamble, bool has_ext_wait, int8_t ext_wait_src_ip,
                              bool has_same_ip_wait)
{
   static pthread_mutex_t smtx = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t last_ns = 0, total = 0;
   static uint64_t ip_cnt[AMD_NUM_IP_TYPES] = { 0 };
   static uint64_t same_ip_no_ext = 0, same_ip_ext = 0, pingpong = 0;
   static uint64_t no_ext_wait = 0, ext_wait_cnt = 0, same_wait_cnt = 0;
   static uint64_t gfx_wait_comp = 0, comp_wait_gfx = 0, wait_sdma = 0;
   static uint64_t ib_sum = 0, preamble_cnt = 0, empty_cnt = 0;
   static int8_t prev_ip = -1;

   uint64_t now = cs_mono_ns();
   pthread_mutex_lock(&smtx);
   if (last_ns == 0)
      last_ns = now;
   total++;
   if ((unsigned)ip < AMD_NUM_IP_TYPES)
      ip_cnt[ip]++;
   if (is_empty_sync)
      empty_cnt++;
   ib_sum += ib_count;
   if (has_preamble)
      preamble_cnt++;
   if (has_ext_wait) {
      ext_wait_cnt++;
      if (ip == AMD_IP_GFX && ext_wait_src_ip == AMD_IP_COMPUTE)
         gfx_wait_comp++;
      else if (ip == AMD_IP_COMPUTE && ext_wait_src_ip == AMD_IP_GFX)
         comp_wait_gfx++;
      else if (ext_wait_src_ip == AMD_IP_SDMA)
         wait_sdma++;
   } else {
      no_ext_wait++;
   }
   if (has_same_ip_wait)
      same_wait_cnt++;

   if (prev_ip >= 0) {
      if (prev_ip == (int8_t)ip) {
         if (has_ext_wait)
            same_ip_ext++;
         else
            same_ip_no_ext++;
      } else {
         pingpong++;
      }
   }
   prev_ip = (int8_t)ip;

   double win = (double)(now - last_ns) / 1e9;
   if (win >= 2.0 && total > 0) {
      uint64_t trans = same_ip_no_ext + same_ip_ext + pingpong;
      double tden = trans ? (double)trans : 1.0;
      fprintf(stderr,
              "radv-prof-6d1: total/s=%.1f gfx/s=%.1f comp/s=%.1f sdma/s=%.1f empty/s=%.1f | "
              "same_ip_mergeable=%.1f%% same_ip_ext=%.1f%% pingpong=%.1f%% | "
              "no_ext_wait=%.1f%% ext_wait=%.1f%% (G<-C=%.1f/s C<-G=%.1f/s <-S=%.1f/s same_w=%.1f/s) "
              "avg_ibs=%.2f pream=%.0f%%\n",
              (double)total / win,
              (double)ip_cnt[AMD_IP_GFX] / win,
              (double)ip_cnt[AMD_IP_COMPUTE] / win,
              (double)ip_cnt[AMD_IP_SDMA] / win,
              (double)empty_cnt / win,
              (double)same_ip_no_ext * 100.0 / tden,
              (double)same_ip_ext * 100.0 / tden,
              (double)pingpong * 100.0 / tden,
              (double)no_ext_wait * 100.0 / (double)total,
              (double)ext_wait_cnt * 100.0 / (double)total,
              (double)gfx_wait_comp / win,
              (double)comp_wait_gfx / win,
              (double)wait_sdma / win,
              (double)same_wait_cnt / win,
              (double)ib_sum / (double)total,
              (double)preamble_cnt * 100.0 / (double)total);
      last_ns = now;
      total = 0;
      memset(ip_cnt, 0, sizeof(ip_cnt));
      same_ip_no_ext = same_ip_ext = pingpong = 0;
      no_ext_wait = ext_wait_cnt = same_wait_cnt = 0;
      gfx_wait_comp = comp_wait_gfx = wait_sdma = 0;
      ib_sum = preamble_cnt = empty_cnt = 0;
   }
   pthread_mutex_unlock(&smtx);
}

static void
cs_perf_record(uint32_t rsrc_count, uint64_t bp_ns, uint64_t snap_ns, uint64_t shmem_ns,
               uint64_t cq_ns, uint64_t total_ns, bool pool_hit, bool is_empty_sync)
{
   static pthread_mutex_t pmtx = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t last_ns = 0, count = 0, empty_count = 0, rsrc_sum = 0, hits = 0;
   static uint64_t bp_sum = 0, snap_sum = 0, shmem_sum = 0, cq_sum = 0, tot_sum = 0;

   uint64_t now = cs_mono_ns();
   pthread_mutex_lock(&pmtx);
   if (last_ns == 0)
      last_ns = now;
   if (is_empty_sync)
      empty_count++;
   if (rsrc_count > 0) {
      count++;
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
              "radv-perf-cs: submits/s=%.1f empty_submits/s=%.1f avg_rsrc=%.1f shmem_alloc_ms=%.3f bo_snap_ms=%.3f cq_submit_ms=%.3f bp_wait_ms=%.3f total_ms=%.3f pool_hit=%.0f%% (n=%llu)\n",
              (double)count / win,
              (double)empty_count / win,
              (double)rsrc_sum / (double)count,
              (double)shmem_sum / 1e6 / (double)count,
              (double)snap_sum / 1e6 / (double)count,
              (double)cq_sum / 1e6 / (double)count,
              (double)bp_sum / 1e6 / (double)count,
              (double)tot_sum / 1e6 / (double)count,
              (double)hits * 100.0 / (double)count,
              (unsigned long long)count);
      last_ns = now;
      count = 0;
      empty_count = 0;
      rsrc_sum = 0;
      hits = 0;
      bp_sum = snap_sum = shmem_sum = cq_sum = tot_sum = 0;
   }
   pthread_mutex_unlock(&pmtx);
}

static void
cs_perf_record_coalesce(uint32_t logical_submits, uint32_t ib_count,
                        enum radv_ioaccel_flush_reason reason)
{
   static pthread_mutex_t cmtx = PTHREAD_MUTEX_INITIALIZER;
   static uint64_t last_ns = 0, logical_sum = 0, cq_sum = 0, ib_sum = 0;
   static uint64_t reasons[RADV_IOACCEL_FLUSH_NUM_REASONS] = { 0 };

   uint64_t now = cs_mono_ns();
   pthread_mutex_lock(&cmtx);
   if (last_ns == 0)
      last_ns = now;
   logical_sum += logical_submits;
   cq_sum++;
   ib_sum += ib_count;
   if ((unsigned)reason < RADV_IOACCEL_FLUSH_NUM_REASONS)
      reasons[reason]++;
   double win = (double)(now - last_ns) / 1e9;
   if (win >= 2.0 && cq_sum > 0) {
      fprintf(stderr,
              "radv-perf-coal: logical/s=%.1f cq/s=%.1f ratio=%.2fx avg_ibs=%.2f | "
              "flushes: lim=%llu ext=%llu xq=%llu cpu=%llu pres=%llu idle=%llu buf=%llu imm=%llu\n",
              (double)logical_sum / win,
              (double)cq_sum / win,
              (double)logical_sum / (double)cq_sum,
              (double)ib_sum / (double)cq_sum,
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_LIMIT],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_EXT_WAIT],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_CROSS_Q],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_CPU_WAIT],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_PRESENT],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_IDLE],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_BUF_DESTROY],
              (unsigned long long)reasons[RADV_IOACCEL_FLUSH_IMMEDIATE]);
      last_ns = now;
      logical_sum = cq_sum = ib_sum = 0;
      memset(reasons, 0, sizeof(reasons));
   }
   pthread_mutex_unlock(&cmtx);
}

static VkResult
submit_ib_chunk(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip,
                const struct radv_ioaccel_ib_desc *ibs, uint32_t ib_count,
                uint32_t wait_ev_count, const radv_ioaccel_mtlevent_t *wait_evs, const uint64_t *wait_vals,
                uint32_t sig_ev_count, const radv_ioaccel_mtlevent_t *sig_evs, const uint64_t *sig_vals,
                uint32_t cpu_sig_count, struct radv_ioaccel_sync_state **cpu_sig_states,
                const uint64_t *cpu_sig_gens, bool is_nop_sync, bool was_deferred)
{
   struct radv_ioaccel_winsys *ws = ctx->ws;
   bool perf = cs_perf_enabled();
   uint64_t t_all0 = perf ? cs_mono_ns() : 0;

   /* Backpressure on real GFX work (ip=0) so in-flight submissions never pile up and
    * starve WindowServer preemption or trip Apple's 6-second watchdog.
    * Pure-sync NOP relays carry zero GPU draw load and bypass backpressure stalls.
    */
   uint64_t t_bp0 = perf ? t_all0 : 0;
   if (ip == AMD_IP_GFX && !is_nop_sync) {
      struct timespec ts;
      clock_gettime(CLOCK_REALTIME, &ts);
      ts.tv_sec += 2;
      pthread_mutex_lock(&ctx->inflight_mtx);
      while (ctx->inflight_count[AMD_IP_GFX] >= RADV_IOACCEL_MAX_GFX_INFLIGHT) {
         if (pthread_cond_timedwait(&ctx->inflight_cond, &ctx->inflight_mtx, &ts) == ETIMEDOUT)
            break;
      }
      pthread_mutex_unlock(&ctx->inflight_mtx);
   }
   uint64_t t_bp1 = perf ? cs_mono_ns() : 0;

   /* Snapshot all live BOs under bo_list_mtx using per-context reusable scratch arrays
    * (eliminates 4x malloc/free per submit) and CFRetain their IOAccelResource refs
    * until cq_submit returns.
    */
   uint64_t t_snap0 = t_bp1;
   pthread_mutex_lock(&ctx->submit_scratch_mtx);
   pthread_mutex_lock(&ws->bo_list_mtx);
   uint32_t rsrc_count = ws->bo_count;
   if (rsrc_count > ctx->rsrc_cap) {
      uint32_t new_cap = MAX2(rsrc_count + 128u, ctx->rsrc_cap * 2u);
      uint32_t *n_ids = realloc(ctx->rsrc_ids, new_cap * sizeof(uint32_t));
      uint64_t *n_szs = realloc(ctx->rsrc_sizes, new_cap * sizeof(uint64_t));
      uint16_t *n_fls = realloc(ctx->rsrc_flags, new_cap * sizeof(uint16_t));
      CFTypeRef *n_refs = realloc(ctx->rsrc_refs, new_cap * sizeof(CFTypeRef));
      if (!n_ids || !n_szs || !n_fls || !n_refs) {
         if (n_ids) ctx->rsrc_ids = n_ids;
         if (n_szs) ctx->rsrc_sizes = n_szs;
         if (n_fls) ctx->rsrc_flags = n_fls;
         if (n_refs) ctx->rsrc_refs = n_refs;
         pthread_mutex_unlock(&ws->bo_list_mtx);
         pthread_mutex_unlock(&ctx->submit_scratch_mtx);
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      }
      ctx->rsrc_ids = n_ids;
      ctx->rsrc_sizes = n_szs;
      ctx->rsrc_flags = n_fls;
      ctx->rsrc_refs = n_refs;
      ctx->rsrc_cap = new_cap;
   }
   uint32_t *rsrc_ids = ctx->rsrc_ids;
   uint64_t *rsrc_sizes = ctx->rsrc_sizes;
   uint16_t *rsrc_flags = ctx->rsrc_flags;
   CFTypeRef *rsrc_refs = ctx->rsrc_refs;
   if (rsrc_count > 0) {
      uint32_t idx = 0;
      list_for_each_entry(struct radv_ioaccel_bo, bo, &ws->bo_list, global_link) {
         bool is_ib = false;
         for (uint32_t k = 0; k < ib_count; k++) {
            if (ibs[k].rsrc_id == bo->rsrc_id) {
               is_ib = true;
               break;
            }
         }
         rsrc_ids[idx] = bo->rsrc_id;
         rsrc_sizes[idx] = bo->alloc_size;
         rsrc_flags[idx] = is_ib ? 0x0u : 0x09u;
         rsrc_refs[idx] = bo->ref ? CFRetain(bo->ref) : NULL;
         idx++;
      }
      rsrc_count = idx;
   }
   pthread_mutex_unlock(&ws->bo_list_mtx);
   uint64_t t_snap1 = perf ? cs_mono_ns() : 0;

   if (rsrc_count == 0) {
      pthread_mutex_unlock(&ctx->submit_scratch_mtx);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   uint32_t num_groups = (rsrc_count + 5u) / 6u;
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
      for (uint32_t i = 0; i < rsrc_count; i++) {
         if (rsrc_refs[i])
            CFRelease(rsrc_refs[i]);
      }
      pthread_mutex_unlock(&ctx->submit_scratch_mtx);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   memset(kcmd_va, 0, MIN2(kcmd_needed + 64u, kcmd_sz));
   memset(seg_va, 0, MIN2(seg_needed + 64u, seg_sz));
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

   uint32_t ridx = 0;
   for (uint32_t g = 0; g < num_groups; g++) {
      radv_ioaccel_rsrc_group_t *rg = (radv_ioaccel_rsrc_group_t *)(sp + soff);
      uint32_t cnt = (rsrc_count - ridx > 6u) ? 6u : (rsrc_count - ridx);
      for (uint32_t j = 0; j < cnt; j++) {
         rg->resource_id[j] = rsrc_ids[ridx];
         rg->resource_size[j] = rsrc_sizes[ridx];
         rg->resource_flags[j] = rsrc_flags[ridx];
         ridx++;
      }
      rg->next_group = (g + 1u < num_groups) ? (uint16_t)(g + 1u) : 0xFFFFu;
      rg->count = (uint16_t)cnt;
      soff += sizeof(*rg);
   }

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

   struct submit_completion_payload *payload = calloc(1, sizeof(*payload));
   payload->ctx = ctx;
   payload->ip = ip;
   payload->kcmd_id = kcmd_id;
   payload->kcmd_va = kcmd_va;
   payload->kcmd_sz = kcmd_sz;
   payload->seg_id = seg_id;
   payload->seg_va = seg_va;
   payload->seg_sz = seg_sz;
   payload->signal_count = cpu_sig_count;
   if (cpu_sig_count > 0) {
      payload->signal_states = malloc(cpu_sig_count * sizeof(*payload->signal_states));
      payload->signal_gens = malloc(cpu_sig_count * sizeof(*payload->signal_gens));
      memcpy(payload->signal_states, cpu_sig_states, cpu_sig_count * sizeof(*payload->signal_states));
      memcpy(payload->signal_gens, cpu_sig_gens, cpu_sig_count * sizeof(*payload->signal_gens));
   }

   pthread_mutex_lock(&ws->global_inflight_mtx);
   ws->global_inflight_count++;
   pthread_mutex_unlock(&ws->global_inflight_mtx);

   pthread_mutex_lock(&ctx->inflight_mtx);
   ctx->inflight_count[ip]++;
   pthread_mutex_unlock(&ctx->inflight_mtx);

   radv_ioaccel_fence_block_t blk_sched = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
      (void)t1;
      (void)t2;
      (void)st;
   });

   radv_ioaccel_fence_block_t blk_comp = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
      (void)t1;
      (void)t2;
      if (st != 0) {
         fprintf(stderr, "radv-ioaccel: GPU submission completed with error status=0x%x on ip=%d\n",
                 st, (int)payload->ip);
      }
      atomic_thread_fence(memory_order_seq_cst);

      for (uint32_t i = 0; i < payload->signal_count; i++) {
         radv_ioaccel_sync_state_signal_gpu_complete(payload->signal_states[i], payload->signal_gens[i]);
         radv_ioaccel_sync_state_unref(payload->signal_states[i]);
      }
      free(payload->signal_states);
      free(payload->signal_gens);

      struct radv_ioaccel_ctx *c = payload->ctx;
      struct radv_ioaccel_winsys *cws = c->ws;
      enum amd_ip_type cip = payload->ip;
      radv_ioaccel_shmem_release(cws, payload->kcmd_id, payload->kcmd_va, payload->kcmd_sz);
      radv_ioaccel_shmem_release(cws, payload->seg_id, payload->seg_va, payload->seg_sz);
      free(payload);

      pthread_mutex_lock(&c->inflight_mtx);
      if (c->inflight_count[cip] > 0)
         c->inflight_count[cip]--;
      pthread_cond_broadcast(&c->inflight_cond);
      pthread_mutex_unlock(&c->inflight_mtx);

      pthread_mutex_lock(&cws->global_inflight_mtx);
      if (cws->global_inflight_count > 0)
         cws->global_inflight_count--;
      if (cws->global_inflight_count == 0)
         pthread_cond_broadcast(&cws->global_inflight_cond);
      pthread_mutex_unlock(&cws->global_inflight_mtx);
   });

   radv_ioaccel_submit_args_t sub;
   memset(&sub, 0, sizeof(sub));
   sub.version = 0;
   sub.count = 1;
   sub.cmds[0].kcmd_shmem_id = kcmd_id;
   sub.cmds[0].seglist_shmem_id = seg_id;
   sub.cmds[0].notify_1 = (uint64_t)(uintptr_t)blk_sched;
   sub.cmds[0].notify_2 = (uint64_t)(uintptr_t)blk_comp;

   for (uint32_t i = 0; i < cpu_sig_count; i++)
      atomic_fetch_add(&cpu_sig_states[i]->refcount, 1);

   atomic_thread_fence(memory_order_seq_cst);
   uint64_t t_cq0 = perf ? cs_mono_ns() : 0;
   IOReturn kr = ws->api.cq_submit(ctx->cq[ip], &sub);
   uint64_t t_cq1 = perf ? cs_mono_ns() : 0;
   for (uint32_t i = 0; i < rsrc_count; i++) {
      if (rsrc_refs[i])
         CFRelease(rsrc_refs[i]);
   }
   pthread_mutex_unlock(&ctx->submit_scratch_mtx);
   for (uint32_t i = 0; i < cpu_sig_count; i++) {
      if (was_deferred) {
         pthread_mutex_lock(&cpu_sig_states[i]->mtx);
         if (cpu_sig_states[i]->deferred_unflushed > 0)
            cpu_sig_states[i]->deferred_unflushed--;
         if (kr == kIOReturnSuccess && cpu_sig_states[i]->is_timeline &&
             cpu_sig_gens[i] > cpu_sig_states[i]->flushed_pending_value)
            cpu_sig_states[i]->flushed_pending_value = cpu_sig_gens[i];
         pthread_mutex_unlock(&cpu_sig_states[i]->mtx);
      }
      if (kr == kIOReturnSuccess)
         radv_ioaccel_sync_state_mark_pending(cpu_sig_states[i], cpu_sig_gens[i]);
      radv_ioaccel_sync_state_unref(cpu_sig_states[i]);
   }
   if (perf && kr == kIOReturnSuccess) {
      cs_perf_record(rsrc_count, t_bp1 - t_bp0, t_snap1 - t_snap0,
                     t_sh1 - t_sh0, t_cq1 - t_cq0, t_cq1 - t_all0, kcmd_hit && seg_hit, is_nop_sync);
   }
   if (kr != kIOReturnSuccess) {
      fprintf(stderr, "radv-ioaccel: IOAccelCommandQueueSubmitCommandBuffers failed: 0x%x\n", kr);
      Block_release(blk_sched);
      Block_release(blk_comp);
      radv_ioaccel_shmem_release(ws, kcmd_id, kcmd_va, kcmd_sz);
      radv_ioaccel_shmem_release(ws, seg_id, seg_va, seg_sz);
      for (uint32_t i = 0; i < payload->signal_count; i++)
         radv_ioaccel_sync_state_unref(payload->signal_states[i]);
      free(payload->signal_states);
      free(payload->signal_gens);
      free(payload);

      pthread_mutex_lock(&ctx->inflight_mtx);
      if (ctx->inflight_count[ip] > 0)
         ctx->inflight_count[ip]--;
      pthread_cond_broadcast(&ctx->inflight_cond);
      pthread_mutex_unlock(&ctx->inflight_mtx);

      pthread_mutex_lock(&ws->global_inflight_mtx);
      if (ws->global_inflight_count > 0)
         ws->global_inflight_count--;
      if (ws->global_inflight_count == 0)
         pthread_cond_broadcast(&ws->global_inflight_cond);
      pthread_mutex_unlock(&ws->global_inflight_mtx);
      return VK_ERROR_DEVICE_LOST;
   }

   return VK_SUCCESS;
}

static bool
batch_reserve_ibs(struct radv_ioaccel_pending_batch *b, uint32_t add)
{
   if (b->ib_count + add <= b->ib_cap)
      return true;
   uint32_t nc = MAX2(16u, MAX2(b->ib_cap * 2u, b->ib_count + add));
   struct radv_ioaccel_ib_desc *p = realloc(b->ibs, nc * sizeof(*p));
   if (!p)
      return false;
   b->ibs = p;
   b->ib_cap = nc;
   return true;
}

static bool
batch_append_wait_ev(struct radv_ioaccel_pending_batch *b, radv_ioaccel_mtlevent_t ev, uint64_t val)
{
   for (uint32_t i = 0; i < b->wait_ev_count; i++) {
      if (b->wait_evs[i].event_name == ev.event_name) {
         if (val > b->wait_vals[i])
            b->wait_vals[i] = val;
         return true;
      }
   }
   if (b->wait_ev_count == b->wait_ev_cap) {
      uint32_t nc = MAX2(8u, b->wait_ev_cap * 2u);
      radv_ioaccel_mtlevent_t *ne = realloc(b->wait_evs, nc * sizeof(*ne));
      uint64_t *nv = realloc(b->wait_vals, nc * sizeof(*nv));
      if (!ne || !nv) {
         if (ne) b->wait_evs = ne;
         if (nv) b->wait_vals = nv;
         return false;
      }
      b->wait_evs = ne;
      b->wait_vals = nv;
      b->wait_ev_cap = nc;
   }
   b->wait_evs[b->wait_ev_count] = ev;
   b->wait_vals[b->wait_ev_count] = val;
   b->wait_ev_count++;
   return true;
}

static bool
batch_append_sig_ev(struct radv_ioaccel_pending_batch *b, radv_ioaccel_mtlevent_t ev, uint64_t val)
{
   for (uint32_t i = 0; i < b->sig_ev_count; i++) {
      if (b->sig_evs[i].event_name == ev.event_name) {
         if (val > b->sig_vals[i])
            b->sig_vals[i] = val;
         return true;
      }
   }
   if (b->sig_ev_count == b->sig_ev_cap) {
      uint32_t nc = MAX2(8u, b->sig_ev_cap * 2u);
      radv_ioaccel_mtlevent_t *ne = realloc(b->sig_evs, nc * sizeof(*ne));
      uint64_t *nv = realloc(b->sig_vals, nc * sizeof(*nv));
      if (!ne || !nv) {
         if (ne) b->sig_evs = ne;
         if (nv) b->sig_vals = nv;
         return false;
      }
      b->sig_evs = ne;
      b->sig_vals = nv;
      b->sig_ev_cap = nc;
   }
   b->sig_evs[b->sig_ev_count] = ev;
   b->sig_vals[b->sig_ev_count] = val;
   b->sig_ev_count++;
   return true;
}

static bool
batch_append_cpu_sig(struct radv_ioaccel_pending_batch *b, struct radv_ioaccel_sync_state *st, uint64_t gen)
{
   if (b->cpu_sig_count == b->cpu_sig_cap) {
      uint32_t nc = MAX2(16u, b->cpu_sig_cap * 2u);
      struct radv_ioaccel_sync_state **ns = realloc(b->cpu_sig_states, nc * sizeof(*ns));
      uint64_t *ng = realloc(b->cpu_sig_gens, nc * sizeof(*ng));
      if (!ns || !ng) {
         if (ns) b->cpu_sig_states = ns;
         if (ng) b->cpu_sig_gens = ng;
         return false;
      }
      b->cpu_sig_states = ns;
      b->cpu_sig_gens = ng;
      b->cpu_sig_cap = nc;
   }
   b->cpu_sig_states[b->cpu_sig_count] = st;
   b->cpu_sig_gens[b->cpu_sig_count] = gen;
   b->cpu_sig_count++;
   return true;
}

/* Caller MUST hold ctx->queue_submit_mtx[ip]. */
static VkResult
flush_pending_batch_locked(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip,
                           enum radv_ioaccel_flush_reason reason)
{
   struct radv_ioaccel_pending_batch *b = &ctx->pending[ip];
   if (!b->active)
      return VK_SUCCESS;

   struct radv_ioaccel_winsys *ws = ctx->ws;
   b->active = false;
   atomic_fetch_sub_explicit(&ws->pending_batch_count, 1u, memory_order_release);

   /* Append pre-recorded GFX10.3 Apple/Metal state-restore postamble IB ONCE at the tail of
    * every real GFX batch so shared [00] HWChannel: GFX never leaks dirty persistent registers
    * into WindowServer. Pure-sync NOP batches touch zero GPU registers and omit gfx_restore_ib.
    */
   if (!b->is_nop_only && ip == AMD_IP_GFX && b->ib_count > 0 && ws->gfx_restore_ib &&
       b->ibs[b->ib_count - 1].channel_idx == RADV_IOACCEL_CHANNEL_GFX) {
      if (batch_reserve_ibs(b, 1u)) {
         b->ibs[b->ib_count].channel_idx = RADV_IOACCEL_CHANNEL_GFX;
         b->ibs[b->ib_count].va = ws->gfx_restore_ib->base.va;
         b->ibs[b->ib_count].cdw = ws->gfx_restore_ib_cdw;
         b->ibs[b->ib_count].rsrc_id = ws->gfx_restore_ib->rsrc_id;
         b->ib_count++;
      }
   }

   VkResult res = VK_SUCCESS;
   uint32_t total_ibs = b->ib_count;
   uint32_t logical_submits = b->submit_count;

   for (uint32_t off = 0; off < total_ibs; ) {
      uint32_t ch = b->ibs[off].channel_idx;
      uint32_t cnt = 1;
      while (cnt < 16u && off + cnt < total_ibs && b->ibs[off + cnt].channel_idx == ch)
         cnt++;

      bool is_first = (off == 0);
      bool is_last = (off + cnt == total_ibs);

      res = submit_ib_chunk(ctx, ip, b->ibs + off, cnt,
                            is_first ? b->wait_ev_count : 0, b->wait_evs, b->wait_vals,
                            is_last ? b->sig_ev_count : 0, b->sig_evs, b->sig_vals,
                            is_last ? b->cpu_sig_count : 0, b->cpu_sig_states, b->cpu_sig_gens,
                            b->is_nop_only, true /* was_deferred */);
      if (res != VK_SUCCESS) {
         if (!is_last) {
            for (uint32_t i = 0; i < b->cpu_sig_count; i++) {
               pthread_mutex_lock(&b->cpu_sig_states[i]->mtx);
               if (b->cpu_sig_states[i]->deferred_unflushed > 0)
                  b->cpu_sig_states[i]->deferred_unflushed--;
               pthread_mutex_unlock(&b->cpu_sig_states[i]->mtx);
               radv_ioaccel_sync_state_unref(b->cpu_sig_states[i]);
            }
         }
         break;
      }
      off += cnt;
   }

   if (cs_perf_enabled() && total_ibs > 0)
      cs_perf_record_coalesce(logical_submits, total_ibs, reason);

   b->ib_count = 0;
   b->wait_ev_count = 0;
   b->sig_ev_count = 0;
   b->cpu_sig_count = 0;
   b->submit_count = 0;
   b->is_nop_only = false;
   b->last_preamble_va = 0;
   return res;
}

VkResult
radv_ioaccel_ctx_flush_ip(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip,
                          enum radv_ioaccel_flush_reason reason)
{
   if (!ctx || (unsigned)ip >= AMD_NUM_IP_TYPES)
      return VK_SUCCESS;
   if (atomic_load_explicit(&ctx->ws->pending_batch_count, memory_order_acquire) == 0)
      return VK_SUCCESS;

   pthread_mutex_lock(&ctx->queue_submit_mtx[ip]);
   VkResult res = flush_pending_batch_locked(ctx, ip, reason);
   pthread_mutex_unlock(&ctx->queue_submit_mtx[ip]);
   return res;
}

void
radv_ioaccel_winsys_flush_all(struct radv_ioaccel_winsys *ws,
                              enum radv_ioaccel_flush_reason reason)
{
   if (!ws || atomic_load_explicit(&ws->pending_batch_count, memory_order_acquire) == 0)
      return;

   pthread_mutex_lock(&ws->ctx_list_mtx);
   list_for_each_entry(struct radv_ioaccel_ctx, ctx, &ws->ctx_list, ws_link) {
      if (atomic_load_explicit(&ws->pending_batch_count, memory_order_acquire) == 0)
         break;
      for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
         if (!ctx->cq[ip])
            continue;
         pthread_mutex_lock(&ctx->queue_submit_mtx[ip]);
         if (ctx->pending[ip].active)
            flush_pending_batch_locked(ctx, (enum amd_ip_type)ip, reason);
         pthread_mutex_unlock(&ctx->queue_submit_mtx[ip]);
      }
   }
   pthread_mutex_unlock(&ws->ctx_list_mtx);
}

void
radv_ioaccel_ctx_fini_pending(struct radv_ioaccel_ctx *ctx)
{
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      struct radv_ioaccel_pending_batch *b = &ctx->pending[ip];
      free(b->ibs);
      free(b->wait_evs);
      free(b->wait_vals);
      free(b->sig_evs);
      free(b->sig_vals);
      free(b->cpu_sig_states);
      free(b->cpu_sig_gens);
      memset(b, 0, sizeof(*b));
   }
}

static VkResult
radv_ioaccel_cs_submit(struct radeon_winsys_ctx *_ctx, const struct radv_winsys_submit_info *submit,
                       uint32_t wait_count, const struct vk_sync_wait *waits, uint32_t signal_count,
                       const struct vk_sync_signal *signals)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   struct radv_ioaccel_winsys *ws = ctx->ws;
   enum amd_ip_type ip = submit->ip_type;
   if (ip >= AMD_NUM_IP_TYPES || !ctx->cq[ip])
      ip = AMD_IP_GFX;

   /* Collect preamble IBs separately from main+postamble IBs so coalesced same-queue
    * submissions without wait barriers can skip redundant initial_preamble_cs.
    */
   struct radv_ioaccel_ib_desc *pream_ibs = NULL;
   unsigned num_pream_ibs = 0, cap_pream_ibs = 0;
   append_cs_list(submit->initial_preamble_cs, submit->initial_preamble_count,
                  &pream_ibs, &num_pream_ibs, &cap_pream_ibs);

   struct radv_ioaccel_ib_desc *body_ibs = NULL;
   unsigned num_body_ibs = 0, cap_body_ibs = 0;
   append_cs_list(submit->cs_array, submit->cs_count, &body_ibs, &num_body_ibs, &cap_body_ibs);
   append_cs_list(submit->postamble_cs, submit->postamble_count, &body_ibs, &num_body_ibs, &cap_body_ibs);

   unsigned total_raw_ibs = num_pream_ibs + num_body_ibs;
   bool is_nop_sync = false;
   struct radv_ioaccel_ib_desc nop_ib_desc;

   if (total_raw_ibs == 0) {
      free(pream_ibs);
      free(body_ibs);
      if (wait_count == 0 && signal_count == 0) {
         if (!ws->base.ctx_wait_idle(_ctx, ip, submit->queue_index))
            return VK_ERROR_DEVICE_LOST;
         return VK_SUCCESS;
      }

      struct radv_ioaccel_bo *nop_bo = (ip == AMD_IP_SDMA) ? ws->nop_ib_sdma : ws->nop_ib_gfx;
      if (nop_bo) {
         nop_ib_desc.channel_idx = ip_to_ioaccel_channel(ip);
         nop_ib_desc.va = nop_bo->base.va;
         nop_ib_desc.cdw = 16u;
         nop_ib_desc.rsrc_id = nop_bo->rsrc_id;
         pream_ibs = NULL;
         num_pream_ibs = 0;
         body_ibs = &nop_ib_desc;
         num_body_ibs = 1;
         total_raw_ibs = 1;
         is_nop_sync = true;
      } else {
         radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_IDLE);
         for (uint32_t i = 0; i < wait_count; i++) {
            struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(waits[i].sync);
            if (st) {
               struct timespec ts;
               clock_gettime(CLOCK_REALTIME, &ts);
               ts.tv_sec += 5;
               pthread_mutex_lock(&st->mtx);
               if (st->is_timeline) {
                  uint64_t wv = waits[i].wait_value;
                  while (wv > 0 && st->value < wv) {
                     if (pthread_cond_timedwait(&st->cond, &st->mtx, &ts) == ETIMEDOUT)
                        break;
                  }
               } else {
                  uint64_t wait_gen = st->gen;
                  while (!st->signaled && st->gen == wait_gen) {
                     if (pthread_cond_timedwait(&st->cond, &st->mtx, &ts) == ETIMEDOUT)
                        break;
                  }
               }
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

   /* Phase 1 (ZERO queue_submit_mtx held -> ABBA-deadlock-free):
    * If any wait targets a cross-queue/cross-context producer whose signal is still buffered
    * in an unflushed pending batch, flush all pending batches first so kernel sees SIGNAL before WAIT.
    */
   if (wait_count > 0 && atomic_load_explicit(&ws->pending_batch_count, memory_order_acquire) > 0) {
      bool need_cross_q_flush = false;
      for (uint32_t i = 0; i < wait_count && !need_cross_q_flush; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(waits[i].sync);
         if (!st)
            continue;
         pthread_mutex_lock(&st->mtx);
         if (st->deferred_unflushed > 0) {
            void *prod_ctx = st->last_sig_ctx;
            int8_t prod_ip = st->last_sig_ip;
            if (st->is_timeline) {
               uint64_t wv = waits[i].wait_value;
               if (wv > 0 && st->value < wv && wv > st->flushed_pending_value) {
                  uint64_t best_val = UINT64_MAX;
                  for (uint32_t k = 0; k < st->tl_count; k++) {
                     uint32_t idx = (st->tl_head + RADV_IOACCEL_TIMELINE_HIST - 1u - k) % RADV_IOACCEL_TIMELINE_HIST;
                     if (st->tl_vals[idx] >= wv && st->tl_vals[idx] < best_val) {
                        best_val = st->tl_vals[idx];
                        prod_ctx = st->tl_ctxs[idx];
                        prod_ip = st->tl_ips[idx];
                     }
                  }
                  if (prod_ctx != (void *)ctx || prod_ip != (int8_t)ip)
                     need_cross_q_flush = true;
               }
            } else if (!st->signaled) {
               if (prod_ctx != (void *)ctx || prod_ip != (int8_t)ip)
                  need_cross_q_flush = true;
            }
         }
         pthread_mutex_unlock(&st->mtx);
         radv_ioaccel_sync_state_unref(st);
      }
      if (need_cross_q_flush)
         radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_CROSS_Q);
   }

   /* Detect multi-channel gang submissions (e.g. ACE follower + GFX leader) */
   uint32_t expected_ch = ip_to_ioaccel_channel(ip);
   bool multi_channel = false;
   for (unsigned i = 0; i < num_pream_ibs && !multi_channel; i++) {
      if (pream_ibs[i].channel_idx != expected_ch)
         multi_channel = true;
   }
   for (unsigned i = 0; i < num_body_ibs && !multi_channel; i++) {
      if (body_ibs[i].channel_idx != expected_ch)
         multi_channel = true;
   }

   /* Phase 2: Serialize all submissions & batch coalescing on (ctx, ip). */
   pthread_mutex_lock(&ctx->queue_submit_mtx[ip]);

   /* Collect external cross-queue GPU Wait Events; omit same-(ctx, ip) redundant MTLEvent waits
    * because IOAccelCommandQueue executes submissions on the same (ctx, ip) in strict FIFO order.
    */
   radv_ioaccel_mtlevent_t *wait_evs = NULL;
   uint64_t *wait_vals = NULL;
   uint32_t wait_ev_count = 0;
   bool prof_has_ext_wait = false;
   bool prof_has_same_ip_wait = false;
   int8_t prof_ext_src_ip = -1;

   if (wait_count > 0) {
      wait_evs = calloc(wait_count, sizeof(*wait_evs));
      wait_vals = calloc(wait_count, sizeof(*wait_vals));
      for (uint32_t i = 0; i < wait_count; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(waits[i].sync);
         if (!st)
            continue;
         pthread_mutex_lock(&st->mtx);
         uint64_t target_ev = 0;
         void *prod_ctx = st->last_sig_ctx;
         int8_t prod_ip = st->last_sig_ip;

         if (st->is_timeline) {
            uint64_t wv = waits[i].wait_value;
            if (wv > 0 && st->value < wv && st->has_ev && st->pending_value >= wv) {
               target_ev = st->ev_val;
               uint64_t best_val = UINT64_MAX;
               for (uint32_t k = 0; k < st->tl_count; k++) {
                  uint32_t idx = (st->tl_head + RADV_IOACCEL_TIMELINE_HIST - 1u - k) % RADV_IOACCEL_TIMELINE_HIST;
                  if (st->tl_vals[idx] >= wv && st->tl_vals[idx] < best_val) {
                     best_val = st->tl_vals[idx];
                     target_ev = st->tl_evs[idx];
                     prod_ctx = st->tl_ctxs[idx];
                     prod_ip = st->tl_ips[idx];
                  }
               }
            }
         } else if (!st->signaled && st->has_ev && st->ev_pending && st->ev_val > 0) {
            target_ev = st->ev_val;
         }

         if (target_ev > 0) {
            if (prod_ctx == (void *)ctx && prod_ip == (int8_t)ip) {
               /* Strictly redundant intra-queue FIFO wait — omit MTLEvent round-trip */
               prof_has_same_ip_wait = true;
            } else {
               wait_evs[wait_ev_count] = st->ev;
               wait_vals[wait_ev_count] = target_ev;
               wait_ev_count++;
               prof_has_ext_wait = true;
               prof_ext_src_ip = prod_ip;
            }
         }
         pthread_mutex_unlock(&st->mtx);
         radv_ioaccel_sync_state_unref(st);
      }
   }

   if (cs_perf_enabled()) {
      cs_perf_record_submit_profile(ip, is_nop_sync, total_raw_ibs,
                                    num_pream_ibs > 0,
                                    prof_has_ext_wait, prof_ext_src_ip,
                                    prof_has_same_ip_wait);
   }

   /* Prepare GPU Signal Events + deferred-tagged CPU completion refs.
    * Mark pending_value / ev_pending immediately so Mesa's VK_SYNC_WAIT_PENDING fast poll
    * succeeds for subsequent same-queue submits without breaking coalescing; track
    * deferred_unflushed so any CPU wait/poll or cross-queue submit flushes before blocking.
    */
   radv_ioaccel_mtlevent_t *sig_evs = NULL;
   uint64_t *sig_vals = NULL;
   uint32_t sig_ev_count = 0;
   struct radv_ioaccel_sync_state **cpu_sig_states = NULL;
   uint64_t *cpu_sig_gens = NULL;
   uint32_t cpu_sig_count = 0;

   if (signal_count > 0) {
      sig_evs = calloc(signal_count, sizeof(*sig_evs));
      sig_vals = calloc(signal_count, sizeof(*sig_vals));
      cpu_sig_states = calloc(signal_count, sizeof(*cpu_sig_states));
      cpu_sig_gens = calloc(signal_count, sizeof(*cpu_sig_gens));
      for (uint32_t i = 0; i < signal_count; i++) {
         struct radv_ioaccel_sync_state *st = radv_ioaccel_sync_get_state_ref(signals[i].sync);
         if (!st)
            continue;
         radv_ioaccel_sync_state_ensure_event(st, ws);
         pthread_mutex_lock(&st->mtx);
         st->ws = ws;
         st->last_sig_ctx = (void *)ctx;
         st->last_sig_ip = (int8_t)ip;
         st->deferred_unflushed++;
         uint64_t target_tag;
         if (st->is_timeline) {
            target_tag = signals[i].signal_value;
            if (target_tag > st->pending_value) {
               st->pending_value = target_tag;
               pthread_cond_broadcast(&st->cond);
            }
            if (st->has_ev && target_tag > 0) {
               st->ev_val++;
               uint32_t slot = st->tl_head;
               st->tl_vals[slot] = target_tag;
               st->tl_evs[slot] = st->ev_val;
               st->tl_ctxs[slot] = (void *)ctx;
               st->tl_ips[slot] = (int8_t)ip;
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
            st->ev_pending = true;
            pthread_cond_broadcast(&st->cond);
            if (st->has_ev) {
               st->ev_val++;
               sig_evs[sig_ev_count] = st->ev;
               sig_vals[sig_ev_count] = st->ev_val;
               sig_ev_count++;
            }
         }
         pthread_mutex_unlock(&st->mtx);
         cpu_sig_states[cpu_sig_count] = st; /* transfers ref to batch */
         cpu_sig_gens[cpu_sig_count] = target_tag;
         cpu_sig_count++;
      }
   }

   /* Pure-sync wait with zero external wait events and zero signals: complete no-op! */
   if (is_nop_sync && wait_ev_count == 0 && sig_ev_count == 0 && cpu_sig_count == 0) {
      if (cs_perf_enabled())
         cs_perf_record(0, 0, 0, 0, 0, 0, true, true);
      pthread_mutex_unlock(&ctx->queue_submit_mtx[ip]);
      free(wait_evs);
      free(wait_vals);
      free(sig_evs);
      free(sig_vals);
      free(cpu_sig_states);
      free(cpu_sig_gens);
      return VK_SUCCESS;
   }

   struct radv_ioaccel_pending_batch *b = &ctx->pending[ip];
   bool coalesce_en = cs_coalesce_enabled() && (ip != AMD_IP_SDMA) && !multi_channel;
   VkResult res = VK_SUCCESS;

   /* Decide whether existing pending batch must be flushed BEFORE appending this submission */
   if (b->active) {
      if (wait_ev_count > 0) {
         res = flush_pending_batch_locked(ctx, ip, RADV_IOACCEL_FLUSH_EXT_WAIT);
      } else if (!coalesce_en) {
         res = flush_pending_batch_locked(ctx, ip, RADV_IOACCEL_FLUSH_IMMEDIATE);
      } else {
         /* Compute how many IBs this submission will add if coalesced */
         uint64_t pream_va = (num_pream_ibs == 1) ? pream_ibs[0].va : 0;
         bool skip_pream = (!b->is_nop_only && wait_count == 0 && num_pream_ibs == 1 &&
                            pream_va != 0 && pream_va == b->last_preamble_va);
         bool skip_nop = (is_nop_sync && !b->is_nop_only);
         uint32_t add_ibs = skip_nop ? 0u : ((skip_pream ? 0u : num_pream_ibs) + num_body_ibs);

         if (b->submit_count >= RADV_IOACCEL_MAX_COALESCE_SUBMITS ||
             (add_ibs > 0 && b->ib_count + add_ibs > RADV_IOACCEL_MAX_COALESCE_IBS)) {
            res = flush_pending_batch_locked(ctx, ip, RADV_IOACCEL_FLUSH_LIMIT);
         }
      }
   }

   if (res != VK_SUCCESS) {
      for (uint32_t i = 0; i < cpu_sig_count; i++) {
         pthread_mutex_lock(&cpu_sig_states[i]->mtx);
         if (cpu_sig_states[i]->deferred_unflushed > 0)
            cpu_sig_states[i]->deferred_unflushed--;
         pthread_mutex_unlock(&cpu_sig_states[i]->mtx);
         radv_ioaccel_sync_state_unref(cpu_sig_states[i]);
      }
      pthread_mutex_unlock(&ctx->queue_submit_mtx[ip]);
      free(wait_evs);
      free(wait_vals);
      free(sig_evs);
      free(sig_vals);
      free(cpu_sig_states);
      free(cpu_sig_gens);
      free(pream_ibs);
      if (!is_nop_sync)
         free(body_ibs);
      return res;
   }

   /* Append this submission into ctx->pending[ip] */
   bool was_active = b->active;
   if (!was_active) {
      b->active = true;
      b->is_nop_only = is_nop_sync;
      b->last_preamble_va = 0;
      atomic_fetch_add_explicit(&ws->pending_batch_count, 1u, memory_order_release);
   } else if (!is_nop_sync) {
      b->is_nop_only = false;
   }

   uint64_t pream_va = (num_pream_ibs == 1) ? pream_ibs[0].va : 0;
   bool skip_pream = (was_active && !b->is_nop_only && wait_count == 0 && num_pream_ibs == 1 &&
                      pream_va != 0 && pream_va == b->last_preamble_va);
   bool skip_nop = (was_active && is_nop_sync && !b->is_nop_only);

   if (!skip_nop) {
      uint32_t add_pream = skip_pream ? 0u : num_pream_ibs;
      uint32_t add_total = add_pream + num_body_ibs;
      if (batch_reserve_ibs(b, add_total)) {
         if (add_pream > 0) {
            memcpy(b->ibs + b->ib_count, pream_ibs, add_pream * sizeof(*pream_ibs));
            b->ib_count += add_pream;
            if (num_pream_ibs == 1 && wait_count == 0)
               b->last_preamble_va = pream_va;
         }
         if (num_body_ibs > 0) {
            memcpy(b->ibs + b->ib_count, body_ibs, num_body_ibs * sizeof(*body_ibs));
            b->ib_count += num_body_ibs;
         }
      }
   }

   for (uint32_t i = 0; i < wait_ev_count; i++)
      batch_append_wait_ev(b, wait_evs[i], wait_vals[i]);
   for (uint32_t i = 0; i < sig_ev_count; i++)
      batch_append_sig_ev(b, sig_evs[i], sig_vals[i]);
   for (uint32_t i = 0; i < cpu_sig_count; i++)
      batch_append_cpu_sig(b, cpu_sig_states[i], cpu_sig_gens[i]);
   b->submit_count++;

   /* Immediately flush if coalescing is disabled, SDMA/multi-channel, or batch limit reached */
   if (!coalesce_en) {
      res = flush_pending_batch_locked(ctx, ip, RADV_IOACCEL_FLUSH_IMMEDIATE);
   } else if (b->submit_count >= RADV_IOACCEL_MAX_COALESCE_SUBMITS ||
              b->ib_count >= RADV_IOACCEL_MAX_COALESCE_IBS) {
      res = flush_pending_batch_locked(ctx, ip, RADV_IOACCEL_FLUSH_LIMIT);
   }

   pthread_mutex_unlock(&ctx->queue_submit_mtx[ip]);

   free(wait_evs);
   free(wait_vals);
   free(sig_evs);
   free(sig_vals);
   free(cpu_sig_states);
   free(cpu_sig_gens);
   free(pream_ibs);
   if (!is_nop_sync)
      free(body_ibs);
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

void
radv_ioaccel_cs_init_restore_ib(struct radv_ioaccel_winsys *ws)
{
   struct radeon_winsys_bo *rbo = NULL;
   VkResult res = ws->base.buffer_create(&ws->base, 4096u, 256u, RADEON_DOMAIN_GTT,
                                         RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_NO_INTERPROCESS_SHARING,
                                         RADV_BO_PRIORITY_CS, 0, &rbo);
   if (res != VK_SUCCESS || !rbo)
      return;

   struct radv_ioaccel_bo *bo = radv_ioaccel_bo(rbo);
   uint32_t *buf = (uint32_t *)bo->cpu_ptr;
   if (!buf) {
      ws->base.buffer_destroy(&ws->base, rbo);
      return;
   }

   uint32_t cdw = 0;

   /* NOTE (P1-C): On GFX10.3, SET_CONTEXT_REG automatically rolls hardware context banks,
    * SET_SH_REG is SPI-latched per draw/dispatch launch, and GE_PC_ALLOC / GE_USER_VGPR_EN /
    * VGT_INSTANCE_BASE_ID are GE-latched per draw (matching Mesa radv_cmd_buffer.c inline
    * emissions). Omitting PS_PARTIAL_FLUSH + CS_PARTIAL_FLUSH here eliminates 32-35 forced
    * full-GPU wave drains per frame while still restoring every persistent Metal register
    * before kernel EOP / WindowServer switch.
    */

   /* Restore persistent GFX10.3 context registers that RADV modifies (in gfx_init or draws)
    * but AMDRadeonX6000MTLDriver RenderEncoder/Pipeline/Blt paths do not re-emit per pass.
    * NOTE: TA_BC_BASE_ADDR/_HI are intentionally NOT touched (skipped in ac_cmdbuf.c on __APPLE__)
    * so Metal's one-time border-color table pointer is preserved intact.
    */
   emit_restore_ctx1(buf, &cdw, R_028000_DB_RENDER_CONTROL, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028020_DB_DEPTH_BOUNDS_MIN, 0x00000000u, 0x3F800000u); /* 0.0f, 1.0f */
   emit_restore_ctx1(buf, &cdw, R_028038_DB_DFSM_CONTROL, 0x00000002u); /* PUNCHOUT_MODE(FORCE_OFF) */
   emit_restore_ctx1(buf, &cdw, R_028064_DB_VRS_OVERRIDE_CNTL, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028234_PA_SU_HARDWARE_SCREEN_OFFSET, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028424_CB_DCC_CONTROL, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_0286D4_SPI_INTERP_CONTROL_0, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028828_PA_SU_LINE_STIPPLE_SCALE, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_02882C_PA_SU_PRIM_FILTER_CNTL, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028A0C_PA_SC_LINE_STIPPLE, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028A40_VGT_GS_MODE, 0x00000000u, 0x00000000u); /* + VGT_GS_ONCHIP_CNTL */
   emit_restore_ctx1(buf, &cdw, R_028A94_VGT_MULTI_PRIM_IB_RESET_EN, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028AA0_VGT_INSTANCE_STEP_RATE_0, 0x00000001u, 0x00000001u);
   emit_restore_ctx1(buf, &cdw, R_028B54_VGT_SHADER_STAGES_EN, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028B94_VGT_STRMOUT_CONFIG, 0x00000000u, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028BD4_PA_SC_CENTROID_PRIORITY_0, 0x00000000u, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028BDC_PA_SC_LINE_CNTL, 0x00000000u);
   emit_restore_ctx1(buf, &cdw, R_028C40_PA_SC_SHADER_CONTROL, 0x00000000u);
   emit_restore_ctx2(buf, &cdw, R_028C58_VGT_VERTEX_REUSE_BLOCK_CNTL, 0x0000000Eu, 0x00000010u);

   /* Restore SH registers modified by RADV dynamic pipeline/compute binds */
   emit_restore_sh1(buf, &cdw, R_00B004_SPI_SHADER_PGM_RSRC4_PS, 0x0000FFFFu);
   emit_restore_sh1(buf, &cdw, R_00B118_SPI_SHADER_PGM_RSRC3_VS, 0x003FFFFFu);
   emit_restore_sh1(buf, &cdw, R_00B204_SPI_SHADER_PGM_RSRC4_GS, 0x0000FFFFu);
   emit_restore_sh1(buf, &cdw, R_00B21C_SPI_SHADER_PGM_RSRC3_GS, 0x003FFFFFu);
   buf[cdw++] = PKT3(PKT3_SET_SH_REG, 3, 0);
   buf[cdw++] = (R_00B810_COMPUTE_START_X - SI_SH_REG_OFFSET) >> 2;
   buf[cdw++] = 0x00000000u;
   buf[cdw++] = 0x00000000u;
   buf[cdw++] = 0x00000000u;
   emit_restore_sh1(buf, &cdw, R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE, 0x00000000u);

   /* Restore UCONFIG registers modified by RADV draws / NGG */
   emit_restore_ucfg1(buf, &cdw, R_030968_VGT_INSTANCE_BASE_ID, 0x00000000u);
   emit_restore_ucfg1(buf, &cdw, R_030980_GE_PC_ALLOC, 0x00000000u);
   emit_restore_ucfg1(buf, &cdw, R_030988_GE_USER_VGPR_EN, 0x00000000u);

   /* Pad to 64-byte (16-DW) boundary */
   while (cdw & 0xfu)
      buf[cdw++] = PKT3_NOP_PAD;

   ws->gfx_restore_ib = bo;
   ws->gfx_restore_ib_cdw = cdw;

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

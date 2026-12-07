/*
 * AccelVK Clean-Room IOAccelerator Winsys for Mesa RADV (macOS x86_64)
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef RADV_IOACCEL_WINSYS_H
#define RADV_IOACCEL_WINSYS_H

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "ac_gpu_info.h"
#include "radv_radeon_winsys.h"
#include "util/list.h"
#include "util/vma.h"
#include "vk_sync.h"

/* Public winsys info structure expected by radv_physical_device.c */
struct radeon_winsys_info {
   struct radeon_info base;
   struct vk_sync_type syncobj_sync_type;
   uint32_t global_priority_mask;
};

VkResult radv_ioaccel_winsys_query_info(bool cache_compat, struct radeon_winsys_info *info);
VkResult radv_ioaccel_winsys_create(const struct radeon_info *info, struct radeon_winsys **out_ws);

/* IOAccelerator Clean-Room ABI definitions (empirically verified in Gate 0-3A) */
#define RADV_IOACCEL_NEW_RESOURCE_ARGS_SIZE 0x988u
#define RADV_IOACCEL_HW_INFO_SIZE           0x204u /* 516 bytes, sel 0x100 */
#define RADV_IOACCEL_CHANNEL_GFX            1u
#define RADV_IOACCEL_CHANNEL_COMPUTE        2u
#define RADV_IOACCEL_CHANNEL_SDMA0          3u
#define RADV_IOACCEL_KCMD_SIGNAL_EVENT      6u
#define RADV_IOACCEL_KCMD_WAIT_EVENT        7u
#define RADV_IOACCEL_WAIT_TIMEOUT_NS        (5ULL * 1000000000ULL)

typedef struct __attribute__((packed)) {
   uint32_t type;             /* +0x00: 0x00 = Shared SysMem, 0x40 = Private VRAM */
   uint32_t cache_mode;       /* +0x04: 0x00 = Default WB, 0x400 = WC */
   uint16_t plane_width;      /* +0x08: 1 */
   uint16_t plane_height;     /* +0x0a: 1 */
   uint16_t plane_bpe;        /* +0x0c: 1 */
   uint16_t _pad0e;
   uint64_t vid_mem_size;     /* +0x10: VRAM size */
   uint64_t sys_mem_size;     /* +0x18: SysMem backing size */
   uint8_t  faces;            /* +0x20: 1 */
   uint8_t  mipmaps;          /* +0x21: 1 */
   uint8_t  samples;          /* +0x22: 0 */
   uint8_t  usage;            /* +0x23: 1 */
   uint32_t flags;            /* +0x24: 0x40 shared, 0x2470 private VRAM */
   uint64_t _pad28;
   uint64_t gpu_va_hint;      /* +0x30: optional fixed GPU VA */
   uint64_t gpu_va_len;       /* +0x38: optional fixed GPU VA length */
   uint64_t client_addr;      /* +0x40 */
   uint64_t client_addr2;     /* +0x48 */
   uint64_t vid_mem_size2;    /* +0x50 */
   uint64_t sys_mem_size2;    /* +0x58 */
   uint8_t  _pad60[0x0a];
   uint8_t  amd_storage_cls;  /* +0x6a: 0x04 Private VRAM, 0x00 Shared */
   uint8_t  _pad6b[0x3d];
   uint64_t amd_vid_mem_size; /* +0xa8 */
   uint8_t  _padb0[0x50];
   uint32_t amd_is_vram;      /* +0x100: 1 Private VRAM, 0 Shared */
   uint32_t amd_buf_flags;    /* +0x104: 0x1000 */
   uint8_t  _pad108[0x880];
} radv_ioaccel_new_rsrc_args_t;

typedef struct __attribute__((packed)) {
   uint32_t version;
   uint32_t count;
   struct __attribute__((packed)) {
      uint32_t kcmd_shmem_id;
      uint32_t seglist_shmem_id;
      uint64_t notify_1;
      uint64_t notify_2;
   } cmds[1];
} radv_ioaccel_submit_args_t;

typedef struct __attribute__((packed)) {
   uint64_t seglist_id;
   uint32_t count;
   uint32_t flags_or_len;
} radv_ioaccel_seglist_hdr_t;

typedef struct __attribute__((packed)) {
   uint32_t start_offset;
   uint32_t end_offset;
} radv_ioaccel_kcmd_range_t;

typedef struct __attribute__((packed)) {
   uint64_t kernel_command_id;
   uint32_t kcmd_start_offset;
   uint32_t kcmd_end_offset;
   uint32_t total_resources;
   uint32_t resource_group_count;
} radv_ioaccel_seg_rsrc_hdr_t;

typedef struct __attribute__((packed)) {
   uint32_t resource_id[6];
   uint64_t resource_size[6];
   uint16_t resource_flags[6];
   uint16_t next_group;
   uint16_t count;
} radv_ioaccel_rsrc_group_t;

typedef struct __attribute__((packed)) {
   uint32_t type;            /* 0x10000 */
   uint32_t size;            /* 0x10 */
   uint32_t channel_idx;     /* 1=GFX, 2=Compute/ACE, 3..6=SDMA */
   uint32_t ext_noop_offset; /* 0 */
} radv_ioaccel_kcmd_set_channel_t;

typedef struct __attribute__((packed)) {
   uint32_t type;            /* 0x10001 */
   uint32_t size;            /* 0x20 */
   uint64_t ib_gpu_addr;
   uint32_t ib_size_dwords;
   uint32_t resource_id;
   uint64_t flags;
} radv_ioaccel_kcmd_submit_ib_t;

typedef struct __attribute__((packed)) {
   uint32_t type;            /* 6=Signal, 7=Wait */
   uint32_t size;            /* 0x18 */
   uint32_t event_name;
   uint32_t reserved;
   uint64_t value;
} radv_ioaccel_kcmd_event_t;

typedef struct __attribute__((packed)) {
   uint32_t event_name;
   uint32_t _pad04;
   uint64_t global_trace_id;
   uint64_t options;
} radv_ioaccel_mtlevent_t;

typedef void (^radv_ioaccel_fence_block_t)(uint64_t ts1, uint64_t ts2, uint32_t status);

typedef CFTypeRef    (*pfn_IOAccelDeviceCreate)(io_service_t);
typedef io_connect_t (*pfn_IOAccelDeviceGetConnect)(CFTypeRef);
typedef IOReturn     (*pfn_IOAccelDeviceGetConfig64)(CFTypeRef, uint32_t *, uint32_t *, uint64_t *, uint64_t *, uint32_t *);
typedef CFTypeRef    (*pfn_IOAccelSharedCreate)(CFTypeRef);
typedef io_connect_t (*pfn_IOAccelSharedGetConnect)(CFTypeRef);
typedef IOReturn     (*pfn_IOAccelSharedCreateDeviceShmem)(CFTypeRef, uint32_t, void **, uint32_t *, uint32_t *);
typedef IOReturn     (*pfn_IOAccelSharedDestroyDeviceShmem)(CFTypeRef, uint32_t);
typedef CFTypeRef    (*pfn_IOAccelResourceCreate)(CFTypeRef, const void *, size_t);
typedef uint64_t     (*pfn_IOAccelResourceGetGPUVA)(CFTypeRef);
typedef void *       (*pfn_IOAccelResourceGetDataBytes)(CFTypeRef);
typedef void *       (*pfn_IOAccelResourceGetClientShared)(CFTypeRef, void **);
typedef CFTypeRef    (*pfn_IOAccelCommandQueueCreateWithQoS)(CFTypeRef, uint32_t);
typedef void         (*pfn_IOAccelCommandQueueSetDispatchQueue)(CFTypeRef, dispatch_queue_t);
typedef IOReturn     (*pfn_IOAccelCommandQueueSubmitCommandBuffers)(CFTypeRef, const radv_ioaccel_submit_args_t *);

typedef struct {
   void *lib;
   pfn_IOAccelDeviceCreate                     dev_create;
   pfn_IOAccelDeviceGetConnect                 dev_connect;
   pfn_IOAccelDeviceGetConfig64                dev_get_config64;
   pfn_IOAccelSharedCreate                     sh_create;
   pfn_IOAccelSharedGetConnect                 sh_connect;
   pfn_IOAccelSharedCreateDeviceShmem          shmem_new;
   pfn_IOAccelSharedDestroyDeviceShmem         shmem_del;
   pfn_IOAccelResourceCreate                   res_create;
   pfn_IOAccelResourceGetGPUVA                 res_gpuva;
   pfn_IOAccelResourceGetDataBytes             res_cpu;
   pfn_IOAccelResourceGetClientShared          res_cshared;
   pfn_IOAccelCommandQueueCreateWithQoS        cq_create;
   pfn_IOAccelCommandQueueSetDispatchQueue     cq_setdq;
   pfn_IOAccelCommandQueueSubmitCommandBuffers cq_submit;
} radv_ioaccel_api_t;

enum radv_ioaccel_vma_heap_id {
   RADV_IOACCEL_VMA_NONE = 0,
   RADV_IOACCEL_VMA_32BIT = 1,
   RADV_IOACCEL_VMA_64BIT = 2,
};

#define RADV_IOACCEL_SLAB_SIZE       (4u * 1024u * 1024u) /* 4 MiB parent slab */
#define RADV_IOACCEL_SLAB_MAX_ALLOC  (256u * 1024u)       /* suballocate BOs <= 256 KiB */
#define RADV_IOACCEL_SLAB_MAX_ALIGN  (64u * 1024u)        /* up to 64 KiB alignment */
#define RADV_IOACCEL_SLAB_MAX_CACHED 2u                   /* keep up to 2 empty slabs per pool */

enum radv_ioaccel_slab_pool_id {
   RADV_IOACCEL_SLAB_CS_IB = 0,   /* GTT WB 64-bit, CS IBs only (flags=0x0 in ResourceGroup) */
   RADV_IOACCEL_SLAB_GTT_WB = 1,  /* GTT WB 64-bit, general data */
   RADV_IOACCEL_SLAB_GTT_WC = 2,  /* GTT WC 64-bit, upload data */
   RADV_IOACCEL_SLAB_GTT_32 = 3,  /* GTT WB 32-bit, descriptors/events/pipelines */
   RADV_IOACCEL_SLAB_VRAM_64 = 4, /* Private VRAM 64-bit */
   RADV_IOACCEL_SLAB_VRAM_32 = 5, /* Private VRAM 32-bit */
   RADV_IOACCEL_SLAB_NUM_POOLS = 6,
};

struct radv_ioaccel_slab;

struct radv_ioaccel_bo {
   struct radeon_winsys_bo base;
   CFTypeRef ref;
   void *cpu_ptr;
   uint32_t rsrc_id;
   uint64_t alloc_size;
   bool is_vram;
   uint8_t vma_heap_id;
   uint64_t vma_addr;
   uint64_t vma_size;
   struct radv_ioaccel_slab *parent_slab; /* non-NULL for slab sub-allocations */
   uint64_t slab_sub_size;
   struct list_head global_link;
};

struct radv_ioaccel_slab {
   struct radv_ioaccel_bo *parent_bo; /* real IOAccelResource tracked on ws->bo_list */
   struct util_vma_heap sub_heap;     /* manages [parent_bo->base.va, +RADV_IOACCEL_SLAB_SIZE) */
   uint32_t active_allocs;
   uint8_t pool_id;
   struct list_head link;
};

#define RADV_IOACCEL_SHMEM_POOL_MAX       64u
#define RADV_IOACCEL_MAX_COALESCE_IBS     15u /* leaves 1 slot for gfx_restore_ib (<= 16 IB1s/cq_submit) */
#define RADV_IOACCEL_MAX_COALESCE_SUBMITS 8u  /* max submits coalesced per cq_submit */

enum radv_ioaccel_flush_reason {
   RADV_IOACCEL_FLUSH_LIMIT = 0,
   RADV_IOACCEL_FLUSH_EXT_WAIT = 1,
   RADV_IOACCEL_FLUSH_CROSS_Q = 2,
   RADV_IOACCEL_FLUSH_CPU_WAIT = 3,
   RADV_IOACCEL_FLUSH_PRESENT = 4,
   RADV_IOACCEL_FLUSH_IDLE = 5,
   RADV_IOACCEL_FLUSH_BUF_DESTROY = 6,
   RADV_IOACCEL_FLUSH_IMMEDIATE = 7,
   RADV_IOACCEL_FLUSH_NUM_REASONS = 8,
};

struct radv_ioaccel_ib_desc {
   uint32_t channel_idx;
   uint64_t va;
   uint32_t cdw;
   uint32_t rsrc_id;
};

struct radv_ioaccel_sync_state;

struct radv_ioaccel_pending_batch {
   bool active;
   bool is_nop_only;
   uint32_t submit_count;
   uint64_t last_preamble_va;

   struct radv_ioaccel_ib_desc *ibs;
   uint32_t ib_count;
   uint32_t ib_cap;

   radv_ioaccel_mtlevent_t *wait_evs;
   uint64_t *wait_vals;
   uint32_t wait_ev_count;
   uint32_t wait_ev_cap;

   radv_ioaccel_mtlevent_t *sig_evs;
   uint64_t *sig_vals;
   uint32_t sig_ev_count;
   uint32_t sig_ev_cap;

   struct radv_ioaccel_sync_state **cpu_sig_states;
   uint64_t *cpu_sig_gens;
   uint32_t cpu_sig_count;
   uint32_t cpu_sig_cap;
};

typedef struct {
   uint32_t id;
   void *va;
   uint32_t size;
} radv_ioaccel_shmem_entry_t;

struct radv_ioaccel_winsys {
   struct radeon_winsys base;
   struct radeon_info info;
   radv_ioaccel_api_t api;
   io_service_t svc;
   CFTypeRef dev;
   CFTypeRef shared;

   pthread_mutex_t bo_list_mtx;
   struct list_head bo_list;
   uint32_t bo_count;

   /* 4 MiB Slab Suballocator pools for small (<= 256 KiB) BOs:
    * Only parent slabs live on ws->bo_list and in IOAccelResourceGroup, safely
    * cutting per-submit resource counts by ~80% with zero VMPT contract violation.
    */
   pthread_mutex_t slab_mtx;
   struct list_head slab_pools[RADV_IOACCEL_SLAB_NUM_POOLS];
   uint32_t slab_empty_count[RADV_IOACCEL_SLAB_NUM_POOLS];

   atomic_uint_fast64_t allocated_vram;
   atomic_uint_fast64_t allocated_gtt;

   pthread_mutex_t va_mtx;
   struct util_vma_heap va_heap_32bit;
   struct util_vma_heap va_heap_64bit;

   pthread_mutex_t global_inflight_mtx;
   pthread_cond_t global_inflight_cond;
   uint64_t global_inflight_count;

   /* Reusable device shmem pool for kcmd/seg buffers (eliminates per-submit shmem_new/del traps) */
   pthread_mutex_t shmem_pool_mtx;
   radv_ioaccel_shmem_entry_t shmem_pool[RADV_IOACCEL_SHMEM_POOL_MAX];
   uint32_t shmem_pool_count;

   /* Pre-recorded GFX10.3 postamble IB restoring shared-ring persistent registers for Metal/WindowServer */
   struct radv_ioaccel_bo *gfx_restore_ib;
   uint32_t gfx_restore_ib_cdw;

   /* Pre-recorded 64-byte (16-DW) NOP IBs for pure-sync (num_ibs == 0) async MTLEvent relays */
   struct radv_ioaccel_bo *nop_ib_gfx;
   struct radv_ioaccel_bo *nop_ib_sdma;

   /* Active contexts list & pending coalesced batch counter for deadlock-free global flush */
   pthread_mutex_t ctx_list_mtx;
   struct list_head ctx_list;
   atomic_uint_fast32_t pending_batch_count;
};

struct radv_ioaccel_ctx {
   struct radv_ioaccel_winsys *ws;
   struct list_head ws_link;
   CFTypeRef cq[AMD_NUM_IP_TYPES];
   dispatch_queue_t dq[AMD_NUM_IP_TYPES];

   pthread_mutex_t inflight_mtx;
   pthread_cond_t inflight_cond;
   uint64_t inflight_count[AMD_NUM_IP_TYPES];

   /* Per-IP submission serialization & deferred same-queue coalescing batch */
   pthread_mutex_t queue_submit_mtx[AMD_NUM_IP_TYPES];
   struct radv_ioaccel_pending_batch pending[AMD_NUM_IP_TYPES];

   /* Per-context reusable BO-snapshot arrays (eliminates 4x malloc/free per submit_ib_chunk) */
   pthread_mutex_t submit_scratch_mtx;
   uint32_t *rsrc_ids;
   uint64_t *rsrc_sizes;
   uint16_t *rsrc_flags;
   CFTypeRef *rsrc_refs;
   uint32_t rsrc_cap;
};

#define RADV_IOACCEL_TIMELINE_HIST 32u

struct radv_ioaccel_sync_state {
   atomic_int refcount;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   bool is_timeline;
   bool signaled;          /* binary mode */
   uint64_t gen;           /* binary mode */
   uint64_t value;                 /* timeline mode: completed value */
   uint64_t flushed_pending_value; /* timeline mode: highest value already sent to cq_submit */
   uint64_t pending_value;         /* timeline mode: highest buffered, submitted, or completed value */

   struct radv_ioaccel_winsys *ws;
   radv_ioaccel_mtlevent_t ev;
   bool has_ev;
   bool ev_pending;
   uint64_t ev_val;
   int8_t last_sig_ip; /* -1 if unknown/CPU, else enum amd_ip_type */
   void *last_sig_ctx;
   uint32_t deferred_unflushed; /* buffered signals in unflushed pending batches */

   /* Ring mapping submitted timeline values -> MTLEvent counter values + producer (ctx, ip) */
   uint64_t tl_vals[RADV_IOACCEL_TIMELINE_HIST];
   uint64_t tl_evs[RADV_IOACCEL_TIMELINE_HIST];
   void *tl_ctxs[RADV_IOACCEL_TIMELINE_HIST];
   int8_t tl_ips[RADV_IOACCEL_TIMELINE_HIST];
   uint32_t tl_head;
   uint32_t tl_count;
};

struct radv_ioaccel_sync {
   struct vk_sync base;
   struct radv_ioaccel_sync_state *state;
};

static inline struct radv_ioaccel_winsys *
radv_ioaccel_winsys(struct radeon_winsys *base)
{
   return (struct radv_ioaccel_winsys *)base;
}

static inline struct radv_ioaccel_bo *
radv_ioaccel_bo(struct radeon_winsys_bo *base)
{
   return (struct radv_ioaccel_bo *)base;
}

static inline struct radv_ioaccel_ctx *
radv_ioaccel_ctx(struct radeon_winsys_ctx *base)
{
   return (struct radv_ioaccel_ctx *)base;
}

bool radv_ioaccel_api_load(radv_ioaccel_api_t *api);
void radv_ioaccel_api_unload(radv_ioaccel_api_t *api);
IOReturn radv_ioaccel_mtlevent_create(struct radv_ioaccel_winsys *ws, radv_ioaccel_mtlevent_t *out_ev);
IOReturn radv_ioaccel_mtlevent_destroy(struct radv_ioaccel_winsys *ws, const radv_ioaccel_mtlevent_t *ev);

extern const struct vk_sync_type radv_ioaccel_sync_type;
struct radv_ioaccel_sync_state *radv_ioaccel_sync_get_state_ref(struct vk_sync *sync);
void radv_ioaccel_sync_state_unref(struct radv_ioaccel_sync_state *st);
void radv_ioaccel_sync_state_signal_cpu(struct radv_ioaccel_sync_state *st, uint64_t value);
void radv_ioaccel_sync_state_mark_pending(struct radv_ioaccel_sync_state *st, uint64_t target_gen_or_val);
void radv_ioaccel_sync_state_signal_gpu_complete(struct radv_ioaccel_sync_state *st, uint64_t target_gen_or_val);
bool radv_ioaccel_sync_state_ensure_event(struct radv_ioaccel_sync_state *st, struct radv_ioaccel_winsys *ws);

void radv_ioaccel_cs_init_functions(struct radv_ioaccel_winsys *ws);
void radv_ioaccel_cs_init_restore_ib(struct radv_ioaccel_winsys *ws);
void radv_ioaccel_cs_fini_restore_ib(struct radv_ioaccel_winsys *ws);
VkResult radv_ioaccel_ctx_flush_ip(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip,
                                   enum radv_ioaccel_flush_reason reason);
void radv_ioaccel_winsys_flush_all(struct radv_ioaccel_winsys *ws,
                                   enum radv_ioaccel_flush_reason reason);
void radv_ioaccel_ctx_fini_pending(struct radv_ioaccel_ctx *ctx);

VkResult radv_ioaccel_winsys_import_iosurface(struct radeon_winsys *_ws,
                                              uint32_t iosurface_id,
                                              uint64_t alloc_size,
                                              struct radeon_winsys_bo **out_bo);
bool radv_ioaccel_shmem_acquire(struct radv_ioaccel_winsys *ws, uint32_t min_bytes,
                                void **out_va, uint32_t *out_size, uint32_t *out_id,
                                bool *out_pool_hit);
void radv_ioaccel_shmem_release(struct radv_ioaccel_winsys *ws, uint32_t id,
                                void *va, uint32_t size);

#endif /* RADV_IOACCEL_WINSYS_H */

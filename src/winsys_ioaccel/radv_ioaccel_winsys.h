/*
 * AccelVK Clean-Room IOAccelerator Winsys for Mesa RADV (macOS x86_64)
 *
 * SPDX-License-Identifier: GPL-3.0-only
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
#include <time.h>

#include "ac_gpu_info.h"
#include "radv_radeon_winsys.h"
#include "util/list.h"
#include "util/vma.h"
#include "vk_sync.h"

/* Public winsys info structure expected by radv_physical_device.c */
struct radeon_winsys_info {
   struct radeon_info base;
   struct vk_sync_type fence_sync_type;
   struct vk_sync_type syncobj_sync_type;
   uint32_t global_priority_mask;
};

struct radeon_winsys_heap_info {
   uint64_t allocated_vram;
   uint64_t vram_usage;
   uint64_t allocated_vram_vis;
   uint64_t vram_vis_usage;
   uint64_t allocated_gtt;
   uint64_t gtt_usage;
};

enum radv_ioaccel_driver_family {
   RADV_IOACCEL_DRV_UNKNOWN = 0,
   RADV_IOACCEL_DRV_X6000 = 1, /* AMDRadeonX6000.kext: RDNA1 (Navi 1x) + RDNA2 (Navi 2x) */
   RADV_IOACCEL_DRV_X5000 = 2, /* AMDRadeonX5000.kext: Vega (GFX9) — experimental stub */
   RADV_IOACCEL_DRV_X4000 = 3, /* AMDRadeonX4000.kext: Polaris (GFX8) — experimental stub */
};

uint32_t radv_ioaccel_winsys_count_devices(void);
VkResult radv_ioaccel_winsys_query_info_idx(uint32_t gpu_index, bool cache_compat,
                                            struct radeon_winsys_info *info);
VkResult radv_ioaccel_winsys_create_idx(uint32_t gpu_index, const struct radeon_info *info,
                                        struct radeon_winsys **out_ws);
VkResult radv_ioaccel_winsys_query_info(bool cache_compat, struct radeon_winsys_info *info);
VkResult radv_ioaccel_winsys_create(const struct radeon_info *info, struct radeon_winsys **out_ws);
void radv_ioaccel_winsys_query_heap_info(uint32_t gpu_index, struct radeon_winsys_heap_info *heap_info);
bool radv_ioaccel_winsys_query_cpu_gpu_times(struct radeon_winsys *_ws,
                                             uint64_t *out_cpu_mach_ns,
                                             uint64_t *out_gpu_ticks);
bool radv_ioaccel_winsys_is_device_lost(struct radeon_winsys *_ws);

/* IOAccelerator Clean-Room ABI definitions (empirically verified in Gate 0-3A) */
#define RADV_IOACCEL_NEW_RESOURCE_ARGS_SIZE 0x988u
#define RADV_IOACCEL_HW_INFO_SIZE           0x204u /* 516 bytes, sel 0x100 */
#define RADV_IOACCEL_CHANNEL_GFX            1u
#define RADV_IOACCEL_CHANNEL_COMPUTE        2u
#define RADV_IOACCEL_CHANNEL_SDMA0          3u
#define RADV_IOACCEL_KCMD_SIGNAL_EVENT      6u
#define RADV_IOACCEL_KCMD_WAIT_EVENT        7u
#define RADV_IOACCEL_WAIT_TIMEOUT_NS        (5ULL * 1000000000ULL)
#define RADV_IOACCEL_GFX_BACKPRESSURE_TIMEOUT_NS (25ULL * 1000000000ULL)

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

#define RADV_IOACCEL_SLAB_SIZE_64BIT       (8u * 1024u * 1024u)   /* 8 MiB parent slab (64-bit small pools) */
#define RADV_IOACCEL_SLAB_SIZE_32BIT       (4u * 1024u * 1024u)   /* 4 MiB parent slab (32-bit & VRAM_VIS pools) */
#define RADV_IOACCEL_SLAB_SIZE_32BIT_MED   (16u * 1024u * 1024u)  /* 16 MiB parent slab (32-bit medium & GTT_32 pools) */
#define RADV_IOACCEL_SLAB_SIZE_VVIS_32     (8u * 1024u * 1024u)   /* 8 MiB parent slab (32-bit VRAM_VIS pool) */
#define RADV_IOACCEL_SLAB_SIZE_CS_IB_LARGE (32u * 1024u * 1024u)  /* 32 MiB parent slab (CS_IB pool) */
#define RADV_IOACCEL_SLAB_SIZE_64BIT_MED   (32u * 1024u * 1024u)  /* 32 MiB parent slab (64-bit medium pools, 8x 4 MiB exact) */
#define RADV_IOACCEL_SLAB_SIZE_64BIT_LARGE (64u * 1024u * 1024u)  /* 64 MiB parent slab (64-bit large-medium VRAM/GTT_WC pools) */
#define RADV_IOACCEL_SLAB_SIZE_GTT_WB_MED  (16u * 1024u * 1024u)  /* 16 MiB parent slab (GTT WB medium pool) */
#define RADV_IOACCEL_SLAB_SIZE             RADV_IOACCEL_SLAB_SIZE_32BIT
#define RADV_IOACCEL_SLAB_MAX_ALLOC        (256u * 1024u)         /* small pools: suballocate BOs <= 256 KiB */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_CS_IB  (1024u * 1024u)        /* CS_IB pool: suballocate CS BOs <= 1 MiB */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS   (1024u * 1024u)        /* VRAM_VIS pool: suballocate BOs <= 1 MiB */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_VVIS32 (2u * 1024u * 1024u)   /* 32-bit VRAM_VIS pool: suballocate BOs <= 2 MiB */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_MED    (4u * 1024u * 1024u)   /* medium pools: (256 KiB, 4 MiB] */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_GTT_LG (16u * 1024u * 1024u)  /* GTT_WC_MED large ceiling: <= 16 MiB */
#define RADV_IOACCEL_SLAB_MAX_ALLOC_VRAM_LG (17u * 1024u * 1024u) /* VRAM_64_LARGE ceiling: <= 17 MiB (covers 16 MiB + meta) */
#define RADV_IOACCEL_SLAB_MAX_ALIGN        (256u * 1024u)         /* up to 256 KiB alignment (matches RDNA2 max_alignment) */
#define RADV_IOACCEL_SLAB_MAX_CACHED       2u                     /* upper bound for CS_IB empty slab caching */

#define RADV_IOACCEL_BO_CACHE_MAX_SIZE    (4u * 1024u * 1024u)        /* fallback transient cache ceiling */
#define RADV_IOACCEL_BO_CACHE_NUM_SIZES   4u                          /* 512 KiB, 1 MiB, 2 MiB, 4 MiB */
#define RADV_IOACCEL_BO_CACHE_MAX_BYTES   (96ULL * 1024ULL * 1024ULL) /* 96 MiB total cache cap */
#define RADV_IOACCEL_BO_CACHE_MAX_COUNT   32u                         /* bound idle BO count in ResourceGroup */

enum radv_ioaccel_bo_cache_class {
   RADV_IOACCEL_BO_CACHE_NONE = 0,
   RADV_IOACCEL_BO_CACHE_VRAM = 1,
   RADV_IOACCEL_BO_CACHE_GTT_WC = 2,
   RADV_IOACCEL_BO_CACHE_GTT_WB = 3,
   RADV_IOACCEL_BO_CACHE_NUM_CLASSES = 3,
};

enum radv_ioaccel_slab_pool_id {
   RADV_IOACCEL_SLAB_CS_IB = 0,         /* GTT WB 64-bit <= 256 KiB, CS IBs only (flags=0x0 in ResourceGroup) */
   RADV_IOACCEL_SLAB_GTT_WB = 1,        /* GTT WB 64-bit <= 256 KiB, general data */
   RADV_IOACCEL_SLAB_GTT_WC = 2,        /* GTT WC 64-bit <= 256 KiB, upload data */
   RADV_IOACCEL_SLAB_GTT_32 = 3,        /* GTT WB 32-bit <= 256 KiB, descriptors/events/pipelines */
   RADV_IOACCEL_SLAB_GTT_32_WC = 4,     /* GTT WC 32-bit <= 256 KiB, upload/dynamic 32-bit buffers */
   RADV_IOACCEL_SLAB_VRAM_64 = 5,       /* Private VRAM 64-bit <= 256 KiB */
   RADV_IOACCEL_SLAB_VRAM_32 = 6,       /* Private VRAM 32-bit <= 256 KiB */
   RADV_IOACCEL_SLAB_VRAM_VIS = 7,      /* Small BAR VRAM_VIS <= 1 MiB (SysMem WC + VRAM_VIS accounting) */
   RADV_IOACCEL_SLAB_GTT_WC_MED = 8,    /* GTT WC 64-bit (256 KiB, 4..16 MiB] in 32..64 MiB slabs */
   RADV_IOACCEL_SLAB_GTT_WB_MED = 9,    /* GTT WB 64-bit (256 KiB, 4 MiB] in 16 MiB slabs */
   RADV_IOACCEL_SLAB_VRAM_64_MED = 10,  /* Private VRAM 64-bit (256 KiB, 4 MiB] in 32 MiB slabs (0 empty cache) */
   RADV_IOACCEL_SLAB_GTT_32_WC_MED = 11,/* GTT WC 32-bit (256 KiB, 4 MiB] in 16 MiB slabs (0 empty cache) */
   RADV_IOACCEL_SLAB_VRAM_32_MED = 12,  /* Private VRAM 32-bit (256 KiB, 4 MiB] in 16 MiB slabs (0 empty cache) */
   RADV_IOACCEL_SLAB_VRAM_VIS_32 = 13,  /* Small BAR 32-bit VRAM_VIS <= 2 MiB in 8 MiB slabs (0 empty cache) */
   RADV_IOACCEL_SLAB_VRAM_64_LARGE = 14,/* Private VRAM 64-bit (4 MiB, 17 MiB] in 64 MiB slabs (0 empty cache) */
   RADV_IOACCEL_SLAB_NUM_POOLS = 15,
};

struct radv_ioaccel_slab;

struct radv_ioaccel_bo {
   struct radeon_winsys_bo base;
   CFTypeRef ref;
   void *cpu_ptr;
   uint32_t rsrc_id;
   uint64_t alloc_size;
   bool is_vram;
   bool is_vram_vis;
   bool used_wc;
   uint8_t cache_class;
   uint8_t cache_bucket;
   bool in_bo_cache;
   bool in_slab_cache;
   bool kernel_resident; /* true once included in a succeeded cq_submit ResourceGroup */
   uint64_t bo_gen;
   /* Last index in ws->bo_snap_ids/groups for O(1) IB flags=0x0 patching (verified before use). */
   atomic_uint_fast32_t snap_idx;
   uint8_t vma_heap_id;
   uint64_t vma_addr;
   uint64_t vma_size;
   struct radv_ioaccel_slab *parent_slab; /* non-NULL for slab sub-allocations */
   uint64_t slab_sub_size;
   struct list_head global_link;
   struct list_head cache_bucket_link;
   struct list_head cache_lru_link;
   struct list_head deferred_link;
   uint64_t retire_seq;
};

struct radv_ioaccel_slab {
   struct radv_ioaccel_bo *parent_bo; /* real IOAccelResource tracked on ws->bo_list */
   struct util_vma_heap sub_heap;     /* manages [parent_bo->base.va, +slab_size) */
   uint64_t slab_size;
   uint32_t active_allocs;
   uint8_t pool_id;
   struct list_head link;
};

#define RADV_IOACCEL_SHMEM_POOL_MAX 192u
#define RADV_IOACCEL_PAYLOAD_POOL_MAX 128u
#define RADV_IOACCEL_PAYLOAD_INLINE_SIGS 4u
#define RADV_IOACCEL_MTLEVENT_POOL_MAX 128u

typedef struct {
   radv_ioaccel_mtlevent_t ev;
   uint64_t last_val;
} radv_ioaccel_mtlevent_pool_entry_t;

typedef struct {
   uint32_t id;
   void *va;
   uint32_t size;
} radv_ioaccel_shmem_entry_t;

struct radv_ioaccel_winsys;
struct radv_ioaccel_ctx;
struct radv_ioaccel_sync_state;

struct radv_ioaccel_submit_payload {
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
   struct radv_ioaccel_sync_state *inline_states[RADV_IOACCEL_PAYLOAD_INLINE_SIGS];
   uint64_t inline_gens[RADV_IOACCEL_PAYLOAD_INLINE_SIGS];
   struct list_head inflight_link;
   struct list_head inflight_ip_link;
   uint64_t submit_seq;
   /* Pre-allocated heap completion block capturing this payload pointer (reused via Block_copy). */
   radv_ioaccel_fence_block_t comp_block;
};

struct radv_ioaccel_backend_ops {
   const char *name;
   enum radv_ioaccel_driver_family drv_family;
   bool supported;
   VkResult (*query_hw_info)(const radv_ioaccel_api_t *api, io_service_t svc, CFTypeRef dev,
                             bool cache_compat, struct radeon_winsys_info *out_info);
   void (*init_restore_ib)(struct radv_ioaccel_winsys *ws);
};

struct radv_ioaccel_winsys {
   struct radeon_winsys base;
   struct radeon_info info;
   radv_ioaccel_api_t api;
   const struct radv_ioaccel_backend_ops *backend;
   uint32_t gpu_index;
   io_service_t svc;
   CFTypeRef dev;
   CFTypeRef shared;

   pthread_mutex_t bo_list_mtx;
   struct list_head bo_list;
   uint32_t bo_count;
   atomic_uint_fast32_t bo_count_atomic;
   atomic_uint_fast32_t unsubmitted_bo_count;
   uint64_t bo_list_gen;
   atomic_uint_fast64_t bo_list_gen_atomic;

   /* Cached flat snapshot of all live parent BOs (rebuilt under bo_list_mtx only when bo_list_gen changes) */
   uint64_t bo_snap_gen;
   uint32_t *bo_snap_ids;
   radv_ioaccel_rsrc_group_t *bo_snap_groups;
   uint32_t bo_snap_count;
   uint32_t bo_snap_num_groups;
   uint32_t bo_snap_cap;
   uint32_t bo_snap_group_cap;

   /* RCU-style reader/writer guard: submits hold rdlock across cq_submit (concurrent across GFX/Compute/SDMA,
    * zero per-BO CFRetain/CFRelease); buffer_destroy_raw takes wrlock barrier only when active_submits > 0.
    */
   pthread_rwlock_t bo_destroy_rwlock;
   atomic_uint_fast32_t active_submits;

   /* Segregated Slab Suballocator pools (small <= 256 KiB, VRAM_VIS <= 1 MiB,
    * and 64-bit medium (256 KiB, 4 MiB] in 16-32 MiB slabs):
    * Only parent slabs live on ws->bo_list and in IOAccelResourceGroup, safely
    * compressing per-submit resource density with zero VMPT contract violation.
    */
   pthread_mutex_t slab_mtx[RADV_IOACCEL_SLAB_NUM_POOLS];
   struct list_head slab_pools[RADV_IOACCEL_SLAB_NUM_POOLS];
   uint32_t slab_empty_count[RADV_IOACCEL_SLAB_NUM_POOLS];
   uint32_t slab_pool_count[RADV_IOACCEL_SLAB_NUM_POOLS];
   bool large_slab_enabled;
   bool large_vram_slab_enabled;
   bool large_gtt_slab_enabled;

   /* Fallback power-of-two reuse cache for non-slab GTT transient (256 KiB, 4 MiB] BOs */
   pthread_mutex_t bo_cache_mtx;
   struct list_head bo_cache_buckets[RADV_IOACCEL_BO_CACHE_NUM_CLASSES][RADV_IOACCEL_BO_CACHE_NUM_SIZES];
   struct list_head bo_cache_lru;
   uint64_t bo_cache_bytes;
   uint32_t bo_cache_count;

   atomic_uint_fast64_t allocated_vram;
   atomic_uint_fast64_t allocated_vram_vis;
   atomic_uint_fast64_t allocated_gtt;
   atomic_uint_fast64_t cached_vram;
   atomic_uint_fast64_t cached_vram_vis;
   atomic_uint_fast64_t cached_gtt;

   atomic_bool device_lost;

   pthread_mutex_t va_mtx;
   struct util_vma_heap va_heap_32bit;
   struct util_vma_heap va_heap_64bit;

   pthread_mutex_t global_inflight_mtx;
   pthread_cond_t global_inflight_cond;
   atomic_uint_fast64_t global_inflight_count;
   atomic_uint_fast32_t global_inflight_waiters;

   /* Reusable device shmem pool for kcmd/seg buffers (eliminates per-submit shmem_new/del traps) */
   pthread_mutex_t shmem_pool_mtx;
   radv_ioaccel_shmem_entry_t shmem_pool[RADV_IOACCEL_SHMEM_POOL_MAX];
   uint32_t shmem_pool_count;

   /* Reusable submit completion payload pool (eliminates per-submit calloc/free) */
   pthread_mutex_t payload_pool_mtx;
   struct radv_ioaccel_submit_payload *payload_pool[RADV_IOACCEL_PAYLOAD_POOL_MAX];
   uint32_t payload_pool_count;

   /* Reusable retired IOAccelMTLEvent handle pool (eliminates per-sync sel=13/14 traps
    * and unblocks serial GCD ioAccelCommandQueueBlockFenceCallback).
    */
   pthread_mutex_t mtlevent_pool_mtx;
   radv_ioaccel_mtlevent_pool_entry_t mtlevent_pool[RADV_IOACCEL_MTLEVENT_POOL_MAX];
   uint32_t mtlevent_pool_head;
   uint32_t mtlevent_pool_count;

   /* Monotonic GPU submission retirement tracking for safe deferred BO reuse/free */
   pthread_mutex_t retire_mtx;
   struct list_head inflight_payloads; /* strictly ascending by payload->submit_seq */
   struct list_head inflight_payloads_ip[AMD_NUM_IP_TYPES]; /* per-IP retirement tracking for cs_reset */
   /* Isolate submit_seq (written by submit thread) from completed_seq* (written by GCD
    * completion callbacks and read by RHIThread in cs_reset) to avoid cache-line false sharing.
    */
   _Alignas(64) atomic_uint_fast64_t submit_seq;
   _Alignas(64) atomic_uint_fast64_t completed_seq;
   /* Per-IP retired watermark so one slow IP never blocks IB reuse on another IP. */
   _Alignas(64) atomic_uint_fast64_t completed_seq_ip[AMD_NUM_IP_TYPES];

   /* Deferred-free BO queue: BOs destroyed while GPU submissions are in-flight wait until
    * retire_seq <= completed_seq before returning to slab / bo_cache / raw destruction.
    */
   pthread_mutex_t deferred_free_mtx;
   struct list_head deferred_free_list; /* strictly non-decreasing by bo->retire_seq */
   uint32_t deferred_free_count;
   uint64_t deferred_free_bytes;
   atomic_uint_fast32_t deferred_free_count_atomic;

   /* Pre-recorded GFX10.3 postamble IB restoring shared-ring persistent registers for Metal/WindowServer */
   struct radv_ioaccel_bo *gfx_restore_ib;
   uint32_t gfx_restore_ib_cdw;

   /* Pre-recorded 64-byte (16-DW) NOP IBs for pure-sync (num_ibs == 0) async MTLEvent relays */
   struct radv_ioaccel_bo *nop_ib_gfx;
   struct radv_ioaccel_bo *nop_ib_sdma;
};

struct radv_ioaccel_submit_scratch {
   pthread_mutex_t mtx;
   uint32_t *rsrc_ids;
   radv_ioaccel_rsrc_group_t *rsrc_groups;
   uint32_t rsrc_cap;
   uint32_t group_cap;
   uint32_t rsrc_count;
   uint32_t num_groups;
   uint64_t cached_bo_gen;
};

struct radv_ioaccel_ctx {
   struct radv_ioaccel_winsys *ws;
   pthread_mutex_t cq_init_mtx;
   CFTypeRef cq[AMD_NUM_IP_TYPES];
   dispatch_queue_t dq[AMD_NUM_IP_TYPES];
   atomic_bool cq_ready[AMD_NUM_IP_TYPES];

   pthread_mutex_t inflight_mtx[AMD_NUM_IP_TYPES];
   pthread_cond_t inflight_cond[AMD_NUM_IP_TYPES];
   atomic_uint_fast64_t inflight_count[AMD_NUM_IP_TYPES];
   atomic_uint_fast32_t inflight_waiters[AMD_NUM_IP_TYPES];

   /* Per-IP BO-snapshot scratch (eliminates GFX vs Compute CPU lock contention) */
   struct radv_ioaccel_submit_scratch scratch[AMD_NUM_IP_TYPES];
};

#define RADV_IOACCEL_TIMELINE_HIST 256u

/* Stack-allocated waiter node linked onto radv_ioaccel_sync_state::waiter_list under st->mtx. */
struct radv_ioaccel_sync_waiter {
   struct list_head link;
   uint64_t wait_value;
   bool pending_ok;
};

struct radv_ioaccel_sync_state {
   atomic_int refcount;
   pthread_mutex_t mtx;
   pthread_cond_t cond;
   bool is_timeline;
   bool signaled;          /* binary mode */
   uint64_t gen;           /* binary mode */
   uint64_t value;         /* timeline mode: completed value */
   uint64_t pending_value; /* timeline mode: highest submitted or completed value */

   /* Lock-free fast-path mirrors (updated under mtx with release semantics) */
   atomic_bool fast_signaled;
   atomic_bool fast_pending;
   atomic_uint_fast64_t fast_value;
   atomic_uint_fast64_t fast_pending_value;
   struct list_head waiter_list;  /* guarded by mtx */
   uint32_t waiter_count;         /* guarded by mtx */
   uint32_t pending_waiter_count; /* guarded by mtx: count of waiters with VK_SYNC_WAIT_PENDING */

   _Atomic(struct radv_ioaccel_winsys *) ws;
   radv_ioaccel_mtlevent_t ev;
   bool has_ev;
   atomic_bool has_ev_ready;
   bool ev_pending;
   uint64_t ev_val;

   /* Ring mapping submitted timeline values -> MTLEvent counter values */
   uint64_t tl_vals[RADV_IOACCEL_TIMELINE_HIST];
   uint64_t tl_evs[RADV_IOACCEL_TIMELINE_HIST];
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
bool radv_ioaccel_mtlevent_acquire(struct radv_ioaccel_winsys *ws,
                                   radv_ioaccel_mtlevent_t *out_ev,
                                   uint64_t *out_last_val);
void radv_ioaccel_mtlevent_release(struct radv_ioaccel_winsys *ws,
                                   const radv_ioaccel_mtlevent_t *ev,
                                   uint64_t last_val);

extern const struct vk_sync_type radv_ioaccel_fence_sync_type;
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
uint32_t radv_ioaccel_get_max_gfx_inflight(void);
bool radv_ioaccel_ctx_ensure_cq(struct radv_ioaccel_ctx *ctx, enum amd_ip_type ip);
struct radv_ioaccel_submit_payload *radv_ioaccel_payload_acquire(struct radv_ioaccel_winsys *ws);
void radv_ioaccel_payload_release(struct radv_ioaccel_winsys *ws, struct radv_ioaccel_submit_payload *p);
uint64_t radv_ioaccel_submit_seq_begin(struct radv_ioaccel_winsys *ws,
                                       struct radv_ioaccel_submit_payload *payload);
void radv_ioaccel_submit_seq_complete(struct radv_ioaccel_winsys *ws,
                                      struct radv_ioaccel_submit_payload *payload);
void radv_ioaccel_winsys_mark_bos_resident(struct radv_ioaccel_winsys *ws, uint64_t submitted_gen);

VkResult radv_ioaccel_winsys_import_iosurface(struct radeon_winsys *_ws,
                                              uint32_t iosurface_id,
                                              uint64_t alloc_size,
                                              struct radeon_winsys_bo **out_bo);
bool radv_ioaccel_shmem_acquire(struct radv_ioaccel_winsys *ws, uint32_t min_bytes,
                                void **out_va, uint32_t *out_size, uint32_t *out_id,
                                bool *out_pool_hit);
void radv_ioaccel_shmem_release(struct radv_ioaccel_winsys *ws, uint32_t id,
                                void *va, uint32_t size);

/* Optional zero-overhead slow-frame profiler (enabled via ACCELVK_FRAME_PROF=<log_path>) */
extern bool g_accelvk_frame_prof_enabled;

static inline bool
radv_ioaccel_frame_prof_enabled(void)
{
   return __builtin_expect(g_accelvk_frame_prof_enabled, 0);
}

static inline uint64_t
radv_ioaccel_prof_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void radv_ioaccel_prof_record_submit(uint64_t elapsed_ns, uint64_t bp_wait_ns);
void radv_ioaccel_prof_record_sync_wait(uint64_t elapsed_ns);
void radv_ioaccel_prof_record_bo_create_kern(uint64_t alloc_size, uint64_t elapsed_ns);
void radv_ioaccel_prof_record_bo_destroy_kern(uint64_t elapsed_ns);
void radv_ioaccel_prof_record_wsi_acq(uint64_t elapsed_ns);
void radv_ioaccel_prof_record_wsi_blit_wait(uint64_t elapsed_ns);
void radv_ioaccel_prof_record_wsi_vsync_wait(uint64_t elapsed_ns);
void radv_ioaccel_prof_record_pso(uint32_t count, uint64_t elapsed_ns);
void radv_ioaccel_prof_set_in_wsi_blit_wait(bool in_wait);
bool radv_ioaccel_prof_in_wsi_blit_wait(void);
void radv_ioaccel_prof_record_swapchain(uint32_t sc_id, uint32_t width, uint32_t height,
                                        VkFormat format, VkPresentModeKHR present_mode,
                                        uint32_t image_count);
void radv_ioaccel_prof_on_present(struct radv_ioaccel_winsys *ws, uint32_t sc_id,
                                  uint32_t width, uint32_t height,
                                  VkFormat format, VkPresentModeKHR present_mode,
                                  uint32_t image_count, uint64_t wsi_pres_ns,
                                  uint64_t present_end_ns);
void radv_ioaccel_prof_flush(const char *reason);

#endif /* RADV_IOACCEL_WINSYS_H */

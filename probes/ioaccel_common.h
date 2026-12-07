/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AccelVK Clean-Room IOAccelerator User-Space Helper Header
 * Zero Metal.framework dependency; dynamically loads IOAccelerator.framework.
 * Supports: Shared & Private VRAM BOs, multi-group ResourceLists (>6 BOs),
 *           multi-queue command submission, IOAccelMTLEvent Signal/Wait,
 *           and AMD getHardwareInfo (sel 0x100).
 */
#ifndef ACCELVK_IOACCEL_COMMON_H
#define ACCELVK_IOACCEL_COMMON_H

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AMD_NEW_RESOURCE_ARGS_SIZE 0x988u
#define AMD_HW_INFO_SIZE           0x204u /* 516 bytes (sel 0x100) */
#define IOACCEL_CHANNEL_GFX        1u
#define IOACCEL_CHANNEL_COMPUTE    2u
#define IOACCEL_CHANNEL_SDMA0      3u
#define IOACCEL_WAIT_TIMEOUT_NS    (2ULL * NSEC_PER_SEC)

#define IOACCEL_KCMD_SIGNAL_EVENT  6u
#define IOACCEL_KCMD_WAIT_EVENT    7u

typedef struct __attribute__((packed)) {
    uint32_t type;             /* +0x00: 0x00 = Shared SysMem, 0x40 = Private VRAM */
    uint32_t cache_mode;       /* +0x04: 0x00 = Default WB, 0x400 = WC */
    uint16_t plane_width;      /* +0x08: 1 */
    uint16_t plane_height;     /* +0x0a: 1 */
    uint16_t plane_bpe;        /* +0x0c: 1 */
    uint16_t _pad0e;
    uint64_t vid_mem_size;     /* +0x10: VRAM size (0 for Shared) */
    uint64_t sys_mem_size;     /* +0x18: SysMem size (0 for Private VRAM) */
    uint8_t  faces;            /* +0x20: 1 */
    uint8_t  mipmaps;          /* +0x21: 1 */
    uint8_t  samples;          /* +0x22: 0 */
    uint8_t  usage;            /* +0x23: 1 */
    uint32_t flags;            /* +0x24: 0x40 zero-fill */
    uint64_t _pad28;
    uint64_t gpu_va_hint;      /* +0x30: optional fixed GPU VA hint */
    uint64_t gpu_va_len;       /* +0x38: optional fixed GPU VA length */
    uint64_t client_addr;      /* +0x40 */
    uint64_t client_addr2;     /* +0x48 */
    uint64_t vid_mem_size2;    /* +0x50: VRAM size copy */
    uint64_t sys_mem_size2;    /* +0x58: SysMem size copy */
    uint8_t  _pad60[0x0a];
    uint8_t  amd_storage_cls;  /* +0x6a: 0x04 for Private VRAM, 0x00 for Shared */
    uint8_t  _pad6b[0x3d];
    uint64_t amd_vid_mem_size; /* +0xa8: VRAM size (Private VRAM) */
    uint8_t  _padb0[0x50];
    uint32_t amd_is_vram;      /* +0x100: 1 for Private VRAM, 0 for Shared */
    uint32_t amd_buf_flags;    /* +0x104: 0x1000 */
    uint8_t  _pad108[0x880];
} amd_new_resource_args_t;
_Static_assert(sizeof(amd_new_resource_args_t) == AMD_NEW_RESOURCE_ARGS_SIZE, "args size");

typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t count;
    struct __attribute__((packed)) {
        uint32_t kcmd_shmem_id;
        uint32_t seglist_shmem_id;
        uint64_t notify_1;
        uint64_t notify_2;
    } cmds[1];
} ioaccel_submit_args_t;
_Static_assert(sizeof(ioaccel_submit_args_t) == 32, "submit args size");

typedef struct __attribute__((packed)) {
    uint64_t seglist_id;
    uint32_t count;        /* segment_count (normal block) or num_ranges (kcmd block) */
    uint32_t flags_or_len; /* bit31=END_OF_LIST, bit30=0: byte_len; bit30=1: subtype (1=kcmd ranges) */
} ioaccel_seglist_hdr_t;
_Static_assert(sizeof(ioaccel_seglist_hdr_t) == 0x10, "seglist hdr size");

typedef struct __attribute__((packed)) {
    uint32_t start_offset;
    uint32_t end_offset;
} ioaccel_kcmd_range_t;
_Static_assert(sizeof(ioaccel_kcmd_range_t) == 8, "kcmd range size");

typedef struct __attribute__((packed)) {
    uint64_t kernel_command_id;
    uint32_t kcmd_start_offset;
    uint32_t kcmd_end_offset;
    uint32_t total_resources;
    uint32_t resource_group_count;
} ioaccel_seg_rsrc_hdr_t;
_Static_assert(sizeof(ioaccel_seg_rsrc_hdr_t) == 0x18, "seg rsrc hdr size");

typedef struct __attribute__((packed)) {
    uint32_t resource_id[6];
    uint64_t resource_size[6];
    uint16_t resource_flags[6];
    uint16_t next_group;
    uint16_t count;
} ioaccel_rsrc_group_t;
_Static_assert(sizeof(ioaccel_rsrc_group_t) == 0x58, "rsrc group size");

typedef struct __attribute__((packed)) {
    uint32_t type;            /* 0x10000 */
    uint32_t size;            /* 0x10 */
    uint32_t channel_idx;     /* 1=GFX, 2=Compute/ACE, 3..6=SDMA */
    uint32_t ext_noop_offset; /* 0 */
} amd_kcmd_set_channel_t;

typedef struct __attribute__((packed)) {
    uint32_t type;            /* 0x10001 */
    uint32_t size;            /* 0x20 */
    uint64_t ib_gpu_addr;
    uint32_t ib_size_dwords;
    uint32_t resource_id;
    uint64_t flags;
} amd_kcmd_submit_ib_t;

typedef struct __attribute__((packed)) {
    uint32_t type;            /* 6=Signal, 7=Wait */
    uint32_t size;            /* 0x18 (24 bytes) */
    uint32_t event_name;      /* from shared sel=13 */
    uint32_t reserved;        /* 0 */
    uint64_t value;           /* timeline event value */
} ioaccel_kcmd_event_t;
_Static_assert(sizeof(ioaccel_kcmd_event_t) == 0x18, "kcmd event size");

typedef struct __attribute__((packed)) {
    uint32_t event_name;
    uint32_t _pad04;
    uint64_t global_trace_id;
    uint64_t options;
} ioaccel_mtlevent_t;
_Static_assert(sizeof(ioaccel_mtlevent_t) == 0x18, "mtlevent size");

typedef void (^ioaccel_fence_block_t)(uint64_t ts1, uint64_t ts2, uint32_t status);

typedef CFTypeRef      (*fn_IOAccelDeviceCreate)(io_service_t);
typedef io_connect_t   (*fn_IOAccelDeviceGetConnect)(CFTypeRef);
typedef IOReturn       (*fn_IOAccelDeviceGetConfig64)(CFTypeRef, uint32_t *, uint32_t *, uint64_t *, uint64_t *, uint32_t *);
typedef CFTypeRef      (*fn_IOAccelSharedCreate)(CFTypeRef);
typedef io_connect_t   (*fn_IOAccelSharedGetConnect)(CFTypeRef);
typedef IOReturn       (*fn_IOAccelSharedCreateDeviceShmem)(CFTypeRef, uint32_t, void **, uint32_t *, uint32_t *);
typedef IOReturn       (*fn_IOAccelSharedDestroyDeviceShmem)(CFTypeRef, uint32_t);
typedef CFTypeRef      (*fn_IOAccelResourceCreate)(CFTypeRef, const void *, size_t);
typedef uint64_t       (*fn_IOAccelResourceGetGPUVA)(CFTypeRef);
typedef void *         (*fn_IOAccelResourceGetDataBytes)(CFTypeRef);
typedef void *         (*fn_IOAccelResourceGetClientShared)(CFTypeRef, void **);
typedef CFTypeRef      (*fn_IOAccelCommandQueueCreateWithQoS)(CFTypeRef, uint32_t);
typedef void           (*fn_IOAccelCommandQueueSetDispatchQueue)(CFTypeRef, dispatch_queue_t);
typedef IOReturn       (*fn_IOAccelCommandQueueSubmitCommandBuffers)(CFTypeRef, const ioaccel_submit_args_t *);

typedef struct {
    void *lib;
    io_service_t svc;
    io_name_t cls_name;
    CFTypeRef dev;
    CFTypeRef shared;
    CFTypeRef cq;
    dispatch_queue_t dq;

    fn_IOAccelDeviceCreate                     dev_create;
    fn_IOAccelDeviceGetConnect                 dev_connect;
    fn_IOAccelDeviceGetConfig64                dev_get_config64;
    fn_IOAccelSharedCreate                     sh_create;
    fn_IOAccelSharedGetConnect                 sh_connect;
    fn_IOAccelSharedCreateDeviceShmem          shmem_new;
    fn_IOAccelSharedDestroyDeviceShmem         shmem_del;
    fn_IOAccelResourceCreate                   res_create;
    fn_IOAccelResourceGetGPUVA                 res_gpuva;
    fn_IOAccelResourceGetDataBytes             res_cpu;
    fn_IOAccelResourceGetClientShared          res_cshared;
    fn_IOAccelCommandQueueCreateWithQoS        cq_create;
    fn_IOAccelCommandQueueSetDispatchQueue     cq_setdq;
    fn_IOAccelCommandQueueSubmitCommandBuffers cq_submit;
} ioaccel_ctx_t;

typedef struct {
    CFTypeRef        cq;
    dispatch_queue_t dq;
} ioaccel_queue_t;

typedef struct {
    CFTypeRef ref;
    uint64_t  gpu_va;
    void     *cpu;
    uint32_t  rsrc_id;
    uint32_t  size;
    bool      is_vram;
} ioaccel_buf_t;

typedef struct {
    IOReturn submit_kr;
    long     wait_sched;
    long     wait_comp;
    uint32_t sched_status;
    uint32_t comp_status;
    uint64_t comp_ts1;
    uint64_t comp_ts2;
    uint64_t elapsed_us;
} ioaccel_submit_result_t;

typedef struct {
    uint32_t             kcmd_id;
    uint32_t             seg_id;
    uint64_t             t0_ns;
    dispatch_semaphore_t sem_sched;
    dispatch_semaphore_t sem_comp;
    uint32_t            *sched_st_box;
    uint32_t            *comp_st_box;
    uint64_t            *ts1_box;
    uint64_t            *ts2_box;
    IOReturn             submit_kr;
} ioaccel_inflight_t;

static inline uint64_t ioaccel_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline bool ioaccel_read_perf_stat(io_service_t svc, CFStringRef key, int64_t *out_val) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
    if (!prop || CFGetTypeID(prop) != CFDictionaryGetTypeID()) {
        if (prop) CFRelease(prop);
        return false;
    }
    CFTypeRef num = CFDictionaryGetValue((CFDictionaryRef)prop, key);
    bool ok = (num && CFGetTypeID(num) == CFNumberGetTypeID() &&
               CFNumberGetValue((CFNumberRef)num, kCFNumberSInt64Type, out_val));
    CFRelease(prop);
    return ok;
}

static inline bool ioaccel_ctx_init(ioaccel_ctx_t *ctx, const char *dq_label) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->lib = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator", RTLD_NOW);
    if (!ctx->lib) {
        fprintf(stderr, "dlopen IOAccelerator failed: %s\n", dlerror());
        return false;
    }
    #define IOA_SYM(field, type, name) do { \
        ctx->field = (type)dlsym(ctx->lib, name); \
        if (!ctx->field) { fprintf(stderr, "dlsym(%s) failed\n", name); return false; } \
    } while (0)
    IOA_SYM(dev_create,       fn_IOAccelDeviceCreate,                     "IOAccelDeviceCreate");
    IOA_SYM(dev_connect,      fn_IOAccelDeviceGetConnect,                 "IOAccelDeviceGetConnect");
    IOA_SYM(dev_get_config64, fn_IOAccelDeviceGetConfig64,                "IOAccelDeviceGetConfig64");
    IOA_SYM(sh_create,        fn_IOAccelSharedCreate,                     "IOAccelSharedCreate");
    IOA_SYM(sh_connect,       fn_IOAccelSharedGetConnect,                 "IOAccelSharedGetConnect");
    IOA_SYM(shmem_new,        fn_IOAccelSharedCreateDeviceShmem,          "IOAccelSharedCreateDeviceShmem");
    IOA_SYM(shmem_del,        fn_IOAccelSharedDestroyDeviceShmem,         "IOAccelSharedDestroyDeviceShmem");
    IOA_SYM(res_create,       fn_IOAccelResourceCreate,                   "IOAccelResourceCreate");
    IOA_SYM(res_gpuva,        fn_IOAccelResourceGetGPUVA,                 "IOAccelResourceGetGPUVirtualAddress");
    IOA_SYM(res_cpu,          fn_IOAccelResourceGetDataBytes,             "IOAccelResourceGetDataBytes");
    IOA_SYM(res_cshared,      fn_IOAccelResourceGetClientShared,          "IOAccelResourceGetClientShared");
    IOA_SYM(cq_create,        fn_IOAccelCommandQueueCreateWithQoS,        "IOAccelCommandQueueCreateWithQoS");
    IOA_SYM(cq_setdq,         fn_IOAccelCommandQueueSetDispatchQueue,     "IOAccelCommandQueueSetDispatchQueue");
    IOA_SYM(cq_submit,        fn_IOAccelCommandQueueSubmitCommandBuffers, "IOAccelCommandQueueSubmitCommandBuffers");
    #undef IOA_SYM

    ctx->svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!ctx->svc) {
        fprintf(stderr, "IOServiceMatching(IOAccelerator) failed\n");
        return false;
    }
    IOObjectGetClass(ctx->svc, ctx->cls_name);
    ctx->dev    = ctx->dev_create(ctx->svc);
    ctx->shared = ctx->dev ? ctx->sh_create(ctx->dev) : NULL;
    ctx->cq     = ctx->shared ? ctx->cq_create(ctx->shared, 2) : NULL;
    if (!ctx->dev || !ctx->shared || !ctx->cq) {
        fprintf(stderr, "IOAccel object creation failed\n");
        return false;
    }
    ctx->dq = dispatch_queue_create(dq_label, DISPATCH_QUEUE_SERIAL);
    ctx->cq_setdq(ctx->cq, ctx->dq);
    return true;
}

static inline void ioaccel_ctx_destroy(ioaccel_ctx_t *ctx) {
    if (ctx->cq)     CFRelease(ctx->cq);
    if (ctx->shared) CFRelease(ctx->shared);
    if (ctx->dev)    CFRelease(ctx->dev);
    if (ctx->dq)     dispatch_release(ctx->dq);
    if (ctx->svc)    IOObjectRelease(ctx->svc);
    if (ctx->lib)    dlclose(ctx->lib);
    memset(ctx, 0, sizeof(*ctx));
}

static inline bool ioaccel_queue_create(ioaccel_ctx_t *ctx, const char *label, ioaccel_queue_t *q) {
    memset(q, 0, sizeof(*q));
    q->cq = ctx->cq_create(ctx->shared, 2);
    if (!q->cq) return false;
    q->dq = dispatch_queue_create(label, DISPATCH_QUEUE_SERIAL);
    ctx->cq_setdq(q->cq, q->dq);
    return true;
}

static inline void ioaccel_queue_destroy(ioaccel_queue_t *q) {
    if (q->cq) CFRelease(q->cq);
    if (q->dq) dispatch_release(q->dq);
    memset(q, 0, sizeof(*q));
}

static inline IOReturn ioaccel_get_hw_info(ioaccel_ctx_t *ctx, void *out_buf, size_t *out_size) {
    io_connect_t conn = ctx->dev_connect(ctx->dev);
    return IOConnectCallStructMethod(conn, 0x100u, NULL, 0, out_buf, out_size);
}

static inline IOReturn ioaccel_mtlevent_create(ioaccel_ctx_t *ctx, uint64_t options, ioaccel_mtlevent_t *out_ev) {
    memset(out_ev, 0, sizeof(*out_ev));
    io_connect_t conn = ctx->sh_connect(ctx->shared);
    size_t out_sz = sizeof(*out_ev);
    return IOConnectCallStructMethod(conn, 13u, &options, sizeof(options), out_ev, &out_sz);
}

static inline IOReturn ioaccel_mtlevent_destroy(ioaccel_ctx_t *ctx, const ioaccel_mtlevent_t *ev) {
    io_connect_t conn = ctx->sh_connect(ctx->shared);
    uint64_t scalar = ev->event_name;
    return IOConnectCallScalarMethod(conn, 14u, &scalar, 1u, NULL, NULL);
}

static inline bool ioaccel_buf_alloc_ex(
    ioaccel_ctx_t *ctx,
    uint32_t size,
    bool is_vram,
    uint64_t gpu_va_hint,
    ioaccel_buf_t *out
) {
    memset(out, 0, sizeof(*out));
    amd_new_resource_args_t a;
    memset(&a, 0, sizeof(a));
    a.type = is_vram ? 0x40u : 0x00u;
    a.plane_width = 1;
    a.plane_height = 1;
    a.plane_bpe = 1;
    a.faces = 1;
    a.mipmaps = 1;
    a.usage = 1;
    a.sys_mem_size  = size;
    a.sys_mem_size2 = size;
    a.amd_buf_flags = 0x1000;
    if (is_vram) {
        a.flags            = 0x2470u; /* 0x2000 (Private/NoCPU) | 0x430 | 0x40 */
        a.vid_mem_size     = size;
        a.vid_mem_size2    = size;
        a.amd_storage_cls  = 0x04;
        a.amd_vid_mem_size = size;
        a.amd_is_vram      = 1;
    } else {
        a.flags = 0x0040u;
    }
    if (gpu_va_hint != 0) {
        a.gpu_va_hint = gpu_va_hint;
        a.gpu_va_len  = size;
    }

    out->ref = ctx->res_create(ctx->shared, &a, sizeof(a));
    if (!out->ref) return false;
    out->gpu_va = ctx->res_gpuva(out->ref);
    out->cpu    = ctx->res_cpu(out->ref);
    uint8_t *cs = (uint8_t *)ctx->res_cshared(out->ref, NULL);
    out->rsrc_id = *(const uint32_t *)(cs + 0x100);
    out->size = size;
    out->is_vram = is_vram;
    return true;
}

static inline bool ioaccel_buf_alloc(ioaccel_ctx_t *ctx, uint32_t size, ioaccel_buf_t *out) {
    return ioaccel_buf_alloc_ex(ctx, size, false, 0, out);
}

static inline void ioaccel_buf_free(ioaccel_buf_t *b) {
    if (b->ref) CFRelease(b->ref);
    memset(b, 0, sizeof(*b));
}

static inline void pm4_pad64(uint32_t *ib, uint32_t *dw_count) {
    uint32_t rem = (*dw_count) & 15u;
    if (rem == 0) return;
    uint32_t pad = 16u - rem;
    if (pad == 1u) {
        ib[(*dw_count)++] = 0xFFFF1000u;
    } else {
        ib[(*dw_count)++] = 0xC0001000u | ((pad - 2u) << 16);
        for (uint32_t i = 1; i < pad; i++) ib[(*dw_count)++] = 0u;
    }
}

static inline bool ioaccel_submit_ib_async(
    ioaccel_ctx_t *ctx,
    CFTypeRef target_cq,
    uint32_t channel_idx,
    const ioaccel_buf_t *ib,
    uint32_t ib_dwords,
    const ioaccel_buf_t *const *rsrcs,
    const uint16_t *rsrc_flags,
    uint32_t rsrc_count,
    const ioaccel_mtlevent_t *wait_ev,
    uint64_t wait_val,
    const ioaccel_mtlevent_t *signal_ev,
    uint64_t signal_val,
    ioaccel_inflight_t *out_inf
) {
    memset(out_inf, 0, sizeof(*out_inf));
    if (rsrc_count == 0 || rsrc_count > 64) return false;
    uint32_t num_groups = (rsrc_count + 5u) / 6u;
    uint32_t seg_block_len = (uint32_t)(sizeof(ioaccel_seglist_hdr_t) +
                                        sizeof(ioaccel_seg_rsrc_hdr_t) +
                                        num_groups * sizeof(ioaccel_rsrc_group_t));
    uint32_t shmem_bytes = 4096u;
    if (seg_block_len + 64u > shmem_bytes) shmem_bytes = 8192u;

    void *kcmd_va = NULL, *seg_va = NULL;
    uint32_t kcmd_sz = 0, seg_sz = 0;
    if (ctx->shmem_new(ctx->shared, shmem_bytes, &kcmd_va, &kcmd_sz, &out_inf->kcmd_id) != kIOReturnSuccess ||
        ctx->shmem_new(ctx->shared, shmem_bytes, &seg_va, &seg_sz, &out_inf->seg_id) != kIOReturnSuccess) {
        return false;
    }

    memset(kcmd_va, 0, shmem_bytes);
    memset(seg_va, 0, shmem_bytes);
    uint8_t *kp = (uint8_t *)kcmd_va;
    uint8_t *sp = (uint8_t *)seg_va;
    uint32_t koff = 0, soff = 0;

    /* Optional Block 0: Kernel Wait Event (type=7) */
    if (wait_ev != NULL) {
        uint32_t wait_start = koff;
        ioaccel_kcmd_event_t *kw = (ioaccel_kcmd_event_t *)(kp + koff);
        kw->type       = IOACCEL_KCMD_WAIT_EVENT;
        kw->size       = sizeof(*kw);
        kw->event_name = wait_ev->event_name;
        kw->reserved   = 0;
        kw->value      = wait_val;
        koff += sizeof(*kw);

        ioaccel_seglist_hdr_t *wh = (ioaccel_seglist_hdr_t *)(sp + soff);
        wh->seglist_id   = 0;
        wh->count        = 1u;
        wh->flags_or_len = 0x40000001u; /* kcmd-only block, NOT end-of-list */
        soff += sizeof(*wh);

        ioaccel_kcmd_range_t *wr = (ioaccel_kcmd_range_t *)(sp + soff);
        wr->start_offset = wait_start;
        wr->end_offset   = koff;
        soff += sizeof(*wr);
    }

    /* Main GPU Segment Block: SetSegmentChannel (0x10000) + SubmitCommand (0x10001) */
    uint32_t gpu_kstart = koff;
    amd_kcmd_set_channel_t *k_ch = (amd_kcmd_set_channel_t *)(kp + koff);
    k_ch->type = 0x10000u;
    k_ch->size = sizeof(*k_ch);
    k_ch->channel_idx = channel_idx;
    k_ch->ext_noop_offset = 0;
    koff += sizeof(*k_ch);

    amd_kcmd_submit_ib_t *k_sub = (amd_kcmd_submit_ib_t *)(kp + koff);
    k_sub->type = 0x10001u;
    k_sub->size = sizeof(*k_sub);
    k_sub->ib_gpu_addr = ib->gpu_va;
    k_sub->ib_size_dwords = ib_dwords;
    k_sub->resource_id = ib->rsrc_id;
    k_sub->flags = 0;
    koff += sizeof(*k_sub);
    uint32_t gpu_kend = koff;

    ioaccel_seglist_hdr_t *sh = (ioaccel_seglist_hdr_t *)(sp + soff);
    sh->seglist_id   = 0;
    sh->count        = 1u;
    sh->flags_or_len = (signal_ev == NULL) ? (0x80000000u | seg_block_len) : seg_block_len;
    soff += sizeof(*sh);

    ioaccel_seg_rsrc_hdr_t *rh = (ioaccel_seg_rsrc_hdr_t *)(sp + soff);
    rh->kernel_command_id    = 0;
    rh->kcmd_start_offset    = gpu_kstart;
    rh->kcmd_end_offset      = gpu_kend;
    rh->total_resources      = rsrc_count;
    rh->resource_group_count = num_groups;
    soff += sizeof(*rh);

    uint32_t idx = 0;
    for (uint32_t g = 0; g < num_groups; g++) {
        ioaccel_rsrc_group_t *rg = (ioaccel_rsrc_group_t *)(sp + soff);
        uint32_t cnt = (rsrc_count - idx > 6u) ? 6u : (rsrc_count - idx);
        for (uint32_t j = 0; j < cnt; j++) {
            rg->resource_id[j]    = rsrcs[idx]->rsrc_id;
            rg->resource_size[j]  = rsrcs[idx]->size;
            rg->resource_flags[j] = rsrc_flags[idx];
            idx++;
        }
        rg->next_group = (g + 1u < num_groups) ? (uint16_t)(g + 1u) : 0xFFFFu;
        rg->count = (uint16_t)cnt;
        soff += sizeof(*rg);
    }

    /* Optional Final Block: Kernel Signal Event (type=6) */
    if (signal_ev != NULL) {
        uint32_t sig_start = koff;
        ioaccel_kcmd_event_t *ks = (ioaccel_kcmd_event_t *)(kp + koff);
        ks->type       = IOACCEL_KCMD_SIGNAL_EVENT;
        ks->size       = sizeof(*ks);
        ks->event_name = signal_ev->event_name;
        ks->reserved   = 0;
        ks->value      = signal_val;
        koff += sizeof(*ks);

        ioaccel_seglist_hdr_t *sgh = (ioaccel_seglist_hdr_t *)(sp + soff);
        sgh->seglist_id   = 0;
        sgh->count        = 1u;
        sgh->flags_or_len = 0xC0000001u; /* kcmd-only block + END_OF_LIST */
        soff += sizeof(*sgh);

        ioaccel_kcmd_range_t *sgr = (ioaccel_kcmd_range_t *)(sp + soff);
        sgr->start_offset = sig_start;
        sgr->end_offset   = koff;
        soff += sizeof(*sgr);
    }

    out_inf->sem_sched    = dispatch_semaphore_create(0);
    out_inf->sem_comp     = dispatch_semaphore_create(0);
    out_inf->sched_st_box = (uint32_t *)calloc(1, sizeof(uint32_t));
    out_inf->comp_st_box  = (uint32_t *)calloc(1, sizeof(uint32_t));
    out_inf->ts1_box      = (uint64_t *)calloc(1, sizeof(uint64_t));
    out_inf->ts2_box      = (uint64_t *)calloc(1, sizeof(uint64_t));
    *out_inf->sched_st_box = 0xFFFFFFFFu;
    *out_inf->comp_st_box  = 0xFFFFFFFFu;

    dispatch_semaphore_t s_sched = out_inf->sem_sched;
    dispatch_semaphore_t s_comp  = out_inf->sem_comp;
    uint32_t *p_sched_st = out_inf->sched_st_box;
    uint32_t *p_comp_st  = out_inf->comp_st_box;
    uint64_t *p_ts1      = out_inf->ts1_box;
    uint64_t *p_ts2      = out_inf->ts2_box;

    ioaccel_fence_block_t blk_sched = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        (void)t1; (void)t2;
        *p_sched_st = st;
        dispatch_semaphore_signal(s_sched);
    });
    ioaccel_fence_block_t blk_comp = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        *p_ts1 = t1; *p_ts2 = t2; *p_comp_st = st;
        dispatch_semaphore_signal(s_comp);
    });

    ioaccel_submit_args_t sub = {0};
    sub.version = 0;
    sub.count = 1;
    sub.cmds[0].kcmd_shmem_id = out_inf->kcmd_id;
    sub.cmds[0].seglist_shmem_id = out_inf->seg_id;
    sub.cmds[0].notify_1 = (uint64_t)(uintptr_t)blk_sched;
    sub.cmds[0].notify_2 = (uint64_t)(uintptr_t)blk_comp;

    atomic_thread_fence(memory_order_seq_cst);
    out_inf->t0_ns = ioaccel_now_ns();
    out_inf->submit_kr = ctx->cq_submit(target_cq ? target_cq : ctx->cq, &sub);
    if (out_inf->submit_kr != kIOReturnSuccess) {
        Block_release(blk_sched);
        Block_release(blk_comp);
        ctx->shmem_del(ctx->shared, out_inf->kcmd_id);
        ctx->shmem_del(ctx->shared, out_inf->seg_id);
        dispatch_release(out_inf->sem_sched);
        dispatch_release(out_inf->sem_comp);
        free(out_inf->sched_st_box);
        free(out_inf->comp_st_box);
        free(out_inf->ts1_box);
        free(out_inf->ts2_box);
        return false;
    }
    return true;
}

static inline void ioaccel_wait_inflight(
    ioaccel_ctx_t *ctx,
    ioaccel_inflight_t *inf,
    ioaccel_submit_result_t *res
) {
    memset(res, 0, sizeof(*res));
    res->submit_kr = inf->submit_kr;
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)IOACCEL_WAIT_TIMEOUT_NS);
    res->wait_sched   = dispatch_semaphore_wait(inf->sem_sched, dl);
    res->wait_comp    = dispatch_semaphore_wait(inf->sem_comp, dl);
    res->elapsed_us   = (ioaccel_now_ns() - inf->t0_ns) / 1000ULL;
    res->sched_status = *inf->sched_st_box;
    res->comp_status  = *inf->comp_st_box;
    res->comp_ts1     = *inf->ts1_box;
    res->comp_ts2     = *inf->ts2_box;
    atomic_thread_fence(memory_order_seq_cst);

    ctx->shmem_del(ctx->shared, inf->kcmd_id);
    ctx->shmem_del(ctx->shared, inf->seg_id);
    dispatch_release(inf->sem_sched);
    dispatch_release(inf->sem_comp);
    free(inf->sched_st_box);
    free(inf->comp_st_box);
    free(inf->ts1_box);
    free(inf->ts2_box);
}

static inline bool ioaccel_submit_ib(
    ioaccel_ctx_t *ctx,
    uint32_t channel_idx,
    const ioaccel_buf_t *ib,
    uint32_t ib_dwords,
    const ioaccel_buf_t *const *rsrcs,
    const uint16_t *rsrc_flags,
    uint32_t rsrc_count,
    ioaccel_submit_result_t *res
) {
    ioaccel_inflight_t inf;
    if (!ioaccel_submit_ib_async(ctx, ctx->cq, channel_idx, ib, ib_dwords,
                                 rsrcs, rsrc_flags, rsrc_count,
                                 NULL, 0, NULL, 0, &inf)) {
        memset(res, 0, sizeof(*res));
        res->submit_kr = inf.submit_kr ? inf.submit_kr : kIOReturnError;
        return false;
    }
    ioaccel_wait_inflight(ctx, &inf, res);
    return true;
}

#endif /* ACCELVK_IOACCEL_COMMON_H */

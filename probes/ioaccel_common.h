/*
 * AccelVK Clean-Room IOAccelerator User-Space Helper Header
 * Zero Metal.framework dependency; dynamically loads IOAccelerator.framework.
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
#define IOACCEL_CHANNEL_GFX        1u
#define IOACCEL_CHANNEL_COMPUTE    2u
#define IOACCEL_CHANNEL_SDMA0      3u
#define IOACCEL_WAIT_TIMEOUT_NS    (2ULL * NSEC_PER_SEC)

typedef struct __attribute__((packed)) {
    uint32_t type;           /* +0x00: 0 = Shared SysMem */
    uint32_t cache_mode;     /* +0x04: 0 = Default WB */
    uint16_t plane_width;    /* +0x08: 1 */
    uint16_t plane_height;   /* +0x0a: 1 */
    uint16_t plane_bpe;      /* +0x0c: 1 */
    uint16_t _pad0e;
    uint64_t vid_mem_size;   /* +0x10: 0 */
    uint64_t sys_mem_size;   /* +0x18: page-aligned bytes */
    uint8_t  faces;          /* +0x20: 1 */
    uint8_t  mipmaps;        /* +0x21: 1 */
    uint8_t  samples;        /* +0x22: 0 */
    uint8_t  usage;          /* +0x23: 1 */
    uint32_t flags;          /* +0x24: 0x40 zero-fill */
    uint64_t _pad28;
    uint64_t gpu_va_hint;    /* +0x30 */
    uint64_t gpu_va_len;     /* +0x38 */
    uint64_t client_addr;    /* +0x40 */
    uint64_t client_addr2;   /* +0x48 */
    uint64_t vid_mem_size2;  /* +0x50: 0 */
    uint64_t sys_mem_size2;  /* +0x58: page-aligned bytes */
    uint8_t  _pad60[0xa4];
    uint32_t amd_buf_flags;  /* +0x104: 0x1000 */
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
    uint32_t segment_count;
    uint32_t reserved;
} ioaccel_seglist_hdr_t;

typedef struct __attribute__((packed)) {
    uint64_t kernel_command_id;
    uint32_t kcmd_start_offset;
    uint32_t kcmd_end_offset;
    uint32_t total_resources;
    uint32_t resource_group_count;
} ioaccel_seg_rsrc_hdr_t;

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

typedef void (^ioaccel_fence_block_t)(uint64_t ts1, uint64_t ts2, uint32_t status);

typedef CFTypeRef (*fn_IOAccelDeviceCreate)(io_service_t);
typedef CFTypeRef (*fn_IOAccelSharedCreate)(CFTypeRef);
typedef IOReturn  (*fn_IOAccelSharedCreateDeviceShmem)(CFTypeRef, uint32_t, void **, uint32_t *, uint32_t *);
typedef IOReturn  (*fn_IOAccelSharedDestroyDeviceShmem)(CFTypeRef, uint32_t);
typedef CFTypeRef (*fn_IOAccelResourceCreate)(CFTypeRef, const void *, size_t);
typedef uint64_t  (*fn_IOAccelResourceGetGPUVA)(CFTypeRef);
typedef void *    (*fn_IOAccelResourceGetDataBytes)(CFTypeRef);
typedef void *    (*fn_IOAccelResourceGetClientShared)(CFTypeRef, void **);
typedef CFTypeRef (*fn_IOAccelCommandQueueCreateWithQoS)(CFTypeRef, uint32_t);
typedef void      (*fn_IOAccelCommandQueueSetDispatchQueue)(CFTypeRef, dispatch_queue_t);
typedef IOReturn  (*fn_IOAccelCommandQueueSubmitCommandBuffers)(CFTypeRef, const ioaccel_submit_args_t *);

typedef struct {
    void *lib;
    io_service_t svc;
    io_name_t cls_name;
    CFTypeRef dev;
    CFTypeRef shared;
    CFTypeRef cq;
    dispatch_queue_t dq;

    fn_IOAccelDeviceCreate                    dev_create;
    fn_IOAccelSharedCreate                    sh_create;
    fn_IOAccelSharedCreateDeviceShmem         shmem_new;
    fn_IOAccelSharedDestroyDeviceShmem        shmem_del;
    fn_IOAccelResourceCreate                  res_create;
    fn_IOAccelResourceGetGPUVA                res_gpuva;
    fn_IOAccelResourceGetDataBytes            res_cpu;
    fn_IOAccelResourceGetClientShared         res_cshared;
    fn_IOAccelCommandQueueCreateWithQoS       cq_create;
    fn_IOAccelCommandQueueSetDispatchQueue    cq_setdq;
    fn_IOAccelCommandQueueSubmitCommandBuffers cq_submit;
} ioaccel_ctx_t;

typedef struct {
    CFTypeRef ref;
    uint64_t  gpu_va;
    void     *cpu;
    uint32_t  rsrc_id;
    uint32_t  size;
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
    IOA_SYM(dev_create,  fn_IOAccelDeviceCreate,                     "IOAccelDeviceCreate");
    IOA_SYM(sh_create,   fn_IOAccelSharedCreate,                     "IOAccelSharedCreate");
    IOA_SYM(shmem_new,   fn_IOAccelSharedCreateDeviceShmem,          "IOAccelSharedCreateDeviceShmem");
    IOA_SYM(shmem_del,   fn_IOAccelSharedDestroyDeviceShmem,         "IOAccelSharedDestroyDeviceShmem");
    IOA_SYM(res_create,  fn_IOAccelResourceCreate,                   "IOAccelResourceCreate");
    IOA_SYM(res_gpuva,   fn_IOAccelResourceGetGPUVA,                 "IOAccelResourceGetGPUVirtualAddress");
    IOA_SYM(res_cpu,     fn_IOAccelResourceGetDataBytes,             "IOAccelResourceGetDataBytes");
    IOA_SYM(res_cshared, fn_IOAccelResourceGetClientShared,          "IOAccelResourceGetClientShared");
    IOA_SYM(cq_create,   fn_IOAccelCommandQueueCreateWithQoS,        "IOAccelCommandQueueCreateWithQoS");
    IOA_SYM(cq_setdq,    fn_IOAccelCommandQueueSetDispatchQueue,     "IOAccelCommandQueueSetDispatchQueue");
    IOA_SYM(cq_submit,   fn_IOAccelCommandQueueSubmitCommandBuffers, "IOAccelCommandQueueSubmitCommandBuffers");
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

static inline bool ioaccel_buf_alloc(ioaccel_ctx_t *ctx, uint32_t size, ioaccel_buf_t *out) {
    memset(out, 0, sizeof(*out));
    amd_new_resource_args_t a;
    memset(&a, 0, sizeof(a));
    a.plane_width = 1;
    a.plane_height = 1;
    a.plane_bpe = 1;
    a.sys_mem_size = size;
    a.faces = 1;
    a.mipmaps = 1;
    a.usage = 1;
    a.flags = 0x40;
    a.sys_mem_size2 = size;
    a.amd_buf_flags = 0x1000;

    out->ref = ctx->res_create(ctx->shared, &a, sizeof(a));
    if (!out->ref) return false;
    out->gpu_va = ctx->res_gpuva(out->ref);
    out->cpu    = ctx->res_cpu(out->ref);
    uint8_t *cs = (uint8_t *)ctx->res_cshared(out->ref, NULL);
    out->rsrc_id = *(const uint32_t *)(cs + 0x100);
    out->size = size;
    return true;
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
    memset(res, 0, sizeof(*res));
    if (rsrc_count == 0 || rsrc_count > 6) return false;

    void *kcmd_va = NULL, *seg_va = NULL;
    uint32_t kcmd_sz = 0, kcmd_id = 0, seg_sz = 0, seg_id = 0;
    if (ctx->shmem_new(ctx->shared, 4096u, &kcmd_va, &kcmd_sz, &kcmd_id) != kIOReturnSuccess ||
        ctx->shmem_new(ctx->shared, 4096u, &seg_va, &seg_sz, &seg_id) != kIOReturnSuccess) {
        return false;
    }

    memset(kcmd_va, 0, 4096u);
    amd_kcmd_set_channel_t *k_ch = (amd_kcmd_set_channel_t *)kcmd_va;
    k_ch->type = 0x10000u;
    k_ch->size = sizeof(*k_ch);
    k_ch->channel_idx = channel_idx;
    k_ch->ext_noop_offset = 0;

    amd_kcmd_submit_ib_t *k_sub = (amd_kcmd_submit_ib_t *)((uint8_t *)kcmd_va + sizeof(*k_ch));
    k_sub->type = 0x10001u;
    k_sub->size = sizeof(*k_sub);
    k_sub->ib_gpu_addr = ib->gpu_va;
    k_sub->ib_size_dwords = ib_dwords;
    k_sub->resource_id = ib->rsrc_id;
    k_sub->flags = 0;

    memset(seg_va, 0, 4096u);
    ioaccel_seglist_hdr_t *sh = (ioaccel_seglist_hdr_t *)seg_va;
    sh->seglist_id = 0;
    sh->segment_count = 1;
    sh->reserved = 0;

    ioaccel_seg_rsrc_hdr_t *rh = (ioaccel_seg_rsrc_hdr_t *)((uint8_t *)seg_va + sizeof(*sh));
    rh->kernel_command_id = 0;
    rh->kcmd_start_offset = 0;
    rh->kcmd_end_offset = (uint32_t)(sizeof(*k_ch) + sizeof(*k_sub));
    rh->total_resources = rsrc_count;
    rh->resource_group_count = 1;

    ioaccel_rsrc_group_t *rg = (ioaccel_rsrc_group_t *)((uint8_t *)rh + sizeof(*rh));
    for (uint32_t i = 0; i < rsrc_count; i++) {
        rg->resource_id[i]    = rsrcs[i]->rsrc_id;
        rg->resource_size[i]  = rsrcs[i]->size;
        rg->resource_flags[i] = rsrc_flags[i];
    }
    rg->next_group = 0xFFFFu;
    rg->count = (uint16_t)rsrc_count;

    dispatch_semaphore_t sem_sched = dispatch_semaphore_create(0);
    dispatch_semaphore_t sem_comp  = dispatch_semaphore_create(0);
    __block uint32_t sched_st = 0xFFFFFFFFu, comp_st = 0xFFFFFFFFu;
    __block uint64_t ts1 = 0, ts2 = 0;

    ioaccel_fence_block_t blk_sched = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        (void)t1; (void)t2;
        sched_st = st;
        dispatch_semaphore_signal(sem_sched);
    });
    ioaccel_fence_block_t blk_comp = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        ts1 = t1; ts2 = t2; comp_st = st;
        dispatch_semaphore_signal(sem_comp);
    });

    ioaccel_submit_args_t sub = {0};
    sub.version = 0;
    sub.count = 1;
    sub.cmds[0].kcmd_shmem_id = kcmd_id;
    sub.cmds[0].seglist_shmem_id = seg_id;
    sub.cmds[0].notify_1 = (uint64_t)(uintptr_t)blk_sched;
    sub.cmds[0].notify_2 = (uint64_t)(uintptr_t)blk_comp;

    atomic_thread_fence(memory_order_seq_cst);
    uint64_t t0 = ioaccel_now_ns();
    res->submit_kr = ctx->cq_submit(ctx->cq, &sub);
    if (res->submit_kr != kIOReturnSuccess) {
        Block_release(blk_sched);
        Block_release(blk_comp);
    } else {
        dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)IOACCEL_WAIT_TIMEOUT_NS);
        res->wait_sched = dispatch_semaphore_wait(sem_sched, dl);
        res->wait_comp  = dispatch_semaphore_wait(sem_comp, dl);
        res->elapsed_us = (ioaccel_now_ns() - t0) / 1000ULL;
        res->sched_status = sched_st;
        res->comp_status  = comp_st;
        res->comp_ts1 = ts1;
        res->comp_ts2 = ts2;
    }
    atomic_thread_fence(memory_order_seq_cst);

    ctx->shmem_del(ctx->shared, kcmd_id);
    ctx->shmem_del(ctx->shared, seg_id);
    dispatch_release(sem_sched);
    dispatch_release(sem_comp);
    return (res->submit_kr == kIOReturnSuccess);
}

#endif /* ACCELVK_IOACCEL_COMMON_H */

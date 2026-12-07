/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AccelVK Gate 1 Hardware Handshake Probe
 * Clean-room user-space RDNA2 PM4 submission via IOAccelerator (zero Metal.framework linkage).
 * Supports: --mode nop|write  --channel gfx|compute
 */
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
#define BUF_SIZE                   4096u
#define IB_DWORDS                  16u
#define MAGIC_VALUE                0xCAFEBABEu
#define WAIT_TIMEOUT_NS            (2ULL * NSEC_PER_SEC)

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
    uint32_t channel_idx;     /* 1 = GFX, 2 = Compute/ACE */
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

typedef CFTypeRef (*fn_DeviceCreate)(io_service_t);
typedef CFTypeRef (*fn_SharedCreate)(CFTypeRef);
typedef IOReturn  (*fn_SharedCreateDeviceShmem)(CFTypeRef, uint32_t, void **, uint32_t *, uint32_t *);
typedef IOReturn  (*fn_SharedDestroyDeviceShmem)(CFTypeRef, uint32_t);
typedef CFTypeRef (*fn_ResourceCreate)(CFTypeRef, const void *, size_t);
typedef uint64_t  (*fn_ResourceGetGPUVA)(CFTypeRef);
typedef void *    (*fn_ResourceGetDataBytes)(CFTypeRef);
typedef void *    (*fn_ResourceGetClientShared)(CFTypeRef, void **);
typedef CFTypeRef (*fn_CommandQueueCreateWithQoS)(CFTypeRef, uint32_t);
typedef void      (*fn_CommandQueueSetDispatchQueue)(CFTypeRef, dispatch_queue_t);
typedef IOReturn  (*fn_CommandQueueSubmitCommandBuffers)(CFTypeRef, const ioaccel_submit_args_t *);

static bool read_perf_stat(io_service_t svc, CFStringRef key, int64_t *out_val) {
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

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void init_shared_buf_args(amd_new_resource_args_t *a, uint64_t len) {
    memset(a, 0, sizeof(*a));
    a->plane_width = 1;
    a->plane_height = 1;
    a->plane_bpe = 1;
    a->sys_mem_size = len;
    a->faces = 1;
    a->mipmaps = 1;
    a->usage = 1;
    a->flags = 0x40;
    a->sys_mem_size2 = len;
    a->amd_buf_flags = 0x1000;
}

int main(int argc, char **argv) {
    bool write_mode = false;
    uint32_t channel_idx = 1; /* 1 = GFX, 2 = Compute/ACE */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "write") == 0) write_mode = true;
            else if (strcmp(argv[i], "nop") == 0) write_mode = false;
            else { fprintf(stderr, "Invalid --mode: %s\n", argv[i]); return 2; }
        } else if (strcmp(argv[i], "--channel") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "gfx") == 0) channel_idx = 1;
            else if (strcmp(argv[i], "compute") == 0) channel_idx = 2;
            else { fprintf(stderr, "Invalid --channel: %s\n", argv[i]); return 2; }
        } else {
            fprintf(stderr, "Usage: %s [--mode nop|write] [--channel gfx|compute]\n", argv[0]);
            return 2;
        }
    }

    void *lib = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator", RTLD_NOW);
    if (!lib) { fprintf(stderr, "dlopen IOAccelerator failed: %s\n", dlerror()); return 1; }

    #define LOAD_SYM(var, type, name) type var = (type)dlsym(lib, name); \
        if (!(var)) { fprintf(stderr, "dlsym(%s) failed\n", name); return 1; }
    LOAD_SYM(f_dev_create,   fn_DeviceCreate,                      "IOAccelDeviceCreate");
    LOAD_SYM(f_sh_create,    fn_SharedCreate,                      "IOAccelSharedCreate");
    LOAD_SYM(f_shmem_new,    fn_SharedCreateDeviceShmem,           "IOAccelSharedCreateDeviceShmem");
    LOAD_SYM(f_shmem_del,    fn_SharedDestroyDeviceShmem,          "IOAccelSharedDestroyDeviceShmem");
    LOAD_SYM(f_res_create,   fn_ResourceCreate,                    "IOAccelResourceCreate");
    LOAD_SYM(f_res_gpuva,    fn_ResourceGetGPUVA,                  "IOAccelResourceGetGPUVirtualAddress");
    LOAD_SYM(f_res_cpu,      fn_ResourceGetDataBytes,              "IOAccelResourceGetDataBytes");
    LOAD_SYM(f_res_cshared,  fn_ResourceGetClientShared,           "IOAccelResourceGetClientShared");
    LOAD_SYM(f_cq_create,    fn_CommandQueueCreateWithQoS,         "IOAccelCommandQueueCreateWithQoS");
    LOAD_SYM(f_cq_setdq,     fn_CommandQueueSetDispatchQueue,      "IOAccelCommandQueueSetDispatchQueue");
    LOAD_SYM(f_cq_submit,    fn_CommandQueueSubmitCommandBuffers,  "IOAccelCommandQueueSubmitCommandBuffers");
    #undef LOAD_SYM

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!svc) { fprintf(stderr, "IOServiceMatching(IOAccelerator) failed\n"); return 1; }

    io_name_t cls_name = {0};
    IOObjectGetClass(svc, cls_name);
    int64_t rec_before = -1, orphan_before = -1;
    read_perf_stat(svc, CFSTR("recoveryCount"), &rec_before);
    read_perf_stat(svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_before);
    printf("[gate1] accelerator=%s mode=%s channel=%s(%u)\n",
           cls_name, write_mode ? "write" : "nop", channel_idx == 1 ? "gfx" : "compute", channel_idx);
    printf("[gate1] pre  recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_before, orphan_before);

    CFTypeRef dev = f_dev_create(svc);
    CFTypeRef shared = dev ? f_sh_create(dev) : NULL;
    CFTypeRef cq = shared ? f_cq_create(shared, 2) : NULL;
    if (!dev || !shared || !cq) { fprintf(stderr, "IOAccel init failed\n"); return 1; }

    dispatch_queue_t dq = dispatch_queue_create("com.accelvk.gate1.cq", DISPATCH_QUEUE_SERIAL);
    f_cq_setdq(cq, dq);

    amd_new_resource_args_t args;
    init_shared_buf_args(&args, BUF_SIZE);
    CFTypeRef ib_res  = f_res_create(shared, &args, sizeof(args));
    CFTypeRef dst_res = f_res_create(shared, &args, sizeof(args));
    if (!ib_res || !dst_res) { fprintf(stderr, "IOAccelResourceCreate failed\n"); return 1; }

    uint64_t ib_gpu_va  = f_res_gpuva(ib_res);
    uint64_t dst_gpu_va = f_res_gpuva(dst_res);
    uint32_t *ib_cpu    = (uint32_t *)f_res_cpu(ib_res);
    uint32_t *dst_cpu   = (uint32_t *)f_res_cpu(dst_res);
    uint8_t *ib_cs      = (uint8_t *)f_res_cshared(ib_res, NULL);
    uint8_t *dst_cs     = (uint8_t *)f_res_cshared(dst_res, NULL);
    uint32_t ib_rsrc_id  = *(const uint32_t *)(ib_cs + 0x100);
    uint32_t dst_rsrc_id = *(const uint32_t *)(dst_cs + 0x100);

    printf("[gate1] ib : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", ib_rsrc_id, ib_gpu_va, (void *)ib_cpu);
    printf("[gate1] dst: rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", dst_rsrc_id, dst_gpu_va, (void *)dst_cpu);

    void *kcmd_va = NULL, *seg_va = NULL;
    uint32_t kcmd_sz = 0, kcmd_id = 0, seg_sz = 0, seg_id = 0;
    IOReturn kr1 = f_shmem_new(shared, BUF_SIZE, &kcmd_va, &kcmd_sz, &kcmd_id);
    IOReturn kr2 = f_shmem_new(shared, BUF_SIZE, &seg_va, &seg_sz, &seg_id);
    if (kr1 != kIOReturnSuccess || kr2 != kIOReturnSuccess) {
        fprintf(stderr, "IOAccelSharedCreateDeviceShmem failed: kr1=0x%x kr2=0x%x\n", kr1, kr2);
        return 1;
    }

    memset(ib_cpu, 0, BUF_SIZE);
    memset(dst_cpu, 0, 64);
    uint32_t pre_val = *(volatile uint32_t *)dst_cpu;

    if (!write_mode) {
        ib_cpu[0] = 0xC00E1000u; /* PKT3_NOP: 16 DWORDs (64 B) */
    } else {
        ib_cpu[0] = 0xC0033700u; /* PKT3_WRITE_DATA: 5 DWORDs */
        ib_cpu[1] = 0x00100500u; /* engine_sel=0(ME/MEC), dst_sel=5(MEM), wr_confirm=1 */
        ib_cpu[2] = (uint32_t)(dst_gpu_va & 0xFFFFFFFFu);
        ib_cpu[3] = (uint32_t)(dst_gpu_va >> 32);
        ib_cpu[4] = MAGIC_VALUE;
        ib_cpu[5] = 0xC0091000u; /* PKT3_NOP: 11 DWORDs -> total 16 DWORDs (64 B) */
    }

    memset(kcmd_va, 0, BUF_SIZE);
    amd_kcmd_set_channel_t *k_ch = (amd_kcmd_set_channel_t *)kcmd_va;
    k_ch->type = 0x10000u;
    k_ch->size = sizeof(*k_ch);
    k_ch->channel_idx = channel_idx;
    k_ch->ext_noop_offset = 0;

    amd_kcmd_submit_ib_t *k_sub = (amd_kcmd_submit_ib_t *)((uint8_t *)kcmd_va + sizeof(*k_ch));
    k_sub->type = 0x10001u;
    k_sub->size = sizeof(*k_sub);
    k_sub->ib_gpu_addr = ib_gpu_va;
    k_sub->ib_size_dwords = IB_DWORDS;
    k_sub->resource_id = ib_rsrc_id;
    k_sub->flags = 0;

    memset(seg_va, 0, BUF_SIZE);
    ioaccel_seglist_hdr_t *sh = (ioaccel_seglist_hdr_t *)seg_va;
    sh->seglist_id = 0;
    sh->segment_count = 1;
    sh->reserved = 0;

    ioaccel_seg_rsrc_hdr_t *rh = (ioaccel_seg_rsrc_hdr_t *)((uint8_t *)seg_va + sizeof(*sh));
    rh->kernel_command_id = 0;
    rh->kcmd_start_offset = 0;
    rh->kcmd_end_offset = (uint32_t)(sizeof(*k_ch) + sizeof(*k_sub));
    rh->total_resources = write_mode ? 2u : 1u;
    rh->resource_group_count = 1;

    ioaccel_rsrc_group_t *rg = (ioaccel_rsrc_group_t *)((uint8_t *)rh + sizeof(*rh));
    rg->resource_id[0] = ib_rsrc_id;
    rg->resource_size[0] = BUF_SIZE;
    rg->resource_flags[0] = 0x00u;
    if (write_mode) {
        rg->resource_id[1] = dst_rsrc_id;
        rg->resource_size[1] = BUF_SIZE;
        rg->resource_flags[1] = 0x09u; /* write/dirty */
    }
    rg->next_group = 0xFFFFu;
    rg->count = write_mode ? 2u : 1u;

    dispatch_semaphore_t sem_sched = dispatch_semaphore_create(0);
    dispatch_semaphore_t sem_comp  = dispatch_semaphore_create(0);
    __block uint32_t sched_status = 0xFFFFFFFFu, comp_status = 0xFFFFFFFFu;
    __block uint64_t comp_ts1 = 0, comp_ts2 = 0;

    ioaccel_fence_block_t blk_sched = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        (void)t1; (void)t2;
        sched_status = st;
        dispatch_semaphore_signal(sem_sched);
    });
    ioaccel_fence_block_t blk_comp = Block_copy(^(uint64_t t1, uint64_t t2, uint32_t st) {
        comp_ts1 = t1; comp_ts2 = t2; comp_status = st;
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
    uint64_t t0 = now_ns();
    IOReturn kr = f_cq_submit(cq, &sub);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[gate1] FAIL: IOAccelCommandQueueSubmitCommandBuffers returned 0x%08x\n", kr);
        Block_release(blk_sched);
        Block_release(blk_comp);
        return 1;
    }

    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)WAIT_TIMEOUT_NS);
    long w_sched = dispatch_semaphore_wait(sem_sched, dl);
    long w_comp  = dispatch_semaphore_wait(sem_comp, dl);
    uint64_t elapsed_us = (now_ns() - t0) / 1000ULL;
    atomic_thread_fence(memory_order_seq_cst);

    uint32_t post_val = *(volatile uint32_t *)dst_cpu;
    int64_t rec_after = -1, orphan_after = -1;
    read_perf_stat(svc, CFSTR("recoveryCount"), &rec_after);
    read_perf_stat(svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_after);

    printf("[gate1] submit=0x%08x wait_sched=%ld(st=0x%x) wait_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us\n",
           kr, w_sched, sched_status, w_comp, comp_status, elapsed_us);
    printf("[gate1] gpu_ts=(%" PRIu64 ", %" PRIu64 ") dst[0]: 0x%08x -> 0x%08x\n",
           comp_ts1, comp_ts2, pre_val, post_val);
    printf("[gate1] post recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_after, orphan_after);

    bool ok = (w_sched == 0 && w_comp == 0 && sched_status == 0 && comp_status == 0 &&
               rec_before >= 0 && rec_after == rec_before &&
               (!write_mode || post_val == MAGIC_VALUE));
    printf("[gate1] RESULT=%s\n", ok ? "PASS" : "FAIL");

    f_shmem_del(shared, kcmd_id);
    f_shmem_del(shared, seg_id);
    CFRelease(dst_res);
    CFRelease(ib_res);
    CFRelease(cq);
    CFRelease(shared);
    CFRelease(dev);
    dispatch_release(dq);
    dispatch_release(sem_sched);
    dispatch_release(sem_comp);
    IOObjectRelease(svc);
    return ok ? 0 : 1;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AccelVK Gate 2 Native RDNA2 (gfx1031) Compute Shader Probe
 * Executes clean-room LLVM-assembled gfx1031 machine code directly on IOAccel
 * Compute/ACE ring (channel_idx=2) with zero Metal.framework linkage.
 *
 * Tests:
 *   --test store            : 64-thread global_store_dword (0x13370000 + tid)
 *   --test wave64_atomic64  : True Wave64 (CS_W32_EN=0) v_mbcnt_lo/hi lane IDs
 *                             + native 64-bit global_atomic_umax_x2
 */
#include "ioaccel_common.h"

#define BUF_SIZE        4096u
#define THREAD_COUNT    64u
#define STORE_BASE_TAG  0x13370000u
#define ATOMIC64_OFFSET 0x100u
#define EXPECTED_UMAX64 0xCAFE003FBEEF003FULL

/*
 * Shader 2A (gfx1031, assembled with LLVM 23.1.3 llvm-mc -triple=amdgcn-- -mcpu=gfx1031):
 *   Input: s[0:1] = dst_gpu_va, v0 = workitem_id_x (0..63)
 *   00: v_lshlrev_b32_e32 v1, 2, v0              ; 0x34020082
 *   04: v_add_nc_u32_e32 v2, 0x13370000, v0      ; 0x4a0400ff, 0x13370000
 *   0c: global_store_dword v1, v2, s[0:1]        ; 0xdc708000, 0x00000201
 *   14: s_waitcnt_vscnt null, 0x0                ; 0xbbfd0000
 *   18: s_endpgm                                 ; 0xbf810000
 */
static const uint32_t k_shader_store[] = {
    0x34020082u,
    0x4a0400ffu, 0x13370000u,
    0xdc708000u, 0x00000201u,
    0xbbfd0000u,
    0xbf810000u,
};

/*
 * Shader 2B (gfx1031, Wave64, assembled with LLVM 23.1.3 llvm-mc -mattr=-wavefrontsize32,+wavefrontsize64):
 *   Input: s[0:1] = dst_gpu_va (dst_lanes[64] at +0x000, uint64_t dst_atomic64 at +0x100)
 *          v0     = workitem_id_x (0..63)
 *   00: v_mbcnt_lo_u32_b32 v1, -1, 0             ; 0xd7650001, 0x020100c1
 *   08: v_mbcnt_hi_u32_b32 v1, -1, v1            ; 0xd7660001, 0x020202c1
 *   10: v_lshlrev_b32_e32 v2, 2, v0              ; 0x34040082
 *   14: global_store_dword v2, v1, s[0:1]        ; 0xdc708000, 0x00000102
 *   1c: v_or_b32_e32 v4, 0xbeef0000, v0          ; 0x380800ff, 0xbeef0000
 *   24: v_or_b32_e32 v5, 0xcafe0000, v0          ; 0x380a00ff, 0xcafe0000
 *   2c: v_mov_b32_e32 v3, 0x100                  ; 0x7e0602ff, 0x00000100
 *   34: global_atomic_umax_x2 v3, v[4:5], s[0:1] ; 0xdd608000, 0x00000403
 *   3c: s_waitcnt_vscnt null, 0x0                ; 0xbbfd0000
 *   40: s_endpgm                                 ; 0xbf810000
 */
static const uint32_t k_shader_wave64_atomic64[] = {
    0xd7650001u, 0x020100c1u,
    0xd7660001u, 0x020202c1u,
    0x34040082u,
    0xdc708000u, 0x00000102u,
    0x380800ffu, 0xbeef0000u,
    0x380a00ffu, 0xcafe0000u,
    0x7e0602ffu, 0x00000100u,
    0xdd608000u, 0x00000403u,
    0xbbfd0000u,
    0xbf810000u,
};

static inline void emit_acquire_mem_full(uint32_t *ib, uint32_t *n) {
    /* GFX10.3 PKT3_ACQUIRE_MEM: GCR_CNTL=0x0001C381 (GLI_INV|GLK_WB|GLK_INV|GLV_INV|GL2_WB|GL2_INV|GL2_US) */
    ib[(*n)++] = 0xC0065800u;
    ib[(*n)++] = 0x00000000u; /* CP_COHER_CNTL = 0 (GFX10 uses GCR_CNTL) */
    ib[(*n)++] = 0xFFFFFF00u; /* CP_COHER_SIZE */
    ib[(*n)++] = 0x000000FFu; /* CP_COHER_SIZE_HI */
    ib[(*n)++] = 0x00000000u; /* CP_COHER_BASE */
    ib[(*n)++] = 0x00000000u; /* CP_COHER_BASE_HI */
    ib[(*n)++] = 0x0000000Au; /* POLL_INTERVAL */
    ib[(*n)++] = 0x0001C381u; /* GCR_CNTL */
}

static uint32_t build_compute_ib(
    uint32_t *ib,
    uint64_t shader_gpu_va,
    uint64_t dst_gpu_va,
    bool wave64_mode
) {
    uint32_t n = 0;

    /* 1. Pre-dispatch cache invalidate (ensures SQC I-cache + GL2 see CPU-uploaded shader & zeroed dst) */
    emit_acquire_mem_full(ib, &n);

    /* 2. COMPUTE_PGM_LO / COMPUTE_PGM_HI (SH 0x20C..0x20D, 256-byte aligned >> 8) */
    ib[n++] = 0xC0027602u;
    ib[n++] = 0x0000020Cu;
    ib[n++] = (uint32_t)(shader_gpu_va >> 8);
    ib[n++] = (uint32_t)(shader_gpu_va >> 40);

    /* 3. COMPUTE_PGM_RSRC1 / RSRC2 (SH 0x212..0x213)
     *    RSRC1: VGPRS=3 (16 VGPRs in Wave64 / 32 in Wave32), SGPRS=0, FLOAT_MODE=0xC0, DX10_CLAMP=1
     *    RSRC2: USER_SGPR=2 (s0:s1), TIDIG_COMP_CNT=0 (v0 = workitem_id_x)
     */
    ib[n++] = 0xC0027602u;
    ib[n++] = 0x00000212u;
    ib[n++] = 0x002C0003u;
    ib[n++] = 0x00000004u;

    /* 4. COMPUTE_PGM_RSRC3 (SH 0x228, GFX10+) */
    ib[n++] = 0xC0017602u;
    ib[n++] = 0x00000228u;
    ib[n++] = 0x00000000u;

    /* 5. COMPUTE_RESOURCE_LIMITS (0x215), STATIC_THREAD_MGMT_SE0/1 (0x216..0x217),
     *    TMPRING_SIZE (0x218), STATIC_THREAD_MGMT_SE2/3 (0x219..0x21A)
     */
    ib[n++] = 0xC0067602u;
    ib[n++] = 0x00000215u;
    ib[n++] = 0x00000000u;
    ib[n++] = 0xFFFFFFFFu;
    ib[n++] = 0xFFFFFFFFu;
    ib[n++] = 0x00000000u;
    ib[n++] = 0xFFFFFFFFu;
    ib[n++] = 0xFFFFFFFFu;

    /* 6. COMPUTE_START_X/Y/Z (0x204..0x206) & COMPUTE_NUM_THREAD_X/Y/Z (0x207..0x209) */
    ib[n++] = 0xC0067602u;
    ib[n++] = 0x00000204u;
    ib[n++] = 0u;
    ib[n++] = 0u;
    ib[n++] = 0u;
    ib[n++] = THREAD_COUNT;
    ib[n++] = 1u;
    ib[n++] = 1u;

    /* 7. COMPUTE_USER_DATA_0/1 (0x240..0x241 -> s0:s1 = dst_gpu_va) */
    ib[n++] = 0xC0027602u;
    ib[n++] = 0x00000240u;
    ib[n++] = (uint32_t)(dst_gpu_va & 0xFFFFFFFFu);
    ib[n++] = (uint32_t)(dst_gpu_va >> 32);

    /* 8. PKT3_DISPATCH_DIRECT (1x1x1 threadgroup)
     *    COMPUTE_SHADER_EN(0x1) | FORCE_START_AT_000(0x4) | ORDER_MODE(0x40)
     *    | CS_W32_EN(0x8000 for Wave32, 0 for Wave64)
     */
    uint32_t initiator = 0x00000045u | (wave64_mode ? 0u : 0x00008000u);
    ib[n++] = 0xC0031500u;
    ib[n++] = 1u;
    ib[n++] = 1u;
    ib[n++] = 1u;
    ib[n++] = initiator;

    /* 9. Post-dispatch CS_PARTIAL_FLUSH + full GL2 writeback/invalidate */
    ib[n++] = 0xC0004600u; /* PKT3_EVENT_WRITE */
    ib[n++] = 0x00000407u; /* CS_PARTIAL_FLUSH (0x07), EVENT_INDEX=4 */
    emit_acquire_mem_full(ib, &n);

    /* 10. Pad IB to 64-byte boundary (multiple of 16 DWORDs) */
    pm4_pad64(ib, &n);
    return n;
}

int main(int argc, char **argv) {
    bool wave64_test = false;
    uint32_t channel_idx = IOACCEL_CHANNEL_COMPUTE;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "store") == 0) wave64_test = false;
            else if (strcmp(argv[i], "wave64_atomic64") == 0) wave64_test = true;
            else { fprintf(stderr, "Invalid --test: %s\n", argv[i]); return 2; }
        } else if (strcmp(argv[i], "--channel") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "compute") == 0) channel_idx = IOACCEL_CHANNEL_COMPUTE;
            else if (strcmp(argv[i], "gfx") == 0) channel_idx = IOACCEL_CHANNEL_GFX;
            else { fprintf(stderr, "Invalid --channel: %s\n", argv[i]); return 2; }
        } else {
            fprintf(stderr, "Usage: %s [--test store|wave64_atomic64] [--channel compute|gfx]\n", argv[0]);
            return 2;
        }
    }

    ioaccel_ctx_t ctx;
    if (!ioaccel_ctx_init(&ctx, "com.accelvk.gate2.cq")) return 1;

    int64_t rec_before = -1, orphan_before = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_before);
    ioaccel_read_perf_stat(ctx.svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_before);

    printf("[gate2] accelerator=%s test=%s channel=%s(%u) wave=%s\n",
           ctx.cls_name,
           wave64_test ? "wave64_atomic64" : "store",
           channel_idx == IOACCEL_CHANNEL_COMPUTE ? "compute" : "gfx",
           channel_idx,
           wave64_test ? "wave64(CS_W32_EN=0)" : "wave32(CS_W32_EN=1)");
    printf("[gate2] pre  recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_before, orphan_before);

    ioaccel_buf_t ib_buf, sh_buf, dst_buf;
    if (!ioaccel_buf_alloc(&ctx, BUF_SIZE, &ib_buf) ||
        !ioaccel_buf_alloc(&ctx, BUF_SIZE, &sh_buf) ||
        !ioaccel_buf_alloc(&ctx, BUF_SIZE, &dst_buf)) {
        fprintf(stderr, "[gate2] FAIL: buffer allocation failed\n");
        ioaccel_ctx_destroy(&ctx);
        return 1;
    }

    printf("[gate2] ib    : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", ib_buf.rsrc_id, ib_buf.gpu_va, ib_buf.cpu);
    printf("[gate2] shader: rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p (align256=%s)\n",
           sh_buf.rsrc_id, sh_buf.gpu_va, sh_buf.cpu, (sh_buf.gpu_va & 0xFFu) == 0 ? "ok" : "BAD");
    printf("[gate2] dst   : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", dst_buf.rsrc_id, dst_buf.gpu_va, dst_buf.cpu);

    /* Upload shader machine code (zero-padded 4KB page) */
    memset(sh_buf.cpu, 0, BUF_SIZE);
    if (!wave64_test) {
        memcpy(sh_buf.cpu, k_shader_store, sizeof(k_shader_store));
    } else {
        memcpy(sh_buf.cpu, k_shader_wave64_atomic64, sizeof(k_shader_wave64_atomic64));
    }

    /* Initialize destination buffer with sentinel values */
    memset(dst_buf.cpu, 0, BUF_SIZE);
    uint32_t *dst32 = (uint32_t *)dst_buf.cpu;
    if (wave64_test) {
        for (uint32_t i = 0; i < THREAD_COUNT; i++) dst32[i] = 0xFFFFFFFFu;
        *(volatile uint64_t *)((uint8_t *)dst_buf.cpu + ATOMIC64_OFFSET) = 0ULL;
    }

    /* Build PM4 compute IB */
    memset(ib_buf.cpu, 0, BUF_SIZE);
    uint32_t ib_dwords = build_compute_ib((uint32_t *)ib_buf.cpu, sh_buf.gpu_va, dst_buf.gpu_va, wave64_test);

    const ioaccel_buf_t *rsrcs[3] = { &ib_buf, &sh_buf, &dst_buf };
    const uint16_t rflags[3] = { 0x00u, 0x00u, 0x09u };
    ioaccel_submit_result_t sres;
    bool submitted = ioaccel_submit_ib(&ctx, channel_idx, &ib_buf, ib_dwords, rsrcs, rflags, 3, &sres);

    int64_t rec_after = -1, orphan_after = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_after);
    ioaccel_read_perf_stat(ctx.svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_after);

    printf("[gate2] ib_dwords=%u submit=0x%08x wait_sched=%ld(st=0x%x) wait_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us\n",
           ib_dwords, sres.submit_kr, sres.wait_sched, sres.sched_status,
           sres.wait_comp, sres.comp_status, sres.elapsed_us);
    printf("[gate2] gpu_ts=(%" PRIu64 ", %" PRIu64 ")\n", sres.comp_ts1, sres.comp_ts2);

    bool data_ok = false;
    if (!wave64_test) {
        uint32_t pass_cnt = 0;
        for (uint32_t i = 0; i < THREAD_COUNT; i++) {
            uint32_t got = ((volatile uint32_t *)dst32)[i];
            uint32_t exp = STORE_BASE_TAG + i;
            if (got == exp) pass_cnt++;
            else if (pass_cnt < 4 || i < 4) {
                printf("[gate2] MISMATCH dst[%u]: got=0x%08x exp=0x%08x\n", i, got, exp);
            }
        }
        printf("[gate2] store verify: %u/%u exact (dst[0]=0x%08x dst[31]=0x%08x dst[63]=0x%08x)\n",
               pass_cnt, THREAD_COUNT, dst32[0], dst32[31], dst32[63]);
        data_ok = (pass_cnt == THREAD_COUNT);
    } else {
        uint32_t lane_ok = 0;
        for (uint32_t i = 0; i < THREAD_COUNT; i++) {
            uint32_t got = ((volatile uint32_t *)dst32)[i];
            if (got == i) lane_ok++;
            else if (i < 4 || (i >= 32 && i < 36)) {
                printf("[gate2] LANE MISMATCH dst_lanes[%u]: got=%u exp=%u\n", i, got, i);
            }
        }
        uint64_t got_u64 = *(volatile uint64_t *)((uint8_t *)dst_buf.cpu + ATOMIC64_OFFSET);
        printf("[gate2] wave64 lanes verify: %u/%u exact (lane[0]=%u lane[31]=%u lane[32]=%u lane[63]=%u)\n",
               lane_ok, THREAD_COUNT, dst32[0], dst32[31], dst32[32], dst32[63]);
        printf("[gate2] global_atomic_umax_x2: got=0x%016" PRIx64 " exp=0x%016" PRIx64 " (%s)\n",
               got_u64, (uint64_t)EXPECTED_UMAX64, got_u64 == EXPECTED_UMAX64 ? "MATCH" : "MISMATCH");
        data_ok = (lane_ok == THREAD_COUNT && got_u64 == EXPECTED_UMAX64);
    }

    printf("[gate2] post recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_after, orphan_after);

    bool ok = (submitted && sres.wait_sched == 0 && sres.wait_comp == 0 &&
               sres.sched_status == 0 && sres.comp_status == 0 &&
               rec_before >= 0 && rec_after == rec_before && data_ok);
    printf("[gate2] RESULT=%s\n", ok ? "PASS" : "FAIL");

    ioaccel_buf_free(&dst_buf);
    ioaccel_buf_free(&sh_buf);
    ioaccel_buf_free(&ib_buf);
    ioaccel_ctx_destroy(&ctx);
    return ok ? 0 : 1;
}

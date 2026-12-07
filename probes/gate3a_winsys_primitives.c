/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * AccelVK Gate 3A Winsys Primitives Probe
 * Verifies the 4 foundational kernel primitives needed for Mesa winsys/ioaccel:
 *   --test hwinfo            : sel 0x100 (516 B) + IOAccelDeviceGetConfig64 + gpu_va_hint probe
 *   --test vram_sdma         : Private VRAM BO (type=0x40) + SDMA5 copy (src -> vram -> dst)
 *   --test multi_rsrc        : >6 resources across 2 IOAccelResourceGroups (10 BOs, 8 WRITE_DATA)
 *   --test cross_queue_event : 2 queues (SDMA0 -> Signal(1) -> Wait(1) -> Compute VRAM->dst)
 */
#include "ioaccel_common.h"

#define BUF_SIZE     4096u
#define ELEM_COUNT   64u
#define XOR_MASK     0x5A5A0000u

/*
 * Task 4 Compute Shader (gfx1031, LLVM 23.1.3 llvm-mc -triple=amdgcn-- -mcpu=gfx1031):
 *   Input: s[0:1] = vram_gpu_va, s[2:3] = dst_gpu_va, v0 = workitem_id_x (0..63)
 *   00: v_lshlrev_b32_e32 v1, 2, v0          ; 0x34020082
 *   04: global_load_dword v2, v1, s[0:1]     ; 0xdc308000, 0x02000001
 *   0c: s_waitcnt vmcnt(0)                   ; 0xbf8c3f70
 *   10: v_xor_b32_e32 v2, 0x5a5a0000, v2     ; 0x3a0404ff, 0x5a5a0000
 *   18: global_store_dword v1, v2, s[2:3]    ; 0xdc708000, 0x00020201
 *   20: s_waitcnt_vscnt null, 0x0            ; 0xbbfd0000
 *   24: s_endpgm                             ; 0xbf810000
 */
static const uint32_t k_shader_vram_xor[] = {
    0x34020082u,
    0xdc308000u, 0x02000001u,
    0xbf8c3f70u,
    0x3a0404ffu, 0x5a5a0000u,
    0xdc708000u, 0x00020201u,
    0xbbfd0000u,
    0xbf810000u,
};

static inline void emit_sdma5_copy(uint32_t *ib, uint32_t *n, uint64_t src_va, uint64_t dst_va, uint32_t bytes) {
    ib[(*n)++] = 0x00000001u; /* SDMA_OPCODE_COPY, linear sub-op 0, forward */
    ib[(*n)++] = bytes - 1u;  /* GFX10 SDMA5 count-minus-1 */
    ib[(*n)++] = 0x00000000u;
    ib[(*n)++] = (uint32_t)(src_va & 0xFFFFFFFFu);
    ib[(*n)++] = (uint32_t)(src_va >> 32);
    ib[(*n)++] = (uint32_t)(dst_va & 0xFFFFFFFFu);
    ib[(*n)++] = (uint32_t)(dst_va >> 32);
}

static inline void emit_acquire_mem_full(uint32_t *ib, uint32_t *n) {
    ib[(*n)++] = 0xC0065800u;
    ib[(*n)++] = 0x00000000u;
    ib[(*n)++] = 0xFFFFFF00u;
    ib[(*n)++] = 0x000000FFu;
    ib[(*n)++] = 0x00000000u;
    ib[(*n)++] = 0x00000000u;
    ib[(*n)++] = 0x0000000Au;
    ib[(*n)++] = 0x0001C381u;
}

static int test_hwinfo(ioaccel_ctx_t *ctx) {
    uint8_t raw[AMD_HW_INFO_SIZE];
    memset(raw, 0, sizeof(raw));
    size_t out_sz = sizeof(raw);
    IOReturn kr = ioaccel_get_hw_info(ctx, raw, &out_sz);
    printf("[gate3a:hwinfo] sel=0x100 kr=0x%08x out_size=%zu\n", kr, out_sz);
    if (kr != kIOReturnSuccess || out_sz != AMD_HW_INFO_SIZE) return 1;

    uint32_t cfg0 = 0, cfg1 = 0, cfg4 = 0;
    uint64_t cfg2 = 0, cfg3 = 0;
    IOReturn ckr = ctx->dev_get_config64(ctx->dev, &cfg0, &cfg1, &cfg2, &cfg3, &cfg4);
    printf("[gate3a:hwinfo] GetConfig64 kr=0x%08x: u32[0]=0x%x u32[1]=0x%x vram_u64=%" PRIu64 " (%.1f MiB) u64[3]=%" PRIu64 " (%.1f MiB) u32[4]=0x%x\n",
           ckr, cfg0, cfg1, cfg2, (double)cfg2 / (1024.0 * 1024.0),
           cfg3, (double)cfg3 / (1024.0 * 1024.0), cfg4);

    uint16_t dev_id   = *(const uint16_t *)(raw + 0x00);
    uint16_t rev_id   = *(const uint16_t *)(raw + 0x02);
    uint32_t family   = *(const uint32_t *)(raw + 0x08);
    uint64_t field10  = *(const uint64_t *)(raw + 0x10);
    uint64_t num_rb   = *(const uint64_t *)(raw + 0x18);
    uint64_t num_sp   = *(const uint64_t *)(raw + 0x20);
    uint64_t ref_clk  = *(const uint64_t *)(raw + 0xc0);
    uint64_t sys_clk  = *(const uint64_t *)(raw + 0xc8);
    uint64_t mem_clk  = *(const uint64_t *)(raw + 0xd0);
    uint64_t cg_clk   = *(const uint64_t *)(raw + 0xd8);
    printf("[gate3a:hwinfo] deviceID=0x%04x rev_field=0x%04x +0x08=0x%08x +0x10=0x%" PRIx64 "\n",
           dev_id, rev_id, family, field10);
    printf("[gate3a:hwinfo] numRasterPipe=%" PRIu64 " numShaderPipes=%" PRIu64 "\n", num_rb, num_sp);
    printf("[gate3a:hwinfo] clocks: refClk=%" PRIu64 " sysClk=%" PRIu64 " memClk=%" PRIu64 " cgRefClk=%" PRIu64 "\n",
           ref_clk, sys_clk, mem_clk, cg_clk);

    printf("[gate3a:hwinfo] non-zero 32-bit words in 516B struct:\n");
    const uint32_t *w = (const uint32_t *)raw;
    for (uint32_t off = 0; off < AMD_HW_INFO_SIZE; off += 4) {
        if (w[off / 4] != 0) {
            printf("  +0x%03x: 0x%08x (%u)\n", off, w[off / 4], w[off / 4]);
        }
    }

    /* Probe optional gpu_va_hint (+0x30/+0x38) */
    uint64_t hint = 0x0000000800000000ULL;
    ioaccel_buf_t hint_buf;
    bool hint_ok = ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, hint, &hint_buf);
    if (hint_ok) {
        printf("[gate3a:hwinfo] gpu_va_hint probe: requested=0x%016" PRIx64 " got=0x%016" PRIx64 " (%s)\n",
               hint, hint_buf.gpu_va, hint_buf.gpu_va == hint ? "HONORED" : "IGNORED_OR_REMAPPED");
        ioaccel_buf_free(&hint_buf);
    } else {
        printf("[gate3a:hwinfo] gpu_va_hint probe: requested=0x%016" PRIx64 " -> ALLOC_REJECTED\n", hint);
    }
    return 0;
}

static int test_vram_sdma(ioaccel_ctx_t *ctx) {
    ioaccel_buf_t ib_buf, src_sys, vram_buf, dst_sys;
    if (!ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &ib_buf) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &src_sys) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, true,  0, &vram_buf) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &dst_sys)) {
        fprintf(stderr, "[gate3a:vram_sdma] FAIL: buffer alloc failed\n");
        return 1;
    }

    printf("[gate3a:vram_sdma] ib      : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", ib_buf.rsrc_id, ib_buf.gpu_va, ib_buf.cpu);
    printf("[gate3a:vram_sdma] src_sys : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", src_sys.rsrc_id, src_sys.gpu_va, src_sys.cpu);
    printf("[gate3a:vram_sdma] vram_buf: rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p (device-local)\n", vram_buf.rsrc_id, vram_buf.gpu_va, vram_buf.cpu);
    printf("[gate3a:vram_sdma] dst_sys : rsrc_id=%u gpu_va=0x%016" PRIx64 " cpu=%p\n", dst_sys.rsrc_id, dst_sys.gpu_va, dst_sys.cpu);

    if (vram_buf.gpu_va == 0 || vram_buf.cpu != NULL) {
        fprintf(stderr, "[gate3a:vram_sdma] WARN: unexpected vram_buf mapping (gpu_va=0x%" PRIx64 " cpu=%p)\n",
                vram_buf.gpu_va, vram_buf.cpu);
    }

    uint32_t *src32 = (uint32_t *)src_sys.cpu;
    uint32_t *dst32 = (uint32_t *)dst_sys.cpu;
    memset(src_sys.cpu, 0, BUF_SIZE);
    memset(dst_sys.cpu, 0, BUF_SIZE);
    for (uint32_t i = 0; i < ELEM_COUNT; i++) src32[i] = 0xA5000000u + i;

    /* Encode 2 back-to-back GFX10 SDMA5 linear copies (src_sys -> vram_buf -> dst_sys) */
    uint32_t *ib = (uint32_t *)ib_buf.cpu;
    memset(ib, 0, BUF_SIZE);
    uint32_t n = 0;
    uint32_t copy_bytes = ELEM_COUNT * sizeof(uint32_t);
    emit_sdma5_copy(ib, &n, src_sys.gpu_va, vram_buf.gpu_va, copy_bytes);
    ib[n++] = 0x00000000u; /* SDMA_OPCODE_NOP */
    emit_sdma5_copy(ib, &n, vram_buf.gpu_va, dst_sys.gpu_va, copy_bytes);
    ib[n++] = 0x00000000u; /* SDMA_OPCODE_NOP -> 16 DW total */

    const ioaccel_buf_t *rsrcs[4] = { &ib_buf, &src_sys, &vram_buf, &dst_sys };
    const uint16_t rflags[4] = { 0x00u, 0x00u, 0x09u, 0x09u };
    ioaccel_submit_result_t sres;
    bool ok_sub = ioaccel_submit_ib(ctx, IOACCEL_CHANNEL_SDMA0, &ib_buf, n, rsrcs, rflags, 4, &sres);

    uint32_t match = 0;
    for (uint32_t i = 0; i < ELEM_COUNT; i++) {
        uint32_t got = ((volatile uint32_t *)dst32)[i];
        if (got == src32[i]) match++;
    }
    printf("[gate3a:vram_sdma] ib_dwords=%u submit=0x%08x wait_sched=%ld(st=0x%x) wait_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us\n",
           n, sres.submit_kr, sres.wait_sched, sres.sched_status, sres.wait_comp, sres.comp_status, sres.elapsed_us);
    printf("[gate3a:vram_sdma] gpu_ts=(%" PRIu64 ", %" PRIu64 ") verify=%u/%u (dst[0]=0x%08x dst[63]=0x%08x)\n",
           sres.comp_ts1, sres.comp_ts2, match, ELEM_COUNT, dst32[0], dst32[63]);

    ioaccel_buf_free(&dst_sys);
    ioaccel_buf_free(&vram_buf);
    ioaccel_buf_free(&src_sys);
    ioaccel_buf_free(&ib_buf);

    return (ok_sub && sres.wait_sched == 0 && sres.wait_comp == 0 &&
            sres.sched_status == 0 && sres.comp_status == 0 && match == ELEM_COUNT) ? 0 : 1;
}

static int test_multi_rsrc(ioaccel_ctx_t *ctx) {
    /* 10 total resources: 1 IB + 1 dummy shader + 8 target buffers -> 2 IOAccelResourceGroups (6 + 4) */
    ioaccel_buf_t ib_buf, dummy_sh, dsts[8];
    if (!ioaccel_buf_alloc(ctx, BUF_SIZE, &ib_buf) ||
        !ioaccel_buf_alloc(ctx, BUF_SIZE, &dummy_sh)) return 1;
    for (uint32_t i = 0; i < 8; i++) {
        if (!ioaccel_buf_alloc(ctx, BUF_SIZE, &dsts[i])) return 1;
        memset(dsts[i].cpu, 0, 64);
    }

    uint32_t *ib = (uint32_t *)ib_buf.cpu;
    memset(ib, 0, BUF_SIZE);
    uint32_t n = 0;
    for (uint32_t i = 0; i < 8; i++) {
        ib[n++] = 0xC0033700u; /* PKT3_WRITE_DATA (5 DW) */
        ib[n++] = 0x00100500u; /* engine_sel=0, dst_sel=5(MEM), wr_confirm=1 */
        ib[n++] = (uint32_t)(dsts[i].gpu_va & 0xFFFFFFFFu);
        ib[n++] = (uint32_t)(dsts[i].gpu_va >> 32);
        ib[n++] = 0xD0000001u + i;
    }
    pm4_pad64(ib, &n);

    const ioaccel_buf_t *rsrcs[10];
    uint16_t rflags[10];
    rsrcs[0] = &ib_buf;   rflags[0] = 0x00u;
    rsrcs[1] = &dummy_sh; rflags[1] = 0x00u;
    for (uint32_t i = 0; i < 8; i++) {
        rsrcs[2 + i]  = &dsts[i];
        rflags[2 + i] = 0x09u;
    }

    printf("[gate3a:multi_rsrc] total_resources=10 groups=2 (6+4) ib_dwords=%u\n", n);
    ioaccel_submit_result_t sres;
    bool ok_sub = ioaccel_submit_ib(ctx, IOACCEL_CHANNEL_GFX, &ib_buf, n, rsrcs, rflags, 10, &sres);

    uint32_t match = 0;
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t got = *(volatile uint32_t *)dsts[i].cpu;
        uint32_t exp = 0xD0000001u + i;
        if (got == exp) match++;
        printf("  dst[%u] rsrc_id=%u gpu_va=0x%016" PRIx64 " val=0x%08x (exp=0x%08x)\n",
               i, dsts[i].rsrc_id, dsts[i].gpu_va, got, exp);
    }
    printf("[gate3a:multi_rsrc] submit=0x%08x wait_sched=%ld(st=0x%x) wait_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us verify=%u/8\n",
           sres.submit_kr, sres.wait_sched, sres.sched_status, sres.wait_comp, sres.comp_status, sres.elapsed_us, match);

    for (uint32_t i = 0; i < 8; i++) ioaccel_buf_free(&dsts[i]);
    ioaccel_buf_free(&dummy_sh);
    ioaccel_buf_free(&ib_buf);

    return (ok_sub && sres.wait_sched == 0 && sres.wait_comp == 0 &&
            sres.sched_status == 0 && sres.comp_status == 0 && match == 8) ? 0 : 1;
}

static int test_cross_queue_event(ioaccel_ctx_t *ctx) {
    ioaccel_queue_t q_sdma, q_comp;
    if (!ioaccel_queue_create(ctx, "com.accelvk.gate3a.q_sdma", &q_sdma) ||
        !ioaccel_queue_create(ctx, "com.accelvk.gate3a.q_comp", &q_comp)) {
        fprintf(stderr, "[gate3a:event] FAIL: queue creation failed\n");
        return 1;
    }

    ioaccel_mtlevent_t ev;
    IOReturn ekr = ioaccel_mtlevent_create(ctx, 0, &ev);
    if (ekr != kIOReturnSuccess) {
        fprintf(stderr, "[gate3a:event] FAIL: create_mtlevent kr=0x%08x\n", ekr);
        return 1;
    }
    printf("[gate3a:event] created IOAccelMTLEvent name=%u gid=0x%" PRIx64 "\n", ev.event_name, ev.global_trace_id);

    ioaccel_buf_t ib_sdma, ib_comp, sh_buf, src_sys, vram_buf, dst_sys;
    if (!ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &ib_sdma) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &ib_comp) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &sh_buf)  ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &src_sys) ||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, true,  0, &vram_buf)||
        !ioaccel_buf_alloc_ex(ctx, BUF_SIZE, false, 0, &dst_sys)) {
        fprintf(stderr, "[gate3a:event] FAIL: buffer alloc failed\n");
        return 1;
    }

    /* Init data & shader */
    uint32_t *src32 = (uint32_t *)src_sys.cpu;
    uint32_t *dst32 = (uint32_t *)dst_sys.cpu;
    memset(src_sys.cpu, 0, BUF_SIZE);
    memset(dst_sys.cpu, 0, BUF_SIZE);
    for (uint32_t i = 0; i < ELEM_COUNT; i++) src32[i] = 0x24680000u + i;

    memset(sh_buf.cpu, 0, BUF_SIZE);
    memcpy(sh_buf.cpu, k_shader_vram_xor, sizeof(k_shader_vram_xor));

    /* Queue A IB: SDMA5 copy src_sys -> vram_buf */
    uint32_t *iba = (uint32_t *)ib_sdma.cpu;
    memset(iba, 0, BUF_SIZE);
    uint32_t na = 0;
    emit_sdma5_copy(iba, &na, src_sys.gpu_va, vram_buf.gpu_va, ELEM_COUNT * sizeof(uint32_t));
    iba[na++] = 0x00000000u;

    /* Queue B IB: Compute shader reads vram_buf (s[0:1]), XORs 0x5A5A0000, writes dst_sys (s[2:3]) */
    uint32_t *ibb = (uint32_t *)ib_comp.cpu;
    memset(ibb, 0, BUF_SIZE);
    uint32_t nb = 0;
    emit_acquire_mem_full(ibb, &nb);
    ibb[nb++] = 0xC0027602u; ibb[nb++] = 0x0000020Cu;
    ibb[nb++] = (uint32_t)(sh_buf.gpu_va >> 8);
    ibb[nb++] = (uint32_t)(sh_buf.gpu_va >> 40);
    ibb[nb++] = 0xC0027602u; ibb[nb++] = 0x00000212u;
    ibb[nb++] = 0x002C0003u; /* RSRC1: VGPRS=3, FLOAT_MODE=0xC0, DX10_CLAMP=1 */
    ibb[nb++] = 0x00000008u; /* RSRC2: USER_SGPR=4 (s0:s1=vram, s2:s3=dst) */
    ibb[nb++] = 0xC0017602u; ibb[nb++] = 0x00000228u; ibb[nb++] = 0x00000000u;
    ibb[nb++] = 0xC0067602u; ibb[nb++] = 0x00000215u;
    ibb[nb++] = 0x00000000u; ibb[nb++] = 0xFFFFFFFFu; ibb[nb++] = 0xFFFFFFFFu;
    ibb[nb++] = 0x00000000u; ibb[nb++] = 0xFFFFFFFFu; ibb[nb++] = 0xFFFFFFFFu;
    ibb[nb++] = 0xC0067602u; ibb[nb++] = 0x00000204u;
    ibb[nb++] = 0u; ibb[nb++] = 0u; ibb[nb++] = 0u;
    ibb[nb++] = ELEM_COUNT; ibb[nb++] = 1u; ibb[nb++] = 1u;
    ibb[nb++] = 0xC0047602u; ibb[nb++] = 0x00000240u; /* USER_DATA_0..3 */
    ibb[nb++] = (uint32_t)(vram_buf.gpu_va & 0xFFFFFFFFu);
    ibb[nb++] = (uint32_t)(vram_buf.gpu_va >> 32);
    ibb[nb++] = (uint32_t)(dst_sys.gpu_va & 0xFFFFFFFFu);
    ibb[nb++] = (uint32_t)(dst_sys.gpu_va >> 32);
    ibb[nb++] = 0xC0031500u; ibb[nb++] = 1u; ibb[nb++] = 1u; ibb[nb++] = 1u; ibb[nb++] = 0x00008045u;
    ibb[nb++] = 0xC0004600u; ibb[nb++] = 0x00000407u; /* CS_PARTIAL_FLUSH */
    emit_acquire_mem_full(ibb, &nb);
    pm4_pad64(ibb, &nb);

    const ioaccel_buf_t *rsrcs_a[3] = { &ib_sdma, &src_sys, &vram_buf };
    const uint16_t rflags_a[3] = { 0x00u, 0x00u, 0x09u };
    const ioaccel_buf_t *rsrcs_b[4] = { &ib_comp, &sh_buf, &vram_buf, &dst_sys };
    const uint16_t rflags_b[4] = { 0x00u, 0x00u, 0x00u, 0x09u };

    /* Submit Queue A (SDMA + Signal(1)) then IMMEDIATELY Queue B (Wait(1) + Compute) with ZERO CPU wait in between */
    ioaccel_inflight_t inf_a, inf_b;
    bool sub_a = ioaccel_submit_ib_async(ctx, q_sdma.cq, IOACCEL_CHANNEL_SDMA0,
                                         &ib_sdma, na, rsrcs_a, rflags_a, 3,
                                         NULL, 0, &ev, 1ULL, &inf_a);
    bool sub_b = false;
    if (sub_a) {
        sub_b = ioaccel_submit_ib_async(ctx, q_comp.cq, IOACCEL_CHANNEL_COMPUTE,
                                        &ib_comp, nb, rsrcs_b, rflags_b, 4,
                                        &ev, 1ULL, NULL, 0, &inf_b);
    }

    ioaccel_submit_result_t res_a = {0}, res_b = {0};
    if (sub_a) ioaccel_wait_inflight(ctx, &inf_a, &res_a);
    if (sub_b) ioaccel_wait_inflight(ctx, &inf_b, &res_b);

    uint32_t match = 0;
    for (uint32_t i = 0; i < ELEM_COUNT; i++) {
        uint32_t got = ((volatile uint32_t *)dst32)[i];
        uint32_t exp = (0x24680000u + i) ^ XOR_MASK;
        if (got == exp) match++;
    }

    printf("[gate3a:event] QueueA(SDMA0+Sig1): sub=0x%08x w_sched=%ld(st=0x%x) w_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us gpu_ts=(%" PRIu64 ", %" PRIu64 ")\n",
           res_a.submit_kr, res_a.wait_sched, res_a.sched_status, res_a.wait_comp, res_a.comp_status,
           res_a.elapsed_us, res_a.comp_ts1, res_a.comp_ts2);
    printf("[gate3a:event] QueueB(Wait1+Comp): sub=0x%08x w_sched=%ld(st=0x%x) w_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us gpu_ts=(%" PRIu64 ", %" PRIu64 ")\n",
           res_b.submit_kr, res_b.wait_sched, res_b.sched_status, res_b.wait_comp, res_b.comp_status,
           res_b.elapsed_us, res_b.comp_ts1, res_b.comp_ts2);
    printf("[gate3a:event] verify=%u/%u (dst[0]=0x%08x exp=0x%08x, dst[63]=0x%08x exp=0x%08x)\n",
           match, ELEM_COUNT, dst32[0], 0x24680000u ^ XOR_MASK, dst32[63], (0x24680000u + 63u) ^ XOR_MASK);

    ioaccel_mtlevent_destroy(ctx, &ev);
    ioaccel_buf_free(&dst_sys);
    ioaccel_buf_free(&vram_buf);
    ioaccel_buf_free(&src_sys);
    ioaccel_buf_free(&sh_buf);
    ioaccel_buf_free(&ib_comp);
    ioaccel_buf_free(&ib_sdma);
    ioaccel_queue_destroy(&q_comp);
    ioaccel_queue_destroy(&q_sdma);

    return (sub_a && sub_b &&
            res_a.wait_sched == 0 && res_a.wait_comp == 0 && res_a.sched_status == 0 && res_a.comp_status == 0 &&
            res_b.wait_sched == 0 && res_b.wait_comp == 0 && res_b.sched_status == 0 && res_b.comp_status == 0 &&
            match == ELEM_COUNT) ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *test_name = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
            test_name = argv[++i];
        } else {
            fprintf(stderr, "Usage: %s --test hwinfo|vram_sdma|multi_rsrc|cross_queue_event\n", argv[0]);
            return 2;
        }
    }
    if (!test_name) {
        fprintf(stderr, "Usage: %s --test hwinfo|vram_sdma|multi_rsrc|cross_queue_event\n", argv[0]);
        return 2;
    }

    ioaccel_ctx_t ctx;
    if (!ioaccel_ctx_init(&ctx, "com.accelvk.gate3a.cq")) return 1;

    int64_t rec_before = -1, orphan_before = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_before);
    ioaccel_read_perf_stat(ctx.svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_before);
    printf("[gate3a] accelerator=%s test=%s\n", ctx.cls_name, test_name);
    printf("[gate3a] pre  recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_before, orphan_before);

    int rc = 1;
    if (strcmp(test_name, "hwinfo") == 0) rc = test_hwinfo(&ctx);
    else if (strcmp(test_name, "vram_sdma") == 0) rc = test_vram_sdma(&ctx);
    else if (strcmp(test_name, "multi_rsrc") == 0) rc = test_multi_rsrc(&ctx);
    else if (strcmp(test_name, "cross_queue_event") == 0) rc = test_cross_queue_event(&ctx);
    else { fprintf(stderr, "Unknown --test: %s\n", test_name); rc = 2; }

    int64_t rec_after = -1, orphan_after = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_after);
    ioaccel_read_perf_stat(ctx.svc, CFSTR("orphanedReusableVidMemoryBytes"), &orphan_after);
    printf("[gate3a] post recoveryCount=%" PRId64 " orphanedReusableVidMemoryBytes=%" PRId64 "\n",
           rec_after, orphan_after);

    bool ok = (rc == 0 && rec_before >= 0 && rec_after == rec_before);
    printf("[gate3a] RESULT=%s\n", ok ? "PASS" : "FAIL");
    ioaccel_ctx_destroy(&ctx);
    return ok ? 0 : 1;
}

/*
 * AccelVK Gate 5C-1: 1-Shot Hardware GB_ADDR_CONFIG & PA_SC_TILE_STEERING_OVERRIDE Probe
 *
 * Clean-room user-space IOAccelerator GFX probe (zero Metal.framework linkage).
 * Submits a single GFX IB with PKT3_COPY_DATA (src_sel=0 REG -> dst_sel=5 MEM)
 * followed by PKT3_RELEASE_MEM to read the live RDNA2 register values on RX 6750 GRE.
 *
 * Register DWORD offsets from Mesa src/amd/registers/gfx103.json:
 *   R_0098F8_GB_ADDR_CONFIG               = 0x0098F8 -> DW 0x263E
 *   R_02835C_PA_SC_TILE_STEERING_OVERRIDE = 0x02835C -> DW 0xA0D7
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include "ioaccel_common.h"

#define REG_GB_ADDR_CONFIG_DW               (0x0098F8u >> 2) /* 0x263E */
#define REG_PA_SC_TILE_STEERING_OVERRIDE_DW (0x02835Cu >> 2) /* 0xA0D7 */
#define CANARY_INIT                         0xDEADBEEFu
#define CANARY_DONE                         0xCAFE5C01u

static void decode_gb_addr_config_gfx10(uint32_t val) {
    uint32_t num_pipes_log2 = val & 0x7u;
    uint32_t pipe_interleave = (val >> 3) & 0x7u;
    uint32_t max_comp_frags = (val >> 6) & 0x3u;
    uint32_t num_pkrs_log2 = (val >> 8) & 0x7u;
    printf("[gate5c-1]   decoded GFX10 GB_ADDR_CONFIG = 0x%08x:\n", val);
    printf("[gate5c-1]     NUM_PIPES            = %u (log2=%u)\n", 1u << num_pipes_log2, num_pipes_log2);
    printf("[gate5c-1]     PIPE_INTERLEAVE_SIZE = %u B (raw=%u)\n", 256u << pipe_interleave, pipe_interleave);
    printf("[gate5c-1]     MAX_COMPRESSED_FRAGS = %u (log2=%u)\n", 1u << max_comp_frags, max_comp_frags);
    printf("[gate5c-1]     NUM_PKRS             = %u (log2=%u)\n", 1u << num_pkrs_log2, num_pkrs_log2);
    printf("[gate5c-1]     upper_bits[31:11]    = 0x%x\n", val >> 11);
}

int main(void) {
    ioaccel_ctx_t ctx;
    if (!ioaccel_ctx_init(&ctx, "com.accelvk.gate5c1")) {
        return 1;
    }

    int64_t rec_before = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_before);
    printf("[gate5c-1] accelerator=%s pre_recoveryCount=%" PRId64 "\n", ctx.cls_name, rec_before);

    ioaccel_buf_t ib_buf, dst_buf;
    if (!ioaccel_buf_alloc(&ctx, 4096u, &ib_buf) || !ioaccel_buf_alloc(&ctx, 4096u, &dst_buf)) {
        fprintf(stderr, "[gate5c-1] buffer allocation failed\n");
        ioaccel_ctx_destroy(&ctx);
        return 1;
    }

    uint32_t *dst = (uint32_t *)dst_buf.cpu;
    dst[0] = CANARY_INIT;
    dst[1] = CANARY_INIT;
    dst[2] = CANARY_INIT;

    uint32_t *ib = (uint32_t *)ib_buf.cpu;
    uint32_t dw = 0;

    /* 1. PKT3_COPY_DATA: mmGB_ADDR_CONFIG (DW 0x263E) -> dst[0] */
    ib[dw++] = 0xC0044000u; /* PKT3_COPY_DATA, count=4 (5 payload DWs) */
    ib[dw++] = 0x00100500u; /* src_sel=0 (REG), dst_sel=5 (MEM), wr_confirm=1, engine=ME(0) */
    ib[dw++] = REG_GB_ADDR_CONFIG_DW;
    ib[dw++] = 0u;
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 0u) & 0xFFFFFFFFu);
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 0u) >> 32);

    /* 2. PKT3_COPY_DATA: mmPA_SC_TILE_STEERING_OVERRIDE (DW 0xA0D7) -> dst[1] */
    ib[dw++] = 0xC0044000u;
    ib[dw++] = 0x00100500u;
    ib[dw++] = REG_PA_SC_TILE_STEERING_OVERRIDE_DW;
    ib[dw++] = 0u;
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 4u) & 0xFFFFFFFFu);
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 4u) >> 32);

    /* 3. PKT3_RELEASE_MEM: BOTTOM_OF_PIPE_TS (0x28) + GL2 WB/INV -> dst[2] = CANARY_DONE */
    ib[dw++] = 0xC0064900u; /* PKT3_RELEASE_MEM, count=6 (7 payload DWs) */
    ib[dw++] = 0x0000C528u; /* EVENT_TYPE=0x28(BOTTOM_OF_PIPE_TS), EVENT_INDEX=5, GL2_WB|GL2_INV */
    ib[dw++] = 0x20000000u; /* DATA_SEL=1 (32-bit imm), INT_SEL=0, DST_SEL=0 (MEM) */
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 8u) & 0xFFFFFFFFu);
    ib[dw++] = (uint32_t)((dst_buf.gpu_va + 8u) >> 32);
    ib[dw++] = CANARY_DONE;
    ib[dw++] = 0u;
    ib[dw++] = 0u;

    pm4_pad64(ib, &dw);

    const ioaccel_buf_t *rsrcs[2] = { &ib_buf, &dst_buf };
    const uint16_t flags[2] = { 0x00u, 0x09u };
    ioaccel_submit_result_t res;
    bool sub_ok = ioaccel_submit_ib(&ctx, IOACCEL_CHANNEL_GFX, &ib_buf, dw, rsrcs, flags, 2u, &res);

    int64_t rec_after = -1;
    ioaccel_read_perf_stat(ctx.svc, CFSTR("recoveryCount"), &rec_after);

    uint32_t gb_addr_cfg = ((volatile uint32_t *)dst)[0];
    uint32_t tile_steer  = ((volatile uint32_t *)dst)[1];
    uint32_t done_canary = ((volatile uint32_t *)dst)[2];

    printf("[gate5c-1] submit_ok=%d kr=0x%08x wait_sched=%ld(st=0x%x) wait_comp=%ld(st=0x%x) elapsed=%" PRIu64 "us\n",
           sub_ok, res.submit_kr, res.wait_sched, res.sched_status, res.wait_comp, res.comp_status, res.elapsed_us);
    printf("[gate5c-1] post_recoveryCount=%" PRId64 " (delta=%" PRId64 ")\n",
           rec_after, (rec_before >= 0 && rec_after >= 0) ? (rec_after - rec_before) : -1);
    printf("[gate5c-1] mmGB_ADDR_CONFIG (DW 0x%04x)               = 0x%08x\n",
           REG_GB_ADDR_CONFIG_DW, gb_addr_cfg);
    printf("[gate5c-1] mmPA_SC_TILE_STEERING_OVERRIDE (DW 0x%04x) = 0x%08x\n",
           REG_PA_SC_TILE_STEERING_OVERRIDE_DW, tile_steer);
    printf("[gate5c-1] RELEASE_MEM canary                         = 0x%08x (expect 0x%08x)\n",
           done_canary, CANARY_DONE);

    if (done_canary == CANARY_DONE && gb_addr_cfg != 0 && gb_addr_cfg != CANARY_INIT) {
        decode_gb_addr_config_gfx10(gb_addr_cfg);
        printf("[gate5c-1] comparison vs current synthesized 0x000003c3: %s\n",
               gb_addr_cfg == 0x000003c3u ? "EXACT MATCH" : "MISMATCH!");
    } else {
        printf("[gate5c-1] NOTE: MMIO register read returned 0x%08x (masked/zeroed or blocked)\n", gb_addr_cfg);
    }

    ioaccel_buf_free(&dst_buf);
    ioaccel_buf_free(&ib_buf);
    ioaccel_ctx_destroy(&ctx);

    if (rec_before < 0 || rec_after != rec_before) {
        fprintf(stderr, "[gate5c-1] CIRCUIT BREAKER: recoveryCount changed %" PRId64 " -> %" PRId64 "\n",
                rec_before, rec_after);
        return 99;
    }
    return (sub_ok && res.wait_comp == 0 && res.comp_status == 0 && done_canary == CANARY_DONE) ? 0 : 1;
}

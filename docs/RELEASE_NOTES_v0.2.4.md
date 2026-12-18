# AccelVK v0.2.4

[English](#english) | [简体中文](#简体中文)

---

## English

### Highlights (Round 4 Optimization & Hardening)

#### 1. CPU-Only `VkFence`, Command Recording/Reset Fast Paths & WSI Barrier Tightening (`df55609`)
- **CPU-Only `VkFence` (`radv_ioaccel_fence_sync_type`)**: Exposed a dedicated `vk_sync_type` omitting `VK_SYNC_FEATURE_GPU_WAIT` ahead of `syncobj_sync_type` in `pdev->sync_types` so `VkFence` and `vkQueueWaitIdle` skip `IOAccelMTLEvent` allocation and `KCMD_SIGNAL_EVENT` emission, completing directly via `IOAccelCommandQueue` `notify_2` (`blk_comp`) while preserving atomic `device_lost` wakeups. `VkSemaphore` (binary/timeline) continues to use `radv_ioaccel_sync_type`.
- **Mesa Patch `0007` (Command Recording & Reset Fast Paths)**:
  - Precomputed `radv_image.l2_incoherent_first_mip` in `radv_image_create_layout()` across all GFX generations and inlined `radv_image_is_l2_coherent()` in `radv_image.h`, eliminating cross-TU calls and cold `planes[]` cache misses in `radv_barrier()` (`-15.7%` to `-25.4%`) and `radv_mark_noncoherent_rb()`.
  - Added `radeon_winsys.all_bos_resident` short-circuit in `radv_cs_add_buffer()` (enabled by `ioaccel`) to avoid cold BO cache-line touches during recording and reset.
  - Reordered `struct radv_cmd_state` to skip redundant zeroing of `meta` scratch storage, inactive `render` state, and `dynamic.vk` in `radv_reset_cmd_buffer()`, paired with 64-byte aligned `submit_seq`/`completed_seq_ip`, inline `inline_ibs[2]`, and an O(1) single-IB reuse fast path in `radv_ioaccel_cs_reset()` (`-52.4%` to `-85.7%`).
- **WSI Present Blit Barrier Tightening (`src/wsi_macos/radv_wsi_macos.m`)**: Narrowed `pre_bars` from `ALL_COMMANDS_BIT`/`MEMORY_WRITE_BIT` to color/fragment/compute/transfer write stages and accesses, and restricted `HOST_READ_BIT`/`HOST_BIT` on `post_bars` to `ACCELVK_WSI_DUMP_DIR` captures only while preserving `TRANSFER_BIT`/`TRANSFER_WRITE_BIT` destination `IOSurface` flushes.

#### 2. EOP-Guaranteed Wait Preamble & Gate 3A `multi_submit` Probe (`46ffdf4`)
- **Mesa Patch `0008` (`wait_sync_guarantees_eop`)**: Read-only disassembly of `AMDRadeonX6000.kext` confirmed `AMDSWScheduler::advance` enforces every `KCMD_WAIT_EVENT` against the producer's post-IB `RELEASE_MEM` (`CACHE_FLUSH_AND_INV_TS_EVENT` + GLV/GL1/GL2 WB+INV). Added `radeon_winsys.wait_sync_guarantees_eop` (enabled for `AMDRadeonX6000`) so `radv_queue_submit_normal()` selects `initial_preamble_cs` instead of `initial_full_flush_preamble_cs` on waited GFX submissions, retaining full ICACHE/SMEM/VMEM/GL1/GL2/GLM invalidation while removing redundant `VS/PS/CS_PARTIAL_FLUSH` shader drains across ~89% of GFX submits.
- **Gate 3A `multi_submit` ABI Probe (`probes/gate3a_winsys_primitives.c`)**: Added `--test multi_submit` validating `IOAccelCommandQueueSubmitCommandBuffers` `sub.count > 1` FIFO ordering, chained `KCMD_SIGNAL_EVENT`/`KCMD_WAIT_EVENT` memory visibility, and per-entry error status propagation (`kr=0`, `st=[0x0, 0x9]`) without GPU reset.

#### 3. 15-Pool Per-Pool-Locked Layered BO Slab & Mixed-Channel Gang-Submit Guard (`c01ade1`)
- **15-Pool Layered BO Slab Suballocator (`src/winsys_ioaccel/radv_ioaccel_winsys.{h,c}`)**:
  - Replaced the single global `ws->slab_mtx` with per-pool locks (`slab_mtx[15]`) to remove cross-pool contention.
  - Added four zero-idle-cache (`max_cached=0`) pools (`GTT_32_WC_MED` 16 MiB, `VRAM_32_MED` 16 MiB, `VRAM_VIS_32` 8 MiB, `VRAM_64_LARGE` 64 MiB) and scaled `CS_IB` (32 MiB), `GTT_32` (16 MiB), and `GTT_WC_MED` (64 MiB), while keeping 100% of parent BOs resident in `ws->bo_list` / `IOAccelResourceGroup`.
  - **Multi-GPU Generic Dynamic Enablement**: Large 64 MiB pools enable dynamically from probed hardware capacity (`VRAM_64_LARGE` when `vram_size_kb >= 6 GiB`; `GTT_WC_MED` 64 MiB ceiling when `gart_size_kb >= 4 GiB`) so smaller 4 GiB GPUs remain unaffected.
  - **Measured Winsys Compression (Black Myth: Wukong)**: `avg_rsrc` `220.5 -> 100.2` (**-54.6%**, `37 -> 17` `IOAccelResourceGroup`s), `cq_submit_ms` `0.0747 -> 0.0490 ms` (**-34.4%**), clean `submit_ms` `1.389 -> 0.949 ms` (**-31.7%**, p99 `3.348 -> 1.786 ms` **-46.7%**), and kernel BO creations `> 4 MiB` **-77%**.
- **Mixed-Channel Gang-Submit Defensive Guard (`src/winsys_ioaccel/radv_ioaccel_cs.c`)**: Added an explicit guard in `radv_ioaccel_cs_submit()` returning `VK_ERROR_DEVICE_LOST` before `cq_submit` if a follower gang CS targets a different hardware IP, preventing serial `IOAccelCommandQueue` execution from ever deadlocking `WAIT_REG_MEM`.

### Measured Comparison: Black Myth: Wukong
Testbed: RX 6750 GRE 12 GB (Navi 22), `3360x1890` 2x HiDPI borderless, 1080p High / FSR 80 / FG OFF / RT OFF, clean A/B (`dump_dir==NULL`, `recoveryCount: 0 -> 0`):

| Stage / Build | Avg FPS (exact) | Steady Avg FPS | `frame_ms` p99 | GPU Load | Key Profiling Delta |
|---|---:|---:|---:|---:|---|
| `v0.2.3` (`1631a3b`) | `58.45` | `58.41` | `23.32 ms` | — | Baseline (1% Low `28.89` / 0.1% Low `9.85`, max spike `326.75 ms`) |
| Round 4 Stage 1 (`df55609`) | `58.63` (+0.30%) | `58.61` | `23.22 ms` | `77.2%` | 1% Low `33.67` (+16.5%), 0.1% Low `16.45` (+67.0%), max spike `-62.5%` |
| Round 4 Stage 2 (`46ffdf4`) | `58.78` (+0.56%) | `58.75` | `22.93 ms` | `78.2%` | 1% Low `35.42`, p99.9 `42.45 -> 34.56 ms` (`-7.89 ms`) |
| **`v0.2.4` / Stage 3 (`c01ade1`)** | **`59.39`** (+1.61%) | **`59.34`** | **`22.61 ms`** | **`81.2%`** | `avg_rsrc` `-54.6%`, `cq_submit_ms` `-34.4%`, `submit_ms` p99 `-46.7%` |

### Runtime Escape Hatches
- `ACCELVK_FULL_PREAMBLE_FLUSH=1`: Restores `initial_full_flush_preamble_cs` (`VS/PS/CS_PARTIAL_FLUSH`) on waited GFX submissions (disables patch `0008` optimization).
- `ACCELVK_NO_LARGE_SLAB=1`: Disables the 64 MiB large VRAM/GTT slab pools (`VRAM_64_LARGE` / `GTT_WC_MED`) and restores Stage 2 pool ceilings.

### CPU Requirements & Shader Cache Compatibility
- Prebuilt `v0.2.4` binaries target **Intel Haswell+ (`x86-64-v3`)** (all Intel Macs natively supported on macOS 13+). For pre-Haswell OCLP Macs, build from source with `ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader`.
- Deterministic BLAKE3 disk shader cache compatibility (`AccelVK-RADV-ACO` + Mesa `237a6ae` + ABI v3) is preserved across `v0.2.2` / `v0.2.3` / `v0.2.4`.

### Release Artifacts & Verification
- Archive: `AccelVK-v0.2.4-macos-x86_64.tar.gz` and `AccelVK-v0.2.4-macos-x86_64.tar.gz.sha256`
- Mesa patches `0001`–`0008` on clean detached Mesa `237a6ae` worktree: forward/reverse apply clean, `PARITY=EXACT_MATCH`
- Hygiene checks: `ZERO_METAL_LINKAGE=PASS`, `RELEASE_HYGIENE=PASS`, strictly 3 exported `vk_icd*` symbols
- All 12 Gates (Gate 1, 2, 3A x5 incl. `multi_submit`, 3B, 4A, 4B, 5F, 5G): ALL PASS (`recoveryCount: 0 -> 0`, 0 new `.gpuRestart`, `RESIDUAL_PROCESSES=NONE`)

---

## 简体中文

### 核心更新（Round 4 性能优化与稳定性加固）

#### 1. CPU-only `VkFence`、录制/重置快路径与 WSI 屏障收紧（`df55609`）
- **CPU-only `VkFence` 剥离 `MTLEvent`**：在 `pdev->sync_types` 中优先注册不含 `VK_SYNC_FEATURE_GPU_WAIT` 的 `radv_ioaccel_fence_sync_type`，使 `VkFence` 与 `vkQueueWaitIdle` 跳过 `IOAccelMTLEvent` 分配及 `KCMD_SIGNAL_EVENT` 发射，直接通过 `IOAccelCommandQueue` `notify_2`（`blk_comp`）完成回调，同时保留原子 `device_lost` 唤醒；`VkSemaphore`（二值/时间轴）继续走 `radv_ioaccel_sync_type`。
- **Mesa 补丁 `0007`（命令录制与重置快路径）**：
  - 在 `radv_image_create_layout()` 中全代际预计算 `radv_image.l2_incoherent_first_mip` 并将 `radv_image_is_l2_coherent()` 内联至 `radv_image.h`，消除 `radv_barrier()`（`-15.7%` ~ `-25.4%`）与 `radv_mark_noncoherent_rb()` 的跨编译单元调用及冷 `planes[]` 缓存未命中。
  - 在 `radv_cs_add_buffer()` 新增 `radeon_winsys.all_bos_resident` 短路（`ioaccel` 默认开启），跳过录制与重置阶段的冷 BO 缓存行访问。
  - 重排 `struct radv_cmd_state` 避免 `radv_reset_cmd_buffer()` 重复清零 `meta`、非活跃 `render` 与 `dynamic.vk`；同步将 `submit_seq`/`completed_seq_ip` 按 64B 缓存行对齐，内嵌 `inline_ibs[2]` 并在 `radv_ioaccel_cs_reset()` 引入单 IB O(1) 复用快路径（`-52.4%` ~ `-85.7%`）。
- **WSI Present Blit 屏障收紧（`src/wsi_macos/radv_wsi_macos.m`）**：将 `pre_bars` 从 `ALL_COMMANDS_BIT`/`MEMORY_WRITE_BIT` 收紧至颜色/片元/计算/传输写阶段与访问掩码；仅在开启 `ACCELVK_WSI_DUMP_DIR` 抓帧时保留 `post_bars` 的 `HOST_READ_BIT`/`HOST_BIT`，常规 GPU 合成呈现仅保留目标 `IOSurface` 的 `TRANSFER_BIT`/`TRANSFER_WRITE_BIT` 刷新。

#### 2. EOP 保证等待前导精简与 Gate 3A `multi_submit` 探针（`46ffdf4`）
- **Mesa 补丁 `0008`（`wait_sync_guarantees_eop`）**：对 `AMDRadeonX6000.kext` 的只读反汇编证实 `AMDSWScheduler::advance` 在调度含 `KCMD_WAIT_EVENT` 的消费者 IB 前，严格等待生产者 IB 尾部 `RELEASE_MEM`（`CACHE_FLUSH_AND_INV_TS_EVENT` + GLV/GL1/GL2 WB+INV）完成。新增 `radeon_winsys.wait_sync_guarantees_eop`（`AMDRadeonX6000` 默认开启），使含等待的 GFX 提交在 `radv_queue_submit_normal()` 选择 `initial_preamble_cs` 而非 `initial_full_flush_preamble_cs`，完整保留 ICACHE/SMEM/VMEM/GL1/GL2/GLM 失效的同时，免除约 89% GFX 提交上冗余的 `VS/PS/CS_PARTIAL_FLUSH` 着色器排空。
- **Gate 3A `multi_submit` ABI 探针（`probes/gate3a_winsys_primitives.c`）**：新增 `--test multi_submit`，验证 `IOAccelCommandQueueSubmitCommandBuffers` `sub.count > 1` 的 FIFO 顺序、链式 `KCMD_SIGNAL_EVENT`/`KCMD_WAIT_EVENT` 内存可见性与逐项错误状态回报（`kr=0`，`st=[0x0, 0x9]`），全程零 GPU 复位。

#### 3. 15 池独立锁分层 BO Slab 与混合通道 Gang-Submit 防御护栏（`c01ade1`）
- **15 池独立锁分层 BO Slab 子分配器（`src/winsys_ioaccel/radv_ioaccel_winsys.{h,c}`）**：
  - 将全局单锁 `ws->slab_mtx` 拆分为 15 把独立池锁 `slab_mtx[15]`，消除跨池锁竞争。
  - 新增 4 个零空闲缓存（`max_cached=0`）池（`GTT_32_WC_MED` 16 MiB、`VRAM_32_MED` 16 MiB、`VRAM_VIS_32` 8 MiB、`VRAM_64_LARGE` 64 MiB），并将 `CS_IB`（32 MiB）、`GTT_32`（16 MiB）与 `GTT_WC_MED`（64 MiB）按需扩容；所有父级 Slab BO 维持 100% 驻留于 `ws->bo_list` / `IOAccelResourceGroup`。
  - **多 GPU 通用动态启用**：64 MiB 大池依据探测到的真实硬件容量动态开启（`vram_size_kb >= 6 GiB` 时启用 `VRAM_64_LARGE`；`gart_size_kb >= 4 GiB` 时启用 `GTT_WC_MED` 64 MiB 上限），确保 4 GiB 小显存显卡零额外显存压力。
  - **实测 Winsys 压缩收益（《黑神话：悟空》）**：`avg_rsrc` `220.5 -> 100.2`（**-54.6%**，`IOAccelResourceGroup` `37 -> 17`）、`cq_submit_ms` `0.0747 -> 0.0490 ms`（**-34.4%**）、纯净 `submit_ms` `1.389 -> 0.949 ms`（**-31.7%**，p99 `3.348 -> 1.786 ms` **-46.7%**），大于 4 MiB 的内核 BO 创建次数 **-77%**。
- **混合通道 Gang-Submit 防御护栏（`src/winsys_ioaccel/radv_ioaccel_cs.c`）**：在 `radv_ioaccel_cs_submit()` 中对跨硬件 IP 的 follower gang CS 在 `cq_submit` 前返回 `VK_ERROR_DEVICE_LOST`，确保串行 `IOAccelCommandQueue` 执行绝不会触发 `WAIT_REG_MEM` 死锁。

### 实测对比：《黑神话：悟空》
测试平台：RX 6750 GRE 12 GB（Navi 22），`3360x1890` 2x HiDPI 无边框，1080p 高画质 / FSR 80 / 帧生成关闭 / 光追关闭，纯净 A/B（`dump_dir==NULL`，`recoveryCount: 0 -> 0`）：

| 阶段 / 版本 | 平均帧率（精确） | 稳态平均帧率 | `frame_ms` p99 | GPU 占用 | 关键剖析变化 |
|---|---:|---:|---:|---:|---|
| `v0.2.3`（`1631a3b`） | `58.45` | `58.41` | `23.32 ms` | — | 基线（1% Low `28.89` / 0.1% Low `9.85`，最大帧尖峰 `326.75 ms`） |
| Round 4 Stage 1（`df55609`） | `58.63` (+0.30%) | `58.61` | `23.22 ms` | `77.2%` | 1% Low `33.67` (+16.5%)，0.1% Low `16.45` (+67.0%)，最大尖峰 `-62.5%` |
| Round 4 Stage 2（`46ffdf4`） | `58.78` (+0.56%) | `58.75` | `22.93 ms` | `78.2%` | 1% Low `35.42`，p99.9 `42.45 -> 34.56 ms`（`-7.89 ms`） |
| **`v0.2.4` / Stage 3（`c01ade1`）** | **`59.39`** (+1.61%) | **`59.34`** | **`22.61 ms`** | **`81.2%`** | `avg_rsrc` `-54.6%`，`cq_submit_ms` `-34.4%`，`submit_ms` p99 `-46.7%` |

### 环境变量逃生开关
- `ACCELVK_FULL_PREAMBLE_FLUSH=1`：在含等待的 GFX 提交上恢复 `initial_full_flush_preamble_cs`（保留 `VS/PS/CS_PARTIAL_FLUSH`，关闭补丁 `0008` 优化）。
- `ACCELVK_NO_LARGE_SLAB=1`：关闭 64 MiB 大尺寸 VRAM/GTT Slab 池（`VRAM_64_LARGE` / `GTT_WC_MED`），回退至 Stage 2 池上限。

### CPU 要求与着色器缓存兼容性
- 预编译 `v0.2.4` 二进制默认目标为 **Intel Haswell+（`x86-64-v3`）**（覆盖所有 macOS 13+ 原生支持 Intel Mac）；前 Haswell OCLP 老机型可通过 `ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader` 从源码构建。
- 确定性 BLAKE3 磁盘着色器缓存键（`AccelVK-RADV-ACO` + Mesa `237a6ae` + ABI v3）保持不变，`v0.2.2` / `v0.2.3` / `v0.2.4` 磁盘缓存完全兼容。

### 发布产物与验收汇总
- 归档文件：`AccelVK-v0.2.4-macos-x86_64.tar.gz` 及 `AccelVK-v0.2.4-macos-x86_64.tar.gz.sha256`
- 干净 Mesa `237a6ae` worktree 上 `0001`–`0008` 顺序正反向 apply 通过，`PARITY=EXACT_MATCH`
- 产物门禁：`ZERO_METAL_LINKAGE=PASS`、`RELEASE_HYGIENE=PASS`，`libvulkan_radeon.dylib` 严格仅导出 3 个 `vk_icd*` 符号
- 全量 12 项 Gate 回归（Gate 1、2、3A x5 含 `multi_submit`、3B、4A、4B、5F、5G）全部 PASS（`recoveryCount: 0 -> 0`，0 新增 `.gpuRestart`，`RESIDUAL_PROCESSES=NONE`）

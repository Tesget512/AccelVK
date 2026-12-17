# AccelVK v0.2.3

## Highlights

### 1. Winsys & WSI Hot-Path Optimizations (`f95e420`)
- Eliminated full-buffer `memset` on submission `kcmd`/`seg` shared memory and `sub` structs, added O(1) `parent_bo->snap_idx` IB residency patching, and introduced a lock-free `bo_list_gen_atomic` snapshot fast path (with symmetric `seq_cst` Dekker ordering and OOM-safe `Block_copy` handling).
- Pooled reusable completion blocks per submission payload (`payload->comp_block`) to avoid per-submit block heap allocations.
- Replaced coarse sync broadcasts with an intrusive `waiter_list` in `radv_ioaccel_sync.c`, added a CPU-direct fast path for idle-queue NOP sync submits, and tracked per-IP `completed_seq_ip` retirement.
- Moved `budget_cache_refresh` off the hot path onto a GCD utility queue to prevent synchronous IOKit budget query stalls, and cached EDR layer configuration in `radv_wsi_macos.m`.
- **Verified Impact (Black Myth: Wukong, same display state, FG ON)**: frame-time tail latency p99 **-15.7%**, average `submit_ms` **-15.5%**.

### 2. Default `x86-64-v3` Codegen Baseline (`1386582`)
- Enabled `-march=x86-64-v3` (`SSE4.2`, `POPCNT`, `AVX`/`AVX2`, `FMA`, `F16C`, `BMI1`/`BMI2`, `LZCNT`, `MOVBE`) by default in `scripts/build_radv_macos.sh` with automatic Meson reconfigure tracking via `.accelvk_codegen_opts`.
- **Verified Codegen & Microbenchmark Impact (5 alternating P-core rounds)**:
  - Emitted instruction counts in `libvulkan_radeon.dylib`: `popcnt` `0 -> 450`, `lzcnt` `0 -> 807`, `blsr` `0 -> 621`, `ymm` vector ops `9,712 -> 139,555`.
  - Cold (uncached) ACO shader compile: **-3.8%**; `vkQueueSubmit` CPU p50: **-12.6%**; RT `Submit+Wait` p50: **-29.0%**.
- **Disk Shader Cache Compatibility**: Preserves the deterministic BLAKE3 shader cache key (`AccelVK-RADV-ACO` + Mesa revision + compiler ABI); existing `v0.2.2` disk shader caches remain fully compatible.

## CPU Requirements & Pre-Haswell Builds
- Prebuilt `v0.2.3` binaries require an **Intel Haswell+ (`x86-64-v3`)** CPU, covering all Intel Macs natively supported on macOS 13+.
- For pre-Haswell Intel Macs running via OCLP (e.g. 2013 Mac Pro `MacPro6,1`, `MacPro5,1`), build from source with:
  ```bash
  ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader
  ./scripts/package_release.sh
  ```

## Release Artifacts & Verification
- Archive: `AccelVK-v0.2.3-macos-x86_64.tar.gz` (and `AccelVK-v0.2.3-macos-x86_64.tar.gz.sha256`)
- Gates 1–5G (including all 4 `gate3a_winsys_primitives` subtests: `hwinfo`, `vram_sdma`, `multi_rsrc`, `cross_queue_event`): PASS (`recoveryCount: 0 -> 0`)
- Hygiene checks: `ZERO_METAL_LINKAGE=PASS`, `RELEASE_HYGIENE=PASS`, strictly 3 exported `vk_icd*` symbols, `RESIDUAL_PROCESSES=NONE`

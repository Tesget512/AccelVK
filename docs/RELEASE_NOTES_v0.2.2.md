# AccelVK v0.2.2

## Highlights

### 1. Stability & Recovery Protection
- **Deferred In-Flight BO / CS IB Retirement (`78a86ff`)**: Holds destroyed or reset BOs and command-stream IB slices out of slab/cache reuse until the monotonic GPU submission sequence completes, preventing premature overwrites of in-flight preamble IBs (`initial_preamble_cs` `Size=0x20` content-validation faults).
- **Safe Disk Cache Handling on Device Lost (`78a86ff`)**: Skips `disk_cache_remove()` in `vk_pipeline_cache_lookup_object()` when `vk_device_check_status()` reports device lost, preventing GPU resets from evicting healthy shader cache entries (tracked cleanly in `patches/mesa/0006-vk-pipeline-cache-skip-evict-on-device-lost.patch`).

### 2. CPU Overhead & Lock-Contention Optimizations
- **`IOAccelMTLEvent` Handle Pooling (`966c8ed`)**: Pools retired `IOAccelMTLEvent` handles and their monotonic event values in a 128-entry FIFO ring on `struct radv_ioaccel_winsys` across `sync_state` lifecycles, eliminating per-sync `IOConnectCallStructMethod(sel=13)` / `IOConnectCallScalarMethod(sel=14)` kernel traps in high-churn workloads.
- **Cached RT Environment Lookups (`6835df8`)**: Caches `ACCELVK_DISABLE_RT` and `ACCELVK_SW_RT` via `pthread_once` in `radv_enable_rt()` and `radv_emulate_rt()`, eliminating `__findenv_locked` global lock contention on ray-tracing BVH build and size-query hot paths.

### 3. Official Upstream Mesa Vulkan HUD (`VK_LAYER_MESA_overlay`)
- Enabled `-Dvulkan-layers=overlay` in `scripts/build_radv_macos.sh` and bundled `libVkLayer_MESA_overlay.dylib` + portable `explicit_layer.d/VkLayer_MESA_overlay.json` in `scripts/package_release.sh`.
- Pure Vulkan + ImGui overlay with **zero `Metal.framework` linkage**, `@loader_path` relocation, and **zero runtime overhead** when `VK_INSTANCE_LAYERS` is unset. Works uniformly across DX12 (`vkd3d-proton`), DX9–11 (`DXVK`), and native Vulkan applications.
- Usage:
  ```bash
  export VK_ADD_LAYER_PATH="${ACCELVK_DIR}/explicit_layer.d"
  export VK_INSTANCE_LAYERS="VK_LAYER_MESA_overlay"
  export VK_LAYER_MESA_OVERLAY_CONFIG="fps=1,frame_timing=1,device=0,format=0,position=top-left,fps_sampling_period=500"
  ```

## Release Artifacts & Verification
- Archive: `AccelVK-v0.2.2-macos-x86_64.tar.gz` (and `.sha256`)
- Gates 1–5G: PASS (`recoveryCount: 0 -> 0`)
- Hygiene checks: `ZERO_METAL_LINKAGE=PASS`, `RELEASE_HYGIENE=PASS`, `WINSYS_MESA_TREE_SYNC=PASS`, `WORKTREE_EQUIV=PASS`

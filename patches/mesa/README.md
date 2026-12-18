# AccelVK Upstream Mesa Patch Series (`patches/mesa/`)

- **License**: Upstream Mesa **MIT** license (each patch file carries `SPDX-License-Identifier: MIT`).
- **Pinned Upstream Base**: Mesa commit `237a6ae3ac5b6217c9011d62b8f04e042ec51674` (configured in `scripts/build_radv_macos.sh`).
- **Application**: `scripts/build_radv_macos.sh` automatically applies `patches/mesa/*.patch` in lexicographical (`LC_ALL=C`) order, distinguishing unapplied (`git apply --check`), already-applied (`git apply --reverse --check`), and conflicting/partially mismatched patches (exits non-zero naming the failing patch).

## Ordered Patch Index

| Order | Patch File | Files | Responsibility | Independent Removal / Notes |
|---|---|---:|---|---|
| `0001` | `0001-darwin-build-platform-stubs-and-macho-entrypoints.patch` | 15 | Darwin Meson build & DRM stubs (`libdrm_amdgpu`/`ac_linux_drm.c`/RDP/UMR/ftrace RMV guards, `-DHAVE_TSERVER`), Mach-O x86_64 weak entrypoint jump stubs & signed `int32_t` JMP trampoline detection, 8 MiB macOS `thrd_create` stack, and `dladdr`-based portable `drirc.d` lookup | Base platform layer; disjoint from all higher patches (0 shared files) |
| `0002` | `0002-radv-ioaccel-winsys-and-wsi-macos-integration.patch` | 13 | Wires `winsys/ioaccel` & zero-Metal `wsi_macos` into RADV (`meson.build` + IOKit/IOSurface/QuartzCore frameworks), IOAccelerator physical device enumeration, winsys creation, heap/device-lost/calibrated-timestamp hooks, CPU-only `VkFence` sync type registration, honest capability reporting (`has_sparse=false`, mesh-without-task, no DRM/dma_buf), deterministic shader-cache UUID, opaque swapchain alpha=1.0 meta blit, <=256 KiB `vkAllocateMemory` slab alignment, and `ACCELVK_FRAME_PROF` PSO hooks | Core AccelVK winsys/WSI glue; shares `radv_physical_device.c` (with `0004`) and `radv_device.c` (with `0005`) with >150-line hunk separation |
| `0003` | `0003-radv-macos-shared-gfx-ring-preamble.patch` | 2 | macOS `AMDRadeonX6000.kext` shared `[00] HWChannel: GFX` preamble hygiene (`ac_cmdbuf.c` preserves kernel/Metal SPI/TA border-color/line-stipple defaults and programs `PGM_HI_ES/LS`; `radv_queue.c` skips `PKT3_CONTEXT_CONTROL`) | Self-contained PM4 shared-ring layer; independently reversible (`git apply --reverse`) |
| `0004` | `0004-radv-macos-hardware-rt-and-lower-half-va.patch` | 4 | Native GFX10.3+ hardware ray tracing on macOS: canonical lower-half 48-bit VA in ACO `FLAT_SCR_HI` and NIR `build_node_to_addr()`, default hardware RT enable with `ACCELVK_DISABLE_RT=1`/`ACCELVK_SW_RT=1`, RT prolog OOM propagation, and 8 MiB stack trampoline for `radv_CreateRayTracingPipelinesKHR` | Self-contained RT layer; independently reversible (`git apply --reverse`) |
| `0005` | `0005-radv-macos-batched-sdma-shader-upload.patch` | 5 | Defaults macOS shader arenas to Private VRAM (`shader_use_invisible_vram`, opt-out `ACCELVK_NO_DMASHADERS=1`) and adds lazy batched SDMA shader upload (`1 MiB / 256 shaders` per submit, opt-out `ACCELVK_NO_SHADER_UPLOAD_BATCH=1`) with flush barriers in `radv_shader.c` and `radv_queue.c` | Self-contained performance optimization; independently reversible (`git apply --reverse`) |
| `0006` | `0006-vk-pipeline-cache-skip-evict-on-device-lost.patch` | 1 | Guards `disk_cache_remove()` in `vk_pipeline_cache_lookup_object()` so `VK_ERROR_DEVICE_LOST` shader-upload deserialization failures after a GPU reset never evict healthy disk cache entries | Self-contained stability fix; independently reversible (`git apply --reverse`) |
| `0007` | `0007-radv-cmd-recording-and-reset-fast-paths.patch` | 5 | Precomputes `radv_image.l2_incoherent_first_mip` and inlines `radv_image_is_l2_coherent()`, adds `radeon_winsys.all_bos_resident` short-circuit in `radv_cs_add_buffer()`, and avoids redundant zeroing of `meta` / inactive `render` / `dynamic.vk` in `radv_reset_cmd_buffer()` | Self-contained CPU hot-path optimization; shares `radv_radeon_winsys.h` with `0008` (disjoint hunks), independently reversible (`git apply --reverse` after `0008`) |
| `0008` | `0008-radv-macos-eop-guaranteed-wait-preamble.patch` | 2 | Adds `radeon_winsys.wait_sync_guarantees_eop` so `radv_queue_submit_normal()` uses `initial_preamble_cs` (keeping full ICACHE/SMEM/VMEM/GL1/GL2/GLM invalidation while omitting redundant `VS/PS/CS_PARTIAL_FLUSH` shader drains) when the winsys enforces producer EOP completion on waited syncs (`AMDRadeonX6000.kext` `KCMD_WAIT_EVENT`) | Self-contained preamble optimization; cleanly separates from `0003`/`0005` (`radv_queue.c`) and `0007` (`radv_radeon_winsys.h`) |

Total coverage: **42 unique upstream Mesa files**, zero line-level overlap across patches.

## Upstream Mesa Upgrade Workflow

1. Update `MESA_COMMIT` in `scripts/build_radv_macos.sh`.
2. Rebase and verify each patch sequentially in order (`0001` -> `0008`) against a clean detached worktree of the new upstream commit.
3. Verify byte-for-byte equivalence between the cleanly patched worktree and `third_party/mesa`, then run `./scripts/build_radv_macos.sh --with-loader`, `./scripts/package_release.sh`, and Gates 1–5G.

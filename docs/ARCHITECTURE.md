# AccelVK Architecture

This document summarizes the architecture, hardware contracts, and synchronization design of AccelVK's macOS x86_64 Vulkan 1.4 backend for Mesa RADV + ACO.

---

## 1. Module Layout

| Path | Role | License |
|---|---|---|
| `src/winsys_ioaccel/radv_ioaccel_winsys.{h,c}` | Multi-GPU IORegistry enumeration, `radv_ioaccel_backend_ops` abstraction (`X6000` active, `X5000`/`X4000` stubs), `sel 0x100` hardware info parsing, dynamic `address32_hi` VMA probing, 4 MiB Slab Suballocator, Private VRAM / GTT WC / `IOSurfaceID` BO management | `GPL-3.0-only` |
| `src/winsys_ioaccel/radv_ioaccel_cs.c` | PM4 / SDMA IB recording, GFX10.3 IB1 `CHAIN=1` chaining with `PRE_ENA`, `IOAccelCommandQueueSubmitCommandBuffers` submission, 64-entry shmem pool, per-context `rsrc_*` scratch reuse, pure-sync async NOP IB relay, generation-dispatched Metal shared-ring restore postamble IB | `GPL-3.0-only` |
| `src/winsys_ioaccel/radv_ioaccel_sync.c` | Native `VK_SYNC_FEATURE_BINARY \| TIMELINE \| WAIT_PENDING` `vk_sync` backed by 64-bit `IOAccelMTLEvent` (`sel 13/14`) and CPU `pthread_cond` wakeups | `GPL-3.0-only` |
| `src/wsi_macos/radv_wsi_macos.m` | Zero-Metal `VK_KHR_surface` + `VK_EXT_metal_surface` + `VK_KHR_swapchain` + `VK_KHR/EXT_surface_maintenance1` + `VK_KHR/EXT_swapchain_maintenance1` + `VK_KHR_present_id` + `VK_KHR_present_wait` over zero-copy GPU-direct `IOSurface` (`type=0x82`) and a persistent per-surface `CALayer` sublayer | `GPL-3.0-only` |
| `patches/mesa/0001-*.patch` – `0005-*.patch` ([index](../patches/mesa/README.md)) | Layered upstream Mesa patch series: `0001` Darwin build/DRM stubs/Mach-O entrypoints/8 MiB stack/`drirc.d`, `0002` `winsys/ioaccel` & `wsi_macos` integration, `0003` shared GFX ring preamble hygiene, `0004` GFX10.3+ hardware RT & lower-half 48-bit VA, `0005` Private VRAM shader upload & lazy batched SDMA coalescing | `MIT` (upstream Mesa) |

---

## 2. Kernel Interop & Residency Contract (`AMDRadeonX6000.kext`)

### 2.1 `IOAccelResourceGroup` Active Residency Invariant
Every GPU submission packages all live parent `IOAccelResource` handles into chained `IOAccelResourceGroup` entries (6 resources per 88-byte group). Empirically, `AMDRadeonX6000.kext` uses `IOAccelResourceGroup` both for GPUVM page-table residency locking and as a cross-channel `Channel 18 (VMPT)` synchronization barrier between `GFX` and `ComputeUQ`.

**Hard Rule**: Never omit any live parent BO from `IOAccelResourceGroup`. Instead, AccelVK minimizes per-submit resource list sizes safely through the **4 MiB Slab Suballocator**.

### 2.2 4 MiB Slab Suballocator (`radv_ioaccel_winsys.c`)
Small allocations (`<= 256 KiB`, alignment `<= 64 KiB`) are suballocated via `util_vma_heap` across 6 typed 4 MiB parent slabs (`CS_IB`, `GTT_WB`, `GTT_WC`, `GTT_32`, `VRAM_64`, `VRAM_32`, up to 2 cached empty slabs per pool):
- Only parent slabs reside on `ws->bo_list` and enter `IOAccelResourceGroup`, cutting active BO count on AAA 3D scenes by **~87.5%** (`~2,088 -> ~260` resources/submit) and `cq_submit` CPU time by **~81%** (`0.40 ms -> 0.075 ms`) with **100% VMPT compliance**.
- Host-visible upload BOs requesting `RADEON_FLAG_GTT_WC` allocate with `cache_mode = 0x400` (write-combining, with automatic fallback to `0x00`).
- On `__APPLE__`, `device->shader_use_invisible_vram` defaults to `true` (`dmashaders`), uploading compiled ACO shader arenas via SDMA into 384 GB/s Private VRAM (`type=0x40`).

### 2.3 Dynamic Hardware Topology & Multi-GPU Probing
1. **Enumeration**: `radv_ioaccel_winsys_count_devices()` enumerates all supported AMD `IOAccelerator` IORegistry services, classifying `AMDRadeonX6000` (active RDNA1/2), `AMDRadeonX5000` (Vega stub), and `AMDRadeonX4000` (Polaris stub), with optional `ACCELVK_GPU_INDEX` filtering.
2. **PCI Chip Table**: Maps PCI IDs for Navi 21/22/23/24 (RDNA2, GFX 10.3 / SDMA 5.2) and Navi 10/12/14 (RDNA1, GFX 10.1 / SDMA 5.0), reading full 8-entry `cu_masks[8]` (`+0x028..+0x068`) to support 4 SE × 2 SA GPUs (e.g., Navi 21).
3. **Dynamic VA Aperture**: A transient 4 KiB SysMem probe BO determines `address32_hi = (uint32_t)(va >> 32)` at query time, dynamically placing `va_heap_32bit` in the upper 2 GiB of that 4 GiB aperture and `va_heap_64bit` (`96 GiB`) above it.
4. **GFX10.3 `GB_ADDR_CONFIG` & CU Mask Hygiene**: Uses the verified hardware `GB_ADDR_CONFIG` from `sel 0x100 +0x0a0` (with per-generation fallback synthesis) and sets `spi_cu_en = ~0u` and `se_tile_repeat = 32 * max_se` so RADV's GFX10.3 anti-deadlock CU masking (`0xfffd`) operates identically to Linux `amdgpu`.

---

## 3. Shared-Ring Coexistence with macOS WindowServer

macOS WindowServer and Metal applications share `[00] HWChannel: GFX` with AccelVK without kernel-side hardware context-shadowing between VMIDs:
- `info->has_clear_state` is forced `false` (never emit `PKT3_CLEAR_STATE`).
- `TA_BC_BASE_ADDR/_HI` and Metal-owned `RSRC3/4` / `REQ_CTRL` / `USER_ACCUM` preamble registers are left untouched in `ac_cmdbuf.c` (while `SPI_SHADER_PGM_HI_ES/LS/VS` are always zeroed so 32-bit shader binds never fault).
- Every real GFX submission appends a pre-recorded **generation-dispatched Metal restore postamble IB** (`GFX10_3` 28-register table; `GFX10` RDNA1 subset omitting GFX10.3-only `DB_VRS_OVERRIDE_CNTL`, `PA_SU_PRIM_FILTER_CNTL`, and `GE_USER_VGPR_EN@0x30988`). Because GFX10.3 context/SH/UCONFIG writes latch per-draw, the postamble omits redundant `PS_PARTIAL_FLUSH`/`CS_PARTIAL_FLUSH` wave drains while preserving zero desktop UI corruption.
- Each GFX submission appends the restore IB immediately (no long multi-submit deferred coalescing across `PRE_EN=1` chains), preventing WindowServer mid-batch preemption before register restoration.

---

## 4. Synchronization & Zero-Copy WSI

### 4.1 Native 64-bit `IOAccelMTLEvent` Timeline Semaphores
`radv_ioaccel_sync_type` implements `VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_WAIT_PENDING` directly over `IOAccelMTLEvent` (`sel 13/14`) with a 32-slot `(timeline_value -> event_counter)` history ring:
- GPU-to-GPU waits/signals encode directly into `seglist_shmem` (`0x40000001` / `0xC0000001`) kernel command ranges (`KCMD_WAIT_EVENT = 7`, `KCMD_SIGNAL_EVENT = 6`).
- Pure synchronization submissions (`num_ibs == 0` with `wait_count > 0 || signal_count > 0`, e.g., D3D12 `ID3D12CommandQueue::Signal/Wait`) submit a pre-allocated 64-byte (16-DW) NOP IB asynchronously without draining the queue or emitting `gfx_restore_ib`.

### 4.2 Zero-Copy GPU-Direct `IOSurface` WSI (`radv_wsi_macos.m`)
- Each swapchain creates a decoupled 6-slot pool of `32BGRA` `IOSurfaceRef`s imported directly as GPU-writable `IOAccelResource`s (`type=0x82`, `surface_id = IOSurfaceGetID(surf)`).
- `radv_QueuePresentKHR` submits a pre-recorded RADV GPU `CmdCopyImage` / `CmdBlitImage` from the OPTIMAL VRAM swapchain image straight into the imported `IOSurface` GPU VA (zero CPU readback / `memcpy`) and returns immediately.
- A dedicated ordered background presentation thread waits on each slot's `blit_fence`, commits the `IOSurfaceRef` to a persistent refcounted per-surface `CALayer` sublayer via `CATransaction` (attached on first completed present and detached only on `vkDestroySurfaceKHR`), and advances `completed_present_id` to wake `radv_WaitForPresentKHR` (`VK_KHR_present_id` + `VK_KHR_present_wait`).
- Implements `VK_KHR/EXT_surface_maintenance1` and `VK_KHR/EXT_swapchain_maintenance1` (in-place `FIFO`/`IMMEDIATE` mode switching, present fences, `vkReleaseSwapchainImagesKHR/EXT`) so clients such as DXVK avoid destructive swapchain rebuilds and flicker.

### 4.3 Hardware Ray Tracing & Lower-Half Canonical `FLAT_SCR_HI`
- On macOS GFX10.3+ (RDNA2), `radv_enable_rt()` enables `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, and `VK_KHR_ray_tracing_pipeline` by default using native hardware `image_bvh64_intersect_ray` (exposing `vkd3d-proton` DXR `RaytracingTier 1.1`). Use `ACCELVK_DISABLE_RT=1` to disable RT extensions cleanly, or `ACCELVK_SW_RT=1` / `RADV_EXPERIMENTAL=emulate_rt` to fall back to software BVH traversal.
- Because macOS `IOAccelerator` allocates lower-half canonical GPUVAs (`< 1 TiB`), ACO `hw_init_scratch()` uses `0x00000000u - S_008F04_SWIZZLE_ENABLE_GFX6(1)` (`0x80000000u`) on `__APPLE__` to clear `SWIZZLE_ENABLE` without setting bits `[63:48]` in `HW_REG_FLAT_SCR_HI`.

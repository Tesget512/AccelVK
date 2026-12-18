English | [简体中文](README_zh.md)

# AccelVK

**Native Pure-User-Space Vulkan 1.4 Driver (Mesa RADV + ACO) for AMD GPUs on macOS x86_64 — Zero `Metal.framework`, Zero Kext.**

AccelVK runs upstream Mesa **RADV + ACO** directly on macOS x86_64 by implementing a Clean-Room `winsys/ioaccel` backend over macOS's built-in `IOAccelerator` user-client ABI and a zero-copy GPU-direct `IOSurface` + `CALayer` WSI — completely bypassing `Metal.framework`, `MoltenVK`, and `D3DMetal` while keeping stock macOS kernel drivers (`AMDRadeonX6000.kext`) untouched.

---

## Architecture Overview

```
Vulkan 1.4 App  /  Windows DX12 Game (Wine + vkd3d-proton 3.2)
                          │
                          ▼
            Khronos Vulkan-Loader (libvulkan.1.dylib)
                          │
                          ▼
       AccelVK ICD (libvulkan_radeon.dylib — Mesa RADV + ACO)
         ├── src/winsys_ioaccel/   (PM4 / SDMA / 15-Pool Layered Slab / MTLEvent Timeline)
         └── src/wsi_macos/        (Zero-copy IOSurface + persistent CALayer + maintenance1/present_wait)
                          │
                          ▼  (PrivateFramework IOAccelerator — ZERO Metal.framework)
               macOS AMDRadeonX6000.kext (Stock Kernel Driver)
                          │
                          ▼
                  AMD RDNA2 / RDNA1 Hardware
```

For full design details (IOAccelerator ABI, 15-pool layered BO slab suballocator, `IOAccelResourceGroup` residency contract, native 64-bit `IOAccelMTLEvent` timeline semaphores + CPU-only `VkFence`, shared-ring GFX state-restore postamble, and zero-copy WSI), see [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) and [docs/GATE3A_WINSYS_ABI.md](docs/GATE3A_WINSYS_ABI.md).

---

## GPU Support Matrix

| Family | macOS Kernel Driver | Target Silicon / Examples | Hardware Verification Status |
|---|---|---|---|
| **RDNA2 (GFX10.3)** | `AMDRadeonX6000.kext` | **Navi 22** — AMD Radeon **RX 6750 GRE 12GB** (RX 6700 / 6700 XT / 6750 XT family) | **Hardware Verified** (RX 6750 GRE 12GB) |
| **RDNA2 (GFX10.3)** | `AMDRadeonX6000.kext` | **Navi 21** (RX 6800 / 6800 XT / 6900 XT / W6800), **Navi 23** (RX 6600 / 6650 XT / W6600), **Navi 24** (RX 6400 / 6500 XT / W6400) | **Unverified on Hardware** (Auto-topology + 8-SA `cu_masks` implemented) |
| **RDNA1 (GFX10.1)** | `AMDRadeonX6000.kext` | **Navi 10** (RX 5700 / 5700 XT / W5700), **Navi 12** (Pro 5600M), **Navi 14** (RX 5500 XT / 5300) | **Unverified on Hardware** (PCI table + GFX10.1 restore IB implemented) |
| **Vega (GFX9)** | `AMDRadeonX5000.kext` | Vega 10 / Vega 20 | **Roadmap Stub** (`kBackendX5000Stub`; awaits on-device ABI audit) |
| **Polaris (GFX8)** | `AMDRadeonX4000.kext` | Polaris 10 / 11 / 12 | **Roadmap Stub** (`kBackendX4000Stub`; awaits on-device ABI audit) |

> **Hardware Testing Scope**: To date, full real-hardware verification and end-to-end acceptance testing have **only been performed on AMD Radeon RX 6750 GRE 12GB (Navi 22)**. All other RDNA2 (Navi 21 / 23 / 24) and RDNA1 (Navi 10 / 12 / 14) models rely on automatic topology probing and generation-aware code paths and have **not yet been validated on physical hardware**. Community hardware testing is welcome — please open an issue with your `ACCELVK_INFO_LOG=1` startup log and test results.

Multi-GPU and eGPU systems are supported via automatic IORegistry enumeration and `ACCELVK_GPU_INDEX=<N>`.

---

## Verified Benchmarks & Conformance (RX 6750 GRE 12GB, macOS x86_64)

Testbed: Intel Core i5-13490F, 16 GB RAM, AMD Radeon RX 6750 GRE 12GB (`CHIP_NAVI22`, PCIe Gen4 x16, 256 MB Small BAR), macOS `26.7.2` (Build `25G332`), `vkd3d-proton 3.2`, zero `Metal.framework` linkage (`otool -L` verified), **`recoveryCount: 0 -> 0`** throughout.

| Workload | Result | Notes |
|---|---|---|
| **vkd3d-proton DX12 Conformance (Gate 5A 6/6)** | **6/6 PASS (0 failures)** | `16,777,926` assertions (`test_create_fence`, `test_renderpass_rendering`, `test_multisample_resolve_strongly_typed`, `test_instance_id_dxil`, `test_shader_sm66_is_helper_lane`, `test_fp16_rounding_behavior_legacy`) |
| **DX12 `hello_triangle.exe` (120 / 10,000 frames)** | **1,687.9 / 2,090.3 fps** | WSI zero-copy `IOSurface` + `VK_KHR_present_wait` (`Ensure maximum latency of 3 frames with KHR_present_wait`) |
| **Black Myth: Wukong Benchmark Tool (2-min 3D)** | **Average 42 FPS** (Max 83 / Min 14 / Low 5th 34 FPS) | `2048×1152` High preset, FSR 93, Frame Generation On, DX12 On, DCC On, `dmashaders` Private VRAM On, zero desktop UI artifacts, `recoveryCount: 0 -> 0` |
| **Hardware Ray Tracing (Vulkan RT & DXR 1.1)** | **Enabled by Default (GFX10.3+)** | Native RDNA2 hardware BVH (`image_bvh64_intersect_ray`) supporting `VK_KHR_ray_query` / `VK_KHR_ray_tracing_pipeline` and `vkd3d-proton` DXR 1.1 (`RaytracingTier 1.1`); verified on Compute & Fragment stages and GravityMark Vulkan/D3D12 RT (`720p 50k` / `1080p 200k`), `recoveryCount: 0 -> 0` |

**Recent WSI & Compiler Highlights**:
- **Flicker-Free WSI (`maintenance1` + Persistent `CALayer`)**: Implements `VK_KHR/EXT_surface_maintenance1` and `VK_KHR/EXT_swapchain_maintenance1` alongside a persistent per-surface `CALayer` across swapchain recreations, allowing in-place `FIFO`/`IMMEDIATE` mode switches without black-flash blanking.
- **macOS Lower-Half Canonical `FLAT_SCR_HI`**: ACO `hw_init_scratch()` clears `SWIZZLE_ENABLE` while keeping bits `[63:48]` zeroed for macOS lower-half canonical GPUVAs (`< 1 TiB`), ensuring scratch-heavy Compute/Fragment shaders execute cleanly.

---

## Building from Source

### Prerequisites
- macOS x86_64 (Haswell+ / `x86-64-v3` required for prebuilt release binaries, covering all Intel Macs natively supported on macOS 13+) with Xcode Command Line Tools (`DEVELOPER_DIR=/Library/Developer/CommandLineTools`)
- `meson`, `ninja`, `cmake`, `python3` (with `mako`, `pyyaml`), `glslangValidator`, `zstd`, `pkg-config`

### Build & Package
```bash
# 1. Fetch pinned upstream Mesa (237a6ae) + Khronos Vulkan-Loader, apply macOS patch, and build
#    (Defaults to -march=x86-64-v3 for Haswell+ CPUs)
./scripts/build_radv_macos.sh --with-loader

# Optional: for pre-Haswell Intel Macs running via OCLP (e.g. 2013 Mac Pro), override target ISA:
# ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader
# (or ACCELVK_MARCH=none to keep Apple Clang's default target)

# 2. Package self-contained dist/AccelVK-macos-x86_64/ (@loader_path relocated, zero Metal/host paths)
./scripts/package_release.sh
# Or via Make:
make radv && make release
```

---

## Running Native macOS Vulkan Applications

```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:/usr/lib"
./your_vulkan_app
```

---

## Running Windows DX12/DX11 Games via CrossOver / Wine

To run Windows DirectX 12/11 games with AccelVK (`vkd3d-proton` + `DXVK`), always work on an **isolated APFS Copy-on-Write (`cp -cR`) copy** of the CrossOver Wine runtime and an isolated Wine prefix — **never modify `/Applications/CrossOver.app` in place**.

### 1. Prepare an Isolated CrossOver Wine Copy & Wire AccelVK's Vulkan Loader
```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export WORK_DIR="/path/to/accelvk-wine-sandbox"
mkdir -p "${WORK_DIR}"

# Clone CrossOver's Wine runtime using APFS CoW (zero modification to /Applications/CrossOver.app)
cp -cR "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver" "${WORK_DIR}/CrossOver"

# Remove MoltenVK and Apple GPTK / D3DMetal libraries inside the isolated copy only
rm -rf "${WORK_DIR}/CrossOver/lib/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib/wine/x86_64-unix/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib64/apple_gptk" \
       "${WORK_DIR}/CrossOver/lib/apple_gptk"

# Point CrossOver's MoltenVK / Vulkan loader slot to AccelVK's Khronos Vulkan Loader
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libMoltenVK.dylib"
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libvulkan.1.dylib"
```

*(If your Wine runner stores frameworks in a `frameworks/` directory instead of `lib/`, remove `frameworks/libMoltenVK*.dylib`, `frameworks/libD3DMetal.dylib`, `frameworks/libd3dshared.dylib`, and symlink `frameworks/libMoltenVK.dylib` and `frameworks/libvulkan.1.dylib` to `${ACCELVK_DIR}/libvulkan.1.dylib`.)*

### 2. Deploy Upstream `vkd3d-proton` & `DXVK` into an Isolated Wine Prefix
```bash
export WINEPREFIX="${WORK_DIR}/prefix"
export WINE_BIN="${WORK_DIR}/CrossOver/bin/wine"

# Initialize a fresh isolated prefix (or cp -cR an existing bottle)
"${WINE_BIN}" wineboot --init

# Remove any GPTK winemetal shims in the isolated prefix if present
rm -f "${WINEPREFIX}/drive_c/windows/system32/winemetal"*.dll \
      "${WINEPREFIX}/drive_c/windows/syswow64/winemetal"*.dll

# Copy official upstream vkd3d-proton DLLs (DirectX 12 -> Vulkan)
cp -f "/path/to/vkd3d-proton/x64/d3d12.dll"     "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/vkd3d-proton/x64/d3d12core.dll" "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/vkd3d-proton/x86/d3d12.dll"     "${WINEPREFIX}/drive_c/windows/syswow64/"
cp -f "/path/to/vkd3d-proton/x86/d3d12core.dll" "${WINEPREFIX}/drive_c/windows/syswow64/"

# Copy official upstream DXVK DLLs (DXGI + DirectX 11/10/9 -> Vulkan)
for dll in dxgi.dll d3d11.dll d3d10core.dll d3d9.dll; do
    cp -f "/path/to/dxvk/x64/${dll}" "${WINEPREFIX}/drive_c/windows/system32/"
    cp -f "/path/to/dxvk/x32/${dll}" "${WINEPREFIX}/drive_c/windows/syswow64/"
done
```

### 3. Launch the Game
```bash
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:${WORK_DIR}/CrossOver/lib:/usr/lib"
export WINEDLLOVERRIDES="d3d12,d3d12core=n;dxgi,d3d11=n"

# Optional: print probed GPU topology on startup
export ACCELVK_INFO_LOG=1

"${WINE_BIN}" "/path/to/game.exe" -dx12
```

> **Note**: Native out-of-the-box integration with the **Port86** launcher is planned for a future release so macOS users will be able to select AccelVK directly without manual Wine/DLL setup.

---

## Runtime Environment Variables

| Variable | Default | Description |
|---|---|---|
| `ACCELVK_GPU_INDEX` | unset (all) | Expose only AMD GPU index `N` (`0, 1, ...`) on multi-GPU / eGPU systems |
| `ACCELVK_INFO_LOG` | `0` | Set `1` to log probed PCI ID, architecture, CU/TCC/RB topology, `GB_ADDR_CONFIG`, and `address32_hi` |
| `ACCELVK_NO_DMASHADERS` | `0` | Set `1` to keep RADV shader arenas in GTT instead of Private VRAM (enabled by default on macOS) |
| `ACCELVK_FULL_PREAMBLE_FLUSH` | `0` | Set `1` to restore `initial_full_flush_preamble_cs` (`VS/PS/CS_PARTIAL_FLUSH`) on waited GFX submissions |
| `ACCELVK_NO_LARGE_SLAB` | `0` | Set `1` to disable large 64 MiB VRAM/GTT slab pools (`VRAM_64_LARGE` / `GTT_WC_MED`) and revert to smaller pool ceilings |
| `ACCELVK_DISABLE_RT` | `0` | Set `1` to disable Vulkan ray tracing extensions on macOS (native GFX10.3+ hardware RT is enabled by default) |
| `ACCELVK_SW_RT` | `0` | Set `1` (or set `RADV_EXPERIMENTAL=emulate_rt`) to fall back to software BVH traversal instead of hardware `image_bvh64_intersect_ray` |
| `ACCELVK_WSI_STATS` | `0` | Set `1` to print 1 Hz WSI presentation FPS and swapchain lifecycle summaries |
| `ACCELVK_PERF_STATS` | `0` | Set `1` to print 2-second Winsys (`submits/s`, `empty_submits/s`, `avg_rsrc`, `cq_submit_ms`) & WSI latency telemetry |
| `ACCELVK_WSI_DUMP_DIR` | unset | Optional directory for lossless raw BGRA frame captures (`ACCELVK_WSI_DUMP_COUNT`, `ACCELVK_WSI_DUMP_STRIDE`, `ACCELVK_WSI_DUMP_TRIGGER`) |

---

## Licensing & Clean-Room Compliance

- **Self-Authored Code (`src/`, `probes/`, `scripts/`, `Makefile`)**: Licensed under **GNU General Public License v3.0 only (`GPL-3.0-only`)**. See [LICENSE](LICENSE).
- **Upstream Mesa Patch Series (`patches/mesa/0001-*.patch` – `0008-*.patch`, see [patches/mesa/README.md](patches/mesa/README.md))**: Licensed under upstream Mesa's **MIT** license (unidirectionally compatible with GPL-3.0). Combined binary distributions (`libvulkan_radeon.dylib`) are distributed under **GPL-3.0-only**.
- **Clean-Room Interoperability Policy**: All code in AccelVK is developed strictly from public AMD ISA/PM4 documentation, upstream MIT-licensed Mesa, and objective ABI interoperability facts. No Apple closed-source decompiled code or incompatible/restricted-license third-party code is included, and no macOS system files, kexts, SIP protections, or entitlements are modified or bypassed. See [AGENTS.md](AGENTS.md).

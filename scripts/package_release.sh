#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# AccelVK — Self-Contained Release Packager for macOS x86_64
# Produces dist/AccelVK-macos-x86_64/ with @loader_path-relocated dylibs,
# relative-path accelvk_icd.json, GPL-3.0-only LICENSE, and usage guide.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
RADV_DYLIB="${ROOT_DIR}/build/mesa/src/amd/vulkan/libvulkan_radeon.dylib"
OVERLAY_DYLIB="${ROOT_DIR}/build/mesa/src/vulkan/overlay-layer/libVkLayer_MESA_overlay.dylib"
LOADER_DYLIB="${ROOT_DIR}/build/vulkan-loader/loader/libvulkan.1.dylib"
RADV_DRIRC_CONF="${ROOT_DIR}/third_party/mesa/src/amd/vulkan/00-radv-defaults.conf"
DIST_DIR="${ROOT_DIR}/dist/AccelVK-macos-x86_64"

if [ ! -f "${RADV_DYLIB}" ]; then
    echo "ERROR: ${RADV_DYLIB} not found. Run ./scripts/build_radv_macos.sh first." >&2
    exit 1
fi
if [ ! -f "${OVERLAY_DYLIB}" ]; then
    echo "ERROR: ${OVERLAY_DYLIB} not found. Run ./scripts/build_radv_macos.sh first." >&2
    exit 1
fi
if [ ! -f "${LOADER_DYLIB}" ]; then
    echo "ERROR: ${LOADER_DYLIB} not found. Run ./scripts/build_radv_macos.sh --with-loader first." >&2
    exit 1
fi
if [ ! -f "${RADV_DRIRC_CONF}" ]; then
    echo "ERROR: ${RADV_DRIRC_CONF} not found. Ensure third_party/mesa is checked out." >&2
    exit 1
fi

rm -rf "${DIST_DIR}"
mkdir -p "${DIST_DIR}" "${DIST_DIR}/drirc.d" "${DIST_DIR}/explicit_layer.d"

cp -f "${RADV_DYLIB}" "${DIST_DIR}/libvulkan_radeon.dylib"
cp -f "${OVERLAY_DYLIB}" "${DIST_DIR}/libVkLayer_MESA_overlay.dylib"
cp -f "${LOADER_DYLIB}" "${DIST_DIR}/libvulkan.1.dylib"
ln -sf "libvulkan.1.dylib" "${DIST_DIR}/libvulkan.dylib"
chmod 755 "${DIST_DIR}/libvulkan_radeon.dylib" "${DIST_DIR}/libVkLayer_MESA_overlay.dylib" "${DIST_DIR}/libvulkan.1.dylib"

cp -f "${RADV_DRIRC_CONF}" "${DIST_DIR}/drirc.d/00-radv-defaults.conf"
chmod 644 "${DIST_DIR}/drirc.d/00-radv-defaults.conf"

# Relocate install_name IDs to @loader_path
install_name_tool -id "@loader_path/libvulkan_radeon.dylib" "${DIST_DIR}/libvulkan_radeon.dylib"
install_name_tool -id "@loader_path/libVkLayer_MESA_overlay.dylib" "${DIST_DIR}/libVkLayer_MESA_overlay.dylib"
install_name_tool -id "@loader_path/libvulkan.1.dylib" "${DIST_DIR}/libvulkan.1.dylib"

# Bundle any non-system dylib dependencies (e.g. Homebrew libzstd.1.dylib) beside the ICD
relocate_non_system_deps() {
    local target="$1"
    local deps dep base
    deps="$(otool -L "${target}" | tail -n +3 | awk '{print $1}')"
    for dep in ${deps}; do
        case "${dep}" in
            /System/*|/usr/lib/*|@loader_path/*|@executable_path/*|@rpath/*)
                continue
                ;;
            *)
                base="$(basename "${dep}")"
                if [ ! -f "${DIST_DIR}/${base}" ]; then
                    echo "[AccelVK] Bundling non-system dependency: ${dep} -> ${base}"
                    cp -fL "${dep}" "${DIST_DIR}/${base}"
                    chmod 755 "${DIST_DIR}/${base}"
                    install_name_tool -id "@loader_path/${base}" "${DIST_DIR}/${base}"
                    relocate_non_system_deps "${DIST_DIR}/${base}"
                fi
                install_name_tool -change "${dep}" "@loader_path/${base}" "${target}"
                ;;
        esac
    done
}

relocate_non_system_deps "${DIST_DIR}/libvulkan_radeon.dylib"
relocate_non_system_deps "${DIST_DIR}/libVkLayer_MESA_overlay.dylib"
relocate_non_system_deps "${DIST_DIR}/libvulkan.1.dylib"

# Re-sign modified Mach-O binaries with ad-hoc signature (required on modern macOS)
for bin in "${DIST_DIR}"/*.dylib; do
    [ -L "${bin}" ] && continue
    codesign --force --sign - "${bin}" >/dev/null 2>&1
done

# Emit portable ICD manifest using relative library_path
cat > "${DIST_DIR}/accelvk_icd.json" <<'EOF'
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "./libvulkan_radeon.dylib",
        "api_version": "1.4.368",
        "is_portability_driver": false
    }
}
EOF

# Emit portable Mesa Vulkan Overlay explicit layer manifest
cat > "${DIST_DIR}/explicit_layer.d/VkLayer_MESA_overlay.json" <<'EOF'
{
    "file_format_version": "1.0.0",
    "layer": {
        "name": "VK_LAYER_MESA_overlay",
        "type": "GLOBAL",
        "library_path": "../libVkLayer_MESA_overlay.dylib",
        "api_version": "1.4.303",
        "implementation_version": "1",
        "description": "Mesa Overlay layer"
    }
}
EOF

cp -f "${ROOT_DIR}/LICENSE" "${DIST_DIR}/LICENSE"

cat > "${DIST_DIR}/USAGE.md" <<'EOF'
# AccelVK (macOS x86_64) — Quick Usage Guide

## Contents
- `libvulkan_radeon.dylib` — Mesa RADV + ACO Vulkan 1.4 ICD (`winsys/ioaccel` + zero-Metal `IOSurface`/`CALayer` WSI)
- `libVkLayer_MESA_overlay.dylib` & `explicit_layer.d/VkLayer_MESA_overlay.json` — Official upstream Mesa Vulkan HUD overlay layer (`VK_LAYER_MESA_overlay`, zero-Metal, zero overhead when disabled)
- `libvulkan.1.dylib` / `libvulkan.dylib` — Khronos Vulkan Loader
- `accelvk_icd.json` — Portable Vulkan ICD manifest (relative `./libvulkan_radeon.dylib`)
- `drirc.d/00-radv-defaults.conf` — Upstream Mesa RADV application/engine workarounds (auto-loaded from `<dylib_dir>/drirc.d` when `DRIRC_CONFIGDIR` is unset)
- `libzstd.1.dylib` — Bundled compression runtime (relocated to `@loader_path`)
- `LICENSE` — GNU General Public License v3.0 (`GPL-3.0-only`)

## Optional Vulkan HUD (`VK_LAYER_MESA_overlay`)
```bash
export VK_ADD_LAYER_PATH="${ACCELVK_DIR}/explicit_layer.d"
export VK_INSTANCE_LAYERS="VK_LAYER_MESA_overlay"
export VK_LAYER_MESA_OVERLAY_CONFIG="fps=1,frame_timing=1,device=0,format=0,position=top-left,fps_sampling_period=500"
```

## Native macOS Vulkan Applications
```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:/usr/lib"
./your_vulkan_app
```

## Running Windows DX12/DX11 Games via CrossOver / Wine (vkd3d-proton + DXVK)

Always work on an **isolated APFS Copy-on-Write (`cp -cR`) copy** of the CrossOver Wine runtime and an isolated prefix — **never modify `/Applications/CrossOver.app` directly**.

```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export WORK_DIR="/path/to/accelvk-wine-sandbox"
mkdir -p "${WORK_DIR}"

# 1. Clone CrossOver's Wine runtime via APFS CoW and replace MoltenVK/GPTK in the copy only
cp -cR "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver" "${WORK_DIR}/CrossOver"
rm -rf "${WORK_DIR}/CrossOver/lib/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib/wine/x86_64-unix/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib64/apple_gptk" \
       "${WORK_DIR}/CrossOver/lib/apple_gptk"
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libMoltenVK.dylib"
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libvulkan.1.dylib"

# 2. Deploy official vkd3d-proton (d3d12.dll, d3d12core.dll) & DXVK (dxgi.dll, d3d11.dll) into an isolated prefix
export WINEPREFIX="${WORK_DIR}/prefix"
export WINE_BIN="${WORK_DIR}/CrossOver/bin/wine"
"${WINE_BIN}" wineboot --init
cp -f "/path/to/vkd3d-proton/x64/d3d12.dll"     "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/vkd3d-proton/x64/d3d12core.dll" "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/dxvk/x64/dxgi.dll"              "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/dxvk/x64/d3d11.dll"             "${WINEPREFIX}/drive_c/windows/system32/"

# 3. Launch with AccelVK ICD
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:${WORK_DIR}/CrossOver/lib:/usr/lib"
export WINEDLLOVERRIDES="d3d12,d3d12core=n;dxgi,d3d11=n"
"${WINE_BIN}" "/path/to/game.exe" -dx12
```

*(Native out-of-the-box integration with the **Port86** launcher is planned for a future release.)*

## Hardware Verification Scope
- **CPU Baseline**: Prebuilt release binaries target **`x86-64-v3`** (Intel Haswell+, AVX2/FMA/BMI1/BMI2/LZCNT), which matches Apple's `x86_64h` slice and covers all Intel Macs natively supported on macOS 13+. For pre-Haswell Intel Macs running via OCLP (e.g. 2013 Mac Pro `MacPro6,1`, `MacPro5,1`), build from source with:
  ```bash
  ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader
  ```
Currently verified on real hardware with **AMD Radeon RX 6750 GRE 12GB (Navi 22)** only; other RDNA2 (Navi 21/23/24) and RDNA1 (Navi 10/12/14) models use auto-topology / generation-aware paths and await community hardware reports (`ACCELVK_INFO_LOG=1`).

## Optional Runtime Environment Variables
- `ACCELVK_GPU_INDEX=<N>`: Select AMD GPU index `N` on multi-GPU / eGPU systems.
- `ACCELVK_INFO_LOG=1`: Print probed GPU topology (`pci_id`, `CU`, `TCC`, `GB_ADDR_CONFIG`, `address32_hi`) on startup.
- `ACCELVK_NO_DMASHADERS=1`: Keep RADV shader arenas in GTT instead of Private VRAM.
- `ACCELVK_FULL_PREAMBLE_FLUSH=1`: Restore `initial_full_flush_preamble_cs` (`VS/PS/CS_PARTIAL_FLUSH`) on waited GFX submissions.
- `ACCELVK_NO_LARGE_SLAB=1`: Disable 64 MiB large VRAM/GTT slab pools (`VRAM_64_LARGE` / `GTT_WC_MED`) and restore smaller pool ceilings.
- `ACCELVK_WSI_STATS=1`: Print 1 Hz WSI presentation FPS diagnostics.
- `ACCELVK_PERF_STATS=1`: Print 2-second Winsys/WSI latency telemetry.
EOF

echo "=== Verifying Release Linkage Hygiene ==="
for bin in "${DIST_DIR}"/*.dylib; do
    [ -L "${bin}" ] && continue
    echo "--- $(basename "${bin}") ---"
    otool -L "${bin}"
    if otool -L "${bin}" | grep -qiE "Metal|MoltenVK|D3DMetal"; then
        echo "ERROR: Forbidden Metal/MoltenVK/D3DMetal linkage in ${bin}!" >&2
        exit 1
    fi
    if otool -L "${bin}" | tail -n +2 | awk '{print $1}' | grep -qE "^(/Users/|/usr/local/|/opt/homebrew/)"; then
        echo "ERROR: Non-portable host path dependency in ${bin}!" >&2
        exit 1
    fi
done

if [ ! -s "${DIST_DIR}/drirc.d/00-radv-defaults.conf" ]; then
    echo "ERROR: Missing or empty ${DIST_DIR}/drirc.d/00-radv-defaults.conf!" >&2
    exit 1
fi
if [ ! -s "${DIST_DIR}/explicit_layer.d/VkLayer_MESA_overlay.json" ]; then
    echo "ERROR: Missing or empty ${DIST_DIR}/explicit_layer.d/VkLayer_MESA_overlay.json!" >&2
    exit 1
fi

echo "ZERO_METAL_LINKAGE=PASS"
echo "RELEASE_HYGIENE=PASS"
ls -lh "${DIST_DIR}"
ls -lh "${DIST_DIR}/drirc.d"
ls -lh "${DIST_DIR}/explicit_layer.d"

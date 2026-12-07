#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# AccelVK — Self-Contained Release Packager for macOS x86_64
# Produces dist/AccelVK-macos-x86_64/ with @loader_path-relocated dylibs,
# relative-path accelvk_icd.json, GPL-3.0-only LICENSE, and usage guide.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
RADV_DYLIB="${ROOT_DIR}/build/mesa/src/amd/vulkan/libvulkan_radeon.dylib"
LOADER_DYLIB="${ROOT_DIR}/build/vulkan-loader/loader/libvulkan.1.dylib"
DIST_DIR="${ROOT_DIR}/dist/AccelVK-macos-x86_64"

if [ ! -f "${RADV_DYLIB}" ]; then
    echo "ERROR: ${RADV_DYLIB} not found. Run ./scripts/build_radv_macos.sh first." >&2
    exit 1
fi
if [ ! -f "${LOADER_DYLIB}" ]; then
    echo "ERROR: ${LOADER_DYLIB} not found. Run ./scripts/build_radv_macos.sh --with-loader first." >&2
    exit 1
fi

rm -rf "${DIST_DIR}"
mkdir -p "${DIST_DIR}"

cp -f "${RADV_DYLIB}" "${DIST_DIR}/libvulkan_radeon.dylib"
cp -f "${LOADER_DYLIB}" "${DIST_DIR}/libvulkan.1.dylib"
ln -sf "libvulkan.1.dylib" "${DIST_DIR}/libvulkan.dylib"
chmod 755 "${DIST_DIR}/libvulkan_radeon.dylib" "${DIST_DIR}/libvulkan.1.dylib"

# Relocate install_name IDs to @loader_path
install_name_tool -id "@loader_path/libvulkan_radeon.dylib" "${DIST_DIR}/libvulkan_radeon.dylib"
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

cp -f "${ROOT_DIR}/LICENSE" "${DIST_DIR}/LICENSE"

cat > "${DIST_DIR}/USAGE.md" <<'EOF'
# AccelVK (macOS x86_64) — Quick Usage Guide

## Contents
- `libvulkan_radeon.dylib` — Mesa RADV + ACO Vulkan 1.4 ICD (`winsys/ioaccel` + zero-Metal `IOSurface`/`CALayer` WSI)
- `libvulkan.1.dylib` / `libvulkan.dylib` — Khronos Vulkan Loader
- `accelvk_icd.json` — Portable Vulkan ICD manifest (relative `./libvulkan_radeon.dylib`)
- `libzstd.1.dylib` — Bundled compression runtime (relocated to `@loader_path`)
- `LICENSE` — GNU General Public License v3.0 (`GPL-3.0-only`)

## Native macOS Vulkan Applications
```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:/usr/lib"
./your_vulkan_app
```

## Windows DX12 Games via Wine + vkd3d-proton
Point Wine's `libMoltenVK.dylib` / `libvulkan.1.dylib` loader slot to `${ACCELVK_DIR}/libvulkan.1.dylib` and export:
```bash
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:/usr/lib"
```

## Optional Runtime Environment Variables
- `ACCELVK_GPU_INDEX=<N>`: Select AMD GPU index `N` on multi-GPU / eGPU systems.
- `ACCELVK_INFO_LOG=1`: Print probed GPU topology (`pci_id`, `CU`, `TCC`, `GB_ADDR_CONFIG`, `address32_hi`) on startup.
- `ACCELVK_NO_DMASHADERS=1`: Keep RADV shader arenas in GTT instead of Private VRAM.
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

echo "RELEASE_HYGIENE=PASS"
ls -lh "${DIST_DIR}"

#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# AccelVK — Reproducible Headless Mesa RADV + ACO (winsys/ioaccel) Builder for macOS x86_64
# Zero Metal.framework dependency, zero LLVM dependency.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
MESA_DIR="${ROOT_DIR}/third_party/mesa"
BUILD_DIR="${ROOT_DIR}/build/mesa"
VENV_DIR="${ROOT_DIR}/build/venv"
GLSLANG_DIR="${ROOT_DIR}/build/tools/glslang"
PATCH_FILE="${ROOT_DIR}/patches/mesa/0001-radv-macos-ioaccel-winsys.patch"

export DEVELOPER_DIR="${DEVELOPER_DIR:-/Library/Developer/CommandLineTools}"
export PATH="${VENV_DIR}/bin:${GLSLANG_DIR}/bin:/usr/local/bin:/usr/bin:/bin:${PATH}"

if [ ! -d "${MESA_DIR}/.git" ]; then
    echo "[AccelVK] Shallow-cloning upstream Mesa into ${MESA_DIR}..."
    mkdir -p "$(dirname "${MESA_DIR}")"
    git clone --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git "${MESA_DIR}"
fi

if git -C "${MESA_DIR}" apply --check "${PATCH_FILE}" 2>/dev/null; then
    echo "[AccelVK] Applying ${PATCH_FILE}..."
    git -C "${MESA_DIR}" apply "${PATCH_FILE}"
else
    echo "[AccelVK] Mesa macOS patch already applied (skipping)."
fi

echo "[AccelVK] Syncing src/winsys_ioaccel & src/wsi_macos into Mesa tree..."
mkdir -p "${MESA_DIR}/src/amd/vulkan/winsys/ioaccel" "${MESA_DIR}/src/amd/vulkan/wsi_macos"
cp "${ROOT_DIR}"/src/winsys_ioaccel/* "${MESA_DIR}/src/amd/vulkan/winsys/ioaccel/"
cp "${ROOT_DIR}"/src/wsi_macos/* "${MESA_DIR}/src/amd/vulkan/wsi_macos/"

if [ ! -f "${BUILD_DIR}/build.ninja" ]; then
    echo "[AccelVK] Configuring headless Mesa RADV + ACO via Meson..."
    meson setup "${BUILD_DIR}" "${MESA_DIR}" \
        -Dllvm=disabled \
        -Dvulkan-drivers=amd \
        -Dgallium-drivers= \
        -Dplatforms= \
        -Dglx=disabled \
        -Degl=disabled \
        -Dshared-glapi=disabled \
        -Dbuildtype=release \
        -Dwerror=false \
        -Dradv-build-id=acce1000202600000000000000003b01
fi

echo "[AccelVK] Building libvulkan_radeon.dylib..."
ninja -C "${BUILD_DIR}" src/amd/vulkan/libvulkan_radeon.dylib

echo "[AccelVK] Verifying zero Metal.framework linkage..."
otool -L "${BUILD_DIR}/src/amd/vulkan/libvulkan_radeon.dylib"
if otool -L "${BUILD_DIR}/src/amd/vulkan/libvulkan_radeon.dylib" | grep -qi Metal; then
    echo "ERROR: Unexpected Metal.framework linkage detected!" >&2
    exit 1
fi
echo "[AccelVK] Build OK: ${BUILD_DIR}/src/amd/vulkan/libvulkan_radeon.dylib"

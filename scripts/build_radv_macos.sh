#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# AccelVK — Reproducible Mesa RADV + ACO (winsys/ioaccel) & Khronos Vulkan-Loader Builder for macOS x86_64
# Zero Metal.framework dependency, zero LLVM dependency.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
MESA_DIR="${ROOT_DIR}/third_party/mesa"
VK_HEADERS_DIR="${ROOT_DIR}/third_party/Vulkan-Headers"
VK_LOADER_DIR="${ROOT_DIR}/third_party/Vulkan-Loader"
BUILD_DIR="${ROOT_DIR}/build/mesa"
VK_LOADER_BUILD="${ROOT_DIR}/build/vulkan-loader"
VK_SDK_STAGE="${ROOT_DIR}/build/vulkan-sdk"
VENV_DIR="${ROOT_DIR}/build/venv"
GLSLANG_DIR="${ROOT_DIR}/build/tools/glslang"
PATCH_DIR="${ROOT_DIR}/patches/mesa"

# Pinned upstream revisions verified with patches/mesa/*.patch (see patches/mesa/README.md)
MESA_COMMIT="${ACCELVK_MESA_COMMIT:-237a6ae3ac5b6217c9011d62b8f04e042ec51674}"
VULKAN_HEADERS_TAG="${ACCELVK_VK_HEADERS_TAG:-v1.4.370}"
VULKAN_LOADER_COMMIT="${ACCELVK_VK_LOADER_COMMIT:-bf0cf9b0c9e662d25f17bc4f00e2ffeef2944d07}"

# Target x86-64 microarchitecture baseline for macOS x86_64:
# x86-64-v3 (SSE4.2, POPCNT, AVX/AVX2, FMA, F16C, BMI1/BMI2, LZCNT, MOVBE)
# matches Apple's x86_64h slice and every Intel Mac supported on macOS 13+.
# Override with ACCELVK_MARCH=x86-64-v2 for pre-Haswell Macs (e.g. 2013 Mac Pro)
# or ACCELVK_MARCH=none to keep Apple Clang's default target.
ACCELVK_MARCH="${ACCELVK_MARCH-x86-64-v3}"

export DEVELOPER_DIR="${DEVELOPER_DIR:-/Library/Developer/CommandLineTools}"
export PATH="${VENV_DIR}/bin:${GLSLANG_DIR}/bin:/usr/local/bin:/usr/bin:/bin:${PATH}"

clone_pinned_commit() {
    local url="$1"
    local dir="$2"
    local rev="$3"
    if [ ! -d "${dir}/.git" ]; then
        echo "[AccelVK] Fetching ${url} @ ${rev} into ${dir}..."
        mkdir -p "${dir}"
        git -C "${dir}" init -q
        git -C "${dir}" remote add origin "${url}"
        git -C "${dir}" fetch --depth 1 origin "${rev}"
        git -C "${dir}" checkout -q FETCH_HEAD
    fi
}

clone_pinned_commit "https://gitlab.freedesktop.org/mesa/mesa.git" "${MESA_DIR}" "${MESA_COMMIT}"

apply_mesa_patches() {
    local patch_files=()
    local patch_file base
    while IFS= read -r patch_file; do
        patch_files+=("${patch_file}")
    done < <(LC_ALL=C find "${PATCH_DIR}" -maxdepth 1 -type f -name '*.patch' | LC_ALL=C sort)

    if [ "${#patch_files[@]}" -eq 0 ]; then
        echo "ERROR: No Mesa patches found in ${PATCH_DIR}" >&2
        exit 1
    fi

    for patch_file in "${patch_files[@]}"; do
        base="$(basename "${patch_file}")"
        if git -C "${MESA_DIR}" apply --check "${patch_file}" 2>/dev/null; then
            echo "[AccelVK] Applying Mesa patch ${base}..."
            git -C "${MESA_DIR}" apply "${patch_file}"
        elif git -C "${MESA_DIR}" apply --reverse --check "${patch_file}" 2>/dev/null; then
            echo "[AccelVK] Mesa patch already applied (skipping): ${base}"
        else
            echo "ERROR: Mesa patch conflict or partial mismatch in ${base}" >&2
            echo "       Neither forward (--check) nor reverse (--reverse --check) apply succeeded." >&2
            git -C "${MESA_DIR}" apply --check "${patch_file}" >&2 || true
            exit 1
        fi
    done
}

apply_mesa_patches

echo "[AccelVK] Syncing src/winsys_ioaccel & src/wsi_macos into Mesa tree..."
mkdir -p "${MESA_DIR}/src/amd/vulkan/winsys/ioaccel" "${MESA_DIR}/src/amd/vulkan/wsi_macos"
cp -f "${ROOT_DIR}"/src/winsys_ioaccel/*.h "${ROOT_DIR}"/src/winsys_ioaccel/*.c \
      "${MESA_DIR}/src/amd/vulkan/winsys/ioaccel/"
cp -f "${ROOT_DIR}"/src/wsi_macos/*.m "${MESA_DIR}/src/amd/vulkan/wsi_macos/"

MESON_CODEGEN_ARGS=()
case "${ACCELVK_MARCH}" in
    none|default|"")
        MESON_CODEGEN_ARGS+=("-Dc_args=[]" "-Dcpp_args=[]" "-Dobjc_args=[]")
        ;;
    *)
        MESON_CODEGEN_ARGS+=(
            "-Dc_args=-march=${ACCELVK_MARCH}"
            "-Dcpp_args=-march=${ACCELVK_MARCH}"
            "-Dobjc_args=-march=${ACCELVK_MARCH}"
        )
        ;;
esac

CODEGEN_STAMP="${BUILD_DIR}/.accelvk_codegen_opts"
CODEGEN_SIG="march=${ACCELVK_MARCH}"

if [ ! -f "${BUILD_DIR}/build.ninja" ]; then
    echo "[AccelVK] Configuring headless Mesa RADV + ACO + Vulkan Overlay via Meson (${CODEGEN_SIG})..."
    meson setup "${BUILD_DIR}" "${MESA_DIR}" \
        -Dllvm=disabled \
        -Dvulkan-drivers=amd \
        -Dvulkan-layers=overlay \
        -Dgallium-drivers= \
        -Dplatforms= \
        -Dglx=disabled \
        -Degl=disabled \
        -Dshared-glapi=disabled \
        -Dbuildtype=release \
        -Dwerror=false \
        "${MESON_CODEGEN_ARGS[@]}"
    printf '%s\n' "${CODEGEN_SIG}" > "${CODEGEN_STAMP}"
elif ! grep -q "libVkLayer_MESA_overlay.dylib" "${BUILD_DIR}/build.ninja" || \
     [ ! -f "${CODEGEN_STAMP}" ] || [ "$(cat "${CODEGEN_STAMP}")" != "${CODEGEN_SIG}" ]; then
    echo "[AccelVK] Updating Meson build configuration (${CODEGEN_SIG})..."
    meson configure "${BUILD_DIR}" -Dvulkan-layers=overlay "${MESON_CODEGEN_ARGS[@]}"
    printf '%s\n' "${CODEGEN_SIG}" > "${CODEGEN_STAMP}"
fi

echo "[AccelVK] Building libvulkan_radeon.dylib & libVkLayer_MESA_overlay.dylib..."
ninja -C "${BUILD_DIR}" \
    src/amd/vulkan/libvulkan_radeon.dylib \
    src/vulkan/overlay-layer/libVkLayer_MESA_overlay.dylib

if [ "${1:-}" = "--with-loader" ] || [ ! -f "${VK_LOADER_BUILD}/loader/libvulkan.1.dylib" ]; then
    clone_pinned_commit "https://github.com/KhronosGroup/Vulkan-Headers.git" "${VK_HEADERS_DIR}" "${VULKAN_HEADERS_TAG}"
    clone_pinned_commit "https://github.com/KhronosGroup/Vulkan-Loader.git" "${VK_LOADER_DIR}" "${VULKAN_LOADER_COMMIT}"

    if [ ! -f "${VK_SDK_STAGE}/include/vulkan/vulkan.h" ]; then
        echo "[AccelVK] Staging Vulkan-Headers (${VULKAN_HEADERS_TAG})..."
        cmake -S "${VK_HEADERS_DIR}" -B "${ROOT_DIR}/build/vulkan-headers" \
            -DCMAKE_INSTALL_PREFIX="${VK_SDK_STAGE}"
        cmake --install "${ROOT_DIR}/build/vulkan-headers"
    fi
    if [ ! -f "${VK_LOADER_BUILD}/loader/libvulkan.1.dylib" ]; then
        echo "[AccelVK] Building Khronos Vulkan-Loader (${VULKAN_LOADER_COMMIT})..."
        cmake -S "${VK_LOADER_DIR}" -B "${VK_LOADER_BUILD}" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DVULKAN_HEADERS_INSTALL_DIR="${VK_SDK_STAGE}" \
            -DBUILD_TESTS=OFF
        cmake --build "${VK_LOADER_BUILD}"
    fi
fi

echo "[AccelVK] Verifying zero Metal.framework linkage..."
for dylib in \
    "${BUILD_DIR}/src/amd/vulkan/libvulkan_radeon.dylib" \
    "${BUILD_DIR}/src/vulkan/overlay-layer/libVkLayer_MESA_overlay.dylib"; do
    otool -L "${dylib}"
    if otool -L "${dylib}" | grep -qiE "Metal|MoltenVK|D3DMetal"; then
        echo "ERROR: Unexpected Metal/MoltenVK/D3DMetal linkage detected in ${dylib}!" >&2
        exit 1
    fi
done
echo "[AccelVK] Build OK: ${BUILD_DIR}/src/amd/vulkan/libvulkan_radeon.dylib + libVkLayer_MESA_overlay.dylib"

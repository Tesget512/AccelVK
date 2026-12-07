#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# AccelVK Gate 5A — Serial Windows DX12 Conformance Runner
# Stack: d3d12.exe -> Wine (isolated) -> vkd3d-proton 3.2 -> Khronos Vulkan Loader -> AccelVK (RADV + ACO)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
WINE_TEST_DIR="${ROOT_DIR}/build/wine-test"
WINE_BIN="${WINE_TEST_DIR}/wine/bin/wine"
WINESERVER_BIN="${WINE_TEST_DIR}/wine/bin/wineserver"
D3D12_EXE="${D3D12_EXE:-/Users/tesget/Documents/GPTK_For_x86/build/suites/vkd3d-conformance/d3d12.exe}"
LOG_DIR="${ROOT_DIR}/build/gate5a-logs"
TIMEOUT_SEC="${GATE5A_TIMEOUT_SEC:-30}"

mkdir -p "${LOG_DIR}"

read_recovery_count() {
    ioreg -r -c IOAccelerator -d 1 | grep -o '"recoveryCount"=[0-9]*' | head -n 1 | cut -d= -f2
}

if [ ! -x "${WINE_BIN}" ]; then
    echo "ERROR: isolated Wine not found at ${WINE_BIN}" >&2
    exit 1
fi
if [ ! -f "${D3D12_EXE}" ]; then
    echo "ERROR: d3d12.exe not found at ${D3D12_EXE}" >&2
    exit 1
fi

TESTS=(
    "test_create_fence"
    "test_renderpass_rendering"
    "test_multisample_resolve_strongly_typed"
    "test_instance_id_dxil"
    "test_shader_sm66_is_helper_lane"
    "test_fp16_rounding_behavior_legacy"
)

if [ "$#" -gt 0 ]; then
    TESTS=("$@")
fi

OVERALL_RC=0
echo "=== AccelVK Gate 5A: Windows DX12 via vkd3d-proton -> Khronos Loader -> Mesa RADV+ACO ==="
printf "%-42s | %-6s | %-8s | %-12s | %s\n" "TEST" "STATUS" "TIME(s)" "RECOVERY" "ASSERTIONS"
printf "%s\n" "--------------------------------------------------------------------------------------------------------"

for t in "${TESTS[@]}"; do
    REC_BEFORE="$(read_recovery_count)"
    LOG_FILE="${LOG_DIR}/${t}.log"
    T0="$(python3 -c 'import time; print(time.monotonic())')"

    # Run single test with hard 30s watchdog via python subprocess timeout (no GNU timeout needed on macOS)
    set +e
    python3 - "${TIMEOUT_SEC}" "${LOG_FILE}" "${t}" \
        "${WINE_BIN}" "${D3D12_EXE}" \
        "${WINE_TEST_DIR}/home" "${WINE_TEST_DIR}/prefix" \
        "${ROOT_DIR}/accelvk_icd.json" \
        "${WINE_TEST_DIR}/wine/lib64:${ROOT_DIR}/build/vulkan-loader/loader:/usr/lib" <<'PYEOF'
import os, subprocess, sys
timeout_sec = int(sys.argv[1])
log_file, test_name, wine_bin, exe, home, prefix, icd, dyld = sys.argv[2:10]
env = os.environ.copy()
for k in ("http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"):
    env.pop(k, None)
env.update({
    "HOME": home,
    "WINEPREFIX": prefix,
    "WINEDEBUG": "-all",
    "WINEDLLOVERRIDES": "d3d12,d3d12core=n;mscoree,mshtml=",
    "VK_ICD_FILENAMES": icd,
    "VK_LOADER_DEBUG": "driver",
    "DYLD_FALLBACK_LIBRARY_PATH": dyld,
    "VKD3D_DEBUG": "info",
    "VKD3D_SHADER_CACHE_PATH": os.path.dirname(prefix),
    "VKD3D_TEST_MATCH": test_name,
})
with open(log_file, "wb") as lf:
    try:
        p = subprocess.run([wine_bin, exe], env=env, stdout=lf, stderr=subprocess.STDOUT, timeout=timeout_sec)
        sys.exit(p.returncode)
    except subprocess.TimeoutExpired:
        lf.write(f"\nTIMEOUT after {timeout_sec}s\n".encode())
        sys.exit(124)
PYEOF
    RC=$?
    set -e

    env HOME="${WINE_TEST_DIR}/home" WINEPREFIX="${WINE_TEST_DIR}/prefix" "${WINESERVER_BIN}" -k 2>/dev/null || true

    T1="$(python3 -c 'import time; print(time.monotonic())')"
    ELAPSED="$(python3 -c "print(f'{float(${T1}) - float(${T0}):.2f}')")"
    REC_AFTER="$(read_recovery_count)"

    SUMMARY="$(tr -d '\r' < "${LOG_FILE}" | grep -E 'tests executed|testsexecuted|TIMEOUT|FAILED|err:' | tail -n 1 || true)"
    STATUS="PASS"
    if [ "${RC}" -ne 0 ]; then
        STATUS="FAIL(${RC})"
        OVERALL_RC=1
    fi
    if [ "${REC_BEFORE}" != "${REC_AFTER}" ]; then
        STATUS="TRIP!"
        OVERALL_RC=2
    fi

    printf "%-42s | %-6s | %-8s | %-12s | %s\n" \
        "${t}" "${STATUS}" "${ELAPSED}" "${REC_BEFORE} -> ${REC_AFTER}" "${SUMMARY}"

    if [ "${REC_BEFORE}" != "${REC_AFTER}" ]; then
        echo "CIRCUIT BREAKER TRIPPED on ${t} (recoveryCount ${REC_BEFORE} -> ${REC_AFTER})! Halting immediately." >&2
        exit 2
    fi
done

echo "=== Gate 5A Finished (overall_rc=${OVERALL_RC}) ==="
exit "${OVERALL_RC}"

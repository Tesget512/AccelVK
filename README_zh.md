[English](README.md) | 简体中文

# AccelVK

**面向 macOS x86_64 平台 AMD 显卡的纯用户态原生 Vulkan 1.4 驱动（Mesa RADV + ACO）——零 `Metal.framework`、零第三方 Kext。**

AccelVK 通过在 macOS 系统内置的 `IOAccelerator` 用户态接口上以 Clean-Room 方式实现 Mesa `winsys/ioaccel` 后端，并搭配零拷贝 GPU 直出 `IOSurface` + `CALayer` WSI，使上游 **Mesa RADV + ACO** 直接运行于 macOS x86_64——彻底绕开 `Metal.framework`、`MoltenVK` 与 `D3DMetal`，且完全不修改系统原生内核驱动（`AMDRadeonX6000.kext`）。

---

## 架构概览

```
Vulkan 1.4 应用 / Windows DX12 游戏（Wine + vkd3d-proton 3.2）
                          │
                          ▼
            Khronos Vulkan-Loader（libvulkan.1.dylib）
                          │
                          ▼
       AccelVK ICD（libvulkan_radeon.dylib — Mesa RADV + ACO）
         ├── src/winsys_ioaccel/   （PM4 / SDMA / 15 池分层 Slab / MTLEvent Timeline）
         └── src/wsi_macos/        （零拷贝 IOSurface + 持久化 CALayer + maintenance1/present_wait）
                          │
                          ▼  （PrivateFramework IOAccelerator — 零 Metal.framework）
               macOS AMDRadeonX6000.kext（系统原版内核驱动）
                          │
                          ▼
                  AMD RDNA2 / RDNA1 硬件
```

完整架构与内核交互契约（`IOAccelerator` ABI、15 池分层 BO Slab 子分配器、`IOAccelResourceGroup` 活跃驻留契约、原生 64 位 `IOAccelMTLEvent` 时间轴信号量与 CPU-only `VkFence`、共享环 GFX 状态恢复后导与零拷贝 WSI）请参阅 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) 与 [docs/GATE3A_WINSYS_ABI.md](docs/GATE3A_WINSYS_ABI.md)。

---

## GPU 支持矩阵（GPU Support Matrix）

| 架构家族 | macOS 内核驱动 | 目标核心 / 代表型号 | 实机硬件验证状态 |
|---|---|---|---|
| **RDNA2 (GFX10.3)** | `AMDRadeonX6000.kext` | **Navi 22** — AMD Radeon **RX 6750 GRE 12GB**（RX 6700 / 6700 XT / 6750 XT 系列） | **已完成真机验收**（RX 6750 GRE 12GB） |
| **RDNA2 (GFX10.3)** | `AMDRadeonX6000.kext` | **Navi 21**（RX 6800 / 6800 XT / 6900 XT / W6800）、**Navi 23**（RX 6600 / 6650 XT / W6600）、**Navi 24**（RX 6400 / 6500 XT / W6400） | **未经真机验证**（已实现自动拓扑探测与 8-SA `cu_masks`） |
| **RDNA1 (GFX10.1)** | `AMDRadeonX6000.kext` | **Navi 10**（RX 5700 / 5700 XT / W5700）、**Navi 12**（Pro 5600M）、**Navi 14**（RX 5500 XT / 5300） | **未经真机验证**（已实现 PCI 查表与 GFX10.1 恢复 IB） |
| **Vega (GFX9)** | `AMDRadeonX5000.kext` | Vega 10 / Vega 20 | **路线图实验桩**（`kBackendX5000Stub`，待实机 ABI 逆向审计） |
| **Polaris (GFX8)** | `AMDRadeonX4000.kext` | Polaris 10 / 11 / 12 | **路线图实验桩**（`kBackendX4000Stub`，待实机 ABI 逆向审计） |

> **实测硬件范围说明**：截至目前，项目**仅在 AMD Radeon RX 6750 GRE 12GB（Navi 22）上完成过真实硬件测试与完整验收**。其余 RDNA2（Navi 21 / 23 / 24）与 RDNA1（Navi 10 / 12 / 14）型号均基于自动拓扑探测与分代代码支持，**尚未经过真机验证**。欢迎社区持有对应显卡的开发者进行真机测试，并附带 `ACCELVK_INFO_LOG=1` 启动日志提交 Issue 反馈。

支持多卡及 eGPU 环境的 IORegistry 自动枚举，并可通过 `ACCELVK_GPU_INDEX=<N>` 指定目标显卡。

---

## 实测兼容性与基准数据（RX 6750 GRE 12GB，macOS x86_64）

测试平台：Intel Core i5-13490F、16 GB RAM、AMD Radeon RX 6750 GRE 12GB（`CHIP_NAVI22`、PCIe Gen4 x16、256 MB Small BAR）、macOS `26.7.2`（Build `25G332`）、`vkd3d-proton 3.2`，经 `otool -L` 校验零 `Metal.framework` 链接，全程 **`recoveryCount: 0 -> 0`**。

| 测试项目 | 实测结果 | 说明 |
|---|---|---|
| **vkd3d-proton DX12 一致性套件（Gate 5A 6/6）** | **6/6 全部通过（0 失败）** | 累计 `16,777,926` 条断言（覆盖 Fence、RenderPass、MSAA Resolve、InstanceID DXIL、SM 6.6 HelperLane、FP16 舍入） |
| **DX12 `hello_triangle.exe`（120 / 10,000 帧）** | **1,687.9 / 2,090.3 fps** | 零拷贝 `IOSurface` WSI + `VK_KHR_present_wait`（实证 `Ensure maximum latency of 3 frames with KHR_present_wait`） |
| **《黑神话：悟空》性能测试工具（完整 2 分钟 3D）** | **平均 42 FPS**（最高 83 / 最低 14 / 95% 帧率 34 FPS） | `2048×1152` 高画质、FSR 93、开启帧生成、DX12、DCC 开启、`dmashaders` 私有显存开启，桌面 UI 零色块，`recoveryCount: 0 -> 0` |
| **原生硬件光追（Vulkan RT & DXR 1.1）** | **GFX10.3+ 默认开启** | macOS GFX10.3+（RDNA 2）默认启用原生硬件 BVH 指令（`image_bvh64_intersect_ray`），支持 Vulkan RT（`VK_KHR_ray_query` / `VK_KHR_ray_tracing_pipeline`）与 DXR 1.1（vkd3d-proton `RaytracingTier 1.1`）；实测覆盖 Compute、Fragment 阶段及 GravityMark Vulkan/D3D12 RT（`720p 50k` / `1080p 200k`），`recoveryCount: 0 -> 0` |

**近期关键 WSI 与编译器修复**：
- **无闪烁 WSI（`maintenance1` + 持久化 `CALayer`）**：实现 `VK_KHR/EXT_surface_maintenance1` 与 `VK_KHR/EXT_swapchain_maintenance1`，并在 Swapchain 重建间维持持久化单 Surface `CALayer`，支持 `FIFO`/`IMMEDIATE` 原地切换并消除重建黑闪。
- **ACO `FLAT_SCR_HI` 下半区 GPUVA 修复**：修正 macOS 下 ACO `hw_init_scratch()` 的 `FLAT_SCR_HI` 加数，在清除 `SWIZZLE_ENABLE` 的同时保持高 16 位为 `0` 以匹配 macOS 下半区规范 GPUVA（`< 1 TiB`）。

---

## 从源码编译

### 环境依赖
- macOS x86_64（预编译发布包默认要求 Haswell+ / `x86-64-v3`，覆盖全部 macOS 13+ 原生支持 Intel Mac）与 Xcode Command Line Tools（`DEVELOPER_DIR=/Library/Developer/CommandLineTools`）
- `meson`、`ninja`、`cmake`、`python3`（含 `mako`、`pyyaml`）、`glslangValidator`、`zstd`、`pkg-config`

### 一键编译与打包
```bash
# 1. 拉取锁定的上游 Mesa (237a6ae) 与 Khronos Vulkan-Loader，打上 macOS 补丁并编译
#    （默认启用 -march=x86-64-v3，适配 Haswell 及更新架构 CPU）
./scripts/build_radv_macos.sh --with-loader

# 可选：面向通过 OCLP 运行的前 Haswell 老 Intel Mac（如 2013 Mac Pro），可覆盖目标指令集：
# ACCELVK_MARCH=x86-64-v2 ./scripts/build_radv_macos.sh --with-loader
# （或使用 ACCELVK_MARCH=none 保持 Apple Clang 默认目标）

# 2. 打包自包含 Release 目录 dist/AccelVK-macos-x86_64/（@loader_path 重定位，零 Metal 与本机路径依赖）
./scripts/package_release.sh
# 或通过 Make：
make radv && make release
```

---

## 运行原生 macOS Vulkan 应用

```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:/usr/lib"
./your_vulkan_app
```

---

## 通过 CrossOver / Wine 运行 Windows DX12/DX11 游戏

在 macOS 上通过 `vkd3d-proton` + `DXVK` 搭配 AccelVK 运行 Windows DX12/DX11 游戏时，请始终在**隔离的 APFS 写时复制（`cp -cR`）副本**与独立 Wine Prefix 中操作，**切勿直接修改原 `/Applications/CrossOver.app`**。

### 1. 创建隔离 CrossOver Wine 运行器副本并接入 AccelVK Vulkan Loader
```bash
export ACCELVK_DIR="/path/to/AccelVK-macos-x86_64"
export WORK_DIR="/path/to/accelvk-wine-sandbox"
mkdir -p "${WORK_DIR}"

# 使用 APFS CoW 复制 CrossOver Wine 运行器（零改动原 /Applications/CrossOver.app）
cp -cR "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver" "${WORK_DIR}/CrossOver"

# 仅在隔离副本中移除 MoltenVK 与 Apple GPTK / D3DMetal 组件
rm -rf "${WORK_DIR}/CrossOver/lib/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib/wine/x86_64-unix/libMoltenVK"*.dylib \
       "${WORK_DIR}/CrossOver/lib64/apple_gptk" \
       "${WORK_DIR}/CrossOver/lib/apple_gptk"

# 将隔离副本中的 libMoltenVK.dylib / libvulkan.1.dylib 软链至 AccelVK 的 Khronos Loader
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libMoltenVK.dylib"
ln -sf "${ACCELVK_DIR}/libvulkan.1.dylib" "${WORK_DIR}/CrossOver/lib/libvulkan.1.dylib"
```

*（注：若所用 Wine 引擎将动态库放在 `frameworks/` 目录下，则移除该隔离副本中的 `frameworks/libMoltenVK*.dylib`、`frameworks/libD3DMetal.dylib`、`frameworks/libd3dshared.dylib`，并将 `frameworks/libMoltenVK.dylib` 与 `frameworks/libvulkan.1.dylib` 软链至 `${ACCELVK_DIR}/libvulkan.1.dylib`。）*

### 2. 在独立 Prefix 中部署官方 `vkd3d-proton` 与 `DXVK`
```bash
export WINEPREFIX="${WORK_DIR}/prefix"
export WINE_BIN="${WORK_DIR}/CrossOver/bin/wine"

# 初始化独立 Prefix（或使用 cp -cR 复制已有容器）
"${WINE_BIN}" wineboot --init

# 如隔离容器内残留 GPTK 的 winemetal 垫片则一并移除
rm -f "${WINEPREFIX}/drive_c/windows/system32/winemetal"*.dll \
      "${WINEPREFIX}/drive_c/windows/syswow64/winemetal"*.dll

# 部署官方上游 vkd3d-proton（DirectX 12 -> Vulkan）
cp -f "/path/to/vkd3d-proton/x64/d3d12.dll"     "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/vkd3d-proton/x64/d3d12core.dll" "${WINEPREFIX}/drive_c/windows/system32/"
cp -f "/path/to/vkd3d-proton/x86/d3d12.dll"     "${WINEPREFIX}/drive_c/windows/syswow64/"
cp -f "/path/to/vkd3d-proton/x86/d3d12core.dll" "${WINEPREFIX}/drive_c/windows/syswow64/"

# 部署官方上游 DXVK（DXGI + DirectX 11/10/9 -> Vulkan）
for dll in dxgi.dll d3d11.dll d3d10core.dll d3d9.dll; do
    cp -f "/path/to/dxvk/x64/${dll}" "${WINEPREFIX}/drive_c/windows/system32/"
    cp -f "/path/to/dxvk/x32/${dll}" "${WINEPREFIX}/drive_c/windows/syswow64/"
done
```

### 3. 启动游戏
```bash
export VK_ICD_FILENAMES="${ACCELVK_DIR}/accelvk_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="${ACCELVK_DIR}:${WORK_DIR}/CrossOver/lib:/usr/lib"
export WINEDLLOVERRIDES="d3d12,d3d12core=n;dxgi,d3d11=n"

# 可选：启动时打印探测到的显卡硬件拓扑信息
export ACCELVK_INFO_LOG=1

"${WINE_BIN}" "/path/to/game.exe" -dx12
```

> **后续计划**：本项目计划后续原生集成至 **Port86** 启动器，无需手动配置 Wine 与 DLL 即可提供开箱即用体验。

---

## 运行时环境变量

| 变量名 | 默认值 | 说明 |
|---|---|---|
| `ACCELVK_GPU_INDEX` | 未设置（枚举全部） | 在多卡 / eGPU 系统中仅暴露索引为 `N`（`0, 1, ...`）的 AMD 显卡 |
| `ACCELVK_INFO_LOG` | `0` | 设为 `1` 在启动时打印探测到的 PCI ID、架构代际、CU/TCC/RB 拓扑、`GB_ADDR_CONFIG` 与 `address32_hi` |
| `ACCELVK_NO_DMASHADERS` | `0` | 设为 `1` 将 RADV 着色器缓冲区保留在 GTT 而非私有 VRAM（macOS 默认开启私有 VRAM） |
| `ACCELVK_FULL_PREAMBLE_FLUSH` | `0` | 设为 `1` 在含等待的 GFX 提交上恢复 `initial_full_flush_preamble_cs`（保留 `VS/PS/CS_PARTIAL_FLUSH`） |
| `ACCELVK_NO_LARGE_SLAB` | `0` | 设为 `1` 关闭 64 MiB 大尺寸 VRAM/GTT Slab 池（`VRAM_64_LARGE` / `GTT_WC_MED`），回退至较小池上限 |
| `ACCELVK_DISABLE_RT` | `0` | 设为 `1` 关闭 macOS Vulkan 光追扩展（GFX10.3+ 原生硬件光追默认开启） |
| `ACCELVK_SW_RT` | `0` | 设为 `1`（或设置 `RADV_EXPERIMENTAL=emulate_rt`）回退至软件 BVH 遍历，替代硬件 `image_bvh64_intersect_ray` |
| `ACCELVK_WSI_STATS` | `0` | 设为 `1` 输出 1 Hz WSI 呈现帧率与 Swapchain 生命周期统计 |
| `ACCELVK_PERF_STATS` | `0` | 设为 `1` 输出每 2 秒 Winsys（`submits/s`、`empty_submits/s`、`avg_rsrc`、`cq_submit_ms`）与 WSI 延迟遥测 |
| `ACCELVK_WSI_DUMP_DIR` | 未设置 | 可选无损 BGRA 原始帧导出目录（配合 `ACCELVK_WSI_DUMP_COUNT`、`ACCELVK_WSI_DUMP_STRIDE`、`ACCELVK_WSI_DUMP_TRIGGER`） |

---

## 开源协议与 Clean-Room 合规声明

- **全部自研代码（`src/`、`probes/`、`scripts/`、`Makefile`）**：严格采用 **GNU General Public License v3.0 only（`GPL-3.0-only`）** 开源，详见 [LICENSE](LICENSE)。
- **上游 Mesa 分层补丁序列（`patches/mesa/0001-*.patch` – `0008-*.patch`，详见 [patches/mesa/README.md](patches/mesa/README.md)）**：沿用上游 Mesa 的 **MIT** 协议（与 GPL-3.0 单向兼容）；编译产出的完整动态库（`libvulkan_radeon.dylib`）整体按 **`GPL-3.0-only`** 分发。
- **Clean-Room 互操作性规范**：本仓库所有代码均严格基于公开 AMD ISA/PM4 手册、MIT 许可上游 Mesa 与客观 ABI 互操作事实独立实现，不包含任何 Apple 闭源反编译代码或受限许可证第三方代码，且绝不修改 macOS 系统文件、内核扩展、SIP 或权限签名机制，详见 [AGENTS.md](AGENTS.md)。

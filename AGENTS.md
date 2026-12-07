# AccelVK Agent & Engineering Guidelines (`AGENTS.md`)

本文件定义 `AccelVK` 仓库的工程红线与协作规范，适用于所有人类贡献者与自动化编码 Agent。

## 1. 互操作性分析与合规边界

1. **允许只读逆向与 ABI 分析**：为完成纯用户态互操作开发，允许对 macOS 系统自带 AMD 驱动与私有框架（`IOAccelerator`、`AMDRadeonX6000*`、`AMDRadeonX5000*`、`AMDRadeonX4000*`、`MTLCompilerService` 等）执行**只读反汇编与行为分析**，用于确认 IOKit UserClient selector、结构体尺寸/偏移、GPUVA 分配规则、PM4/SDMA 硬件命令包格式及共享环持久化寄存器默认值。
2. **源码与文档交付边界**：本仓库仅存放 Clean-Room 独立实现的自研代码与客观接口规格文档，**不直接提交闭源原始二进制镜像或大段反汇编转储**，亦**不复制不兼容或受限许可证的第三方项目代码**；硬件与编译器实现应基于公开文档（AMD ISA/PM4 手册）、上游 MIT 许可 Mesa 或独立编写。
3. **协议分工**：
   - 本仓库自研代码（`src/`、`probes/`、`scripts/`、`Makefile`）统一采用 **`GPL-3.0-only`**（见根目录 `LICENSE`）；
   - `patches/mesa/` 下的上游 Mesa 补丁沿用上游 **`MIT`** 许可；成品动态库整体按 `GPL-3.0-only` 分发。
4. **不绕过系统安全机制**：不开发或记录绕过 SIP、Entitlement 校验、代码签名或内核安全防线的手段；遇到私有 Entitlement 边界时仅作客观记录。

## 2. 系统完整性与隔离边界

1. **免 Kext、纯用户态原则**：严禁修改 `/System`、`/Library/Extensions`、任何系统 `.kext`、dyld shared cache 或内核集合；本项目始终通过用户态 `IOAccelerator` 接口复用系统原生驱动。
2. **严格作用域隔离**：仅修改本仓库内文件，**严禁触碰仓库外目录或已安装的系统/第三方应用包**（例如 `/Applications/CrossOver.app` 与用户日常 Wine 容器）；集成或游戏测试必须在独立隔离副本（如 APFS `cp -cR` 沙盒目录）中进行并在完成后彻底清理。
3. **零 `Metal.framework` 依赖**：`libvulkan_radeon.dylib` 必须保持纯 `IOAccelerator` + `IOSurface` + `QuartzCore` 路径，构建与发布打包前须经 `otool -L` 确认无 `Metal` / `MoltenVK` / `D3DMetal` 链接。
4. **Git 卫生**：未经明确授权不执行 `git push`；临时测试目录、反汇编中间产物、运行日志及原始帧转储不得提交进 Git 仓库。

## 3. 主机 GPU 安全熔断规则（硬件实验与回归）

向真实 GPU 提交实验性命令缓冲或执行 3D 回归测试时，必须严格遵守主机保护策略：

1. **全程监控 `recoveryCount`**：每次硬件提交或压测前后（以及长跑期间），必须读取 `IOAccelerator` 的 GPU 复位计数（如 `ioreg -r -c IOAccelerator -d 1 | grep -o '"recoveryCount"=[0-9]*'`）。
2. **单次熔断（Single-Strike Circuit Breaker）**：若 `recoveryCount` 发生任意递增、出现 GPU watchdog reset / hang、或系统生成 `.gpuRestart` 报告，**立即中止后续 GPU 提交**，保留诊断报告与现场日志进行根因分析，严禁盲目重试导致 WindowServer 假死或内核恐慌（Kernel Panic）。
3. **渐进式验证**：新硬件代际（如 RDNA1 / Vega / Polaris）或新底层原语必须遵循最小化渐进验证——从只读探测与单缓冲 `PKT3_WRITE_DATA` 写回起步，再依次推进内存屏障、事件同步、Compute Dispatch 与 3D 渲染。

## 4. 宿主构建约定

1. **工具链**：在 macOS x86_64 上编译宿主探针、Mesa RADV 与 Vulkan Loader 时，显式指定 Xcode Command Line Tools：
   ```bash
   export DEVELOPER_DIR=/Library/Developer/CommandLineTools
   ```
2. **构建与打包入口**：
   - 构建 RADV + ACO 与 Vulkan Loader：`./scripts/build_radv_macos.sh --with-loader`（或 `make radv`）
   - 打包自包含可移植产物：`./scripts/package_release.sh`（或 `make release`，自动校验 `@loader_path` 重定位与零 Metal/宿主路径残留）

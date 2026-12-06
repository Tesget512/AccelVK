# AccelVK

`AccelVK` 是一个探索性底层图形驱动工程项目，旨在研究并评估在 **x86_64 macOS** 平台上基于系统私有 `IOAccelerator` ABI，直接面向 **AMD RDNA1/2（及 GCN）** 显卡实现纯用户态原生 Vulkan（Mesa `RADV` + `ACO`）驱动的真实工程可行性与边界。

## 项目定位

- **核心路线（路线 1：`IOAccel → Mesa RADV`）**：复用 macOS 现有 `AMDRadeonX6000.kext` 负责硬件初始化、显示输出、电源与内存管理，在纯用户态通过 `IOAccelerator` IOKit 接口直接提交 RDNA2 PM4 命令包，绕开 Metal 3 功能缺口，构建原生 Vulkan 1.3 栈。
- **对照评估（路线 2：用户态扩展 Metal 3）**：同步审计 `AMDRadeonX6000MTLDriver` 与 `MTLCompilerService` 内部实现边界，判定用户态补丁/隐藏开关是否具备实用价值。

## 当前阶段

- **Gate 0（纯只读静态逆向可行性审计）**：已完成立项初始化，正在执行只读逆向取证与 Go/No-Go 判决，详见 [docs/GATE0_FEASIBILITY_AUDIT.md](docs/GATE0_FEASIBILITY_AUDIT.md)。

## 行为红线与工程规范

本项目严格遵守 Clean-Room 互操作性逆向规范与主机 GPU 安全熔断规则，所有贡献与自动化代理必须遵守 [AGENTS.md](AGENTS.md)。

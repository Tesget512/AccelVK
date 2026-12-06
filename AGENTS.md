# AccelVK Agent & Engineering Rules (AGENTS.md)

本文件规定 `AccelVK` 仓库的**永久性工程红线**，适用于所有人类协作者与自动化 Agent。

## 1. Clean-Room 互操作性逆向规范

1. **仅记录客观互操作接口事实**：允许记录二进制路径、导出符号名、IOKit UserClient 类型与 external method selector 编号、结构体大小与字段布局特征、内部环境变量/开关名、硬件命令包格式（如标准 AMD PM4 Type-3 opcode）与可行性边界结论。
2. **严禁复制闭源反编译代码**：绝对不得将 Apple 闭源驱动（`IOAccelerator`、`AMDRadeonX6000MTLDriver`、`AMDRadeonX6000.kext`、`MTLCompilerService` 等）的反编译伪代码或大段反汇编源码复制到本仓库代码或文档中。
3. **严禁引入受限许可证代码**：绝对不得复制任何不兼容或受限许可证项目代码（例如 `NootRX` 的 ChefKiss Open Knowledge License 代码）；所有代码必须基于公开文档（AMD ISA/PM4 手册、Mesa MIT 许可代码）或 Clean-Room 独立实现。
4. **严禁绕过系统安全机制**：不得开发或记录任何绕过 SIP、Entitlement 校验、代码签名或内核安全防线的利用方式；若某接口受私有 Entitlement 限制，仅客观记录为可行性边界。

## 2. 系统完整性红线

1. **禁止修改任何系统文件与内核扩展**：严禁改动 `/System`、`/Library/Extensions`、任何 `.kext`、dyld shared cache 或内核集合；本项目始终遵循免 Kext、纯用户态互操作原则。
2. **禁止跨项目越界修改**：严禁修改同级项目（`GPTK_For_x86`、`Port86`、`engine/mullion` 等）中的任何文件。
3. **禁止在未获明确授权时推送远端**：所有改动仅提交到本地 Git 仓库，保持工作树洁净。

## 3. 主机 GPU 安全熔断规则（Gate 1+ 硬件实验适用）

> **Gate 0 阶段**：100% 纯只读静态调研，**严禁向 GPU 提交任何实验性命令缓冲**（零 GPU 风险）。

进入 Gate 1 及后续硬件探针阶段后，必须严格遵守以下主机保护策略：
1. **监控 `recoveryCount`**：每次提交自定义 GPU 命令缓冲前后，必须读取 `IOAccelerator` 的 GPU 恢复计数器（如 `ioreg -l -c IOAccelerator | grep -i recoveryCount` 或 `PerformanceStatistics` 中的复位计数）。
2. **单次熔断（Single-Strike Circuit Breaker）**：若 `recoveryCount` 发生任意递增、驱动发生 watchdog reset / GPU hang、或系统日志出现 `AMDRadeonX6000` 异常重启，**立即停止一切 GPU 提交实验**，保存故障上下文并回退分析，严禁盲目重试导致 WindowServer 崩溃或内核恐慌（Kernel Panic）。
3. **最小化渐进验证**：从最安全、无副作用的命令开始（例如仅对单一受控映射缓冲区执行 `PKT3_WRITE_DATA` 写入已知魔数），逐步验证内存屏障、事件同步与 Compute Dispatch。

## 4. 宿主构建与网络环境约定

1. **宿主工具链**：编译宿主 C/C++ 工具或探针时，显式使用 Command Line Tools：
   ```bash
   export DEVELOPER_DIR=/Library/Developer/CommandLineTools
   ```
2. **代理配置**：需要访问外部网络（如拉取 Mesa/LLVM 参考或依赖）时，使用本地 Clash 代理：
   ```bash
   export http_proxy=http://127.0.0.1:7890
   export https_proxy=http://127.0.0.1:7890
   export all_proxy=socks5://127.0.0.1:7890
   ```
3. **临时文件隔离**：所有逆向提取的临时 Mach-O 镜像、反汇编中间产物与脚本必须放在仓库外临时目录或被 `.gitignore` 忽略的路径中，绝不提交进 Git 仓库。
4. **审阅源码与证据包输出**：每次完成任务并完成本地 Git 提交后，自动以 `git archive --prefix=AccelVK/ -o build/AccelVK-src.zip HEAD` 为基础生成审阅包（放在 `build/` 下，严禁打包编译产物 `build/` 整体或 `third_party/`），并将本轮任务相关的**关键日志文件（如 `vkd3d`/`radv`/运行日志及 `.gpuRestart` 故障报告）与有用视觉证据（全分辨率代表截图 `.png`、实测录屏 `.mov`）**一并整合进压缩包内的 `AccelVK/review_evidence/` 目录中（注意控制整包体积在 10 MB 以内便于下载审阅，原始证据不污染 Git 历史），在最终回复中提供该包链接。

# AccelVK Gate 0 可行性审计与 Go/No-Go 判决报告

> **审计性质**：100% 纯只读静态逆向互操作性取证（零系统修改、零 GPU 提交、严格遵守 `AGENTS.md` Clean-Room 规范）  
> **审计日期**：2026-12-06  
> **目标主机**：x86_64 黑苹果（macOS `26.7.2` Build `25G332` / Darwin `25.6.0`，Intel Core i5-13490F + AMD Radeon RX 6750 GRE，`NootRX 1.0.0` + `AMDRadeonX6000.kext`，无 T2 芯片）

---

## 0. 执行摘要与 Gate 0 最终判决

| 探索路线 | 最终判决 | 核心铁证摘要 |
|---|---|---|
| **路线 1（`AccelVK` 核心方向：`IOAccel → Mesa RADV`）** | **明确 GO**（高置信度） | 1. **无私有 Entitlement 门槛**：`IOAcceleratorFamily2.kext` 与 `AMDRadeonX6000.kext` 全部 5 处 Entitlement/特权检查均不拦截 `IOAccelDevice (type=5)`、`IOAccelShared (type=6)`、`IOAccelCommandQueue (type=8)`、资源创建或命令提交；**本机黑苹果与白苹果 SIP-ON 免 Kext 均可行**。<br>2. **原生 RDNA2 PM4 / SDMA v5**：`AMDRadeonX6000MTLDriver` 用户态直接向普通 `IOAccelResource` 写入标准原始 RDNA2 PM4 Type-3 数据包（已实证 11 种核心 opcode）与 SDMA v5 数据包；Apple Sideband 仅承担极轻量的内核控制令牌（最小提交仅需 `0x10000` 选环 + `0x10001` 提交 IB 两条）。<br>3. **内核零 PM4 过滤、零地址重定位**：`AMDRadeonX6000.kext` **不扫描/不过滤**用户态 PM4 opcode 或寄存器，也不改写命令缓冲字节；仅校验 IB 所属 `resource_id` 边界后直接以 `PKT3_INDIRECT_BUFFER` (`0xC0023F00`) 送入 GFX / Compute(ACE) / SDMA 硬件环。<br>4. **固定 64 位 GPU 虚拟地址**：`IOAccelResourceCreate` 直接在返回结构体 `+0x00` 给出固定 `gpu_virtual_address`，用户态直接写入 PM4 数据包；`IOAccelResourceList` 仅用于驻留与生命周期追踪。 |
| **路线 2（用户态 Patch / 扩展 `AMDRadeonX6000MTLDriver` & `MTLCompilerService`）** | **明确 NO-GO** | 1. **核心缺口为纯空桩 / 彻底缺失**：`MTLResidencySet`（`allocResidencySet` 返回 `nil`、`useResidencySet:`/`addResidencySet:` 抛出 `doesNotRecognizeSelector:`）、`supportsPlacementSparse`（空桩/AGX 门控）、Render 阶段 RT/函数指针表（Render Encoder 与 Render PSO 根本无 `VisibleFunctionTable` / `IntersectionFunctionTable` 方法）均**不存在隐藏实现**。<br>2. **无痛点缓解旋钮**：不存在任何缓解 `ComputeParts` / GPU watchdog 超时、驻留开销或安全控制 `simd_is_helper_thread`/WQM 的实用环境变量。<br>3. **编译器能力被上层截断**：尽管 `libSC.dylib` 与 `libAMDIL902.dylib` 底层实际具备 RDNA2 Wave64（仅能通过 `AMDMTL_COMPUTESHADER_FORCEWAVESIZE=64` 全局强开，无法按 PSO 粒度控制）与完整 64 位整数原子 `global_atomic_{u,s}{max,min}_x2[_return]`，但 MSL 头文件 `metal_atomic` 与 `Metal.framework`（硬门控 `isAGX && Apple8`）将其彻底封死。用户态打补丁收益极低且极脆，**应立即止损并集中资源推进路线 1**。 |

---

## 1. 审计环境与被测二进制清单

### 1.1 主机实时状态（只读 `ioreg` / `csrutil` / `kextstat`）
- **操作系统**：macOS `26.7.2` (`Build 25G332`, `xnu-12377.161.15.701.48~2/RELEASE_X86_64`)。
- **SIP 状态 (`csrutil status`)**：Custom Configuration（`Kext Signing`、`Filesystem Protections`、`Apple Internal` disabled；`Debugging`、`DTrace`、`NVRAM`、`BaseSystem Verification` enabled）。
- **已加载三方 GPU Kext (`kextstat`)**：`as.vit9696.Lilu` (1.7.3)、`org.ChefKiss.NootRX` (1.0.0)、`com.dhinakg.AMFIPass` (1.4.1)、`aluveitie.RadeonSensor` (0.3.3)。
- **活跃 IORegistry 加速器节点 (`ioreg -r -c IOAccelerator -d 1`)**：
  - `IOClass = "AMDRadeonX6000_AMDNavi23GraphicsAccelerator"`（`id 0x1000006e1`，`IOAccelRevision = 2`，`AccelCaps = 15`，PCI `1002:73df`）
  - `MetalPluginName = "AMDRadeonX6000MTLDriver"`，`MetalPluginClassName = "AMDMTLGFX10Device"`

### 1.2 被测二进制路径与版本
| 二进制组件 | 实际来源路径（磁盘 vs `dyld_shared_cache_x86_64h`） | 版本 | 体积 |
|---|---|---|---|
| `IOAccelerator` | dyld cache: `/System/Library/PrivateFrameworks/IOAccelerator.framework/Versions/A/IOAccelerator` | `487.4.4` | 77 KB |
| `Metal` | dyld cache: `/System/Library/Frameworks/Metal.framework/Versions/A/Metal` | `373.7.1` | 5.5 MB |
| `AMDRadeonX6000MTLDriver` | dyld cache: `/System/Library/Extensions/AMDRadeonX6000MTLDriver.bundle/Contents/MacOS/AMDRadeonX6000MTLDriver` | `7.1.11` | 7.4 MB |
| `AMDRadeonX6000Shared` | dyld cache: `/System/Library/Extensions/AMDRadeonX6000Shared.bundle/Contents/MacOS/AMDRadeonX6000Shared` | `7.1.11` | 204 KB |
| `libSC.dylib` | dyld cache: `/System/Library/Extensions/AMDShared.bundle/Contents/PlugIns/libSC.dylib` | `7.1.11` | 25 MB |
| `libAMDIL902.dylib` | dyld cache: `/System/Library/Extensions/AMDShared.bundle/Contents/PlugIns/libAMDIL902.dylib` | `7.1.11` | dyld cache |
| `ATIRadeonX6000SCLib.dylib` | dyld cache: `/System/Library/Extensions/AMDRadeonX6000GLDriver.bundle/Contents/MacOS/ATIRadeonX6000SCLib.dylib` | `7.1.11` | 395 KB |
| `MTLCompiler` | dyld cache: `/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32024/MTLCompiler` | `373.7.1` | 1.1 MB |
| `MTLCompilerService` | 磁盘: `/System/Library/Frameworks/Metal.framework/Versions/A/XPCServices/MTLCompilerService.xpc/Contents/MacOS/MTLCompilerService` | `373.7.1` | 239 KB |
| `IOAcceleratorFamily2.kext` | 磁盘: `/System/Library/Extensions/IOAcceleratorFamily2.kext/Contents/MacOS/IOAcceleratorFamily2` | `487.4.4` | 1.26 MB |
| `AMDRadeonX6000.kext` | 磁盘: `/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000` | `7.1.8` / `7.0.1` | 2.38 MB |

---

## 2. 路线 1 深度取证：`IOAccelerator` ABI、权限边界、PM4 实证与内核校验

### 2.1 `IOAccelerator` 核心用户态入口与 IOKit Selector 映射

以下表项经 `IOAccelerator` 反汇编与 `IOAcceleratorFamily2.kext` / `AMDRadeonX6000.kext` 外部方法表双向交叉核实：

| 用户态 API (`IOAccelerator`) | 虚拟地址 | `IOServiceOpen` `type` | 底层 IOKit 调用与 Selector | 输入 (Scalar / Struct) | 输出 (Scalar / Struct) | 关键行为铁证 |
|---|---|---|---|---|---|---|
| `IOAccelDeviceCreate` | `0x7ff80f46e21a` | `5` | 尾调用 `IOAccelDeviceCreateWithAPIProperty(svc, NULL)` | — | — | `xorl %esi, %esi; jmp` |
| `IOAccelDeviceCreateWithAPIProperty` | `0x7ff80f46bf60` | **`5`** (`0x7ff80f46bf96`) | 1. sel `9` (`set_api_property`, 可选)<br>2. sel `2` (`get_event_machine`)<br>3. sel `0` (`get_config`)<br>4. sel `7` (`get_device_info`) | `0`/`16 B`<br>`0`/`0`<br>`0`/`0`<br>`0`/`0` | `0`/`0`<br>`0`/`600 B` (`0x258`)<br>`0`/`64 B` (`0x40`)<br>`0`/`24 B` (`0x18`) | 分配 `0x2a0` 字节对象；sel `2` 返回共享时间/事件戳映射及 `resource_private_size`（存入 `dev+0x3c`）；sel `0` 缓存配置至 `dev+0x270..0x2af`。 |
| `IOAccelSharedCreate` | `0x7ff80f46c431` | **`6`** (`0x7ff80f46c453`) | sel `9` (`get_shared_info`) | `0`/`0` | `0`/`16 B` | 建立资源与 Shmem 所属的共享命名空间（VM 上下文）。 |
| `IOAccelSharedCreateDeviceShmem` | `0x7ff80f46d7a7` | — (`shared->connect`) | `IOConnectCallMethod` sel **`7`** (`create_shmem`) | `1` scalar (`size`) / `0` | `0`/`16 B` | 输出 16 B：`+0x00 u64 cpu_va`，`+0x08 u32 shmem_size`，`+0x0c u32 shmem_id`。 |
| `IOAccelResourceCreate` | `0x7ff80f46cfe7` | — (`shared->connect`) | `IOConnectCallMethod` sel **`0`** (`new_resource`) | `0`/`argsSize`（基类 `>= 0x68`；**AMD 驱动传 `0x988`**） | `0`/`0x58 + resource_private_size` | 返回结构体 `+0x00` 即为 64 位 `gpu_virtual_address`，`+0x08` 为 CPU 映射指针，`+0x10` 为 `client_shared`（`+0x100` 存 `resource_id`）。 |
| `IOAccelResourceGetGPUVirtualAddress` | `0x7ff80f46ce94` | — | 无 IOKit 调用 | — | — | 直接读取 `*(uint64_t*)(resource + 0x38)`。 |
| `IOAccelResourceGetDataBytes` | `0x7ff80f46cdaf` | — | 无 IOKit 调用 | — | — | 直接读取 `*(void**)(resource + 0x20)`。 |
| `IOAccelResourceFinishEvent` | `0x7ff80f46e3b3` | — (`shared->connect`) | 先走用户态 `TestEventFast`，未完成则 sel **`3`** (`finish_object_event`) | `2` scalars (`resource_id`, `event_idx`) / `0` | `0`/`0` | 同步等待某资源关联的 GPU 事件完成。 |
| `IOAccelCommandQueueCreate` / `CreateWithQoS` | `0x7ff80f46f9b7` / `0x7ff80f46d3c4` | **`8`** (`0x7ff80f46d405`) | 1. `IOConnectAddClient(cq, shared)`<br>2. Async Scalar sel **`0`** (`set_notification_port`, `refCnt=3`)<br>3. Struct sel **`5`** (`set_get_info`) | `0`/`0`<br>`0`/`1028 B` (`0x404`) | `0`/`0`<br>`0`/`8 B` (`gid`) | **必须先注册 sel `0` 通知端口**，否则内核在 `submit_command_buffers` (`0x44fa1`) 直接返回 `kIOReturnError` (`0xe00002bc`)。 |
| `IOAccelCommandQueueSubmitCommandBuffers` | `0x7ff80f46ddd7` | — (`cq->connect`) | `IOConnectCallMethod` sel **`1`** (`submit_command_buffers`) | `0`/`8 + 24 * count` B | `0`/`0` | 每次提交前将 `cqRef` 额外 retain `2 * count` 次（分别对应 scheduled 与 completed 两次异步 Mach 回调）。 |
| `IOAccelContextCreate` / `SubmitDataBuffersExt2` | `0x7ff80f46c554` / `0x7ff80f46c833` | `GL=1`, `Video=3`, `CL=7` | `IOConnectAddClient` + sel **`2`** (`submit_data_buffers`) | `0`/`136 B` (`0x88`) | `0`/`24 + N*(48+priv)` | 传统 GL/CL 路径；**Metal 不走此路径**，统一走 `IOAccelCommandQueue` (`type=8`, `sel=1`)。 |
| `IOAccelMTLEvent` (`initWithShared:options:` / `dealloc`) | `0x7ff80f46f768` / `0x7ff80f46f842` | — (`shared->connect`) | sel **`13`** (`create_mtlevent`) / sel **`14`** (`destroy_mtlevent`) | `0`/`8 B` (创建)；`1`/`0` (销毁) | `0`/`24 B` (创建) | 支持跨命令队列/CPU 同步，内核命令类型 `6`(Signal)、`7`(Wait)、`12`(WaitTimeout)。 |

> **AMD 专有外部方法补充**：`AMDRadeonX6000_AMDAccelDevice` 额外暴露 `sel 0x100` (`getHardwareInfo`, 输出 516 B) 与 `sel 0x101` (`getCpuGpuTimes`, 输出 16 B)，均无权限门控；`AMDRadeonX6000_AMDAccelSharedUserClient` 的 `QkChannelSubmit` 等 `0x10e..0x117` 在发布版中均被硬编码返回 `kIOReturnUnsupported` (`0xe00002c7`)，不可用（且无需使用）。

### 2.2 内核 `newUserClient` 与权限 / Entitlement 穷尽审计

`AMDRadeonX6000.kext` 继承 `IOGraphicsAccelerator2::newUserClient` (`IOAcceleratorFamily2` @ `0x3deae`，跳转表 @ `0x3e6bc`) 并覆写虚工厂槽位：

| `IOServiceOpen` `type` | `AMDRadeonX6000_AMDNavi23GraphicsAccelerator` 实际创建类 | 打开/提交是否校验私有 Entitlement？ |
|---|---|---|
| `0` | `AMDRadeonX6000_AMDAccelSurface` (`0x52b6`) | **无** |
| `1` / `2` / `3` / `7` | `AMDGFX10GLContext` / `AMDAccel2DContext` / `AMDNavi10VideoContext` / `AMDGFX10CLContext` | **无** |
| `4` | `IOAccelDisplayPipeUserClient2` (`0x3e254`) | 打开无；操作校验 `com.apple.private.hid.client.event-monitor`（不影响离屏渲染/IOSurface 呈现） |
| **`5`** | **`AMDRadeonX6000_AMDAccelDevice`** (`0x5290`) | **无** |
| **`6`** | **`AMDRadeonX6000_AMDAccelSharedUserClient`** (`0x5244`) | **无** |
| **`8`** | **`AMDRadeonX6000_AMDAccelCommandQueue`** (`0x3b254`) | **无** |
| `9` / `0x20` | `IOAccelGLDrawableUserClient` / `IOAccelSurfaceMTL` | **无** |
| `0x21` | `IOAccelMemoryInfoUserClient` | 采集校验 `com.apple.private.ioaccelmemoryinfo`（仅用于诊断） |

对 `IOAcceleratorFamily2.kext` 与 `AMDRadeonX6000.kext` 的全部未定义导入符号（`llvm-nm -u`）、重定位项与字符串进行 100% 穷尽扫描后，确认两模块**未导入** `sandbox_check`/`mac_*`/`kauth_*`/`priv_check`，全库仅存在 **5 处** Entitlement / 特权调用点：

1. `IOAccelCommandQueue::updatePriority()` (`IOAcceleratorFamily2` @ `0x45259`)：调用 `clientHasPrivilege(task, "foreground")`，仅用于在前台/后台优先级之间做非阻塞选择，**永不拒绝**普通无特权进程的默认优先级提交。
2. `IOAccelShared2::doesEntitlementExist` (`0x2a1aa`)：仅检查可选属性 `com.apple.private.allow-explicit-graphics-priority` 与 `com.apple.private.graphics-restart-no-kill`，均不阻塞创建或提交。
3. `IOAccelDisplayPipeUserClient2::doesEntitlementExist` (`0x5176d`)：仅限制 `type=4` DisplayPipe。
4. `IOAccelMemoryInfoUserClient::s_allowed_to_gather` (`0x51d6a`)：仅限制 `type=0x21` 全局显存诊断。
5. `AMDRadeonX6000_AMDAccelSharedUserClient::SetStableClockMode` (`AMDRadeonX6000` @ `0x22715`)：仅限制 `sel 0x10b` 锁频分析接口（`com.apple.developer.metal.performance-state-assertion` / `com.apple.private.amd.performance-spi`）。

#### 两种目标场景的权限可行性结论
- **场景 A（本机黑苹果：macOS 26.7.2 + `NootRX` + `AMDRadeonX6000.kext`）**：**完全可行（GO）**。任意普通用户态进程可直接打开 `type=5/6/8` 并向 GPU 提交命令。
- **场景 B（未来白苹果 SIP-ON 免 Kext：普通未特权 ad-hoc / Developer-ID 签名第三方进程）**：**完全可行（GO）**（面向非沙盒进程如 CLI、Vulkan ICD、Wine/DXVK 宿主；对于严格 Mac App Store App Sandbox 内的 Seatbelt `.sb` 规则，因未直接审计系统 `.sb` 文件标注为待确认，但 Metal.framework 本身在沙盒 App 内同样直连这 3 个 UserClient）。**全流程无需关闭 SIP、无需自签 Kext、无需任何 Apple 私有 Entitlement。**

---

### 2.3 生死判定铁证：原始 RDNA2 PM4 / SDMA v5 vs Apple Sideband

通过追踪 `AMDRadeonX6000MTLDriver` 的 Compute Dispatch（`-[GFX10_MtlComputeCmdEncoder dispatchThreadgroups:threadsPerThreadgroup:]` @ `0x7ffb111d54f4` → `amdMtl_HWL_CommonDispatch<0>` @ `0x7ffb111d561d`）与 Blit Copy（`-[GFXAAMD_MtlBlitCmdEncoder copyFromBuffer:...]` @ `0x7ffb111af88c` → `amdMtl_HWL_CopyWithDirection:...` @ `0x7ffb1110b915`），确认用户态直接向 `IOAccelResource` 写入**完全标准的 AMD RDNA2 (GFX10) 原始硬件数据包**：

#### A. 直接观测到的 RDNA2 PM4 Type-3 指令立即数（`AMDRadeonX6000MTLDriver`）

| PM4 数据包 | Opcode | 实证立即数 (`Header`) | 所在符号与虚拟地址 | 硬件语义与寄存器实证 |
|---|---|---|---|---|
| `PKT3_NOP` | `0x10` | `0xC0001000` / `0xFFFF1000` | `amdMtl_AlignAndInsertSubmitCommand` (`0x7ffb110ef26f`, `0x7ffb110ef278`) | 1-DW NOP (`0xFFFF1000`) 或多 DW NOP 用于 GFX/Compute IB 64 字节对齐 |
| `PKT3_DISPATCH_DIRECT` | `0x15` | `0xC0031500` | `amdMtl_HWL_CommonDispatch<0>` (`0x7ffb111d5e7c`) | 紧跟 `dim_x`, `dim_y`, `dim_z`, `dispatch_initiator` |
| `PKT3_WRITE_DATA` | `0x37` | `0xC0043700` / `0xC0023700` | `amdMtl_GFX10_SetVisibilityMode` (`0x7ffb110ed9fb`), `StartSPMTrace` (`0x7ffb1110744d`) | `0x40100500_C0043700`：`dst_sel=5` (memory), `wr_confirm=1` |
| `PKT3_COPY_DATA` | `0x40` | `0xC0044000` | `writeAccelerationStructureTraversalDepth:...` (`0x7ffb110e64c0`) | 标准内存/寄存器拷贝 |
| `PKT3_EVENT_WRITE` | `0x46` | `0xC0004600` / `0xC0024600` | `amdMtl_HWL_CommonDispatch<0>` 常量 `0x7ffb1149cb00` (`0x00000407` = `CS_PARTIAL_FLUSH`) | 标准 GFX10 `VGT_EVENT_TYPE=0x07`, `EVENT_INDEX=4` |
| `PKT3_RELEASE_MEM` | `0x49` | `0xC0064900` / `0xC0064902` | `amdMtl_HWL_GetTimestampAtOffset` (`0x7ffb110e679e`), `WriteBottomOfPipeTimestamp` (`0x7ffb11126b07`) | `EVENT_TYPE=0x28` (`BOTTOM_OF_PIPE_TS`), `EVENT_INDEX=5` |
| `PKT3_DMA_DATA` | `0x50` | `0xC0055000` | `amdMtl_GFX10_WriteShaderPrefetchCmds` (`0x7ffb1123824b`), `Gfx10BltDevice::WriteCpDma` (`0x7ffb1127c530`) | CP-DMA 预取与搬运 |
| `PKT3_ACQUIRE_MEM` | `0x58` | `0xC0065800` | `-[GFX10_MtlComputeCmdEncoder memoryBarrierWithResources:count:]` (`0x7ffb111d77f6`) | GFX10 8-DW 格式，DW[7] 为 `GCR_CNTL` (`0x00010380` / `0x0001C3F1`) |
| `PKT3_SET_CONTEXT_REG` | `0x69` | `0xC0016900` | `amdMtl_GFX10_SetVisibilityMode` (`0x7ffb110ed993`), `DrawAutoIndexPrims` (`0x7ffb111097e6`) | 标准 Context 寄存器基址 `0xA000` |
| `PKT3_SET_SH_REG` | `0x76` | `0xC0067600`, `0xC0027600`, `0xC0017600` | `amdMtl_HWL_CommonDispatch<0>` (`0x7ffb111d5c6c`, `0x7ffb111d5cb9`, `0x7ffb111d5cde`), `setupAssembledOrCompiledKernelArgs` (`0x7ffb111db114`) | 实证 SH 偏移（基址 `0x2C00` DW）：`0x204` (`COMPUTE_START_X..NUM_THREAD_Z`)、`0x20C` (`COMPUTE_PGM_LO`)、`0x212` (`COMPUTE_PGM_RSRC1/2`)、`0x228` (`COMPUTE_PGM_RSRC3`)、`0x240+` (`COMPUTE_USER_DATA_0+`) |
| `PKT3_SET_UCONFIG_REG` | `0x79` | `0xC0017900` | `amdMtl_HWL_StartSPMTrace` (`0x7ffb11107041`, `0x7ffb1110708d`) | 标准 UConfig 寄存器基址 `0xC000` |

> **Blit Copy 实证**：`-[GFX10_MtlBlitCmdEncoder amdMtl_HWL_CopyWithDirection:...]` (`0x7ffb1110b9ee`–`0x7ffb1110ba37`) 切换至 channel `3` (SDMA0) 并直接写入标准 **7-DWORD GFX10 SDMA v5 线性拷贝包**：`dw[0] = (dir << 25) | 0x01` (`SDMA_OPCODE_COPY`)、`dw[1] = size - 1`、`dw[2] = 0`、`dw[3..4] = src_gpu_va`、`dw[5..6] = dst_gpu_va`。

#### B. 三层缓冲边界与内核校验逻辑（`AMDRadeonX6000.kext`）

一次 `IOAccelCommandQueueSubmitCommandBuffers` (`sel=1`) 提交由三块相互独立的内存组成：
1. **Segment List Shmem (`IOAccelDeviceShmem`, `seglist_shmem_id`)**：存放 `IOAccelSegmentListHeader` (`0x10` B) + `segment_count` 个 `IOAccelSegmentResourceListHeader` (`0x18` B + `N * 0x58` B 的 `IOAccelResourceGroup`)，用于声明各段对应的内核令牌区间及驻留资源列表。
2. **Kernel Command Sideband Shmem (`IOAccelDeviceShmem`, `kcmd_shmem_id`)**：存放轻量级 `IOAccelKernelCommand` 令牌流（8 B 头 `{u32 type, u32 size}` + payload）。`AMDRadeonX6000_AMDAccelCommandQueue::processSegmentKernelCommand` (`0x9f18`，分发表 `0x159660`) 处理 `0x10000`–`0x1000a`：
   - **`0x10000` (`process_SetSegmentChannel`, `0x92a4`)**：选择硬件环并绑定资源列表（`channel_idx`: **`1`=GFX**, **`2`=Compute/ACE**, **`3..6`=SDMA0..3**, `7`=VCN Decode, `8`=VCN Encode）。
   - **`0x10001` (`process_SubmitCommand`, `0x95c2`)**：入队用户态 Indirect Buffer `(ib_gpu_addr, ib_size_dwords, resource_id, flags)`。
   - `0x10002..0x1000a`：条件执行、Fence 更新/等待（`0x10006`/`0x10007`）、NoOp、GlobalRsrcList、ISAILHash 等可选控制令牌。
3. **Hardware IB Buffer (`IOAccelResource`)**：**纯原始 RDNA2 PM4 / SDMA v5 字节流，内核不要求任何专有魔数或私有头部。**

#### C. 关键内核安全与重定位结论（100% 反汇编实证）
- **零 PM4 opcode / 寄存器过滤**：`process_SubmitCommand` (`0x95c2`–`0x992d`) 仅做两项检查：(1) `resource_id` 属于当前 `IOAccelShared2`；(2) `[ib_gpu_addr, ib_gpu_addr + ib_size_dwords * 4)` 落在对应 `IOAccelResource` 的 GPU 虚拟地址区间内（否则置错 `0xa`）。随后直接经 `AMDAccelChannel::submitBuffer` 进入：
  - GFX 环 (`AMDRadeonX6000_AMDGFX10PM4GraphicsChannel::commitIndirectCommandBuffer` @ `0x63a68`)：发射标准 `0xC0023F00` (`PKT3_INDIRECT_BUFFER`) + `ib_gpu_addr` + `(ib_size_dwords & 0xFFFFF) | 0x80000000`。
  - Compute 环 (`AMDRadeonX6000_AMDGFX10PM4ComputeChannel::commitIndirectCommandBuffer` @ `0x64f82`)：同样发射 `0xC0023F00` (`PKT3_INDIRECT_BUFFER`)。
  - SDMA 环 (`AMDRadeonX6000_AMDGFX10SDMAChannel::commitIndirectCommandBuffer` @ `0x65d64`)：发射 `0x80000004` (`SDMA_OPCODE_INDIRECT_BUFFER`)。
- **零地址重定位打补丁**：`AMDBltMgr::patchCommandBuffer` (`0x314b6`) 仅由内核内部 `AMDAtomicBlitManager` 调用，与 `AMDAccelCommandQueue` 完全无关。用户态通过 `IOAccelResourceCreate` 直接获取固定 64 位 `gpu_virtual_address`（位于返回结构体 `+0x00`）并直接写入 PM4/SDMA 包；`IOAccelResourceGroup` 中的资源列表仅由 `AMDAccelSegmentResourceList::prepare` (`0xa530`) 负责驻留（`BatchPrepare`）、脏标记（`flags & 0x9`）与 Fence 生命周期保护。

---

## 3. Gate 1 最小 C 探针 ABI 蓝图（`<250` 行，`PKT3_WRITE_DATA` → `0xCAFEBABE`）与工作量预估

> 本蓝图仅基于 Gate 0 实证的 ABI 偏移与 AMD 公开 RDNA2 PM4 规范编写（Clean-Room），供进入 Gate 1 后实现。**严禁在 Gate 0 阶段编译运行。**

### 3.1 字节精确 ABI 结构体定义（均已反汇编双向核实）

```c
// 1. IOAccelNewResourceArgs（传入 Shared UserClient sel=0，AMD 共享缓冲区总长 0x988 = 2440 字节）
//    核实源: -[MTLIOAccelBuffer initWithDevice:...] (0x7ff80f59d1e3) & -[GFXAAMD_MtlBuffer initInternal...] (0x7ffb1118eb7a)
typedef struct __attribute__((packed)) {
    uint32_t type;              // +0x00: 0x00 (Shared SysMem buffer; 0x40=VRAM, 0x80=UserPtr)
    uint32_t cache_mode;        // +0x04: 0x00 (Default WB) 或 0x400 (WriteCombined)
    uint16_t plane_width;       // +0x08: 1
    uint16_t plane_height;      // +0x0a: 1
    uint16_t plane_bpe;         // +0x0c: 1
    uint16_t _pad0e;            // +0x0e: 0
    uint64_t vid_mem_size;      // +0x10: 0 (Shared buffer)
    uint64_t sys_mem_size;      // +0x18: page-aligned size (e.g. 4096)
    uint8_t  faces;             // +0x20: 1 (内核强检 1 或 6)
    uint8_t  mipmaps;           // +0x21: 1
    uint8_t  samples;           // +0x22: 0
    uint8_t  usage;             // +0x23: 1
    uint32_t flags;             // +0x24: 0x40 (zero-fill)
    uint64_t _pad28;            // +0x28: 0
    uint64_t gpu_va_hint;       // +0x30: 0
    uint64_t gpu_va_len;        // +0x38: 0
    uint64_t client_addr;       // +0x40: 0
    uint64_t client_addr2;      // +0x48: 0
    uint64_t vid_mem_size2;     // +0x50: 0
    uint64_t sys_mem_size2;     // +0x58: page-aligned size (e.g. 4096)
    uint8_t  _pad60[0xa4];      // +0x60..+0x103: 0 (Shared buffer 无需设置 VRAM 字段)
    uint32_t amd_buf_flags;     // +0x104: 0x1000 (GFXAAMD_MtlBuffer 默认共享缓冲标志)
    uint8_t  _pad108[0x880];    // +0x108..+0x987: 0 (补足 0x988 字节，供 AMDAccelResourceAddr2 读取)
} amd_new_resource_args_t;      // sizeof == 0x988 (2440 B)

// 2. IOAccelNewResourceReturnData 基础头部（总输出缓冲长度 = 0x58 + device_resource_private_size）
//    核实源: IOAccelSharedUserClient2::new_resource (0x2c269..0x2c3a8)
typedef struct __attribute__((packed)) {
    uint64_t gpu_virtual_address;        // +0x00: 固定 64 位 GPU VA
    uint64_t cpu_virtual_address;        // +0x08: CPU 映射指针
    uint64_t client_shared_rw;           // +0x10: *(uint32_t*)(ptr + 0x100) == resource_id
    uint64_t client_shared_ro;           // +0x18: RO 共享头
    uint64_t flags;                      // +0x20: bit0 => 需用户态 bzero
    uint64_t resident_size;              // +0x28: 驻留字节数
    uint64_t global_trace_object_id;     // +0x30
    uint64_t allocation_id[2];           // +0x38
    uint64_t protection_options;         // +0x48
    uint64_t gpu_virtual_address_length; // +0x50
    // +0x58 起紧跟 resource_private_size 字节的 AMD 私有载荷
} ioaccel_new_resource_ret_t;            // sizeof == 0x58 (88 B)

// 3. IOAccelCommandQueueSubmitArgs（传入 CommandQueue sel=1，总长 8 + 24 * count）
typedef struct __attribute__((packed)) {
    uint32_t version;           // +0x00: 0
    uint32_t count;             // +0x04: 1
    struct __attribute__((packed)) {
        uint32_t kcmd_shmem_id;     // +0x00: 内核令牌 Shmem ID
        uint32_t seglist_shmem_id;  // +0x04: 段表 Shmem ID
        uint64_t notify_1;          // +0x08: scheduled 回调块/令牌
        uint64_t notify_2;          // +0x10: completed 回调块/令牌
    } cmds[1];
} ioaccel_submit_args_t;        // sizeof == 32 B (count=1)

// 4. Segment List Shmem 布局（起始偏移 0）
typedef struct __attribute__((packed)) {
    uint64_t seglist_id;            // +0x00: 0
    uint32_t segment_count;         // +0x08: 1 (必须 > 0)
    uint32_t reserved;              // +0x0c: 0
} ioaccel_seglist_hdr_t;            // 0x10 B

typedef struct __attribute__((packed)) {
    uint64_t kernel_command_id;     // +0x00: 0
    uint32_t kcmd_start_offset;     // +0x08: 0
    uint32_t kcmd_end_offset;       // +0x0c: sizeof(kcmd_set_ch) + sizeof(kcmd_submit) == 0x30 (48)
    uint32_t total_resources;       // +0x10: 2 (必须严格等于所有 group.count 之和!)
    uint32_t resource_group_count;  // +0x14: 1
} ioaccel_seg_rsrc_hdr_t;           // 0x18 B

typedef struct __attribute__((packed)) {
    uint32_t resource_id[6];        // +0x00: [0]=ib_rsrc_id, [1]=target_rsrc_id
    uint64_t resource_size[6];      // +0x18: [0]=4096,       [1]=4096
    uint16_t resource_flags[6];     // +0x48: [0]=0x00 (RO),  [1]=0x09 (Write/Dirty)
    uint16_t next_group;            // +0x54: 0xFFFF
    uint16_t count;                 // +0x56: 2 (<= 6)
} ioaccel_rsrc_group_t;             // 0x58 B (88 B)

// 5. Kernel Command Sideband Shmem 布局（总长 0x30 = 48 B）
typedef struct __attribute__((packed)) {
    uint32_t type;              // +0x00: 0x10000 (SetSegmentChannel)
    uint32_t size;              // +0x04: 0x10
    uint32_t channel_idx;       // +0x08: 1 (GFX 环) 或 2 (Compute/ACE 环)
    uint32_t ext_noop_offset;   // +0x0c: 0 (跳过 0x3782b6d0 扩展检查)
} amd_kcmd_set_channel_t;       // 0x10 B

typedef struct __attribute__((packed)) {
    uint32_t type;              // +0x00: 0x10001 (SubmitCommand)
    uint32_t size;              // +0x04: 0x20
    uint64_t ib_gpu_addr;       // +0x08: IB 资源的 gpu_virtual_address
    uint32_t ib_size_dwords;    // +0x10: 16 (64 字节对齐的 DWORD 数量)
    uint32_t resource_id;       // +0x14: IB 资源的 resource_id
    uint64_t flags;             // +0x18: 0
} amd_kcmd_submit_ib_t;         // 0x20 B
```

### 3.2 Gate 1 最小安全执行流程（8 步 + `recoveryCount` 单次熔断）
1. **熔断基线采集**：调用 `ioreg -l -c IOAccelerator` 读取初始 `recoveryCount`（及 `GPU Restart Count`），任何递增立即终止。
2. **建立 IOAccel 会话**（推荐 Gate 1 直接 `dlopen` `IOAccelerator.framework` 复用 `IOAccelDeviceCreate` / `IOAccelSharedCreate` / `IOAccelCommandQueueCreateWithQoS` + `IOAccelCommandQueueSetDispatchQueue`，或直接调用已实证的 `IOServiceOpen(5/6/8)` + `sel=0` 异步通知端口）。
3. **分配两个 4 KB 共享 `IOAccelResource`**（`amd_new_resource_args_t`, `0x988` B）：
   - `ib_res`：存放 PM4 Indirect Buffer，记录 `ib_cpu`、`ib_gpu_va`、`ib_rsrc_id`。
   - `dst_res`：目标验证缓冲，CPU 侧先清零（`*(volatile uint32_t*)dst_cpu = 0x00000000`），记录 `dst_gpu_va`、`dst_rsrc_id`。
4. **分配两个 4 KB `IOAccelDeviceShmem`**（`IOAccelSharedCreateDeviceShmem` / `sel=7`）：`kcmd_shmem` 与 `seglist_shmem`。
5. **在 `ib_cpu` 写入标准 RDNA2 `PKT3_WRITE_DATA` + 64B 对齐 `PKT3_NOP`**（共 16 DWORD = 64 字节）：
   - `ib[0] = 0xC0033700`（`PKT3_WRITE_DATA`, `count=3` 即后续 4 DW）
   - `ib[1] = (5u << 8) | (1u << 20)`（`dst_sel=5` 写系统/GPU 内存，`wr_confirm=1` 等待写确认；与 `AMDRadeonX6000MTLDriver` `0x7ffb110ed9fb` 实证位域一致）
   - `ib[2] = (uint32_t)(dst_gpu_va & 0xFFFFFFFFu)`
   - `ib[3] = (uint32_t)(dst_gpu_va >> 32)`
   - `ib[4] = 0xCAFEBABEu`
   - `ib[5] = 0xC0091000`（11-DW `PKT3_NOP`，`count = 11 - 2 = 9`，将 IB 精确补齐至 16 DWORD = 64 B，其余 `ib[6..15] = 0`）
6. **填充 `kcmd_shmem`（`0x10000` 选环 `channel_idx=1` 或 `2` + `0x10001` 提交 16 DW IB）与 `seglist_shmem`（1 段，包含 `ib_rsrc_id` 只读与 `dst_rsrc_id` 读写标志 `0x09`）**。
7. **提交并等待完成**：调用 `IOAccelCommandQueueSubmitCommandBuffers`（传入 GCD 信号量驱动的 `completed` block 回调），等待超时上限设为 2 秒。
8. **结果核验与熔断复查**：
   - 检查 `*(volatile uint32_t*)dst_cpu == 0xCAFEBABE`；
   - 再次读取 `recoveryCount`，确认 `delta == 0` 且系统日志无 `AMDRadeonX6000` GPU hang/reset 记录。

### 3.3 路线 1 客观工程工作量预估（Clean-Room `AccelVK` → Mesa `RADV`）

| 阶段 | 里程碑目标 | 关键工程内容 | 预估工作量（1 名资深图形/系统工程师） | 主要风险点 |
|---|---|---|---|---|
| **Gate 1** | **PM4 硬件握手** | `<250` 行 C 探针：`PKT3_WRITE_DATA` 写 `0xCAFEBABE` + `PKT3_EVENT_WRITE`/`RELEASE_MEM` 同步 + `recoveryCount` 熔断器 | **3–5 天** | `IOAccelNewResourceArgs` 缓存一致性标志微调（WB vs WC）；GFX vs Compute 环初始化前导寄存器差异 |
| **Gate 2** | **独立 RDNA2 Compute Shader 执行** | 手工/LLVM `amdgcn` 编译最小向量加法 ISA，通过 `PKT3_SET_SH_REG` + `PKT3_DISPATCH_DIRECT` 在 Compute 环执行并验证 64-bit `global_atomic_umax_x2` 与 Wave64 | **2–3 周** | 确认内核 VMID 映射的 `COMPUTE_PGM_LO` 可执行权限、`COMPUTE_PGM_RSRC1/2/3` 及 GCR 缓存刷新序列 |
| **Gate 3** | **Mesa `radv_winsys` (`winsys/ioaccel`) 移植** | 对照 Linux `winsys/amdgpu` 实现 macOS `winsys/ioaccel`（BO 分配/子分配、CS 录制与 64B 对齐、ResourceList 去重、`IOAccelMTLEvent` 映射到 Timeline Semaphore、从 `getHardwareInfo` 填充 `radeon_info`） | **1.5–2.5 个月** | macOS 缺乏 Linux `amdgpu` 显式 VA 区间管理（`AMDGPU_VA_OP_MAP`），需验证 `IOAccelNewResourceArgs+0x30/0x38` (`mapAtAddressLength`) 是否可支撑 Vulkan Sparse / BDA |
| **Gate 4** | **3D Graphics 管线 + WSI 呈现** | 打通 RADV GFX10 渲染管线（`PKT3_SET_CONTEXT_REG` / `DRAW_INDEX_2` / DCC/HTILE 布局对齐 `AMDAccelResourceAddr2`）+ 基于 `IOSurface` 共享资源与 `CAMetalLayer`/Quartz 合成器的 `VK_EXT_metal_surface` WSI | **2–3 个月** | `IOSurface` 纹理平铺（SW_64KB_* swizzle mode）与内核显示引擎/WindowServer 的精确元数据协商 |
| **Gate 5** | **DXVK / VKD3D-Proton 实战与一致性加固** | Vulkan 1.3 CTS 子集、ACO 编译器在 macOS x86_64 宿主构建、内存压力/Eviction 与错误恢复、游戏实测调优 | **2–4 个月（持续）** | VRAM 换出（eviction）压力下的大资源列表开销与 `AMDRadeonX6000.kext` 专有显存预算策略 |

> **总体判断**：由于内核不拦截 PM4 且直接暴露 64 位固定 GPU VA，**`winsys/ioaccel` 的复杂度比“从零写驱动”低一个数量级**，与 Linux `winsys/amdgpu` 高度同构；真正的长期难点集中在 Gate 4 的 `IOSurface` WSI 纹理平铺协商与 Sparse/VA 管理。

> **Sparse / Tiled Resources 终审结论（交叉索引）**：后续针对 `IOAcceleratorFamily2.kext` / `AMDRadeonX6000.kext` 页表与 VA 映射机制的专项实证审计已归档至 [SPARSE_RESIDENCY_FEASIBILITY_REPORT.md](SPARSE_RESIDENCY_FEASIBILITY_REPORT.md)，明确定论 **`info->has_sparse = false` 为 macOS 内核硬边界**（用户态免 Kext 路径无法实现 `VK_QUEUE_SPARSE_BINDING_BIT` / Tiled Resources，严禁伪造开启）。

---

## 4. 路线 2 深度取证：用户态 Patch / 扩展 `AMDRadeonX6000MTLDriver` & `MTLCompilerService` 实用性审计

### 4.1 `AMDRadeonX6000MTLDriver` 能力审计：真隐藏实现 vs 纯空桩清单

设备继承链：`GFX10_MtlDevice` (`featureProfile = 0x2712` @ `0x7ffb111eb8c5`) → `GFXAAMD_MtlDevice` → `MTLIOAccelDevice` → `_MTLDevice`。  
在 `Metal` 中，`-[_MTLDeviceFeatureQueries initWithDevice:]` (`0x7ff80f477bf5`) 对 `featureProfile ∈ [0x2710, 0x2712]`（全部 Intel/AMD Mac2 GPU）显式将内部 `isAGX` 置为 `0` (`0x7ff80f477c7b..0x7ff80f477cab`)。

| Metal 3 能力 / API | 判定分类 | 精确二进制证据（路径、符号、地址、指令行为） |
|---|---|---|
| **`MTLResidencySet`** (`newResidencySetWithDescriptor:error:`, `useResidencySet:`, `addResidencySet:`) | **纯空桩 / 彻底缺失** | • `AMDRadeonX6000MTLDriver`、`MTLIOAccel*`、`IOAccelerator` 中均存在 **0 个** ResidencySet 实现类或方法。<br>• `-[_MTLDevice newResidencySetWithDescriptor:error:]` (`0x7ff80f591007`) 调用 `-[_MTLDevice allocResidencySet]` (`0x7ff80f59105e`)，后者直接执行 `xorl %eax, %eax; retq` 返回 `nil`。<br>• `-[_MTLCommandBuffer useResidencySet:]` (`0x7ff80f661f52`) 与 `-[_MTLCommandQueue addResidencySet:]` (`0x7ff80f663f4d`) 直接尾调用 `doesNotRecognizeSelector:`。 |
| **`supportsPlacementSparse`** / **`supportsMTL4PlacementSparse`** / 稀疏纹理查询 | **纯空桩 / 硬编码 `NO`** | • `AMDRadeonX6000MTLDriver` 无任何 `supportsPlacementSparse` 或 `placementSparsePageSize` 实现。<br>• `-[_MTLDevice supportsPlacementSparse]` (`0x7ff80f58f614`) 调用 `doesNotRecognizeSelector:` 并返回 `0`；`familySupportsMTL4PlacementSparse` (`0x7ff80f6671f3`) 在 `isAGX==0` 时返回 `NO`。<br>• `GFXAAMD_MtlDevice` 的 `sparseTileSize*` (`0x7ffb110f82dc`, `0x7ffb110f82f5`, `0x7ffb110f82fd`) 显式返回 `{0,0,0}` / `0`。 |
| **`supportsRaytracingFromRender`** & **`supportsFunctionPointersFromRender`** | **驱动缺实现 + `Metal` AGX 门控** | • `GFX10_MtlDevice` 未覆写两查询，继承自 `_MTLDeviceFeatureQueries` (`0x7ff80f666950`, `0x7ff80f6668ea`)，当 `isAGX==0` 时直接 `xorl %eax, %eax; retq`。<br>• 虽观测到 `GFX10_MtlRenderCmdEncoder` 存在 `setVertex/FragmentAccelerationStructure:atBufferIndex:` (`0x7ffb1122e1fa`, `0x7ffb1122f3b8`)，但 Render Encoder 与 `GFX10_MtlRenderPipelineState` **完全缺少** `setVertex/FragmentIntersectionFunctionTable:`、`setVertex/FragmentVisibleFunctionTable:` 及 `newVisible/IntersectionFunctionTableWithDescriptor:stage:` 实现，强行篡改查询返回值会在编码/管线阶段失败。 |
| **`supportsRaytracing`** / **`supportsPrimitiveMotionBlur`** / **`supportsShaderBarycentricCoordinates`** | **已完整实现且默认开启 (`YES`)** | • `-[GFX10_MtlDevice supportsRaytracing]` (`0x7ffb111eb8f1`)、`supportsPrimitiveMotionBlur` (`0x7ffb111eb91d`)、`supportsShaderBarycentricCoordinates` (`0x7ffb111eb907`) 均直接 `movl $0x1, %eax; retq`；RDNA2 硬件 BVH 光追位在 `initWithAcceleratorPort:` (`0x7ffb111eaecb`) 已默认启用（Compute 光追原生可用）。 |
| **`supportsCounterSampling:`** & `counterSets` | **已实现且默认开启**（Draw/Dispatch/Blit 边界） | • `amdMtl_GFX10_AllocCounterSets` (`0x7ffb11181697`) 创建 Timestamp / StageUtil / Statistic 3 类计数器；`sampleTimestamps:gpuTimestamp:` (`0x7ffb110f6d3b`) 走 `sel 0x101`。`-[_MTLDevice supportsCounterSampling:]` (`0x7ff80f58f3cc`) 按掩码 `0x100010100` 对 Draw(1)/Dispatch(2)/Blit(4) 返回 `YES`，Stage(0)/Tile(3) 返回 `NO`。 |

### 4.2 私有环境变量与内部调试开关全量扫描

已对全部 7 个目标二进制的 `_getenv` / `_MTLGetEnvDefault` 调用点完成穷尽定位（`ATIRadeonX6000SCLib.dylib` 无任何 `_getenv` 导入）：

- **`AMDRadeonX6000MTLDriver`（进程内直接生效，可随编译请求跨 XPC 传递）**：
  - **Wave 尺寸与 SCML 启发式**：`AMDMTL_COMPUTESHADER_FORCEWAVESIZE` (`"32"`/`"64"` @ `0x7ffb111e08e7`)、`AMDMTL_PIXELSHADER_FORCEWAVESIZE` (`0x7ffb111e094e`)、`AMDMTL_VERTEXSHADER_FORCEWAVESIZE` (`0x7ffb111e09b5`)、`AMDMTL_COMPUTESHADER_FORCE_SCMLMODEL_ON`、`AMDMTL_COMPUTESHADER_SCMLMODEL_CSTHRESHOLD`、`AMD_MTL_ALLOW_SCML_PS`、`AMD_MTL_SCML_PS_THRESHOLD`。
  - **计算/几何/特性覆盖**：`AMD_MTL_DISABLE_FMA_FOR_{VS,PS,COMPUTE}`、`AMD_ENABLE_FUNCTION_POINTER`、`AMD_FORCE_REQUIRES_RAYTRACING_EMULATION_SETTING`、`AMD_MTL_ENABLE_GUARDBAND`、`AMD_MTL_DISABLE_4X_PRIM_RATE`、`AMD_ENABLE_PRIM_BATCH_BINNING`、`AMD_MTL_ALLOW_DCC_SHADER_WRITE`、`AMD_MTL_ALLOW_VAR_SWIZZLE_MODES`。
  - **内存/堆/MALL (Infinity Cache)**：`ENABLE_INDEXED_RSRC`、`ENABLE_SHARED_STORAGE_HEAP_RESOURCES`、`AMD_ALLOW_RES_INDIRECTION_TABLE_IN_VRAM`、`AMD_USE_3D_ENGINE_PAGING_FOR_RI_TABLE`、`AMD_MTL_*_MALL_NOALLOC` 系列（共 12 项，位于 `0x7ffb1120e9f5..0x7ffb1120ebf5`）。
  - **分析与插件**：`AMD_MTL_API_LAYERS`、`AMD_MTL_DEVELOPER_MODE`、`AMD_MTL_RGP_TRACE_DUMP_PSO_MAP`、`AMDMTL_USE_MPSPLUGIN_NV{10,12,14,21,23}`、`MTL_USE_OFFLINE_COMPILE`。
  - *注*：`amdMtl_OverrideSettingsFromFile` (`0x7ffb111e0c01`) 尝试读取根目录 `/AmdMtlSettingsFile.txt`，在 SSV 只读根卷下不可写。
- **`AMDRadeonX6000Shared` & `libSC.dylib`（默认在沙盒 XPC `MTLCompilerService` 中运行）**：
  - `AMDRadeonX6000Shared`：`AMD_USE_LATENCY1`、`AMD_USE_LATENCY2`、`AMD_USE_MIN_VGPR`、`AMD_USE_BULK_CODE_MOTION`、`AMD_USE_LATENCY_CODE_MOTION`、`NEW_IR`、`AMDMTL_GEN_ISA_HASH`、`AMD_MTL_SHADER_DUMP_PSO`。
  - `libSC.dylib`：`AMD_SC_CFG_FILE`（默认 `amdsc.ini`）、`AMD_SC_OPTIONS`。
  - **XPC 沙盒边界**：`MTLCompilerService` 仅读取 `MTL_HANG_TIMER_LENGTH_IN_SECONDS`、`MTL_IDLE_EXIT_TIMEOUT_SECONDS`、`TMPDIR`，不会转发宿主进程的 `AMD_SC_*` / `AMD_USE_*`；除非宿主同时启用 `MTL_MONOLITHIC_COMPILER=1`（`Metal` @ `0x7ff80f6788ef`，切换为进程内编译）。
- **`Metal` 运行时**：`METAL_FORCE_IMMEDIATE_SUBMISSION`、`MTL_MONOLITHIC_COMPILER`、`MTL_DISABLE_FASTMATH`、`MTL_REPLACE_FAST_MATH_WITH_RELAXED_MATH`、`MTL_SHADER_VALIDATION`、`MTL_DEBUG_LAYER`、`MTL_HUD_ENABLED`、`MTL_PRESENT_FIFO` 等。

#### 针对三大具体痛点的实证核查
1. **`simd_is_helper_thread` / WQM**：**无安全实用旋钮。** `AMDRadeonX6000MTLDriver` 与 `AMDRadeonX6000Shared` 均无相关环境变量。虽 `libSC.dylib` 内部存在 `SCOption_DISABLE_IMAGE_SAMPLE_WQM`、`SCOption_EARLY_WQM_DISABLE` 与 `waveOpsIncludeHelperLanes`（仅在 `MTL_MONOLITHIC_COMPILER=1` + `AMD_SC_OPTIONS` 下可能触达），但全局关闭 WQM 会直接破坏片元着色器隐式导数（`dfdx`/`dfdy`/LOD）。
2. **`ComputeParts` / GPU 超时 / 抢占**：**完全不存在。** 全部 7 个二进制均无 `ComputeParts` 或 GPU watchdog 超时环境变量；`MTL_HANG_TIMER_LENGTH_IN_SECONDS` 仅控制编译器 XPC 超时；`disableFineGrainedComputePreemption` (`Metal` @ `0x7ff80f6601a8`) 在 `AMDRadeonX6000MTLDriver` 中**零引用**（AGX 独占）。
3. **驻留开销 (`MTLResidencySet` / `useResource:`)**：**无缓解旋钮。** `AMD_ALLOW_RES_INDIRECTION_TABLE_IN_VRAM` 仅影响资源间接表位置，无法替代或绕开 Metal 每命令缓冲的 `useResource:` / `IOAccelResourceList` 提交流程。

### 4.3 RDNA2 Wave64 与 64 位 `atomic_fetch_max` 编译器全链路实证

1. **RDNA2 Wave64：底层全链路存在，但 Metal 缺乏按 PSO 粒度控制的 API**
   - **完整链路铁证**：`AMDMTL_COMPUTESHADER_FORCEWAVESIZE=64` 设置 `AMD_DeviceSettings` bit 47 (`csForceWaveSize64`, `0x7ffb111e08e7`) → `computeFunctionKeyWithComputePipelineDescriptor:...` (`0x7ffb111ebb03`) 传入 `GFX10_ComputeRequestInfo+0x4` bit 14 (`0x4000`) → `AMDGFX10MTLCompilerPluginSC::compileComputeShader` (`0x7ffb0bc34065`) 映射为 SC bit 13 (`0x2000`) → `libSC.dylib` 的 `CompilerBase::ForceWaveSize64()` (`0x7ffb08c7b520`) / `Compiler::DetermineWaveSize()` (`0x7ffb08c6fc60`) 生成真实 Wave64 ISA → `setupComputeCompileInfoPgmRsrc1` (`0x7ffb0bc32d08`) 按 Wave32/Wave64 动态计算 VGPR 分配粒度 → `-[GFX10_MtlComputeVariant initWithCompilerOutput:...]` (`0x7ffb11196ea3`) 动态设置 `threadExecutionWidth = 64`（`runtime.amdil.builtin` 亦将 `air.get_simdgroup_size.i32` 动态映射为 `__il_get_wavesize`）。
   - **工程局限**：该环境变量仅在设备初始化时读取一次，属于**全进程粗粒度强制开关**。Metal 3 没有类似 `VK_EXT_subgroup_size_control` 的 per-PSO 声明接口，无法做到同一进程内按着色器需求混用 Wave32 与 Wave64。

2. **64 位 `atomic_fetch_max` (`uint64_t` / `int64_t`)：AMD 后端已全量支持，被 Apple MSL 前端与 `Metal.framework` 彻底封死**
   - **`libSC.dylib`（GFX10 ISA 后端，支持）**：具备 `MakeIrGlobalAtomicI64` (`0x7ffb08d4bce0`)、`MakeIrGlobalAtomicU64` (`0x7ffb08d4bc80`)、`MakeIrLDSAtomicI64/U64` 及完整 GFX10 展开表 `GLOBAL_ATOMIC_{S,U}{MAX,MIN}X2_EXPANSION`（`0x7ffb093aa3b0..0x7ffb093aa440`，含 `_return` 变体）。
   - **`libAMDIL902.dylib`（AIR → AMDIL LLVM 后端，支持）**：`IntrinsicsActionLowerAtomic` (`0x7ffb096588b4`) 与 `ILTargetLowering::getAtomicInst` (`0x7ffb0960d9a6`, `MVT::i64 = 6` 分支 @ `0x7ffb0960d9dc` → `AtomicOpMap` @ `0x7ffb0a03b460`) 完整映射了 64 位有/无符号 Global/LDS 的 void 及 return 原子 min/max (`global_atomic_{s,u}{max,min}x2[_return]`)。
   - **真正阻断点（MSL 前端 + `Metal.framework`）**：
     - MSL 标准头文件 `/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/lib/clang/32023.886/include/metal/metal_atomic` 第 430–456 行将 `_valid_fetch_max_type` 严格限定为 `int*` 与 `uint*`（**MSL 语言层面完全不存在 64 位 `atomic_fetch_max`**，即便在 Apple Silicon 上也无）；第 633–682 行仅在 `__HAVE_ATOMIC_ULONG_MIN_MAX__` 下暴露无返回值的 `device atomic_ulong*` void min/max。
     - `Metal` (`0x7ff80f586e1a`) 的 `-[_MTLDevice supportsAtomicUlongVoidMinMax]` → `familySupportsAtomicUlongVoidMinMax` (`0x7ff80f6673be`) 硬编码要求 `isAGX != 0 && supportsFamily:MTLGPUFamilyApple8 (0x3f0)`，对 AMD 无条件返回 `NO`。

### 4.4 路线 2 最终客观判决：**NO-GO**

在 x86_64 macOS AMD RDNA2 上，“用户态给 `AMDRadeonX6000MTLDriver` / `MTLCompilerService` 打补丁扩展 Metal 3”**不具备实用工程价值**：
- `MTLResidencySet`、Placement Sparse、Render 阶段光追/函数表在驱动中**根本没有代码可供解锁**；
- `ComputeParts` 超时与 `simd_is_helper_thread` 均无安全驱动旋钮；
- `AMDMTL_COMPUTESHADER_FORCEWAVESIZE=64` 虽真实存在，但仅能做进程级全局切换，无法解决现代 DX12/Vulkan 引擎按 Shader 混用 Wave32/Wave64 的需求；
- 64 位原子虽在 AMD 硬件与 `libSC` 中原生存在，但被 Apple MSL 语法与 `Metal` AGX 门控双层锁死。

**战略结论**：放弃路线 2 的用户态 Metal 3 魔改路线，**全速聚焦路线 1（`AccelVK`: 纯用户态 `IOAccelerator` + 原始 RDNA2 PM4 → Mesa `RADV` + `ACO`）**，下一步按第 3 节蓝图与 `AGENTS.md` 安全熔断规范启动 **Gate 1 最小 C 探针验证**。

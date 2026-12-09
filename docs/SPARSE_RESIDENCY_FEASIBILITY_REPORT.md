# macOS IOAccelerator / AMDRadeonX6000 Vulkan Sparse Residency 静态可行性审计报告

> **审计性质**：100% 纯只读静态逆向与能力审计（零系统修改、零内核探测、零仓库改动）  
> **审计日期**：2026-12-09  
> **AccelVK 基线**：`/Users/tesget/Documents/AccelVK`（commit `fe09299`，`src/winsys_ioaccel/radv_ioaccel_winsys.c:1637` `info->has_sparse = false`）  
> **原始产物目录**：`/tmp/accelvk_sparse_audit/`

---

## 1. 执行摘要与最终硬结论

### 1.1 最终二选一硬结论

> **最终判决：内核完全锁死，属 macOS 硬边界（Kernel-Locked macOS Hard Boundary）——纯用户态 `IOAccelerator` / `AMDRadeonX6000` 无法原生实现 Vulkan Sparse Residency / PRT。**

经过对 `IOAcceleratorFamily2.kext`、`AMDRadeonX6000.kext`、`IOAccelerator.framework`、`AMDRadeonX6000MTLDriver` 及 `Metal.framework` 的全量符号、外部方法分发表、内核命令码、GFX10 页表编码指令及 VA 区间分配器的逐指令取证，结论明确且不存在未公开隐藏通道：

1. **无用户态 VA/页表操作原语**：`IOAcceleratorFamily2.kext` 与 `AMDRadeonX6000.kext` 暴露的**全部** `IOUserClient` 外部方法与 `IOAccelCommandQueue` 内核命令（`0..2` / `6..7` / `12` / `0x10000..0x1000a`）中，**不存在**任何类似 Linux `amdgpu.ko` `AMDGPU_VA_OP_MAP` / `UNMAP` / `REPLACE` / `CLEAR`、虚拟地址保留、或 64 KiB 页级重映射接口。
2. **内核 PTE 编码器硬件级缺失 PRT 支持**：`AMDRadeonX6000_AMDGFX10VMM::getPTEValue()`（`0x61b16`）无条件设置 `PTE_VALID = 1`（`incl %edx`），**整个 kext 中零处设置 GFX10 `AMDGPU_PTE_PRT`（bit 51）**；`AMDHWVMContext::unmapVMPT()`（`0x554d8`）卸载时直接向页表写入全 `0`（`VALID=0, PRT=0`）。任何 GPU 访问未映射页都会触发真实硬件 `VM_FAULT`（而非 PRT 的读返回 0、写丢弃）。
3. **页表生命周期与整块 BO 强耦合 + VA 区间严格互斥**：
   - `AMDHWVMContext::mapVA()` / `unmapVA()` 仅由 `AMDAccelMemoryMap::commitIntoGPUPageTable()` / `releaseFromGPUPageTable()` 在整块 `IOAccelResource2`（`offset = 0, length = getLength()`）维度调用，无子区段映射入口；
   - `IOAccelResource2::newResourceWithOptions()`（`0x21d71`）拒绝 `size == 0` 的纯虚拟/无物理后备资源；
   - `IOAccelRangeAllocator::reserve()`（`0x43910`）从空闲链表严格划出**互不重叠**的 GPU VA 区间，禁止不同 BO 间 VA 重叠（无跨 BO aliasing）；
   - `newResourceWithParentResourceID` 与 `MTLHeap` 仅是对**同一块已完整常驻的连续物理 BO** 做 `parent_va + offset` 静态子视图切片，不修改任何 GPU 页表。
4. **Apple 官方 AMD Metal 驱动同步印证**：`AMDRadeonX6000MTLDriver` 将 `sparseTileSize*`、`resourceStateCommandEncoder`、`isSparse` 全部硬编码为 `0` / `nil` / `NO`（5–9 条指令直接归零返回），不存在任何 `ResourceStateCommandEncoder` 实现类；`Metal.framework` 亦在 `_MTLDeviceFeatureQueries` 对所有非 Apple Silicon（`isAGX == 0`）硬门控关闭 Sparse Textures / Sparse Heaps / Placement Sparse。

### 1.2 对 AccelVK 与 Port86 后续决策的直接建议

- **AccelVK 层**：**严禁伪造或强开 `info->has_sparse = true`**。必须保持 `radv_ioaccel_winsys.c:1637` 的 `info->has_sparse = false` 与 `radv_ioaccel_buffer_virtual_bind()` 返回 `VK_ERROR_FEATURE_NOT_PRESENT`，诚实反映操作系统内核能力边界，防止应用提交 `vkQueueBindSparse` 或访问未绑定瓦片时触发 GPU `VM_FAULT` 与系统级 GPU reset。
- **Port86 / 兼容层**：将“解除 `vkd3d-proton` 因 `TiledResourcesTier == 0` 导致的 `max_feature_level = 11_1` 锁死（UE5 降级 SM5 / 跳过启动 PSO 预编译）”明确界定为**兼容层策略问题而非 AccelVK 驱动缺口**，在 Port86 运行时引入面向 AccelVK 的自动特征分级协商与零手动配置管理机制（详见第 7 节）。

---

## 2. 审计环境与目标二进制清单

### 2.1 宿主环境（只读核查）

- **操作系统**：macOS `26.7.2`（Build `25G332`）
- **内核版本**：`Darwin 25.6.0`（`root:xnu-12377.161.15.701.48~2/RELEASE_X86_64`）
- **GPU 加速器状态**：`AMDRadeonX6000_AMDNavi23GraphicsAccelerator`（PCI `1002:73df`，`IOAccelRevision = 2`），审计全程 `recoveryCount = 0`
- **分析工具链**：`DEVELOPER_DIR=/Library/Developer/CommandLineTools`（`otool -tV`、`nm`、`c++filt`、`strings`）、`ipsw dyld extract`、`python3` Mach-O 结构体解析器
- **辅助参考**：`/Library/Developer/KDKs/KDK_26.7.2_25G330.kdk`（注：KDK 中未包含 `IOAcceleratorFamily2.kext.dSYM` 与 `AMDRadeonX6000.kext.dSYM`，但磁盘上的两份系统 kext 本身保留完整未裁剪 C++ 符号表，分别含 4,707 与 6,048 个符号）

### 2.2 已核查目标二进制精确清单

| 组件 | 精确路径 / 来源 | 架构 | Bundle 版本 (`Short` / `CFBundleVersion`) | `LC_UUID` | 符号表规模 |
|---|---|---|---|---|---|
| `IOAcceleratorFamily2.kext` | 磁盘：`/System/Library/Extensions/IOAcceleratorFamily2.kext/Contents/MacOS/IOAcceleratorFamily2` | `x86_64` (kext bundle) | `487.4.4` / `487.4.4` | `6C4A16B1-66DC-3A8B-9F0B-D3E027B16EB1` | 4,707 (未裁剪) |
| `AMDRadeonX6000.kext` | 磁盘：`/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000` | `x86_64` (kext bundle) | `7.1.8` / `7.0.1` | `1540D089-EE2D-3339-B5A8-2024F9E38581` | 6,048 (未裁剪) |
| `AMDRadeonX6000HWServices.kext` | 磁盘：`/System/Library/Extensions/AMDRadeonX6000HWServices.kext/Contents/MacOS/AMDRadeonX6000HWServices` | `x86_64` (kext bundle) | `7.1.8` / `7.0.1` | `4A753C5A-7010-390E-B234-0DB2765A37E9` | 依赖核查 |
| `IOAccelerator.framework` | dyld cache (`/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64h`)：`/System/Library/PrivateFrameworks/IOAccelerator.framework/Versions/A/IOAccelerator` | `x86_64` (dylib) | `487.4.4` / `487.4.4` | `73DFBA90-2F9A-3549-903C-507F2318E001` | 493 |
| `AMDRadeonX6000MTLDriver` | dyld cache：`/System/Library/Extensions/AMDRadeonX6000MTLDriver.bundle/Contents/MacOS/AMDRadeonX6000MTLDriver` | `x86_64h` (dylib) | `7.1.8` / `7.0.1` | `F89F483D-39AC-368D-B9D9-FB689179EFD2` | 21,030 |
| `AMDRadeonX6000Shared` | dyld cache：`/System/Library/Extensions/AMDRadeonX6000Shared.bundle/Contents/MacOS/AMDRadeonX6000Shared` | `x86_64h` (dylib) | `0.0.0` / `0.0.0` | `1AFAA403-56AB-343A-A4A8-5476788137F3` | 757 |
| `Metal.framework` | dyld cache：`/System/Library/Frameworks/Metal.framework/Versions/A/Metal` | `x86_64` (dylib) | `373.7.1` / `373.7.1` | `6F93BBF4-F2EA-3F4B-904D-1E907FAF705A` | 全量反汇编交叉核查 |

> 注：经 `Info.plist` `OSBundleLibraries` 核实，`AMDRadeonX6000.kext` 仅依赖 `IOAcceleratorFamily2`、`IOGraphicsFamily`、`IOPCIFamily`、`IOSurface` 及标准 KPI，**不依赖** `AMDRadeonX6000HWServices.kext` 处理用户态 VM/资源分配。

---

## 3. `IOAcceleratorFamily2.kext` External Methods 全景表

### 3.1 `IOAccelSharedUserClient2`（`IOServiceOpen type = 6`）

分发机制：`externalMethod`（`0x2da22`）专门拦截 `sel 0`（`s_new_resource` @ `0x780a0`）与 `sel 17`（`s_set_resources_purgeable`）；其余全部回落至 `getTargetAndMethodForIndex`（`0x2dbec`），通过 `cmpl $0x15, %edx` 硬限制在 `sSharedMethods`（`0x77cb0`）的 **21 个槽位（`0..20`）** 内。

| Selector | 方法名 | 调用类型 / 标志 | 参数尺寸 (`c0` / `c1`) | 是否涉及 VA / 页表 / Sparse |
|---|---|---|---|---|
| `0` (`0x00`) | `s_new_resource` -> `new_resource` | `StructIStructO` (变长) | `args >= 0x68` / `ret >= 0x58` | **仅整块 BO 创建与固定 VA 提示**（`+0x30/0x38`），不支持零物理后备或页级绑定 |
| `1` (`0x01`) | `delete_resource` | `ScalarIScalarO` | `1` scalar (`resource_id`) / `0` | 仅整块 BO 销毁与释放整段 VA/PTE |
| `2` (`0x02`) | `page_off_resource` | `StructI` (`0x4`) | `0` / `0x8` | 整块 BO 从 VRAM 换出至 SysMem，非 Sparse |
| `3` (`0x03`) | `finish_object_event` | `ScalarIScalarO` | `2` / `0` | 事件同步 |
| `4` (`0x04`) | `set_resource_purgeable` | `ScalarIScalarO` | `2` / `1` | 单个 BO 易失/可回收状态标记 |
| `5` (`0x05`) | `get_surface_info` | `ScalarIScalarO` | `1` / `5` | 查询 Surface 几何信息 |
| `6` (`0x06`) | `get_resource_info` | `ScalarIStructO` | `1` / 变长 | 查询 BO 元数据 |
| `7` (`0x07`) | `create_shmem` | `ScalarIStructO` | `1` / `0x10` | 创建 CPU 侧共享内存（kcmd/seglist） |
| `8` (`0x08`) | `destroy_shmem` | `ScalarIScalarO` | `1` / `0` | 销毁共享内存 |
| `9` (`0x09`) | `get_shared_info` | `StructO` | `0` / `0x10` | 获取 Shared 命名空间信息 |
| `10` (`0x0a`) | `setup_dirty_ring` | `StructO` | `0` / `0x18` | 建立资源脏区间环形缓冲 |
| `11` (`0x0b`) | `process_dirty_commands` | `ScalarIScalarO` | `0` / `0` | 处理脏命令（仅刷缓存/整资源标志，无页表重映射） |
| `12` (`0x0c`) | `allocate_fence_memory` | `StructIStructO` | `0x8` / `0x8` | 分配同步 Fence 内存 |
| `13` (`0x0d`) | `create_mtlevent` | `StructIStructO` | `0x8` / `0x18` | 创建 `IOAccelMTLEvent2` |
| `14` (`0x0e`) | `destroy_mtlevent` | `ScalarIScalarO` | `1` / `0` | 销毁 `IOAccelMTLEvent2` |
| `15` (`0x0f`) | `get_memory_data` | `StructO` | `0` / `0x30` | 查询内存统计 |
| `16` (`0x10`) | `disconnect_peer` | `ScalarIScalarO` | `1` / `0` | 多 GPU Peer 断连 |
| `17` (`0x11`) | `s_set_resources_purgeable` | `StructIStructO` (变长) | 批量 ID / 批量状态 | 批量 BO 可回收状态标记 |
| `18` (`0x12`) | `get_resource_offset` | `StructIStructO` | `0x10` / `0x8` | 查询资源物理偏移 |
| `19` (`0x13`) | `get_allocated_size` | `StructO` | `0` / `0x8` | 查询已分配总字节数 |
| `20` (`0x14`) | `set_resource_owner_identity` | `StructI` | `0x10` / `0` | 设置内存归属任务身份（计费） |

### 3.2 `IOAccelDevice2`（`IOServiceOpen type = 5`）

`getTargetAndMethodForIndex`（`0xd9f2`）通过 `cmpl $0xa, %edx` 硬限制在 `sDeviceMethods`（`0x6fbb0`）的 **10 个槽位（`0..9`）** 内。

| Selector | 方法名 | 参数尺寸 (`c0` / `c1`) | 是否涉及 VA / 页表 / Sparse |
|---|---|---|---|
| `0` (`0x00`) | `get_config` | `0` / `0x40` | 否（设备配置） |
| `1` (`0x01`) | `get_name` | `0` / `0x40` | 否 |
| `2` (`0x02`) | `get_event_machine` | `0` / `0x258` | 否（事件戳共享页与 `resource_private_size`） |
| `3` (`0x03`) | `get_surface_info` | `1` / `0x18` | 否 |
| `4` (`0x04`) | `set_stereo` | `2` / `0` | 否 |
| `5` (`0x05`) | `get_next_global_object_id` | `0` / `0x8` | 否 |
| `6` (`0x06`) | `get_current_trace_filter` | `0` / `0x8` | 否 |
| `7` (`0x07`) | `get_device_info` | `0` / `0x18` | 否 |
| `8` (`0x08`) | `get_next_gid_group` | `0` / `0x10` | 否 |
| `9` (`0x09`) | `set_api_property` | `0x10` / 变长 | 否（API 属性标签） |

### 3.3 `IOAccelCommandQueue`（`IOServiceOpen type = 8`）

`externalMethod`（`0x45748`）通过 `cmpl $0x6, %esi` 硬限制在 `sCommandQueueMethods`（`0x7c770`）的 **6 个槽位（`0..5`）** 内。`AMDRadeonX6000_AMDAccelCommandQueue` 未覆写 `externalMethod` 或 `getTargetAndMethodForIndex`。

| Selector | 方法名 | 参数检查 (`scalarIn / structIn / scalarOut / structOut`) | 是否涉及 VA / 页表 / Sparse |
|---|---|---|---|
| `0` (`0x00`) | `s_set_notification_port` | `0 / 0 / 0 / 0` (async) | 否（注册完成回调端口） |
| `1` (`0x01`) | `s_submit_command_buffers` | `0 / var / 0 / 0` | 否（仅提交通道命令与资源常驻表；见下方 Kernel Command 全集） |
| `2` (`0x02`) | `s_set_priority_and_background` | `0 / 0xc / 0 / 0` | 否 |
| `3` (`0x03`) | `s_get_command_queue_info` | `0 / 0 / 0 / 0x8` | 否 |
| `4` (`0x04`) | `s_set_quality_of_service` | `0 / 0x4 / 0 / 0` | 否 |
| `5` (`0x05`) | `s_set_get_info` | `0 / 0x404 / 0 / 0x8` | 否 |

**`submit_command_buffers` 支持的 `IOAccelKernelCommand` 全集**：
- **`IOAcceleratorFamily2` 基类**（`processSegmentKernelCommand` @ `0x45786` 及 `processSegmentKernelCommands`）：`0` (`DebugLog`)、`1` (Resource stamp/offset 校验)、`2` (`mach_absolute_time`)、`6` (MTLEvent Signal)、`7` (MTLEvent Wait)、`12` (MTLEvent WaitTimeout)。
- **`AMDRadeonX6000` 扩展表**（`AMDAccelCommandQueue::processSegmentKernelCommand` @ `0x9f18`，跳转表 @ `0x159660`，`cmpl $0xa, %eax` 严格 11 项）：
  - `0x10000` `SetSegmentChannel`、`0x10001` `SubmitCommand`、`0x10002` `AndXorFlag`、`0x10003` `CondExec`、`0x10004` `RsrcAndXorFlag`、`0x10005` `RsrcCondExec`、`0x10006` `UpdateFence`、`0x10007` `WaitForFence`、`0x10008` `NoOp`、`0x10009` `GlobalRsrcList`、`0x1000a` `ISAILHash`。
- **结论**：命令队列侧不存在任何 `ResourceState` / `BindSparse` / `UpdatePageTable` 内核命令令牌。

### 3.4 `IOAccelContext2` 及其他 UserClient 完整核查

| UserClient 类 | Selector 范围 | 方法摘要 | 是否涉及 Sparse / 页级映射 |
|---|---|---|---|
| `IOAccelContext2`（`type = 1/2/3/7`） | `0..7`（`sContextMethods` @ `0x6e3a0`）+ `sel 6` (`s_enable_block_fences` @ `0x6e550`) | `finish`, `set_client_info`, `submit_data_buffers`, `get_data_buffer`, `reclaim_resources`, `finish_fence_event`, `enable_block_fences`, `set_background_rendering` | **否** |
| `IOAccel2DContext2` | `0x100..0x102`（`s2DContextMethods` @ `0x6bdc0`） | `set_surface`, `finish`, `blit` | **否** |
| `IOAccelGLContext2` | `0x100..0x105`（`methodDispatchDescs` @ `0x74190`） | `set_surface`, `set_surface_get_config_status`, `set_swap_rect`, `set_swap_interval`, `set_surface_volatile_state`, `read_buffer` | **否** |
| `IOAccelGLDrawableUserClient`（`type = 9`） | `0..5`（`sMethodDispatch` @ `0x6e570`） | Surface 绑定、Swap、SharedEvent、IOSurface MachPort | **否** |
| `IOAccelSurface` / `IOAccelSurfaceMTL`（`type = 0 / 0x20`） | `0..0x12`（`0x7a600` / `0x71260`） | Read/Write Lock、Shape、Scale、Flush、SignalEvent | **否** |
| `IOAccelDisplayPipeUserClient2`（`type = 4`） | `0..17`（`sDisplayMethodDescs` @ `0x7e950`） | 显示管线 Transaction / Gamma / CSC / VBL | **否** |
| `IOAccelMemoryInfoUserClient`（`type = 0x21`） | `0`（`gather_dispatch` @ `0x7ff80`） | 内存诊断信息采集（需私有 Entitlement） | **否** |

### 3.5 `IOAccelResource2` 与 `IOAccelNewResourceArgs` 完整审计

`IOAccelResource2` **不是 `IOUserClient`**，而是由 `IOAccelSharedUserClient2::new_resource`（`sel 0`）在内核内创建并经由 32 位 `resource_id`（`IOAccelNamespace`）引用的 `OSObject`。对其全部路径审计如下：

1. **受支持的 `eIOAccelResType`（`args+0x00`）全集**（`new_resource` 跳转表 @ `0x2c45c` 与 `0x2bbeb..0x2bc9b`）：
   - `0x00`（Shared SysMem）与 `0x40`（Private VRAM）：若 `flags & 0x0800` 且 `parent_id (+0x60) != 0` 走 `newResourceWithParentResourceID`；否则走 `newResourceWithOptions`。
   - `0x01`：`newResourceWithSurface`；`0x03`：`newResourceWithRemoteStorage`；`0x04`：`newResourceWithSurfaceBufferIndex`。
   - `0x80` / `0xc0`：`newResourceWithClientBuffer`（或 `newResourceWithParentResourceID`）；`0x82`：`newResourceWithIOSurface`。
   - **无任何 `VirtualOnly` / `Sparse` / `PRT` 资源类型**，且 `newResourceWithOptions` 入口（`0x21d71`）首条检查即为 `testq %r8, %r8; je 0x21e0b`，**直接拒绝 `size == 0`**。
2. **`IOAccelNewResourceArgs.flags`（`args+0x24`）核查**（`new_resource` + `IOAccelResource2::initialize` @ `0x23c08`）：
   - bit 4 (`0x10`) / bit 5 (`0x20`)：GPU 读/写权限掩码（默认双开 `0x3`）；
   - bit 6 (`0x40`)：强制 VRAM 存在性校验；bit 7 (`0x80`)：清除标志位；
   - bit 10 (`0x400`)：资源状态位；bit 11 (`0x800`)：启用 `+0x60` `parent_resource_id` 走 `newResourceWithParentResourceID`（仅对父 BO 已有 `IOAccelMemory` 做 `parent_va + offset` 静态子视图，**不创建独立页表映射**）；
   - bit 12 (`0x1000`)：分配 `0x90` 同步事件对；bit 13 (`0x2000`)：跳过 `0x10000` 缓存标志合并；
   - bit 14 (`0x4000`)：若 `+0x60 != 0` 且非 Private VRAM，保留源资源的 `IOAccelMemoryMap` 至 `this+0x168`（`fGPUPageTableSourceMap`），仅用于 `pageonIfNeeded`（`0x24d16`）GPU 端换入源缓冲准备，**非页表重映射**；
   - bit 16 (`0x10000`)：计费/统计标记。
3. **固定 GPU VA 提示（`args+0x30 gpu_va_hint`、`args+0x38 gpu_va_len`）**：
   - `new_resource`（`0x2c0f6..0x2c115`）调用 `IOAccelResource2::mapAtAddressLength(hint, len)`（`0x26b52`）-> `IOAccelMemory::createMappingInTaskAtAddressLength()`（`0x2304`）-> `IOAccelMemoryMap::reserveGPUVirtualAddress()`（`0x525ae`）-> `IOAccelRangeAllocator::reserve()`（`0x43910`）。
   - `IOAccelRangeAllocator::reserve()`（`0x4395b..0x4398d`）遍历空闲块链表（`0x58(%r14)`），仅当存在单个空闲区间完整包含 `[start, start + len]` 时才切割分配，否则返回 `false`；**严格禁止任何跨资源 VA 重叠或对已保留区间的局部再绑定**。

---

## 4. `AMDRadeonX6000.kext` VM / 页表 / Resource / Heap 逆向证据

### 4.1 AMD 专属 `externalMethod` / `getTargetAndMethodForIndex` 扩展全集

`AMDRadeonX6000.kext` 仅在以下 5 个子类覆写了 `getTargetAndMethodForIndex`，其余均继承基类：

1. **`AMDRadeonX6000_AMDAccelDevice`（`0xe18e`，表 @ `0x15a7c0`）**：
   - `0x100` `getHardwareInfo`（输出 `0x204` B）
   - `0x101` `getCpuGpuTimes`（输出 `0x10` B）
2. **`AMDRadeonX6000_AMDAccelSharedUserClient`（`0x2195c`，表 @ `0x15db40`，`0x100..0x117` 共 24 项）**：
   - `0x100` `MSAATextureReadWrite`、`0x101` `SurfaceCopy`、`0x102` `getIOSurfaceInfo`、`0x103` `ExpandDcc`、`0x104` `AndXorByteFlag`、`0x105` `RsrcAndXorByteFlag`、`0x106` `RsrcReleaseCondFlag`、`0x107` `CreateVcnContext`、`0x108` `RemoveVcnContext`、`0x109` `SetProfilingMode`、`0x10a` `QkGetInfo`（仅返回常量 `{0x300000001, 0x10e}`）、`0x10b` `SetStableClockMode`、`0x10c` `PowerFeaturesControl`、`0x10d` `LockVMIDForCapture`（仅锁/解采集用 VMID，不修改页表）。
   - `0x10e..0x117`（`QkGetGpuInfo`、`QkChannelSubmit`、`QkChannelCheckStamp`、`QkMemoryAlloc`、`QkMemoryFree`、`QkMemoryMapForCPU`、`QkMemoryUnmapForCPU`、`QkCreateResourceList`、`QkAddResourcesToList`、`QkDestroyResourceList`）：经反汇编逐一确认（`0x22dd8..0x22e4f`），**全部为 3 条指令的发布版空桩**，无条件返回 `0xe00002c7`（`kIOReturnUnsupported`）。
3. **`AMDRadeonX6000_AMDGFX10GLContext`（`0x403d2`，表 @ `0x16a930`）**：`0x200` `readPixelsFBO`、`0x201` `SurfaceCopy`。
4. **`AMDRadeonX6000_AMDAccelCLContext`（`0x3707c`，表 @ `0x1652c0`）**：`0x100` `finish`。
5. **`AMDRadeonX6000_AMDAccelVideoContext`（`0x26de2`，表 @ `0x1607a0`）**：`0x100..0x111` 共 18 项（全部为 VCN 解码/编码、CP 保护通道 `createCPConnection`/`destroyCPConnection`/`submitCPMsg` 与电源管理接口）。

> 注：同时核查了 `AMDRadeonX6000_AMDTPTManager`（`0x2c7e0..0x2d9a2`），其成员方法为 `processDTCVector`、`doMemCopy`、`doDRMDMAMemcpy`，属于 DMA/DRM 吞吐测试（Throughput Test），与页表无关；`AMDAccelResource::processRsrcCmd`（`0x14172`）与 `dirtyVendorCommand`（`0x14248`）仅切换 `'ncpt'`/`'ucpt'` 压缩标志与 `0xff` 整资源标志位，无页级操作。

### 4.2 核心 VM / 页表类架构与反汇编铁证

`AMDRadeonX6000.kext` 的 GPU 虚拟内存核心由以下类构成：
- `AMDRadeonX6000_AMDGFX10VMM`（继承 `AMDHWVMM`）：硬件 VM 管理器，在 `init()`（`0x61132`）硬编码 128 GiB 用户态 VA 孔径 `0x4_0000_0000 .. 0x24_0000_0000` 及 3 级页表（Level 0: 256 MiB / Level 1: 64 KiB / Level 2: 4 KiB）。
- `AMDRadeonX6000_AMDHWVMContext`：每进程页表上下文，通过 `mapVA()`（`0x55158`）-> `mapVMPT()`（`0x54904`）和 `unmapVA()`（`0x555aa`）-> `unmapVMPT()`（`0x55364`）经由 SDMA 刷新 GPU 页表。
- `AMDRadeonX6000_AMDAccelMemoryMap`（继承 `IOAccelMemoryMap`）：将单个 `IOAccelMemory` 绑定到 `AMDHWVMContext` 的唯一桥梁。

#### 证据 1：GFX10 PTE 编码器彻底缺失 PRT 位且强制 `VALID = 1`

`AMDRadeonX6000_AMDGFX10VMM::getPTEValue(eAMD_VMPT_LEVEL, uint64_t phys_addr, VmMapFlags flags, uint32_t frag)`（`0x61b16..0x61b9e`）完整反汇编关键片段：

```asm
0000000000061b1a  movl    %ecx, %eax
0000000000061b1c  shrl    $0x2, %eax
0000000000061b1f  andl    $0x2, %eax                ; bit 1: PTE_SYSTEM
0000000000061b25  shrl    $0x3, %r9d
0000000000061b29  andl    $0x4, %r9d                ; bit 2: PTE_SNOOPED
0000000000061b32  andl    $0x4, %eax                ; -> bit 4: PTE_EXECUTABLE (via leal *4)
0000000000061b38  shll    $0x5, %r10d
0000000000061b3c  andl    $0x60, %r10d              ; bits 5..6: PTE_READABLE | PTE_WRITEABLE
0000000000061b40  movabsq $0xfffffffff000, %r11     ; bits 12..47: phys_addr[47:12]
0000000000061b4d  andl    $0x1f, %r8d
0000000000061b51  shll    $0x7, %r8d                ; bits 7..11: FRAGMENT_SIZE[4:0]
0000000000061b60  incl    %edx                      ; bit 0: PTE_VALID 无条件硬编码置 1!
0000000000061b68  testb   $0x10, %cl
0000000000061b6b  movabsq $0x3000000000000, %rax    ; bits 48..49: MTYPE_UC (3) 或 NC (0)
0000000000061b7c  cmpl    0xb34(%rdi), %esi
0000000000061b82  setb    %r8b
0000000000061b86  shlq    $0x36, %r8                ; bit 54: PDE_PTE (大页叶节点)
0000000000061b8a  shrl    $0x8, %ecx
0000000000061b8d  andl    $0x1, %ecx
0000000000061b90  shlq    $0x3a, %rcx               ; bit 58: MALL_NOALLOC
```

**关键发现**：
- AMD GFX10 硬件 PRT 语义要求 PTE 置为 **`VALID = 0`（bit 0 = 0）且 `PRT = 1`（bit 51 = `0x0008_0000_0000_0000`）**。
- 在 `getPTEValue()` 中，bit 0 被 `incl %edx` 无条件置 `1`，且**全 kext 扫描确认 `0x8000000000000` / `shlq $0x33` 在全部 VMM / VMContext / Hub 函数中出现次数为 0**。

#### 证据 2：卸载页表直接清零触发硬件 `VM_FAULT`

`AMDRadeonX6000_AMDHWVMContext::unmapVMPT()`（`0x554c8..0x554e0`）：

```asm
00000000000554c8  movl    %esi, %esi
00000000000554ca  shlq    $0x3, %rsi
00000000000554ce  addq    0x20(%r9), %rsi
00000000000554d2  movq    %r15, %rdi
00000000000554d5  movq    %r13, %rdx                ; count
00000000000554d8  xorl    %ecx, %ecx                ; pte_value = 0 (VALID=0, PRT=0!)
00000000000554da  xorl    %r8d, %r8d                ; step = 0
00000000000554dd  xorl    %r9d, %r9d
00000000000554e0  callq   AMDHWVMContext::updateContiguousPTEsWithDMAUsingAddr(...)
```

任何未映射区间对应的 PTE 恒为 `0`，GPU 着色器访问将立即触发 GCHub/MMHub 硬件 `VM_FAULT` 中断（`AMDHWVMM::vmFaultInterruptCallback` @ `0x56a9c`），并记录诊断日志后触发 GPU 复位。

#### 证据 3：页表映射与整块 `IOAccelMemoryMap` / `IOAccelResource2` 生命周期硬绑定

`AMDRadeonX6000_AMDAccelMemoryMap::commitIntoGPUPageTable()`（`0x3a862..0x3a8d5`）：

```asm
000000000003a89b  movq    0x260(%rax), %r15         ; task->fVMContext
000000000003a8a2  movq    0x98(%rbx), %r12          ; map->fGPUVirtualAddress (整块起始 VA)
000000000003a8ac  movq    0x18(%rbx), %r13          ; map->fMemory (整块 IOAccelMemory*)
000000000003a8b3  callq   *0x168(%rax)              ; length = this->getLength() (整块长度)
000000000003a8c8  xorl    %ecx, %ecx                ; memory_offset = 0 (永远从 0 起映射整块!)
000000000003a8d1  callq   *0x120(%r10)              ; vmCtx->mapVA(va, mem, 0, length, flags)
```

对应地，`releaseFromGPUPageTable()`（`0x3a96a..0x3a9c8`）同样以整块 `(this+0x98, this->getLength())` 调用 `vmCtx->unmapVA()`；`IOAccelMemoryMap::release_pte()`（`0x52488`）仅在对象销毁/驱逐时整块调用。

至于 kext 中唯一存在的 `AMDAccelMemoryMap::remap()`（`0x3ab78`），交叉引用扫描证实其**唯一调用者**是 `AMDAccelTask::remapMappings()`（`0x38cfa`），而 `remapMappings()` 的**唯一调用者**是 `AMDGFX10CLContext::remapBuffers()`（`0x421dc`）——这是 OpenCL 专属的内部缓冲打包辅助（将多个整块 CL BO 打包迁移到连续 VA 段），既不接受 64 KiB 子页偏移，也未向任何用户态 selector 或 `IOAccelCommandQueue` 暴露。

### 4.3 对核心问题 (a) 与 (b) 的明确回答

- **问题 (a)**：*用户态能否通过任何 `IOConnectCall*Method` 保留一块 GPU VA 区间，并对其中单个 64 KiB page 动态绑定/解绑物理后备内存或置为 PRT？*  
  **绝对不能。** 既无保留纯虚拟 VA 区间的 selector 或 `IOAccelNewResourceArgs` 类型，也无子页绑定/替换接口，内核 PTE 编码器更是从代码层面彻底缺失 GFX10 PRT 位（bit 51）。
- **问题 (b)**：*GPU 页表映射是否完全被内核绑死在整块 `IOAccelResource`（BO）的创建与销毁生命周期里，用户态无法做细粒度页级重映射？*  
  **是的。** 每个 `IOAccelResource2` 绑定单个 `IOAccelMemoryMap`，`commitIntoGPUPageTable` 与 `releaseFromGPUPageTable` 始终以 `(va, offset=0, total_length)` 整块提交或清零页表，且 `IOAccelRangeAllocator::reserve` 强制所有映射 VA 严格互斥。

---

## 5. `AMDRadeonX6000MTLDriver` 与 `IOAccelerator.framework` 交叉验证

### 5.1 `IOAccelerator.framework` 全量导出审计

对提取自 dyld shared cache 的 `IOAccelerator`（`487.4.4`，共 493 个符号、约 170 个导出 `T` 函数）进行全量枚举：
- 仅封装第 3 节已列出的 `IOAccelDevice*`、`IOAccelShared*`、`IOAccelResource*`、`IOAccelCommandQueue*`、`IOAccelContext*`、`IOAccelGLDrawable*`、`IOAccelDisplayPipe*` 与 `IOAccelMTLEvent`；
- **不存在**任何 `Sparse`、`Virtual`、`PageTable`、`Remap`、`Alias` 或 `ResourceState` 函数。

### 5.2 `AMDRadeonX6000MTLDriver`（Navi 1x / 2x）真实实现反汇编证据

Apple 官方 AMD Metal 驱动（`7.1.8` / `7.0.1`）在 Navi 22/23（`GFX10_MtlDevice` -> `GFXAAMD_MtlDevice` -> `MTLIOAccelDevice` -> `_MTLDevice`）上的真实实现**全部为硬编码不支持空桩**，底层**未调用任何隐藏 `IOAccel` selector**：

```asm
; 1. -[GFXAAMD_MtlDevice sparseTileSizeWithTextureType:pixelFormat:sampleCount:]
00007ffb110f82dc  pushq   %rbp
00007ffb110f82dd  movq    %rsp, %rbp
00007ffb110f82e0  movq    %rdi, %rax
00007ffb110f82e3  vxorps  %xmm0, %xmm0, %xmm0
00007ffb110f82e7  vmovups %xmm0, (%rdi)         ; width=0, height=0
00007ffb110f82eb  movq    $0x0, 0x10(%rdi)      ; depth=0
00007ffb110f82f4  retq

; 2. -[GFXAAMD_MtlDevice sparseTileSizeInBytesForSparsePageSize:]
00007ffb110f82f5  pushq   %rbp
00007ffb110f82f6  movq    %rsp, %rbp
00007ffb110f82f9  xorl    %eax, %eax            ; return 0
00007ffb110f82fc  retq

; 3. -[GFXAAMD_MtlCmdBuffer resourceStateCommandEncoder]
00007ffb1117b51b  pushq   %rbp
00007ffb1117b51c  movq    %rsp, %rbp
00007ffb1117b51f  xorl    %eax, %eax            ; return nil
00007ffb1117b522  retq

; 4. -[GFXAAMD_MtlTexture isSparse]
00007ffb11227235  pushq   %rbp
00007ffb11227236  movq    %rsp, %rbp
00007ffb11227239  xorl    %eax, %eax            ; return NO
00007ffb1122723c  retq
```

- **零 `ResourceStateCommandEncoder` / `updateTextureMapping` 实现**：全镜像 21,030 个符号中不存在任何 `ResourceStateCommandEncoder` 类或 `updateTextureMapping*` 方法（注：镜像中出现的 `Addr::V1::Lib::ComputePrtInfo` 等符号仅为静态链接的上游 AMD AddrLib 死代码，未被 Metal 驱动调用）。
- **`MTLHeap` 的真实实现（`GFXAAMD_MtlHeap` / `MTLIOAccelHeap`）**：
  - `-[GFXAAMD_MtlHeap initInternalWithDevice:withDescriptor:]`（`0x7ffb11174c97`）构造标准 `0x988` 字节 `IOAccelNewResourceArgs`（`type = 0x00` 或 `0x40`，`flags = 0x40`，`amd_buf_flags = 0x1000`），通过 `MTLIOAccelHeap` 一次性分配**单块完整物理常驻的 `IOAccelResource`**；
  - `-[GFXAAMD_MtlHeap newBufferWithLength:options:atOffset:]`（`0x7ffb11175054`）调用 `-[MTLIOAccelHeap newSubResourceAtOffset:withLength:alignment:options:]`（`Metal` @ `0x7ff80f641ef5`），仅做偏移/对齐边界检查后直接返回同一底层 `_resource` 的引用（用户态纯字节偏移子分配），**不涉及任何内核 VA 映射或页表操作**。

### 5.3 `Metal.framework` 上层双重门控交叉确认

- `-[_MTLDevice sparseTexturesSupport]`（`0x7ff80f58940b`）：查询 `supportsFamily:0x3ee`（`MTLGPUFamilyApple6`），AMD 返回 `0`。
- `-[_MTLDeviceFeatureQueries familySupportsSparseTextures]`（`0x7ff80f666773`）、`familySupportsSparseHeaps`（`0x7ff80f6667a6`）、`familySupportsHeapWithAddressRanges`（`0x7ff80f666516`）、`familySupportsMTL4PlacementSparse`（`0x7ff80f6671f3`）、`familySupportsSparseDepthAttachments`（`0x7ff80f66738b`）：全部先校验 `isAGX != 0` 再校验 Apple GPU Family（`0x3ed..0x3f0`），对所有 AMD/Intel Mac（`isAGX == 0`）无条件返回 `NO`。
- `-[_MTLDevice supportsPlacementSparse]`（`0x7ff80f58f614`）：直接发送 `doesNotRecognizeSelector:` 并返回 `0`。

---

## 6. 与 Linux `amdgpu.ko` / Mesa RADV `has_sparse` 及 `vkd3d-proton` 需求逐项差距对照表

对照 Mesa RADV（`third_party/mesa/src/amd/vulkan/radv_physical_device.c:1110,2012` 与 `winsys/amdgpu/radv_amdgpu_bo.c:168..265`）以及 `vkd3d-proton` 对 D3D12 `TiledResourcesTier >= 2` / `max_feature_level >= 12_0` 的判定要求：

| 能力 / 判定项 | Linux `amdgpu.ko` + Mesa RADV 实现机制 | macOS `IOAccelerator` + `AMDRadeonX6000.kext` 现状 | 差距性质 |
|---|---|---|---|
| **纯虚拟 VA 空间保留** (`RADEON_FLAG_VIRTUAL`) | `AMDGPU_VA_OP_MAP` (`bo_handle=0`, `AMDGPU_VM_PAGE_PRT`) 保留连续 VA 区间并预填 PRT PTE | **完全缺失**：`newResourceWithOptions` 拒绝 `size=0`；无无物理后备的 VA 保留接口 | **内核硬缺口** |
| **硬件 PRT 语义** (`sparseResidencyNonResidentStrict`：读返回 0、写丢弃) | `amdgpu_vm` 设置 GFX10 PTE bit 51 (`AMDGPU_PTE_PRT`) 且 `VALID=0` | **完全缺失**：`AMDGFX10VMM::getPTEValue` 强制 `VALID=1` 且零处设置 bit 51；`unmapVMPT` 写全 `0` 触发 `VM_FAULT` | **内核硬缺口** |
| **64 KiB 页级动态绑定/解绑** (`sparseBinding` / `vkQueueBindSparse`) | `radv_amdgpu_winsys_bo_virtual_bind` 调用 `AMDGPU_VA_OP_REPLACE` 对任意 64 KiB 偏移原子替换 PTE | **完全缺失**：`mapVA`/`unmapVA` 仅支持整块 `IOAccelMemoryMap`（`offset=0, length=total`），无任何用户态重绑定 selector 或 kcmd | **内核硬缺口** |
| **稀疏缓冲区** (`sparseResidencyBuffer`) | 依赖 `RADEON_FLAG_VIRTUAL` + 64 KiB `AMDGPU_VA_OP_REPLACE` + PRT | **不可实现**（缺上述三项全部前提） | **内核硬缺口** |
| **稀疏 2D 纹理** (`sparseResidencyImage2D`) | 依赖 `RADEON_FLAG_VIRTUAL` + AddrLib `SW_64KB_*_X` 瓦片布局 + 按瓦片 `AMDGPU_VA_OP_REPLACE` + PRT | **不可实现**（AddrLib/RDNA2 硬件虽支持 64 KiB 瓦片布局，但无页表逐瓦片映射与 PRT） | **内核硬缺口** |
| **跨 BO 内存别名** (`sparseResidencyAliased`) | 同一物理 `bo_handle` 可经多次 `AMDGPU_VA_OP_REPLACE` 映射到多个不同虚拟地址/多个稀疏资源 | **不可实现**：`IOAccelRangeAllocator::reserve` 强制互斥，且无将同一物理内存子页同时映射至多处 VA 的接口（`MTLHeap` 仅限单一连续 BO 内偏移复用） | **内核硬缺口** |
| **标准 2D 瓦片块形** (`residencyStandard2DBlockShape`) | RADV 随 `has_sparse` 开启，依赖硬件 GFX10 标准 64 KiB block shape + 上述稀疏页表能力 | 硬件支持，但无稀疏绑定载体，无法单独对外启用 | **依赖前置硬缺口** |
| **`VK_QUEUE_SPARSE_BINDING_BIT`** | `radv_physical_device.c:3176` 由 `pdev->info.has_sparse` 门控 | AccelVK 置 `false`（正确） | **受上述硬缺口锁死** |
| **`vkd3d-proton` `TiledResourcesTier >= 2` 判定** | 要求同时具备 `sparseBinding && sparseResidencyBuffer && sparseResidencyImage2D && sparseResidencyAliased && residencyStandard2DBlockShape`（Tier 2 为 D3D12 `FL 12_0` 规范强制下限） | 全 5 项均不满足 -> `TiledResourcesTier = 0` -> `vkd3d-proton` 自动将 `max_feature_level` 下调至 `D3D_FEATURE_LEVEL_11_1` | **直接连锁影响** |

---

## 7. 工程可行性与路线建议（内核硬边界下的架构对策）

### 7.1 内核硬边界总结与红线确认

1. **不可在 AccelVK 用户态绕过**：RDNA2 硬件虽然在硅片层面原生支持 64 KiB PRT 与多级 VMPT，但 GPU 页表物理内存完全由内核 `AMDRadeonX6000_AMDHWVMM` 独占管理并由内核侧 SDMA 写入。在不违反 `AGENTS.md` “免 Kext、纯用户态、不修改系统 `.kext`”红线的前提下，用户态**绝对无法**补齐 PRT 与 64 KiB 动态页表重映射。
2. **严禁在 `radv_ioaccel_winsys.c` 伪造 `has_sparse = true`**：
   - 若仅欺骗 `has_sparse = true` 而不改变页表，任何调用 `vkCreateBuffer`/`vkCreateImage` 带 `VK_BUFFER_CREATE_SPARSE_BINDING_BIT` / `VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT` 的应用会在 `vkQueueBindSparse` 失败（`VK_ERROR_FEATURE_NOT_PRESENT`）或直接访问未映射 VA 引发 `VM_FAULT` -> GPU hang/reset。
   - 即便试图在用户态把“稀疏资源整体退化为全量物理分配 BO”来伪装，也会瞬间破坏两大硬语义：(a) 现代游戏常创建数 GB–数十 GB 虚拟稀疏纹理池（如 Virtual Texture / Nanite / MegaTexture），全量实体分配会直接 OOM；(b) 无法满足 `sparseResidencyAliased` 跨堆动态重绑定及未绑定页读 0 写丢弃语义。

### 7.2 面向 Port86 / 兼容层的“用户零手动配置”架构建议

由于 UE5 等现代 D3D12 引擎触发降级 SM5、跳过启动 PSO 预编译的直接诱因，并非“游戏启动阶段真的依赖 `TiledResourcesTier 2` 硬件稀疏纹理”，而是 **`vkd3d-proton` 严格遵循微软 D3D12 规格，将 `TiledResourcesTier < 2` 与 `D3D_FEATURE_LEVEL_12_0` 强绑定**（进而拖累 `ShaderModel 6.x` 与现代 D3D12 渲染路径检测）。建议在 **Port86 + 兼容层（而非 AccelVK 驱动本体）** 采用以下分层、零用户手动配置的工程路线：

1. **职责边界清晰解耦**：
   - **AccelVK (`libvulkan_radeon.dylib`)**：保持 `info->has_sparse = false`（100% 诚实、符合 Vulkan 规范与主机 GPU 安全熔断原则）。
   - **Port86 运行时 / 兼容层**：负责识别后端为 AccelVK（例如通过 ICD 路径或 Vulkan 物理设备特征：AMD RDNA2 + macOS + `sparseBinding == VK_FALSE`），对 D3D12 翻译层执行自动化策略管理，**用户无需手动填写环境变量**。

2. **Port86 内置自动化策略矩阵（零手动配置）**：
   - **第一层：自动 `vkd3d-proton` 特性分级协商（开箱默认）**
     - 当 Port86 检测到当前运行后端为 AccelVK 且处于 macOS 无 Sparse 内核边界时，自动为兼容层注入/协商受控的 Feature Level 覆盖策略（如针对已验证不依赖真实 Tiled Resources 的 UE5 / DX12 引擎自动启用 `VKD3D_FEATURE_LEVEL=12_0` 或由 Port86 维护的轻量引擎/游戏 Profile 表，同时允许显式覆盖），解除 `11_1` 锁死，恢复 SM6 与启动 PSO 预编译路径。
   - **第二层：`vkd3d-proton` 定制补丁的“诚实能力报告 + 优雅保护”（治本方案）**
     - 在 Port86 随附的 `vkd3d-proton` 构建中，将 **`max_feature_level >= 12_0` 的判定与 `TiledResourcesTier >= 2` 解耦**（仅在检测到 macOS AccelVK 无 `sparseBinding` 标志时触发）：
       - 对外正常放行 `D3D_FEATURE_LEVEL_12_0`（及 `12_1` 视其他硬件特性满足情况），使 UE5 等引擎正常进入 SM6 + PSO 预编译管线；
       - **同时仍然诚实向游戏报告 `D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED (0)`**！这样遵守规范的引擎（包括 UE5 的 Streaming Virtual Texture / DirectStorage 路径）会自动关闭仅在 Tier 1/2 才启用的 `CreateReservedResource` / `UpdateTileMappings` 代码分支，回退到常规纹理/流式加载路径，而**不会**错误认为支持 Tiled Resources 去调用 `UpdateTileMappings`。
     - 对极少数不查 `TiledResourcesTier` 直接硬调 `ID3D12Device::CreateReservedResource` 的应用：在 `vkd3d-proton` 中记录一次性明确诊断日志并按配置返回标准 `E_NOTIMPL` / `E_INVALIDARG`（而非崩溃或触发 GPU `VM_FAULT`），便于 Port86 自动归档到兼容性黑名单并自动切回安全 Profile。
   - **第三层：可观测性与自动回退闭环**
     - 在 Port86 启动器日志中记录每次运行的 `has_sparse`、`TiledResourcesTier`、`D3D_FEATURE_LEVEL` 及是否命中 `CreateReservedResource` 调用，使整个兼容策略对终端用户完全透明、零手动配置、且零 GPU reset 风险。

---

## 附：本次只读审计中间产物清单（均位于 `/tmp/accelvk_sparse_audit/`）

- `ioaccel_kext_syms.txt` / `amd_x6000_kext_syms.txt`：两份系统 kext 完整反修饰符号表
- `ioaccel_full.asm` / `amd_x6000_full.asm`：两份系统 kext 完整反汇编
- `extracted/{IOAccelerator,AMDRadeonX6000MTLDriver,AMDRadeonX6000Shared,Metal}`：从本机 `dyld_shared_cache_x86_64h` 只读提取的用户态镜像
- `amd_mtl_full.asm` / `metal_full.asm` / `ioaccel_fw_full.asm`：用户态驱动与框架完整反汇编
- `SPARSE_RESIDENCY_FEASIBILITY_REPORT.md`：本调查报告

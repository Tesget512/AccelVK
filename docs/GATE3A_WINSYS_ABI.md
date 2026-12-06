# AccelVK Gate 3A — Mesa `winsys/ioaccel` 核心内核原语 ABI 实证规格

> **验证日期**：2026-12-07  
> **实机环境**：macOS `26.7.2` (Build `25G332`, x86_64) + AMD Radeon RX 6750 GRE 12GB (`AMDRadeonX6000_AMDNavi23GraphicsAccelerator`)  
> **验收结果**：4/4 原语全部实机一次通过，`recoveryCount` 全程 `0 -> 0`，零 `Metal.framework` 链接。

---

## 1. `getHardwareInfo` (`sel 0x100`, 516 字节) 与 `struct radeon_info` 映射

调用目标：`IOConnectCallStructMethod(IOAccelDeviceGetConnect(dev), 0x100, NULL, 0, raw, &516)`，配合 `IOAccelDeviceGetConfig64(dev, ...)` 与 `ioreg`。

### 1.1 实机 RX 6750 GRE 12GB 精确字段映射表（反汇编 + 实机交叉验证）

| 偏移 (`raw`) | 类型 | 实机实测值 | 含义 / 对应 Mesa `struct radeon_info` |
|---|---|---|---|
| `+0x000` | `uint16_t` | `0x73df` | `pci_id` (`deviceID`, Navi 22/23) |
| `+0x002` | `uint16_t` | `0x00e5` | `pci_rev_id` (`0xE5`) |
| `+0x008` | `uint32_t` | `0x0000003c` (60) | AMD 内部架构/芯片族 ID |
| `+0x018` | `uint64_t` | `8` | `numRasterPipe` (`max_render_backends` = 8 RB = 64 ROPs) |
| `+0x020` | `uint64_t` | `10` | `numShaderPipes` (`max_cu_per_sh` = 10 CU/SA) |
| `+0x028..+0x040` | `4 × uint64_t` | `0x3ff, 0x3ff, 0x3ff, 0x3ff` | 每 Shader Array 的活跃 CU 位掩码（`cu_mask[se][sa]`，4 × 10 = **40 CU**） |
| `+0x088` | `uint32_t` | `2` | `max_se`（Shader Engine 数量 = 2） |
| `+0x090` | `uint32_t` | `2` | `max_sa_per_se`（每 SE 的 Shader Array 数 = 2） |
| `+0x094` | `uint32_t` | `40` | `num_cu`（活跃 CU 总数 = 40，与 RX 6750 GRE 12GB 完全吻合） |
| `+0x098` | `uint32_t` | `0x000000ff` | 活跃 RB 位掩码（8 RB 全开） |
| `+0x0a0` | `uint32_t` | `0x00000344` | **GFX10.3 `GB_ADDR_CONFIG` 真实硬件值**（16 pipes / 256 B interleave / `MAX_COMPRESSED_FRAGS=2` / 8 packers；Gate 5C-1 校准） |
| `+0x0c0` | `uint64_t` | `10000` | `refClkFreq`（100 MHz，单位 10 kHz） |
| `+0x0c8` | `uint64_t` | `272500` | `sysClkFreq`（`max_gpu_freq_mhz` ≈ 2725 MHz） |
| `+0x0d0` | `uint64_t` | `100000` | `memClkFreq`（1000 MHz） |
| `+0x0d8` | `uint64_t` | `10000` | `cgRefClkFreq`（100 MHz） |
| `+0x0e8` | `uint32_t` | `6` | 显存通道数（6 × 32-bit） |
| `+0x0ec` | `uint32_t` | `192` | `vram_bit_width`（192-bit GDDR6 显存位宽） |
| `+0x120` | `uint32_t` | `0x2a00126a` | 辅助内存/配置字段（非 GFX10 `GB_ADDR_CONFIG`） |
| `GetConfig64` | `uint64_t` | `12770627584` (12179 MiB) | `vram_size`（约 12 GB）；`u64[3] = 12868124672` (12272 MiB) |

### 1.2 客户端固定 GPU VA 指定（`gpu_va_hint`）实证
- 在 `amd_new_resource_args_t` 的 `+0x30` (`gpu_va_hint`) 与 `+0x38` (`gpu_va_len`) 传入 `0x0000000800000000ULL` / `4096` 时，`IOAccelResourceCreate` **精确返回 `gpu_va = 0x0000000800000000`**（**HONORED**）。
- 工程意义：Mesa `RADV` 的 `util_vma_heap` 用户态虚拟地址管理器、`VK_KHR_buffer_device_address` (capture/replay) 与确定性 VA 布局可直接落地到 `winsys/ioaccel`。

---

## 2. Device-Local Private VRAM BO (`type=0x40`) 与 SDMA v5 线性拷贝

### 2.1 Private VRAM `IOAccelNewResourceArgs` (`0x988` 字节) 关键偏移
（反汇编自 `-[MTLIOAccelBuffer initWithDevice:...]`、`-[MTLIOAccelResource initWithDevice:...]` @ `0x7ff80f47cad8` 及 `-[GFXAAMD_MtlBuffer initInternalWithDevice:...]`，已实机验证）

| 偏移 | 字段 | Shared SysMem | Private VRAM (Device-Local) |
|---|---|---|---|
| `+0x00` | `type` (`u32`) | `0x00` | **`0x40`** |
| `+0x10` / `+0x50` | `vid_mem_size` / `vid_mem_size2` (`u64`) | `0` | **`aligned_size`** |
| `+0x18` / `+0x58` | `sys_mem_size` / `sys_mem_size2` (`u64`) | `aligned_size` | **`aligned_size`**（内核强检用作 VRAM 换出后备尺寸，不可为 0） |
| `+0x24` | `flags` (`u32`) | `0x0040` | **`0x2470`**（`0x2000` Private/NoCPU \| `0x0430` \| `0x0040`） |
| `+0x6a` | `amd_storage_cls` (`u8`) | `0x00` | **`0x04`** |
| `+0xa8` | `amd_vid_mem_size` (`u64`) | `0` | **`aligned_size`** |
| `+0x100` | `amd_is_vram` (`u32`) | `0` | **`1`** |
| `+0x104` | `amd_buf_flags` (`u32`) | `0x1000` | `0x1000` |

- 实机返回特征：`IOAccelResourceGetDataBytes()` 返回 `NULL` (`0x0`)，`IOAccelResourceGetGPUVirtualAddress()` 返回有效 64 位 GPU 虚拟地址。

### 2.2 GFX10 SDMA v5 线性拷贝包（`channel_idx=3` = SDMA0）
- 7-DWORD 标准线性拷贝包：`dw[0] = 0x00000001` (`SDMA_OPCODE_COPY`, linear, forward)、`dw[1] = copy_bytes - 1`、`dw[2] = 0`、`dw[3..4] = src_gpu_va`、`dw[5..6] = dst_gpu_va`；`SDMA_OPCODE_NOP = 0x00000000`（1 DW）。

---

## 3. 多组 `IOAccelResourceGroup` 链式拼接（`> 6` 资源）

- `IOAccelSegmentResourceList::initWithSharedResourceList` (`IOAcceleratorFamily2` @ `0x33b20`–`0x33bf3`) 按 `0x58`（88 字节）步长线性遍历 `0 .. resource_group_count - 1` 组：
  - 每组 `count <= 6`；
  - 所有组 `count` 之和必须**严格等于** `ioaccel_seg_rsrc_hdr_t.total_resources`；
  - `next_group` 仅用于用户态链表（内核线性步进不依赖，置 `g + 1` 或末组 `0xFFFF`）。
- 实机已验证 10 资源（2 组 `6 + 4`）单次提交 8/8 `PKT3_WRITE_DATA` 精确写回（`742 us`）。

---

## 4. `IOAccelMTLEvent` 与 `seglist_shmem` 多块容器格式（跨队列同步）

### 4.1 创建与销毁（`IOAccelSharedUserClient2`）
- **创建 (`sel=13`)**：输入 `uint64_t options`（8 B，传 `0`）；输出 24 B `{ uint32_t event_name; uint32_t pad; uint64_t global_trace_id; uint64_t options; }`。
- **销毁 (`sel=14`)**：输入 1 个 scalar `event_name`。

### 4.2 `seglist_shmem` 标签多块格式（`IOAccelCommandQueue::process_command_buffer` @ `0x47165`–`0x47316`）
`seglist_shmem` 由连续的 16 字节头 `{ uint64_t seglist_id; uint32_t count; uint32_t flags_or_len; }` 块组成：
- **`flags_or_len` 位 31 (`0x80000000`)**：`END_OF_LIST`，置位表示当前块为最后一块。
- **`flags_or_len` 位 30 == 0（普通 GPU 段块）**：低 30 位为该块精确字节总长（必须 `>= 0x10` 且 8 字节对齐：`0x10 + 0x18 + num_groups * 0x58`）；`count = segment_count`。
- **`flags_or_len` 位 30 == 1 且低 30 位 == 1（`0x40000001` / 末块 `0xC0000001`，内核命令专用块）**：
  - `count = num_ranges`，紧跟 `count` 个 8 字节 `{ uint32_t start_offset; uint32_t end_offset; }`，指向 `kcmd_shmem` 中的 `IOAccelKernelCommand` 区间；
  - 由 `IOAccelCommandQueue::processKernelCommand` (`0x4642a`) 执行 **24 字节**事件命令 `{ uint32_t type; uint32_t size=0x18; uint32_t event_name; uint32_t reserved=0; uint64_t value; }`：
    - `type = 6`：Signal Event（`encodeKernelSignalEventCommandArgs:value:`）；
    - `type = 7`：Wait Event（`encodeKernelWaitEventCommandArgs:value:`）；
    - `type = 12`：Wait Event with Timeout（`reserved` 高 16 位即 `+0x0e` 为 `uint16_t timeout_ms`）。

- **实机跨队列同步铁证**：Queue A (`SDMA0` 拷贝至 VRAM + 尾部 `0xC0000001` `Signal(1)`) 与 Queue B (头部 `0x40000001` `Wait(1)` + `Compute` 读 VRAM 异或输出) 零 CPU 阻塞连续提交，硬件时间戳实证 `QueueB.start (34891419115429) > QueueA.end (34891404765961)`，64/64 数据精确匹配。

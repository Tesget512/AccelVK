/*
 * AccelVK Clean-Room IOAccelerator Winsys Core (macOS x86_64)
 *
 * SPDX-License-Identifier: MIT
 */

#include "radv_ioaccel_winsys.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ac_linux_drm.h"
#include "addrlib/src/amdgpu_asic_addr.h"
#include "util/u_math.h"
#include "util/u_memory.h"

_Static_assert(sizeof(radv_ioaccel_new_rsrc_args_t) == RADV_IOACCEL_NEW_RESOURCE_ARGS_SIZE,
               "radv_ioaccel_new_rsrc_args_t size mismatch");
_Static_assert(sizeof(radv_ioaccel_submit_args_t) == 32, "submit args size mismatch");
_Static_assert(sizeof(radv_ioaccel_seglist_hdr_t) == 0x10, "seglist hdr size mismatch");
_Static_assert(sizeof(radv_ioaccel_kcmd_range_t) == 8, "kcmd range size mismatch");
_Static_assert(sizeof(radv_ioaccel_seg_rsrc_hdr_t) == 0x18, "seg rsrc hdr size mismatch");
_Static_assert(sizeof(radv_ioaccel_rsrc_group_t) == 0x58, "rsrc group size mismatch");
_Static_assert(sizeof(radv_ioaccel_kcmd_event_t) == 0x18, "kcmd event size mismatch");
_Static_assert(sizeof(radv_ioaccel_mtlevent_t) == 0x18, "mtlevent size mismatch");

bool
radv_ioaccel_api_load(radv_ioaccel_api_t *api)
{
   memset(api, 0, sizeof(*api));
   api->lib = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator", RTLD_NOW);
   if (!api->lib) {
      fprintf(stderr, "radv-ioaccel: dlopen IOAccelerator failed: %s\n", dlerror());
      return false;
   }

#define LOAD_SYM(field, type, name)                                                         \
   do {                                                                                     \
      api->field = (type)dlsym(api->lib, name);                                             \
      if (!api->field) {                                                                    \
         fprintf(stderr, "radv-ioaccel: dlsym(%s) failed\n", name);                         \
         dlclose(api->lib);                                                                 \
         memset(api, 0, sizeof(*api));                                                      \
         return false;                                                                      \
      }                                                                                     \
   } while (0)

   LOAD_SYM(dev_create, pfn_IOAccelDeviceCreate, "IOAccelDeviceCreate");
   LOAD_SYM(dev_connect, pfn_IOAccelDeviceGetConnect, "IOAccelDeviceGetConnect");
   LOAD_SYM(dev_get_config64, pfn_IOAccelDeviceGetConfig64, "IOAccelDeviceGetConfig64");
   LOAD_SYM(sh_create, pfn_IOAccelSharedCreate, "IOAccelSharedCreate");
   LOAD_SYM(sh_connect, pfn_IOAccelSharedGetConnect, "IOAccelSharedGetConnect");
   LOAD_SYM(shmem_new, pfn_IOAccelSharedCreateDeviceShmem, "IOAccelSharedCreateDeviceShmem");
   LOAD_SYM(shmem_del, pfn_IOAccelSharedDestroyDeviceShmem, "IOAccelSharedDestroyDeviceShmem");
   LOAD_SYM(res_create, pfn_IOAccelResourceCreate, "IOAccelResourceCreate");
   LOAD_SYM(res_gpuva, pfn_IOAccelResourceGetGPUVA, "IOAccelResourceGetGPUVirtualAddress");
   LOAD_SYM(res_cpu, pfn_IOAccelResourceGetDataBytes, "IOAccelResourceGetDataBytes");
   LOAD_SYM(res_cshared, pfn_IOAccelResourceGetClientShared, "IOAccelResourceGetClientShared");
   LOAD_SYM(cq_create, pfn_IOAccelCommandQueueCreateWithQoS, "IOAccelCommandQueueCreateWithQoS");
   LOAD_SYM(cq_setdq, pfn_IOAccelCommandQueueSetDispatchQueue, "IOAccelCommandQueueSetDispatchQueue");
   LOAD_SYM(cq_submit, pfn_IOAccelCommandQueueSubmitCommandBuffers, "IOAccelCommandQueueSubmitCommandBuffers");
#undef LOAD_SYM

   return true;
}

void
radv_ioaccel_api_unload(radv_ioaccel_api_t *api)
{
   if (api->lib)
      dlclose(api->lib);
   memset(api, 0, sizeof(*api));
}

static io_service_t
find_amd_ioaccelerator_service(void)
{
   io_iterator_t iter = 0;
   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &iter) != kIOReturnSuccess)
      return 0;

   io_service_t found = 0;
   io_service_t svc = 0;
   while ((svc = IOIteratorNext(iter)) != 0) {
      io_name_t cls_name = {0};
      IOObjectGetClass(svc, cls_name);
      if (strstr(cls_name, "AMDRadeonX6000") || strstr(cls_name, "AMD")) {
         found = svc;
         break;
      }
      IOObjectRelease(svc);
   }
   IOObjectRelease(iter);
   return found;
}

static void
read_ioreg_model_name(io_service_t svc, char *dst, size_t dst_size)
{
   snprintf(dst, dst_size, "AMD Radeon (IOAccelerator)");
   CFTypeRef prop = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR("model"), kCFAllocatorDefault,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
   if (!prop)
      return;

   if (CFGetTypeID(prop) == CFDataGetTypeID()) {
      CFIndex len = CFDataGetLength((CFDataRef)prop);
      if (len > 0) {
         size_t copy_len = (size_t)len < dst_size - 1 ? (size_t)len : dst_size - 1;
         memcpy(dst, CFDataGetBytePtr((CFDataRef)prop), copy_len);
         dst[copy_len] = '\0';
      }
   } else if (CFGetTypeID(prop) == CFStringGetTypeID()) {
      CFStringGetCString((CFStringRef)prop, dst, (CFIndex)dst_size, kCFStringEncodingUTF8);
   }
   CFRelease(prop);
}

static uint32_t
resolve_external_rev(uint16_t pci_id, uint32_t raw_rev)
{
   /* Navi 22 (RX 6700 XT / 6750 XT / 6750 GRE 12GB): PCI 0x73d0..0x73df.
    * On Hackintosh configurations using NootRX, AMDRadeonX6000_AMDNavi23GraphicsAccelerator
    * may report external_rev 0x3c (Navi 23) for 0x73df silicon; map to NAVI22 (0x32).
    */
   if (pci_id >= 0x73d0u && pci_id <= 0x73dfu)
      return 0x32u;
   if (pci_id >= 0x73a0u && pci_id <= 0x73bfu)
      return 0x28u; /* NAVI21 */
   if (pci_id >= 0x73e0u && pci_id <= 0x73ffu)
      return 0x3cu; /* NAVI23 */
   if (pci_id >= 0x7420u && pci_id <= 0x743fu)
      return 0x46u; /* NAVI24 */
   if (raw_rev != 0)
      return raw_rev;
   return 0x32u;
}

VkResult
radv_ioaccel_winsys_query_info(bool cache_compat, struct radeon_winsys_info *ws_info)
{
   memset(ws_info, 0, sizeof(*ws_info));

   radv_ioaccel_api_t api;
   if (!radv_ioaccel_api_load(&api))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   io_service_t svc = find_amd_ioaccelerator_service();
   if (!svc) {
      radv_ioaccel_api_unload(&api);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   CFTypeRef dev = api.dev_create(svc);
   if (!dev) {
      IOObjectRelease(svc);
      radv_ioaccel_api_unload(&api);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   uint8_t raw[RADV_IOACCEL_HW_INFO_SIZE];
   memset(raw, 0, sizeof(raw));
   size_t raw_sz = sizeof(raw);
   io_connect_t conn = api.dev_connect(dev);
   IOReturn kr = IOConnectCallStructMethod(conn, 0x100u, NULL, 0, raw, &raw_sz);
   if (kr != kIOReturnSuccess || raw_sz < 0x124u) {
      fprintf(stderr, "radv-ioaccel: getHardwareInfo (sel 0x100) failed: 0x%x (size=%zu)\n", kr, raw_sz);
      CFRelease(dev);
      IOObjectRelease(svc);
      radv_ioaccel_api_unload(&api);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   uint32_t cfg_u0 = 0, cfg_u1 = 0, cfg_u4 = 0;
   uint64_t cfg_vram = 0, cfg_u3 = 0;
   api.dev_get_config64(dev, &cfg_u0, &cfg_u1, &cfg_vram, &cfg_u3, &cfg_u4);

   char marketing_name[256];
   read_ioreg_model_name(svc, marketing_name, sizeof(marketing_name));

   CFRelease(dev);
   IOObjectRelease(svc);
   radv_ioaccel_api_unload(&api);

   /* Parse empirically verified sel 0x100 fields (see docs/GATE3A_WINSYS_ABI.md) */
   uint16_t pci_id = 0, pci_rev = 0;
   uint32_t raw_chip_rev = 0, max_se = 0, max_sa_per_se = 0, rb_mask = 0;
   uint32_t mem_channels = 0, vram_bit_width = 0, gb_addr_cfg = 0;
   uint64_t num_rb = 0, cu_per_sh = 0, cu_masks[4] = {0};
   uint64_t ref_clk_10khz = 0, sys_clk_10khz = 0, mem_clk_10khz = 0;

   memcpy(&pci_id, raw + 0x000, sizeof(pci_id));
   memcpy(&pci_rev, raw + 0x002, sizeof(pci_rev));
   memcpy(&raw_chip_rev, raw + 0x008, sizeof(raw_chip_rev));
   memcpy(&num_rb, raw + 0x018, sizeof(num_rb));
   memcpy(&cu_per_sh, raw + 0x020, sizeof(cu_per_sh));
   memcpy(cu_masks, raw + 0x028, sizeof(cu_masks));
   memcpy(&max_se, raw + 0x088, sizeof(max_se));
   memcpy(&max_sa_per_se, raw + 0x090, sizeof(max_sa_per_se));
   memcpy(&rb_mask, raw + 0x098, sizeof(rb_mask));
   memcpy(&gb_addr_cfg, raw + 0x0a0, sizeof(gb_addr_cfg));
   memcpy(&ref_clk_10khz, raw + 0x0c0, sizeof(ref_clk_10khz));
   memcpy(&sys_clk_10khz, raw + 0x0c8, sizeof(sys_clk_10khz));
   memcpy(&mem_clk_10khz, raw + 0x0d0, sizeof(mem_clk_10khz));
   memcpy(&mem_channels, raw + 0x0e8, sizeof(mem_channels));
   memcpy(&vram_bit_width, raw + 0x0ec, sizeof(vram_bit_width));

   if (max_se == 0 || max_se > 4)
      max_se = 2;
   if (max_sa_per_se == 0 || max_sa_per_se > 2)
      max_sa_per_se = 2;
   if (num_rb == 0)
      num_rb = 8;
   if (rb_mask == 0)
      rb_mask = (uint32_t)((1ULL << num_rb) - 1ULL);
   if (cfg_vram == 0)
      cfg_vram = 8ULL * 1024ULL * 1024ULL * 1024ULL;
   if (mem_channels == 0)
      mem_channels = 6;
   if (vram_bit_width == 0)
      vram_bit_width = mem_channels * 32u;

   struct radeon_info *info = &ws_info->base;
   info->is_amdgpu = true;
   info->drm_major = 3;
   info->drm_minor = 60;
   info->drm_patchlevel = 0;

   struct drm_amdgpu_info_device dev_info;
   memset(&dev_info, 0, sizeof(dev_info));
   dev_info.device_id = pci_id;
   dev_info.pci_rev = pci_rev;
   dev_info.family = FAMILY_NV;
   dev_info.external_rev = resolve_external_rev(pci_id, raw_chip_rev);
   dev_info.chip_rev = 0;
   dev_info.num_shader_engines = max_se;
   dev_info.num_shader_arrays_per_engine = max_sa_per_se;
   dev_info.num_cu_per_sh = (uint32_t)cu_per_sh;
   dev_info.num_rb_pipes = (uint32_t)num_rb;
   dev_info.enabled_rb_pipes_mask = rb_mask;
   dev_info.enabled_rb_pipes_mask_hi = 0;
   for (uint32_t se = 0; se < max_se; se++) {
      for (uint32_t sa = 0; sa < max_sa_per_se; sa++) {
         uint32_t flat = se * max_sa_per_se + sa;
         if (flat < 4)
            dev_info.cu_bitmap[se][sa] = (uint32_t)cu_masks[flat];
      }
   }
   dev_info.gpu_counter_freq = ref_clk_10khz ? (uint32_t)(ref_clk_10khz * 10u) : 100000u; /* kHz */
   dev_info.max_engine_clock = sys_clk_10khz ? (uint64_t)sys_clk_10khz * 10ULL : 2500000ULL; /* kHz */
   dev_info.max_memory_clock = mem_clk_10khz ? (uint64_t)mem_clk_10khz * 10ULL : 1000000ULL; /* kHz */
   dev_info.vram_type = AMDGPU_VRAM_TYPE_GDDR6;
   dev_info.vram_bit_width = vram_bit_width;
   dev_info.num_tcc_blocks = mem_channels * 2u; /* 2 TCC blocks per 32-bit GDDR6 channel on RDNA2 */
   dev_info.tcc_disabled_mask = 0;
   dev_info.pte_fragment_size = 2u * 1024u * 1024u;
   dev_info.gart_page_size = 4096u;
   dev_info.virtual_address_alignment = 4096u;
   dev_info.virtual_address_max = 1ULL << 40;
   dev_info.high_va_offset = 0;
   dev_info.high_va_max = 0;
   dev_info.sqc_inst_cache_size = 32;
   dev_info.sqc_data_cache_size = 16;
   dev_info.num_sqc_per_wgp = 1;
   dev_info.pcie_gen = 4;
   dev_info.pcie_num_lanes = 16;
   dev_info.ids_flags = AMDGPU_IDS_FLAGS_CONFORMANT_TRUNC_COORD;

   /* Populate GFX, Compute, SDMA IP info */
   struct drm_amdgpu_info_hw_ip gfx_ip = {
      .hw_ip_version_major = 10,
      .hw_ip_version_minor = 3,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };
   struct drm_amdgpu_info_hw_ip compute_ip = {
      .hw_ip_version_major = 10,
      .hw_ip_version_minor = 3,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };
   struct drm_amdgpu_info_hw_ip sdma_ip = {
      .hw_ip_version_major = 5,
      .hw_ip_version_minor = 2,
      .available_rings = 0x1,
      .ib_start_alignment = 256,
      .ib_size_alignment = 64,
   };

   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_GFX, &gfx_ip);
   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_COMPUTE, &compute_ip);
   ac_fill_hw_ip_info(info, &dev_info, AMD_IP_SDMA, &sdma_ip);
   info->ip[AMD_IP_GFX].num_instances = 1;
   info->ip[AMD_IP_COMPUTE].num_instances = 1;
   info->ip[AMD_IP_SDMA].num_instances = 1;

   /* AMDRadeonX6000.kext expects 64-byte (16 DW) aligned IBs */
   info->ip[AMD_IP_GFX].ib_pad_dw_mask = 0xf;
   info->ip[AMD_IP_COMPUTE].ib_pad_dw_mask = 0xf;
   info->ip[AMD_IP_SDMA].ib_pad_dw_mask = 0xf;

   info->me_fw_version = 100;
   info->me_fw_feature = 46;
   info->mec_fw_version = 100;
   info->mec_fw_feature = 46;
   info->pfp_fw_version = 100;
   info->pfp_fw_feature = 46;
   info->sdma_fw_version = 100;
   info->sdma_fw_feature = 46;

   /* AMDRadeonX6000.kext allocates default GPU VAs starting at 0x00000004_00001000 */
   info->address32_hi = 0x00000004u;

   if (!ac_identify_chip(info, &dev_info))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   strncpy(info->marketing_name, marketing_name, sizeof(info->marketing_name) - 1);
   info->marketing_name[sizeof(info->marketing_name) - 1] = '\0';

   struct drm_amdgpu_memory_info meminfo;
   memset(&meminfo, 0, sizeof(meminfo));
   meminfo.vram.total_heap_size = cfg_vram;
   meminfo.cpu_accessible_vram.total_heap_size = 256ULL * 1024ULL * 1024ULL;
   meminfo.gtt.total_heap_size = 8ULL * 1024ULL * 1024ULL * 1024ULL;

   ac_fill_memory_info(info, &dev_info, &meminfo);

   info->has_timeline_syncobj = true;  /* Mesa vk_sync_timeline emulates timeline on top of radv_ioaccel_sync_type */
   info->has_vm_always_valid = true;   /* All live BOs are always included in IOAccelResourceGroup lists */
   info->spi_cu_en = ~0u;              /* Enable all active CUs in ac_apply_cu_en() (VS/GS/NGG/PS/Compute) */
   info->spi_cu_en_has_effect = false;

   ac_fill_hw_info(info, &dev_info);
   info->se_tile_repeat = 32u * info->max_se;

   struct amdgpu_gpu_info amdinfo;
   memset(&amdinfo, 0, sizeof(amdinfo));
   /* Validate GFX10+ GB_ADDR_CONFIG queried from sel 0x100 +0x0a0
    * (e.g. Navi 22 RX 6750 GRE reports 0x00000344: 16 pipes, 256B interleave,
    * max_compressed_frags=2, 8 packers). Fall back to topology synthesis only if
    * the kernel field is absent or outside valid GFX10 AddrLib invariants.
    */
   if (gb_addr_cfg == 0 || ((gb_addr_cfg >> 3) & 0x7u) != 0 || (gb_addr_cfg & 0x7u) > 6 ||
       (gb_addr_cfg >> 11) != 0) {
      uint32_t num_sa = max_se * max_sa_per_se;
      uint32_t num_sa_log2 = util_logbase2(MAX2(num_sa, 1u));
      uint32_t num_pkrs_log2 = num_sa_log2 + 1u;
      uint32_t num_pipes = util_next_power_of_two(MAX2(dev_info.num_tcc_blocks, (uint32_t)num_rb));
      uint32_t num_pipes_log2 = MAX2(num_pkrs_log2, util_logbase2(MAX2(num_pipes, 1u)));
      gb_addr_cfg = (num_pipes_log2 & 0x7u) | (0u << 3) | (1u << 6) | ((num_pkrs_log2 & 0x7u) << 8);
   }
   amdinfo.gb_addr_cfg = gb_addr_cfg;
   ac_fill_tiling_info(info, &amdinfo);

   ac_fill_feature_info(info, &dev_info);
   info->has_userptr = false;
   info->has_sparse = false;
   info->has_sparse_image_3d = false;
   info->has_sparse_image_standard_3d = false;
   info->has_sparse_unaligned_mip_size = false;
   info->has_kernelq_reg_shadowing = false;
   /* Shared macOS [00] HWChannel: GFX has no kernel context shadow restore across VMIDs;
    * never emit PKT3_CLEAR_STATE so we do not wipe WindowServer/Metal persistent registers.
    */
   info->has_clear_state = false;
   info->kernel_has_modifiers = false;

   ac_fill_bug_info(info);
   ac_fill_tess_info(info);
   ac_fill_compiler_info(info, &dev_info, cache_compat);

   info->discardable_allows_big_page = false;
   info->scratch_wavesize_granularity_shift = 10;
   info->scratch_wavesize_granularity = 1024;
   const unsigned max_waves_per_tg = 32;
   info->max_scratch_waves =
      MAX2(32 * info->max_good_cu_per_sa * info->max_sa_per_se * info->num_se, max_waves_per_tg);
   info->has_scratch_base_registers = false;
   info->max_gflops = 128 * info->num_cu * info->max_gpu_freq_mhz / 1000;
   info->memory_bandwidth_gbps = DIV_ROUND_UP(info->memory_freq_mhz_effective * info->memory_bus_width / 8, 1000);
   info->pcie_gen = dev_info.pcie_gen;
   info->pcie_num_lanes = dev_info.pcie_num_lanes;
   info->pcie_bandwidth_mbps = (uint32_t)(info->pcie_num_lanes * 1.970 * 1024);
   info->instr_prefetch_distance = 3;

   info->max_submitted_ibs[AMD_IP_GFX] = 192;
   info->max_submitted_ibs[AMD_IP_COMPUTE] = 124;
   info->max_submitted_ibs[AMD_IP_SDMA] = 50;

   ws_info->syncobj_sync_type = radv_ioaccel_sync_type;
   ws_info->global_priority_mask = BITFIELD_BIT(RADEON_CTX_PRIORITY_MEDIUM);

   return VK_SUCCESS;
}

IOReturn
radv_ioaccel_mtlevent_create(struct radv_ioaccel_winsys *ws, radv_ioaccel_mtlevent_t *out_ev)
{
   memset(out_ev, 0, sizeof(*out_ev));
   uint64_t options = 0;
   size_t out_sz = sizeof(*out_ev);
   io_connect_t conn = ws->api.sh_connect(ws->shared);
   return IOConnectCallStructMethod(conn, 13u, &options, sizeof(options), out_ev, &out_sz);
}

IOReturn
radv_ioaccel_mtlevent_destroy(struct radv_ioaccel_winsys *ws, const radv_ioaccel_mtlevent_t *ev)
{
   io_connect_t conn = ws->api.sh_connect(ws->shared);
   uint64_t scalar = ev->event_name;
   return IOConnectCallScalarMethod(conn, 14u, &scalar, 1u, NULL, NULL);
}

/* Buffer management */

static void
vma_heap_free_locked(struct radv_ioaccel_winsys *ws, uint8_t heap_id, uint64_t addr, uint64_t size)
{
   if (heap_id == RADV_IOACCEL_VMA_32BIT)
      util_vma_heap_free(&ws->va_heap_32bit, addr, size);
   else if (heap_id == RADV_IOACCEL_VMA_64BIT)
      util_vma_heap_free(&ws->va_heap_64bit, addr, size);
}

static VkResult
radv_ioaccel_buffer_create_raw(struct radv_ioaccel_winsys *ws, uint64_t size, unsigned alignment,
                               enum radeon_bo_domain domain, enum radeon_bo_flag flags,
                               uint64_t address, struct radv_ioaccel_bo **out_bo)
{
   if (size == 0)
      size = 4096;
   uint64_t alloc_size = align64(size, 4096u);

   /* Pure device-local VRAM without CPU access -> Private VRAM BO (type=0x40).
    * Everything that may be CPU-mapped (CS IBs, descriptors, upload buffers,
    * host-visible storage buffers) -> Shared SysMem BO (type=0x00).
    */
   bool is_vram = (domain == RADEON_DOMAIN_VRAM) && (flags & RADEON_FLAG_NO_CPU_ACCESS) &&
                  !(flags & RADEON_FLAG_CPU_ACCESS);
   bool is_32bit = (flags & RADEON_FLAG_32BIT) != 0;

   uint64_t va_hint = address;
   uint8_t vma_heap_id = RADV_IOACCEL_VMA_NONE;
   uint64_t vma_size = 0;
   if (va_hint == 0) {
      if (is_32bit) {
         uint64_t vma_align = MAX2((uint64_t)alignment, 4096ULL);
         vma_size = align64(alloc_size, vma_align);
         pthread_mutex_lock(&ws->va_mtx);
         va_hint = util_vma_heap_alloc(&ws->va_heap_32bit, vma_size, vma_align);
         pthread_mutex_unlock(&ws->va_mtx);
         if (va_hint != 0)
            vma_heap_id = RADV_IOACCEL_VMA_32BIT;
      } else if (alignment > 4096u || alloc_size >= 1048576ULL) {
         uint64_t vma_align = MAX2((uint64_t)alignment, 65536ULL);
         vma_size = align64(alloc_size, vma_align);
         pthread_mutex_lock(&ws->va_mtx);
         va_hint = util_vma_heap_alloc(&ws->va_heap_64bit, vma_size, vma_align);
         pthread_mutex_unlock(&ws->va_mtx);
         if (va_hint != 0)
            vma_heap_id = RADV_IOACCEL_VMA_64BIT;
      }
   }

   radv_ioaccel_new_rsrc_args_t a;
   memset(&a, 0, sizeof(a));
   bool use_wc = !is_vram && ((flags & RADEON_FLAG_GTT_WC) != 0);
   a.type = is_vram ? 0x40u : 0x00u;
   a.cache_mode = use_wc ? 0x400u : 0x00u;
   a.plane_width = 1;
   a.plane_height = 1;
   a.plane_bpe = 1;
   a.faces = 1;
   a.mipmaps = 1;
   a.usage = 1;
   a.sys_mem_size = alloc_size;
   a.sys_mem_size2 = alloc_size;
   a.amd_buf_flags = 0x1000u;

   if (is_vram) {
      a.flags = 0x2470u;
      a.vid_mem_size = alloc_size;
      a.vid_mem_size2 = alloc_size;
      a.amd_storage_cls = 0x04u;
      a.amd_vid_mem_size = alloc_size;
      a.amd_is_vram = 1u;
   } else {
      a.flags = 0x0040u;
   }

   if (va_hint != 0) {
      a.gpu_va_hint = va_hint;
      a.gpu_va_len = alloc_size;
   }

   CFTypeRef ref = ws->api.res_create(ws->shared, &a, sizeof(a));
   if (!ref && use_wc) {
      /* Kernel rejected WC cache_mode 0x400; fall back to default WB 0x00 */
      a.cache_mode = 0x00u;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
   }
   if (!ref && va_hint != 0 && address == 0) {
      /* Fallback without explicit VA hint if hint collided or was rejected */
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
         vma_heap_id = RADV_IOACCEL_VMA_NONE;
      }
      a.gpu_va_hint = 0;
      a.gpu_va_len = 0;
      ref = ws->api.res_create(ws->shared, &a, sizeof(a));
   }
   if (!ref) {
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      fprintf(stderr, "radv-ioaccel: IOAccelResourceCreate failed (size=%llu is_vram=%d is_32bit=%d hint=0x%llx)\n",
              (unsigned long long)alloc_size, is_vram, is_32bit, (unsigned long long)va_hint);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   uint64_t gpu_va = ws->api.res_gpuva(ref);
   void *cpu_ptr = ws->api.res_cpu(ref);
   uint8_t *cshared = (uint8_t *)ws->api.res_cshared(ref, NULL);
   uint32_t rsrc_id = cshared ? *(const uint32_t *)(cshared + 0x100) : 0;

   if (!gpu_va || !rsrc_id || (!is_vram && !cpu_ptr)) {
      fprintf(stderr, "radv-ioaccel: invalid resource attrs va=0x%llx id=%u cpu=%p\n",
              (unsigned long long)gpu_va, rsrc_id, cpu_ptr);
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      CFRelease(ref);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   struct radv_ioaccel_bo *bo = calloc(1, sizeof(*bo));
   if (!bo) {
      if (vma_heap_id != RADV_IOACCEL_VMA_NONE) {
         pthread_mutex_lock(&ws->va_mtx);
         vma_heap_free_locked(ws, vma_heap_id, va_hint, vma_size);
         pthread_mutex_unlock(&ws->va_mtx);
      }
      CFRelease(ref);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   bo->base.va = gpu_va;
   bo->base.size = size;
   bo->base.is_local = false;
   bo->base.vram_no_cpu_access = is_vram;
   bo->base.use_global_list = true;
   bo->base.initial_domain = is_vram ? RADEON_DOMAIN_VRAM : RADEON_DOMAIN_GTT;
   bo->base.obj_id = rsrc_id;

   bo->ref = ref;
   bo->cpu_ptr = cpu_ptr;
   bo->rsrc_id = rsrc_id;
   bo->alloc_size = alloc_size;
   bo->is_vram = is_vram;
   bo->vma_heap_id = vma_heap_id;
   bo->vma_addr = (vma_heap_id != RADV_IOACCEL_VMA_NONE) ? va_hint : 0;
   bo->vma_size = (vma_heap_id != RADV_IOACCEL_VMA_NONE) ? vma_size : 0;

   if (is_vram)
      atomic_fetch_add(&ws->allocated_vram, alloc_size);
   else
      atomic_fetch_add(&ws->allocated_gtt, alloc_size);

   pthread_mutex_lock(&ws->bo_list_mtx);
   list_addtail(&bo->global_link, &ws->bo_list);
   ws->bo_count++;
   pthread_mutex_unlock(&ws->bo_list_mtx);

   *out_bo = bo;
   return VK_SUCCESS;
}

static void
radv_ioaccel_buffer_destroy_raw(struct radv_ioaccel_winsys *ws, struct radv_ioaccel_bo *bo)
{
   pthread_mutex_lock(&ws->bo_list_mtx);
   list_del(&bo->global_link);
   ws->bo_count--;
   pthread_mutex_unlock(&ws->bo_list_mtx);

   if (bo->is_vram)
      atomic_fetch_sub(&ws->allocated_vram, bo->alloc_size);
   else
      atomic_fetch_sub(&ws->allocated_gtt, bo->alloc_size);

   if (bo->vma_heap_id != RADV_IOACCEL_VMA_NONE) {
      pthread_mutex_lock(&ws->va_mtx);
      vma_heap_free_locked(ws, bo->vma_heap_id, bo->vma_addr, bo->vma_size);
      pthread_mutex_unlock(&ws->va_mtx);
   }

   if (bo->ref)
      CFRelease(bo->ref);
   free(bo);
}

static VkResult
radv_ioaccel_buffer_create(struct radeon_winsys *_ws, uint64_t size, unsigned alignment,
                           enum radeon_bo_domain domain, enum radeon_bo_flag flags, unsigned priority,
                           uint64_t address, struct radeon_winsys_bo **out_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);

   if (size == 0)
      size = 4096;
   uint64_t alloc_size = align64(size, 4096u);
   uint64_t sub_align = MAX2(util_next_power_of_two64(MAX2((uint64_t)alignment, 1ULL)), 4096ULL);
   uint64_t sub_size = align64(alloc_size, sub_align);

   bool is_vram = (domain == RADEON_DOMAIN_VRAM) && (flags & RADEON_FLAG_NO_CPU_ACCESS) &&
                  !(flags & RADEON_FLAG_CPU_ACCESS);
   bool is_32bit = (flags & RADEON_FLAG_32BIT) != 0;
   bool use_wc = !is_vram && ((flags & RADEON_FLAG_GTT_WC) != 0);

   bool can_suballoc = (address == 0) &&
                       !(flags & (RADEON_FLAG_REPLAYABLE | RADEON_FLAG_IMPLICIT_SYNC)) &&
                       (sub_size <= RADV_IOACCEL_SLAB_MAX_ALLOC) &&
                       (sub_align <= RADV_IOACCEL_SLAB_MAX_ALIGN) &&
                       !(is_32bit && use_wc);

   if (can_suballoc) {
      uint8_t pool_id;
      enum radeon_bo_domain parent_domain;
      enum radeon_bo_flag parent_flags;

      if (is_vram) {
         pool_id = is_32bit ? RADV_IOACCEL_SLAB_VRAM_32 : RADV_IOACCEL_SLAB_VRAM_64;
         parent_domain = RADEON_DOMAIN_VRAM;
         parent_flags = RADEON_FLAG_NO_CPU_ACCESS | (is_32bit ? RADEON_FLAG_32BIT : 0);
      } else if (is_32bit) {
         pool_id = RADV_IOACCEL_SLAB_GTT_32;
         parent_domain = RADEON_DOMAIN_GTT;
         parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_32BIT;
      } else if (priority == RADV_BO_PRIORITY_CS) {
         pool_id = RADV_IOACCEL_SLAB_CS_IB;
         parent_domain = RADEON_DOMAIN_GTT;
         parent_flags = RADEON_FLAG_CPU_ACCESS;
      } else if (use_wc) {
         pool_id = RADV_IOACCEL_SLAB_GTT_WC;
         parent_domain = RADEON_DOMAIN_GTT;
         parent_flags = RADEON_FLAG_CPU_ACCESS | RADEON_FLAG_GTT_WC;
      } else {
         pool_id = RADV_IOACCEL_SLAB_GTT_WB;
         parent_domain = RADEON_DOMAIN_GTT;
         parent_flags = RADEON_FLAG_CPU_ACCESS;
      }

      struct radv_ioaccel_slab *picked_slab = NULL;
      uint64_t sub_va = 0;

      pthread_mutex_lock(&ws->slab_mtx);
      list_for_each_entry(struct radv_ioaccel_slab, slab, &ws->slab_pools[pool_id], link) {
         sub_va = util_vma_heap_alloc(&slab->sub_heap, sub_size, sub_align);
         if (sub_va != 0) {
            if (slab->active_allocs == 0 && ws->slab_empty_count[pool_id] > 0)
               ws->slab_empty_count[pool_id]--;
            slab->active_allocs++;
            picked_slab = slab;
            break;
         }
      }
      pthread_mutex_unlock(&ws->slab_mtx);

      if (!picked_slab) {
         struct radv_ioaccel_bo *parent_bo = NULL;
         VkResult pres = radv_ioaccel_buffer_create_raw(ws, RADV_IOACCEL_SLAB_SIZE, 65536u,
                                                        parent_domain, parent_flags, 0, &parent_bo);
         if (pres == VK_SUCCESS && parent_bo) {
            struct radv_ioaccel_slab *slab = calloc(1, sizeof(*slab));
            if (slab) {
               slab->parent_bo = parent_bo;
               slab->pool_id = pool_id;
               util_vma_heap_init(&slab->sub_heap, parent_bo->base.va, RADV_IOACCEL_SLAB_SIZE);
               slab->sub_heap.alloc_high = false;
               sub_va = util_vma_heap_alloc(&slab->sub_heap, sub_size, sub_align);
               if (sub_va != 0) {
                  slab->active_allocs = 1;
                  pthread_mutex_lock(&ws->slab_mtx);
                  list_add(&slab->link, &ws->slab_pools[pool_id]);
                  pthread_mutex_unlock(&ws->slab_mtx);
                  picked_slab = slab;
               } else {
                  util_vma_heap_finish(&slab->sub_heap);
                  free(slab);
                  radv_ioaccel_buffer_destroy_raw(ws, parent_bo);
               }
            } else {
               radv_ioaccel_buffer_destroy_raw(ws, parent_bo);
            }
         }
      }

      if (picked_slab) {
         struct radv_ioaccel_bo *sub = calloc(1, sizeof(*sub));
         if (!sub) {
            struct radv_ioaccel_slab *slab_to_free = NULL;
            pthread_mutex_lock(&ws->slab_mtx);
            util_vma_heap_free(&picked_slab->sub_heap, sub_va, sub_size);
            picked_slab->active_allocs--;
            if (picked_slab->active_allocs == 0) {
               if (ws->slab_empty_count[pool_id] < RADV_IOACCEL_SLAB_MAX_CACHED) {
                  ws->slab_empty_count[pool_id]++;
               } else {
                  list_del(&picked_slab->link);
                  slab_to_free = picked_slab;
               }
            }
            pthread_mutex_unlock(&ws->slab_mtx);
            if (slab_to_free) {
               util_vma_heap_finish(&slab_to_free->sub_heap);
               radv_ioaccel_buffer_destroy_raw(ws, slab_to_free->parent_bo);
               free(slab_to_free);
            }
            return VK_ERROR_OUT_OF_HOST_MEMORY;
         }

         struct radv_ioaccel_bo *pbo = picked_slab->parent_bo;
         uint64_t offset = sub_va - pbo->base.va;
         sub->base.va = sub_va;
         sub->base.size = size;
         sub->base.is_local = false;
         sub->base.vram_no_cpu_access = is_vram;
         sub->base.use_global_list = true;
         sub->base.initial_domain = is_vram ? RADEON_DOMAIN_VRAM : RADEON_DOMAIN_GTT;
         sub->base.obj_id = pbo->rsrc_id;

         sub->ref = NULL;
         sub->cpu_ptr = pbo->cpu_ptr ? ((uint8_t *)pbo->cpu_ptr + offset) : NULL;
         sub->rsrc_id = pbo->rsrc_id;
         sub->alloc_size = sub_size;
         sub->is_vram = is_vram;
         sub->vma_heap_id = RADV_IOACCEL_VMA_NONE;
         sub->parent_slab = picked_slab;
         sub->slab_sub_size = sub_size;

         *out_bo = &sub->base;
         return VK_SUCCESS;
      }
   }

   struct radv_ioaccel_bo *raw_bo = NULL;
   VkResult res = radv_ioaccel_buffer_create_raw(ws, size, alignment, domain, flags, address, &raw_bo);
   if (res != VK_SUCCESS)
      return res;
   *out_bo = &raw_bo->base;
   return VK_SUCCESS;
}

VkResult
radv_ioaccel_winsys_import_iosurface(struct radeon_winsys *_ws,
                                     uint32_t iosurface_id,
                                     uint64_t alloc_size,
                                     struct radeon_winsys_bo **out_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   if (!ws || !iosurface_id || !alloc_size || !out_bo)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   radv_ioaccel_new_rsrc_args_t args;
   memset(&args, 0, sizeof(args));
   args.type = 0x82u; /* IOSurface-backed linear resource */
   args.cache_mode = 0x00u;
   args.plane_width = 1;
   args.plane_height = 1;
   args.plane_bpe = 1;
   args.faces = 1;
   args.mipmaps = 1;
   args.samples = 0;
   args.usage = 1;
   args.flags = 0;
   args.client_addr = (uint64_t)iosurface_id; /* +0x40: IOSurfaceID, +0x44..+0x4f: plane 0 */
   args.amd_buf_flags = 0x1000u;

   CFTypeRef ref = ws->api.res_create(ws->shared, &args, sizeof(args));
   if (!ref) {
      fprintf(stderr, "radv-ioaccel: IOAccelResourceCreate(IOSurface id=%u size=%llu) failed\n",
              iosurface_id, (unsigned long long)alloc_size);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   uint64_t gpu_va = ws->api.res_gpuva(ref);
   uint8_t *cshared = (uint8_t *)ws->api.res_cshared(ref, NULL);
   uint32_t rsrc_id = cshared ? *(const uint32_t *)(cshared + 0x100) : 0;

   if (!gpu_va || !rsrc_id) {
      fprintf(stderr, "radv-ioaccel: imported IOSurface id=%u invalid attrs va=0x%llx rid=%u\n",
              iosurface_id, (unsigned long long)gpu_va, rsrc_id);
      CFRelease(ref);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   struct radv_ioaccel_bo *bo = calloc(1, sizeof(*bo));
   if (!bo) {
      CFRelease(ref);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   bo->base.va = gpu_va;
   bo->base.size = alloc_size;
   bo->base.is_local = false;
   bo->base.vram_no_cpu_access = false;
   bo->base.use_global_list = true;
   bo->base.initial_domain = RADEON_DOMAIN_GTT;
   bo->base.obj_id = rsrc_id;

   bo->ref = ref;
   bo->cpu_ptr = NULL;
   bo->rsrc_id = rsrc_id;
   bo->alloc_size = alloc_size;
   bo->is_vram = false;
   bo->vma_heap_id = RADV_IOACCEL_VMA_NONE;
   bo->vma_addr = 0;
   bo->vma_size = 0;

   atomic_fetch_add(&ws->allocated_gtt, alloc_size);

   pthread_mutex_lock(&ws->bo_list_mtx);
   list_addtail(&bo->global_link, &ws->bo_list);
   ws->bo_count++;
   pthread_mutex_unlock(&ws->bo_list_mtx);

   *out_bo = &bo->base;
   return VK_SUCCESS;
}

bool
radv_ioaccel_shmem_acquire(struct radv_ioaccel_winsys *ws, uint32_t min_bytes,
                           void **out_va, uint32_t *out_size, uint32_t *out_id,
                           bool *out_pool_hit)
{
   pthread_mutex_lock(&ws->shmem_pool_mtx);
   int best_idx = -1;
   uint32_t best_sz = UINT32_MAX;
   uint32_t max_acceptable = min_bytes * 2u;
   if (max_acceptable < min_bytes)
      max_acceptable = UINT32_MAX;

   for (uint32_t i = 0; i < ws->shmem_pool_count; i++) {
      uint32_t sz = ws->shmem_pool[i].size;
      if (sz >= min_bytes && sz <= max_acceptable && sz < best_sz) {
         best_sz = sz;
         best_idx = (int)i;
         if (sz == min_bytes)
            break;
      }
   }

   if (best_idx >= 0) {
      radv_ioaccel_shmem_entry_t e = ws->shmem_pool[best_idx];
      ws->shmem_pool[best_idx] = ws->shmem_pool[--ws->shmem_pool_count];
      pthread_mutex_unlock(&ws->shmem_pool_mtx);
      *out_va = e.va;
      *out_size = e.size;
      *out_id = e.id;
      if (out_pool_hit)
         *out_pool_hit = true;
      return true;
   }
   pthread_mutex_unlock(&ws->shmem_pool_mtx);

   if (out_pool_hit)
      *out_pool_hit = false;
   return ws->api.shmem_new(ws->shared, min_bytes, out_va, out_size, out_id) == kIOReturnSuccess;
}

void
radv_ioaccel_shmem_release(struct radv_ioaccel_winsys *ws, uint32_t id,
                           void *va, uint32_t size)
{
   if (!id)
      return;
   if (va && size >= 4096u && size <= 256u * 1024u) {
      pthread_mutex_lock(&ws->shmem_pool_mtx);
      if (ws->shmem_pool_count < RADV_IOACCEL_SHMEM_POOL_MAX) {
         ws->shmem_pool[ws->shmem_pool_count].id = id;
         ws->shmem_pool[ws->shmem_pool_count].va = va;
         ws->shmem_pool[ws->shmem_pool_count].size = size;
         ws->shmem_pool_count++;
         pthread_mutex_unlock(&ws->shmem_pool_mtx);
         return;
      }
      pthread_mutex_unlock(&ws->shmem_pool_mtx);
   }
   ws->api.shmem_del(ws->shared, id);
}

static void
radv_ioaccel_buffer_destroy(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   struct radv_ioaccel_bo *bo = radv_ioaccel_bo(_bo);

   if (atomic_load_explicit(&ws->pending_batch_count, memory_order_acquire) > 0)
      radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_BUF_DESTROY);

   if (bo->parent_slab) {
      struct radv_ioaccel_slab *slab = bo->parent_slab;
      struct radv_ioaccel_slab *slab_to_free = NULL;
      uint8_t pool_id = slab->pool_id;

      pthread_mutex_lock(&ws->slab_mtx);
      util_vma_heap_free(&slab->sub_heap, bo->base.va, bo->slab_sub_size);
      if (slab->active_allocs > 0)
         slab->active_allocs--;
      if (slab->active_allocs == 0) {
         if (ws->slab_empty_count[pool_id] < RADV_IOACCEL_SLAB_MAX_CACHED) {
            ws->slab_empty_count[pool_id]++;
         } else {
            list_del(&slab->link);
            slab_to_free = slab;
         }
      }
      pthread_mutex_unlock(&ws->slab_mtx);

      free(bo);
      if (slab_to_free) {
         util_vma_heap_finish(&slab_to_free->sub_heap);
         radv_ioaccel_buffer_destroy_raw(ws, slab_to_free->parent_bo);
         free(slab_to_free);
      }
      return;
   }

   radv_ioaccel_buffer_destroy_raw(ws, bo);
}

static void *
radv_ioaccel_buffer_map(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                        bool use_fixed_addr, void *fixed_addr)
{
   (void)_ws;
   (void)use_fixed_addr;
   (void)fixed_addr;
   struct radv_ioaccel_bo *bo = radv_ioaccel_bo(_bo);
   return bo->cpu_ptr;
}

static void
radv_ioaccel_buffer_unmap(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool replace)
{
   (void)_ws;
   (void)_bo;
   (void)replace;
}

static VkResult
radv_ioaccel_buffer_make_resident(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, bool resident)
{
   (void)_ws;
   (void)_bo;
   (void)resident;
   /* All live BOs are automatically included in IOAccelResourceGroup lists on submission */
   return VK_SUCCESS;
}

static void
radv_ioaccel_buffer_set_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                                 struct radeon_bo_metadata *md)
{
   (void)_ws;
   (void)_bo;
   (void)md;
}

static void
radv_ioaccel_buffer_get_metadata(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo,
                                 struct radeon_bo_metadata *md)
{
   (void)_ws;
   (void)_bo;
   memset(md, 0, sizeof(*md));
}

static VkResult
radv_ioaccel_buffer_from_ptr(struct radeon_winsys *_ws, void *pointer, uint64_t size, unsigned priority,
                             struct radeon_winsys_bo **out_bo)
{
   (void)_ws;
   (void)pointer;
   (void)size;
   (void)priority;
   (void)out_bo;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult
radv_ioaccel_buffer_from_fd(struct radeon_winsys *_ws, int fd, unsigned priority,
                            struct radeon_winsys_bo **out_bo, uint64_t *alloc_size)
{
   (void)_ws;
   (void)fd;
   (void)priority;
   (void)out_bo;
   (void)alloc_size;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static bool
radv_ioaccel_buffer_get_fd(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo, int *fd)
{
   (void)_ws;
   (void)_bo;
   (void)fd;
   return false;
}

static bool
radv_ioaccel_buffer_get_flags_from_fd(struct radeon_winsys *_ws, int fd, enum radeon_bo_domain *domains,
                                      enum radeon_bo_flag *flags)
{
   (void)_ws;
   (void)fd;
   (void)domains;
   (void)flags;
   return false;
}

static VkResult
radv_ioaccel_buffer_virtual_bind(struct radeon_winsys *_ws, struct radeon_winsys_bo *parent, uint64_t offset,
                                 uint64_t size, struct radeon_winsys_bo *bo, uint64_t bo_offset)
{
   (void)_ws;
   (void)parent;
   (void)offset;
   (void)size;
   (void)bo;
   (void)bo_offset;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static bool
radv_ioaccel_bo_wait_for_idle(struct radeon_winsys *_ws, struct radeon_winsys_bo *_bo)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   (void)_bo;

   radv_ioaccel_winsys_flush_all(ws, RADV_IOACCEL_FLUSH_IDLE);

   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_sec += 5; /* 5-second safety watchdog */

   pthread_mutex_lock(&ws->global_inflight_mtx);
   while (ws->global_inflight_count > 0) {
      int rc = pthread_cond_timedwait(&ws->global_inflight_cond, &ws->global_inflight_mtx, &ts);
      if (rc == ETIMEDOUT) {
         fprintf(stderr, "radv-ioaccel: bo_wait_for_idle TIMEOUT (global_inflight=%llu)\n",
                 (unsigned long long)ws->global_inflight_count);
         pthread_mutex_unlock(&ws->global_inflight_mtx);
         return false;
      }
   }
   pthread_mutex_unlock(&ws->global_inflight_mtx);
   return true;
}

/* Context management */

static bool radv_ioaccel_ctx_wait_idle(struct radeon_winsys_ctx *_ctx, enum amd_ip_type ip, int ring_index);

static VkResult
radv_ioaccel_ctx_create(struct radeon_winsys *_ws, enum radeon_ctx_priority priority,
                        struct radeon_winsys_ctx **out_ctx)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   (void)priority;

   struct radv_ioaccel_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   ctx->ws = ws;
   pthread_mutex_init(&ctx->inflight_mtx, NULL);
   pthread_cond_init(&ctx->inflight_cond, NULL);
   pthread_mutex_init(&ctx->submit_scratch_mtx, NULL);
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++)
      pthread_mutex_init(&ctx->queue_submit_mtx[ip], NULL);

   const enum amd_ip_type ips[] = {AMD_IP_GFX, AMD_IP_COMPUTE, AMD_IP_SDMA};
   const char *labels[] = {"com.accelvk.radv.gfx", "com.accelvk.radv.compute", "com.accelvk.radv.sdma"};

   for (unsigned i = 0; i < ARRAY_SIZE(ips); i++) {
      enum amd_ip_type ip = ips[i];
      ctx->cq[ip] = ws->api.cq_create(ws->shared, 2);
      if (!ctx->cq[ip]) {
         for (unsigned j = 0; j < i; j++) {
            CFRelease(ctx->cq[ips[j]]);
            dispatch_release(ctx->dq[ips[j]]);
         }
         for (unsigned k = 0; k < AMD_NUM_IP_TYPES; k++)
            pthread_mutex_destroy(&ctx->queue_submit_mtx[k]);
         pthread_mutex_destroy(&ctx->submit_scratch_mtx);
         pthread_cond_destroy(&ctx->inflight_cond);
         pthread_mutex_destroy(&ctx->inflight_mtx);
         free(ctx);
         return VK_ERROR_INITIALIZATION_FAILED;
      }
      ctx->dq[ip] = dispatch_queue_create(labels[i], DISPATCH_QUEUE_SERIAL);
      ws->api.cq_setdq(ctx->cq[ip], ctx->dq[ip]);
   }

   pthread_mutex_lock(&ws->ctx_list_mtx);
   list_addtail(&ctx->ws_link, &ws->ctx_list);
   pthread_mutex_unlock(&ws->ctx_list_mtx);

   *out_ctx = (struct radeon_winsys_ctx *)ctx;
   return VK_SUCCESS;
}

static void
radv_ioaccel_ctx_destroy(struct radeon_winsys_ctx *_ctx)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   if (!ctx)
      return;

   struct radv_ioaccel_winsys *ws = ctx->ws;
   pthread_mutex_lock(&ws->ctx_list_mtx);
   list_delinit(&ctx->ws_link);
   pthread_mutex_unlock(&ws->ctx_list_mtx);

   /* Flush any deferred batches and drain all in-flight submissions before destroying ctx */
   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      if (ctx->cq[ip]) {
         radv_ioaccel_ctx_flush_ip(ctx, (enum amd_ip_type)ip, RADV_IOACCEL_FLUSH_IDLE);
         radv_ioaccel_ctx_wait_idle(_ctx, (enum amd_ip_type)ip, 0);
      }
   }
   radv_ioaccel_ctx_fini_pending(ctx);

   for (unsigned ip = 0; ip < AMD_NUM_IP_TYPES; ip++) {
      if (ctx->cq[ip])
         CFRelease(ctx->cq[ip]);
      if (ctx->dq[ip])
         dispatch_release(ctx->dq[ip]);
      pthread_mutex_destroy(&ctx->queue_submit_mtx[ip]);
   }
   pthread_mutex_destroy(&ctx->submit_scratch_mtx);
   free(ctx->rsrc_ids);
   free(ctx->rsrc_sizes);
   free(ctx->rsrc_flags);
   free(ctx->rsrc_refs);
   pthread_cond_destroy(&ctx->inflight_cond);
   pthread_mutex_destroy(&ctx->inflight_mtx);
   free(ctx);
}

static bool
radv_ioaccel_ctx_wait_idle(struct radeon_winsys_ctx *_ctx, enum amd_ip_type ip, int ring_index)
{
   struct radv_ioaccel_ctx *ctx = radv_ioaccel_ctx(_ctx);
   (void)ring_index;
   if (ip >= AMD_NUM_IP_TYPES)
      return true;

   radv_ioaccel_ctx_flush_ip(ctx, ip, RADV_IOACCEL_FLUSH_IDLE);

   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_sec += 5; /* 5-second safety watchdog */

   pthread_mutex_lock(&ctx->inflight_mtx);
   while (ctx->inflight_count[ip] > 0) {
      int rc = pthread_cond_timedwait(&ctx->inflight_cond, &ctx->inflight_mtx, &ts);
      if (rc == ETIMEDOUT) {
         fprintf(stderr, "radv-ioaccel: ctx_wait_idle TIMEOUT on ip=%d (inflight=%llu)\n",
                 (int)ip, (unsigned long long)ctx->inflight_count[ip]);
         pthread_mutex_unlock(&ctx->inflight_mtx);
         return false;
      }
   }
   pthread_mutex_unlock(&ctx->inflight_mtx);
   return true;
}

static int
radv_ioaccel_ctx_set_pstate(struct radeon_winsys_ctx *_ctx, uint32_t pstate, uint64_t timeout)
{
   (void)_ctx;
   (void)pstate;
   (void)timeout;
   return 0;
}

/* Misc winsys queries */

static uint64_t
radv_ioaccel_query_value(struct radeon_winsys *_ws, enum radeon_value_id value)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   switch (value) {
   case RADEON_ALLOCATED_VRAM:
   case RADEON_VRAM_USAGE:
      return (uint64_t)atomic_load(&ws->allocated_vram);
   case RADEON_ALLOCATED_VRAM_VIS:
   case RADEON_VRAM_VIS_USAGE:
      return 0;
   case RADEON_ALLOCATED_GTT:
   case RADEON_GTT_USAGE:
      return (uint64_t)atomic_load(&ws->allocated_gtt);
   case RADEON_TIMESTAMP: {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
   }
   default:
      return 0;
   }
}

static bool
radv_ioaccel_read_registers(struct radeon_winsys *_ws, unsigned reg_offset, unsigned num_registers,
                            uint32_t *out)
{
   (void)_ws;
   (void)reg_offset;
   memset(out, 0, num_registers * sizeof(uint32_t));
   return false;
}

static bool
radv_ioaccel_query_gpuvm_fault(struct radeon_winsys *_ws, struct radv_winsys_gpuvm_fault_info *fault_info)
{
   (void)_ws;
   memset(fault_info, 0, sizeof(*fault_info));
   return false;
}

static enum radeon_bo_domain
radv_ioaccel_cs_domain(const struct radeon_winsys *_ws)
{
   (void)_ws;
   return RADEON_DOMAIN_GTT;
}

static void
radv_ioaccel_dump_bo_ranges(struct radeon_winsys *_ws, FILE *file)
{
   (void)_ws;
   (void)file;
}

static void
radv_ioaccel_dump_bo_log(struct radeon_winsys *_ws, FILE *file)
{
   (void)_ws;
   (void)file;
}

static int
radv_ioaccel_get_fd(struct radeon_winsys *_ws)
{
   (void)_ws;
   return -1;
}

static struct util_sync_provider *
radv_ioaccel_get_sync_provider(struct radeon_winsys *_ws)
{
   (void)_ws;
   return NULL;
}

static int
radv_ioaccel_reserve_vmid(struct radeon_winsys *_ws)
{
   (void)_ws;
   return 0;
}

static void
radv_ioaccel_unreserve_vmid(struct radeon_winsys *_ws)
{
   (void)_ws;
}

static void
radv_ioaccel_winsys_destroy(struct radeon_winsys *_ws)
{
   struct radv_ioaccel_winsys *ws = radv_ioaccel_winsys(_ws);
   if (!ws)
      return;

   radv_ioaccel_bo_wait_for_idle(_ws, NULL);
   radv_ioaccel_cs_fini_restore_ib(ws);

   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++) {
      list_for_each_entry_safe(struct radv_ioaccel_slab, slab, &ws->slab_pools[p], link) {
         list_del(&slab->link);
         util_vma_heap_finish(&slab->sub_heap);
         radv_ioaccel_buffer_destroy_raw(ws, slab->parent_bo);
         free(slab);
      }
      ws->slab_empty_count[p] = 0;
   }

   pthread_mutex_lock(&ws->shmem_pool_mtx);
   for (uint32_t i = 0; i < ws->shmem_pool_count; i++) {
      if (ws->shmem_pool[i].id)
         ws->api.shmem_del(ws->shared, ws->shmem_pool[i].id);
   }
   ws->shmem_pool_count = 0;
   pthread_mutex_unlock(&ws->shmem_pool_mtx);

   if (ws->shared)
      CFRelease(ws->shared);
   if (ws->dev)
      CFRelease(ws->dev);
   if (ws->svc)
      IOObjectRelease(ws->svc);
   radv_ioaccel_api_unload(&ws->api);

   pthread_mutex_destroy(&ws->ctx_list_mtx);
   pthread_mutex_destroy(&ws->shmem_pool_mtx);
   pthread_cond_destroy(&ws->global_inflight_cond);
   pthread_mutex_destroy(&ws->global_inflight_mtx);
   pthread_mutex_destroy(&ws->slab_mtx);
   util_vma_heap_finish(&ws->va_heap_64bit);
   util_vma_heap_finish(&ws->va_heap_32bit);
   pthread_mutex_destroy(&ws->va_mtx);
   pthread_mutex_destroy(&ws->bo_list_mtx);
   free(ws);
}

VkResult
radv_ioaccel_winsys_create(const struct radeon_info *info, struct radeon_winsys **out_ws)
{
   struct radv_ioaccel_winsys *ws = calloc(1, sizeof(*ws));
   if (!ws)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   ws->info = *info;
   atomic_init(&ws->allocated_vram, 0);
   atomic_init(&ws->allocated_gtt, 0);
   pthread_mutex_init(&ws->bo_list_mtx, NULL);
   list_inithead(&ws->bo_list);
   pthread_mutex_init(&ws->slab_mtx, NULL);
   for (unsigned p = 0; p < RADV_IOACCEL_SLAB_NUM_POOLS; p++)
      list_inithead(&ws->slab_pools[p]);
   pthread_mutex_init(&ws->va_mtx, NULL);
   /* 32-bit VA window inside 0x00000004_xxxxxxxx (matches address32_hi = 0x4) */
   util_vma_heap_init(&ws->va_heap_32bit, 0x0000000480000000ULL, 0x7FFF0000ULL);
   ws->va_heap_32bit.alloc_high = false;
   /* 64-bit VA window [0x800000000, 0x2000000000) (96 GiB) for large / >4KB-aligned VRAM & GTT BOs */
   util_vma_heap_init(&ws->va_heap_64bit, 0x0000000800000000ULL, 0x1800000000ULL);
   ws->va_heap_64bit.alloc_high = false;
   pthread_mutex_init(&ws->global_inflight_mtx, NULL);
   pthread_cond_init(&ws->global_inflight_cond, NULL);
   pthread_mutex_init(&ws->shmem_pool_mtx, NULL);
   pthread_mutex_init(&ws->ctx_list_mtx, NULL);
   list_inithead(&ws->ctx_list);
   atomic_init(&ws->pending_batch_count, 0);

   if (!radv_ioaccel_api_load(&ws->api))
      goto fail;

   ws->svc = find_amd_ioaccelerator_service();
   if (!ws->svc)
      goto fail;

   ws->dev = ws->api.dev_create(ws->svc);
   if (!ws->dev)
      goto fail;

   ws->shared = ws->api.sh_create(ws->dev);
   if (!ws->shared)
      goto fail;

   ws->base.destroy = radv_ioaccel_winsys_destroy;
   ws->base.query_value = radv_ioaccel_query_value;
   ws->base.read_registers = radv_ioaccel_read_registers;
   ws->base.query_gpuvm_fault = radv_ioaccel_query_gpuvm_fault;
   ws->base.buffer_create = radv_ioaccel_buffer_create;
   ws->base.buffer_destroy = radv_ioaccel_buffer_destroy;
   ws->base.buffer_map = radv_ioaccel_buffer_map;
   ws->base.buffer_unmap = radv_ioaccel_buffer_unmap;
   ws->base.buffer_from_ptr = radv_ioaccel_buffer_from_ptr;
   ws->base.buffer_from_fd = radv_ioaccel_buffer_from_fd;
   ws->base.buffer_get_fd = radv_ioaccel_buffer_get_fd;
   ws->base.buffer_get_flags_from_fd = radv_ioaccel_buffer_get_flags_from_fd;
   ws->base.buffer_set_metadata = radv_ioaccel_buffer_set_metadata;
   ws->base.buffer_get_metadata = radv_ioaccel_buffer_get_metadata;
   ws->base.buffer_virtual_bind = radv_ioaccel_buffer_virtual_bind;
   ws->base.buffer_make_resident = radv_ioaccel_buffer_make_resident;
   ws->base.ctx_create = radv_ioaccel_ctx_create;
   ws->base.ctx_destroy = radv_ioaccel_ctx_destroy;
   ws->base.ctx_wait_idle = radv_ioaccel_ctx_wait_idle;
   ws->base.ctx_set_pstate = radv_ioaccel_ctx_set_pstate;
   ws->base.cs_domain = radv_ioaccel_cs_domain;
   ws->base.dump_bo_ranges = radv_ioaccel_dump_bo_ranges;
   ws->base.dump_bo_log = radv_ioaccel_dump_bo_log;
   ws->base.bo_wait_for_idle = radv_ioaccel_bo_wait_for_idle;
   ws->base.get_fd = radv_ioaccel_get_fd;
   ws->base.get_sync_provider = radv_ioaccel_get_sync_provider;
   ws->base.reserve_vmid = radv_ioaccel_reserve_vmid;
   ws->base.unreserve_vmid = radv_ioaccel_unreserve_vmid;

   radv_ioaccel_cs_init_functions(ws);
   radv_ioaccel_cs_init_restore_ib(ws);

   *out_ws = &ws->base;
   return VK_SUCCESS;

fail:
   radv_ioaccel_winsys_destroy(&ws->base);
   return VK_ERROR_INITIALIZATION_FAILED;
}

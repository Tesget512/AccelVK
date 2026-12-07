/*
 * AccelVK Gate 3B — Native Headless Vulkan 1.3 Compute Smoke Test on macOS RX 6750 GRE
 *
 * Directly dlopen()s Mesa RADV + ACO (libvulkan_radeon.dylib) via vk_icdGetInstanceProcAddr.
 * ZERO Metal.framework dependency, ZERO MoltenVK, ZERO Vulkan Loader required.
 *
 * Tests:
 *   --mode info     : Pure read-only enumeration + VkPhysicalDeviceProperties / features
 *   --mode compute  : Standard SPIR-V 1.3 Compute Storage Buffer write (64 threads, live ACO)
 *   --mode atomic64 : Standard SPIR-V 1.3 64-bit OpAtomicUMax (live ACO -> global_atomic_umax_x2)
 *   --mode all      : Run info -> compute -> atomic64 with Single-Strike recoveryCount guard
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES
#include "vulkan/vulkan_core.h"

#include "shaders/gate3b_write_u32_spv.h"
#include "shaders/gate3b_atomic_u64_spv.h"

typedef PFN_vkVoidFunction (*PFN_vk_icdGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (*PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *);

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static bool read_recovery_count(int64_t *out_val) {
    *out_val = -1;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!svc) return false;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop || CFGetTypeID(prop) != CFDictionaryGetTypeID()) {
        if (prop) CFRelease(prop);
        return false;
    }
    CFTypeRef num = CFDictionaryGetValue((CFDictionaryRef)prop, CFSTR("recoveryCount"));
    bool ok = (num && CFGetTypeID(num) == CFNumberGetTypeID() &&
               CFNumberGetValue((CFNumberRef)num, kCFNumberSInt64Type, out_val));
    CFRelease(prop);
    return ok;
}

#define CHECK_VK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "FAIL: %s returned VkResult=%d at line %d\n", #expr, (int)_r, __LINE__); \
        return 1; \
    } \
} while (0)

#define LOAD_INST(fn) PFN_##fn p_##fn = (PFN_##fn)get_inst_proc(instance, #fn); \
    if (!p_##fn) { fprintf(stderr, "FAIL: missing instance proc %s\n", #fn); return 1; }

#define LOAD_DEV(fn) PFN_##fn p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(device, #fn); \
    if (!p_##fn) { fprintf(stderr, "FAIL: missing device proc %s\n", #fn); return 1; }

static uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties *mp,
                                 uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && ((mp->memoryTypes[i].propertyFlags & req) == req))
            return i;
    }
    return UINT32_MAX;
}

static int run_compute_pipeline(
    VkDevice device,
    PFN_vkGetDeviceProcAddr p_vkGetDeviceProcAddr,
    const VkPhysicalDeviceMemoryProperties *mem_props,
    uint32_t queue_family,
    const uint32_t *spv_code,
    size_t spv_size_bytes,
    size_t buf_size,
    bool is_atomic64,
    const char *label
) {
    LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCreateBuffer);
    LOAD_DEV(vkDestroyBuffer);
    LOAD_DEV(vkGetBufferMemoryRequirements);
    LOAD_DEV(vkAllocateMemory);
    LOAD_DEV(vkFreeMemory);
    LOAD_DEV(vkBindBufferMemory);
    LOAD_DEV(vkMapMemory);
    LOAD_DEV(vkUnmapMemory);
    LOAD_DEV(vkCreateShaderModule);
    LOAD_DEV(vkDestroyShaderModule);
    LOAD_DEV(vkCreateDescriptorSetLayout);
    LOAD_DEV(vkDestroyDescriptorSetLayout);
    LOAD_DEV(vkCreatePipelineLayout);
    LOAD_DEV(vkDestroyPipelineLayout);
    LOAD_DEV(vkCreateComputePipelines);
    LOAD_DEV(vkDestroyPipeline);
    LOAD_DEV(vkCreateDescriptorPool);
    LOAD_DEV(vkDestroyDescriptorPool);
    LOAD_DEV(vkAllocateDescriptorSets);
    LOAD_DEV(vkUpdateDescriptorSets);
    LOAD_DEV(vkCreateCommandPool);
    LOAD_DEV(vkDestroyCommandPool);
    LOAD_DEV(vkAllocateCommandBuffers);
    LOAD_DEV(vkBeginCommandBuffer);
    LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkCmdBindPipeline);
    LOAD_DEV(vkCmdBindDescriptorSets);
    LOAD_DEV(vkCmdDispatch);
    LOAD_DEV(vkCmdPipelineBarrier);
    LOAD_DEV(vkCreateFence);
    LOAD_DEV(vkDestroyFence);
    LOAD_DEV(vkQueueSubmit);
    LOAD_DEV(vkWaitForFences);
    LOAD_DEV(vkQueueWaitIdle);

    int64_t rec_before = -1, rec_after = -1;
    read_recovery_count(&rec_before);
    printf("\n=== [%s] START (recoveryCount_before=%" PRId64 ") ===\n", label, rec_before);

    VkQueue queue = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(device, queue_family, 0, &queue);

    /* 1. Storage Buffer (HOST_VISIBLE | HOST_COHERENT) */
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = buf_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateBuffer(device, &bci, NULL, &buf));

    VkMemoryRequirements req;
    p_vkGetBufferMemoryRequirements(device, buf, &req);
    uint32_t mem_idx = find_memory_type(mem_props, req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mem_idx == UINT32_MAX) {
        fprintf(stderr, "FAIL: no HOST_VISIBLE|HOST_COHERENT memory type\n");
        return 1;
    }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = mem_idx,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateMemory(device, &mai, NULL, &mem));
    CHECK_VK(p_vkBindBufferMemory(device, buf, mem, 0));

    void *mapped = NULL;
    CHECK_VK(p_vkMapMemory(device, mem, 0, buf_size, 0, &mapped));
    memset(mapped, 0, buf_size);

    /* 2. Shader Module + Compute Pipeline (live SPIR-V -> NIR -> ACO -> RDNA2 ISA) */
    uint64_t t_compile0 = now_us();
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_size_bytes,
        .pCode = spv_code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateShaderModule(device, &smci, NULL, &mod));

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateDescriptorSetLayout(device, &dslci, NULL, &dsl));

    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreatePipelineLayout(device, &plci, NULL, &pl));

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = mod,
            .pName = "main",
        },
        .layout = pl,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));
    uint64_t compile_us = now_us() - t_compile0;
    printf("[%s] Live RADV+ACO SPIR-V->RDNA2 pipeline compiled in %" PRIu64 " us (spv=%zu bytes)\n",
           label, compile_us, spv_size_bytes);

    /* 3. Descriptor Pool & Set */
    VkDescriptorPoolSize pool_sz = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_sz,
    };
    VkDescriptorPool dp = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateDescriptorPool(device, &dpci, NULL, &dp));

    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateDescriptorSets(device, &dsai, &ds));

    VkDescriptorBufferInfo dbi = {
        .buffer = buf,
        .offset = 0,
        .range = buf_size,
    };
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &dbi,
    };
    p_vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);

    /* 4. Record Command Buffer */
    VkCommandPoolCreateInfo cmdpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queue_family,
    };
    VkCommandPool cmdp = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateCommandPool(device, &cmdpci, NULL, &cmdp));

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cmdp,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateCommandBuffers(device, &cbai, &cb));

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK_VK(p_vkBeginCommandBuffer(cb, &cbbi));
    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    p_vkCmdDispatch(cb, 1, 1, 1);

    VkMemoryBarrier host_bar = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &host_bar, 0, NULL, 0, NULL);
    CHECK_VK(p_vkEndCommandBuffer(cb));

    /* 5. Submit with Fence + 2-second safety timeout */
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateFence(device, &fci, NULL, &fence));

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    uint64_t t_sub0 = now_us();
    CHECK_VK(p_vkQueueSubmit(queue, 1, &si, fence));
    VkResult wres = p_vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000ULL);
    uint64_t gpu_us = now_us() - t_sub0;

    if (wres == VK_SUCCESS)
        p_vkQueueWaitIdle(queue);

    read_recovery_count(&rec_after);
    printf("[%s] Submit+Wait: VkResult=%d elapsed=%" PRIu64 " us recoveryCount: %" PRId64 " -> %" PRId64 "\n",
           label, (int)wres, gpu_us, rec_before, rec_after);

    int rc = 0;
    if (rec_before >= 0 && rec_after != rec_before) {
        fprintf(stderr, "CIRCUIT BREAKER TRIPPED: recoveryCount incremented %" PRId64 " -> %" PRId64 "!\n",
                rec_before, rec_after);
        rc = 2;
    } else if (wres != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkWaitForFences returned %d (timeout/error)\n", (int)wres);
        rc = 1;
    } else if (!is_atomic64) {
        const uint32_t *out = (const uint32_t *)mapped;
        int matched = 0;
        for (uint32_t i = 0; i < 64; i++) {
            uint32_t exp = 0x20260000u + i;
            if (out[i] == exp) {
                matched++;
            } else if (i < 8) {
                fprintf(stderr, "  MISMATCH[%u]: got 0x%08x expected 0x%08x\n", i, out[i], exp);
            }
        }
        printf("[%s] Readback: %d/64 exact (out[0]=0x%08x, out[31]=0x%08x, out[63]=0x%08x)\n",
               label, matched, out[0], out[31], out[63]);
        if (matched != 64) rc = 1;
    } else {
        const uint64_t *out = (const uint64_t *)mapped;
        uint64_t max_val = out[0];
        uint64_t exp_max = 0xCAFE003FBEEF003FULL;
        int matched_lanes = 0;
        for (uint32_t i = 0; i < 64; i++) {
            uint64_t exp = ((0xCAFE0000ULL | i) << 32) | (0xBEEF0000ULL | i);
            if (out[1 + i] == exp) matched_lanes++;
        }
        printf("[%s] Readback: atomicMax=0x%016" PRIx64 " (expected 0x%016" PRIx64 "), lanes=%d/64\n",
               label, max_val, exp_max, matched_lanes);
        if (max_val != exp_max || matched_lanes != 64) rc = 1;
    }

    p_vkUnmapMemory(device, mem);
    p_vkDestroyFence(device, fence, NULL);
    p_vkDestroyCommandPool(device, cmdp, NULL);
    p_vkDestroyDescriptorPool(device, dp, NULL);
    p_vkDestroyPipeline(device, pipe, NULL);
    p_vkDestroyPipelineLayout(device, pl, NULL);
    p_vkDestroyDescriptorSetLayout(device, dsl, NULL);
    p_vkDestroyShaderModule(device, mod, NULL);
    p_vkDestroyBuffer(device, buf, NULL);
    p_vkFreeMemory(device, mem, NULL);

    printf("=== [%s] %s ===\n", label, rc == 0 ? "PASS" : "FAIL");
    return rc;
}

int main(int argc, char **argv) {
    const char *icd_path = "build/mesa/src/amd/vulkan/libvulkan_radeon.dylib";
    const char *mode = "all";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd_path = argv[++i];
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = argv[++i];
    }

    printf("Loading Mesa RADV+ACO ICD: %s (mode=%s)\n", icd_path, mode);
    void *lib = dlopen(icd_path, RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "FAIL: dlopen(%s) failed: %s\n", icd_path, dlerror());
        return 1;
    }

    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) {
        uint32_t ver = 5;
        negotiate(&ver);
        printf("ICD negotiated interface version: %u\n", ver);
    }

    PFN_vk_icdGetInstanceProcAddr get_inst_proc =
        (PFN_vk_icdGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!get_inst_proc) {
        fprintf(stderr, "FAIL: dlsym(vk_icdGetInstanceProcAddr) failed\n");
        return 1;
    }

    PFN_vkCreateInstance p_vkCreateInstance = (PFN_vkCreateInstance)get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance");
    if (!p_vkCreateInstance) {
        fprintf(stderr, "FAIL: vkCreateInstance not found\n");
        return 1;
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "AccelVK-Gate3B",
        .applicationVersion = 1,
        .pEngineName = "AccelVK",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance instance = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateInstance(&ici, NULL, &instance));

    LOAD_INST(vkDestroyInstance);
    LOAD_INST(vkEnumeratePhysicalDevices);
    LOAD_INST(vkGetPhysicalDeviceProperties);
    LOAD_INST(vkGetPhysicalDeviceProperties2);
    LOAD_INST(vkGetPhysicalDeviceFeatures2);
    LOAD_INST(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(vkGetPhysicalDeviceMemoryProperties);
    LOAD_INST(vkCreateDevice);
    LOAD_INST(vkDestroyDevice);
    LOAD_INST(vkGetDeviceProcAddr);

    uint32_t pd_count = 0;
    CHECK_VK(p_vkEnumeratePhysicalDevices(instance, &pd_count, NULL));
    printf("vkEnumeratePhysicalDevices: count=%u\n", pd_count);
    if (pd_count == 0) {
        fprintf(stderr, "FAIL: 0 physical devices enumerated\n");
        p_vkDestroyInstance(instance, NULL);
        return 1;
    }

    VkPhysicalDevice pdevs[8];
    if (pd_count > 8) pd_count = 8;
    CHECK_VK(p_vkEnumeratePhysicalDevices(instance, &pd_count, pdevs));
    VkPhysicalDevice pd = pdevs[0];

    VkPhysicalDeviceDriverProperties drv_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
    };
    VkPhysicalDeviceProperties2 props2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &drv_props,
    };
    p_vkGetPhysicalDeviceProperties2(pd, &props2);
    const VkPhysicalDeviceProperties *p = &props2.properties;

    printf("\n=== VkPhysicalDeviceProperties ===\n");
    printf("  deviceName    : %s\n", p->deviceName);
    printf("  vendorID      : 0x%04x\n", p->vendorID);
    printf("  deviceID      : 0x%04x\n", p->deviceID);
    printf("  deviceType    : %u\n", p->deviceType);
    printf("  apiVersion    : %u.%u.%u\n",
           VK_API_VERSION_MAJOR(p->apiVersion),
           VK_API_VERSION_MINOR(p->apiVersion),
           VK_API_VERSION_PATCH(p->apiVersion));
    printf("  driverVersion : 0x%08x\n", p->driverVersion);
    printf("  driverName    : %s\n", drv_props.driverName);
    printf("  driverInfo    : %s\n", drv_props.driverInfo);
    printf("  maxComputeWG  : [%u, %u, %u] invocations=%u\n",
           p->limits.maxComputeWorkGroupSize[0],
           p->limits.maxComputeWorkGroupSize[1],
           p->limits.maxComputeWorkGroupSize[2],
           p->limits.maxComputeWorkGroupInvocations);

    VkPhysicalDeviceShaderAtomicInt64Features atomic64_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES,
    };
    VkPhysicalDeviceFeatures2 feat2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &atomic64_feat,
    };
    p_vkGetPhysicalDeviceFeatures2(pd, &feat2);
    printf("  shaderInt64   : %u\n", feat2.features.shaderInt64);
    printf("  bufferInt64Atm: %u\n", atomic64_feat.shaderBufferInt64Atomics);

    uint32_t qf_count = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, NULL);
    VkQueueFamilyProperties qfs[8];
    if (qf_count > 8) qf_count = 8;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs);
    uint32_t compute_qf = UINT32_MAX;
    uint32_t gfx_qf = UINT32_MAX;
    printf("  queueFamilies : %u\n", qf_count);
    for (uint32_t i = 0; i < qf_count; i++) {
        printf("    qf[%u]: flags=0x%x count=%u\n", i, qfs[i].queueFlags, qfs[i].queueCount);
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && compute_qf == UINT32_MAX)
            compute_qf = i;
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && gfx_qf == UINT32_MAX)
            gfx_qf = i;
    }
    if (compute_qf == UINT32_MAX) compute_qf = gfx_qf;

    VkPhysicalDeviceMemoryProperties mem_props;
    p_vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);
    printf("  memoryHeaps   : %u\n", mem_props.memoryHeapCount);
    for (uint32_t i = 0; i < mem_props.memoryHeapCount; i++) {
        printf("    heap[%u]: size=%" PRIu64 " MiB flags=0x%x\n",
               i, mem_props.memoryHeaps[i].size / (1024ULL * 1024ULL), mem_props.memoryHeaps[i].flags);
    }

    if (!strcmp(mode, "info")) {
        p_vkDestroyInstance(instance, NULL);
        dlclose(lib);
        printf("=== [info] PASS ===\n");
        return 0;
    }

    /* Create logical VkDevice on dedicated Compute (ACE) queue family */
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = compute_qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkPhysicalDeviceShaderAtomicInt64Features enable_atomic64 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES,
        .shaderBufferInt64Atomics = atomic64_feat.shaderBufferInt64Atomics,
    };
    VkPhysicalDeviceFeatures enable_feat = {
        .shaderInt64 = feat2.features.shaderInt64,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &enable_atomic64,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &dqci,
        .pEnabledFeatures = &enable_feat,
    };
    VkDevice device = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateDevice(pd, &dci, NULL, &device));
    printf("Created VkDevice on queueFamily=%u (Async Compute / ACE)\n", compute_qf);

    int rc = 0;
    if (!strcmp(mode, "compute") || !strcmp(mode, "all")) {
        rc = run_compute_pipeline(device, p_vkGetDeviceProcAddr, &mem_props, compute_qf,
                                  gate3b_write_u32_spv, sizeof(gate3b_write_u32_spv),
                                  64 * sizeof(uint32_t), false, "SPIR-V Compute StorageBuffer");
        if (rc != 0) goto done;
    }
    if (!strcmp(mode, "atomic64") || !strcmp(mode, "all")) {
        if (!feat2.features.shaderInt64 || !atomic64_feat.shaderBufferInt64Atomics) {
            fprintf(stderr, "SKIP: shaderBufferInt64Atomics not supported\n");
        } else {
            rc = run_compute_pipeline(device, p_vkGetDeviceProcAddr, &mem_props, compute_qf,
                                      gate3b_atomic_u64_spv, sizeof(gate3b_atomic_u64_spv),
                                      65 * sizeof(uint64_t), true, "SPIR-V 64-bit OpAtomicUMax");
        }
    }

done:
    p_vkDestroyDevice(device, NULL);
    p_vkDestroyInstance(instance, NULL);
    dlclose(lib);
    return rc;
}

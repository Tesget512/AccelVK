/*
 * AccelVK Gate 5G — Pure User-Mode Ray Tracing Smoke & Stability Ladder on macOS Navi 22
 *
 * Exercises real GPU compilation, BVH building, ray query, and ray tracing pipeline
 * completely outside Wine:
 *   - stage1 : Minimal 1-triangle BLAS + 1-instance TLAS + VK_KHR_ray_query compute readback
 *   - stage2 : Minimal VK_KHR_ray_tracing_pipeline (raygen + miss + closest-hit SBT + vkCmdTraceRaysKHR)
 *   - stage3 : Medium-scale BVH ladder (1k -> 10k -> 50k triangles, plus optional custom --tris / --instances)
 *
 * Enforces Single-Strike IOAccelerator recoveryCount verification before and after every step.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <vulkan/vulkan.h>

#include "shaders/gate5g_rayquery_comp_spv.h"
#include "shaders/gate5g_rt_rgen_spv.h"
#include "shaders/gate5g_rt_rmiss_spv.h"
#include "shaders/gate5g_rt_rchit_spv.h"

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static uint64_t align_up_u64(uint64_t val, uint64_t align) {
    if (align <= 1) return val;
    return (val + align - 1) & ~(align - 1);
}

static bool read_recovery_count_sum(int64_t *out_sum) {
    *out_sum = -1;
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS)
        return false;
    int64_t sum = 0;
    bool found = false;
    io_service_t svc;
    while ((svc = IOIteratorNext(it)) != 0) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
        if (prop && CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
            CFTypeRef num = CFDictionaryGetValue((CFDictionaryRef)prop, CFSTR("recoveryCount"));
            int64_t val = 0;
            if (num && CFGetTypeID(num) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)num, kCFNumberSInt64Type, &val)) {
                sum += val;
                found = true;
            }
        }
        if (prop) CFRelease(prop);
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    if (!found) return false;
    *out_sum = sum;
    return true;
}

#define CHECK_VK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "FAIL: %s returned VkResult=%d at line %d\n", #expr, (int)_r, __LINE__); \
        return 1; \
    } \
} while (0)

struct buf_alloc {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
    VkDeviceAddress bda;
    uint32_t mem_type_idx;
    VkMemoryPropertyFlags mem_flags;
    void *mapped;
};

struct vk_ctx {
    VkInstance inst;
    VkPhysicalDevice pdev;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem_props;
    VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props;
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rt_props;
    uint32_t gfx_qf;
    uint32_t compute_qf;
    uint32_t active_qf;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;

    bool has_accel_struct;
    bool has_ray_query;
    bool has_rt_pipeline;
    bool prefer_compute_queue;
    bool prefer_host_scratch;

    PFN_vkGetBufferDeviceAddressKHR pfn_get_bda;
    PFN_vkGetAccelerationStructureBuildSizesKHR pfn_get_as_build_sizes;
    PFN_vkCreateAccelerationStructureKHR pfn_create_as;
    PFN_vkDestroyAccelerationStructureKHR pfn_destroy_as;
    PFN_vkGetAccelerationStructureDeviceAddressKHR pfn_get_as_bda;
    PFN_vkCmdBuildAccelerationStructuresKHR pfn_cmd_build_as;
    PFN_vkCreateRayTracingPipelinesKHR pfn_create_rt_pipelines;
    PFN_vkGetRayTracingShaderGroupHandlesKHR pfn_get_rt_group_handles;
    PFN_vkCmdTraceRaysKHR pfn_cmd_trace_rays;
};

static bool has_ext(const VkExtensionProperties *exts, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static uint32_t find_mem_type(const struct vk_ctx *c, uint32_t bits,
                              VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid) {
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags pf = c->mem_props.memoryTypes[i].propertyFlags;
        if ((pf & req) == req && (pf & forbid) == 0)
            return i;
    }
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags pf = c->mem_props.memoryTypes[i].propertyFlags;
        if ((pf & req) == req)
            return i;
    }
    return UINT32_MAX;
}

static const char *mem_domain_label(VkMemoryPropertyFlags f) {
    if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        return "VRAM_PRIVATE";
    if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        return "VRAM_BAR_VIS";
    if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        return "GART_HOST_VIS";
    return "OTHER";
}

static int alloc_buffer(const struct vk_ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags req_flags, VkMemoryPropertyFlags forbid_flags,
                        bool map_mem, struct buf_alloc *out) {
    memset(out, 0, sizeof(*out));
    out->size = size;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    CHECK_VK(vkCreateBuffer(c->dev, &bci, NULL, &out->buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(c->dev, out->buf, &mr);
    uint32_t mt = find_mem_type(c, mr.memoryTypeBits, req_flags, forbid_flags);
    if (mt == UINT32_MAX) {
        fprintf(stderr, "FAIL: no memory type for bits=0x%x req=0x%x\n", mr.memoryTypeBits, req_flags);
        vkDestroyBuffer(c->dev, out->buf, NULL);
        out->buf = VK_NULL_HANDLE;
        return 1;
    }
    out->mem_type_idx = mt;
    out->mem_flags = c->mem_props.memoryTypes[mt].propertyFlags;
    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
                     ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? &afi : NULL,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    CHECK_VK(vkAllocateMemory(c->dev, &mai, NULL, &out->mem));
    CHECK_VK(vkBindBufferMemory(c->dev, out->buf, out->mem, 0));
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        VkBufferDeviceAddressInfo bdai = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = out->buf,
        };
        out->bda = c->pfn_get_bda(c->dev, &bdai);
    }
    if (map_mem) {
        CHECK_VK(vkMapMemory(c->dev, out->mem, 0, size, 0, &out->mapped));
    }
    return 0;
}

static void free_buffer(const struct vk_ctx *c, struct buf_alloc *b) {
    if (b->mapped && b->mem) {
        vkUnmapMemory(c->dev, b->mem);
        b->mapped = NULL;
    }
    if (b->buf) {
        vkDestroyBuffer(c->dev, b->buf, NULL);
        b->buf = VK_NULL_HANDLE;
    }
    if (b->mem) {
        vkFreeMemory(c->dev, b->mem, NULL);
        b->mem = VK_NULL_HANDLE;
    }
}

static int begin_oneshot(const struct vk_ctx *c, VkCommandBuffer *out_cb) {
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    CHECK_VK(vkAllocateCommandBuffers(c->dev, &ai, out_cb));
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK_VK(vkBeginCommandBuffer(*out_cb, &bi));
    return 0;
}

static int end_submit_wait(const struct vk_ctx *c, VkCommandBuffer cb, double *out_ms) {
    CHECK_VK(vkEndCommandBuffer(cb));
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK_VK(vkCreateFence(c->dev, &fci, NULL, &fence));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    double t0 = now_ms();
    VkResult r = vkQueueSubmit(c->queue, 1, &si, fence);
    if (r == VK_SUCCESS) {
        r = vkWaitForFences(c->dev, 1, &fence, VK_TRUE, 15ULL * 1000000000ULL);
    }
    double t1 = now_ms();
    if (out_ms) *out_ms = t1 - t0;
    vkDestroyFence(c->dev, fence, NULL);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "FAIL: submit/wait returned VkResult=%d (elapsed=%.2f ms)\n", (int)r, t1 - t0);
        return 1;
    }
    return 0;
}

static int create_shader_module(const struct vk_ctx *c, const uint32_t *code, size_t size_bytes,
                                VkShaderModule *out_mod) {
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = size_bytes,
        .pCode = code,
    };
    CHECK_VK(vkCreateShaderModule(c->dev, &ci, NULL, out_mod));
    return 0;
}

struct bvh_bundle {
    VkAccelerationStructureKHR blas;
    struct buf_alloc blas_buf;
    VkDeviceAddress blas_bda;
    VkAccelerationStructureKHR tlas;
    struct buf_alloc tlas_buf;
    VkDeviceAddress tlas_bda;
    struct buf_alloc vtx_buf;
    struct buf_alloc inst_buf;
    struct buf_alloc scratch_buf;
    double blas_build_ms;
    double tlas_build_ms;
    VkDeviceSize blas_as_size;
    VkDeviceSize blas_scratch_size;
    VkDeviceSize tlas_as_size;
    VkDeviceSize tlas_scratch_size;
};

static void destroy_bvh_bundle(const struct vk_ctx *c, struct bvh_bundle *b) {
    if (b->tlas) { c->pfn_destroy_as(c->dev, b->tlas, NULL); b->tlas = VK_NULL_HANDLE; }
    if (b->blas) { c->pfn_destroy_as(c->dev, b->blas, NULL); b->blas = VK_NULL_HANDLE; }
    free_buffer(c, &b->scratch_buf);
    free_buffer(c, &b->inst_buf);
    free_buffer(c, &b->vtx_buf);
    free_buffer(c, &b->tlas_buf);
    free_buffer(c, &b->blas_buf);
}

static int build_bvh_scene(const struct vk_ctx *c, uint32_t num_tris, uint32_t num_instances,
                           struct bvh_bundle *out) {
    memset(out, 0, sizeof(*out));

    VkDeviceSize vtx_bytes = (VkDeviceSize)num_tris * 3u * 3u * sizeof(float);
    if (alloc_buffer(c, vtx_bytes,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     true, &out->vtx_buf) != 0)
        return 1;

    float *v = (float *)out->vtx_buf.mapped;
    v[0] = -0.6f; v[1] = -0.6f; v[2] = 0.0f;
    v[3] =  0.6f; v[4] = -0.6f; v[5] = 0.0f;
    v[6] =  0.0f; v[7] =  0.6f; v[8] = 0.0f;
    for (uint32_t i = 1; i < num_tris; i++) {
        uint32_t gx = (i - 1) % 256u;
        uint32_t gy = (i - 1) / 256u;
        float cx = -50.0f + (float)gx * 0.4f;
        float cy = -50.0f + (float)gy * 0.4f;
        float cz = -5.0f - (float)(i % 16u) * 0.25f;
        float *tv = v + (size_t)i * 9u;
        tv[0] = cx;        tv[1] = cy;        tv[2] = cz;
        tv[3] = cx + 0.3f; tv[4] = cy;        tv[5] = cz;
        tv[6] = cx + 0.15f; tv[7] = cy + 0.3f; tv[8] = cz;
    }

    VkAccelerationStructureGeometryKHR blas_geom = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.triangles = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
            .vertexData.deviceAddress = out->vtx_buf.bda,
            .vertexStride = 3u * sizeof(float),
            .maxVertex = num_tris * 3u - 1u,
            .indexType = VK_INDEX_TYPE_NONE_KHR,
        },
    };
    VkAccelerationStructureBuildGeometryInfoKHR blas_bgi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = &blas_geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR blas_sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    c->pfn_get_as_build_sizes(c->dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                              &blas_bgi, &num_tris, &blas_sizes);
    out->blas_as_size = blas_sizes.accelerationStructureSize;
    out->blas_scratch_size = blas_sizes.buildScratchSize;

    if (alloc_buffer(c, blas_sizes.accelerationStructureSize,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                     false, &out->blas_buf) != 0)
        return 1;

    VkAccelerationStructureCreateInfoKHR blas_ci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = out->blas_buf.buf,
        .offset = 0,
        .size = blas_sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    CHECK_VK(c->pfn_create_as(c->dev, &blas_ci, NULL, &out->blas));
    VkAccelerationStructureDeviceAddressInfoKHR blas_dai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = out->blas,
    };
    out->blas_bda = c->pfn_get_as_bda(c->dev, &blas_dai);

    VkDeviceSize inst_bytes = (VkDeviceSize)num_instances * sizeof(VkAccelerationStructureInstanceKHR);
    if (alloc_buffer(c, inst_bytes,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     true, &out->inst_buf) != 0)
        return 1;

    VkAccelerationStructureInstanceKHR *insts = (VkAccelerationStructureInstanceKHR *)out->inst_buf.mapped;
    memset(insts, 0, inst_bytes);
    for (uint32_t i = 0; i < num_instances; i++) {
        insts[i].transform.matrix[0][0] = 1.0f;
        insts[i].transform.matrix[1][1] = 1.0f;
        insts[i].transform.matrix[2][2] = 1.0f;
        if (i > 0) {
            insts[i].transform.matrix[0][3] = 20.0f + (float)((i - 1) % 256u) * 2.0f;
            insts[i].transform.matrix[1][3] = 20.0f + (float)((i - 1) / 256u) * 2.0f;
            insts[i].transform.matrix[2][3] = -20.0f;
        }
        insts[i].instanceCustomIndex = i & 0xFFFFFFu;
        insts[i].mask = 0xFFu;
        insts[i].instanceShaderBindingTableRecordOffset = 0;
        insts[i].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        insts[i].accelerationStructureReference = out->blas_bda;
    }

    VkAccelerationStructureGeometryKHR tlas_geom = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.instances = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
            .arrayOfPointers = VK_FALSE,
            .data.deviceAddress = out->inst_buf.bda,
        },
    };
    VkAccelerationStructureBuildGeometryInfoKHR tlas_bgi = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = 1,
        .pGeometries = &tlas_geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR tlas_sizes = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    c->pfn_get_as_build_sizes(c->dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                              &tlas_bgi, &num_instances, &tlas_sizes);
    out->tlas_as_size = tlas_sizes.accelerationStructureSize;
    out->tlas_scratch_size = tlas_sizes.buildScratchSize;

    if (alloc_buffer(c, tlas_sizes.accelerationStructureSize,
                     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                     false, &out->tlas_buf) != 0)
        return 1;

    VkAccelerationStructureCreateInfoKHR tlas_ci = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = out->tlas_buf.buf,
        .offset = 0,
        .size = tlas_sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    };
    CHECK_VK(c->pfn_create_as(c->dev, &tlas_ci, NULL, &out->tlas));
    VkAccelerationStructureDeviceAddressInfoKHR tlas_dai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = out->tlas,
    };
    out->tlas_bda = c->pfn_get_as_bda(c->dev, &tlas_dai);

    uint64_t scratch_align = c->as_props.minAccelerationStructureScratchOffsetAlignment;
    if (scratch_align < 256) scratch_align = 256;
    VkDeviceSize max_scratch = blas_sizes.buildScratchSize > tlas_sizes.buildScratchSize
                                   ? blas_sizes.buildScratchSize : tlas_sizes.buildScratchSize;
    VkDeviceSize scratch_alloc = max_scratch + scratch_align;
    VkMemoryPropertyFlags scratch_req = c->prefer_host_scratch
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    VkMemoryPropertyFlags scratch_forbid = c->prefer_host_scratch
        ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
        : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    if (alloc_buffer(c, scratch_alloc,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     scratch_req, scratch_forbid, false, &out->scratch_buf) != 0)
        return 1;

    VkDeviceAddress scratch_bda = align_up_u64(out->scratch_buf.bda, scratch_align);

    printf("  [BVH alloc] tris=%u insts=%u | vtx=%.2f MiB (%s) | blas=%.2f MiB (%s) | tlas=%.2f MiB (%s) | scratch=%.2f MiB (%s, align=%" PRIu64 " bda=0x%" PRIx64 ")\n",
           num_tris, num_instances,
           (double)vtx_bytes / (1024.0 * 1024.0), mem_domain_label(out->vtx_buf.mem_flags),
           (double)blas_sizes.accelerationStructureSize / (1024.0 * 1024.0), mem_domain_label(out->blas_buf.mem_flags),
           (double)tlas_sizes.accelerationStructureSize / (1024.0 * 1024.0), mem_domain_label(out->tlas_buf.mem_flags),
           (double)max_scratch / (1024.0 * 1024.0), mem_domain_label(out->scratch_buf.mem_flags),
           scratch_align, scratch_bda);
    fflush(stdout);

    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (begin_oneshot(c, &cb) != 0) return 1;
    blas_bgi.dstAccelerationStructure = out->blas;
    blas_bgi.scratchData.deviceAddress = scratch_bda;
    VkAccelerationStructureBuildRangeInfoKHR blas_range = {
        .primitiveCount = num_tris,
        .primitiveOffset = 0,
        .firstVertex = 0,
        .transformOffset = 0,
    };
    const VkAccelerationStructureBuildRangeInfoKHR *p_blas_range = &blas_range;
    c->pfn_cmd_build_as(cb, 1, &blas_bgi, &p_blas_range);
    if (end_submit_wait(c, cb, &out->blas_build_ms) != 0) return 1;

    if (begin_oneshot(c, &cb) != 0) return 1;
    tlas_bgi.dstAccelerationStructure = out->tlas;
    tlas_bgi.scratchData.deviceAddress = scratch_bda;
    VkAccelerationStructureBuildRangeInfoKHR tlas_range = {
        .primitiveCount = num_instances,
        .primitiveOffset = 0,
        .firstVertex = 0,
        .transformOffset = 0,
    };
    const VkAccelerationStructureBuildRangeInfoKHR *p_tlas_range = &tlas_range;
    c->pfn_cmd_build_as(cb, 1, &tlas_bgi, &p_tlas_range);
    if (end_submit_wait(c, cb, &out->tlas_build_ms) != 0) return 1;

    return 0;
}

static int dump_as_buffer(const struct vk_ctx *c, const char *label, const struct buf_alloc *src, VkDeviceAddress bda) {
    VkDeviceSize dump_sz = src->size < 1024 ? src->size : 1024;
    struct buf_alloc rb = {0};
    if (alloc_buffer(c, dump_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true, &rb) != 0)
        return 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (begin_oneshot(c, &cb) != 0) { free_buffer(c, &rb); return 1; }
    VkBufferCopy reg = { 0, 0, dump_sz };
    vkCmdCopyBuffer(cb, src->buf, rb.buf, 1, &reg);
    double ms = 0.0;
    int rc = end_submit_wait(c, cb, &ms);
    if (rc == 0) {
        const uint32_t *w = (const uint32_t *)rb.mapped;
        printf("  [DUMP %s] bda=0x%" PRIx64 " size=%" PRIu64 " (dumping %" PRIu64 " bytes):\n",
               label, (uint64_t)bda, (uint64_t)src->size, (uint64_t)dump_sz);
        for (uint32_t i = 0; i < dump_sz / 4u; i += 4) {
            if (w[i] == 0 && w[i+1] == 0 && w[i+2] == 0 && w[i+3] == 0)
                continue;
            printf("    +0x%03x: %08x %08x %08x %08x\n", i * 4u, w[i], w[i+1], w[i+2], w[i+3]);
        }
    }
    free_buffer(c, &rb);
    return rc;
}

static int run_ray_query_verify(const struct vk_ctx *c, VkAccelerationStructureKHR tlas, double *out_ms) {
    int rc = 1;
    struct buf_alloc out_buf = {0};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet ds = VK_NULL_HANDLE;

    if (alloc_buffer(c, 4 * 4 * sizeof(float),
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     true, &out_buf) != 0)
        goto cleanup;
    memset(out_buf.mapped, 0xCC, out_buf.size);

    VkDescriptorSetLayoutBinding bindings[2] = {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        },
    };
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(c->dev, &dsl_ci, NULL, &dsl) != VK_SUCCESS) goto cleanup;

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = 8 * 4 * sizeof(float),
    };
    VkPipelineLayoutCreateInfo pl_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(c->dev, &pl_ci, NULL, &pl) != VK_SUCCESS) goto cleanup;

    if (create_shader_module(c, gate5g_rayquery_comp_spv, sizeof(gate5g_rayquery_comp_spv), &sm) != 0)
        goto cleanup;

    VkComputePipelineCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = "main",
        },
        .layout = pl,
    };
    if (vkCreateComputePipelines(c->dev, VK_NULL_HANDLE, 1, &cp_ci, NULL, &pipe) != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkCreateComputePipelines(ray_query) failed\n");
        goto cleanup;
    }

    VkDescriptorPoolSize pool_sizes[2] = {
        { .type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .descriptorCount = 1 },
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1 },
    };
    VkDescriptorPoolCreateInfo dp_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 2,
        .pPoolSizes = pool_sizes,
    };
    if (vkCreateDescriptorPool(c->dev, &dp_ci, NULL, &dp) != VK_SUCCESS) goto cleanup;

    VkDescriptorSetAllocateInfo ds_ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    if (vkAllocateDescriptorSets(c->dev, &ds_ai, &ds) != VK_SUCCESS) goto cleanup;

    VkWriteDescriptorSetAccelerationStructureKHR w_as = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &tlas,
    };
    VkDescriptorBufferInfo dbi = { .buffer = out_buf.buf, .offset = 0, .range = out_buf.size };
    VkWriteDescriptorSet writes[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &w_as,
            .dstSet = ds,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi,
        },
    };
    vkUpdateDescriptorSets(c->dev, 2, writes, 0, NULL);

    struct {
        float origins[4][4];
        float dirs[4][4];
    } pc = {
        .origins = {
            {  0.0f,  0.0f, 1.0f, 0.0f },
            {  0.0f, -0.3f, 2.5f, 0.0f },
            { -500.0f, -500.0f, 1.0f, 0.0f },
            { -0.2f, -0.2f, 1.5f, 0.0f },
        },
        .dirs = {
            { 0.0f, 0.0f, -1.0f, 0.0f },
            { 0.0f, 0.0f, -1.0f, 0.0f },
            { 0.0f, 0.0f, -1.0f, 0.0f },
            { 0.0f, 0.0f, -1.0f, 0.0f },
        },
    };

    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (begin_oneshot(c, &cb) != 0) goto cleanup;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cb, 4, 1, 1);
    if (end_submit_wait(c, cb, out_ms) != 0) goto cleanup;

    const float *res = (const float *)out_buf.mapped;
    for (int i = 0; i < 4; i++) {
        printf("    ray[%d]: hit=%.1f t=%.4f bary=(%.4f, %.4f)\n",
               i, res[i * 4 + 0], res[i * 4 + 1], res[i * 4 + 2], res[i * 4 + 3]);
    }
    bool ok = (res[0] == 1.0f && fabsf(res[1] - 1.0f) < 1e-3f) &&
              (res[4] == 1.0f && fabsf(res[5] - 2.5f) < 1e-3f) &&
              (res[8] == 0.0f) &&
              (res[12] == 1.0f && fabsf(res[13] - 1.5f) < 1e-3f);
    if (!ok) {
        fprintf(stderr, "FAIL: ray_query readback mismatch!\n");
        goto cleanup;
    }
    rc = 0;

cleanup:
    if (dp) vkDestroyDescriptorPool(c->dev, dp, NULL);
    if (pipe) vkDestroyPipeline(c->dev, pipe, NULL);
    if (sm) vkDestroyShaderModule(c->dev, sm, NULL);
    if (pl) vkDestroyPipelineLayout(c->dev, pl, NULL);
    if (dsl) vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
    free_buffer(c, &out_buf);
    return rc;
}

static int run_rt_pipeline_verify(const struct vk_ctx *c, VkAccelerationStructureKHR tlas, double *out_ms) {
    int rc = 1;
    const uint32_t W = 16, H = 16;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory img_mem = VK_NULL_HANDLE;
    VkImageView img_view = VK_NULL_HANDLE;
    struct buf_alloc readback = {0};
    struct buf_alloc sbt = {0};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule sm_rgen = VK_NULL_HANDLE, sm_rmiss = VK_NULL_HANDLE, sm_rchit = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet ds = VK_NULL_HANDLE;

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(c->dev, &ici, NULL, &img) != VK_SUCCESS) goto cleanup;
    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(c->dev, img, &imr);
    uint32_t imt = find_mem_type(c, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (imt == UINT32_MAX) goto cleanup;
    VkMemoryAllocateInfo imai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imr.size,
        .memoryTypeIndex = imt,
    };
    if (vkAllocateMemory(c->dev, &imai, NULL, &img_mem) != VK_SUCCESS) goto cleanup;
    if (vkBindImageMemory(c->dev, img, img_mem, 0) != VK_SUCCESS) goto cleanup;

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vkCreateImageView(c->dev, &ivci, NULL, &img_view) != VK_SUCCESS) goto cleanup;

    if (alloc_buffer(c, (VkDeviceSize)W * H * 4u,
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     true, &readback) != 0)
        goto cleanup;

    VkDescriptorSetLayoutBinding bindings[2] = {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        },
    };
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(c->dev, &dsl_ci, NULL, &dsl) != VK_SUCCESS) goto cleanup;
    VkPipelineLayoutCreateInfo pl_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
    };
    if (vkCreatePipelineLayout(c->dev, &pl_ci, NULL, &pl) != VK_SUCCESS) goto cleanup;

    if (create_shader_module(c, gate5g_rt_rgen_spv, sizeof(gate5g_rt_rgen_spv), &sm_rgen) != 0 ||
        create_shader_module(c, gate5g_rt_rmiss_spv, sizeof(gate5g_rt_rmiss_spv), &sm_rmiss) != 0 ||
        create_shader_module(c, gate5g_rt_rchit_spv, sizeof(gate5g_rt_rchit_spv), &sm_rchit) != 0)
        goto cleanup;

    VkPipelineShaderStageCreateInfo stages[3] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR, .module = sm_rgen, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_MISS_BIT_KHR, .module = sm_rmiss, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, .module = sm_rchit, .pName = "main" },
    };
    VkRayTracingShaderGroupCreateInfoKHR groups[3] = {
        {
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
            .generalShader = 0,
            .closestHitShader = VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
            .generalShader = 1,
            .closestHitShader = VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR,
        },
        {
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
            .generalShader = VK_SHADER_UNUSED_KHR,
            .closestHitShader = 2,
            .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR,
        },
    };
    VkRayTracingPipelineCreateInfoKHR rt_ci = {
        .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
        .stageCount = 3,
        .pStages = stages,
        .groupCount = 3,
        .pGroups = groups,
        .maxPipelineRayRecursionDepth = 1,
        .layout = pl,
    };
    VkResult r = c->pfn_create_rt_pipelines(c->dev, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rt_ci, NULL, &pipe);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkCreateRayTracingPipelinesKHR returned %d\n", (int)r);
        goto cleanup;
    }

    uint32_t handle_sz = c->rt_props.shaderGroupHandleSize;
    uint32_t base_align = c->rt_props.shaderGroupBaseAlignment;
    uint32_t handle_align = c->rt_props.shaderGroupHandleAlignment;
    uint64_t region_stride = align_up_u64(align_up_u64(handle_sz, handle_align), base_align);
    uint8_t handles[3 * 128];
    if (handle_sz > 128) goto cleanup;
    if (c->pfn_get_rt_group_handles(c->dev, pipe, 0, 3, 3 * handle_sz, handles) != VK_SUCCESS)
        goto cleanup;

    if (alloc_buffer(c, region_stride * 3 + base_align,
                     VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                     true, &sbt) != 0)
        goto cleanup;

    uint64_t sbt_base_va = align_up_u64(sbt.bda, base_align);
    uint64_t sbt_off = sbt_base_va - sbt.bda;
    uint8_t *sbt_ptr = (uint8_t *)sbt.mapped + sbt_off;
    memset(sbt.mapped, 0, sbt.size);
    memcpy(sbt_ptr + 0 * region_stride, handles + 0 * handle_sz, handle_sz);
    memcpy(sbt_ptr + 1 * region_stride, handles + 1 * handle_sz, handle_sz);
    memcpy(sbt_ptr + 2 * region_stride, handles + 2 * handle_sz, handle_sz);

    VkDescriptorPoolSize pool_sizes[2] = {
        { .type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .descriptorCount = 1 },
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1 },
    };
    VkDescriptorPoolCreateInfo dp_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 2,
        .pPoolSizes = pool_sizes,
    };
    if (vkCreateDescriptorPool(c->dev, &dp_ci, NULL, &dp) != VK_SUCCESS) goto cleanup;
    VkDescriptorSetAllocateInfo ds_ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    if (vkAllocateDescriptorSets(c->dev, &ds_ai, &ds) != VK_SUCCESS) goto cleanup;

    VkWriteDescriptorSetAccelerationStructureKHR w_as = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1,
        .pAccelerationStructures = &tlas,
    };
    VkDescriptorImageInfo dii = { .imageView = img_view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet writes[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &w_as,
            .dstSet = ds,
            .dstBinding = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        },
        {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &dii,
        },
    };
    vkUpdateDescriptorSets(c->dev, 2, writes, 0, NULL);

    VkStridedDeviceAddressRegionKHR rgen_reg = { sbt_base_va + 0 * region_stride, region_stride, region_stride };
    VkStridedDeviceAddressRegionKHR miss_reg = { sbt_base_va + 1 * region_stride, region_stride, region_stride };
    VkStridedDeviceAddressRegionKHR hit_reg  = { sbt_base_va + 2 * region_stride, region_stride, region_stride };
    VkStridedDeviceAddressRegionKHR call_reg = { 0, 0, 0 };

    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (begin_oneshot(c, &cb) != 0) goto cleanup;

    VkImageMemoryBarrier to_gen = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
                         0, 0, NULL, 0, NULL, 1, &to_gen);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pl, 0, 1, &ds, 0, NULL);
    c->pfn_cmd_trace_rays(cb, &rgen_reg, &miss_reg, &hit_reg, &call_reg, W, H, 1);

    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &to_src);

    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { W, H, 1 },
    };
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1, &bic);
    if (end_submit_wait(c, cb, out_ms) != 0) goto cleanup;

    const uint8_t *px = (const uint8_t *)readback.mapped;
    uint32_t hit_pixels = 0, miss_pixels = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            const uint8_t *p = px + (y * W + x) * 4u;
            if (abs((int)p[0] - 26) <= 2 && abs((int)p[1] - 51) <= 2 && abs((int)p[2] - 102) <= 2 && p[3] == 255) {
                miss_pixels++;
            } else if (p[3] == 255 && ((int)p[0] + (int)p[1] + (int)p[2]) >= 245) {
                hit_pixels++;
            }
        }
    }
    const uint8_t *center = px + ((H / 2) * W + (W / 2)) * 4u;
    const uint8_t *corner = px;
    printf("    RT 16x16 readback: hit_pixels=%u miss_pixels=%u (total=%u) | center=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)\n",
           hit_pixels, miss_pixels, W * H,
           center[0], center[1], center[2], center[3],
           corner[0], corner[1], corner[2], corner[3]);
    if (hit_pixels == 0 || miss_pixels == 0 || (hit_pixels + miss_pixels) != W * H) {
        fprintf(stderr, "FAIL: RT pipeline pixel readback mismatch!\n");
        goto cleanup;
    }
    rc = 0;

cleanup:
    if (dp) vkDestroyDescriptorPool(c->dev, dp, NULL);
    if (pipe) vkDestroyPipeline(c->dev, pipe, NULL);
    if (sm_rgen) vkDestroyShaderModule(c->dev, sm_rgen, NULL);
    if (sm_rmiss) vkDestroyShaderModule(c->dev, sm_rmiss, NULL);
    if (sm_rchit) vkDestroyShaderModule(c->dev, sm_rchit, NULL);
    if (pl) vkDestroyPipelineLayout(c->dev, pl, NULL);
    if (dsl) vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
    free_buffer(c, &sbt);
    free_buffer(c, &readback);
    if (img_view) vkDestroyImageView(c->dev, img_view, NULL);
    if (img) vkDestroyImage(c->dev, img, NULL);
    if (img_mem) vkFreeMemory(c->dev, img_mem, NULL);
    return rc;
}

static int check_single_strike(const char *label, int64_t before, int64_t *after_out) {
    int64_t after = -1;
    if (!read_recovery_count_sum(&after)) {
        fprintf(stderr, "FAIL [%s]: could not read IOAccelerator recoveryCount\n", label);
        return 1;
    }
    if (after_out) *after_out = after;
    if (after != before) {
        fprintf(stderr, "CIRCUIT BREAKER TRIPPED [%s]: recoveryCount %" PRId64 " -> %" PRId64 " (ABORTING ALL FURTHER GPU WORK)\n",
                label, before, after);
        return 2;
    }
    return 0;
}

int main(int argc, char **argv) {
    bool run_s1 = false, run_s2 = false, run_s3 = false;
    bool dump_bvh = false;
    bool explicit_stage = false;
    bool prefer_compute = false;
    bool prefer_host_scratch = false;
    uint32_t custom_tris = 0;
    uint32_t custom_insts = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--stage1") == 0) { run_s1 = true; explicit_stage = true; }
        else if (strcmp(argv[i], "--stage2") == 0) { run_s2 = true; explicit_stage = true; }
        else if (strcmp(argv[i], "--stage3") == 0) { run_s3 = true; explicit_stage = true; }
        else if (strcmp(argv[i], "--dump-bvh") == 0) { dump_bvh = true; explicit_stage = true; }
        else if (strcmp(argv[i], "--compute") == 0) { prefer_compute = true; }
        else if (strcmp(argv[i], "--host-scratch") == 0) { prefer_host_scratch = true; }
        else if (strcmp(argv[i], "--tris") == 0 && i + 1 < argc) { custom_tris = (uint32_t)strtoul(argv[++i], NULL, 10); explicit_stage = true; }
        else if (strcmp(argv[i], "--instances") == 0 && i + 1 < argc) { custom_insts = (uint32_t)strtoul(argv[++i], NULL, 10); }
    }
    if (!explicit_stage) {
        run_s1 = run_s2 = run_s3 = true;
    }

    int64_t rec0 = -1;
    if (!read_recovery_count_sum(&rec0)) {
        fprintf(stderr, "FAIL: unable to read initial IOAccelerator recoveryCount\n");
        return 1;
    }
    printf("=== AccelVK Gate 5G: Pure User-Mode Ray Tracing Smoke & Ladder ===\n");
    printf("Initial IOAccelerator recoveryCount sum = %" PRId64 "\n", rec0);

    struct vk_ctx c;
    memset(&c, 0, sizeof(c));
    c.prefer_compute_queue = prefer_compute;
    c.prefer_host_scratch = prefer_host_scratch;

    VkApplicationInfo ai = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "accelvk_gate5g_rt_smoke",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &ai,
    };
    CHECK_VK(vkCreateInstance(&ici, NULL, &c.inst));

    uint32_t pd_cnt = 0;
    CHECK_VK(vkEnumeratePhysicalDevices(c.inst, &pd_cnt, NULL));
    if (pd_cnt == 0) {
        fprintf(stderr, "FAIL: no Vulkan physical devices\n");
        return 1;
    }
    VkPhysicalDevice *pds = calloc(pd_cnt, sizeof(*pds));
    CHECK_VK(vkEnumeratePhysicalDevices(c.inst, &pd_cnt, pds));
    c.pdev = pds[0];
    free(pds);

    vkGetPhysicalDeviceProperties(c.pdev, &c.props);
    vkGetPhysicalDeviceMemoryProperties(c.pdev, &c.mem_props);
    printf("Device: %s (vendor=0x%04x device=0x%04x api=%u.%u.%u)\n",
           c.props.deviceName, c.props.vendorID, c.props.deviceID,
           VK_API_VERSION_MAJOR(c.props.apiVersion),
           VK_API_VERSION_MINOR(c.props.apiVersion),
           VK_API_VERSION_PATCH(c.props.apiVersion));
    for (uint32_t i = 0; i < c.mem_props.memoryHeapCount; i++) {
        printf("  Heap[%u]: %.1f MiB flags=0x%x\n",
               i, (double)c.mem_props.memoryHeaps[i].size / (1024.0 * 1024.0),
               c.mem_props.memoryHeaps[i].flags);
    }

    uint32_t ext_cnt = 0;
    CHECK_VK(vkEnumerateDeviceExtensionProperties(c.pdev, NULL, &ext_cnt, NULL));
    VkExtensionProperties *exts = calloc(ext_cnt, sizeof(*exts));
    CHECK_VK(vkEnumerateDeviceExtensionProperties(c.pdev, NULL, &ext_cnt, exts));
    c.has_accel_struct = has_ext(exts, ext_cnt, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                         has_ext(exts, ext_cnt, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    c.has_ray_query = c.has_accel_struct && has_ext(exts, ext_cnt, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    c.has_rt_pipeline = c.has_accel_struct && has_ext(exts, ext_cnt, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
    free(exts);

    printf("Extensions: acceleration_structure=%d ray_query=%d ray_tracing_pipeline=%d\n",
           c.has_accel_struct, c.has_ray_query, c.has_rt_pipeline);
    if (!c.has_accel_struct) {
        fprintf(stderr, "INFO: VK_KHR_acceleration_structure not exposed (gated/disabled); exiting cleanly.\n");
        vkDestroyInstance(c.inst, NULL);
        return 0;
    }

    c.as_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
    c.rt_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
    c.as_props.pNext = c.has_rt_pipeline ? &c.rt_props : NULL;
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &c.as_props,
    };
    vkGetPhysicalDeviceProperties2(c.pdev, &p2);
    printf("AS props: minScratchAlign=%u maxGeoms=%" PRIu64 " maxPrims=%" PRIu64 " maxInsts=%" PRIu64 "\n",
           c.as_props.minAccelerationStructureScratchOffsetAlignment,
           c.as_props.maxGeometryCount, c.as_props.maxPrimitiveCount, c.as_props.maxInstanceCount);
    if (c.has_rt_pipeline) {
        printf("RT props: handleSize=%u baseAlign=%u handleAlign=%u maxRecursion=%u\n",
               c.rt_props.shaderGroupHandleSize, c.rt_props.shaderGroupBaseAlignment,
               c.rt_props.shaderGroupHandleAlignment, c.rt_props.maxRayRecursionDepth);
    }

    uint32_t qf_cnt = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.pdev, &qf_cnt, NULL);
    VkQueueFamilyProperties *qfs = calloc(qf_cnt, sizeof(*qfs));
    vkGetPhysicalDeviceQueueFamilyProperties(c.pdev, &qf_cnt, qfs);
    c.gfx_qf = UINT32_MAX;
    c.compute_qf = UINT32_MAX;
    for (uint32_t i = 0; i < qf_cnt; i++) {
        if (c.gfx_qf == UINT32_MAX && (qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            c.gfx_qf = i;
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            c.compute_qf = i;
    }
    free(qfs);
    if (c.gfx_qf == UINT32_MAX) {
        fprintf(stderr, "FAIL: no graphics+compute queue family\n");
        return 1;
    }
    c.active_qf = (prefer_compute && c.compute_qf != UINT32_MAX) ? c.compute_qf : c.gfx_qf;
    printf("Active queue family: %u (%s)\n", c.active_qf,
           (c.active_qf == c.compute_qf) ? "ASYNC_COMPUTE" : "GFX+COMPUTE");

    const char *dev_exts[8];
    uint32_t dev_ext_cnt = 0;
    dev_exts[dev_ext_cnt++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
    dev_exts[dev_ext_cnt++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
    if (c.has_ray_query)
        dev_exts[dev_ext_cnt++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
    if (c.has_rt_pipeline)
        dev_exts[dev_ext_cnt++] = VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME;

    VkPhysicalDeviceRayTracingPipelineFeaturesKHR f_rtp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR,
        .rayTracingPipeline = c.has_rt_pipeline ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR f_rq = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
        .pNext = c.has_rt_pipeline ? &f_rtp : NULL,
        .rayQuery = c.has_ray_query ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR f_as = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .pNext = &f_rq,
        .accelerationStructure = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features f_12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f_as,
        .bufferDeviceAddress = VK_TRUE,
    };
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = c.active_qf,
        .queueCount = 1,
        .pQueuePriorities = &qprio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f_12,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = dev_ext_cnt,
        .ppEnabledExtensionNames = dev_exts,
    };
    CHECK_VK(vkCreateDevice(c.pdev, &dci, NULL, &c.dev));
    vkGetDeviceQueue(c.dev, c.active_qf, 0, &c.queue);

    c.pfn_get_bda = (PFN_vkGetBufferDeviceAddressKHR)vkGetDeviceProcAddr(c.dev, "vkGetBufferDeviceAddress");
    c.pfn_get_as_build_sizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)vkGetDeviceProcAddr(c.dev, "vkGetAccelerationStructureBuildSizesKHR");
    c.pfn_create_as = (PFN_vkCreateAccelerationStructureKHR)vkGetDeviceProcAddr(c.dev, "vkCreateAccelerationStructureKHR");
    c.pfn_destroy_as = (PFN_vkDestroyAccelerationStructureKHR)vkGetDeviceProcAddr(c.dev, "vkDestroyAccelerationStructureKHR");
    c.pfn_get_as_bda = (PFN_vkGetAccelerationStructureDeviceAddressKHR)vkGetDeviceProcAddr(c.dev, "vkGetAccelerationStructureDeviceAddressKHR");
    c.pfn_cmd_build_as = (PFN_vkCmdBuildAccelerationStructuresKHR)vkGetDeviceProcAddr(c.dev, "vkCmdBuildAccelerationStructuresKHR");
    c.pfn_create_rt_pipelines = (PFN_vkCreateRayTracingPipelinesKHR)vkGetDeviceProcAddr(c.dev, "vkCreateRayTracingPipelinesKHR");
    c.pfn_get_rt_group_handles = (PFN_vkGetRayTracingShaderGroupHandlesKHR)vkGetDeviceProcAddr(c.dev, "vkGetRayTracingShaderGroupHandlesKHR");
    c.pfn_cmd_trace_rays = (PFN_vkCmdTraceRaysKHR)vkGetDeviceProcAddr(c.dev, "vkCmdTraceRaysKHR");

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = c.active_qf,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    };
    CHECK_VK(vkCreateCommandPool(c.dev, &cpci, NULL, &c.pool));

    int overall_rc = 0;
    int64_t rec_cur = rec0;

    if (dump_bvh) {
        printf("\n--- Dump BVH (1 tri BLAS + 1 inst TLAS, NO ray dispatch) ---\n");
        struct bvh_bundle bvh = {0};
        if (build_bvh_scene(&c, 1, 1, &bvh) != 0) {
            overall_rc = 1;
        } else {
            printf("  BLAS build=%.2f ms, TLAS build=%.2f ms\n", bvh.blas_build_ms, bvh.tlas_build_ms);
            dump_as_buffer(&c, "BLAS", &bvh.blas_buf, bvh.blas_bda);
            dump_as_buffer(&c, "TLAS", &bvh.tlas_buf, bvh.tlas_bda);
            int strike = check_single_strike("Dump BVH", rec_cur, &rec_cur);
            if (strike != 0) overall_rc = strike;
        }
        destroy_bvh_bundle(&c, &bvh);
        goto finish;
    }

    if (run_s1 && c.has_ray_query) {
        printf("\n--- Stage 1: Minimal BVH (1 tri BLAS + 1 inst TLAS) + VK_KHR_ray_query ---\n");
        fflush(stdout);
        struct bvh_bundle bvh = {0};
        if (build_bvh_scene(&c, 1, 1, &bvh) != 0) {
            overall_rc = 1;
        } else {
            printf("  [Stage 1] BLAS build=%.2f ms, TLAS build=%.2f ms\n", bvh.blas_build_ms, bvh.tlas_build_ms);
            int strike = check_single_strike("Stage 1 BVH build", rec_cur, &rec_cur);
            if (strike != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike; goto finish; }

            double rq_ms = 0.0;
            if (run_ray_query_verify(&c, bvh.tlas, &rq_ms) != 0) {
                overall_rc = 1;
            } else {
                printf("  [Stage 1] PASS: ray_query dispatch=%.2f ms, recoveryCount=%" PRId64 "\n", rq_ms, rec_cur);
            }
            int strike2 = check_single_strike("Stage 1 ray_query", rec_cur, &rec_cur);
            if (strike2 != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike2; goto finish; }
        }
        destroy_bvh_bundle(&c, &bvh);
        if (overall_rc != 0) goto finish;
    }

    if (run_s2) {
        if (!c.has_rt_pipeline) {
            printf("\n--- Stage 2: SKIP (VK_KHR_ray_tracing_pipeline not exposed) ---\n");
        } else {
            printf("\n--- Stage 2: Minimal VK_KHR_ray_tracing_pipeline (raygen+miss+rchit SBT) ---\n");
            fflush(stdout);
            struct bvh_bundle bvh = {0};
            if (build_bvh_scene(&c, 1, 1, &bvh) != 0) {
                overall_rc = 1;
            } else {
                int strike = check_single_strike("Stage 2 BVH build", rec_cur, &rec_cur);
                if (strike != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike; goto finish; }

                double rt_ms = 0.0;
                if (run_rt_pipeline_verify(&c, bvh.tlas, &rt_ms) != 0) {
                    overall_rc = 1;
                } else {
                    printf("  [Stage 2] PASS: traceRays 16x16=%.2f ms, recoveryCount=%" PRId64 "\n", rt_ms, rec_cur);
                }
                int strike2 = check_single_strike("Stage 2 traceRays", rec_cur, &rec_cur);
                if (strike2 != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike2; goto finish; }
            }
            destroy_bvh_bundle(&c, &bvh);
            if (overall_rc != 0) goto finish;
        }
    }

    if (run_s3) {
        const uint32_t tiers[] = { 1000u, 10000u, 50000u };
        printf("\n--- Stage 3: Medium-Scale BVH Ladder (1k -> 10k -> 50k tris) ---\n");
        for (size_t t = 0; t < sizeof(tiers) / sizeof(tiers[0]); t++) {
            uint32_t n = tiers[t];
            printf("  [Tier %u tris]\n", n);
            fflush(stdout);
            struct bvh_bundle bvh = {0};
            if (build_bvh_scene(&c, n, 1, &bvh) != 0) {
                overall_rc = 1;
                destroy_bvh_bundle(&c, &bvh);
                goto finish;
            }
            printf("    BLAS=%.2f ms (as=%.2f MiB scratch=%.2f MiB) | TLAS=%.2f ms\n",
                   bvh.blas_build_ms,
                   (double)bvh.blas_as_size / (1024.0 * 1024.0),
                   (double)bvh.blas_scratch_size / (1024.0 * 1024.0),
                   bvh.tlas_build_ms);
            int strike = check_single_strike("Stage 3 BVH build", rec_cur, &rec_cur);
            if (strike != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike; goto finish; }

            if (c.has_ray_query) {
                double rq_ms = 0.0;
                if (run_ray_query_verify(&c, bvh.tlas, &rq_ms) != 0) {
                    overall_rc = 1;
                    destroy_bvh_bundle(&c, &bvh);
                    goto finish;
                }
                printf("    PASS (%u tris): ray_query=%.2f ms, recoveryCount=%" PRId64 "\n", n, rq_ms, rec_cur);
                int strike2 = check_single_strike("Stage 3 ray_query", rec_cur, &rec_cur);
                if (strike2 != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike2; goto finish; }
            }
            destroy_bvh_bundle(&c, &bvh);
        }
    }

    if (custom_tris > 0) {
        printf("\n--- Custom BVH Stress: tris=%u instances=%u ---\n", custom_tris, custom_insts);
        fflush(stdout);
        struct bvh_bundle bvh = {0};
        if (build_bvh_scene(&c, custom_tris, custom_insts, &bvh) != 0) {
            overall_rc = 1;
        } else {
            printf("    BLAS=%.2f ms (as=%.2f MiB scratch=%.2f MiB) | TLAS=%.2f ms (as=%.2f MiB scratch=%.2f MiB)\n",
                   bvh.blas_build_ms,
                   (double)bvh.blas_as_size / (1024.0 * 1024.0),
                   (double)bvh.blas_scratch_size / (1024.0 * 1024.0),
                   bvh.tlas_build_ms,
                   (double)bvh.tlas_as_size / (1024.0 * 1024.0),
                   (double)bvh.tlas_scratch_size / (1024.0 * 1024.0));
            int strike = check_single_strike("Custom BVH build", rec_cur, &rec_cur);
            if (strike != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike; goto finish; }
            if (c.has_ray_query) {
                double rq_ms = 0.0;
                if (run_ray_query_verify(&c, bvh.tlas, &rq_ms) != 0)
                    overall_rc = 1;
                else
                    printf("    PASS (custom): ray_query=%.2f ms, recoveryCount=%" PRId64 "\n", rq_ms, rec_cur);
                int strike2 = check_single_strike("Custom ray_query", rec_cur, &rec_cur);
                if (strike2 != 0) { destroy_bvh_bundle(&c, &bvh); overall_rc = strike2; goto finish; }
            }
        }
        destroy_bvh_bundle(&c, &bvh);
    }

finish:
    vkDeviceWaitIdle(c.dev);
    vkDestroyCommandPool(c.dev, c.pool, NULL);
    vkDestroyDevice(c.dev, NULL);
    vkDestroyInstance(c.inst, NULL);

    int64_t rec_final = -1;
    read_recovery_count_sum(&rec_final);
    printf("\n=== Gate 5G Summary: rc=%d | recoveryCount %" PRId64 " -> %" PRId64 " ===\n",
           overall_rc, rec0, rec_final);
    return (overall_rc == 0 && rec_final == rec0) ? 0 : 1;
}

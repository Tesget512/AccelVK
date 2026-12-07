/*
 * AccelVK Gate 4A — Native Headless 3D Graphics Pipeline Smoke Test on macOS RX 6750 GRE
 *
 * Directly dlopen()s Mesa RADV + ACO (libvulkan_radeon.dylib) via vk_icdGetInstanceProcAddr.
 * ZERO Metal.framework dependency, ZERO MoltenVK.
 *
 * Exercises GFX queue (qf[0], IOAccel channel_idx=1):
 *   - 256x256 VK_FORMAT_R8G8B8A8_UNORM color target (OPTIMAL tiling, DEVICE_LOCAL VRAM)
 *   - 256x256 VK_FORMAT_D32_SFLOAT depth target (OPTIMAL tiling, DEVICE_LOCAL VRAM, depth test)
 *   - Clear color (0x10, 0x20, 0x40, 0xFF), draw RGB-interpolated 3D triangle (VS + FS SPIR-V)
 *   - vkCmdCopyImageToBuffer -> CPU readback -> pixel assertions + build/gate4a_triangle.ppm
 *   - Single-Strike recoveryCount guard (0 -> 0)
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

#include "shaders/gate4a_tri_vert_spv.h"
#include "shaders/gate4a_tri_frag_spv.h"

#define IMG_W 256u
#define IMG_H 256u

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

static void write_ppm(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "WARN: cannot open %s for writing\n", path);
        return;
    }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t i = 0; i < w * h; i++) {
        uint8_t rgb[3] = { rgba[i * 4 + 0], rgba[i * 4 + 1], rgba[i * 4 + 2] };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char **argv) {
    const char *icd_path = "build/mesa/src/amd/vulkan/libvulkan_radeon.dylib";
    const char *ppm_path = "build/gate4a_triangle.ppm";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd_path = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) ppm_path = argv[++i];
    }

    int64_t rec_before = -1, rec_after = -1;
    read_recovery_count(&rec_before);
    printf("=== [Gate 4A Offscreen 3D Triangle] START (recoveryCount_before=%" PRId64 ") ===\n", rec_before);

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
    }

    PFN_vk_icdGetInstanceProcAddr get_inst_proc =
        (PFN_vk_icdGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!get_inst_proc) {
        fprintf(stderr, "FAIL: dlsym(vk_icdGetInstanceProcAddr) failed\n");
        return 1;
    }

    PFN_vkCreateInstance p_vkCreateInstance = (PFN_vkCreateInstance)get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "AccelVK-Gate4A",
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
    LOAD_INST(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(vkGetPhysicalDeviceMemoryProperties);
    LOAD_INST(vkCreateDevice);
    LOAD_INST(vkDestroyDevice);
    LOAD_INST(vkGetDeviceProcAddr);

    uint32_t pd_count = 0;
    CHECK_VK(p_vkEnumeratePhysicalDevices(instance, &pd_count, NULL));
    if (pd_count == 0) {
        fprintf(stderr, "FAIL: 0 physical devices\n");
        return 1;
    }
    VkPhysicalDevice pdevs[8];
    if (pd_count > 8) pd_count = 8;
    CHECK_VK(p_vkEnumeratePhysicalDevices(instance, &pd_count, pdevs));
    VkPhysicalDevice pd = pdevs[0];

    VkPhysicalDeviceProperties props;
    p_vkGetPhysicalDeviceProperties(pd, &props);
    printf("PhysicalDevice: %s (vendor=0x%04x device=0x%04x)\n",
           props.deviceName, props.vendorID, props.deviceID);

    uint32_t qf_count = 0;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, NULL);
    VkQueueFamilyProperties qfs[8];
    if (qf_count > 8) qf_count = 8;
    p_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs);

    uint32_t gfx_qf = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            gfx_qf = i;
            break;
        }
    }
    if (gfx_qf == UINT32_MAX) {
        fprintf(stderr, "FAIL: no graphics queue family\n");
        return 1;
    }

    VkPhysicalDeviceMemoryProperties mem_props;
    p_vkGetPhysicalDeviceMemoryProperties(pd, &mem_props);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = gfx_qf,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &dqci,
    };
    VkDevice device = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateDevice(pd, &dci, NULL, &device));
    printf("Created VkDevice on queueFamily=%u (GFX channel_idx=1)\n", gfx_qf);

    LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCreateImage);
    LOAD_DEV(vkDestroyImage);
    LOAD_DEV(vkGetImageMemoryRequirements);
    LOAD_DEV(vkBindImageMemory);
    LOAD_DEV(vkCreateImageView);
    LOAD_DEV(vkDestroyImageView);
    LOAD_DEV(vkCreateBuffer);
    LOAD_DEV(vkDestroyBuffer);
    LOAD_DEV(vkGetBufferMemoryRequirements);
    LOAD_DEV(vkBindBufferMemory);
    LOAD_DEV(vkAllocateMemory);
    LOAD_DEV(vkFreeMemory);
    LOAD_DEV(vkMapMemory);
    LOAD_DEV(vkUnmapMemory);
    LOAD_DEV(vkCreateRenderPass);
    LOAD_DEV(vkDestroyRenderPass);
    LOAD_DEV(vkCreateFramebuffer);
    LOAD_DEV(vkDestroyFramebuffer);
    LOAD_DEV(vkCreateShaderModule);
    LOAD_DEV(vkDestroyShaderModule);
    LOAD_DEV(vkCreatePipelineLayout);
    LOAD_DEV(vkDestroyPipelineLayout);
    LOAD_DEV(vkCreateGraphicsPipelines);
    LOAD_DEV(vkDestroyPipeline);
    LOAD_DEV(vkCreateCommandPool);
    LOAD_DEV(vkDestroyCommandPool);
    LOAD_DEV(vkAllocateCommandBuffers);
    LOAD_DEV(vkBeginCommandBuffer);
    LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkCmdBeginRenderPass);
    LOAD_DEV(vkCmdEndRenderPass);
    LOAD_DEV(vkCmdBindPipeline);
    LOAD_DEV(vkCmdDraw);
    LOAD_DEV(vkCmdCopyImageToBuffer);
    LOAD_DEV(vkCmdPipelineBarrier);
    LOAD_DEV(vkCreateFence);
    LOAD_DEV(vkDestroyFence);
    LOAD_DEV(vkQueueSubmit);
    LOAD_DEV(vkWaitForFences);
    LOAD_DEV(vkQueueWaitIdle);

    VkQueue queue = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(device, gfx_qf, 0, &queue);

    /* 1. Color Image (256x256 RGBA8 OPTIMAL, DEVICE_LOCAL VRAM) */
    VkImageCreateInfo color_ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { IMG_W, IMG_H, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage color_img = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateImage(device, &color_ici, NULL, &color_img));
    VkMemoryRequirements color_req;
    p_vkGetImageMemoryRequirements(device, color_img, &color_req);
    uint32_t vram_idx = find_memory_type(&mem_props, color_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo color_mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = color_req.size,
        .memoryTypeIndex = vram_idx,
    };
    VkDeviceMemory color_mem = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateMemory(device, &color_mai, NULL, &color_mem));
    CHECK_VK(p_vkBindImageMemory(device, color_img, color_mem, 0));

    VkImageViewCreateInfo color_ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = color_img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VkImageView color_view = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateImageView(device, &color_ivci, NULL, &color_view));

    /* 2. Depth Image (256x256 D32_SFLOAT OPTIMAL, DEVICE_LOCAL VRAM) */
    VkImageCreateInfo depth_ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .extent = { IMG_W, IMG_H, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage depth_img = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateImage(device, &depth_ici, NULL, &depth_img));
    VkMemoryRequirements depth_req;
    p_vkGetImageMemoryRequirements(device, depth_img, &depth_req);
    uint32_t depth_vram_idx = find_memory_type(&mem_props, depth_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo depth_mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = depth_req.size,
        .memoryTypeIndex = depth_vram_idx,
    };
    VkDeviceMemory depth_mem = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateMemory(device, &depth_mai, NULL, &depth_mem));
    CHECK_VK(p_vkBindImageMemory(device, depth_img, depth_mem, 0));

    VkImageViewCreateInfo depth_ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = depth_img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_D32_SFLOAT,
        .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 },
    };
    VkImageView depth_view = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateImageView(device, &depth_ivci, NULL, &depth_view));

    /* 3. Staging Readback Buffer (HOST_VISIBLE | HOST_COHERENT) */
    const VkDeviceSize readback_bytes = (VkDeviceSize)IMG_W * IMG_H * 4u;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = readback_bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer stage_buf = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateBuffer(device, &bci, NULL, &stage_buf));
    VkMemoryRequirements buf_req;
    p_vkGetBufferMemoryRequirements(device, stage_buf, &buf_req);
    uint32_t host_idx = find_memory_type(&mem_props, buf_req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo buf_mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = buf_req.size,
        .memoryTypeIndex = host_idx,
    };
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateMemory(device, &buf_mai, NULL, &stage_mem));
    CHECK_VK(p_vkBindBufferMemory(device, stage_buf, stage_mem, 0));
    void *mapped = NULL;
    CHECK_VK(p_vkMapMemory(device, stage_mem, 0, readback_bytes, 0, &mapped));
    memset(mapped, 0xCC, readback_bytes);

    /* 4. RenderPass + Framebuffer */
    VkAttachmentDescription atts[2] = {
        {
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        },
        {
            .format = VK_FORMAT_D32_SFLOAT,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        },
    };
    VkAttachmentReference color_ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference depth_ref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_ref,
        .pDepthStencilAttachment = &depth_ref,
    };
    VkSubpassDependency dep = {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 2,
        .pAttachments = atts,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dep,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateRenderPass(device, &rpci, NULL, &rp));

    VkImageView fb_views[2] = { color_view, depth_view };
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp,
        .attachmentCount = 2,
        .pAttachments = fb_views,
        .width = IMG_W,
        .height = IMG_H,
        .layers = 1,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateFramebuffer(device, &fbci, NULL, &fb));

    /* 5. VS + FS Shader Modules & Graphics Pipeline (live RADV + ACO) */
    uint64_t t_pipe0 = now_us();
    VkShaderModuleCreateInfo vs_ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(gate4a_tri_vert_spv),
        .pCode = gate4a_tri_vert_spv,
    };
    VkShaderModuleCreateInfo fs_ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(gate4a_tri_frag_spv),
        .pCode = gate4a_tri_frag_spv,
    };
    VkShaderModule vs_mod = VK_NULL_HANDLE, fs_mod = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateShaderModule(device, &vs_ci, NULL, &vs_mod));
    CHECK_VK(p_vkCreateShaderModule(device, &fs_ci, NULL, &fs_mod));

    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreatePipelineLayout(device, &plci, NULL, &pl));

    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vs_mod,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fs_mod,
            .pName = "main",
        },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkViewport vp = { 0.0f, 0.0f, (float)IMG_W, (float)IMG_H, 0.0f, 1.0f };
    VkRect2D sc = { {0, 0}, {IMG_W, IMG_H} };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp,
        .scissorCount = 1, .pScissors = &sc,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &cba,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vps,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb_state,
        .layout = pl,
        .renderPass = rp,
        .subpass = 0,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));
    printf("Live RADV+ACO Graphics Pipeline (VS+FS) compiled in %" PRIu64 " us\n", now_us() - t_pipe0);

    /* 6. Record Command Buffer */
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = gfx_qf,
    };
    VkCommandPool cmdp = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateCommandPool(device, &cpci, NULL, &cmdp));

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cmdp,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK_VK(p_vkAllocateCommandBuffers(device, &cbai, &cmd));

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK_VK(p_vkBeginCommandBuffer(cmd, &cbbi));

    VkClearValue clears[2];
    clears[0].color.float32[0] = 16.0f / 255.0f; /* 0x10 */
    clears[0].color.float32[1] = 32.0f / 255.0f; /* 0x20 */
    clears[0].color.float32[2] = 64.0f / 255.0f; /* 0x40 */
    clears[0].color.float32[3] = 1.0f;           /* 0xFF */
    clears[1].depthStencil.depth = 1.0f;
    clears[1].depthStencil.stencil = 0;

    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp,
        .framebuffer = fb,
        .renderArea = { {0, 0}, {IMG_W, IMG_H} },
        .clearValueCount = 2,
        .pClearValues = clears,
    };
    p_vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    p_vkCmdDraw(cmd, 3, 1, 0, 0);
    p_vkCmdEndRenderPass(cmd);

    VkBufferImageCopy region = {
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { IMG_W, IMG_H, 1 },
    };
    p_vkCmdCopyImageToBuffer(cmd, color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage_buf, 1, &region);

    VkMemoryBarrier host_bar = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    p_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &host_bar, 0, NULL, 0, NULL);
    CHECK_VK(p_vkEndCommandBuffer(cmd));

    /* 7. Submit & Wait (2s watchdog) */
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    CHECK_VK(p_vkCreateFence(device, &fci, NULL, &fence));

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    uint64_t t_sub0 = now_us();
    CHECK_VK(p_vkQueueSubmit(queue, 1, &si, fence));
    VkResult wres = p_vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000ULL);
    uint64_t gpu_us = now_us() - t_sub0;
    if (wres == VK_SUCCESS)
        p_vkQueueWaitIdle(queue);

    read_recovery_count(&rec_after);
    printf("Submit+Wait: VkResult=%d elapsed=%" PRIu64 " us recoveryCount: %" PRId64 " -> %" PRId64 "\n",
           (int)wres, gpu_us, rec_before, rec_after);

    int rc = 0;
    if (rec_before >= 0 && rec_after != rec_before) {
        fprintf(stderr, "CIRCUIT BREAKER TRIPPED: recoveryCount incremented %" PRId64 " -> %" PRId64 "!\n",
                rec_before, rec_after);
        rc = 2;
    } else if (wres != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkWaitForFences returned %d\n", (int)wres);
        rc = 1;
    } else {
        const uint8_t *px = (const uint8_t *)mapped;
        write_ppm(ppm_path, px, IMG_W, IMG_H);
        printf("Exported rendered image to %s\n", ppm_path);

        const uint32_t corners[4][2] = { {0, 0}, {IMG_W - 1, 0}, {0, IMG_H - 1}, {IMG_W - 1, IMG_H - 1} };
        bool corners_ok = true;
        for (int c = 0; c < 4; c++) {
            uint32_t x = corners[c][0], y = corners[c][1];
            const uint8_t *p = px + (y * IMG_W + x) * 4u;
            printf("  Corner(%3u,%3u): RGBA=(0x%02x, 0x%02x, 0x%02x, 0x%02x)\n", x, y, p[0], p[1], p[2], p[3]);
            if (p[0] != 0x10 || p[1] != 0x20 || p[2] != 0x40 || p[3] != 0xFF)
                corners_ok = false;
        }

        const uint8_t *center = px + (128u * IMG_W + 128u) * 4u;
        const uint8_t *top    = px + (48u  * IMG_W + 128u) * 4u;
        const uint8_t *bright = px + (200u * IMG_W + 200u) * 4u;
        const uint8_t *bleft  = px + (200u * IMG_W + 56u)  * 4u;
        printf("  Center(128,128): RGBA=(0x%02x, 0x%02x, 0x%02x, 0x%02x) = (%u, %u, %u, %u)\n",
               center[0], center[1], center[2], center[3], center[0], center[1], center[2], center[3]);
        printf("  NearTop(128,48): RGBA=(%u, %u, %u, %u) [expect Red-dominant]\n",
               top[0], top[1], top[2], top[3]);
        printf("  NearBR(200,200): RGBA=(%u, %u, %u, %u) [expect Green-dominant]\n",
               bright[0], bright[1], bright[2], bright[3]);
        printf("  NearBL( 56,200): RGBA=(%u, %u, %u, %u) [expect Blue-dominant]\n",
               bleft[0], bleft[1], bleft[2], bleft[3]);

        bool center_ok = (center[3] == 0xFF) && (center[0] > 90 && center[0] < 145) &&
                         (center[1] > 45 && center[1] < 95) && (center[2] > 45 && center[2] < 95);
        bool verts_ok = (top[0] > 180 && top[1] < 50 && top[2] < 50) &&
                        (bright[1] > 180 && bright[0] < 50 && bright[2] < 50) &&
                        (bleft[2] > 180 && bleft[0] < 50 && bleft[1] < 50);

        uint32_t non_bg = 0;
        for (uint32_t i = 0; i < IMG_W * IMG_H; i++) {
            const uint8_t *p = px + i * 4u;
            if (p[0] != 0x10 || p[1] != 0x20 || p[2] != 0x40 || p[3] != 0xFF)
                non_bg++;
        }
        printf("  Triangle coverage: %u / %u pixels (%.1f%%)\n",
               non_bg, IMG_W * IMG_H, 100.0 * non_bg / (IMG_W * IMG_H));

        if (!corners_ok || !center_ok || !verts_ok || non_bg < 10000) {
            fprintf(stderr, "FAIL: pixel assertion failed (corners=%d center=%d verts=%d non_bg=%u)\n",
                    corners_ok, center_ok, verts_ok, non_bg);
            rc = 1;
        }
    }

    p_vkUnmapMemory(device, stage_mem);
    p_vkDestroyFence(device, fence, NULL);
    p_vkDestroyCommandPool(device, cmdp, NULL);
    p_vkDestroyPipeline(device, pipe, NULL);
    p_vkDestroyPipelineLayout(device, pl, NULL);
    p_vkDestroyShaderModule(device, fs_mod, NULL);
    p_vkDestroyShaderModule(device, vs_mod, NULL);
    p_vkDestroyFramebuffer(device, fb, NULL);
    p_vkDestroyRenderPass(device, rp, NULL);
    p_vkDestroyBuffer(device, stage_buf, NULL);
    p_vkFreeMemory(device, stage_mem, NULL);
    p_vkDestroyImageView(device, depth_view, NULL);
    p_vkDestroyImage(device, depth_img, NULL);
    p_vkFreeMemory(device, depth_mem, NULL);
    p_vkDestroyImageView(device, color_view, NULL);
    p_vkDestroyImage(device, color_img, NULL);
    p_vkFreeMemory(device, color_mem, NULL);
    p_vkDestroyDevice(device, NULL);
    p_vkDestroyInstance(instance, NULL);
    dlclose(lib);

    printf("=== [Gate 4A Offscreen 3D Triangle] %s ===\n", rc == 0 ? "PASS" : "FAIL");
    return rc;
}

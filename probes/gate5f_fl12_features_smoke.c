/*
 * AccelVK Gate 5F — DX12 FL 12_1 / 12_2 Non-RT Feature Smoke Test on macOS Navi 22
 *
 * Exercises real GPU compilation, submission, and pixel/buffer readback for:
 *   - consrast : VK_EXT_conservative_rasterization (DISABLED vs OVERESTIMATE vs UNDERESTIMATE)
 *   - rov      : VK_EXT_fragment_shader_interlock (8 overlapping ordered non-commutative draws)
 *   - vrs      : VK_KHR_fragment_shading_rate Tier 2 (Pipeline + Primitive + 8x8 Attachment VRS)
 *   - mesh     : VK_EXT_mesh_shader GFX NGG (Direct + Indirect + Zero-Count Indirect + perprimitiveEXT)
 *
 * Guards every test with Single-Strike IOAccelerator recoveryCount verification (0 -> 0).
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

#include <vulkan/vulkan.h>

#include "shaders/gate5f_consrast_vert_spv.h"
#include "shaders/gate5f_solid_frag_spv.h"
#include "shaders/gate5f_fullquad_vert_spv.h"
#include "shaders/gate5f_rov_frag_spv.h"
#include "shaders/gate5f_vrs_vert_spv.h"
#include "shaders/gate5f_vrs_frag_spv.h"
#include "shaders/gate5f_mesh_mesh_spv.h"
#include "shaders/gate5f_mesh_frag_spv.h"

#define FB_W 64u
#define FB_H 64u
#define FB_PIXELS (FB_W * FB_H)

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

struct vk_ctx {
    VkInstance inst;
    VkPhysicalDevice pdev;
    VkPhysicalDeviceMemoryProperties mem_props;
    uint32_t gfx_qf;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;

    bool has_consrast;
    bool has_rov;
    bool has_vrs;
    bool has_mesh;
    bool has_task;

    PFN_vkCmdSetFragmentShadingRateKHR pfn_set_fsr;
    PFN_vkCmdDrawMeshTasksEXT pfn_draw_mesh;
    PFN_vkCmdDrawMeshTasksIndirectEXT pfn_draw_mesh_indirect;
};

static uint32_t find_mem_type(const struct vk_ctx *c, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && ((c->mem_props.memoryTypes[i].propertyFlags & req) == req))
            return i;
    }
    return UINT32_MAX;
}

static bool has_ext(const VkExtensionProperties *exts, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static int create_buffer(const struct vk_ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
                         VkMemoryPropertyFlags mem_flags, VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    CHECK_VK(vkCreateBuffer(c->dev, &bci, NULL, out_buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(c->dev, *out_buf, &mr);
    uint32_t mt = find_mem_type(c, mr.memoryTypeBits, mem_flags);
    if (mt == UINT32_MAX) {
        fprintf(stderr, "FAIL: no matching memory type for buffer\n");
        return 1;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    CHECK_VK(vkAllocateMemory(c->dev, &mai, NULL, out_mem));
    CHECK_VK(vkBindBufferMemory(c->dev, *out_buf, *out_mem, 0));
    return 0;
}

static int create_image_2d(const struct vk_ctx *c, uint32_t w, uint32_t h, VkFormat fmt,
                           VkImageUsageFlags usage, VkImage *out_img, VkDeviceMemory *out_mem,
                           VkImageView *out_view) {
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { w, h, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    CHECK_VK(vkCreateImage(c->dev, &ici, NULL, out_img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(c->dev, *out_img, &mr);
    uint32_t mt = find_mem_type(c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) mt = find_mem_type(c, mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    CHECK_VK(vkAllocateMemory(c->dev, &mai, NULL, out_mem));
    CHECK_VK(vkBindImageMemory(c->dev, *out_img, *out_mem, 0));
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = *out_img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    CHECK_VK(vkCreateImageView(c->dev, &ivci, NULL, out_view));
    return 0;
}

static VkShaderModule create_shader(const struct vk_ctx *c, const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes,
        .pCode = code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->dev, &ci, NULL, &mod) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return mod;
}

static int submit_and_wait(const struct vk_ctx *c, VkCommandBuffer cmd) {
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    CHECK_VK(vkCreateFence(c->dev, &fci, NULL, &fence));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    CHECK_VK(vkQueueSubmit(c->queue, 1, &si, fence));
    VkResult wr = vkWaitForFences(c->dev, 1, &fence, VK_TRUE, 3000000000ULL);
    vkDestroyFence(c->dev, fence, NULL);
    if (wr != VK_SUCCESS) {
        fprintf(stderr, "FAIL: vkWaitForFences timed out or failed (%d)\n", (int)wr);
        return 1;
    }
    return 0;
}

static int create_simple_rp(const struct vk_ctx *c, VkRenderPass *out_rp) {
    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference ref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &sub,
    };
    CHECK_VK(vkCreateRenderPass(c->dev, &rpci, NULL, out_rp));
    return 0;
}

static int run_test_consrast(const struct vk_ctx *c) {
    printf("[TEST 1] VK_EXT_conservative_rasterization (DISABLED / OVERESTIMATE / UNDERESTIMATE)...\n");
    if (!c->has_consrast) {
        fprintf(stderr, "FAIL: VK_EXT_conservative_rasterization not supported\n");
        return 1;
    }
    int64_t rc0 = -1, rc1 = -1;
    read_recovery_count_sum(&rc0);

    VkImage img; VkDeviceMemory img_mem; VkImageView img_view;
    if (create_image_2d(c, FB_W, FB_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        &img, &img_mem, &img_view)) return 1;
    VkBuffer readback; VkDeviceMemory rb_mem;
    if (create_buffer(c, FB_PIXELS * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &readback, &rb_mem)) return 1;

    VkRenderPass rp;
    if (create_simple_rp(c, &rp)) return 1;
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp,
        .attachmentCount = 1,
        .pAttachments = &img_view,
        .width = FB_W, .height = FB_H, .layers = 1,
    };
    VkFramebuffer fb;
    CHECK_VK(vkCreateFramebuffer(c->dev, &fbci, NULL, &fb));

    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = 4 };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout playout;
    CHECK_VK(vkCreatePipelineLayout(c->dev, &plci, NULL, &playout));

    VkShaderModule vs = create_shader(c, gate5f_consrast_vert_spv, sizeof(gate5f_consrast_vert_spv));
    VkShaderModule fs = create_shader(c, gate5f_solid_frag_spv, sizeof(gate5f_solid_frag_spv));

    VkConservativeRasterizationModeEXT modes[3] = {
        VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT,
        VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT,
        VK_CONSERVATIVE_RASTERIZATION_MODE_UNDERESTIMATE_EXT,
    };
    VkPipeline pipes[3];
    for (int m = 0; m < 3; m++) {
        VkPipelineShaderStageCreateInfo stages[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
        };
        VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkViewport vp = { 0, 0, (float)FB_W, (float)FB_H, 0.0f, 1.0f };
        VkRect2D sc = { {0, 0}, {FB_W, FB_H} };
        VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
        VkPipelineRasterizationConservativeStateCreateInfoEXT cr = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT,
            .conservativeRasterizationMode = modes[m],
            .extraPrimitiveOverestimationSize = 0.0f,
        };
        VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .pNext = &cr,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_CLOCKWISE,
            .lineWidth = 1.0f,
        };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
        VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
        VkGraphicsPipelineCreateInfo gpci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = 2, .pStages = stages,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
            .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
            .layout = playout, .renderPass = rp, .subpass = 0,
        };
        CHECK_VK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipes[m]));
    }

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd;
    CHECK_VK(vkAllocateCommandBuffers(c->dev, &cbai, &cmd));
    uint8_t *px = NULL;
    CHECK_VK(vkMapMemory(c->dev, rb_mem, 0, FB_PIXELS * 4u, 0, (void **)&px));

    const uint32_t pc_modes[3] = { 0u, 0u, 1u };
    const uint32_t vtx_cnts[3] = { 3u, 3u, 3u };
    uint32_t green_counts[3] = { 0, 0, 0 };
    bool p32_hit[2] = { false, false };
    bool under_in = false, under_edge = false;

    for (int m = 0; m < 3; m++) {
        CHECK_VK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
        VkClearValue cv = { .color = { .float32 = { 16.0f/255.0f, 32.0f/255.0f, 64.0f/255.0f, 1.0f } } };
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = rp, .framebuffer = fb,
            .renderArea = { {0, 0}, {FB_W, FB_H} },
            .clearValueCount = 1, .pClearValues = &cv,
        };
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[m]);
        vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &pc_modes[m]);
        vkCmdDraw(cmd, vtx_cnts[m], 1, 0, 0);
        vkCmdEndRenderPass(cmd);
        VkBufferImageCopy bic = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { FB_W, FB_H, 1 },
        };
        vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &bic);
        CHECK_VK(vkEndCommandBuffer(cmd));
        if (submit_and_wait(c, cmd)) return 1;

        uint32_t hits = 0;
        for (uint32_t i = 0; i < FB_PIXELS; i++) {
            if (px[i*4 + 0] == 0x00 && px[i*4 + 1] == 0xFF && px[i*4 + 2] == 0x00) hits++;
        }
        green_counts[m] = hits;
        if (m < 2) {
            uint32_t o = (32u * FB_W + 32u) * 4u;
            p32_hit[m] = (px[o + 0] == 0x00 && px[o + 1] == 0xFF && px[o + 2] == 0x00);
        } else {
            uint32_t o_in = (14u * FB_W + 14u) * 4u;
            uint32_t o_edge = (14u * FB_W + 10u) * 4u;
            under_in = (px[o_in + 1] == 0xFF);
            under_edge = (px[o_edge + 1] == 0xFF);
        }
    }

    vkUnmapMemory(c->dev, rb_mem);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cmd);
    for (int m = 0; m < 3; m++) vkDestroyPipeline(c->dev, pipes[m], NULL);
    vkDestroyShaderModule(c->dev, vs, NULL);
    vkDestroyShaderModule(c->dev, fs, NULL);
    vkDestroyPipelineLayout(c->dev, playout, NULL);
    vkDestroyFramebuffer(c->dev, fb, NULL);
    vkDestroyRenderPass(c->dev, rp, NULL);
    vkDestroyBuffer(c->dev, readback, NULL);
    vkFreeMemory(c->dev, rb_mem, NULL);
    vkDestroyImageView(c->dev, img_view, NULL);
    vkDestroyImage(c->dev, img, NULL);
    vkFreeMemory(c->dev, img_mem, NULL);

    read_recovery_count_sum(&rc1);
    printf("  DISABLED hits=%u (px32=%d) | OVERESTIMATE hits=%u (px32=%d) | UNDERESTIMATE hits=%u (interior=%d edge=%d) | recoveryCount=%" PRId64 "->%" PRId64 "\n",
           green_counts[0], p32_hit[0], green_counts[1], p32_hit[1],
           green_counts[2], under_in, under_edge, rc0, rc1);
    if (rc1 != rc0 || green_counts[0] != 0 || !p32_hit[1] || !under_in || under_edge || green_counts[2] < 50u) {
        fprintf(stderr, "FAIL: consrast assertion failed!\n");
        return 1;
    }
    printf("  PASS: VK_EXT_conservative_rasterization\n");
    return 0;
}

static int run_test_rov(const struct vk_ctx *c) {
    printf("[TEST 2] VK_EXT_fragment_shader_interlock (ROVsSupported / POPS ordered 8-pass RMW)...\n");
    if (!c->has_rov) {
        fprintf(stderr, "FAIL: VK_EXT_fragment_shader_interlock not supported\n");
        return 1;
    }
    int64_t rc0 = -1, rc1 = -1;
    read_recovery_count_sum(&rc0);

    VkImage img; VkDeviceMemory img_mem; VkImageView img_view;
    if (create_image_2d(c, FB_W, FB_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        &img, &img_mem, &img_view)) return 1;
    VkBuffer ssbo; VkDeviceMemory ssbo_mem;
    if (create_buffer(c, FB_PIXELS * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &ssbo, &ssbo_mem)) return 1;
    uint32_t *accum = NULL;
    CHECK_VK(vkMapMemory(c->dev, ssbo_mem, 0, FB_PIXELS * sizeof(uint32_t), 0, (void **)&accum));
    memset(accum, 0, FB_PIXELS * sizeof(uint32_t));

    VkRenderPass rp;
    if (create_simple_rp(c, &rp)) return 1;
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &img_view,
        .width = FB_W, .height = FB_H, .layers = 1,
    };
    VkFramebuffer fb;
    CHECK_VK(vkCreateFramebuffer(c->dev, &fbci, NULL, &fb));

    VkDescriptorSetLayoutBinding dslb = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &dslb,
    };
    VkDescriptorSetLayout dsl;
    CHECK_VK(vkCreateDescriptorSetLayout(c->dev, &dslci, NULL, &dsl));
    VkDescriptorPoolSize dps = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1 };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps,
    };
    VkDescriptorPool dpool;
    CHECK_VK(vkCreateDescriptorPool(c->dev, &dpci, NULL, &dpool));
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl,
    };
    VkDescriptorSet dset;
    CHECK_VK(vkAllocateDescriptorSets(c->dev, &dsai, &dset));
    VkDescriptorBufferInfo dbi = { .buffer = ssbo, .offset = 0, .range = FB_PIXELS * sizeof(uint32_t) };
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = dset, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi,
    };
    vkUpdateDescriptorSets(c->dev, 1, &wds, 0, NULL);

    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = 4 };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout playout;
    CHECK_VK(vkCreatePipelineLayout(c->dev, &plci, NULL, &playout));

    VkShaderModule vs = create_shader(c, gate5f_fullquad_vert_spv, sizeof(gate5f_fullquad_vert_spv));
    VkShaderModule fs = create_shader(c, gate5f_rov_frag_spv, sizeof(gate5f_rov_frag_spv));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)FB_W, (float)FB_H, 0.0f, 1.0f };
    VkRect2D sc = { {0, 0}, {FB_W, FB_H} };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .layout = playout, .renderPass = rp, .subpass = 0,
    };
    VkPipeline pipe;
    CHECK_VK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    CHECK_VK(vkAllocateCommandBuffers(c->dev, &cbai, &cmd));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
    VkClearValue cv = { .color = { .float32 = { 0, 0, 0, 1 } } };
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb,
        .renderArea = { {0, 0}, {FB_W, FB_H} },
        .clearValueCount = 1, .pClearValues = &cv,
    };
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
    for (uint32_t d = 1; d <= 8; d++) {
        vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &d);
        vkCmdDraw(cmd, 6, 1, 0, 0);
    }
    vkCmdEndRenderPass(cmd);
    CHECK_VK(vkEndCommandBuffer(cmd));
    if (submit_and_wait(c, cmd)) return 1;

    uint32_t expected = 0;
    for (uint32_t d = 1; d <= 8; d++) expected = expected * 3u + d;
    uint32_t mismatches = 0;
    uint32_t first_bad = 0;
    for (uint32_t i = 0; i < FB_PIXELS; i++) {
        if (accum[i] != expected) {
            if (mismatches == 0) first_bad = accum[i];
            mismatches++;
        }
    }

    vkUnmapMemory(c->dev, ssbo_mem);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cmd);
    vkDestroyPipeline(c->dev, pipe, NULL);
    vkDestroyShaderModule(c->dev, vs, NULL);
    vkDestroyShaderModule(c->dev, fs, NULL);
    vkDestroyPipelineLayout(c->dev, playout, NULL);
    vkDestroyDescriptorPool(c->dev, dpool, NULL);
    vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
    vkDestroyFramebuffer(c->dev, fb, NULL);
    vkDestroyRenderPass(c->dev, rp, NULL);
    vkDestroyBuffer(c->dev, ssbo, NULL);
    vkFreeMemory(c->dev, ssbo_mem, NULL);
    vkDestroyImageView(c->dev, img_view, NULL);
    vkDestroyImage(c->dev, img, NULL);
    vkFreeMemory(c->dev, img_mem, NULL);

    read_recovery_count_sum(&rc1);
    printf("  expected=%u mismatches=%u/%u (sample_bad=%u) | recoveryCount=%" PRId64 "->%" PRId64 "\n",
           expected, mismatches, FB_PIXELS, first_bad, rc0, rc1);
    if (rc1 != rc0 || mismatches != 0) {
        fprintf(stderr, "FAIL: rov interlock assertion failed!\n");
        return 1;
    }
    printf("  PASS: VK_EXT_fragment_shader_interlock\n");
    return 0;
}

static int run_test_vrs(const struct vk_ctx *c) {
    printf("[TEST 3] VK_KHR_fragment_shading_rate Tier 2 (Pipeline + Primitive + Attachment VRS)...\n");
    if (!c->has_vrs || !c->pfn_set_fsr) {
        fprintf(stderr, "FAIL: VK_KHR_fragment_shading_rate not supported\n");
        return 1;
    }
    int64_t rc0 = -1, rc1 = -1;
    read_recovery_count_sum(&rc0);

    VkImage img; VkDeviceMemory img_mem; VkImageView img_view;
    if (create_image_2d(c, FB_W, FB_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        &img, &img_mem, &img_view)) return 1;

    /* 8x8 R8_UINT VRS attachment covering 64x64 with 8x8 texel size:
     * left half (x<4) = 0x00 (1x1), right half (x>=4) = 0x05 (2x2).
     */
    const uint32_t vrs_w = FB_W / 8u, vrs_h = FB_H / 8u;
    VkImage vrs_img; VkDeviceMemory vrs_mem; VkImageView vrs_view;
    if (create_image_2d(c, vrs_w, vrs_h, VK_FORMAT_R8_UINT,
                        VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        &vrs_img, &vrs_mem, &vrs_view)) return 1;
    VkBuffer vrs_stage; VkDeviceMemory vrs_stage_mem;
    if (create_buffer(c, vrs_w * vrs_h, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &vrs_stage, &vrs_stage_mem)) return 1;
    uint8_t *vrs_src = NULL;
    CHECK_VK(vkMapMemory(c->dev, vrs_stage_mem, 0, vrs_w * vrs_h, 0, (void **)&vrs_src));
    for (uint32_t y = 0; y < vrs_h; y++) {
        for (uint32_t x = 0; x < vrs_w; x++) {
            vrs_src[y * vrs_w + x] = (x < vrs_w / 2u) ? 0x00u : 0x05u;
        }
    }
    vkUnmapMemory(c->dev, vrs_stage_mem);

    VkBuffer ssbo; VkDeviceMemory ssbo_mem;
    if (create_buffer(c, 8u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &ssbo, &ssbo_mem)) return 1;
    uint32_t *cnt = NULL;
    CHECK_VK(vkMapMemory(c->dev, ssbo_mem, 0, 8u, 0, (void **)&cnt));

    /* RenderPass2 with color + VRS attachment */
    VkAttachmentDescription2 atts[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        },
        {
            .sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
            .format = VK_FORMAT_R8_UINT,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
            .finalLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        },
    };
    VkAttachmentReference2 col_ref = { .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference2 vrs_ref = { .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 1, .layout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR };
    VkFragmentShadingRateAttachmentInfoKHR fsr_att_info = {
        .sType = VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR,
        .pFragmentShadingRateAttachment = &vrs_ref,
        .shadingRateAttachmentTexelSize = { 8u, 8u },
    };
    VkSubpassDescription2 sub = {
        .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2,
        .pNext = &fsr_att_info,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &col_ref,
    };
    VkRenderPassCreateInfo2 rpci2 = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2,
        .attachmentCount = 2, .pAttachments = atts,
        .subpassCount = 1, .pSubpasses = &sub,
    };
    VkRenderPass rp;
    CHECK_VK(vkCreateRenderPass2(c->dev, &rpci2, NULL, &rp));

    VkImageView fb_views[2] = { img_view, vrs_view };
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 2, .pAttachments = fb_views,
        .width = FB_W, .height = FB_H, .layers = 1,
    };
    VkFramebuffer fb;
    CHECK_VK(vkCreateFramebuffer(c->dev, &fbci, NULL, &fb));

    VkDescriptorSetLayoutBinding dslb = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &dslb };
    VkDescriptorSetLayout dsl;
    CHECK_VK(vkCreateDescriptorSetLayout(c->dev, &dslci, NULL, &dsl));
    VkDescriptorPoolSize dps = { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1 };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps };
    VkDescriptorPool dpool;
    CHECK_VK(vkCreateDescriptorPool(c->dev, &dpci, NULL, &dpool));
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VkDescriptorSet dset;
    CHECK_VK(vkAllocateDescriptorSets(c->dev, &dsai, &dset));
    VkDescriptorBufferInfo dbi = { .buffer = ssbo, .offset = 0, .range = 8u };
    VkWriteDescriptorSet wds = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi };
    vkUpdateDescriptorSets(c->dev, 1, &wds, 0, NULL);

    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT, .offset = 0, .size = 4 };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VkPipelineLayout playout;
    CHECK_VK(vkCreatePipelineLayout(c->dev, &plci, NULL, &playout));

    VkShaderModule vs = create_shader(c, gate5f_vrs_vert_spv, sizeof(gate5f_vrs_vert_spv));
    VkShaderModule fs = create_shader(c, gate5f_vrs_frag_spv, sizeof(gate5f_vrs_frag_spv));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)FB_W, (float)FB_H, 0.0f, 1.0f };
    VkRect2D sc = { {0, 0}, {FB_W, FB_H} };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn_states[1] = { VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR };
    VkPipelineDynamicStateCreateInfo dyn = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 1, .pDynamicStates = dyn_states };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = playout, .renderPass = rp, .subpass = 0,
    };
    VkPipeline pipe;
    CHECK_VK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    CHECK_VK(vkAllocateCommandBuffers(c->dev, &cbai, &cmd));

    /* Upload VRS attachment image once */
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
    VkImageMemoryBarrier b_to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .image = vrs_img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b_to_dst);
    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { vrs_w, vrs_h, 1 },
    };
    vkCmdCopyBufferToImage(cmd, vrs_stage, vrs_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier b_to_fsr = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
        .image = vrs_img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, 0, 0, NULL, 0, NULL, 1, &b_to_fsr);
    CHECK_VK(vkEndCommandBuffer(cmd));
    if (submit_and_wait(c, cmd)) return 1;

    struct {
        const char *name;
        VkExtent2D frag_size;
        VkFragmentShadingRateCombinerOpKHR ops[2];
        uint32_t prim_rate;
        uint32_t exp_invoc;
        uint32_t exp_rate_sum;
    } cases[4] = {
        { "Pipeline_1x1",    {1, 1}, {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,    VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR},    0u, 4096u,    0u },
        { "Pipeline_2x2",    {2, 2}, {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,    VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR},    0u, 1024u, 5120u },
        { "Primitive_2x2",   {1, 1}, {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR},    5u, 1024u, 5120u },
        { "Attachment_Half", {1, 1}, {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,    VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR}, 0u, 2560u, 2560u },
    };

    bool all_ok = true;
    for (int i = 0; i < 4; i++) {
        cnt[0] = 0; cnt[1] = 0;
        CHECK_VK(vkResetCommandBuffer(cmd, 0));
        CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
        VkClearValue cvs[2] = { { .color = { .float32 = { 0, 0, 0, 1 } } }, { .color = { .uint32 = { 0, 0, 0, 0 } } } };
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = rp, .framebuffer = fb,
            .renderArea = { {0, 0}, {FB_W, FB_H} },
            .clearValueCount = 2, .pClearValues = cvs,
        };
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
        c->pfn_set_fsr(cmd, &cases[i].frag_size, cases[i].ops);
        vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, &cases[i].prim_rate);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
        CHECK_VK(vkEndCommandBuffer(cmd));
        if (submit_and_wait(c, cmd)) return 1;

        printf("  %-16s: invocations=%u (exp %u) rate_sum=%u (exp %u)\n",
               cases[i].name, cnt[0], cases[i].exp_invoc, cnt[1], cases[i].exp_rate_sum);
        if (cnt[0] != cases[i].exp_invoc || cnt[1] != cases[i].exp_rate_sum)
            all_ok = false;
    }

    vkUnmapMemory(c->dev, ssbo_mem);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cmd);
    vkDestroyPipeline(c->dev, pipe, NULL);
    vkDestroyShaderModule(c->dev, vs, NULL);
    vkDestroyShaderModule(c->dev, fs, NULL);
    vkDestroyPipelineLayout(c->dev, playout, NULL);
    vkDestroyDescriptorPool(c->dev, dpool, NULL);
    vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
    vkDestroyFramebuffer(c->dev, fb, NULL);
    vkDestroyRenderPass(c->dev, rp, NULL);
    vkDestroyBuffer(c->dev, ssbo, NULL);
    vkFreeMemory(c->dev, ssbo_mem, NULL);
    vkDestroyBuffer(c->dev, vrs_stage, NULL);
    vkFreeMemory(c->dev, vrs_stage_mem, NULL);
    vkDestroyImageView(c->dev, vrs_view, NULL);
    vkDestroyImage(c->dev, vrs_img, NULL);
    vkFreeMemory(c->dev, vrs_mem, NULL);
    vkDestroyImageView(c->dev, img_view, NULL);
    vkDestroyImage(c->dev, img, NULL);
    vkFreeMemory(c->dev, img_mem, NULL);

    read_recovery_count_sum(&rc1);
    printf("  recoveryCount=%" PRId64 "->%" PRId64 "\n", rc0, rc1);
    if (rc1 != rc0 || !all_ok) {
        fprintf(stderr, "FAIL: VRS Tier 2 assertion failed!\n");
        return 1;
    }
    printf("  PASS: VK_KHR_fragment_shading_rate (Tier 2)\n");
    return 0;
}

static int run_test_mesh(const struct vk_ctx *c) {
    printf("[TEST 4] VK_EXT_mesh_shader (GFX NGG Direct + Indirect + Zero-Count Indirect + perprimitiveEXT)...\n");
    if (!c->has_mesh || !c->pfn_draw_mesh || !c->pfn_draw_mesh_indirect) {
        fprintf(stderr, "FAIL: VK_EXT_mesh_shader not supported\n");
        return 1;
    }
    int64_t rc0 = -1, rc1 = -1;
    read_recovery_count_sum(&rc0);

    VkImage img; VkDeviceMemory img_mem; VkImageView img_view;
    if (create_image_2d(c, FB_W, FB_H, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        &img, &img_mem, &img_view)) return 1;
    VkBuffer readback; VkDeviceMemory rb_mem;
    if (create_buffer(c, FB_PIXELS * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &readback, &rb_mem)) return 1;
    VkBuffer ind_buf; VkDeviceMemory ind_mem;
    if (create_buffer(c, 2u * sizeof(VkDrawMeshTasksIndirectCommandEXT), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &ind_buf, &ind_mem)) return 1;
    VkDrawMeshTasksIndirectCommandEXT *ind_cmds = NULL;
    CHECK_VK(vkMapMemory(c->dev, ind_mem, 0, 2u * sizeof(*ind_cmds), 0, (void **)&ind_cmds));
    ind_cmds[0] = (VkDrawMeshTasksIndirectCommandEXT){ 1u, 1u, 1u };
    ind_cmds[1] = (VkDrawMeshTasksIndirectCommandEXT){ 0u, 0u, 0u };
    vkUnmapMemory(c->dev, ind_mem);

    VkRenderPass rp;
    if (create_simple_rp(c, &rp)) return 1;
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &img_view,
        .width = FB_W, .height = FB_H, .layers = 1,
    };
    VkFramebuffer fb;
    CHECK_VK(vkCreateFramebuffer(c->dev, &fbci, NULL, &fb));

    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineLayout playout;
    CHECK_VK(vkCreatePipelineLayout(c->dev, &plci, NULL, &playout));

    VkShaderModule ms_mod = create_shader(c, gate5f_mesh_mesh_spv, sizeof(gate5f_mesh_mesh_spv));
    VkShaderModule fs_mod = create_shader(c, gate5f_mesh_frag_spv, sizeof(gate5f_mesh_frag_spv));
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_MESH_BIT_EXT, .module = ms_mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_mod, .pName = "main" },
    };
    VkViewport vp = { 0, 0, (float)FB_W, (float)FB_H, 0.0f, 1.0f };
    VkRect2D sc = { {0, 0}, {FB_W, FB_H} };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .layout = playout, .renderPass = rp, .subpass = 0,
    };
    VkPipeline pipe;
    CHECK_VK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd;
    CHECK_VK(vkAllocateCommandBuffers(c->dev, &cbai, &cmd));
    uint8_t *px = NULL;
    CHECK_VK(vkMapMemory(c->dev, rb_mem, 0, FB_PIXELS * 4u, 0, (void **)&px));

    bool all_ok = true;
    const char *names[4] = { "Direct_1x1x1", "Indirect_1x1x1", "Indirect_DrawCount0", "Indirect_Group0x0x0" };
    for (int mode = 0; mode < 4; mode++) {
        CHECK_VK(vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        CHECK_VK(vkBeginCommandBuffer(cmd, &bi));
        VkClearValue cv = { .color = { .float32 = { 16.0f/255.0f, 32.0f/255.0f, 64.0f/255.0f, 1.0f } } };
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = rp, .framebuffer = fb,
            .renderArea = { {0, 0}, {FB_W, FB_H} },
            .clearValueCount = 1, .pClearValues = &cv,
        };
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (mode == 0) {
            c->pfn_draw_mesh(cmd, 1u, 1u, 1u);
        } else if (mode == 1) {
            c->pfn_draw_mesh_indirect(cmd, ind_buf, 0, 1u, sizeof(VkDrawMeshTasksIndirectCommandEXT));
        } else if (mode == 2) {
            c->pfn_draw_mesh_indirect(cmd, ind_buf, 0, 0u, sizeof(VkDrawMeshTasksIndirectCommandEXT));
        } else {
            c->pfn_draw_mesh_indirect(cmd, ind_buf, sizeof(VkDrawMeshTasksIndirectCommandEXT), 1u, sizeof(VkDrawMeshTasksIndirectCommandEXT));
        }
        vkCmdEndRenderPass(cmd);
        VkBufferImageCopy bic = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { FB_W, FB_H, 1 },
        };
        vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &bic);
        CHECK_VK(vkEndCommandBuffer(cmd));
        if (submit_and_wait(c, cmd)) return 1;

        uint32_t o_mid = (32u * FB_W + 32u) * 4u;
        uint32_t o_bg = 0u;
        printf("  %-20s: mid=(%u,%u,%u,%u) bg=(%u,%u,%u,%u)\n", names[mode],
               px[o_mid+0], px[o_mid+1], px[o_mid+2], px[o_mid+3],
               px[o_bg+0], px[o_bg+1], px[o_bg+2], px[o_bg+3]);
        if (px[o_bg+0] != 16 || px[o_bg+1] != 32 || px[o_bg+2] != 64 || px[o_bg+3] != 255)
            all_ok = false;
        if (mode < 2) {
            /* At (32.5, 32.5) -> NDC (0.0156, 0.0156): v_color~(0.49, 0.26, 0.25), p_tint=(0, 0.5, 0.5)
             * -> out_color~(0.245, 0.38, 0.375) -> ~(62, 97, 96)
             */
            if (abs((int)px[o_mid+0] - 63) > 8 || abs((int)px[o_mid+1] - 96) > 8 || abs((int)px[o_mid+2] - 96) > 8)
                all_ok = false;
        } else {
            if (px[o_mid+0] != 16 || px[o_mid+1] != 32 || px[o_mid+2] != 64)
                all_ok = false;
        }
    }

    vkUnmapMemory(c->dev, rb_mem);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cmd);
    vkDestroyPipeline(c->dev, pipe, NULL);
    vkDestroyShaderModule(c->dev, ms_mod, NULL);
    vkDestroyShaderModule(c->dev, fs_mod, NULL);
    vkDestroyPipelineLayout(c->dev, playout, NULL);
    vkDestroyFramebuffer(c->dev, fb, NULL);
    vkDestroyRenderPass(c->dev, rp, NULL);
    vkDestroyBuffer(c->dev, ind_buf, NULL);
    vkFreeMemory(c->dev, ind_mem, NULL);
    vkDestroyBuffer(c->dev, readback, NULL);
    vkFreeMemory(c->dev, rb_mem, NULL);
    vkDestroyImageView(c->dev, img_view, NULL);
    vkDestroyImage(c->dev, img, NULL);
    vkFreeMemory(c->dev, img_mem, NULL);

    read_recovery_count_sum(&rc1);
    printf("  taskShader=%d | recoveryCount=%" PRId64 "->%" PRId64 "\n", c->has_task ? 1 : 0, rc0, rc1);
    if (rc1 != rc0 || !all_ok) {
        fprintf(stderr, "FAIL: VK_EXT_mesh_shader assertion failed!\n");
        return 1;
    }
    printf("  PASS: VK_EXT_mesh_shader (GFX NGG Mesh-Only)\n");
    return 0;
}

int main(int argc, char **argv) {
    bool do_consrast = false, do_rov = false, do_vrs = false, do_mesh = false;
    if (argc <= 1) {
        do_consrast = do_rov = do_vrs = do_mesh = true;
    } else {
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--test=all") == 0) do_consrast = do_rov = do_vrs = do_mesh = true;
            else if (strcmp(argv[i], "--test=consrast") == 0) do_consrast = true;
            else if (strcmp(argv[i], "--test=rov") == 0) do_rov = true;
            else if (strcmp(argv[i], "--test=vrs") == 0) do_vrs = true;
            else if (strcmp(argv[i], "--test=mesh") == 0) do_mesh = true;
            else {
                fprintf(stderr, "Usage: %s [--test=all|consrast|rov|vrs|mesh]\n", argv[0]);
                return 2;
            }
        }
    }

    struct vk_ctx c;
    memset(&c, 0, sizeof(c));

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "AccelVKGate5F",
        .applicationVersion = 1,
        .pEngineName = "vkd3d",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    CHECK_VK(vkCreateInstance(&ici, NULL, &c.inst));

    uint32_t pd_cnt = 0;
    CHECK_VK(vkEnumeratePhysicalDevices(c.inst, &pd_cnt, NULL));
    if (pd_cnt == 0) { fprintf(stderr, "FAIL: no Vulkan physical device\n"); return 1; }
    VkPhysicalDevice *pds = calloc(pd_cnt, sizeof(*pds));
    CHECK_VK(vkEnumeratePhysicalDevices(c.inst, &pd_cnt, pds));
    c.pdev = pds[0];
    free(pds);

    vkGetPhysicalDeviceMemoryProperties(c.pdev, &c.mem_props);
    uint32_t qf_cnt = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.pdev, &qf_cnt, NULL);
    VkQueueFamilyProperties *qfs = calloc(qf_cnt, sizeof(*qfs));
    vkGetPhysicalDeviceQueueFamilyProperties(c.pdev, &qf_cnt, qfs);
    c.gfx_qf = UINT32_MAX;
    for (uint32_t i = 0; i < qf_cnt; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { c.gfx_qf = i; break; }
    }
    free(qfs);
    if (c.gfx_qf == UINT32_MAX) { fprintf(stderr, "FAIL: no GFX queue family\n"); return 1; }

    uint32_t ext_cnt = 0;
    CHECK_VK(vkEnumerateDeviceExtensionProperties(c.pdev, NULL, &ext_cnt, NULL));
    VkExtensionProperties *exts = calloc(ext_cnt, sizeof(*exts));
    CHECK_VK(vkEnumerateDeviceExtensionProperties(c.pdev, NULL, &ext_cnt, exts));
    c.has_consrast = has_ext(exts, ext_cnt, VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME);
    c.has_rov = has_ext(exts, ext_cnt, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
    c.has_vrs = has_ext(exts, ext_cnt, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
    c.has_mesh = has_ext(exts, ext_cnt, VK_EXT_MESH_SHADER_EXTENSION_NAME);
    free(exts);

    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT f_rov = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT };
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR f_vrs = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
    VkPhysicalDeviceMeshShaderFeaturesEXT f_mesh = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT };
    f2.pNext = &f_rov;
    f_rov.pNext = &f_vrs;
    f_vrs.pNext = &f_mesh;
    vkGetPhysicalDeviceFeatures2(c.pdev, &f2);
    c.has_task = (f_mesh.taskShader == VK_TRUE);

    const char *en_exts[8];
    uint32_t en_ext_cnt = 0;
    if (c.has_consrast) en_exts[en_ext_cnt++] = VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME;
    if (c.has_rov)      en_exts[en_ext_cnt++] = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    if (c.has_vrs)      en_exts[en_ext_cnt++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
    if (c.has_mesh)     en_exts[en_ext_cnt++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;

    VkPhysicalDeviceFeatures en_core = { .fragmentStoresAndAtomics = VK_TRUE };
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT en_rov = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT,
        .fragmentShaderPixelInterlock = f_rov.fragmentShaderPixelInterlock,
    };
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR en_vrs = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
        .pipelineFragmentShadingRate = f_vrs.pipelineFragmentShadingRate,
        .primitiveFragmentShadingRate = f_vrs.primitiveFragmentShadingRate,
        .attachmentFragmentShadingRate = f_vrs.attachmentFragmentShadingRate,
    };
    VkPhysicalDeviceMeshShaderFeaturesEXT en_mesh = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
        .meshShader = f_mesh.meshShader,
        .taskShader = VK_FALSE,
    };
    void *pnext = NULL;
    if (c.has_mesh) { en_mesh.pNext = pnext; pnext = &en_mesh; }
    if (c.has_vrs)  { en_vrs.pNext = pnext;  pnext = &en_vrs; }
    if (c.has_rov)  { en_rov.pNext = pnext;  pnext = &en_rov; }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = c.gfx_qf, .queueCount = 1, .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = pnext,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = en_ext_cnt, .ppEnabledExtensionNames = en_exts,
        .pEnabledFeatures = &en_core,
    };
    CHECK_VK(vkCreateDevice(c.pdev, &dci, NULL, &c.dev));
    vkGetDeviceQueue(c.dev, c.gfx_qf, 0, &c.queue);

    c.pfn_set_fsr = (PFN_vkCmdSetFragmentShadingRateKHR)vkGetDeviceProcAddr(c.dev, "vkCmdSetFragmentShadingRateKHR");
    c.pfn_draw_mesh = (PFN_vkCmdDrawMeshTasksEXT)vkGetDeviceProcAddr(c.dev, "vkCmdDrawMeshTasksEXT");
    c.pfn_draw_mesh_indirect = (PFN_vkCmdDrawMeshTasksIndirectEXT)vkGetDeviceProcAddr(c.dev, "vkCmdDrawMeshTasksIndirectEXT");

    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = c.gfx_qf,
    };
    CHECK_VK(vkCreateCommandPool(c.dev, &cpci, NULL, &c.pool));

    int rc = 0;
    if (rc == 0 && do_consrast) rc = run_test_consrast(&c);
    if (rc == 0 && do_rov)      rc = run_test_rov(&c);
    if (rc == 0 && do_vrs)      rc = run_test_vrs(&c);
    if (rc == 0 && do_mesh)     rc = run_test_mesh(&c);

    vkDestroyCommandPool(c.dev, c.pool, NULL);
    vkDestroyDevice(c.dev, NULL);
    vkDestroyInstance(c.inst, NULL);

    if (rc == 0) printf("GATE5F_FL12_SMOKE=PASS\n");
    return rc;
}

/*
 * AccelVK Gate 4B — Native macOS Window 3D Rotating Triangle (60 Frames)
 *
 * Uses native NSWindow + CAMetalLayer passed into VK_EXT_metal_surface
 * (aligned with Wine winevulkan.dll), backed 100% by Mesa RADV + ACO + IOAccelerator
 * and zero-Metal IOSurface + QuartzCore CALayer presentation.
 *
 * Strict safety guarantees:
 *   - Finite 60-frame run + 10-second hard wall-clock timeout
 *   - 2-second per-frame fence watchdog
 *   - Single-Strike recoveryCount check before and after
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */

#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOKit/IOKitLib.h>

#include <dlfcn.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_METAL_EXT
#include "vulkan/vulkan_core.h"
#include "vulkan/vulkan_metal.h"

#include "shaders/gate4b_rot_tri_vert_spv.h"
#include "shaders/gate4a_tri_frag_spv.h"

#define WIN_W 640u
#define WIN_H 480u
#define TOTAL_FRAMES 60u
#define HARD_TIMEOUT_US (10ULL * 1000000ULL)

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

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *icd_path = "build/mesa/src/amd/vulkan/libvulkan_radeon.dylib";
        uint32_t target_frames = TOTAL_FRAMES;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd_path = argv[++i];
            else if (!strcmp(argv[i], "--frames") && i + 1 < argc) target_frames = (uint32_t)atoi(argv[++i]);
        }

        int64_t rec_before = -1, rec_after = -1;
        read_recovery_count(&rec_before);
        printf("=== [Gate 4B macOS Window 3D Triangle (%u frames)] START (recoveryCount_before=%" PRId64 ") ===\n",
               target_frames, rec_before);

        /* 1. Native NSApplication + NSWindow + CAMetalLayer */
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        NSRect rect = NSMakeRect(200, 200, WIN_W, WIN_H);
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:rect
                      styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable)
                        backing:NSBackingStoreBuffered
                          defer:NO];
        [window setTitle:@"AccelVK Gate 4B — Mesa RADV+ACO (Zero Metal)"];

        NSView *view = [window contentView];
        [view setWantsLayer:YES];
        CAMetalLayer *metalLayer = [CAMetalLayer layer];
        metalLayer.frame = view.bounds;
        metalLayer.contentsScale = window.backingScaleFactor > 0 ? window.backingScaleFactor : 1.0;
        [view setLayer:metalLayer];
        [window makeKeyAndOrderFront:nil];
        [NSApp finishLaunching];

        /* 2. Load Mesa RADV+ACO ICD directly */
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
        PFN_vkCreateInstance p_vkCreateInstance =
            (PFN_vkCreateInstance)get_inst_proc(VK_NULL_HANDLE, "vkCreateInstance");

        const char *inst_exts[] = {
            VK_KHR_SURFACE_EXTENSION_NAME,
            VK_EXT_METAL_SURFACE_EXTENSION_NAME,
        };
        VkApplicationInfo app = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "AccelVK-Gate4B",
            .applicationVersion = 1,
            .pEngineName = "AccelVK",
            .engineVersion = 1,
            .apiVersion = VK_API_VERSION_1_3,
        };
        VkInstanceCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &app,
            .enabledExtensionCount = 2,
            .ppEnabledExtensionNames = inst_exts,
        };
        VkInstance instance = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateInstance(&ici, NULL, &instance));

        LOAD_INST(vkDestroyInstance);
        LOAD_INST(vkEnumeratePhysicalDevices);
        LOAD_INST(vkGetPhysicalDeviceProperties);
        LOAD_INST(vkGetPhysicalDeviceQueueFamilyProperties);
        LOAD_INST(vkCreateMetalSurfaceEXT);
        LOAD_INST(vkDestroySurfaceKHR);
        LOAD_INST(vkGetPhysicalDeviceSurfaceSupportKHR);
        LOAD_INST(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        LOAD_INST(vkGetPhysicalDeviceSurfaceFormatsKHR);
        LOAD_INST(vkGetPhysicalDeviceSurfacePresentModesKHR);
        LOAD_INST(vkCreateDevice);
        LOAD_INST(vkDestroyDevice);
        LOAD_INST(vkGetDeviceProcAddr);

        uint32_t pd_count = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        CHECK_VK(p_vkEnumeratePhysicalDevices(instance, &pd_count, &pd));
        VkPhysicalDeviceProperties props;
        p_vkGetPhysicalDeviceProperties(pd, &props);
        printf("PhysicalDevice: %s (vendor=0x%04x device=0x%04x)\n",
               props.deviceName, props.vendorID, props.deviceID);

        /* 3. Create VK_EXT_metal_surface wrapping CAMetalLayer */
        VkMetalSurfaceCreateInfoEXT surf_ci = {
            .sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT,
            .pLayer = metalLayer,
        };
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateMetalSurfaceEXT(instance, &surf_ci, NULL, &surface));

        VkBool32 supported = VK_FALSE;
        CHECK_VK(p_vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, surface, &supported));
        VkSurfaceCapabilitiesKHR caps;
        CHECK_VK(p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, &caps));

        uint32_t fmt_count = 8;
        VkSurfaceFormatKHR fmts[8];
        CHECK_VK(p_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &fmt_count, fmts));

        uint32_t pm_count = 8;
        VkPresentModeKHR pms[8];
        CHECK_VK(p_vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &pm_count, pms));

        printf("Surface: supported=%u extent=%ux%u formats=%u (pref=%d) presentModes=%u\n",
               supported, caps.currentExtent.width, caps.currentExtent.height,
               fmt_count, (int)fmts[0].format, pm_count);

        /* 4. Create Logical Device with VK_KHR_swapchain */
        float prio = 1.0f;
        VkDeviceQueueCreateInfo dqci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = 0,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
        const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkDeviceCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &dqci,
            .enabledExtensionCount = 1,
            .ppEnabledExtensionNames = dev_exts,
        };
        VkDevice device = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateDevice(pd, &dci, NULL, &device));

        LOAD_DEV(vkGetDeviceQueue);
        LOAD_DEV(vkCreateSwapchainKHR);
        LOAD_DEV(vkDestroySwapchainKHR);
        LOAD_DEV(vkGetSwapchainImagesKHR);
        LOAD_DEV(vkAcquireNextImageKHR);
        LOAD_DEV(vkQueuePresentKHR);
        LOAD_DEV(vkCreateImageView);
        LOAD_DEV(vkDestroyImageView);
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
        LOAD_DEV(vkResetCommandBuffer);
        LOAD_DEV(vkBeginCommandBuffer);
        LOAD_DEV(vkEndCommandBuffer);
        LOAD_DEV(vkCmdBeginRenderPass);
        LOAD_DEV(vkCmdEndRenderPass);
        LOAD_DEV(vkCmdBindPipeline);
        LOAD_DEV(vkCmdPushConstants);
        LOAD_DEV(vkCmdDraw);
        LOAD_DEV(vkCreateSemaphore);
        LOAD_DEV(vkDestroySemaphore);
        LOAD_DEV(vkCreateFence);
        LOAD_DEV(vkDestroyFence);
        LOAD_DEV(vkWaitForFences);
        LOAD_DEV(vkResetFences);
        LOAD_DEV(vkQueueSubmit);
        LOAD_DEV(vkQueueWaitIdle);

        VkQueue queue = VK_NULL_HANDLE;
        p_vkGetDeviceQueue(device, 0, 0, &queue);

        /* 5. Create Swapchain (BGRA8 UNORM, 3 images) */
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX || extent.width == 0) {
            extent.width = WIN_W;
            extent.height = WIN_H;
        }
        VkFormat swap_fmt = fmts[0].format;
        VkSwapchainCreateInfoKHR scci = {
            .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
            .surface = surface,
            .minImageCount = 3,
            .imageFormat = swap_fmt,
            .imageColorSpace = fmts[0].colorSpace,
            .imageExtent = extent,
            .imageArrayLayers = 1,
            .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
            .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
            .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            .presentMode = VK_PRESENT_MODE_FIFO_KHR,
            .clipped = VK_TRUE,
        };
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateSwapchainKHR(device, &scci, NULL, &swapchain));

        uint32_t img_count = 4;
        VkImage sc_imgs[4];
        CHECK_VK(p_vkGetSwapchainImagesKHR(device, swapchain, &img_count, sc_imgs));
        printf("Swapchain created: %ux%u format=%d images=%u\n",
               extent.width, extent.height, (int)swap_fmt, img_count);

        /* 6. RenderPass + Framebuffers + Pipeline */
        VkAttachmentDescription att = {
            .format = swap_fmt,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        };
        VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription subp = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &cref,
        };
        VkRenderPassCreateInfo rpci = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &att,
            .subpassCount = 1,
            .pSubpasses = &subp,
        };
        VkRenderPass rp = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateRenderPass(device, &rpci, NULL, &rp));

        VkImageView sc_views[4] = {0};
        VkFramebuffer fbs[4] = {0};
        for (uint32_t i = 0; i < img_count; i++) {
            VkImageViewCreateInfo ivci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = sc_imgs[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = swap_fmt,
                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            };
            CHECK_VK(p_vkCreateImageView(device, &ivci, NULL, &sc_views[i]));
            VkFramebufferCreateInfo fbci = {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = rp,
                .attachmentCount = 1,
                .pAttachments = &sc_views[i],
                .width = extent.width,
                .height = extent.height,
                .layers = 1,
            };
            CHECK_VK(p_vkCreateFramebuffer(device, &fbci, NULL, &fbs[i]));
        }

        VkShaderModuleCreateInfo vs_ci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(gate4b_rot_tri_vert_spv),
            .pCode = gate4b_rot_tri_vert_spv,
        };
        VkShaderModuleCreateInfo fs_ci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(gate4a_tri_frag_spv),
            .pCode = gate4a_tri_frag_spv,
        };
        VkShaderModule vs_mod = VK_NULL_HANDLE, fs_mod = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateShaderModule(device, &vs_ci, NULL, &vs_mod));
        CHECK_VK(p_vkCreateShaderModule(device, &fs_ci, NULL, &fs_mod));

        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            .offset = 0,
            .size = 2 * sizeof(float),
        };
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pcr,
        };
        VkPipelineLayout pl = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreatePipelineLayout(device, &plci, NULL, &pl));

        VkPipelineShaderStageCreateInfo stages[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs_mod, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_mod, .pName = "main" },
        };
        VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkViewport vp = { 0.0f, 0.0f, (float)extent.width, (float)extent.height, 0.0f, 1.0f };
        VkRect2D sc = { {0, 0}, extent };
        VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
        VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
        VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
        VkGraphicsPipelineCreateInfo gpci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .stageCount = 2, .pStages = stages,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia,
            .pViewportState = &vps, .pRasterizationState = &rs,
            .pMultisampleState = &ms, .pColorBlendState = &cbs,
            .layout = pl, .renderPass = rp, .subpass = 0,
        };
        VkPipeline pipe = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

        VkCommandPoolCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = 0,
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

        VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkSemaphore img_avail = VK_NULL_HANDLE, render_done = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateSemaphore(device, &sci, NULL, &img_avail));
        CHECK_VK(p_vkCreateSemaphore(device, &sci, NULL, &render_done));

        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkFence frame_fence = VK_NULL_HANDLE;
        CHECK_VK(p_vkCreateFence(device, &fci, NULL, &frame_fence));

        /* 7. Render target_frames with 10-second hard wall-clock watchdog */
        uint64_t t_loop0 = now_us();
        uint64_t min_us = UINT64_MAX, max_us = 0, sum_us = 0;
        uint32_t completed = 0;
        int rc = 0;

        for (uint32_t f = 0; f < target_frames; f++) {
            uint64_t tf0 = now_us();
            if (tf0 - t_loop0 > HARD_TIMEOUT_US) {
                fprintf(stderr, "FAIL: hard 10s wall-clock timeout reached at frame %u\n", f);
                rc = 1;
                break;
            }

            /* Pump macOS AppKit events so WindowServer actively composites the window */
            NSEvent *ev;
            while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                            untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode
                                              dequeue:YES]) != nil) {
                [NSApp sendEvent:ev];
            }

            uint32_t img_idx = 0;
            VkResult ar = p_vkAcquireNextImageKHR(device, swapchain, 2000000000ULL, img_avail, VK_NULL_HANDLE, &img_idx);
            if (ar != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkAcquireNextImageKHR frame %u -> %d\n", f, (int)ar);
                rc = 1;
                break;
            }

            CHECK_VK(p_vkResetCommandBuffer(cmd, 0));
            VkCommandBufferBeginInfo cbbi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            CHECK_VK(p_vkBeginCommandBuffer(cmd, &cbbi));

            VkClearValue clr = { .color = { .float32 = { 0.06f, 0.12f, 0.24f, 1.0f } } };
            VkRenderPassBeginInfo rpbi = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                .renderPass = rp,
                .framebuffer = fbs[img_idx],
                .renderArea = { {0, 0}, extent },
                .clearValueCount = 1,
                .pClearValues = &clr,
            };
            p_vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
            p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            float pc_vals[2] = {
                (float)f * (2.0f * (float)M_PI / (float)target_frames),
                (float)extent.width / (float)extent.height,
            };
            p_vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc_vals), pc_vals);
            p_vkCmdDraw(cmd, 3, 1, 0, 0);
            p_vkCmdEndRenderPass(cmd);
            CHECK_VK(p_vkEndCommandBuffer(cmd));

            VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 1,
                .pWaitSemaphores = &img_avail,
                .pWaitDstStageMask = &wait_stage,
                .commandBufferCount = 1,
                .pCommandBuffers = &cmd,
                .signalSemaphoreCount = 1,
                .pSignalSemaphores = &render_done,
            };
            CHECK_VK(p_vkQueueSubmit(queue, 1, &si, frame_fence));

            VkPresentInfoKHR pi = {
                .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                .waitSemaphoreCount = 1,
                .pWaitSemaphores = &render_done,
                .swapchainCount = 1,
                .pSwapchains = &swapchain,
                .pImageIndices = &img_idx,
            };
            VkResult pr = p_vkQueuePresentKHR(queue, &pi);
            if (pr != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkQueuePresentKHR frame %u -> %d\n", f, (int)pr);
                rc = 1;
                break;
            }

            VkResult fr = p_vkWaitForFences(device, 1, &frame_fence, VK_TRUE, 2000000000ULL);
            if (fr != VK_SUCCESS) {
                fprintf(stderr, "FAIL: vkWaitForFences frame %u -> %d\n", f, (int)fr);
                rc = 1;
                break;
            }
            CHECK_VK(p_vkResetFences(device, 1, &frame_fence));

            uint64_t dt_us = now_us() - tf0;
            if (dt_us < min_us) min_us = dt_us;
            if (dt_us > max_us) max_us = dt_us;
            sum_us += dt_us;
            completed++;

            if (f == 0 || f == 29 || f == target_frames - 1) {
                printf("  Frame %2u/%u: img_idx=%u acquire=OK present=OK frame_time=%.2f ms (layer.contents=%s)\n",
                       f + 1, target_frames, img_idx, (double)dt_us / 1000.0,
                       metalLayer.contents ? "IOSurface" : "nil");
            }
        }

        uint64_t total_us = now_us() - t_loop0;
        p_vkQueueWaitIdle(queue);
        read_recovery_count(&rec_after);

        double avg_ms = completed ? ((double)sum_us / completed / 1000.0) : 0.0;
        double fps = total_us ? ((double)completed * 1000000.0 / (double)total_us) : 0.0;
        printf("Summary: %u/%u frames completed in %.2f ms | avg=%.2f ms min=%.2f ms max=%.2f ms | %.1f FPS\n",
               completed, target_frames, (double)total_us / 1000.0,
               avg_ms, (double)min_us / 1000.0, (double)max_us / 1000.0, fps);
        printf("recoveryCount: %" PRId64 " -> %" PRId64 "\n", rec_before, rec_after);

        if (rec_before >= 0 && rec_after != rec_before) {
            fprintf(stderr, "CIRCUIT BREAKER TRIPPED: recoveryCount incremented!\n");
            rc = 2;
        } else if (completed != target_frames || !metalLayer.contents) {
            rc = 1;
        }

        /* Clean teardown */
        p_vkDestroyFence(device, frame_fence, NULL);
        p_vkDestroySemaphore(device, render_done, NULL);
        p_vkDestroySemaphore(device, img_avail, NULL);
        p_vkDestroyCommandPool(device, cmdp, NULL);
        p_vkDestroyPipeline(device, pipe, NULL);
        p_vkDestroyPipelineLayout(device, pl, NULL);
        p_vkDestroyShaderModule(device, fs_mod, NULL);
        p_vkDestroyShaderModule(device, vs_mod, NULL);
        for (uint32_t i = 0; i < img_count; i++) {
            p_vkDestroyFramebuffer(device, fbs[i], NULL);
            p_vkDestroyImageView(device, sc_views[i], NULL);
        }
        p_vkDestroyRenderPass(device, rp, NULL);
        p_vkDestroySwapchainKHR(device, swapchain, NULL);
        p_vkDestroyDevice(device, NULL);
        p_vkDestroySurfaceKHR(instance, surface, NULL);
        p_vkDestroyInstance(instance, NULL);
        [window orderOut:nil];
        [window close];
        dlclose(lib);

        printf("=== [Gate 4B macOS Window 3D Triangle] %s ===\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }
}

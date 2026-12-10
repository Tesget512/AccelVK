# SPDX-License-Identifier: GPL-3.0-only
DEVELOPER_DIR ?= /Library/Developer/CommandLineTools
SDKROOT := $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --show-sdk-path)
CC := $(DEVELOPER_DIR)/usr/bin/clang
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -fblocks -isysroot $(SDKROOT)
LDFLAGS := -isysroot $(SDKROOT) -framework IOKit -framework CoreFoundation

BUILD_DIR := build
GATE1_BIN := $(BUILD_DIR)/gate1_pm4_write_data
GATE2_BIN := $(BUILD_DIR)/gate2_rdna2_compute
GATE3A_BIN := $(BUILD_DIR)/gate3a_winsys_primitives
GATE3B_BIN := $(BUILD_DIR)/gate3b_vk_compute_smoke
GATE4A_BIN := $(BUILD_DIR)/gate4a_vk_triangle_offscreen
GATE4B_BIN := $(BUILD_DIR)/gate4b_vk_window_triangle
GATE5F_BIN := $(BUILD_DIR)/gate5f_fl12_features_smoke
GATE5G_BIN := $(BUILD_DIR)/gate5g_rt_smoke

.PHONY: all radv release clean

all: $(GATE1_BIN) $(GATE2_BIN) $(GATE3A_BIN) $(GATE3B_BIN) $(GATE4A_BIN) $(GATE4B_BIN) $(GATE5F_BIN) $(GATE5G_BIN)

radv:
	./scripts/build_radv_macos.sh

release:
	./scripts/package_release.sh

$(GATE1_BIN): probes/gate1_pm4_write_data.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(GATE2_BIN): probes/gate2_rdna2_compute.c probes/ioaccel_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(GATE3A_BIN): probes/gate3a_winsys_primitives.c probes/ioaccel_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(GATE3B_BIN): probes/gate3b_vk_compute_smoke.c probes/shaders/gate3b_write_u32_spv.h probes/shaders/gate3b_atomic_u64_spv.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Ithird_party/mesa/include $< -o $@ $(LDFLAGS)

$(GATE4A_BIN): probes/gate4a_vk_triangle_offscreen.c probes/shaders/gate4a_tri_vert_spv.h probes/shaders/gate4a_tri_frag_spv.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Ithird_party/mesa/include $< -o $@ $(LDFLAGS)

$(GATE4B_BIN): probes/gate4b_vk_window_triangle.m probes/shaders/gate4b_rot_tri_vert_spv.h probes/shaders/gate4a_tri_frag_spv.h | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Werror -fobjc-arc -isysroot $(SDKROOT) -Ithird_party/mesa/include $< -o $@ $(LDFLAGS) -framework Cocoa -framework QuartzCore

$(GATE5F_BIN): probes/gate5f_fl12_features_smoke.c probes/shaders/gate5f_consrast_vert_spv.h probes/shaders/gate5f_solid_frag_spv.h probes/shaders/gate5f_fullquad_vert_spv.h probes/shaders/gate5f_rov_frag_spv.h probes/shaders/gate5f_vrs_vert_spv.h probes/shaders/gate5f_vrs_frag_spv.h probes/shaders/gate5f_mesh_mesh_spv.h probes/shaders/gate5f_mesh_frag_spv.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Ibuild/vulkan-sdk/include $< -o $@ $(LDFLAGS) -Ldist/AccelVK-macos-x86_64 -Lbuild/vulkan-loader/loader -lvulkan.1

$(GATE5G_BIN): probes/gate5g_rt_smoke.c probes/shaders/gate5g_rayquery_comp_spv.h probes/shaders/gate5g_rt_rgen_spv.h probes/shaders/gate5g_rt_rmiss_spv.h probes/shaders/gate5g_rt_rchit_spv.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Ibuild/vulkan-sdk/include $< -o $@ $(LDFLAGS) -Ldist/AccelVK-macos-x86_64 -Lbuild/vulkan-loader/loader -lvulkan.1

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

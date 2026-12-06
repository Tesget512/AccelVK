DEVELOPER_DIR ?= /Library/Developer/CommandLineTools
SDKROOT := $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --show-sdk-path)
CC := $(DEVELOPER_DIR)/usr/bin/clang
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -fblocks -isysroot $(SDKROOT)
LDFLAGS := -isysroot $(SDKROOT) -framework IOKit -framework CoreFoundation

BUILD_DIR := build
GATE1_BIN := $(BUILD_DIR)/gate1_pm4_write_data
GATE2_BIN := $(BUILD_DIR)/gate2_rdna2_compute
GATE3A_BIN := $(BUILD_DIR)/gate3a_winsys_primitives

.PHONY: all clean

all: $(GATE1_BIN) $(GATE2_BIN) $(GATE3A_BIN)

$(GATE1_BIN): probes/gate1_pm4_write_data.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(GATE2_BIN): probes/gate2_rdna2_compute.c probes/ioaccel_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(GATE3A_BIN): probes/gate3a_winsys_primitives.c probes/ioaccel_common.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

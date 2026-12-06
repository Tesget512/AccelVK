DEVELOPER_DIR ?= /Library/Developer/CommandLineTools
SDKROOT := $(shell DEVELOPER_DIR=$(DEVELOPER_DIR) xcrun --show-sdk-path)
CC := $(DEVELOPER_DIR)/usr/bin/clang
CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror -fblocks -isysroot $(SDKROOT)
LDFLAGS := -isysroot $(SDKROOT) -framework IOKit -framework CoreFoundation

BUILD_DIR := build
GATE1_BIN := $(BUILD_DIR)/gate1_pm4_write_data

.PHONY: all clean

all: $(GATE1_BIN)

$(GATE1_BIN): probes/gate1_pm4_write_data.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

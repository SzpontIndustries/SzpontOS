# SzpontOS Init Process Makefile (/bin/init)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

TARGET := $(ROOTFS_DIR)/bin/init
SRCS   := $(ROOT_DIR)/userland/init/main.c
INIT_DIR := $(BUILD_DIR)/userland/init
include $(ROOT_DIR)/userland/lib/frameworks.mk

.PHONY: all init
all: init
init: $(TARGET)

$(INIT_DIR)/main.o: $(SRCS) Makefile | $(SDK_HEADERS)
	@mkdir -p $(@D)
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -isystem $(SDK_INCLUDE) -c $< -o $@

$(TARGET): $(INIT_DIR)/main.o $(SDK_LIBS) $(CRT0_O) $(USER_LINK_DEPS) $(LIBC_SO)
	@mkdir -p $(@D)
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $< -L$(SYSROOT_DIR)/usr/lib -lszpontinstall -lszpontaccounts -lm -lc -o $@
	@ln -sf init $(ROOTFS_DIR)/bin/telinit

-include $(INIT_DIR)/main.d

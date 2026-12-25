# SzpontOS Init Process Makefile (/bin/init)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

TARGET := $(ROOTFS_DIR)/bin/init
SRCS   := $(ROOT_DIR)/userland/init/main.c
OBJS   := $(BUILD_DIR)/userland/init/main.o
ACCOUNT_OBJS := $(BUILD_DIR)/userland/init/account_store.o $(BUILD_DIR)/userland/init/install_accounts.o

.PHONY: all init

all: init

init: $(TARGET)

$(BUILD_DIR)/userland/init/account_store.o: $(ROOT_DIR)/userland/account_store.c
$(BUILD_DIR)/userland/init/install_accounts.o: $(ROOT_DIR)/userland/szpontinstall/install_accounts.c
$(ACCOUNT_OBJS): $(ROOT_DIR)/userland/account_store.h $(ROOT_DIR)/userland/account_lock.h $(ROOT_DIR)/userland/szpontinstall/install_accounts.h Makefile | $(SYSROOT_STAMP)
	@mkdir -p $(@D)
	@$(CC) $(USER_CFLAGS) -isystem $(SYSROOT_DIR)/usr/include -c $(filter %.c,$^) -o $@

$(TARGET): $(SRCS) $(ROOT_DIR)/userland/login_session.h $(ROOT_DIR)/userland/session_settings.h $(ROOT_DIR)/userland/init/root_device.h $(ROOT_DIR)/userland/block_identity.h \
           $(ROOT_DIR)/userland/init/boot_options.h $(ROOT_DIR)/userland/install_identity.h $(ROOT_DIR)/userland/install_identity_status.h \
           $(ROOT_DIR)/userland/install_commit.h $(ROOT_DIR)/userland/install_library.h $(ACCOUNT_OBJS) $(CRT0_O) $(LIBC_SO) | $(ROOTFS_DIR)
	@mkdir -p $(ROOTFS_DIR)/bin $(BUILD_DIR)/userland/init
	@echo "  [CC]  $<"
	@$(CC) $(USER_CFLAGS) -isystem $(abspath $(SYSROOT_DIR))/usr/include -I$(abspath $(SYSROOT_DIR))/usr/include -c $< -o $(OBJS)
	@echo "  [LD]  $@"
	@$(CC) -O2 -ffreestanding -fno-builtin -nostdlib -B$(abspath $(SYSROOT_DIR))/usr/lib $(CRT0_O) $(OBJS) $(ACCOUNT_OBJS) -L$(ROOTFS_DIR)/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lc -o $@
	@chmod +x $@
	@ln -sf init $(ROOTFS_DIR)/bin/telinit

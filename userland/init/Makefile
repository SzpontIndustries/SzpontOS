# SzpontOS Init Process Makefile (/bin/init)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

TARGET := $(ROOTFS_DIR)/bin/init
SRCS   := $(ROOT_DIR)/userland/init/main.c
INIT_DIR := $(BUILD_DIR)/userland/init
OBJS   := $(INIT_DIR)/main.o $(INIT_DIR)/install_gpt.o

.PHONY: all init

all: init

init: $(TARGET)

include $(ROOT_DIR)/userland/lib/libszpontaccounts/accounts.mk

$(TARGET): $(SRCS) $(ROOT_DIR)/userland/lib/libszpontinstall/install_gpt.c $(ROOT_DIR)/userland/lib/libszpontinstall/install_gpt.h \
           $(ROOT_DIR)/userland/lib/libszpontinstall/install_gpt_disk.h \
           $(ROOT_DIR)/userland/lib/libszpontinstall/install_session.h $(ROOT_DIR)/userland/lib/libszpontaccounts/account_store.h \
           $(ROOT_DIR)/userland/lib/libszpontaccounts/account_lock.h $(ROOT_DIR)/userland/lib/libszpontaccounts/install_accounts.h \
           $(ROOT_DIR)/userland/lib/libszpontsession/login_session.h $(ROOT_DIR)/userland/lib/libszpontsession/session_settings.h $(ROOT_DIR)/userland/init/root_device.h $(ROOT_DIR)/userland/lib/libszpontinstall/block_identity.h \
           $(ROOT_DIR)/userland/init/boot_options.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_runtime.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_identity.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_identity_status.h \
           $(ROOT_DIR)/userland/lib/libszpontinstall/install_commit.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_library.h $(ROOT_DIR)/kernel/include/uapi/linux/szpont_block.h \
           $(ROOT_DIR)/userland/lib/libszpontinstall/install_boot.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_record.h \
           $(ROOT_DIR)/userland/lib/libszpontinstall/install_deploy.h $(ROOT_DIR)/userland/lib/libszpontinstall/install_crc32.h \
           $(ACCOUNTS_SO) $(CRT0_O) $(USER_LINK_DEPS) $(LIBC_SO) | $(ROOTFS_DIR)
	@mkdir -p $(ROOTFS_DIR)/bin $(BUILD_DIR)/userland/init
	@echo "  [CC]  $<"
	@$(CC) $(USER_CFLAGS) -isystem $(abspath $(SYSROOT_DIR))/usr/include -I$(abspath $(SYSROOT_DIR))/usr/include -c $< -o $(INIT_DIR)/main.o
	@$(CC) $(USER_CFLAGS) -isystem $(abspath $(SYSROOT_DIR))/usr/include -c $(ROOT_DIR)/userland/lib/libszpontinstall/install_gpt.c -o $(INIT_DIR)/install_gpt.o
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $(OBJS) -L$(ROOTFS_DIR)/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lszpontaccounts -lc -o $@
	@chmod +x $@
	@ln -sf init $(ROOTFS_DIR)/bin/telinit

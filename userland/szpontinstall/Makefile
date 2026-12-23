ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

OBJ_DIR := $(BUILD_DIR)/userland/szpontinstall
INSTALLER := $(ROOTFS_DIR)/usr/bin/szpontinstall
GUI := $(ROOTFS_DIR)/usr/bin/szpontinstall-gui
GUI_OBJ := $(OBJ_DIR)/install_gui.o
BLOCKCHECK := $(ROOTFS_DIR)/usr/tbin/blockcheck

# Both links share one dependency graph, including on parallel CLI builds.
SHARED_OBJS := $(addprefix $(OBJ_DIR)/,install_gpt.o install_gpt_io.o install_io.o install_ext2.o)
INSTALLER_OBJS := $(addprefix $(OBJ_DIR)/,szpontinstall.o install_interactive.o install_engine.o install_fat32.o install_deploy.o install_boot.o)
BLOCKCHECK_OBJ := $(OBJ_DIR)/blockcheck.o

ifeq ($(INSTALLER_INTERRUPTION),1)
ifneq ($(PROFILE):$(notdir $(abspath $(BUILD_DIR))),cli:cli-interruption)
$(error INSTALLER_INTERRUPTION requires the dedicated cli-interruption build)
endif
$(OBJ_DIR)/install_deploy.o: private USER_CFLAGS += -DSZPONTINSTALL_TEST_INTERRUPTION
endif

.PHONY: all clean
all: $(INSTALLER) $(BLOCKCHECK)
ifneq ($(PROFILE),cli)
all: $(GUI)
$(GUI): $(GUI_OBJ) $(filter-out $(OBJ_DIR)/szpontinstall.o,$(INSTALLER_OBJS))
$(GUI): private GUI_LIBS := -Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib -lX11 -lxcb -lXau -lXdmcp
endif

$(OBJ_DIR):
	@mkdir -p $@

$(BLOCKCHECK_OBJ): $(ROOT_DIR)/scripts/tests/blockcheck.c
$(SHARED_OBJS) $(INSTALLER_OBJS) $(GUI_OBJ): $(OBJ_DIR)/%.o: %.c

$(SHARED_OBJS) $(INSTALLER_OBJS) $(BLOCKCHECK_OBJ) $(GUI_OBJ): | $(SYSROOT_STAMP) $(OBJ_DIR)
	@echo "  [CC]  $<"
	@$(CC) $(USER_CFLAGS) -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(INSTALLER): $(INSTALLER_OBJS)
$(BLOCKCHECK): $(BLOCKCHECK_OBJ)
$(INSTALLER) $(BLOCKCHECK) $(GUI): $(CRT0_O) $(SHARED_OBJS) | $(SYSROOT_STAMP) $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(@D)
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) -O2 -ffreestanding -fno-builtin -nostdlib -B$(SYSROOT_DIR)/usr/lib \
		$^ -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib $(GUI_LIBS) -lm -lc -o $@

clean:
	@rm -rf $(OBJ_DIR) $(INSTALLER) $(GUI) $(BLOCKCHECK)

-include $(wildcard $(OBJ_DIR)/*.d)

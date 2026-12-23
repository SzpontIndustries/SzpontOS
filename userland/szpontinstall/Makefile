ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

OBJ_DIR := $(BUILD_DIR)/userland/szpontinstall
INSTALLER := $(ROOTFS_DIR)/usr/bin/szpontinstall
GUI := $(ROOTFS_DIR)/usr/bin/szpontinstall-gui
GUI_OBJ := $(OBJ_DIR)/install_gui.o
PREVIEW := $(ROOTFS_DIR)/usr/bin/szpontinstall-preview
PREVIEW_OBJ := $(OBJ_DIR)/PreviewWindow.o
BLOCKCHECK := $(ROOTFS_DIR)/usr/tbin/blockcheck

ENGINE := $(ROOTFS_DIR)/lib/libszpontinstall.so
ENGINE_OBJS := $(addprefix $(OBJ_DIR)/install_,engine.o gpt.o gpt_io.o io.o ext2.o fat32.o \
                deploy.o boot.o preview.o progress.o)
INSTALLER_OBJS := $(OBJ_DIR)/szpontinstall.o $(OBJ_DIR)/install_interactive.o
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
all: $(GUI) $(PREVIEW)
$(PREVIEW_OBJ): PreviewWindow.cpp | $(SYSROOT_STAMP) $(OBJ_DIR)
	@echo "  [CXX] $<"
	@$(CXX) $(USER_CXXFLAGS) --sysroot=$(SYSROOT_DIR) -I$(ROOT_DIR)/userland/lib/libszpontui/include \
		-isystem $(SYSROOT_DIR)/usr/include/freetype2 -isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
		-isystem $(SYSROOT_DIR)/usr/include/pixman-1 -MMD -MP -MF $(@:.o=.d) -c $< -o $@

$(PREVIEW): $(PREVIEW_OBJ) $(ENGINE) $(CRT0_O) $(CRTI_O) $(CRTN_O) | $(LIBSTDCXX_SO) $(ROOTFS_DIR)/usr/lib/libszpontui.so
	@mkdir -p $(@D)
	@echo "  [LD]  $@"
	@$(CC) -no-pie -nostdlib -B$(SYSROOT_DIR)/usr/lib $(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) \
		$(PREVIEW_OBJ) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib -Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		-lszpontinstall -lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lXext -lxcb -lXau -lXdmcp -lstdc++ -lm -lc -o $@
$(GUI): $(GUI_OBJ)
$(GUI): private GUI_LIBS := -Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib -lX11 -lxcb -lXau -lXdmcp
endif

$(OBJ_DIR):
	@mkdir -p $@

$(BLOCKCHECK_OBJ): $(ROOT_DIR)/scripts/tests/blockcheck.c
$(ENGINE_OBJS) $(INSTALLER_OBJS) $(GUI_OBJ): $(OBJ_DIR)/%.o: %.c

$(ENGINE_OBJS) $(INSTALLER_OBJS) $(BLOCKCHECK_OBJ) $(GUI_OBJ): | $(SYSROOT_STAMP) $(OBJ_DIR)
	@echo "  [CC]  $<"
	@$(CC) $(USER_CFLAGS) -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(ENGINE): $(ENGINE_OBJS) | $(LIBC_SO) $(LIBM_SO)
	@echo "  [LD]  $@"
	@$(LD) -shared --hash-style=sysv -soname $(@F) -z defs $^ -L$(ROOTFS_DIR)/lib -lm -lc -o $@

$(INSTALLER): $(INSTALLER_OBJS)
$(BLOCKCHECK): $(BLOCKCHECK_OBJ)
$(INSTALLER) $(BLOCKCHECK) $(GUI): $(CRT0_O) $(ENGINE)
	@mkdir -p $(@D)
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) -O2 -ffreestanding -fno-builtin -nostdlib -B$(SYSROOT_DIR)/usr/lib \
		$(filter %.o,$^) -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib \
		-lszpontinstall $(GUI_LIBS) -lm -lc -o $@

clean:
	@rm -rf $(OBJ_DIR) $(ENGINE) $(INSTALLER) $(GUI) $(PREVIEW) $(BLOCKCHECK)

-include $(wildcard $(OBJ_DIR)/*.d)

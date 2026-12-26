ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

OBJ_DIR := $(BUILD_DIR)/userland/szpontinstall
INSTALLER := $(ROOTFS_DIR)/usr/bin/szpontinstall
GUI := $(ROOTFS_DIR)/usr/bin/szpontinstall-gui
GUI_C_OBJS := $(OBJ_DIR)/install_gui.o $(OBJ_DIR)/install_gui_controller.o
GUI_OBJ := $(OBJ_DIR)/InstallerWindow.o $(GUI_C_OBJS)
BLOCKCHECK := $(ROOTFS_DIR)/usr/tbin/blockcheck

ENGINE := $(ROOTFS_DIR)/lib/libszpontinstall.so
ENGINE_OBJS := $(addprefix $(OBJ_DIR)/install_,engine.o gpt.o gpt_io.o io.o ext2.o fat32.o \
                deploy.o recovery.o config.o boot.o repair.o reinstall.o fresh.o preview.o progress.o)
INSTALLER_OBJS := $(OBJ_DIR)/szpontinstall.o $(OBJ_DIR)/install_interactive.o
BLOCKCHECK_OBJ := $(BUILD_DIR)/userland/test/blockcheck.o

ifeq ($(INSTALLER_INTERRUPTION),1)
ifneq ($(PROFILE):$(notdir $(abspath $(BUILD_DIR))),cli:cli-interruption)
$(error INSTALLER_INTERRUPTION requires the dedicated cli-interruption build)
endif
$(OBJ_DIR)/install_deploy.o: USER_CFLAGS += -DSZPONTINSTALL_TEST_INTERRUPTION
endif

.PHONY: all clean
all: $(INSTALLER) $(BLOCKCHECK)
include $(ROOT_DIR)/userland/lib/libszpontaccounts/accounts.mk
ifneq ($(PROFILE),cli)
all: $(GUI)
$(GUI_C_OBJS): $(OBJ_DIR)/%.o: %.c
$(OBJ_DIR)/InstallerWindow.o: InstallerWindow.cpp | $(SYSROOT_STAMP) $(OBJ_DIR)
	@echo "  [CXX] $<"
	@$(CXX) $(USER_CXXFLAGS) -I$(ROOT_DIR)/userland/lib/libszpontui/include \
		-isystem $(SYSROOT_DIR)/usr/include/freetype2 -isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
		-isystem $(SYSROOT_DIR)/usr/include/pixman-1 -MMD -MP -MF $(@:.o=.d) -c $< -o $@

$(GUI): $(GUI_OBJ) $(ENGINE) $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) | $(LIBSTDCXX_SO) $(ROOTFS_DIR)/usr/lib/libszpontui.so
	@mkdir -p $(@D)
	@echo "  [LD]  $@"
	@$(CC) $(USER_CXX_LDFLAGS) $(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) \
		$(GUI_OBJ) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib -Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		-lszpontinstall -lszpontaccounts -lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lstdc++ -lm -lc -o $@
endif

$(OBJ_DIR) $(BUILD_DIR)/userland/test:
	@mkdir -p $@

$(BLOCKCHECK_OBJ): $(ROOT_DIR)/userland/test/blockcheck.c | $(BUILD_DIR)/userland/test
$(ENGINE_OBJS) $(INSTALLER_OBJS): $(OBJ_DIR)/%.o: %.c

$(ENGINE_OBJS) $(INSTALLER_OBJS) $(BLOCKCHECK_OBJ) $(GUI_C_OBJS): | $(SYSROOT_STAMP) $(OBJ_DIR)
	@echo "  [CC]  $<"
	@$(CC) $(USER_CFLAGS) -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(ENGINE): $(ENGINE_OBJS) $(ACCOUNTS_SO) | $(LIBC_SO) $(LIBM_SO)
	@echo "  [LD]  $@"
	@$(LD) -shared --hash-style=sysv -soname $(@F) -z defs $^ -L$(ROOTFS_DIR)/lib -lm -lc -o $@
	@chmod go-w $@

$(INSTALLER): $(INSTALLER_OBJS)
$(BLOCKCHECK): $(BLOCKCHECK_OBJ)
$(INSTALLER) $(BLOCKCHECK): $(CRT0_O) $(USER_LINK_DEPS) $(ENGINE)
	@mkdir -p $(@D)
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) \
		$(filter %.o,$^) -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib \
		-lszpontinstall -lszpontaccounts $(GUI_LIBS) -lm -lc -o $@

clean:
	@rm -rf $(OBJ_DIR) $(ENGINE) $(INSTALLER) $(GUI) $(BLOCKCHECK) $(BLOCKCHECK_OBJ) $(BLOCKCHECK_OBJ:.o=.d)

$(OBJ_DIR)/install_engine.o $(OBJ_DIR)/install_repair.o: install_repair.h
-include $(ENGINE_OBJS:.o=.d) $(INSTALLER_OBJS:.o=.d) $(GUI_OBJ:.o=.d) $(BLOCKCHECK_OBJ:.o=.d)

ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/userland/lib/frameworks.mk

OBJ_DIR := $(BUILD_DIR)/userland/szpontinstall
INSTALLER := $(ROOTFS_DIR)/usr/bin/szpontinstall
GUI := $(ROOTFS_DIR)/usr/bin/szpontinstall-gui
GUI_C_OBJS := $(OBJ_DIR)/install_gui.o $(OBJ_DIR)/install_gui_controller.o
GUI_OBJ := $(OBJ_DIR)/InstallerWindow.o $(GUI_C_OBJS)
INSTALLER_OBJS := $(OBJ_DIR)/szpontinstall.o $(OBJ_DIR)/install_interactive.o

.PHONY: all clean
all: $(INSTALLER)
ifneq ($(PROFILE),cli)
all: $(GUI)
$(OBJ_DIR)/InstallerWindow.o: InstallerWindow.cpp Makefile | $(SDK_HEADERS) $(OBJ_DIR)
	@echo "  [CXX] $<"
	@$(CXX) $(filter-out -MMD,$(USER_CXXFLAGS)) \
		-isystem $(SYSROOT_DIR)/usr/include/freetype2 -isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
		-isystem $(SYSROOT_DIR)/usr/include/pixman-1 -MD -MP -MF $(@:.o=.d) -c $< -o $@

$(GUI): $(GUI_OBJ) $(SDK_LIBS) $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(ROOTFS_DIR)/usr/lib/libszpontui.so | $(LIBSTDCXX_SO)
	@mkdir -p $(@D)
	@echo "  [LD]  $@"
	@$(CC) $(USER_CXX_LDFLAGS) $(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) \
		$(GUI_OBJ) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib -Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		-lszpontinstall -lszpontaccounts -lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lstdc++ -lm -lc -o $@
endif

$(OBJ_DIR):
	@mkdir -p $@

$(OBJ_DIR)/%.o: %.c Makefile | $(SDK_HEADERS) $(OBJ_DIR)
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(INSTALLER): $(INSTALLER_OBJS) $(CRT0_O) $(USER_LINK_DEPS) $(SDK_LIBS)
	@mkdir -p $(@D)
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) \
		$(filter %.o,$^) -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(SYSROOT_DIR)/usr/lib \
		-lszpontinstall -lszpontaccounts -lm -lc -o $@

clean:
	@rm -rf $(OBJ_DIR) $(INSTALLER) $(GUI)

-include $(INSTALLER_OBJS:.o=.d) $(GUI_OBJ:.o=.d)

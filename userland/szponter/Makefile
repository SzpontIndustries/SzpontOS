# SzpontOS Modern C++ File Explorer (Szponter)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

TARGET_BIN := $(ROOTFS_DIR)/usr/bin/szponter
SYMLINK_BIN := $(ROOTFS_DIR)/bin/szponter
BUILD_OBJ_DIR := $(BUILD_DIR)/userland/szponter

vpath %.cpp $(ROOT_DIR)/userland/szpontdesktop/src
SRCS := main.cpp SzponterWindow.cpp FileOperations.cpp XdgApp.cpp Config.cpp
OBJS := $(patsubst %.cpp, $(BUILD_OBJ_DIR)/%.o, $(SRCS))

CXXFLAGS_SZPONTER := $(filter-out -MMD,$(USER_CXXFLAGS)) \
	-I$(BUILD_OBJ_DIR) \
	-I$(ROOT_DIR)/userland/szpontdesktop/include \
	-I$(SYSROOT_DIR)/usr/include \
	-isystem $(SYSROOT_DIR)/usr/include/freetype2 \
	-isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
	-isystem $(SYSROOT_DIR)/usr/include/pixman-1

.PHONY: all clean

all: $(TARGET_BIN) $(SYMLINK_BIN)

# Standalone builds bypass the top-level sysroot phase. Refresh the exported
# declarations and their runtime together before compiling against them.
ifeq ($(MAKELEVEL),0)
$(SYSROOT_STAMP): $(shell find $(ROOT_DIR)/libc/include $(ROOT_DIR)/libc/src $(ROOT_DIR)/kernel/include/uapi -type f) $(ROOT_DIR)/libc/Makefile
	@$(MAKE) -C $(ROOT_DIR)/libc sysroot
$(OBJS): $(SYSROOT_STAMP)
endif

$(BUILD_OBJ_DIR):
	@mkdir -p $@

$(BUILD_OBJ_DIR)/ToolbarIcons.hpp: compile_icons.py $(sort $(wildcard icons/*.svg)) Makefile | $(BUILD_OBJ_DIR)
	@python3 compile_icons.py icons > $@.tmp && mv $@.tmp $@

$(BUILD_OBJ_DIR)/SzponterWindow.o: $(BUILD_OBJ_DIR)/ToolbarIcons.hpp

$(BUILD_OBJ_DIR)/%.o: %.cpp Makefile | $(SYSROOT_STAMP) $(BUILD_OBJ_DIR)
	@mkdir -p $(BUILD_OBJ_DIR)
	@echo "  [CXX-SZPONTER] $<"
	@$(CXX) $(CXXFLAGS_SZPONTER) -MD -MP -MF $(BUILD_OBJ_DIR)/$*.d -c $< -o $@

$(TARGET_BIN): $(OBJS) $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(ROOTFS_DIR)/usr/lib/libszpontui.so | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO) $(LIBSTDCXX_SO)
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-SZPONTER] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(OBJS) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		-lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lXext -lxcb -lXau -lXdmcp -lstdc++ -lm -lc -o $@
	@chmod +x $@

$(SYMLINK_BIN): $(TARGET_BIN)
	@mkdir -p $(ROOTFS_DIR)/bin
	@ln -sf /usr/bin/szponter $(SYMLINK_BIN)

clean:
	@rm -rf $(BUILD_OBJ_DIR) $(TARGET_BIN) $(SYMLINK_BIN)

-include $(wildcard $(BUILD_OBJ_DIR)/*.d)

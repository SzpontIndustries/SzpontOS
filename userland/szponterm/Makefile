# SzpontOS Modern Tabbed Terminal Emulator (SzponTerm)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/libc/ldso/ldso.mk

TARGET_BIN := $(ROOTFS_DIR)/usr/bin/szponterm
SYMLINK_BIN := $(ROOTFS_DIR)/bin/szponterm
BUILD_OBJ_DIR := $(BUILD_DIR)/userland/szponterm

SRCS := main.cpp TerminalTabs.cpp
OBJS := $(patsubst %.cpp, $(BUILD_OBJ_DIR)/%.o, $(SRCS))

CXXFLAGS_TERM := $(filter-out -MMD,$(USER_CXXFLAGS)) \
	-I$(ROOT_DIR)/userland/szpontdesktop/include \
	-I$(SYSROOT_DIR)/usr/include \
	-isystem $(SYSROOT_DIR)/usr/include/freetype2 \
	-isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
	-isystem $(SYSROOT_DIR)/usr/include/pixman-1

.PHONY: all clean

all: $(TARGET_BIN) $(SYMLINK_BIN)


$(BUILD_OBJ_DIR):
	@mkdir -p $@

$(BUILD_OBJ_DIR)/%.o: %.cpp Makefile | $(SYSROOT_STAMP) $(BUILD_OBJ_DIR)
	@mkdir -p $(BUILD_OBJ_DIR)
	@echo "  [CXX-SZPONTERM] $<"
	@$(CXX) $(CXXFLAGS_TERM) -MD -MP -MF $(BUILD_OBJ_DIR)/$*.d -c $< -o $@

$(TARGET_BIN): $(OBJS) $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(LIBC_SO) $(LIBM_SO) $(LIBSTDCXX_SO) $(ROOTFS_DIR)/usr/lib/libszpontui.so $(ROOTFS_DIR)/usr/lib/libszpontterminal.so | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(SYSROOT_DIR)$(LDSO_PATH)
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-SZPONTERM] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(OBJS) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		-lszpontterminal -lszpontui -lX11 -lstdc++ -lm -lc -o $@
	@chmod +x $@

$(SYMLINK_BIN): $(TARGET_BIN)
	@mkdir -p $(ROOTFS_DIR)/bin
	@ln -sf /usr/bin/szponterm $(SYMLINK_BIN)

clean:
	@rm -rf $(BUILD_OBJ_DIR) $(TARGET_BIN) $(SYMLINK_BIN)

-include $(OBJS:.o=.d)

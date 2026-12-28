# SzpontOS Modern C++ Desktop Environment & Window Manager (szpontdesktop)
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

TARGET_BIN := $(ROOTFS_DIR)/usr/bin/szpontdesktop
OPEN_BIN := $(ROOTFS_DIR)/usr/bin/xdg-open
MIME_BIN := $(ROOTFS_DIR)/usr/bin/xdg-mime
DIR_BIN := $(ROOTFS_DIR)/usr/bin/xdg-user-dir
DIR_LINKS := $(addprefix $(ROOTFS_DIR)/usr/bin/,xdg-user-dirs-update xdg-realpath)
XDG_LOOKUP := $(ROOT_DIR)/third_party/xdg-user-dirs/src
XDG_UTILS := $(ROOT_DIR)/third_party/xdg-utils
SYMLINK_BIN := $(ROOTFS_DIR)/bin/szpontdesktop
BUILD_OBJ_DIR := $(BUILD_DIR)/userland/szpontdesktop

SRCS := src/main.cpp src/ClipboardManager.cpp src/Config.cpp src/Shell.cpp src/SearchCriteria.cpp \
	src/Wallpaper.cpp src/WindowManager.cpp src/XdgApp.cpp
OBJS := $(patsubst src/%.cpp, $(BUILD_OBJ_DIR)/%.o, $(SRCS))
OPEN_OBJS := $(addprefix $(BUILD_OBJ_DIR)/,xdg-open.o Config.o XdgApp.o)

CXXFLAGS_DESKTOP := $(filter-out -MMD,$(USER_CXXFLAGS)) \
	-Iinclude \
	-I$(ROOT_DIR)/third_party/stb \
	-I$(SYSROOT_DIR)/usr/include \
	-isystem $(SYSROOT_DIR)/usr/include/freetype2 \
	-isystem $(SYSROOT_DIR)/usr/include/harfbuzz \
	-isystem $(SYSROOT_DIR)/usr/include/pixman-1

.PHONY: all clean xdg-mime

all: $(TARGET_BIN) $(SYMLINK_BIN) $(OPEN_BIN) $(MIME_BIN) $(DIR_LINKS)
xdg-mime: $(MIME_BIN)

# GNU Make 3.81 lacks private target-specific variables. Select libraries at link time.
GUI_LIBS_szpontdesktop := -lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lXext -lxcb -lXau -lXdmcp
GUI_LIBS_xdg-open := -lszpontui -lX11
# Drop the startup notification and launch code from the console-only tool.
GUI_LIBS_xdg-mime := -Wl,--gc-sections
$(BUILD_OBJ_DIR)/XdgApp.o: CXXFLAGS_DESKTOP += -ffunction-sections -fdata-sections

$(TARGET_BIN): $(OBJS) $(ROOTFS_DIR)/usr/lib/libX11.so
$(OPEN_BIN): $(OPEN_OBJS) $(ROOTFS_DIR)/usr/lib/libX11.so
$(TARGET_BIN) $(OPEN_BIN): $(ROOTFS_DIR)/usr/lib/libszpontui.so
$(MIME_BIN): $(BUILD_OBJ_DIR)/xdg-mime.o $(BUILD_OBJ_DIR)/XdgApp.o
$(DIR_BIN): $(BUILD_OBJ_DIR)/xdg-user-dir.o $(BUILD_OBJ_DIR)/xdg-user-dir-lookup.o
$(DIR_LINKS): $(DIR_BIN)
	@ln -sf xdg-user-dir $@
$(BUILD_OBJ_DIR)/xdg-user-dir-lookup.o: $(XDG_LOOKUP)/xdg-user-dir-lookup.c | $(SYSROOT_STAMP) $(BUILD_OBJ_DIR)
	@$(CC) $(USER_CFLAGS) -c $< -o $@
$(BUILD_OBJ_DIR)/xdg-utils.h: $(ROOT_DIR)/scripts/build_xdg.py $(XDG_UTILS)/configure.ac \
        $(XDG_UTILS)/scripts/xdg-utils-common.in $(XDG_UTILS)/scripts/xdg-realpath.in \
        $(XDG_UTILS)/scripts/desc/xdg-realpath.xml | $(BUILD_OBJ_DIR)
	@python3 $< --header $@
$(BUILD_OBJ_DIR)/xdg-user-dir.o: $(BUILD_OBJ_DIR)/xdg-utils.h
$(BUILD_OBJ_DIR)/xdg-user-dir.o: CXXFLAGS_DESKTOP += -I$(BUILD_OBJ_DIR) -I$(XDG_LOOKUP)

$(BUILD_OBJ_DIR):
	@mkdir -p $@

$(BUILD_OBJ_DIR)/%.o: src/%.cpp Makefile | $(SYSROOT_STAMP) $(BUILD_OBJ_DIR)
	@mkdir -p $(BUILD_OBJ_DIR)
	@echo "  [CXX-SZPONTDESKTOP] $<"
	@$(CXX) $(CXXFLAGS_DESKTOP) -MD -MP -MF $(BUILD_OBJ_DIR)/$*.d -c $< -o $@

$(TARGET_BIN) $(OPEN_BIN) $(MIME_BIN) $(DIR_BIN): $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO) $(LIBSTDCXX_SO)
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-SZPONTDESKTOP] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(filter $(BUILD_OBJ_DIR)/%.o,$^) $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib \
		$(GUI_LIBS_$(@F)) -lstdc++ -lm -lc -o $@
	@chmod +x $@

$(SYMLINK_BIN): $(TARGET_BIN)
	@mkdir -p $(ROOTFS_DIR)/bin
	@ln -sf /usr/bin/szpontdesktop $(SYMLINK_BIN)

clean:
	@rm -rf $(BUILD_OBJ_DIR) $(TARGET_BIN) $(SYMLINK_BIN) $(OPEN_BIN) $(MIME_BIN) $(DIR_BIN) $(DIR_LINKS)

-include $(wildcard $(BUILD_OBJ_DIR)/*.d)

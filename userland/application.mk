# Szpont Experience applications
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

OBJECT_DIR := $(BUILD_DIR)/userland/$(APP)
APP_OBJECTS := $(addprefix $(OBJECT_DIR)/,$(APP).o $(EXTRA_OBJECTS))
TARGET_BIN := $(ROOTFS_DIR)/usr/bin/$(APP)

CXXFLAGS_APPS := $(filter-out -MMD,$(USER_CXXFLAGS)) \
	-I$(ROOT_DIR)/userland/szpontdesktop/include \
	-isystem $(SYSROOT_DIR)/usr/include

.PHONY: all clean

all: $(TARGET_BIN)

# Standalone builds must refresh the SDK just like the top-level build.
# Depfiles track which exported headers actually require recompilation.
include $(ROOT_DIR)/userland/lib/frameworks.mk

$(OBJECT_DIR)/%.o: %.cpp Makefile ../application.mk | $(SYSROOT_STAMP) $(UI_HEADERS)
	@mkdir -p $(dir $@)
	@echo "  [CXX-APP] $<"
	@$(CXX) $(CXXFLAGS_APPS) -MD -MP -c $< -o $@

$(TARGET_BIN): $(APP_OBJECTS) $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(ROOTFS_DIR)/usr/lib/libszpontui.so
	@mkdir -p $(dir $@)
	@echo "  [LD-APP] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(APP_OBJECTS) \
		$$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib $(APP_LIBS) -lszpontui -lstdc++ -lm -lc -o $@
	@chmod +x $@

clean:
	@rm -rf $(OBJECT_DIR) $(TARGET_BIN)

-include $(APP_OBJECTS:.o=.d)

# Szpont Experience applications
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

APPS := szpontsettings szpontedit szpontcalc
OBJECT_DIR := $(BUILD_DIR)/userland/szpontapps
BINARIES := $(addprefix $(ROOTFS_DIR)/usr/bin/,$(APPS))

CXXFLAGS_APPS := $(filter-out -MMD,$(USER_CXXFLAGS)) \
	-I$(ROOT_DIR)/userland/szpontdesktop/include \
	-isystem $(SYSROOT_DIR)/usr/include

.PHONY: all
.SECONDARY:

all: $(BINARIES)

# Standalone builds must refresh the SDK just like the top-level build.
# Depfiles track which exported headers actually require recompilation.
include $(ROOT_DIR)/userland/lib/frameworks.mk
# Settings embeds PickerCollections.hpp inside its own namespace. Load the
# picker's message catalog at file scope, as in the native dialog.
$(OBJECT_DIR)/szpontsettings.o: private CXXFLAGS_APPS += -include $(ROOT_DIR)/userland/lib/libszpontui/src/Widgets/FilePickerLocale.hpp
$(OBJECT_DIR)/szpontsettings.o: | $(SESSION_HEADERS) $(TERMINAL_HEADERS)

vpath SearchCriteria.cpp $(ROOT_DIR)/userland/szpontdesktop/src
$(OBJECT_DIR)/SearchCriteria.o: CXXFLAGS_APPS += -isystem $(SYSROOT_DIR)/usr/include/harfbuzz
vpath XdgApp.cpp $(ROOT_DIR)/userland/szpontdesktop/src
vpath Config.cpp $(ROOT_DIR)/userland/szpontdesktop/src
$(ROOTFS_DIR)/usr/bin/szpontsettings: $(OBJECT_DIR)/SearchCriteria.o $(OBJECT_DIR)/XdgApp.o $(OBJECT_DIR)/Config.o $(ROOTFS_DIR)/usr/lib/libszpontterminal.so
$(ROOTFS_DIR)/usr/bin/szpontsettings: APP_LIBS := -lszpontterminal -lharfbuzz -lz -lX11

$(OBJECT_DIR)/%.o: %.cpp Makefile | $(SYSROOT_STAMP) $(UI_HEADERS)
	@mkdir -p $(dir $@)
	@echo "  [CXX-APP] $<"
	@$(CXX) $(CXXFLAGS_APPS) -MD -MP -c $< -o $@

$(ROOTFS_DIR)/usr/bin/szpontedit: $(OBJECT_DIR)/szpontedit_document.o
$(ROOTFS_DIR)/usr/bin/szpontedit: APP_LIBS := -lX11

$(ROOTFS_DIR)/usr/bin/%: $(OBJECT_DIR)/%.o $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(ROOTFS_DIR)/usr/lib/libszpontui.so
	@mkdir -p $(dir $@)
	@echo "  [LD-APP] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(filter $(OBJECT_DIR)/%.o,$^) \
		$$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib $(APP_LIBS) -lszpontui -lstdc++ -lm -lc -o $@
	@chmod +x $@

-include $(wildcard $(OBJECT_DIR)/*.d)

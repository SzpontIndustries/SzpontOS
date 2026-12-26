# Szpont Experience applications
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

APPS := szpontsettings szpontedit szpontcalc
OBJECT_DIR := $(BUILD_DIR)/userland/szpontapps
BINARIES := $(addprefix $(ROOTFS_DIR)/usr/bin/,$(APPS))

CXXFLAGS_APPS := $(USER_CXXFLAGS) \
	-I$(ROOT_DIR)/userland/szpontdesktop/include \
	-I$(ROOT_DIR)/userland/lib/libszpontui/include \
	-isystem $(SYSROOT_DIR)/usr/include

.PHONY: all
.SECONDARY:

all: $(BINARIES)

$(OBJECT_DIR)/szpontsettings.o: $(ROOT_DIR)/userland/lib/libszpontsession/session_settings.h
vpath XdgApp.cpp $(ROOT_DIR)/userland/szpontdesktop/src
$(ROOTFS_DIR)/usr/bin/szpontsettings: $(OBJECT_DIR)/XdgApp.o

$(OBJECT_DIR)/%.o: %.cpp | $(SYSROOT_STAMP)
	@mkdir -p $(dir $@)
	@echo "  [CXX-APP] $<"
	@$(CXX) $(CXXFLAGS_APPS) -MMD -MP -c $< -o $@

$(ROOTFS_DIR)/usr/bin/szpontedit: $(OBJECT_DIR)/szpontedit_document.o

$(ROOTFS_DIR)/usr/bin/%: $(OBJECT_DIR)/%.o $(CRT0_O) $(USER_LINK_DEPS) $(CRTI_O) $(CRTN_O) $(ROOTFS_DIR)/usr/lib/libszpontui.so
	@mkdir -p $(dir $@)
	@echo "  [LD-APP] $@"
	@$(CC) $(USER_CXX_LDFLAGS) \
		$(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) $(filter $(OBJECT_DIR)/%.o,$^) \
		$$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		-L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib \
		-Wl,-rpath-link=$(ROOTFS_DIR)/usr/lib -lszpontui -lstdc++ -lm -lc -o $@
	@chmod +x $@

-include $(wildcard $(OBJECT_DIR)/*.d)

# One export graph for bootstrap libraries, userland and standalone clients.
include $(ROOT_DIR)/userland/lib/headers.mk
include $(FRAMEWORK_DIR)/libszpontaccounts/accounts.mk
include $(FRAMEWORK_DIR)/libszpontinstall/install.mk

ifneq ($(PROFILE),cli)
$(eval $(call export_headers,TERMINAL,libszpontterminal))
SDK_HEADERS += $(TERMINAL_HEADERS)
include $(FRAMEWORK_DIR)/libszpontui/ui.mk
include $(FRAMEWORK_DIR)/libszpontterminal/terminal.mk
endif

SDK_LIBS := $(addprefix $(SYSROOT_DIR)/usr/lib/,$(notdir $(ENGINE) $(ACCOUNTS_SO)))
$(SDK_LIBS): $(SYSROOT_DIR)/usr/lib/%: $(ROOTFS_DIR)/lib/%
	@mkdir -p $(@D)
	@cp $< $@

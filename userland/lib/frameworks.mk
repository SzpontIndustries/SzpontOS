# One export graph for bootstrap libraries, userland and standalone clients.
include $(ROOT_DIR)/userland/lib/headers.mk
include $(FRAMEWORK_DIR)/libszpontaccounts/accounts.mk
include $(FRAMEWORK_DIR)/libszpontinstall/install.mk

SDK_LIBS := $(addprefix $(SYSROOT_DIR)/usr/lib/,$(notdir $(ENGINE) $(ACCOUNTS_SO)))
$(SDK_LIBS): $(SYSROOT_DIR)/usr/lib/%: $(ROOTFS_DIR)/lib/%
	@mkdir -p $(@D)
	@cp $< $@

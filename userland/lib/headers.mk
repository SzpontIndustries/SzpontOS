FRAMEWORK_DIR := $(ROOT_DIR)/userland/lib
SDK_INCLUDE := $(SYSROOT_DIR)/usr/include

# Framework depfiles are shared with the top-level build. Resolve its
# repository-relative prerequisites even when make runs in a client directory.
vpath userland/lib/% $(ROOT_DIR)
vpath build/sysroot/% $(ROOT_DIR)

# Keep individual header timestamps: -MD tracks only the interfaces actually used.
define export_headers
$(1)_HEADERS := $$(patsubst $(FRAMEWORK_DIR)/$(2)/include/%,$(SDK_INCLUDE)/%,\
    $$(wildcard $(FRAMEWORK_DIR)/$(2)/include/*/*.h* $(FRAMEWORK_DIR)/$(2)/include/*/*/*.h*))
ifneq ($$($(1)_HEADERS),)
$$($(1)_HEADERS): $(SDK_INCLUDE)/%: $(FRAMEWORK_DIR)/$(2)/include/% | $(SYSROOT_STAMP)
	@mkdir -p $$(@D)
	@cp $$< $$@
endif
endef
$(eval $(call export_headers,ACCOUNT,libszpontaccounts))
$(eval $(call export_headers,INSTALL,libszpontinstall))
$(eval $(call export_headers,SESSION,libszpontsession))
$(eval $(call export_headers,UI,libszpontui))
SDK_HEADERS := $(ACCOUNT_HEADERS) $(INSTALL_HEADERS) $(SESSION_HEADERS) $(UI_HEADERS)

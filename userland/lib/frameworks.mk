# Shared by the library build and standalone consumers of the installer ABI.
include $(ROOT_DIR)/userland/lib/libszpontaccounts/accounts.mk
FRAMEWORK_DIR := $(ROOT_DIR)/userland/lib
FRAMEWORK_HEADERS := $(foreach lib,libszpontaccounts libszpontinstall libszpontsession,\
    $(wildcard $(FRAMEWORK_DIR)/$(lib)/*.h $(FRAMEWORK_DIR)/$(lib)/*.hpp))
SDK_HEADERS := $(patsubst $(FRAMEWORK_DIR)/%,$(SYSROOT_DIR)/usr/include/%,$(FRAMEWORK_HEADERS))
ENGINE := $(ROOTFS_DIR)/lib/libszpontinstall.so
ENGINE_DIR := $(BUILD_DIR)/userland/lib/libszpontinstall
ENGINE_OBJS := $(addprefix $(ENGINE_DIR)/install_,engine.o gpt.o gpt_io.o io.o ext2.o fat32.o \
                deploy.o recovery.o config.o boot.o repair.o reinstall.o fresh.o preview.o progress.o)
SDK_LIBS := $(addprefix $(SYSROOT_DIR)/usr/lib/,$(notdir $(ENGINE) $(ACCOUNTS_SO)))

$(SDK_HEADERS): $(SYSROOT_DIR)/usr/include/%: $(FRAMEWORK_DIR)/% | $(SYSROOT_STAMP)
	@mkdir -p $(@D)
	@cp $< $@

$(SDK_LIBS): $(SYSROOT_DIR)/usr/lib/%: $(ROOTFS_DIR)/lib/%
	@mkdir -p $(@D)
	@cp $< $@

ifeq ($(INSTALLER_INTERRUPTION),1)
ifneq ($(PROFILE):$(notdir $(abspath $(BUILD_DIR))),cli:cli-interruption)
$(error INSTALLER_INTERRUPTION requires the dedicated cli-interruption build)
endif
$(ENGINE_DIR)/install_deploy.o: USER_CFLAGS += -DSZPONTINSTALL_TEST_INTERRUPTION
endif

$(ENGINE_DIR)/%.o: $(FRAMEWORK_DIR)/libszpontinstall/%.c $(FRAMEWORK_DIR)/frameworks.mk | $(SDK_HEADERS)
	@mkdir -p $(@D)
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(ENGINE): $(ENGINE_OBJS) $(ACCOUNTS_SO) | $(LIBC_SO) $(LIBM_SO)
	@echo "  [LD]  $@"
	@$(LD) -shared --hash-style=sysv -soname $(@F) -z defs $^ -L$(ROOTFS_DIR)/lib -lm -lc -o $@
	@chmod go-w $@

-include $(ENGINE_OBJS:.o=.d)

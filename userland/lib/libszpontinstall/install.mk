ENGINE := $(ROOTFS_DIR)/lib/libszpontinstall.so
ENGINE_DIR := $(BUILD_DIR)/userland/lib/libszpontinstall/src
ENGINE_OBJS := $(addprefix $(ENGINE_DIR)/install_,engine.o gpt.o gpt_io.o io.o ext2.o fat32.o \
                deploy.o recovery.o config.o boot.o repair.o reinstall.o fresh.o preview.o progress.o)

ifeq ($(INSTALLER_INTERRUPTION),1)
ifneq ($(PROFILE):$(notdir $(abspath $(BUILD_DIR))),cli:cli-interruption)
$(error INSTALLER_INTERRUPTION requires the dedicated cli-interruption build)
endif
$(ENGINE_DIR)/install_deploy.o: USER_CFLAGS += -DSZPONTINSTALL_TEST_INTERRUPTION
endif

# The top-level ISO rules provide a relative download target. Recursive
# userland builds consume the same file from a different working directory.
INSTALL_BIOS_SYS := $(if $(filter $(ROOT_DIR),$(CURDIR)),,$(ROOT_DIR)/)limine-bin/limine-bios.sys
$(ENGINE_DIR)/install_gpt.o $(ENGINE_DIR)/install_fat32.o: $(INSTALL_BIOS_SYS)
$(ENGINE_DIR)/install_fat32.o: USER_CFLAGS += -Wa,-I$(ROOT_DIR)

$(ENGINE_DIR)/%.o: $(FRAMEWORK_DIR)/libszpontinstall/src/%.c $(FRAMEWORK_DIR)/libszpontinstall/install.mk | $(INSTALL_HEADERS) $(ACCOUNT_HEADERS) $(SESSION_HEADERS)
	@mkdir -p $(@D)
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -isystem $(SYSROOT_DIR)/usr/include -MF $(@:.o=.d) -c $< -o $@

$(ENGINE): $(ENGINE_OBJS) $(ACCOUNTS_SO) | $(LIBC_SO) $(LIBM_SO)
	@echo "  [LD]  $@"
	@$(LD) -shared --hash-style=sysv -soname $(@F) -z defs $^ -L$(ROOTFS_DIR)/lib -lm -lc -o $@
	@chmod go-w $@

-include $(ENGINE_OBJS:.o=.d)

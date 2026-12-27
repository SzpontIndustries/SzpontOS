ACCOUNTS_SO := $(ROOTFS_DIR)/lib/libszpontaccounts.so
ACCOUNTS_DIR := $(BUILD_DIR)/userland/lib/libszpontaccounts
ACCOUNTS_OBJS := $(addprefix $(ACCOUNTS_DIR)/,account_store.o install_accounts.o account_edit.o)

$(ACCOUNTS_DIR)/%.o: $(ROOT_DIR)/userland/lib/libszpontaccounts/%.c $(FRAMEWORK_DIR)/libszpontaccounts/accounts.mk | $(ACCOUNT_HEADERS)
	@mkdir -p $(@D)
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -MP -MF $(@:.o=.d) -isystem $(SYSROOT_DIR)/usr/include -c $< -o $@

$(ACCOUNTS_SO): $(ACCOUNTS_OBJS) | $(LIBC_SO)
	@mkdir -p $(@D)
	@echo "  [LD]  $@"
	@$(LD) -shared --hash-style=sysv -soname $(@F) -z defs $^ -L$(ROOTFS_DIR)/lib -lc -o $@
	@chmod go-w $@

-include $(ACCOUNTS_OBJS:.o=.d)

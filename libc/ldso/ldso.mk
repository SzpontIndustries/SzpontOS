LDSO_OBJ := $(BUILD_DIR)/libc/ldso
LDSO_DIR := $(ROOT_DIR)/libc/ldso

$(LDSO_OBJ)/%.o: $(LDSO_DIR)/%.asm
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

$(LDSO_OBJ)/loader.o: $(LDSO_DIR)/loader.c $(LDSO_DIR)/cache.h $(LDSO_DIR)/ldso.mk $(ROOT_DIR)/config.mk
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -fno-builtin -fvisibility=hidden -c $< -o $@

# Recursive clients also consume loader.d generated at the repository root.
vpath libc/% $(ROOT_DIR)
-include $(LDSO_OBJ)/loader.d

$(ROOTFS_DIR)$(LDSO_PATH): $(LDSO_OBJ)/entry.o $(LDSO_OBJ)/memory.o $(LDSO_OBJ)/loader.o
	@mkdir -p $(@D)
	$(LD) -shared -Bsymbolic -z defs -z now -z relro -z noexecstack -e _start -o $@ $^
	@chmod 755 $@

$(SYSROOT_DIR)$(LDSO_PATH): $(ROOTFS_DIR)$(LDSO_PATH)
	@mkdir -p $(@D)
	@cp -f $< $@

.PHONY: ldso
ldso: $(SYSROOT_DIR)$(LDSO_PATH)

$(LDSO_OBJ)/host-ldconfig: $(ROOT_DIR)/userland/bin/ldconfig.c $(LDSO_DIR)/cache.h \
                           $(ROOT_DIR)/libc/include/elf.h $(LDSO_DIR)/ldso.mk $(ROOT_DIR)/config.mk
	@mkdir -p $(@D)
	$(HOSTCC) -O2 -DBUILD_ROOTFS_CACHE $< -o $@

GENERATE_LD_CACHE = cd "$(ROOTFS_DIR)" && "$(LDSO_OBJ)/host-ldconfig"

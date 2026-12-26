LDSO_PATH := /lib/ld-szpontos-x86-64.so.1
LDSO_OBJ := $(BUILD_DIR)/userland/ldso
LDSO_DIR := $(ROOT_DIR)/userland/ldso

$(LDSO_OBJ)/entry.o: $(LDSO_DIR)/entry.asm
	@mkdir -p $(@D)
	$(NASM) -f elf64 $< -o $@

$(LDSO_OBJ)/loader.o: $(LDSO_DIR)/loader.c $(LDSO_DIR)/cache.h $(LDSO_DIR)/ldso.mk $(ROOT_DIR)/config.mk
	@mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -fno-builtin -fvisibility=hidden -c $< -o $@

-include $(LDSO_OBJ)/loader.d

$(ROOTFS_DIR)$(LDSO_PATH): $(LDSO_OBJ)/entry.o $(LDSO_OBJ)/loader.o
	@mkdir -p $(@D)
	$(LD) -shared -Bsymbolic -z defs -z now -z relro -z noexecstack -e _start -o $@ $^
	@chmod 755 $@

$(SYSROOT_DIR)$(LDSO_PATH): $(ROOTFS_DIR)$(LDSO_PATH)
	@mkdir -p $(@D)
	@cp -f $< $@

.PHONY: ldso
ldso: $(SYSROOT_DIR)$(LDSO_PATH)

$(LDSO_OBJ)/host-ldconfig: $(ROOT_DIR)/userland/bin/ldconfig.c $(LDSO_DIR)/cache.h
	@mkdir -p $(@D)
	cc -O2 -DBUILD_ROOTFS_CACHE $< -o $@

GENERATE_LD_CACHE = cd "$(ROOTFS_DIR)" && "$(LDSO_OBJ)/host-ldconfig"

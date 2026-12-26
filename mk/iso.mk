# SzpontOS Bootable ISO & Initramfs Image Packaging Rules
# Included by root Makefile

.PHONY: limine initramfs disk iso

# ==============================================================================
# Download and prepare Limine bootloader
# ==============================================================================
limine-bin/limine-bios.sys:
	@if [ ! -d limine-bin ]; then \
		echo "  [GIT] Pobieranie Limine bootloader v8.x-binary..."; \
		git clone https://github.com/limine-bootloader/limine.git --branch=v8.x-binary --depth=1 limine-bin; \
	fi
	@if [ -d limine-bin ] && [ ! -f limine-bin/limine-bios.sys ]; then \
		$(MAKE) -C limine-bin; \
	fi

limine-bin/limine: limine-bin/limine-bios.sys $(wildcard limine-bin/limine.c)
	@$(MAKE) -C limine-bin limine CC=cc

limine-bin/BOOTX64.EFI: | limine-bin/limine-bios.sys
	@test -s $@ || { echo "Missing Limine UEFI loader: $@" >&2; exit 1; }

limine: limine-bin/limine-bios.sys limine-bin/limine limine-bin/BOOTX64.EFI

# ==============================================================================
# Build initramfs archive
# NOTE (single-shot fix): initramfs is the serialization point. It waits for
# the full `build` (sysroot -> third-party -> userland/modules -> kernel).
# USERLAND_STAMP already chains after THIRDPARTY_STAMP (see root Makefile), so
# listing stamps here is defense-in-depth for direct `make initramfs` calls.
# verify_rootfs.py MUST fail loudly (no `|| true`) - incomplete rootfs from
# a first pass must stop the build instead of producing a broken ISO that
# only succeeds on the 2nd `make`.
# ==============================================================================
SKELETON_FILES := $(shell find $(ROOTFS_SKELETON_DIR) -type f 2>/dev/null)
ARTWORK_FILES := $(wildcard $(ROOT_DIR)/artwork/*)
$(BUILD_DIR)/initramfs.tar: $(KERNEL_ELF) limine-bin/BOOTX64.EFI mk/iso.mk \
                           scripts/verify_rootfs.py scripts/make_initramfs.py scripts/rescue_archive.py
PACK_INITRAMFS = python3 scripts/make_initramfs.py "$(ROOTFS_DIR)" "$@" \
                 --kernel "$(KERNEL_ELF)" --efi limine-bin/BOOTX64.EFI
ifeq ($(PROFILE),cli)
CLI_BINS := cat chmod chown date df dmesg hostname ifconfig kill login ls mkdir mount poweroff ps reboot rm sleep sync touch umount uname
CLI_TESTS := blockcheck compattest corecheck epolltest eventfdtest eventpollcheck ext2writecheck homecheck inotifytest kqueuetest processcheck ptytest sharedcheck shmtest signalfdtest sysfstest threadtest timerfdtest tmpfstest unixtest
CLI_TARGETS := $(addprefix $(ROOTFS_DIR)/bin/,$(CLI_BINS)) $(addprefix $(ROOTFS_DIR)/usr/bin/,env head grep free killall rename sudo passwd useradd userdel groupadd id) \
               $(addprefix $(ROOTFS_DIR)/usr/tbin/,$(filter-out blockcheck,$(CLI_TESTS)))
.PHONY: cli-rootfs
cli-rootfs: ldso $(LDSO_OBJ)/host-ldconfig
	@$(MAKE) -j$(JOBS) -C libc sysroot
	@$(MAKE) -j$(JOBS) xkeyboard-config
	@$(MAKE) -C userland sh init szpontinstall
	@$(MAKE) -j$(JOBS) -C userland/bin $(CLI_TARGETS) $(ROOTFS_DIR)/sbin/ldconfig
	@$(GENERATE_LD_CACHE)
	@awk '$$1 == "serial" && $$4 == "onifdesktop" { $$4 = "on" } { print }' \
		$(ROOTFS_SKELETON_DIR)/etc/ttys > $(ROOTFS_DIR)/etc/ttys

$(BUILD_DIR)/initramfs.tar: cli-rootfs
	@$(PACK_INITRAMFS) --cli $(CLI_TESTS)
else
$(BUILD_DIR)/initramfs.tar: $(USERLAND_STAMP) $(ROOTFS_DIR)/etc/ld.so.cache $(MODULES_STAMP) $(THIRDPARTY_STAMP) $(SKELETON_FILES) $(ARTWORK_FILES) | build $(ROOTFS_DIR)
	@mkdir -p $(BUILD_DIR)
	@mkdir -p $(ROOTFS_DIR)/bin $(ROOTFS_DIR)/sbin $(ROOTFS_DIR)/lib \
		$(ROOTFS_DIR)/usr/bin $(ROOTFS_DIR)/usr/sbin $(ROOTFS_DIR)/usr/lib $(ROOTFS_DIR)/usr/tbin \
		$(ROOTFS_DIR)/dev $(ROOTFS_DIR)/etc $(ROOTFS_DIR)/etc/xdg $(ROOTFS_DIR)/etc/X11/app-defaults \
		$(ROOTFS_DIR)/proc $(ROOTFS_DIR)/sys $(ROOTFS_DIR)/mnt \
		$(ROOTFS_DIR)/tmp $(ROOTFS_DIR)/tmp/.X11-unix \
		$(ROOTFS_DIR)/var $(ROOTFS_DIR)/var/log $(ROOTFS_DIR)/var/run $(ROOTFS_DIR)/var/empty $(ROOTFS_DIR)/var/lib/xkb \
		$(ROOTFS_DIR)/root $(ROOTFS_DIR)/root/.config \
		$(ROOTFS_DIR)/root/Desktop $(ROOTFS_DIR)/root/Documents $(ROOTFS_DIR)/root/Downloads \
		$(ROOTFS_DIR)/root/Music $(ROOTFS_DIR)/root/Pictures $(ROOTFS_DIR)/root/Videos \
		$(ROOTFS_DIR)/home $(ROOTFS_DIR)/home/szpont $(ROOTFS_DIR)/home/szpont/.config \
		$(ROOTFS_DIR)/home/szpont/Desktop $(ROOTFS_DIR)/home/szpont/Documents $(ROOTFS_DIR)/home/szpont/Downloads \
		$(ROOTFS_DIR)/home/szpont/Music $(ROOTFS_DIR)/home/szpont/Pictures $(ROOTFS_DIR)/home/szpont/Videos \
		$(ROOTFS_DIR)/home/user \
		$(ROOTFS_DIR)/home/user/Desktop $(ROOTFS_DIR)/home/user/Documents $(ROOTFS_DIR)/home/user/Downloads \
		$(ROOTFS_DIR)/home/user/Music $(ROOTFS_DIR)/home/user/Pictures $(ROOTFS_DIR)/home/user/Videos \
		$(ROOTFS_DIR)/usr/share $(ROOTFS_DIR)/usr/share/artwork $(ROOTFS_DIR)/usr/share/applications $(ROOTFS_DIR)/usr/share/X11/app-defaults $(ROOTFS_DIR)/usr/lib/X11/app-defaults
	@chmod 1777 $(ROOTFS_DIR)/tmp $(ROOTFS_DIR)/tmp/.X11-unix 2>/dev/null || true
	@chmod 755 $(ROOTFS_DIR)/var/empty 2>/dev/null || true
	@if [ -d $(ROOTFS_SKELETON_DIR) ]; then cp -a $(ROOTFS_SKELETON_DIR)/. $(ROOTFS_DIR)/ 2>/dev/null || true; fi
	@rm -f $(ROOTFS_DIR)/etc/rc.d/06_compatsmoke
	@for name in $(notdir $(USER_TEST_PROGS)); do rm -f "$(ROOTFS_DIR)/bin/$$name" "$(ROOTFS_DIR)/usr/bin/$$name"; done
	@if [ -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm ]; then \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/share/X11/app-defaults/XTerm; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/share/X11/app-defaults/XTerm-color; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/lib/X11/app-defaults/XTerm; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/lib/X11/app-defaults/XTerm-color; \
	fi
	@if [ -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/SzponTerm ]; then \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/SzponTerm $(ROOTFS_DIR)/usr/share/X11/app-defaults/SzponTerm; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/SzponTerm $(ROOTFS_DIR)/usr/share/X11/app-defaults/SzponTerm-color; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/SzponTerm $(ROOTFS_DIR)/usr/lib/X11/app-defaults/SzponTerm; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/SzponTerm $(ROOTFS_DIR)/usr/lib/X11/app-defaults/SzponTerm-color; \
	fi
	@if [ -f $(BUILD_DIR)/third_party/libX11/nls/C/XLC_LOCALE ]; then \
		mkdir -p $(ROOTFS_DIR)/usr/share/X11/locale/C; \
		cp -f $(BUILD_DIR)/third_party/libX11/nls/C/XLC_LOCALE $(ROOTFS_DIR)/usr/share/X11/locale/C/; \
		cp -f $(BUILD_DIR)/third_party/libX11/nls/locale.dir $(ROOTFS_DIR)/usr/share/X11/locale/; \
		cp -f $(BUILD_DIR)/third_party/libX11/nls/locale.alias $(ROOTFS_DIR)/usr/share/X11/locale/; \
	fi
	@mkdir -p $(ROOTFS_DIR)/usr/share/artwork
	@if [ -d artwork ]; then cp -r artwork/* $(ROOTFS_DIR)/usr/share/artwork/ 2>/dev/null || true; fi
	@if [ -f artwork/szpont-detected.jpg ]; then cp artwork/szpont-detected.jpg $(ROOTFS_DIR)/usr/share/artwork/szpont-detected.png 2>/dev/null || true; fi
	@rm -f $(ROOTFS_DIR)/lib/*.a $(ROOTFS_DIR)/usr/lib/*.a
	# Desktop libraries may inherit group write access from the host umask.
	@find $(ROOTFS_DIR)/usr/lib -type f -name '*.so*' -exec chmod go-w {} +
	@$(PACK_INITRAMFS) --tests $(notdir $(USER_TEST_PROGS))
endif

initramfs: $(BUILD_DIR)/initramfs.tar

# ==============================================================================
# Generate ext2 Disk Image
# ==============================================================================
$(DISK_IMAGE): scripts/make_ext2_disk.py scripts/disk_test.py $(SKELETON_FILES)
	@mkdir -p $(BUILD_DIR)
	@echo "  [EXT2] Generowanie obrazu dysku ext2 $(DISK_IMAGE)..."
	@python3 scripts/make_ext2_disk.py --replace-template $(DISK_IMAGE)

disk: $(DISK_IMAGE)

# ==============================================================================
# Build bootable ISO
# NOTE (single-shot fix): ISO strictly depends on `build` first, so even
# `make -j` cannot run xorriso/limine packaging concurrently with rootfs
# population. `iso` is a convenience alias only.
# ==============================================================================
ifneq ($(PROFILE),cli)
$(ISO_IMAGE): | build
endif
$(ISO_IMAGE): $(KERNEL_ELF) $(BUILD_DIR)/initramfs.tar limine.conf limine-bin/limine-bios.sys limine-bin/limine limine-bin/BOOTX64.EFI
	@echo "  [ISO] Tworzenie obrazu rozruchowego $(ISO_IMAGE)..."
	@rm -rf $(ISO_DIR)
	@mkdir -p $(ISO_DIR)/boot $(ISO_DIR)/boot/limine $(ISO_DIR)/EFI/BOOT
	@cp $(KERNEL_ELF) $(ISO_DIR)/boot/$(OS_NAME)-kernel
	@cp $(BUILD_DIR)/initramfs.tar $(ISO_DIR)/boot/initramfs.tar
	@cp limine.conf $(ISO_DIR)/boot/limine/limine.conf
	@cp limine-bin/limine-bios.sys $(ISO_DIR)/boot/limine/
	@cp limine-bin/limine-bios-cd.bin $(ISO_DIR)/boot/limine/
	@cp limine-bin/limine-uefi-cd.bin $(ISO_DIR)/boot/limine/
	@cp limine-bin/BOOTX64.EFI $(ISO_DIR)/EFI/BOOT/
	@cp limine-bin/BOOTIA32.EFI $(ISO_DIR)/EFI/BOOT/ 2>/dev/null || true
	@$(XORRISO) -as mkisofs -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(ISO_DIR) -o $(ISO_IMAGE) >/dev/null 2>&1
	@./limine-bin/limine bios-install $(ISO_IMAGE)
	@echo "  [OK]  Obraz ISO gotowy: $(ISO_IMAGE)"

iso: $(ISO_IMAGE)

# UEFI installation images are created once. Rebuild under a new IMAGE path
# when testing a changed rootfs; never replace an image that may contain data.
SYSTEM_IMAGE ?= $(BUILD_DIR)/$(OS_NAME)-uefi.img
SYSTEM_ROOT_MIB ?= 8192
SYSTEM_ESP_MIB ?= 512
SYSTEM_HOME_MIB ?= 0
.PHONY: system-image
system-image: $(KERNEL_ELF) $(BUILD_DIR)/initramfs.tar limine
	@python3 scripts/make_system_disk.py "$(SYSTEM_IMAGE)" --rootfs "$(ROOTFS_DIR)" \
		--kernel "$(KERNEL_ELF)" --limine "$(ROOT_DIR)/limine-bin" \
		--profile $(if $(filter cli,$(PROFILE)),cli,desktop) \
		--root-mib $(SYSTEM_ROOT_MIB) --esp-mib $(SYSTEM_ESP_MIB) --home-mib $(SYSTEM_HOME_MIB)

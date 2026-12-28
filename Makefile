# SzpontOS Top-Level Orchestration Makefile
# Multi-platform build system supporting macOS & Linux with GCC / Clang

ROOT_DIR := $(abspath .)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/libc/ldso/ldso.mk
include $(ROOT_DIR)/mk/third_party.mk
include $(ROOT_DIR)/mk/iso.mk
include $(ROOT_DIR)/mk/qemu.mk

# ==============================================================================
# Phony Targets
# ==============================================================================
.PHONY: all build toolchain-info kernel libc libdrm userland modules sysroot \
        third-party clean distclean compile_commands.json compile-commands bear

# Default target: build bootable ISO image.
# NOTE (single-shot fix): ISO strictly depends on `build` so even `make -j`
# cannot run ISO packaging concurrently with rootfs population. Previously
# `all: build $(ISO_IMAGE)` raced initramfs/xorriso against userland/third-party.
all: $(ISO_IMAGE)

# Display detected toolchain information
toolchain-info:
	@echo "  [TOOLCHAIN] CC:    $(CC) ($(TOOLCHAIN_TYPE))"
	@echo "  [TOOLCHAIN] LD:    $(LD)"
	@echo "  [TOOLCHAIN] AR:    $(AR)"
	@echo "  [TOOLCHAIN] ASM:   $(NASM)"
	@echo "  [TOOLCHAIN] ISO:   $(XORRISO)"
	@echo "  [TOOLCHAIN] CORES: $(NPROC) (Parallel Jobs: $(JOBS))"
	@echo "  [TOOLCHAIN] MODE:  top-level serial orchestration, leaves -j$(JOBS)"

# Build all core components - SERIAL PHASES (single-shot fix):
#   phase1: sysroot (libc headers/libs)
#   phase2: third-party libs (needs sysroot)
#   phase3: userland + modules (need third-party .so set)
#   kernel builds independently in parallel (no sysroot dependency) but
#   `build` still waits for it. Order is enforced via inter-stamp deps below,
#   not via flat prerequisite list.
build: toolchain-info $(SYSROOT_STAMP) $(THIRDPARTY_STAMP) $(USERLAND_STAMP) $(ROOTFS_DIR)/etc/ld.so.cache $(MODULES_STAMP) $(KERNEL_ELF)

KERNEL_SRCS := $(shell find $(ROOT_DIR)/kernel/src $(ROOT_DIR)/kernel/include $(ROOT_DIR)/kernel/arch -type f 2>/dev/null)
LIBC_SRCS   := $(shell find $(ROOT_DIR)/libc/src $(ROOT_DIR)/libc/include $(ROOT_DIR)/kernel/include/uapi -type f 2>/dev/null)

# Subsystem delegates
# NOTE: kernel is independent of sysroot (freestanding, -nostdlib) so it may
# build in parallel with sysroot/third-party. All other phases are chained.
$(KERNEL_ELF): $(KERNEL_SRCS) $(ROOT_DIR)/kernel/linker.ld $(ROOT_DIR)/kernel/Makefile
	@$(MAKE) -j$(JOBS) -C $(ROOT_DIR)/kernel

kernel: $(KERNEL_ELF)

# Single-shot fix: LIBC_SO is produced as part of sysroot population
# (libc/Makefile builds LIBC_SO then copies to sysroot). Previously two
# concurrent recipes (`libc` + `sysroot`) raced on the same
# BUILD/libc/*.o files. Now LIBC_SO is just an alias ordered after sysroot.
$(LIBC_SO) $(LIBM_SO) $(LIBC_A) $(LIBM_A) $(LIBDL_A) $(CRT0_O) $(CRTI_O) $(CRTN_O): | $(SYSROOT_STAMP)
	@test -f $@ || { echo "  [ERR] $@ missing after sysroot build"; exit 1; }

libc: $(SYSROOT_STAMP) ldso

$(SYSROOT_STAMP): $(LIBC_SRCS) $(SYSROOT_TP_SRCS) $(ROOT_DIR)/libc/Makefile $(ROOT_DIR)/config.mk | submodules-check
	@$(MAKE) -j$(JOBS) -C $(ROOT_DIR)/libc sysroot

sysroot: $(SYSROOT_STAMP) ldso $(SDK_HEADERS) $(SDK_LIBS) $(UI_LIBS) $(TERMINAL_LIBS)

libdrm: $(ROOTFS_DIR)/usr/lib/libdrm.so

libgbm: $(ROOTFS_DIR)/usr/lib/libgbm.so

MODULES_SRCS := $(shell find $(ROOT_DIR)/modules -type f 2>/dev/null)
# Single owner of MODULES_STAMP is top-level (modules/Makefile must NOT touch
# it - see modules/Makefile). Normal dep on SYSROOT (not order-only) so
# sysroot header changes correctly trigger module rebuilds.
$(MODULES_STAMP): $(MODULES_SRCS) $(SYSROOT_STAMP) $(ROOT_DIR)/modules/Makefile $(ROOT_DIR)/config.mk
	@$(MAKE) -j$(JOBS) -C $(ROOT_DIR)/modules
	@mkdir -p $(dir $@) && touch $@

modules: $(MODULES_STAMP)

USERLAND_SRCS := $(shell find $(ROOT_DIR)/userland -path $(ROOT_DIR)/userland/test -prune -o -type f -print)
USERLAND_TOOLS_STAMP := $(BUILD_DIR)/userland/.tools-built
$(USERLAND_TOOLS_STAMP): third_party/xdg-user-dirs/src/xdg-user-dir-lookup.c \
    third_party/xdg-user-dirs/src/xdg-user-dir-lookup.h third_party/xdg-utils/configure.ac \
    third_party/xdg-utils/scripts/xdg-utils-common.in third_party/xdg-utils/scripts/xdg-realpath.in \
    third_party/xdg-utils/scripts/desc/xdg-realpath.xml
XDG_CLIENTS := $(addprefix $(ROOTFS_DIR)/usr/bin/,xdg-open xdg-mime xdg-user-dir xdg-user-dirs-update xdg-realpath)
ifneq ($(filter-out $(wildcard $(XDG_CLIENTS)),$(XDG_CLIENTS)),)
.PHONY: missing-xdg-clients
$(USERLAND_TOOLS_STAMP): missing-xdg-clients
endif
USER_TEST_SRCS := $(wildcard $(ROOT_DIR)/userland/test/*)
.PHONY: missing-user-tests
ifneq ($(filter-out $(wildcard $(TEST_PROGS)),$(TEST_PROGS)),)
$(USERLAND_STAMP): missing-user-tests
endif
# Single owner of USERLAND_STAMP is top-level (userland/Makefile must NOT touch
# it). Chained AFTER third-party so X11/mesa/openssl headers + .so files exist
# before any userland compile starts. This was the main "repeat make" cause.
$(USERLAND_TOOLS_STAMP): $(USERLAND_SRCS) $(THIRDPARTY_STAMP) $(SDK_HEADERS) $(SDK_LIBS) $(ROOT_DIR)/config.mk $(SYSROOT_DIR)$(LDSO_PATH)
	@$(MAKE) -j$(JOBS) -C $(ROOT_DIR)/userland tools
	@mkdir -p $(dir $@) && touch $@

$(USERLAND_STAMP): $(USERLAND_TOOLS_STAMP) $(USER_TEST_SRCS)
	@$(MAKE) -j$(JOBS) -C $(ROOT_DIR)/userland/test
	@mkdir -p $(dir $@) && touch $@

$(ROOTFS_DIR)/etc/ld.so.cache: $(USERLAND_STAMP) $(LDSO_OBJ)/host-ldconfig
	@mkdir -p $(@D)
	@$(GENERATE_LD_CACHE)

userland: $(USERLAND_STAMP) $(ROOTFS_DIR)/etc/ld.so.cache

third-party: $(THIRDPARTY_STAMP)

# Keep the diagnostic sysroot and binaries separate from the desktop build.
.PHONY: iso-cli check-kernel check-host check-partitions check-processes check-events system-image-cli check-uefi
iso-cli: limine
	@$(MAKE) PROFILE=cli BUILD_DIR=$(abspath $(BUILD_DIR))/cli iso

check-host:
	@python3 scripts/test_kernel_profiles.py
	@python3 scripts/test_installer_payload.py
	@python3 scripts/test_uefi_tools.py
	@python3 scripts/test_disk_images.py
	@python3 scripts/test_core_regressions.py

.PHONY: check-uefi-tools
UEFI_TOOLS_PROFILE ?= all
check-uefi-tools:
	@python3 scripts/uefi_tools.py --profile "$(UEFI_TOOLS_PROFILE)"

.PHONY: check-ext2
check-ext2: iso-cli
	@python3 scripts/test_kernel.py $(BUILD_DIR)/cli/$(OS_NAME).iso --ext2-only

check-kernel: check-host iso-cli
	@python3 scripts/test_kernel.py $(BUILD_DIR)/cli/$(OS_NAME).iso
	@python3 scripts/test_partitions.py $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-vmm-smp
check-vmm-smp:
	@python3 scripts/test_vmm_smp.py

.PHONY: check-szpontedit-host
check-szpontedit-host:
	@set -eu; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
		c++ -std=c++17 -Wall -Wextra -Iuserland/lib/libszpontui/include \
		-Iuserland/szpontedit -Iuserland/szpontdesktop/include -ffunction-sections -fdata-sections scripts/tests/szpontedit_save.cpp \
		-Wl,--gc-sections,--wrap=openat,--wrap=write,--wrap=close,--wrap=fsync,--wrap=fstat,--wrap=fchmod,--wrap=rename -o "$$tmp/test"; \
		(cd "$$tmp" && ./test)

.PHONY: check-rename-fsync-host
check-rename-fsync-host:
	@set -eu; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
		cc -std=c17 -Wall -Wextra -D_GNU_SOURCE -Dmain=rename_program_main -c userland/bin/rename.c -o "$$tmp/rename.o"; \
		cc -std=c17 -Wall -Wextra -D_GNU_SOURCE -c scripts/tests/rename_fsync.c -o "$$tmp/test.o"; \
		cc "$$tmp/rename.o" "$$tmp/test.o" -Wl,--wrap=fsync,--wrap=rename -o "$$tmp/test"; \
		"$$tmp/test"

.PHONY: check-homecheck-host check-partitions-host check-installer-m3-host
check-homecheck-host:
	@set -eu; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
		cc -std=c17 -Wall -Wextra -D_GNU_SOURCE -Dmain=homecheck_main -DHOME='"."' -c userland/test/homecheck.c -o "$$tmp/homecheck.o"; \
		cc -std=c17 -Wall -Wextra -D_GNU_SOURCE -c scripts/tests/homecheck_host.c -o "$$tmp/test.o"; \
		cc "$$tmp/homecheck.o" "$$tmp/test.o" -Wl,--wrap=setuid,--wrap=setgid,--wrap=getuid,--wrap=geteuid,--wrap=getgid,--wrap=getegid,--wrap=fchown,--wrap=fstat,--wrap=statfs -o "$$tmp/test"; \
		( cd "$$tmp" && ./test utf8-crash )

.PHONY: check-installer-cli-ext2-host
check-installer-cli-ext2-host:
	@python3 scripts/test_disk_images.py CliExt2Tests

check-installer-m3-host: check-rename-fsync-host check-homecheck-host check-installer-cli-ext2-host
	@python3 scripts/test_installer_m3.py

check-partitions-host:
	@python3 scripts/uefi_tools.py --profile partitions-host
	@python3 scripts/test_disk_timeouts.py
	@python3 scripts/test_installer_m3.py
	@python3 scripts/test_installer_verify.py
	@python3 scripts/test_partitions.py --host-only

check-partitions: iso-cli
	@python3 scripts/test_partitions.py $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-docs
check-installer-docs:
	@python3 scripts/test_installer_docs.py

.PHONY: check-installer-incremental
check-installer-incremental:
	@python3 scripts/test_installer_incremental.py

.PHONY: check-installer-desktop-payload
check-installer-desktop-payload: $(BUILD_DIR)/initramfs.tar
	@python3 scripts/test_installer_desktop_payload.py "$<"

.PHONY: check-installer-prepare
check-installer-prepare: iso-cli
	@python3 scripts/test_partitions.py --prepare-only $(BUILD_DIR)/cli/$(OS_NAME).iso

check-processes: iso-cli
	@python3 scripts/test_processes.py $(BUILD_DIR)/cli/$(OS_NAME).iso

check-events: iso-cli
	@python3 scripts/test_events.py $(BUILD_DIR)/cli/$(OS_NAME).iso

system-image-cli: limine
	@$(MAKE) PROFILE=cli BUILD_DIR=$(abspath $(BUILD_DIR))/cli system-image

check-uefi: iso-cli
	@python3 scripts/test_uefi.py $(BUILD_DIR)/cli

.PHONY: check-uefi-shutdown-recovery
check-uefi-shutdown-recovery: iso-cli
	@python3 scripts/test_uefi.py --shutdown-recovery $(BUILD_DIR)/cli

.PHONY: check-installer-preflight
check-installer-preflight: iso-cli
	@python3 scripts/test_installer_uefi.py --preflight $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-uefi
check-installer-uefi: iso-cli
	@python3 scripts/test_installer_uefi.py $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-cli-from-desktop
check-installer-cli-from-desktop: iso
	@python3 scripts/test_installer_uefi.py --cli-from-desktop "$(ISO_IMAGE)"

.PHONY: check-installer-desktop-uefi check-installer-desktop-three-boots
check-installer-desktop-three-boots: check-installer-desktop-uefi

check-installer-desktop-uefi: iso
	@python3 scripts/test_installer_uefi.py --desktop "$(ISO_IMAGE)"

.PHONY: check-installer-desktop-boot
check-installer-desktop-boot: iso
	@python3 scripts/test_installer_uefi.py --desktop-boot "$(ISO_IMAGE)"

.PHONY: check-installer-gui-uefi
check-installer-gui-uefi: iso
	@python3 scripts/test_installer_uefi.py --gui "$(ISO_IMAGE)"

.PHONY: check-installer-power-loss
check-installer-power-loss: iso-cli
	@python3 scripts/test_installer_uefi.py --power-loss $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-power-loss-fsync
check-installer-power-loss-fsync: iso-cli
	@python3 scripts/test_installer_uefi.py --power-loss-fsync $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-verify-content
check-installer-verify-content: iso-cli
	@python3 scripts/test_installer_uefi.py --verify-content $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-verify-esp
check-installer-verify-esp: iso-cli
	@python3 scripts/test_installer_uefi.py --verify-esp $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-verify-all
check-installer-verify-all: iso-cli
	@python3 scripts/test_installer_uefi.py --verify-all $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-commit-rescue
check-installer-commit-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --commit-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-fstab-rescue
check-installer-fstab-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --fstab-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-metadata-rescue
check-installer-metadata-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --metadata-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-library-rescue
check-installer-library-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --library-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-duplicate-root-inspection
check-installer-duplicate-root-inspection: iso-cli
	@python3 scripts/test_installer_uefi.py --duplicate-root-inspection $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-duplicate-root-rescue
check-installer-duplicate-root-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --duplicate-root-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-incomplete-inventory-install
check-installer-incomplete-inventory-install: iso-cli
	@python3 scripts/test_installer_uefi.py --incomplete-inventory-install $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: check-installer-incomplete-inventory-rescue
check-installer-incomplete-inventory-rescue: iso-cli
	@python3 scripts/test_installer_uefi.py --incomplete-inventory-rescue $(BUILD_DIR)/cli/$(OS_NAME).iso

.PHONY: iso-cli-interruption check-installer-interruption check-installer-m3
iso-cli-interruption: limine
	@$(MAKE) PROFILE=cli BUILD_DIR=$(abspath $(BUILD_DIR))/cli-interruption INSTALLER_INTERRUPTION=1 iso

check-installer-interruption: iso-cli-interruption
	@python3 scripts/test_installer_uefi.py --interruption $(BUILD_DIR)/cli-interruption/$(OS_NAME).iso

check-installer-m3: iso-cli
	@$(MAKE) iso-cli-interruption
	@python3 scripts/test_installer_uefi.py $(BUILD_DIR)/cli/$(OS_NAME).iso --m3 $(BUILD_DIR)/cli-interruption/$(OS_NAME).iso

.PHONY: check-installer-failures
check-installer-failures: iso-cli
	@python3 scripts/test_installer_uefi.py --failures $(BUILD_DIR)/cli/$(OS_NAME).iso

# ==============================================================================
# Development Tooling & Compilation Database (clangd / IDE IntelliSense)
# NOTE (single-shot fix): the DB is generated STATICALLY by
# scripts/generate_compile_commands.py (flag sets mirror config.mk + component
# makefiles, incl. C++). The old `bear -- $(MAKE) clean all` approach is gone:
# it forced a full rebuild, captured host-tool noise (makestrs, autotools
# probes, meson try-compiles) and ccache-wrapped compiler paths, and deleted
# the DB first - so any failed run left the linter with nothing.
# ==============================================================================
compile_commands.json compile-commands bear:
	@echo "  [CLANGD-DB] Generowanie compile_commands.json (statycznie, bez przebudowy)..."
	@python3 $(ROOT_DIR)/scripts/generate_compile_commands.py
	@python3 -c "import json,sys; db=json.load(open('compile_commands.json')); assert isinstance(db,list) and db, 'pusta baza'; print('  [OK]   compile_commands.json: %d wpisow, JSON poprawny.' % len(db))"

# ==============================================================================
# Cleanup Rules
# ==============================================================================
clean:
	@echo "  [CLEAN] Czyszczenie katalogu build..."
	@rm -rf $(BUILD_DIR)

distclean: clean
	@echo "  [CLEAN] Usuwanie pobranych binariów Limine i bazy kompilacji..."
	@rm -rf limine-bin compile_commands.json

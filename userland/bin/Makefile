# SzpontOS Userland Core Utilities & Applications Makefile
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/libc/ldso/ldso.mk

# Essential Rescue / Single-User Boot Binaries (/bin)
BIN_PROGS := \
    $(ROOTFS_DIR)/bin/cat \
    $(ROOTFS_DIR)/bin/chmod \
    $(ROOTFS_DIR)/bin/chown \
    $(ROOTFS_DIR)/bin/cp \
    $(ROOTFS_DIR)/bin/date \
    $(ROOTFS_DIR)/bin/df \
    $(ROOTFS_DIR)/bin/dmesg \
    $(ROOTFS_DIR)/bin/hostname \
    $(ROOTFS_DIR)/bin/ifconfig \
    $(ROOTFS_DIR)/bin/insmod \
    $(ROOTFS_DIR)/bin/kill \
    $(ROOTFS_DIR)/bin/login \
    $(ROOTFS_DIR)/bin/ls \
    $(ROOTFS_DIR)/bin/lsmod \
    $(ROOTFS_DIR)/bin/mkdir \
    $(ROOTFS_DIR)/bin/modinfo \
    $(ROOTFS_DIR)/bin/mount \
    $(ROOTFS_DIR)/bin/mv \
    $(ROOTFS_DIR)/bin/ping \
    $(ROOTFS_DIR)/bin/poweroff \
    $(ROOTFS_DIR)/bin/ps \
    $(ROOTFS_DIR)/bin/reboot \
    $(ROOTFS_DIR)/bin/rm \
    $(ROOTFS_DIR)/bin/rmmod \
    $(ROOTFS_DIR)/bin/shutdown \
    $(ROOTFS_DIR)/bin/sleep \
    $(ROOTFS_DIR)/bin/stty \
    $(ROOTFS_DIR)/bin/su \
    $(ROOTFS_DIR)/bin/sync \
    $(ROOTFS_DIR)/bin/sysctl \
    $(ROOTFS_DIR)/bin/touch \
    $(ROOTFS_DIR)/bin/uname \
    $(ROOTFS_DIR)/bin/umount

# Extended User Applications, Tools, Network & Graphical Desktop (/usr/bin)
USR_BIN_PROGS := \
    $(ROOTFS_DIR)/usr/bin/clear \
    $(ROOTFS_DIR)/usr/bin/clock \
    $(ROOTFS_DIR)/usr/bin/cmp \
    $(ROOTFS_DIR)/usr/bin/diff \
    $(ROOTFS_DIR)/usr/bin/donut \
    $(ROOTFS_DIR)/usr/bin/du \
    $(ROOTFS_DIR)/usr/bin/env \
    $(ROOTFS_DIR)/usr/bin/find \
    $(ROOTFS_DIR)/usr/bin/free \
    $(ROOTFS_DIR)/usr/bin/grep \
    $(ROOTFS_DIR)/usr/bin/groupadd \
    $(ROOTFS_DIR)/usr/bin/head \
    $(ROOTFS_DIR)/usr/bin/host \
    $(ROOTFS_DIR)/usr/bin/httpd \
    $(ROOTFS_DIR)/usr/bin/httpget \
    $(ROOTFS_DIR)/usr/bin/id \
    $(ROOTFS_DIR)/usr/bin/killall \
    $(ROOTFS_DIR)/usr/bin/ln \
    $(ROOTFS_DIR)/usr/bin/lspci \
    $(ROOTFS_DIR)/usr/bin/lsusb \
    $(ROOTFS_DIR)/usr/bin/makaljer \
    $(ROOTFS_DIR)/usr/bin/more \
    $(ROOTFS_DIR)/usr/bin/nc \
    $(ROOTFS_DIR)/usr/bin/passwd \
    $(ROOTFS_DIR)/usr/bin/readlink \
    $(ROOTFS_DIR)/usr/bin/rename \
    $(ROOTFS_DIR)/usr/bin/startx \
    $(ROOTFS_DIR)/usr/bin/sudo \
    $(ROOTFS_DIR)/usr/bin/szpontdetected \
    $(ROOTFS_DIR)/usr/bin/tail \
    $(ROOTFS_DIR)/usr/bin/tee \
    $(ROOTFS_DIR)/usr/bin/top \
    $(ROOTFS_DIR)/usr/bin/uptime \
    $(ROOTFS_DIR)/usr/bin/useradd \
    $(ROOTFS_DIR)/usr/bin/userdel \
    $(ROOTFS_DIR)/usr/bin/wc \
    $(ROOTFS_DIR)/usr/bin/whoami

.PHONY: all progs symlinks

# NOTE (single-shot fix #2): keep compiled objects. Without this, make treats
# build/userland/bin/*.o as intermediates (reachable only via chained pattern
# rules) and DELETES them after linking, so every touch of one .c recompiled
# AND relinked the whole directory on the next run.
.SECONDARY:

all: progs symlinks

# NOTE (single-shot fix): object rules below list $(BUILD_DIR)/userland/bin as
# an order-only prerequisite, but no rule created it - clean builds died with
# "No rule to make target `build/userland/bin'". Every other userland
# sub-makefile already has its equivalent mkdir rule.
$(BUILD_DIR)/userland/bin:
	@mkdir -p $@

progs: $(BIN_PROGS) $(USR_BIN_PROGS) $(ROOTFS_DIR)/sbin/ldconfig

$(ROOTFS_DIR)/sbin/ldconfig: $(BUILD_DIR)/userland/bin/ldconfig.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(LIBC_SO) $(SYSROOT_DIR)$(LDSO_PATH)
	@mkdir -p $(@D)
	$(CC) $(USER_LDFLAGS) $(CRT0_O) $< -L$(ROOTFS_DIR)/lib -lc -o $@

symlinks: $(BIN_PROGS) $(USR_BIN_PROGS)
	@mkdir -p $(ROOTFS_DIR)/usr/bin $(ROOTFS_DIR)/bin
	@ln -sf /usr/bin/killall $(ROOTFS_DIR)/bin/killall
	@ln -sf /bin/kill $(ROOTFS_DIR)/usr/bin/kill
	@ln -sf /usr/bin/sudo $(ROOTFS_DIR)/bin/sudo
	@ln -sf /bin/su $(ROOTFS_DIR)/usr/bin/su
	@ln -sf /usr/bin/env $(ROOTFS_DIR)/bin/env
	@ln -sf /usr/bin/startx $(ROOTFS_DIR)/bin/startx
	@ln -sf /usr/bin/szpontdesktop $(ROOTFS_DIR)/bin/szpontdesktop
	@ln -sf /usr/bin/makaljer $(ROOTFS_DIR)/bin/makaljer
	@ln -sf /usr/bin/szpontdetected $(ROOTFS_DIR)/bin/szpontdetected
	@chmod 4755 $(ROOTFS_DIR)/usr/bin/sudo $(ROOTFS_DIR)/usr/bin/passwd $(ROOTFS_DIR)/bin/su

ACCOUNT_TOOLS := $(addprefix $(ROOTFS_DIR)/usr/bin/,passwd useradd userdel groupadd)
include $(ROOT_DIR)/userland/lib/frameworks.mk
$(ACCOUNT_TOOLS): $(BUILD_DIR)/userland/bin/account_edit.o $(ACCOUNTS_SO)

# Compile standard utility objects
$(BUILD_DIR)/userland/bin/%.o: $(ROOT_DIR)/userland/bin/%.c | $(SDK_HEADERS) $(SYSROOT_STAMP) $(BUILD_DIR)/userland/bin
	@mkdir -p $(BUILD_DIR)/userland/bin
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -MD -MP -MF $(BUILD_DIR)/userland/bin/$*.d -isystem $(abspath $(SYSROOT_DIR))/usr/include -I$(abspath $(SYSROOT_DIR))/usr/include -c $< -o $@

$(ROOTFS_DIR)/bin $(ROOTFS_DIR)/usr/bin:
	@mkdir -p $@

# Link standard dynamic binaries in /bin
$(ROOTFS_DIR)/bin/cp $(ROOTFS_DIR)/bin/mv: $(BUILD_DIR)/userland/bin/file_transfer.o

$(ROOTFS_DIR)/bin/%: $(BUILD_DIR)/userland/bin/%.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/bin $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(ROOTFS_DIR)/bin
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $(filter $(BUILD_DIR)/userland/bin/%.o,$^) -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lm -lc -o $@
	@chmod +x $@

# Link standard dynamic binaries in /usr/bin
$(ROOTFS_DIR)/usr/bin/%: $(BUILD_DIR)/userland/bin/%.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $(filter-out $(CRT0_O) $(USER_LINK_DEPS),$^) -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lm -lc -o $@
	@chmod $(if $(filter passwd sudo,$(@F)),4755,755) $@

# Build donut
$(BUILD_DIR)/userland/bin/donut.o: $(ROOT_DIR)/userland/bin/donut.c | $(SYSROOT_STAMP) $(BUILD_DIR)/userland/bin
	@mkdir -p $(BUILD_DIR)/userland/bin
	@echo "  [CC-DYN] $<"
	@$(CC) $(USER_CFLAGS) -MMD -MP -MF $(BUILD_DIR)/userland/bin/donut.d -c $< -o $@

$(ROOTFS_DIR)/usr/bin/donut: $(BUILD_DIR)/userland/bin/donut.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-DYN] $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $< $(LIBM_SO) $(LIBC_SO) -o $@

# Native X11 Artwork Viewer (makaljer)
$(BUILD_DIR)/userland/bin/makaljer.o: $(ROOT_DIR)/userland/bin/makaljer.c | $(SYSROOT_STAMP) $(BUILD_DIR)/userland/bin
	@mkdir -p $(BUILD_DIR)/userland/bin
	@echo "  [CC-MAKALJER] $<"
	@$(CC) $(USER_CFLAGS) -MMD -MP -MF $(BUILD_DIR)/userland/bin/makaljer.d -isystem $(abspath $(SYSROOT_DIR))/usr/include -I$(abspath $(SYSROOT_DIR))/usr/include -I$(ROOT_DIR)/third_party/stb -c $< -o $@

$(ROOTFS_DIR)/usr/bin/makaljer: $(BUILD_DIR)/userland/bin/makaljer.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO) $(ROOTFS_DIR)/usr/lib/libX11.so $(ROOTFS_DIR)/usr/lib/libXext.so
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-MAKALJER] $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $< -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lXext -lX11 -lxcb -lXau -lXdmcp -lm -lc -o $@
	@chmod +x $@

# Native X11 Artwork Viewer (szpontdetected)
$(BUILD_DIR)/userland/bin/szpontdetected.o: $(ROOT_DIR)/userland/bin/szpontdetected.c | $(SYSROOT_STAMP) $(BUILD_DIR)/userland/bin
	@mkdir -p $(BUILD_DIR)/userland/bin
	@echo "  [CC-SZPONTDETECTED] $<"
	@$(CC) $(USER_CFLAGS) -MMD -MP -MF $(BUILD_DIR)/userland/bin/szpontdetected.d -isystem $(abspath $(SYSROOT_DIR))/usr/include -I$(abspath $(SYSROOT_DIR))/usr/include -I$(ROOT_DIR)/third_party/stb -c $< -o $@

$(ROOTFS_DIR)/usr/bin/szpontdetected: $(BUILD_DIR)/userland/bin/szpontdetected.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(LIBM_SO) $(ROOTFS_DIR)/usr/lib/libX11.so $(ROOTFS_DIR)/usr/lib/libXext.so
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-SZPONTDETECTED] $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $< -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lXext -lX11 -lxcb -lXau -lXdmcp -lm -lc -o $@
	@chmod +x $@

# X11 Session Launcher (startx)
# Mesa installs the EGL/GLES headers. Keep both DSOs optional at runtime.
$(BUILD_DIR)/userland/bin/startx.o: $(ROOT_DIR)/userland/bin/startx.c | $(SDK_HEADERS) $(SYSROOT_STAMP) $(BUILD_DIR)/userland/bin $(ROOTFS_DIR)/usr/lib/libxcb.so $(ROOTFS_DIR)/usr/lib/libdrm.so $(ROOTFS_DIR)/usr/lib/libEGL.so $(ROOTFS_DIR)/usr/lib/libGLESv2.so
	@mkdir -p $(BUILD_DIR)/userland/bin
	@echo "  [CC-STARTX] $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -isystem $(SYSROOT_DIR)/usr/include -MD -MP -MF $(BUILD_DIR)/userland/bin/startx.d -c $< -o $@

$(ROOTFS_DIR)/usr/bin/startx: $(BUILD_DIR)/userland/bin/startx.o $(CRT0_O) $(USER_LINK_DEPS) | $(SYSROOT_STAMP) $(ROOTFS_DIR)/usr/bin $(LIBC_SO) $(ROOTFS_DIR)/usr/lib/libxcb.so $(ROOTFS_DIR)/usr/lib/libXau.so $(ROOTFS_DIR)/usr/lib/libXdmcp.so
	@mkdir -p $(ROOTFS_DIR)/usr/bin
	@rm -f $@
	@echo "  [LD-STARTX] $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $< -L$(ROOTFS_DIR)/lib -L$(ROOTFS_DIR)/usr/lib -L$(abspath $(SYSROOT_DIR))/usr/lib -lxcb -lXau -lXdmcp -lc -o $@
	@chmod +x $@

-include $(wildcard $(BUILD_DIR)/userland/bin/*.d)

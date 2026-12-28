# SzpontOS Userland Master Makefile
ROOT_DIR ?= $(abspath ..)
include $(ROOT_DIR)/config.mk

APPS := szpontinstall szpontlogin szpontdesktop szponter szpontview szpontmon szponterm \
	szpontsettings szpontedit szpontcalc
TOOLS := lib init sh bin $(APPS) xserver
.PHONY: all userland skeleton tools apps test $(TOOLS)

all: userland

# NOTE (single-shot fix): USERLAND_STAMP owner is ONLY top-level Makefile.
# This sub-makefile builds components but never touches the stamp, avoiding
# double-touch races where top and sub-make both update the same file.
userland: tools test
tools: skeleton $(TOOLS)
apps: $(APPS)

skeleton:
	@mkdir -p $(ROOTFS_DIR)/bin $(ROOTFS_DIR)/sbin $(ROOTFS_DIR)/lib \
		$(ROOTFS_DIR)/usr/bin $(ROOTFS_DIR)/usr/sbin $(ROOTFS_DIR)/usr/lib $(ROOTFS_DIR)/usr/tbin \
		$(ROOTFS_DIR)/dev $(ROOTFS_DIR)/etc $(ROOTFS_DIR)/etc/X11/app-defaults \
		$(ROOTFS_DIR)/proc $(ROOTFS_DIR)/sys $(ROOTFS_DIR)/mnt \
		$(ROOTFS_DIR)/tmp $(ROOTFS_DIR)/tmp/.X11-unix \
		$(ROOTFS_DIR)/var $(ROOTFS_DIR)/var/log $(ROOTFS_DIR)/var/run $(ROOTFS_DIR)/var/empty $(ROOTFS_DIR)/var/lib/xkb \
		$(ROOTFS_DIR)/root $(ROOTFS_DIR)/home $(ROOTFS_DIR)/home/szpont \
		$(ROOTFS_DIR)/usr/share $(ROOTFS_DIR)/usr/share/artwork $(ROOTFS_DIR)/usr/share/X11/app-defaults $(ROOTFS_DIR)/usr/lib/X11/app-defaults
	@chmod 1777 $(ROOTFS_DIR)/tmp $(ROOTFS_DIR)/tmp/.X11-unix 2>/dev/null || true
	@chmod 755 $(ROOTFS_DIR)/var/empty 2>/dev/null || true
	@if [ -d $(ROOTFS_SKELETON_DIR) ]; then cp -a $(ROOTFS_SKELETON_DIR)/. $(ROOTFS_DIR)/ 2>/dev/null || true; fi
	@rm -f $(ROOTFS_DIR)/etc/rc.d/06_compatsmoke $(ROOTFS_DIR)/usr/bin/szpontinstall-preview
	@if [ -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm ]; then \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/share/X11/app-defaults/XTerm; \
		cp -f $(ROOTFS_SKELETON_DIR)/etc/X11/app-defaults/XTerm $(ROOTFS_DIR)/usr/lib/X11/app-defaults/XTerm; \
	fi

lib sh xserver: | skeleton
init bin test $(APPS): | lib

# The caller sets -j once for userland. Forcing it again in each child
# disables GNU make's jobserver and gives every directory its own job pool.
$(TOOLS) test:
	@$(MAKE) -C $(ROOT_DIR)/userland/$@

# SzpontOS QEMU Emulator Execution Rules
# Included by root Makefile

.PHONY: run run-virtio run-virgl run-ps2 run-usb run-stress run-cli run-installer run-installed debug

# NOTE (single-shot fix): $(ISO_IMAGE) already depends on `build`,
# so listing both would re-introduce the parallel race. Depend only on ISO.
# Run in graphical QEMU
run: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE)

# Run in graphical QEMU with Virtio-VGA
run-virtio: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --virtio

# Run in graphical QEMU with Virtio-GPU 3D Virgl Acceleration
run-virgl: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --virgl

# Run in graphical QEMU with Bare Metal PS/2 simulation
run-ps2: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --baremetal-ps2

# Run in graphical QEMU with Pure USB xHCI (UEFI Modern Bare Metal)
run-usb: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --baremetal-usb

# Run with realistic timing and instruction cycle stress test
run-stress: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --timing-stress

# Run in headless QEMU (terminal only)
run-cli: iso-cli
	@./scripts/run_qemu.sh $(BUILD_DIR)/cli/$(OS_NAME).iso --headless

# Persistent UEFI installation disk; the launcher creates it only once.
INSTALLER_DIR ?= installer-uefi
# Pass literal directory names through both Make and the recipe shell.
override export INSTALLER_DIR := $(value INSTALLER_DIR)
run-installer: iso-cli
	@python3 scripts/run_installer_qemu.py --iso "$(BUILD_DIR)/cli/$(OS_NAME).iso" -- "$$INSTALLER_DIR"

# Boot the disk made by run-installer without attaching an ISO.
run-installed:
	@python3 scripts/run_installer_qemu.py -- "$$INSTALLER_DIR"

.PHONY: check-persistent-cli
check-persistent-cli: iso-cli
	@python3 scripts/test_persistent_cli.py "$(BUILD_DIR)/cli/$(OS_NAME).iso"

.PHONY: run-installer-desktop run-installed-desktop check-persistent-desktop
DESKTOP_INSTALLER_DIR ?= installer-uefi-desktop
override export DESKTOP_INSTALLER_DIR := $(value DESKTOP_INSTALLER_DIR)
run-installer-desktop: $(ISO_IMAGE)
	@python3 scripts/run_installer_qemu.py --desktop --iso "$(ISO_IMAGE)" -- "$$DESKTOP_INSTALLER_DIR"

run-installed-desktop:
	@python3 scripts/run_installer_qemu.py --desktop -- "$$DESKTOP_INSTALLER_DIR"

check-persistent-desktop: $(ISO_IMAGE)
	@python3 scripts/test_persistent_desktop.py "$(ISO_IMAGE)"

# Run in graphical QEMU with GDB debug stub
debug: $(ISO_IMAGE)
	@./scripts/run_qemu.sh $(ISO_IMAGE) --debug

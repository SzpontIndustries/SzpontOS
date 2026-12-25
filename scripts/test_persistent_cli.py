#!/usr/bin/env python3
"""Exercise the CLI launcher through installation, disk boot, live return and reboot."""
import argparse
from pathlib import Path
import shutil
import tempfile

from disk_test import Guest
from image_integrity import fingerprint
from run_installer_qemu import locked_directory, qemu_command
from test_installer_uefi import (INSPECT, INSPECTION_MESSAGES, check_cli_boot, check_diagnosis,
                                 check_iso_cleanup, check_preflight_disks, check_reinstall_refusals,
                                 check_wizard_progress, checked_iso_command, cli_markers,
                                 installed_session, partitions, wizard_input)
from test_kernel import require


class LauncherGuest(Guest):
    def __init__(self, qemu, directory, phase, iso=None):
        self.log = directory / f'{phase}.log'
        self.output = bytearray()
        args = qemu_command(qemu, directory, iso, desktop=False)
        self.start(args, {'command': args})


def revisit_live(qemu, directory, iso):
    image = directory / 'system.raw'
    try:
        disks = [('/dev/sda', image, image.stat().st_size, fingerprint(image))]
        with LauncherGuest(qemu, directory, 'live-return', iso) as guest:
            mounts = checked_iso_command(guest, 'mount', disks)
            require('rootfs on / type ramfs' in mounts and 'ext2' not in mounts,
                    f'expected live ramfs root: {mounts}')
            files = checked_iso_command(guest, 'ls /szpontinstall', disks)
            require('initramfs.tar' in files.split(), f'missing live installer payload: {files}')
            output = checked_iso_command(guest, INSPECT, disks)
            check_diagnosis(output, INSPECTION_MESSAGES['committed'])
            check_iso_cleanup(guest, INSPECT, disks=disks)
            check_reinstall_refusals(guest, disks, state='committed')
            guest.poweroff()
        check_preflight_disks('after shutdown', disks)
    except Exception as exc:
        raise RuntimeError(f"UEFI cli live-return: {exc}; see {directory / 'live-return.log'}") from exc
    print('PASS live-return: committed installation, system.raw unchanged', flush=True)


def run(qemu, directory, iso):
    with LauncherGuest(qemu, directory, 'live', iso) as guest:
        output = guest.command(wizard_input(1, disk='/dev/sda'), timeout=300)
        check_wizard_progress(iso, output)
        require('Installation complete. UEFI boot files and Ext2 system verified [elapsed ' in output, output)
        guest.poweroff()
    guid = partitions(directory / 'system.raw')[1]['partuuid']
    print(f'PASS live: installed CLI, root PARTUUID={guid}', flush=True)

    markers = cli_markers()
    for phase in ('first', 'reboot'):
        machine = LauncherGuest(qemu, directory, phase)
        with installed_session(machine, 'cli', phase) as guest:
            check_cli_boot(guest, guid, markers, phase)
        action = 'synced' if phase == 'first' else 'verified'
        print(f"PASS CLI {phase} without ISO: {action} {', '.join(markers)}", flush=True)
        if phase == 'first':
            revisit_live(qemu, directory, iso)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('iso', type=Path)
    iso = parser.parse_args().iso.resolve(strict=True)
    qemu = shutil.which('qemu-system-x86_64')
    if not qemu:
        parser.error('qemu-system-x86_64 not found')
    directory = Path(tempfile.mkdtemp(prefix='persistent-cli-', dir=iso.parent))
    print(f'CLI artifacts: {directory}', flush=True)
    with locked_directory(directory, create=True):
        run(qemu, directory, iso)

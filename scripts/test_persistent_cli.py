#!/usr/bin/env python3
"""Exercise the CLI launcher through an interactive install and two disk boots."""
import argparse
from pathlib import Path
import shutil
import tempfile

from disk_test import Guest
from run_installer_qemu import locked_directory, qemu_command
from test_installer_uefi import (check_cli_boot, check_wizard_progress, cli_markers,
                                 installed_session, partitions, wizard_input)
from test_kernel import require


class LauncherGuest(Guest):
    def __init__(self, qemu, directory, phase, iso=None):
        self.log = directory / f'{phase}.log'
        self.output = bytearray()
        args = qemu_command(qemu, directory, iso, desktop=False)
        self.start(args, {'command': args})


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

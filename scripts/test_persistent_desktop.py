#!/usr/bin/env python3
"""Drive the persistent QEMU launcher through one live and two disk boots."""
import argparse
from pathlib import Path
import shutil
import tempfile
import uuid

from run_installer_qemu import qemu_command
from test_installer_uefi import (DesktopFile, DesktopMetadata, InstalledDesktop, LOGIN_READY,
                                 check_document_metadata, check_running_root, check_stages,
                                 partitions, wait_for_document)


class LauncherGuest(InstalledDesktop):
    boot_timeout = 180
    # The serial shell banner can interleave byte-for-byte with startx on SMP.
    boot_pattern = LOGIN_READY

    def __init__(self, directory, phase, iso=None):
        self.directory = directory
        self.log = directory / f'{phase}.log'
        self.output = bytearray()
        self.qmp_path = directory / f'{phase}.sock'
        qemu = shutil.which('qemu-system-x86_64')
        if not qemu:
            raise SystemExit('qemu-system-x86_64 not found')
        args = qemu_command(qemu, directory, iso, desktop=True, display='none')
        args.extend(['-qmp', f'unix:{self.qmp_path},server=on,wait=off'])
        self.start(args, {'command': args})


def install(directory, iso):
    with LauncherGuest(directory, 'live', iso) as guest:
        guest.key('f8')
        guest.until(r'GUI ready /dev/sda', 40)
        guest.key('ret')
        preview = guest.until(r'GUI confirm /dev/sda|GUI Preflight failed', 300)
        check_stages(preview, ('GUI checking /dev/sda profile=desktop', 'GUI Preflight passed:',
                               'Disk unchanged.', 'GUI confirm /dev/sda'))
        guest.type('/dev/sda')
        guest.key('ret')
        result = guest.until(r'GUI (Installation verified .*\n|Worker lost|Failed at|select )', 900)
        check_stages(result, ('GUI Ext2: copying system', 'GUI Ext2: verifying system',
                              'GUI Installation verified Disk installed. Cleanup: OK.'))
        guest.capture('verified')
        guest.key('esc')
        guest.until(r'Returned to sign-in')
        guest.poweroff()


def boot(directory):
    guid = partitions(directory / 'system.raw')[1]['partuuid']
    token = uuid.uuid4().hex[:12]
    path = '/home/szpont/Documents/persistent.txt'
    document = DesktopFile(path, token + '\n', DesktopMetadata(1000, 1000, 0o600))
    for phase in ('first', 'reboot'):
        with LauncherGuest(directory, phase) as guest:
            check_running_root(guest, guid, '/dev/sda2')
            guest.login()
            guest.capture(phase + '-desktop')
            if phase == 'first':
                guest.save_document(path, token)
            wait_for_document(guest, document)
            check_document_metadata(guest, document)
            guest.logout()
            guest.poweroff()
        print(f'PASS {phase}: {guid} {path}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('iso', type=Path)
    iso = parser.parse_args().iso.resolve(strict=True)
    directory = Path(tempfile.mkdtemp(prefix='persistent-desktop-', dir=iso.parent))
    install(directory, iso)
    boot(directory)

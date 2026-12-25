#!/usr/bin/env python3
"""Check Desktop persistence across installation, disk boot, live return and reboot."""
import re
import shutil
import uuid

from disk_test import require
from image_integrity import fingerprint
from persistent_test_artifacts import parse_args, qualification_artifacts
from run_installer_qemu import qemu_command
from test_installer_uefi import (DesktopFile, DesktopMetadata, InstalledDesktop, LOGIN_READY,
                                 check_document_metadata, check_preflight_disks, check_running_root, check_stages,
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


def start_check(guest):
    guest.key('f8')
    guest.until(r'GUI ready /dev/sda\n', 40)
    guest.key('ret')


def install(directory, iso):
    with LauncherGuest(directory, 'live', iso) as guest:
        start_check(guest)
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


def revisit_live(directory, iso):
    image = directory / 'system.raw'
    try:
        disks = [('/dev/sda', image, image.stat().st_size, fingerprint(image))]
        with LauncherGuest(directory, 'live-return', iso) as guest:
            guest.fatal_serial = re.compile(
                r'GUI (?:confirm|Preflight passed|Worker lost|Failed at|Request failed|Preparing private mountpoint|'
                r'Reserving target disk|GPT:|FAT32:|Ext2:|ESP:|Publishing partitions|Writing installation commit|'
                r'Installation|Installing|closed; installation continues).*')
            start_check(guest)
            preview = guest.until(r'GUI select .*\n', 300)
            expected = 'GUI select /dev/sda: /dev/sda: Existing partitions detected. Disk unchanged.\n'
            require(re.findall(r'GUI select .*\n', preview) == [expected], f'unexpected refusal: {preview}')
            check_stages(preview, ('GUI checking /dev/sda profile=desktop\n', expected))
            guest.capture('live-return')
            check_preflight_disks('after refusal', disks)
            guest.key('esc')
            guest.until(r'Returned to sign-in', 40)
            guest.poweroff()
        check_preflight_disks('after shutdown', disks)
    except Exception as exc:
        raise RuntimeError(f"UEFI desktop live-return: {exc}; see {directory / 'live-return.log'}") from exc
    print('PASS live-return: existing partitions, system.raw unchanged', flush=True)


def run(directory, iso):
    install(directory, iso)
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
        if phase == 'first':
            revisit_live(directory, iso)


if __name__ == '__main__':
    args = parse_args(__doc__)
    with qualification_artifacts(args.iso, desktop=True, keep_images=args.keep_images) as directory:
        run(directory, args.iso)

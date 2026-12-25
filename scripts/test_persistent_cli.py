#!/usr/bin/env python3
"""Exercise CLI installation, persistent disk boots, live return and NVRAM recovery."""
import shutil

from disk_test import Guest
from image_integrity import fingerprint
from persistent_test_artifacts import SAVED_VARS, parse_args, qualification_artifacts
from run_installer_qemu import qemu_command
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


def check_missing_nvram(qemu, directory, disks):
    variables = directory / 'OVMF_VARS.fd'
    variables.rename(directory / SAVED_VARS)
    entries = set(directory.iterdir())
    try:
        qemu_command(qemu, directory, None, desktop=False)
    except SystemExit as exc:
        require(str(exc).startswith(f'Missing private OVMF variables: {variables}.'),
                f'unexpected installed refusal: {exc}')
    else:
        raise RuntimeError('installed accepted missing NVRAM')
    require(set(directory.iterdir()) == entries, 'installed changed files with missing NVRAM')
    check_preflight_disks('after installed refusal', disks)
    print('PASS installed refused missing NVRAM, system.raw unchanged', flush=True)


def revisit_live(qemu, directory, iso, *, recover=False):
    phase = 'recovery-live' if recover else 'live-return'
    image = directory / 'system.raw'
    disks = [('/dev/sda', image, image.stat().st_size, fingerprint(image))]
    if recover:
        check_missing_nvram(qemu, directory, disks)
    try:
        with LauncherGuest(qemu, directory, phase, iso) as guest:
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
        if recover:
            variables = directory / 'OVMF_VARS.fd'
            saved = directory / SAVED_VARS
            require(variables.stat().st_size == saved.stat().st_size and not variables.samefile(saved),
                    'expected fresh private OVMF variables')
    except Exception as exc:
        raise RuntimeError(f'UEFI cli {phase}: {exc}; see {directory / phase}.log') from exc
    print(f'PASS {phase}: committed installation, system.raw unchanged', flush=True)


def run(qemu, directory, iso):
    with LauncherGuest(qemu, directory, 'live', iso) as guest:
        output = guest.command(wizard_input(1, disk='/dev/sda'), timeout=300)
        check_wizard_progress(iso, output)
        require('Installation complete. UEFI boot files and Ext2 system verified [elapsed ' in output, output)
        guest.poweroff()
    guid = partitions(directory / 'system.raw')[1]['partuuid']
    print(f'PASS live: installed CLI, root PARTUUID={guid}', flush=True)

    markers = cli_markers()
    for phase in ('first', 'reboot', 'recovery-boot'):
        machine = LauncherGuest(qemu, directory, phase)
        with installed_session(machine, 'cli', phase) as guest:
            check_cli_boot(guest, guid, markers, phase)
        action = 'synced' if phase == 'first' else 'verified'
        print(f"PASS CLI {phase} without ISO: {action} {', '.join(markers)}", flush=True)
        if phase == 'first':
            revisit_live(qemu, directory, iso)
        elif phase == 'reboot':
            revisit_live(qemu, directory, iso, recover=True)


if __name__ == '__main__':
    args = parse_args(__doc__)
    qemu = shutil.which('qemu-system-x86_64')
    if not qemu:
        raise SystemExit('qemu-system-x86_64 not found')
    with qualification_artifacts(args.iso, keep_images=args.keep_images) as directory:
        run(qemu, directory, args.iso)

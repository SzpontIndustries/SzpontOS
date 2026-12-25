#!/usr/bin/env python3
"""Boot live media or its persistent q35 installation."""
import argparse
import os
from pathlib import Path
import shutil

from uefi_tools import (DependencyError, firmware, pflash_args, qemu_path,
                        system_device_args, system_drive_args)


def prepare(directory, template, live):
    disk = directory / 'system.raw'
    variables = directory / 'OVMF_VARS.fd'
    if live:
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        if not disk.exists():
            with disk.open('xb') as image:
                image.truncate(12 << 30)
        if not variables.exists():
            with template.open('rb') as src, variables.open('xb') as dst:
                shutil.copyfileobj(src, dst)
    for path in (disk, variables):
        if path.is_symlink() or not path.is_file():
            raise SystemExit(f'Expected regular file {path}; run make run-installer first')
    if variables.stat().st_size != template.stat().st_size or variables.samefile(template):
        raise SystemExit(f'Invalid private OVMF variables: {variables}')
    return disk, variables


def qemu_command(qemu, directory, iso, desktop, display='default'):
    code, template = firmware(qemu)
    disk, variables = prepare(directory, template, bool(iso))
    log = directory / ('installer.serial.log' if iso else 'installed.serial.log')
    machine = (['-M', 'q35,i8042=on', '-m', '2G', '-smp', '4', '-vga', 'virtio', '-display', display]
               if desktop else ['-M', 'q35', '-m', '512M', '-smp', '2', '-display', 'none'])
    command = [qemu, *machine, '-cpu', 'max', '-monitor', 'none', '-nic', 'none', '-no-reboot',
               '-chardev', f'stdio,id=console,signal=off,logfile={qemu_path(log)},logappend=on',
               '-serial', 'chardev:console',
               *pflash_args(code, variables), *system_drive_args(disk),
               *system_device_args(bootindex=2 if iso else 1)]
    if iso:
        command += ['-drive', f'if=none,id=live,format=raw,readonly=on,media=cdrom,file={qemu_path(iso)}',
                    '-device', 'ide-cd,drive=live,bus=ide.2,bootindex=1']
    print(f'Disk: {disk}; serial: {log}', flush=True)
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--iso', type=Path)
    parser.add_argument('--desktop', action='store_true', help='enable VirtIO VGA and the graphical console')
    args = parser.parse_args()
    qemu = shutil.which('qemu-system-x86_64')
    if not qemu:
        parser.error('qemu-system-x86_64 not found')
    if args.iso and not args.iso.is_file():
        parser.error(f'Missing ISO: {args.iso}')
    if args.iso:
        print('Live: Install SzpontOS (F8)' if args.desktop else 'Live CLI: szpontinstall --interactive')
    command = qemu_command(qemu, args.directory, args.iso, args.desktop)
    os.execv(qemu, command)


if __name__ == '__main__':
    try:
        main()
    except (DependencyError, OSError) as exc:
        raise SystemExit(str(exc)) from exc

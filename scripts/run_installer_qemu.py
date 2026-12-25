#!/usr/bin/env python3
"""Boot the CLI ISO or its persistent q35 installation."""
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--iso', type=Path)
    args = parser.parse_args()
    qemu = shutil.which('qemu-system-x86_64')
    if not qemu:
        parser.error('qemu-system-x86_64 not found')
    if args.iso and not args.iso.is_file():
        parser.error(f'Missing CLI ISO: {args.iso}')
    code, template = firmware(qemu)
    disk, variables = prepare(args.directory, template, bool(args.iso))
    log = args.directory / ('installer.serial.log' if args.iso else 'installed.serial.log')
    command = [qemu, '-M', 'q35', '-cpu', 'max', '-m', '512M', '-smp', '2',
               '-display', 'none', '-monitor', 'none', '-nic', 'none', '-no-reboot',
               '-chardev', f'stdio,id=console,signal=off,logfile={qemu_path(log)},logappend=on',
               '-serial', 'chardev:console',
               *pflash_args(code, variables), *system_drive_args(disk),
               *system_device_args(bootindex=2 if args.iso else 1)]
    if args.iso:
        command += ['-drive', f'if=none,id=live,format=raw,readonly=on,media=cdrom,file={qemu_path(args.iso)}',
                    '-device', 'ide-cd,drive=live,bus=ide.2,bootindex=1']
        print('Live CLI: szpontinstall --interactive')
    print(f'Disk: {disk}; serial: {log}', flush=True)
    os.execv(qemu, command)


if __name__ == '__main__':
    try:
        main()
    except (DependencyError, OSError) as exc:
        raise SystemExit(str(exc)) from exc

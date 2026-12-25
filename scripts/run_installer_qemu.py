#!/usr/bin/env python3
"""Boot live media or its persistent q35 installation."""
import argparse
from contextlib import contextmanager
import fcntl
import os
from pathlib import Path
import shlex
import shutil
import stat
import tempfile

from uefi_tools import (DependencyError, firmware, firmware_stats, input_file_stat,
                        pflash_args, qemu_path, system_device_args, system_drive_args)

DISK_SIZE = 12 << 30
SECTOR_SIZE = 512


def recovery_command(directory, desktop):
    target, variable = (('run-installer-desktop', 'DESKTOP_INSTALLER_DIR') if desktop else
                        ('run-installer', 'INSTALLER_DIR'))
    return shlex.join(['make', target, f'{variable}={directory}'])


@contextmanager
def locked_directory(directory, *, create, desktop=False):
    if directory.is_symlink():
        raise SystemExit(f'Refusing symbolic link: {directory}')
    if create:
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    try:
        fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    except FileNotFoundError as exc:
        raise SystemExit(f'Missing directory {directory}; to create a new machine, run:\n'
                         f'{recovery_command(directory, desktop)}') from exc
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            raise SystemExit(f'Installation directory already in use: {directory}') from exc
        if not os.path.samestat(os.fstat(fd), directory.lstat()):
            raise SystemExit(f'Installation directory changed: {directory}')
        yield fd
    finally:
        os.close(fd)


def validate_paths(outputs, code, template, iso):
    # Follow read-only input aliases, but never follow a writable symlink.
    inputs = firmware_stats(code, template)
    if iso is not None:
        iso_stat = input_file_stat(iso, 'ISO')
        for role, path in (('OVMF_CODE', code), ('OVMF_VARS', template)):
            if os.path.samestat(iso_stat, inputs[path]):
                raise DependencyError(f'ISO ({iso}) and {role} ({path}) refer to the same file. '
                                      'Use a separate installation ISO image.')
        inputs[iso] = iso_stat
    seen = {(info.st_dev, info.st_ino): path for path, info in inputs.items()}

    existing = {}
    for path in outputs:
        try:
            info = path.lstat()
        except FileNotFoundError:
            continue
        if stat.S_ISLNK(info.st_mode):
            raise SystemExit(f'Refusing symbolic link: {path}')
        if not stat.S_ISREG(info.st_mode):
            raise SystemExit(f'Expected regular output file: {path}')
        identity = info.st_dev, info.st_ino
        if identity in seen:
            raise SystemExit(f'File collision: {path} and {seen[identity]}')
        seen[identity] = path
        existing[path] = info

    for path, info in existing.items():
        if info.st_nlink != 1:
            raise SystemExit(f'Refusing hard-linked file: {path}')
    return existing, inputs[template].st_size


@contextmanager
def new_image(path, size):
    image = tempfile.NamedTemporaryFile(dir=path.parent, prefix=f'.{path.name}.', delete=False)
    try:
        with image:
            yield image
        if os.lstat(image.name).st_size != size:
            raise OSError(f'Unexpected image size: {path}')
        # Publish only after close succeeds. Unlike rename, link never replaces a destination.
        os.link(image.name, path, follow_symlinks=False)
    finally:
        os.unlink(image.name)


def prepare(directory, code, template, iso, *, desktop=False):
    disk = directory / 'system.raw'
    variables = directory / 'OVMF_VARS.fd'
    live_log = directory / 'installer.serial.log'
    boot_log = directory / 'installed.serial.log'
    outputs = disk, variables, live_log, boot_log
    if directory.is_symlink():
        raise SystemExit(f'Refusing symbolic link: {directory}')
    existing, template_size = validate_paths(outputs, code, template, iso)
    if disk in existing:
        size = existing[disk].st_size
        if size < DISK_SIZE or size % SECTOR_SIZE:
            raise SystemExit(
                f'Invalid disk size for {disk}: {size} bytes; expected at least '
                f'{DISK_SIZE >> 30} GiB and a multiple of {SECTOR_SIZE} bytes. '
                'Check your backup before restoring the disk image.')
    if variables in existing and existing[variables].st_size != template_size:
        raise SystemExit(f'Invalid private OVMF variables: {variables}')
    if iso:
        if disk not in existing:
            size = (64 << 30) if desktop else DISK_SIZE
            with new_image(disk, size) as image:
                image.truncate(size)
        if variables not in existing:
            with new_image(variables, template_size) as dst, template.open('rb') as src:
                shutil.copyfileobj(src, dst)
        existing, _ = validate_paths(outputs, code, template, iso)
    if disk not in existing:
        raise SystemExit(f'Missing disk: {disk}. Check the installation directory and your backup first. '
                         f'Only to create a new blank disk, run:\n{recovery_command(directory, desktop)}')
    if variables not in existing:
        raise SystemExit(f'Missing private OVMF variables: {variables}. Restore from backup or '
                         f'create a fresh copy from the template with:\n{recovery_command(directory, desktop)}')
    return disk, variables, live_log if iso else boot_log


def qemu_command(qemu, directory, iso, desktop, display='default'):
    code, template = firmware(qemu)
    disk, variables, log = prepare(directory, code, template, iso, desktop=desktop)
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


def machine_directory(value):
    if not value:
        raise argparse.ArgumentTypeError('provide a non-empty directory path')
    return Path(value)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=machine_directory)
    parser.add_argument('--iso', type=Path)
    parser.add_argument('--desktop', action='store_true', help='enable VirtIO VGA and the graphical console')
    args = parser.parse_args()
    qemu = shutil.which('qemu-system-x86_64')
    if not qemu:
        parser.error('qemu-system-x86_64 not found')
    if args.iso and not args.iso.is_file():
        parser.error(f'Missing ISO: {args.iso}')
    with locked_directory(args.directory, create=args.iso is not None, desktop=args.desktop) as fd:
        if args.iso:
            print('Live: Install SzpontOS (F8)' if args.desktop else 'Live CLI: szpontinstall --interactive')
        command = qemu_command(qemu, args.directory, args.iso, args.desktop)
        # Keep the flock across exec; the kernel releases it when QEMU exits.
        os.set_inheritable(fd, True)
        os.execv(qemu, command)


if __name__ == '__main__':
    try:
        main()
    except (DependencyError, OSError) as exc:
        raise SystemExit(str(exc)) from exc

#!/usr/bin/env python3
"""Run the hosted installer against the actual desktop live archive."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile

from test_kernel import require
from test_partitions import compile_installer_host, fresh_install_disk


def unpack_live(archive, live):
    live.mkdir()
    directories = {live}
    for item in archive:
        path = live / item.name
        # Only descend into directories we created, never through a live link.
        require(path.parent in directories and '..' not in path.parts, item.name)
        if item.isdir():
            path.mkdir()
            directories.add(path)
        elif item.issym() or item.islnk():
            # SzpontOS exposes both tar link types as literal symlinks.
            path.symlink_to(item.linkname)
        else:
            require(item.isfile(), item.name)
            with archive.extractfile(item) as src, path.open('xb') as dst:
                shutil.copyfileobj(src, dst)
            path.chmod(item.mode & 0o777)


def check_desktop(archive, live):
    manifest = 'etc/szpontinstall.manifest'
    require(archive.getmember(manifest).isfile(), manifest)
    data = (live / manifest).read_bytes()
    magic, count, _ = struct.unpack_from('<8sII', data)
    record = struct.Struct('<IIHHHc256s104sx')
    require(magic == b'SZDEP001' and len(data) == 16 + count * record.size, manifest)
    files = set()
    for size, _, mode, uid, gid, kind, name, _ in record.iter_unpack(data[16:]):
        name = os.fsdecode(name.rstrip(b'\0'))
        item = archive.getmember(name)
        # Guest ownership and special mode bits stay in the original manifest.
        require((mode, uid, gid) == (item.mode & 0o7777, item.uid, item.gid), name)
        if kind == b'f' and item.isfile() and size:
            files.add(name)
    required = {'usr/bin/Xorg', 'usr/bin/szpontlogin', 'usr/bin/szpontdesktop', 'etc/rc.conf'}
    require(required <= files, f'Missing desktop files: {required - files}')
    settings = [line.strip() for line in (live / 'etc/rc.conf').read_text().splitlines()
                if line.strip().startswith('x11_enable=')]
    require(settings == ['x11_enable="YES"'], f'Expected active X11: {settings}')


@contextmanager
def corrupt_byte(path):
    mode = path.lstat().st_mode & 0o777
    path.chmod(mode | 0o200)
    with path.open('r+b') as stream:
        stream.seek(-1, os.SEEK_END)
        original = stream.read(1)
        stream.seek(-1, os.SEEK_END)
        stream.write(bytes([original[0] ^ 1]))
        stream.flush()
        path.chmod(mode)
        try:
            yield
        finally:
            stream.seek(-1, os.SEEK_END)
            stream.write(original)


def check_installer(binary, live):
    def run(*args, error=None, answers=None):
        # deploy_regression.c asserts zero target opens on both CLI paths.
        result = subprocess.run([binary, *args], cwd=binary.parent, capture_output=True,
                                text=True, input=answers, timeout=60)
        require(result.returncode == (1 if error else 0), result)
        if error:
            require(error in result.stderr and 'Installation ready' not in result.stdout, result)
        return result

    profile = ('--profile', 'desktop')
    verify = run('--verify-source', *profile)
    require('Live system files and UEFI boot assets verified.' in verify.stdout, verify)
    fresh_install_disk(binary.parent)
    preflight = ('--preflight', '--disk', '/dev/sda', *profile)
    ready = run(*preflight)
    # 512-byte sectors, 1 MiB alignment, 512 MiB ESP and 8192 MiB Ext2.
    esp, root, end = (mib * 2048 for mib in (1, 513, 8705))
    for line in (f'GPT plan: ESP=[{esp},{root}) root=[{root},{end}) LBA',
                 'UEFI resources: valid; ESP capacity sufficient.',
                 'Installation ready. No disk changes made.'):
        require(line in ready.stdout, ready)

    with corrupt_byte(live / 'etc/szpontinstall.manifest'):
        for command in (('--verify-source', *profile), preflight):
            refused = run(*command, error='cannot load manifest: invalid header, length or checksum')
            require('desktop profile unavailable' not in refused.stderr, refused)
    with corrupt_byte(live / 'usr/bin/szpontdesktop'):
        run('--verify-source')
        run('--verify-source', '--profile', 'cli')
        run('--verify-source', *profile, error='usr/bin/szpontdesktop: content verification failed')
        run(*preflight, error='usr/bin/szpontdesktop: content verification failed')
        wizard = run('--interactive', answers='1\n2\n', error='usr/bin/szpontdesktop: content verification failed')
        require('Profile: desktop' in wizard.stdout and 'Type the full path' not in wizard.stdout, wizard)
        cancelled = subprocess.run([binary, '--interactive'], cwd=binary.parent, capture_output=True,
                                   input='1\n1\n/dev/sdb\n', text=True, timeout=60)
        require(cancelled.returncode == 1 and 'Profile: cli' in cancelled.stdout and
                'Confirmation did not match' in cancelled.stdout, cancelled)
    with corrupt_byte(live / 'szpontinstall/cli.manifest'):
        run('--verify-source', error='cannot load manifest')
        run('--verify-source', *profile)
        for command in (('--preflight',), ('--install', '--confirm-erase', '/dev/sda')):
            refused = run(*command, '--disk', '/dev/sda', '--profile', 'cli',
                          error='cli.manifest: cannot load manifest: invalid header, length or checksum')
            require('source verification failed; target /dev/sda was not modified' in refused.stderr
                    and 'GPT: writing' not in refused.stdout, refused)
    run('--preflight', '--disk', '/dev/sda', '--profile', 'cli')
    with corrupt_byte(live / 'szpontinstall/BOOTX64.EFI'):
        refused = run(*preflight, error='BOOTX64.EFI: asset CRC32 mismatch')
        require('UEFI boot source verification failed' in refused.stderr, refused)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('initramfs', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        binary = compile_installer_host(Path(folder).resolve())
        live = binary.parent / 'live'
        with tarfile.open(args.initramfs, 'r:') as archive:
            unpack_live(archive, live)
            check_desktop(archive, live)
        check_installer(binary, live)
    print('PASS desktop initramfs: X11, source, UEFI, read-only preflight and corruption checks')


if __name__ == '__main__':
    main()

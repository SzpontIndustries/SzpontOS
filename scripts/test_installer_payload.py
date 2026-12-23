#!/usr/bin/env python3
"""Host-only live installer packaging checks; no ISO or VM required."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
import zlib

from make_initramfs import (ESP_BUDGET, create_initramfs, deployment_manifest,
                            installer_payload, validate_deployment)
from make_system_disk import rescue_archive
from rescue_archive import add_boot_dirs
import verify_rootfs as layout


# Shared with the hosted CLI. Count encoded bytes, not Unicode characters.
MAX_COMPONENT = 'x' * 125 + 'ą'
MAX_PATH = MAX_COMPONENT + '/' + 'y' * 118
MOUNT_DIRS = ('dev', 'proc', 'sys', 'tmp', 'run', 'rescue', 'mnt', 'var/run')


def invalid_manifests():
    """Path to remove and records to add to a valid deployment tree."""
    for name in MOUNT_DIRS:
        yield name, []
        for kind in ('f', 'l'):
            yield name, [(name, kind)]
        yield None, [(name + '/session', 'd')]
    for name in (MAX_PATH + 'z', MAX_COMPONENT + 'z', '', '/abs', '.', '..', 'etc/',
                 'etc//bad', 'etc/./bad', 'etc/../bad', 'etc', 'absent/child',
                 'bin/sh/child', 'lib/libpthread.so/child', 'etc/fstab', 'etc/szpontinstall.commit'):
        yield None, [(name, 'd')]
    for name in ('bin/init', 'bin/sh', 'lib/libc.so', 'lib/libm.so', 'etc/rc', 'etc/ttys'):
        yield name, []
        yield name, [(name, 'd')]
    yield 'bin/init', [('bin/init', 'l')]
    yield 'bin/sh', [('bin/sh', 'f')]


class InstallerPayload(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name)
        self.root = root = base / 'rootfs'
        self.output = base / 'live.tar'
        self.kernel = base / 'kernel'
        self.efi = base / 'BOOTX64.EFI'
        loader = bytearray(256)
        loader[:2] = b'MZ'
        struct.pack_into('<I', loader, 60, 64)
        struct.pack_into('<4sH18xH66xH', loader, 64, b'PE\0\0', 0x8664, 0x20b, 10)
        self.efi.write_bytes(loader)

        for name in layout.REQUIRED_DIRS:
            (root / name).mkdir(parents=True, exist_ok=True)
        for name in layout.REQUIRED_CONFIGS + layout.DESKTOP_ASSETS + [
                'etc/ttys', 'etc/rc.shutdown', 'etc/fstab', 'etc/rc.d/01_mountcritlocal']:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('live settings\n')

        # Real DT_NEEDED, resolved through two guest links into /usr/lib.
        cc = ['cc', '-nostdlib', '-shared', '-x', 'c', '/dev/null']
        subprocess.run([*cc, '-Wl,-soname,extra.so', '-o', root / 'usr/lib/extra.so.1'], check=True)
        (root / 'lib/extra.so').symlink_to('alias')
        (root / 'lib/alias').symlink_to('/usr/lib/extra.so.1')
        subprocess.run([*cc, '-o', self.kernel], check=True)
        for name in layout.REQUIRED_BINARIES + layout.REQUIRED_LIBRARIES + [
                'bin/df', 'bin/umount', 'bin/poweroff', 'bin/reboot']:
            shutil.copy(self.kernel, root / name)
        subprocess.run([*cc, '-Wl,--no-as-needed', '-x', 'none', root / 'usr/lib/extra.so.1',
                        '-o', root / 'lib/libc.so'], check=True)

    def package(self, cli):
        with redirect_stdout(io.StringIO()):
            create_initramfs(self.root, self.output, kernel=self.kernel, efi=self.efi, cli=cli)

    def records(self, data, magic, fmt):
        version, count, crc = struct.unpack_from('<8sII', data)
        self.assertEqual(version, magic)
        self.assertEqual(zlib.crc32(data[16:]), crc)
        self.assertEqual(len(data), 16 + count * struct.calcsize(fmt))
        return struct.iter_unpack(fmt, data[16:])

    def test_live_profiles(self):
        for cli in (True, False):
            with self.subTest(cli=cli):
                self.package(cli)
                self.assertFalse((self.root / 'szpontinstall').exists())
                with tarfile.open(self.output) as live:
                    manifest = live.extractfile('etc/szpontinstall.manifest').read()
                    paths = {row[0].rstrip(b'\0') for row in self.records(manifest, b'SZDEP001', '<15x256s105x')}
                    for name in ('rescue', 'newroot', 'run'):
                        self.assertIn(name.encode(), paths)
                        self.assertTrue(live.getmember(name).isdir())
                    self.assertIn(b'usr/bin/szpontinstall', paths)
                    self.assertIn('etc/fstab', live.getnames())
                    self.assertNotIn(b'etc/fstab', paths)
                    self.assertFalse(any(p.split(b'/')[0] == b'szpontinstall' for p in paths))
                    inventory = live.extractfile('szpontinstall/inventory').read()
                    assets = {}
                    for raw, length, crc in self.records(inventory, b'SZBOOT01', '<32sII'):
                        name = raw.rstrip(b'\0').decode()
                        data = live.extractfile('szpontinstall/' + name).read()
                        self.assertEqual((length, crc), (len(data), zlib.crc32(data)))
                        assets[name] = data
                self.assertEqual(set(assets), {'szpontos-kernel', 'BOOTX64.EFI', 'initramfs.tar'})
                self.assertEqual(assets['szpontos-kernel'], self.kernel.read_bytes())
                self.assertEqual(assets['BOOTX64.EFI'], self.efi.read_bytes())
                host = self.output.with_name('host-rescue.tar')
                rescue_archive(self.root, host)
                self.assertEqual(assets['initramfs.tar'], host.read_bytes())
                self.assertEqual(host.read_bytes()[257:265], b'ustar\x0000')
                with tarfile.open(host) as rescue:
                    for name in ('bin/init', 'bin/sh', 'bin/mount', 'bin/umount', 'etc/rc',
                                 'lib/libc.so', 'lib/libm.so', 'usr/lib/extra.so.1'):
                        self.assertGreater(rescue.getmember(name).size, 0)
                    self.assertEqual(rescue.getmember('lib/extra.so').linkname, '/usr/lib/extra.so.1')
                    self.assertIn(b'/bin/sh', rescue.extractfile('etc/ttys').read())
                    self.assertIn(b'x11_enable="NO"', rescue.extractfile('etc/rc.conf').read())
                    self.assertNotIn('usr/bin/szpontinstall', rescue.getnames())

    def test_deployment_contract(self):
        (self.root / MAX_PATH).mkdir(parents=True)
        (self.root / 'lib/libpthread.so').unlink(missing_ok=True)
        (self.root / 'lib/libpthread.so').symlink_to('libc.so')
        with tarfile.open(fileobj=io.BytesIO(), mode='w') as archive:
            for path in self.root.iterdir():
                archive.add(path, arcname=path.name)
            add_boot_dirs(archive)
            members = [m for m in archive.getmembers() if m.name != 'etc/fstab']
        data = deployment_manifest(self.root, members)
        paths = [row[0].rstrip(b'\0') for row in self.records(data, b'SZDEP001', '<15x256s105x')]
        self.assertIn(os.fsencode(MAX_PATH), paths)
        for remove, additions in invalid_manifests():
            with self.subTest(remove=remove, additions=additions):
                changed = [m for m in members if m.name != remove]
                for name, kind in additions:
                    item = tarfile.TarInfo(name)
                    item.type = {'d': tarfile.DIRTYPE, 'l': tarfile.SYMTYPE, 'f': tarfile.REGTYPE}[kind]
                    if kind == 'l':
                        item.linkname = 'tmp'
                    changed.append(item)
                with self.assertRaises(ValueError):
                    validate_deployment(sorted(changed, key=lambda m: os.fsencode(m.name)))

    def test_invalid_inputs(self):
        (self.root / 'szpontinstall').mkdir()
        with self.assertRaisesRegex(RuntimeError, 'Reserved installer path'):
            self.package(True)
        (self.root / 'usr/lib/extra.so.1').unlink()
        with self.assertRaisesRegex(RuntimeError, 'missing DT_NEEDED library extra.so'):
            installer_payload(self.root, self.kernel, self.efi)
        self.efi.unlink()
        with self.assertRaisesRegex(RuntimeError, 'BOOTX64.EFI'):
            installer_payload(self.root, self.kernel, self.efi)
        with self.kernel.open('r+b') as kernel:
            kernel.truncate(ESP_BUDGET + 1)
        with self.assertRaisesRegex(RuntimeError, 'ESP budget'):
            installer_payload(self.root, self.kernel, self.efi)


if __name__ == '__main__':
    unittest.main()

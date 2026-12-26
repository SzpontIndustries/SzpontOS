#!/usr/bin/env python3
"""Host-only live installer packaging checks; no ISO or VM required."""
from collections import Counter
from contextlib import redirect_stdout
from copy import copy
import io
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zlib

from disk_test import RESCUE_HELP
from installer_manifest import CLI_MANIFEST, MAIN_MANIFEST, check_full_iso_manifests, read_manifest
from make_initramfs import (ESP_BUDGET, cli_members, create_initramfs, deployment_manifest,
                            deployment_manifests, installer_payload, validate_deployment)
from make_system_disk import rescue_archive
from rescue_archive import add_boot_dirs, fix_ownership
from test_installer_uefi import manifest_count
import verify_rootfs as layout


# Shared with the hosted CLI. Count encoded bytes, not Unicode characters.
MAX_COMPONENT = 'x' * 125 + 'ą'
MAX_PATH = MAX_COMPONENT + '/' + 'y' * 118
MOUNT_DIRS = ('dev', 'proc', 'sys', 'tmp', 'run', 'rescue', 'mnt', 'var/run')

# Mode, UID, GID and generator diagnostic (None means valid).
BOOT_PATHS = ('etc', 'bin', 'bin/init', 'bin/login')
BOOT_CASES = (
    (0o755, 0, 0, None),
    (0o750, 0, 0, None),
    (0o755, 1000, 0, 'UID 1000'),
    (0o755, 0, 1000, 'GID 1000'),
    (0o775, 0, 0, 'write access'),
    (0o757, 0, 0, 'write access'),
    (0o777, 0, 0, 'write access'),
)


def library_metadata_cases():
    for path in ('lib', 'usr', 'usr/lib', 'usr/lib/runtime.1'):
        regular = path.endswith('runtime.1')
        for mode, uid, gid, reason in BOOT_CASES:
            diagnostic = 'unsafe library metadata' if regular else 'unsafe directory metadata'
            yield path, mode & (0o666 if regular else 0o777), uid, gid, diagnostic if reason else None


def add_library_targets(root):
    """Shared guest tree, including unrelated links that need not resolve."""
    (root / 'usr/lib').mkdir(parents=True, exist_ok=True)
    (root / 'usr/lib/runtime.1').write_bytes(b'library')
    (root / 'usr/lib/runtime.1').chmod(0o644)
    (root / 'lib/empty').touch()
    (root / 'lib/empty').chmod(0o644)
    (root / 'lib/version').symlink_to('/usr//lib/./runtime.1')
    (root / 'lib/dir').symlink_to('../usr/lib')
    (root / 'lib/cycle').symlink_to('./libm.so')
    (root / 'lib/unrelated').symlink_to('../../missing')
    for i in range(16):
        (root / f'lib/hop{i}').symlink_to(f'hop{i + 1}' if i < 15 else '/usr/lib/runtime.1')
    parent = root / 'lib'
    for name in ('a' * 85, 'b' * 85):
        (parent / 'long').symlink_to(name + '/long')
        parent = parent / name
        parent.mkdir()
    (parent / 'long').symlink_to('c' * 85)


# Required library, replacement link, expected diagnostic (None means valid).
LIBRARY_CASES = (
    ('lib/libm.so', './libc.so', None),
    ('lib/libc.so', '../lib/version', None),
    ('lib/libm.so', 'dir/runtime.1', None),
    ('lib/libc.so', 'hop1', None),
    ('lib/libc.so', '/etc/fstab', 'missing target'),  # exists live but excluded
    ('lib/libm.so', 'cycle', 'symlink cycle'),
    ('lib/libc.so', 'empty', 'empty file'),
    ('lib/libm.so', '/usr/lib', 'directory target'),
    ('lib/libm.so', '../../usr/lib/runtime.1', 'escapes root'),
    ('lib/libc.so', '/../usr/lib/runtime.1', 'escapes root'),
    ('lib/libm.so', 'long', 'path too long'),
    ('lib/libc.so', 'hop0', 'too many symlinks'),
    ('lib/libm.so', 'libc.so/child', 'not a directory'),
)


def depth_cases():
    """Complete directory chains, shortest parent first, and expected validity."""
    for depth, valid in ((63, True), (64, False), (65, False)):
        yield ['/'.join(['d'] * n) for n in range(1, depth + 1)], valid


def invalid_manifests():
    """Path to remove and records to add to a valid deployment tree."""
    yield 'etc', []
    for kind in ('f', 'l'):
        yield 'etc', [('etc', kind)]
    for name in MOUNT_DIRS:
        yield name, []
        for kind in ('f', 'l'):
            yield name, [(name, kind)]
        yield None, [(name + '/session', 'd')]
    for name in (MAX_PATH + 'z', MAX_COMPONENT + 'z', '', '/abs', '.', '..', 'etc/',
                 'etc//bad', 'etc/./bad', 'etc/../bad', 'etc', 'absent/child',
                  'bin/sh/child', 'lib/libpthread.so/child', 'etc/fstab', 'etc/szpontinstall.commit',
                  'etc/szpontinstall.manifest', 'var/lib/xkb/server-0.xkm', 'var/log/Xorg.0.log'):
        yield None, [(name, 'd')]
    for name in ('bin/init', 'bin/login', 'bin/sh', 'lib/libc.so', 'lib/libm.so', 'lib/libszpontaccounts.so', 'lib/libszpontinstall.so', 'etc/rc', 'etc/ttys'):
        yield name, []
        yield name, [(name, 'd')]
    yield 'bin/init', [('bin/init', 'l')]
    yield 'bin/init', [('bin/init', 'f')]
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
                'etc/ld.so.cache', 'etc/ttys', 'etc/rc.shutdown', 'etc/fstab', 'etc/rc.d/01_mountcritlocal']:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('live settings\n')
        for name in layout.REQUIRED_LIBRARIES + layout.REQUIRED_BINARIES:
            (root / name).parent.mkdir(parents=True, exist_ok=True)

        # Real DT_NEEDED, resolved through two guest links within the CLI runtime.
        cc = ['cc', '-nostdlib', '-shared', '-x', 'c', '/dev/null']
        subprocess.run([*cc, '-Wl,-soname,extra.so', '-o', root / 'lib/extra.so.1'], check=True)
        (root / 'lib/extra.so').symlink_to('alias')
        (root / 'lib/alias').symlink_to('/lib/extra.so.1')
        subprocess.run([*cc, '-o', self.kernel], check=True)
        subprocess.run([*cc, '-Wl,-e,0x1000', '-o', root / layout.INTERPRETER], check=True)
        for name in layout.REQUIRED_LIBRARIES + [n for n in layout.DESKTOP_ASSETS if n.endswith('.so')]:
            shutil.copy(self.kernel, root / name)
        program = base / 'program'
        subprocess.run(['cc', '-static', '-nostdlib', '-x', 'c', '-', '-o', program],
                       input='int _start(void) { return 0; }', text=True, check=True)
        for name in layout.REQUIRED_BINARIES + ['usr/bin/env', 'usr/bin/head', 'usr/bin/grep', 'sbin/ldconfig',
                'bin/df', 'bin/umount', 'bin/poweroff', 'bin/reboot']:
            shutil.copy(program, root / name)
        subprocess.run([*cc, '-Wl,--no-as-needed', '-x', 'none', root / 'lib/extra.so.1',
                        '-o', root / 'lib/libc.so'], check=True)
        self.engine = root / 'lib/libszpontinstall.so'
        api = ('install_run', 'install_run_checked', 'install_preview', 'install_enumerate',
               'install_stage_name', 'install_progress_due', 'install_gpt_validate')
        subprocess.run(['cc', '-shared', '-nostdlib', '-fPIC', '-Wl,-soname,libszpontinstall.so',
                        '-x', 'c', '-', '-o', self.engine], check=True, text=True,
                       input=''.join(f'void {name}(void) {{}}\n' for name in api))
        for suffix, symbol in zip(('', '-gui'), api):
            self.link_client(suffix, symbol)
        self.link_client('', 'install_gpt_validate', destination='bin/init')
        for name in (layout.INTERPRETER, 'lib/libc.so', 'lib/libm.so', 'lib/libszpontaccounts.so',
                     'lib/libszpontinstall.so', 'lib/extra.so.1'):
            (root / name).chmod(0o755)

    def link_client(self, suffix, symbol, *extra, destination=None):
        subprocess.run(['cc', '-nostdlib', f'-Wl,--dynamic-linker=/{layout.INTERPRETER}',
                        '-x', 'c', '-', '-x', 'none', self.engine,
                        '-Wl,--no-as-needed', *extra, '-o', self.root / (destination or f'usr/bin/szpontinstall{suffix}')],
                       input=f'extern void {symbol}(void); void _start(void) {{ {symbol}(); }}',
                       text=True, check=True)

    def test_installer_elf(self):
        gui = self.root / 'usr/bin/szpontinstall-gui'
        shutil.copy(self.kernel, gui)
        with self.assertRaisesRegex(RuntimeError, 'szpontinstall-gui: expected DT_NEEDED'):
            layout.verify_installer(self.root, False)
        self.link_client('', 'install_run', self.root / 'usr/lib/libX11.so')
        with self.assertRaisesRegex(RuntimeError, 'unexpected DT_NEEDED.*libX11'):
            layout.verify_installer(self.root, True)
        shutil.copy(self.kernel, self.engine)
        with self.assertRaisesRegex(RuntimeError, 'SONAME'):
            layout.verify_installer(self.root, True)
        self.engine.unlink()
        with self.assertRaises(SystemExit):
            self.package(True)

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
        for name in ('var/lib/xkb/server-0.xkm', 'var/log/Xorg.0.log'):
            (self.root / name).write_bytes(b'stale runtime data')
        for cli in (True, False):
            with self.subTest(cli=cli):
                self.package(cli)
                self.assertFalse((self.root / 'szpontinstall').exists())
                with tarfile.open(self.output) as live:
                    self.assertEqual(CLI_MANIFEST in live.getnames(), not cli)
                    if cli:
                        paths = {entry.path for entry in read_manifest(live, MAIN_MANIFEST)}
                        self.assertEqual(manifest_count(live, 'cli'), len(paths))
                    else:
                        desktop, subset = check_full_iso_manifests(live)
                        paths, base = set(desktop), set(subset)
                        self.assertEqual(manifest_count(live, 'desktop', full_iso=True), len(paths))
                        self.assertEqual(manifest_count(live, 'cli', full_iso=True), len(base))
                        self.assertTrue({b'bin/init', b'bin/login', b'bin/sh', b'usr/bin/rename', b'usr/bin/szpontinstall',
                                         b'lib/libszpontinstall.so'} <= base < paths)
                        self.assertFalse({b'usr/bin/startx', b'usr/bin/Xorg', b'usr/bin/szpontdesktop'} & base)
                    for name in ('rescue', 'newroot', 'run'):
                        self.assertIn(name.encode(), paths)
                        self.assertTrue(live.getmember(name).isdir())
                    self.assertIn(b'bin/login', paths)
                    self.assertIn(b'usr/bin/szpontinstall', paths)
                    self.assertIn(b'lib/libszpontinstall.so', paths)
                    self.assertGreater(live.getmember('lib/libszpontinstall.so').size, 0)
                    self.assertIn('etc/fstab', live.getnames())
                    self.assertNotIn(b'etc/fstab', paths)
                    self.assertNotIn(b'etc/szpontinstall.manifest', paths)
                    self.assertFalse(any(p.startswith((b'var/lib/xkb/', b'var/log/')) for p in paths))
                    self.assertFalse(any(name.startswith(('var/lib/xkb/', 'var/log/')) for name in live.getnames()))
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
                                 'lib/libc.so', 'lib/libm.so', 'lib/libszpontinstall.so', 'lib/extra.so.1'):
                        self.assertGreater(rescue.getmember(name).size, 0)
                    self.assertEqual(rescue.getmember('lib/extra.so').linkname, '/lib/extra.so.1')
                    self.assertIn(b'/bin/sh', rescue.extractfile('etc/ttys').read())
                    self.assertIn(b'x11_enable="NO"', rescue.extractfile('etc/rc.conf').read())
                    self.assertNotIn('usr/bin/szpontinstall', rescue.getnames())
                    rc = rescue.getmember('etc/rc')
                    self.assertTrue(rc.isfile())
                    self.assertEqual((rc.mode, rc.uid, rc.gid), (0o755, 0, 0))
                    expected = '#!/bin/sh\n' + ''.join(f'echo "{line}"\n' for line in RESCUE_HELP.splitlines())
                    self.assertEqual(rescue.extractfile(rc).read(), expected.encode())
                    for name in ('bin/sh', 'bin/cat', 'bin/ls', 'bin/mount'):
                        tool = rescue.getmember(name)
                        self.assertTrue(tool.isfile() and tool.size and tool.mode & 0o111, name)

    def archive_members(self):
        with tarfile.open(fileobj=io.BytesIO(), mode='w') as archive:
            for path in self.root.iterdir():
                archive.add(path, arcname=path.name, filter=fix_ownership)
            add_boot_dirs(archive)
            return archive.getmembers()

    def test_shared_manifest_reads(self):
        (self.root / 'etc/duży').write_bytes(b'x' * 65537)
        members = self.archive_members()
        with patch('builtins.open', wraps=open) as opened:
            main, cli = deployment_manifests(self.root, reversed(members), full_iso=True)
        reads = Counter(Path(call.args[0]).relative_to(self.root).as_posix()
                        for call in opened.call_args_list)
        files = {m.name for m in members if m.isfile() and m.name != 'etc/fstab'}
        self.assertEqual(reads, Counter(files))
        self.assertEqual(main, deployment_manifest(self.root, members))
        self.assertEqual(cli, deployment_manifest(self.root, cli_members(members)))

        # The full tree resolves this link, but CLI excludes its target.
        (self.root / 'lib/libm.so').unlink()
        (self.root / 'lib/libm.so').symlink_to('/usr/lib/libX11.so')
        members = self.archive_members()
        deployment_manifest(self.root, members)
        with self.assertRaisesRegex(ValueError, 'lib/libm.so.*missing target'):
            deployment_manifests(self.root, members, full_iso=True)

    def test_deployment_contract(self):
        add_library_targets(self.root)
        (self.root / MAX_PATH).mkdir(parents=True)
        (self.root / 'lib/libpthread.so').unlink(missing_ok=True)
        (self.root / 'lib/libpthread.so').symlink_to('libc.so')
        members = [m for m in self.archive_members() if m.name != 'etc/fstab']
        data = deployment_manifest(self.root, members)
        paths = [row[0].rstrip(b'\0') for row in self.records(data, b'SZDEP001', '<15x256s105x')]
        self.assertIn(os.fsencode(MAX_PATH), paths)
        for chain, valid in depth_cases():
            with self.subTest(depth=len(chain)):
                dirs = [tarfile.TarInfo(name) for name in chain]
                for item in dirs:
                    item.type = tarfile.DIRTYPE
                if valid:
                    deployment_manifest(self.root, members + dirs)
                else:
                    with self.assertRaisesRegex(ValueError, 'invalid or duplicate install path'):
                        deployment_manifest(self.root, members + dirs)
        for path in BOOT_PATHS:
            item = copy(next(m for m in members if m.name == path))
            changed = [m for m in members if m.name != path] + [item]
            for mode, uid, gid, reason in BOOT_CASES:
                with self.subTest(path=path, mode=oct(mode), uid=uid, gid=gid):
                    item.mode, item.uid, item.gid = mode, uid, gid
                    if reason is None:
                        deployment_manifest(self.root, changed)
                    else:
                        with self.assertRaisesRegex(ValueError, f'^{path}: .*{reason}'):
                            deployment_manifest(self.root, changed)
        for library, target, reason in LIBRARY_CASES:
            with self.subTest(library=library, target=target):
                link = tarfile.TarInfo(library)
                link.type = tarfile.SYMTYPE
                link.linkname = target
                changed = [m for m in members if m.name != library] + [link]
                if reason is None:
                    deployment_manifest(self.root, changed)
                else:
                    with self.assertRaisesRegex(ValueError, reason) as error:
                        deployment_manifest(self.root, changed)
                    self.assertIn(library, str(error.exception))
                    self.assertIn('target ', str(error.exception))
        link = tarfile.TarInfo('lib/libm.so')
        link.type, link.linkname, link.mode = tarfile.SYMTYPE, 'dir/runtime.1', 0o777
        for path, mode, uid, gid, reason in library_metadata_cases():
            with self.subTest(path=path, mode=oct(mode), uid=uid, gid=gid):
                changed_item = copy(next(m for m in members if m.name == path))
                changed_item.mode, changed_item.uid, changed_item.gid = mode, uid, gid
                changed = [m for m in members if m.name not in (link.name, path)] + [link, changed_item]
                if reason is None:
                    deployment_manifest(self.root, changed)
                else:
                    with self.assertRaisesRegex(ValueError, reason):
                        deployment_manifest(self.root, changed)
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
        (self.root / 'lib/extra.so.1').unlink()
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

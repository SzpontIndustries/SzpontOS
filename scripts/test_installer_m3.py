#!/usr/bin/env python3
"""Host-only M3 stage timing and artifact attribution."""
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import errno
import hashlib
from io import StringIO
from itertools import product
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
from unittest.mock import ANY, DEFAULT, MagicMock, Mock, call, patch

import disk_test
from persistent_test_artifacts import SAVED_VARS, qualification_artifacts
import run_installer_qemu as launcher
from run_installer_qemu import locked_directory
import test_installer_uefi as installer
import test_partitions
import test_persistent_cli as persistent
import test_persistent_desktop as desktop
import uefi_tools


def existing_nodes_hint(disk):
    return ('Back up your data first. Choose another empty disk for installation.\n'
            f'Next step: szpontinstall --inspect --disk {disk}\n'
            'Only if inspection recommends it, run --verify-all from the original installation ISO.\n'
            'Use the installed profile. Desktop requires the full ISO.')


def make_firmware(folder):
    pair = folder / 'code.fd', folder / 'template.fd'
    for path in pair:
        path.write_bytes(path.name.encode())
    return uefi_tools.firmware_pair(*pair)


class PersistentArtifacts(unittest.TestCase):
    images = ('system.raw', 'OVMF_VARS.fd', SAVED_VARS)
    evidence = ('live.log', 'first.json', 'verified.ppm', 'installer.serial.log', 'other.raw')

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.iso = Path(temp.name) / 'live.iso'
        self.iso.touch()
        self.machine = self.iso.parent / 'installer'
        self.machine.mkdir()
        self.populate(self.machine)

    def populate(self, directory):
        for name in self.images + self.evidence:
            (directory / name).write_text(name)

    def check_released(self, directory, *, retained=True):
        with locked_directory(directory, create=False):
            expected = self.evidence + (self.images if retained else ())
            self.assertCountEqual(os.listdir(directory), expected)
            for name in expected:
                self.assertEqual((directory / name).read_text(), name)
        for name in self.images:
            self.assertEqual((self.machine / name).read_text(), name)

    def test_success_and_keep_images(self):
        directories = set()
        for desktop, keep in product((False, True), repeat=2):
            with self.subTest(desktop=desktop, keep=keep), redirect_stdout(StringIO()) as output:
                with qualification_artifacts(self.iso, desktop=desktop, keep_images=keep) as directory:
                    self.assertEqual(directory.parent, self.iso.parent)
                    self.assertNotIn(directory, directories)
                    directories.add(directory)
                    self.assertIn(str(directory), output.getvalue())
                    self.populate(directory)
                    with self.assertRaisesRegex(SystemExit, 'already in use'):
                        with locked_directory(directory, create=False):
                            self.fail('qualification directory was not locked')
                self.check_released(directory, retained=keep)

    def test_failure_and_interruption(self):
        for error, desktop in product((RuntimeError, KeyboardInterrupt, SystemExit), (False, True)):
            with self.subTest(error=error, desktop=desktop), redirect_stdout(StringIO()), redirect_stderr(StringIO()) as err:
                with self.assertRaisesRegex(error, 'guest stopped'):
                    with qualification_artifacts(self.iso, desktop=desktop) as directory:
                        self.populate(directory)
                        raise error('guest stopped')
                self.assertIn(str(directory), err.getvalue())
                self.check_released(directory)

    def test_linked_image_prevents_removal_of_any_image(self):
        for link, name, desktop in product((os.symlink, os.link), self.images, (False, True)):
            with self.subTest(link=link, name=name, desktop=desktop), redirect_stdout(StringIO()), redirect_stderr(StringIO()):
                with self.assertRaisesRegex(RuntimeError, name):
                    with qualification_artifacts(self.iso, desktop=desktop) as directory:
                        self.populate(directory)
                        image = directory / name
                        image.unlink()
                        link(self.machine / name, image)
                self.check_released(directory)

    def test_replaced_directory_does_not_redirect_cleanup(self):
        with redirect_stdout(StringIO()), redirect_stderr(StringIO()):
            with self.assertRaisesRegex(RuntimeError, 'directory changed'):
                with qualification_artifacts(self.iso) as directory:
                    self.populate(directory)
                    original = directory.rename(self.iso.parent / 'original')
                    directory.symlink_to(self.machine)
            self.check_released(original)


class CliDocument(unittest.TestCase):
    draft = 'Zażółć gęślą jaźń\nWersja 1\n'.encode()
    updated = 'Zażółć gęślą jaźń\nSzpontOS\n'.encode()

    def test_hostile_name_diagnostic_preserves_phase_and_path(self):
        with self.assertRaises(RuntimeError) as error:
            disk_test.check_persistent_bytes('third', b'/bad-\xff\n\x1b.new', b'', b'x')
        self.assertEqual(str(error.exception).encode('utf-8'),
                         br'third boot: /bad-\udcff\n\x1b.new: extra data: expected=0 actual=1 first differing byte offset=0')

    def check(self, phase, data, *, meta=('regular', 0o600, 1000, 1000), temp=False, size=None):
        listing = b'/2/40755/0/0/.//\n/3/40755/0/0/..//\n/4/100600/1000/1000/cli-check.txt/36/\n'
        if temp:
            listing += b'/5/100600/1000/1000/cli-check.txt.new/0/\n'

        def stream(root, operation, path, limit, consume, *args):
            payload = {'cat': data, 'ls -p': listing}[operation]
            if operation == 'cat':
                self.assertEqual(limit, len(self.updated) + 1)
                payload = payload[:limit]
            consume(payload[:3])
            consume(payload[3:])

        stat = (4, *meta, f'Size: {len(data) if size is None else size}\nLinks: 1\n')
        with patch.object(installer, 'inode', return_value=stat), patch.object(installer, 'stream_debugfs', stream):
            installer.check_cli_document('root.img', phase)

    def test_versions_and_byte_offsets(self):
        for phase, data in [('first', self.draft), ('second', self.updated), ('third', self.updated)]:
            self.check(phase, data)
        for phase, data, offset in [('first', self.updated, self.draft.index(b'W')),
                                    ('second', self.draft, self.updated.index(b'S')),
                                    ('third', self.updated[:3] + b'!' + self.updated[4:], 3),
                                    ('third', self.updated[:-1], len(self.updated) - 1),
                                    ('third', self.updated + b'extra', len(self.updated))]:
            kind = ('truncated' if len(data) < len(self.updated) else
                    'extra data' if len(data) > len(self.updated) else 'content changed')
            with self.subTest(phase=phase, data=data), self.assertRaisesRegex(
                    RuntimeError, f'{phase} boot: /home/szpont/Documents/cli-check.txt: '
                    f'{kind}: expected={len(self.updated)} actual={len(data)} '
                    f'first differing byte offset={offset}$'):
                self.check(phase, data)

    def test_early_difference_stops_before_next_chunk(self):
        def stream(root, operation, path, limit, consume):
            self.assertEqual(limit, 37)
            consume(b'X')
            self.fail('continued after mismatch')

        stat = (4, 'regular', 0o600, 1000, 1000, 'Size: 8589934592\n')
        with patch.object(installer, 'inode', return_value=stat), patch.object(installer, 'stream_debugfs', stream), \
                self.assertRaisesRegex(RuntimeError, 'content changed: expected=36 actual=8589934592 first differing byte offset=0$'):
            installer.check_cli_document('root.img', 'third')

    def test_third_boot_requires_metadata_and_no_temp(self):
        for meta in [('symlink', 0o600, 1000, 1000), ('regular', 0o640, 1000, 1000),
                     ('regular', 0o600, 0, 1000), ('regular', 0o600, 1000, 0)]:
            with self.subTest(meta=meta), self.assertRaisesRegex(RuntimeError, 'third boot: .*regular 0600'):
                self.check('third', self.updated, meta=meta)
        with self.assertRaisesRegex(RuntimeError, 'third boot: .*actual=99'):
            self.check('third', self.updated, size=99)
        with self.assertRaisesRegex(RuntimeError, 'third boot: .*cli-check.txt.new'):
            self.check('third', self.updated, temp=True)

    def test_inode_diagnostics_include_phase_path_and_links(self):
        path = '/home/szpont/Documents/cli-check.txt'
        with patch.object(disk_test, 'inode', return_value=(7, 'regular', 0o600, 1000, 1000,
                                                            'Size: 1\nLinks: 2\n')):
            with self.assertRaisesRegex(RuntimeError, rf'third boot: {path}: Links expected 1'):
                disk_test.check_cli_inode('root.img', 'third', path)

    def test_inode_replacement_and_persistence_contract(self):
        path = '/home/szpont/.config/szpontos/appearance.conf'
        with patch.object(disk_test, 'inode', side_effect=[
                (11, 'regular', 0o600, 1000, 1000, 'Links: 1\n'),
                (12, 'regular', 0o600, 1000, 1000, 'Links: 1\n'),
                (12, 'regular', 0o600, 1000, 1000, 'Links: 1\n')]):
            first = disk_test.check_cli_inode('root.img', 'first', path)
            second = disk_test.check_cli_inode('root.img', 'second', path, first, replace=True)
            self.assertEqual(disk_test.check_cli_inode('root.img', 'third', path, second), 12)


class GuestArtifacts(unittest.TestCase):
    def setUp(self):
        self.build = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.launch = self.enterContext(patch('disk_test.subprocess.Popen'))
        self.launch.return_value.communicate.return_value = (b'\xfftail\r\n', None)
        self.enterContext(patch('disk_test.guest_versions', return_value={'revision': 'abc'}))
        self.enterContext(patch.object(installer.Guest, 'until', return_value='ready'))

    def bios(self):
        return installer.Guest(self.build / 'boot.iso', 'test', [], 512)

    def uefi(self):
        return installer.UefiGuest(self.build, 'disk', 'vars', 'code', 4, 'test')

    def test_replace_hardlinks_with_complete_private_files(self):
        original = self.build / 'original'
        original.write_bytes(b'old')
        for factory, stem in ((self.bios, 'partitions-test'), (self.uefi, 'uefi-4cpu-test')):
            with self.subTest(stem=stem):
                log = self.build / (stem + '.log')
                config = log.with_suffix('.json')
                for path in (log, config):
                    path.hardlink_to(original)
                with factory() as guest:
                    guest.output.extend(b'boot\x00')
                    self.assertEqual(log.read_bytes(), b'old')
                    metadata = json.loads(config.read_bytes())
                    self.assertEqual(metadata['command'], self.launch.call_args.args[0])
                    self.assertEqual(metadata['revision'], 'abc')
                    self.assertEqual(config.read_bytes(), (json.dumps(metadata, indent=2) + '\n').encode())
                self.assertEqual(log.read_bytes(), b'boot\x00\xfftail\r\n')
                self.assertEqual(original.read_bytes(), b'old')
                for path in (log, config):
                    self.assertEqual(path.stat().st_mode & 0o077, 0)

    def test_refuse_symlink_and_fifo(self):
        target = self.build / 'target'
        target.write_bytes(b'untouched')
        config = self.build / 'uefi-4cpu-test.json'
        config.symlink_to(target)
        with self.assertRaisesRegex(OSError, 'non-regular'):
            self.uefi()
        self.launch.assert_not_called()
        self.assertTrue(config.is_symlink())
        self.assertEqual(target.read_bytes(), b'untouched')

        log = self.build / 'partitions-test.log'
        os.mkfifo(log)
        # A reader keeps a regression to direct writes from hanging the suite.
        reader = os.open(log, os.O_RDONLY | os.O_NONBLOCK)
        self.addCleanup(os.close, reader)
        with self.assertRaisesRegex(OSError, 'non-regular'), self.bios():
            pass
        self.assertTrue(log.is_fifo())
        self.assertEqual(os.read(reader, 1), b'')
        self.assertEqual(set(self.build.iterdir()), {target, config, log, log.with_suffix('.json')})

    def test_partial_write_preserves_metadata(self):
        config = self.build / 'partitions-test.json'
        config.write_bytes(b'{}\n')
        tmp = tempfile.NamedTemporaryFile(dir=self.build, delete=False)
        write = tmp.write

        def fail(data):
            write(data[:5])
            raise OSError('disk full')

        with patch.object(tempfile, 'NamedTemporaryFile', return_value=tmp), \
                patch.object(tmp, 'write', side_effect=fail), self.assertRaisesRegex(OSError, 'disk full'):
            self.bios()
        self.launch.assert_not_called()
        self.assertEqual(config.read_bytes(), b'{}\n')
        self.assertEqual(list(self.build.iterdir()), [config])

    def test_failed_replace_preserves_log_and_scenario_error(self):
        guest = self.uefi()
        guest.log.write_bytes(b'previous')
        failure = RuntimeError('scenario failed')
        stderr = StringIO()
        with patch('disk_test.os.replace', side_effect=OSError('replace failed')), \
                redirect_stderr(stderr), self.assertRaises(RuntimeError) as caught, guest:
            raise failure
        self.assertIs(caught.exception, failure)
        self.assertIn(str(guest.log), stderr.getvalue())
        self.assertIn('replace failed', stderr.getvalue())
        self.assertEqual(guest.log.read_bytes(), b'previous')
        self.assertEqual(set(self.build.iterdir()), {guest.log, guest.log.with_suffix('.json')})


class RescueArchive(unittest.TestCase):
    def setUp(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.rescue = folder / 'rescue.tar'
        self.size = installer.MIB + 17
        self.rescue.write_bytes(bytes(self.size))
        archive = folder / 'initramfs.tar'
        with tarfile.open(archive, 'w') as live:
            live.add(self.rescue, arcname='szpontinstall/initramfs.tar')
        self.live = self.enterContext(tarfile.open(archive))

    def test_identical_with_partial_final_block(self):
        installer.check_rescue_archive(self.rescue, self.live)

    def test_payload_stops_at_first_changed_block(self):
        item = self.live.getmember('szpontinstall/initramfs.tar')

        def stream(root, operation, path, limit, consume):
            self.assertEqual((operation, path, limit), ('cat', '/' + item.name, self.size + 1))
            consume(bytes(8192))
            consume(b'x')
            self.fail('continued after payload mismatch')

        with patch.object(installer, 'stream_debugfs', stream), self.assertRaisesRegex(
                RuntimeError, rf'^installed payload: /{item.name}: content changed: '
                rf'expected={self.size} actual={self.size} first differing byte offset=8192$'):
            installer.check_payload_file('root.img', 'installed payload', self.live, item, f'Size: {self.size}')

    def test_size_mismatch_before_extraction(self):
        with patch.object(self.live, 'extractfile') as extract:
            for size in (self.size - 1, self.size + 1):
                os.truncate(self.rescue, size)
                with self.assertRaisesRegex(RuntimeError, f'size {size} bytes, expected {self.size}'):
                    installer.check_rescue_archive(self.rescue, self.live)
            extract.assert_not_called()

    def test_first_difference_at_edges_and_block_boundary(self):
        for offset in (self.size - 1, installer.MIB, installer.MIB - 1, 0):
            with self.subTest(offset=offset):
                # Keep later differences to verify that the earliest one wins.
                with self.rescue.open('r+b') as disk:
                    disk.seek(offset)
                    disk.write(b'\xff')
                with self.assertRaisesRegex(RuntimeError, f'content changed: expected={self.size} actual={self.size} first differing byte offset={offset}$'):
                    installer.check_rescue_archive(self.rescue, self.live)


class SyncUtility(unittest.TestCase):
    def test_raw_flush_result(self):
        root = Path(__file__).resolve().parents[1]
        binary = Path(self.enterContext(tempfile.TemporaryDirectory())) / 'sync'
        subprocess.run([*uefi_tools.host_cc(), '-Wall', '-Wextra', '-Dsyscall=test_syscall', 'userland/bin/sync.c',
                        'scripts/tests/sync_syscall.c', '-o', binary], cwd=root, check=True)
        env = dict(os.environ, LC_ALL='C')
        env.pop('SYNC_TEST_EIO', None)
        ok = subprocess.run([binary], env=env, capture_output=True, check=True)
        self.assertEqual(ok.stderr, b'')
        failed = subprocess.run([binary], env=dict(env, SYNC_TEST_EIO='1'), capture_output=True)
        self.assertEqual(failed.returncode, 1)
        self.assertEqual(failed.stderr, f'sync: {os.strerror(errno.EIO)}\n'.encode())


class InstallationNeighbor(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = self.folder / 'boot.iso'
        self.neighbor = self.folder / 'neighbor.img'
        self.neighbor.write_bytes(b'neighbor')
        self.enterContext(redirect_stdout(StringIO()))
        self.enterContext(patch.object(installer, 'adjacent_disk', return_value=self.neighbor))
        self.enterContext(patch.object(installer, 'blank', side_effect=lambda path: path.write_bytes(bytes(16))))
        self.factory = self.enterContext(patch.object(installer, 'Guest'))
        self.session = self.factory.return_value
        self.guest = self.session.__enter__.return_value
        self.guest.log = self.folder / 'actual.log'

    def test_write_fault_timeout_and_final_byte_changed_at_exit(self):
        refusal = MagicMock()
        refusal.__enter__.return_value.command.return_value = f'{installer.EXISTING_NODES}\n{installer.ABORTED}'
        self.factory.side_effect = [refusal, self.session]
        failure = TimeoutError('GPT timed out')
        self.guest.command.side_effect = failure
        self.session.__exit__.side_effect = lambda *args: installer.flip_byte(self.neighbor, 7)
        reads = []
        with patch.object(installer, 'run'), patch.object(installer, 'SIZE', 16), \
                installer.image_integrity.collect_reads(reads), self.assertRaises(TimeoutError) as error:
            installer.failures(self.iso, self.folder)
        self.assertIs(error.exception, failure)
        self.assertEqual(failure.__notes__, [f'--install gpt: modified neighbor.img (/dev/sdb) whole disk [0, 8): '
                                           f'{self.guest.log}'])
        self.assertNotIn(str(self.folder / 'target-gpt.img'), [read['path'] for read in reads])

    def test_wizard_startup_failure_and_missing_neighbor(self):
        failure = RuntimeError('startup failed')

        def startup():
            self.neighbor.unlink()
            raise failure

        self.session.__enter__.side_effect = startup
        with self.assertRaises(RuntimeError) as error:
            installer.wizard_gpt_failure(self.iso, self.folder, 'desktop')
        self.assertIs(error.exception, failure)
        note, = failure.__notes__
        self.assertIn('desktop wizard GPT failure: neighbor.img (/dev/sdb) stat failed', note)
        self.assertIn(str(self.folder / 'partitions-installer-wizard-gpt.log'), note)

    def test_desktop_iso_shutdown_failure_and_truncation(self):
        failure = OSError('shutdown failed')
        image = self.folder / 'installed.img'

        def shutdown():
            image.write_bytes(b'installed')
            self.neighbor.write_bytes(b'neigh')
            raise failure

        self.guest.command.return_value = '2) Desktop'
        self.guest.poweroff.side_effect = shutdown
        with patch.object(installer, 'check_manifest_refusal'), patch.object(installer, 'check_wizard_progress'), \
                self.assertRaises(OSError) as error:
            installer.desktop_iso_wizard(self.iso, image, self.folder, 'cli')
        self.assertIs(error.exception, failure)
        note, = failure.__notes__
        self.assertIn('cli installation from desktop ISO: modified neighbor.img (/dev/sdb) image size 8 -> 5', note)
        self.assertIn(str(self.guest.log), note)
        self.assertNotIn(image.name, note)


class CopyInterruption(unittest.TestCase):
    start = 8 * 512
    end = start + installer.MIB + 512

    def rescue(self, *, writes=(), truncate=False, change_neighbor=False):
        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(StringIO()), patch.multiple(
                installer, Guest=DEFAULT, UefiGuest=DEFAULT, prepared_gpt=DEFAULT, blank=DEFAULT,
                adjacent_disk=DEFAULT) as mocks:
            folder = Path(tmp)
            neighbor = folder / 'neighbor.img'
            neighbor.write_bytes(b'adjacent disk')
            mocks['adjacent_disk'].return_value = neighbor
            image = folder / 'target.img'
            with image.open('wb') as disk:
                disk.truncate(self.end + 512)
                disk.seek(self.start + 1024 + 56)
                disk.write(b'\x53\xef\0\0')
            mocks['prepared_gpt'].return_value = [(1, 8, 'esp'), (8, self.end // 512, 'root')]
            live = mocks['Guest'].return_value.__enter__.return_value
            live.interrupt_at.return_value = '\n'.join((*installer.SYSTEM_STAGES[:-2], 'Copied: 1/2 entries',
                                                      f'SZPONTINSTALL_TEST: {installer.COPY_STOP}'))
            uefi = mocks['UefiGuest'].return_value
            guest = uefi.__enter__.return_value
            guest.boot = ('[BOOT] Cannot mount /dev/sdb2 on /newroot for PARTUUID=root '
                          f'(Read-only file system); using rescue\n{disk_test.RESCUE_HELP}')
            guest.command.side_effect = ['rootfs on / type ramfs', 'SzpontOS']

            def shutdown(*args):
                if change_neighbor:
                    installer.flip_byte(neighbor, 0)
                for offset in writes:
                    installer.flip_byte(image, offset)
                if truncate:
                    os.truncate(image, self.end - 1)

            uefi.__exit__.side_effect = shutdown
            installer.interruption_case(folder / 'boot.iso', folder, *make_firmware(folder), 'copy', installer.COPY_STOP)
            mocks['UefiGuest'].assert_called_once()
            uefi.__exit__.assert_called_once()

    def test_unchanged_root(self):
        self.rescue()

    def test_write_within_root(self):
        for offset in (self.start, self.start + 8192, self.end - 1):
            with self.subTest(offset=offset), self.assertRaisesRegex(RuntimeError, 'rescue modified incomplete Ext2 root'):
                self.rescue(writes=[offset])

    def test_writes_outside_root(self):
        for offset, area in ((512, 'before root'), (self.start - 1, 'before root'),
                             (self.end, 'after root'), (self.end + 511, 'after root')):
            with self.subTest(offset=offset), self.assertRaisesRegex(RuntimeError, f'copy: .*sdb.*{area}'):
                self.rescue(writes=[offset])

    def test_neighbor_write(self):
        with self.assertRaisesRegex(RuntimeError, 'copy: .*sda.*whole disk'):
            self.rescue(change_neighbor=True)

    def test_truncated_root(self):
        with self.assertRaisesRegex(RuntimeError, f'copy: .*sdb.*image size .* -> {self.end - 1}'):
            self.rescue(truncate=True)


class CommitInterruption(unittest.TestCase):
    def exercise(self, fault=None, *, control=False):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(redirect_stdout(StringIO()))
        mocks = self.enterContext(patch.multiple(
            installer, Guest=DEFAULT, UefiGuest=DEFAULT, blank=DEFAULT, adjacent_disk=DEFAULT,
            inspect=DEFAULT, inspect_from_iso=DEFAULT, check_all_output=DEFAULT, check_iso_cleanup=DEFAULT,
            check_diagnosis=DEFAULT, check_disk_boot=DEFAULT))
        neighbor = folder / 'neighbor.img'
        neighbor.write_bytes(b'neighbor')
        mocks['adjacent_disk'].return_value = neighbor
        image = folder / 'target.img'
        original = folder / 'root.img'
        root = dict(start=8, end=8 + 8192 - 1, partuuid='original')
        mocks['inspect'].return_value = [{}, root]
        live = mocks['Guest'].return_value.__enter__.return_value
        live.command.return_value = '\n'.join(installer.STAGES)
        live.interrupt_at.return_value = '\n'.join((*installer.SYSTEM_STAGES,
                                                   f'SZPONTINSTALL_TEST: {installer.COMMIT_STOP}'))
        uefi = mocks['UefiGuest'].return_value
        guest = uefi.__enter__.return_value
        guest.boot = (f'[BOOT] missing {installer.MARKER} for PARTUUID=original; using rescue\n'
                      f'{disk_test.RESCUE_HELP}')
        guest.command.side_effect = ['rootfs on / type ramfs', 'SzpontOS']
        with original.open('wb') as disk:
            disk.truncate(4 * installer.MIB)
        disk_test.run('mke2fs', '-q', '-t', 'ext2', original)
        fstab = folder / 'fstab'
        fstab.write_text('PARTUUID=original / ext2 rw 0 1\n')
        fstab.chmod(0o644)
        for command in ('mkdir /etc', f'write {fstab} /etc/fstab'):
            disk_test.run('debugfs', '-w', '-R', command, original, capture_output=True)
        start = root['start'] * 512
        data = original.read_bytes()
        image.write_bytes(bytes(start) + data + bytes(512))

        def shutdown(*args):
            if fault == 'esp':
                installer.flip_byte(image, start - 1)
            elif fault == 'backup-gpt':
                installer.flip_byte(image, start + len(data))
            elif fault == 'neighbor':
                installer.flip_byte(neighbor, 0)
            elif fault == 'marker':
                updated = folder / 'updated.img'
                updated.write_bytes(data)
                disk_test.run('debugfs', '-w', '-R', f'write {fstab} {installer.MARKER}', updated, capture_output=True)
                with image.open('r+b') as disk:
                    disk.seek(start)
                    disk.write(updated.read_bytes())
            elif fault == 'fstab':
                installer.flip_byte(image, start + data.index(b'original'))
            else:
                # A changed mount count is legal; a dirty superblock is not.
                installer.flip_byte(image, start + 1024 + (58 if fault == 'dirty' else 52))

        uefi.__exit__.side_effect = shutdown
        extract = self.enterContext(patch.object(installer, 'extract', wraps=disk_test.extract))
        name, stop = ('control', None) if control else ('before-commit', installer.COMMIT_STOP)
        installer.interruption_case(folder / 'boot.iso', folder, *make_firmware(folder), name, stop)
        mocks['UefiGuest'].assert_called_once()
        uefi.__exit__.assert_called_once()
        if control:
            mocks['check_disk_boot'].assert_called_once_with(guest, 'original', '/dev/sdb2')
            extract.assert_not_called()
        else:
            extract.assert_called_once_with(image, root, ANY)
            snapshot = extract.call_args.args[2]
            self.assertNotEqual(snapshot, original)
            self.assertEqual(snapshot.read_bytes(), image.read_bytes()[start:start + len(data)])

    def test_fresh_root_after_shutdown(self):
        self.exercise()

    def test_writes_outside_root(self):
        for fault, area in (('esp', 'before root'), ('backup-gpt', 'after root')):
            with self.subTest(fault=fault), self.assertRaisesRegex(RuntimeError, f'before-commit: .*sdb.*{area}'):
                self.exercise(fault)

    def test_neighbor_write(self):
        with self.assertRaisesRegex(RuntimeError, 'before-commit: .*sda.*whole disk'):
            self.exercise('neighbor')

    def test_dirty_root(self):
        with self.assertRaisesRegex(RuntimeError, 'before-commit: .*unclean volume'):
            self.exercise('dirty')

    def test_structure_failure(self):
        with patch.object(disk_test, 'check_ext2_structure', side_effect=subprocess.CalledProcessError(4, 'e2fsck')), \
                self.assertRaisesRegex(RuntimeError, 'before-commit: .*e2fsck'):
            self.exercise()

    def test_changed_fstab(self):
        with self.assertRaisesRegex(RuntimeError, 'before-commit: .*incorrect installed fstab'):
            self.exercise('fstab')

    def test_unexpected_commit(self):
        with self.assertRaisesRegex(RuntimeError, r'(?s)before-commit: .*szpontinstall\.commit'):
            self.exercise('marker')

    def test_control_boot(self):
        self.exercise(control=True)


class FstabRescue(unittest.TestCase):
    def exercise(self, fault=None, *, name='fstab'):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(redirect_stdout(StringIO()))
        root = folder / 'root.img'
        with root.open('wb') as disk:
            disk.truncate(4 * installer.MIB)
        disk_test.run('mke2fs', '-q', '-t', 'ext2', root)
        source = folder / 'source'
        disk_test.run('debugfs', '-w', '-R', 'mkdir /etc', root, capture_output=True)
        files = {installer.FSTAB: b'PARTUUID=original / ext2 rw 0 1\n',
                 installer.MARKER: installer.PREFIX + b'original\n'}
        rejected = ('missing', 'partuuid', 'ext4', 'duplicate', 'symlink')
        if name == 'commit':
            rejected = ('missing', 'uid', 'gid', 'mode', 'partuuid', 'etc-symlink',
                        *installer.DUAL_CASES, 'partuuid-init')
            disk_test.run('debugfs', '-w', '-R', 'mkdir /bin', root, capture_output=True)
            files[installer.INIT] = b'init bytes'
        if name == 'library':
            rejected = ('missing-library', 'library-cycle', 'library-escape', 'empty-library',
                        'library-directory', 'library-17-links', *installer.LIBRARY_METADATA_CASES)
            disk_test.run('debugfs', '-w', '-R', 'mkdir /lib', root, capture_output=True)
            files.update({'/lib/libc.so': b'libc', '/lib/libm.so': b'libm'})
        for path, data in files.items():
            source.write_bytes(data)
            source.chmod(0o644)
            disk_test.run('debugfs', '-w', '-R', f'write {source} {path}', root, capture_output=True)
        image = folder / 'disk.img'
        start = 4096
        image.write_bytes(bytes(start) + root.read_bytes() + bytes(512))
        parts = [{}, dict(start=start // 512, end=(start + root.stat().st_size) // 512 - 1, partuuid='original')]
        mocks = self.enterContext(patch.multiple(
            installer, UefiGuest=DEFAULT, partitions=DEFAULT, inspect_from_iso=DEFAULT,
            check_disk_boot=DEFAULT, check_rescue=DEFAULT))
        mocks['partitions'].return_value = parts
        uefi = mocks['UefiGuest']
        checked = []
        structure = disk_test.check_ext2_structure

        def shutdown(*args):
            _, candidate, _, _, _, phase = uefi.call_args.args
            if phase == f'installer-{name}-{rejected[0]}' and fault == 'dirty':
                installer.flip_byte(candidate, start + 1024 + 58)
            elif name == 'commit' and phase == f'installer-commit-{fault}':
                # Restoring the original marker undoes just the selected mutation.
                replacement = root
                if fault == 'etc-symlink':
                    replacement = folder / 'changed.img'
                    installer.extract(candidate, parts[1], replacement)
                    marker = '/real-etc/szpontinstall.commit'
                    for command in (f'rm {marker}', f'symlink {marker} fstab'):
                        disk_test.run('debugfs', '-w', '-R', command, replacement, capture_output=True)
                with candidate.open('r+b') as disk:
                    disk.seek(start)
                    disk.write(replacement.read_bytes())
            elif phase == 'installer-library-library-cycle' and fault in files:
                installer.flip_byte(candidate, candidate.read_bytes().index(files[fault], start))
            elif fault == 'repair' and phase in ('installer-fstab-ext4', 'installer-library-library-17-links'):
                if name == 'library':
                    # Keep the initial link and directory alias; shorten only the tail.
                    installer.mutate_library(root, 'library-16-links')
                with candidate.open('r+b') as disk:
                    disk.seek(start)
                    disk.write(root.read_bytes())

        def verify(snapshot):
            if uefi.called and snapshot.parent == uefi.call_args.args[1].parent:
                checked.append(uefi.call_args.args[-1])
                if fault == 'structure':
                    raise subprocess.CalledProcessError(4, 'e2fsck')
            structure(snapshot)

        uefi.return_value.__exit__.side_effect = shutdown
        with patch.object(disk_test, 'check_ext2_structure', side_effect=verify):
            installer.rescue_variants(folder / 'boot.iso', image, folder, parts, *make_firmware(folder), name=name)
        self.assertEqual(checked, [f'installer-{name}-{case}' for case in rejected])
        self.assertEqual(uefi.call_count, len(rejected) + 1)
        mocks['check_disk_boot'].assert_called_once_with(uefi.return_value.__enter__.return_value,
                                                       'original', '/dev/sda2')
        self.assertEqual(mocks['check_rescue'].call_count, len(rejected))

    def test_rejected_commits_and_valid_boot(self):
        self.exercise(name='commit')

    def test_commit_changes_at_shutdown(self):
        for case, reason in (('missing', 'expected absent, got present'),
                             ('uid', 'changed UID: expected 1000, got 0'),
                             ('gid', 'changed GID: expected 1000, got 0'),
                             ('mode', 'changed mode: expected 0600, got 0644'),
                             ('partuuid', 'changed contents'),
                             ('etc-symlink', 'changed type: expected regular, got symlink')):
            path = '/real-etc' if case == 'etc-symlink' else '/etc'
            error = rf'commit-{case}: root check after rescue failed: {path}/szpontinstall\.commit: {reason}'
            with self.subTest(case=case), self.assertRaisesRegex(RuntimeError, error):
                self.exercise(case, name='commit')

    def test_rejected_libraries_and_16_link_boot(self):
        self.exercise(name='library')

    def test_rescue_shortened_library_chain(self):
        with self.assertRaisesRegex(RuntimeError, 'library-17-links: .*expected symlink /lib/step13 '):
            self.exercise('repair', name='library')

    def test_library_damage_after_shutdown(self):
        for fault, reason in (('dirty', 'missing-library: .*unclean volume'),
                              ('structure', 'missing-library: .*e2fsck'),
                              (installer.FSTAB, 'library-cycle: .*incorrect installed fstab'),
                              (installer.MARKER, 'library-cycle: .*incorrect installation commit')):
            with self.subTest(fault=fault), self.assertRaisesRegex(RuntimeError, reason):
                self.exercise(fault, name='library')

    def test_rejected_variants_and_valid_boot(self):
        self.exercise()

    def test_dirty_after_shutdown(self):
        with self.assertRaisesRegex(RuntimeError, 'fstab-missing: .*unclean volume'):
            self.exercise('dirty')

    def test_structure_failure(self):
        with self.assertRaisesRegex(RuntimeError, 'fstab-missing: .*e2fsck'):
            self.exercise('structure')

    def test_rescue_repaired_fstab(self):
        with self.assertRaisesRegex(RuntimeError, 'fstab-ext4: .*fstab contents'):
            self.exercise('repair')


class TwoDiskRescue(unittest.TestCase):
    size = 3 * installer.MIB
    root_start = installer.MIB + 512
    root_end = size - 33 * 512 - 1  # Last writable byte, before backup GPT.
    boots = (('unique', None, 'root'), ('primary', installer.MBR_CASES[0], 'inventory'))

    def boot(self, case='duplicate', device=None, offset=None, *, inventory=None, geometry=None, resize=-1):
        self.output = StringIO()
        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(self.output), patch.multiple(
                installer, UefiGuest=DEFAULT, root_guid_cases=DEFAULT, spare_gpt=DEFAULT,
                sparse_copy=DEFAULT) as mocks:
            folder = Path(tmp)
            image = folder / 'installed.img'
            if geometry is None:
                geometry = {'start': self.root_start // 512, 'end': self.root_end // 512}
            parts = [{'partuuid': 'esp'}, {'partuuid': 'root', **geometry}]
            mocks['root_guid_cases'].return_value = [(case, 'disk', 'esp', 'root' if case == 'duplicate' else 'other')]

            def prepare(source, target, *ids):
                with target.open('wb') as disk:
                    disk.write(target.name.encode())
                    disk.truncate(self.size)

            mocks['sparse_copy'].side_effect = mocks['spare_gpt'].side_effect = prepare
            session = mocks['UefiGuest'].return_value
            guest = session.__enter__.return_value
            scenario = installer.duplicate_root_rescue
            self.launch = mocks['UefiGuest']
            label, prefix = 'root PARTUUID', 'root'
            reason = '[BOOT] Ambiguous root PARTUUID; using rescue'
            responses = []
            if inventory:
                scenario = installer.incomplete_inventory_rescue
                label, prefix = 'block inventory', 'inventory'
                reason = ('[BOOT] Incomplete block inventory at /dev/sda: cannot establish '
                          'partition identity: incomplete partition scan; using rescue')
                responses.append(inventory[2])
            guest.log = folder / f'installer-{prefix}-{case}.log'
            if case in ('unique', 'primary'):
                guest.boot = '[BOOT] Starting /bin/init from /dev/sdb2 as PID 1'
                responses.extend(['/dev/sdb2 on / type ext2 (rw)',
                                  'root=PARTUUID=root rootfstype=ext2 rw szpontinstall.require_commit'])
            else:
                guest.boot = f'{reason}\n{disk_test.RESCUE_HELP}'
                responses.extend(['rootfs on / type ramfs', 'SzpontOS'])
            guest.command.side_effect = responses

            def shutdown(*args):
                if device:
                    launch = mocks['UefiGuest'].call_args
                    disk = {'/dev/sda': launch.kwargs['spare'], '/dev/sdb': launch.args[1]}[device]
                    if offset is None:
                        os.truncate(disk, disk.stat().st_size + resize)
                    else:
                        installer.flip_byte(disk, offset)

            session.__exit__.side_effect = shutdown
            with patch.object(installer, 'MBR_CASES', (inventory,)) if inventory else nullcontext():
                scenario(folder, image, folder, parts, *make_firmware(folder))
            session.__exit__.assert_called_once()
            self.assertEqual(guest.command.call_count, len(responses))
            self.assertIn(f'PASS UEFI {label}: {case}', self.output.getvalue())

    def test_unchanged_disks(self):
        self.boot()

    def test_successful_boot_allows_both_root_boundaries(self):
        for case, inventory, _ in self.boots:
            for offset in (self.root_start, self.root_end):
                with self.subTest(case=case, offset=offset):
                    self.boot(case, '/dev/sdb', offset, inventory=inventory)

    def test_successful_boot_protects_neighbor_and_everything_outside_root(self):
        for case, inventory, prefix in self.boots:
            for device, area, offsets in (
                    ('/dev/sda', 'whole disk', (512,)),
                    ('/dev/sdb', 'before root', (512, installer.MIB, self.root_start - 1)),
                    ('/dev/sdb', 'after root', (self.root_end + 1, self.size - 1))):
                for offset in offsets:
                    with self.subTest(case=case, device=device, offset=offset):
                        with self.assertRaises(RuntimeError) as error:
                            self.boot(case, device, offset, inventory=inventory)
                        for text in (f': {case}:', device, area, f'installer-{prefix}-{case}.log'):
                            self.assertIn(text, str(error.exception))
                        self.assertNotIn('PASS', self.output.getvalue())

    def test_successful_boot_rejects_image_resize(self):
        for case, inventory, _ in self.boots:
            for device in ('/dev/sda', '/dev/sdb'):
                for delta in (-1, 1):
                    with self.subTest(case=case, device=device, delta=delta):
                        with self.assertRaisesRegex(RuntimeError, f'{case}: .*{device}.*image size'):
                            self.boot(case, device, inventory=inventory, resize=delta)

    def test_invalid_root_geometry_prevents_launch(self):
        for geometry in ({'start': 1}, {'start': 0, 'end': 2}, {'start': 3, 'end': 2},
                         {'start': 1, 'end': self.size // 512}, {'start': 1, 'end': '2'}):
            with self.subTest(geometry=geometry):
                with self.assertRaisesRegex(RuntimeError, 'unique: .*sdb.*invalid root geometry'):
                    self.boot('unique', geometry=geometry)
                self.launch.assert_not_called()

    def test_successful_boot_reads_only_protected_ranges(self):
        for case, inventory, _ in self.boots:
            with self.subTest(case=case), patch.object(installer, 'range_fingerprint',
                                                       wraps=installer.range_fingerprint) as digest:
                self.boot(case, inventory=inventory)
                reads = [call.args[1:3] for call in digest.call_args_list if call.args[0].name == 'disk.img']
                self.assertEqual(reads, [(0, self.root_start), (self.root_end + 1, self.size)] * 2)

    def test_inventory_allows_root_write_only_on_primary_boot(self):
        for inventory in installer.MBR_CASES:
            case = inventory[0]
            with self.subTest(case=case):
                if case == 'primary':
                    self.boot(case, '/dev/sdb', self.root_start + 1024, inventory=inventory)
                else:
                    self.boot(case, inventory=inventory)

    def test_inventory_protects_entire_disks_through_shutdown(self):
        for inventory in installer.MBR_CASES:
            case = inventory[0]
            disks = [('/dev/sda', 'spare.img', (466, 4 * installer.MIB - 1, None))]
            if case != 'primary':
                disks.append(('/dev/sdb', 'disk.img', (512, self.root_start - 1, self.root_start + 1024, None)))
            for device, name, offsets in disks:
                for offset in offsets:
                    with self.subTest(case=case, device=device, offset=offset):
                        with self.assertRaises(RuntimeError) as error:
                            self.boot(case, device, offset, inventory=inventory)
                        for text in (f'UEFI block inventory: {case}', name, device, f'installer-inventory-{case}.log'):
                            self.assertIn(text, str(error.exception))
                        self.assertNotIn('PASS', self.output.getvalue())

    def test_duplicate_rejects_writes_and_truncation_on_either_disk(self):
        for device, name in (('/dev/sda', 'spare.img'), ('/dev/sdb', 'disk.img')):
            for offset in (512, self.root_start + 1024, self.size - 1, None):
                with self.subTest(device=device, offset=offset):
                    with self.assertRaises(RuntimeError) as error:
                        self.boot(device=device, offset=offset)
                    for text in ('UEFI root PARTUUID: duplicate', name, device, 'installer-root-duplicate.log'):
                        self.assertIn(text, str(error.exception))
                    self.assertNotIn('PASS', self.output.getvalue())


class SingleDiskRescue(unittest.TestCase):
    size = 3 * installer.MIB
    root_start = installer.MIB
    root_end = 2 * installer.MIB - 1

    def run_guest(self, fault=None, *, geometry=None):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        image = folder / 'candidate.img'
        image.write_bytes(bytes(self.size))
        root = {'start': self.root_start // 512, 'end': self.root_end // 512}
        if geometry is not None:
            root = geometry
        factory = self.enterContext(patch.object(installer, 'UefiGuest'))
        guest = factory.return_value.__enter__.return_value
        guest.log = folder / 'installer-fstab-valid.log'

        def shutdown(*args):
            if fault == 'resize':
                os.truncate(image, self.size - 1)
            elif fault is not None:
                installer.flip_byte(image, fault)

        factory.return_value.__exit__.side_effect = shutdown
        context = installer.checked_rescue_guest(folder, image, folder / 'vars.fd', 'code',
                                                  'installer-fstab-valid', None,
                                                  'UEFI installation fstab: valid', root)
        return folder, image, factory, guest, context

    def test_failed_boot_and_shutdown_write_reach_console_and_report(self):
        folder, _, factory, guest, context = self.run_guest(self.root_end + 1)
        guest.boot = '[BOOT] Starting /bin/init from /dev/sda2 as PID 1'
        failure = TimeoutError('mount timed out')
        guest.command.side_effect = failure
        report = installer.M3Report(folder / 'report.json', {}, time.monotonic())
        with self.assertRaises(SystemExit) as exit_error:
            with report.stage('fstab-rescue'), context:
                installer.check_disk_boot(guest, 'root', '/dev/sda2')
        factory.assert_called_once()
        self.assertIs(exit_error.exception.__cause__, failure)
        data = json.loads(report.path.read_text())
        self.assertEqual(data['error'], data['stages'][0]['error'])
        self.assertIn(data['error'], str(exit_error.exception))
        for text in ('mount timed out', 'UEFI installation fstab: valid', 'candidate.img (/dev/sda)',
                     f'after root [{self.root_end + 1}, {self.size})', str(guest.log)):
            self.assertIn(text, data['error'])

    def test_unchanged_images_preserve_original_exception(self):
        for failure in (RuntimeError('boot failed'), KeyboardInterrupt(), SystemExit(2)):
            with self.subTest(failure=failure):
                _, _, _, _, context = self.run_guest()
                with self.assertRaises(type(failure)) as error, context:
                    raise failure
                self.assertIs(error.exception, failure)
                self.assertFalse(hasattr(failure, '__notes__'))

    def test_single_disk_protects_gpt_esp_and_root_boundaries(self):
        for offset, area in ((0, 'before root'), (installer.MIB - 1, 'before root'),
                             (self.root_start - 1, 'before root'), (self.root_end + 1, 'after root'),
                             (self.size - 1, 'after root')):
            with self.subTest(offset=offset):
                folder, image, factory, guest, context = self.run_guest(offset)
                with self.assertRaisesRegex(RuntimeError, rf'/dev/sda.*{area}'):
                    with context:
                        pass
                factory.assert_called_once()
                self.assertIn('installer-fstab-valid.log', str(guest.log))

    def test_writable_root_changes_are_allowed(self):
        for offset in (self.root_start, self.root_start + 1024, self.root_end):
            with self.subTest(offset=offset):
                _, _, factory, _, context = self.run_guest(offset)
                with context:
                    pass
                factory.assert_called_once()

    def test_single_disk_resize_is_rejected(self):
        _, _, _, _, context = self.run_guest('resize')
        with self.assertRaisesRegex(RuntimeError, '/dev/sda.*image size'):
            with context:
                pass

    def test_invalid_geometry_prevents_qemu_and_names_single_disk(self):
        for geometry in ({'start': 1}, {'start': 0, 'end': 2},
                         {'start': 3, 'end': 2}, {'start': 1, 'end': self.size // 512}):
            with self.subTest(geometry=geometry):
                _, _, factory, _, context = self.run_guest(geometry=geometry)
                with self.assertRaisesRegex(RuntimeError, 'fstab: valid: .*\\(/dev/sda\\): invalid root geometry'):
                    with context:
                        pass
                factory.assert_not_called()


class RescueFailureDiagnostics(unittest.TestCase):
    def test_failed_rescue_checks_remaining_disks_and_ranges_after_shutdown(self):
        for fault in ('missing', 'resize', 'read'):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as tmp:
                folder = Path(tmp)
                spare, image = folder / 'spare.img', folder / 'disk.img'
                for disk in (spare, image):
                    disk.write_bytes(bytes(1536))
                session = MagicMock()
                guest = session.__enter__.return_value
                guest.log = folder / 'rescue.log'
                guest.boot = 'unexpected boot'
                digest = installer.range_fingerprint

                def shutdown(*args):
                    if fault == 'missing':
                        spare.unlink()
                    elif fault == 'resize':
                        os.truncate(spare, 1537)
                    else:
                        installer.flip_byte(spare, 0)
                    installer.flip_byte(image, 1024)

                def fingerprint(disk, lo, hi, area):
                    if fault == 'read' and session.__exit__.called and area == 'before root':
                        raise OSError('disk I/O error')
                    return digest(disk, lo, hi, area)

                session.__exit__.side_effect = shutdown
                with patch.object(installer, 'UefiGuest', return_value=session), \
                     patch.object(installer, 'range_fingerprint', side_effect=fingerprint), \
                     self.assertRaisesRegex(RuntimeError, 'expected rescue') as error:
                    with installer.checked_rescue_guest(folder, image, 'vars', 'code', 'test', spare,
                                                        'rescue', {'start': 1, 'end': 1}):
                        installer.check_rescue(guest, 'rescue')
                note = '\n'.join(error.exception.__notes__)
                self.assertIn('disk.img (/dev/sdb) after root [1024, 1536)', note)
                self.assertIn('spare.img (/dev/sda)', note)
                self.assertIn(str(guest.log), note)
                self.assertIn({'missing': 'stat failed', 'resize': 'image size 1536 -> 1537',
                               'read': 'before root [0, 512) read failed: disk I/O error'}[fault], note)


class PowerLoss(unittest.TestCase):
    def serial_guest(self, data):
        guest = installer.Guest.__new__(installer.Guest)
        guest.proc = Mock()
        guest.log = 'serial.log'
        guest.output = bytearray(b'__SYNC_STATUS_0\n__RENAME_FSYNC_STATUS_0\n')  # stale acknowledgements
        reader, writer = os.pipe()
        guest.proc.stdout = self.enterContext(os.fdopen(reader, 'rb'))
        with os.fdopen(writer, 'wb') as serial:
            serial.write(data)
        guest.proc.wait.return_value = -signal.SIGKILL
        return guest

    def test_complete_sync_ack_kills(self):
        guest = self.serial_guest(b'/bin/sync; echo __SYNC_STATUS_$?\r\n__SYNC_STATUS_0\r\n')
        guest.interrupt_after_sync()
        guest.proc.stdin.write.assert_called_once_with(b'/bin/sync; echo __SYNC_STATUS_$?\n')
        guest.proc.kill.assert_called_once_with()
        guest.proc.wait.assert_called_once_with(timeout=10)

    def test_failed_sync_stops_immediately(self):
        guest = self.serial_guest(b'sync: Input/output error\n__SYNC_STATUS_17\n__SYNC_STATUS_0\n')
        with self.assertRaisesRegex(RuntimeError, '/bin/sync: status 17'):
            guest.interrupt_after_sync()
        guest.proc.kill.assert_not_called()

    def test_incomplete_sync_ack_does_not_kill(self):
        guest = self.serial_guest(b'prefix__SYNC_STATUS_0\n__SYNC_STATUS_0x\n__SYNC_STATUS_0')
        with self.assertRaisesRegex(RuntimeError, 'QEMU exited'):
            guest.interrupt_after_sync()
        guest.proc.kill.assert_not_called()

    def test_missing_sync_ack_does_not_kill(self):
        guest = self.serial_guest(b'')
        with patch('disk_test.select.select', return_value=([], [], [])), self.assertRaises(TimeoutError):
            guest.interrupt_after_sync()
        guest.proc.kill.assert_not_called()

    def test_fsync_ack_kills_only_on_complete_success(self):
        command = '/usr/bin/rename --fsync a.new a'
        request = b'/usr/bin/rename --fsync a.new a; echo __RENAME_FSYNC_STATUS_$?\n'
        guest = self.serial_guest(request + b'__RENAME_FSYNC_STATUS_0\r\n')
        guest.interrupt_after_success(command, 'RENAME_FSYNC')
        guest.proc.stdin.write.assert_called_once_with(request)
        guest.proc.kill.assert_called_once_with()
        guest.proc.wait.assert_called_once_with(timeout=10)
        for response, reason in [(b'', 'QEMU exited'), (request, 'QEMU exited'),
                                 (b'__SYNC_STATUS_0\n__RENAME_FSYNC_STATUS_0', 'QEMU exited'),
                                 (b'__RENAME_FSYNC_STATUS_0x\n', 'QEMU exited'),
                                 (b'__RENAME_FSYNC_STATUS_1\n__RENAME_FSYNC_STATUS_0\n', 'status 1')]:
            with self.subTest(response=response):
                guest = self.serial_guest(response)
                with self.assertRaisesRegex(RuntimeError, reason):
                    guest.interrupt_after_success(command, 'RENAME_FSYNC')
                guest.proc.kill.assert_not_called()

    def test_sync_failure_prevents_second_boot(self):
        self.exercise(False, fault='sync')
        self.exercise(False, fault='sync', fsync=True)

    def test_failed_session_reports_damage_at_shutdown(self):
        for fsync, fault, damage in product((True, False), ('sync', 'boot'), ('edges', 'truncate')):
            with self.subTest(fsync=fsync, fault=fault, damage=damage):
                self.exercise(False, fault=fault, fsync=fsync, damage=damage)

    def test_structurally_valid_dirty_ext2_stays_dirty(self):
        with tempfile.TemporaryDirectory() as folder:
            image = Path(folder) / 'root.img'
            with image.open('wb') as disk:
                disk.truncate(8 * disk_test.MIB)
            disk_test.run('mke2fs', '-q', '-t', 'ext2', image)
            with image.open('r+b') as disk:
                disk.seek(1024 + 58)
                disk.write(b'\0\0')
            before = image.read_bytes()
            disk_test.check_ext2_structure(image)
            self.assertEqual(image.read_bytes(), before)
            with self.assertRaisesRegex(RuntimeError, 'unclean volume'):
                disk_test.check_ext2(image)

    def test_structure_failure_prevents_second_boot(self):
        for fsync, fault in product((True, False), ('structure', 'timeout')):
            with self.subTest(fsync=fsync, fault=fault):
                self.exercise(True, phase='before', fault=fault, fsync=fsync)

    def test_disk_boot_requires_clean_ext2_after_poweroff(self):
        for fsync, fault in product((True, False), ('unclean', 'structure', 'timeout', 'io')):
            with self.subTest(fsync=fsync, fault=fault):
                self.exercise(False, phase='after', fault=fault, fsync=fsync)

    def exercise(self, dirty, *, phase=None, fault=None, control_fault=False, fsync=False, offset=None,
                 damage=None, user_fault=False):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        base = folder / 'base.img'
        original = bytes(512 + 1024 + 56) + b'\x53\xef\1\0' + bytes(452) + b'outside root'
        base.write_bytes(original)
        root = dict(start=1, end=3, partuuid='guid')
        factory = self.enterContext(patch.object(installer, 'UefiGuest'))
        first, second = MagicMock(), MagicMock()
        first.__enter__.return_value = first
        second.__enter__.return_value = second
        first.boot = '[BOOT] Starting /bin/init from /dev/sda2 as PID 1'
        mounts = '/dev/sda2 on / type ext2 (rw)'
        cmdline = 'root=PARTUUID=guid rootfstype=ext2 rw szpontinstall.require_commit'
        control = '/etc/power-loss.txt'
        document = '/etc/power-loss-document.txt'
        temp = document + '.new'
        user = '/home/szpont/Documents/power-loss.txt'
        payload = 'Zażółć gęślą jaźń\nSzpontOS\n'.encode()
        draft = '/usr/tbin/homecheck loss-draft'
        save = '/usr/tbin/homecheck loss-save'
        identity = f'/bin/ls --inode-stat {user}'
        target = user if user_fault else control if control_fault else document
        writes = {}

        def command(text):
            if text in (draft, save):
                return 'HOMECHECK_PASS uid=1000 gid=1000\n'
            if text == identity:
                return f'42 1 {user}\n'
            if text.startswith('echo '):
                _, token, redirect, path = text.split()
                self.assertEqual(redirect, '>')
                writes[path] = token
                return ''
            if text == f'cat {document}':
                return writes[document]
            return {'mount': mounts, 'cat /proc/cmdline': cmdline, '/bin/sync': '',
                    f'/usr/bin/rename {temp} {document}': ''}[text]

        first.command.side_effect = command
        checks = []

        def user_inode(snapshot, path):
            self.assertEqual(path, user)
            checks.append(('stat', path))
            fields = dict(inode=42, type='regular', mode=0o640, uid=1000, gid=1000, links=1, size=len(payload))
            if user_fault and phase == ('before' if factory.call_count == 1 else 'after'):
                if fault == 'missing':
                    raise RuntimeError('File not found')
                if fault in fields:
                    fields[fault] = 'symlink' if fault == 'type' else fields[fault] + 1
            return (fields['inode'], fields['type'], fields['mode'], fields['uid'], fields['gid'],
                    f"Size: {fields['size']}\nLinks: {fields['links']}\n")

        self.enterContext(patch.object(installer, 'inode', side_effect=user_inode))

        def read(snapshot, operation, path, size, consume, timeout):
            first.__exit__.assert_called_once()
            self.assertEqual(snapshot.read_bytes(), candidate.read_bytes()[512:2048])
            checks.append((operation, path))
            if factory.call_count == 2:
                second.poweroff.assert_called_once()
                second.__exit__.assert_called_once()
            inject = phase == ('before' if factory.call_count == 1 else 'after')
            if operation == 'ls -p':
                if path == Path(user).parent:
                    consume(b'/10/40755/1000/1000/.//\n/11/40755/1000/1000/..//\n')
                    consume(f'/42/100640/1000/1000/power-loss.txt/{len(payload)}/\n'.encode())
                    if inject and user_fault and fault == 'temporary':
                        consume(b'/43/100640/1000/1000/power-loss.txt.new/0/\n')
                    return
                names = ['.', '..', Path(control).name, Path(document).name]
                if inject and not user_fault and fault == 'temporary':
                    names.append(Path(temp).name)
                for name in names:
                    consume(f'/12/100644/0/0/{name}/10/\n'.encode())
                return
            expected = payload if path == user else (writes[control if path == control else temp] + '\n').encode()
            self.assertEqual(size, len(expected))
            if inject and path == target:
                if fault == 'missing':
                    raise RuntimeError('File not found')
                if fault == 'old':
                    expected = payload.replace(b'SzpontOS', b'Wersja 1') if user_fault else (writes[document] + '\n').encode()
                elif fault == 'short':
                    expected = expected[:-1]
                elif fault == 'changed':
                    expected = b'X' + expected[1:]
            consume(expected)

        self.enterContext(patch.object(installer, 'stream_debugfs', side_effect=read))

        barrier = first.interrupt_after_success if fsync else first.interrupt_after_sync
        operation = '/usr/bin/rename --fsync' if fsync else '/bin/sync'
        failure = RuntimeError(f'{operation}: status 1') if fault == 'sync' else TimeoutError('boot timed out')

        def interrupt(*args):
            self.assertEqual(len(set(writes.values())), 3)
            old = call(f'echo {writes[document]} > {document}')
            control_write = call(f'echo {writes[control]} > {control}')
            new = call(f'echo {writes[temp]} > {temp}')
            baseline = [call('/bin/sync'), call(f'cat {document}'), call(save), call(identity)]
            self.assertEqual(first.command.call_args_list[2], call(draft))
            if fsync:
                self.assertEqual(args, (f'/usr/bin/rename --fsync {temp} {document}', 'RENAME_FSYNC'))
                self.assertEqual(first.command.call_args_list[3:], [old, control_write, *baseline, new])
                first.interrupt_after_sync.assert_not_called()
            else:
                self.assertEqual(first.command.call_args_list[3:], [old, *baseline, control_write, new,
                                                                     call(f'/usr/bin/rename {temp} {document}')])
            if fault == 'sync':
                raise failure
            if dirty:
                with candidate.open('r+b') as disk:
                    disk.seek(512 + 1024 + 58)
                    disk.write(b'\0')
                second.boot = ('[BOOT] Cannot mount /dev/sda2 on /newroot for PARTUUID=guid '
                               f'(Read-only file system); using rescue\n{disk_test.RESCUE_HELP}')
                second.command.side_effect = ['rootfs on / type ramfs', 'SzpontOS']
            else:
                second.boot = first.boot
                second.command.side_effect = failure if fault == 'boot' else [mounts, cmdline, writes[control]]

        barrier.side_effect = interrupt
        complete = [('cat', control), ('cat', document), ('ls -p', Path('/etc')),
                    ('stat', user), ('cat', user), ('ls -p', Path(user).parent)]
        scenario = 'power-loss-fsync' if fsync else 'power-loss'
        first.log = folder / f'uefi-4cpu-installer-{scenario}-write.log'
        second.log = folder / f'uefi-4cpu-installer-{scenario}-reboot.log'
        candidate = folder / f'{scenario}.img'
        snapshot = folder / f'{scenario}-root.img'
        real_run = subprocess.run
        fsck = Mock()

        def leave_unclean(*args):
            second.poweroff.assert_called_once()
            with candidate.open('r+b') as disk:
                disk.seek(512 + 1024 + 58)
                disk.write(b'\0\0')

        if damage:
            def corrupt(*args):
                installer.flip_byte(candidate, 511)
                if damage == 'edges':
                    installer.flip_byte(candidate, 2048)
                else:
                    os.truncate(candidate, 2048)

            guest = first if fault == 'sync' else second
            guest.__exit__.side_effect = corrupt
        elif fault == 'unclean':
            second.__exit__.side_effect = leave_unclean
        elif fault == 'outside':
            def change_byte(*args):
                if phase == 'before':
                    barrier.assert_called_once()
                else:
                    second.poweroff.assert_called_once()
                with candidate.open('r+b') as disk:
                    disk.seek(offset)
                    disk.write(bytes([original[offset] ^ 1]))

            guest = first if phase == 'before' else second
            guest.__exit__.side_effect = change_byte

        def run(args, **kwargs):
            if Path(args[0]).name != 'e2fsck':
                return real_run(args, **kwargs)
            first.__exit__.assert_called_once()
            after = factory.call_count == 2
            if after:
                second.poweroff.assert_called_once()
                second.__exit__.assert_called_once()
            self.assertEqual(checks, complete * factory.call_count)
            self.assertEqual(snapshot.read_bytes(), candidate.read_bytes()[512:2048])
            fsck(args, **kwargs)
            if phase == ('after' if after else 'before'):
                if fault == 'structure':
                    raise subprocess.CalledProcessError(4, args)
                if fault == 'timeout':
                    raise subprocess.TimeoutExpired(args, kwargs['timeout'])
                if fault == 'io':
                    raise OSError('Input/output error')
            return subprocess.CompletedProcess(args, 0)

        def boot(build, image, *args):
            self.assertEqual(image, candidate)
            if factory.call_count == 2:
                fsck.assert_called_once()
                self.assertEqual(checks, complete)
                barrier.assert_called_once()
                first.poweroff.assert_not_called()
                self.assertEqual(image.read_bytes()[512 + 1024 + 58], int(not dirty))
                if not dirty or fault == 'root':
                    with image.open('r+b') as disk:
                        disk.seek(offset if dirty else 512 + 1024 + 52)  # s_mnt_count on normal boot
                        disk.write(b'\x01')
            return first if factory.call_count == 1 else second

        factory.side_effect = boot
        if fault in ('sync', 'boot'):
            writing = fault == 'sync'
            with patch.object(subprocess, 'run', side_effect=run), self.assertRaises(type(failure)) as error:
                installer.power_loss(folder, base, folder, [None, root], 'code', base, fsync=fsync)
            self.assertIs(error.exception, failure)
            self.assertEqual(str(failure), f'{operation}: status 1' if writing else 'boot timed out')
            self.assertEqual(factory.call_count, 1 if writing else 2)
            first.poweroff.assert_not_called()
            self.assertEqual(checks, [] if writing else complete)
            self.assertEqual(fsck.call_count, 0 if writing else 1)
            self.assertFalse(snapshot.exists())
            if not damage:
                self.assertFalse(hasattr(failure, '__notes__'))
                return
            note, = failure.__notes__
            label = f'before reboot: {scenario}: write' if writing else f'after reboot: {scenario}: reboot'
            self.assertIn(label, note)
            self.assertIn(str(first.log if writing else second.log), note)
            self.assertIn('before root [0, 512)', note)
            self.assertIn(f'after root [2048, {len(original)})', note)
            if damage == 'truncate':
                self.assertIn(f'image size {len(original)} -> 2048', note)
                self.assertIn('read failed: unexpected EOF', note)
            return
        result = nullcontext()
        if phase:
            result = self.assertRaisesRegex(RuntimeError, rf'^{phase} reboot:')
        with patch.object(subprocess, 'run', side_effect=run), redirect_stdout(StringIO()), result as error, \
             patch.object(installer, 'range_fingerprint', wraps=installer.range_fingerprint) as digest:
            installer.power_loss(folder, base, folder, [None, root], 'code', base, fsync=fsync)
        self.assertEqual(base.read_bytes(), original)
        self.assertEqual(factory.call_count, 1 if phase == 'before' else 2)
        fsck_fault = fault in ('structure', 'timeout', 'io')
        expected = int(phase != 'before' or fsck_fault)
        if not dirty and phase != 'before' and (phase is None or fsck_fault):
            expected += 1
        check = call((uefi_tools.executable('e2fsck'), '-fn', snapshot), check=True, timeout=disk_test.EXT2_CHECK_TIMEOUT)
        self.assertEqual(fsck.call_args_list, [check] * expected)
        if fault == 'outside':
            region = 'before root [0, 512)' if offset < 512 else f'after root [2048, {len(original)})'
            self.assertIn(f'modified {candidate.name} (/dev/sda) {region}', str(error.exception))
            self.assertIn(str(first.log if phase == 'before' else second.log), str(error.exception))
            self.assertEqual(checks, [] if phase == 'before' else complete)
        elif fault == 'root':
            self.assertIn(f'{scenario}: rescue modified dirty Ext2 root', str(error.exception))
            self.assertEqual(checks, complete * 2)
        elif user_fault:
            message = str(error.exception)
            self.assertIn(user, message)
            reason = {'missing': 'File not found', 'temporary': user + '.new', 'old': 'content changed',
                      'short': 'truncated', 'changed': 'content changed'}.get(fault, f'{fault} expected')
            self.assertIn(reason, message)
        elif error:
            message = str(error.exception)
            if fsck_fault or fault == 'unclean':
                self.assertEqual(checks, complete * factory.call_count)
                label = 'Ext2 structure' if phase == 'before' else 'Ext2'
                self.assertIn(f'{scenario}: {label} check failed', message)
                reasons = {'unclean': 'unclean volume', 'structure': 'non-zero exit status 4',
                           'timeout': f'timed out after {disk_test.EXT2_CHECK_TIMEOUT}s: e2fsck -fn',
                           'io': 'Input/output error'}
                self.assertIn(reasons[fault], message)
                return
            reason = {'missing': 'cannot read', 'old': 'old version',
                      'temporary': 'deleted entry reappeared', 'short': 'truncated'}.get(fault, 'content changed')
            self.assertIn(reason, message)
            self.assertIn(temp if fault == 'temporary' else target, message)
            for token in writes.values():
                self.assertNotIn(token, message)
        else:
            self.assertEqual(checks, complete * 2)
            self.assertEqual(digest.call_args_list, [call(candidate, 0, 512, 'before root'),
                                                     call(candidate, 2048, len(original), 'after root')] * 3)
        if phase == 'before':
            second.poweroff.assert_not_called()
            return
        second.poweroff.assert_called_once()

    def test_mount_policy_and_data(self):
        for dirty, fsync in product((True, False), repeat=2):
            with self.subTest(dirty=dirty, fsync=fsync):
                self.exercise(dirty, fsync=fsync)

    def test_rescue_rejects_changes_at_root_edges(self):
        for fsync, offset in product((True, False), (512, 2047)):
            with self.subTest(fsync=fsync, offset=offset):
                self.exercise(True, phase='after', fault='root', fsync=fsync, offset=offset)

    def test_writes_outside_root(self):
        for dirty, fsync, phase, offset in product((True, False), (True, False), ('before', 'after'), (511, 2048)):
            with self.subTest(dirty=dirty, fsync=fsync, phase=phase, offset=offset):
                self.exercise(dirty, phase=phase, fault='outside', fsync=fsync, offset=offset)

    def test_control_loss(self):
        faults = ('missing', 'short', 'changed')
        for dirty, fsync, phase, fault in product((True, False), (True, False), ('before', 'after'), faults):
            with self.subTest(dirty=dirty, fsync=fsync, phase=phase, fault=fault):
                self.exercise(dirty, phase=phase, fault=fault, control_fault=True, fsync=fsync)

    def test_replacement_loss(self):
        faults = ('missing', 'short', 'changed', 'old', 'temporary')
        for dirty, fsync, phase, fault in product((True, False), (True, False), ('before', 'after'), faults):
            with self.subTest(dirty=dirty, fsync=fsync, phase=phase, fault=fault):
                self.exercise(dirty, phase=phase, fault=fault, fsync=fsync)

    def test_utf8_document_loss(self):
        faults = ('missing', 'short', 'changed', 'old', 'temporary', 'size', 'type', 'mode', 'uid', 'gid', 'inode', 'links')
        for dirty, fsync, phase, fault in product((True, False), (True, False), ('before', 'after'), faults):
            with self.subTest(dirty=dirty, fsync=fsync, phase=phase, fault=fault):
                self.exercise(dirty, phase=phase, fault=fault, fsync=fsync, user_fault=True)


class FsyncRecovery(unittest.TestCase):
    errors = 'FSYNC_EIO attempt=1 inode=42\nFSYNC_EIO attempt=2 inode=42\n'
    success = 'FSYNC_RECOVERED inode=42\n__RETRY_STATUS_0\n'

    def test_release_only_between_second_error_and_retry(self):
        guest = Mock()
        guest.until.side_effect = [self.errors, self.success]
        self.assertEqual(disk_test.retry_fsync(guest, 40960), 42)
        self.assertEqual(guest.mock_calls, [
            call.flush_errors(True), call.proc.stdin.write(b'ext2writecheck flush-retry; echo __RETRY_STATUS_$?\n'),
            call.proc.stdin.flush(), call.until(ANY), call.flush_errors(False, 40960),
            call.proc.stdin.write(b'\n'), call.proc.stdin.flush(), call.until(ANY)])

    def test_incomplete_errors_or_changed_inode_cannot_release(self):
        for output in (self.errors.split('\n', 1)[1], self.errors.replace('42', '43', 1),
                       self.errors.replace('attempt=1', 'attempt=2'), self.errors + self.success):
            with self.subTest(output=output):
                guest = Mock()
                guest.until.return_value = output
                with self.assertRaisesRegex(RuntimeError, 'two fsync EIOs'):
                    disk_test.retry_fsync(guest, 40960)
                guest.flush_errors.assert_called_once_with(True)

    def test_recovery_requires_original_inode_and_zero_exit(self):
        for output in ('__RETRY_STATUS_0\n', self.success.replace('42', '43'),
                       self.success.replace('STATUS_0', 'STATUS_1')):
            with self.subTest(output=output):
                guest = Mock()
                guest.until.side_effect = [self.errors, output]
                with self.assertRaisesRegex(RuntimeError, 'fsync retry failed'):
                    disk_test.retry_fsync(guest, 40960)


class ReplacementCounts(unittest.TestCase):
    def report(self, *measured):
        samples = [(1000, 100), (996, 98), *measured]
        return '\n'.join(f'EXT2_REPLACE series={i} blocks={blocks} inodes={inodes}'
                         for i, (blocks, inodes) in enumerate(samples))

    def test_directory_and_document_allocated_once(self):
        disk_test.check_replacement_counts(self.report((996, 98), (996, 98), (996, 98)))

    def test_recurring_loss(self):
        for blocks, inodes in [(1, 0), (0, 1), (3, 1)]:
            with self.subTest(blocks=blocks, inodes=inodes):
                output = self.report(*[(996 - i * blocks, 98 - i * inodes) for i in range(1, 4)])
                with self.assertRaises(RuntimeError) as error:
                    disk_test.check_replacement_counts(output)
                self.assertIn(f'series=2: blocks=996->{996-blocks} ({-blocks:+d}), '
                              f'inodes=98->{98-inodes} ({-inodes:+d})', str(error.exception))

    def test_intermediate_loss_and_missing_sample(self):
        with self.assertRaisesRegex(RuntimeError, 'series=3'):
            disk_test.check_replacement_counts(self.report((996, 98), (995, 98), (996, 98)))
        with self.assertRaisesRegex(RuntimeError, 'invalid Ext2 replacement series'):
            disk_test.check_replacement_counts(self.report((996, 98), (996, 98)))


class InstallerCommands(unittest.TestCase):
    def test_disk_commands(self):
        for operation, disk, confirmation, expected in (
                ('--preflight', '/dev/sda', None, '/usr/bin/szpontinstall --preflight --disk /dev/sda'),
                ('--preflight', '/dev/sdb', None, '/usr/bin/szpontinstall --preflight --disk /dev/sdb'),
                ('--install', '/dev/sda', '/dev/sda',
                 '/usr/bin/szpontinstall --install --disk /dev/sda --confirm-erase /dev/sda'),
                ('--install', '/dev/sdb', None, '/usr/bin/szpontinstall --install --disk /dev/sdb'),
                ('--install', '/dev/sdb', '/dev/sdb',
                 '/usr/bin/szpontinstall --install --disk /dev/sdb --confirm-erase /dev/sdb'),
                ('--install', '/dev/sdb', '/dev/sda',
                 '/usr/bin/szpontinstall --install --disk /dev/sdb --confirm-erase /dev/sda'),
                ('--deploy', '/dev/sda', '/dev/sda',
                 '/usr/bin/szpontinstall --deploy --disk /dev/sda --confirm-erase /dev/sda'),
                ('--deploy', '/dev/sdb', '/dev/sdb',
                 '/usr/bin/szpontinstall --deploy --disk /dev/sdb --confirm-erase /dev/sdb')):
            with self.subTest(command=expected):
                self.assertEqual(installer.installer_command(operation, disk, confirm_erase=confirmation), expected)

    def test_profiles_and_source_scope(self):
        command = installer.installer_command
        self.assertEqual(command('--verify-source', '/dev/sdb', confirm_erase='/dev/sda'),
                         '/usr/bin/szpontinstall --verify-source')
        self.assertEqual(command('--verify-source', profile='desktop'),
                         '/usr/bin/szpontinstall --verify-source --profile desktop')
        self.assertEqual(command('--preflight', '/dev/sda', profile='cli'),
                         '/usr/bin/szpontinstall --preflight --disk /dev/sda --profile cli')
        self.assertEqual(command('--install', '/dev/sdb', confirm_erase='/dev/sdb', profile='desktop'),
                         '/usr/bin/szpontinstall --install --disk /dev/sdb --confirm-erase /dev/sdb --profile desktop')


class SecondDiskWizard(unittest.TestCase):
    progress = '''1) /dev/sda
2) /dev/sdb
Available profiles:
1) CLI
Profile number (q to cancel):
Profile: cli
Preflight for /dev/sdb (no disk changes) ...
Type the full path /dev/sdb to confirm, or q to cancel:
Installing on /dev/sdb
GPT: writing partition table
ESP: writing and verifying UEFI boot files
Ext2: copying system: 0/1 manifest entries (0%) [elapsed 0.0 s]
Ext2: copying system: 1/1 manifest entries (100%) [elapsed 0.1 s]
Ext2: synchronizing system files
Ext2: verifying system: 0/1 manifest entries (0%) [elapsed 0.2 s]
Ext2: verifying system: 1/1 manifest entries (100%) [elapsed 0.3 s]
Writing installation commit
Ext2: synchronizing installation commit
Verifying installation commit
Cleaning up mountpoint
Installation complete. UEFI boot files and Ext2 system verified [elapsed 0.4 s].'''

    def setUp(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = folder / 'cli.iso'
        self.image = folder / 'installed.img'
        self.enterContext(patch.object(installer.tarfile, 'open'))
        self.enterContext(patch.object(installer, 'manifest_count', return_value=1))

    def test_target_messages(self):
        installer.check_wizard_progress(self.iso, self.progress, disk='/dev/sdb')
        installer.check_wizard_progress(self.iso, self.progress.replace('/dev/sdb', '/dev/sda'))
        for prompt in ('Preflight for', 'Type the full path', 'Installing on'):
            with self.subTest(prompt=prompt), self.assertRaises(RuntimeError):
                output = self.progress.replace(f'{prompt} /dev/sdb', f'{prompt} /dev/sda')
                installer.check_wizard_progress(self.iso, output, disk='/dev/sdb')
        for extra in ('Installing on /dev/sda', 'Installing on /dev/sdb2'):
            with self.subTest(extra=extra), self.assertRaises(RuntimeError):
                installer.check_wizard_progress(self.iso, self.progress + '\n' + extra, disk='/dev/sdb')

    mismatch = 'szpontinstall: --install requires matching --disk and --confirm-erase paths'
    cancelled = (progress.split('Type the full path')[0] +
                 'Plan: GPT, 512 MiB FAT32 ESP, 8192 MiB Ext2 root (/).\n'
                 'Type the full path /dev/sdb to confirm, or q to cancel: '
                 'Confirmation did not match; installation cancelled.\n')

    content_error = 'szpontinstall: /etc/hostname: content verification failed'
    target_error = 'szpontinstall: source verification failed; target /dev/sdb was not modified'
    restore = 'cat /tmp/hostname.saved > /etc/hostname'
    busy_wizard = ('Installing on /dev/sdb\n'
                   '/dev/sdb: failed at Checking target availability: private mountpoint unavailable. '
                   'Disk writes did not start; disk was not modified.')
    readonly = '/dev/sdb2 on /mnt type ext2 (ro)'

    def run_preflight(self, *, shutdown_damage=None, attempt=None, output=None, damage=None, leftover=None,
                      restore_error=False, mounts=None, obstacle='occupied'):
        wizard = ('echo 2 > /tmp/wizard-input; echo 1 >> /tmp/wizard-input; '
                  'echo /dev/sdb >> /tmp/wizard-input; /usr/bin/szpontinstall --interactive < /tmp/wizard-input')
        probe = '/usr/bin/szpontinstall --preflight --disk /dev/sdb'
        install = '/usr/bin/szpontinstall --install --disk /dev/sdb --confirm-erase /dev/sdb'
        wrong_install = '/usr/bin/szpontinstall --install --disk /dev/sdb --confirm-erase /dev/sda'
        wrong_wizard = wizard.replace('/dev/sdb', '/dev/sda')
        missing = '/usr/bin/szpontinstall --install --disk /dev/sdb'
        attempts = {missing: ('missing', self.mismatch), wrong_install: ('cli', self.mismatch),
                    wrong_wizard: ('wizard', self.cancelled),
                    installer.PREFLIGHT: ('capacity', 'Preflight refused for /dev/sda: insufficient capacity')}
        verify = '/usr/bin/szpontinstall --verify-source'
        desktop = ('desktop profile unavailable; use the full ISO\n'
                   'usr/bin/startx: missing or invalid desktop executable')
        for name, cmd in (('desktop-source', verify), ('desktop-probe', probe), ('desktop-install', install)):
            attempts[cmd + ' --profile desktop'] = (name, desktop)
        refused = self.content_error + '\n' + self.target_error
        changed_source = {verify: ('source', self.content_error), probe: ('probe', refused),
                          install: ('install', refused)}
        active = None
        busy = '/install: private mountpoint already exists'
        occupied = {probe: ('busy-probe', busy), install: ('busy-install', busy),
                    install.replace('--install', '--deploy'): ('busy-deploy', busy),
                    wizard: ('busy-wizard', self.busy_wizard)}

        def corrupt(index, action):
            with launch.call_args.args[2][index].open('r+b') as disk:
                if action == 'write':
                    disk.write(b'X')
                else:
                    disk.truncate(1)

        def command(cmd, status=0, timeout=40):
            nonlocal active
            self.assertNotIn('manifest', cmd)
            if cmd == self.restore:
                active = None
                for operation in changed_source:
                    attempts.pop(operation)
                if restore_error:
                    raise RuntimeError('restore failed')
                return ''
            if damage and active == attempt:
                self.fail(f'continued to {cmd} after {attempt} modified a disk')
            if cmd == 'cat /tmp/hostname.saved':
                return 'szpontos-box\n'
            if cmd == 'echo szpontos-alt > /etc/hostname':
                attempts.update(changed_source)
                return ''
            if cmd == 'echo occupied > /install':
                attempts.update(occupied)
                return ''
            if cmd == 'rm /install':
                for operation in occupied:
                    attempts.pop(operation)
                return ''
            if cmd == 'mount -t ext2 -o ro /dev/sdb2 /mnt':
                attempts[probe] = ('mounted', 'Preflight refused for /dev/sdb: disk or child partition is mounted')
                return ''
            if cmd in attempts:
                active, expected = attempts[cmd]
                self.assertEqual(status, 2 if active in ('missing', 'cli') else 1)
                if active == attempt:
                    self.refused_command = cmd
                    if damage:
                        corrupt(*damage)
                    if output is not None:
                        return output
                return expected
            if active and cmd in ('mount', 'ls /'):
                if active == attempt and cmd == leftover:
                    return '/dev/sdb2 on /install type ext2' if cmd == 'mount' else 'bin install usr'
                if active == 'mounted' and cmd == 'mount':
                    return self.readonly if mounts is None else mounts
                return ''
            if active and active.startswith('busy-'):
                text = obstacle if active == attempt else 'occupied'
                if cmd == 'wc -c /install':
                    return f'{len(text) + 1} /install'
                if cmd == 'cat /install':
                    return text
            active = None
            if cmd == verify:
                self.assertEqual(status, 0)
                return 'Live system files and UEFI boot assets verified.'
            if cmd == probe:
                self.assertEqual(status, 0)
                return (f'Verifying live system files\nPreflight: /dev/sdb\nDisk geometry: logical_sector=512 B '
                        f'capacity={installer.SIZE} bytes\nGPT plan:\nExt2 geometry:\nExt2 blocks: required=1 available=2\n'
                        'Ext2 inodes: required=1 available=2\nUEFI resources: valid; ESP capacity sufficient.\n'
                        'Installation ready. No disk changes made.')
            if cmd == wizard:
                self.assertEqual(status, 0)
                with self.image.open('r+b') as disk:
                    disk.write(b'installed')
                attempts[probe] = ('existing', f'Preflight refused for /dev/sdb: {installer.EXISTING_NODES}\n'
                                   + existing_nodes_hint('/dev/sdb'))
                return self.progress
            return ''

        def shutdown(exc_type, exc, traceback):
            if exc_type is not None:
                return False
            guest.poweroff.assert_called_once()
            first, second = launch.call_args.args[2]
            self.assertEqual(second, self.image)
            with first.open('rb') as disk:
                disk.seek(installer.MIB)
                self.assertEqual(disk.read(18), b'adjacent AHCI disk')
            if shutdown_damage:
                corrupt(*shutdown_damage)

        with patch.object(installer, 'Guest') as launch, patch.object(installer, 'blank',
                side_effect=lambda image, size=512: image.write_bytes(bytes(min(size, 2 * installer.MIB)))), \
                redirect_stdout(StringIO()):
            guest = launch.return_value.__enter__.return_value
            self.guest = guest
            guest.command.side_effect = command
            launch.return_value.__exit__.side_effect = shutdown
            installer.preflight(self.iso, self.image)
            launch.assert_called_once()
            guest.command.assert_has_calls([
                call('cat /etc/hostname > /tmp/hostname.saved'), call('cat /tmp/hostname.saved'),
                call('echo szpontos-alt > /etc/hostname'),
                call(verify, status=1, timeout=300), call('mount'), call('ls /'),
                call(probe, status=1, timeout=300), call('mount'), call('ls /'),
                call(install, status=1, timeout=300), call('mount'), call('ls /'),
                call(self.restore), call(verify, timeout=300),
                call(probe, timeout=300), call(missing, status=2, timeout=300), call('mount'), call('ls /'),
                call(wrong_install, status=2, timeout=300), call('mount'), call('ls /'),
                call(wrong_wizard, status=1, timeout=300), call('mount'), call('ls /'),
                call('echo occupied > /install')])
            guest.command.assert_has_calls([call(wizard, status=1), call('mount'), call('wc -c /install'),
                                            call('cat /install'), call('rm /install'), call(wizard, timeout=300)])
            guest.command.assert_has_calls([call(probe, status=1), call('mount'), call('ls /'),
                                            call('mount -t ext2 -o ro /dev/sdb2 /mnt'),
                                            call(probe, status=1), call('mount'), call('ls /'), call('umount /mnt')])

    def test_device_order_and_confirmation(self):
        self.run_preflight()

    def test_confirmation_diagnostics(self):
        for attempt, expected in (('cli', self.mismatch), ('wizard', self.cancelled)):
            for output in ('', expected.rstrip() + ' extra', expected.replace('match', 'differ')):
                with self.subTest(attempt=attempt, output=output), self.assertRaises(RuntimeError):
                    self.run_preflight(attempt=attempt, output=output)
            for stage in ('Installing on /dev/sdb', 'GPT: writing', 'FAT32: formatting',
                          'Ext2: formatting', 'ESP: writing', 'Ext2: copying system'):
                with self.subTest(attempt=attempt, stage=stage), self.assertRaises(RuntimeError):
                    self.run_preflight(attempt=attempt, output=expected + '\n' + stage)
        for marker in ('2) /dev/sdb', 'Profile: cli', 'Preflight for /dev/sdb', 'Plan: GPT',
                       'Type the full path /dev/sdb'):
            with self.subTest(marker=marker), self.assertRaises(RuntimeError):
                wrong = marker.replace('/dev/sdb', '/dev/sda') if '/dev/sdb' in marker else ''
                self.run_preflight(attempt='wizard', output=self.cancelled.replace(marker, wrong))

    def test_source_refusal_diagnostics_and_restoration(self):
        for attempt in ('source', 'probe', 'install'):
            expected = self.content_error
            if attempt != 'source':
                expected += '\n' + self.target_error
            invalid = [expected.replace('hostname', 'hosts'),
                       expected.replace('content verification failed', 'type or size differs from manifest')]
            if attempt != 'source':
                invalid.extend((self.content_error, expected.replace('/dev/sdb', '/dev/sda')))
            for stage in ('GPT: writing', 'FAT32: formatting', 'Ext2: formatting', 'ESP: installing',
                          'ESP: writing', 'Ext2: copying system'):
                invalid.append(expected + '\n' + stage)
            for output in invalid:
                with self.subTest(attempt=attempt, output=output):
                    with self.assertRaises(RuntimeError):
                        self.run_preflight(attempt=attempt, output=output)
                    self.guest.command.assert_called_with(self.restore)

    def test_source_restore_failure_preserves_first_error(self):
        with self.assertRaisesRegex(RuntimeError, '^restore failed$'):
            self.run_preflight(restore_error=True)
        with self.assertRaisesRegex(RuntimeError, '^unexpected refusal$') as failure:
            self.run_preflight(attempt='install', output='unexpected refusal', restore_error=True)
        self.assertEqual(failure.exception.__notes__, ['Failed to restore /etc/hostname: restore failed'])

    def test_refusals_check_both_images_before_continuing(self):
        for attempt in ('cli', 'wizard', 'source', 'probe', 'install', 'desktop-source', 'desktop-probe',
                        'desktop-install', 'capacity', 'missing', 'busy-probe', 'busy-install', 'busy-deploy',
                        'busy-wizard', 'existing', 'mounted'):
            for index, device in enumerate(('/dev/sda', '/dev/sdb')):
                for action, reason in (('write', 'SHA-256'), ('truncate', 'size')):
                    with self.subTest(attempt=attempt, device=device, action=action):
                        with self.assertRaises(RuntimeError) as failure:
                            self.run_preflight(attempt=attempt, damage=(index, action))
                        self.assertEqual(str(failure.exception), f'{self.refused_command}: {device} {reason} changed')
                        self.guest.poweroff.assert_not_called()
            if attempt.startswith('busy-'):
                for text in ('', 'replaced', 'occupied\nextra'):
                    with self.subTest(attempt=attempt, text=text), self.assertRaisesRegex(RuntimeError, 'obstacle'):
                        self.run_preflight(attempt=attempt, obstacle=text)
                continue
            if attempt == 'mounted':
                continue
            for cmd, reason in (('mount', 'leftover mount'), ('ls /', 'left /install behind')):
                with self.subTest(attempt=attempt, cmd=cmd), self.assertRaisesRegex(RuntimeError, reason):
                    self.run_preflight(attempt=attempt, leftover=cmd)

    def test_mounted_refusal_preserves_only_readonly_partition(self):
        for mounts in ('', self.readonly.replace('ro', 'rw'), self.readonly.replace('sdb2', 'sda2'),
                       self.readonly.replace('/mnt', '/install'), self.readonly + '\n/dev/sda2 on /tmp type ext2 (ro)'):
            with self.subTest(mounts=mounts), self.assertRaisesRegex(RuntimeError, 'missing|leftover mount'):
                self.run_preflight(mounts=mounts)

    def test_busy_wizard_allows_only_target_announcement_before_refusal(self):
        for output in (self.busy_wizard.replace('Installing on /dev/sdb', 'Installing on /dev/sda'),
                       self.busy_wizard + '\nInstalling on /dev/sdb', self.busy_wizard + '\nGPT: writing'):
            with self.subTest(output=output), self.assertRaisesRegex(RuntimeError, 'started installation work'):
                self.run_preflight(attempt='busy-wizard', output=output)

    def test_both_disks_at_shutdown(self):
        for index, device in enumerate(('/dev/sda', '/dev/sdb')):
            for action, reason in (('write', 'SHA-256'), ('truncate', 'size')):
                with self.subTest(device=device, action=action), \
                        self.assertRaisesRegex(RuntimeError, f'after shutdown: {device} {reason} changed'):
                    self.run_preflight(shutdown_damage=(index, action))


class InventoryInstall(unittest.TestCase):
    refusals = (installer.PREFLIGHT, installer.DEPLOY, installer.INSTALL)

    def exercise(self, case, damage=None, index=0, resize=False):
        table = case[2]
        refused = table == 'incomplete'
        self.commands = []

        def change_image():
            with session.call_args.args[2][index].open('r+b') as disk:
                if resize:
                    disk.truncate(1)
                else:
                    disk.write(b'X')

        def command(cmd, **kwargs):
            if cmd == 'cat /sys/class/block/sdb/partition_table':
                return table
            if cmd == 'mount':
                return ''
            if cmd == 'ls /':
                if self.commands[-1] == damage:
                    change_image()  # Include writes up to the end of cleanup.
                return ''
            self.commands.append(cmd)
            self.assertEqual(kwargs['status'], int(refused))
            if not refused:
                return 'Preflight: /dev/sda\nInstallation ready. No disk changes made.'
            result = 'no disk changes made' if cmd == installer.PREFLIGHT else installer.ABORTED
            return f'cannot establish partition identity: incomplete partition scan: /dev/sdb\n{result}'

        with tempfile.TemporaryDirectory() as tmp, redirect_stdout(StringIO()), \
                patch.object(installer, 'MBR_CASES', (case,)), patch.object(installer, 'Guest') as session, \
                patch.object(installer, 'blank', side_effect=lambda path: path.write_bytes(b'disk')):
            self.guest = session.return_value.__enter__.return_value
            self.guest.command.side_effect = command
            if damage == 'shutdown':
                session.return_value.__exit__.side_effect = lambda *args: change_image()
            installer.incomplete_inventory_install(Path('cli.iso'), Path(tmp))

    def test_clean_sessions(self):
        for case in installer.MBR_CASES:
            with self.subTest(case=case[0]):
                self.exercise(case)
                expected = self.refusals if case[0] == 'extended' else (installer.PREFLIGHT,)
                self.assertEqual(self.commands, list(expected))
                self.guest.poweroff.assert_called_once_with()

    def test_stop_at_first_change(self):
        for case in installer.MBR_CASES:
            commands = self.refusals if case[0] == 'extended' else (installer.PREFLIGHT,)
            for stage, index, resize in product((*commands, 'shutdown'), (0, 1), (False, True)):
                device = ('/dev/sda', '/dev/sdb')[index]
                reason = 'size' if resize else 'SHA-256'
                with self.subTest(case=case[0], stage=stage, device=device, reason=reason):
                    with self.assertRaises(RuntimeError) as failure:
                        self.exercise(case, stage, index, resize)
                    if stage == 'shutdown':
                        self.guest.poweroff.assert_called_once_with()
                        label = f'CLI ISO {case[0]} after shutdown'
                    else:
                        self.guest.poweroff.assert_not_called()
                        self.assertEqual(self.commands, list(commands[:commands.index(stage) + 1]))
                        label = stage
                    self.assertEqual(str(failure.exception), f'{label}: {device} {reason} changed')


class ExistingPartitions(unittest.TestCase):
    def test_hosted_cli_and_wizard(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        binary = test_partitions.compile_installer_host(folder)
        work = binary.parent
        first = test_partitions.fresh_install_disk(work)
        second = first.with_name('sdb')
        first.rename(second)
        test_partitions.fresh_install_disk(work)
        (second / 'partition_table').write_text('mbr\n')
        child = second.with_name('sdb1')
        child.mkdir()
        (child / 'parent').write_text('sdb\n')
        disk = '/dev/sdb'
        for profile, mode in product(('cli', 'desktop'), ('--preflight', '--deploy', '--install', '--interactive')):
            with self.subTest(profile=profile, mode=mode):
                args = [binary, mode, '--profile', profile]
                if mode != '--interactive':
                    args.extend(('--disk', disk))
                if mode in ('--deploy', '--install'):
                    args.extend(('--confirm-erase', disk))
                result = subprocess.run(args, cwd=work, input='2\n', text=True, capture_output=True, timeout=5)
                self.assertEqual(result.returncode, 1, result)
                output = result.stdout + result.stderr
                self.assertEqual(output.count(installer.EXISTING_NODES), 1, output)
                unchanged = {'--preflight': 'no disk changes made',
                             '--interactive': 'Disk writes did not start; disk was not modified.'}
                self.assertIn(unchanged.get(mode, installer.ABORTED), output)
                self.assertNotIn('Type the full path', output)
                self.assertNotIn('Recovery (profile:', output)
                installer.check_existing_nodes_hint(output, disk)


def existing_nodes_refusal(cmd, hint=existing_nodes_hint('/dev/sda')):
    if cmd == installer.PREFLIGHT:
        return (f'szpontinstall: Preflight refused for /dev/sda: {installer.EXISTING_NODES}; '
                f'no disk changes made\n{hint}')
    return f'szpontinstall: /dev/sda: {installer.EXISTING_NODES}\nszpontinstall: {installer.ABORTED}\n{hint}'


class InterruptedReinstall(unittest.TestCase):
    refusals = (installer.PREFLIGHT, installer.INSTALL, installer.DEPLOY)
    diagnostics = (installer.INSPECT, installer.VERIFY)

    def setUp(self):
        self.image = Path(self.enterContext(tempfile.TemporaryDirectory())) / 'interrupted.img'
        self.neighbor = self.image.with_name('neighbor.img')
        self.enterContext(redirect_stdout(StringIO()))
        self.guest = self.enterContext(patch.object(installer, 'Guest')).return_value.__enter__.return_value

    def inspect(self, damage=None, changed=b'Xisk', *, hint=existing_nodes_hint('/dev/sda'), adjacent=False):
        self.image.write_bytes(b'disk')
        self.neighbor.write_bytes(b'disk')
        victim = self.neighbor if adjacent else self.image
        self.commands = []

        def command(cmd, **kwargs):
            if cmd not in ('mount', 'ls /'):
                if damage in self.refusals and damage in self.commands:
                    victim.write_bytes(b'disk')  # A later installer call could hide the write.
                elif cmd == damage:
                    victim.write_bytes(changed)
            self.commands.append(cmd)
            if cmd in ('mount', 'ls /'):
                return ''
            if cmd == installer.INSPECT:
                return '/dev/sda: ' + installer.INSPECTION_MESSAGES['interrupted']
            if cmd == installer.VERIFY:
                return (f'/dev/sda: {installer.UNCOMMITTED}\nFile comparison profile: cli\n'
                        'Checking the current ISO manifest and live files...\n'
                        'Verifying 4 bytes on /dev/sda2...\nVerified: 1/1 entries\n'
                        + installer.FILE_RESULTS['match'])
            self.assertIn(cmd, self.refusals)
            self.assertEqual(kwargs, dict(status=1, timeout=40))
            return existing_nodes_refusal(cmd, hint)

        self.guest.command.side_effect = command
        installer.inspect_from_iso(None, self.image, state='interrupted', neighbor=self.neighbor)

    def test_invalid_inspection_hint_stops_reinstall_checks(self):
        valid = existing_nodes_hint('/dev/sda')
        for hint in ('', existing_nodes_hint('/dev/sdb'), valid + '\n' + valid,
                     valid.replace('Only if inspection recommends it, ', '')):
            with self.subTest(hint=hint), self.assertRaises(RuntimeError):
                self.inspect(hint=hint)
            self.assertEqual(self.commands[-1], installer.PREFLIGHT)

    def test_each_refusal_stops_before_cleanup_or_restoration(self):
        changes = ((b'Xisk', 'SHA-256'), (b'dis', 'size'))
        for cmd, (changed, reason), device in product(self.refusals, changes, ('/dev/sda', '/dev/sdb')):
            with self.subTest(command=cmd, reason=reason, device=device):
                with self.assertRaises(RuntimeError) as failure:
                    self.inspect(cmd, changed, adjacent=device == '/dev/sdb')
                self.assertEqual(str(failure.exception), f'{cmd}: {device} {reason} changed')
                self.assertEqual(self.commands[-1], cmd)
                self.assertEqual((self.image if device == '/dev/sda' else self.neighbor).read_bytes(), changed)

    def test_diagnostic_write_stops_before_preflight(self):
        for cmd in self.diagnostics:
            with self.subTest(command=cmd):
                with self.assertRaisesRegex(RuntimeError, 'initial ISO diagnostics.* /dev/sda SHA-256 changed'):
                    self.inspect(cmd)
                self.assertNotIn(installer.PREFLIGHT, self.commands)

    def test_two_rounds_with_cleanup_and_shutdown(self):
        self.inspect()
        expected = self.diagnostics + self.refusals + self.diagnostics
        self.assertEqual(self.commands, [step for cmd in expected for step in (cmd, 'mount', 'ls /')])
        self.guest.poweroff.assert_called_once_with()

    def test_shutdown_write_is_detected(self):
        self.guest.poweroff.side_effect = lambda: self.image.write_bytes(b'Xisk')
        with self.assertRaisesRegex(RuntimeError, 'ISO session changed the interrupted disk'):
            self.inspect()


class CLIDiskSessions(unittest.TestCase):
    def setUp(self):
        self.build = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.template = self.build / 'template.fd'
        self.template.write_bytes(b'initial')
        self.image = self.build / 'installed.img'
        self.image.write_bytes(bytes(4096))
        self.parts = self.enterContext(patch.object(installer, 'partitions', return_value=[
            {'start': 2, 'end': 3}, {'start': 4, 'end': 6}]))
        self.files = {}
        self.first, self.reboot = MagicMock(), MagicMock()
        for phase, guest in [('first', self.first), ('reboot', self.reboot)]:
            guest.__enter__.return_value = guest
            guest.log = self.build / f'{phase}.log'
            guest.boot = '[BOOT] Starting /bin/init from /dev/sda2 as PID 1'
            guest.output = b"[INIT] Started terminal session '/bin/sh' on console"
            guest.command.side_effect = lambda cmd, phase=phase: self.command(cmd, phase)
        self.enterContext(redirect_stdout(StringIO()))

    def command(self, command, phase):
        if command == 'mount':
            return '/dev/sda2 on / type ext2 (rw)'
        if command == 'cat /proc/cmdline':
            return 'root=PARTUUID=guid rootfstype=ext2 rw szpontinstall.require_commit'
        if command == 'uname -s':
            return 'SzpontOS'
        if command.startswith('echo '):
            self.assertEqual(phase, 'first')
            _, token, redirect, path = command.split()
            self.assertEqual(redirect, '>')
            self.files[path] = token + '\n'
            return ''
        if command == '/bin/sync':
            self.assertEqual(len(set(self.files.values())), 2)
            return ''
        self.assertEqual(phase, 'reboot')
        path = command.split()[-1]
        self.assertIn(command, (f'/bin/ls --numeric-stat {path}', f'cat {path}'))
        if path not in self.files:
            raise RuntimeError(f'missing {path}')
        data = self.files[path]
        if command == f'/bin/ls --numeric-stat {path}':
            data = f'0 0 100644 {len(data.encode())} {path}\n'
        return f'{command}\n{data}__PART_STATUS_0\n'


class PersistentDesktop(unittest.TestCase):
    checking = 'GUI checking /dev/sda profile=desktop\n'
    refusal = 'GUI select /dev/sda: /dev/sda: Existing partitions detected. Disk unchanged.\n'

    def setUp(self):
        self.build = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = self.build / 'desktop.iso'
        self.iso.write_bytes(b'iso')
        self.variables = self.build / 'OVMF_VARS.fd'
        self.variables.write_bytes(b'updated')
        code, template = self.build / 'code.fd', self.build / 'template.fd'
        code.write_bytes(b'code')
        template.write_bytes(b'initial')
        self.enterContext(patch.object(desktop, 'qemu_binary', return_value='qemu'))
        self.enterContext(patch.object(launcher, 'firmware', return_value=(code, template)))
        self.enterContext(patch.multiple(launcher, DISK_SIZE=4, SECTOR_SIZE=1))
        self.image = self.build / 'system.raw'
        self.image.write_bytes(b'disk')
        phases = ('live', 'first', 'live-return', 'reboot', 'recovery-live', 'recovery-boot')
        self.guests = {phase: MagicMock() for phase in phases}
        self.live, self.first, self.again, self.reboot, self.recovery, self.recovered = self.guests.values()
        for phase, guest in self.guests.items():
            guest.__enter__.return_value = guest
            guest.log = self.build / f'{phase}.log'
        self.launch = self.enterContext(patch.object(desktop, 'LauncherGuest', side_effect=self.launch_guest))
        self.live.until.side_effect = ['GUI ready /dev/sda\n',
            self.checking + 'GUI Preflight passed: Disk unchanged.\nGUI confirm /dev/sda\n',
            'GUI Ext2: copying system\nGUI Ext2: verifying system\nGUI Installation verified Disk installed. Cleanup: OK.',
            'Returned to sign-in']
        self.first.poweroff.side_effect = lambda: self.image.write_bytes(b'synced')
        for guest in (self.again, self.recovery):
            guest.until.side_effect = lambda pattern, timeout, g=guest: self.serial(g, pattern, timeout)
        self.preview = self.checking + self.refusal
        self.gpt = self.enterContext(patch.object(desktop, 'partitions', return_value=[{}, {'partuuid': 'guid'}]))
        self.root = self.enterContext(patch.object(desktop, 'check_running_root'))
        self.content = self.enterContext(patch.object(desktop, 'wait_for_document'))
        for guest in (self.first, self.reboot, self.recovered):
            guest.command.side_effect = self.document_command

    def launch_guest(self, directory, phase, iso=None):
        if phase == 'recovery-live':
            self.reboot.__exit__.assert_called_once()
            self.assertFalse(self.variables.exists())
            self.assertEqual((directory / SAVED_VARS).read_bytes(), b'updated')
        if phase == 'recovery-boot':
            self.recovery.__exit__.assert_called_once()
        launcher.qemu_command('qemu', directory, iso, desktop=True, display='none')
        self.assertEqual(self.variables.read_bytes(), b'initial' if phase.startswith('recovery-') else b'updated')
        return self.guests[phase]

    def document_command(self, cmd):
        path, token = self.first.save_document.call_args.args
        size = len(token) + 1
        return {f'wc -c {path}': f'{size} {path}\n', f'cat {path}': f'{cmd}\n{token}\n__PART_STATUS_0\n',
                f'/bin/ls --numeric-stat {path}': f'1000 1000 100600 {size} {path}\n'}[cmd]

    def serial(self, guest, pattern, timeout):
        self.assertTrue(0 < timeout <= 300)
        replies = {1: 'GUI ready /dev/sda\n', 2: self.preview, 3: 'Returned to sign-in'}
        guest.output = replies[guest.key.call_count].encode()
        # Exercise the real fatal markers and expire immediately on incomplete output.
        return disk_test.Guest.until(guest, pattern, 0, offset=0)

    def test_six_boots_preserve_document(self):
        with patch.object(launcher, 'qemu_command', wraps=launcher.qemu_command) as command:
            desktop.run(self.build, self.iso)
        self.assertEqual(command.call_args_list[4:], [call('qemu', self.build, None, desktop=True),
            call('qemu', self.build, self.iso, desktop=True, display='none'),
            call('qemu', self.build, None, desktop=True, display='none')])
        self.assertEqual(self.launch.call_args_list, [call(self.build, 'live', self.iso), call(self.build, 'first'),
            call(self.build, 'live-return', self.iso), call(self.build, 'reboot'),
            call(self.build, 'recovery-live', self.iso), call(self.build, 'recovery-boot')])
        for phase in ('live-return', 'recovery-live'):
            guest = self.guests[phase]
            self.assertEqual(guest.key.call_args_list, [call('f8'), call('ret'), call('esc')])
            guest.capture.assert_called_once_with(phase)
            guest.poweroff.assert_called_once_with()
        self.gpt.assert_called_once_with(self.image)
        boots = (self.first, self.reboot, self.recovered)
        self.assertEqual(self.root.call_args_list, [call(g, 'guid', '/dev/sda2') for g in boots])
        path, token = self.first.save_document.call_args.args
        document = installer.DesktopFile(path, token + '\n', installer.DesktopMetadata(1000, 1000, 0o600))
        self.content.assert_called_once_with(self.first, document)
        for phase in ('reboot', 'recovery-boot'):
            guest = self.guests[phase]
            guest.login.assert_called_once_with()
            guest.capture.assert_called_once_with(phase + '-desktop')
            guest.save_document.assert_not_called()
            guest.command.assert_any_call(f'cat {path}')
            guest.command.assert_any_call(f'/bin/ls --numeric-stat {path}')
            guest.poweroff.assert_called_once_with()

    def test_wrong_installed_refusal(self):
        with patch.object(launcher, 'qemu_command', side_effect=SystemExit('Missing disk')):
            with self.assertRaisesRegex(RuntimeError, 'unexpected installed refusal'):
                desktop.revisit_live(self.build, self.iso, recover=True)
        self.launch.assert_not_called()

    def test_recovery_refusal_write(self):
        self.recovery.capture.side_effect = lambda name: self.image.write_bytes(b'synceX')
        with self.assertRaisesRegex(RuntimeError, r'recovery-live: after refusal: .*SHA-256 changed.*recovery-live\.log'):
            desktop.run(self.build, self.iso)
        self.recovery.poweroff.assert_not_called()

    def test_recovery_shutdown_resize(self):
        self.recovery.poweroff.side_effect = lambda: self.image.write_bytes(b'')
        with self.assertRaisesRegex(RuntimeError, r'recovery-live: after shutdown: .*size changed'):
            desktop.run(self.build, self.iso)
        self.recovered.__enter__.assert_not_called()

    def test_recovery_rejects_truncated_nvram(self):
        self.recovery.poweroff.side_effect = lambda: self.variables.write_bytes(b'short')
        with self.assertRaisesRegex(RuntimeError, 'recovery-live: expected fresh private'):
            desktop.run(self.build, self.iso)
        self.recovered.__enter__.assert_not_called()

    def test_recovery_rejects_reused_nvram(self):
        def reuse():
            self.variables.unlink()
            os.link(self.build / SAVED_VARS, self.variables)

        self.recovery.poweroff.side_effect = reuse
        with self.assertRaisesRegex(RuntimeError, 'recovery-live: expected fresh private'):
            desktop.run(self.build, self.iso)
        self.recovered.__enter__.assert_not_called()

    def test_recovery_lost_document(self):
        self.recovered.command.side_effect = lambda cmd: 'No such file\n'
        with self.assertRaisesRegex(RuntimeError, r'recovery-boot: incorrect desktop marker.*recovery-boot\.log'):
            desktop.run(self.build, self.iso)

    def test_recovery_changed_mode(self):
        self.recovered.command.side_effect = lambda cmd: self.document_command(cmd).replace('100600 ', '100644 ')
        with self.assertRaisesRegex(RuntimeError, r'recovery-boot: .*mode expected 100600, got 100644.*recovery-boot\.log'):
            desktop.run(self.build, self.iso)

    def test_reject_unexpected_gui_outcomes(self):
        for event in ('confirm /dev/sda', 'Worker lost', 'Reserving target disk', 'Ext2: copying system'):
            with self.subTest(event=event):
                self.again.reset_mock()
                self.launch.side_effect = [self.again]
                self.preview = self.checking + f'GUI {event}\n' + self.refusal
                with self.assertRaisesRegex(RuntimeError, rf'live-return: .*{event}.*live-return\.log'):
                    desktop.revisit_live(self.build, self.iso)

    def test_wrong_diagnosis(self):
        self.preview = self.checking + self.refusal.replace('Existing partitions detected', 'Unknown mount state')
        with self.assertRaisesRegex(RuntimeError, r'live-return: unexpected refusal'):
            desktop.run(self.build, self.iso)
        self.reboot.__enter__.assert_not_called()

    def test_interrupted_check(self):
        self.preview = self.checking
        with self.assertRaisesRegex(RuntimeError, r'live-return: timeout .*live-return\.log'):
            desktop.run(self.build, self.iso)
        self.again.__exit__.assert_called_once()
        self.reboot.__enter__.assert_not_called()

    def test_refusal_write(self):
        self.again.capture.side_effect = lambda name: self.image.write_bytes(b'synceX')
        with self.assertRaisesRegex(RuntimeError, r'live-return: after refusal: .*SHA-256 changed.*live-return\.log'):
            desktop.run(self.build, self.iso)
        self.again.poweroff.assert_not_called()

    def test_interrupted_shutdown(self):
        self.again.poweroff.side_effect = RuntimeError('QEMU exited')
        with self.assertRaisesRegex(RuntimeError, r'live-return: QEMU exited.*live-return\.log'):
            desktop.run(self.build, self.iso)
        self.reboot.__enter__.assert_not_called()

    def test_shutdown_resize(self):
        self.again.__exit__.side_effect = lambda *args: self.image.write_bytes(b'')
        with self.assertRaisesRegex(RuntimeError, r'live-return: after shutdown: .*size changed.*live-return\.log'):
            desktop.run(self.build, self.iso)
        self.reboot.__enter__.assert_not_called()


class PersistentCLI(CLIDiskSessions):
    refusals = (installer.PREFLIGHT, installer.INSTALL, installer.DEPLOY)

    def setUp(self):
        super().setUp()
        self.iso = self.build / 'cli.iso'
        self.iso.write_bytes(b'iso')
        self.variables = self.build / 'OVMF_VARS.fd'
        self.variables.write_bytes(b'updated')
        code = self.build / 'code.fd'
        code.write_bytes(b'code')
        self.enterContext(patch('run_installer_qemu.firmware', return_value=(code, self.template)))
        self.enterContext(patch.multiple('run_installer_qemu', DISK_SIZE=4, SECTOR_SIZE=1))
        self.image = self.build / 'system.raw'
        self.image.write_bytes(b'disk')
        def finish_first_boot(*args):
            self.image.write_bytes(b'synced')

        self.first.__exit__.side_effect = finish_first_boot
        self.live, self.again, self.recovery, self.recovered = [MagicMock() for _ in range(4)]
        for guest in (self.live, self.again, self.recovery, self.recovered):
            guest.__enter__.return_value = guest
        self.recovered.log = self.build / 'recovery-boot.log'
        self.recovered.boot = self.reboot.boot
        self.recovered.output = self.reboot.output
        self.recovered.command.side_effect = lambda cmd: self.command(cmd, 'reboot')
        self.live.command.return_value = 'Installation complete. UEFI boot files and Ext2 system verified [elapsed 1s]'
        self.again.command.side_effect = self.live_command
        self.recovery.command.side_effect = self.live_command
        self.damage = None
        self.enterContext(patch.object(persistent, 'check_wizard_progress'))
        self.gpt = self.enterContext(patch.object(persistent, 'partitions', return_value=[{}, {'partuuid': 'guid'}]))
        self.launch = self.enterContext(patch.object(persistent, 'LauncherGuest', side_effect=self.launch_guest))

    def launch_guest(self, qemu, directory, phase, iso=None):
        if phase == 'recovery-live':
            self.reboot.__exit__.assert_called_once()
            self.assertFalse(self.variables.exists())
            self.assertEqual((directory / SAVED_VARS).read_bytes(), b'updated')
        if phase == 'recovery-boot':
            self.recovery.__exit__.assert_called_once()
        launcher.qemu_command(qemu, directory, iso, desktop=False)
        self.assertEqual(self.variables.read_bytes(), b'initial' if phase.startswith('recovery-') else b'updated')
        return {'live': self.live, 'first': self.first, 'live-return': self.again, 'reboot': self.reboot,
                'recovery-live': self.recovery, 'recovery-boot': self.recovered}[phase]

    def live_command(self, cmd, **kwargs):
        if cmd == self.damage:
            self.image.write_bytes(b'Xynced')
        if cmd == 'mount':
            return 'rootfs on / type ramfs (rw)'
        if cmd == 'ls /szpontinstall':
            return 'initramfs.tar'
        if cmd == 'ls /':
            return 'szpontinstall'
        if cmd == installer.INSPECT:
            return '/dev/sda: ' + installer.INSPECTION_MESSAGES['committed']
        self.assertIn(cmd, self.refusals)
        self.assertEqual(kwargs, dict(status=1, timeout=40))
        return existing_nodes_refusal(cmd)

    def exercise(self):
        persistent.run('qemu', self.build, self.iso)

    def test_six_boots_and_all_refusals(self):
        with patch.object(launcher, 'qemu_command', wraps=launcher.qemu_command) as command:
            self.exercise()
        self.assertEqual(command.call_args_list[4:], [call('qemu', self.build, iso, desktop=False)
                                                     for iso in (None, self.iso, None)])
        self.assertEqual(self.launch.call_args_list, [call('qemu', self.build, 'live', self.iso),
                                                      call('qemu', self.build, 'first'),
                                                      call('qemu', self.build, 'live-return', self.iso),
                                                      call('qemu', self.build, 'reboot'),
                                                      call('qemu', self.build, 'recovery-live', self.iso),
                                                      call('qemu', self.build, 'recovery-boot')])
        self.gpt.assert_called_once_with(self.image)
        self.assertEqual(self.first.command.call_args, call('/bin/sync'))
        commands = [c.args[0] for c in self.again.command.call_args_list]
        self.assertEqual(commands, ['mount', 'ls /szpontinstall'] + [
            step for cmd in (installer.INSPECT, *self.refusals) for step in (cmd, 'mount', 'ls /')])
        self.again.poweroff.assert_called_once_with()
        self.assertEqual(self.recovery.command.call_args_list, self.again.command.call_args_list)
        self.recovery.poweroff.assert_called_once_with()
        self.assertEqual(self.recovered.command.call_args_list, self.reboot.command.call_args_list)
        self.recovered.poweroff.assert_called_once_with()
        for path in ('/home/szpont/cli-check.txt', '/etc/cli-check.txt'):
            self.reboot.command.assert_any_call(f'cat {path}')

    def test_missing_nvram_requires_specific_refusal(self):
        for outcome, error in (([], 'installed accepted'), (SystemExit('Missing disk'), 'unexpected installed refusal')):
            with self.subTest(error=error), patch.object(launcher, 'qemu_command', side_effect=[outcome]):
                with self.assertRaisesRegex(RuntimeError, error):
                    persistent.revisit_live('qemu', self.build, self.iso, recover=True)
                (self.build / SAVED_VARS).rename(self.variables)
                self.launch.assert_not_called()

    def test_refusal_must_leave_directory_and_disk_unchanged(self):
        original = launcher.qemu_command

        def refuse(*args, **kwargs):
            target.write_bytes(b'xxxx')
            return original(*args, **kwargs)

        for target, error in ((self.build / 'unexpected', 'changed files'), (self.image, 'SHA-256 changed')):
            with self.subTest(target=target), patch.object(launcher, 'qemu_command', side_effect=refuse):
                with self.assertRaisesRegex(RuntimeError, error):
                    persistent.revisit_live('qemu', self.build, self.iso, recover=True)
                (self.build / SAVED_VARS).rename(self.variables)
                self.launch.assert_not_called()

    def test_recovery_shutdown_write(self):
        self.recovery.__exit__.side_effect = lambda *args: self.image.write_bytes(b'Xynced')
        with self.assertRaisesRegex(RuntimeError, r'recovery-live: after shutdown: .*SHA-256 changed.*recovery-live\.log'):
            self.exercise()
        self.recovered.__enter__.assert_not_called()

    def test_lost_marker_after_recovery(self):
        self.recovery.poweroff.side_effect = lambda: self.files.pop('/home/szpont/cli-check.txt')
        with self.assertRaisesRegex(RuntimeError, r'recovery-boot: missing /home/szpont/cli-check.txt.*recovery-boot\.log'):
            self.exercise()

    def test_stop_at_first_write(self):
        for cmd in (installer.INSPECT, *self.refusals):
            with self.subTest(cmd=cmd):
                self.damage = cmd
                self.launch.side_effect = [self.live, self.first, self.again, self.reboot]
                with self.assertRaisesRegex(RuntimeError, r'live-return: .*SHA-256 changed.*live-return\.log'):
                    self.exercise()
                self.assertEqual(self.again.command.call_args.args, (cmd,))
                self.reboot.__enter__.assert_not_called()

    def test_shutdown_resize(self):
        self.again.__exit__.side_effect = lambda *args: self.image.write_bytes(b'')
        with self.assertRaisesRegex(RuntimeError, r'live-return: after shutdown: .*size changed.*live-return\.log'):
            self.exercise()

    def test_wrong_boot(self):
        self.again.command.side_effect = self.first.command
        with self.assertRaisesRegex(RuntimeError, r'live-return: expected live ramfs.*live-return\.log'):
            self.exercise()

    def test_lost_marker_after_live(self):
        self.again.poweroff.side_effect = lambda: self.files.pop('/etc/cli-check.txt')
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli reboot: missing /etc/cli-check.txt.*reboot\.log'):
            self.exercise()


class InstalledCLI(CLIDiskSessions):
    def setUp(self):
        super().setUp()
        self.factory = self.enterContext(patch.object(installer, 'UefiGuest', side_effect=self.boot))

    def boot(self, build, image, variables, code, cpus, name):
        self.assertEqual((build, image, variables, code, cpus),
                         (self.build, self.image, self.build / 'vars.fd', 'code', 4))
        if self.factory.call_count == 1:
            self.assertEqual(variables.read_bytes(), b'initial')
            variables.write_bytes(b'updated')
            return self.first
        self.first.poweroff.assert_called_once()
        self.first.__exit__.assert_called_once()
        self.assertEqual(variables.read_bytes(), b'updated')
        return self.reboot

    def exercise(self, name='installer-cli-from-desktop'):
        installer.boot_installed_cli(self.build, self.image, 'guid', 'code', self.template, name)

    def write_byte(self, offset):
        with self.image.open('r+b') as disk:
            disk.seek(offset)
            disk.write(b'X')

    def test_two_disk_boots(self):
        self.first.poweroff.side_effect = lambda: self.write_byte(2048)
        self.reboot.poweroff.side_effect = lambda: self.write_byte(3583)
        with patch.object(installer, 'range_fingerprint', wraps=installer.range_fingerprint) as digest:
            self.exercise('installer-gui-cli')
        self.parts.assert_called_once_with(self.image)
        self.assertEqual(digest.call_args_list, [call(self.image, 0, 2048, 'before root'),
                                                 call(self.image, 3584, 4096, 'after root')] * 3)
        self.assertEqual([item.args[-1] for item in self.factory.call_args_list],
                         ['installer-gui-cli-first', 'installer-gui-cli-reboot'])
        self.assertEqual({Path(path).parent for path in self.files}, {Path('/home/szpont'), Path('/etc')})
        for guest in (self.first, self.reboot):
            guest.command.assert_has_calls([call('mount'), call('cat /proc/cmdline'), call('uname -s')])
            guest.poweroff.assert_called_once()
        self.assertEqual(self.first.command.call_args, call('/bin/sync'))
        for path in self.files:
            self.reboot.command.assert_has_calls([call(f'/bin/ls --numeric-stat {path}'), call(f'cat {path}')])

    def test_invalid_geometry_stops_before_first_boot(self):
        self.parts.return_value[1]['end'] = 7
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli first: .*invalid root geometry.*first\.log'):
            self.exercise()
        self.factory.assert_not_called()

    def test_protected_regions_and_size(self):
        for name in ('installer-cli-from-desktop', 'installer-gui-cli'):
            for phase, guest, boots in (('first', self.first, 1), ('reboot', self.reboot, 2)):
                for offset, area in ((512, 'before root'), (2047, 'before root'),
                                     (3584, 'after root'), (4095, 'after root'), (4096, 'image size')):
                    with self.subTest(name=name, phase=phase, offset=offset):
                        self.image.write_bytes(bytes(4096))
                        self.files.clear()
                        self.factory.reset_mock()
                        for machine in (self.first, self.reboot):
                            machine.reset_mock()
                            machine.poweroff.side_effect = None
                        guest.poweroff.side_effect = lambda: self.write_byte(offset)
                        with self.assertRaisesRegex(RuntimeError, rf'UEFI cli {phase}: modified installed.img '
                                                                 rf'\(/dev/sda\) {area}.*{phase}\.log'):
                            self.exercise(name)
                        self.assertEqual(self.factory.call_count, boots)

    def test_guest_failure_keeps_integrity_note(self):
        def fail():
            self.write_byte(1024)
            raise RuntimeError('shutdown failed')

        self.first.poweroff.side_effect = fail
        with self.assertRaisesRegex(RuntimeError, 'UEFI cli first: shutdown failed') as error:
            self.exercise()
        note, = error.exception.__notes__
        self.assertIn('modified installed.img (/dev/sda) before root [0, 2048)', note)
        self.assertIn('first.log', note)
        self.factory.assert_called_once()

    def test_missing_home(self):
        self.first.poweroff.side_effect = lambda: self.files.pop('/home/szpont/cli-check.txt')
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli reboot: missing /home/szpont/.*reboot\.log'):
            self.exercise()

    def test_extra_etc_bytes(self):
        def append():
            self.files['/etc/cli-check.txt'] += 'extra\n'

        self.first.poweroff.side_effect = append
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli reboot: incorrect .* /etc/.*reboot\.log'):
            self.exercise()

    def test_wrong_marker_same_size(self):
        def replace():
            self.files['/home/szpont/cli-check.txt'] = self.files['/etc/cli-check.txt']

        self.first.poweroff.side_effect = replace
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli reboot: incorrect .* /home/szpont/.*reboot\.log'):
            self.exercise()

    def test_rescue_stops_before_reboot(self):
        self.first.__enter__.side_effect = RuntimeError('SzpontOS UEFI rescue:')
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli first: .*rescue:.*first\.log'):
            self.exercise()
        self.factory.assert_called_once()
        self.first.command.assert_not_called()

    def test_x11_in_shutdown_tail(self):
        self.reboot.output += b'\n[startx]'
        with self.assertRaisesRegex(RuntimeError, r'UEFI cli reboot: .*startx.*reboot\.log'):
            self.exercise()


class OfflineInode(unittest.TestCase):
    stat = (b'Inode: 42   Type: regular    Mode:  0600   Flags: 0x0\n'
            b'User: 1000   Group: 1001   Project: 0   Size: 3\n')

    def read_stat(self, data):
        def stream(root, operation, path, limit, consume, timeout):
            self.assertEqual((root, operation, path, timeout), ('root.img', 'stat', '"/a file"', 15))
            self.assertGreaterEqual(limit, len(data))
            for byte in data:
                consume(bytes([byte]))

        with patch.object(disk_test, 'stream_debugfs', stream):
            return disk_test.inode('root.img', '/a file')

    def test_split_fields_and_large_block_map(self):
        data = self.stat + b'BLOCKS:\n' + b'(12345):12345, ' * 10000 + b'\n'
        self.assertEqual(self.read_stat(data), (42, 'regular', 0o600, 1000, 1001, data.decode()))

    def test_invalid_metadata(self):
        for field in (b'42', b'regular', b'0600', b'1000', b'1001', b'Size: 3'):
            with self.subTest(field=field), self.assertRaisesRegex(RuntimeError, '/a file'):
                self.read_stat(self.stat.replace(field, b'') + b'Fragment: Address: 0 Number: 0 Size: 0\n')
        for mode in (b'0680', b'0600x', b'060'):
            with self.subTest(mode=mode), self.assertRaisesRegex(RuntimeError, '/a file'):
                self.read_stat(self.stat.replace(b'0600', mode))

    def test_partial_stat_fails_before_cat(self):
        popen = subprocess.Popen
        code = (f'import os; os.write(1, {self.stat!r}); '
                'os.write(2, b"debugfs 1.47.2 (1-Jan-2025)\\nstat: Input/output error " + b"x" * 3000)')
        with (patch.object(subprocess, 'Popen', side_effect=lambda args, **kw: popen([sys.executable, '-c', code], **kw)),
              patch.object(installer, 'offline_contents') as cat,
              self.assertRaisesRegex(RuntimeError, 'debugfs stat .*a file.*Input/output error') as error):
            installer.check_offline_file('root.img', installer.DesktopFile('/a file', 'ok\n'))
        cat.assert_not_called()
        self.assertLessEqual(len(str(error.exception)), 512)

    def test_real_ext2(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            image = folder / 'root.img'
            source = folder / 'source'
            (source / 'tmp').mkdir(parents=True)
            (source / 'tmp').chmod(0o1777)
            (source / 'a file').write_bytes(b'ok\n')
            (source / 'a file').chmod(0o640)
            (source / 'alias').hardlink_to(source / 'a file')
            (source / 'duplicate').write_bytes(b'ok\n')
            (source / 'link').symlink_to('a file')
            with image.open('wb') as disk:
                disk.truncate(8 * disk_test.MIB)
            disk_test.run('mke2fs', '-q', '-t', 'ext2', '-d', source, image)
            regular = disk_test.inode(image, '/a file')
            self.assertEqual(regular[1:3], ('regular', 0o640))
            self.assertEqual(disk_test.inode_size(regular[5]), 3)
            shared = installer.DesktopFile('/alias', 'ok\n', identity=(regular[0], 2))
            installer.check_offline_file(image, shared)
            with self.assertRaisesRegex(RuntimeError, 'inode expected'):
                installer.check_offline_file(image, installer.replace(shared, path='/duplicate'))
            self.assertEqual(disk_test.inode(image, '/tmp')[1:3], ('directory', 0o1777))
            link = disk_test.inode(image, '/link')
            self.assertEqual(link[1], 'symlink')
            self.assertIn('Fast link dest: "a file"', link[5])
            installer.check_offline_link(image, installer.DesktopLink('/link', 'a file'))
            with self.assertRaisesRegex(RuntimeError, 'expected symlink target'):
                installer.check_offline_link(image, installer.DesktopLink('/link', 'b file'))


class MetadataRescueValidation(unittest.TestCase):
    def test_rejects_changed_metadata_and_contents(self):
        snapshot = installer.MetadataSnapshot(
            {'/etc': (10, 'directory', 0o755, 0, 0),
             installer.FSTAB: (11, 'regular', 0o644, 0, 0),
             '/bin': (12, 'directory', 0o755, 0, 0),
             installer.INIT: (13, 'regular', 0o755, 0, 0)},
            b'PARTUUID=guid / ext2 rw 0 1\n', b'SZPONTINSTALL 1\nPARTUUID=guid\n',
            b'init bytes')
        entries = dict(snapshot.objects)
        contents = {installer.FSTAB: snapshot.fstab, installer.MARKER: snapshot.commit}
        contents[installer.INIT] = snapshot.init
        with patch.object(installer, 'inode', side_effect=lambda root, path: (*entries[path], '')), \
                patch.object(installer, 'contents', side_effect=lambda root, path: contents[path]):
            installer.check_metadata_snapshot('root.img', 'baseline', snapshot)
            for path, field, value in (
                    ('/etc', 0, 99), ('/etc', 1, 'regular'), ('/etc', 2, 0o700),
                    ('/etc', 3, 1000), ('/etc', 4, 1000),
                     (installer.FSTAB, 0, 99), (installer.FSTAB, 1, 'directory'),
                     (installer.FSTAB, 2, 0o600), (installer.FSTAB, 3, 1000),
                     (installer.FSTAB, 4, 1000),
                     ('/bin', 0, 99), ('/bin', 1, 'regular'), ('/bin', 2, 0o700),
                     ('/bin', 3, 1000), ('/bin', 4, 1000),
                     (installer.INIT, 0, 99), (installer.INIT, 1, 'directory'),
                     (installer.INIT, 2, 0o700), (installer.INIT, 3, 1000),
                     (installer.INIT, 4, 1000)):
                original = entries[path]
                changed = list(original)
                changed[field] = value
                entries[path] = tuple(changed)
                with self.subTest(path=path, field=field), self.assertRaises(RuntimeError):
                    installer.check_metadata_snapshot('root.img', 'changed', snapshot)
                entries[path] = original
            for path in (installer.FSTAB, installer.MARKER, installer.INIT):
                original = contents[path]
                contents[path] = b'changed\n'
                with self.subTest(path=path), self.assertRaises(RuntimeError):
                    installer.check_metadata_snapshot('root.img', 'changed', snapshot)
                contents[path] = original


class OfflineDirectory(unittest.TestCase):
    home = Path('/home/szpont')
    listing = b'/20/040755/1000/1000/.//\n/19/040755/0/0/..//\n/42/100600/1000/1000/document/3/\n'

    def read_directory(self, code, timeout=3, *, temp_pattern=None):
        popen = subprocess.Popen

        def launch(args, **kwargs):
            self.assertEqual(args, (uefi_tools.executable('debugfs'), '-R', 'ls -p /home/szpont', 'root.img'))
            self.child = popen([sys.executable, '-c', 'import os, time\n' + code], **kwargs)
            return self.child

        entries = (installer.DesktopFile('/home/szpont/document', 'ok\n'), installer.AbsentEntry('/home/szpont/old'))
        with patch.object(subprocess, 'Popen', side_effect=launch):
            installer.check_offline_directory('root.img', self.home, entries, timeout, check_editor_temps=True,
                                              temp_pattern=temp_pattern)

    def test_editor_temp_interrupts_listing(self):
        rows = self.listing + b'/43/100600/1000/1000/.szpontedit-aZ9_-0/0/\n'
        self.interrupted(f'os.write(1, {rows!r})', r'unexpected SzpontEdit temporary entry: \.szpontedit-aZ9_-0')

    def test_settings_temp_split_across_chunks(self):
        rows = self.listing + b'/43/100600/1000/1000/.szpont-ABC123/0/\n'
        code = f'os.write(1, {rows[:65]!r})\nos.write(1, {rows[65:]!r})'
        with self.assertRaisesRegex(RuntimeError, r'unexpected temporary entry: /home/szpont/\.szpont-ABC123'):
            self.read_directory(code, temp_pattern=rb'\.szpont-[A-Za-z0-9_-]{6}')

    def test_settings_temp_unrelated_files_are_allowed(self):
        rows = self.listing + b'/43/100600/1000/1000/custom.conf/0/\n'
        self.read_directory(f'os.write(1, {rows!r})', temp_pattern=rb'\.szpont-[A-Za-z0-9_-]{6}')
        self.assertEqual(self.child.returncode, 0)

    def test_settings_temp_incomplete_listing_fails(self):
        rows = self.listing.replace(b'/42/100600/1000/1000/document/3/\n', b'')
        with self.assertRaisesRegex(RuntimeError, 'incomplete listing: missing document'):
            self.read_directory(f'os.write(1, {rows!r})', temp_pattern=rb'\.szpont-[A-Za-z0-9_-]{6}')

    def test_settings_temp_read_limit_fails(self):
        with patch.object(installer, 'OFFLINE_LIST_LIMIT', 16384):
            self.interrupted(f'os.write(1, {self.listing!r} + b"\\n" * 16384)',
                             'exceeded 16384 bytes on stdout')

    def test_real_ext2_editor_temps(self):
        with tempfile.TemporaryDirectory() as tmp:
            image = Path(tmp) / 'root.img'
            source = Path(tmp) / 'source'
            home = source / 'home/szpont'
            home.mkdir(parents=True)
            (source / 'tmp').mkdir()
            for name in ('notes.txt', '.szpontedit-abc12', '.szpontedit-abc1234', '.szpontedit-abc12!',
                         'xszpontedit-abc123', '.szpontedit-abc123.txt', '.szpontedit-Az_9-0'):
                (home / name).touch()
            (source / 'tmp/.szpontedit-123456').touch()
            with image.open('wb') as disk:
                disk.truncate(8 * disk_test.MIB)
            disk_test.run('mke2fs', '-q', '-t', 'ext2', '-d', source, image)
            document = installer.DesktopFile('/home/szpont/notes.txt', '')
            control = installer.DesktopFile('/home/szpont/.szpontedit-Az_9-0', '')
            installer.check_offline_directory(image, self.home, (document,))
            with self.assertRaisesRegex(RuntimeError, r'/home/szpont: .*\.szpontedit-Az_9-0'):
                installer.check_offline_directory(image, self.home, (document,), check_editor_temps=True)
            state = installer.DesktopState(document, controls=(control,), check_editor_temps=True,
                                           absent=(installer.AbsentEntry('/tmp/old'),))
            installer.check_offline_entries(image, state)

    def test_many_extra_entries(self):
        self.read_directory(f'os.write(2, b"debugfs 1.47.2 (1-Jan-2025)\\n")\n'
                            f'os.write(1, {self.listing!r})\n'
                            'for i in range(50000): print(f"/{i+50}/100644/0/0/extra-{i}/1/")')
        self.assertEqual(self.child.returncode, 0)

    def test_partial_listing_error_at_status_zero(self):
        with self.assertRaisesRegex(RuntimeError, 'debugfs ls /home/szpont: .*Input/output error') as error:
            self.read_directory(f'os.write(1, {self.listing!r})\n'
                                'os.write(2, b"ls: Input/output error " + b"x" * 3000)')
        self.assertLessEqual(len(str(error.exception)), 512)
        self.assertEqual(self.child.returncode, 0)

    def interrupted(self, code, reason, timeout=3):
        with self.assertRaisesRegex(RuntimeError, reason) as error:
            self.read_directory(code + '\ntime.sleep(10)', timeout)
        self.assertIn(str(self.home), str(error.exception))
        self.assertLess(len(str(error.exception)), 512)
        self.assertLess(self.child.returncode, 0)
        with self.assertRaises(ChildProcessError):
            os.waitpid(self.child.pid, os.WNOHANG)

    def test_long_row(self):
        self.interrupted(f'os.write(1, b"x" * {installer.OFFLINE_ROW_LIMIT + 1})', 'row exceeded')

    def test_stdout_limit(self):
        with patch.object(installer, 'OFFLINE_LIST_LIMIT', 16384):
            self.interrupted(f'os.write(1, {self.listing!r} + b"\\n" * 16384)', 'exceeded 16384 bytes on stdout')

    def test_stderr_limit(self):
        self.interrupted(f'os.write(2, b"x" * {disk_test.DEBUGFS_STDERR_LIMIT + 1})', 'excessive diagnostics')

    def test_timeout(self):
        self.interrupted('os.close(1)\nos.close(2)', 'timed out', timeout=0.2)


class InstalledDesktop(unittest.TestCase):
    sibling = '/home/szpont/notes.txt'
    notes = 'notes-abc\n'
    notes_after_save = notes
    notes_reboot_inode = 75
    seed_inode = 40
    leftover = '/home/szpont/.szpontedit-Az_9-0'
    interrupted = 'interrupted-abc\n'
    deleted = '/home/szpont/desktop-abc-delete.txt'
    original = '/home/szpont/conflict.txt'
    protected = '/home/szpont/protected.txt'
    protected_text = 'protected-abc\n'
    recovered = '/home/szpont/recovered.txt'
    removed = '/home/szpont/removed.txt'
    rescued = '/home/szpont/rescued.txt'
    rescue_text = 'source-abc\nunsaved-abc\n'
    linked = '/home/szpont/linked.txt'
    target = '/home/szpont/target.txt'
    salvaged = '/home/szpont/salvaged.txt'
    target_text = 'control-abc\n'
    salvage_text = 'local-abc\npending-abc\n'
    link_after_save = link_after_reboot = target
    target_after_save = target_after_reboot = target_text
    salvage_after_reboot = salvage_text
    folder = '/home/szpont/locked'
    locked = folder + '/source.txt'
    draft = '/home/szpont/draft.txt'
    locked_text = locked_after_save = 'original-abc\n'
    draft_text = draft_after_reboot = 'original-abc\ndraft-abc\n'
    grouped = '/home/szpont/group.txt'
    private = '/home/szpont/private.txt'
    group_text = group_after_reboot = 'group-abc\n'
    private_text = private_first = private_after_reboot = 'group-abc\nprivate-abc\n'
    changed_gid = reboot_gid = 0
    private_gid = 1000
    shared = '/home/szpont/shared.txt'
    alias = '/home/szpont/alias.txt'
    separate = '/home/szpont/separate.txt'
    shared_text = 'shared-abc\n'
    separate_text = 'shared-abc\nextra-abc\n'
    sticky = '/home/szpont/sticky.txt'
    plain = '/home/szpont/plain.txt'
    sticky_text = 'sticky-abc\n'
    plain_text = plain_after_reboot = 'sticky-abc\nadded-abc\n'
    sticky_mode = sticky_reboot_mode = '101600'
    plain_reboot_mode = '100600'
    external = 'external-abc\n'
    base = 'base-abc\n'
    buffer = 'base-abc\nedit-abc\n'
    # The short mock UUID needs nine doublings: 256 lines still fit in 4096 bytes.
    body = 'desktop-abc\n' * 512
    replaced = body + 'replace-abc\n'
    appended = replaced + 'reboot-abc\n'
    final = 'short-abc\n'
    replaced_size = len(replaced.encode())
    final_size = len(final.encode())

    def setUp(self):
        self.build = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.template = self.build / 'template.fd'
        self.template.write_bytes(b'initial')
        self.image = self.build / 'installed.img'
        self.neighbor = self.build / 'neighbor.img'
        self.neighbor.write_bytes(b'original')
        self.popen = subprocess.Popen
        self.launch = self.enterContext(patch('disk_test.subprocess.Popen'))
        self.enterContext(patch('disk_test.guest_versions', return_value={}))
        self.enterContext(patch.object(installer.uuid, 'uuid4', return_value=Mock(hex='abc')))
        self.now = 0
        self.enterContext(patch.object(installer.time, 'monotonic', lambda: self.now))
        self.sleep = self.enterContext(patch.object(installer.time, 'sleep', side_effect=self.advance))
        self.first, self.reboot, self.third = Mock(), Mock(), Mock()
        def connect(machine):
            guest = (self.first, self.reboot, self.third)[self.launch.call_count - 1]
            machine.boot = guest.boot
            guest.launch.side_effect = machine.launch
            guest.machine = machine
            machine.wait = guest.wait
            machine.command = guest.command
            machine.poweroff = guest.poweroff
            for name in ('login', 'logout', 'capture', 'launch', 'key', 'type'):
                setattr(machine, name, getattr(guest, name))
            return machine

        self.enterContext(patch.object(installer.InstalledDesktop, '__enter__', connect))
        self.shutdown = self.enterContext(patch.object(installer.InstalledDesktop, '__exit__', return_value=False))
        self.output = self.enterContext(redirect_stdout(StringIO()))
        self.root_bytes = bytearray(b'R' * (3 * 512))
        self.root_bytes[1024 + 58:1024 + 60] = b'\x01\0'
        self.image.write_bytes(b'X' * 512 + self.root_bytes + bytes(512))
        (self.build / 'root.img').write_bytes(b'old')

        def partitions(image):
            if self.launch.called:
                self.assertEqual(self.shutdown.call_count, self.launch.call_count)
                self.reboot.poweroff.assert_called_once()
            self.assertEqual(image, self.image)
            return [dict(start=0, end=0), dict(start=1, end=3)]

        self.parts = self.enterContext(patch.object(installer, 'partitions', side_effect=partitions))
        self.extract = self.enterContext(patch.object(installer, 'extract', wraps=disk_test.extract))
        self.ext2 = self.enterContext(patch.object(installer, 'check_ext2', wraps=disk_test.check_ext2))
        self.fsck = self.enterContext(patch('disk_test.subprocess.run', return_value=None))
        text = f'User: 1000   Group: 1000   Project: 0   Size: {self.final_size}\nFragment: Address: 0 Number: 0 Size: 0\n'
        self.stat = self.enterContext(patch.object(installer, 'inode', return_value=(42, 'regular', 0o600, 1000, 1000, text)))
        self.reader = installer.offline_contents
        self.data = self.enterContext(patch.object(installer, 'offline_contents', return_value=self.final.encode()))
        self.home = (b'/20/040755/1000/1000/.//\n/19/040755/0/0/..//\n' +
                     f'/42/100600/1000/1000/desktop-check.txt/{self.final_size}/\n\n'.encode())
        self.controls = {self.leftover: self.interrupted, self.sibling: self.notes, self.original: self.base,
                         self.protected: self.protected_text, self.recovered: self.buffer, self.rescued: self.rescue_text,
                         self.target: self.target_text, self.salvaged: self.salvage_text,
                         self.locked: self.locked_text, self.draft: self.draft_text,
                         self.grouped: self.group_text, self.private: self.private_text,
                         self.shared: self.shared_text, self.alias: self.shared_text, self.separate: self.separate_text,
                         self.sticky: self.sticky_text, self.plain: self.plain_text}
        self.identities = {self.shared: (70, 2), self.alias: (70, 2), self.separate: (71, 1),
                           self.sticky: (73, 1), self.plain: (74, 1)}
        self.locked_rows = b'/61/040555/0/0/.//\n/20/040755/1000/1000/..//\n'
        self.control_stats = {}
        for ino, (file, data) in enumerate(self.controls.items(), 50):
            ino, links = self.identities.get(file, (ino, 1))
            gid = 0 if file == self.grouped else 1000
            mode = 0o1600 if file == self.sticky else 0o600
            if file == self.sibling:
                ino, mode = 75, 0o640
            row = f'/{ino}/10{mode:04o}/1000/{gid}/{Path(file).name}/{len(data)}/\n'.encode()
            if file == self.locked:
                self.locked_rows += row
            else:
                self.home += row
            self.control_stats[file] = (ino, 'regular', mode, 1000, gid,
                                        f'User: 1000 Group: {gid} Size: {len(data)}\nLinks: {links}   Blockcount: 8\n')
        self.home += f'/60/120777/0/0/linked.txt/{len(self.target)}/\n'.encode()
        self.control_stats[self.linked] = (60, 'symlink', 0o777, 0, 0,
                                           f'User: 0 Group: 0 Size: {len(self.target)}\nFast link dest: "{self.target}"\n')
        self.stat.side_effect = lambda root, file: self.control_stats.get(file, DEFAULT)
        self.data.side_effect = self.control_contents
        self.listing = Mock()
        stream = installer.stream_debugfs

        def read_stream(root, operation, path, limit, consume, timeout):
            if operation == 'cat':
                return stream(root, operation, path, limit, consume, timeout)
            self.listing(root, operation, path, limit, timeout)
            rows = self.home if path == Path('/home/szpont') else b'/2/040755/0/0/.//\n/1/040755/0/0/..//\n'
            if path == Path(self.folder):
                rows = self.locked_rows
            for byte in rows:
                consume(bytes([byte]))

        self.enterContext(patch.object(installer, 'stream_debugfs', read_stream))
        self.offline = Mock()
        for name in ('parts', 'extract', 'ext2', 'fsck', 'stat', 'data', 'listing'):
            self.offline.attach_mock(getattr(self, name), name)

        # Keep first-shutdown data independent of faults injected into the final image.
        self.first_stats = self.control_stats.copy()
        self.first_stats['/home/szpont/desktop-check.txt'] = (
            41, 'regular', 0o600, 1000, 1000, f'User: 1000 Group: 1000 Size: {self.replaced_size}\n')
        first_data = {**self.controls, '/home/szpont/desktop-check.txt': self.replaced}
        first_home = self.home.replace(b'/42/', b'/41/').replace(
            f'desktop-check.txt/{self.final_size}/'.encode(), f'desktop-check.txt/{self.replaced_size}/'.encode())
        first_locked = self.locked_rows
        check = installer.check_offline_desktop

        def inspect(image, state):
            if self.shutdown.call_count != 1:
                return check(image, state)
            self.first.poweroff.assert_called_once()
            self.assertEqual(self.launch.call_count, 1)
            with (patch.object(installer, 'partitions', return_value=[{}, dict(start=1, end=3)]),
                  patch.object(installer, 'extract', disk_test.extract), patch.object(installer, 'check_ext2'),
                  patch.object(installer, 'inode', lambda root, file: self.first_stats[file]),
                  patch.object(installer, 'offline_contents', lambda root, file, size: first_data[file].encode()),
                  patch.object(self, 'home', first_home), patch.object(self, 'locked_rows', first_locked),
                  patch.object(self, 'listing')):
                check(image, state)

        self.inspections = self.enterContext(patch.object(installer, 'check_offline_desktop', side_effect=inspect))

    def advance(self, seconds):
        self.now += seconds

    def control_contents(self, root, file, size):
        return self.controls[file].encode() if file in self.controls else DEFAULT

    def exercise(self, spare=None, extra='', edited=None, first_meta='1000 1000 100600 12',
                 replacement=replaced, replacement_meta=f'1000 1000 100600 {replaced_size}',
                 restored=replaced, reboot_meta=f'1000 1000 100600 {replaced_size}', size_error=0, control='desktop-abc',
                 missing='No such file or directory', shortened=final, short_meta=f'1000 1000 100600 {final_size}',
                 after_save=external, after_reboot=base, recovered_text=buffer, reboot_leftover=interrupted,
                 after_rename=base, after_replace=protected_text, first_copy=buffer,
                 after_confirm=protected_text, confirmed_mode='100600', reboot_mode='100600',
                 removed_error='No such file or directory', reboot_removed='No such file or directory',
                 rescue_first=rescue_text, rescue_reboot=rescue_text, third_text=None, third_guid='guid'):
        editor = edited is not None
        path = '/home/szpont/desktop-check.txt' if editor else '/home/szpont/desktop-abc.txt'
        for guest, device in ((self.first, '/dev/sdb2' if spare else '/dev/sda2'),
                              (self.reboot, '/dev/sda2'), (self.third, '/dev/sda2')):
            guest.boot = f'[BOOT] Starting /bin/init from {device} as PID 1'
            guid = third_guid if guest is self.third else 'guid'
            replies = {
                'mount': f'{device} on / type ext2 (rw)',
                'cat /proc/cmdline': f'root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit',
                f'echo desktop-abc > {path}': '', '/bin/sync': '',
                f'echo base-abc > {self.original}': '', f'echo external-abc > {self.original}': '',
                f'echo pending > {self.deleted}': '',
                f'echo desktop-abc > {self.deleted}': '',
                f'cat {self.deleted}': f'cat {self.deleted}\n{control}\n__PART_STATUS_0\n',
                f'wc -c {self.deleted}': f'12 {self.deleted}\n__PART_STATUS_0\n',
                f'/bin/rm {self.deleted}': '',
                f'/bin/ls --numeric-stat {self.deleted}': (f'{self.deleted}: {missing}\n__PART_STATUS_1\n' if missing
                                                          else f'0 0 100644 12 {self.deleted}\n__PART_STATUS_0\n'),
            }

            if editor and guest is self.first:
                replies[f'/bin/mkdir {self.folder}'] = ''
                replies[f'/bin/chmod 0755 {self.folder}'] = ''
                replies[f'/bin/chmod 0555 {self.folder}'] = ''
                replies[f'/bin/chown 1000:0 {self.grouped}'] = ''
                replies[f'/usr/bin/ln {self.shared} {self.alias}'] = ''
                replies[f'echo sticky-abc > {self.sticky}'] = ''
                replies[f'/bin/chown 1000:1000 {self.sticky}'] = ''
                replies[f'/bin/chmod 1600 {self.sticky}'] = ''
                for file, line in ((self.target, 'control-abc'), (self.linked, 'local-abc'),
                                   (self.locked, 'original-abc'), (self.grouped, 'group-abc'), (self.shared, 'shared-abc')):
                    replies[f'echo {line} > {file}'] = ''
                    replies[f'/bin/chown 1000:1000 {file}'] = ''
                    replies[f'/bin/chmod 0600 {file}'] = ''
                replies[f'/bin/rm {self.linked}'] = ''
                replies[f'/usr/bin/ln -s {self.target} {self.linked}'] = ''
                replies[f'echo source-abc > {self.removed}'] = ''
                replies[f'/bin/chown 1000:1000 {self.removed}'] = ''
                replies[f'/bin/chmod 0600 {self.removed}'] = ''
                replies[f'cat {self.removed}'] = f'cat {self.removed}\nsource-abc\n__PART_STATUS_0\n'
                replies[f'wc -c {self.removed}'] = f'11 {self.removed}\n__PART_STATUS_0\n'
                replies[f'/bin/rm {self.removed}'] = ''
                for target, line in ((self.original, 'base-abc'), (self.protected, 'protected-abc')):
                    replies[f'echo {line} > {target}.new'] = ''
                    replies[f'/bin/chown 1000:1000 {target}.new'] = ''
                    replies[f'/bin/chmod 0600 {target}.new'] = ''
                    replies[f'/usr/bin/rename {target}.new {target}'] = ''
                replies[f'/bin/chown 1000:1000 {self.original}'] = ''
                replies[f'/bin/chmod 0600 {self.original}'] = ''
                replies[f'echo interrupted-abc > {self.leftover}'] = ''
                replies[f'echo notes-abc > {self.sibling}'] = ''
                replies[f'/bin/chown 1000:1000 {self.sibling}'] = ''
                replies[f'/bin/chmod 0640 {self.sibling}'] = ''
                replies[f'/bin/ls --inode-stat {path}'] = f'{self.seed_inode} 1 {path}\n__PART_STATUS_0\n'
                replies[f'echo protected-abc > {self.protected}'] = ''
                replies[f'/bin/chown 1000:1000 {self.protected}'] = ''
                replies[f'/bin/chmod 0644 {self.protected}'] = ''
                replies[f'/bin/chmod 0600 {self.protected}'] = ''

            def respond(command, guest=guest, replies=replies, **kw):
                if command in replies:
                    return replies[command]
                # Reads (including retries) see the same version until Ctrl+S.
                saved = guest.key.call_args_list.count(call('ctrl', 's'))
                if command == f'/usr/bin/readlink {self.linked}':
                    dest = self.link_after_reboot if guest is self.reboot else (
                        self.link_after_save if saved == 5 else self.target)
                    if dest is None:
                        raise RuntimeError('readlink: not a symbolic link')
                    return f'{command}\n{dest}\n__PART_STATUS_0\n'
                if command == f'/bin/ls --numeric-stat {self.removed}':
                    if guest is not self.first:
                        reason = reboot_removed
                    elif call(f'/bin/rm {self.removed}') not in guest.command.call_args_list:
                        return f'1000 1000 100600 11 {self.removed}\n__PART_STATUS_0\n'
                    else:
                        reason = removed_error if saved == 4 else 'No such file or directory'
                    if reason is None:
                        return f'1000 1000 100600 23 {self.removed}\n__PART_STATUS_0\n'
                    return f'{self.removed}: {reason}\n__PART_STATUS_1\n'
                data, meta = 'desktop-abc\n' + extra, first_meta
                if guest is self.third:
                    if editor:
                        data, meta = shortened, short_meta
                    if third_text is not None:
                        data = third_text
                if guest is self.first and saved:
                    data, meta = replacement, replacement_meta
                elif guest is self.reboot and editor:
                    data, meta = [(restored, reboot_meta), (edited, f'1000 1000 100600 {len(self.appended.encode())}'),
                                  (shortened, short_meta)][saved]
                file = command.split()[-1]
                self.assertIn(file, (path, self.linked, *self.controls))
                if file == self.linked:
                    self.assertNotIn(call(f'/bin/rm {file}'), guest.command.call_args_list)
                    data, meta = 'local-abc\n', '1000 1000 100600 10'
                if file in self.controls:
                    mode = '100600'
                    gid = 1000
                    if file == self.leftover:
                        self.assertTrue(editor)
                        data = reboot_leftover if guest is self.reboot else self.interrupted
                    elif file == self.sibling:
                        if command.startswith('/bin/ls --inode-stat '):
                            ino = self.notes_reboot_inode if guest is self.reboot else 75
                            return f'{ino} 1 {file}\n__PART_STATUS_0\n'
                        mode = '100640'
                        data = self.notes_after_save if guest is self.first and saved else self.notes
                    elif file == self.original:
                        commands = guest.command.call_args_list
                        if guest is not self.first:
                            data = after_reboot
                        elif saved == 3:
                            data = after_rename
                        elif (commands.count(call(f'echo base-abc > {file}')) == 2 or
                              call(f'echo external-abc > {file}') not in commands):
                            data = self.base
                        else:
                            data = after_save if saved == 2 else self.external
                    elif file == self.protected:
                        data = self.protected_text
                        if guest is not self.first:
                            mode = reboot_mode
                        elif call(f'/bin/chmod 0600 {file}') not in guest.command.call_args_list:
                            mode = '100644'
                        elif 'destination permissions changed' in guest.wait.call_args.args[0]:
                            data, mode = after_confirm, confirmed_mode
                        elif 'destination replaced' in guest.wait.call_args.args[0]:
                            data = after_replace
                    elif file == self.rescued:
                        data = rescue_reboot if guest is self.reboot else rescue_first
                    elif file == self.target:
                        data = self.target_after_reboot if guest is self.reboot else (
                            self.target_after_save if saved == 5 else self.target_text)
                    elif file == self.salvaged:
                        data = self.salvage_after_reboot if guest is self.reboot else self.salvage_text
                    elif file == self.locked:
                        data = self.locked_after_save if saved == 6 else self.locked_text
                    elif file == self.draft:
                        data = self.draft_after_reboot if guest is self.reboot else self.draft_text
                    elif file == self.grouped:
                        data = self.group_text
                        if guest is not self.first:
                            data, gid = self.group_after_reboot, self.reboot_gid
                        elif call(f'/bin/chown 1000:0 {file}') in guest.command.call_args_list:
                            gid = self.changed_gid
                    elif file == self.private:
                        data = self.private_after_reboot if guest is self.reboot else self.private_first
                        gid = self.private_gid
                    elif file in self.identities:
                        if command.startswith('/bin/ls --inode-stat '):
                            ino, links = self.identities[file]
                            return f'{command}\n{ino} {links} {file}\n__PART_STATUS_0\n'
                        if file == self.sticky:
                            data = self.sticky_text
                            mode = self.sticky_reboot_mode if guest is self.reboot else self.sticky_mode
                        elif file == self.plain:
                            data = self.plain_text
                            if guest is self.reboot:
                                data, mode = self.plain_after_reboot, self.plain_reboot_mode
                        else:
                            data = self.separate_text if file == self.separate else self.shared_text
                    else:
                        data = recovered_text if guest is self.reboot else first_copy
                    meta = f'1000 {gid} {mode} {len(data)}'
                size = len(data.encode()) + (size_error if file == path and guest is self.first and not saved else 0)
                return {
                    f'/bin/ls --numeric-stat {file}': f'{command}\n{meta} {file}\n__PART_STATUS_0\n',
                    f'cat {file}': f'{command}\n{data}__PART_STATUS_0\n',
                    f'wc -c {file}': f'{size} {file}\n__PART_STATUS_0\n',
                }[command]

            guest.command.side_effect = respond
        installer.boot_installed_desktop(self.build, self.image, 'guid', 'code', self.template,
                                         spare=spare, editor=editor)
        self.assertEqual(self.launch.call_count, 3)
        for index, invocation in enumerate(self.launch.call_args_list):
            args = invocation.args[0]
            self.assertFalse(any('cdrom' in arg or '.iso' in arg for arg in args))
            attached = spare and index == 0
            self.assertEqual([arg for arg in args if arg.startswith('ide-hd,drive=spare,')],
                             ['ide-hd,drive=spare,bus=ide.0'] if attached else [])
            self.assertEqual(any(f'file={self.neighbor},' in arg for arg in args), bool(attached))
            system, = (arg for arg in args if 'drive=system,' in arg)
            self.assertIn(f'bus=ide.{1 if attached else 0},', system)
            self.assertEqual(json.loads(args[args.index('-blockdev') + 1])['file']['filename'], str(self.image))
        for guest in (self.first, self.reboot, self.third):
            guest.command.assert_has_calls([call('mount'), call('cat /proc/cmdline')])
            guest.login.assert_called_once()
            guest.logout.assert_called_once()
            guest.poweroff.assert_called_once()
        self.third.command.assert_any_call(f'cat {path}')
        self.third.launch.assert_not_called()
        if editor:
            self.assertEqual(self.inspections.call_count, 3)
            self.check_offline_copy(third=True)
            self.assertEqual(self.listing.call_count, 4)
            leftover_reads = [call.command(f'{cmd} {self.leftover}') for cmd in ('wc -c', 'cat', 'wc -c')]
            self.first.assert_has_calls([call.command(f'echo interrupted-abc > {self.leftover}'), *leftover_reads,
                                         call.command('/bin/sync'), call.launch('szpontedit'), call.key('meta_l'),
                                         call.type('szpontedit'), call.key('ret'),
                                         call.wait(r'\[SzpontEdit\] Editor ready\n', ANY, timeout=20),
                                         call.type('desktop-abc')])
            checks = [call.command(f'{cmd} {self.deleted}') for cmd in ('wc -c', 'cat', 'wc -c')]
            self.first.assert_has_calls([
                call.wait(r'\[SzpontEdit\] Awaiting replacement confirmation\n', ANY, timeout=10),
                call.command(f'echo desktop-abc > {self.deleted}'), *checks, call.key('tab'), call.key('ret'),
                call.wait(r'\[SzpontEdit\] Save rejected: destination changed\n', ANY, timeout=10), *checks,
                call.command(f'echo protected-abc > {self.protected}')])
            protected_checks = [call.command(f'{cmd} {self.protected}') for cmd in ('wc -c', 'cat', 'wc -c', '/bin/ls --numeric-stat')]
            self.first.assert_has_calls([call.command(f'/bin/chmod 0644 {self.protected}'), *protected_checks,
                                         call.key('ctrl', 'shift', 's')])
            self.first.assert_has_calls([
                call.wait(r'\[SzpontEdit\] Awaiting replacement confirmation\n', ANY, timeout=10),
                call.command(f'/bin/chmod 0600 {self.protected}'), *protected_checks, call.key('tab'), call.key('ret'),
                call.wait(r'\[SzpontEdit\] Save rejected: destination permissions changed\n', ANY, timeout=10),
                *protected_checks,
                call.key('ctrl', 'shift', 's')])
            self.first.assert_has_calls([
                call.wait(r'\[SzpontEdit\] Awaiting replacement confirmation\n', ANY, timeout=10),
                call.command(f'echo protected-abc > {self.protected}.new'),
                call.command(f'/bin/chown 1000:1000 {self.protected}.new'),
                call.command(f'/bin/chmod 0600 {self.protected}.new'),
                call.command(f'/usr/bin/rename {self.protected}.new {self.protected}'),
                *protected_checks, call.key('tab'), call.key('ret'),
                call.wait(r'\[SzpontEdit\] Save rejected: destination replaced\n', ANY, timeout=10),
                *protected_checks, call.key('ctrl', 'shift', 's')])
            self.first.command.assert_has_calls([call('/bin/sync'), call(f'/bin/rm {self.deleted}')])
            self.reboot.command.assert_any_call(f'/bin/ls --numeric-stat {self.deleted}', status=1)
            absent = call.command(f'/bin/ls --numeric-stat {self.removed}', status=1)
            self.first.assert_has_calls([
                call.key('ctrl', 'o'), call.wait(ANY, ANY, timeout=20), call.key('ctrl', 'a'),
                call.type(self.removed), call.key('ret'), call.wait(r'\[SzpontEdit\] Document opened\n', ANY, timeout=10),
                call.key('ctrl', 'end'), call.type('unsaved-abc'), call.key('ret'),
                call.command(f'/bin/rm {self.removed}'), absent, call.key('ctrl', 's'),
                call.wait(r'\[SzpontEdit\] Save rejected: file deleted on disk\n', ANY, timeout=10), absent,
                call.key('ctrl', 'shift', 's'), call.wait(ANY, ANY, timeout=20), call.key('ctrl', 'a'),
                call.type(self.rescued), call.key('ret'),
                *(call.command(f'{cmd} {self.rescued}', status=(0, 1), timeout=ANY) for cmd in ('wc -c', 'cat', 'wc -c')),
                call.command(f'/bin/ls --numeric-stat {self.rescued}'), absent])
            self.assertEqual(self.first.command.call_args_list.count(call(f'/bin/rm {self.removed}')), 1)
            self.reboot.assert_has_calls([absent])
            readlink = call.command(f'/usr/bin/readlink {self.linked}')
            link_checks = [readlink, *(call.command(f'{cmd} {self.target}')
                                       for cmd in ('/bin/ls --numeric-stat', 'wc -c', 'cat', 'wc -c'))]
            self.first.assert_has_calls([
                call.type(self.linked), call.key('ret'), call.wait(r'\[SzpontEdit\] Document opened\n', ANY, timeout=10),
                call.key('ctrl', 'end'), call.type('pending-abc'), call.key('ret'),
                call.command(f'/bin/rm {self.linked}'), call.command(f'/usr/bin/ln -s {self.target} {self.linked}'),
                *link_checks, call.key('ctrl', 's'),
                call.wait(r'\[SzpontEdit\] Save rejected: file unavailable on disk\n', ANY, timeout=10), *link_checks,
                call.key('ctrl', 'shift', 's'), call.wait(ANY, ANY, timeout=20), call.key('ctrl', 'a'),
                call.type(self.salvaged), call.key('ret'),
                *(call.command(f'{cmd} {self.salvaged}', status=(0, 1), timeout=ANY) for cmd in ('wc -c', 'cat', 'wc -c')),
                call.command(f'/bin/ls --numeric-stat {self.salvaged}'), *link_checks])
            source_checks = [call.command(f'{cmd} {self.locked}') for cmd in ('wc -c', 'cat', 'wc -c', '/bin/ls --numeric-stat')]
            self.first.assert_has_calls([
                call.type(self.locked), call.key('ret'), call.wait(r'\[SzpontEdit\] Document opened\n', ANY, timeout=10),
                call.key('ctrl', 'end'), call.type('draft-abc'), call.key('ret'),
                call.command(f'/bin/chmod 0555 {self.folder}'), call.key('ctrl', 's'),
                call.wait(r'\[SzpontEdit\] Save rejected: temporary file permission denied\n', ANY, timeout=10),
                *source_checks, call.key('ctrl', 'shift', 's'), call.wait(ANY, ANY, timeout=20), call.key('ctrl', 'a'),
                call.type(self.draft), call.key('ret'),
                *(call.command(f'{cmd} {self.draft}', status=(0, 1), timeout=ANY) for cmd in ('wc -c', 'cat', 'wc -c')),
                call.command(f'/bin/ls --numeric-stat {self.draft}'), *source_checks])
            group_checks = [call.command(f'{cmd} {self.grouped}') for cmd in ('wc -c', 'cat', 'wc -c', '/bin/ls --numeric-stat')]
            self.first.assert_has_calls([
                call.type(self.grouped), call.key('ret'), call.wait(r'\[SzpontEdit\] Document opened\n', ANY, timeout=10),
                call.key('ctrl', 'end'), call.type('private-abc'), call.key('ret'),
                call.command(f'/bin/chown 1000:0 {self.grouped}'), *group_checks, call.key('ctrl', 's'),
                call.wait(r'\[SzpontEdit\] Save rejected: file ownership changed on disk\n', ANY, timeout=10),
                *group_checks, call.key('ctrl', 'shift', 's'), call.wait(ANY, ANY, timeout=20), call.key('ctrl', 'a'),
                call.type(self.private), call.key('ret'),
                *(call.command(f'{cmd} {self.private}', status=(0, 1), timeout=ANY) for cmd in ('wc -c', 'cat', 'wc -c')),
                call.command(f'/bin/ls --numeric-stat {self.private}'), *group_checks])
            self.assertIn('PASS UEFI desktop without ISO: reboot', self.output.getvalue())
            self.first.assert_has_calls([call.type('extra-abc'), call.key('ret'),
                                         call.command(f'/usr/bin/ln {self.shared} {self.alias}'),
                                         call.command(f'/bin/ls --inode-stat {self.shared}')])
            self.assertEqual(self.first.type.call_args_list, [call('szpontedit'), call('desktop-abc'), call(path), call('replace-abc'),
                                                             call(self.original), call('edit-abc'), call(self.deleted),
                                                             call(self.protected), call(self.protected), call(self.recovered),
                                                             call(self.removed), call('unsaved-abc'), call(self.rescued),
                                                             call(self.linked), call('pending-abc'), call(self.salvaged),
                                                             call(self.locked), call('draft-abc'), call(self.draft),
                                                             call(self.grouped), call('private-abc'), call(self.private),
                                                             call(self.shared), call('extra-abc'), call(self.separate),
                                                             call(self.sticky), call('added-abc'), call(self.plain)])
            self.first.assert_has_calls([
                call.command(f'echo sticky-abc > {self.sticky}'), call.command(f'/bin/chown 1000:1000 {self.sticky}'),
                call.command(f'/bin/chmod 1600 {self.sticky}'),
                *(call.command(f'{cmd} {self.sticky}') for cmd in
                  ('wc -c', 'cat', 'wc -c', '/bin/ls --numeric-stat', '/bin/ls --inode-stat')),
                call.key('ctrl', 'o')])
            self.first.assert_has_calls([
                call.type('added-abc'), call.key('ret'), call.key('ctrl', 's'),
                call.wait(r'\[SzpontEdit\] Save rejected: file has special permission bits\n', ANY, timeout=10),
                *(call.command(f'{cmd} {self.sticky}') for cmd in
                  ('/bin/ls --inode-stat', '/bin/ls --numeric-stat', 'wc -c', 'cat', 'wc -c')),
                call.key('ctrl', 'shift', 's')])
            metadata = call.command(f'/bin/ls --numeric-stat {path}')
            reads = [call.command(f'{cmd} {path}', status=(0, 1), timeout=ANY) for cmd in ('wc -c', 'cat', 'wc -c')]
            double = [call.key('ctrl', key) for key in ('a', 'c', 'end', 'v')]
            notes_reads = [call.command(f'{cmd} {self.sibling}') for cmd in ('wc -c', 'cat', 'wc -c')]
            notes_meta = call.command(f'/bin/ls --numeric-stat {self.sibling}')
            notes_inode = call.command(f'/bin/ls --inode-stat {self.sibling}')
            self.first.assert_has_calls([call.key('ret'), *reads, metadata,
                                         call.command(f'echo notes-abc > {self.sibling}'),
                                         call.command(f'/bin/chown 1000:1000 {self.sibling}'),
                                         call.command(f'/bin/chmod 0640 {self.sibling}'),
                                         *notes_reads, notes_meta, notes_inode, call.command(f'/bin/ls --inode-stat {path}'),
                                         *double * 9, call.key('ctrl', 'end'),
                                         call.type('replace-abc'), call.key('ret'), call.key('ctrl', 's'),
                                         *reads, metadata, notes_inode, notes_meta, *notes_reads, call.capture('first-szpontedit')])
            original_reads = [call.command(f'{cmd} {self.original}') for cmd in ('wc -c', 'cat', 'wc -c')]
            original_checks = [*original_reads, call.command(f'/bin/ls --numeric-stat {self.original}')]
            self.first.assert_has_calls([call.command(f'echo external-abc > {self.original}'), *original_reads,
                                         call.key('ctrl', 's'),
                                         call.wait(r'\[SzpontEdit\] Save rejected: file changed on disk\n', ANY, timeout=10),
                                         *original_reads, call.command(f'echo base-abc > {self.original}'), *original_checks,
                                         call.command(f'echo base-abc > {self.original}.new'),
                                         call.command(f'/bin/chown 1000:1000 {self.original}.new'),
                                         call.command(f'/bin/chmod 0600 {self.original}.new'),
                                         call.command(f'/usr/bin/rename {self.original}.new {self.original}'),
                                         *original_checks, call.key('ctrl', 's'),
                                         call.wait(r'\[SzpontEdit\] Save rejected: file replaced on disk\n', ANY, timeout=10),
                                         *original_checks, call.command(f'echo pending > {self.deleted}'),
                                         call.key('ctrl', 'shift', 's')])
            self.reboot.assert_has_calls([readlink, metadata, call.command(f'wc -c {path}'), call.command(f'cat {path}'), call.command(f'wc -c {path}'),
                                          *leftover_reads, notes_inode, notes_meta, *notes_reads,
                                          *(call.command(f'{cmd} {file}')
                                                             for file in (self.original, self.protected, self.recovered, self.rescued,
                                                                          self.target, self.salvaged, self.locked, self.draft,
                                                                          self.grouped, self.private)
                                                             for cmd in ('/bin/ls --numeric-stat', 'wc -c', 'cat', 'wc -c')),
                                          *(call.command(f'{cmd} {file}') for file in self.identities
                                            for cmd in ('/bin/ls --inode-stat', '/bin/ls --numeric-stat', 'wc -c', 'cat', 'wc -c')),
                                          call.launch('szpontedit'), call.key('meta_l'), call.type('szpontedit'), call.key('ret'),
                                          call.wait(r'\[SzpontEdit\] Editor ready\n', ANY, timeout=20), call.key('ctrl', 'o'),
                                          call.wait(ANY, ANY, timeout=20),
                                          call.key('ctrl', 'a'), call.type(path), call.key('ret'),
                                          call.wait(r'\[SzpontEdit\] Document opened\n', ANY, timeout=10),
                                          call.key('ctrl', 'end'), call.type('reboot-abc'), call.key('ret'),
                                          call.key('ctrl', 's'), *reads, metadata, call.capture('reboot-szpontedit'),
                                          call.key('ctrl', 'a'), call.type('short-abc'), call.key('ret'),
                                          call.key('ctrl', 's'), *reads, metadata, call.key('alt', 'f4')])
            self.assertEqual(self.reboot.type.call_args_list, [call('szpontedit'), call(path), call('reboot-abc'), call('short-abc')])
        else:
            self.assertEqual(self.offline.mock_calls, [call.parts(self.image)])
            self.first.key.assert_not_called()
            self.reboot.key.assert_not_called()
            self.first.command.assert_has_calls([call(f'echo desktop-abc > {path}'), call('/bin/sync')])
            self.reboot.launch.assert_not_called()
            self.reboot.command.assert_has_calls([call(f'wc -c {path}'), call(f'cat {path}'), call(f'wc -c {path}')])

    def check_offline_copy(self, *, dirty=False, fsck_failed=False, third=False):
        self.assertEqual(self.launch.call_count, 3 if third else 2)
        self.assertEqual(self.extract.call_args_list, [call(self.image, dict(start=1, end=3), ANY)] * (2 if third else 1))
        roots = [invocation.args[2] for invocation in self.extract.call_args_list]
        self.assertEqual(len(set(roots)), len(roots))
        expected = [call.parts(self.image)]
        for root in roots:
            self.assertFalse(root.parent.exists())
            expected.extend(self.offline_checks(root, dirty, fsck_failed))
        self.assertEqual(self.offline.mock_calls, expected)
        self.assertEqual(self.image.read_bytes(), b'X' * 512 + self.root_bytes + bytes(512))
        self.assertEqual((self.build / 'root.img').read_bytes(), b'old')

    def offline_checks(self, root, dirty, fsck_failed):
        path = '/home/szpont/desktop-check.txt'
        expected = [call.parts(self.image), call.extract(self.image, ANY, root), call.ext2(root)]
        if not dirty:
            expected.append(call.fsck((uefi_tools.executable('e2fsck'), '-fn', root), check=True, timeout=disk_test.EXT2_CHECK_TIMEOUT))
            if not fsck_failed:
                expected.append(call.stat(root, path))
                if self.data.called:
                    expected.append(call.data(root, path, len(self.final.encode())))
                if self.listing.called:
                    for file, text in self.controls.items():
                        expected.extend([call.stat(root, file), call.data(root, file, len(text))])
                    expected.append(call.stat(root, self.linked))
                    expected.append(call.listing(root, 'ls -p', Path('/home/szpont'), installer.OFFLINE_LIST_LIMIT, 30))
                    if self.listing.call_count > 1:
                        expected.append(call.listing(root, 'ls -p', Path(self.folder), installer.OFFLINE_LIST_LIMIT, 30))
        return expected

    def test_editor_reopens_document(self):
        def read(root, path, size):
            self.assertEqual(root.read_bytes(), self.root_bytes)
            return self.control_contents(root, path, size)

        self.data.side_effect = read
        self.exercise(edited=self.appended)
        self.assertEqual(self.sleep.call_args_list, [call(.8), *[call(.65)] * 19, call(.8), call(.65), call(.65), call(.8)])

    def test_special_bit_missing_before_open(self):
        self.sticky_mode = '100600'
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: ' + self.sticky + ': mode expected 101600, got 100600'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call(self.sticky), self.first.type.call_args_list)

    def test_special_bit_lost_after_reboot(self):
        self.sticky_reboot_mode = '100600'
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: ' + self.sticky + ': mode expected 101600, got 100600'):
            self.exercise(edited=self.appended)

    def test_special_bit_inherited_after_reboot(self):
        self.plain_reboot_mode = '101600'
        with self.assertRaisesRegex(RuntimeError, self.plain + ': mode expected 100600, got 101600'):
            self.exercise(edited=self.appended)

    def test_special_recovery_lost_edit_after_reboot(self):
        self.plain_after_reboot = self.plain_text.replace('added', 'stale')
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.plain):
            self.exercise(edited=self.appended)

    def test_special_bit_lost_offline(self):
        ino, kind, _, *rest = self.control_stats[self.sticky]
        self.control_stats[self.sticky] = (ino, kind, 0o600, *rest)
        with self.assertRaisesRegex(RuntimeError, self.sticky + ': mode expected 1600, got 0600'):
            self.exercise(edited=self.appended)

    def test_hardlink_missing_rejection(self):
        def wait(pattern, *args, **kwargs):
            if 'file has multiple hard links' in pattern:
                raise TimeoutError('no hard link rejection')

        self.first.wait.side_effect = wait
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: no hard link rejection'):
            self.exercise(edited=self.appended)
        self.first.key.assert_called_with('ctrl', 's')
        self.assertNotIn(call(self.separate), self.first.type.call_args_list)

    def test_hardlink_split_before_save(self):
        self.identities[self.alias] = (72, 2)
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: ' + self.alias + ': inode expected 70, got 72'):
            self.exercise(edited=self.appended)
        self.first.key.assert_called_with('ret')

    def test_hardlink_copy_reuses_original(self):
        self.identities[self.separate] = (70, 1)
        with self.assertRaisesRegex(RuntimeError, self.separate + ': recovery reused shared inode'):
            self.exercise(edited=self.appended)

    def test_hardlink_split_first_shutdown(self):
        self.first_stats[self.alias] = (72, *self.first_stats[self.alias][1:])
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: ' + self.alias + ': inode expected 70, got 72'):
            self.exercise(edited=self.appended)
        self.launch.assert_called_once()

    def test_hardlink_split_after_reboot_identical_bytes_and_counts(self):
        self.control_stats[self.shared] = (72, *self.control_stats[self.shared][1:])
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: ' + self.shared + ': inode expected 70, got 72'):
            self.exercise(edited=self.appended)
        self.reboot.poweroff.assert_called_once()

    def test_hardlink_wrong_count_after_reboot(self):
        *meta, text = self.control_stats[self.alias]
        self.control_stats[self.alias] = (*meta, text.replace('Links: 2', 'Links: 1'))
        with self.assertRaisesRegex(RuntimeError, self.alias + ': links expected 2'):
            self.exercise(edited=self.appended)

    def test_hardlink_recovery_lost_edit(self):
        self.controls[self.separate] = self.separate_text.replace('extra', 'stale')
        with self.assertRaisesRegex(RuntimeError, self.separate + ': content changed'):
            self.exercise(edited=self.appended)

    def test_ownership_conflict_no_rejection(self):
        def wait(pattern, *args, **kwargs):
            if 'file ownership changed on disk' in pattern:
                raise TimeoutError('no ownership rejection')

        self.first.wait.side_effect = wait
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: no ownership rejection'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call(self.private), self.first.type.call_args_list)

    def test_ownership_change_ignored(self):
        self.changed_gid = 1000
        with self.assertRaisesRegex(RuntimeError, self.grouped + ': gid expected 0, got 1000'):
            self.exercise(edited=self.appended)

    def test_ownership_copy_inherited_external_group(self):
        self.private_gid = 0
        with self.assertRaisesRegex(RuntimeError, self.private + ': gid expected 1000, got 0'):
            self.exercise(edited=self.appended)

    def test_ownership_copy_lost_edit(self):
        self.private_first = self.group_text
        with self.assertRaisesRegex(RuntimeError, 'SzpontEdit save timeout after 10s: ' + self.private):
            self.exercise(edited=self.appended)

    def test_ownership_group_lost_on_reboot(self):
        self.reboot_gid = 1000
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: ' + self.grouped + ': gid expected 0'):
            self.exercise(edited=self.appended)

    def test_ownership_original_corrupted_on_reboot(self):
        self.group_after_reboot = 'wrong-abc\n'
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.grouped):
            self.exercise(edited=self.appended)

    def test_ownership_copy_corrupted_on_reboot(self):
        self.private_after_reboot = self.private_text.replace('private', 'changed')
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.private):
            self.exercise(edited=self.appended)

    def test_ownership_wrong_group_offline(self):
        ino, kind, mode, uid, _, text = self.control_stats[self.grouped]
        self.control_stats[self.grouped] = (ino, kind, mode, uid, 1000, text)
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: ' + self.grouped + ': gid expected 0'):
            self.exercise(edited=self.appended)

    def test_ownership_copy_corrupted_offline(self):
        self.controls[self.private] = self.private_text.replace('private', 'changed')
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: ' + self.private + ': content changed'):
            self.exercise(edited=self.appended)

    def test_denied_save_changed_original(self):
        self.locked_after_save = 'modified-abc\n'
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.locked):
            self.exercise(edited=self.appended)

    def test_denied_save_copy_corrupted_on_reboot(self):
        self.draft_after_reboot = self.draft_text.replace('draft', 'wrong')
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.draft):
            self.exercise(edited=self.appended)

    def test_denied_save_left_temporary_file(self):
        self.locked_rows += b'/62/100600/1000/1000/.szpontedit-123456/0/\n'
        self.offline_failure(r'debugfs ls /home/szpont/locked: unexpected SzpontEdit temporary entry: \.szpontedit-123456')

    def test_save_followed_symlink(self):
        self.target_after_save = self.salvage_text
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: ' + self.target + ': size expected'):
            self.exercise(edited=self.appended)

    def test_save_replaced_symlink(self):
        self.link_after_save = None
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: readlink: not a symbolic link'):
            self.exercise(edited=self.appended)

    def test_symlink_redirected_on_reboot(self):
        self.link_after_reboot = self.salvaged
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: ' + self.linked + ': expected symlink target'):
            self.exercise(edited=self.appended)

    def test_symlink_target_modified_on_reboot(self):
        self.target_after_reboot = 'changed-abc\n'
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.target):
            self.exercise(edited=self.appended)

    def test_symlink_copy_corrupted_on_reboot(self):
        self.salvage_after_reboot = self.salvage_text.replace('pending', 'changed')
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.salvaged):
            self.exercise(edited=self.appended)

    def test_offline_symlink_replaced_by_regular_file(self):
        self.control_stats[self.linked] = self.control_stats[self.target]
        with self.assertRaisesRegex(RuntimeError, self.linked + ': type expected symlink, got regular'):
            self.exercise(edited=self.appended)

    def test_offline_symlink_wrong_destination(self):
        *meta, text = self.control_stats[self.linked]
        self.control_stats[self.linked] = (*meta, text.replace('target.txt', 'decoy1.txt'))
        with self.assertRaisesRegex(RuntimeError, self.linked + ': expected symlink target'):
            self.exercise(edited=self.appended)

    def test_offline_symlink_missing_from_directory(self):
        self.home = b''.join(row for row in self.home.splitlines(keepends=True) if b'/linked.txt/' not in row)
        self.offline_failure(r'debugfs ls /home/szpont: incomplete listing: missing linked\.txt')

    def test_deleted_document_recreated_by_save(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: cannot confirm deletion of ' + self.removed):
            self.exercise(edited=self.appended, removed_error=None)

    def test_deleted_document_lookup_failed(self):
        with self.assertRaisesRegex(RuntimeError, 'cannot confirm deletion of ' + self.removed):
            self.exercise(edited=self.appended, removed_error='Input/output error')

    def test_deleted_document_lost_edits(self):
        with self.assertRaisesRegex(RuntimeError, 'save timeout .*rescued.txt'):
            self.exercise(edited=self.appended, rescue_first='source-abc\n')

    def test_deleted_document_reappeared_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: cannot confirm deletion of ' + self.removed):
            self.exercise(edited=self.appended, reboot_removed=None)

    def test_deleted_document_corrupt_copy_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.rescued):
            self.exercise(edited=self.appended, rescue_reboot=self.rescue_text.replace('unsaved', 'changed'))

    def test_deleted_document_reappeared_offline(self):
        self.home += b'/70/100600/1000/1000/removed.txt/11/\n'
        self.offline_failure('deleted entry reappeared')

    def test_deleted_document_copy_mode_offline(self):
        ino, kind, _, *rest = self.control_stats[self.rescued]
        self.control_stats[self.rescued] = (ino, kind, 0o644, *rest)
        with self.assertRaisesRegex(RuntimeError, self.rescued + ': mode expected 0600, got 0644'):
            self.exercise(edited=self.appended)

    def test_inode_conflict_overwrote_document(self):
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.original):
            self.exercise(edited=self.appended, after_rename=self.buffer)

    def test_inode_conflict_no_rejection(self):
        def wait(pattern, *args, **kwargs):
            if 'file replaced on disk' in pattern:
                raise TimeoutError('no inode rejection')

        self.first.wait.side_effect = wait
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: no inode rejection'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call(self.recovered), self.first.type.call_args_list)

    def test_inode_conflict_overwrote_save_as_target(self):
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: ' + self.protected):
            self.exercise(edited=self.appended, after_replace=self.buffer)

    def test_inode_conflict_lost_unsaved_buffer(self):
        with self.assertRaisesRegex(RuntimeError, 'save timeout .*recovered.txt'):
            self.exercise(edited=self.appended, first_copy=self.base)

    def test_second_save_still_has_first_version(self):
        with self.assertRaisesRegex(RuntimeError, 'save timeout .*short-abc'):
            self.exercise(edited=self.appended, shortened=self.appended)

    def test_permission_conflict_overwrote_target(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: incorrect desktop marker: ' + self.protected):
            self.exercise(edited=self.appended, after_confirm=self.buffer)

    def test_permission_conflict_restored_old_mode(self):
        with self.assertRaisesRegex(RuntimeError, self.protected + ': mode expected 100600, got 100644'):
            self.exercise(edited=self.appended, confirmed_mode='100644')

    def test_permission_conflict_no_rejection(self):
        def wait(pattern, *args, **kwargs):
            if 'destination permissions changed' in pattern:
                raise TimeoutError('no permission rejection')

        self.first.wait.side_effect = wait
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: no permission rejection'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call(self.recovered), self.first.type.call_args_list)

    def test_permission_conflict_mode_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: .*protected.txt: mode expected 100600, got 100644'):
            self.exercise(edited=self.appended, reboot_mode='100644')

    def test_permission_conflict_mode_offline(self):
        ino, kind, _, *rest = self.control_stats[self.protected]
        self.control_stats[self.protected] = (ino, kind, 0o644, *rest)
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: .*protected.txt: mode expected 0600, got 0644'):
            self.exercise(edited=self.appended)

    def test_editor_overwrote_changed_destination(self):
        self.first.command.side_effect = ['', '', '9 target\n', '\nexternal\n', '9 target\n', '7 target\n']
        with self.assertRaisesRegex(RuntimeError, 'incorrect desktop marker: target'):
            installer.check_replacement_conflict(self.first, 'target', 'external')

    def test_editor_conflict_overwrote_original(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: incorrect desktop marker: ' + self.original):
            self.exercise(edited=self.appended, after_save=self.buffer)
        self.assertNotIn(call(self.recovered), self.first.type.call_args_list)
        self.launch.assert_called_once()

    def test_editor_conflict_no_rejection(self):
        def wait(pattern, *args, **kwargs):
            if 'Save rejected' in pattern:
                raise TimeoutError('no rejection')

        self.first.wait.side_effect = wait
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: no rejection'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call(self.recovered), self.first.type.call_args_list)

    def test_editor_conflict_original_reverted_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.original):
            self.exercise(edited=self.appended, after_reboot='edit-abc\n')

    def test_editor_conflict_copy_corrupted_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.recovered):
            self.exercise(edited=self.appended, recovered_text=self.buffer.replace('edit', 'base'))

    def offline_failure(self, reason, **checks):
        with self.assertRaisesRegex(RuntimeError, rf'UEFI desktop offline: /home/szpont/desktop-check\.txt: {reason}'):
            self.exercise(edited=self.appended)
        self.assertNotIn('PASS UEFI desktop without ISO: reboot', self.output.getvalue())
        self.check_offline_copy(**checks)

    def test_control_must_exist_before_removal(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: incorrect desktop marker'):
            self.exercise(edited='', control='wrong-token')
        self.assertNotIn(call(f'/bin/rm {self.deleted}'), self.first.command.call_args_list)
        self.launch.assert_called_once()

    def test_control_reappeared_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: cannot confirm deletion'):
            self.exercise(edited='', missing=None)
        self.reboot.launch.assert_not_called()

    def test_control_lookup_error(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: cannot confirm deletion'):
            self.exercise(edited='', missing='Input/output error')
        self.reboot.launch.assert_not_called()

    def test_offline_control_reappeared(self):
        self.home += b'/43/100644/0/0/desktop-abc-delete.txt/12/\n'
        self.offline_failure('deleted entry reappeared')

    def test_sibling_must_have_independent_inode(self):
        self.seed_inode = 75
        with self.assertRaisesRegex(RuntimeError, 'notes.txt: shares inode with'):
            self.exercise(edited=self.appended)
        self.assertNotIn(call('ctrl', 's'), self.first.key.call_args_list)

    def test_sibling_overwritten_by_first_save(self):
        self.notes_after_save = 'X' + self.notes[1:]
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: incorrect desktop marker: ' + self.sibling):
            self.exercise(edited=self.appended)
        self.launch.assert_called_once()

    def test_sibling_replaced_on_reboot(self):
        self.notes_reboot_inode = 76
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: .*notes.txt: inode expected 75, got 76'):
            self.exercise(edited=self.appended)
        self.reboot.launch.assert_not_called()

    def test_offline_sibling_missing(self):
        self.home = b''.join(row for row in self.home.splitlines(keepends=True) if b'/notes.txt/' not in row)
        self.offline_failure(r'debugfs ls /home/szpont: incomplete listing: missing notes\.txt')

    def test_offline_sibling_replaced_before_reboot(self):
        self.first_stats[self.sibling] = (76, *self.first_stats[self.sibling][1:])
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: .*notes.txt: inode expected 75, got 76'):
            self.exercise(edited=self.appended)
        self.launch.assert_called_once()

    def test_offline_sibling_overwritten(self):
        self.controls[self.sibling] = 'X' + self.notes[1:]
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: .*notes.txt: content changed'):
            self.exercise(edited=self.appended)

    def test_offline_sibling_truncated(self):
        *meta, text = self.control_stats[self.sibling]
        size = len(self.notes)
        self.control_stats[self.sibling] = (*meta, text.replace(f'Size: {size}', 'Size: 0'))
        with self.assertRaisesRegex(RuntimeError, f'UEFI desktop offline: .*notes.txt: size expected {size}, got 0'):
            self.exercise(edited=self.appended)

    def test_offline_sibling_permissions_changed(self):
        ino, kind, _, *rest = self.control_stats[self.sibling]
        self.control_stats[self.sibling] = (ino, kind, 0o600, *rest)
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop offline: .*notes.txt: mode expected 0640, got 0600'):
            self.exercise(edited=self.appended)

    def test_editor_leftover_overwritten_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.leftover):
            self.exercise(edited=self.appended, reboot_leftover='X' + self.interrupted[1:])
        self.reboot.launch.assert_not_called()

    def test_editor_leftover_extra_bytes_on_reboot(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker: ' + self.leftover):
            self.exercise(edited=self.appended, reboot_leftover=self.interrupted + 'extra\n')
        self.reboot.launch.assert_not_called()

    def test_offline_editor_leftover_missing(self):
        self.home = b''.join(row for row in self.home.splitlines(keepends=True) if b'/.szpontedit-Az_9-0/' not in row)
        self.offline_failure(r'debugfs ls /home/szpont: incomplete listing: missing \.szpontedit-Az_9-0')

    def test_offline_editor_leftover_overwritten(self):
        self.controls[self.leftover] = 'X' + self.interrupted[1:]
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop offline: /home/szpont/\.szpontedit-Az_9-0: content changed'):
            self.exercise(edited=self.appended)

    def test_offline_editor_leftover_truncated(self):
        *meta, text = self.control_stats[self.leftover]
        size = len(self.interrupted)
        self.control_stats[self.leftover] = (*meta, text.replace(f'Size: {size}', f'Size: {size-1}'))
        with self.assertRaisesRegex(RuntimeError, rf'\.szpontedit-Az_9-0: size expected {size}, got {size-1}'):
            self.exercise(edited=self.appended)
        self.data.assert_called_once_with(ANY, '/home/szpont/desktop-check.txt', self.final_size)

    def test_offline_editor_temp_split_across_chunks(self):
        # read_stream delivers one byte per chunk, including the suffix and LF.
        self.home += b'/43/100600/1000/1000/.szpontedit-0_a-Z9/0/\n'
        self.offline_failure(r'debugfs ls /home/szpont: unexpected SzpontEdit temporary entry: \.szpontedit-0_a-Z9')
        self.listing.assert_called_once()

    def test_shared_state_multiple_controls(self):
        document = installer.DesktopFile('/home/szpont/desktop-check.txt', self.final,
                                         installer.DesktopMetadata(1000, 1000, 0o600))
        control = installer.DesktopFile('/home/szpont/extra', 'ż\n', installer.DesktopMetadata(12, 34, 0o640))
        state = installer.DesktopState(document, controls=(control,), absent=(
            installer.AbsentEntry(self.deleted), installer.AbsentEntry('/home/szpont/old'),
            installer.AbsentEntry('/tmp/extra')))
        self.reboot.command.side_effect = [
            *(f'{entry.path}: No such file or directory\n' for entry in state.absent),
            f'1000 1000 100600 {document.size} {document.path}', f'{document.size} {document.path}',
            f'\n{self.final}', f'{document.size} {document.path}',
            f'12 34 100640 3 {control.path}', f'3 {control.path}', '\nż\n', f'3 {control.path}',
        ]
        self.assertIs(installer.verify_reboot_session(self.reboot, state, editor=False), state)
        self.reboot.command.assert_has_calls([
            *(call(f'/bin/ls --numeric-stat {entry.path}', status=1) for entry in state.absent),
            *(call(f'{cmd} {file.path}') for file in state.files for cmd in ('/bin/ls --numeric-stat', 'wc -c', 'cat', 'wc -c')),
        ])

        self.parts.side_effect = None
        self.parts.return_value = [{}, dict(start=1, end=3)]
        self.stat.side_effect = [self.stat.return_value, (43, 'regular', 0o640, 12, 34, 'User: 12 Group: 34 Size: 3\n')]
        self.data.side_effect = [self.final.encode(), control.text.encode()]
        self.home += b'/43/100640/12/34/extra/3/\n'
        installer.check_offline_desktop(self.image, state)
        self.assertEqual(self.data.call_args_list, [call(ANY, document.path, document.size), call(ANY, control.path, 3)])
        self.assertEqual([args.args[2] for args in self.listing.call_args_list], [Path('/home/szpont'), Path('/tmp')])

    def test_offline_missing_control_in_listing(self):
        state = installer.DesktopState(installer.DesktopFile('/home/szpont/desktop-check.txt', self.final),
                                       controls=(installer.DesktopFile('/home/szpont/extra', 'extra\n'),))
        with self.assertRaisesRegex(RuntimeError, 'incomplete listing: missing extra'):
            installer.check_offline_entries(self.image, state)
        self.listing.assert_called_once()

    def test_offline_empty_listing(self):
        self.home = b''
        self.offline_failure('debugfs ls /home/szpont: incomplete listing')

    def test_offline_partial_listing(self):
        self.home += b'/43/100644/0/0/other/12/'
        self.offline_failure('debugfs ls /home/szpont: incomplete listing: unterminated row')

    def test_offline_invalid_row(self):
        self.home += b'bad entry\n'
        self.offline_failure('debugfs ls /home/szpont: invalid entry')

    def test_offline_dirty_superblock(self):
        self.root_bytes[1024 + 58] = 0
        self.image.write_bytes(b'X' * 512 + self.root_bytes + bytes(512))
        self.offline_failure('unclean volume', dirty=True)

    def test_offline_fsck_error(self):
        self.fsck.side_effect = subprocess.CalledProcessError(4, ['e2fsck', '-fn'])
        self.offline_failure('Command .*e2fsck.*non-zero exit status 4', fsck_failed=True)

    def test_offline_fsck_timeout(self):
        self.fsck.side_effect = subprocess.TimeoutExpired('e2fsck', disk_test.EXT2_CHECK_TIMEOUT)
        self.offline_failure(f'host tool timed out after {disk_test.EXT2_CHECK_TIMEOUT}s: e2fsck -fn', fsck_failed=True)

    def test_offline_missing(self):
        self.stat.side_effect = RuntimeError('missing inode')
        self.offline_failure('missing inode')
        self.data.assert_not_called()

    def invalid_size(self, field, reason):
        *metadata, text = self.stat.return_value
        self.stat.return_value = (*metadata, text.replace(f'Size: {self.final_size}', field))
        self.offline_failure(reason)
        self.data.assert_not_called()
        self.listing.assert_not_called()

    def test_offline_missing_size(self):
        self.invalid_size('', 'missing or invalid inode size')

    def test_offline_malformed_size(self):
        self.invalid_size(f'Size: {self.final_size}x', 'missing or invalid inode size')

    def test_offline_stale_multiblock_size(self):
        old_size = len(self.appended.encode())
        self.invalid_size(f'Size: {old_size}', f'size expected {self.final_size}, got {old_size}')

    def test_offline_huge_size(self):
        self.invalid_size('Size: 8589934592', f'size expected {self.final_size}, got 8589934592')

    def cat_process(self, code, timeout=3):
        def read(root, path, size):
            if path in self.controls:
                return self.control_contents(root, path, size)

            def launch(args, **kwargs):
                self.assertEqual(args, (uefi_tools.executable('debugfs'), '-R', f'cat {path}', root))
                self.child = self.popen([sys.executable, '-c', code], **kwargs)
                return self.child

            with patch.object(subprocess, 'Popen', side_effect=launch):
                return self.reader(root, path, size, timeout=timeout)

        self.data.side_effect = read

    def test_offline_cat_success(self):
        self.cat_process(f'import os; os.write(1, {self.data.return_value!r})')
        self.exercise(edited=self.appended)
        self.assertEqual(self.child.returncode, 0)

    def test_offline_cat_overflow(self):
        self.cat_process(f'import os; os.write(1, {self.data.return_value!r})\nwhile True: os.write(1, b"x" * 65536)')
        self.offline_failure(f'debugfs cat exceeded {self.final_size} bytes')
        self.assertLess(self.child.returncode, 0)

    def test_offline_cat_timeout(self):
        self.cat_process('import time; time.sleep(10)', timeout=0.1)
        self.offline_failure('Command .*debugfs.*timed out')
        self.assertLess(self.child.returncode, 0)

    def test_offline_cat_error(self):
        self.cat_process('raise SystemExit(4)')
        self.offline_failure('Command .*debugfs.*non-zero exit status 4')
        self.assertEqual(self.child.returncode, 4)

    def test_offline_cat_diagnostic(self):
        self.cat_process('import os; os.write(2, b"cat: Input/output error")')
        self.offline_failure('debugfs cat .*Input/output error')

    def test_offline_read_error(self):
        self.data.side_effect = OSError('read failed')
        self.offline_failure('read failed')

    def test_offline_first_version(self):
        self.data.return_value = b'desktop-abc\n'
        self.offline_failure('content changed')

    def test_offline_extra_bytes(self):
        self.data.return_value += b'\x00'
        self.offline_failure('extra data')

    def test_offline_wrong_line_ending(self):
        self.data.return_value = self.final[:-1].encode() + b'\r'
        self.offline_failure('content changed')

    def test_offline_stale_tail_same_size(self):
        self.data.return_value = (self.final[:6] + self.replaced[6:self.final_size]).encode()
        self.offline_failure('content changed')

    def test_offline_second_block_corruption(self):
        document = installer.DesktopFile('/home/szpont/desktop-check.txt', self.appended)
        self.stat.return_value = (42, 'regular', 0o600, 1000, 1000, f'User: 1000 Group: 1000 Size: {document.size}\n')
        self.data.return_value = self.corrupt_second_block(self.appended).encode()
        with self.assertRaisesRegex(RuntimeError, 'content changed: .*first differing byte offset=4096'):
            installer.check_offline_file(self.image, document)

    def test_offline_type(self):
        self.stat.return_value = (42, 'symlink', 0o600, 1000, 1000, '')
        self.offline_failure('type expected regular, got symlink')

    def test_offline_mode(self):
        self.stat.return_value = (42, 'regular', 0o644, 1000, 1000, '')
        self.offline_failure('mode expected 0600, got 0644')

    def test_offline_uid(self):
        self.stat.return_value = (42, 'regular', 0o600, 0, 1000, '')
        self.offline_failure('uid expected 1000, got 0')

    def test_offline_gid(self):
        self.stat.return_value = (42, 'regular', 0o600, 1000, 42, '')
        self.offline_failure('gid expected 1000, got 42')

    def simulate_editor_console(self, guest, *, ready=True, opened=True):
        ready_line = b'[SzpontEdit] Editor ready\n'
        opened_line = b'[SzpontEdit] Document opened\n'

        def wait(pattern, after=0, timeout=100):
            machine = guest.machine
            if pattern == installer.LOGIN_READY:
                machine.output.extend(ready_line + opened_line)
                return
            if 'Editor ready' in pattern:
                self.assertEqual(guest.type.call_args_list, [call('szpontedit')])
                machine.output.extend(b'NET: AF_UNIX connect successful!\n[SzpontUI] MIT-SHM dla okna\n')
                reply = ready_line if ready else None
            elif 'Document opened' in pattern:
                reply = opened_line if opened else None
            else:
                return

            def receive(*args):
                self.advance(3 if reply else timeout)
                return ([machine.proc.stdout] if reply else [], [], [])

            with patch('disk_test.select.select', side_effect=receive) as poll, patch('disk_test.os.read', return_value=reply):
                installer.InstalledDesktop.wait(machine, pattern, after, timeout)
                poll.assert_called_once()

        guest.wait.side_effect = wait

    def test_editor_delayed_ready_and_open(self):
        for guest in (self.first, self.reboot):
            self.simulate_editor_console(guest)
        self.exercise(edited=self.appended)

    def check_startup_timeout(self, guest, phase):
        self.simulate_editor_console(guest, ready=False)
        with self.assertRaisesRegex(RuntimeError, f'UEFI desktop {phase}: SzpontEdit startup timeout after 20s'):
            self.exercise(edited=self.appended)
        self.assertEqual(guest.type.call_args_list, [call('szpontedit')])
        self.assertEqual(guest.key.call_args_list, [call('meta_l'), call('ret')])

    def test_editor_first_startup_timeout(self):
        self.check_startup_timeout(self.first, 'first')

    def test_editor_reboot_startup_timeout(self):
        self.check_startup_timeout(self.reboot, 'reboot')

    def test_editor_reboot_open_timeout(self):
        self.simulate_editor_console(self.reboot, opened=False)
        path = '/home/szpont/desktop-check.txt'
        with self.assertRaisesRegex(RuntimeError, f'UEFI desktop reboot: SzpontEdit document open timeout after 10s: {path}'):
            self.exercise(edited=self.appended)
        self.assertEqual(self.reboot.type.call_args_list, [call('szpontedit'), call(path)])
        self.reboot.key.assert_called_with('ret')
        self.assertNotIn(call('ctrl', 'end'), self.reboot.key.call_args_list)

    def test_editor_missing_then_stale(self):
        guest = Mock()
        guest.command.side_effect = lambda *a, **kw: installer.Guest.command(guest, *a, **kw)
        size = '8 file\n__PART_STATUS_0\n'
        guest.until.side_effect = ['wc: missing\n__PART_STATUS_1\n', '4 file\n__PART_STATUS_0\n',
                                   size, 'cat: missing\n__PART_STATUS_1\n',
                                   size, 'cat file\nold\nnew\n__PART_STATUS_0\n', size]
        installer.wait_for_document(guest, installer.DesktopFile('file', 'old\nnew\n'))
        self.assertEqual(self.sleep.call_args_list, [call(.2)] * 3)
        self.assertEqual([c.args[0] for c in guest.command.call_args_list],
                         ['wc -c file'] * 3 + ['cat file', 'wc -c file', 'cat file', 'wc -c file'])

    def test_editor_partial_blocks_only_stream_complete_document(self):
        guest = Mock()
        size = f'{self.replaced_size} file\n'
        guest.command.side_effect = ['4096 file\n', '5120 file\n', '6144 file\n', size,
                                     f'cat file\n{self.replaced}__PART_STATUS_0\n', size]
        installer.wait_for_document(guest, installer.DesktopFile('file', self.replaced))
        self.assertEqual([c.args[0] for c in guest.command.call_args_list],
                         ['wc -c file'] * 4 + ['cat file', 'wc -c file'])

    def test_editor_replaced_during_read(self):
        guest = Mock()
        probe = ['5 file\n', 'cat file\ntext\n__PART_STATUS_0\n']
        guest.command.side_effect = [*probe, '9 file\n', *probe, '5 file\n']
        installer.wait_for_document(guest, installer.DesktopFile('file', 'text\n'))
        self.sleep.assert_called_once_with(.2)
        self.assertEqual([c.args[0] for c in guest.command.call_args_list],
                         ['wc -c file', 'cat file', 'wc -c file'] * 2)

    def test_editor_partial_timeout_bounds_preview(self):
        guest = Mock()
        guest.command.return_value = '4096 file\n'
        with self.assertRaises(TimeoutError) as error:
            installer.wait_for_document(guest, installer.DesktopFile('file', self.replaced), timeout=.5)
        self.assertLess(len(str(error.exception)), 256)
        self.assertIn(f'{self.replaced_size} bytes', str(error.exception))
        self.assertEqual([c.args[0] for c in guest.command.call_args_list], ['wc -c file'] * 3)

    def test_editor_command_budget(self):
        def respond(command, *, status, timeout):
            self.assertAlmostEqual(timeout, 1 - self.now)
            self.advance(.4)
            return 'cat file\ntext\n' if command == 'cat file' else '5 file\n'

        guest = Mock()
        guest.command.side_effect = respond
        with self.assertRaisesRegex(TimeoutError, 'after 1s: file'):
            installer.wait_for_document(guest, installer.DesktopFile('file', 'text\n'), timeout=1)
        self.assertEqual(guest.command.call_count, 3)
        self.assertAlmostEqual(self.now, 1.2)
        self.sleep.assert_not_called()

    def test_editor_console_failure_is_final(self):
        for error in (TimeoutError('serial timeout'), BrokenPipeError(), RuntimeError('QEMU exited'),
                      RuntimeError('boot failed: X11 session ended')):
            with self.subTest(error=error):
                guest = Mock()
                guest.command.side_effect = error
                with self.assertRaises(type(error)) as raised:
                    installer.wait_for_document(guest, installer.DesktopFile('file', 'text\n'))
                self.assertIs(raised.exception, error)
                guest.command.assert_called_once()
                self.sleep.assert_not_called()

    def test_editor_wrong_initial_owner(self):
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop first: /home/szpont/desktop-check\.txt: uid expected 1000, got 0'):
            self.exercise(edited='', first_meta='0 1000 100600 12')
        self.launch.assert_called_once()

    def test_editor_wrong_initial_mode(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: .*mode expected 100600, got 100644'):
            self.exercise(edited='', first_meta='1000 1000 100644 12')
        self.launch.assert_called_once()

    def check_reboot_change(self, meta, mismatch):
        with self.assertRaisesRegex(RuntimeError, rf'UEFI desktop reboot: /home/szpont/desktop-check\.txt: {mismatch}; .*uefi-4cpu-reboot\.log'):
            self.exercise(edited='', reboot_meta=meta)
        self.reboot.launch.assert_not_called()

    def test_editor_changed_uid(self):
        self.check_reboot_change(f'0 1000 100600 {self.replaced_size}', 'uid expected 1000, got 0')

    def test_editor_changed_gid(self):
        self.check_reboot_change(f'1000 42 100600 {self.replaced_size}', 'gid expected 1000, got 42')

    def test_editor_changed_mode(self):
        self.check_reboot_change(f'1000 1000 100660 {self.replaced_size}', 'mode expected 100600, got 100660')

    def test_editor_changed_size(self):
        self.check_reboot_change('1000 1000 100600 12', f'size expected {self.replaced_size}, got 12')

    def test_editor_failed_replacement(self):
        with self.save_timeout('first'):
            self.exercise(edited=self.appended, replacement='desktop-abc\n')
        self.first.key.assert_called_with('ctrl', 's')
        self.launch.assert_called_once()

    def test_editor_replacement_changed_mode(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: .*mode expected 100600, got 100644'):
            self.exercise(edited=self.appended, replacement_meta=f'1000 1000 100644 {self.replaced_size}')
        self.launch.assert_called_once()

    def check_restored_contents(self, restored):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker'):
            self.exercise(edited=self.appended, restored=restored)
        self.reboot.launch.assert_not_called()
        self.extract.assert_not_called()

    def test_editor_reverted_on_reboot(self):
        self.check_restored_contents('desktop-abc\n')

    def test_editor_missing_replacement_same_size(self):
        self.check_restored_contents(self.body + 'desktop-abc\n')

    @staticmethod
    def corrupt_second_block(text):
        data = bytearray(text.encode())
        data[4096] ^= 1
        return data.decode()

    def test_editor_truncated_replacement(self):
        with self.save_timeout('first'):
            self.exercise(edited=self.appended, replacement=self.replaced[:4096])
        self.launch.assert_called_once()

    def test_editor_second_block_corruption_on_reboot(self):
        self.check_restored_contents(self.corrupt_second_block(self.replaced))

    def test_editor_second_block_corruption_on_append(self):
        with self.save_timeout('reboot'):
            self.exercise(edited=self.corrupt_second_block(self.appended))
        self.assertNotIn(call('short-abc'), self.reboot.type.call_args_list)
        self.extract.assert_not_called()

    def test_editor_shrink_left_old_tail(self):
        with self.save_timeout('reboot'):
            self.exercise(edited=self.appended, shortened=self.final + self.appended[self.final_size:])
        self.extract.assert_not_called()

    def test_editor_shrink_stale_inode_size(self):
        old_size = len(self.appended.encode())
        with self.assertRaisesRegex(RuntimeError, f'UEFI desktop reboot: .*size expected {self.final_size}, got {old_size}'):
            self.exercise(edited=self.appended, short_meta=f'1000 1000 100600 {old_size}')
        self.extract.assert_not_called()

    def test_editor_shrink_changed_mode(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: .*mode expected 100600, got 100644'):
            self.exercise(edited=self.appended, short_meta=f'1000 1000 100644 {self.final_size}')
        self.extract.assert_not_called()

    def test_editor_extra_bytes_on_reboot(self):
        self.check_restored_contents(self.replaced + 'extra\n')

    def save_timeout(self, phase):
        return self.assertRaisesRegex(RuntimeError, rf'UEFI desktop {phase}: SzpontEdit save timeout after 10s: '
                                      rf'/home/szpont/desktop-check\.txt.*uefi-4cpu-{phase}\.log')

    def test_editor_wrong_size(self):
        with self.save_timeout('first'):
            self.exercise(edited='', size_error=1)
        self.assertNotIn(call('/bin/ls --numeric-stat /home/szpont/desktop-check.txt'), self.first.command.call_args_list)
        self.launch.assert_called_once()

    def test_editor_saved_new_document(self):
        with self.save_timeout('reboot'):
            self.exercise(edited='reboot-abc\n')

    def test_editor_prepended_marker(self):
        with self.save_timeout('reboot'):
            self.exercise(edited='reboot-abc\n' + self.replaced)

    def test_editor_lost_replacement_on_append(self):
        with self.save_timeout('reboot'):
            self.exercise(edited=self.body + 'reboot-abc\n')

    def test_gui_port_change(self):
        self.exercise(self.neighbor)

    def test_single_disk(self):
        self.exercise()

    def test_neighbor_changed_at_shutdown(self):
        def change(*args):
            self.neighbor.write_bytes(b'modified')

        self.shutdown.side_effect = change
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop first: modified neighbor\.img \(/dev/sda\) whole disk \[0, 8\)'):
            self.exercise(self.neighbor)
        self.launch.assert_called_once()

    def test_root_writes_allowed_without_hashing_root(self):
        self.first.poweroff.side_effect = lambda: installer.flip_byte(self.image, 512)
        self.reboot.poweroff.side_effect = lambda: installer.flip_byte(self.image, 2047)
        with patch.object(installer, 'range_fingerprint', wraps=installer.range_fingerprint) as digest:
            self.exercise(self.neighbor)
        self.assertEqual([c.args[1:3] for c in digest.call_args_list if c.args[0] == self.image],
                         [(0, 512), (2048, 2560)] * 4)
        self.assertEqual([c.args[1:3] for c in digest.call_args_list if c.args[0] == self.neighbor],
                         [(0, 8)] * 2)

    def test_outside_root_and_resize_after_each_shutdown(self):
        original = self.image.read_bytes()
        phases = ('first', 'reboot', 'third')
        for phase, offset in product(phases, (0, 511, 2048, 2559, -1, 2560)):
            with self.subTest(phase=phase, offset=offset):
                self.launch.reset_mock()
                self.shutdown.reset_mock()
                self.image.write_bytes(original)
                count = phases.index(phase) + 1

                def change(*args):
                    if self.shutdown.call_count == count:
                        if offset in (-1, 2560):
                            self.image.write_bytes(original[:-1] if offset == -1 else original + b'X')
                        else:
                            installer.flip_byte(self.image, offset)
                    return False

                self.shutdown.side_effect = change
                with self.assertRaises(RuntimeError) as error:
                    self.exercise(self.neighbor)
                device = '/dev/sdb' if phase == 'first' else '/dev/sda'
                region = {-1: 'image size 2560 -> 2559', 2560: 'image size 2560 -> 2561'}.get(
                    offset, 'before root [0, 512)' if offset < 512 else 'after root [2048, 2560)')
                for text in (f'UEFI desktop {phase}:', f'installed.img ({device})', region, f'uefi-4cpu-{phase}.log'):
                    self.assertIn(text, str(error.exception))
                self.assertEqual(self.launch.call_count, count)

    def test_failed_login_preserves_disk_diagnostic(self):
        self.first.wait.side_effect = RuntimeError('login timeout')
        self.shutdown.side_effect = lambda *args: installer.flip_byte(self.image, 2048)
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop first: login timeout') as error:
            self.exercise()
        note, = error.exception.__notes__
        self.assertIn('installed.img (/dev/sda) after root [2048, 2560)', note)
        self.assertIn('uefi-4cpu-first.log', note)

    def test_editor_reboot_uses_preboot_baseline(self):
        self.inspections.side_effect = lambda image, state: installer.flip_byte(image, 511)
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop reboot: .*sda.*before root'):
            self.exercise(edited=self.appended)
        self.inspections.assert_called_once()

    def test_extra_marker_bytes(self):
        with self.assertRaisesRegex(RuntimeError, 'UEFI desktop reboot: incorrect desktop marker'):
            self.exercise(self.neighbor, extra='extra\n')

    def test_third_boot_rejects_changed_marker(self):
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop third: incorrect desktop marker.*sda2.*uefi-4cpu-third.log'):
            self.exercise(self.neighbor, third_text='desktop-xyz\n')

    def test_third_boot_requires_desktop(self):
        self.third.login.side_effect = TimeoutError('desktop not ready')
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop third: desktop not ready.*sda2.*uefi-4cpu-third.log'):
            self.exercise()
        self.third.poweroff.assert_not_called()

    def test_third_boot_rejects_wrong_partuuid(self):
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop third: .*PARTUUID=wrong.*sda2.*uefi-4cpu-third.log'):
            self.exercise(third_guid='wrong')
        self.third.login.assert_not_called()

    def test_third_boot_rejects_editor_rollback(self):
        with self.assertRaisesRegex(RuntimeError, r'UEFI desktop third: incorrect desktop marker.*sda2.*uefi-4cpu-third.log'):
            self.exercise(edited=self.appended, third_text=self.replaced)
        self.third.launch.assert_not_called()


class M3DirectoryLocks(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso, self.interruption, self.other = [root / name / 'boot.iso'
                                                   for name in ('cli', 'interruption', 'other')]
        for medium in (self.iso, self.interruption, self.other):
            medium.parent.mkdir()
            for path in installer.m3_inputs(medium).values():
                path.touch()
        self.enterContext(redirect_stdout(StringIO()))
        self.enterContext(patch.object(installer, 'run')).return_value.stdout = 'abc123'
        self.preflight = self.enterContext(patch.object(installer, 'm3_preflight', return_value=make_firmware(root)))
        self.stages = self.enterContext(patch.object(installer, 'm3_cli_stages'))

    def child(self, iso, *args):
        # Run the actual argument parser and publication cycle, replacing only
        # tool checks and guest work. The caller holds its locks until exit.
        code = '''
from unittest.mock import DEFAULT, patch
from pathlib import Path
import sys
import test_installer_uefi as installer
with patch.multiple(installer, m3_preflight=DEFAULT, m3_cli_stages=DEFAULT,
                    m3_gui_stages=DEFAULT, desktop_boot=DEFAULT):
    root = Path(sys.argv[1]).resolve().parent.parent
    installer.m3_preflight.return_value = root / 'code.fd', root / 'template.fd'
    installer.main()
'''
        return subprocess.run([sys.executable, '-c', code, iso, *args], cwd=Path(__file__).resolve().parent,
                              text=True, capture_output=True, timeout=10)

    def test_active_qualification(self):
        alias = self.iso.parent.parent / 'alias'
        alias.symlink_to(self.iso.parent, target_is_directory=True)
        report = self.iso.parent / 'm3-report.json'
        log = self.interruption.parent / 'installer-interruption.log'
        other_report = self.other.parent / report.name

        def compete(*args):
            log.write_bytes(b'active log\x00')
            other_report.write_bytes(b'previous report')
            self.assertEqual(json.loads(report.read_text())['status'], 'RUNNING')
            before = {path: path.read_bytes() for path in (report, log, other_report)}
            for command in ((self.iso, '--desktop-boot'), (alias / self.iso.name, '--gui'),
                            (self.other, '--m3', self.interruption)):
                with self.subTest(command=command):
                    result = self.child(*command)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertRegex(result.stderr, '^BLOCKED M3 preflight: qualification directory busy:')
                    self.assertEqual(result.stdout, '')
                    self.assertEqual(before, {path: path.read_bytes() for path in before})
                    self.assertFalse((self.iso.parent / 'm3-report-gui.json').exists())
            result = self.child(self.other, '--desktop-boot')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(other_report.read_text())['status'], 'PASS')

        self.stages.side_effect = compete
        installer.qualify_m3(self.iso, self.interruption)
        self.stages.assert_called_once()
        self.assertEqual(json.loads(report.read_text())['status'], 'PASS')
        result = self.child(self.iso, '--m3', self.interruption)
        self.assertEqual(result.returncode, 0, result.stderr)

    @patch.object(installer, 'm3_cli_stages', installer.m3_cli_stages)
    @patch.object(installer, 'preflight')
    @patch.object(installer, 'inspect')
    @patch.object(installer, 'inspect_from_iso')
    def test_interrupt_active_stage(self, committed, inspect, preflight):
        report = self.iso.parent / 'm3-report.json'
        log = self.iso.parent / 'installer-inspect.log'
        cause = KeyboardInterrupt()

        def interrupt(build, image, folder):
            preflight.assert_called_once_with(self.iso, image)
            self.assertTrue(folder.is_dir())
            image.write_bytes(b'partial disk')
            log.write_bytes(b'partial inspection')
            running = json.loads(report.read_text())
            self.assertEqual((running['status'], running['current_stage']), ('RUNNING', 'inspect'))
            raise cause

        inspect.side_effect = interrupt
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 inspect: KeyboardInterrupt') as error:
            installer.qualify_m3(self.iso, self.interruption)
        self.assertIs(error.exception.__cause__, cause)
        committed.assert_not_called()
        self.assertFalse(inspect.call_args.args[2].exists())
        failed = json.loads(report.read_text())
        self.assertEqual((failed['status'], failed['current_stage'], failed['error']),
                         ('FAIL', 'inspect', 'KeyboardInterrupt'))
        self.assertEqual([(s['name'], s['status']) for s in failed['stages']],
                         [('workspace-create', 'PASS'), ('preflight-install', 'PASS'), ('inspect', 'FAIL')])
        stage = failed['stages'][-1]
        self.assertEqual((stage['error'], stage['artifacts']), ('KeyboardInterrupt', [str(log)]))
        self.assertEqual(log.read_bytes(), b'partial inspection')

        result = self.child(self.iso, '--m3', self.interruption)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(report.read_text())['status'], 'PASS')

    def test_partial_acquisition(self):
        first, last = sorted((self.iso.parent, self.interruption.parent),
                             key=lambda path: (path.stat().st_dev, path.stat().st_ino))
        with installer.lock_m3_directories([last]):
            with self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: .*busy'):
                installer.qualify_m3(self.iso, self.interruption)
            result = self.child(first / 'boot.iso', '--desktop-boot')
            self.assertEqual(result.returncode, 0, result.stderr)
        installer.qualify_m3(self.iso, self.interruption)

    def test_release_after_errors(self):
        for step, error in ((self.preflight, SystemExit('blocked')),
                            (self.preflight, KeyboardInterrupt()), (self.stages, RuntimeError('failed'))):
            with self.subTest(error=error):
                step.side_effect = error
                with self.assertRaises(type(error)):
                    installer.qualify_m3(self.iso, self.interruption)
                step.side_effect = None
                result = self.child(self.iso, '--m3', self.interruption)
                self.assertEqual(result.returncode, 0, result.stderr)


class M3ProfileSeparation(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = root / 'cli' / 'boot.iso'
        self.test_iso = root / 'interruption' / 'boot.iso'
        for medium in (self.iso, self.test_iso):
            medium.parent.mkdir()
            for path in installer.m3_inputs(medium).values():
                path.touch()
        self.tools = self.enterContext(patch.object(installer, 'check_tools', return_value=make_firmware(root)))

    def assert_blocked(self, medium, reason):
        with patch.object(tempfile, 'TemporaryDirectory') as work, \
                patch.object(installer, 'preflight') as install, \
                self.assertRaisesRegex(SystemExit, f'^BLOCKED M3 preflight: .*{reason}') as error:
            installer.qualify_m3(self.iso, medium)
        self.assertIsInstance(error.exception.__cause__, installer.DependencyError)
        work.assert_not_called()
        install.assert_not_called()

    def test_directory_aliases(self):
        build = self.iso.parent
        (build / 'other.iso').touch()
        alias = build.parent / 'alias'
        alias.symlink_to(build, target_is_directory=True)
        for directory in (alias, self.test_iso.parent / '..' / build.name):
            with self.subTest(directory=directory):
                self.assert_blocked(directory / 'other.iso', 'separate build directory')

    def test_shared_iso_in_separate_directories(self):
        self.test_iso.unlink()
        self.test_iso.hardlink_to(self.iso)
        self.assert_blocked(self.test_iso, 'separate ISO')

    def test_identity_errors(self):
        for kind, results in [('build directory', [PermissionError('denied')]),
                              ('ISO', [False, PermissionError('denied')])]:
            with self.subTest(kind=kind), patch.object(Path, 'samefile', side_effect=results):
                self.assert_blocked(self.test_iso, f'cannot compare {kind} identity.*denied')

    def test_separate_profiles(self):
        self.assertEqual(installer.m3_preflight(self.iso, self.test_iso), self.tools.return_value)
        installer.m3_check_media(self.iso, self.test_iso)
        self.tools.assert_called_once_with('all')


class ManifestRefusal(unittest.TestCase):
    profiles = (('cli', '/szpontinstall/cli.manifest', 'desktop'),
                ('desktop', '/etc/szpontinstall.manifest', 'cli'))

    def setUp(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.disks = [folder / 'target.img', folder / 'neighbor.img']
        for disk in self.disks:
            disk.write_bytes(disk.name.encode())

    @staticmethod
    def refusal(path):
        return (f'{path}: cannot load manifest: invalid header, length or checksum\n'
                'source verification failed; target /dev/sda was not modified')

    def test_profile_isolation(self):
        for profile, path, other in self.profiles:
            with self.subTest(profile=profile):
                guest = Mock()
                guest.command.return_value = self.refusal(path)
                installer.check_manifest_refusal(guest, self.disks, profile)
                saved = f'/tmp/{profile}.saved'
                self.assertEqual(guest.command.call_args_list, [
                    call(f'cat {path} > {saved}'), call(f'echo invalid > {path}'),
                    call(f'/usr/bin/szpontinstall --verify-source --profile {other}', timeout=300),
                    call(f'{installer.PREFLIGHT} --profile {profile}', status=1), call('mount'), call('ls /'),
                    call(f'{installer.INSTALL} --profile {profile}', status=1), call('mount'), call('ls /'),
                    call(f'cat {saved} > {path}')])

    def test_each_refusal_checks_both_disks(self):
        for (profile, path, _), operation, disk in product(self.profiles, (installer.PREFLIGHT, installer.INSTALL), self.disks):
            with self.subTest(profile=profile, operation=operation, disk=disk.name):
                def command(text, **kwargs):
                    if text == f'{operation} --profile {profile}':
                        with disk.open('ab') as stream:
                            stream.write(b'!')
                    return self.refusal(path)

                guest = Mock()
                guest.command.side_effect = command
                with self.assertRaisesRegex(RuntimeError, f'{operation} --profile {profile}: modified {disk.name}'):
                    installer.check_manifest_refusal(guest, self.disks, profile)
                guest.command.assert_called_with(f'cat /tmp/{profile}.saved > {path}')

    def test_invalid_refusal_output(self):
        for (profile, path, _), stage in product(self.profiles, ('', 'Installation ready', *installer.STAGES[1:])):
            with self.subTest(profile=profile, stage=stage):
                guest = Mock()
                guest.command.return_value = self.refusal(path) + stage if stage else 'missing diagnostics'
                with self.assertRaises(RuntimeError):
                    installer.check_manifest_refusal(guest, self.disks, profile)
                guest.command.assert_called_with(f'cat /tmp/{profile}.saved > {path}')

    def test_restore_preserves_original_failure(self):
        for profile, path, _ in self.profiles:
            with self.subTest(profile=profile):
                guest = Mock()
                failure = RuntimeError('opposite profile failed')
                guest.command.side_effect = ['', '', failure, RuntimeError('restore failed')]
                with self.assertRaises(RuntimeError) as caught:
                    installer.check_manifest_refusal(guest, self.disks, profile)
                self.assertIs(caught.exception, failure)
                self.assertIn('restore failed', failure.__notes__[0])
                guest.command.assert_called_with(f'cat /tmp/{profile}.saved > {path}')


class M3Desktop(unittest.TestCase):
    def setUp(self):
        self.build = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = self.build / 'szpontos.iso'
        self.files = {'iso': self.iso, 'kernel': self.build / 'szpontos-kernel',
                      'initramfs': self.build / 'initramfs.tar'}
        for path in self.files.values():
            path.write_bytes(path.name.encode())
        self.firmware = make_firmware(self.build)
        self.tools = self.enterContext(patch.object(installer, 'check_tools', return_value=self.firmware))
        self.boot = self.enterContext(patch.object(installer, 'desktop_boot'))
        self.enterContext(patch.object(installer, 'run')).return_value.stdout = 'abc123\n'
        self.output = self.enterContext(redirect_stdout(StringIO()))

    def qualify(self, option='--desktop-boot'):
        with patch('sys.argv', ['installer', option, str(self.iso)]):
            installer.main()

    def snapshot(self, name='m3-report.json'):
        return json.loads((self.build / name).read_text())

    def test_gui_verification_before_boot(self):
        fingerprint = installer.fingerprint
        stages = [f'gui-{profile}-{action}' for profile in ('cli', 'desktop')
                  for action in ('install', 'verify-all', 'boot')]
        (self.build / 'partitions-installer-stale.log').write_text('old')
        for failure in (None, 'cli', 'desktop'):
            with self.subTest(failure=failure), patch.object(installer.tarfile, 'open'), \
                    patch.multiple(installer, manifest_count=DEFAULT, blank=DEFAULT, adjacent_disk=DEFAULT,
                                   fingerprint=DEFAULT, InstallerGuiGuest=DEFAULT, gui_session=DEFAULT,
                                   inspect=DEFAULT, check_cli_payload=DEFAULT, check_desktop_payload=DEFAULT,
                                   verify_all_from_iso=DEFAULT, boot_installed_cli=DEFAULT,
                                   boot_installed_desktop=DEFAULT) as mocks:
                steps = Mock()
                for name in ('inspect', 'check_cli_payload', 'check_desktop_payload', 'verify_all_from_iso',
                             'boot_installed_cli', 'boot_installed_desktop'):
                    steps.attach_mock(mocks[name], name)
                mocks['inspect'].return_value = [None, {'partuuid': 'guid'}]
                def adjacent(folder):
                    neighbor = folder / 'neighbor.img'
                    neighbor.write_bytes(b'neighbor')
                    return neighbor

                mocks['blank'].side_effect = Path.touch
                mocks['adjacent_disk'].side_effect = adjacent
                inputs = [*self.files.values(), *self.firmware]
                mocks['fingerprint'].side_effect = lambda path: fingerprint(path) if path in inputs else b'disk'
                artifacts = {}

                def record(stage, filename):
                    path = self.build / filename
                    path.write_text(f'{stage}: {failure}')
                    artifacts[stage] = [str(path)]

                def session(guest, profile, phase, count, device, mismatch):
                    if phase == 'install':
                        record(f'gui-{profile}-install', f'partitions-installer-gui-{profile}-install.log')
                        disks = mocks['InstallerGuiGuest'].call_args.args[2]
                        steps.install(profile, device, disks)

                def verify(iso, image, variant, *, full_iso, profile):
                    record(f'{variant}-verify-all', f'partitions-installer-verify-all-{variant}.log')
                    if profile == failure:
                        raise RuntimeError('Ext2 mismatch')

                mocks['gui_session'].side_effect = session
                mocks['verify_all_from_iso'].side_effect = verify
                mocks['boot_installed_cli'].side_effect = lambda *a, **kw: record(
                    'gui-cli-boot', 'uefi-4cpu-installer-gui-cli-reboot.json')
                if failure:
                    failed = f'gui-{failure}-verify-all'
                    with self.assertRaisesRegex(SystemExit, f'^FAIL M3 {failed}: GUI {failure} verification failed: Ext2 mismatch') as err:
                        self.qualify('--gui')
                    log = self.build / f'partitions-installer-verify-all-gui-{failure}.log'
                    self.assertIn(f'Logs:\n{log}\nPassed:', str(err.exception))
                    executed = stages[:stages.index(failed) + 1]
                else:
                    self.qualify('--gui')
                    failed = None
                    executed = stages + ['input-integrity']

                report = self.snapshot('m3-report-gui.json')
                self.assertEqual((report['status'], report['current_stage']), ('FAIL' if failure else 'PASS', failed))
                self.assertEqual([(s['name'], s['status'], s['artifacts']) for s in report['stages']],
                                 [(s, 'FAIL' if s == failed else 'PASS', artifacts.get(s, [])) for s in executed])
                reads = [c.args[0] for c in mocks['fingerprint'].call_args_list if c.args[0] in inputs]
                self.assertEqual(reads, inputs * (1 if failure else 2))
                folders = [c.args[0].parent for c in mocks['blank'].call_args_list]
                self.assertEqual(len(set(folders)), 1 if failure == 'cli' else 2)
                self.assertFalse(any(folder.exists() for folder in folders))

                expected = []
                for index, profile in enumerate(('cli', 'desktop')):
                    image = mocks['blank'].call_args_list[index].args[0]
                    folder = image.parent
                    disks = [image, folder / 'neighbor.img']
                    if profile == 'cli':
                        expected.append(call.install('cli', '/dev/sda', disks))
                        payload = call.check_cli_payload(folder / 'root.img')
                    else:
                        expected.append(call.install('desktop', '/dev/sdb', disks[::-1]))
                        payload = call.check_desktop_payload(self.iso, folder / 'root.img')
                    expected.extend([call.inspect(self.build, image, folder), payload,
                                     call.verify_all_from_iso(self.iso, image, f'gui-{profile}',
                                                              full_iso=True, profile=profile)])
                    if failure == profile:
                        break
                    if profile == 'cli':
                        expected.append(call.boot_installed_cli(self.build, image, 'guid', *self.firmware,
                                                                name='installer-gui-cli'))
                    else:
                        expected.append(call.boot_installed_desktop(self.build, image, 'guid', *self.firmware,
                                                                    spare=disks[1]))
                self.assertEqual(steps.mock_calls, expected)

    def test_gui_shared_integrity(self):
        digest = hashlib.sha256(self.iso.read_bytes()).hexdigest()
        with patch.multiple(installer, gui_install=DEFAULT, verify_all_from_iso=DEFAULT,
                            boot_installed_cli=DEFAULT, boot_installed_desktop=DEFAULT) as mocks:
            mocks['gui_install'].return_value = ('guid', 'neighbor')
            mocks['boot_installed_cli'].side_effect = lambda *a, **kw: self.iso.write_bytes(b'changed')
            with self.assertRaisesRegex(SystemExit, '^FAIL M3 input-integrity: SHA-256 changed'):
                self.qualify('--gui')
            mocks['boot_installed_desktop'].assert_called_once()
            self.assertEqual(mocks['gui_install'].call_count, 2)
        report = self.snapshot('m3-report-gui.json')
        self.assertEqual(report['isos']['desktop']['sha256'], digest)
        self.assertEqual(report['current_stage'], 'input-integrity')

    @patch.object(installer, 'desktop_iso_wizard', return_value='guid')
    @patch.object(installer, 'check_cli_payload')
    @patch.object(installer, 'verify_all_from_iso')
    @patch.object(installer, 'boot_installed_cli')
    def test_cli_from_desktop_verification(self, boot, verify, payload, wizard):
        image = self.build / 'installed.img'

        def check(iso, disk, variant, *, full_iso, profile):
            wizard.assert_called_once_with(self.iso, image, self.build, 'cli')
            payload.assert_called_once_with(self.build / 'root.img')
            boot.assert_not_called()
            self.assertEqual((iso, disk, variant, full_iso, profile),
                             (self.iso, image, 'cli-from-desktop', True, 'cli'))
            raise RuntimeError('final inspection failed')

        verify.side_effect = check
        with self.assertRaisesRegex(RuntimeError, 'final inspection failed'):
            installer.cli_from_desktop(self.iso, image, self.build, 'code', 'vars')
        boot.assert_not_called()
        verify.side_effect = None
        verify.reset_mock()
        installer.cli_from_desktop(self.iso, image, self.build, 'code', 'vars')
        verify.assert_called_once_with(self.iso, image, 'cli-from-desktop', full_iso=True, profile='cli')
        boot.assert_called_once_with(self.build, image, 'guid', 'code', 'vars', 'installer-cli-from-desktop')

    def test_desktop_iso_adjacent_disk(self):
        for profile, change in product(('cli', 'desktop'), (None, 'startup', 'installation', 'shutdown')):
            with self.subTest(profile=profile, change=change), tempfile.TemporaryDirectory(dir=self.build) as tmp, \
                    patch.object(installer.tarfile, 'open'), \
                    patch.multiple(installer, Guest=DEFAULT, check_manifest_refusal=DEFAULT,
                                   check_wizard_progress=DEFAULT, inspect=DEFAULT, check_cli_payload=DEFAULT,
                                   wizard_gpt_failure=DEFAULT, check_desktop_payload=DEFAULT,
                                   check_desktop_only=DEFAULT, partitions=DEFAULT, boot_variant=DEFAULT,
                                   verify_all_from_iso=DEFAULT, boot_installed_cli=DEFAULT) as mocks:
                folder = Path(tmp)
                image = folder / 'installed.img'
                neighbor = folder / 'neighbor.img'
                session = mocks['Guest'].return_value
                guest = session.__enter__.return_value
                mocks['inspect'].return_value = [None, {'partuuid': 'guid'}]
                mocks['boot_variant'].side_effect = lambda base, disk, *args: disk.write_bytes(b'damaged')

                def modify(*args, **kwargs):
                    with neighbor.open('r+b') as disk:
                        disk.seek(-1, os.SEEK_END)
                        disk.write(b'\x01')
                    return DEFAULT

                def install(command, timeout):
                    mocks['check_manifest_refusal'].assert_called_once_with(guest, [image, neighbor], profile)
                    # Keep the target small for the desktop corruption test's fingerprints.
                    image.write_bytes(b'installed')
                    if change == 'installation':
                        modify()
                    return '2) Desktop'

                guest.command.side_effect = install
                if change == 'startup':
                    session.__enter__.side_effect = modify
                elif change == 'shutdown':
                    session.__exit__.side_effect = modify

                error = self.assertRaisesRegex(RuntimeError, rf'{profile} installation.*neighbor.img \(/dev/sdb\)')
                with error if change else nullcontext():
                    if profile == 'cli':
                        installer.cli_from_desktop(self.iso, image, folder, 'code', 'vars')
                    else:
                        installer.desktop_install(self.iso, image, folder)

                disks = [image, neighbor]
                if profile == 'cli':
                    name = 'installer-cli-from-desktop'
                    mocks['wizard_gpt_failure'].assert_not_called()
                else:
                    name = 'installer-desktop'
                    mocks['wizard_gpt_failure'].assert_called_once()
                    medium, work, selected = mocks['wizard_gpt_failure'].call_args.args
                    self.assertEqual((medium, work.parent, selected), (self.iso, folder, profile))
                mocks['Guest'].assert_called_once_with(self.iso, name, disks, 512, desktop=True)
                mocks['check_wizard_progress'].assert_called_once_with(self.iso, '2) Desktop', profile, full_iso=True)
                guest.poweroff.assert_called_once_with()
                session.__exit__.assert_called_once_with(None, None, None)
                if change:
                    for step in ('inspect', 'check_cli_payload', 'check_desktop_payload', 'verify_all_from_iso',
                                 'boot_installed_cli', 'boot_variant'):
                        mocks[step].assert_not_called()
                else:
                    mocks['inspect'].assert_called_once_with(self.build, image, folder)
                    mocks[f'check_{profile}_payload'].assert_called_once()
                    self.assertEqual(mocks['verify_all_from_iso'].call_count, 1 if profile == 'cli' else 3)
                    mocks['boot_installed_cli' if profile == 'cli' else 'boot_variant'].assert_called_once()

    @patch.object(installer, 'cli_from_desktop')
    def test_cli_from_desktop_report(self, install):
        self.qualify('--desktop')
        desktop = self.snapshot()
        self.boot.reset_mock()
        log = self.build / 'uefi-4cpu-installer-cli-from-desktop-reboot.log'
        install.side_effect = lambda *args: log.write_text('reboot complete')
        self.qualify('--cli-from-desktop')
        self.tools.assert_called_with('uefi')
        self.boot.assert_not_called()
        folder = install.call_args.args[2]
        install.assert_called_once_with(self.iso, folder / 'installed.img', folder, *self.firmware)
        self.assertFalse(folder.exists())
        self.assertEqual(self.snapshot(), desktop)
        report = self.snapshot('m3-report-cli-from-desktop.json')
        self.assertEqual((report['status'], report['revision']), ('PASS', 'abc123'))
        for key in ('isos', 'references', 'firmware'):
            self.assertEqual(report[key], desktop[key])
        self.assertEqual([(s['name'], s['status'], s['artifacts']) for s in report['stages']],
                         [('cli-from-desktop', 'PASS', [str(log)]), ('input-integrity', 'PASS', [])])
        for stage in report['stages']:
            self.assertGreaterEqual(stage['duration_s'], 0)

    @patch.object(installer, 'cli_from_desktop')
    def test_cli_from_desktop_failure(self, install):
        log = self.build / 'partitions-installer-cli-from-desktop.log'

        def fail(*args):
            log.write_text('install failed')
            raise RuntimeError('install failed')

        install.side_effect = fail
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 cli-from-desktop: install failed'):
            self.qualify('--cli-from-desktop')
        report = self.snapshot('m3-report-cli-from-desktop.json')
        self.assertEqual((report['status'], report['current_stage']), ('FAIL', 'cli-from-desktop'))
        stage, = report['stages']
        self.assertEqual((stage['status'], stage['artifacts']), ('FAIL', [str(log)]))

    @patch.object(installer, 'cli_from_desktop')
    def test_cli_from_desktop_missing_iso(self, install):
        self.iso.unlink()
        with self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: missing build artifact'):
            self.qualify('--cli-from-desktop')
        install.assert_not_called()
        report = self.snapshot('m3-report-cli-from-desktop.json')
        self.assertEqual((report['status'], report['stages']), ('BLOCKED', []))

    @patch.object(installer, 'cli_from_desktop')
    def test_cli_from_desktop_integrity(self, install):
        path = self.files['initramfs']
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        install.side_effect = lambda *args: path.write_bytes(b'changed')
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 input-integrity: SHA-256 changed'):
            self.qualify('--cli-from-desktop')
        report = self.snapshot('m3-report-cli-from-desktop.json')
        self.assertEqual((report['status'], report['current_stage']), ('FAIL', 'input-integrity'))
        self.assertEqual(report['references']['desktop']['initramfs']['sha256'], digest)
        self.assertNotIn('PASS M3', self.output.getvalue())

    def test_desktop_profiles(self):
        for option, stage, editor in [('--desktop', 'desktop-uefi', True), ('--desktop-boot', 'desktop-boot', False)]:
            with self.subTest(option=option):
                self.qualify(option)
                self.tools.assert_called_with('uefi')
                folder = self.boot.call_args.args[2]
                self.boot.assert_called_with(self.iso, folder / 'installed.img', folder, *self.firmware, editor=editor)
                report = self.snapshot()
                self.assertEqual(report['status'], 'PASS')
                self.assertEqual([s['name'] for s in report['stages']], [stage, 'input-integrity'])
                expected = {kind: {'path': str(path), 'sha256': hashlib.sha256(path.read_bytes()).hexdigest()}
                            for kind, path in self.files.items()}
                self.assertEqual(report['isos'], {'desktop': expected.pop('iso')})
                self.assertEqual(report['references'], {'desktop': expected})

    def test_desktop_artifacts_survive_integrity_failure(self):
        directory = self.build / 'desktop-uefi-run'
        directory.mkdir()
        screenshot = directory / 'first.ppm'
        screenshot.write_bytes(b'old')
        (directory / 'old.log').touch()

        def boot(*args, **kwargs):
            screenshot.write_bytes(b'updated screenshot')
            self.files['kernel'].write_bytes(b'changed')

        self.boot.side_effect = boot
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 input-integrity: SHA-256 changed'):
            self.qualify()
        passed, failed = self.snapshot()['stages']
        self.assertEqual((passed['name'], passed['status'], passed['artifacts']),
                         ('desktop-boot', 'PASS', [str(screenshot)]))
        self.assertEqual((failed['name'], failed['status'], failed['artifacts']),
                         ('input-integrity', 'FAIL', []))

    def test_desktop_artifacts_ignore_links_and_removed_files(self):
        outside = Path(self.enterContext(tempfile.TemporaryDirectory()))
        directory = self.build / 'desktop-uefi-run'
        directory.mkdir()
        (self.build / 'installer-broken.log').symlink_to(outside / 'missing')
        changed = [self.build / 'installer-run.log', directory / 'run.json', directory / 'screen.ppm']
        for path in changed:
            path.write_text('old')
        removed = directory / 'removed.log'
        original_stat = os.stat

        def remove_before_stat(path, *args, **kwargs):
            if Path(path).name == removed.name:
                removed.unlink()
            return original_stat(path, *args, **kwargs)

        def boot(*args, **kwargs):
            external = outside / 'external.log'
            external.touch()
            (self.build / 'installer-linked.log').symlink_to(external)
            (self.build / 'desktop-uefi-linked').symlink_to(outside)
            (directory / 'linked.log').symlink_to(external)
            removed.touch()
            for path in changed:
                path.write_text('updated')

        self.boot.side_effect = boot
        with patch.object(os, 'stat', remove_before_stat):
            self.qualify()
        self.assertFalse(removed.exists())
        stage = self.snapshot()['stages'][0]
        self.assertEqual((stage['name'], stage['status']), ('desktop-boot', 'PASS'))
        self.assertCountEqual(stage['artifacts'], map(str, changed))

    def test_desktop_failure_precedes_scan_error(self):
        self.boot.side_effect = RuntimeError('login timeout')
        with patch.object(installer.M3Report, '_logs', side_effect=[{}, PermissionError('scan denied')]):
            with self.assertRaisesRegex(SystemExit, '^FAIL M3 desktop-boot: login timeout'):
                self.qualify()
        self.assertEqual(self.snapshot()['error'], 'login timeout')

    def test_desktop_failure_artifacts(self):
        directory = self.build / 'desktop-uefi-run'
        directory.mkdir()
        (directory / 'old.log').touch()
        paths = [self.build / 'partitions-installer-desktop.log', directory / 'uefi-4cpu-first.json',
                 directory / 'uefi-4cpu-first.log', directory / 'first-failure.ppm']

        def fail(*args, **kwargs):
            for path in paths:
                path.touch()
            raise RuntimeError('login timeout')

        self.boot.side_effect = fail
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 desktop-boot: login timeout'):
            self.qualify()
        failed, = self.snapshot()['stages']
        self.assertEqual(failed['status'], 'FAIL')
        self.assertCountEqual(failed['artifacts'], map(str, paths))

    @patch.object(installer, 'desktop_boot', installer.desktop_boot)
    @patch.object(installer, 'desktop_iso_wizard')
    @patch.object(installer, 'check_desktop_payload')
    @patch.object(installer, 'verify_all_from_iso')
    @patch.object(installer, 'boot_installed_desktop')
    def test_desktop_verification_failure(self, boot, verify, payload, wizard):
        paths = [self.build / f'partitions-installer-verify-all-desktop.{suffix}' for suffix in ('log', 'json')]

        def fail(iso, image, variant, *, full_iso, profile):
            self.assertTrue(full_iso)
            wizard.assert_called_once_with(self.iso, image, image.parent, 'desktop')
            payload.assert_called_once_with(self.iso, image.parent / 'root.img')
            self.assertEqual((iso, variant, profile), (self.iso, 'desktop', 'desktop'))
            for path in paths:
                path.touch()
            raise RuntimeError('incomplete desktop verification')

        verify.side_effect = fail
        with self.assertRaisesRegex(SystemExit, '^FAIL M3 desktop-uefi: incomplete desktop verification'):
            self.qualify('--desktop')
        boot.assert_not_called()
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage']), ('FAIL', 'desktop-uefi'))
        failed, = report['stages']
        self.assertCountEqual(failed['artifacts'], map(str, paths))

    @patch.object(installer, 'desktop_boot', installer.desktop_boot)
    @patch.object(installer, 'desktop_iso_wizard', return_value='guid')
    @patch.object(installer, 'check_desktop_payload')
    @patch.object(installer.tarfile, 'open')
    @patch.object(installer, 'check_desktop_only')
    @patch.object(installer, 'partitions')
    @patch.object(installer, 'boot_variant')
    @patch.object(installer, 'verify_all_from_iso')
    @patch.object(installer, 'boot_installed_desktop')
    def test_desktop_content_artifacts(self, boot, verify, variant, parts, exclusive, archive, payload, wizard):
        names = ['desktop', 'desktop-content-cli', 'desktop-content']
        paths = [self.build / f'partitions-installer-verify-all-{name}.{suffix}'
                 for name in names for suffix in ('log', 'json')]

        def corrupt(base, candidate, layout, case, mutate):
            exclusive.assert_called_once_with(archive.return_value.__enter__.return_value, '/usr/bin/szpontdesktop')
            self.assertEqual((base, layout, case), (wizard.call_args.args[1], parts.return_value, 'desktop-content'))
            self.assertEqual(candidate.name, 'desktop-content.img')
            self.assertNotEqual(candidate.parent, base.parent)
            self.assertIs(mutate.func, installer.mutate_content)
            self.assertEqual(mutate.keywords, {'path': '/usr/bin/szpontdesktop'})
            candidate.write_bytes(b'damaged')

        def session(iso, disk, name, *, full_iso, **options):
            self.assertTrue(full_iso)
            self.assertEqual(iso, self.iso)
            self.assertEqual(name, names[verify.call_count - 1])
            for suffix in ('log', 'json'):
                (self.build / f'partitions-installer-verify-all-{name}.{suffix}').write_text(outcome)
            original = wizard.call_args.args[1]
            if name == 'desktop':
                self.assertEqual((disk, options), (original, dict(profile='desktop')))
                disk.write_bytes(b'original')
                return
            variant.assert_called_once()
            self.assertEqual(disk, variant.call_args.args[1])
            self.assertEqual(disk.read_bytes(), b'damaged')
            if name == 'desktop-content-cli':
                self.assertEqual(options, dict(profile='cli'))
                if outcome == 'cli-write':
                    disk.write_bytes(b'changed')
                return
            self.assertEqual(options, dict(profile='desktop', root_changed=True, path='/usr/bin/szpontdesktop'))
            if outcome == 'failure':
                raise RuntimeError('missing desktop mismatch')
            if outcome == 'desktop-write':
                disk.write_bytes(b'changed')
            if outcome == 'modified':
                original.write_bytes(b'changed')

        variant.side_effect = corrupt
        verify.side_effect = session
        for outcome, error in [('cli-write', 'CLI verification changed the desktop-content disk'),
                               ('desktop-write', 'desktop verification changed the desktop-content disk'),
                               ('failure', 'missing desktop mismatch'), ('modified', 'changed the original disk'),
                               ('pass', None)]:
            with self.subTest(outcome=outcome):
                for mock in (verify, variant, exclusive):
                    mock.reset_mock()
                with self.assertRaisesRegex(SystemExit, error) if error else nullcontext():
                    self.qualify('--desktop')
                stage = self.snapshot()['stages'][0]
                sessions = 2 if outcome == 'cli-write' else 3
                self.assertEqual(verify.call_count, sessions)
                self.assertCountEqual(stage['artifacts'], map(str, paths[:2 * sessions]))
                if error:
                    boot.assert_not_called()
                    self.assertEqual(stage['status'], 'FAIL')
                else:
                    self.assertEqual(stage['status'], 'PASS')
                    boot.assert_called_once_with(self.build, wizard.call_args.args[1], 'guid', *self.firmware, editor=True)

    def test_desktop_input_changes(self):
        for kind, path in self.files.items():
            with self.subTest(kind=kind):
                original = path.read_bytes()
                self.boot.side_effect = lambda *args, **kwargs: path.write_bytes(original[::-1])
                with self.assertRaisesRegex(SystemExit, '^FAIL M3 input-integrity: SHA-256 changed'):
                    self.qualify()
                report = self.snapshot()
                self.assertEqual(report['status'], 'FAIL')
                self.assertIn(str(path), report['error'])
                entry = report['isos']['desktop'] if kind == 'iso' else report['references']['desktop'][kind]
                self.assertEqual(entry['sha256'], hashlib.sha256(original).hexdigest())
                self.assertNotIn('PASS M3', self.output.getvalue())

    def assert_blocked(self, reason):
        with self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: ' + reason):
            self.qualify()
        report = self.snapshot()
        self.assertEqual((report['status'], report['stages']), ('BLOCKED', []))
        self.assertRegex(report['error'], reason)
        self.boot.assert_not_called()

    def test_missing_kernel(self):
        self.files['kernel'].unlink()
        self.assert_blocked('missing build artifact: .*szpontos-kernel')

    def test_missing_firmware(self):
        self.tools.side_effect = installer.DependencyError('missing OVMF')
        self.assert_blocked('missing OVMF')

    def test_private_vars_are_not_inputs(self):
        expected = {key: {'path': str(path), 'sha256': hashlib.sha256(path.read_bytes()).hexdigest()}
                    for key, path in zip(('OVMF_CODE', 'OVMF_VARS'), self.firmware)}

        def boot(iso, image, folder, code, template, **kwargs):
            self.assertEqual(self.snapshot()['firmware'], expected)
            variables = folder / 'vars.fd'
            installer.shutil.copyfile(template, variables)
            variables.write_bytes(b'updated by guest')

        self.boot.side_effect = boot
        self.qualify()
        self.assertEqual(self.snapshot()['status'], 'PASS')
        self.assertEqual(self.snapshot()['firmware'], expected)

    def test_firmware_collision_before_publication(self):
        report = self.build / 'm3-report.json'
        for index, path in enumerate(self.firmware):
            for alias in (False, True):
                with self.subTest(path=path, alias=alias), patch.object(os, 'replace') as publish:
                    report.hardlink_to(path)
                    pair = list(self.firmware)
                    if not alias:
                        pair[index] = report
                    self.tools.return_value = tuple(pair)
                    with self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: .*conflicts with input'):
                        self.qualify()
                    publish.assert_not_called()
                    self.assertTrue(report.samefile(path))
                    report.unlink()
        self.boot.assert_not_called()

    def test_missing_tool_cannot_overwrite_firmware(self):
        report = self.build / 'm3-report.json'
        report.write_bytes(b'firmware')
        self.tools.side_effect = uefi_tools.check_tools
        with patch.dict(os.environ, OVMF_CODE=str(report), OVMF_VARS=str(self.firmware[1])), \
                patch.object(uefi_tools.shutil, 'which', return_value=None), \
                self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: .*conflicts with input'):
            self.qualify()
        self.assertEqual(report.read_bytes(), b'firmware')
        self.boot.assert_not_called()


class M3Reporting(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = root / 'cli' / 'boot.iso'
        self.test_iso = root / 'interruption' / 'boot.iso'
        self.inputs = []
        for medium in (self.iso, self.test_iso):
            medium.parent.mkdir()
            for path in (medium, medium.parent / 'szpontos-kernel', medium.parent / 'initramfs.tar'):
                path.write_bytes(f'{medium.parent.name}/{path.name}'.encode())
                self.inputs.append(path)
        self.report = self.iso.parent / 'm3-report.json'
        self.enterContext(patch.object(installer, 'run')).return_value.stdout = 'abc123\n'
        self.output = self.enterContext(redirect_stdout(StringIO()))
        self.now = 100.0
        self.enterContext(patch.object(installer.time, 'monotonic', lambda: self.now))
        self.steps = self.enterContext(patch.multiple(
            installer, m3_preflight=DEFAULT, preflight=DEFAULT, inspect=DEFAULT, inspect_from_iso=DEFAULT,
            verify_content=DEFAULT, verify_esp=DEFAULT, verify_all=DEFAULT, duplicate_root_inspection=DEFAULT,
            rescue_variants=DEFAULT, duplicate_root_rescue=DEFAULT,
            incomplete_inventory_rescue=DEFAULT, power_loss=DEFAULT, boot_check=DEFAULT, incomplete_inventory_install=DEFAULT,
            failures=DEFAULT, interruption=DEFAULT))
        self.firmware = make_firmware(root)
        self.steps['m3_preflight'].return_value = self.firmware
        self.enterContext(patch.object(installer, 'm3_check_media'))

    def snapshot(self):
        return json.loads(self.report.read_text())

    def failure(self, stage):
        with self.assertRaisesRegex(SystemExit, f'^FAIL M3 {stage}: stopped') as error:
            installer.qualify_m3(self.iso, self.test_iso)
        message = str(error.exception)
        self.assertIn('Stage: 0.500s, total: 1.750s', message)
        self.assertNotIn('PASS M3', self.output.getvalue())
        return message.split('Logs:\n')[1].split('\nPassed:')[0].splitlines()

    def preflight(self, iso, image):
        self.now += 1.25
        (iso.parent / 'installer-first.log').touch()

    def stop(self, *args):
        self.now += 0.5
        raise RuntimeError('stopped')

    def test_image_read_costs(self):
        def check(iso, image):
            image.write_bytes(b'x' * 2048)
            ranges = installer.outside_root_ranges({'start': 1, 'end': 2}, 2048, 'test', 'log')
            disks = [(image, '/dev/sda', 2048, ranges)]
            before = installer.image_baseline(disks)
            self.assertIsNone(installer.image_diagnostics(disks, before, 'test', 'log'))
            self.assertEqual(installer.fingerprint(image), hashlib.sha256(b'x' * 2048).digest())

        self.steps['preflight'].side_effect = check
        with patch.object(time, 'monotonic_ns', side_effect=range(0, 10000, 7)):
            installer.qualify_m3(self.iso, self.test_iso)
        data = self.snapshot()
        inputs = [*self.inputs, *self.firmware]
        size = sum(p.stat().st_size for p in inputs)
        initial = data['preflight_reads']
        self.assertEqual(initial, data['stages'][-1]['image_reads'])
        self.assertEqual([r['path'] for r in initial['ranges']], list(map(str, inputs)))
        self.assertEqual((initial['bytes'], initial['operations']), (size, 2 * len(inputs)))
        self.assertEqual(data['stages'][0]['image_reads'],
                         dict(bytes=0, operations=0, duration_ns=0, ranges=[]))
        stage = data['stages'][1]['image_reads']
        self.assertEqual([(r['region'], r['start'], r['end']) for r in stage['ranges']],
                         [('before root', 0, 512), ('after root', 1536, 2048)] * 2 + [('whole disk', 0, None)])
        self.assertTrue(all(r['complete'] for r in stage['ranges']))
        self.assertEqual((stage['bytes'], stage['operations'], stage['duration_ns']), (4096, 6, 42))
        operations = 4 * len(inputs) + 6
        self.assertEqual(data['image_reads'], dict(bytes=2 * size + 4096, operations=operations,
                                                  duration_ns=operations * 7))

    def test_partial_image_read_failure(self):
        for cause in (OSError('disk error'), KeyboardInterrupt()):
            def check(iso, image):
                disk = MagicMock()
                disk.read.side_effect = [b'abc', cause]
                with patch.object(Path, 'open', return_value=nullcontext(disk)):
                    installer.fingerprint(image)

            self.steps['preflight'].side_effect = check
            with self.subTest(cause=cause), self.assertRaises(SystemExit) as error:
                installer.qualify_m3(self.iso, self.test_iso)
            self.assertIs(error.exception.__cause__, cause)
            data = self.snapshot()
            self.assertEqual((data['status'], data['current_stage'], data['error']),
                             ('FAIL', 'preflight-install', str(cause) or 'KeyboardInterrupt'))
            read, = data['stages'][-1]['image_reads']['ranges']
            self.assertEqual((read['bytes'], read['operations'], read['complete']), (3, 2, False))
            self.assertEqual(data['image_reads']['bytes'], data['preflight_reads']['bytes'] + 3)

    def test_short_range_read(self):
        def check(iso, image):
            image.write_bytes(b'abc')
            installer.range_fingerprint(image, 1, 4, 'after root')

        self.steps['preflight'].side_effect = check
        with self.assertRaisesRegex(SystemExit, 'unexpected EOF in after root at image byte 3'):
            installer.qualify_m3(self.iso, self.test_iso)
        read, = self.snapshot()['stages'][-1]['image_reads']['ranges']
        self.assertEqual((read['bytes'], read['operations'], read['complete']), (2, 1, False))

    def test_workspace_create_failure(self):
        with patch.object(tempfile, 'TemporaryDirectory', side_effect=OSError('disk full')):
            with self.assertRaisesRegex(SystemExit, '^FAIL M3 workspace-create: disk full'):
                installer.qualify_m3(self.iso, self.test_iso)
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']),
                         ('FAIL', 'workspace-create', 'disk full'))
        failed, = report['stages']
        self.assertEqual((failed['name'], failed['status'], failed['error']),
                         ('workspace-create', 'FAIL', 'disk full'))
        for name, step in self.steps.items():
            if name != 'm3_preflight':
                step.assert_not_called()
        self.assertNotIn('PASS M3', self.output.getvalue())

    def deny_cleanup(self, prefix='installer-uefi-'):
        cleanup = tempfile.TemporaryDirectory.cleanup

        def remove(workspace):
            # Release the real directory and its finalizer before simulating an error.
            cleanup(workspace)
            if Path(workspace.name).name.startswith(prefix):
                raise OSError('remove denied')

        return patch.object(tempfile.TemporaryDirectory, 'cleanup', autospec=True, side_effect=remove)

    def test_scenario_cleanup_failures(self):
        cases = [
            ('desktop-boot', 'desktop_boot', {}, '', 'installer-uefi-', 1),
            ('desktop-uefi', 'desktop_boot', {'editor': True}, '', 'installer-uefi-', 1),
            ('cli-from-desktop', 'cli_from_desktop', {'cli_profile': True}, '-cli-from-desktop', 'installer-uefi-', 1),
            ('gui-cli-boot', 'boot_installed_cli', {'gui': True}, '-gui', 'installer-gui-cli-', 1),
            ('gui-desktop-boot', 'boot_installed_desktop', {'gui': True}, '-gui', 'installer-gui-desktop-', 2),
            ('interruption', 'interruption', {'test_iso': self.test_iso}, '', 'installer-interruption-', 4),
        ]
        for (stage, step, options, suffix, prefix, count), failed in product(cases, (False, True)):
            with self.subTest(stage=stage, failed=failed), redirect_stderr(StringIO()) as stderr, \
                    patch.multiple(installer, desktop_boot=DEFAULT, cli_from_desktop=DEFAULT,
                                   gui_install=DEFAULT, verify_all_from_iso=DEFAULT,
                                   boot_installed_cli=DEFAULT, boot_installed_desktop=DEFAULT) as steps:
                steps['gui_install'].return_value = ('guid', None)
                steps['interruption'] = self.steps['interruption']
                build = self.test_iso.parent if stage == 'interruption' else self.iso.parent
                if 'desktop' in stage and step != 'cli_from_desktop':
                    log = Path(tempfile.mkdtemp(prefix='desktop-uefi-', dir=build)) / 'first.ppm'
                else:
                    log = build / f'installer-{stage}-{failed}.log'
                cause = RuntimeError('guest stopped')

                def run(*args, **kwargs):
                    log.write_bytes(b'evidence')
                    if failed:
                        raise cause

                steps[step].side_effect = run
                reason = 'guest stopped' if failed else 'remove denied'
                with self.deny_cleanup(prefix) as cleanup, \
                        self.assertRaisesRegex(SystemExit, f'^FAIL M3 {stage}: {reason}') as error:
                    installer.qualify_m3(self.iso, **options)
                cleaned = [Path(c.args[0].name) for c in cleanup.call_args_list]
                self.assertEqual(len(cleaned), count)
                self.assertEqual(len(set(cleaned)), count)
                self.assertFalse(any(path.exists() for path in cleaned))
                if failed:
                    self.assertIs(error.exception.__cause__, cause)
                    self.assertIn(f'M3 workspace-cleanup {cleaned[-1]}: remove denied', stderr.getvalue())
                report = json.loads((self.iso.parent / f'm3-report{suffix}.json').read_text())
                self.assertEqual((report['status'], report['current_stage'], report['error']),
                                 ('FAIL', stage, reason))
                self.assertEqual(report['stages'][-1]['artifacts'], [str(log)])
                self.assertEqual(log.read_bytes(), b'evidence')
                self.assertNotIn('PASS M3', self.output.getvalue())

    def test_workspace_cleanup_failure(self):
        self.steps['preflight'].side_effect = self.preflight
        with self.deny_cleanup() as cleanup:
            with self.assertRaisesRegex(SystemExit, '^FAIL M3 workspace-cleanup: remove denied'):
                installer.qualify_m3(self.iso, self.test_iso)
        cleanup.assert_called_once()
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']),
                         ('FAIL', 'workspace-cleanup', 'remove denied'))
        stages = report['stages']
        self.assertEqual([s['name'] for s in stages[-2:]], ['uefi', 'workspace-cleanup'])
        self.assertTrue(all(s['status'] == 'PASS' for s in stages[:-1]))
        self.assertEqual(stages[1]['artifacts'], [str(self.iso.parent / 'installer-first.log')])
        self.assertEqual((stages[-1]['status'], stages[-1]['error']), ('FAIL', 'remove denied'))
        for name in ('incomplete_inventory_install', 'failures', 'interruption'):
            self.steps[name].assert_not_called()
        self.assertNotIn('PASS M3', self.output.getvalue())

    def test_workspace_cleanup_preserves_inspect_failure(self):
        log = self.iso.parent / 'installer-inspect.log'
        cause = RuntimeError('inspection stopped')

        def inspect(*args):
            log.touch()
            raise cause

        self.steps['inspect'].side_effect = inspect
        with self.deny_cleanup() as cleanup:
            with redirect_stderr(StringIO()) as stderr, self.assertRaises(SystemExit) as error:
                installer.qualify_m3(self.iso, self.test_iso)
        cleanup.assert_called_once()
        self.assertRegex(stderr.getvalue(), 'M3 workspace-cleanup .*: remove denied')
        self.assertIs(error.exception.__cause__, cause)
        message = str(error.exception)
        self.assertTrue(message.startswith('FAIL M3 inspect: inspection stopped\n'))
        self.assertIn(f'Logs:\n{log}\n', message)
        self.assertNotIn('remove denied', message)
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']),
                         ('FAIL', 'inspect', 'inspection stopped'))
        self.assertEqual([(s['name'], s['status']) for s in report['stages']],
                         [('workspace-create', 'PASS'), ('preflight-install', 'PASS'), ('inspect', 'FAIL')])
        self.assertEqual(report['stages'][-1]['artifacts'], [str(log)])
        self.steps['inspect_from_iso'].assert_not_called()
        self.steps['incomplete_inventory_install'].assert_not_called()
        self.assertNotIn('PASS M3', self.output.getvalue())

    def test_inspect_artifacts(self):
        build = self.iso.parent
        paths = [build / f'installer-{name}.{suffix}' for name in ('old', 'new') for suffix in ('log', 'json')]
        for path in paths[:2]:
            path.write_text('old')
            os.utime(path, (1, 1))

        snapshots = []

        def inspect(*args):
            snapshots.append(self.snapshot())
            for path in paths:
                path.write_text('new')
            (build / 'installer-other.img').touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['inspect'].side_effect = inspect
        self.assertCountEqual(self.failure('inspect'), map(str, paths))
        running, = snapshots
        self.assertEqual((running['status'], running['current_stage']), ('RUNNING', 'inspect'))
        self.assertEqual(running['stages'][-1]['status'], 'RUNNING')
        self.assertIsNone(running['stages'][-1]['duration_s'])
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']),
                         ('FAIL', 'inspect', 'stopped'))
        self.assertEqual(report['duration_s'], 1.75)
        created, first, failed = report['stages']
        self.assertEqual([created, first], running['stages'][:2])
        self.assertFalse(self.steps['preflight'].call_args.args[1].parent.exists())
        self.assertEqual(first['artifacts'], [str(build / 'installer-first.log')])
        self.assertEqual((failed['status'], failed['duration_s'], failed['error']), ('FAIL', 0.5, 'stopped'))
        self.assertCountEqual(failed['artifacts'], map(str, paths))
        self.assertEqual(self.output.getvalue().splitlines(), [
            'RUN M3 workspace-create', 'DONE M3 workspace-create: 0.000s',
            'RUN M3 preflight-install', 'DONE M3 preflight-install: 1.250s', 'RUN M3 inspect'])

    def test_no_artifacts(self):
        self.steps['preflight'].side_effect = self.preflight
        self.steps['inspect'].side_effect = self.stop
        self.assertEqual(self.failure('inspect'), ['none'])

    def test_interruption_directory(self):
        snapshots = []

        def preflight(*args):
            self.preflight(*args)
            (self.test_iso.parent / 'installer-earlier.log').touch()

        def interruption(iso, *args):
            snapshots.append(self.snapshot())
            for medium in (iso, self.iso):
                (medium.parent / 'installer-stop.json').touch()
            self.stop()

        self.steps['preflight'].side_effect = preflight
        self.steps['interruption'].side_effect = interruption
        expected = [str(self.test_iso.parent / 'installer-stop.json')]
        self.assertEqual(self.failure('interruption'), expected)
        stages = self.snapshot()['stages']
        self.assertEqual(stages[:-1], snapshots[0]['stages'][:-1])
        self.assertEqual(stages[1]['artifacts'], [str(self.iso.parent / 'installer-first.log')])
        self.assertEqual(stages[-1]['artifacts'], expected)

    def test_verify_esp_reuses_installation(self):
        log = self.iso.parent / 'partitions-installer-verify-esp-config.log'

        def verify(iso, image, parts):
            log.touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['verify_esp'].side_effect = verify
        self.assertEqual(self.failure('verify-esp'), [str(log)])
        self.steps['preflight'].assert_called_once()
        image = self.steps['preflight'].call_args.args[1]
        for step in ('verify_content', 'verify_esp'):
            self.steps[step].assert_called_once_with(self.iso, image, self.steps['inspect'].return_value)
        content, esp = self.snapshot()['stages'][-2:]
        self.assertEqual((content['name'], content['status']), ('verify-content', 'PASS'))
        self.assertEqual((esp['name'], esp['status'], esp['duration_s'], esp['artifacts']),
                         ('verify-esp', 'FAIL', 0.5, [str(log)]))
        self.steps['rescue_variants'].assert_not_called()

    def test_verify_all_failure(self):
        artifacts = [self.iso.parent / f'partitions-installer-verify-all-{case}.{suffix}'
                     for case in ('valid', 'esp', 'root', 'both') for suffix in ('log', 'json')]

        def verify(*args):
            for path in artifacts:
                path.touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['verify_all'].side_effect = verify
        self.assertCountEqual(self.failure('verify-all'), map(str, artifacts))
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage']), ('FAIL', 'verify-all'))
        failed = report['stages'][-1]
        self.assertEqual((failed['name'], failed['status'], failed['duration_s']), ('verify-all', 'FAIL', 0.5))
        self.assertCountEqual(failed['artifacts'], map(str, artifacts))
        self.steps['duplicate_root_inspection'].assert_not_called()
        self.steps['boot_check'].assert_not_called()

    def test_duplicate_root_inspection_failure(self):
        stage = 'duplicate-root-inspection'
        artifacts = [self.iso.parent / f'partitions-installer-{stage}-{case}.{suffix}'
                     for case in ('unique', 'duplicate') for suffix in ('log', 'json')]

        def inspect(*args):
            for path in artifacts:
                path.touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['duplicate_root_inspection'].side_effect = inspect
        self.assertCountEqual(self.failure(stage), map(str, artifacts))
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage']), ('FAIL', stage))
        failed = report['stages'][-1]
        self.assertEqual((failed['name'], failed['status'], failed['error']), (stage, 'FAIL', 'stopped'))
        self.assertCountEqual(failed['artifacts'], map(str, artifacts))
        self.steps['rescue_variants'].assert_not_called()
        self.steps['boot_check'].assert_not_called()

    def test_incomplete_inventory_failure_before_persistence(self):
        log = self.iso.parent / 'uefi-4cpu-installer-inventory-extended.log'

        def rescue(*args):
            log.touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['incomplete_inventory_rescue'].side_effect = rescue
        self.assertEqual(self.failure('incomplete-inventory-rescue'), [str(log)])
        self.steps['preflight'].assert_called_once()
        image = self.steps['preflight'].call_args.args[1]
        self.steps['incomplete_inventory_rescue'].assert_called_once_with(
            self.iso.parent, image, image.parent, self.steps['inspect'].return_value, *self.firmware)
        failed = self.snapshot()['stages'][-1]
        self.assertEqual((failed['name'], failed['status'], failed['artifacts']),
                         ('incomplete-inventory-rescue', 'FAIL', [str(log)]))
        self.steps['boot_check'].assert_not_called()

    def test_incomplete_inventory_install_failure(self):
        artifacts = [self.iso.parent / f'partitions-installer-inventory-install-{case}.{suffix}'
                     for case in ('primary', 'extended') for suffix in ('log', 'json')]

        def install(iso, folder):
            self.assertEqual(iso, self.iso)
            self.assertNotEqual(folder, self.steps['preflight'].call_args.args[1].parent)
            for path in artifacts:
                path.touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['incomplete_inventory_install'].side_effect = install
        stage = 'incomplete-inventory-install'
        self.assertCountEqual(self.failure(stage), map(str, artifacts))
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']), ('FAIL', stage, 'stopped'))
        previous, failed = report['stages'][-2:]
        self.assertEqual((previous['name'], previous['status']), ('workspace-cleanup', 'PASS'))
        self.assertEqual((failed['name'], failed['status'], failed['error']), (stage, 'FAIL', 'stopped'))
        self.assertCountEqual(failed['artifacts'], map(str, artifacts))
        self.steps['failures'].assert_not_called()
        self.steps['interruption'].assert_not_called()

    def test_success(self):
        def independent_install(iso, folder):
            image = self.steps['preflight'].call_args.args[1]
            self.assertFalse(image.parent.exists())

        self.steps['preflight'].side_effect = self.preflight
        self.steps['incomplete_inventory_install'].side_effect = independent_install
        installer.qualify_m3(self.iso, self.test_iso)
        lines = self.output.getvalue().splitlines()
        stages = [line.removeprefix('RUN M3 ') for line in lines if line.startswith('RUN M3 ')]
        self.assertEqual(stages[:2], ['workspace-create', 'preflight-install'])
        content = stages.index('verify-content')
        self.assertEqual(stages[content + 1:content + 5],
                         ['verify-esp', 'verify-all', 'duplicate-root-inspection', 'commit-rescue'])
        self.steps['preflight'].assert_called_once()
        image = self.steps['preflight'].call_args.args[1]
        self.steps['verify_all'].assert_called_once_with(self.iso, image, self.steps['inspect'].return_value)
        self.steps['duplicate_root_inspection'].assert_called_once_with(
            self.iso, image, self.steps['inspect'].return_value)
        inventory = stages.index('incomplete-inventory-rescue')
        self.assertEqual((stages[inventory - 1], stages[inventory + 1]), ('duplicate-root-rescue', 'power-loss'))
        self.assertEqual(stages[inventory + 2], 'power-loss-fsync')
        args = (self.iso.parent, image, image.parent, self.steps['inspect'].return_value, *self.firmware)
        self.assertEqual(self.steps['power_loss'].call_args_list, [call(*args), call(*args, fsync=True)])
        self.steps['boot_check'].assert_called_once_with(
            self.iso.parent, image, image.parent, self.steps['inspect'].return_value, *self.firmware,
            check_document=installer.check_cli_document,
            check_settings_directory=installer.check_cli_settings_directory)
        self.assertEqual(stages[-6:], ['uefi', 'workspace-cleanup', 'incomplete-inventory-install',
                                       'failures', 'interruption', 'input-integrity'])
        self.steps['incomplete_inventory_install'].assert_called_once()
        self.assertEqual(lines[1:-1:2], [f'DONE M3 {name}: {1.25 if name == "preflight-install" else 0:.3f}s'
                                         for name in stages])
        self.assertEqual(lines[-1], f"PASS M3: {', '.join(stages)} (total: 1.250s)")
        report = self.snapshot()
        self.assertEqual((report['version'], report['revision'], report['status']), (1, 'abc123', 'PASS'))
        self.assertIsNone(report['current_stage'])
        self.assertIsNone(report['error'])
        self.assertEqual(report['duration_s'], 1.25)
        for role, path in [('cli', self.iso), ('interruption', self.test_iso)]:
            self.assertEqual(report['isos'][role], {'path': str(path),
                                                    'sha256': hashlib.sha256(path.read_bytes()).hexdigest()})
            for kind, name in [('kernel', 'szpontos-kernel'), ('initramfs', 'initramfs.tar')]:
                reference = path.parent / name
                self.assertEqual(report['references'][role][kind], {
                    'path': str(reference), 'sha256': hashlib.sha256(reference.read_bytes()).hexdigest()})
        self.assertEqual([s['name'] for s in report['stages']], stages)
        self.assertTrue(all(s['status'] == 'PASS' for s in report['stages']))
        self.assertTrue(all(not s['artifacts'] for s in report['stages'] if s['name'] != 'preflight-install'))

    def assert_input_failure(self, path, *, blocked=False):
        status, stage = ('BLOCKED', 'preflight') if blocked else ('FAIL', 'input-integrity')
        with self.assertRaisesRegex(SystemExit, f'^{status} M3 {stage}:') as error:
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertIn(str(path), str(error.exception))
        self.assertNotIn('PASS M3', self.output.getvalue())
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage']), (status, stage))
        self.assertIn(str(path), report['error'])
        if blocked:
            self.assertEqual(report['stages'], [])
            self.steps['preflight'].assert_not_called()
        else:
            failed = report['stages'][-1]
            self.assertEqual((failed['name'], failed['status'], failed['error']), (stage, status, report['error']))

    def test_same_size_input_change(self):
        for path in [*self.inputs, *self.firmware]:
            with self.subTest(path=path):
                original = path.read_bytes()
                self.steps['interruption'].side_effect = lambda *args: path.write_bytes(original[::-1])
                self.assert_input_failure(path)
                self.assertIn('SHA-256 changed', self.snapshot()['error'])
                path.write_bytes(original)

    def test_removed_input_keeps_initial_digest(self):
        path = self.test_iso.parent / 'initramfs.tar'
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        self.steps['interruption'].side_effect = lambda *args: path.unlink()
        self.assert_input_failure(path)
        self.assertEqual(self.snapshot()['references']['interruption']['initramfs']['sha256'], digest)

    def test_removed_firmware_keeps_initial_digest(self):
        for key, path in zip(('OVMF_CODE', 'OVMF_VARS'), self.firmware):
            with self.subTest(key=key):
                original = path.read_bytes()
                self.steps['interruption'].side_effect = lambda *args: path.unlink()
                self.assert_input_failure(path)
                self.assertEqual(self.snapshot()['firmware'][key], {
                    'path': str(path), 'sha256': hashlib.sha256(original).hexdigest()})
                path.write_bytes(original)

    def test_unavailable_firmware_blocks_scenarios(self):
        for key, path in zip(('OVMF_CODE', 'OVMF_VARS'), self.firmware):
            with self.subTest(key=key):
                original = path.read_bytes()
                path.unlink()
                self.assert_input_failure(path, blocked=True)
                self.assertIsNone(self.snapshot()['firmware'][key]['sha256'])
                path.write_bytes(original)

    def test_missing_reference_blocks_preflight(self):
        path = self.iso.parent / 'szpontos-kernel'
        path.unlink()
        self.assert_input_failure(path, blocked=True)

    def assert_unsafe_report(self, iso, test_iso, reason):
        with patch.object(tempfile, 'TemporaryDirectory') as workspace, \
                patch.object(tempfile, 'NamedTemporaryFile') as temporary, \
                patch.object(installer, 'Guest') as guest, \
                self.assertRaisesRegex(SystemExit, f'^BLOCKED M3 preflight: .*{reason}') as error:
            installer.qualify_m3(iso, test_iso)
        self.assertIn(str(self.report), str(error.exception))
        self.steps['m3_preflight'].assert_not_called()
        workspace.assert_not_called()
        temporary.assert_not_called()
        guest.assert_not_called()
        self.assertFalse(list(self.report.parent.glob('.m3-report-*')))

    def test_report_is_main_iso(self):
        self.report.write_bytes(b'ISO\x00payload')
        for other in (None, self.test_iso):
            with self.subTest(other=other):
                self.assert_unsafe_report(self.report, other, 'conflicts with input')
                self.assertEqual(self.report.read_bytes(), b'ISO\x00payload')

    def test_future_report_aliases(self):
        alias = self.iso.parent.parent / 'alias'
        alias.symlink_to(self.iso.parent, target_is_directory=True)
        self.test_iso.unlink()
        self.test_iso.symlink_to(alias / self.report.name)
        for path in (alias / self.report.name, self.test_iso.parent / '..' / 'cli' / self.report.name,
                     self.test_iso):
            with self.subTest(path=path):
                self.assert_unsafe_report(self.iso, path, 'conflicts with input')
                self.assertFalse(self.report.exists())

    def test_report_shares_input_inode(self):
        for path in self.inputs:
            with self.subTest(path=path):
                self.report.hardlink_to(path)
                self.assert_unsafe_report(self.iso, self.test_iso, 'conflicts with input')
                self.assertTrue(self.report.samefile(path))
                self.report.unlink()

    def test_report_symlink_and_non_regular_targets(self):
        for target in (self.iso, self.iso.parent / 'missing'):
            self.report.symlink_to(target)
            self.assert_unsafe_report(self.iso, self.test_iso, 'regular file')
            self.assertEqual(self.report.readlink(), target)
            self.report.unlink()
        os.mkfifo(self.report)
        self.assert_unsafe_report(self.iso, self.test_iso, 'regular file')
        self.assertTrue(self.report.is_fifo())

    def test_report_identity_unavailable(self):
        self.report.write_bytes(b'previous')
        original = Path.stat

        def denied(path, **kwargs):
            if path == inaccessible:
                raise PermissionError('metadata denied')
            return original(path, **kwargs)

        for inaccessible in (self.report, self.inputs[-1]):
            with self.subTest(path=inaccessible), patch.object(Path, 'stat', denied):
                self.assert_unsafe_report(self.iso, self.test_iso, 'identity.*metadata denied')
                self.assertEqual(self.report.read_bytes(), b'previous')

    def test_interrupt_firmware_collision_check(self):
        self.report.write_bytes(b'firmware input')
        self.steps['m3_preflight'].return_value = self.firmware[0], self.report
        check = installer.check_m3_report

        def interrupt(report, paths):
            if paths is self.steps['m3_preflight'].return_value:
                raise KeyboardInterrupt
            check(report, paths)

        with patch.object(installer, 'check_m3_report', interrupt), \
                patch.object(installer.M3Report, '_publish') as publish, self.assertRaises(KeyboardInterrupt):
            installer.qualify_m3(self.iso, self.test_iso)
        publish.assert_not_called()
        self.assertEqual(self.report.read_bytes(), b'firmware input')
        self.steps['preflight'].assert_not_called()

    def test_interrupt_fingerprint(self):
        fingerprint = installer.fingerprint
        cause = KeyboardInterrupt()

        def read(path):
            if path == self.firmware[1]:
                raise cause
            return fingerprint(path)

        with patch.object(installer, 'fingerprint', read), \
                self.assertRaisesRegex(SystemExit, '^BLOCKED M3 preflight: KeyboardInterrupt') as error:
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertIs(error.exception.__cause__, cause)
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error'], report['stages']),
                         ('BLOCKED', 'preflight', 'KeyboardInterrupt', []))
        self.assertEqual(report['isos']['cli']['sha256'], fingerprint(self.iso).hex())
        self.assertEqual(report['firmware']['OVMF_CODE']['sha256'], fingerprint(self.firmware[0]).hex())
        self.assertIsNone(report['firmware']['OVMF_VARS']['sha256'])
        self.steps['preflight'].assert_not_called()
        installer.qualify_m3(self.iso, self.test_iso)
        self.assertEqual(self.snapshot()['status'], 'PASS')

    def test_interrupt_final_artifact_scan(self):
        cause = KeyboardInterrupt()
        self.steps['preflight'].side_effect = self.preflight
        logs = installer.M3Report._logs

        def scan(report, directory):
            if self.steps['preflight'].called:
                raise cause
            return logs(report, directory)

        with patch.object(installer.M3Report, '_logs', scan), \
                self.assertRaisesRegex(SystemExit, '^FAIL M3 preflight-install: KeyboardInterrupt') as error:
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertIs(error.exception.__cause__, cause)
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage'], report['error']),
                         ('FAIL', 'preflight-install', 'KeyboardInterrupt'))
        first, failed = report['stages']
        self.assertEqual(first['status'], 'PASS')
        self.assertEqual((failed['name'], failed['status'], failed['error'], failed['duration_s']),
                         ('preflight-install', 'FAIL', 'KeyboardInterrupt', 1.25))
        self.steps['inspect'].assert_not_called()
        self.assertFalse(self.steps['preflight'].call_args.args[1].parent.exists())
        installer.qualify_m3(self.iso, self.test_iso)
        self.assertEqual(self.snapshot()['status'], 'PASS')

    def test_reference_read_error(self):
        path = self.test_iso.parent / 'szpontos-kernel'
        fingerprint = installer.fingerprint

        def read(candidate):
            if candidate == path and (blocked or self.steps['interruption'].called):
                raise PermissionError('read denied')
            return fingerprint(candidate)

        for blocked in (True, False):
            with self.subTest(blocked=blocked), patch.object(installer, 'fingerprint', side_effect=read):
                self.assert_input_failure(path, blocked=blocked)
                self.assertIn('read denied', self.snapshot()['error'])

    def test_blocked_replaces_previous_run(self):
        installer.qualify_m3(self.iso, self.test_iso)
        snapshots = []

        def blocked(*args):
            snapshots.append(self.snapshot())
            raise SystemExit('BLOCKED M3 preflight: missing OVMF')

        with patch.object(installer, 'm3_check_media', side_effect=blocked), \
                self.assertRaisesRegex(SystemExit, 'missing OVMF'):
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertEqual(snapshots[0]['stages'], [])
        report = self.snapshot()
        self.assertEqual((report['status'], report['current_stage']), ('BLOCKED', 'preflight'))
        self.assertIn('missing OVMF', report['error'])
        self.assertEqual(report['stages'], [])
        self.assertIsNone(report['isos']['cli']['sha256'])

    def test_failed_replace_preserves_stage_failure_and_snapshot(self):
        log = self.iso.parent / 'installer-inspect.log'
        cause = RuntimeError('inspection stopped')
        snapshots = []

        def inspect(*args):
            snapshots.append(self.snapshot())
            log.touch()
            self.enterContext(patch.object(os, 'replace', side_effect=OSError('replace failed')))
            raise cause

        self.steps['inspect'].side_effect = inspect
        with redirect_stderr(StringIO()) as stderr, self.assertRaises(SystemExit) as error:
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertIs(error.exception.__cause__, cause)
        message = str(error.exception)
        self.assertTrue(message.startswith('FAIL M3 inspect: inspection stopped\n'))
        self.assertIn(f'Logs:\n{log}\nPassed: workspace-create, preflight-install', message)
        self.assertIn(f'FAIL report {self.report}: replace failed', stderr.getvalue())
        self.assertEqual(self.snapshot(), snapshots[0])
        self.assertFalse(list(self.iso.parent.glob('.m3-report-*')))

    def fail_report_write(self, status):
        dump = json.dump

        def write(report, stream, **kwargs):
            if report['status'] == status:
                stream.write('{')
                raise OSError('disk full')
            dump(report, stream, **kwargs)

        return patch.object(json, 'dump', write)

    def test_failed_write_preserves_preflight_failure(self):
        for cause in (SystemExit('BLOCKED M3 preflight: missing OVMF'), OSError('missing OVMF'), KeyboardInterrupt()):
            with self.subTest(cause=cause), self.fail_report_write('BLOCKED'), redirect_stderr(StringIO()) as stderr:
                with patch.object(installer, 'm3_check_media', side_effect=cause), self.assertRaises(SystemExit) as error:
                    installer.qualify_m3(self.iso, self.test_iso)
                reason = 'KeyboardInterrupt' if isinstance(cause, KeyboardInterrupt) else 'missing OVMF'
                self.assertEqual(str(error.exception), f'BLOCKED M3 preflight: {reason}')
                self.assertIs(error.exception if isinstance(cause, SystemExit) else error.exception.__cause__, cause)
                self.assertIn(f'BLOCKED report {self.report}: disk full', stderr.getvalue())
                self.assertEqual(self.snapshot()['status'], 'RUNNING')
                self.assertFalse(list(self.iso.parent.glob('.m3-report-*')))

    def test_failed_pass_write_fails_qualification(self):
        with self.fail_report_write('PASS'), self.assertRaisesRegex(OSError, 'disk full'):
            installer.qualify_m3(self.iso, self.test_iso)
        self.assertNotIn('PASS M3', self.output.getvalue())
        self.assertEqual(self.snapshot()['status'], 'RUNNING')
        self.assertFalse(list(self.iso.parent.glob('.m3-report-*')))


if __name__ == '__main__':
    uefi_tools.require_tools('m3-host')
    unittest.main()

#!/usr/bin/env python3
"""Host-only diagnostics tests with an isolated PATH and QEMU prefix."""
from contextlib import redirect_stderr, redirect_stdout
import fcntl
import io
from itertools import product
import json
import os
from pathlib import Path
import runpy
import select
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch

import disk_test
import make_ext2_disk
import run_installer_qemu
import uefi_tools


class ToolTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name).resolve()
        self.bin = root / "bin"
        self.sbin = root / "sbin"
        self.descriptors = root / "share/kvm/firmware"
        for directory in (self.bin, self.sbin, self.descriptors):
            directory.mkdir(parents=True)
        for name in ("readelf sgdisk mcopy mkfs.fat fsck.fat mke2fs e2fsck debugfs dumpe2fs "
                     "mtype mdir qemu-system-x86_64 git sfdisk cc cp dd").split():
            (self.bin / name).touch(mode=0o755)
        self.code, self.variables = root / "code.fd", root / "vars.fd"
        for path in (self.code, self.variables):
            path.write_bytes(b"firmware")
        self.descriptor = {
            "interface-types": ["uefi"], "targets": [{"architecture": "x86_64"}],
            "mapping": {"executable": {"filename": str(self.code)},
                        "nvram-template": {"filename": str(self.variables)}},
        }
        for change in (patch.dict(os.environ, {"PATH": str(self.bin)}, clear=True),
                       patch.object(uefi_tools, "STANDARD_PATH", str(self.sbin))):
            change.start()
            self.addCleanup(change.stop)

    def check(self, profile, status=0):
        output = io.StringIO()
        with patch("sys.argv", ["uefi_tools.py", "--profile", profile]), \
                redirect_stderr(output), redirect_stdout(output):
            try:
                uefi_tools.main()
                code = 0
            except SystemExit as exc:
                code = exc.code
        self.assertEqual(code, status, output.getvalue())
        return output.getvalue()

    def test_persistent_installer(self):
        directory = self.bin.parent / "vm,1"
        iso = self.bin.parent / "cli,1.iso"
        iso.write_bytes(b'live')
        (self.descriptors / "q35.json").write_text(json.dumps(self.descriptor))

        def launch(*options):
            with patch("sys.argv", ["launcher", str(directory), *options]), \
                    patch("os.execv") as execute, redirect_stdout(io.StringIO()):
                run_installer_qemu.main()
            return execute.call_args.args[1]

        with self.assertRaises(SystemExit):
            launch()
        self.assertFalse(directory.exists())
        live = launch("--iso", str(iso))
        self.assertEqual(live[live.index('-display') + 1], 'none')
        gui_live = launch('--desktop', '--iso', str(iso))
        gui_disk = launch('--desktop')
        for command in (live, gui_live):
            self.assertTrue(any('cli,,1.iso' in arg for arg in command))
            self.assertTrue(any('vm,,1/installer.serial.log' in arg for arg in command))
        for name in ('installer.serial.log', 'installed.serial.log'):
            (directory / name).write_bytes(b'previous boot')
        for command in (gui_live, gui_disk):
            self.assertEqual(command[command.index('-display') + 1], 'default')
            self.assertEqual(command[command.index('-vga') + 1], 'virtio')
            self.assertIn('q35,i8042=on', command)
            self.assertTrue(any('vm,,1/system.raw' in arg for arg in command))
        self.assertTrue(any('ide-cd' in arg and 'bootindex=1' in arg for arg in gui_live))
        self.assertFalse(any('ide-cd' in arg or 'media=cdrom' in arg for arg in gui_disk))
        self.assertTrue(any("ide-cd" in arg and "bootindex=1" in arg for arg in live))
        disk = directory / "system.raw"
        variables = directory / "OVMF_VARS.fd"
        self.assertEqual(disk.stat().st_size, 12 << 30)
        self.assertEqual(variables.read_bytes(), self.variables.read_bytes())
        with disk.open("r+b") as image:
            image.seek(-4, 2)
            image.write(b"data")
        variables.write_bytes(b"modified")
        launch("--iso", str(iso))
        launch("--desktop", "--iso", str(iso))
        iso.unlink()
        launch("--desktop")
        installed = launch()
        self.assertTrue(any('vm,,1/installed.serial.log' in arg for arg in installed))
        self.assertFalse(any("ide-cd" in arg or str(iso) in arg for arg in installed))
        self.assertTrue(any("vm,,1/system.raw" in arg and arg in live for arg in installed))
        with disk.open("rb") as image:
            image.seek(-4, 2)
            self.assertEqual(image.read(), b"data")
        self.assertEqual(variables.read_bytes(), b"modified")
        self.assertEqual(self.variables.read_bytes(), b"firmware")

    def test_local_paths_in_installer_command(self):
        work = self.bin.parent / 'local, files'
        work.mkdir()
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(work)
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        iso = Path('file:live, image.iso')
        iso.write_bytes(b'installer')
        Path('live, image.iso').write_bytes(b'other')
        machine = Path('file:vm')
        for directory, marker in ((machine, b'expected'), (Path('vm'), b'neighbor')):
            directory.mkdir()
            with (directory / 'system.raw').open('wb') as disk:
                disk.write(marker)
                disk.truncate(run_installer_qemu.DISK_SIZE)
            (directory / 'OVMF_VARS.fd').write_bytes(marker)

        def encoded(path):
            return str(work / path).replace(',', ',,')

        def check_command(qemu, command):
            fd = os.open(machine, os.O_RDONLY | os.O_DIRECTORY)
            try:
                with self.assertRaises(BlockingIOError):
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            finally:
                os.close(fd)
            drives = [command[i + 1] for i, arg in enumerate(command) if arg == '-drive']
            expected = [encoded(self.code), encoded(machine / 'OVMF_VARS.fd'),
                        encoded(machine / 'system.raw') + ',file.locking=on']
            if live:
                expected.append(encoded(iso))
            self.assertCountEqual([drive.split(',file=', 1)[1] for drive in drives], expected)
            log = machine / ('installer.serial.log' if live else 'installed.serial.log')
            self.assertIn(f',logfile={encoded(log)},logappend=on', command[command.index('-chardev') + 1])

        for desktop, live in product((False, True), repeat=2):
            argv = ['launcher', str(machine)]
            if desktop:
                argv.append('--desktop')
            if live:
                argv.extend(['--iso', str(iso)])
            with self.subTest(desktop=desktop, live=live), patch('sys.argv', argv), \
                    patch('os.execv', side_effect=check_command) as execute, redirect_stdout(io.StringIO()):
                run_installer_qemu.main()
                execute.assert_called_once()

    def test_qemu_path_preserves_parent_after_symlink(self):
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(self.bin.parent)
        Path('target/child').mkdir(parents=True)
        Path('link').symlink_to('target/child')
        Path('target/live.iso').write_bytes(b'expected')
        Path('live.iso').write_bytes(b'other')
        path = Path('link/../live.iso')
        argument = Path(uefi_tools.qemu_path(path).replace(',,', ','))
        self.assertTrue(argument.is_absolute())
        self.assertTrue(argument.samefile(path))

    def test_persistent_image_retry_after_io_error(self):
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        create = tempfile.NamedTemporaryFile

        def fail_copy(src, dst):
            dst.write(src.read(2))
            raise OSError('copy failed')

        def faulty_image(**kwargs):
            image = create(**kwargs)
            if failure == 'truncate':
                image.truncate = MagicMock(side_effect=OSError('truncate failed'))
                return image

            def fail_close(*args):
                image.close()
                raise OSError('close failed')

            wrapper = MagicMock()
            wrapper.name = image.name
            wrapper.__enter__.return_value = image
            wrapper.__exit__.side_effect = fail_close
            return wrapper

        def prepare():
            with run_installer_qemu.locked_directory(directory, create=False):
                run_installer_qemu.prepare(directory, self.code, self.variables, iso)

        for name, failure in (('system.raw', 'truncate'), ('system.raw', 'close'),
                              ('OVMF_VARS.fd', 'copy'), ('OVMF_VARS.fd', 'close')):
            with self.subTest(name=name, failure=failure):
                directory = self.bin.parent / f'{name}-{failure}'
                directory.mkdir()
                disk = directory / 'system.raw'
                variables = directory / 'OVMF_VARS.fd'
                previous = {directory / 'installer.serial.log': b'live log',
                            directory / 'installed.serial.log': b'boot log',
                            variables if name == disk.name else disk: b'original'}
                for path, data in previous.items():
                    path.write_bytes(data)
                if disk in previous:
                    os.truncate(disk, run_installer_qemu.DISK_SIZE)
                fault = (patch('shutil.copyfileobj', fail_copy) if failure == 'copy' else
                         patch('tempfile.NamedTemporaryFile', faulty_image))
                with fault, self.assertRaisesRegex(OSError, f'{failure} failed'):
                    prepare()
                self.assertEqual(set(directory.iterdir()), set(previous))
                prepare()
                for path, data in previous.items():
                    expected_size = run_installer_qemu.DISK_SIZE if path == disk else len(data)
                    self.assertEqual(path.stat().st_size, expected_size)
                    with path.open('rb') as src:
                        self.assertEqual(src.read(len(data)), data)
                if name == disk.name:
                    self.assertEqual(disk.stat().st_size, 12 << 30)
                else:
                    self.assertEqual(variables.read_bytes(), self.variables.read_bytes())

    def test_persistent_image_publication_collision(self):
        directory = self.bin.parent / 'vm'
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        disk = directory / 'system.raw'
        link = os.link

        def collide(src, dst, **kwargs):
            disk.write_bytes(b'other installation')
            link(src, dst, **kwargs)

        with run_installer_qemu.locked_directory(directory, create=True), \
                patch('os.link', collide), self.assertRaises(FileExistsError):
            run_installer_qemu.prepare(directory, self.code, self.variables, iso)
        self.assertEqual(list(directory.iterdir()), [disk])
        self.assertEqual(disk.read_bytes(), b'other installation')

    def test_persistent_lock_across_exec(self):
        root = self.bin.parent
        directory = root / 'machines' / 'vm'
        alias = root / 'alias'
        alias.symlink_to(directory.parent)
        iso = root / 'live.iso'
        iso.write_bytes(b'live')
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        # Signal readiness after exec, then stay alive until stdin closes.
        (self.bin / 'qemu-system-x86_64').write_text(
            f'#!{sys.executable}\nimport sys\n'
            'print("started", file=sys.stderr, flush=True)\nsys.stdin.read()\n')
        launcher = [sys.executable, run_installer_qemu.__file__]
        live = ['--iso', str(iso)]

        def run(path, *options):
            return subprocess.run([*launcher, path, *options], stdin=subprocess.DEVNULL,
                                  capture_output=True, text=True, timeout=5)

        for options in (live, ['--desktop']):
            with self.subTest(holder=options), subprocess.Popen(
                    [*launcher, directory, *options], stdin=subprocess.PIPE,
                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True) as holder:
                try:
                    self.assertTrue(select.select([holder.stderr], [], [], 5)[0])
                    self.assertEqual(holder.stderr.readline(), 'started\n')
                    for flags in ([], live, ['--desktop'], ['--desktop', *live]):
                        result = run(alias / 'vm', *flags)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn('Installation directory already in use', result.stderr)
                        self.assertNotIn('started', result.stderr)
                    other = run(root / 'other', *live)
                    self.assertEqual(other.returncode, 0, other.stderr)
                    self.assertEqual(other.stderr, 'started\n')
                finally:
                    holder.kill()
            retry = run(directory)
            self.assertEqual(retry.returncode, 0, retry.stderr)
            self.assertEqual(retry.stderr, 'started\n')

    def test_lock_precedes_preparation_and_releases_on_error(self):
        directory = self.bin.parent / 'vm'
        directory.mkdir()
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, fd)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        result = subprocess.run([sys.executable, run_installer_qemu.__file__, directory, '--iso', iso],
                                capture_output=True, text=True, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('already in use', result.stderr)
        self.assertEqual(list(directory.iterdir()), [])
        fcntl.flock(fd, fcntl.LOCK_UN)
        log = directory / 'installed.serial.log'
        log.symlink_to(self.code)
        self.assert_refused(directory, log, iso)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.assertEqual(list(directory.iterdir()), [log])

    def assert_refused(self, directory, problem, iso=None, *, desktop=False):
        args = ['launcher', str(directory)]
        if desktop:
            args.append('--desktop')
        if iso:
            args.extend(['--iso', str(iso)])
        with patch('sys.argv', args), patch('os.execv') as execute, redirect_stdout(io.StringIO()):
            with self.assertRaises(SystemExit) as error:
                run_installer_qemu.main()
        execute.assert_not_called()
        self.assertIn(str(problem), str(error.exception))
        return str(error.exception)

    def test_empty_machine_directory_and_retry(self):
        scripts = Path(__file__).resolve().parent
        work = self.bin.parent / 'work'
        work.mkdir()
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(work)
        Path('scripts').symlink_to(scripts)
        Path('live.iso').write_bytes(b'live')
        (self.bin / 'python3').symlink_to(sys.executable)
        (self.bin / 'qemu-system-x86_64').write_text('#!/bin/sh\necho "QEMU $@"\n')
        env = dict(PATH=f'{self.bin}:{os.defpath}', OVMF_CODE=str(self.code),
                   OVMF_VARS=str(self.variables))

        def make(target, *settings):
            return subprocess.run(
                ['make', '-f', scripts.parent / 'mk/qemu.mk', '-o', 'iso-cli', '-o', 'live.iso',
                 'ISO_IMAGE=live.iso', 'BUILD_DIR=.', 'OS_NAME=live', target, *settings],
                env=env, capture_output=True, text=True, timeout=5)

        def snapshot():
            return {p: p.read_bytes() if p.is_file() and p.stat().st_size <= 512 else None
                    for p in work.iterdir()}

        Path('cli').mkdir()
        Path('cli/live.iso').write_bytes(b'live')
        message = 'argument directory: provide a non-empty directory path'
        for populated in (False, True):
            if populated:
                Path('system.raw').write_bytes(b'd' * 512)
                Path('OVMF_VARS.fd').write_bytes(b'modified')
                Path('installer.serial.log').write_bytes(b'live log')
                Path('installed.serial.log').write_bytes(b'boot log')
            before = snapshot()
            for desktop, live in product((False, True), repeat=2):
                target = ('run-installer' if live else 'run-installed') + ('-desktop' if desktop else '')
                variable = 'DESKTOP_INSTALLER_DIR' if desktop else 'INSTALLER_DIR'
                flags = (['--desktop'] if desktop else []) + (['--iso', 'live.iso'] if live else [])
                with self.subTest(target=target, populated=populated):
                    errors = io.StringIO()
                    with patch('sys.argv', ['launcher', *flags, '--', '']), redirect_stderr(errors), \
                            patch('shutil.which') as lookup, \
                            patch.object(run_installer_qemu, 'locked_directory') as lock, \
                            self.assertRaises(SystemExit) as exit_status:
                        run_installer_qemu.main()
                    self.assertEqual(exit_status.exception.code, 2)
                    self.assertIn(message, errors.getvalue())
                    lookup.assert_not_called()
                    lock.assert_not_called()
                    self.assertEqual(snapshot(), before)
                    result = make(target, f'{variable}=')
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)
                    self.assertEqual(snapshot(), before)

        os.truncate('system.raw', run_installer_qemu.DISK_SIZE)
        for suffix, variable, default in (('', 'INSTALLER_DIR', 'installer-uefi'),
                                          ('-desktop', 'DESKTOP_INSTALLER_DIR', 'installer-uefi-desktop')):
            for directory in (default, '.', f'Moja maszyna{suffix} $HOME; [1]'):
                settings = [] if directory == default else [f'{variable}={directory}']
                for target in ('run-installer', 'run-installed'):
                    with self.subTest(target=target + suffix, directory=directory):
                        result = make(target + suffix, *settings)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertIn(f'Disk: {Path(directory) / "system.raw"};', result.stdout)
                        self.assertIn('QEMU -M', result.stdout)

    @patch.object(run_installer_qemu, 'DISK_SIZE', 512)
    def test_missing_machine_recovery_and_retry(self):
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        root = self.bin.parent
        makefile = Path(__file__).resolve().parents[1] / 'mk/qemu.mk'
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(root)
        # Exercise the actual Make recipes without building an ISO or starting QEMU.
        (self.bin / 'python3').symlink_to(sys.executable)
        Path('scripts').mkdir()
        Path('scripts/run_installer_qemu.py').write_text('import json, sys\nprint(json.dumps(sys.argv[1:]))\n')

        def make_args(command):
            result = subprocess.run(
                ['make', '-f', makefile, '-o', 'iso-cli', '-o', 'live.iso', 'ISO_IMAGE=live.iso',
                 'BUILD_DIR=build', 'OS_NAME=live', *command[1:]], check=True, capture_output=True,
                text=True, env={'PATH': f'{self.bin}:{os.defpath}'}, timeout=5)
            return json.loads(result.stdout)

        for desktop, target, variable, default in (
            (False, 'run-installer', 'INSTALLER_DIR', 'installer-uefi'),
            (True, 'run-installer-desktop', 'DESKTOP_INSTALLER_DIR', 'installer-uefi-desktop'),
        ):
            flags = ['--desktop'] if desktop else []
            for directory in (Path(default), root / f'''{default} '"$HOME; `pwd` & [1]'''):
                with self.subTest(directory=directory):
                    disk = directory / 'system.raw'
                    variables = directory / 'OVMF_VARS.fd'
                    files = {disk: b'd' * 512, variables: b'modified',
                             directory / 'installer.serial.log': b'live log',
                             directory / 'installed.serial.log': b'boot log'}
                    for missing, reason in ((directory, 'Missing directory'), (disk, 'Missing disk'),
                                            (variables, 'Missing private OVMF variables')):
                        with self.subTest(missing=missing):
                            if missing != directory:
                                missing.unlink()
                            message = self.assert_refused(directory, missing, desktop=desktop)
                            self.assertIn(reason, message)
                            if missing == disk:
                                self.assertIn('directory and your backup', message)
                            command = shlex.split(message.split('\n', 1)[1])
                            self.assertEqual(command, ['make', target, f'{variable}={directory}'])
                            if missing == directory:
                                self.assertFalse(directory.exists())
                                iso = 'live.iso' if desktop else 'build/cli/live.iso'
                                self.assertEqual(make_args(command), [*flags, '--iso', iso, '--', str(directory)])
                                directory.mkdir()
                                for path, data in files.items():
                                    path.write_bytes(data)
                            else:
                                self.assertEqual({p: p.read_bytes() for p in directory.iterdir()},
                                                 {p: data for p, data in files.items() if p != missing})
                                missing.write_bytes(files[missing])
                            with patch('sys.argv', ['launcher', str(directory), *flags]), \
                                    patch('os.execv') as execute, redirect_stdout(io.StringIO()):
                                run_installer_qemu.main()
                                execute.assert_called_once()

    def test_invalid_firmware_refusal_and_retry(self):
        pair = {'OVMF_CODE': self.code, 'OVMF_VARS': self.variables}
        symlink = self.bin.parent / 'symlink.fd'
        symlink.symlink_to(self.code)
        hardlink = self.bin.parent / 'hardlink.fd'
        os.link(self.code, hardlink)
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        live = ['--iso', str(iso)]
        modes = (live, ['--desktop', *live], [], ['--desktop'])

        def launch(options, problems=()):
            with patch('sys.argv', ['launcher', str(directory), *options]), \
                    patch('os.execv') as execute, redirect_stdout(io.StringIO()):
                if problems:
                    with self.assertRaises(uefi_tools.DependencyError) as error:
                        run_installer_qemu.main()
                    execute.assert_not_called()
                    for problem in problems:
                        self.assertIn(problem, str(error.exception))
                else:
                    run_installer_qemu.main()
                    execute.assert_called_once()

        cases = [('code', ('OVMF_CODE',), self.variables),
                 ('vars', ('OVMF_VARS',), self.variables),
                 ('both', tuple(pair), self.variables),
                 ('same', (), self.code), ('symlink', (), symlink), ('hardlink', (), hardlink)]
        for name, empty, template in cases:
            with self.subTest(case=name):
                directory = self.bin.parent / name
                directory.mkdir()
                os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(template))
                for key in empty:
                    pair[key].write_bytes(b'')
                problems = [f'{key}: empty firmware file: {pair[key]}' for key in empty]
                if not empty:
                    problems = ['OVMF_CODE', 'OVMF_VARS', 'same file', str(self.code), str(template)]
                with self.assertRaises(uefi_tools.DependencyError):
                    run_installer_qemu.prepare(directory, self.code, template, iso)
                self.assertEqual(list(directory.iterdir()), [])
                for options in modes:
                    launch(options, problems)
                    self.assertEqual(list(directory.iterdir()), [])

                disk = directory / 'system.raw'
                previous = {disk: b'data', directory / 'OVMF_VARS.fd': b'modified',
                            directory / 'installer.serial.log': b'live log',
                            directory / 'installed.serial.log': b'boot log'}
                for path, data in previous.items():
                    path.write_bytes(data)
                os.truncate(disk, run_installer_qemu.DISK_SIZE)
                before = {path: path.stat() for path in previous}
                for invalid in (problems, ()):
                    if not invalid:
                        os.environ['OVMF_VARS'] = str(self.variables)
                        for key in empty:
                            pair[key].write_bytes(b'firmware')
                    for options in modes:
                        launch(options, invalid)
                        self.assertEqual(set(directory.iterdir()), set(previous))
                        for path, data in previous.items():
                            info = path.stat()
                            self.assertTrue(os.path.samestat(info, before[path]))
                            self.assertEqual(info.st_size, before[path].st_size)
                            self.assertEqual(info.st_mtime_ns, before[path].st_mtime_ns)
                            with path.open('rb') as src:
                                self.assertEqual(src.read(len(data)), data)

    @patch.object(run_installer_qemu, 'DISK_SIZE', 512)
    def test_empty_iso_refusal_and_retry(self):
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        root = self.bin.parent
        iso = root / 'live.iso'
        media = root / 'media.iso'
        iso.symlink_to(media)
        qemu = str(self.bin / 'qemu-system-x86_64')

        for desktop in (False, True):
            with self.subTest(desktop=desktop):
                directory = root / ('desktop' if desktop else 'cli')
                directory.mkdir()
                args = ['launcher', str(directory)] + (['--desktop'] if desktop else [])
                live = [*args, '--iso', str(iso)]
                media.write_bytes(b'')
                for call, params in (
                    (run_installer_qemu.prepare, (directory, self.code, self.variables, iso)),
                    (run_installer_qemu.qemu_command, (qemu, directory, iso, desktop)),
                ):
                    with self.assertRaises(uefi_tools.DependencyError) as error:
                        call(*params)
                    self.assertIn(f'empty ISO file: {iso}', str(error.exception))
                    self.assertEqual(list(directory.iterdir()), [])

                existing = {directory / 'system.raw': b'd' * 512,
                            directory / 'OVMF_VARS.fd': b'modified',
                            directory / 'installer.serial.log': b'live log',
                            directory / 'installed.serial.log': b'boot log'}
                for previous in ({}, existing):
                    for path, data in previous.items():
                        path.write_bytes(data)
                    media.write_bytes(b'')
                    with patch('sys.argv', live), patch('os.execv') as execute, \
                            redirect_stdout(io.StringIO()):
                        with self.assertRaises(uefi_tools.DependencyError) as error:
                            run_installer_qemu.main()
                        execute.assert_not_called()
                        self.assertIn(f'empty ISO file: {iso}', str(error.exception))
                        self.assertEqual({p: p.read_bytes() for p in directory.iterdir()}, previous)
                        media.write_bytes(b'live')
                        run_installer_qemu.main()
                        execute.assert_called_once()
                    self.assertEqual((directory / 'system.raw').stat().st_size, 512)
                    self.assertTrue((directory / 'OVMF_VARS.fd').is_file())
                    for path, data in previous.items():
                        self.assertEqual(path.read_bytes(), data)

    @patch.object(run_installer_qemu, 'DISK_SIZE', 512)
    def test_firmware_iso_refusal_and_retry(self):
        firmware = {'OVMF_CODE': self.code, 'OVMF_VARS': self.variables}
        os.environ.update({role: str(path) for role, path in firmware.items()})
        root = self.bin.parent
        valid = root / 'live.iso'
        valid.write_bytes(self.code.read_bytes())  # Equal contents, distinct files.
        aliases = ('same', 'symlink', 'hardlink')
        for role, alias, desktop, existing in product(firmware, aliases, (False, True), (False, True)):
            with self.subTest(role=role, alias=alias, desktop=desktop, existing=existing):
                name = f'{role}-{alias}-{desktop}-{existing}'
                directory = root / name
                directory.mkdir()
                source = firmware[role]
                iso = root / f'{name}.iso'
                if alias == 'same':
                    iso = source
                elif alias == 'symlink':
                    iso.symlink_to(source)
                else:
                    os.link(source, iso)

                previous = {'system.raw': b'd' * 512, 'OVMF_VARS.fd': b'modified',
                            'installer.serial.log': b'live log',
                            'installed.serial.log': b'boot log'} if existing else {}
                for filename, data in previous.items():
                    (directory / filename).write_bytes(data)
                args = ['launcher', str(directory)] + (['--desktop'] if desktop else [])
                with patch('os.execv') as execute, redirect_stdout(io.StringIO()):
                    with patch('sys.argv', [*args, '--iso', str(iso)]), \
                            self.assertRaises(uefi_tools.DependencyError) as error:
                        run_installer_qemu.main()
                    execute.assert_not_called()
                    message = str(error.exception)
                    self.assertIn(f'ISO ({iso})', message)
                    self.assertIn(f'{role} ({source})', message)
                    self.assertIn('Use a separate installation ISO image', message)
                    self.assertEqual({p.name: p.read_bytes() for p in directory.iterdir()}, previous)
                    with patch('sys.argv', [*args, '--iso', str(valid)]):
                        run_installer_qemu.main()
                    execute.assert_called_once()
                expected = previous or {'system.raw': bytes(512), 'OVMF_VARS.fd': b'firmware'}
                self.assertEqual({p.name: p.read_bytes() for p in directory.iterdir()}, expected)

    def test_invalid_disk_size_and_retry(self):
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        minimum = 12 << 30
        for size in (0, minimum - 512, minimum + 1):
            with self.subTest(size=size):
                directory = self.bin.parent / f'vm-{size}'
                directory.mkdir()
                disk = directory / 'system.raw'
                variables = directory / 'OVMF_VARS.fd'
                disk.write_bytes(b'data' if size else b'')
                os.truncate(disk, size)
                before = disk.stat()
                logs = {directory / 'installer.serial.log': b'live log',
                        directory / 'installed.serial.log': b'boot log'}
                for path, data in logs.items():
                    path.write_bytes(data)
                for media in (iso, None):
                    if media is None:
                        variables.write_bytes(b'modified')
                    message = self.assert_refused(directory, disk, media)
                    self.assertIn(f'{size} bytes', message)
                    self.assertIn('backup', message)
                    self.assertEqual(variables.exists(), media is None)
                    self.assertTrue(os.path.samestat(before, disk.stat()))
                    self.assertEqual(disk.stat().st_size, size)
                    with disk.open('rb') as src:
                        self.assertEqual(src.read(4), b'data' if size else b'')
                    for path, data in logs.items():
                        self.assertEqual(path.read_bytes(), data)

                # Restore a larger image with one extra logical sector.
                with disk.open('wb') as dst:
                    dst.seek(minimum + 512 - 4)
                    dst.write(b'tail')
                for options in (['--iso', str(iso)], ['--desktop']):
                    with patch('sys.argv', ['launcher', str(directory), *options]), \
                            patch('os.execv') as execute, redirect_stdout(io.StringIO()):
                        run_installer_qemu.main()
                    execute.assert_called_once()
                self.assertEqual(variables.read_bytes(), b'modified')
                self.assertEqual(disk.stat().st_size, minimum + 512)
                with disk.open('rb') as src:
                    src.seek(-4, 2)
                    self.assertEqual(src.read(), b'tail')

    def test_unsafe_outputs_before_creation(self):
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        for name in ('system.raw', 'OVMF_VARS.fd', 'installer.serial.log', 'installed.serial.log'):
            for kind in ('symlink', 'dangling', 'hardlink', 'fifo', 'directory', 'input'):
                with self.subTest(name=name, kind=kind):
                    directory = self.bin.parent / f'{name}-{kind}'
                    directory.mkdir()
                    path = directory / name
                    if kind == 'symlink':
                        path.symlink_to(self.code)
                    elif kind == 'dangling':
                        path.symlink_to('missing')
                    elif kind == 'hardlink':
                        os.link(self.bin / 'git', path)
                    elif kind == 'fifo':
                        os.mkfifo(path)
                    elif kind == 'directory':
                        path.mkdir()
                    else:
                        path.write_bytes(b'firmware')
                    self.assert_refused(directory, path, path if kind == 'input' else iso)
                    self.assertEqual(list(directory.iterdir()), [path])
                    if kind == 'input':
                        self.assertEqual(path.read_bytes(), b'firmware')
        self.assertEqual(self.code.read_bytes(), b'firmware')
        self.assertEqual(self.variables.read_bytes(), b'firmware')
        self.assertEqual(iso.read_bytes(), b'live')

    def test_serial_log_collisions(self):
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        directory = self.bin.parent / 'vm'
        directory.mkdir()
        disk = directory / 'system.raw'
        variables = directory / 'OVMF_VARS.fd'
        live = directory / 'installer.serial.log'
        boot = directory / 'installed.serial.log'
        iso = self.bin.parent / 'live.iso'
        for path in (disk, variables, iso):
            path.write_bytes(b'original')
        for log, other in ((live, boot), (boot, live)):
            other.write_bytes(b'previous')
            for target in (disk, variables, self.code, self.variables, iso, other):
                with self.subTest(log=log.name, target=target.name):
                    before = target.read_bytes()
                    os.link(target, log)
                    self.assert_refused(directory, log, iso)
                    self.assert_refused(directory, log)
                    self.assertEqual(target.read_bytes(), before)
                    log.unlink()
            other.unlink()
        disk.unlink()
        variables.write_bytes(b'short')
        self.assert_refused(directory, variables, iso)
        self.assertFalse(disk.exists())
        self.assertEqual(variables.read_bytes(), b'short')

    def test_descriptor_selection(self):
        (self.descriptors / "00.json").write_text("{")
        (self.descriptors / "01.json").write_text(json.dumps(dict(self.descriptor, features=["requires-smm"])))
        (self.descriptors / "02.json").write_text(json.dumps(dict(self.descriptor, targets=[{"architecture": "i386"}])))
        legacy = {"architecture": "x86_64", "machines": ["pc-i440fx-*"]}
        (self.descriptors / "02-legacy.json").write_text(json.dumps(dict(self.descriptor, targets=[legacy])))
        self.assertIn("No suitable", self.check("uefi", 1))
        (self.descriptors / "03.json").write_text(json.dumps(self.descriptor))
        output = self.check("all")
        self.assertIn(f"OVMF_CODE={self.code}", output)
        self.assertIn(f"OVMF_VARS={self.variables}", output)
        self.variables.unlink()
        self.assertIn(str(self.variables), self.check("uefi", 1))

    def write_machines(self, filename, machines, code=None):
        target = {'architecture': 'x86_64'}
        if machines is not None:
            target['machines'] = machines
        with patch.dict(self.descriptor['mapping']['executable'], filename=str(code or self.code)):
            (self.descriptors / filename).write_text(json.dumps(dict(self.descriptor, targets=[target])))

    def test_machine_fast_paths(self):
        with patch('subprocess.run') as run:
            for machines in (None, ['*'], ['pc-*'], ['q35'], ['pc-q35-*'], ['q?5'],
                             ['pc-q35-8.1', 'pc-q35-*']):
                with self.subTest(machines=machines):
                    self.write_machines('00.json', machines)
                    self.assertEqual(uefi_tools.check_tools('uefi'), (self.code, self.variables))
            self.write_machines('00.json', ['pc-q35-8.1'])
            os.environ.update(OVMF_CODE=str(self.variables), OVMF_VARS=str(self.code))
            self.assertEqual(uefi_tools.check_tools('uefi'), (self.variables, self.code))
            run.assert_not_called()

    def test_machine_alias_selection(self):
        alternate = self.bin.parent / 'alternate.fd'
        alternate.write_bytes(b'other firmware')
        self.write_machines('00.json', ['not-q35', 'pc-q350-*', 'unrelated-q35-machine',
                                        'pc-q35-8.*', 'pc-q35-9.20'], alternate)
        self.write_machines('02.json', ['*'], alternate)
        help_text = ('pc-q35-8.1   Standard PC\n'
                     'q35          Standard PC (Q35 + ICH9, 2009) (alias of pc-q35-9.2)\n')
        for pattern in ('pc-q35-9.2', 'pc-q35-9.*', 'pc-*-9.[12]'):
            with self.subTest(pattern=pattern), patch('subprocess.run') as run:
                run.return_value.stdout = help_text
                self.write_machines('01.json', [pattern])
                self.assertEqual(uefi_tools.check_tools('uefi'), (self.code, self.variables))
                run.assert_called_once()
                self.assertEqual(run.call_args.args[0], [str(self.bin / 'qemu-system-x86_64'),
                                                        '-machine', 'help'])
                self.assertGreater(run.call_args.kwargs['timeout'], 0)

    def test_machine_alias_unavailable(self):
        self.write_machines('00.json', ['pc-q35-8.*'])
        self.write_machines('01.json', ['pc-q35-9.2'])
        for error in (None, subprocess.TimeoutExpired('qemu', 5), OSError(), UnicodeError(),
                      subprocess.CalledProcessError(1, 'qemu')):
            with self.subTest(error=error), patch('subprocess.run', side_effect=error) as run:
                run.return_value.stdout = 'pc-q35-9.2 Standard PC\nother (alias of pc-q35-8.1)\nq35 ???'
                self.assertIn('No suitable x86_64 q35 UEFI descriptor', self.check('uefi', 1))
                run.assert_called_once()
        self.write_machines('02.json', ['pc-q35-*'])
        with patch('subprocess.run', side_effect=subprocess.TimeoutExpired('qemu', 5)) as run:
            self.assertEqual(uefi_tools.check_tools('uefi'), (self.code, self.variables))
            run.assert_called_once()

    def test_incompatible_machine_launcher_refusal(self):
        self.write_machines('bad.json', ['not-q35', 'pc-q350-*', 'unrelated-q35-machine'])
        self.assert_descriptor_refused('No suitable x86_64 q35 UEFI descriptor')

    def test_descriptor_structure(self):
        mapping = self.descriptor['mapping']
        target = self.descriptor['targets'][0]
        cases = [
            ('$', []),
            ('interface-types', {**self.descriptor, 'interface-types': 'uefi'}),
            ('interface-types[1]', {**self.descriptor, 'interface-types': ['uefi', None]}),
            ('features', dict(self.descriptor, features='secure-boot')),
            ('features[1]', dict(self.descriptor, features=['requires-smm', {}])),
            ('targets', dict(self.descriptor, targets={})),
            ('targets[1]', dict(self.descriptor, targets=[target, None])),
            ('targets[1].architecture', dict(self.descriptor, targets=[target, {'architecture': 64}])),
            ('targets[1].machines', dict(self.descriptor, targets=[target, dict(target, machines='pc-q35-*')])),
            ('targets[0].machines[1]', dict(self.descriptor, targets=[dict(target, machines=['*', False])])),
            ('mapping', dict(self.descriptor, mapping=[])),
            ('mapping.device', dict(self.descriptor, mapping=dict(mapping, device=None))),
        ]
        for key in ('executable', 'nvram-template'):
            cases.append((f'mapping.{key}', dict(self.descriptor, mapping={**mapping, key: []})))
            part = dict(mapping[key], format=1)
            cases.append((f'mapping.{key}.format', dict(self.descriptor, mapping={**mapping, key: part})))

        bad = self.descriptors / '00.json'
        for field, data in cases:
            with self.subTest(field=field):
                bad.write_text(json.dumps(data))
                with patch.object(uefi_tools, 'firmware_stats') as stats:
                    output = self.check('uefi', 1)
                    stats.assert_not_called()
                self.assertIn(f'{bad}: {field}: expected', output)
                self.assertNotIn('Traceback', output)

    def test_descriptor_structure_fallback(self):
        first = self.descriptors / '00.json'
        first.write_text(json.dumps(dict(self.descriptor, features='secure-boot')))
        alternate = self.bin.parent / 'alternate.fd'
        alternate.write_bytes(b'other firmware')
        with patch.dict(self.descriptor['mapping']['executable'], filename=str(alternate)):
            (self.descriptors / '01.json').write_text(json.dumps(self.descriptor))
        (self.descriptors / '02.json').write_text(json.dumps(self.descriptor))
        self.assertEqual(uefi_tools.check_tools('uefi'), (alternate, self.variables))

    def test_descriptor_paths_independent_of_cwd(self):
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(self.bin)
        for path in (self.code, self.variables):
            Path(path.name).write_bytes(b'local firmware')
        mapping = self.descriptor['mapping']
        cases = [('', None, ('OVMF_CODE', 'OVMF_VARS')),
                 (self.code.name, str(self.variables), ('OVMF_CODE',)),
                 (str(self.code), self.variables.name, ('OVMF_VARS',)),
                 (self.code.name, self.variables.name, ('OVMF_CODE', 'OVMF_VARS'))]
        bad = self.descriptors / '00.json'
        for code, template, roles in cases:
            with self.subTest(code=code, template=template), \
                    patch.dict(mapping['executable'], filename=code), \
                    patch.dict(mapping['nvram-template'], filename=template):
                bad.write_text(json.dumps(self.descriptor))
                output = self.check('uefi', 1)
                self.assertIn(str(bad), output)
                for role in roles:
                    self.assertIn(f'{role}: expected a non-empty absolute filename', output)

        (self.descriptors / '01.json').write_text(json.dumps(self.descriptor))
        for cwd in (self.sbin, self.bin):
            os.chdir(cwd)
            self.assertEqual(uefi_tools.check_tools('uefi'), (self.code, self.variables))

        os.environ.update(OVMF_CODE=self.code.name, OVMF_VARS=self.variables.name)
        self.assertEqual(uefi_tools.check_tools('uefi'),
                         (self.bin / self.code.name, self.bin / self.variables.name))
        os.chdir(self.sbin)
        self.assertIn('OVMF_CODE: not a readable', self.check('uefi', 1))

    @patch.object(run_installer_qemu, 'DISK_SIZE', 512)
    def test_relative_descriptor_launcher_refusal(self):
        self.addCleanup(os.chdir, Path.cwd())
        os.chdir(self.bin.parent)
        with patch.dict(self.descriptor['mapping']['executable'], filename=self.code.name):
            (self.descriptors / 'bad.json').write_text(json.dumps(self.descriptor))
        self.assert_descriptor_refused('bad.json: OVMF_CODE')

    @patch.object(run_installer_qemu, 'DISK_SIZE', 512)
    def test_malformed_descriptor_launcher_refusal(self):
        self.descriptor['targets'].append({'architecture': 'x86_64', 'machines': '*'})
        (self.descriptors / 'bad.json').write_text(json.dumps(self.descriptor))
        self.assert_descriptor_refused('bad.json: targets[1].machines')

    def assert_descriptor_refused(self, field):
        iso = self.bin.parent / 'live.iso'
        iso.write_bytes(b'live')
        directory = self.bin.parent / 'vm'
        directory.mkdir()
        previous = {'system.raw': b'x' * 512, 'OVMF_VARS.fd': b'private',
                    'installer.serial.log': b'live', 'installed.serial.log': b'boot'}
        for files in ({}, previous):
            for name, data in files.items():
                (directory / name).write_bytes(data)
            for options in (['--iso', str(iso)], ['--desktop']):
                with patch('sys.argv', ['launcher', str(directory), *options]), \
                        patch('os.execv') as execute, redirect_stdout(io.StringIO()):
                    with self.assertRaises(uefi_tools.DependencyError) as error:
                        run_installer_qemu.main()
                    self.assertIn(field, str(error.exception))
                    execute.assert_not_called()
                self.assertEqual({p.name: p.read_bytes() for p in directory.iterdir()}, files)

    def test_shared_firmware_descriptor_fallback(self):
        alias = self.bin.parent / 'alias.fd'
        os.link(self.code, alias)
        bad = self.descriptors / '00.json'
        with patch.dict(self.descriptor['mapping']['nvram-template'], filename=str(alias)):
            bad.write_text(json.dumps(self.descriptor))
        self.assertIn(str(bad), self.check('uefi', 1))

        # The second descriptor uses distinct files with identical contents.
        (self.descriptors / '01.json').write_text(json.dumps(self.descriptor))
        self.assertIn(f'OVMF_VARS={self.variables}', self.check('uefi'))
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(alias))
        self.assertIn('same file', self.check('uefi', 1))

    def test_empty_firmware_descriptor_fallback(self):
        empty = self.bin.parent / 'empty.fd'
        empty.touch()
        bad = self.descriptors / '00.json'
        with patch.dict(self.descriptor['mapping']['nvram-template'], filename=str(empty)):
            bad.write_text(json.dumps(self.descriptor))
        output = self.check('uefi', 1)
        self.assertIn(f'{bad}: OVMF_VARS: empty firmware file: {empty}', output)
        self.assertIn('No suitable', output)
        (self.descriptors / '01.json').write_text(json.dumps(self.descriptor))
        self.assertIn(f'OVMF_VARS={self.variables}', self.check('all'))

        os.environ.update(OVMF_CODE=str(empty), OVMF_VARS=str(self.bin / 'missing'))
        output = self.check('uefi', 1)
        self.assertIn(f'OVMF_CODE: empty firmware file: {empty}', output)
        self.assertIn('OVMF_VARS: not a readable firmware file:', output)
        for profile in ('image', 'ext2', 'm3-host', 'partitions-host', 'partitions'):
            self.check(profile)

    def test_aggregate_and_path(self):
        os.environ["PATH"] = str(self.bin / "missing")
        (self.bin / "mdir").rename(self.sbin / "mdir")
        output = self.check("all", 1)
        for word in ("mtools", "gdisk", "dosfstools", "e2fsprogs", "binutils", "util-linux",
                     "qemu-system-x86_64", "OVMF", "not found", "outside PATH", str(self.sbin)):
            self.assertIn(word, output)
        os.environ["PATH"] = str(self.bin)
        self.assertIn("outside PATH", self.check("partitions", 1))
        os.environ["PATH"] += os.pathsep + str(self.sbin)
        self.check("partitions")

    def test_disk_tools_outside_path(self):
        (self.descriptors / 'q35.json').write_text(json.dumps(self.descriptor))
        names = ('sgdisk', 'sfdisk', 'mkfs.fat', 'fsck.fat')
        for name in names:
            (self.bin / name).unlink()
            tool = self.sbin / name
            tool.write_text(f'#!{sys.executable}\nprint({name!r})\n')
            tool.chmod(0o755)
        output = self.check('all')
        for name in names:
            self.assertIn(name, output)
            result = disk_test.run(name, stdout=subprocess.PIPE, text=True)
            self.assertEqual(result.stdout.strip(), name)
        self.assertEqual(os.environ['PATH'], str(self.bin))

    def test_ext2_tool_lookup(self):
        for name in ("mke2fs", "debugfs", "e2fsck"):
            (self.sbin / name).touch(mode=0o755)
            self.assertEqual(make_ext2_disk.tool(name), str(self.bin / name))
            (self.bin / name).unlink()
            self.assertEqual(make_ext2_disk.tool(name), str(self.sbin / name))
        self.assertEqual(os.environ["PATH"], str(self.bin))

    def test_m3_host_executes_selected_tools(self):
        os.environ['OVMF_CODE'] = 'invalid'
        for path in self.bin.iterdir():
            if path.name not in (*uefi_tools.M3_HOST, 'cc'):
                path.unlink()
        for folder in (self.bin, self.sbin):
            for name in uefi_tools.EXT2:
                tool = folder / name
                tool.write_text(f'#!{sys.executable}\nprint({folder.name!r})\n')
                tool.chmod(0o755)
        for folder in (self.bin, self.sbin):
            output = self.check('m3-host')
            if folder == self.sbin:
                self.assertIn('outside PATH', output)
                self.assertIn(f'export PATH="$PATH":{folder}', output)
            else:
                self.assertNotIn('outside PATH', output)
            for name in uefi_tools.EXT2:
                result = disk_test.run(name, stdout=subprocess.PIPE, text=True)
                self.assertEqual(result.stdout.strip(), folder.name)
            data = bytearray()
            disk_test.stream_debugfs('root.img', 'cat', '/file', 32, data.extend)
            self.assertEqual(data.decode().strip(), folder.name)
            for name in uefi_tools.EXT2:
                (folder / name).unlink()
        self.assertEqual(os.environ['PATH'], str(self.bin))

    def test_missing_ext2_stops_standalone_suites(self):
        (self.bin / 'mke2fs').unlink()
        for suite in ('test_installer_m3.py', 'test_installer_verify.py'):
            with self.subTest(suite=suite), patch('unittest.main') as start, \
                    self.assertRaises(SystemExit) as error:
                runpy.run_path(str(Path(__file__).with_name(suite)), run_name='__main__')
            start.assert_not_called()
            self.assertEqual(str(error.exception).splitlines()[1:], ['mke2fs: not found; install e2fsprogs'])

    def test_image_only(self):
        os.environ["OVMF_CODE"] = "invalid"
        for name in ("qemu-system-x86_64", "mtype", "debugfs", "git", "sfdisk", "cc"):
            (self.bin / name).unlink()
        self.check("image")
        self.assertIn("mtype", self.check("uefi", 1))

    def test_partitions_host(self):
        for name in ("qemu-system-x86_64", "git", "dumpe2fs"):
            (self.bin / name).unlink()
        self.check("partitions-host")
        self.assertIn("qemu-system-x86_64", self.check("partitions", 1))
        for name in ("cc", "sfdisk", "mke2fs", "debugfs", "e2fsck", "fsck.fat", "mdir", "mcopy"):
            (self.bin / name).unlink()
            self.assertIn(name, self.check("partitions-host", 1))

    def test_partition_only(self):
        for name in ("mtype", "sgdisk", "mkfs.fat", "readelf"):
            (self.bin / name).unlink()
        self.check("partitions")
        os.environ["CC"] = "custom-cc -O2"
        self.assertIn("custom-cc", self.check("partitions", 1))
        for name in ("fsck.fat", "mdir", "mcopy", "dumpe2fs"):
            (self.bin / name).unlink()
            self.assertIn(name, self.check("partitions", 1))

    def test_explicit_pair(self):
        (self.bin / "sfdisk").unlink()
        os.environ.update(OVMF_CODE=str(self.code), OVMF_VARS=str(self.variables))
        self.check("uefi")
        (self.descriptors / "valid.json").write_text(json.dumps(self.descriptor))
        del os.environ["OVMF_CODE"]
        self.assertIn("both OVMF_CODE and OVMF_VARS", self.check("uefi", 1))
        os.environ.update(OVMF_CODE=str(self.bin / "missing-code"), OVMF_VARS=str(self.bin / "missing-vars"))
        output = self.check("uefi", 1)
        for name in ("missing-code", "missing-vars"):
            self.assertIn(name, output)


if __name__ == "__main__":
    unittest.main()

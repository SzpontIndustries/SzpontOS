#!/usr/bin/env python3
"""Host tool deadlines and M3 failure reporting, without launching a VM."""
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import disk_test
import test_installer_uefi as installer


def expire(args, *, timeout, **kwargs):
    raise subprocess.TimeoutExpired(args, timeout)


class DiskTimeouts(unittest.TestCase):
    def mock_firmware(self, folder):
        pair = Path(folder) / "code.fd", Path(folder) / "template.fd"
        for path in pair:
            path.touch()
        return patch.object(installer, "check_tools", return_value=pair)

    def test_child_killed_and_reaped(self):
        children = []
        popen = subprocess.Popen

        def launch(*args, **kwargs):
            child = popen(*args, **kwargs)
            children.append(child)
            return child

        with patch.object(subprocess, "Popen", side_effect=launch), self.assertRaises(subprocess.SubprocessError) as error:
            disk_test.run(sys.executable, "-c", "import time; time.sleep(10)", timeout=0.1)
        self.assertEqual(children[0].returncode, -signal.SIGKILL)
        self.assertIsInstance(error.exception.__cause__, subprocess.TimeoutExpired)
        for detail in (sys.executable, "0.1s", "time.sleep(10)"):
            self.assertIn(detail, str(error.exception))

    def test_stat_limits_kill_and_reap(self):
        self.enterContext(patch.object(disk_test.uefi_tools, 'executable', return_value='debugfs'))
        popen = subprocess.Popen
        for code, reason in (("os.write(1, b'x' * 16385)", "stdout"),
                             ("os.write(2, b'x' * 4097)", "stderr"),
                             ("os.close(1); os.close(2)", "timed out")):
            def launch(args, **kwargs):
                self.assertEqual(args, ('debugfs', '-R', 'stat "/a file"', 'root.img'))
                self.child = popen([sys.executable, '-c', f'import os,time; {code}; time.sleep(10)'], **kwargs)
                return self.child

            with self.subTest(reason=reason), patch.object(subprocess, 'Popen', side_effect=launch), \
                    patch.object(disk_test, 'DEBUGFS_STAT_LIMIT', 16384), patch.object(disk_test, 'METADATA_TIMEOUT', 0.5):
                with self.assertRaisesRegex((RuntimeError, subprocess.SubprocessError), reason) as error:
                    disk_test.inode('root.img', '/a file')
                self.assertIn('/a file', str(error.exception))
                self.assertLessEqual(len(str(error.exception)), 512)
                self.assertEqual(self.child.returncode, -signal.SIGKILL)
                with self.assertRaises(ChildProcessError):
                    os.waitpid(self.child.pid, os.WNOHANG)

    def persistent_child(self, code):
        popen = subprocess.Popen

        def launch(args, **kwargs):
            self.assertEqual(args, ('debugfs', '-R', 'cat /document', 'root.img'))
            self.child = popen([sys.executable, '-c', 'import os,time; ' + code], **kwargs)
            return self.child

        self.enterContext(patch.object(disk_test.uefi_tools, 'executable', return_value='debugfs'))
        self.enterContext(patch.object(subprocess, 'Popen', side_effect=launch))

    def test_persistent_overflow_stops_at_one_extra_byte(self):
        self.persistent_child("os.write(1, b'X' * (8 * 1024 * 1024)); time.sleep(10)")
        read = os.read
        reads = []

        def measured(fd, count):
            data = read(fd, count)
            if hasattr(self, 'child') and fd == self.child.stdout.fileno():
                reads.append((count, len(data)))
            return data

        with patch.object(os, 'read', measured), self.assertRaisesRegex(
                RuntimeError, r'extra data: expected=8193 actual>=8194 first differing byte offset=8193'):
            disk_test.stream_persistent_bytes('root.img', 'first', '/document', b'X' * 8193, timeout=2)
        self.assertEqual(sum(length for _, length in reads), 8194)
        self.assertLessEqual(max(count for count, _ in reads), 8192)
        self.assertEqual(self.child.returncode, -signal.SIGKILL)
        with self.assertRaises(ChildProcessError):
            os.waitpid(self.child.pid, os.WNOHANG)

    def test_persistent_partial_read_timeout(self):
        self.persistent_child("os.write(1, b'a'); time.sleep(10)")
        with self.assertRaises(subprocess.TimeoutExpired):
            disk_test.stream_persistent_bytes('root.img', 'first', '/document', b'abc', timeout=0.5)
        self.assertEqual(self.child.returncode, -signal.SIGKILL)

    def test_first_difference_kills_blocked_writer(self):
        self.persistent_child("os.write(1, b'X'); time.sleep(10)")
        with self.assertRaisesRegex(RuntimeError, r'^third boot: /document: content changed: '
                                    r'expected=3 actual>=1 first differing byte offset=0$'):
            disk_test.stream_persistent_bytes('root.img', 'third', '/document', b'abc', timeout=2)
        self.assertEqual(self.child.returncode, -signal.SIGKILL)
        with self.assertRaises(ChildProcessError):
            os.waitpid(self.child.pid, os.WNOHANG)

    def test_persistent_partial_read_exit_error(self):
        self.persistent_child("os.write(1, b'a'); os._exit(7)")
        with self.assertRaises(subprocess.CalledProcessError) as error:
            disk_test.stream_persistent_bytes('root.img', 'first', '/document', b'abc')
        self.assertEqual(error.exception.returncode, 7)

    def test_persistent_partial_read_stderr(self):
        self.persistent_child("os.write(1, b'a'); os.write(2, b'read error')")
        with self.assertRaisesRegex(RuntimeError, 'debugfs cat /document: .*read error'):
            disk_test.stream_persistent_bytes('root.img', 'first', '/document', b'abc')

    def test_version_deadlines(self):
        with patch.object(subprocess, "run") as run:
            run.return_value.stdout = "version\n"
            disk_test.guest_versions()
        self.assertEqual([call.args[0][0] for call in run.call_args_list], ["git", "qemu-system-x86_64"])
        for call in run.call_args_list:
            self.assertTrue(0 < call.kwargs["timeout"] < 60)

    def test_preflight_copy_blocked(self):
        with tempfile.TemporaryDirectory() as tmp:
            iso, test_iso = (Path(tmp) / name / "boot.iso" for name in ("cli", "interruption"))
            for medium in (iso, test_iso):
                medium.parent.mkdir()
                for name in (medium.name, "initramfs.tar", "szpontos-kernel"):
                    (medium.parent / name).touch()
            with (self.mock_firmware(tmp), patch.object(installer.hashlib, "file_digest", create=True),
                  patch.object(subprocess, "run", side_effect=expire),
                  self.assertRaisesRegex(SystemExit, r"^BLOCKED M3 preflight: .*5s: cp --sparse=always")):
                installer.qualify_m3(iso, test_iso)
            report = json.loads((iso.parent / "m3-report.json").read_text())
            self.assertEqual(report["status"], "BLOCKED")
            self.assertIn("5s: cp --sparse=always", report["error"])

    def test_stage_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            iso = Path(tmp) / "boot.iso"
            iso.touch()
            (iso.parent / "other.iso").touch()
            (iso.parent / "szpontos-kernel").touch()
            (iso.parent / "initramfs.tar").touch()
            with (self.mock_firmware(tmp), patch.object(installer, "m3_check_media"), patch.object(installer, "preflight"),
                  patch.object(installer, "inspect", side_effect=lambda *args: disk_test.inode(iso, "/etc")),
                  patch.object(disk_test, "stream_debugfs", side_effect=subprocess.TimeoutExpired("debugfs", 15)),
                  self.assertRaisesRegex(SystemExit, r"^FAIL M3 inspect: .*15s: debugfs .*stat .*?/etc") as error):
                installer.qualify_m3(iso, iso.parent / "other.iso")
            self.assertIn("Passed: workspace-create, preflight-install", str(error.exception))
            self.assertIsInstance(error.exception.__cause__.__cause__, subprocess.TimeoutExpired)


if __name__ == "__main__":
    unittest.main()

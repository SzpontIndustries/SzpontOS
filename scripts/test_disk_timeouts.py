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

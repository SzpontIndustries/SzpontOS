#!/usr/bin/env python3
"""Host-only diagnostics tests with an isolated PATH and QEMU prefix."""
from contextlib import redirect_stderr, redirect_stdout
import io
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import disk_test
import make_ext2_disk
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

    def test_aggregate_and_path(self):
        os.environ["PATH"] = str(self.bin / "missing")
        (self.bin / "sfdisk").rename(self.sbin / "sfdisk")
        output = self.check("all", 1)
        for word in ("mtools", "gdisk", "dosfstools", "e2fsprogs", "binutils", "util-linux",
                     "qemu-system-x86_64", "OVMF", "not found", "outside PATH", str(self.sbin)):
            self.assertIn(word, output)
        os.environ["PATH"] = str(self.bin)
        self.assertIn("outside PATH", self.check("partitions", 1))
        os.environ["PATH"] += os.pathsep + str(self.sbin)
        self.check("partitions")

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

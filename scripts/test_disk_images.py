#!/usr/bin/env python3
"""Host-only checks for Ext2 publication and UEFI regression disk copies."""
import hashlib
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import make_ext2_disk as generator
from disk_test import MIB, assemble_image, fingerprint, sparse_copy, sparse_range


class DiskImageTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.image = Path(tmp.name) / "source.img"
        self.copy = Path(tmp.name) / "copy.img"

    def test_failed_ext2_creation_is_atomic(self):
        self.image.write_bytes(b"previous")
        for tool in ("mke2fs", "debugfs", "e2fsck"):
            def execute(args, *, timeout, check, **kwargs):
                self.assertTrue(check)
                self.assertTrue(0 < timeout < float("inf"))
                if Path(args[0]).name == tool:
                    raise subprocess.TimeoutExpired(args, timeout)
                return subprocess.CompletedProcess(args, 0, stderr="debugfs 1.47.0 (5-Feb-2023)\n")

            for output, replace in [(self.image, True), (self.copy, False)]:
                with self.subTest(tool=tool, replace=replace), \
                        patch.object(generator, "tool", side_effect=lambda n: str(self.image.parent / n)), \
                        patch.object(subprocess, "run", side_effect=execute):
                    with self.assertRaisesRegex(subprocess.SubprocessError, f"timed out .*{tool}"):
                        generator.make_ext2_image(output, replace=replace)
                    self.assertEqual(self.image.read_bytes(), b"previous")
                    self.assertEqual(list(self.image.parent.iterdir()), [self.image])

    def test_brew_lookup_timeout(self):
        with patch.object(generator.shutil, "which", side_effect=[None, None, "brew"]), \
                patch.object(subprocess, "run", side_effect=subprocess.TimeoutExpired("brew", 15)) as run:
            with self.assertRaisesRegex(subprocess.SubprocessError, "timed out .*brew --prefix e2fsprogs"):
                generator.tool("debugfs")
        self.assertTrue(0 < run.call_args.kwargs["timeout"] < float("inf"))

    def test_sparse_fingerprint(self):
        with self.image.open("wb") as disk:
            disk.write(b"GPT")
            disk.seek(MIB + 3)
            disk.write(b"root")
            disk.truncate(2 * MIB + 8)
        expected = hashlib.sha256(b"GPT" + bytes(MIB) + b"root" + bytes(MIB + 1)).digest()
        sparse_copy(self.image, self.copy)
        self.assertEqual(fingerprint(self.copy), expected)
        with self.copy.open("r+b") as disk:
            disk.seek(MIB // 2)
            disk.write(b"!")
        self.assertNotEqual(fingerprint(self.copy), expected)
        self.assertEqual(fingerprint(self.image), expected)

    def test_overwrite_unaligned_range(self):
        payload = bytes(MIB) + b"data" + bytes(37)
        self.image.write_bytes(b"skip" + payload + b"ignore")
        self.copy.write_bytes(b"prefix" + b"X" * len(payload) + b"suffix")
        sparse_range(self.image, self.copy, skip=4, seek=6, count=len(payload))
        self.assertEqual(self.copy.read_bytes(), b"prefix" + payload + b"suffix")

    def test_partition_replacement_and_trailing_hole(self):
        prefix, suffix = b"A" * 1536, b"B" * 512 + bytes(MIB + 19)
        self.image.write_bytes(prefix + b"X" * (2 * MIB) + suffix)
        root = self.image.with_name("root.img")
        replacement = b"R" * MIB + bytes(MIB)
        root.write_bytes(replacement)
        assemble_image(self.image, self.copy, {"start": 3, "end": 4098}, root)
        self.assertEqual(self.copy.read_bytes(), prefix + replacement + suffix)


if __name__ == "__main__":
    unittest.main()

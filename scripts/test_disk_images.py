#!/usr/bin/env python3
"""Host-only checks for UEFI regression disk copies."""
import hashlib
from pathlib import Path
import tempfile
import unittest

from disk_test import MIB, assemble_image, fingerprint, sparse_copy, sparse_range


class DiskImageTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.image = Path(tmp.name) / "source.img"
        self.copy = Path(tmp.name) / "copy.img"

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

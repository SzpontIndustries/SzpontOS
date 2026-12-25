#!/usr/bin/env python3
"""Check kernel profile routing without QEMU or filesystem utilities."""
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import hashlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import call, patch

import test_kernel as kernel


class KernelProfiles(unittest.TestCase):
    clean_image = b"\x01" * (1024 * 1024 + 16)

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.iso = Path(folder.name).resolve() / "cli.iso"
        self.iso.touch()
        self.argv = [str(self.iso)]

    @contextmanager
    def ext2_sessions(self):
        with patch.object(kernel, "run", autospec=True) as run, \
                patch.object(kernel, "make_ext2_image") as create, \
                patch.object(kernel, "verify_disk") as verify, \
                patch.object(kernel, "verify_recovery") as recovery, \
                patch.object(kernel, "verify_scratch"), patch.object(kernel, "tool"), \
                patch.object(kernel, "subprocess") as commands, redirect_stdout(io.StringIO()):
            create.side_effect = lambda image, size, block: image.write_bytes(self.clean_image)
            commands.check_output.side_effect = [b"10", b"retry"] * 2
            yield run, create, verify, recovery

    def test_ext2_only(self):
        with self.ext2_sessions() as (run, create, verify, recovery):
            kernel.main(self.argv + ["--ext2-only"])

        self.assertEqual(run.call_count, 8)
        self.assertEqual(verify.call_count, 6)
        self.assertEqual(recovery.call_count, 2)
        for offset, machine, cpus, block in [(0, "pc", 1, 1024), (4, "q35", 4, 4096)]:
            image = create.call_args_list[offset // 4].args[0]
            disk = (self.iso, machine, cpus, image)
            self.assertEqual(run.call_args_list[offset:offset + 4], [
                call(*disk, image.parent / "scratch.img", block),
                call(*disk, image.parent / f"inodes-{block}.img", block, verify_only=True),
                call(*disk, block_size=block, fault=image.parent / "blkdebug.conf"),
                call(*disk, block_size=block, fallback=True),
            ])

    def test_fallback_detects_disk_changes(self):
        state = 1024 + 58
        before = self.clean_image[:state] + b"\0\0" + self.clean_image[state + 2:]
        for change, after in [("overwrite", before[:-1] + b"X"), ("truncate", before[:-1]),
                              ("extend", before + b"X"), ("state", self.clean_image)]:
            with self.subTest(change=change), self.ext2_sessions() as (run, *_):
                def session(iso, machine, cpus, image, *args, **kwargs):
                    if kwargs.get("fallback"):
                        image.write_bytes(after)

                run.side_effect = session
                with self.assertRaisesRegex(RuntimeError, "FAIL Ext2 pc-1cpu-fallback") as error:
                    kernel.main(self.argv + ["--ext2-only"])
                diagnostics = (f"expected {len(before)} B SHA-256={hashlib.sha256(before).hexdigest()}, "
                               f"actual {len(after)} B SHA-256={hashlib.sha256(after).hexdigest()}")
                self.assertIn(diagnostics, str(error.exception))
                self.assertIn(diagnostics, (self.iso.parent / "pc-1cpu-fallback.log").read_text())

    def test_gpu_only_and_default(self):
        with patch.object(kernel, "run") as run, patch.object(kernel, "run_ext2") as ext2:
            kernel.main(self.argv + ["--gpu-only"])
            ext2.assert_not_called()
            gpu = run.call_args_list[:]
            self.assertEqual(len(gpu), 12)
            self.assertTrue(all("packed" in session.kwargs for session in gpu))
            run.reset_mock()
            kernel.main(self.argv)
            self.assertEqual(run.call_count, 14)
            self.assertEqual(run.call_args_list[12:], [call(self.iso, "pc", 1), call(self.iso, "q35", 4)])
            self.assertEqual(ext2.call_args_list, [call(self.iso, "pc", 1, 32, 1024),
                                                   call(self.iso, "q35", 4, 48, 4096)])

    def test_conflict_before_boot(self):
        with patch.object(kernel, "run") as run, redirect_stderr(io.StringIO()) as errors:
            with self.assertRaises(SystemExit) as error:
                kernel.main(self.argv + ["--gpu-only", "--ext2-only"])
            self.assertEqual(error.exception.code, 2)
            self.assertIn("--gpu-only", errors.getvalue())
            self.assertIn("--ext2-only", errors.getvalue())
            run.assert_not_called()

    def test_failure_identifies_stage_and_log(self):
        with patch.object(kernel, "make_ext2_image", side_effect=OSError("disk full")), \
                redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(RuntimeError, r"pc-1cpu-save \(1024 B\) in \d+\.\d+s") as error:
                kernel.main(self.argv + ["--ext2-only"])
        log = self.iso.parent / "pc-1cpu-save.log"
        self.assertIn(str(log), str(error.exception))
        self.assertIn("disk full", log.read_text())


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Check kernel profile routing without QEMU or filesystem utilities."""
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import hashlib
import io
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import call, patch

import test_kernel as kernel


class KernelProfiles(unittest.TestCase):
    clean_image = b"\x01" * (1024 * 1024 + 16)
    original = b"SzpontOS\0\xff\n"
    retried = b"retrytOS\0\xff\n"

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.iso = Path(folder.name).resolve() / "cli.iso"
        self.iso.touch()
        self.argv = [str(self.iso)]

    @contextmanager
    def ext2_sessions(self, final=retried):
        with patch.object(kernel, "run", autospec=True) as run, \
                patch.object(kernel, "make_ext2_image") as create, \
                patch.object(kernel, "verify_disk") as verify, \
                patch.object(kernel, "verify_recovery") as recovery, \
                patch.object(kernel, "verify_scratch"), patch.object(kernel, "tool"), \
                patch.object(kernel, "subprocess") as commands, redirect_stdout(io.StringIO()):
            create.side_effect = lambda image, size, block: image.write_bytes(self.clean_image)
            commands.check_output.side_effect = [self.original, b"10 \n", final] * 2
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
                call(*disk, block_size=block, fault=kernel.RetryFault(
                    image.parent / "blkdebug.conf", 10 * block, self.retried)),
                call(*disk, block_size=block, fallback=True),
            ])

    def test_retry_mapping(self):
        image = self.iso.parent / "disk.img"
        image.write_bytes(self.clean_image)
        for mapping in (b"", b"0", b"10 11", b"10\n10", b"-1", b"1024"):
            with self.subTest(mapping=mapping), patch.object(kernel, "tool"), \
                    patch.object(kernel.subprocess, "check_output", side_effect=[self.original, mapping]):
                with self.assertRaisesRegex(RuntimeError, "one data block"):
                    kernel.prepare_retry(image, 1024)

    def test_retry_before_poweroff(self):
        image = self.iso.parent / "disk.img"
        image.write_bytes(self.clean_image)
        with patch.object(kernel, "tool"), patch.object(kernel.subprocess, "check_output",
                                                       side_effect=[self.original, b"10\n"]):
            fault = kernel.prepare_retry(image, 4096)
        self.assertIn('sector = "80"', fault.config.read_text())
        with image.open("r+b") as disk:
            disk.seek(10 * 4096)
            disk.write(self.retried)

        ok = b"\n__STATUS_0\n"
        replies = iter([b"Type 'help'\n# ", b"tmpfs on /tmp type tmpfs\nsys on /sys type sysfs\n"
                        b"/dev/sda on /home type ext2 (rw)" + ok, b"/dev/sda 1M 0M /home" + ok, ok,
                        b"WRITEBACK_RETRY_PASS" + ok, ok, b"VFS: Unmounted '/home'"])
        events = []
        pread = os.pread

        def read_reply(fd, count):
            reply = next(replies)
            if b"WRITEBACK_RETRY_PASS" in reply:
                events.append("success")
            return reply

        def read_disk(fd, count, offset):
            events.append((count, offset))
            return pread(fd, count, offset)

        with patch.object(kernel.subprocess, "Popen") as popen, patch.object(kernel.select, "select", return_value=([1], [], [])), \
                patch.object(os, "read", read_reply), patch.object(os, "pread", read_disk), redirect_stdout(io.StringIO()):
            proc = popen.return_value
            proc.stdin.write.side_effect = events.append
            proc.communicate.return_value = (b"", None)
            proc.returncode = 0
            kernel.run(self.iso, "q35", 4, image, block_size=4096, fault=fault)
        self.assertEqual(events[events.index("success") - 1:], [
            b"ext2writecheck retry; echo __STATUS_$?\n", "success", (len(self.retried), 10 * 4096),
            b"cd /home/szpont; echo __STATUS_$?\n", b"poweroff\n"])

    def test_retry_raw_rejects_stale_corrupt_and_short_reads(self):
        image = self.iso.parent / "disk.img"
        fault = kernel.RetryFault(image.parent / "blkdebug.conf", 1024, self.retried)
        for content in (self.original, self.retried[:-1] + b"X", self.retried[:-1]):
            with self.subTest(content=content):
                image.write_bytes(bytes(1024) + content)
                with self.assertRaisesRegex(RuntimeError, "RAW"):
                    fault.verify_raw(image)

    def test_retry_after_unmount_checks_exact_content(self):
        for final in (self.retried[:-1], self.retried + b"X", self.retried[:-1] + b"X"):
            with self.subTest(final=final), self.ext2_sessions(final):
                with self.assertRaisesRegex(RuntimeError, "pc-1cpu-retry .*debugfs: incorrect /szpont.txt"):
                    kernel.main(self.argv + ["--ext2-only"])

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

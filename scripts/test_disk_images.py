#!/usr/bin/env python3
"""Host-only checks for Ext2 publication and UEFI regression disk copies."""
import hashlib
from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import ANY, Mock, call, patch

import disk_test
import make_ext2_disk as generator
import test_installer_uefi as installer
import test_uefi
from disk_test import MIB, assemble_image, fingerprint, sparse_copy, sparse_range
from image_integrity import image_baseline, image_diagnostics, range_fingerprint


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

    def test_whole_and_partial_fingerprints(self):
        payload = b"GPT" + bytes(MIB) + b"root" + b"backup"
        self.image.write_bytes(payload)
        self.assertEqual(fingerprint(self.image), hashlib.sha256(payload).digest())
        for start, end in [(0, len(payload)), (3, MIB + 7), (MIB + 7, len(payload)), (3, 3)]:
            with self.subTest(start=start, end=end):
                self.assertEqual(range_fingerprint(self.image, start, end, "region"),
                                 hashlib.sha256(payload[start:end]).digest())

    def test_truncated_image_reports_size_and_exact_eof(self):
        self.image.write_bytes(b"GPTbackup")
        disks = [(self.image, "/dev/sdb", 9, [("backup", 3, 9)])]
        before = image_baseline(disks)
        self.image.write_bytes(b"GPTba")
        self.assertEqual(image_diagnostics(disks, before, "boot", "session.log"),
                         "boot: modified source.img (/dev/sdb) image size 9 -> 5 [5, 9); "
                         "source.img (/dev/sdb) backup [3, 9) read failed: "
                         "unexpected EOF in backup at image byte 5: session.log")

    def test_image_read_failure(self):
        self.image.write_bytes(b"GPT")
        disks = [(self.image, "/dev/sda", 3, [("GPT", 0, 3)])]
        before = image_baseline(disks)
        with patch.object(Path, "open") as opened:
            opened.return_value.__enter__.return_value.read.side_effect = OSError("I/O error")
            with self.assertRaisesRegex(OSError, "I/O error"):
                fingerprint(self.image)
            self.assertEqual(image_diagnostics(disks, before, "boot", "session.log"),
                             "boot: source.img (/dev/sda) GPT [0, 3) read failed: I/O error: session.log")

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


class PersistentBytesTests(unittest.TestCase):
    image = Path("persistent.img")

    def assert_mismatch(self, expected, actual, reason, offset):
        with self.assertRaises(RuntimeError) as error:
            disk_test.check_persistent_bytes("second", "/home/szpont/document.txt", expected, actual)
        self.assertEqual(str(error.exception),
                         f"second boot: persistent bytes: /home/szpont/document.txt: {reason}: "
                         f"expected={len(expected)} actual={len(actual)} first differing byte offset={offset}")

    def test_empty_file(self):
        disk_test.check_persistent_bytes("first", "/etc/empty", b"", b"")
        self.assert_mismatch(b"document", b"", "truncated", 0)
        self.assert_mismatch(b"", b"unexpected", "extra data", 0)

    def test_truncated_file(self):
        self.assert_mismatch(b"abc\x00def", b"abc\x00", "truncated", 4)

    def test_extended_file(self):
        self.assert_mismatch(b"abc", b"abc\x00def", "extra data", 3)

    def test_same_size_corruption(self):
        self.assert_mismatch("żółć".encode(), "żółę".encode(), "content changed", 7)

    def test_changed_byte_precedes_eof(self):
        self.assert_mismatch(b"abcdef", b"aXX", "content changed", 1)

    def test_streamed_document_accepts_fragmented_8193_bytes(self):
        expected = b"X" * 8193
        fragments = [expected[:1], expected[1:4097], expected[4097:8192], expected[8192:]]

        def stream(_image, _operation, _path, limit, consume, timeout):
            self.assertEqual(limit, 8194)
            for fragment in fragments:
                consume(fragment)

        with patch.object(disk_test, "stream_debugfs", side_effect=stream):
            disk_test.stream_persistent_bytes(self.image, "first", "/document", expected)

    def test_streamed_differences(self):
        for tail, size, reason, actual, offset in (
                (b"", None, "truncated", "=8192", 8192),
                (b"Y", None, "content changed", ">=8193", 8192),
                (b"YZ", 9000, "content changed", "=9000", 8192),
                (b"XX", None, "extra data", ">=8194", 8193),
                (b"XX", 9000, "extra data", "=9000", 8193)):
            def stream(image, operation, path, limit, consume, timeout):
                consume(b"X" * 8192)
                if tail:
                    consume(tail)
                    self.fail("read continued after mismatch")

            with self.subTest(tail=tail, size=size), patch.object(disk_test, "stream_debugfs", stream), \
                    self.assertRaises(RuntimeError) as error:
                disk_test.stream_persistent_bytes(self.image, "second", "/document", b"X" * 8193, size=size)
            self.assertEqual(str(error.exception), f"second boot: persistent bytes: /document: {reason}: "
                             f"expected=8193 actual{actual} first differing byte offset={offset}")


class CliExt2Tests(unittest.TestCase):
    document = "/home/szpont/Documents/cli-check.txt"
    profile = "/home/szpont/.config/szpontos/appearance.conf"
    draft = "Zażółć gęślą jaźń\nWersja 1\n".encode("utf-8")
    updated = "Zażółć gęślą jaźń\nSzpontOS\n".encode("utf-8")
    light = b"theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n"
    dark = b"theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n"

    def edit(self, *commands):
        result = disk_test.run("debugfs", "-w", "-f", "-", self.image, cwd=self.image.parent,
                               input="\n".join(commands) + "\n", text=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        disk_test.check_debugfs_errors(result.stderr, "-w")

    def write(self, path, data, *, replace=False):
        self.image.with_name("payload").write_bytes(data)
        target = path + ".new" if replace else path
        commands = [f"write payload {target}", f"set_inode_field {target} mode 0100600",
                    f"set_inode_field {target} uid 1000", f"set_inode_field {target} gid 1000"]
        if replace:
            # Allocate before freeing the old inode. debugfs link/unlink leave links_count alone.
            commands.extend([f"rm {path}", f"link {target} {path}", f"unlink {target}"])
        self.edit(*commands)

    def check(self, phase, previous):
        return disk_test.check_cli_files(self.image, phase, previous,
                                         check_document=installer.check_cli_document,
                                         check_settings_directory=installer.check_cli_settings_directory)

    def setUp(self):
        self.image = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve() / "root.img"
        disk_test.run("mke2fs", "-q", "-t", "ext2", "-F", self.image, "8M", stdout=subprocess.DEVNULL)
        self.edit("mkdir /home", "mkdir /home/szpont", "mkdir /home/szpont/Documents",
                  "mkdir /home/szpont/.config", "mkdir /home/szpont/.config/szpontos")
        self.write(self.document, self.draft)
        self.write(self.profile, self.light)
        self.first = self.check("first", {})

    def update(self):
        self.write(self.document, self.updated, replace=True)
        self.write(self.profile, self.dark, replace=True)
        return self.check("second", self.first)

    def test_three_phases(self):
        second = self.update()
        for path in (self.document, self.profile):
            self.assertNotEqual(self.first[path], second[path])
        self.assertEqual(self.check("third", second), second)
        disk_test.check_ext2(self.image)

    def test_stale_document(self):
        self.write(self.document, self.draft, replace=True)
        self.write(self.profile, self.dark, replace=True)
        with self.assertRaises(RuntimeError) as error:
            self.check("second", self.first)
        self.assertIn(f"second boot: {self.document}:", str(error.exception))
        self.assertIn(f"first differing byte offset={self.updated.index(b'S')}", str(error.exception))

    def test_changed_utf8_continuation_byte(self):
        second = self.update()
        self.write(self.document, self.updated.replace("ż".encode(), "ź".encode()), replace=True)
        with self.assertRaises(RuntimeError) as error:
            self.check("third", second)
        self.assertIn(f"third boot: {self.document}:", str(error.exception))
        self.assertRegex(str(error.exception), r"first differing byte offset=3$")

    def test_rolled_back_settings(self):
        second = self.update()
        self.write(self.profile, self.light, replace=True)
        with self.assertRaises(RuntimeError) as error:
            self.check("third", second)
        self.assertIn(f"third boot: persistent bytes: {self.profile}:", str(error.exception))
        self.assertRegex(str(error.exception), r"first differing byte offset=6$")

    def test_inode_transitions(self):
        second = self.update()
        # Replay the update without writing: correct bytes alone must not suffice.
        with self.assertRaisesRegex(RuntimeError, f"second boot: {self.document}: inode was not replaced"):
            self.check("second", second)
        self.write(self.profile, self.dark, replace=True)
        with self.assertRaisesRegex(RuntimeError, f"third boot: {self.profile}: inode expected"):
            self.check("third", second)

    def test_wrong_metadata(self):
        second = self.update()
        self.edit(f"link {self.profile} /home/alias", f"set_inode_field {self.profile} links_count 2")
        with self.assertRaisesRegex(RuntimeError, f"third boot: {self.profile}: Links expected 1"):
            self.check("third", second)
        self.edit("rm /home/alias")
        self.edit(f"set_inode_field {self.profile} uid 0")
        with self.assertRaisesRegex(RuntimeError, f"third boot: persistent metadata: {self.profile}"):
            self.check("third", second)
        self.edit(f"set_inode_field {self.profile} uid 1000", f"set_inode_field {self.document} mode 0100640")
        with self.assertRaisesRegex(RuntimeError, f"third boot: {self.document}: expected regular 0600"):
            self.check("third", second)

    def test_temporary_entries(self):
        for path in (self.document + ".new", "/home/szpont/.config/szpontos/.szpont-AB12_-"):
            with self.subTest(path=path):
                self.write(path, b"partial")
                with self.assertRaises(RuntimeError) as error:
                    self.check("first", {})
                self.assertIn("first boot:", str(error.exception))
                self.assertIn(path, str(error.exception))
                self.edit(f"rm {path}")


class BootIntegrityTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.image = self.folder / "disk.img"
        self.image.write_bytes(bytes(64 * 512))
        self.parts = [{"start": 36}, {"number": 2, "start": 40, "end": 59, "partuuid": "guid"}]
        self.boots = []
        self.teardown = Mock()
        self.commands = Mock()
        self.checked = Mock()
        self.document = Mock()
        self.settings_directory = Mock()
        self.program = b"uname"
        self.separate_data = b"persistent-home\n"
        self.extract = Mock()
        self.third_data = b"persistent-home-updated\n"
        self.third_result = "HOMECHECK_PASS uid=1000 gid=1000"
        self.profile = "/home/szpont/.config/szpontos/appearance.conf"
        self.appearance = b"theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n"
        self.updated_appearance = b"theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n"
        self.third_appearance = self.updated_appearance
        self.first_inode = 41
        self.second_inode = 43
        self.third_inode = 43
        self.second_metadata = ("regular", 0o600, 1000, 1000)
        self.second_appearance = self.updated_appearance

    @contextmanager
    def guest(self, build, image, variables, code, cpus, name, *, spare, qmp):
        self.assertEqual(image, self.image)
        self.assertEqual(variables.read_text(), "".join(self.boots))
        self.boots.append(name)
        variables.write_text("".join(self.boots))
        self.assertEqual(spare is not None, name.endswith("second"))
        device = "/dev/sdb" if spare else "/dev/sda"
        guest = Mock(log=build / f"uefi-{cpus}cpu-{name}.log",
                     boot=f"[BOOT] Starting /bin/init from {device}2 as PID 1")
        guest.command.return_value = (f"{device}2 on / type ext2 (rw)\nroot=PARTUUID=guid\n"
                                     "disk or child partition is mounted\nSzpontOS\npersistent-etc\n"
                                     "persistent-usr\nHOMECHECK_PASS uid=1000 gid=1000\nFSYNC_RECOVERED inode=42")
        if name == "installer-third":
            self.assertIsNone(qmp)
            guest.command.side_effect = lambda cmd, **kw: (
                self.third_result if cmd == "homecheck verify-updated" else guest.command.return_value)
        else:
            guest.command.side_effect = lambda cmd, **kw: (
                "HOMECHECK_INTERRUPTED phase=utf8-crash path=/home/szpont/Documents/recovery-zażółć.txt "
                "entry=.recover-zażółć.new"
                if cmd == "homecheck utf8-crash" else
                "HOMECHECK_PASS phase=utf8-recover path=/home/szpont/Documents/recovery-zażółć.txt "
                "entry=.recover-zażółć.new"
                if cmd == "homecheck utf8-recover" else guest.command.return_value)
        if len(self.parts) == 3:
            guest.command.return_value += (f"\n{device}3 on /home type ext2 (rw)\nUEFI-system-image\n"
                                           "persistent-home\nROOT_FREEZE_PASS")
        self.commands.attach_mock(guest.command, name)
        try:
            yield guest
        finally:
            self.teardown(image, spare)

    def boot(self):
        template = self.folder / "template"
        template.touch()
        binary = self.folder / "rootfs/bin/uname"
        binary.parent.mkdir(parents=True, exist_ok=True)
        binary.write_bytes(b"uname")

        def debugfs(tool, flag, command, extracted, **kwargs):
            self.assertTrue(command.startswith("dump "))
            Path(command.split('"')[1]).write_bytes(self.program)

        def stat(image, path):
            text = f"Size: {len(contents(image, path))}\nLinks: 1\n"
            if path == "/home/szpont/Documents/cli-check.txt":
                number = (self.first_inode if image.name == "after-first-2.img" else
                          self.second_inode if image.name == "after-second-2.img" else self.third_inode)
                return number, "regular", 0o600, 1000, 1000, "Links: 1\n"
            if path == self.profile:
                if image.name == "after-second-2.img":
                    if self.second_metadata is None:
                        raise RuntimeError(f"debugfs stat {path}: incomplete or invalid inode metadata")
                    return (self.second_inode, *self.second_metadata, text)
                number = (self.first_inode if image.name == "after-first-2.img" else
                          self.second_inode if image.name == "after-second-2.img" else self.third_inode)
                return number, "regular", 0o600, 1000, 1000, text
            mode = {"etc": 0o640, "usr": 0o755}.get(path.split('/')[1], 0o600)
            owner = 1000 if path in ("/home/szpont/persist.txt", "/szpont/persist.txt") else 0
            return 42, "regular", mode, owner, owner, text

        def contents(image, path):
            if path == self.profile:
                data = self.second_appearance if image.name == "after-second-2.img" else self.appearance
                if image.name == "after-third-2.img":
                    data = self.third_appearance
            else:
                home = {"after-second-2.img": b"persistent-home-updated\n",
                        "after-third-2.img": self.third_data}.get(image.name, b"persistent-home\n")
                data = {"/home/szpont/rename-check/document.txt": b"X" * 8193,
                        "/home/szpont/rename-check/retry.txt": b"fsync-recovered\n",
                        "/usr/bin/persistent-uname": self.program,
                        "/home/szpont/Documents/cli-check.txt": b"document",
                        "/etc/persist.txt": b"persistent-etc\n",
                        "/usr/persist.txt": b"persistent-usr\n",
                        "/home/szpont/persist.txt": home,
                        "/szpont/persist.txt": self.separate_data}[path]
            return data

        def stream(image, operation, path, limit, consume, timeout):
            self.assertEqual(operation, "cat")
            if image.name.endswith("-3.img"):
                self.assertEqual(path, "/szpont/persist.txt")
            data = contents(image, path)[:limit]
            for start in range(0, len(data), 17):
                consume(data[start:start + 17])

        def retry(guest, offset):
            self.assertEqual(offset, 35 * 512)
            with self.image.open("r+b") as disk:
                disk.seek(offset)
                disk.write(bytes(512))
            return 42

        # Scale down the sparse neighbor; keep real sector offsets and hashing.
        with patch.multiple(disk_test, MIB=1 if len(self.parts) == 2 else MIB, UefiGuest=self.guest, check_installer=Mock(),
                            retry_fsync=retry, extract=self.extract, check_ext2=self.checked,
                            check_replacement_counts=Mock(), inode=stat, run=debugfs,
                            stream_debugfs=stream):
            disk_test.boot_check(self.folder, self.image, self.folder, self.parts, None, template,
                             check_document=self.document, check_settings_directory=self.settings_directory)

    def separate_home(self, start=52):
        self.parts[0]["end"] = 39
        self.parts[1]["end"] = 49
        self.parts.append({"number": 3, "start": start, "end": 59})

    def test_adjacent_root_and_home_allow_boundary_writes(self):
        self.separate_home(start=50)

        def write(image, spare):
            with image.open("r+b") as disk:
                disk.seek(40 * 512)
                disk.write((b"B" if spare else b"A") * (20 * 512))

        self.teardown.side_effect = write
        self.boot()
        self.assertEqual(self.boots, ["first", "second"])
        self.commands.second.assert_any_call("cat /home/szpont/persist.txt")
        self.commands.second.assert_any_call("blockcheck freeze")
        self.assertEqual(self.extract.call_count, 4)

    def test_separate_home_reports_guest_path_and_inode_size(self):
        self.separate_home()
        self.separate_data += b"!" * 100
        with self.assertRaises(RuntimeError) as error:
            self.boot()
        self.assertEqual(str(error.exception), "first boot: persistent bytes: /home/szpont/persist.txt: "
                         "extra data: expected=16 actual=116 first differing byte offset=16")
        self.assertEqual(self.extract.call_count, 2)

    def test_home_invalid_geometry_prevents_start(self):
        self.separate_home()
        for number, start, end in ((1, 39, 49), (1, 40, 52), (2, 38, 39), (2, 49, 59),
                                   (2, 60, 59), (2, None, 59), (2, 52, 63), (2, 52, 64)):
            with self.subTest(number=number, start=start, end=end):
                (self.folder / "spare.img").unlink(missing_ok=True)
                self.parts[1].update(start=40, end=49)
                self.parts[number].update(start=start, end=end)
                with self.assertRaisesRegex(RuntimeError, "QEMU not started"):
                    self.boot()
                self.assertEqual(self.boots, [])

    def test_home_first_boot_checks_all_gaps_before_reboot(self):
        self.separate_home()

        def corrupt(image, spare):
            with image.open("r+b") as disk:
                for offset in (40 * 512 - 1, 50 * 512, 60 * 512):
                    disk.seek(offset)
                    disk.write(b"!")

        self.teardown.side_effect = corrupt
        with self.assertRaises(RuntimeError) as error:
            self.boot()
        self.assertEqual(self.boots, ["first"])
        for area in ("before root [0, 20480)", "between root and /home [25600, 26624)", "after /home [30720, 32768)"):
            self.assertIn(f"disk.img (/dev/sda) {area}", str(error.exception))

    def test_home_second_failure_keeps_gap_size_and_spare_diagnostics(self):
        self.separate_home()
        failure = TimeoutError("QEMU shutdown")

        def fail(image, spare):
            if spare:
                with image.open("r+b") as disk:
                    disk.seek(52 * 512 - 1)
                    disk.write(b"!")
                    disk.truncate(32769)
                with spare.open("r+b") as disk:
                    disk.seek(8 * MIB - 1)
                    disk.write(b"!")
                raise failure

        self.teardown.side_effect = fail
        with self.assertRaises(TimeoutError) as error:
            self.boot()
        self.assertIs(error.exception, failure)
        for text in ("disk.img (/dev/sdb) image size 32768 -> 32769", "disk.img (/dev/sdb) between root and /home",
                     "spare.img (/dev/sda) whole disk [0, 8388608)", "uefi-4cpu-second.log"):
            self.assertIn(text, failure.__notes__[0])

    def test_root_writes_and_zero_release_keep_original_snapshot(self):
        def change_root(image, spare):
            with image.open("r+b") as disk:
                disk.seek(60 * 512 - 1 if spare else 40 * 512)
                disk.write(b"!")

        self.teardown.side_effect = change_root
        with patch.object(disk_test, "image_baseline", wraps=image_baseline) as baseline:
            self.boot()
        self.assertEqual(self.boots, ["installer-first", "installer-second", "installer-third"])
        self.assertEqual(self.extract.call_count, 3)
        self.assertEqual(self.checked.call_args_list, [call(self.folder / f"after-{phase}-2.img")
                                                      for phase in ("first", "second", "third")])
        self.assertEqual(self.document.call_args_list, [call(self.folder / f"after-{phase}-2.img", phase)
                                                        for phase in ("first", "second", "third")])
        self.assertEqual(self.settings_directory.call_args_list,
                         [call(self.folder / f"after-{phase}-2.img", phase)
                          for phase in ("first", "second", "third")])
        for name, action in zip(self.boots, ("create", "update", "verify-updated")):
            commands = getattr(self.commands, name).call_args_list
            self.assertEqual([c.args[0] for c in commands if c.args[0].startswith("homecheck ")],
                             ([f"homecheck {action}", "homecheck utf8-crash"] if name == "installer-first" else
                              [f"homecheck {action}", "homecheck utf8-recover"] if name == "installer-second" else
                              [f"homecheck {action}"]))

        for cmd in ("mount", "cat /proc/cmdline", "cat /etc/persist.txt", "cat /usr/persist.txt",
                    "/usr/bin/persistent-uname -s"):
            getattr(self.commands, "installer-third").assert_any_call(cmd)
        self.assertEqual([disk.name for call in baseline.call_args_list for disk, *_ in call.args[0]],
                         ["disk.img", "spare.img"])

    def test_first_boot_rejects_corrupt_program(self):
        self.program = b"\xffname"
        with self.assertRaises(RuntimeError) as error:
            self.boot()
        self.assertEqual(str(error.exception),
                         "first boot: persistent bytes: /usr/bin/persistent-uname: content changed: "
                         "expected=5 actual=5 first differing byte offset=0")

    def test_second_boot_rejects_missing_appearance(self):
        self.second_metadata = None
        with self.assertRaisesRegex(RuntimeError, "appearance.conf"):
            self.boot()
        self.assertEqual(self.boots, ["installer-first", "installer-second"])

    def test_second_boot_requires_new_document_and_settings_inodes(self):
        self.second_inode = self.first_inode
        with self.assertRaisesRegex(RuntimeError, r"second boot: .*inode was not replaced"):
            self.boot()

    def test_third_boot_requires_second_boot_inodes(self):
        self.third_inode = 44
        with self.assertRaisesRegex(RuntimeError, r"third boot: .*inode expected 43, got 44"):
            self.boot()

    def test_second_boot_rejects_changed_appearance(self):
        self.second_appearance = self.updated_appearance.replace(b"150", b"125")
        with self.assertRaisesRegex(RuntimeError, "second boot: persistent bytes: .*appearance.conf"):
            self.boot()

    def test_second_boot_rejects_appearance_metadata(self):
        for metadata in (("symlink", 0o600, 1000, 1000), ("regular", 0o644, 1000, 1000),
                         ("regular", 0o600, 0, 1000), ("regular", 0o600, 1000, 0)):
            with self.subTest(metadata=metadata):
                self.second_metadata = metadata
                self.boots.clear()
                (self.folder / "spare.img").unlink(missing_ok=True)
                with self.assertRaisesRegex(RuntimeError, "second boot: persistent metadata: .*appearance.conf"):
                    self.boot()

    def test_third_boot_requires_user_verification(self):
        self.third_result = "HOMECHECK_PASS uid=0 gid=0"
        with self.assertRaisesRegex(RuntimeError, "homecheck verify-updated"):
            self.boot()

    def test_third_boot_rejects_stale_offline_home(self):
        self.third_data = b"persistent-home\n"
        with self.assertRaisesRegex(RuntimeError, "persistent bytes: /home/szpont/persist.txt"):
            self.boot()

    def test_third_boot_rejects_rolled_back_appearance(self):
        self.third_appearance = self.appearance
        with self.assertRaisesRegex(RuntimeError, "third boot: persistent bytes: .*appearance.conf"):
            self.boot()

    def test_settings_directory_callback_runs_after_every_cli_boot(self):
        failure = RuntimeError("second boot: /home/szpont/.config/szpontos: stale .szpont-ABC123")
        self.settings_directory.side_effect = [None, failure]
        with self.assertRaisesRegex(RuntimeError, r"second boot: /home/szpont/\.config/szpontos: stale"):
            self.boot()
        self.assertEqual(self.settings_directory.call_args_list,
                         [call(self.folder / "after-first-2.img", "first"),
                          call(self.folder / "after-second-2.img", "second")])

    def test_third_teardown_checks_original_disk_without_neighbor(self):
        def corrupt(image, spare):
            if len(self.boots) == 3:
                with image.open("r+b") as disk:
                    for sector in (36, 63):
                        disk.seek(sector * 512)
                        disk.write(b"!")

        self.teardown.side_effect = corrupt
        with self.assertRaises(RuntimeError) as error:
            self.boot()
        for text in ("UEFI CLI third", "disk.img (/dev/sda) before root", "disk.img (/dev/sda) after root",
                     "uefi-1cpu-installer-third.log"):
            self.assertIn(text, str(error.exception))

    def test_first_teardown_corruption_blocks_reboot(self):
        for offset in (512, 35 * 512, 36 * 512, 63 * 512):
            with self.subTest(offset=offset):
                self.boots.clear()
                self.image.write_bytes(bytes(64 * 512))
                (self.folder / "spare.img").unlink(missing_ok=True)

                def corrupt(image, spare):
                    with image.open("r+b") as disk:
                        disk.seek(offset)
                        disk.write(b"!")

                self.teardown.side_effect = corrupt
                region = "after root [30720, 32768)" if offset >= 30720 else "before root [0, 20480)"
                with self.assertRaises(RuntimeError) as error:
                    self.boot()
                self.assertIn(f"UEFI CLI first: modified disk.img (/dev/sda) {region}", str(error.exception))
                self.assertIn("uefi-1cpu-installer-first.log", str(error.exception))
                self.assertEqual(self.boots, ["installer-first"])

    def test_second_teardown_reports_both_devices_and_size(self):
        def corrupt(image, spare):
            if spare:
                with spare.open("r+b") as disk:
                    disk.seek(-1, 2)
                    disk.write(b"!")
                with image.open("r+b") as disk:
                    disk.seek(60 * 512)
                    disk.write(b"!")
                    disk.truncate(32769)

        self.teardown.side_effect = corrupt
        with self.assertRaises(RuntimeError) as error:
            self.boot()
        for text in ("UEFI CLI second", "disk.img (/dev/sdb) image size 32768 -> 32769 [32768, 32769)",
                     "disk.img (/dev/sdb) after root [30720, 32768)", "spare.img (/dev/sda) whole disk [0, 8706)",
                     "uefi-4cpu-installer-second.log"):
            self.assertIn(text, str(error.exception))

    def test_close_failure_keeps_read_diagnostics(self):
        failure = TimeoutError("QEMU shutdown")

        def fail(image, spare):
            image.write_bytes(bytes(31000))
            raise failure

        self.teardown.side_effect = fail
        with self.assertRaises(TimeoutError) as error:
            self.boot()
        self.assertIs(error.exception, failure)
        self.assertIn("disk.img (/dev/sda) after root [30720, 32768) read failed: unexpected EOF",
                      failure.__notes__[0])
        self.assertIn("uefi-1cpu-installer-first.log", failure.__notes__[0])


class FaultIntegrityTests(unittest.TestCase):
    scenarios = (test_uefi.flush_failure, test_uefi.shutdown_failure, test_uefi.home_shutdown_failure)
    cancellation = "[INIT] Could not cleanly unmount filesystem; shutdown cancelled: Input/output error"
    root_rw = "/dev/sda2 on / type ext2 (rw)"
    home_rw = "/dev/sda3 on /home type ext2 (rw)"
    marker_stat = "/bin/ls --numeric-stat {marker}"
    marker_cat = "cat {marker}"

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.image = self.folder / "system.img"
        self.image.write_bytes(bytes(96 * 512))
        self.template = self.folder / "vars.fd"
        self.template.touch()
        self.boots = []
        self.reboot = Mock(boot="[BOOT] Starting /bin/init from /dev/sda2 as PID 1")
        self.responses = {
            "mount": self.root_rw + "\n" + self.home_rw,
            self.marker_stat: f"{self.marker_stat}\n0 0 100644 12 {{marker}}\n__PART_STATUS_0\n",
            self.marker_cat: f"{self.marker_cat}\nflush-retry\n__PART_STATUS_0\n",
            "/bin/ls --numeric-stat {after_file}":
                "/bin/ls --numeric-stat {after_file}\n0 0 100644 13 {after_file}\n__PART_STATUS_0\n",
            "cat {after_file}": "cat {after_file}\nafter-cancel\n__PART_STATUS_0\n",
            "echo after-cancel > {after_file}": "",
            "echo reboot-write > {new_file}": "",
        }
        self.reboot.poweroff.return_value = "VFS: Unmounted '/home'\nRemounted '/' read-only\nPower down machine"
        self.parts = [{"start": 35, "end": 38},
                      {"number": 2, "start": 40, "end": 49, "partuuid": "guid"},
                      {"number": 3, "start": 52, "end": 59}]

    def test_shutdown_selector_and_default_order(self):
        root = self.folder / "rootfs"
        (root / "etc").mkdir(parents=True)
        (root / "lib").mkdir()
        (root / "lib/libm.so").touch()
        full = ["rejection_checks", "build_image", "verify_contents", "boot_check",
                "boot_mutation_checks", "flush_failure", "shutdown_failure", "home_shutdown_failure"]
        for flags, expected in [(["--shutdown-recovery"], ["build_image", *full[-2:]]), ([], full)]:
            calls = Mock()
            calls.verify_contents.return_value = (self.parts, [])
            calls.build_image.return_value = self.parts
            with patch.object(sys, "argv", ["test_uefi.py", *flags, str(self.folder)]), \
                    patch.multiple(test_uefi, check_tools=Mock(return_value=(None, self.template)),
                                   **{name: getattr(calls, name) for name in full}), \
                    patch.object(test_uefi.tarfile, "open") as archive:
                archive.return_value.__enter__.return_value.getmember.return_value.size = 1
                test_uefi.main()
            self.assertEqual([entry[0] for entry in calls.mock_calls], expected)
            self.assertEqual(archive.called, not flags)
            self.assertEqual(calls.shutdown_failure.call_args, calls.home_shutdown_failure.call_args)
            self.assertEqual(calls.shutdown_failure.call_args.args[3], self.parts)

    def exercise(self, scenario, sector=None, stage=None, failure=None, *, cancellation=None,
                 mounts=None, contents="flush-retry", persisted=b"flush-retry\n", reboot_sector=None,
                 reboot_marker=b"flush-retry\n", reboot_write=b"reboot-write\n", after_read="after-cancel"):
        shutdown = scenario is not test_uefi.flush_failure
        home = scenario is test_uefi.home_shutdown_failure
        prefix = "home-shutdown" if home else "shutdown"
        paths = dict(marker="/home/szpont/flush-retry.txt" if home else "/etc/flush-retry.txt",
                     after_file="/home/szpont/after-cancel.txt" if home else "/etc/after-cancel.txt",
                     new_file="/etc/reboot-write.txt" if home else "/home/szpont/reboot-write.txt")
        responses = {cmd.format(**paths): reply.format(**paths) for cmd, reply in self.responses.items()}
        self.reboot.reset_mock()
        self.reboot.command.side_effect = responses.__getitem__
        self.boots.clear()

        @contextmanager
        def session(build, image, variables, code, cpus, phase, **options):
            self.assertNotEqual(image, self.image)
            self.boots.append((image, variables, phase))
            if phase == f"{prefix}-reboot":
                self.assertEqual(options, {})
                self.assertEqual(self.boots[0], (image, variables, f"{prefix}-error"))
                self.assertEqual(check.call_count, 2)
                with image.open("rb") as disk:
                    disk.seek(40 * 512)
                    self.assertEqual(disk.read(4), b"root")
                    disk.seek(52 * 512)
                    self.assertEqual(disk.read(4), b"home")
                if stage == "reboot":
                    raise failure
                self.reboot.log = build / f"uefi-{cpus}cpu-{phase}.log"
                yield self.reboot
                if reboot_sector is not None:
                    with image.open("r+b") as disk:
                        disk.seek(reboot_sector * 512)
                        disk.write(b"!")
                return
            guest = Mock(log=build / f"uefi-{cpus}cpu-{phase}.log")
            if shutdown:
                guest.boot = "[BOOT] Starting /bin/init from /dev/sda2 as PID 1"
                expected = self.cancellation if home else "Root flush failed; shutdown cancelled"
                guest.until.return_value = expected if cancellation is None else cancellation
                both = self.root_rw + "\n" + self.home_rw
                remaining = both if home else self.root_rw
                guest.command.side_effect = [
                    both, *([] if home else [""]), "", remaining if mounts is None else mounts, contents, "",
                    self.marker_stat.format(**paths) + f"\n0 0 100644 12 {paths['marker']}\n__PART_STATUS_0\n",
                    self.marker_cat.format(**paths) + "\nflush-retry\n__PART_STATUS_0\n",
                    f"/bin/ls --numeric-stat {paths['after_file']}\n0 0 100644 13 {paths['after_file']}\n__PART_STATUS_0\n",
                    f"cat {paths['after_file']}\n{after_read}\n__PART_STATUS_0\n",
                ]
                guest.poweroff.return_value = "Remounted '/' read-only\nPower down machine"
                if home:
                    guest.poweroff.return_value = "VFS: Unmounted '/home'\n" + guest.poweroff.return_value
            else:
                guest.boot = ("[BOOT] Cannot mount /dev/sda2 on /newroot for PARTUUID=guid "
                              "(Input/output error); using rescue\n" + disk_test.RESCUE_HELP)
                guest.command.side_effect = {"mount": "rootfs on / type ramfs", "uname -s": "SzpontOS"}.__getitem__
            try:
                if stage == "start":
                    raise failure
                if stage == "command":
                    guest.command.side_effect = failure
                yield guest
                if shutdown:
                    guest.flush_errors.assert_called_with(False, 60 * 512)
                    guest.poweroff.assert_called_once()
                if home:
                    guest.assert_has_calls([
                        call.command("mount"), call.flush_errors(True),
                        call.command("echo flush-retry > /home/szpont/flush-retry.txt"),
                        call.proc.stdin.write(b"poweroff\n"), call.proc.stdin.flush(),
                        call.until(ANY, timeout=30), call.command("mount"),
                        call.command("cat /home/szpont/flush-retry.txt"),
                        call.flush_errors(False, 60 * 512),
                        call.command("echo after-cancel > /home/szpont/after-cancel.txt"),
                        call.command("/bin/ls --numeric-stat /home/szpont/flush-retry.txt"),
                        call.command("cat /home/szpont/flush-retry.txt"),
                        call.command("/bin/ls --numeric-stat /home/szpont/after-cancel.txt"),
                        call.command("cat /home/szpont/after-cancel.txt"), call.poweroff(),
                    ])
            finally:
                with image.open("r+b") as disk:
                    disk.seek(40 * 512)
                    disk.write(b"root")
                    if shutdown:
                        disk.seek(52 * 512)
                        disk.write(b"home")
                        disk.seek(60 * 512)
                        disk.write(bytes(512))
                    if sector is not None:
                        disk.seek(sector * 512)
                        disk.write(b"!")
                if stage == "close":
                    raise failure

        extract, check, run = Mock(), Mock(), Mock()
        after = ([reboot_write, reboot_marker, b"after-cancel\n"] if home else
                 [reboot_marker, b"after-cancel\n", reboot_write])
        run.side_effect = [Mock(stdout=data) for data in [persisted, b"after-cancel\n", *after]]
        baseline = Mock(wraps=image_baseline)
        with patch.multiple(test_uefi, UefiGuest=session, extract=extract, check_ext2=check, run=run,
                            image_baseline=baseline):
            scenario(self.folder, self.image, self.folder, self.parts, None, self.template)
        baseline.assert_called_once()
        if shutdown:
            self.assertEqual(len(self.boots), 2)
            self.reboot.command.assert_has_calls([call(command) for command in responses
                                                  if not command.startswith("echo after-cancel")])
            self.reboot.poweroff.assert_called_once()
            self.assertEqual([args.args[1] for args in extract.call_args_list], self.parts[1:] * 2)
            self.assertEqual(check.call_args_list, [call(args.args[2]) for args in extract.call_args_list])
            images = [args.args[2] for args in extract.call_args_list]
            self.assertEqual(len(set(images)), 4)
            marker = "/szpont/flush-retry.txt" if home else "/etc/flush-retry.txt"
            after = "/szpont/after-cancel.txt" if home else "/etc/after-cancel.txt"
            if home:
                files = [(marker, images[1]), (after, images[1]),
                         ("/etc/reboot-write.txt", images[2]),
                         (marker, images[3]), (after, images[3])]
            else:
                files = [(marker, images[0]), (after, images[0]),
                         (marker, images[2]), (after, images[2]),
                         ("/szpont/reboot-write.txt", images[3])]
            self.assertEqual(run.call_args_list, [
                call("debugfs", "-R", f"cat {path}", disk, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                for path, disk in files])

    def test_shutdown_cancellation_gate(self):
        for scenario, message in zip(self.scenarios[1:], ["Root flush failed; shutdown cancelled", self.cancellation]):
            for options, error in [({"cancellation": message + "\nPower down machine"}, "hardware shutdown"),
                                   ({"cancellation": message + "\nusing rescue"}, "entered rescue"),
                                   ({"mounts": self.home_rw}, "root not rw"),
                                   ({"after_read": "wrong"}, "incorrect marker content: .*after-cancel")]:
                with self.subTest(scenario=scenario.__name__, options=options):
                    with self.assertRaisesRegex(RuntimeError, error) as caught:
                        self.exercise(scenario, **options)
                    self.assertEqual(len(self.boots), 1)
                    self.assert_phase_log(caught.exception)

    def test_shutdown_reboot_integrity_gate(self):
        for scenario in self.scenarios[1:]:
            for options, error, boots in [({"sector": 35}, "before root", 1),
                                          ({"persisted": b"flush-retry"}, "did not preserve", 1),
                                          ({"reboot_sector": 60}, "after home", 2),
                                          ({"reboot_marker": b""}, "did not preserve .*flush-retry", 2),
                                          ({"reboot_write": b""}, "did not preserve .*reboot-write", 2),
                                          ({"stage": "reboot", "failure": TimeoutError("startup")}, "startup", 2)]:
                with self.subTest(scenario=scenario.__name__, options=options):
                    with self.assertRaisesRegex((RuntimeError, TimeoutError), error) as caught:
                        self.exercise(scenario, **options)
                    self.assertEqual(len(self.boots), boots)
                    self.assert_phase_log(caught.exception)

    def assert_phase_log(self, error):
        log = self.folder / f"uefi-4cpu-{self.boots[-1][2]}.log"
        self.assertIn(str(log), "\n".join([str(error), *getattr(error, "__notes__", [])]))

    def test_shutdown_reboot_rejects_bad_guest_state(self):
        for boot, replies, error in [
            ("[BOOT] Starting /bin/init", {}, "disk init"),
            (self.reboot.boot + "\nusing rescue", {}, "entered rescue"),
            (self.reboot.boot, {"mount": self.home_rw}, "root not rw"),
            (self.reboot.boot, {"mount": self.root_rw}, "/home not rw"),
        ]:
            with patch.dict(self.responses, replies), patch.object(self.reboot, "boot", boot):
                for scenario in self.scenarios[1:]:
                    with self.subTest(scenario=scenario.__name__, error=error):
                        with self.assertRaisesRegex(RuntimeError, error) as caught:
                            self.exercise(scenario)
                        self.assert_phase_log(caught.exception)
        self.reboot.poweroff.return_value = "Power down machine"
        for scenario in self.scenarios[1:]:
            with self.assertRaisesRegex(RuntimeError, "unclean poweroff"):
                self.exercise(scenario)

    def test_shutdown_reboot_rejects_invalid_marker(self):
        for command, data, error in [
            (self.marker_stat, "0 0 100644 13 {marker}\n", "size"),
            (self.marker_stat, "0 0 100644 12 /tmp/flush-retry.txt\n", "metadata"),
            (self.marker_stat, "0 0 120777 12 {marker}\n", "type"),
            (self.marker_cat, "flush-retry", "content"),
            (self.marker_cat, "flush-retry\nextra\n", "content"),
            (self.marker_cat, "flush-wrong\n", "content"),
        ]:
            reply = f"{command}\n{data}__PART_STATUS_0\n"
            with patch.dict(self.responses, {command: reply}):
                for scenario in self.scenarios[1:]:
                    with self.subTest(scenario=scenario.__name__, data=data):
                        with self.assertRaisesRegex(RuntimeError, f"incorrect marker {error}: .*flush-retry.txt") as caught:
                            self.exercise(scenario)
                        self.assert_phase_log(caught.exception)

    def test_home_shutdown_rejects_wrong_failure_mounts_and_data_loss(self):
        for options, error in [
            ({"cancellation": "Root flush failed; shutdown cancelled"}, "missing PID 1"),
            ({"cancellation": self.cancellation + "\nPower down machine"}, "hardware shutdown"),
            ({"mounts": self.home_rw}, "root not rw"),
            ({"mounts": self.root_rw + "\n/dev/sda3 on /home type ext2 (ro)"}, "/home not rw"),
            ({"contents": "cat /home/szpont/flush-retry.txt"}, "lost bytes"),
            ({"persisted": b"flush-retry"}, "did not preserve"),
        ]:
            with self.subTest(options=options), self.assertRaisesRegex(RuntimeError, error):
                self.exercise(test_uefi.home_shutdown_failure, **options)

    def test_allowed_writes_and_zero_release(self):
        for scenario in self.scenarios:
            self.exercise(scenario)
        with self.assertRaisesRegex(RuntimeError, "after root"):
            self.exercise(test_uefi.flush_failure, 52)

    def test_protected_sectors_and_size(self):
        for scenario in self.scenarios:
            tail = "after root" if scenario is test_uefi.flush_failure else "after home"
            middle = "after root" if scenario is test_uefi.flush_failure else "between root and home"
            for sector, region in [(1, "before root"), (35, "before root"), (39, "before root"),
                                   (50, middle), (60, tail), (62, tail), (95, tail), (96, "image size")]:
                with self.subTest(scenario=scenario.__name__, sector=sector):
                    with self.assertRaisesRegex(RuntimeError, f"modified .*{region}"):
                        self.exercise(scenario, sector)

    def test_nonzero_release_prevents_start(self):
        with self.image.open("r+b") as disk:
            disk.seek(60 * 512)
            disk.write(b"!")
        for scenario in (test_uefi.shutdown_failure, test_uefi.home_shutdown_failure):
            with self.assertRaisesRegex(RuntimeError, "fault-release sector contains data"):
                self.exercise(scenario)

    def test_guest_failure_preserves_cause_and_teardown_diagnostics(self):
        for scenario in self.scenarios:
            for stage in ("start", "command", "close"):
                with self.subTest(scenario=scenario.__name__, stage=stage):
                    failure = TimeoutError(stage)
                    with self.assertRaises(TimeoutError) as error:
                        self.exercise(scenario, 35, stage, failure)
                    self.assertIs(error.exception, failure)
                    self.assertIn("before root [0, 20480)", failure.__notes__[0])
                    self.assertIn("uefi-4cpu-", failure.__notes__[0])


if __name__ == "__main__":
    unittest.main()

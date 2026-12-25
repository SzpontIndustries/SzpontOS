"""Host regressions for installer --verify console responses."""
from io import BytesIO
from pathlib import Path
import shutil
import struct
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, call, patch
import zlib

from disk_test import check_ext2, inode, run
from uefi_tools import require_tools
from installer_manifest import MANIFEST_HEADER, MANIFEST_RECORD, ManifestRecord, check_full_iso_manifests, read_manifest
from test_installer_uefi import (FSTAB, INSPECT, INSPECTION_MESSAGES, MARKER, METADATA_CASES, UNCOMMITTED, VERIFY,
                                 check_diagnosis, check_missing, check_verification, contents, inspect_from_iso,
                                  check_all_output, check_desktop_only, check_metadata_snapshot, esp_fault_offsets,
                                  mutate_commit, mutate_content, mutate_metadata, desktop_install, verify_all,
                                  verify_all_from_iso, verify_esp, verify_esp_from_iso)


MISSING = "/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted."
COMMITTED = "/dev/sda: Root fstab and installation commit match PARTUUID. Bootability not verified."
MATCH = "Required files match the current ISO manifest."
ERROR = "szpontinstall: /install/bin/init: content verification failed"
FAILED = "File verification against the current ISO failed. This alone does not prove disk damage."
UNCHECKED = "Files not checked against the current ISO."
REQUIRES_FSTAB = "File comparison requires a matching root entry in /etc/fstab."
PROFILE = "File comparison profile: cli"
CLI_ROOT = "Verification passed: /dev/sda, profile cli, Ext2 only. Desktop-only files were not checked."
CLI_ALL = "Verification passed: /dev/sda, profile cli, ESP and Ext2 match. Desktop-only files were not checked."
DESKTOP_ALL = "Verification passed: /dev/sda, profile desktop, ESP and Ext2 match."
SOURCE = PROFILE + "\nChecking the current ISO manifest and live files..."
START = "Verifying 123456 bytes on /dev/sda2..."
DONE = "Verified: 123/123 entries"
MAIN = "etc/szpontinstall.manifest"
CLI = "szpontinstall/cli.manifest"


def encode_manifest(entries):
    records = b"".join(struct.pack("<IIHHHc256s104sx", *entry) for entry in entries)
    return struct.pack("<8sII", b"SZDEP001", len(entries), zlib.crc32(records)) + records


def manifest(entries):
    return encode_manifest([ManifestRecord(0, 0, 0o755, 0, 0, kind, path, b"") for kind, path in entries])


def files(count):
    return manifest([(b"f", f"file{i:03d}".encode()) for i in range(count)])


class EspVerificationTest(unittest.TestCase):
    guid = "12345678-1234-4567-89ab-123456789abc"
    valid = f"/dev/sda: ESP: all four boot files match the current ISO and root PARTUUID={guid}. Bootability not verified."
    metadata = "szpontinstall: /dev/sda: ESP: FAT32 metadata mismatch"
    mismatch = "szpontinstall: /dev/sda: ESP: file content mismatch: boot/limine/limine.conf"

    def setUp(self):
        self.image = Path(self.enterContext(tempfile.TemporaryDirectory())) / "installed.img"
        self.esp = {"start": 2, "end": 4}
        self.config = f"cmdline: root=PARTUUID={self.guid}\n".encode()
        self.image.write_bytes(self.config.ljust(2560, b"\0") + self.config)

    def test_requires_unique_complete_config_inside_esp(self):
        original = self.image.read_bytes()
        for positions in ((), (1024, 1700), (1023,), (2561 - len(self.config),)):
            data = bytearray(original)
            for pos in positions:
                data[pos:pos + len(self.config)] = self.config
            self.image.write_bytes(data)
            with self.subTest(positions=positions), self.assertRaisesRegex(RuntimeError, "exactly one"):
                esp_fault_offsets(self.image, self.esp, self.config)
            self.assertEqual(self.image.read_bytes(), data)

    @patch("test_installer_uefi.Guest")
    def test_independent_single_byte_faults(self, guest_class):
        data = bytearray(self.image.read_bytes())
        pos = 2560 - len(self.config)
        data[pos:2560] = self.config
        self.image.write_bytes(data)
        sessions = []

        def session(iso, name, images, sector):
            sessions.append((name, images[0].read_bytes()))
            return guest_class.return_value

        guest_class.side_effect = session
        guest = guest_class.return_value.__enter__.return_value
        responses, calls = [], []
        for status, result in ((0, self.valid), (1, self.metadata), (1, self.mismatch)):
            responses.extend([result, "rootfs on / type ramfs", "bin etc usr"] * 2)
            calls.extend([call("/usr/bin/szpontinstall --verify-esp --disk /dev/sda", status=status, timeout=300),
                          call("mount"), call("ls /")] * 2)
        guest.command.side_effect = responses
        with patch("test_installer_uefi.run") as run:
            run.return_value.stdout = self.config
            verify_esp(None, self.image, [self.esp, {"partuuid": self.guid}])
        self.assertEqual(guest.command.call_args_list, calls)
        self.assertEqual(guest.poweroff.call_count, 3)
        self.assertEqual(self.image.read_bytes(), data)
        self.assertEqual(len(sessions), 3)
        for (name, actual), (variant, offset) in zip(sessions, [("valid", None), ("metadata", 1060), ("config", pos)]):
            expected = data.copy()
            if offset is not None:
                expected[offset] ^= 1
            self.assertEqual(name, f"installer-verify-esp-{variant}")
            self.assertEqual(actual, expected)

    @patch("test_installer_uefi.Guest")
    def test_rejects_wrong_diagnosis_and_side_effects(self, guest_class):
        guest = guest_class.return_value.__enter__.return_value
        for variant, output in (("valid", self.valid.replace(self.guid, "wrong")), ("config", self.metadata),
                                ("metadata", self.mismatch), ("config", self.mismatch + "\n" + self.valid),
                                ("config", self.mismatch.replace("limine.conf", "other")),
                                ("metadata", self.metadata + "\n" + self.metadata)):
            guest.command.side_effect = [output]
            with self.subTest(output=output), self.assertRaises(RuntimeError):
                verify_esp_from_iso(None, self.image, variant, self.guid)
        for cleanup in (["type ext2"], ["rootfs", "bin install"]):
            guest.command.side_effect = [self.valid, *cleanup]
            with self.assertRaises(RuntimeError):
                verify_esp_from_iso(None, self.image, "valid", self.guid)
        guest.command.side_effect = [self.valid, "rootfs", "bin"] * 2
        guest.poweroff.side_effect = lambda: self.image.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "changed the valid disk"):
            verify_esp_from_iso(None, self.image, "valid", self.guid)


class AllVerificationTest(unittest.TestCase):
    esp_error = "szpontinstall: ESP: file content mismatch: boot/limine/limine.conf"
    cleanup = ["rootfs on / type ramfs", "bin etc usr"]
    hint = ("Next step: For a CLI installation: szpontinstall --verify-all --disk /dev/sda\n"
            "For a desktop installation, use the full ISO: szpontinstall --verify-all --disk /dev/sda --profile desktop")
    inspection = [f"{COMMITTED}\n{hint}", *cleanup]
    backup = "Recovery: Back up your data. Use the original installation ISO to check the "
    recovery = {
        (False, False): "Recovery: Try a UEFI boot without the ISO. Bootability is not guaranteed.",
        (True, False): backup + "ESP metadata and boot files.",
        (False, True): backup + "Ext2 metadata and files.",
        (True, True): backup + "metadata and files on both ESP and Ext2.",
    }

    def response(self, esp, root):
        return "\n".join([SOURCE, START, ERROR if root else DONE,
                          "/dev/sda: ESP: " + ("mismatch" if esp else "match"),
                          self.esp_error if esp else "",
                          "/dev/sda: Ext2: " + ("mismatch" if root else "match"),
                          COMMITTED, FAILED if root else MATCH, self.recovery[esp, root],
                          "" if esp or root else CLI_ALL])

    def test_requires_exact_success_scope(self):
        output = self.response(False, False)
        for wrong in ("", CLI_ROOT, DESKTOP_ALL, CLI_ALL.split(" Desktop-only")[0],
                      CLI_ALL.replace("sda", "sdb"), CLI_ALL + "\n" + CLI_ALL):
            with self.subTest(wrong=wrong), self.assertRaises(RuntimeError):
                check_all_output(output.replace(CLI_ALL, wrong), False, False)
        for esp, root in ((True, False), (False, True), (True, True)):
            with self.subTest(esp=esp, root=root), self.assertRaises(RuntimeError):
                check_all_output(self.response(esp, root) + CLI_ALL, esp, root)

    def test_complete_files_without_commit(self):
        recovery = self.backup + "uncommitted Ext2 installation."
        output = "\n".join([SOURCE, START, DONE, "/dev/sda: ESP: match", "/dev/sda: Ext2: mismatch",
                            MISSING, MATCH, recovery])
        check_all_output(output, False, False, uncommitted=True)
        with self.assertRaises(RuntimeError):
            check_all_output(output + "\n" + CLI_ALL, False, False, uncommitted=True)
        for line, wrong in ((MISSING, COMMITTED), (MATCH, FAILED), (MATCH, UNCHECKED), (MATCH, ERROR),
                            (DONE, "Verified: 122/123 entries"), ("ESP: match", "ESP: mismatch"),
                            ("Ext2: mismatch", "Ext2: match"), (recovery, self.recovery[False, True])):
            with self.subTest(wrong=wrong), self.assertRaises(RuntimeError):
                check_all_output(output.replace(line, wrong), False, False, uncommitted=True)

    def test_requires_one_correct_recovery(self):
        for (esp, root), hint in self.recovery.items():
            output = self.response(esp, root)
            for replacement in ("", hint + "\n" + hint, *self.recovery.values()):
                if replacement == hint:
                    continue
                with self.subTest(esp=esp, root=root, replacement=replacement), self.assertRaises(RuntimeError):
                    check_all_output(output.replace(hint, replacement), esp, root)

    @patch("test_installer_uefi.Guest")
    @patch("test_installer_uefi.boot_variant")
    @patch("test_installer_uefi.run")
    def test_matrix(self, run, boot, guest_class):
        iso, image = self.live_iso({MAIN: files(123)})
        config = b"cmdline: root=PARTUUID=1234"
        data = bytes(600) + config + bytes(1024)
        image.write_bytes(data)
        parts = [{"start": 1, "end": 1}, {"start": 2}]
        run.return_value.stdout = config
        copies = []
        cases = iter([("valid", False, False), ("esp", True, False),
                      ("root", False, True), ("both", True, True)])

        def change_root(base, candidate, layout, case, mutate):
            self.assertEqual((base, layout, mutate), (image, parts, mutate_content))
            candidate.write_bytes(base.read_bytes()[:-1] + b"X")

        def session(iso, name, images, sector, *, desktop):
            self.assertFalse(desktop)
            variant, esp, root = next(cases)
            self.assertEqual(name, f"installer-verify-all-{variant}")
            self.assertFalse(any(path.exists() for path in copies))
            disk, = images
            if esp or root:
                self.assertNotEqual(disk, image)
                copies.append(disk)
            expected = bytearray(data)
            if esp:
                expected[600] ^= 1
            if root:
                expected[-1] = ord("X")
            self.assertEqual(disk.read_bytes(), expected)
            guest = guest_class.return_value.__enter__.return_value
            initial = [] if root else self.inspection
            guest.command.side_effect = initial + [self.response(esp, root), *self.cleanup] * 2 + self.inspection
            return guest_class.return_value

        boot.side_effect = change_root
        guest_class.side_effect = session
        verify_all(iso, image, parts)
        guest = guest_class.return_value.__enter__.return_value
        self.assertEqual(guest.poweroff.call_count, 4)
        cleanup = [call("mount"), call("ls /")]
        expected = []
        for variant, status in (("valid", 0), ("esp", 1), ("root", 1), ("both", 1)):
            if variant in ("valid", "esp"):
                expected += [call(INSPECT), *cleanup]
            expected += [call("/usr/bin/szpontinstall --verify-all --disk /dev/sda", status=status, timeout=300),
                         *cleanup] * 2 + [call(INSPECT), *cleanup]
        self.assertEqual(guest.command.call_args_list, expected)
        self.assertEqual(image.read_bytes(), data)
        self.assertFalse(any(path.exists() for path in copies))

    def test_requires_both_results_and_causes(self):
        output = self.response(True, True)
        for line in (PROFILE, "/dev/sda: ESP: mismatch", "/dev/sda: Ext2: mismatch", self.esp_error, ERROR):
            for replacement in ("", line + "\n" + line, line + " unexpected"):
                with self.subTest(line=line, replacement=replacement), self.assertRaises(RuntimeError):
                    check_all_output(output.replace(line, replacement), True, True)
        for invalid in (self.response(False, True), self.response(True, False), output.replace("init", "sh"),
                        output.replace("limine.conf", "kernel"), output + "\n/dev/sda: ESP: match"):
            with self.assertRaises(RuntimeError):
                check_all_output(invalid, True, True)

    @patch("test_installer_uefi.Guest")
    def test_rejects_invalid_hint_before_verification(self, guest_class):
        guest = guest_class.return_value.__enter__.return_value
        iso, image = self.live_iso({MAIN: files(123)})
        for hint in ("", self.hint + "\n" + self.hint, self.hint.replace("sda", "sdb"),
                     self.hint.splitlines()[0], self.hint.replace("full ISO", "ISO"),
                     self.hint.replace("--profile desktop", "--profile cli"),
                     self.hint.replace("--verify-all", "--verify"), self.hint + " ; ls"):
            with self.subTest(hint=hint):
                guest.command.reset_mock()
                guest.command.return_value = f"{COMMITTED}\n{hint}"
                with self.assertRaisesRegex(RuntimeError, "expected exactly one Next step:"):
                    verify_all_from_iso(iso, image, "esp", esp_changed=True)
                guest.command.assert_called_once_with(INSPECT)

    @patch("test_installer_uefi.Guest")
    def test_rejects_side_effects_and_second_attempt_failure(self, guest_class):
        guest = guest_class.return_value.__enter__.return_value
        iso, image = self.live_iso({MAIN: files(123)})
        attempt = [self.response(False, False), *self.cleanup]
        for second in ([""], [attempt[0], "type ext2"], [attempt[0], "rootfs", "bin install"]):
            guest.command.side_effect = self.inspection + attempt + second
            with self.assertRaises(RuntimeError):
                verify_all_from_iso(iso, image, "valid")
        guest.command.side_effect = self.inspection + attempt * 2 + self.inspection
        guest.poweroff.side_effect = lambda: image.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "changed the valid disk"):
            verify_all_from_iso(iso, image, "valid")

    def test_desktop_only_manifest(self):
        target = b"usr/bin/szpontdesktop"
        desktop = [(b"f", target)]
        cli = [(b"f", b"bin/init")]
        for main, subset in ((desktop, cli), ([(b"f", target + b"2")], cli), (desktop * 2, cli),
                             ([(b"d", target)], cli), (desktop, desktop), (desktop, [(b"d", target)])):
            iso, _ = self.live_iso({MAIN: manifest(main), CLI: manifest(subset)})
            with self.subTest(main=main, subset=subset), tarfile.open(iso.parent / "initramfs.tar") as live:
                if main == desktop and subset == cli:
                    check_desktop_only(live, "/usr/bin/szpontdesktop")
                else:
                    with self.assertRaises(RuntimeError):
                        check_desktop_only(live, "/usr/bin/szpontdesktop")

    def live_iso(self, manifests):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        iso, image = folder / "live.iso", folder / "installed.img"
        image.write_bytes(b"base")
        with tarfile.open(folder / "initramfs.tar", "w") as live:
            for path, data in manifests.items():
                member = tarfile.TarInfo(path)
                if data is None:
                    member.type = tarfile.SYMTYPE
                    member.linkname = MAIN if path == CLI else CLI
                    live.addfile(member)
                else:
                    member.size = len(data)
                    live.addfile(member, BytesIO(data))
        return iso, image

    def test_full_manifest_records(self):
        entries = [ManifestRecord(0, 0, 0o755, 0, 0, b"d", b"bin", b""),
                   ManifestRecord(size=0, crc32=0, mode=0o777, uid=1, gid=2,
                                  kind=b"l", path=b"bin/alias", link=b"tool"),
                   ManifestRecord(0, 0, 0o7777, 0, 0, b"f", b"bin/empty", b""),
                   ManifestRecord(size=123, crc32=0xf1234567, mode=0o4755, uid=42, gid=17,
                                  kind=b"f", path=b"bin/tool", link=b"")]
        tool = entries[-1]
        entries.extend(tool._replace(path=path) for path in (b"bin/tool2", b"bin/\x80", b"bin/\xff"))
        iso, _ = self.live_iso({MAIN: encode_manifest(entries), CLI: encode_manifest(entries)})
        with tarfile.open(iso.parent / "initramfs.tar") as live:
            for name in (MAIN, CLI):
                self.assertEqual(read_manifest(live, name), entries)

    @patch("test_installer_uefi.Guest")
    def test_manifest_metadata_before_guest(self, guest_class):
        directory = ManifestRecord(0, 0, 0o755, 0, 0, b"d", b"bin", b"")
        file = directory._replace(kind=b"f", path=b"bin/tool")
        alias = file._replace(kind=b"l", link=b"tool", path=b"bin/alias")
        cases = (
            (file, "kind", b"\xff", r"kind b'\xff'"),
            (file, "mode", 0o10000, "mode 0o10000"),
            (file, "link", b"bad\n\xff", r"link b'bad\n\xff'"),
            (directory, "link", b"tool", "link b'tool'"),
            (alias, "link", b"", "link b''"),
            (directory, "size", 1, "size 1"),
            (alias, "size", 42, "size 42"),
            (directory, "crc32", 1, "crc32 0x00000001"),
            (alias, "crc32", 0xf1234567, "crc32 0xf1234567"),
        )
        first = directory._replace(path=b"app")
        for entry, field, value, diagnostic in cases:
            valid = encode_manifest([first, entry])
            malformed = encode_manifest([first, entry._replace(**{field: value})])
            stale = valid[:MANIFEST_HEADER.size] + malformed[MANIFEST_HEADER.size:]
            for profile, name in (("desktop", MAIN), ("cli", CLI)):
                for data, reason in ((stale, "CRC32 mismatch"), (malformed, f"record 2 {diagnostic}")):
                    with self.subTest(profile=profile, kind=entry.kind, field=field, reason=reason):
                        members = {MAIN: valid, CLI: valid}
                        members[name] = data
                        iso, image = self.live_iso(members)
                        with self.assertRaises(RuntimeError) as error:
                            verify_all_from_iso(iso, image, profile, full_iso=True, profile=profile)
                        self.assertTrue(str(error.exception).startswith(f"{name}: {reason}"), error.exception)
                        guest_class.assert_not_called()

            # Identical corruption would pass a comparison of the two indexes.
            iso, _ = self.live_iso({MAIN: malformed, CLI: malformed})
            with self.subTest(kind=entry.kind, field=field, both=True), \
                    tarfile.open(iso.parent / "initramfs.tar") as live:
                with self.assertRaises(RuntimeError) as error:
                    check_full_iso_manifests(live)
                self.assertIn(f"{MAIN}: record 2 {diagnostic}", str(error.exception))

    def test_manifest_path_order(self):
        a, b, c, d = b"bin/tool", b"bin/tool2", b"bin/\x80", b"bin/\xff"
        valid = manifest([(b"f", path) for path in (a, b, c, d)])
        for name in (MAIN, CLI):
            for paths, reason in (
                    ((b, a, c, d), f"record 2 descending paths: {b!r} > {a!r}"),
                    ((a, b, d, c), f"record 4 descending paths: {d!r} > {c!r}"),
                    ((a, c, c, b), f"record 3 duplicate path {c!r}")):
                malformed = manifest([(b"f", path) for path in paths])
                stale_crc = valid[:MANIFEST_HEADER.size] + malformed[MANIFEST_HEADER.size:]
                for data, expected in ((stale_crc, "CRC32 mismatch"), (malformed, reason)):
                    iso, _ = self.live_iso({name: data})
                    with self.subTest(name=name, paths=paths, expected=expected), \
                            tarfile.open(iso.parent / "initramfs.tar") as live:
                        with self.assertRaises(RuntimeError) as error:
                            read_manifest(live, name)
                        self.assertEqual(str(error.exception), f"{name}: {expected}")

    def test_manifest_reserved_byte(self):
        valid = files(5)
        header = MANIFEST_HEADER.size
        self.assertEqual(MANIFEST_RECORD.size, 376)
        iso, _ = self.live_iso({MAIN: valid, CLI: valid})
        with tarfile.open(iso.parent / "initramfs.tar") as live:
            for index in check_full_iso_manifests(live):
                self.assertEqual(encode_manifest(index.values()), valid)

        for name in (MAIN, CLI):
            for number in (1, 3, 5):
                for value in (0x01, 0x80, 0xff):
                    body = bytearray(valid[header:])
                    body[number * MANIFEST_RECORD.size - 1] = value
                    repaired = MANIFEST_HEADER.pack(b"SZDEP001", 5, zlib.crc32(body))
                    for prefix, reason in ((valid[:header], "CRC32 mismatch"),
                                           (repaired, f"record {number} reserved")):
                        manifests = {MAIN: valid, CLI: valid}
                        manifests[name] = prefix + body
                        iso, _ = self.live_iso(manifests)
                        with self.subTest(manifest=name, value=value, record=number, reason=reason), \
                                tarfile.open(iso.parent / "initramfs.tar") as live, \
                                self.assertRaisesRegex(RuntimeError, f"{name}: {reason}"):
                            check_full_iso_manifests(live)

    def test_manifest_string_fields_require_canonical_nul_padding(self):
        valid = ManifestRecord(1, 2, 0o644, 0, 0, b"f", b"bin/tool", b"")
        cases = (
            ("embedded NUL", b"bin\0tool".ljust(256, b"\0"), b"".ljust(104, b"\0"), "path"),
            ("nonzero padding", b"bin/tool\0X".ljust(256, b"\0"), b"".ljust(104, b"\0"), "path"),
            ("missing path terminator", b"p" * 256, b"".ljust(104, b"\0"), "path"),
            ("missing link terminator", b"bin/tool\0".ljust(256, b"\0"), b"l" * 104, "link"),
            ("link nonzero padding", b"bin/tool\0".ljust(256, b"\0"), b"link\0X".ljust(104, b"\0"), "link"),
        )
        for target_name in (MAIN, CLI):
            other_name = CLI if target_name == MAIN else MAIN
            for reason, path, link, field in cases:
                raw_record = MANIFEST_RECORD.pack(1, 2, 0o644, 0, 0, b"f", path, link)
                malformed = struct.pack("<8sII", b"SZDEP001", 1, zlib.crc32(raw_record)) + raw_record
                iso, _ = self.live_iso({target_name: malformed, other_name: encode_manifest([valid])})
                with self.subTest(manifest=target_name, reason=reason), \
                        tarfile.open(iso.parent / "initramfs.tar") as live, \
                        self.assertRaisesRegex(RuntimeError, rf"{target_name}: record 1 {field}"):
                    check_full_iso_manifests(live)

        iso, _ = self.live_iso({MAIN: encode_manifest([valid]), CLI: encode_manifest([valid])})
        with tarfile.open(iso.parent / "initramfs.tar") as live:
            desktop, cli = check_full_iso_manifests(live)
        self.assertEqual(desktop[b"bin/tool"], valid)
        self.assertEqual(cli[b"bin/tool"], valid)

    def test_full_iso_manifest_contract(self):
        tool = ManifestRecord(123, 42, 0o755, 0, 0, b"f", b"bin/tool", b"")
        alias = ManifestRecord(0, 0, 0o777, 0, 0, b"l", b"bin/alias", b"tool")
        gui = tool._replace(path=b"bin/gui")
        cli = [alias, tool]
        desktop = [alias, gui, tool]

        def check(main, subset):
            # Recompute both manifest checksums after each semantic change.
            iso, _ = self.live_iso({MAIN: encode_manifest(main), CLI: encode_manifest(subset)})
            with tarfile.open(iso.parent / "initramfs.tar") as live:
                check_full_iso_manifests(live)

        check(desktop, cli)
        for main, subset, reason in (
                ([alias, gui], cli, "missing CLI path.*bin/tool"),
                ([alias, gui, gui, tool], cli, "duplicate path.*bin/gui"),
                (desktop, cli + [tool], "duplicate path.*bin/tool"),
                (desktop, [alias._replace(link=b"gui"), tool], "bin/alias.*link"),
                (desktop, [alias, tool._replace(uid=1, gid=2)], "bin/tool.*uid, gid")):
            with self.subTest(reason=reason), self.assertRaisesRegex(RuntimeError, reason):
                check(main, subset)
        empty = tool._replace(size=0, crc32=0)
        with self.assertRaisesRegex(RuntimeError, "bin/tool.*kind"):
            check([alias, gui, empty], [alias, empty._replace(kind=b"d")])
        for field, value in dict(size=124, crc32=43, mode=0o700, uid=1, gid=2).items():
            with self.subTest(field=field), self.assertRaisesRegex(RuntimeError, f"bin/tool.*{field}"):
                check(desktop, [alias, tool._replace(**{field: value})])

    @patch("test_installer_uefi.Guest")
    def test_invalid_manifest_before_guest(self, guest_class):
        valid = files(1)
        for profile, name in (("cli", CLI), ("desktop", MAIN)):
            for reason, data in (("missing manifest", None), ("regular file", None),
                                 ("truncated header", valid[:15]), ("invalid magic", b"X" + valid[1:]),
                                 ("record count: 0", manifest([])),
                                 ("record count: 32769", struct.pack("<8sII", b"SZDEP001", 32769, 0)),
                                 ("length mismatch", valid[:-1]), ("length mismatch", valid + b"X"),
                                 ("CRC32 mismatch", valid[:-1] + b"X"),
                                 ("record 2 descending paths", manifest([(b"f", b"b"), (b"f", b"a")])),
                                 ("record 2 duplicate path", manifest([(b"f", b"a")] * 2))):
                with self.subTest(profile=profile, reason=reason):
                    members = {MAIN: valid, CLI: valid}
                    if reason == "missing manifest":
                        del members[name]
                    else:
                        members[name] = data
                    iso, image = self.live_iso(members)
                    with self.assertRaises(RuntimeError) as error:
                        verify_all_from_iso(iso, image, profile, full_iso=True, profile=profile)
                    self.assertIn(name, str(error.exception))
                    self.assertIn(reason, str(error.exception))
                    guest_class.assert_not_called()

    @patch("test_installer_uefi.Guest")
    def test_cli_full_iso(self, guest_class):
        iso, image = self.live_iso({MAIN: files(123), CLI: files(42)})
        guest = guest_class.return_value.__enter__.return_value
        output = self.response(False, False).replace(DONE, "Verified: 42/42 entries")
        responses = self.inspection + [output, *self.cleanup] * 2 + self.inspection

        def verify(lines):
            guest.command.side_effect = lines
            verify_all_from_iso(iso, image, "cli-from-desktop", full_iso=True, profile="cli")

        verify(responses)
        guest_class.assert_called_once_with(iso, "installer-verify-all-cli-from-desktop", [image], 512, desktop=True)
        cleanup = [call("mount"), call("ls /")]
        inspect = [call(INSPECT), *cleanup]
        command = "/usr/bin/szpontinstall --verify-all --disk /dev/sda --profile cli"
        self.assertEqual(guest.command.call_args_list,
                         inspect + [call(command, status=0, timeout=900), *cleanup] * 2 + inspect)
        guest.poweroff.assert_called_once_with()
        for index, wrong in ((3, output.replace(PROFILE, "File comparison profile: desktop")),
                             (3, self.response(False, False)), (6, self.response(False, False)),
                             (6, output.replace("ESP: match", "ESP: mismatch")),
                             (6, output.replace("Ext2: match", "Ext2: mismatch")),
                             (7, "/dev/sda2 on /install type ext2"), (8, "bin install"), (9, MISSING)):
            with self.subTest(index=index, wrong=wrong), self.assertRaises(RuntimeError):
                invalid = responses.copy()
                invalid[index] = wrong
                verify(invalid)
        guest.poweroff.side_effect = lambda: image.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "changed the cli-from-desktop disk"):
            verify(responses)

    @patch("test_installer_uefi.desktop_iso_wizard")
    @patch("test_installer_uefi.check_desktop_payload")
    @patch("test_installer_uefi.partitions")
    @patch("test_installer_uefi.boot_variant")
    @patch("test_installer_uefi.Guest")
    def test_desktop_content_profile_scope(self, guest_class, variant, parts, payload, wizard):
        path = "/usr/bin/szpontdesktop"
        main = manifest([(b"f", b"file000"), (b"f", path[1:].encode())])
        iso, image = self.live_iso({MAIN: main, CLI: files(1)})
        variant.side_effect = lambda base, disk, *args: disk.write_bytes(b"damaged")
        guest = guest_class.return_value.__enter__.return_value
        desktop = "File comparison profile: desktop"
        match = self.response(False, False)
        valid = match.replace(PROFILE, desktop).replace(CLI_ALL, DESKTOP_ALL).replace(DONE, "Verified: 2/2 entries")
        cli = match.replace(DONE, "Verified: 1/1 entries")
        failure = self.response(False, True).replace(PROFILE, desktop).replace("/bin/init", path)
        guest.command.side_effect = (self.inspection + [valid, *self.cleanup] * 2 + self.inspection +
                                     self.inspection + [cli, *self.cleanup] * 2 + self.inspection +
                                     [failure, *self.cleanup] * 2 + self.inspection)
        desktop_install(iso, image, image.parent)
        variant.assert_called_once()
        candidate = variant.call_args.args[1]
        self.assertEqual(guest_class.call_args_list, [
            call(iso, "installer-verify-all-desktop", [image], 512, desktop=True),
            call(iso, "installer-verify-all-desktop-content-cli", [candidate], 512, desktop=True),
            call(iso, "installer-verify-all-desktop-content", [candidate], 512, desktop=True)])
        command = "/usr/bin/szpontinstall --verify-all --disk /dev/sda --profile "
        checks = [c for c in guest.command.call_args_list if "--verify-all" in c.args[0]]
        self.assertEqual(checks, [call(command + profile, status=status, timeout=900)
                                  for profile, status in (("desktop", 0), ("cli", 0), ("desktop", 1))
                                  for _ in range(2)])
        self.assertEqual(guest.poweroff.call_count, 3)

    @patch("test_installer_uefi.Guest")
    def test_desktop_full_iso(self, guest_class):
        iso, image = self.live_iso({MAIN: files(123), CLI: files(42)})

        guest = guest_class.return_value.__enter__.return_value
        profile = "File comparison profile: desktop"
        output = self.response(False, False).replace(PROFILE, profile).replace(CLI_ALL, DESKTOP_ALL)
        responses = self.inspection + [output, *self.cleanup] * 2 + self.inspection

        def verify(lines):
            guest.command.side_effect = lines
            verify_all_from_iso(iso, image, "desktop", full_iso=True, profile="desktop")

        verify(responses)
        guest_class.assert_called_once_with(iso, "installer-verify-all-desktop", [image], 512, desktop=True)
        cleanup = [call("mount"), call("ls /")]
        inspect = [call(INSPECT), *cleanup]
        command = "/usr/bin/szpontinstall --verify-all --disk /dev/sda --profile desktop"
        self.assertEqual(guest.command.call_args_list,
                         inspect + [call(command, status=0, timeout=900), *cleanup] * 2 + inspect)
        guest.poweroff.assert_called_once_with()

        for index, wrong in ((3, output.replace(profile, PROFILE)), (6, output + "\n" + profile),
                             (6, output.replace(DONE, "Verified: 122/123 entries")),
                             (3, output.replace(DONE, "Verified: 42/42 entries")),
                             (6, output.replace(COMMITTED, MISSING)), (7, "/dev/sda2 on /install type ext2"),
                             (8, "bin install"), (9, COMMITTED), (9, self.inspection[0] + " ; ls")):
            with self.subTest(index=index, wrong=wrong), self.assertRaises(RuntimeError):
                invalid = responses.copy()
                invalid[index] = wrong
                verify(invalid)

        path = "/usr/bin/szpontdesktop"
        failure = self.response(False, True).replace(PROFILE, profile).replace("/bin/init", path)
        negative = [failure, *self.cleanup] * 2 + self.inspection

        def verify_corrupt(lines):
            guest.command.side_effect = lines
            verify_all_from_iso(iso, image, "desktop-content", full_iso=True, profile="desktop",
                                root_changed=True, path=path)

        guest.reset_mock()
        verify_corrupt(negative)
        guest_class.assert_called_with(iso, "installer-verify-all-desktop-content", [image], 512, desktop=True)
        self.assertEqual(guest.command.call_args_list, [call(command, status=1, timeout=900), *cleanup] * 2 + inspect)
        for index, wrong in ((0, failure.replace(path, "/bin/init")), (3, failure.replace(profile, PROFILE)),
                             (3, output), (3, failure + "\n" + DONE),
                             (0, failure.replace(ERROR.replace("/bin/init", path), "")),
                             (1, "/dev/sda2 on /install type ext2"), (5, "bin install")):
            with self.subTest(index=index, wrong=wrong), self.assertRaises(RuntimeError):
                invalid = negative.copy()
                invalid[index] = wrong
                verify_corrupt(invalid)

        guest.poweroff.side_effect = lambda: image.write_bytes(b"corrupt changed")
        with self.assertRaisesRegex(RuntimeError, "changed the desktop-content disk"):
            verify_corrupt(negative)
        guest.poweroff.side_effect = lambda: image.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "changed the desktop disk"):
            verify(responses)


class VerificationTest(unittest.TestCase):
    def test_metadata_on_ext2(self):
        guid = "12345678-1234-4567-89ab-123456789abc"
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            source = folder / "source"
            etc = source / "etc"
            etc.mkdir(parents=True)
            etc.chmod(0o755)
            (source / "bin").mkdir()
            (source / "bin").chmod(0o755)
            (source / "bin/init").write_bytes(b"\x7fELF\0init")
            (source / "bin/init").chmod(0o755)
            desktop = "/usr/bin/szpontdesktop"
            (source / "usr/bin").mkdir(parents=True)
            (source / desktop[1:]).write_bytes(b"\x7fELF\0desktop")
            (source / desktop[1:]).chmod(0o755)
            (etc / "fstab").write_text(f"PARTUUID={guid} / ext2 rw 0 1\n")
            (etc / Path(MARKER).name).write_text(f"SZPONTINSTALL 1\nPARTUUID={guid}\n")
            for entry in etc.iterdir():
                entry.chmod(0o644)
            base = folder / "base.img"
            run("mke2fs", "-q", "-t", "ext2", "-d", source, base, "8M")
            commands = [f"set_inode_field {path} {field} 0\n" for path in ("/etc", MARKER, FSTAB, "/bin", "/bin/init")
                        for field in ("uid", "gid")]
            run("debugfs", "-w", "-f", "-", base, input="".join(commands), text=True)
            root = folder / "root.img"
            shutil.copyfile(base, root)
            mutate_content(root, "desktop-content", guid, path=desktop)
            check_ext2(root)
            self.assertEqual(contents(root, desktop), b"\x7eELF\0desktop")
            self.assertEqual(contents(root, "/bin/init"), b"\x7fELF\0init")
            self.assertEqual(inode(root, desktop)[:5], inode(base, desktop)[:5])
            wrong = "0" + guid[1:]
            shutil.copyfile(base, root)
            mutate_commit(root, "partuuid-init", guid)
            check_ext2(root)
            self.assertEqual(contents(root, MARKER), f"SZPONTINSTALL 1\nPARTUUID={wrong}\n".encode())
            self.assertEqual(contents(root, FSTAB), f"PARTUUID={guid} / ext2 rw 0 1\n".encode())
            self.assertEqual(contents(root, "/bin/init"), b"\x7eELF\0init")

            for case in ("partuuid-fstab-missing", "partuuid-fstab-partuuid"):
                with self.subTest(case=case):
                    shutil.copyfile(base, root)
                    mutate_commit(root, case, guid)
                    check_ext2(root)
                    self.assertEqual(contents(root, MARKER), f"SZPONTINSTALL 1\nPARTUUID={wrong}\n".encode())
                    if case == "partuuid-fstab-missing":
                        check_missing(root, FSTAB, MARKER)
                    else:
                        self.assertEqual(contents(root, FSTAB), f"PARTUUID={wrong} / ext2 rw 0 1\n".encode())

            for case, path, fields, boot, comparison in (
                    ("bin-uid", "/bin", (0o755, 1000, 0), "rescue", "bin-mode"),
                    ("bin-group-write", "/bin", (0o775, 0, 0), "rescue", "bin-mode"),
                    ("bin-0750", "/bin", (0o750, 0, 0), "disk", "bin-mode"),
                    ("init-gid", "/bin/init", (0o755, 0, 1000), "rescue", "init-mode"),
                    ("init-other-write", "/bin/init", (0o757, 0, 0), "rescue", "init-mode"),
                    ("init-0750", "/bin/init", (0o750, 0, 0), "disk", "init-mode")):
                with self.subTest(case=case):
                    shutil.copyfile(base, root)
                    snapshot = mutate_metadata(root, case, guid)
                    check_ext2(root)
                    check_metadata_snapshot(root, case, snapshot)
                    self.assertEqual(inode(root, path)[2:5], fields)
                    self.assertEqual(contents(root, "/bin/init"), b"\x7fELF\0init")
                    spec = METADATA_CASES[case]
                    self.assertEqual((spec.state, spec.boot, spec.comparison), ("committed", boot, comparison))

            for path, mode, safe, state in (("/etc", 0o755, 0o750, "invalid-etc"),
                                            (FSTAB, 0o644, 0o600, "invalid-fstab")):
                observed = set()
                for case, spec in METADATA_CASES.items():
                    if spec.path != path:
                        continue
                    with self.subTest(case=case):
                        shutil.copyfile(base, root)
                        snapshot = mutate_metadata(root, case, guid)
                        check_ext2(root)
                        check_metadata_snapshot(root, case, snapshot)
                        observed.add(inode(root, path)[2:5] + (spec.state, spec.boot, spec.comparison))
                rejected = (state, "rescue", "unchecked")
                self.assertEqual(observed, {(mode, 1000, 0) + rejected, (mode, 0, 1000) + rejected,
                                            (mode | 0o020, 0, 0) + rejected, (mode | 0o002, 0, 0) + rejected,
                                            (safe, 0, 0, "committed", "disk", "etc-mode" if path == "/etc" else "match")})

    @patch("test_installer_uefi.Guest")
    def test_metadata_inspection_logs(self, guest_class):
        guest = guest_class.return_value.__enter__.return_value
        diagnosis = f"/dev/sda: {INSPECTION_MESSAGES['invalid-etc']}"
        cleanup = ["rootfs on / type ramfs", "bin etc usr"]
        attempt = [diagnosis, *cleanup, "\n".join((SOURCE, diagnosis, UNCHECKED)), *cleanup]
        for variant in ("metadata-etc-uid", "metadata-etc-gid"):
            guest.command.side_effect = attempt * 2
            inspect_from_iso(None, Path(__file__), state="invalid-etc", variant=variant)
            self.assertEqual(guest_class.call_args.args[1], f"installer-inspect-{variant}")
        self.assertEqual(guest.command.call_args_list.count(call(VERIFY, status=1, timeout=300)), 4)

    def check_response(self, *lines, status=1, diagnosis=UNCOMMITTED, comparison="match", additional=None):
        guest = Mock()
        guest.command.side_effect = ["\n".join(lines), "rootfs on / type ramfs", "bin etc usr"]
        check_verification(guest, status=status, diagnosis=diagnosis, comparison=comparison, additional=additional)
        self.assertEqual(guest.command.call_args_list, [call(VERIFY, status=status, timeout=300),
                                                       call("mount"), call("ls /")])

    def test_valid_responses(self):
        self.check_response(SOURCE, START, "szpontinstall: /install/etc: mode or owner verification failed",
                            COMMITTED, FAILED, diagnosis=INSPECTION_MESSAGES["committed"], comparison="etc-mode")
        self.check_response(SOURCE, START, DONE, MISSING, MATCH)
        self.check_response(SOURCE, START, DONE, COMMITTED, MATCH, CLI_ROOT,
                            status=0, diagnosis=INSPECTION_MESSAGES["committed"])
        self.check_response(SOURCE, START, ERROR, COMMITTED, FAILED,
                            diagnosis=INSPECTION_MESSAGES["committed"], comparison="failed")

    def test_invalid_commit_requires_full_comparison(self):
        diagnosis = INSPECTION_MESSAGES["invalid-commit"]
        line = f"/dev/sda: {diagnosis}"
        self.check_response(SOURCE, START, DONE, line, MATCH, diagnosis=diagnosis)
        for progress in ((), (START,), (DONE,), (START, "Verified: 100/123 entries")):
            with self.subTest(progress=progress), self.assertRaises(RuntimeError):
                self.check_response(SOURCE, *progress, line, MATCH, diagnosis=diagnosis)

    @patch("test_installer_uefi.Guest")
    def test_concurrent_commit_and_content_errors(self, guest_class):
        marker = INSPECTION_MESSAGES["invalid-commit"]
        line = f"/dev/sda: {marker}"
        guest = guest_class.return_value.__enter__.return_value
        cleanup = ["rootfs on / type ramfs", "bin etc usr"]
        output = "\n".join((SOURCE, START, ERROR, line, FAILED))
        guest.command.side_effect = [line, *cleanup, output, *cleanup] * 2
        inspect_from_iso(None, Path(__file__), state="invalid-commit", variant="partuuid-init", comparison="failed")
        self.assertEqual(guest.command.call_args_list, [call(INSPECT), call("mount"), call("ls /"),
                                                       call(VERIFY, status=1, timeout=300), call("mount"), call("ls /")] * 2)
        for lines in ((START, ERROR, FAILED), (START, line, FAILED), (ERROR, line, FAILED),
                      (START, ERROR.replace("/bin/init", "/bin/sh"), line, FAILED),
                      (START, ERROR, line, FAILED, MATCH), (START, ERROR, line, FAILED, UNCHECKED),
                      (line, UNCHECKED), (START, DONE, line, MATCH)):
            with self.subTest(lines=lines), self.assertRaises(RuntimeError):
                self.check_response(SOURCE, *lines, diagnosis=marker, comparison="failed")

    def test_rejected_root_skips_comparison(self):
        for state in ("invalid-fstab", "invalid-etc"):
            diagnosis = INSPECTION_MESSAGES[state]
            line = f"/dev/sda: {diagnosis}"
            reason = [REQUIRES_FSTAB] if state == "invalid-fstab" else []
            self.check_response(SOURCE, line, *reason, UNCHECKED, diagnosis=diagnosis, comparison="unchecked")
            for extra in (START, DONE, ERROR, line, MATCH, FAILED, UNCHECKED):
                with self.subTest(state=state, extra=extra), self.assertRaises(RuntimeError):
                    self.check_response(SOURCE, extra, line, *reason, UNCHECKED, diagnosis=diagnosis, comparison="unchecked")

    def test_concurrent_metadata_errors(self):
        marker = INSPECTION_MESSAGES["invalid-commit"]
        primary = f"/dev/sda: {marker}"
        secondary = INSPECTION_MESSAGES["invalid-fstab"]
        output = f"{primary}\n{secondary}"
        check_diagnosis(output, marker, additional=secondary)
        with self.assertRaises(RuntimeError):
            check_diagnosis(output, marker)
        for lines in ((primary,), (primary, secondary, secondary), (primary, f"/dev/sda: {secondary}"),
                      (primary, INSPECTION_MESSAGES["invalid-etc"]), (primary, primary, secondary)):
            with self.subTest(lines=lines), self.assertRaises(RuntimeError):
                check_diagnosis("\n".join(lines), marker, additional=secondary)

        expected = dict(diagnosis=marker, additional=secondary, comparison="unchecked")
        self.check_response(SOURCE, output, REQUIRES_FSTAB, UNCHECKED, **expected)
        for lines in ((primary, REQUIRES_FSTAB, UNCHECKED), (output, UNCHECKED), (output, REQUIRES_FSTAB),
                      (output, START, REQUIRES_FSTAB, UNCHECKED), (output, DONE, REQUIRES_FSTAB, UNCHECKED)):
            with self.subTest(lines=lines), self.assertRaises(RuntimeError):
                self.check_response(SOURCE, *lines, **expected)

    def test_invalid_uncommitted_responses(self):
        for lines in ((MATCH,), (MISSING,), (COMMITTED, MATCH), (MISSING, MISSING, MATCH),
                      (MISSING, MATCH, MATCH), (MISSING, MATCH, COMMITTED), (MISSING, MATCH, ERROR),
                      (MISSING, MATCH, FAILED), (MISSING, MATCH, UNCHECKED),
                      (MISSING, MATCH, "Installation complete."), (MISSING, ERROR, FAILED),
                      (f"/dev/sda: {INSPECTION_MESSAGES['interrupted']}", MATCH)):
            with self.subTest(lines=lines), self.assertRaises(RuntimeError):
                self.check_response(SOURCE, START, DONE, *lines)


if __name__ == "__main__":
    require_tools("ext2")
    unittest.main()

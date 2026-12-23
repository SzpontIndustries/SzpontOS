"""Host regressions for installer --verify console responses."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, call, patch

from disk_test import check_ext2, inode
from test_installer_uefi import (FSTAB, INSPECTION_MESSAGES, MARKER, METADATA_CASES, UNCOMMITTED, VERIFY,
                                 check_diagnosis, check_missing, check_verification, contents, inspect_from_iso,
                                 mutate_commit, mutate_metadata)


MISSING = "/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted."
COMMITTED = "/dev/sda: Root fstab and installation commit match PARTUUID. Bootability not verified."
MATCH = "Required files match the current ISO manifest."
ERROR = "szpontinstall: /install/bin/init: content verification failed"
FAILED = "File verification against the current ISO failed. This alone does not prove disk damage."
UNCHECKED = "Files not checked against the current ISO."
REQUIRES_FSTAB = "File comparison requires a matching root entry in /etc/fstab."
SOURCE = "Checking the current ISO manifest and live files..."
START = "Verifying 123456 bytes on /dev/sda2..."
DONE = "Verified: 123/123 entries"


class VerificationTest(unittest.TestCase):
    def test_metadata_on_ext2(self):
        guid = "12345678-1234-4567-89ab-123456789abc"
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            source = folder / "source"
            etc = source / "etc"
            etc.mkdir(parents=True)
            etc.chmod(0o755)
            (etc / "fstab").write_text(f"PARTUUID={guid} / ext2 rw 0 1\n")
            (etc / Path(MARKER).name).write_text(f"SZPONTINSTALL 1\nPARTUUID={guid}\n")
            for entry in etc.iterdir():
                entry.chmod(0o644)
            base = folder / "base.img"
            subprocess.run(["mke2fs", "-q", "-t", "ext2", "-d", source, base, "8M"], check=True)
            commands = [f"set_inode_field {path} {field} 0\n" for path in ("/etc", MARKER, FSTAB)
                        for field in ("uid", "gid")]
            subprocess.run(["debugfs", "-w", "-f", "-", base], input="".join(commands), text=True, check=True)
            root = folder / "root.img"
            wrong = "0" + guid[1:]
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

            for path, mode, safe, state in (("/etc", 0o755, 0o750, "invalid-etc"),
                                            (FSTAB, 0o644, 0o600, "invalid-fstab")):
                observed = set()
                for case, spec in METADATA_CASES.items():
                    if spec.path != path:
                        continue
                    with self.subTest(case=case):
                        shutil.copyfile(base, root)
                        mutate_metadata(root, case, guid)
                        check_ext2(root)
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
        self.check_response(SOURCE, START, DONE, COMMITTED, MATCH, status=0, diagnosis=INSPECTION_MESSAGES["committed"])
        self.check_response(SOURCE, START, ERROR, COMMITTED, FAILED,
                            diagnosis=INSPECTION_MESSAGES["committed"], comparison="failed")

    def test_invalid_commit_requires_full_comparison(self):
        diagnosis = INSPECTION_MESSAGES["invalid-commit"]
        line = f"/dev/sda: {diagnosis}"
        self.check_response(SOURCE, START, DONE, line, MATCH, diagnosis=diagnosis)
        for progress in ((), (START,), (DONE,), (START, "Verified: 100/123 entries")):
            with self.subTest(progress=progress), self.assertRaises(RuntimeError):
                self.check_response(SOURCE, *progress, line, MATCH, diagnosis=diagnosis)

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
    unittest.main()

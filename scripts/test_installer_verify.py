"""Host regressions for installer --verify console responses."""
import unittest
from unittest.mock import Mock, call

from test_installer_uefi import INSPECTION_MESSAGES, UNCOMMITTED, VERIFY, check_verification


MISSING = "/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted."
COMMITTED = "/dev/sda: Root fstab and installation commit match PARTUUID. Bootability not verified."
MATCH = "Required files match the current ISO manifest."
ERROR = "szpontinstall: /install/bin/init: content verification failed"
FAILED = "File verification against the current ISO failed. This alone does not prove disk damage."
UNCHECKED = "Files not checked against the current ISO."
SOURCE = "Checking the current ISO manifest and live files..."
START = "Verifying 123456 bytes on /dev/sda2..."
DONE = "Verified: 123/123 entries"


class VerificationTest(unittest.TestCase):
    def check_response(self, *lines, status=1, diagnosis=UNCOMMITTED, comparison="match"):
        guest = Mock()
        guest.command.side_effect = ["\n".join(lines), "rootfs on / type ramfs", "bin etc usr"]
        check_verification(guest, status=status, diagnosis=diagnosis, comparison=comparison)
        self.assertEqual(guest.command.call_args_list, [call(VERIFY, status=status, timeout=300),
                                                       call("mount"), call("ls /")])

    def test_valid_responses(self):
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
            self.check_response(SOURCE, line, UNCHECKED, diagnosis=diagnosis, comparison="unchecked")
            for extra in (START, DONE, ERROR, line, MATCH, FAILED, UNCHECKED):
                with self.subTest(state=state, extra=extra), self.assertRaises(RuntimeError):
                    self.check_response(SOURCE, extra, line, UNCHECKED, diagnosis=diagnosis, comparison="unchecked")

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

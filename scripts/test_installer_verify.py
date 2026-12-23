"""Host regressions for installer --verify console responses."""
import unittest
from unittest.mock import Mock, call

from test_installer_uefi import INSPECTION_MESSAGES, UNCOMMITTED, VERIFY, check_verification


MISSING = "/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted."
COMMITTED = "/dev/sda: Root fstab and installation commit match PARTUUID. Bootability not verified."
MATCH = "Required files match the current ISO manifest."
ERROR = "szpontinstall: /install/bin/init: content verification failed"
FAILED = "File verification against the current ISO failed. This alone does not prove disk damage."


class VerificationTest(unittest.TestCase):
    def check_response(self, *lines, status=1, diagnosis=UNCOMMITTED, changed=False):
        guest = Mock()
        guest.command.side_effect = ["\n".join(lines), "rootfs on / type ramfs", "bin etc usr"]
        check_verification(guest, status=status, diagnosis=diagnosis, changed=changed)
        self.assertEqual(guest.command.call_args_list, [call(VERIFY, status=status, timeout=300),
                                                       call("mount"), call("ls /")])

    def test_valid_responses(self):
        self.check_response(MISSING, MATCH)
        self.check_response(COMMITTED, MATCH, status=0, diagnosis=INSPECTION_MESSAGES["committed"])
        self.check_response(COMMITTED, ERROR, FAILED, diagnosis=INSPECTION_MESSAGES["committed"], changed=True)

    def test_invalid_uncommitted_responses(self):
        for lines in ((MATCH,), (MISSING,), (COMMITTED, MATCH), (MISSING, MISSING, MATCH),
                      (MISSING, MATCH, MATCH), (MISSING, MATCH, COMMITTED), (MISSING, MATCH, ERROR),
                      (MISSING, MATCH, FAILED), (MISSING, MATCH, "Files not checked against the current ISO."),
                      (MISSING, MATCH, "Installation complete."), (MISSING, ERROR, FAILED),
                      (f"/dev/sda: {INSPECTION_MESSAGES['interrupted']}", MATCH)):
            with self.subTest(lines=lines), self.assertRaises(RuntimeError):
                self.check_response(*lines)


if __name__ == "__main__":
    unittest.main()

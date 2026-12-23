#!/usr/bin/env python3
"""Host-only M3 stage timing and artifact attribution."""
from contextlib import redirect_stdout
from io import StringIO
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import DEFAULT, patch

import test_installer_uefi as installer


class M3Reporting(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.iso = root / 'cli' / 'boot.iso'
        self.test_iso = root / 'interruption' / 'boot.iso'
        for medium in (self.iso, self.test_iso):
            medium.parent.mkdir()
        self.output = self.enterContext(redirect_stdout(StringIO()))
        self.now = 100.0
        self.enterContext(patch.object(installer.time, 'monotonic', lambda: self.now))
        self.steps = self.enterContext(patch.multiple(
            installer, m3_preflight=DEFAULT, preflight=DEFAULT, inspect=DEFAULT, inspect_from_iso=DEFAULT,
            verify_content=DEFAULT, rescue_variants=DEFAULT, duplicate_root_rescue=DEFAULT,
            boot_check=DEFAULT, failures=DEFAULT, interruption=DEFAULT))
        self.steps['m3_preflight'].return_value = ('code', 'template')

    def failure(self, stage):
        with self.assertRaisesRegex(SystemExit, f'^FAIL M3 {stage}: stopped') as error:
            installer.qualify_m3(self.iso, self.test_iso)
        message = str(error.exception)
        self.assertIn('Stage: 0.500s, total: 1.750s', message)
        self.assertNotIn('PASS M3', self.output.getvalue())
        return message.split('Logs:\n')[1].split('\nPassed:')[0].splitlines()

    def preflight(self, iso, image):
        self.now += 1.25
        (iso.parent / 'installer-first.log').touch()

    def stop(self, *args):
        self.now += 0.5
        raise RuntimeError('stopped')

    def test_inspect_artifacts(self):
        build = self.iso.parent
        paths = [build / f'installer-{name}.{suffix}' for name in ('old', 'new') for suffix in ('log', 'json')]
        for path in paths[:2]:
            path.write_text('old')
            os.utime(path, (1, 1))

        def inspect(*args):
            for path in paths:
                path.write_text('new')
            (build / 'installer-other.img').touch()
            self.stop()

        self.steps['preflight'].side_effect = self.preflight
        self.steps['inspect'].side_effect = inspect
        self.assertCountEqual(self.failure('inspect'), map(str, paths))
        self.assertEqual(self.output.getvalue().splitlines(), [
            'RUN M3 preflight-install', 'DONE M3 preflight-install: 1.250s', 'RUN M3 inspect'])

    def test_no_artifacts(self):
        self.steps['preflight'].side_effect = self.preflight
        self.steps['inspect'].side_effect = self.stop
        self.assertEqual(self.failure('inspect'), ['none'])

    def test_interruption_directory(self):
        def preflight(*args):
            self.preflight(*args)
            (self.test_iso.parent / 'installer-earlier.log').touch()

        def interruption(iso, *args):
            for medium in (iso, self.iso):
                (medium.parent / 'installer-stop.json').touch()
            self.stop()

        self.steps['preflight'].side_effect = preflight
        self.steps['interruption'].side_effect = interruption
        self.assertEqual(self.failure('interruption'), [str(self.test_iso.parent / 'installer-stop.json')])

    def test_success(self):
        self.steps['preflight'].side_effect = self.preflight
        installer.qualify_m3(self.iso, self.test_iso)
        lines = self.output.getvalue().splitlines()
        stages = [line.removeprefix('RUN M3 ') for line in lines if line.startswith('RUN M3 ')]
        self.assertEqual(stages[-1], 'interruption')
        self.assertEqual(lines[1:-1:2], [f'DONE M3 {name}: {1.25 if i == 0 else 0:.3f}s'
                                         for i, name in enumerate(stages)])
        self.assertEqual(lines[-1], f"PASS M3: {', '.join(stages)} (total: 1.250s)")


if __name__ == '__main__':
    unittest.main()

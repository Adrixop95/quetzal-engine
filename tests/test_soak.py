"""Synthetic controls for long-run evidence collection; no game installation."""
import copy
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
spec = importlib.util.spec_from_file_location('soak', ROOT / 'tools/soak.py')
soak = importlib.util.module_from_spec(spec)
spec.loader.exec_module(soak)


class SoakControls(unittest.TestCase):
    def test_incomplete_duplicate_inactive_and_invalid_measurements_fail(self):
        good = dict(schema=1, case=1, private_data=True, ticks=20000,
                    replayed_ticks=20000, ai_ticks=20000, mean_ms=1.0,
                    p50_ms=1.0, p95_ms=2.0, p99_ms=3.0, max_ms=4.0)
        soak.validate_metrics([good], [1], 20000, True)
        for key, value in [('ticks', 100), ('replayed_ticks', 19999), ('ai_ticks', 0),
                           ('private_data', False), ('mean_ms', float('nan')), ('p99_ms', 5.0)]:
            with self.subTest(key=key):
                broken = copy.deepcopy(good); broken[key] = value
                with self.assertRaises(ValueError):
                    soak.validate_metrics([broken], [1], 20000, True)
        for rows in ([], [good, good], [None], {'invalid': good}):
            with self.assertRaises(ValueError):
                soak.validate_metrics(rows, [1], 20000, True)

    def test_process_failures_and_sanitizer_diagnostics_are_not_passes(self):
        for code, diagnostic in [(0, ''), (1, ''), (137, ''), (0, 'runtime error: synthetic overflow')]:
            with self.subTest(code=code, diagnostic=diagnostic), tempfile.TemporaryDirectory() as directory:
                def execute(command, **kwargs):
                    self.assertEqual(command[:6], ['timeout', '-s', 'KILL', '10', 'unshare', '-rn'])
                    kwargs['stderr'].write(diagnostic.encode())
                    return subprocess.CompletedProcess(command, code)
                with patch.object(soak.subprocess, 'run', side_effect=execute):
                    result = soak.launch(['clone'], Path(directory), 10, {})
                self.assertEqual(result['status'] == 'passed', code == 0 and not diagnostic)

    def test_launch_error_is_retained(self):
        with tempfile.TemporaryDirectory() as directory, patch.object(soak.subprocess, 'run', side_effect=OSError('denied')):
            result = soak.launch(['clone'], Path(directory), 10, {})
            self.assertEqual(result['status'], 'failed')
            self.assertEqual(result['error'], 'denied')


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Local guards for the read-only diagnostic, not macOS/browser evidence."""
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'tools/probe-darwin-chrome.sh'


class DarwinProbeGuards(unittest.TestCase):
    def test_posix_shell_syntax(self):
        subprocess.run(['sh', '-n', str(SCRIPT)], check=True)

    @unittest.skipIf(platform.system() == 'Darwin', 'Non-Darwin refusal only')
    def test_non_native_host_is_refused_without_output_directory(self):
        with tempfile.TemporaryDirectory() as root:
            output = Path(root) / 'evidence'
            result = subprocess.run(['sh', str(SCRIPT), str(output)],
                                    capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 4)
            self.assertIn('no macOS result was measured', result.stderr)
            self.assertFalse(output.exists())


if __name__ == '__main__':
    unittest.main()

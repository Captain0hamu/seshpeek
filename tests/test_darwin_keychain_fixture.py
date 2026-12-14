#!/usr/bin/env python3
"""Explicit private Keychain fixture: no browser keys or default-keychain edits."""
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())


@unittest.skipUnless(platform.system() == 'Darwin', 'Native Security framework required')
class PrivateKeychainFixture(unittest.TestCase):
    def test_missing_path_is_refused(self):
        result = subprocess.run([BINARY], capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, 2, result.stderr)

    def test_owned_synthetic_item_roundtrip_and_cleanup(self):
        with tempfile.TemporaryDirectory(prefix='seshpeek-synthetic-keychain-') as root:
            path = Path(root).resolve() / 'synthetic-fixture.keychain'
            result = subprocess.run([BINARY, str(path)], capture_output=True,
                                    text=True, timeout=40)
            print(result.stdout, end='', flush=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('PASS normal noninteractive synthetic item round-trip', result.stdout)
            self.assertIn('PASS default/search-list unchanged', result.stdout)
            self.assertFalse(path.exists())
            self.assertFalse(Path(str(path) + '-db').exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)

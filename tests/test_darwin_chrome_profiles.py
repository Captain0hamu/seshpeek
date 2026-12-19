#!/usr/bin/env python3
"""Native-path synthetic metadata tests; never open cookie stores or Keychain."""
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())
CHANNELS = ('Chrome', 'Chrome Beta', 'Chrome Dev', 'Chrome Canary', 'Chrome for Testing')


@unittest.skipUnless(platform.system() == 'Darwin', 'Native Darwin CLI required')
class DarwinChromeProfiles(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='seshpeek-darwin-profiles-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.home = self.root / 'home'
        self.home.mkdir()
        self.base = self.home / 'Library/Application Support/Google'
        runtime = self.root / 'runtime'
        runtime.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(('BSESS_', 'SESHPEEK_', 'CHROME_'))}
        self.env.update(HOME=str(self.home), XDG_RUNTIME_DIR=str(runtime),
                        XDG_CONFIG_HOME=str(self.root / 'xdg-decoy'))
        self.marker = self.root / 'browser-launched'
        browser = self.root / 'browser-must-not-run'
        browser.write_text('#!/bin/sh\ntouch "' + str(self.marker) + '"\nexit 99\n')
        browser.chmod(0o700)
        self.env.update(BSESS_CHROME_BINARY=str(browser), BSESS_FIREFOX_BINARY=str(browser))

    def tearDown(self):
        self.assertFalse(self.marker.exists())

    def fixture(self, root, leaf='Default'):
        path = root / leaf
        path.mkdir(parents=True)
        (path / 'Preferences').write_text(json.dumps({'profile': {'name': 'Synthetic'}}))
        (root / 'Local State').write_text(json.dumps({'profile': {'info_cache': {
            leaf: {'name': 'Synthetic'}}}}))
        return path

    def profiles(self):
        result = subprocess.run([BINARY, 'profiles', '-b', 'chrome', '--json'],
                                env=self.env, capture_output=True, text=True, timeout=8)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_native_official_channels_exclude_chromium_and_linux_decoys(self):
        expected = {str(self.fixture(self.base / channel)) for channel in CHANNELS}
        self.fixture(self.base / 'Chromium')
        self.fixture(Path(self.env['XDG_CONFIG_HOME']) / 'google-chrome')
        self.fixture(self.home / '.var/app/com.google.Chrome/config/google-chrome')
        self.assertEqual({p['path'] for p in self.profiles()}, expected)

    def test_explicit_environment_precedence_and_paths_with_spaces(self):
        self.fixture(self.base / 'Chrome')
        alternate = self.root / 'alternate config with spaces'
        wanted = self.fixture(alternate / 'Chrome Beta')
        self.env['CHROME_CONFIG_HOME'] = str(alternate)
        self.assertEqual([p['path'] for p in self.profiles()], [str(wanted)])
        explicit = self.root / 'explicit user data'
        wanted = self.fixture(explicit)
        self.env['CHROME_USER_DATA_DIR'] = str(explicit)
        self.assertEqual([p['path'] for p in self.profiles()], [str(wanted)])

    def test_cookie_fifos_are_not_opened(self):
        profile = self.fixture(self.base / 'Chrome')
        (profile / 'Network').mkdir()
        os.mkfifo(profile / 'Cookies', 0o600)
        os.mkfifo(profile / 'Network/Cookies', 0o600)
        self.assertEqual([p['path'] for p in self.profiles()], [str(profile)])

    def test_registered_nonconventional_profile_name_and_stable_identity(self):
        profile = self.fixture(self.base / 'Chrome Dev', 'Synthetic 日本語 profile')
        first = self.profiles()
        self.assertEqual(first, self.profiles())
        self.assertEqual(first[0]['path'], str(profile))
        self.assertRegex(first[0]['id'], r'^chrome-[0-9a-f]{64}$')


if __name__ == '__main__':
    unittest.main(verbosity=2)

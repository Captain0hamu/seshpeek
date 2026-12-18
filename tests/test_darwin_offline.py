#!/usr/bin/env python3
"""Experimental Darwin capability gate; synthetic Firefox state only."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

# test_cli consumes an executable argument; do not leak its TestCase into this suite.
BINARY = str(Path(sys.argv.pop(1)).resolve())
_argv = sys.argv[:]
sys.argv = [sys.argv[0], BINARY]
import test_cli as fixtures
sys.argv = _argv

URL = "https://example.test/app/page"
SECRETS = ("TEST-SESSION-ONLY", "TEST-CSRF-ONLY", "TEST-AUTH-ONLY")


class DarwinOffline(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="bsess-darwin-")
        self.addCleanup(self.tmp.cleanup)
        # /var is a symlink on macOS; use a canonical private runtime base.
        self.root = Path(self.tmp.name).resolve()
        self.registry = self.root / "Library/Application Support/Firefox"
        self.profile = self.registry / "Profiles/synthetic.default"
        self.profile.parent.mkdir(parents=True)
        self.db = fixtures.fixture(self.profile)
        self.addCleanup(self.db.close)
        (self.registry / "profiles.ini").write_text(
            "[Profile0]\nName=Synthetic\nIsRelative=1\n"
            "Path=Profiles/synthetic.default\nDefault=1\n")
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("BSESS_", "SESHPEEK_"))}
        self.env.update(HOME=str(self.root), TMPDIR=str(self.root),
                        XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_CONFIG_HOME=str(self.root / "config"),
                        XDG_DATA_HOME=str(self.root / "data"),
                        XDG_CACHE_HOME=str(self.root / "cache"),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        self.marker = self.root / "browser-started"
        browser = self.root / "synthetic-browser"
        browser.write_text('#!/bin/sh\ntouch "' + str(self.marker) + '"\nexit 99\n')
        browser.chmod(0o700)
        self.env.update(BSESS_FIREFOX_BINARY=str(browser), BSESS_CHROME_BINARY=str(browser))

    def tearDown(self):
        self.assertFalse(self.marker.exists(), "A command launched a browser")

    def run_cli(self, *args, code=0):
        result = subprocess.run([BINARY, *args], env=self.env, capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, code, (args, result.stderr))
        for secret in SECRETS:
            self.assertNotIn(secret, result.stderr)
        if code:
            self.assertEqual(result.stdout, "")
        return result

    def test_native_profile_discovery_tabs_and_urls(self):
        profiles = json.loads(self.run_cli("profiles", "--json").stdout)
        self.assertEqual(len(profiles), 1)
        self.assertIn(str(self.profile), json.dumps(profiles))
        tabs = json.loads(self.run_cli("tabs", "--json").stdout)
        self.assertEqual(len(tabs), 1)
        self.assertEqual(tabs[0]["url"], URL + "?private=TEST-QUERY")
        urls = json.loads(self.run_cli("urls", "--json").stdout)
        self.assertEqual(urls, [tabs[0]["url"]])

    def test_sessions_cookies_and_legacy_compatibility(self):
        for command, flags, key, count in (("session", "-sf", "sessions", 3),
                                           ("cookies", "-ac", "cookies", 4)):
            with self.subTest(command=command):
                modern = json.loads(self.run_cli(command, URL, "--json").stdout)
                legacy = json.loads(self.run_cli("extract", "-b", "firefox", "--profile",
                    str(self.profile), "--url", URL, flags, "--format", "json").stdout)
                self.assertEqual(modern[key], legacy[key])
                self.assertEqual(modern["count"], count)
                self.assertEqual(set(modern), set(legacy))

    def test_native_getopt_ordering_and_option_terminator(self):
        for args in (("--json", "cookies", URL), ("cookies", URL, "--json"),
                     ("--profile", str(self.profile), "cookies", "--json", URL)):
            with self.subTest(args=args):
                self.assertEqual(json.loads(self.run_cli(*args).stdout)["count"], 4)
        self.run_cli("cookies", "--", "--json", code=2)

    def test_metadata_never_reads_cookie_database(self):
        self.db.close()
        (self.profile / "cookies.sqlite").unlink()
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        for command in ("profiles", "tabs", "urls"):
            self.run_cli(command, "--json")

    def test_private_cache_and_stale_refs(self):
        tabs = json.loads(self.run_cli("tabs", "--json").stdout)
        ref = tabs[0]["ref"]
        self.assertEqual(json.loads(self.run_cli("session", "--tab", ref, "--json").stdout)["count"], 3)
        cache_dir = self.runtime / "bsess"
        self.assertEqual(cache_dir.stat().st_mode & 0o777, 0o700)
        for path in cache_dir.iterdir():
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            for private in (str(self.profile), "https://", "example.test", *SECRETS):
                self.assertNotIn(private, path.read_text())
        session = self.profile / "sessionstore-backups/recovery.jsonlz4"
        session.write_bytes(fixtures.mozlz4({"windows": [{"tabs": [{
            "entries": [{"url": URL + "/changed"}], "index": 1}]}]}))
        stamp = time.time_ns() + 1_000_000_000
        os.utime(session, ns=(stamp, stamp))
        self.run_cli("session", "--tab", ref, "--json", code=3)

    def test_unsafe_runtime_and_ref_permissions_fail_closed(self):
        self.run_cli("tabs", "--json")
        cache = self.runtime / "bsess/tab-refs.json"
        cache.chmod(0o644)
        self.run_cli("session", "--tab", "1:1", code=3)
        cache.chmod(0o600)
        self.runtime.chmod(0o777)
        self.run_cli("tabs", "--json", code=5)

    def test_source_database_and_session_are_not_modified(self):
        paths = [self.profile / "cookies.sqlite",
                 self.profile / "sessionstore-backups/recovery.jsonlz4"]
        def snapshot():
            return [(p.stat().st_ino, p.stat().st_mtime_ns, p.stat().st_size,
                     hashlib.sha256(p.read_bytes()).hexdigest()) for p in paths]
        before = snapshot()
        self.run_cli("cookies", URL, "--json")
        self.assertEqual(before, snapshot())

    def test_unavailable_capabilities_fail_without_profiles_or_side_effects(self):
        # Both absent paths and FIFOs: unsupported must precede all DB/profile IO.
        blocked = self.root / "blocked-profile"
        blocked.mkdir()
        for filename in ("Cookies", "cookies.sqlite", "Local State"):
            os.mkfifo(blocked / filename, 0o600)
        for profile in (self.root / "missing-profile", blocked):
            commands = [
                ("browser", "launch", "firefox", "--temporary", "--headless"),
                ("browser", "launch", "chrome", "--temporary", "--headless"),
                ("browser", "stop", "--instance", "synthetic-missing"),
                ("tabs", "--backend", "live", "--profile", str(profile)),
                ("doctor", "-b", "firefox", "--backend", "live", "--profile", str(profile)),
                ("session", "--instance", "synthetic-missing", URL),
                ("profiles", "-b", "firefox", "--backend", "live", "--json"),
            ]
            for args in commands:
                with self.subTest(args=args):
                    before = set(self.root.rglob("*"))
                    result = self.run_cli(*args, code=4)
                    self.assertIn("Darwin", result.stderr)
                    self.assertIn("not implemented", result.stderr)
                    self.assertEqual(before, set(self.root.rglob("*")))


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Synthetic, isolated metadata-only Chrome profile discovery tests."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())
# Deliberate application safety bounds, not real-profile compatibility evidence.
METADATA_LIMIT = 1024 * 1024
PROFILE_LIMIT = 4096


class ChromeProfiles(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="chrome-profiles-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.home = self.root / "home"
        self.home.mkdir()
        self.config = self.home / ".config"
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(self.home), XDG_CONFIG_HOME=str(self.config),
                        XDG_RUNTIME_DIR=str(self.runtime),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        for key in ("CHROME_CONFIG_HOME", "CHROME_USER_DATA_DIR", "BSESS_RUNTIME_DIR",
                    "SESHPEEK_RUNTIME_DIR"):
            self.env.pop(key, None)
        self.chrome = self.config / "google-chrome"

    def cli(self, *args, code=0):
        p = subprocess.run([BINARY, *args], env=self.env, capture_output=True,
                           text=True, timeout=8)
        self.assertEqual(p.returncode, code, p.stderr)
        return p

    def profiles(self, code=0, backend="offline"):
        p = self.cli("profiles", "-b", "chrome", "--backend", backend, "--json", code=code)
        return json.loads(p.stdout) if code == 0 else p

    def fixture(self, root=None, leaf="Default", name="Synthetic profile", state=True):
        root = self.chrome if root is None else root
        path = root / leaf
        path.mkdir(parents=True, exist_ok=True)
        (path / "Preferences").write_text(json.dumps({"profile": {"name": name}}))
        if state:
            self.state({leaf: {"name": name}}, root)
        return path

    def state(self, cache, root=None):
        root = self.chrome if root is None else root
        (root / "Local State").write_text(json.dumps({"profile": {
            "info_cache": cache, "last_used": "Default"},
            "os_crypt": {"encrypted_key": "SYNTHETIC-NOT-A-KEY"}}))

    def test_empty_and_browser_default(self):
        self.assertEqual(self.profiles(), [])
        self.assertEqual(json.loads(self.cli("profiles", "--json").stdout), [])

    def test_metadata_stable_identity_and_private_cache(self):
        path = self.fixture(name="Synthetic 日本語\nname")
        first = self.profiles()
        self.assertEqual(first, self.profiles())
        self.assertEqual(first[0]["path"], str(path.resolve()))
        self.assertEqual(first[0]["name"], "Synthetic 日本語\nname")
        self.assertEqual(first[0]["browser"], "chrome")
        self.assertEqual(first[0]["backend"], "offline")
        self.assertFalse(first[0]["default"])
        self.assertRegex(first[0]["id"], r"^chrome-[0-9a-f]{64}$")
        cache = next(self.runtime.rglob("metadata-cache.json")).read_text()
        for private in (str(path), "日本語", "SYNTHETIC-NOT-A-KEY"):
            self.assertNotIn(private, cache)
        self.assertEqual(json.loads(cache)["instances"], [])

    def test_profile_names_cannot_inject_terminal_controls(self):
        self.fixture(name="Synthetic\x1b[31m\nname")
        p = self.cli("profiles", "-b", "chrome", "--backend", "offline", "--color", "never")
        self.assertNotIn("\x1b", p.stdout)
        self.assertNotIn("Synthetic\x1b[31m\nname", p.stdout)

    def test_official_channels_not_chromium(self):
        for channel in ("google-chrome", "google-chrome-beta", "google-chrome-unstable",
                        "google-chrome-canary", "google-chrome-for-testing", "chromium"):
            self.fixture(self.config / channel)
        self.assertEqual(len(self.profiles()), 5)

    def test_environment_precedence(self):
        self.fixture()
        alternate = self.root / "chrome-config"
        wanted = self.fixture(alternate / "google-chrome-beta")
        self.env["CHROME_CONFIG_HOME"] = str(alternate)
        self.assertEqual([p["path"] for p in self.profiles()], [str(wanted)])
        user = self.root / "override"
        explicit = self.fixture(user)
        self.env["CHROME_USER_DATA_DIR"] = str(user)
        self.assertEqual([p["path"] for p in self.profiles()], [str(explicit)])

    def test_home_fallback(self):
        self.env.pop("XDG_CONFIG_HOME")
        self.fixture()
        self.assertEqual(len(self.profiles()), 1)

    def test_flatpak_metadata_fifo_and_dedup(self):
        flatpak = self.home / ".var/app/com.google.Chrome/config/google-chrome"
        path = self.fixture(flatpak)
        (path / "Network").mkdir()
        os.mkfifo(path / "Network/Cookies")
        os.mkfifo(path / "Cookies")
        self.assertEqual([p["path"] for p in self.profiles()], [str(path)])
        self.config.mkdir(parents=True)
        self.chrome.symlink_to(flatpak, target_is_directory=True)
        self.assertEqual(len(self.profiles()), 1)
        (flatpak / "Local State").unlink()
        self.assertEqual(len(self.profiles()), 1)

    def test_flatpak_suppressed_by_explicit_chrome_overrides(self):
        flatpak = self.home / ".var/app/com.google.Chrome/config/google-chrome"
        self.fixture(flatpak)
        wanted = self.fixture()
        self.env["CHROME_CONFIG_HOME"] = str(self.config)
        self.assertEqual([p["path"] for p in self.profiles()], [str(wanted)])
        self.env.pop("CHROME_CONFIG_HOME")
        self.env["CHROME_USER_DATA_DIR"] = str(self.chrome)
        self.assertEqual([p["path"] for p in self.profiles()], [str(wanted)])

    def test_fallback_conventional_leaves_with_preferences(self):
        for leaf in ("Default", "Profile 12", "Other", "Profile x"):
            self.fixture(leaf=leaf, state=False)
        (self.chrome / "Profile 99").mkdir()
        self.assertEqual(len(self.profiles()), 2)

    def test_cookie_fifos_never_opened(self):
        path = self.fixture()
        (path / "Network").mkdir()
        os.mkfifo(path / "Network/Cookies")
        os.mkfifo(path / "Cookies")
        self.assertEqual(len(self.profiles()), 1)
        (self.chrome / "Local State").unlink()
        self.assertEqual(len(self.profiles()), 1)

    def test_nonconventional_registered_leaf_and_stale(self):
        self.fixture(leaf="Synthetic Custom")
        self.state({"Synthetic Custom": {}, "Profile 88": {}})
        self.assertEqual(len(self.profiles()), 1)

    def test_unsafe_leaves(self):
        self.fixture()
        for leaf in ("..", ".", "../outside", "a/b", "a\\b", "bad\nname", ""):
            with self.subTest(leaf=leaf):
                self.state({leaf: {}})
                self.profiles(code=3)

    def test_symlink_escape_and_canonical_dedup(self):
        self.fixture()
        other = self.root / "other"
        other.mkdir()
        alias = self.chrome / "Profile 2"
        alias.symlink_to(other, target_is_directory=True)
        self.state({"Default": {}, "Profile 2": {}})
        self.profiles(code=3)
        alias.unlink()
        alias.symlink_to(self.chrome / "Default", target_is_directory=True)
        self.assertEqual(len(self.profiles()), 1)
        (self.config / "google-chrome-beta").symlink_to(self.chrome, target_is_directory=True)
        self.assertEqual(len(self.profiles()), 1)

    def test_invalid_oversized_nonregular_metadata(self):
        self.fixture()
        state = self.chrome / "Local State"
        for content in ("{", "[]", '{"profile":[]}',
                        '{"profile":{"info_cache":[]}}',
                        '{"profile":{"info_cache":{"Default":{"name":4}}}}',
                        '{"profile":{},"profile":{}}', " " * (METADATA_LIMIT + 1)):
            with self.subTest(content=content[:60]):
                state.write_text(content)
                self.profiles(code=3)
        state.unlink()
        os.mkfifo(state)
        self.profiles(code=3)
        state.unlink()
        state.symlink_to(self.chrome / "Default/Preferences")
        self.profiles(code=3)

    def test_bad_fallback_preferences(self):
        path = self.fixture(state=False)
        (path / "Preferences").write_text("broken")
        self.profiles(code=3)
        (path / "Preferences").unlink()
        os.mkfifo(path / "Preferences")
        self.profiles(code=3)

    def test_fallback_symlink_escape(self):
        self.chrome.mkdir(parents=True)
        outside = self.root / "outside"
        outside.mkdir()
        (self.chrome / "Default").symlink_to(outside, target_is_directory=True)
        self.profiles(code=3)

    def test_doctor_without_profile_remains_probe_only(self):
        self.fixture()
        state = self.chrome / "Local State"
        state.unlink()
        os.mkfifo(state)
        report = json.loads(self.cli("doctor", "-b", "chrome", "--json").stdout)
        self.assertIn("not-requested", report["schema_probe"])

    def test_profile_count_limit(self):
        self.fixture()
        self.state({f"Profile {i}": {} for i in range(PROFILE_LIMIT + 1)})
        self.profiles(code=3)

    def test_metadata_size_limit_inclusive_for_both_sources(self):
        path = self.fixture()
        state = self.chrome / "Local State"
        content = state.read_text()
        state.write_text(content + " " * (METADATA_LIMIT - len(content.encode())))
        self.assertEqual(len(self.profiles()), 1)
        state.unlink()
        prefs = path / "Preferences"
        content = prefs.read_text()
        prefs.write_text(content + " " * (METADATA_LIMIT - len(content.encode())))
        self.assertEqual(len(self.profiles()), 1)
        with prefs.open("a") as stream:
            stream.write(" ")
        self.profiles(code=3)

    def test_ambiguous_auto_and_duplicate_name(self):
        self.fixture()
        self.fixture(leaf="Profile 2", state=False)
        (self.chrome / "Local State").unlink()
        for extra in ([], ["--profile", "Synthetic profile"]):
            p = self.cli("cookies", "https://example.test/", "-b", "chrome", "--json",
                         *extra, code=2)
            self.assertIn("--backend offline", p.stderr)

    def test_explicit_directory_overrides_malformed_discovery(self):
        path = self.fixture()
        (self.chrome / "Local State").write_text("broken")
        p = self.cli("cookies", "https://example.test/", "-b", "chrome", "--profile",
                     str(path), "--json", code=3)
        self.assertIn("Cookie DB", p.stderr)

    def test_name_id_selection_and_stale_id(self):
        self.fixture(name="Unique synthetic")
        record = self.profiles()[0]
        for selection in (record["id"], record["name"]):
            p = self.cli("cookies", "https://example.test/", "-b", "chrome", "--profile",
                         selection, "--json", code=3)
            self.assertIn("Cookie DB", p.stderr)
        self.cli("cookies", "https://example.test/", "-b", "chrome", "--profile",
                 "chrome-stale", "--json", code=3)

    def test_auto_managed_union_cache_separation(self):
        self.fixture()
        self.profiles()
        cache = next(self.runtime.rglob("metadata-cache.json"))
        (cache.parent / "synthetic.json").write_text(json.dumps({
            "browser": "chrome", "id": "synthetic-managed"}))
        self.assertEqual(len(self.profiles()), 1)
        records = self.profiles(backend="auto")
        self.assertEqual(len(records), 2)
        self.assertEqual(records[1]["source"], "managed-instance")
        cached = json.loads(cache.read_text())
        self.assertEqual(cached["instances"], ["synthetic-managed"])
        self.assertEqual(cached["profiles"], [records[0]["id"]])
        self.assertEqual([r["id"] for r in self.profiles(backend="live")],
                         ["synthetic-managed"])

    def test_saved_tabs_stay_unsupported(self):
        self.fixture()
        self.cli("tabs", "-b", "chrome", "--json", code=4)


if __name__ == "__main__":
    unittest.main()

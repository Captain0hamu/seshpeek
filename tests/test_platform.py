#!/usr/bin/env python3
"""Synthetic runtime-path tests; no browser, cookie database, or user config."""
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import time
import unittest


BINARY = str(Path(sys.argv.pop(1)).resolve())


class RuntimePaths(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="bsess-platform-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.home = self.root / "home"
        self.home.mkdir(mode=0o700)
        self.profile = self.home / "synthetic-profile"
        backups = self.profile / "sessionstore-backups"
        backups.mkdir(parents=True)
        data = json.dumps({"windows": [{"tabs": [{"entries": [{
            "url": "https://synthetic.invalid/", "title": "Synthetic"
        }], "index": 1}]}]}).encode()
        remaining = len(data) - 15
        extension = bytearray()
        while remaining >= 255:
            extension.append(255)
            remaining -= 255
        extension.append(remaining)
        (backups / "recovery.jsonlz4").write_bytes(
            b"mozLz40\0" + struct.pack("<I", len(data)) + b"\xf0" + extension + data)
        self.base = self.root / "temporary"
        self.base.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(self.home), TMPDIR=str(self.base),
                        XDG_CONFIG_HOME=str(self.root / "config"),
                        XDG_CACHE_HOME=str(self.root / "cache"),
                        XDG_DATA_HOME=str(self.root / "data"),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        self.env.pop("XDG_RUNTIME_DIR", None)
        self.runtime = self.base / f"bsess-{os.geteuid()}"

    def command(self, *args, env=None):
        return subprocess.run([BINARY, *args], env=self.env if env is None else env,
                              capture_output=True, text=True, timeout=10)

    def tabs(self, env=None):
        return self.command("tabs", "--profile", str(self.profile), "--json", env=env)

    def complete(self, env=None):
        result = self.command("__complete", "--profile", "", env=env)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        return result.stdout.splitlines()

    def write_metadata(self, directory):
        directory.mkdir(mode=0o700, exist_ok=True)
        cache = directory / "metadata-cache.json"
        cache.write_text(json.dumps({"schema_version": 1, "updated_at": int(time.time()),
                                     "profiles": ["synthetic-profile"],
                                     "tabs": [], "instances": []}))
        cache.chmod(0o600)

    def test_tmpdir_without_configuration_and_completion_share_path(self):
        self.assertEqual(self.complete(), [])
        self.assertFalse(self.runtime.exists())
        result = self.tabs()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.runtime / "tab-refs.json").is_file())
        self.assertEqual(stat.S_IMODE(self.runtime.stat().st_mode), 0o700)
        self.write_metadata(self.runtime)
        self.assertEqual(self.complete(), ["synthetic-profile"])
        self.assertFalse((self.root / "config").exists())

    def test_firefox_registry_roots_are_metadata_only(self):
        roots = [self.home / ".mozilla/firefox",
                 self.home / ".var/app/org.mozilla.firefox/.mozilla/firefox",
                 self.home / ".var/app/org.mozilla.firefox/config/mozilla/firefox",
                 self.home / "snap/firefox/common/.mozilla/firefox",
                 Path(self.env["XDG_CONFIG_HOME"]) / "mozilla/firefox"]
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        before = {p: p.read_bytes() for p in self.profile.rglob("*") if p.is_file()}
        for root in roots:
            with self.subTest(root=root.relative_to(self.root)):
                root.mkdir(parents=True, exist_ok=True)
                registry = root / "profiles.ini"
                registry.write_text("[Profile0]\nName=Synthetic\nIsRelative=0\n"
                                    f"Path={self.profile}\nDefault=1\n")
                registry.chmod(0o400)
                result = self.command("profiles", "--json")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(len(json.loads(result.stdout)), 1)
                result = self.command("urls")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, "https://synthetic.invalid/\n")
                registry.unlink()
        self.assertEqual(before, {p: p.read_bytes() for p in before})

    def test_registry_root_aliases_and_repeated_profile_paths_are_not_ambiguous(self):
        root = self.home / ".mozilla/firefox"
        root.mkdir(parents=True)
        (root / "profiles.ini").write_text(
            f"[Profile0]\nName=Synthetic\nIsRelative=0\nPath={self.profile}\nDefault=1\n")
        # XDG points at the same registry using a different lexical spelling.
        config = self.home / "config-alias"
        config.mkdir()
        (config / "mozilla").symlink_to(self.home / ".mozilla", target_is_directory=True)
        env = dict(self.env, XDG_CONFIG_HOME=str(config))
        result = self.command("profiles", "--json", env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(json.loads(result.stdout)), 1)
        self.assertEqual(self.command("tabs", "--json", env=env).returncode, 0)

    def test_unset_xdg_config_uses_home_config_registry(self):
        registry = self.home / ".config/mozilla/firefox"
        registry.mkdir(parents=True)
        (registry / "profiles.ini").write_text(
            f"[Profile0]\nName=Synthetic\nIsRelative=0\nPath={self.profile}\nDefault=1\n")
        env = dict(self.env)
        env.pop("XDG_CONFIG_HOME")
        result = self.command("urls", env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "https://synthetic.invalid/\n")

    def test_owned_nonprivate_and_sticky_temporary_bases(self):
        for mode in (0o755, 0o1777):
            with self.subTest(mode=oct(mode)):
                base = self.root / ("temporary-" + oct(mode))
                base.mkdir(mode=0o700)
                base.chmod(mode)
                env = dict(self.env, TMPDIR=str(base))
                result = self.tabs(env)
                self.assertEqual(result.returncode, 0, result.stderr)
                runtime = base / self.runtime.name
                self.assertEqual(stat.S_IMODE(runtime.stat().st_mode), 0o700)
                self.write_metadata(runtime)
                self.assertEqual(self.complete(env), ["synthetic-profile"])

    def test_xdg_preferred_and_invalid_tmpdir_not_consulted(self):
        xdg = self.root / "xdg"
        xdg.mkdir(mode=0o700)
        env = dict(self.env, XDG_RUNTIME_DIR=str(xdg), TMPDIR="relative-invalid")
        result = self.tabs(env)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((xdg / "bsess" / "tab-refs.json").is_file())
        self.assertFalse(self.runtime.exists())
        self.write_metadata(xdg / "bsess")
        self.assertEqual(self.complete(env), ["synthetic-profile"])

    def test_invalid_configured_paths_do_not_fall_back(self):
        missing = self.root / "missing"
        regular = self.root / "regular"
        regular.touch()
        unsafe = self.root / "unsafe"
        unsafe.mkdir(mode=0o700)
        unsafe.chmod(0o777)
        linked = self.root / "linked"
        linked.symlink_to(self.base, target_is_directory=True)
        self.write_metadata(self.runtime)
        for variable in ("TMPDIR", "XDG_RUNTIME_DIR"):
            values = ["relative-invalid", str(missing), str(regular), str(unsafe), str(linked),
                      str(linked) + "/"]
            if variable == "XDG_RUNTIME_DIR":
                nonprivate = self.root / "nonprivate-xdg"
                nonprivate.mkdir(mode=0o700)
                nonprivate.chmod(0o755)
                values.append(str(nonprivate))
            for value in values:
                with self.subTest(variable=variable, value=value):
                    env = dict(self.env, **{variable: value})
                    result = self.tabs(env)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, "")
                    self.assertEqual(self.complete(env), [])
                    self.assertFalse((self.runtime / "tab-refs.json").exists())
                    self.assertFalse((self.base / "bsess").exists())
        self.assertFalse(missing.exists())

    def test_runtime_symlink_and_unsafe_permissions_rejected(self):
        target = self.root / "target"
        self.write_metadata(target)
        self.runtime.symlink_to(target, target_is_directory=True)
        self.assertNotEqual(self.tabs().returncode, 0)
        self.assertEqual(self.complete(), [])
        self.assertFalse((target / "tab-refs.json").exists())
        self.runtime.unlink()
        self.write_metadata(self.runtime)
        self.runtime.chmod(0o755)
        self.assertNotEqual(self.tabs().returncode, 0)
        self.assertEqual(self.complete(), [])
        self.assertEqual(stat.S_IMODE(self.runtime.stat().st_mode), 0o755)

    def test_completion_does_not_create_any_missing_directory(self):
        for variable in ("TMPDIR", "XDG_RUNTIME_DIR"):
            missing = self.root / ("missing-" + variable)
            env = dict(self.env, **{variable: str(missing)})
            self.assertEqual(self.complete(env), [])
            self.assertFalse(missing.exists())
        xdg = self.root / "xdg-empty"
        xdg.mkdir(mode=0o700)
        self.assertEqual(self.complete(dict(self.env, XDG_RUNTIME_DIR=str(xdg))), [])
        self.assertEqual(list(xdg.iterdir()), [])
        self.assertEqual(list(self.base.iterdir()), [])


if __name__ == "__main__":
    unittest.main(verbosity=2)

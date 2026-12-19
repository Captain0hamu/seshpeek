#!/usr/bin/env python3
"""Brand migration uses synthetic profiles only; legacy interfaces stay usable."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from source_context import source_root

BINARY = Path(sys.argv.pop(1)).resolve()
ROOT = source_root(required=("cmake/sync_brand.cmake", "cmake/brand.h.in"))
RELEASE = json.loads((ROOT / "release.json").read_text())
_argv = sys.argv[:]
sys.argv = [sys.argv[0], str(BINARY)]
import test_cli as fixtures
sys.argv = _argv


class Branding(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="brand-tests-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.profile = self.root / "profile"
        self.db = fixtures.fixture(self.profile)
        self.addCleanup(self.db.close)
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("BSESS_", RELEASE["env_prefix"] + "_"))}
        self.env.update(HOME=str(self.root), XDG_RUNTIME_DIR=str(self.runtime),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        self.alias = BINARY.parent / RELEASE["legacy_name"]
        self.url = "https://example.test/app/page"

    def run_cli(self, *args, binary=None, env=None, code=0):
        result = subprocess.run([str(binary or BINARY), *args], env=env or self.env,
                                capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, code, result.stderr)
        if code:
            self.assertEqual(result.stdout, "")
        return result.stdout

    def test_release_identity_and_legacy_entrypoint(self):
        self.assertEqual(BINARY.name, RELEASE["name"])
        self.assertTrue(self.alias.is_file())
        version = RELEASE["name"] + " " + RELEASE["version"] + "\n"
        self.assertEqual(self.run_cli("--version"), version)
        self.assertEqual(self.run_cli("--version", binary=self.alias), version)
        self.assertEqual(self.run_cli("--help"), self.run_cli("--help", binary=self.alias))
        self.assertIn("Usage: " + RELEASE["name"], self.run_cli("--help"))

    def test_environment_alias_priority_and_explicit_empty(self):
        rules = self.root / "rules.json"
        rules.write_text(json.dumps({"schema_version": 1, "generic": {}, "frameworks": []}))
        flags = ("session", self.url, "--profile", str(self.profile), "--json")
        canonical = RELEASE["env_prefix"] + "_PATTERNS"
        missing = str(self.root / "missing.json")
        for changes in ({"BSESS_PATTERNS": str(rules)},
                        {canonical: str(rules)},
                        {canonical: str(rules), "BSESS_PATTERNS": missing}):
            result = json.loads(self.run_cli(*flags, env=dict(self.env, **changes)))
            self.assertEqual(result["count"], 0)
        for value in (missing, ""):
            self.run_cli(*flags, env=dict(self.env, **{canonical: value,
                "BSESS_PATTERNS": str(rules)}), code=3)

    def test_dedicated_tui_entry_and_completion_context(self):
        entry = BINARY.parent / RELEASE["tui_name"]
        self.assertTrue(entry.is_file())
        self.assertIn("Usage: " + RELEASE["tui_name"], self.run_cli("--help", binary=entry))
        self.assertEqual(self.run_cli("--version", binary=entry),
                         RELEASE["name"] + " " + RELEASE["version"] + "\n")
        for flags in (("__complete",), ("__complete", "--")):
            candidates = set(self.run_cli(*flags, binary=entry).splitlines())
            self.assertIn("--profile", candidates)
            self.assertNotIn("--json", candidates)
            self.assertNotIn("--headless", candidates)

    def test_new_and_legacy_share_safe_runtime_and_schema(self):
        tabs = json.loads(self.run_cli("tabs", "--profile", str(self.profile), "--json"))
        self.assertTrue((self.runtime / RELEASE["runtime_namespace"] / "tab-refs.json").is_file())
        flags = ("session", "--tab", tabs[0]["ref"], "--profile", str(self.profile), "--json")
        modern = json.loads(self.run_cli(*flags))
        legacy = json.loads(self.run_cli(*flags, binary=self.alias))
        self.assertEqual(set(modern), set(legacy))
        for key in ("browser", "backend", "url", "context", "mode", "count", "sessions", "validation"):
            self.assertEqual(modern[key], legacy[key])
        self.assertEqual(modern["tool_version"], RELEASE["version"])
        self.assertEqual(modern["schema_version"], 1)

    def test_shells_register_both_names(self):
        for shell in ("bash", "zsh", "fish"):
            with self.subTest(shell=shell):
                executable = shutil.which(shell)
                self.assertIsNotNone(executable, shell + " is required for this gate")
                script = self.root / ("completion." + shell)
                script.write_text(self.run_cli("completion", shell))
                new, old = RELEASE["name"], RELEASE["legacy_name"]
                if shell == "bash":
                    command = ['source "$1"; complete -p ' + new + ' ' + old, "test", str(script)]
                elif shell == "zsh":
                    command = ['source "$1"; [[ ${_comps[' + new + ']} == _bsess_complete && '
                               '${_comps[' + old + ']} == _bsess_complete ]]', "test", str(script)]
                else:
                    command = ['source "$argv[1]"; complete -c ' + new + '; complete -c ' + old,
                               str(script)]
                result = subprocess.run([executable, "-c", *command], env=self.env,
                                        capture_output=True, text=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_build_metadata_rejects_unsafe_or_unverified_values(self):
        root = ROOT
        project = self.root / "manifest-project"
        (project / "cmake").mkdir(parents=True)
        (project / "include").mkdir()
        for filename in ("sync_brand.cmake", "brand.h.in"):
            shutil.copy2(root / "cmake" / filename, project / "cmake" / filename)
        cases = ({"schema_version": 2}, {"schema_version": "1"}, {"name": "../../outside"},
                 {"tui_name": RELEASE["name"]}, {"tui_name": RELEASE["legacy_name"]},
                 {"tui_name": "../outside"},
                 {"legacy_name": RELEASE["name"]}, {"env_prefix": "lowercase"},
                 {"runtime_namespace": "../runtime"}, {"version": "latest"},
                 {"repository": "not/a/repository"}, {"supported_targets": ["darwin-arm64"]},
                 {"supported_targets": {"0": "linux-x86_64"}})
        for change in cases:
            with self.subTest(change=change):
                (project / "release.json").write_text(json.dumps(dict(RELEASE, **change)))
                result = subprocess.run(["cmake", "-P", str(project / "cmake" / "sync_brand.cmake")],
                                        cwd=project, env=self.env, capture_output=True, text=True,
                                        timeout=15)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse((project / "include" / "bsess_brand.h").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)

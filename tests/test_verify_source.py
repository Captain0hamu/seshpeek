#!/usr/bin/env python3
"""Exact-input runner guards, using synthetic Git repositories only."""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from project_context import VERIFICATION_ROOT

spec = importlib.util.spec_from_file_location("verify_source", VERIFICATION_ROOT / "tools/verify-source.py")
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)


class VerifySource(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="verify-source-fixture-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.source = self.root / "source"
        self.verification = self.root / "verification"
        for root in (self.source, self.verification):
            root.mkdir()
            self.git(root, "init", "--quiet")
            self.git(root, "config", "user.email", "synthetic@example.test")
            self.git(root, "config", "user.name", "Synthetic Fixture")
        (self.source / "src").mkdir()
        (self.source / "include").mkdir()
        (self.source / "src/fixture.c").write_text("/* synthetic */\n")
        (self.source / "include/fixture.h").write_text("/* synthetic */\n")
        (self.source / "CMakeLists.txt").write_text("# synthetic\n")
        (self.source / "release.json").write_text(json.dumps({"schema_version": 1, "version": "0.6.1"}))
        (self.verification / "interface.json").write_text((VERIFICATION_ROOT / "interface.json").read_text())
        for root in (self.source, self.verification):
            self.git(root, "add", ".")
            self.git(root, "commit", "--quiet", "-m", "Synthetic fixture")
        self.source_sha = self.git(self.source, "rev-parse", "HEAD")
        self.verification_sha = self.git(self.verification, "rev-parse", "HEAD")
        self.args = argparse.Namespace(source=str(self.source), source_sha=self.source_sha,
                                       verification_sha=self.verification_sha, build=str(self.root / "build"),
                                       manifest=None, sanitize=False, mode="check", jobs=1)

    def git(self, root, *args):
        return subprocess.check_output(["git", "-C", str(root), *args], text=True).strip()

    def run_fixture(self):
        with mock.patch.object(runner, "VERIFICATION_ROOT", self.verification):
            runner.run(self.args)

    def test_clean_exact_commits_produce_two_root_evidence(self):
        self.run_fixture()
        evidence = json.loads((self.root / "build/verification-evidence.json").read_text())
        self.assertEqual(evidence["status"], "passed")
        self.assertEqual(evidence["source"]["commit"], self.source_sha)
        self.assertEqual(evidence["verification"]["commit"], self.verification_sha)
        self.assertEqual(evidence["commands"], [])
        self.assertEqual(evidence["contract"]["release"]["version"], "0.6.1")
        self.assertEqual(evidence["contract"]["interface"]["source_series"], "0.6")

    def test_source_release_outside_series_rejected(self):
        for version in ("0.4.1", "0.5.1", "0.6.1rc1", "0.6"):
            with self.subTest(version=version):
                (self.source / "release.json").write_text(json.dumps(
                    {"schema_version": 1, "version": version}))
                with self.assertRaisesRegex(ValueError, "version series 0.6"):
                    runner.validate_contract(self.source, self.verification,
                                             self.source_sha, self.verification_sha)

    def test_verification_interface_outside_series_rejected(self):
        path = self.verification / "interface.json"
        interface = json.loads(path.read_text())
        for series in ("0.4", "0.5", ["0.4", "0.5"], None):
            with self.subTest(series=series):
                path.write_text(json.dumps(dict(interface, source_series=series)))
                with self.assertRaisesRegex(ValueError, "source series .*expected 0.6"):
                    runner.validate_contract(self.source, self.verification,
                                             self.source_sha, self.verification_sha)

    def test_fake_source_commit_fails_before_creating_build(self):
        self.args.source_sha = "0" * 40
        with self.assertRaisesRegex(ValueError, "Source HEAD mismatch"):
            self.run_fixture()
        self.assertFalse((self.root / "build").exists())

    def test_fake_verification_commit_fails_closed(self):
        self.args.verification_sha = "0" * 40
        with self.assertRaisesRegex(ValueError, "Verification HEAD mismatch"):
            self.run_fixture()

    def test_dirty_tracked_source_rejected(self):
        (self.source / "src/fixture.c").write_text("/* modified */\n")
        with self.assertRaisesRegex(ValueError, "Source checkout is dirty"):
            self.run_fixture()

    def test_untracked_verification_rejected(self):
        (self.verification / "untracked").write_text("synthetic")
        with self.assertRaisesRegex(ValueError, "Verification checkout is dirty"):
            self.run_fixture()

    def test_build_inside_either_checkout_rejected(self):
        for root in (self.source, self.verification):
            self.args.build = str(root / "build")
            with self.assertRaisesRegex(ValueError, "outside both checkouts"):
                self.run_fixture()

    def test_nonempty_unproven_build_rejected(self):
        build = self.root / "build"
        build.mkdir()
        (build / "stale").write_text("synthetic")
        with self.assertRaisesRegex(ValueError, "no verification evidence"):
            self.run_fixture()

    def test_manifest_mismatched_pin_rejected(self):
        manifest = self.root / "pin.json"
        manifest.write_text(json.dumps({"schema_version": 1, "protocol": 1,
                                        "verification_commit": "0" * 40}))
        self.args.manifest = str(manifest)
        with self.assertRaisesRegex(ValueError, "manifest commit"):
            self.run_fixture()

    def test_manifest_matching_pin_accepted(self):
        manifest = self.root / "pin.json"
        manifest.write_text(json.dumps({"schema_version": 1, "protocol": 1,
                                        "verification_commit": self.verification_sha}))
        self.args.manifest = str(manifest)
        self.run_fixture()

    def test_manifest_malformed_fields_rejected(self):
        manifest = self.root / "pin.json"
        cases = (
            {"schema_version": 2, "protocol": 1, "verification_commit": self.verification_sha},
            {"schema_version": 1, "protocol": 2, "verification_commit": self.verification_sha},
            {"schema_version": 1, "protocol": 1, "verification_commit": self.verification_sha.upper()},
            {"schema_version": 1, "protocol": 1, "verification_commit": self.verification_sha,
             "extra": True},
            {"schema_version": 1, "protocol": 1},
        )
        for pin in cases:
            with self.subTest(pin=pin):
                manifest.write_text(json.dumps(pin))
                self.args.manifest = str(manifest)
                with self.assertRaises(ValueError):
                    self.run_fixture()
                self.assertFalse((self.root / "build").exists())

    def test_missing_source_error_is_actionable(self):
        result = subprocess.run([sys.executable, str(VERIFICATION_ROOT / "tools/verify-source.py"),
                                 "--source", str(self.root / "missing"),
                                 "--source-sha", self.source_sha,
                                 "--verification-sha", self.verification_sha,
                                 "--build", str(self.root / "build")],
                                capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("verify-source:", result.stderr)
        self.assertIn("missing", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_full_sha_required(self):
        for value in ("HEAD", "a" * 39, "g" * 40):
            with self.assertRaises(argparse.ArgumentTypeError):
                runner.sha_argument(value)

    def test_full_mode_connects_installer_two_roots_sanitizer_and_ctest(self):
        self.args.mode = "tests"
        self.args.sanitize = True
        real_run = subprocess.run
        commands = []

        def fake_build(argv, **kwargs):
            if argv[0] == "git":
                return real_run(argv, **kwargs)
            commands.append((argv, kwargs))
            if "--generate" in argv:
                output = Path(argv[argv.index("--output-file") + 1])
                output.parent.mkdir(parents=True)
                output.write_text("#!/bin/sh\n# synthetic installer\n")
            return subprocess.CompletedProcess(argv, 0)

        with mock.patch.dict(os.environ, {"PYTHONPATH": "/synthetic/gi-packages"}), \
                mock.patch.object(runner.subprocess, "run", side_effect=fake_build):
            self.run_fixture()
        self.assertEqual(len(commands), 4)
        self.assertIn("--source-dir", commands[0][0])
        self.assertIn("-DBSESS_SANITIZE=ON", commands[1][0])
        self.assertIn("-DBUILD_TESTING=ON", commands[1][0])
        self.assertIn("-DBSESS_VERIFICATION_DIR=" + str(self.verification), commands[1][0])
        self.assertEqual(commands[3][0][0], "ctest")
        self.assertIn("--parallel", commands[3][0])
        self.assertIn("-LE", commands[3][0])
        self.assertIn("host-tool", commands[3][0])
        env = commands[3][1]["env"]
        self.assertEqual(env["SESHPEEK_SOURCE_DIR"], str(self.source))
        self.assertEqual(env["PYTHONPATH"], str(self.verification) + os.pathsep + "/synthetic/gi-packages")
        self.assertEqual(env["SESHPEEK_INSTALLER"], str(self.root / "build/generated/install.sh"))
        evidence = json.loads((self.root / "build/verification-evidence.json").read_text())
        self.assertEqual(evidence["status"], "passed")
        self.assertTrue(all(entry["returncode"] == 0 for entry in evidence["commands"]))


if __name__ == "__main__":
    unittest.main(verbosity=2)

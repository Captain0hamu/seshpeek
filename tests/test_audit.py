#!/usr/bin/env python3
"""Synthetic repositories only; no browser/profile/network access."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


AUDIT = Path(__file__).resolve().parents[1] / "tools/audit-source.py"


class AuditTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="source-audit-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.git("init", "-q")
        self.git("config", "user.name", "Synthetic Test")
        self.git("config", "user.email", "test@example.invalid")

    def git(self, *args):
        return subprocess.run(["git", "-C", str(self.root), *args], check=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def write(self, name, data):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def commit(self):
        self.git("add", "--all")
        self.git("commit", "-qm", "Synthetic fixture")

    def audit(self, expected):
        result = subprocess.run(["python3", str(AUDIT), "--repo", str(self.root)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
        return json.loads(result.stdout), result.stdout

    def test_clean_encoded_fixtures_and_ignored_files(self):
        self.write(".gitignore", b"profiles/\n*.sqlite\n*.har\n")
        self.write("test.py", b'value = b"SQLite format 3\\0"; magic = b"mozLz40\\0"\n')
        self.commit()
        self.write("profiles/cookies.sqlite", b"SQLite format 3\x00SYNTHETIC")
        self.write("ignored.har", b"synthetic ignored capture")
        # An unreadable ignored file must never be opened, even for content detection.
        (self.root / "profiles/cookies.sqlite").chmod(0)
        report, _ = self.audit(0)
        self.assertEqual(report["findings"], [])
        self.assertGreaterEqual(report["skipped"]["ignored_paths_not_opened"], 2)
        self.assertIn("Heuristic", report["limits"])
        self.assertEqual(self.git("ls-files").stdout, b".gitignore\ntest.py\n")

    def test_current_untracked_and_historical_magic(self):
        self.write("old.bin", b"SQLite format 3\x00SYNTHETIC")
        self.commit()
        (self.root / "old.bin").unlink()
        self.commit()
        self.write("new.bin", b"mozLz40\x00SYNTHETIC")
        report, _ = self.audit(1)
        self.assertIn({"scope": "history", "path": "old.bin", "rule": "sqlite-magic"}, report["findings"])
        self.assertIn({"scope": "current", "path": "new.bin", "rule": "firefox-lz4-profile-magic"}, report["findings"])

    def test_high_confidence_secrets_are_redacted(self):
        tokens = [b"gh" + b"p_" + b"A" * 36,
                  b"github_" + b"pat_" + b"B" * 82,
                  b"AK" + b"IA" + b"C" * 16,
                  b"-----BEGIN " + b"PRIVATE KEY-----"]
        self.write("synthetic.txt", b"\n".join(tokens))
        self.commit()
        report, output = self.audit(1)
        self.assertEqual({f["rule"] for f in report["findings"]},
                         {"github-token", "aws-access-key", "private-key-pem"})
        for token in tokens:
            self.assertNotIn(token.decode(), output)

    def test_historical_rename_and_nondefault_branch(self):
        self.write("safe.txt", b"synthetic")
        self.commit()
        branch = self.git("branch", "--show-current").stdout.decode().strip()
        self.git("checkout", "-qb", "other")
        self.git("mv", "safe.txt", "cookies-export.json")
        self.commit()
        self.git("checkout", "-q", branch)
        report, _ = self.audit(1)
        self.assertTrue(any(f["path"] == "cookies-export.json" and f["scope"] == "history"
                            for f in report["findings"]))

    def test_names_and_symlink_not_followed(self):
        self.write("capture.har", b"synthetic")
        self.write("db.sqlite-wal", b"synthetic")
        with tempfile.TemporaryDirectory(prefix="outside-audit-") as outside:
            target = Path(outside) / "not-source"
            target.write_bytes(b"SQLite format 3\x00SYNTHETIC")
            (self.root / "link").symlink_to(target)
            report, _ = self.audit(1)
        self.assertEqual(report["skipped"]["symlinks_not_followed"], 1)
        self.assertEqual({f["path"] for f in report["findings"]}, {"capture.har", "db.sqlite-wal"})

    def test_tracked_directory_replaced_by_symlink_not_followed(self):
        self.write("source/file.txt", b"synthetic source")
        self.commit()
        (self.root / "source/file.txt").unlink()
        (self.root / "source").rmdir()
        with tempfile.TemporaryDirectory(prefix="outside-audit-") as outside:
            (Path(outside) / "file.txt").write_bytes(b"SQLite format 3\x00SYNTHETIC")
            (self.root / "source").symlink_to(outside, target_is_directory=True)
            report, _ = self.audit(0)
        self.assertGreaterEqual(report["skipped"]["symlinks_not_followed"], 1)
        self.assertEqual(report["findings"], [])

    def test_default_repo_is_callers_checkout_not_verification_root(self):
        self.write('clean.txt', b'Synthetic caller repository')
        self.commit()
        result = subprocess.run(['python3', str(AUDIT)], cwd=self.root,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)['reachable_commits'], 1)
        self.assertEqual(self.git('status', '--porcelain').stdout, b'')

    def stage(self, work):
        helper = AUDIT.parent / 'stage-snapshots.sh'
        return subprocess.run(['sh', '-c',
                               'repo=$1; source=$1; work=$2; . "$3"; stage_snapshots',
                               'snapshot-test', str(self.root), str(work), str(helper)],
                              capture_output=True, text=True)

    def test_snapshot_is_exact_commit_and_ignores_private_untracked_data(self):
        self.write('.gitignore', b'profiles/\n')
        self.write('source.c', b'/* Synthetic committed source */\n')
        self.commit()
        self.write('profiles/private.txt', b'SYNTHETIC ignored data, never stage')
        revision = self.git('rev-parse', 'HEAD').stdout.decode().strip()
        with tempfile.TemporaryDirectory(prefix='snapshot-output-') as temporary:
            work = Path(temporary)
            result = self.stage(work)
            self.assertEqual(result.returncode, 0, result.stderr)
            for role in ('application', 'verification'):
                self.assertFalse((work / role / 'profiles').exists())
                self.assertEqual((work / role / 'source.c').read_bytes(), b'/* Synthetic committed source */\n')
                self.assertIn(role + '_revision=' + revision, (work / 'provenance.txt').read_text())

    def test_snapshot_refuses_uncommitted_and_untracked_inputs(self):
        self.write('source.c', b'/* Synthetic committed source */\n')
        self.commit()
        self.write('not-committed.txt', b'SYNTHETIC untracked input')
        with tempfile.TemporaryDirectory(prefix='snapshot-output-') as temporary:
            self.assertNotEqual(self.stage(temporary).returncode, 0)
            self.assertEqual(list(Path(temporary).iterdir()), [])

    def test_workflow_source_links_and_release_keys_exist(self):
        root = AUDIT.parent.parent
        workflows = sorted((root / ".github/workflows").glob('*.yml'))
        self.assertTrue(workflows, 'Verification workflows must exist')
        source = Path(os.environ["SESHPEEK_SOURCE_DIR"]).resolve()
        for workflow in workflows:
            text = workflow.read_text()
            for prefix, name in re.findall(
                    r"(?:(source|verification)/)?((?:tools|tests)/[A-Za-z0-9_.-]+\.(?:py|sh))", text):
                base = source if prefix == "source" else root
                self.assertTrue((base / name).is_file(), f"{prefix or 'verification'}/{name}")
            for action in re.findall(r"uses: ([^\s]+)", text):
                if action.startswith("./"):
                    self.assertTrue((root / action[2:]).is_file(), action)
                else:
                    self.assertRegex(action, r"^[A-Za-z0-9_-]+/[A-Za-z0-9_-]+@[0-9a-f]{40}$")
            self.assertNotIn("/tmp/opencode", text)

    def test_source_manifest_matches_workflow_pins(self):
        source = Path(os.environ["SESHPEEK_SOURCE_DIR"]).resolve()
        pin = json.loads((source / "verification.json").read_text())
        self.assertEqual(set(pin), {"schema_version", "protocol", "verification_commit"})
        self.assertEqual(pin["schema_version"], 1)
        self.assertEqual(pin["protocol"], 1)
        commit = pin["verification_commit"]
        self.assertRegex(commit, r"^[0-9a-f]{40}$")
        text = (source / ".github/workflows/ci.yml").read_text()
        refs = re.findall(
            r"Captain0hamu/seshpeek/\.github/workflows/[A-Za-z0-9_.-]+@([0-9a-f]{40})", text)
        values = re.findall(r"^\s*verification_sha:\s*([0-9a-f]{40})\s*$", text, re.M)
        self.assertTrue(refs)
        self.assertTrue(values)
        self.assertEqual(set(refs + values), {commit})


if __name__ == "__main__":
    unittest.main()

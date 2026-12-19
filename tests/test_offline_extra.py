"""Synthetic-only offline backend tests; run inside `nix develop`."""
import ctypes
import itertools
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import sqlite3
import struct
import subprocess
import tempfile
import time
import unittest
from source_context import source_root


ROOT = source_root(required=("include/bsess.h", "src/offline.c", "src/offline_sessionstore.c",
                            "src/util.c", "src/cookie.c", "src/cookie_json.c",
                            "src/platform_posix.c", "src/platform_linux.c"))
DRIVER = r"""
#include "bsess.h"
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    bs_error e = {0};
    json_t *result = NULL, *source = NULL;
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "profiles")) result = bs_ff_profiles(&e);
    else if (!strcmp(argv[1], "default")) {
        char *path = bs_ff_default_profile(&e);
        if (path) { result = json_string(path); free(path); }
    } else if (!strcmp(argv[1], "profile")) {
        char *path = bs_ff_profile(argc > 2 ? argv[2] : NULL, &e);
        if (path) { result = json_string(path); free(path); }
    } else if (!strcmp(argv[1], "tabs")) result = bs_ff_tabs(argv[2], &e);
    else if (!strcmp(argv[1], "doctor")) result = bs_ff_doctor(argv[2], &e);
    else if (!strcmp(argv[1], "cookies")) {
        bs_options o = {.all=true, .context=argc > 4 ? argv[4] : NULL};
        json_t *cookies = bs_ff_cookies(argv[2], &o, argv[3], &source, &e);
        if (cookies) result = json_pack("{s:o,s:o}", "cookies", cookies, "source", source);
    }
    if (!result) {
        fprintf(stderr, "offline error %d: %s\n", e.code, e.message);
        return e.code ? e.code : 1;
    }
    json_dumpf(result, stdout, JSON_ENCODE_ANY | JSON_COMPACT);
    json_decref(result);
    return 0;
}
"""


class OfflineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory(prefix="offline-build-")
        cls.driver = Path(cls.build.name) / "driver"
        source = Path(cls.build.name) / "driver.c"
        source.write_text(DRIVER)
        flags = shlex.split(subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "sqlite3", "liblz4", "jansson", "libcurl"],
            text=True))
        extra = shlex.split(os.environ.get("BSESS_TEST_CFLAGS", ""))
        subprocess.run([os.environ.get("CC", "cc"), "-D_GNU_SOURCE", "-std=c17",
                        "-Wall", "-Wextra", "-Wpedantic", "-Wconversion", *extra,
                        "-I" + str(ROOT / "include"), str(source),
                        str(ROOT / "src/offline.c"), str(ROOT / "src/offline_sessionstore.c"),
                        str(ROOT / "src/util.c"),
                        str(ROOT / "src/cookie.c"), str(ROOT / "src/cookie_json.c"),
                        str(ROOT / "src/platform_posix.c"), str(ROOT / "src/platform_linux.c"),
                        "-o", str(cls.driver), *flags], check=True)
        libdir = subprocess.check_output(
            ["pkg-config", "--variable=libdir", "liblz4"], text=True).strip()
        cls.lz4 = ctypes.CDLL(str(Path(libdir) / "liblz4.so"))
        cls.lz4.LZ4_compressBound.argtypes = [ctypes.c_int]
        cls.lz4.LZ4_compressBound.restype = ctypes.c_int
        cls.lz4.LZ4_compress_default.argtypes = [
            ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
        cls.lz4.LZ4_compress_default.restype = ctypes.c_int

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="offline-fixture-")
        self.root = Path(self.tmp.name)
        self.home = self.root / "home"
        self.home.mkdir()
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.profile = self.home / ".mozilla/firefox/synthetic.default"
        self.profile.mkdir(parents=True)
        self.env = {**os.environ, "HOME": str(self.home),
                    "XDG_CONFIG_HOME": str(self.home / ".config"),
                    "XDG_RUNTIME_DIR": str(self.runtime)}

    def tearDown(self):
        self.tmp.cleanup()

    def command(self, *args, code=0):
        result = subprocess.run([str(self.driver), *map(str, args)],
                                env=self.env, capture_output=True, text=True, timeout=20)
        # Never include captured output (which could hold a fixture value) in errors.
        self.assertEqual(result.returncode, code, "unexpected backend status")
        return json.loads(result.stdout) if code == 0 else result

    def registry(self, extra=""):
        (self.profile.parent / "profiles.ini").write_text(
            "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\nDefault=1\n" + extra)

    def session(self, root=None, file="sessionstore-backups/recovery.jsonlz4"):
        if root is None:
            root = {"windows": [{"tabs": [{"index": 1, "userContextId": 4,
                    "entries": [{"url": "https://fixture.test/current", "title": "synthetic"},
                                {"url": "https://fixture.test/forward"}]}]}]}
        raw = json.dumps(root).encode()
        cap = self.lz4.LZ4_compressBound(len(raw))
        output = ctypes.create_string_buffer(cap)
        n = self.lz4.LZ4_compress_default(raw, output, len(raw), cap)
        self.assertGreater(n, 0)
        path = self.profile / file
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_bytes(b"mozLz40\0" + struct.pack("<I", len(raw)) + output.raw[:n])
        return path

    def database(self, optional=True, wal=False):
        db = sqlite3.connect(self.profile / "cookies.sqlite")
        if wal:
            db.execute("PRAGMA journal_mode=WAL")
            db.execute("PRAGMA wal_autocheckpoint=0")
        if optional:
            db.execute("""CREATE TABLE moz_cookies (
                name TEXT, value TEXT, host TEXT, path TEXT, expiry INTEGER,
                isSecure INTEGER, isHttpOnly INTEGER, sameSite INTEGER,
                isSession INTEGER, originAttributes TEXT)""")
        else:
            db.execute("CREATE TABLE moz_cookies (name TEXT, value TEXT, host TEXT, path TEXT)")
        db.commit()
        return db

    def insert(self, db, name, host=".fixture.test", path="/", origin="", expiry=4102444800,
               secure=0, session=0):
        db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?)",
                   (name, "synthetic-value", host, path, expiry, secure, 1, 1, session, origin))

    def assert_clean(self):
        self.assertFalse(list(self.runtime.rglob("offline-*")))

    def test_profile_registry_and_ambiguity(self):
        self.registry()
        profiles = self.command("profiles")
        self.assertEqual(len(profiles), 1)
        self.assertEqual(profiles[0]["id"], "Profile0")
        self.assertEqual(self.command("profile", "synthetic"), str(self.profile))
        self.assertEqual(self.command("profile", "Profile0"), str(self.profile))
        self.assertEqual(self.command("profile"), str(self.profile))
        other = self.profile.parent / "other"
        other.mkdir()
        self.registry("[Profile1]\nName=other\nIsRelative=1\nPath=other\n")
        self.command("profile", code=2)
        self.assertEqual(self.command("profile", other), str(other))

    def test_profile_aliases_retain_selectable_ids(self):
        self.registry("[Profile1]\nName=alias\nIsRelative=1\nPath=synthetic.default\n")
        self.assertEqual(self.command("profile"), str(self.profile))
        self.assertEqual(self.command("profile", "Profile1"), str(self.profile))
        self.assertEqual(self.command("profile", "alias"), str(self.profile))

    def test_install_section_selects_firefox_default(self):
        other = self.profile.parent / "other"
        other.mkdir()
        (self.profile.parent / "profiles.ini").write_text(
            "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
            "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n"
            "[Install4F96D1932A9F858E]\nDefault=synthetic.default\nLocked=1\n")
        profiles = {p["name"]: p["default"] for p in self.command("profiles")}
        self.assertEqual(profiles, {"synthetic": True, "other": False})
        self.assertEqual(self.command("default"), str(self.profile))

    def test_matching_alias_order_preserves_selection_and_listing(self):
        # A nonmatching alias of the same path must not hide a later match.
        records = [("Profile7", "unrelated"), ("Profile2", "selected"),
                   ("Profile9", "selected")]
        registry = self.profile.parent / "profiles.ini"
        for order in itertools.permutations(records):
            with self.subTest(order=order):
                registry.write_text("".join(
                    f"[{id}]\nName={name}\nIsRelative=1\nPath=synthetic.default\n"
                    for id, name in order))
                profiles = self.command("profiles")
                self.assertEqual([(p["id"], p["name"]) for p in profiles], list(order))
                self.assertEqual([p["path"] for p in profiles], [str(self.profile)] * 3)
                for selection in ("selected", "Profile2", "", str(self.profile)):
                    self.assertEqual(self.command("profile", selection), str(self.profile))
                self.assertEqual(self.command("profile"), str(self.profile))

    def test_duplicate_name_counts_distinct_matching_paths(self):
        other = self.profile.parent / "other"
        other.mkdir()
        self.registry("[Profile1]\nName=selected\nIsRelative=1\nPath=synthetic.default\n"
                      "[Profile2]\nName=selected\nIsRelative=1\nPath=other\n"
                      "[Profile3]\nName=selected\nIsRelative=1\nPath=other\n")
        for selection in ("selected", ""):
            error = self.command("profile", selection, code=2)
            self.assertEqual(error.stderr,
                "offline error 2: Firefox profile selection is ambiguous; run profiles, "
                "then use --profile ID or session --pick\n")
        self.assertEqual(self.command("profile", "Profile1"), str(self.profile))
        self.assertEqual(self.command("profile", "Profile2"), str(other))

    def test_default_counts_only_default_marked_aliases(self):
        other = self.profile.parent / "other"
        other.mkdir()
        registry = self.profile.parent / "profiles.ini"
        for flags in ((False, True, False), (True, False, False), (True, True, False),
                      (False, True, True)):
            with self.subTest(defaults=flags):
                registry.write_text("".join(
                    f"[Profile{i}]\nName=alias{i}\nIsRelative=1\nPath={path}\n"
                    f"Default={int(default)}\n"
                    for i, (path, default) in enumerate(zip(
                        ("synthetic.default", "synthetic.default", "other"), flags))))
                self.assertEqual([p["default"] for p in self.command("profiles")], list(flags))
                if flags[2]:
                    error = self.command("default", code=2)
                    self.assertEqual(error.stderr,
                        "offline error 2: Multiple default profiles; run profiles and use "
                        "--profile ID or session --pick\n")
                else:
                    self.assertEqual(self.command("default"), str(self.profile))
                # Legacy unspecified selection deliberately ignores default preference.
                self.command("profile", code=2)

    def test_profile_directory_bypass_and_errors_precede_registry_discovery(self):
        registry = self.profile.parent / "profiles.ini"
        registry.write_text("x" * 8192 + "\n")
        self.assertEqual(self.command("profile", self.profile / ".." / self.profile.name),
                         str(self.profile))
        for command in (("profiles",), ("default",), ("profile", "missing")):
            error = self.command(*command, code=3)
            self.assertEqual(error.stderr, "offline error 3: Invalid Firefox profile registry\n")
        missing = self.command("profile", self.profile / "missing", code=3)
        self.assertIn("Cannot access profile directory", missing.stderr)
        self.assertNotIn("registry", missing.stderr)
        regular = self.profile / "not-directory"
        regular.write_text("synthetic")
        error = self.command("profile", regular, code=7)
        self.assertIn("Cannot access profile directory", error.stderr)
        self.assertNotIn("registry", error.stderr)
        self.registry()
        error = self.command("profile", "missing", code=3)
        self.assertEqual(error.stderr,
            "offline error 3: No matching Firefox profile; use --profile with the Root "
            "Directory from Firefox about:profiles\n")

    def test_install_defaults_count_distinct_paths_not_profile_aliases(self):
        other = self.profile.parent / "other"
        other.mkdir()
        registry = self.profile.parent / "profiles.ini"
        registry.write_text(
            "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
            "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n"
            "[Profile2]\nName=alias\nIsRelative=1\nPath=synthetic.default\n"
            "[InstallA]\nDefault=synthetic.default\nLocked=1\n")
        self.assertEqual(self.command("default"), str(self.profile))
        self.assertEqual(self.command("profile", "Profile2"), str(self.profile))
        with registry.open("a") as f:
            f.write("[InstallB]\nDefault=other\nLocked=1\n")
        self.command("default", code=2)

    def test_install_absolute_path_order_and_unmatched_legacy_fallback(self):
        other = self.profile.parent / "other"
        other.mkdir()
        profiles = (
            "[Profile0]\nName=synthetic\nIsRelative=1\nPath=synthetic.default\n"
            "[Profile1]\nName=other\nIsRelative=1\nPath=other\nDefault=1\n")
        registry = self.profile.parent / "profiles.ini"
        install = f"[InstallA]\nDefault={self.profile}\nLocked=1\n"
        for content in (install + profiles, profiles + install):
            registry.write_text(content)
            self.assertEqual(self.command("default"), str(self.profile))
        registry.write_text(profiles + "[InstallA]\nDefault=missing\nLocked=1\n")
        self.assertEqual(self.command("default"), str(other))

    def test_tabs_history_index_and_generation(self):
        path = self.session()
        first = self.command("tabs", self.profile)
        again = self.command("tabs", self.profile)
        self.assertEqual(first, again)
        self.assertEqual(first[0]["url"], "https://fixture.test/current")
        self.assertEqual(first[0]["context"], "4")
        self.assertEqual(first[0]["id"], first[0]["generation"] + ":1:1")
        before = path.stat()
        os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns + 1000000))
        self.assertNotEqual(first[0]["id"], self.command("tabs", self.profile)[0]["id"])

    def test_session_fallback_and_bounds(self):
        backup = self.session(file="sessionstore-backups/previous.jsonlz4")
        primary = self.profile / "sessionstore-backups/recovery.jsonlz4"
        primary.write_bytes(b"mozLz40\0" + struct.pack("<I", 0xffffffff) + b"x")
        self.assertEqual(len(self.command("tabs", self.profile)), 1)
        backup.unlink()
        self.command("tabs", self.profile, code=3)
        self.session({"windows": [{"tabs": [{"index": 3, "entries": [
            {"url": "https://fixture.test/"}]}]}]})
        self.command("tabs", self.profile, code=3)

    def test_snapshot_missing_diagnostic_does_not_mask_corruption_or_permissions(self):
        missing = self.command("tabs", self.profile, code=3)
        self.assertIn("no saved session snapshot", missing.stderr)
        primary = self.profile / "sessionstore-backups/recovery.jsonlz4"
        primary.parent.mkdir()
        primary.write_bytes(b"synthetic-corrupt-header")
        broken = self.command("tabs", self.profile, code=3)
        self.assertIn("Invalid Mozilla LZ4 session header", broken.stderr)
        self.assertNotIn("no saved session snapshot", broken.stderr)
        if os.geteuid() != 0:
            primary.chmod(0)
            try:
                denied = self.command("tabs", self.profile, code=5)
                self.assertNotIn("no saved session snapshot", denied.stderr)
            finally:
                primary.chmod(0o600)

    def test_all_saved_snapshot_fallback_locations(self):
        files = ("sessionstore-backups/recovery.jsonlz4", "sessionstore.jsonlz4",
                 "sessionstore-backups/recovery.baklz4",
                 "sessionstore-backups/previous.jsonlz4", "sessionstore.js")
        for filename in files:
            with self.subTest(filename=filename):
                if filename == "sessionstore.js":
                    path = self.profile / filename
                    path.write_text(json.dumps({"windows": []}))
                    self.assertEqual(self.command("tabs", self.profile), [])
                else:
                    path = self.session(file=filename)
                    self.assertEqual(len(self.command("tabs", self.profile)), 1)
                path.unlink()

    def test_scoped_cookies_context_path_and_metadata(self):
        db = self.database()
        self.insert(db, "in_scope")
        self.insert(db, "host_only", host="fixture.test")
        self.insert(db, "other_site", host=".other.test")
        self.insert(db, "wrong_path", path="/unrelated")
        self.insert(db, "boundary_path", path="/app")
        self.insert(db, "container_three", origin="^userContextId=3")
        self.insert(db, "future_container", origin="^userContextId=3&futureIsolation=x")
        self.insert(db, "expired", expiry=1)
        self.insert(db, "secure", secure=1)
        self.insert(db, "session", expiry=0, session=1)
        self.insert(db, "partitioned", origin="^userContextId=3&partitionKey=%28https%2Cfixture.test%29")
        db.commit()
        before = (self.profile / "cookies.sqlite").read_bytes()
        db.close()
        result = self.command("cookies", self.profile, "https://fixture.test/application")
        names = {c["name"] for c in result["cookies"]}
        self.assertEqual(names, {"in_scope", "host_only", "secure", "session"})
        self.assertEqual(result["source"]["access_path"], "direct")
        self.assertTrue(result["source"]["persisted_only"])
        self.assertEqual(before, (self.profile / "cookies.sqlite").read_bytes())
        container = self.command("cookies", self.profile, "https://fixture.test/app/page", "3")
        self.assertEqual({c["name"] for c in container["cookies"]},
                         {"container_three", "future_container", "partitioned"})
        partitioned = next(c for c in container["cookies"] if c["name"] == "partitioned")
        self.assertEqual(partitioned["context"], "3")
        self.assertEqual(partitioned["partition"], "(https,fixture.test)")
        self.assertEqual(partitioned["applicability"], "unknown")
        self.assertEqual(partitioned["origin_attributes"],
                         "^userContextId=3&partitionKey=%28https%2Cfixture.test%29")
        future = next(c for c in container["cookies"] if c["name"] == "future_container")
        self.assertIsNone(future["partition"])
        self.command("cookies", self.profile, "https://fixture.test/", "not-numeric", code=2)
        self.assert_clean()

    def test_optional_fields_unknown_and_missing_required(self):
        db = self.database(optional=False)
        db.execute("INSERT INTO moz_cookies VALUES ('minimal','synthetic-value','.fixture.test','/')")
        db.commit()
        db.close()
        result = self.command("cookies", self.profile, "https://fixture.test/")
        self.assertEqual(len(result["cookies"]), 1)
        cookie = result["cookies"][0]
        for key in ("expires", "secure", "http_only", "same_site", "session_only",
                    "context", "origin_attributes", "partition"):
            self.assertIsNone(cookie[key])
        db = sqlite3.connect(self.profile / "cookies.sqlite")
        db.execute("ALTER TABLE moz_cookies RENAME COLUMN host TO not_host")
        db.commit()
        db.close()
        self.command("cookies", self.profile, "https://fixture.test/", code=4)

    def test_origin_attributes_preserve_known_context_and_unknown_isolation(self):
        cases = [
            ("encoded", "^userContextId=%30%33&partitionKey=%28https%2Ctop.test%29",
             "03", "(https,top.test)"),
            ("duplicate_context", "^userContextId=3&userContextId=4", None, ""),
            ("bad_context", "^userContextId=%78", None, ""),
            ("nul_context", "^userContextId=3%00", None, None),
            ("duplicate_partition", "^userContextId=3&partitionKey=a&partitionKey=b", "3", None),
            ("bad_partition", "^userContextId=3&partitionKey=%zz", "3", None),
            ("nul_partition", "^userContextId=3&partitionKey=top%00hidden", "3", None),
            ("future", "^userContextId=3&futureIsolation=opaque", "3", None),
            ("first_party", "^userContextId=3&firstPartyDomain=top.test", "3", None),
            ("private", "^userContextId=3&privateBrowsingId=1", "3", None),
            ("mobile", "^userContextId=3&geckoViewSessionContextId=opaque", "3", None),
            ("known_empty", "^userContextId=3&privateBrowsingId=0&firstPartyDomain="
             "&geckoViewSessionContextId=", "3", ""),
            ("missing_equals", "^userContextId=3&broken", None, None),
            ("missing_prefix", "not-origin-attributes", None, None),
        ]
        db = self.database()
        for name, origin, _, _ in cases:
            self.insert(db, name, origin=origin)
        db.commit()
        db.close()
        cookies = {c["name"]: c for c in self.command(
            "cookies", self.profile, "https://fixture.test/", "3")["cookies"]}
        self.assertEqual(set(cookies), {case[0] for case in cases})
        for name, origin, context, partition in cases:
            with self.subTest(case=name):
                cookie = cookies[name]
                self.assertEqual(cookie["origin_attributes"], origin)
                self.assertEqual(cookie["context"], context)
                self.assertEqual(cookie["partition"], partition)
                self.assertEqual(cookie["applicability"], "unknown")

    def test_sqlite_partition_overrides_origin_without_losing_context(self):
        db = self.database()
        db.execute("ALTER TABLE moz_cookies ADD COLUMN partitionKey TEXT")
        origins = ["^userContextId=3&partitionKey=origin",
                   "^userContextId=3&futureIsolation=opaque"]
        for index, origin in enumerate(origins):
            db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                       (str(index), "synthetic-value", "fixture.test", "/", 4102444800,
                        0, 1, 2, 0, origin, "sqlite-partition"))
        db.commit()
        db.close()
        cookies = self.command("cookies", self.profile, "https://fixture.test/", "3")["cookies"]
        self.assertEqual(len(cookies), 2)
        for cookie, origin in zip(cookies, origins):
            self.assertEqual(cookie["partition"], "sqlite-partition")
            self.assertEqual(cookie["context"], "3")
            self.assertEqual(cookie["origin_attributes"], origin)
            self.assertTrue(cookie["host_only"])
            self.assertEqual(cookie["host_only_basis"], "Firefox leading-dot storage convention")
            self.assertEqual(cookie["same_site"], "strict")

    def test_exclusive_lock_private_copy(self):
        db = self.database()
        self.insert(db, "locked")
        db.commit()
        before = (self.profile / "cookies.sqlite").read_bytes()
        db.execute("BEGIN EXCLUSIVE")
        try:
            result = self.command("cookies", self.profile, "https://fixture.test/")
            self.assertEqual(len(result["cookies"]), 1)
            self.assertEqual(result["source"]["access_path"], "private-copy")
            self.assertEqual(before, (self.profile / "cookies.sqlite").read_bytes())
            self.assert_clean()
        finally:
            db.rollback()
            db.close()

    def test_wal_and_private_copy_without_shm(self):
        db = self.database(wal=True)
        self.insert(db, "wal")
        db.commit()
        before = (self.profile / "cookies.sqlite").read_bytes()
        before_wal = (self.profile / "cookies.sqlite-wal").read_bytes()
        result = self.command("cookies", self.profile, "https://fixture.test/")
        self.assertEqual(len(result["cookies"]), 1)
        self.assertEqual(result["source"]["access_path"], "direct")
        copied = self.root / "copied-profile"
        copied.mkdir()
        shutil.copyfile(self.profile / "cookies.sqlite", copied / "cookies.sqlite")
        shutil.copyfile(self.profile / "cookies.sqlite-wal", copied / "cookies.sqlite-wal")
        result = self.command("cookies", copied, "https://fixture.test/")
        self.assertEqual(len(result["cookies"]), 1)
        self.assertEqual(result["source"]["access_path"], "private-copy")
        self.assertFalse((copied / "cookies.sqlite-shm").exists())
        doctor = self.command("doctor", copied)
        self.assertEqual(doctor["cookies"]["access_path"], "private-copy-required")
        self.assertIsNone(doctor["cookies"]["schema_supported"])
        self.assertFalse((copied / "cookies.sqlite-shm").exists())
        self.assertEqual(before, (self.profile / "cookies.sqlite").read_bytes())
        self.assertEqual(before_wal, (self.profile / "cookies.sqlite-wal").read_bytes())
        self.assert_clean()
        db.close()

    def test_private_copy_permissions_and_signal_cleanup(self):
        db = self.database()
        self.insert(db, "signal_fixture")
        # A bounded synthetic payload makes the copy observable without sleeps
        # in production code or touching an actual browser profile.
        db.execute("CREATE TABLE synthetic_padding (data BLOB)")
        db.execute("INSERT INTO synthetic_padding VALUES (zeroblob(?))", (48 * 1024 * 1024,))
        db.commit()
        db.execute("BEGIN EXCLUSIVE")
        process = subprocess.Popen([str(self.driver), "cookies", str(self.profile),
                                    "https://fixture.test/"], env=self.env,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic() + 10
            directory = None
            while time.monotonic() < deadline:
                directories = list(self.runtime.rglob("offline-*"))
                if directories:
                    directory = directories[0]
                    break
                if process.poll() is not None:
                    break
                time.sleep(0.0005)
            self.assertIsNotNone(directory, "private copy did not become observable")
            self.assertEqual(directory.stat().st_mode & 0o777, 0o700)
            for child in directory.iterdir():
                self.assertEqual(child.stat().st_mode & 0o777, 0o600)
            process.send_signal(signal.SIGTERM)
            process.communicate(timeout=20)
            self.assertEqual(process.returncode, -signal.SIGTERM)
            self.assert_clean()
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()
            db.rollback()
            db.close()

    def test_refuse_nonempty_journal_and_symlink(self):
        db = self.database()
        db.close()
        journal = self.profile / "cookies.sqlite-journal"
        journal.write_bytes(b"synthetic-hot-journal")
        self.command("cookies", self.profile, "https://fixture.test/", code=6)
        journal.unlink()
        database = self.profile / "cookies.sqlite"
        moved = self.profile / "saved.sqlite"
        database.rename(moved)
        database.symlink_to(moved)
        self.command("cookies", self.profile, "https://fixture.test/", code=3)
        self.assert_clean()

    def test_doctor_reports_schema_without_values_or_urls(self):
        db = self.database()
        self.insert(db, "synthetic_cookie")
        db.commit()
        db.close()
        self.session()
        result = self.command("doctor", self.profile)
        encoded = json.dumps(result)
        self.assertNotIn("synthetic-value", encoded)
        self.assertNotIn("https://fixture.test", encoded)
        self.assertTrue(result["cookies"]["schema_supported"])
        self.assertEqual(result["saved_tab_count"], 1)


if __name__ == "__main__":
    unittest.main()

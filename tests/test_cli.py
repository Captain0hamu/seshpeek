#!/usr/bin/env python3
"""Synthetic-only CLI integration tests; no installed browser profile is read."""
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest

# Preserve the invoked installation's bin directory: installed entrypoints may
# be symlinks into a versioned payload that has no sibling seshui alias.
BINARY = str(Path(sys.argv.pop(1)).absolute())


def mozlz4(value):
    raw = json.dumps(value).encode()
    n = len(raw)
    extension = bytearray()
    if n >= 15:
        remaining = n - 15
        while remaining >= 255:
            extension.append(255)
            remaining -= 255
        extension.append(remaining)
    return b"mozLz40\0" + struct.pack("<I", n) + bytes([min(n, 15) << 4]) + extension + raw


def fixture(profile, optional=True):
    profile.mkdir(exist_ok=True)
    backup = profile / "sessionstore-backups"
    backup.mkdir()
    session = {"windows": [{"tabs": [{
        "entries": [
            {"url": "https://example.test/old", "title": "Old"},
            {"url": "https://example.test/app/page?private=TEST-QUERY", "title": "Fixture\x1b[2J"},
        ], "index": 2, "userContextId": 0,
    }]}]}
    (backup / "recovery.jsonlz4").write_bytes(mozlz4(session))
    db = sqlite3.connect(profile / "cookies.sqlite")
    extras = (", sameSite INTEGER, isPartitionedAttributeSet INTEGER, creationTime INTEGER, "
              "lastAccessed INTEGER, isSession INTEGER") if optional else ""
    db.execute("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,"
               "expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT" + extras + ")")
    now = int(time.time())
    rows = [
        (".example.test", "/", "sessionid", "TEST-SESSION-ONLY", now + 3600, 1, 1, ""),
        ("example.test", "/", "csrftoken", "TEST-CSRF-ONLY", now + 3600, 1, 0, ""),
        ("example.test", "/app", "auth_token", "TEST-AUTH-ONLY", now + 3600, 1, 1, ""),
        ("example.test", "/", "theme", "TEST-PREFERENCE", now + 3600, 0, 0, ""),
        ("other.test", "/", "sid", "TEST-OTHER-SITE", now + 3600, 0, 0, ""),
        ("example.test", "/apple", "sid", "TEST-WRONG-PATH", now + 3600, 0, 0, ""),
        ("example.test", "/", "expired", "TEST-EXPIRED", now - 3600, 0, 0, ""),
        ("example.test", "/", "sid", "TEST-OTHER-CONTAINER", now + 3600, 0, 0, "^userContextId=2"),
    ]
    for index, row in enumerate(rows):
        if optional:
            stamp = (now + index) * 1_000_000
            data = row + (0, 0, stamp, stamp, 0)
        else:
            data = row
        db.execute("INSERT INTO moz_cookies VALUES (" + ",".join("?" for _ in data) + ")", data)
    db.commit()
    return db


class CLI(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="bsess-tests-")
        self.root = Path(self.tmp.name)
        self.profile = self.root / "profile"
        self.db = fixture(self.profile)
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("BSESS_", "SESHPEEK_"))}
        self.env.update(HOME=str(self.root), TMPDIR=str(self.root),
                        XDG_CONFIG_HOME=str(self.root / "config"),
                        XDG_DATA_HOME=str(self.root / "data"), XDG_CACHE_HOME=str(self.root / "cache"))
        self.env["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=" + str(self.root / "missing-session-bus")
        self.env.pop("XDG_RUNTIME_DIR", None)

    def tearDown(self):
        self.db.close()
        self.tmp.cleanup()

    def run_cli(self, *args, code=0):
        result = subprocess.run([BINARY, *args], env=self.env,
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, code, (args, result.stderr))
        self.assertNotIn("TEST-SESSION-ONLY", result.stderr)
        self.assertNotIn("TEST-AUTH-ONLY", result.stderr)
        return result

    def extract(self, *args):
        return self.run_cli("-b", "firefox", "--profile", str(self.profile),
                            "--url", "https://example.test/app/page",
                            *(() if "--format" in args else ("--format", "json")), *args)

    def test_usage_and_mutually_exclusive(self):
        self.assertIn("Usage:", self.run_cli().stdout)
        self.run_cli("-a", code=2)
        self.run_cli("-b", "firefox", "-af", "--url", "https://example.test", code=2)
        self.run_cli("-b", "firefox", "--url", "https://example.test", code=2)
        self.run_cli("-b", "invalid", code=2)
        self.run_cli("--not-an-option", code=2)
        self.run_cli("--timeout-ms", "-1", code=2)
        self.run_cli("-b", "firefox", "-f", "--url", "file:///etc/passwd", code=2)
        self.run_cli("-b", "firefox", "-f", "--url", "https://user:pass@example.test", code=2)
        self.run_cli("-b", "firefox", "-f", "--url", "https://:TEST-PASSWORD@example.test", code=2)
        self.run_cli("-b", "firefox", "-f", "--url", "https://@example.test", code=2)
        self.run_cli("--", "-af", code=2)

    def insert_cookie(self, name, value, host="example.test", path="/", expiry=None,
                      secure=0, http_only=0, origin="", same_site=0, partitioned=0,
                      created=None, accessed=None, session=0):
        now = int(time.time())
        if expiry is None:
            expiry = now + 3600
        if created is None:
            created = now * 1_000_000 + 900_000_000
        if accessed is None:
            accessed = created
        self.db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
                        (host, path, name, value, expiry, secure, http_only, origin,
                         same_site, partitioned, created, accessed, session))
        self.db.commit()

    def test_rfc6265_scope_expiry_and_include_expired(self):
        self.insert_cookie("hostonly", "TEST-HOST-ONLY", secure=0)
        self.insert_cookie("domaincookie", "TEST-DOMAIN-ONLY", host=".example.test", secure=0)
        self.insert_cookie("secureonly", "TEST-SECURE-ONLY", secure=1)
        self.insert_cookie("pathcookie", "TEST-PATH-ONLY", path="/app", secure=0)
        self.insert_cookie("sessiononly", "TEST-SESSION-COOKIE", expiry=0, session=1)
        self.insert_cookie("iphost", "TEST-IP-HOST", host="127.0.0.1", secure=0)
        self.insert_cookie("ipdomain", "TEST-IP-DOMAIN", host=".0.0.1", secure=0)

        def names(url, *extra):
            report = json.loads(self.run_cli(
                "-b", "firefox", "--profile", str(self.profile), "--url", url,
                "-ac", "--format", "json", *extra).stdout)
            return report, {c["name"] for c in report["cookies"]}

        report, found = names("https://sub.example.test/")
        self.assertEqual(found, {"sessionid", "domaincookie"})
        report, found = names("http://example.test/app/page")
        self.assertEqual(found, {"theme", "hostonly", "pathcookie", "domaincookie",
                                 "sessiononly"})
        report, found = names("https://example.test/apple")
        self.assertNotIn("auth_token", found)
        self.assertNotIn("pathcookie", found)
        self.assertIn("sessionid", found)
        report, found = names("https://example.test/app/page")
        self.assertNotIn("expired", found)
        session = next(c for c in report["cookies"] if c["name"] == "sessiononly")
        self.assertTrue(session["session_only"])
        self.assertIsNone(session["expires"])
        self.assertIsInstance(session["creation_utc"], float)
        self.assertIsInstance(session["last_accessed"], float)
        report, found = names("https://example.test/app/page", "--include-expired")
        self.assertIn("expired", found)
        expired = next(c for c in report["cookies"] if c["name"] == "expired")
        self.assertFalse(expired["session_only"])
        self.assertIsInstance(expired["expires"], (int, float))
        self.assertLess(expired["expires"], time.time())
        session = next(c for c in report["cookies"] if c["name"] == "sessiononly")
        self.assertTrue(session["session_only"])
        self.assertIsNone(session["expires"])
        _, found = names("http://127.0.0.1/")
        self.assertEqual(found, {"iphost"})

    def test_duplicate_scope_keeps_newest_and_warns(self):
        now = int(time.time())
        self.insert_cookie("theme", "TEST-NEWER-THEME", created=(now + 100) * 1_000_000,
                           accessed=(now + 10) * 1_000_000)
        self.insert_cookie("theme", "TEST-NEWEST-THEME", created=(now + 100) * 1_000_000,
                           accessed=(now + 20) * 1_000_000)
        self.insert_cookie("theme", "TEST-PATH-THEME", path="/app",
                           created=(now + 50) * 1_000_000)
        result = self.extract("-ac")
        report = json.loads(result.stdout)
        themes = [c for c in report["cookies"] if c["name"] == "theme"]
        self.assertEqual({(c["path"], c["value"]) for c in themes},
                         {("/", "TEST-NEWEST-THEME"), ("/app", "TEST-PATH-THEME")})
        self.assertEqual(report["count"], 5)
        self.assertIn("warning: duplicate cookie scope", result.stderr)
        self.assertIn("name=theme", result.stderr)
        self.assertIn("path=/", result.stderr)
        for secret in ("TEST-PREFERENCE", "TEST-NEWER-THEME", "TEST-NEWEST-THEME",
                       "TEST-PATH-THEME"):
            self.assertNotIn(secret, result.stderr)

    def test_cookie_exports(self):
        self.insert_cookie("sessiononly", "TEST-SESSION-COOKIE", expiry=0, session=1)
        report = json.loads(self.extract("-ac").stdout)
        cookies = {c["name"]: c for c in report["cookies"]}
        order = [c["name"] for c in report["cookies"]]
        self.assertEqual(order, ["auth_token", "sessionid", "csrftoken", "theme", "sessiononly"])
        url = "https://example.test/app/page"

        netscape = self.extract("-ac", "--format", "netscape").stdout
        lines = [line for line in netscape.splitlines() if line and not line.startswith("# ")]
        self.assertTrue(netscape.startswith("# Netscape HTTP Cookie File\n"))
        rows = [line.split("\t") for line in lines]
        self.assertEqual([r[5] for r in rows], order)
        by_name = {r[5]: r for r in rows}
        self.assertEqual(by_name["sessionid"][0], "#HttpOnly_.example.test")
        self.assertEqual(by_name["sessionid"][1], "TRUE")
        self.assertEqual(by_name["sessionid"][3], "TRUE")
        self.assertEqual(by_name["sessionid"][4], str(int(cookies["sessionid"]["expires"])))
        self.assertEqual(by_name["csrftoken"][0], "example.test")
        self.assertEqual(by_name["csrftoken"][1], "FALSE")
        self.assertEqual(by_name["auth_token"][0], "#HttpOnly_example.test")
        self.assertEqual(by_name["auth_token"][1], "FALSE")
        self.assertEqual(by_name["auth_token"][2], "/app")
        self.assertEqual(by_name["sessiononly"][4], "0")
        self.assertEqual(by_name["sessiononly"][6], "TEST-SESSION-COOKIE")
        self.assertEqual(sum(1 for r in rows if r[0].startswith("#HttpOnly_")), 2)

        curl = self.extract("-ac", "--format", "curl").stdout
        tokens = shlex.split(curl)
        self.assertEqual(tokens[:2], ["curl", "-b"])
        self.assertEqual(tokens[3], url)
        header_parts = tokens[2].split("; ")
        self.assertEqual([p.split("=", 1)[0] for p in header_parts], order)
        self.assertEqual(dict(p.split("=", 1) for p in header_parts)["theme"],
                         "TEST-PREFERENCE")

        har = json.loads(self.extract("-ac", "--format", "har").stdout)
        self.assertEqual(har["log"]["version"], "1.2")
        self.assertIsInstance(har["log"]["creator"]["name"], str)
        self.assertTrue(har["log"]["creator"]["name"])
        self.assertEqual(har["log"]["creator"]["version"], report["tool_version"])
        self.assertEqual(len(har["log"]["entries"]), 1)
        entry = har["log"]["entries"][0]
        self.assertRegex(entry["startedDateTime"],
                         r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.000Z$")
        self.assertEqual(entry["time"], 0)
        self.assertEqual(entry["request"]["url"], url)
        self.assertEqual([c["name"] for c in entry["request"]["cookies"]], order)
        har_cookies = {c["name"]: c for c in entry["request"]["cookies"]}
        self.assertEqual(har_cookies["sessionid"]["domain"], ".example.test")
        self.assertTrue(har_cookies["sessionid"]["httpOnly"])
        self.assertTrue(har_cookies["sessionid"]["secure"])
        self.assertRegex(har_cookies["sessionid"]["expires"],
                         r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.000Z$")
        self.assertNotIn("expires", har_cookies["sessiononly"])
        headers = {h["name"]: h["value"] for h in entry["request"]["headers"]}
        self.assertEqual(headers["Cookie"], tokens[2])

        burp = json.loads(self.extract("-ac", "--format", "burp-json").stdout)
        self.assertIsInstance(burp, list)
        burp_by_name = {c["name"]: c for c in burp}
        self.assertFalse(burp_by_name["sessionid"]["hostOnly"])
        self.assertTrue(burp_by_name["sessionid"]["httpOnly"])
        self.assertTrue(burp_by_name["sessionid"]["secure"])
        self.assertTrue(burp_by_name["theme"]["hostOnly"])
        self.assertFalse(burp_by_name["theme"]["session"])
        self.assertIsInstance(burp_by_name["theme"]["expires"], (int, float))
        self.assertTrue(burp_by_name["sessiononly"]["session"])
        self.assertIsNone(burp_by_name["sessiononly"]["expires"])
        self.assertIsNone(burp_by_name["sessiononly"]["expirationDate"])
        for key in ("name", "value", "domain", "path", "secure", "httpOnly", "hostOnly",
                    "session", "expirationDate", "expires"):
            self.assertIn(key, burp_by_name["theme"])

        env = self.extract("-ac", "--format", "env").stdout
        env_lines = env.splitlines()
        self.assertEqual(len(env_lines), 5)
        self.assertEqual(dict(line.split("=", 1) for line in env_lines)["theme"],
                         "'TEST-PREFERENCE'")

        for fmt in ("netscape", "curl", "har", "burp-json", "env"):
            with self.subTest(format=fmt):
                redacted = self.extract("-ac", "--redact", "--format", fmt).stdout
                for secret in ("TEST-SESSION-ONLY", "TEST-CSRF-ONLY", "TEST-AUTH-ONLY",
                               "TEST-PREFERENCE", "TEST-SESSION-COOKIE"):
                    self.assertNotIn(secret, redacted)
                self.assertIn("[redacted]", redacted)

        self.insert_cookie("bad-name", "TEST-BAD-NAME")
        invalid = self.run_cli("-b", "firefox", "--profile", str(self.profile),
                               "--url", url, "-ac", "--format", "env", code=3)
        self.assertEqual(invalid.stdout, "")
        self.assertIn("environment variable", invalid.stderr)

    def test_all_cookie_scope(self):
        report = json.loads(self.extract("-ac").stdout)
        self.assertEqual({c["name"] for c in report["cookies"]}, {"sessionid", "csrftoken", "auth_token", "theme"})
        self.assertEqual(report["count"], 4)
        self.assertNotIn("sessions", report)
        self.assertIn("timings_ms", report)
        for cookie in report["cookies"]:
            self.assertEqual(cookie["applicability"], "unknown")
            for key in ("host_only", "expires", "secure", "http_only", "same_site", "session_only", "partition"):
                self.assertIn(key, cookie)

    def test_fetch_candidates_and_session_default(self):
        report = json.loads(self.extract("-f").stdout)
        self.assertNotIn("cookies", report)
        self.assertEqual(report["count"], 3)
        self.assertTrue(report["sessions"])
        self.assertNotIn("TEST-PREFERENCE", json.dumps(report))
        self.assertIn("TEST-SESSION-ONLY", json.dumps(report))
        both = json.loads(self.extract("-acs").stdout)
        self.assertIn("cookies", both)
        self.assertIn("sessions", both)

    def test_embedded_default_rules_and_explicit_overrides(self):
        relocated = self.root / "relocated"
        (relocated / "bin").mkdir(parents=True)
        (relocated / "share" / "bsess").mkdir(parents=True)
        executable = relocated / "bin" / "bsess"
        shutil.copy2(BINARY, executable)
        # A neighboring data file must not silently replace built-in defaults.
        adjacent = relocated / "share" / "bsess" / "auth-patterns.json"
        adjacent.write_text("not valid JSON")
        command = [str(executable), "session", "--profile", str(self.profile),
                   "https://example.test/app/page", "--json"]
        result = subprocess.run(command, cwd=relocated, env=self.env,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["count"], 3)
        override = self.root / "patterns.json"
        override.write_text(json.dumps({"schema_version": 1, "generic": {}, "frameworks": []}))
        report = self.run_cli("session", "--profile", str(self.profile),
            "https://example.test/app/page", "--json", "--patterns", str(override))
        self.assertEqual(json.loads(report.stdout)["count"], 0)
        env = dict(self.env, BSESS_PATTERNS=str(override))
        result = subprocess.run(command, cwd=relocated, env=env,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["count"], 0)
        for path in (adjacent, self.root / "missing-patterns.json"):
            self.run_cli("session", "--profile", str(self.profile),
                "https://example.test/app/page", "--patterns", str(path), code=3)

    def test_redaction_and_empty(self):
        text = self.extract("-acs", "--redact").stdout
        for marker in ("TEST-SESSION-ONLY", "TEST-CSRF-ONLY", str(self.profile), "/app/page"):
            self.assertNotIn(marker, text)
        report = json.loads(self.run_cli("-b", "firefox", "--profile", str(self.profile),
            "--url", "https://not-present.invalid/", "-ac", "--format", "json").stdout)
        self.assertEqual(report["count"], 0)

    def test_tabs_generation_and_url_guard(self):
        tabs = json.loads(self.run_cli("tabs", "-b", "firefox", "--profile", str(self.profile),
                                      "--format", "json").stdout)
        self.assertEqual(len(tabs), 1)
        tab = tabs[0]
        self.assertIn("/app/page", tab["url"])
        self.assertNotEqual(tab["id"], "1:1")
        args = ["-b", "firefox", "--profile", str(self.profile), "--tab", tab["id"], "-cf", "--format", "json"]
        self.assertEqual(json.loads(self.run_cli(*args).stdout)["count"], 3)
        self.run_cli(*args, "--url", "https://example.test/wrong", code=3)
        path = self.profile / "sessionstore-backups/recovery.jsonlz4"
        content = path.read_bytes()
        path.write_bytes(content)
        self.run_cli(*args, code=3)

    def test_missing_schema_and_unknown_optional(self):
        profile = self.root / "minimal"
        db = fixture(profile, optional=False)
        db.close()
        report = json.loads(self.run_cli("-b", "firefox", "--profile", str(profile),
            "--url", "https://example.test/", "-ac", "--format", "json").stdout)
        self.assertTrue(all(c["same_site"] is None for c in report["cookies"]))
        self.db.execute("ALTER TABLE moz_cookies RENAME TO obsolete")
        self.db.commit()
        self.run_cli("-b", "firefox", "--profile", str(self.profile),
                     "--url", "https://example.test/", "-ac", code=3)

    def test_offline_formal_id_requires_exact_generation_and_nonzero_coordinates(self):
        tab = json.loads(self.run_cli("tabs", "--profile", str(self.profile), "--json").stdout)[0]
        prefix, window, index = tab["id"].rsplit(":", 2)
        self.assertEqual((window, index), ("1", "1"))
        self.assertTrue(tab["id"].startswith(tab["generation"]))
        for invalid in (prefix + ":0:1", prefix + ":1:0", prefix + ":1:1:1",
                        prefix + ":01:1", prefix + ":1:01", prefix + ":+1:1",
                        prefix + ":1:-1", prefix + "x:1:1", "1:0", "0:1"):
            with self.subTest(target=invalid):
                result = self.run_cli("cookies", "--profile", str(self.profile),
                                      "--tab", invalid, "--json", code=3)
                self.assertEqual(result.stdout, "")

    def test_private_new_file_output(self):
        output = self.root / "result.json"
        self.extract("-ac", "--output", str(output))
        self.assertEqual(output.stat().st_mode & 0o777, 0o600)
        self.assertEqual(json.loads(output.read_text())["count"], 4)
        self.run_cli("-b", "firefox", "--profile", str(self.profile),
            "--url", "https://example.test/", "-ac", "--output", str(output), code=7)
        link = self.root / "link"
        link.symlink_to(output)
        self.run_cli("-b", "firefox", "--profile", str(self.profile),
            "--url", "https://example.test/", "-ac", "--output", str(link), code=7)

    def test_exclusive_wal_copy(self):
        self.db.close()
        self.db = sqlite3.connect(self.profile / "cookies.sqlite")
        self.db.execute("PRAGMA locking_mode=EXCLUSIVE")
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            ("example.test", "/", "sid", "TEST-WAL", int(time.time())+3600, 0, 1, "",
             0, 0, int(time.time())*1_000_000, int(time.time())*1_000_000, 0))
        self.db.commit()
        def snapshot():
            return {p.name: (p.stat().st_ino, p.stat().st_mtime_ns, p.stat().st_size,
                             p.stat().st_mode & 0o777,
                             hashlib.sha256(p.read_bytes()).hexdigest())
                    for p in self.profile.iterdir() if p.is_file()}
        before = snapshot()
        report = json.loads(self.extract("-ac").stdout)
        self.assertIn("TEST-WAL", json.dumps(report))
        self.assertIn("copy", json.dumps(report["source"]).lower())
        for fmt in ("netscape", "curl", "har", "burp-json", "env"):
            self.extract("-ac", "--format", fmt)
        self.assertEqual(before, snapshot())

    def test_malformed_session_and_invalid_rules(self):
        backup = self.profile / "sessionstore-backups/recovery.jsonlz4"
        for content in (b"invalid", b"mozLz40\0"+struct.pack("<I", 0xffffffff)+b"\0",
                        b"mozLz40\0"+struct.pack("<I", 20)+b"\xff"):
            backup.write_bytes(content)
            self.run_cli("tabs", "-b", "firefox", "--profile", str(self.profile), code=3)
        rules = self.root / "rules.json"
        rules.write_text('{"schema_version": 2}')
        self.run_cli("-b", "firefox", "--profile", str(self.profile),
                     "--url", "https://example.test/", "-f", "--patterns", str(rules), code=3)

    def test_ndjson_doctor_and_unsupported(self):
        report = self.extract("-ac", "--format", "ndjson").stdout
        self.assertEqual(len(report.splitlines()), 1)
        json.loads(report)
        doctor = self.run_cli("doctor", "-b", "firefox", "--profile", str(self.profile), "--format", "json")
        self.assertNotIn("TEST-SESSION-ONLY", doctor.stdout)
        self.run_cli("-b", "chrome", "--backend", "offline",
                     "--profile", str(self.profile), "--url", "https://example.test/", "-ac", code=3)
        self.run_cli("-b", "firefox", "--backend", "offline", "--instance", "invalid", "-ac",
                     "--url", "https://example.test/", code=2)

    def test_chrome_offline_metadata_diagnostic(self):
        chrome = self.root / "chrome"
        chrome.mkdir()
        db = sqlite3.connect(chrome / "Cookies")
        db.execute("CREATE TABLE cookies(host_key TEXT,value TEXT,encrypted_value BLOB)")
        db.execute("INSERT INTO cookies VALUES ('example.test','',?)", (b"SYNTHETIC-ENCRYPTED",))
        db.commit()
        db.close()
        report = json.loads(self.run_cli("doctor", "-b", "chrome", "--backend", "offline",
            "--profile", str(chrome), "--format", "json").stdout)
        self.assertFalse(report["cookie_extraction"])
        self.assertEqual(report["encrypted_records"], 1)
        self.assertEqual(report["key_storage_provider"], "normal-user-session-api")
        self.assertIn("key_store", report)
        self.assertNotIn("SYNTHETIC-ENCRYPTED", json.dumps(report))

    def test_chrome_wal_probe_has_no_source_side_effects(self):
        chrome = self.root / "chrome-wal"
        chrome.mkdir()
        db = sqlite3.connect(chrome / "Cookies")
        try:
            db.execute("PRAGMA locking_mode=EXCLUSIVE")
            db.execute("PRAGMA journal_mode=WAL")
            db.execute("CREATE TABLE cookies(host_key TEXT,value TEXT,encrypted_value BLOB)")
            db.commit()
            before = {p.name: p.read_bytes() for p in chrome.iterdir()}
            report = json.loads(self.run_cli("doctor", "-b", "chrome", "--backend", "offline",
                "--profile", str(chrome), "--format", "json").stdout)
            self.assertIn("deferred", report["schema_probe"])
            self.assertIsNone(report["records"])
            self.assertEqual(before, {p.name: p.read_bytes() for p in chrome.iterdir()})
            self.assertFalse((chrome / "Cookies-shm").exists())
        finally:
            db.close()

    def test_rules_duplicates_and_chunks(self):
        now = int(time.time())+3600
        for name, path in (("sid", "/"), ("sid", "/app"),
                           ("__Secure-authjs.session-token.0", "/"),
                           ("__Secure-authjs.session-token.2", "/")):
            self.db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
                ("example.test", path, name, "TEST-CHUNK", now, 1, 1, "",
                 0, 0, int(time.time())*1_000_000, int(time.time())*1_000_000, 0))
        self.db.commit()
        report = json.loads(self.extract("-sf").stdout)
        warnings = json.dumps([g["warnings"] for g in report["sessions"]])
        self.assertIn("Duplicate", warnings)
        self.assertIn("Chunk", warnings)


if __name__ == "__main__":
    unittest.main()

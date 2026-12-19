#!/usr/bin/env python3
"""Synthetic Firefox sessionstore cookie merge tests; no real profile/network."""
import json
import os
from pathlib import Path
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())


def mozlz4_literal(value):
    """Encode a synthetic mozLz4 fixture using a literal-only LZ4 block."""
    raw = value if isinstance(value, (bytes, bytearray)) else json.dumps(value).encode()
    raw = bytes(raw)
    size = len(raw)
    extension = bytearray()
    if size >= 15:
        remaining = size - 15
        while remaining >= 255:
            extension.append(255)
            remaining -= 255
        extension.append(remaining)
    return (b"mozLz40\0" + struct.pack("<I", size) + bytes([min(size, 15) << 4])
            + bytes(extension) + raw)


def default_origin_attributes(**overrides):
    attributes = {
        "firstPartyDomain": "",
        "geckoViewSessionContextId": "",
        "partitionKey": "",
        "privateBrowsingId": 0,
        "userContextId": 0,
    }
    attributes.update(overrides)
    return attributes


class SessionStoreCookies(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="bsess-sessionstore-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.home = self.root / "home"
        self.home.mkdir()
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = {
            **os.environ,
            "HOME": str(self.home),
            "XDG_RUNTIME_DIR": str(self.runtime),
            "XDG_CACHE_HOME": str(self.root / "cache"),
            "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + str(self.root / "no-bus"),
        }

    def command(self, *args, code=0):
        result = subprocess.run([BINARY, *map(str, args)], env=self.env,
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, code, (args, result.stderr[:300]))
        return result

    def report(self, *args, code=0):
        result = self.command(*args, code=code)
        return json.loads(result.stdout) if code == 0 else result

    def profile(self, name="profile", rows=(), snapshot=None, raw_snapshot=None,
                snapshot_file="sessionstore-backups/recovery.jsonlz4"):
        profile = self.root / name
        profile.mkdir(parents=True, exist_ok=True)
        db = sqlite3.connect(profile / "cookies.sqlite")
        db.execute("""CREATE TABLE moz_cookies (
            name TEXT, value TEXT, host TEXT, path TEXT, expiry INTEGER,
            isSecure INTEGER, isHttpOnly INTEGER, sameSite INTEGER,
            isSession INTEGER, originAttributes TEXT)""")
        for row in rows:
            db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?)", row)
        db.commit()
        db.close()
        if snapshot is not None or raw_snapshot is not None:
            path = profile / snapshot_file
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(raw_snapshot if raw_snapshot is not None
                             else mozlz4_literal(snapshot))
        return profile

    def db_row(self, name, value="db-value", host=".example.test", path="/",
               expiry=4102444800, secure=0, http_only=1, same_site=1,
               session=0, origin=""):
        return (name, value, host, path, expiry, secure, http_only, same_site,
                session, origin)

    def assert_session_metadata(self, source, source_name, added, duplicates,
                                skipped, present=True):
        self.assertEqual(source["source"], source_name)
        if present:
            self.assertRegex(source["sessionstore_generation"], r"^[0-9a-f]{16}$")
            self.assertEqual(source["sessionstore_added_count"], added)
            self.assertEqual(source["sessionstore_duplicate_count"], duplicates)
            self.assertEqual(source["sessionstore_skipped_count"], skipped)
            self.assertIn("saved restart data", source["sessionstore_limitations"])
        else:
            for key in ("sessionstore_generation", "sessionstore_added_count",
                        "sessionstore_duplicate_count", "sessionstore_skipped_count",
                        "sessionstore_limitations"):
                self.assertNotIn(key, source)

    def session_names(self, report):
        names = []
        for bundle in report["sessions"]:
            for bucket in ("authentication", "csrf", "unclassified"):
                names.extend(cookie["name"] for cookie in bundle[bucket])
        return names

    def test_session_only_snapshot_cookie_in_cookies_and_session(self):
        snapshot = {
            "windows": [],
            "cookies": [
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "sessionid",
                    "value": "synthetic-session-value",
                    "secure": True,
                    "httponly": True,
                    "sameSite": 1,
                    "originAttributes": default_origin_attributes(),
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "sid",
                    "value": "synthetic-container-value",
                    "sameSite": 1,
                    "originAttributes": {"userContextId": 3},
                },
            ],
        }
        profile = self.profile("session-only", snapshot=snapshot)

        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                             "--profile", profile, "--format", "json")
        self.assertEqual([cookie["name"] for cookie in report["cookies"]], ["sessionid"])
        cookie = report["cookies"][0]
        self.assertEqual(cookie["value"], "synthetic-session-value")
        self.assertEqual(cookie["domain"], "example.test")
        self.assertEqual(cookie["path"], "/")
        self.assertTrue(cookie["session_only"])
        self.assertIsNone(cookie["expires"])
        self.assertTrue(cookie["secure"])
        self.assertTrue(cookie["http_only"])
        self.assertEqual(cookie["same_site"], "lax")
        self.assertTrue(cookie["host_only"])
        self.assertEqual(cookie["context"], "0")
        self.assertEqual(cookie["partition"], "")
        self.assertEqual(
            cookie["origin_attributes"],
            "")
        self.assertEqual(cookie["applicability"], "unknown")
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 1, 0, 0)

        session = self.report("session", "https://example.test/", "-b", "firefox",
                               "--profile", profile, "--format", "json")
        self.assertEqual(len(session["sessions"]), 1)
        self.assertEqual(session["sessions"][0]["context"], "0")
        self.assertEqual(self.session_names(session), ["sessionid"])
        self.assertEqual(session["sessions"][0]["authentication"][0]["value"],
                         "synthetic-session-value")
        self.assert_session_metadata(session["source"], "moz_cookies+sessionstore", 1, 0, 0)

        other_url = self.report("cookies", "https://other.test/", "-b", "firefox",
                                 "--profile", profile, "--format", "json")
        self.assertEqual(other_url["count"], 0)
        self.assert_session_metadata(other_url["source"], "moz_cookies", 0, 0, 0)
        other_session = self.report("session", "https://other.test/", "-b", "firefox",
                                     "--profile", profile, "--format", "json")
        self.assertEqual(other_session["sessions"], [])

        container = self.report("cookies", "https://example.test/", "-b", "firefox",
                                 "--profile", profile, "--context", "3",
                                 "--format", "json")
        self.assertEqual([cookie["name"] for cookie in container["cookies"]], ["sid"])
        self.assertEqual(container["cookies"][0]["context"], "3")
        self.assert_session_metadata(container["source"], "moz_cookies+sessionstore", 1, 0, 0)
        container_session = self.report("session", "https://example.test/", "-b", "firefox",
                                         "--profile", profile, "--context", "3",
                                         "--format", "json")
        self.assertEqual(container_session["sessions"][0]["context"], "3")
        self.assertEqual(self.session_names(container_session), ["sid"])

        other_context = self.report("cookies", "https://example.test/", "-b", "firefox",
                                     "--profile", profile, "--context", "2",
                                     "--format", "json")
        self.assertEqual(other_context["count"], 0)
        self.assert_session_metadata(other_context["source"], "moz_cookies", 0, 0, 0)
        self.assertEqual(self.report("session", "https://example.test/", "-b", "firefox",
                                     "--profile", profile, "--context", "2",
                                     "--format", "json")["sessions"], [])

    def test_database_merge_prefers_db_and_reports_counts(self):
        rows = [
            self.db_row("shared", value="db-value", origin=""),
            self.db_row("dbonly", value="db-only-value", origin=""),
        ]
        snapshot = {
            "windows": [],
            "cookies": [
                {
                    "host": ".example.test",
                    "path": "/",
                    "name": "shared",
                    "value": "snapshot-value",
                    "originAttributes": default_origin_attributes(),
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "snaponly",
                    "value": "snapshot-only-value",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "other.test",
                    "path": "/",
                    "name": "elsewhere",
                    "value": "other-value",
                    "originAttributes": {"userContextId": 0},
                },
                "not-an-object",
                {"host": "example.test", "name": "novalue"},
                {"name": "nohost", "value": "v"},
            ],
        }
        profile = self.profile("merge", rows=rows, snapshot=snapshot)
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile, "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in report["cookies"]}
        self.assertEqual(set(cookies), {"shared", "dbonly", "snaponly"})
        self.assertEqual(cookies["shared"]["value"], "db-value")
        self.assertEqual(cookies["shared"]["domain"], ".example.test")
        self.assertFalse(cookies["shared"]["host_only"])
        self.assertEqual(cookies["snaponly"]["value"], "snapshot-only-value")
        self.assertEqual(cookies["snaponly"]["domain"], "example.test")
        self.assertTrue(cookies["snaponly"]["host_only"])
        self.assertEqual(cookies["snaponly"]["context"], "0")
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 1, 1, 3)
        self.assertRegex(report["source"]["generation"], r"^[0-9a-f]{16}")

    def test_origin_attributes_object_string_and_scope(self):
        snapshot = {
            "windows": [],
            "cookies": [
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "objctx",
                    "value": "object-context",
                    "sameSite": 1,
                    "originAttributes": default_origin_attributes(
                        userContextId=3, partitionKey="(https,top.test)"),
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "strctx",
                    "value": "string-context",
                    "originAttributes":
                        "^userContextId=4&partitionKey=%28https%2Ctop.test%29",
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "container0",
                    "value": "container-zero",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "partitioned",
                    "value": "partitioned-zero",
                    "originAttributes":
                        {"userContextId": 0, "partitionKey": "(https,top.test)"},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "firstparty",
                    "value": "legacy-isolation",
                    "originAttributes":
                        {"userContextId": 3, "firstPartyDomain": "top.test"},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "emptyobj",
                    "value": "empty-object",
                    "originAttributes": {},
                },
            ],
        }
        profile = self.profile("origins", snapshot=snapshot)

        context3 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--context", "3",
                                "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in context3["cookies"]}
        self.assertEqual(set(cookies), {"objctx", "firstparty"})
        self.assertEqual(cookies["objctx"]["context"], "3")
        self.assertEqual(cookies["objctx"]["partition"], "(https,top.test)")
        self.assertEqual(cookies["objctx"]["origin_attributes"],
                         "^userContextId=3&partitionKey=%28https%2Ctop.test%29")
        self.assertEqual(cookies["firstparty"]["context"], "3")
        self.assertIsNone(cookies["firstparty"]["partition"])
        self.assertIn("firstPartyDomain=", cookies["firstparty"]["origin_attributes"])

        context4 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--context", "4",
                                "--format", "json")
        self.assertEqual([cookie["name"] for cookie in context4["cookies"]], ["strctx"])
        string_cookie = context4["cookies"][0]
        self.assertEqual(string_cookie["context"], "4")
        self.assertEqual(string_cookie["partition"], "(https,top.test)")
        self.assertEqual(string_cookie["origin_attributes"],
                         "^userContextId=4&partitionKey=%28https%2Ctop.test%29")

        context0 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in context0["cookies"]}
        self.assertEqual(set(cookies), {"container0", "partitioned", "emptyobj"})
        self.assertEqual(cookies["container0"]["context"], "0")
        self.assertEqual(cookies["container0"]["partition"], "")
        self.assertEqual(cookies["partitioned"]["partition"], "(https,top.test)")
        self.assertEqual(cookies["emptyobj"]["context"], "0")
        self.assertEqual(cookies["emptyobj"]["partition"], "")
        self.assertEqual(cookies["emptyobj"]["origin_attributes"], "")
        self.assert_session_metadata(context0["source"], "moz_cookies+sessionstore", 3, 0, 0)

    def test_snapshot_cookie_normalization(self):
        snapshot = {
            "windows": [],
            "cookies": [
                {
                    "host": ".example.test",
                    "path": "/app",
                    "name": "flags",
                    "value": "flag-value",
                    "secure": True,
                    "httponly": True,
                    "sameSite": 2,
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "altflags",
                    "value": "alt-value",
                    "isSecure": True,
                    "isHttpOnly": True,
                    "sameSite": "Lax",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "persistent",
                    "value": "persistent-value",
                    "isSession": False,
                    "expiry": 4102444800,
                    "secure": False,
                    "httponly": False,
                    "sameSite": 0,
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "expired",
                    "value": "expired-value",
                    "isSession": False,
                    "expiry": 1,
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "name": "missing",
                    "value": "missing-path",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "value": "nameless-value",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "badflags",
                    "value": "bad-flag-types",
                    "secure": "yes",
                    "httponly": 1,
                    "sameSite": 256,
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "secureonly",
                    "value": "secure-value",
                    "secure": True,
                    "sameSite": 1,
                    "originAttributes": {"userContextId": 0},
                },
            ],
        }
        profile = self.profile("normalize", snapshot=snapshot)

        report = self.report("cookies", "https://example.test/app/page", "-b", "firefox",
                              "--profile", profile, "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in report["cookies"]}
        self.assertEqual(set(cookies), {"flags", "altflags", "persistent", "missing",
                                        "badflags", "secureonly", ""})
        self.assertEqual(cookies["flags"]["domain"], ".example.test")
        self.assertFalse(cookies["flags"]["host_only"])
        self.assertEqual(cookies["flags"]["path"], "/app")
        self.assertTrue(cookies["flags"]["secure"])
        self.assertTrue(cookies["flags"]["http_only"])
        self.assertEqual(cookies["flags"]["same_site"], "strict")
        self.assertTrue(cookies["flags"]["session_only"])
        self.assertIsNone(cookies["flags"]["expires"])
        self.assertEqual(cookies["altflags"]["domain"], "example.test")
        self.assertTrue(cookies["altflags"]["host_only"])
        self.assertTrue(cookies["altflags"]["secure"])
        self.assertTrue(cookies["altflags"]["http_only"])
        self.assertEqual(cookies["altflags"]["same_site"], "lax")
        self.assertEqual(cookies["persistent"]["expires"], 4102444800)
        self.assertFalse(cookies["persistent"]["session_only"])
        self.assertFalse(cookies["persistent"]["secure"])
        self.assertFalse(cookies["persistent"]["http_only"])
        self.assertEqual(cookies["persistent"]["same_site"], "none")
        self.assertEqual(cookies["missing"]["name"], "missing")
        self.assertEqual(cookies["missing"]["path"], "")
        self.assertIsNone(cookies["missing"]["secure"])
        self.assertIsNone(cookies["missing"]["http_only"])
        self.assertIsNone(cookies["missing"]["same_site"])
        self.assertTrue(cookies["missing"]["session_only"])
        self.assertIsNone(cookies["missing"]["expires"])
        self.assertTrue(cookies["missing"]["host_only"])
        self.assertEqual(cookies[""]["name"], "")
        self.assertEqual(cookies[""]["value"], "nameless-value")
        self.assertEqual(cookies[""]["path"], "")
        self.assertIsNone(cookies["badflags"]["secure"])
        self.assertIsNone(cookies["badflags"]["http_only"])
        self.assertIsNone(cookies["badflags"]["same_site"])
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 7, 0, 0)

        expired = self.report("cookies", "https://example.test/app/page", "-b", "firefox",
                               "--profile", profile, "--include-expired", "--format", "json")
        expired_cookies = {cookie["name"]: cookie for cookie in expired["cookies"]}
        self.assertIn("expired", expired_cookies)
        self.assertEqual(expired_cookies["expired"]["expires"], 1)
        self.assertFalse(expired_cookies["expired"]["session_only"])

        http = self.report("cookies", "http://example.test/", "-b", "firefox",
                            "--profile", profile, "--format", "json")
        self.assertEqual({cookie["name"] for cookie in http["cookies"]},
                         {"persistent", "missing", "badflags", ""})

        subdomain = self.report("cookies", "https://sub.example.test/app/page", "-b", "firefox",
                                 "--profile", profile, "--format", "json")
        sub_names = {cookie["name"] for cookie in subdomain["cookies"]}
        self.assertIn("flags", sub_names)
        self.assertNotIn("altflags", sub_names)
        self.assertNotIn("secureonly", sub_names)

    def test_missing_malformed_and_cookieless_snapshot(self):
        rows = [self.db_row("dbrow", value="db-only-value", origin="")]

        missing = self.profile("missing", rows=rows)
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", missing, "--format", "json")
        self.assertEqual([cookie["name"] for cookie in report["cookies"]], ["dbrow"])
        self.assert_session_metadata(report["source"], "moz_cookies", 0, 0, 0, present=False)

        for index, raw in enumerate((b"garbage", mozlz4_literal(b"{not json"),
                                     mozlz4_literal({"windows": [], "cookies": {}}),
                                     mozlz4_literal({"windows": []}))):
            with self.subTest(case=index):
                profile = self.profile(f"malformed-{index}", rows=rows, raw_snapshot=raw)
                report = self.report("cookies", "https://example.test/", "-b", "firefox",
                                      "--profile", profile, "--format", "json")
                self.assertEqual([cookie["name"] for cookie in report["cookies"]], ["dbrow"])
                self.assert_session_metadata(report["source"], "moz_cookies", 0, 0, 0,
                                              present=False)

        empty_array = self.profile("empty-array", rows=rows,
                                   snapshot={"windows": [], "cookies": []})
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", empty_array, "--format", "json")
        self.assertEqual([cookie["name"] for cookie in report["cookies"]], ["dbrow"])
        self.assert_session_metadata(report["source"], "moz_cookies", 0, 0, 0)
        self.assertEqual(report["source"]["source"], "moz_cookies")

        out_of_scope = self.profile("out-of-scope", rows=rows, snapshot={
            "windows": [],
            "cookies": [{
                "host": "other.test",
                "path": "/",
                "name": "other",
                "value": "other-value",
                "originAttributes": {"userContextId": 0},
            }],
        })
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", out_of_scope, "--format", "json")
        self.assertEqual([cookie["name"] for cookie in report["cookies"]], ["dbrow"])
        self.assert_session_metadata(report["source"], "moz_cookies", 0, 0, 0)

        fallback = self.profile("fallback", rows=rows, raw_snapshot=b"garbage")
        previous = fallback / "sessionstore-backups" / "previous.jsonlz4"
        previous.write_bytes(mozlz4_literal({
            "windows": [],
            "cookies": [{
                "host": "example.test",
                "path": "/",
                "name": "fallback",
                "value": "fallback-value",
                "originAttributes": {"userContextId": 0},
            }],
        }))
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", fallback, "--format", "json")
        self.assertEqual({cookie["name"] for cookie in report["cookies"]},
                         {"dbrow", "fallback"})
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 1, 0, 0)

    def test_snapshot_duplicate_and_scope_counts(self):
        rows = [
            self.db_row("dbdup", value="db-value", origin=""),
            self.db_row("dbctx", value="db-context-value", origin="^userContextId=3"),
        ]
        snapshot = {
            "windows": [],
            "cookies": [
                {
                    "host": ".example.test",
                    "path": "/",
                    "name": "dbdup",
                    "value": "snapshot-value",
                    "originAttributes": default_origin_attributes(),
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "snapdup",
                    "value": "first-snapshot-value",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "snapdup",
                    "value": "second-snapshot-value",
                    "originAttributes": {"userContextId": 0},
                },
                {
                    "host": ".example.test",
                    "path": "/",
                    "name": "dbctx",
                    "value": "snapshot-context-value",
                    "originAttributes": {"userContextId": 3},
                },
                {
                    "host": "example.test",
                    "path": "/",
                    "name": "ctx2",
                    "value": "context-two-value",
                    "originAttributes": {"userContextId": 2},
                },
                {
                    "host": "other.test",
                    "path": "/",
                    "name": "other",
                    "value": "other-value",
                    "originAttributes": {"userContextId": 0},
                },
                "invalid-entry",
            ],
        }
        profile = self.profile("duplicates", rows=rows, snapshot=snapshot)

        context0 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in context0["cookies"]}
        self.assertEqual(set(cookies), {"dbdup", "snapdup"})
        self.assertEqual(cookies["dbdup"]["value"], "db-value")
        self.assertEqual(cookies["snapdup"]["value"], "first-snapshot-value")
        self.assert_session_metadata(context0["source"], "moz_cookies+sessionstore", 1, 2, 1)

        context3 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--context", "3",
                                "--format", "json")
        self.assertEqual([cookie["name"] for cookie in context3["cookies"]], ["dbctx"])
        self.assertEqual(context3["cookies"][0]["value"], "db-context-value")
        self.assert_session_metadata(context3["source"], "moz_cookies", 0, 1, 1)

        context2 = self.report("cookies", "https://example.test/", "-b", "firefox",
                                "--profile", profile, "--context", "2",
                                "--format", "json")
        self.assertEqual([cookie["name"] for cookie in context2["cookies"]], ["ctx2"])
        self.assertEqual(context2["cookies"][0]["value"], "context-two-value")
        self.assert_session_metadata(context2["source"], "moz_cookies+sessionstore", 1, 0, 1)

    def test_unknown_isolation_attributes_do_not_collapse_as_duplicates(self):
        rows = [self.db_row("shared", value="db-value", origin="^userContextId=3&futureIsolation=a")]
        snapshot = {
            "windows": [],
            "cookies": [{
                "host": "example.test",
                "path": "/",
                "name": "shared",
                "value": "snapshot-value",
                "originAttributes": {"userContextId": 3, "futureIsolation": "b"},
            }],
        }
        profile = self.profile("unknown-isolation", rows=rows, snapshot=snapshot)
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile, "--context", "3", "--format", "json")
        cookies = {(cookie["name"], cookie["origin_attributes"]): cookie["value"]
                   for cookie in report["cookies"]}
        self.assertEqual(cookies, {
            ("shared", "^userContextId=3&futureIsolation=a"): "db-value",
            ("shared", "^userContextId=3&futureIsolation=b"): "snapshot-value",
        })
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 1, 0, 0)

    def test_same_scope_db_and_snapshot_session_cookies_share_bundle(self):
        rows = [self.db_row("sessionid", value="db-session-value", session=1, origin="")]
        snapshot = {
            "windows": [],
            "cookies": [{
                "host": "example.test",
                "path": "/",
                "name": "sid",
                "value": "snap-session-value",
                "originAttributes": default_origin_attributes(),
            }],
        }
        profile = self.profile("same-scope", rows=rows, snapshot=snapshot)
        report = self.report("session", "https://example.test/", "-b", "firefox",
                              "--profile", profile, "--format", "json")
        self.assertEqual(len(report["sessions"]), 1)
        self.assertEqual(self.session_names(report), ["sessionid", "sid"])

    def test_invalid_context_and_record_error_handling(self):
        profile = self.profile("errors", rows=[self.db_row("dbrow")], snapshot={
            "windows": [],
            "cookies": [{
                "host": "example.test",
                "path": "/",
                "name": "snap",
                "value": "snap-value",
                "originAttributes": {"userContextId": "not-numeric",
                                     "partitionKey": "(https,top.test)"},
            }],
        })
        error = self.report("cookies", "https://example.test/", "-b", "firefox",
                             "--profile", profile, "--context", "not-numeric",
                             "--format", "json", code=2)
        self.assertIn("numeric container ID", error.stderr)

        # An unknown context attribute keeps the record but leaves context null;
        # scope selection treats unknown context as unconstrained, not guessed.
        report = self.report("cookies", "https://example.test/", "-b", "firefox",
                              "--profile", profile, "--format", "json")
        cookies = {cookie["name"]: cookie for cookie in report["cookies"]}
        self.assertEqual(set(cookies), {"dbrow", "snap"})
        self.assertIsNone(cookies["snap"]["context"])
        self.assertEqual(cookies["snap"]["partition"], "(https,top.test)")
        self.assert_session_metadata(report["source"], "moz_cookies+sessionstore", 1, 0, 0)


if __name__ == "__main__":
    unittest.main()

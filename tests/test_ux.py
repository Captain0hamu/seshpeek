#!/usr/bin/env python3
"""Synthetic UX acceptance tests; no installed profiles or browsers are used."""
import errno
import copy
import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest

# test_cli consumes its executable argument on import. Restore unittest's argv
# afterwards and import only its fixture helpers, not its TestCase class.
BINARY = str(Path(sys.argv.pop(1)).resolve())
_argv = sys.argv[:]
sys.argv = [sys.argv[0], BINARY]
import test_cli as fixtures
sys.argv = _argv

URL = "https://example.test/app/page"
SECRETS = ("TEST-SESSION-ONLY", "TEST-AUTH-ONLY", "TEST-CSRF-ONLY")
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")


class UX(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="bsess-ux-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.profile = self.root / "profile"
        self.db = fixtures.fixture(self.profile)
        self.addCleanup(self.db.close)
        runtime = self.root / "runtime"
        runtime.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(self.root), XDG_RUNTIME_DIR=str(runtime),
                        XDG_CONFIG_HOME=str(self.root / "config"),
                        XDG_CACHE_HOME=str(self.root / "cache"),
                        XDG_DATA_HOME=str(self.root / "data"), TERM="xterm-256color",
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        self.env.pop("NO_COLOR", None)
        self.cache = runtime / "bsess" / "tab-refs.json"
        self.launch_marker = self.root / "browser-started"
        browser = self.root / "synthetic-browser"
        browser.write_text("#!/bin/sh\ntouch '" + str(self.launch_marker) + "'\nexit 99\n")
        browser.chmod(0o700)
        self.env.update(BSESS_FIREFOX_BINARY=str(browser), BSESS_CHROME_BINARY=str(browser))

    def tearDown(self):
        self.assertFalse(self.launch_marker.exists(), "A UX command implicitly launched a browser")

    def run_cli(self, *args, code=0, env=None):
        result = subprocess.run([BINARY, *args], env=env or self.env,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, code, (args, result.stderr))
        for secret in SECRETS:
            self.assertNotIn(secret, result.stderr)
        if code:
            self.assertEqual(result.stdout, "")
        return result

    def command(self, command, *args, **kwargs):
        return self.run_cli(command, "--profile", str(self.profile), *args, **kwargs)

    def registry(self, defaults):
        directory = self.root / ".mozilla" / "firefox"
        directory.mkdir(parents=True, exist_ok=True)
        sections = []
        for i, default in enumerate(defaults):
            profile = self.profile if i == 0 else self.root / ("profile" + str(i))
            if not profile.exists():
                fixtures.fixture(profile).close()
            sections.append(f"[Profile{i}]\nName=Synthetic{i}\nIsRelative=0\n"
                            f"Path={profile}\nDefault={int(default)}\n")
        (directory / "profiles.ini").write_text("\n".join(sections))

    def session_file(self, urls=None, title="Synthetic 日本語 🦊", context=0):
        urls = urls or [URL]
        data = {"windows": [{"tabs": [
            {"entries": [{"url": url, "title": title}], "index": 1,
             "userContextId": context} for url in urls]}]}
        path = self.profile / "sessionstore-backups" / "recovery.jsonlz4"
        path.write_bytes(fixtures.mozlz4(data))
        # Generation uses file metadata: force a distinct timestamp even on fast FS.
        stamp = time.time_ns() + 1_000_000
        os.utime(path, ns=(stamp, stamp))
        return path

    def test_help_and_command_help_are_metadata_free(self):
        # A FIFO would hang if help tried reading the cookie database.
        self.db.close()
        (self.profile / "cookies.sqlite").unlink()
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        for args in ((), ("--help",), ("help",)):
            text = self.run_cli(*args).stdout.lower()
            for word in ("tabs", "urls", "session", "cookies", "candidate"):
                self.assertIn(word, text)
        for command in ("tabs", "urls", "session", "cookies", "extract"):
            direct = self.run_cli(command, "--help").stdout
            self.assertEqual(direct, self.run_cli("help", command).stdout)
            self.assertIn("--json", direct)
            self.assertIn("--color", direct)
        self.run_cli("help", "nonexistent", code=2)

    def test_default_usage_is_short_and_details_require_help(self):
        brief = self.run_cli().stdout
        self.assertTrue(brief.startswith("Usage: seshpeek COMMAND [options]\n"))
        self.assertLessEqual(len(brief.splitlines()), 14)
        for unwanted in ("|", "Purpose-command default:", "Also:", "Exit codes:", "--timeout-ms"):
            self.assertNotIn(unwanted, brief)
        self.assertIn("--help", brief)
        self.assertIn("seshui [options]", brief)
        full = self.run_cli("--help").stdout
        self.assertEqual(full, self.run_cli("help").stdout)
        for detail in ("Purpose-command default:", "Also:", "Options:", "--timeout-ms", "--profile"):
            self.assertIn(detail, full)
        self.assertNotIn("\x1b", brief + full)
        self.assertFalse(self.cache.exists())

    def test_help_palette_and_color_policy(self):
        code, _, screen = self.terminal([], stdout_tty=True)
        self.assertEqual(code, 0)
        self.assertIn("\x1b[1;34mUsage\x1b[0m", screen)
        self.assertIn("\x1b[1;32mtabs\x1b[0m", screen)
        self.assertIn("\x1b[1;36m--help\x1b[0m", screen)
        self.assertIn("\x1b[1;33mURL\x1b[0m", screen)
        plain = self.run_cli().stdout
        self.assertEqual(ANSI.sub("", screen).replace("\r\n", "\n"), plain)
        for changes in ({"NO_COLOR": "1"}, {"TERM": "dumb"}):
            code, _, text = self.terminal([], env=dict(self.env, **changes), stdout_tty=True)
            self.assertEqual(code, 0)
            self.assertNotIn("\x1b", text)
        for args, colored in ((["--help"], True), (["--help", "--color", "never"], False),
                              (["--help", "--json", "--color", "always"], False)):
            code, _, text = self.terminal(args, stdout_tty=True)
            self.assertEqual(code, 0)
            self.assertEqual(bool(ANSI.search(text)), colored)
        forced = self.run_cli("session", "--help", "--color", "always",
                              env=dict(self.env, NO_COLOR="1", TERM="dumb")).stdout
        self.assertIn("\x1b[1;32msession\x1b[0m", forced)
        self.assertIn("\x1b[1;36m--profile\x1b[0m", forced)
        self.assertIn("\x1b[1;36m-b\x1b[0m", forced)
        self.assertIn("\x1b[1;36m--browser\x1b[0m", forced)
        self.assertNotIn("\x1b[1;32m-b\x1b[0m", forced)
        self.assertEqual(ANSI.sub("", forced), self.run_cli("session", "--help").stdout)
        self.assertNotIn("Usage: seshpeek tabs", ANSI.sub("", forced))

    def test_detailed_help_keeps_browser_and_legacy_syntax(self):
        for args in (("--help",), ("help", "browser"), ("browser", "--help")):
            text = self.run_cli(*args).stdout
            self.assertIn("browser launch BROWSER --temporary [options]", text)
            self.assertIn("browser stop --instance ID [options]", text)
            self.assertIn("BROWSER: firefox, chrome", text)
        for args in (("--help",), ("extract", "--help")):
            text = self.run_cli(*args).stdout
            self.assertIn("extract -b BROWSER --url URL -f [-c] [-s]", text)
            self.assertIn("extract -b BROWSER --tab ID -a [-c] [-s]", text)

    def test_multi_command_and_separator(self):
        tabs = self.command("tabs", "--color", "never").stdout
        urls = self.command("urls", "--color", "never").stdout
        for args in (("tabs", "urls"), ("tabs", "--", "urls")):
            with self.subTest(args=args):
                self.assertEqual(self.command(*args, "--color", "never").stdout, tabs + urls)
        both = self.command("tabs", "urls", "--json").stdout
        decoder = json.JSONDecoder()
        first, end = decoder.raw_decode(both)
        second, end2 = decoder.raw_decode(both[end:].lstrip())
        self.assertEqual(first, json.loads(self.command("tabs", "--json").stdout))
        self.assertEqual(second, json.loads(self.command("urls", "--json").stdout))
        self.assertEqual(both[end:].lstrip()[end2:].strip(), "")
        # Global options propagate; local options bind to their own command.
        report = self.command("tabs", "urls", "--json", "--redact").stdout
        self.assertNotIn(URL, report)
        self.assertEqual(self.run_cli("tabs", "urls", "--profile", str(self.profile),
                                      "--color", "never").stdout, tabs + urls)
        # Local --tab on the first command does not leak to the second.
        tab = json.loads(self.command("tabs", "--json").stdout)[0]
        text = self.run_cli("urls", "--tab", tab["ref"], "urls", "--profile",
                            str(self.profile), "--color", "never").stdout
        self.assertEqual(text.splitlines(), [URL + "?private=TEST-QUERY", URL + "?private=TEST-QUERY"])
        # help accepts several commands and preserves each usage.
        multi = self.run_cli("help", "tabs", "urls").stdout
        self.assertIn("Usage: seshpeek tabs", multi)
        self.assertIn("Usage: seshpeek urls", multi)
        # Validation happens before any segment executes.
        failed = self.command("tabs", "cookies", code=2)
        self.assertEqual(failed.stdout, "")
        self.assertIn("Target required", failed.stderr)
        self.assertEqual(self.command("tabs", "--", "--json", code=2).stdout, "")
        self.assertEqual(self.run_cli("--", "tabs", "urls", code=2).stdout, "")

    def test_details_and_human_palette(self):
        default = self.command("tabs", "--color", "always").stdout
        details = self.command("tabs", "--color", "always", "--details").stdout
        self.assertRegex(default, ANSI)
        self.assertRegex(details, ANSI)
        self.assertIn("Ref", default)
        self.assertIn("Context", default)
        self.assertIn("Title", default)
        self.assertIn("URL", default)
        self.assertNotIn("Snapshot generation", default)
        self.assertNotIn("ID:", default)
        self.assertIn("Snapshot generation", details)
        self.assertIn("  ID", ANSI.sub("", details))
        # Distinct semantic colors: heading, label, ref, title, URL.
        for style in (r"\x1b\[1;34m", r"\x1b\[1;36m", r"\x1b\[1;35m", r"\x1b\[1;37m",
                      r"\x1b\[32m"):
            self.assertRegex(default, style)
        cookies = self.command("cookies", URL, "--color", "always").stdout
        cookie_plain = ANSI.sub("", cookies)
        self.assertRegex(cookies, r"\x1b\[1;33mTEST-SESSION-ONLY")
        self.assertRegex(cookies, r"\x1b\[1;32mSecure")
        self.assertIn("Name:", cookie_plain)
        self.assertIn("Domain:", cookie_plain)
        self.assertIn("Path:", cookie_plain)
        self.assertIn("Value:", cookie_plain)
        self.assertIn("Expiry", cookie_plain)
        self.assertIn("Flags", cookie_plain)
        self.assertNotIn("Creation UTC", cookie_plain)
        self.assertIn("Creation UTC", self.command("cookies", URL, "--details",
                                                   "--color", "never").stdout)
        # ANSI-free when color is disabled or output is not a terminal.
        self.assertNotIn("\x1b", self.command("cookies", URL, "--color", "never").stdout)

    def test_redaction_covers_recon_fields(self):
        self.db.execute("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                        ("TEST-ESC\x1b]0;BAD\x07",))
        self.db.commit()
        for args in (("tabs",), ("urls",), ("cookies", URL), ("session", URL)):
            text = self.command(*args, "--redact", "--color", "never").stdout
            for secret in (*SECRETS, "TEST-PREFERENCE", "TEST-ESC", str(self.profile), URL):
                self.assertNotIn(secret, text, (args, text))
        # Doctor is no longer forced redacted; --redact still works.
        plain = self.command("doctor", "-b", "firefox", "--color", "never").stdout
        self.assertIn(str(self.profile), plain)
        redacted = self.command("doctor", "-b", "firefox", "--redact", "--color", "never").stdout
        self.assertNotIn(str(self.profile), redacted)

    def test_presets_and_legacy_envelopes(self):
        for command, flags, key, count in (("session", "-sf", "sessions", 3),
                                           ("cookies", "-ac", "cookies", 4)):
            with self.subTest(command=command):
                report = json.loads(self.command(command, URL, "--json").stdout)
                legacy = json.loads(self.run_cli("extract", "-b", "firefox", "--profile",
                    str(self.profile), "--url", URL, flags, "--format", "json").stdout)
                self.assertEqual(report[key], legacy[key])
                self.assertEqual(report["count"], count)
                self.assertEqual(set(report), set(legacy))
                self.assertIn("source", report)
                self.assertIn("timings_ms", report)
        self.run_cli("extract", "--profile", str(self.profile), "--url", URL, "-ac", code=2)
        self.run_cli("extract", "-b", "firefox", "--profile", str(self.profile),
                     "--url", URL, code=2)

    def test_options_before_after_and_json_alias(self):
        for args in (("--profile", str(self.profile), "--json", "cookies", URL),
                     ("--json", "cookies", "--profile", str(self.profile), URL),
                     ("cookies", URL, "--profile", str(self.profile), "--json"),
                     ("--profile", str(self.profile), "cookies", "--url", URL,
                      "--format", "json", "--json")):
            self.assertEqual(json.loads(self.run_cli(*args).stdout)["count"], 4)

    def test_conflicts_fail_without_values(self):
        cases = [("cookies", URL, "--url", URL), ("cookies", URL, URL),
                 ("session",), ("cookies",), ("cookies", URL, "--pick"),
                 ("session", "--tab", "1:1", "--pick"), ("tabs", "--pick"),
                 ("session", URL, "--name", "sessionid"),
                 ("cookies", URL, "--json", "--format", "text"),
                 ("cookies", URL, "--format", "ndjson", "--json"),
                 ("cookies", URL, "--color", "invalid"),
                 ("cookies", URL, "--browser", "firefox", "--browser", "chrome"),
                 ("cookies", URL, "--url", URL, "--url", URL),
                 ("cookies", URL, "--profile", str(self.profile)),
                 ("cookies", "file:///synthetic"),
                 ("cookies", URL, "--backend", "unknown")]
        for command in ("session", "cookies"):
            cases.extend((command, URL, flag) for flag in ("-f", "-a", "-c", "-s", "-acs"))
        for args in cases:
            with self.subTest(args=args):
                self.run_cli("--profile", str(self.profile), *args, code=2)

    def test_exact_name_preserves_duplicate_scope(self):
        self.db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
            ("example.test", "/app", "sessionid", "TEST-DUPLICATE", int(time.time()) + 3600,
             1, 1, "", 0, 0, int(time.time())*1_000_000, int(time.time())*1_000_000, 0))
        self.db.commit()
        report = json.loads(self.command("cookies", URL, "--name", "sessionid", "--json").stdout)
        self.assertEqual(report["count"], 2)
        self.assertEqual({c["path"] for c in report["cookies"]}, {"/", "/app"})
        self.assertTrue(all(c["name"] == "sessionid" for c in report["cookies"]))
        unfiltered = json.loads(self.command("cookies", URL, "--json").stdout)
        self.assertEqual(report["cookies"], [c for c in unfiltered["cookies"]
                                             if c["name"] == "sessionid"])
        for name in ("", "session", "Sessionid", "SESSIONID", "missing"):
            empty = json.loads(self.command("cookies", URL, "--name", name, "--json").stdout)
            self.assertEqual(empty["count"], 0)
            self.assertEqual(empty["cookies"], [])

    def test_exact_name_json_ndjson_and_redaction_keep_metadata_and_order(self):
        self.db.execute("INSERT INTO moz_cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)",
                        (".example.test", "/app", "sessionid", "TEST-DUPLICATE",
                         4102444800, 1, 0, "^userContextId=0&partitionKey=opaque", 2, 0,
                         4102444700*1_000_000, 4102444700*1_000_000, 0))
        self.db.commit()
        reports = {}
        for redact in (False, True):
            for format in ("json", "ndjson"):
                args = ["--name", "sessionid", "--format", format]
                if redact:
                    args.append("--redact")
                text = self.command("cookies", URL, *args).stdout
                self.assertNotIn("\x1b", text)
                report = json.loads(text)
                self.assertEqual(report["count"], 2)
                reports[redact, format] = report
                if redact:
                    for secret in (*SECRETS, "TEST-DUPLICATE", str(self.profile)):
                        self.assertNotIn(secret, text)
        for redact in (False, True):
            for report in (reports[redact, "json"], reports[redact, "ndjson"]):
                report.pop("timings_ms", None)
                report.pop("process_usage", None)
                report["source"].pop("timing_ms", None)
            self.assertEqual(reports[redact, "json"], reports[redact, "ndjson"])
        for original, redacted in zip(reports[False, "json"]["cookies"],
                                      reports[True, "json"]["cookies"]):
            self.assertEqual(list(original), list(redacted))
            for key in ("name", "expires", "secure", "http_only", "same_site",
                        "session_only", "host_only", "host_only_basis", "context",
                        "applicability"):
                self.assertEqual(original[key], redacted[key], key)
            for key in ("value", "path", "origin_attributes", "partition"):
                self.assertEqual(redacted[key], "[redacted]")

    def test_unique_and_ambiguous_profile_defaults(self):
        for defaults in ([False], [True], [False, True], [True, False]):
            self.registry(defaults)
            self.assertEqual(len(json.loads(self.run_cli("tabs", "--json").stdout)), 1)
        for defaults in ([False, False], [True, True]):
            self.registry(defaults)
            for command, target in (("tabs", ()), ("session", (URL,)), ("cookies", (URL,))):
                result = self.run_cli(command, *target, code=2)
                self.assertIn("--profile", result.stderr)
            self.assertEqual(len(json.loads(self.run_cli("tabs", "--profile", "Profile1",
                                                        "--json").stdout)), 1)

    def test_urls_order_duplicates_machine_and_redaction(self):
        urls = [URL, "https://other.test/日本語?x=" + "a" * 3000, URL]
        self.session_file(urls)
        self.assertEqual(self.command("urls", "--color", "always").stdout.splitlines(), urls)
        self.assertEqual(json.loads(self.command("urls", "--json").stdout), urls)
        ndjson = self.command("urls", "--format", "ndjson").stdout
        self.assertEqual(len(ndjson.splitlines()), 1)
        self.assertEqual(json.loads(ndjson), urls)
        redacted = self.command("urls", "--redact").stdout.splitlines()
        self.assertEqual(len(redacted), 3)
        self.assertTrue(all("redact" in line.lower() for line in redacted))
        self.assertNotIn("example.test", "\n".join(redacted))

    def test_firefox_alias_default_preference_differs_from_legacy_unspecified(self):
        self.registry([False, False])
        registry = self.root / ".mozilla/firefox/profiles.ini"
        with registry.open("a") as file:
            file.write(f"[Profile7]\nName=preferred\nIsRelative=0\n"
                       f"Path={self.profile}\nDefault=1\n")
        profiles = json.loads(self.run_cli("profiles", "--json").stdout)
        self.assertEqual([p["id"] for p in profiles], ["Profile0", "Profile1", "Profile7"])
        self.assertEqual([p["default"] for p in profiles], [False, False, True])
        for command, target in (("tabs", ()), ("urls", ()),
                                ("session", (URL,)), ("cookies", (URL,))):
            with self.subTest(command=command):
                automatic = json.loads(self.run_cli(command, *target, "--json").stdout)
                explicit = json.loads(self.run_cli(command, *target, "--profile", "preferred",
                                                    "--json").stdout)
                if command in ("tabs", "urls"):
                    self.assertEqual(automatic, explicit)
                else:
                    key = "sessions" if command == "session" else "cookies"
                    self.assertEqual(automatic[key], explicit[key])
        error = self.run_cli("extract", "-b", "firefox", "--url", URL, "-ac", code=2)
        self.assertIn("Firefox profile selection is ambiguous", error.stderr)
        self.assertEqual(json.loads(self.run_cli("extract", "-b", "firefox", "--url", URL,
            "-ac", "--profile", "Profile7", "--json").stdout)["count"], 4)

    def test_firefox_explicit_directory_bypasses_malformed_registry(self):
        self.registry([True])
        (self.root / ".mozilla/firefox/profiles.ini").write_text("x" * 8192 + "\n")
        for command, target in (("tabs", ()), ("cookies", (URL,))):
            with self.subTest(command=command):
                self.command(command, *target, "--json")
                error = self.run_cli(command, *target, "--json", code=3)
                self.assertIn("Invalid Firefox profile registry", error.stderr)
        missing = self.run_cli("tabs", "--profile", str(self.root / "missing"), code=3)
        self.assertIn("Cannot access profile directory", missing.stderr)
        self.assertNotIn("registry", missing.stderr)

    def test_metadata_commands_do_not_open_cookie_database(self):
        self.db.close()
        (self.profile / "cookies.sqlite").unlink()
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        self.registry([True])
        for command in ("profiles", "tabs", "urls"):
            self.run_cli(command, "--json")

    def test_short_refs_formal_ids_and_private_cache(self):
        tabs = json.loads(self.command("tabs", "--json").stdout)
        self.assertRegex(tabs[0]["ref"], r"^[1-9][0-9]*:[1-9][0-9]*$")
        self.assertNotEqual(tabs[0]["id"], tabs[0]["ref"])
        for ref in (tabs[0]["ref"], tabs[0]["id"]):
            self.assertEqual(json.loads(self.command("session", "--tab", ref, "--json").stdout)["count"], 3)
            self.assertEqual(self.command("urls", "--tab", ref).stdout.strip(), tabs[0]["url"])
        self.command("session", "--tab", tabs[0]["id"], "--url", URL + "/wrong", code=3)
        for path in self.cache.parent.iterdir():
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            text = path.read_text()
            for private in (str(self.profile), "https://", "example.test", "Fixture", *SECRETS):
                self.assertNotIn(private, text)
        self.assertEqual(self.cache.parent.stat().st_mode & 0o777, 0o700)

    def test_short_ref_missing_expired_profile_context_and_stale(self):
        self.command("session", "--tab", "1:1", code=3)
        tabs = json.loads(self.command("tabs", "--json").stdout)
        ref = tabs[0]["ref"]
        cache = json.loads(self.cache.read_text())
        for created in (int(time.time()) - 3600, int(time.time()) + 3600):
            self.cache.write_text(json.dumps(dict(cache, created=created)))
            result = self.command("session", "--tab", ref, code=3)
            self.assertIn("tabs", result.stderr)
        self.cache.write_text(json.dumps(cache))
        other = self.root / "other"
        fixtures.fixture(other).close()
        self.run_cli("session", "--profile", str(other), "--tab", ref, code=3)
        self.command("session", "--tab", ref, "--context", "0", code=3)
        self.session_file([URL + "/changed"])
        self.command("session", "--tab", ref, code=3)

    def test_context_refs_and_unsafe_cache_fail_closed(self):
        self.command("tabs")
        self.assertEqual(json.loads(self.command("tabs", "--context", "2", "--json").stdout), [])
        self.command("cookies", "--tab", "1:1", code=3)
        self.assertEqual(json.loads(self.cache.read_text())["entries"], [])
        empty_profile = self.root / "empty-profile"
        empty_profile.mkdir()
        backup = empty_profile / "sessionstore-backups"
        backup.mkdir()
        (backup / "recovery.jsonlz4").write_bytes(fixtures.mozlz4({"windows": []}))
        self.command("tabs")
        self.assertEqual(json.loads(self.run_cli("tabs", "--profile", str(empty_profile),
                                                 "--json").stdout), [])
        self.command("cookies", "--tab", "1:1", code=3)
        self.command("tabs", "--context", "0")
        self.assertEqual(json.loads(self.command("session", "--tab", "1:1", "--context", "0",
                                                 "--json").stdout)["count"], 3)
        self.command("session", "--tab", "1:1", code=3)
        self.command("session", "--tab", "1:1", "--context", "2", code=3)
        self.cache.chmod(0o644)
        self.command("session", "--tab", "1:1", "--context", "0", code=3)
        self.cache.chmod(0o600)
        target = self.cache.with_name("synthetic-ref-target.json")
        self.cache.rename(target)
        self.cache.symlink_to(target)
        self.command("session", "--tab", "1:1", "--context", "0", code=3)

    def test_cache_requires_complete_ordered_entries_and_exact_types(self):
        self.session_file([URL, "https://second.test/", "https://third.test/"])
        tabs = json.loads(self.command("tabs", "--json").stdout)
        original = json.loads(self.cache.read_text())
        mutations = []
        for field in ("version", "created", "profile", "context", "entries"):
            changed = copy.deepcopy(original)
            del changed[field]
            mutations.append(("missing " + field, changed))
        for field, value in (("version", "1"), ("version", True), ("created", "0"),
                             ("created", False), ("profile", None), ("context", ""),
                             ("context", 0), ("entries", {})):
            changed = copy.deepcopy(original)
            changed[field] = value
            mutations.append(("type/scope " + field, changed))
        # Change an unselected entry, not just the first/selected binding.
        for field in ("ref", "id", "context", "generation"):
            for value in (None, 0, {}, "changed"):
                changed = copy.deepcopy(original)
                changed["entries"][1][field] = value
                mutations.append(("entry " + field, changed))
            changed = copy.deepcopy(original)
            del changed["entries"][1][field]
            mutations.append(("entry missing " + field, changed))
        changed = copy.deepcopy(original)
        changed["entries"][1]["extra"] = "synthetic"
        mutations.append(("entry extra key", changed))
        for label, entries in (("remove", original["entries"][:-1]),
                               ("add", original["entries"] + [original["entries"][-1]]),
                               ("reorder", [original["entries"][0],
                                            original["entries"][2], original["entries"][1]])):
            mutations.append((label, dict(original, entries=entries)))
        for label, changed in mutations:
            with self.subTest(mutation=label):
                self.cache.write_text(json.dumps(changed))
                self.command("cookies", "--tab", tabs[0]["ref"], code=3)
        self.cache.write_text(json.dumps(original))
        self.assertEqual(json.loads(self.command("cookies", "--tab", tabs[0]["ref"],
                                                "--json").stdout)["count"], 4)

    def test_cache_context_is_literal_and_formal_id_has_no_ttl(self):
        tabs = json.loads(self.command("tabs", "--context", "0", "--json").stdout)
        self.command("cookies", "--tab", tabs[0]["ref"], "--context", "00", code=3)
        cache = json.loads(self.cache.read_text())
        self.cache.write_text(json.dumps(dict(cache, created=int(time.time()) - 3600)))
        self.command("cookies", "--tab", tabs[0]["ref"], "--context", "0", code=3)
        self.assertEqual(json.loads(self.command("cookies", "--tab", tabs[0]["id"],
            "--context", "0", "--json").stdout)["count"], 4)
        self.cache.unlink()
        self.command("urls", "--tab", tabs[0]["id"])

    def test_cache_ttl_300_is_inclusive_and_future_is_refused(self):
        tab = json.loads(self.command("tabs", "--json").stdout)[0]
        cache = json.loads(self.cache.read_text())
        # No clock injection into production: accept a measurement only when
        # the entire subprocess ran in the same wall-clock second.
        for age, expected in ((300, 0), (301, 3), (-30, 3)):
            for attempt in range(8):
                while time.time() % 1 > 0.2:
                    time.sleep(0.01)
                now = int(time.time())
                self.cache.write_text(json.dumps(dict(cache, created=now - age)))
                result = subprocess.run([BINARY, "urls", "--profile", str(self.profile),
                    "--tab", tab["ref"]], env=self.env, capture_output=True, text=True, timeout=10)
                if int(time.time()) == now:
                    self.assertEqual(result.returncode, expected, result.stderr)
                    if expected:
                        self.assertEqual(result.stdout, "")
                    break
            else:
                self.fail("Could not measure TTL within one wall-clock second")

    def test_picker_checks_exact_scope_before_cookie_acquisition(self):
        self.db.close()
        (self.profile / "cookies.sqlite").unlink()
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        for label, url, context in (("fragment", URL + "#changed", 0),
                                    ("query", URL + "?changed=1", 0),
                                    ("context", URL, 2), ("generation", URL, 0)):
            with self.subTest(change=label):
                self.session_file()
                code, output, terminal = self.terminal(
                    ["cookies", "--profile", str(self.profile), "--pick", "--json"],
                    [(lambda: self.session_file([url], context=context), b"1\n")])
                self.assertEqual(code, 3, terminal)
                self.assertEqual(output, "")
                for secret in SECRETS:
                    self.assertNotIn(secret, terminal)

    def test_human_headings_and_control_escaping(self):
        self.session_file(title="日本語 🦊\x1b]0;INJECTED\x07\nFAKE\r\t\u0085")
        text = self.command("tabs", "--color", "never").stdout
        self.assertIn("日本語", text)
        self.assertIn("1:1", text)
        self.assertIn("context", text.lower())
        self.assertNotIn("\x1b", text)
        self.assertNotIn("\x07", text)
        self.assertNotIn("\u0085", text)
        self.assertNotIn("\nFAKE", text)
        self.assertNotIn('"timings_ms"', text)
        self.session_file(title="")
        self.assertIn("Title:", self.command("tabs").stdout)
        self.db.execute("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                        ("TEST-ESC\x1b]0;BAD\x07\nFORGED",))
        self.db.commit()
        cookies = self.command("cookies", URL, "--color", "never").stdout
        for label in ("Name", "Value", "Domain", "Path", "Expiry"):
            self.assertIn(label, cookies)
        self.assertNotIn("\x1b", cookies)
        self.assertNotIn("\nFORGED", cookies)
        session = self.command("session", URL).stdout.lower()
        self.assertIn("candidate", session)
        self.assertNotIn("logged in", session)
        self.assertNotIn('"timings_ms"', session)

    def test_url_controls_do_not_forge_lines(self):
        self.session_file([URL + "\nhttps://forged.test/\x1b]0;BAD\x07"])
        text = self.command("urls").stdout
        self.assertEqual(len(text.splitlines()), 1)
        self.assertNotIn("\x1b", text)
        self.assertNotIn("\x07", text)

    def terminal(self, args, actions=(), env=None, stdout_tty=False):
        """Keep data separate from terminal prompts; synchronize each selection."""
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 32, 0, 0))
        attrs = termios.tcgetattr(slave)
        attrs[3] &= ~termios.ECHO
        termios.tcsetattr(slave, termios.TCSANOW, attrs)
        process = subprocess.Popen([BINARY, *args], env=env or self.env,
            stdin=slave, stderr=slave, stdout=slave if stdout_tty else subprocess.PIPE)
        os.close(slave)
        terminal = bytearray()

        def read_prompt():
            deadline = time.monotonic() + 5
            start = len(terminal)
            while b"Number (" not in terminal[start:]:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self.fail("Picker prompt timed out: " + repr(bytes(terminal)))
                ready, _, _ = select.select([master], [], [], remaining)
                if ready:
                    try:
                        chunk = os.read(master, 65536)
                    except OSError as error:
                        if error.errno == errno.EIO:
                            self.fail("Picker exited before prompt: " + repr(bytes(terminal)))
                        raise
                    if not chunk:
                        self.fail("Picker closed before prompt")
                    terminal.extend(chunk)

        try:
            for action in actions:
                read_prompt()
                if isinstance(action, tuple):
                    callback, answer = action
                    callback()
                    os.write(master, answer)
                else:
                    os.write(master, action)
            # Drain the PTY before waiting: long renderers must not deadlock.
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                ready, _, _ = select.select([master], [], [], 0.05)
                if ready:
                    try:
                        chunk = os.read(master, 65536)
                    except OSError as error:
                        if error.errno == errno.EIO:
                            break
                        raise
                    if not chunk:
                        break
                    terminal.extend(chunk)
                elif process.poll() is not None:
                    break
            output, _ = process.communicate(timeout=2)
            return process.returncode, (output or b"").decode(), terminal.decode()
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=2)
            os.close(master)

    def test_color_tty_environment_and_explicit_overrides(self):
        args = ["tabs", "--profile", str(self.profile)]
        for mode, changes, colored in (
            ("auto", {}, True), ("auto", {"NO_COLOR": "1"}, False),
            ("auto", {"NO_COLOR": ""}, True), ("auto", {"TERM": "dumb"}, False),
            ("always", {"NO_COLOR": "1", "TERM": "dumb"}, True),
            ("never", {}, False)):
            with self.subTest(mode=mode, changes=changes):
                code, _, terminal = self.terminal(args + ["--color", mode],
                    env=dict(self.env, **changes), stdout_tty=True)
                self.assertEqual(code, 0, terminal)
                self.assertEqual(bool(ANSI.search(terminal)), colored)
        self.assertNotIn("\x1b", self.run_cli(*args).stdout)
        self.assertRegex(self.run_cli(*args, "--color", "always").stdout, ANSI)

    def test_machine_and_output_files_are_always_ansi_free(self):
        for command, target in (("tabs", ()), ("urls", ()),
                                ("cookies", (URL,)), ("session", (URL,))):
            for format in ("json", "ndjson"):
                text = self.command(command, *target, "--color", "always", "--format", format).stdout
                self.assertNotIn("\x1b", text)
                json.loads(text)
            code, _, terminal = self.terminal(
                [command, "--profile", str(self.profile), *target, "--json", "--color", "always"],
                stdout_tty=True)
            self.assertEqual(code, 0, terminal)
            self.assertNotIn("\x1b", terminal)
            json.loads(terminal)
            output = self.root / (command + ".txt")
            self.command(command, *target, "--color", "always", "--output", str(output))
            self.assertNotIn("\x1b", output.read_text())
            self.assertEqual(output.stat().st_mode & 0o777, 0o600)
        text = self.command("session", URL, "--json", "--redact").stdout
        for secret in (*SECRETS, str(self.profile), URL):
            self.assertNotIn(secret, text)

    def test_picker_success_cancel_eof_and_non_tty(self):
        args = ["session", "--profile", str(self.profile), "--pick", "--json"]
        code, output, terminal = self.terminal(args, [b"1\n"])
        self.assertEqual(code, 0, terminal)
        self.assertEqual(json.loads(output)["count"], 3)
        for secret in SECRETS:
            self.assertNotIn(secret, terminal)
        for choice in (b"q\n", b"\n", b"\x04", b"999\n"):
            code, output, terminal = self.terminal(args, [choice])
            self.assertNotEqual(code, 0)
            self.assertEqual(output, "")
            for secret in SECRETS:
                self.assertNotIn(secret, terminal)
        result = self.run_cli(*args, code=2)
        self.assertIn("TTY", result.stderr)

    def test_picker_cancel_reads_only_metadata(self):
        self.db.close()
        (self.profile / "cookies.sqlite").unlink()
        os.mkfifo(self.profile / "cookies.sqlite", 0o600)
        code, output, terminal = self.terminal(
            ["cookies", "--profile", str(self.profile), "--pick"], [b"q\n"])
        self.assertNotEqual(code, 0)
        self.assertEqual(output, "")
        self.assertIn("metadata", terminal.lower())

    def test_picker_profile_selection_and_snapshot_revalidation(self):
        self.registry([False, False])
        code, output, terminal = self.terminal(["cookies", "--pick", "--json"], [b"1\n", b"1\n"])
        self.assertEqual(code, 0, terminal)
        self.assertEqual(json.loads(output)["count"], 4)
        self.assertIn("profile", terminal.lower())
        self.assertIn("tab", terminal.lower())

        def change_snapshot():
            self.session_file([URL + "/replaced"])

        # Mutate metadata and supply the answer at the same prompt.
        code, output, terminal = self.terminal(
            ["session", "--profile", str(self.profile), "--pick", "--json"],
            [(change_snapshot, b"1\n")])
        self.assertEqual(code, 3, terminal)
        self.assertEqual(output, "")
        for secret in SECRETS:
            self.assertNotIn(secret, terminal)


if __name__ == "__main__":
    unittest.main(verbosity=2)

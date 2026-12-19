#!/usr/bin/env python3
"""Synthetic Firefox end-to-end PTY tests (Linux and Darwin stdlib only)."""
import errno
import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest
from unittest.mock import patch

# test_cli consumes the executable argument, but does not run its unittest suite.
from fixtures import fixture, mozlz4
from test_cli import BINARY


ANSI = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07]*(?:\x07|\x1b\\))")
SGR = re.compile(rb"\x1b\[[0-9;]*m")
SECRETS = (b"TEST-SESSION-ONLY", b"TEST-CSRF-ONLY", b"TEST-AUTH-ONLY",
           b"TEST-PREFERENCE", b"TEST-OTHER-SITE")
FRAME = b"\x1b[H\x1b[2J"


def terminal_attributes(descriptor):
    # Darwin sets PENDIN when ICANON is restored, even for an empty input queue.
    # FIONREAD runs the kernel's pending-input processing without consuming data;
    # compare every termios field after that, rather than masking flag changes.
    fcntl.ioctl(descriptor, termios.FIONREAD, struct.pack("i", 0))
    return termios.tcgetattr(descriptor)


class Terminal:
    """Own one process and retain a slave descriptor to verify exact restoration."""

    def __init__(self, command, env, rows=100, columns=180):
        self.master, self.slave = pty.openpty()
        # The master belongs only to the harness; do not change the slave's
        # shared file status flags or the TUI's stdin mode.
        os.set_blocking(self.master, False)
        self.saved = terminal_attributes(self.slave)
        self.resize(rows, columns, notify=False)
        self.raw = bytearray()
        self.total = 0
        self.eof = False
        self.split_trace = None
        self.process = subprocess.Popen(command, stdin=self.slave, stdout=self.slave,
                                        stderr=self.slave, env=env, start_new_session=True,
                                        close_fds=True)

    def resize(self, rows, columns, notify=True):
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, columns, 0, 0))
        if notify:
            self.process.send_signal(signal.SIGWINCH)

    def read(self, timeout):
        if self.eof:
            return
        requested = max(0, timeout)
        started = time.monotonic()
        ready = bool(select.select([self.master], [], [], requested)[0])
        selected = time.monotonic()
        sample = [round(requested * 1000, 3), round((selected - started) * 1000, 3),
                  ready, 0, 0]
        if self.split_trace is not None and len(self.split_trace["waits_ms"]) < 32:
            self.split_trace["waits_ms"].append(sample)
        if not ready:
            return
        try:
            chunk = os.read(self.master, 65536)
        except (BlockingIOError, InterruptedError):
            return
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            chunk = b""
        sample[3:] = [round((time.monotonic() - selected) * 1000, 3), len(chunk)]
        if not chunk:
            self.eof = True
            return
        self.total += len(chunk)
        if self.total > 1024 * 1024:
            raise AssertionError("PTY output exceeded the 1 MiB test bound")
        self.raw.extend(chunk)

    @property
    def screen(self):
        frame = bytes(self.raw).rsplit(FRAME, 1)[-1]
        # Cursor-addressed rows remain distinct when checking selection markers.
        frame = re.sub(rb"\x1b\[[0-9]+;[0-9]+H", b"\n", frame)
        return ANSI.sub(b"", frame).decode("utf-8", "replace")

    def expect(self, predicate, description, timeout=8):
        deadline = time.monotonic() + timeout
        while True:
            if predicate(self.screen):
                return self.screen
            remaining = deadline - time.monotonic()
            if remaining <= 0 or self.eof:
                # Never include captured terminal output in failure diagnostics.
                diagnostic = ""
                if self.split_trace is not None:
                    diagnostic = "; split timing/state=" + self.split_diagnostic()
                raise AssertionError("Timed out waiting for " + description + diagnostic)
            self.read(remaining)

    def ready(self, text):
        return self.expect(lambda screen: text in screen and "[idle]" in screen
                           and "Candidates only; extraction is not authentication." in screen,
                           "idle " + text)

    def send(self, keys):
        self.split_trace = None
        self.raw.clear()
        self.write(keys)

    def write(self, keys, timeout=8):
        """Send every byte while draining output, even under PTY backpressure."""
        deadline = time.monotonic() + timeout
        sent = 0
        while sent < len(keys):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or self.eof:
                raise AssertionError("PTY send incomplete: sent=" + str(sent)
                                     + " total=" + str(len(keys)) + " eof=" + str(self.eof))
            try:
                readable, writable, _ = select.select([self.master], [self.master], [], remaining)
            except InterruptedError:
                continue
            if readable:
                self.read(0)
            if writable and not self.eof:
                try:
                    count = os.write(self.master, memoryview(keys)[sent:])
                except (BlockingIOError, InterruptedError):
                    continue
                except OSError as error:
                    raise AssertionError("PTY send failed: errno=" + str(error.errno)
                                         + " sent=" + str(sent)) from None
                if count <= 0:
                    raise AssertionError("PTY send made no progress: sent=" + str(sent))
                sent += count

    def split_diagnostic(self):
        # Only fixed synthetic browser-menu predicates and numeric timings/counts.
        # Never serialize a terminal frame, title, URL, profile or arbitrary input.
        screen = self.screen
        return json.dumps(dict(self.split_trace, state={
            "frames": bytes(self.raw).count(FRAME),
            "browser_menu": "Choose a browser" in screen,
            "firefox_selected": bool(re.search(r"> [^\r\n]*Firefox", screen)),
            "chrome_selected": bool(re.search(r"> [^\r\n]*Google Chrome", screen)),
            "idle": "[idle]" in screen,
            "exited": self.process.poll() is not None,
        }), sort_keys=True)

    def split_arrow(self, final, interval=0.015, prefix=b"["):
        self.raw.clear()
        self.split_trace = {"writes_ms": [], "pending_bytes": [], "waits_ms": [],
                            "interval_ms": interval * 1000}
        started = time.monotonic()

        def write(fragment):
            self.write(fragment)
            self.split_trace["writes_ms"].append(round((time.monotonic() - started) * 1000, 3))
            pending = fcntl.ioctl(self.slave, termios.FIONREAD, struct.pack("i", 0))
            self.split_trace["pending_bytes"].append(struct.unpack("i", pending)[0])

        write(b"\x1b")
        for fragment in (prefix, final):
            # Short split input checks controller integration, not wall-clock
            # deadline accuracy (covered deterministically by test_tui_input.c).
            deadline = time.monotonic() + interval
            while (remaining := deadline - time.monotonic()) > 0:
                time.sleep(remaining)
            write(fragment)
        # Sending is duplex; expect() handles any later redraws.
        self.read(0)

    def finish(self, code):
        deadline = time.monotonic() + 5
        while self.process.poll() is None and time.monotonic() < deadline:
            self.read(min(0.1, deadline - time.monotonic()))
        if self.process.poll() is None:
            raise AssertionError("TUI did not terminate within five seconds")
        while select.select([self.master], [], [], 0)[0] and not self.eof:
            self.read(0)
        if self.process.returncode != code:
            raise AssertionError("Unexpected TUI exit status: " + str(self.process.returncode))
        restored = terminal_attributes(self.slave)
        if restored != self.saved:
            names = ("iflag", "oflag", "cflag", "lflag", "ispeed", "ospeed", "cc")
            changed = [name for name, before, after in zip(names, self.saved, restored)
                       if before != after]
            raise AssertionError("TUI did not restore the original terminal attributes: "
                                 + ", ".join(changed))

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=1)
            except subprocess.TimeoutExpired:
                # This process group was created exclusively for this test.
                try:
                    os.killpg(self.process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
        self.process.wait(timeout=5)
        os.close(self.master)
        os.close(self.slave)


class TUI(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="seshpeek-tui-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.profile = self.root / "profile"
        db = fixture(self.profile)
        db.close()
        self.snapshot = self.profile / "sessionstore-backups" / "recovery.jsonlz4"
        self.session = {"windows": [{"tabs": [
            {"entries": [{"url": "https://example.test/app/page?private=TEST-QUERY",
                           "title": "Fixture\x1b[2J"}], "index": 1, "userContextId": 0},
            {"entries": [{"url": "https://other.test/second", "title": "Second fixture"}],
             "index": 1, "userContextId": 0}]}]}
        self.snapshot.write_bytes(mozlz4(self.session))
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("BSESS_", "SESHPEEK_"))}
        self.env.update(HOME=str(self.root), TMPDIR=str(self.root), TERM="xterm-256color",
                        XDG_CONFIG_HOME=str(self.root / "config"),
                        XDG_DATA_HOME=str(self.root / "data"),
                        XDG_CACHE_HOME=str(self.root / "cache"),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))
        self.env.pop("XDG_RUNTIME_DIR", None)
        self.env.pop("NO_COLOR", None)

    def start(self, *args, env=None, binary=BINARY, explicit=True, direct=False):
        command = [binary] + ([] if direct else ["tui"])
        if explicit:
            command += ["--profile", str(self.profile)]
        terminal = Terminal(command + list(args), env or self.env)
        self.addCleanup(terminal.close)
        return terminal

    def assert_hidden(self, terminal):
        for secret in SECRETS:
            self.assertFalse(secret in terminal.raw, "Secret appeared without explicit reveal")

    def scroll_to(self, terminal, text, forbidden=(b"TEST-OTHER-SITE",)):
        for _ in range(80):
            for value in forbidden:
                self.assertFalse(value in terminal.raw, "Extraction crossed the selected tab scope")
            if text in terminal.screen:
                return
            terminal.send(b"jjjj")
            terminal.ready("Result [VALUES VISIBLE]")
        self.fail("Expected synthetic value was absent after scrolling the result")

    def tabs(self, terminal):
        terminal.ready("Tabs:")
        terminal.expect(lambda screen: "Fixture\\x1b[2J" in screen and "Second fixture" in screen,
                        "synthetic tab metadata")
        self.assert_hidden(terminal)

    def discovery_roots(self):
        return (self.root / ".mozilla" / "firefox",
                self.root / "Library" / "Application Support" / "Firefox")

    def install_discovery(self):
        for root in self.discovery_roots():
            root.mkdir(parents=True)
            (root / "profiles.ini").write_text(
                "[Profile0]\nName=Synthetic PTY\nIsRelative=0\nPath=" + str(self.profile) + "\nDefault=1\n")

    def actions(self, terminal):
        terminal.ready("Choose extraction item")
        terminal.expect(lambda s: all(item in s for item in
                        ("Tab details", "Session candidates", "Cookies")), "extraction choices")
        self.assert_hidden(terminal)

    def back_to_tabs(self, terminal):
        terminal.send(b"h")
        self.actions(terminal)
        terminal.send(b"h")
        self.tabs(terminal)

    def block_discovery(self):
        for root in self.discovery_roots():
            root.mkdir(parents=True)
            path = root / "profiles.ini"
            os.mkfifo(path, 0o600)
            # Keep an owned writer open: the real CLI blocks reading this empty
            # synthetic INI, rather than depending on filesystem timing or locks.
            descriptor = os.open(path, os.O_RDWR | os.O_NONBLOCK)
            self.addCleanup(os.close, descriptor)

    def backend_pids(self, terminal):
        # Both Darwin and Linux ps support numeric-only pid/ppid output. Never
        # inspect command lines, environment variables, or unrelated profile data.
        result = subprocess.run(["ps", "-axo", "pid=,ppid="], capture_output=True,
                                text=True, timeout=2, check=True)
        return [int(fields[0]) for line in result.stdout.splitlines()
                if len(fields := line.split()) == 2
                and int(fields[1]) == terminal.process.pid]

    def backend_pid(self, terminal):
        children = self.backend_pids(terminal)
        self.assertEqual(len(children), 1, "Expected one owned, blocked backend child")
        return children[0]

    def assert_reaped(self, pid):
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        self.fail("Owned backend child still exists after cancellation or exit")

    def test_hjkl_enter_arrows_help_and_metadata_only_details(self):
        t = self.start()
        self.tabs(t)
        for down, up in ((b"j", b"k"), (b"\x1b[B", b"\x1b[A")):
            t.send(down)
            t.expect(lambda s: re.search(r"> [^\r\n]*Second fixture", s), "second tab selected")
            t.send(up)
            t.expect(lambda s: re.search(r"> [^\r\n]*Fixture\\x1b", s), "first tab selected")
        t.split_arrow(b"B")
        t.expect(lambda s: re.search(r"> [^\r\n]*Second fixture", s), "split Down arrow")
        t.split_arrow(b"A")
        t.expect(lambda s: re.search(r"> [^\r\n]*Fixture\\x1b", s), "split Up arrow")
        t.send(b"?")
        t.ready("Help / key bindings")
        t.send(b"?")
        self.tabs(t)
        for select_key, back_key in ((b"l", b"h"), (b"\r", b"\x1b[D"),
                                     (b"\x1b[C", b"h")):
            t.send(select_key)
            self.actions(t)
            t.send(select_key)
            t.ready("Result [REDACTED]")
            t.expect(lambda s: '"title"' in s and '"url"' in s, "selected tab metadata JSON")
            self.assert_hidden(t)
            t.send(b"v")
            t.expect(lambda s: "Use s or c before revealing values" in s,
                     "metadata details cannot reveal secrets")
            self.assert_hidden(t)
            t.send(back_key)
            self.actions(t)
            t.send(back_key)
            self.tabs(t)
        t.send(b"q")
        t.finish(0)

    def test_split_ss3_arrows_and_page_navigation_controller(self):
        t = self.start(explicit=False)
        t.ready("Choose a browser")
        # The former 100+100 ms timing regression now lives in test_tui_input.c
        # with explicit times. Keep real PTY/controller integration here.
        t.split_arrow(b"B", prefix=b"O")
        t.expect(lambda s: re.search(r"> [^\r\n]*Google Chrome", s), "split SS3 Down arrow")
        t.split_arrow(b"A", prefix=b"O")
        t.expect(lambda s: re.search(r"> [^\r\n]*Firefox", s), "split SS3 Up arrow")
        t.send(b"\x1b[6~")
        t.expect(lambda s: re.search(r"> [^\r\n]*Google Chrome", s), "Page Down controller")
        t.send(b"\x1b[5~")
        t.expect(lambda s: re.search(r"> [^\r\n]*Firefox", s), "Page Up controller")
        t.send(b"?")
        t.ready("Help / key bindings")
        t.send(b"\x1b[6~?")
        t.ready("Choose a browser")
        t.expect(lambda s: re.search(r"> [^\r\n]*Firefox", s), "help blocks page navigation")
        t.send(b"q")
        t.finish(0)

    def test_termios_round_trip_settles_kernel_pending_input(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        saved = terminal_attributes(slave)
        raw = saved.copy()
        raw[6] = saved[6].copy()
        raw[3] &= ~(termios.ICANON | termios.ECHO | termios.ISIG | termios.IEXTEN)
        raw[0] &= ~(termios.IXON | termios.ICRNL)
        raw[6][termios.VMIN] = raw[6][termios.VTIME] = 0
        try:
            termios.tcsetattr(slave, termios.TCSANOW, raw)
        finally:
            termios.tcsetattr(slave, termios.TCSANOW, saved)
        immediate = termios.tcgetattr(slave)
        if immediate != saved:
            # Record only terminal flags, never captured TUI/profile output.
            deltas = [name + "=" + hex(before ^ after)
                      for name, before, after in zip(
                          ("iflag", "oflag", "cflag", "lflag"), saved[:4], immediate[:4])
                      if before != after]
            print("Kernel termios round-trip flag deltas before FIONREAD: "
                  + ", ".join(deltas), flush=True)
        self.assertEqual(terminal_attributes(slave), saved,
                         "Kernel-only termios round trip changed terminal attributes")

    def test_metadata_details_do_not_require_cookie_database(self):
        (self.profile / "cookies.sqlite").rename(self.profile / "cookies.unavailable")
        t = self.start()
        self.tabs(t)
        t.send(b"l")
        self.actions(t)
        t.send(b"l")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"title"' in s and '"url"' in s, "metadata without cookie database")
        t.send(b"v")
        t.expect(lambda s: "Use s or c before revealing values" in s,
                 "metadata reveal refusal without cookie database")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_session_cookies_explicit_reveal_and_scope_reset(self):
        t = self.start()
        self.tabs(t)
        t.send(b"v")
        t.ready("Tabs:")
        self.assert_hidden(t)
        for key, field in ((b"s", '"sessions"'), (b"c", '"cookies"')):
            t.send(key)
            t.ready("Result [REDACTED]")
            t.expect(lambda s: field in s, "real extraction result envelope")
            self.assert_hidden(t)
            t.send(b"v")
            t.ready("Result [VALUES VISIBLE]")
            self.scroll_to(t, "TEST-SESSION-ONLY")
            self.assertFalse(b"TEST-OTHER-SITE" in t.raw, "Extraction crossed the selected tab scope")
            t.send(b"v")
            t.ready("Result [REDACTED]")
            self.assert_hidden(t)
            self.back_to_tabs(t)
        t.send(b"r")
        self.tabs(t)
        t.send(b"s")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"r")
        self.tabs(t)
        t.send(b"q")
        t.finish(0)

    def test_discovered_profile_enter_and_l(self):
        self.install_discovery()
        for key in (b"\r", b"l"):
            with self.subTest(key=key):
                t = self.start("--browser", "firefox", explicit=False)
                t.ready("Profiles / managed instances")
                t.expect(lambda s: "Synthetic PTY" in s, "private discovered Firefox profile")
                self.assert_hidden(t)
                t.send(key)
                self.tabs(t)
                t.send(b"h")
                t.ready("Profiles / managed instances")
                self.assert_hidden(t)
                t.send(b"q")
                t.finish(0)

    def test_stale_generation_blocks_extraction(self):
        t = self.start()
        self.tabs(t)
        self.session["windows"][0]["tabs"][0]["entries"][0]["url"] = "https://other.test/changed"
        self.snapshot.write_bytes(mozlz4(self.session))
        t.send(b"c")
        t.expect(lambda s: "[idle]" in s and re.search(r"stale|changed|refresh|snapshot", s, re.I)
                 and re.search(r"error|failed|stale|changed", s, re.I), "stale-scope rejection")
        self.assert_hidden(t)
        t.send(b"v")
        t.expect(lambda s: "[idle]" in s, "safe reveal after failed extraction")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_selected_known_context_is_forwarded_without_context_option(self):
        self.session["windows"][0]["tabs"][0]["userContextId"] = 2
        self.snapshot.write_bytes(mozlz4(self.session))
        t = self.start()
        self.tabs(t)
        t.send(b"c")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        self.assertNotIn(b"TEST-OTHER-CONTAINER", t.raw)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-OTHER-CONTAINER", forbidden=SECRETS)
        t.send(b"q")
        t.finish(0)

    def test_explicit_url_target_does_not_bind_stale_real_tab(self):
        t = self.start()
        self.tabs(t)
        # A typed URL is a new explicit scope, not authorization from the old
        # tab selection or its cache/generation. The old formal ID is now stale.
        self.session["windows"][0]["tabs"][0]["entries"][0]["url"] = "https://other.test/changed"
        self.snapshot.write_bytes(mozlz4(self.session))
        t.send(b"u")
        t.ready("Enter URL scope")
        t.send(b"https://example.test/app/page\r")
        t.ready("Explicit URL scope")
        t.send(b"ll")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"url"' in s and "Explicit URL scope" in s,
                 "explicit URL metadata")
        self.assertNotIn('"generation"', t.screen)
        t.send(b"c")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"q")
        t.finish(0)

    def test_url_editor_validation_editing_arrows_cancel_and_scope(self):
        t = self.start()
        self.tabs(t)
        t.send(b"u")
        t.ready("Enter URL scope")
        for invalid in (b"", b"not-a-url", b"file:///synthetic", b"https://user:pass@example.test/"):
            t.send(b"\x15" + invalid + b"\r")
            t.ready("Invalid URL")
            self.assertEqual(self.backend_pids(t), [], "Invalid URL started extraction")
        t.send(b"\x15https://example.test/app/qhb")
        def url_frame(s, suffix):
            # Do not send the next batch or signal in the middle of a draw.
            return ("\nURL> https://example.test/app/" + suffix + "\n" in s
                    and "Candidates only; extraction is not authentication." in s)

        t.expect(lambda s: url_frame(s, "qhb"), "literal command characters")
        # A literal sentinel acknowledges consumption of every preceding arrow.
        # SIGWINCH is asynchronous and cannot acknowledge queued input.
        t.send(b"\x1b[A\x1b[B\x1b[C\x1b[D\x1bOA\x1bOB\x1bOC\x1bOD\x1b[5~\x1b[6~Z")
        t.expect(lambda s: url_frame(s, "qhbZ"), "arrows do not become URL characters")
        t.send(b"\x7f")
        t.expect(lambda s: url_frame(s, "qhb"), "remove arrow acknowledgement sentinel")
        t.send("界".encode())
        t.expect(lambda s: url_frame(s, "qhb界"), "UTF-8 URL input")
        t.send(b"\x7f")
        t.expect(lambda s: url_frame(s, "qhb"), "Backspace deletes a UTF-8 unit")
        t.send(b"\x15https://example.test/app/page\r")
        t.ready("Explicit URL scope")
        t.send(b"s")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"u")
        t.ready("Enter URL scope")
        self.assert_hidden(t)
        t.send(b"\x15https://other.test/edited\x1b")
        t.ready("URL entry canceled")
        t.expect(lambda s: "https://example.test/app/page" in s
                 and "other.test/edited" not in s, "cancel preserves committed scope")
        t.send(b"b")
        t.ready("Choose a browser")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_url_editor_bound_and_control_exit_restore_terminal(self):
        for control, code in ((b"\x03", 130), (b"\x04", 0), (signal.SIGTERM, 143)):
            with self.subTest(control=control):
                t = self.start()
                self.tabs(t)
                t.send(b"u")
                t.ready("Enter URL scope")
                t.send(b"x" * 4097)
                t.ready("URL input limit is 4096 bytes")
                t.send(b"\x15https://example.test/\r")
                t.ready("Explicit URL scope")
                t.send(b"u")
                t.ready("Enter URL scope")
                t.resize(12, 35)
                t.expect(lambda s: "Ctrl-C quit" in s, "URL editor narrow-terminal notice")
                if isinstance(control, int):
                    t.process.send_signal(control)
                else:
                    t.send(control)
                t.finish(code)

    def test_terminal_send_partial_writes_and_duplex_backpressure(self):
        # This helper must finish writing more than the PTY output capacity
        # before reading any input. A blocking input-only sender can deadlock
        # against it. All data is fixed synthetic bytes, never a browser profile.
        helper = r'''
import os, termios, tty
saved = termios.tcgetattr(0)
def output(data):
    while data:
        data = data[os.write(1, data):]
try:
    tty.setraw(0)
    output(b"SYNTHETIC-READY")
    output(b"z" * 262144)
    remaining = 65536
    while remaining:
        data = os.read(0, min(4096, remaining))
        if not data or data != b"x" * len(data):
            raise SystemExit(1)
        remaining -= len(data)
    output(b"SYNTHETIC-ACK")
finally:
    termios.tcsetattr(0, termios.TCSANOW, saved)
'''
        t = Terminal([sys.executable, "-c", helper], self.env)
        self.addCleanup(t.close)
        t.expect(lambda s: "SYNTHETIC-READY" in s, "synthetic helper ready")
        self.assertFalse(os.get_blocking(t.master), "PTY master must be nonblocking")
        self.assertTrue(os.get_blocking(t.slave), "Harness changed the child stdin file flags")
        real_write = os.write
        calls = 0
        accepted = 0

        def short_write(descriptor, data):
            nonlocal calls, accepted
            self.assertEqual(descriptor, t.master)
            calls += 1
            if calls == 1:
                raise InterruptedError(errno.EINTR, "synthetic interrupt")
            if calls == 2:
                raise BlockingIOError(errno.EAGAIN, "synthetic backpressure")
            count = real_write(descriptor, data[:127])
            accepted += count
            return count

        t.raw.extend(b"SYNTHETIC-STALE")
        before = t.total
        with patch("os.write", new=short_write):
            t.send(b"x" * 65536)
        self.assertEqual(accepted, 65536, "Partial writes lost input bytes")
        self.assertGreater(calls, 2, "Injected write retries were not exercised")
        self.assertGreater(t.total, before, "Sender did not drain helper output")
        self.assertFalse(b"SYNTHETIC-STALE" in t.raw, "send did not clear the previous capture")
        t.expect(lambda s: "SYNTHETIC-ACK" in s, "all synthetic helper bytes acknowledged")
        t.finish(0)

    def test_chrome_discovery_url_metadata_fifo_and_explicit_url(self):
        config_root = self.root / "chrome-config"
        root = config_root / ("Chrome" if sys.platform == "darwin" else "google-chrome")
        profile = root / "Default"
        profile.mkdir(parents=True)
        (root / "Local State").write_text(json.dumps({"profile": {"info_cache": {
            "Default": {"name": "Synthetic Chrome PTY"}}}}))
        (profile / "Preferences").write_text(json.dumps({"profile": {"name": "Synthetic Chrome PTY"}}))
        (profile / "Network").mkdir()
        os.mkfifo(profile / "Network" / "Cookies", 0o600)
        env = dict(self.env, PATH="/no-browser-or-http-executable",
                   CHROME_CONFIG_HOME=str(config_root))
        t = self.start(explicit=False, env=env)
        t.ready("Choose a browser")
        t.send(b"j\r")
        t.ready("Profiles / managed instances")
        t.expect(lambda s: "Synthetic Chrome PTY" in s, "Chrome local profile discovery")
        t.send(b"\r")
        t.ready("Enter URL scope")
        t.send(b"\x1b")
        t.ready("URL entry canceled")
        t.send(b"\r")
        t.ready("Enter URL scope")
        t.send(b"https://example.test/app/page\r")
        t.ready("Explicit URL scope")
        t.send(b"\r")
        self.actions(t)
        t.send(b"\r")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"url"' in s and "Explicit URL scope" in s,
                 "Chrome metadata with FIFO cookie store")
        self.assert_hidden(t)
        (profile / "Network" / "Cookies").unlink()
        with sqlite3.connect(profile / "Network" / "Cookies") as db:
            db.executescript("""
                CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
                INSERT INTO meta VALUES('version','24');
                CREATE TABLE cookies(name TEXT, value TEXT, host_key TEXT, path TEXT,
                    expires_utc INTEGER, is_secure INTEGER, is_httponly INTEGER,
                    has_expires INTEGER, is_persistent INTEGER, samesite INTEGER,
                    top_frame_site_key TEXT, has_cross_site_ancestor INTEGER,
                    encrypted_value BLOB);
            """)
            db.executemany("INSERT INTO cookies VALUES(?,?,?,?,0,1,1,0,0,1,'',0,X'')",
                           [("sessionid", "TEST-SESSION-ONLY", "example.test", "/app"),
                            ("sessionid", "TEST-OTHER-SITE", "other.test", "/")])
        for key, field in ((b"s", '"sessions"'), (b"c", '"cookies"')):
            t.send(key)
            t.ready("Result [REDACTED]")
            t.expect(lambda s: field in s, "Chrome scoped extraction without OS key")
            self.assert_hidden(t)
            t.send(b"v")
            t.ready("Result [VALUES VISIBLE]")
            self.scroll_to(t, "TEST-SESSION-ONLY")
            t.send(b"e")
            self.actions(t)
            self.assert_hidden(t)
        t.send(b"hh")
        t.ready("Profiles / managed instances")
        t.send(b"\r")
        t.ready("Enter URL scope")
        t.expect(lambda s: "URL> " in s and "https://example.test/app/page" not in s,
                 "profile back discards typed URL")
        t.send(b"\x04")
        t.finish(0)
        t = self.start("--browser", "chrome", "--profile", str(profile),
                       "--backend", "offline", "--url", "https://example.test/app/page",
                       explicit=False, env=env)
        t.ready("Explicit URL scope")
        t.send(b"\r\r")
        t.ready("Result [REDACTED]")
        t.send(b"u")
        t.ready("Enter URL scope")
        t.send(b"\x15https://other.test/edited\r")
        t.ready("Explicit URL scope")
        t.send(b"h")
        t.ready("Profiles / managed instances")
        t.send(b"\r")
        t.ready("Explicit URL scope")
        t.expect(lambda s: "https://example.test/app/page" in s
                 and "other.test/edited" not in s, "profile back discards owned URL, not argv URL")
        t.send(b"q")
        t.finish(0)

    def test_browser_scope_item_flow_and_nested_back(self):
        self.install_discovery()
        t = self.start(explicit=False)
        t.ready("Choose a browser")
        t.expect(lambda s: "Firefox" in s and "Google Chrome" in s, "browser choices")
        self.assertEqual(self.backend_pids(t), [], "Browser menu started backend discovery")
        t.send(b"j")
        t.expect(lambda s: re.search(r"> [^\r\n]*Google Chrome", s), "Chrome choice selected")
        t.send(b"k")
        t.expect(lambda s: re.search(r"> [^\r\n]*Firefox", s), "Firefox choice selected")
        t.send(b"\r")
        t.ready("Profiles / managed instances")
        t.expect(lambda s: "Synthetic PTY" in s, "selected browser's synthetic profile")
        self.assert_hidden(t)
        t.send(b"l")
        self.tabs(t)
        t.send(b"\r")
        self.actions(t)
        t.send(b"l")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"title"' in s and '"url"' in s, "metadata item result")
        self.back_to_tabs(t)
        t.send(b"h")
        t.ready("Profiles / managed instances")
        t.send(b"h")
        t.ready("Choose a browser")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_action_menu_preserves_second_tab_scope_and_clears_values(self):
        t = self.start()
        self.tabs(t)
        t.send(b"j")
        t.expect(lambda s: re.search(r"> [^\r\n]*Second fixture", s), "second tab scope")
        t.send(b"l")
        self.actions(t)
        t.send(b"l")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"title"' in s and "Second fixture" in s
                 and "https://other.test/second" in s, "second tab metadata item")
        self.assert_hidden(t)
        forbidden = (b"TEST-SESSION-ONLY", b"TEST-CSRF-ONLY", b"TEST-AUTH-ONLY", b"TEST-PREFERENCE")
        for movement, choice, field in ((b"j", "Session candidates", '"sessions"'),
                                         (b"\x1b[B\x1b[B", "Cookies", '"cookies"')):
            t.send(b"h")
            self.actions(t)
            t.send(movement)
            t.expect(lambda s: re.search(r"> [^\r\n]*" + choice, s), "selected extraction item")
            t.send(b"\r")
            t.ready("Result [REDACTED]")
            t.expect(lambda s: field in s, "chosen extraction JSON envelope")
            self.assert_hidden(t)
            t.send(b"v")
            t.ready("Result [VALUES VISIBLE]")
            self.scroll_to(t, "TEST-OTHER-SITE", forbidden=forbidden)
        self.back_to_tabs(t)
        t.expect(lambda s: re.search(r"> [^\r\n]*Second fixture", s), "back preserves chosen tab")
        t.send(b"k")
        t.expect(lambda s: re.search(r"> [^\r\n]*Fixture\\x1b", s), "first tab scope restored")
        t.send(b"e")
        self.actions(t)
        t.send(b"jl")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"e")
        self.actions(t)
        t.send(b"jl")
        t.ready("Result [REDACTED]")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"b")
        t.ready("Choose a browser")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Use s or c before revealing values")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_browser_choice_defers_fifo_discovery_and_b_cancels(self):
        self.block_discovery()
        t = self.start("--timeout-ms", "5000", explicit=False)
        t.ready("Choose a browser")
        self.assertEqual(self.backend_pids(t), [], "Discovery started before browser selection")
        t.send(b"l")
        t.expect(lambda s: "[working...]" in s and "Loading metadata" in s,
                 "discovery starts only after browser selection")
        child = self.backend_pid(t)
        t.send(b"b")
        t.ready("Choose a browser")
        self.assert_reaped(child)
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def direct_entry_flow(self, binary):
        self.install_discovery()
        t = self.start(binary=str(binary), explicit=False, direct=True)
        t.ready("Choose a browser")
        self.assertEqual(self.backend_pids(t), [], "Direct entry started premature discovery")
        t.send(b"l")
        t.ready("Profiles / managed instances")
        t.expect(lambda s: "Synthetic PTY" in s, "direct-entry backend profile discovery")
        t.send(b"l")
        self.tabs(t)
        t.send(b"l")
        self.actions(t)
        t.send(b"jl")
        t.ready("Result [REDACTED]")
        t.expect(lambda s: '"sessions"' in s, "direct-entry backend extraction JSON")
        self.assert_hidden(t)
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, "TEST-SESSION-ONLY")
        t.send(b"q")
        t.finish(0)

    def test_direct_seshui_alias_menu_extraction_and_completion(self):
        # Preserve argv[0]: resolving this symlink would silently test seshpeek.
        alias = Path(BINARY).parent / "seshui"
        self.assertTrue(alias.exists(), "The build did not create the seshui entrypoint")
        result = subprocess.run([str(alias), "__complete", "--pro"], env=self.env,
                                capture_output=True, text=True, timeout=8)
        self.assertEqual(result.returncode, 0)
        self.assertIn("--profile", result.stdout.splitlines())
        self.assertNotIn("--json", result.stdout.splitlines())
        self.assertFalse(b"\x1b" in result.stdout.encode() + result.stderr.encode())
        self.direct_entry_flow(alias)

    def test_private_elf_named_seshui_does_not_recurse_into_tui(self):
        executable = self.root / "seshui"
        shutil.copy2(BINARY, executable)
        # The backend must override argv[0] even when the actual ELF is named
        # seshui, not merely when that name is an alias to another executable.
        self.direct_entry_flow(executable)

    def test_installed_symlink_entrypoints_preserve_invocation_directory(self):
        prefix = self.root / "synthetic-install"
        payload = prefix / "share" / "seshpeek" / "synthetic-version" / "seshpeek"
        payload.parent.mkdir(parents=True)
        shutil.copy2(BINARY, payload)
        bindir = prefix / "bin"
        bindir.mkdir()
        for name in ("seshpeek", "seshui"):
            (bindir / name).symlink_to(payload)
        invoked = bindir / "seshpeek"
        # Exercise the exact test_cli import used by test_tui, then the existing
        # direct-entry PTY flow. No alias exists in the versioned payload.
        probe = subprocess.run([sys.executable, "-c",
            "import sys; sys.path.insert(0, sys.argv.pop(1)); "
            "import test_cli; print(test_cli.BINARY)", str(Path(__file__).parent), str(invoked)],
            env=self.env, capture_output=True, text=True, timeout=8)
        self.assertEqual(probe.returncode, 0)
        self.assertEqual(probe.stdout.strip(), str(invoked.absolute()))
        result = subprocess.run([sys.executable, str(Path(__file__).absolute()), str(invoked),
            "TUI.test_direct_seshui_alias_menu_extraction_and_completion"],
            env=self.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, "Installed symlink PTY flow failed: " + result.stderr)

    def test_redact_option_locks_value_reveal(self):
        t = self.start("--redact")
        self.tabs(t)
        for key in (b"s", b"c"):
            t.send(key)
            t.ready("Result [REDACTED]")
            t.expect(lambda s: ('"sessions"' if key == b"s" else '"cookies"') in s,
                     "locked-redaction extraction JSON")
            self.assert_hidden(t)
            t.send(b"v")
            t.ready("Value reveal is disabled by --redact.")
            self.assertIn("Result [REDACTED]", t.screen)
            self.assert_hidden(t)
            self.back_to_tabs(t)
        t.send(b"q")
        t.finish(0)

    def test_long_cookie_value_horizontal_scroll_and_reset(self):
        beginning = "LONG-SYNTHETIC-START-"
        tail = "SYNTHETIC-END-MARKER"
        with sqlite3.connect(self.profile / "cookies.sqlite") as db:
            db.execute("UPDATE moz_cookies SET value=? WHERE name='sessionid'",
                       (beginning + "x" * 400 + tail,))
        t = self.start()
        self.tabs(t)
        t.raw.clear()
        t.resize(100, 80)
        self.tabs(t)
        t.send(b"c")
        t.ready("Result [REDACTED]")
        self.assertFalse(beginning.encode() in t.raw, "Long cookie leaked before reveal")
        self.assertFalse(tail.encode() in t.raw, "Long cookie tail leaked before reveal")
        t.send(b"v")
        t.ready("Result [VALUES VISIBLE]")
        self.scroll_to(t, beginning)
        self.assertFalse(tail in t.screen, "Long cookie tail was not initially clipped")
        for _ in range(12):
            t.send(b"]" * 5)
            t.ready("Result [VALUES VISIBLE]")
            if tail in t.screen:
                break
        else:
            self.fail("Horizontal scrolling did not expose the synthetic cookie tail")
        t.send(b"[" * 80)
        t.ready("Result [VALUES VISIBLE]")
        t.expect(lambda s: beginning in s and tail not in s
                 and "Candidates only; extraction is not authentication." in s,
                 "left scrolling restores the value beginning")
        t.send(b"]" * 40)
        t.expect(lambda s: "Result [VALUES VISIBLE]" in s and beginning not in s
                 and tail in s and "Candidates only; extraction is not authentication." in s,
                 "right scrolling hides the value beginning")
        t.send(b"0")
        t.expect(lambda s: beginning in s and tail not in s
                 and "Candidates only; extraction is not authentication." in s,
                 "zero resets horizontal scrolling")
        t.send(b"h")
        self.actions(t)
        self.assertFalse(beginning.encode() in t.raw, "Back retained a revealed long value")
        self.assertFalse(tail.encode() in t.raw, "Back retained a revealed long value tail")
        t.send(b"q")
        t.finish(0)

    def test_no_color_resize_and_narrow_quit(self):
        t = self.start(env=dict(self.env, NO_COLOR="1"))
        self.tabs(t)
        self.assertFalse(SGR.search(t.raw), "NO_COLOR emitted SGR styling")
        t.raw.clear()
        t.resize(12, 35)
        t.expect(lambda s: "too small" in s or "Resize" in s, "narrow-terminal notice")
        t.raw.clear()
        t.resize(30, 80)
        self.tabs(t)
        self.assertFalse(SGR.search(t.raw), "Resize ignored NO_COLOR")
        t.raw.clear()
        t.resize(12, 35)
        t.expect(lambda s: "too small" in s or "Resize" in s, "second narrow resize")
        t.send(b"q")
        t.finish(0)

    def test_signals_and_ctrl_c_restore_terminal(self):
        for sig, code in ((signal.SIGINT, 130), (signal.SIGTERM, 143), (signal.SIGHUP, 129),
                          (None, 130)):
            with self.subTest(signal=sig):
                t = self.start()
                self.tabs(t)
                if sig is None:
                    t.send(b"\x03")
                else:
                    t.process.send_signal(sig)
                t.finish(code)

    def test_reject_machine_output_and_dumb_before_ansi(self):
        for args in (("--json",), ("--format", "ndjson"),
                     ("--output", str(self.root / "must-not-exist"))):
            with self.subTest(args=args):
                t = self.start(*args)
                t.finish(2)
                self.assertFalse(b"\x1b" in t.raw, "Rejected invocation entered terminal mode")
        self.assertFalse((self.root / "must-not-exist").exists())
        t = self.start(env=dict(self.env, TERM="dumb"))
        t.finish(4)
        self.assertFalse(b"\x1b" in t.raw, "TERM=dumb emitted ANSI")

    def test_both_input_and_output_must_be_tty(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        command = [BINARY, "tui", "--profile", str(self.profile)]
        for stdin, stdout in ((subprocess.DEVNULL, subprocess.PIPE),
                              (slave, subprocess.PIPE), (subprocess.DEVNULL, slave)):
            with self.subTest(stdin_tty=stdin == slave, stdout_tty=stdout == slave):
                result = subprocess.run(command, stdin=stdin, stdout=stdout, stderr=subprocess.PIPE,
                                        env=self.env, timeout=8)
                self.assertEqual(result.returncode, 2)
                self.assertFalse(b"\x1b" in (result.stdout or b"") + result.stderr)
                terminal_output = bytearray()
                while select.select([master], [], [], 0)[0]:
                    terminal_output.extend(os.read(master, 65536))
                    self.assertLess(len(terminal_output), 1024 * 1024)
                self.assertFalse(b"\x1b" in terminal_output,
                                 "Non-TTY rejection emitted ANSI on the terminal stream")

    def test_child_exec_failure_is_recoverable(self):
        copy = self.root / "private-seshpeek"
        shutil.copy2(BINARY, copy)
        t = self.start(binary=str(copy))
        self.tabs(t)
        # The frontend resolves its own executable at startup. Removing only this
        # owned copy tests a real exec failure without a production test override.
        copy.rename(self.root / "moved-seshpeek")
        t.send(b"c")
        t.expect(lambda s: "[idle]" in s and re.search(r"error|failed|execute|exit", s, re.I),
                 "recoverable child exec failure")
        self.assert_hidden(t)
        t.send(b"q")
        t.finish(0)

    def test_busy_cancel_refresh_and_quit_reap_real_backend(self):
        self.block_discovery()
        for cancel in (b"h", b"\x1b"):
            with self.subTest(cancel=cancel):
                t = self.start("--browser", "firefox", "--timeout-ms", "5000", explicit=False)
                t.expect(lambda s: "[working...]" in s and "Loading metadata" in s,
                         "blocked real metadata child")
                child = self.backend_pid(t)
                t.send(b"jklscv?")
                t.expect(lambda s: "[working...]" in s and "Help / key bindings" in s,
                         "responsive help while backend is busy")
                self.assert_hidden(t)
                t.send(b"?")
                t.expect(lambda s: "[working...]" in s and "Profiles / managed instances" in s,
                         "busy selection keys leave scope unchanged")
                t.send(cancel)
                t.ready("Canceled.")
                self.assert_reaped(child)
                self.assert_hidden(t)
                t.send(b"r")
                t.expect(lambda s: "[working...]" in s and "Loading metadata" in s,
                         "refresh starts another real backend")
                child = self.backend_pid(t)
                t.send(b"q")
                t.finish(0)
                self.assert_reaped(child)

    def test_backend_deadline_reaps_child_and_allows_refresh(self):
        self.block_discovery()
        t = self.start("--browser", "firefox", "--timeout-ms", "10", explicit=False)
        t.expect(lambda s: "[working...]" in s and "Loading metadata" in s,
                 "real backend before deadline")
        child = self.backend_pid(t)
        t.ready("Backend deadline exceeded")
        self.assert_reaped(child)
        self.assert_hidden(t)
        t.send(b"r")
        t.expect(lambda s: "[working...]" in s and "Loading metadata" in s,
                 "refresh after backend deadline")
        child = self.backend_pid(t)
        t.send(b"q")
        t.finish(0)
        self.assert_reaped(child)


if __name__ == "__main__":
    unittest.main()

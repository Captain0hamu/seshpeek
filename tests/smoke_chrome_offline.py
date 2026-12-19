#!/usr/bin/env python3
"""Opt-in real Chrome/gnome-keyring smoke; only private synthetic state is used."""
import argparse
import base64
import contextlib
import hashlib
from http.cookies import CookieError, SimpleCookie
import http.server
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import urlsplit


SERVICE = "org.freedesktop.secrets"
ROOT_PATH = "/org/freedesktop/secrets"
SITE = "/bsess-fixture/"
COOKIE = "auth_token"
PRIVATE_ROOT = "BSESS_CHROME_SMOKE_PRIVATE_ROOT"


class SmokeError(Exception):
    pass


def require(condition, message):
    if not condition:
        raise SmokeError(message)


def isolated_session(binary):
    """Re-exec before importing GI, with no desktop bus or activation paths."""
    require(shutil.which("dbus-run-session"), "dbus-run-session missing; use nix develop .#browsers")
    with tempfile.TemporaryDirectory(prefix="chrome-offline-smoke-") as tmp:
        root = Path(tmp)
        for name in ("home", "runtime", "config", "data", "cache", "control"):
            (root / name).mkdir(mode=0o700)
        config = root / "bus.conf"
        config.write_text(
            '<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" '
            '"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">\n'
            "<busconfig><type>session</type><listen>unix:path="
            + str(root / "runtime/bus")
            + '</listen><auth>EXTERNAL</auth><policy context="default">'
            '<allow send_destination="*"/><allow receive_sender="*"/>'
            '<allow own="*"/><allow eavesdrop="true"/>'
            "</policy></busconfig>\n", encoding="utf-8")
        # Deliberately do not inherit DISPLAY, DBUS_*, GNOME_KEYRING_*,
        # desktop/session controls, proxies, or arbitrary BSESS overrides.
        keep = ("PATH", "LD_LIBRARY_PATH", "GI_TYPELIB_PATH", "PYTHONPATH",
                "PYTHONHOME", "NIX_LD", "NIX_LD_LIBRARY_PATH", "BSESS_CHROME_BINARY")
        env = {key: os.environ[key] for key in keep if key in os.environ}
        env.update({
            "HOME": str(root / "home"), "XDG_RUNTIME_DIR": str(root / "runtime"),
            "XDG_CONFIG_HOME": str(root / "config"), "XDG_DATA_HOME": str(root / "data"),
            "XDG_CACHE_HOME": str(root / "cache"), "XDG_CONFIG_DIRS": str(root / "config"),
            "XDG_DATA_DIRS": str(root / "data"), "TMPDIR": str(root / "runtime"),
            "DBUS_SYSTEM_BUS_ADDRESS": "unix:path=" + str(root / "no-system-bus"),
            "LANG": "C.UTF-8", "LC_ALL": "C.UTF-8", PRIVATE_ROOT: str(root),
        })
        child = subprocess.run(
            ["dbus-run-session", "--config-file", str(config), "--", sys.executable,
             str(Path(__file__).resolve()), binary, "--private-session"],
            env=env, capture_output=True, text=True, timeout=240)
        # Child emits a bounded, value-free result, never browser/keyring logs.
        try:
            result = json.loads(child.stdout)
        except (ValueError, TypeError):
            raise SmokeError(f"isolated child produced no summary (exit={child.returncode})") from None
        require(isinstance(result, dict), "invalid isolated child summary")
    require(not root.exists(), "isolated HOME/runtime cleanup failed")
    result["cleanup"] = "PASS" if child.returncode == 0 else result.get("cleanup", "FAIL")
    print(json.dumps(result, sort_keys=True))
    return child.returncode


class Fixture(http.server.BaseHTTPRequestHandler):
    """This site's registry, not Cookie-name heuristics, authorizes operations."""

    def reply(self, status, data, cookie=None, html=False):
        body = data if html else json.dumps(data).encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html" if html else "application/json")
        self.send_header("Cache-Control", "no-store")
        if cookie is not None:
            self.send_header("Set-Cookie", COOKIE + "=" + cookie
                             + "; Max-Age=3600; HttpOnly; SameSite=Lax; Path=" + SITE)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        with contextlib.suppress(BrokenPipeError, ConnectionResetError):
            self.wfile.write(body)

    def session_id(self):
        try:
            cookies = SimpleCookie(self.headers.get("Cookie", ""))
            return cookies[COOKIE].value if COOKIE in cookies else None
        except CookieError:
            return None

    def do_GET(self):
        if self.path == SITE + "login":
            value = secrets.token_urlsafe(32)
            with self.server.state_lock:
                self.server.sessions[value] = "synthetic-account"
                self.server.issued.append(value)
            self.reply(200, {"fixture": "login"}, cookie=value)
        elif self.path == SITE + "app":
            self.reply(200, b"<!doctype html><title>bsess isolated restore fixture</title>"
                       b"Public fixture application.", html=True)
        elif self.path == SITE + "identity":
            with self.server.state_lock:
                account = self.server.sessions.get(self.session_id())
            self.reply(200 if account else 401, {"authenticated": bool(account), "account": account})
        else:
            self.reply(404, {"fixture": "not found"})

    def do_POST(self):
        if self.path not in (SITE + "action", SITE + "logout"):
            self.reply(404, {"fixture": "not found"})
            return
        origin = f"http://127.0.0.1:{self.server.server_port}"
        if self.headers.get("Origin") != origin:
            self.reply(403, {"fixture": "wrong origin"})
            return
        try:
            size = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            size = -1
        if size < 0 or size > 1024:
            self.reply(400, {"fixture": "invalid body size"})
            return
        body = self.rfile.read(size)
        expected = b'{"operation":"increment"}' if self.path.endswith("/action") else b""
        if body != expected:
            self.reply(400, {"fixture": "invalid action"})
            return
        with self.server.state_lock:
            session_id = self.session_id()
            if session_id not in self.server.sessions:
                status, data = 401, {"authenticated": False}
            elif self.path.endswith("/logout"):
                del self.server.sessions[session_id]
                # Keep the Cookie in the browser so revoked replay is tested.
                status, data = 200, {"revoked": True}
            else:
                self.server.counter += 1
                status, data = 200, {"authenticated": True, "counter": self.server.counter}
        self.reply(status, data)

    def log_message(self, *_):
        pass


class ChromeTestCDP:
    """Bounded test-only CDP client; no browser endpoint or payload is logged."""

    def __init__(self, endpoint, page_url):
        parsed = urlsplit(endpoint)
        require(parsed.scheme == "ws" and parsed.hostname == "127.0.0.1" and parsed.port,
                "test CDP requires this managed loopback endpoint")
        self.sock = socket.create_connection(("127.0.0.1", parsed.port), timeout=10)
        self.sock.settimeout(10)
        self.sequence = 0
        self.session = None
        try:
            nonce = base64.b64encode(secrets.token_bytes(16))
            request = (f"GET {parsed.path} HTTP/1.1\r\nHost: 127.0.0.1:{parsed.port}\r\n"
                       "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                       "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: ").encode()
            self.sock.sendall(request + nonce + b"\r\n\r\n")
            header = bytearray()
            while not header.endswith(b"\r\n\r\n"):
                require(len(header) < 16384, "oversized CDP handshake")
                header.extend(self.exact(1))
            lines = bytes(header).split(b"\r\n")
            require(lines[0].split()[1] == b"101", "CDP WebSocket upgrade failed")
            fields = dict(line.split(b":", 1) for line in lines[1:] if b":" in line)
            fields = {name.lower(): value.strip() for name, value in fields.items()}
            expected = base64.b64encode(hashlib.sha1(
                nonce + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
            require(fields.get(b"sec-websocket-accept") == expected
                    and fields.get(b"upgrade", b"").lower() == b"websocket",
                    "CDP WebSocket handshake verification failed")
            deadline = time.monotonic() + 15
            while True:
                targets = self.call("Target.getTargets")["targetInfos"]
                matches = [t for t in targets if t.get("type") == "page" and t.get("url") == page_url]
                if len(matches) == 1:
                    break
                require(time.monotonic() < deadline, "managed fixture page was not found uniquely")
                time.sleep(0.1)
            self.session = self.call("Target.attachToTarget",
                                     {"targetId": matches[0]["targetId"], "flatten": True})["sessionId"]
            deadline = time.monotonic() + 15
            while not self.evaluate("document.readyState === 'complete' && location.href === "
                                   + json.dumps(page_url)):
                require(time.monotonic() < deadline, "fixture document readiness timeout")
                time.sleep(0.1)
        except BaseException:
            self.sock.close()
            raise

    def close(self):
        self.sock.close()

    def exact(self, size):
        out = bytearray()
        while len(out) < size:
            data = self.sock.recv(size - len(out))
            require(data, "CDP connection closed")
            out.extend(data)
        return bytes(out)

    def send(self, opcode, payload):
        size = len(payload)
        require(size < 1024 * 1024, "oversized test CDP request")
        header = bytes([128 | opcode])
        if size < 126:
            header += bytes([128 | size])
        elif size <= 65535:
            header += bytes([128 | 126]) + struct.pack("!H", size)
        else:
            header += bytes([128 | 127]) + struct.pack("!Q", size)
        mask = secrets.token_bytes(4)
        self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def receive(self):
        message = bytearray()
        while True:
            first, second = self.exact(2)
            require(not first & 112 and not second & 128, "invalid CDP WebSocket frame")
            size = second & 127
            if size == 126:
                size = struct.unpack("!H", self.exact(2))[0]
            elif size == 127:
                size = struct.unpack("!Q", self.exact(8))[0]
            require(len(message) + size <= 1024 * 1024, "oversized test CDP response")
            payload = self.exact(size)
            opcode = first & 15
            if opcode == 9:
                self.send(10, payload)
                continue
            if opcode == 10:
                continue
            require(opcode in (0, 1), "unexpected CDP WebSocket frame")
            message.extend(payload)
            if first & 128:
                return json.loads(message)

    def call(self, method, params=None):
        self.sequence += 1
        request = {"id": self.sequence, "method": method, "params": params or {}}
        if self.session:
            request["sessionId"] = self.session
        self.send(1, json.dumps(request).encode())
        deadline = time.monotonic() + 15
        while True:
            require(time.monotonic() < deadline, "test CDP response deadline exceeded")
            response = self.receive()
            if response.get("id") == self.sequence:
                require("error" not in response, f"test CDP {method} failed (details suppressed)")
                return response["result"]

    def evaluate(self, expression, label="readiness"):
        result = self.call("Runtime.evaluate", {"expression": expression,
                                              "awaitPromise": True, "returnByValue": True})
        if "exceptionDetails" in result:
            exception = result["exceptionDetails"].get("exception", {})
            kind = exception.get("className")
            safe_kind = kind if kind in ("TypeError", "SyntaxError", "ReferenceError", "EvalError") else "Error"
            description = exception.get("description", "")
            reason = next((safe for safe in ("Failed to fetch", "Failed to execute", "not a function",
                                             "Cannot read properties", "Invalid value", "Load failed")
                           if safe in description), "details-suppressed")
            raise SmokeError(f"test fixture script failed during {label}: {safe_kind}/{reason}")
        return result["result"].get("value")

    def request(self, route, method="GET"):
        require(route in ("identity", "action", "logout"), "invalid test-only fixture route")
        options = {"method": method, "credentials": "same-origin", "cache": "no-store"}
        if route == "action":
            options.update(headers={"Content-Type": "application/json"},
                           body='{"operation":"increment"}')
        return self.evaluate(
            "(async () => { const r = await fetch("
            + json.dumps(SITE + route) + ", " + json.dumps(options)
            + "); return {status:r.status, body:await r.json()}; })()", label=route)


def private_smoke(binary):
    root = Path(os.environ.get(PRIVATE_ROOT, ""))
    require(root.is_absolute() and (root / "bus.conf").is_file(),
            "private-session flag requires isolated harness")
    require(os.environ.get("HOME") == str(root / "home")
            and os.environ.get("XDG_RUNTIME_DIR") == str(root / "runtime")
            and os.environ.get("DBUS_SESSION_BUS_ADDRESS", "").split(",")[0]
            == "unix:path=" + str(root / "runtime/bus"),
            "refusing any non-private bus or HOME")
    os.umask(0o077)
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib

    def connection():
        return Gio.DBusConnection.new_for_address_sync(
            os.environ["DBUS_SESSION_BUS_ADDRESS"],
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
            | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    bus = connection()
    monitor = None
    monitor_worker = None
    keyring = None
    server = None
    worker = None
    instance = None
    restored_instance = None
    cdp = None
    stage = "keyring-start"
    summary = {"status": "FAIL", "browser": "Google Chrome",
               "provider": "secret-service", "cleanup": "FAIL"}
    master = secrets.token_urlsafe(32)
    calls = []
    calls_lock = threading.Lock()

    def call(destination, path, interface, method, parameters, signature):
        return bus.call_sync(destination, path, interface, method, parameters,
                             GLib.VariantType(signature), Gio.DBusCallFlags.NO_AUTO_START,
                             5000, None).unpack()

    def run(*argv, allow_cookie=False):
        completed = subprocess.run(
            [binary, *argv, "--format", "json"], capture_output=True, text=True, timeout=45)
        require(master not in completed.stdout and master not in completed.stderr,
                "master password leaked to CLI output")
        issued = list(server.issued) if server else []
        require(not any(value in completed.stderr for value in issued), "Cookie leaked to diagnostics")
        if not allow_cookie:
            require(not any(value in completed.stdout for value in issued), "Cookie leaked to metadata output")
        # Do not echo arbitrary native diagnostics or stdout on failure.
        if completed.returncode:
            reason = ""
            for safe in ("default-collection-missing", "chrome-item-missing",
                         "collection-locked-manual-unlock-required", "multiple-chrome-items",
                         "invalid-or-failed-key-store-reply", "deadline-exceeded"):
                if safe in completed.stderr:
                    reason = " reason=" + safe
                    break
            raise SmokeError(f"{stage}: bsess exit={completed.returncode}{reason}")
        try:
            result = json.loads(completed.stdout)
        except ValueError:
            raise SmokeError(f"{stage}: bsess returned invalid JSON") from None
        def check_fields(value):
            if isinstance(value, dict):
                forbidden = {"key", "secret", "password", "passphrase", "derived_key",
                             "encryption_key", "safe_storage_key", "_encrypted"}
                require(not forbidden.intersection(value), "secret/internal field leaked into CLI output")
                for child in value.values():
                    check_fields(child)
            elif isinstance(value, list):
                for child in value:
                    check_fields(child)
        check_fields(result)
        return result

    def observe():
        # dbus-monitor --profile prints headers/timing only, never bodies.
        # Do not replace --profile with the secret-bearing --monitor mode.
        for line in monitor.stdout:
            fields = line.split()
            if fields and fields[0] == "mc" and len(fields) >= 8:
                with calls_lock:
                    calls.append((fields[3], fields[-2], fields[-1]))

    def finish_monitor():
        nonlocal monitor, monitor_worker
        if monitor:
            monitor.terminate()
            try:
                monitor.wait(timeout=5)
            except subprocess.TimeoutExpired:
                monitor.kill()
                monitor.wait(timeout=5)
            monitor_worker.join(timeout=3)
            require(not monitor_worker.is_alive(), "header-only DBus monitor did not stop")
            monitor.stdout.close()
            monitor = None
            monitor_worker = None

    def start_monitor():
        nonlocal monitor, monitor_worker
        require(shutil.which("dbus-monitor"), "dbus-monitor missing")
        with calls_lock:
            calls.clear()
        monitor = subprocess.Popen(
            ["dbus-monitor", "--profile", "--address", os.environ["DBUS_SESSION_BUS_ADDRESS"],
             "type='method_call'"],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        monitor_worker = threading.Thread(target=observe, daemon=True)
        monitor_worker.start()
        # Establish readiness by observing an explicit, non-secret bus barrier.
        deadline = time.monotonic() + 5
        while True:
            call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                 "GetId", None, "(s)")
            with calls_lock:
                ready = bool(calls)
            if ready:
                return
            require(monitor.poll() is None, "header-only DBus monitor exited")
            require(time.monotonic() < deadline, "header-only DBus monitor readiness timeout")
            time.sleep(0.05)

    def observed():
        # The bus processes this barrier after preceding CLI calls. Give the
        # monitor's separate dispatch thread a bounded chance to catch up.
        call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
             "GetId", None, "(s)")
        time.sleep(0.2)
        with calls_lock:
            return list(calls)

    def cookie_proof(profile):
        """Inspect prefix/counts in a private DB+WAL copy, never the live SQLite DB."""
        candidates = (profile / "Cookies", profile / "Network/Cookies")
        database = next((path for path in candidates if path.is_file()), None)
        if database is None:
            return None
        with tempfile.TemporaryDirectory(prefix="proof-", dir=root) as tmp:
            copied = Path(tmp) / "Cookies"
            paths = [database, Path(str(database) + "-wal")]
            def identities():
                return [(p.stat().st_ino, p.stat().st_size, p.stat().st_mtime_ns)
                        if p.exists() else None for p in paths]
            before = identities()
            shutil.copyfile(database, copied)
            if paths[1].exists():
                shutil.copyfile(paths[1], Path(str(copied) + "-wal"))
            if before != identities():
                return None
            try:
                with contextlib.closing(sqlite3.connect(str(copied))) as db:
                    version = int(db.execute("SELECT value FROM meta WHERE key='version'").fetchone()[0])
                    rows = db.execute(
                        "SELECT substr(encrypted_value,1,3),length(encrypted_value),length(value) "
                        "FROM cookies WHERE host_key=? AND name=?",
                        ("127.0.0.1", COOKIE)).fetchall()
            except sqlite3.Error:
                return None
        if not rows:
            return None
        require(version == 24, "real Chrome Cookie schema is not 24")
        require(len(rows) == 1 and rows[0][0] == b"v11"
                and rows[0][1] > 35 and (rows[0][1] - 3) % 16 == 0
                and rows[0][2] == 0,
                "real Chrome Cookie is not exclusively encrypted v11")
        return version

    try:
        require(shutil.which("gnome-keyring-daemon"), "gnome-keyring-daemon missing")
        keyring = subprocess.Popen(
            ["gnome-keyring-daemon", "--foreground", "--components=secrets", "--unlock",
             "--control-directory", str(root / "control")],
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        keyring.stdin.write((master + "\n").encode())
        keyring.stdin.close()
        deadline = time.monotonic() + 15
        while True:
            owned = call("org.freedesktop.DBus", "/org/freedesktop/DBus",
                         "org.freedesktop.DBus", "NameHasOwner",
                         GLib.Variant("(s)", (SERVICE,)), "(b)")[0]
            if owned:
                break
            require(keyring.poll() is None, "gnome-keyring-daemon exited before claiming secrets service")
            require(time.monotonic() < deadline, "gnome-keyring-daemon startup timeout")
            time.sleep(0.05)
        collection = call(SERVICE, ROOT_PATH, "org.freedesktop.Secret.Service", "ReadAlias",
                          GLib.Variant("(s)", ("default",)), "(o)")[0]
        if collection == "/":
            collection, prompt = call(
                SERVICE, ROOT_PATH, "org.freedesktop.Secret.Service", "CreateCollection",
                GLib.Variant("(a{sv}s)", ({
                    "org.freedesktop.Secret.Collection.Label": GLib.Variant("s", "Synthetic smoke"),
                }, "default")), "(oo)")
            require(collection != "/" and prompt == "/",
                    "private collection creation unexpectedly requires GUI prompt")
        locked = call(SERVICE, collection, "org.freedesktop.DBus.Properties", "Get",
                      GLib.Variant("(ss)", ("org.freedesktop.Secret.Collection", "Locked")),
                      "(v)")[0]
        require(locked is False, "private default collection is locked")

        stage = "browser-launch"
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
        server.state_lock = threading.Lock()
        server.sessions = {}
        server.issued = []
        server.counter = 0
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        origin = f"http://127.0.0.1:{server.server_port}"
        url = origin + SITE + "login"
        launch = run("browser", "launch", "chrome", "--temporary", "--headless",
                     "--key-store", "secret-service", "--url", url, "--timeout-ms", "30000")
        instance = launch.get("id") or launch.get("instance")
        require(isinstance(instance, str) and "/" not in instance, "invalid managed instance id")
        instance_dir = root / "runtime/bsess" / instance
        profile = instance_dir / "profile/Default"
        manifest = json.loads(instance_dir.with_suffix(".json").read_text())
        # Nix's Chrome launcher can retain a wrapper/bwrap parent. Inspect
        # only descendants of this owned launch, never other user's processes.
        pending = [manifest["pid"]]
        commands = []
        while pending:
            pid = pending.pop()
            with contextlib.suppress(FileNotFoundError, ProcessLookupError):
                command = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
                commands.append(command)
                pending.extend(int(child) for child in
                               Path(f"/proc/{pid}/task/{pid}/children").read_text().split())
        require(any(b"--password-store=gnome-libsecret" in b" ".join(command) for command in commands),
                "launcher did not select Chrome's native gnome-libsecret password store"
                + f" (owned commands inspected={len(commands)})")
        version = manifest.get("runtime_version", {}).get("product", "")
        require(version.startswith("Chrome/"), "expected actual Google Chrome CDP version")
        summary["version"] = version
        stage = "persistent-cookie"
        deadline = time.monotonic() + 65
        while cookie_proof(profile) is None:
            require(time.monotonic() < deadline, "real Chrome did not persist synthetic v11 Cookie within 65s")
            time.sleep(0.2)
        summary.update(schema=24, cipher="v11")

        # This is the real keyring, not a mock. Observe method headers only;
        # the observer never retrieves Chrome's generated safe-storage secret.
        start_monitor()
        flags = ("-b", "chrome", "--backend", "offline", "--profile", str(profile),
                 "--key-store", "secret-service", "--timeout-ms", "15000")
        stage = "doctor"
        doctor = run("doctor", *flags)
        provider = doctor["key_store"]
        require(set(provider) == {"provider", "status", "reason", "authorization_verified"}
                and provider.get("provider") == "secret-service"
                and provider.get("status") == "available"
                and provider.get("authorization_verified") is False,
                "doctor did not report unlocked, authorization-unverified Secret Service")
        doctor_calls = observed()
        methods = {member for _, interface, member in doctor_calls
                   if interface and interface.startswith("org.freedesktop.Secret.")}
        require({"ReadAlias", "SearchItems"} <= methods,
                f"doctor did not probe real keyring metadata (observed method headers={len(doctor_calls)})")
        require(not methods & {"OpenSession", "GetSecret", "GetSecrets"},
                "doctor retrieved/opened a secret instead of metadata-only probing")
        finish_monitor()
        start_monitor()

        stage = "offline-extraction"
        report = run(*flags, "--url", url, "-ac", allow_cookie=True)
        records = report.get("cookies", [])
        with server.state_lock:
            issued = list(server.sessions)
        require(len(issued) == 1, "fixture did not issue exactly one registered session")
        require(len(records) == 1 and records[0].get("name") == COOKIE
                and records[0].get("value") == issued[0]
                and records[0].get("session_only") is False,
                "offline extraction did not recover exact synthetic persistent Cookie")
        source = report.get("source", {})
        require(source.get("schema_version") == 24 and source.get("backend") == "offline"
                and source.get("access_path") == "private-copy",
                "offline source did not identify schema24 private-copy extraction")
        provider = source.get("key_store", {})
        require(set(provider) == {"provider", "status", "reason", "authorization_verified"}
                and provider.get("provider") == "secret-service"
                and provider.get("authorization_verified") is True,
                "offline source lacks authorized Secret Service metadata or exposes extra fields")
        all_calls = observed()
        methods = {member for _, interface, member in all_calls
                   if interface and interface.startswith("org.freedesktop.Secret.")}
        require({"ReadAlias", "SearchItems", "OpenSession", "GetSecret", "Close"} <= methods,
                "offline extraction did not use normal real-keyring session/item APIs")
        finish_monitor()

        stage = "P1-offline-parity"
        modern = run("cookies", *flags, url, "--name", COOKIE, allow_cookie=True)
        require(modern.get("cookies") == records and modern.get("url") == report.get("url")
                and modern.get("context") == report.get("context"),
                "P1 cookies changed legacy scope or values")
        for key in ("source", "backend", "schema_version", "access_path", "key_store"):
            require(modern.get("source", {}).get(key) == source.get(key),
                    "P1 cookies changed legacy source capability")
        legacy_session = run(*flags, "--url", url, "-sf", allow_cookie=True)
        modern_session = run("session", *flags, url, allow_cookie=True)
        require(modern_session.get("sessions") == legacy_session.get("sessions")
                and modern_session.get("validation") == legacy_session.get("validation"),
                "P1 session changed legacy candidates or validation")
        summary["P1_legacy_scope_values_source"] = "PASS"

        stage = "session-reuse"
        source_manifest = instance_dir.with_suffix(".json").read_bytes()
        original_source = json.dumps(report["source"], sort_keys=True)
        live = run("-b", "chrome", "--instance", instance, "--url", url, "-ac", allow_cookie=True)
        require(live["source"]["capabilities"].get("server_validation") is False
                and report.get("validation") == "not-tested; candidates only",
                "native extraction incorrectly claims server-side validation")
        require(len(live["cookies"]) == 1 and live["cookies"][0].get("value") == records[0]["value"],
                "live/offline fixture session ID mismatch")
        app_url = origin + SITE + "app"
        restored_launch = run("browser", "launch", "chrome", "--temporary", "--headless",
                              "--key-store", "secret-service", "--url", app_url,
                              "--timeout-ms", "30000")
        restored_instance = restored_launch.get("id") or restored_launch.get("instance")
        require(isinstance(restored_instance, str) and "/" not in restored_instance
                and restored_instance != instance, "restore requires an independent managed instance")
        restored_dir = root / "runtime/bsess" / restored_instance
        restored_profile = restored_dir / "profile/Default"
        require(restored_profile.is_dir() and not restored_profile.is_symlink()
                and not profile.samefile(restored_profile), "restore profile is not independent")
        restored_manifest_path = restored_dir.with_suffix(".json")
        restored_manifest = restored_manifest_path.read_bytes()
        restored_meta = json.loads(restored_manifest)
        require(restored_meta["pid"] != manifest["pid"]
                and restored_meta["websocket"] != manifest["websocket"],
                "restore unexpectedly shares source browser connection")
        cdp = ChromeTestCDP(restored_meta["websocket"], app_url)
        require(cdp.evaluate("location.href") == app_url
                and cdp.evaluate("typeof fetch") == "function",
                "restore browser is not executing the fixture app")
        initial = cdp.request("identity")
        require(initial["status"] == 401 and initial["body"]["authenticated"] is False,
                "empty independent profile was already authenticated")
        initial_cookies = cdp.call("Network.getCookies", {"urls": [app_url]})["cookies"]
        require(not initial_cookies, "empty restore profile already contains fixture cookies")
        require(cdp.request("action", "POST")["status"] == 401 and server.counter == 0,
                "unauthenticated fixture operation changed state")

        cookie = records[0]
        require(cookie.get("domain") == "127.0.0.1" and cookie.get("host_only") is True
                and cookie.get("path") == SITE and cookie.get("http_only") is True
                and cookie.get("secure") is False and cookie.get("same_site") == "lax"
                and isinstance(cookie.get("expires"), (int, float))
                and cookie["expires"] > time.time(),
                "extracted Cookie attributes do not match this fixture")
        # Import only this fixture's explicit Cookie with all required attributes.
        # URL without domain preserves host-only semantics; no profile copying.
        cdp.call("Network.setCookies", {"cookies": [{
            "name": cookie["name"], "value": cookie["value"], "url": app_url,
            "path": cookie["path"], "secure": cookie["secure"], "httpOnly": cookie["http_only"],
            "sameSite": "Lax", "expires": cookie["expires"],
        }]})
        imported = cdp.call("Network.getCookies", {"urls": [app_url]})["cookies"]
        require(len(imported) == 1 and imported[0]["value"] == cookie["value"]
                and imported[0]["domain"] == cookie["domain"] and imported[0]["path"] == cookie["path"]
                and imported[0]["httpOnly"] is True and imported[0]["secure"] is False
                and imported[0]["sameSite"] == "Lax" and imported[0]["session"] is False
                and abs(imported[0]["expires"] - cookie["expires"]) < 0.001,
                "test-only CDP import did not preserve Cookie attributes")
        untouched = run(*flags, "--url", url, "-ac", allow_cookie=True)
        require(untouched["cookies"] == records
                and instance_dir.with_suffix(".json").read_bytes() == source_manifest
                and restored_manifest_path.read_bytes() == restored_manifest
                and json.dumps(report["source"], sort_keys=True) == original_source,
                "restore changed source Cookie/metadata or either managed manifest")
        # Prove restoration works after the source browser and profile are gone.
        run("browser", "stop", "-b", "chrome", "--instance", instance, "--timeout-ms", "30000")
        require(not instance_dir.exists(), "source browser temporary profile was not removed")
        instance = None
        cdp.call("Page.navigate", {"url": app_url})
        deadline = time.monotonic() + 15
        while not cdp.evaluate("document.readyState === 'complete' && location.pathname === "
                               + json.dumps(SITE + "app")):
            require(time.monotonic() < deadline, "restored fixture revisit timed out")
            time.sleep(0.1)
        identity = cdp.request("identity")
        require(identity["status"] == 200 and identity["body"]["authenticated"] is True
                and identity["body"]["account"] == "synthetic-account",
                "imported extracted session did not restore fixture login")
        action = cdp.request("action", "POST")
        require(action["status"] == 200 and action["body"].get("counter") == 1 and server.counter == 1,
                "restored browser authenticated POST did not increment fixture state exactly once")
        logout = cdp.request("logout", "POST")
        require(logout["status"] == 200 and logout["body"].get("revoked") is True,
                "fixture did not revoke restored session")
        still_present = cdp.call("Network.getCookies", {"urls": [app_url]})["cookies"]
        require(len(still_present) == 1 and still_present[0]["value"] == cookie["value"],
                "revocation test lost the Cookie instead of testing same-Cookie replay")
        require(cdp.request("identity")["status"] == 401
                and cdp.request("action", "POST")["status"] == 401 and server.counter == 1,
                "revoked same-Cookie replay was accepted or changed state")
        require(restored_manifest_path.read_bytes() == restored_manifest
                and live["source"]["capabilities"]["server_validation"] is False
                and json.dumps(report["source"], sort_keys=True) == original_source,
                "test-side validation mutated native capability/source evidence")
        summary.update(empty_profile_unauthorized="PASS", independent_profile="PASS",
                       session_restored="PASS", authenticated_post="PASS",
                       revoked_replay_rejected="PASS", source_untouched="PASS",
                       native_validation_unchanged="PASS")
        summary["status"] = "PASS"
    except SmokeError as error:
        summary["error"] = str(error)
    except Exception as error:
        # GI/keyring/native exceptions may contain secret-bearing message bodies.
        summary["error"] = f"{stage}: {type(error).__name__} (details suppressed)"
    finally:
        cleanup_errors = []
        stage = "cleanup"
        if cdp:
            cdp.close()
        for owned_instance in (restored_instance, instance):
            if not owned_instance:
                continue
            try:
                run("browser", "stop", "-b", "chrome", "--instance", owned_instance,
                    "--timeout-ms", "30000")
                require(not (root / "runtime/bsess" / owned_instance).exists(),
                        "temporary managed browser profile remains after stop")
            except Exception:
                cleanup_errors.append("managed-browser")
        if server:
            server.shutdown()
            server.server_close()
        if worker:
            worker.join(timeout=3)
            if worker.is_alive():
                cleanup_errors.append("fixture-thread")
        if monitor:
            try:
                finish_monitor()
            except Exception:
                cleanup_errors.append("dbus-monitor")
        if keyring:
            if keyring.poll() is None:
                keyring.terminate()
                try:
                    keyring.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    keyring.kill()
                    keyring.wait(timeout=5)
                    cleanup_errors.append("keyring-forced-kill")
            if keyring.poll() is None:
                cleanup_errors.append("keyring")
        with contextlib.suppress(Exception):
            bus.close_sync(None)
        summary["cleanup"] = "FAIL" if cleanup_errors else "PASS"
        if cleanup_errors:
            summary["status"] = "FAIL"
            summary["cleanup_errors"] = cleanup_errors
    print(json.dumps(summary, sort_keys=True))
    return 0 if summary["status"] == "PASS" else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--private-session", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    binary = str(args.binary.resolve())
    try:
        require(Path(binary).is_file(), "native bsess binary is missing")
        return private_smoke(binary) if args.private_session else isolated_session(binary)
    except SmokeError as error:
        print(json.dumps({"status": "FAIL", "error": str(error)}, sort_keys=True))
        return 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Synthetic loopback protocol/lifecycle tests; never starts an actual browser.

Usage: python tests/test_live_protocol.py /path/to/bsess
The fake driver is an explicitly selected temporary Python HTTP fixture, not a
browser implementation. Only this test's own subprocesses and files are used.
"""
import base64
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest


BINARY = str(Path(sys.argv.pop(1)).resolve())
LIMIT = 64 * 1024 * 1024
PRIVATE = "SYNTHETIC-PRIVATE-MARKER"
URL = "http://127.0.0.1/synthetic"
INSTANCE = "a" * 32


def process_identity(pid):
    """Linux start-time, excluding zombies; do not inspect process arguments."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()
        return fields[19] if fields[0] not in ("Z", "X") else None
    except (OSError, IndexError):
        return None


def quick_ack(connection):
    # Linux resets TCP_QUICKACK after each read; re-arm it so small request
    # frames split across writes do not wait for the peer's delayed ACK.
    if hasattr(socket, "TCP_QUICKACK"):
        try:
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_QUICKACK, 1)
        except OSError:
            pass


def read_exact(connection, size):
    result = bytearray()
    while len(result) < size:
        quick_ack(connection)
        chunk = connection.recv(size - len(result))
        if not chunk:
            raise EOFError
        result.extend(chunk)
    return bytes(result)


def read_frame(connection):
    first, second = read_exact(connection, 2)
    size = second & 127
    if size == 126:
        size = struct.unpack("!H", read_exact(connection, 2))[0]
    elif size == 127:
        size = struct.unpack("!Q", read_exact(connection, 8))[0]
    if size > 1024 * 1024:
        raise ValueError("Oversized fixture request")
    if not second & 128:
        raise ValueError("Unmasked client frame")
    mask = read_exact(connection, 4)
    payload = read_exact(connection, size)
    return first & 15, bytes(value ^ mask[index % 4]
                             for index, value in enumerate(payload))


def frame(opcode, payload, final=True):
    header = bytes([(128 if final else 0) | opcode])
    size = len(payload)
    if size < 126:
        header += bytes([size])
    elif size <= 65535:
        header += bytes([126]) + struct.pack("!H", size)
    else:
        header += bytes([127]) + struct.pack("!Q", size)
    return header + payload


_UNSET = object()


class WebSocketFixture:
    """One bounded, sequential loopback server; exceptions never print payloads."""

    def __init__(self, mode="normal", records=None, partition=None, tab_snapshots=None):
        self.mode = mode
        self.records = records
        self.partition = partition if partition is not None else {"userContext": "default"}
        self.tab_snapshots = tab_snapshots
        self.tab_reads = 0
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(4)
        self.url = f"ws://127.0.0.1:{self.listener.getsockname()[1]}/{PRIVATE}"
        self.wake_read, self.wake_write = socket.socketpair()
        self.stop = threading.Event()
        self.request_seen = threading.Event()
        self.connections = 0
        self.methods = []
        self.requests = []
        self.pongs = 0
        self.errors = []
        self.active = None
        self.worker = threading.Thread(target=self.serve, daemon=True)

    def configure(self, mode=_UNSET, records=_UNSET, partition=_UNSET, tab_snapshots=_UNSET):
        """Prepare fresh per-subtest state while reusing the loopback listener."""
        if mode is not _UNSET:
            self.mode = mode
        if records is not _UNSET:
            self.records = records
        if partition is not _UNSET:
            self.partition = partition if partition is not None else {"userContext": "default"}
        if tab_snapshots is not _UNSET:
            self.tab_snapshots = tab_snapshots
        self.tab_reads = 0
        self.request_seen.clear()
        self.connections = 0
        self.methods.clear()
        self.requests.clear()
        self.pongs = 0

    def __enter__(self):
        self.worker.start()
        return self

    def __exit__(self, *_):
        self.stop.set()
        try:
            self.wake_write.send(b"x")
        except OSError:
            pass
        if self.active:
            try:
                self.active.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        try:
            self.worker.join(timeout=2)
            if self.worker.is_alive():
                raise AssertionError("Synthetic WebSocket fixture did not shut down")
        finally:
            self.listener.close()
            self.wake_read.close()
            self.wake_write.close()
        if self.errors:
            raise AssertionError("Synthetic WebSocket fixture failed: " + self.errors[0])

    def handshake(self, connection):
        header = bytearray()
        while not header.endswith(b"\r\n\r\n"):
            if len(header) >= 16384:
                raise ValueError("Oversized fixture handshake")
            header.extend(read_exact(connection, 1))
        key = next(line.split(b":", 1)[1].strip()
                   for line in bytes(header).split(b"\r\n")
                   if line.lower().startswith(b"sec-websocket-key:"))
        digest = hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest()
        accept = base64.b64encode(digest)
        if self.mode == "bad-handshake":
            accept = b"not-the-expected-accept"
        connection.sendall(b"HTTP/1.1 101 Switching Protocols\r\n"
                           b"Upgrade: websocket\r\nConnection: Upgrade\r\n"
                           b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n")

    def serve(self):
        while not self.stop.is_set():
            try:
                ready, _, _ = select.select([self.listener, self.wake_read], [], [])
            except (OSError, ValueError):
                break
            if self.wake_read in ready:
                try:
                    self.wake_read.recv(64)
                except OSError:
                    pass
                if self.stop.is_set():
                    break
            if self.listener not in ready:
                continue
            try:
                connection, _ = self.listener.accept()
            except OSError:
                break
            if self.stop.is_set():
                connection.close()
                break
            self.connections += 1
            self.active = connection
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            connection.settimeout(2)
            try:
                self.handshake(connection)
                while not self.stop.is_set():
                    opcode, payload = read_frame(connection)
                    if opcode == 8:
                        break
                    if opcode == 10:
                        self.pongs += 1
                        continue
                    if opcode != 1:
                        raise ValueError("Unexpected fixture request opcode")
                    request = json.loads(payload)
                    self.methods.append(request["method"])
                    self.requests.append(request)
                    self.request_seen.set()
                    if self.mode == "hold":
                        self.stop.wait(2)
                        break
                    self.respond(connection, request)
            except (EOFError, ConnectionResetError, BrokenPipeError):
                pass
            except OSError as error:
                if not self.stop.is_set():
                    self.errors.append(type(error).__name__)
            except Exception as error:
                self.errors.append(type(error).__name__)
            finally:
                connection.close()
                self.active = None

    def respond(self, connection, request):
        method = request["method"]
        context = {"context": "synthetic-tab", "url": URL,
                   "userContext": "default", "title": "Synthetic fixture"}
        if self.mode in ("partial", "fragmented"):
            context["title"] = "Synthetic " + "x" * 48000
        contexts = [context]
        if method in ("browsingContext.getTree", "Target.getTargets"):
            if self.tab_snapshots is not None:
                contexts = self.tab_snapshots[min(self.tab_reads, len(self.tab_snapshots) - 1)]
            self.tab_reads += 1
        if method == "Browser.getVersion":
            result = {"product": ("Chromium/999" if self.mode == "wrong-browser"
                                  else "Chrome/999"),
                      "protocolVersion": "synthetic", "userAgent": "Synthetic"}
        elif method == "browsingContext.getTree":
            result = {"contexts": contexts}
        elif method == "Target.getTargets":
            result = {"targetInfos": [dict({"targetId": tab["context"], "type": "page"},
                **{key: tab[key] for key in ("url", "title", "browserContextId") if key in tab})
                for tab in contexts]}
        elif method == "Target.attachToTarget":
            result = {"sessionId": "synthetic-session"}
        elif method in ("Runtime.evaluate", "script.evaluate"):
            params = request["params"]
            if params.get("awaitPromise") is not True:
                raise ValueError("Live storage evaluation must await async results")
            payload = {"local_storage": [["session", "SYNTHETIC-STORAGE-VALUE"],
                                         ["preference", "synthetic"]],
                       "indexeddb": [{"name": "synthetic-db", "version": 1,
                                      "stores": {"items": [{"id": 1, "value": "synthetic"}]}}]}
            result = {"result": {"type": "string",
                                 "value": json.dumps(payload, separators=(",", ":"))}}
        elif method == "Network.getCookies":
            if request["params"] != {"urls": [URL]}:
                raise ValueError("CDP cookie retrieval must be URL-scoped")
            result = {"cookies": self.records}
        elif method == "browsingContext.navigate":
            result = {"navigation": None, "url": request["params"]["url"]}
        elif method == "storage.getCookies":
            selected_filter = request["params"].get("filter", {})
            if set(selected_filter) != {"domain", "path"}:
                raise ValueError("Unscoped cookie retrieval must never be requested")
            records = self.records if self.records is not None else [{"name": "sessionid",
                                    "value": {"type": "string", "value": PRIVATE},
                                    "domain": "127.0.0.1", "path": "/",
                                    "secure": False, "httpOnly": True,
                                    "sameSite": "lax"}]
            result = {"cookies": [record for record in records
                                   if all(not isinstance(record.get(key), str) or record[key] == value
                                          for key, value in selected_filter.items())],
                       "partitionKey": self.partition}
        else:
            raise ValueError("Unexpected fixture method")
        if self.mode == "protocol-error":
            reply = {"id": request["id"], "type": "error", "error": "unknown error",
                     "message": PRIVATE}
        else:
            reply = {"id": request["id"], "type": "success", "result": result}
        payload = json.dumps(reply, separators=(",", ":")).encode()
        if self.mode == "malformed":
            connection.sendall(frame(1, b'{"private":"' + PRIVATE.encode()))
        elif self.mode == "duplicate-keys":
            connection.sendall(frame(1, b'{"id":1,"id":1,"result":{}}'))
        elif self.mode == "oversized":
            # A single payload byte makes curl expose frame metadata without
            # allocating/sending the declared 64 MiB body.
            connection.sendall(b"\x81\x7f" + struct.pack("!Q", LIMIT + 1) + b"x")
        elif self.mode == "binary":
            connection.sendall(frame(2, payload))
        elif self.mode == "close":
            connection.sendall(frame(8, struct.pack("!H", 1000)))
        elif self.mode == "fragmented":
            event = b'{"type":"event","method":"synthetic.event","params":{}}'
            unrelated = b'{"id":999,"type":"success","result":{}}'
            connection.sendall(frame(1, event) + frame(1, unrelated))
            part = len(payload) // 3
            pieces = (frame(1, payload[:part], False),
                      frame(9, b"synthetic-ping"),
                      frame(0, payload[part:part * 2], False),
                      frame(0, payload[part * 2:]))
            for piece in pieces:
                connection.sendall(piece)
        elif self.mode == "partial":
            encoded = frame(1, payload)
            for offset in range(0, len(encoded), 997):
                connection.sendall(encoded[offset:offset + 997])
                if offset < 5000:
                    time.sleep(0.001)
        else:
            connection.sendall(frame(1, payload))


# The selected driver fixture serves public WebDriver-shaped HTTP only. It never
# invokes moz:firefoxOptions.binary or reads/creates an installed browser profile.
FAKE_DRIVER = r'''
import http.server
import json
import os
import sys

mode = os.environ.get("BSESS_TEST_HTTP_MODE", "normal")
port = int(sys.argv[sys.argv.index("--port") + 1])
class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass
    def send_body(self, status, body):
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        for offset in range(0, len(body), 257):
            self.wfile.write(body[offset:offset + 257])
            self.wfile.flush()
    def do_GET(self):
        self.send_body(200, b'{"value":{"ready":true}}')
    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        expected = request["capabilities"]["alwaysMatch"]
        if expected["webSocketUrl"] is not True:
            self.send_body(400, b'{"value":{"error":"invalid argument"}}')
            return
        if mode == "malformed":
            self.send_body(200, b'{"private":"SYNTHETIC-PRIVATE-MARKER')
        elif mode == "error":
            self.send_body(500, b'{"value":{"error":"session not created",'
                           b'"message":"SYNTHETIC-PRIVATE-MARKER"}}')
        else:
            caps = {"browserName": "firefox", "browserVersion": "synthetic",
                    "moz:processID": os.getpid(),
                    "webSocketUrl": os.environ["BSESS_TEST_WEBSOCKET"],
                    "padding": "x" * 24000}
            response = {"value": {"sessionId": "synthetic-driver-session",
                                  "capabilities": caps}}
            self.send_body(200, json.dumps(response).encode())
http.server.HTTPServer(("127.0.0.1", port), Handler).serve_forever()
'''


class LiveProtocol(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sentinel = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(120)"],
            start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        cls.start = process_identity(cls.sentinel.pid)
        if not cls.start:
            cls.sentinel.terminate()
            cls.sentinel.wait(timeout=3)
            raise RuntimeError("Cannot identify owned synthetic subprocess")

    @classmethod
    def tearDownClass(cls):
        if cls.sentinel.poll() is None:
            cls.sentinel.terminate()
        cls.sentinel.wait(timeout=3)

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="bsess-live-protocol-")
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name)
        self.runtime = self.home / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.root = self.runtime / "bsess"
        self.root.mkdir(mode=0o700)
        self.directory = self.root / INSTANCE
        self.directory.mkdir(mode=0o700)
        self.profile = self.directory / "profile"
        self.profile.mkdir(mode=0o700)
        self.manifest = self.root / (INSTANCE + ".json")
        self.env = dict(os.environ, HOME=str(self.home),
                        XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_CACHE_HOME=str(self.home / "cache"))
        self.state = {"id": INSTANCE, "instance": INSTANCE, "browser": "firefox",
                      "uid": os.getuid(), "pid": self.sentinel.pid,
                      "owner_pid": self.sentinel.pid, "owner_start": self.start,
                      "process_start": self.start, "websocket": "ws://127.0.0.1:1/synthetic"}
        self.write_state()

    def tearDown(self):
        self.assertIsNone(self.sentinel.poll(), "A refusal affected an unrelated owned fixture")

    def write_state(self, **updates):
        self.state.update(updates)
        self.manifest.write_text(json.dumps(self.state))
        self.manifest.chmod(0o600)

    def command(self, *args, code=0, env=None):
        result = subprocess.run([BINARY, *args, "--format", "json"],
                                env=env or self.env, capture_output=True,
                                text=True, timeout=5)
        self.assertTrue(PRIVATE not in result.stderr,
                        "Synthetic private data appeared in diagnostics")
        self.assertEqual(result.returncode, code, "Unexpected CLI status (output suppressed)")
        if code:
            self.assertFalse(result.stdout, "Failed command emitted data")
        return result

    def tabs(self, *args, code=0):
        return self.command("tabs", "-b", "firefox", "--instance", INSTANCE,
                        *(() if "--timeout-ms" in args else ("--timeout-ms", "1000")), *args, code=code)

    def decoded(self, completed):
        try:
            return json.loads(completed.stdout)
        except (ValueError, TypeError):
            self.fail("CLI did not return valid JSON (output suppressed)")

    def test_browser_and_profile_scope(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for selection in (INSTANCE, str(self.profile)):
                self.assertEqual(len(self.decoded(self.tabs("--profile", selection))), 1)
            accepted = fixture.connections
            for selection in ("unrelated-id", str(self.home / "unrelated-profile")):
                with self.subTest(selection_type="nonmatching"):
                    self.tabs("--profile", selection, code=2)
            self.command("tabs", "-b", "chrome", "--instance", INSTANCE, code=2)
            self.assertEqual(fixture.connections, accepted,
                             "Scope refusal contacted a protocol endpoint")

    def test_private_paths_and_manifest_identity(self):
        for field, value, code in (("instance", "b" * 32, 5),
                                    ("browser", "not-a-browser", 5),
                                    ("uid", os.getuid() + 1, 5)):
            with self.subTest(field=field):
                old = self.state[field]
                self.write_state(**{field: value})
                self.tabs(code=code)
                self.write_state(**{field: old})
        self.manifest.chmod(0o644)
        self.tabs(code=5)
        self.manifest.chmod(0o600)
        self.directory.chmod(0o755)
        self.tabs(code=3)
        self.directory.chmod(0o700)
        self.runtime.chmod(0o755)
        self.tabs(code=5)
        self.runtime.chmod(0o700)

    def test_symlink_manifest_is_not_followed(self):
        target = self.home / "synthetic-state.json"
        self.manifest.rename(target)
        self.manifest.symlink_to(target)
        self.tabs(code=5)
        self.assertTrue(target.is_file(), "Refusal altered symlink target")

    def test_arbitrary_endpoints_are_refused(self):
        for endpoint in ("ws://192.0.2.1:9/synthetic", "wss://127.0.0.1:9/synthetic",
                         "ws://localhost:9/synthetic", "ws://user@127.0.0.1:9/synthetic",
                         "http://127.0.0.1:9/synthetic"):
            with self.subTest(endpoint_type="nonpermitted"):
                self.write_state(websocket=endpoint)
                self.tabs(code=5)
        self.command("tabs", "-b", "firefox", "--backend", "live",
                     "--instance", "ws://127.0.0.1:9/synthetic", code=2)

    def test_invalid_ownership_refuses_stop_without_cleanup(self):
        marker = self.profile / "synthetic-file"
        marker.write_text("synthetic only")
        for key in ("owner_start", "process_start"):
            with self.subTest(key=key):
                original = self.state[key]
                self.write_state(**{key: "0"})
                self.command("browser", "stop", "--instance", INSTANCE, code=3)
                self.assertTrue(marker.is_file(), "Ownership refusal deleted private files")
                self.assertIsNone(self.sentinel.poll(), "Ownership refusal signalled a process")
                self.write_state(**{key: original})

    def test_protocol_errors_do_not_echo_server_data(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for mode in ("protocol-error", "malformed", "duplicate-keys", "binary",
                         "close", "oversized"):
                with self.subTest(mode=mode):
                    fixture.configure(mode=mode)
                    self.tabs(code=8)

    def test_bad_websocket_handshake_is_refused(self):
        with WebSocketFixture("bad-handshake") as fixture:
            self.write_state(websocket=fixture.url)
            self.tabs(code=8)
            self.assertEqual(fixture.methods, [], "Invalid handshake reached protocol RPC")

    def test_chrome_version_handshake_refuses_wrong_browser(self):
        with WebSocketFixture("wrong-browser") as fixture:
            self.write_state(browser="chrome", websocket=fixture.url)
            self.command("tabs", "-b", "chrome", "--instance", INSTANCE, code=4)
            self.assertEqual(fixture.methods, ["Browser.getVersion"])

    def test_large_response_partial_io(self):
        with WebSocketFixture("partial") as fixture:
            self.write_state(websocket=fixture.url)
            tabs = self.decoded(self.tabs())
            self.assertEqual(len(tabs), 1)
            self.assertGreater(len(tabs[0]["title"]), 16384)
            self.assertEqual(tabs[0]["context"], "default")

    def test_fragmented_text_ping_and_events(self):
        with WebSocketFixture("fragmented") as fixture:
            self.write_state(websocket=fixture.url)
            tabs = self.decoded(self.tabs())
            self.assertGreater(len(tabs[0]["title"]), 16384)
        self.assertGreaterEqual(fixture.pongs, 1, "No automatic pong was observed")

    def test_timeout_is_bounded(self):
        with WebSocketFixture("hold") as fixture:
            self.write_state(websocket=fixture.url)
            before = time.monotonic()
            self.tabs("--timeout-ms", "60", code=6)
            self.assertLess(time.monotonic() - before, 2)

    def test_interrupt_is_bounded(self):
        with WebSocketFixture("hold") as fixture:
            self.write_state(websocket=fixture.url)
            process = subprocess.Popen(
                [BINARY, "tabs", "-b", "firefox", "--instance", INSTANCE,
                 "--format", "json", "--timeout-ms", "3000"],
                env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                self.assertTrue(fixture.request_seen.wait(2), "Fixture received no request")
                process.send_signal(signal.SIGINT)
                stdout, stderr = process.communicate(timeout=2)
                self.assertEqual(process.returncode, 6)
                self.assertFalse(stdout, "Interrupted command emitted data")
                self.assertTrue(PRIVATE not in stderr, "Interrupt diagnostic leaked fixture data")
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=2)

    def test_scoped_cookies_and_diagnostic_privacy(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url, capabilities={
                "browserName": "firefox", "browserVersion": "synthetic",
                "webSocketUrl": fixture.url, "moz:profile": str(self.profile)})
            flags = ("-b", "firefox", "--instance", INSTANCE, "--url", URL,
                     "--context", "default", "-ac")
            report = self.decoded(self.command(*flags))
            self.assertEqual(report["count"], 1)
            cookie = report["cookies"][0]
            self.assertTrue(cookie["value"] == PRIVATE, "Synthetic cookie extraction differed")
            self.assertEqual(cookie["context"], "default")
            self.assertTrue(cookie["http_only"] and cookie["session_only"])
            redacted = self.command(*flags, "--redact")
            self.assertTrue(PRIVATE not in redacted.stdout,
                            "Redaction retained a synthetic private value")
            doctor = self.command("doctor", "-b", "firefox", "--instance", INSTANCE)
            self.assertTrue(PRIVATE not in doctor.stdout,
                            "Doctor disclosed a synthetic debugger endpoint")
            self.assertTrue(str(self.profile) not in doctor.stdout,
                            "Doctor disclosed a private profile path")

    def test_ux_live_metadata_commands_do_not_request_cookies(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            # No browser flag: the verified managed manifest supplies Firefox.
            tabs = self.decoded(self.command("tabs", "--instance", INSTANCE))
            self.assertEqual(tabs[0]["id"], "synthetic-tab")
            urls = self.decoded(self.command("urls", "--instance", INSTANCE))
            self.assertEqual(urls, [URL])
            selected = self.decoded(self.command("urls", "--instance", INSTANCE,
                                                 "--tab", "synthetic-tab"))
            self.assertEqual(selected, [URL])
            self.assertTrue(fixture.methods)
            self.assertEqual(set(fixture.methods), {"browsingContext.getTree"})

    @staticmethod
    def binding(**changes):
        return dict({"context": "synthetic-tab", "url": URL,
                     "title": "Synthetic fixture", "userContext": "default"}, **changes)

    def cookie_methods(self, fixture):
        return [method for method in fixture.methods
                if method in ("storage.getCookies", "Network.getCookies")]

    def test_live_opaque_colon_ids_are_not_offline_short_refs(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for identifier in ("1:1", "opaque:tab:7", "0:00"):
                with self.subTest(identifier=identifier):
                    fixture.configure(tab_snapshots=[[self.binding(context=identifier)]])
                    tabs = self.decoded(self.tabs())
                    self.assertEqual(tabs[0]["id"], identifier)
                    self.assertEqual(tabs[0]["generation"], INSTANCE)
                    self.assertEqual(self.decoded(self.command("urls", "--instance", INSTANCE,
                        "--tab", identifier)), [URL])
                    report = self.decoded(self.command("cookies", "--instance", INSTANCE,
                                                       "--tab", identifier))
                    self.assertEqual(report["count"], 1)
                    self.assertEqual(report["source"]["tab"], identifier)
                    self.assertTrue(self.cookie_methods(fixture))

    def test_formal_id_duplicates_are_ambiguous_before_url_filter(self):
        duplicated = [self.binding(), self.binding(url=URL + "?other=1")]
        with WebSocketFixture(tab_snapshots=[duplicated]) as fixture:
            self.write_state(websocket=fixture.url)
            self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab",
                         "--url", URL, code=3)
            self.assertEqual(self.cookie_methods(fixture), [])

    def test_pre_cookie_scope_changes_make_no_cookie_rpc(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for change in ({"url": URL + "#fragment"}, {"url": URL + "?query=1"},
                           {"userContext": "other"}):
                with self.subTest(change=change):
                    fixture.configure(tab_snapshots=[
                        [self.binding()], [self.binding(**change)]])
                    self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab", code=3)
                    self.assertEqual(self.cookie_methods(fixture), [])
                    self.assertEqual(fixture.tab_reads, 2)

    def test_pre_cookie_duplicate_ids_make_no_cookie_rpc(self):
        # Both rows have the same ID, but only one has the expected URL.
        with WebSocketFixture(tab_snapshots=[[self.binding()],
                [self.binding(url=URL + "?other=1"), self.binding()]]) as fixture:
            self.write_state(websocket=fixture.url)
            self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab", code=2)
            self.assertEqual(self.cookie_methods(fixture), [])

    def test_post_cookie_changes_or_duplicates_discard_all_values(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for label, after in (
                    ("fragment", [self.binding(url=URL + "#changed")]),
                    ("query", [self.binding(url=URL + "?changed=1")]),
                    ("context", [self.binding(userContext="other")]),
                    ("removed", []),
                    ("duplicate", [self.binding(), self.binding()]),
                    ("duplicate with different URL", [self.binding(), self.binding(url=URL + "/other")])):
                with self.subTest(change=label):
                    fixture.configure(tab_snapshots=[
                        [self.binding()], [self.binding()], after])
                    self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab", code=6)
                    self.assertTrue(self.cookie_methods(fixture), "Post-check ran without acquisition")
                    self.assertEqual(fixture.tab_reads, 3)

    def test_title_only_change_preserves_binding_and_wire_cookie_metadata(self):
        records = [{"name": "sessionid", "domain": "127.0.0.1", "path": "/",
                    "value": {"type": "string", "value": PRIVATE},
                    "expiry": None}]
        partition = {"userContext": "default", "future": {"nested": [None, False, 3]}}
        with WebSocketFixture(records=records, partition=partition, tab_snapshots=[[self.binding()],
                [self.binding(title="Reloaded title")],
                [self.binding(title="Another title")]]) as fixture:
            self.write_state(websocket=fixture.url)
            selected = self.decoded(self.command("cookies", "--instance", INSTANCE,
                "--tab", "synthetic-tab"))
        with WebSocketFixture(records=records, partition=partition) as fixture:
            self.write_state(websocket=fixture.url)
            explicit = self.decoded(self.command("cookies", URL, "--instance", INSTANCE,
                                                 "--context", "default"))
        for report in (selected, explicit):
            report.pop("timings_ms", None)
            report.pop("process_usage", None)
            report["source"].pop("timing_ms", None)
        self.assertEqual(selected, explicit)
        self.assertEqual(list(selected["cookies"][0]), list(explicit["cookies"][0]))
        self.assertEqual(selected["cookies"][0]["partition"], partition)
        self.assertIsNone(selected["cookies"][0]["expires"])

    def test_live_metadata_listing_preserves_unknown_and_known_empty_fields(self):
        unknown = self.binding(url="")
        unknown.pop("title")
        unknown.pop("userContext")
        rows = [unknown, self.binding(context="second:opaque", title="", userContext="")]
        with WebSocketFixture(tab_snapshots=[rows]) as fixture:
            self.write_state(websocket=fixture.url)
            tabs = self.decoded(self.tabs())
            self.assertEqual(tabs, [
                {"id": "synthetic-tab", "url": "", "generation": INSTANCE,
                 "title": None, "context": None},
                {"id": "second:opaque", "url": URL, "generation": INSTANCE,
                 "title": "", "context": ""}])
            self.assertEqual(list(tabs[0]), ["id", "url", "generation", "title", "context"])
            self.assertEqual(self.cookie_methods(fixture), [])

    def test_cdp_pre_mismatch_and_post_duplicate_are_atomic(self):
        records = [{"name": "sessionid", "domain": "127.0.0.1", "path": "/",
                    "value": PRIVATE, "session": True, "secure": False}]
        with WebSocketFixture(records=records) as fixture:
            self.write_state(browser="chrome", websocket=fixture.url)
            for label, snapshots, code, acquired in (
                    ("pre URL", [[self.binding()], [self.binding(url=URL + "#changed")]], 3, False),
                    ("post URL", [[self.binding()], [self.binding()],
                                  [self.binding(url=URL + "?changed=1")]], 6, True),
                    ("post duplicate", [[self.binding()], [self.binding()],
                                        [self.binding(), self.binding()]], 6, True)):
                with self.subTest(change=label):
                    fixture.configure(tab_snapshots=snapshots)
                    self.command("cookies", "-b", "chrome", "--instance", INSTANCE,
                                 "--tab", "synthetic-tab", code=code)
                    self.assertEqual(bool(self.cookie_methods(fixture)), acquired)
                    self.assertTrue(all(method == "Network.getCookies"
                                        for method in self.cookie_methods(fixture)))
                    self.assertEqual("Target.attachToTarget" in fixture.methods, acquired)

    def test_unknown_context_and_known_empty_context_are_distinct(self):
        unknown = self.binding()
        unknown.pop("userContext")
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for before, after in ((unknown, self.binding(userContext="")),
                                  (self.binding(userContext=""), unknown)):
                with self.subTest(known_before="userContext" in before):
                    fixture.configure(tab_snapshots=[[before], [before], [after]])
                    listing = self.decoded(self.tabs())
                    self.assertEqual(listing[0]["context"], before.get("userContext"))
                    # Reset the fixture sequence after the independent listing.
                    fixture.tab_reads = 0
                    self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab", code=6)
                    self.assertTrue(self.cookie_methods(fixture))

    def test_pre_cookie_unknown_empty_context_change_is_not_a_wildcard(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for before, after in ((self.binding(userContext=None), self.binding(userContext="")),
                                  (self.binding(userContext=""), self.binding(userContext=None))):
                with self.subTest(known_before=before["userContext"] is not None):
                    fixture.configure(tab_snapshots=[[before], [after]])
                    self.command("cookies", "--instance", INSTANCE, "--tab", "synthetic-tab", code=3)
                    self.assertEqual(self.cookie_methods(fixture), [])

    def test_picker_duplicate_revalidation_refuses_before_cookie_rpc(self):
        # Reuse only the existing PTY driver, not its TestCase discovery.
        argv = sys.argv[:]
        try:
            sys.argv = [sys.argv[0], BINARY]
            from test_ux import UX
        finally:
            sys.argv = argv
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for refreshed in ([self.binding(), self.binding()],
                              [self.binding(url=URL + "/other"), self.binding()]):
                with self.subTest(duplicate_count=len(refreshed)):
                    fixture.configure(tab_snapshots=[[self.binding()], refreshed])
                    code, output, terminal = UX.terminal(self,
                        ["cookies", "--instance", INSTANCE, "--pick", "--json"], [b"1\n"])
                    self.assertEqual(code, 3, "Duplicate picker binding was accepted")
                    self.assertEqual(output, "")
                    self.assertNotIn(PRIVATE, terminal)
                    self.assertEqual(self.cookie_methods(fixture), [])

    def test_bidi_expiry_unknown_encoding_and_literal_secure(self):
        base = dict(name="sessionid", domain="127.0.0.1", path="/", secure=False,
                    httpOnly=True, sameSite="lax", value={"type": "string", "value": PRIVATE})
        records = [dict(base, name="absent"), dict(base, name="null", expiry=None),
                   dict(base, name="text", expiry="unknown"),
                   dict(base, name="fractional", expiry=4102444800.25),
                   dict(base, name="expired", expiry=1),
                   dict(base, name="secure_true", secure=True),
                   dict(base, name="secure_integer", secure=1),
                   dict(base, name="encoded", value={"type": "base64", "value": "U1lOVEhFVElD"})]
        partition = {"userContext": "default", "sourceOrigin": "https://top.test",
                     "future": {"nested": [None, False, 3]}}
        with WebSocketFixture(records=records, partition=partition) as fixture:
            self.write_state(websocket=fixture.url)
            report = self.decoded(self.command("cookies", URL, "--instance", INSTANCE, "--json"))
        cookies = {c["name"]: c for c in report["cookies"]}
        self.assertEqual(set(cookies), {"absent", "null", "text", "fractional",
                                        "secure_integer", "encoded"})
        self.assertTrue(cookies["absent"]["session_only"])
        for name in ("null", "text"):
            self.assertIsNone(cookies[name]["session_only"])
        self.assertEqual(cookies["text"]["expires"], "unknown")
        self.assertFalse(cookies["fractional"]["session_only"])
        self.assertEqual(cookies["fractional"]["expires"], 4102444800.25)
        self.assertEqual(cookies["secure_integer"]["secure"], 1)
        encoded = cookies["encoded"]
        self.assertIsNone(encoded["value"])
        self.assertEqual(encoded["protocol_value"], records[-1]["value"])
        self.assertEqual(encoded["value_encoding"], "base64")
        self.assertEqual(encoded["value_status"], "unsupported-encoding; raw protocol value retained")
        for cookie in cookies.values():
            self.assertEqual(cookie["partition"], partition)
            self.assertEqual(cookie["context"], "default")
            self.assertIsNone(cookie["origin_attributes"])
            self.assertTrue(cookie["host_only"])

    def test_live_required_metadata_errors_are_atomic(self):
        base = dict(name="sessionid", domain="127.0.0.1", path="/",
                    value={"type": "string", "value": PRIVATE})
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            # Missing/null and wrong-type validation for all three required fields.
            for field in ("name", "domain", "path"):
                for invalid in (None, 3):
                    with self.subTest(field=field, invalid=invalid):
                        record = dict(base)
                        record[field] = invalid
                        fixture.configure(records=[record])
                        self.command("cookies", URL, "--instance", INSTANCE, code=8)

    def test_cdp_literal_session_partition_and_unknown_expiry(self):
        base = dict(name="sessionid", domain="127.0.0.1", path="/", secure=False,
                    httpOnly=True, sameSite="Strict", value=PRIVATE)
        partition = {"topLevelSite": "https://top.test", "hasCrossSiteAncestor": True}
        records = [dict(base, name="session", session=True, expires=1),
                   dict(base, name="not_literal", session=1, expires=1),
                   dict(base, name="unknown", expires=None),
                   dict(base, name="future", session=False, expires=4102444800.5,
                        partitionKey=partition, partitionKeyOpaque=True),
                   dict(base, name="expired", session=False, expires=1)]
        with WebSocketFixture(records=records) as fixture:
            self.write_state(browser="chrome", websocket=fixture.url)
            report = self.decoded(self.command("cookies", URL, "-b", "chrome",
                                               "--instance", INSTANCE, "--json"))
        cookies = {c["name"]: c for c in report["cookies"]}
        self.assertEqual(set(cookies), {"session", "unknown", "future"})
        self.assertTrue(cookies["session"]["session_only"])
        self.assertIsNone(cookies["session"]["expires"])
        self.assertIsNone(cookies["unknown"]["session_only"])
        self.assertEqual(cookies["future"]["partition"], partition)
        self.assertTrue(cookies["future"]["partition_key_opaque"])
        self.assertEqual(cookies["future"]["same_site"], "Strict")
        self.assertEqual(cookies["future"]["expires"], 4102444800.5)

    def test_ux_live_presets_exact_name_and_unknown_expiry(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            common = ("--instance", INSTANCE, "--context", "default")
            report = self.decoded(self.command("cookies", URL, *common,
                                               "--name", "sessionid", "--json"))
            self.assertEqual(report["count"], 1)
            cookie = report["cookies"][0]
            self.assertIsNone(cookie["expires"])
            self.assertTrue(cookie["session_only"])
            empty = self.decoded(self.command("cookies", URL, *common, "--name", "session"))
            self.assertEqual(empty["count"], 0)
            self.assertEqual(empty["cookies"], [])
            session = self.decoded(self.command("session", URL, *common))
            self.assertEqual(session["count"], 1)
            self.assertTrue(session["sessions"])
            self.assertNotIn("cookies", session)
            redacted = self.command("session", URL, *common, "--redact")
            self.assertNotIn(PRIVATE, redacted.stdout)

    def test_live_storage_localstorage_and_indexeddb(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            report = self.decoded(self.command("storage", URL, "--instance", INSTANCE,
                                               "--context", "default"))
            self.assertEqual(report["count"], 3)
            self.assertEqual(report["source"]["tab"], "synthetic-tab")
            self.assertEqual(report["source"]["websocket_transport"], "builtin-rfc6455")
            values = {(r["area"], r["key"], json.dumps(r["value"], sort_keys=True))
                      for r in report["storage"]}
            self.assertIn(("localStorage", "session", '"SYNTHETIC-STORAGE-VALUE"'), values)
            self.assertIn(("indexeddb", "items#0", '{"id": 1, "value": "synthetic"}'), values)
            redacted = self.command("storage", URL, "--instance", INSTANCE,
                                    "--context", "default", "--redact")
            self.assertNotIn("SYNTHETIC-STORAGE-VALUE", redacted.stdout)
        with WebSocketFixture() as fixture:
            self.write_state(browser="chrome", websocket=fixture.url)
            report = self.decoded(self.command("storage", URL, "-b", "chrome",
                                               "--instance", INSTANCE))
            self.assertEqual(report["count"], 3)
            self.assertIn("Runtime.evaluate", fixture.methods)
            self.assertIn("Target.attachToTarget", fixture.methods)

    def test_ux_live_help_completion_and_conflicts_do_not_connect(self):
        with WebSocketFixture() as fixture:
            self.write_state(websocket=fixture.url)
            for command in ("tabs", "urls", "session", "cookies"):
                self.command(command, "--instance", INSTANCE, "--help")
            result = subprocess.run([BINARY, "__complete", "session", "--js"],
                                    env=self.env, capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stdout.splitlines(), ["--json"])
            self.command("cookies", URL, "--instance", INSTANCE, "-ac", code=2)
            self.command("session", URL, "--instance", INSTANCE, "--pick", code=2)
            self.command("urls", "--instance", INSTANCE, "-b", "chrome", code=2)
            self.assertEqual(fixture.connections, 0)

    def fake_driver_environment(self, mode, websocket):
        driver = self.home / "synthetic-geckodriver"
        driver.write_text("#!" + sys.executable + "\n" + FAKE_DRIVER)
        driver.chmod(0o700)
        return dict(self.env, BSESS_GECKODRIVER_BINARY=str(driver),
                    BSESS_FIREFOX_BINARY=sys.executable,
                    BSESS_TEST_HTTP_MODE=mode, BSESS_TEST_WEBSOCKET=websocket)

    def test_http_errors_cleanup_failed_launch(self):
        original = set(self.root.iterdir())
        for mode in ("malformed", "error"):
            with self.subTest(mode=mode):
                env = self.fake_driver_environment(mode, "ws://127.0.0.1:1/synthetic")
                self.command("browser", "launch", "firefox", "--headless", "--temporary",
                             "--timeout-ms", "1500", code=8, env=env)
                self.assertEqual(set(self.root.iterdir()), original,
                                 "Failed synthetic launch left runtime files")

    def test_http_partial_response_and_managed_cleanup(self):
        with WebSocketFixture() as fixture:
            env = self.fake_driver_environment("normal", fixture.url)
            launched = self.decoded(self.command(
                "browser", "launch", "firefox", "--headless", "--temporary",
                "--timeout-ms", "2000", env=env))
            ident = launched["id"]
            directory = self.root / ident
            manifest = self.root / (ident + ".json")
            stopped = False
            try:
                self.assertEqual(directory.stat().st_mode & 0o777, 0o700)
                self.assertEqual(manifest.stat().st_mode & 0o777, 0o600)
                state = json.loads(manifest.read_text())
                child = state["pid"]
                identity = process_identity(child)
                self.assertGreater(len(manifest.read_bytes()), 16384)
                outside = self.home / "outside"
                outside.mkdir()
                marker = outside / "synthetic-keep"
                marker.write_text("synthetic only")
                (directory / "profile" / "synthetic-link").symlink_to(
                    outside, target_is_directory=True)
                self.command("browser", "stop", "--instance", ident)
                stopped = True
                self.assertFalse(directory.exists(), "Managed directory survived stop")
                self.assertFalse(manifest.exists(), "Managed manifest survived stop")
                self.assertTrue(marker.is_file(), "Cleanup followed a profile symlink")
                self.assertTrue(identity is not None and process_identity(child) != identity,
                                "Synthetic driver process survived stop")
                self.assertEqual(fixture.methods,
                                 ["browsingContext.getTree", "browsingContext.navigate"])
            finally:
                if not stopped and manifest.exists():
                    # The only valid instance stopped here belongs to our
                    # explicitly launched synthetic driver, never the sentinel.
                    self.command("browser", "stop", "--instance", ident)

    def test_failed_launch_output_stops_owned_instance(self):
        with WebSocketFixture() as fixture:
            env = self.fake_driver_environment("normal", fixture.url)
            destination = self.home / "already-exists"
            destination.write_text("SYNTHETIC-KEEP")
            original = set(self.root.iterdir())
            self.command("browser", "launch", "firefox", "--headless", "--temporary",
                         "--timeout-ms", "2000", "--output", str(destination), code=7, env=env)
            self.assertEqual(destination.read_text(), "SYNTHETIC-KEEP")
            self.assertEqual(set(self.root.iterdir()), original,
                             "Output failure left an orphan managed instance or metadata")


if __name__ == "__main__":
    unittest.main()

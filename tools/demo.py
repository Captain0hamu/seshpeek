#!/usr/bin/env python3
"""Run the real TUI or record TUI/CLI output using a synthetic Firefox profile."""
import argparse
import codecs
from contextlib import closing, contextmanager
import errno
import fcntl
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import pty
import re
import selectors
import signal
import sqlite3
import struct
import subprocess
import sys
import tempfile
import termios
import time

COLS, ROWS = 106, 32
URLS = ("https://studio.test/projects", "https://docs.test/guide", "https://shop.test/cart")
TITLES = ("Project dashboard", "Developer guide", "Shopping cart")
COOKIES = (("studio.test", "sessionid", "DUMMY-SESSION"),
           ("studio.test", "csrftoken", "TEST-CSRF"),
           ("studio.test", "theme", "DUMMY-DARK"),
           ("docs.test", "sessionid", "DUMMY-DOCS"))


def mozlz4(value):
    raw = json.dumps(value, separators=(",", ":"), sort_keys=True).encode()
    length = len(raw)
    extra = bytearray()
    if length >= 15:
        remaining = length - 15
        while remaining >= 255:
            extra.append(255)
            remaining -= 255
        extra.append(remaining)
    return b"mozLz40\0" + struct.pack("<I", length) + bytes([min(length, 15) << 4]) + extra + raw


def make_fixture(root):
    """Never accept a user-supplied profile; fail if the destination exists."""
    profile = root / "profile"
    profile.mkdir(mode=0o700)
    backup = profile / "sessionstore-backups"
    backup.mkdir(mode=0o700)
    snapshot = {"windows": [{"tabs": [
        {"entries": [{"url": url, "title": title}], "index": 1, "userContextId": 0}
        for url, title in zip(URLS, TITLES)]}]}
    (backup / "recovery.jsonlz4").write_bytes(mozlz4(snapshot))
    with closing(sqlite3.connect(profile / "cookies.sqlite")) as db, db:
        db.execute("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,"
                   "expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT,"
                   "sameSite INTEGER,isPartitionedAttributeSet INTEGER)")
        db.executemany("INSERT INTO moz_cookies VALUES (?, '/', ?, ?, 4102444800, 1, 1, '', 0, 0)",
                       COOKIES)
    for path in profile.rglob("*"):
        if path.is_file():
            path.chmod(0o600)
    return profile


def environment(root):
    # Allowlist, not an inherited desktop environment or browser configuration.
    env = {"PATH": os.defpath, "LANG": "C.UTF-8", "LC_ALL": "C.UTF-8",
           "TERM": "xterm-256color", "HOME": str(root / "home"),
           "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + str(root / "no-bus")}
    for key, name in (("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
                      ("XDG_CACHE_HOME", "cache"), ("XDG_STATE_HOME", "state"),
                      ("XDG_RUNTIME_DIR", "runtime"), ("TMPDIR", "tmp")):
        env[key] = str(root / name)
    for key in ("HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
                "XDG_STATE_HOME", "XDG_RUNTIME_DIR", "TMPDIR"):
        Path(env[key]).mkdir(mode=0o700)
    return env


@contextmanager
def sandbox(binary):
    # /tmp/opencode is preferred when available; never use the caller's TMPDIR.
    base = "/tmp/opencode" if Path("/tmp/opencode").is_dir() else "/tmp"
    with tempfile.TemporaryDirectory(prefix="seshpeek-demo-", dir=base) as name:
        root = Path(name)
        profile = make_fixture(root)
        env = environment(root)
        registry = Path(env["HOME"]) / ".mozilla/firefox"
        registry.mkdir(parents=True, mode=0o700)
        (registry / "profiles.ini").write_text(
            "[Profile0]\nName=synthetic-demo\nIsRelative=0\nPath=" + str(profile) + "\nDefault=1\n")
        (registry / "profiles.ini").chmod(0o600)
        command = [str(binary), "tui", "--profile", str(profile), "--redact", "--color", "always"]
        yield root, profile, env, command


def preflight(binary, root, profile, env):
    result = subprocess.run([str(binary), "tabs", "--profile", str(profile), "--format", "json"],
                            cwd=root, env=env, capture_output=True, timeout=10)
    if result.returncode:
        raise RuntimeError("Synthetic CLI preflight failed (output withheld)")
    try:
        data = json.loads(result.stdout)
        tabs = data if isinstance(data, list) else data["tabs"]
        if [tab["url"] for tab in tabs] != list(URLS):
            raise ValueError()
    except (ValueError, KeyError, TypeError):
        raise RuntimeError("Synthetic CLI preflight returned unexpected metadata") from None


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            # Only the process group created by this script, never external PIDs.
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
    process.wait(timeout=3)


@contextmanager
def signals():
    def interrupted(number, frame):
        raise KeyboardInterrupt()
    saved = {number: signal.signal(number, interrupted)
             for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)}
    try:
        yield
    finally:
        for number, handler in saved.items():
            signal.signal(number, handler)


def interactive(command, root, env):
    # Inherit the terminal, not the environment. Keep the parent to clean the fixture.
    process = subprocess.Popen(command, cwd=root, env=env, start_new_session=True)
    try:
        return process.wait()
    finally:
        stop(process)


class Recorder:
    def __init__(self, command, root, env):
        self.screen = self.stream = self.decoder = None
        self.raw = bytearray()
        self.master, self.slave = pty.openpty()
        fcntl.ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        self.saved = termios.tcgetattr(self.slave)
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.master, selectors.EVENT_READ)
        self.process = subprocess.Popen(command, cwd=root, env=env, stdin=self.slave,
                                        stdout=self.slave, stderr=self.slave, start_new_session=True)

    def close(self):
        stop(self.process)
        self.selector.close()
        os.close(self.master)
        os.close(self.slave)

    def _emulate(self):
        # Raw CLI capture and cleanup guards need only the standard library.
        if self.screen is None:
            import pyte
            self.screen = pyte.Screen(COLS, ROWS)
            self.stream = pyte.Stream(self.screen)
            self.decoder = codecs.getincrementaldecoder("utf-8")("replace")

    def wait(self, predicate, timeout=8):
        self._emulate()
        deadline = time.monotonic() + timeout
        while True:
            text = "\n".join(self.screen.display)
            if predicate(text):
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not self.selector.select(remaining):
                raise RuntimeError("Timed out awaiting synthetic TUI acknowledgement (output withheld)")
            try:
                chunk = os.read(self.master, 65536)
            except OSError as error:
                if error.errno != errno.EIO:
                    raise
                chunk = b""
            if not chunk:
                raise RuntimeError("TUI exited before acknowledgement (output withheld)")
            self.raw.extend(chunk)
            if len(self.raw) > 2 * 1024 * 1024:
                raise RuntimeError("Synthetic PTY capture exceeded 2 MiB")
            if any(value.encode() in self.raw for _, _, value in COOKIES):
                raise RuntimeError("Redaction check failed; no artifact written")
            self.stream.feed(self.decoder.decode(chunk))

    def step(self, keys, text, selected=None):
        self._emulate()
        if keys:
            # Discard the previous screen's predicate until the next real redraw.
            self.screen.reset()
            os.write(self.master, keys)
        self.wait(lambda screen: text in screen and "[idle]" in screen
                  and "Candidates only; extraction is not authentication." in screen
                  and (selected is None or any("> " in line and selected in line
                                               for line in screen.splitlines())))

    def capture(self, timeout=10):
        """Drain a finite CLI process, including bytes queued immediately before exit."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if not self.selector.select(0.05):
                if self.process.poll() is not None:
                    if self.process.returncode != 0:
                        raise RuntimeError("Synthetic CLI failed (output withheld)")
                    if any(value.encode() in self.raw for value in ("DUMMY-", "TEST-")):
                        raise RuntimeError("Redaction check failed; no artifact written")
                    return bytes(self.raw)
                continue
            chunk = os.read(self.master, 65536)
            self.raw.extend(chunk)
            if len(self.raw) > 2 * 1024 * 1024:
                raise RuntimeError("Synthetic PTY capture exceeded 2 MiB")
        raise RuntimeError("Timed out awaiting synthetic CLI exit (output withheld)")


def font_path(explicit):
    candidates = [explicit, os.environ.get("DEMO_FONT"),
                  "/run/current-system/sw/share/fonts/truetype/DejaVuSansMono.ttf"]
    candidates += sorted(str(path) for path in Path("/nix/store").glob(
        "*-dejavu-fonts-*/share/fonts/truetype/DejaVuSansMono.ttf"))
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return Path(candidate).resolve()
    raise RuntimeError("Provide --font /path/to/DejaVuSansMono.ttf (nixpkgs.dejavu_fonts)")


def render(screen, font):
    from PIL import Image, ImageDraw, ImageFont
    face = ImageFont.truetype(str(font), 15)
    width, height, pad = 10, 21, 18
    image = Image.new("RGB", (COLS * width + pad * 2, ROWS * height + pad * 2), "#12121c")
    draw = ImageDraw.Draw(image)
    colors = {"default": "#dedee9", "black": "#12121c", "white": "#dedee9",
              "magenta": "#c89aff", "brightmagenta": "#d9b5ff", "cyan": "#89dceb",
              "green": "#a6e3a1", "yellow": "#f9e2af", "red": "#f38ba8",
              "blue": "#89b4fa", "brown": "#f9e2af"}
    def color(value, default):
        if value == "default":
            return default
        if value in colors:
            return colors[value]
        if len(value) == 6 and all(c in "0123456789abcdefABCDEF" for c in value):
            return "#" + value
        return default
    for row in range(ROWS):
        for column in range(COLS):
            cell = screen.buffer[row][column]
            fg, bg = color(cell.fg, "#dedee9"), color(cell.bg, "#12121c")
            if cell.reverse:
                fg, bg = bg, fg
            x, y = pad + column * width, pad + row * height
            draw.rectangle((x, y, x + width - 1, y + height - 1), fill=bg)
            draw.text((x, y), cell.data, font=face, fill=fg)
    return image


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def record(binary, output, font):
    # These are actual key writes and acknowledged terminal screens, not mock UI.
    steps = [(b"", "Tabs:", "Project dashboard", 1700),
             (b"j", "Tabs:", "Developer guide", 900),
             (b"k", "Tabs:", "Project dashboard", 800),
             (b"\r", "Choose extraction item", None, 1300),
             (b"j", "Choose extraction item", "Session candidates", 1000),
             (b"\r", "Result [REDACTED]", None, 2000),
             (b"j" * 27, "Result [REDACTED]", None, 2400),
             (b"h", "Choose extraction item", None, 900),
             (b"h", "Tabs:", "Project dashboard", 900),
             (b"?", "Help / key bindings", None, 2200),
             (b"?", "Tabs:", "Project dashboard", 1100)]
    frames, proofs = [], []
    with sandbox(binary) as (root, profile, env, command):
        preflight(binary, root, profile, env)
        terminal = Recorder(command, root, env)
        try:
            for keys, expected, selected, duration in steps:
                terminal.step(keys, expected, selected)
                frames.append(render(terminal.screen, font))
                text = "\n".join(terminal.screen.display)
                if keys == b"j" * 27 and not all(value in text for value in
                        ('"name": "sessionid"', '"value": "[redacted]"')):
                    raise RuntimeError("Expected redacted synthetic candidate was not visible")
                proofs.append({"keys_hex": keys.hex(), "acknowledgement": expected,
                               "selected": selected, "duration_ms": duration,
                               "screen_sha256": hashlib.sha256(text.encode()).hexdigest()})
            os.write(terminal.master, b"q")
            if terminal.process.wait(timeout=5) != 0:
                raise RuntimeError("Synthetic TUI did not exit successfully")
            if termios.tcgetattr(terminal.slave) != terminal.saved:
                raise RuntimeError("TUI did not restore terminal attributes")
            raw_hash = hashlib.sha256(terminal.raw).hexdigest()
        finally:
            terminal.close()
    output.parent.mkdir(parents=True, exist_ok=True)
    frames[0].save(output, save_all=True, append_images=frames[1:],
                   duration=[step[3] for step in steps], loop=0, optimize=False, disposal=2)
    payload = json.dumps({"urls": URLS, "titles": TITLES, "cookies": COOKIES}, sort_keys=True).encode()
    metadata = {"schema": 1, "fixture": "synthetic Firefox; .test only; DUMMY/TEST values",
                "fixture_payload_sha256": hashlib.sha256(payload).hexdigest(),
                "generator_sha256": sha(Path(__file__).resolve()),
                "binary_sha256": sha(binary), "gif_sha256": sha(output),
                "font_file": str(font), "font_sha256": sha(font),
                "columns": COLS, "rows": ROWS, "cell_pixels": [10, 21], "padding_pixels": 18,
                "dependencies": {name: importlib.metadata.version(name) for name in ("pyte", "Pillow")},
                "pty_bytes_sha256": raw_hash, "redaction": "--redact; dummy values absent from PTY bytes",
                "command": ["seshpeek", "tui", "--profile", "<owned synthetic fixture>",
                            "--redact", "--color", "always"],
                "quit_key_hex": "71", "exit_code": 0, "terminal_restored": True, "frames": proofs}
    output.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")


CLI_COMMANDS = (("tabs",), ("urls",), ("session", URLS[0], "--redact"))


def capture_cli(binary, root, env, arguments):
    terminal = Recorder([str(binary), *arguments], root, env)
    try:
        return terminal.capture()
    finally:
        terminal.close()


def source_provenance(binary):
    """Identify the local CMake source tree; never imply release binary equivalence."""
    cache = binary.parent / "CMakeCache.txt"
    if not cache.is_file():
        return {"available": False, "reason": "No adjacent CMakeCache.txt"}
    prefix = "CMAKE_HOME_DIRECTORY:INTERNAL="
    source = next((line[len(prefix):] for line in cache.read_text().splitlines()
                   if line.startswith(prefix)), None)
    if source is None:
        return {"available": False, "reason": "No CMake source directory"}
    def git(*args):
        return subprocess.check_output(["git", "-C", source, *args])
    status = git("status", "--porcelain", "--untracked-files=normal")
    return {"available": True, "commit": git("rev-parse", "HEAD").decode().strip(),
            "dirty": bool(status), "status": status.decode().splitlines(),
            "tracked_diff_sha256": hashlib.sha256(git("diff", "HEAD", "--binary")).hexdigest(),
            "scope": "Local CMake source tree at recording; not a public binary identity claim"}


def record_cli(binary, output, font):
    import pyte
    frames, proofs, commands = [], [], []
    provenance = source_provenance(binary)
    with sandbox(binary) as (root, profile, env, _):
        preflight(binary, root, profile, env)
        # Verify discovery through disposable HOME, without a profile flag or inherited env.
        tabs = subprocess.run([str(binary), "tabs", "--format", "json"], cwd=root, env=env,
                              capture_output=True, timeout=10, check=True)
        data = json.loads(tabs.stdout)
        if [tab["url"] for tab in (data if isinstance(data, list) else data["tabs"])] != list(URLS):
            raise RuntimeError("Discovered synthetic tabs did not match fixture")
        version = subprocess.check_output([str(binary), "--version"], cwd=root, env=env,
                                          timeout=10).decode().strip()
        for arguments in CLI_COMMANDS:
            raw = capture_cli(binary, root, env, arguments)
            text = raw.decode("utf-8")
            plain = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "", text)
            if arguments[0] == "tabs":
                urls = []
                for line in plain.splitlines():
                    match = re.match(r"URL:\s+(\S+)", line.strip())
                    if match:
                        urls.append(match.group(1))
                if urls != list(URLS) or not all(title in plain for title in TITLES):
                    raise RuntimeError("CLI tabs did not match fixture")
            if arguments[0] == "urls" and plain.splitlines() != list(URLS):
                raise RuntimeError("CLI urls did not match fixture")
            if arguments[0] == "session" and not all(value in plain for value in (
                    "Name: sessionid", "Name: csrftoken", "Value: [redacted]", "Role: session",
                    "Role: csrf", "Source: moz_cookies", "Record kind: cookie-candidate",
                    "Validation: not-tested")):
                raise RuntimeError("CLI session candidate evidence missing")
            # Interpret all actual PTY bytes before paginating terminal rows. Only the
            # command label/page indicator is scripted; no output is synthesized.
            terminal = pyte.Screen(COLS, 512)
            pyte.Stream(terminal).feed(text)
            used = max(index for index, line in enumerate(terminal.display) if line.strip()) + 1
            pages = (used + ROWS - 3) // (ROWS - 2)
            command = ["seshpeek", *arguments]
            commands.append({"argv": command, "exit_code": 0, "keys_hex": "",
                             "pty_bytes_sha256": hashlib.sha256(raw).hexdigest(),
                             "output_rows": used, "pages": pages})
            for page in range(pages):
                screen = pyte.Screen(COLS, ROWS)
                label = "$ " + " ".join(command)
                pyte.Stream(screen).feed("\x1b[36m" + label + "\x1b[0m\r\n")
                for row in range(ROWS - 2):
                    source_row = page * (ROWS - 2) + row
                    if source_row < used:
                        screen.buffer[row + 2].update(
                            {column: terminal.buffer[source_row][column] for column in range(COLS)})
                duration = 3500 if arguments[0] == "tabs" else (2300 if arguments[0] == "urls" else 3700)
                if pages > 1:
                    pyte.Stream(screen).feed("\x1b[33m[output page " + str(page + 1) + "/" +
                                             str(pages) + "; scripted pagination]\x1b[0m")
                frames.append(render(screen, font))
                proofs.append({"command_index": len(commands) - 1, "page": page + 1,
                               "duration_ms": duration, "screen_sha256": hashlib.sha256(
                                   "\n".join(screen.display).encode()).hexdigest()})
    output.parent.mkdir(parents=True, exist_ok=True)
    frames[0].save(output, save_all=True, append_images=frames[1:],
                   duration=[proof["duration_ms"] for proof in proofs], loop=0,
                   optimize=False, disposal=2)
    payload = json.dumps({"urls": URLS, "titles": TITLES, "cookies": COOKIES}, sort_keys=True).encode()
    metadata = {"schema": 1, "mode": "cli", "generator_version": 1,
                "python_version": sys.version.split()[0], "binary_version": version,
                "source": provenance, "fixture": "synthetic Firefox; .test only; DUMMY/TEST values",
                "fixture_version": 1, "fixture_payload_sha256": hashlib.sha256(payload).hexdigest(),
                "generator_sha256": sha(Path(__file__).resolve()), "binary_sha256": sha(binary),
                "gif_sha256": sha(output), "font_file": str(font), "font_sha256": sha(font),
                "dependencies": {name: importlib.metadata.version(name) for name in ("pyte", "Pillow")},
                "columns": COLS, "rows": ROWS, "cell_pixels": [10, 21], "padding_pixels": 18,
                "commands": commands, "frames": proofs,
                "presentation": "Scripted command labels and pagination; actual per-process PTY output only",
                "redaction": "DUMMY-/TEST- absent from all PTY output; session --redact",
                "profile_discovery": "Disposable HOME/.mozilla/firefox/profiles.ini; owned absolute fixture path",
                "cleanup": "Child processes reaped; disposable fixture removed; no raw PTY logs saved"}
    output.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--run", action="store_true", help="Interact with the disposable synthetic TUI")
    parser.add_argument("--cli", action="store_true", help="Record actual CLI output instead of the default TUI")
    parser.add_argument("--output", type=Path, help="Record GIF plus same-stem JSON provenance")
    parser.add_argument("--font", help="Pinned DejaVuSansMono.ttf path (or DEMO_FONT)")
    args = parser.parse_args(argv)
    if args.run == (args.output is not None):
        parser.error("choose exactly one of --run or --output")
    if args.cli and args.run:
        parser.error("--cli requires --output and cannot be used with --run")
    binary = args.binary.resolve(strict=True)
    try:
        with signals():
            if args.run:
                with sandbox(binary) as (root, profile, env, command):
                    preflight(binary, root, profile, env)
                    return interactive(command, root, env)
            (record_cli if args.cli else record)(binary, args.output.resolve(), font_path(args.font))
    except KeyboardInterrupt:
        return 130
    except (RuntimeError, ImportError, subprocess.TimeoutExpired) as error:
        parser.exit(1, "Demo failed: " + str(error) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

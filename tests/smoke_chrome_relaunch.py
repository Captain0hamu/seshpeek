#!/usr/bin/env python3
"""Real Google Chrome relaunch smoke with an isolated synthetic profile only."""
import hashlib
import http.server
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time


HTML = (b"<!doctype html><html><head><title>relaunch fixture</title></head>"
        b"<body>synthetic relaunch fixture</body></html>")


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Set-Cookie",
                         "synthetic_persist=synthetic-cookie-value; Max-Age=3600; "
                         "Path=/; SameSite=Lax")
        self.send_header("Content-Length", str(len(HTML)))
        self.end_headers()
        self.wfile.write(HTML)

    def log_message(self, *args):
        pass


def snapshot(base):
    result = {}
    for path in sorted(base.rglob("*")):
        if path.is_symlink():
            continue
        relative = str(path.relative_to(base))
        if path.is_file():
            stat = path.lstat()
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            result[relative] = (stat.st_size, stat.st_mode, stat.st_ino,
                                stat.st_mtime_ns, stat.st_ctime_ns, digest)
        elif path.is_dir():
            result[relative + "/"] = ("dir",)
    return result


def cookie_rows(root, profile):
    rows = []
    for database in profile.rglob("Cookies"):
        if not database.is_file():
            continue
        copy = root / "cookies-probe.sqlite"
        try:
            shutil.copyfile(database, copy)
            connection = sqlite3.connect(copy)
            try:
                rows = connection.execute(
                    "SELECT host_key, name, value, substr(encrypted_value, 1, 3), "
                    "length(encrypted_value) FROM cookies").fetchall()
            finally:
                connection.close()
        except (OSError, sqlite3.Error):
            rows = []
        finally:
            copy.unlink(missing_ok=True)
        if rows:
            return rows
    return rows


def find_chrome():
    candidate = os.environ.get("BSESS_CHROME_BINARY")
    if candidate and Path(candidate).is_file():
        return candidate
    for name in ("google-chrome-stable", "google-chrome"):
        found = shutil.which(name)
        if found:
            return found
    raise RuntimeError("Google Chrome binary not found")


def main():
    if len(sys.argv) != 2:
        print("usage: smoke_chrome_relaunch.py /path/to/seshpeek", file=sys.stderr)
        return 2
    binary = str(Path(sys.argv[1]).resolve())
    chrome = find_chrome()
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    url = f"http://127.0.0.1:{server.server_port}/"
    child = None
    cleanup_failed = False
    summary = {"status": "FAIL", "cleanup": "FAIL"}
    try:
        with tempfile.TemporaryDirectory(prefix="seshpeek-chrome-relaunch-") as temporary:
            root = Path(temporary)
            for name in ("home", "runtime", "config", "data", "cache"):
                (root / name).mkdir(mode=0o700)
            env = {
                "PATH": os.environ.get("PATH", ""),
                "HOME": str(root / "home"),
                "XDG_RUNTIME_DIR": str(root / "runtime"),
                "XDG_CONFIG_HOME": str(root / "config"),
                "XDG_DATA_HOME": str(root / "data"),
                "XDG_CACHE_HOME": str(root / "cache"),
                "TMPDIR": str(root / "runtime"),
                "LANG": "C.UTF-8",
                "LC_ALL": "C.UTF-8",
            }
            for key in ("ASAN_OPTIONS", "UBSAN_OPTIONS", "LD_LIBRARY_PATH"):
                if key in os.environ:
                    env[key] = os.environ[key]
            profile = root / "profile"
            profile.mkdir(mode=0o700)
            child = subprocess.Popen(
                [chrome, "--user-data-dir=" + str(profile), "--headless=new",
                 "--no-first-run", "--no-default-browser-check",
                 "--remote-debugging-address=127.0.0.1", "--remote-debugging-port=0", url],
                env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                start_new_session=True)
            deadline = time.monotonic() + 75
            while time.monotonic() < deadline:
                rows = cookie_rows(root, profile)
                if rows:
                    break
                if child.poll() is not None:
                    raise RuntimeError("Chrome exited before persisting synthetic cookie")
                time.sleep(0.5)
            else:
                raise RuntimeError("timed out waiting for Chrome cookie persistence")
            if not any(row[1] == "synthetic_persist" and row[3] in (b"v10", b"v11")
                       for row in rows):
                raise RuntimeError("persisted cookie was not Chrome v10/v11 encrypted")
            child.terminate()
            try:
                child.wait(timeout=10)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                child.wait(timeout=5)
            child = None
            time.sleep(0.5)
            before = snapshot(profile)
            completed = subprocess.run(
                [binary, "cookies", url, "-b", "chrome", "--profile", str(profile),
                 "--relaunch", "--format", "json"],
                env=env, capture_output=True, text=True, timeout=120)
            if completed.returncode != 0:
                raise RuntimeError(
                    f"relaunch CLI failed with exit {completed.returncode}: "
                    + completed.stderr.replace("\n", " | ")[:400])
            report = json.loads(completed.stdout)
            cookies = report.get("cookies") or []
            match = [cookie for cookie in cookies if cookie.get("name") == "synthetic_persist"]
            if not match or match[0].get("value") != "synthetic-cookie-value":
                raise RuntimeError("relaunch did not recover the synthetic persistent cookie")
            source = report.get("source") or {}
            if not (source.get("relaunch") is True and source.get("profile_copy") is True
                    and source.get("validation") == "not_performed"):
                raise RuntimeError("relaunch source metadata is incomplete")
            after = snapshot(profile)
            if before != after:
                raise RuntimeError("relaunch modified the source profile")
            workspace = root / "runtime" / "bsess"
            leftovers = sorted(
                path.name for path in workspace.iterdir()
                if path.name.startswith("relaunch")) if workspace.is_dir() else []
            if leftovers:
                raise RuntimeError("relaunch left temporary workspace behind")
            summary.update(status="PASS", cookie_restored=True,
                           profile_unchanged=True,
                           copied_bytes=source.get("copied_bytes"))
    except Exception as error:
        summary["error"] = str(error)
    finally:
        if child is not None and child.poll() is None:
            try:
                os.killpg(child.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                cleanup_failed = True
        summary["cleanup"] = "FAIL" if cleanup_failed else "PASS"
        server.shutdown()
        server.server_close()
    print(json.dumps(summary, sort_keys=True))
    return 0 if summary["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())

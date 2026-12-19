#!/usr/bin/env python3
"""Real-keyring and real-NSS smoke for saved passwords; synthetic isolated profiles only."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time

SERVICE = "org.freedesktop.secrets"
ROOT_PATH = "/org/freedesktop/secrets"
SERVICE_IFACE = "org.freedesktop.Secret.Service"
COLLECTION_IFACE = "org.freedesktop.Secret.Collection"
PRIVATE_ROOT = "BSESS_PASSWORD_SMOKE_PRIVATE_ROOT"


class SmokeError(Exception):
    pass


def require(condition, message):
    if not condition:
        raise SmokeError(message)


def isolated_session(binary):
    require(shutil.which("dbus-run-session"), "dbus-run-session missing")
    with tempfile.TemporaryDirectory(prefix="password-smoke-") as tmp:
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
        keep = ("PATH", "LD_LIBRARY_PATH", "GI_TYPELIB_PATH", "PYTHONPATH", "PYTHONHOME",
                "NIX_LD", "NIX_LD_LIBRARY_PATH", "BSESS_NSS_LIBRARY", "BSESS_NSS_TOOLS",
                "BSESS_FIREFOX_BINARY", "BSESS_CHROME_BINARY")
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
        try:
            result = json.loads(child.stdout)
        except (ValueError, TypeError):
            raise SmokeError(f"isolated child produced no summary (exit={child.returncode})") from None
        require(isinstance(result, dict), "invalid isolated child summary")
    require(not root.exists(), "isolated HOME/runtime cleanup failed")
    result["cleanup"] = "PASS" if child.returncode == 0 else result.get("cleanup", "FAIL")
    print(json.dumps(result, sort_keys=True))
    return child.returncode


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
    from cryptography.hazmat.primitives import hashes, padding
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.kdf.pbkdf2 import PBKDF2HMAC

    bus = Gio.DBusConnection.new_for_address_sync(
        os.environ["DBUS_SESSION_BUS_ADDRESS"],
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT
        | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
    keyring = None
    summary = {"status": "FAIL", "cleanup": "FAIL"}
    master = secrets.token_urlsafe(32)
    passphrase = secrets.token_urlsafe(24)
    stage = "keyring-start"

    def call(destination, path, interface, method, parameters, signature):
        return bus.call_sync(destination, path, interface, method, parameters,
                             GLib.VariantType(signature), Gio.DBusCallFlags.NO_AUTO_START,
                             5000, None).unpack()

    def run(*argv, env=None, allow_secret=False):
        child_env = dict(os.environ if env is None else env)
        if env is None and os.environ.get("BSESS_NSS_LIBRARY"):
            child_env.setdefault("BSESS_NSS_LIBRARY", os.environ["BSESS_NSS_LIBRARY"])
        if env is None and os.environ.get("LD_LIBRARY_PATH"):
            child_env.setdefault("LD_LIBRARY_PATH", os.environ["LD_LIBRARY_PATH"])
        # NSS itself retains a small one-time allocation after NSS_Shutdown.
        child_env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
        completed = subprocess.run(
            [binary, *argv, "--format", "json"], env=child_env, capture_output=True, text=True,
            timeout=45)
        require(master not in completed.stdout and master not in completed.stderr,
                "master password leaked to CLI output")
        require(passphrase not in completed.stdout and passphrase not in completed.stderr,
                "key-store passphrase leaked to CLI output")
        if not allow_secret:
            require("synthetic-password" not in completed.stdout
                    and "synthetic-password" not in completed.stderr,
                    "saved password leaked to diagnostics")
        if completed.returncode:
            reason = ""
            for safe in ("default-collection-missing", "chrome-item-missing",
                         "collection-locked-manual-unlock-required", "multiple-chrome-items",
                         "invalid-or-failed-key-store-reply", "deadline-exceeded",
                         "libnss3-unavailable", "key4-missing"):
                if safe in completed.stderr:
                    reason = " reason=" + safe
                    break
            tail = " stderr=" + completed.stderr.replace("\n", " | ")[:300]
            raise SmokeError(f"{stage}: CLI exit={completed.returncode}{reason}{tail}")
        try:
            return json.loads(completed.stdout)
        except ValueError:
            raise SmokeError(f"{stage}: CLI returned invalid JSON") from None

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
            require(keyring.poll() is None, "gnome-keyring-daemon exited before secrets service")
            require(time.monotonic() < deadline, "gnome-keyring-daemon startup timeout")
            time.sleep(0.05)
        collection = call(SERVICE, ROOT_PATH, SERVICE_IFACE, "ReadAlias",
                          GLib.Variant("(s)", ("default",)), "(o)")[0]
        if collection == "/":
            collection, prompt = call(
                SERVICE, ROOT_PATH, SERVICE_IFACE, "CreateCollection",
                GLib.Variant("(a{sv}s)", ({
                    "org.freedesktop.Secret.Collection.Label": GLib.Variant("s", "Synthetic smoke"),
                }, "default")), "(oo)")
            require(collection != "/" and prompt == "/",
                    "private collection creation unexpectedly requires GUI prompt")
        locked = call(SERVICE, collection, "org.freedesktop.DBus.Properties", "Get",
                      GLib.Variant("(ss)", (COLLECTION_IFACE, "Locked")), "(v)")[0]
        require(locked is False, "private default collection is locked")

        stage = "secret-service-store"
        stored = subprocess.run(
            ["secret-tool", "store", "--label=Chrome Safe Storage", "application", "chrome"],
            input=passphrase.encode(), capture_output=True, timeout=15)
        require(stored.returncode == 0, "secret-tool could not store synthetic Chrome key")
        looked_up = subprocess.run(
            ["secret-tool", "lookup", "application", "chrome"], capture_output=True, text=True,
            timeout=15)
        require(looked_up.returncode == 0 and looked_up.stdout == passphrase,
                "secret-tool could not read synthetic Chrome key")
        summary["real_keyring"] = "PASS"

        stage = "chrome-saved-password"
        chrome = root / "chrome-profile"
        chrome.mkdir(mode=0o700)
        db = sqlite3.connect(chrome / "Login Data")
        db.execute("CREATE TABLE logins (origin_url TEXT, username_value TEXT, "
                   "password_value BLOB, signon_realm TEXT)")
        key = PBKDF2HMAC(algorithm=hashes.SHA1(), length=16, salt=b"saltysalt",
                         iterations=1).derive(passphrase.encode())
        host = "example.test"
        plaintext = hashlib.sha256(host.encode()).digest() + b"synthetic-password"
        padder = padding.PKCS7(128).padder()
        padded = padder.update(plaintext) + padder.finalize()
        encryptor = Cipher(algorithms.AES(key), modes.CBC(b" " * 16)).encryptor()
        blob = b"v11" + encryptor.update(padded) + encryptor.finalize()
        db.execute("INSERT INTO logins VALUES (?,?,?,?)",
                   ("https://example.test/", "synthetic-user", blob,
                    "https://example.test/"))
        db.commit()
        db.close()
        before = hashlib.sha256((chrome / "Login Data").read_bytes()).hexdigest()
        report = run("passwords", "https://example.test/", "-b", "chrome",
                     "--profile", str(chrome), "--key-store", "secret-service",
                     allow_secret=True)
        require(report.get("count") == 1, "Chrome saved password candidate missing")
        record = report["passwords"][0]
        require(record.get("username") == "synthetic-user"
                and record.get("password") == "synthetic-password"
                and record.get("decryption") == "decrypted"
                and record.get("key_verified") is True
                and record.get("key_source") == "os-key-store"
                and record.get("validation") == "decrypted-candidate",
                "Chrome saved password was not decrypted with the real OS key store")
        source = report.get("source", {})
        provider = source.get("key_store", {})
        require(provider.get("provider") == "secret-service"
                and provider.get("status") == "ready"
                and provider.get("authorization_verified") is True,
                "Chrome saved-password source lacks real key-store evidence")
        require(hashlib.sha256((chrome / "Login Data").read_bytes()).hexdigest() == before,
                "Chrome saved-password extraction changed Login Data")
        summary["chrome_os_keyring_saved_password"] = "PASS"

        stage = "firefox-nss-sdr"
        tools = Path(os.environ.get("BSESS_NSS_TOOLS", ""))
        certutil = tools / "certutil" if tools.is_dir() else Path(shutil.which("certutil") or "")
        sdrtest = tools / "sdrtest" if tools.is_dir() else Path(shutil.which("sdrtest") or "")
        require(certutil.is_file() and sdrtest.is_file(),
                "certutil and sdrtest are required for the NSS SDR smoke")
        nss_library = os.environ.get("BSESS_NSS_LIBRARY", "")
        if not nss_library:
            found = sorted(Path("/nix/store").glob("*-nss-*/lib/libnss3.so"))
            nss_library = str(found[0]) if found else ""
        require(nss_library and Path(nss_library).is_file(), "libnss3.so not found")
        nss_env = dict(os.environ, LD_LIBRARY_PATH=str(Path(nss_library).parent))
        ff = root / "firefox-profile"
        ff.mkdir(mode=0o700)
        created = subprocess.run([str(certutil), "-N", "-d", f"sql:{ff}",
                                  "--empty-password"], env=nss_env,
                                 capture_output=True, text=True, timeout=30)
        require(created.returncode == 0, "certutil could not create synthetic NSS DB")
        encrypted = {}
        for field, value in (("encryptedUsername", "synthetic-ff-user"),
                             ("encryptedPassword", "synthetic-ff-password")):
            out = root / field
            encrypted_run = subprocess.run(
                [str(sdrtest), "-d", f"sql:{ff}", "-t", value, "-o", str(out)],
                env=nss_env, capture_output=True, text=True, timeout=30)
            require(encrypted_run.returncode == 0, "sdrtest could not encrypt synthetic login")
            encrypted[field] = base64.b64encode(out.read_bytes()).decode()
        (ff / "logins.json").write_text(json.dumps({"logins": [{
            "hostname": "https://example.test", "username": "", "password": "",
            "encryptedUsername": encrypted["encryptedUsername"],
            "encryptedPassword": encrypted["encryptedPassword"],
            "usernameField": "user", "passwordField": "pass", "guid": "{1}"}]}))
        ff_env = dict(os.environ, BSESS_NSS_LIBRARY=nss_library,
                      LD_LIBRARY_PATH=str(Path(nss_library).parent))
        report = run("passwords", "https://example.test/", "-b", "firefox",
                     "--profile", str(ff), env=ff_env, allow_secret=True)
        require(report.get("count") == 1, "Firefox saved password candidate missing")
        record = report["passwords"][0]
        require(record.get("username") == "synthetic-ff-user"
                and record.get("password") == "synthetic-ff-password"
                and record.get("decryption") == "nss-sdr-decrypted"
                and record.get("key_verified") is True
                and record.get("validation") == "decrypted-candidate",
                "Firefox saved password was not decrypted by NSS SDR")
        require(report.get("source", {}).get("nss_status") == "empty-master-password",
                "Firefox NSS status did not report empty master password")
        summary["firefox_nss_sdr_saved_password"] = "PASS"
        summary["status"] = "PASS"
    except SmokeError as error:
        summary["error"] = str(error)
    except Exception as error:
        summary["error"] = f"{stage}: {type(error).__name__} (details suppressed)"
    finally:
        cleanup_errors = []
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
        try:
            bus.close_sync(None)
        except Exception:
            pass
        summary["cleanup"] = "FAIL" if cleanup_errors else "PASS"
        if cleanup_errors:
            summary["status"] = "FAIL"
            summary["cleanup_errors"] = cleanup_errors
    print(json.dumps(summary, sort_keys=True))
    return 0 if summary["status"] == "PASS" else 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--private-session", action="store_true")
    args = parser.parse_args()
    binary = str(args.binary.resolve())
    if args.private_session:
        return private_smoke(binary)
    return isolated_session(binary)


if __name__ == "__main__":
    sys.exit(main())

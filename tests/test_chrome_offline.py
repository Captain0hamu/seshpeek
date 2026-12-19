#!/usr/bin/env python3
"""Synthetic Chrome offline tests, isolated from all user buses and profiles."""
import hashlib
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
import unittest


def private_session():
    """Start a bus with no activation directories, including system defaults."""
    if "--private-session" in sys.argv:
        sys.argv.remove("--private-session")
        root = os.environ.get("BSESS_CHROME_TEST_PRIVATE_ROOT", "")
        if not root or not (Path(root) / "bus.conf").is_file():
            raise SystemExit("Internal private-session flag requires the isolated bus harness")
        return
    if len(sys.argv) < 2:
        raise SystemExit("Usage: python tests/test_chrome_offline.py /path/to/bsess")
    if shutil.which("dbus-run-session") is None:
        raise SystemExit("dbus-run-session is required; run inside nix develop")
    with tempfile.TemporaryDirectory(prefix="chrome-test-bus-") as tmp:
        root = Path(tmp)
        home = root / "home"
        home.mkdir(mode=0o700)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        config = root / "bus.conf"
        config.write_text(
            '<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN" '
            '"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">\n'
            "<busconfig><type>session</type><listen>unix:tmpdir=" + str(runtime) + "</listen>"
            "<auth>EXTERNAL</auth><policy context=\"default\">"
            "<allow send_destination=\"*\"/><allow receive_sender=\"*\"/>"
            "<allow own=\"*\"/></policy></busconfig>\n")
        env = dict(os.environ, HOME=str(home), XDG_RUNTIME_DIR=str(runtime),
                   XDG_CONFIG_HOME=str(home / ".config"), XDG_DATA_HOME=str(home / ".local/share"),
                   XDG_CACHE_HOME=str(home / ".cache"), TMPDIR=str(runtime),
                   BSESS_CHROME_TEST_PRIVATE_ROOT=str(root),
                   DBUS_SYSTEM_BUS_ADDRESS="unix:path=" + str(root / "no-system-bus"))
        for key in ("DBUS_SESSION_BUS_ADDRESS", "DBUS_STARTER_ADDRESS", "DBUS_STARTER_BUS_TYPE"):
            env.pop(key, None)
        result = subprocess.run(
            ["dbus-run-session", "--config-file", str(config), "--", sys.executable,
             str(Path(__file__).resolve()), "--private-session", *sys.argv[1:]], env=env)
        raise SystemExit(result.returncode)


if __name__ == "__main__":
    private_session()

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib
from cryptography.hazmat.primitives import hashes, padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.kdf.pbkdf2 import PBKDF2HMAC


BINARY = str(Path(sys.argv.pop(1)).resolve()) if __name__ == "__main__" else None
APP_NAME = subprocess.check_output([BINARY, "--version"], text=True).split()[0] if BINARY else "seshpeek"
SECRET = "SYNTHETIC Chrome safe storage passphrase 日本語"
WRONG_SECRET = "SYNTHETIC deliberately incorrect passphrase"
WINDOWS_EPOCH_SECONDS = 11644473600
SERVICE = "org.freedesktop.secrets"
SERVICE_PATH = "/org/freedesktop/secrets"
COLLECTION = SERVICE_PATH + "/collection/synthetic"
ITEM = COLLECTION + "/item1"
SESSION = SERVICE_PATH + "/session/synthetic"
SECRET_XML = """
<node>
  <interface name="org.freedesktop.Secret.Service">
    <method name="ReadAlias"><arg type="s" direction="in"/><arg type="o" direction="out"/></method>
    <method name="SearchItems"><arg type="a{ss}" direction="in"/>
      <arg type="ao" direction="out"/><arg type="ao" direction="out"/></method>
    <method name="OpenSession"><arg type="s" direction="in"/><arg type="v" direction="in"/>
      <arg type="v" direction="out"/><arg type="o" direction="out"/></method>
    <method name="GetSecrets"><arg type="ao" direction="in"/><arg type="o" direction="in"/>
      <arg type="a{o(oayays)}" direction="out"/></method>
    <method name="Unlock"><arg type="ao" direction="in"/>
      <arg type="ao" direction="out"/><arg type="o" direction="out"/></method>
    <method name="CreateCollection"><arg type="a{sv}" direction="in"/><arg type="s" direction="in"/>
      <arg type="o" direction="out"/><arg type="o" direction="out"/></method>
    <property name="Collections" type="ao" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Collection">
    <method name="SearchItems"><arg type="a{ss}" direction="in"/><arg type="ao" direction="out"/></method>
    <method name="CreateItem"><arg type="a{sv}" direction="in"/>
      <arg type="(oayays)" direction="in"/><arg type="b" direction="in"/>
      <arg type="o" direction="out"/><arg type="o" direction="out"/></method>
    <property name="Locked" type="b" access="read"/>
    <property name="Items" type="ao" access="read"/>
    <property name="Label" type="s" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Item">
    <method name="GetSecret"><arg type="o" direction="in"/><arg type="(oayays)" direction="out"/></method>
    <method name="SetSecret"><arg type="(oayays)" direction="in"/></method>
    <method name="Delete"><arg type="o" direction="out"/></method>
    <property name="Locked" type="b" access="read"/>
    <property name="Attributes" type="a{ss}" access="read"/>
    <property name="Label" type="s" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Session"><method name="Close"/></interface>
</node>
"""
KWALLET_XML = """
<node><interface name="org.kde.KWallet">
  <method name="isEnabled"><arg type="b" direction="out"/></method>
  <method name="networkWallet"><arg type="s" direction="out"/></method>
  <method name="isOpen"><arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="open"><arg type="s" direction="in"/><arg type="x" direction="in"/>
    <arg type="s" direction="in"/><arg type="i" direction="out"/></method>
  <method name="hasFolder"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="hasEntry"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="readPassword"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="out"/></method>
  <method name="close"><arg type="i" direction="in"/><arg type="b" direction="in"/>
    <arg type="s" direction="in"/><arg type="i" direction="out"/></method>
  <method name="createFolder"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="writePassword"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
    <arg type="i" direction="out"/></method>
</interface></node>
"""


def bus_connection():
    root = os.environ.get("BSESS_CHROME_TEST_PRIVATE_ROOT", "")
    if not root or not (Path(root) / "bus.conf").is_file():
        raise RuntimeError("refusing to contact a bus outside the isolated test harness")
    return Gio.DBusConnection.new_for_address_sync(
        os.environ["DBUS_SESSION_BUS_ADDRESS"],
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)


class KeyStoreMock:
    """Only standard read APIs; creation, writes and unlocking are test failures."""
    def __init__(self, provider="secret-service", state="available", secret=SECRET):
        self.provider = provider
        self.state = state
        self.secret = secret
        self.calls = []
        self.errors = []
        self.sessions = 0
        self.closed = False
        self.pending = []
        self.ready = threading.Event()
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()
        if not self.ready.wait(10):
            raise RuntimeError("synthetic key-store service did not initialize")
        if self.errors:
            self.close()
            raise RuntimeError("synthetic key-store service initialization failed")

    def serve(self):
        context = GLib.MainContext.new()
        context.push_thread_default()
        self.loop = GLib.MainLoop.new(context, False)
        self.connection = None
        try:
            self.connection = bus_connection()
            if self.provider == "secret-service":
                info = Gio.DBusNodeInfo.new_for_xml(SECRET_XML)
                paths = {SERVICE_PATH: ["org.freedesktop.Secret.Service"],
                         COLLECTION: ["org.freedesktop.Secret.Collection"],
                         ITEM: ["org.freedesktop.Secret.Item"],
                         COLLECTION + "/item2": ["org.freedesktop.Secret.Item"],
                         SESSION: ["org.freedesktop.Secret.Session"]}
                name = SERVICE
            else:
                info = Gio.DBusNodeInfo.new_for_xml(KWALLET_XML)
                paths = {"/modules/kwalletd6": ["org.kde.KWallet"]}
                name = "org.kde.kwalletd6"
            for path, interfaces in paths.items():
                for interface in interfaces:
                    self.connection.register_object(
                        path, info.lookup_interface(interface), self.method,
                        self.property, None)
            result = self.connection.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                "RequestName", GLib.Variant("(su)", (name, 4)), GLib.VariantType("(u)"),
                Gio.DBusCallFlags.NONE, 5000, None)
            if result.unpack() != (1,):
                raise RuntimeError("synthetic service name already owned")
            self.ready.set()
            self.loop.run()
        except Exception as error:
            self.errors.append(type(error).__name__)
            self.ready.set()
        finally:
            if self.connection is not None:
                self.connection.close_sync(None)
            context.pop_thread_default()

    def close(self):
        if self.closed:
            return
        self.closed = True
        if hasattr(self, "loop"):
            self.loop.quit()
        self.thread.join(10)
        if self.thread.is_alive():
            raise RuntimeError("synthetic key-store service did not stop")

    def items(self):
        if self.state == "missing":
            return []
        return [ITEM, COLLECTION + "/item2"] if self.state == "ambiguous" else [ITEM]

    def property(self, connection, sender, path, interface, name):
        self.calls.append((interface, "property:" + name, path))
        if name == "Locked":
            return GLib.Variant("b", self.state == "locked" or
                                (self.state == "item-locked" and path.startswith(COLLECTION + "/")))
        if name == "Attributes":
            return GLib.Variant("a{ss}", {"application": "chrome"})
        if name == "Label":
            return GLib.Variant("s", "SYNTHETIC Chrome Safe Storage")
        if name == "Items":
            return GLib.Variant("ao", self.items())
        if name == "Collections":
            return GLib.Variant("ao", [COLLECTION])
        self.errors.append("unexpected property " + name)
        return None

    def method(self, connection, sender, path, interface, name, parameters, invocation):
        args = parameters.unpack()
        # Never record secret-bearing parameters, even for a forbidden mutation.
        safe_args = args if name in ("ReadAlias", "SearchItems", "OpenSession",
                                     "GetSecrets", "GetSecret", "hasFolder",
                                     "hasEntry", "readPassword", "open", "close") else ()
        self.calls.append((interface, name, safe_args))
        try:
            if self.state == "timeout" and name == "ReadAlias":
                self.pending.append(invocation)
                return
            if self.state == "denied" and name not in ("Close", "close"):
                invocation.return_dbus_error("org.freedesktop.DBus.Error.AccessDenied",
                                             "Synthetic error must not be echoed: " + SECRET)
                return
            if interface == "org.kde.KWallet":
                self.kwallet(name, args, invocation)
                return
            if name == "ReadAlias":
                if args != ("default",):
                    raise ValueError("unexpected collection alias")
                invocation.return_value(GLib.Variant(
                    "(o)", ("/" if self.state == "missing-collection" else COLLECTION,)))
            elif name == "SearchItems":
                if args != ({"application": "chrome"},):
                    raise ValueError("unexpected item search scope")
                items = self.items()
                if interface == "org.freedesktop.Secret.Service":
                    pair = ([], items) if self.state == "locked" else (items, [])
                    invocation.return_value(GLib.Variant("(aoao)", pair))
                else:
                    invocation.return_value(GLib.Variant("(ao)", (items,)))
            elif name == "OpenSession":
                if args[0] != "plain" or args[1] != "":
                    raise ValueError("unexpected session algorithm")
                self.sessions += 1
                output = GLib.Variant("i", 42) if self.state == "malformed" else GLib.Variant("s", "")
                invocation.return_value(GLib.Variant("(vo)", (output, SESSION)))
            elif name in ("GetSecrets", "GetSecret"):
                if self.state in ("locked", "missing", "ambiguous"):
                    raise ValueError("read of unavailable or ambiguous secret")
                returned_session = SESSION + "/wrong" if self.state == "wrong-session" else SESSION
                parameters = b"invalid-plain-parameters" if self.state == "parameters" else b""
                value = b"" if self.state == "empty" else self.secret.encode("utf-8")
                secret = (returned_session, parameters, value, "text/plain; charset=utf8")
                if name == "GetSecrets":
                    if args != ([ITEM], SESSION):
                        raise ValueError("unexpected secret request scope")
                    invocation.return_value(GLib.Variant("(a{o(oayays)})", ({ITEM: secret},)))
                else:
                    if path != ITEM or args != (SESSION,):
                        raise ValueError("unexpected item secret scope")
                    invocation.return_value(GLib.Variant("((oayays))", (secret,)))
            elif name == "Close":
                self.sessions -= 1
                invocation.return_value(GLib.Variant("()", ()))
            else:
                raise ValueError("forbidden key-store operation " + name)
        except Exception as error:
            self.errors.append(type(error).__name__ + ":" + name)
            invocation.return_dbus_error("org.freedesktop.DBus.Error.NotSupported",
                                         "Synthetic fixture rejected operation")

    def kwallet(self, name, args, invocation):
        folder = "Chrome Keys"
        entry = "Chrome Safe Storage"
        available = self.state not in ("locked", "missing")
        if name == "isEnabled":
            result = GLib.Variant("(b)", (True,))
        elif name == "networkWallet":
            result = GLib.Variant("(s)", ("SYNTHETIC-WALLET",))
        elif name == "isOpen":
            if args != ("SYNTHETIC-WALLET",):
                raise ValueError("unexpected wallet")
            result = GLib.Variant("(b)", (self.state != "locked",))
        elif name == "open":
            if args != ("SYNTHETIC-WALLET", 0, APP_NAME):
                raise ValueError("unexpected wallet opening")
            result = GLib.Variant("(i)", (-1 if self.state == "locked" else 17,))
        elif name in ("hasFolder", "hasEntry", "readPassword"):
            if args[0] != 17 or args[1] != folder or args[-1] != APP_NAME:
                raise ValueError("unexpected wallet folder")
            if name != "hasFolder" and args[2] != entry:
                raise ValueError("unexpected wallet entry")
            if name == "readPassword":
                if not available:
                    raise ValueError("read of unavailable wallet entry")
                result = GLib.Variant("(s)", (self.secret,))
            else:
                result = GLib.Variant("(b)", (available,))
        elif name == "close":
            if args[0] != 17 or args[-1] != APP_NAME:
                raise ValueError("unexpected wallet handle")
            result = GLib.Variant("(i)", (0,))
        else:
            raise ValueError("forbidden wallet mutation")
        invocation.return_value(result)


def derive_key(secret):
    return PBKDF2HMAC(algorithm=hashes.SHA1(), length=16, salt=b"saltysalt",
                     iterations=1).derive(secret.encode("utf-8"))


def encrypt(value, host="example.test", version=24, secret=SECRET, digest=None,
            bad_padding=False):
    payload = value.encode("utf-8")
    if version >= 24:
        payload = (hashlib.sha256(host.encode("utf-8")).digest()
                   if digest is None else digest) + payload
    padder = padding.PKCS7(128).padder()
    padded = padder.update(payload) + padder.finalize()
    if bad_padding:
        padded = padded[:-1] + b"\0"
    cipher = Cipher(algorithms.AES(derive_key(secret)), modes.CBC(b" " * 16)).encryptor()
    return b"v11" + cipher.update(padded) + cipher.finalize()


# Chrome 158 CreateV24Schema; values never come from a real browser.
SCHEMA = """
CREATE TABLE meta(key LONGVARCHAR NOT NULL UNIQUE PRIMARY KEY, value LONGVARCHAR);
CREATE TABLE cookies(
 creation_utc INTEGER NOT NULL, host_key TEXT NOT NULL, top_frame_site_key TEXT NOT NULL,
 name TEXT NOT NULL, value TEXT NOT NULL, encrypted_value BLOB NOT NULL, path TEXT NOT NULL,
 expires_utc INTEGER NOT NULL, is_secure INTEGER NOT NULL, is_httponly INTEGER NOT NULL,
 last_access_utc INTEGER NOT NULL, has_expires INTEGER NOT NULL, is_persistent INTEGER NOT NULL,
 priority INTEGER NOT NULL, samesite INTEGER NOT NULL, source_scheme INTEGER NOT NULL,
 source_port INTEGER NOT NULL, last_update_utc INTEGER NOT NULL, source_type INTEGER NOT NULL,
 has_cross_site_ancestor INTEGER NOT NULL);
CREATE UNIQUE INDEX cookies_unique_index ON cookies(
 host_key, top_frame_site_key, has_cross_site_ancestor, name, path, source_scheme, source_port);
"""

# Historical v9 column names/types: Chromium 65.0.3325.181,
# net/extras/sqlite/sqlite_persistent_cookie_store.cc, InitTable.
# The current verified revision records the is_* rename in version 10.
# All row values below are synthetic; no historical browser is executed.
LEGACY_V9_SCHEMA = """
CREATE TABLE meta(key LONGVARCHAR NOT NULL UNIQUE PRIMARY KEY, value LONGVARCHAR);
CREATE TABLE cookies(
 creation_utc INTEGER NOT NULL UNIQUE PRIMARY KEY,
 host_key TEXT NOT NULL, name TEXT NOT NULL, value TEXT NOT NULL, path TEXT NOT NULL,
 expires_utc INTEGER NOT NULL, secure INTEGER NOT NULL, httponly INTEGER NOT NULL,
 last_access_utc INTEGER NOT NULL, has_expires INTEGER NOT NULL DEFAULT 1,
 persistent INTEGER NOT NULL DEFAULT 1, priority INTEGER NOT NULL DEFAULT 1,
 encrypted_value BLOB DEFAULT '', firstpartyonly INTEGER NOT NULL DEFAULT 0);
CREATE INDEX domain ON cookies(host_key);
CREATE INDEX is_transient ON cookies(persistent) WHERE persistent != 1;
"""


class ChromeOfflineTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="chrome-offline-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.profile = self.root / "profile"
        self.profile.mkdir(mode=0o700)
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.home = self.root / "home"
        self.home.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(self.home), XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_CONFIG_HOME=str(self.home / ".config"),
                        XDG_DATA_HOME=str(self.home / ".local/share"),
                        XDG_CACHE_HOME=str(self.home / ".cache"), TMPDIR=str(self.runtime))
        for name in ("KDE_SESSION_VERSION", "KDE_FULL_SESSION", "XDG_CURRENT_DESKTOP",
                     "DESKTOP_SESSION", "GNOME_KEYRING_CONTROL", "DBUS_STARTER_ADDRESS",
                     "DBUS_STARTER_BUS_TYPE", "CHROME_CONFIG_HOME", "CHROME_USER_DATA_DIR"):
            self.env.pop(name, None)
        self.providers = []
        self.values = set()
        self.version = 24
        self.db = None
        self.addCleanup(self.close_database)

    def close_database(self):
        if self.db is not None:
            self.db.close()
            self.db = None

    def provider(self, **kwargs):
        service = KeyStoreMock(**kwargs)
        self.providers.append(service)
        self.addCleanup(service.close)
        return service

    def database(self, version=24, network=True, wal=False, schema=SCHEMA):
        self.version = version
        path = self.profile / "Network/Cookies" if network else self.profile / "Cookies"
        path.parent.mkdir(exist_ok=True)
        self.db_path = path
        self.db = sqlite3.connect(path)
        if wal:
            self.db.execute("PRAGMA locking_mode=EXCLUSIVE")
            self.db.execute("PRAGMA journal_mode=WAL")
            self.db.execute("PRAGMA wal_autocheckpoint=0")
        self.db.executescript(schema)
        self.db.executemany("INSERT INTO meta VALUES (?,?)",
                            [("version", str(version)), ("last_compatible_version", str(version))])
        self.db.commit()
        return self.db

    def query_view(self, value_sql, from_sql):
        """Small, local-only SQL fixtures may expand into costly scoped results."""
        self.database()
        self.db.execute("DROP TABLE cookies")
        self.db.execute(
            "CREATE VIEW cookies AS SELECT 'sessionid' AS name, " + value_sql +
            " AS value, 'example.test' AS host_key, '/' AS path, X'' AS encrypted_value, "
            "0 AS expires_utc, 1 AS is_secure, 1 AS is_httponly, 0 AS has_expires, "
            "0 AS is_persistent, 1 AS samesite, '' AS top_frame_site_key, "
            "0 AS has_cross_site_ancestor FROM " + from_sql)
        self.db.commit()

    def slow_query_view(self):
        self.query_view(
            "''",
            "(WITH RECURSIVE x(i) AS (VALUES(1) UNION ALL "
            "SELECT i+1 FROM x WHERE i<1000000000) SELECT sum(i) FROM x)")

    def insert(self, name="sessionid", value="SYNTHETIC-SESSION-ONLY", host="example.test",
               path="/", secure=1, persistent=0, expires=None, partition="", encrypted=None,
               plaintext=""):
        if expires is None:
            expires = int(time.time()) + 3600 if persistent else 0
        expiry = (expires + WINDOWS_EPOCH_SECONDS) * 1000000 if expires else 0
        if encrypted is None:
            encrypted = encrypt(value, host, self.version)
        self.values.add(value)
        now = (int(time.time()) + WINDOWS_EPOCH_SECONDS) * 1000000
        self.db.execute("INSERT INTO cookies VALUES (" + ",".join(["?"] * 20) + ")",
                        (now, host, partition, name, plaintext, encrypted, path, expiry,
                         secure, 1, now, persistent, persistent, 1, 1, 2 if secure else 1,
                         443 if secure else 80, now, 1, 0))
        self.db.commit()

    def original(self):
        return {str(path.relative_to(self.profile)):
                (path.read_bytes(), path.stat().st_ino, path.stat().st_mtime_ns,
                 path.stat().st_mode & 0o777)
                for path in self.profile.rglob("*") if path.is_file()}

    def command(self, *extra, key_store="secret-service", doctor=False,
                url="https://example.test/app", flags="-ac"):
        args = ([BINARY, "doctor"] if doctor else [BINARY])
        args += ["-b", "chrome", "--backend", "offline", "--profile", str(self.profile),
                 "--url", url, "--format", "json", "--key-store", key_store]
        if not doctor:
            args.append(flags)
        return [*args, *extra]

    def cli(self, *extra, key_store="secret-service", doctor=False, url="https://example.test/app",
            code=0, env=None, flags="-ac", timeout=25):
        result = subprocess.run(
            self.command(*extra, key_store=key_store, doctor=doctor, url=url, flags=flags),
            env=self.env if env is None else env, capture_output=True, text=True, timeout=timeout)
        self.assert_cli_result(result, code)
        return result

    def assert_cli_result(self, result, code):
        # Only controlled fixture strings may enter output, never the passphrase.
        self.assertFalse(SECRET in result.stdout or SECRET in result.stderr,
                         "key-store passphrase leaked")
        self.assertFalse(WRONG_SECRET in result.stdout or WRONG_SECRET in result.stderr,
                         "incorrect passphrase leaked")
        self.assertFalse(any(value in result.stderr for value in self.values),
                         "cookie value leaked to diagnostic output")
        for provider in self.providers:
            self.assertFalse(provider.errors, "mock rejected a provider API operation: " +
                             ",".join(provider.errors))
        if code is None:
            self.assertNotEqual(result.returncode, 0, "unsafe extraction unexpectedly succeeded")
        else:
            self.assertEqual(result.returncode, code,
                             "unexpected CLI exit status: " + str(result.returncode))
        if result.returncode:
            self.assertFalse(any(value in result.stdout for value in self.values),
                             "failed extraction disclosed a value")

    def report(self, **kwargs):
        result = self.cli(**kwargs)
        try:
            report = json.loads(result.stdout)
        except json.JSONDecodeError:
            self.fail("CLI did not return a JSON report")

        def check_values(node):
            if isinstance(node, dict):
                if "value" in node:
                    self.assertTrue(node["value"] in self.values,
                                    "output contains a non-fixture cookie value")
                for child in node.values():
                    check_values(child)
            elif isinstance(node, list):
                for child in node:
                    check_values(child)

        check_values(report)
        return report

    def cookies(self, report):
        return {cookie["name"]: cookie for cookie in report["cookies"]}

    def ux_cli(self, action, *extra, code=0, output_format="json"):
        args = self.command()[:-1]  # UX actions replace the legacy -ac preset.
        args.insert(1, action)
        args[args.index("--format") + 1] = output_format
        result = subprocess.run([*args, *extra], env=self.env, capture_output=True,
                                text=True, timeout=25)
        self.assert_cli_result(result, code)
        return result

    def assert_provider_read(self, provider, start=0):
        methods = [call[1] for call in provider.calls[start:]]
        if provider.provider == "secret-service":
            self.assertIn("ReadAlias", methods)
            self.assertIn("SearchItems", methods)
            self.assertIn("OpenSession", methods)
            self.assertTrue("GetSecrets" in methods or "GetSecret" in methods)
            self.assertIn("Close", methods)
            self.assertEqual(provider.sessions, 0)
        else:
            self.assertIn("readPassword", methods)
        self.assertFalse(provider.errors)

    def test_discovered_profile_auto_id_name_and_explicit_root(self):
        provider = self.provider()
        user = self.home / ".config/google-chrome"
        user.mkdir(parents=True)
        self.profile = user / "Default"
        self.profile.mkdir()
        (user / "Local State").write_text(json.dumps({"profile": {
            "info_cache": {"Default": {"name": "Synthetic discovery"}}}}))
        self.database()
        self.insert()
        listed = subprocess.run([BINARY, "profiles", "-b", "chrome", "--backend", "offline",
                                 "--json"], env=self.env, capture_output=True, text=True,
                                timeout=10)
        self.assert_cli_result(listed, 0)
        identity = json.loads(listed.stdout)[0]["id"]
        for selection in (None, identity, "Synthetic discovery", str(user)):
            with self.subTest(selection=selection):
                args = [BINARY, "cookies", "https://example.test/", "-b", "chrome", "--json",
                        "--key-store", "secret-service"]
                if selection:
                    args += ["--profile", selection]
                result = subprocess.run(args, env=self.env, capture_output=True, text=True,
                                        timeout=15)
                self.assert_cli_result(result, 0)
                self.assertIn("SYNTHETIC-SESSION-ONLY", result.stdout)
        result = subprocess.run([BINARY, "session", "https://example.test/", "-b", "chrome",
                                 "--json", "--key-store", "secret-service"], env=self.env,
                                capture_output=True, text=True, timeout=15)
        self.assert_cli_result(result, 0)
        self.assertIn("SYNTHETIC-SESSION-ONLY", result.stdout)
        self.assert_provider_read(provider)

    def test_v24_secret_service_session_and_persistent(self):
        provider = self.provider()
        self.database()
        self.insert()
        expiry = int(time.time()) + 7200
        self.insert("auth_token", "SYNTHETIC-PERSISTENT", persistent=1, expires=expiry)
        before = self.original()
        report = self.report()
        cookies = self.cookies(report)
        self.assertEqual(set(cookies), {"sessionid", "auth_token"})
        self.assertEqual(cookies["sessionid"]["value"], "SYNTHETIC-SESSION-ONLY")
        self.assertTrue(cookies["sessionid"]["session_only"])
        self.assertFalse(cookies["auth_token"]["session_only"])
        self.assertEqual(cookies["auth_token"]["expires"], expiry)
        self.assertEqual(cookies["auth_token"]["value"], "SYNTHETIC-PERSISTENT")
        self.assertEqual(self.original(), before)
        self.assert_provider_read(provider)

    def test_v23_without_domain_digest_and_legacy_db_location(self):
        provider = self.provider()
        self.database(version=23, network=False)
        self.insert(value="SYNTHETIC-LEGACY-V23")
        report = self.report()
        self.assertEqual(self.cookies(report)["sessionid"]["value"], "SYNTHETIC-LEGACY-V23")
        self.assert_provider_read(provider)

    def test_version10_with_synthetic_modern_column_adaptation(self):
        # This tests accepted version/known-column handling, not historical v10 compatibility.
        provider = self.provider()
        self.database(version=10)
        self.insert(value="SYNTHETIC-MODERN-COLUMNS-V10")
        report = self.report()
        self.assertEqual(report["source"]["schema_version"], 10)
        self.assertEqual(self.cookies(report)["sessionid"]["value"], "SYNTHETIC-MODERN-COLUMNS-V10")
        self.assert_provider_read(provider)

    def test_legacy_v9_boolean_names_rejected_before_key_lookup(self):
        provider = self.provider()
        self.database(version=9, schema=LEGACY_V9_SCHEMA)
        value = "SYNTHETIC-LEGACY-SECURE-V9"
        self.values.add(value)
        now = (int(time.time()) + WINDOWS_EPOCH_SECONDS) * 1000000
        self.db.execute(
            "INSERT INTO cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (now, "example.test", "sessionid", "", "/", now + 3600000000,
             1, 1, now, 1, 1, 1, encrypt(value, version=9), 0))
        self.db.commit()
        before = self.original()
        for url in ("https://example.test/app", "http://example.test/app"):
            with self.subTest(url=url):
                self.cli(url=url, code=4)
                self.assertEqual(provider.calls, [], "legacy schema triggered key-store lookup")
        self.assertEqual(self.original(), before)

    def test_domain_path_secure_expiry_and_partition(self):
        self.provider()
        self.database()
        self.insert()
        self.insert("domain", "SYNTHETIC-DOMAIN", host=".example.test")
        self.insert("path", "SYNTHETIC-PATH", path="/app")
        self.insert("partitioned", "SYNTHETIC-PARTITION", partition="https://top.test")
        self.insert("other", "SYNTHETIC-OTHER", host="unrelated.test")
        self.insert("suffix_attack", "SYNTHETIC-SUFFIX", host="notexample.test")
        self.insert("wrong_path", "SYNTHETIC-WRONG-PATH", path="/apple")
        self.insert("expired", "SYNTHETIC-EXPIRED", persistent=1, expires=int(time.time()) - 60)
        self.insert("plain_http", "SYNTHETIC-HTTP", secure=0)
        report = self.report()
        cookies = self.cookies(report)
        self.assertEqual(set(cookies), {"sessionid", "domain", "path", "partitioned", "plain_http"})
        self.assertTrue(cookies["sessionid"]["host_only"])
        self.assertFalse(cookies["domain"]["host_only"])
        self.assertEqual(cookies["partitioned"]["partition"]["top_frame_site_key"], "https://top.test")
        self.assertFalse(cookies["partitioned"]["partition"]["has_cross_site_ancestor"])
        self.assertEqual(cookies["partitioned"]["applicability"], "unknown")
        http = self.report(url="http://example.test/app")
        self.assertEqual(set(self.cookies(http)), {"plain_http"})

    def test_fetch_candidates_does_not_mean_session_only(self):
        self.provider()
        self.database()
        self.insert()
        self.insert("auth_token", "SYNTHETIC-AUTH-PERSISTENT", persistent=1)
        self.insert("theme", "SYNTHETIC-PREFERENCE", persistent=1)
        report = self.report(flags="-sf")
        encoded = json.dumps(report)
        self.assertTrue(report["sessions"])
        self.assertIn("SYNTHETIC-SESSION-ONLY", encoded)
        self.assertIn("SYNTHETIC-AUTH-PERSISTENT", encoded)
        self.assertNotIn("SYNTHETIC-PREFERENCE", encoded)

    def test_scope_filters_before_unrelated_key_lookup(self):
        provider = self.provider(state="denied")
        self.database()
        self.insert("other", "SYNTHETIC-OTHER", host="unrelated.test")
        self.insert("path", "SYNTHETIC-OTHER-PATH", path="/unrelated")
        self.insert("expired", "SYNTHETIC-EXPIRED", persistent=1, expires=1)
        self.insert("secure", "SYNTHETIC-SECURE")
        report = self.report(url="http://example.test/app")
        self.assertEqual(report["count"], 0)
        self.assertEqual(provider.calls, [], "out-of-scope values triggered key-store lookup")

    def test_populated_metadata_and_fractional_expiry_are_preserved(self):
        self.database()
        value = "SYNTHETIC-POPULATED-METADATA"
        self.insert("sessionid", value, host=".example.test", path="/app", persistent=1,
                    expires=4102444800, partition="https://top.test", encrypted=b"", plaintext=value)
        self.db.execute("UPDATE cookies SET expires_utc=expires_utc+250000, "
                        "is_httponly=0, samesite=2, has_cross_site_ancestor=1")
        self.db.commit()
        cookie = self.report()["cookies"][0]
        expected = dict(name="sessionid", value=value, domain=".example.test", path="/app",
                        host_only=False, host_only_basis="Chrome host_key leading-dot convention",
                        secure=True, http_only=False, session_only=False, has_expires=True,
                        is_persistent=True, expires=4102444800.25, same_site="strict",
                        partition={"top_frame_site_key": "https://top.test",
                                   "has_cross_site_ancestor": True},
                        context="default", origin_attributes=None, applicability="unknown")
        for key, value in expected.items():
            with self.subTest(field=key):
                self.assertEqual(cookie[key], value)
        # Both machine output and the human expiry renderer must accept fractional seconds.
        self.ux_cli("cookies", output_format="text")

    def test_optional_storage_types_remain_unknown_not_false(self):
        self.database()
        value = "SYNTHETIC-UNKNOWN-OPTIONAL"
        self.insert(value=value, encrypted=b"", plaintext=value)
        self.db.execute("UPDATE cookies SET is_secure='unknown', is_httponly=2, "
                        "has_expires='unknown', is_persistent=2, expires_utc='unknown', "
                        "samesite=99, has_cross_site_ancestor=2")
        self.db.commit()
        cookie = self.report(url="http://example.test/app")["cookies"][0]
        for key in ("secure", "http_only", "has_expires", "is_persistent", "session_only",
                    "expires", "same_site"):
            self.assertIsNone(cookie[key], key)
        self.assertEqual(cookie["partition"], {"top_frame_site_key": "",
                                                "has_cross_site_ancestor": None})

    def test_missing_optional_columns_and_invalid_required_text(self):
        provider = self.provider(state="denied")
        self.database()
        self.db.executescript("DROP TABLE cookies; CREATE TABLE cookies ("
                             "name TEXT, value TEXT, host_key TEXT, path TEXT, encrypted_value BLOB);")
        value = "SYNTHETIC-MINIMAL-CHROME"
        self.values.add(value)
        self.db.execute("INSERT INTO cookies VALUES (?,?,?,?,?)",
                        ("minimal", value, "example.test", "/", b""))
        self.db.commit()
        cookie = self.report()["cookies"][0]
        for key in ("secure", "http_only", "has_expires", "is_persistent", "session_only",
                    "expires", "same_site", "partition", "origin_attributes"):
            self.assertIsNone(cookie[key], key)
        self.assertTrue(cookie["host_only"])
        self.assertEqual(cookie["context"], "default")
        for invalid in (None, sqlite3.Binary(b"synthetic-blob"), "nul\0hidden"):
            with self.subTest(invalid_type=type(invalid).__name__):
                self.db.execute("UPDATE cookies SET name=?", (invalid,))
                self.db.commit()
                self.cli(code=3)
        self.assertEqual(provider.calls, [], "plaintext or invalid text triggered key lookup")

    def test_name_and_role_filters_do_not_hide_scoped_cipher_errors(self):
        provider = self.provider(state="denied")
        self.database()
        self.insert("theme", "SYNTHETIC-UNSUPPORTED", encrypted=b"v99synthetic")
        # Exact-name and candidate-role selection historically happen after extraction.
        self.ux_cli("cookies", "--name", "missing", code=4)
        self.cli(flags="-sf", code=4)
        self.assertEqual(provider.calls, [])
        self.db.execute("DELETE FROM cookies")
        self.insert("theme", "SYNTHETIC-MISSING-KEY")
        self.ux_cli("cookies", "--name", "missing", code=5)
        self.assertTrue(provider.calls, "name filtering incorrectly skipped scoped key lookup")

    def test_url_scope_precedes_unsupported_cipher_validation(self):
        provider = self.provider(state="denied")
        self.database()
        for name, fields in (("host", {"host": "unrelated.test"}),
                             ("path", {"path": "/apple"}),
                             ("expired", {"persistent": 1, "expires": 1}),
                             ("secure", {"secure": 1})):
            self.insert(name, "SYNTHETIC-OUT-OF-SCOPE-" + name,
                        encrypted=b"v99synthetic", **fields)
        self.assertEqual(self.report(url="http://example.test/app")["cookies"], [])
        self.assertEqual(provider.calls, [])

    def test_invalid_scope_does_not_access_key_store(self):
        provider = self.provider(state="denied")
        self.database()
        self.insert()
        self.cli(url="file:///SYNTHETIC-INVALID", code=2)
        self.assertEqual(provider.calls, [])
        for version in (None, "unknown"):
            with self.subTest(launch_kde_version=version):
                env = dict(self.env)
                env.pop("KDE_SESSION_VERSION", None)
                if version is not None:
                    env["KDE_SESSION_VERSION"] = version
                result = subprocess.run(
                    [BINARY, "browser", "launch", "chrome", "--temporary", "--headless",
                     "--key-store", "kwallet", "--binary", "/SYNTHETIC-NOT-A-BINARY"],
                    env=env, capture_output=True, text=True, timeout=3)
                self.assert_cli_result(result, 2)
                self.assertIn("KDE_SESSION_VERSION", result.stderr)
                self.assertEqual(provider.calls, [], "invalid launch probed a key store")

    def test_missing_locked_denied_and_ambiguous_secret(self):
        self.database()
        self.insert()
        for state, code in (("missing", 3), ("missing-collection", 3), ("locked", 5),
                            ("item-locked", 5), ("denied", 5), ("ambiguous", 3)):
            with self.subTest(state=state):
                provider = self.provider(state=state)
                try:
                    self.cli(code=code)
                    self.assertNotIn("GetSecrets", [c[1] for c in provider.calls])
                    self.assertNotIn("GetSecret", [c[1] for c in provider.calls])
                finally:
                    provider.close()
                    self.providers.remove(provider)

    def test_secret_service_deadline_and_malformed_reply(self):
        self.database()
        self.insert()
        for state, code in (("timeout", 6), ("malformed", 8), ("wrong-session", 8),
                            ("parameters", 8), ("empty", 3)):
            with self.subTest(state=state):
                provider = self.provider(state=state)
                try:
                    start = time.monotonic()
                    self.cli("--timeout-ms", "150", code=code)
                    self.assertLess(time.monotonic() - start, 5,
                                    "key-store call exceeded bounded deadline")
                    if state != "timeout":
                        self.assertEqual(provider.sessions, 0)
                finally:
                    provider.close()
                    self.providers.remove(provider)

    def test_no_bus_or_service_no_fallback(self):
        self.database()
        self.insert()
        self.cli(code=4)
        missing_bus = dict(self.env, DBUS_SESSION_BUS_ADDRESS="unix:path=" +
                           str(self.root / "no-session-bus"))
        self.cli(code=4, env=missing_bus, key_store="auto")
        absent_bus = dict(self.env)
        absent_bus.pop("DBUS_SESSION_BUS_ADDRESS")
        self.cli(code=4, env=absent_bus, key_store="auto")

    def test_auto_selects_existing_secret_service_without_mutation(self):
        provider = self.provider()
        self.database()
        self.insert()
        self.assertEqual(self.report(key_store="auto")["count"], 1)
        self.assert_provider_read(provider)

    def test_wrong_secret_no_other_provider_fallback(self):
        provider = self.provider(secret=WRONG_SECRET)
        wallet = self.provider(provider="kwallet")
        self.database()
        self.insert()
        self.cli(code=5, key_store="secret-service")
        self.assert_provider_read(provider)
        self.assertEqual(wallet.calls, [], "failure fell back to another provider")

    def test_plaintext_and_encrypted_values_rejected_before_key_lookup(self):
        provider = self.provider()
        wallet = self.provider(provider="kwallet")
        self.database()
        plaintext = "SYNTHETIC-FORBIDDEN-PLAINTEXT"
        self.values.add(plaintext)
        self.insert(plaintext=plaintext)
        self.cli(code=3, key_store="secret-service")
        self.assertEqual(provider.calls, [], "ambiguous row triggered an unnecessary secret read")
        self.assertEqual(wallet.calls, [], "ambiguous row tried another provider")

    def test_bad_digest_padding_prefix_and_truncation_no_fallback(self):
        provider = self.provider()
        wallet = self.provider(provider="kwallet")
        self.database()
        cases = (
            ("digest", "SYNTHETIC-BAD-DIGEST",
             encrypt("SYNTHETIC-BAD-DIGEST", digest=b"x" * 32), 3, True),
            ("padding", "SYNTHETIC-BAD-PADDING",
             encrypt("SYNTHETIC-BAD-PADDING", bad_padding=True), 5, True),
            ("unknown", "SYNTHETIC-UNKNOWN-PREFIX",
             b"v99" + b"SYNTHETIC-UNKNOWN-PREFIX", 4, False),
            ("v10", "SYNTHETIC-V10", b"v10" + encrypt("SYNTHETIC-V10")[3:], 4, False),
            ("v12", "SYNTHETIC-UNSUPPORTED-PORTAL",
             b"v12" + b"SYNTHETIC-UNSUPPORTED-PORTAL", 4, False),
            ("v20", "SYNTHETIC-UNSUPPORTED-V20",
             b"v20" + b"SYNTHETIC-UNSUPPORTED-V20", 4, False),
            ("truncated", "SYNTHETIC-TRUNCATED", b"v11" + b"\0" * 15, 3, False),
            ("unaligned", "SYNTHETIC-UNALIGNED", b"v11" + b"\0" * 17, 3, False),
            ("empty", "SYNTHETIC-EMPTY-CIPHER", b"v11", 3, False),
        )
        for name, value, payload, code, reads_key in cases:
            with self.subTest(case=name):
                self.db.execute("DELETE FROM cookies")
                self.insert(value=value, encrypted=payload)
                start = len(provider.calls)
                self.cli(code=code)
                calls = provider.calls[start:]
                if reads_key:
                    self.assert_provider_read(provider, start=start)
                    methods = [call[1] for call in calls]
                    self.assertEqual(methods.count("GetSecret") + methods.count("GetSecrets"), 1)
                    self.assertEqual(methods.count("OpenSession"), 1)
                    self.assertEqual(methods.count("Close"), 1)
                else:
                    self.assertEqual(calls, [], "invalid cipher triggered key-store lookup")
                self.assertEqual(wallet.calls, [], "invalid cipher fell back to another provider")
        self.assertFalse(provider.errors)

    def test_malformed_and_out_of_range_meta_version_before_key_lookup(self):
        provider = self.provider()
        self.database()
        self.insert()
        # No affinity: retain REAL/INTEGER/NULL storage types, including INT64_MAX.
        self.db.executescript("DROP TABLE meta; CREATE TABLE meta(key TEXT, value);")
        cases = (
            ("trailing-text", ["24junk"], 3),
            ("real", [24.5], 3),
            ("null", [None], 3),
            ("huge-integer", [(1 << 63) - 1], 4),
            ("future", [25], 4),
            ("below-supported-range", [9], 4),
            ("duplicate", ["24", "24"], 3),
        )
        for name, versions, code in cases:
            with self.subTest(case=name):
                self.db.execute("DELETE FROM meta")
                self.db.executemany("INSERT INTO meta VALUES ('version', ?)",
                                    [(version,) for version in versions])
                self.db.commit()
                self.cli(code=code)
                self.assertEqual(provider.calls, [], "invalid meta.version triggered secret lookup")

    def test_future_schema_rejected_before_secret_read(self):
        provider = self.provider()
        self.database(version=25)
        self.insert()
        self.cli(code=4)
        self.assertEqual(provider.calls, [], "unsupported schema triggered secret lookup")

    def test_plaintext_view_expansion_exceeds_result_budget_before_key_lookup(self):
        provider = self.provider()
        prefix = "SYNTHETIC-LONG-PLAINTEXT-"
        value = prefix + "X" * (65536 - len(prefix))
        self.values.add(value)
        self.query_view(
            "'" + prefix + "' || printf('%.*c'," + str(65536 - len(prefix)) + ",'X')",
            "(WITH RECURSIVE x(i) AS (VALUES(1) UNION ALL "
            "SELECT i+1 FROM x WHERE i<1100) SELECT i FROM x)")
        self.assertLess(self.db_path.stat().st_size, 65536, "fixture itself is unexpectedly large")
        before = self.original()
        self.cli(code=3, timeout=5)
        self.assertEqual(provider.calls, [], "result budget failure triggered secret lookup")
        self.assertEqual(self.original(), before)
        self.assertFalse(list(self.runtime.rglob("offline-*")), "private snapshot not cleaned")

    def test_recursive_view_query_deadline_and_private_cleanup(self):
        provider = self.provider()
        self.slow_query_view()
        before = self.original()
        start = time.monotonic()
        self.cli("--timeout-ms", "50", code=6, timeout=3)
        self.assertLess(time.monotonic() - start, 2, "SQL query exceeded bounded deadline")
        self.assertEqual(provider.calls, [], "timed-out SQL query triggered secret lookup")
        self.assertEqual(self.original(), before)
        self.assertFalse(list(self.runtime.rglob("offline-*")), "private snapshot not cleaned")

    def test_recursive_view_query_sigint_and_private_cleanup(self):
        provider = self.provider()
        self.slow_query_view()
        before = self.original()
        process = subprocess.Popen(
            self.command("--timeout-ms", "10000"), env=self.env,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            # Wait for the private copy, not an arbitrary process-start delay.
            deadline = time.monotonic() + 2
            while not list(self.runtime.rglob("offline-*/cookies.sqlite")):
                self.assertIsNone(process.poll(), "SQL fixture exited before copying")
                self.assertLess(time.monotonic(), deadline, "private snapshot did not appear")
                time.sleep(0.01)
            # The tiny copy finishes before the deliberately expensive aggregate query.
            time.sleep(0.05)
            self.assertIsNone(process.poll(), "SQL fixture exited before SIGINT")
            start = time.monotonic()
            process.send_signal(signal.SIGINT)
            stdout, stderr = process.communicate(timeout=3)
            self.assertLess(time.monotonic() - start, 2, "SQL query did not handle SIGINT promptly")
            result = subprocess.CompletedProcess(
                process.args, process.returncode, stdout, stderr)
            self.assert_cli_result(result, -signal.SIGINT)
        finally:
            if process.poll() is None:
                process.kill()
            process.communicate()
        self.assertEqual(provider.calls, [], "cancelled SQL query triggered secret lookup")
        self.assertEqual(self.original(), before)
        self.assertFalse(list(self.runtime.rglob("offline-*")), "private snapshot not cleaned")

    def test_wal_private_copy_keeps_source_unchanged(self):
        self.provider()
        self.database(wal=True)
        self.insert(value="SYNTHETIC-WAL-COMMITTED")
        self.assertTrue(Path(str(self.db_path) + "-wal").exists())
        before = self.original()
        report = self.report()
        self.assertEqual(self.cookies(report)["sessionid"]["value"], "SYNTHETIC-WAL-COMMITTED")
        self.assertIn("copy", json.dumps(report["source"]).lower())
        self.assertEqual(self.original(), before)
        self.assertFalse(list(self.runtime.rglob("offline-*")), "private snapshot not cleaned")

    def test_redaction_and_doctor_never_output_secrets(self):
        self.provider()
        self.database()
        self.insert()
        self.insert("auth_token", "SYNTHETIC-PRIVATE-TOKEN", persistent=1)
        result = self.cli("--redact", url="https://example.test/app?SYNTHETIC-QUERY#SYNTHETIC-FRAGMENT")
        for marker in (*self.values, str(self.profile), "SYNTHETIC-QUERY", "SYNTHETIC-FRAGMENT"):
            self.assertNotIn(marker, result.stdout)
        before = self.original()
        calls_before = [len(provider.calls) for provider in self.providers]
        doctor = self.cli(doctor=True)
        for value in self.values:
            self.assertNotIn(value, doctor.stdout)
        self.assertIsInstance(json.loads(doctor.stdout), dict)
        self.assertEqual(self.original(), before)
        for provider, start in zip(self.providers, calls_before):
            methods = [call[1] for call in provider.calls[start:]]
            self.assertFalse(set(methods) & {"OpenSession", "GetSecrets", "GetSecret",
                                            "Unlock", "open", "readPassword"},
                             "doctor read a secret or attempted interactive authorization")

    def test_kwallet6_standard_read_api(self):
        provider = self.provider(provider="kwallet")
        self.database()
        self.insert(value="SYNTHETIC-KWALLET-COOKIE")
        report = self.report(key_store="kwallet")
        self.assertEqual(self.cookies(report)["sessionid"]["value"], "SYNTHETIC-KWALLET-COOKIE")
        self.assert_provider_read(provider)
        start = len(provider.calls)
        self.cli(key_store="kwallet", doctor=True)
        methods = [call[1] for call in provider.calls[start:]]
        self.assertFalse(set(methods) & {"open", "hasFolder", "hasEntry", "readPassword"},
                         "KWallet doctor attempted handle acquisition or secret inspection")

    def test_kwallet_missing_locked_denied_do_not_create_or_unlock(self):
        self.database()
        self.insert()
        for state, code in (("missing", 3), ("locked", 5), ("denied", 5)):
            with self.subTest(state=state):
                provider = self.provider(provider="kwallet", state=state)
                try:
                    self.cli(key_store="kwallet", code=code)
                    self.assertNotIn("readPassword", [c[1] for c in provider.calls])
                finally:
                    provider.close()
                    self.providers.remove(provider)


class FixtureTests(unittest.TestCase):
    def test_bus_has_no_service_activation_directories(self):
        client = bus_connection()
        self.addCleanup(client.close_sync, None)
        names = client.call_sync(
            "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "ListActivatableNames", None, GLib.VariantType("(as)"),
            Gio.DBusCallFlags.NONE, 5000, None).unpack()[0]
        self.assertFalse(set(names) - {"org.freedesktop.DBus"},
                         "private bus unexpectedly exposes activatable user services")

    def test_crypto_round_trip_and_padding(self):
        value = "SYNTHETIC-CRYPTO-UNICODE-値"
        encrypted = encrypt(value)
        decryptor = Cipher(algorithms.AES(derive_key(SECRET)),
                           modes.CBC(b" " * 16)).decryptor()
        raw = decryptor.update(encrypted[3:]) + decryptor.finalize()
        unpadder = padding.PKCS7(128).unpadder()
        payload = unpadder.update(raw) + unpadder.finalize()
        self.assertEqual(payload[:32], hashlib.sha256(b"example.test").digest())
        self.assertEqual(payload[32:].decode("utf-8"), value)
        # Published Chromium/Linux legacy derivation; iteration count is one, not 1003.
        self.assertEqual(derive_key("peanuts").hex(), "fd621fe5a2b402539dfa147ca9272778")

    def test_secret_service_mock_standard_contract(self):
        provider = KeyStoreMock()
        self.addCleanup(provider.close)
        client = bus_connection()
        self.addCleanup(client.close_sync, None)

        def call(path, interface, name, value, output):
            return client.call_sync(SERVICE, path, interface, name, value,
                                    GLib.VariantType(output), Gio.DBusCallFlags.NONE,
                                    5000, None).unpack()

        self.assertEqual(call(SERVICE_PATH, "org.freedesktop.Secret.Service", "ReadAlias",
                              GLib.Variant("(s)", ("default",)), "(o)"), (COLLECTION,))
        self.assertEqual(call(COLLECTION, "org.freedesktop.Secret.Collection", "SearchItems",
                              GLib.Variant("(a{ss})", ({"application": "chrome"},)),
                              "(ao)"), ([ITEM],))
        self.assertEqual(call(ITEM, "org.freedesktop.DBus.Properties", "Get",
                              GLib.Variant("(ss)", ("org.freedesktop.Secret.Item", "Locked")),
                              "(v)"), (False,))
        self.assertEqual(call(SERVICE_PATH, "org.freedesktop.Secret.Service", "OpenSession",
                              GLib.Variant("(sv)", ("plain", GLib.Variant("s", ""))),
                              "(vo)"), ("", SESSION))
        secrets = call(SERVICE_PATH, "org.freedesktop.Secret.Service", "GetSecrets",
                       GLib.Variant("(aoo)", ([ITEM], SESSION)), "(a{o(oayays)})")[0]
        self.assertTrue(bytes(secrets[ITEM][2]) == SECRET.encode("utf-8"))
        self.assertEqual(call(SESSION, "org.freedesktop.Secret.Session", "Close",
                              GLib.Variant("()", ()), "()"), ())
        self.assertEqual(provider.sessions, 0)
        self.assertFalse(provider.errors)

    def test_kwallet_mock_standard_contract_and_caller_identity(self):
        provider = KeyStoreMock(provider="kwallet")
        self.addCleanup(provider.close)
        client = bus_connection()
        self.addCleanup(client.close_sync, None)

        def call(name, value, output):
            return client.call_sync(
                "org.kde.kwalletd6", "/modules/kwalletd6", "org.kde.KWallet", name,
                value, GLib.VariantType(output), Gio.DBusCallFlags.NONE, 5000, None).unpack()

        self.assertEqual(call("isEnabled", None, "(b)"), (True,))
        self.assertEqual(call("networkWallet", None, "(s)"), ("SYNTHETIC-WALLET",))
        self.assertEqual(call("isOpen", GLib.Variant("(s)", ("SYNTHETIC-WALLET",)), "(b)"), (True,))
        self.assertEqual(call("open", GLib.Variant("(sxs)", ("SYNTHETIC-WALLET", 0, APP_NAME)),
                              "(i)"), (17,))
        self.assertEqual(call("hasFolder", GLib.Variant("(iss)", (17, "Chrome Keys", APP_NAME)),
                              "(b)"), (True,))
        request = GLib.Variant("(isss)", (17, "Chrome Keys", "Chrome Safe Storage", APP_NAME))
        self.assertEqual(call("hasEntry", request, "(b)"), (True,))
        self.assertTrue(call("readPassword", request, "(s)") == (SECRET,))
        self.assertEqual(call("close", GLib.Variant("(ibs)", (17, False, APP_NAME)), "(i)"), (0,))
        self.assertFalse(provider.errors)
        with self.assertRaises(GLib.Error):
            call("open", GLib.Variant("(sxs)", ("SYNTHETIC-WALLET", 0, "Chrome")), "(i)")
        self.assertEqual(provider.errors, ["ValueError:open"])


if __name__ == "__main__":
    unittest.main()

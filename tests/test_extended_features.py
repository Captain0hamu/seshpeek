#!/usr/bin/env python3
"""Synthetic P1-P3 feature tests: storage, restore, passwords, artifacts, verify, diff."""
import base64
import email.utils
import http.server
import json
import os
import re
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

BINARY = str(Path(sys.argv.pop(1)).resolve())


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))
    return (~crc) & 0xFFFFFFFF


def mask(crc):
    return (((crc >> 15) | (crc << 17)) + 0xA282EAD8) & 0xFFFFFFFF


def varint(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def put_record(key, value):
    return b"\x01" + varint(len(key)) + key + varint(len(value)) + value


def log_record(batch, sequence=1, count=1, record_type=1):
    payload = struct.pack("<QI", sequence, count) + batch
    checksum = mask(crc32c(bytes([record_type]) + payload))
    return struct.pack("<IHB", checksum, len(payload), record_type) + payload


def block_bytes(entries, compressed=False):
    body = bytearray()
    previous = b""
    for key, value in entries:
        shared = 0
        while shared < min(len(previous), len(key)) and previous[shared] == key[shared]:
            shared += 1
        body += varint(shared) + varint(len(key) - shared) + varint(len(value))
        body += key[shared:] + value
        previous = key
    body += struct.pack("<I", 0) + struct.pack("<I", 1)
    if compressed:
        if len(body) <= 60:
            snappy = varint(len(body)) + bytes([(len(body) - 1) << 2]) + bytes(body)
        else:
            length = len(body) - 1
            extra = []
            while length >= 256:
                extra.append(length & 0xFF)
                length >>= 8
            # Literal-with-extra-bytes encoding uses up to 4 little-endian bytes.
            count = len(extra) + 1 if length >= 60 else 1
            value = len(body) - 1
            encoded = []
            for _ in range(count):
                encoded.append(value & 0xFF)
                value >>= 8
            snappy = varint(len(body)) + bytes([(59 + count) << 2]) + bytes(encoded) + bytes(body)
        contents = snappy
        compression = 1
    else:
        contents = bytes(body)
        compression = 0
    raw = contents + bytes([compression])
    return raw + struct.pack("<I", mask(crc32c(raw)))


def sstable(entries, compressed=False):
    internal = [(key + struct.pack("<Q", (5 << 8) | 1), value) for key, value in entries]
    data_block = block_bytes(internal, compressed)
    handle = varint(0) + varint(len(data_block))
    index_block = block_bytes([(b"zz" + struct.pack("<Q", 1), handle)])
    index_offset = len(data_block)
    footer = varint(0) + varint(0) + varint(index_offset) + varint(len(index_block))
    footer += b"\x00" * (40 - len(footer)) + struct.pack("<Q", 0xDB4775248B80FB57)
    return data_block + index_block + footer


def mozlz4(raw):
    import ctypes
    import ctypes.util
    import glob
    names = [ctypes.util.find_library("lz4"), "liblz4.so.1", "liblz4.so"]
    candidates = [name for name in names if name]
    candidates += glob.glob("/nix/store/*-lz4-*/lib/liblz4.so")
    candidates += glob.glob("/nix/store/*-lz4-*/lib/liblz4.so.*")
    candidates += glob.glob("/usr/lib/*/liblz4.so*") + glob.glob("/usr/lib/liblz4.so*")
    candidates += glob.glob("/lib/*/liblz4.so*") + glob.glob("/lib/liblz4.so*")
    candidates += glob.glob("/usr/lib64/liblz4.so*") + glob.glob("/lib64/liblz4.so*")
    lib = None
    for candidate in candidates:
        try:
            lib = ctypes.CDLL(candidate)
            break
        except OSError:
            continue
    if lib is None:
        raise RuntimeError("liblz4 is required for synthetic mozlz4 fixtures")
    lib.LZ4_compressBound.argtypes = [ctypes.c_int]
    lib.LZ4_compressBound.restype = ctypes.c_int
    lib.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_char_p,
                                          ctypes.c_int, ctypes.c_int]
    lib.LZ4_compress_default.restype = ctypes.c_int
    bound = lib.LZ4_compressBound(len(raw))
    out = ctypes.create_string_buffer(bound)
    size = lib.LZ4_compress_default(raw, out, len(raw), bound)
    return b"mozLz40\x00" + struct.pack("<I", len(raw)) + out.raw[:size]


def b64url(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def jwt(claims):
    header = b64url(b'{"alg":"HS256","typ":"JWT"}')
    payload = b64url(json.dumps(claims, separators=(",", ":")).encode())
    return header + "." + payload + ".synthetic-signature"


class Extended(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="seshpeek-extended-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.home = self.root / "home"
        self.home.mkdir()
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = dict(os.environ, HOME=str(self.home), XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_CACHE_HOME=str(self.root / "cache"),
                        DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(self.root / "no-bus"))

    def command(self, *args, code=0, env=None, cwd=None):
        result = subprocess.run([BINARY, *args], env=env or self.env, cwd=cwd,
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, code, (args, result.stderr[:300]))
        return result

    def test_human_renderers_and_details(self):
        profile = self.root / "ff-human"
        origin = profile / "storage" / "default" / "https+++example.test"
        (origin / "ls").mkdir(parents=True)
        db = sqlite3.connect(origin / "ls" / "data.sqlite")
        db.execute("CREATE TABLE data (key TEXT PRIMARY KEY, value BLOB, utf16 INTEGER, compressed INTEGER)")
        db.execute("INSERT INTO data VALUES (?,?,?,?)", ("token", "synthetic-value", 0, 0))
        db.commit(); db.close()
        env = dict(self.env, TERM="xterm")
        default = self.command("storage", "https://example.test/", "-b", "firefox",
                               "--profile", str(profile), "--color", "always", env=env).stdout
        plain = re.sub(r"\x1b\[[0-9;]*m", "", default)
        self.assertIn("Storage (1)", plain)
        self.assertIn("Origin: https://example.test", plain)
        self.assertIn("Key: token  Value: synthetic-value", plain)
        self.assertIn("\x1b[1;36mOrigin", default)
        self.assertNotIn("Source: storage/", plain)
        details = self.command("storage", "https://example.test/", "-b", "firefox",
                               "--profile", str(profile), "--details", "--color", "never",
                               env=env).stdout
        self.assertIn("Source: storage/", details)
        self.assertIn("Profile:", details)
        # Passwords renderer shows value and decryption status; --redact hides username/realm.
        cp = self.root / "chrome-human"; cp.mkdir()
        db = sqlite3.connect(cp / "Login Data")
        db.execute("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)")
        db.execute("INSERT INTO logins VALUES (?,?,?,?)",
                   ("https://example.test/", "alice", b"plain-password", "https://example.test/"))
        db.commit(); db.close()
        text = self.command("passwords", "https://example.test/", "-b", "chrome",
                            "--profile", str(cp), "--color", "never", env=env).stdout
        self.assertIn("Username: alice", text)
        self.assertIn("Password: plain-password", text)
        self.assertIn("Decryption: plaintext", text)
        redacted = self.command("passwords", "https://example.test/", "-b", "chrome",
                                "--profile", str(cp), "--redact", "--color", "never",
                                env=env).stdout
        for secret in ("alice", "plain-password", str(cp)):
            self.assertNotIn(secret, redacted)
        # Artifacts renderer shows type/path/value/score and JWT details under --details.
        work = self.root / "work-human"; work.mkdir()
        token_jwt = jwt({"exp": 4102444800, "sub": "synthetic-user"})
        (work / ".env").write_text('JWT_TOKEN="' + token_jwt + '"\n')
        artifacts = self.command("artifacts", "--color", "never", cwd=work, env=env).stdout
        self.assertIn("Artifact candidates (1)", artifacts)
        self.assertIn("Format: jwt", artifacts)
        self.assertIn("Score:", artifacts)
        self.assertIn("JWT: decoded (signature not verified)", artifacts)
        artifact_details = self.command("artifacts", "--details", "--color", "never",
                                        cwd=work, env=env).stdout
        self.assertIn("sub: synthetic-user", artifact_details)
        # Sessions renderer uses the compact tab fields.
        profile_sessions = self.root / "ff-sessions"
        backup = profile_sessions / "sessionstore-backups"; backup.mkdir(parents=True)
        (backup / "recovery.jsonlz4").write_bytes(mozlz4(json.dumps({"windows": [{"tabs": [{
            "entries": [{"url": "https://example.test/session", "title": "Synthetic"}],
            "index": 1, "userContextId": 0}]}]}).encode()))
        sessions = self.command("sessions", "-b", "firefox", "--profile", str(profile_sessions),
                                "--color", "never", env=env).stdout
        self.assertIn("Sessions (1)", sessions)
        self.assertIn("URL: https://example.test/session", sessions)
        self.assertIn("(saved snapshot; may be stale)", sessions)

    def test_chrome_leveldb_storage_and_corruption(self):
        profile = self.root / "chrome"
        store = profile / "Local Storage" / "leveldb"
        store.mkdir(parents=True)
        batch = (put_record(b"_https://example.test\x00session", b"\x01synthetic-token") +
                 put_record(b"_https://example.test\x00utf16", b"\x00" + "hello".encode("utf-16le")) +
                 put_record(b"_https://other.test\x00other", b"\x01other"))
        (store / "000003.log").write_bytes(log_record(batch, count=3))
        report = json.loads(self.command("storage", "https://example.test/", "-b", "chrome",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 2)
        values = {(r["key"], r["value"]) for r in report["storage"]}
        self.assertEqual(values, {("session", "synthetic-token"), ("utf16", "hello")})
        # SSTable + Snappy compressed data block
        profile2 = self.root / "chrome2"
        idb = profile2 / "IndexedDB" / "https_example.test_0.indexeddb.leveldb"
        idb.mkdir(parents=True)
        (idb / "000005.ldb").write_bytes(sstable([(b"record", b"indexed-value")], compressed=True))
        report = json.loads(self.command("storage", "https://example.test/", "-b", "chrome",
                                         "--profile", str(profile2), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["storage"][0]["area"], "indexeddb")
        self.assertEqual(report["storage"][0]["value"], "indexed-value")
        # Extension localStorage LevelDB layout
        ext_profile = self.root / "chrome-ext"
        ext_dir = ext_profile / "Local Extension Settings" / "abcdefghijklmnop"
        ext_dir.mkdir(parents=True)
        (ext_dir / "000003.log").write_bytes(log_record(
            put_record(b"extension-key", b"\x01extension-value")))
        ext_report = json.loads(self.command("storage", "-b", "chrome", "--profile",
                                             str(ext_profile), "--format", "json").stdout)
        self.assertEqual(ext_report["count"], 1)
        self.assertEqual(ext_report["storage"][0]["origin"], "chrome-extension://abcdefghijklmnop")
        self.assertEqual(ext_report["storage"][0]["area"], "extension-storage")
        self.assertEqual(ext_report["storage"][0]["value"], "extension-value")
        # Corrupted log CRC must fail closed without echoing secret material
        bad = self.root / "bad"
        (bad / "Local Storage" / "leveldb").mkdir(parents=True)
        corrupted = bytearray(log_record(put_record(b"_https://example.test\x00secret",
                                                    b"\x01PRIVATE")))
        corrupted[-1] ^= 0xFF
        (bad / "Local Storage" / "leveldb" / "000003.log").write_bytes(corrupted)
        result = self.command("storage", "https://example.test/", "-b", "chrome",
                              "--profile", str(bad), "--format", "json", code=3)
        self.assertNotIn("PRIVATE", result.stderr + result.stdout)
        # Truncated LevelDB record headers (fuzz regression) fail closed
        truncated = self.root / "truncated"
        (truncated / "Local Storage" / "leveldb").mkdir(parents=True)
        (truncated / "Local Storage" / "leveldb" / "000003.log").write_bytes(b"\x0a")
        self.command("storage", "https://example.test/", "-b", "chrome",
                     "--profile", str(truncated), "--format", "json", code=3)

    def test_firefox_storage_and_recovery_with_raw_del(self):
        profile = self.root / "ff"
        origin = profile / "storage" / "default" / "https+++example.test"
        (origin / "ls").mkdir(parents=True)
        db = sqlite3.connect(origin / "ls" / "data.sqlite")
        db.execute("CREATE TABLE data (key TEXT PRIMARY KEY, value BLOB, utf16 INTEGER, compressed INTEGER)")
        db.execute("INSERT INTO data VALUES (?,?,?,?)", ("token", "synthetic", 0, 0))
        db.execute("INSERT INTO data VALUES (?,?,?,?)", ("greeting", "こんにちは".encode("utf-16le"), 1, 0))
        db.commit()
        db.close()
        (origin / "idb").mkdir()
        idb = sqlite3.connect(origin / "idb" / "db.sqlite")
        idb.execute("CREATE TABLE object_data (key BLOB, data BLOB)")
        idb.execute("INSERT INTO object_data VALUES (?,?)", (b"key1", b'{"value":1}'))
        idb.commit()
        idb.close()
        report = json.loads(self.command("storage", "https://example.test/", "-b", "firefox",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 3)
        areas = {(r["area"], r["key"], r["value"]) for r in report["storage"]}
        self.assertIn(("localStorage", "token", "synthetic"), areas)
        self.assertIn(("localStorage", "greeting", "こんにちは"), areas)
        self.assertIn(("indexeddb", "key1", '{"value":1}'), areas)
        # Fresh recovery with a raw DEL byte must win over an older previous snapshot
        backups = profile / "sessionstore-backups"
        backups.mkdir()
        fresh = b'{"windows":[{"tabs":[{"entries":[{"url":"https://example.test/fresh","title":"fresh\x7f","encoded":"\\u0000","raw":"\x00"}],"index":1,"userContextId":0}]}]}'
        old = json.dumps({"windows": [{"tabs": [{"entries": [
            {"url": "https://example.test/stale", "title": "stale"}], "index": 1,
            "userContextId": 0}]}]}).encode()
        (backups / "recovery.jsonlz4").write_bytes(mozlz4(fresh))
        (backups / "previous.jsonlz4").write_bytes(mozlz4(old))
        tabs = json.loads(self.command("tabs", "-b", "firefox", "--profile", str(profile),
                                       "--format", "json").stdout)
        self.assertEqual([t["url"] for t in tabs], ["https://example.test/fresh"])
        self.assertEqual(tabs[0]["title"], "fresh\x7f")
        restored = json.loads(self.command("sessions", "-b", "firefox", "--profile",
                                           str(profile), "--format", "json").stdout)
        self.assertEqual(restored["count"], 1)
        self.assertEqual(restored["sessions"][0]["url"], "https://example.test/fresh")

    def test_chrome_snss_session_restore(self):
        profile = self.root / "chrome"
        sessions = profile / "Default" / "Sessions"
        sessions.mkdir(parents=True)

        def i32(value):
            return struct.pack("<i", value)

        def pstr(text):
            raw = text.encode()
            return i32(len(raw)) + raw + b"\x00" * ((4 - len(raw) % 4) % 4)

        def pstr16(text):
            raw = text.encode("utf-16le")
            return i32(len(raw) // 2) + raw + b"\x00" * ((4 - len(raw) % 4) % 4)

        nav = i32(7) + i32(0) + pstr("https://example.test/restored") + pstr16("Restored") + pstr("") + i32(0)
        pickle_data = struct.pack("<I", len(nav)) + nav
        command = struct.pack("<H", len(pickle_data) + 1) + b"\x06" + pickle_data
        (sessions / "Session_1").write_bytes(b"SNSS" + struct.pack("<I", 3) + command)
        report = json.loads(self.command("sessions", "-b", "chrome", "--profile", str(profile),
                                         "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["sessions"][0]["url"], "https://example.test/restored")
        self.assertEqual(report["sessions"][0]["title"], "Restored")
        # Encrypted v5 is declared rather than decrypted
        encrypted_profile = self.root / "chrome-encrypted"
        encrypted_sessions = encrypted_profile / "Default" / "Sessions"
        encrypted_sessions.mkdir(parents=True)
        (encrypted_sessions / "Session_2").write_bytes(b"SNSS" + struct.pack("<I", 5))
        report = json.loads(self.command("sessions", "-b", "chrome", "--profile",
                                         str(encrypted_profile), "--format", "json").stdout)
        self.assertTrue(report["source"]["encrypted"])
        self.assertEqual(report["count"], 0)

    def test_saved_passwords_candidates_and_firefox(self):
        profile = self.root / "chrome"
        profile.mkdir()
        db = sqlite3.connect(profile / "Login Data")
        db.execute("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)")
        db.execute("INSERT INTO logins VALUES (?,?,?,?)",
                   ("https://example.test/", "plain-user", b"plain-password", "https://example.test/"))
        db.commit()
        db.close()
        report = json.loads(self.command("passwords", "https://example.test/", "-b", "chrome",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        record = report["passwords"][0]
        self.assertEqual(record["password"], "plain-password")
        self.assertEqual(record["validation"], "candidate-unverified")
        # Firefox plaintext-field candidate without libnss3 decryption
        ff = self.root / "ff"
        ff.mkdir()
        (ff / "key4.db").write_bytes(b"synthetic-not-a-database")
        (ff / "logins.json").write_text(json.dumps({"logins": [{
            "hostname": "https://example.test", "username": "alice", "password": "ff-secret",
            "usernameField": "user", "passwordField": "pass", "encrypted": "", "guid": "{1}"}]}))
        report = json.loads(self.command("passwords", "https://example.test/", "-b", "firefox",
                                         "--profile", str(ff), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["passwords"][0]["password"], "ff-secret")
        self.assertEqual(report["passwords"][0]["validation"], "candidate-unverified")

    def test_chrome_peanuts_candidate_fallback(self):
        from cryptography.hazmat.primitives import hashes, padding
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        from cryptography.hazmat.primitives.kdf.pbkdf2 import PBKDF2HMAC
        key = PBKDF2HMAC(algorithm=hashes.SHA1(), length=16, salt=b"saltysalt",
                         iterations=1).derive(b"peanuts")
        padder = padding.PKCS7(128).padder()
        padded = padder.update(b"synthetic-peanuts-password") + padder.finalize()
        encryptor = Cipher(algorithms.AES(key), modes.CBC(b" " * 16)).encryptor()
        blob = b"v10" + encryptor.update(padded) + encryptor.finalize()
        profile = self.root / "chrome-peanuts"
        profile.mkdir()
        db = sqlite3.connect(profile / "Login Data")
        db.execute("CREATE TABLE logins (origin_url TEXT, username_value TEXT, password_value BLOB, signon_realm TEXT)")
        db.execute("INSERT INTO logins VALUES (?,?,?,?)",
                   ("https://example.test/", "alice", blob, "https://example.test/"))
        db.commit()
        db.close()
        report = json.loads(self.command("passwords", "https://example.test/", "-b", "chrome",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        record = report["passwords"][0]
        self.assertEqual(record["password"], "synthetic-peanuts-password")
        self.assertEqual(record["decryption"], "candidate-fallback-key")
        self.assertEqual(record["key_source"], "candidate-peanuts")
        self.assertFalse(record["key_verified"])
        self.assertEqual(record["validation"], "candidate-unverified")
        self.assertTrue(report["source"]["key_fallback_candidate"])

    def test_firefox_missing_key4_keeps_candidate(self):
        profile = self.root / "ff-nokey"
        profile.mkdir()
        (profile / "logins.json").write_text(json.dumps({"logins": [{
            "hostname": "https://example.test", "username": "bob", "password": "plain",
            "encrypted": "", "usernameField": "user", "passwordField": "pass"}]}))
        report = json.loads(self.command("passwords", "https://example.test/", "-b", "firefox",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["source"]["nss_status"], "key4-missing")
        self.assertEqual(report["passwords"][0]["validation"], "candidate-unverified")

    def test_firefox_modern_encrypted_fields_keep_candidate(self):
        profile = self.root / "ff-modern-nokey"
        profile.mkdir()
        (profile / "logins.json").write_text(json.dumps({"logins": [{
            "hostname": "https://example.test", "username": "", "password": "",
            "encryptedUsername": "c3ludGhldGljLXVzZXI=",
            "encryptedPassword": "c3ludGhldGljLXBhc3N3b3Jk",
            "usernameField": "user", "passwordField": "pass", "guid": "{2}"}]}))
        report = json.loads(self.command("passwords", "https://example.test/", "-b", "firefox",
                                         "--profile", str(profile), "--format", "json").stdout)
        self.assertEqual(report["count"], 1)
        self.assertEqual(report["source"]["nss_status"], "key4-missing")
        record = report["passwords"][0]
        self.assertEqual(record["decryption"], "key4-missing")
        self.assertFalse(record["key_verified"])
        self.assertIsNone(record["password"])
        self.assertEqual(record["validation"], "candidate-unverified")

    def test_artifacts_patterns_jwt_score_symlink_and_diff(self):
        work = self.root / "work"
        work.mkdir()
        token = "ghp_" + "A1b2C3d4E5f6G7h8I9j0"
        token_jwt = jwt({"exp": 4102444800, "sub": "synthetic-user", "scope": "read write"})
        (self.home / ".aws").mkdir()
        (self.home / ".aws" / "credentials").write_text(
            "[default]\naws_access_key_id=AKIAIOSFODNN7EXAMPLE\n"
            "aws_secret_access_key=wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY\n")
        (self.home / ".config" / "gh").mkdir(parents=True)
        (self.home / ".config" / "gh" / "hosts.yml").write_text(
            "github.com:\n  oauth_token: " + token + "\n")
        (work / ".env").write_text(
            'JWT_TOKEN="' + token_jwt + '"\nAPI_KEY="AbCdEfGhIjKlMnOpQrStUvWx"\n')
        (self.home / ".netrc").write_text(
            "machine example.test login alice password SyntheticNetrcPassword123\n")
        private = self.root / "outside-credentials"
        private.write_text("https://user:ghp_OUTSIDESECRET@example.test\n")
        (self.home / ".git-credentials").symlink_to(private)
        report = json.loads(self.command("artifacts", "--format", "json",
                                         "--min-score", "30", cwd=work).stdout)
        text = json.dumps(report)
        self.assertNotIn("OUTSIDESECRET", text)
        types = {r["format"] for r in report["artifacts"]}
        self.assertIn("aws-access-key", types)
        self.assertIn("github-token", types)
        self.assertIn("jwt", types)
        self.assertTrue(any(r["artifact_type"] == "netrc" and
                            r["value"] == "SyntheticNetrcPassword123"
                            for r in report["artifacts"]))
        jwt_record = next(r for r in report["artifacts"] if r["format"] == "jwt")
        self.assertFalse(jwt_record["jwt"]["signature_verified"])
        self.assertEqual(jwt_record["jwt"]["claims"]["sub"], "synthetic-user")
        self.assertEqual(jwt_record["jwt"]["claims"]["scope"], "read write")
        self.assertFalse(jwt_record["jwt"]["claims"]["expired"])
        high = json.loads(self.command("artifacts", "--format", "json",
                                       "--min-score", "90", cwd=work).stdout)
        self.assertTrue(all(r["score"] >= 90 for r in high["artifacts"]))
        redacted = self.command("artifacts", "--format", "json", "--redact", cwd=work)
        for secret in (token, token_jwt, "AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"):
            self.assertNotIn(secret, redacted.stdout)
        baseline = self.root / "old.ndjson"
        baseline.write_text(self.command("artifacts", "--format", "ndjson", cwd=work).stdout)
        (work / ".env").write_text(
            'JWT_TOKEN="' + token_jwt + '"\nAPI_KEY="ZzYyXxWwVvUuTtSsRrQqPpOo"\n')
        changed = json.loads(self.command("artifacts", "--format", "json", "--diff",
                                          str(baseline), cwd=work).stdout)
        self.assertTrue(changed["diff"]["rotation_detected"])
        self.assertTrue(changed["diff"]["rotated"])
        self.command("artifacts", "--min-score", "101", code=2)

    def test_cookie_verify_and_diff(self):
        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass
            def do_GET(self):
                authenticated = "sessionid=GOOD" in self.headers.get("Cookie", "")
                body = b"authenticated" if authenticated else b"login"
                self.send_response(200 if authenticated else 403)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
        server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(server.shutdown)
        self.addCleanup(server.server_close)
        profile = self.root / "ff"
        profile.mkdir()
        db = sqlite3.connect(profile / "cookies.sqlite")
        db.execute("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT)")
        expiry = int(time.time()) + 3600
        db.execute("INSERT INTO moz_cookies VALUES ('127.0.0.1','/','sessionid','GOOD',?,0,1,'')", (expiry,))
        db.execute("INSERT INTO moz_cookies VALUES ('127.0.0.1','/','weak','BAD',?,0,0,'')", (expiry,))
        db.commit()
        db.close()
        url = f"http://127.0.0.1:{server.server_address[1]}/"
        report = json.loads(self.command("cookies", url, "-b", "firefox", "--profile",
                                         str(profile), "--format", "json", "--verify").stdout)
        self.assertEqual(report["verification"]["validated"], 1)
        self.assertEqual(report["verification"]["not_validated"], 1)
        cookies = {c["name"]: c for c in report["cookies"]}
        self.assertEqual(cookies["sessionid"]["record_kind"], "cookie-validated-differential")
        self.assertEqual(cookies["weak"]["record_kind"], "cookie-candidate")
        self.assertEqual(cookies["weak"]["validation"], "candidate-unvalidated")
        baseline = self.root / "old-cookies.ndjson"
        baseline.write_text(self.command("cookies", url, "-b", "firefox", "--profile",
                                         str(profile), "--format", "ndjson").stdout)
        db = sqlite3.connect(profile / "cookies.sqlite")
        db.execute("UPDATE moz_cookies SET value='ROTATED' WHERE name='sessionid'")
        db.commit()
        db.close()
        changed = json.loads(self.command("cookies", url, "-b", "firefox", "--profile",
                                          str(profile), "--format", "json", "--diff",
                                          str(baseline)).stdout)
        self.assertTrue(changed["diff"]["rotation_detected"])
        rotated = changed["diff"]["rotated"][0]
        self.assertEqual(rotated["old"]["value"], "GOOD")
        self.assertEqual(rotated["new"]["value"], "ROTATED")
        redacted = json.loads(self.command("cookies", url, "-b", "firefox", "--profile",
                                           str(profile), "--format", "json", "--diff",
                                           str(baseline), "--redact").stdout)
        self.assertNotIn("ROTATED", json.dumps(redacted))


if __name__ == "__main__":
    unittest.main()

"""Shared synthetic-only Firefox fixtures for runtime tests."""
import ctypes
import ctypes.util
import glob
import json
import sqlite3
import struct
import time


def mozlz4(value):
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


def _load_lz4():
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
    lib.LZ4_compress_default.argtypes = [ctypes.c_char_p, ctypes.c_void_p,
                                          ctypes.c_int, ctypes.c_int]
    lib.LZ4_compress_default.restype = ctypes.c_int
    return lib


def mozlz4_compressed(value):
    """Encode a synthetic mozLz4 fixture using liblz4 compression."""
    raw = value if isinstance(value, (bytes, bytearray)) else json.dumps(value).encode()
    raw = bytes(raw)
    lib = _load_lz4()
    bound = lib.LZ4_compressBound(len(raw))
    out = ctypes.create_string_buffer(bound)
    size = lib.LZ4_compress_default(raw, out, len(raw), bound)
    if size <= 0:
        raise RuntimeError("liblz4 failed to compress a synthetic mozlz4 fixture")
    return b"mozLz40\0" + struct.pack("<I", len(raw)) + out.raw[:size]


def fixture(profile, optional=True):
    """Create a synthetic Firefox profile with cookies and a session snapshot."""
    profile.mkdir(exist_ok=True)
    backup = profile / "sessionstore-backups"
    backup.mkdir()
    session = {"windows": [{"tabs": [{
        "entries": [
            {"url": "https://example.test/old", "title": "Old"},
            {"url": "https://example.test/app/page?private=TEST-QUERY", "title": "Fixture\x1b[2J"},
        ], "index": 2, "userContextId": 0,
    }]}]}
    (backup / "recovery.jsonlz4").write_bytes(mozlz4(session))
    db = sqlite3.connect(profile / "cookies.sqlite")
    extras = (", sameSite INTEGER, isPartitionedAttributeSet INTEGER, creationTime INTEGER, "
              "lastAccessed INTEGER, isSession INTEGER") if optional else ""
    db.execute("CREATE TABLE moz_cookies (host TEXT,path TEXT,name TEXT,value TEXT,"
               "expiry INTEGER,isSecure INTEGER,isHttpOnly INTEGER,originAttributes TEXT" + extras + ")")
    now = int(time.time())
    rows = [
        (".example.test", "/", "sessionid", "TEST-SESSION-ONLY", now + 3600, 1, 1, ""),
        ("example.test", "/", "csrftoken", "TEST-CSRF-ONLY", now + 3600, 1, 0, ""),
        ("example.test", "/app", "auth_token", "TEST-AUTH-ONLY", now + 3600, 1, 1, ""),
        ("example.test", "/", "theme", "TEST-PREFERENCE", now + 3600, 0, 0, ""),
        ("other.test", "/", "sid", "TEST-OTHER-SITE", now + 3600, 0, 0, ""),
        ("example.test", "/apple", "sid", "TEST-WRONG-PATH", now + 3600, 0, 0, ""),
        ("example.test", "/", "expired", "TEST-EXPIRED", now - 3600, 0, 0, ""),
        ("example.test", "/", "sid", "TEST-OTHER-CONTAINER", now + 3600, 0, 0, "^userContextId=2"),
    ]
    for index, row in enumerate(rows):
        if optional:
            stamp = (now + index) * 1_000_000
            data = row + (0, 0, stamp, stamp, 0)
        else:
            data = row
        db.execute("INSERT INTO moz_cookies VALUES (" + ",".join("?" for _ in data) + ")", data)
    db.commit()
    return db

"""Synthetic-only demo regression tests; DEMO_BINARY enables real PTY/GIF coverage."""
import importlib.util
from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import struct
import sys
import signal
import tempfile
import unittest
from unittest import mock
from urllib.parse import urlsplit

SPEC = importlib.util.spec_from_file_location("demo", Path(__file__).resolve().parents[1] / "tools/demo.py")
demo = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(demo)


class Demo(unittest.TestCase):
    def test_fixture_is_synthetic_and_never_symlinked(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            profile = demo.make_fixture(root)
            self.assertFalse(any(path.is_symlink() for path in root.rglob("*")))
            data = (profile / "sessionstore-backups/recovery.jsonlz4").read_bytes()
            self.assertEqual(data[:8], b"mozLz40\0")
            length = struct.unpack("<I", data[8:12])[0]
            cursor = 13
            if data[12] >> 4 == 15:
                while data[cursor] == 255:
                    cursor += 1
                cursor += 1
            snapshot = json.loads(data[cursor:])
            self.assertEqual(len(data[cursor:]), length)
            urls = [tab["entries"][0]["url"] for tab in snapshot["windows"][0]["tabs"]]
            self.assertEqual(urls, list(demo.URLS))
            self.assertTrue(all(urlsplit(url).hostname.endswith(".test") for url in urls))
            with closing(sqlite3.connect(profile / "cookies.sqlite")) as db:
                rows = db.execute("SELECT host,name,value FROM moz_cookies").fetchall()
            self.assertEqual(rows, list(demo.COOKIES))
            self.assertTrue(all(host.endswith(".test") and value.startswith(("DUMMY-", "TEST-"))
                                for host, _, value in rows))
            with self.assertRaises(FileExistsError):
                demo.make_fixture(root)

    def test_environment_does_not_inherit_desktop_or_secrets(self):
        with tempfile.TemporaryDirectory() as name, mock.patch.dict(os.environ, {
                "HOME": "/not-a-demo", "SESHPEEK_PROFILE": "/not-a-profile",
                "BSESS_TOKEN": "not-a-demo", "DISPLAY": ":99", "HTTP_PROXY": "not-a-demo"}):
            env = demo.environment(Path(name))
            for key in ("SESHPEEK_PROFILE", "BSESS_TOKEN", "DISPLAY", "HTTP_PROXY"):
                self.assertNotIn(key, env)
            for key in ("HOME", "TMPDIR", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR"):
                self.assertTrue(Path(env[key]).is_relative_to(name))
                self.assertEqual(Path(env[key]).stat().st_mode & 0o777, 0o700)

    def test_sandbox_cleanup_and_redaction(self):
        with demo.sandbox(Path("/synthetic-binary")) as (root, profile, env, command):
            self.assertIn("--redact", command)
            self.assertEqual(command[command.index("--profile") + 1], str(profile))
            self.assertTrue(profile.is_relative_to(root))
        self.assertFalse(root.exists())

    def test_cli_discovery_registry_and_exception_cleanup(self):
        with self.assertRaisesRegex(RuntimeError, "cleanup"):
            with demo.sandbox(Path("/synthetic-binary")) as (root, profile, env, _):
                registry = Path(env["HOME"]) / ".mozilla/firefox/profiles.ini"
                self.assertIn("IsRelative=0\nPath=" + str(profile), registry.read_text())
                self.assertEqual(registry.stat().st_mode & 0o777, 0o600)
                raise RuntimeError("cleanup")
        self.assertFalse(root.exists())

    def test_cli_requires_output_and_disallows_run(self):
        with self.assertRaises(SystemExit) as result, mock.patch("sys.stderr"):
            demo.main(["--binary", "/synthetic", "--cli", "--run"])
        self.assertEqual(result.exception.code, 2)

    def test_cli_capture_rejects_dummy_values_and_failed_process(self):
        for program in ("print('DUMMY-SESSION')", "print('TEST-CSRF')", "raise SystemExit(3)"):
            with self.subTest(program=program):
                with demo.sandbox(Path(sys.executable)) as (root, _, env, _):
                    with self.assertRaises(RuntimeError):
                        demo.capture_cli(Path(sys.executable), root, env, ("-c", program))
                self.assertFalse(root.exists())

    def test_cli_capture_does_not_load_rendering_dependencies(self):
        with mock.patch.dict(sys.modules, {"pyte": None, "PIL": None}):
            with demo.sandbox(Path(sys.executable)) as (root, _, env, _):
                data = demo.capture_cli(Path(sys.executable), root, env,
                                        ("-c", "print('synthetic capture')"))
                self.assertIn(b"synthetic capture", data)
        self.assertFalse(root.exists())

    def test_cli_capture_timeout_cleans_child(self):
        with demo.sandbox(Path(sys.executable)) as (root, _, env, _):
            terminal = demo.Recorder([sys.executable, "-c", "import time; time.sleep(30)"], root, env)
            try:
                with self.assertRaisesRegex(RuntimeError, "Timed out"):
                    terminal.capture(timeout=0.1)
            finally:
                terminal.close()
            self.assertIsNotNone(terminal.process.poll())
        self.assertFalse(root.exists())

    @unittest.skipUnless(os.environ.get("DEMO_BINARY"), "set DEMO_BINARY for real CLI recording")
    def test_real_cli_pty_gif_and_redaction(self):
        from PIL import Image
        with tempfile.TemporaryDirectory() as name:
            output = Path(name) / "cli.gif"
            self.assertEqual(demo.main(["--cli", "--binary", os.environ["DEMO_BINARY"],
                                        "--output", str(output), "--font",
                                        str(demo.font_path(os.environ.get("DEMO_FONT")))]), 0)
            metadata = json.loads(output.with_suffix(".json").read_text())
            self.assertEqual(metadata["mode"], "cli")
            self.assertEqual(metadata["gif_sha256"], demo.sha(output))
            self.assertEqual([item["argv"][1:] for item in metadata["commands"]],
                             [list(args) for args in demo.CLI_COMMANDS])
            self.assertTrue(all(item["exit_code"] == 0 for item in metadata["commands"]))
            self.assertGreater(metadata["commands"][-1]["pages"], 1)
            self.assertTrue(all(value not in output.with_suffix(".json").read_text()
                                for _, _, value in demo.COOKIES))
            duration = sum(frame["duration_ms"] for frame in metadata["frames"])
            self.assertGreaterEqual(duration, 12000)
            self.assertLessEqual(duration, 20000)
            with Image.open(output) as image:
                self.assertEqual(image.n_frames, len(metadata["frames"]))
                self.assertEqual(image.size, (1096, 708))

    @unittest.skipUnless(os.environ.get("DEMO_BINARY"), "set DEMO_BINARY for actual PTY/GIF test")
    def test_real_pty_gif(self):
        from PIL import Image
        with tempfile.TemporaryDirectory() as name:
            output = Path(name) / "tui.gif"
            demo.record(Path(os.environ["DEMO_BINARY"]).resolve(), output,
                        demo.font_path(os.environ.get("DEMO_FONT")))
            metadata = json.loads(output.with_suffix(".json").read_text())
            self.assertEqual(metadata["gif_sha256"], demo.sha(output))
            self.assertTrue(metadata["terminal_restored"])
            with Image.open(output) as image:
                self.assertEqual(image.n_frames, len(metadata["frames"]))
                self.assertGreater(image.width, 1000)
                self.assertGreater(output.stat().st_size, 10000)
            self.assertTrue(any(frame["acknowledgement"] == "Result [REDACTED]"
                                for frame in metadata["frames"]))

    @unittest.skipUnless(os.environ.get("DEMO_BINARY"), "set DEMO_BINARY for interactive smoke")
    def test_interactive_quit_and_signal_restore_terminal(self):
        for interrupted in (False, True):
            with self.subTest(interrupted=interrupted), tempfile.TemporaryDirectory() as name:
                root = Path(name)
                command = [sys.executable, str(Path(demo.__file__).resolve()), "--binary",
                           str(Path(os.environ["DEMO_BINARY"]).resolve()), "--run"]
                terminal = demo.Recorder(command, root, demo.environment(root))
                try:
                    terminal.step(b"", "Tabs:", "Project dashboard")
                    if interrupted:
                        terminal.process.send_signal(signal.SIGTERM)
                    else:
                        os.write(terminal.master, b"q")
                    self.assertEqual(terminal.process.wait(timeout=5), 130 if interrupted else 0)
                    self.assertEqual(demo.termios.tcgetattr(terminal.slave), terminal.saved)
                finally:
                    terminal.close()


if __name__ == "__main__":
    unittest.main()

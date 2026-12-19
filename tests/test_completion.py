#!/usr/bin/env python3
"""Synthetic completion tests. Run: python tests/test_completion.py /path/to/bsess."""

from contextlib import contextmanager, nullcontext
import json
import os
from pathlib import Path
import platform
import pty
import re
import select
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest


BINARY = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
if len(sys.argv) > 1:
    del sys.argv[1]

FLAGS = {
    "fetch", "all", "cookie", "session", "browser", "profile", "tab", "url",
    "context", "top-level-site", "instance", "backend", "format", "output",
    "redact", "binary", "patterns", "headless", "temporary", "timeout-ms",
    "help", "version", "key-store", "json", "color", "details", "pick", "name",
    "include-expired", "verify", "diff", "min-score", "relaunch",
}
SHORT = {"-f", "-a", "-c", "-s", "-b", "-d", "-h", "-v"}
ROOT = {"profiles", "tabs", "urls", "session", "cookies", "extract", "help",
        "doctor", "completion", "browser", "tui", "storage", "sessions",
        "passwords", "artifacts"}
CASE_MARKER = re.compile(r"^@@BSESS_CASE_(\d+)@@$")


def fish_quote(text):
    return "'" + text.replace("\\", "\\\\").replace("'", "\\'") + "'"


class CompletionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if BINARY is None or not BINARY.is_file():
            raise RuntimeError("Pass the built bsess executable as the first argument")
        cls.temp = tempfile.TemporaryDirectory(prefix="bsess-completion-")
        cls.root = Path(cls.temp.name)
        # Use an isolated HOME: no real browser profiles or shell configuration.
        cls.env = dict(os.environ, HOME=str(cls.root), XDG_CONFIG_HOME=str(cls.root / "config"),
                       XDG_CACHE_HOME=str(cls.root / "cache"),
                       XDG_DATA_HOME=str(cls.root / "data"),
                       XDG_RUNTIME_DIR=str(cls.root / "runtime"))
        (cls.root / "runtime").mkdir(mode=0o700)
        cls.bin_dir = cls.root / "bin"
        cls.bin_dir.mkdir()
        (cls.bin_dir / "bsess").symlink_to(BINARY)
        cls.env["PATH"] = str(cls.bin_dir) + os.pathsep + os.environ.get("PATH", "")
        # A fake executable detects accidental browser launch, including via PATH.
        cls.marker = cls.root / "browser-started"
        fake_browser = cls.bin_dir / "firefox"
        fake_browser.write_text("#!/bin/sh\n: > " + shlex.quote(str(cls.marker)) + "\nexit 99\n")
        fake_browser.chmod(0o700)
        for name in ("google-chrome", "google-chrome-stable", "chromium"):
            (cls.bin_dir / name).symlink_to(fake_browser)
        cls.env["BSESS_FIREFOX_BINARY"] = str(fake_browser)
        cls.env["BSESS_CHROME_BINARY"] = str(fake_browser)
        cls.scripts = {}
        for shell in ("bash", "zsh", "fish"):
            script = cls.run_command([str(BINARY), "completion", shell]).stdout
            path = cls.root / ("completion." + shell)
            path.write_text(script)
            cls.scripts[shell] = path

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    @classmethod
    def run_command(cls, args, **kwargs):
        return subprocess.run(args, text=True, capture_output=True, env=cls.env,
                              timeout=20, check=True, **kwargs)

    def candidates(self, *words):
        return self.run_command([str(BINARY), "__complete", *words]).stdout.splitlines()

    def split_cases(self, stdout, count):
        sections = {}
        preamble = []
        current = None
        for line in stdout.splitlines():
            match = CASE_MARKER.match(line)
            if match:
                current = int(match.group(1))
                sections[current] = []
            elif current is None:
                preamble.append(line)
            else:
                sections[current].append(line)
        self.assertEqual(preamble, [], stdout)
        self.assertEqual(sorted(sections), list(range(count)), stdout)
        return sections

    @contextmanager
    def metadata_cache(self, data=None, raw=None):
        directory = self.root / "runtime" / "bsess"
        directory.mkdir(mode=0o700)
        cache = directory / "metadata-cache.json"
        if data is None:
            data = {"schema_version": 1, "updated_at": int(time.time()),
                    "profiles": ["Profile0", "Profile1"],
                    "tabs": ["generation-1:0:1", "target-2"],
                    "instances": ["instance-1"]}
        cache.write_text(json.dumps(data) if raw is None else raw)
        cache.chmod(0o600)
        try:
            yield cache
        finally:
            cache.unlink(missing_ok=True)
            directory.chmod(0o700)
            directory.rmdir()

    def test_metadata_cache(self):
        with self.metadata_cache():
            self.assertEqual(self.candidates("--profile", ""), ["Profile0", "Profile1"])
            self.assertEqual(self.candidates("--profile", "Profile0"), ["Profile0"])
            self.assertEqual(self.candidates("--profile=Profile0"), ["--profile=Profile0"])
            self.assertEqual(self.candidates("--tab", "generation"), ["generation-1:0:1"])
            self.assertEqual(self.candidates("--tab=target"), ["--tab=target-2"])
            self.assertEqual(self.candidates("--instance", "inst"), ["instance-1"])
            self.assertEqual(self.candidates("--instance=inst"), ["--instance=instance-1"])
            self.assertEqual(self.candidates("browser", "stop", "--instance", "inst"),
                             ["instance-1"])
            self.assertEqual(self.candidates("--", "--profile", ""), [])
            self.assertEqual(self.candidates("--url", ""), [])
        self.assertEqual(self.candidates("--profile", ""), [])
        self.assertFalse((self.root / "runtime" / "bsess").exists())

    def test_key_store_enum_is_static(self):
        if platform.system() == "Darwin":
            self.assertEqual(self.candidates("--key-store", ""), ["auto", "keychain"])
            self.assertEqual(self.candidates("--key-store", "k"), ["keychain"])
            self.assertEqual(self.candidates("--key-store=key"), ["--key-store=keychain"])
        else:
            self.assertEqual(self.candidates("--key-store", "s"), ["secret-service"])
            self.assertEqual(self.candidates("--key-store=kw"), ["--key-store=kwallet"])
        self.assertFalse(self.marker.exists())

    def test_metadata_cache_invalid(self):
        base = {"schema_version": 1, "updated_at": int(time.time()),
                "profiles": ["Profile0"], "tabs": [], "instances": []}
        for changes in (
            {"schema_version": 2}, {"schema_version": True},
            {"updated_at": int(time.time()) - 360},
            {"updated_at": int(time.time()) + 60},
            {"updated_at": -1}, {"updated_at": "1"},
            {"profiles": "Profile0"}, {"profiles": ["Profile0"] * 4097},
        ):
            with self.subTest(changes=list(changes)):
                with self.metadata_cache(dict(base, **changes)):
                    self.assertEqual(self.candidates("--profile", ""), [])
        for raw in ("", "{", "[]",
                    '{"schema_version":1,"schema_version":2}',
                    " " * (1024 * 1024 + 1)):
            with self.subTest(raw_size=len(raw)):
                with self.metadata_cache(raw=raw):
                    self.assertEqual(self.candidates("--profile", ""), [])
        unsafe = ["", ".", "..", "/private/path",
                  "space profile", "日本語", "'quoted'", "$(touch synthetic-marker)",
                  "`touch synthetic-marker`", "line\nbreak", "\x1b[31m", "x" * 257, 42, {}]
        with self.metadata_cache(dict(base, profiles=["safe-id", *unsafe])):
            self.assertEqual(self.candidates("--profile", ""), ["safe-id"])

    def test_metadata_cache_permissions(self):
        with self.metadata_cache() as cache:
            cache.chmod(0o644)
            self.assertEqual(self.candidates("--profile", ""), [])
            cache.chmod(0o600)
            cache.parent.chmod(0o755)
            self.assertEqual(self.candidates("--profile", ""), [])
            cache.parent.chmod(0o700)
            replacement = cache.with_name("synthetic-target.json")
            cache.rename(replacement)
            try:
                cache.symlink_to(replacement)
                self.assertEqual(self.candidates("--profile", ""), [])
                cache.unlink()
                os.link(replacement, cache)
                self.assertEqual(self.candidates("--profile", ""), [])
                cache.unlink()
                os.mkfifo(cache, 0o600)
                self.assertEqual(self.candidates("--profile", ""), [])
                cache.unlink()
            finally:
                replacement.unlink()
        with self.metadata_cache() as cache:
            directory = cache.parent
            renamed = directory.with_name("synthetic-runtime")
            directory.rename(renamed)
            try:
                directory.symlink_to(renamed, target_is_directory=True)
                self.assertEqual(self.candidates("--profile", ""), [])
            finally:
                directory.unlink()
                renamed.rename(directory)

    def test_metadata_cache_no_creation(self):
        for base in (self.root / "missing-runtime", self.root / "runtime"):
            env = dict(self.env, XDG_RUNTIME_DIR=str(base))
            result = subprocess.run([str(BINARY), "__complete", "--profile", ""],
                                    text=True, capture_output=True, env=env,
                                    timeout=10, check=True)
            self.assertEqual(result.stdout, "")
            self.assertEqual(result.stderr, "")
            self.assertFalse((base / "bsess").exists())
        self.assertFalse((self.root / "missing-runtime").exists())

    def test_metadata_shells(self):
        with self.metadata_cache():
            for name in ("bash", "zsh", "fish"):
                shell = shutil.which(name)
                if not shell:
                    continue
                source = "source " + shlex.quote(str(self.scripts[name])) + "\n"
                if name == "bash":
                    program = (source + "COMP_WORDS=(bsess --profile Profile0)\n"
                               "COMP_CWORD=2\n_bsess_complete\n"
                               'printf "%s\\n" "${COMPREPLY[@]}"\n')
                    argv = [shell, "--noprofile", "--norc", "-c", program]
                elif name == "zsh":
                    program = (source + "words=(bsess --profile Profile0)\nCURRENT=3\n"
                               'compadd() { shift; printf "%s\\n" "${(@P)1}"; }\n'
                               "_bsess_complete\n")
                    argv = [shell, "-f", "-c", program]
                else:
                    program = source + "complete -C 'bsess --profile Profile0'\n"
                    argv = [shell, "--no-config", "-c", program]
                with self.subTest(shell=name):
                    self.assertEqual(self.run_command(argv).stdout.splitlines(), ["Profile0"])

    def test_registry_and_root(self):
        result = set(self.candidates(""))
        self.assertEqual(result, {"--" + name for name in FLAGS} | SHORT | ROOT)
        self.assertEqual(set(self.candidates("--")), {"--" + name for name in FLAGS})

    def test_tui_scope_options_exclude_machine_and_launch_flags(self):
        candidates = set(self.candidates("tui", "--"))
        self.assertTrue({"--browser", "--profile", "--instance", "--color"}.issubset(candidates))
        self.assertTrue({"--json", "--format", "--output", "--headless", "--pick"}.isdisjoint(candidates))
        self.assertEqual(self.candidates("tui", "--format", ""), [])
        self.assertEqual(self.candidates("--time"), ["--timeout-ms"])
        self.assertEqual(self.candidates("bro"), ["browser"])
        for path in self.scripts.values():
            script = path.read_text()
            for flag in FLAGS:
                self.assertIn("# --" + flag, script)
            self.assertNotIn("eval ", script)

    def test_enums(self):
        for option, values in (
            ("--browser", ["firefox", "chrome"]),
            ("--backend", ["auto", "offline", "live"]),
            ("--format", ["text", "json", "ndjson", "netscape", "curl", "har", "burp-json", "env"]),
            ("--color", ["auto", "always", "never"]),
        ):
            self.assertEqual(self.candidates(option, ""), values)
            for value in values:
                self.assertEqual(self.candidates(option, value[:2]), [value])
            # The "=" branch is parsed per option, not per enum value.
            self.assertEqual(self.candidates(option + "=" + values[0][:2]),
                             [option + "=" + values[0]])
        # Short alias shares the browser choices; full-list plus one prefix
        # assertion covers the alias without repeating every value.
        self.assertEqual(self.candidates("-b", ""), ["firefox", "chrome"])
        self.assertEqual(self.candidates("-b", "fi"), ["firefox"])
        self.assertEqual(self.candidates("-bfi"), ["-bfirefox"])
        self.assertEqual(self.candidates("-sbf"), ["-sbfirefox"])
        self.assertEqual(self.candidates("-sb", "ch"), ["chrome"])
        self.assertEqual(self.candidates("--backend=bogus"), [])
        self.assertEqual(self.candidates("--help="), [])

    def test_commands_and_option_values(self):
        self.assertEqual(self.candidates("browser", "l"), ["launch"])
        self.assertEqual(self.candidates("browser", "s"), ["stop"])
        self.assertEqual(self.candidates("browser", "launch", "ch"), ["chrome"])
        self.assertEqual(self.candidates("completion", "z"), ["zsh"])
        self.assertEqual(self.candidates("--profile", "browser", "l"), [])
        self.assertEqual(self.candidates("--profile", "browser", "browser", "l"), ["launch"])
        self.assertEqual(self.candidates("browser", "--profile", "launch", "l"), ["launch"])
        self.assertEqual(self.candidates("browser", "launch", "chrome", "f"), [])
        self.assertEqual(self.candidates("completion", "bash", "z"), [])
        self.assertEqual(self.candidates("--browser=chrome", "pro"), ["profiles"])
        self.assertEqual(self.candidates("-sfbchrome", "pro"), ["profiles"])
        self.assertEqual(self.candidates("tabs", "--fo"), ["--format"])

    def test_delimiter(self):
        for words in (("--", ""), ("browser", "--", "l"),
                      ("--profile=synthetic", "--", "--bro"),
                      ("browser", "launch", "chrome", "--", "--")):
            self.assertEqual(self.candidates(*words), [])
        # getopt treats "--" as a required option argument in this position.
        self.assertEqual(self.candidates("--profile", "--", "--bro"), ["--browser"])

    def test_private_and_untrusted_values(self):
        marker = self.root / "injected"
        values = ["space profile", "日本語 profile", "'quoted value'", '"quoted value"',
                  "$(touch " + str(marker) + ")", "`touch " + str(marker) + "`",
                  "x; touch " + str(marker), "line\nbreak", "https://synthetic.invalid/private"]
        options = ("--profile", "--tab", "--url", "--context", "--output",
                   "--binary", "--patterns", "--instance", "--top-level-site", "--name")
        # Every untrusted value against representative options, plus every
        # option against representative dangerous values. The parsing path is
        # option-independent and shell-injection safety is value-dependent.
        for value in values:
            for option in ("--profile", "--output"):
                self.assertEqual(self.candidates(option, value), [])
                self.assertEqual(self.candidates(option + "=" + value), [])
                self.assertEqual(self.candidates(option, value, "--bro"), ["--browser"])
        for option in options[2:]:
            for value in ("$(touch " + str(marker) + ")", "'quoted value'", "line\nbreak"):
                self.assertEqual(self.candidates(option, value), [])
                self.assertEqual(self.candidates(option + "=" + value), [])
                self.assertEqual(self.candidates(option, value, "--bro"), ["--browser"])
        self.assertFalse(marker.exists())
        self.assertFalse(self.marker.exists())

    def test_multi_command_segments_and_details(self):
        self.assertIn("--details", self.candidates("--d"))
        self.assertIn("-d", self.candidates("-"))
        self.assertEqual(self.candidates("tabs", "u"), ["urls"])
        self.assertEqual(self.candidates("tabs", "--", "u"), ["urls"])
        self.assertEqual(set(self.candidates("tabs", "--", "")), ROOT)
        self.assertEqual(self.candidates("tabs", "--", "urls", "--js"), ["--json"])
        self.assertEqual(self.candidates("tabs", "--", "--json"), [])
        self.assertEqual(self.candidates("help", "tabs", "u"), ["urls"])

    def test_unknown_shell(self):
        result = subprocess.run([str(BINARY), "completion", "invalid"], env=self.env,
                                text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")

    def test_bash(self):
        shell = shutil.which("bash")
        if not shell:
            self.skipTest("bash is not installed")
        self.run_command([shell, "-n", str(self.scripts["bash"])])
        cases = [
            (["bsess", "ur"], ["urls"]),
            (["bsess", "sess"], ["session", "sessions"]),
            (["bsess", "cook"], ["cookies"]),
            (["bsess", "ext"], ["extract"]),
            (["bsess", "hel"], ["help"]),
            (["bsess", "session", "--js"], ["--json"]),
            (["bsess", "session", "--pi"], ["--pick"]),
            (["bsess", "cookies", "--na"], ["--name"]),
            (["bsess", "tabs", "--color", "al"], ["always"]),
            (["bsess", "--bro"], ["--browser"]),
            (["bsess", "--browser", "fi"], ["firefox"]),
            (["bsess", "--browser", "=", "fi"], ["firefox"]),
            (["bsess", "--browser=fi"], ["--browser=firefox"]),
            (["bsess", "browser", "launch", "ch"], ["chrome"]),
            (["bsess", "--", "--bro"], []),
            (["bsess", "--profile", "日本語 profile", "--fo"], ["--format"]),
            (["bsess", "--url", "$(touch " + str(self.root / "injected") + ")", "--fo"],
             ["--format"]),
        ]
        program = ["source " + shlex.quote(str(self.scripts["bash"]))]
        for index, (words, _) in enumerate(cases):
            program.extend([
                f"printf '@@BSESS_CASE_{index}@@\\n'",
                "COMP_WORDS=(" + " ".join(shlex.quote(w) for w in words) + ")",
                f"COMP_CWORD={len(words) - 1}",
                "_bsess_complete",
                'for x in "${COMPREPLY[@]}"; do printf "%s\\n" "$x"; done',
            ])
        result = self.run_command([shell, "--noprofile", "--norc", "-c", "\n".join(program) + "\n"])
        sections = self.split_cases(result.stdout, len(cases))
        for index, (words, expected) in enumerate(cases):
            with self.subTest(words=words):
                self.assertEqual(sections[index], expected)
        self.assertFalse((self.root / "injected").exists())

    def test_zsh(self):
        shell = shutil.which("zsh")
        if not shell:
            self.skipTest("zsh is not installed")
        self.run_command([shell, "-n", str(self.scripts["zsh"])])
        # Capture compadd's arguments while exercising actual zsh word/array rules.
        # The installed compdef is also checked using the real completion system.
        # Command-prefix cases are covered in bash; keep zsh's shell-specific
        # word/array, quoting, Unicode, "=", "--" and empty cases.
        cases = [
            (["bsess", "ur"], ["urls"]),
            (["bsess", "--browser", "fi"], ["firefox"]),
            (["bsess", "--browser=fi"], ["--browser=firefox"]),
            (["bsess", "--profile", "日本語 profile", "--fo"], ["--format"]),
            (["bsess", "--profile", "$(touch " + str(self.root / "injected") + ")", "--fo"],
             ["--format"]),
            (["bsess", "--", "--bro"], []),
            (["bsess", "--profile", ""], []),
        ]
        program = [
            "autoload -Uz compinit; compinit -D",
            "source " + shlex.quote(str(self.scripts["zsh"])),
            "[[ ${_comps[bsess]} == _bsess_complete ]] || exit 90",
            'compadd() { shift; printf "%s\\n" "${(@P)1}"; }',
        ]
        for index, (words, _) in enumerate(cases):
            program.extend([
                f"printf '@@BSESS_CASE_{index}@@\\n'",
                "words=(" + " ".join(shlex.quote(w) for w in words) + ")",
                f"CURRENT={len(words)}",
                "_bsess_complete",
            ])
        program.append("true")
        result = self.run_command([shell, "-f", "-c", "\n".join(program) + "\n"])
        sections = self.split_cases(result.stdout, len(cases))
        for index, (words, expected) in enumerate(cases):
            with self.subTest(words=words):
                self.assertEqual(sections[index], expected)
        self.assertFalse((self.root / "injected").exists())

    def test_fish(self):
        shell = shutil.which("fish")
        if not shell:
            self.skipTest("fish is not installed")
        self.run_command([shell, "--no-config", "-n", str(self.scripts["fish"])])
        # One real pipeline install check; the remaining cases source the
        # already-generated script once in a single fish session.
        result = self.run_command([
            shell, "--no-config", "-c",
            "bsess completion fish | source\ncomplete -C 'bsess ur'\n",
        ])
        candidates = [x.split("\t")[0] for x in result.stdout.splitlines()]
        self.assertEqual(sorted(candidates), ["urls"])
        # Command-prefix cases are covered in bash; keep fish's shell-specific
        # quoting, Unicode, "=", "--" and empty-current-word cases.
        cases = [
            ("bsess ur", ["urls"]),
            ("bsess --browser fi", ["firefox"]),
            ("bsess --browser=fi", ["--browser=firefox"]),
            ("bsess --browser 'fi", ["firefox"]),
            ('bsess --browser "fi', ["firefox"]),
            ("bsess --profile '日本語 profile' --fo", ["--format"]),
            ("bsess --profile '$(touch " + str(self.root / "injected") + ")' --fo",
             ["--format"]),
            ("bsess --", sorted("--" + name for name in FLAGS)),
            ("bsess -- --bro", []),
            ("bsess --profile ", []),
        ]
        program = ["source " + fish_quote(str(self.scripts["fish"]))]
        for index, (line, _) in enumerate(cases):
            program.extend([
                f"printf '@@BSESS_CASE_{index}@@\\n'",
                "complete -C " + fish_quote(line),
            ])
        result = self.run_command([shell, "--no-config", "-c", "\n".join(program) + "\n"])
        sections = self.split_cases(result.stdout, len(cases))
        for index, (line, expected) in enumerate(cases):
            with self.subTest(line=line):
                candidates = [x.split("\t")[0] for x in sections[index]]
                self.assertEqual(sorted(candidates), sorted(expected))
        self.assertFalse(self.marker.exists())
        self.assertFalse((self.root / "injected").exists())

    def test_interactive_readline_and_zle(self):
        """Exercise real TAB insertion, not only calls to completion functions."""
        cases = [
            ("bsess --browser fi", "bsess --browser firefox "),
            ("bsess --browser=fi", "bsess --browser=firefox "),
            ("bsess --browser 'fi", "bsess --browser 'firefox' "),
            ('bsess --browser "fi', 'bsess --browser "firefox" '),
            ("bsess browser launch ch", "bsess browser launch chrome "),
            ("bsess --profile '日本語 profile' --fo",
             "bsess --profile '日本語 profile' --format "),
            ("bsess -- --bro", "bsess -- --bro"),
            ("bsess --profile ", "bsess --profile "),
            ("bsess --tab generation-1:", "bsess --tab generation-1:0:1 "),
            ("bsess --tab generation-1:0:", "bsess --tab generation-1:0:1 "),
            ("bsess --tab=generation-1:0", "bsess --tab=generation-1:0:1 "),
            ("bsess --tab 'generation-1:0", "bsess --tab 'generation-1:0:1' "),
        ]
        for name in ("bash", "zsh"):
            shell = shutil.which(name)
            if name == "bash":
                # Nix's non-interactive bash package lacks readline. Find a
                # readline-enabled bash already on PATH, without installing one.
                for directory in self.env["PATH"].split(os.pathsep):
                    candidate = Path(directory) / "bash"
                    if candidate.is_file() and os.access(candidate, os.X_OK):
                        probe = subprocess.run(
                            [str(candidate), "-c", "type bind >/dev/null 2>&1"],
                            env=self.env, capture_output=True, timeout=10)
                        if probe.returncode == 0:
                            shell = str(candidate)
                            break
                else:
                    shell = None
            if not shell:
                continue
            env = dict(self.env, TERM="xterm", LC_ALL="C.UTF-8")
            argv = ([shell, "--noprofile", "--norc", "-i"] if name == "bash"
                    else [shell, "-f", "-i"])
            pid, master = pty.fork()
            if pid == 0:
                os.execvpe(shell, argv, env)
            buffer = b""

            def read_until(pattern):
                nonlocal buffer
                deadline = time.monotonic() + 10
                while True:
                    match = re.search(pattern, buffer)
                    if match:
                        buffer = buffer[match.end():]
                        return match
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        self.fail(f"{name} timed out; terminal output: {buffer!r}")
                    ready, _, _ = select.select([master], [], [], remaining)
                    if ready:
                        buffer += os.read(master, 65536)

            try:
                source = "source <(bsess completion " + name + "); "
                if name == "bash":
                    # A single-key binding avoids readline's prefix-key delay.
                    setup = (
                        source
                        + "bind 'set show-all-if-ambiguous off'; "
                        + """bind -x '"\\C-t": printf "\\nBSESS_BUFFER:%s\\n" "$READLINE_LINE"; READLINE_LINE=""; READLINE_POINT=0'; """
                    )
                else:
                    setup = (
                        source
                        + "unsetopt beep; "
                        + """function _bsess_dump() { print -r -- "BSESS_BUFFER:$BUFFER"; BUFFER=''; CURSOR=0; }; """
                        + "zle -N _bsess_dump; bindkey '^T' _bsess_dump; "
                    )
                os.write(master, (setup + "printf '\\nBSESS_READY\\n'\n").encode())
                read_until(rb"\r?\nBSESS_READY\r?\n")
                for line, expected in cases:
                    with self.subTest(shell=name, line=line):
                        with self.metadata_cache() if "--tab" in line else nullcontext():
                            os.write(master, line.encode() + b"\t\x14")
                            match = read_until(rb"BSESS_BUFFER:([^\r\n]*)\r?\n")
                            self.assertEqual(match.group(1).decode(), expected)
            finally:
                os.close(master)
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                os.waitpid(pid, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)

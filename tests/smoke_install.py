#!/usr/bin/env python3
"""Opt-in native installer smoke in a temporary prefix; no user install is touched.

The upgrade binary must be a separate, test-only native build. It is not packaged
or published as a real release by this harness.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from project_context import source_root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("assets", type=Path)
    parser.add_argument("--upgrade-binary", required=True, type=Path)
    parser.add_argument("--upgrade-version", required=True)
    parser.add_argument("--source-dir", type=Path)
    args = parser.parse_args()
    application = source_root(args.source_dir)
    config = json.loads((application / "release.json").read_text())
    name, legacy, version = config["name"], config["legacy_name"], config["version"]
    if (not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", args.upgrade_version)
            or args.upgrade_version == version):
        parser.error("A distinct fixed test-only upgrade version is required")
    assets = args.assets.resolve(strict=True)
    binary = args.upgrade_binary.resolve(strict=True)
    installer = assets / "install.sh"
    with tempfile.TemporaryDirectory(prefix="native-install-smoke-") as temporary:
        root = Path(temporary)
        prefix = root / "prefix"
        for part in ("home", "runtime", "tmp", "fixture"):
            (root / part).mkdir(mode=0o700)
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("BSESS_", config["env_prefix"] + "_"))}
        env.update(HOME=str(root / "home"), XDG_RUNTIME_DIR=str(root / "runtime"),
                   SESHPEEK_SOURCE_DIR=str(application),
                   PYTHONPATH=str(ROOT) + (os.pathsep + os.environ['PYTHONPATH'] if os.environ.get('PYTHONPATH') else ''),
                   XDG_CONFIG_HOME=str(root / "config"), XDG_DATA_HOME=str(root / "data"),
                   XDG_CACHE_HOME=str(root / "cache"), TMPDIR=str(root / "tmp"),
                   DBUS_SESSION_BUS_ADDRESS="unix:path=" + str(root / "no-bus"))
        bash = shutil.which("bash")
        if not bash:
            raise RuntimeError("Bash is required for the native PATH smoke")
        env.update(SHELL=bash, ZDOTDIR=str(root / "home"))
        startup_files = {root / "home" / name: "# SYNTHETIC existing startup file\n"
                         for name in (".bashrc", ".profile")}
        for path, text in startup_files.items():
            path.write_text(text)
        cli_counts = []

        def run(*command):
            result = subprocess.run([str(word) for word in command], env=env,
                                    capture_output=True, text=True, timeout=60)
            if result.returncode:
                raise RuntimeError(f"installer smoke: exit={result.returncode}; {result.stderr}")
            if any("test-integration" in str(word) for word in command):
                summary = re.search(r"Ran ([0-9]+) tests", result.stdout)
                if not summary:
                    raise RuntimeError("CLI suite did not report a test count")
                cli_counts.append(int(summary.group(1)))
            return result.stdout

        def install(*flags):
            return run("sh", installer, "--prefix", prefix, *flags)

        def check_version(expected):
            for executable in (name, legacy):
                assert run(prefix / "bin" / executable, "--version") == f"{name} {expected}\n"

        assert run(binary, "--version") == f"{name} {args.upgrade_version}\n"
        install("--artifact-dir", assets, "--dry-run")
        assert not prefix.exists()
        (prefix / "bin").mkdir(parents=True)
        (prefix / "share").mkdir()
        sentinels = [prefix / "bin" / "unrelated", prefix / "share" / "unrelated"]
        for sentinel in sentinels:
            sentinel.write_text("SYNTHETIC UNOWNED FILE\n")
        install("--artifact-dir", assets)
        check_version(version)
        resolved = run(bash, "--noprofile", "-ic", "command -v seshpeek").strip()
        assert resolved == str(prefix / "bin" / name)
        run(prefix / "bin" / name, "--help")
        integration = root / "test-integration"
        pkg_flags = subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "sqlite3", "liblz4", "jansson", "openssl"],
            text=True).split()
        subprocess.run(["c++", "-std=c++17", "-D_GNU_SOURCE", "-O2", "-pthread",
                        "-I", str(application / "tests"),
                        str(application / "tests" / "test_cli.cpp"), *pkg_flags,
                        "-lutil", "-o", str(integration)], check=True)
        run(integration, prefix / "bin" / name)
        fixture = root / "fixture"
        stem = f"{name}-{args.upgrade_version}-linux-x86_64"
        shutil.copyfile(binary, fixture / stem)
        shutil.copyfile(assets / f"{name}-{version}-linux-x86_64.LICENSE", fixture / (stem + ".LICENSE"))
        (fixture / (stem + ".THIRD_PARTY_NOTICES")).write_text(
            "SYNTHETIC lifecycle fixture only; this version is not a published release.\n")
        checksums = []
        for path in sorted(fixture.iterdir()):
            checksums.append(f"{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.name}\n")
        (fixture / "SHA256SUMS").write_text("".join(checksums))
        install("--update", "--artifact-dir", fixture, "--version", args.upgrade_version)
        check_version(args.upgrade_version)
        install("--rollback")
        check_version(version)
        run(integration, prefix / "bin" / name)
        stable_lock = prefix / "share" / f".{name}-installer.lock"
        lock_identity = (stable_lock.stat().st_dev, stable_lock.stat().st_ino)
        install("--uninstall")
        for executable in (name, legacy):
            assert not (prefix / "bin" / executable).exists()
            assert not (prefix / "bin" / executable).is_symlink()
        assert not (prefix / "share" / name).exists()
        assert (stable_lock.stat().st_dev, stable_lock.stat().st_ino) == lock_identity
        install("--artifact-dir", assets)
        check_version(version)
        assert (stable_lock.stat().st_dev, stable_lock.stat().st_ino) == lock_identity
        install("--uninstall")
        assert not (prefix / "share" / name).exists()
        assert (stable_lock.stat().st_dev, stable_lock.stat().st_ino) == lock_identity
        for sentinel in sentinels:
            assert sentinel.read_text() == "SYNTHETIC UNOWNED FILE\n"
        for path, text in startup_files.items():
            assert path.read_text() == text
        assert len(cli_counts) == 2 and cli_counts[0] == cli_counts[1] and cli_counts[0] > 0
        print(json.dumps({"native_install": "PASS", "aliases": "PASS", "cli_tests_each": cli_counts[0],
                          "test_only_native_upgrade": "PASS", "rollback": "PASS",
                           "owned_uninstall": "PASS", "foreign_files_preserved": "PASS",
                          "reinstall_with_stable_lock": "PASS", "persistent_shell_path": "PASS"}))


if __name__ == "__main__":
    main()

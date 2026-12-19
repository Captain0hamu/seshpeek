#!/usr/bin/env python3
"""Build/test two clean, exact Git commits without modifying either checkout.

No archive or branch-tip fallback is supported. Run in the verification test
development shell when the synthetic gates require GI, crypto or real shells.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from project_context import VERIFICATION_ROOT, source_root


def sha_argument(value):
    if not re.fullmatch(r"[0-9a-fA-F]{40}", value):
        raise argparse.ArgumentTypeError("Expected an exact 40-character Git SHA")
    return value.lower()


def git(root, *args):
    result = subprocess.run(["git", "-C", str(root), *args], text=True,
                            capture_output=True)
    if result.returncode:
        raise ValueError(f"Not a usable Git checkout: {root}: {result.stderr.strip()}")
    return result.stdout.strip()


def checkout(root, expected, label):
    if Path(git(root, "rev-parse", "--show-toplevel")).resolve() != root:
        raise ValueError(f"{label} must be a Git checkout root: {root}")
    actual = git(root, "rev-parse", "--verify", "HEAD")
    if actual != expected:
        raise ValueError(f"{label} HEAD mismatch: expected {expected}, actual {actual}")
    if git(root, "status", "--porcelain=v1", "--untracked-files=all"):
        raise ValueError(f"{label} checkout is dirty: {root}")
    return {"path": str(root), "commit": actual,
            "tree": git(root, "rev-parse", "HEAD^{tree}"), "clean": True}


def load_json(path):
    value = json.loads(path.read_text())
    if not isinstance(value, dict):
        raise ValueError(f"Expected a JSON object: {path}")
    return value


def file_digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def validate_contract(source, verification, source_sha, verification_sha, manifest=None):
    interface_path = verification / "interface.json"
    interface = load_json(interface_path)
    if interface.get("schema_version") != 1 or interface.get("interface_version") != 1:
        raise ValueError("Unsupported verification interface version (expected 1)")
    series = interface.get("source_series")
    if series != "0.6":
        raise ValueError("Unsupported verification source series (expected 0.6)")
    if interface.get("source_environment") != "SESHPEEK_SOURCE_DIR":
        raise ValueError("Unsupported source environment contract")
    if interface.get("cmake_directory_variable") != "BSESS_VERIFICATION_DIR":
        raise ValueError("Unsupported external CMake directory contract")
    release = load_json(source / "release.json")
    if release.get("schema_version") != 1 or not re.fullmatch(
            re.escape(series) + r"\.[0-9]+", str(release.get("version", ""))):
        raise ValueError(f"Source release must use schema 1 and version series {series}")
    record = {"interface": interface, "interface_sha256": file_digest(interface_path),
              "release": release, "release_sha256": file_digest(source / "release.json")}
    manifest = manifest or (source / "verification.json")
    if manifest.exists():
        pin = load_json(manifest)
        if pin.get("schema_version") != 1:
            raise ValueError("Unsupported verification manifest schema")
        nested = pin.get("verification", {})
        if not isinstance(nested, dict):
            raise ValueError("Invalid verification manifest object")
        # Accept both a flat pin and a named verification provenance object.
        pins = [pin[key] for key in ("verification_sha", "verification_commit") if key in pin]
        pins += [nested[key] for key in ("sha", "commit", "rev") if key in nested]
        if not pins or any(value != verification_sha for value in pins):
            raise ValueError("Verification manifest commit does not match --verification-sha")
        if "source_sha" in pin and pin["source_sha"] != source_sha:
            raise ValueError("Verification manifest source commit does not match --source-sha")
        for value in (pin, nested):
            if "interface_version" in value and value["interface_version"] != 1:
                raise ValueError("Verification manifest interface version mismatch")
            if "source_series" in value and value["source_series"] != series:
                raise ValueError("Verification manifest source series mismatch")
        record["manifest"] = {"path": str(manifest), "sha256": file_digest(manifest), "pin": pin}
    return record


def run(args):
    source = source_root(args.source, required=("CMakeLists.txt", "src", "include"))
    verification = VERIFICATION_ROOT.resolve(strict=True)
    source_record = checkout(source, args.source_sha, "Source")
    verification_record = checkout(verification, args.verification_sha, "Verification")
    if source == verification:
        raise ValueError("Source and verification must be separate checkouts")
    manifest = Path(args.manifest).resolve(strict=True) if args.manifest else None
    contract = validate_contract(source, verification, args.source_sha, args.verification_sha, manifest)
    build = Path(args.build).expanduser().resolve()
    if build.is_relative_to(source) or build.is_relative_to(verification):
        raise ValueError("Build directory must be outside both checkouts")
    evidence_path = build / "verification-evidence.json"
    if build.exists() and any(build.iterdir()):
        if not evidence_path.is_file():
            raise ValueError("Nonempty build directory has no verification evidence; use a fresh directory")
        previous = load_json(evidence_path)
        if (previous.get("source", {}).get("commit") != args.source_sha
                or previous.get("verification", {}).get("commit") != args.verification_sha
                or previous.get("sanitize") != args.sanitize
                or previous.get("mode") != args.mode):
            raise ValueError("Build directory belongs to different inputs or mode; use a fresh directory")
    build.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, SESHPEEK_SOURCE_DIR=str(source), PYTHONDONTWRITEBYTECODE="1")
    env["PYTHONPATH"] = str(verification) + (
        os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
    evidence = {"schema_version": 1, "source": source_record,
                "verification": verification_record, "contract": contract,
                "mode": args.mode, "sanitize": args.sanitize, "commands": [],
                "status": "running", "started_unix": time.time()}

    def save():
        temporary = evidence_path.with_suffix(".json.tmp")
        temporary.write_text(json.dumps(evidence, indent=2) + "\n")
        temporary.replace(evidence_path)

    def command(argv):
        argv = [str(value) for value in argv]
        entry = {"argv": argv, "started_unix": time.time()}
        evidence["commands"].append(entry)
        save()
        print("+ " + " ".join(argv), flush=True)
        result = subprocess.run(argv, cwd=build, env=env)
        entry.update(returncode=result.returncode, finished_unix=time.time())
        save()
        if result.returncode:
            raise ValueError(f"Command failed with exit {result.returncode}: {argv[0]}")

    save()
    try:
        if args.mode != "check":
            if args.mode == "tests":
                installer = build / "generated" / "install.sh"
                command([sys.executable, verification / "tools/build-release.py",
                         "--source-dir", source, "--generate", "--output-file", installer])
                if not installer.is_file():
                    raise ValueError("Installer generator did not produce the requested artifact")
                env["SESHPEEK_INSTALLER"] = str(installer)
                evidence["installer"] = {"path": str(installer), "sha256": file_digest(installer)}
            command(["cmake", "-S", source, "-B", build,
                     "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                     "-DBUILD_TESTING=" + ("ON" if args.mode == "tests" else "OFF"),
                     "-DBSESS_SANITIZE=" + ("ON" if args.sanitize else "OFF"),
                     "-DBSESS_VERIFICATION_DIR=" + str(verification),
                     "-DPython3_EXECUTABLE=" + os.environ.get("BSESS_TEST_PYTHON", sys.executable)])
            command(["cmake", "--build", build, "--parallel", str(args.jobs)])
            if args.mode == "tests":
                command(["ctest", "--test-dir", build, "--output-on-failure",
                         "--no-tests=error", "--output-junit", build / "ctest-results.xml"])
        evidence["status"] = "passed"
    except (ValueError, OSError, KeyboardInterrupt) as error:
        evidence.update(status="failed", error=str(error))
        raise
    finally:
        try:
            evidence["source_after"] = checkout(source, args.source_sha, "Source")
            evidence["verification_after"] = checkout(verification, args.verification_sha, "Verification")
        except ValueError as error:
            evidence.update(status="failed", error=str(error))
            raise
        finally:
            evidence["finished_unix"] = time.time()
            save()
            print(f"Evidence: {evidence_path}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, help="Application Git checkout")
    parser.add_argument("--source-sha", type=sha_argument, required=True)
    parser.add_argument("--verification-sha", type=sha_argument, required=True)
    parser.add_argument("--build", required=True, help="Build/evidence directory outside both checkouts")
    parser.add_argument("--mode", choices=("tests", "native", "check"), default="tests",
                        help="Full CTest (default), native build only, or exact-input preflight only")
    parser.add_argument("--sanitize", action="store_true", help="Enable ASan and UBSan")
    parser.add_argument("--manifest", help="Explicit source verification pin JSON (otherwise verification.json if present)")
    parser.add_argument("--jobs", type=int, default=max(1, os.cpu_count() or 1))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    try:
        run(args)
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f"verify-source: {error}\n")


if __name__ == "__main__":
    main()

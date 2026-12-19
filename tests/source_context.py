"""Resolve the application source checkout for runtime tests."""
import os
from pathlib import Path


def source_root(value=None, required=()):
    value = value or os.environ.get("SESHPEEK_SOURCE_DIR")
    root = (Path(value).expanduser().resolve(strict=True) if value
            else Path(__file__).resolve().parents[1])
    for name in ("release.json", *required):
        if not (root / name).exists():
            raise SystemExit("Application source is missing required input: " + name)
    return root

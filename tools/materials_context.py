"""Protocol-1 split-source provenance; hashes are integrity, not signatures."""
import hashlib
import json
from pathlib import Path
import re


RECIPE = ('#!/bin/sh\nset -eu\ncd -- "$(dirname -- "$0")/.."\n'
          'exec nix build path:source/verification#portable --override-input application '
          'path:source/application --no-write-lock-file "$@"\n')


def tree_hash(root):
    """sha256 of sorted relative paths, executable bits and file/symlink hashes."""
    entries = []
    for path in sorted(root.rglob('*')):
        name = path.relative_to(root).as_posix()
        if path.is_symlink():
            target = path.readlink()
            if target.is_absolute() or not path.resolve().is_relative_to(root.resolve()):
                raise ValueError('Source symlink escapes snapshot')
            entries.append([name, 'symlink', str(target)])
        elif path.is_file():
            entries.append([name, 'executable' if path.stat().st_mode & 0o111 else 'file',
                            hashlib.sha256(path.read_bytes()).hexdigest()])
        elif path.is_dir():
            entries.append([name, 'directory'])
        else:
            raise ValueError('Special file in source snapshot')
    return hashlib.sha256(json.dumps(entries, separators=(',', ':'), ensure_ascii=True).encode()).hexdigest()


def validate_provenance(materials):
    value = json.loads((materials / 'build/provenance.json').read_text())
    if value.get('protocol') != 1 or value.get('layout') != 'split-source':
        raise ValueError('Unsupported split-source provenance protocol')
    drv = json.loads((materials / 'build/application-derivation.json').read_text())
    attrs = drv.get('structuredAttrs', drv.get('env', {}))
    for name, attr in [('application', 'src'), ('verification', 'verificationSource')]:
        record = value[name]
        root = materials / 'source' / name
        if (record['store_path'] != attrs.get(attr)
                or not record['store_path'].startswith('/nix/store/')
                or not re.fullmatch(r'[0-9a-f]{40}', record['revision'])
                or record['revision'] != attrs.get(name + 'Revision')
                or record['tree_sha256'] != tree_hash(root)):
            raise ValueError('Invalid source provenance: ' + name)
    for name in ('cmake/capture_link.py', 'cmake/verify_relink.sh', 'flake.nix'):
        if not (materials / 'source/verification' / name).is_file():
            raise ValueError('Missing verification material: ' + name)
    for name in ('tests/test_cli.cpp', 'tests/register_tests.cmake'):
        if not (materials / 'source/application' / name).is_file():
            raise ValueError('Missing application material: ' + name)
    locks = [json.loads((materials / 'source' / name / 'flake.lock').read_text())
             for name in ('application', 'verification')]
    pins = [lock['nodes']['nixpkgs']['locked'] for lock in locks]
    if pins[0] != pins[1]:
        raise ValueError('Application and verification nixpkgs pins differ')
    if (materials / 'build/rebuild.sh').read_text() != RECIPE:
        raise ValueError('Invalid two-root rebuild recipe')
    capture = json.loads((materials / 'relink/capture-tool.json').read_text())
    tool = materials / 'source/verification/cmake/capture_link.py'
    if (capture.get('path') != value['verification']['store_path'] + '/cmake/capture_link.py'
            or capture.get('sha256') != hashlib.sha256(tool.read_bytes()).hexdigest()):
        raise ValueError('Capture tool provenance mismatch')
    return value

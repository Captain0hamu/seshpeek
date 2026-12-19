#!/usr/bin/env python3
"""Build fixed-version assets from an explicitly supplied binary and P3 export.

Python is a release-build dependency only. This tool does not establish license
compliance, runtime portability, signing, or permission to publish a release.
"""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from project_context import source_root
from materials_context import validate_provenance


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def config(path):
    value = json.loads(path.read_text())
    patterns = {
        'name': r'[a-z][a-z0-9-]*',
        'legacy_name': r'[a-z][a-z0-9-]*',
        'version': r'[0-9]+\.[0-9]+\.[0-9]+',
        'repository': r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+',
        'env_prefix': r'[A-Z][A-Z0-9_]*',
        'runtime_namespace': r'[a-z][a-z0-9-]*',
    }
    if value.get('schema_version') != 1:
        raise ValueError('Unsupported release schema_version')
    for key, pattern in patterns.items():
        if not isinstance(value.get(key), str) or not re.fullmatch(pattern, value[key]):
            raise ValueError(f'Invalid release field: {key}')
    if value.get('supported_targets') != ['linux-x86_64']:
        raise ValueError('Only the verified linux-x86_64 target may be packaged')
    if value['name'] == value['legacy_name']:
        raise ValueError('Canonical and legacy names must differ')
    # Older schema-1 releases intentionally have no dedicated TUI identity.
    if 'tui_name' in value:
        if not isinstance(value['tui_name'], str) or not re.fullmatch(r'[a-z][a-z0-9-]*', value['tui_name']):
            raise ValueError('Invalid release field: tui_name')
        if value['tui_name'] in (value['name'], value['legacy_name']):
            raise ValueError('TUI, canonical and legacy names must differ')
    return value


def installer(value, template):
    text = template.read_text()
    text = text.replace('@TUI@', value.get('tui_name', ''))
    for token, key in [('NAME', 'name'), ('LEGACY', 'legacy_name'),
                       ('VERSION', 'version'), ('REPOSITORY', 'repository')]:
        text = text.replace('@' + token + '@', value[key])
    if re.search(r'@[A-Z_]+@', text):
        raise ValueError('Unresolved installer template token')
    return text


def relative_path(name):
    path = Path(name)
    if (not name or path.is_absolute() or '..' in path.parts
            or '\\' in name or '\n' in name or '\r' in name):
        raise ValueError(f'Unsafe materials path: {name!r}')
    return path


def validate_materials(materials, binary, value, source, legacy=False):
    """Check the exporter's integrity map and its source/relink inventory.

    This is a structural gate, not a substitute for reviewing actual upstream
    licenses, source completeness and successful relinking in P3 validation.
    """
    materials = materials.resolve(strict=True)
    files = {}
    for path in materials.rglob('*'):
        relative_path(str(path.relative_to(materials)))
        if path.is_symlink():
            target = path.resolve(strict=True)
            if Path(path.readlink()).is_absolute() or not target.is_relative_to(materials):
                raise ValueError(f'Materials symlink escapes export: {path}')
        elif path.is_file():
            if path.stat().st_nlink != 1:
                raise ValueError(f'Hardlinked materials file: {path}')
            files[str(path.relative_to(materials))] = path
        elif not path.is_dir():
            raise ValueError(f'Special materials file refused: {path}')
    required = ['LICENSE', 'README.txt', 'inventory.json', 'SHA256SUMS',
                'relink/relink.sh', 'relink/link.map', 'relink/link-trace.txt',
                'source/application/LICENSE', 'source/application/flake.lock', 'source/application/release.json',
                'source/nixpkgs.tar.gz', 'build/application-derivation.json']
    for name in required:
        if name not in files or files[name].stat().st_size == 0:
            raise ValueError(f'Missing or empty P3 materials: {name}')
    if not any(name.startswith('relink/objects/') for name in files):
        raise ValueError('Missing application relink objects')
    if not any(name.startswith('relink/inputs/') for name in files):
        raise ValueError('Missing static relink inputs')
    manifest = {}
    for line in files['SHA256SUMS'].read_text().splitlines():
        match = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
        if not match:
            raise ValueError('Malformed materials SHA256SUMS')
        checksum, name = match.groups()
        relative_path(name)
        if name in manifest or name == 'SHA256SUMS':
            raise ValueError('Duplicate or recursive materials checksum')
        manifest[name] = checksum
    if set(manifest) != set(files) - {'SHA256SUMS'}:
        raise ValueError('Materials checksum map does not cover exactly all regular files')
    for name, checksum in manifest.items():
        if digest(files[name]) != checksum:
            raise ValueError(f'Materials checksum mismatch: {name}')
    if config(materials / 'source/application/release.json') != value:
        raise ValueError('Materials application release.json does not match current release config')
    approved_license = (source / 'LICENSE').read_bytes()
    if any(files[name].read_bytes() != approved_license for name in ('LICENSE', 'source/application/LICENSE')):
        raise ValueError('Materials LICENSE does not match the approved root MITNC-1.0 LICENSE')
    if not legacy or 'build/provenance.json' in files:
        validate_provenance(materials)
    exported_binaries = [files[name] for name in ('bin/seshpeek', 'bin/bsess') if name in files]
    if not exported_binaries or any(digest(path) != digest(binary) for path in exported_binaries):
        raise ValueError('Release binary does not match the P3 materials binary')
    inventory = json.loads(files['inventory.json'].read_text())
    if not isinstance(inventory, list) or not inventory:
        raise ValueError('Empty P3 component inventory')
    notices = []
    components = {component['derivation']: component for component in inventory}
    if len(components) != len(inventory):
        raise ValueError('Duplicate component derivation')
    header_evidence = {line.strip() for line in (materials / 'relink/header-dependencies.txt').read_text().splitlines()} if 'relink/header-dependencies.txt' in files else set()
    link_evidence = {line.strip() for line in files['relink/link-trace.txt'].read_text().splitlines()}
    for component in inventory:
        for key in ('name', 'derivation', 'sources', 'materials'):
            if not component.get(key):
                raise ValueError(f'Incomplete P3 component inventory: {key}')
        if not isinstance(component.get('link_inputs'), list):
            raise ValueError('Missing component linker input list')
        kind = component.get('kind')
        if kind == 'linked':
            if not component['link_inputs'] or not set(component['link_inputs']).issubset(link_evidence):
                raise ValueError('Linked component lacks actual linker-trace evidence')
        elif kind == 'header':
            if component['link_inputs'] or not component.get('compile_inputs') or not set(component['compile_inputs']).issubset(header_evidence):
                raise ValueError('Header-only component lacks compile-dependency evidence')
        elif kind == 'linker-support':
            support = component.get('supporting_dependency_of', [])
            if (component['link_inputs'] or component.get('supporting_linker_or_conservative_dependency') is not True
                    or not support or any(ref not in components for ref in support)
                    or not any(components[ref].get('supporting_tool_inputs') for ref in support)
                    or 'relink/tools/ld' not in files):
                raise ValueError('Supporting component lacks explicit supporting-linker evidence')
        else:
            raise ValueError('Unknown component inventory kind')
        for source in component['materials']:
            if not isinstance(source, str) or not source.startswith('/nix/store/'):
                raise ValueError('Invalid source inventory reference')
            local = materials / 'source/inputs' / Path(source).name
            if not local.exists():
                raise ValueError(f'Missing inventoried source: {local}')
        if not set(component['sources']).issubset(component['materials']):
            raise ValueError('Component source is not included in its materials')
        for linked in component['link_inputs']:
            if not isinstance(linked, str) or not linked.startswith('/nix/store/'):
                raise ValueError('Invalid linker inventory reference')
            path = materials / 'relink/inputs' / relative_path(linked.removeprefix('/nix/store/'))
            if not path.is_file():
                raise ValueError(f'Missing inventoried linker input: {linked}')
        derivation = materials / 'build' / (Path(component['derivation']).name + '.json')
        if not derivation.is_file():
            raise ValueError('Missing component derivation/build recipe')
        if not component.get('notice_files') and not component['name'].startswith('sqlite-'):
            raise ValueError('Missing component license/notice files')
        for notice in component.get('notice_files', []):
            path = materials / 'notices' / relative_path(notice)
            if not path.is_file():
                raise ValueError(f'Missing inventoried notice: {notice}')
            notices.append((component['name'], notice, path))
    # SQLite's public-domain dedication may be retained only in supplied source.
    materials_asset = f"{value['name']}-{value['version']}-linux-x86_64-materials.tar.gz"
    materials_url = f"https://github.com/{value['repository']}/releases/download/v{value['version']}/{materials_asset}"
    text = (f'Third-party source, notices, build and relink materials: {materials_asset}\n'
            f'Fixed release URL: {materials_url}\n'
            'Consult inventory.json, source/, notices/, build/ and relink/ there.\n'
            'Supporting materials are not runtime dependencies. This summary does not replace upstream terms.\n'
            'You may modify LGPL libraries and relink, including reverse engineering to debug such modifications.\n')
    for name, notice, path in notices:
        text += f'\n--- {name}: {notice} ---\n' + path.read_text(errors='replace') + '\n'
    return text


def archive_materials(source, target, name):
    with target.open('xb') as raw, gzip.GzipFile(filename='', mode='wb', fileobj=raw, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode='w|', format=tarfile.PAX_FORMAT) as archive:
            for path in [source] + sorted(source.rglob('*')):
                info = archive.gettarinfo(str(path), arcname=str(Path(name) / path.relative_to(source)))
                info.uid = info.gid = info.mtime = 0
                info.uname = info.gname = ''
                info.mode = 0o755 if info.isdir() or path.stat().st_mode & 0o111 else 0o644
                if info.isfile():
                    with path.open('rb') as stream:
                        archive.addfile(info, stream)
                else:
                    archive.addfile(info)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-dir', type=Path, help='application checkout (or SESHPEEK_SOURCE_DIR)')
    parser.add_argument('--config', type=Path, help='explicit release metadata override')
    parser.add_argument('--installer-template', type=Path, default=ROOT / 'install.sh.in')
    parser.add_argument('--output-file', type=Path, help='generated installer artifact for --generate/--check')
    parser.add_argument('--generate', action='store_true', help='generate an installer build artifact')
    parser.add_argument('--check', action='store_true', help='check the explicit installer artifact')
    parser.add_argument('--legacy-materials', action='store_true', help='explicitly accept pre-split schema-1 materials')
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--materials', type=Path, help='complete verified tools/export-portable.py output directory')
    parser.add_argument('--output', type=Path, help='new directory; existing paths are never overwritten')
    args = parser.parse_args()
    try:
        source = source_root(args.source_dir, required=('LICENSE',))
        value = config(args.config or source / 'release.json')
        generated = installer(value, args.installer_template)
        if args.generate and args.check:
            raise ValueError('Choose --generate or --check')
        if args.generate or args.check:
            if not args.output_file:
                raise ValueError('--generate/--check requires --output-file')
            if args.output_file.resolve().is_relative_to(source):
                raise ValueError('Installer output must be outside application source')
            if args.generate:
                args.output_file.parent.mkdir(parents=True, exist_ok=True)
                args.output_file.write_text(generated)
            elif args.output_file.read_text() != generated:
                raise ValueError('Installer artifact is stale; regenerate it')
            return
        if not all((args.binary, args.materials, args.output)):
            raise ValueError('Packaging requires --binary, --materials and --output')
        if not args.binary.is_file() or args.binary.is_symlink():
            raise ValueError('Expected a regular release binary')
        if args.output.exists() or args.output.is_symlink():
            raise ValueError('Output path already exists')
        if args.output.resolve().is_relative_to(args.materials.resolve()):
            raise ValueError('Release output must not be inside the materials directory')
        notices = validate_materials(args.materials, args.binary, value, source, args.legacy_materials)
        # This is execution of the explicitly supplied, trusted build product,
        # not an execution boundary for untrusted binaries. No browser arguments.
        try:
            result = subprocess.run([str(args.binary.resolve()), '--version'],
                                    capture_output=True, text=True, timeout=5, check=False)
        except subprocess.TimeoutExpired as error:
            raise ValueError('Release binary --version timed out') from error
        if result.returncode != 0 or result.stdout != f"{value['name']} {value['version']}\n" or result.stderr:
            raise ValueError('Release binary --version does not match canonical name and fixed version')
        if value.get('tui_name'):
            try:
                capability = subprocess.run([str(args.binary.resolve()), '__complete', 'tui'],
                                            capture_output=True, text=True, timeout=5, check=False)
            except subprocess.TimeoutExpired as error:
                raise ValueError('Release binary TUI capability probe timed out') from error
            if capability.returncode != 0 or capability.stdout != 'tui\n' or capability.stderr:
                raise ValueError('Release declares tui_name but its binary does not advertise the TUI completion capability')
        args.output.mkdir(parents=True, exist_ok=False)
        stem = f"{value['name']}-{value['version']}-linux-x86_64"
        executable = args.output / stem
        shutil.copyfile(args.binary, executable)
        executable.chmod(0o755)
        shutil.copyfile(args.materials / 'LICENSE', args.output / (stem + '.LICENSE'))
        (args.output / (stem + '.THIRD_PARTY_NOTICES')).write_text(notices)
        archive_materials(args.materials, args.output / (stem + '-materials.tar.gz'), stem + '-materials')
        (args.output / 'install.sh').write_text(generated)
        (args.output / 'release.json').write_text(json.dumps(value, indent=2) + '\n')
        (args.output / 'README.txt').write_text(
            f"{value['name']} {value['version']}: linux-x86_64 only.\n"
            'Executable assets are not archives. Run: sh install.sh --artifact-dir /absolute/path/to/assets\n'
            'Bootstrap: POSIX sh, Linux core utilities (including timeout), GNU grep, flock, sha256sum or shasum; curl with HTTPS for remote download.\n'
            'A configured dedicated TUI name is installed as a shared-executable alias only for a verified TUI-capable generation.\n'
            'Verified older generations and small transaction histories are retained until owned-files-only uninstall.\n'
            'Linux kernel >= 5.3 is an API prerequisite (pidfd), not proof of runtime compatibility; sandbox policy may deny APIs.\n'
            'No Python runtime is required. Inspect install.sh before running.\n'
            'Checksums are unsigned integrity checks, not proof of signer authenticity.\n'
            'Keep the materials asset with the binary when redistributing; review LICENSE and all third-party terms.\n')
        entries = [f'{digest(path)}  {path.name}' for path in sorted(args.output.iterdir())]
        (args.output / 'SHA256SUMS').write_text('\n'.join(entries) + '\n')
    except (ValueError, OSError, KeyError, TypeError) as error:
        parser.exit(1, f'build-release: {error}\n')


if __name__ == '__main__':
    main()
